/*
 * npu3588_win.c - charsiu's src/npu3588.c, with its SDOT code compiled in
 *
 * charsiu guards cpu_has_dot(), the CPU's share of an RK3588 decode call,
 * with __linux__, because it asks getauxval() whether the CPU has the
 * instruction. compat/sys/auxv.h answers that on Windows, so this file
 * defines the macro around charsiu's unchanged source, after the system
 * headers have been read without it. The integer sums are exact either way,
 * so no output bit changes. CHARSIU_NPU3588_CPU_SDOT=0 and
 * CHARSIU_CPU_SDOT=0 turn them off, as on Linux.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define _POSIX_C_SOURCE 200809L
#include <arm_neon.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef __linux__
#define __linux__ 1
#endif
#include "../../external/charsiu/src/npu3588.c"
