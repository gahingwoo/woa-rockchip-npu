/*
 * mcdmtest.c - the M1 Render path's parts with no Windows, on the host
 *
 * include/rknpu_mcdm.h (the job, its checks, the status record),
 * port/xport_d3dkmt.h (packing a SUBMIT into a job, what a WAIT decides)
 * and port/mcdm_heap.h (charsiu's buffers carved out of heaps). Neither the
 * driver nor D3DKMT runs here; what they hand each other does: every job
 * xport_d3dkmt.c can pack passes the driver's check, every malformed one is
 * refused for its own reason, a status record turns into the WAIT answer
 * device_rknpu.c reads, and the heaps never hand out overlapping or
 * misaligned buffers whatever the order of allocations and frees.
 *
 * M2: a core node's queue (drivers/rknpumcdm/nmqueue.h) against a stand-in
 * for the core and for dxgkrnl's fence rules: completions in order,
 * preemption answered, LastAbortedFenceId in range after an engine reset,
 * slots freed once.
 *
 * PagingOnNode: the paging node's queue and its operation ring
 * (drivers/rknpumcdm/nmpage.h) against a stand-in for the worker that
 * runs operations on a clock: every operation runs once and in order, no
 * packet completes before its operations ran, the node's busy time is the
 * operations' time, and preemption and resets keep the fence rules.
 *
 * And the driver's job record from DxgkDdiRender to DxgkDdiSubmitCommand
 * (drivers/rknpumcdm/nmpriv.h) through a stand-in for dxgkrnl that hands
 * SubmitCommand the extent the render advanced the private-data cursor by,
 * as the first M1 board run showed it does.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rknpu_ioctl.h"
#include "rknpu_mcdm.h"
#include "xport_d3dkmt.h"
#include "mcdm_heap.h"
#include "nmpriv.h"         /* drivers/rknpumcdm: Render to SubmitCommand */
#include "nmqueue.h"        /* drivers/rknpumcdm: a core node's queue and its fences */
#include "nmpage.h"         /* drivers/rknpumcdm: the paging node's work, run on the node */
#include "../../drivers/rknpu/rknpu_clk.h"
#include "nmtemp.h"         /* drivers/rknpumcdm: the TSADC code to a temperature */

static int fails;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- the job ------------------------------------------------------------ */

static void submit_of(rknpu_submit_in *s, unsigned core, unsigned n)
{
    unsigned i;

    memset(s, 0, sizeof(*s));
    s->core = core;
    s->flags = RKNPU_SUBMIT_COPY;
    s->task_count = n;
    for (i = 0; i < n; i++) {
        s->tasks[i].regcmd = 0x00100000u + i * 0x1000u;
        s->tasks[i].regcmd_count = 148 + (i & 1);
    }
}

static void test_job(void)
{
    rknpu_submit_in s;
    rknpu_mcdm_job j, bad;
    unsigned len, n;

    CHECK(rknpu_mcdm_job_bytes(RKNPU_MAX_TASKS) == sizeof(rknpu_mcdm_job));
    CHECK(rknpu_mcdm_job_bytes(1) == 32 + 8);

    /* every task count packs to a job the driver takes, on every core */
    for (n = 1; n <= RKNPU_MAX_TASKS; n++) {
        submit_of(&s, n % 3, n);
        len = rkx_mcdm_pack(&j, &s, 1000 + n, 0x00200040u);
        CHECK(len == rknpu_mcdm_job_bytes(n));
        CHECK(rknpu_mcdm_job_check(&j, len, n % 3, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_OK);
        CHECK(j.seq == 1000 + n && j.core == n % 3 && j.task_count == n);
        CHECK(!memcmp(j.tasks, s.tasks, n * sizeof(rknpu_task)));
    }

    submit_of(&s, 1, 4);
    len = rkx_mcdm_pack(&j, &s, 7, 0x00200000u);

    /* and each malformed one for its own reason */
    CHECK(rknpu_mcdm_job_check(&j, 8, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_SHORT);
    CHECK(rknpu_mcdm_job_check(&j, len - 8, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_SHORT);
    bad = j; bad.magic ^= 1;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_MAGIC_BAD);
    bad = j; bad.version = 99;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_MAGIC_BAD);
    CHECK(rknpu_mcdm_job_check(&j, len, 0, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_NODE);
    CHECK(rknpu_mcdm_job_check(&j, len, 3, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_NODE);   /* the paging node */
    bad = j; bad.task_count = 0;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_TASKS);
    bad = j; bad.task_count = RKNPU_MAX_TASKS + 1;
    CHECK(rknpu_mcdm_job_check(&bad, sizeof(bad), 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_TASKS);
    bad = j; bad.seq = 0;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_FLAGS);
    bad = j; bad.flags = 1;         /* never given out */
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_FLAGS);
    bad = j; bad.flags = 4;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_FLAGS);
    bad = j; bad.flags = RKNPU_MCDM_JOB_SYNC | 0x80000000u;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_FLAGS);
    bad = j; bad.status_addr = 0;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_STATUS);
    bad = j; bad.status_addr += 8;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_STATUS);
    bad = j; bad.tasks[2].regcmd += 8;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_TASK);
    bad = j; bad.tasks[3].regcmd_count = 0;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_TASK);
    bad = j; bad.tasks[0].regcmd_count = RKNPU_MAX_REGCMD + 1;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_TASK);
    /* the streams together must fit one slot, counted as the PC fetches them */
    bad = j; bad.tasks[0].regcmd_count = 16383; bad.tasks[1].regcmd_count = 16383;
    CHECK(rknpu_mcdm_job_check(&bad, len, 1, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_STREAMS);
    bad = j; bad.tasks[0].regcmd_count = 1;
    CHECK(rknpu_mcdm_fetched_bytes(&bad.tasks[0]) == 16);
    bad.tasks[0].regcmd_count = 2;
    CHECK(rknpu_mcdm_fetched_bytes(&bad.tasks[0]) == 16);
    bad.tasks[0].regcmd_count = 3;
    CHECK(rknpu_mcdm_fetched_bytes(&bad.tasks[0]) == 32);
}

/* ---- the status record and the WAIT ------------------------------------- */

/* A round of three cores' jobs in one command buffer: every node finds its
 * own job, which passes the job's check where it lies; a node with none
 * renders nothing; a plain job is not a round; a malformed header is refused. */
