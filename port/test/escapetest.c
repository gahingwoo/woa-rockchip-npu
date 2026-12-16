/*
 * escapetest.c - the MCDM escape tunnel (include/rknpu_escape.h,
 * port/xport_d3dkmt.h) on the host
 *
 * xport_d3dkmt.c packs an IOCTL into an escape and unpacks the answer;
 * drivers/rknpumcdm/escape.c checks the header and hands the core the
 * buffers the I/O manager would have. Neither runs here, but everything of
 * theirs that is not Windows does: the layout, the header checks, the
 * transport name, the NTSTATUS to errno table, and a round trip through a
 * stand-in for escape.c that gives METHOD_BUFFERED codes one aliased
 * buffer and the direct codes two, as escape.c does.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rknpu_ioctl.h"
#include "rknpu_escape.h"
#include "xport_d3dkmt.h"

static int fails;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- a stand-in for drivers/rknpumcdm/escape.c and the core behind it */

#define ST_SUCCESS          0x00000000u
#define ST_DEVICE_BUSY      0x80000011u
#define ST_INVALID_PARAM    0xC000000Du

static unsigned char bo[4096];          /* one buffer object's bytes */

/* The core's view: In and Out as escape.c sets them. */
static unsigned int fake_ioctl(unsigned int code, void *in, unsigned int inlen, void *out, unsigned int outlen,
                               unsigned int *info)
{
    *info = 0;
    switch (code) {
    case IOCTL_RKNPU_CREATE_BO: {
        /* m3.c NpuBoCreate: reads the input, then writes the output into the
         * same buffer (METHOD_BUFFERED), and relies on that */
        rknpu_create_bo *io = (rknpu_create_bo *)in, req;

        if (inlen < sizeof(req) || outlen < sizeof(req) || in != out)
            return ST_INVALID_PARAM;
        req = *io;
        if (req.size == 0)
            return ST_INVALID_PARAM;
        io = (rknpu_create_bo *)out;
        io->handle = 7;
        io->dma_address = 0x100000;
        *info = sizeof(*io);
        return ST_SUCCESS;
    }
    case IOCTL_RKNPU_WRITE_BO: {
        /* METHOD_IN_DIRECT: the struct in In, the data in Out */
        rknpu_bo_io *r = (rknpu_bo_io *)in;

        if (inlen < sizeof(*r) || !out || outlen < r->length || in == out || r->offset + r->length > sizeof(bo))
            return ST_INVALID_PARAM;
        memcpy(bo + r->offset, out, r->length);
        *info = r->length;
        return ST_SUCCESS;
    }
    case IOCTL_RKNPU_READ_BO: {
        rknpu_bo_io *r = (rknpu_bo_io *)in;

        if (inlen < sizeof(*r) || !out || outlen < r->length || in == out || r->offset + r->length > sizeof(bo))
            return ST_INVALID_PARAM;
        memcpy(out, bo + r->offset, r->length);
        *info = r->length;
        return ST_SUCCESS;
    }
    case IOCTL_RKNPU_SUBMIT:
        return ST_DEVICE_BUSY;          /* the core is busy: no data back */
    case IOCTL_RKNPU_GET_INFO: {
        rknpu_info *o = (rknpu_info *)out;

        if (inlen != 0 || outlen < sizeof(*o))
            return ST_INVALID_PARAM;
        memset(o, 0, sizeof(*o));
        o->interface_version = RKNPU_INTERFACE_VERSION;
        o->soc = RKNPU_SOC_RK3588;
        o->core_count = 3;
        *info = sizeof(*o);
        return ST_SUCCESS;
    }
    default:
        return 0xC0000010u;             /* STATUS_INVALID_DEVICE_REQUEST */
    }
}

/* escape.c NmEscape: 0 for an escape that succeeded (whatever the IOCTL
 * said), -1 for one refused at the header. */
