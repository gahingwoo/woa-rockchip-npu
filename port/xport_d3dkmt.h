/*
 * xport_d3dkmt.h - the second transport behind rknpu_xport.h: rknpumcdm.sys
 * through D3DKMT (include/rknpu_escape.h, include/rknpu_mcdm.h)
 *
 * xport_win.c's rkx_open picks one, by CHARSIU_NPU_TRANSPORT:
 *
 *   kmdf         \\.\RKNPU (rknpu.sys) only, as before
 *   mcdm         the first D3DKMT adapter that answers RKNPU_ESCAPE_PING;
 *                jobs through D3DKMTRender when the driver has M1, by
 *                escape otherwise
 *   mcdm-escape  the same adapter, everything by escape (M0), for A/B
 *   auto         (default) \\.\RKNPU if it is there, otherwise as mcdm
 *
 * The two drivers never run at once (one device, one driver), so auto finds
 * whichever is installed. device_rknpu.c sees the same rkx_ioctl calls and
 * the same negative errnos either way.
 *
 * The parts with no Windows in them (the transport name, the escape packing
 * and the NTSTATUS to errno table) are inline here so test/escapetest.c
 * checks them on the host.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef XPORT_D3DKMT_H
#define XPORT_D3DKMT_H

#include <errno.h>
#include <string.h>

#include "rknpu_escape.h"

#define RKX_TRANSPORT_AUTO  0
#define RKX_TRANSPORT_KMDF  1
#define RKX_TRANSPORT_MCDM  2
#define RKX_TRANSPORT_MCDM_ESCAPE 3

/* CHARSIU_NPU_TRANSPORT; -1 for a value that is none of the four. */
static inline int rkx_transport_of(const char *v)
{
    if (!v || !*v || !strcmp(v, "auto"))
        return RKX_TRANSPORT_AUTO;
    if (!strcmp(v, "kmdf"))
        return RKX_TRANSPORT_KMDF;
    if (!strcmp(v, "mcdm"))
        return RKX_TRANSPORT_MCDM;
    if (!strcmp(v, "mcdm-escape"))
        return RKX_TRANSPORT_MCDM_ESCAPE;
    return -1;
}

/*
 * The driver's NTSTATUS as the errno xport_win.c gives for the Win32 error
 * DeviceIoControl would have reported (rknpu_xport.h lists them).
 */
static inline int rkx_errno_of_ntstatus(unsigned int st)
{
    switch (st) {
    case 0x00000000u: return 0;
    case 0x80000011u: return -EBUSY;    /* STATUS_DEVICE_BUSY */
    case 0xC0000005u: return -EACCES;   /* STATUS_ACCESS_VIOLATION */
    case 0xC0000206u: return -E2BIG;    /* STATUS_INVALID_BUFFER_SIZE */
    case 0xC000009Au:                   /* STATUS_INSUFFICIENT_RESOURCES */
    case 0xC0000017u: return -ENOMEM;   /* STATUS_NO_MEMORY */
    case 0xC0000044u: return -ENOSPC;   /* STATUS_QUOTA_EXCEEDED */
    case 0xC000000Du: return -EINVAL;   /* STATUS_INVALID_PARAMETER */
    case 0xC0000034u:                   /* STATUS_OBJECT_NAME_NOT_FOUND */
    case 0xC000003Au: return -ENOENT;   /* STATUS_OBJECT_PATH_NOT_FOUND */
    case 0xC0000022u: return -EPERM;    /* STATUS_ACCESS_DENIED */
    default:          return (st & 0x80000000u) ? -EIO : 0;
    }
}

/*
 * One escape's private data for an IOCTL: the header, in[], and out[]
 * (out[] carries the data to write for METHOD_IN_DIRECT, as DeviceIoControl's
 * output buffer does). `buf` holds rknpu_escape_size(inlen, outlen) bytes.
 */
