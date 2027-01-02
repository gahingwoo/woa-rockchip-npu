/*
 * rknpu_mcdm.h - M1 of rknpumcdm.sys: NPU jobs through the dxgkrnl scheduler
 *
 * M0 carried every rknpu.sys IOCTL over one D3DKMTEscape (rknpu_escape.h).
 * M1 moves the job itself onto the adapter's engine nodes, so dxgkrnl
 * schedules it and Task Manager sees it:
 *
 *   memory   An NPU heap is a VidMm allocation (D3DKMTCreateAllocation2
 *            with rknpu_mcdm_alloc as its private data) in the adapter's
 *            aperture segment. The driver gives it a fixed NPU address
 *            (IOVA) when it is created and maps its pages into the NPU
 *            IOMMU when VidMm maps it into the aperture
 *            (DxgkDdiBuildPagingBuffer, MAP_APERTURE_SEGMENT), so the
 *            address never changes while the heap lives. The caller makes it
 *            resident (D3DKMTMakeResident) and maps it (D3DKMTLock2); charsiu's
 *            buffers are carved out of heaps by port/mcdm_heap.h. IOCTL
 *            RKNPU_MCDM_ALLOC_INFO returns a heap's NPU address.
 *   jobs     One D3DKMTRender on the context of the chosen core's node, whose
 *            command buffer holds one rknpu_mcdm_job and whose allocation
 *            list names the device's heaps. DxgkDdiRender copies and checks
 *            the streams (the same rules as SUBMIT with RKNPU_SUBMIT_COPY),
 *            DxgkDdiSubmitCommand starts the job, the interrupt completes
 *            it with DXGK_INTERRUPT_DMA_COMPLETED.
 *   results  The job's rknpu_mcdm_status is written into the caller's heap
 *            at status_addr before dxgkrnl is told; the caller waits on a
 *            monitored fence its context signals after the job
 *            (D3DKMTSignalSynchronizationObjectFromGpu) and then reads it.
 *
 * The escape still carries everything else, and every M0 IOCTL still works
 * (CHARSIU_NPU_TRANSPORT=mcdm-escape), so the two paths compare on one
 * board. Plain C, fixed-size fields, checked on the host (port/test/
 * mcdmtest.c).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RKNPU_MCDM_H
#define RKNPU_MCDM_H

#include "rknpu_escape.h"

#define RKNPU_MCDM_VERSION      1u      /* rknpu_mcdm_info.version: M1 */

/*
 * Two escape codes rknpu.sys never had (function codes past the M3 block).
 * An M0 rknpumcdm.sys answers both with STATUS_INVALID_DEVICE_REQUEST, which
 * is how the transport knows to stay on the escape path.
 */
#define RKNPU_FN_MCDM_INFO      0x8F0
#define RKNPU_FN_MCDM_ALLOC     0x8F1
#define RKNPU_FN_MCDM_SYNC      0x8F2   /* RKNPU_MCDM_CAP_CACHED */
#define RKNPU_FN_MCDM_TRIO      0x8F3   /* RKNPU_MCDM_CAP_TRIO, and the two after it */
#define RKNPU_FN_MCDM_TRIO_WAIT 0x8F4
#define RKNPU_FN_MCDM_TRIO_INFO 0x8F5
#define RKNPU_FN_MCDM_ACCT_END  0x8F6   /* RKNPU_MCDM_CAP_ACCT */
#define IOCTL_RKNPU_MCDM_INFO   CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_INFO, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_RKNPU_MCDM_ALLOC  CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_ALLOC, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_RKNPU_MCDM_SYNC   CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_SYNC, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_RKNPU_MCDM_TRIO   CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_TRIO, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_RKNPU_MCDM_TRIO_WAIT \
    CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_TRIO_WAIT, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_RKNPU_MCDM_TRIO_INFO \
    CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_TRIO_INFO, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_RKNPU_MCDM_ACCT_END \
    CTL_CODE(RKNPU_DEVICE_TYPE, RKNPU_FN_MCDM_ACCT_END, METHOD_BUFFERED, FILE_READ_ACCESS)

/* rknpu_mcdm_info.caps */
#define RKNPU_MCDM_CAP_RENDER   0x00000001u /* jobs through D3DKMTRender (IOMMU mode only) */
#define RKNPU_MCDM_CAP_TDR      0x00000002u /* M2: the reset, preemption and fault counters are there */
#define RKNPU_MCDM_CAP_TEMP     0x00000004u /* M2: the temperature fields are there */
#define RKNPU_MCDM_CAP_PAGING   0x00000008u /* the paging node's fields are there (RKNPU_MCDM_INFO_V4_SIZE) */
#define RKNPU_MCDM_CAP_STAGES   0x00000010u /* M3: rknpu_mcdm_status has render_us and sched_us */
/* 0x20 was RKNPU_MCDM_CAP_WIDE (32-byte stream reads, no gain; never released) */
#define RKNPU_MCDM_CAP_CACHED   0x00000040u /* RKNPU_MCDM_ALLOC_CACHED, RKNPU_MCDM_JOB_SYNC, MCDM_SYNC */
#define RKNPU_MCDM_CAP_TRIO     0x00000080u /* MCDM_TRIO, MCDM_TRIO_WAIT, MCDM_TRIO_INFO */