static int fake_escape(void *data, unsigned int size)
{
    rknpu_escape_hdr *h = (rknpu_escape_hdr *)data;
    unsigned char *base = (unsigned char *)data;
    unsigned int outOff, info = 0, st;
    void *scratch = NULL, *in, *out;

    if (rknpu_escape_check(h, size) != 0)
        return -1;
    h->got = 0;
    if (h->ioctl == RKNPU_ESCAPE_PING) {
        h->got = RKNPU_ESCAPE_VERSION;
        h->status = 0;
        return 0;
    }
    outOff = rknpu_escape_out_off(h->in_len);
    if (RKNPU_IOCTL_METHOD(h->ioctl) == 0) {
        unsigned int n = h->in_len > h->out_len ? h->in_len : h->out_len;

        scratch = n ? calloc(1, n) : NULL;
        if (h->in_len)
            memcpy(scratch, base + sizeof(*h), h->in_len);
        in = h->in_len ? scratch : NULL;
        out = h->out_len ? scratch : NULL;
    } else {
        in = h->in_len ? base + sizeof(*h) : NULL;
        out = h->out_len ? base + outOff : NULL;
    }
    st = fake_ioctl(h->ioctl, in, h->in_len, out, h->out_len, &info);
    if (info > h->out_len)
        info = h->out_len;
    if (scratch) {
        if (!(st & 0x80000000u) && info)
            memcpy(base + outOff, scratch, info);
        free(scratch);
    }
    h->status = (int)st;
    h->got = info;
    return 0;
}

/* xport_d3dkmt.c rkx_kmt_ioctl, with fake_escape for D3DKMTEscape */
static int fake_xport(unsigned int code, const void *in, unsigned int inlen, void *out, unsigned int outlen,
                      unsigned int *got)
{
    unsigned int size = rknpu_escape_size(inlen, outlen);
    void *buf;
    int r;

    *got = 0;
    if (size == 0)
        return -E2BIG;
    buf = malloc(size);
    rkx_escape_pack(buf, code, in, inlen, out, outlen);
    r = fake_escape(buf, size) ? -EIO : rkx_escape_unpack(buf, out, outlen, got);
    free(buf);
    return r;
}

