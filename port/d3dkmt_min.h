/*
 * d3dkmt_min.h - the D3DKMT thunks and structures xport_d3dkmt.c and
 * tools/npumcdmtest use, for llvm-mingw, whose headers have no d3dkmthk.h
 *
 * The layouts are the Windows SDK's (d3dkmthk.h, d3dukmdt.h) for 64-bit
 * processes, checked by the size assertions at the end. The thunks are
 * resolved at run time, win32u's NtGdiDdDDI* first and gdi32's D3DKMT*
 * after: maliwddm's m5test.c resolver (github.com/gahingwoo/wddm-mali,
 * tools/windows/m5test.c; same author, GPL-2.0), which also runs in WinPE,
 * where gdi32 forwards D3DKMT* to a DLL that is not there.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef D3DKMT_MIN_H
#define D3DKMT_MIN_H

#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "rknpu_escape.h"

typedef UINT KMT_HANDLE;
typedef LONG (APIENTRY *KMT_FN)(void *);

typedef struct {
    KMT_HANDLE hAdapter;
    LUID AdapterLuid;
    ULONG NumOfSources;
    BOOL bPrecisePresentRegionsPreferred;
} KMT_ADAPTERINFO;

typedef struct {
    ULONG NumAdapters;
    KMT_ADAPTERINFO *pAdapters;
} KMT_ENUMADAPTERS2;

/* D3DKMTEnumAdapters3 (WDDM 2.7+): EnumAdapters2 leaves compute-only
 * adapters out ("to avoid breaking applications", d3dkmthk.h); this one
 * returns them with Filter bit 0, IncludeComputeOnly. */
#define KMT_ENUM_INCLUDE_COMPUTE_ONLY   1ull

typedef struct {
    ULONGLONG Filter;           /* D3DKMT_ENUMADAPTERS_FILTER */
    ULONG NumAdapters;
    KMT_ADAPTERINFO *pAdapters;
} KMT_ENUMADAPTERS3;

typedef struct {
    LUID AdapterLuid;
    KMT_HANDLE hAdapter;
} KMT_OPENADAPTERFROMLUID;

typedef struct {
    KMT_HANDLE hAdapter;
} KMT_CLOSEADAPTER;

typedef struct {
    union {
        KMT_HANDLE hAdapter;
        void *pAdapter;
    } u;
    UINT Flags;                 /* D3DKMT_CREATEDEVICEFLAGS */
    KMT_HANDLE hDevice;         /* out */
    void *pCommandBuffer;
    UINT CommandBufferSize;
    void *pAllocationList;
    UINT AllocationListSize;
    void *pPatchLocationList;
    UINT PatchLocationListSize;
} KMT_CREATEDEVICE;

typedef struct {
    KMT_HANDLE hDevice;
} KMT_DESTROYDEVICE;

#define KMT_ESCAPE_DRIVERPRIVATE    0   /* D3DKMT_ESCAPE_DRIVERPRIVATE */

typedef struct {
    KMT_HANDLE hAdapter;
    KMT_HANDLE hDevice;
    UINT Type;                  /* D3DKMT_ESCAPETYPE */
    UINT Flags;                 /* D3DDDI_ESCAPEFLAGS */
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    KMT_HANDLE hContext;
} KMT_ESCAPE;

/* KMTQUERYADAPTERINFOTYPE */
#define KMTQAI_UMDRIVERPRIVATE      0
#define KMTQAI_ADAPTERTYPE          15

/* D3DKMT_ADAPTERTYPE bits */
#define KMT_AT_RENDER               (1u << 0)
#define KMT_AT_DISPLAY              (1u << 1)
#define KMT_AT_SOFTWARE             (1u << 2)
#define KMT_AT_POST                 (1u << 3)
#define KMT_AT_HYBRID_DISCRETE      (1u << 4)
#define KMT_AT_HYBRID_INTEGRATED    (1u << 5)
#define KMT_AT_INDIRECT_DISPLAY     (1u << 6)
#define KMT_AT_PARAVIRTUALIZED      (1u << 7)
#define KMT_AT_ACG                  (1u << 8)
#define KMT_AT_TIMINGS_FROM_VIDPN   (1u << 9)
#define KMT_AT_DETACHABLE           (1u << 10)
#define KMT_AT_COMPUTE_ONLY         (1u << 11)
#define KMT_AT_PROTOTYPE            (1u << 12)
#define KMT_AT_RUNTIME_PM           (1u << 13)

