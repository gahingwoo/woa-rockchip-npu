/* nothing the host test needs to say right: ntifs.h beside it. SPDX-License-Identifier: GPL-2.0-only */
typedef char *NTSTRSAFE_PSTR;
#define RtlStringCbPrintfA(d, n, ...) ((void)snprintf((d), (n), __VA_ARGS__), STATUS_SUCCESS)
#define RtlStringCbPrintfW(d, n, ...) ((void)(d), (void)(n), STATUS_SUCCESS)
#define RtlStringCbCopyW(d, n, s) ((void)(d), (void)(n), STATUS_SUCCESS)