static void test_round(void)
{
    union { rknpu_mcdm_round r; unsigned char b[4096]; unsigned long long align; } u;
    rknpu_mcdm_round r, bad;
    rknpu_submit_in s;
    rknpu_mcdm_job j;
    unsigned core, at = sizeof(r), off = 0, sub = 0, len;

    memset(&u, 0, sizeof(u));
    memset(&r, 0, sizeof(r));
    r.magic = RKNPU_MCDM_ROUND_MAGIC;
    r.version = RKNPU_MCDM_VERSION;
    r.count = 3;
    for (core = 0; core < 3; core++) {
        submit_of(&s, core, 1 + core);
        len = rkx_mcdm_pack(&j, &s, 500 + core, 0x00200040u + core * 64u);
        r.job[core].core = core;
        r.job[core].offset = at;
        r.job[core].length = len;
        memcpy(u.b + at, &j, len);
        at += (len + 7u) & ~7u;
    }
    memcpy(u.b, &r, sizeof(r));
    for (core = 0; core < 3; core++) {
        CHECK(rknpu_mcdm_round_find(&u.r, sizeof(r), at, core, &off, &sub) == RKNPU_MCDM_ROUND_FOUND);
        CHECK(off == r.job[core].offset && sub == rknpu_mcdm_job_bytes(1 + core));
        memcpy(&j, u.b + off, sub);
        CHECK(rknpu_mcdm_job_check(&j, sub, core, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_OK);
        CHECK(j.seq == 500 + core && j.core == core && j.task_count == 1 + core);
        /* and not as another node's */
        CHECK(rknpu_mcdm_job_check(&j, sub, (core + 1) % 3, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_NODE);
    }
    CHECK(rknpu_mcdm_round_find(&u.r, sizeof(r), at, 3, &off, &sub) == RKNPU_MCDM_ROUND_OTHER);

    /* a plain job is not a round, whatever follows its magic */
    submit_of(&s, 1, 2);
    len = rkx_mcdm_pack(&j, &s, 9, 0x00200000u);
    memset(&bad, 0, sizeof(bad));
    memcpy(&bad, &j, len < sizeof(bad) ? len : sizeof(bad));
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), len, 1, &off, &sub) == RKNPU_MCDM_ROUND_NONE);
    CHECK(rknpu_mcdm_round_find(&r, 2, at, 0, &off, &sub) == RKNPU_MCDM_ROUND_NONE);

    /* each malformed header */
    CHECK(rknpu_mcdm_round_find(&r, sizeof(r) - 4, at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    CHECK(rknpu_mcdm_round_find(&r, sizeof(r), sizeof(r) - 8, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.version++;
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.reserved = 1;
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.count = 0;
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.count = RKNPU_MCDM_ROUND_MAX + 1;
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[1].core = 0;                       /* a core twice */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[0].offset = sizeof(r) - 8;         /* inside the header */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[1].offset = r.job[0].offset;       /* over the job before */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[2].offset += 4;                    /* not a multiple of 8 */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[2].length = at;                    /* past the end */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[2].offset = 0xFFFFFFF8u; bad.job[2].length = 64;      /* wraps */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[2].length = 8;                     /* shorter than any job */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[0].reserved = 1;
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
    bad = r; bad.job[3].length = 40;                    /* an entry past count */
    CHECK(rknpu_mcdm_round_find(&bad, sizeof(bad), at, 0, &off, &sub) == RKNPU_MCDM_ROUND_BAD);
}

static void test_status(void)
{
    rknpu_mcdm_status st;
    rknpu_wait_out o;

    memset(&st, 0, sizeof(st));
    st.seq = 77;
    st.result = RKNPU_JOB_MMU_FAULT;
    st.core = 2;
    st.raw_status = 0x300;
    st.task_status = 0x11;
    st.tasks_done = 3;
    st.task_count = 4;
    st.isr_count = 3;
    st.hw_us = 512;
    st.fault_addr = 0x00345000u;
    st.fault_status = 0x101;
    st.fence = 9;
    memset(&o, 0xAB, sizeof(o));
    rknpu_mcdm_status_to_wait(&st, &o);
    CHECK(o.seqno == 77 && o.result == RKNPU_JOB_MMU_FAULT && o.core == 2);
    CHECK(o.raw_status == 0x300 && o.task_status == 0x11 && o.tasks_done == 3 && o.task_count == 4);
    CHECK(o.isr_count == 3 && o.hw_us == 512 && o.fault_addr == 0x00345000u && o.fault_status == 0x101);
    CHECK(o.wait_us == 0 && o.reset_status == 0 && o.m7_flags == 0 && o.irq_dpc_us == 0);

    /* seq is the record's first 8 bytes: what the driver writes last */
    CHECK(offsetof(rknpu_mcdm_status, seq) == 0);

    /* the record decides; then the fence; a timeout only without both */
    CHECK(rkx_mcdm_wait_outcome(77, 77, 0, 0, 1) == RKX_WAIT_DONE);
    CHECK(rkx_mcdm_wait_outcome(77, 77, 0, 5, 1) == RKX_WAIT_DONE);
    CHECK(rkx_mcdm_wait_outcome(13, 77, 5, 5, 0) == RKX_WAIT_NORECORD);   /* a stale record */
    CHECK(rkx_mcdm_wait_outcome(0, 77, 6, 5, 0) == RKX_WAIT_NORECORD);
    CHECK(rkx_mcdm_wait_outcome(0, 77, 4, 5, 0) == RKX_WAIT_TIMEOUT);
    CHECK(rkx_mcdm_wait_outcome(0, 77, 5, 5, 1) == RKX_WAIT_TIMEOUT);
    CHECK(rkx_mcdm_wait_outcome(0, 77, 0, 0, 0) == RKX_WAIT_TIMEOUT);     /* no fence at all */
    CHECK(rkx_mcdm_wait_outcome(0, 0, 0, 0, 0) == RKX_WAIT_TIMEOUT);      /* seq 0 is no job */

    /* consecutive jobs never share a status slot within the ring */
    {
        unsigned long long s;
        unsigned seen[MCDM_STATUS_SLOTS];

        memset(seen, 0, sizeof(seen));
        for (s = 1; s <= MCDM_STATUS_SLOTS; s++)
            seen[mcdm_status_slot(s)]++;
        for (s = 0; s < MCDM_STATUS_SLOTS; s++)
            CHECK(seen[s] == 1);
    }
    CHECK(MCDM_STATUS_SLOTS * sizeof(rknpu_mcdm_status) == 4096);

    /* the escape codes are new to rknpu.sys and carry the device type */
    CHECK((IOCTL_RKNPU_MCDM_INFO >> 16) == RKNPU_DEVICE_TYPE);
    CHECK((IOCTL_RKNPU_MCDM_ALLOC >> 16) == RKNPU_DEVICE_TYPE);
    CHECK(RKNPU_IOCTL_METHOD(IOCTL_RKNPU_MCDM_INFO) == METHOD_BUFFERED);
    CHECK(IOCTL_RKNPU_MCDM_INFO != IOCTL_RKNPU_SUBMIT_STATS && RKNPU_FN_MCDM_INFO > RKNPU_FN_RESERVED_LAST);

    /* the transport names */
    CHECK(rkx_transport_of("mcdm") == RKX_TRANSPORT_MCDM);
    CHECK(rkx_transport_of("mcdm-escape") == RKX_TRANSPORT_MCDM_ESCAPE);
    CHECK(rkx_transport_of("mcdm-render") == -1);
}

/* ---- the heaps ------------------------------------------------------------ */

struct fake {
    unsigned next_npu;
    unsigned made, dropped;
    unsigned long long live;
    int fail_next;
};

static int fake_grow(void *ctx, unsigned long long size, struct mcdm_chunk *out)
{
    struct fake *f = (struct fake *)ctx;

    if (f->fail_next) {
        f->fail_next = 0;
        return -ENOMEM;
    }
    out->cpu = (unsigned char *)calloc(1, (size_t)size);
    if (!out->cpu)
        return -ENOMEM;
    /* as NpuMmuReserveLocked: 64 KiB chunks and a spare page */
    out->npu = f->next_npu;
    f->next_npu += (unsigned)((size + 4096 + 65535) / 65536 * 65536);
    out->alloc = 0x40000100u + f->made;
    f->made++;
    f->live += size;
    return 0;
}

static void fake_drop(void *ctx, struct mcdm_chunk *c)
{
    struct fake *f = (struct fake *)ctx;

    free(c->cpu);
    c->cpu = NULL;
    f->dropped++;
    f->live -= c->size;
}

#define LIVE_MAX 512

static unsigned rnd_state = 12345;

static unsigned rnd(void)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return rnd_state >> 8;
}

/* No two live buffers overlap, each is page aligned and inside its heap, and
 * its bytes are its own (a pattern written at allocation is still there). */
static void check_live(struct mcdm_heap *h, const unsigned *hd, const unsigned long long *sz, unsigned n)
{
    unsigned i, k;

    for (i = 0; i < n; i++) {
        struct mcdm_bo *a = mcdm_find(h, hd[i]);
        struct mcdm_chunk *c;

        CHECK(a != NULL);
        if (!a)
            continue;
        c = &h->heaps[a->chunk];
        CHECK(a->off % MCDM_PAGE == 0 && a->size % MCDM_PAGE == 0 && a->size >= sz[i]);
        CHECK(a->off + a->size <= c->size);
        CHECK(c->cpu[a->off] == (unsigned char)hd[i] && c->cpu[a->off + sz[i] - 1] == (unsigned char)(hd[i] >> 8));
        for (k = i + 1; k < n; k++) {
            struct mcdm_bo *b = mcdm_find(h, hd[k]);

            if (b && b->chunk == a->chunk)
                CHECK(a->off + a->size <= b->off || b->off + b->size <= a->off);
        }
    }
}

static void test_heap(void)
{
    struct fake f;
    struct mcdm_heap h;
    unsigned hd[LIVE_MAX], list[MCDM_HEAPS_MAX], n = 0, i, step, h1, h2, h3;
    unsigned long long sz[LIVE_MAX], used;
    struct mcdm_bo *b;

    memset(&f, 0, sizeof(f));
    f.next_npu = 0x00100000u;
    mcdm_heap_init(&h, 1536ull << 20, fake_grow, fake_drop, &f);

    /* the first buffer makes the first, small heap; the status ring is page 0 */
    CHECK(mcdm_alloc(&h, 4096, &h1) == 0);
    b = mcdm_find(&h, h1);
    CHECK(b && b->chunk == 0 && b->off == 0 && h.heaps[0].size == MCDM_HEAP_FIRST);
    CHECK(h1 >= MCDM_BO_HANDLE_BASE);
    CHECK(mcdm_find(&h, 7) == NULL && mcdm_find(&h, MCDM_BO_HANDLE_BASE + 999) == NULL);

    /* a buffer above a heap gets its own, given back when it is freed */
    CHECK(mcdm_alloc(&h, (64u << 20) + 1, &h2) == 0);
    b = mcdm_find(&h, h2);
    CHECK(b && h.heaps[b->chunk].own && h.heaps[b->chunk].size >= (64u << 20) + 4096);
    CHECK(mcdm_free(&h, h2) == 0);
    CHECK(f.dropped == 1);
    CHECK(mcdm_free(&h, h2) == -ENOENT);

    /* Qwen3-0.6B's int8 output.weight on one core (151936 x 1024): one heap
     * of its own, within what the driver takes as one heap */
    CHECK(mcdm_alloc(&h, 151936ull * 1024, &h2) == 0);
    b = mcdm_find(&h, h2);
    CHECK(b && h.heaps[b->chunk].own && h.heaps[b->chunk].size <= RKNPU_MCDM_HEAP_MAX);
    CHECK(mcdm_free(&h, h2) == 0);
    CHECK(f.dropped == 2);

    /* freed neighbours merge back into one range */
    CHECK(mcdm_alloc(&h, 8192, &h2) == 0 && mcdm_alloc(&h, 8192, &h3) == 0);
    used = h.heaps[0].used;
    CHECK(mcdm_free(&h, h2) == 0 && mcdm_free(&h, h3) == 0);
    CHECK(h.heaps[0].used == used - 16384);
    CHECK(h.heaps[0].nfree == 1 && h.heaps[0].free[0].off == 4096);
    CHECK(mcdm_free(&h, h1) == 0);
    CHECK(h.heaps[0].used == 0 && h.heaps[0].nfree == 1 && h.heaps[0].free[0].len == MCDM_HEAP_FIRST);

    /* random allocations and frees, as charsiu's layer loads and unloads */
    for (step = 0; step < 20000; step++) {
        if (n < LIVE_MAX && (n == 0 || rnd() % 3 != 0)) {
            unsigned long long s = (rnd() % 4 == 0) ? (rnd() % (3u << 20)) + 1 : (rnd() % 65536) + 1;
            struct mcdm_bo *nb;

            if (mcdm_alloc(&h, s, &hd[n]) != 0) {
                CHECK(h.total + s > h.limit);
                continue;
            }
            nb = mcdm_find(&h, hd[n]);
            h.heaps[nb->chunk].cpu[nb->off] = (unsigned char)hd[n];
            h.heaps[nb->chunk].cpu[nb->off + s - 1] = (unsigned char)(hd[n] >> 8);
            sz[n++] = s;
        } else {
            i = rnd() % n;
            CHECK(mcdm_free(&h, hd[i]) == 0);
            hd[i] = hd[n - 1];
            sz[i] = sz[n - 1];
            n--;
        }
        if (step % 997 == 0)
            check_live(&h, hd, sz, n);
    }
    check_live(&h, hd, sz, n);

    /* a render names every heap alive, and only those */
    {
        unsigned m = mcdm_heap_list(&h, list, MCDM_HEAPS_MAX), live = 0;

        for (i = 0; i < h.nheaps; i++)
            live += h.heaps[i].size != 0;
        CHECK(m == live && m >= 1 && m < 40);
    }

    /* the limit holds (RKNPU_BO_MAX_TOTAL_IOMMU), and a failed heap leaves nothing behind */
    while (n)
        CHECK(mcdm_free(&h, hd[--n]) == 0);
    {
        unsigned got = 0, hh;

        while (mcdm_alloc(&h, 60u << 20, &hh) == 0)
            got++;
        CHECK(h.total <= h.limit);
        CHECK(got >= 23);       /* the 16 MiB first heap, then 64 MiB heaps up to 1.5 GiB */
        f.fail_next = 1;
        mcdm_heap_fini(&h);
        CHECK(f.live == 0);
        mcdm_heap_init(&h, 1536ull << 20, fake_grow, fake_drop, &f);
        f.fail_next = 1;
        CHECK(mcdm_alloc(&h, 4096, &hh) == -ENOMEM);
        CHECK(h.total == 0);
        CHECK(mcdm_alloc(&h, 4096, &hh) == 0);
        mcdm_heap_fini(&h);
        CHECK(f.live == 0);
    }
}

/* ---- the job record, Render to SubmitCommand ------------------------------ */

/*
 * A stand-in for dxgkrnl's side of one DMA buffer's private data: Render is
 * handed a cursor at `at` and the room left; SubmitCommand gets the base,
 * the whole size, and [start, end) = where the cursor was and where the
 * render left it. `advance_seen` 0 models a dxgkrnl that ignores the
 * cursor and hands over [0, size) (what maliwddm's reads at the base
 * relied on).
 */
struct fake_priv {
    unsigned char buf[3 * sizeof(NM_DMA_PRIV)];
    unsigned int size;
    unsigned int at;
    int advance_seen;
};

typedef void (*render_fn)(void **cursor, unsigned int room, const NM_DMA_PRIV *job);

/* the driver's render (command.c NmRender): clear, then the record put */
static void render_now(void **cursor, unsigned int room, const NM_DMA_PRIV *job)
{
    nm_priv_clear(*cursor, room);
    if (job)
        CHECK(nm_priv_put(cursor, room, job) == 1);
}

/* the first board run's render: written at the cursor, cursor left alone */
static void render_m1_board(void **cursor, unsigned int room, const NM_DMA_PRIV *job)
{
    nm_priv_clear(*cursor, room);
    if (job && room >= sizeof(*job))
        *(NM_DMA_PRIV *)*cursor = *job;
}

/* One Render then one SubmitCommand; the record SubmitCommand finds. */
static NM_DMA_PRIV *fake_submit(struct fake_priv *f, render_fn render, const NM_DMA_PRIV *job)
{
    void *cursor = f->buf + f->at;
    unsigned int start = f->at, end;

    render(&cursor, f->size - f->at, job);
    end = (unsigned int)((unsigned char *)cursor - f->buf);
    if (!f->advance_seen) {
        start = 0;
        end = f->size;
    }
    f->at = end < f->size ? end : 0;
    return nm_priv_find(f->buf, f->size, start, end, 3);
}

/* What the M1 driver's SubmitCommand asked of the extent before nmpriv.h. */
static int old_find(unsigned int start, unsigned int end, unsigned int size)
{
    return !(start > end || end > size || end - start < sizeof(NM_DMA_PRIV));
}

static void job_record(NM_DMA_PRIV *j, unsigned node, unsigned long long seq)
{
    unsigned i;

    memset(j, 0, sizeof(*j));
    j->Magic = NM_DMA_PRIV_MAGIC;
    j->Node = node;
    j->TaskCount = 3;
    j->Slot = (unsigned)(seq % NM_SLOTS);
    j->Seq = seq;
    j->Ctx = (void *)(uintptr_t)0x1000;
    j->StatusAlloc = (void *)(uintptr_t)0x2000;
    j->StatusOff = 64 * (unsigned)(seq % 64);
    for (i = 0; i < 3; i++) {
        j->Tasks[i].regcmd = 0x00100000u + i * 0x4000u;
        j->Tasks[i].regcmd_count = 148;
    }
}

static void test_priv(void)
{
    struct fake_priv f;
    NM_DMA_PRIV j, *got;
    int model;

    for (model = 0; model < 2; model++) {
        memset(&f, 0xCD, sizeof(f));
        f.size = sizeof(NM_DMA_PRIV);   /* the context's DmaBufferPrivateDataSize */
        f.at = 0;
        f.advance_seen = model == 0;
        job_record(&j, 2, 41);
        got = fake_submit(&f, render_now, &j);
        CHECK(got != NULL && !memcmp(got, &j, sizeof(j)));
        /* a render with no command leaves no job, not the last one's */
        got = fake_submit(&f, render_now, NULL);
        CHECK(got == NULL);
        job_record(&j, 0, 42);
        got = fake_submit(&f, render_now, &j);
        CHECK(got != NULL && got->Seq == 42 && got->Node == 0);
    }

    /* the extent the render advanced holds the record: the old check finds it */
    CHECK(old_find(0, sizeof(NM_DMA_PRIV), sizeof(NM_DMA_PRIV)));
    /* the board run: the cursor was not advanced, the extent was empty, and
     * the old check found no job in any submission */
    CHECK(!old_find(0, 0, sizeof(NM_DMA_PRIV)));
    memset(&f, 0, sizeof(f));
    f.size = sizeof(NM_DMA_PRIV);
    f.advance_seen = 1;
    job_record(&j, 1, 7);
    got = fake_submit(&f, render_m1_board, &j);
    CHECK(got != NULL && got->Seq == 7);   /* nm_priv_find takes the empty extent too */

    /* two renders into one buffer: each submission finds its own */
    memset(&f, 0, sizeof(f));
    f.size = 2 * sizeof(NM_DMA_PRIV);
    f.advance_seen = 1;
    job_record(&j, 0, 100);
    got = fake_submit(&f, render_now, &j);
    CHECK(got != NULL && got->Seq == 100 && (unsigned char *)got == f.buf);
    job_record(&j, 1, 101);
    got = fake_submit(&f, render_now, &j);
    CHECK(got != NULL && got->Seq == 101 && (unsigned char *)got == f.buf + sizeof(NM_DMA_PRIV));

    /* refusals: no room, a partial extent, fields out of range */
    {
        unsigned char small[sizeof(NM_DMA_PRIV) - 8];
        void *c = small;
        NM_DMA_PRIV bad;

        job_record(&j, 0, 5);
        CHECK(nm_priv_put(&c, sizeof(small), &j) == 0 && c == small);
        memset(&f, 0, sizeof(f));
        f.size = sizeof(NM_DMA_PRIV);
        memcpy(f.buf, &j, sizeof(j));
        CHECK(nm_priv_find(f.buf, f.size, 0, 16, 3) == NULL);
        CHECK(nm_priv_find(f.buf, f.size, 8, f.size, 3) == NULL);
        CHECK(nm_priv_find(NULL, f.size, 0, f.size, 3) == NULL);
        CHECK(nm_priv_find(f.buf, f.size, 0, f.size, 3) != NULL);
        bad = j; bad.Node = 3;
        memcpy(f.buf, &bad, sizeof(bad));
        CHECK(nm_priv_find(f.buf, f.size, 0, f.size, 3) == NULL);
        bad = j; bad.TaskCount = 0;
        memcpy(f.buf, &bad, sizeof(bad));
        CHECK(nm_priv_find(f.buf, f.size, 0, f.size, 3) == NULL);
        bad = j; bad.Slot = NM_SLOTS;
        memcpy(f.buf, &bad, sizeof(bad));
        CHECK(nm_priv_find(f.buf, f.size, 0, f.size, 3) == NULL);
        bad = j; bad.Ctx = NULL;
        memcpy(f.buf, &bad, sizeof(bad));
        CHECK(nm_priv_find(f.buf, f.size, 0, f.size, 3) == NULL);
    }
}

/* ---- a core node's queue: fences, preemption, resets (nmqueue.h) ---------- */

/*
 * A stand-in for the driver and the core under nmqueue.h: the core runs
 * one job at a time, the test ends it; the stream slots are a context's;
 * every note is checked against what dxgkrnl requires (TDR in Windows 8:
 * LastAbortedFenceId between the last completed and the last submitted
 * fence, completions in order, every preemption answered once).
 */
struct fake_core {
    int busy;                   /* an escaped job holds the core */
    nmq_job *running;
    unsigned int starts;
    volatile long slots[NM_SLOTS];
    volatile long gen;
    unsigned int frees;
    int paging_off;             /* the core's IOMMU is off: no job may start */
    unsigned int refused;
};

static int fq_busy(void *drv, unsigned int node)
{
    (void)node;
    return ((struct fake_core *)drv)->busy;
}

static int fq_start(void *drv, unsigned int node, nmq_job *job)
{
    struct fake_core *c = (struct fake_core *)drv;

    (void)node;
    CHECK(c->running == NULL);
    if (c->paging_off) {
        c->refused++;
        return 0;
    }
    c->running = job;
    c->starts++;
    return 1;
}

static void fq_free(void *drv, void *ctx, unsigned int slot, unsigned int gen)
{
    struct fake_core *c = (struct fake_core *)drv;

    CHECK(ctx == (void *)c);
    if (nm_slot_free(c->slots, NM_SLOTS, slot, gen))
        c->frees++;
}

/* dxgkrnl's view: the last fence it was told completed */
struct fake_vidsch {
    unsigned int completed, preempt_answers, faults;
    unsigned int last_preempt_fence, last_preempt_completed;
};

static void fq_notes(struct fake_vidsch *v, const nmq_note *n, unsigned int count)
{
    unsigned int i;

    for (i = 0; i < count; i++) {
        if (n[i].Type == NMQ_NOTE_COMPLETED) {
            CHECK(n[i].Fence >= v->completed);
            v->completed = n[i].Fence;
        } else if (n[i].Type == NMQ_NOTE_PREEMPTED) {
            v->preempt_answers++;
            v->last_preempt_fence = n[i].Fence;
            v->last_preempt_completed = n[i].LastCompleted;
            CHECK(n[i].LastCompleted >= v->completed);
            v->completed = n[i].LastCompleted;
        } else if (n[i].Type == NMQ_NOTE_FAULTED) {
            v->faults++;
        }
    }
}

/* A rendered job: a slot of the context taken, as NmRender does. */
static nmq_job fq_job(struct fake_core *c, unsigned int fence)
{
    nmq_job j;
    unsigned int gen = 0;
    int s = nm_slot_try(c->slots, NM_SLOTS, &c->gen, 0, &gen);

    memset(&j, 0, sizeof(j));
    CHECK(s >= 0);
    j.Fence = fence;
    j.TaskCount = 1;
    j.Slot = (unsigned int)(s < 0 ? 0 : s);
    j.SlotGen = gen;
    j.Ctx = c;
    return j;
}

static unsigned int fq_slots_busy(const struct fake_core *c)
{
    unsigned int i, n = 0;

    for (i = 0; i < NM_SLOTS; i++)
        n += c->slots[i] != 0;
    return n;
}

static void fq_push(nmq_node *q, const nmq_ops *ops, struct fake_vidsch *v, const nmq_job *j)
{
    nmq_note n[NMQ_NOTES_MAX];
    unsigned int count = 0;

    CHECK(nmq_push(q, j, ops, n, &count) == 0);
    fq_notes(v, n, count);
}

/* the running job ends (the ISR) */
static void fq_end(nmq_node *q, struct fake_core *c, const nmq_ops *ops, struct fake_vidsch *v, int ok,
                   int fault_report)
{
    nmq_note n[NMQ_NOTES_MAX];
    unsigned int count = 0;

    CHECK(c->running != NULL);
    c->running = NULL;
    nmq_complete(q, ok, fault_report, 0x7, ops, n, &count);
    fq_notes(v, n, count);
    if (q->FaultHeld)
        c->running = nmq_head(q);   /* held on the core until the reset */
}

/* ResetEngine: the driver stops the core, then the queue's abort */
static unsigned int fq_reset(nmq_node *q, struct fake_core *c, const nmq_ops *ops, struct fake_vidsch *v,
                             int adapter)
{
    nmq_note n[NMQ_NOTES_MAX];
    unsigned int count = 0, fence;
    int was;

    c->running = NULL;
    fence = nmq_abort(q, adapter, ops, &was);
    CHECK(fence >= v->completed && fence <= q->LastSubmitted);
    nmq_reset_done(q, ops, n, &count);
    fq_notes(v, n, count);
    v->completed = q->LastCompleted;    /* dxgkrnl takes the returned fence as done or aborted */
    return fence;
}

/*
 * A round through three cores' queues. One D3DKMTRender carries a job for
 * each core; dxgkrnl renders it on the owning context and on every context
 * it was broadcast to, so each core's queue gets a submission with a fence
 * of its own, as with three renders. The transport's packing
 * (rkx_round_pack) and the driver's choice (rknpu_mcdm_round_find, then the
 * job's own check) are the real ones; the cores and dxgkrnl's fence rules
 * are test_queue's stand-ins.
 */
struct fake_round {
    struct fake_core c[3];
    struct fake_vidsch v[3];
    nmq_node q[3];
    nmq_ops ops[3];
    unsigned int fence[3];          /* the last fence dxgkrnl gave each node */
    nmq_job last[3];                /* the last job queued on each node, as dxgkrnl keeps its DMA buffer */
    unsigned long long seq;
};

static void fr_init(struct fake_round *f)
{
    unsigned n;

    memset(f, 0, sizeof(*f));
    for (n = 0; n < 3; n++) {
        f->ops[n].Drv = &f->c[n];
        f->ops[n].CoreBusy = fq_busy;
        f->ops[n].Start = fq_start;
        f->ops[n].SlotFree = fq_free;
        nmq_init(&f->q[n], n);
    }
}

/* What DxgkDdiRender does with the command buffer on node's context: 1 a
 * job was taken and queued, 0 an empty render, -1 refused. Every context
 * gets a submission either way, so its fences stay in order. */
static int fr_render(struct fake_round *f, const unsigned char *cmd, unsigned len, unsigned node)
{
    rknpu_mcdm_round h;
    rknpu_mcdm_job j;
    nmq_job qj;
    unsigned off = 0, sub = len, have = len < sizeof(h) ? len : (unsigned)sizeof(h);
    int found;

    memset(&h, 0, sizeof(h));
    memcpy(&h, cmd, have);
    found = rknpu_mcdm_round_find(&h, have, len, node, &off, &sub);
    if (found == RKNPU_MCDM_ROUND_BAD)
        return -1;
    if (found == RKNPU_MCDM_ROUND_OTHER) {
        memset(&qj, 0, sizeof(qj));
        qj.Fence = ++f->fence[node];
        fq_push(&f->q[node], &f->ops[node], &f->v[node], &qj);
        return 0;
    }
    memset(&j, 0, sizeof(j));
    memcpy(&j, cmd + off, sub < sizeof(j) ? sub : sizeof(j));
    if (rknpu_mcdm_job_check(&j, sub, node, 3, RKNPU_COPY_ARENA_BYTES) != RKNPU_MCDM_JOB_OK)
        return -1;
    qj = fq_job(&f->c[node], ++f->fence[node]);
    qj.TaskCount = j.task_count;
    f->last[node] = qj;
    fq_push(&f->q[node], &f->ops[node], &f->v[node], &qj);
    return 1;
}

/* A round of one job for each core in `cores`, held, packed and rendered on
 * every one of those contexts: the jobs taken. */
static unsigned fr_round(struct fake_round *f, const unsigned *cores, unsigned n)
{
    union { unsigned char b[3 * RKX_ROUND_BLOB + sizeof(rknpu_mcdm_round)]; unsigned long long align; } cmd;
    struct rkx_round r;
    rknpu_submit_in s;
    unsigned i, len, taken = 0;

    memset(&r, 0, sizeof(r));
    for (i = 0; i < n; i++) {
        struct rkx_round_job *hj = rkx_round_next(&r);

        CHECK(hj != NULL && !rkx_round_has(&r, cores[i]));
        if (hj == NULL)
            return 0;
        submit_of(&s, cores[i], 1 + i);
        f->seq++;
        hj->len = rkx_mcdm_pack(&hj->u.job, &s, f->seq, 0x00200040u + 64u * (unsigned)(f->seq % 16));
        hj->core = cores[i];
        hj->seq = f->seq;
        r.n++;
    }
    len = rkx_round_pack(&r, cmd.b, sizeof(cmd.b));
    CHECK(len != 0);
    for (i = 0; i < n; i++) {
        int got = fr_render(f, cmd.b, len, cores[i]);

        CHECK(got == 1);
        taken += got == 1;
    }
    return taken;
}

static void test_round_queues(void)
{
    static const unsigned all[3] = { 0, 1, 2 }, back[3] = { 2, 0, 1 }, two[2] = { 1, 2 };
    union { unsigned char b[3 * RKX_ROUND_BLOB + sizeof(rknpu_mcdm_round)]; unsigned long long align; } cmd;
    struct fake_round f;
    struct rkx_round r;
    rknpu_submit_in s;
    rknpu_mcdm_job j;
    unsigned n, len, fence;

    /* the switch: asked for and offered, or off */
    CHECK(!rkx_mcdm_round_of(NULL, RKNPU_MCDM_CAP_ROUND) && !rkx_mcdm_round_of("", RKNPU_MCDM_CAP_ROUND));
    CHECK(!rkx_mcdm_round_of("0", RKNPU_MCDM_CAP_ROUND) && rkx_mcdm_round_of("1", RKNPU_MCDM_CAP_ROUND));
    CHECK(!rkx_mcdm_round_of("1", RKNPU_MCDM_CAP_RENDER | RKNPU_MCDM_CAP_CACHED));   /* a driver without rounds */

    /* a driver without rounds refuses the buffer as a job with a wrong
     * magic, on every context, and queues nothing */
    memset(&r, 0, sizeof(r));
    for (n = 0; n < 3; n++) {
        submit_of(&s, n, 2);
        r.j[n].len = rkx_mcdm_pack(&r.j[n].u.job, &s, 40 + n, 0x00200040u);
        r.j[n].core = n;
        r.n++;
    }
    len = rkx_round_pack(&r, cmd.b, sizeof(cmd.b));
    CHECK(len != 0 && rkx_round_next(&r) == NULL && rkx_round_has(&r, 2) && !rkx_round_has(&r, 3));
    memset(&j, 0, sizeof(j));
    memcpy(&j, cmd.b, len < sizeof(j) ? len : sizeof(j));
    for (n = 0; n < 3; n++)
        CHECK(rknpu_mcdm_job_check(&j, len, n, 3, RKNPU_COPY_ARENA_BYTES) == RKNPU_MCDM_JOB_MAGIC_BAD);
    /* a buffer too small for the round: nothing packed, the jobs go one by one */
    CHECK(rkx_round_pack(&r, cmd.b, (unsigned)sizeof(rknpu_mcdm_round) + r.j[0].len) == 0);
    CHECK(rkx_round_pack(&r, cmd.b, 8) == 0);
    r.n = 0;
    CHECK(rkx_round_pack(&r, cmd.b, sizeof(cmd.b)) == 0);

    /* 1. fences: three rounds queued on every core, ended in another order
     * on each; every core completes its own fences in order, starts each
     * job once and frees each slot once */
    fr_init(&f);
    CHECK(fr_round(&f, all, 3) == 3 && fr_round(&f, back, 3) == 3 && fr_round(&f, all, 3) == 3);
    for (n = 0; n < 3; n++)
        CHECK(f.c[n].starts == 1 && f.q[n].Running && f.q[n].Count == 3 && f.v[n].completed == 0);
    fq_end(&f.q[2], &f.c[2], &f.ops[2], &f.v[2], 1, 0);
    fq_end(&f.q[2], &f.c[2], &f.ops[2], &f.v[2], 1, 0);
    CHECK(f.v[2].completed == 2 && f.v[0].completed == 0 && f.v[1].completed == 0);
    fq_end(&f.q[0], &f.c[0], &f.ops[0], &f.v[0], 1, 0);
    fq_end(&f.q[1], &f.c[1], &f.ops[1], &f.v[1], 1, 0);
    fq_end(&f.q[1], &f.c[1], &f.ops[1], &f.v[1], 1, 0);
    fq_end(&f.q[1], &f.c[1], &f.ops[1], &f.v[1], 1, 0);
    fq_end(&f.q[0], &f.c[0], &f.ops[0], &f.v[0], 1, 0);
    fq_end(&f.q[0], &f.c[0], &f.ops[0], &f.v[0], 1, 0);
    fq_end(&f.q[2], &f.c[2], &f.ops[2], &f.v[2], 1, 0);
    for (n = 0; n < 3; n++)
        CHECK(f.v[n].completed == 3 && f.c[n].starts == 3 && !f.q[n].Running && f.q[n].Count == 0 &&
              fq_slots_busy(&f.c[n]) == 0 && f.c[n].frees == 3);

    /* a round for two of the three cores: the third is not broadcast to and
     * gets nothing; rendered on it all the same, it is an empty submission */
    CHECK(fr_round(&f, two, 2) == 2);
    CHECK(!f.q[0].Running && f.q[1].Running && f.q[2].Running);
    memset(&r, 0, sizeof(r));
    submit_of(&s, 1, 1);
    r.j[0].len = rkx_mcdm_pack(&r.j[0].u.job, &s, 900, 0x00200040u);
    r.j[0].core = 1;
    r.n = 1;
    len = rkx_round_pack(&r, cmd.b, sizeof(cmd.b));
    CHECK(len != 0 && fr_render(&f, cmd.b, len, 0) == 0);
    CHECK(f.v[0].completed == 4 && !f.q[0].Running && f.c[0].starts == 3);
    fq_end(&f.q[1], &f.c[1], &f.ops[1], &f.v[1], 1, 0);
    fq_end(&f.q[2], &f.c[2], &f.ops[2], &f.v[2], 1, 0);
    CHECK(f.v[1].completed == 4 && f.v[2].completed == 4);

    /* 2. a job cut off inside a round: core 1 hangs and dxgkrnl resets that
     * engine only. Its fence is the aborted one, the round's other two jobs
     * end as if nothing had happened, and the next round's job for core 1,
     * handed back by the reset, is resubmitted with a new fence and its slot */
    fr_init(&f);
    CHECK(fr_round(&f, all, 3) == 3 && fr_round(&f, all, 3) == 3);
    fq_end(&f.q[0], &f.c[0], &f.ops[0], &f.v[0], 1, 0);
    fence = fq_reset(&f.q[1], &f.c[1], &f.ops[1], &f.v[1], 0);
    CHECK(fence == 1 && f.q[1].LastAborted == 1 && f.q[1].EngineResets == 1 && f.q[1].Aborted == 1);
    CHECK(f.q[0].EngineResets == 0 && f.q[2].EngineResets == 0 && f.q[0].Aborted == 0 && f.q[2].Aborted == 0);
    fq_end(&f.q[2], &f.c[2], &f.ops[2], &f.v[2], 1, 0);
    CHECK(f.v[0].completed == 1 && f.v[2].completed == 1 && f.q[0].Running && f.q[2].Running && !f.q[1].Running);
    f.last[1].Fence = ++f.fence[1];
    fq_push(&f.q[1], &f.ops[1], &f.v[1], &f.last[1]);
    CHECK(f.q[1].Running);
    for (n = 0; n < 3; n++)
        fq_end(&f.q[n], &f.c[n], &f.ops[n], &f.v[n], 1, 0);
    CHECK(f.v[0].completed == 2 && f.v[2].completed == 2 && f.v[1].completed == 3);
    for (n = 0; n < 3; n++)
        CHECK(f.c[n].starts == 2 && !f.q[n].Running && f.q[n].Count == 0 && fq_slots_busy(&f.c[n]) == 0);
    CHECK(fr_round(&f, all, 3) == 3);
    for (n = 0; n < 3; n++) {
        CHECK(f.q[n].Running);
        fq_end(&f.q[n], &f.c[n], &f.ops[n], &f.v[n], 1, 0);
        CHECK(f.v[n].completed == f.fence[n] && f.q[n].Count == 0 && fq_slots_busy(&f.c[n]) == 0);
    }

    /* 3. the whole device reset in the middle of a round, another round
     * queued behind it: on every core every submitted fence counts as done,
     * what was queued is cancelled and never runs, no slot is lost, and a
     * round afterwards completes on all three */
    fr_init(&f);
    CHECK(fr_round(&f, all, 3) == 3 && fr_round(&f, back, 3) == 3);
    fq_end(&f.q[1], &f.c[1], &f.ops[1], &f.v[1], 1, 0);     /* core 1 is in the second round already */
    for (n = 0; n < 3; n++) {
        fence = fq_reset(&f.q[n], &f.c[n], &f.ops[n], &f.v[n], 1);
        CHECK(fence == (n == 1 ? 2u : 1u));
        CHECK(f.q[n].LastCompleted == 2 && f.q[n].AdapterResets == 1 && f.q[n].Count == 0 && !f.q[n].Running);
        /* the second round's job: aborted on core 1, where it ran; on the
         * others never resubmitted, so dxgkrnl cancels it */
        CHECK(nm_slot_free(f.c[n].slots, NM_SLOTS, f.last[n].Slot, f.last[n].SlotGen) == (n != 1));
        CHECK(fq_slots_busy(&f.c[n]) == 0 && f.c[n].starts == (n == 1 ? 2u : 1u));
    }
    CHECK(fr_round(&f, all, 3) == 3);
    for (n = 0; n < 3; n++) {
        CHECK(f.q[n].Running);
        fq_end(&f.q[n], &f.c[n], &f.ops[n], &f.v[n], 1, 0);
        CHECK(f.v[n].completed == 3 && f.fence[n] == 3 && f.q[n].Count == 0 && fq_slots_busy(&f.c[n]) == 0);
    }
}

static void test_queue(void)
{
    struct fake_core c;
    struct fake_vidsch v;
    nmq_node q;
    nmq_ops ops;
    nmq_note n[NMQ_NOTES_MAX];
    nmq_job a, b, d, empty;
    unsigned int count, fence, gen;

    memset(&c, 0, sizeof(c));
    memset(&v, 0, sizeof(v));
    ops.Drv = &c;
    ops.CoreBusy = fq_busy;
    ops.Start = fq_start;
    ops.SlotFree = fq_free;
    nmq_init(&q, 1);

    /* in order: two jobs and an empty entry between them */
    a = fq_job(&c, 1);
    fq_push(&q, &ops, &v, &a);
    memset(&empty, 0, sizeof(empty));
    empty.Fence = 2;
    fq_push(&q, &ops, &v, &empty);
    b = fq_job(&c, 3);
    fq_push(&q, &ops, &v, &b);
    CHECK(c.starts == 1 && q.Running && v.completed == 0);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 2 && c.starts == 2);      /* 1, then the empty 2 in its turn */
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 3 && !q.Running && q.Count == 0 && fq_slots_busy(&c) == 0);

    /* preemption with nothing running: answered at once */
    count = 0;
    nmq_preempt(&q, 100, n, &count);
    fq_notes(&v, n, count);
    CHECK(v.preempt_answers == 1 && v.last_preempt_fence == 100 && v.last_preempt_completed == 3);

    /* preemption while a job runs: answered when it ends, the queued one
     * handed back with its slot kept for the resubmission */
    a = fq_job(&c, 4);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 5);
    fq_push(&q, &ops, &v, &b);
    count = 0;
    nmq_preempt(&q, 101, n, &count);
    CHECK(count == 0 && q.PreemptPending && q.Count == 1);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.preempt_answers == 2 && v.last_preempt_fence == 101 && v.last_preempt_completed == 4);
    CHECK(!q.Running && q.Count == 0 && fq_slots_busy(&c) == 1);   /* b's */
    b.Fence = 6;                                    /* resubmitted with a new fence */
    fq_push(&q, &ops, &v, &b);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 6 && fq_slots_busy(&c) == 0);

    /* an escaped job holds the core: nothing starts, a preemption is answered */
    c.busy = 1;
    a = fq_job(&c, 7);
    fq_push(&q, &ops, &v, &a);
    CHECK(!q.Running && q.Count == 1);
    count = 0;
    nmq_preempt(&q, 102, n, &count);
    fq_notes(&v, n, count);
    CHECK(v.preempt_answers == 3 && v.last_preempt_completed == 6 && q.Count == 0);
    c.busy = 0;
    a.Fence = 8;
    fq_push(&q, &ops, &v, &a);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 8 && fq_slots_busy(&c) == 0);

    /* a hang: the running job never ends, a preemption goes unanswered,
     * the engine is reset. LastAbortedFenceId is the hung job's; the queued
     * one is handed back and resubmitted; the aborted slot is free, and a
     * late CancelCommand of the aborted buffer does not free the slot a new
     * render took since */
    a = fq_job(&c, 9);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 10);
    fq_push(&q, &ops, &v, &b);
    count = 0;
    nmq_preempt(&q, 103, n, &count);
    CHECK(count == 0);
    fence = fq_reset(&q, &c, &ops, &v, 0);
    CHECK(fence == 9 && q.LastCompleted == 9 && q.LastAborted == 9 && q.EngineResets == 1 && q.Aborted == 1);
    CHECK(!q.PreemptPending && v.preempt_answers == 3 && fq_slots_busy(&c) == 1);
    d = fq_job(&c, 0);                              /* a new render takes a's slot */
    CHECK(d.Slot == a.Slot && d.SlotGen != a.SlotGen);
    CHECK(!nm_slot_free(c.slots, NM_SLOTS, a.Slot, a.SlotGen));   /* the late cancel */
    CHECK(fq_slots_busy(&c) == 2);
    b.Fence = 11;
    fq_push(&q, &ops, &v, &b);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 11);
    d.Fence = 12;
    fq_push(&q, &ops, &v, &d);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 12 && fq_slots_busy(&c) == 0);

    /* a reset with nothing running (the job ended between dxgkrnl's look
     * and the reset): LastAbortedFenceId is the last completed one */
    fence = fq_reset(&q, &c, &ops, &v, 0);
    CHECK(fence == 12 && q.Aborted == 1);

    /* nothing starts while a reset is under way */
    q.Resetting = 1;
    gen = c.starts;
    a = fq_job(&c, 13);
    fq_push(&q, &ops, &v, &a);
    CHECK(!q.Running && c.starts == gen);
    count = 0;
    nmq_reset_done(&q, &ops, n, &count);
    CHECK(q.Running);
    fq_end(&q, &c, &ops, &v, 1, 0);

    /* a fault with FaultReport 0 (M1): completes, the core is owed a reset,
     * the next job runs */
    a = fq_job(&c, 14);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 15);
    fq_push(&q, &ops, &v, &b);
    fq_end(&q, &c, &ops, &v, 0, 0);
    CHECK(v.completed == 14 && q.NeedReset && q.Faulted == 1 && q.Running);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 15 && fq_slots_busy(&c) == 0);
    q.NeedReset = 0;

    /* a fault with FaultReport 1: DMA_FAULTED, the job held, nothing behind
     * it starts, the reset aborts it */
    a = fq_job(&c, 16);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 17);
    fq_push(&q, &ops, &v, &b);
    gen = c.starts;
    fq_end(&q, &c, &ops, &v, 0, 1);
    CHECK(v.faults == 1 && q.FaultHeld && q.Running && v.completed == 15 && c.starts == gen);
    count = 0;
    nmq_advance(&q, &ops, n, &count);
    CHECK(c.starts == gen);
    fence = fq_reset(&q, &c, &ops, &v, 0);
    CHECK(fence == 16 && !q.FaultHeld && fq_slots_busy(&c) == 1);
    b.Fence = 18;
    fq_push(&q, &ops, &v, &b);
    fq_end(&q, &c, &ops, &v, 1, 1);
    CHECK(v.completed == 18 && fq_slots_busy(&c) == 0);

    /* the core's IOMMU is off: no job reaches the core, each one completes
     * as a failed one in its turn, its slot is free and the core is owed a
     * reset; with paging on again jobs run */
    gen = c.starts;
    c.paging_off = 1;
    c.busy = 1;                                     /* a reset by an escape holds the core */
    a = fq_job(&c, 181);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 182);
    fq_push(&q, &ops, &v, &b);
    CHECK(c.refused == 0 && q.Count == 2 && v.completed == 18);
    c.busy = 0;
    count = 0;
    nmq_advance(&q, &ops, n, &count);
    CHECK(count == 1);
    fq_notes(&v, n, count);
    CHECK(c.starts == gen && c.refused == 2 && c.running == NULL && !q.Running);
    CHECK(v.completed == 182 && q.Count == 0 && q.NeedReset && fq_slots_busy(&c) == 0);
    c.paging_off = 0;
    q.NeedReset = 0;
    a = fq_job(&c, 183);
    fq_push(&q, &ops, &v, &a);
    CHECK(c.starts == gen + 1);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 183);

    /* NpuPerProcess (ResetFirst): after a failed job nothing starts, whatever
     * asks, until the core is reset; the one behind it is not failed */
    q.ResetFirst = 1;
    gen = c.starts;
    a = fq_job(&c, 184);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 185);
    fq_push(&q, &ops, &v, &b);
    fq_end(&q, &c, &ops, &v, 0, 0);
    CHECK(v.completed == 184 && q.Resetting && q.NeedReset && !q.Running && q.Count == 1);
    count = 0;
    nmq_advance(&q, &ops, n, &count);
    CHECK(c.starts == gen + 1 && count == 0);
    /* the directory does not take: that job fails, and the next waits again */
    c.paging_off = 1;
    d = fq_job(&c, 186);
    fq_push(&q, &ops, &v, &d);
    count = 0;
    nmq_reset_done(&q, &ops, n, &count);
    fq_notes(&v, n, count);
    CHECK(v.completed == 185 && q.Resetting && q.NeedReset && q.Count == 1 && c.starts == gen + 1);
    c.paging_off = 0;
    count = 0;
    nmq_reset_done(&q, &ops, n, &count);
    CHECK(q.Running && !q.NeedReset && c.starts == gen + 2);
    fq_end(&q, &c, &ops, &v, 1, 0);
    CHECK(v.completed == 186 && fq_slots_busy(&c) == 0);
    q.ResetFirst = 0;

    /* an adapter-wide reset: every submitted fence counts as done */
    a = fq_job(&c, 190);
    fq_push(&q, &ops, &v, &a);
    b = fq_job(&c, 200);
    fq_push(&q, &ops, &v, &b);
    (void)fq_reset(&q, &c, &ops, &v, 1);
    CHECK(q.LastCompleted == 200 && q.AdapterResets == 1 && q.Count == 0 && !q.Running);
    /* b was never resubmitted: dxgkrnl cancels it */
    CHECK(nm_slot_free(c.slots, NM_SLOTS, b.Slot, b.SlotGen));
    CHECK(fq_slots_busy(&c) == 0);

    /* a full queue refuses */
    for (fence = 0; fence < NMQ_DEPTH; fence++) {
        memset(&empty, 0, sizeof(empty));
        empty.TaskCount = 1;
        empty.Ctx = &c;
        empty.Fence = 300 + fence;
        count = 0;
        CHECK(nmq_push(&q, &empty, &ops, n, &count) == 0);
    }
    count = 0;
    CHECK(nmq_push(&q, &empty, &ops, n, &count) == -1);

    /* generations are never 0 and a slot frees once */
    memset(&c, 0, sizeof(c));
    c.gen = 0x7FFFFFFF;
    CHECK(nm_slot_try(c.slots, NM_SLOTS, &c.gen, 0, &gen) == 0 && gen != 0);
    CHECK(nm_slot_free(c.slots, NM_SLOTS, 0, gen) && !nm_slot_free(c.slots, NM_SLOTS, 0, gen));
}

