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
 *   npumcdmtest burn [S] [--cores C] [--k K] [--n N] [--m M] [--reps R] [--hold H]
 *                    [--resets 1]
 *                        M1: charsiu's RK3588 int32 GEMM (rk3588_gemm_bench,
 *                        default K = N = 1024, M = 64, C = 3, R = 200 a
 *                        round) through D3DKMTRender, round after round
 *                        for S seconds (default 30): what to watch in Task
 *                        Manager. Every round checks the NPU's output
 *                        against the CPU's, bit for bit, and the driver's
 *                        per-core counters (IOCTL_RKNPU_MCDM_INFO) are
 *                        printed after each round and at the end, with
 *                        dxgkrnl's own running time per node
 *                        (D3DKMTQueryStatistics), what Task Manager draws,
 *                        and the NPU memory Task Manager shows (PDH GPU
 *                        Adapter Memory) beside the driver's live heaps.
 *                        --hold H keeps H MiB of NPU buffers for the burn.
 *                        At the end: the paging node's (Copy) running
 *                        time beside the driver's measured paging work,
 *                        the --hold maps and unmaps included.
 *                        --resets 1 asks for a core reset over the escape a
 *                        thousand times a second meanwhile, on every core in
 *                        turn, from another D3DKMT device of this process: a
 *                        busy core refuses, and no job may fail or give a
 *                        wrong result.
 *
 *   npumcdmtest stats    dxgkrnl's statistics for the NPU adapter now
 *                        (totals since boot), as burn prints them.
 *
 *   npumcdmtest hang [--core C] [--wait S] [--burn B]
 *                        M2: one job that never ends on core C (default 0),
 *                        then what recovered it within S seconds (default
 *                        30): the job's status, the driver's engine reset,
 *                        preemption and core reset counters per node, and
 *                        dxgkrnl's events; then burn B seconds (default 10,
 *                        0 for none). One run is one TDR.
 *
 *   npumcdmtest reset [S]
 *                        core resets over the escape, on every core in turn,
 *                        for S seconds (default 60), with nothing else on the
 *                        NPU: dxgkrnl lets one process at a time have the
 *                        adapter, so beside jobs it is burn --resets 1.
 *
 * Exit: 0 the NPU adapter answered the escape round trip (burn: every
 * round exact, every core used ran jobs, none faulted, no reset; hang:
 * one engine reset on that core only, then the burn passed); 1 no rknpumcdm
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

/* M1's counters (IOCTL_RKNPU_MCDM_INFO) on a device of its own: the bytes
 * the driver filled (RKNPU_MCDM_INFO_V2_SIZE from M2), 0 if the driver is
 * M0 or the device would not open. */
static unsigned int mcdm_info(KMT_HANDLE adapter, rknpu_mcdm_info *mi)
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
    return !r && got >= RKNPU_MCDM_INFO_V1_SIZE ? got : 0;
}

/* The counters of MCDM_TRIO (CHARSIU_MCDM_TRIO), 0 from a driver without it. */
static int trio_info(KMT_HANDLE adapter, rknpu_mcdm_trio_info *ti)
{
    KMT_CREATEDEVICE cd;
    KMT_DESTROYDEVICE dd;
    unsigned int got = 0;
    LONG st;
    int r;

    memset(ti, 0, sizeof(*ti));
    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = adapter;
    if (kmt.CreateDevice(&cd) < 0)
        return 0;
    r = escape_ioctl(adapter, cd.hDevice, IOCTL_RKNPU_MCDM_TRIO_INFO, NULL, 0, ti, sizeof(*ti), &got, &st);
    dd.hDevice = cd.hDevice;
    (void)kmt.DestroyDevice(&dd);
    if (!r && got >= RKNPU_MCDM_TRIO_INFO_V1_SIZE)
        return 1;
    memset(ti, 0, sizeof(*ti));
    return 0;
}

/*
 * The NPU temperature two ways: what dxgkrnl hands Task Manager
 * (D3DKMTQueryAdapterInfo KMTQAITYPE_ADAPTERPERFDATA, 62: dxgkrnl asks the
 * driver's QAI 25; D3DKMT_ADAPTER_PERFDATA, Temperature in deci-Celsius at
 * offset 56) and the driver's own last TSADC reading (MCDM_INFO).
 */
#define KMTQAI_ADAPTERPERFDATA      62
static void print_temp(KMT_HANDLE adapter, const rknpu_mcdm_info *mi, unsigned int got)
{
    static const char *states[] = { "off", "read", "gated or in reset (never read)", "not sampling",
                                    "not mapped" };
    KMT_QUERYADAPTERINFO q;
    ULONGLONG pd[8];
    ULONG dc;
    LONG st;

    memset(pd, 0, sizeof(pd));
    memset(&q, 0, sizeof(q));
    q.hAdapter = adapter;
    q.Type = KMTQAI_ADAPTERPERFDATA;
    q.pPrivateDriverData = pd;
    q.PrivateDriverDataSize = sizeof(pd);
    st = kmt.QueryAdapterInfo(&q);
    memcpy(&dc, (const unsigned char *)pd + 56, sizeof(dc));
    printf("  temperature: dxgkrnl's ADAPTERPERFDATA 0x%08lx: %lu (%.1f C), Task Manager shows %s\n",
           (unsigned long)st, (unsigned long)dc, dc / 10.0, st >= 0 && dc / 10 != 0 ? "it" : "nothing");
    if (got >= RKNPU_MCDM_INFO_V3_SIZE && (mi->caps & RKNPU_MCDM_CAP_TEMP))
        printf("  temperature: the driver's TSADC channel 6: %s, code %u = %.1f C, %u readings\n",
               mi->temp_state < sizeof(states) / sizeof(states[0]) ? states[mi->temp_state] : "?",
               mi->temp_code, mi->temp_mc / 1000.0, mi->temp_reads);
}

/* The M2 counters are there. */
static int mcdm_m2(const rknpu_mcdm_info *mi, unsigned int got)
{
    return got >= RKNPU_MCDM_INFO_V2_SIZE && (mi->caps & RKNPU_MCDM_CAP_TDR);
}

/* The paging node's counters are there (PagingOnNode). */
static int mcdm_paging(const rknpu_mcdm_info *mi, unsigned int got)
{
    return got >= RKNPU_MCDM_INFO_V4_SIZE && (mi->caps & RKNPU_MCDM_CAP_PAGING);
}