typedef struct {
    KMT_HANDLE hAdapter;
    UINT Type;                  /* KMTQUERYADAPTERINFOTYPE */
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
} KMT_QUERYADAPTERINFO;

/* ---- M1: the Render path (include/rknpu_mcdm.h) ---------------------------
 * Layouts from the WDK 10.0.26100 d3dkmthk.h and d3dukmdt.h, 64-bit; the
 * sizes and the offsets that matter were read off those headers with
 * llvm-mingw and are asserted below. */

typedef struct {
    KMT_HANDLE hAllocation;
    UINT Value;                 /* WriteOperation is bit 0 */
} KMT_ALLOCATIONLIST;

typedef struct {
    UINT AllocationIndex;
    UINT Value;                 /* SlotId : 24 */
    UINT DriverId;
    UINT AllocationOffset;
    UINT PatchOffset;
    UINT SplitOffset;
} KMT_PATCHLOCATIONLIST;

typedef struct {
    KMT_HANDLE hDevice;
    UINT NodeOrdinal;
    UINT EngineAffinity;
    UINT Flags;                 /* D3DDDI_CREATECONTEXTFLAGS */
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT ClientHint;            /* D3DKMT_CLIENTHINT */
    KMT_HANDLE hContext;        /* out */
    void *pCommandBuffer;       /* out */
    UINT CommandBufferSize;     /* out */
    KMT_ALLOCATIONLIST *pAllocationList;            /* out */
    UINT AllocationListSize;    /* out */
    KMT_PATCHLOCATIONLIST *pPatchLocationList;      /* out */
    UINT PatchLocationListSize; /* out */
    UINT64 CommandBuffer;       /* out, GPU VA (GpuMmu only) */
} KMT_CREATECONTEXT;

#define KMT_CLIENTHINT_DX10     10  /* what maliwddm's m5test creates its contexts with */

typedef struct {
    KMT_HANDLE hContext;
} KMT_DESTROYCONTEXT;

#define KMT_MAX_BROADCAST_CONTEXT   64

typedef struct {
    KMT_HANDLE hContext;        /* union with hDevice */
    UINT CommandOffset;
    UINT CommandLength;
    UINT AllocationCount;
    UINT PatchLocationCount;
    void *pNewCommandBuffer;            /* out */
    UINT NewCommandBufferSize;          /* in */
    KMT_ALLOCATIONLIST *pNewAllocationList;         /* out */
    UINT NewAllocationListSize;         /* in */
    KMT_PATCHLOCATIONLIST *pNewPatchLocationList;   /* out */
    UINT NewPatchLocationListSize;      /* in */
    UINT Flags;                 /* D3DKMT_RENDERFLAGS */
    UINT64 PresentHistoryToken;
    ULONG BroadcastContextCount;
    KMT_HANDLE BroadcastContext[KMT_MAX_BROADCAST_CONTEXT];
    ULONG QueuedBufferCount;    /* out */
    UINT64 NewCommandBuffer;    /* out */
    void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
} KMT_RENDER;

typedef struct {
    KMT_HANDLE hAllocation;     /* out */
    union {
        HANDLE hSection;
        const void *pSystemMem;
    } u;
    const void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT VidPnSourceId;
    UINT Flags;
    UINT64 GpuVirtualAddress;   /* out */
    union {
        UINT Priority;
        ULONG_PTR Unused;
    } p;
    ULONG_PTR Reserved[5];
} KMT_ALLOCATIONINFO2;

typedef struct {
    KMT_HANDLE hDevice;
    KMT_HANDLE hResource;
    KMT_HANDLE hGlobalShare;
    const void *pPrivateRuntimeData;
    UINT PrivateRuntimeDataSize;
    const void *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT NumAllocations;
    KMT_ALLOCATIONINFO2 *pAllocationInfo2;
    UINT Flags;                 /* D3DKMT_CREATEALLOCATIONFLAGS */
    HANDLE hPrivateRuntimeResourceHandle;
} KMT_CREATEALLOCATION;

typedef struct {
    KMT_HANDLE hDevice;
    KMT_HANDLE hResource;
    const KMT_HANDLE *phAllocationList;
    UINT AllocationCount;
} KMT_DESTROYALLOCATION;

