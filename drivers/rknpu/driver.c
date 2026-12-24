/*
 * driver.c - RK3576 NPU (RKNN, two cores) and RK3588 NPU (three cores):
 *            device, interrupts, M2 IOCTLs
 *
 * The RK3588 (ACPI\RKCP3588, the edk2-rk3588 fork for the TaishanPi 4M)
 * is the same driver with another NPU_SOC (below): three cores at
 * 0xFDAB0000 + 0x10000 * n, GSIV 142, 143 and 144, core 0 with two IOMMU
 * instances and cores 1 and 2 with one, each core with a CBUF of its own,
 * and mainline rocket's RK3588 PC_TASK_CON. What follows says RK3576 where
 * it was written for it; the RK3588 differences are in NPU_SOC.
 *
 * A KMDF function driver for ACPI\RKCP3576, which edk2-rk3576 publishes in
 * an SSDT (Npu.asl, OEM table ID RKNPU) only when "NPU (experimental)" is
 * enabled in setup. The firmware sets the rail, powers PD_NPU, PD_NPUTOP,
 * PD_NPU0 and PD_NPU1, sets clk_rknn_dsu0 and opens the gates (Npu.c); the
 * SSDT's _STA reports the device only while all of that holds. This driver
 * touches none of it and has no power management of its own: D0 entry and
 * exit do not change power, clocks or resets.
 *
 * What M2 does:
 *   - maps the 64 KiB register window (_CRS memory 0: both cores, each with
 *     pc, cna, core and two IOMMU instances);
 *   - connects both interrupts (_CRS interrupt 0 = GSIV 279, core 0 and its
 *     IOMMU; interrupt 1 = GSIV 280, core 1 and its IOMMU). The ISR acks
 *     what it finds, the DPC counts. No job is ever started in M2, so the
 *     counts are expected to stay 0;
 *   - creates \\.\RKNPU, administrators and SYSTEM only (interactive users
 *     too with Device Parameters\UserAccess = 1 and the IOMMU on: see
 *     NpuEvtFileCreate), one handle at a
 *     time, with GET_INFO and READ_REGS. Both only read.
 *
 * The only register writes this driver makes, all to the PC block of a
 * core: INTERRUPT_MASK = 0 and INTERRUPT_CLEAR = 0x1ffff at D0 entry (stale
 * state from firmware or a previous OS), and in the ISR, when the PC block
 * raised the interrupt, INTERRUPT_MASK = 0, OPERATION_ENABLE = 0 and
 * INTERRUPT_CLEAR = 0x1ffff, which is what rocket_job_irq_handler() and
 * rocket_job_handle_irq() write. An IOMMU interrupt is acked with its own
 * INT_CLEAR. Nothing writes GLOBAL_OPERATION_ENABLE (0xf008): from core 0's
 * window it hits NPU1 in single-core mode.
 *
 * M6 (iommu.c) programs the four IOMMU instances in the same window: their
 * page table, paging on before a job, off before a reset and at D0 exit,
 * and the fault interrupt. It also lets more than one handle open the device
 * and makes the queue parallel, so both cores can be driven at once.
 *
 * perf.c publishes the job counters as Windows performance counters
 * ("RK3576 NPU", one instance per core, and "RK3576 NPU Memory").
 *
 * M3 (m3.c) adds buffers, job submission, completion and a core reset, all
 * behind IOCTLs of their own (0x810 on). The writes above stay the only ones
 * until one of those is called; then the job registers rocket writes are
 * written too (m3.c says which). The ISR hands a job's DPU interrupt to m3.c
 * first and keeps the M2 handling for everything else.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpu.h"
#include <acpiioct.h>      /* NpuOsEvalAcpi */

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_UNLOAD NpuEvtDriverUnload;
EVT_WDF_DRIVER_DEVICE_ADD NpuEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE NpuEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE NpuEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY NpuEvtD0Entry;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED NpuEvtD0EntryPostInterrupts;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED NpuEvtD0ExitPreInterrupts;
EVT_WDF_INTERRUPT_ISR NpuEvtIsr;
EVT_WDF_INTERRUPT_DPC NpuEvtDpc;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL NpuEvtIoDeviceControl;
EVT_WDF_IO_IN_CALLER_CONTEXT NpuEvtIoInCallerContext;
EVT_WDF_FILE_CLEANUP NpuEvtFileCleanup;
EVT_WDF_FILE_CLOSE NpuEvtFileClose;
EVT_WDF_DEVICE_FILE_CREATE NpuEvtFileCreate;
EVT_WDF_OBJECT_CONTEXT_CLEANUP NpuEvtDeviceCleanup;