static inline void rkx_escape_pack(void *buf, unsigned int code, const void *in, unsigned int inlen,
                                   const void *out, unsigned int outlen)
{
    rknpu_escape_hdr *h = (rknpu_escape_hdr *)buf;
    unsigned char *b = (unsigned char *)buf;
    unsigned int size = rknpu_escape_size(inlen, outlen);

    memset(buf, 0, size);
    h->magic = RKNPU_ESCAPE_MAGIC;
    h->version = RKNPU_ESCAPE_VERSION;
    h->ioctl = code;
    h->in_len = inlen;
    h->out_len = outlen;
    if (inlen && in)
        memcpy(b + sizeof(*h), in, inlen);
    if (outlen && out && RKNPU_IOCTL_METHOD(code) == 1u /* METHOD_IN_DIRECT */)
        memcpy(b + rknpu_escape_out_off(inlen), out, outlen);
}

/*
 * After the escape: the IOCTL's errno, *got, and out[] copied back (not for
 * METHOD_IN_DIRECT, whose out[] the driver only read). On failure no data
 * comes back, as with DeviceIoControl.
 */
static inline int rkx_escape_unpack(const void *buf, void *out, unsigned int outlen, unsigned int *got)
{
    const rknpu_escape_hdr *h = (const rknpu_escape_hdr *)buf;
    const unsigned char *b = (const unsigned char *)buf;
    int r = rkx_errno_of_ntstatus((unsigned int)h->status);
    unsigned int n = h->got < outlen ? h->got : outlen;

    *got = 0;
    if (r)
        return r;
    *got = h->got;
    if (n && out && RKNPU_IOCTL_METHOD(h->ioctl) != 1u)
        memcpy(out, b + rknpu_escape_out_off(h->in_len), n);
    return 0;
}

/* ---- M1, the Render path (include/rknpu_mcdm.h): the parts with no Windows */

#include "rknpu_mcdm.h"

/*
 * SUBMIT's input as the job of one D3DKMTRender: the command buffer's
 * bytes, which the driver checks with rknpu_mcdm_job_check. The caller has
 * checked task_count. Returns the command length.
 */
static inline unsigned int rkx_mcdm_pack(rknpu_mcdm_job *job, const rknpu_submit_in *s, unsigned long long seq,
                                         unsigned int status_addr)
{
    unsigned int len = rknpu_mcdm_job_bytes(s->task_count);

    memset(job, 0, len);
    job->magic = RKNPU_MCDM_JOB_MAGIC;
    job->version = RKNPU_MCDM_VERSION;
    job->core = s->core;
    job->task_count = s->task_count;
    job->seq = seq;
    job->status_addr = status_addr;
    memcpy(job->tasks, s->tasks, s->task_count * sizeof(rknpu_task));
    return len;
}

/*
 * What a WAIT found, once it stopped waiting: the job's status record (its
 * seq written last, so seeing it means the rest is there), or the fence
 * passed with no record (the job ran; the driver could not write its
 * status), or neither within the time.
 */
#define RKX_WAIT_DONE       0
#define RKX_WAIT_NORECORD   1
#define RKX_WAIT_TIMEOUT    2

static inline int rkx_mcdm_wait_outcome(unsigned long long record_seq, unsigned long long want_seq,
                                        unsigned long long fence_now, unsigned long long fence_want,
                                        int timed_out)
{
    if (want_seq != 0 && record_seq == want_seq)
        return RKX_WAIT_DONE;
    if (fence_want != 0 && fence_now >= fence_want && !timed_out)
        return RKX_WAIT_NORECORD;
    return RKX_WAIT_TIMEOUT;
}

/* ---- M3: the Render path's switches, the queue sweep, the stage times */

#include <stdlib.h>