typedef struct {
    KMT_HANDLE hDevice;
    KMT_HANDLE hAllocation;
    UINT Flags;                 /* D3DDDICB_LOCK2FLAGS */
    void *pData;                /* out */
} KMT_LOCK2;

typedef struct {
    KMT_HANDLE hDevice;
    KMT_HANDLE hAllocation;
} KMT_UNLOCK2;

#define KMT_MONITORED_FENCE         5   /* D3DDDI_MONITORED_FENCE */

typedef struct {
    UINT Type;                  /* D3DDDI_SYNCHRONIZATIONOBJECT_TYPE */
    UINT Flags;
    union {
        struct {
            UINT64 InitialFenceValue;
            void *FenceValueCPUVirtualAddress;      /* out */
            UINT64 FenceValueGPUVirtualAddress;     /* out */
            UINT EngineAffinity;
        } MonitoredFence;
        UINT64 Reserved[8];
    } u;
    KMT_HANDLE SharedHandle;    /* out */
} KMT_SYNCOBJECTINFO2;

typedef struct {
    KMT_HANDLE hDevice;
    KMT_SYNCOBJECTINFO2 Info;
    KMT_HANDLE hSyncObject;     /* out */
} KMT_CREATESYNCOBJECT2;

typedef struct {
    KMT_HANDLE hSyncObject;
} KMT_DESTROYSYNCOBJECT;

typedef struct {
    KMT_HANDLE hContext;
    UINT ObjectCount;
    const KMT_HANDLE *ObjectHandleArray;
    union {
        const UINT64 *MonitoredFenceValueArray;
        UINT64 Reserved[8];
    } u;
} KMT_SIGNALFROMGPU;

typedef struct {
    KMT_HANDLE hDevice;
    UINT ObjectCount;
    const KMT_HANDLE *ObjectHandleArray;
    const UINT64 *FenceValueArray;
    HANDLE hAsyncEvent;
    UINT Flags;
} KMT_WAITFROMCPU;

typedef struct {
    KMT_HANDLE hDevice;
    INT Priority;               /* D3DDDI_PAGINGQUEUE_PRIORITY, 0 normal */
    KMT_HANDLE hPagingQueue;    /* out */
    KMT_HANDLE hSyncObject;     /* out */
    void *FenceValueCPUVirtualAddress;      /* out */
    UINT PhysicalAdapterIndex;
} KMT_CREATEPAGINGQUEUE;

typedef struct {
    KMT_HANDLE hPagingQueue;
} KMT_DESTROYPAGINGQUEUE;

typedef struct {
    KMT_HANDLE hPagingQueue;
    UINT NumAllocations;
    const KMT_HANDLE *AllocationList;
    const UINT *PriorityList;
    UINT Flags;
    UINT64 PagingFenceValue;    /* out */
    UINT64 NumBytesToTrim;      /* out */
} KMT_MAKERESIDENT;

#define KMT_PRIORITY_NORMAL         0x78000000u     /* D3DDDI_ALLOCATIONPRIORITY_NORMAL */

