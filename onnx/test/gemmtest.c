/*
 * gemmtest.c - npu_gemm.c against a plain loop, on the simulated RK3588
 *
 * gemm_cpu() is the provider's reference, so it is held to the plain loop here
 * too. Edges of every cut: 128 rows a job, 1024 columns a slice, 32 output
 * channels a group, 1 to 3 cores, and the extreme codes.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "npu_gemm.h"

static unsigned seed = 1;

static int8_t rnd(int extreme)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return extreme ? (seed & 64 ? -128 : 127) : (int8_t)(seed >> 8);
}

static int one(struct gemm_dev *d, unsigned m, unsigned k, unsigned n, int extreme)
{
	int8_t *a = malloc((size_t)m * k), *q = malloc((size_t)n * k);
	size_t cells = (size_t)m * n, i, bad = 0, badcpu = 0;
	int32_t *ref = calloc(cells, 4), *c = malloc(cells * 4), *h = malloc(cells * 4);
	struct gemm_mat *t;
	unsigned r, o, j;
	int ran = -1;

	if (!a || !q || !ref || !c || !h) {
		printf("out of memory\n");
		exit(1);
	}
	for (i = 0; i < (size_t)m * k; i++)
		a[i] = extreme == 2 ? -128 : rnd(extreme);
	for (i = 0; i < (size_t)n * k; i++)
		q[i] = extreme == 2 ? -128 : rnd(extreme);
	for (r = 0; r < m; r++)
		for (o = 0; o < n; o++)
			for (j = 0; j < k; j++)
				ref[(size_t)r * n + o] += a[(size_t)r * k + j] * q[(size_t)o * k + j];
	t = gemm_pack(d, q, n, k);
	memset(c, 0x5a, cells * 4);
	if (t)
		ran = gemm_run(d, t, a, m, c);
	gemm_cpu(q, n, k, a, m, h);
	for (i = 0; i < cells; i++) {
		bad += c[i] != ref[i];
		badcpu += h[i] != ref[i];
	}
	gemm_unpack(d, t);
	if (ran || bad || badcpu)
		printf("FAIL M %u K %u N %u codes %d: run %d, NPU %zu and CPU %zu of %zu cells wrong\n",
		       m, k, n, extreme, ran, bad, badcpu, cells);
	free(a); free(q); free(ref); free(c); free(h);
	return ran || bad || badcpu;
}

int main(void)
{
	static const unsigned ms[] = { 1, 3, 4, 127, 128, 129, 260 };
	static const unsigned ks[] = { 1, 15, 32, 33, 384, 1023, 1024, 1025, 2100 };
	static const unsigned ns[] = { 1, 5, 32, 33, 97, 384, 1000 };
	unsigned cores, i, j, l, n = 0, bad = 0;
	char what[256];

	if (!gemm_probe(what, sizeof(what))) {
		printf("FAIL: %s\n", what);
		return 1;
	}
	for (cores = 1; cores <= 3; cores++) {
		struct gemm_dev *d = gemm_open(cores);

		if (!d) {
			printf("FAIL: the simulated NPU did not open\n");
			return 1;
		}
		for (i = 0; i < sizeof(ms) / sizeof(ms[0]); i++)
			for (j = 0; j < sizeof(ks) / sizeof(ks[0]); j++)
				for (l = 0; l < sizeof(ns) / sizeof(ns[0]); l++, n++)
					bad += one(d, ms[i], ks[j], ns[l], n % 7 == 3) != 0;
		bad += one(d, 4, 2048, 64, 2) != 0;
		n++;
		gemm_close(d);
	}
	printf("%s: %u of %u products exact\n", bad ? "FAIL" : "PASS", n - bad, n);
	return bad != 0;
}
