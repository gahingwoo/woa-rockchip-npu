/*
 * triotest.c - rknpumcdm.sys's own job paths (drivers/rknpumcdm's command.c,
 *              escape.c and trio.c, over drivers/rknpu's m3.c, iommu.c and
 *              hw.c) on the made-up NPU of drvsim.h, with a stand-in for
 *              dxgkrnl and VidMm
 *
 * What is looked at is IOCTL_RKNPU_MCDM_TRIO (include/rknpu_mcdm.h), jobs that
 * dxgkrnl does not know: beside dxgkrnl's jobs, its preemptions and resets,
 * while VidMm takes heaps back, over a sleep, and when a process ends. Every
 * job computes: a task copies 256 bytes with a change, from memory to memory,
 * while the CPU sees cached heaps through caches the NPU does not snoop. So a
 * missed clean or invalidation is a wrong result here, as on the board.
 *
 * The NPU keeps drvsim.h's counts (a job on a core that wants a reset, with
 * the IOMMU off, into pages that Windows has back), and no dirty line may be
 * left over pages that go. The driver's threads run, one at a time.
 *
 *   triotest               every case, then many random steps
 *   triotest SEED STEPS    the random ones from another seed, and more of them
 *
 * What it cannot show: what dxgkrnl really does, and two processors in the
 * driver at once except where a case puts one between two steps of another.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define SIM_TRIO
#include "../../drivers/rknpumcdm/rknpumcdm.h"
#include <acpiioct.h>
#include "drvsim.h"

/* ---- the driver's threads: one runs at a time ------------------------------ */

struct test_thread {
    KEVENT Ended;               /* first: the driver waits on the thread */
    pthread_t T;
    KSTART_ROUTINE *Fn;
    PVOID Ctx;
    int Started, Over;
    KEVENT *WaitE;
    long long WaitEnd;          /* 0: for ever */
};

PVOID test_thread_type;
static struct test_thread *threads[8], *running;        /* NULL: the test itself */
static unsigned nthreads;
static pthread_mutex_t baton = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t passed = PTHREAD_COND_INITIALIZER;

static void pass_to(struct test_thread *t, struct test_thread *me)
{
    running = t;
    pthread_cond_broadcast(&passed);
    while (running != me)
        pthread_cond_wait(&passed, &baton);
}

static int in_thread(void) { return running != NULL; }

static void thread_yield(void)
{
    struct test_thread *me = running;

    me->WaitE = thread_wait.e;
    me->WaitEnd = thread_wait.end;
    pass_to(NULL, me);
}

static void *thread_main(void *arg)
{
    struct test_thread *t = arg;

    pthread_mutex_lock(&baton);
    while (running != t)
        pthread_cond_wait(&passed, &baton);
    t->Fn(t->Ctx);
    die("a system thread that returned");
    return NULL;
}

void PsTerminateSystemThread(NTSTATUS st)
{
    struct test_thread *t = running;

    (void)st;
    t->Over = 1;
    t->Ended.Signalled = 1;
    running = NULL;
    pthread_cond_broadcast(&passed);
    pthread_mutex_unlock(&baton);
    pthread_exit(NULL);
}

NTSTATUS PsCreateSystemThread(HANDLE *h, ACCESS_MASK a, PVOID oa, HANDLE p, PVOID id, KSTART_ROUTINE *fn, PVOID arg)
{
    struct test_thread *t = calloc(1, sizeof(*t));

    (void)a, (void)oa, (void)p, (void)id;
    t->Fn = fn;
    t->Ctx = arg;
    t->Ended.Manual = 1;
    if (nthreads == ARRAYSIZE(threads) || pthread_create(&t->T, NULL, thread_main, t))
        die("no thread");
    threads[nthreads++] = t;
    *h = t;
    return STATUS_SUCCESS;
}
NTSTATUS ObReferenceObjectByHandle(HANDLE h, ACCESS_MASK a, PVOID type, int mode, PVOID *o, PVOID info)
{
    (void)a, (void)type, (void)mode, (void)info;
    *o = h;
    return STATUS_SUCCESS;
}
NTSTATUS ZwWaitForSingleObject(HANDLE h, BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    return KeWaitForSingleObject(&((struct test_thread *)h)->Ended, Executive, KernelMode, alertable, timeout);
}
NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *t)
{
    KEVENT never = { 0, 1 };

    (void)mode;
    return KeWaitForSingleObject(&never, Executive, KernelMode, alertable, t);
}

/* the driver's timers: each may be `timer_late` after its time */
struct test_timer { EXT_CALLBACK *fn; PVOID ctx; int set; long long due; };
static struct test_timer timers[8];
static long long timer_late;

PEX_TIMER ExAllocateTimer(EXT_CALLBACK *fn, PVOID arg, ULONG attr)
{
    unsigned i;

    CHECK(attr == EX_TIMER_HIGH_RESOLUTION, "a timer that is 15 ms late");
    for (i = 0; i < ARRAYSIZE(timers) && timers[i].fn; i++)
        ;
    if (i == ARRAYSIZE(timers))
        die("no timer");
    timers[i] = (struct test_timer){ fn, arg, 0, 0 };
    return &timers[i];
}
BOOLEAN ExSetTimer(PEX_TIMER t, LONGLONG due, LONGLONG period, PVOID par)
{
    BOOLEAN was = (BOOLEAN)t->set;

    (void)par;
    if (due >= 0 || period || int_held)
        die("ExSetTimer");
    t->set = 1;
    t->due = now + -due * MHZ / 10;
    return was;
}
BOOLEAN ExCancelTimer(PEX_TIMER t, PVOID par) { (void)par; t->set = 0; return TRUE; }
BOOLEAN ExDeleteTimer(PEX_TIMER t, BOOLEAN cancel, BOOLEAN wait, PVOID par)
{
    (void)par;
    if (!cancel || !wait)
        die("a timer that may still run");
    memset(t, 0, sizeof(*t));
    return TRUE;
}

static int threads_run(void)
{
    unsigned i, ran = 0;

    if (running)
        return 0;
    for (i = 0; i < ARRAYSIZE(timers); i++)
        if (timers[i].set && now >= timers[i].due + timer_late && !int_held) {
            timers[i].set = 0;
            timers[i].fn(&timers[i], timers[i].ctx);
            ran++;
        }
    for (i = 0; i < nthreads; i++) {
        struct test_thread *t = threads[i];

        if (t->Over || (t->Started && !t->WaitE->Signalled && !(t->WaitEnd && now >= t->WaitEnd)))
            continue;
        t->Started = 1;
        pass_to(t, NULL);
        ran++;
    }
    return (int)ran;
}

static long long threads_next(long long at)
{
    unsigned i;

    for (i = 0; i < ARRAYSIZE(timers); i++)
        if (timers[i].set && timers[i].due + timer_late < at)
            at = timers[i].due + timer_late;
    for (i = 0; i < nthreads; i++)
        if (!threads[i]->Over && threads[i]->Started && threads[i]->WaitEnd && threads[i]->WaitEnd < at)
            at = threads[i]->WaitEnd;
    return at;
}

static void threads_gone(void)
{
    unsigned i;

    for (i = 0; i < nthreads; i++) {
        CHECK(threads[i]->Over, "a thread of the driver's is left");
        if (!threads[i]->Over)
            die("and the test cannot go on");
        pthread_mutex_unlock(&baton);
        pthread_join(threads[i]->T, NULL);
        pthread_mutex_lock(&baton);
        free(threads[i]);
    }
    nthreads = 0;
}

/* ---- what the NPU computes -------------------------------------------------- */

#define R_IN    RKNPU_RC_ENTRY(RKNPU_RC_CNA, 0x1070u, 0u)
#define R_OUT   RKNPU_RC_ENTRY(RKNPU_RC_DPU, 0x4020u, 0u)
#define R_MODE  RKNPU_RC_ENTRY(RKNPU_RC_CNA, 0x100Cu, 0u)
#define ENT(r, v) ((r) | ((unsigned long long)(v) << 16))
#define WORK    256u

static unsigned char f_of(unsigned char in, unsigned i) { return (unsigned char)(in * 3 + i + 1); }

/* the words at the base, as the PC fetches them */
static const unsigned long long *hw_stream(int n)
{
    uint64_t pa = hw_walk(n, hw[n].base);

    return pa ? (const unsigned long long *)at_pa(pa) : NULL;
}

static int hw_next_stream(int n)
{
    const unsigned long long *e = hw_stream(n);
    ULONG i, base = 0, amounts = 0;

    for (i = 0; e && i < hw[n].words; i++) {
        if (RKNPU_RC_TARGET(e[i]) != RKNPU_RC_PC_TARGET)
            continue;
        if (RKNPU_RC_REG(e[i]) == PC_BASE_ADDRESS)
            base = RKNPU_RC_VALUE(e[i]);
        if (RKNPU_RC_REG(e[i]) == PC_REGISTER_AMOUNTS)
            amounts = RKNPU_RC_VALUE(e[i]);
    }
    if (!base)
        return 0;
    hw[n].base = base;
    hw[n].words = (amounts + 1) * 2;
    return 1;
}

static void hw_read_stream(int n)
{
    struct hw_core *h = &hw[n];
    uint64_t pa = hw_walk(n, h->base);
    const unsigned long long *e = pa ? (const unsigned long long *)at_pa(pa) : NULL;
    unsigned i;

    h->in = h->out = 0;
    for (i = 0; e && i < h->words; i++) {
        unsigned key = RKNPU_RC_TARGET(e[i]) << 16 | RKNPU_RC_REG(e[i]), v = RKNPU_RC_VALUE(e[i]);

        if (key == (RKNPU_RC_TARGET(R_IN) << 16 | RKNPU_RC_REG(R_IN)))
            h->in = hw_walk(n, v);
        else if (key == (RKNPU_RC_TARGET(R_OUT) << 16 | RKNPU_RC_REG(R_OUT)))
            h->out = hw_walk(n, v);
#ifndef TRIOTEST_LIB
        else if (key == (RKNPU_RC_TARGET(R_MODE) << 16 | RKNPU_RC_REG(R_MODE)))
            h->mode = (int)v;
#endif
    }
}

#ifndef TRIOTEST_LIB     /* triosim.c has its own */
static void hw_compute(int n)
{
    const unsigned char *in = hw[n].in ? at_pa(hw[n].in) : NULL;
    unsigned char *out = hw[n].out ? at_pa(hw[n].out) : NULL;
    unsigned i;

    for (i = 0; in && out && i < WORK; i++)
        out[i] = f_of(in[i], i);
}
#endif

/* ---- adapter.c's part ------------------------------------------------------- */

static NM_ADAPTER *ad;
static int dpc_wanted;
static int trio_unreset(int n) { return ad && ad->Node[n].Trio.Owed != 0; }

VOID NmLog(NM_ADAPTER *a, PCWSTR name, ULONG v)
{
    (void)a;
    if (verbose)
        printf("  driver: %ls 0x%x\n", name, v);
}
NTSTATUS NmSync(NM_ADAPTER *a, PKSYNCHRONIZE_ROUTINE fn, PVOID c)
{
    BOOLEAN ret;

    return a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, fn, c, 0, &ret);
}
ULONG NmNpuTempDeciC(NM_ADAPTER *a) { (void)a; return 0; }
ULONG NmNpuHzNow(NM_ADAPTER *a) { (void)a; return 0; }