/* ---- the NPU temperature (nmtemp.h) -------------------------------------- */


/* ---- the paging node: operations run on the node (nmpage.h) ------------- */

/*
 * A stand-in for command.c's paging half: BuildPagingBuffer records on the
 * ring and into a paging buffer's private data, SubmitCommand pushes a
 * packet, the worker takes it, runs the ring up to its UpTo on a clock
 * (each operation costs its own time) and completes it. dxgkrnl's view
 * (fake_vidsch) checks the fences; the test checks the work.
 */
struct fake_pager {
    nmp_node q;
    nmp_ring ring;
    unsigned long long cost[NMP_RING];  /* each operation's time, by ring slot */
    unsigned int runs[NMP_RING];        /* how often each operation ran */
    unsigned long long clock;           /* the CPU's time */
    unsigned long long work_node, work_sync, busy;
    unsigned int ops_node, ops_sync;
    /* a paging buffer being built */
    unsigned char priv[NMP_PRIV_BYTES];
    void *cursor;
    unsigned int room;
    /* the worker's packet */
    int running;
    nmp_pkt pkt;
    unsigned int epoch;
    unsigned long long t_take;
};

static void fp_init(struct fake_pager *p)
{
    memset(p, 0, sizeof(*p));
    nmp_init(&p->q, 3);
}

