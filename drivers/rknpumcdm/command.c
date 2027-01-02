/*
 * command.c - rknpumcdm: devices, contexts, heaps, paging, and the
 *             scheduler DDIs, at M2
 *
 * M1 (include/rknpu_mcdm.h): an NPU job is one D3DKMTRender on the context
 * of a core's node. DxgkDdiRender copies the job's streams out of the
 * caller's heaps into a slot of the context and checks the copies, as an
 * escaped SUBMIT with RKNPU_SUBMIT_COPY does (m3.c). DxgkDdiSubmitCommand
 * puts the job on the core's queue and starts it if the core is free; the
 * interrupt writes the job's status into the caller's heap, tells dxgkrnl
 * DXGK_INTERRUPT_DMA_COMPLETED and starts the next one. The queues live
 * under dxgkrnl's interrupt lock (DxgkCbSynchronizeExecution, NmSync) and
 * the core's own (NpuIntLock), in that order, as in the ISR.
 *
 * Heaps get their NPU address when they are created and their pages in the
 * NPU IOMMU when VidMm maps them into the aperture (a paging operation, on
 * the CPU, as maliwddm memory.c and viogpu3d do), so the address a stream
 * holds stays right across eviction.
 *
 * The paging node (node 3, a COPY engine) runs the heaps' mapping work on
 * a worker thread while its packet runs, and completes the packet when the
 * work is done (PagingOnNode 1, nmpage.h); with PagingOnNode 0 the work is
 * done while the paging buffer is built and the node completes everything
 * at once, as at M0 (maliwddm wddm2x.c MwCopyNodeSubmit; same author,
 * GPL-2.0). The core nodes' queues
 * and fences are nmqueue.h (host-tested). M2: a preemption is answered at
 * the DMA buffer boundary (the running job finishes, the queued ones go
 * back to dxgkrnl); a timeout is recovered per engine (the TDR section
 * below).
 *
 * M2 is not board-tested.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpumcdm.h"

/* ---------------------------------------------------- devices, contexts */

NTSTATUS APIENTRY
NmCreateDevice(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_CREATEDEVICE *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NM_DEVICE *dev = (NM_DEVICE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dev), NM_TAG);

    if (dev == NULL)
        return STATUS_NO_MEMORY;
    dev->Adapter = a;
    dev->System = Arg->Flags.SystemDevice ? TRUE : FALSE;
    /* Called in the creating process (D3DKMTCreateDevice): its token
     * decides, as \\.\RKNPU's open does for rknpu.sys. */
    dev->Admitted = NmCallerAdmitted(a, &dev->Admin);
    /* a device that may not use the NPU runs nothing: no directory for it */
    dev->Dom = dev->Admitted && !dev->System ? NpuDomGet(&a->Npu, PsGetCurrentProcess()) : &a->Npu.Mmu.Dom0;
    if (dev->Dom == NULL) {
        ExFreePoolWithTag(dev, NM_TAG);
        return STATUS_NO_MEMORY;
    }
    NmTrioOpen(a, dev);
    InterlockedIncrement(&a->Devices);
    Arg->hDevice = dev;
    return STATUS_SUCCESS;
}

/* The handle closes: its escaped jobs end and its CREATE_BO buffers go
 * (m3.c), as when a \\.\RKNPU handle of rknpu.sys closes. Its contexts and
 * heaps went before it. */
NTSTATUS APIENTRY
NmDestroyDevice(
    IN_CONST_HANDLE hDevice
    )
{
    NM_DEVICE *dev = (NM_DEVICE *)hDevice;
    NM_ADAPTER *a = dev->Adapter;

    NmTrioClose(a, dev);
    NpuM3FileCleanup(&a->Npu, (NPU_OWNER)dev);
    NpuDomPut(&a->Npu, dev->Dom);
    InterlockedDecrement(&a->Devices);
    ExFreePoolWithTag(dev, NM_TAG);
    return STATUS_SUCCESS;
}

/* The context's stream slots and the cached copy they are checked in. */
static VOID
NmCtxRingFree(
    _In_ NM_ADAPTER *A,
    _Inout_ NM_CONTEXT *Ctx
    )
{
    if (Ctx->Ring) {
        NpuLockAcquire(A->Npu.BoLock);
        NpuMmuUnmapLocked(&A->Npu, Ctx->Device->Dom, Ctx->RingDma, (SIZE_T)NM_SLOTS * NM_SLOT_BYTES);
        NpuLockRelease(A->Npu.BoLock);
        MmUnmapLockedPages(Ctx->Ring, Ctx->RingMdl);
        MmFreePagesFromMdl(Ctx->RingMdl);
        ExFreePoolWithTag(Ctx->RingMdl, 0);
        Ctx->Ring = NULL;
        Ctx->RingMdl = NULL;
        Ctx->RingDma = 0;
    }
    if (Ctx->Shadow) {
        ExFreePoolWithTag(Ctx->Shadow, NM_TAG);
        Ctx->Shadow = NULL;
    }
}

/* Made on the context's first job (m3.c NpuArenaEnsure's IOMMU branch):
 * any pages, write-combined, READ ONLY for the NPU, named by no stream. */
static NTSTATUS
NmCtxRingEnsure(
    _In_ NM_ADAPTER *A,
    _Inout_ NM_CONTEXT *Ctx
    )
{
    SIZE_T bytes = (SIZE_T)NM_SLOTS * NM_SLOT_BYTES;
    PHYSICAL_ADDRESS low, high, skip;
    PMDL mdl;
    PUCHAR va;
    ULONG dma = 0;
    NTSTATUS status;

    if (Ctx->Ring)
        return STATUS_SUCCESS;
    if (!Ctx->Shadow) {
        Ctx->Shadow = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, NM_SLOT_BYTES, NM_TAG);
        if (!Ctx->Shadow)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    low.QuadPart = 0;
    skip.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFFFll;
    mdl = MmAllocatePagesForMdlEx(low, high, skip, bytes, MmWriteCombined, MM_ALLOCATE_FULLY_REQUIRED);
    if (!mdl)
        return STATUS_INSUFFICIENT_RESOURCES;
    va = (PUCHAR)MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmWriteCombined, NULL, FALSE,
                                              NormalPagePriority | MdlMappingNoExecute);
    if (!va) {
        MmFreePagesFromMdl(mdl);
        ExFreePoolWithTag(mdl, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    NpuDevZero(va, bytes);      /* write-combined (rknpu.h) */
    NpuLockAcquire(A->Npu.BoLock);
    status = NpuMmuMapLocked(&A->Npu, Ctx->Device->Dom, mdl, bytes, FALSE, NULL, &dma);
    NpuLockRelease(A->Npu.BoLock);
    if (!NT_SUCCESS(status)) {
        MmUnmapLockedPages(va, mdl);
        MmFreePagesFromMdl(mdl);
        ExFreePoolWithTag(mdl, 0);
        return status;
    }
    Ctx->RingMdl = mdl;
    Ctx->Ring = va;
    Ctx->RingDma = dma;
    return STATUS_SUCCESS;
}

/*
 * A free slot, taken with a new generation (nmqueue.h). A slot frees when
 * its job completes or is aborted, or when dxgkrnl cancels its buffer, so a
 * caller that runs more than NM_SLOTS jobs ahead on one context waits here,
 * in its own thread, for the oldest; after NM_SLOT_WAIT_MS it gets
 * STATUS_DEVICE_BUSY (a hung core is the TDR's business).
 */
static NTSTATUS
NmCtxSlotTake(
    _Inout_ NM_CONTEXT *Ctx,
    _Out_ ULONG *Slot,
    _Out_ ULONG *Gen
    )
{
    LONGLONG start = (LONGLONG)KeQueryInterruptTime();
    LARGE_INTEGER pause;
    unsigned int gen = 0;
    int s;

    pause.QuadPart = -1000;     /* 100 us */
    for (;;) {
        s = nm_slot_try(Ctx->SlotBusy, NM_SLOTS, &Ctx->SlotGen, Ctx->NextSlot, &gen);
        if (s >= 0) {
            Ctx->NextSlot = (ULONG)s + 1;
            *Slot = (ULONG)s;
            *Gen = gen;
            return STATUS_SUCCESS;
        }
        if ((LONGLONG)KeQueryInterruptTime() - start > (LONGLONG)NM_SLOT_WAIT_MS * 10000)
            return STATUS_DEVICE_BUSY;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &pause);
    }
}

/* Only if the slot still holds this generation: TRUE if it was freed. */
static __forceinline BOOLEAN
NmCtxSlotFree(
    _In_opt_ NM_CONTEXT *Ctx,
    _In_ ULONG Slot,
    _In_ ULONG Gen
    )
{
    return Ctx != NULL && nm_slot_free(Ctx->SlotBusy, NM_SLOTS, Slot, Gen);
}

NTSTATUS APIENTRY
NmCreateContext(
    IN_CONST_HANDLE hDevice,
    DXGKARG_CREATECONTEXT *Arg
    )
{
    NM_CONTEXT *ctx;

    if (Arg->NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    ctx = (NM_CONTEXT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), NM_TAG);
    if (ctx == NULL)
        return STATUS_NO_MEMORY;
    ctx->Device = (NM_DEVICE *)hDevice;
    ctx->Node = Arg->NodeOrdinal;
    Arg->hContext = ctx;
    Arg->ContextInfo.DmaBufferSize = NM_DMA_BUFFER_SIZE;
    Arg->ContextInfo.DmaBufferSegmentSet = 0;           /* system memory */
    /* what DxgkDdiRender hands SubmitCommand (maliwddm sizes it the same way) */
    Arg->ContextInfo.DmaBufferPrivateDataSize = sizeof(NM_DMA_PRIV);
    Arg->ContextInfo.AllocationListSize = NM_LIST_SIZE;
    Arg->ContextInfo.PatchLocationListSize = NM_LIST_SIZE;
    return STATUS_SUCCESS;
}

