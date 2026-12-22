/*
 * asm/hwcap.h for charsiu on Windows: the one capability bit it asks for,
 * with Linux's number (sys/auxv.h here answers it).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_ASM_HWCAP_H
#define CHARSIU_COMPAT_ASM_HWCAP_H

#ifndef HWCAP_ASIMDDP
#define HWCAP_ASIMDDP (1 << 20)         /* SDOT, UDOT (FEAT_DotProd) */
#endif

#endif