/* The SoC tables, the PMU and CRU reads, the per-core interrupt work and the
 * M2 IOCTLs are in hw.c, shared with rknpumcdm.sys. */

/* -------------------------------------------------------- interrupts */

BOOLEAN
NpuEvtIsr(
    _In_ WDFINTERRUPT Interrupt,
    _In_ ULONG MessageID
    )
{
    PDEVICE_CONTEXT ctx = GetContext(WdfInterruptGetDevice(Interrupt));
    ULONG n = GetInterruptContext(Interrupt)->CoreIndex;

    UNREFERENCED_PARAMETER(MessageID);

    /* hw.c, under this interrupt's lock */
    if (!NpuIsrCore(ctx, n))
        return FALSE;
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
NpuEvtDpc(
    _In_ WDFINTERRUPT Interrupt,
    _In_ WDFOBJECT AssociatedObject
    )
{
    PDEVICE_CONTEXT ctx = GetContext(WdfInterruptGetDevice(Interrupt));
    ULONG n = GetInterruptContext(Interrupt)->CoreIndex;

    UNREFERENCED_PARAMETER(AssociatedObject);

    InterlockedIncrement(&ctx->Core[n].DpcCount);
    NpuM3Dpc(ctx, n);       /* completes a finished job */
}

/* ---------------------------------------------------------- hardware */

NTSTATUS
NpuEvtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    PHYSICAL_ADDRESS pa;
    ULONG i, nmem = 0, nint = 0;

    for (i = 0; i < WdfCmResourceListGetCount(ResourcesTranslated); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);

        if (d->Type == CmResourceTypeMemory) {
            if (nmem == 0) {
                ctx->RegsPa = d->u.Memory.Start;
                ctx->RegsLen = d->u.Memory.Length;
            }
            nmem++;
        }
    }
    /* The raw list keeps the GSIV in the vector field; for GET_INFO only. */
    for (i = 0; i < WdfCmResourceListGetCount(ResourcesRaw); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesRaw, i);

        if (d->Type == CmResourceTypeInterrupt) {
            if (nint < RKNPU_NUM_CORES)
                ctx->Core[nint].Gsiv = d->u.Interrupt.Vector;
            nint++;
        }
    }
    if (nmem == 0 || ctx->RegsLen < ctx->Soc->RegsLen || nint < NpuCores(ctx)) {
        RKNPU_LOG("resources: %u memory (first 0x%llx+0x%llx), %u interrupts; need 0x%x bytes and %u",
                  nmem, ctx->RegsPa.QuadPart, (ULONGLONG)ctx->RegsLen, nint, ctx->Soc->RegsLen,
                  NpuCores(ctx));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->Regs = (PUCHAR)MmMapIoSpaceEx(ctx->RegsPa, ctx->Soc->RegsLen, PAGE_READWRITE | PAGE_NOCACHE);
    if (!ctx->Regs)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* Not in _CRS, and not fatal: GET_INFO then reports no clocks. */
    pa.QuadPart = (LONGLONG)ctx->Soc->PmuPa;
    ctx->Pmu = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)ctx->Soc->CruPa;
    ctx->Cru = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);

    RKNPU_LOG("RK%x: registers at 0x%llx+0x%llx, GSIV %u/%u/%u, PMU %s, CRU %s",
              ctx->Soc->Soc, ctx->RegsPa.QuadPart, (ULONGLONG)ctx->RegsLen, ctx->Core[0].Gsiv,
              ctx->Core[1].Gsiv, ctx->Core[2].Gsiv,
              ctx->Pmu ? "mapped" : "not mapped", ctx->Cru ? "mapped" : "not mapped");
    return STATUS_SUCCESS;
}

