/*
 * xport_d3dkmt.c - device_rknpu.c's transport on rknpumcdm.sys (MCDM)
 *
 * One rkx handle is one D3DKMT device on the rknpumcdm adapter, which the
 * driver treats as one \\.\RKNPU handle: its buffers and jobs are its own
 * and go when the device is destroyed (rkx_kmt_close, or the process
 * exiting). The adapter is the first compute-only one that answers
 * RKNPU_ESCAPE_PING; it is found once per process and remembered by LUID.
 *
 * Two paths behind the same rkx_ioctl (CHARSIU_NPU_TRANSPORT):
 *
 *   mcdm-escape   M0: every IOCTL is one D3DKMTEscape (rknpu_escape.h).
 *   mcdm          M1 (include/rknpu_mcdm.h), when the driver offers it:
 *                 buffers are pieces of heaps (port/mcdm_heap.h), VidMm
 *                 allocations made resident and mapped here; SUBMIT is a
 *                 D3DKMTRender on the core's context followed by a monitored
 *                 fence signal; WAIT reads the job's status from the heap,
 *                 spinning briefly on it and then sleeping on the fence.
 *                 GET_INFO, RESET and SUBMIT_STATS still go by escape. An M0
 *                 driver, or a Windows without the thunks, keeps the escape
 *                 path, and says so once.
 *                 CHARSIU_MCDM_TRIO: the small jobs of a round go in one
 *                 escape instead, past dxgkrnl (mcdm_trio.h).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rknpu_ioctl.h"
#include "rknpu_escape.h"
#include "rknpu_mcdm.h"
#include "rknpu_xport.h"
#include "xport_d3dkmt.h"
#include "mcdm_heap.h"
#include "mcdm_trio.h"
#include "d3dkmt_min.h"

#define ST_PENDING          0x00000103L

/* One buffer on the Render path: one heap, the most the driver accepts. */
#define RKX_MCDM_BO_MAX     ((unsigned int)RKNPU_MCDM_HEAP_MAX)

/* One core's context: its node, command buffer and lists, and its fence. */
struct kmt_node {
    KMT_HANDLE ctx;                     /* 0: not made yet */
    int failed;                         /* could not be made: SUBMIT on it fails */
    unsigned char *cmd;
    UINT cmd_size;
    KMT_ALLOCATIONLIST *alist;
    UINT alist_size;
    KMT_PATCHLOCATIONLIST *plist;
    UINT plist_size;
    KMT_HANDLE fence;
    volatile UINT64 *fence_cpu;
    UINT64 fence_value;                 /* the last one signalled */
    int no_signal;                      /* the signal failed once: WAIT polls the status */
    HANDLE event;
};

struct rkx_kmt {
    KMT_HANDLE adapter;
    KMT_HANDLE device;
    int render;                         /* the M1 path is on */
    SRWLOCK lock;
    unsigned int cores;
    KMT_HANDLE pq;                      /* the paging queue MakeResident waits on */
    KMT_HANDLE pq_sync;
    volatile UINT64 *pq_fence;
    struct mcdm_heap heap;
    /* CHARSIU_MCDM_CACHED */
    int cached;                         /* the heaps are mapped cached (rkx_mcdm_cached_of) */
    int check_failed;                   /* a new heap's two mappings do not agree */
    unsigned int outs[64], nouts;       /* the next SUBMIT's output buffers (rkx_note_outs) */
    unsigned long long done_seq;        /* the newest job seen to have ended well */
    unsigned long long clean_ranges, inval_ranges, inval_bytes, preps_free, syncs, sync_us;
    unsigned int status_bo;             /* the status ring's buffer, 0 until the first job */
    KMT_HANDLE status_alloc;            /* its heap (CHARSIU_MCDM_ALIST=status) */
    volatile unsigned char *status_cpu;
    unsigned int status_npu;
    struct kmt_node node[RKNPU_NUM_CORES];
    unsigned long long seq;
    struct rkx_pend pend[MCDM_STATUS_SLOTS];
    unsigned long long recent_us;       /* M3: the jobs' Render to status seen, averaged (spin auto) */
    /* CHARSIU_RKNPU_STATS */
    unsigned long long renders, render_us, signal_us, waits, wait_us, spun, slept, timeouts, norecord;
    unsigned long long heaps_made, retries;
    unsigned long long signals, swept, swept_failed, deepest;   /* M3 */
    unsigned long long rewaits, unknown;    /* M3b: WAITs answered again from the ring; not at all */
    unsigned long long esc_jobs, esc_sub_us, esc_waits, esc_wait_us, esc_hw_us, esc_busy;    /* M3 escaped jobs */
    struct rkx_mcdm_stages stages;
    unsigned int chain;                 /* CHARSIU_MCDM_CHAIN, if the driver has it */
    unsigned int trio;                  /* this device's name in MCDM_TRIO; 0: CHARSIU_MCDM_TRIO is off */
    int acct;                           /* and its accounting packets (trio_account) */
    struct {
        unsigned long long t;           /* the last one, or the first job */
        unsigned long long jobs;        /* started since */
    } said[RKNPU_NUM_CORES];
};

static KMT_THUNKS kmt;
static INIT_ONCE kmt_once = INIT_ONCE_STATIC_INIT;
static LUID npu_luid;
static int npu_found;           /* 1 found, -1 looked and found none */
static SRWLOCK npu_lock = SRWLOCK_INIT;

static BOOL CALLBACK kmt_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    kmt_resolve_all(&kmt);
    return TRUE;
}

/* M3: CHARSIU_MCDM_FAST, _QUEUE, _SIGNAL, _SPIN_US (xport_d3dkmt.h), read once */
static struct rkx_mcdm_cfg cfg;
static INIT_ONCE cfg_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK cfg_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    rkx_mcdm_cfg_of2(getenv("CHARSIU_MCDM_FAST"), getenv("CHARSIU_MCDM_QUEUE"), getenv("CHARSIU_MCDM_SIGNAL"),
                     getenv("CHARSIU_MCDM_SPIN_US"), getenv("CHARSIU_MCDM_ALIST"),
                     getenv("CHARSIU_MCDM_ESCAPE_TASKS"), &cfg);
    cfg.rewait = rkx_mcdm_rewait_of(getenv("CHARSIU_MCDM_REWAIT"));
    rkx_mcdm_cfg_fast(&cfg, getenv("CHARSIU_MCDM_TRIO"), rkx_trio_tasks_of(getenv("CHARSIU_MCDM_TRIO")),
                      getenv("CHARSIU_MCDM_CHAIN"));
    cfg.acct = !(getenv("CHARSIU_MCDM_TRIO_ACCT") && !strcmp(getenv("CHARSIU_MCDM_TRIO_ACCT"), "0"));
    return TRUE;
}

static int stats_on(void)
{
    static int on = -1;

    if (on < 0)
        on = getenv("CHARSIU_RKNPU_STATS") && atoi(getenv("CHARSIU_RKNPU_STATS"));
    return on;
}

static unsigned long long now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;

    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart / f.QuadPart * 1000000ull +
                                c.QuadPart % f.QuadPart * 1000000ull / f.QuadPart);
}

/* The rknpumcdm adapter's LUID: 0 when found (kmt_list_adapters' order). */
static const char *npu_how = "";

static int find_npu(LUID *luid)
{
    KMT_ADAPTERINFO info[KMT_MAX_ADAPTERS];
    ULONG step, i, n;
    int r = -ENOENT;

    AcquireSRWLockExclusive(&npu_lock);
    if (npu_found) {
        *luid = npu_luid;
        r = npu_found > 0 ? 0 : -ENOENT;
        ReleaseSRWLockExclusive(&npu_lock);
        return r;
    }
    for (step = 0; step < KMT_LIST_STEPS && r != 0; step++) {
        const char *how = "";

        n = kmt_list_adapters(&kmt, step, info, &how);
        for (i = 0; i < n && r != 0; i++)
            if (kmt_ping(&kmt, info[i].hAdapter, NULL)) {
                npu_luid = info[i].AdapterLuid;
                npu_how = how;
                r = 0;
            }
        kmt_close_all(&kmt, info, n);
    }
    npu_found = r == 0 ? 1 : -1;
    *luid = npu_luid;
    ReleaseSRWLockExclusive(&npu_lock);
    if (r == 0 && stats_on())
        fprintf(stderr, "charsiu: rknpumcdm adapter luid %08lx:%08lx, found by %s\n",
                (unsigned long)npu_luid.HighPart, npu_luid.LowPart, npu_how);
    return r;
}

/* ------------------------------------------------------------ escapes */

static int kmt_ioctl1(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                      void *out, unsigned int outlen, unsigned int *got)
{
    unsigned char stackbuf[1024];
    unsigned int size = rknpu_escape_size(inlen, outlen);
    void *buf;
    LONG st;
    int r;

    *got = 0;
    if (size == 0)
        return -E2BIG;
    /* charsiu's escapes are a few hundred bytes; a buffer per call keeps
     * the submit threads apart */
    buf = size <= sizeof(stackbuf) ? stackbuf : malloc(size);
    if (!buf)
        return -ENOMEM;
    rkx_escape_pack(buf, code, in, inlen, out, outlen);
    st = kmt_escape(&kmt, k->adapter, k->device, buf, size);
    if (st < 0) {
        /* the escape itself refused: a header the driver did not take */
        r = rkx_errno_of_ntstatus((unsigned int)st);
        if (!r)
            r = -EIO;
    } else {
        r = rkx_escape_unpack(buf, out, outlen, got);
    }
    if (buf != stackbuf)
        free(buf);
    return r;
}

/* WRITE_BO and READ_BO larger than one escape carries go in pieces. */
#define RKX_KMT_BO_CHUNK    (RKNPU_ESCAPE_MAX_DATA / 2)

static int kmt_escape_ioctl(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                            void *out, unsigned int outlen, unsigned int *got)
{
    rknpu_bo_io io;
    unsigned int done = 0, n, g;
    int r;

    if ((code != IOCTL_RKNPU_WRITE_BO && code != IOCTL_RKNPU_READ_BO) || inlen != sizeof(io) ||
        rknpu_escape_size(inlen, outlen) != 0)
        return kmt_ioctl1(k, code, in, inlen, out, outlen, got);
    *got = 0;
    memcpy(&io, in, sizeof(io));
    if (io.length > outlen)
        return -EINVAL;
    while (done < io.length) {
        rknpu_bo_io piece = io;

        n = io.length - done < RKX_KMT_BO_CHUNK ? io.length - done : RKX_KMT_BO_CHUNK;
        piece.offset = io.offset + done;
        piece.length = n;
        r = kmt_ioctl1(k, code, &piece, sizeof(piece), (unsigned char *)out + done, n, &g);
        if (r)
            return r;
        done += n;
    }
    *got = done;
    return 0;
}

/* --------------------------------------------------- M1: heaps (VidMm) */

static int err_of(LONG st)
{
    int r = rkx_errno_of_ntstatus((unsigned int)st);

    return r ? r : -EIO;
}

/* Wait for the paging queue's fence to reach v (MakeResident's answer). */
static int pq_wait(struct rkx_kmt *k, UINT64 v)
{
    unsigned long long t0 = now_us();

    while (*k->pq_fence < v) {
        if (now_us() - t0 > 5000000ull)
            return -ETIMEDOUT;
        SwitchToThread();
    }
    return 0;
}

