#!/bin/sh
# frontdoor.sh - the Windows front door and installer, run by pwsh on Linux
#
#   sh win/test/frontdoor.sh CHARSIU_BUILD_DIR MODEL.gguf
#
# charsiu.ps1 does not care what an .exe is, so charsiu's own Linux
# charsiu_run, charsiu_check and charsiu_serve stand in for the Windows ones
# under their Windows names. That runs every path of the script that is not
# Windows itself (PnP, the registry, the NPU): the ini, the zoo, pull with
# its sha256 check against a local stand-in for Hugging Face (and through one
# that stalls twice, which has to be resumed, one with a two-minute outage
# that has to be ridden out, and a dead one that has to be given up on),
# the gate, list,
# rm, a question, the argument quoting, bench, serve on a port the system
# picks, and the installer's dry run in all three ways it can be started.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
set -eu

B=$(cd "$1" && pwd)
MODEL=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
HERE=$(cd "$(dirname "$0")/.." && pwd)
CHARSIU_SRC=${CHARSIU_SRC:-$HERE/../external/charsiu}
PW=${PWSH:-pwsh}
T=$(mktemp -d)
SRV=""
cleanup() {
	[ -n "$SRV" ] && kill "$SRV" 2>/dev/null || true
	pkill -f "$T/bin/charsiu_serve.exe" 2>/dev/null || true
	rm -rf "$T"
}
trap cleanup EXIT
fail() { echo "FRONTDOOR FAIL: $*" >&2; exit 1; }

mkdir -p "$T/bin/bin" "$T/home" "$T/mirror" "$T/la" "$T/tmp"
for e in charsiu_run charsiu_check charsiu_serve; do cp "$B/$e" "$T/bin/$e.exe"; done
cp "$HERE/charsiu.ps1" "$HERE/charsiu-install.ps1" "$HERE/config.ini" "$T/bin/"
cp "$HERE/charsiu.cmd" "$T/bin/bin/"
sh "$HERE/zoo.sh" "$CHARSIU_SRC/scripts/charsiu-get" > "$T/bin/zoo.txt"
sh "$HERE/aclip.sh" "$CHARSIU_SRC/scripts/charsiu-get" > "$T/bin/aclip.txt"
grep -qx 'SmolLM2-135M-Instruct-Q4_0.gguf' "$T/bin/aclip.txt" || fail "aclip.txt does not list the test model"
echo frontdoor-test > "$T/bin/VERSION"
[ "$(wc -l < "$T/bin/zoo.txt")" -gt 10 ] || fail "zoo.txt has $(wc -l < "$T/bin/zoo.txt") rows"

