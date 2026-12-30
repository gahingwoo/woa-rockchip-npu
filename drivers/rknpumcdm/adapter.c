/*
 * adapter.c - rknpumcdm: driver entry, PnP and power, adapter capabilities,
 *             interrupts, and the shared core's OS hooks
 *
 * The shape is maliwddm's (github.com/gahingwoo/wddm-mali, drivers/maliwddm
 * adapter.c and wddm2x.c; same author, GPL-2.0): the registry trace under
 * Device Parameters, QAI answered field by field and only where the field
 * fits the buffer dxgkrnl sized for our interface, the copy node as the
 * paging node, the physical adapter handle that is dxgkrnl's own. What
 * MCDM changes is from Microsoft's MCDM implementation guidelines:
 * ComputeOnly, WDDM 2.6, QUERYSEGMENT4 and never QUERYSEGMENT3, no display
 * DDIs at all (no VidPN, present, pointer, ControlInterrupt, GetScanLine or
 * QueryCurrentFence), and FormatHistoryBuffer, SetVirtualMachineData and
 * CollectDiagnosticInfo filled in.
 *
 * Not board-tested.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpumcdm.h"
#include <acpiioct.h>

#ifndef DISPLAY_ADAPTER_HW_ID
#define DISPLAY_ADAPTER_HW_ID   0xFFFFFFFFu
#endif

/* A field of a structure dxgkrnl sized for our interface version: write it
 * only if it lies inside the buffer (maliwddm adapter.c). */
#define FITS(Size, Type, Field) (FIELD_OFFSET(Type, Field) + RTL_FIELD_SIZE(Type, Field) <= (Size))

/* The CI run that built this image (0 for a local build). */
#ifndef NM_BUILD
#define NM_BUILD 0
#endif

/* ------------------------------------------------------------ the trace */

/*
 * Device Parameters\rknpumcdm: one DWORD per event, flushed (maliwddm's
 * MwLog). What docs/mcdm.md tells the board test to read: Started, the
 * LUID, each QAI's first answer, any DDI that failed.
 */
VOID
NmLog(
    _In_opt_ NM_ADAPTER *A,
    _In_ PCWSTR Name,
    _In_ ULONG Value
    )
{
    HANDLE key, sub;
    UNICODE_STRING name, subName = RTL_CONSTANT_STRING(L"rknpumcdm");
    OBJECT_ATTRIBUTES oa;

    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "rknpumcdm: %ws = 0x%08x\n", Name, Value);
    if (A == NULL || A->Pdo == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(A->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &key)))
        return;
    InitializeObjectAttributes(&oa, &subName, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, key, NULL);
    if (NT_SUCCESS(ZwCreateKey(&sub, KEY_WRITE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL))) {
        RtlInitUnicodeString(&name, Name);
        (VOID)ZwSetValueKey(sub, &name, 0, REG_DWORD, &Value, sizeof(Value));
        (VOID)ZwFlushKey(sub);
        ZwClose(sub);
    }
    ZwClose(key);
}

static NTSTATUS
NmRet(
    _In_opt_ NM_ADAPTER *A,
    _In_ PCWSTR FailName,
    _In_ NTSTATUS St
    )
{
    if (!NT_SUCCESS(St))
        NmLog(A, FailName, (ULONG)St);
    return St;
}

/* -------------------------------------------- the shared core's OS hooks */

NTSTATUS
NpuMcdmLockCreate(
    _Out_ NPU_LOCK *Lock
    )
{
    NPU_LOCK l = (NPU_LOCK)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*l), NM_TAG);

    *Lock = NULL;
    if (!l)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&l->Event, SynchronizationEvent, TRUE);
    *Lock = l;
    return STATUS_SUCCESS;
}

VOID
NpuMcdmLockDelete(
    _Inout_ NPU_LOCK *Lock
    )
{
    if (*Lock) {
        ExFreePoolWithTag(*Lock, NM_TAG);
        *Lock = NULL;
    }
}

/*
 * Device Parameters as a kernel handle: m3.c writes its breadcrumbs from
 * escapes, in whatever process made them.
 */
NTSTATUS
NpuMcdmKeyOpenDevice(
    _In_ struct _DEVICE_CONTEXT *Ctx,
    _In_ ACCESS_MASK Access,
    _Out_ NPU_KEY *Key
    )
{
    UNICODE_STRING none = RTL_CONSTANT_STRING(L"");
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    NTSTATUS status;

    *Key = NULL;
    status = IoOpenDeviceRegistryKey(Ctx->Pdo, PLUGPLAY_REGKEY_DEVICE, Access, &h);
    if (!NT_SUCCESS(status))
        return status;
    InitializeObjectAttributes(&oa, &none, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, h, NULL);
    status = ZwOpenKey(Key, Access, &oa);
    ZwClose(h);
    if (!NT_SUCCESS(status))
        *Key = NULL;
    return status;
}

/*
 * The _DSM core reset (m3.c NpuDsmCall) through dxgkrnl, which owns the
 * device's stack: DxgkCbEvalAcpiMethod on the adapter itself. Not tried on
 * the board yet; M2 (TDR to ResetEngine) is where it matters.
 */
NTSTATUS
NpuOsEvalAcpi(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_reads_bytes_(InLen) PVOID In,
    _In_ ULONG InLen,
    _Out_writes_bytes_(OutLen) PVOID Out,
    _In_ ULONG OutLen,
    _Out_ ULONG_PTR *Got
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Ctx->Adapter;
    PACPI_EVAL_OUTPUT_BUFFER o = (PACPI_EVAL_OUTPUT_BUFFER)Out;
    NTSTATUS status;

    *Got = 0;
    if (!a || !a->Started || !a->Dxgk.DxgkCbEvalAcpiMethod)
        return STATUS_DEVICE_NOT_READY;
    status = a->Dxgk.DxgkCbEvalAcpiMethod(a->Dxgk.DeviceHandle, DISPLAY_ADAPTER_HW_ID, In, InLen, Out, OutLen);
    if (NT_SUCCESS(status) && OutLen >= sizeof(*o) && o->Signature == ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE)
        *Got = o->Length < OutLen ? o->Length : OutLen;
    return status;
}

/* DxgkCbSynchronizeExecution with dxgkrnl's interrupt lock (message 0). */
NTSTATUS
NmSync(
    _In_ NM_ADAPTER *A,
    _In_ PKSYNCHRONIZE_ROUTINE Routine,
    _In_ PVOID Context
    )
{
    BOOLEAN ret = FALSE;

    return A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle, Routine, Context, 0, &ret);
}

/* ------------------------------------------------------------------ PnP */

