/*
 * triosim.h - rknpumcdm.sys on the made-up NPU (triosim.c), for a program on
 *             the other side of the D3DKMT thunks (triokmt.c)
 *
 * Plain C: the two sides have their own LONG and HANDLE.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TRIOSIM_H
#define TRIOSIM_H

void sim_on(void);                              /* once: the driver starts */
unsigned long long sim_ticks(void);             /* 10 a microsecond */
void sim_run(unsigned us);

/* handles are small numbers, 0 none; statuses are NTSTATUS */
unsigned sim_device(void);
void sim_device_end(unsigned dev);
unsigned sim_heap(unsigned dev, const void *priv, unsigned long long size);
void sim_heap_end(unsigned dev, unsigned heap);
void *sim_heap_cpu(unsigned heap);
void sim_heaps_resident(const unsigned *heaps, unsigned n);
void sim_evict_all(void);                       /* VidMm takes every heap; the pages wait where they were */
unsigned sim_context(unsigned dev, unsigned node);
void sim_context_end(unsigned ctx);
int sim_render(unsigned ctx, const void *cmd, unsigned len, const unsigned *heaps, unsigned n);
/* fences of a context's node: the last one in, the last one done */
unsigned sim_last_in(unsigned ctx), sim_last_done(unsigned ctx);
int sim_escape(unsigned dev, void *buf, unsigned size);

/* what the NPU does with a task's stream: 0, or -1 (a fault). Given by the
 * test; at() gives the memory behind an NPU address, or NULL */
extern int (*sim_task)(const unsigned long long *words, unsigned n, void *(*at)(unsigned iova, size_t len), int core);
/* the next task on a core ends like this (1 never, 2 a fault, 3 a DMA error) */
void sim_spoil(unsigned core, int how);
/* counts since sim_on: starts, tasks whose core was not as it should be */
unsigned long sim_starts(void), sim_chains(void), sim_wrong(void);

#endif
