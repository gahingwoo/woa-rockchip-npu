/*
 * npu_dev.h - the device as npu_gemm.c keeps it, for the code that runs jobs
 * on it: npu_gemm.c (matrix products) and conv_layer.c (convolutions)
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef NPU_DEV_H
#define NPU_DEV_H

#include <stddef.h>
#include <stdint.h>

#include "charsiu.h"
#include "npu_gemm.h"

#define CORES      3u
#define MARGIN     32768u               /* the NPU's DMA may run past a buffer's data */
#define WAIT_NS    2000000000ll
#define UP(v, a)   (((v) + (a) - 1) / (a) * (a))
#define MIN(a, b)  ((a) < (b) ? (a) : (b))
#define CLASSES    34u                  /* buffer sizes: 64 KiB to 4 GiB, two an octave */
#define ITEM_CELLS 16384u               /* output cells one thread takes at a time, about */

/* one of the two rounds in hand: its input, output and register streams */
struct slot {
	struct charsiu_bo in[CLASSES], out[CLASSES], reg;
	struct charsiu_bo *ib, *ob;     /* this product's */
	struct charsiu_task *task;
	unsigned ntask, captask;
};

struct core {
	struct charsiu_device *dev;
	struct slot slot[2];
	int busy;
};

struct gemm_dev {
	struct core core[CORES];
	unsigned cores;
	int dead;
};

uint64_t gemm_now(void);
/* the time since *t goes to a stage of gemm_times(), and the next one starts */
void gemm_lap(unsigned stage, uint64_t *t);
/* fn(arg, 0 .. n - 1), on the caller's threads if it gave any */
void gemm_spread(const struct gemm_par *par, void (*fn)(void *, size_t), void *arg, size_t n);
/* what this thread wrote is on its way to memory before another one tells the NPU */
void gemm_drain(void);

void gemm_bo_drop(struct charsiu_device *dev, struct charsiu_bo *bo);
/* at least `size` bytes; the contents are not kept */
int gemm_bo_need(struct charsiu_device *dev, struct charsiu_bo *bo, size_t size);
/* a buffer of at least `size` bytes out of a slot's set; NULL if there is none */
struct charsiu_bo *gemm_bo_class(struct charsiu_device *dev, struct charsiu_bo *set, size_t size);
/* room for `want` tasks and their streams of task_bytes each */
int gemm_task_need(struct charsiu_device *dev, struct slot *sl, unsigned want, size_t task_bytes);
/* clean the slot's input and streams and start its tasks; wt: the weights' handle */
int gemm_start(struct core *co, struct slot *sl, uint32_t wt);

#endif
