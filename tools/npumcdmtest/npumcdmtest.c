/*
 * npumcdmtest - is rknpumcdm.sys up, and what does Windows think it is?
 *
 *   npumcdmtest          every D3DKMT adapter: LUID, the D3DKMT adapter type
 *                        bits (ComputeOnly, Prototype, ...), whether it
 *                        answers RKNPU_ESCAPE_PING; for the NPU: the driver's
 *                        own identity (UMDRIVERPRIVATE) and one escaped
 *                        GET_INFO round trip on a D3DKMT device. Then every
 *                        DXCore adapter with its hardware-type and API
 *                        attributes: what Task Manager labels it by.
 *
 * Exit: 0 the NPU adapter answered the escape round trip; 1 no rknpumcdm
 * adapter; 2 a step failed.
 *
 * Only D3DKMT thunks resolved at run time (port/d3dkmt_min.h, maliwddm's
 * m5test.c resolver) and dxcore.dll through its C vtables; nothing to link.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "rknpu_ioctl.h"
#include "rknpu_escape.h"
#include "xport_d3dkmt.h"
#include "d3dkmt_min.h"

static KMT_THUNKS kmt;

/* rknpumcdm's DXGKQAITYPE_UMDRIVERPRIVATE answer (drivers/rknpumcdm/rknpumcdm.h) */
#define NM_UMD_INFO_MAGIC   0x4E4D4B52u
typedef struct {
    ULONG Magic, EscapeVersion, Soc, Cores, WddmVersion, Nodes, Reserved[2];
} NM_UMD_INFO;

static void print_type(UINT t)
{
    static const char *names[] = {
        "Render", "Display", "Software", "Post", "HybridDiscrete", "HybridIntegrated", "IndirectDisplay",
        "Paravirtualized", "ACG", "TimingsFromVidPn", "Detachable", "ComputeOnly", "Prototype",
        "RuntimePowerManagement",
    };
    unsigned int i;

    printf("0x%08x", t);
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (t & (1u << i))
            printf(" %s", names[i]);
    printf("\n");
}

/* One IOCTL over the escape, as xport_d3dkmt.c sends it. */
static int escape_ioctl(KMT_HANDLE adapter, KMT_HANDLE device, unsigned int code, const void *in,
                        unsigned int inlen, void *out, unsigned int outlen, unsigned int *got, LONG *st)
{
    unsigned int size = rknpu_escape_size(inlen, outlen);
    void *buf = malloc(size);
    int r;

    if (!buf)
        return -ENOMEM;
    rkx_escape_pack(buf, code, in, inlen, out, outlen);
    *st = kmt_escape(&kmt, adapter, device, buf, size);
    r = *st < 0 ? -EIO : rkx_escape_unpack(buf, out, outlen, got);
    free(buf);
    return r;
}

