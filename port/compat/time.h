/*
 * time.h for charsiu on Windows: the CRT's, plus POSIX localtime_r, which
 * charsiu 0.4's chat (tools/chatcmd.c, /save) names a file with. The CRT has
 * localtime_s, with the arguments the other way round.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_TIME_H
#define CHARSIU_COMPAT_TIME_H

#include_next <time.h>

static inline struct tm *charsiu_compat_localtime_r(const time_t *t, struct tm *tm)
{
	return _localtime64_s(tm, (const __time64_t *)t) ? NULL : tm;
}
#undef localtime_r
#define localtime_r(t, tm) charsiu_compat_localtime_r(t, tm)

#endif
