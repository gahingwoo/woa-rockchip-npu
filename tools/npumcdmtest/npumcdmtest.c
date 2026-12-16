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
 *   npumcdmtest burn [S] [--cores C] [--k K] [--n N] [--m M] [--reps R]
 *                        M1: charsiu's RK3588 int32 GEMM (rk3588_gemm_bench,
 *                        default K = N = 1024, M = 64, C = 3, R = 200 a
 *                        round) through D3DKMTRender, round after round
 *                        for S seconds (default 30): what to watch in Task
 *                        Manager. Every round checks the NPU's output
 *                        against the CPU's, bit for bit, and the driver's
 *                        per-core counters (IOCTL_RKNPU_MCDM_INFO) are
 *                        printed after each round and at the end, with
 *                        dxgkrnl's own running time per node
 *                        (D3DKMTQueryStatistics), what Task Manager draws.
 *
 * Exit: 0 the NPU adapter answered the escape round trip (burn: every
 * round exact, every core used ran jobs, none faulted); 1 no rknpumcdm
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
#include "rknpu_mcdm.h"
#include "xport_d3dkmt.h"
#include "d3dkmt_min.h"

/* charsiu's tools/rk3588_gemm_bench.c, built into this program with its
 * main renamed (port/Makefile) */
int rk3588_bench_main(int argc, char **argv);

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

/* M1's counters (IOCTL_RKNPU_MCDM_INFO) on a device of its own; 0 if the
 * driver is M0 or the device would not open. */
static int mcdm_info(KMT_HANDLE adapter, rknpu_mcdm_info *mi)
{
    KMT_CREATEDEVICE cd;
    KMT_DESTROYDEVICE dd;
    unsigned int got = 0;
    LONG st;
    int r;

    memset(mi, 0, sizeof(*mi));
    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = adapter;
    if (kmt.CreateDevice(&cd) < 0)
        return 0;
    r = escape_ioctl(adapter, cd.hDevice, IOCTL_RKNPU_MCDM_INFO, NULL, 0, mi, sizeof(*mi), &got, &st);
    dd.hDevice = cd.hDevice;
    (void)kmt.DestroyDevice(&dd);
    return !r && got >= sizeof(*mi);
}

static void print_mcdm_info(KMT_HANDLE adapter)
{
    rknpu_mcdm_info mi;
    unsigned int i;

    if (!mcdm_info(adapter, &mi)) {
        printf("  MCDM_INFO: none (an M0 driver: jobs go by escape only)\n");
        return;
    }
    printf("  MCDM_INFO: M%u, Render path %s, %u core nodes (paging node %u), heaps %u (%u KiB), maps %u/%u, "
           "submissions without a job %u (paging node and empty)\n", mi.version, (mi.caps & RKNPU_MCDM_CAP_RENDER) ? "on" : "OFF",
           mi.cores, mi.paging_node, mi.heaps, mi.heap_kib, mi.maps, mi.unmaps, mi.other_submits);
    for (i = 0; i < mi.cores && i < RKNPU_NUM_CORES; i++)
        printf("  node %u: renders %u (refused %u, empty %u), started %u, completed %u (faulted %u), "
               "preempted %u, resets %u, deepest queue %u\n", i, mi.renders[i], mi.refused[i], mi.empty_renders[i],
               mi.started[i], mi.completed[i], mi.faulted[i], mi.preempted[i], mi.resets[i], mi.queue_max[i]);
    printf("  last submission's private data: %u bytes, this submission %u..%u, first word 0x%08x%s\n",
           mi.last_priv_size, mi.last_priv_start, mi.last_priv_end, mi.last_priv_magic,
           mi.last_priv_magic == 0x31504D4Eu ? " (a job)" : "");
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
    print_mcdm_info(adapter);
    return 0;
}

/* ---------------------------------------------------------------- DXCore */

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

/* ------------------------------------------------------------------ burn */

