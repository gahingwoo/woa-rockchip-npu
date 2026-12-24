#!/bin/sh
# package.sh DIR: is everything charsiu.ps1 uses in the package?
#
# Every program and every file beside itself that the front door names has to
# be in DIR (a folder with charsiu.ps1 in it: the package, or npu\ of the
# Rockchip tools). aclip.txt was once left out of the tools: nothing failed,
# the models only ran without their int4 step tables.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
D=$1
P=$D/charsiu.ps1
[ -f "$P" ] || { echo "PACKAGE FAIL: no charsiu.ps1 in $D" >&2; exit 1; }
need=$( {
	# Need-Exe 'charsiu_run' and the doctor's list
	grep -oE "'charsiu_[a-z]+'" "$P" | tr -d "'" | sed 's/$/.exe/'
	# Join-Path $Here 'zoo.txt', not a path up the source tree
	grep -oE "Join-Path \\\$Here '[^'.][^']*'" "$P" | sed "s/.*'\(.*\)'/\1/" | tr '\\' '/'
	echo bin/charsiu.cmd
} | sort -u)
n=0; bad=0
for f in $need; do
	n=$((n + 1))
	[ -s "$D/$f" ] || { echo "PACKAGE FAIL: charsiu.ps1 uses $f, and it is not in $D" >&2; bad=1; }
done
[ "$n" -ge 9 ] || { echo "PACKAGE FAIL: only $n names found in charsiu.ps1; this check needs an update" >&2; bad=1; }
[ "$bad" = 0 ] || exit 1
echo "package: all $n files charsiu.ps1 uses are there ($(echo $need))"
