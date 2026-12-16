/*
 * nmpage.h - rknpumcdm: the paging node's work, run on the node
 *
 * VidMm hands the driver its paging operations one at a time
 * (DxgkDdiBuildPagingBuffer) and later submits the paging buffer they went
 * into on the paging node (node 3, a COPY engine). Until PagingOnNode, the
 * driver did each operation's work (a heap's kernel view, its cache
 * maintenance, its IOMMU entries and the TLB zap) on the CPU while the
 * buffer was built, and the submission completed at once: dxgkrnl saw the
 * node run for microseconds and Task Manager's Copy graph stayed at 0 while
 * a gigabyte was being mapped.
 *
 * With PagingOnNode 1 (the default) the build only records the operation
 * (command.c: the page frames copied, nothing mapped) on a ring, numbered,
 * and puts the number into the paging buffer's private data; the
 * submission becomes a packet on this node's queue that says "every
 * operation up to number UpTo"; a worker thread takes the packets in order,
 * does the recorded work, and only then tells dxgkrnl DMA_COMPLETED. The
 * node's running time is then the time the work takes.
 *
 * The rules:
 *
 *   - Operations run in the order they were built, each once: a packet runs
 *     the ring from the first operation not yet done up to its UpTo. A
 *     packet whose operations already ran (an earlier packet or a flush
 *     reached them) completes with nothing to do.
 *   - A packet whose private data carries no record (the extent is empty
 *     or holds none) takes UpTo = every operation built so far: work done
 *     early, never late, never twice.
 *   - Fences complete in submission order (one worker, one queue).
 *   - A preemption is answered at the packet boundary, as on the core
 *     nodes (nmqueue.h): the running packet finishes, what is queued goes
 *     back to dxgkrnl, which resubmits it.
 *   - A reset cannot stop CPU work half way: the running packet is the
 *     aborted one (LastAbortedFenceId), its work still finishes, and its
 *     completion is never sent (the epoch changed). The driver then runs
 *     every operation built so far before the node takes packets again, so
 *     nothing VidMm asked for is lost, whatever dxgkrnl resubmits.
 *
 * Plain C, no WDK: the host test (port/test/mcdmtest.c) runs it.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef NMPAGE_H
#define NMPAGE_H

#include "nmqueue.h"        /* nmq_note and its kinds */

#define NMP_DEPTH               32u     /* paging packets the node holds */
#define NMP_RING                2048u   /* operations built and not yet done */
#define NMP_REC_MAGIC           0x31474150u     /* "PAG1" */
#define NMP_PRIV_BYTES          (16u * 1024u)   /* the paging buffer's private data: 1024 records */

/* A record in the paging buffer's private data, one per operation built. */
typedef struct nmp_rec {
    unsigned int Magic;         /* NMP_REC_MAGIC */
    unsigned int Op;            /* DXGK_BUILDPAGINGBUFFER_OPERATION, for the reader */
    unsigned long long Seq;     /* the operation's number; or, for one with no work, the last built */
} nmp_rec;

typedef char nmp_rec_size_check[sizeof(nmp_rec) == 16 ? 1 : -1];

/* BuildPagingBuffer: the record at *cursor and the cursor past it. 0 if it does not fit. */
static __inline int nmp_rec_put(void **cursor, unsigned int room, unsigned int op, unsigned long long seq)
{
    nmp_rec *r;

    if (*cursor == 0 || room < sizeof(nmp_rec))
        return 0;
    r = (nmp_rec *)*cursor;
    r->Magic = NMP_REC_MAGIC;
    r->Op = op;
    r->Seq = seq;
    *cursor = (unsigned char *)*cursor + sizeof(nmp_rec);
    return 1;
}

/*
 * SubmitCommand: how far this paging buffer goes. The highest record in
 * [start, end) that names an operation already built; with none, every
 * operation built (*exact 0).
 */
static __inline unsigned long long nmp_upto(const void *base, unsigned int size, unsigned int start, unsigned int end,
                                            unsigned long long built, int *exact)
{
    unsigned long long upto = 0;
    unsigned int off;
    int found = 0;

    if (base != 0 && start <= end && end <= size) {
        for (off = start; end - off >= sizeof(nmp_rec); off += (unsigned int)sizeof(nmp_rec)) {
            const nmp_rec *r = (const nmp_rec *)((const unsigned char *)base + off);

            if (r->Magic != NMP_REC_MAGIC || r->Seq > built)
                continue;
            found = 1;
            if (r->Seq > upto)
                upto = r->Seq;
        }
    }
    *exact = found;
    return found ? upto : built;
}

/* The operations: numbered from 1; Built and Done only rise. */
typedef struct nmp_ring {
    unsigned long long Built;   /* the last operation recorded */
    unsigned long long Done;    /* the last operation run */
} nmp_ring;