#define RKNPU_MCDM_CAP_ACCT     0x00000200u /* rknpu_mcdm_acct, MCDM_ACCT_END */
#define RKNPU_MCDM_CAP_CHAIN    0x00000100u /* RKNPU_MCDM_JOB_CHAIN (RK3588) */

/* rknpu_mcdm_info.temp_state */
#define RKNPU_MCDM_TEMP_OFF         0   /* NpuTemp 0, or the device is not started */
#define RKNPU_MCDM_TEMP_OK          1   /* the TSADC runs and is read */
#define RKNPU_MCDM_TEMP_GATED       2   /* the CRU has the TSADC gated or in reset: never read */
#define RKNPU_MCDM_TEMP_NOT_AUTO    3   /* the TSADC is not sampling (AUTO_EN 0) */
#define RKNPU_MCDM_TEMP_NO_MAP      4   /* the page could not be mapped */

/* MCDM_INFO, out (no input). The counters are the driver's since start.
 * The driver answers a buffer of at least RKNPU_MCDM_INFO_V1_SIZE bytes (the
 * structure up to empty_renders) with as much as fits; an M2 driver fills
 * RKNPU_MCDM_INFO_V2_SIZE (RKNPU_MCDM_CAP_TDR). */
#define RKNPU_MCDM_INFO_V1_SIZE 176u
#define RKNPU_MCDM_INFO_V2_SIZE 384u
#define RKNPU_MCDM_INFO_V3_SIZE 424u    /* the temperature (RKNPU_MCDM_CAP_TEMP), engine status asks */
#define RKNPU_MCDM_INFO_V4_SIZE 504u    /* the paging node's work (RKNPU_MCDM_CAP_PAGING) */
typedef struct rknpu_mcdm_info {
    unsigned int version;               /* RKNPU_MCDM_VERSION */
    unsigned int caps;                  /* RKNPU_MCDM_CAP_* */
    unsigned int cores;                 /* engine nodes 0 .. cores - 1 run jobs */
    unsigned int paging_node;           /* the copy node that pages (runs no job) */
    unsigned int job_size;              /* sizeof(rknpu_mcdm_job) */
    unsigned int status_size;           /* sizeof(rknpu_mcdm_status) */
    unsigned int heap_max_kib;          /* the largest heap the driver accepts */
    unsigned int slot_bytes;            /* the most stream bytes one job may carry */
    /* per core node */
    unsigned int renders[RKNPU_NUM_CORES];     /* jobs DxgkDdiRender accepted */
    unsigned int refused[RKNPU_NUM_CORES];     /* jobs it refused (a stream broke the rules, ...) */
    unsigned int started[RKNPU_NUM_CORES];     /* jobs started on the core */
    unsigned int completed[RKNPU_NUM_CORES];   /* DMA_COMPLETED for a job */
    unsigned int faulted[RKNPU_NUM_CORES];     /* of those, DMA error or IOMMU fault */
    unsigned int preempted[RKNPU_NUM_CORES];   /* preemption requests answered */
    unsigned int resets[RKNPU_NUM_CORES];      /* engine resets (TDR) */
    unsigned int queue_max[RKNPU_NUM_CORES];   /* deepest the core's queue was */
    unsigned int heaps;                 /* heaps alive */
    unsigned int heap_kib;              /* their size */
    unsigned int maps;                  /* MAP_APERTURE_SEGMENT of a heap */
    unsigned int unmaps;
    unsigned int other_submits;         /* submissions with no job: every paging-node one (a heap's
                                         * map or unmap is one), and empty ones on a core node */
    /* the last core-node submission's private data as dxgkrnl handed it to
     * SubmitCommand: size, this submission's start and end offsets, and the
     * first word at the start (NM_DMA_PRIV's magic when a job is there) */
    unsigned int last_priv_size;
    unsigned int last_priv_start;
    unsigned int last_priv_end;
    unsigned int last_priv_magic;
    unsigned int empty_renders[RKNPU_NUM_CORES];   /* renders with no command, so no job */
    /* the driver's A/B switches as read at start (Device Parameters) */
    unsigned int engine_type[RKNPU_NUM_CORES];     /* CoreEngineType: each core node's DXGK_ENGINE_TYPE */
    unsigned int node_perf_data;        /* NodePerfData: 1 = QAI 24 to 27 answered */
    unsigned int npu_hz;                /* what NODEPERFDATA reports as the clock */
    /* dxgkrnl's performance queries, DXGKQAITYPE_NODEPERFDATA (24),
     * ADAPTERPERFDATA (25), ADAPTERPERFDATA_CAPS (26), GPUVERSION (27):
     * how often asked, and the last status (D3DKMTQueryStatistics NODE asks
     * 24 and fails with what the driver answered) */
    unsigned int perf_asks[4];
    unsigned int perf_status[4];
    /* M2 (RKNPU_MCDM_CAP_TDR): timeouts, preemption and faults, per core node */
    unsigned int preempt_asks[RKNPU_NUM_CORES];    /* DxgkDdiPreemptCommand on the node */
    unsigned int dropped[RKNPU_NUM_CORES];         /* queued entries handed back (preemption, reset) */
    unsigned int engine_resets[RKNPU_NUM_CORES];   /* DxgkDdiResetEngine on the node */
    unsigned int aborted[RKNPU_NUM_CORES];         /* jobs stopped mid-run by a reset */
    unsigned int fault_notes[RKNPU_NUM_CORES];     /* DXGK_INTERRUPT_DMA_FAULTED sent (FaultReport 1) */
    unsigned int reset_fails[RKNPU_NUM_CORES];     /* core resets whose _DSM failed */
    unsigned int last_aborted[RKNPU_NUM_CORES];    /* the last LastAbortedFenceId returned */
    unsigned int last_completed[RKNPU_NUM_CORES];  /* fences: the last completed ... */
    unsigned int last_submitted[RKNPU_NUM_CORES];  /* ... and the last submitted */
    unsigned int last_reset_status[RKNPU_NUM_CORES];   /* NTSTATUS of the last core reset */
    unsigned int last_reset_us[RKNPU_NUM_CORES];       /* and how long it took */
    unsigned int adapter_resets;        /* DxgkDdiResetFromTimeout */
    unsigned int adapter_restarts;      /* DxgkDdiRestartFromTimeout */
    unsigned int fault_report;          /* FaultReport switch */
    unsigned int reset_strict;          /* ResetEngineStrict switch */
    unsigned int cancels;               /* CancelCommand that freed a job's slot */
    unsigned int paging_preempts;       /* preemption requests on the paging node */
    /* RKNPU_MCDM_CAP_TEMP: the NPU's TSADC channel (6), read when asked */
    int temp_mc;                        /* millidegrees C at the last reading; 0 with none */
    unsigned int temp_code;             /* the raw data word */
    unsigned int temp_state;            /* RKNPU_MCDM_TEMP_* */
    unsigned int temp_reads;            /* readings so far (Task Manager's included) */
    /* QueryEngineStatus per core node: asked, answered "not responsive" */
    unsigned int status_asks[RKNPU_NUM_CORES];
    unsigned int unresponsive[RKNPU_NUM_CORES];
    /* RKNPU_MCDM_CAP_PAGING: the paging node (PagingOnNode). Its operations
     * (a heap's view, cache maintenance, IOMMU entries, TLB zaps) run on the
     * node while its packet runs, or synchronously: while the paging buffer
     * is built (PagingOnNode 0, no DMA buffer), on a reset, a full ring or a
     * heap's destruction. The work times are the operations' own. */
    unsigned int paging_on_node;        /* 1: packets wait for their work (the worker runs) */
    unsigned int paging_packets;        /* packets the worker completed */
    unsigned int paging_ops_node;       /* operations run on the node ... */
    unsigned int paging_ops_sync;       /* ... and synchronously */
    unsigned long long paging_work_us_node;
    unsigned long long paging_work_us_sync;
    unsigned long long paging_busy_us;  /* the node busy, from a packet's take to its completion */
    unsigned int paging_last_completed; /* fences on the paging node */
    unsigned int paging_last_submitted;
    unsigned int paging_last_aborted;
    unsigned int paging_engine_resets;
    unsigned int paging_dropped;        /* packets handed back (preemption, reset) */
    unsigned int paging_ring_full;      /* the ring was emptied in BuildPagingBuffer */
    unsigned int paging_unexact;        /* packets with no record in their private data */
    unsigned int paging_max_us;         /* the longest packet */
    unsigned int paging_map_fails;      /* maps that could not be done when they ran */
    unsigned int paging_queue_max;
} rknpu_mcdm_info;