# THE NPU IS FOUND BY ITS INSTANCE ID, never by a WQL LIKE: PowerShell does
# not escape backslashes, so 'ACPI\\\\RKCP3576%' asked WMI for two literal
# backslashes and the board's started NPU was reported missing (2026-11-24).
if grep -n "RKCP3576%" "$HERE"/*.ps1; then fail "a WQL LIKE for the NPU (match DeviceID -like 'ACPI\\RKCP3576\\*')"; fi
for f in charsiu.ps1 charsiu-install.ps1; do
	grep -qF "DeviceID -like 'ACPI\RKCP3576\*'" "$HERE/$f" || fail "$f: the NPU instance-id match is gone"
done

cs() { CHARSIU_HOME="$T/home" "$PW" -NoProfile -File "$T/bin/charsiu.ps1" "$@"; }

# ---- the zoo, as data and as a table
[ "$(cs --version)" = "charsiu frontdoor-test" ] || fail "--version"
cs pull --zoo > "$T/zoo.out"
grep -q "^dir|$T/home/models$" "$T/zoo.out" || fail "pull --zoo: no dir record"
grep -q '^zoo|smollm2-135m-q4|bartowski/SmolLM2-135M-Instruct-GGUF|SmolLM2-135M-Instruct-Q4_0.gguf|88|' "$T/zoo.out" \
	|| fail "pull --zoo: no smollm2 record"
[ "$(grep '^zoo|smolvlm-256m|' "$T/zoo.out" | awk -F'|' '{print NF}')" = 8 ] || fail "pull --zoo: a row is not 8 fields"
cs pull | grep -q 'qwen3-0.6b-q4' || fail "pull with no name lists the zoo"

# ---- pull through a stand-in for Hugging Face: the model the zoo calls
# smollm2-135m-q4 is served from a local directory, with its real sha256
REPO=bartowski/SmolLM2-135M-Instruct-GGUF
F=SmolLM2-135M-Instruct-Q4_0.gguf
mkdir -p "$T/mirror/$REPO/resolve/main" "$T/mirror/api/models/$REPO/tree"
ln -s "$MODEL" "$T/mirror/$REPO/resolve/main/$F"
SHA=$(sha256sum "$MODEL" | cut -d' ' -f1)
printf '[{"type":"file","oid":"x","size":1,"lfs":{"oid":"%s","size":1},"path":"%s"}]' "$SHA" "$F" \
	> "$T/mirror/api/models/$REPO/tree/main"
PORT=$((20000 + $$ % 20000))
(cd "$T/mirror" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1) &
SRV=$!
sleep 1
export HF_ENDPOINT="http://127.0.0.1:$PORT" CHARSIU_NO_PROGRESS=1
# the model's int4 step table, as charsiu-get's fetch_aclip: the published
# one, beside the test model. The first place does not answer, the second has
# a file with the right header and other bytes, the third has the table.
[ -f "$MODEL.aclip" ] || fail "no $MODEL.aclip (charsiu's release aclip-1)"
mkdir -p "$T/mirror/aclip" "$T/mirror/badaclip"
cp "$MODEL.aclip" "$T/mirror/aclip/$F.aclip"
printf 'CSACLIP2 not that table\n' > "$T/mirror/badaclip/$F.aclip"
export CHARSIU_ACLIP_URL="http://127.0.0.1:1 http://127.0.0.1:$PORT/badaclip http://127.0.0.1:$PORT/aclip"

cs pull smollm2-135m-q4 > "$T/pull.out" 2>&1 || { cat "$T/pull.out"; fail "pull"; }
grep -q 'sha256 matches' "$T/pull.out" || { cat "$T/pull.out"; fail "pull did not check the sha256"; }
[ -f "$T/home/models/$F" ] || fail "pull kept nothing"
grep -q 'and its int4 step table' "$T/pull.out" || { cat "$T/pull.out"; fail "pull did not say it fetched the step table"; }
grep -q 'is not the published step table (sha256); not used' "$T/pull.out" || { cat "$T/pull.out"; fail "a wrong step table was not refused"; }
cmp -s "$T/mirror/aclip/$F.aclip" "$T/home/models/$F.aclip" || fail "pull did not keep the step table beside the model"
grep -q "^path = $T/home/models/$F$" "$T/home/config.ini" || fail "pull did not record the model in the config"
cs pull smollm2-135m-q4 2>&1 | grep -q 'already here' || fail "a second pull fetched again"
cs list | grep -q "$F .* yes " || fail "list"

# ---- a connection that stops delivering is resumed, not waited on: the
# same pull through a server that holds the socket open twice, with the
# stall window cut to 3 s. It has to say so, resume, and pass the sha256.
mkdir -p "$T/stall"
ln -s "$MODEL" "$T/stall/$F"
cp "$T/mirror/api/models/$REPO/tree/main" "$T/stall/main"
python3 "$HERE/test/stall_server.py" "$T/stall" "$T/stall.port" &
SRV2=$!
for _ in $(seq 50); do [ -f "$T/stall.port" ] && break; sleep 0.1; done
[ -f "$T/stall.port" ] || fail "the stalling server did not start"
HF_ENDPOINT="http://127.0.0.1:$(cat "$T/stall.port")/stall2" CHARSIU_STALL_SECS=3 CHARSIU_HOME="$T/home2" \
	"$PW" -NoProfile -File "$T/bin/charsiu.ps1" pull smollm2-135m-q4 > "$T/stall.out" 2>&1 \
	|| { kill "$SRV2"; cat "$T/stall.out"; fail "a stalled pull did not finish"; }
kill "$SRV2" 2>/dev/null || true
[ "$(grep -c 'connection stalled, resuming at' "$T/stall.out")" = 2 ] || { cat "$T/stall.out"; fail "a stalled pull: expected two resumes"; }
grep -q 'connection stalled, resuming at [1-9][0-9]* MB in [0-9]* s (attempt 2,' "$T/stall.out" && grep -q '(attempt 3,' "$T/stall.out" || { cat "$T/stall.out"; fail "a stalled pull: the retry line"; }
grep -q 'sha256 matches' "$T/stall.out" || { cat "$T/stall.out"; fail "a stalled pull did not check the sha256"; }
cmp -s "$MODEL" "$T/home2/models/$F" || fail "a stalled pull kept the wrong bytes"

# ---- a two-minute outage: the connection is reset part way (curl 56) and
# nothing listens for 120 s (curl 7). The old give-up (5 tries, about a
# minute) ended the pull here; the default 5 minutes without a new byte
# has to ride it out and finish with the right sha256.
rm -f "$T/stall.port"
python3 "$HERE/test/stall_server.py" "$T/stall" "$T/stall.port" &
SRV3=$!
for _ in $(seq 50); do [ -f "$T/stall.port" ] && break; sleep 0.1; done
[ -f "$T/stall.port" ] || fail "the outage server did not start"
t0=$(date +%s)
HF_ENDPOINT="http://127.0.0.1:$(cat "$T/stall.port")/out120" CHARSIU_HOME="$T/home3" \
	"$PW" -NoProfile -File "$T/bin/charsiu.ps1" pull smollm2-135m-q4 > "$T/out.out" 2>&1 \
	|| { kill "$SRV3"; cat "$T/out.out"; fail "a pull through a two-minute outage did not finish"; }
kill "$SRV3" 2>/dev/null || true
t1=$(date +%s)
cat "$T/out.out"
[ $((t1 - t0)) -ge 120 ] || fail "the outage pull finished in $((t1 - t0)) s, before the outage was over"
grep -q 'connection dropped (curl 56)' "$T/out.out" || fail "the outage: no reset seen (curl 56)"
grep -q 'connection dropped (curl 7)' "$T/out.out" || fail "the outage: no refused connection seen (curl 7)"
grep -q 'in 20 s (attempt' "$T/out.out" || fail "the outage: the wait between tries did not reach its 20 s cap"
grep -q 'sha256 matches' "$T/out.out" || fail "the outage pull did not check the sha256"
cmp -s "$MODEL" "$T/home3/models/$F" || fail "the outage pull kept the wrong bytes"

# ---- and one that does not come back gives up in time, keeping the part:
# /dead with a 20 s give-up and 3 s stall window.
rm -f "$T/stall.port"
python3 "$HERE/test/stall_server.py" "$T/stall" "$T/stall.port" &
SRV4=$!
for _ in $(seq 50); do [ -f "$T/stall.port" ] && break; sleep 0.1; done
[ -f "$T/stall.port" ] || fail "the dead server did not start"
t0=$(date +%s)
if HF_ENDPOINT="http://127.0.0.1:$(cat "$T/stall.port")/dead" CHARSIU_STALL_SECS=3 CHARSIU_GET_GIVEUP_SECS=20 CHARSIU_HOME="$T/home4" \
	"$PW" -NoProfile -File "$T/bin/charsiu.ps1" pull smollm2-135m-q4 > "$T/dead.out" 2>&1; then
	kill "$SRV4"; cat "$T/dead.out"; fail "a pull from a dead server succeeded"
fi
kill "$SRV4" 2>/dev/null || true
t1=$(date +%s)
[ $((t1 - t0)) -le 60 ] || { cat "$T/dead.out"; fail "a dead server held the pull for $((t1 - t0)) s with a 20 s give-up"; }
grep -q 'nothing new for [0-9]* s (curl 28): giving up' "$T/dead.out" || { cat "$T/dead.out"; fail "a dead server: the give-up line"; }

# ---- a question, the quoting, bench
CHARSIU_NO_NPU_HINT=1 cs 'Name one color.' -n 8 > "$T/q.out" 2> "$T/q.err" || { cat "$T/q.err"; fail "a question"; }
[ -s "$T/q.out" ] || fail "a question printed nothing"
# without -n an answer goes on until the model ends it or the context is full,
# and says so when it is cut; it stopped at token 64 until 2026-12-30
CHARSIU_NO_NPU_HINT=1 cs 'Write a long story about the sea, in many chapters.' > "$T/q.out" 2> "$T/q.err" || { cat "$T/q.err"; fail "a long answer"; }
n=$(cat "$T/q.out" "$T/q.err" | sed -n 's/.*gen \([0-9]*\) tok in.*/\1/p' | tail -1)
[ "${n:-0}" -gt 64 ] || { cat "$T/q.out" "$T/q.err"; fail "a long answer: ${n:-no} tokens"; }
CHARSIU_NO_NPU_HINT=1 cs 'Write a long story about the sea, in many chapters.' -c 128 > "$T/q.out" 2> "$T/q.err" || { cat "$T/q.err"; fail "a small context"; }
grep -q 'the answer was cut off at [0-9]* tokens, where the context is full' "$T/q.err" || { cat "$T/q.out" "$T/q.err"; fail "a cut answer does not say so"; }
cs --show 'say "hi" now' > "$T/show.out"
grep -q -- '-p "say \\"hi\\" now" --chat -q' "$T/show.out" || { cat "$T/show.out"; fail "--show quoting"; }
grep -q -- '--cache' "$T/show.out" || fail "the weight cache is not on by default"
grep -q 'CHARSIU_NPU_KMAX=1024' "$T/show.out" && grep -q 'CHARSIU_NPU_W4_GROUP=1024' "$T/show.out" \
	|| fail "--show: the NPU variables"
