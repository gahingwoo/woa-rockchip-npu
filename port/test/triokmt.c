/*
 * triokmt.c - Windows for xport_d3dkmt.c on the host: the D3DKMT thunks over
 *             the driver's own code (triosim.h), and rknpu_xport.h's calls as
 *             xport_win.c makes them for CHARSIU_NPU_TRANSPORT=mcdm
 *
 * So device_rknpu.c, xport_d3dkmt.c, trio.c, command.c and m3.c run together,
 * in one thread, on a made-up NPU and a made-up clock. TRIOSIM_EVICT=N: VidMm
 * takes every heap before one in N calls of a thunk that starts a job, if the
 * last one was not refused (twice in a row is not something the transport has
 * to bear).
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3dkmt_min.h"
#include "rknpu_xport.h"
#include "xport_d3dkmt.h"
#include "triosim.h"

static void stop(const char *what)
{
    fprintf(stderr, "triokmt: %s\n", what);
    abort();
}

/* ---- Windows --------------------------------------------------------------- */

void AcquireSRWLockExclusive(SRWLOCK *l)
{
    if (l->Held)
        stop("a lock taken twice by the same thread");
    l->Held = -1;
}
void ReleaseSRWLockExclusive(SRWLOCK *l)
{
    if (l->Held != -1)
        stop("a lock given back that was not taken");
    l->Held = 0;
}
void AcquireSRWLockShared(SRWLOCK *l)
{
    if (l->Held < 0)
        stop("a lock taken twice by the same thread");
    l->Held++;
}
void ReleaseSRWLockShared(SRWLOCK *l)
{
    if (l->Held <= 0)
        stop("a lock given back that was not taken");
    l->Held--;
}
BOOL InitOnceExecuteOnce(INIT_ONCE *o, BOOL (*fn)(PINIT_ONCE, PVOID, PVOID *), PVOID p, PVOID *ctx)
{
    if (!o->Done) {
        o->Done = 1;
        return fn(o, p, ctx);
    }
    return TRUE;
}

struct event { int set; };
static struct signal { unsigned ctx, at; volatile UINT64 *where; UINT64 value; int live; } sig[256];
static struct { volatile UINT64 *where; UINT64 value; struct event *e; int live; } waits[16];

/* fences that have passed, and the events that wait for them */
static void signals(void)
{
    unsigned i;

    for (i = 0; i < sizeof(sig) / sizeof(sig[0]); i++)
        if (sig[i].live && sim_last_done(sig[i].ctx) >= sig[i].at) {
            if (*sig[i].where < sig[i].value)
                *sig[i].where = sig[i].value;
            sig[i].live = 0;
        }
    for (i = 0; i < sizeof(waits) / sizeof(waits[0]); i++)
        if (waits[i].live && *waits[i].where >= waits[i].value) {
            waits[i].e->set = 1;
            waits[i].live = 0;
        }
}
static void run(unsigned us)
{
    sim_run(us);
    signals();
}

BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 10000000; return TRUE; }
BOOL QueryPerformanceCounter(LARGE_INTEGER *c) { c->QuadPart = (long long)sim_ticks(); return TRUE; }
void Sleep(DWORD ms) { run(ms ? ms * 1000 : 1); }
BOOL SwitchToThread(void) { run(1); return TRUE; }
void YieldProcessor(void) { run(1); }

HANDLE CreateEventW(void *sa, BOOL manual, BOOL state, const void *name)
{
    struct event *e = calloc(1, sizeof(*e));

    (void)sa, (void)manual, (void)name;
    e->set = state;
    return e;
}
BOOL CloseHandle(HANDLE h) { free(h); return TRUE; }
DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    struct event *e = h;
    unsigned long long end = sim_ticks() + ms * 10000ull;

    while (!e->set) {
        if (sim_ticks() >= end)
            return WAIT_TIMEOUT;
        run(10);
    }
    e->set = 0;
    return 0;
}

/* ---- the thunks ------------------------------------------------------------- */

static unsigned evict_every, calls;
static int refused;             /* the last of these calls: what follows is the transport's second try */
static void maybe_evict(void)
{
    if (evict_every && ++calls % evict_every == 0 && !refused)
        sim_evict_all();
}