/* An entry of the PDO's hardware IDs that contains RKCP3588. */
static BOOLEAN
NmIsRk3588(
    _In_ PDEVICE_OBJECT Pdo
    )
{
    WCHAR ids[256];
    ULONG len = 0, i;

    RtlZeroMemory(ids, sizeof(ids));
    if (!NT_SUCCESS(IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, sizeof(ids) - 2 * sizeof(WCHAR), ids, &len)))
        return FALSE;
    for (i = 0; i + 8 <= ARRAYSIZE(ids) - 2; i++)
        if (ids[i] == L'R' && ids[i + 1] == L'K' && ids[i + 2] == L'C' && ids[i + 3] == L'P' &&
            ids[i + 4] == L'3' && ids[i + 5] == L'5' && ids[i + 6] == L'8' && ids[i + 7] == L'8')
            return TRUE;
    return FALSE;
}

static ULONG
NmQueryParam(
    _In_ NM_ADAPTER *A,
    _In_ PCWSTR Name,
    _In_ ULONG Default
    )
{
    UNICODE_STRING n;
    ULONG v;

    if (!A->Npu.CrumbKey)
        return Default;
    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(NpuKeyQueryULong(A->Npu.CrumbKey, &n, &v)) ? v : Default;
}

/*
 * The A/B switches (rknpumcdm.h), once, from Device Parameters. What they
 * are for (docs/mcdm.md): dxgkrnl ran 52059 jobs per core through the core
 * nodes on 26H2 (TaishanPi 4M, 2026-12-16) and Task Manager's NPU graph
 * stayed flat, while D3DKMTQueryStatistics NODE came back
 * STATUS_NOT_SUPPORTED for every node. dxgkrnl answers that query, from
 * WDDM 2.4 on, through DXGKQAITYPE_NODEPERFDATA (maliwddm's
 * docs/PERFDATA.md, read from dxgkrnl 22621 with its symbols), which this
 * driver did not answer; maliwddm does, and its 3D engine moves in Task
 * Manager. The engine type is the other difference from maliwddm.
 *
 *   CoreEngineType     DXGK_ENGINE_TYPE of every core node: 0 OTHER (the
 *                      default), 1 3D, 2 VIDEO_DECODE, ... 9 VIDEO_CODEC
 *   Core0EngineType .. Core2EngineType  the same for one core, over it.
 *                      "Exactly one 3D engine per adapter" (Microsoft's
 *                      DXGK_ENGINE_TYPE): 3D belongs on one core at most.
 *   NodePerfData       1 (the default): answer QAI 24 to 27 (clock, no
 *                      sensors); 0: STATUS_NOT_SUPPORTED, as before
 *   PagingOnNode       1 (the default): the paging work runs while the
 *                      paging node's packet runs, so the node's running
 *                      time (Task Manager's Copy graph) is that work;
 *                      0: it runs while the paging buffer is built and the
 *                      node completes at once, as before (command.c)
 *   PatchList          1 (the default): a render lists one patch location
 *                      per allocation, as since M1; 0: none, so dxgkrnl has
 *                      nothing to patch before SubmitCommand (M3, an A/B
 *                      for the per-job cost; the heaps' NPU addresses are
 *                      fixed, so nothing needs patching either way)
 *   Rounds             1 (the default): a render's command buffer may be a
 *                      round, the jobs of several cores for one
 *                      D3DKMTRender broadcast to their contexts, and the
 *                      driver says RKNPU_MCDM_CAP_ROUND; charsiu sends one
 *                      only with CHARSIU_MCDM_ROUND=1. 0: no capability,
 *                      and a round is refused as any unknown buffer is
 */
static VOID
NmReadKnobs(
    _In_ NM_ADAPTER *A
    )
{
    ULONG all = NmQueryParam(A, L"CoreEngineType", DXGK_ENGINE_TYPE_OTHER), n;
    static const PCWSTR names[NM_CORE_NODES] = { L"Core0EngineType", L"Core1EngineType", L"Core2EngineType" };

    for (n = 0; n < NM_CORE_NODES; n++) {
        ULONG t = NmQueryParam(A, names[n], all);

        A->CoreEngineType[n] = t < DXGK_ENGINE_TYPE_MAX ? t : DXGK_ENGINE_TYPE_OTHER;
    }
    A->NodePerfData = NmQueryParam(A, L"NodePerfData", 1) != 0;
    /* M2 (command.c, the TDR section) */
    A->FaultReport = NmQueryParam(A, L"FaultReport", 0) != 0;
    A->ResetStrict = NmQueryParam(A, L"ResetEngineStrict", 0) != 0;
    A->NpuTemp = NmQueryParam(A, L"NpuTemp", 1) != 0;
    A->PagingOnNode = NmQueryParam(A, L"PagingOnNode", 1) != 0;
    NmLog(A, L"KnobPagingOnNode", A->PagingOnNode);
    A->PatchList = NmQueryParam(A, L"PatchList", 1) != 0;
    NmLog(A, L"KnobPatchList", A->PatchList);
    /* a round is only looked for when the caller sends one (CHARSIU_MCDM_ROUND) */
    A->Rounds = NmQueryParam(A, L"Rounds", 1) != 0;
    NmLog(A, L"KnobRounds", A->Rounds);
    NmLog(A, L"KnobNpuTemp", A->NpuTemp);
    NmLog(A, L"KnobFaultReport", A->FaultReport);
    NmLog(A, L"KnobResetEngineStrict", A->ResetStrict);
    NmLog(A, L"KnobEngineTypes", A->CoreEngineType[0] | A->CoreEngineType[1] << 8 | A->CoreEngineType[2] << 16);
    NmLog(A, L"KnobNodePerfData", A->NodePerfData);
}

static VOID
NmFree(
    _In_ NM_ADAPTER *A
    )
{
    NpuM3FreeAll(&A->Npu);
    NpuMmuFree(&A->Npu);
    NpuMcdmLockDelete(&A->PageLock);
    NpuMcdmLockDelete(&A->Npu.JobLock);
    NpuMcdmLockDelete(&A->Npu.BoLock);
    if (A->Npu.CrumbKey)
        ZwClose(A->Npu.CrumbKey);
    ExFreePoolWithTag(A, NM_TAG);
}

