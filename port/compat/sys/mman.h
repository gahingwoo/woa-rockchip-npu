/*
 * sys/mman.h for charsiu on Windows: the one use is gguf.c (and whisper.c)
 * mapping a model file read only. compat_win.c has the code.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_MMAN_H
#define CHARSIU_COMPAT_SYS_MMAN_H

#include <stddef.h>
#include <sys/types.h>

#define PROT_NONE       0
#define PROT_READ       1
#define PROT_WRITE      2
#define MAP_SHARED      1
#define MAP_PRIVATE     2
#define MAP_ANONYMOUS   0x20
#define MAP_NORESERVE   0x4000
#define MAP_FAILED      ((void *)-1)

/* A file mapping (fd from open()), or with MAP_ANONYMOUS (charsiu 0.4's CPU
 * kernels) zeroed memory from VirtualAlloc, committed at once. */
void *mmap(void *addr, size_t len, int prot, int flags, int fd, long long off);
int munmap(void *addr, size_t len);

/* charsiu 0.3's weight cache: an access hint, which the mapping ignores */
#define POSIX_MADV_NORMAL       0
#define POSIX_MADV_RANDOM       1
#define POSIX_MADV_SEQUENTIAL   2
#define POSIX_MADV_WILLNEED     3
#define POSIX_MADV_DONTNEED     4
#define MADV_DONTNEED           4
static inline int posix_madvise(void *addr, size_t len, int adv)
{
	(void)addr; (void)len; (void)adv;
	return 0;
}
static inline int madvise(void *addr, size_t len, int adv)
{
	(void)addr; (void)len; (void)adv;
	return 0;
}

#endif
