/*
 * gemmtest.c - npu_gemm.c against a plain loop, on the simulated RK3588
 *
 *   gemmtest          every product exact, on the NPU and on the CPU
 *   gemmtest --time   the CPU's work around the NPU, against the loop the
 *                     provider had before; the simulated NPU's time means
 *                     nothing and is left out
 *
 * gemm_cpu() is the provider's reference, so it is held to the plain loop here
 * too. Edges of every cut: 128 rows a job, two rounds in hand, 1024 columns a
 * slice, 32 output channels a group, 16 a block, 1 to 3 cores, the extreme
 * codes, with and without threads, uint8 and zero points.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "npu_gemm.h"

#define THREADS 4

static unsigned seed = 1;

static int8_t rnd(int extreme)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return extreme ? (seed & 64 ? -128 : 127) : (int8_t)(seed >> 8);
}

/* ---- a parallel for: items taken in order by whoever is free */

struct loop {
	void (*fn)(void *, size_t);
	void *arg;
	size_t n, next;
};

static void *loop_main(void *v)
{
	struct loop *l = v;
	size_t i;

	while ((i = __atomic_fetch_add(&l->next, 1, __ATOMIC_RELAXED)) < l->n)
		l->fn(l->arg, i);
	return NULL;
}

static void par_run(void *ctx, void (*fn)(void *, size_t), void *arg, size_t n)
{
	struct loop l = { fn, arg, n, 0 };
	pthread_t t[THREADS - 1];
	int i, made = 0;

	(void)ctx;
	while (made < THREADS - 1 && !pthread_create(&t[made], NULL, loop_main, &l))
		made++;
	loop_main(&l);
	for (i = 0; i < made; i++)
		pthread_join(t[i], NULL);
}

static const struct gemm_par threads = { par_run, NULL };

static void *need(size_t n)
{
	void *p = malloc(n);

	if (!p) {
		printf("out of memory\n");
		exit(1);
	}
	return p;
}

/* kind: 0 int8, no zero points; bit 0 uint8, bit 1 col, bit 2 zb, bit 3 threads */
static int one(struct gemm_dev *d, unsigned m, unsigned k, unsigned n, int extreme, unsigned kind)
{
	size_t cells = (size_t)m * n, i, bad = 0, badcpu = 0;
	uint8_t *a = need((size_t)m * k), flip = kind & 1 ? 0x80 : 0;
	int8_t *q = need((size_t)n * k);
	int32_t *ref = need(cells * 4), *c = need(cells * 4), *h = need(cells * 4), *zb = need(n * 4u);
	uint32_t *col = need(n * 4u);
	struct gemm_zero z = { kind & 2 ? col : NULL, kind & 4 ? zb : NULL };
	const struct gemm_par *par = kind & 8 ? &threads : NULL;
	struct gemm_mat *t;
	unsigned r, o, j;
	int ran = -1;

	for (i = 0; i < (size_t)m * k; i++)
		a[i] = (uint8_t)(extreme == 2 ? -128 : rnd(extreme));
	for (i = 0; i < (size_t)n * k; i++)
		q[i] = extreme == 2 ? -128 : rnd(extreme);
	for (o = 0; o < n; o++) {
		col[o] = (uint32_t)rnd(0) * 16777259u;  /* wraps, as large zero point terms do */
		zb[o] = rnd(extreme);
	}
	for (r = 0; r < m; r++)
		for (o = 0; o < n; o++) {
			uint32_t s = z.col ? col[o] : 0;

			for (j = 0; j < k; j++) {
				int x = (int8_t)(a[(size_t)r * k + j] ^ flip);

				s += (uint32_t)(x * (q[(size_t)o * k + j] - (z.zb ? zb[o] : 0)));
			}
			ref[(size_t)r * n + o] = (int32_t)s;
		}
	t = gemm_pack(d, q, n, k);
	memset(c, 0x5a, cells * 4);
	memset(h, 0x5a, cells * 4);
	if (t)
		ran = gemm_run(d, t, a, flip, m, &z, c, par);
	for (i = 0; i < cells; i++)
		bad += c[i] != ref[i];
	/* each of the CPU's loops; 0 is its own choice, the fastest */
	for (int only = 0, top = gemm_cpu_kind(); only < top; only++) {
		gemm_cpu_only = only;
		gemm_cpu(q, n, k, a, flip, m, &z, h, par);
		for (i = 0; i < cells; i++)
			badcpu += h[i] != ref[i];
	}
	gemm_cpu_only = 0;
	gemm_unpack(d, t);
	if (ran || bad || badcpu)
		printf("FAIL M %u K %u N %u codes %d kind %u: run %d, NPU %zu and CPU %zu of %zu cells wrong\n",
		       m, k, n, extreme, kind, ran, bad, badcpu, cells);
	free(a); free(q); free(ref); free(c); free(h); free(zb); free(col);
	return ran || bad || badcpu;
}