/* Every heap resident on the device (WDDM 2.x: a render may name only
 * those; maliwddm docs/WDDM2.md 16.10). */
static int make_resident(struct rkx_kmt *k, const KMT_HANDLE *h, UINT n)
{
    KMT_MAKERESIDENT mr;
    UINT prio[MCDM_HEAPS_MAX];
    UINT i;
    LONG st;

    if (n == 0)
        return 0;
    for (i = 0; i < n; i++)
        prio[i] = KMT_PRIORITY_NORMAL;
    memset(&mr, 0, sizeof(mr));
    mr.hPagingQueue = k->pq;
    mr.NumAllocations = n;
    mr.AllocationList = h;
    mr.PriorityList = prio;
    st = kmt.MakeResident(&mr);
    if (st == ST_PENDING)
        return pq_wait(k, mr.PagingFenceValue);
    return st < 0 ? err_of(st) : 0;
}

/* Every heap of the device resident again (a Render refused a stream). */
static int make_resident_all(struct rkx_kmt *k)
{
    KMT_HANDLE h[MCDM_HEAPS_MAX];

    return make_resident(k, h, mcdm_heap_list(&k->heap, h, MCDM_HEAPS_MAX));
}

/* MCDM_SYNC on a range of our heaps. A heap VidMm unmapped meanwhile is made
 * resident again, once. */
static int kmt_sync(struct rkx_kmt *k, unsigned int npu, unsigned long long size, unsigned int op,
                    unsigned int *sum)
{
    unsigned long long t0 = now_us();
    rknpu_mcdm_sync_in in;
    rknpu_mcdm_sync_out o;
    unsigned int got;
    int r;

    memset(&in, 0, sizeof(in));
    in.npu_address = npu;
    in.size = (unsigned int)size;
    in.op = op;
    r = kmt_ioctl1(k, IOCTL_RKNPU_MCDM_SYNC, &in, sizeof(in), &o, sizeof(o), &got);
    if (r == -EINVAL && make_resident_all(k) == 0)
        r = kmt_ioctl1(k, IOCTL_RKNPU_MCDM_SYNC, &in, sizeof(in), &o, sizeof(o), &got);
    if (!r && got < sizeof(o))
        r = -EIO;
    if (!r && sum)
        *sum = o.sum;
    k->syncs++;
    k->sync_us += now_us() - t0;
    return r;
}

static int bo_sync_all(struct rkx_kmt *k, const struct mcdm_bo *b, unsigned int op)
{
    return kmt_sync(k, k->heap.heaps[b->chunk].npu + (unsigned int)b->off, b->size, op, NULL);
}

/*
 * Do this process and the driver see one another's writes to a cached heap?
 * Windows decides the cache type of both mappings, and one of them cached
 * against one that is not would lose a stream or a result without a fault.
 * Patterns written here and summed there, a page at a time; the page is
 * then cleaned so that the next round starts from memory. 0 if they agree.
 */
static int cached_check(struct rkx_kmt *k, unsigned char *cpu, unsigned int npu)
{
    volatile unsigned int *w = (volatile unsigned int *)cpu;
    unsigned int round, i, sum, want, n = RKNPU_MCDM_CHECK_MAX / 4;
    int r;

    for (round = 1; round <= 4; round++) {
        for (i = 0, want = 0; i < n; i++) {
            w[i] = (i + 1) * 0x9E3779B1u * round;
            want += w[i];
        }
        r = kmt_sync(k, npu, RKNPU_MCDM_CHECK_MAX, RKNPU_MCDM_SYNC_CHECK, &sum);
        if (r)
            return r;
        if (sum != want)
            return -EIO;
        r = kmt_sync(k, npu, RKNPU_MCDM_CHECK_MAX,
                     round & 1 ? RKNPU_MCDM_SYNC_CLEAN_INVAL : RKNPU_MCDM_SYNC_CLEAN, NULL);
        if (r)
            return r;
        for (i = 0; i < n; i++)
            if (w[i] != (i + 1) * 0x9E3779B1u * round)
                return -EIO;
    }
    return 0;
}

static int kmt_grow(void *ctx, unsigned long long size, struct mcdm_chunk *out)
{
    struct rkx_kmt *k = (struct rkx_kmt *)ctx;
    rknpu_mcdm_alloc priv;
    KMT_ALLOCATIONINFO2 ai;
    KMT_CREATEALLOCATION ca;
    KMT_LOCK2 lk;
    rknpu_mcdm_alloc_in q;
    rknpu_mcdm_alloc_out a;
    unsigned int got;
    LONG st;
    int r;

    memset(&priv, 0, sizeof(priv));
    priv.magic = RKNPU_MCDM_ALLOC_MAGIC;
    priv.flags = RKNPU_MCDM_ALLOC_HEAP | (k->cached ? RKNPU_MCDM_ALLOC_CACHED : 0);
    priv.size = size;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &priv;
    ai.PrivateDriverDataSize = sizeof(priv);
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = k->device;
    ca.NumAllocations = 1;
    ca.pAllocationInfo2 = &ai;
    st = kmt.CreateAllocation2(&ca);
    if (st < 0)
        return err_of(st);
    r = make_resident(k, &ai.hAllocation, 1);
    if (!r) {
        memset(&lk, 0, sizeof(lk));
        lk.hDevice = k->device;
        lk.hAllocation = ai.hAllocation;
        st = kmt.Lock2(&lk);
        r = st < 0 ? err_of(st) : lk.pData ? 0 : -EIO;
    }
    if (!r) {
        q.allocation = ai.hAllocation;
        q.reserved = 0;
        r = kmt_ioctl1(k, IOCTL_RKNPU_MCDM_ALLOC, &q, sizeof(q), &a, sizeof(a), &got);
        if (!r && (got < sizeof(a) || a.npu_address == 0 || a.size < size))
            r = -EIO;
    }
    /* every heap, both ends: Windows picks the cache types heap by heap */
    if (!r && k->cached) {
        r = cached_check(k, (unsigned char *)lk.pData, a.npu_address);
        if (r == -EINVAL && make_resident(k, &ai.hAllocation, 1) == 0)
            r = cached_check(k, (unsigned char *)lk.pData, a.npu_address);
        if (!r && size > 2 * RKNPU_MCDM_CHECK_MAX)
            r = cached_check(k, (unsigned char *)lk.pData + (size - RKNPU_MCDM_CHECK_MAX),
                             a.npu_address + (unsigned int)(size - RKNPU_MCDM_CHECK_MAX));
        if (r == -EIO) {
            k->check_failed = 1;
            if (k->render)      /* not the first heap: too late to change kinds */
                fprintf(stderr, "charsiu: rknpumcdm: the driver and this process do not see each other's writes "
                        "to a new cached heap, so it is not used: set CHARSIU_MCDM_CACHED=0\n");
        }
    }
    if (r) {
        KMT_DESTROYALLOCATION da;

        memset(&da, 0, sizeof(da));
        da.hDevice = k->device;
        da.phAllocationList = &ai.hAllocation;
        da.AllocationCount = 1;
        (void)kmt.DestroyAllocation(&da);
        return r;
    }
    out->alloc = ai.hAllocation;
    out->cpu = (unsigned char *)lk.pData;
    out->npu = a.npu_address;
    k->heaps_made++;
    return 0;
}

static void kmt_drop(void *ctx, struct mcdm_chunk *c)
{
    struct rkx_kmt *k = (struct rkx_kmt *)ctx;
    KMT_UNLOCK2 ul;
    KMT_DESTROYALLOCATION da;

    if (!c->alloc)
        return;
    ul.hDevice = k->device;
    ul.hAllocation = c->alloc;
    (void)kmt.Unlock2(&ul);
    memset(&da, 0, sizeof(da));
    da.hDevice = k->device;
    da.phAllocationList = &c->alloc;
    da.AllocationCount = 1;
    (void)kmt.DestroyAllocation(&da);
}

/* The status ring, in the first page of the first heap. Lock held. */
static int status_ensure(struct rkx_kmt *k)
{
    struct mcdm_bo *b;
    int r;

    if (k->status_bo)
        return 0;
    r = mcdm_alloc(&k->heap, MCDM_STATUS_SLOTS * sizeof(rknpu_mcdm_status), &k->status_bo);
    if (r)
        return r;
    b = mcdm_find(&k->heap, k->status_bo);
    k->status_cpu = k->heap.heaps[b->chunk].cpu + b->off;
    k->status_npu = k->heap.heaps[b->chunk].npu + (unsigned int)b->off;
    k->status_alloc = k->heap.heaps[b->chunk].alloc;
    memset((void *)k->status_cpu, 0, MCDM_STATUS_SLOTS * sizeof(rknpu_mcdm_status));
    return 0;
}

/* --------------------------------------------- M1: contexts and fences */

/* Core n's context and fence, made on its first job. Lock held. */
static struct kmt_node *node_get(struct rkx_kmt *k, unsigned int n, int *err)
{
    struct kmt_node *d = &k->node[n];
    KMT_CREATECONTEXT cc;
    KMT_CREATESYNCOBJECT2 cs;
    LONG st;

    *err = 0;
    if (d->ctx)
        return d;
    if (d->failed) {
        *err = -EIO;
        return NULL;
    }
    memset(&cc, 0, sizeof(cc));
    cc.hDevice = k->device;
    cc.NodeOrdinal = n;
    cc.EngineAffinity = 1;
    cc.ClientHint = KMT_CLIENTHINT_DX10;
    st = kmt.CreateContext(&cc);
    if (st < 0 || !cc.pCommandBuffer || cc.CommandBufferSize < sizeof(rknpu_mcdm_job) ||
        cc.AllocationListSize == 0) {
        fprintf(stderr, "charsiu: rknpumcdm: D3DKMTCreateContext on node %u: 0x%08lx, command buffer %u bytes, "
                "%u allocation slots\n", n, (unsigned long)st, cc.CommandBufferSize, cc.AllocationListSize);
        if (st >= 0) {
            KMT_DESTROYCONTEXT dc = { cc.hContext };

            (void)kmt.DestroyContext(&dc);
        }
        d->failed = 1;
        *err = st < 0 ? err_of(st) : -EIO;
        return NULL;
    }
    memset(&cs, 0, sizeof(cs));
    cs.hDevice = k->device;
    cs.Info.Type = KMT_MONITORED_FENCE;
    cs.Info.u.MonitoredFence.InitialFenceValue = 0;
    st = kmt.CreateSynchronizationObject2(&cs);
    if (st >= 0 && cs.Info.u.MonitoredFence.FenceValueCPUVirtualAddress) {
        d->fence = cs.hSyncObject;
        d->fence_cpu = (volatile UINT64 *)cs.Info.u.MonitoredFence.FenceValueCPUVirtualAddress;
    } else {
        fprintf(stderr, "charsiu: rknpumcdm: no monitored fence for node %u (0x%08lx): WAIT polls\n", n,
                (unsigned long)st);
        d->no_signal = 1;
    }
    d->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    d->ctx = cc.hContext;
    d->cmd = (unsigned char *)cc.pCommandBuffer;
    d->cmd_size = cc.CommandBufferSize;
    d->alist = cc.pAllocationList;
    d->alist_size = cc.AllocationListSize;
    d->plist = cc.pPatchLocationList;
    d->plist_size = cc.PatchLocationListSize;
    return d;
}