CHARSIU_NPU_KMAX=512 cs --show hi | grep -q 'from the environment, not the config: CHARSIU_NPU_KMAX' \
	|| fail "an exported variable did not win over the config"
CHARSIU_NO_NPU_HINT=1 cs bench 2>/dev/null | grep -q 'gen 64 tok in' || fail "bench"

# ---- serve on a port the system picks
CHARSIU_NO_NPU_HINT=1 CHARSIU_HOME="$T/home" "$PW" -NoProfile -File "$T/bin/charsiu.ps1" serve --port 0 \
	2> "$T/serve.err" &
for _ in $(seq 120); do grep -q 'ready on' "$T/serve.err" && break; sleep 1; done
SP=$(grep -o 'ready on http://127.0.0.1:[0-9]*' "$T/serve.err" | sed 's/.*://')
[ -n "$SP" ] && [ "$SP" != 0 ] || { cat "$T/serve.err"; fail "serve did not say its port"; }
curl -fsS "http://127.0.0.1:$SP/health" | grep -q '"status":"ok"' || fail "health"
curl -fsSN "http://127.0.0.1:$SP/v1/chat/completions" \
	-d '{"messages":[{"role":"system","content":"Be brief."},{"role":"user","content":"Hello"}],"stream":true,"max_tokens":8}' \
	> "$T/sse.out"