static NPU_WAITLOCK locks[4];
static int nlocks;
NTSTATUS NpuMcdmLockCreate(NPU_LOCK *l)
{
    KeInitializeEvent(&locks[nlocks].Event, SynchronizationEvent, TRUE);
    *l = &locks[nlocks++];
    return STATUS_SUCCESS;
}
NTSTATUS NpuMcdmKeyOpenDevice(PDEVICE_CONTEXT c, ACCESS_MASK a, NPU_KEY *k)
{
    (void)c, (void)a;
    *k = ram;
    return STATUS_SUCCESS;
}

/* NmInterruptRoutine */
static void sim_isr(void)
{
    NM_NOTE notes[NM_NOTES_MAX];
    ULONG n, count;
    int ours = 0;

    for (n = 0; n < NpuCores(ctx); n++) {
        NpuIntLock(&ctx->Core[n]);
        ours |= NpuIsrCore(ctx, n);
        count = NmNodeIsrLocked(ad, n, notes);
        NpuIntUnlock(&ctx->Core[n]);
        if (count) {
            NmNotify(ad, notes, count);
            ours = 1;
        }
    }
    dpc_owed[0] |= ours;
}

/* NmDpcRoutine */
static void sim_dpc(void)
{
    ULONG n;

    dpc_wanted = 0;
    for (n = 0; n < NpuCores(ctx); n++) {
        NpuM3Dpc(ctx, n);
        NmNodeKick(ad, n);
    }
    NmResetWakeIfOwed(ad);
    NmTrioDpc(ad);
}

/* ---- dxgkrnl ----------------------------------------------------------------- */

struct dxg_sub {
    unsigned char priv[sizeof(NM_DMA_PRIV)];
    UINT fence;
    int live;
};
static struct {
    struct dxg_sub q[16];
    UINT next, done;            /* fences */
    UINT preempt;               /* asked and not answered */
    unsigned preempts;
    unsigned live;              /* packets out: the node runs, for Task Manager */
    long long since, ran;
} vid[NM_CORE_NODES];

static void vid_count(ULONG node)
{
    unsigned i, live = 0;

    for (i = 0; i < ARRAYSIZE(vid[node].q); i++)
        live += vid[node].q[i].live != 0;
    if (live && !vid[node].live)
        vid[node].since = now;
    if (!live && vid[node].live)
        vid[node].ran += now - vid[node].since;
    vid[node].live = live;
}

static NTSTATUS cb_sync(HANDLE h, PKSYNCHRONIZE_ROUTINE fn, PVOID c, ULONG msg, BOOLEAN *ret)
{
    (void)h, (void)msg;
    *ret = fn(c);
    return STATUS_SUCCESS;
}
static BOOLEAN cb_dpc(HANDLE h) { (void)h; dpc_owed[0] = 1; return TRUE; }

static void vid_submit(ULONG node, struct dxg_sub *s)
{
    DXGKARG_SUBMITCOMMAND a;

    memset(&a, 0, sizeof(a));
    a.pDmaBufferPrivateData = s->priv;
    a.DmaBufferPrivateDataSize = sizeof(s->priv);
    a.DmaBufferPrivateDataSubmissionEndOffset = sizeof(s->priv);
    a.SubmissionFenceId = s->fence = ++vid[node].next;
    a.NodeOrdinal = node;
    vid_count(node);
    if (!NT_SUCCESS(NmSubmitCommand(ad, &a)))
        die("SubmitCommand");
}

static void cb_notify(HANDLE h, const DXGKARGCB_NOTIFY_INTERRUPT_DATA *n)
{
    ULONG i, node;

    (void)h;
    if (n->InterruptType == DXGK_INTERRUPT_DMA_COMPLETED) {
        node = n->DmaCompleted.NodeOrdinal;
        if (node >= NM_CORE_NODES)
            return;
        CHECK(n->DmaCompleted.SubmissionFenceId > vid[node].done, "fence %u of node %u after %u",
              n->DmaCompleted.SubmissionFenceId, node, vid[node].done);
        vid[node].done = n->DmaCompleted.SubmissionFenceId;
        for (i = 0; i < ARRAYSIZE(vid[node].q); i++)
            if (vid[node].q[i].live && vid[node].q[i].fence <= vid[node].done)
                vid[node].q[i].live = 0;
        vid_count(node);
    } else if (n->InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED) {
        node = n->DmaPreempted.NodeOrdinal;
        CHECK(n->DmaPreempted.PreemptionFenceId == vid[node].preempt, "a preemption nobody asked for");
        vid[node].preempt = 0;
        vid[node].preempts++;
    }
}

/* ---- VidMm's heaps ----------------------------------------------------------- */

struct heap {
    D3DKMT_HANDLE handle;
    HANDLE al, open;
    ULONG pg, pages, npu;
    int cached, mapped;
    unsigned char *away;        /* its bytes while the pages are somebody else's */
};
static struct heap *heaps[64];

static PVOID cb_acquire(const DXGKARGCB_GETHANDLEDATA *g, DXGKARG_RELEASE_HANDLE *r)
{
    ULONG i = g->hObject & 0xFF;

    *r = NULL;
    return i < ARRAYSIZE(heaps) && heaps[i] && heaps[i]->handle == g->hObject ? heaps[i]->al : NULL;
}
static void cb_release(DXGKARGCB_RELEASEHANDLEDATA r) { (void)r; }

static unsigned char *heap_cpu(const struct heap *h)
{
    return (h->cached ? cache : ram) + (size_t)h->pg * 4096;
}

static void heap_op(struct heap *h, int op)
{
    DXGKARG_BUILDPAGINGBUFFER a;
    PMDL m = NULL;
    ULONG i;

    memset(&a, 0, sizeof(a));
    a.Operation = op;
    if (op == DXGK_OPERATION_MAP_APERTURE_SEGMENT) {
        m = calloc(1, sizeof(*m) + h->pages * sizeof(m->Pfn[0]));
        m->Pages = h->pages;
        for (i = 0; i < h->pages; i++)
            m->Pfn[i] = pa_of(h->pg + i) >> 12;
        a.MapApertureSegment.hAllocation = h->al;
        a.MapApertureSegment.NumberOfPages = h->pages;
        a.MapApertureSegment.pMdl = m;
    } else {
        a.UnmapApertureSegment.hAllocation = h->al;
    }
    if (!NT_SUCCESS(NmBuildPagingBuffer(ad, &a)))
        die("BuildPagingBuffer");
    free(m);
    h->mapped = op == DXGK_OPERATION_MAP_APERTURE_SEGMENT;
}

/* VidMm takes the pages: after the jobs it knows of have ended */
static void vid_idle(void);
static void heap_evict(struct heap *h)
{
    if (!h->mapped)
        return;
    vid_idle();
    heap_op(h, DXGK_OPERATION_UNMAP_APERTURE_SEGMENT);
    h->away = malloc((size_t)h->pages * 4096);
    memcpy(h->away, ram + (size_t)h->pg * 4096, (size_t)h->pages * 4096);
    pages_put(h->pg, h->pages);
}

static void heap_back(struct heap *h)
{
    if (h->mapped)
        return;
    h->pg = pages_get(h->pages, 0);
    if (!h->pg)
        die("no pages");
    memcpy(ram + (size_t)h->pg * 4096, h->away, (size_t)h->pages * 4096);
    cache_pages_go(h->pg, h->pages);
    n_left = 0;
    free(h->away);
    h->away = NULL;
    heap_op(h, DXGK_OPERATION_MAP_APERTURE_SEGMENT);
}

/* ---- a program --------------------------------------------------------------- */

#define SLOTS   8u              /* jobs of a device the test remembers */
#define TASKS   3u
struct job {
    unsigned long long seq;     /* 0: free */
    ULONG core;
    unsigned tasks;
    unsigned char in[TASKS][WORK];
    int mode, by_render, lost;  /* lost: its output may be anything */
};
struct prog {                   /* one D3DKMT device and its two heaps */
    int p;
    HANDLE dev;
    unsigned id;
    struct heap *a, *b;         /* status, streams and inputs; outputs */
    HANDLE cx[NM_CORE_NODES];
    unsigned long long seq;
    struct job j[SLOTS];
};

static NTSTATUS escape(struct prog *d, ULONG code, const void *in, ULONG inlen, void *out, ULONG outlen)
{
    unsigned char *buf = calloc(1, rknpu_escape_size(inlen, outlen));
    rknpu_escape_hdr *h = (rknpu_escape_hdr *)buf;
    DXGKARG_ESCAPE e;
    NTSTATUS st;

    cur = &procs[d->p];
    h->magic = RKNPU_ESCAPE_MAGIC;
    h->version = RKNPU_ESCAPE_VERSION;
    h->ioctl = code;
    h->in_len = inlen;
    h->out_len = outlen;
    if (inlen)
        memcpy(h + 1, in, inlen);
    e.hDevice = d->dev;
    e.pPrivateDriverData = buf;
    e.PrivateDriverDataSize = rknpu_escape_size(inlen, outlen);
    if (!NT_SUCCESS(NmEscape(ad, &e)))
        die("the escape");
    CHECK(!int_held, "the interrupt lock is still held");
    st = h->status;
    if (NT_SUCCESS(st) && outlen)
        memcpy(out, buf + rknpu_escape_out_off(inlen), outlen);
    free(buf);
    return st;
}

static struct heap *heap_make(struct prog *d, rknpu_mcdm_alloc priv)
{
    struct heap *h = calloc(1, sizeof(*h));
    ULONG pages = (ULONG)(priv.size + 4095) / 4096;
    DXGK_ALLOCATIONINFO info;
    DXGKARG_CREATEALLOCATION c;
    DXGK_OPENALLOCATIONINFO oi;
    DXGKARG_OPENALLOCATION o;
    rknpu_mcdm_alloc_in qi;
    rknpu_mcdm_alloc_out qo;
    static ULONG gen;
    ULONG i;

    cur = &procs[d->p];
    memset(&info, 0, sizeof(info));
    memset(&c, 0, sizeof(c));
    info.pPrivateDriverData = &priv;
    info.PrivateDriverDataSize = sizeof(priv);
    c.NumAllocations = 1;
    c.pAllocationInfo = &info;
    if (!NT_SUCCESS(NmCreateAllocation(ad, &c)))
        die("CreateAllocation");
    for (i = 1; i < ARRAYSIZE(heaps) && heaps[i]; i++)
        ;
    if (i == ARRAYSIZE(heaps))
        die("too many heaps");
    heaps[i] = h;
    h->handle = ++gen << 8 | i;
    h->al = info.hAllocation;
    h->cached = (priv.flags & RKNPU_MCDM_ALLOC_CACHED) != 0;
    h->pages = pages;
    oi.hAllocation = h->handle;
    o.NumAllocations = 1;
    o.pOpenAllocation = &oi;
    if (!NT_SUCCESS(NmOpenAllocation(d->dev, &o)))
        die("OpenAllocation");
    h->open = oi.hDeviceSpecificAllocation;
    h->away = calloc(pages, 4096);
    heap_back(h);
    qi.allocation = h->handle;
    qi.reserved = 0;
    if (!NT_SUCCESS(escape(d, IOCTL_RKNPU_MCDM_ALLOC, &qi, sizeof(qi), &qo, sizeof(qo))))
        die("MCDM_ALLOC");
    h->npu = qo.npu_address;
    return h;
}

static struct heap *heap_new(struct prog *d, ULONG pages, int cached)
{
    return heap_make(d, (rknpu_mcdm_alloc){ RKNPU_MCDM_ALLOC_MAGIC, RKNPU_MCDM_ALLOC_HEAP |
                                            (cached ? RKNPU_MCDM_ALLOC_CACHED : 0), pages * 4096ull });
}