/* MCDM_ALLOC, in: a heap's D3DKMT handle, as D3DKMTCreateAllocation2 gave it. */
typedef struct rknpu_mcdm_alloc_in {
    unsigned int allocation;            /* D3DKMT_HANDLE */
    unsigned int reserved;
} rknpu_mcdm_alloc_in;

/* MCDM_ALLOC, out */
typedef struct rknpu_mcdm_alloc_out {
    unsigned int npu_address;           /* the heap's byte 0 for the NPU; fixed for its life */
    unsigned int flags;                 /* RKNPU_MCDM_ALLOC_* it was made with */
    unsigned long long size;            /* bytes, a whole number of pages */
} rknpu_mcdm_alloc_out;

/* The private data of D3DKMTCreateAllocation2 for one heap. */
#define RKNPU_MCDM_ALLOC_MAGIC  0x4E4D4B52u     /* "RKMN", as M0's */
#define RKNPU_MCDM_ALLOC_HEAP   0x00000001u     /* an NPU heap: an IOVA, mapped with the aperture */
/* With HEAP, on a driver with RKNPU_MCDM_CAP_CACHED: the heap is mapped
 * cached for the caller and the driver. The NPU does not snoop, so the caller
 * names what to clean and invalidate (rknpu_mcdm_sync_list, MCDM_SYNC). */
