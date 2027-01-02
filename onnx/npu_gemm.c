/*
 * npu_gemm.c - see npu_gemm.h
 *
 * One product is cut as charsiu's RK3588 backend cuts it: at most 128 rows a
 * job (its silicon limit, NPU3588_MMAX), K in slices of 1024 summed here, the
 * output channels in shares of 32 a core, each share in tiles that fit the
 * CBUF. Every core has its own device handle and its own buffers.
 *
 * More than 128 rows are several rounds, a job a core each, and two rounds are
 * in hand at once: the CPU packs the next round's input while the NPU works,
 * starts it as soon as the last one ends, and only then sums the last one's
 * output. Reading the output is most of the CPU's work (4 bytes a cell, in
 * another order than the caller's), so it goes by blocks, on the caller's
 * threads (struct gemm_par).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#ifndef _WIN32
#include <sys/auxv.h>
#endif
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#include "charsiu_npu3588.h"
#include "charsiu_rk3588.h"
#include "npu_dev.h"

#define MMAX       NPU3588_MMAX
#define KSLICE     NPU3588_KSLICE
#define SLICES     64u                  /* K up to 65536: the sum stays inside int32 */
#define TASK_WORDS 128u
#define TASK_BYTES (TASK_WORDS * 8u)
#define BLOCK      16u                  /* rows of output summed together */
#define CPU_BYTES  (128u << 10)         /* weights the CPU's loop keeps in its cache */

static uint64_t stage_ns[GEMM_STAGES];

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

uint64_t gemm_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void gemm_lap(unsigned stage, uint64_t *t)
{
	uint64_t n = gemm_now();

	stage_ns[stage] += n - *t;
	*t = n;
}

void gemm_times(uint64_t ns[GEMM_STAGES])
{
	memcpy(ns, stage_ns, sizeof(stage_ns));
}

void gemm_spread(const struct gemm_par *par, void (*fn)(void *, size_t), void *arg, size_t n)
{
	size_t i;

	if (par && n > 1) {
		par->run(par->ctx, fn, arg, n);
		return;
	}
	for (i = 0; i < n; i++)
		fn(arg, i);
}

void gemm_drain(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif
}

void gemm_bo_drop(struct charsiu_device *dev, struct charsiu_bo *bo)
{
	if (bo->handle)
		charsiu_bo_free(dev, bo);
	memset(bo, 0, sizeof(*bo));
}

int gemm_bo_need(struct charsiu_device *dev, struct charsiu_bo *bo, size_t size)
{
	if (bo->handle && bo->size >= size)
		return 0;
	gemm_bo_drop(dev, bo);
	if (charsiu_bo_alloc(dev, size, bo) || !bo->map) {
		gemm_bo_drop(dev, bo);
		return -1;
	}
	if (bo->dma_address + bo->size > 1ull << 32) {
		gemm_bo_drop(dev, bo);
		return -1;
	}
	return 0;
}

/*
 * A buffer of at least `size` bytes out of a slot's set. The driver cleans and
 * invalidates a whole buffer for every job, so a small product must not get
 * the largest one's.
 */
struct charsiu_bo *gemm_bo_class(struct charsiu_device *dev, struct charsiu_bo *set, size_t size)
{
	unsigned c;

	for (c = 0; c < CLASSES; c++) {
		size_t have = (size_t)((c & 1) ? 3 : 2) << (15 + c / 2);

		if (have >= size)
			return gemm_bo_need(dev, &set[c], have) ? NULL : &set[c];
	}
	return NULL;
}

int gemm_task_need(struct charsiu_device *dev, struct slot *sl, unsigned want, size_t task_bytes)
{
	if (want > sl->captask) {
		struct charsiu_task *p = realloc(sl->task, want * sizeof(*p));

		if (!p)
			return -1;
		sl->task = p;
		sl->captask = want;
	}
	return gemm_bo_need(dev, &sl->reg, (size_t)sl->captask * task_bytes);
}