static void node_free(struct rkx_kmt *k, struct kmt_node *d)
{
    if (d->fence) {
        KMT_DESTROYSYNCOBJECT ds = { d->fence };

        (void)kmt.DestroySynchronizationObject(&ds);
    }
    if (d->ctx) {
        KMT_DESTROYCONTEXT dc = { d->ctx };

        (void)kmt.DestroyContext(&dc);
    }
    if (d->event)
        CloseHandle(d->event);
    (void)k;
    memset(d, 0, sizeof(*d));
}

/* ------------------------------------------------------ M1: the IOCTLs */

static int r_create_bo(struct rkx_kmt *k, const void *in, unsigned int inlen, void *out, unsigned int outlen,
                       unsigned int *got)
{
    rknpu_create_bo c;
    struct mcdm_bo *b;
    unsigned int h;
    int r;

    if (inlen < sizeof(c) || outlen < sizeof(c))
        return -EINVAL;
    memcpy(&c, in, sizeof(c));
    if (c.size == 0 || c.size > RKX_MCDM_BO_MAX || c.flags != 0)
        return -EINVAL;
    AcquireSRWLockExclusive(&k->lock);
    r = status_ensure(k);
    if (!r)
        r = mcdm_alloc(&k->heap, c.size, &h);
    if (!r) {
        b = mcdm_find(&k->heap, h);
        /* a new buffer reads as zeros, as rknpu.sys's do */
        memset(k->heap.heaps[b->chunk].cpu + b->off, 0, (size_t)b->size);
        c.size = (unsigned int)b->size;
        c.flags = k->cached ? RKNPU_BO_CACHED : 0;  /* write-combined: PREP and FINI have nothing to do */
        c.handle = h;
        c.dma_address = k->heap.heaps[b->chunk].npu + (unsigned int)b->off;
        /* cached: no zero left to be written back over what the NPU writes */
        if (k->cached) {
            r = bo_sync_all(k, b, RKNPU_MCDM_SYNC_CLEAN_INVAL);
            if (r)
                (void)mcdm_free(&k->heap, h);
        }
    }
    ReleaseSRWLockExclusive(&k->lock);
    if (r)
        return r == -ENOSPC ? -ENOSPC : r;
    memcpy(out, &c, sizeof(c));
    *got = sizeof(c);
    return 0;
}

/* The buffer of a heap handle, its mapping and NPU address; NULL if not ours. Lock held. */
static struct mcdm_bo *r_bo(struct rkx_kmt *k, unsigned int handle, unsigned char **cpu)
{
    struct mcdm_bo *b = mcdm_find(&k->heap, handle);

    if (b && cpu)
        *cpu = k->heap.heaps[b->chunk].cpu + b->off;
    return b;
}

static int r_bo_io(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen, void *out,
                   unsigned int outlen, unsigned int *got)
{
    rknpu_bo_io io;
    struct mcdm_bo *b;
    unsigned char *cpu = NULL;
    int r = 0;

    if (inlen < sizeof(io))
        return -EINVAL;
    memcpy(&io, in, sizeof(io));
    AcquireSRWLockShared(&k->lock);
    b = r_bo(k, io.handle, &cpu);
    if (!b)
        r = -EINVAL;
    else if ((unsigned long long)io.offset + io.length > b->size || io.length > outlen ||
             io.length > RKNPU_BO_IO_MAX)
        r = -EINVAL;
    else if (code == IOCTL_RKNPU_WRITE_BO) {
        memcpy(cpu + io.offset, out, io.length);
        if (k->cached)
            r = bo_sync_all(k, b, RKNPU_MCDM_SYNC_CLEAN);
    } else {
        if (k->cached)
            r = bo_sync_all(k, b, RKNPU_MCDM_SYNC_CLEAN_INVAL);
        if (!r)
            memcpy(out, cpu + io.offset, io.length);
    }
    ReleaseSRWLockShared(&k->lock);
    if (!r)
        *got = io.length;
    return r;
}

/*
 * M3, CHARSIU_MCDM_ESCAPE_TASKS: a small job by escape, the KMDF driver's
 * SUBMIT (m3.c, RKNPU_SUBMIT_COPY): its streams and buffers are in this
 * device's heaps, which the driver's address check finds as this device's.
 * The driver keeps it and the core's dxgkrnl queue apart (escape.c
 * NmEscapeSubmitEnter): a core with Render work answers -EBUSY, and the
 * device layer waits for its own job and asks again.
 */
static int esc_submit(struct rkx_kmt *k, const void *in, unsigned int inlen, void *out, unsigned int outlen,
                      unsigned int *got)
{
    static int crumbs = -1;
    rknpu_submit_m7_in m7;
    unsigned long long t0 = now_us();
    int r;

    /* M3b: no registry breadcrumbs for an escaped job, as the Render path
     * writes none: each is a ZwFlushKey of the SYSTEM hive, and the M3 run's
     * escaped SUBMITs spent 50 us each on it on device 0 (book phase), all of
     * it in the prompt's first jobs. CHARSIU_RKNPU_CRUMBS=all keeps them */
    if (crumbs < 0)
        crumbs = getenv("CHARSIU_RKNPU_CRUMBS") && !strcmp(getenv("CHARSIU_RKNPU_CRUMBS"), "all");
    if (!crumbs && inlen <= sizeof(m7)) {
        memcpy(&m7, in, inlen);
        m7.base.flags |= RKNPU_SUBMIT_NO_CRUMBS;
        in = &m7;
    }
    r = kmt_ioctl1(k, IOCTL_RKNPU_SUBMIT, in, inlen, out, outlen, got);

    if (r == -EBUSY)
        k->esc_busy++;
    if (r || *got < sizeof(rknpu_submit_out))
        return r ? r : -EIO;
    ((rknpu_submit_out *)out)->seqno |= RKX_MCDM_ESC_SEQ;
    k->esc_jobs++;
    k->esc_sub_us += now_us() - t0;
    return 0;
}

/* Its WAIT, by escape too: the driver's seqno without the bit. */
static int esc_wait(struct rkx_kmt *k, const void *in, unsigned int inlen, void *out, unsigned int outlen,
                    unsigned int *got)
{
    rknpu_wait_m7_in w;
    rknpu_wait_out *o = (rknpu_wait_out *)out;
    unsigned long long t0 = now_us();
    int r;

    if (inlen > sizeof(w) || inlen < sizeof(rknpu_wait_in) || outlen < sizeof(*o))
        return -EINVAL;
    memset(&w, 0, sizeof(w));
    memcpy(&w, in, inlen);
    w.base.seqno &= ~RKX_MCDM_ESC_SEQ;
    r = kmt_ioctl1(k, IOCTL_RKNPU_WAIT, &w, inlen, out, outlen, got);
    if (r)
        return r;
    o->seqno |= RKX_MCDM_ESC_SEQ;
    if (o->result != RKNPU_JOB_RUNNING) {
        k->esc_waits++;
        k->esc_wait_us += now_us() - t0;
        k->esc_hw_us += o->hw_us;
    }
    return 0;
}

/*
 * CHARSIU_MCDM_CACHED: the job's maintenance, and which buffers its end
 * makes readable. A clean that cannot ride is done now. Lock held.
 */
static int job_sync(struct rkx_kmt *k, const rknpu_submit_m7_in *m7, unsigned int inlen, unsigned long long seq,
                    rknpu_mcdm_sync_list *l)
{
    struct mcdm_bo *b;
    unsigned int i, npu;
    int r;

    l->cleans = l->invals = 0;
    if (inlen >= sizeof(*m7) && (m7->base.flags & RKNPU_SUBMIT_CLEAN))
        for (i = 0; i < m7->clean_count && i < RKNPU_M7_MAX_CLEAN; i++) {
            b = mcdm_find(&k->heap, m7->clean[i]);
            if (!b)
                return -EINVAL;
            npu = k->heap.heaps[b->chunk].npu + (unsigned int)b->off;
            if (!rkx_mcdm_sync_clean(l, npu, (unsigned int)b->size)) {
                r = bo_sync_all(k, b, RKNPU_MCDM_SYNC_CLEAN);
                if (r)
                    return r;
            }
        }
    for (i = 0; i < k->nouts && k->cached != 2; i++) {
        b = mcdm_find(&k->heap, k->outs[i]);
        if (!b)
            continue;
        npu = k->heap.heaps[b->chunk].npu + (unsigned int)b->off;
        b->inval_seq = rkx_mcdm_sync_inval(l, npu, (unsigned int)b->size) ? seq : 0;
    }
    return 0;
}

/* PREP_BO: a cached buffer invalidated, unless its job's end did it. */
static int bo_prep(struct rkx_kmt *k, unsigned int handle)
{
    struct mcdm_bo *b, copy;
    unsigned int npu = 0;
    int done = 0;

    AcquireSRWLockExclusive(&k->lock);
    b = mcdm_find(&k->heap, handle);
    if (b) {
        copy = *b;
        npu = k->heap.heaps[b->chunk].npu + (unsigned int)b->off;
        done = k->cached == 2 || rkx_mcdm_prepped(b->inval_seq, k->seq, k->done_seq);
        k->preps_free += done;
    }
    ReleaseSRWLockExclusive(&k->lock);
    if (!b)
        return -EINVAL;
    return done ? 0 : kmt_sync(k, npu, copy.size, RKNPU_MCDM_SYNC_CLEAN_INVAL, NULL);
}

/*
 * Job `seq` of this device by D3DKMTRender, and the fence signal behind it.
 * Its status slot and its maintenance are made (r_submit). Lock held. 0, or
 * why it was refused.
 */