/*
 * The environment, read once a process:
 *
 *   CHARSIU_MCDM_FAST     1: the three below at their M3 values (queue 4,
 *                         lazy signal, auto spin); each still overrides
 *   CHARSIU_MCDM_QUEUE    1..RKX_MCDM_QUEUE_MAX SUBMITs outstanding a device
 *                         (rkx_queue_depth); default 1, the M2 behaviour
 *   CHARSIU_MCDM_SIGNAL   always (default): the fence signal follows every
 *                         Render; lazy: only when a WAIT has to sleep (one
 *                         D3DKMT call less a job whose status is seen on the
 *                         spin; the signal still follows the job, since a
 *                         context runs in order)
 *   CHARSIU_MCDM_SPIN_US  how long WAIT spins on the status before it
 *                         sleeps: a number (default 200) or auto (about the
 *                         device's recent job time, RKX_MCDM_SPIN_MIN to
 *                         RKX_MCDM_SPIN_MAX)
 *   CHARSIU_MCDM_ALIST    all (default): a Render lists every heap of the
 *                         device; status: only the heap of the status ring,
 *                         which is all the driver reads from the list (the
 *                         heaps stay resident by D3DKMTMakeResident and keep
 *                         their NPU addresses); less for dxgkrnl per job
 *   CHARSIU_MCDM_ESCAPE_TASKS  0 (default): every job through D3DKMTRender.
 *                         N (1..RKNPU_MAX_TASKS): a SUBMIT of at most N
 *                         tasks goes by escape instead, as on rknpu.sys:
 *                         the driver starts it in the caller's thread, with
 *                         no Render, scheduler or fence. Decode's small jobs
 *                         lose most of their MCDM overhead that way, and
 *                         are not seen by dxgkrnl (Task Manager, per-engine
 *                         TDR); prompt's large jobs stay on Render. The
 *                         heaps are the same; a device then queues nothing
 *                         (queue 1), so its jobs never overtake each other
 *   CHARSIU_MCDM_REWAIT   1 (default): a WAIT for a job this device has
 *                         already seen finish (a POLL found it, so its slot
 *                         was let go) is answered from its status record,
 *                         as rknpu.sys answers it from the job it keeps.
 *                         0: the M3 board run's behaviour, RKNPU_JOB_UNKNOWN
 *                         (and one stderr line a job from device_rknpu.c)
 *
 *   CHARSIU_MCDM_CACHED   1 on the RK3588 (rkx_mcdm_cached_of): the heaps are
 *                         mapped cached, so charsiu reads the NPU's results
 *                         through the CPU caches, and the driver a job's
 *                         streams. The maintenance rides on the jobs
 *                         (rknpu_mcdm_sync_list). Only with a driver that has
 *                         it and when a check of the two mappings passes.
 *                         0: write-combined heaps. ESCAPE_TASKS and
 *                         ALIST=status need those, so either turns it off,
 *                         unless it is set to 1: then they are ignored.
 *                         2 is npu_cache_test's control, which must fail:
 *                         cached, and the outputs are never invalidated
 *
 *   CHARSIU_MCDM_TRIO     0: every job through D3DKMTRender. 1 (default, with a
 *                         driver that has it: Device Parameters\NpuTrio): the
 *                         small jobs of a round, one a core, go to the driver
 *                         in one escape and start there at once; no Render,
 *                         scheduler or fence (include/rknpu_mcdm.h MCDM_TRIO).
 *                         A job that cannot start so is rendered. N > 1: jobs
 *                         of at most N tasks (1 stands for 16). dxgkrnl does
 *                         not see these jobs, so Task Manager's NPU graph
 *                         does not by itself: CHARSIU_MCDM_TRIO_ACCT. Works with cached heaps. Off
 *                         with CHARSIU_MCDM_QUEUE above 1, and by default with
 *                         CHARSIU_MCDM_ESCAPE_TASKS
 *
 *   CHARSIU_MCDM_TRIO_ACCT  1 (default, with CHARSIU_MCDM_TRIO): about every
 *                         100 ms a packet on each core that did such jobs, which
 *                         runs nothing and lasts as long as they ran, so that
 *                         Task Manager's graph is right (rknpu_mcdm_acct). 0:
 *                         none
 *   CHARSIU_MCDM_CHAIN    0: the driver starts a job's tasks one by one. 1
 *                         (default, with a driver that has it: NpuChain): it links them in its own copies and starts
 *                         up to 4 at once, with one interrupt (RK3588 only,
 *                         drivers/rknpu/npuchain.h); N > 1: up to N. Rendered
 *                         jobs and CHARSIU_MCDM_TRIO's alike. Only 2 and 4
 *                         have been seen to work on the chip
 *
 * CHARSIU_MCDM_FAST sets none of the last seven.
 */