static LONG t_EnumAdapters3(void *p)
{
    KMT_ENUMADAPTERS3 *e = p;

    memset(e->pAdapters, 0, sizeof(*e->pAdapters));
    e->pAdapters[0].hAdapter = 1;
    e->pAdapters[0].AdapterLuid.LowPart = 77;
    e->NumAdapters = 1;
    return 0;
}
static LONG t_nothing(void *p) { (void)p; return 0; }
static LONG t_OpenAdapterFromLuid(void *p) { ((KMT_OPENADAPTERFROMLUID *)p)->hAdapter = 1; return 0; }
static LONG t_QueryAdapterInfo(void *p)
{
    *(UINT *)((KMT_QUERYADAPTERINFO *)p)->pPrivateDriverData = KMT_AT_COMPUTE_ONLY;
    return 0;
}
static LONG t_CreateDevice(void *p) { ((KMT_CREATEDEVICE *)p)->hDevice = sim_device(); return 0; }
static LONG t_DestroyDevice(void *p) { sim_device_end(((KMT_DESTROYDEVICE *)p)->hDevice); return 0; }
static LONG t_Escape(void *p)
{
    KMT_ESCAPE *e = p;
    LONG st;

    if (((rknpu_escape_hdr *)e->pPrivateDriverData)->ioctl == IOCTL_RKNPU_MCDM_TRIO)
        maybe_evict();
    st = sim_escape(e->hDevice, e->pPrivateDriverData, e->PrivateDriverDataSize);
    if (((rknpu_escape_hdr *)e->pPrivateDriverData)->ioctl == IOCTL_RKNPU_MCDM_TRIO) {
        const rknpu_escape_hdr *eh = e->pPrivateDriverData;
        const rknpu_mcdm_trio_out *o = (const void *)((const char *)eh + rknpu_escape_out_off(eh->in_len));

        refused = eh->status < 0 || o->started != ((const rknpu_mcdm_trio_in *)(eh + 1))->count;
    }
    signals();
    return st;
}

struct ctx { unsigned char cmd[4096]; KMT_ALLOCATIONLIST al[256]; KMT_PATCHLOCATIONLIST pl[256]; };
static struct ctx *ctxs[256];
static LONG t_CreateContext(void *p)
{
    KMT_CREATECONTEXT *c = p;
    struct ctx *x = aligned_alloc(16, (sizeof(*x) + 15) & ~(size_t)15);

    c->hContext = sim_context(c->hDevice, c->NodeOrdinal) + 1;
    ctxs[c->hContext] = x;
    c->pCommandBuffer = x->cmd;
    c->CommandBufferSize = sizeof(x->cmd);
    c->pAllocationList = x->al;
    c->AllocationListSize = 256;
    c->pPatchLocationList = x->pl;
    c->PatchLocationListSize = 256;
    return 0;
}
static LONG t_DestroyContext(void *p)
{
    unsigned h = ((KMT_DESTROYCONTEXT *)p)->hContext;

    sim_context_end(h - 1);
    signals();
    free(ctxs[h]);
    ctxs[h] = NULL;
    return 0;
}
static LONG t_Render(void *p)
{
    KMT_RENDER *r = p;
    struct ctx *x = ctxs[r->hContext];
    unsigned h[256], i;
    LONG st;

    maybe_evict();
    for (i = 0; i < r->AllocationCount; i++)
        h[i] = x->al[i].hAllocation;
    st = sim_render(r->hContext - 1, x->cmd, r->CommandLength, h, r->AllocationCount);
    refused = st < 0;
    signals();
    r->pNewCommandBuffer = x->cmd;
    r->pNewAllocationList = x->al;
    r->pNewPatchLocationList = x->pl;
    return st;
}
static LONG t_CreateAllocation2(void *p)
{
    KMT_CREATEALLOCATION *c = p;

    c->pAllocationInfo2->hAllocation = sim_heap(c->hDevice, c->pAllocationInfo2->pPrivateDriverData, 0);
    return 0;
}
static LONG t_DestroyAllocation(void *p)
{
    KMT_DESTROYALLOCATION *d = p;
    unsigned i;

    for (i = 0; i < d->AllocationCount; i++)
        sim_heap_end(d->hDevice, d->phAllocationList[i]);
    signals();
    return 0;
}
static LONG t_Lock2(void *p) { ((KMT_LOCK2 *)p)->pData = sim_heap_cpu(((KMT_LOCK2 *)p)->hAllocation); return 0; }

