/*
 * iommu.c - RK3576 NPU, M6: the driver owns the four NPU IOMMUs
 *
 * RK3588: the same, over its four instances (two on core 0, one each on
 * cores 1 and 2, NPU_SOC.MmuOff); rk3588-base.dtsi names them
 * "rockchip,rk3568-iommu", the v2 tables used here.
 *
 * Each NPU core has two Rockchip IOMMU instances at +0x2000 and +0x2100 of
 * its window (rk3576.dtsi: rknn_mmu_0/1, "rockchip,rk3576-npu-iommu",
 * "rockchip,rk3568-iommu", the v2 page-table format). Windows does not know
 * them: they are not SMMUs and have no IORT entry, the firmware leaves them
 * in reset with paging off (STATUS 0x18, edk2-rk3576 Npu.c), and they sit in
 * the window the SSDT already gives this driver, on the interrupt lines it
 * already has. Their clocks (aclk_rknn0/1, hclk_rknn_root, clk_rknn_dsu0,
 * aclk/hclk_rknn_cbuf) and power domains (PD_NPU0/1) are the ones Npu.c
 * turns on for the cores, so nothing in the firmware changes for M6.
 *
 * WHAT THIS DOES, all of it after drivers/iommu/rockchip-iommu.c (GPL-2.0):
 *
 *   - One address space for the device: a page directory (1024 entries of
 *     4 MiB) and page tables of 1024 4 KiB pages, allocated as they are
 *     needed; with NpuPerProcess 1 a directory for each process (npudom.h). v2 entries carry a 40-bit physical address (rk_mk_dte_v2,
 *     rk_mk_pte_v2). All four instances point at the same directory.
 *   - The tables are write-combined (Normal non-cacheable): the IOMMU walks
 *     them over the bus and is not coherent, so a table write is visible to
 *     it after a DSB, with no cache maintenance (rockchip-iommu.c's
 *     rk_table_flush() is a dma_sync for the same reason).
 *   - IOVAs are handed out in 64 KiB chunks from 1 MiB up (no buffer at 0,
 *     which is the unset value of a stream pointer), and every buffer gets
 *     at least one unmapped page after its end, so an overrun faults rather
 *     than reaching the next buffer. A chunk table names the buffer that
 *     owns each chunk, which turns SUBMIT's address check into one lookup.
 *   - Paging is turned on per core when a job is about to run on it and is
 *     found off, or with the wrong directory (rk_iommu_enable(): stall,
 *     FORCE_RESET with the DTE_ADDR read-back test, DTE_ADDR, ZAP_CACHE,
 *     interrupt mask, AUTO_GATING bit 31, ENABLE_PAGING, unstall). A core
 *     reset can take the IOMMU with it; the next SUBMIT sees that and turns
 *     it on again, which is the recovery the Linux series needed
 *     ("MMU_DTE_ADDR is not functioning" after repeated resets) done on
 *     every job instead of once.
 *   - When the device leaves D0, paging is turned off (rk_iommu_disable()),
 *     so the firmware and the next OS find what the firmware left.
 *   - A core reset comes with paging ON. The IOMMU can hold a write of the
 *     core that met a page fault, and a core cut off in a job may have more
 *     under way; with paging off first, as rocket_reset() has it, such a write
 *     could go out with its NPU address as a physical one, which on the RK3588
 *     is memory. The vendor's rknpu_soft_reset() resets the core with the
 *     IOMMU on too, and detaches and attaches it afterwards.
 *   - Unmapping invalidates the entries and zaps each page from both
 *     instances of both cores (rk_iommu_unmap()); mapping zaps the first and
 *     last page, the only ones whose table lines another mapping can share
 *     (rk_iommu_map()).
 *   - A page fault or bus error is acked in the ISR (ZAP_CACHE,
 *     PAGE_FAULT_DONE, INT_CLEAR, rk_iommu_irq()) and stops the job on that
 *     core (m3.c, RKNPU_JOB_MMU_FAULT); WAIT then resets the core.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpu.h"

#define MMU_POLL_US             1000u   /* RK_MMU_POLL_TIMEOUT_US */
#define MMU_DTE_ADDR_DUMMY_V2   0xCAFEB000u /* rk_dte_pt_address_v2(DTE_ADDR_DUMMY), as a u32 */
#define PHYS_40BIT              0xFFFFFFFFFFull

static __forceinline ULONG
MmuRd(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONG I,
    _In_ ULONG Reg
    )
{
    if (I >= NpuMmuCount(Ctx, N))
        return 0;       /* RK3588 cores 1 and 2 have one instance */
    return NpuRd(Ctx, NpuMmuBase(Ctx, N, I) + Reg);
}

static __forceinline VOID
MmuWr(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONG I,
    _In_ ULONG Reg,
    _In_ ULONG V
    )
{
    if (I < NpuMmuCount(Ctx, N))
        NpuWr(Ctx, NpuMmuBase(Ctx, N, I) + Reg, V);
}

/* Table writes (write-combined) are in memory before the IOMMU is told. */
static __forceinline VOID
TableBarrier(VOID)
{
    KeMemoryBarrier();
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#endif
}

/* ---------------------------------------------------------- the tables */

static PVOID
TablePageAlloc(
    _Out_ PHYSICAL_ADDRESS *Pa
    )
{
    PHYSICAL_ADDRESS low, high, skip;
    PVOID p;

    /* Below 4 GiB, although v2 entries reach 2^40: then the directory and
     * table addresses never use the shuffled bits 11:4 of an entry, and
     * DTE_ADDR reads back as rk_iommu_force_reset() expects. One page at a
     * time, so this never meets M4's contiguity problem. */
    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFF;
    skip.QuadPart = 0;
    p = MmAllocateContiguousNodeMemory(PAGE_SIZE, low, high, skip,
                                       PAGE_READWRITE | PAGE_WRITECOMBINE, MM_ANY_NODE_OK);
    if (!p)
        return NULL;
    NpuDevZero(p, PAGE_SIZE);   /* write-combined, so not RtlZeroMemory (rknpu.h) */
    /* before a directory entry names the page: the NPU may be walking the
     * directory, and what the page held before could pass for entries */
    TableBarrier();
    *Pa = MmGetPhysicalAddress(p);
    return p;
}

