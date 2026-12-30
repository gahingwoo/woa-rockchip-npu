#!/bin/sh
# mirror.sh - charsiu pull on Windows when Hugging Face cannot be reached
#
#   sh win/test/mirror.sh
#
# A copy of charsiu.ps1, run by pwsh on Linux, with its two servers replaced by
# mirror_server.py (or by a port where nothing listens) and the listed sha256
# of smollm2-135m-q4 by the test file's. Hugging Face answering, not
# answering, answering 404 and stalling part way; ModelScope with other bytes
# than it publishes; both gone; the choice by variable, by config and by
# HF_ENDPOINT; any other repository. The gate is a stub.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
CHARSIU_SRC=${CHARSIU_SRC:-$HERE/../external/charsiu}
PW=${PWSH:-pwsh}
T=$(mktemp -d)
SRV=""
cleanup() { [ -n "$SRV" ] && kill "$SRV" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
fail() { echo "MIRROR FAIL: $*" >&2; [ -f "$T/l" ] && cat "$T/l" >&2; exit 1; }

# the list is charsiu-get's, once the charsiu this repository pins has it
list() { sed -n "/^$2\$/,/^$3\$/p" "$1" | sed '1d;$d'; }
list "$HERE/charsiu.ps1" "\\\$Mirrors = @'" "'@" > "$T/win.txt"
[ "$(wc -l < "$T/win.txt")" -gt 10 ] || fail "no mirror list in charsiu.ps1"
if [ -f "$CHARSIU_SRC/scripts/charsiu-get" ] && grep -q "^cat <<'MIRRORS'" "$CHARSIU_SRC/scripts/charsiu-get"; then
	list "$CHARSIU_SRC/scripts/charsiu-get" "cat <<'MIRRORS'" MIRRORS > "$T/linux.txt"
	diff "$T/linux.txt" "$T/win.txt" || fail "the mirror list is not charsiu-get's"
	echo "ok  the mirror list is charsiu-get's"
fi

F=SmolLM2-135M-Instruct-Q4_0.gguf
R=bartowski/SmolLM2-135M-Instruct-GGUF
mkdir -p "$T/www" "$T/bin"
head -c 3000000 /dev/urandom > "$T/www/$F"
cp "$T/www/$F" "$T/www/other.gguf"
SHA=$(sha256sum "$T/www/$F" | cut -d' ' -f1)
python3 -I "$HERE/test/mirror_server.py" "$T/www" "$T/port" "$T/log" &
SRV=$!
for _ in $(seq 50); do [ -f "$T/port" ] && break; sleep 0.1; done
[ -f "$T/port" ] || fail "the server did not start"
U="http://127.0.0.1:$(cat "$T/port")"
NO=http://127.0.0.1:1

printf '#!/bin/sh\nexit 0\n' > "$T/bin/charsiu_check.exe"; chmod +x "$T/bin/charsiu_check.exe"
echo "smollm2-135m-q4|$R|$F|3|" > "$T/bin/zoo.txt"
cp "$HERE/config.ini" "$T/bin/"
export CHARSIU_HOME="$T/home" CHARSIU_NO_PROGRESS=1 CHARSIU_ACLIP_URL="$NO"
unset HF_ENDPOINT CHARSIU_MODEL_SOURCE
M="$T/home/models"

# get HF MS ARGS...: charsiu pull with those two servers, from a clean home
# (KEEP=1: from the home as it is)
get() {
	sed -e "s|'https://huggingface.co'|'$1'|" -e "s|^\\\$ModelScope = .*|\$ModelScope = '$2'|" \
		-e "s#^\($R|$F|\)[0-9]*|[0-9a-f]*#\13000000|${PIN:-$SHA}#" "$HERE/charsiu.ps1" > "$T/bin/charsiu.ps1"
	shift 2
	[ -n "${KEEP:-}" ] || rm -rf "$M"
	mkdir -p "$M"; : > "$T/log"
	"$PW" -NoProfile -File "$T/bin/charsiu.ps1" pull "$@" > "$T/l" 2>&1
}
same() { [ "$(sha256sum "$M/$1" 2>/dev/null | cut -d' ' -f1)" = "$SHA" ]; }
has() { grep -qF "$1" "$T/l" || fail "$2: no line '$1'"; }

get "$U/hf" "$U/ms" smollm2-135m-q4 || fail "Hugging Face there"
same "$F" || fail "Hugging Face there: the bytes"
has "source: Hugging Face" "Hugging Face there"
grep -q ' /ms' "$T/log" && fail "ModelScope was asked with Hugging Face there"
get "$NO" "$U/ms" smollm2-135m-q4 || fail "Hugging Face gone"
same "$F" || fail "Hugging Face gone: the bytes"
has "source: ModelScope (modelscope.cn), because Hugging Face does not answer" "Hugging Face gone"
has "sha256 matches what ModelScope publishes" "Hugging Face gone"
get "$U/hf" "$U/ms" gone/x other.gguf && fail "a 404 succeeded"
grep -q ' /ms' "$T/log" && fail "a 404 went to ModelScope"
get "$NO" "$NO" smollm2-135m-q4 && fail "no source succeeded"
has "no model source can be reached" "no source"
echo "ok  Hugging Face first, ModelScope when it does not answer, not on a 404, both gone said at once"

# another file under the list's name is not taken for the list's
KEEP=1; head -c 2000000 "$T/www/$F" > "$M/$F"
get "$U/hf" "$U/ms" smollm2-135m-q4 && fail "another file with the list's name was taken for it"
has "charsiu rm -f $F" "another file with the list's name"
[ "$(wc -c < "$M/$F")" = 2000000 ] || fail "another file with the list's name was changed"
rm -f "$M/$F"
KEEP=1; rm -rf "$M"; mkdir -p "$M"; head -c 1200000 "$T/www/$F" > "$M/$F.part"
get "$NO" "$U/ms" smollm2-135m-q4 || fail "resume from ModelScope"
same "$F" || fail "resume from ModelScope: the bytes"
grep -q 'GET /ms/models/.* bytes=1200000-' "$T/log" || fail "resume from ModelScope: no range request"
rm -rf "$M"; mkdir -p "$M"; cp "$T/www/$F" "$M/$F.part"
get "$NO" "$U/ms" smollm2-135m-q4 || fail "a finished part"
grep -q 'GET /ms/models/' "$T/log" && fail "a finished part was fetched again"
KEEP=""
echo "ok  a part resumes from ModelScope, a finished one is only checked"

CHARSIU_STALL_SECS=2 CHARSIU_GET_GIVEUP_SECS=4 get "$U/stall" "$U/ms" smollm2-135m-q4 || fail "a stalled Hugging Face"
same "$F" || fail "a stalled Hugging Face: the bytes"
has "because Hugging Face stopped sending" "a stalled Hugging Face"
grep -q 'GET /ms/models/.* bytes=1000000-' "$T/log" || fail "a stalled Hugging Face: ModelScope did not go on at the same byte"
echo "ok  Hugging Face stalls at 1 MB: ModelScope goes on from there"

get "$NO" "$U/badms" smollm2-135m-q4 && fail "wrong bytes were kept"
has "The download was deleted" "wrong bytes"
[ -z "$(ls "$M")" ] || fail "wrong bytes left a file"
PIN=$(echo x | sha256sum | cut -d' ' -f1)
get "$NO" "$U/ms" smollm2-135m-q4 && fail "a changed ModelScope file was used"
PIN=""
has "is not the file charsiu lists" "a changed ModelScope file"
echo "ok  wrong bytes are deleted; a ModelScope file that is not the listed one is not fetched"

CHARSIU_MODEL_SOURCE=modelscope get "$U/hf" "$U/ms" smollm2-135m-q4 || fail "CHARSIU_MODEL_SOURCE=modelscope"
grep -q ' /hf' "$T/log" && fail "CHARSIU_MODEL_SOURCE=modelscope asked Hugging Face"
printf '[pull]\nsource = modelscope\n' > "$T/home/config.ini"
get "$U/hf" "$U/ms" smollm2-135m-q4 || fail "[pull] source"
grep -q ' /hf' "$T/log" && fail "[pull] source = modelscope asked Hugging Face"
HF_ENDPOINT="$U/hf/" get "$NO" "$U/ms" smollm2-135m-q4 || fail "HF_ENDPOINT"
grep -q ' /ms' "$T/log" && fail "HF_ENDPOINT did not win over [pull] source"
rm -f "$T/home/config.ini"
CHARSIU_GET_GIVEUP_SECS=2 CHARSIU_MODEL_SOURCE=huggingface get "$NO" "$U/ms" smollm2-135m-q4 && fail "huggingface only, gone, succeeded"
grep -q ' /ms' "$T/log" && fail "CHARSIU_MODEL_SOURCE=huggingface asked ModelScope"
CHARSIU_MODEL_SOURCE=nonsense get "$U/hf" "$U/ms" smollm2-135m-q4 && fail "a wrong source was accepted"
has "it takes auto, huggingface or modelscope" "a wrong source"
echo "ok  the choice: variable, config, and HF_ENDPOINT over both"

get "$NO" "$U/ms" some/repo other.gguf || fail "another repository"
same other.gguf || fail "another repository: the bytes"
has "source: ModelScope" "another repository"
get "$NO" "$U/ms" gone/x other.gguf && fail "a repository ModelScope does not have"
has "ModelScope has no gone/x/other.gguf" "a repository ModelScope does not have"
get "$NO" "$U/ms" some/repo || fail "a list"
has "source: ModelScope" "a list"; has "  other.gguf" "a list"
get "$U/hf" "$U/ms" some/repo || fail "a Hugging Face list"
has "  other.gguf" "a Hugging Face list"
get "$U/hf" "$U/ms" gone/x && fail "a list of no repository"
grep -q ' /ms' "$T/log" && fail "a list's 404 went to ModelScope"
get "$NO" "$NO" some/repo && fail "a list from nowhere"
has "no model source can be reached" "a list from nowhere"
echo "ok  any other repository: only what ModelScope has, and it says so"
echo "MIRROR PASS"
