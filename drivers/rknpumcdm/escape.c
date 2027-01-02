/*
 * escape.c - rknpumcdm: the KMDF driver's IOCTLs over D3DKMTEscape (M0),
 *            and the Render path's own
 *
 * include/rknpu_escape.h has the layout; include/rknpu_mcdm.h the M1 codes
 * (MCDM_INFO, MCDM_ALLOC), MCDM_SYNC and MCDM_TRIO* (trio.c), answered here before the core sees the escape. Each escape is handed to the same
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
    _In_ NM_ADAPTER *A,
    _Out_ BOOLEAN *Admin
    )
{
    SECURITY_SUBJECT_CONTEXT sc;
    BOOLEAN admin;

    *Admin = TRUE;
    if (ExGetPreviousMode() == KernelMode)
        return TRUE;
    SeCaptureSubjectContext(&sc);
    SeLockSubjectContext(&sc);
    /* LocalSystem's token carries BUILTIN\Administrators, so SYSTEM passes */
    /* A token impersonated below SecurityImpersonation names someone the
     * thread may not act as: the I/O manager would refuse it, so does this. */
    admin = !(sc.ClientToken != NULL && sc.ImpersonationLevel < SecurityImpersonation) &&
            SeTokenIsAdmin(SeQuerySubjectContextToken(&sc));
    SeUnlockSubjectContext(&sc);
    SeReleaseSubjectContext(&sc);
    *Admin = admin;
    return admin || (A->UserAccess && A->Npu.Mmu.On);
}

BOOLEAN
NpuOwnerIsAdmin(
    _In_opt_ NPU_OWNER Owner
    )
{
    return Owner != NULL && ((NM_DEVICE *)Owner)->Admin;
}

/* dxgkrnl destroys a device once no escape of it is left. */
BOOLEAN
NpuOwnerIsClosed(
    _In_opt_ NPU_OWNER Owner
    )
{
    return Owner == NULL;
}

PNPU_DOM
NpuOwnerDom(
    _In_ NPU_OWNER Owner
    )
{
    return ((NM_DEVICE *)Owner)->Dom;
}