NTSTATUS
NpuEvtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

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
    return STATUS_SUCCESS;
}

/*
 * The first board run's answer, on disk: what `rknputest info` checks, under
 * Device Parameters as DWORDs, written at every D0 entry (PASSIVE_LEVEL) so
 * `reg query` reads it with no tool at all:
 *   ProbeSoc 0x3576 / 0x3588, ProbeCores, ProbeDomainsOn, ProbePmuStatus,
 *   ProbePmuRepair, ProbeDsu0Hz, ProbeDsu0Mux,
 *   ProbeCore<n>Version, ProbeCore<n>VersionNum, ProbeCore<n>Gsiv,
 *   ProbeCore<n>Mmu0, ProbeCore<n>Mmu1 (MMU STATUS; 0 for an instance the
 *   core does not have).
 * Reads only; no flush (D0 entry is not a hang suspect).
 */
static VOID
NpuProbeSet(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ PCWSTR Name,
    _In_ ULONG Value
    )
{
    UNICODE_STRING n;

    RtlInitUnicodeString(&n, Name);
    (VOID)WdfRegistryAssignULong(Ctx->CrumbKey, &n, Value);
}

static VOID
NpuProbeReport(
    _In_ PDEVICE_CONTEXT Ctx,
    _In_ const rknpu_clock_info *C,
    _In_ BOOLEAN ClocksValid
    )
{
    static const PCWSTR nm[RKNPU_NUM_CORES][5] = {
        { L"ProbeCore0Version", L"ProbeCore0VersionNum", L"ProbeCore0Gsiv", L"ProbeCore0Mmu0", L"ProbeCore0Mmu1" },
        { L"ProbeCore1Version", L"ProbeCore1VersionNum", L"ProbeCore1Gsiv", L"ProbeCore1Mmu0", L"ProbeCore1Mmu1" },
        { L"ProbeCore2Version", L"ProbeCore2VersionNum", L"ProbeCore2Gsiv", L"ProbeCore2Mmu0", L"ProbeCore2Mmu1" },
    };
    ULONG n;

    if (!Ctx->CrumbKey)
        return;
    NpuProbeSet(Ctx, L"ProbeSoc", Ctx->Soc->Soc);
    NpuProbeSet(Ctx, L"ProbeCores", NpuCores(Ctx));
    NpuProbeSet(Ctx, L"ProbeDomainsOn", ClocksValid ? (NpuDomainsOn(Ctx->Soc, C) ? 1 : 0) : 0xFFFFFFFFu);
    NpuProbeSet(Ctx, L"ProbePmuStatus", C->pmu_status);
    NpuProbeSet(Ctx, L"ProbePmuRepair", C->pmu_repair);
    NpuProbeSet(Ctx, L"ProbeDsu0Hz", C->dsu0_hz);
    NpuProbeSet(Ctx, L"ProbeDsu0Mux", C->dsu0_mux);
    for (n = 0; n < NpuCores(Ctx); n++) {
        ULONG base = NpuCoreBase(Ctx, n);

        NpuProbeSet(Ctx, nm[n][0], NpuRd(Ctx, base + PC_VERSION));
        NpuProbeSet(Ctx, nm[n][1], NpuRd(Ctx, base + PC_VERSION_NUM));
        NpuProbeSet(Ctx, nm[n][2], Ctx->Core[n].Gsiv);
        NpuProbeSet(Ctx, nm[n][3], NpuRd(Ctx, NpuMmuBase(Ctx, n, 0) + RK_MMU_STATUS));
        NpuProbeSet(Ctx, nm[n][4], NpuMmuCount(Ctx, n) > 1 ? NpuRd(Ctx, NpuMmuBase(Ctx, n, 1) + RK_MMU_STATUS) : 0);
    }
}


NTSTATUS
NpuEvtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    rknpu_clock_info c;
    BOOLEAN clocks;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    status = NpuHwD0Entry(ctx, &c, &clocks);    /* hw.c */
    if (!NT_SUCCESS(status))
        return status;
    NpuProbeReport(ctx, &c, clocks);
    return STATUS_SUCCESS;
}

