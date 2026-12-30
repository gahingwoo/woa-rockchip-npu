#!/bin/sh
# aclip.sh CHARSIU-GET: the model files an int4 step table is published for,
# one a line, as aclip.txt for the Windows front door. The list lives in
# charsiu's scripts/charsiu-get (ACLIP_FILES) and nowhere else, so Windows
# and Linux fetch the same tables.
#
# SPDX-License-Identifier: GPL-2.0-only
set -eu
sed -n '/^ACLIP_FILES="/,/^"$/p' "$1" | sed 's/^ACLIP_FILES="//; s/"$//' | tr ' \t' '\n\n' | grep '\.gguf$'
