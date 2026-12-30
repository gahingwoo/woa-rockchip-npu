/*
 * cpu_topo.h - the CPU files of sysfs, answered from what Windows knows
 *
 * charsiu finds the fast cluster under /sys/devices/system/cpu: from 0.3 on
 * (src/sched.h, sched_topo_read) it asks access() whether cpuN is there and
 * then reads cpuN/cpu_capacity and cpuN/cpufreq/cpuinfo_max_freq. Plain C
 * with no Windows in it, so port/test/topotest.c can run charsiu's own
 * reader over it on the host. compat_win.c fills struct rk_cpus and calls
 * rk_cpu_file() from its access() and fopen().
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_CPU_TOPO_H
#define CHARSIU_COMPAT_CPU_TOPO_H

#include <stdio.h>
#include <string.h>

#define RK_CPU_MAX 64
#define RK_CPU_ROOT "/sys/devices/system/cpu/cpu"

/* cpu_capacity of a core that ranks below the best. Only its distance from
 * 1024 is used (charsiu calls a core fast within 15% of the best); Linux
 * says 397 for the RK3588's A55 and 414 for the RK3576's A53. */
#define RK_CAP_BIG      1024
#define RK_CAP_LITTLE   400

struct rk_cpus {
	int n;
	int ranked;                     /* rank[] tells the cores apart */
	int rank[RK_CPU_MAX];           /* higher is a faster kind of core */
	long khz[RK_CPU_MAX];           /* maximum clock; 0 unknown */
	long cur_khz[RK_CPU_MAX];
};

/*
 * After rank[] and khz[] are filled: whether the ranks differ, and clocks
 * that never contradict them. An A72 at 1608 MHz is a faster core than an
 * A53 at 2016, and charsiu's older rule (CHARSIU_SCHED_TOPO=0) compares only
 * cpuinfo_max_freq, so a better core is reported at least 1 MHz above every
 * lesser one.
 */
static inline void rk_cpus_settle(struct rk_cpus *t)
{
	int best = 0, i;
	long low = 0;

	t->ranked = 0;
	for (i = 0; i < t->n; i++) {
		if (t->rank[i] > best || !i)
			best = t->rank[i];
		if (t->rank[i] != t->rank[0])
			t->ranked = 1;
	}
	if (!t->ranked)
		return;
	for (i = 0; i < t->n; i++)
		if (t->rank[i] != best && t->khz[i] > low)
			low = t->khz[i];
	for (i = 0; i < t->n; i++)
		if (t->rank[i] == best && t->khz[i] <= low)
			t->khz[i] = low + 1000;
}

/*
 * path's content into buf (n bytes, with its newline; empty for the cpuN
 * directory itself): 1; 0 when it is a CPU path that does not exist here;
 * -1 when it is no CPU path at all, and the caller asks the real CRT.
 */
static inline int rk_cpu_file(const struct rk_cpus *t, const char *path, char *buf, size_t n)
{
	const size_t pre = sizeof(RK_CPU_ROOT) - 1;
	const char *p, *leaf;
	int cpu = 0, digits = 0, best = 0, i;

	if (n)
		buf[0] = 0;
	if (strncmp(path, RK_CPU_ROOT, pre))
		return -1;
	for (p = path + pre; *p >= '0' && *p <= '9' && digits < 4; p++, digits++)
		cpu = cpu * 10 + (*p - '0');
	if (!digits || (*p && *p != '/'))
		return -1;              /* cpufreq/, cpuidle/, ... */
	if (cpu >= t->n)
		return 0;
	leaf = *p ? p + 1 : p;
	if (!*leaf)
		return 1;
	if (!strcmp(leaf, "cpu_capacity")) {
		if (!t->ranked)
			return 0;       /* the clock decides */
		for (i = 0; i < t->n; i++)
			if (t->rank[i] > best || !i)
				best = t->rank[i];
		snprintf(buf, n, "%d\n", t->rank[cpu] == best ? RK_CAP_BIG : RK_CAP_LITTLE);
		return 1;
	}
	if (!strcmp(leaf, "cpufreq/cpuinfo_max_freq") && t->khz[cpu]) {
		snprintf(buf, n, "%ld\n", t->khz[cpu]);
		return 1;
	}
	if (!strcmp(leaf, "cpufreq/scaling_cur_freq") && t->khz[cpu]) {
		snprintf(buf, n, "%ld\n", t->cur_khz[cpu]);
		return 1;
	}
	if (!strcmp(leaf, "cpufreq/scaling_governor") && t->khz[cpu]) {
		snprintf(buf, n, "windows\n");
		return 1;
	}
	return 0;                       /* online included: absent reads as online */
}

/*
 * The CPUs thread idx of a group runs on, when the group was given mask: the
 * idx-th CPU of it alone. The whole mask for a thread that is none of the
 * group (idx < 0) or has no CPU left, for a mask of one CPU, and for all the
 * process has (proc), which is no choice of CPUs.
 */
static inline unsigned long long rkx_own_cpu(unsigned long long mask, unsigned long long proc, int idx)
{
	unsigned long long m = mask;

	if (idx < 0 || !proc || (mask & proc) == proc)
		return mask;
	while (idx-- > 0 && m)
		m &= m - 1;
	return m ? m & (0ull - m) : mask;
}

#endif