#define RKX_MCDM_QUEUE_MAX  4u      /* rknpumcdm's stream slots a context (nmpriv.h NM_SLOTS) */
#define RKX_MCDM_SPIN_DEF   200u
#define RKX_MCDM_SPIN_MIN   200u
#define RKX_MCDM_SPIN_MAX   3000u
#define RKX_MCDM_SPIN_AUTO  0xFFFFFFFFu

struct rkx_mcdm_cfg {
    unsigned int queue;             /* 1 .. RKX_MCDM_QUEUE_MAX */
    int lazy_signal;
    unsigned int spin_us;           /* or RKX_MCDM_SPIN_AUTO */
    int alist_status;               /* CHARSIU_MCDM_ALIST=status */
    unsigned int escape_tasks;      /* 0, or SUBMITs of at most this many tasks go by escape */
    int rewait;                     /* CHARSIU_MCDM_REWAIT, default 1 */
    unsigned int trio_tasks;        /* CHARSIU_MCDM_TRIO (mcdm_trio.h): 0 off */
    int trio_asked, chain_asked;    /* set, and not to 0: say it when it cannot be */
    int acct;                       /* CHARSIU_MCDM_TRIO_ACCT, default 1 */
    unsigned int chain;             /* CHARSIU_MCDM_CHAIN: tasks a chain, 0 off */
};

/* An escaped job's seqno as the device layer sees it: the driver's, with
 * this bit, so WAIT knows which path to ask (the driver's never reach it). */
#define RKX_MCDM_ESC_SEQ    (1ull << 62)

/* The switches above, from their values (rkx_mcdm_cfg_of2 below). */
static inline void rkx_mcdm_cfg_of(const char *fast, const char *queue, const char *signal, const char *spin,
                                   struct rkx_mcdm_cfg *c);

static inline void rkx_mcdm_cfg_of(const char *fast, const char *queue, const char *signal, const char *spin,
                                   struct rkx_mcdm_cfg *c)
{
    int f = fast && *fast && strcmp(fast, "0") != 0;
    long q;

    c->queue = f ? RKX_MCDM_QUEUE_MAX : 1;
    c->lazy_signal = f;
    c->spin_us = f ? RKX_MCDM_SPIN_AUTO : RKX_MCDM_SPIN_DEF;
    if (queue && *queue) {
        q = atol(queue);
        c->queue = q < 1 ? 1 : q > (long)RKX_MCDM_QUEUE_MAX ? RKX_MCDM_QUEUE_MAX : (unsigned int)q;
    }
    if (signal && !strcmp(signal, "lazy"))
        c->lazy_signal = 1;
    else if (signal && !strcmp(signal, "always"))
        c->lazy_signal = 0;
    if (spin && !strcmp(spin, "auto"))
        c->spin_us = RKX_MCDM_SPIN_AUTO;
    else if (spin && *spin)
        c->spin_us = (unsigned int)(atol(spin) < 0 ? 0 : atol(spin) > 100000 ? 100000 : atol(spin));
    c->alist_status = 0;
    c->escape_tasks = 0;
    c->rewait = 1;
    c->trio_tasks = 0;
    c->trio_asked = c->chain_asked = 0;
    c->acct = 1;
    c->chain = 0;
}

/* All five, and the rule between them: escaped jobs mean no queue. */
static inline void rkx_mcdm_cfg_of2(const char *fast, const char *queue, const char *signal, const char *spin,
                                    const char *alist, const char *escape, struct rkx_mcdm_cfg *c)
{
    long e;

    rkx_mcdm_cfg_of(fast, queue, signal, spin, c);
    c->alist_status = alist && !strcmp(alist, "status");
    if (escape && *escape) {
        e = atol(escape);
        c->escape_tasks = e < 0 ? 0 : e > RKNPU_MAX_TASKS ? RKNPU_MAX_TASKS : (unsigned int)e;
    }
    if (c->escape_tasks)
        c->queue = 1;
}

/*
 * CHARSIU_MCDM_CACHED (v, or NULL) for one device: 0 write-combined heaps,
 * 1 cached, 2 cached without the invalidation (the test's control).
 */