/* dxgkrnl destroys a context once none of its DMA buffers is in flight. */
NTSTATUS APIENTRY
NmDestroyContext(
    IN_CONST_HANDLE hContext
    )
{
    NM_CONTEXT *ctx = (NM_CONTEXT *)hContext;

    NmCtxRingFree(ctx->Device->Adapter, ctx);
    ExFreePoolWithTag(ctx, NM_TAG);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- heaps */

/* An MDL of NmHeapMap's: the pages are VidMm's to unlock, not ours. */
static VOID
NmMdlFree(
    _In_ PMDL Mdl
    )
{
    Mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    IoFreeMdl(Mdl);
}

/* The kernel view and the IOMMU entries of a mapped heap go (the range
 * stays reserved). PASSIVE_LEVEL. */
static VOID
NmHeapUnmap(
    _In_ NM_ADAPTER *A,
    _Inout_ NM_ALLOCATION *Al
    )
{
    PMDL mdl;
    PVOID va;

    /* dxgkrnl has waited for the jobs it knows; the others end here, and
     * none starts until the pages are out of the IOMMU (trio.c) */
    NmTrioHold(A);
    /* a cached heap leaves nothing in the caches for pages that go (the
     * NPU is done with them: VidMm unmaps after the last job) */
    if (Al->Bo.Cached && Al->Bo.Kva != NULL)
        RknpuDcCleanInvalidate(Al->Bo.Kva, Al->Bo.Size);
    NpuLockAcquire(A->Npu.BoLock);
    NpuMmuClearLocked(&A->Npu, Al->Bo.Dom, Al->Iova, Al->Size, Al->MappedPages);
    mdl = Al->Mdl;
    va = Al->Bo.Kva;
    Al->Mdl = NULL;
    Al->Bo.Mdl = NULL;
    Al->Bo.Kva = NULL;
    Al->MappedPages = 0;
    NpuLockRelease(A->Npu.BoLock);
    NmTrioRelease(A);
    if (mdl) {
        if (va)
            MmUnmapLockedPages(va, mdl);
        NmMdlFree(mdl);
    }
}

/*
 * VidMm maps a heap into the aperture: the same pages go into the NPU
 * IOMMU at the heap's address, and into the kernel, write-combined (cached
 * for a RKNPU_MCDM_ALLOC_CACHED heap, as the caller's mapping is), for
 * the stream copy and the status write. VidMm keeps the pages until the
 * unmap has run (maliwddm memory.c). The view is an MDL of our own that
 * lists VidMm's page frames: VidMm's MDL may already be mapped to system
 * space, and a partial MDL of it (IoBuildPartialMdl) would inherit that
 * mapping and its cache type, so it is neither mapped nor changed here.
 * The frames stay locked by VidMm while the heap is mapped; ours only
 * says so (MDL_PAGES_LOCKED), and is cleared before the MDL is freed.
 *
 * Two halves: the frames are copied while the paging buffer is built
 * (VidMm's MDL is only promised for that call), the mapping is done when
 * the operation runs (NmPageRun: on the paging node with PagingOnNode 1).
 */
static PMDL
NmHeapMapPrepare(
    _In_ NM_ADAPTER *A,
    _In_ const DXGKARG_BUILDPAGINGBUFFER *Arg,
    _Out_ ULONG *Pages
    )
{
    NM_ALLOCATION *al = (NM_ALLOCATION *)Arg->MapApertureSegment.hAllocation;
    PMDL src = Arg->MapApertureSegment.pMdl, mdl;
    PUCHAR srcVa;
    SIZE_T pages, bytes;

    *Pages = 0;
    if (al == NULL || al->Iova == 0 || src == NULL || !A->Started)
        return NULL;
    pages = Arg->MapApertureSegment.NumberOfPages;
    if (pages > (al->Size >> PAGE_SHIFT))
        pages = al->Size >> PAGE_SHIFT;
    if (pages == 0 || MmGetMdlByteOffset(src) != 0) {
        NmLog(A, L"Fail_HeapMapMdl", (ULONG)MmGetMdlByteOffset(src));
        return NULL;
    }
    if (pages < (al->Size >> PAGE_SHIFT))
        NmLog(A, L"HeapMapPartial", (ULONG)pages);     /* the rest faults if a stream names it */
    if ((SIZE_T)Arg->MapApertureSegment.MdlOffset + pages > ADDRESS_AND_SIZE_TO_SPAN_PAGES(
            MmGetMdlVirtualAddress(src), MmGetMdlByteCount(src))) {
        NmLog(A, L"Fail_HeapMapRange", (ULONG)pages);
        return NULL;
    }
    bytes = pages << PAGE_SHIFT;
    /* page aligned, so the new MDL has no byte offset and exactly `pages` frames */
    srcVa = (PUCHAR)PAGE_ALIGN(MmGetMdlVirtualAddress(src)) +
            ((SIZE_T)Arg->MapApertureSegment.MdlOffset << PAGE_SHIFT);
    mdl = IoAllocateMdl(srcVa, (ULONG)bytes, FALSE, FALSE, NULL);
    if (!mdl) {
        NmLog(A, L"Fail_HeapMapAlloc", (ULONG)pages);
        return NULL;
    }
    RtlCopyMemory(MmGetMdlPfnArray(mdl), MmGetMdlPfnArray(src) + Arg->MapApertureSegment.MdlOffset,
                  pages * sizeof(PFN_NUMBER));
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    *Pages = (ULONG)pages;
    return mdl;
}

/* The mapping itself: the kernel view, the cache maintenance, the IOMMU
 * entries and their TLB zap (iommu.c). Takes the MDL. PASSIVE_LEVEL. */
static VOID
NmHeapMapRun(
    _In_ NM_ADAPTER *A,
    _Inout_ NM_ALLOCATION *Al,
    _In_ PMDL Mdl,
    _In_ ULONG Pages
    )
{
    SIZE_T bytes = (SIZE_T)Pages << PAGE_SHIFT;
    PUCHAR va;
    NTSTATUS status;

    if (!A->Started) {
        NmMdlFree(Mdl);
        return;
    }
    if (Al->Mdl)
        NmHeapUnmap(A, Al);     /* mapped again without an unmap */
    va = (PUCHAR)MmMapLockedPagesSpecifyCache(Mdl, KernelMode, Al->Bo.Cached ? MmCached : MmWriteCombined, NULL, FALSE,
                                              NormalPagePriority | MdlMappingNoExecute);
    if (!va) {
        NmMdlFree(Mdl);
        InterlockedIncrement(&A->PageMapFails);
        NmLog(A, L"Fail_HeapMapView", Pages);
        return;
    }
    /* Whatever VidMm left in the CPU caches for these pages (it may have
     * zeroed them through a cached view) leaves now, before the NPU writes
     * under it: maintenance by VA reaches the lines whatever the view. */
    RknpuDcCleanInvalidate(va, bytes);

    NpuLockAcquire(A->Npu.BoLock);
    Al->Bo.Kva = va;
    Al->Bo.Mdl = Mdl;
    Al->Bo.Size = bytes;
    status = NpuMmuMapAtLocked(&A->Npu, Al->Iova, Al->Size, MmGetMdlPfnArray(Mdl), Pages, TRUE, &Al->Bo);
    if (NT_SUCCESS(status)) {
        Al->Mdl = Mdl;
        Al->MappedPages = Pages;
    } else {
        Al->Bo.Kva = NULL;
        Al->Bo.Mdl = NULL;
    }
    NpuLockRelease(A->Npu.BoLock);
    if (!NT_SUCCESS(status)) {
        MmUnmapLockedPages(va, Mdl);
        NmMdlFree(Mdl);
        InterlockedIncrement(&A->PageMapFails);
        NmLog(A, L"Fail_HeapMapIommu", (ULONG)status);
        return;
    }
    InterlockedIncrement(&A->Maps);
}

static VOID NmPageFlush(_In_ NM_ADAPTER *A);

static VOID
NmAllocFree(
    _In_ NM_ADAPTER *A,
    _In_ NM_ALLOCATION *Al
    )
{
    if (Al->Iova) {
        /* an operation recorded for it and not yet run runs now (VidMm
         * waits for the paging fence first, so there should be none) */
        NmPageFlush(A);
        if (Al->Mdl)
            NmHeapUnmap(A, Al);
        NpuLockAcquire(A->Npu.BoLock);
        NpuMmuReleaseLocked(&A->Npu, Al->Bo.Dom, Al->Iova, Al->Size, 0);
        NpuLockRelease(A->Npu.BoLock);
        NpuDomPut(&A->Npu, Al->Bo.Dom);
        InterlockedDecrement(&A->Heaps);
        InterlockedAdd(&A->HeapKib, -(LONG)(Al->Size >> 10));
    }
    ExFreePoolWithTag(Al, NM_TAG);
}

/*
 * VidMm allocations in the one aperture segment. RKNPU_MCDM_ALLOC_HEAP is
 * an NPU heap: its NPU address is reserved here, so the caller can build
 * streams before the heap is ever resident. Without the flag it is M0's
 * plain allocation, which the NPU never sees.
 */
NTSTATUS APIENTRY
NmCreateAllocation(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_CREATEALLOCATION *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NTSTATUS status = STATUS_SUCCESS;
    UINT i;

    for (i = 0; i < Arg->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *info = &Arg->pAllocationInfo[i];
        const rknpu_mcdm_alloc *in = (const rknpu_mcdm_alloc *)info->pPrivateDriverData;
        NM_ALLOCATION *al = NULL;
        BOOLEAN heap;

        info->hAllocation = NULL;
        if (in == NULL || info->PrivateDriverDataSize < sizeof(*in) || in->magic != RKNPU_MCDM_ALLOC_MAGIC ||
            (in->flags & ~(RKNPU_MCDM_ALLOC_HEAP | RKNPU_MCDM_ALLOC_CACHED)) ||
            in->flags == RKNPU_MCDM_ALLOC_CACHED || in->size == 0 ||
            in->size > ((in->flags & RKNPU_MCDM_ALLOC_HEAP) ? RKNPU_MCDM_HEAP_MAX : NM_SEGMENT_SIZE)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        heap = (in->flags & RKNPU_MCDM_ALLOC_HEAP) ? TRUE : FALSE;
        if (heap && (!a->Npu.Mmu.On || !a->Started)) {
            status = STATUS_NOT_SUPPORTED;      /* bypass mode (M6Iommu = 0): escapes only */
            break;
        }
        al = (NM_ALLOCATION *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*al), NM_TAG);
        if (al == NULL) {
            status = STATUS_NO_MEMORY;
            break;
        }
        al->Size = (SIZE_T)ROUND_TO_PAGES(in->size);
        al->Flags = in->flags;
        InitializeListHead(&al->Bo.Link);
        InitializeListHead(&al->Bo.HashLink);
        if (heap) {
            /* D3DKMTCreateAllocation: still in the process that asked */
            al->Bo.Dom = NpuDomGet(&a->Npu, PsGetCurrentProcess());
            if (al->Bo.Dom == NULL) {
                ExFreePoolWithTag(al, NM_TAG);
                status = STATUS_NO_MEMORY;
                break;
            }
            NpuLockAcquire(a->Npu.BoLock);
            status = NpuMmuReserveLocked(&a->Npu, al->Size, &al->Iova);
            NpuLockRelease(a->Npu.BoLock);
            if (!NT_SUCCESS(status)) {
                NpuDomPut(&a->Npu, al->Bo.Dom);
                ExFreePoolWithTag(al, NM_TAG);
                break;
            }
            al->Bo.Dma = al->Iova;
            al->Bo.Size = al->Size;
            al->Bo.Cached = (in->flags & RKNPU_MCDM_ALLOC_CACHED) != 0;
            InterlockedIncrement(&a->Heaps);
            InterlockedAdd(&a->HeapKib, (LONG)(al->Size >> 10));
        }
        info->hAllocation = al;
        info->Size = al->Size;
        info->Alignment = 0;
        info->PitchAlignedSize = 0;
        info->HintedBank.Value = 0;
        info->PreferredSegment.Value = 0;
        info->PreferredSegment.SegmentId0 = NM_SEGMENT_ID;
        info->SupportedReadSegmentSet = 1u << (NM_SEGMENT_ID - 1);
        info->SupportedWriteSegmentSet = 1u << (NM_SEGMENT_ID - 1);
        info->EvictionSegmentSet = 0;
        info->MaximumRenamingListLength = 0;
        info->pAllocationUsageHint = NULL;
        info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
        info->Flags.Value = 0;
        info->Flags.CpuVisible = TRUE;  /* not Cached: the segment is not coherent, so VidMm maps it
                                         * write-combined, as the kernel view is */
        /* unless the caller asked for it and does the maintenance: then both
         * views are cached (maliwddm memory.c MW_ALLOC_CACHED does the same
         * in its non-coherent aperture segment) */
        if (heap && al->Bo.Cached)
            info->Flags.Cached = TRUE;
    }
    if (!NT_SUCCESS(status)) {
        UINT j;

        for (j = 0; j < i; j++)
            if (Arg->pAllocationInfo[j].hAllocation)
                NmAllocFree(a, (NM_ALLOCATION *)Arg->pAllocationInfo[j].hAllocation);
        return status;
    }
    if (Arg->Flags.Resource && Arg->hResource == NULL)
        Arg->hResource = (HANDLE)hAdapter;
    return STATUS_SUCCESS;
}

/* VidMm has unmapped and idled it; the range and the record go. */
NTSTATUS APIENTRY
NmDestroyAllocation(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    UINT i;

    for (i = 0; i < Arg->NumAllocations; i++)
        if (Arg->pAllocationList[i] != NULL)
            NmAllocFree(a, (NM_ALLOCATION *)Arg->pAllocationList[i]);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmDescribeAllocation(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_DESCRIBEALLOCATION *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->Width = 0;
    Arg->Height = 0;
    Arg->Format = D3DDDIFMT_UNKNOWN;
    Arg->MultisampleMethod.NumSamples = 0;
    Arg->MultisampleMethod.NumQualityLevels = 0;
    Arg->RefreshRate.Numerator = 0;
    Arg->RefreshRate.Denominator = 0;
    return STATUS_SUCCESS;
}

/* No standard (GDI) allocations on a compute-only adapter: no private
 * data for one (Glass's AppleAneMcdm.c answers the same on 26100). */
NTSTATUS APIENTRY
NmGetStandardAllocationDriverData(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->AllocationPrivateDriverDataSize = 0;
    Arg->ResourcePrivateDriverDataSize = 0;
    return STATUS_SUCCESS;
}

/*
 * A D3DKMT allocation handle of the calling process, as our record:
 * DxgkCbAcquireHandleData (maliwddm memory.c MwAllocFromHandle:
 * GetHandleData returns NULL to a WDDM 2.x driver). The record stays until
 * NmAllocPut: without the reference another thread of the caller may destroy
 * the allocation while it is read.
 */
static NM_ALLOCATION *
NmAllocFromHandle(
    _In_ NM_ADAPTER *A,
    _In_ D3DKMT_HANDLE H,
    _Out_ DXGKARG_RELEASE_HANDLE *Release
    )
{
    DXGKARGCB_GETHANDLEDATA get = {0};

    *Release = NULL;
    if (A->Dxgk.DxgkCbAcquireHandleData == NULL || A->Dxgk.DxgkCbReleaseHandleData == NULL)
        return NULL;
    get.hObject = H;
    get.Type = DXGK_HANDLE_ALLOCATION;
    return (NM_ALLOCATION *)A->Dxgk.DxgkCbAcquireHandleData(&get, Release);
}

static VOID
NmAllocPut(
    _In_ NM_ADAPTER *A,
    _In_opt_ const NM_ALLOCATION *Al,
    _In_ DXGKARG_RELEASE_HANDLE Release
    )
{
    DXGKARGCB_RELEASEHANDLEDATA rel = {0};

    if (Al == NULL)
        return;
    rel.ReleaseHandle = Release;
    rel.Type = DXGK_HANDLE_ALLOCATION;
    A->Dxgk.DxgkCbReleaseHandleData(rel);
}

/* The first device to open a heap owns it for the address check: only its
 * streams may name the heap, and only its jobs write their status there. */
NTSTATUS APIENTRY
NmOpenAllocation(
    IN_CONST_HANDLE hDevice,
    const DXGKARG_OPENALLOCATION *Arg
    )
{
    NM_DEVICE *dev = (NM_DEVICE *)hDevice;
    NM_ADAPTER *a = dev->Adapter;
    UINT i;

    for (i = 0; i < Arg->NumAllocations; i++) {
        DXGKARG_RELEASE_HANDLE release;
        NM_ALLOCATION *al = NmAllocFromHandle(a, Arg->pOpenAllocation[i].hAllocation, &release);

        if (al != NULL) {
            NpuLockAcquire(a->Npu.BoLock);
            /* a heap is in its process's directory only: a device of
             * another process could name it and would fault */
            if (al->Device == NULL && (al->Iova == 0 || al->Bo.Dom == dev->Dom)) {
                al->Device = dev;
                al->Bo.Owner = (NPU_OWNER)dev;
                al->Opens = 0;
            }
            if (al->Device == dev)
                al->Opens++;
            NpuLockRelease(a->Npu.BoLock);
            NmAllocPut(a, al, release);
        }
        Arg->pOpenAllocation[i].hDeviceSpecificAllocation = al;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmCloseAllocation(
    IN_CONST_HANDLE hDevice,
    const DXGKARG_CLOSEALLOCATION *Arg
    )
{
    NM_DEVICE *dev = (NM_DEVICE *)hDevice;
    NM_ADAPTER *a = dev->Adapter;
    UINT i;

    /* A shared heap outlives its first device. The next device may get that
     * one's address, and must not own the heap by it. */
    for (i = 0; i < Arg->NumAllocations; i++) {
        NM_ALLOCATION *al = (NM_ALLOCATION *)Arg->pOpenHandleList[i];

        if (al == NULL)
            continue;
        NpuLockAcquire(a->Npu.BoLock);
        if (al->Device == dev && --al->Opens == 0) {
            al->Device = NULL;
            al->Bo.Owner = NULL;
        }
        NpuLockRelease(a->Npu.BoLock);
    }
    return STATUS_SUCCESS;
}

/* IOCTL_RKNPU_MCDM_ALLOC (escape.c): a heap's NPU address, for its owner. */
NTSTATUS
NmAllocInfo(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_ const rknpu_mcdm_alloc_in *In,
    _Out_ rknpu_mcdm_alloc_out *Out
    )
{
    DXGKARG_RELEASE_HANDLE release;
    NM_ALLOCATION *al;
    NTSTATUS status = STATUS_INVALID_HANDLE;

    RtlZeroMemory(Out, sizeof(*Out));
    if (In->reserved != 0)
        return STATUS_INVALID_PARAMETER;
    al = NmAllocFromHandle(A, (D3DKMT_HANDLE)In->allocation, &release);
    if (al != NULL && al->Device == Dev) {
        Out->npu_address = al->Iova;
        Out->flags = al->Flags;
        Out->size = al->Size;
        status = STATUS_SUCCESS;
    }
    NmAllocPut(A, al, release);
    return status;
}

/* The buffer of the device's that holds all of [Addr, Addr + Size), mapped,
 * or NULL. BoLock held. */
PNPU_BO
NmRangeBoLocked(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_ ULONG Addr,
    _In_ ULONG Size
    )
{
    PNPU_BO bo = NpuMmuOwnerLocked(&A->Npu, Addr);

    if (bo == NULL || bo->Owner != (NPU_OWNER)Dev || bo->Kva == NULL ||
        !rknpu_mcdm_range_in(Addr, Size, bo->Dma, bo->Size))
        return NULL;
    return bo;
}

/* IOCTL_RKNPU_MCDM_SYNC (escape.c): cache maintenance on a range of the
 * calling device's heaps. PASSIVE_LEVEL. */
NTSTATUS
NmRangeSync(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_ const rknpu_mcdm_sync_in *In,
    _Out_ rknpu_mcdm_sync_out *Out
    )
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG addr = In->npu_address, left = In->size, i;

    RtlZeroMemory(Out, sizeof(*Out));
    if (In->reserved != 0 || In->op > RKNPU_MCDM_SYNC_CHECK || left == 0 ||
        (In->op == RKNPU_MCDM_SYNC_CHECK && (left > RKNPU_MCDM_CHECK_MAX || (left & 3) || (addr & 3))))
        return STATUS_INVALID_PARAMETER;
    /* a piece at a time, so a large buffer does not keep a Render out */
    while (left && NT_SUCCESS(status)) {
        ULONG n = left < (1u << 20) ? left : (1u << 20);
        PNPU_BO bo;
        PUCHAR va;

        NpuLockAcquire(A->Npu.BoLock);
        bo = NmRangeBoLocked(A, Dev, addr, n);
        if (bo == NULL) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            va = (PUCHAR)bo->Kva + (addr - bo->Dma);
            if (In->op == RKNPU_MCDM_SYNC_CHECK) {
                for (i = 0; i < n; i += 4)
                    Out->sum += *(volatile ULONG *)(va + i);
            } else if (In->op == RKNPU_MCDM_SYNC_CLEAN) {
                RknpuDcClean(va, n);
            } else {
                RknpuDcCleanInvalidate(va, n);
            }
        }
        NpuLockRelease(A->Npu.BoLock);
        addr += n;
        left -= n;
    }
    return status;
}

/* --------------------------------------------------------------- paging */

/*
 * The paging node's work (nmpage.h). BuildPagingBuffer records each
 * operation on the ring; it runs here, in the order it was built, either
 * at once (PagingOnNode 0, or no DMA buffer to hand over) or when the
 * worker takes the packet that covers it. What runs is the mapping
 * (NmHeapMapRun) or the unmapping (NmHeapUnmap), cache maintenance and TLB
 * zaps included, timed one operation at a time. PageLock keeps one runner
 * at a time; the ring's indices are under PageRingLock. PASSIVE_LEVEL.
 */
static VOID
NmPageOpRun(
    _In_ NM_ADAPTER *A,
    _In_ const NM_PAGE_OP *Op
    )
{
    switch (Op->Op) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        NmHeapMapRun(A, Op->Al, Op->Mdl, Op->Pages);
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        if (Op->Al->Mdl != NULL) {
            NmHeapUnmap(A, Op->Al);
            InterlockedIncrement(&A->Unmaps);
        }
        break;
    default:
        break;
    }
}

static VOID
NmPageRun(
    _In_ NM_ADAPTER *A,
    _In_ ULONGLONG UpTo,
    _In_ BOOLEAN OnNode
    )
{
    NpuLockAcquire(A->PageLock);
    for (;;) {
        NM_PAGE_OP op;
        ULONGLONG seq;
        LARGE_INTEGER t0, t1;
        KIRQL irql;
        BOOLEAN more;

        KeAcquireSpinLock(&A->PageRingLock, &irql);
        seq = A->PageRing.Done + 1;
        more = seq <= UpTo && seq <= A->PageRing.Built;
        if (more)
            op = A->PageOps[nmp_ring_slot(seq)];
        KeReleaseSpinLock(&A->PageRingLock, irql);
        if (!more)
            break;
        t0 = KeQueryPerformanceCounter(NULL);
        NmPageOpRun(A, &op);
        t1 = KeQueryPerformanceCounter(NULL);
        KeAcquireSpinLock(&A->PageRingLock, &irql);
        A->PageRing.Done = seq;
        KeReleaseSpinLock(&A->PageRingLock, irql);
        if (OnNode) {
            InterlockedIncrement(&A->PageOpsNode);
            InterlockedAdd64(&A->PageWorkQpcNode, t1.QuadPart - t0.QuadPart);
        } else {
            InterlockedIncrement(&A->PageOpsSync);
            InterlockedAdd64(&A->PageWorkQpcSync, t1.QuadPart - t0.QuadPart);
        }
    }
    NpuLockRelease(A->PageLock);
}

/* Every operation recorded so far runs now, here. PASSIVE_LEVEL. */
static VOID
NmPageFlush(
    _In_ NM_ADAPTER *A
    )
{
    NmPageRun(A, ~0ull, FALSE);
}

static ULONGLONG
NmPageBuilt(
    _In_ NM_ADAPTER *A
    )
{
    ULONGLONG built;
    KIRQL irql;

    KeAcquireSpinLock(&A->PageRingLock, &irql);
    built = A->PageRing.Built;
    KeReleaseSpinLock(&A->PageRingLock, irql);
    return built;
}

/* An operation onto the ring: its number. A full ring (more operations
 * built than submitted packets have run) is emptied here first. */
static ULONGLONG
NmPageRecord(
    _In_ NM_ADAPTER *A,
    _In_ const NM_PAGE_OP *Op
    )
{
    for (;;) {
        ULONGLONG seq = 0;
        KIRQL irql;

        KeAcquireSpinLock(&A->PageRingLock, &irql);
        if (nmp_ring_room(&A->PageRing)) {
            seq = ++A->PageRing.Built;
            A->PageOps[nmp_ring_slot(seq)] = *Op;
        }
        KeReleaseSpinLock(&A->PageRingLock, irql);
        if (seq != 0)
            return seq;
        InterlockedIncrement(&A->PageRingFull);
        NmPageFlush(A);
    }
}

/*
 * dxgmms2 accepts only STATUS_SUCCESS or STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER
 * here (anything else is bugcheck 0x10E), and a DMA buffer handed over gets
 * an 8-byte marker so no paging submission is empty; with no room for it,
 * the new buffer is asked for before anything is done, so nothing is done
 * twice (maliwddm memory.c and wddm2x.c Mw2xPagingFill). A heap's map and
 * unmap are the only operations with work, with one aperture segment.
 *
 * With PagingOnNode 1 the operation is recorded and its number goes into
 * the private data, for SubmitCommand; it runs when the paging node's
 * packet does. It runs here, at once, without a DMA buffer to hand over
 * (nothing would be submitted for it) and with PagingOnNode 0, as before.
 * When the private data is full the buffer is submitted and a new one
 * asked for: a record left out would let the packet complete before its
 * operation ran.
 */
NTSTATUS APIENTRY
NmBuildPagingBuffer(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_BUILDPAGINGBUFFER *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    BOOLEAN dma = Arg->pDmaBuffer != NULL && Arg->DmaSize != 0;
    BOOLEAN onNode = a->PageAsync && dma;
    BOOLEAN work = FALSE;
    NM_PAGE_OP op;
    ULONGLONG seq = 0;

    if (dma && Arg->DmaSize < 8)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    if (onNode && Arg->pDmaBufferPrivateData != NULL && Arg->pDmaBufferPrivateData == a->PagePrivEnd &&
        Arg->DmaBufferPrivateDataSize < sizeof(nmp_rec))
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    RtlZeroMemory(&op, sizeof(op));
    switch (Arg->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
        op.Mdl = NmHeapMapPrepare(a, Arg, &op.Pages);
        if (op.Mdl != NULL) {
            op.Op = DXGK_OPERATION_MAP_APERTURE_SEGMENT;
            op.Al = (NM_ALLOCATION *)Arg->MapApertureSegment.hAllocation;
            work = TRUE;
        }
        break;
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        op.Al = (NM_ALLOCATION *)Arg->UnmapApertureSegment.hAllocation;
        if (op.Al != NULL && op.Al->Iova != 0) {
            op.Op = DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;
            work = TRUE;
        }
        break;
    default:
        break;
    }
    if (work)
        seq = NmPageRecord(a, &op);
    if (!onNode) {
        if (seq != 0)
            NmPageRun(a, seq, FALSE);
    } else if (nmp_rec_put(&Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize, (unsigned int)Arg->Operation,
                           seq != 0 ? seq : NmPageBuilt(a))) {
        /* an operation with no work says how far the ring was: its packet
         * then completes after what was built before it */
        Arg->DmaBufferPrivateDataSize -= (UINT)sizeof(nmp_rec);
        a->PagePrivEnd = Arg->pDmaBufferPrivateData;
    }
    if (!dma)
        return STATUS_SUCCESS;
    *(ULONG64 *)Arg->pDmaBuffer = NM_DMA_MARKER | (seq << 32);
    Arg->pDmaBuffer = (PUCHAR)Arg->pDmaBuffer + 8;
    Arg->DmaSize -= 8;
    return STATUS_SUCCESS;
}

/* ---- the paging node's queue and its worker (nmpage.h) ---- */

typedef struct _NM_PAGE_SYNC {
    NM_ADAPTER *A;
    ULONG Fence;
    ULONG Epoch;
    ULONGLONG UpTo;
    BOOLEAN Adapter;
    LONG Got;               /* out */
    nmp_pkt Pkt;            /* out */
} NM_PAGE_SYNC;

/* dxgkrnl's interrupt lock held (NmSync) for all of these. */
static VOID
NmPageNotify(
    _In_ NM_ADAPTER *A,
    _In_reads_(Count) const NM_NOTE *Notes,
    _In_ ULONG Count
    )
{
    if (Count == 0)
        return;
    NmNotify(A, Notes, Count);
    InterlockedExchange(&A->LastFence[NM_NODE_PAGING], (LONG)A->PageQ.LastCompleted);
    A->Dxgk.DxgkCbQueueDpc(A->Dxgk.DeviceHandle);
}

static BOOLEAN
NmSyncPagePush(
    _In_ PVOID Context
    )
{
    NM_PAGE_SYNC *p = (NM_PAGE_SYNC *)Context;

    p->Got = nmp_push(&p->A->PageQ, p->Fence, p->UpTo) == 0;
    return TRUE;
}

static BOOLEAN
NmSyncPageTake(
    _In_ PVOID Context
    )
{
    NM_PAGE_SYNC *p = (NM_PAGE_SYNC *)Context;
    unsigned int epoch = 0;

    p->Got = nmp_take(&p->A->PageQ, &p->Pkt, &epoch);
    p->Epoch = epoch;
    return TRUE;
}

static BOOLEAN
NmSyncPageDone(
    _In_ PVOID Context
    )
{
    NM_PAGE_SYNC *p = (NM_PAGE_SYNC *)Context;
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;

    p->Got = nmp_done(&p->A->PageQ, p->Epoch, notes, &count);
    NmPageNotify(p->A, notes, count);
    return TRUE;
}

static BOOLEAN
NmSyncPagePreempt(
    _In_ PVOID Context
    )
{
    NM_PAGE_SYNC *p = (NM_PAGE_SYNC *)Context;
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;

    InterlockedIncrement(&p->A->PagingPreempts);
    nmp_preempt(&p->A->PageQ, p->Fence, notes, &count);
    NmPageNotify(p->A, notes, count);
    return TRUE;
}

static BOOLEAN
NmSyncPageAbort(
    _In_ PVOID Context
    )
{
    NM_PAGE_SYNC *p = (NM_PAGE_SYNC *)Context;

    p->Fence = nmp_abort(&p->A->PageQ, p->Adapter);
    InterlockedExchange(&p->A->LastFence[NM_NODE_PAGING], (LONG)p->A->PageQ.LastCompleted);
    return TRUE;
}

static BOOLEAN
NmSyncPageResetDone(
    _In_ PVOID Context
    )
{
    NM_PAGE_SYNC *p = (NM_PAGE_SYNC *)Context;

    nmp_reset_done(&p->A->PageQ);
    return TRUE;
}

static KSTART_ROUTINE NmPageWorker;

/*
 * The worker: packets in order, each one's operations run, then
 * DMA_COMPLETED. From take to completion is the node's busy time as the
 * driver sees it; dxgkrnl's running time for the node should match it.
 */
static VOID
NmPageWorker(
    _In_ PVOID Context
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;

    for (;;) {
        (VOID)KeWaitForSingleObject(&a->PageWake, Executive, KernelMode, FALSE, NULL);
        if (a->PageStop)
            break;
        for (;;) {
            NM_PAGE_SYNC p;
            LARGE_INTEGER t0, t1;
            ULONG us;

            RtlZeroMemory(&p, sizeof(p));
            p.A = a;
            (VOID)NmSync(a, NmSyncPageTake, &p);
            if (!p.Got || a->PageStop)
                break;
            t0 = KeQueryPerformanceCounter(NULL);
            NmPageRun(a, p.Pkt.UpTo, TRUE);
            t1 = KeQueryPerformanceCounter(NULL);
            (VOID)NmSync(a, NmSyncPageDone, &p);
            InterlockedAdd64(&a->PageBusyQpc, t1.QuadPart - t0.QuadPart);
            us = a->Npu.QpcFreq.QuadPart ? (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / a->Npu.QpcFreq.QuadPart) : 0;
            if ((LONG)us > a->PageMaxUs)
                InterlockedExchange(&a->PageMaxUs, (LONG)us);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* From NmAddDevice. */
NTSTATUS
NmPageInit(
    _In_ NM_ADAPTER *A
    )
{
    nmp_init(&A->PageQ, NM_NODE_PAGING);
    KeInitializeSpinLock(&A->PageRingLock);
    KeInitializeEvent(&A->PageWake, SynchronizationEvent, FALSE);
    return NpuMcdmLockCreate(&A->PageLock);
}

/* From NmStartDevice: the worker, if PagingOnNode. Without it the paging
 * node works as with PagingOnNode 0. */
VOID
NmPageStart(
    _In_ NM_ADAPTER *A
    )
{
    HANDLE h;
    PVOID thread = NULL;
    NTSTATUS status;

    A->PageAsync = FALSE;
    if (!A->PagingOnNode || A->PageThread != NULL)
        return;
    A->PageStop = 0;
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, NmPageWorker, A);
    if (!NT_SUCCESS(status)) {
        NmLog(A, L"Fail_PageWorker", (ULONG)status);
        return;
    }
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &thread, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(status)) {
        /* it cannot be waited for: it ends now */
        InterlockedExchange(&A->PageStop, 1);
        KeSetEvent(&A->PageWake, IO_NO_INCREMENT, FALSE);
        NmLog(A, L"Fail_PageWorkerRef", (ULONG)status);
        return;
    }
    A->PageThread = (PKTHREAD)thread;
    A->PageAsync = TRUE;
    NmLog(A, L"PageWorker", 1);
}

/* From NmStopDevice, while the hardware is still there: the worker ends,
 * and what was recorded runs. */
VOID
NmPageStop(
    _In_ NM_ADAPTER *A
    )
{
    A->PageAsync = FALSE;
    if (A->PageThread != NULL) {
        InterlockedExchange(&A->PageStop, 1);
        KeSetEvent(&A->PageWake, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(A->PageThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(A->PageThread);
        A->PageThread = NULL;
    }
    if (A->PageLock != NULL)
        NmPageFlush(A);
}

/* A reset of the paging node (engine or adapter): the running packet is
 * the aborted one, every operation recorded runs before the node takes
 * packets again. PASSIVE_LEVEL. */
static ULONG
NmPageReset(
    _In_ NM_ADAPTER *A,
    _In_ BOOLEAN Adapter
    )
{
    NM_PAGE_SYNC p;

    RtlZeroMemory(&p, sizeof(p));
    p.A = A;
    p.Adapter = Adapter;
    (VOID)NmSync(A, NmSyncPageAbort, &p);
    NmPageFlush(A);
    (VOID)NmSync(A, NmSyncPageResetDone, &p);
    KeSetEvent(&A->PageWake, IO_NO_INCREMENT, FALSE);
    return p.Fence;
}

/* ------------------------------------------------------- building a job */

/* One patch location per allocation: WDDM 1.x VidMm learnt from it what
 * to make resident (maliwddm command.c PatchEveryAllocation); at 2.x the
 * caller's MakeResident does that, and nothing here needs patching. */
static VOID
NmPatchEveryAllocation(
    _In_ UINT Allocations,
    _Inout_ D3DDDI_PATCHLOCATIONLIST **Out,
    _In_ UINT OutSize
    )
{
    UINT i;

    for (i = 0; i < Allocations && i < OutSize; i++) {
        RtlZeroMemory(*Out, sizeof(**Out));
        (*Out)->AllocationIndex = i;
        (*Out)->SlotId = i;
        (*Out)++;
    }
}

static VOID
NmMarkDmaBuffer(
    _Inout_ DXGKARG_RENDER *Arg
    )
{
    *(ULONG *)Arg->pDmaBuffer = NM_DMA_MARKER;
    Arg->pDmaBuffer = (PUCHAR)Arg->pDmaBuffer + sizeof(ULONG);
}

/* A core reset owed since a job faulted (FaultReport 0), or since an escaped
 * job failed or was cut off and nobody waited for it (m3.c Unclean), done
 * while the core is idle, before the next job's streams are checked. The
 * queue starts nothing meanwhile (Resetting). PASSIVE_LEVEL. */
VOID
NmNodeResetIfOwed(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    NM_NODE *q = &A->Node[N];
    CORE_STATE *core = &A->Npu.Core[N];
    BOOLEAN idle;

    if (!q->S.NeedReset && !core->Unclean)
        return;
    NpuIntLock(core);
    idle = (q->S.NeedReset || core->Unclean) && !q->S.Running && q->S.Count == 0 && !q->S.Resetting && q->EscapeSubmitting == 0 &&
           !core->Job.InFlight && !core->Job.CompletePending;
    if (idle)
        q->S.Resetting = 1;
    NpuIntUnlock(core);
    if (idle) {
        (VOID)NmNodeReset(A, N);
        NmNodeResetDone(A, N);
    }
}

/*
 * One job: the command buffer holds an rknpu_mcdm_job. Its streams are
 * copied into a free slot of the context and checked there under the
 * owner's address rules (m3.c NpuMcdmCopyStreamsLocked); its status must
 * go to a heap of this DMA buffer's allocation list, which VidMm keeps
 * mapped until the job completes. A refusal is the escaped SUBMIT's
 * NTSTATUS: STATUS_ACCESS_VIOLATION for a stream that broke the rules,
 * STATUS_INVALID_PARAMETER for one outside the device's mapped heaps.
 * Called in the caller's thread, PASSIVE_LEVEL.
 */
NTSTATUS APIENTRY
NmRender(
    IN_CONST_HANDLE hContext,
    DXGKARG_RENDER *Arg
    )
{
    NM_CONTEXT *ctx = (NM_CONTEXT *)hContext;
    NM_DEVICE *dev = ctx->Device;
    NM_ADAPTER *a = dev->Adapter;
    NM_DMA_PRIV rec;
    NM_ALLOCATION *sal = NULL;
    rknpu_mcdm_job job;
    rknpu_mcdm_sync_list sync;
    NM_INVAL inval[RKNPU_MCDM_INVALS_MAX];
    ULONG len, slot = 0, gen = 0, key = RKNPU_RC_CBUF_ANY, soff = 0, chain, i;
    NM_NODE *q;
    NTSTATUS status;
    LONGLONG t0 = KeQueryPerformanceCounter(NULL).QuadPart, t1;
    int why;

    if (Arg->pDmaBuffer == NULL || Arg->DmaSize < sizeof(ULONG))
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    /* dxgkrnl hands the private data out again as it was left
     * (maliwddm command.c MwRender): no job unless this render makes one */
    nm_priv_clear(Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize);
    if (ctx->Node >= NM_CORE_NODES || Arg->CommandLength == 0) {
        if (ctx->Node < NM_CORE_NODES)
            InterlockedIncrement(&a->Node[ctx->Node].EmptyRenders);
        NmMarkDmaBuffer(Arg);
        return STATUS_SUCCESS;
    }
    if (Arg->pDmaBufferPrivateData == NULL || Arg->DmaBufferPrivateDataSize < sizeof(NM_DMA_PRIV))
        return STATUS_INVALID_PARAMETER;
    q = &a->Node[ctx->Node];

    if (Arg->CommandLength == sizeof(rknpu_mcdm_acct)) {
        rknpu_mcdm_acct acct;
        NM_DMA_PRIV *rec0 = (NM_DMA_PRIV *)Arg->pDmaBufferPrivateData;

        /* an accounting packet (trio.c): no job is this short */
        __try {
            RtlCopyMemory(&acct, Arg->pCommand, sizeof(acct));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return STATUS_INVALID_USER_BUFFER;
        }
        if (acct.magic != RKNPU_MCDM_ACCT_MAGIC || acct.version != RKNPU_MCDM_TRIO_VERSION ||
            acct.core != ctx->Node || acct.reserved != 0)
            return STATUS_INVALID_PARAMETER;
        if (!dev->Admitted)
            return STATUS_ACCESS_DENIED;
        status = NmAcctRender(a, ctx->Node);
        if (!NT_SUCCESS(status))
            return status;
        RtlZeroMemory(rec0, sizeof(*rec0));
        rec0->Magic = NM_DMA_ACCT_MAGIC;
        rec0->Ctx = ctx;
        Arg->pDmaBufferPrivateData = rec0 + 1;
        NmMarkDmaBuffer(Arg);
        return STATUS_SUCCESS;
    }

    /* pCommand is the caller's buffer, mapped in its process */
    len = Arg->CommandLength < sizeof(job) ? Arg->CommandLength : (ULONG)sizeof(job);
    RtlZeroMemory(&job, sizeof(job));
    __try {
        RtlCopyMemory(&job, Arg->pCommand, len);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InterlockedIncrement(&q->Refused);
        return STATUS_INVALID_USER_BUFFER;
    }
    why = rknpu_mcdm_job_check(&job, Arg->CommandLength, ctx->Node, NM_CORE_NODES, NM_SLOT_BYTES);
    if (why != RKNPU_MCDM_JOB_OK) {
        InterlockedIncrement(&q->Refused);
        NmLog(a, L"RenderRefused", (ULONG)why);
        return STATUS_INVALID_PARAMETER;
    }
    sync.cleans = sync.invals = 0;
    if (job.flags & RKNPU_MCDM_JOB_SYNC) {
        /* the list follows the job's tasks; read once, checked as copied */
        ULONG at = rknpu_mcdm_job_bytes(job.task_count), have = Arg->CommandLength - at;

        if (have > sizeof(sync))
            have = (ULONG)sizeof(sync);
        RtlZeroMemory(&sync, sizeof(sync));
        __try {
            RtlCopyMemory(&sync, (const UCHAR *)Arg->pCommand + at, have);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            InterlockedIncrement(&q->Refused);
            return STATUS_INVALID_USER_BUFFER;
        }
        if (!rknpu_mcdm_sync_ok(&sync, have)) {
            InterlockedIncrement(&q->Refused);
            NmLog(a, L"RenderRefusedSync", sync.cleans << 16 | (sync.invals & 0xFFFF));
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (!dev->Admitted) {
        InterlockedIncrement(&q->Refused);
        return STATUS_ACCESS_DENIED;
    }
    if (!a->Started || !a->Npu.InterruptsConnected || !NpuSafeToReadFast(&a->Npu))
        return STATUS_DEVICE_NOT_READY;
    /* the heaps are IOMMU mappings; RK3576's shared CBUF needs SUBMIT's
     * wait for the other core, which this path does not have */
    if (!a->Npu.Mmu.On || a->Npu.Soc->Rules->shared_cbuf)
        return STATUS_NOT_SUPPORTED;

    /* a job comes: dxgkrnl need not wait for a packet that only counts */
    if (q->S.Acct)
        NmAcctEnd(a, ctx->Node, NULL);
    NmNodeResetIfOwed(a, ctx->Node);
    status = NmCtxRingEnsure(a, ctx);
    if (!NT_SUCCESS(status))
        return status;
    status = NmCtxSlotTake(ctx, &slot, &gen);
    if (!NT_SUCCESS(status))
        return status;

    chain = a->ChainOn ? rknpu_mcdm_job_chain(&job) : 1;
    NpuLockAcquire(a->Npu.BoLock);
    /* paging on with the driver's table; after a reset this turns it on again */
    status = NpuMmuEnsureLocked(&a->Npu, ctx->Node);
    if (NT_SUCCESS(status))
        status = NpuMcdmCopyStreamsLocked(&a->Npu, (NPU_OWNER)dev, ctx->Node, job.tasks, job.task_count,
                                          ctx->Ring + (SIZE_T)slot * NM_SLOT_BYTES,
                                          ctx->RingDma + slot * NM_SLOT_BYTES, NM_SLOT_BYTES, ctx->Shadow, &key, &chain);
    if (NT_SUCCESS(status)) {
        /* The status heap: the device's, mapped, and in this DMA buffer's
         * list. The chunk table may name a CREATE_BO buffer too, so the
         * record is only taken for a heap once the list has it. */
        PNPU_BO bo = NpuMmuOwnerLocked(&a->Npu, job.status_addr);

        status = STATUS_INVALID_PARAMETER;
        if (bo != NULL && bo->Owner == (NPU_OWNER)dev && job.status_addr >= bo->Dma &&
            (ULONGLONG)job.status_addr + sizeof(rknpu_mcdm_status) <= (ULONGLONG)bo->Dma + bo->Size) {
            NM_ALLOCATION *cand = CONTAINING_RECORD(bo, NM_ALLOCATION, Bo);

            for (i = 0; i < Arg->AllocationListSize; i++)
                if (Arg->pAllocationList[i].hDeviceSpecificAllocation == (HANDLE)cand) {
                    sal = cand;
                    soff = job.status_addr - bo->Dma;
                    status = STATUS_SUCCESS;
                    break;
                }
        }
    }
    /* cached heaps: the job's inputs to memory now, and where its outputs
     * are for the end. An output's heap must be in the list, as the status's
     * is: its view then stands until the job has ended. */
    for (i = 0; NT_SUCCESS(status) && i < sync.cleans + sync.invals; i++) {
        PNPU_BO bo = NmRangeBoLocked(a, dev, sync.r[i].npu_address, sync.r[i].size);
        ULONG off, k;

        if (bo == NULL) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        off = sync.r[i].npu_address - bo->Dma;
        if (i < sync.cleans) {
            RknpuDcClean((PUCHAR)bo->Kva + off, sync.r[i].size);
            continue;
        }
        for (k = 0; k < Arg->AllocationListSize; k++)
            if (Arg->pAllocationList[k].hDeviceSpecificAllocation ==
                (HANDLE)CONTAINING_RECORD(bo, NM_ALLOCATION, Bo))
                break;
        if (k == Arg->AllocationListSize) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        inval[i - sync.cleans].Alloc = CONTAINING_RECORD(bo, NM_ALLOCATION, Bo);
        inval[i - sync.cleans].Off = off;
        inval[i - sync.cleans].Size = sync.r[i].size;
    }
    NpuLockRelease(a->Npu.BoLock);
    if (!NT_SUCCESS(status)) {
        (VOID)NmCtxSlotFree(ctx, slot, gen);
        InterlockedIncrement(&q->Refused);
        return status;
    }

    RtlZeroMemory(&rec, FIELD_OFFSET(NM_DMA_PRIV, Tasks));
    rec.Magic = NM_DMA_PRIV_MAGIC;
    rec.Node = ctx->Node;
    rec.TaskCount = job.task_count;
    rec.Slot = slot;
    rec.SlotGen = gen;
    rec.CbufKey = key;
    rec.Chain = chain;
    rec.StatusOff = soff;
    rec.Seq = job.seq;
    rec.Ctx = ctx;
    rec.StatusAlloc = sal;
    rec.Invals = sync.invals;
    RtlCopyMemory(rec.Inval, inval, sync.invals * sizeof(inval[0]));
    RtlCopyMemory(rec.Tasks, job.tasks, job.task_count * sizeof(rknpu_task));
    /* M3: the render's own time and its end, for the job's status
     * (render_us, sched_us): where a job's time goes before it runs */
    t1 = KeQueryPerformanceCounter(NULL).QuadPart;
    rec.RenderQpc = t1;
    rec.RenderUs = NmQpcToUs(a, t1 - t0);
    /* the record at the cursor, and the cursor past it: what dxgkrnl
     * hands SubmitCommand is the extent the render advanced (nmpriv.h) */
    (VOID)nm_priv_put(&Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize, &rec);
    if (a->PatchList)
        NmPatchEveryAllocation(Arg->AllocationListSize, &Arg->pPatchLocationListOut, Arg->PatchLocationListOutSize);
    NmMarkDmaBuffer(Arg);
    InterlockedIncrement(&q->Renders);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmPatch(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_PATCH *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;      /* no addresses in our DMA buffers: the heaps' are fixed */
}

/* --------------------------------------------------------- the queues */

ULONG
NmQpcToUs(
    _In_ NM_ADAPTER *A,
    _In_ LONGLONG Ticks
    )
{
    if (Ticks <= 0 || A->Npu.QpcFreq.QuadPart == 0)
        return 0;
    return (ULONG)(Ticks * 1000000 / A->Npu.QpcFreq.QuadPart);
}

/*
 * The finished job's status into the caller's heap: everything, then seq,
 * so a reader that sees its seq sees the rest (rknpu_mcdm.h). The heap is
 * in the job's allocation list, so VidMm has it mapped until dxgkrnl hears
 * of the completion, which comes after this. Any IRQL.
 */
VOID
NmWriteStatus(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N,
    _In_ const NM_QJOB *Qj,
    _In_ const CORE_JOB *J
    )
{
    rknpu_mcdm_status s;
    ULONG i;

    if (Qj->StatusKva == NULL)
        return;
    /* cached outputs: no line of them outlives the job, so what the caller
     * reads once it sees the status is what the NPU wrote (a speculative
     * read may have brought lines back while it ran, so not before) */
    for (i = 0; i < Qj->Invals; i++)
        RknpuDcCleanInvalidate(Qj->InvalKva[i], Qj->InvalSize[i]);
    RtlZeroMemory(&s, sizeof(s));
    s.seq = Qj->Seq;
    s.result = J->Result;
    s.core = N;
    s.raw_status = J->RawStatus;
    s.task_status = J->TaskStatus;
    s.tasks_done = J->TasksDone;
    s.task_count = J->TaskCount;
    s.isr_count = J->IsrCount;
    s.hw_us = NmQpcToUs(A, J->T1.QuadPart - J->T0.QuadPart);
    s.fault_addr = J->FaultAddr;
    s.fault_status = J->FaultStatus;
    s.fence = Qj->Fence;
    s.queue_us = NmQpcToUs(A, Qj->StartQpc - Qj->SubmitQpc);
    s.render_us = Qj->RenderUs;
    s.sched_us = Qj->RenderQpc ? NmQpcToUs(A, Qj->SubmitQpc - Qj->RenderQpc) : 0;
    NpuDevCopy(Qj->StatusKva + 8, (const UCHAR *)&s + 8, sizeof(s) - 8, FALSE);
    KeMemoryBarrier();
    *(volatile ULONG64 *)Qj->StatusKva = s.seq;
    /* out to memory even if Windows gave the view another cache type than
     * the write-combined one asked for (a no-op otherwise); ends with DSB */
    RknpuDcClean(Qj->StatusKva, sizeof(s));
}

/* ---- the queue's way back into the driver (nmqueue.h nmq_ops) ---- */

/* An escaped SUBMIT holds the core, or is about to start it; or an escape
 * waits on or resets it (m3.c NpuCoreHold). */
static int
NmQCoreBusy(
    void *Drv,
    unsigned int N
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Drv;
    CORE_STATE *core = &a->Npu.Core[N];

    return a->Node[N].EscapeSubmitting != 0 || core->Hold != 0 || core->Job.InFlight || core->Job.CompletePending;
}

static int
NmQStart(
    void *Drv,
    unsigned int N,
    nmq_job *H
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Drv;

    H->StartQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    a->Node[N].ProgressQpc = H->StartQpc;
    a->Node[N].ProgressTasks = 0;
    if (NpuMcdmJobStartLocked(&a->Npu, N, H->Tasks, H->TaskCount, (NPU_OWNER)((NM_CONTEXT *)H->Ctx)->Device,
                              H->CbufKey, H->Chain, (ULONGLONG)InterlockedIncrement64(&a->DxgSeq), H->SubmitQpc))
        return 1;
    /* the core's IOMMU is off: the job fails here (nmqueue.h) */
    NmWriteStatus(a, N, H, &a->Npu.Core[N].Job);
    return 0;
}

static void
NmQSlotFree(
    void *Drv,
    void *Ctx,
    unsigned int Slot,
    unsigned int Gen
    )
{
    UNREFERENCED_PARAMETER(Drv);
    (VOID)NmCtxSlotFree((NM_CONTEXT *)Ctx, Slot, Gen);
}

/* From NmAddDevice, before dxgkrnl can call anything. */
VOID
NmQueueInit(
    _In_ NM_ADAPTER *A
    )
{
    ULONG n;

    A->QOps.Drv = A;
    A->QOps.CoreBusy = NmQCoreBusy;
    A->QOps.Start = NmQStart;
    A->QOps.SlotFree = NmQSlotFree;
    for (n = 0; n < NM_CORE_NODES; n++)
        nmq_init(&A->Node[n].S, n);
}

/* What a failed job tells dxgkrnl with DMA_FAULTED (FaultReport 1). */
static NTSTATUS
NmFaultStatus(
    _In_ const CORE_JOB *J
    )
{
    switch (J->Result) {
    case RKNPU_JOB_MMU_FAULT:
        return STATUS_ACCESS_VIOLATION;
    case RKNPU_JOB_DMA_ERROR:
        return STATUS_DEVICE_DATA_ERROR;
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

/*
 * From the ISR, the core's interrupt lock held, after the core's own
 * interrupt work (hw.c NpuIsrCore): the running job of core N's queue, if
 * it has ended, is written back and completed (or, failed with
 * FaultReport 1, held and reported), and the next one started. Returns how
 * many notes there are for NmNotify, once the lock is dropped.
 */
ULONG
NmNodeIsrLocked(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N,
    _Out_writes_(NM_NOTES_MAX) NM_NOTE *Notes
    )
{
    NM_NODE *q = &A->Node[N];
    CORE_STATE *core = &A->Npu.Core[N];
    CORE_JOB *j = &core->Job;
    unsigned int count = 0;

    /* a task finished (NpuIsrCore started the next): progress, for
     * NmQueryEngineStatus */
    if (q->S.Running && j->TasksDone != q->ProgressTasks) {
        q->ProgressTasks = j->TasksDone;
        q->ProgressQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    }
    /* a trio job has ended (trio.c): its status, and the core is free */
    if (q->Trio.Active && !j->InFlight && j->CompletePending)
        NmTrioEndLocked(A, N, TRUE);
    /* an escaped job failed (nmqueue.h ResetFirst says why this matters):
     * the reset thread does what its WAIT would, which may never come */
    if (q->S.ResetFirst && !q->S.Running && !j->InFlight && j->CompletePending && !j->FaultReset &&
        (j->Result == RKNPU_JOB_MMU_FAULT || j->Result == RKNPU_JOB_DMA_ERROR)) {
        j->FaultReset = TRUE;
        q->S.NeedReset = 1;
        q->S.Resetting = 1;
    }
    if (q->S.Running && !q->S.FaultHeld && !j->InFlight && j->CompletePending) {
        NmWriteStatus(A, N, nmq_head(&q->S), j);
        j->CompletePending = FALSE;     /* ours: the escape's DPC work does not apply */
        j->T2 = KeQueryPerformanceCounter(NULL);
        NpuPerfJobDoneLocked(&A->Npu, N);
        InterlockedIncrement(&core->JobsCompleted);
        nmq_complete(&q->S, j->Result == RKNPU_JOB_DONE, A->FaultReport != 0, (int)NmFaultStatus(j), &A->QOps,
                     Notes, &count);
        return count;
    }
    nmq_advance(&q->S, &A->QOps, Notes, &count);
    return count;
}

/* The notes to dxgkrnl: in the ISR, or inside NmSync. */
VOID
NmNotify(
    _In_ NM_ADAPTER *A,
    _In_reads_(Count) const NM_NOTE *Notes,
    _In_ ULONG Count
    )
{
    ULONG i;

    for (i = 0; i < Count; i++) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n;

        RtlZeroMemory(&n, sizeof(n));
        switch (Notes[i].Type) {
        case NMQ_NOTE_COMPLETED:
            n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
            n.DmaCompleted.SubmissionFenceId = Notes[i].Fence;
            n.DmaCompleted.NodeOrdinal = Notes[i].Node;
            n.DmaCompleted.EngineOrdinal = 0;
            break;
        case NMQ_NOTE_PREEMPTED:
            n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
            n.DmaPreempted.PreemptionFenceId = Notes[i].Fence;
            n.DmaPreempted.LastCompletedFenceId = Notes[i].LastCompleted;
            n.DmaPreempted.NodeOrdinal = Notes[i].Node;
            n.DmaPreempted.EngineOrdinal = 0;
            break;
        case NMQ_NOTE_FAULTED:
            n.InterruptType = DXGK_INTERRUPT_DMA_FAULTED;
            n.DmaFaulted.FaultedFenceId = Notes[i].Fence;
            n.DmaFaulted.Status = (NTSTATUS)Notes[i].Status;
            n.DmaFaulted.NodeOrdinal = Notes[i].Node;
            n.DmaFaulted.EngineOrdinal = 0;
            break;
        default:
            continue;
        }
        A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
    }
}

typedef struct _NM_KICK {
    NM_ADAPTER *A;
    ULONG Node;
} NM_KICK;

static BOOLEAN
NmSyncKick(
    _In_ PVOID Context
    )
{
    NM_KICK *k = (NM_KICK *)Context;
    CORE_STATE *core = &k->A->Npu.Core[k->Node];
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;

    NpuIntLock(core);
    nmq_advance(&k->A->Node[k->Node].S, &k->A->QOps, notes, &count);
    NpuIntUnlock(core);
    if (count) {
        NmNotify(k->A, notes, count);
        k->A->Dxgk.DxgkCbQueueDpc(k->A->Dxgk.DeviceHandle);
    }
    return TRUE;
}

/*
 * Start what waits on core N's queue now that the core may be free (an
 * escaped job ended, an escaped SUBMIT gave up). The unlocked look first
 * only saves the interrupt lock when nothing waits. IRQL <= DISPATCH_LEVEL.
 */
VOID
NmNodeKick(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    NM_KICK k;

    if (N >= NM_CORE_NODES || A->Node[N].S.Running || A->Node[N].S.Count == 0)
        return;
    k.A = A;
    k.Node = N;
    (VOID)NmSync(A, NmSyncKick, &k);
}

/* m3.c NpuCoreRelease */
VOID
NpuMcdmCoreKick(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ ULONG N
    )
{
    NmNodeKick((NM_ADAPTER *)Ctx->Adapter, N);
}

typedef struct _NM_DONE {
    NM_ADAPTER *A;
    UINT Node;
    UINT Fence;
} NM_DONE;

/* The paging node with PagingOnNode 0: done at once. dxgkrnl's interrupt lock held (NmSync). */
static BOOLEAN
NmSyncDone(
    _In_ PVOID Context
    )
{
    NM_DONE *d = (NM_DONE *)Context;
    NM_NOTE note;

    RtlZeroMemory(&note, sizeof(note));
    note.Type = NMQ_NOTE_COMPLETED;
    note.Node = d->Node;
    note.Fence = d->Fence;
    NmNotify(d->A, &note, 1);
    InterlockedExchange(&d->A->LastFence[d->Node], (LONG)d->Fence);
    d->A->Dxgk.DxgkCbQueueDpc(d->A->Dxgk.DeviceHandle);
    return TRUE;
}

typedef struct _NM_QSUBMIT {
    NM_ADAPTER *A;
    ULONG Node;
    const NM_QJOB *Job;
    NTSTATUS Status;
} NM_QSUBMIT;

/* A submission onto core Node's queue. dxgkrnl's interrupt lock held. */
static BOOLEAN
NmSyncQueue(
    _In_ PVOID Context
    )
{
    NM_QSUBMIT *s = (NM_QSUBMIT *)Context;
    CORE_STATE *core = &s->A->Npu.Core[s->Node];
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;

    NpuIntLock(core);
    NmAcctEndLocked(s->A, s->Node, TRUE, notes, &count);
    s->Status = nmq_push(&s->A->Node[s->Node].S, s->Job, &s->A->QOps, notes, &count) == 0 ?
                STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    NpuIntUnlock(core);
    if (count) {
        NmNotify(s->A, notes, count);
        s->A->Dxgk.DxgkCbQueueDpc(s->A->Dxgk.DeviceHandle);
    }
    return TRUE;
}

/*
 * A job goes on its core's queue; a submission with no job on a core node
 * goes there too, as an empty entry, so the node's fences complete in
 * order. The paging node's packet waits for its paging work (nmpage.h), or
 * with PagingOnNode 0 completes at once (M0). A buffer dxgkrnl
 * resubmits after a preemption or a reset comes here again with a new
 * fence and the same record, slot and generation. DISPATCH_LEVEL.
 */
NTSTATUS APIENTRY
NmSubmitCommand(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_SUBMITCOMMAND *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    const NM_DMA_PRIV *priv;
    NM_QJOB qj;
    NM_QSUBMIT s;
    NTSTATUS status;

    if (Arg->NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&a->Submits[Arg->NodeOrdinal]);
    if (Arg->NodeOrdinal >= NM_CORE_NODES) {
        NM_DONE d;

        InterlockedIncrement(&a->OtherSubmits);
        if (a->PageAsync) {
            NM_PAGE_SYNC p;
            int exact = 0;

            RtlZeroMemory(&p, sizeof(p));
            p.A = a;
            p.Fence = Arg->SubmissionFenceId;
            p.UpTo = nmp_upto(Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize,
                              Arg->DmaBufferPrivateDataSubmissionStartOffset,
                              Arg->DmaBufferPrivateDataSubmissionEndOffset, NmPageBuilt(a), &exact);
            if (!exact)
                InterlockedIncrement(&a->PageUnexact);
            status = NmSync(a, NmSyncPagePush, &p);
            KeSetEvent(&a->PageWake, IO_NO_INCREMENT, FALSE);
            if (!NT_SUCCESS(status))
                return status;
            return p.Got ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
        }
        d.A = a;
        d.Node = Arg->NodeOrdinal;
        d.Fence = Arg->SubmissionFenceId;
        return NmSync(a, NmSyncDone, &d);
    }
    if (!Arg->Flags.Paging &&
        nm_priv_acct(Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize,
                     Arg->DmaBufferPrivateDataSubmissionStartOffset, Arg->DmaBufferPrivateDataSubmissionEndOffset))
        return NmAcctSubmit(a, Arg->NodeOrdinal, Arg->SubmissionFenceId,
                            ((NM_CONTEXT *)((const NM_DMA_PRIV *)((const UCHAR *)Arg->pDmaBufferPrivateData +
                             Arg->DmaBufferPrivateDataSubmissionStartOffset))->Ctx)->Device);
    priv = Arg->Flags.Paging ? NULL :
           nm_priv_find(Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize,
                        Arg->DmaBufferPrivateDataSubmissionStartOffset,
                        Arg->DmaBufferPrivateDataSubmissionEndOffset, NM_CORE_NODES);
    /* what dxgkrnl handed over, for MCDM_INFO (the first board run's
     * submissions all came without their job) */
    InterlockedExchange(&a->LastPrivSize, (LONG)Arg->DmaBufferPrivateDataSize);
    InterlockedExchange(&a->LastPrivStart, (LONG)Arg->DmaBufferPrivateDataSubmissionStartOffset);
    InterlockedExchange(&a->LastPrivEnd, (LONG)Arg->DmaBufferPrivateDataSubmissionEndOffset);
    InterlockedExchange(&a->LastPrivMagic,
                        (Arg->pDmaBufferPrivateData != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(ULONG) &&
                         Arg->DmaBufferPrivateDataSubmissionStartOffset <= Arg->DmaBufferPrivateDataSize - sizeof(ULONG)) ?
                        *(const LONG *)((const UCHAR *)Arg->pDmaBufferPrivateData +
                                        Arg->DmaBufferPrivateDataSubmissionStartOffset) : 0);
    RtlZeroMemory(&qj, FIELD_OFFSET(NM_QJOB, Tasks));
    qj.Fence = Arg->SubmissionFenceId;
    qj.SubmitQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    if (priv != NULL && priv->Node == Arg->NodeOrdinal) {
        qj.TaskCount = priv->TaskCount;
        qj.CbufKey = priv->CbufKey;
        qj.Chain = priv->Chain;
        qj.Slot = priv->Slot;
        qj.SlotGen = priv->SlotGen;
        qj.Ctx = priv->Ctx;
        qj.Seq = priv->Seq;
        qj.RenderQpc = priv->RenderQpc;
        qj.RenderUs = priv->RenderUs;
        /* the heap is in this DMA buffer's list, so VidMm has it mapped now
         * and until the completion: its view stands still meanwhile */
        if (priv->StatusAlloc != NULL && ((NM_ALLOCATION *)priv->StatusAlloc)->Bo.Kva != NULL)
            qj.StatusKva = (PUCHAR)((NM_ALLOCATION *)priv->StatusAlloc)->Bo.Kva + priv->StatusOff;
        {
            ULONG i;

            /* likewise the outputs' heaps. One without a view (never, while
             * it is listed) leaves the job without a status: the caller
             * then invalidates its outputs itself (MCDM_SYNC) */
            for (i = 0; i < priv->Invals; i++) {
                PUCHAR kva = (PUCHAR)((NM_ALLOCATION *)priv->Inval[i].Alloc)->Bo.Kva;

                if (kva == NULL) {
                    qj.StatusKva = NULL;
                    qj.Invals = 0;
                    break;
                }
                qj.InvalKva[i] = kva + priv->Inval[i].Off;
                qj.InvalSize[i] = priv->Inval[i].Size;
                qj.Invals = i + 1;
            }
        }
        RtlCopyMemory(qj.Tasks, priv->Tasks, priv->TaskCount * sizeof(rknpu_task));
    } else {
        if (priv != NULL)       /* a job for another node: dropped */
            (VOID)NmCtxSlotFree((NM_CONTEXT *)priv->Ctx, priv->Slot, priv->SlotGen);
        InterlockedIncrement(&a->OtherSubmits);
    }
    s.A = a;
    s.Node = Arg->NodeOrdinal;
    s.Job = &qj;
    s.Status = STATUS_UNSUCCESSFUL;
    status = NmSync(a, NmSyncQueue, &s);
    return NT_SUCCESS(status) ? s.Status : status;
}

typedef struct _NM_PREEMPT {
    NM_ADAPTER *A;
    UINT Node;
    UINT Fence;
} NM_PREEMPT;

/* The paging node with PagingOnNode 0: nothing is ever in flight there. */
static BOOLEAN
NmSyncPreemptPaging(
    _In_ PVOID Context
    )
{
    NM_PREEMPT *p = (NM_PREEMPT *)Context;
    NM_NOTE note;

    RtlZeroMemory(&note, sizeof(note));
    note.Type = NMQ_NOTE_PREEMPTED;
    note.Node = p->Node;
    note.Fence = p->Fence;
    note.LastCompleted = (UINT)p->A->LastFence[p->Node];
    InterlockedIncrement(&p->A->PagingPreempts);
    NmNotify(p->A, &note, 1);
    p->A->Dxgk.DxgkCbQueueDpc(p->A->Dxgk.DeviceHandle);
    return TRUE;
}

/*
 * A core node at the DMA buffer boundary (nmqueue.h nmq_preempt): an RKNPU
 * job cannot be stopped and resumed, so the running one finishes (the ISR
 * then answers DMA_PREEMPTED with the completion) and what is queued behind
 * it goes back to dxgkrnl at once; with nothing running the answer is
 * immediate. Every request is answered: left unanswered, VidSch waits on
 * the node until the TDR (maliwddm wddm2x.c MwCopyNodePreempt).
 */
static BOOLEAN
NmSyncPreemptCore(
    _In_ PVOID Context
    )
{
    NM_PREEMPT *p = (NM_PREEMPT *)Context;
    CORE_STATE *core = &p->A->Npu.Core[p->Node];
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;

    NpuIntLock(core);
    NmAcctEndLocked(p->A, p->Node, TRUE, notes, &count);
    nmq_preempt(&p->A->Node[p->Node].S, p->Fence, notes, &count);
    NpuIntUnlock(core);
    if (count) {
        NmNotify(p->A, notes, count);
        p->A->Dxgk.DxgkCbQueueDpc(p->A->Dxgk.DeviceHandle);
    }
    return TRUE;
}

NTSTATUS APIENTRY
NmPreemptCommand(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_PREEMPTCOMMAND *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NM_PREEMPT p;

    if (Arg->NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&a->Preempts);
    p.A = a;
    p.Node = Arg->NodeOrdinal;
    p.Fence = Arg->PreemptionFenceId;
    if (Arg->NodeOrdinal >= NM_CORE_NODES && a->PageAsync) {
        NM_PAGE_SYNC ps;

        RtlZeroMemory(&ps, sizeof(ps));
        ps.A = a;
        ps.Fence = Arg->PreemptionFenceId;
        return NmSync(a, NmSyncPagePreempt, &ps);
    }
    return NmSync(a, Arg->NodeOrdinal >= NM_CORE_NODES ? NmSyncPreemptPaging : NmSyncPreemptCore, &p);
}

/* A DMA buffer that will never run (again): its slot frees, unless a reset
 * already freed it and a new render took it (the generation differs). */
NTSTATUS APIENTRY
NmCancelCommand(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_CANCELCOMMAND *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NM_DMA_PRIV *priv = nm_priv_find(Arg->pDmaBufferPrivateData, Arg->DmaBufferPrivateDataSize,
                                     Arg->DmaBufferPrivateDataSubmissionStartOffset,
                                     Arg->DmaBufferPrivateDataSubmissionEndOffset, NM_CORE_NODES);

    if (priv != NULL) {
        if (NmCtxSlotFree((NM_CONTEXT *)priv->Ctx, priv->Slot, priv->SlotGen))
            InterlockedIncrement(&a->Cancels);
        priv->Magic = 0;
    }
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------------- TDR */

/*
 * How a timeout is recovered (docs/mcdm.md, M2). dxgkrnl asks the running
 * job to stop at its boundary (PreemptCommand); a stalled core never gets
 * there, so after TdrDelay it resets the engine: QueryDependentEngineGroup,
 * QueryEngineStatus, then ResetEngine on that node only (SupportPerEngineTDR).
 * ResetEngine stops the job where it is (OPERATION_ENABLE 0), writes its
 * status (RKNPU_JOB_TIMEOUT), empties the queue (nmqueue.h nmq_abort),
 * resets the core through the _DSM (m3.c), turns its IOMMU paging back on
 * for the buffers dxgkrnl resubmits, and returns the aborted job's fence.
 * The other cores run on. If ResetEngine fails dxgkrnl resets the adapter
 * (ResetFromTimeout, every core); it fails only with ResetEngineStrict 1
 * when the _DSM reset fails: by default a stopped core is taken as ready,
 * so recovery stays per engine. With FaultReport 1 a job that faults is
 * held on the core and reported (DMA_FAULTED); dxgkrnl then resets the
 * engine the same way.
 */
typedef struct _NM_ABORT {
    NM_ADAPTER *A;
    ULONG Node;
    BOOLEAN Adapter;        /* ResetFromTimeout, not ResetEngine */
    BOOLEAN Trio;           /* out: a trio job, or what one left, is this reset's too */
    BOOLEAN ResetCore;      /* out: the core was ours (or owed a reset) and is idle */
    ULONG Fence;            /* out: LastAbortedFenceId */
} NM_ABORT;

/* dxgkrnl's interrupt lock held. */
static BOOLEAN
NmSyncAbort(
    _In_ PVOID Context
    )
{
    NM_ABORT *x = (NM_ABORT *)Context;
    NM_NODE *q = &x->A->Node[x->Node];
    CORE_STATE *core = &x->A->Npu.Core[x->Node];
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;
    int was = 0;

    /* a packet that only counts has nothing to abort: it is done */
    NpuIntLock(core);
    NmAcctEndLocked(x->A, x->Node, TRUE, notes, &count);
    NpuIntUnlock(core);
    if (count) {
        NmNotify(x->A, notes, count);
        x->A->Dxgk.DxgkCbQueueDpc(x->A->Dxgk.DeviceHandle);
    }
    NpuIntLock(core);
    if (q->S.Running && !q->S.FaultHeld) {
        /* still running: stopped and written as RKNPU_JOB_TIMEOUT; ended
         * since dxgkrnl looked: written with what it did; cut off by a sleep
         * (m3.c NpuM3D0Exit): RKNPU_JOB_TIMEOUT too, or its caller would
         * wait for a status that never comes. Always it is the aborted one
         * (TDR in Windows 8, the special case). */
        (VOID)NpuMcdmJobStopLocked(&x->A->Npu, x->Node);
        NmWriteStatus(x->A, x->Node, nmq_head(&q->S), &core->Job);
        core->Job.CompletePending = FALSE;
    }
    x->Trio = NmTrioAbortLocked(x->A, x->Node);
    x->Fence = nmq_abort(&q->S, x->Adapter, &x->A->QOps, &was);
    /* an escaped job on the core is not ours to reset */
    x->ResetCore = ((was || q->S.NeedReset) && q->EscapeSubmitting == 0 && !core->Job.InFlight &&
                    !core->Job.CompletePending) ? TRUE : FALSE;
    NpuIntUnlock(core);
    return TRUE;
}

/*
 * The core's _DSM reset (m3.c), then paging on again with the driver's
 * table, so a buffer dxgkrnl resubmits runs on the IOMMU without a new
 * render. The queue starts nothing meanwhile (Resetting). PASSIVE_LEVEL.
 */
NTSTATUS
NmNodeReset(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    NM_NODE *q = &A->Node[N];
    LARGE_INTEGER t0 = KeQueryPerformanceCounter(NULL), t1;
    NTSTATUS status, mmu = STATUS_SUCCESS;

    status = NpuMcdmResetCore(&A->Npu, N);
    if (A->Npu.Mmu.On && NpuSafeToRead(&A->Npu)) {
        NpuLockAcquire(A->Npu.BoLock);
        mmu = NpuMmuEnsureLocked(&A->Npu, N);
        NpuLockRelease(A->Npu.BoLock);
    }
    /* what a failed job left on the bus may still be there: no other process's
     * directory until a reset works (npudom.h); its jobs fail meanwhile */
    if (!NT_SUCCESS(status) && A->Npu.Mmu.PerProcess)
        InterlockedExchange(&A->Npu.Core[N].MmuReady, 0);
    t1 = KeQueryPerformanceCounter(NULL);
    InterlockedIncrement(&q->Resets);
    if (!NT_SUCCESS(status))
        InterlockedIncrement(&q->ResetFails);
    InterlockedExchange(&q->LastResetStatus, (LONG)(NT_SUCCESS(status) ? mmu : status));
    InterlockedExchange(&q->LastResetUs, (LONG)NmQpcToUs(A, t1.QuadPart - t0.QuadPart));
    NmLog(A, L"CoreReset", (ULONG)status);
    if (A->Npu.ChainStops != 0) {
        NmLog(A, L"ChainStopTaskStatus", (ULONG)A->Npu.ChainStopTask);
        NmLog(A, L"ChainStopRawStatus", (ULONG)A->Npu.ChainStopRaw);
    }
    return NT_SUCCESS(status) ? mmu : status;
}

/* The reset is over: the node takes jobs again (and starts any that came). */
static BOOLEAN
NmSyncResetDone(
    _In_ PVOID Context
    )
{
    NM_KICK *k = (NM_KICK *)Context;
    CORE_STATE *core = &k->A->Npu.Core[k->Node];
    NM_NOTE notes[NM_NOTES_MAX];
    unsigned int count = 0;

    NpuIntLock(core);
    nmq_reset_done(&k->A->Node[k->Node].S, &k->A->QOps, notes, &count);
    NpuIntUnlock(core);
    if (count) {
        NmNotify(k->A, notes, count);
        k->A->Dxgk.DxgkCbQueueDpc(k->A->Dxgk.DeviceHandle);
    }
    return TRUE;
}

VOID
NmNodeResetDone(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    NM_KICK k;

    k.A = A;
    k.Node = N;
    (VOID)NmSync(A, NmSyncResetDone, &k);
}

/* One core node's abort and reset; the reset's status. PASSIVE_LEVEL. */
static NTSTATUS
NmNodeRecover(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N,
    _In_ BOOLEAN Adapter,
    _Out_ ULONG *Fence
    )
{
    NM_ABORT x;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(&x, sizeof(x));
    x.A = A;
    x.Node = N;
    x.Adapter = Adapter;
    (VOID)NmSync(A, NmSyncAbort, &x);
    if (x.ResetCore && A->Started)
        status = NmNodeReset(A, N);
    NmNodeResetDone(A, N);
    if (x.Trio)
        NmTrioAbortDone(A, N);
    *Fence = x.Fence;
    return status;
}

/*
 * NpuPerProcess 1: a failed job leaves its node Resetting (nmqueue.h
 * ResetFirst), and this thread resets the core and lets the node go on. The
 * interrupt that ended the job cannot: the _DSM and a full IOMMU enable need
 * PASSIVE_LEVEL. Without NpuPerProcess the next render does it, as before.
 */
static BOOLEAN
NmResetOwed(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    const nmq_node *q = &A->Node[N].S;
    const CORE_JOB *j = &A->Npu.Core[N].Job;

    /* an escaped job's completion is the DPC's to take first */
    return q->ResetFirst && q->Resetting && q->NeedReset && !j->InFlight && !j->CompletePending &&
           A->Node[N].Trio.Owed == 0;       /* trio.c resets after its own jobs */
}

/* From the DPC, and wherever a start may have failed. IRQL <= DISPATCH_LEVEL. */
VOID
NmResetWakeIfOwed(
    _In_ NM_ADAPTER *A
    )
{
    ULONG n;

    if (A->ResetThread == NULL)
        return;
    for (n = 0; n < NM_CORE_NODES; n++)
        if (NmResetOwed(A, n)) {
            KeSetEvent(&A->ResetWake, IO_NO_INCREMENT, FALSE);
            return;
        }
}

static KSTART_ROUTINE NmResetWorker;

static VOID
NmResetWorker(
    _In_ PVOID Context
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;
    ULONG n;

    for (;;) {
        (VOID)KeWaitForSingleObject(&a->ResetWake, Executive, KernelMode, FALSE, NULL);
        if (a->ResetStop)
            break;
        for (n = 0; n < NM_CORE_NODES; n++)
            while (NmResetOwed(a, n) && !a->ResetStop) {
                (VOID)NmNodeReset(a, n);
                /* clears NeedReset and starts the next job; that may fail
                 * too and owe the next reset, hence the loop */
                NmNodeResetDone(a, n);
            }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* From NmStartDevice, before dxgkrnl sends a job. */
NTSTATUS
NmResetStart(
    _In_ NM_ADAPTER *A
    )
{
    HANDLE h;
    PVOID thread = NULL;
    NTSTATUS status;
    ULONG n;

    if (!A->Npu.Mmu.PerProcess || !A->Npu.Mmu.On || A->ResetThread != NULL)
        return STATUS_SUCCESS;
    KeInitializeEvent(&A->ResetWake, SynchronizationEvent, FALSE);
    A->ResetStop = 0;
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, NmResetWorker, A);
    if (!NT_SUCCESS(status))
        return status;
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &thread, NULL);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&A->ResetStop, 1);
        KeSetEvent(&A->ResetWake, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(h, FALSE, NULL);
        ZwClose(h);
        return status;
    }
    ZwClose(h);
    A->ResetThread = (PKTHREAD)thread;
    for (n = 0; n < NM_CORE_NODES; n++)
        A->Node[n].S.ResetFirst = 1;
    return STATUS_SUCCESS;
}

/* From NmStopDevice, while the hardware is still there. */
VOID
NmResetStop(
    _In_ NM_ADAPTER *A
    )
{
    if (A->ResetThread == NULL)
        return;
    InterlockedExchange(&A->ResetStop, 1);
    KeSetEvent(&A->ResetWake, IO_NO_INCREMENT, FALSE);
    (VOID)KeWaitForSingleObject(A->ResetThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(A->ResetThread);
    A->ResetThread = NULL;
}

/* Adapter-wide: every core stopped and reset; every node's last completed
 * fence becomes its last submitted one (nmq_abort). Must succeed. */
NTSTATUS APIENTRY
NmResetFromTimeout(
    IN_CONST_HANDLE hAdapter
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    ULONG n, fence;

    InterlockedIncrement(&a->Resets);
    InterlockedIncrement(&a->AdapterResets);
    for (n = 0; n < NM_CORE_NODES; n++)
        (VOID)NmNodeRecover(a, n, TRUE, &fence);
    if (a->PageAsync)
        (VOID)NmPageReset(a, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmRestartFromTimeout(
    IN_CONST_HANDLE hAdapter
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    ULONG n;

    InterlockedIncrement(&a->AdapterRestarts);
    for (n = 0; n < NM_CORE_NODES; n++)
        NmNodeKick(a, n);
    return STATUS_SUCCESS;
}

/* Per-engine TDR on one core node (see above). PASSIVE_LEVEL. */
NTSTATUS APIENTRY
NmResetEngine(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_RESETENGINE *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    ULONG fence = 0;
    NTSTATUS status;

    if (Arg->NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&a->Resets);
    if (Arg->NodeOrdinal >= NM_CORE_NODES) {
        /* PagingOnNode 1: the running packet is the aborted one, and what
         * was recorded runs before the node goes on (NmPageReset). 0: the
         * node completes everything at once, nothing to abort. */
        Arg->LastAbortedFenceId = a->PageAsync ? NmPageReset(a, FALSE) : (UINT)a->LastFence[Arg->NodeOrdinal];
        NmLog(a, L"ResetEnginePagingFence", Arg->LastAbortedFenceId);
        return STATUS_SUCCESS;
    }
    status = NmNodeRecover(a, Arg->NodeOrdinal, FALSE, &fence);
    Arg->LastAbortedFenceId = fence;
    NmLog(a, L"ResetEngineFence", fence);
    if (!NT_SUCCESS(status) && a->ResetStrict)
        return status;      /* dxgkrnl then resets the adapter */
    return STATUS_SUCCESS;
}

/*
 * "Making progress": an idle node is; a node whose job finished a task in
 * the last NM_PROGRESS_MS is; a job held after a fault, or one that has
 * finished no task for that long, is not (an RKNPU task takes micro- to
 * milliseconds). A chain (npuchain.h) says nothing before its end, and is
 * bounded by the same limit: it is at most the whole job. Answering 1 always, as M1 did, tells dxgkrnl a stalled
 * core is still working. PASSIVE_LEVEL.
 */
#define NM_PROGRESS_MS          1000u

NTSTATUS APIENTRY
NmQueryEngineStatus(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_QUERYENGINESTATUS *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NM_NODE *q;
    CORE_STATE *core;
    LONGLONG now = KeQueryPerformanceCounter(NULL).QuadPart;
    BOOLEAN responsive = TRUE;

    Arg->EngineStatus.Value = 0;
    if (Arg->NodeOrdinal >= NM_CORE_NODES) {
        Arg->EngineStatus.Responsive = 1;
        return Arg->NodeOrdinal < NM_NODES ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    }
    q = &a->Node[Arg->NodeOrdinal];
    core = &a->Npu.Core[Arg->NodeOrdinal];
    NpuIntLock(core);
    if (q->S.Running && (q->S.FaultHeld ||
                         NmQpcToUs(a, now - q->ProgressQpc) > NM_PROGRESS_MS * 1000u))
        responsive = FALSE;
    NpuIntUnlock(core);
    InterlockedIncrement(&q->StatusAsks);
    if (!responsive)
        InterlockedIncrement(&q->Unresponsive);
    Arg->EngineStatus.Responsive = responsive ? 1 : 0;
    return STATUS_SUCCESS;
}

/* The three cores reset one at a time (one _DSM function per core); the
 * paging node's reset touches no core. */
NTSTATUS APIENTRY
NmQueryDependentEngineGroup(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_QUERYDEPENDENTENGINEGROUP *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->DependentNodeOrdinalMask = 0;
    return STATUS_SUCCESS;
}

static ULONGLONG
NmQpcToUs64(
    _In_ NM_ADAPTER *A,
    _In_ LONGLONG Ticks
    )
{
    if (Ticks <= 0 || A->Npu.QpcFreq.QuadPart == 0)
        return 0;
    return (ULONGLONG)(Ticks / A->Npu.QpcFreq.QuadPart) * 1000000ull +
           (ULONGLONG)((Ticks % A->Npu.QpcFreq.QuadPart) * 1000000 / A->Npu.QpcFreq.QuadPart);
}

/* IOCTL_RKNPU_MCDM_INFO (escape.c) */
VOID
NmMcdmInfo(
    _In_ NM_ADAPTER *A,
    _Out_ rknpu_mcdm_info *Info
    )
{
    ULONG n;

    RtlZeroMemory(Info, sizeof(*Info));
    Info->version = RKNPU_MCDM_VERSION;
    Info->caps = ((A->Npu.Mmu.On && !A->Npu.Soc->Rules->shared_cbuf) ? RKNPU_MCDM_CAP_RENDER : 0) |
                 RKNPU_MCDM_CAP_TDR;
    Info->cores = NM_CORE_NODES;
    Info->paging_node = NM_NODE_PAGING;
    Info->job_size = (unsigned int)sizeof(rknpu_mcdm_job);
    Info->status_size = (unsigned int)sizeof(rknpu_mcdm_status);
    Info->heap_max_kib = (unsigned int)(RKNPU_MCDM_HEAP_MAX >> 10);
    Info->slot_bytes = NM_SLOT_BYTES;
    for (n = 0; n < NM_CORE_NODES; n++) {
        const NM_NODE *q = &A->Node[n];

        Info->renders[n] = (unsigned int)q->Renders;
        Info->refused[n] = (unsigned int)q->Refused;
        Info->started[n] = q->S.Started;
        Info->completed[n] = q->S.Completed;
        Info->faulted[n] = q->S.Faulted;
        Info->preempted[n] = q->S.Preempted;
        Info->resets[n] = (unsigned int)q->Resets;
        Info->queue_max[n] = q->S.QueueMax;
        /* M2 */
        Info->preempt_asks[n] = q->S.PreemptAsks;
        Info->dropped[n] = q->S.Dropped;
        Info->engine_resets[n] = q->S.EngineResets;
        Info->aborted[n] = q->S.Aborted;
        Info->fault_notes[n] = q->S.FaultNotes;
        Info->reset_fails[n] = (unsigned int)q->ResetFails;
        Info->last_aborted[n] = q->S.LastAborted;
        Info->last_completed[n] = q->S.LastCompleted;
        Info->last_submitted[n] = q->S.LastSubmitted;
        Info->last_reset_status[n] = (unsigned int)q->LastResetStatus;
        Info->last_reset_us[n] = (unsigned int)q->LastResetUs;
        Info->status_asks[n] = (unsigned int)q->StatusAsks;
        Info->unresponsive[n] = (unsigned int)q->Unresponsive;
    }
    Info->adapter_resets = (unsigned int)A->AdapterResets;
    Info->adapter_restarts = (unsigned int)A->AdapterRestarts;
    Info->fault_report = A->FaultReport;
    Info->reset_strict = A->ResetStrict;
    Info->cancels = (unsigned int)A->Cancels;
    Info->paging_preempts = (unsigned int)A->PagingPreempts;
    /* the paging node's work (nmpage.h) */
    Info->caps |= RKNPU_MCDM_CAP_PAGING | RKNPU_MCDM_CAP_STAGES | RKNPU_MCDM_CAP_CACHED;
    if ((Info->caps & RKNPU_MCDM_CAP_RENDER) && A->TrioOn)
        Info->caps |= RKNPU_MCDM_CAP_TRIO | RKNPU_MCDM_CAP_ACCT;
    if ((Info->caps & RKNPU_MCDM_CAP_RENDER) && A->ChainOn && A->Npu.Soc->Soc == RKNPU_SOC_RK3588)
        Info->caps |= RKNPU_MCDM_CAP_CHAIN;
    Info->paging_on_node = A->PageAsync ? 1u : 0u;
    Info->paging_packets = A->PageQ.Completed;
    Info->paging_ops_node = (unsigned int)A->PageOpsNode;
    Info->paging_ops_sync = (unsigned int)A->PageOpsSync;
    Info->paging_work_us_node = NmQpcToUs64(A, A->PageWorkQpcNode);
    Info->paging_work_us_sync = NmQpcToUs64(A, A->PageWorkQpcSync);
    Info->paging_busy_us = NmQpcToUs64(A, A->PageBusyQpc);
    Info->paging_last_completed = A->PageQ.LastCompleted;
    Info->paging_last_submitted = A->PageQ.LastSubmitted;
    Info->paging_last_aborted = A->PageQ.LastAborted;
    Info->paging_engine_resets = A->PageQ.EngineResets;
    Info->paging_dropped = A->PageQ.Dropped;
    Info->paging_ring_full = (unsigned int)A->PageRingFull;
    Info->paging_unexact = (unsigned int)A->PageUnexact;
    Info->paging_max_us = (unsigned int)A->PageMaxUs;
    Info->paging_map_fails = (unsigned int)A->PageMapFails;
    Info->paging_queue_max = A->PageQ.QueueMax;
    /* a fresh reading, as Task Manager's would be */
    (VOID)NmNpuTempDeciC(A);
    Info->caps |= RKNPU_MCDM_CAP_TEMP;
    Info->temp_mc = (int)A->TempLastMilliC;
    Info->temp_code = (unsigned int)A->TempLastCode;
    Info->temp_state = A->TsadcState;
    Info->temp_reads = (unsigned int)A->TempReads;
    Info->heaps = (unsigned int)A->Heaps;
    Info->heap_kib = (unsigned int)A->HeapKib;
    Info->maps = (unsigned int)A->Maps;
    Info->unmaps = (unsigned int)A->Unmaps;
    Info->other_submits = (unsigned int)A->OtherSubmits;
    Info->last_priv_size = (unsigned int)A->LastPrivSize;
    Info->last_priv_start = (unsigned int)A->LastPrivStart;
    Info->last_priv_end = (unsigned int)A->LastPrivEnd;
    Info->last_priv_magic = (unsigned int)A->LastPrivMagic;
    for (n = 0; n < NM_CORE_NODES; n++) {
        Info->empty_renders[n] = (unsigned int)A->Node[n].EmptyRenders;
        Info->engine_type[n] = A->CoreEngineType[n];
    }
    Info->node_perf_data = A->NodePerfData;
    Info->npu_hz = NmNpuHzNow(A);
    for (n = 0; n < 4; n++) {
        Info->perf_asks[n] = (unsigned int)A->PerfAsks[n];
        Info->perf_status[n] = (unsigned int)A->PerfStatus[n];
    }
}

NTSTATUS APIENTRY
NmCollectDbgInfo(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_COLLECTDBGINFO *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;

    if (Arg->pBuffer != NULL && Arg->BufferSize > 0)
        (VOID)RtlStringCbPrintfA((NTSTRSAFE_PSTR)Arg->pBuffer, Arg->BufferSize,
                                 "rknpumcdm M2: submits %d/%d/%d/%d jobs %u/%u/%u done %u/%u/%u faulted %u/%u/%u "
                                 "queued %u/%u/%u fences %u/%u/%u of %u/%u/%u engine resets %u/%u/%u aborted "
                                 "%u/%u/%u preempts %d resets %d adapter %d escapes %d refused %d devices %d "
                                 "heaps %d isr %d dpc %d",
                                 a->Submits[0], a->Submits[1], a->Submits[2], a->Submits[3],
                                 a->Node[0].S.Started, a->Node[1].S.Started, a->Node[2].S.Started,
                                 a->Node[0].S.Completed, a->Node[1].S.Completed, a->Node[2].S.Completed,
                                 a->Node[0].S.Faulted, a->Node[1].S.Faulted, a->Node[2].S.Faulted,
                                 a->Node[0].S.Count, a->Node[1].S.Count, a->Node[2].S.Count,
                                 a->Node[0].S.LastCompleted, a->Node[1].S.LastCompleted, a->Node[2].S.LastCompleted,
                                 a->Node[0].S.LastSubmitted, a->Node[1].S.LastSubmitted, a->Node[2].S.LastSubmitted,
                                 a->Node[0].S.EngineResets, a->Node[1].S.EngineResets, a->Node[2].S.EngineResets,
                                 a->Node[0].S.Aborted, a->Node[1].S.Aborted, a->Node[2].S.Aborted, a->Preempts,
                                 a->Resets, a->AdapterResets, a->Escapes, a->EscapesRefused, a->Devices, a->Heaps,
                                 a->IsrCalls, a->DpcCalls);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- nodes */

/*
 * DXGK_ENGINE_TYPE has no NPU value: the cores are OTHER with names of
 * their own, unless CoreEngineType says otherwise (adapter.c NmReadKnobs),
 * and the paging node is a COPY engine (maliwddm command.c
 * MwGetNodeMetadata: the ordinal carries the physical adapter in its top
 * 16 bits).
 */
NTSTATUS APIENTRY
NmGetNodeMetadata(
    IN_CONST_HANDLE hAdapter,
    UINT NodeOrdinal,
    DXGKARG_GETNODEMETADATA *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    UINT node = DXGKNODEMETADATA_GETNODEORDINAL(NodeOrdinal);

    if (DXGKNODEMETADATA_GETPHYSICALADAPTERINDEX(NodeOrdinal) != 0 || node >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Arg, sizeof(*Arg));
    Arg->GpuMmuSupported = FALSE;
    if (node == NM_NODE_PAGING) {
        Arg->EngineType = DXGK_ENGINE_TYPE_COPY;
        (VOID)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"RK3588 NPU paging");
        return STATUS_SUCCESS;
    }
    Arg->EngineType = (DXGK_ENGINE_TYPE)a->CoreEngineType[node];
    (VOID)RtlStringCbPrintfW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"RK3588 NPU core %u", node);
    return STATUS_SUCCESS;
}

/* -------------------------------------------------- clock and power */

/* History buffers against the CPU clock: no NPU timestamps are written, so
 * NPU time is the performance counter itself (maliwddm wddm2x.c). */
NTSTATUS APIENTRY
NmCalibrateGpuClock(
    IN_CONST_HANDLE hAdapter,
    IN UINT32 NodeOrdinal,
    IN UINT32 EngineOrdinal,
    DXGKARG_CALIBRATEGPUCLOCK *Arg
    )
{
    LARGE_INTEGER hz, now;

    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(EngineOrdinal);
    if (Arg == NULL || NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    now = KeQueryPerformanceCounter(&hz);
    Arg->GpuFrequency = (UINT64)hz.QuadPart;
    Arg->GpuClockCounter = (UINT64)now.QuadPart;
    Arg->CpuClockCounter = (UINT64)now.QuadPart;
    return STATUS_SUCCESS;
}

/* Not offered: the NPU clock follows load and heat (clock.c), or is the
 * firmware's. Device Parameters\NpuClock = 0 holds it at 750 MHz. */
VOID APIENTRY
NmSetStablePowerState(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_SETSTABLEPOWERSTATE *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Arg);
}

/* HISTORYBUFFERPRECISION says 64 bits, so dxgkrnl formats nothing here. */
NTSTATUS APIENTRY
NmFormatHistoryBuffer(
    IN_CONST_HANDLE hContext,
    DXGKARG_FORMATHISTORYBUFFER *Arg
    )
{
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;
}