static void heap_free(struct prog *d, struct heap *h)
{
    DXGKARG_CLOSEALLOCATION c = { 1, &h->open };
    DXGKARG_DESTROYALLOCATION x = { 1, &h->al };

    NmCloseAllocation(d->dev, &c);
    if (h->mapped)
        heap_evict(h);
    NmDestroyAllocation(ad, &x);
    heaps[h->handle & 0xFF] = NULL;
    free(h->away);
    free(h);
}

static struct prog *prog_new(int p, int cached)
{
    struct prog *d = calloc(1, sizeof(*d));
    DXGKARG_CREATEDEVICE c;
    rknpu_mcdm_trio_info ti;

    memset(&c, 0, sizeof(c));
    d->p = p;
    cur = &procs[p];
    if (!NT_SUCCESS(NmCreateDevice(ad, &c)))
        die("CreateDevice");
    d->dev = c.hDevice;
    d->a = heap_new(d, 16, cached);
    d->b = heap_new(d, 16, cached);
    if (!NT_SUCCESS(escape(d, IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti))) || ti.device == 0)
        die("TRIO_INFO");
    d->id = ti.device;
    return d;
}

/* in the order dxgkrnl ends a process's device: contexts, heaps, device */
static void prog_free(struct prog *d)
{
    ULONG n;

    vid_idle();
    for (n = 0; n < NM_CORE_NODES; n++)
        if (d->cx[n])
            NmDestroyContext(d->cx[n]);
    heap_free(d, d->a);
    heap_free(d, d->b);
    NmDestroyDevice(d->dev);
    free(d);
}

/* where slot s has its status, stream, input and output */
static ULONG at_status(unsigned s) { return s * 64; }
static ULONG at_stream(unsigned s, unsigned t) { return 4096 + s * 256 + t * 64; }
static ULONG at_in(unsigned s, unsigned t) { return 8192 + s * 1024 + t * WORK; }
static ULONG at_out(unsigned s, unsigned t) { return s * 1024 + t * WORK; }

/* what a case leaves out or spoils */
enum { NO_CLEAN = 1, NO_INVAL = 2, BAD_ADDR = 4, BAD_PC = 8, BAD_STATUS = 16, BAD_CLEAN = 32, BAD_INVAL = 64, BAD_MAGIC = 128,
       BAD_SEQ = 256, NO_TAIL = 512, BAD_LINK = 1024, BAD_MORE = 2048 };

struct cmd { rknpu_mcdm_job job; rknpu_mcdm_sync_list sync; };

static unsigned char stir;
static unsigned chain_of;       /* RKNPU_MCDM_JOB_CHAIN of the jobs made */
static int first_mode = -1;     /* how the first task ends, if not well */
/* a job for a core: its stream and input as the CPU writes them, and the
 * command. other: whose addresses a BAD_* one has */
static ULONG job_make(struct prog *d, ULONG core, int mode, unsigned tasks, int spoil, const struct prog *other, void *buf,
                      struct job **jp)
{
    unsigned s = (unsigned)(++d->seq % SLOTS), t, i;
    unsigned char *a = heap_cpu(d->a), *b = heap_cpu(d->b);
    unsigned wrong = other ? other->b->npu : 0x7FFF0000u;
    rknpu_mcdm_job *job = buf;
    rknpu_mcdm_sync_list l;
    struct job *j = &d->j[s];
    ULONG len;

    memset(j, 0, sizeof(*j));
    j->seq = d->seq;
    j->core = core;
    j->mode = mode;
    j->tasks = tasks;
    *(volatile unsigned long long *)(a + at_status(s)) = 0;
    memset(job, 0, sizeof(*job));
    job->magic = spoil & BAD_MAGIC ? 1 : RKNPU_MCDM_JOB_MAGIC;
    job->version = RKNPU_MCDM_VERSION;
    job->core = core;
    job->task_count = tasks;
    job->seq = spoil & BAD_SEQ ? 0 : d->seq;
    job->status_addr = spoil & BAD_STATUS ? wrong : d->a->npu + at_status(s);
    for (t = 0; t < tasks; t++) {
        unsigned long long *e = (unsigned long long *)(a + at_stream(s, t));

        for (i = 0; i < WORK; i++)
            a[at_in(s, t) + i] = j->in[t][i] = (unsigned char)(stir += 7);
        memset(b + at_out(s, t), 0xEE, WORK);           /* lines of the output in the cache, and dirty */
        e[0] = ENT(R_IN, d->a->npu + at_in(s, t));
        e[1] = ENT(R_OUT, (spoil & BAD_ADDR) && t == tasks - 1 ? wrong : d->b->npu + at_out(s, t));
        e[2] = ENT(R_MODE, t == tasks - 1 ? mode : t == 0 && first_mode >= 0 ? first_mode : J_ENDS);
        e[3] = spoil & BAD_PC ? RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, 0x10u, 0x1000u) : 0;
        job->tasks[t].regcmd = d->a->npu + at_stream(s, t);
        job->tasks[t].regcmd_count = 4;
        e[4] = e[5] = e[6] = e[7] = 0;
        if (spoil & NO_TAIL)
            continue;
        job->tasks[t].regcmd_count = 7;         /* and a word the PC fetches too */
        e[4] = RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, 0x14u, spoil & BAD_MORE ? 3 : 0);
        e[5] = RKNPU_RC_TAIL_0041;
        e[6] = RKNPU_RC_ENTRY(RKNPU_RC_PC_BCAST, 0x8u, 0x1D);
        if (spoil & BAD_LINK)       /* to a stream of its own */
            e[3] = RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, 0x10u, d->a->npu + at_stream(s, t));
    }
    job->flags = RKNPU_MCDM_JOB_CHAIN(chain_of);
    len = rknpu_mcdm_job_bytes(tasks);
    memset(&l, 0, sizeof(l));
    if (!(spoil & NO_CLEAN) && d->a->cached) {
        l.r[l.cleans].npu_address = spoil & BAD_CLEAN ? wrong : d->a->npu + at_in(s, 0);
        l.r[l.cleans++].size = tasks * WORK;
        /* the output's dirty lines must not come out later over the result */
        l.r[l.cleans].npu_address = d->b->npu + at_out(s, 0);
        l.r[l.cleans++].size = tasks * WORK;
    }
    if (!(spoil & NO_INVAL) && d->b->cached) {
        l.r[l.cleans + l.invals].npu_address = spoil & BAD_INVAL ? wrong : d->b->npu + at_out(s, 0);
        l.r[l.cleans + l.invals++].size = tasks * WORK;
    }
    if (l.cleans + l.invals) {
        job->flags |= RKNPU_MCDM_JOB_SYNC;
        memcpy((unsigned char *)buf + len, &l, rknpu_mcdm_sync_bytes(l.cleans + l.invals));
        len += rknpu_mcdm_sync_bytes(l.cleans + l.invals);
    }
    *jp = j;
    return len;
}

struct one { struct prog *d; ULONG core; int mode; unsigned tasks; int spoil; const struct prog *other; struct job *j; };

static NTSTATUS trio(struct prog *from, struct one *o, unsigned n, rknpu_mcdm_trio_out *out)
{
    static union { rknpu_mcdm_trio_in in; unsigned char b[8192]; unsigned long long align; } u;
    ULONG at = sizeof(u.in), len;
    NTSTATUS st;
    unsigned i;

    memset(&u, 0, sizeof(u));
    memset(out, 0, sizeof(*out));
    u.in.version = RKNPU_MCDM_TRIO_VERSION;
    u.in.count = n;
    for (i = 0; i < n; i++) {
        len = job_make(o[i].d, o[i].core, o[i].mode, o[i].tasks ? o[i].tasks : 1, o[i].spoil, o[i].other, u.b + at, &o[i].j);
        u.in.job[i].device = o[i].d->id;
        u.in.job[i].off = at;
        u.in.job[i].len = len;
        at += (len + 7) & ~7u;
    }
    st = escape(from, IOCTL_RKNPU_MCDM_TRIO, &u, at, out, sizeof(*out));
    for (i = 0; i < n; i++)
        if (!NT_SUCCESS(st) || !NT_SUCCESS(out->status[i]))
            o[i].j->seq = 0;
    return st;
}

static const rknpu_mcdm_status *status_of(const struct prog *d, const struct job *j)
{
    return (const rknpu_mcdm_status *)(heap_cpu(d->a) + at_status((unsigned)(j->seq % SLOTS)));
}

/* as the transport sees it: -1 not ended, else its result; the output is then
 * looked at through the CPU's mapping. wrong: where a difference is counted,
 * or NULL if there may be none */
static int look(struct prog *d, struct job *j, unsigned *wrong)
{
    const rknpu_mcdm_status *s = status_of(d, j);
    const unsigned char *b = heap_cpu(d->b);
    unsigned t, i, diff = 0;

    if (s->seq != j->seq)
        return -1;
    if (s->result == RKNPU_JOB_DONE)
        for (t = 0; t < j->tasks; t++)
            for (i = 0; i < WORK; i++)
                diff += b[at_out((unsigned)(j->seq % SLOTS), t) + i] != f_of(j->in[t][i], i);
    if (wrong)
        *wrong = diff;
    else
        CHECK(diff == 0, "job %llu on core %u: %u wrong bytes", j->seq, j->core, diff);
    CHECK(s->core == j->core && s->task_count == j->tasks, "another job's status");
    return (int)s->result;
}

static int finish(struct prog *d, struct job *j, long long us)
{
    long long end = now + us * MHZ;
    int r;

    while ((r = look(d, j, NULL)) < 0 && now < end)
        run_us(20);
    return r;
}

/* ---- dxgkrnl's jobs ---------------------------------------------------------- */

static HANDLE context(struct prog *d, ULONG core)
{
    DXGKARG_CREATECONTEXT c;

    if (d->cx[core])
        return d->cx[core];
    memset(&c, 0, sizeof(c));
    c.NodeOrdinal = core;
    if (!NT_SUCCESS(NmCreateContext(d->dev, &c)))
        die("CreateContext");
    return d->cx[core] = c.hContext;
}

static NTSTATUS render_cmd(struct prog *d, ULONG core, const void *cmd, ULONG len, const DXGK_ALLOCATIONLIST *al, ULONG n)
{
    static D3DDDI_PATCHLOCATIONLIST patch[256];
    unsigned char dma[64];
    DXGKARG_RENDER r;
    struct dxg_sub *s;
    NTSTATUS st;
    ULONG i;

    cur = &procs[d->p];
    for (i = 0; i < ARRAYSIZE(vid[core].q) && vid[core].q[i].live; i++)
        ;
    if (i == ARRAYSIZE(vid[core].q))
        die("too many renders");
    s = &vid[core].q[i];
    memset(&r, 0, sizeof(r));
    r.CommandLength = len;
    r.pCommand = cmd;
    r.pDmaBuffer = dma;
    r.DmaSize = sizeof(dma);
    r.pDmaBufferPrivateData = s->priv;
    r.DmaBufferPrivateDataSize = sizeof(s->priv);
    r.pAllocationList = al;
    r.AllocationListSize = n;
    r.pPatchLocationListOut = patch;
    r.PatchLocationListOutSize = ARRAYSIZE(patch);
    st = NmRender(context(d, core), &r);
    if (!NT_SUCCESS(st))
        return st;
    s->live = 1;
    vid_submit(core, s);
    return st;
}

