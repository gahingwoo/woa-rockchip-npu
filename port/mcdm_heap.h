/*
 * mcdm_heap.h - charsiu's buffers carved out of rknpumcdm heaps (M1)
 *
 * On the Render path (include/rknpu_mcdm.h) a buffer is not a CREATE_BO of
 * the driver's but a piece of a heap: a VidMm allocation the driver maps
 * into the NPU at a fixed address. One allocation per buffer would put
 * every buffer in every D3DKMTRender's allocation list (charsiu makes about
 * 1600 for Llama-3.2-1B), so buffers share heaps and a render names only
 * the heaps: a first heap of MCDM_HEAP_FIRST, then MCDM_HEAP_CHUNK each,
 * and a buffer larger than that gets a heap of its own size.
 *
 * Pages, first fit, free ranges kept sorted and merged. No Windows in here:
 * the heap itself comes from a callback (xport_d3dkmt.c makes the
 * allocation; port/test/mcdmtest.c a calloc), so the host test runs it.
 * Not thread-safe: the transport holds its lock.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef MCDM_HEAP_H
#define MCDM_HEAP_H

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define MCDM_PAGE           4096u
#define MCDM_HEAP_FIRST     (16ull << 20)
#define MCDM_HEAP_CHUNK     (64ull << 20)
#define MCDM_HEAPS_MAX      96u
#define MCDM_BO_HANDLE_BASE 0x40000000u    /* never a CREATE_BO handle of rknpu.sys (small numbers) */

struct mcdm_range {
    unsigned long long off, len;
};

struct mcdm_chunk {
    unsigned long long size;
    unsigned int npu;               /* NPU address of byte 0 */
    unsigned char *cpu;             /* the caller's mapping */
    unsigned int alloc;             /* the D3DKMT allocation handle (0 on the host) */
    int own;                        /* made for one buffer: given back when it is freed */
    unsigned long long used;
    struct mcdm_range *free;        /* sorted by off, never adjacent */
    unsigned int nfree, cap;
};

struct mcdm_bo {
    unsigned int chunk;             /* index into heaps[]; ~0u: free slot */
    unsigned long long off, size;
    unsigned long long inval_seq;   /* cached heaps: the job that invalidates it when it ends, or 0 */
};

/* Makes one heap of `size` bytes: fills npu, cpu, alloc. 0 or a negative errno. */
typedef int (*mcdm_grow_fn)(void *ctx, unsigned long long size, struct mcdm_chunk *out);
/* Gives a heap back (the allocation is destroyed). */
typedef void (*mcdm_drop_fn)(void *ctx, struct mcdm_chunk *c);

struct mcdm_heap {
    struct mcdm_chunk heaps[MCDM_HEAPS_MAX];
    unsigned int nheaps;            /* slots used; a dropped one has size 0 */
    unsigned long long total, limit;
    struct mcdm_bo *bos;
    unsigned int nbos, bocap;
    mcdm_grow_fn grow;
    mcdm_drop_fn drop;
    void *ctx;
};

static inline unsigned long long mcdm_round(unsigned long long v, unsigned long long a)
{
    return (v + a - 1) / a * a;
}

static inline void mcdm_heap_init(struct mcdm_heap *h, unsigned long long limit, mcdm_grow_fn grow,
                                  mcdm_drop_fn drop, void *ctx)
{
    memset(h, 0, sizeof(*h));
    h->limit = limit;
    h->grow = grow;
    h->drop = drop;
    h->ctx = ctx;
}

/* Take [off, off + len) from the free ranges of c (which contain it). */
static inline void mcdm_take(struct mcdm_chunk *c, unsigned int i, unsigned long long len)
{
    struct mcdm_range *r = &c->free[i];

    r->off += len;
    r->len -= len;
    if (r->len == 0) {
        memmove(r, r + 1, (c->nfree - i - 1) * sizeof(*r));
        c->nfree--;
    }
    c->used += len;
}

