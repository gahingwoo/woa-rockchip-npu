/*
 * spawn.h - run another program and wait for it, as fork, exec and waitpid
 * do for charsiu on Linux (int4_prepare.c, win/calibrate_win.c)
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_PORT_SPAWN_H
#define CHARSIU_PORT_SPAWN_H

#include <stddef.h>

/*
 * Runs argv[0] (a path) with argv (NULL at the end), this process's standard
 * streams and its environment, and waits. 0 with the exit code in *code, or
 * -1 with the reason in why when it could not be started. It ends when this
 * process does, however this process ends.
 */
int port_spawn_wait(const char *const *argv, unsigned long *code, char *why, size_t whyn);

/* the folder this program is in, with / between names, or -1 */
int port_self_dir(char *out, size_t n);

/* bytes of memory a new program can use now without paging, 0 if unknown */
unsigned long long port_mem_available(void);

/* the machine's memory in bytes, 0 if unknown */
unsigned long long port_mem_total(void);

#endif
