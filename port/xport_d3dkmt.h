/*
 * xport_d3dkmt.h - the second transport behind rknpu_xport.h: rknpumcdm.sys
 * through D3DKMTEscape (include/rknpu_escape.h)
 *
 * xport_win.c's rkx_open picks one, by CHARSIU_NPU_TRANSPORT:
 *
 *   kmdf   \\.\RKNPU (rknpu.sys) only, as before
 *   mcdm   the first D3DKMT adapter that answers RKNPU_ESCAPE_PING only
 *   auto   (default) \\.\RKNPU if it is there, otherwise the adapter
 *
 * The two drivers never run at once (one device, one driver), so auto finds
 * whichever is installed. device_rknpu.c sees the same rkx_ioctl calls and
 * the same negative errnos either way.
 *
 * The parts with no Windows in them (the transport name, the escape packing
 * and the NTSTATUS to errno table) are inline here so test/escapetest.c
 * checks them on the host.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef XPORT_D3DKMT_H
#define XPORT_D3DKMT_H

#include <errno.h>
#include <string.h>

#include "rknpu_escape.h"

#define RKX_TRANSPORT_AUTO  0
#define RKX_TRANSPORT_KMDF  1
#define RKX_TRANSPORT_MCDM  2

/* CHARSIU_NPU_TRANSPORT; -1 for a value that is none of the three. */
static inline int rkx_transport_of(const char *v)
{
    if (!v || !*v || !strcmp(v, "auto"))
        return RKX_TRANSPORT_AUTO;
    if (!strcmp(v, "kmdf"))
        return RKX_TRANSPORT_KMDF;
    if (!strcmp(v, "mcdm"))
        return RKX_TRANSPORT_MCDM;
    return -1;
}

/*
 * The driver's NTSTATUS as the errno xport_win.c gives for the Win32 error
 * DeviceIoControl would have reported (rknpu_xport.h lists them).
 */
static inline int rkx_errno_of_ntstatus(unsigned int st)
{
    switch (st) {
    case 0x00000000u: return 0;
    case 0x80000011u: return -EBUSY;    /* STATUS_DEVICE_BUSY */
    case 0xC0000005u: return -EACCES;   /* STATUS_ACCESS_VIOLATION */
    case 0xC0000206u: return -E2BIG;    /* STATUS_INVALID_BUFFER_SIZE */
    case 0xC000009Au:                   /* STATUS_INSUFFICIENT_RESOURCES */
    case 0xC0000017u: return -ENOMEM;   /* STATUS_NO_MEMORY */
    case 0xC0000044u: return -ENOSPC;   /* STATUS_QUOTA_EXCEEDED */
    case 0xC000000Du: return -EINVAL;   /* STATUS_INVALID_PARAMETER */
    case 0xC0000034u:                   /* STATUS_OBJECT_NAME_NOT_FOUND */
    case 0xC000003Au: return -ENOENT;   /* STATUS_OBJECT_PATH_NOT_FOUND */
    case 0xC0000022u: return -EPERM;    /* STATUS_ACCESS_DENIED */
    default:          return (st & 0x80000000u) ? -EIO : 0;
    }
}

/*
 * One escape's private data for an IOCTL: the header, in[], and out[]
 * (out[] carries the data to write for METHOD_IN_DIRECT, as DeviceIoControl's
 * output buffer does). `buf` holds rknpu_escape_size(inlen, outlen) bytes.
 */
static inline void rkx_escape_pack(void *buf, unsigned int code, const void *in, unsigned int inlen,
                                   const void *out, unsigned int outlen)
{
    rknpu_escape_hdr *h = (rknpu_escape_hdr *)buf;
    unsigned char *b = (unsigned char *)buf;
    unsigned int size = rknpu_escape_size(inlen, outlen);

    memset(buf, 0, size);
    h->magic = RKNPU_ESCAPE_MAGIC;
    h->version = RKNPU_ESCAPE_VERSION;
    h->ioctl = code;
    h->in_len = inlen;
    h->out_len = outlen;
    if (inlen && in)
        memcpy(b + sizeof(*h), in, inlen);
    if (outlen && out && RKNPU_IOCTL_METHOD(code) == 1u /* METHOD_IN_DIRECT */)
        memcpy(b + rknpu_escape_out_off(inlen), out, outlen);
}

/*
 * After the escape: the IOCTL's errno, *got, and out[] copied back (not for
 * METHOD_IN_DIRECT, whose out[] the driver only read). On failure no data
 * comes back, as with DeviceIoControl.
 */
static inline int rkx_escape_unpack(const void *buf, void *out, unsigned int outlen, unsigned int *got)
{
    const rknpu_escape_hdr *h = (const rknpu_escape_hdr *)buf;
    const unsigned char *b = (const unsigned char *)buf;
    int r = rkx_errno_of_ntstatus((unsigned int)h->status);
    unsigned int n = h->got < outlen ? h->got : outlen;

    *got = 0;
    if (r)
        return r;
    *got = h->got;
    if (n && out && RKNPU_IOCTL_METHOD(h->ioctl) != 1u)
        memcpy(out, b + rknpu_escape_out_off(h->in_len), n);
    return 0;
}

#ifdef _WIN32
struct rkx_kmt;

/* NULL and *err a negative errno if no rknpumcdm adapter answers or a
 * device cannot be made on it. quiet: say nothing on stderr. */
struct rkx_kmt *rkx_kmt_open(int *err, int quiet);
void rkx_kmt_close(struct rkx_kmt *k);
int rkx_kmt_ioctl(struct rkx_kmt *k, unsigned int code, const void *in, unsigned int inlen,
                  void *out, unsigned int outlen, unsigned int *got);
#endif

#endif /* XPORT_D3DKMT_H */
