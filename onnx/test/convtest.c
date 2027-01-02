/*
 * convtest.c - npu_conv.c against the CPU
 *
 *   convtest           on any machine: a 1x1 kernel's stream is charsiu's own
 *                      for the matrix product, word for word; every other
 *                      stream is read back by a simulator that takes sizes,
 *                      strides and addresses from the registers alone
 *                      (conv_sim.h); and conv_layer.c's rounding to 8 bits
 *                      is that of its plain C
 *   convtest --board   on an RK3588: the same shapes on the NPU, every output
 *                      compared. Stops at the first job that does not end
 *   convtest --bench   on an RK3588: milliseconds of whole layers, the NPU with
 *                      one core and with all, and what of it is the CPU's work
 *
 *   convtest --sweep   on an RK3588: what CNA_CONV_CON2's FEATURE_GRAINS must
 *                      be (npu_conv.c, grains). Three shapes are known to fail
 *                      with one value each: those first, as controls that must
 *                      fail, then with the provider's value, which must not,
 *                      100 times each on one core and on three. Then thousands
 *                      of shapes with the provider's value, each four times
 *                      with another image, because the error comes and goes:
 *                      every border, and narrow and tall images
 *
 *   convtest --soak N  on an RK3588: for N minutes, or N runs if an r follows
 *                      the number (--soak 500000r), rounds of those three shapes
 *                      and 200 random ones, each four times, one round on one
 *                      core and the next on three. Stops only at a job that
 *                      does not end. CONVTEST_SEED: the shapes of another run
 *
 *   convtest --cpu     what the CPU's side of the provider's check takes, in
 *                      microseconds, on each of the machine's CPUs and with
 *                      each loop npu_gemm.c has. Needs the NPU only to open
 *
 * CONVTEST_GRAINS: for --board, --bench and --soak another value, for --sweep a
 * list of values instead of all that: full (the provider's), rows (the task's
 * and one), mesa, most (the larger of these two), vendor, or a number. CONVTEST_EVERY=n: of the sweep's shapes each nth.
 *
 * The simulator says that the program is what this file means by it, not that
 * the chip agrees: that is --board's question.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "charsiu.h"
#include "charsiu_rk3588.h"
#include "conv_layer.h"
#include "conv_sim.h"

#define UP(v, a)  (((v) + (a) - 1) / (a) * (a))
#define TASKS     256u
#define MARGIN    32768u
#define WAIT_NS   2000000000ll

static uint32_t seed = 1;

static uint32_t rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return seed;
}

static double ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static const char *name(const struct conv_shape *s)
{
	static char b[160];

	snprintf(b, sizeof(b), "%ux%ux%u, %u kernels %ux%u, stride %u %u, borders %u %u %u %u", s->c, s->h, s->w, s->n,
		 s->kh, s->kw, s->sy, s->sx, s->pt, s->pl, s->pb, s->pr);
	return b;
}

/* ---- one shape ------------------------------------------------------------ */

static uint8_t *image;
static int8_t *kernels;
static int32_t *want, *got;

static void fill(const struct conv_shape *s)
{
	size_t a = (size_t)s->c * s->h * s->w, k = (size_t)s->n * s->c * s->kh * s->kw;
	unsigned oh, ow;

	conv_ok(s, &oh, &ow);
	image = realloc(image, a);
	kernels = realloc(kernels, k);
	want = realloc(want, (size_t)oh * ow * 4);
	got = realloc(got, (size_t)oh * ow * 4);
	while (a--)
		image[a] = (uint8_t)rnd();
	while (k--)
		kernels[k] = (int8_t)rnd();
}

/* the output in raw against the CPU; every `step`th channel */
static int same(const struct conv_shape *s, const int32_t *raw, uint8_t flip, int8_t pad, unsigned step)
{
	unsigned oh, ow, bad = 0;
	size_t first = 0;

	conv_ok(s, &oh, &ow);
	for (unsigned o = 0; o < s->n; o += step) {
		conv_cpu(s, image, flip, pad, kernels, o, want);
		conv_get_out(s, raw, o, 0, got);
		for (size_t i = 0; i < (size_t)oh * ow; i++)
			if (want[i] != got[i] && !bad++)
				first = ((size_t)o << 32) | i;
	}
	if (bad)
		printf("      %u wrong, the first at channel %u, row %u, column %u\n", bad, (unsigned)(first >> 32),
		       (unsigned)(first & 0xffffffff) / ow, (unsigned)(first & 0xffffffff) % ow);
	return !bad;
}

