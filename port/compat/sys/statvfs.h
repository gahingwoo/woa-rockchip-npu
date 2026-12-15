/*
 * sys/statvfs.h for charsiu on Windows: free space on the volume that holds
 * a path (charsiu 0.3's weight cache asks before it writes), from
 * GetDiskFreeSpaceExA in compat_win.c. Block size 1, so every count is bytes.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_STATVFS_H
#define CHARSIU_COMPAT_SYS_STATVFS_H

typedef unsigned long long fsblkcnt_t;

struct statvfs {
	unsigned long f_bsize, f_frsize;
	fsblkcnt_t f_blocks, f_bfree, f_bavail;
};

int statvfs(const char *path, struct statvfs *st);

#endif