static int render_job(struct rkx_kmt *k, const rknpu_submit_in *s, unsigned long long seq,
                      const rknpu_mcdm_sync_list *sync, unsigned int *us)
{
    struct kmt_node *d;
    rknpu_mcdm_job *job;
    KMT_RENDER rd;
    KMT_SIGNALFROMGPU sg;
    KMT_HANDLE heaps[MCDM_HEAPS_MAX];
    unsigned int nheaps, i, slot = mcdm_status_slot(seq), try, len;
    unsigned int round = k->pend[slot].round;   /* kept, then rendered: still of its round */
    unsigned long long t0 = 0, t1 = 0, nout;
    UINT64 val;
    LONG st = 0;
    int r = 0;

    d = node_get(k, s->core, &r);
    if (!d)
        return r;
    nheaps = mcdm_heap_list(&k->heap, heaps, MCDM_HEAPS_MAX);
    if (cfg.alist_status && !k->cached && k->status_alloc) {
        /* M3: only the status ring's heap; the rest stay resident by
         * MakeResident and are found by their fixed NPU addresses */
        heaps[0] = k->status_alloc;
        nheaps = 1;
    }
    if (nheaps > d->alist_size)
        return -E2BIG;
    for (try = 0; try < 2; try++) {
        job = (rknpu_mcdm_job *)d->cmd;
        len = rkx_mcdm_pack(job, s, seq, k->status_npu + slot * (unsigned int)sizeof(rknpu_mcdm_status));
        job->flags |= RKNPU_MCDM_JOB_CHAIN(k->chain);
        if (k->cached) {
            if (d->cmd_size < len + rknpu_mcdm_sync_bytes(sync->cleans + sync->invals))
                return -E2BIG;
            len = rkx_mcdm_sync_put(job, len, sync);
        }
        for (i = 0; i < nheaps; i++) {
            d->alist[i].hAllocation = heaps[i];
            d->alist[i].Value = 1;      /* WriteOperation */
        }
        /* what charsiu wrote through its write-combined mappings is out of
         * this CPU before the driver copies the streams and starts the job */
        rkx_wmb();
        memset(&rd, 0, sizeof(rd));
        rd.hContext = d->ctx;
        rd.CommandOffset = 0;
        rd.CommandLength = len;
        rd.AllocationCount = nheaps;
        rd.PatchLocationCount = 0;
        rd.NewCommandBufferSize = d->cmd_size;
        rd.NewAllocationListSize = d->alist_size;
        rd.NewPatchLocationListSize = d->plist_size;
        t0 = now_us();
        st = kmt.Render(&rd);
        t1 = now_us();
        if (st >= 0) {
            /* the next submission goes in the buffers the runtime hands back */
            if (rd.pNewCommandBuffer)
                d->cmd = (unsigned char *)rd.pNewCommandBuffer;
            if (rd.pNewAllocationList)
                d->alist = rd.pNewAllocationList;
            if (rd.pNewPatchLocationList)
                d->plist = rd.pNewPatchLocationList;
            break;
        }
        /* STATUS_INVALID_PARAMETER is also "a stream outside the device's
         * mapped heaps": once, the heaps are made resident again (VidMm
         * may have trimmed one) and the job tried again */
        if (try == 0 && (unsigned int)st == 0xC000000Du && make_resident_all(k) == 0) {
            k->retries++;
            continue;
        }
        break;
    }
    if (st < 0)
        return err_of(st);
    k->renders++;
    k->render_us += t1 - t0;
    /* it has ended the core's accounting packet, if one lasted: the next one soon */
    if (k->acct && k->said[s->core].t && t1 - k->said[s->core].t < RKNPU_MCDM_ACCT_PERIOD_US - RKNPU_MCDM_ACCT_SOON_US)
        k->said[s->core].t = t1 - (RKNPU_MCDM_ACCT_PERIOD_US - RKNPU_MCDM_ACCT_SOON_US);
    k->clean_ranges += sync->cleans;
    k->inval_ranges += sync->invals;
    for (i = 0; i < sync->invals; i++)
        k->inval_bytes += sync->r[sync->cleans + i].size;
    val = 0;
    /* lazy (M3): no signal now; a WAIT that has to sleep asks for one, and
     * it still comes after this job (r_wait, signal_now) */
    if (!d->no_signal && !cfg.lazy_signal) {
        val = d->fence_value + 1;
        memset(&sg, 0, sizeof(sg));
        sg.hContext = d->ctx;
        sg.ObjectCount = 1;
        sg.ObjectHandleArray = &d->fence;
        sg.u.MonitoredFenceValueArray = &val;
        st = kmt.SignalSynchronizationObjectFromGpu(&sg);
        if (st < 0) {
            fprintf(stderr, "charsiu: rknpumcdm: D3DKMTSignalSynchronizationObjectFromGpu 0x%08lx: WAIT polls\n",
                    (unsigned long)st);
            d->no_signal = 1;
            val = 0;
        } else {
            d->fence_value = val;
        }
        k->signal_us += now_us() - t1;
        k->signals++;
    }
    memset(&k->pend[slot], 0, sizeof(k->pend[slot]));
    k->pend[slot].seq = seq;
    k->pend[slot].core = s->core;
    k->pend[slot].round = round;
    k->pend[slot].fence = val;
    k->pend[slot].t0 = t0;
    k->pend[slot].render_us = (unsigned int)(t1 - t0);
    for (i = 0, nout = 0; i < MCDM_STATUS_SLOTS; i++)
        nout += k->pend[i].seq != 0;
    if (nout > k->deepest)
        k->deepest = nout;
    *us = (unsigned int)(t1 - t0);
    return 0;
}

static int status_ready(struct rkx_kmt *k, unsigned int slot, unsigned long long seq)
{
    return *(volatile unsigned long long *)(k->status_cpu + slot * sizeof(rknpu_mcdm_status)) == seq;
}

/* ------------------------------------------------- CHARSIU_MCDM_TRIO */

/*
 * The round being gathered (mcdm_trio.h), over every device of the process.
 * `lock` comes before a device's lock. `hot` is looked at without it: there
 * may be something to send, or a round to be closed.
 */
static struct {
    SRWLOCK lock;
    volatile LONG hot;
    struct rkx_trio_round r;
    struct {
        struct rkx_kmt *k;
        rknpu_submit_in s;
        unsigned long long seq, t_kept;
        rknpu_mcdm_sync_list sync;
    } job[RKNPU_MCDM_TRIO_JOBS];
    union {
        rknpu_escape_hdr h;
        unsigned long long align;
        unsigned char b[sizeof(rknpu_escape_hdr) + RKX_TRIO_IN_MAX + 8 + sizeof(rknpu_mcdm_trio_out)];
    } buf;
    /* CHARSIU_RKNPU_STATS */
    /* rounds, and what was not as it should be: sent by a wait for one of their
     * jobs (how long the last one kept had waited by then), sent in parts; and
     * escapes over 200 us, jobs seen over 500 us after the NPU's own time */
    unsigned long long rounds, late, late_us, late_max, split, slow, slow_max, unseen, unseen_max, old_waits;
    unsigned long long slow_drv;            /* of slow: most of it in the driver */
    unsigned long long unseen_first, unseen_slept;      /* of unseen: over when first looked at; waited for asleep */
    volatile LONG accts, acct_us;       /* trio_account's packets, and its time */
    unsigned long long own_us;          /* in SUBMIT, this process's part: all but the escape */
    unsigned long long phase_ns[RKNPU_MCDM_TRIO_PHASES], phased;
    unsigned long long sends, jobs, started, busy, refused, failed, whole, us, drv_us, kept_us, slept;
    struct rkx_mcdm_stages stages;
} trio;                                 /* zero is SRWLOCK_INIT */

/* What is kept goes to the driver; a job it did not start is rendered, and
 * if that fails too its WAIT says so. trio.lock held, no device's. */
static void trio_send(void)
{
    unsigned char *base = trio.buf.b + sizeof(rknpu_escape_hdr);
    rknpu_mcdm_trio_in *in = (rknpu_mcdm_trio_in *)base;
    rknpu_mcdm_trio_out out;
    rknpu_escape_hdr *h = &trio.buf.h;
    unsigned int i, at, len, n = trio.r.n, us = 0;
    unsigned long long t0, t1;
    LONG st;

    if (n == 0)
        return;
    at = rkx_trio_begin(in);
    for (i = 0; i < n; i++) {
        struct rkx_kmt *k = trio.job[i].k;
        rknpu_mcdm_job *job = (rknpu_mcdm_job *)(base + at);

        len = rkx_mcdm_pack(job, &trio.job[i].s, trio.job[i].seq, k->status_npu +
                            mcdm_status_slot(trio.job[i].seq) * (unsigned int)sizeof(rknpu_mcdm_status));
        job->flags |= RKNPU_MCDM_JOB_CHAIN(k->chain);
        len = rkx_mcdm_sync_put(job, len, &trio.job[i].sync);
        at = rkx_trio_put(in, at, len, k->trio);
    }
    memset(h, 0, sizeof(*h));
    h->magic = RKNPU_ESCAPE_MAGIC;
    h->version = RKNPU_ESCAPE_VERSION;
    h->ioctl = IOCTL_RKNPU_MCDM_TRIO;
    h->in_len = at;
    h->out_len = sizeof(out);
    memset(&out, 0, sizeof(out));
    /* what charsiu wrote through write-combined mappings is out of this CPU */
    rkx_wmb();
    t0 = now_us();
    st = kmt_escape(&kmt, trio.job[0].k->adapter, trio.job[0].k->device, trio.buf.b, rknpu_escape_size(at, sizeof(out)));
    t1 = now_us();
    if (st >= 0 && h->status >= 0 && h->got >= RKNPU_MCDM_TRIO_OUT_V1) {
        memcpy(&out, trio.buf.b + rknpu_escape_out_off(at), h->got < sizeof(out) ? h->got : sizeof(out));
        if (h->got >= sizeof(out)) {
            trio.phased++;
            for (i = 0; i < RKNPU_MCDM_TRIO_PHASES; i++)
                trio.phase_ns[i] += out.phase_ns[i];
        }
    }
    else        /* none of them: asleep, or not a driver for this */
        for (i = 0; i < n; i++)
            out.status[i] = st < 0 ? st : h->status < 0 ? h->status : (LONG)0xC0000001;
    trio.sends++;
    trio.jobs += n;
    trio.slow_drv += t1 - t0 > 200 && out.drv_us > (t1 - t0) / 2;
    trio.started += out.started;
    trio.whole += out.started == RKNPU_MCDM_TRIO_JOBS;
    trio.us += t1 - t0;
    trio.slow += t1 - t0 > 200;
    if (t1 - t0 > trio.slow_max)
        trio.slow_max = t1 - t0;
    trio.drv_us += out.drv_us;
    for (i = 0; i < n; i++) {
        struct rkx_kmt *k = trio.job[i].k;
        struct rkx_pend *p = &k->pend[mcdm_status_slot(trio.job[i].seq)];
        int r = 0;

        trio.kept_us += t0 - trio.job[i].t_kept;
        AcquireSRWLockExclusive(&k->lock);
        if (out.status[i] >= 0) {
            p->trio = 2;
            p->t0 = t0;
            if (k->said[p->core].t == 0)
                k->said[p->core].t = t1;
            k->said[p->core].jobs++;
            p->render_us = (unsigned int)(t1 - t0);
            k->clean_ranges += trio.job[i].sync.cleans;
            k->inval_ranges += trio.job[i].sync.invals;
        } else {
            if (rkx_errno_of_ntstatus((unsigned int)out.status[i]) == -EBUSY)
                trio.busy++;
            else {
                /* most likely a heap that VidMm took away */
                trio.refused++;
                (void)make_resident_all(k);
            }
            r = render_job(k, &trio.job[i].s, trio.job[i].seq, &trio.job[i].sync, &us);
            if (r) {
                trio.failed++;
                p->trio = 2;
                p->err = r;
            }
        }
        ReleaseSRWLockExclusive(&k->lock);
    }
    rkx_trio_sent(&trio.r);
}

/* Before anything that looks at a device's buffers. */
static void trio_flush(void)
{
    if (!trio.hot)
        return;
    AcquireSRWLockExclusive(&trio.lock);
    trio_send();
    ReleaseSRWLockExclusive(&trio.lock);
}

/*
 * A WAIT for job seq of k. One of the round being made ends it. An older one
 * leaves the round to whoever submits it, but for a caller that is going to
 * sleep, or that has polled for a while: it may be the one that submits.
 */
