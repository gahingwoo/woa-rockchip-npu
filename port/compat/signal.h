/*
 * signal.h for charsiu on Windows: the CRT's signal(), plus enough of POSIX
 * sigaction for charsiu 0.3 (cpuhold.h restores the CPU clock on a fatal
 * signal; charsiu_run takes SIGINT). sigaction() installs sa_handler through
 * signal(); SA_SIGINFO handlers are called with a NULL siginfo and context.
 * Signals Windows does not have are defined, and asking for one is a no-op
 * that succeeds, as on a POSIX system where it never arrives.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SIGNAL_H
#define CHARSIU_COMPAT_SIGNAL_H

#include_next <signal.h>

#ifndef SIGHUP
#define SIGHUP          1
#endif
#ifndef SIGQUIT
#define SIGQUIT         3
#endif
#ifndef SIGBUS
#define SIGBUS          7
#endif
#ifndef SIGPIPE
#define SIGPIPE         13
#endif
#ifndef SIGWINCH
#define SIGWINCH        28
#endif

#define SA_SIGINFO      0x4
#define SA_RESTART      0x10000000
#define SA_RESETHAND    0x80000000

typedef struct { int si_signo, si_code; void *si_addr; } siginfo_t;
typedef unsigned long sigset_t;

struct sigaction {
	union {
		void (*sa_handler)(int);
		void (*sa_sigaction)(int, siginfo_t *, void *);
	};
	sigset_t sa_mask;
	int sa_flags;
};

static inline int sigemptyset(sigset_t *s) { *s = 0; return 0; }
static inline int sigfillset(sigset_t *s) { *s = ~0ul; return 0; }
static inline int sigaddset(sigset_t *s, int n) { *s |= 1ul << (n & 31); return 0; }

int charsiu_compat_sigaction(int sig, const struct sigaction *sa, struct sigaction *old);
#define sigaction(s, a, o) charsiu_compat_sigaction(s, a, o)

#endif