/*
 * The input and the streams get no PREP_BO: only the CPU writes them, and the
 * job that read them last has been waited for.
 */
int gemm_start(struct core *co, struct slot *sl, uint32_t wt)
{
	uint32_t ins[2] = { sl->ib->handle, wt }, outs[1] = { sl->ob->handle };
	struct charsiu_joblist job;

	memset(&job, 0, sizeof(job));
	job.tasks = sl->task;
	job.task_count = sl->ntask;
	job.in_handles = ins;
	job.in_count = 2;
	job.out_handles = outs;
	job.out_count = 1;
	if (charsiu_bo_fini(co->dev, sl->ib) || charsiu_bo_fini(co->dev, &sl->reg))
		return -1;
	/* set first: a job cut in two may fail with its first half running */
	co->busy = 1;
	return charsiu_submit_jobs(co->dev, &job, 1) ? -1 : 0;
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
	/* the first open takes the lock and keeps it, also if a device then fails:
	 * another thread's next try must not take this process for another one */
	locked = 1;
	for (i = 0; i < d->cores; i++) {
		d->core[i].dev = charsiu_open_rk3588(NULL);
		if (!d->core[i].dev) {
			gemm_close(d);
			return NULL;
		}
	}
	return d;
}

void gemm_close(struct gemm_dev *d)
{
	unsigned i, j, c;

	if (!d)
		return;
	for (i = 0; i < d->cores; i++) {
		struct core *co = &d->core[i];

		if (!co->dev)
			continue;
		for (j = 0; j < 2; j++) {
			struct slot *sl = &co->slot[j];

			for (c = 0; c < CLASSES; c++) {
				gemm_bo_drop(co->dev, &sl->in[c]);
				gemm_bo_drop(co->dev, &sl->out[c]);
			}
			gemm_bo_drop(co->dev, &sl->reg);
			free(sl->task);
		}
		charsiu_close(co->dev);
	}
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
		if (gemm_bo_need(d->core[i].dev, &t->wt[i], bytes + MARGIN) ||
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
		gemm_bo_drop(d->core[i].dev, &t->wt[i]);
	free(t);
}

/* ---- one product --------------------------------------------------------- */

/* a product under way */
struct run {
	struct gemm_dev *d;
	const struct gemm_mat *t;
	const uint8_t *a;
	uint8_t flip;
	unsigned m, rounds;
	const struct gemm_zero *z;
	int32_t *c;
	size_t inlen;                   /* bytes of a full round's packed input */
	unsigned ntile[SLICES];         /* output channels a task, by slice; for the round's rows */
	/* what the threads do now; a round of -1: nothing */
	long sum, pack, wait, start;
	unsigned step[CORES], items[CORES];     /* of sum: rows an item, items a core */
	int bad;                        /* atomic: a job or a buffer failed */
};

static unsigned rows_of(const struct run *r, long round)
{
	return MIN(r->m - (unsigned)round * MMAX, MMAX);
}

/*
 * The input cube at w = 1: 16 columns at a time, every row of them. flip is
 * 0x80 for uint8 codes, which the NPU gets less 128.
 */
static void pack_input(const uint8_t *a, uint8_t flip, size_t stride, unsigned m, unsigned h, unsigned k,
		       unsigned kp, uint8_t *out)
{
	unsigned u, y, i;

	for (u = 0; u < kp; u += 16) {
		unsigned w = u >= k ? 0 : MIN(k - u, 16);

		for (y = 0; y < h; y++, out += 16) {
			const uint8_t *x = a + (size_t)y * stride + u;

			if (y >= m || !w) {
				memset(out, 0, 16);
				continue;
			}
#if defined(__aarch64__)
			if (w == 16) {
				vst1q_u8(out, veorq_u8(vld1q_u8(x), vdupq_n_u8(flip)));
				continue;
			}
#endif
			for (i = 0; i < w; i++)
				out[i] = x[i] ^ flip;
			memset(out + w, 0, 16 - w);
		}
	}
}

static int32_t row_sum(const uint8_t *x, uint8_t flip, unsigned k)
{
	int32_t s = 0;
	unsigned i = 0;

#if defined(__aarch64__)
	int32x4_t v = vdupq_n_s32(0);

	for (; i + 16 <= k; i += 16)
		v = vpadalq_s16(v, vpaddlq_s8(vreinterpretq_s8_u8(veorq_u8(vld1q_u8(x + i), vdupq_n_u8(flip)))));
	s = vaddvq_s32(v);
#endif
	for (; i < k; i++)
		s += (int8_t)(x[i] ^ flip);
	return s;
}

/*
 * Rows y0 .. y1 - 1 (at most BLOCK) of one core's output into the caller's:
 * the slices' int32 cubes (4 channels a surface, h rows of them) added up,
 * and the zero points' terms. 16 channels of a row at a time, so that each
 * line of the caller's matrix is written once and whole: its rows are often a
 * multiple of 4 KiB apart, where a line written in four visits falls out of
 * the cache between them.
 */
static void sum_rows(const struct run *r, unsigned i, const int32_t *raw, unsigned h, const uint8_t *a,
		     unsigned y0, unsigned y1, int32_t *c)
{
	const struct gemm_mat *t = r->t;
	const uint32_t *col = r->z && r->z->col ? r->z->col + t->c0[i] : NULL;
	const int32_t *zb = r->z && r->z->zb ? r->z->zb + t->c0[i] : NULL;
	unsigned cn = MIN(t->cn[i], t->n - t->c0[i]), o = 0, y, s;
	size_t words = (size_t)h * t->cn[i];
	int32_t rs[BLOCK] = { 0 };

	if (zb)
		for (y = y0; y < y1; y++)
			rs[y - y0] = row_sum(a + (size_t)y * t->k, r->flip, t->k);
#if defined(__aarch64__)
	for (; o + 16 <= cn; o += 16) {
		unsigned l;

		for (s = 0; s < t->slices; s++)
			for (l = 0; l < 4; l++) {
				const char *p = (const char *)(raw + words * s + (size_t)(o + 32 + l * 4) * h + y0 * 4);

				__builtin_prefetch(p);
				__builtin_prefetch(p + 64);
				__builtin_prefetch(p + 128);
				__builtin_prefetch(p + 192);
			}
		for (y = y0; y < y1; y++) {
			const int32_t *p = raw + (size_t)o * h + y * 4;
			int32_t *q = c + (size_t)y * t->n + t->c0[i] + o;
			int32x4_t v[4];

			for (l = 0; l < 4; l++)
				v[l] = vld1q_s32(p + (size_t)l * 4 * h);
			for (s = 1; s < t->slices; s++)
				for (l = 0; l < 4; l++)
					v[l] = vaddq_s32(v[l], vld1q_s32(p + words * s + (size_t)l * 4 * h));
			if (col)
				for (l = 0; l < 4; l++)
					v[l] = vaddq_s32(v[l], vreinterpretq_s32_u32(vld1q_u32(col + o + l * 4)));
			if (zb)
				for (l = 0; l < 4; l++)
					v[l] = vmlsq_n_s32(v[l], vld1q_s32(zb + o + l * 4), rs[y - y0]);
			for (l = 0; l < 4; l++)
				vst1q_s32(q + l * 4, v[l]);
		}
	}
#endif
	for (; o < cn; o++)
		for (y = y0; y < y1; y++) {
			const int32_t *p = raw + (size_t)(o / 4 * 4) * h + y * 4 + o % 4;
			uint32_t v = 0;

			for (s = 0; s < t->slices; s++)
				v += (uint32_t)p[words * s];
			if (col)
				v += col[o];
			if (zb)
				v -= (uint32_t)zb[o] * (uint32_t)rs[y - y0];
			c[(size_t)y * t->n + t->c0[i] + o] = (int32_t)v;
		}
}

/* the register streams of one core's job for a round of h rows */
static int write_streams(const struct run *r, unsigned i, struct slot *sl, unsigned h)
{
	const struct gemm_mat *t = r->t;
	unsigned cn = t->cn[i], s;
	size_t inoff = 0, woff = 0, ooff = 0;

	memset(sl->reg.map, 0, (size_t)sl->captask * TASK_BYTES);
	sl->ntask = 0;
	for (s = 0; s < t->slices; s++) {
		unsigned kp = UP(slice_k(t, s), 32u), nt = r->ntile[s], n0;
		struct rk3588_mm mm = mm_of(h, kp, cn);

		mm.input_addr = (uint32_t)(sl->ib->dma_address + inoff);
		mm.weight_addr = (uint32_t)(t->wt[i].dma_address + woff);
		mm.output_addr = (uint32_t)(sl->ob->dma_address + ooff);
		for (n0 = 0; n0 < cn; n0 += nt) {
			struct rk3588_tile tile = { n0, MIN(cn - n0, nt), (size_t)n0 * kp };
			size_t at = (size_t)sl->ntask * TASK_BYTES, words;
			struct rk3588_mm sub;

			rk3588_tile_mm(&mm, &tile, &sub);
			words = rk3588_emit_matmul(&sub, (uint64_t *)((uint8_t *)sl->reg.map + at), TASK_WORDS);
			if (!words)
				return -1;
			sl->task[sl->ntask].regcmd = (uint32_t)(sl->reg.dma_address + at);
			sl->task[sl->ntask].regcmd_count = (uint32_t)words;
			sl->ntask++;
		}
		inoff += UP((size_t)h * kp, 256);
		woff += (size_t)cn * kp;
		ooff += (size_t)h * cn * 4;
	}
	return 0;
}

/* room for the largest round in the first `slots` slots, before any job runs */
static int make_room(struct run *r, unsigned slots)
{
	const struct gemm_mat *t = r->t;
	unsigned h = UP(rows_of(r, 0), 4u), i, j, s;

	r->inlen = 0;
	for (s = 0; s < t->slices; s++) {
		struct rk3588_mm mm = mm_of(h, UP(slice_k(t, s), 32u), UP(t->n, 32u));

		/* the tile for this many rows fits a shorter round too */
		r->ntile[s] = rk3588_max_tile_n(&mm);
		if (!r->ntile[s])
			return -1;
		r->inlen += UP((size_t)h * mm.k, 256);
	}
	for (i = 0; i < r->d->cores; i++) {
		struct charsiu_device *dev = r->d->core[i].dev;
		unsigned want = 0;

		if (!t->cn[i])
			continue;
		for (s = 0; s < t->slices; s++)
			want += (t->cn[i] + r->ntile[s] - 1) / r->ntile[s];
		for (j = 0; j < slots; j++) {
			struct slot *sl = &r->d->core[i].slot[j];

			sl->ib = gemm_bo_class(dev, sl->in, r->inlen + MARGIN);
			sl->ob = gemm_bo_class(dev, sl->out, (size_t)h * t->cn[i] * 4 * t->slices + MARGIN);
			if (!sl->ib || !sl->ob || gemm_task_need(dev, sl, want, TASK_BYTES))
				return -1;
		}
	}
	return 0;
}

/*
 * One piece of the CPU's work beside a running round: a block of rows of
 * r->sum's output, or of r->pack's input and streams. They are for different
 * slots, or for a slot whose job has ended.
 */
static void work_item(void *v, size_t it)
{
	struct run *r = v;
	const struct gemm_mat *t = r->t;
	unsigned i, m, h, s, j;
	size_t at = 0;

	if (r->sum >= 0)
		for (i = 0; i < r->d->cores; i++) {
			const uint8_t *a = r->a + (size_t)r->sum * MMAX * t->k;
			int32_t *c = r->c + (size_t)r->sum * MMAX * t->n;
			unsigned y, end;

			if (it >= r->items[i]) {
				it -= r->items[i];
				continue;
			}
			m = rows_of(r, r->sum);
			end = MIN(((unsigned)it + 1) * r->step[i], m);
			for (y = (unsigned)it * r->step[i]; y < end; y += BLOCK)
				sum_rows(r, i, r->d->core[i].slot[r->sum & 1].ob->map, UP(m, 4u), a, y,
					 MIN(y + BLOCK, end), c);
			return;
		}
	i = (unsigned)(it / (t->slices + 1));
	s = (unsigned)(it % (t->slices + 1));
	if (!t->cn[i])
		return;
	m = rows_of(r, r->pack);
	h = UP(m, 4u);
	if (s == t->slices) {
		if (write_streams(r, i, &r->d->core[i].slot[r->pack & 1], h))
			__atomic_store_n(&r->bad, 1, __ATOMIC_RELAXED);
	} else {
		for (j = 0; j < s; j++)
			at += UP((size_t)h * UP(slice_k(t, j), 32u), 256);
		pack_input(r->a + (size_t)r->pack * MMAX * t->k + s * KSLICE, r->flip, t->k, m, h, slice_k(t, s),
			   UP(slice_k(t, s), 32u), (uint8_t *)r->d->core[i].slot[r->pack & 1].ib->map + at);
	}
	gemm_drain();
}

/* sum one round and pack another; -1 for either: none */
static void work(struct run *r, const struct gemm_par *par, long sum, long pack)
{
	size_t n = 0, cells = 0;
	unsigned i;

	r->sum = sum;
	r->pack = pack;
	for (i = 0; sum >= 0 && i < r->d->cores; i++) {
		unsigned m = rows_of(r, sum), cn = r->t->cn[i];

		r->step[i] = cn ? UP(MIN(ITEM_CELLS / cn + 1, MMAX), BLOCK) : MMAX;
		r->items[i] = cn ? (m + r->step[i] - 1) / r->step[i] : 0;
		n += r->items[i];
		cells += (size_t)m * cn * r->t->slices;
	}
	if (pack >= 0) {
		n += (size_t)r->d->cores * (r->t->slices + 1);
		cells += r->inlen;
	}
	/* a few microseconds of work are not worth waking a thread for */
	gemm_spread(cells < ITEM_CELLS ? NULL : par, work_item, r, n);
}

/* one core: wait for round r->wait, then start round r->start; -1: not that */
static void turn_core(void *v, size_t i)
{
	struct run *r = v;
	struct core *co = &r->d->core[i];
	struct slot *sl;

	if (r->wait >= 0 && co->busy) {
		co->busy = 0;
		if (charsiu_bo_prep(co->dev, co->slot[r->wait & 1].ob, WAIT_NS))
			__atomic_store_n(&r->bad, 1, __ATOMIC_RELAXED);
	}
	if (r->start < 0 || !r->t->cn[i] || __atomic_load_n(&r->bad, __ATOMIC_RELAXED))
		return;
	sl = &co->slot[r->start & 1];
	if (gemm_start(co, sl, r->t->wt[i].handle))
		__atomic_store_n(&r->bad, 1, __ATOMIC_RELAXED);
}

/* each core on a thread of its own: three system calls that wait for nothing in common */
static int turn(struct run *r, const struct gemm_par *par, long wait, long start)
{
	r->wait = wait;
	r->start = start;
	gemm_spread(par, turn_core, r, r->d->cores);
	return r->bad;
}

int gemm_run(struct gemm_dev *d, const struct gemm_mat *t, const uint8_t *a, uint8_t flip, unsigned m,
	     const struct gemm_zero *z, int32_t *c, const struct gemm_par *par)
{
	struct run r;
	uint64_t now = gemm_now();
	long i;

	if (d->dead)
		return -1;
	if (!m)
		return 0;
	memset(&r, 0, sizeof(r));
	r.d = d;
	r.t = t;
	r.a = a;
	r.flip = flip;
	r.m = m;
	r.z = z;
	r.c = c;
	r.rounds = (m + MMAX - 1) / MMAX;
	r.bad = make_room(&r, r.rounds > 1 ? 2 : 1);
	if (!r.bad) {
		work(&r, par, -1, 0);
		gemm_lap(GEMM_PACK, &now);
		turn(&r, par, -1, 0);
		gemm_lap(GEMM_SUBMIT, &now);
		if (r.rounds > 1 && !r.bad)
			work(&r, par, -1, 1);
		gemm_lap(GEMM_PACK, &now);
	}
	for (i = 0; i < (long)r.rounds && !r.bad; i++) {
		if (turn(&r, par, i, i + 1 < (long)r.rounds ? i + 1 : -1))
			break;
		gemm_lap(GEMM_WAIT, &now);
		work(&r, par, i, i + 2 < (long)r.rounds ? i + 2 : -1);
		gemm_lap(GEMM_SUM, &now);
	}
	if (!r.bad)
		return 0;
	/* every job that started is waited for, also after a failure */
	for (i = 0; i < (long)d->cores; i++)
		if (d->core[i].busy) {
			d->core[i].busy = 0;
			(void)charsiu_bo_prep(d->core[i].dev, d->core[i].slot[0].ob, WAIT_NS);
		}
	d->dead = 1;
	return -1;
}

/* ---- the CPU ------------------------------------------------------------- */

struct cpu_run {
	const int8_t *q;
	const uint8_t *a;
	uint8_t flip;
	unsigned n, k, rows, cols;      /* rows and columns an item */
	size_t m, across;               /* items beside each other */
	const struct gemm_zero *z;
	int32_t *c;
	void (*fn)(const struct cpu_run *u, unsigned o0, unsigned o1, size_t r0, size_t r1);
};

static void cpu_plain(const struct cpu_run *u, unsigned o0, unsigned o1, size_t r0, size_t r1)
{
	size_t r;
	unsigned o, i;

	for (r = r0; r < r1; r++)
		for (o = o0; o < o1; o++) {
			const int8_t *y = u->q + (size_t)o * u->k;
			const uint8_t *x = u->a + r * u->k;
			int32_t s = 0;

			for (i = 0; i < u->k; i++)
				s += (int8_t)(x[i] ^ u->flip) * y[i];
			u->c[r * u->n + o] = s;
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

/* as cpu_dot() below, for a CPU without SDOT. Each half of 16 products is added up in pairs, which int16 holds */
static void cpu_neon(const struct cpu_run *u, unsigned o0, unsigned o1, size_t r0, size_t r1)
{
	const int8x16_t f = vreinterpretq_s8_u8(vdupq_n_u8(u->flip));
	unsigned k = u->k, o, i;
	size_t r;

	for (r = r0; r < r1; r++) {
		const uint8_t *x = u->a + r * k;

		for (o = o0; o < o1; o++) {
			const int8_t *y = u->q + (size_t)o * k;
			int32x4_t s = vdupq_n_s32(0), t = vdupq_n_s32(0);
			int32_t v;

			for (i = 0; i + 16 <= k; i += 16) {
				int8x16_t a = veorq_s8(vreinterpretq_s8_u8(vld1q_u8(x + i)), f), b = vld1q_s8(y + i);

				s = vpadalq_s16(s, vmull_s8(vget_low_s8(a), vget_low_s8(b)));
				t = vpadalq_s16(t, vmull_high_s8(a, b));
			}
			v = vaddvq_s32(vaddq_s32(s, t));
			for (; i < k; i++)
				v += (int8_t)(x[i] ^ u->flip) * y[i];
			u->c[r * u->n + o] = v;
		}
	}
}

/* four outputs at a time, so a row of a is read once for them */
__attribute__((target("arch=armv8.2-a+dotprod")))
static void cpu_dot(const struct cpu_run *u, unsigned o0, unsigned o1, size_t r0, size_t r1)
{
	const int8x16_t f = vreinterpretq_s8_u8(vdupq_n_u8(u->flip));
	unsigned k = u->k, o, i, j;
	size_t r;

	for (r = r0; r < r1; r++) {
		const uint8_t *x = u->a + r * k;

		for (o = o0; o < o1; o += 4) {
			unsigned w = MIN(o1 - o, 4);
			const int8_t *y[4];
			int32x4_t s[4];

			for (j = 0; j < 4; j++) {
				y[j] = u->q + (size_t)(o + (j < w ? j : 0)) * k;
				s[j] = vdupq_n_s32(0);
			}
			for (i = 0; i + 16 <= k; i += 16) {
				int8x16_t v = veorq_s8(vreinterpretq_s8_u8(vld1q_u8(x + i)), f);

				s[0] = vdotq_s32(s[0], v, vld1q_s8(y[0] + i));
				s[1] = vdotq_s32(s[1], v, vld1q_s8(y[1] + i));
				s[2] = vdotq_s32(s[2], v, vld1q_s8(y[2] + i));
				s[3] = vdotq_s32(s[3], v, vld1q_s8(y[3] + i));
			}
			for (j = 0; j < w; j++) {
				int32_t t = vaddvq_s32(s[j]);
				unsigned e;

				for (e = i; e < k; e++)
					t += (int8_t)(x[e] ^ u->flip) * y[j][e];
				u->c[r * u->n + o + j] = t;
			}
		}
	}
}
#endif

int gemm_cpu_only;

int gemm_cpu_kind(void)
{
	int kind = GEMM_CPU_PLAIN;

#if defined(__aarch64__)
	kind = has_dotprod() ? GEMM_CPU_DOT : GEMM_CPU_NEON;
#endif
	return gemm_cpu_only && gemm_cpu_only < kind ? gemm_cpu_only : kind;
}

static void cpu_item(void *v, size_t it)
{
	const struct cpu_run *u = v;
	const uint32_t *col = u->z ? u->z->col : NULL;
	const int32_t *zb = u->z ? u->z->zb : NULL;
	unsigned o0 = (unsigned)(it % u->across) * u->cols, o1 = MIN(o0 + u->cols, u->n), o;
	size_t r0 = it / u->across * u->rows, r1 = MIN(r0 + u->rows, u->m), r;

	u->fn(u, o0, o1, r0, r1);
	for (r = r0; (col || zb) && r < r1; r++) {
		uint32_t s = zb ? (uint32_t)row_sum(u->a + r * u->k, u->flip, u->k) : 0;
		int32_t *c = u->c + r * u->n;

		for (o = o0; o < o1; o++)
			c[o] = (int32_t)((uint32_t)c[o] + (col ? col[o] : 0) - (zb ? (uint32_t)zb[o] * s : 0));
	}
}

void gemm_cpu(const int8_t *q, unsigned n, unsigned k, const uint8_t *a, uint8_t flip, size_t m,
	      const struct gemm_zero *z, int32_t *c, const struct gemm_par *par)
{
	struct cpu_run u;

	if (!m || !n)
		return;
	memset(&u, 0, sizeof(u));
	u.q = q;
	u.n = n;
	u.k = k;
	u.a = a;
	u.flip = flip;
	u.m = m;
	u.z = z;
	u.c = c;
	u.rows = 64;
	u.cols = UP(CPU_BYTES / k + 1, 16u);
	u.across = (n + u.cols - 1) / u.cols;
	u.fn = cpu_plain;
#if defined(__aarch64__)
	if (gemm_cpu_kind() != GEMM_CPU_PLAIN)
		u.fn = gemm_cpu_kind() == GEMM_CPU_DOT ? cpu_dot : cpu_neon;
#endif
	gemm_spread(par, cpu_item, &u, u.across * ((m + u.rows - 1) / u.rows));
}