static NTSTATUS APIENTRY
NmAddDevice(
    IN_CONST_PDEVICE_OBJECT Pdo,
    OUT_PPVOID Context
    )
{
    NM_ADAPTER *a;
    NTSTATUS status;
    ULONG n;

    *Context = NULL;
    /* rknpumcdm.inf binds only ACPI\RKCP3588; anything else is refused
     * before a register is mapped (rknpu.sys keeps the RK3576). */
    if (!NmIsRk3588((PDEVICE_OBJECT)Pdo))
        return STATUS_NOT_SUPPORTED;
    a = (NM_ADAPTER *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), NM_TAG);
    if (!a)
        return STATUS_NO_MEMORY;
    a->Pdo = (PDEVICE_OBJECT)Pdo;
    a->Npu.Pdo = a->Pdo;
    a->Npu.Adapter = a;
    a->Npu.Soc = &NpuSocRk3588;
    for (n = 0; n < RKNPU_NUM_CORES; n++)
        KeInitializeSpinLock(&a->Npu.Core[n].IntLock);
    NmQueueInit(a);
    status = NmPageInit(a);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(a, NM_TAG);
        return status;
    }

    /* Locks, Device Parameters, the IOMMU page directory: rknpu.sys's
     * device add, the same code */
    status = NpuM3DeviceInit(&a->Npu);
    if (!NT_SUCCESS(status)) {
        NmFree(a);
        return status;
    }
    /* who may use the NPU: rknpu.sys's rule (driver.c NpuEvtDeviceAdd) */
    a->UserAccess = NmQueryParam(a, L"UserAccess", 0) == 1 && NmQueryParam(a, L"M6Iommu", 1) != 0 &&
                    NmQueryParam(a, L"M4AllowUnlisted", 0) != 1;
    NmReadKnobs(a);
    NmLog(a, L"Build", NM_BUILD);
    NmLog(a, L"AddDevice", 1);
    *Context = a;
    return STATUS_SUCCESS;
}

/* The register window, and the PMU and CRU pages (driver.c NpuEvtPrepareHardware). */
static NTSTATUS
NmMapHardware(
    _In_ NM_ADAPTER *A
    )
{
    DXGK_DEVICE_INFO info;
    PCM_RESOURCE_LIST list;
    PHYSICAL_ADDRESS pa;
    ULONG l, i, nmem = 0, nint = 0;
    NTSTATUS status;
    DEVICE_CONTEXT *ctx = &A->Npu;

    status = A->Dxgk.DxgkCbGetDeviceInformation(A->Dxgk.DeviceHandle, &info);
    if (!NT_SUCCESS(status))
        return status;
    list = info.TranslatedResourceList;
    for (l = 0; list && l < list->Count; l++) {
        PCM_PARTIAL_RESOURCE_LIST p = &list->List[l].PartialResourceList;

        for (i = 0; i < p->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &p->PartialDescriptors[i];

            if (d->Type == CmResourceTypeMemory) {
                if (nmem == 0) {
                    ctx->RegsPa = d->u.Memory.Start;
                    ctx->RegsLen = d->u.Memory.Length;
                }
                nmem++;
            } else if (d->Type == CmResourceTypeInterrupt) {
                /* translated: the vector dxgkrnl connects, for GET_INFO only */
                if (nint < RKNPU_NUM_CORES)
                    ctx->Core[nint].Gsiv = d->u.Interrupt.Vector;
                nint++;
            }
        }
    }
    NmLog(A, L"ResMemory", nmem);
    NmLog(A, L"ResInterrupts", nint);
    if (nmem == 0 || ctx->RegsLen < ctx->Soc->RegsLen || nint == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    /* dxgkrnl's one ISR serves every line it connected; NmInterruptRoutine
     * looks at all three cores whichever line fired. Fewer than three
     * interrupt resources is logged and allowed (docs/mcdm.md). */
    ctx->Regs = (PUCHAR)MmMapIoSpaceEx(ctx->RegsPa, ctx->Soc->RegsLen, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->Regs)
        return STATUS_INSUFFICIENT_RESOURCES;
    pa.QuadPart = (LONGLONG)ctx->Soc->PmuPa;
    ctx->Pmu = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)ctx->Soc->CruPa;
    ctx->Cru = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    return STATUS_SUCCESS;
}

static VOID
NmUnmapHardware(
    _In_ NM_ADAPTER *A
    )
{
    DEVICE_CONTEXT *ctx = &A->Npu;

    NpuClkUnmap(ctx);
    if (ctx->Cru) {
        MmUnmapIoSpace(ctx->Cru, PAGE_SIZE);
        ctx->Cru = NULL;
    }
    if (ctx->Pmu) {
        MmUnmapIoSpace(ctx->Pmu, PAGE_SIZE);
        ctx->Pmu = NULL;
    }
    if (ctx->Regs) {
        MmUnmapIoSpace(ctx->Regs, ctx->Soc->RegsLen);
        ctx->Regs = NULL;
    }
}

/* ------------------------------------------------- the NPU temperature */

/*
 * The TSADC (nmtemp.h): the firmware's, read only. The CRU page is mapped
 * for two reads and let go; the TSADC page stays mapped while the device
 * runs, and only if its clocks are on, its resets released and it samples
 * (AUTO_EN). Nothing here writes either block. PASSIVE_LEVEL.
 */
static VOID
NmTsadcStart(
    _In_ NM_ADAPTER *A
    )
{
    PHYSICAL_ADDRESS pa;
    PUCHAR cru, ts;
    ULONG gate, rst, autocon;

    A->TsadcState = RKNPU_MCDM_TEMP_OFF;
    if (!A->NpuTemp || A->TsadcVa != NULL)
        return;
    pa.QuadPart = NM_CRU_PA;
    cru = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (cru == NULL) {
        A->TsadcState = RKNPU_MCDM_TEMP_NO_MAP;
        return;
    }
    gate = READ_REGISTER_ULONG((PULONG)(cru + NM_CRU_CLKGATE_CON12));
    rst = READ_REGISTER_ULONG((PULONG)(cru + NM_CRU_SOFTRST_CON12));
    MmUnmapIoSpace(cru, PAGE_SIZE);
    NmLog(A, L"TsadcCruGate", gate);
    NmLog(A, L"TsadcCruReset", rst);
    /* the clock of the bus between every master and the DRAM controllers
     * (ACLK_CENTER_ROOT, CLKSEL 165 bits 1:0: 0 700 MHz, 1 400, 2 200, 3 24),
     * the other root clocks' settings, and the gates; only read */
    NmLog(A, L"CruSel0", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_CLKSEL(0))));
    NmLog(A, L"CruSel1", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_CLKSEL(1))));
    NmLog(A, L"CruSel2", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_CLKSEL(2))));
    NmLog(A, L"CruSel8", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_CLKSEL(8))));
    NmLog(A, L"CruSel73", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_CLKSEL(73))));
    NmLog(A, L"CruSel165", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_CLKSEL(165))));
    NmLog(A, L"CruGate69", READ_REGISTER_ULONG((volatile ULONG *)(A->Npu.Cru + CRU_GATE(69))));
    if ((gate & NM_CRU_TSADC_BITS) != 0 || (rst & NM_CRU_TSADC_BITS) != 0) {
        A->TsadcState = RKNPU_MCDM_TEMP_GATED;
        return;
    }
    pa.QuadPart = NM_TSADC_PA;
    ts = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (ts == NULL) {
        A->TsadcState = RKNPU_MCDM_TEMP_NO_MAP;
        return;
    }
    autocon = READ_REGISTER_ULONG((PULONG)(ts + NM_TSADC_AUTO_CON));
    NmLog(A, L"TsadcAutoCon", autocon);
    if (!(autocon & 1u)) {
        MmUnmapIoSpace(ts, PAGE_SIZE);
        A->TsadcState = RKNPU_MCDM_TEMP_NOT_AUTO;
        return;
    }
    A->TsadcVa = ts;
    A->TsadcState = RKNPU_MCDM_TEMP_OK;
    NmLog(A, L"TsadcNpuCode", READ_REGISTER_ULONG((PULONG)(ts + NM_TSADC_DATA(NM_TSADC_NPU_CHANNEL))));
}