static NTSTATUS render_n(struct prog *d, ULONG core, int mode, unsigned tasks, int spoil, struct job **jp)
{
    static union { unsigned char b[2048]; unsigned long long align; } cmd;
    DXGK_ALLOCATIONLIST al[2] = { { d->a->open }, { d->b->open } };
    ULONG len = job_make(d, core, mode, tasks, spoil, NULL, &cmd, jp);
    NTSTATUS st = render_cmd(d, core, &cmd, len, al, 2);

    (*jp)->by_render = 1;
    if (!NT_SUCCESS(st))
        (*jp)->seq = 0;
    return st;
}

/* an accounting packet, as the transport makes one */
static NTSTATUS acct(struct prog *d, ULONG core)
{
    rknpu_mcdm_acct c = { RKNPU_MCDM_ACCT_MAGIC, RKNPU_MCDM_TRIO_VERSION, core, 0 };

    return render_cmd(d, core, &c, sizeof(c), NULL, 0);
}

static NTSTATUS render(struct prog *d, ULONG core, int mode, struct job **jp)
{
    return render_n(d, core, mode, 1, 0, jp);
}

/* what a preemption or a reset handed back goes in again, in its order */
static void vid_again(ULONG node, UINT after)
{
    struct dxg_sub *again[ARRAYSIZE(vid[node].q)];
    UINT last = vid[node].next, f;
    ULONG i, n = 0;

    for (f = after + 1; f <= last; f++)
        for (i = 0; i < ARRAYSIZE(vid[node].q); i++)
            if (vid[node].q[i].live && vid[node].q[i].fence == f)
                again[n++] = &vid[node].q[i];
    /* not out until it is submitted again: the one before it may complete at
     * once, with a new fence above this one's old one */
    for (i = 0; i < n; i++)
        again[i]->fence = ~0u;
    for (i = 0; i < n; i++)
        vid_submit(node, again[i]);
}

static void preempt(ULONG node)
{
    DXGKARG_PREEMPTCOMMAND a = { ++vid[node].next, node };

    vid[node].preempt = a.PreemptionFenceId;
    NmPreemptCommand(ad, &a);
}

static void engine_reset(ULONG node)
{
    DXGKARG_RESETENGINE a = { node, 0 };
    ULONG i;

    CHECK(NT_SUCCESS(NmResetEngine(ad, &a)), "ResetEngine");
    CHECK(a.LastAbortedFenceId >= vid[node].done && a.LastAbortedFenceId <= vid[node].next, "LastAbortedFenceId %u",
          a.LastAbortedFenceId);
    vid[node].done = a.LastAbortedFenceId;
    vid[node].preempt = 0;
    for (i = 0; i < ARRAYSIZE(vid[node].q); i++)
        if (vid[node].q[i].live && vid[node].q[i].fence <= a.LastAbortedFenceId)
            vid[node].q[i].live = 0;
    vid_count(node);
    vid_again(node, a.LastAbortedFenceId);
}

/* until no job of dxgkrnl's is left, as VidMm waits; the TDR for one that hangs */
static void vid_idle(void)
{
    ULONG n, i;

    for (n = 0; n < NM_CORE_NODES; n++) {
        unsigned tries = 0;

        for (;;) {
            for (i = 0; i < ARRAYSIZE(vid[n].q) && !vid[n].q[i].live; i++)
                ;
            if (i == ARRAYSIZE(vid[n].q))
                break;
            run_us(100);
            if (++tries % 20000 == 0)           /* TdrDelay */
                engine_reset(n);
            if (tries > 200000)
                die("dxgkrnl's jobs do not end");
        }
    }
}

/* ---- the driver's life -------------------------------------------------------- */

static void sim_start(int per)
{
    rknpu_clock_info c;
    BOOLEAN clocks;
    ULONG n;

    ad = calloc(1, sizeof(*ad));
    ctx = &ad->Npu;
    ctx->Adapter = ad;
    ctx->Soc = &NpuSocRk3588;
    ctx->Regs = regs;
    ctx->Pmu = pmu;
    ctx->Cru = cru;
    memset(hw, 0, sizeof(hw));
    memset(dpc_owed, 0, sizeof(dpc_owed));
    memset(vid, 0, sizeof(vid));
    memset(hw_busy, 0, sizeof(hw_busy));
    timer_late = 0;
    powered = 1;
    dsm_fails = 0;
    mmu_survives = 0;
    n_dirty = n_out = n_unpaged = n_used = n_starts = n_resets = n_left = 0;
    n_chains = n_badlink = 0;
    chain_tells = 0;
    chain_of = 0;
    first_mode = -1;
    per_process = (ULONG)per;
    nlocks = 0;
    ad->Dxgk.DeviceHandle = ad;
    ad->Dxgk.DxgkCbSynchronizeExecution = cb_sync;
    ad->Dxgk.DxgkCbNotifyInterrupt = cb_notify;
    ad->Dxgk.DxgkCbQueueDpc = cb_dpc;
    ad->Dxgk.DxgkCbAcquireHandleData = cb_acquire;
    ad->Dxgk.DxgkCbReleaseHandleData = cb_release;
    /* NmAddDevice */
    ad->TrioOn = ad->ChainOn = TRUE;
    for (n = 0; n < RKNPU_NUM_CORES; n++)
        KeInitializeSpinLock(&ctx->Core[n].IntLock);
    NmQueueInit(ad);
    NmTrioInit(ad);
    if (!NT_SUCCESS(NmPageInit(ad)) || !NT_SUCCESS(NpuM3DeviceInit(ctx)) || !NT_SUCCESS(NpuHwD0Entry(ctx, &c, &clocks)))
        die("the driver does not start");
    /* NmStartDevice */
    connected = 1;
    ctx->InterruptsConnected = TRUE;
    ad->Started = TRUE;
    NmPageStart(ad);
    NmTrioStarting(ad);
    if (!NT_SUCCESS(NmResetStart(ad)))
        die("the driver does not start");
}

/* NmSetPowerState */
static void sleep_now(void)
{
    ULONG n;

    ad->PoweredDown = TRUE;
    for (n = 0; n < NM_CORE_NODES; n++)
        NmAcctEnd(ad, n, NULL);
    NpuMcdmPowerDown(ctx);
    NmTrioCutOff(ad);
    deliver();
    connected = 0;
}
static void wake_up(void)
{
    ULONG n;

    memset(hw, 0, sizeof(hw));
    connected = 1;
    if (!NT_SUCCESS(NpuMcdmPowerUp(ctx)))
        die("the driver does not come back");
    ad->PoweredDown = FALSE;
    for (n = 0; n < NM_CORE_NODES; n++)
        NmNodeKick(ad, n);
}

/* NmStopDevice */
static void stop_device(void)
{
    NmTrioStopping(ad);
    NmResetStop(ad);
    NmPageStop(ad);
    ctx->InterruptsConnected = FALSE;
    NpuLockAcquire(ctx->JobLock);
    NpuM3D0Exit(ctx);
    NpuLockRelease(ctx->JobLock);
    NmTrioCutOff(ad);
    ad->Started = FALSE;
    connected = 0;
}

static void sim_stop(void)
{
    ULONG i, parked = 0;

    for (i = 0; i < ARRAYSIZE(heaps); i++)
        CHECK(!heaps[i], "a heap is left");
    if (ad->Started)
        stop_device();
    CHECK(ad->TrioHold == 0, "the hold is not let go");
    CHECK(IsListEmpty(&ad->Devs), "a device is left");
    threads_gone();
    NmTrioFree(ad);
    for (i = 0; i < NM_CORE_NODES; i++)
        parked |= ctx->Core[i].MmuParked;
    ctx->Regs = NULL;
    NpuM3FreeAll(ctx);
    NpuMmuFree(ctx);
    /* the empty directory stays with an IOMMU whose core would not reset */
    CHECK(live_pages == parked, "%u pages left", live_pages);
    if (parked) {
        memset(hw, 0, sizeof(hw));
        pages_put((ULONG)((at_pa(npud_entry_pa(npud_dte((ULONGLONG)ctx->Mmu.EmptyPa.QuadPart))) - ram) >> 12), 1);
    }
    CHECK(pool == 0, "%ld pool blocks left", pool);
    CHECK(n_dirty == 0, "%lu jobs started on a core that was never reset after a failed one", n_dirty);
    CHECK(n_unpaged == 0, "%lu jobs started with the IOMMU off", n_unpaged);
    CHECK(n_used == 0, "%lu pages that a running job reaches were given back", n_used);
    CHECK(n_out == 0, "%lu times a write could go out untranslated", n_out);
    CHECK(n_left == 0, "%lu times dirty lines were left over pages that went", n_left);
    CHECK(n_badlink == 0, "%lu times a chain had no next task, or a task of its own went on", n_badlink);
    free(ad);
    ad = NULL;
    ctx = NULL;
}

#ifndef TRIOTEST_LIB     /* triosim.c takes what is above */
/* ---- the cases ---------------------------------------------------------------- */

static struct prog *pr[3];

static void three(int p, int cached)
{
    int i;

    for (i = 0; i < 3; i++)
        pr[i] = prog_new(p, cached);
}
static void three_gone(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        if (pr[i])
            prog_free(pr[i]);
        pr[i] = NULL;
    }
}

/* the three cores, and every result right */
static void good_round(unsigned tasks)
{
    struct one o[3] = { { pr[0], 0, J_ENDS, tasks, 0, NULL, NULL }, { pr[1], 1, J_ENDS, tasks, 0, NULL, NULL },
                        { pr[2], 2, J_ENDS, tasks, 0, NULL, NULL } };
    rknpu_mcdm_trio_out out;
    NTSTATUS st = trio(pr[2], o, 3, &out);
    int i, r;

    CHECK(out.phase_ns[RKNPU_TP_CHECK] && out.phase_ns[RKNPU_TP_START] && out.phase_ns[RKNPU_TP_REST] < 1000000u,
          "the phases");
    CHECK(NT_SUCCESS(st) && out.started == 3, "0x%08x, %u started (0x%08x 0x%08x 0x%08x)", (unsigned)st, out.started,
          (unsigned)out.status[0], (unsigned)out.status[1], (unsigned)out.status[2]);
    for (i = 0; i < 3 && NT_SUCCESS(st); i++)
        if (NT_SUCCESS(out.status[i])) {
            r = finish(pr[i], o[i].j, 10000);
            CHECK(r == RKNPU_JOB_DONE, "core %d: %d", i, r);
        }
}

static void c_plain(void)
{
    rknpu_mcdm_trio_info ti;
    int i, c;

    for (c = 0; c < 2; c++) {
        three(0, c);
        for (i = 0; i < 20; i++)
            good_round(1 + (unsigned)i % TASKS);
        escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti));
        for (i = 0; i < 3; i++)
            CHECK(ti.started[i] == 20u * (c + 1) && ti.completed[i] == ti.started[i] && !ti.failed[i] && !ti.busy[i],
                  "core %d: %u started, %u done", i, ti.started[i], ti.completed[i]);
        three_gone();
    }
}

/* the controls: the test sees a clean or an invalidation that is not made */
static void c_stale(void)
{
    static const int spoil[3] = { 0, NO_CLEAN, NO_INVAL };
    unsigned k, wrong;

    three(0, 1);
    for (k = 0; k < 3; k++) {
        struct one o = { pr[0], 0, J_ENDS, 2, spoil[k], NULL, NULL };
        rknpu_mcdm_trio_out out;

        trio(pr[0], &o, 1, &out);
        run_us(1000);
        CHECK(out.started == 1 && look(pr[0], o.j, &wrong) == RKNPU_JOB_DONE, "the job did not run");
        CHECK(k ? wrong != 0 : wrong == 0, "%s: %u wrong bytes", k == 1 ? "no clean" : k == 2 ? "no invalidation" : "both", wrong);
    }
    three_gone();
}