int main(void)
{
    rknpu_escape_hdr h;
    unsigned int got;

    /* ---- layout */
    CHECK(sizeof(rknpu_escape_hdr) == 32);
    CHECK(rknpu_escape_out_off(0) == 32);
    CHECK(rknpu_escape_out_off(1) == 40);
    CHECK(rknpu_escape_out_off(8) == 40);
    CHECK(rknpu_escape_out_off(9) == 48);
    CHECK(rknpu_escape_size(0, 0) == 32);
    CHECK(rknpu_escape_size(24, 24) == 32 + 24 + 24);
    CHECK(rknpu_escape_size(RKNPU_ESCAPE_MAX_DATA, 1) == 0);
    CHECK(rknpu_escape_size(RKNPU_ESCAPE_MAX_DATA + 1, 0) == 0);
    CHECK(rknpu_escape_size(0xFFFFFFF0u, 0x20u) == 0);  /* no wrap past the limit */
    CHECK(RKNPU_IOCTL_METHOD(IOCTL_RKNPU_SUBMIT) == 0);
    CHECK(RKNPU_IOCTL_METHOD(IOCTL_RKNPU_WRITE_BO) == 1);
    CHECK(RKNPU_IOCTL_METHOD(IOCTL_RKNPU_READ_BO) == 2);

    /* ---- the header checks escape.c makes first */
    memset(&h, 0, sizeof(h));
    h.magic = RKNPU_ESCAPE_MAGIC;
    h.version = RKNPU_ESCAPE_VERSION;
    CHECK(rknpu_escape_check(&h, sizeof(h)) == 0);               /* PING */
    CHECK(rknpu_escape_check(&h, sizeof(h) - 1) == 1);
    h.magic ^= 1;
    CHECK(rknpu_escape_check(&h, sizeof(h)) == 2);
    h.magic ^= 1;
    h.reserved = 1;
    CHECK(rknpu_escape_check(&h, sizeof(h)) == 2);
    h.reserved = 0;
    h.in_len = 4;
    CHECK(rknpu_escape_check(&h, sizeof(h)) == 3);               /* data past the end */
    CHECK(rknpu_escape_check(&h, sizeof(h) + 8) == 4);           /* PING carries none */
    h.ioctl = 0x12340000u;
    CHECK(rknpu_escape_check(&h, sizeof(h) + 8) == 5);           /* not an RKNPU code */
    h.ioctl = IOCTL_RKNPU_SUBMIT;
    CHECK(rknpu_escape_check(&h, sizeof(h) + 8) == 0);

    /* ---- CHARSIU_NPU_TRANSPORT */
    CHECK(rkx_transport_of(NULL) == RKX_TRANSPORT_AUTO);
    CHECK(rkx_transport_of("") == RKX_TRANSPORT_AUTO);
    CHECK(rkx_transport_of("auto") == RKX_TRANSPORT_AUTO);
    CHECK(rkx_transport_of("kmdf") == RKX_TRANSPORT_KMDF);
    CHECK(rkx_transport_of("mcdm") == RKX_TRANSPORT_MCDM);
    CHECK(rkx_transport_of("MCDM") == -1);

    /* ---- the errnos rknpu_xport.h promises, from NTSTATUS */
    CHECK(rkx_errno_of_ntstatus(0) == 0);
    CHECK(rkx_errno_of_ntstatus(0x00000103u) == 0);              /* STATUS_PENDING is not a failure */
    CHECK(rkx_errno_of_ntstatus(ST_DEVICE_BUSY) == -EBUSY);
    CHECK(rkx_errno_of_ntstatus(0xC0000005u) == -EACCES);
    CHECK(rkx_errno_of_ntstatus(0xC0000206u) == -E2BIG);
    CHECK(rkx_errno_of_ntstatus(0xC000009Au) == -ENOMEM);
    CHECK(rkx_errno_of_ntstatus(0xC0000044u) == -ENOSPC);
    CHECK(rkx_errno_of_ntstatus(ST_INVALID_PARAM) == -EINVAL);
    CHECK(rkx_errno_of_ntstatus(0xC0000022u) == -EPERM);
    CHECK(rkx_errno_of_ntstatus(0xC0000010u) == -EIO);

    /* ---- round trips */
    {
        rknpu_create_bo cb;

        memset(&cb, 0, sizeof(cb));
        cb.size = 4096;
        CHECK(fake_xport(IOCTL_RKNPU_CREATE_BO, &cb, sizeof(cb), &cb, sizeof(cb), &got) == 0);
        CHECK(got == sizeof(cb) && cb.handle == 7 && cb.dma_address == 0x100000);
        cb.size = 0;
        CHECK(fake_xport(IOCTL_RKNPU_CREATE_BO, &cb, sizeof(cb), &cb, sizeof(cb), &got) == -EINVAL);
        CHECK(got == 0);
    }
    {
        rknpu_bo_io r;
        unsigned char w[100], rd[100];
        unsigned int i;

        for (i = 0; i < sizeof(w); i++)
            w[i] = (unsigned char)(i * 7 + 1);
        memset(&r, 0, sizeof(r));
        r.handle = 7;
        r.offset = 50;
        r.length = sizeof(w);
        CHECK(fake_xport(IOCTL_RKNPU_WRITE_BO, &r, sizeof(r), w, sizeof(w), &got) == 0);
        CHECK(got == sizeof(w) && memcmp(bo + 50, w, sizeof(w)) == 0);
        memset(rd, 0, sizeof(rd));
        CHECK(fake_xport(IOCTL_RKNPU_READ_BO, &r, sizeof(r), rd, sizeof(rd), &got) == 0);
        CHECK(got == sizeof(rd) && memcmp(rd, w, sizeof(w)) == 0);
        /* the data WRITE_BO sent is not written back over the caller's */
        memset(w, 0xEE, sizeof(w));
        CHECK(fake_xport(IOCTL_RKNPU_WRITE_BO, &r, sizeof(r), w, sizeof(w), &got) == 0);
        CHECK(w[0] == 0xEE && w[99] == 0xEE);
    }
    {
        rknpu_info info;

        memset(&info, 0xA5, sizeof(info));
        CHECK(fake_xport(IOCTL_RKNPU_GET_INFO, NULL, 0, &info, sizeof(info), &got) == 0);
        CHECK(got == sizeof(info) && info.soc == RKNPU_SOC_RK3588 && info.core_count == 3);
    }
    {
        rknpu_submit_in in;
        rknpu_submit_out out;

        memset(&in, 0, sizeof(in));
        memset(&out, 0x5A, sizeof(out));
        CHECK(fake_xport(IOCTL_RKNPU_SUBMIT, &in, sizeof(in), &out, sizeof(out), &got) == -EBUSY);
        CHECK(got == 0 && ((unsigned char *)&out)[0] == 0x5A);   /* nothing back on a failure */
    }
    CHECK(fake_xport(IOCTL_RKNPU_SUBMIT, NULL, RKNPU_ESCAPE_MAX_DATA, NULL, 1, &got) == -E2BIG);

    if (fails) {
        fprintf(stderr, "escapetest: %d checks failed\n", fails);
        return 1;
    }
    printf("escapetest: PASS\n");
    return 0;
}