static VOID
NmTsadcStop(
    _In_ NM_ADAPTER *A
    )
{
    PUCHAR ts = A->TsadcVa;

    A->TsadcVa = NULL;
    if (A->TsadcState == RKNPU_MCDM_TEMP_OK)
        A->TsadcState = RKNPU_MCDM_TEMP_OFF;
    if (ts != NULL)
        MmUnmapIoSpace(ts, PAGE_SIZE);
}

/* The NPU channel now, in deci-Celsius (DXGK_ADAPTER_PERFDATA.Temperature);
 * 0 without a reading. Any IRQL up to DISPATCH_LEVEL. */
ULONG
NmNpuTempDeciC(
    _In_ NM_ADAPTER *A
    )
{
    PUCHAR ts = A->TsadcVa;
    ULONG code;
    long mc = 0;
    int valid;

    if (ts == NULL || !A->Started)
        return 0;
    code = READ_REGISTER_ULONG((PULONG)(ts + NM_TSADC_DATA(NM_TSADC_NPU_CHANNEL)));
    valid = nm_tsadc_to_millic(code, &mc);
    InterlockedIncrement(&A->TempReads);
    InterlockedExchange(&A->TempLastCode, (LONG)code);
    InterlockedExchange(&A->TempLastMilliC, valid ? (LONG)mc : 0);
    return (ULONG)nm_temp_deci_c(valid, mc);
}

/* The clock as the hardware has it now; the start's reading without one. */
ULONG
NmNpuHzNow(
    _In_ NM_ADAPTER *A
    )
{
    rknpu_clock_info c;

    if (!A->Started || !NpuReadClocks(&A->Npu, &c) || c.dsu0_hz == 0)
        return A->NpuHz;
    return c.dsu0_hz;
}

static NTSTATUS APIENTRY NmStopDevice(IN_CONST_PVOID Context);