/* wrong names and wrong commands: that job only, and nothing of it runs */
static void c_refused(void)
{
    struct prog *other;
    static const struct { int spoil, theirs; NTSTATUS want; } t[] = {
        { BAD_ADDR, 0, STATUS_ACCESS_VIOLATION }, { BAD_ADDR, 1, STATUS_ACCESS_VIOLATION },
        { BAD_ADDR, 2, STATUS_ACCESS_VIOLATION }, { BAD_PC, 0, STATUS_ACCESS_VIOLATION },
        { BAD_STATUS, 0, STATUS_INVALID_PARAMETER }, { BAD_STATUS, 1, STATUS_INVALID_PARAMETER },
        { BAD_CLEAN, 1, STATUS_INVALID_PARAMETER }, { BAD_INVAL, 1, STATUS_INVALID_PARAMETER },
        { BAD_INVAL, 2, STATUS_INVALID_PARAMETER }, { BAD_MAGIC, 0, STATUS_INVALID_PARAMETER },
        { BAD_SEQ, 0, STATUS_INVALID_PARAMETER },
    };
    rknpu_mcdm_trio_in in;
    rknpu_mcdm_trio_out out;
    unsigned i, k, id, busy[3];
    unsigned long before;
    struct prog *gone;

    three(0, 1);
    other = prog_new(1, 1);
    for (i = 0; i < ARRAYSIZE(t); i++) {
        struct one o[3] = { { pr[0], 0, J_ENDS, 1, 0, NULL, NULL }, { pr[1], 1, J_ENDS, 2, t[i].spoil, NULL, NULL },
                            { pr[2], 2, J_ENDS, 1, 0, NULL, NULL } };

        o[1].other = t[i].theirs == 1 ? pr[0] : t[i].theirs == 2 ? other : NULL;   /* the same process's, another's */
        before = n_starts;
        CHECK(NT_SUCCESS(trio(pr[0], o, 3, &out)) && out.started == 2 && out.status[1] == t[i].want,
              "case %u: 0x%08x, %u started", i, (unsigned)out.status[1], out.started);
        CHECK(n_starts == before + 2, "case %u: %lu tasks started", i, n_starts - before);
        finish(pr[0], o[0].j, 1000);
        finish(pr[2], o[2].j, 1000);
    }
    /* a name of another process's device, one that is gone, one never given */
    id = pr[1]->id;
    gone = prog_new(0, 1);
    busy[0] = other->id;
    busy[1] = gone->id;
    busy[2] = 99999;
    prog_free(gone);
    for (i = 0; i < 3; i++) {
        struct one o[3] = { { pr[0], 0, J_ENDS, 1, 0, NULL, NULL }, { pr[1], 1, J_ENDS, 1, 0, NULL, NULL },
                            { pr[2], 2, J_ENDS, 1, 0, NULL, NULL } };

        pr[1]->id = busy[i];
        CHECK(NT_SUCCESS(trio(pr[0], o, 3, &out)) && out.started == 2 && out.status[1] == STATUS_INVALID_HANDLE,
              "name %u: 0x%08x, %u started", busy[i], (unsigned)out.status[1], out.started);
        finish(pr[0], o[0].j, 1000);
        finish(pr[2], o[2].j, 1000);
    }
    pr[1]->id = id;
    /* no such core; the same core twice */
    {
        struct one o[3] = { { pr[0], 3, J_ENDS, 1, 0, NULL, NULL }, { pr[1], 1, J_ENDS, 1, 0, NULL, NULL },
                            { pr[2], 1, J_ENDS, 1, 0, NULL, NULL } };

        CHECK(NT_SUCCESS(trio(pr[0], o, 3, &out)) && out.started == 1 && out.status[0] == STATUS_INVALID_PARAMETER &&
              out.status[2] == STATUS_DEVICE_BUSY, "cores: 0x%08x 0x%08x", (unsigned)out.status[0], (unsigned)out.status[2]);
        finish(pr[1], o[1].j, 1000);
    }
    /* the frame itself */
    for (k = 0; k < 9; k++) {
        ULONG len = sizeof(in);

        memset(&in, 0, sizeof(in));
        in.version = RKNPU_MCDM_TRIO_VERSION;
        in.count = 1;
        in.job[0].device = pr[0]->id;
        in.job[0].off = sizeof(in);
        switch (k) {
        case 0: in.version = 2; break;
        case 1: in.count = 0; break;
        case 2: in.count = 4; break;
        case 3: in.job[0].off = 8; break;
        case 4: in.job[0].off = sizeof(in) + 4; break;
        case 5: in.job[0].off = 0xFFFFFFF8u; break;
        case 6: in.job[0].len = 0xFFFFFFF8u; break;
        case 7: in.job[0].device = 0; break;
        default: len = 32; break;
        }
        CHECK(!NT_SUCCESS(escape(pr[0], IOCTL_RKNPU_MCDM_TRIO, &in, len, &out, sizeof(out))), "frame %u was taken", k);
    }
    in.job[0].len = 0;      /* well formed, with no job in it */
    in.job[0].device = pr[0]->id;
    CHECK(NT_SUCCESS(escape(pr[0], IOCTL_RKNPU_MCDM_TRIO, &in, sizeof(in), &out, sizeof(out))) && out.started == 0 &&
          out.status[0] == STATUS_INVALID_PARAMETER, "an empty job");
    good_round(1);
    prog_free(other);
    three_gone();
}

/* a job that fails on one core: told, that core reset before its next job, the others untouched */
static void c_one_fails(void)
{
    static const struct { int mode; int result; } m[] = {
        { J_FAULTS, RKNPU_JOB_MMU_FAULT }, { J_DMA_ERROR, RKNPU_JOB_DMA_ERROR }, { J_HANGS, RKNPU_JOB_TIMEOUT } };
    rknpu_mcdm_trio_out out;
    struct job *j;
    unsigned i, core;
    long long t0;
    int r;

    three(0, 1);
    for (i = 0; i < 3; i++)
        for (core = 0; core < 3; core++) {
            struct one o[3] = { { pr[0], 0, J_ENDS, 2, 0, NULL, NULL }, { pr[1], 1, J_ENDS, 2, 0, NULL, NULL },
                                { pr[2], 2, J_ENDS, 2, 0, NULL, NULL } };
            unsigned long resets = n_resets, k;

            o[core].mode = m[i].mode;
            t0 = now;
            trio(pr[0], o, 3, &out);
            CHECK(out.started == 3, "%u started", out.started);
            for (k = 0; k < 3; k++) {
                r = finish(pr[k], o[k].j, 2000000);
                CHECK(r == (k == core ? m[i].result : RKNPU_JOB_DONE), "core %lu says %d", k, r);
            }
            CHECK(now - t0 < (RKNPU_MCDM_TRIO_MAX_MS + 300) * 1000ll * MHZ, "only after %lld us", (now - t0) / MHZ);
            /* at once after it: started, or "busy" and by render, never on the core as it was left */
            {
                struct one a = { pr[core], core, J_ENDS, 1, 0, NULL, NULL };

                trio(pr[core], &a, 1, &out);
                if (out.started)
                    CHECK(finish(pr[core], a.j, 10000) == RKNPU_JOB_DONE, "the next one");
                else
                    CHECK(out.status[0] == STATUS_DEVICE_BUSY && NT_SUCCESS(render(pr[core], core, J_ENDS, &j)) &&
                          finish(pr[core], j, 10000) == RKNPU_JOB_DONE, "the next one, by render");
            }
            run_us(1000);
            CHECK(n_resets == resets + 1, "%lu resets", n_resets - resets);
            good_round(1);
        }
    /* and when the reset itself does not work: no job until one does */
    {
        struct one a = { pr[1], 1, J_FAULTS, 1, 0, NULL, NULL };

        dsm_fails = 1;
        trio(pr[1], &a, 1, &out);
        run_us(200000);
        a.mode = J_ENDS;
        trio(pr[1], &a, 1, &out);
        CHECK(out.started == 0, "a job on a core that would not reset");
        dsm_fails = 0;
        r = NT_SUCCESS(render(pr[1], 1, J_ENDS, &j)) ? finish(pr[1], j, 10000) : -2;
        CHECK(r == RKNPU_JOB_DONE, "after a reset that works: %d", r);
        good_round(1);
    }
    three_gone();
}

static int trio_wait(struct prog *d, const struct job *j, unsigned long long seq, ULONG ms)
{
    rknpu_mcdm_trio_wait_in in = { seq, j->core, ms };
    rknpu_mcdm_trio_wait_out out;

    return NT_SUCCESS(escape(d, IOCTL_RKNPU_MCDM_TRIO_WAIT, &in, sizeof(in), &out, sizeof(out))) ? (int)out.ended : -1;
}

/* the wait after the spin */
static void c_sleeping_wait(void)
{
    struct one o = { pr[0], 0, J_ENDS, 1, 0, NULL, NULL };
    rknpu_mcdm_trio_wait_in bad_in = { 1, 3, 10 };
    rknpu_mcdm_trio_wait_out wo;
    rknpu_mcdm_trio_out out;
    long long t0;

    three(0, 1);
    o.d = pr[0];
    trio(pr[0], &o, 1, &out);
    t0 = now;
    CHECK(trio_wait(pr[0], o.j, o.j->seq, 1000) == 1 && look(pr[0], o.j, NULL) == RKNPU_JOB_DONE, "the wait ended early");
    CHECK(now - t0 < 300 * MHZ, "the wait was late: %lld us", (now - t0) / MHZ);
    CHECK(trio_wait(pr[0], o.j, o.j->seq, 1000) == 1, "a job that has ended");
    o.mode = J_HANGS;
    trio(pr[0], &o, 1, &out);
    CHECK(trio_wait(pr[0], o.j, o.j->seq, 50) == 0 && look(pr[0], o.j, NULL) < 0, "a job that hangs");
    /* another device's wait, or for another job, is not about this one */
    CHECK(trio_wait(pr[1], o.j, o.j->seq, 50) == 1 && trio_wait(pr[0], o.j, o.j->seq + 1, 50) == 1, "somebody else's job");
    CHECK(trio_wait(pr[0], o.j, o.j->seq, 5000) == 1 && look(pr[0], o.j, NULL) == RKNPU_JOB_TIMEOUT, "it was not stopped");
    CHECK(!NT_SUCCESS(escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_WAIT, &bad_in, sizeof(bad_in), &wo, sizeof(wo))), "core 3");
    run_us(1000);
    good_round(1);
    three_gone();
}

