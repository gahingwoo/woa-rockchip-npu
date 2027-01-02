/*
 * triocache.c - npu_cache_test-trio: charsiu's RK3588 simulator as the NPU of
 *               triosim.h
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <stdio.h>

#include "charsiu.h"
#include "charsiu_npu3588.h"
#include "triosim.h"

static void *(*look)(unsigned, size_t);

static void *resolve(void *ctx, uint32_t iova, size_t len, int write)
{
	(void)ctx, (void)write;
	return look(iova, len);
}

static int task(const unsigned long long *w, unsigned n, void *(*at)(unsigned, size_t), int core)
{
	const char *why = "";

	look = at;
	if (!rk3588_sim_task((const uint64_t *)w, n, resolve, NULL, &why))
		return 0;
	fprintf(stderr, "core %d: %s\n", core, why);
	return -1;
}

__attribute__((constructor)) static void use_it(void) { sim_task = task; }
