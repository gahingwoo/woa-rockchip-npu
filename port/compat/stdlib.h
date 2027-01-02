/*
 * stdlib.h for charsiu on Windows: the CRT's, plus setenv, unsetenv and
 * posix_memalign. The first two
 * which charsiu uses to pass switches between its own files. The CRT's
 * environment is the one getenv reads, so _putenv_s is the whole of it.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_STDLIB_H
#define CHARSIU_COMPAT_STDLIB_H

#include <errno.h>
#include_next <stdlib.h>

static inline int setenv(const char *name, const char *value, int overwrite)
{
	if (!overwrite && getenv(name))
		return 0;
	return _putenv_s(name, value) ? -1 : 0;
}

/* _putenv_s with "" removes the variable */
static inline int unsetenv(const char *name)
{
	return _putenv_s(name, "") ? -1 : 0;
}

/*
 * charsiu gives the memory to free(), which the CRT allows for malloc() and
 * not for _aligned_malloc(). malloc() aligns to 16 on Arm64. The one caller
 * (cpukern.c) asks for 64 to keep a block in one cache line: speed, not a rule
 * of an instruction it uses.
 */
static inline int posix_memalign(void **p, size_t align, size_t size)
{
	(void)align;
	*p = malloc(size);
	return *p ? 0 : ENOMEM;
}

#endif