grep -q '"delta":{"content":' "$T/sse.out" && grep -q '^data: \[DONE\]' "$T/sse.out" || fail "streaming"
timeout 1 curl -sN "http://127.0.0.1:$SP/v1/chat/completions" \
	-d '{"messages":[{"role":"user","content":"Count from 1 to 1000, one number a line."}],"stream":true,"max_tokens":2000}' >/dev/null || true
for _ in $(seq 20); do grep -q 'client hung up' "$T/serve.err" && break; sleep 1; done
grep -q 'client hung up' "$T/serve.err" || { tail "$T/serve.err"; fail "a client that left did not stop the answer"; }
pkill -f "$T/bin/charsiu_serve.exe" || true

# ---- rm keeps the model in use unless told twice, and takes its cache along
cs rm "$F" > /dev/null 2>&1 && fail "rm removed the model in use"
: > "$T/home/models/$F.wcache.pk"
cs rm -f "$F" | grep -q 'removed' || fail "rm -f"
[ ! -f "$T/home/models/$F" ] && [ ! -f "$T/home/models/$F.wcache" ] || fail "rm left a file"
[ ! -f "$T/home/models/$F.wcache.pk" ] || fail "rm left the packed weights"
[ ! -f "$T/home/models/$F.aclip" ] || fail "rm left the model's step table"