static void print_mcdm_info(KMT_HANDLE adapter)
{
    rknpu_mcdm_info mi;
    unsigned int i, got = mcdm_info(adapter, &mi);

    if (!got) {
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
    printf("  switches (Device Parameters): CoreEngineType %u/%u/%u (0 OTHER, 1 3D, 6 COPY), NodePerfData %u, "
           "NPU clock %u Hz\n", mi.engine_type[0], mi.engine_type[1], mi.engine_type[2], mi.node_perf_data,
           mi.npu_hz);
    printf("  dxgkrnl's perf queries: NODEPERFDATA %u asks (last 0x%08x), ADAPTERPERFDATA %u (0x%08x), "
           "CAPS %u (0x%08x), GPUVERSION %u (0x%08x)\n", mi.perf_asks[0], mi.perf_status[0], mi.perf_asks[1],
           mi.perf_status[1], mi.perf_asks[2], mi.perf_status[2], mi.perf_asks[3], mi.perf_status[3]);
    if (!mcdm_m2(&mi, got)) {
        printf("  M2 counters: none (a driver before M2)\n");
        return;
    }
    for (i = 0; i < mi.cores && i < RKNPU_NUM_CORES; i++)
        printf("  node %u TDR: engine resets %u, jobs aborted %u, entries handed back %u, preemption asked %u "
               "answered %u, faults reported %u, core resets %u (_DSM failed %u, last 0x%08x in %u us), fences "
               "completed %u submitted %u last aborted %u\n", i, mi.engine_resets[i], mi.aborted[i], mi.dropped[i],
               mi.preempt_asks[i], mi.preempted[i], mi.fault_notes[i], mi.resets[i], mi.reset_fails[i],
               mi.last_reset_status[i], mi.last_reset_us[i], mi.last_completed[i], mi.last_submitted[i],
               mi.last_aborted[i]);
    printf("  adapter: ResetFromTimeout %u, RestartFromTimeout %u, cancels %u, paging-node preemptions %u; "
           "switches FaultReport %u, ResetEngineStrict %u\n", mi.adapter_resets, mi.adapter_restarts, mi.cancels,
           mi.paging_preempts, mi.fault_report, mi.reset_strict);
    if (got >= RKNPU_MCDM_INFO_V3_SIZE)
        printf("  QueryEngineStatus: asked %u/%u/%u, not responsive %u/%u/%u\n", mi.status_asks[0],
               mi.status_asks[1], mi.status_asks[2], mi.unresponsive[0], mi.unresponsive[1], mi.unresponsive[2]);
    if (mi.caps & RKNPU_MCDM_CAP_TRIO) {
        rknpu_mcdm_trio_info ti;

        if (trio_info(adapter, &ti) && ti.chains + ti.chain_not != 0)
            printf("  chains (CHARSIU_MCDM_CHAIN): %u started, %u tasks linked, %u jobs not linked, %u interrupts before "
                   "the end (PC_TASK_STATUS 0x%x), %u jobs stopped inside one (PC_TASK_STATUS 0x%x, raw 0x%x)\n", ti.chains,
                   ti.chain_links, ti.chain_not, ti.chain_early, ti.chain_status, ti.chain_stops, ti.chain_stop_task,
                   ti.chain_stop_raw);
        if (ti.device)
            printf("  MCDM_TRIO jobs (not dxgkrnl's): started %u/%u/%u, completed %u/%u/%u, failed %u/%u/%u (stopped by the "
                   "driver %u/%u/%u), core busy %u/%u/%u, refused %u; heaps taken back %u times, %u jobs waited for, %u "
                   "not started then\n", ti.started[0], ti.started[1], ti.started[2], ti.completed[0], ti.completed[1],
                   ti.completed[2], ti.failed[0], ti.failed[1], ti.failed[2], ti.stopped[0], ti.stopped[1],
                   ti.stopped[2], ti.busy[0], ti.busy[1], ti.busy[2], ti.refused, ti.holds, ti.held_jobs, ti.held_busy);
        if (ti.device && (mi.caps & RKNPU_MCDM_CAP_ACCT))
            for (i = 0; i < mi.cores && i < RKNPU_NUM_CORES; i++)
                printf("  core %u: MCDM_TRIO jobs ran %.1f ms, accounting packets told dxgkrnl %.1f ms (%.1f%%): %u that lasted "
                       "(%u ended early, longest %u us, at most %u us late), %u with nothing to tell; %.1f ms dropped as too "
                       "old\n", i, ti.ran_us[i] / 1000.0, ti.told_us[i] / 1000.0,
                       ti.ran_us[i] ? 100.0 * (double)ti.told_us[i] / (double)ti.ran_us[i] : 0.0, ti.acct_packets[i],
                       ti.acct_cut[i], ti.acct_max_us[i], ti.acct_late_us[i], ti.acct_empty[i], ti.dropped_us[i] / 1000.0);
    }
    if (mcdm_paging(&mi, got)) {
        printf("  paging node %u: PagingOnNode %s, %u packets (longest %u us, deepest queue %u), operations %u on "
               "the node (%.1f ms) and %u synchronous (%.1f ms), node busy %.1f ms\n", mi.paging_node,
               mi.paging_on_node ? "on" : "off (work done while the paging buffer is built)", mi.paging_packets,
               mi.paging_max_us, mi.paging_queue_max, mi.paging_ops_node, mi.paging_work_us_node / 1000.0,
               mi.paging_ops_sync, mi.paging_work_us_sync / 1000.0, mi.paging_busy_us / 1000.0);
        printf("  paging node %u: fences completed %u submitted %u, engine resets %u (last aborted %u), handed "
               "back %u, ring full %u, packets without a record %u, maps failed %u\n", mi.paging_node,
               mi.paging_last_completed, mi.paging_last_submitted, mi.paging_engine_resets, mi.paging_last_aborted,
               mi.paging_dropped, mi.paging_ring_full, mi.paging_unexact, mi.paging_map_fails);
    }
    print_temp(adapter, &mi, got);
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
 * dxgkrnl's own running time per node, what the "GPU Engine" counters and
 * Task Manager's engine graphs come from, read two ways:
 *
 *   D3DKMTQueryStatistics: ADAPTER (does the call work at all: segments and
 *   nodes), then per node NODE, NODE2 and PROCESS_NODE (this process).
 *   D3DKMT_QUERYSTATISTICS from the WDK 26100 d3dkmthk.h: 0x328 bytes, Type
 *   at 0, AdapterLuid at 4, hProcess at 0x10, the result at 0x18
 *   (RunningTime first for the node answers; NbSegments, NodeCount for the
 *   adapter), the query's node at 0x320. The buffer is 8-byte aligned: the
 *   first burn readout used a byte array and every query came back "not
 *   reported". win32u's NtGdiDdDDIQueryStatistics first, gdi32's
 *   D3DKMTQueryStatistics if that fails.
 *   PDH: "\GPU Engine(*luid_<ours>*)\Running Time", every instance (one per
 *   process and engine), raw 100 ns counts: exactly Task Manager's source.
 *
 * Both are per process as well as per node, and a process's numbers exist
 * only while it has a device on the adapter: charsiu opens and closes its
 * device every round, so a snapshot before and after the burn (the first
 * board readouts, 2026-12-16) saw this process with no device, PROCESS_NODE
 * 0xC000000D and no instance for the core nodes. So the burn keeps a device
 * of its own with a context on every core node for its whole length, and a
 * thread samples everything once a second; each series adds up its rises,
 * and a fall (an instance made again) counts from 0. A series first seen
 * during the burn starts from 0.
 *
 * NODE and NODE2 ask the driver for DXGKQAITYPE_NODEPERFDATA (24) at WDDM
 * 2.4 and up (maliwddm docs/PERFDATA.md): with rknpumcdm's NodePerfData 0
 * they fail with STATUS_NOT_SUPPORTED, the driver's own answer.
 */
#define KQS_SIZE            0x328
#define KQS_ADAPTER         0
#define KQS_SEGMENT         3
#define KQS_NODE            5
#define KQS_PROCESS_NODE    6
#define KQS_NODE2           18
#define KQS_NODES           4
#define KQS_TYPES           3
#define PDH_SERIES          128

static LUID burn_luid;     /* the adapter burn runs on (open_npu) */

/* a counter that only rises, sampled: what it rose by */
typedef struct {
    LONGLONG last, total;
    int seen;
} KQS_ACC;

static void acc_add(KQS_ACC *a, LONGLONG v, int baseline)
{
    if (!a->seen) {
        a->seen = 1;
        a->last = baseline ? v : 0;
    }
    a->total += v >= a->last ? v - a->last : v;
    a->last = v;
}

typedef struct {
    char name[200];
    int node;
    KQS_ACC acc;
} PDH_SERIES_ACC;

typedef struct {
    LONG st_adapter;
    ULONG segments, nodes;
    LONG st[KQS_TYPES][KQS_NODES];          /* NODE, NODE2, PROCESS_NODE: the last status */
    LONG st_ok[KQS_TYPES][KQS_NODES];       /* the last success, if any */
    KQS_ACC run[KQS_TYPES][KQS_NODES];
    int pdh_ok;
    ULONG pdh_instances, pdh_max_instances, nseries, samples;
    PDH_SERIES_ACC series[PDH_SERIES];
    HANDLE self;
    int baseline;                           /* this sample sets the baseline */
    /* memory: what Task Manager's NPU memory fields read, and the driver's heaps */
    KMT_HANDLE adapter;                     /* for MCDM_INFO; 0: not sampled */
    int mem_pdh, mem_seen;
    ULONGLONG shared_last, shared_max, ded_max, proc_last, proc_max;
    LONG seg_st[2];
    ULONGLONG seg_limit[2], seg_committed_max[2], seg_resident_max[2], seg_resident_last[2];
    ULONGLONG heap_last, heap_max;
} KQS_SNAP;

static LONG kqs_call(KMT_FN qs, LUID luid, UINT type, HANDLE process, ULONG node, ULONGLONG *res)
{
    ULONGLONG b[KQS_SIZE / 8];
    unsigned char *p = (unsigned char *)b;
    LONG st;

    memset(b, 0, sizeof(b));
    *(UINT *)(p + 0) = type;
    memcpy(p + 4, &luid, sizeof(luid));
    *(HANDLE *)(p + 0x10) = process;
    if (type == KQS_NODE2) {
        *(UINT16 *)(p + 0x320) = 0;             /* PhysicalAdapterIndex */
        *(UINT16 *)(p + 0x322) = (UINT16)node;  /* NodeOrdinal */
    } else {
        *(ULONG *)(p + 0x320) = node;
    }
    st = qs(b);
    memcpy(res, p + 0x18, 32);
    return st;
}

static LONG kqs(LUID luid, UINT type, HANDLE process, ULONG node, ULONGLONG *res)
{
    static KMT_FN qw, qg;
    static int looked;
    LONG st = (LONG)0xC0000002;     /* STATUS_NOT_IMPLEMENTED: no thunk */

    if (!looked) {
        HMODULE w = LoadLibraryA("win32u.dll"), g = LoadLibraryA("gdi32.dll");

        qw = w ? (KMT_FN)(void *)GetProcAddress(w, "NtGdiDdDDIQueryStatistics") : NULL;
        qg = g ? (KMT_FN)(void *)GetProcAddress(g, "D3DKMTQueryStatistics") : NULL;
        looked = 1;
    }
    res[0] = res[1] = res[2] = res[3] = 0;
    if (qw)
        st = kqs_call(qw, luid, type, process, node, res);
    if (st < 0 && qg)
        st = kqs_call(qg, luid, type, process, node, res);
    return st;
}

/* pdh.dll, loaded when asked: nothing new for npumcdmtest to import */
typedef LONG (WINAPI *PDH_OPEN)(LPCSTR, DWORD_PTR, HANDLE *);
typedef LONG (WINAPI *PDH_ADD)(HANDLE, LPCSTR, DWORD_PTR, HANDLE *);
typedef LONG (WINAPI *PDH_COLLECT)(HANDLE);
typedef LONG (WINAPI *PDH_RAW)(HANDLE, LPDWORD, void *);
typedef LONG (WINAPI *PDH_EXPAND)(LPCSTR, LPCSTR, LPSTR, LPDWORD, DWORD);
typedef LONG (WINAPI *PDH_CLOSE)(HANDLE);
typedef struct {
    DWORD CStatus;
    FILETIME TimeStamp;
    LONGLONG FirstValue, SecondValue;
    DWORD MultiCount;
} PDH_RAW_MIN;

static PDH_SERIES_ACC *pdh_series(KQS_SNAP *s, const char *name, int node)
{
    ULONG i;

    for (i = 0; i < s->nseries; i++)
        if (!strcmp(s->series[i].name, name))
            return &s->series[i];
    if (s->nseries == PDH_SERIES)
        return NULL;
    memset(&s->series[s->nseries], 0, sizeof(s->series[0]));
    snprintf(s->series[s->nseries].name, sizeof(s->series[0].name), "%s", name);
    s->series[s->nseries].node = node;
    return &s->series[s->nseries++];
}

static void pdh_sample(LUID luid, KQS_SNAP *s)
{
    static HMODULE m;
    PDH_OPEN open;
    PDH_ADD add;
    PDH_COLLECT collect;
    PDH_RAW raw;
    PDH_EXPAND expand;
    PDH_CLOSE close;
    char wild[160], *list, *e;
    DWORD len = 0;
    HANDLE q = NULL;

    if (!m)
        m = LoadLibraryA("pdh.dll");
    open = m ? (PDH_OPEN)(void *)GetProcAddress(m, "PdhOpenQueryA") : NULL;
    add = m ? (PDH_ADD)(void *)GetProcAddress(m, "PdhAddEnglishCounterA") : NULL;
    collect = m ? (PDH_COLLECT)(void *)GetProcAddress(m, "PdhCollectQueryData") : NULL;
    raw = m ? (PDH_RAW)(void *)GetProcAddress(m, "PdhGetRawCounterValue") : NULL;
    expand = m ? (PDH_EXPAND)(void *)GetProcAddress(m, "PdhExpandWildCardPathA") : NULL;
    close = m ? (PDH_CLOSE)(void *)GetProcAddress(m, "PdhCloseQuery") : NULL;
    s->pdh_instances = 0;
    if (!open || !add || !collect || !raw || !expand || !close)
        return;
    snprintf(wild, sizeof(wild), "\\GPU Engine(*luid_0x%08lX_0x%08lX*)\\Running Time",
             (unsigned long)luid.HighPart, luid.LowPart);
    if (expand(NULL, wild, NULL, &len, 0) != (LONG)0x800007D2 || len == 0)   /* PDH_MORE_DATA */
        return;
    list = (char *)calloc(len + 2, 1);
    if (!list)
        return;
    if (expand(NULL, wild, list, &len, 0) == 0 && open(NULL, 0, &q) == 0) {
        HANDLE c[64];
        const char *path[64];
        int path_node[64];
        ULONG nc = 0, i;

        for (e = list; *e && nc < 64; e += strlen(e) + 1) {
            const char *eng = strstr(e, "_eng_");

            path_node[nc] = eng ? atoi(eng + 5) : -1;
            path[nc] = e;
            if (add(q, e, 0, &c[nc]) == 0)
                nc++;
        }
        if (collect(q) == 0) {
            s->pdh_ok = 1;
            s->pdh_instances = nc;
            if (nc > s->pdh_max_instances)
                s->pdh_max_instances = nc;
            for (i = 0; i < nc; i++) {
                PDH_RAW_MIN v;
                DWORD type = 0;
                PDH_SERIES_ACC *sa;

                memset(&v, 0, sizeof(v));
                if (raw(c[i], &type, &v) == 0 && (sa = pdh_series(s, path[i], path_node[i])) != NULL)
                    acc_add(&sa->acc, v.FirstValue, s->baseline);
            }
        }
        close(q);
    }
    free(list);
}

/* The sum of every instance's raw value of a PDH counter path with
 * wildcards (bytes, for the GPU memory counters); -1 if none reads. */
static LONGLONG pdh_sum(const char *wild)
{
    static HMODULE m;
    PDH_OPEN open;
    PDH_ADD add;
    PDH_COLLECT collect;
    PDH_RAW raw;
    PDH_EXPAND expand;
    PDH_CLOSE close;
    char *list, *e;
    DWORD len = 0;
    HANDLE q = NULL;
    LONGLONG sum = -1;

    if (!m)
        m = LoadLibraryA("pdh.dll");
    open = m ? (PDH_OPEN)(void *)GetProcAddress(m, "PdhOpenQueryA") : NULL;
    add = m ? (PDH_ADD)(void *)GetProcAddress(m, "PdhAddEnglishCounterA") : NULL;
    collect = m ? (PDH_COLLECT)(void *)GetProcAddress(m, "PdhCollectQueryData") : NULL;
    raw = m ? (PDH_RAW)(void *)GetProcAddress(m, "PdhGetRawCounterValue") : NULL;
    expand = m ? (PDH_EXPAND)(void *)GetProcAddress(m, "PdhExpandWildCardPathA") : NULL;
    close = m ? (PDH_CLOSE)(void *)GetProcAddress(m, "PdhCloseQuery") : NULL;
    if (!open || !add || !collect || !raw || !expand || !close)
        return -1;
    if (expand(NULL, wild, NULL, &len, 0) != (LONG)0x800007D2 || len == 0)   /* PDH_MORE_DATA */
        return -1;
    list = (char *)calloc(len + 2, 1);
    if (!list)
        return -1;
    if (expand(NULL, wild, list, &len, 0) == 0 && open(NULL, 0, &q) == 0) {
        HANDLE c[32];
        ULONG nc = 0, i;

        for (e = list; *e && nc < 32; e += strlen(e) + 1)
            if (add(q, e, 0, &c[nc]) == 0)
                nc++;
        if (nc && collect(q) == 0)
            for (i = 0; i < nc; i++) {
                PDH_RAW_MIN v;
                DWORD type = 0;

                memset(&v, 0, sizeof(v));
                if (raw(c[i], &type, &v) == 0)
                    sum = (sum < 0 ? 0 : sum) + v.FirstValue;
            }
        close(q);
    }
    free(list);
    return sum;
}

/*
 * Task Manager's NPU memory fields: PDH \GPU Adapter Memory (Shared Usage,
 * Dedicated Usage) for the adapter, \GPU Process Memory for this process,
 * dxgkrnl's segment statistics, and the driver's live heaps (MCDM_INFO
 * heap_kib), which are what charsiu holds.
 */
static void mem_sample(LUID luid, KQS_SNAP *s)
{
    char path[200];
    LONGLONG v;
    ULONGLONG r[4];
    rknpu_mcdm_info mi;
    unsigned int i;

    snprintf(path, sizeof(path), "\\GPU Adapter Memory(luid_0x%08lX_0x%08lX*)\\Shared Usage",
             (unsigned long)luid.HighPart, luid.LowPart);
    if ((v = pdh_sum(path)) >= 0) {
        s->mem_pdh = 1;
        s->shared_last = (ULONGLONG)v;
        if ((ULONGLONG)v > s->shared_max)
            s->shared_max = (ULONGLONG)v;
    }
    snprintf(path, sizeof(path), "\\GPU Adapter Memory(luid_0x%08lX_0x%08lX*)\\Dedicated Usage",
             (unsigned long)luid.HighPart, luid.LowPart);
    if ((v = pdh_sum(path)) >= 0 && (ULONGLONG)v > s->ded_max)
        s->ded_max = (ULONGLONG)v;
    snprintf(path, sizeof(path), "\\GPU Process Memory(pid_%lu_luid_0x%08lX_0x%08lX*)\\Shared Usage",
             GetCurrentProcessId(), (unsigned long)luid.HighPart, luid.LowPart);
    if ((v = pdh_sum(path)) >= 0) {
        s->proc_last = (ULONGLONG)v;
        if ((ULONGLONG)v > s->proc_max)
            s->proc_max = (ULONGLONG)v;
    }
    for (i = 0; i < 2; i++) {
        s->seg_st[i] = kqs(luid, KQS_SEGMENT, NULL, i, r);
        if (s->seg_st[i] >= 0) {
            s->seg_limit[i] = r[0];
            if (r[1] > s->seg_committed_max[i])
                s->seg_committed_max[i] = r[1];
            if (r[2] > s->seg_resident_max[i])
                s->seg_resident_max[i] = r[2];
            s->seg_resident_last[i] = r[2];
        }
    }
    if (s->adapter && mcdm_info(s->adapter, &mi)) {
        s->heap_last = (ULONGLONG)mi.heap_kib << 10;
        if (s->heap_last > s->heap_max)
            s->heap_max = s->heap_last;
    }
    s->mem_seen++;
}

static void mem_print(const KQS_SNAP *s)
{
    unsigned int i;

    printf("NPU memory (Task Manager's shared memory is PDH GPU Adapter Memory, Shared Usage), %d samples:\n",
           s->mem_seen);
    if (s->mem_pdh)
        printf("  adapter shared usage: %.1f MiB at most, %.1f MiB at the end; dedicated %.1f MiB at most\n",
               s->shared_max / 1048576.0, s->shared_last / 1048576.0, s->ded_max / 1048576.0);
    else
        printf("  PDH \\GPU Adapter Memory: not readable\n");
    printf("  this process's shared usage (GPU Process Memory): %.1f MiB at most, %.1f MiB at the end\n",
           s->proc_max / 1048576.0, s->proc_last / 1048576.0);
    for (i = 0; i < 2; i++)
        if (s->seg_st[i] >= 0)
            printf("  D3DKMTQueryStatistics SEGMENT %u: limit %.0f MiB, committed %.1f MiB at most, resident %.1f "
                   "MiB at most (%.1f at the end)\n", i, s->seg_limit[i] / 1048576.0,
                   s->seg_committed_max[i] / 1048576.0, s->seg_resident_max[i] / 1048576.0,
                   s->seg_resident_last[i] / 1048576.0);
        else
            printf("  D3DKMTQueryStatistics SEGMENT %u: 0x%08lx\n", i, (unsigned long)s->seg_st[i]);
    printf("  the driver's live heaps (charsiu's buffers, MCDM_INFO): %.1f MiB at most, %.1f MiB at the end\n",
           s->heap_max / 1048576.0, s->heap_last / 1048576.0);
    if (s->heap_max)
        printf("  shared usage / heaps at their peak: %.0f%% (Task Manager rounds to 0.1 GB: under 50 MiB reads "
               "0.0)\n", s->mem_pdh ? 100.0 * s->shared_max / s->heap_max : 0.0);
}

static void kqs_sample(LUID luid, KQS_SNAP *s)
{
    static const UINT types[KQS_TYPES] = { KQS_NODE, KQS_NODE2, KQS_PROCESS_NODE };
    ULONGLONG r[4];
    ULONG t, n;

    s->st_adapter = kqs(luid, KQS_ADAPTER, NULL, 0, r);
    if (s->st_adapter >= 0) {
        s->segments = (ULONG)r[0];
        s->nodes = (ULONG)(r[0] >> 32);
    }
    for (t = 0; t < KQS_TYPES; t++)
        for (n = 0; n < KQS_NODES; n++) {
            s->st[t][n] = kqs(luid, types[t], t == 2 ? s->self : NULL, n, r);
            if (s->st[t][n] >= 0) {
                s->st_ok[t][n] = 1;
                acc_add(&s->run[t][n], (LONGLONG)r[0], s->baseline);
            }
        }
    pdh_sample(luid, s);
    mem_sample(luid, s);
    s->samples++;
    s->baseline = 0;
}

static void kqs_start(KQS_SNAP *s, HANDLE self)
{
    memset(s, 0, sizeof(*s));
    s->self = self;
    s->baseline = 1;
}

/* the sampler thread: once a second until Stop is set */
typedef struct {
    KQS_SNAP *s;
    HANDLE stop;
} KQS_THREAD;

static DWORD WINAPI kqs_thread(void *p)
{
    KQS_THREAD *t = (KQS_THREAD *)p;

    while (WaitForSingleObject(t->stop, 1000) == WAIT_TIMEOUT)
        kqs_sample(burn_luid, t->s);
    return 0;
}

static void kqs_print(const KQS_SNAP *s, double seconds)
{
    static const char *names[KQS_TYPES] = { "NODE", "NODE2", "PROCESS_NODE" };
    LONGLONG pdh[KQS_NODES];
    ULONG t, n, i;

    memset(pdh, 0, sizeof(pdh));
    for (i = 0; i < s->nseries; i++)
        if (s->series[i].node >= 0 && s->series[i].node < KQS_NODES)
            pdh[s->series[i].node] += s->series[i].acc.total;
    printf("dxgkrnl's running time%s, %lu samples (what Task Manager's engine graphs show):\n",
           seconds > 0 ? " over the burn" : " since boot", s->samples);
    printf("  D3DKMTQueryStatistics ADAPTER: status 0x%08lx, %lu segments, %lu nodes\n",
           (unsigned long)s->st_adapter, s->segments, s->nodes);
    for (n = 0; n < KQS_NODES; n++) {
        printf("  node %lu:", n);
        for (t = 0; t < KQS_TYPES; t++) {
            if (!s->st_ok[t][n])
                printf(" %s 0x%08lx;", names[t], (unsigned long)s->st[t][n]);
            else
                printf(" %s %.1f ms (%.1f%%)%s;", names[t], s->run[t][n].total / 1e4,
                       seconds > 0 ? s->run[t][n].total / 1e5 / seconds : 0.0,
                       s->st[t][n] < 0 ? " then failing" : "");
        }
        if (s->pdh_ok)
            printf(" PDH %.1f ms (%.1f%%)", pdh[n] / 1e4, seconds > 0 ? pdh[n] / 1e5 / seconds : 0.0);
        printf("\n");
    }
    printf("  PDH \\GPU Engine(*luid_0x%08lX_0x%08lX*): %s, %lu instances at the end, %lu at most, %lu seen\n",
           (unsigned long)burn_luid.HighPart, burn_luid.LowPart, s->pdh_ok ? "read" : "not readable",
           s->pdh_instances, s->pdh_max_instances, s->nseries);
    for (i = 0; i < s->nseries; i++) {
        const char *inst = strchr(s->series[i].name, '(');

        printf("    %.1f ms  %s\n", s->series[i].acc.total / 1e4, inst ? inst : s->series[i].name);
    }
    mem_print(s);
}

/*
 * burn --hold M: M MiB of buffers on the Render path held for the whole
 * burn, on a device of this process: CREATE_BO through charsiu's transport,
 * so pieces of heaps (VidMm allocations) written once (the transport zeroes
 * each new buffer). What the board's Task Manager shared memory should then
 * show, plus the bench's own.
 */
static struct rkx_kmt *hold_open(unsigned int mib, unsigned long long *held)
{
    unsigned long long want = (unsigned long long)mib << 20;
    struct rkx_kmt *k;
    rknpu_create_bo bo;
    unsigned int got;
    int err = 0;

    *held = 0;
    k = rkx_kmt_open(&err, 0, 1);
    if (!k || !rkx_kmt_render(k)) {
        printf("burn: --hold: no Render-path device (errno %d)\n", -err);
        if (k)
            rkx_kmt_close(k);
        return NULL;
    }
    while (*held < want) {
        memset(&bo, 0, sizeof(bo));
        bo.size = want - *held < RKNPU_BO_MAX_SIZE ? (unsigned int)(want - *held) : RKNPU_BO_MAX_SIZE;
        if (rkx_kmt_ioctl(k, IOCTL_RKNPU_CREATE_BO, &bo, sizeof(bo), &bo, sizeof(bo), &got))
            break;
        *held += bo.size;
    }
    printf("burn: holding %.0f MiB of NPU buffers (asked %u MiB) for the burn\n", *held / 1048576.0, mib);
    return k;
}

/*
 * A device of this process with a context on each core node, for the
 * burn's length: dxgkrnl keeps the process's statistics on the adapter
 * only while it has a device there (see above). Nothing is submitted.
 */
typedef struct {
    KMT_HANDLE device;
    KMT_HANDLE ctx[KQS_NODES];
} KEEPER;

static void keeper_open(KMT_HANDLE adapter, unsigned int cores, KEEPER *k)
{
    KMT_CREATEDEVICE cd;
    unsigned int n;
    LONG st;

    memset(k, 0, sizeof(*k));
    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = adapter;
    st = kmt.CreateDevice(&cd);
    if (st < 0) {
        printf("burn: no device of its own for the statistics (0x%08lx)\n", (unsigned long)st);
        return;
    }
    k->device = cd.hDevice;
    for (n = 0; n < cores && n < KQS_NODES && kmt.CreateContext; n++) {
        KMT_CREATECONTEXT cc;

        memset(&cc, 0, sizeof(cc));
        cc.hDevice = k->device;
        cc.NodeOrdinal = n;
        cc.EngineAffinity = 1;
        cc.ClientHint = KMT_CLIENTHINT_DX10;
        st = kmt.CreateContext(&cc);
        if (st >= 0)
            k->ctx[n] = cc.hContext;
        else
            printf("burn: no statistics context on node %u (0x%08lx)\n", n, (unsigned long)st);
    }
}

static void keeper_close(KEEPER *k)
{
    unsigned int n;

    for (n = 0; n < KQS_NODES; n++)
        if (k->ctx[n] && kmt.DestroyContext) {
            KMT_DESTROYCONTEXT dc = { k->ctx[n] };

            (void)kmt.DestroyContext(&dc);
        }
    if (k->device) {
        KMT_DESTROYDEVICE dd;

        dd.hDevice = k->device;
        (void)kmt.DestroyDevice(&dd);
    }
    memset(k, 0, sizeof(*k));
}

/*
 * The paging node (Task Manager's "Copy" on the NPU page) over the burn:
 * dxgkrnl's running time for it beside the driver's own measure of the
 * paging work (MCDM_INFO). With PagingOnNode 1 the node's packets last as
 * long as their work, so the two should be close (dxgkrnl's includes the
 * worker's wake-up and the interrupt path); with 0 the work is done while
 * the paging buffer is built and dxgkrnl sees almost nothing.
 */
static void paging_print(const KQS_SNAP *s, const rknpu_mcdm_info *m0, unsigned int got0, const rknpu_mcdm_info *m1,
                         unsigned int got1, double seconds)
{
    unsigned int pn = m1->paging_node;
    double node_ms, work_node, work_sync, busy;

    if (!mcdm_paging(m0, got0) || !mcdm_paging(m1, got1) || pn >= KQS_NODES) {
        printf("paging node: no paging counters (a driver before PagingOnNode)\n");
        return;
    }
    work_node = (m1->paging_work_us_node - m0->paging_work_us_node) / 1000.0;
    work_sync = (m1->paging_work_us_sync - m0->paging_work_us_sync) / 1000.0;
    busy = (m1->paging_busy_us - m0->paging_busy_us) / 1000.0;
    printf("paging node %u (Copy) over %.1f s, PagingOnNode %s:\n", pn, seconds, m1->paging_on_node ? "on" : "off");
    if (s->st_ok[0][pn]) {
        node_ms = s->run[0][pn].total / 1e4;
        printf("  dxgkrnl's running time (NODE): %.1f ms (%.2f%%)\n", node_ms,
               seconds > 0 ? node_ms / 10.0 / seconds : 0.0);
    } else {
        node_ms = -1;
        printf("  dxgkrnl's running time (NODE): not reported (0x%08lx)\n", (unsigned long)s->st[0][pn]);
    }
    printf("  the driver's paging work: %.1f ms on the node (%u operations in %u packets, node busy %.1f ms), "
           "%.1f ms synchronous (%u operations)\n", work_node, m1->paging_ops_node - m0->paging_ops_node,
           m1->paging_packets - m0->paging_packets, busy, work_sync, m1->paging_ops_sync - m0->paging_ops_sync);
    if (node_ms >= 0 && work_node > 0)
        printf("  running time / work on the node: %.2f\n", node_ms / work_node);
}

static int resets(KMT_HANDLE adapter, unsigned int secs, const volatile LONG *stop);

typedef struct {
    KMT_HANDLE adapter;
    volatile LONG stop;
    int rc;
} RESETS_THREAD;

static DWORD WINAPI resets_thread(LPVOID arg)
{
    RESETS_THREAD *r = (RESETS_THREAD *)arg;

    r->rc = resets(r->adapter, 3600, &r->stop);
    return 0;
}

static int burn(KMT_HANDLE adapter, int argc, char **argv)
{
    char *bargv[16], cores[8] = "3", k[16] = "1024", n[16] = "1024", m[16] = "64", reps[16] = "200";
    char hold[16] = "0", with_resets[16] = "0";
    RESETS_THREAD rt;
    HANDLE resetter = NULL;
    unsigned int seconds = 30, ncores = 3, round = 0, bad = 0, c;
    struct rkx_kmt *holder = NULL;
    unsigned long long held = 0;
    rknpu_mcdm_info m0, m1, mp;
    rknpu_mcdm_trio_info tr0, tr1, trp;     /* jobs dxgkrnl does not know (CHARSIU_MCDM_TRIO) */
    unsigned int got0, got1;
    static KQS_SNAP ks;
    KQS_THREAD kt;
    HANDLE self, sampler;
    KEEPER keep;
    ULONGLONG t0, ts, now;
    int i, bargc, rc;

    if (argc > 0 && argv[0][0] != '-')
        seconds = (unsigned int)atoi(argv[0]), argc--, argv++;
    for (i = 0; i + 1 < argc; i += 2) {
        char *dst = !strcmp(argv[i], "--cores") ? cores : !strcmp(argv[i], "--k") ? k :
                    !strcmp(argv[i], "--n") ? n : !strcmp(argv[i], "--m") ? m :
                    !strcmp(argv[i], "--reps") ? reps : !strcmp(argv[i], "--hold") ? hold :
                    !strcmp(argv[i], "--resets") ? with_resets : NULL;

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
    if (!(got0 = mcdm_info(adapter, &m0))) {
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
    keeper_open(adapter, RKNPU_NUM_CORES, &keep);
    /* sampled from before --hold maps its buffers to after it unmaps them,
     * so the paging node's work for them is in the window */
    kqs_start(&ks, self);
    ks.adapter = adapter;
    kqs_sample(burn_luid, &ks);
    kt.s = &ks;
    kt.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    sampler = kt.stop ? CreateThread(NULL, 0, kqs_thread, &kt, 0, NULL) : NULL;
    ts = GetTickCount64();
    if (mcdm_info(adapter, &mp))
        m0 = mp;
    (void)trio_info(adapter, &tr0);
    trp = tr0;
    if (atoi(hold) > 0)
        holder = hold_open((unsigned int)atoi(hold), &held);
    if (atoi(with_resets) > 0) {
        memset(&rt, 0, sizeof(rt));
        rt.adapter = adapter;
        resetter = CreateThread(NULL, 0, resets_thread, &rt, 0, NULL);
        if (!resetter) {
            printf("burn: no thread for --resets\n");
            bad++;
        }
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
            (void)trio_info(adapter, &tr1);
            printf("burn: %5.1f s, round %u:", (now - t0) / 1000.0, round);
            for (c = 0; c < m1.cores && c < RKNPU_NUM_CORES; c++)
                printf(" core %u +%u jobs", c, m1.completed[c] - mp.completed[c] + tr1.completed[c] - trp.completed[c]);
            printf("\n");
            mp = m1;
            trp = tr1;
        }
    } while (now - t0 < (ULONGLONG)seconds * 1000 && bad < 3);

    if (resetter) {
        InterlockedExchange(&rt.stop, 1);
        WaitForSingleObject(resetter, INFINITE);
        CloseHandle(resetter);
        if (rt.rc)
            bad++;
    }
    if (holder)
        rkx_kmt_close(holder);
    if (sampler) {
        SetEvent(kt.stop);
        WaitForSingleObject(sampler, INFINITE);
        CloseHandle(sampler);
    }
    if (kt.stop)
        CloseHandle(kt.stop);
    kqs_sample(burn_luid, &ks);
    keeper_close(&keep);
    if (!(got1 = mcdm_info(adapter, &m1))) {
        printf("FAIL: MCDM_INFO after the burn\n");
        return 2;
    }
    (void)trio_info(adapter, &tr1);
    printf("burn: %u rounds in %.1f s, %u failed\n", round, (GetTickCount64() - t0) / 1000.0, bad);
    kqs_print(&ks, (GetTickCount64() - ts) / 1000.0);
    paging_print(&ks, &m0, got0, &m1, got1, (GetTickCount64() - ts) / 1000.0);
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
        if (tr1.started[c] != tr0.started[c])
            printf("  core %u: %u MCDM_TRIO jobs, not through dxgkrnl (%u started, %u failed, %u rendered because the core "
                   "was busy), %.0f jobs/s\n", c, tr1.completed[c] - tr0.completed[c], tr1.started[c] - tr0.started[c],
                   tr1.failed[c] - tr0.failed[c], tr1.busy[c] - tr0.busy[c],
                   (tr1.completed[c] - tr0.completed[c]) / ((GetTickCount64() - t0) / 1000.0));
        if (flt || tr1.failed[c] != tr0.failed[c] || (c < ncores && done == 0 && tr1.completed[c] == tr0.completed[c]))
            bad++;
        if (mcdm_m2(&m0, got0) && mcdm_m2(&m1, got1) && m1.engine_resets[c] != m0.engine_resets[c]) {
            printf("  core %u: %u engine resets during the burn (a job timed out)\n", c,
                   m1.engine_resets[c] - m0.engine_resets[c]);
            bad++;
        }
    }
    if (mcdm_m2(&m0, got0) && mcdm_m2(&m1, got1) && m1.adapter_resets != m0.adapter_resets) {
        printf("  %u adapter resets during the burn\n", m1.adapter_resets - m0.adapter_resets);
        bad++;
    }
    printf("RESULT: burn %s\n", bad ? "FAILED" : "PASS (every round exact, every core ran jobs)");
    return bad ? 2 : 0;
}

/* ---------------------------------------------------------------- hang */

/* HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\<name>, or `def`. */
static DWORD tdr_setting(const char *name, DWORD def)
{
    DWORD v = 0, size = sizeof(v);

    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", name,
                     RRF_RT_REG_DWORD, NULL, &v, &size) != ERROR_SUCCESS)
        return def;
    return v;
}