NTSTATUS
NpuMmuInit(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    NPU_MMU *m = &Ctx->Mmu;

    if (!m->On)
        return STATUS_SUCCESS;
    InitializeListHead(&m->Doms);
    m->Dom0.Dt = (PULONG)TablePageAlloc(&m->Dom0.DtPa);
    if (m->Dom0.Dt)
        m->PtPages = 1;
    m->ChunkBits = (PULONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, NPU_IOVA_CHUNKS / 8, RKNPU_POOL_TAG);
    m->ChunkOwner = (PNPU_BO *)ExAllocatePool2(POOL_FLAG_NON_PAGED, NPU_IOVA_CHUNKS * sizeof(PNPU_BO),
                                               RKNPU_POOL_TAG);
    m->Empty = (PULONG)TablePageAlloc(&m->EmptyPa);
    if (!m->Dom0.Dt || !m->ChunkBits || !m->ChunkOwner || !m->Empty) {
        NpuMmuFree(Ctx);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlInitializeBitMap(&m->Chunks, m->ChunkBits, NPU_IOVA_CHUNKS);
    RtlClearAllBits(&m->Chunks);
    /* below 1 MiB, and the top chunk (an IOVA + length must not wrap) */
    RtlSetBits(&m->Chunks, 0, NPU_IOVA_FIRST_CHUNK);
    RtlSetBits(&m->Chunks, NPU_IOVA_CHUNKS - 1, 1);
    m->Hint = NPU_IOVA_FIRST_CHUNK;
    RKNPU_LOG("IOMMU mode: page directory at 0x%llx, %s", m->Dom0.DtPa.QuadPart,
              m->PerProcess ? "and one for each process" : "one for all");
    return STATUS_SUCCESS;
}

/* A directory's pages. Nothing walks it any more. */
static VOID
DomTablesFree(
    _In_ NPU_MMU *M,
    _Inout_ PNPU_DOM Dom
    )
{
    ULONG i;

    for (i = 0; i < NPU_PT_ENTRIES; i++) {
        if (Dom->Pt[i]) {
            MmFreeContiguousMemory(Dom->Pt[i]);
            Dom->Pt[i] = NULL;
            M->PtPages--;
        }
    }
    if (Dom->Dt) {
        MmFreeContiguousMemory(Dom->Dt);
        Dom->Dt = NULL;
        M->PtPages--;
    }
}

/* Device cleanup: every handle is closed, every buffer is gone and paging is
 * off, so no process has a directory left. */
VOID
NpuMmuFree(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    ULONG n;

    /* an IOMMU that was left on it walks it for good: the page is not given back */
    for (n = 0; n < NpuCores(Ctx); n++)
        if (Ctx->Core[n].MmuParked)
            m->Empty = NULL;
    if (m->Empty) {
        MmFreeContiguousMemory(m->Empty);
        m->Empty = NULL;
    }
    DomTablesFree(m, &m->Dom0);
    if (m->ChunkBits) {
        ExFreePoolWithTag(m->ChunkBits, RKNPU_POOL_TAG);
        m->ChunkBits = NULL;
    }
    if (m->ChunkOwner) {
        ExFreePoolWithTag(m->ChunkOwner, RKNPU_POOL_TAG);
        m->ChunkOwner = NULL;
    }
}

/* ------------------------------------------- a directory for each process */

PNPU_DOM
NpuDomGet(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PEPROCESS Process
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    PNPU_DOM dom, found = NULL;
    PLIST_ENTRY e;

    if (!m->On || !m->PerProcess)
        return &m->Dom0;
    /* made before the lock: a process that has one already gives it back */
    dom = (PNPU_DOM)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dom), RKNPU_POOL_TAG);
    if (dom) {
        dom->Dt = (PULONG)TablePageAlloc(&dom->DtPa);
        if (!dom->Dt) {
            ExFreePoolWithTag(dom, RKNPU_POOL_TAG);
            dom = NULL;
        }
    }
    NpuLockAcquire(Ctx->BoLock);
    for (e = m->Doms.Flink; e != &m->Doms; e = e->Flink)
        if (CONTAINING_RECORD(e, NPU_DOM, Link)->Process == Process) {
            found = CONTAINING_RECORD(e, NPU_DOM, Link);
            break;
        }
    if (!found && dom) {
        ObReferenceObject(Process);
        dom->Process = Process;
        InsertTailList(&m->Doms, &dom->Link);
        m->DomCount++;
        m->PtPages++;
        found = dom;
        dom = NULL;
    }
    if (found)
        found->Refs++;
    NpuLockRelease(Ctx->BoLock);
    if (dom) {
        MmFreeContiguousMemory(dom->Dt);
        ExFreePoolWithTag(dom, RKNPU_POOL_TAG);
    }
    return found;
}

/*
 * The last reference: every handle, device and heap of the process is gone,
 * so its jobs have ended and its buffers are unmapped. The process may have
 * died during one of them: closing its handles waited for the job, or
 * stopped it and reset the core (NpuM3FileCleanup; dxgkrnl, for its jobs),
 * before anything here. A core may still have the directory loaded: it gets
 * the empty one before the pages go.
 */
