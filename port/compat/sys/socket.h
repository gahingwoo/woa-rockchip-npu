/*
 * sys/socket.h for charsiu on Windows: charsiu 0.3's charsiu_serve speaks
 * BSD sockets on int descriptors and reads a request through
 * fdopen(socket). Here a socket is a Winsock socket made without
 * WSA_FLAG_OVERLAPPED, wrapped in a CRT descriptor (_open_osfhandle), so the
 * CRT's read, write, fdopen, fgets and fclose work on it as they do on a
 * Linux socket; the calls below unwrap it (compat_win.c). Errors land in
 * errno. MSG_DONTWAIT is a non-blocking peek (FIONBIO around the recv).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef CHARSIU_COMPAT_SYS_SOCKET_H
#define CHARSIU_COMPAT_SYS_SOCKET_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stddef.h>

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT    0x40000000
#endif
#ifndef SHUT_RD
#define SHUT_RD         SD_RECEIVE
#define SHUT_WR         SD_SEND
#define SHUT_RDWR       SD_BOTH
#endif

int charsiu_compat_socket(int af, int type, int proto);
int charsiu_compat_bind(int fd, const struct sockaddr *a, int len);
int charsiu_compat_listen(int fd, int backlog);
int charsiu_compat_accept(int fd, struct sockaddr *a, socklen_t *len);
int charsiu_compat_setsockopt(int fd, int level, int opt, const void *v, socklen_t len);
int charsiu_compat_getsockopt(int fd, int level, int opt, void *v, socklen_t *len);
long long charsiu_compat_recv(int fd, void *buf, size_t n, int flags);
long long charsiu_compat_send(int fd, const void *buf, size_t n, int flags);
int charsiu_compat_shutdown(int fd, int how);

#define socket(a, t, p)          charsiu_compat_socket(a, t, p)
#define bind(f, a, l)            charsiu_compat_bind(f, a, l)
#define listen(f, b)             charsiu_compat_listen(f, b)
#define accept(f, a, l)          charsiu_compat_accept(f, a, l)
#define setsockopt(f, l, o, v, n) charsiu_compat_setsockopt(f, l, o, v, n)
#define getsockopt(f, l, o, v, n) charsiu_compat_getsockopt(f, l, o, v, n)
#define recv(f, b, n, x)         charsiu_compat_recv(f, b, n, x)
#define send(f, b, n, x)         charsiu_compat_send(f, b, n, x)
#define shutdown(f, h)           charsiu_compat_shutdown(f, h)

#endif