static int desk(const struct conv_shape *s, uint8_t flip, int8_t pad)
{
	static struct conv_task t[TASKS];
	unsigned oh, ow, cn = UP(s->n, 32u), n;
	size_t in = 4096, wt, out, size;
	uint64_t w[CONV_WORDS];
	uint8_t *mem;
	int ok;

	if (!conv_ok(s, &oh, &ow) || !(n = conv_plan(s, cn, t, TASKS)))
		return printf("FAIL  %s: cannot be cut\n", name(s)), 0;
	fill(s);
	wt = UP(in + conv_in_bytes(s), 4096);
	out = UP(wt + conv_wt_bytes(s, cn), 4096);
	size = out + conv_out_bytes(s, cn);
	mem = malloc(size);
	memset(mem, 0x5a, size);
	conv_pack_in(s, image, flip, 0, UP(s->c, 32u), mem + in);
	conv_pack_wt(s, kernels, 0, cn, mem + wt);
	for (unsigned i = 0; i < n; i++) {
		size_t words = conv_emit(s, &t[i], (uint32_t)in, (uint32_t)wt, (uint32_t)out, pad, w, CONV_WORDS);
		const char *why = "no stream";
		struct conv_sim c;

		if (words && conv_sim_read(w, words, &c, &why)) {
			if (c.in + c.in_len > size || c.wt + c.wt_len > size || c.out + c.out_len > size)
				why = "it leaves its buffers";
			else
				why = conv_sim_run(&c, mem + c.in, mem + c.wt, mem + c.out) ? NULL : "out of memory";
		}

		if (why)
			return printf("FAIL  %s, task %u of %u: %s\n", name(s), i, n, why), free(mem), 0;
	}
	ok = same(s, (int32_t *)(mem + out), flip, pad, 1);
	printf("%s  %s: %u tasks\n", ok ? "ok  " : "FAIL", name(s), n);
	free(mem);
	return ok;
}

/* the rounding to 8 bits: random cells, halves, and the ends of int32 */
static int requant(void)
{
	enum { N = 4096 + 7 };
	static const float scales[] = { 0.5f, 0.25f, 0.0123f, 1.0f, 3.7e-5f, 1e-9f, 7.0f, 1e30f };
	static int32_t v[N];
	static uint8_t a[N], b[N];
	unsigned bad = 0;

	for (unsigned i = 0; i < 8 * 2 * 3; i++) {
		int sign = i / 8 % 2;
		int32_t zero = (i / 16 == 0 ? 0 : i / 16 == 1 ? 255 : 100) - (sign ? 128 : 0);

		for (unsigned j = 0; j < N; j++)
			v[j] = j % 3 == 0 ? (int32_t)rnd() : j % 3 == 1 ? (int32_t)(rnd() % 2048) - 1024 : (int32_t)rnd() >> 12;
		v[0] = INT32_MIN;
		v[1] = INT32_MAX;
		v[2] = 0;
		conv_requant(v, N, scales[i % 8], zero, sign, a);
		conv_requant_c(v, N, scales[i % 8], zero, sign, b);
		bad += memcmp(a, b, N) != 0;
	}
	/* half to even */
	for (int32_t j = 0; j < 16; j++)
		v[j] = j - 8;
	conv_requant_c(v, 16, 0.5f, 0, 1, a);
	bad += memcmp(a, (const int8_t[16]){ -4, -4, -3, -2, -2, -2, -1, 0, 0, 0, 1, 2, 2, 2, 3, 4 }, 16) != 0;
	printf("%s  rounding to 8 bits: %u wrong\n", bad ? "FAIL" : "ok  ", bad);
	return !bad;
}

/* a 1x1 kernel is a matrix product: charsiu's words */
static int as_charsiu(unsigned w, unsigned h, unsigned k, unsigned n)
{
	struct conv_shape s = { k, h, w, n, 1, 1, 1, 1, 0, 0, 0, 0 };
	struct conv_task t = { 0, h, 0, n };
	uint64_t a[CONV_WORDS], b[CONV_WORDS];
	struct rk3588_mm mm;
	size_t x, y;

	memset(&mm, 0, sizeof(mm));
	mm.w = w; mm.h = h; mm.k = k; mm.n = n;
	mm.input_zp = mm.weight_zp = mm.output_zp = 0x80;
	mm.input_scale = mm.weight_scale = mm.output_scale = 1.0f;
	mm.out_i32 = mm.in_slack = 1;
	mm.input_addr = 0x1000; mm.weight_addr = 0x200000; mm.output_addr = 0x400000;
	/* charsiu's rows, which npu_conv.c does not use: the other words are what is compared */
	conv_tune.grains = CONV_GRAINS_ROWS;
	x = conv_emit(&s, &t, 0x1000, 0x200000, 0x400000, 0, a, CONV_WORDS);
	conv_tune.grains = CONV_GRAINS_FULL;
	y = rk3588_emit_matmul(&mm, b, CONV_WORDS);
	if (x && x == y && !memcmp(a, b, x * 8))
		return printf("ok    1x1, %ux%u, %u channels, %u kernels: charsiu's %zu words\n", w, h, k, n, x), 1;
	printf("FAIL  1x1, %ux%u, %u channels, %u kernels: %zu words, charsiu %zu\n", w, h, k, n, x, y);
	for (size_t i = 0; i < x && i < y; i++)
		if (a[i] != b[i])
			printf("      word %zu: %016llx, charsiu %016llx\n", i, (unsigned long long)a[i], (unsigned long long)b[i]);
	return 0;
}

