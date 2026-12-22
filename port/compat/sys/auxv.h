/*
 * sys/auxv.h for charsiu on Windows: getauxval(AT_HWCAP) with the bits of
 * asm/hwcap.h, from IsProcessorFeaturePresent (compat_win.c). Windows
 * reports a feature only when every processor has it, as Linux does.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_AUXV_H
#define CHARSIU_COMPAT_SYS_AUXV_H

#include <asm/hwcap.h>

#ifndef AT_HWCAP
#define AT_HWCAP 16
#endif

unsigned long getauxval(unsigned long type);

#endif
