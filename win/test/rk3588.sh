#!/bin/sh
# rk3588.sh - what charsiu.ps1 sets for a plain run on an RK3588
#
# The NPU is a stand-in for Windows' device list; `--show` prints the
# environment and the command instead of running it. No model, no board.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
PW=${PWSH:-pwsh}
T=$(mktemp -d)
SRV=""
trap '[ -z "$SRV" ] || kill "$SRV" 2>/dev/null || true; rm -rf "$T"' EXIT
fail() { echo "RK3588 FAIL: $*" >&2; sed 's/^/  /' "$T/out" "$T/err" >&2 || true; exit 1; }
mkdir -p "$T/bin" "$T/home/models" "$T/srv"
cp "$HERE/charsiu.ps1" "$HERE/config.ini" "$T/bin/"; : > "$T/bin/zoo.txt"
for e in charsiu_serve charsiu_run charsiu_check; do printf '#!/bin/sh\necho "ARGS $*"\n' > "$T/bin/$e.exe"; chmod +x "$T/bin/$e.exe"; done
# listed: a table is published; other: none is; qwen: the same name in another case
printf 'listed.gguf\nQwen2.5-X.gguf\n' > "$T/bin/aclip.txt"
printf 'CSACLIP2 a table\n' > "$T/srv/listed.gguf.aclip"
PORT=$((20000 + $$ % 20000))
(cd "$T/srv" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1) &
SRV=$!
i=0; until python3 -c "import socket; socket.create_connection(('127.0.0.1', $PORT), 1)" 2>/dev/null; do
	i=$((i + 1)); [ "$i" -lt 50 ] || { echo "no server" >&2; exit 1; }; sleep 0.2; done
cat > "$T/run.ps1" <<'P'
param([string]$Soc)
function global:Get-CimInstance { param($ClassName, $Class, [Parameter(ValueFromRemainingArguments = $true)]$Rest)
    [pscustomobject]@{ DeviceID = "ACPI\RKCP$Soc\0"; ConfigManagerErrorCode = 0; Status = 'OK'; DriverVersion = '1'; InfName = 'x' } }
& $env:T_PS1 @args
P
# show SOC CONFIG MODEL [NAME=VALUE...]: the environment line into $T/out
show() {
	soc=$1; printf '%b' "$2" > "$T/home/config.ini"; m=$3; shift 3
	env CHARSIU_HOME="$T/home" CHARSIU_NO_NPU_HINT=1 CHARSIU_ACLIP_URL="http://127.0.0.1:$PORT" T_PS1="$T/bin/charsiu.ps1" "$@" \
		"$PW" -NoProfile -File "$T/run.ps1" "$soc" run "$T/home/models/$m" --show "hi there" > "$T/out" 2> "$T/err" || fail "exit $?"
}
has() { grep -q "\b$1\b" "$T/out" || fail "$2: no $1"; }
hasnt() { if grep -q "\b$1" "$T/out"; then fail "$2: $1"; fi; }
for m in listed other qwen2.5-x; do : > "$T/home/models/$m.gguf"; done

show 3588 '[npu]\nenable = yes\n' listed.gguf
[ -f "$T/home/models/listed.gguf.aclip" ] || fail "the published table was not fetched before the run"
has CHARSIU_NPU3588_CORES=3 "a plain run"; has CHARSIU_WIN_OWN_CORE=1 "a plain run"; hasnt CHARSIU_NPU_W4V "a model with its table"; hasnt CHARSIU_NPU3588_W4 "a model with its table"
hasnt CHARSIU_NPU3588_CPU_FRAC "a plain run"; grep -q '4-bit weights if' "$T/out" "$T/err" || fail "nothing says 4-bit"
echo "ok  3 cores, the table fetched, 4-bit left to charsiu, the NPU answers"
for m in other qwen2.5-x; do
	show 3588 '[npu]\nenable = yes\n' $m.gguf
	has CHARSIU_NPU_W4V=0 "$m, no table"; has CHARSIU_NPU3588_W4=0 "$m, no table"; has CHARSIU_NPU3588_CORES=3 "$m"
	[ "$(cat "$T/out" "$T/err" | grep -c '8-bit weights, which are slower')" = 1 ] || fail "$m: not one line that says why"
	[ ! -e "$T/home/models/$m.gguf.aclip" ] || fail "$m: a table that is not its own"
