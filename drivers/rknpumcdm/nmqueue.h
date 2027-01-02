/*
 * nmqueue.h - rknpumcdm: a core node's queue between DxgkDdiSubmitCommand
 *             and the job's end, and what dxgkrnl is told about it
 *
 * One queue per NPU core node. The driver (command.c) holds the core's
 * interrupt lock around every call here and does the hardware work itself
 * (start, stop, status write, _DSM reset); this file is only the fence
 * bookkeeping, so the host test (port/test/mcdmtest.c) can run it against a
 * stand-in for dxgkrnl. Plain C, no WDK.
 *
 * The rules it keeps, from Microsoft's "TDR in Windows 8 and later" and
 * DXGKARGCB_NOTIFY_INTERRUPT_DATA:
 *
 *   - Fences complete in submission order; an entry with no job (an empty
 *     render) completes in its turn.
 *   - LastCompleted moves only when a job completes, when an engine reset
 *     succeeds (to the LastAbortedFenceId it returned) and on an adapter
 *     reset (to the last fence submitted).
 *   - LastAbortedFenceId is the fence of the job that was running when the
 *     reset came, or LastCompleted when none was; it can never be below
 *     LastCompleted nor above the last fence submitted (bugcheck 0x119).
 *   - A preemption is answered once, with DMA_PREEMPTED carrying the
 *     preemption fence and LastCompleted: at once when no job runs, else
 *     when the running job ends (an RKNPU job cannot be stopped and
 *     resumed). The entries behind it are handed back: dxgkrnl resubmits
 *     them, so their stream slots stay taken.
 *   - A reset hands the queued entries back the same way. The running job
 *     is aborted: dxgkrnl never resubmits it, so its slot is freed here.
 *
 * A slot is freed through its generation (nm_slot_free), so a slot freed by
 * a reset and taken again by a new render is not freed a second time by a
 * late CancelCommand of the aborted buffer.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef NMQUEUE_H
#define NMQUEUE_H

#include "rknpu_ioctl.h"
#include "rknpu_mcdm.h"

#define NMQ_DEPTH               16u     /* entries a core node holds */
#define NMQ_NOTES_MAX           2u

/* What dxgkrnl is told, once the core's lock is dropped (command.c NmNotify). */
#define NMQ_NOTE_COMPLETED      1       /* DXGK_INTERRUPT_DMA_COMPLETED */
#define NMQ_NOTE_PREEMPTED      2       /* DXGK_INTERRUPT_DMA_PREEMPTED */
#define NMQ_NOTE_FAULTED        3       /* DXGK_INTERRUPT_DMA_FAULTED */

typedef struct nmq_note {
    int Type;
    unsigned int Node;
    unsigned int Fence;         /* COMPLETED: the fence; PREEMPTED: the preemption fence; FAULTED: the job's */
    unsigned int LastCompleted; /* PREEMPTED */
    int Status;                 /* FAULTED: an NTSTATUS */
} nmq_note;

/* A job between SubmitCommand and its end. */
typedef struct nmq_job {
    unsigned int Fence;
    unsigned int TaskCount;     /* 0: an empty entry, completed in its turn */
    unsigned int CbufKey;
    unsigned int Chain;         /* NM_DMA_PRIV.Chain */
    unsigned int Slot;
    unsigned int SlotGen;       /* the slot's generation when the render took it */
    unsigned int RenderUs;      /* M3: DxgkDdiRender's own time (rknpu_mcdm_status.render_us) */
    void *Ctx;                  /* NM_CONTEXT */
    unsigned char *StatusKva;   /* 0: no status to write */
    unsigned long long Seq;
    long long RenderQpc;        /* M3: DxgkDdiRender's return; 0 for an empty entry */
    long long SubmitQpc;
    long long StartQpc;
    unsigned int Invals;        /* output ranges to invalidate when it has ended */
    unsigned int InvalSize[RKNPU_MCDM_INVALS_MAX];
    unsigned char *InvalKva[RKNPU_MCDM_INVALS_MAX];
    rknpu_task Tasks[RKNPU_MAX_TASKS];
} nmq_job;

