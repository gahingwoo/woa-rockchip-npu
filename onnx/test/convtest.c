/*
 * convtest.c - npu_conv.c against the CPU
 *
 *   convtest           on any machine: a 1x1 kernel's stream is charsiu's own
 *                      for the matrix product, word for word; every other
 *                      stream is read back by a simulator that takes sizes,
 *                      strides and addresses from the registers alone
 *   convtest --board   on an RK3588: the same shapes on the NPU, every output
 *                      compared. Stops at the first job that does not end
 *   convtest --bench   on an RK3588: milliseconds of whole layers, the NPU with
 *                      one core and with all, and what of it is the CPU's work
 *
 * The simulator says that the program is what this file means by it, not that
 * the chip agrees: that is --board's question.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "charsiu.h"
#include "charsiu_rk3588.h"
#include "npu_conv.h"

#define UP(v, a)  (((v) + (a) - 1) / (a) * (a))
#define TASKS     256u
#define MARGIN    32768u
#define WAIT_NS   2000000000ll

#if defined(_WIN32) && !defined(RKNPU_FAKE_SIM)
/* the device layer's note about a crash, which the provider does without too (npu_gemm.c) */
void charsiu_port_crash_handler_install(void)
{
}
#endif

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

/* ---- the simulator -------------------------------------------------------- */

static uint32_t reg(const uint64_t *w, size_t n, unsigned r)
{
	while (n--)
		if ((w[n] & 0xffff) == r && w[n] >> 48)
			return (uint32_t)(w[n] >> 16);
	fprintf(stderr, "register %04x is not written\n", r);
	exit(1);
}

/* mem: what lies at address 0 */
static const char *sim(const uint64_t *w, size_t n, uint8_t *mem, size_t size)
{
	uint32_t s0 = reg(w, n, 0x1020), s1 = reg(w, n, 0x1024), ws = reg(w, n, 0x1038), st = reg(w, n, 0x1014);
	uint32_t pc = reg(w, n, 0x1068), con0 = reg(w, n, 0x1040), d0 = reg(w, n, 0x3014);
	uint32_t in = reg(w, n, 0x1070), wt = reg(w, n, 0x1110), out = reg(w, n, 0x4020);
	unsigned iw = s0 >> 16, ih = s0 & 0xffff, c = s1 & 0xffff, kw = ws >> 24, kh = ws >> 16 & 31, nk = ws & 0x3fff;
	unsigned sx = st & 7, sy = st >> 3 & 7, pl = pc >> 4 & 15, pt = pc & 15, ow = (d0 & 0xffff) + 1, oh = (d0 >> 16) + 1;
	int32_t con2 = (int32_t)(reg(w, n, 0x1080) << 4) >> 4;
	size_t line = (size_t)reg(w, n, 0x107c) * 4, surf = (size_t)(con2 + (int32_t)reg(w, n, 0x107c)) * 16;
	size_t dsurf = (size_t)(reg(w, n, 0x4024) >> 4) * 16, drow = (size_t)ow * 16;
	int8_t pad = (int8_t)reg(w, n, 0x1184);

	if ((s1 >> 16) + 1 != c || c % 32 || nk % 32)
		return "channels or kernels are not in groups of 32";
	if (reg(w, n, 0x1034) != kw * kh * c || reg(w, n, 0x1030) != kw * kh * c * nk)
		return "the sizes of the weights do not agree";
	if (reg(w, n, 0x1028) != ow || reg(w, n, 0x102c) != ow * oh || reg(w, n, 0x4030) != ow - 1 ||
	    reg(w, n, 0x4034) != oh - 1 || reg(w, n, 0x405c) != d0 || reg(w, n, 0x500c) != ow - 1 || reg(w, n, 0x5010) != oh - 1)
		return "the sizes of the output do not agree";
	if (reg(w, n, 0x3018) != nk - 1 || reg(w, n, 0x403c) != ((nk - 1) << 16 | (nk - 1)) || reg(w, n, 0x4058) != nk - 1)
		return "the channels of the output do not agree";
	if ((con0 & 15) + (con0 >> 4 & 15) != 12 || (size_t)iw * ih * c + 32768 > (size_t)(con0 & 15) * 32768 ||
	    (size_t)kw * kh * c * nk > (size_t)((con0 >> 4 & 15) - 1) * 32768)
		return "the NPU's buffer does not hold it";
	if (line != (size_t)iw * 16 || (reg(w, n, 0x40c0) >> 4) * 2 != dsurf)
		return "a stride is wrong";
	if ((oh - 1) * sy + kh > ih + pt + 15 || (ow - 1) * sx + kw > iw + pl + 15)
		return "the output is larger than the input gives";
	if ((size_t)in + surf * (c / 16 - 1) + line * ih > size || (size_t)wt + (size_t)kw * kh * c * nk > size ||
	    (size_t)out + dsurf * (nk / 4 - 1) + drow * oh > size)
		return "it leaves its buffers";
	for (unsigned o = 0; o < nk; o++)
		for (unsigned y = 0; y < oh; y++)
			for (unsigned x = 0; x < ow; x++) {
				int32_t v = 0;

				for (unsigned i = 0; i < c; i++)
					for (unsigned a = 0; a < kh; a++)
						for (unsigned b = 0; b < kw; b++) {
							long r = (long)(y * sy + a) - (long)pt, q = (long)(x * sx + b) - (long)pl;
							size_t at = (((size_t)(o / 32 * (c / 32) + i / 32) * kh + a) * kw + b) * 1024 +
								    o % 32 * 32 + i % 32;
							int8_t p = r < 0 || q < 0 || r >= (long)ih || q >= (long)iw ? pad
								: (int8_t)mem[in + surf * (i / 16) + line * (size_t)r + (size_t)q * 16 + i % 16];

							v += p * (int8_t)mem[wt + at];
						}
				memcpy(mem + out + dsurf * (o / 4) + drow * y + x * 16 + o % 4 * 4, &v, 4);
			}
	return NULL;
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
		const char *why = words ? sim(w, words, mem, size) : "no stream";

		if (why)
			return printf("FAIL  %s, task %u of %u: %s\n", name(s), i, n, why), free(mem), 0;
	}
	ok = same(s, (int32_t *)(mem + out), flip, pad, 1);
	printf("%s  %s: %u tasks\n", ok ? "ok  " : "FAIL", name(s), n);
	free(mem);
	return ok;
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
	x = conv_emit(&s, &t, 0x1000, 0x200000, 0x400000, 0, a, CONV_WORDS);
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
	{ 64, 40, 40, 64, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 64, 80, 80, 64, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 128, 28, 28, 256, 3, 3, 2, 2, 1, 1, 1, 1 },
	{ 256, 14, 14, 320, 3, 3, 1, 1, 1, 1, 1, 1 },
	{ 3, 224, 224, 64, 7, 7, 2, 2, 3, 3, 3, 3 },
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

int main(int argc, char **argv)
{
	int on = argc > 1 && !strcmp(argv[1], "--board"), bench = argc > 1 && !strcmp(argv[1], "--bench");
	unsigned bad = 0, i, c;

	if (!on && !bench) {
		bad += !as_charsiu(1, 4, 32, 32) + !as_charsiu(1, 128, 1024, 64) + !as_charsiu(8, 2, 64, 96) + !as_charsiu(16, 16, 256, 128);
		for (i = 0; i < COUNT(shapes); i++)
			bad += !desk(&shapes[i], i % 2 ? 0x80 : 0, (int8_t)(i % 3 ? (int)(i * 37) - 100 : 0));
		printf(bad ? "FAIL: %u\n" : "PASS\n", bad);
		return bad != 0;
	}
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
