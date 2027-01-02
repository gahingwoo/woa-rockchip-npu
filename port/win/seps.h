/*
 * seps.h - strrchr(path, '/') that also finds the \ of a Windows path
 *
 * For charsiu's own sources that look for the folder of a model. Included in
 * front of them, after <string.h>.
 *
 * Copyright (c) 2027 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_WIN_SEPS_H
#define CHARSIU_WIN_SEPS_H
#include <string.h>

static inline char *last_sep(const char *s, int c)
{
	char *a = strrchr(s, c), *b = c == '/' ? strrchr(s, '\\') : NULL;

	return !a || (b && b > a) ? b : a;
}
#define strrchr(s, c)   last_sep(s, c)
#endif
