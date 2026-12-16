/*
 * escape.c - rknpumcdm: the KMDF driver's IOCTLs over D3DKMTEscape (M0)
 *
 * include/rknpu_escape.h has the layout. Each escape is handed to the same
 * three dispatchers rknpu.sys uses (hw.c NpuM2DeviceControl, m3.c
 * NpuM3CallerIoctl and NpuM3DeviceControl) with the buffers the I/O manager
 * would have given them, and with the D3DKMT device as the handle that
 * owns buffers and jobs. DxgkDdiEscape runs at PASSIVE_LEVEL in the
 * calling thread, so MAP_BO maps into the caller and a WAIT blocks the
 * caller only, as with DeviceIoControl. The escape is not marked
 * HardwareAccess, so dxgkrnl does not serialise it against other DDIs; the
 * core's own locks do what they do for rknpu.sys.
 *
 * Not board-tested.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rknpumcdm.h"

/*
 * Who may drive the NPU, decided once per D3DKMT device in the creating
 * process: rknpu.sys's rule for opening \\.\RKNPU (driver.c
 * NpuEvtFileCreate). SYSTEM and administrators always; an interactive
 * user only with Device Parameters\UserAccess = 1 in IOMMU mode.
 */
BOOLEAN
NmCallerAdmitted(
    _In_ NM_ADAPTER *A
    )
{
    SECURITY_SUBJECT_CONTEXT sc;
    BOOLEAN admin;

    if (ExGetPreviousMode() == KernelMode)
        return TRUE;
    SeCaptureSubjectContext(&sc);
    SeLockSubjectContext(&sc);
    /* LocalSystem's token carries BUILTIN\Administrators, so SYSTEM passes */
    admin = SeTokenIsAdmin(SeQuerySubjectContextToken(&sc));
    SeUnlockSubjectContext(&sc);
    SeReleaseSubjectContext(&sc);
    return admin || (A->UserAccess && A->Npu.Mmu.On);
}

/* One IOCTL with its buffers set up: M2, then the caller-context codes,
 * then the rest of M3; anything else is STATUS_INVALID_DEVICE_REQUEST. */
static NTSTATUS
NmIoctl(
    _In_ NM_ADAPTER *A,
    _In_ NPU_REQUEST Req,
    _In_ ULONG Code,
    _Out_ ULONG_PTR *Info
    )
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    *Info = 0;
    if (NpuM2DeviceControl(&A->Npu, Req, Code, &status, Info))
        return status;
    if (NpuM3CallerIoctl(&A->Npu, Req, Code, &status, Info))
        return status;
    (VOID)NpuM3DeviceControl(&A->Npu, Req, Code, &status, Info);
    return status;
}

NTSTATUS APIENTRY
NmEscape(
    IN_CONST_HANDLE hAdapter,
    const DXGKARG_ESCAPE *Esc
    )
{
    NM_ADAPTER *a = (NM_ADAPTER *)hAdapter;
    NM_DEVICE *dev = (NM_DEVICE *)Esc->hDevice;
    rknpu_escape_hdr *h = (rknpu_escape_hdr *)Esc->pPrivateDriverData;
    PUCHAR base = (PUCHAR)Esc->pPrivateDriverData;
    NPU_REQ req;
    PVOID scratch = NULL;
    ULONG_PTR got = 0;
    NTSTATUS status;
    ULONG inLen, outLen, outOff;

    if (h == NULL || rknpu_escape_check(h, Esc->PrivateDriverDataSize) != 0) {
        InterlockedIncrement(&a->EscapesRefused);
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement(&a->Escapes);
    h->got = 0;
    if (h->ioctl == RKNPU_ESCAPE_PING) {
        /* how xport_d3dkmt.c and npumcdmtest find this adapter */
        h->got = RKNPU_ESCAPE_VERSION;
        h->status = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }
    if (!a->Started) {
        h->status = STATUS_DEVICE_NOT_READY;
        return STATUS_SUCCESS;
    }
    /* a buffer or a job needs an owner, and the owner must be let in */
    if (dev == NULL) {
        h->status = STATUS_INVALID_HANDLE;
        return STATUS_SUCCESS;
    }
    if (!dev->Admitted) {
        InterlockedIncrement(&a->EscapesRefused);
        h->status = STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    }
    InterlockedIncrement(&dev->Escapes);

    inLen = h->in_len;
    outLen = h->out_len;
    outOff = rknpu_escape_out_off(inLen);
    RtlZeroMemory(&req, sizeof(req));
    req.Owner = (NPU_OWNER)dev;
    if (RKNPU_IOCTL_METHOD(h->ioctl) == METHOD_BUFFERED) {
        /* the I/O manager's system buffer: one buffer, input first */
        SIZE_T n = inLen > outLen ? inLen : outLen;

        if (n) {
            scratch = ExAllocatePool2(POOL_FLAG_NON_PAGED, n, NM_TAG);
            if (!scratch) {
                h->status = STATUS_INSUFFICIENT_RESOURCES;
                return STATUS_SUCCESS;
            }
            if (inLen)
                RtlCopyMemory(scratch, base + sizeof(*h), inLen);
        }
        req.In = inLen ? scratch : NULL;
        req.InLen = inLen;
        req.Out = outLen ? scratch : NULL;
        req.OutLen = outLen;
    } else {
        /* METHOD_IN_DIRECT (WRITE_BO) and METHOD_OUT_DIRECT (READ_BO):
         * the input buffer, and the data buffer the MDL would describe */
        req.In = inLen ? base + sizeof(*h) : NULL;
        req.InLen = inLen;
        req.Out = outLen ? base + outOff : NULL;
        req.OutLen = outLen;
    }

    status = NmIoctl(a, &req, h->ioctl, &got);
    if (got > outLen)
        got = outLen;
    if (scratch) {
        if (NT_SUCCESS(status) && got)
            RtlCopyMemory(base + outOff, scratch, got);
        ExFreePoolWithTag(scratch, NM_TAG);
    }
    h->status = status;
    h->got = (ULONG)got;
    return STATUS_SUCCESS;
}