static inline int rkx_mcdm_cached_of(const char *v, const struct rkx_mcdm_cfg *c, unsigned int caps,
                                     unsigned int soc)
{
    if (!(caps & RKNPU_MCDM_CAP_CACHED))
        return 0;
    if (v && *v)
        return !strcmp(v, "0") ? 0 : !strcmp(v, "2") ? 2 : 1;
    return soc == RKNPU_SOC_RK3588 && !c->escape_tasks && !c->alist_status;
}

/*
 * CHARSIU_MCDM_CACHED: the maintenance of one job's buffers, built from the
 * device layer's lists (the FINI_BOs it deferred, the job's output handles).
 * rkx_mcdm_sync_inval answers 1 when the job's end invalidates the range, 0
 * when it does not fit: the caller then does it with MCDM_SYNC after the job.
 */
static inline int rkx_mcdm_sync_clean(rknpu_mcdm_sync_list *l, unsigned int npu, unsigned int size)
{
    if (l->invals || l->cleans == RKNPU_MCDM_CLEANS_MAX)
        return 0;
    l->r[l->cleans].npu_address = npu;
    l->r[l->cleans++].size = size;
    return 1;
}

static inline int rkx_mcdm_sync_inval(rknpu_mcdm_sync_list *l, unsigned int npu, unsigned int size)
{
    unsigned int i, sum = 0;

    for (i = 0; i < l->invals; i++) {
        if (l->r[l->cleans + i].npu_address == npu && l->r[l->cleans + i].size >= size)
            return 1;               /* named twice */
        sum += l->r[l->cleans + i].size;
    }
    if (l->invals == RKNPU_MCDM_INVALS_MAX || size > RKNPU_MCDM_SYNC_ISR_MAX - sum)
        return 0;
    l->r[l->cleans + l->invals].npu_address = npu;
    l->r[l->cleans + l->invals++].size = size;
    return 1;
}

/* The list behind the job's tasks: the command's new length. */
static inline unsigned int rkx_mcdm_sync_put(rknpu_mcdm_job *job, unsigned int len, const rknpu_mcdm_sync_list *l)
{
    unsigned int n = rknpu_mcdm_sync_bytes(l->cleans + l->invals);

    if (l->cleans + l->invals == 0)
        return len;
    memcpy((unsigned char *)job + len, l, n);
    job->flags |= RKNPU_MCDM_JOB_SYNC;
    return len + n;
}

/*
 * PREP_BO of a cached buffer: 1 if the CPU's caches hold nothing older than
 * the NPU's last write to it. True when the device's newest job invalidated
 * it when it ended and is known to have ended well (done_seq); any other
 * buffer or job, and it is invalidated now.
 */
static inline int rkx_mcdm_prepped(unsigned long long inval_seq, unsigned long long newest_seq,
                                   unsigned long long done_seq)
{
    return inval_seq != 0 && inval_seq == newest_seq && inval_seq == done_seq;
}

/* CHARSIU_MCDM_CHAIN: the most tasks in a chain, 0 for off. */
#define RKX_MCDM_CHAIN      4u
static inline unsigned int rkx_mcdm_chain_of(const char *v)
{
    long n = v && *v ? atol(v) : 1;

    return n <= 0 ? 0 : n == 1 ? RKX_MCDM_CHAIN : n > RKNPU_MAX_TASKS ? RKNPU_MAX_TASKS : (unsigned int)n;
}

/* CHARSIU_MCDM_TRIO (the value rkx_trio_tasks_of gave) and _CHAIN into the
 * switches: a default gives way to one that was set and does not go with it. */
static inline void rkx_mcdm_cfg_fast(struct rkx_mcdm_cfg *c, const char *trio, unsigned int trio_tasks, const char *chain)
{
    c->trio_tasks = trio_tasks;
    c->chain = rkx_mcdm_chain_of(chain);
    c->trio_asked = trio && *trio && trio_tasks != 0;
    c->chain_asked = chain && *chain && c->chain != 0;
    if (!c->trio_asked && (c->escape_tasks || c->queue != 1))
        c->trio_tasks = 0;
    if (!c->chain_asked && c->escape_tasks)
        c->chain = 0;
}