VOID
NpuDomPut(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_opt_ PNPU_DOM Dom
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    BOOLEAN last, safe;
    ULONG n;

    if (!Dom || Dom == &m->Dom0)
        return;
    NpuLockAcquire(Ctx->BoLock);
    last = --Dom->Refs == 0;
    if (last) {
        RemoveEntryList(&Dom->Link);
        m->DomCount--;
        safe = NpuSafeToRead(Ctx);
        for (n = 0; n < NpuCores(Ctx); n++) {
            CORE_STATE *core = &Ctx->Core[n];

#ifdef RKNPU_MCDM
            NpuIntLock(core);
#endif
            if (core->Walk.dom == Dom && (!safe || !NpuMmuUse(Ctx, n, &m->Dom0))) {
                /* off, or it did not follow: no job starts before a full enable,
                 * and nothing may walk the pages that go now */
                if (safe)
                    NpuMmuParkLocked(Ctx, n);
                core->Walk.dom = NULL;
                InterlockedExchange(&core->MmuReady, 0);
            }
#ifdef RKNPU_MCDM
            NpuIntUnlock(core);
#endif
        }
    }
    NpuLockRelease(Ctx->BoLock);
    if (!last)
        return;
    for (n = 0; n < NpuCores(Ctx); n++)
        NpuArenaFree(Ctx, Dom, n);
    NpuLockAcquire(Ctx->BoLock);
    DomTablesFree(m, Dom);
    NpuLockRelease(Ctx->BoLock);
    ObDereferenceObject(Dom->Process);
    ExFreePoolWithTag(Dom, RKNPU_POOL_TAG);
}

/* The page table for Iova, made (and entered in the directory) if needed. */
static PULONG
PtGetLocked(
    _In_ NPU_MMU *M,
    _In_ PNPU_DOM Dom,
    _In_ ULONG Iova
    )
{
    ULONG d = Iova >> 22;

    if (!Dom->Pt[d]) {
        Dom->Pt[d] = (PULONG)TablePageAlloc(&Dom->PtPa[d]);
        if (!Dom->Pt[d])
            return NULL;
        M->PtPages++;
        Dom->Dt[d] = npud_dte((ULONGLONG)Dom->PtPa[d].QuadPart);
    }
    return Dom->Pt[d];
}

/* ------------------------------------------------------------- zapping */

/* RK_MMU_ZAP_ONE_LINE for each page, on every instance with paging on. */
static VOID
ZapLines(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Iova,
    _In_ ULONG Pages
    )
{
    ULONG n, i, p;

    if (!NpuSafeToRead(Ctx))
        return;
    for (n = 0; n < NpuCores(Ctx); n++) {
        for (i = 0; i < NpuMmuCount(Ctx, n); i++) {
            /* The driver's own word first: STATUS read while a job runs has
             * been seen to say off, and a zap left out is a stale line. */
            if (!Ctx->Core[n].MmuReady && !(MmuRd(Ctx, n, i, RK_MMU_STATUS) & RK_MMU_STATUS_PAGING))
                continue;       /* turning it on zaps the whole TLB */
            for (p = 0; p < Pages; p++)
                MmuWr(Ctx, n, i, RK_MMU_ZAP_ONE_LINE, Iova + p * PAGE_SIZE);
        }
    }
}

/* ------------------------------------------------------------- mapping */

/*
 * Map the pages of Mdl (Size bytes, page multiple) at a fresh IOVA, in Dom's
 * directory only. Bo is
 * entered as the chunks' owner (NULL for the driver's own memory, which no
 * stream may name). The IOVA range is Size rounded up to whole chunks with
 * at least one page to spare: that page, and the rest of the last chunk,
 * stay unmapped. BoLock held.
 */
NTSTATUS
NpuMmuMapLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_DOM Dom,
    _In_ PMDL Mdl,
    _In_ SIZE_T Size,
    _In_ BOOLEAN Writable,
    _In_opt_ PNPU_BO Bo,
    _Out_ ULONG *Iova
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    PPFN_NUMBER pfn = MmGetMdlPfnArray(Mdl);
    ULONG pages = (ULONG)(Size >> PAGE_SHIFT), chunks, first, p, iova;

    *Iova = 0;
    if (!m->On || !m->Dom0.Dt || pages == 0)
        return STATUS_INVALID_DEVICE_STATE;
    chunks = (ULONG)((Size + PAGE_SIZE + ((1u << NPU_IOVA_CHUNK_SHIFT) - 1)) >> NPU_IOVA_CHUNK_SHIFT);
    first = RtlFindClearBitsAndSet(&m->Chunks, chunks, m->Hint);
    if (first == 0xFFFFFFFF)
        return STATUS_INSUFFICIENT_RESOURCES;
    iova = first << NPU_IOVA_CHUNK_SHIFT;

    for (p = 0; p < pages; p++) {
        ULONG a = iova + p * PAGE_SIZE;
        PULONG pt = PtGetLocked(m, Dom, a);
        ULONGLONG pa = (ULONGLONG)pfn[p] << PAGE_SHIFT;

        if (!pt || pa > PHYS_40BIT) {
            /* undo what was written; nothing has used it yet */
            ULONG q;

            for (q = 0; q < p; q++)
                Dom->Pt[(iova + q * PAGE_SIZE) >> 22][((iova + q * PAGE_SIZE) >> 12) & 0x3FF] = 0;
            TableBarrier();
            RtlClearBits(&m->Chunks, first, chunks);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        pt[(a >> 12) & 0x3FF] = npud_pte(pa, Writable);
    }
    TableBarrier();
    for (p = 0; p < chunks; p++)
        m->ChunkOwner[first + p] = Bo;
    m->ChunksUsed += chunks;
    m->Hint = first + chunks;
    if (m->Hint >= NPU_IOVA_CHUNKS - 1)
        m->Hint = NPU_IOVA_FIRST_CHUNK;

    /* rk_iommu_map_iova(): a stale line can only hold the first or last page */
    ZapLines(Ctx, iova, 1);
    if (pages > 1)
        ZapLines(Ctx, iova + (pages - 1) * PAGE_SIZE, 1);
    *Iova = iova;
    return STATUS_SUCCESS;
}