/* dxgkrnl's jobs on the same core, its preemption and its resets */
static void c_with_dxgkrnl(void)
{
    struct one o = { NULL, 1, J_ENDS, 1, 0, NULL, NULL };
    rknpu_mcdm_trio_out out;
    struct job *j, *k;
    DXGKARG_QUERYENGINESTATUS qs;
    unsigned n;
    UINT was;

    three(0, 1);
    o.d = pr[1];
    /* one of its own runs: not now */
    CHECK(NT_SUCCESS(render(pr[1], 1, J_ENDS, &j)), "render");
    trio(pr[1], &o, 1, &out);
    CHECK(out.started == 0 && out.status[0] == STATUS_DEVICE_BUSY, "beside a job of dxgkrnl's");
    CHECK(finish(pr[1], j, 1000) == RKNPU_JOB_DONE, "its job");
    /* ours runs: its jobs wait their turn, and run by themselves */
    trio(pr[1], &o, 1, &out);
    CHECK(out.started == 1, "the core is free");
    render(pr[1], 1, J_ENDS, &j);
    render(pr[0], 1, J_ENDS, &k);
    CHECK(look(pr[1], o.j, NULL) < 0, "the case was not set up");
    CHECK(finish(pr[1], o.j, 1000) == RKNPU_JOB_DONE && finish(pr[1], j, 1000) == RKNPU_JOB_DONE &&
          finish(pr[0], k, 1000) == RKNPU_JOB_DONE, "in turn");
    /* a preemption is answered at once, whatever we do on the core */
    o.mode = J_HANGS;
    trio(pr[1], &o, 1, &out);
    render(pr[0], 1, J_ENDS, &k);
    was = vid[1].done;
    n = vid[1].preempts;
    preempt(1);
    CHECK(vid[1].preempts == n + 1, "the preemption waits for a job dxgkrnl does not know");
    vid_again(1, was);
    memset(&qs, 0, sizeof(qs));
    qs.NodeOrdinal = 1;
    NmQueryEngineStatus(ad, &qs);
    CHECK(qs.EngineStatus.Responsive, "the engine is not stuck");
    CHECK(finish(pr[1], o.j, 2000000) == RKNPU_JOB_TIMEOUT && finish(pr[0], k, 100000) == RKNPU_JOB_DONE, "after the hang");
    /* an engine reset, and an adapter's, stop ours too */
    for (n = 0; n < 2; n++) {
        ULONG c;

        run_us(1000);
        trio(pr[1], &o, 1, &out);
        CHECK(out.started == 1, "0x%08x", (unsigned)out.status[0]);
        render(pr[0], 1, J_ENDS, &k);
        if (n == 0) {
            engine_reset(1);
        } else {
            NmResetFromTimeout(ad);
            for (c = 0; c < NM_CORE_NODES; c++) {
                vid[c].done = vid[c].next;
                memset(vid[c].q, 0, sizeof(vid[c].q));
            }
            NmRestartFromTimeout(ad);
        }
        CHECK(look(pr[1], o.j, NULL) == RKNPU_JOB_TIMEOUT, "ours was not stopped");
        CHECK(n || finish(pr[0], k, 100000) == RKNPU_JOB_DONE, "its job, handed in again");
        k->seq = 0;
        good_round(1);
    }
    three_gone();
}

/* VidMm takes a heap while jobs run */
static NTSTATUS held_says;
static void other_cpu_submits(void)
{
    struct one o = { pr[1], 1, J_ENDS, 1, 0, NULL, NULL };
    rknpu_mcdm_trio_out out;

    trio(pr[1], &o, 1, &out);
    held_says = out.status[0];
}

static void c_evicted(void)
{
    struct one o[3];
    rknpu_mcdm_trio_out out;
    rknpu_mcdm_trio_info ti;
    long long t0;
    unsigned i, h;
    int r;

    three(0, 1);
    for (i = 0; i < 4; i++)
        for (h = 0; h < 2; h++) {
            struct heap *x = h ? pr[0]->b : pr[0]->a;
            unsigned k;

            for (k = 0; k < 3; k++)
                o[k] = (struct one){ pr[k], k, J_ENDS, 2, 0, NULL, NULL };
            if (i == 1)
                o[0].mode = J_HANGS;        /* the heap's own job hangs */
            if (i == 2)
                o[2].mode = J_HANGS;        /* another core's does */
            if (i == 3)
                o[0].mode = J_FAULTS;
            trio(pr[0], o, 3, &out);
            CHECK(out.started == 3, "%u started", out.started);
            t0 = now;
            heap_evict(x);                  /* drvsim.h: no page of a running job may go (n_used) */
            CHECK(!hw[0].running && !hw[1].running && !hw[2].running, "a job runs while pages go");
            CHECK(now - t0 < 400000ll * MHZ, "VidMm waited %lld us", (now - t0) / MHZ);
            for (k = 1; k < 3; k++) {
                r = look(pr[k], o[k].j, NULL);
                CHECK(r == (i == 2 && k == 2 ? RKNPU_JOB_TIMEOUT : RKNPU_JOB_DONE), "core %u: %d", k, r);
            }
            /* a job that names it: refused. The others run */
            for (k = 0; k < 3; k++)
                o[k].mode = J_ENDS;
            trio(pr[0], o + 1, 2, &out);
            CHECK(out.started == 2, "the other devices: %u", out.started);
            finish(pr[1], o[1].j, 1000);
            finish(pr[2], o[2].j, 1000);
            if (h) {        /* the outputs' heap: the CPU may still write the stream */
                struct prog *d = pr[0];
                struct heap keep = *d->b;

                d->b->pg = d->a->pg;        /* (job_make writes into it) */
                trio(d, o, 1, &out);
                d->b->pg = keep.pg;
                CHECK(out.started == 0 && out.status[0] == STATUS_ACCESS_VIOLATION, "0x%08x", (unsigned)out.status[0]);
            }
            heap_back(x);
            good_round(2);
        }
    /* and a job that comes while the pages are on their way */
    held_says = 0;
    on_inval = other_cpu_submits;
    {
        struct heap *x = pr[0]->b;

        heap_evict(x);
        CHECK(held_says == STATUS_DEVICE_BUSY, "0x%08x while a heap is unmapped", (unsigned)held_says);
        heap_back(x);
    }
    escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti));
    CHECK(ti.held_jobs >= 8 && ti.held_busy == 1 && ti.holds >= 9, "%u %u %u", ti.held_jobs, ti.held_busy, ti.holds);
    good_round(1);
    three_gone();
}

/* a process ends with jobs on every core; another one's go on */
static void c_exit(void)
{
    static const int modes[] = { J_ENDS, J_HANGS, J_FAULTS, J_DMA_ERROR };
    struct prog *other;
    rknpu_mcdm_trio_out out;
    unsigned i, k;
    long long t0;

    for (i = 0; i < 4; i++)
        for (k = 0; k < 2; k++) {
            struct one o[3];
            struct one a;
            int n;

            three(0, 1);
            other = prog_new(1, 1);
            for (n = 0; n < 3; n++)
                o[n] = (struct one){ pr[n], (ULONG)n, modes[i], 2, 0, NULL, NULL };
            trio(pr[0], o, k ? 2 : 3, &out);
            CHECK(out.started == (k ? 2u : 3u), "%u started", out.started);
            a = (struct one){ other, 2, J_ENDS, 3, 0, NULL, NULL };
            if (k) {
                trio(other, &a, 1, &out);
                CHECK(out.started == 1, "the other process's");
            }
            t0 = now;
            three_gone();       /* n_used: no page under a job */
            CHECK(now - t0 < 1000000ll * MHZ, "the process's end took %lld us", (now - t0) / MHZ);
            if (k)
                CHECK(finish(other, a.j, 1000) == RKNPU_JOB_DONE, "the other process's job");
            for (n = 0; n < 3; n++) {
                a = (struct one){ other, (ULONG)n, J_ENDS, 1, 0, NULL, NULL };
                trio(other, &a, 1, &out);
                CHECK(out.started == 1 && finish(other, a.j, 1000) == RKNPU_JOB_DONE, "core %d after it: 0x%08x", n,
                      (unsigned)out.status[0]);
            }
            prog_free(other);
        }
}

/* asleep, or the device stopped, with jobs on the cores */
static void c_sleep(void)
{
    struct one o[3];
    rknpu_mcdm_trio_out out;
    unsigned i, k;
    int r;

    three(0, 1);
    for (i = 0; i < 3; i++) {
        for (k = 0; k < 3; k++)
            o[k] = (struct one){ pr[k], k, k == i ? J_HANGS : J_ENDS, 2, 0, NULL, NULL };
        trio(pr[0], o, 3, &out);
        sleep_now();
        for (k = 0; k < 3; k++) {
            r = look(pr[k], o[k].j, NULL);
            CHECK(r == RKNPU_JOB_TIMEOUT, "core %u cut off: %d", k, r);
        }
        CHECK(!NT_SUCCESS(trio(pr[0], o, 3, &out)) && !out.started, "a job while asleep");
        heap_evict(pr[1]->b);
        run_us(300000);
        wake_up();
        heap_back(pr[1]->b);
        good_round(1);
    }
    for (k = 0; k < 3; k++)
        o[k] = (struct one){ pr[k], k, J_HANGS, 1, 0, NULL, NULL };
    trio(pr[0], o, 3, &out);
    stop_device();
    for (k = 0; k < 3; k++)
        CHECK(look(pr[k], o[k].j, NULL) == RKNPU_JOB_TIMEOUT, "core %u when the device stops", k);
    CHECK(!NT_SUCCESS(trio(pr[0], o, 3, &out)), "a job after the device stopped");
    three_gone();
}

/* ---- the accounting packet ---- */

static void infos(rknpu_mcdm_trio_info *ti)
{
    if (!NT_SUCCESS(escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, ti, sizeof(*ti))))
        die("TRIO_INFO");
}

/* core 1 works for about ms milliseconds */
static void work(unsigned ms)
{
    struct one o = { pr[1], 1, J_ENDS, 2, 0, NULL, NULL };
    rknpu_mcdm_trio_out out;
    unsigned i;

    for (i = 0; i < ms * 5; i++) {
        trio(pr[1], &o, 1, &out);
        if (!out.started || finish(pr[1], o.j, 1000) != RKNPU_JOB_DONE) {
            CHECK(0, "a job beside the packet: 0x%08x", (unsigned)out.status[0]);
            return;
        }
    }
}
/* how long core 1's packet lasts from here, us */
static long long lasts(long long most)
{
    long long t0 = now;

    while (ad->Node[1].S.Acct && now - t0 < most * MHZ)
        run_us(10);
    return (now - t0) / MHZ;
}

