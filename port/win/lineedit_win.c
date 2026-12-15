/*
 * lineedit_win.c - charsiu's tools/lineedit.h on Windows, without the editor
 *
 * charsiu 0.3's chat line editor (tools/lineedit.c) is termios, poll and
 * POSIX signals. Here le_usable() says no, so charsiu_run reads plain lines
 * as it does when stdin is not a terminal; the console still gives the line
 * editing and history every Windows console program has (cmd.exe's own,
 * F7 and the arrow keys). le_readline reads one line in case a caller asks
 * anyway.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <stdio.h>
#include <string.h>

#include "lineedit.h"

int le_usable(void)
{
	return 0;
}

int le_readline(const char *prompt, char *out, size_t outsz, le_complete_fn complete, void *ctx)
{
	size_t n;

	(void)complete;
	(void)ctx;
	if (prompt)
		fputs(prompt, stdout);
	fflush(stdout);
	if (!outsz || !fgets(out, (int)outsz, stdin))
		return LE_EOF;
	n = strlen(out);
	while (n && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		out[--n] = '\0';
	return (int)n;
}

void le_history_add(const char *line)
{
	(void)line;
}

void le_restore(void)
{
}

/* columns: one a code point (no East Asian width table here) */
int le_width(const char *s, size_t n)
{
	int w = 0;
	size_t i;

	for (i = 0; i < n && s[i]; i++)
		if (((unsigned char)s[i] & 0xC0) != 0x80)
			w++;
	return w;
}