/* Undo NpuMmuMapLocked. Nothing may be using the range. BoLock held. */
VOID
NpuMmuUnmapLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_DOM Dom,
    _In_ ULONG Iova,
    _In_ SIZE_T Size
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    ULONG pages = (ULONG)(Size >> PAGE_SHIFT), chunks, first, p;

    if (!m->On || !m->Dom0.Dt || Iova == 0)
        return;
    chunks = (ULONG)((Size + PAGE_SIZE + ((1u << NPU_IOVA_CHUNK_SHIFT) - 1)) >> NPU_IOVA_CHUNK_SHIFT);
    first = Iova >> NPU_IOVA_CHUNK_SHIFT;
    for (p = 0; p < pages; p++) {
        ULONG a = Iova + p * PAGE_SIZE;

        if (Dom->Pt[a >> 22])
            Dom->Pt[a >> 22][(a >> 12) & 0x3FF] = 0;
    }
    TableBarrier();
    ZapLines(Ctx, Iova, pages);
    for (p = 0; p < chunks; p++)
        m->ChunkOwner[first + p] = NULL;
    RtlClearBits(&m->Chunks, first, chunks);
    m->ChunksUsed -= chunks;
}

/* The buffer whose chunk holds Iova, or NULL. BoLock held. */
PNPU_BO
NpuMmuOwnerLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Iova
    )
{
    if (!Ctx->Mmu.ChunkOwner)
        return NULL;
    return Ctx->Mmu.ChunkOwner[Iova >> NPU_IOVA_CHUNK_SHIFT];
}

/* ----------------------------------------------------- enable, disable */

typedef enum { MMU_ALL_PAGING, MMU_NO_PAGING, MMU_ALL_STALL, MMU_NO_STALL, MMU_ALL_RESET } MMU_WAIT_FOR;

static BOOLEAN
MmuCondition(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ MMU_WAIT_FOR What
    )
{
    ULONG i, st;

    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        if (What == MMU_ALL_RESET) {
            if (MmuRd(Ctx, N, i, RK_MMU_DTE_ADDR) != 0)
                return FALSE;
            continue;
        }
        st = MmuRd(Ctx, N, i, RK_MMU_STATUS);
        switch (What) {
        case MMU_ALL_PAGING: if (!(st & RK_MMU_STATUS_PAGING)) return FALSE; break;
        case MMU_NO_PAGING:  if (st & RK_MMU_STATUS_PAGING) return FALSE; break;
        case MMU_ALL_STALL:  if (!(st & RK_MMU_ST_STALL_ACTIVE)) return FALSE; break;
        case MMU_NO_STALL:   if (st & RK_MMU_ST_STALL_ACTIVE) return FALSE; break;
        default: break;
        }
    }
    return TRUE;
}

/* readx_poll_timeout(), at PASSIVE_LEVEL, in 10 us steps */
static BOOLEAN
MmuPoll(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ MMU_WAIT_FOR What
    )
{
    ULONG t;

    for (t = 0; t <= MMU_POLL_US; t += 10) {
        if (MmuCondition(Ctx, N, What))
            return TRUE;
        KeStallExecutionProcessor(10);
    }
    return MmuCondition(Ctx, N, What);
}

static VOID
MmuCommand(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONG Cmd
    )
{
    ULONG i;

    for (i = 0; i < NpuMmuCount(Ctx, N); i++)
        MmuWr(Ctx, N, i, RK_MMU_COMMAND, Cmd);
}

/* rk_iommu_enable_stall(): only meaningful with paging on */
static BOOLEAN
MmuStall(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    ULONG i;

    if (MmuCondition(Ctx, N, MMU_ALL_STALL) || !MmuCondition(Ctx, N, MMU_ALL_PAGING))
        return TRUE;
    /* a bank left in PAGE_FAULT_ACTIVE ignores ENABLE_STALL */
    for (i = 0; i < NpuMmuCount(Ctx, N); i++)
        if (MmuRd(Ctx, N, i, RK_MMU_STATUS) & RK_MMU_ST_PAGE_FAULT_ACTIVE)
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_PAGE_FAULT_DONE);
    MmuCommand(Ctx, N, RK_MMU_CMD_ENABLE_STALL);
    return MmuPoll(Ctx, N, MMU_ALL_STALL);
}

static BOOLEAN
MmuUnstall(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    if (!MmuCondition(Ctx, N, MMU_ALL_STALL))
        return TRUE;
    MmuCommand(Ctx, N, RK_MMU_CMD_DISABLE_STALL);
    return MmuPoll(Ctx, N, MMU_NO_STALL);
}

static ULONG
MmuStatusPair(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    return (MmuRd(Ctx, N, 0, RK_MMU_STATUS) & 0xFFFF) << 16 | (MmuRd(Ctx, N, 1, RK_MMU_STATUS) & 0xFFFF);
}

/* rk_iommu_enable() for core N's instances (two, or one on RK3588 cores 1
 * and 2). JobLock and BoLock held. */
