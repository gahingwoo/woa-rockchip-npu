/*
 * npu_gemm.c - see npu_gemm.h
 *
 * One product is cut as charsiu's RK3588 backend cuts it: at most 128 rows a
 * job (its silicon limit, NPU3588_MMAX), K in slices of 1024 summed here, the
 * output channels in shares of 32 a core, each share in tiles that fit the
 * CBUF. Every core has its own device handle and its own buffers.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#ifndef _WIN32
#include <sys/auxv.h>
#endif
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#include "charsiu.h"
#include "charsiu_npu3588.h"
#include "charsiu_rk3588.h"
#include "npu_gemm.h"

#define CORES      3u
#define MMAX       NPU3588_MMAX
#define KSLICE     NPU3588_KSLICE
#define SLICES     64u                  /* K up to 65536: the sum stays inside int32 */
#define TASK_WORDS 128u
#define TASK_BYTES (TASK_WORDS * 8u)
#define MARGIN     32768u               /* the NPU's DMA may run past a buffer's data */
#define WAIT_NS    2000000000ll
#define UP(v, a)   (((v) + (a) - 1) / (a) * (a))

struct core {
	struct charsiu_device *dev;
	struct charsiu_bo in, out, reg;
	struct charsiu_task *task;
	unsigned ntask, captask;
	int busy;
};

struct gemm_dev {
	struct core core[CORES];
	unsigned cores;
	uint8_t *stage;                 /* one packed input, copied to each core */
	size_t stage_len;
	int dead;
};

struct gemm_mat {
	unsigned n, k, slices;
	unsigned c0[CORES], cn[CORES];  /* a core's output channels, multiples of 32 */
	struct charsiu_bo wt[CORES];
};

/* ---- the device ---------------------------------------------------------- */

/*
 * This code is a guest in another program. The device layer would wait for an
 * NPU another process holds, and take over the crash handler; neither here.
 */
static void guest_defaults(void)
{
	setenv("CHARSIU_NPU_WAIT", "0", 0);
	setenv("CHARSIU_NO_CRASH_NOTE", "1", 0);
}

#if defined(_WIN32) && !defined(RKNPU_FAKE_SIM)
void charsiu_port_crash_handler_install(void)
{
}

/*
 * rkx_npu_lock() waits for the other charsiu process; look before it does.
 * Only until this process has the lock: it keeps it for life, and a mutex a
 * second thread asks for looks the same as another process's.
 */
static int other_process(void)
{
	HANDLE m = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, L"Global\\charsiu-npu");
	DWORD w;

	if (!m)
		m = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, L"Local\\charsiu-npu");
	if (!m)
		return 0;
	w = WaitForSingleObject(m, 0);
	if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED)
		ReleaseMutex(m);
	CloseHandle(m);
	return w == WAIT_TIMEOUT;
}
#else
static int other_process(void)
{
	return 0;
}
#endif

int gemm_probe(char *what, size_t len)
{
	enum charsiu_soc soc;
	char w[128] = "";

	guest_defaults();
	soc = charsiu_soc(w, sizeof(w));
	if (soc == CHARSIU_SOC_RK3588) {
		snprintf(what, len, "%s", w);
		return 1;
	}
	if (soc == CHARSIU_SOC_RK3576)
		snprintf(what, len, "the RK3576 NPU is not supported here yet (%s)", w);
	else
		snprintf(what, len, "no RK3588 NPU: %s", w);
	return 0;
}

static void bo_drop(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	if (bo->handle)
		charsiu_bo_free(dev, bo);
	memset(bo, 0, sizeof(*bo));
}

/* at least `size` bytes; the contents are not kept */
static int bo_need(struct charsiu_device *dev, struct charsiu_bo *bo, size_t size)
{
	if (bo->handle && bo->size >= size)
		return 0;
	bo_drop(dev, bo);
	if (charsiu_bo_alloc(dev, size, bo) || !bo->map) {
		bo_drop(dev, bo);
		return -1;
	}
	if (bo->dma_address + bo->size > 1ull << 32) {
		bo_drop(dev, bo);
		return -1;
	}
	return 0;
}

struct gemm_dev *gemm_open(unsigned cores)
{
	static int locked;
	struct gemm_dev *d;
	unsigned i;

	guest_defaults();
	if (!locked && other_process())
		return NULL;
	d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->cores = cores < 1 ? 1 : cores > CORES ? CORES : cores;
	for (i = 0; i < d->cores; i++) {
		d->core[i].dev = charsiu_open_rk3588(NULL);
		if (!d->core[i].dev) {
			gemm_close(d);
			return NULL;
		}
	}
	locked = 1;
	return d;
}

