/*
 * sys/stat.h for charsiu on Windows: mingw's, with POSIX's two-argument
 * mkdir (npupool.c's weight cache directory).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_STAT_H
#define CHARSIU_COMPAT_SYS_STAT_H

#include_next <sys/stat.h>
#include <io.h>
#include <direct.h>

#define mkdir(path, mode) _mkdir(path)

/* charsiu 0.3 (npupool.c): mark a weight cache file used, utimensat(AT_FDCWD,
 * path, NULL, 0) = now; through the CRT's _utime */
#include <sys/utime.h>
#define AT_FDCWD (-100)
struct timespec;
static inline int utimensat(int dirfd, const char *path, const struct timespec *t, int flags)
{
	(void)dirfd; (void)t; (void)flags;
	return _utime(path, NULL);
}

#endif