NTSTATUS
NpuEvtD0EntryPostInterrupts(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    UNREFERENCED_PARAMETER(PreviousState);
    GetContext(Device)->InterruptsConnected = TRUE;
    NpuClkStart(GetContext(Device));
    return STATUS_SUCCESS;
}

/* No power change. A job still running (M3) is stopped; otherwise no register access. */
NTSTATUS
NpuEvtD0ExitPreInterrupts(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
    )
{
    UNREFERENCED_PARAMETER(TargetState);
    GetContext(Device)->InterruptsConnected = FALSE;
    /* FREE_BO and a closing handle do not come by the queue */
    NpuLockAcquire(GetContext(Device)->JobLock);
    NpuM3D0Exit(GetContext(Device));
    NpuLockRelease(GetContext(Device)->JobLock);
    NpuClkStop(GetContext(Device));
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------- dispatch */

VOID
NpuEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode
    )
{
    PDEVICE_CONTEXT ctx = GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    /* M2 (hw.c), then M3 (m3.c); anything neither knows, reserved codes
     * included, is STATUS_INVALID_DEVICE_REQUEST */
    if (!NpuM2DeviceControl(ctx, Request, IoControlCode, &status, &info))
        NpuM3DeviceControl(ctx, Request, IoControlCode, &status, &info);
    WdfRequestCompleteWithInformation(Request, status, info);
}

/*
 * MAP_BO, UNMAP_BO and FREE_BO need the caller's address space (a mapping is
 * made and undone in the process that holds it); m3.c completes those here.
 * Everything else goes to the queue as in M2.
 */
VOID
NpuEvtIoInCallerContext(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
    )
{
    WDF_REQUEST_PARAMETERS params;
    NTSTATUS status;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if (params.Type == WdfRequestTypeDeviceControl &&
        NpuM3InCallerContext(GetContext(Device), Request, params.Parameters.DeviceIoControl.IoControlCode))
        return;
    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status))
        WdfRequestComplete(Request, status);
}

/* The handle closes, in its process: its jobs end and its buffers go (m3.c). */
VOID
NpuEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject
    )
{
    NpuM3FileCleanup(GetContext(WdfFileObjectGetDevice(FileObject)), FileObject);
}

/* No request of the handle is left. */
VOID
NpuEvtFileClose(
    _In_ WDFFILEOBJECT FileObject
    )
{
    PFILE_CONTEXT f = GetFileContext(FileObject);

    NpuDomPut(GetContext(WdfFileObjectGetDevice(FileObject)), f->Dom);
    f->Dom = NULL;
}

VOID
NpuEvtDeviceCleanup(
    _In_ WDFOBJECT Object
    )
{
    NpuPerfUnregister();    /* first: no counter callback reads the context after this */
    NpuM3FreeAll(GetContext((WDFDEVICE)Object));
    NpuMmuFree(GetContext((WDFDEVICE)Object));     /* M6: the page tables, last */
}

/* ------------------------------------------------------------- setup */

static NTSTATUS
NpuCreateInterrupt(
    _In_ WDFDEVICE Device,
    _In_ ULONG CoreIndex,
    _Out_ WDFINTERRUPT *Interrupt
    )
{
    WDF_INTERRUPT_CONFIG icfg;
    WDF_OBJECT_ATTRIBUTES attr;
    NTSTATUS status;

    WDF_INTERRUPT_CONFIG_INIT(&icfg, NpuEvtIsr, NpuEvtDpc);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, INTERRUPT_CONTEXT);
    status = WdfInterruptCreate(Device, &icfg, &attr, Interrupt);
    if (NT_SUCCESS(status))
        GetInterruptContext(*Interrupt)->CoreIndex = CoreIndex;
    return status;
}

