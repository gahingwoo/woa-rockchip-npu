/*
 * nmpriv.h - rknpumcdm: a job's DMA buffer private data, from
 *            DxgkDdiRender to DxgkDdiSubmitCommand
 *
 * DxgkDdiRender gets a cursor into the DMA buffer's private data
 * (pDmaBufferPrivateData) as it gets one into the DMA buffer (pDmaBuffer),
 * and dxgkrnl takes what the driver advanced each by as the submission's
 * extent: SubmitCommand, CancelCommand and Patch then see the private
 * data's base with DmaBufferPrivateDataSubmissionStartOffset and EndOffset
 * around this submission's bytes. A render that writes the record without
 * advancing the cursor hands over an empty extent. That was the first M1
 * board run (TaishanPi 4M, 26300, 2026-12-16): every job rendered, every
 * submission arrived with no job in it and completed empty, so charsiu's
 * jobs never ran and no status was written.
 *
 * So the render puts the record at the cursor and advances it
 * (nm_priv_put), and the submission reads it at base + start
 * (nm_priv_find), taking an empty extent too when a whole record is there:
 * maliwddm, whose private data dxgkrnl 22631 handed back at offset 0 with
 * the whole size, read it at the base. Plain C, no WDK: the host test
 * (port/test/mcdmtest.c) runs both against a stand-in for dxgkrnl.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef NMPRIV_H
#define NMPRIV_H

#include "rknpu_ioctl.h"
#include "rknpu_mcdm.h"

#define NM_DMA_PRIV_MAGIC       0x31504D4Eu     /* "NMP1" */
#define NM_DMA_ACCT_MAGIC       0x31414D4Eu     /* "NMA1": an accounting packet, nothing else in the record */
#define NM_SLOTS                4u              /* a context's stream slots */

/* An output range of a cached heap, invalidated when the job has ended. */
typedef struct _NM_INVAL {
    void *Alloc;                /* NM_ALLOCATION: a heap of this DMA buffer's allocation list */
    unsigned int Off;           /* into it */
    unsigned int Size;
} NM_INVAL;

/* A job DMA buffer's private data: what DxgkDdiRender checked. */
typedef struct _NM_DMA_PRIV {
    unsigned int Magic;         /* NM_DMA_PRIV_MAGIC; anything else carries no job */
    unsigned int Node;
    unsigned int TaskCount;
    unsigned int Slot;
    unsigned int CbufKey;
    unsigned int StatusOff;     /* into StatusAlloc */
    unsigned int SlotGen;       /* the slot's generation (nmqueue.h nm_slot_free) */
    unsigned int RenderUs;      /* M3: DxgkDdiRender's own time for this job */
    unsigned long long Seq;     /* the caller's */
    long long RenderQpc;        /* M3: when DxgkDdiRender returned it (QPC) */
    void *Ctx;                  /* NM_CONTEXT */
    void *StatusAlloc;          /* NM_ALLOCATION: a heap of this DMA buffer's allocation list */
    unsigned int Invals;        /* RKNPU_MCDM_JOB_SYNC: ranges in Inval */
    unsigned int Chain;         /* the slot's copies are linked in chains of this many; 1: not */
    NM_INVAL Inval[RKNPU_MCDM_INVALS_MAX];
    rknpu_task Tasks[RKNPU_MAX_TASKS];  /* pointing at the slot's copies */
} NM_DMA_PRIV;

/* Render: no job here unless this render puts one (dxgkrnl hands the
 * private data out again as it was left). */
static __inline void nm_priv_clear(void *cursor, unsigned int room)
{
    if (cursor != 0 && room >= sizeof(NM_DMA_PRIV))
        ((NM_DMA_PRIV *)cursor)->Magic = 0;
}

/* Render: the record at *cursor, and the cursor past it. 0 if it does not fit. */
static __inline int nm_priv_put(void **cursor, unsigned int room, const NM_DMA_PRIV *p)
{
    if (*cursor == 0 || room < sizeof(NM_DMA_PRIV))
        return 0;
    *(NM_DMA_PRIV *)*cursor = *p;
    *cursor = (unsigned char *)*cursor + sizeof(NM_DMA_PRIV);
    return 1;
}

/*
 * SubmitCommand, CancelCommand: the job record of this submission, or 0.
 * Read at base + start; the extent must hold it, or be empty with a whole
 * record after start (see above). Only a record whose fields are in range
 * is a job.
 */
static __inline NM_DMA_PRIV *nm_priv_find(void *base, unsigned int size, unsigned int start, unsigned int end,
                                          unsigned int nodes)
{
    NM_DMA_PRIV *p;

    if (base == 0 || start > size || size - start < sizeof(NM_DMA_PRIV))
        return 0;
    if (end != start && (end < start || end - start < sizeof(NM_DMA_PRIV)))
        return 0;
    p = (NM_DMA_PRIV *)((unsigned char *)base + start);
    if (p->Magic != NM_DMA_PRIV_MAGIC || p->Node >= nodes || p->TaskCount == 0 ||
        p->TaskCount > RKNPU_MAX_TASKS || p->Slot >= NM_SLOTS || p->Ctx == 0 ||
        p->Invals > RKNPU_MCDM_INVALS_MAX || p->Chain > RKNPU_MAX_TASKS)
        return 0;
    return p;
}

/* SubmitCommand: is this submission an accounting packet? As nm_priv_find. */
static __inline int nm_priv_acct(const void *base, unsigned int size, unsigned int start, unsigned int end)
{
    if (base == 0 || start > size || size - start < sizeof(NM_DMA_PRIV) ||
        (end != start && (end < start || end - start < sizeof(NM_DMA_PRIV))))
        return 0;
    return ((const NM_DMA_PRIV *)((const unsigned char *)base + start))->Magic == NM_DMA_ACCT_MAGIC;
}

typedef char nm_dma_priv_size_check[sizeof(NM_DMA_PRIV) % 8 == 0 ? 1 : -1];

#endif /* NMPRIV_H */