done
echo "ok  no table: 8-bit, one line that says why"
show 3588 '[npu]\nweights = int8\n' listed.gguf; has CHARSIU_NPU_W4V=0 "weights = int8"
show 3588 '[npu]\nanswer_on = cpu\n' listed.gguf; has CHARSIU_NPU3588_CPU_FRAC=1 "answer_on = cpu"; has CHARSIU_NPU3588_CORES=3 "answer_on = cpu"
show 3588 '[npu]\nanswer_on = gpu\n' listed.gguf; hasnt CHARSIU_NPU3588_CPU_FRAC "answer_on = gpu"
echo "ok  weights = int8, answer_on = cpu, a wrong value"
f=qwen3-0.6b-q4_0; : > "$T/home/models/$f.gguf"
show 3588 '' $f.gguf; has CHARSIU_NPU_W4V=0 "$f"; has CHARSIU_NPU3588_W4=0 "$f"; has CHARSIU_NPU3588_CORES=3 "$f"
[ "$(cat "$T/out" "$T/err" | grep -c 'answers better with them')" = 1 ] || fail "$f: not one line that says why"
printf 'CSACLIP2 a table\n' > "$T/home/models/$f.gguf.aclip"
show 3588 '' $f.gguf; has CHARSIU_NPU_W4V=0 "$f with its table"
show 3588 '[npu]\nweights = int4\n' $f.gguf; hasnt CHARSIU_NPU_W4V "$f, weights = int4"; hasnt CHARSIU_NPU3588_W4 "$f, weights = int4"
show 3588 '' $f.gguf CHARSIU_NPU3588_W4=1; hasnt CHARSIU_NPU3588_W4=0 "$f, a caller's own"
show 3576 '' $f.gguf; has CHARSIU_NPU_W4V=1 "$f on an RK3576"
echo "ok  RK3588: the model that answers better with 8-bit weights"
show 3588 '' listed.gguf CHARSIU_NPU3588_CORES=1; hasnt CHARSIU_NPU3588_CORES=3 "a caller's own core count"
show 3576 '[npu]\nanswer_on = cpu\n' listed.gguf; hasnt CHARSIU_NPU3588 "an RK3576"; hasnt CHARSIU_WIN_OWN_CORE "an RK3576"
echo "ok  a caller's own value, and nothing of this on an RK3576"
show 3576 '' listed.gguf; has CHARSIU_MEM_SHARE=60 "an RK3576"; hasnt CHARSIU_MEM_MARGIN_MB "an RK3576"
show 3576 '' listed.gguf CHARSIU_MEM_SHARE=0; hasnt CHARSIU_MEM_SHARE=60 "a caller's own"
show 3588 '' listed.gguf; hasnt CHARSIU_MEM_SHARE "an RK3588"
show 3576 '' listed.gguf; has CHARSIU_NPU_INT8_LAYERS=none "an RK3576, no setting"; has CHARSIU_NPU_W4V=1 "an RK3576"
show 3576 '[npu]\naccurate = yes\n' listed.gguf; hasnt CHARSIU_NPU_INT8_LAYERS "accurate = yes"
show 3576 '' listed.gguf CHARSIU_ACCURATE=1; hasnt CHARSIU_NPU_INT8_LAYERS "CHARSIU_ACCURATE=1"
show 3576 '[npu]\naccurate = yes\n' listed.gguf CHARSIU_ACCURATE=0; has CHARSIU_NPU_INT8_LAYERS=none "CHARSIU_ACCURATE=0 over the config"
show 3576 '' listed.gguf CHARSIU_NPU_INT8_LAYERS=0-1; hasnt CHARSIU_NPU_INT8_LAYERS=none "a caller's own layers"
show 3588 '' listed.gguf; hasnt CHARSIU_NPU_INT8_LAYERS "an RK3588"
echo "ok  RK3576: all 4-bit, accurate = yes, the caller's own"
show 3576 '' other.gguf; hasnt CHARSIU_NPU_INT8_LAYERS "no table"; has CHARSIU_NPU_W4V=1 "no table"; hasnt CHARSIU_ACLIP_SELFCAL "no table"
show 3576 '[npu]\naccurate = no\n' other.gguf; has CHARSIU_NPU_INT8_LAYERS=none "no table, accurate = no"
printf 'CSACLIP2 a table\n' > "$T/home/models/qwen2.5-x.gguf.aclip"
show 3576 '' qwen2.5-x.gguf; hasnt CHARSIU_NPU_INT8_LAYERS "a Qwen2 with a table"; rm "$T/home/models/qwen2.5-x.gguf.aclip"
echo "ok  RK3576: charsiu's 8-bit layers for a model without a table, and for a Qwen2"
for v in yes auto; do show 3576 "[npu]\naclip_selfcal = $v\n" other.gguf; hasnt CHARSIU_ACLIP_SELFCAL "aclip_selfcal = $v"; done
show 3576 '[npu]\naclip_selfcal = always\n' other.gguf; has CHARSIU_ACLIP_SELFCAL=1 "aclip_selfcal = always"
show 3576 '[npu]\naclip_selfcal = no\n' other.gguf; has CHARSIU_ACLIP_SELFCAL=0 "aclip_selfcal = no"
echo "ok  aclip_selfcal: only always and no are a choice"
# the models charsiu's chat check fails at all 4-bit keep the 8-bit layers, and the user wins both ways
for f in gemma-3-1b-it-Q4_0 Qwen3-0.6B-Q8_0 smollm2-1.7b-instruct-q4_0; do
	: > "$T/home/models/$f.gguf"; printf 'CSACLIP2 a table\n' > "$T/home/models/$f.gguf.aclip"
	show 3576 '' $f.gguf; hasnt CHARSIU_NPU_INT8_LAYERS "$f"; has CHARSIU_NPU_W4V=1 "$f"
	show 3576 '[npu]\naccurate = no\n' $f.gguf; has CHARSIU_NPU_INT8_LAYERS=none "$f, accurate = no"
	show 3576 '' $f.gguf CHARSIU_ACCURATE=0; has CHARSIU_NPU_INT8_LAYERS=none "$f, CHARSIU_ACCURATE=0"
	show 3576 '[npu]\naccurate = no\n' $f.gguf CHARSIU_ACCURATE=1; hasnt CHARSIU_NPU_INT8_LAYERS "$f, CHARSIU_ACCURATE=1 over the config"
done
f=Llama-3.2-1B-Instruct-Q4_0; : > "$T/home/models/$f.gguf"; printf 'CSACLIP2 a table\n' > "$T/home/models/$f.gguf.aclip"
show 3576 '' $f.gguf; has CHARSIU_NPU_INT8_LAYERS=none "$f"
echo "ok  RK3576: the models that need the 8-bit layers, and one that does not"
# Windows has no HOME, or one without .cache: charsiu needs a folder to remember a model's checksum in
show 3576 '' listed.gguf XDG_CACHE_HOME=; has "XDG_CACHE_HOME=$T/home/cache" "whatever HOME is"; [ -d "$T/home/cache/charsiu" ] || fail "no folder for the checksums"
show 3576 '' listed.gguf XDG_CACHE_HOME=/tmp/mine; has XDG_CACHE_HOME=/tmp/mine "a caller's own XDG_CACHE_HOME"
echo "ok  a folder for the checksums"
echo "RK3588 PASS"