/*
 * M2: one job that never ends on one core, and how dxgkrnl and the driver
 * get the core back (docs/mcdm.md). The job's stream is two zero entries:
 * the stream check passes them (nothing is written, no address), the PC
 * fetches them and no unit ever raises the DPU interrupt that ends a task.
 * dxgkrnl asks for a preemption, gets no answer within TdrDelay and resets
 * that engine; the driver stops the core, writes the job's status
 * (RKNPU_JOB_TIMEOUT) and resets the core. Then a short burn shows every
 * core runs exact jobs again. One hang is one TDR: Windows bugchecks after
 * TdrLimitCount (5) of them within TdrLimitTime (60 s).
 */
static int burn(KMT_HANDLE adapter, int argc, char **argv);

static int hang(KMT_HANDLE adapter, int argc, char **argv)
{
    unsigned int core = 0, wait_s = 30, burn_s = 10, got0, got1, gotp, i, got;
    rknpu_mcdm_trio_info ti0, ti1;
    unsigned int by_driver;
    rknpu_mcdm_info m0, m1, mp;
    rknpu_create_bo bo;
    rknpu_submit_in s;
    rknpu_submit_out so;
    rknpu_wait_in w;
    rknpu_wait_out wo;
    struct rkx_kmt *k;
    ULONGLONG t0, seen = 0;
    int err = 0, r, bad = 0, ended = 0;
    char secs[16];

    for (i = 0; i + 1 < (unsigned int)argc; i += 2) {
        unsigned int *dst = !strcmp(argv[i], "--core") ? &core : !strcmp(argv[i], "--wait") ? &wait_s :
                            !strcmp(argv[i], "--burn") ? &burn_s : NULL;

        if (!dst) {
            printf("hang: unknown option %s\n", argv[i]);
            return 2;
        }
        *dst = (unsigned int)atoi(argv[i + 1]);
    }
    if (core >= RKNPU_NUM_CORES || wait_s < 5 || wait_s > 600) {
        printf("hang: --core 0..2, --wait 5..600\n");
        return 2;
    }
    (void)trio_info(adapter, &ti0);
    got0 = mcdm_info(adapter, &m0);
    if (!mcdm_m2(&m0, got0) || !(m0.caps & RKNPU_MCDM_CAP_RENDER)) {
        printf("FAIL: hang needs an M2 rknpumcdm with the Render path on\n");
        return 2;
    }
    printf("hang: TdrLevel %lu (3 = recover), TdrDelay %lu s, TdrLimitCount %lu in TdrLimitTime %lu s\n",
           tdr_setting("TdrLevel", 3), tdr_setting("TdrDelay", 2), tdr_setting("TdrLimitCount", 5),
           tdr_setting("TdrLimitTime", 60));
    if (tdr_setting("TdrLevel", 3) == 0)
        printf("hang: WARNING: TdrLevel 0 turns detection off: the core will stay hung\n");

    k = rkx_kmt_open(&err, 0, 1);
    if (!k || !rkx_kmt_render(k)) {
        printf("FAIL: no Render-path device on the NPU (errno %d)\n", -err);
        if (k)
            rkx_kmt_close(k);
        return 2;
    }
    memset(&bo, 0, sizeof(bo));
    bo.size = 4096;
    r = rkx_kmt_ioctl(k, IOCTL_RKNPU_CREATE_BO, &bo, sizeof(bo), &bo, sizeof(bo), &got);
    if (r) {
        printf("FAIL: CREATE_BO %d\n", r);
        rkx_kmt_close(k);
        return 2;
    }
    /* a new buffer reads as zeros: the stream is there already */
    memset(&s, 0, sizeof(s));
    s.core = core;
    s.flags = RKNPU_SUBMIT_COPY | RKNPU_SUBMIT_NO_CRUMBS;
    s.task_count = 1;
    s.tasks[0].regcmd = bo.dma_address;
    s.tasks[0].regcmd_count = 2;
    r = rkx_kmt_ioctl(k, IOCTL_RKNPU_SUBMIT, &s, sizeof(s), &so, sizeof(so), &got);
    if (r) {
        printf("FAIL: the stalling job was refused (%d)\n", r);
        rkx_kmt_close(k);
        return 2;
    }
    t0 = GetTickCount64();
    printf("hang: job %llu on core %u at NPU 0x%08x (two zero entries); waiting up to %u s for the reset\n",
           so.seqno, core, bo.dma_address, wait_s);
    mp = m0;
    gotp = got0;
    memset(&wo, 0, sizeof(wo));
    while (GetTickCount64() - t0 < (ULONGLONG)wait_s * 1000) {
        Sleep(250);
        memset(&w, 0, sizeof(w));
        w.seqno = so.seqno;
        w.flags = RKNPU_WAIT_POLL;
        if (rkx_kmt_ioctl(k, IOCTL_RKNPU_WAIT, &w, sizeof(w), &wo, sizeof(wo), &got) == 0 &&
            wo.result != RKNPU_JOB_RUNNING) {
            ended = 1;
            break;
        }
        if (GetTickCount64() - seen >= 1000 && (gotp = mcdm_info(adapter, &mp)) != 0 && mcdm_m2(&mp, gotp)) {
            seen = GetTickCount64();
            printf("hang: %4.1f s: core %u preemption asked +%u, engine resets +%u, adapter resets +%u\n",
                   (seen - t0) / 1000.0, core, mp.preempt_asks[core] - m0.preempt_asks[core],
                   mp.engine_resets[core] - m0.engine_resets[core], mp.adapter_resets - m0.adapter_resets);
        }
    }
    printf("hang: after %.1f s: %s, result %u (%s), tasks %u/%u, raw status 0x%08x, task status 0x%08x, "
           "%u us on the core\n", (GetTickCount64() - t0) / 1000.0, ended ? "the job's status is back" :
           "NO status", wo.result, wo.result == RKNPU_JOB_TIMEOUT ? "stopped by the reset" :
           wo.result == RKNPU_JOB_DONE ? "done (it did not stall)" : "other", wo.tasks_done, wo.task_count,
           wo.raw_status, wo.task_status, wo.hw_us);
    if (!ended || wo.result != RKNPU_JOB_TIMEOUT)
        bad++;
    if (!ended)
        printf("hang: the core is still hung; closing the device may not return: then restart Windows\n");
    rkx_kmt_close(k);

    got1 = mcdm_info(adapter, &m1);
    if (!mcdm_m2(&m1, got1)) {
        printf("FAIL: MCDM_INFO after the hang\n");
        return 2;
    }
    (void)trio_info(adapter, &ti1);
    by_driver = ti1.stopped[core] - ti0.stopped[core];
    if (by_driver)
        printf("hang: CHARSIU_MCDM_TRIO: the driver stopped the job itself, as dxgkrnl does not know it\n");
    for (i = 0; i < m1.cores && i < RKNPU_NUM_CORES; i++) {
        unsigned int er = m1.engine_resets[i] - m0.engine_resets[i];

        printf("  core %u: engine resets +%u, aborted +%u, handed back +%u, preemption asked +%u answered +%u, "
               "core resets +%u (_DSM failed +%u, last 0x%08x in %u us), last aborted fence %u\n", i, er,
               m1.aborted[i] - m0.aborted[i], m1.dropped[i] - m0.dropped[i],
               m1.preempt_asks[i] - m0.preempt_asks[i], m1.preempted[i] - m0.preempted[i],
               m1.resets[i] - m0.resets[i], m1.reset_fails[i] - m0.reset_fails[i], m1.last_reset_status[i],
               m1.last_reset_us[i], m1.last_aborted[i]);
        if (by_driver ? er != 0 || by_driver != 1 || m1.resets[i] - m0.resets[i] != (i == core) :
            i == core ? (er == 0 || m1.aborted[i] - m0.aborted[i] != 1) : er != 0)
            bad++;
    }
    printf("  adapter: ResetFromTimeout +%u, RestartFromTimeout +%u\n", m1.adapter_resets - m0.adapter_resets,
           m1.adapter_restarts - m0.adapter_restarts);
    if (got0 >= RKNPU_MCDM_INFO_V3_SIZE && got1 >= RKNPU_MCDM_INFO_V3_SIZE)
        printf("  core %u: QueryEngineStatus +%u, answered not responsive +%u\n", core,
               m1.status_asks[core] - m0.status_asks[core], m1.unresponsive[core] - m0.unresponsive[core]);
    if (m1.adapter_resets != m0.adapter_resets)
        bad++;
    printf("hang: dxgkrnl's events of the last 5 minutes (System log, Display and DxgKrnl):\n");
    fflush(stdout);
    (void)system("wevtutil qe System /rd:true /c:8 /f:text /q:\"*[System[(Provider[@Name='Display'] or "
                 "Provider[@Name='Microsoft-Windows-DxgKrnl']) and TimeCreated[timediff(@SystemTime) <= 300000]]]\"");
    printf("RESULT: hang %s\n", bad ? "FAILED (see above: no engine reset, the wrong core, or an adapter reset)" :
           by_driver ? "stopped by the driver, and only that core was reset" :
           "recovered by one engine reset on that core only");
    if (burn_s == 0)
        return bad ? 2 : 0;
    snprintf(secs, sizeof(secs), "%u", burn_s);
    {
        char *bargv[1];

        bargv[0] = secs;
        printf("hang: now burn %s s on every core\n", secs);
        r = burn(adapter, 1, bargv);
    }
    return bad || r ? 2 : 0;
}

