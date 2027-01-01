#!/bin/sh
# int4test.sh CHARSIU_RUN MODEL.gguf - int4_prepare.c, on Linux
#
# CHARSIU_RUN is port/build/host/charsiu_run-int4: charsiu_run with
# int4_prepare.c in front of llama_load, on the in-memory driver as an RK3576
# (it computes nothing). MODEL.gguf.aclip, the published step table, has to be
# beside MODEL. A stand-in for charsiu_calibrate copies it, so what is tested
# is who gets a table, who does without, and what is said.
#
# Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
# SPDX-License-Identifier: GPL-2.0-only
set -eu
RUN=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
M0=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
[ -f "$M0.aclip" ] || { echo "INT4 FAIL: no $M0.aclip" >&2; exit 1; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail() { echo "INT4 FAIL: $*" >&2; [ -f "$T/e" ] && tail -40 "$T/e" >&2; exit 1; }
M=$T/m/$(basename "$M0"); mkdir "$T/m"; ln -s "$M0" "$M"
MD5=$(md5sum "$M0" | cut -d' ' -f1)
OWN=$T/tables/$(basename "$M0").$MD5.aclip

cat > "$T/cal" <<EOF
#!/bin/sh
echo "\$*" >> "$T/called"
[ ! -f "$T/bad" ] || exit 3
mkdir -p "\$(dirname "\$3")" && cp "$M0.aclip" "\$3"
EOF
chmod +x "$T/cal"
export HOME="$T" CHARSIU_ACLIP_DIR="$T/tables" CHARSIU_CALIBRATE="$T/cal" CHARSIU_DETAILS=1
export CHARSIU_NPU=1 CHARSIU_NPU_QUANT=1 CHARSIU_NPU_W4V=1 CHARSIU_NPU_KMAX=1024 CHARSIU_NPU_W4_GROUP=1024
export CHARSIU_NO_WCACHE=1 CHARSIU_MEM_AVAIL_MB=6000

# run NAME [VAR=VALUE...]: one short question
run() {
	what=$1; shift
	: > "$T/called"
	env "$@" timeout 600 "$RUN" "$M" -c 256 -t 4 -n 6 -p 'The capital of France is' 2> "$T/e" | sed '/^\[/d' > "$T/o" || true     # the answer, without the [statistics]
}
says() { grep -qF "$1" "$T/e" || fail "$what: did not say '$1'"; }
silent() { ! grep -qF "$1" "$T/e" || fail "$what: said '$1'"; }
made() { [ -s "$T/called" ]; }

NT='int4 without a step table'
run 'nothing said'
says "$NT"; made && fail "$what: started the calibration"
run 'tables off' CHARSIU_ACLIP_SELFCAL=0
says "$NT"; made && fail "$what: started the calibration"
run 'nothing said, 4 GB' CHARSIU_MEM_AVAIL_MB=300
made && fail "$what: started the calibration"
echo "ok  no table, nobody asked for one: charsiu does without"

run 'no room for a table' CHARSIU_ACLIP_SELFCAL=1 CHARSIU_MEM_AVAIL_MB=300
says 'making one takes about'; made && fail "$what: started the calibration"
touch "$T/bad"
run 'a calibration that fails' CHARSIU_ACLIP_SELFCAL=1
made || fail "$what: not started"
says 'did not finish (status 3)'; says "$NT"
rm "$T/bad"
run 'no calibrator' CHARSIU_ACLIP_SELFCAL=1 CHARSIU_CALIBRATE="$T/none"
says 'could not start (No such file or directory)'; says "put this model's step table at $OWN"; says "$NT"
echo "ok  a calibration that cannot start or fails: why, and without"

run 'plain, as asked' CHARSIU_NPU_W4_ACLIP=0
says 'plain int4 steps, as asked for'; made && fail "$what: started the calibration"
echo "ok  plain int4 only when asked for, and said"

export CHARSIU_ACLIP_SELFCAL=1
run 'first run'
made || fail "$what: no calibration"
says 'making one now, once'; says "int4 steps from this model's own calibration ($OWN)"; silent 'int8 weights on the NPU'
run 'second run' CHARSIU_MEM_AVAIL_MB=6000
made && fail "$what: calibrated again"
says "int4 steps from this model's own calibration ($OWN)"
echo "ok  the first run makes the table, the second finds it"

rm "$OWN"
{ printf 'CSACLIP2\050\000\000\000'; printf 'md5=%032d size=1' 0; } > "$M.aclip"
run "another file's table beside it"
made || fail "$what: no calibration"
silent 'the int4 steps stay plain'
cp "$M0.aclip" "$M.aclip"; rm "$OWN"
run 'the published table'
made && fail "$what: calibrated"
says "int4 steps chosen by calibration ($M.aclip)"
echo "ok  the published table is used; another file's is not"

unset CHARSIU_ACLIP_SELFCAL
run 'the published table, nothing said'
made && fail "$what: calibrated"
says "int4 steps chosen by calibration ($M.aclip)"

run 'no NPU' CHARSIU_NPU=0 CHARSIU_NPU_QUANT=0 CHARSIU_NPU_W4V=0
silent 'step table'
echo "INT4 PASS"
