/*
 * stdio.h for charsiu on Windows: the CRT's, with fopen through compat_win.c
 * (M7). charsiu finds the fast CPU cluster by reading
 * /sys/devices/system/cpu/cpuN/cpufreq/cpuinfo_max_freq (llama.c,
 * cpus_fastest_cluster; from 0.3 on sched.h, which also asks access(), see
 * unistd.h) and pins the decode thread to it; Windows has no
 * sysfs, so that read failed and the thread went wherever the scheduler put
 * it, an A53 as often as an A72. compat_win.c answers those few files from
 * what Windows knows about each processor and passes every other path to
 * the CRT. CHARSIU_WIN_SYSFS=0 turns it off (M6's behaviour).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_STDIO_H
#define CHARSIU_COMPAT_STDIO_H

#include_next <stdio.h>

FILE *charsiu_compat_fopen(const char *path, const char *mode);

/* rename(2) replaces the target, the CRT's refuses to: a weight cache that no
 * longer matched was written at every start and never took the old one's
 * place. In compat_win.c. */
int charsiu_compat_replace(const char *from, const char *to);
#define rename(a, b)    charsiu_compat_replace(a, b)

/* charsiu 0.3 (chatcmd.c): POSIX getline, in compat_win.c */
#include <sys/types.h>
long long charsiu_compat_getline(char **line, size_t *cap, FILE *f);
#define getline(l, c, f) charsiu_compat_getline(l, c, f)
int dprintf(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#ifndef CHARSIU_COMPAT_NO_FOPEN
#define fopen(p, m) charsiu_compat_fopen(p, m)
#endif

#endif