void gemm_close(struct gemm_dev *d)
{
	unsigned i;

	if (!d)
		return;
	for (i = 0; i < d->cores; i++) {
		struct core *co = &d->core[i];

		if (!co->dev)
			continue;
		bo_drop(co->dev, &co->in);
		bo_drop(co->dev, &co->out);
		bo_drop(co->dev, &co->reg);
		charsiu_close(co->dev);
		free(co->task);
	}
	free(d->stage);
	free(d);
}

void gemm_kill(struct gemm_dev *d)
{
	d->dead = 1;
}

/* ---- the weights --------------------------------------------------------- */

static unsigned slice_k(const struct gemm_mat *t, unsigned s)
{
	return t->k - s * KSLICE < KSLICE ? t->k - s * KSLICE : KSLICE;
}

static struct rk3588_mm mm_of(unsigned h, unsigned k, unsigned n)
{
	struct rk3588_mm mm;

	memset(&mm, 0, sizeof(mm));
	mm.w = 1;
	mm.h = h;
	mm.k = k;
	mm.n = n;
	mm.input_zp = mm.weight_zp = mm.output_zp = 0x80;
	mm.input_scale = mm.weight_scale = mm.output_scale = 1.0f;
	mm.out_i32 = 1;
	mm.in_slack = 1;
	return mm;
}

struct gemm_mat *gemm_pack(struct gemm_dev *d, const int8_t *q, unsigned n, unsigned k)
{
	struct gemm_mat *t;
	unsigned groups, i, s, g;

	if (d->dead || !n || !k || k > SLICES * KSLICE || n > 1u << 24)
		return NULL;
	t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;
	t->n = n;
	t->k = k;
	t->slices = (k + KSLICE - 1) / KSLICE;
	groups = (n + 31) / 32;
	for (i = 0; i < d->cores; i++) {
		unsigned a = (unsigned)((uint64_t)groups * i / d->cores);
		unsigned b = (unsigned)((uint64_t)groups * (i + 1) / d->cores);
		size_t bytes = 0, at = 0;

		t->c0[i] = a * 32;
		t->cn[i] = (b - a) * 32;
		if (!t->cn[i])
			continue;
		for (s = 0; s < t->slices; s++)
			bytes += (size_t)t->cn[i] * UP(slice_k(t, s), 32u);
		if (bo_need(d->core[i].dev, &t->wt[i], bytes + MARGIN) ||
		    charsiu_bo_prep(d->core[i].dev, &t->wt[i], WAIT_NS))
			goto fail;
		memset(t->wt[i].map, 0, t->wt[i].size);
		for (s = 0; s < t->slices; s++) {
			unsigned kw = slice_k(t, s), kp = UP(kw, 32u);

			for (g = 0; g < t->cn[i]; g += 32) {
				unsigned row = t->c0[i] + g;

				rk3588_pack_group(q + (size_t)row * k, k, n - row < 32 ? n - row : 32,
						  s * KSLICE, kw, kp, (uint8_t *)t->wt[i].map + at);
				at += (size_t)32 * kp;
			}
		}
		if (charsiu_bo_fini(d->core[i].dev, &t->wt[i]))
			goto fail;
	}
	return t;
fail:
	gemm_unpack(d, t);
	return NULL;
}

void gemm_unpack(struct gemm_dev *d, struct gemm_mat *t)
{
	unsigned i;

	if (!t)
		return;
	for (i = 0; i < d->cores; i++)
		bo_drop(d->core[i].dev, &t->wt[i]);
	free(t);
}

/* ---- one product --------------------------------------------------------- */

/* the input cube at w = 1: 16 columns at a time, every row of them */
static void pack_input(const int8_t *a, size_t stride, unsigned m, unsigned h, unsigned k, unsigned kp,
		       uint8_t *out)
{
	unsigned u, y;

	for (u = 0; u < kp; u += 16) {
		unsigned w = u >= k ? 0 : k - u < 16 ? k - u : 16;

		for (y = 0; y < h; y++, out += 16) {
			if (w < 16 || y >= m)
				memset(out, 0, 16);
			if (w && y < m)
				memcpy(out, a + y * stride + u, w);
		}
	}
}