#define RKNPU_MCDM_ALLOC_CACHED 0x00000002u

typedef struct rknpu_mcdm_alloc {
    unsigned int magic;                 /* RKNPU_MCDM_ALLOC_MAGIC */
    unsigned int flags;                 /* RKNPU_MCDM_ALLOC_HEAP (and _CACHED), or 0 (M0's plain allocation) */
    unsigned long long size;            /* bytes; rounded up to pages */
} rknpu_mcdm_alloc;

#define RKNPU_MCDM_HEAP_MAX     (256ull << 20)  /* one heap; RKNPU_BO_MAX_SIZE fits four times */

/*
 * One job, the whole D3DKMTRender command buffer. The tasks are SUBMIT's
 * (rknpu_submit_in), always run as copies (RKNPU_SUBMIT_COPY): the driver
 * copies each stream out of the caller's heap into memory of its own,
 * checks the copy and runs it.
 */
#define RKNPU_MCDM_JOB_MAGIC    0x424A4E52u     /* "RNJB" */
#define RKNPU_MCDM_STATUS_ALIGN 64u

/* rknpu_mcdm_job.flags (0x1 is not used). SYNC: an rknpu_mcdm_sync_list follows the tasks (RKNPU_MCDM_CAP_CACHED). */
#define RKNPU_MCDM_JOB_SYNC     0x00000002u
/*
 * With RKNPU_MCDM_CAP_CHAIN, bits 15:8: the driver may link the job's tasks in
 * its own copy, in chains of at most this many, each with one start and one
 * interrupt (drivers/rknpu/npuchain.h). 0 or 1: one at a time. The streams
 * are the same as without: one that links itself is refused.
 */
#define RKNPU_MCDM_JOB_CHAIN(n) ((unsigned int)(n) << 8)
#define RKNPU_MCDM_JOB_CHAIN_MASK 0x0000FF00u

typedef struct rknpu_mcdm_job {
    unsigned int magic;                 /* RKNPU_MCDM_JOB_MAGIC */
    unsigned int version;               /* RKNPU_MCDM_VERSION */
    unsigned int core;                  /* the node the context was made on */
    unsigned int task_count;            /* 1 .. RKNPU_MAX_TASKS */
    unsigned long long seq;             /* the caller's, echoed in the status (nonzero) */
    unsigned int status_addr;           /* NPU address of an rknpu_mcdm_status in one of the
                                         * caller's heaps, RKNPU_MCDM_STATUS_ALIGN aligned */
    unsigned int flags;                 /* RKNPU_MCDM_JOB_SYNC, RKNPU_MCDM_JOB_CHAIN(n), or 0 */
    rknpu_task tasks[RKNPU_MAX_TASKS];
} rknpu_mcdm_job;

RKNPU_INLINE unsigned int rknpu_mcdm_job_chain(const rknpu_mcdm_job *j)
{
    return (j->flags & RKNPU_MCDM_JOB_CHAIN_MASK) >> 8;
}

/* The bytes of a job of n tasks: the command buffer carries only those. */
RKNPU_INLINE unsigned int rknpu_mcdm_job_bytes(unsigned int n)
{
    return (unsigned int)(sizeof(rknpu_mcdm_job) - sizeof(rknpu_task) * (RKNPU_MAX_TASKS - n));
}

/*
 * Cached heaps (RKNPU_MCDM_ALLOC_CACHED): cache maintenance on a range of
 * the caller's heaps, by its NPU address.
 *
 *   CLEAN        what the CPU wrote goes to memory, before the NPU reads it
 *   CLEAN_INVAL  and the lines leave the caches, so the CPU's next read is
 *                what the NPU wrote
 *   CHECK        MCDM_SYNC only, at most RKNPU_MCDM_CHECK_MAX bytes: the sum
 *                of the range's 32-bit words as the driver reads them. How
 *                the caller finds out that Windows gave the two mappings
 *                caches that agree, before it relies on them
 *
 * With a job, the CLEANs come first (cleans of them) and are done before it
 * is queued; the CLEAN_INVALs (invals) are done when it has ended, before
 * its status is written, so a caller that sees the status may read. Those
 * run in the interrupt, hence RKNPU_MCDM_SYNC_ISR_MAX bytes a job; anything
 * larger is the caller's to do with MCDM_SYNC after the job.
 */
#define RKNPU_MCDM_SYNC_CLEAN       0u
#define RKNPU_MCDM_SYNC_CLEAN_INVAL 1u
#define RKNPU_MCDM_SYNC_CHECK       2u
#define RKNPU_MCDM_CHECK_MAX        4096u
#define RKNPU_MCDM_CLEANS_MAX       32u     /* RKNPU_M7_MAX_CLEAN */
#define RKNPU_MCDM_INVALS_MAX       16u
#define RKNPU_MCDM_SYNC_ISR_MAX     (512u << 10)