/*
 * dxgkrnl's own running time per node (D3DKMTQueryStatistics, what the
 * "GPU Engine" counters and Task Manager's engine graphs come from), for
 * the whole adapter and for this process, in 100 ns units; -1 if it will
 * not say. D3DKMT_QUERYSTATISTICS from the WDK 26100 d3dkmthk.h: 0x328
 * bytes, Type at 0, AdapterLuid at 4, hProcess at 0x10, the result at
 * 0x18 (RunningTime first in both answers used), QueryNode.NodeId at 0x320.
 */
static LUID burn_luid;     /* the adapter burn runs on (open_npu) */

#define KQS_SIZE            0x328
#define KQS_NODE            5   /* D3DKMT_QUERYSTATISTICS_NODE */
#define KQS_PROCESS_NODE    6   /* D3DKMT_QUERYSTATISTICS_PROCESS_NODE */

static LONGLONG node_running(LUID luid, HANDLE process, ULONG node)
{
    static KMT_FN qs;
    static int looked;
    unsigned char b[KQS_SIZE];

    if (!looked) {
        qs = kmt_resolve("QueryStatistics");
        looked = 1;
    }
    if (!qs)
        return -1;
    memset(b, 0, sizeof(b));
    *(UINT *)(b + 0) = process ? KQS_PROCESS_NODE : KQS_NODE;
    memcpy(b + 4, &luid, sizeof(luid));
    *(HANDLE *)(b + 0x10) = process;
    *(ULONG *)(b + 0x320) = node;
    if (qs(b) < 0)
        return -1;
    return *(LONGLONG *)(b + 0x18);
}

static void running_print(const char *when, LUID luid, HANDLE self, const LONGLONG *g0, const LONGLONG *p0,
                          double seconds)
{
    ULONG n;

    printf("burn: dxgkrnl running time %s (D3DKMTQueryStatistics; Task Manager's engine graphs):\n", when);
    for (n = 0; n < 4; n++) {
        LONGLONG g = node_running(luid, NULL, n), p = self ? node_running(luid, self, n) : -1;

        if (g < 0 || g0[n] < 0)
            printf("  node %lu: not reported\n", n);
        else
            printf("  node %lu: adapter %.1f ms (%.1f%%), this process %.1f ms\n", n, (g - g0[n]) / 1e4,
                   seconds > 0 ? (g - g0[n]) / 1e5 / seconds : 0.0, (p >= 0 && p0[n] >= 0) ? (p - p0[n]) / 1e4 : -1.0);
    }
}

