/*
 * rknpu_clk.h - the RK3588 NPU clock's three levels: which one to use, and
 * the CRU words that set it
 *
 *   FAST  the NPU's PVTPLL, about 1 GHz. The firmware started it after it
 *         raised vdd_npu_s0 to 850 mV and read that back (edk2-rk3588
 *         Npu.c); its Npu.asl says so in _DSM function 2.
 *   MID   clk_npu_dsu0 as the firmware set it, 750 MHz
 *   IDLE  clk_npu_dsu0 at a quarter of that
 *
 * The rail stays at 850 mV throughout, which every level is allowed, so no
 * level needs a regulator and their order does not matter. The CRU words
 * carry a write mask in the upper half: nothing else in the register moves.
 * CLKSEL_CON(73) [6:2] is the divider, CLKSEL_CON(74) bit 0 takes the NPU
 * from clk_npu_dsu0 to the PVTPLL (TF-A rk3588_clk.c clk_npu_set_rate).
 *
 * Plain C, no WDK: port/test/mcdmtest.c checks it.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RKNPU_CLK_H
#define RKNPU_CLK_H

#define RKNPU_CLK_FAST          0u
#define RKNPU_CLK_MID           1u
#define RKNPU_CLK_IDLE          2u

#define RKNPU_CLK_CON73_DIV(d)  (0x007C0000u | (((d) - 1u) << 2))
#define RKNPU_CLK_CON74_PVTPLL  0x00010001u
#define RKNPU_CLK_CON74_DSU0    0x00010000u
#define RKNPU_CLK_CON74_BIT     0x00000001u

/* The vendor device tree's npu_opp_table: above 85 C at most 800 MHz
 * (rockchip,high-temp, high-temp-max-freq), back 5 C lower
 * (temp-hysteresis). The firmware's critical trip is 105 C and its
 * hardware reset 110 C, both on the NPU's own sensor too. */
#define RKNPU_CLK_HOT_MC        85000L
#define RKNPU_CLK_COOL_MC       80000L

/* No reading counts as hot: without a temperature the clock stays at MID. */
static __inline int rknpu_clk_hot(int was, int valid, long mc)
{
    if (!valid)
        return 1;
    return mc >= (was ? RKNPU_CLK_COOL_MC : RKNPU_CLK_HOT_MC);
}

/* The divider now in CLKSEL_CON(73), and the idle one: four times it. */
static __inline unsigned int rknpu_clk_div(unsigned int con73)
{
    return ((con73 >> 2) & 0x1Fu) + 1u;
}

static __inline unsigned int rknpu_clk_idle_div(unsigned int div)
{
    return div * 4u > 32u ? 32u : div * 4u;
}

/* NPU GRF + 0x50: the ring counted over 24 cycles of 24 MHz, so MHz. */
static __inline unsigned int rknpu_clk_ring_hz(unsigned int status)
{
    return (status & 0x3FFFu) * 1000000u;
}

/*
 * The ring's length ([5:0] of NPU GRF + 0x10): longer is slower. The
 * firmware starts it at 12 (TF-A's length for 1 GHz) with the rail at
 * 850 mV, the OPP table's maximum, which makes the ring of a good chip
 * faster than the table's highest clock (1121 MHz on a TaishanPi 4M).
 */
#define RKNPU_CLK_RING_LEN      12u
#define RKNPU_CLK_RING_LEN_MAX  24u
#define RKNPU_CLK_RING_MHZ      1000u

/* The next length to try: the same one when the ring is slow enough, does
 * not read, or is at the longest. */
static __inline unsigned int rknpu_clk_ring_next(unsigned int len, unsigned int mhz, unsigned int max_mhz)
{
    return mhz <= max_mhz || max_mhz == 0 || len >= RKNPU_CLK_RING_LEN_MAX ? len : len + 1u;
}

/*
 * The read margin of the NPU's memories, bits [4:2] of NPU GRF + 0, 4, 8.
 * The vendor device tree's volt-mem-read-margin asks 2 from 765 mV up to
 * 855 mV; the reset value is 4, the one for the lowest voltages.
 */
#define RKNPU_CLK_RM_850MV      2u
static __inline unsigned int rknpu_clk_rm_set(unsigned int reg, unsigned int rm)
{
    return (reg & ~0x1Cu) | ((rm & 7u) << 2);
}

#endif /* RKNPU_CLK_H */