static void c_acct(void)
{
    rknpu_mcdm_trio_info ti, t2;
    rknpu_mcdm_trio_out out;
    struct one o;
    struct job *j;
    DXGKARG_QUERYENGINESTATUS qs;
    long long t, busy;
    UINT was;
    unsigned i, n;

    three(0, 1);
    pr[1]->cx[1] = NULL;
    /* nothing to say: over at once */
    CHECK(NT_SUCCESS(acct(pr[1], 1)) && !ad->Node[1].S.Acct && vid[1].done == vid[1].next, "a packet with nothing to say");
    work(1);
    acct(pr[1], 1);
    CHECK(vid[1].done == vid[1].next, "one with too little");
    /* as long as the jobs ran, no longer, and the next ones run beside it */
    work(20);
    busy = hw_busy[1];
    t = now;
    acct(pr[1], 1);
    CHECK(ad->Node[1].S.Acct, "20 ms and no packet");
    memset(&qs, 0, sizeof(qs));
    qs.NodeOrdinal = 1;
    NmQueryEngineStatus(ad, &qs);
    CHECK(qs.EngineStatus.Responsive, "a node that counts is not stuck");
    work(5);
    CHECK(ad->Node[1].S.Acct && now - t > 5000 * MHZ, "the packet ended with the first job");
    lasts(100000);
    t = (now - t) / MHZ;
    CHECK(t > busy / MHZ - 2500 && t < busy / MHZ, "%lld us for %lld us of work", t, busy / MHZ);
    infos(&ti);
    CHECK(ti.acct_packets[1] == 1 && ti.acct_empty[1] == 2 && ti.acct_cut[1] == 0 && ti.told_us[1] <= ti.ran_us[1] &&
          !ti.acct_packets[0] && !ti.acct_packets[2], "%u %u %u", ti.acct_packets[1], ti.acct_empty[1], ti.acct_cut[1]);
    /* ten in a row: what dxgkrnl saw is what the core did, a little less */
    for (i = 0; i < 10; i++) {
        work(20);
        acct(pr[1], 1);
    }
    lasts(200000);
    infos(&ti);
    CHECK(ti.ran_us[1] * (unsigned)MHZ <= (unsigned long long)hw_busy[1] + 2000u * MHZ &&
          ti.ran_us[1] + 2000 >= (unsigned long long)hw_busy[1] / MHZ, "ran %llu, the core %lld", ti.ran_us[1], hw_busy[1] / MHZ);
    CHECK(vid[1].ran <= hw_busy[1] && vid[1].ran > hw_busy[1] - 5000 * MHZ, "dxgkrnl saw %lld us of %lld", vid[1].ran / MHZ,
          hw_busy[1] / MHZ);
    /* a rendered job, a preemption, a reset, a sleep, its process's end, its device's */
    for (i = 0; i < 7; i++) {
        work(20);
        infos(&ti);
        acct(pr[1], 1);
        run_us(1000);
        CHECK(ad->Node[1].S.Acct, "case %u was not set up", i);
        t = now;
        was = vid[1].done;
        switch (i) {
        case 0:
            render(pr[0], 1, J_ENDS, &j);
            CHECK(!ad->Node[1].S.Acct && finish(pr[0], j, 1000) == RKNPU_JOB_DONE && now - t < 400 * MHZ, "the job waited");
            j->seq = 0;
            break;
        case 1:
            n = vid[1].preempts;
            preempt(1);
            CHECK(vid[1].preempts == n + 1 && vid[1].done == was + 1, "a preemption");
            vid_again(1, vid[1].done);
            break;
        case 2:
            engine_reset(1);
            CHECK(ad->Node[1].S.LastAborted == was + 1 && vid[1].done == was + 1 && !n_resets, "a reset: a core was reset");
            break;
        case 3:
            sleep_now();
            CHECK(vid[1].done == was + 1, "a sleep");
            acct(pr[1], 1);
            CHECK(!ad->Node[1].S.Acct && vid[1].done == vid[1].next, "a packet while asleep");
            wake_up();
            break;
        case 4:
            cur = &procs[1];
            notify(NULL, NULL, FALSE);
            CHECK(ad->Node[1].S.Acct, "another process's end");
            cur = &procs[0];
            notify(NULL, NULL, FALSE);
            break;
        case 5:
            escape(pr[0], IOCTL_RKNPU_MCDM_ACCT_END, NULL, 0, NULL, 0);
            CHECK(ad->Node[1].S.Acct, "another device's");
            escape(pr[1], IOCTL_RKNPU_MCDM_ACCT_END, NULL, 0, NULL, 0);
            break;
        default:        /* the next one: the rest is its */
            acct(pr[1], 1);
            CHECK(vid[1].done == was + 1 && ad->Node[1].S.Acct, "two at once");
            lasts(200000);
            break;
        }
        CHECK(!ad->Node[1].S.Acct && (i == 6 || now - t < 400 * MHZ), "case %u: it did not end", i);
        infos(&t2);
        CHECK(t2.acct_cut[1] == ti.acct_cut[1] + 1, "case %u: %u cut", i, t2.acct_cut[1] - ti.acct_cut[1]);
        /* the rest is not lost */
        if (i != 6) {
            acct(pr[1], 1);
            CHECK(lasts(200000) > 15000, "case %u: the rest was lost", i);
        }
    }
    /* a job that ran a second: no packet near the TDR's time, and the old part dropped */
    o = (struct one){ pr[1], 1, J_HANGS, 1, 0, NULL, NULL };
    trio(pr[1], &o, 1, &out);
    finish(pr[1], o.j, 2000000);
    run_us(1000);
    acct(pr[1], 1);
    t = lasts(2000000);
    CHECK(t <= RKNPU_MCDM_ACCT_MAX_US + 20 && t > RKNPU_MCDM_ACCT_MAX_US - 1000, "%lld us", t);
    acct(pr[1], 1);
    t = lasts(2000000);
    CHECK(t > RKNPU_MCDM_ACCT_MAX_US - 1000, "then %lld us", t);
    for (i = 0; i < 12; i++) {          /* and the rest with the next ones */
        acct(pr[1], 1);
        lasts(2000000);
    }
    infos(&ti);
    CHECK(ti.told_us[1] + ti.dropped_us[1] + 5000 > ti.ran_us[1] && ti.dropped_us[1] > 1000 && ti.dropped_us[1] < 100000, "%llu dropped", ti.dropped_us[1]);
    /* a timer far too late: counted, and made up for, not repeated */
    work(20);
    timer_late = 10000 * MHZ;
    acct(pr[1], 1);
    lasts(200000);
    timer_late = 0;
    infos(&ti);
    CHECK(ti.acct_late_us[1] >= 9900, "%u us late", ti.acct_late_us[1]);
    work(5);
    acct(pr[1], 1);
    CHECK(!ad->Node[1].S.Acct, "said twice");
    infos(&ti);
    CHECK(ti.told_us[1] <= ti.ran_us[1] + 10000, "told %llu of %llu", ti.told_us[1], ti.ran_us[1]);
    /* wrong ones */
    {
        rknpu_mcdm_acct c = { RKNPU_MCDM_ACCT_MAGIC, RKNPU_MCDM_TRIO_VERSION, 0, 0 };

        CHECK(!NT_SUCCESS(render_cmd(pr[1], 1, &c, sizeof(c), NULL, 0)), "another core's");
        c.core = 1;
        c.reserved = 1;
        CHECK(!NT_SUCCESS(render_cmd(pr[1], 1, &c, sizeof(c), NULL, 0)), "a field that is not 0");
    }
    /* the device stops while one lasts */
    work(20);
    acct(pr[1], 1);
    stop_device();
    CHECK(!ad->Node[1].S.Acct && vid[1].done == vid[1].next, "the device stopped");
    three_gone();
}

/* RKNPU_MCDM_JOB_CHAIN: a job's tasks from one start */
static void c_chain(void)
{
    static const struct { unsigned cap, tasks, starts, chains; int spoil; } t[] = {
        { 4, 1, 1, 0, 0 }, { 4, 2, 1, 1, 0 }, { 4, 3, 1, 1, 0 }, { 2, 3, 2, 1, 0 }, { 1, 3, 3, 0, 0 }, { 64, 3, 1, 1, 0 },
        { 4, 3, 3, 0, NO_TAIL },
    };
    static const struct { int first, last, result; unsigned done; } f[] = {
        { J_FAULTS, J_ENDS, RKNPU_JOB_MMU_FAULT, 0 }, { -1, J_FAULTS, RKNPU_JOB_MMU_FAULT, 0 },
        { J_DMA_ERROR, J_ENDS, RKNPU_JOB_DMA_ERROR, 0 }, { -1, J_DMA_ERROR, RKNPU_JOB_DMA_ERROR, 0 },
        { J_HANGS, J_ENDS, RKNPU_JOB_TIMEOUT, 0 }, { -1, J_HANGS, RKNPU_JOB_TIMEOUT, 0 },
    };
    rknpu_mcdm_trio_info ti;
    rknpu_mcdm_trio_out out;
    struct job *j;
    unsigned i, k;
    unsigned long s0, c0;
    int r;

    three(0, 1);
    for (i = 0; i < ARRAYSIZE(t); i++)
        for (k = 0; k < 2; k++) {
            struct one o = { pr[1], 1, J_ENDS, t[i].tasks, t[i].spoil, NULL, NULL };

            chain_of = t[i].cap;
            s0 = n_starts;
            c0 = n_chains;
            if (k == 0) {
                trio(pr[1], &o, 1, &out);
                j = o.j;
            } else {
                render_n(pr[1], 1, J_ENDS, t[i].tasks, t[i].spoil, &j);
            }
            r = finish(pr[1], j, 2000);
            CHECK(r == RKNPU_JOB_DONE && status_of(pr[1], j)->tasks_done == t[i].tasks, "case %u: %d, %u of %u tasks", i, r,
                  status_of(pr[1], j)->tasks_done, t[i].tasks);
            CHECK(n_starts == s0 + t[i].starts && n_chains == c0 + t[i].chains &&
                  status_of(pr[1], j)->isr_count == t[i].starts, "case %u: %lu starts, %lu chains, %u interrupts", i,
                  n_starts - s0, n_chains - c0, status_of(pr[1], j)->isr_count);
        }
    escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti));
    CHECK(ti.chains == n_chains && ti.chain_not == 2 && ti.chain_early == 0, "%u %u %u", ti.chains, ti.chain_not, ti.chain_early);
    /* every task's end raises the interrupt: only the chain's end is its end */
    chain_of = 4;
    chain_tells = 1;
    good_round(3);
    good_round(2);
    escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti));
    CHECK(ti.chain_early == 9 && ti.chain_status != 0xF000, "%u early, 0x%x", ti.chain_early, ti.chain_status);
    chain_tells = 0;
    /* NpuChain 0, NpuTrio 0: not offered, and not done for one that asks all the same */
    {
        struct one o = { pr[1], 1, J_ENDS, 3, 0, NULL, NULL };
        rknpu_mcdm_info mi;

        ad->ChainOn = FALSE;
        c0 = n_chains;
        good_round(3);
        render_n(pr[1], 1, J_ENDS, 3, 0, &j);
        CHECK(finish(pr[1], j, 2000) == RKNPU_JOB_DONE && n_chains == c0, "chains with NpuChain 0");
        escape(pr[0], IOCTL_RKNPU_MCDM_INFO, NULL, 0, &mi, sizeof(mi));
        CHECK(!(mi.caps & RKNPU_MCDM_CAP_CHAIN) && (mi.caps & RKNPU_MCDM_CAP_TRIO), "caps 0x%x", mi.caps);
        ad->ChainOn = TRUE;
        ad->TrioOn = FALSE;
        CHECK(trio(pr[1], &o, 1, &out) == STATUS_NOT_SUPPORTED && !out.started, "MCDM_TRIO with NpuTrio 0");
        escape(pr[0], IOCTL_RKNPU_MCDM_INFO, NULL, 0, &mi, sizeof(mi));
        CHECK((mi.caps & RKNPU_MCDM_CAP_CHAIN) && !(mi.caps & (RKNPU_MCDM_CAP_TRIO | RKNPU_MCDM_CAP_ACCT)), "caps 0x%x", mi.caps);
        ad->TrioOn = TRUE;
    }
    /* user mode may not link, whether the driver would or not */
    for (i = 0; i < 4; i++) {
        struct one o = { pr[1], 1, J_ENDS, 2, i & 1 ? BAD_LINK : BAD_MORE, NULL, NULL };

        chain_of = i & 2 ? 4 : 0;
        s0 = n_starts;
        trio(pr[1], &o, 1, &out);
        CHECK(out.status[0] == STATUS_ACCESS_VIOLATION && n_starts == s0, "a link of its own: 0x%08x", (unsigned)out.status[0]);
    }
    /* the program writes its stream while the job runs: the NPU has the copy */
    {
        struct one o = { pr[1], 1, J_ENDS, 3, 0, NULL, NULL };

        chain_of = 4;
        trio(pr[1], &o, 1, &out);
        memset(heap_cpu(pr[1]->a) + at_stream((unsigned)(o.j->seq % SLOTS), 0), 0xFF, 192);
        RknpuDcClean(heap_cpu(pr[1]->a), 65536);
        CHECK(finish(pr[1], o.j, 2000) == RKNPU_JOB_DONE, "its own stream reached the NPU");
    }
    /* a failure anywhere in a chain is the whole job's, and the core is reset */
    for (i = 0; i < ARRAYSIZE(f); i++) {
        struct one o = { pr[1], 1, f[i].last, 3, 0, NULL, NULL };
        unsigned long resets = n_resets;
        long long t0 = now;

        first_mode = f[i].first;
        trio(pr[1], &o, 1, &out);
        first_mode = -1;
        r = finish(pr[1], o.j, 2000000);
        CHECK(r == f[i].result && status_of(pr[1], o.j)->tasks_done == f[i].done, "failure %u: %d, %u tasks", i, r,
              status_of(pr[1], o.j)->tasks_done);
        CHECK(now - t0 < (RKNPU_MCDM_TRIO_MAX_MS + 300) * 1000ll * MHZ, "after %lld us", (now - t0) / MHZ);
        run_us(1000);
        CHECK(n_resets == resets + 1, "%lu resets", n_resets - resets);
        good_round(3);
    }
    /* cut off in the middle: VidMm, a sleep, dxgkrnl's reset of a rendered one */
    {
        struct one o = { pr[1], 1, J_ENDS, 3, 0, NULL, NULL };

        trio(pr[1], &o, 1, &out);
        run_us(150);
        heap_evict(pr[1]->b);
        heap_back(pr[1]->b);
        CHECK(look(pr[1], o.j, NULL) == RKNPU_JOB_DONE, "VidMm waits for the whole chain");
        trio(pr[1], &o, 1, &out);
        run_us(150);
        sleep_now();
        CHECK(look(pr[1], o.j, NULL) == RKNPU_JOB_TIMEOUT, "cut off by a sleep");
        wake_up();
        good_round(3);
        first_mode = J_HANGS;
        render_n(pr[1], 1, J_ENDS, 3, 0, &j);
        first_mode = -1;
        run_us(150);
        engine_reset(1);
        CHECK(look(pr[1], j, NULL) == RKNPU_JOB_TIMEOUT, "dxgkrnl's reset in a chain");
        escape(pr[0], IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, &ti, sizeof(ti));
        CHECK(ti.chain_stops == 3, "%u stopped inside a chain", ti.chain_stops);
        good_round(3);
    }
    three_gone();
}