static void fp_begin(struct fake_pager *p)
{
    memset(p->priv, 0xCC, sizeof(p->priv));     /* whatever the last buffer left */
    p->cursor = p->priv;
    p->room = sizeof(p->priv);
}

/* the ring up to `upto`, as NmPageRun */
static void fp_run(struct fake_pager *p, unsigned long long upto, int on_node)
{
    while (p->ring.Done < upto && p->ring.Done < p->ring.Built) {
        unsigned long long seq = p->ring.Done + 1, c = p->cost[nmp_ring_slot(seq)];

        p->runs[nmp_ring_slot(seq)]++;
        p->clock += c;
        if (on_node)
            p->work_node += c, p->ops_node++;
        else
            p->work_sync += c, p->ops_sync++;
        p->ring.Done = seq;
    }
}

/* BuildPagingBuffer: an operation costing `cost` (0: one with no work) */
static void fp_build(struct fake_pager *p, unsigned long long cost)
{
    unsigned long long seq = 0;

    if (cost) {
        if (!nmp_ring_room(&p->ring))
            fp_run(p, ~0ull, 0);            /* NmPageRecord's full ring */
        CHECK(nmp_ring_room(&p->ring));
        seq = ++p->ring.Built;
        p->cost[nmp_ring_slot(seq)] = cost;
        p->runs[nmp_ring_slot(seq)] = 0;
    }
    if (nmp_rec_put(&p->cursor, p->room, 1, seq ? seq : p->ring.Built))
        p->room -= sizeof(nmp_rec);
}