static NTSTATUS APIENTRY
NmStartDevice(
    IN_CONST_PVOID Context,
    IN_PDXGK_START_INFO StartInfo,
    IN_PDXGKRNL_INTERFACE Dxgk,
    OUT_PULONG Sources,
    OUT_PULONG Children
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;
    rknpu_clock_info c;
    BOOLEAN clocks;
    NTSTATUS status;

    *Sources = 0;       /* compute only: no VidPN source, no child */
    *Children = 0;
    a->Dxgk = *Dxgk;
    a->Luid = StartInfo->AdapterLuid;
    NmLog(a, L"WddmVersion", NM_WDDM_VERSION);
    NmLog(a, L"DdiInterface", NM_DDI_INTERFACE);
    NmLog(a, L"DxgkInterfaceVersion", Dxgk->Version);
    /* the LUID Task Manager, DXCore and npumcdmtest name the adapter by */
    NmLog(a, L"AdapterLuidLow", StartInfo->AdapterLuid.LowPart);
    NmLog(a, L"AdapterLuidHigh", (ULONG)StartInfo->AdapterLuid.HighPart);

    status = NmMapHardware(a);
    if (!NT_SUCCESS(status)) {
        NmUnmapHardware(a);
        return NmRet(a, L"Fail_MapHardware", status);
    }
    /* rknpu.sys's D0 entry: the PMU and CRU say the NPU is on, stale
     * interrupt state cleared, each core's version recorded */
    status = NpuHwD0Entry(&a->Npu, &c, &clocks);
    if (!NT_SUCCESS(status)) {
        NmUnmapHardware(a);
        return NmRet(a, L"Fail_D0Entry", status);
    }
    NmLog(a, L"ClocksValid", clocks);
    NmLog(a, L"Dsu0Hz", c.dsu0_hz);
    a->NpuHz = clocks ? c.dsu0_hz : 0;
    NmLog(a, L"Core0Version", NpuRd(&a->Npu, NpuCoreBase(&a->Npu, 0) + PC_VERSION));
    NmTsadcStart(a);
    a->Npu.InterruptsConnected = TRUE;
    a->PoweredDown = FALSE;
    a->Started = TRUE;
    /* 1 GHz while working, if the firmware offers it (clock.c); needs Started
     * for _DSM. dxgkrnl sends no job before this returns. */
    NpuClkStart(&a->Npu);
    NmLog(a, L"ClockOfferHz", a->Npu.Clk.OfferHz);
    NmPageStart(a);
    status = NmResetStart(a);
    if (!NT_SUCCESS(status)) {
        (VOID)NmStopDevice(a);
        return NmRet(a, L"Fail_ResetWorker", status);
    }
    /* the "RK3576 NPU" counter sets, as rknpu.sys registers them (perf.c) */
    NpuPerfRegister(&a->Npu);
    NmLog(a, L"Started", 1);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY
NmStopDevice(
    IN_CONST_PVOID Context
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;

    NmLog(a, L"Stopped", 1);
    NmResetStop(a);
    NmPageStop(a);      /* what was recorded runs while the IOMMU is still there */
    if (a->Started) {
        a->Npu.InterruptsConnected = FALSE;
        NpuLockAcquire(a->Npu.JobLock);
        NpuM3D0Exit(&a->Npu);       /* a running job stopped, IOMMU paging off */
        NpuLockRelease(a->Npu.JobLock);
        NpuClkStop(&a->Npu);
        a->Started = FALSE;
    }
    NpuPerfUnregister();
    KeFlushQueuedDpcs();
    NmTsadcStop(a);
    NmUnmapHardware(a);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY
NmRemoveDevice(
    IN_CONST_PVOID Context
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;

    if (!a)
        return STATUS_SUCCESS;
    if (a->Started)
        (VOID)NmStopDevice(a);
    NpuPerfUnregister();
    KeFlushQueuedDpcs();
    NmTsadcStop(a);
    NmUnmapHardware(a);
    NmFree(a);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY
NmDispatchIoRequest(
    IN_CONST_PVOID Context,
    IN_ULONG Source,
    IN_PVIDEO_REQUEST_PACKET Vrp
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Source);
    UNREFERENCED_PARAMETER(Vrp);
    return STATUS_NOT_SUPPORTED;
}

/* No power control: the firmware powers and clocks the NPU, as for rknpu.sys.
 * But what it sets up after a sleep has the IOMMUs off (m3.c). */
static NTSTATUS APIENTRY
NmSetPowerState(
    IN_CONST_PVOID Context,
    IN_ULONG Uid,
    IN_DEVICE_POWER_STATE State,
    IN_POWER_ACTION Action
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;

    UNREFERENCED_PARAMETER(Action);
    if (Uid == DISPLAY_ADAPTER_HW_ID && a)
        NmLog(a, L"AdapterPowerState", (ULONG)State);
    if (Uid == DISPLAY_ADAPTER_HW_ID && a && a->Started) {
        if (State != PowerDeviceD0 && !a->PoweredDown) {
            a->PoweredDown = TRUE;
            NpuMcdmPowerDown(&a->Npu);
        } else if (State == PowerDeviceD0 && a->PoweredDown) {
            NTSTATUS status = NpuMcdmPowerUp(&a->Npu);
            ULONG n;

            a->PoweredDown = FALSE;
            NmLog(a, L"PowerUp", (ULONG)status);
            for (n = 0; n < NM_CORE_NODES; n++)
                NmNodeKick(a, n);
        }
    }
    return STATUS_SUCCESS;
}

static VOID APIENTRY
NmResetDevice(
    IN_CONST_PVOID Context
    )
{
    UNREFERENCED_PARAMETER(Context);
}

static VOID APIENTRY
NmUnload(
    VOID
    )
{
    NpuMapNotifyStop();
}

static NTSTATUS APIENTRY
NmQueryInterface(
    IN_CONST_PVOID Context,
    IN_PQUERY_INTERFACE Qi
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Qi);
    return STATUS_NOT_SUPPORTED;
}

/* No children: an MCDM adapter has no display outputs. */
static NTSTATUS APIENTRY
NmQueryChildRelations(
    IN_CONST_PVOID Context,
    PDXGK_CHILD_DESCRIPTOR Relations,
    IN_ULONG Size
    )
{
    UNREFERENCED_PARAMETER(Context);
    if (Relations && Size)
        RtlZeroMemory(Relations, Size);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY
NmQueryChildStatus(
    IN_CONST_PVOID Context,
    INOUT_PDXGK_CHILD_STATUS Status,
    IN_BOOLEAN NonDestructiveOnly
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Status);
    UNREFERENCED_PARAMETER(NonDestructiveOnly);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY
NmQueryDeviceDescriptor(
    IN_CONST_PVOID Context,
    IN_ULONG ChildUid,
    INOUT_PDXGK_DEVICE_DESCRIPTOR Descriptor
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(ChildUid);
    UNREFERENCED_PARAMETER(Descriptor);
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

static NTSTATUS APIENTRY
NmSetVirtualMachineData(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_SETVIRTUALMACHINEDATA *Arg
    )
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;      /* no paravirtualization (DRIVERCAPS) */
}

static NTSTATUS APIENTRY
NmCollectDiagnosticInfo(
    IN_CONST_PDEVICE_OBJECT Pdo,
    DXGKARG_COLLECTDIAGNOSTICINFO *Arg
    )
{
    UNREFERENCED_PARAMETER(Pdo);
    if (Arg == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)RtlStringCbPrintfA(Arg->BucketingString, sizeof(Arg->BucketingString), "rknpumcdm_%u", (ULONG)NM_BUILD);
    (VOID)RtlStringCbPrintfA(Arg->DescriptionString, sizeof(Arg->DescriptionString),
                             "rknpumcdm build %u, M2, WDDM 0x%x, type %u",
                             (ULONG)NM_BUILD, (ULONG)NM_WDDM_VERSION, (ULONG)Arg->Type);
    Arg->BufferSizeOut = 0;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------- interrupts */

/*
 * dxgkrnl's one ISR for the adapter. Each core is looked at under its own
 * interrupt lock, exactly as rknpu.sys's per-core WDF ISR does (hw.c
 * NpuIsrCore): the job's next task is started here. A finished escaped job
 * is left for the DPC; a finished dxgkrnl job is completed here (command.c
 * NmNodeIsrLocked: its status written, the next queued job started), and
 * dxgkrnl is told once the core's lock is dropped.
 */
static BOOLEAN APIENTRY
NmInterruptRoutine(
    IN_CONST_PVOID Context,
    IN_ULONG MessageNumber
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;
    BOOLEAN ours = FALSE;
    NM_NOTE notes[NM_NOTES_MAX];
    ULONG n, count;

    UNREFERENCED_PARAMETER(MessageNumber);
    if (!a || !a->Npu.Regs)
        return FALSE;
    InterlockedIncrement(&a->IsrCalls);
    for (n = 0; n < NpuCores(&a->Npu); n++) {
        CORE_STATE *core = &a->Npu.Core[n];

        count = 0;
        NpuIntLock(core);
        if (NpuIsrCore(&a->Npu, n))
            ours = TRUE;
        if (n < NM_CORE_NODES)
            count = NmNodeIsrLocked(a, n, notes);
        NpuIntUnlock(core);
        if (count) {
            NmNotify(a, notes, count);
            ours = TRUE;
        }
    }
    if (ours)
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    return ours;
}

static VOID APIENTRY
NmDpcRoutine(
    IN_CONST_PVOID Context
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)Context;
    ULONG n;

    InterlockedIncrement(&a->DpcCalls);
    if (a->Npu.Regs)
        for (n = 0; n < NpuCores(&a->Npu); n++) {
            InterlockedIncrement(&a->Npu.Core[n].DpcCount);
            NpuM3Dpc(&a->Npu, n);       /* completes a finished escaped job: its WAIT wakes */
            if (n < NM_CORE_NODES)
                NmNodeKick(a, n);       /* and a dxgkrnl job waiting for that core starts */
        }
    NmResetWakeIfOwed(a);
    a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
}

/* ------------------------------------------------- adapter information */

static NTSTATUS
NmDriverCaps(
    _In_ NM_ADAPTER *A,
    _In_ const DXGKARG_QUERYADAPTERINFO *Info
    )
{
    DXGK_DRIVERCAPS *caps = (DXGK_DRIVERCAPS *)Info->pOutputData;
    UINT size = Info->OutputDataSize;

    UNREFERENCED_PARAMETER(A);
    if (caps == NULL || !FITS(size, DXGK_DRIVERCAPS, WDDMVersion))
        return STATUS_BUFFER_TOO_SMALL;
    /* Everything the guidelines want zero or FALSE is left so: no pointer,
     * no presentation or flip caps, no SupportNonVGA, no overlays. */
    RtlZeroMemory(caps, size);
    /* the NPU sees 40 bits of physical address (rknpu.h) */
    caps->HighestAcceptableAddress.QuadPart = (1LL << 40) - 1;
    /* Render patches every allocation of the list with SlotId = its index
     * (command.c), as maliwddm's does with the same value: 0 said no slot
     * is valid. */
    caps->MaxAllocationListSlotId = NM_LIST_SIZE;
    caps->InterruptMessageNumber = 0;
    caps->SchedulingCaps.MultiEngineAware = 1;
    caps->SchedulingCaps.PreemptionAware = 1;
    caps->SchedulingCaps.CancelCommandAware = 1;
    /* "Set to TRUE": PreemptCommand at PASSIVE_LEVEL */
    caps->SchedulingCaps.LowIrqlPreemptCommand = 1;
    /* physical ("prototype") addressing: no GpuMmu, no IoMmu */
    caps->MemoryManagementCaps.PagingNode = NM_NODE_PAGING;
    caps->GpuEngineTopology.NbAsymetricProcessingNodes = NM_NODES;
    caps->WDDMVersion = (DXGK_WDDMVERSION)NM_WDDM_VERSION;
    if (FITS(size, DXGK_DRIVERCAPS, PreemptionCaps)) {
        /* An RKNPU job is not preemptible; a queued one can be handed back. */
        caps->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        caps->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
    }
    if (FITS(size, DXGK_DRIVERCAPS, SupportPerEngineTDR))
        caps->SupportPerEngineTDR = TRUE;   /* ResetEngine, QueryEngineStatus, QueryDependentEngineGroup */
    /* The MCDM mark (Microsoft's compute-only sample, CosKmdAdapter.cpp,
     * and the guidelines: "Must be set to TRUE"). */
    if (FITS(size, DXGK_DRIVERCAPS, MiscCaps))
        caps->MiscCaps.ComputeOnly = 1;
    return STATUS_SUCCESS;
}

/* DXGKQAITYPE_QUERYSEGMENT4: the two passes (maliwddm memory.c and
 * wddm2plan.h Mw2SegmentPass): first NbSegment only, then the descriptors. */
C_ASSERT(sizeof(DXGK_QUERYSEGMENTOUT4) == 0x28);

static NTSTATUS
NmQuerySegment4(
    _In_ NM_ADAPTER *A,
    _In_ const DXGKARG_QUERYADAPTERINFO *Info
    )
{
    DXGK_QUERYSEGMENTOUT4 *out = (DXGK_QUERYSEGMENTOUT4 *)Info->pOutputData;
    DXGK_SEGMENTDESCRIPTOR4 *d;
    SIZE_T stride;

    if (out == NULL || Info->OutputDataSize < sizeof(*out))
        return STATUS_BUFFER_TOO_SMALL;
    if (Info->pInputData != NULL && Info->InputDataSize >= sizeof(DXGK_QUERYSEGMENTIN4) &&
        ((const DXGK_QUERYSEGMENTIN4 *)Info->pInputData)->PhysicalAdapterIndex != 0)
        return STATUS_INVALID_PARAMETER;
    if (out->NbSegment == 0) {
        out->NbSegment = 1;
        return STATUS_SUCCESS;
    }
    stride = out->SegmentDescriptorStride != 0 ? out->SegmentDescriptorStride : sizeof(*d);
    if (out->pSegmentDescriptor == NULL || stride < RTL_SIZEOF_THROUGH_FIELD(DXGK_SEGMENTDESCRIPTOR4, CommitLimit))
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(out->pSegmentDescriptor, stride);
    d = (DXGK_SEGMENTDESCRIPTOR4 *)out->pSegmentDescriptor;
    d->BaseAddress.QuadPart = NM_SEGMENT_BASE;  /* nominal: nothing uses aperture offsets */
    d->Size = NM_SEGMENT_SIZE;
    d->CommitLimit = NM_SEGMENT_SIZE;
    d->Flags.Aperture = 1;
    d->Flags.CpuVisible = 1;
    d->Flags.CacheCoherent = 0;         /* the NPU does not snoop the CPU caches */
    /* maliwddm wddm2plan.h: the local budget group, never empty on a UMA
     * part, or dxgmms2's commit telemetry divides by 0 (bugcheck 0x7E) */
    d->Flags.ApplicationTarget = 1;
    d->Flags.LocalBudgetGroup = 1;
    out->NbSegment = 1;
    out->PagingBufferSegmentId = NM_SEGMENT_ID;
    out->PagingBufferSize = 10 * PAGE_SIZE;
    /* PagingOnNode: a record per paging operation (nmpage.h) */
    out->PagingBufferPrivateDataSize = A->PagingOnNode ? NMP_PRIV_BYTES : 0;
    return STATUS_SUCCESS;
}

/* maliwddm wddm2x.c MwQueryPhysicalAdapterCaps: the handle is dxgkrnl's
 * DeviceHandle; the paging node is a real node. */
C_ASSERT(RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS, Flags) == 0x14);

static NTSTATUS
NmPhysicalAdapterCaps(
    _In_ NM_ADAPTER *A,
    _In_ const DXGKARG_QUERYADAPTERINFO *Info
    )
{
    DXGK_PHYSICALADAPTERCAPS *c = (DXGK_PHYSICALADAPTERCAPS *)Info->pOutputData;
    UINT size = Info->OutputDataSize;

    if (c == NULL || size < RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS, Flags))
        return STATUS_BUFFER_TOO_SMALL;
    if (Info->pInputData != NULL && Info->InputDataSize >= sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) &&
        ((const DXGK_QUERYPHYSICALADAPTERCAPSIN *)Info->pInputData)->PhysicalAdapterIndex != 0)
        return STATUS_INVALID_PARAMETER;
    if (A->Dxgk.DeviceHandle == NULL)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(c, size);
    c->NumExecutionNodes = (WORD)NM_NODES;
    c->PagingNodeIndex = (WORD)NM_NODE_PAGING;
    c->DxgkPhysicalAdapterHandle = A->Dxgk.DeviceHandle;
    if (FITS(size, DXGK_PHYSICALADAPTERCAPS, VPRPagingNode))
        c->VPRPagingNode = NM_NODE_PAGING;      /* no VPR; a real node, not a phantom one */
    return STATUS_SUCCESS;
}