/* ---- the board ------------------------------------------------------------ */

#define CORES 3u

struct unit {
	struct charsiu_device *dev;
	struct charsiu_bo in, wt, out, reg;
	struct charsiu_task task[TASKS];
	unsigned n0, cn, tasks;
};

static struct unit unit[CORES];

static int need(struct charsiu_device *dev, struct charsiu_bo *bo, size_t size)
{
	if (bo->handle && bo->size >= size)
		return 1;
	if (bo->handle)
		charsiu_bo_free(dev, bo);
	memset(bo, 0, sizeof(*bo));
	return !charsiu_bo_alloc(dev, size + size / 4, bo) && bo->map && bo->dma_address + bo->size <= 1ull << 32;
}

/* times: packing, the NPU, reading the output back. 0 if a job failed */
static int board(const struct conv_shape *s, unsigned cores, uint8_t flip, int8_t pad, int check, double *times)
{
	static struct conv_task t[TASKS];
	unsigned oh, ow, groups = (s->n + 31) / 32, i, j;
	double t0, t1, t2;

	if (!conv_ok(s, &oh, &ow))
		return 0;
	if (cores > groups)
		cores = groups;
	for (i = 0; i < cores; i++) {
		struct unit *u = &unit[i];

		u->n0 = groups * i / cores * 32;
		u->cn = groups * (i + 1) / cores * 32 - u->n0;
		u->tasks = conv_plan(s, u->cn, t, TASKS);
		if (!u->tasks || !need(u->dev, &u->in, conv_in_bytes(s) + MARGIN) ||
		    !need(u->dev, &u->wt, conv_wt_bytes(s, u->cn) + MARGIN) ||
		    !need(u->dev, &u->out, conv_out_bytes(s, u->cn) + MARGIN) || !need(u->dev, &u->reg, TASKS * CONV_WORDS * 8))
			return printf("      no buffers\n"), 0;
		if (charsiu_bo_prep(u->dev, &u->wt, WAIT_NS) || charsiu_bo_prep(u->dev, &u->reg, WAIT_NS) ||
		    charsiu_bo_prep(u->dev, &u->in, WAIT_NS))
			return 0;
		conv_pack_wt(s, kernels, u->n0, u->cn, u->wt.map);
		memset(u->reg.map, 0, u->reg.size);
		for (j = 0; j < u->tasks; j++) {
			size_t at = (size_t)j * CONV_WORDS * 8;

			u->task[j].regcmd = (uint32_t)(u->reg.dma_address + at);
			u->task[j].regcmd_count = (uint32_t)conv_emit(s, &t[j], (uint32_t)u->in.dma_address,
				(uint32_t)u->wt.dma_address, (uint32_t)u->out.dma_address, pad,
				(uint64_t *)((uint8_t *)u->reg.map + at), CONV_WORDS);
			if (!u->task[j].regcmd_count)
				return 0;
		}
		if (check) {
			if (charsiu_bo_prep(u->dev, &u->out, WAIT_NS))
				return 0;
			memset(u->out.map, 0x5a, conv_out_bytes(s, u->cn));
			charsiu_bo_fini(u->dev, &u->out);
		}
		charsiu_bo_fini(u->dev, &u->wt);
		charsiu_bo_fini(u->dev, &u->reg);
	}
	t0 = ms();
	for (i = 0; i < cores; i++) {
		if (i)
			memcpy(unit[i].in.map, unit[0].in.map, conv_in_bytes(s));
		else
			conv_pack_in(s, image, flip, 0, UP(s->c, 32u), unit[0].in.map);
		charsiu_bo_fini(unit[i].dev, &unit[i].in);
	}
	t1 = ms();
	for (i = 0; i < cores; i++) {
		struct unit *u = &unit[i];
		uint32_t ins[2] = { u->in.handle, u->wt.handle }, outs[1] = { u->out.handle };
		struct charsiu_joblist job;

		memset(&job, 0, sizeof(job));
		job.tasks = u->task;
		job.task_count = u->tasks;
		job.in_handles = ins;
		job.in_count = 2;
		job.out_handles = outs;
		job.out_count = 1;
		if (charsiu_submit_jobs(u->dev, &job, 1))
			return printf("      the job was refused\n"), 0;
	}
	for (i = 0; i < cores; i++)
		if (charsiu_bo_prep(unit[i].dev, &unit[i].out, WAIT_NS))
			return printf("      the job did not end\n"), 0;
	t2 = ms();
	for (i = 0; !check && i < cores; i++)
		for (j = 0; j < unit[i].cn && unit[i].n0 + j < s->n; j++)
			conv_get_out(s, unit[i].out.map, j, 0, got);
	if (times) {
		times[0] += t1 - t0;
		times[1] += t2 - t1;
		times[2] += ms() - t2;
	}
	for (i = 0; check && i < cores; i++) {
		struct conv_shape part = *s;
		int8_t *all = kernels;
		int ok;

		part.n = s->n - unit[i].n0 < unit[i].cn ? s->n - unit[i].n0 : unit[i].cn;
		kernels += (size_t)unit[i].n0 * s->c * s->kh * s->kw;
		ok = same(&part, unit[i].out.map, flip, pad, part.n > 64 ? 7 : 1);
		kernels = all;
		if (!ok)
			return -1;
	}
	return 1;
}