static NTSTATUS
MmuEnable(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ ULONG want
    )
{
    ULONG i;
    NTSTATUS status = STATUS_SUCCESS;

    if (!MmuStall(Ctx, N))
        RKNPU_LOG("core %u IOMMU: stall timed out, status 0x%08x", N, MmuStatusPair(Ctx, N));

    /* rk_iommu_force_reset(): DTE_ADDR must hold what is written to it */
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        MmuWr(Ctx, N, i, RK_MMU_DTE_ADDR, MMU_DTE_ADDR_DUMMY_V2);
        if (MmuRd(Ctx, N, i, RK_MMU_DTE_ADDR) != MMU_DTE_ADDR_DUMMY_V2) {
            RKNPU_LOG("core %u IOMMU %u: DTE_ADDR is not functioning (reads 0x%08x)",
                      N, i, MmuRd(Ctx, N, i, RK_MMU_DTE_ADDR));
            status = STATUS_DEVICE_HARDWARE_ERROR;
            goto out;
        }
    }
    MmuCommand(Ctx, N, RK_MMU_CMD_FORCE_RESET);
    if (!MmuPoll(Ctx, N, MMU_ALL_RESET)) {
        RKNPU_LOG("core %u IOMMU: FORCE_RESET timed out", N);
        status = STATUS_IO_TIMEOUT;
        goto out;
    }

    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        MmuWr(Ctx, N, i, RK_MMU_DTE_ADDR, want);
        MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
        MmuWr(Ctx, N, i, RK_MMU_INT_MASK, RK_MMU_IRQ_MASK);
        /* "Workaround for iommu blocked, BIT(31) default to 1" */
        MmuWr(Ctx, N, i, RK_MMU_AUTO_GATING,
              MmuRd(Ctx, N, i, RK_MMU_AUTO_GATING) | RK_MMU_DISABLE_FETCH_DTE_TIME_LIMIT);
    }
    MmuCommand(Ctx, N, RK_MMU_CMD_ENABLE_PAGING);
    if (!MmuPoll(Ctx, N, MMU_ALL_PAGING)) {
        RKNPU_LOG("core %u IOMMU: paging did not come on, status 0x%08x", N, MmuStatusPair(Ctx, N));
        status = STATUS_IO_TIMEOUT;
    }
out:
    if (!MmuUnstall(Ctx, N))
        RKNPU_LOG("core %u IOMMU: unstall timed out, status 0x%08x", N, MmuStatusPair(Ctx, N));
    InterlockedIncrement(&Ctx->Core[N].MmuEnables);
    RKNPU_LOG("core %u IOMMU: paging on with directory 0x%08x: 0x%08x, status 0x%08x",
              N, want, status, MmuStatusPair(Ctx, N));
    return status;
}

/*
 * Before a job on core N: paging on, with this driver's directory, faults
 * unmasked. Six register reads when all is as it should be. JobLock and
 * BoLock held, PASSIVE_LEVEL, the NPU powered (SUBMIT checked).
 */
NTSTATUS
NpuMmuEnsureLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    const NPU_DOM *dom;
    ULONG want, i;
    BOOLEAN ok = TRUE;
    NTSTATUS status;

    if (!Ctx->Mmu.On || !Ctx->Mmu.Dom0.Dt)
        return STATUS_INVALID_DEVICE_STATE;
#ifdef RKNPU_MCDM
    /* A reset of this core is under way (m3.c NpuResetCore) and turns paging
     * on when it is done: turned on here, the reset would clear it again
     * behind MmuReady. No job starts meanwhile. */
    if (Ctx->Core[N].MmuBlocked)
        return STATUS_SUCCESS;
#endif
    /* its last job may still have something on the bus, and turning paging on
     * begins with a reset of the IOMMU, which lets it out */
    if (core->MmuParked)
        return STATUS_DEVICE_HARDWARE_ERROR;
#ifdef RKNPU_MCDM
    /*
     * A render of one context comes while the core starts or runs another's
     * job: SUBMIT's "the core has no job" does not hold here. Read then, the
     * registers now and then do not show what was written, and MmuEnable
     * below reset the IOMMU under the running job: hung jobs and wrong
     * outputs (TaishanPi 4M, npu_cache_test). So they are left alone. Only
     * this driver turns paging off, and that and a failed enable clear
     * MmuReady.
     */
    if (!Ctx->MmuCheck && Ctx->Core[N].MmuReady)
        return STATUS_SUCCESS;
#endif
    /* the directory it has, or the device's; the job's own comes next (NpuMmuUse) */
    dom = core->Walk.dom ? (const NPU_DOM *)core->Walk.dom : &Ctx->Mmu.Dom0;
    want = npud_dte((ULONGLONG)dom->DtPa.QuadPart);
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        if (!(MmuRd(Ctx, N, i, RK_MMU_STATUS) & RK_MMU_STATUS_PAGING) ||
            ((MmuRd(Ctx, N, i, RK_MMU_DTE_ADDR) ^ want) & ~0xFu))
            ok = FALSE;
    }
    if (ok) {
        /* the ISR masks an instance that faults with no job to stop */
        for (i = 0; i < NpuMmuCount(Ctx, N); i++)
            if (MmuRd(Ctx, N, i, RK_MMU_INT_MASK) != RK_MMU_IRQ_MASK)
                MmuWr(Ctx, N, i, RK_MMU_INT_MASK, RK_MMU_IRQ_MASK);
        core->Walk.dom = dom;
        InterlockedExchange(&core->MmuReady, 1);
        return STATUS_SUCCESS;
    }
    status = MmuEnable(Ctx, N, want);
    core->Walk.dom = NT_SUCCESS(status) ? dom : NULL;
    InterlockedExchange(&core->MmuReady, NT_SUCCESS(status));
    return status;
}

/* ------------------------------------------------ the switch (npudom.h) */

typedef struct _MMU_OPS_CTX {
    PDEVICE_CONTEXT Ctx;
    ULONG           N;
} MMU_OPS_CTX;

static unsigned int
MmuOpRd(
    void *Drv,
    unsigned int I,
    unsigned int Reg
    )
{
    MMU_OPS_CTX *c = (MMU_OPS_CTX *)Drv;

    return MmuRd(c->Ctx, c->N, I, Reg);
}

static void
MmuOpWr(
    void *Drv,
    unsigned int I,
    unsigned int Reg,
    unsigned int V
    )
{
    MMU_OPS_CTX *c = (MMU_OPS_CTX *)Drv;

    MmuWr(c->Ctx, c->N, I, Reg, V);
}

static void
MmuOpPause(
    void *Drv
    )
{
    UNREFERENCED_PARAMETER(Drv);
    KeStallExecutionProcessor(1);
}