static void trio_wait_for(struct rkx_kmt *k, unsigned int slot, unsigned long long seq, int poll)
{
    unsigned int round = 0, n;
    unsigned long long now;

    if (!trio.hot)
        return;
    AcquireSRWLockExclusive(&trio.lock);
    AcquireSRWLockShared(&k->lock);
    if (k->pend[slot].seq == seq)
        round = k->pend[slot].round;
    ReleaseSRWLockShared(&k->lock);
    n = trio.r.n;
    now = now_us();
    if (rkx_trio_ends(&trio.r, round)) {
        if (n) {
            unsigned long long late = now - trio.job[n - 1].t_kept;

            trio.late++;
            trio.late_us += late;
            if (late > trio.late_max)
                trio.late_max = late;
        }
        trio_send();
        trio.rounds++;
        trio.split += trio.r.parts > 1;
        rkx_trio_waited(&trio.r);
        InterlockedExchange(&trio.hot, 0);
    } else {
        trio.old_waits++;
        if (n && !status_ready(k, slot, seq) && (!poll || now - trio.job[0].t_kept > 30))
            trio_send();
    }
    ReleaseSRWLockExclusive(&trio.lock);
}

/*
 * CHARSIU_MCDM_TRIO_ACCT: the packet that tells dxgkrnl how long core `core`'s
 * jobs ran (include/rknpu_mcdm.h rknpu_mcdm_acct), if one is due. From a WAIT
 * whose job still runs, when this thread has nothing else to do; `idle` 0 is
 * any other, and only when the packet is overdue. No lock held.
 */
static void trio_account(struct rkx_kmt *k, unsigned int core, int idle)
{
    unsigned long long now, t1;
    struct kmt_node *d;
    rknpu_mcdm_acct *cmd;
    KMT_RENDER rd;
    LONG st;
    int r;

    if (!k->acct || !k->said[core].jobs)
        return;
    now = now_us();
    if (now - k->said[core].t < (idle ? 1 : 2) * (unsigned long long)RKNPU_MCDM_ACCT_PERIOD_US)
        return;
    AcquireSRWLockExclusive(&k->lock);
    d = k->acct && k->said[core].jobs ? node_get(k, core, &r) : NULL;
    if (!d) {
        ReleaseSRWLockExclusive(&k->lock);
        return;
    }
    cmd = (rknpu_mcdm_acct *)d->cmd;
    memset(cmd, 0, sizeof(*cmd));
    cmd->magic = RKNPU_MCDM_ACCT_MAGIC;
    cmd->version = RKNPU_MCDM_TRIO_VERSION;
    cmd->core = core;
    memset(&rd, 0, sizeof(rd));
    rd.hContext = d->ctx;
    rd.CommandLength = sizeof(*cmd);
    rd.NewCommandBufferSize = d->cmd_size;
    rd.NewAllocationListSize = d->alist_size;
    rd.NewPatchLocationListSize = d->plist_size;
    st = kmt.Render(&rd);
    t1 = now_us();
    if (st >= 0) {
        if (rd.pNewCommandBuffer)
            d->cmd = (unsigned char *)rd.pNewCommandBuffer;
        if (rd.pNewAllocationList)
            d->alist = rd.pNewAllocationList;
        if (rd.pNewPatchLocationList)
            d->plist = rd.pNewPatchLocationList;
    } else {
        k->acct = 0;
        fprintf(stderr, "charsiu: rknpumcdm: the packet that shows the NPU's work in Task Manager was refused "
                "(0x%08lx): no more of them\n", (unsigned long)st);
    }
    k->said[core].t = now;
    k->said[core].jobs = 0;
    ReleaseSRWLockExclusive(&k->lock);
    InterlockedIncrement(&trio.accts);
    InterlockedExchangeAdd(&trio.acct_us, (LONG)(t1 - now));
}

/* MCDM_TRIO_WAIT: until the job has ended, or ms. 1 if it has. */
static int trio_sleep(struct rkx_kmt *k, unsigned int core, unsigned long long seq, unsigned int ms)
{
    rknpu_mcdm_trio_wait_in in;
    rknpu_mcdm_trio_wait_out out;
    unsigned int got = 0;

    in.seq = seq;
    in.core = core;
    in.timeout_ms = ms;
    out.ended = 0;
    if (kmt_ioctl1(k, IOCTL_RKNPU_MCDM_TRIO_WAIT, &in, sizeof(in), &out, sizeof(out), &got) || got < sizeof(out))
        return 0;
    return (int)out.ended;
}

static int r_submit(struct rkx_kmt *k, const void *in, unsigned int inlen, void *out, unsigned int outlen,
                    unsigned int *got)
{
    rknpu_submit_in s;
    rknpu_submit_out o;
    rknpu_submit_m7_in m7;
    rknpu_mcdm_sync_list sync;
    unsigned int slot, us = 0;
    unsigned long long seq, t_in = 0, esc = 0;
    int r = 0, small;

    if (inlen < sizeof(s) || outlen < sizeof(o))
        return -EINVAL;
    memcpy(&s, in, sizeof(s));
    /* unless the heaps are cached, RKNPU_SUBMIT_CLEAN's list has nothing
     * to clean (write-combined); crumbs and M7_PATH are the escape's */
    if (s.core >= k->cores || s.task_count == 0 || s.task_count > RKNPU_MAX_TASKS ||
        (s.flags & ~(RKNPU_SUBMIT_NO_CRUMBS | RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_CLEAN | RKNPU_SUBMIT_M7_PATH)))
        return -EINVAL;
    memset(&m7, 0, sizeof(m7));
    memcpy(&m7, in, inlen < sizeof(m7) ? inlen : sizeof(m7));
    sync.cleans = sync.invals = 0;
    if (!k->cached && !k->trio && rkx_mcdm_by_escape(&cfg, s.task_count))
        return esc_submit(k, in, inlen, out, outlen, got);

    small = k->trio && s.task_count <= cfg.trio_tasks;
    if (k->trio) {
        t_in = now_us();
        AcquireSRWLockExclusive(&trio.lock);
        esc = trio.us;
        /* a job that is not kept ends the round */
        if (!small || rkx_trio_first(&trio.r, s.core))
            trio_send();
        if (!small)
            ReleaseSRWLockExclusive(&trio.lock);
    }
    AcquireSRWLockExclusive(&k->lock);
    r = status_ensure(k);
    seq = k->seq + 1;
    if (!r && k->cached)
        r = job_sync(k, &m7, inlen, seq, &sync);
    if (r) {
        ReleaseSRWLockExclusive(&k->lock);
        if (small)
            ReleaseSRWLockExclusive(&trio.lock);
        return r;
    }
    k->seq = seq;
    slot = mcdm_status_slot(seq);
    /* a job 64 submissions old was never waited for: its record goes */
    memset(&k->pend[slot], 0, sizeof(k->pend[slot]));
    *(volatile unsigned long long *)(k->status_cpu + slot * sizeof(rknpu_mcdm_status)) = 0;
    if (small) {
        unsigned int i = trio.r.n;
        int whole;

        trio.job[i].k = k;
        trio.job[i].s = s;
        trio.job[i].seq = seq;
        trio.job[i].sync = sync;
        trio.job[i].t_kept = now_us();
        k->pend[slot].seq = seq;
        k->pend[slot].core = s.core;
        k->pend[slot].trio = 1;
        k->pend[slot].round = trio.r.no + 1;
        k->nouts = 0;
        whole = rkx_trio_keep(&trio.r, s.core);
        InterlockedExchange(&trio.hot, 1);
        ReleaseSRWLockExclusive(&k->lock);
        if (whole)
            trio_send();
        /* this SUBMIT's own failure is its answer, as without the round */
        AcquireSRWLockExclusive(&k->lock);
        if (k->pend[slot].seq == seq && k->pend[slot].err) {
            r = k->pend[slot].err;
            k->pend[slot].seq = 0;
        }
    } else {
        r = render_job(k, &s, seq, &sync, &us);
        if (!r)
            k->nouts = 0;
    }
    ReleaseSRWLockExclusive(&k->lock);
    if (small) {
        trio.own_us += now_us() - t_in - (trio.us - esc);
        ReleaseSRWLockExclusive(&trio.lock);
    }
    if (r)
        return r;

    memset(&o, 0, sizeof(o));
    o.seqno = seq;
    o.core = s.core;
    o.drv_us = us;              /* the D3DKMTRender call */
    memcpy(out, &o, sizeof(o));
    *got = sizeof(o);
    return 0;
}

/*
 * M3, CHARSIU_MCDM_SIGNAL=lazy: the fence signal for a job that went
 * without one, at the WAIT that has to sleep for it. The signal is queued
 * on the job's context behind everything rendered there, so it passes once
 * the job is done. Its value, or 0 if there is none (WAIT then polls).
 */
static UINT64 signal_now(struct rkx_kmt *k, unsigned int slot, unsigned long long seq)
{
    struct kmt_node *d;
    KMT_SIGNALFROMGPU sg;
    UINT64 val = 0;
    unsigned long long t = now_us();
    LONG st;

    AcquireSRWLockExclusive(&k->lock);
    if (k->pend[slot].seq != seq) {
        ReleaseSRWLockExclusive(&k->lock);
        return 0;
    }
    if (k->pend[slot].fence) {
        val = k->pend[slot].fence;      /* another WAIT asked first */
        ReleaseSRWLockExclusive(&k->lock);
        return val;
    }
    d = &k->node[k->pend[slot].core];
    if (d->ctx && !d->no_signal && d->fence) {
        val = d->fence_value + 1;
        memset(&sg, 0, sizeof(sg));
        sg.hContext = d->ctx;
        sg.ObjectCount = 1;
        sg.ObjectHandleArray = &d->fence;
        sg.u.MonitoredFenceValueArray = &val;
        st = kmt.SignalSynchronizationObjectFromGpu(&sg);
        if (st < 0) {
            fprintf(stderr, "charsiu: rknpumcdm: D3DKMTSignalSynchronizationObjectFromGpu 0x%08lx: WAIT polls\n",
                    (unsigned long)st);
            d->no_signal = 1;
            val = 0;
        } else {
            d->fence_value = val;
            k->pend[slot].fence = val;
            k->signals++;
            k->signal_us += now_us() - t;
        }
    }
    ReleaseSRWLockExclusive(&k->lock);
    return val;
}