#define KMT_SIZE_CHECK(t, n) typedef char t##_size_check[sizeof(t) == (n) ? 1 : -1]
#define KMT_OFF_CHECK(t, f, n) typedef char t##_##f##_off_check[__builtin_offsetof(t, f) == (n) ? 1 : -1]
#if defined(_WIN64)
KMT_SIZE_CHECK(KMT_ADAPTERINFO, 20);
KMT_SIZE_CHECK(KMT_ENUMADAPTERS2, 16);
KMT_SIZE_CHECK(KMT_ENUMADAPTERS3, 24);
KMT_SIZE_CHECK(KMT_OPENADAPTERFROMLUID, 12);
KMT_SIZE_CHECK(KMT_CREATEDEVICE, 64);
KMT_SIZE_CHECK(KMT_ESCAPE, 32);
KMT_SIZE_CHECK(KMT_QUERYADAPTERINFO, 24);
KMT_SIZE_CHECK(KMT_ALLOCATIONLIST, 8);
KMT_SIZE_CHECK(KMT_PATCHLOCATIONLIST, 24);
KMT_SIZE_CHECK(KMT_CREATECONTEXT, 96);
KMT_OFF_CHECK(KMT_CREATECONTEXT, pCommandBuffer, 40);
KMT_OFF_CHECK(KMT_CREATECONTEXT, CommandBuffer, 88);
KMT_SIZE_CHECK(KMT_RENDER, 368);
KMT_OFF_CHECK(KMT_RENDER, pNewCommandBuffer, 24);
KMT_OFF_CHECK(KMT_RENDER, Flags, 68);
KMT_OFF_CHECK(KMT_RENDER, PresentHistoryToken, 72);
KMT_OFF_CHECK(KMT_RENDER, QueuedBufferCount, 340);
KMT_OFF_CHECK(KMT_RENDER, NewCommandBuffer, 344);
KMT_OFF_CHECK(KMT_RENDER, pPrivateDriverData, 352);
KMT_SIZE_CHECK(KMT_ALLOCATIONINFO2, 96);
KMT_OFF_CHECK(KMT_ALLOCATIONINFO2, pPrivateDriverData, 16);
KMT_OFF_CHECK(KMT_ALLOCATIONINFO2, Flags, 32);
KMT_OFF_CHECK(KMT_ALLOCATIONINFO2, GpuVirtualAddress, 40);
KMT_SIZE_CHECK(KMT_CREATEALLOCATION, 72);
KMT_OFF_CHECK(KMT_CREATEALLOCATION, pAllocationInfo2, 48);
KMT_OFF_CHECK(KMT_CREATEALLOCATION, Flags, 56);
KMT_SIZE_CHECK(KMT_DESTROYALLOCATION, 24);
KMT_SIZE_CHECK(KMT_LOCK2, 24);
KMT_OFF_CHECK(KMT_LOCK2, pData, 16);
KMT_SIZE_CHECK(KMT_UNLOCK2, 8);
KMT_SIZE_CHECK(KMT_SYNCOBJECTINFO2, 80);
KMT_SIZE_CHECK(KMT_CREATESYNCOBJECT2, 96);
KMT_OFF_CHECK(KMT_CREATESYNCOBJECT2, Info, 8);
KMT_OFF_CHECK(KMT_CREATESYNCOBJECT2, hSyncObject, 88);
KMT_SIZE_CHECK(KMT_SIGNALFROMGPU, 80);
KMT_SIZE_CHECK(KMT_WAITFROMCPU, 40);
KMT_OFF_CHECK(KMT_WAITFROMCPU, hAsyncEvent, 24);
KMT_OFF_CHECK(KMT_WAITFROMCPU, Flags, 32);
KMT_SIZE_CHECK(KMT_CREATEPAGINGQUEUE, 32);
KMT_OFF_CHECK(KMT_CREATEPAGINGQUEUE, FenceValueCPUVirtualAddress, 16);
KMT_SIZE_CHECK(KMT_MAKERESIDENT, 48);
KMT_OFF_CHECK(KMT_MAKERESIDENT, PagingFenceValue, 32);
#endif

typedef struct {
    KMT_FN EnumAdapters2, OpenAdapterFromLuid, CloseAdapter, CreateDevice, DestroyDevice, Escape,
           QueryAdapterInfo;
    KMT_FN EnumAdapters3;       /* optional: Windows 10 2004 and later */
    int ok;                     /* all but EnumAdapters3 resolved */
    /* M1, the Render path: all of them, or the escape path only */
    KMT_FN CreateContext, DestroyContext, CreateAllocation2, DestroyAllocation, Lock2, Unlock2, Render,
           CreateSynchronizationObject2, DestroySynchronizationObject, SignalSynchronizationObjectFromGpu,
           WaitForSynchronizationObjectFromCpu, CreatePagingQueue, DestroyPagingQueue, MakeResident;
    int render_ok;
} KMT_THUNKS;

static KMT_FN kmt_resolve(const char *name)
{
    char nt[96];
    HMODULE w = LoadLibraryA("win32u.dll");
    HMODULE g = LoadLibraryA("gdi32.dll");
    FARPROC f = NULL;

    snprintf(nt, sizeof(nt), "NtGdiDdDDI%s", name);
    if (w != NULL)
        f = GetProcAddress(w, nt);
    if (f == NULL && g != NULL) {
        snprintf(nt, sizeof(nt), "D3DKMT%s", name);
        f = GetProcAddress(g, nt);
    }
    return (KMT_FN)(void *)f;
}