/* Give [off, off + len) back to c, merged with its neighbours. 0, or -ENOMEM. */
static inline int mcdm_give(struct mcdm_chunk *c, unsigned long long off, unsigned long long len)
{
    unsigned int i = 0;

    while (i < c->nfree && c->free[i].off < off)
        i++;
    if (i > 0 && c->free[i - 1].off + c->free[i - 1].len == off) {
        c->free[i - 1].len += len;
        if (i < c->nfree && off + len == c->free[i].off) {
            c->free[i - 1].len += c->free[i].len;
            memmove(&c->free[i], &c->free[i + 1], (c->nfree - i - 1) * sizeof(c->free[0]));
            c->nfree--;
        }
    } else if (i < c->nfree && off + len == c->free[i].off) {
        c->free[i].off = off;
        c->free[i].len += len;
    } else {
        if (c->nfree == c->cap) {
            unsigned int cap = c->cap ? c->cap * 2 : 16;
            struct mcdm_range *n = (struct mcdm_range *)realloc(c->free, cap * sizeof(*n));

            if (!n)
                return -ENOMEM;
            c->free = n;
            c->cap = cap;
        }
        memmove(&c->free[i + 1], &c->free[i], (c->nfree - i) * sizeof(c->free[0]));
        c->free[i].off = off;
        c->free[i].len = len;
        c->nfree++;
    }
    c->used -= len;
    return 0;
}

/* A new heap of at least `need` bytes in a free slot; its index, or a negative errno. */
static inline int mcdm_add(struct mcdm_heap *h, unsigned long long need, int own)
{
    unsigned long long size;
    unsigned int i;
    struct mcdm_chunk *c;
    int r;

    for (i = 0; i < h->nheaps && h->heaps[i].size; i++)
        ;
    if (i == MCDM_HEAPS_MAX)
        return -ENOSPC;
    size = own ? mcdm_round(need, 65536) :
           (h->total == 0 ? MCDM_HEAP_FIRST : MCDM_HEAP_CHUNK);
    if (size < need)
        size = mcdm_round(need, 65536);
    if (h->limit && h->total + size > h->limit) {
        if (!own && h->total + mcdm_round(need, 65536) <= h->limit)
            size = mcdm_round(need, 65536);     /* what is left, for this buffer */
        else
            return -ENOSPC;
    }
    c = &h->heaps[i];
    memset(c, 0, sizeof(*c));
    r = h->grow(h->ctx, size, c);
    if (r)
        return r;
    c->size = size;
    c->own = own;
    c->used = size;
    if (mcdm_give(c, 0, size)) {
        h->drop(h->ctx, c);
        memset(c, 0, sizeof(*c));
        return -ENOMEM;
    }
    if (i == h->nheaps)
        h->nheaps++;
    h->total += size;
    return (int)i;
}

/* A free BO slot's index, or -ENOMEM. */
static inline int mcdm_bo_slot(struct mcdm_heap *h)
{
    unsigned int i;

    for (i = 0; i < h->nbos; i++)
        if (h->bos[i].chunk == ~0u)
            return (int)i;
    if (h->nbos == h->bocap) {
        unsigned int cap = h->bocap ? h->bocap * 2 : 256;
        struct mcdm_bo *n = (struct mcdm_bo *)realloc(h->bos, cap * sizeof(*n));

        if (!n)
            return -ENOMEM;
        h->bos = n;
        h->bocap = cap;
    }
    h->bos[h->nbos].chunk = ~0u;
    return (int)h->nbos++;
}

/*
 * A buffer of `size` bytes (rounded up to pages). *handle is
 * MCDM_BO_HANDLE_BASE + its slot. 0, or a negative errno.
 */