/* add one slice's int32 cube (4 channels a surface, h rows) to c */
static void add_output(const int32_t *raw, unsigned h, unsigned m, unsigned c0, unsigned cn, unsigned n,
		       int32_t *c)
{
	unsigned o, y, i;

	for (o = 0; o < cn && c0 + o < n; o += 4) {
		const int32_t *s = raw + (size_t)o * h;
		unsigned w = n - c0 - o < 4 ? n - c0 - o : 4;

		for (y = 0; y < m; y++)
			for (i = 0; i < w; i++) {
				int32_t *p = &c[(size_t)y * n + c0 + o + i];

				*p = (int32_t)((uint32_t)*p + (uint32_t)s[y * 4 + i]);
			}
	}
}

/* one core's job: its input copied, its streams written, submitted */
static int core_start(struct gemm_dev *d, unsigned i, const struct gemm_mat *t, unsigned h, size_t inlen)
{
	struct core *co = &d->core[i];
	unsigned cn = t->cn[i], s, nt[SLICES], want = 0;
	size_t inoff = 0, woff = 0, ooff = 0;
	uint32_t ins[2], outs[1];
	struct charsiu_joblist job;

	for (s = 0; s < t->slices; s++) {
		struct rk3588_mm mm = mm_of(h, UP(slice_k(t, s), 32u), cn);

		nt[s] = rk3588_max_tile_n(&mm);
		if (!nt[s])
			return -1;
		want += (cn + nt[s] - 1) / nt[s];
	}
	if (want > co->captask) {
		struct charsiu_task *p = realloc(co->task, want * sizeof(*p));

		if (!p)
			return -1;
		co->task = p;
		co->captask = want;
	}
	if (bo_need(co->dev, &co->in, inlen + MARGIN) ||
	    bo_need(co->dev, &co->out, (size_t)h * cn * 4 * t->slices + MARGIN) ||
	    bo_need(co->dev, &co->reg, (size_t)want * TASK_BYTES))
		return -1;
	if (charsiu_bo_prep(co->dev, &co->in, WAIT_NS))
		return -1;
	memcpy(co->in.map, d->stage, inlen);
	if (charsiu_bo_fini(co->dev, &co->in) || charsiu_bo_prep(co->dev, &co->reg, WAIT_NS))
		return -1;
	memset(co->reg.map, 0, (size_t)want * TASK_BYTES);
	co->ntask = 0;
	for (s = 0; s < t->slices; s++) {
		unsigned kp = UP(slice_k(t, s), 32u), n0;
		struct rk3588_mm mm = mm_of(h, kp, cn);

		mm.input_addr = (uint32_t)(co->in.dma_address + inoff);
		mm.weight_addr = (uint32_t)(t->wt[i].dma_address + woff);
		mm.output_addr = (uint32_t)(co->out.dma_address + ooff);
		for (n0 = 0; n0 < cn; n0 += nt[s]) {
			struct rk3588_tile tile = { n0, cn - n0 < nt[s] ? cn - n0 : nt[s], (size_t)n0 * kp };
			size_t at = (size_t)co->ntask * TASK_BYTES, words;
			struct rk3588_mm sub;

			rk3588_tile_mm(&mm, &tile, &sub);
			words = rk3588_emit_matmul(&sub, (uint64_t *)((uint8_t *)co->reg.map + at), TASK_WORDS);
			if (!words)
				return -1;
			co->task[co->ntask].regcmd = (uint32_t)(co->reg.dma_address + at);
			co->task[co->ntask].regcmd_count = (uint32_t)words;
			co->ntask++;
		}
		inoff += UP((size_t)h * kp, 256);
		woff += (size_t)cn * kp;
		ooff += (size_t)h * cn * 4;
	}
	if (charsiu_bo_fini(co->dev, &co->reg))
		return -1;
	ins[0] = co->in.handle;
	ins[1] = t->wt[i].handle;
	outs[0] = co->out.handle;
	memset(&job, 0, sizeof(job));
	job.tasks = co->task;
	job.task_count = co->ntask;
	job.in_handles = ins;
	job.in_count = 2;
	job.out_handles = outs;
	job.out_count = 1;
	/* set first: a job cut in two may fail with its first half running */
	co->busy = 1;
	return charsiu_submit_jobs(co->dev, &job, 1) ? -1 : 0;
}