/* the NPU adapter: identity, a device, GET_INFO */
static int test_npu(KMT_HANDLE adapter)
{
    KMT_QUERYADAPTERINFO q;
    KMT_CREATEDEVICE cd;
    KMT_DESTROYDEVICE dd;
    NM_UMD_INFO u;
    rknpu_info info;
    unsigned int got = 0, i;
    LONG st;
    int r;

    memset(&u, 0, sizeof(u));
    memset(&q, 0, sizeof(q));
    q.hAdapter = adapter;
    q.Type = KMTQAI_UMDRIVERPRIVATE;
    q.pPrivateDriverData = &u;
    q.PrivateDriverDataSize = sizeof(u);
    st = kmt.QueryAdapterInfo(&q);
    if (st >= 0 && u.Magic == NM_UMD_INFO_MAGIC)
        printf("  rknpumcdm: escape v%lu, SoC %lx, %lu cores, WDDM 0x%lx, %lu nodes\n", u.EscapeVersion, u.Soc,
               u.Cores, u.WddmVersion, u.Nodes);
    else
        printf("  UMDRIVERPRIVATE: 0x%08lx magic 0x%08lx\n", (unsigned long)st, u.Magic);

    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = adapter;
    st = kmt.CreateDevice(&cd);
    if (st < 0) {
        printf("FAIL: D3DKMTCreateDevice 0x%08lx\n", (unsigned long)st);
        return 2;
    }
    memset(&info, 0, sizeof(info));
    r = escape_ioctl(adapter, cd.hDevice, IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got, &st);
    dd.hDevice = cd.hDevice;
    (void)kmt.DestroyDevice(&dd);
    if (r) {
        printf("FAIL: GET_INFO over the escape: escape 0x%08lx, errno %d%s\n", (unsigned long)st, -r,
               r == -EPERM ? " (not an administrator, and UserAccess is not set)" : "");
        return 2;
    }
    printf("  GET_INFO: %u bytes, interface %u, SoC %x, %u cores, flags 0x%x, M8 %u, memory %s, %u buffers\n",
           got, info.interface_version, info.soc, info.core_count, info.flags, info.m8_version,
           info.mem_mode == RKNPU_MEM_IOMMU ? "IOMMU" : "bypass", info.bo_count);
    for (i = 0; i < info.core_count && i < RKNPU_NUM_CORES; i++)
        printf("  core %u: version 0x%08x, isr %u (unclaimed %u), dpc %u, jobs %u/%u\n", i,
               info.core[i].pc_version, info.core[i].isr_count, info.core[i].isr_unclaimed,
               info.core[i].dpc_count, info.core[i].jobs_submitted, info.core[i].jobs_completed);
    return 0;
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

/* Learn, "DXCore adapter attribute GUIDs" */
static const struct { const char *name; GUID g; } attrs[] = {
    { "HW:NPU", { 0xd46140c4, 0xadd7, 0x451b, { 0x9e, 0x56, 0x06, 0xfe, 0x8c, 0x3b, 0x58, 0xed } } },
    { "HW:GPU", { 0xb69eb219, 0x3ded, 0x4464, { 0x97, 0x9f, 0xa0, 0x0b, 0xd4, 0x68, 0x70, 0x06 } } },
    { "HW:COMPUTE_ACCELERATOR", { 0xe0b195da, 0x58ef, 0x4a22, { 0x90, 0xf1, 0x1f, 0x28, 0x16, 0x9c, 0xab, 0x8d } } },
    { "HW:MEDIA_ACCELERATOR", { 0x66bdb96a, 0x050b, 0x44c7, { 0xa4, 0xfd, 0xd1, 0x44, 0xce, 0x0a, 0xb4, 0x43 } } },
    { "D3D11_GRAPHICS", { 0x8c47866b, 0x7583, 0x450d, { 0xf0, 0xf0, 0x6b, 0xad, 0xa8, 0x95, 0xaf, 0x4b } } },
    { "D3D12_GRAPHICS", { 0x0c9ece4d, 0x2f6e, 0x4f01, { 0x8c, 0x96, 0xe8, 0x9e, 0x33, 0x1b, 0x47, 0xb1 } } },
    { "D3D12_CORE_COMPUTE", { 0x248e2800, 0xa793, 0x4724, { 0xab, 0xaa, 0x23, 0xa6, 0xde, 0x1b, 0xe0, 0x90 } } },
    { "D3D12_GENERIC_ML", { 0xb71b0d41, 0x1088, 0x422f, { 0xa2, 0x7c, 0x02, 0x50, 0xb7, 0xd3, 0xa9, 0x88 } } },
    { "D3D12_GENERIC_MEDIA", { 0x8eb2c848, 0x82f6, 0x4b49, { 0xaa, 0x87, 0xae, 0xcf, 0xcf, 0x01, 0x74, 0xc6 } } },
};

#define DXP_INSTANCE_LUID       0u
#define DXP_DRIVER_DESCRIPTION  2u
#define DXP_IS_HARDWARE         11u

/* every adapter of the four hardware types, once each by LUID */
static void dxcore_list(void)
{
    typedef HRESULT (WINAPI *CREATE)(REFIID, void **);
    HMODULE m = LoadLibraryA("dxcore.dll");
    CREATE create = m ? (CREATE)(void *)GetProcAddress(m, "DXCoreCreateAdapterFactory") : NULL;
    DXF *f = NULL;
    LUID seen[32];
    unsigned int nseen = 0, t, i, a;
    HRESULT hr;

    printf("DXCore:\n");
    if (!create) {
        printf("  no dxcore.dll (WinPE?)\n");
        return;
    }
    hr = create(&IID_DXF, (void **)&f);
    if (FAILED(hr) || !f) {
        printf("  DXCoreCreateAdapterFactory 0x%08lx\n", (unsigned long)hr);
        return;
    }
    for (t = 0; t < 4; t++) {
        DXL *l = NULL;

        hr = f->v->CreateAdapterList(f, 1, &attrs[t].g, &IID_DXL, (void **)&l);
        if (FAILED(hr) || !l) {
            printf("  CreateAdapterList(%s) 0x%08lx\n", attrs[t].name, (unsigned long)hr);
            continue;
        }
        for (i = 0; i < l->v->GetAdapterCount(l); i++) {
            DXA *ad = NULL;
            LUID luid;
            char desc[256];
            unsigned char hw = 0;
            unsigned int s;

            if (FAILED(l->v->GetAdapter(l, i, &IID_DXA, (void **)&ad)) || !ad)
                continue;
            memset(&luid, 0, sizeof(luid));
            (void)ad->v->GetProperty(ad, DXP_INSTANCE_LUID, sizeof(luid), &luid);
            for (s = 0; s < nseen; s++)
                if (seen[s].LowPart == luid.LowPart && seen[s].HighPart == luid.HighPart)
                    break;
            if (s == nseen && nseen < 32) {
                seen[nseen++] = luid;
                memset(desc, 0, sizeof(desc));
                (void)ad->v->GetProperty(ad, DXP_DRIVER_DESCRIPTION, sizeof(desc) - 1, desc);
                (void)ad->v->GetProperty(ad, DXP_IS_HARDWARE, sizeof(hw), &hw);
                printf("  luid %08lx:%08lx \"%s\"%s:", (unsigned long)luid.HighPart, luid.LowPart, desc,
                       hw ? "" : " (software)");
                for (a = 0; a < sizeof(attrs) / sizeof(attrs[0]); a++)
                    if (ad->v->IsAttributeSupported(ad, &attrs[a].g))
                        printf(" %s", attrs[a].name);
                printf("\n");
            }
            ad->v->Release(ad);
        }
        l->v->Release(l);
    }
    f->v->Release(f);
}

int main(void)
{
    KMT_ADAPTERINFO info[16];
    KMT_ENUMADAPTERS2 en;
    KMT_HANDLE npu = 0;
    LUID npuLuid = { 0, 0 };
    ULONG i;
    LONG st;
    int rc = 1;

    kmt_resolve_all(&kmt);
    if (!kmt.ok) {
        printf("FAIL: the D3DKMT thunks did not resolve\n");
        return 2;
    }
    memset(&en, 0, sizeof(en));
    en.NumAdapters = 16;
    en.pAdapters = info;
    st = kmt.EnumAdapters2(&en);
    if (st < 0) {
        printf("FAIL: D3DKMTEnumAdapters2 0x%08lx\n", (unsigned long)st);
        return 2;
    }
    printf("D3DKMT: %lu adapters\n", en.NumAdapters);
    for (i = 0; i < en.NumAdapters && i < 16; i++) {
        LONG tst = 0, pst = 0;
        UINT type = kmt_adapter_type(&kmt, info[i].hAdapter, &tst);
        int ours = kmt_ping(&kmt, info[i].hAdapter, &pst);

        printf("adapter %lu: luid %08lx:%08lx, %lu sources, type ", i, (unsigned long)info[i].AdapterLuid.HighPart,
               info[i].AdapterLuid.LowPart, info[i].NumOfSources);
        if (tst < 0)
            printf("(query 0x%08lx)\n", (unsigned long)tst);
        else
            print_type(type);
        printf("  RKNPU_ESCAPE_PING: %s (escape 0x%08lx)\n", ours ? "rknpumcdm" : "no", (unsigned long)pst);
        if (ours && !npu) {
            npu = info[i].hAdapter;
            npuLuid = info[i].AdapterLuid;
            rc = test_npu(npu);
        }
    }
    for (i = 0; i < en.NumAdapters && i < 16; i++) {
        KMT_CLOSEADAPTER c = { info[i].hAdapter };

        (void)kmt.CloseAdapter(&c);
    }
    dxcore_list();
    if (!npu)
        printf("RESULT: no rknpumcdm adapter\n");
    else
        printf("RESULT: rknpumcdm adapter luid %08lx:%08lx, escape round trip %s\n",
               (unsigned long)npuLuid.HighPart, npuLuid.LowPart, rc == 0 ? "OK" : "FAILED");
    return rc;
}