/* ---- */

/* c, h, w, n, kernel, strides, borders: one thing more at a time */
static const struct conv_shape shapes[] = {
	{ 32, 8, 8, 32, 1, 1, 1, 1, 0, 0, 0, 0 },
	{ 32, 8, 8, 32, 3, 3, 1, 1, 0, 0, 0, 0 },
	{ 32, 8, 8, 32, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 32, 8, 8, 32, 3, 3, 2, 2, 1, 1, 1, 1 },
	{ 32, 8, 8, 32, 3, 3, 2, 2, 0, 0, 1, 1 },
	{ 32, 16, 12, 64, 5, 5, 1, 1, 2, 2, 2, 2 },
	{ 64, 9, 20, 32, 1, 7, 1, 1, 0, 3, 0, 3 },
	{ 64, 20, 9, 32, 7, 1, 1, 1, 3, 0, 3, 0 },
	{ 3, 32, 32, 16, 3, 3, 2, 2, 1, 1, 1, 1 },
	{ 1, 28, 28, 6, 5, 5, 1, 1, 2, 2, 2, 2 },
	{ 24, 7, 7, 40, 3, 3, 1, 2, 1, 1, 1, 1 },
	{ 32, 300, 4, 32, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 32, 3, 700, 32, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 96, 1, 33, 64, 1, 9, 1, 1, 0, 4, 0, 4 },
	{ 86, 29, 12, 38, 3, 3, 2, 1, 2, 0, 0, 1 },
	{ 20, 200, 9, 32, 7, 7, 2, 2, 6, 3, 6, 3 },
	{ 64, 40, 40, 64, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 64, 80, 80, 64, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 128, 28, 28, 256, 3, 3, 2, 2, 1, 1, 1, 1 },
	{ 256, 14, 14, 320, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 3, 224, 224, 64, 7, 7, 2, 2, 3, 3, 3, 3 },
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* ---- the sweep ------------------------------------------------------------- */

/* channels, width: one with the case that failed, one with rows over 16 pixels, one with fewer channels */
static const unsigned forms[][2] = { { 86, 12 }, { 86, 20 }, { 38, 12 } };
static const unsigned tall[] = { 2, 3, 5, 7 }, heights[] = { 9, 29, 150 };

enum { KERNELS = 38, KERNELS_MOST = 128, TIMES = 4, MANY = 100 };

/* wrong runs, and those of them that the provider's check of each task's first rows saw */
static unsigned long long all_wrong, all_caught;

/* one shape, several times; -1: a job failed. Else how many runs had a wrong cell */
static int sweep_one(struct gemm_dev *d, const struct conv_shape *s, unsigned times)
{
	static uint32_t add[KERNELS_MOST];
	const struct conv_cells x = { add, NULL, NULL, 0, 0 };
	size_t in = (size_t)s->c * s->h * s->w, cells;
	unsigned oh, ow, wrong[MANY] = { 0 }, runs = 0, caught = 0, c0 = ~0u, c1 = 0;
	struct conv_mat *t;
	static int8_t *q;
	int bad = 0;
	char *rows;

	fill(s);
	if (!conv_ok(s, &oh, &ow) || !(t = conv_pack(d, s, kernels)))
		return printf("FAIL  %s: cannot be packed\n", name(s)), -1;
	q = realloc(q, (size_t)s->n * s->c * s->kh * s->kw);
	conv_turn(s, kernels, q);
	cells = (size_t)s->n * oh * ow;
	want = realloc(want, cells * 4);
	got = realloc(got, cells * 4);
	rows = calloc(oh, 1);
	for (unsigned k = 0; k < times && !bad; k++) {
		int8_t pad = (int8_t)rnd();

		for (size_t i = 0; i < in; i++)
			image[i] = (uint8_t)rnd();
		memset(got, 0x5a, cells * 4);
		struct conv_check check = { 0, 0, 0 };

		if (conv_layer_cpu(s, q, image, 0x80, pad, &x, want, NULL) ||
		    (conv_run(d, t, image, 0x80, pad, &x, got, &check, NULL) && !check.wrong)) {
			printf("FAIL  %s: the job failed\n", name(s));
			bad = -1;
			break;
		}
		for (size_t i = 0; i < cells; i++)
			if (want[i] != got[i]) {
				unsigned col = (unsigned)(i % ow);

				wrong[k]++;
				rows[i / ow % oh] = 1;
				c0 = col < c0 ? col : c0;
				c1 = col > c1 ? col : c1;
			}
		runs += wrong[k] != 0;
		caught += wrong[k] && check.wrong;
		if (check.wrong && !wrong[k]) {
			printf("FAIL  %s: the check of the first rows found an error where there is none\n", name(s));
			bad = -1;
		}
	}
	all_wrong += runs;
	all_caught += caught;
	if (runs) {
		printf("wrong %s, output %u x %u: %u of %u runs, cells", name(s), oh, ow, runs, times);
		for (unsigned k = 0; k < times && k < 8; k++)
			printf(" %u", wrong[k]);
		printf("%s; the provider's check saw %u; columns %u to %u; rows", times > 8 ? " ..." : "", caught, c0, c1);
		for (unsigned y = 0, n = 0; y < oh; y++)
			if (rows[y] && n++ < 12)
				printf(" %u", y);
			else if (rows[y] && n == 13)
				printf(" ...");
		printf("\n");
	}
	free(rows);
	conv_unpack(d, t);
	fflush(stdout);
	return bad ? bad : (int)runs;
}

/* CONVTEST_EVERY: 1 if this shape is one of them */
static int mine(void)
{
	static unsigned every, at;

	if (!every) {
		const char *e = getenv("CONVTEST_EVERY");

		every = e && atoi(e) > 0 ? (unsigned)atoi(e) : 1;
	}
	return at++ % every == 0;
}

/* every border with one setting; the number of cases that were wrong, -1: a job failed */
static int borders(struct gemm_dev *d, const char *what)
{
	int all = 0, cases = 0;

	printf("---- every border, %s\n", what);
	for (unsigned f = 0; f < COUNT(forms); f++) {
		unsigned hit[COUNT(tall)][4][7] = { { { 0 } } }, of[COUNT(tall)][4][7] = { { { 0 } } }, any = 0;

		for (unsigned k = 0; k < COUNT(tall); k++)
			for (unsigned i = 0; i < 3 * COUNT(heights) * tall[k] * tall[k]; i++) {
				unsigned kh = tall[k], top = i % kh, bottom = i / kh % kh, j = i / kh / kh;
				struct conv_shape s = { forms[f][0], heights[j % COUNT(heights)], forms[f][1], KERNELS, kh, 3,
							j / COUNT(heights) + 1, 1, top, 0, bottom, 1 };
				int r;

				if (!mine())
					continue;
				r = sweep_one(d, &s, TIMES);
				if (r < 0)
					return -1;
				of[k][s.sy][top]++;
				hit[k][s.sy][top] += r > 0;
				any += r > 0;
				cases++;
			}
		printf("%u channels, %u wide: %u cases wrong%s\n", forms[f][0], forms[f][1], any, any ? ", by kernel, stride, top border:" : "");
		for (unsigned k = 0; k < COUNT(tall); k++)
			for (unsigned y = 1; y < 4; y++)
				for (unsigned p = 0; p < tall[k]; p++)
					if (hit[k][y][p])
						printf("  kernel %u, stride %u, top %u: %u of %u\n", tall[k], y, p, hit[k][y][p], of[k][y][p]);
		fflush(stdout);
		all += (int)any;
	}
	printf("every border, %s: %d of %d cases wrong\n", what, all, cases);
	return all;
}

/* narrow and tall images with one setting; as borders() */
static int narrow(struct gemm_dev *d, const char *what)
{
	static const unsigned set[][5] = {
		{ 1, 2, 4, 8 }, { 40, 64, 128, 129, 300 }, { 1, 16, 32, 86 }, { 1, 3, 5, 7 }, { 1, 2, 3 }
	};
	static const unsigned len[] = { 4, 5, 4, 4, 3 };
	static const char *const label[] = { "width", "rows", "channels", "kernel", "stride" };
	unsigned hit[COUNT(len)][5] = { { 0 } }, of[COUNT(len)][5] = { { 0 } }, all = 0, cases = 0;

	printf("---- narrow and tall, %s\n", what);
	for (unsigned i = 0; i < 4 * 5 * 4 * 4 * 3; i++) {
		unsigned at[COUNT(len)], j = i;

		for (unsigned k = 0; k < COUNT(len); k++) {
			at[k] = j % len[k];
			j /= len[k];
		}
		/* the top border: none, half the kernel, all but a row; the bottom one: none, all but a row */
		for (unsigned b = 0; b < 6; b++) {
			unsigned kh = set[3][at[3]], kw = kh > 1 ? 3 : 1;
			unsigned top = b % 3 == 0 ? 0 : b % 3 == 1 ? kh / 2 : kh - 1, bottom = b / 3 ? kh - 1 : 0;
			struct conv_shape s = { set[2][at[2]], set[1][at[1]], set[0][at[0]], KERNELS, kh, kw, set[4][at[4]], 1,
						top, kw / 2, bottom, kw / 2 };
			int r;

			if ((kh == 1 && b) || !mine())
				continue;
			r = sweep_one(d, &s, TIMES);
			if (r < 0)
				return -1;
			for (unsigned k = 0; k < COUNT(len); k++) {
				of[k][at[k]]++;
				hit[k][at[k]] += r > 0;
			}
			all += r > 0;
			cases++;
		}
	}
	for (unsigned k = 0; all && k < COUNT(len); k++) {
		printf("  by %s:", label[k]);
		for (unsigned i = 0; i < len[k]; i++)
			printf(" %u: %u of %u%s", set[k][i], hit[k][i], of[k][i], i + 1 < len[k] ? "," : "\n");
	}
	printf("narrow and tall, %s: %u of %u cases wrong\n", what, all, cases);
	fflush(stdout);
	return (int)all;
}

/* wrong with the task's rows + 1, with Mesa's number, and once in four runs with the larger of them */
static const struct conv_shape known[3] = {
	{ 86, 29, 12, KERNELS, 3, 3, 2, 1, 2, 0, 2, 1 },
	{ 32, 300, 4, 32, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 32, 300, 8, KERNELS, 5, 3, 2, 1, 2, 1, 0, 1 },
};

/* one of them, many times over: how many were wrong, -1: a job failed */
static int again(struct gemm_dev *d, unsigned i, unsigned cores, const char *what)
{
	int r = sweep_one(d, &known[i], MANY);

	if (r >= 0)
		printf("known shape %u, %s, %u core%s: %d of %d runs wrong\n", i + 1, what, cores, cores > 1 ? "s" : "", r, MANY);
	fflush(stdout);
	return r;
}

/* CONVTEST_GRAINS's word into conv_tune */
static int grains_word(const char *p)
{
	static const struct { const char *name; int value; } words[] = {
		{ "full", CONV_GRAINS_FULL }, { "most", CONV_GRAINS_MOST }, { "rows", CONV_GRAINS_ROWS }, { "mesa", CONV_GRAINS_MESA },
		{ "vendor", CONV_GRAINS_VENDOR },
	};

	for (unsigned i = 0; i < COUNT(words); i++)
		if (!strcmp(p, words[i].name)) {
			conv_tune.grains = words[i].value;
			return 1;
		}
	conv_tune.grains = atoi(p);
	if (conv_tune.grains >= 1 && conv_tune.grains <= 1023)
		return 1;
	fprintf(stderr, "CONVTEST_GRAINS: full, rows, mesa, most, vendor or 1 to 1023, not \"%s\"\n", p);
	return 0;
}

/* -1, or the sum */
static int plus(int bad, int r)
{
	return bad < 0 || r < 0 ? -1 : bad + r;
}

static int sweeps(void)
{
	static const struct { int grains; const char *what; } control[] = {
		{ CONV_GRAINS_ROWS, "the control, grains rows" }, { CONV_GRAINS_MESA, "the control, grains mesa" },
		{ CONV_GRAINS_MOST, "the control, grains most" },
	};
	static const char usual[] = "the provider's grains";
	const char *e = getenv("CONVTEST_GRAINS");
	char list[128], *p, *next;
	struct gemm_dev *d;
	int bad = 0, blind = 0;

	snprintf(list, sizeof(list), "%s", e ? e : "");
	/* the known shapes, on three cores and on one; the device stays open on one */
	for (unsigned cores = CORES; ; cores = 1) {
		d = gemm_open(cores);
		if (!d)
			return fprintf(stderr, "the NPU did not open\n"), 2;
		for (unsigned i = 0; !e && i < COUNT(known) && bad >= 0; i++) {
			int r;

			conv_tune.grains = control[i].grains;
			r = again(d, i, cores, control[i].what);
			blind += !r;
			conv_tune.grains = CONV_GRAINS_FULL;
			bad = plus(bad, r < 0 ? r : again(d, i, cores, usual));
		}
		if (cores == 1)
			break;
		gemm_close(d);
	}
	if (!e && bad >= 0)
		bad = plus(bad, narrow(d, usual));
	if (!e && bad >= 0)
		bad = plus(bad, borders(d, usual));
	for (p = list; *p && bad >= 0; p = next) {
		char what[200];

		next = p + strcspn(p, ",");
		if (*next)
			*next++ = 0;
		if (!grains_word(p))
			return 2;
		snprintf(what, sizeof(what), "grains %s", p);
		for (unsigned i = 0; i < COUNT(known) && bad >= 0; i++)
			bad = plus(bad, again(d, i, 1, what));
		if (bad >= 0)
			bad = plus(bad, narrow(d, what));
		if (bad >= 0)
			bad = plus(bad, borders(d, what));
	}
	gemm_close(d);
	printf("the provider's check of the first rows saw %llu of %llu wrong runs, the controls' too\n", all_caught, all_wrong);
	if (blind)
		printf("%d of 6 controls were exact: there this run does not show the error\n", blind);
	printf(bad < 0 ? "FAIL: stopped\n" : bad ? "FAIL: %d\n" : "PASS\n", bad);
	return bad != 0;
}

/* a shape the NPU takes, narrow more often than wide; not so large that the CPU's answer takes long */
static struct conv_shape any_shape(void)
{
	for (;;) {
		struct conv_shape s;
		unsigned oh, ow, tall = rnd() % 4;

		s.kh = 1 + rnd() % 7;
		s.kw = 1 + rnd() % 7;
		s.sy = 1 + rnd() % 3;
		s.sx = 1 + rnd() % 3;
		s.pt = rnd() % s.kh;
		s.pb = rnd() % s.kh;
		s.pl = rnd() % s.kw;
		s.pr = rnd() % s.kw;
		s.c = 1 + rnd() % 128;
		s.n = 1 + rnd() % KERNELS_MOST;
		s.h = 1 + rnd() % (tall == 0 ? 400 : tall == 1 ? 130 : 40);
		s.w = 1 + rnd() % (rnd() % 2 ? 16 : 100);
		if (conv_ok(&s, &oh, &ow) && (uint64_t)oh * ow * s.n * s.c * s.kh * s.kw < 60000000)
			return s;
	}
}

static int soak(const char *minutes)
{
	const char *g = getenv("CONVTEST_GRAINS"), *e = getenv("CONVTEST_SEED");
	int by_runs = strlen(minutes) && minutes[strlen(minutes) - 1] == 'r';
	double end = atof(minutes) * (by_runs ? 1 : 60000), t0 = ms(), said = t0;
	unsigned long long runs = 0, wrong = 0;
	unsigned shapes_wrong = 0, rounds = 0, first;
	int r = 0;

	if (!(end > 0))
		return fprintf(stderr, "convtest --soak MINUTES, or RUNS with an r: 500000r\n"), 2;
	if (g && !grains_word(g))
		return 2;
	first = e ? (unsigned)strtoul(e, NULL, 0) : (unsigned)time(NULL);
	seed = first ? first : 1;
	printf("grains %s, CONVTEST_SEED=%u\n", g ? g : "full, the provider's", seed);
	while (r >= 0 && (by_runs ? (double)runs : ms() - t0) < end) {
		unsigned cores = rounds++ % 2 ? CORES : 1;
		struct gemm_dev *d = gemm_open(cores);

		if (!d)
			return fprintf(stderr, "the NPU did not open\n"), 2;
		for (unsigned i = 0; i < COUNT(known) + 200 && (by_runs ? (double)runs : ms() - t0) < end; i++) {
			struct conv_shape s = i < COUNT(known) ? known[i] : any_shape();

			r = sweep_one(d, &s, TIMES);
			if (r < 0)
				break;
			runs += TIMES;
			wrong += (unsigned)r;
			shapes_wrong += r > 0;
			if (r)
				printf("      on %u core%s, in round %u\n", cores, cores > 1 ? "s" : "", rounds);
			if (r || ms() - said > 60000) {
				said = ms();
				printf("%.1f minutes, round %u: %llu runs, %llu wrong\n", (said - t0) / 60000, rounds, runs, wrong);
				fflush(stdout);
			}
		}
		gemm_close(d);
	}
	printf("%.1f minutes, %u rounds: %llu runs, %llu wrong, of %u shapes\n", (ms() - t0) / 60000, rounds, runs, wrong, shapes_wrong);
	printf("the provider's check of the first rows saw %llu of %llu\n", all_caught, all_wrong);
	printf(r < 0 ? "FAIL: stopped\n" : wrong ? "FAIL\n" : "PASS\n");
	return r < 0 || wrong;
}

static int cpus(void)
{
	static const struct conv_shape some[] = {
		{ 64, 40, 40, 64, 3, 3, 1, 1, 1, 1, 1, 1 }, { 64, 80, 80, 64, 3, 3, 1, 1, 1, 1, 1, 1 },
		{ 128, 28, 28, 256, 3, 3, 2, 2, 1, 1, 1, 1 }, { 256, 14, 14, 320, 3, 3, 1, 1, 1, 1, 1, 1 },
	};
	static const char *const loop[] = { "", "plain C", "NEON", "SDOT" };
	struct gemm_dev *d = gemm_open(CORES);
	cpu_set_t all, one;

	if (!d)
		return fprintf(stderr, "the NPU did not open\n"), 2;
	printf("this CPU's loop: %s\n", loop[gemm_cpu_kind()]);
	if (sched_getaffinity(0, sizeof(all), &all))
		return fprintf(stderr, "which CPUs there are is not known\n"), 2;
	for (unsigned i = 0; i < COUNT(some); i++) {
		struct conv_mat *t;

		fill(&some[i]);
		t = conv_pack(d, &some[i], kernels);
		if (!t)
			return fprintf(stderr, "%s: cannot be packed\n", name(&some[i])), 1;
		printf("%s\n", name(&some[i]));
		for (int c = 0; c < 64; c++) {
			if (!CPU_ISSET(c, &all))
				continue;
			CPU_ZERO(&one);
			CPU_SET(c, &one);
			if (sched_setaffinity(0, sizeof(one), &one))
				continue;
			printf("  CPU %d:", c);
			for (gemm_cpu_only = GEMM_CPU_DOT; gemm_cpu_only; gemm_cpu_only--) {
				double best = 1e9, t0 = ms();

				if (gemm_cpu_kind() != gemm_cpu_only)
					continue;
				while (ms() - t0 < 30) {
					double us = conv_check_us(t, image);

					best = us < best ? us : best;
				}
				printf("  %s %.1f", loop[gemm_cpu_only], best);
			}
			printf("\n");
			fflush(stdout);
		}
		sched_setaffinity(0, sizeof(all), &all);
		conv_unpack(d, t);
	}
	gemm_close(d);
	return 0;
}

int main(int argc, char **argv)
{
	int on = argc > 1 && !strcmp(argv[1], "--board"), bench = argc > 1 && !strcmp(argv[1], "--bench");
	unsigned bad = 0, i, c;

	if (argc > 1 && !strcmp(argv[1], "--sweep"))
		return sweeps();
	if (argc > 1 && !strcmp(argv[1], "--soak"))
		return soak(argc > 2 ? argv[2] : "0");
	if (argc > 1 && !strcmp(argv[1], "--cpu"))
		return cpus();
	if (!on && !bench) {
		bad += !requant();
		bad += !as_charsiu(1, 4, 32, 32) + !as_charsiu(1, 128, 1024, 64) + !as_charsiu(8, 2, 64, 96) + !as_charsiu(16, 16, 256, 128);
		for (i = 0; i < COUNT(shapes); i++)
			bad += !desk(&shapes[i], i % 2 ? 0x80 : 0, (int8_t)(i % 3 ? (int)(i * 37) - 100 : 0));
		printf(bad ? "FAIL: %u\n" : "PASS\n", bad);
		return bad != 0;
	}
	if (getenv("CONVTEST_GRAINS") && !grains_word(getenv("CONVTEST_GRAINS")))
		return 2;
	printf("grains %s\n", getenv("CONVTEST_GRAINS") ? getenv("CONVTEST_GRAINS") : "full, the provider's");
	for (i = 0; i < CORES; i++)
		if (!(unit[i].dev = charsiu_open_rk3588(NULL)))
			return fprintf(stderr, "the NPU did not open\n"), 2;
	if (on) {
		for (c = 1; c <= CORES; c += 2)
			for (i = 0; i < COUNT(shapes); i++) {
				int8_t pad = (int8_t)(i % 3 ? (int)(i * 37) - 100 : 0);
				int r;

				fill(&shapes[i]);
				r = board(&shapes[i], c, i % 2 ? 0x80 : 0, pad, 1, NULL);
				printf("%s  %s, the border reads %d, %u core%s\n", r == 1 ? "ok  " : "FAIL", name(&shapes[i]), pad, c, c > 1 ? "s" : "");
				fflush(stdout);
				bad += r != 1;
				if (!r)
					return printf("FAIL: stopped\n"), 1;
			}
		printf(bad ? "FAIL: %u\n" : "PASS\n", bad);
		return bad != 0;
	}
	printf("%-62s %8s %8s %8s %8s\n", "milliseconds", "cores", "pack", "NPU", "read");
	for (i = 0; i < COUNT(shapes); i++) {
		if ((size_t)shapes[i].h * shapes[i].w * shapes[i].n < 40000)
			continue;
		fill(&shapes[i]);
		for (c = 1; c <= CORES; c += 2) {
			double t[3] = { 0 };

			for (unsigned k = 0; k < 11; k++) {
				if (k == 1)
					t[0] = t[1] = t[2] = 0;
				if (board(&shapes[i], c, 0, 0, 0, t) != 1)
					return printf("FAIL: %s\n", name(&shapes[i])), 1;
			}
			printf("%-62s %8u %8.2f %8.2f %8.2f\n", name(&shapes[i]), c, t[0] / 10, t[1] / 10, t[2] / 10);
		}
	}
	return 0;
}