static int burn(KMT_HANDLE adapter, int argc, char **argv)
{
    char *bargv[16], cores[8] = "3", k[16] = "1024", n[16] = "1024", m[16] = "64", reps[16] = "200";
    unsigned int seconds = 30, ncores = 3, round = 0, bad = 0, c;
    rknpu_mcdm_info m0, m1, mp;
    LONGLONG g0[4], p0[4];
    HANDLE self;
    ULONGLONG t0, now;
    int i, bargc, rc;

    if (argc > 0 && argv[0][0] != '-')
        seconds = (unsigned int)atoi(argv[0]), argc--, argv++;
    for (i = 0; i + 1 < argc; i += 2) {
        char *dst = !strcmp(argv[i], "--cores") ? cores : !strcmp(argv[i], "--k") ? k :
                    !strcmp(argv[i], "--n") ? n : !strcmp(argv[i], "--m") ? m :
                    !strcmp(argv[i], "--reps") ? reps : NULL;

        if (!dst) {
            printf("burn: unknown option %s\n", argv[i]);
            return 2;
        }
        snprintf(dst, 16, "%s", argv[i + 1]);
    }
    ncores = (unsigned int)atoi(cores);
    if (seconds == 0 || seconds > 3600 || ncores < 1 || ncores > RKNPU_NUM_CORES) {
        printf("burn: seconds 1..3600, --cores 1..3\n");
        return 2;
    }
    if (!mcdm_info(adapter, &m0)) {
        printf("FAIL: burn needs an M1 rknpumcdm (no MCDM_INFO)\n");
        return 2;
    }
    if (!(m0.caps & RKNPU_MCDM_CAP_RENDER)) {
        printf("FAIL: the driver's Render path is off (bypass mode?)\n");
        return 2;
    }
    /* charsiu over the Render path, unless the caller asked for another */
    if (!getenv("CHARSIU_NPU_TRANSPORT"))
        _putenv("CHARSIU_NPU_TRANSPORT=mcdm");
    printf("burn: %u s of rk3588_gemm_bench --k %s --n %s --m %s --cores %s --reps %s (transport %s); watch "
           "Task Manager, NPU 0\n", seconds, k, n, m, cores, reps, getenv("CHARSIU_NPU_TRANSPORT"));
    self = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId());
    for (c = 0; c < 4; c++) {
        g0[c] = node_running(burn_luid, NULL, c);
        p0[c] = self ? node_running(burn_luid, self, c) : -1;
    }
    mp = m0;
    t0 = GetTickCount64();
    do {
        bargc = 0;
        bargv[bargc++] = "rk3588_gemm_bench";
        bargv[bargc++] = "--k"; bargv[bargc++] = k;
        bargv[bargc++] = "--n"; bargv[bargc++] = n;
        bargv[bargc++] = "--m"; bargv[bargc++] = m;
        bargv[bargc++] = "--cores"; bargv[bargc++] = cores;
        bargv[bargc++] = "--reps"; bargv[bargc++] = reps;
        bargv[bargc] = NULL;
        fflush(stdout);
        rc = rk3588_bench_main(bargc, bargv);
        fflush(stdout);
        round++;
        if (rc != 0) {
            bad++;
            printf("burn: round %u: rk3588_gemm_bench exited %d (FAIL: not exact, or a job failed)\n", round, rc);
        }
        now = GetTickCount64();
        if (mcdm_info(adapter, &m1)) {
            printf("burn: %5.1f s, round %u:", (now - t0) / 1000.0, round);
            for (c = 0; c < m1.cores && c < RKNPU_NUM_CORES; c++)
                printf(" core %u +%u jobs", c, m1.completed[c] - mp.completed[c]);
            printf("\n");
            mp = m1;
        }
    } while (now - t0 < (ULONGLONG)seconds * 1000 && bad < 3);

    if (!mcdm_info(adapter, &m1)) {
        printf("FAIL: MCDM_INFO after the burn\n");
        return 2;
    }
    printf("burn: %u rounds in %.1f s, %u failed\n", round, (GetTickCount64() - t0) / 1000.0, bad);
    running_print("over the burn", burn_luid, self, g0, p0, (GetTickCount64() - t0) / 1000.0);
    if (self)
        CloseHandle(self);
    print_mcdm_info(adapter);
    for (c = 0; c < m1.cores && c < RKNPU_NUM_CORES; c++) {
        unsigned int done = m1.completed[c] - m0.completed[c], flt = m1.faulted[c] - m0.faulted[c];

        printf("  core %u: %u jobs through dxgkrnl (%u rendered, %u started, %u refused, %u faulted, %u preempted, "
               "%u resets), %.0f jobs/s\n", c, done, m1.renders[c] - m0.renders[c], m1.started[c] - m0.started[c],
               m1.refused[c] - m0.refused[c], flt,
               m1.preempted[c] - m0.preempted[c], m1.resets[c] - m0.resets[c],
               done / ((GetTickCount64() - t0) / 1000.0));
        if (flt || (c < ncores && done == 0))
            bad++;
    }
    printf("RESULT: burn %s\n", bad ? "FAILED" : "PASS (every round exact, every core ran jobs)");
    return bad ? 2 : 0;
}

