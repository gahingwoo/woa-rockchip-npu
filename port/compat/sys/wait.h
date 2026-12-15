/*
 * sys/wait.h for charsiu on Windows. charsiu 0.3 forks charsiu_calibrate
 * to make an int4 step table for a model that has none (aclipcal.c); there
 * is no fork here, so fork() fails with ENOSYS and charsiu says it uses the
 * plain int4 steps, which is its own answer to a calibration that cannot
 * run. Make the table on a Linux machine and set CHARSIU_NPU_W4_ACLIP to it.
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