/* SubmitCommand: the packet of the buffer built since fp_begin; `empty`
 * hands over an empty extent, as a dxgkrnl that ignores the cursor would */
static unsigned long long fp_submit(struct fake_pager *p, unsigned int fence, int empty)
{
    unsigned int end = empty ? 0 : (unsigned int)((unsigned char *)p->cursor - p->priv);
    int exact = 0;
    unsigned long long upto = nmp_upto(p->priv, sizeof(p->priv), 0, end, p->ring.Built, &exact);

    CHECK(exact == !empty || end == 0);
    CHECK(nmp_push(&p->q, fence, upto) == 0);
    return upto;
}

/* the worker takes the next packet; 1 if there was one */
static int fp_take(struct fake_pager *p)
{
    if (p->running || !nmp_take(&p->q, &p->pkt, &p->epoch))
        return 0;
    p->running = 1;
    p->t_take = p->clock;
    fp_run(p, p->pkt.UpTo, 1);
    return 1;
}

/* the worker's packet is done: no completion is said before its work ran */
static void fp_done(struct fake_pager *p, struct fake_vidsch *v)
{
    nmq_note n[NMQ_NOTES_MAX];
    unsigned int count = 0, i;

    CHECK(p->running);
    p->running = 0;
    p->busy += p->clock - p->t_take;
    CHECK(p->ring.Done >= p->pkt.UpTo);
    if (nmp_done(&p->q, p->epoch, n, &count))
        CHECK(count >= 1 && n[0].Type == NMQ_NOTE_COMPLETED && n[0].Fence == p->pkt.Fence);
    for (i = 0; i < count; i++)
        CHECK(n[i].Node == 3);
    fq_notes(v, n, count);
}