/* The adapter that answers the ping, opened (by the first method that finds it). */
static KMT_HANDLE open_npu(void)
{
    KMT_ADAPTERINFO info[KMT_MAX_ADAPTERS];
    KMT_OPENADAPTERFROMLUID o;
    ULONG step, i, n;
    LUID luid;
    int found = 0;

    for (step = 0; step < KMT_LIST_STEPS && !found; step++) {
        const char *how = "";

        n = kmt_list_adapters(&kmt, step, info, &how);
        for (i = 0; i < n && !found; i++)
            if (kmt_ping(&kmt, info[i].hAdapter, NULL)) {
                luid = info[i].AdapterLuid;
                found = 1;
            }
        kmt_close_all(&kmt, info, n);
    }
    if (!found)
        return 0;
    memset(&o, 0, sizeof(o));
    o.AdapterLuid = luid;
    burn_luid = luid;
    return kmt.OpenAdapterFromLuid(&o) >= 0 ? o.hAdapter : 0;
}

int main(int argc, char **argv)
{
    KMT_ADAPTERINFO info[KMT_MAX_ADAPTERS];
    KMT_HANDLE npu = 0;
    LUID npuLuid = { 0, 0 };
    const char *npuHow = "";
    ULONG step, i, n;
    int rc = 1;

    kmt_resolve_all(&kmt);
    if (!kmt.ok) {
        printf("FAIL: the D3DKMT thunks did not resolve\n");
        return 2;
    }
    if (argc >= 2 && !strcmp(argv[1], "burn")) {
        KMT_HANDLE a = open_npu();
        KMT_CLOSEADAPTER ca;

        setvbuf(stdout, NULL, _IONBF, 0);
        if (!a) {
            printf("RESULT: no rknpumcdm adapter by any method\n");
            return 1;
        }
        rc = burn(a, argc - 2, argv + 2);
        ca.hAdapter = a;
        (void)kmt.CloseAdapter(&ca);
        return rc;
    }
    /* Every method, so the board run shows what each one finds; the NPU
     * is the first adapter that answers the ping, in xport_d3dkmt.c's order. */
    for (step = 0; step < KMT_LIST_STEPS; step++) {
        const char *how = "";

        n = kmt_list_adapters(&kmt, step, info, &how);
        if (step == 0 && !kmt.EnumAdapters3)
            printf("D3DKMT: %s: not on this Windows\n", how);
        else
            printf("D3DKMT: %s: %lu adapters\n", how, n);
        for (i = 0; i < n; i++) {
            LONG tst = 0, pst = 0;
            UINT type = kmt_adapter_type(&kmt, info[i].hAdapter, &tst);
            int ours = kmt_ping(&kmt, info[i].hAdapter, &pst);

            printf("  adapter %lu: luid %08lx:%08lx, %lu sources, type ", i,
                   (unsigned long)info[i].AdapterLuid.HighPart, info[i].AdapterLuid.LowPart, info[i].NumOfSources);
            if (tst < 0)
                printf("(query 0x%08lx)\n", (unsigned long)tst);
            else
                print_type(type);
            printf("    RKNPU_ESCAPE_PING: %s (escape 0x%08lx)\n", ours ? "rknpumcdm" : "no", (unsigned long)pst);
            if (ours && !npu) {
                npu = info[i].hAdapter;
                npuLuid = info[i].AdapterLuid;
                npuHow = how;
                rc = test_npu(npu);
            }
        }
        kmt_close_all(&kmt, info, n);
    }
    dxcore_list();
    if (!npu)
        printf("RESULT: no rknpumcdm adapter by any method\n");
    else
        printf("RESULT: rknpumcdm adapter luid %08lx:%08lx (found by %s), escape round trip %s\n",
               (unsigned long)npuLuid.HighPart, npuLuid.LowPart, npuHow, rc == 0 ? "OK" : "FAILED");
    return rc;
}