/* Asked of WDDM 3.x drivers; answered honestly if a 2.6 one is asked
 * (maliwddm wddm2x.c MwQuery3xCaps). */
static NTSTATUS
NmQuery3xCaps(
    _In_ const DXGKARG_QUERYADAPTERINFO *Info
    )
{
    PVOID out = Info->pOutputData;
    UINT size = Info->OutputDataSize;

    if (out == NULL || size == 0)
        return STATUS_BUFFER_TOO_SMALL;
    switch (Info->Type) {
    case DXGKQAITYPE_WDDMDEVICECAPS:
        RtlZeroMemory(out, size);
        if (size < sizeof(DXGK_WDDMDEVICECAPS))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_WDDMDEVICECAPS *)out)->WDDMVersion = (DXGK_WDDMVERSION)NM_WDDM_VERSION;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_PHYSICAL_MEMORY_CAPS:
        RtlZeroMemory(out, size);
        if (size < sizeof(DXGK_PHYSICAL_MEMORY_CAPS))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_PHYSICAL_MEMORY_CAPS *)out)->HighestVisibleAddress.QuadPart = (1LL << 40) - 1;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_IOMMU_CAPS:
        RtlZeroMemory(out, size);
        return STATUS_SUCCESS;
    case DXGKQAITYPE_HARDWARERESERVEDRANGES:
    case DXGKQAITYPE_HARDWARERESERVEDRANGES2:
        if (size < sizeof(DXGK_HARDWARERESERVEDRANGES))
            return STATUS_BUFFER_TOO_SMALL;
        ((DXGK_HARDWARERESERVEDRANGES *)out)->NumRanges = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/*
 * DXGKQAITYPE_NODEPERFDATA (24), ADAPTERPERFDATA (25), ADAPTERPERFDATA_CAPS
 * (26), GPUVERSION (27), "optional" for an MCDM driver (Microsoft's MCDM
 * KMD implementation guidelines), answered with NodePerfData 1 the way
 * maliwddm answers them (adapter.c MwQueryPerfData, docs/PERFDATA.md):
 * the structures are byte-packed (d3dkmdt.h), dxgkrnl 22621 passed 44
 * bytes for 24 (no MaxTransitionLatency) and 53 for 25, so at least those
 * are taken and at most what fits is written. 24's input is the physical
 * adapter in 31:16 and the node in 15:0; 25's the physical adapter.
 * The NPU clock is what the CRU and the ring's counter say now; the temperature is the TSADC's
 * NPU channel (NmNpuTempDeciC); no fan or power.
 */