# ---- a sha256 that does not match deletes the download
sed -i "s/$SHA/$(printf '%064d' 0)/" "$T/mirror/api/models/$REPO/tree/main"
cs pull smollm2-135m-q4 > "$T/bad.out" 2>&1 && fail "a wrong sha256 was accepted"
grep -qF "$HF_ENDPOINT publishes 0000" "$T/bad.out" || { cat "$T/bad.out"; fail "the mismatch message"; }
ls "$T/home/models" | grep -q . && fail "a download with a wrong sha256 was kept"

# ---- the installer's dry run, three ways in
export LOCALAPPDATA="$T/la" TEMP="$T/tmp" PROCESSOR_ARCHITECTURE=ARM64
"$PW" -NoProfile -File "$T/bin/charsiu-install.ps1" --dry-run > "$T/i1.out" 2>&1 || { cat "$T/i1.out"; fail "installer -File"; }
(cd "$T/bin" && CHARSIU_INSTALL_ARGS=--dry-run "$PW" -NoProfile -Command 'Get-Content ./charsiu-install.ps1 -Raw | iex') \
	> "$T/i2.out" 2>&1 || { cat "$T/i2.out"; fail "installer through iex"; }
(cd "$T/bin" && CHARSIU_INSTALL_FAKE_NPU=1 "$PW" -NoProfile -Command '& ([scriptblock]::Create((Get-Content ./charsiu-install.ps1 -Raw))) -DryRun --driver') \
	> "$T/i3.out" 2>&1 || { cat "$T/i3.out"; fail "installer through a scriptblock"; }
for f in i1 i2 i3; do
	grep -q 'DRY RUN. Nothing above was done' "$T/$f.out" || { cat "$T/$f.out"; fail "$f: no dry run summary"; }
	grep -q 'would download https://github.com/gahingwoo/woa-rockchip-npu/releases/latest/download/charsiu-windows-arm64.zip' "$T/$f.out" \
		|| fail "$f: no package download"
done
grep -q 'would pnputil /add-driver' "$T/i3.out" && grep -q 'stage only' "$T/i3.out" || fail "--driver dry run"
grep -q 'ConfigFlags |= 0x20' "$T/i3.out" || fail "--driver does not mark the device for reinstall"
grep -q 'would set UserAccess = 1 in .*, as SYSTEM' "$T/i3.out" || fail "ordinary users are not given the NPU by default"
(cd "$T/bin" && CHARSIU_INSTALL_FAKE_NPU=1 "$PW" -NoProfile -File ./charsiu-install.ps1 --dry-run --admin-only) > "$T/i4.out" 2>&1 \
	|| { cat "$T/i4.out"; fail "--admin-only"; }
grep -q 'UserAccess = 1' "$T/i4.out" && fail "--admin-only still gives ordinary users the NPU"
grep -q 'administrators only (UserAccess = 0)' "$T/i4.out" || fail "--admin-only"
[ -z "$(ls "$T/la")" ] || fail "a dry run wrote into LOCALAPPDATA"

echo "FRONTDOOR: PASS"