/* A core node's queue. Every field under the core's interrupt lock. */
typedef struct nmq_node {
    nmq_job Q[NMQ_DEPTH];
    unsigned int Node;
    unsigned int Head;
    unsigned int Count;
    unsigned char Running;          /* Q[Head] is on the core (or faulted and held) */
    unsigned char PreemptPending;   /* answer PreemptFence when the running job ends */
    unsigned char NeedReset;        /* a job faulted: reset the core before the next */
    unsigned char FaultHeld;        /* Q[Head] faulted and dxgkrnl was told DMA_FAULTED */
    unsigned char Resetting;        /* a reset is under way: start nothing */
    unsigned char ResetFirst;       /* a failed job's core is reset before any other job (NpuPerProcess) */
    unsigned char Acct;             /* an accounting packet (AcctFence) lasts; the queue is empty */
    unsigned char Pad;
    unsigned int AcctFence;
    unsigned int PreemptFence;
    unsigned int LastCompleted;
    unsigned int LastSubmitted;
    unsigned int LastAborted;
    unsigned int QueueMax;
    /* counters: read without the lock for MCDM_INFO */
    unsigned int Started, Completed, Faulted, FaultNotes;
    unsigned int PreemptAsks, Preempted, Aborted, Dropped, EngineResets, AdapterResets;
} nmq_node;

/*
 * The driver's side: may the core take a job now (no escaped job holds it,
 * none is about to), start one, free a stream slot. Start returns 0 when the
 * core may not run the job (its IOMMU is off) and has then written the job's
 * status: the job completes as a failed one and the core is owed a reset.
 */
typedef struct nmq_ops {
    void *Drv;
    int (*CoreBusy)(void *drv, unsigned int node);
    int (*Start)(void *drv, unsigned int node, nmq_job *job);
    void (*SlotFree)(void *drv, void *ctx, unsigned int slot, unsigned int gen);
} nmq_ops;

static __inline void nmq_note_add(nmq_note *notes, unsigned int *count, int type, unsigned int node,
                                  unsigned int fence, unsigned int last, int status)
{
    /* a later DMA_COMPLETED replaces an earlier one: a fence says every
     * earlier one on the node is done too */
    if (type == NMQ_NOTE_COMPLETED && *count > 0 && notes[*count - 1].Type == type) {
        notes[*count - 1].Fence = fence;
        return;
    }
    if (*count >= NMQ_NOTES_MAX)
        return;
    notes[*count].Type = type;
    notes[*count].Node = node;
    notes[*count].Fence = fence;
    notes[*count].LastCompleted = last;
    notes[*count].Status = status;
    (*count)++;
}

static __inline void nmq_init(nmq_node *q, unsigned int node)
{
    unsigned char *p = (unsigned char *)q;
    unsigned int i;

    for (i = 0; i < sizeof(*q); i++)
        p[i] = 0;
    q->Node = node;
}

static __inline nmq_job *nmq_head(nmq_node *q)
{
    return &q->Q[q->Head];
}

static __inline void nmq_pop(nmq_node *q)
{
    q->Head = (q->Head + 1) % NMQ_DEPTH;
    q->Count--;
}

/* The head to the core if the core is free; empty entries complete in their turn. */
static __inline void nmq_advance(nmq_node *q, const nmq_ops *ops, nmq_note *notes, unsigned int *count)
{
    while (!q->Running && !q->Resetting && q->Count != 0) {
        nmq_job *h = nmq_head(q);

        if (h->TaskCount == 0) {
            q->LastCompleted = h->Fence;
            nmq_note_add(notes, count, NMQ_NOTE_COMPLETED, q->Node, h->Fence, 0, 0);
            nmq_pop(q);
            continue;
        }
        if (ops->CoreBusy(ops->Drv, q->Node))
            break;
        if (!ops->Start(ops->Drv, q->Node, h)) {
            ops->SlotFree(ops->Drv, h->Ctx, h->Slot, h->SlotGen);
            q->NeedReset = 1;
            q->Resetting = q->ResetFirst;
            q->Faulted++;
            q->Completed++;
            q->LastCompleted = h->Fence;
            nmq_note_add(notes, count, NMQ_NOTE_COMPLETED, q->Node, h->Fence, 0, 0);
            nmq_pop(q);
            continue;
        }
        q->Running = 1;
        q->Started++;
        break;
    }
}

