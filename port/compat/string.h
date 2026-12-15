/*
 * string.h for charsiu on Windows: the CRT's, plus the two GNU calls
 * charsiu 0.3's charsiu_serve uses to read a request (memmem, strcasestr).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_STRING_H
#define CHARSIU_COMPAT_STRING_H

#include_next <string.h>
#include <ctype.h>

static inline void *charsiu_compat_memmem(const void *h, size_t hn, const void *n, size_t nn)
{
	const unsigned char *p = (const unsigned char *)h;
	size_t i;

	if (!nn)
		return (void *)h;
	for (i = 0; i + nn <= hn; i++)
		if (p[i] == *(const unsigned char *)n && !memcmp(p + i, n, nn))
			return (void *)(p + i);
	return NULL;
}
#define memmem(h, hn, n, nn) charsiu_compat_memmem(h, hn, n, nn)

static inline char *charsiu_compat_strcasestr(const char *h, const char *n)
{
	size_t nn = strlen(n), i;

	for (; *h; h++) {
		for (i = 0; i < nn && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)n[i]); i++)
			;
		if (i == nn)
			return (char *)h;
	}
	return nn ? NULL : (char *)h;
}
#define strcasestr(h, n) charsiu_compat_strcasestr(h, n)

#endif