static int r_wait(struct rkx_kmt *k, const void *in, unsigned int inlen, void *out, unsigned int outlen,
                  unsigned int *got)
{
    rknpu_wait_in w;
    rknpu_wait_out o;
    rknpu_mcdm_status rec;
    struct rkx_pend p;
    struct kmt_node *d;
    unsigned int slot, ms, spin_us, swept = 0, norec = 0;
    unsigned long long t0 = now_us(), el;
    int done, slept = 0, timedout = 0, ended = 0, bad;

    if (inlen < sizeof(w) || outlen < sizeof(o))
        return -EINVAL;
    memcpy(&w, in, sizeof(w));
    if (w.seqno & RKX_MCDM_ESC_SEQ)
        return esc_wait(k, in, inlen, out, outlen, got);
    slot = mcdm_status_slot(w.seqno);
    if (k->trio)
        trio_wait_for(k, slot, w.seqno, (w.flags & RKNPU_WAIT_POLL) != 0);
    AcquireSRWLockShared(&k->lock);
    p = k->pend[slot];
    ReleaseSRWLockShared(&k->lock);
    if (p.err && p.seq == w.seqno) {
        /* it was kept for its round and then could not be started */
        AcquireSRWLockExclusive(&k->lock);
        if (k->pend[slot].seq == w.seqno)
            k->pend[slot].seq = 0;
        ReleaseSRWLockExclusive(&k->lock);
        return p.err;
    }
    memset(&o, 0, sizeof(o));
    o.seqno = w.seqno;
    if (w.seqno == 0 || p.seq != w.seqno || !k->status_cpu) {
        o.result = RKNPU_JOB_UNKNOWN;
        if (cfg.rewait && k->status_cpu) {
            /* M3b: a job already seen finished (a POLL took it): its record
             * is still in its slot unless a newer job has the slot */
            AcquireSRWLockShared(&k->lock);
            memcpy(&rec, (const void *)(k->status_cpu + slot * sizeof(rknpu_mcdm_status)), sizeof(rec));
            MemoryBarrier();
            if (rkx_mcdm_rewait_ok(rec.seq, w.seqno, k->seq, MCDM_STATUS_SLOTS) &&
                *(volatile unsigned long long *)(k->status_cpu + slot * sizeof(rknpu_mcdm_status)) == w.seqno) {
                rknpu_mcdm_status_to_wait(&rec, &o);
                o.seqno = w.seqno;
                k->rewaits++;
            }
            ReleaseSRWLockShared(&k->lock);
        }
        if (o.result == RKNPU_JOB_UNKNOWN)
            k->unknown++;
        goto out;
    }
    d = &k->node[p.core];
    done = status_ready(k, slot, w.seqno);
    /* the first look at it, POLLs too: over already, and it is the caller that came late */
    if (p.trio && !p.looked) {
        AcquireSRWLockExclusive(&k->lock);
        if (k->pend[slot].seq == w.seqno)
            k->pend[slot].looked = p.looked = done ? 2 : 1;
        ReleaseSRWLockExclusive(&k->lock);
    }
    if (p.trio && k->acct) {
        trio_account(k, p.core, !done);
        done = status_ready(k, slot, w.seqno);
    }
    if (!done && (w.flags & RKNPU_WAIT_POLL)) {
        o.core = p.core;
        o.result = RKNPU_JOB_RUNNING;
        goto out;
    }
    ms = w.timeout_ms ? w.timeout_ms : RKNPU_WAIT_DEFAULT_MS;
    if (ms > RKNPU_WAIT_MAX_MS)
        ms = RKNPU_WAIT_MAX_MS;
    /* a short spin on the status (M3: auto, about the recent job time),
     * then sleep on the fence */
    spin_us = rkx_mcdm_spin(cfg.spin_us, k->recent_us);
    while (!done && now_us() - t0 < (unsigned long long)spin_us) {
        YieldProcessor();
        done = status_ready(k, slot, w.seqno);
    }
    if (done)
        k->spun++;
    if (!done && p.trio) {
        el = (now_us() - t0) / 1000;
        slept = 1;
        ended = trio_sleep(k, p.core, w.seqno, el < ms ? (unsigned int)(ms - el) : 0);
        timedout = !ended;
    }
    if (!done && !p.trio && !p.fence && !d->no_signal)
        p.fence = signal_now(k, slot, w.seqno);
    if (!done && p.fence && d->fence_cpu && *d->fence_cpu < p.fence && d->event) {
        KMT_WAITFROMCPU wf;
        LONG st;

        memset(&wf, 0, sizeof(wf));
        wf.hDevice = k->device;
        wf.ObjectCount = 1;
        wf.ObjectHandleArray = &d->fence;
        wf.FenceValueArray = &p.fence;
        wf.hAsyncEvent = d->event;
        st = kmt.WaitForSynchronizationObjectFromCpu(&wf);
        if (st >= 0) {
            el = (now_us() - t0) / 1000;
            slept = 1;
            if (WaitForSingleObject(d->event, el < ms ? (DWORD)(ms - el) : 0) == WAIT_TIMEOUT)
                timedout = 1;
        }
    }
    /* the fence passed (or there is none): the status follows the job's
     * completion, so it is there or about to be */
    for (;;) {
        done = status_ready(k, slot, w.seqno);
        el = now_us() - t0;
        if (done || ended || el > (unsigned long long)ms * 1000)
            break;
        if (p.fence && d->fence_cpu && *d->fence_cpu >= p.fence && el > 2000 + (unsigned long long)spin_us)
            break;      /* fence passed 2 ms ago and still no status: there will be none */
        if (el > 1000)
            Sleep(0);
        else
            YieldProcessor();
    }
    o.core = p.core;
    /* seq was seen first; the fields the driver wrote before it, after */
    MemoryBarrier();
    memcpy(&rec, (const void *)(k->status_cpu + slot * sizeof(rknpu_mcdm_status)), sizeof(rec));
    switch (rkx_mcdm_wait_outcome(rec.seq, w.seqno, d->fence_cpu ? *d->fence_cpu : 0, p.fence, timedout)) {
    case RKX_WAIT_DONE:
        rknpu_mcdm_status_to_wait(&rec, &o);
        if (p.trio) {
            AcquireSRWLockExclusive(&trio.lock);
            el = now_us() - p.t0;
            rkx_mcdm_stage_add(&trio.stages, &rec, p.render_us, el);
            el = el > rec.hw_us ? el - rec.hw_us : 0;
            trio.unseen += el > 500;
            trio.unseen_first += el > 500 && p.looked == 2;
            trio.unseen_slept += el > 500 && p.looked != 2 && slept;
            if (el > trio.unseen_max)
                trio.unseen_max = el;
            trio.slept += (unsigned int)slept;
            ReleaseSRWLockExclusive(&trio.lock);
        } else {
            rkx_mcdm_stage_add(&k->stages, &rec, p.render_us, now_us() - p.t0);
        }
        k->recent_us = rkx_mcdm_ewma(k->recent_us, now_us() - p.t0);
        break;
    case RKX_WAIT_NORECORD:
        /* finished (the fence says so) with no status: the driver could not
         * write it; the job ran, its result is unknown here */
        if (!k->norecord++)
            fprintf(stderr, "charsiu: rknpumcdm: job %llu finished without its status record\n", w.seqno);
        o.result = RKNPU_JOB_DONE;
        break;
    default:
        k->timeouts++;
        o.result = RKNPU_JOB_TIMEOUT;
        break;
    }
    if (slept)
        o.m7_flags |= RKNPU_WAIT_OUT_SLEPT, k->slept++;
    if ((w.flags & RKNPU_WAIT_PREP) && !k->cached)
        o.m7_flags |= RKNPU_WAIT_OUT_PREPPED;   /* write-combined: nothing to invalidate */
    o.wait_us = (unsigned int)(now_us() - t0);
    k->waits++;
    k->wait_us += o.wait_us;
    AcquireSRWLockExclusive(&k->lock);
    /* with its record there a job that timed out is over too (the driver
     * stopped it); kept, the next job's WAIT would report it again */
    if (o.result != RKNPU_JOB_TIMEOUT || rec.seq == w.seqno) {
        /* M3: the older jobs of this core that were never waited for are
         * done too; the first of them that failed is this WAIT's answer */
        bad = rkx_mcdm_sweep(k->pend, (const rknpu_mcdm_status *)k->status_cpu, MCDM_STATUS_SLOTS, p.core,
                             w.seqno, &swept, &norec);
        k->swept += swept;
        k->norecord += norec;
        if (bad >= 0) {
            memcpy(&rec, (const void *)(k->status_cpu + (unsigned int)bad * sizeof(rknpu_mcdm_status)),
                   sizeof(rec));
            if (o.result == RKNPU_JOB_DONE) {
                unsigned int wait_us = o.wait_us, flags = o.m7_flags;

                rknpu_mcdm_status_to_wait(&rec, &o);
                o.wait_us = wait_us;
                o.m7_flags = flags;
            }
            k->swept_failed++;
        }
        if (k->pend[slot].seq == w.seqno)
            k->pend[slot].seq = 0;
        /* its record is there, so the driver has done its invalidation */
        if (o.result == RKNPU_JOB_DONE && *(volatile unsigned long long *)(k->status_cpu + slot *
            sizeof(rknpu_mcdm_status)) == w.seqno && w.seqno > k->done_seq)
            k->done_seq = w.seqno;
    }
    ReleaseSRWLockExclusive(&k->lock);
out:
    if ((w.flags & RKNPU_WAIT_PREP) && k->cached && inlen >= sizeof(rknpu_wait_m7_in) &&
        o.result == RKNPU_JOB_DONE) {
        rknpu_wait_m7_in w7;

        memcpy(&w7, in, sizeof(w7));
        if (bo_prep(k, w7.prep_handle) == 0)
            o.m7_flags |= RKNPU_WAIT_OUT_PREPPED;   /* else the device layer asks, and says so */
    }
    memcpy(out, &o, sizeof(o));
    *got = sizeof(o);
    return 0;
}

/* The Render path's IOCTLs; anything it does not take goes by escape. */
static int render_ioctl(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                        void *out, unsigned int outlen, unsigned int *got)
{
    unsigned int h = 0;
    int r;

    *got = 0;
    if (in && inlen >= sizeof(unsigned int))
        memcpy(&h, in, sizeof(h));
    switch (code) {
    case IOCTL_RKNPU_GET_INFO:
        r = kmt_ioctl1(k, code, in, inlen, out, outlen, got);
        /* write-combined heaps: device_rknpu.c then does no PREP/FINI */
        if (!r && *got >= offsetof(rknpu_info, bo_cached) + sizeof(unsigned int))
            ((rknpu_info *)out)->bo_cached = k->cached ? 1 : 0;
        /* buffers come from the heaps here, at most RKX_MCDM_BO_MAX (r_create_bo):
         * a buffer over MCDM_HEAP_CHUNK is a heap of its own, as large as the
         * driver takes one (Qwen3-0.6B's int8 output.weight is 148 MiB) */
        if (!r && *got >= offsetof(rknpu_info, bo_max_kib) + sizeof(unsigned int))
            ((rknpu_info *)out)->bo_max_kib = RKX_MCDM_BO_MAX >> 10;
        return r;
    case IOCTL_RKNPU_CREATE_BO:
        return r_create_bo(k, in, inlen, out, outlen, got);
    case IOCTL_RKNPU_SUBMIT:
        return r_submit(k, in, inlen, out, outlen, got);
    case IOCTL_RKNPU_WAIT:
        return r_wait(k, in, inlen, out, outlen, got);
    case IOCTL_RKNPU_FREE_BO:
        if (k->trio)
            trio_flush();
        if (h >= MCDM_BO_HANDLE_BASE) {
            AcquireSRWLockExclusive(&k->lock);
            r = mcdm_free(&k->heap, h);
            ReleaseSRWLockExclusive(&k->lock);
            return r == -ENOENT ? -EINVAL : r;
        }
        break;
    case IOCTL_RKNPU_MAP_BO:
        if (h >= MCDM_BO_HANDLE_BASE) {
            rknpu_map_bo m;
            unsigned char *cpu = NULL;

            if (inlen < sizeof(m) || outlen < sizeof(m))
                return -EINVAL;
            memcpy(&m, in, sizeof(m));
            AcquireSRWLockShared(&k->lock);
            r = r_bo(k, h, &cpu) ? 0 : -EINVAL;
            ReleaseSRWLockShared(&k->lock);
            if (r)
                return r;
            m.user_va = (unsigned long long)(ULONG_PTR)cpu;
            memcpy(out, &m, sizeof(m));
            *got = sizeof(m);
            return 0;
        }
        break;
    case IOCTL_RKNPU_UNMAP_BO:
    case IOCTL_RKNPU_PREP_BO:
    case IOCTL_RKNPU_FINI_BO:
        if (k->trio)
            trio_flush();
        if (h >= MCDM_BO_HANDLE_BASE) {
            AcquireSRWLockShared(&k->lock);
            r = r_bo(k, h, NULL) ? 0 : -EINVAL;
            ReleaseSRWLockShared(&k->lock);
            if (!r && k->cached && code == IOCTL_RKNPU_PREP_BO)
                return bo_prep(k, h);
            if (!r && k->cached && code == IOCTL_RKNPU_FINI_BO) {
                unsigned int npu;
                struct mcdm_bo *b, copy;

                AcquireSRWLockShared(&k->lock);
                b = mcdm_find(&k->heap, h);
                if (b) {
                    copy = *b;
                    npu = k->heap.heaps[b->chunk].npu + (unsigned int)b->off;
                }
                ReleaseSRWLockShared(&k->lock);
                return b ? kmt_sync(k, npu, copy.size, RKNPU_MCDM_SYNC_CLEAN, NULL) : -EINVAL;
            }
            if (!r)
                rkx_wmb();
            return r;
        }
        break;
    case IOCTL_RKNPU_WRITE_BO:
    case IOCTL_RKNPU_READ_BO:
        if (k->trio)
            trio_flush();
        if (h >= MCDM_BO_HANDLE_BASE && inlen >= sizeof(rknpu_bo_io))
            return r_bo_io(k, code, in, inlen, out, outlen, got);
        break;
    default:
        break;
    }
    return kmt_escape_ioctl(k, code, in, inlen, out, outlen, got);
}