/*
 * Core N, idle and with paging on, walks Dom's directory. Nothing to do when
 * it does already, which with NpuPerProcess 0 is always. FALSE: it does not,
 * and MmuReady is off until a full enable (SUBMIT's, or the core reset the
 * queue is owed), so no job runs on whatever it walks now.
 *
 * rknpumcdm: the core's interrupt lock held, any IRQL up to the ISR's.
 * rknpu.sys: JobLock and BoLock, or BoLock when no job can start (NpuDomPut).
 */
BOOLEAN
NpuMmuUse(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ PNPU_DOM Dom
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    MMU_OPS_CTX c;
    npud_ops ops;

    if (!core->MmuReady)
        return FALSE;
    if (core->Walk.dom == Dom)
        return TRUE;
    c.Ctx = Ctx;
    c.N = N;
    ops.drv = &c;
    ops.rd = MmuOpRd;
    ops.wr = MmuOpWr;
    ops.pause = MmuOpPause;
    TableBarrier();
    if (npud_use(&core->Walk, &ops, NpuMmuCount(Ctx, N), Dom, npud_dte((ULONGLONG)Dom->DtPa.QuadPart)))
        return TRUE;
    InterlockedExchange(&core->MmuReady, 0);
    return FALSE;
}

/* rk_iommu_disable(): paging off, DTE_ADDR 0, interrupts masked. BoLock held. */
VOID
NpuMmuDisableLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    ULONG i;

    InterlockedExchange(&Ctx->Core[N].MmuReady, 0);
    Ctx->Core[N].Walk.dom = NULL;
    if (!Ctx->Mmu.On || !NpuSafeToRead(Ctx) || Ctx->Core[N].MmuParked)
        return;
    if (MmuCondition(Ctx, N, MMU_NO_PAGING) && MmuRd(Ctx, N, 0, RK_MMU_DTE_ADDR) == 0 &&
        MmuRd(Ctx, N, 1, RK_MMU_DTE_ADDR) == 0)
        return;
    (VOID)MmuStall(Ctx, N);
    if (!MmuCondition(Ctx, N, MMU_NO_PAGING)) {
        MmuCommand(Ctx, N, RK_MMU_CMD_DISABLE_PAGING);
        if (!MmuPoll(Ctx, N, MMU_NO_PAGING))
            RKNPU_LOG("core %u IOMMU: paging did not go off, status 0x%08x", N, MmuStatusPair(Ctx, N));
    }
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        MmuWr(Ctx, N, i, RK_MMU_INT_MASK, 0);
        MmuWr(Ctx, N, i, RK_MMU_DTE_ADDR, 0);
    }
    (VOID)MmuUnstall(Ctx, N);
}

/*
 * The IOMMUs of core N on a directory that maps nothing, paging on: whatever
 * the core still sends, or they hold, stays there. DTE_ADDR may be written in
 * the page fault state (RK3576 TRM, MMU_DTE_ADDR), and the fault is not
 * acknowledged, so a held access is not even tried again. Polls of at most
 * NPUD_POLLS us, for NpuDomPut under the interrupt lock. BoLock held.
 */
VOID
NpuMmuParkLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    ULONG i, t, empty = npud_dte((ULONGLONG)Ctx->Mmu.EmptyPa.QuadPart);

    TableBarrier();
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        ULONG st = MmuRd(Ctx, N, i, RK_MMU_STATUS);

        MmuWr(Ctx, N, i, RK_MMU_INT_MASK, 0);
        if (!(st & RK_MMU_STATUS_PAGING))
            continue;
        if (!(st & RK_MMU_ST_PAGE_FAULT_ACTIVE)) {
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_ENABLE_STALL);
            for (t = 0; t < NPUD_POLLS; t++) {
                st = MmuRd(Ctx, N, i, RK_MMU_STATUS);
                if (st & (RK_MMU_ST_STALL_ACTIVE | RK_MMU_ST_PAGE_FAULT_ACTIVE))
                    break;
                KeStallExecutionProcessor(1);
            }
        }
        MmuWr(Ctx, N, i, RK_MMU_DTE_ADDR, empty);
        MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
        if (!(st & RK_MMU_ST_PAGE_FAULT_ACTIVE))
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_DISABLE_STALL);
    }
}

/*
 * Before a core reset, NpuResetStall 1: every bank stalled with paging on. The
 * stall is answered once the accesses under way are done, so the reset does
 * not cut an AXI transfer in two, and nothing can go out untranslated. A bank
 * that holds a page fault ignores the stall and needs none. After "reset, then
 * detach" cores on the RK3576 no longer started and the board hung under Linux
 * when real jobs were cut off; detach first, which stalls first, did not. That
 * the stall is what matters is a guess. BoLock held, PASSIVE_LEVEL.
 */
VOID
NpuMmuQuiesceLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    ULONG i, t, st;

    if (!Ctx->ResetStall)
        return;
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        st = MmuRd(Ctx, N, i, RK_MMU_STATUS);
        if ((st & RK_MMU_STATUS_PAGING) && !(st & RK_MMU_ST_PAGE_FAULT_ACTIVE))
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_ENABLE_STALL);
    }
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        for (t = 0; t <= MMU_POLL_US; t += 10) {
            st = MmuRd(Ctx, N, i, RK_MMU_STATUS);
            if (!(st & RK_MMU_STATUS_PAGING) || (st & (RK_MMU_ST_STALL_ACTIVE | RK_MMU_ST_PAGE_FAULT_ACTIVE)))
                break;
            KeStallExecutionProcessor(10);
        }
        if (t > MMU_POLL_US)
            RKNPU_LOG("core %u IOMMU %u: no stall before the core's reset, status 0x%08x", N, i, st);
    }
}

/*
 * The core was reset with its IOMMUs translating, so nothing is on the bus. If
 * the reset took the IOMMUs with it they are off already. Otherwise one may
 * still say page fault: FORCE_RESET clears it in that state, with DTE_ADDR
 * reading 0 as the answer (lima_mmu_page_fault_resume(), the same MMU).
 * PAGE_FAULT_DONE would try the access again. BoLock held, PASSIVE_LEVEL.
 */
