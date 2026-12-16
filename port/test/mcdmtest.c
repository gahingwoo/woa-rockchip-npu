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
    bad = j; bad.flags = 1;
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

int main(void)
{
    test_job();
    test_priv();
    test_status();
    test_heap();
    if (fails) {
        fprintf(stderr, "mcdmtest: %d failure(s)\n", fails);
        return 1;
    }
    printf("mcdmtest: the M1 job, Render to SubmitCommand, status, WAIT outcome and heaps OK\n");
    return 0;
}