/* ---- anything, in any order --------------------------------------------------- */

static unsigned long max_steps = 6000;
static unsigned long long rnd_state;
static ULONG rnd(ULONG n)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 7;
    rnd_state ^= rnd_state << 17;
    return (ULONG)(rnd_state >> 20) % n;
}

/* what a CPU's caches do by themselves: a dirty line goes out, a clean one is
 * forgotten and read again */
static void cache_noise(void)
{
    unsigned i, k;

    for (i = 0; i < ARRAYSIZE(heaps); i++)
        if (heaps[i] && heaps[i]->mapped && heaps[i]->cached)
            for (k = 0; k < 40; k++)
                line_inval((size_t)heaps[i]->pg * 4096 + rnd(heaps[i]->pages * 4096 / LINE) * LINE);
}

static void c_random(void)
{
    struct prog *p[6] = { NULL };
    unsigned long accts = 0, steps, ran = 0, done = 0, failed = 0, renders = 0, busy = 0, asleep = 0, killed = 0, moved = 0;
    unsigned i, k, s;

    for (steps = 0; steps < max_steps && !bad; steps++) {
        struct prog *d;

        i = rnd(6);
        d = p[i];
        chain_of = rnd(5);
        chain_tells = rnd(4) == 0;
        if (asleep && --asleep == 0)
            wake_up();
        if (!d) {
            p[i] = prog_new((int)(i / 3), rnd(4) != 0);
            continue;
        }
        cache_noise();
        k = rnd(40);
        if (k == 0 && rnd(3) == 0 && !asleep) {
            prog_free(d);
            p[i] = NULL;
            killed++;
        } else if (k == 1 && !asleep && rnd(4) == 0) {
            sleep_now();
            asleep = 1 + rnd(5);
        } else if (!asleep && (!d->a->mapped || !d->b->mapped) && rnd(4) == 0) {
            heap_back(d->a);
            heap_back(d->b);
        } else if (k < 3 && !asleep) {
            heap_evict(rnd(2) ? d->a : d->b);
            moved++;
        } else if (k == 4 && !asleep) {
            ULONG node = rnd(3);
            UINT was = vid[node].done;

            if (!vid[node].preempt) {
                preempt(node);
                for (s = 0; vid[node].preempt && s < 100; s++)
                    run_us(50);
                if (vid[node].preempt)      /* its job hangs */
                    engine_reset(node);
                else
                    vid_again(node, was);
            }
        } else if (k == 7 && d->p >= 0) {
            ULONG core = rnd(3), q = 0;

            for (s = 0; s < ARRAYSIZE(vid[core].q); s++)
                q += (ULONG)vid[core].q[s].live;
            if (q < 4 && !asleep) {
                acct(d, core);
                accts++;
            }
        } else if (k == 5 && !asleep && rnd(4) == 0) {
            engine_reset(rnd(3));
        } else if (k == 6) {
            dsm_fails = rnd(6) == 0;
            mmu_survives = (int)rnd(2);
        } else if (k < 14) {
            run_us(rnd(300));
        } else if (k == 14 && rnd(10) == 0) {
            run_us((RKNPU_MCDM_TRIO_MAX_MS + 200) * 1000ll);
        } else if (k < 20 && !asleep && d->a->mapped && d->b->mapped) {
            struct job *j, *old = &d->j[(d->seq + 1) % SLOTS];
            ULONG core = rnd(3), q = 0;

            for (s = 0; s < ARRAYSIZE(vid[core].q); s++)
                q += (ULONG)vid[core].q[s].live;
            if (old->seq || q > 3)
                continue;
            /* without NpuPerProcess a dxgkrnl job behind one that failed starts
             * before the reset (nmqueue.h nmq_complete), as it always did: not
             * what is looked at here */
            if (NT_SUCCESS(render(d, core, rnd(30) || !per_process ? J_ENDS : J_FAULTS, &j)))
                renders++;
        } else if (!asleep) {
            struct one o[3];
            rknpu_mcdm_trio_out out;
            unsigned n = 0, base = i / 3 * 3;

            for (s = 0; s < 3; s++) {
                struct prog *e = p[base + s];

                if (!e || !e->a->mapped || !e->b->mapped || e->j[(e->seq + 1) % SLOTS].seq || rnd(6) == 0)
                    continue;
                k = rnd(120);
                o[n++] = (struct one){ e, s, k == 0 ? J_HANGS : k == 1 ? J_FAULTS : k == 2 ? J_DMA_ERROR : J_ENDS,
                                       1 + rnd(TASKS), 0, NULL, NULL };
            }
            if (n && NT_SUCCESS(trio(o[rnd(n)].d, o, n, &out))) {
                ran += out.started;
                busy += n - out.started;
                for (s = 0; s < n; s++)
                    CHECK(NT_SUCCESS(out.status[s]) || out.status[s] == STATUS_DEVICE_BUSY || dsm_fails ||
                          out.status[s] == STATUS_DEVICE_HARDWARE_ERROR, "0x%08x", (unsigned)out.status[s]);
            }
        }
        /* collect what has ended, in whatever order */
        for (i = 0; i < 6; i++)
            for (s = 0; p[i] && s < SLOTS; s++) {
                struct job *j = &p[i]->j[s];
                int r;

                if (!j->seq || !p[i]->a->mapped || !p[i]->b->mapped || rnd(3) == 0)
                    continue;
                r = look(p[i], j, NULL);
                if (r < 0)
                    continue;
                done += r == RKNPU_JOB_DONE;
                failed += r != RKNPU_JOB_DONE;
                j->seq = 0;
            }
    }
    if (asleep)
        wake_up();
    dsm_fails = 0;
    vid_idle();
    run_us((RKNPU_MCDM_TRIO_MAX_MS + 200) * 1000ll);
    for (i = 0; i < 6; i++) {
        if (!p[i])
            continue;
        if (!p[i]->a->mapped)
            heap_back(p[i]->a);
        if (!p[i]->b->mapped)
            heap_back(p[i]->b);
        /* every job got its status, however it ended */
        for (s = 0; s < SLOTS; s++)
            CHECK(!p[i]->j[s].seq || look(p[i], &p[i]->j[s], NULL) >= 0, "job %llu of device %u has no status",
                  p[i]->j[s].seq, i);
        prog_free(p[i]);
    }
    CHECK(accts > 50, "%lu accounting packets", accts);
    for (i = 0; i < 3; i++) {
        const NM_TRIO *tr = &ad->Node[i].Trio;

        CHECK(tr->Told <= tr->Ran && !ad->Node[i].S.Acct, "core %u: told %lld of %lld us", i, tr->Told / MHZ, tr->Ran / MHZ);
    }
    CHECK(ran > max_steps / 12 && done > max_steps / 8, "only %lu ran and %lu were right", ran, done);
    if (verbose || max_steps > 6000)
        printf("  %lu trio jobs, %lu busy, %lu renders; %lu right, %lu failed; %lu kills, %lu heap moves, %lu resets\n", ran,
               busy, renders, done, failed, killed, moved, n_resets);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        { "three jobs in one escape", c_plain },
        { "a clean or an invalidation left out is seen", c_stale },
        { "wrong names and wrong commands", c_refused },
        { "a job that fails on one core", c_one_fails },
        { "the wait that sleeps, and the time limit", c_sleeping_wait },
        { "beside dxgkrnl's jobs, preemption, resets", c_with_dxgkrnl },
        { "VidMm takes a heap", c_evicted },
        { "a process ends with jobs running", c_exit },
        { "sleep, and the device stops", c_sleep },
        { "the accounting packet", c_acct },
        { "a job's tasks in chains", c_chain },
        { "random steps", c_random },
    };
    unsigned long long seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
    unsigned per, i, failed = 0, ran = 0;
    char name[128];

    if (argc > 2)
        max_steps = strtoul(argv[2], NULL, 0);
    verbose = getenv("DRVTEST_VERBOSE") != NULL;
    setvbuf(stdout, NULL, _IOLBF, 0);
    ram = aligned_alloc(4096, (size_t)PAGES * 4096);
    cache = aligned_alloc(4096, (size_t)PAGES * 4096);
    clean = aligned_alloc(4096, (size_t)PAGES * 4096);
    if (!ram || !cache || !clean || !NT_SUCCESS(NpuMapNotifyStart()))
        return 1;
    memset(cache, 0, (size_t)PAGES * 4096);
    memset(clean, 0, (size_t)PAGES * 4096);
    pthread_mutex_lock(&baton);
    for (per = 0; per < 2; per++)
        for (i = 0; i < ARRAYSIZE(cases); i++) {
            snprintf(name, sizeof(name), "NpuPerProcess %u: %s", per, cases[i].name);
            now_case = name;
            rnd_state = seed * 0x9E3779B97F4A7C15ull + per + 1;
            bad = 0;
            sim_start((int)per);
            cases[i].fn();
            sim_stop();
            failed += bad != 0;
            ran++;
        }
    NpuMapNotifyStop();
    printf("triotest: %u of %u cases passed\n", ran - failed, ran);
    return failed != 0;
}
#endif /* TRIOTEST_LIB */