typedef struct rknpu_mcdm_range {
    unsigned int npu_address;
    unsigned int size;                  /* bytes, not 0 */
} rknpu_mcdm_range;

/* After the tasks of a job with RKNPU_MCDM_JOB_SYNC, at rknpu_mcdm_job_bytes(task_count). */
typedef struct rknpu_mcdm_sync_list {
    unsigned int cleans;                /* 0 .. RKNPU_MCDM_CLEANS_MAX */
    unsigned int invals;                /* 0 .. RKNPU_MCDM_INVALS_MAX, after them */
    rknpu_mcdm_range r[RKNPU_MCDM_CLEANS_MAX + RKNPU_MCDM_INVALS_MAX];
} rknpu_mcdm_sync_list;

RKNPU_INLINE unsigned int rknpu_mcdm_sync_bytes(unsigned int n)
{
    return 8u + (unsigned int)sizeof(rknpu_mcdm_range) * n;
}

/* The list as the driver takes it, `len` bytes of it there: 1 if it may be
 * walked. Whose memory the ranges are is checked apart. */
RKNPU_INLINE int rknpu_mcdm_sync_ok(const rknpu_mcdm_sync_list *s, unsigned int len)
{
    unsigned int i, isr = 0;

    if (len < rknpu_mcdm_sync_bytes(0) || s->cleans > RKNPU_MCDM_CLEANS_MAX ||
        s->invals > RKNPU_MCDM_INVALS_MAX || len < rknpu_mcdm_sync_bytes(s->cleans + s->invals))
        return 0;
    for (i = 0; i < s->cleans + s->invals; i++) {
        if (s->r[i].size == 0 || s->r[i].npu_address == 0)
            return 0;
        if (i >= s->cleans) {
            if (s->r[i].size > RKNPU_MCDM_SYNC_ISR_MAX - isr)
                return 0;
            isr += s->r[i].size;
        }
    }
    return 1;
}

/* Is [addr, addr + size) inside a buffer at base of len bytes? */
RKNPU_INLINE int rknpu_mcdm_range_in(unsigned int addr, unsigned int size, unsigned int base,
                                     unsigned long long len)
{
    return addr >= base && (unsigned long long)(addr - base) + size <= len;
}

/* MCDM_SYNC, in */
typedef struct rknpu_mcdm_sync_in {
    unsigned int npu_address;
    unsigned int size;                  /* bytes, inside one of the caller's heaps */
    unsigned int op;                    /* RKNPU_MCDM_SYNC_* */
    unsigned int reserved;              /* 0 */
} rknpu_mcdm_sync_in;

/* MCDM_SYNC, out */
typedef struct rknpu_mcdm_sync_out {
    unsigned int sum;                   /* CHECK */
    unsigned int reserved;
} rknpu_mcdm_sync_out;

/*
 * What the driver checks before it looks at a stream: 0, or why not. len is
 * the command length the runtime passed, node the context's node, cores the
 * engine nodes that run jobs.
 */
#define RKNPU_MCDM_JOB_OK           0
#define RKNPU_MCDM_JOB_SHORT        1   /* shorter than the header or than its tasks */
#define RKNPU_MCDM_JOB_MAGIC_BAD    2   /* magic or version */
#define RKNPU_MCDM_JOB_NODE         3   /* core is not the context's node, or no job node */
#define RKNPU_MCDM_JOB_TASKS        4   /* task_count 0 or above RKNPU_MAX_TASKS */
#define RKNPU_MCDM_JOB_TASK         5   /* a stream not 16-byte aligned, or its count 0 or too big */
#define RKNPU_MCDM_JOB_STATUS       6   /* status_addr 0 or misaligned */
#define RKNPU_MCDM_JOB_FLAGS        7   /* unknown flags, or seq 0 */
#define RKNPU_MCDM_JOB_STREAMS      8   /* the streams together exceed slot_bytes */

/* A task's stream as the PC fetches it: pairs of 8-byte entries. */
RKNPU_INLINE unsigned int rknpu_mcdm_fetched_bytes(const rknpu_task *t)
{
    return ((t->regcmd_count + 1u) / 2u) * 2u * 8u;
}

