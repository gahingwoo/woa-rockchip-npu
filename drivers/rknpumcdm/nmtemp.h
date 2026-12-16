/*
 * nmtemp.h - rknpumcdm: the NPU temperature from the RK3588 TSADC
 *
 * The TaishanPi 4M firmware (edk2-rockchip RK3588Dxe Tsadc.c) leaves the
 * TSADC sampling all seven channels in auto mode and arms TSHUT; its ACPI
 * thermal zones (Thermal.asl, \_SB.TZ00..TZ06) read the data registers.
 * The driver reads channel 6, the NPU (mainline rk3588-base.dtsi
 * npu-thermal), the same way and writes nothing: no TSADC and no CRU
 * register. A read of the TSADC while it is gated or held in reset can be
 * an SError, so the driver reads it only after the CRU says it runs
 * (adapter.c NmTsadcStart).
 *
 * The code is 9 bits; mainline's rk3588_code_table (rockchip_thermal.c,
 * ADC_INCREMENT) turns it into millidegrees, linear between rows, with
 * rk_tsadcv2_code_to_temp's integer math. A code below 215 or with bits
 * above 0x1FF is no reading (as Thermal.asl TSCV says). Plain C, no WDK:
 * the host test (port/test/mcdmtest.c) checks it.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef NMTEMP_H
#define NMTEMP_H

#define NM_TSADC_PA             0xFEC00000u
#define NM_TSADC_AUTO_CON       0x004u          /* bit 0 AUTO_EN */
#define NM_TSADC_DATA(ch)       (0x02Cu + (ch) * 4u)
#define NM_TSADC_DATA_MASK      0x1FFu
#define NM_TSADC_NPU_CHANNEL    6u
/* CRU (mainline clk-rk3588.c, rst-rk3588.c): PCLK_TSADC and CLK_TSADC are
 * CLKGATE_CON(12) bits 0 and 1, SRST_P_TSADC and SRST_TSADC SOFTRST_CON(12)
 * bits 0 and 1; 1 is gated or held in reset */
#define NM_CRU_PA               0xFD7C0000u
#define NM_CRU_CLKGATE_CON12    (0x0800u + 12u * 4u)
#define NM_CRU_SOFTRST_CON12    (0x0A00u + 12u * 4u)
#define NM_CRU_TSADC_BITS       0x3u

/* Trips for ADAPTERPERFDATA_CAPS, deci-Celsius: 85.0 C (the firmware's
 * passive point on the other zones) and 115.0 C (mainline npu-crit). */
#define NM_TEMP_WARNING_DC      850u
#define NM_TEMP_MAX_DC          1150u

/* 1 and *mc in millidegrees, or 0: no reading. */
static __inline int nm_tsadc_to_millic(unsigned int code, long *mc)
{
    static const struct { unsigned int code; long temp; } t[] = {
        { 0, -40000 }, { 215, -40000 }, { 285, 25000 }, { 350, 85000 }, { 395, 125000 },
        { NM_TSADC_DATA_MASK, 125000 },
    };
    unsigned int i;

    *mc = 0;
    if (code > NM_TSADC_DATA_MASK || code < t[1].code)
        return 0;
    for (i = 1; i < sizeof(t) / sizeof(t[0]); i++)
        if (code <= t[i].code) {
            *mc = t[i - 1].temp + (t[i].temp - t[i - 1].temp) * (long)(code - t[i - 1].code) /
                                  (long)(t[i].code - t[i - 1].code);
            return 1;
        }
    return 0;
}

/* What DXGK_ADAPTER_PERFDATA.Temperature takes: deci-Celsius, 0 for none.
 * Task Manager shows whole degrees and nothing for 0, so a valid reading
 * below 1.0 C is reported as 1.0 C (maliwddm perfdata_calc.h MwPerfDeciC). */
static __inline unsigned long nm_temp_deci_c(int valid, long mc)
{
    if (!valid)
        return 0;
    if (mc < 1000)
        return 10;
    return (unsigned long)((mc + 50) / 100);
}

#endif /* NMTEMP_H */
