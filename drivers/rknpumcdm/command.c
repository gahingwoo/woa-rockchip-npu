/*
 * command.c - rknpumcdm: devices, contexts, allocations, paging, and the
 *             scheduler DDIs, at M0
 *
 * M0 submits nothing to the NPU through dxgkrnl: the NPU runs only what the
 * escapes carry (escape.c). What dxgkrnl itself sends is still answered as
 * a working adapter must: every submission, on any node, completes at once
 * with DXGK_INTERRUPT_DMA_COMPLETED, a preemption request is answered with
 * the last completed fence, and an engine reset aborts nothing. This is
 * maliwddm's copy node (wddm2x.c MwCopyNodeSubmit, MwCopyNodePreempt; same
 * author, GPL-2.0) applied to all four nodes. M1 moves the job kick into
 * Render/SubmitCommand on the core nodes.
 *
 * Not board-tested.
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
    dev->Admitted = NmCallerAdmitted(a);
    InterlockedIncrement(&a->Devices);
    Arg->hDevice = dev;
    return STATUS_SUCCESS;
}

/* The handle closes: its jobs end and its buffers go (m3.c), as when a
 * \\.\RKNPU handle of rknpu.sys closes. */
NTSTATUS APIENTRY
NmDestroyDevice(
    IN_CONST_HANDLE hDevice
    )
{
    NM_DEVICE *dev = (NM_DEVICE *)hDevice;
    NM_ADAPTER *a = dev->Adapter;

    NpuM3FileCleanup(&a->Npu, (NPU_OWNER)dev);
    InterlockedDecrement(&a->Devices);
    ExFreePoolWithTag(dev, NM_TAG);
    return STATUS_SUCCESS;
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
    /* the same as QUERYSEGMENT4's PagingBufferPrivateDataSize */
    Arg->ContextInfo.DmaBufferPrivateDataSize = 0;
    Arg->ContextInfo.AllocationListSize = NM_LIST_SIZE;
    Arg->ContextInfo.PatchLocationListSize = NM_LIST_SIZE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmDestroyContext(
    IN_CONST_HANDLE hContext
    )
{
    ExFreePoolWithTag(hContext, NM_TAG);
    return STATUS_SUCCESS;
}

/* --------------------------------------------------------- allocations */

/*
 * VidMm allocations in the one aperture segment. M0's NPU buffers are the
 * core's own (CREATE_BO over an escape), so nothing maps these into the
 * NPU yet; they exist so dxgkrnl and a D3DKMT client can make them (M1
 * turns them into the job's buffers). Size from NM_ALLOC_INFO.
 */
NTSTATUS APIENTRY
NmCreateAllocation(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_CREATEALLOCATION *Arg
    )
{
    UINT i;

    UNREFERENCED_PARAMETER(hAdapter);
    for (i = 0; i < Arg->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *info = &Arg->pAllocationInfo[i];
        const NM_ALLOC_INFO *in = (const NM_ALLOC_INFO *)info->pPrivateDriverData;
        NM_ALLOCATION *al = NULL;

        if (in != NULL && info->PrivateDriverDataSize >= sizeof(*in) && in->Magic == NM_UMD_INFO_MAGIC &&
            in->Size != 0 && in->Size <= NM_SEGMENT_SIZE)
            al = (NM_ALLOCATION *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*al), NM_TAG);
        if (al == NULL) {
            UINT j;

            for (j = 0; j < i; j++)
                ExFreePoolWithTag(Arg->pAllocationInfo[j].hAllocation, NM_TAG);
            return STATUS_INVALID_PARAMETER;
        }
        al->Size = (SIZE_T)ROUND_TO_PAGES(in->Size);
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
        info->Flags.CpuVisible = TRUE;
    }
    if (Arg->Flags.Resource && Arg->hResource == NULL)
        Arg->hResource = (HANDLE)hAdapter;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmDestroyAllocation(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_DESTROYALLOCATION *Arg
    )
{
    UINT i;

    UNREFERENCED_PARAMETER(hAdapter);
    for (i = 0; i < Arg->NumAllocations; i++)
        if (Arg->pAllocationList[i] != NULL)
            ExFreePoolWithTag(Arg->pAllocationList[i], NM_TAG);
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
 * The device's view of an allocation: dxgkrnl's handle data, through
 * AcquireHandleData (maliwddm memory.c MwAllocFromHandle: GetHandleData
 * returns NULL to a WDDM 2.x driver).
 */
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
        DXGKARGCB_GETHANDLEDATA get = {0};
        PVOID p = NULL;

        get.hObject = Arg->pOpenAllocation[i].hAllocation;
        get.Type = DXGK_HANDLE_ALLOCATION;
        if (a->Dxgk.DxgkCbAcquireHandleData != NULL && a->Dxgk.DxgkCbReleaseHandleData != NULL) {
            DXGKARG_RELEASE_HANDLE release = NULL;

            p = a->Dxgk.DxgkCbAcquireHandleData(&get, &release);
            if (p != NULL) {
                DXGKARGCB_RELEASEHANDLEDATA rel = {0};

                rel.ReleaseHandle = release;
                rel.Type = DXGK_HANDLE_ALLOCATION;
                a->Dxgk.DxgkCbReleaseHandleData(rel);
            }
        }
        Arg->pOpenAllocation[i].hDeviceSpecificAllocation = p;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmCloseAllocation(
    IN_CONST_HANDLE hDevice,
    const DXGKARG_CLOSEALLOCATION *Arg
    )
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;
}

/*
 * Paging. With one aperture segment and nothing of the NPU's in it there
 * is nothing to transfer, fill or map at M0. dxgmms2 accepts only
 * STATUS_SUCCESS or STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER here (anything
 * else is bugcheck 0x10E), and a DMA buffer handed over gets an 8-byte
 * marker so no paging submission is empty (maliwddm memory.c and wddm2x.c
 * Mw2xPagingFill).
 */
NTSTATUS APIENTRY
NmBuildPagingBuffer(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_BUILDPAGINGBUFFER *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (Arg->pDmaBuffer == NULL || Arg->DmaSize == 0)
        return STATUS_SUCCESS;
    if (Arg->DmaSize < 8)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    *(ULONG64 *)Arg->pDmaBuffer = NM_DMA_MARKER;
    Arg->pDmaBuffer = (PUCHAR)Arg->pDmaBuffer + 8;
    Arg->DmaSize -= 8;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------- building, submitting */

/* Render: nothing of the UMD's is carried at M0; one marker word so the
 * DMA buffer is never empty (maliwddm command.c MarkDmaBuffer). */
NTSTATUS APIENTRY
NmRender(
    IN_CONST_HANDLE hContext,
    DXGKARG_RENDER *Arg
    )
{
    UNREFERENCED_PARAMETER(hContext);
    if (Arg->pDmaBuffer == NULL || Arg->DmaSize < sizeof(ULONG))
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    *(ULONG *)Arg->pDmaBuffer = NM_DMA_MARKER;
    Arg->pDmaBuffer = (PUCHAR)Arg->pDmaBuffer + sizeof(ULONG);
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
    return STATUS_SUCCESS;      /* no addresses in our DMA buffers */
}

typedef struct _NM_DONE {
    NM_ADAPTER *A;
    UINT Node;
    UINT Fence;
} NM_DONE;

/* dxgkrnl's interrupt lock held (NmSync) */
static BOOLEAN
NmSyncDone(
    _In_ PVOID Context
    )
{
    NM_DONE *d = (NM_DONE *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;

    RtlZeroMemory(&n, sizeof(n));
    n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    n.DmaCompleted.SubmissionFenceId = d->Fence;
    n.DmaCompleted.NodeOrdinal = d->Node;
    n.DmaCompleted.EngineOrdinal = 0;
    d->A->Dxgk.DxgkCbNotifyInterrupt(d->A->Dxgk.DeviceHandle, &n);
    InterlockedExchange(&d->A->LastFence[d->Node], (LONG)d->Fence);
    d->A->Dxgk.DxgkCbQueueDpc(d->A->Dxgk.DeviceHandle);
    return TRUE;
}

/* Complete at once, on whichever node: nothing runs through dxgkrnl at M0. */
NTSTATUS APIENTRY
NmSubmitCommand(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_SUBMITCOMMAND *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NM_DONE d;

    if (Arg->NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&a->Submits[Arg->NodeOrdinal]);
    d.A = a;
    d.Node = Arg->NodeOrdinal;
    d.Fence = Arg->SubmissionFenceId;
    return NmSync(a, NmSyncDone, &d);
}

typedef struct _NM_PREEMPT {
    NM_ADAPTER *A;
    UINT Node;
    UINT Fence;
} NM_PREEMPT;

static BOOLEAN
NmSyncPreempt(
    _In_ PVOID Context
    )
{
    NM_PREEMPT *p = (NM_PREEMPT *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n;

    RtlZeroMemory(&n, sizeof(n));
    n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    n.DmaPreempted.PreemptionFenceId = p->Fence;
    n.DmaPreempted.LastCompletedFenceId = (UINT)p->A->LastFence[p->Node];
    n.DmaPreempted.NodeOrdinal = p->Node;
    n.DmaPreempted.EngineOrdinal = 0;
    p->A->Dxgk.DxgkCbNotifyInterrupt(p->A->Dxgk.DeviceHandle, &n);
    p->A->Dxgk.DxgkCbQueueDpc(p->A->Dxgk.DeviceHandle);
    return TRUE;
}

/*
 * Nothing is ever in flight (a submission completes inside SubmitCommand),
 * so a preemption request is answered at once with the last completed
 * fence of its node. Left unanswered, VidSch waits on the node for ever
 * (maliwddm wddm2x.c MwCopyNodePreempt).
 */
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
    return NmSync(a, NmSyncPreempt, &p);
}

NTSTATUS APIENTRY
NmCancelCommand(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_CANCELCOMMAND *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;      /* nothing queued in hardware to cancel */
}

/* --------------------------------------------------------------- TDR */

NTSTATUS APIENTRY
NmResetFromTimeout(
    IN_CONST_HANDLE hAdapter
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;

    InterlockedIncrement(&a->Resets);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmRestartFromTimeout(
    IN_CONST_HANDLE hAdapter
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

/* M2 resets the core here (the _DSM reset in m3.c); at M0 no dxgkrnl work
 * ever runs on it, so nothing is aborted. */
NTSTATUS APIENTRY
NmResetEngine(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_RESETENGINE *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;

    if (Arg->NodeOrdinal >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&a->Resets);
    Arg->LastAbortedFenceId = (UINT)a->LastFence[Arg->NodeOrdinal];
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY
NmQueryEngineStatus(
    IN_CONST_HANDLE hAdapter,
    DXGKARG_QUERYENGINESTATUS *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

/* The three cores reset one at a time (one _DSM function per core); the
 * paging node runs nothing. */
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

NTSTATUS APIENTRY
NmCollectDbgInfo(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_COLLECTDBGINFO *Arg
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;

    if (Arg->pBuffer != NULL && Arg->BufferSize > 0)
        (VOID)RtlStringCbPrintfA((NTSTRSAFE_PSTR)Arg->pBuffer, Arg->BufferSize,
                                 "rknpumcdm M0: submits %d/%d/%d/%d preempts %d resets %d escapes %d "
                                 "refused %d devices %d isr %d dpc %d jobs %d/%d/%d",
                                 a->Submits[0], a->Submits[1], a->Submits[2], a->Submits[3], a->Preempts,
                                 a->Resets, a->Escapes, a->EscapesRefused, a->Devices, a->IsrCalls, a->DpcCalls,
                                 a->Npu.Core[0].JobsCompleted, a->Npu.Core[1].JobsCompleted,
                                 a->Npu.Core[2].JobsCompleted);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- nodes */

/*
 * DXGK_ENGINE_TYPE has no NPU value: the cores are OTHER with names of
 * their own, and the paging node is a COPY engine (maliwddm command.c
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
    UINT node = DXGKNODEMETADATA_GETNODEORDINAL(NodeOrdinal);

    UNREFERENCED_PARAMETER(hAdapter);
    if (DXGKNODEMETADATA_GETPHYSICALADAPTERINDEX(NodeOrdinal) != 0 || node >= NM_NODES)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Arg, sizeof(*Arg));
    Arg->GpuMmuSupported = FALSE;
    if (node == NM_NODE_PAGING) {
        Arg->EngineType = DXGK_ENGINE_TYPE_COPY;
        (VOID)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"RK3588 NPU paging");
        return STATUS_SUCCESS;
    }
    Arg->EngineType = DXGK_ENGINE_TYPE_OTHER;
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

/* The NPU clock is the firmware's and never changes here. */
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