/* A submission. 0, or -1 when the queue is full. */
static __inline int nmq_push(nmq_node *q, const nmq_job *job, const nmq_ops *ops, nmq_note *notes,
                             unsigned int *count)
{
    if (q->Count == NMQ_DEPTH)
        return -1;
    q->Q[(q->Head + q->Count) % NMQ_DEPTH] = *job;
    q->Count++;
    q->LastSubmitted = job->Fence;
    if (q->Count > q->QueueMax)
        q->QueueMax = q->Count;
    nmq_advance(q, ops, notes, count);
    return 0;
}

/*
 * The running job has ended (the driver wrote its status). ok: it did all
 * its tasks. A failed job either completes like any other and the core is
 * owed a reset (fault_report 0), or is held on the core while dxgkrnl is
 * told DMA_FAULTED with `status` and resets the engine (fault_report 1).
 */
static __inline void nmq_complete(nmq_node *q, int ok, int fault_report, int status, const nmq_ops *ops,
                                  nmq_note *notes, unsigned int *count)
{
    nmq_job *h = nmq_head(q);

    if (!q->Running || q->FaultHeld)
        return;
    if (!ok) {
        q->Faulted++;
        if (fault_report) {
            q->FaultHeld = 1;
            q->FaultNotes++;
            nmq_note_add(notes, count, NMQ_NOTE_FAULTED, q->Node, h->Fence, 0, status);
            return;
        }
        q->NeedReset = 1;
        /* What the failed job still has on the bus must not meet the next
         * process's directory: the driver resets the core first, then calls
         * nmq_reset_done. */
        q->Resetting = q->ResetFirst;
    }
    ops->SlotFree(ops->Drv, h->Ctx, h->Slot, h->SlotGen);
    q->LastCompleted = h->Fence;
    q->Completed++;
    nmq_pop(q);
    q->Running = 0;
    nmq_note_add(notes, count, NMQ_NOTE_COMPLETED, q->Node, q->LastCompleted, 0, 0);
    if (q->PreemptPending) {
        /* the boundary is here: what is queued goes back to dxgkrnl */
        q->Dropped += q->Count;
        q->Count = 0;
        q->PreemptPending = 0;
        q->Preempted++;
        nmq_note_add(notes, count, NMQ_NOTE_PREEMPTED, q->Node, q->PreemptFence, q->LastCompleted, 0);
        return;
    }
    nmq_advance(q, ops, notes, count);
}

/*
 * The accounting packet (trio.c): a fence that completes when the driver says
 * so, with nothing on the core. 1: it lasts, until nmq_acct_end. 0: something
 * is queued or runs, and it is an empty entry like any other. It never has
 * anything behind it: the driver ends it before it pushes, preempts or aborts.
 */
static __inline int nmq_acct_begin(nmq_node *q, unsigned int fence)
{
    if (q->Acct || q->Running || q->Count != 0)
        return 0;
    q->Acct = 1;
    q->AcctFence = fence;
    q->LastSubmitted = fence;
    return 1;
}

static __inline void nmq_acct_end(nmq_node *q, nmq_note *notes, unsigned int *count)
{
    if (!q->Acct)
        return;
    q->Acct = 0;
    q->LastCompleted = q->AcctFence;
    nmq_note_add(notes, count, NMQ_NOTE_COMPLETED, q->Node, q->AcctFence, 0, 0);
}

