/*
 * npudom.h - one IOMMU directory per user process: what goes into the tables
 *            and into the IOMMU's registers
 *
 * Plain C, no WDK: iommu.c runs it on the hardware, port/test/domtest.c and
 * the simulated RK3588 (port/test/xport_fake.c) on a model of it
 * (port/test/simmmu.h), so what the host test proves is what the driver does.
 *
 * WHY. The stream check (include/rknpu_regcmd.h) looks at the addresses in a
 * stream, not at its sizes and strides. With one directory for the device a
 * job with a wrong stride walks out of its own buffer, over the guard page
 * and into another process's. With a directory per process nothing of
 * another process is there to walk into: the IOMMU raises a page fault and
 * the job ends as RKNPU_JOB_MMU_FAULT.
 *
 * HOW. NPU addresses are still handed out once for the whole device, so an
 * address names the same buffer everywhere; only the directory of the
 * process that made the buffer has it. A core walks one directory at a time.
 * Before a job of another process starts, the core is switched, with the
 * sequence mainline's lima driver uses on the Mali MMU this IOMMU descends
 * from (lima_mmu_switch_vm, drivers/gpu/drm/lima/lima_mmu.c): stall, the new
 * directory, the whole TLB zapped, unstall. For each IOMMU instance that is
 * NPUD_SWITCH_WRITES register writes; a job of the process whose directory
 * is already there costs none.
 *
 * THE TLB. It holds no process tag. A line that survived the switch would
 * reach the old process's pages, so every switch zaps, and nothing starts if
 * the switch did not go through. Unmapping zaps the lines on every core
 * whose paging is on, whichever directory it walks: harmless on the others,
 * and no race with a switch on another processor.
 *
 * WHERE. The core has no job when it is switched, so the stall is answered
 * at once and the polls below are short: the switch runs in rknpumcdm's
 * interrupt path, where the next queued job is started. Allowed there:
 * register access and a bounded busy wait. Not allowed: a wait, an
 * allocation, the FORCE_RESET sequence of a full enable (iommu.c MmuEnable,
 * up to milliseconds) and the _DSM. If the switch fails, the caller does not
 * start the job and leaves the core to a reset at PASSIVE_LEVEL.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef NPUDOM_H
#define NPUDOM_H

/* IOMMU (rockchip-iommu.c) */
#define RK_MMU_DTE_ADDR         0x00u
#define RK_MMU_STATUS           0x04u
#define RK_MMU_COMMAND          0x08u   /* M6 */
#define RK_MMU_PAGE_FAULT_ADDR  0x0Cu
#define RK_MMU_ZAP_ONE_LINE     0x10u   /* M6 */
#define RK_MMU_INT_RAWSTAT      0x14u
#define RK_MMU_INT_CLEAR        0x18u
#define RK_MMU_INT_MASK         0x1Cu
#define RK_MMU_INT_STATUS       0x20u
#define RK_MMU_AUTO_GATING      0x24u   /* M6 */

/* M6: RK_MMU_STATUS bits, RK_MMU_COMMAND values, interrupt bits */
#define RK_MMU_STATUS_PAGING    0x00000001u
#define RK_MMU_ST_PAGE_FAULT_ACTIVE 0x00000002u
#define RK_MMU_ST_STALL_ACTIVE  0x00000004u
#define RK_MMU_CMD_ENABLE_PAGING    0u
#define RK_MMU_CMD_DISABLE_PAGING   1u
#define RK_MMU_CMD_ENABLE_STALL     2u
#define RK_MMU_CMD_DISABLE_STALL    3u
#define RK_MMU_CMD_ZAP_CACHE        4u
#define RK_MMU_CMD_PAGE_FAULT_DONE  5u
#define RK_MMU_CMD_FORCE_RESET      6u
#define RK_MMU_IRQ_PAGE_FAULT   0x01u
#define RK_MMU_IRQ_BUS_ERROR    0x02u
#define RK_MMU_IRQ_MASK         (RK_MMU_IRQ_PAGE_FAULT | RK_MMU_IRQ_BUS_ERROR)
#define RK_MMU_DISABLE_FETCH_DTE_TIME_LIMIT 0x80000000u   /* AUTO_GATING bit 31 */

/* ---- the tables: 1024 directory entries of 4 MiB, 1024 pages of 4 KiB ---- */

#define NPUD_PTE_VALID          0x1u
#define NPUD_PTE_READ           0x2u
#define NPUD_PTE_WRITE          0x4u

