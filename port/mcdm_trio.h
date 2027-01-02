/*
 * mcdm_trio.h - which SUBMITs of several devices go to rknpumcdm in one
 *               escape (CHARSIU_MCDM_TRIO, IOCTL_RKNPU_MCDM_TRIO)
 *
 * charsiu submits a round core by core, each core a device of its own, then
 * does its own share of the work and waits for the cores one after another.
 * So SUBMITs are kept until the round is whole and then go together. What a
 * round is, is learnt: as many SUBMITs as came between two waits the last
 * time. A wait for a job of the round sends what is kept, so a wrong guess
 * costs one round that starts late or in parts, never a job that does not
 * start. A wait for an older job does not end a round: charsiu's pool may
 * collect one round while the next is submitted.
 *
 * No Windows in here: port/test/mcdmtest.c runs it. Not thread-safe: the
 * transport holds a lock.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef MCDM_TRIO_H
#define MCDM_TRIO_H

#include <stdlib.h>
#include <string.h>

#include "rknpu_mcdm.h"

/* CHARSIU_MCDM_TRIO=1: jobs of at most this many tasks */
#define RKX_TRIO_TASKS      16u

/* CHARSIU_MCDM_TRIO: 0 off, 1 (default) on, N > 1 on for jobs of at most N
 * tasks. Returns the most tasks a job may have, 0 for off. */
static inline unsigned int rkx_trio_tasks_of(const char *v)
{
    long n = v && *v ? atol(v) : 1;

    return n <= 0 ? 0 : n == 1 ? RKX_TRIO_TASKS : n > RKNPU_MAX_TASKS ? RKNPU_MAX_TASKS : (unsigned int)n;
}

struct rkx_trio_round {
    unsigned int n;             /* SUBMITs kept */
    unsigned int cores;         /* theirs, a bit each */
    unsigned int want;          /* how many make a round; 0 is not known yet */
    unsigned int since;         /* SUBMITs of this round, sent ones too */
    unsigned int no;            /* the round being made: a job has the number it was kept with, plus one */
    unsigned int parts;         /* times some of it was sent */
};

/* Before a SUBMIT for `core` is kept: 1 if what is kept has to go first. */
static inline int rkx_trio_first(const struct rkx_trio_round *r, unsigned int core)
{
    return r->n == RKNPU_MCDM_TRIO_JOBS || (r->cores >> core & 1u);
}

/* It is kept: 1 if the round is whole and goes now. */
static inline int rkx_trio_keep(struct rkx_trio_round *r, unsigned int core)
{
    r->n++;
    r->since++;
    r->cores |= 1u << core;
    return r->n >= (r->want ? r->want : RKNPU_MCDM_TRIO_JOBS);
}

static inline void rkx_trio_sent(struct rkx_trio_round *r)
{
    r->parts++;
    r->n = 0;
    r->cores = 0;
}

/* Does a wait for a job kept in round `no` end the round being made? */
static inline int rkx_trio_ends(const struct rkx_trio_round *r, unsigned int no)
{
    return r->since != 0 && no == r->no + 1;
}

/* It does, and what was kept has gone. */
static inline void rkx_trio_waited(struct rkx_trio_round *r)
{
    if (r->since)
        r->want = r->since < RKNPU_MCDM_TRIO_JOBS ? r->since : RKNPU_MCDM_TRIO_JOBS;
    r->since = 0;
    r->parts = 0;
    r->no = (r->no + 1) & 0x7FFFFFFFu;
}

/*
 * The escape's input, built in `buf` (RKX_TRIO_IN_MAX bytes, a multiple of 8
 * aligned): rkx_trio_begin, then one rkx_trio_put a job, whose command the
 * caller has written at rkx_trio_at().
 */
#define RKX_TRIO_IN_MAX     (sizeof(rknpu_mcdm_trio_in) + \
                             RKNPU_MCDM_TRIO_JOBS * (sizeof(rknpu_mcdm_job) + sizeof(rknpu_mcdm_sync_list)))

static inline unsigned int rkx_trio_begin(rknpu_mcdm_trio_in *in)
{
    memset(in, 0, sizeof(*in));
    in->version = RKNPU_MCDM_TRIO_VERSION;
    return (unsigned int)sizeof(*in);
}

/* The job of `len` bytes at `at` is device's: where the next one goes, and
 * after the last one the input's length. */
static inline unsigned int rkx_trio_put(rknpu_mcdm_trio_in *in, unsigned int at, unsigned int len, unsigned int device)
{
    rknpu_mcdm_trio_ent *e = &in->job[in->count++];

    e->device = device;
    e->off = at;
    e->len = len;
    return at + ((len + 7u) & ~7u);
}

#endif /* MCDM_TRIO_H */