RKNPU_INLINE int rknpu_mcdm_job_check(const rknpu_mcdm_job *j, unsigned int len, unsigned int node,
                                      unsigned int cores, unsigned int slot_bytes)
{
    unsigned int i, total = 0;

    if (len < rknpu_mcdm_job_bytes(1))
        return RKNPU_MCDM_JOB_SHORT;
    if (j->magic != RKNPU_MCDM_JOB_MAGIC || j->version != RKNPU_MCDM_VERSION)
        return RKNPU_MCDM_JOB_MAGIC_BAD;
    if (node >= cores || j->core != node)
        return RKNPU_MCDM_JOB_NODE;
    if (j->task_count == 0 || j->task_count > RKNPU_MAX_TASKS)
        return RKNPU_MCDM_JOB_TASKS;
    if (len < rknpu_mcdm_job_bytes(j->task_count))
        return RKNPU_MCDM_JOB_SHORT;
    if ((j->flags & ~(RKNPU_MCDM_JOB_SYNC | RKNPU_MCDM_JOB_CHAIN_MASK)) || j->seq == 0 ||
        rknpu_mcdm_job_chain(j) > RKNPU_MAX_TASKS)
        return RKNPU_MCDM_JOB_FLAGS;
    if (j->status_addr == 0 || (j->status_addr & (RKNPU_MCDM_STATUS_ALIGN - 1u)))
        return RKNPU_MCDM_JOB_STATUS;
    for (i = 0; i < j->task_count; i++) {
        const rknpu_task *t = &j->tasks[i];

        if ((t->regcmd & 0xFu) || t->regcmd_count == 0 || t->regcmd_count > RKNPU_MAX_REGCMD)
            return RKNPU_MCDM_JOB_TASK;
        total += rknpu_mcdm_fetched_bytes(t);
        if (total > slot_bytes)
            return RKNPU_MCDM_JOB_STREAMS;
    }
    return RKNPU_MCDM_JOB_OK;
}

/*
 * A finished job, as the driver writes it into the caller's heap: every
 * field first, then `seq` last, so a reader that sees its own seq sees the
 * rest. 64 bytes, one write-combined burst.
 */
typedef struct rknpu_mcdm_status {
    unsigned long long seq;             /* the job's seq: written last */
    unsigned int result;                /* RKNPU_JOB_* */
    unsigned int core;
    unsigned int raw_status;            /* PC INTERRUPT_RAW_STATUS at the last interrupt */
    unsigned int task_status;
    unsigned int tasks_done;
    unsigned int task_count;
    unsigned int isr_count;
    unsigned int hw_us;                 /* first OPERATION_ENABLE to the last interrupt */
    unsigned int fault_addr;            /* RKNPU_JOB_MMU_FAULT */
    unsigned int fault_status;
    unsigned int fence;                 /* dxgkrnl's submission fence */
    unsigned int queue_us;              /* DxgkDdiSubmitCommand to the first OPERATION_ENABLE */
    /* M3 (RKNPU_MCDM_CAP_STAGES; 0 from older drivers) */
    unsigned int render_us;             /* DxgkDdiRender's own time: the job check and stream copy */
    unsigned int sched_us;              /* DxgkDdiRender's return to DxgkDdiSubmitCommand: dxgkrnl's
                                         * scheduler */
} rknpu_mcdm_status;

/*
 * MCDM_TRIO: up to three jobs, one a core, started by one escape and not by
 * dxgkrnl. For small jobs, where the way through D3DKMTRender costs as much
 * as the NPU's work.
 *
 * Each job is the command buffer of a Render (rknpu_mcdm_job, its tasks, its
 * rknpu_mcdm_sync_list), with the same checks and the same cache maintenance.
 * It belongs to the D3DKMT device that `device` names (MCDM_TRIO_INFO), a
 * device of the calling process: its streams may only name that device's
 * heaps. The jobs are taken one after another and each has its own answer in
 * rknpu_mcdm_trio_out.status: 0, it runs and its rknpu_mcdm_status will come;
 * anything else, it was not started. STATUS_DEVICE_BUSY is a core that is not
 * idle, or heaps that Windows is moving: that job goes by D3DKMTRender, which
 * waits its turn.
 *
 * The end of a job is its status record in memory, as on the Render path. A
 * caller that does not want to spin longer sleeps in MCDM_TRIO_WAIT. A job
 * that runs for RKNPU_MCDM_TRIO_MAX_MS is stopped by the driver: its record
 * then says RKNPU_JOB_TIMEOUT.
 *
 * dxgkrnl does not know of these jobs. The driver keeps them out of memory
 * that Windows takes back (drivers/rknpumcdm/trio.c).
 */
#define RKNPU_MCDM_TRIO_VERSION 1u
#define RKNPU_MCDM_TRIO_JOBS    3u
#define RKNPU_MCDM_TRIO_MAX_MS  1000u

typedef struct rknpu_mcdm_trio_ent {
    unsigned int device;                /* rknpu_mcdm_trio_info.device of the job's device */
    unsigned int off;                   /* the job, from the start of rknpu_mcdm_trio_in; a multiple of 8 */
    unsigned int len;                   /* its bytes, as rknpu_mcdm_job_check wants them */
    unsigned int reserved;              /* 0 */
} rknpu_mcdm_trio_ent;

/* MCDM_TRIO, in: this, then the jobs. */
typedef struct rknpu_mcdm_trio_in {
    unsigned int version;               /* RKNPU_MCDM_TRIO_VERSION */
    unsigned int count;                 /* 1 .. RKNPU_MCDM_TRIO_JOBS */
    unsigned int reserved[2];           /* 0 */
    rknpu_mcdm_trio_ent job[RKNPU_MCDM_TRIO_JOBS];
} rknpu_mcdm_trio_in;