/* Escaped core resets, for secs or until *stop (see the top). */
static int resets(KMT_HANDLE adapter, unsigned int secs, const volatile LONG *stop)
{
    KMT_CREATEDEVICE cd;
    KMT_DESTROYDEVICE dd;
    ULONGLONG t0 = GetTickCount64();
    unsigned int core = 0, got, done = 0, busy = 0, failed = 0, off = 0;
    LONG st = 0;

    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = adapter;
    st = kmt.CreateDevice(&cd);
    if (st < 0) {
        printf("FAIL: D3DKMTCreateDevice 0x%08lx%s\n", (unsigned long)st,
               rkx_mcdm_other_process((unsigned int)st) ? ": another process has the NPU" : "");
        return 2;
    }
    while (GetTickCount64() - t0 < (ULONGLONG)secs * 1000 && !(stop && *stop)) {
        rknpu_reset_in in;
        rknpu_reset_out out;
        int r;

        memset(&in, 0, sizeof(in));
        memset(&out, 0, sizeof(out));
        in.core = core;
        core = (core + 1) % RKNPU_NUM_CORES;
        r = escape_ioctl(adapter, cd.hDevice, IOCTL_RKNPU_RESET, &in, sizeof(in), &out, sizeof(out), &got, &st);
        if (r == -EBUSY) {
            busy++;
        } else if (r || out.dsm_status || out.dsm_return) {
            if (failed++ < 5)
                printf("reset: core %u: errno %d, _DSM 0x%08x returned %u\n", in.core, -r, out.dsm_status,
                       out.dsm_return);
        } else {
            done++;
            if (!(out.mmu_status[0] & 1))
                off++;
        }
        Sleep(1);
    }
    dd.hDevice = cd.hDevice;
    (void)kmt.DestroyDevice(&dd);
    printf("RESULT: reset: %u done, %u refused because the core was busy, %u failed, %u left the IOMMU off\n", done,
           busy, failed, off);
    return failed || off || !done ? 2 : 0;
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
    if (argc >= 2 && !strcmp(argv[1], "stats")) {
        /* dxgkrnl's counters for the NPU now, from zero (for a run of
         * charsiu or of another tool in parallel: take two and subtract) */
        KMT_HANDLE a = open_npu();
        KMT_CLOSEADAPTER ca;
        static KQS_SNAP k;

        if (!a) {
            printf("RESULT: no rknpumcdm adapter by any method\n");
            return 1;
        }
        /* totals since boot: every series counts from 0 */
        kqs_start(&k, NULL);
        k.baseline = 0;
        k.adapter = a;
        kqs_sample(burn_luid, &k);
        kqs_print(&k, 0);
        print_mcdm_info(a);
        ca.hAdapter = a;
        (void)kmt.CloseAdapter(&ca);
        return k.st_adapter < 0 ? 2 : 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "hang")) {
        KMT_HANDLE a = open_npu();
        KMT_CLOSEADAPTER ca;

        setvbuf(stdout, NULL, _IONBF, 0);
        if (!a) {
            printf("RESULT: no rknpumcdm adapter by any method\n");
            return 1;
        }
        rc = hang(a, argc - 2, argv + 2);
        ca.hAdapter = a;
        (void)kmt.CloseAdapter(&ca);
        return rc;
    }
    if (argc >= 2 && !strcmp(argv[1], "reset")) {
        KMT_HANDLE a = open_npu();
        KMT_CLOSEADAPTER ca;

        if (!a) {
            printf("RESULT: no rknpumcdm adapter by any method\n");
            return 1;
        }
        rc = resets(a, argc >= 3 && atoi(argv[2]) > 0 ? (unsigned int)atoi(argv[2]) : 60, NULL);
        ca.hAdapter = a;
        (void)kmt.CloseAdapter(&ca);
        return rc;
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
