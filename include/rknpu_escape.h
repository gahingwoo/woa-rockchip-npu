/*
 * rknpu_escape.h - rknpu_ioctl.h's IOCTLs carried over D3DKMTEscape
 *
 * rknpumcdm.sys (drivers/rknpumcdm, the WDDM compute miniport for the
 * RK3588 NPU) has no \\.\RKNPU: it is a dxgkrnl adapter, and user mode
 * reaches it through the D3DKMT thunks. Milestone M0 tunnels the whole
 * KMDF uAPI through one escape, so charsiu's device layer (port/
 * device_rknpu.c) runs unchanged on either driver; only the transport
 * (port/xport_d3dkmt.c) differs.
 *
 * One D3DKMT_ESCAPE_DRIVERPRIVATE escape = one IOCTL. The private data is
 *
 *     rknpu_escape_hdr | in[in_len] | pad to 8 | out[out_len]
 *
 * and the driver hands the core exactly what the I/O manager would have:
 * METHOD_BUFFERED codes get one buffer of max(in_len, out_len) with the
 * input at its start (the driver copies in[] there and the output back
 * to out[]); METHOD_IN_DIRECT and METHOD_OUT_DIRECT get in[] as the input
 * buffer and out[] as the data buffer. The escape itself succeeds whenever
 * the header is valid; the IOCTL's NTSTATUS is in `status`, its byte count
 * in `got`.
 *
 * Escapes are synchronous and run in the calling process, at PASSIVE_LEVEL,
 * as DeviceIoControl on \\.\RKNPU does, so MAP_BO maps into the caller.
 * Each D3DKMT device (D3DKMTCreateDevice) is one handle in the KMDF sense:
 * it owns its buffers and jobs, which go when the device is destroyed. An
 * escape with no device (hDevice 0) may only PING.
 *
 * Plain C with fixed-size fields, as rknpu_ioctl.h; checked on the host.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RKNPU_ESCAPE_H
#define RKNPU_ESCAPE_H

#include "rknpu_ioctl.h"

#define RKNPU_ESCAPE_MAGIC      0x4D504E52u     /* "RNPM" little-endian */
#define RKNPU_ESCAPE_VERSION    1u

/*
 * `ioctl`: an IOCTL_RKNPU_* code, or RKNPU_ESCAPE_PING. PING has no in or
 * out data; the driver fills `got` with RKNPU_ESCAPE_VERSION and `status`
 * with 0. It is the only code an escape without a device may carry, and
 * what xport_d3dkmt.c asks each adapter to find the NPU.
 */
#define RKNPU_ESCAPE_PING       0u

/*
 * The most in_len + out_len the driver takes in one escape. charsiu's
 * largest is SUBMIT with RKNPU_SUBMIT_CLEAN (a few hundred bytes); WRITE_BO
 * and READ_BO above this are split by xport_d3dkmt.c.
 */
#define RKNPU_ESCAPE_MAX_DATA   (1u << 20)

typedef struct rknpu_escape_hdr {
    unsigned int magic;         /* RKNPU_ESCAPE_MAGIC */
    unsigned int version;       /* RKNPU_ESCAPE_VERSION */
    unsigned int ioctl;         /* IOCTL_RKNPU_* or RKNPU_ESCAPE_PING */
    unsigned int in_len;
    unsigned int out_len;
    unsigned int got;           /* out: bytes the IOCTL returned */
    int          status;        /* out: its NTSTATUS */
    unsigned int reserved;      /* 0 */
} rknpu_escape_hdr;

/* Where out[] starts, after the header and in[]. */
RKNPU_INLINE unsigned int rknpu_escape_out_off(unsigned int in_len)
{
    return (unsigned int)sizeof(rknpu_escape_hdr) + ((in_len + 7u) & ~7u);
}

/* The whole private data for in_len and out_len; 0 if too large. */
RKNPU_INLINE unsigned int rknpu_escape_size(unsigned int in_len, unsigned int out_len)
{
    if (in_len > RKNPU_ESCAPE_MAX_DATA || out_len > RKNPU_ESCAPE_MAX_DATA ||
        in_len + out_len > RKNPU_ESCAPE_MAX_DATA)
        return 0;
    return rknpu_escape_out_off(in_len) + out_len;
}

/*
 * The header's own checks, as the driver makes them before it looks at
 * anything else. 0 if it is well formed for a private data of `size` bytes.
 */
RKNPU_INLINE int rknpu_escape_check(const rknpu_escape_hdr *h, unsigned int size)
{
    unsigned int need;

    if (size < (unsigned int)sizeof(*h))
        return 1;
    if (h->magic != RKNPU_ESCAPE_MAGIC || h->version != RKNPU_ESCAPE_VERSION || h->reserved != 0)
        return 2;
    need = rknpu_escape_size(h->in_len, h->out_len);
    if (need == 0 || size < need)
        return 3;
    if (h->ioctl == RKNPU_ESCAPE_PING && (h->in_len || h->out_len))
        return 4;
    if (h->ioctl != RKNPU_ESCAPE_PING && (h->ioctl >> 16) != RKNPU_DEVICE_TYPE)
        return 5;
    return 0;
}

/* The transfer method in an IOCTL code (CTL_CODE's low two bits). */
#define RKNPU_IOCTL_METHOD(code)    ((code) & 3u)

typedef char rknpu_escape_hdr_size_check[sizeof(rknpu_escape_hdr) == 32 ? 1 : -1];

#endif /* RKNPU_ESCAPE_H */