static void kmt_resolve_all(KMT_THUNKS *t)
{
    t->EnumAdapters2 = kmt_resolve("EnumAdapters2");
    t->OpenAdapterFromLuid = kmt_resolve("OpenAdapterFromLuid");
    t->CloseAdapter = kmt_resolve("CloseAdapter");
    t->CreateDevice = kmt_resolve("CreateDevice");
    t->DestroyDevice = kmt_resolve("DestroyDevice");
    t->Escape = kmt_resolve("Escape");
    t->QueryAdapterInfo = kmt_resolve("QueryAdapterInfo");
    t->EnumAdapters3 = kmt_resolve("EnumAdapters3");
    t->ok = t->EnumAdapters2 && t->OpenAdapterFromLuid && t->CloseAdapter && t->CreateDevice &&
            t->DestroyDevice && t->Escape && t->QueryAdapterInfo;
    t->CreateContext = kmt_resolve("CreateContext");
    t->DestroyContext = kmt_resolve("DestroyContext");
    t->CreateAllocation2 = kmt_resolve("CreateAllocation2");
    t->DestroyAllocation = kmt_resolve("DestroyAllocation");
    t->Lock2 = kmt_resolve("Lock2");
    t->Unlock2 = kmt_resolve("Unlock2");
    t->Render = kmt_resolve("Render");
    t->CreateSynchronizationObject2 = kmt_resolve("CreateSynchronizationObject2");
    t->DestroySynchronizationObject = kmt_resolve("DestroySynchronizationObject");
    t->SignalSynchronizationObjectFromGpu = kmt_resolve("SignalSynchronizationObjectFromGpu");
    t->WaitForSynchronizationObjectFromCpu = kmt_resolve("WaitForSynchronizationObjectFromCpu");
    t->CreatePagingQueue = kmt_resolve("CreatePagingQueue");
    t->DestroyPagingQueue = kmt_resolve("DestroyPagingQueue");
    t->MakeResident = kmt_resolve("MakeResident");
    t->render_ok = t->ok && t->CreateContext && t->DestroyContext && t->CreateAllocation2 &&
                   t->DestroyAllocation && t->Lock2 && t->Unlock2 && t->Render &&
                   t->CreateSynchronizationObject2 && t->DestroySynchronizationObject &&
                   t->SignalSynchronizationObjectFromGpu && t->WaitForSynchronizationObjectFromCpu &&
                   t->CreatePagingQueue && t->DestroyPagingQueue && t->MakeResident;
}

/* One D3DKMT_ESCAPE_DRIVERPRIVATE escape; hDevice may be 0. */
static LONG kmt_escape(const KMT_THUNKS *t, KMT_HANDLE adapter, KMT_HANDLE device, void *data, UINT size)
{
    KMT_ESCAPE e;

    memset(&e, 0, sizeof(e));
    e.hAdapter = adapter;
    e.hDevice = device;
    e.Type = KMT_ESCAPE_DRIVERPRIVATE;
    e.pPrivateDriverData = data;
    e.PrivateDriverDataSize = size;
    return t->Escape(&e);
}

/* The adapter's D3DKMT_ADAPTERTYPE bits; 0 if it will not say. */
static UINT kmt_adapter_type(const KMT_THUNKS *t, KMT_HANDLE adapter, LONG *status)
{
    KMT_QUERYADAPTERINFO q;
    UINT type = 0;
    LONG st;

    memset(&q, 0, sizeof(q));
    q.hAdapter = adapter;
    q.Type = KMTQAI_ADAPTERTYPE;
    q.pPrivateDriverData = &type;
    q.PrivateDriverDataSize = sizeof(type);
    st = t->QueryAdapterInfo(&q);
    if (status)
        *status = st;
    return st >= 0 ? type : 0;
}

/* RKNPU_ESCAPE_PING (rknpu_escape.h): 1 if the adapter is rknpumcdm. Only
 * sent to compute-only adapters (and to ones that do not say what they
 * are), so no display driver is handed our private data. */
static int kmt_ping(const KMT_THUNKS *t, KMT_HANDLE adapter, LONG *status)
{
    rknpu_escape_hdr h;
    LONG st, tst = 0;
    UINT type = kmt_adapter_type(t, adapter, &tst);

    if (status)
        *status = 0;
    if (tst >= 0 && !(type & KMT_AT_COMPUTE_ONLY))
        return 0;
    memset(&h, 0, sizeof(h));
    h.magic = RKNPU_ESCAPE_MAGIC;
    h.version = RKNPU_ESCAPE_VERSION;
    h.ioctl = RKNPU_ESCAPE_PING;
    st = kmt_escape(t, adapter, 0, &h, sizeof(h));
    if (status)
        *status = st;
    return st >= 0 && h.status == 0 && h.got == RKNPU_ESCAPE_VERSION;
}

