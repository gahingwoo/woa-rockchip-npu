/*
 * unistd.h for charsiu on Windows: mingw's, plus sysconf for the CPU count
 * (llama.c sizes its thread pool from it).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_UNISTD_H
#define CHARSIU_COMPAT_UNISTD_H

#include_next <unistd.h>
#include <errno.h>
#include <io.h>

#define fsync(fd) _commit(fd)

#ifndef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_CONF    83
#define _SC_NPROCESSORS_ONLN    84
#define _SC_PAGESIZE            30
#endif

long sysconf(int name);

/* charsiu 0.3: chatcmd.c marks descriptors close-on-exec before /model starts
 * it again (sysconf(_SC_OPEN_MAX), fcntl in fcntl.h); the weight cache reads
 * records at an offset (pread, compat_win.c, safe across threads) */
#ifndef _SC_OPEN_MAX
#define _SC_OPEN_MAX            4
#endif
#include <sys/types.h>
long long charsiu_compat_pread(int fd, void *buf, size_t n, long long off);
#define pread(fd, b, n, o) charsiu_compat_pread(fd, b, n, o)

/* sched.h finds the CPUs with access() on /sys/devices/system/cpu/cpuN; those
 * paths are answered as stdio.h's fopen answers them, every other by the CRT */
int charsiu_compat_access(const char *path, int mode);
#ifndef CHARSIU_COMPAT_NO_ACCESS
#define access(p, m) charsiu_compat_access(p, m)
#endif

/* aclipcal.c finds its calibrator beside /proc/self/exe; there is none here
 * (int4_prepare.c starts it, sys/wait.h), so readlink only has to fail */
static inline long long readlink(const char *path, char *buf, size_t n)
{
	(void)path; (void)buf; (void)n;
	errno = ENOENT;
	return -1;
}

#endif