/* ---- --time */

static double ms_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

/* how the output was read until 2026-12-23: 4 cells of each of 128 rows, then the next 4 */
static void old_sum(const int32_t *raw, unsigned m, unsigned n, unsigned slices, int32_t *c)
{
	unsigned s, o, y, i;

	memset(c, 0, (size_t)m * n * 4);
	for (s = 0; s < slices; s++, raw += (size_t)m * n)
		for (o = 0; o < n; o += 4)
			for (y = 0; y < m; y++)
				for (i = 0; i < 4; i++)
					c[(size_t)y * n + o + i] += raw[(size_t)o * m + y * 4 + i];
}

static int times(void)
{
	static const unsigned size[][3] = {     /* rows, K, N */
		{ 512, 384, 384 }, { 512, 1024, 1024 }, { 512, 2048, 2048 }, { 512, 1024, 8192 },
	};
	struct gemm_dev *d = gemm_open(3);
	unsigned i, j, p;

	if (!d)
		return 1;
	printf("CPU ms around the NPU, fastest of 5: the output loop before | pack and sum now, 1 thread | %d threads\n",
	       THREADS);
	for (i = 0; i < sizeof(size) / sizeof(size[0]); i++) {
		unsigned m = size[i][0], k = size[i][1], n = size[i][2], slices = (k + 1023) / 1024;
		int32_t *raw = need((size_t)128 * n * slices * 4), *c = need((size_t)m * n * 4);
		uint8_t *a = need((size_t)m * k);
		int8_t *q = need((size_t)n * k);
		double best[3] = { 1e9, 1e9, 1e9 };
		struct gemm_mat *t;
		size_t b;

		for (b = 0; b < (size_t)n * k; b++)
			q[b] = rnd(0);
		for (b = 0; b < (size_t)m * k; b++)
			a[b] = (uint8_t)rnd(0);
		for (b = 0; b < (size_t)128 * n * slices; b++)
			raw[b] = (int32_t)b;
		t = gemm_pack(d, q, n, k);
		if (!t)
			return 1;
		for (j = 0; j < 5; j++) {
			double t0 = ms_now(), e;

			for (b = 0; b < m; b += 128)
				old_sum(raw, 128, n, slices, c + b * n);
			e = ms_now() - t0;
			best[0] = e < best[0] ? e : best[0];
			for (p = 0; p < 2; p++) {
				uint64_t x[GEMM_STAGES], y[GEMM_STAGES];

				gemm_times(x);
				if (gemm_run(d, t, a, 0x80, m, NULL, c, p ? &threads : NULL))
					return 1;
				gemm_times(y);
				e = (double)(y[GEMM_PACK] - x[GEMM_PACK] + y[GEMM_SUM] - x[GEMM_SUM]) / 1e6;
				best[1 + p] = e < best[1 + p] ? e : best[1 + p];
			}
		}
		printf("  %u x %u x %u: %.2f | %.2f | %.2f\n", m, k, n, best[0], best[1], best[2]);
		gemm_unpack(d, t);
		free(raw); free(c); free(a); free(q);
	}
	gemm_close(d);
	return 0;
}

int main(int argc, char **argv)
{
	static const unsigned ms[] = { 1, 3, 4, 127, 128, 129, 260, 517 };
	static const unsigned ks[] = { 1, 15, 32, 33, 384, 1023, 1024, 1025, 2100 };
	static const unsigned ns[] = { 1, 5, 32, 33, 97, 384, 1000 };
	unsigned cores, i, j, l, n = 0, bad = 0;
	char what[256];

	if (!gemm_probe(what, sizeof(what))) {
		printf("FAIL: %s\n", what);
		return 1;
	}
	if (argc > 1 && !strcmp(argv[1], "--time"))
		return times();
	for (cores = 1; cores <= 3; cores++) {
		struct gemm_dev *d = gemm_open(cores);

		if (!d) {
			printf("FAIL: the simulated NPU did not open\n");
			return 1;
		}
		for (i = 0; i < sizeof(ms) / sizeof(ms[0]); i++)
			for (j = 0; j < sizeof(ks) / sizeof(ks[0]); j++)
				for (l = 0; l < sizeof(ns) / sizeof(ns[0]); l++, n++)
					bad += one(d, ms[i], ks[j], ns[l], n % 7 == 3, (n * 5 + n / 16) % 16) != 0;
		bad += one(d, 4, 2048, 64, 2, 0) != 0;
		n++;
		gemm_close(d);
	}
	printf("%s: %u of %u products exact\n", bad ? "FAIL" : "PASS", n - bad, n);
	return bad != 0;
}