/* CHARSIU_MCDM_REWAIT: only "0" turns it off. */
static inline int rkx_mcdm_rewait_of(const char *v)
{
    return !(v && !strcmp(v, "0"));
}

/*
 * M3b: may a WAIT for `want`, whose slot was already let go, be answered
 * from the status record it finds there? Only if `want` is one of the last
 * `slots` jobs of this device (`last` is the newest), so its slot has not
 * been handed to a newer job, and the record is that job's (its seq is
 * written last). charsiu's flag wait POLLs a job to completion and then
 * WAITs for it again (charsiu_bo_poll, then charsiu_bo_prep): rknpu.sys
 * answers that from the job it keeps; the M3 Render path said UNKNOWN.
 */
static inline int rkx_mcdm_rewait_ok(unsigned long long rec_seq, unsigned long long want,
                                     unsigned long long last, unsigned int slots)
{
    return want != 0 && want <= last && last - want < slots && rec_seq == want;
}

/* M3: does this SUBMIT go by escape (CHARSIU_MCDM_ESCAPE_TASKS)? */
static inline int rkx_mcdm_by_escape(const struct rkx_mcdm_cfg *c, unsigned int task_count)
{
    return c->escape_tasks != 0 && task_count <= c->escape_tasks;
}

/* The job-size buckets of the stage line: 1, 2..4, 5..16, 17..64 tasks. */
#define RKX_MCDM_BUCKETS    4
static inline unsigned int rkx_mcdm_bucket(unsigned int task_count)
{
    return task_count <= 1 ? 0 : task_count <= 4 ? 1 : task_count <= 16 ? 2 : 3;
}

/*
 * D3DKMTCreateDevice's answer when another process has a device on the
 * adapter: STATUS_GRAPHICS_NOT_EXCLUSIVE_MODE_OWNER. dxgkrnl admits one
 * process at a time to an adapter in physical ("prototype") mode (the M3
 * board run, 26300). Not the driver's: NmCreateDevice never refuses.
 */
#define RKX_ST_NOT_EXCLUSIVE    0xC01E0000u

static inline int rkx_mcdm_other_process(unsigned int st)
{
    return st == RKX_ST_NOT_EXCLUSIVE;
}

/* The spin of one WAIT: the setting, or for auto a quarter more than the
 * device's recent job time (submit to seen), within the bounds. */
static inline unsigned int rkx_mcdm_spin(unsigned int setting, unsigned long long recent_us)
{
    unsigned long long s;

    if (setting != RKX_MCDM_SPIN_AUTO)
        return setting;
    s = recent_us + recent_us / 4 + 50;
    return s < RKX_MCDM_SPIN_MIN ? RKX_MCDM_SPIN_MIN : s > RKX_MCDM_SPIN_MAX ? RKX_MCDM_SPIN_MAX : (unsigned int)s;
}

/* An exponential average over about 8 jobs; 0 is no sample yet. */
static inline unsigned long long rkx_mcdm_ewma(unsigned long long avg, unsigned long long x)
{
    return avg ? (avg * 7 + x) / 8 : x;
}

/* A job between its Render and its WAIT, by status slot. */
struct rkx_pend {
    unsigned long long seq;         /* 0: free */
    unsigned int core;
    unsigned int render_us;         /* the D3DKMTRender call */
    unsigned long long fence;       /* the fence value that follows it; 0: not signalled yet */
    unsigned long long t0;          /* when the Render call began (us) */
    int trio;                       /* not rendered: 1 kept (mcdm_trio.h), 2 started by MCDM_TRIO */
    int looked;                     /* trio: a WAIT has looked; 2: and it was over */
    unsigned int round;             /* rkx_trio_round.no + 1 when it was kept; 0 rendered */
    int err;                        /* kept, then it could not be started: what its WAIT answers */
};

/*
 * Job `seq` of core `core` is done, so every older job of that core is too:
 * one context a core, and dxgkrnl runs a context's jobs in order. Those
 * that were never waited for (CHARSIU_MCDM_QUEUE) are released here, and
 * their status read, so a failure among them is not lost: the index of the
 * first slot whose job failed, or -1. *norecord counts those whose status
 * is not there (the job ran; the driver could not write it).
 */