#define NM_PERF_NODE_MIN        44u
#define NM_PERF_ADAPTER_MIN     53u
#define NM_PERF_CAPS_MIN        28u
#define NM_PERF_VERSION_MIN     128u

static NTSTATUS
NmPerfOut(
    _In_ const DXGKARG_QUERYADAPTERINFO *Info,
    _In_reads_bytes_(Size) const VOID *Src,
    _In_ ULONG Size,
    _In_ ULONG Need
    )
{
    if (Info->pOutputData == NULL || Info->OutputDataSize < Need)
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(Info->pOutputData, Info->OutputDataSize);
    RtlCopyMemory(Info->pOutputData, Src, Info->OutputDataSize < Size ? Info->OutputDataSize : Size);
    return STATUS_SUCCESS;
}

static NTSTATUS
NmPerfData(
    _In_ NM_ADAPTER *A,
    _In_ const DXGKARG_QUERYADAPTERINFO *Info
    )
{
    ULONG in = 0;

    if (!A->NodePerfData)
        return STATUS_NOT_SUPPORTED;
    if (Info->pInputData != NULL && Info->InputDataSize >= sizeof(ULONG))
        in = *(const ULONG UNALIGNED *)Info->pInputData;
    switch (Info->Type) {
    case DXGKQAITYPE_NODEPERFDATA: {
        DXGK_NODE_PERFDATA d;

        if ((in >> 16) != 0 || (in & 0xFFFF) >= NM_NODES)
            return STATUS_INVALID_PARAMETER;
        RtlZeroMemory(&d, sizeof(d));
        d.Frequency = NmNpuHzNow(A);
        d.MaxFrequency = A->Npu.Clk.On ? A->Npu.Clk.OfferHz : A->NpuHz;
        if (d.MaxFrequency < d.Frequency)
            d.MaxFrequency = d.Frequency;       /* the ring can run a little over 1 GHz */
        d.MaxFrequencyOC = d.MaxFrequency;
        return NmPerfOut(Info, &d, sizeof(d), NM_PERF_NODE_MIN);
    }
    case DXGKQAITYPE_ADAPTERPERFDATA: {
        DXGK_ADAPTER_PERFDATA d;

        if (in != 0)
            return STATUS_INVALID_PARAMETER;
        RtlZeroMemory(&d, sizeof(d));
        d.Temperature = NmNpuTempDeciC(A);     /* deci-Celsius; 0 hides the row */
        d.PowerStateOverride = A->Started ? 1 : 0;
        return NmPerfOut(Info, &d, sizeof(d), NM_PERF_ADAPTER_MIN);
    }
    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: {
        DXGK_ADAPTER_PERFDATACAPS d;

        RtlZeroMemory(&d, sizeof(d));
        if (A->TsadcVa != NULL) {
            d.TemperatureWarning = NM_TEMP_WARNING_DC;
            d.TemperatureMax = NM_TEMP_MAX_DC;
        }
        return NmPerfOut(Info, &d, sizeof(d), NM_PERF_CAPS_MIN);
    }
    case DXGKQAITYPE_GPUVERSION: {
        DXGK_GPUVERSION d;

        RtlZeroMemory(&d, sizeof(d));
        (VOID)RtlStringCbCopyW(d.BiosVersion, sizeof(d.BiosVersion), L"none (SoC NPU)");
        (VOID)RtlStringCbCopyW(d.GpuArchitecture, sizeof(d.GpuArchitecture), L"RK3588 RKNPU");
        return NmPerfOut(Info, &d, sizeof(d), NM_PERF_VERSION_MIN);
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS APIENTRY
NmQueryAdapterInfo(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_QUERYADAPTERINFO *Info
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    ULONG t = (ULONG)Info->Type;
    NTSTATUS st;

    switch (Info->Type) {
    case DXGKQAITYPE_DRIVERCAPS:
        st = NmDriverCaps(a, Info);
        break;
    case DXGKQAITYPE_QUERYSEGMENT4:
        st = NmQuerySegment4(a, Info);
        break;
    case DXGKQAITYPE_PHYSICALADAPTERCAPS:
        st = NmPhysicalAdapterCaps(a, Info);
        break;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        /* none: no F-states, no POWERCOMPONENTINFO to answer */
        if (Info->pOutputData == NULL || Info->OutputDataSize < sizeof(UINT)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            *(UINT *)Info->pOutputData = 0;
            st = STATUS_SUCCESS;
        }
        break;
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        /* one entry per node (maliwddm wddm2plan.h Mw2PerNodeEntries); 64
         * bits, so FormatHistoryBuffer is never needed */
        if (Info->pOutputData == NULL || Info->OutputDataSize < sizeof(DXGKARG_HISTORYBUFFERPRECISION)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            ULONG i, n = Info->OutputDataSize / sizeof(DXGKARG_HISTORYBUFFERPRECISION);

            RtlZeroMemory(Info->pOutputData, Info->OutputDataSize);
            for (i = 0; i < n; i++)
                ((DXGKARG_HISTORYBUFFERPRECISION *)Info->pOutputData)[i].PrecisionBits = 64;
            st = STATUS_SUCCESS;
        }
        break;
    case NM_QAI_64BITONLYCAPS:  /* zero: not restricted to 64-bit processes */
        if (Info->pOutputData && Info->OutputDataSize)
            RtlZeroMemory(Info->pOutputData, Info->OutputDataSize);
        st = STATUS_SUCCESS;
        break;
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        if (Info->pOutputData == NULL || Info->OutputDataSize < sizeof(NM_UMD_INFO)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            NM_UMD_INFO *u = (NM_UMD_INFO *)Info->pOutputData;

            RtlZeroMemory(u, Info->OutputDataSize);
            u->Magic = NM_UMD_INFO_MAGIC;
            u->EscapeVersion = RKNPU_ESCAPE_VERSION;
            u->Soc = a->Npu.Soc->Soc;
            u->Cores = NpuCores(&a->Npu);
            u->WddmVersion = NM_WDDM_VERSION;
            u->Nodes = NM_NODES;
            st = STATUS_SUCCESS;
        }
        break;
    case DXGKQAITYPE_WDDMDEVICECAPS:
    case DXGKQAITYPE_PHYSICAL_MEMORY_CAPS:
    case DXGKQAITYPE_IOMMU_CAPS:
    case DXGKQAITYPE_HARDWARERESERVEDRANGES:
    case DXGKQAITYPE_HARDWARERESERVEDRANGES2:
        st = NmQuery3xCaps(Info);
        break;
    case DXGKQAITYPE_NODEPERFDATA:
    case DXGKQAITYPE_ADAPTERPERFDATA:
    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS:
    case DXGKQAITYPE_GPUVERSION:
        st = NmPerfData(a, Info);
        InterlockedIncrement(&a->PerfAsks[t - DXGKQAITYPE_NODEPERFDATA]);
        InterlockedExchange(&a->PerfStatus[t - DXGKQAITYPE_NODEPERFDATA], (LONG)st);
        break;
    default:
        /* QUERYSEGMENT3, DISPLAY_DRIVERCAPS_EXTENSION and the other display
         * types must not be supported by an MCDM driver */
        st = STATUS_NOT_SUPPORTED;
        break;
    }
    /* each type's first answer, in the trace (maliwddm QAI_<n>) */
    if (t < 64 && !(InterlockedOr64(&a->QaiSeen, 1LL << t) & (1LL << t))) {
        WCHAR name[32];
        UNICODE_STRING us;

        RtlInitEmptyUnicodeString(&us, name, sizeof(name));
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&us, L"QAI_%u", t)))
            NmLog(a, name, (ULONG)st);
    }
    return st;
}

