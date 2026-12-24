/*
 * r88gen - the RK3588 register rules, from charsiu's RK3588 emitter
 *
 *   r88gen regs     print include/rknpu_regcmd_allow_rk3588.h: every
 *                   (block, register) rk3588_emit_matmul() writes outside
 *                   the PC block over the grid below, and the registers
 *                   that hold an NPU address
 *   r88gen check    over the same grid: every entry is on the list, the
 *                   entries that move with a buffer are exactly the listed
 *                   address registers, every PC-block entry is the tail
 *                   rknpu_regcmd.h allows, and every stream passes
 *                   rknpu_rc_check_stream_rules() with the RK3588 rules as
 *                   SUBMIT runs it (and fails it once a buffer is moved
 *                   outside the caller's buffers)
 *
 * The grid covers what charsiu's RK3588 backend (src/npu3588.c) and its
 * board tools (tools/rk3588_gemm_test.c) ask the emitter for: Mesa's int8
 * control, the int32 accumulator with and without input slack, streamed
 * weights, data and weight reuse, int4 with int16 and int32 out, int4 as a
 * model's rounds run it (slack, streamed, reuse), and fp16.
 * A shape the emitter refuses (it returns 0) is skipped.
 *
 * Addresses are found, not assumed, as m3gen does for the RK3576: each of
 * the four buffers is moved on its own and the entries whose value moves by
 * the same amount are that buffer's.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "charsiu_rk3588.h"
#include "rknpu_regcmd.h"

#ifndef CHARSIU_COMMIT
#define CHARSIU_COMMIT "unknown"
#endif

#define MAXW    8192
#define MAXKEY  1024
#define NBUF    4
#define DELTA   0x00100000u

static const unsigned int bases[NBUF] = { 0x01000000u, 0x02000000u, 0x03000000u, 0x04000000u };

static void set_addr(struct rk3588_mm *mm, const unsigned int b[NBUF])
{
    mm->input_addr = b[0];
    mm->weight_addr = b[1];
    mm->bias_addr = b[2];
    mm->output_addr = b[3];
}

/* the grid: one mode a call, shapes from small to the widest the emitter takes */
static const unsigned int g_w[] = { 1, 4, 8, 16, 64 };
static const unsigned int g_h[] = { 1, 4, 16 };
static const unsigned int g_k[] = { 32, 64, 128, 256, 512, 1024 };
static const unsigned int g_n[] = { 32, 64, 128, 256, 1024 };
#define NA(a) (sizeof(a) / sizeof((a)[0]))

enum { M_CTRL, M_I32, M_I32S, M_STREAM, M_REUSE, M_W4, M_W4O32, M_F16, M_W4S, M_W4R, M_NMODES };
static const char *const mode_name[M_NMODES] = {
    "int8 control", "int32", "int32 slack", "int32 streamed", "int32 reuse", "int4", "int4 int32 out", "fp16",
    "int4 streamed", "int4 streamed reuse",
};

/* the n-th job of the grid into *mm; 0 past the end */
static int grid(unsigned int at, struct rk3588_mm *mm, unsigned int *mode)
{
    unsigned int per = NA(g_w) * NA(g_h) * NA(g_k) * NA(g_n), i = at % per, m = at / per;

    if (m >= M_NMODES)
        return 0;
    memset(mm, 0, sizeof(*mm));
    mm->w = g_w[i % NA(g_w)];
    i /= NA(g_w);
    mm->h = g_h[i % NA(g_h)];
    i /= NA(g_h);
    mm->k = g_k[i % NA(g_k)];
    i /= NA(g_k);
    mm->n = g_n[i % NA(g_n)];
    mm->input_zp = 128;
    mm->weight_zp = 128;
    mm->output_zp = 0;
    mm->input_scale = mm->weight_scale = mm->output_scale = 1.0f;
    switch (m) {
    case M_CTRL:    break;
    case M_I32:     mm->out_i32 = 1; break;
    case M_I32S:    mm->out_i32 = 1; mm->in_slack = 1; break;
    case M_STREAM:  mm->out_i32 = 1; mm->in_slack = 1; mm->stream = 1; break;
    case M_REUSE:   mm->out_i32 = 1; mm->in_slack = 1; mm->data_reuse = 1; mm->weight_reuse = 1; break;
    case M_W4:      mm->out_i32 = 1; mm->w4 = 1; break;
    case M_W4O32:   mm->out_i32 = 1; mm->w4 = 1; mm->w4_out32 = 1; break;
    case M_F16:     mm->f16 = 1; break;
    /* int4 as the backend asks for it in a model (npu3588.c: slack and
     * stream with every int4 round, the reuse bits on a task after the first) */
    case M_W4S:     mm->out_i32 = 1; mm->in_slack = 1; mm->stream = 1; mm->w4 = 1; break;
    case M_W4R:     mm->out_i32 = 1; mm->in_slack = 1; mm->stream = 1; mm->w4 = 1;
                    mm->data_reuse = 1; mm->weight_reuse = 1; break;
    }
    *mode = m;
    return 1;
}