/*
 * WHO MAY OPEN \\.\RKNPU. The device's security descriptor (this SDDL, and
 * the same string as the device's Security value in rknpu.inf, which PnP
 * applies to the whole stack whatever the setup class) lets SYSTEM,
 * administrators and interactive users ask; this callback decides.
 *
 * SYSTEM and administrators: always. An interactive user who is neither:
 * only with Device Parameters\UserAccess = 1 (set by charsiu-install.ps1,
 * read when the device is added, so it takes a restart) AND the IOMMU on.
 * In IOMMU mode every address a stream can program is one of five
 * registers, each checked against the caller's own buffers (m3.c), and the
 * NPU reaches only mapped buffers; in bypass mode (M6Iommu = 0, or
 * M4AllowUnlisted = 1, or an IOMMU that could not be set up at start) a
 * stream's unchecked sizes reach physical memory, so it stays SYSTEM and
 * administrators only. On Linux the accel node is the video group's.
 */
static BOOLEAN
NpuCallerIsAdmin(
    _In_ WDFREQUEST Request
    )
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PIO_SECURITY_CONTEXT sc = sp->Parameters.Create.SecurityContext;

    if (!sc || !sc->AccessState)
        return FALSE;
    /* LocalSystem's token carries BUILTIN\Administrators, so SYSTEM passes */
    return SeTokenIsAdmin(SeQuerySubjectContextToken(&sc->AccessState->SubjectSecurityContext));
}

VOID
NpuEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject
    )
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    BOOLEAN admin = WdfRequestGetRequestorMode(Request) != UserMode || NpuCallerIsAdmin(Request);
    PEPROCESS process;

    GetFileContext(FileObject)->Admin = admin;
    if (!admin && !(ctx->UserAccess && ctx->Mmu.On)) {
        WdfRequestComplete(Request, STATUS_ACCESS_DENIED);
        return;
    }
    /* the opener's directory, wherever the handle goes later */
    process = IoGetRequestorProcess(WdfRequestWdmGetIrp(Request));
    GetFileContext(FileObject)->Dom = NpuDomGet(ctx, process ? process : PsGetCurrentProcess());
    WdfRequestComplete(Request, GetFileContext(FileObject)->Dom ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES);
}

BOOLEAN
NpuOwnerIsAdmin(
    _In_opt_ NPU_OWNER Owner
    )
{
    return Owner != NULL && GetFileContext(Owner)->Admin;
}

BOOLEAN
NpuOwnerIsClosed(
    _In_opt_ NPU_OWNER Owner
    )
{
    return Owner == NULL || GetFileContext(Owner)->Closed;
}

PNPU_DOM
NpuOwnerDom(
    _In_ NPU_OWNER Owner
    )
{
    return GetFileContext(Owner)->Dom;
}

VOID
NpuOwnerClose(
    _In_ NPU_OWNER Owner
    )
{
    GetFileContext(Owner)->Closed = TRUE;
}

/*
 * Which SoC: the hardware ID the firmware's SSDT gave the device. The
 * interrupt objects are made in device add, before the resources are seen,
 * so this has to be known here; anything not RKCP3588 is the RK3576.
 */
static const NPU_SOC *
NpuSocFromHardwareId(
    _In_ PWDFDEVICE_INIT DeviceInit
    )
{
    WCHAR ids[256];
    ULONG len = 0, i;

    RtlZeroMemory(ids, sizeof(ids));
    if (!NT_SUCCESS(WdfFdoInitQueryProperty(DeviceInit, DevicePropertyHardwareID,
                                            sizeof(ids) - 2 * sizeof(WCHAR), ids, &len)))
        return &NpuSocRk3576;
    /* a MULTI_SZ: any entry that contains RKCP3588 */
    for (i = 0; i + 8 <= ARRAYSIZE(ids) - 2; i++)
        if (ids[i] == L'R' && ids[i + 1] == L'K' && ids[i + 2] == L'C' && ids[i + 3] == L'P' &&
            ids[i + 4] == L'3' && ids[i + 5] == L'5' && ids[i + 6] == L'8' && ids[i + 7] == L'8')
            return &NpuSocRk3588;
    return &NpuSocRk3576;
}

/* Device Parameters values that decide the device's security, read before
 * the device object exists (m3.c reads the rest at start). */
static ULONG
NpuInitQueryULong(
    _In_ WDFKEY Key,
    _In_ PCWSTR Name,
    _In_ ULONG Default
    )
{
    UNICODE_STRING n;
    ULONG v;

    RtlInitUnicodeString(&n, Name);
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)))
        return v;
    return Default;
}

