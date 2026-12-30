/*
 * sys/file.h for charsiu on Windows: flock, which charsiu_calibrate takes so
 * that two loads of one model make its step table once (compat_win.c).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_FILE_H
#define CHARSIU_COMPAT_SYS_FILE_H

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

int flock(int fd, int op);

#endif