/* rk_mk_dte_v2(): 31:12 address 31:12, 11:8 address 35:32, 7:4 address 39:36, 0 valid */
static __inline unsigned int npud_dte(unsigned long long pa)
{
    unsigned long long v = (pa & 0xFFFFF000ull) | ((pa & 0xF00000000ull) >> 24) | ((pa & 0xF000000000ull) >> 32);

    return (unsigned int)(v & 0xFFFFFFF0ull) | NPUD_PTE_VALID;
}

/* rk_mk_pte_v2(): the same address encoding, bit 1 readable, bit 2 writable */
static __inline unsigned int npud_pte(unsigned long long pa, int writable)
{
    return npud_dte(pa) | NPUD_PTE_READ | (writable ? NPUD_PTE_WRITE : 0u);
}

/* the address in either */
static __inline unsigned long long npud_entry_pa(unsigned int e)
{
    return (e & 0xFFFFF000ull) | ((unsigned long long)(e & 0xF00u) << 24) | ((unsigned long long)(e & 0xF0u) << 32);
}

/* ---- the switch --------------------------------------------------------- */

/* The registers of one core's IOMMU instances; pause waits about 1 us. */
typedef struct npud_ops {
    void *drv;
    unsigned int (*rd)(void *drv, unsigned int inst, unsigned int reg);
    void (*wr)(void *drv, unsigned int inst, unsigned int reg, unsigned int v);
    void (*pause)(void *drv);
} npud_ops;

/* What a core walks. dom is only compared, never followed. */
typedef struct npud_core {
    const void *dom;            /* the directory loaded, or 0: not known */
    unsigned int switches;
} npud_core;

#define NPUD_SWITCH_WRITES      4u      /* register writes for each instance */
#define NPUD_POLLS              50u     /* tries of about 1 us for a stall to come or go */

static __inline int npud_poll(const npud_ops *o, unsigned int ninst, unsigned int bit, unsigned int want)
{
    unsigned int t, i;

    for (t = 0; ; t++) {
        for (i = 0; i < ninst; i++)
            if ((o->rd(o->drv, i, RK_MMU_STATUS) & bit) != want)
                break;
        if (i == ninst)
            return 1;
        if (t == NPUD_POLLS)
            return 0;
        o->pause(o->drv);
    }
}

/*
 * The core, with no job on it and paging on, walks dom's directory (dte is
 * npud_dte() of it) from now on. 1 done, or already so; 0 the hardware did
 * not follow: no job may start, and c no longer says what is loaded.
 */
static __inline int npud_use(npud_core *c, const npud_ops *o, unsigned int ninst, const void *dom, unsigned int dte)
{
    unsigned int i;
    int ok;

    if (c->dom == dom)
        return 1;
    c->dom = 0;
    /* an instance left in a page fault ignores the stall (iommu.c MmuStall) */
    for (i = 0; i < ninst; i++)
        if (o->rd(o->drv, i, RK_MMU_STATUS) & RK_MMU_ST_PAGE_FAULT_ACTIVE)
            o->wr(o->drv, i, RK_MMU_COMMAND, RK_MMU_CMD_PAGE_FAULT_DONE);
    for (i = 0; i < ninst; i++)
        o->wr(o->drv, i, RK_MMU_COMMAND, RK_MMU_CMD_ENABLE_STALL);
    ok = npud_poll(o, ninst, RK_MMU_ST_STALL_ACTIVE, RK_MMU_ST_STALL_ACTIVE);
    if (ok)
        for (i = 0; i < ninst; i++) {
            o->wr(o->drv, i, RK_MMU_DTE_ADDR, dte);
            o->wr(o->drv, i, RK_MMU_COMMAND, RK_MMU_CMD_ZAP_CACHE);
        }
    for (i = 0; i < ninst; i++)
        o->wr(o->drv, i, RK_MMU_COMMAND, RK_MMU_CMD_DISABLE_STALL);
    if (!npud_poll(o, ninst, RK_MMU_ST_STALL_ACTIVE, 0))
        ok = 0;
    /* read back: a directory that did not take is the old process's (the low
     * bits may read differently, iommu.c NpuMmuEnsureLocked) */
    for (i = 0; ok && i < ninst; i++)
        if (((o->rd(o->drv, i, RK_MMU_DTE_ADDR) ^ dte) & ~0xFu) != 0 ||
            !(o->rd(o->drv, i, RK_MMU_STATUS) & RK_MMU_STATUS_PAGING))
            ok = 0;
    if (!ok)
        return 0;
    c->dom = dom;
    c->switches++;
    return 1;
}

#endif /* NPUDOM_H */