VOID
NpuOwnerClose(
    _In_ NPU_OWNER Owner
    )
{
    UNREFERENCED_PARAMETER(Owner);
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

/* MCDM_INFO, MCDM_ALLOC, MCDM_SYNC and MCDM_TRIO* (include/rknpu_mcdm.h), METHOD_BUFFERED. */
static NTSTATUS
NmMcdmIoctl(
    _In_ NM_ADAPTER *A,
    _In_ NM_DEVICE *Dev,
    _In_ NPU_REQUEST Req,
    _In_ ULONG Code,
    _Out_ ULONG_PTR *Info
    )
{
    *Info = 0;
    if (Code == IOCTL_RKNPU_MCDM_INFO) {
        rknpu_mcdm_info mi;

        /* a caller built before the A/B switches asks for the first
         * RKNPU_MCDM_INFO_V1_SIZE bytes and gets them */
        if (Req->Out == NULL || Req->OutLen < RKNPU_MCDM_INFO_V1_SIZE)
            return STATUS_BUFFER_TOO_SMALL;
        NmMcdmInfo(A, &mi);
        *Info = Req->OutLen < sizeof(mi) ? Req->OutLen : sizeof(mi);
        RtlCopyMemory(Req->Out, &mi, *Info);
        return STATUS_SUCCESS;
    } else if (Code == IOCTL_RKNPU_MCDM_SYNC) {
        rknpu_mcdm_sync_in in;
        NTSTATUS status;

        if (Req->In == NULL || Req->InLen < sizeof(in) || Req->Out == NULL ||
            Req->OutLen < sizeof(rknpu_mcdm_sync_out))
            return STATUS_BUFFER_TOO_SMALL;
        in = *(const rknpu_mcdm_sync_in *)Req->In;      /* one buffer: copy the input first */
        status = NmRangeSync(A, Dev, &in, (rknpu_mcdm_sync_out *)Req->Out);
        if (NT_SUCCESS(status))
            *Info = sizeof(rknpu_mcdm_sync_out);
        return status;
    } else if (Code == IOCTL_RKNPU_MCDM_TRIO) {
        rknpu_mcdm_trio_out out;        /* one buffer: written when the jobs in it are done with */
        NTSTATUS status;

        if (Req->In == NULL || Req->InLen < sizeof(rknpu_mcdm_trio_in) || Req->Out == NULL ||
            Req->OutLen < RKNPU_MCDM_TRIO_OUT_V1)
            return STATUS_BUFFER_TOO_SMALL;
        status = NmTrioSubmit(A, Dev, (const rknpu_mcdm_trio_in *)Req->In, (ULONG)Req->InLen, &out);
        if (NT_SUCCESS(status)) {
            *Info = Req->OutLen < sizeof(out) ? Req->OutLen : sizeof(out);
            RtlCopyMemory(Req->Out, &out, *Info);
        }
        return status;
    } else if (Code == IOCTL_RKNPU_MCDM_TRIO_WAIT) {
        rknpu_mcdm_trio_wait_in in;
        NTSTATUS status;

        if (Req->In == NULL || Req->InLen < sizeof(in) || Req->Out == NULL ||
            Req->OutLen < sizeof(rknpu_mcdm_trio_wait_out))
            return STATUS_BUFFER_TOO_SMALL;
        in = *(const rknpu_mcdm_trio_wait_in *)Req->In; /* one buffer: copy the input first */
        status = NmTrioWait(A, Dev, &in, (rknpu_mcdm_trio_wait_out *)Req->Out);
        if (NT_SUCCESS(status))
            *Info = sizeof(rknpu_mcdm_trio_wait_out);
        return status;
    } else if (Code == IOCTL_RKNPU_MCDM_TRIO_INFO) {
        rknpu_mcdm_trio_info ti;

        /* a caller that knows fewer fields gets those */
        if (Req->Out == NULL || Req->OutLen < RKNPU_MCDM_TRIO_INFO_V1_SIZE)
            return STATUS_BUFFER_TOO_SMALL;
        NmTrioInfo(A, Dev, &ti);
        *Info = Req->OutLen < sizeof(ti) ? Req->OutLen : sizeof(ti);
        RtlCopyMemory(Req->Out, &ti, *Info);
        return STATUS_SUCCESS;
    } else if (Code == IOCTL_RKNPU_MCDM_ACCT_END) {
        ULONG n;

        for (n = 0; n < NM_CORE_NODES; n++)
            NmAcctEnd(A, n, Dev);
        return STATUS_SUCCESS;
    } else {
        rknpu_mcdm_alloc_in in;
        NTSTATUS status;

        if (Req->In == NULL || Req->InLen < sizeof(in) || Req->Out == NULL ||
            Req->OutLen < sizeof(rknpu_mcdm_alloc_out))
            return STATUS_BUFFER_TOO_SMALL;
        in = *(const rknpu_mcdm_alloc_in *)Req->In;     /* one buffer: copy the input first */
        status = NmAllocInfo(A, Dev, &in, (rknpu_mcdm_alloc_out *)Req->Out);
        if (NT_SUCCESS(status))
            *Info = sizeof(rknpu_mcdm_alloc_out);
        return status;
    }
}

/* The SUBMIT gate on core N (command.c's queue): FALSE if the queue has
 * work, otherwise the queue holds off until NmEscapeSubmitLeave. */
static BOOLEAN
NmEscapeSubmitEnter(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &A->Npu.Core[N];
    NM_NODE *q = &A->Node[N];
    BOOLEAN ok;

    NpuIntLock(core);
    ok = !q->S.Running && q->S.Count == 0 && !q->S.Resetting;
    if (ok)
        q->EscapeSubmitting++;
    NpuIntUnlock(core);
    return ok;
}

static VOID
NmEscapeSubmitLeave(
    _In_ NM_ADAPTER *A,
    _In_ ULONG N
    )
{
    CORE_STATE *core = &A->Npu.Core[N];

    NpuIntLock(core);
    A->Node[N].EscapeSubmitting--;
    NpuIntUnlock(core);
    NmNodeKick(A, N);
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

    /* the Render path's own codes, answered here */
    if (h->ioctl == IOCTL_RKNPU_MCDM_INFO || h->ioctl == IOCTL_RKNPU_MCDM_ALLOC ||
        h->ioctl == IOCTL_RKNPU_MCDM_SYNC || h->ioctl == IOCTL_RKNPU_MCDM_TRIO ||
        h->ioctl == IOCTL_RKNPU_MCDM_TRIO_WAIT || h->ioctl == IOCTL_RKNPU_MCDM_TRIO_INFO ||
        h->ioctl == IOCTL_RKNPU_MCDM_ACCT_END) {
        status = NmMcdmIoctl(a, dev, &req, h->ioctl, &got);
    } else if (h->ioctl == IOCTL_RKNPU_SUBMIT) {
        /* M1: a core whose dxgkrnl queue has work is busy for SUBMIT, and
         * while a SUBMIT is in progress its queue does not start a job:
         * charsiu takes another core, as for another handle's job */
        ULONG core = (req.In != NULL && req.InLen >= sizeof(ULONG)) ? *(const ULONG *)req.In : ~0u;

        if (core < NM_CORE_NODES && !NmEscapeSubmitEnter(a, core)) {
            status = STATUS_DEVICE_BUSY;
        } else {
            status = NmIoctl(a, &req, h->ioctl, &got);
            if (core < NM_CORE_NODES)
                NmEscapeSubmitLeave(a, core);
        }
    } else {
        status = NmIoctl(a, &req, h->ioctl, &got);
    }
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