VOID
NpuMmuAfterResetLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _In_ BOOLEAN Reset
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    ULONG i;

    core->Walk.dom = NULL;
    core->MmuParked = !Reset;
    if (!Reset) {
        RKNPU_LOG("core %u IOMMU: the core's reset failed; it reaches no memory until one works", N);
        NpuMmuParkLocked(Ctx, N);
        return;
    }
    if (MmuCondition(Ctx, N, MMU_NO_PAGING) && MmuCondition(Ctx, N, MMU_ALL_RESET))
        return;
    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        MmuWr(Ctx, N, i, RK_MMU_INT_MASK, 0);
        MmuWr(Ctx, N, i, RK_MMU_DTE_ADDR, npud_dte((ULONGLONG)Ctx->Mmu.EmptyPa.QuadPart));
        MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_FORCE_RESET);
    }
    if (!MmuPoll(Ctx, N, MMU_ALL_RESET))
        RKNPU_LOG("core %u IOMMU: FORCE_RESET after the core's timed out, status 0x%08x", N, MmuStatusPair(Ctx, N));
    /* bank by bank: MmuUnstall only acts when all of them are stalled, and the
     * RK3576's core reset clears one of the two */
    for (i = 0; i < NpuMmuCount(Ctx, N); i++)
        if (MmuRd(Ctx, N, i, RK_MMU_STATUS) & RK_MMU_ST_STALL_ACTIVE)
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_DISABLE_STALL);
}

#ifdef RKNPU_MCDM
/* NpuMcdmJobStartLocked, the core's interrupt lock held: undo NpuMmuIsr's
 * mask, which NpuMmuEnsureLocked does for rknpu.sys. */
VOID
NpuMmuUnmaskLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    ULONG i;

    if (!Ctx->Core[N].MmuMasked)
        return;
    Ctx->Core[N].MmuMasked = FALSE;
    for (i = 0; i < NpuMmuCount(Ctx, N); i++)
        MmuWr(Ctx, N, i, RK_MMU_INT_MASK, RK_MMU_IRQ_MASK);
}
#endif

/* ----------------------------------------------------------------- ISR */

/*
 * From NpuEvtIsr, at DIRQL with the core's interrupt lock held: ack both
 * instances (rk_iommu_irq()). TRUE if either had something. A page fault or
 * bus error stops the core's job; with no job to stop, the instance is
 * masked until the next SUBMIT, so a fault cannot become an interrupt storm.
 */
BOOLEAN
NpuMmuIsr(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &Ctx->Core[N];
    BOOLEAN ours = FALSE;
    ULONG i, ms, iova, st;

    for (i = 0; i < NpuMmuCount(Ctx, N); i++) {
        ms = MmuRd(Ctx, N, i, RK_MMU_INT_STATUS);
        if (!ms)
            continue;
        ours = TRUE;
        iova = MmuRd(Ctx, N, i, RK_MMU_PAGE_FAULT_ADDR);
        st = MmuRd(Ctx, N, i, RK_MMU_STATUS);
        core->LastMmuIntStatus[i] = ms;
        core->LastMmuFault[i] = iova;
        if (ms & RK_MMU_IRQ_PAGE_FAULT) {
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
            MmuWr(Ctx, N, i, RK_MMU_COMMAND, RK_MMU_CMD_PAGE_FAULT_DONE);
        }
        MmuWr(Ctx, N, i, RK_MMU_INT_CLEAR, ms);
        if (ms & RK_MMU_IRQ_MASK) {
            InterlockedIncrement(&core->MmuFaults);
            if (core->Job.InFlight)
                NpuM3JobFaultLocked(Ctx, N, iova, (st << 8) | (ms & 0xFF));
            else {
                MmuWr(Ctx, N, i, RK_MMU_INT_MASK, 0);
#ifdef RKNPU_MCDM
                core->MmuMasked = TRUE;     /* the next job's start unmasks it */
#endif
            }
        }
    }
    return ours;
}

/* What NpuMmuIsr would have found, for a job that is stopped because it does
 * not end: the write or read waits in the IOMMU, and a reset forgets it. */
BOOLEAN
NpuMmuFaultPending(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N,
    _Out_ ULONG *Iova,
    _Out_ ULONG *Status
    )
{
    ULONG i, raw, st;

    *Iova = *Status = 0;
    for (i = 0; Ctx->Mmu.On && i < NpuMmuCount(Ctx, N); i++) {
        raw = MmuRd(Ctx, N, i, RK_MMU_INT_RAWSTAT) & RK_MMU_IRQ_MASK;
        st = MmuRd(Ctx, N, i, RK_MMU_STATUS);
        if (!raw && !((st & RK_MMU_STATUS_PAGING) && (st & RK_MMU_ST_PAGE_FAULT_ACTIVE)))
            continue;
        *Iova = MmuRd(Ctx, N, i, RK_MMU_PAGE_FAULT_ADDR);
        *Status = (st << 8) | (raw ? raw : RK_MMU_IRQ_PAGE_FAULT);
        Ctx->Core[N].LastMmuIntStatus[i] = raw;
        Ctx->Core[N].LastMmuFault[i] = *Iova;
        InterlockedIncrement(&Ctx->Core[N].MmuFaults);
        return TRUE;
    }
    return FALSE;
}

#ifdef RKNPU_MCDM
/* ----------------------------- rknpumcdm M1: heaps at fixed addresses */

/*
 * An rknpumcdm heap (include/rknpu_mcdm.h) gets its NPU address when it is
 * made, and its pages only when VidMm maps it into the aperture: they come
 * and go (eviction) while the address stays. So the IOVA range is reserved
 * apart from the mapping, with the same chunk rounding and spare page as
 * NpuMmuMapLocked; the chunk table names the heap only while it is mapped,
 * so a stream naming an unmapped heap fails SUBMIT's address check. BoLock
 * held for all four. rknpu.sys never builds this block.
 */