/* rknpu_mcdm_trio_out.phase_ns */
#define RKNPU_TP_GUARD          0   /* to the first job: the frame, the locks, the registers that say the NPU is on */
#define RKNPU_TP_COPY           1   /* the streams out of the caller's heaps */
#define RKNPU_TP_CHECK          2   /* and checked */
#define RKNPU_TP_WRITE          3   /* and written where the NPU reads them */
#define RKNPU_TP_CLEAN          4   /* the inputs out of the caches */
#define RKNPU_TP_START          5   /* the interrupt lock and the registers */
#define RKNPU_TP_REST           6   /* the jobs' other checks, letting the locks go */
#define RKNPU_MCDM_TRIO_PHASES  8
#define RKNPU_MCDM_TRIO_OUT_V1  24u

/* MCDM_TRIO, out */
typedef struct rknpu_mcdm_trio_out {
    unsigned int started;               /* how many run */
    int status[RKNPU_MCDM_TRIO_JOBS];   /* each job's NTSTATUS */
    unsigned int drv_us;                /* the driver's own time */
    unsigned int reserved;
    /* where it went, ns, all jobs together: up to here a caller may leave out */
    unsigned int phase_ns[RKNPU_MCDM_TRIO_PHASES];
} rknpu_mcdm_trio_out;

/* MCDM_TRIO_WAIT, in: sleep until the calling device's job has ended. */
typedef struct rknpu_mcdm_trio_wait_in {
    unsigned long long seq;             /* the job's */
    unsigned int core;
    unsigned int timeout_ms;            /* at most RKNPU_WAIT_MAX_MS */
} rknpu_mcdm_trio_wait_in;

typedef struct rknpu_mcdm_trio_wait_out {
    unsigned int ended;                 /* 1: it is not on the core (any more): its record is there */
    unsigned int reserved;
} rknpu_mcdm_trio_wait_out;

/* MCDM_TRIO_INFO, out: the calling device's name for MCDM_TRIO, and the
 * driver's counters since it started. */
#define RKNPU_MCDM_TRIO_INFO_V1_SIZE 84u    /* up to held_busy */
typedef struct rknpu_mcdm_trio_info {
    unsigned int version;               /* RKNPU_MCDM_TRIO_VERSION */
    unsigned int device;                /* not 0 */
    unsigned int started[RKNPU_NUM_CORES];
    unsigned int completed[RKNPU_NUM_CORES];
    unsigned int failed[RKNPU_NUM_CORES];       /* a fault, a DMA error, or stopped */
    unsigned int stopped[RKNPU_NUM_CORES];      /* of those: by the driver */
    unsigned int busy[RKNPU_NUM_CORES];         /* not started: the core had work, or a reset to come */
    unsigned int refused;               /* not started: a check failed */
    unsigned int holds;                 /* times Windows took a heap back and no job could start */
    unsigned int held_jobs;             /* times a running job was waited for then */
    unsigned int held_busy;             /* jobs not started because of that */
    /* RKNPU_MCDM_CAP_ACCT, per core: what the trio jobs ran and what packets said */
    unsigned int acct_packets[RKNPU_NUM_CORES];     /* that lasted */
    unsigned int acct_empty[RKNPU_NUM_CORES];       /* with too little to say: ended at once */
    unsigned int acct_cut[RKNPU_NUM_CORES];         /* of acct_packets: ended early, for one of the reasons above */
    unsigned int acct_max_us[RKNPU_NUM_CORES];      /* the longest */
    unsigned int acct_late_us[RKNPU_NUM_CORES];     /* the latest end after its time */
    unsigned int reserved;
    unsigned long long ran_us[RKNPU_NUM_CORES];     /* the jobs: first OPERATION_ENABLE to last interrupt */
    unsigned long long told_us[RKNPU_NUM_CORES];    /* the packets */
    unsigned long long dropped_us[RKNPU_NUM_CORES]; /* ran, and too old to say */
    /* RKNPU_MCDM_JOB_CHAIN, rendered jobs too */
    unsigned int chains;                /* started */
    unsigned int chain_links;           /* tasks linked to the next */
    unsigned int chain_not;             /* jobs run task by task: a stream has another tail */
    unsigned int chain_early;           /* interrupts that were not a chain's end */
    unsigned int chain_status;          /* PC_TASK_STATUS at the last of them */
    unsigned int chain_stops;           /* jobs stopped inside a chain (timeout, reset, sleep excepted) */
    unsigned int chain_stop_task;       /* PC_TASK_STATUS at the last of those */
    unsigned int chain_stop_raw;        /* PC_INTERRUPT_RAW_STATUS there */
} rknpu_mcdm_trio_info;