static uint64_t g_e0[MAXW], g_e1[MAXW];

static size_t emit(const struct rk3588_mm *in, const unsigned int b[NBUF], uint64_t *out)
{
    struct rk3588_mm mm = *in;

    set_addr(&mm, b);
    return rk3588_emit_matmul(&mm, out, MAXW);
}

static int key_cmp(const void *a, const void *b)
{
    unsigned int x = *(const unsigned int *)a, y = *(const unsigned int *)b;

    return x < y ? -1 : x > y;
}

static void add(unsigned int *set, unsigned int *n, unsigned int v)
{
    unsigned int i;

    for (i = 0; i < *n; i++)
        if (set[i] == v)
            return;
    if (*n < MAXKEY)
        set[(*n)++] = v;
}

/*
 * The grid's keys and address registers. Returns jobs emitted, -1 on an
 * entry that moves by something other than the buffer's move.
 */
static int collect(unsigned int *keys, unsigned int *nkeys, unsigned int *addr, unsigned int *naddr,
                   unsigned int per_mode[M_NMODES])
{
    struct rk3588_mm mm;
    unsigned int at, mode, jobs = 0;

    *nkeys = *naddr = 0;
    memset(per_mode, 0, M_NMODES * sizeof(per_mode[0]));
    for (at = 0; grid(at, &mm, &mode); at++) {
        size_t n0 = emit(&mm, bases, g_e0), i;
        unsigned int b;

        if (!n0)
            continue;
        jobs++;
        per_mode[mode]++;
        for (i = 0; i < n0; i++)
            if (g_e0[i] && !rknpu_rc_is_pc_reg(RKNPU_RC_REG(g_e0[i])))
                add(keys, nkeys, RKNPU_RC_TARGET(g_e0[i]) << 16 | RKNPU_RC_REG(g_e0[i]));
        for (b = 0; b < NBUF; b++) {
            unsigned int moved[NBUF];
            size_t n1;

            memcpy(moved, bases, sizeof(moved));
            moved[b] += DELTA;
            n1 = emit(&mm, moved, g_e1);
            if (n1 != n0) {
                fprintf(stderr, "r88gen: %s w%u h%u k%u n%u: moving buffer %u changes the length\n",
                        mode_name[mode], mm.w, mm.h, mm.k, mm.n, b);
                return -1;
            }
            for (i = 0; i < n0; i++) {
                if (g_e0[i] == g_e1[i])
                    continue;
                if (RKNPU_RC_REG(g_e0[i]) != RKNPU_RC_REG(g_e1[i]) ||
                    RKNPU_RC_VALUE(g_e1[i]) - RKNPU_RC_VALUE(g_e0[i]) != DELTA) {
                    fprintf(stderr, "r88gen: %s w%u h%u k%u n%u: entry %zu (reg 0x%04x) moves with "
                            "buffer %u by something other than the buffer\n",
                            mode_name[mode], mm.w, mm.h, mm.k, mm.n, i, RKNPU_RC_REG(g_e0[i]), b);
                    return -1;
                }
                add(addr, naddr, RKNPU_RC_REG(g_e0[i]));
            }
        }
    }
    qsort(keys, *nkeys, sizeof(keys[0]), key_cmp);
    qsort(addr, *naddr, sizeof(addr[0]), key_cmp);
    return (int)jobs;
}

static int cmd_regs(void)
{
    unsigned int keys[MAXKEY], addr[MAXKEY], nk, na, pm[M_NMODES], i;
    int jobs = collect(keys, &nk, addr, &na, pm);

    if (jobs <= 0)
        return 1;
    printf("/*\n * rknpu_regcmd_allow_rk3588.h - GENERATED by tools/m3gen (`r88gen regs`); do not edit.\n *\n"
           " * Every (block, register) outside the PC block that charsiu's RK3588 emitter\n"
           " * (rk3588_emit_matmul, src/job_rk3588.c) writes, from charsiu %s\n"
           " * (external/charsiu, GPL-2.0), over the %d jobs of r88gen's grid, and the\n"
           " * registers whose value moves with a buffer (the address registers).\n"
           " * Each list entry is the block (RKNPU_RC_TARGET) << 16 | the register\n"
           " * offset. SUBMIT on an RK3588 refuses any other register (rknpu_regcmd.h).\n"
           " * Sorted. SPDX-License-Identifier: GPL-2.0-only\n */\n\n",
           CHARSIU_COMMIT, jobs);
    printf("#ifndef RKNPU_REGCMD_ALLOW_RK3588_H\n#define RKNPU_REGCMD_ALLOW_RK3588_H\n\n");
    printf("#define RKNPU_RC88_NALLOWED %u\n\nstatic const unsigned int rknpu_rc88_allowed[RKNPU_RC88_NALLOWED] = {", nk);
    for (i = 0; i < nk; i++)
        printf("%s0x%08xu,", i % 6 ? " " : "\n    ", keys[i]);
    printf("\n};\n\n#define RKNPU_RC88_NADDR %u\n\nstatic const unsigned int rknpu_rc88_addr[RKNPU_RC88_NADDR] = {", na);
    for (i = 0; i < na; i++)
        printf("%s0x%04xu,", i % 6 ? " " : "\n    ", addr[i]);
    printf("\n};\n\n#endif /* RKNPU_REGCMD_ALLOW_RK3588_H */\n");
    return 0;
}