/* ---------------------------------------------------------------- DXCore */

/* dxcore_interface.h, as C vtables (IUnknown first) */
typedef struct DXA DXA;
typedef struct DXL DXL;
typedef struct DXF DXF;
struct DXA {
    struct {
        HRESULT (STDMETHODCALLTYPE *QueryInterface)(DXA *, REFIID, void **);
        ULONG (STDMETHODCALLTYPE *AddRef)(DXA *);
        ULONG (STDMETHODCALLTYPE *Release)(DXA *);
        unsigned char (STDMETHODCALLTYPE *IsValid)(DXA *);
        unsigned char (STDMETHODCALLTYPE *IsAttributeSupported)(DXA *, const GUID *);
        unsigned char (STDMETHODCALLTYPE *IsPropertySupported)(DXA *, UINT32);
        HRESULT (STDMETHODCALLTYPE *GetProperty)(DXA *, UINT32, size_t, void *);
        HRESULT (STDMETHODCALLTYPE *GetPropertySize)(DXA *, UINT32, size_t *);
    } *v;
};
struct DXL {
    struct {
        HRESULT (STDMETHODCALLTYPE *QueryInterface)(DXL *, REFIID, void **);
        ULONG (STDMETHODCALLTYPE *AddRef)(DXL *);
        ULONG (STDMETHODCALLTYPE *Release)(DXL *);
        HRESULT (STDMETHODCALLTYPE *GetAdapter)(DXL *, UINT32, REFIID, void **);
        UINT32 (STDMETHODCALLTYPE *GetAdapterCount)(DXL *);
    } *v;
};
struct DXF {
    struct {
        HRESULT (STDMETHODCALLTYPE *QueryInterface)(DXF *, REFIID, void **);
        ULONG (STDMETHODCALLTYPE *AddRef)(DXF *);
        ULONG (STDMETHODCALLTYPE *Release)(DXF *);
        HRESULT (STDMETHODCALLTYPE *CreateAdapterList)(DXF *, UINT32, const GUID *, REFIID, void **);
    } *v;
};

static const GUID IID_DXF = { 0x78ee5945, 0xc36e, 0x4b13, { 0xa6, 0x69, 0x00, 0x5d, 0xd1, 0x1c, 0x0f, 0x06 } };
static const GUID IID_DXL = { 0x526c7776, 0x40e9, 0x459b, { 0xb7, 0x11, 0xf3, 0x2a, 0xd7, 0x6d, 0xfc, 0x28 } };
static const GUID IID_DXA = { 0xf0db4c7f, 0xfe5a, 0x42a2, { 0xbd, 0x62, 0xf2, 0xa6, 0xcf, 0x6f, 0xc8, 0x3e } };

#define DXP_INSTANCE_LUID       0u
#define DXP_DRIVER_DESCRIPTION  2u
#define DXP_IS_HARDWARE         11u

/*
 * The LUIDs of DXCore's NPU and compute-accelerator adapters (dxcore.dll:
 * none in WinPE). Returns how many were written.
 */