static __forceinline ULONG
MmuChunksFor(
    _In_ SIZE_T Size
    )
{
    return (ULONG)((Size + PAGE_SIZE + ((1u << NPU_IOVA_CHUNK_SHIFT) - 1)) >> NPU_IOVA_CHUNK_SHIFT);
}

NTSTATUS
NpuMmuReserveLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ SIZE_T Size,
    _Out_ ULONG *Iova
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    ULONG chunks, first;

    *Iova = 0;
    if (!m->On || !m->Dom0.Dt || Size == 0 || (Size & (PAGE_SIZE - 1)))
        return STATUS_INVALID_DEVICE_STATE;
    chunks = MmuChunksFor(Size);
    first = RtlFindClearBitsAndSet(&m->Chunks, chunks, m->Hint);
    if (first == 0xFFFFFFFF)
        return STATUS_INSUFFICIENT_RESOURCES;
    m->ChunksUsed += chunks;
    m->Hint = first + chunks;
    if (m->Hint >= NPU_IOVA_CHUNKS - 1)
        m->Hint = NPU_IOVA_FIRST_CHUNK;
    *Iova = first << NPU_IOVA_CHUNK_SHIFT;
    return STATUS_SUCCESS;
}

/* Every PTE of [Iova, Iova + Pages) to 0, and the TLBs told. */
static VOID
MmuClearPtes(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_DOM Dom,
    _In_ ULONG Iova,
    _In_ ULONG Pages
    )
{
    ULONG p, n, i;

    for (p = 0; p < Pages; p++) {
        ULONG a = Iova + p * PAGE_SIZE;

        if (Dom->Pt[a >> 22])
            Dom->Pt[a >> 22][(a >> 12) & 0x3FF] = 0;
    }
    TableBarrier();
    if (Pages <= 256) {
        ZapLines(Ctx, Iova, Pages);
        return;
    }
    /* a heap is up to 65536 pages: zap whole TLBs, not one line a page */
    if (!NpuSafeToRead(Ctx))
        return;
    for (n = 0; n < NpuCores(Ctx); n++)
        for (i = 0; i < NpuMmuCount(Ctx, n); i++)
            if (Ctx->Core[n].MmuReady || (MmuRd(Ctx, n, i, RK_MMU_STATUS) & RK_MMU_STATUS_PAGING))
                MmuWr(Ctx, n, i, RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
}

/*
 * Map Pages pages (Pfn) at the reserved Iova (ReservedSize long) and enter
 * Bo as the owner of every reserved chunk. A page above 40 bits fails the
 * whole map, which then leaves nothing behind.
 */
NTSTATUS
NpuMmuMapAtLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG Iova,
    _In_ SIZE_T ReservedSize,
    _In_reads_(Pages) const PFN_NUMBER *Pfn,
    _In_ ULONG Pages,
    _In_ BOOLEAN Writable,
    _In_ PNPU_BO Bo
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    ULONG p, first = Iova >> NPU_IOVA_CHUNK_SHIFT, chunks = MmuChunksFor(ReservedSize);

    if (!m->On || !m->Dom0.Dt || Iova == 0 || Pages == 0 || ((SIZE_T)Pages << PAGE_SHIFT) > ReservedSize)
        return STATUS_INVALID_PARAMETER;
    for (p = 0; p < Pages; p++) {
        ULONG a = Iova + p * PAGE_SIZE;
        PULONG pt = PtGetLocked(m, Bo->Dom, a);
        ULONGLONG pa = (ULONGLONG)Pfn[p] << PAGE_SHIFT;

        if (!pt || pa > PHYS_40BIT) {
            MmuClearPtes(Ctx, Bo->Dom, Iova, p);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        pt[(a >> 12) & 0x3FF] = npud_pte(pa, Writable);
    }
    TableBarrier();
    for (p = 0; p < chunks; p++)
        m->ChunkOwner[first + p] = Bo;
    /* rk_iommu_map_iova(): a stale line can only hold the first or last page */
    ZapLines(Ctx, Iova, 1);
    if (Pages > 1)
        ZapLines(Ctx, Iova + (Pages - 1) * PAGE_SIZE, 1);
    return STATUS_SUCCESS;
}

/* Undo NpuMmuMapAtLocked: the range stays reserved. Nothing may be using it. */
VOID
NpuMmuClearLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_DOM Dom,
    _In_ ULONG Iova,
    _In_ SIZE_T ReservedSize,
    _In_ ULONG Pages
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    ULONG p, first = Iova >> NPU_IOVA_CHUNK_SHIFT, chunks = MmuChunksFor(ReservedSize);

    if (!m->On || !m->Dom0.Dt || Iova == 0)
        return;
    for (p = 0; p < chunks; p++)
        m->ChunkOwner[first + p] = NULL;
    if (Pages)
        MmuClearPtes(Ctx, Dom, Iova, Pages);
}

/* Give a reserved range back (cleared first if still mapped). */
VOID
NpuMmuReleaseLocked(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PNPU_DOM Dom,
    _In_ ULONG Iova,
    _In_ SIZE_T ReservedSize,
    _In_ ULONG MappedPages
    )
{
    NPU_MMU *m = &Ctx->Mmu;
    ULONG chunks = MmuChunksFor(ReservedSize);

    if (!m->On || !m->Dom0.Dt || Iova == 0)
        return;
    NpuMmuClearLocked(Ctx, Dom, Iova, ReservedSize, MappedPages);
    RtlClearBits(&m->Chunks, Iova >> NPU_IOVA_CHUNK_SHIFT, chunks);
    m->ChunksUsed -= chunks;
}
#endif /* RKNPU_MCDM */
