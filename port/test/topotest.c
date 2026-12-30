/*
 * topotest.c - charsiu's CPU cluster reader over compat/cpu_topo.h
 *
 * charsiu 0.3 finds the fast cores with sched_topo_read (src/sched.h). On
 * Windows its access() and fopen() are answered by rk_cpu_file(); here they
 * are too, so what the reader decides for each board's cores is checked on
 * the host. Without the access() half (charsiu before this fix) the reader
 * finds no CPU at all, and nothing is pinned: that case is checked as well.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../compat/cpu_topo.h"

static struct rk_cpus cpus;
static int no_access;

static FILE *t_fopen(const char *path, const char *mode)
{
	static char buf[64];
	int r = rk_cpu_file(&cpus, path, buf, sizeof(buf));

	(void)mode;
	return r > 0 && buf[0] ? fmemopen(buf, strlen(buf), "r") : NULL;
}

static int t_access(const char *path, int mode)
{
	char buf[64];

	(void)mode;
	return !no_access && rk_cpu_file(&cpus, path, buf, sizeof(buf)) > 0 ? 0 : -1;
}

#define fopen(p, m) t_fopen(p, m)
#define access(p, m) t_access(p, m)
#include "sched.h"

static int fails;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void board(int n, const int *rank, const long *mhz)
{
	memset(&cpus, 0, sizeof(cpus));
	cpus.n = n;
	for (int i = 0; i < n; i++) {
		cpus.rank[i] = rank[i];
		cpus.khz[i] = cpus.cur_khz[i] = mhz[i] * 1000;
	}
	rk_cpus_settle(&cpus);
}

static int read_topo(struct sched_topo *t, char *desc, size_t n)
{
	int r = sched_topo_read(t, "/sys/devices/system/cpu", ~0ull);

	sched_topo_describe(t, desc, n);
	return r;
}

int main(void)
{
	static const int little_big[8] = { 0, 0, 0, 0, 1, 1, 1, 1 }, same[8] = { 0 };
	static const int big_first[8] = { 1, 1, 0, 0, 0, 0, 1, 1 };
	static const long r88[8] = { 1800, 1800, 1800, 1800, 2400, 2400, 2256, 2256 };
	static const long r76[8] = { 2016, 2016, 2016, 2016, 1608, 1608, 1608, 1608 };
	static const long one[8] = { 1800, 1800, 1800, 1800, 1800, 1800, 1800, 1800 };
	static const long none[8] = { 0 };
	struct sched_topo t;
	char d[512], buf[64];

	/* RK3588: the A76s, both pairs, though they are binned apart */
	board(8, little_big, r88);
	CHECK(read_topo(&t, d, sizeof(d)) == 4 && t.big == 0xf0 && t.npresent == 8);
	CHECK(strstr(d, "0-3 cap 400 1800 MHz") && strstr(d, "2400 MHz (fast)"));
	/* RK3576: the A72s, though the A53s' clock is higher */
	board(8, little_big, r76);
	CHECK(read_topo(&t, d, sizeof(d)) == 4 && t.big == 0xf0);
	CHECK(cpus.khz[4] > cpus.khz[0]);       /* CHARSIU_SCHED_TOPO=0 agrees */
	/* Windows says one clock for all: the core type still decides */
	board(8, little_big, one);
	CHECK(read_topo(&t, d, sizeof(d)) == 4 && t.big == 0xf0);
	/* the boot core need not be a little one */
	board(8, big_first, r88);
	CHECK(read_topo(&t, d, sizeof(d)) == 4 && t.big == 0xc3);
	/* no core type: the clocks decide, and equal clocks pin nothing */
	board(8, same, r88);
	CHECK(read_topo(&t, d, sizeof(d)) == 4 && t.big == 0xf0 && !t.by_cap);
	board(8, same, one);
	CHECK(read_topo(&t, d, sizeof(d)) == 0 && t.npresent == 8);
	board(8, same, none);
	CHECK(read_topo(&t, d, sizeof(d)) == 0);
	/* the board logs of 2026-12-17: fopen answered, access() did not */
	board(8, little_big, r88);
	no_access = 1;
	CHECK(read_topo(&t, d, sizeof(d)) == 0 && t.npresent == 0 && !d[0]);
	no_access = 0;

	/* paths */
	CHECK(rk_cpu_file(&cpus, "C:\\npu\\model.gguf", buf, sizeof(buf)) == -1);
	CHECK(rk_cpu_file(&cpus, "/sys/devices/system/cpu/cpufreq/policy0", buf, sizeof(buf)) == -1);
	CHECK(rk_cpu_file(&cpus, "/sys/devices/system/cpu/cpu7", buf, sizeof(buf)) == 1 && !buf[0]);
	CHECK(rk_cpu_file(&cpus, "/sys/devices/system/cpu/cpu8", buf, sizeof(buf)) == 0);
	CHECK(rk_cpu_file(&cpus, "/sys/devices/system/cpu/cpu0/online", buf, sizeof(buf)) == 0);
	CHECK(rk_cpu_file(&cpus, "/sys/devices/system/cpu/cpu4/cpufreq/scaling_governor", buf, sizeof(buf)) == 1 &&
	      !strcmp(buf, "windows\n"));
	CHECK(rk_cpu_file(&cpus, "/sys/devices/system/cpu/cpu99999999999", buf, sizeof(buf)) <= 0);

	/* one core a thread: the fast four, the prompt's eight, more threads than cores */
	CHECK(rkx_own_cpu(0xf0, 0xff, 0) == 0x10 && rkx_own_cpu(0xf0, 0xff, 1) == 0x20);
	CHECK(rkx_own_cpu(0xf0, 0xff, 3) == 0x80 && rkx_own_cpu(0xf0, 0xff, 4) == 0xf0);
	CHECK(rkx_own_cpu(0xc3, 0xff, 2) == 0x40);
	CHECK(rkx_own_cpu(0xff, 0xff, 1) == 0xff && rkx_own_cpu(0xf0, 0xf0, 1) == 0xf0);
	CHECK(rkx_own_cpu(0xf0, 0xff, -1) == 0xf0 && rkx_own_cpu(0xf0, 0, 1) == 0xf0);
	CHECK(rkx_own_cpu(0x20, 0xff, 0) == 0x20 && rkx_own_cpu(0x20, 0xff, 1) == 0x20);

	printf("topotest: %s\n", fails ? "FAIL" : "PASS");
	return fails != 0;
}