/* Room for one more operation? */
static __inline int nmp_ring_room(const nmp_ring *r)
{
    return r->Built - r->Done < NMP_RING;
}

/* The ring slot of operation `seq`. */
static __inline unsigned int nmp_ring_slot(unsigned long long seq)
{
    return (unsigned int)(seq % NMP_RING);
}

/* A paging packet: its fence and how far it goes. */
typedef struct nmp_pkt {
    unsigned int Fence;
    unsigned int Pad;
    unsigned long long UpTo;
} nmp_pkt;

/* The paging node's queue. Every field under dxgkrnl's interrupt lock. */
typedef struct nmp_node {
    nmp_pkt Q[NMP_DEPTH];
    unsigned int Node;
    unsigned int Head;
    unsigned int Count;
    unsigned char Running;          /* Q[Head] is with the worker */
    unsigned char PreemptPending;
    unsigned char Resetting;        /* a reset is under way: the worker takes nothing */
    unsigned char Pad;
    unsigned int PreemptFence;
    unsigned int LastCompleted;
    unsigned int LastSubmitted;
    unsigned int LastAborted;
    unsigned int Epoch;             /* changes on every abort */
    unsigned int QueueMax;
    /* counters: read without the lock for MCDM_INFO */
    unsigned int Submitted, Completed, PreemptAsks, Preempted, Dropped, Aborted, EngineResets, AdapterResets;
    unsigned int Full;
} nmp_node;

static __inline void nmp_init(nmp_node *q, unsigned int node)
{
    unsigned char *p = (unsigned char *)q;
    unsigned int i;

    for (i = 0; i < sizeof(*q); i++)
        p[i] = 0;
    q->Node = node;
}

/* A submission. 0, or -1 when the queue is full. The caller wakes the worker. */
static __inline int nmp_push(nmp_node *q, unsigned int fence, unsigned long long upto)
{
    nmp_pkt *p;

    if (q->Count == NMP_DEPTH) {
        q->Full++;
        return -1;
    }
    p = &q->Q[(q->Head + q->Count) % NMP_DEPTH];
    p->Fence = fence;
    p->Pad = 0;
    p->UpTo = upto;
    q->Count++;
    q->Submitted++;
    q->LastSubmitted = fence;
    if (q->Count > q->QueueMax)
        q->QueueMax = q->Count;
    return 0;
}

/* The worker: the next packet to run, with the epoch it runs in. 1 if there is one. */
static __inline int nmp_take(nmp_node *q, nmp_pkt *out, unsigned int *epoch)
{
    if (q->Running || q->Resetting || q->Count == 0)
        return 0;
    *out = q->Q[q->Head];
    *epoch = q->Epoch;
    q->Running = 1;
    return 1;
}

/*
 * The worker has done the packet's work. Completed (and a pending
 * preemption answered) unless a reset took the packet meanwhile: then
 * nothing is said, the reset already counted it. 1 if it completed.
 */
static __inline int nmp_done(nmp_node *q, unsigned int epoch, nmq_note *notes, unsigned int *count)
{
    if (!q->Running || epoch != q->Epoch)
        return 0;
    q->LastCompleted = q->Q[q->Head].Fence;
    q->Head = (q->Head + 1) % NMP_DEPTH;
    q->Count--;
    q->Running = 0;
    q->Completed++;
    nmq_note_add(notes, count, NMQ_NOTE_COMPLETED, q->Node, q->LastCompleted, 0, 0);
    if (q->PreemptPending) {
        q->Dropped += q->Count;
        q->Count = 0;
        q->PreemptPending = 0;
        q->Preempted++;
        nmq_note_add(notes, count, NMQ_NOTE_PREEMPTED, q->Node, q->PreemptFence, q->LastCompleted, 0);
    }
    return 1;
}

/* DxgkDdiPreemptCommand on the paging node. */
static __inline void nmp_preempt(nmp_node *q, unsigned int fence, nmq_note *notes, unsigned int *count)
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
 * An engine reset (adapter 0) or an adapter one (adapter 1): the running
 * packet is the aborted one, the queue empties, the worker takes nothing
 * until nmp_reset_done. Returns LastAbortedFenceId.
 */
static __inline unsigned int nmp_abort(nmp_node *q, int adapter)
{
    unsigned int fence = q->LastCompleted;

    if (q->Running) {
        fence = q->Q[q->Head].Fence;
        q->Aborted++;
        q->Head = (q->Head + 1) % NMP_DEPTH;
        q->Count--;
    }
    q->Epoch++;
    q->Dropped += q->Count;
    q->Count = 0;
    q->Running = 0;
    q->PreemptPending = 0;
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

/* The reset is over (every operation built has run): the node takes packets again. */
static __inline void nmp_reset_done(nmp_node *q)
{
    q->Resetting = 0;
}

#endif /* NMPAGE_H */