/*
 * The accounting packet: dxgkrnl, and so Task Manager, does not see MCDM_TRIO
 * jobs. Now and then the caller renders this command on a core's node. It runs
 * nothing: the driver completes it once it has lasted as long as the core's
 * trio jobs ran and no packet has said so yet, less RKNPU_MCDM_ACCT_SPARE_US,
 * and at most RKNPU_MCDM_ACCT_MAX_US. It ends at once when there is less than
 * RKNPU_MCDM_ACCT_MIN_US to say, when a job is rendered on the node, and for a
 * preemption, a reset, a sleep, MCDM_ACCT_END or the end of its process; what
 * is left is for the next one. Trio jobs start and end beside it.
 */
#define RKNPU_MCDM_ACCT_MAGIC       0x43414E52u     /* "RNAC" */
#define RKNPU_MCDM_ACCT_PERIOD_US   100000u         /* what the transport leaves between two */
#define RKNPU_MCDM_ACCT_MIN_US      4000u
#define RKNPU_MCDM_ACCT_SPARE_US    2000u           /* the timer may be that late and nothing is overstated */
#define RKNPU_MCDM_ACCT_MAX_US      150000u         /* far under TdrDelay (2 s) */
#define RKNPU_MCDM_ACCT_KEEP_US     1000000u        /* more than this is not kept for the next ones */
#define RKNPU_MCDM_ACCT_SOON_US     20000u          /* the transport, after a rendered job has ended one */
typedef struct rknpu_mcdm_acct {
    unsigned int magic;                 /* RKNPU_MCDM_ACCT_MAGIC */
    unsigned int version;               /* RKNPU_MCDM_TRIO_VERSION */
    unsigned int core;                  /* the context's node */
    unsigned int reserved;              /* 0 */
} rknpu_mcdm_acct;

/* A MCDM_TRIO input of len bytes: 1 if its jobs may be looked at. */
RKNPU_INLINE int rknpu_mcdm_trio_ok(const rknpu_mcdm_trio_in *t, unsigned int len)
{
    unsigned int i;

    if (len < sizeof(*t) || t->version != RKNPU_MCDM_TRIO_VERSION || t->count == 0 ||
        t->count > RKNPU_MCDM_TRIO_JOBS || t->reserved[0] || t->reserved[1])
        return 0;
    for (i = 0; i < t->count; i++) {
        const rknpu_mcdm_trio_ent *e = &t->job[i];

        if (e->device == 0 || e->reserved || (e->off & 7u) || e->off < sizeof(*t) || e->off > len ||
            e->len > len - e->off)
            return 0;
    }
    return 1;
}

/* The status as SUBMIT and WAIT would have said it (for device_rknpu.c). */
RKNPU_INLINE void rknpu_mcdm_status_to_wait(const rknpu_mcdm_status *s, rknpu_wait_out *o)
{
    unsigned int i;
    unsigned char *p = (unsigned char *)o;

    for (i = 0; i < sizeof(*o); i++)
        p[i] = 0;
    o->seqno = s->seq;
    o->result = s->result;
    o->core = s->core;
    o->raw_status = s->raw_status;
    o->task_status = s->task_status;
    o->tasks_done = s->tasks_done;
    o->task_count = s->task_count;
    o->isr_count = s->isr_count;
    o->hw_us = s->hw_us;
    o->fault_addr = s->fault_addr;
    o->fault_status = s->fault_status;
}

typedef char rknpu_mcdm_info_size_check[sizeof(rknpu_mcdm_info) == RKNPU_MCDM_INFO_V4_SIZE ? 1 : -1];
typedef char rknpu_mcdm_alloc_in_size_check[sizeof(rknpu_mcdm_alloc_in) == 8 ? 1 : -1];
typedef char rknpu_mcdm_alloc_out_size_check[sizeof(rknpu_mcdm_alloc_out) == 16 ? 1 : -1];
typedef char rknpu_mcdm_alloc_size_check[sizeof(rknpu_mcdm_alloc) == 16 ? 1 : -1];
typedef char rknpu_mcdm_sync_list_size_check[sizeof(rknpu_mcdm_sync_list) == 8 + 8 * 48 ? 1 : -1];
typedef char rknpu_mcdm_sync_in_size_check[sizeof(rknpu_mcdm_sync_in) == 16 ? 1 : -1];
typedef char rknpu_mcdm_job_size_check[sizeof(rknpu_mcdm_job) == 32 + 8 * RKNPU_MAX_TASKS ? 1 : -1];
typedef char rknpu_mcdm_trio_in_size_check[sizeof(rknpu_mcdm_trio_in) == 64 ? 1 : -1];
typedef char rknpu_mcdm_trio_out_size_check[sizeof(rknpu_mcdm_trio_out) == RKNPU_MCDM_TRIO_OUT_V1 + 32 ? 1 : -1];
typedef char rknpu_mcdm_trio_wait_size_check[sizeof(rknpu_mcdm_trio_wait_in) == 16 ? 1 : -1];
typedef char rknpu_mcdm_trio_info_size_check[sizeof(rknpu_mcdm_trio_info) == 84 + 64 + 72 + 4 + 32 ? 1 : -1];
typedef char rknpu_mcdm_status_size_check[sizeof(rknpu_mcdm_status) == 64 ? 1 : -1];

#endif /* RKNPU_MCDM_H */
