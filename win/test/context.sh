#!/bin/sh
# context.sh - which context charsiu.ps1 asks charsiu_serve for
#
# Only one a user chose: charsiu_serve lowers its own default when memory is
# short, and keeps what it is given. A stand-in prints the arguments it gets.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
PW=${PWSH:-pwsh}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "CONTEXT FAIL: $*" >&2; exit 1; }
mkdir -p "$T/bin" "$T/home/models"
cp "$HERE/charsiu.ps1" "$HERE/config.ini" "$T/bin/"; : > "$T/bin/zoo.txt"
for e in charsiu_serve charsiu_run; do printf '#!/bin/sh\necho "ARGS $*"\n' > "$T/bin/$e.exe"; chmod +x "$T/bin/$e.exe"; done
: > "$T/home/models/m.gguf"
# want NAME EXPECTED CONFIG-LINES ARGS...: EXPECTED is the last -c, or none
want() {
	what=$1 exp=$2; printf '%b' "$3" > "$T/home/config.ini"; shift 3
	got=$(CHARSIU_HOME="$T/home" CHARSIU_NO_NPU_HINT=1 "$PW" -NoProfile -File "$T/bin/charsiu.ps1" "$@" 2>/dev/null \
		| sed -n 's/^ARGS //p' | awk '{ c = "none"; for (i = 1; i < NF; i++) if ($i == "-c") c = $(i + 1); print c }')
	[ "$got" = "$exp" ] || fail "$what: -c $got, not $exp"
	echo "ok  $what: $exp"
}
[ "$(sed -n '/^\[serve\]/,/^\[npu\]/p' "$HERE/config.ini" | grep -c '^context')" = 0 ] || fail "config.ini writes out a context for serve"
want 'serve, nothing set' none '[run]\nthreads = 4\n' serve
want 'serve, the config.ini of before' none '[run]\ncontext = 512\n[serve]\ncontext = 2048\n' serve
want 'serve, 4096 chosen' 4096 '[serve]\ncontext = 4096\n' serve
want 'serve, 1024 chosen' 1024 '[run]\ncontext = 512\n[serve]\ncontext = 1024\n' serve
want 'serve, only [run] chosen' 3072 '[run]\ncontext = 3072\n' serve
want 'serve -c 2048 on the command line' 2048 '[serve]\ncontext = 2048\n' serve -c 2048
want 'a question, nothing set' 512 '[run]\nthreads = 4\n' 'hi there'
want 'a question, 1024 chosen' 1024 '[run]\ncontext = 1024\n' 'hi there'
echo "CONTEXT PASS"