static inline int rkx_mcdm_sweep(struct rkx_pend *p, const rknpu_mcdm_status *recs, unsigned int n,
                                 unsigned int core, unsigned long long seq, unsigned int *swept,
                                 unsigned int *norecord)
{
    unsigned long long first = 0;
    unsigned int i;
    int bad = -1;

    for (i = 0; i < n; i++) {
        if (p[i].seq == 0 || p[i].seq >= seq || p[i].core != core)
            continue;
        if (recs[i].seq != p[i].seq)
            (*norecord)++;
        else if (recs[i].result != RKNPU_JOB_DONE && (bad < 0 || p[i].seq < first)) {
            bad = (int)i;
            first = p[i].seq;
        }
        (*swept)++;
        p[i].seq = 0;
    }
    return bad;
}

/*
 * Where a job's time went, summed over jobs (CHARSIU_RKNPU_STATS). From
 * the caller: the D3DKMTRender call, and from its start to the status seen.
 * From the driver's status (RKNPU_MCDM_CAP_STAGES): its Render work, its
 * Render's return to SubmitCommand (dxgkrnl's scheduler), SubmitCommand to
 * the start, and the NPU itself. What is left of the total is the end of
 * the job to this thread seeing it, plus the fence signal and the
 * runtime's own part of the Render call.
 */
struct rkx_mcdm_stages {
    unsigned long long jobs, staged;    /* jobs, and those with the driver's stage times */
    unsigned long long render_call, total, hw, queue, drv_render, sched;
    /* by job size (rkx_mcdm_bucket of the status's task_count) */
    unsigned long long bjobs[RKX_MCDM_BUCKETS], bhw[RKX_MCDM_BUCKETS], btotal[RKX_MCDM_BUCKETS];
};

static inline void rkx_mcdm_stage_add(struct rkx_mcdm_stages *s, const rknpu_mcdm_status *r,
                                      unsigned int render_call_us, unsigned long long total_us)
{
    s->jobs++;
    s->render_call += render_call_us;
    s->total += total_us;
    s->hw += r->hw_us;
    s->queue += r->queue_us;
    s->bjobs[rkx_mcdm_bucket(r->task_count)]++;
    s->bhw[rkx_mcdm_bucket(r->task_count)] += r->hw_us;
    s->btotal[rkx_mcdm_bucket(r->task_count)] += total_us;
    if (r->render_us || r->sched_us) {
        s->staged++;
        s->drv_render += r->render_us;
        s->sched += r->sched_us;
    }
}

/* What is not accounted for, in us a job (0 if nothing is). */
static inline double rkx_mcdm_stage_rest(const struct rkx_mcdm_stages *s)
{
    double rest;

    if (!s->jobs)
        return 0.0;
    rest = ((double)s->total - (double)s->render_call - (double)s->hw - (double)s->queue) / (double)s->jobs;
    if (s->staged)
        rest -= (double)s->sched / (double)s->staged;
    return rest;
}

#ifdef _WIN32
struct rkx_kmt;

/* NULL and *err a negative errno if no rknpumcdm adapter answers or a
 * device cannot be made on it. quiet: say nothing on stderr. render: use
 * the M1 Render path if the driver has it. */
struct rkx_kmt *rkx_kmt_open(int *err, int quiet, int render);
/* 1 if jobs on this handle go through D3DKMTRender */
int rkx_kmt_render(const struct rkx_kmt *k);
/* rknpu_xport.h rkx_queue_depth: CHARSIU_MCDM_QUEUE on the Render path, else 1 */
unsigned int rkx_kmt_queue_depth(const struct rkx_kmt *k);
/* rknpu_xport.h rkx_chain */
unsigned int rkx_kmt_chain(const struct rkx_kmt *k);
/* rknpu_xport.h rkx_note_outs */
void rkx_kmt_note_outs(struct rkx_kmt *k, const unsigned int *h, unsigned int n);
void rkx_kmt_close(struct rkx_kmt *k);
int rkx_kmt_ioctl(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                  void *out, unsigned int outlen, unsigned int *got);
#endif

#endif /* XPORT_D3DKMT_H */
