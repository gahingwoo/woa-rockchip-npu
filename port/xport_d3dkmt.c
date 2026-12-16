/*
 * xport_d3dkmt.c - device_rknpu.c's transport on rknpumcdm.sys (MCDM, M0):
 *                  every IOCTL as one D3DKMTEscape
 *
 * One rkx handle is one D3DKMT device on the rknpumcdm adapter, which the
 * driver treats as one \\.\RKNPU handle: its buffers and jobs are its own
 * and go when the device is destroyed (rkx_kmt_close, or the process
 * exiting). The adapter is the first compute-only one that answers
 * RKNPU_ESCAPE_PING; it is found once per process and remembered by LUID.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rknpu_ioctl.h"
#include "rknpu_escape.h"
#include "xport_d3dkmt.h"
#include "d3dkmt_min.h"

struct rkx_kmt {
    KMT_HANDLE adapter;
    KMT_HANDLE device;
};

static KMT_THUNKS kmt;
static INIT_ONCE kmt_once = INIT_ONCE_STATIC_INIT;
static LUID npu_luid;
static int npu_found;           /* 1 found, -1 looked and found none */
static SRWLOCK npu_lock = SRWLOCK_INIT;

static BOOL CALLBACK kmt_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    kmt_resolve_all(&kmt);
    return TRUE;
}

/* The rknpumcdm adapter's LUID: 0 when found (kmt_list_adapters' order). */
static const char *npu_how = "";

static int find_npu(LUID *luid)
{
    KMT_ADAPTERINFO info[KMT_MAX_ADAPTERS];
    ULONG step, i, n;
    int r = -ENOENT;

    AcquireSRWLockExclusive(&npu_lock);
    if (npu_found) {
        *luid = npu_luid;
        r = npu_found > 0 ? 0 : -ENOENT;
        ReleaseSRWLockExclusive(&npu_lock);
        return r;
    }
    for (step = 0; step < KMT_LIST_STEPS && r != 0; step++) {
        const char *how = "";

        n = kmt_list_adapters(&kmt, step, info, &how);
        for (i = 0; i < n && r != 0; i++)
            if (kmt_ping(&kmt, info[i].hAdapter, NULL)) {
                npu_luid = info[i].AdapterLuid;
                npu_how = how;
                r = 0;
            }
        kmt_close_all(&kmt, info, n);
    }
    npu_found = r == 0 ? 1 : -1;
    *luid = npu_luid;
    ReleaseSRWLockExclusive(&npu_lock);
    if (r == 0 && getenv("CHARSIU_RKNPU_STATS") && atoi(getenv("CHARSIU_RKNPU_STATS")))
        fprintf(stderr, "charsiu: rknpumcdm adapter luid %08lx:%08lx, found by %s\n",
                (unsigned long)npu_luid.HighPart, npu_luid.LowPart, npu_how);
    return r;
}

struct rkx_kmt *rkx_kmt_open(int *err, int quiet)
{
    KMT_OPENADAPTERFROMLUID o;
    KMT_CREATEDEVICE cd;
    KMT_CLOSEADAPTER ca;
    struct rkx_kmt *k;
    LUID luid;
    LONG st;