/* ----------------------------------------------------------- the entry */

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    DRIVER_INITIALIZATION_DATA init;
    NTSTATUS status;

    RtlZeroMemory(&init, sizeof(init));
    init.Version = NM_DDI_INTERFACE;

    init.DxgkDdiAddDevice = NmAddDevice;
    init.DxgkDdiStartDevice = NmStartDevice;
    init.DxgkDdiStopDevice = NmStopDevice;
    init.DxgkDdiRemoveDevice = NmRemoveDevice;
    init.DxgkDdiDispatchIoRequest = NmDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = NmInterruptRoutine;
    init.DxgkDdiDpcRoutine = NmDpcRoutine;
    init.DxgkDdiQueryChildRelations = NmQueryChildRelations;
    init.DxgkDdiQueryChildStatus = NmQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = NmQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = NmSetPowerState;
    init.DxgkDdiResetDevice = NmResetDevice;
    init.DxgkDdiUnload = NmUnload;
    init.DxgkDdiQueryInterface = NmQueryInterface;

    init.DxgkDdiQueryAdapterInfo = NmQueryAdapterInfo;
    init.DxgkDdiEscape = NmEscape;
    init.DxgkDdiCreateAllocation = NmCreateAllocation;
    init.DxgkDdiDestroyAllocation = NmDestroyAllocation;
    init.DxgkDdiDescribeAllocation = NmDescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = NmGetStandardAllocationDriverData;
    init.DxgkDdiOpenAllocation = NmOpenAllocation;
    init.DxgkDdiCloseAllocation = NmCloseAllocation;
    init.DxgkDdiBuildPagingBuffer = NmBuildPagingBuffer;

    init.DxgkDdiCreateDevice = NmCreateDevice;
    init.DxgkDdiDestroyDevice = NmDestroyDevice;
    init.DxgkDdiCreateContext = NmCreateContext;
    init.DxgkDdiDestroyContext = NmDestroyContext;
    /* physical addressing: Render, Patch, SubmitCommand */
    init.DxgkDdiRender = NmRender;
    init.DxgkDdiPatch = NmPatch;
    init.DxgkDdiSubmitCommand = NmSubmitCommand;
    init.DxgkDdiPreemptCommand = NmPreemptCommand;
    init.DxgkDdiCancelCommand = NmCancelCommand;
    init.DxgkDdiResetFromTimeout = NmResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = NmRestartFromTimeout;
    init.DxgkDdiCollectDbgInfo = NmCollectDbgInfo;
    init.DxgkDdiGetNodeMetadata = NmGetNodeMetadata;
    init.DxgkDdiResetEngine = NmResetEngine;
    init.DxgkDdiQueryEngineStatus = NmQueryEngineStatus;
    init.DxgkDdiQueryDependentEngineGroup = NmQueryDependentEngineGroup;
    init.DxgkDdiFormatHistoryBuffer = NmFormatHistoryBuffer;
    /* from interface 0x5008 dxgkrnl refuses the start without these two
     * (maliwddm wddm2plan.h Mw2NeedsPowerDdis) */
    init.DxgkDdiCalibrateGpuClock = NmCalibrateGpuClock;
    init.DxgkDdiSetStablePowerState = NmSetStablePowerState;
    init.DxgkDdiSetVirtualMachineData = NmSetVirtualMachineData;
    init.DxgkDdiCollectDiagnosticInfo = NmCollectDiagnosticInfo;

    status = NpuMapNotifyStart();   /* m3.c: user mappings end with their process */
    if (!NT_SUCCESS(status))
        return status;
    status = DxgkInitialize(DriverObject, RegistryPath, &init);
    if (!NT_SUCCESS(status))
        NpuMapNotifyStop();
    return status;
}