static void fp_drain(struct fake_pager *p, struct fake_vidsch *v)
{
    while (fp_take(p))
        fp_done(p, v);
}

/* NmPageReset: abort, every operation recorded runs, the node goes on */
static unsigned int fp_reset(struct fake_pager *p, struct fake_vidsch *v, int adapter)
{
    unsigned int fence, before = v->completed;

    fence = nmp_abort(&p->q, adapter);
    CHECK(fence >= before && fence <= p->q.LastSubmitted);
    CHECK(p->q.Resetting && !p->q.Running && p->q.Count == 0);
    CHECK(!nmp_take(&p->q, &p->pkt, &p->epoch));      /* nothing to take while resetting */
    fp_run(p, ~0ull, 0);
    CHECK(p->ring.Done == p->ring.Built);
    nmp_reset_done(&p->q);
    v->completed = p->q.LastCompleted;
    return fence;
}

static void test_paging(void)
{
    static struct fake_pager p;
    struct fake_vidsch v;
    nmq_note n[NMQ_NOTES_MAX];
    unsigned char buf[64];
    void *cur;
    unsigned int count, i, fence;
    int exact;

    /* the record and its reader */
    cur = buf;
    CHECK(nmp_rec_put(&cur, 16, 1, 7) && cur == buf + 16);
    CHECK(!nmp_rec_put(&cur, 15, 1, 8) && cur == buf + 16);
    CHECK(nmp_rec_put(&cur, 48, 2, 9) && cur == buf + 32);
    CHECK(nmp_upto(buf, sizeof(buf), 0, 32, 20, &exact) == 9 && exact);
    CHECK(nmp_upto(buf, sizeof(buf), 0, 16, 20, &exact) == 7 && exact);
    CHECK(nmp_upto(buf, sizeof(buf), 16, 32, 20, &exact) == 9 && exact);
    CHECK(nmp_upto(buf, sizeof(buf), 0, 32, 8, &exact) == 7 && exact);    /* not built yet: not trusted */
    CHECK(nmp_upto(buf, sizeof(buf), 0, 0, 20, &exact) == 20 && !exact);  /* empty extent: everything built */
    CHECK(nmp_upto(buf, sizeof(buf), 0, 72, 20, &exact) == 20 && !exact); /* past the private data */
    CHECK(nmp_upto(NULL, 0, 0, 0, 5, &exact) == 5 && !exact);
    memset(buf, 0xCC, sizeof(buf));
    CHECK(nmp_upto(buf, sizeof(buf), 0, 64, 5, &exact) == 5 && !exact);   /* garbage */

    /* in order, once, never completed before the work; busy time is work */
    fp_init(&p);
    memset(&v, 0, sizeof(v));
    for (fence = 1; fence <= 40; fence++) {
        fp_begin(&p);
        for (i = 0; i < fence % 5; i++)
            fp_build(&p, 100 + fence * 10 + i);
        if (fence % 7 == 0)
            fp_build(&p, 0);                    /* an operation with no work */
        (void)fp_submit(&p, fence, 0);
        if (fence % 3 == 0)
            fp_drain(&p, &v);
    }
    fp_drain(&p, &v);
    CHECK(v.completed == 40 && p.q.LastCompleted == 40 && p.q.Completed == 40);
    CHECK(p.ring.Done == p.ring.Built);
    for (i = 1; i <= p.ring.Built; i++)
        CHECK(p.runs[nmp_ring_slot(i)] == 1);
    CHECK(p.busy == p.work_node && p.work_sync == 0 && p.ops_node == p.ring.Built);
    printf("mcdmtest: paging node: %u packets, %u operations, busy %llu = work %llu\n", p.q.Completed,
           p.ops_node, p.busy, p.work_node);

    /* an empty extent takes everything built: early, never late */
    fp_begin(&p);
    fp_build(&p, 50);
    fp_build(&p, 60);
    CHECK(fp_submit(&p, 41, 1) == p.ring.Built);
    fp_drain(&p, &v);
    CHECK(v.completed == 41 && p.ring.Done == p.ring.Built);
    /* a packet whose operations already ran completes with nothing to do */
    fp_begin(&p);
    fp_build(&p, 0);
    (void)fp_submit(&p, 42, 0);
    i = p.ops_node;
    fp_drain(&p, &v);
    CHECK(v.completed == 42 && p.ops_node == i);

    /* preemption, nothing running: answered at once, the queued go back */
    fp_begin(&p); fp_build(&p, 10); (void)fp_submit(&p, 43, 0);
    fp_begin(&p); fp_build(&p, 10); (void)fp_submit(&p, 44, 0);
    count = 0;
    nmp_preempt(&p.q, 900, n, &count);
    CHECK(count == 1 && n[0].Type == NMQ_NOTE_PREEMPTED && n[0].Fence == 900 && n[0].LastCompleted == 42);
    fq_notes(&v, n, count);
    CHECK(p.q.Count == 0 && p.q.Dropped == 2);
    /* dxgkrnl resubmits them with new fences and the same private data */
    CHECK(nmp_push(&p.q, 45, p.ring.Built - 1) == 0);
    CHECK(nmp_push(&p.q, 46, p.ring.Built) == 0);
    /* preemption with one running: answered with its completion */
    CHECK(fp_take(&p));
    count = 0;
    nmp_preempt(&p.q, 901, n, &count);
    CHECK(count == 0 && p.q.Count == 1 && p.q.PreemptPending);
    fp_done(&p, &v);
    CHECK(v.completed == 45 && v.last_preempt_fence == 901 && v.last_preempt_completed == 45);
    CHECK(p.q.Count == 0 && !p.q.Running);
    CHECK(nmp_push(&p.q, 47, p.ring.Built) == 0);
    fp_drain(&p, &v);
    CHECK(v.completed == 47 && p.ring.Done == p.ring.Built);

    /* engine reset with a packet running: it is the aborted one, its work
     * still finishes, its completion is never sent, and every operation
     * recorded has run before the node goes on */
    fp_begin(&p); fp_build(&p, 500); (void)fp_submit(&p, 48, 0);
    fp_begin(&p); fp_build(&p, 70); (void)fp_submit(&p, 49, 0);
    fp_begin(&p); fp_build(&p, 80); fp_build(&p, 90);      /* built, not yet submitted */
    CHECK(fp_take(&p));
    fence = fp_reset(&p, &v, 0);
    CHECK(fence == 48 && p.q.LastAborted == 48 && p.q.LastCompleted == 48 && p.q.EngineResets == 1);
    fp_done(&p, &v);                            /* the worker comes back: nothing said */
    CHECK(v.completed == 48 && p.q.Completed == 44);
    /* 49 comes back and completes with nothing left to do; the buffer being
     * built is submitted later and finds its work done */
    CHECK(nmp_push(&p.q, 50, p.ring.Built - 2) == 0);
    (void)fp_submit(&p, 51, 0);
    i = p.ops_node;
    fp_drain(&p, &v);
    CHECK(v.completed == 51 && p.ops_node == i);
    for (i = 1; i <= p.ring.Built; i++)
        CHECK(p.runs[nmp_ring_slot(i)] == 1);

    /* engine reset, idle: LastAbortedFenceId is the last completed */
    fence = fp_reset(&p, &v, 0);
    CHECK(fence == 51);
    /* adapter reset: the last submitted counts as completed */
    fp_begin(&p); fp_build(&p, 5); (void)fp_submit(&p, 52, 0);
    fp_begin(&p); fp_build(&p, 5); (void)fp_submit(&p, 53, 0);
    CHECK(fp_take(&p));
    fence = fp_reset(&p, &v, 1);
    CHECK(fence == 52 && p.q.LastCompleted == 53 && p.q.AdapterResets == 1);
    fp_done(&p, &v);
    CHECK(v.completed == 53 && p.ring.Done == p.ring.Built);

    /* a full queue refuses, a full ring runs everything synchronously */
    for (i = 0; i < NMP_DEPTH; i++)
        CHECK(nmp_push(&p.q, 100 + i, p.ring.Built) == 0);
    CHECK(nmp_push(&p.q, 999, p.ring.Built) == -1 && p.q.Full == 1);
    fp_drain(&p, &v);
    CHECK(v.completed == 100 + NMP_DEPTH - 1);
    i = p.ops_sync;
    for (fence = 0; fence < NMP_RING + 3; fence++)
        fp_build(&p, 1);
    CHECK(p.ops_sync > i && nmp_ring_room(&p.ring));
}