/* at most MMAX rows */
static int run_rows(struct gemm_dev *d, const struct gemm_mat *t, const int8_t *a, unsigned m, int32_t *c)
{
	unsigned h = UP(m, 4u), i, s;
	size_t len = 0;
	int bad = 0;

	for (s = 0; s < t->slices; s++)
		len += UP((size_t)h * UP(slice_k(t, s), 32u), 256);
	if (len > d->stage_len) {
		uint8_t *p = realloc(d->stage, len);

		if (!p)
			return -1;
		d->stage = p;
		d->stage_len = len;
	}
	len = 0;
	for (s = 0; s < t->slices; s++) {
		unsigned kw = slice_k(t, s), kp = UP(kw, 32u);

		pack_input(a + s * KSLICE, t->k, m, h, kw, kp, d->stage + len);
		len += UP((size_t)h * kp, 256);
	}
	memset(c, 0, (size_t)m * t->n * sizeof(*c));
	for (i = 0; i < d->cores && !bad; i++)
		if (t->cn[i] && core_start(d, i, t, h, len))
			bad = 1;
	/* every core that started is waited for, also after a failure */
	for (i = 0; i < d->cores; i++) {
		struct core *co = &d->core[i];

		if (!co->busy)
			continue;
		co->busy = 0;
		if (charsiu_bo_prep(co->dev, &co->out, WAIT_NS)) {
			bad = 1;
			continue;
		}
		for (s = 0; s < t->slices && !bad; s++)
			add_output((const int32_t *)co->out.map + (size_t)h * t->cn[i] * s, h, m,
				   t->c0[i], t->cn[i], t->n, c);
	}
	return bad ? -1 : 0;
}

int gemm_run(struct gemm_dev *d, const struct gemm_mat *t, const int8_t *a, unsigned m, int32_t *c)
{
	unsigned r, rows;

	if (d->dead)
		return -1;
	for (r = 0; r < m; r += rows) {
		rows = m - r < MMAX ? m - r : MMAX;
		if (run_rows(d, t, a + (size_t)r * t->k, rows, c + (size_t)r * t->n)) {
			d->dead = 1;
			return -1;
		}
	}
	return 0;
}

/* ---- the CPU ------------------------------------------------------------- */

static void cpu_plain(const int8_t *q, unsigned n, unsigned k, const int8_t *a, size_t m, int32_t *c)
{
	size_t r;
	unsigned o, i;

	for (r = 0; r < m; r++)
		for (o = 0; o < n; o++) {
			const int8_t *x = a + r * k, *y = q + (size_t)o * k;
			int32_t s = 0;

			for (i = 0; i < k; i++)
				s += x[i] * y[i];
			c[r * n + o] = s;
		}
}

#if defined(__aarch64__)
static int has_dotprod(void)
{
#ifdef _WIN32
	return IsProcessorFeaturePresent(43);   /* PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE */
#else
	return (getauxval(AT_HWCAP) >> 20) & 1; /* HWCAP_ASIMDDP */
#endif
}

/* four outputs at a time, so a row of a is read once for them */
__attribute__((target("arch=armv8.2-a+dotprod")))
static void cpu_dot(const int8_t *q, unsigned n, unsigned k, const int8_t *a, size_t m, int32_t *c)
{
	size_t r;
	unsigned o, i, j;

	for (r = 0; r < m; r++) {
		const int8_t *x = a + r * k;

		for (o = 0; o < n; o += 4) {
			unsigned w = n - o < 4 ? n - o : 4;
			const int8_t *y[4];
			int32x4_t s[4];

			for (j = 0; j < 4; j++) {
				y[j] = q + (size_t)(o + (j < w ? j : 0)) * k;
				s[j] = vdupq_n_s32(0);
			}
			for (i = 0; i + 16 <= k; i += 16) {
				int8x16_t v = vld1q_s8(x + i);

				s[0] = vdotq_s32(s[0], v, vld1q_s8(y[0] + i));
				s[1] = vdotq_s32(s[1], v, vld1q_s8(y[1] + i));
				s[2] = vdotq_s32(s[2], v, vld1q_s8(y[2] + i));
				s[3] = vdotq_s32(s[3], v, vld1q_s8(y[3] + i));
			}
			for (j = 0; j < w; j++) {
				int32_t t = vaddvq_s32(s[j]);
				unsigned e;

				for (e = i; e < k; e++)
					t += x[e] * y[j][e];
				c[r * n + o + j] = t;
			}
		}
	}
}
#endif

void gemm_cpu(const int8_t *q, unsigned n, unsigned k, const int8_t *a, size_t m, int32_t *c)
{
#if defined(__aarch64__)
	static int dp = -1;

	if (dp < 0)
		dp = has_dotprod();
	if (dp) {
		cpu_dot(q, n, k, a, m, c);
		return;
	}
#endif
	cpu_plain(q, n, k, a, m, c);
}