static UINT64 fences[256];
static unsigned nfences;
static LONG t_CreateSynchronizationObject2(void *p)
{
    KMT_CREATESYNCOBJECT2 *c = p;

    c->hSyncObject = ++nfences % 255 + 1;
    fences[c->hSyncObject] = 0;
    c->Info.u.MonitoredFence.FenceValueCPUVirtualAddress = &fences[c->hSyncObject];
    return 0;
}
static LONG t_SignalSynchronizationObjectFromGpu(void *p)
{
    KMT_SIGNALFROMGPU *s = p;
    unsigned i;

    for (i = 0; i < 256 && sig[i].live; i++)
        ;
    if (i == 256)
        stop("too many signals");
    sig[i].ctx = s->hContext - 1;
    sig[i].at = sim_last_in(s->hContext - 1);
    sig[i].where = &fences[s->ObjectHandleArray[0]];
    sig[i].value = s->u.MonitoredFenceValueArray[0];
    sig[i].live = 1;
    signals();
    return 0;
}
static LONG t_WaitForSynchronizationObjectFromCpu(void *p)
{
    KMT_WAITFROMCPU *w = p;
    unsigned i;

    for (i = 0; i < 16 && waits[i].live; i++)
        ;
    if (i == 16)
        stop("too many waits");
    waits[i].where = &fences[w->ObjectHandleArray[0]];
    waits[i].value = w->FenceValueArray[0];
    waits[i].e = w->hAsyncEvent;
    waits[i].live = 1;
    signals();
    return 0;
}
static UINT64 paging_fence;
static LONG t_CreatePagingQueue(void *p)
{
    KMT_CREATEPAGINGQUEUE *q = p;

    q->hPagingQueue = 1;
    q->FenceValueCPUVirtualAddress = &paging_fence;
    return 0;
}
static LONG t_MakeResident(void *p)
{
    sim_heaps_resident(((KMT_MAKERESIDENT *)p)->AllocationList, ((KMT_MAKERESIDENT *)p)->NumAllocations);
    return 0;
}

HMODULE LoadLibraryA(LPCSTR name) { return strcmp(name, "win32u.dll") ? NULL : (HMODULE)1; }
FARPROC GetProcAddress(HMODULE m, LPCSTR name)
{
#define T(n) { #n, t_##n }
#define N(n) { #n, t_nothing }
    static const struct { const char *name; LONG (*fn)(void *); } t[] = {
        N(EnumAdapters2), T(OpenAdapterFromLuid), N(CloseAdapter), T(CreateDevice), T(DestroyDevice), T(Escape),
        T(QueryAdapterInfo), T(EnumAdapters3), T(CreateContext), T(DestroyContext), T(CreateAllocation2),
        T(DestroyAllocation), T(Lock2), N(Unlock2), T(Render), T(CreateSynchronizationObject2),
        N(DestroySynchronizationObject), T(SignalSynchronizationObjectFromGpu), T(WaitForSynchronizationObjectFromCpu),
        T(CreatePagingQueue), N(DestroyPagingQueue), T(MakeResident),
    };
    unsigned i;

    (void)m;
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (!strncmp(name, "NtGdiDdDDI", 10) && !strcmp(name + 10, t[i].name))
            return (FARPROC)t[i].fn;
    return NULL;
}

/* ---- rknpu_xport.h ------------------------------------------------------------ */

struct rkx { struct rkx_kmt *k; };

struct rkx *rkx_open(const char *path, int *err)
{
    struct rkx *x = calloc(1, sizeof(*x));

    (void)path;
    sim_on();
    evict_every = getenv("TRIOSIM_EVICT") ? (unsigned)atoi(getenv("TRIOSIM_EVICT")) : 0;
    x->k = rkx_kmt_open(err, 0, 1);
    if (!x->k || !rkx_kmt_render(x->k))
        stop("the transport did not open");
    return x;
}
void rkx_close(struct rkx *x) { rkx_kmt_close(x->k); free(x); }
int rkx_ioctl(struct rkx *x, unsigned int code, const void *in, unsigned int inlen, void *out, unsigned int outlen,
              unsigned int *got)
{
    return rkx_kmt_ioctl(x->k, code, in, inlen, out, outlen, got);
}
unsigned int rkx_queue_depth(struct rkx *x) { return rkx_kmt_queue_depth(x->k); }
void rkx_note_outs(struct rkx *x, const unsigned int *h, unsigned int n) { rkx_kmt_note_outs(x->k, h, n); }
unsigned int rkx_chain(struct rkx *x) { return rkx_kmt_chain(x->k); }
const char *rkx_name(struct rkx *x) { (void)x; return "rknpumcdm"; }
void rkx_pause(unsigned int us) { run(us ? us : 1); }
void rkx_relax(void) { run(1); }
unsigned long long rkx_now_us(void) { sim_on(); return sim_ticks() / 10; }
void rkx_wmb(void) {}
const char *rkx_mem_report(void) { return ""; }
int rkx_dc_usable(void) { return 0; }
void rkx_dc_clean(const void *p, size_t n) { (void)p, (void)n; stop("DC from user mode"); }
void rkx_dc_clean_inval(const void *p, size_t n) { (void)p, (void)n; stop("DC from user mode"); }
int rkx_npu_lock(void) { return 0; }
void charsiu_port_crash_handler_install(void) {}