/* rk_tsadcv2_code_to_temp with rk3588_code_table, as mainline computes it */
static long mainline_code_to_temp(unsigned int code)
{
    static const struct { unsigned int code; long temp; } id[] = {
        { 0, -40000 }, { 215, -40000 }, { 285, 25000 }, { 350, 85000 }, { 395, 125000 }, { 0x1FF, 125000 },
    };
    unsigned int low = 1, high = 5, mid = 3;
    long num, denom;

    while (low <= high) {
        if (code <= id[mid].code && code > id[mid - 1].code)
            break;
        else if (code > id[mid].code)
            low = mid + 1;
        else
            high = mid - 1;
        mid = (low + high) / 2;
    }
    num = id[mid].temp - id[mid - 1].temp;
    num *= labs((long)id[mid - 1].code - (long)code);
    denom = labs((long)id[mid - 1].code - (long)id[mid].code);
    return id[mid - 1].temp + num / denom;
}

static void test_temp(void)
{
    unsigned int code;
    long mc;

    CHECK(!nm_tsadc_to_millic(0, &mc) && mc == 0);
    CHECK(!nm_tsadc_to_millic(214, &mc));
    CHECK(!nm_tsadc_to_millic(0x200, &mc));           /* bits above 9: no reading */
    CHECK(!nm_tsadc_to_millic(0xFFFFFFFFu, &mc));
    CHECK(nm_tsadc_to_millic(215, &mc) && mc == -40000);
    CHECK(nm_tsadc_to_millic(285, &mc) && mc == 25000);
    CHECK(nm_tsadc_to_millic(350, &mc) && mc == 85000);
    CHECK(nm_tsadc_to_millic(395, &mc) && mc == 125000);
    CHECK(nm_tsadc_to_millic(0x1FF, &mc) && mc == 125000);
    /* 308 K on the board's ACPI zones is about 35 C: code 296 */
    CHECK(nm_tsadc_to_millic(296, &mc) && mc == 35153);
    for (code = 216; code <= 0x1FF; code++) {
        CHECK(nm_tsadc_to_millic(code, &mc) && mc == mainline_code_to_temp(code));
        if (mc != mainline_code_to_temp(code))
            break;
    }
    CHECK(nm_temp_deci_c(0, 50000) == 0);
    CHECK(nm_temp_deci_c(1, 35153) == 352);
    CHECK(nm_temp_deci_c(1, -40000) == 10);
    CHECK(nm_temp_deci_c(1, 125000) == 1250);
}

/* ---- M3: the Render path's switches, the queue sweep, the stage times */