#ifndef RKNPU_RC_NO_ALLOWLIST_RK3588
/* in_bo for the check: the four buffers, each 16 MiB from its base */
static unsigned int g_cur[NBUF];

static int in_bo(void *ctx, unsigned int a)
{
    unsigned int b;

    (void)ctx;
    for (b = 0; b < NBUF; b++)
        if (a >= g_cur[b] && a - g_cur[b] < (16u << 20))
            return 1;
    return 0;
}

static int cmd_check(void)
{
    unsigned int keys[MAXKEY], addr[MAXKEY], nk, na, pm[M_NMODES], i, at, mode, tails = 0;
    struct rk3588_mm mm;
    int jobs = collect(keys, &nk, addr, &na, pm);

    if (jobs <= 0)
        return 1;
    if (nk != RKNPU_RC88_NALLOWED || memcmp(keys, rknpu_rc88_allowed, nk * sizeof(keys[0])) ||
        na != RKNPU_RC88_NADDR || memcmp(addr, rknpu_rc88_addr, na * sizeof(addr[0]))) {
        fprintf(stderr, "r88gen: charsiu writes %u registers (%u address), the header lists %u (%u): "
                "run make -C tools/m3gen regs88\n", nk, na, RKNPU_RC88_NALLOWED, RKNPU_RC88_NADDR);
        return 1;
    }
    for (at = 0; grid(at, &mm, &mode); at++) {
        size_t n0 = emit(&mm, bases, g_e0), j;
        unsigned int bad = 0, why, b;

        if (!n0)
            continue;
        for (j = 0; j < n0; j++)
            if (g_e0[j] && rknpu_rc_is_pc_reg(RKNPU_RC_REG(g_e0[j]))) {
                if (!rknpu_rc_rk3588_tail_ok(g_e0[j])) {
                    fprintf(stderr, "r88gen: %s w%u h%u k%u n%u: PC entry %zu 0x%016llx is not the tail\n",
                            mode_name[mode], mm.w, mm.h, mm.k, mm.n, j, (unsigned long long)g_e0[j]);
                    return 1;
                }
                tails++;
            }
        memcpy(g_cur, bases, sizeof(g_cur));
        why = (unsigned)rknpu_rc_check_stream_rules(&rknpu_rc_rules_rk3588, (const unsigned long long *)g_e0,
                                                    (unsigned)n0, 0, in_bo, NULL, &bad, NULL);
        if (why != RKNPU_RC_OK) {
            fprintf(stderr, "r88gen: %s w%u h%u k%u n%u: SUBMIT would refuse entry %u: %s\n",
                    mode_name[mode], mm.w, mm.h, mm.k, mm.n, bad, rknpu_rc_why((int)why));
            return 1;
        }
        /* and the check must catch a buffer that is not the caller's */
        for (b = 0; b < NBUF; b++) {
            unsigned int moved[NBUF];
            size_t n1;
            int used = 0;

            memcpy(moved, bases, sizeof(moved));
            moved[b] = 0x40000000u;
            n1 = emit(&mm, moved, g_e1);
            for (j = 0; j < n1; j++)
                if (g_e1[j] != g_e0[j])
                    used = 1;
            if (!used)
                continue;       /* this program does not read that buffer */
            why = (unsigned)rknpu_rc_check_stream_rules(&rknpu_rc_rules_rk3588, (const unsigned long long *)g_e1,
                                                        (unsigned)n1, 0, in_bo, NULL, &bad, NULL);
            if (why != RKNPU_RC_BAD_ADDR) {
                fprintf(stderr, "r88gen: %s w%u h%u k%u n%u: buffer %u outside the caller's buffers passed\n",
                        mode_name[mode], mm.w, mm.h, mm.k, mm.n, b);
                return 1;
            }
        }
    }
    printf("r88gen grid: %d jobs (", jobs);
    for (i = 0; i < M_NMODES; i++)
        printf("%s%s %u", i ? ", " : "", mode_name[i], pm[i]);
    printf("), %u registers, %u address registers, %u tail entries, all on the rules\n", nk, na, tails);
    printf("R88GEN CHECK OK\n");
    return 0;
}
#endif

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "regs"))
        return cmd_regs();
#ifndef RKNPU_RC_NO_ALLOWLIST_RK3588
    if (argc == 2 && !strcmp(argv[1], "check"))
        return cmd_check();
#endif
    fprintf(stderr, "usage: r88gen regs | check\n");
    return 2;
}