/* ------------------------------------------------------- open, close */

static void cached_said(const char *why)
{
    static LONG said;

    if (InterlockedIncrement(&said) == 1)
        fprintf(stderr, "charsiu: rknpumcdm: %s: write-combined heaps\n", why);
}

/* M1 on this device, if the driver and Windows have it. 0, or why not. */
static const char *render_init(struct rkx_kmt *k)
{
    rknpu_mcdm_info mi;
    rknpu_info info;
    const char *cached;
    KMT_CREATEPAGINGQUEUE pq;
    unsigned int got = 0;
    LONG st;

    if (!kmt.render_ok)
        return "this Windows lacks a D3DKMT thunk the Render path needs";
    if (kmt_ioctl1(k, IOCTL_RKNPU_MCDM_INFO, NULL, 0, &mi, sizeof(mi), &got) || got < RKNPU_MCDM_INFO_V1_SIZE)
        return "the driver is M0 (no MCDM_INFO)";
    if (mi.version < RKNPU_MCDM_VERSION || !(mi.caps & RKNPU_MCDM_CAP_RENDER))
        return "the driver offers no Render path (bypass mode, M6Iommu = 0?)";
    if (mi.job_size != sizeof(rknpu_mcdm_job) || mi.status_size != sizeof(rknpu_mcdm_status))
        return "the driver's job layout is not this charsiu's";
    memset(&pq, 0, sizeof(pq));
    pq.hDevice = k->device;
    pq.Priority = 0;
    st = kmt.CreatePagingQueue(&pq);
    if (st < 0 || !pq.FenceValueCPUVirtualAddress)
        return "D3DKMTCreatePagingQueue failed";
    k->pq = pq.hPagingQueue;
    k->pq_sync = pq.hSyncObject;
    k->pq_fence = (volatile UINT64 *)pq.FenceValueCPUVirtualAddress;
    k->cores = mi.cores < RKNPU_NUM_CORES ? mi.cores : RKNPU_NUM_CORES;
    memset(&info, 0, sizeof(info));
    if (kmt_ioctl1(k, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got))
        info.soc = 0;
    /* read for every device, so that npu_cache_test has both kinds at once */
    cached = getenv("CHARSIU_MCDM_CACHED");
    k->cached = rkx_mcdm_cached_of(cached, &cfg, mi.caps, info.soc);
    if (cached && *cached && strcmp(cached, "0") && !k->cached)
        cached_said("CHARSIU_MCDM_CACHED is set, but the driver has no cached heaps");
    mcdm_heap_init(&k->heap, RKNPU_BO_MAX_TOTAL_IOMMU, kmt_grow, kmt_drop, k);
    if (k->cached && status_ensure(k)) {
        cached_said(k->check_failed ? "the driver and this process do not see each other's writes to a cached heap" :
                    "a cached heap could not be made");
        mcdm_heap_fini(&k->heap);
        k->status_bo = 0;
        k->status_cpu = NULL;
        k->cached = 0;
        mcdm_heap_init(&k->heap, RKNPU_BO_MAX_TOTAL_IOMMU, kmt_grow, kmt_drop, k);
    }
    /* the first heap and the status ring now: if VidMm, Lock2 or the
     * driver refuse a heap, this device stays on the escape path */
    if (status_ensure(k)) {
        KMT_DESTROYPAGINGQUEUE dq = { k->pq };

        mcdm_heap_fini(&k->heap);
        (void)kmt.DestroyPagingQueue(&dq);
        k->pq = 0;
        k->status_bo = 0;
        k->status_cpu = NULL;
        return "the first heap could not be made (CreateAllocation2, MakeResident, Lock2 or MCDM_ALLOC)";
    }
    if (cfg.trio_tasks) {
        static LONG said;
        rknpu_mcdm_trio_info ti;

        if (cfg.queue == 1 && (mi.caps & RKNPU_MCDM_CAP_TRIO) &&
            !kmt_ioctl1(k, IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti), &got) && got >= RKNPU_MCDM_TRIO_INFO_V1_SIZE &&
            ti.version == RKNPU_MCDM_TRIO_VERSION) {
            k->trio = ti.device;
            k->acct = cfg.acct && (mi.caps & RKNPU_MCDM_CAP_ACCT);
        } else if (cfg.trio_asked && InterlockedIncrement(&said) == 1)
            fprintf(stderr, "charsiu: rknpumcdm: CHARSIU_MCDM_TRIO is set, but %s: every job is rendered\n",
                    cfg.queue != 1 ? "CHARSIU_MCDM_QUEUE is above 1" : "the driver does not have it, or NpuTrio is 0");
    }
    if (cfg.chain) {
        static LONG said_chain;

        if ((mi.caps & RKNPU_MCDM_CAP_CHAIN) && !cfg.escape_tasks)
            k->chain = cfg.chain;
        else if (cfg.chain_asked && InterlockedIncrement(&said_chain) == 1)
            fprintf(stderr, "charsiu: rknpumcdm: CHARSIU_MCDM_CHAIN is set, but %s: one start a task\n",
                    cfg.escape_tasks ? "CHARSIU_MCDM_ESCAPE_TASKS is too" : "the driver does not have it, or NpuChain is 0");
    }
    k->render = 1;
    return NULL;
}

struct rkx_kmt *rkx_kmt_open(int *err, int quiet, int render)
{
    KMT_OPENADAPTERFROMLUID o;
    KMT_CREATEDEVICE cd;
    KMT_CLOSEADAPTER ca;
    struct rkx_kmt *k;
    LUID luid;
    LONG st;

    (void)InitOnceExecuteOnce(&kmt_once, kmt_init, NULL, NULL);
    (void)InitOnceExecuteOnce(&cfg_once, cfg_init, NULL, NULL);
    if (!kmt.ok) {
        *err = -ENOSYS;
        if (!quiet)
            fprintf(stderr, "charsiu: this Windows has no D3DKMT thunks (win32u/gdi32), so no MCDM NPU\n");
        return NULL;
    }
    *err = find_npu(&luid);
    if (*err) {
        if (!quiet)
            fprintf(stderr, "charsiu: no rknpumcdm adapter answers RKNPU_ESCAPE_PING (tried "
                    "D3DKMTEnumAdapters3 with compute-only adapters, DXCore's NPU and compute "
                    "accelerator adapters, then D3DKMTEnumAdapters2): is rknpumcdm.sys installed "
                    "and started? (npumcdmtest.exe shows what each method finds)\n");
        return NULL;
    }
    memset(&o, 0, sizeof(o));
    o.AdapterLuid = luid;
    st = kmt.OpenAdapterFromLuid(&o);
    if (st < 0) {
        *err = err_of(st);
        if (!quiet)
            fprintf(stderr, "charsiu: D3DKMTOpenAdapterFromLuid 0x%08lx\n", (unsigned long)st);
        return NULL;
    }
    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = o.hAdapter;
    st = kmt.CreateDevice(&cd);
    if (rkx_mcdm_other_process((unsigned int)st)) {
        /* M3: dxgkrnl admits one process at a time to this adapter
         * (physical addressing). As charsiu's NPU lock on Linux: say so and
         * wait for it, or with CHARSIU_NPU_WAIT=0 give up at once */
        static LONG said_busy;
        const char *e = getenv("CHARSIU_NPU_WAIT");
        int wait = !(e && !strcmp(e, "0"));

        if (InterlockedIncrement(&said_busy) == 1)
            fprintf(stderr, "charsiu: the NPU is in use by another process: rknpumcdm (MCDM, physical "
                    "addressing) lets one process use the NPU at a time%s\n",
                    wait ? "; waiting for it to finish (Ctrl-C to give up; CHARSIU_NPU_WAIT=0 does not wait)" :
                           " (CHARSIU_NPU_WAIT=0: not waiting)");
        while (wait && rkx_mcdm_other_process((unsigned int)st)) {
            Sleep(250);
            memset(&cd, 0, sizeof(cd));
            cd.u.hAdapter = o.hAdapter;
            st = kmt.CreateDevice(&cd);
            if (st >= 0 && InterlockedIncrement(&said_busy) == 2)
                fprintf(stderr, "charsiu: the NPU is free; going on\n");
        }
        if (st < 0 && rkx_mcdm_other_process((unsigned int)st)) {
            ca.hAdapter = o.hAdapter;
            (void)kmt.CloseAdapter(&ca);
            *err = -EBUSY;
            return NULL;
        }
    }
    if (st < 0) {
        ca.hAdapter = o.hAdapter;
        (void)kmt.CloseAdapter(&ca);
        *err = -EIO;
        if (!quiet)
            fprintf(stderr, "charsiu: D3DKMTCreateDevice on the NPU adapter 0x%08lx\n", (unsigned long)st);
        return NULL;
    }
    k = calloc(1, sizeof(*k));
    if (!k) {
        KMT_DESTROYDEVICE dd = { cd.hDevice };

        (void)kmt.DestroyDevice(&dd);
        ca.hAdapter = o.hAdapter;
        (void)kmt.CloseAdapter(&ca);
        *err = -ENOMEM;
        return NULL;
    }
    k->adapter = o.hAdapter;
    k->device = cd.hDevice;
    InitializeSRWLock(&k->lock);
    if (render) {
        static int said;
        const char *why = render_init(k);

        if (why && !said++)
            fprintf(stderr, "charsiu: rknpumcdm: jobs go by escape, not D3DKMTRender: %s\n", why);
        else if (!why && stats_on() && !said++) {
            char sp[24] = "auto";

            if (cfg.spin_us != RKX_MCDM_SPIN_AUTO)
                snprintf(sp, sizeof(sp), "%u us", cfg.spin_us);
            fprintf(stderr, "charsiu: rknpumcdm: jobs go through D3DKMTRender (M1); M3: queue %u a device, "
                    "signal %s, spin %s, allocation list %s, jobs of at most %u tasks by escape, heaps %s\n", cfg.queue,
                    cfg.lazy_signal ? "lazy" : "always", sp, cfg.alist_status && !k->cached ? "status heap" : "every heap",
                    k->cached ? 0 : cfg.escape_tasks, k->cached == 2 ? "cached, outputs NOT invalidated (a test)" :
                    k->cached ? "cached" : "write-combined");
        }
    }
    return k;
}