/* DxgkDdiPreemptCommand on this node. */
static __inline void nmq_preempt(nmq_node *q, unsigned int fence, nmq_note *notes, unsigned int *count)
{
    q->PreemptAsks++;
    if (q->Running) {
        q->Dropped += q->Count - 1;
        q->Count = 1;
        q->PreemptPending = 1;
        q->PreemptFence = fence;
        return;
    }
    q->Dropped += q->Count;
    q->Count = 0;
    q->PreemptPending = 0;
    q->Preempted++;
    nmq_note_add(notes, count, NMQ_NOTE_PREEMPTED, q->Node, fence, q->LastCompleted, 0);
}

/*
 * An engine reset (adapter 0) or an adapter-wide one (adapter 1), once the
 * driver has stopped the running job on the core. The queue empties and
 * the node starts nothing until nmq_reset_done. Returns
 * LastAbortedFenceId; *was_running says a job of this queue was on the
 * core (the core then needs its reset).
 */
static __inline unsigned int nmq_abort(nmq_node *q, int adapter, const nmq_ops *ops, int *was_running)
{
    unsigned int fence = q->LastCompleted;

    *was_running = q->Running;
    if (q->Running) {
        nmq_job *h = nmq_head(q);

        fence = h->Fence;
        ops->SlotFree(ops->Drv, h->Ctx, h->Slot, h->SlotGen);
        q->Aborted++;
        nmq_pop(q);
    }
    q->Dropped += q->Count;
    q->Count = 0;
    q->Running = 0;
    q->PreemptPending = 0;
    q->FaultHeld = 0;
    q->Resetting = 1;
    if (adapter) {
        q->AdapterResets++;
        q->LastCompleted = q->LastSubmitted;
    } else {
        q->EngineResets++;
        q->LastCompleted = fence;
    }
    q->LastAborted = fence;
    return fence;
}

/* The reset is over: the node takes jobs again. */
static __inline void nmq_reset_done(nmq_node *q, const nmq_ops *ops, nmq_note *notes, unsigned int *count)
{
    q->Resetting = 0;
    q->NeedReset = 0;
    nmq_advance(q, ops, notes, count);
}

/*
 * A context's stream slots. A busy slot holds its generation (never 0), a
 * free one 0; NM_SLOT_CAS(p, new, old) is an atomic compare-exchange that
 * returns the old value (InterlockedCompareExchange in the driver).
 */
#ifndef NM_SLOT_LONG
#define NM_SLOT_LONG            long
#endif
#ifndef NM_SLOT_CAS
#define NM_SLOT_CAS(p, n, o)    __sync_val_compare_and_swap((p), (o), (n))
#endif
#ifndef NM_SLOT_INC
#define NM_SLOT_INC(p)          __sync_add_and_fetch((p), 1)
#endif

/* A free slot of `slots`, taken with a new generation: its index, or -1. */
static __inline int nm_slot_try(volatile NM_SLOT_LONG *busy, unsigned int slots, volatile NM_SLOT_LONG *gen_counter,
                                unsigned int first, unsigned int *gen)
{
    unsigned int i;
    NM_SLOT_LONG g;

    do
        g = NM_SLOT_INC(gen_counter) & 0x7FFFFFFF;
    while (g == 0);
    for (i = 0; i < slots; i++) {
        unsigned int s = (first + i) % slots;

        if (NM_SLOT_CAS(&busy[s], g, 0) == 0) {
            *gen = (unsigned int)g;
            return (int)s;
        }
    }
    return -1;
}

/* Free a slot only if it still holds the generation it was taken with. 1 if freed. */
static __inline int nm_slot_free(volatile NM_SLOT_LONG *busy, unsigned int slots, unsigned int slot, unsigned int gen)
{
    if (slot >= slots || gen == 0)
        return 0;
    return NM_SLOT_CAS(&busy[slot], 0, (NM_SLOT_LONG)gen) == (NM_SLOT_LONG)gen;
}

#endif /* NMQUEUE_H */