NTSTATUS
NpuEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr, fattr;
    WDF_FILEOBJECT_CONFIG fcfg;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;
    ULONG n;
    DECLARE_CONST_UNICODE_STRING(name, RKNPU_NT_NAME);
    DECLARE_CONST_UNICODE_STRING(link, RKNPU_DOS_NAME);
    /* the same string as rknpu.inf's Security value; NpuEvtFileCreate decides
     * which interactive users get in */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)");
    BOOLEAN userAccess = FALSE;
    const NPU_SOC *soc;
    WDFKEY key;

    UNREFERENCED_PARAMETER(Driver);

    soc = NpuSocFromHardwareId(DeviceInit);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = NpuEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = NpuEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = NpuEvtD0Entry;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = NpuEvtD0EntryPostInterrupts;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = NpuEvtD0ExitPreInterrupts;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_FILEOBJECT_CONFIG_INIT(&fcfg, NpuEvtFileCreate, NpuEvtFileClose, NpuEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fattr, FILE_CONTEXT);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fcfg, &fattr);
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, NpuEvtIoInCallerContext);

    /* M6: not exclusive; charsiu opens one handle per core. Each handle
     * owns its buffers and jobs (m3.c), as in M4. */
    WdfDeviceInitSetExclusive(DeviceInit, FALSE);
    status = WdfDeviceInitAssignName(DeviceInit, &name);
    if (!NT_SUCCESS(status))
        return status;
    if (NT_SUCCESS(WdfFdoInitOpenRegistryKey(DeviceInit, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        userAccess = NpuInitQueryULong(key, L"UserAccess", 0) == 1 &&
                     NpuInitQueryULong(key, L"M6Iommu", 1) != 0 &&
                     NpuInitQueryULong(key, L"M4AllowUnlisted", 0) != 1;
        WdfRegistryClose(key);
    }
    status = WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    attr.EvtCleanupCallback = NpuEvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = GetContext(device);
    ctx->Device = device;
    ctx->Soc = soc;
    ctx->UserAccess = userAccess;
    RKNPU_LOG("%ws: RK%x, %u cores", soc->HardwareId, soc->Soc, soc->Cores);
    if (userAccess)
        RKNPU_LOG("UserAccess = 1: interactive users may open the device in IOMMU mode");
    status = NpuM3DeviceInit(ctx);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateSymbolicLink(device, &link);
    if (!NT_SUCCESS(status))
        return status;

    /* Interrupt objects take the interrupt resources in creation order:
     * RK3576 GSIV 279 (core 0), then 280 (core 1); RK3588 142, 143, 144. */
    for (n = 0; n < NpuCores(ctx); n++) {
        status = NpuCreateInterrupt(device, n, &ctx->Core[n].Interrupt);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* M6: parallel, so a WAIT that blocks does not hold up the other core */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = NpuEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &attr, &ctx->Queue);
    if (!NT_SUCCESS(status))
        return status;

    /* Performance counters (perf.c): optional, the device starts without them */
    NpuPerfRegister(ctx);
    return STATUS_SUCCESS;
}

VOID
NpuEvtDriverUnload(
    _In_ WDFDRIVER Driver
    )
{
    UNREFERENCED_PARAMETER(Driver);
    NpuMapNotifyStop();
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG cfg;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&cfg, NpuEvtDeviceAdd);
    cfg.EvtDriverUnload = NpuEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status))
        return status;
    return NpuMapNotifyStart();     /* m3.c: user mappings end with their process */
}

/*
 * IOCTL_ACPI_EVAL_METHOD down the device's own stack, 2 s timeout: the
 * _DSM core reset (m3.c NpuDsmCall).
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
    WDF_MEMORY_DESCRIPTOR ind, outd;
    WDF_REQUEST_SEND_OPTIONS opt;

    *Got = 0;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&ind, In, InLen);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outd, Out, OutLen);
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_SEC(2));
    return WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(Ctx->Device), NULL,
                                             IOCTL_ACPI_EVAL_METHOD, &ind, &outd, &opt, Got);
}