static ULONG kmt_dxcore_luids(LUID *out, ULONG max)
{
    typedef HRESULT (WINAPI *CREATE)(REFIID, void **);
    static const GUID types[2] = {
        { 0xd46140c4, 0xadd7, 0x451b, { 0x9e, 0x56, 0x06, 0xfe, 0x8c, 0x3b, 0x58, 0xed } },   /* NPU */
        { 0xe0b195da, 0x58ef, 0x4a22, { 0x90, 0xf1, 0x1f, 0x28, 0x16, 0x9c, 0xab, 0x8d } },   /* COMPUTE_ACCELERATOR */
    };
    HMODULE m = LoadLibraryA("dxcore.dll");
    CREATE create = m ? (CREATE)(void *)GetProcAddress(m, "DXCoreCreateAdapterFactory") : NULL;
    DXF *f = NULL;
    ULONG n = 0, t, i, s;

    if (!create || FAILED(create(&IID_DXF, (void **)&f)) || !f)
        return 0;
    for (t = 0; t < 2; t++) {
        DXL *l = NULL;

        if (FAILED(f->v->CreateAdapterList(f, 1, &types[t], &IID_DXL, (void **)&l)) || !l)
            continue;
        for (i = 0; i < l->v->GetAdapterCount(l) && n < max; i++) {
            DXA *ad = NULL;
            LUID luid;

            if (FAILED(l->v->GetAdapter(l, i, &IID_DXA, (void **)&ad)) || !ad)
                continue;
            memset(&luid, 0, sizeof(luid));
            if (SUCCEEDED(ad->v->GetProperty(ad, DXP_INSTANCE_LUID, sizeof(luid), &luid))) {
                for (s = 0; s < n; s++)
                    if (out[s].LowPart == luid.LowPart && out[s].HighPart == luid.HighPart)
                        break;
                if (s == n)
                    out[n++] = luid;
            }
            ad->v->Release(ad);
        }
        l->v->Release(l);
    }
    f->v->Release(f);
    return n;
}

/*
 * Candidate adapters, opened (the caller closes each hAdapter), by one of
 * three methods. Callers try step 0, 1, 2 in turn until an adapter answers
 * RKNPU_ESCAPE_PING:
 *   0  D3DKMTEnumAdapters3 with IncludeComputeOnly (absent before 2004)
 *   1  DXCore's NPU and compute-accelerator LUIDs, D3DKMTOpenAdapterFromLuid
 *   2  D3DKMTEnumAdapters2, which leaves compute-only adapters out (seen on
 *      26300: only the Basic Display and Basic Render adapters)
 * *how names the method. 0 adapters if it is unavailable or failed.
 */
#define KMT_MAX_ADAPTERS    16
#define KMT_LIST_STEPS      3

static ULONG kmt_list_adapters(const KMT_THUNKS *t, ULONG step, KMT_ADAPTERINFO *info, const char **how)
{
    LUID luids[KMT_MAX_ADAPTERS];
    ULONG n, i, got = 0;

    memset(info, 0, sizeof(*info) * KMT_MAX_ADAPTERS);
    if (step == 0) {
        KMT_ENUMADAPTERS3 e3;

        *how = "D3DKMTEnumAdapters3 (IncludeComputeOnly)";
        if (!t->EnumAdapters3)
            return 0;
        memset(&e3, 0, sizeof(e3));
        e3.Filter = KMT_ENUM_INCLUDE_COMPUTE_ONLY;
        e3.NumAdapters = KMT_MAX_ADAPTERS;
        e3.pAdapters = info;
        if (t->EnumAdapters3(&e3) < 0)
            return 0;
        return e3.NumAdapters < KMT_MAX_ADAPTERS ? e3.NumAdapters : KMT_MAX_ADAPTERS;
    }
    if (step == 1) {
        *how = "DXCore (NPU, compute accelerator) + D3DKMTOpenAdapterFromLuid";
        n = kmt_dxcore_luids(luids, KMT_MAX_ADAPTERS);
        for (i = 0; i < n; i++) {
            KMT_OPENADAPTERFROMLUID o;

            memset(&o, 0, sizeof(o));
            o.AdapterLuid = luids[i];
            if (t->OpenAdapterFromLuid(&o) >= 0) {
                info[got].hAdapter = o.hAdapter;
                info[got].AdapterLuid = luids[i];
                got++;
            }
        }
        return got;
    }
    {
        KMT_ENUMADAPTERS2 e2;

        *how = "D3DKMTEnumAdapters2 (no compute-only adapters)";
        memset(&e2, 0, sizeof(e2));
        e2.NumAdapters = KMT_MAX_ADAPTERS;
        e2.pAdapters = info;
        if (t->EnumAdapters2(&e2) < 0)
            return 0;
        return e2.NumAdapters < KMT_MAX_ADAPTERS ? e2.NumAdapters : KMT_MAX_ADAPTERS;
    }
}

static void kmt_close_all(const KMT_THUNKS *t, const KMT_ADAPTERINFO *info, ULONG n)
{
    ULONG i;

    for (i = 0; i < n; i++) {
        KMT_CLOSEADAPTER c;

        c.hAdapter = info[i].hAdapter;
        (void)t->CloseAdapter(&c);
    }
}

#endif /* D3DKMT_MIN_H */