static inline int mcdm_alloc(struct mcdm_heap *h, unsigned long long size, unsigned int *handle)
{
    unsigned long long len = mcdm_round(size ? size : 1, MCDM_PAGE);
    unsigned int i, j;
    int slot, c = -1;

    slot = mcdm_bo_slot(h);
    if (slot < 0)
        return slot;
    for (i = 0; i < h->nheaps && c < 0; i++) {
        struct mcdm_chunk *ch = &h->heaps[i];

        if (!ch->size || ch->own)
            continue;
        for (j = 0; j < ch->nfree; j++)
            if (ch->free[j].len >= len) {
                c = (int)i;
                break;
            }
    }
    if (c < 0) {
        c = mcdm_add(h, len, len > MCDM_HEAP_CHUNK);
        if (c < 0)
            return c;
    }
    {
        struct mcdm_chunk *ch = &h->heaps[c];

        for (j = 0; j < ch->nfree && ch->free[j].len < len; j++)
            ;
        h->bos[slot].chunk = (unsigned int)c;
        h->bos[slot].off = ch->free[j].off;
        h->bos[slot].size = len;
        h->bos[slot].inval_seq = 0;
        mcdm_take(ch, j, len);
    }
    *handle = MCDM_BO_HANDLE_BASE + (unsigned int)slot;
    return 0;
}

/* The live buffer of a handle, or NULL. */
static inline struct mcdm_bo *mcdm_find(struct mcdm_heap *h, unsigned int handle)
{
    unsigned int i = handle - MCDM_BO_HANDLE_BASE;

    if (handle < MCDM_BO_HANDLE_BASE || i >= h->nbos || h->bos[i].chunk == ~0u)
        return NULL;
    return &h->bos[i];
}

/* Free a buffer; a heap made for it alone goes too. 0, or -ENOENT. */
static inline int mcdm_free(struct mcdm_heap *h, unsigned int handle)
{
    struct mcdm_bo *b = mcdm_find(h, handle);
    struct mcdm_chunk *c;

    if (!b)
        return -ENOENT;
    c = &h->heaps[b->chunk];
    if (c->own) {
        h->total -= c->size;
        h->drop(h->ctx, c);
        free(c->free);
        memset(c, 0, sizeof(*c));
    } else if (mcdm_give(c, b->off, b->size)) {
        return -ENOMEM;     /* the range stays used: a leak, never a double use */
    }
    b->chunk = ~0u;
    return 0;
}

/* Every heap goes (the device is closing). */
static inline void mcdm_heap_fini(struct mcdm_heap *h)
{
    unsigned int i;

    for (i = 0; i < h->nheaps; i++)
        if (h->heaps[i].size) {
            h->drop(h->ctx, &h->heaps[i]);
            free(h->heaps[i].free);
        }
    free(h->bos);
    memset(h->heaps, 0, sizeof(h->heaps));
    h->nheaps = 0;
    h->bos = NULL;
    h->nbos = h->bocap = 0;
    h->total = 0;
}

/* The heaps alive, as D3DKMT handles, for a render's allocation list; how many. */
static inline unsigned int mcdm_heap_list(const struct mcdm_heap *h, unsigned int *out, unsigned int max)
{
    unsigned int i, n = 0;

    for (i = 0; i < h->nheaps && n < max; i++)
        if (h->heaps[i].size)
            out[n++] = h->heaps[i].alloc;
    return n;
}

/*
 * The job status ring: RKNPU_MCDM_STATUS_SLOTS records of 64 bytes in the
 * first page of the first heap, which mcdm_alloc hands out first. A job's
 * record is slot seq % slots; a device has at most a few jobs in flight
 * (device_rknpu.c waits for each before the next SUBMIT on it, the async
 * thread adds one), far below the ring.
 */
#define MCDM_STATUS_SLOTS   64u

static inline unsigned int mcdm_status_slot(unsigned long long seq)
{
    return (unsigned int)(seq % MCDM_STATUS_SLOTS);
}

#endif /* MCDM_HEAP_H */