    (void)InitOnceExecuteOnce(&kmt_once, kmt_init, NULL, NULL);
    if (!kmt.ok) {
        *err = -ENOSYS;
        if (!quiet)
            fprintf(stderr, "charsiu: this Windows has no D3DKMT thunks (win32u/gdi32), so no MCDM NPU\n");
        return NULL;
    }
    *err = find_npu(&luid);
    if (*err) {
        if (!quiet)
            fprintf(stderr, "charsiu: no rknpumcdm adapter answers RKNPU_ESCAPE_PING (tried "
                    "D3DKMTEnumAdapters3 with compute-only adapters, DXCore's NPU and compute "
                    "accelerator adapters, then D3DKMTEnumAdapters2): is rknpumcdm.sys installed "
                    "and started? (npumcdmtest.exe shows what each method finds)\n");
        return NULL;
    }
    memset(&o, 0, sizeof(o));
    o.AdapterLuid = luid;
    st = kmt.OpenAdapterFromLuid(&o);
    if (st < 0) {
        *err = rkx_errno_of_ntstatus((unsigned int)st);
        if (!*err)
            *err = -EIO;
        if (!quiet)
            fprintf(stderr, "charsiu: D3DKMTOpenAdapterFromLuid 0x%08lx\n", (unsigned long)st);
        return NULL;
    }
    memset(&cd, 0, sizeof(cd));
    cd.u.hAdapter = o.hAdapter;
    st = kmt.CreateDevice(&cd);
    if (st < 0) {
        ca.hAdapter = o.hAdapter;
        (void)kmt.CloseAdapter(&ca);
        *err = -EIO;
        if (!quiet)
            fprintf(stderr, "charsiu: D3DKMTCreateDevice on the NPU adapter 0x%08lx\n", (unsigned long)st);
        return NULL;
    }
    k = calloc(1, sizeof(*k));
    if (!k) {
        KMT_DESTROYDEVICE dd = { cd.hDevice };

        (void)kmt.DestroyDevice(&dd);
        ca.hAdapter = o.hAdapter;
        (void)kmt.CloseAdapter(&ca);
        *err = -ENOMEM;
        return NULL;
    }
    k->adapter = o.hAdapter;
    k->device = cd.hDevice;
    return k;
}

void rkx_kmt_close(struct rkx_kmt *k)
{
    KMT_DESTROYDEVICE dd;
    KMT_CLOSEADAPTER ca;

    if (!k)
        return;
    dd.hDevice = k->device;
    (void)kmt.DestroyDevice(&dd);
    ca.hAdapter = k->adapter;
    (void)kmt.CloseAdapter(&ca);
    free(k);
}

static int kmt_ioctl1(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                      void *out, unsigned int outlen, unsigned int *got)
{
    unsigned char stackbuf[1024];
    unsigned int size = rknpu_escape_size(inlen, outlen);
    void *buf;
    LONG st;
    int r;

    *got = 0;
    if (size == 0)
        return -E2BIG;
    /* charsiu's escapes are a few hundred bytes; a buffer per call keeps
     * the submit threads apart */
    buf = size <= sizeof(stackbuf) ? stackbuf : malloc(size);
    if (!buf)
        return -ENOMEM;
    rkx_escape_pack(buf, code, in, inlen, out, outlen);
    st = kmt_escape(&kmt, k->adapter, k->device, buf, size);
    if (st < 0) {
        /* the escape itself refused: a header the driver did not take */
        r = rkx_errno_of_ntstatus((unsigned int)st);
        if (!r)
            r = -EIO;
    } else {
        r = rkx_escape_unpack(buf, out, outlen, got);
    }
    if (buf != stackbuf)
        free(buf);
    return r;
}

/* WRITE_BO and READ_BO larger than one escape carries go in pieces. */
#define RKX_KMT_BO_CHUNK    (RKNPU_ESCAPE_MAX_DATA / 2)

int rkx_kmt_ioctl(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                  void *out, unsigned int outlen, unsigned int *got)
{
    rknpu_bo_io io;
    unsigned int done = 0, n, g;
    int r;

    if ((code != IOCTL_RKNPU_WRITE_BO && code != IOCTL_RKNPU_READ_BO) || inlen != sizeof(io) ||
        rknpu_escape_size(inlen, outlen) != 0)
        return kmt_ioctl1(k, code, in, inlen, out, outlen, got);
    *got = 0;
    memcpy(&io, in, sizeof(io));
    if (io.length > outlen)
        return -EINVAL;
    while (done < io.length) {
        rknpu_bo_io piece = io;

        n = io.length - done < RKX_KMT_BO_CHUNK ? io.length - done : RKX_KMT_BO_CHUNK;
        piece.offset = io.offset + done;
        piece.length = n;
        r = kmt_ioctl1(k, code, &piece, sizeof(piece), (unsigned char *)out + done, n, &g);
        if (r)
            return r;
        done += n;
    }
    *got = done;
    return 0;
}