static void test_m3(void)
{
    struct rkx_mcdm_cfg c;
    struct rkx_pend p[MCDM_STATUS_SLOTS];
    static rknpu_mcdm_status recs[MCDM_STATUS_SLOTS];
    struct rkx_mcdm_stages st;
    unsigned int swept = 0, norec = 0, i;
    int bad;

    /* defaults are M2's; FAST turns all three on; each overrides */
    rkx_mcdm_cfg_of(NULL, NULL, NULL, NULL, &c);
    CHECK(c.queue == 1 && !c.lazy_signal && c.spin_us == RKX_MCDM_SPIN_DEF);
    rkx_mcdm_cfg_of("0", "", "", "", &c);
    CHECK(c.queue == 1 && !c.lazy_signal && c.spin_us == RKX_MCDM_SPIN_DEF);
    rkx_mcdm_cfg_of("1", NULL, NULL, NULL, &c);
    CHECK(c.queue == RKX_MCDM_QUEUE_MAX && c.lazy_signal && c.spin_us == RKX_MCDM_SPIN_AUTO);
    rkx_mcdm_cfg_of("1", "2", "always", "500", &c);
    CHECK(c.queue == 2 && !c.lazy_signal && c.spin_us == 500);
    rkx_mcdm_cfg_of(NULL, "99", "lazy", "auto", &c);
    CHECK(c.queue == RKX_MCDM_QUEUE_MAX && c.lazy_signal && c.spin_us == RKX_MCDM_SPIN_AUTO);
    rkx_mcdm_cfg_of(NULL, "0", "bogus", "-5", &c);
    CHECK(c.queue == 1 && !c.lazy_signal && c.spin_us == 0);
    /* ALIST and ESCAPE_TASKS: off by default and under FAST; escaping means no queue */
    rkx_mcdm_cfg_of2("1", NULL, NULL, NULL, NULL, NULL, &c);
    CHECK(c.queue == RKX_MCDM_QUEUE_MAX && !c.alist_status && c.escape_tasks == 0);
    CHECK(!rkx_mcdm_by_escape(&c, 1));
    rkx_mcdm_cfg_of2("1", "4", NULL, NULL, "status", "16", &c);
    CHECK(c.queue == 1 && c.alist_status && c.escape_tasks == 16 && c.lazy_signal);
    CHECK(rkx_mcdm_by_escape(&c, 1) && rkx_mcdm_by_escape(&c, 16) && !rkx_mcdm_by_escape(&c, 17));
    rkx_mcdm_cfg_of2(NULL, NULL, NULL, NULL, "all", "999", &c);
    CHECK(!c.alist_status && c.escape_tasks == RKNPU_MAX_TASKS && rkx_mcdm_by_escape(&c, RKNPU_MAX_TASKS));
    rkx_mcdm_cfg_of2(NULL, "3", NULL, NULL, NULL, "-1", &c);
    CHECK(c.escape_tasks == 0 && c.queue == 3);
    /* CACHED: on for the RK3588 when nothing is said, never on a driver
     * without it; ESCAPE_TASKS and ALIST=status turn off only the default */
    rkx_mcdm_cfg_of2(NULL, NULL, NULL, NULL, NULL, NULL, &c);
    CHECK(rkx_mcdm_cached_of(NULL, &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 1);
    CHECK(rkx_mcdm_cached_of("", &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 1);
    CHECK(rkx_mcdm_cached_of(NULL, &c, RKNPU_MCDM_CAP_CACHED, 0x3576u) == 0);
    CHECK(rkx_mcdm_cached_of(NULL, &c, RKNPU_MCDM_CAP_CACHED, 0) == 0);
    CHECK(rkx_mcdm_cached_of("0", &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 0);
    CHECK(rkx_mcdm_cached_of("1", &c, RKNPU_MCDM_CAP_CACHED, 0x3576u) == 1);
    CHECK(rkx_mcdm_cached_of("2", &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 2);
    CHECK(rkx_mcdm_cached_of("1", &c, ~RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 0);
    rkx_mcdm_cfg_of2(NULL, NULL, NULL, NULL, "status", NULL, &c);
    CHECK(rkx_mcdm_cached_of(NULL, &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 0);
    CHECK(rkx_mcdm_cached_of("1", &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 1);
    rkx_mcdm_cfg_of2(NULL, NULL, NULL, NULL, NULL, "4", &c);
    CHECK(rkx_mcdm_cached_of(NULL, &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 0);
    CHECK(rkx_mcdm_cached_of("1", &c, RKNPU_MCDM_CAP_CACHED, RKNPU_SOC_RK3588) == 1);
    /* M3b: a WAIT again for a job a POLL already saw finish is answered
     * from its record, on by default; only "0" turns it off */
    CHECK(c.rewait == 1 && rkx_mcdm_rewait_of(NULL) && rkx_mcdm_rewait_of("1") && !rkx_mcdm_rewait_of("0"));
    CHECK(rkx_mcdm_rewait_ok(100, 100, 100, 64));          /* the newest job */
    CHECK(rkx_mcdm_rewait_ok(37, 37, 100, 64));            /* 63 jobs old: its slot is still its own */
    CHECK(!rkx_mcdm_rewait_ok(36, 36, 100, 64));           /* 64 old: job 100 has its slot */
    CHECK(!rkx_mcdm_rewait_ok(0, 100, 100, 64));           /* the record was cleared for a new job */
    CHECK(!rkx_mcdm_rewait_ok(36, 100, 100, 64));          /* another job's record */
    CHECK(!rkx_mcdm_rewait_ok(101, 101, 100, 64));         /* never submitted */
    CHECK(!rkx_mcdm_rewait_ok(0, 0, 100, 64));             /* seq 0 is no job */
    CHECK(rkx_mcdm_bucket(1) == 0 && rkx_mcdm_bucket(4) == 1 && rkx_mcdm_bucket(5) == 2 && rkx_mcdm_bucket(16) == 2 &&
          rkx_mcdm_bucket(17) == 3 && rkx_mcdm_bucket(RKNPU_MAX_TASKS) == 3);
    /* an escaped seqno is told apart from the transport's, and the driver's
     * survives the round trip */
    CHECK(((123456789ull | RKX_MCDM_ESC_SEQ) & ~RKX_MCDM_ESC_SEQ) == 123456789ull);
    CHECK(RKX_MCDM_ESC_SEQ > (1ull << 40));
    /* the other process's device, as the board's 26300 said it */
    CHECK(rkx_mcdm_other_process(0xC01E0000u) && !rkx_mcdm_other_process(0xC0000001u) && !rkx_mcdm_other_process(0));
    /* the queue never outruns the driver's stream slots a context */
    CHECK(RKX_MCDM_QUEUE_MAX <= NM_SLOTS);

    /* auto spin: bounded, about the recent job time */
    CHECK(rkx_mcdm_spin(300, 5000) == 300);
    CHECK(rkx_mcdm_spin(RKX_MCDM_SPIN_AUTO, 0) == RKX_MCDM_SPIN_MIN);
    CHECK(rkx_mcdm_spin(RKX_MCDM_SPIN_AUTO, 800) == 1050);
    CHECK(rkx_mcdm_spin(RKX_MCDM_SPIN_AUTO, 100000) == RKX_MCDM_SPIN_MAX);
    CHECK(rkx_mcdm_ewma(0, 640) == 640 && rkx_mcdm_ewma(640, 1440) == 740);

    /* the sweep: jobs 10..13 on core 1 and 11 on core 2; WAIT for 13 */
    memset(p, 0, sizeof(p));
    memset(recs, 0, sizeof(recs));
    for (i = 10; i <= 13; i++) {
        unsigned int s = mcdm_status_slot(i);

        p[s].seq = i;
        p[s].core = 1;
        recs[s].seq = i;
        recs[s].result = RKNPU_JOB_DONE;
    }
    p[mcdm_status_slot(20)].seq = 20;           /* a later job of core 1: not swept */
    p[mcdm_status_slot(20)].core = 1;
    p[mcdm_status_slot(9)].seq = 9;             /* an older job of core 2: not swept */
    p[mcdm_status_slot(9)].core = 2;
    recs[mcdm_status_slot(11)].result = RKNPU_JOB_MMU_FAULT;
    recs[mcdm_status_slot(12)].result = RKNPU_JOB_DMA_ERROR;
    recs[mcdm_status_slot(10)].seq = 0;         /* never written */
    bad = rkx_mcdm_sweep(p, recs, MCDM_STATUS_SLOTS, 1, 13, &swept, &norec);
    CHECK(bad == (int)mcdm_status_slot(11));    /* the first failure, not the last */
    CHECK(swept == 3 && norec == 1);
    CHECK(p[mcdm_status_slot(10)].seq == 0 && p[mcdm_status_slot(12)].seq == 0);
    CHECK(p[mcdm_status_slot(13)].seq == 13 && p[mcdm_status_slot(20)].seq == 20 && p[mcdm_status_slot(9)].seq == 9);
    swept = norec = 0;
    CHECK(rkx_mcdm_sweep(p, recs, MCDM_STATUS_SLOTS, 1, 13, &swept, &norec) == -1 && swept == 0);

    /* the stage times */
    memset(&st, 0, sizeof(st));
    memset(&recs[0], 0, sizeof(recs[0]));
    recs[0].hw_us = 400;
    recs[0].queue_us = 20;
    rkx_mcdm_stage_add(&st, &recs[0], 60, 600);        /* an older driver: no stage times */
    recs[0].render_us = 30;
    recs[0].sched_us = 50;
    rkx_mcdm_stage_add(&st, &recs[0], 80, 700);
    CHECK(st.jobs == 2 && st.staged == 1 && st.drv_render == 30 && st.sched == 50);
    CHECK(st.bjobs[0] == 2 && st.bhw[0] == 800 && st.btotal[0] == 1300);   /* task_count 0 counts as 1 */
    /* (1300 - 140 - 800 - 40) / 2 - 50 */
    CHECK(rkx_mcdm_stage_rest(&st) > 109.9 && rkx_mcdm_stage_rest(&st) < 110.1);
    CHECK(offsetof(rknpu_mcdm_status, render_us) == 56 && offsetof(rknpu_mcdm_status, sched_us) == 60);
}

/* ---- the NPU clock (rknpu_clk.h) ----------------------------------------- */

static void test_clk(void)
{
    /* CPLL / 2 with other fields set, as CLKSEL_CON73 reads back */
    unsigned int con73 = (1u << 7) | (1u << 2) | 0x3u, w, div = rknpu_clk_div(con73);

    CHECK(div == 2 && rknpu_clk_idle_div(div) == 8);
    CHECK(rknpu_clk_idle_div(8) == 32 && rknpu_clk_idle_div(32) == 32);
    for (w = 1; w <= 32; w++) {
        unsigned int v = RKNPU_CLK_CON73_DIV(w), now;

        CHECK((v >> 16) == 0x7C && (v & 0xFFFFu & ~0x7Cu) == 0);       /* [6:2] and its mask only */
        now = (con73 & ~(v >> 16)) | (v & (v >> 16));
        CHECK(rknpu_clk_div(now) == w && (now & ~0x7Cu) == (con73 & ~0x7Cu));
    }
    CHECK(RKNPU_CLK_CON74_PVTPLL == 0x00010001u && RKNPU_CLK_CON74_DSU0 == 0x00010000u);

    CHECK(!rknpu_clk_hot(0, 1, 84999) && rknpu_clk_hot(0, 1, 85000));
    CHECK(rknpu_clk_hot(1, 1, 80000) && !rknpu_clk_hot(1, 1, 79999));
    CHECK(rknpu_clk_hot(0, 0, 0) && rknpu_clk_hot(1, 0, 0));           /* no temperature: 750 MHz */
    CHECK(rknpu_clk_ring_hz(1004) == 1004000000u && rknpu_clk_ring_hz(0xFFFFC000u) == 0);
    CHECK(rknpu_clk_ring_hz(0xC000u | 1300u) == 1300000000u);

    CHECK(rknpu_clk_ring_next(12, 1121, 1000) == 13 && rknpu_clk_ring_next(14, 1000, 1000) == 14);
    CHECK(rknpu_clk_ring_next(12, 0, 1000) == 12 && rknpu_clk_ring_next(12, 1121, 0) == 12);
    CHECK(rknpu_clk_ring_next(24, 1121, 1000) == 24);
    CHECK(rknpu_clk_rm_set(0x00000010u, 2) == 0x8u && rknpu_clk_rm_set(0xFFFFFFFFu, 2) == 0xFFFFFFEBu);
}

/* CHARSIU_MCDM_CACHED: the maintenance list, as the transport builds it and
 * the driver takes it, and when a PREP has nothing left to do */
static void test_cached(void)
{
    static unsigned char cmd[4096];
    rknpu_mcdm_job *j = (rknpu_mcdm_job *)cmd;
    rknpu_mcdm_sync_list l, got;
    rknpu_submit_in s;
    unsigned int len, at, i;

    memset(&s, 0, sizeof(s));
    s.core = 1;
    s.task_count = 3;
    for (i = 0; i < 3; i++) {
        s.tasks[i].regcmd = 0x100000u + i * 4096u;
        s.tasks[i].regcmd_count = 100;
    }
    len = rkx_mcdm_pack(j, &s, 7, 0x200000u);
    memset(&l, 0, sizeof(l));
    CHECK(rkx_mcdm_sync_put(j, len, &l) == len && !(j->flags & RKNPU_MCDM_JOB_SYNC));     /* nothing to do */
    CHECK(rkx_mcdm_sync_clean(&l, 0x300000u, 4096));
    CHECK(rkx_mcdm_sync_clean(&l, 0x400000u, 100u << 20));  /* cleans have no size limit */
    CHECK(rkx_mcdm_sync_inval(&l, 0x500000u, 256u << 10));
    CHECK(!rkx_mcdm_sync_clean(&l, 0x600000u, 4096));       /* cleans come first */
    CHECK(rkx_mcdm_sync_inval(&l, 0x500000u, 256u << 10) && l.invals == 1);    /* named twice */
    CHECK(rkx_mcdm_sync_inval(&l, 0x700000u, 256u << 10));  /* exactly the limit */
    CHECK(!rkx_mcdm_sync_inval(&l, 0x800000u, 4096) && l.invals == 2);
    at = len;
    len = rkx_mcdm_sync_put(j, len, &l);
    CHECK(len == at + 8 + 4 * 8 && at == rknpu_mcdm_job_bytes(3));
    CHECK(rknpu_mcdm_job_check(j, len, 1, 3, 1u << 20) == RKNPU_MCDM_JOB_OK);
    /* the driver's reading of it */
    memset(&got, 0, sizeof(got));
    memcpy(&got, cmd + at, len - at);
    CHECK(rknpu_mcdm_sync_ok(&got, len - at) && got.cleans == 2 && got.invals == 2 && got.r[2].npu_address == 0x500000u);
    CHECK(!rknpu_mcdm_sync_ok(&got, len - at - 1) && !rknpu_mcdm_sync_ok(&got, 7) && !rknpu_mcdm_sync_ok(&got, 0));
    got.r[3].size += 1;
    CHECK(!rknpu_mcdm_sync_ok(&got, len - at));             /* over the interrupt's limit */
    got.r[3].size = 0xFFFFFFFFu;
    CHECK(!rknpu_mcdm_sync_ok(&got, len - at));
    got.r[3].size = 0;
    CHECK(!rknpu_mcdm_sync_ok(&got, len - at));
    got = l;
    got.cleans = 0xFFFFFFF0u;
    got.invals = 0x10u;                                     /* a sum that wraps */
    CHECK(!rknpu_mcdm_sync_ok(&got, sizeof(got)));
    got.cleans = 0;
    got.invals = RKNPU_MCDM_INVALS_MAX + 1;
    CHECK(!rknpu_mcdm_sync_ok(&got, sizeof(got)));
    /* the largest list and job fit a command buffer */
    memset(&l, 0, sizeof(l));
    for (i = 0; i < RKNPU_M7_MAX_CLEAN; i++)
        CHECK(rkx_mcdm_sync_clean(&l, 0x1000000u + i * 4096u, 4096));
    CHECK(!rkx_mcdm_sync_clean(&l, 0x2000000u, 4096));
    for (i = 0; i < RKNPU_MCDM_INVALS_MAX; i++)
        CHECK(rkx_mcdm_sync_inval(&l, 0x3000000u + i * 4096u, 4096));
    CHECK(!rkx_mcdm_sync_inval(&l, 0x4000000u, 4096) && rknpu_mcdm_sync_ok(&l, sizeof(l)));
    CHECK(sizeof(rknpu_mcdm_job) + sizeof(l) <= sizeof(cmd));
    /* a range is the caller's only if all of it is in the buffer */
    CHECK(rknpu_mcdm_range_in(0x100000u, 4096, 0x100000u, 4096));
    CHECK(!rknpu_mcdm_range_in(0x100001u, 4096, 0x100000u, 4096) && !rknpu_mcdm_range_in(0xFFFFFu, 1, 0x100000u, 4096));
    CHECK(!rknpu_mcdm_range_in(0xFFFFF000u, 0xFFFFFFFFu, 0xFFFFF000u, 4096));
    /* PREP: free only for the newest job's own outputs, once it ended well */
    CHECK(rkx_mcdm_prepped(9, 9, 9));
    CHECK(!rkx_mcdm_prepped(9, 9, 8));                      /* still running, failed, or no record */
    CHECK(!rkx_mcdm_prepped(9, 10, 10));                    /* a later job may have written it */
    CHECK(!rkx_mcdm_prepped(0, 9, 9) && !rkx_mcdm_prepped(0, 0, 0));    /* never listed */
}

int main(void)
{
    test_clk();
    test_cached();
    test_job();
    test_round();
    test_priv();
    test_status();
    test_heap();
    test_queue();
    test_round_queues();
    test_paging();
    test_temp();
    test_m3();
    if (fails) {
        fprintf(stderr, "mcdmtest: %d failure(s)\n", fails);
        return 1;
    }
    printf("mcdmtest: the M1 job, Render to SubmitCommand, status, WAIT outcome, heaps, the M2 queue, the paging node, the temperature, the clock and M3's queue and stages OK\n");
    return 0;
}
