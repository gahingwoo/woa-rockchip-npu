/*
 * sys/wait.h for charsiu on Windows. charsiu forks charsiu_calibrate to make
 * an int4 step table for a model that has none (aclipcal.c); there is no
 * fork here, so fork() fails with ENOSYS. charsiu never gets that far:
 * int4_prepare.c makes the table before the model is loaded, in a process of
 * its own, and win/calibrate_win.c gives the calibrator its two passes.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_WAIT_H
#define CHARSIU_COMPAT_SYS_WAIT_H

#include <errno.h>
#include <sys/types.h>

#define WIFEXITED(s)    (((s) & 0x7f) == 0)
#define WEXITSTATUS(s)  (((s) >> 8) & 0xff)
#define WIFSIGNALED(s)  (((s) & 0x7f) != 0)
#define WTERMSIG(s)     ((s) & 0x7f)

static inline int fork(void) { errno = ENOSYS; return -1; }
static inline int waitpid(int pid, int *st, int opt) { (void)pid; (void)opt; *st = 0x7f; errno = ECHILD; return -1; }

#endif