/* Once a process: what the driver linked, since it started. */
static void chain_say(struct rkx_kmt *k)
{
    static LONG said;
    rknpu_mcdm_trio_info ti;
    unsigned int got = 0;

    if (!kmt_ioctl1(k, IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti), &got) && got >= sizeof(ti) &&
        ti.chains + ti.chain_not != 0 && InterlockedIncrement(&said) == 1)
        fprintf(stderr, "charsiu: rknpumcdm chains (CHARSIU_MCDM_CHAIN, at most %u tasks), since the driver started: %u "
                "chains, %u tasks linked behind another; %u jobs not linked (another tail); %u interrupts before a "
                "chain's end, PC_TASK_STATUS 0x%x at the last; %u jobs stopped inside a chain, PC_TASK_STATUS 0x%x and raw "
                "status 0x%x at the last\n", k->chain, ti.chains, ti.chain_links, ti.chain_not, ti.chain_early,
                ti.chain_status, ti.chain_stops, ti.chain_stop_task, ti.chain_stop_raw);
}

/* Once, when the process's first device goes: trio.* is the process's. */
static void trio_say(void)
{
    const struct rkx_mcdm_stages *s = &trio.stages;
    double n = s->jobs ? (double)s->jobs : 1.0;

    fprintf(stderr, "charsiu: rknpumcdm trio (CHARSIU_MCDM_TRIO, jobs of at most %u tasks): %llu jobs in %llu escapes, "
            "%llu of them with three started; %.1f us an escape (driver %.1f); a job was kept %.1f us for its round; "
            "rendered instead: %llu busy, %llu refused, %llu failed then too\n",
            cfg.trio_tasks, trio.jobs, trio.sends, trio.whole, (double)trio.us / trio.sends,
            (double)trio.drv_us / trio.sends, (double)trio.kept_us / trio.jobs, trio.busy, trio.refused, trio.failed);
    fprintf(stderr, "charsiu: rknpumcdm trio rounds: %llu; %llu sent only by the wait for them (%.1f us after their last "
            "SUBMIT, at most %llu), %llu in more than one escape, %llu waits for older jobs; %llu escapes over 200 us "
            "(%llu of them mostly in the driver; at most %llu), %llu jobs seen over 500 us after the NPU's own time (at most %llu), %llu of them "
            "over when first looked at, %llu waited for asleep; %d accounting packets, %.1f us each\n", trio.rounds, trio.late,
            trio.late ? (double)trio.late_us / trio.late : 0.0, trio.late_max, trio.split, trio.old_waits, trio.slow,
            trio.slow_drv, trio.slow_max, trio.unseen, trio.unseen_max, trio.unseen_first, trio.unseen_slept, (int)trio.accts,
            trio.accts ? (double)trio.acct_us / trio.accts : 0.0);
    if (trio.phased) {
        double p = 1000.0 * (double)trio.phased, drv = 0;
        unsigned int i;

        for (i = 0; i <= RKNPU_TP_REST; i++)
            drv += (double)trio.phase_ns[i] / p;
        fprintf(stderr, "charsiu: rknpumcdm trio escape, us each: to the driver and back %.1f; guards %.1f, streams copied "
                "%.1f, checked %.1f, written %.1f, inputs cleaned %.1f, started %.1f, the rest %.1f; this process's part "
                "of the round's SUBMITs %.1f\n", (double)trio.us / trio.sends - drv,
                trio.phase_ns[RKNPU_TP_GUARD] / p, trio.phase_ns[RKNPU_TP_COPY] / p, trio.phase_ns[RKNPU_TP_CHECK] / p,
                trio.phase_ns[RKNPU_TP_WRITE] / p, trio.phase_ns[RKNPU_TP_CLEAN] / p, trio.phase_ns[RKNPU_TP_START] / p,
                trio.phase_ns[RKNPU_TP_REST] / p, (double)trio.own_us / trio.sends);
    }
    if (s->jobs)
        fprintf(stderr, "charsiu: rknpumcdm trio stages: %llu jobs, us a job: checks and copy %.1f, NPU %.1f, escape to "
                "seen %.1f, of it overhead %.1f; %llu slept\n", s->jobs,
                s->staged ? (double)s->drv_render / s->staged : 0.0, s->hw / n, s->total / n,
                ((double)s->total - (double)s->hw) / n, trio.slept);
}

void rkx_kmt_close(struct rkx_kmt *k)
{
    KMT_DESTROYDEVICE dd;
    KMT_CLOSEADAPTER ca;
    unsigned int n;

    if (!k)
        return;
    if (k->trio) {
        static LONG said;

        trio_flush();
        /* a packet that still lasts would hold up the contexts' end */
        if (k->acct) {
            unsigned int got = 0;

            (void)kmt_ioctl1(k, IOCTL_RKNPU_MCDM_ACCT_END, NULL, 0, NULL, 0, &got);
        }
        if (stats_on() && trio.sends && InterlockedIncrement(&said) == 1)
            trio_say();
    }
    if (k->chain && stats_on())
        chain_say(k);
    if (k->render) {
        if (stats_on())
            fprintf(stderr, "charsiu: rknpumcdm render: %llu jobs, Render %.1f us, signal %.1f us; %llu waits "
                    "%.1f us (%llu on the spin, %llu slept, %llu timed out, %llu without status); %llu heaps "
                    "made, %.0f MiB at most, %llu retried after MakeResident; %llu WAITs again for a finished "
                    "job (%llu answered from its status, %llu UNKNOWN; CHARSIU_MCDM_REWAIT=%d)\n",
                    k->renders, k->renders ? (double)k->render_us / k->renders : 0.0,
                    k->renders ? (double)k->signal_us / k->renders : 0.0, k->waits,
                    k->waits ? (double)k->wait_us / k->waits : 0.0, k->spun, k->slept, k->timeouts,
                    k->norecord, k->heaps_made, (double)k->heap.total / 1048576.0, k->retries,
                    k->rewaits + k->unknown, k->rewaits, k->unknown, cfg.rewait);
        if (stats_on() && k->cached && k->renders)
            fprintf(stderr, "charsiu: rknpumcdm cached heaps: %.1f cleans and %.1f invalidations a job (%.1f KiB "
                    "invalidated at its end); %llu PREPs with nothing left to do; %llu syncs by escape, %.1f us each\n",
                    (double)k->clean_ranges / k->renders, (double)k->inval_ranges / k->renders,
                    (double)k->inval_bytes / 1024.0 / k->renders, k->preps_free, k->syncs,
                    k->syncs ? (double)k->sync_us / k->syncs : 0.0);
        if (stats_on() && k->stages.jobs) {
            const struct rkx_mcdm_stages *s = &k->stages;
            double n = (double)s->jobs, ns = s->staged ? (double)s->staged : 1.0;
            unsigned int b;

            /* M3: where a job's time goes, us a job (xport_d3dkmt.h) */
            fprintf(stderr, "charsiu: rknpumcdm stages: %llu jobs, us a job: Render call %.1f (driver %.1f), "
                    "Render to SubmitCommand %.1f, queued %.1f, NPU %.1f, the rest %.1f; Render to seen %.1f, "
                    "of it overhead %.1f; %llu signals, %llu older jobs released by a later WAIT (%llu failed), "
                    "deepest %llu\n",
                    s->jobs, s->render_call / n, s->drv_render / ns, s->sched / ns, s->queue / n, s->hw / n,
                    rkx_mcdm_stage_rest(s), s->total / n, (s->total - s->hw) / n, k->signals, k->swept,
                    k->swept_failed, k->deepest);
            fprintf(stderr, "charsiu: rknpumcdm stages by tasks a job (jobs, NPU us, overhead us):");
            for (b = 0; b < RKX_MCDM_BUCKETS; b++) {
                static const char *const nm[RKX_MCDM_BUCKETS] = { "1", "2-4", "5-16", "17-64" };

                if (s->bjobs[b])
                    fprintf(stderr, " %s: %llu, %.1f, %.1f;", nm[b], s->bjobs[b], (double)s->bhw[b] / s->bjobs[b],
                            (double)(s->btotal[b] - s->bhw[b]) / s->bjobs[b]);
            }
            fprintf(stderr, "\n");
        }
        if (stats_on() && k->esc_jobs)
            fprintf(stderr, "charsiu: rknpumcdm escaped jobs (CHARSIU_MCDM_ESCAPE_TASKS=%u): %llu, SUBMIT %.1f us, "
                    "WAIT %.1f us, NPU %.1f us a job; %llu busy answers\n", cfg.escape_tasks,
                    k->esc_jobs, (double)k->esc_sub_us / k->esc_jobs,
                    k->esc_waits ? (double)k->esc_wait_us / k->esc_waits : 0.0,
                    k->esc_waits ? (double)k->esc_hw_us / k->esc_waits : 0.0,
                    k->esc_busy);
        for (n = 0; n < RKNPU_NUM_CORES; n++)
            node_free(k, &k->node[n]);
        mcdm_heap_fini(&k->heap);
        if (k->pq) {
            KMT_DESTROYPAGINGQUEUE dq = { k->pq };

            (void)kmt.DestroyPagingQueue(&dq);
        }
    }
    dd.hDevice = k->device;
    (void)kmt.DestroyDevice(&dd);
    ca.hAdapter = k->adapter;
    (void)kmt.CloseAdapter(&ca);
    free(k);
}

int rkx_kmt_ioctl(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                  void *out, unsigned int outlen, unsigned int *got)
{
    if (k->render)
        return render_ioctl(k, code, in, inlen, out, outlen, got);
    return kmt_escape_ioctl(k, code, in, inlen, out, outlen, got);
}

int rkx_kmt_render(const struct rkx_kmt *k)
{
    return k && k->render;
}

void rkx_kmt_note_outs(struct rkx_kmt *k, const unsigned int *h, unsigned int n)
{
    if (!k->render || !k->cached)
        return;
    if (n > sizeof(k->outs) / sizeof(k->outs[0]))
        n = sizeof(k->outs) / sizeof(k->outs[0]);
    AcquireSRWLockExclusive(&k->lock);
    memcpy(k->outs, h, n * sizeof(h[0]));
    k->nouts = n;
    ReleaseSRWLockExclusive(&k->lock);
}

unsigned int rkx_kmt_chain(const struct rkx_kmt *k)
{
    return k && k->render ? k->chain : 0;
}

unsigned int rkx_kmt_queue_depth(const struct rkx_kmt *k)
{
    return k && k->render ? cfg.queue : 1;
}
