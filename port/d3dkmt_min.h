/*
 * d3dkmt_min.h - the few D3DKMT thunks and structures xport_d3dkmt.c and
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

#define KMT_SIZE_CHECK(t, n) typedef char t##_size_check[sizeof(t) == (n) ? 1 : -1]
#if defined(_WIN64)
KMT_SIZE_CHECK(KMT_ADAPTERINFO, 20);
KMT_SIZE_CHECK(KMT_ENUMADAPTERS2, 16);
KMT_SIZE_CHECK(KMT_OPENADAPTERFROMLUID, 12);
KMT_SIZE_CHECK(KMT_CREATEDEVICE, 64);
KMT_SIZE_CHECK(KMT_ESCAPE, 32);
KMT_SIZE_CHECK(KMT_QUERYADAPTERINFO, 24);
#endif

typedef struct {
    KMT_FN EnumAdapters2, OpenAdapterFromLuid, CloseAdapter, CreateDevice, DestroyDevice, Escape,
           QueryAdapterInfo;
    int ok;                     /* all of them resolved */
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
    t->ok = t->EnumAdapters2 && t->OpenAdapterFromLuid && t->CloseAdapter && t->CreateDevice &&
            t->DestroyDevice && t->Escape && t->QueryAdapterInfo;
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

#endif /* D3DKMT_MIN_H */
