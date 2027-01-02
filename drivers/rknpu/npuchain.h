/*
 * npuchain.h - RK3588: several tasks of a job from one start, with one
 *              interrupt (rknpumcdm.sys, RKNPU_MCDM_JOB_CHAIN)
 *
 * A task's stream ends in four commands (include/rknpu_regcmd.h, charsiu's
 * and Mesa's tail):
 *
 *   n-4   0                                 no next task
 *   n-3   PC_REGISTER_AMOUNTS (0x14) = 0
 *   n-2   0x0041000000000000
 *   n-1   PC_OPERATION_ENABLE broadcast
 *
 * In a chain every stream but the last says where the next one is instead:
 * n-4 writes its address to PC_BASE_ADDRESS (0x10), n-3 its length, in pairs
 * of commands less one, to PC_REGISTER_AMOUNTS, and the first start has the
 * number of tasks in PC_TASK_CON.
 *
 * User mode may not write either register: SUBMIT and MCDM refuse such a
 * stream, with the links here or without. The driver writes them itself, into
 * its own copy, after the check has passed, and the NPU runs that copy, which
 * no process has mapped. A stream whose tail is not exactly the one above is
 * not touched, and its job runs task by task.
 *
 * Seen on the chip (Linux, TaishanPi 4M, 2027-01-02): chains of 2 and of 4,
 * each with one interrupt and PC_TASK_STATUS 0xf000 at it. Longer ones and a
 * failure inside a chain are not.
 *
 * Plain C, no WDK: the host tests run it too.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef NPUCHAIN_H
#define NPUCHAIN_H

#include "rknpu_regcmd.h"

#define NPU_CHAIN_BASE          0x0010u     /* PC_BASE_ADDRESS */
#define NPU_CHAIN_AMOUNTS       0x0014u     /* PC_REGISTER_AMOUNTS */
#define NPU_CHAIN_STATUS_DONE   0xF000u     /* PC_TASK_STATUS at the one interrupt */

/* A checked stream of n commands: 1 if its last four are the tail above, and
 * it writes the PC block nowhere else. */
static __inline int npu_chain_tail_ok(const unsigned long long *e, unsigned int n)
{
    unsigned int i;

    if (n < 5 || e[n - 4] != 0 || e[n - 3] != RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, NPU_CHAIN_AMOUNTS, 0) ||
        e[n - 2] != RKNPU_RC_TAIL_0041 || RKNPU_RC_TARGET(e[n - 1]) != RKNPU_RC_PC_BCAST ||
        RKNPU_RC_REG(e[n - 1]) != 0x0008u || !(RKNPU_RC_VALUE(e[n - 1]) & 1u))
        return 0;
    for (i = 0; i < n - 4; i++)
        if (e[i] != 0 && rknpu_rc_is_pc_reg(RKNPU_RC_REG(e[i])))
            return 0;
    return (n & 1) == 0 || e[n] == 0;       /* the PC fetches pairs */
}

/* The link from a stream of n commands (npu_chain_tail_ok) to the next. */
static __inline void npu_chain_link(unsigned long long *e, unsigned int n, unsigned int next, unsigned int next_n)
{
    e[n - 4] = RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, NPU_CHAIN_BASE, next);
    e[n - 3] = RKNPU_RC_ENTRY(RKNPU_RC_PC_TARGET, NPU_CHAIN_AMOUNTS, (next_n + 1) / 2 - 1);
}

/* Is task t linked to the next, in a job of count tasks in chains of cap? */
static __inline int npu_chain_goes_on(unsigned int t, unsigned int count, unsigned int cap)
{
    return cap > 1 && t + 1 < count && (t + 1) % cap != 0;
}

/* The tasks that the start of task t starts. */
static __inline unsigned int npu_chain_len(unsigned int t, unsigned int count, unsigned int cap)
{
    unsigned int n = cap > 1 ? cap - t % cap : 1;

    return n < count - t ? n : count - t;
}

#endif /* NPUCHAIN_H */
