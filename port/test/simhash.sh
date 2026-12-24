#!/bin/sh
# simhash.sh MODEL TEXT LINUX_SIM PORT_SIM [N]
#
# The same model and text on the simulated RK3588, twice: through charsiu's
# own desk build (LINUX_SIM, external/charsiu build/charsiu_ppl_r88sim, where
# the backend calls the simulator itself and no device layer is involved),
# and through this port's device layer on the in-memory driver with the
# simulator behind it (PORT_SIM, port/build/host/charsiu_ppl-sim). The logits
# hash must be the same, with int8 weights (w8a8) and with int4 (W4A8, which
# needs MODEL.aclip beside the model), and the two modes must not be the
# same as each other. Nothing here is a speed.
#
# SPDX-License-Identifier: GPL-2.0-only
set -eu
M=$1
T=$2
LIN=$3
WIN=$4
N=${5:-6}
OUT=${SIMHASH_OUT:-.}

fail() { echo "SIMHASH FAIL: $*" >&2; exit 1; }
[ -f "$M" ] || fail "no model $M"
[ -f "$M.aclip" ] || fail "no step table $M.aclip (int4 needs it)"

hash_of() { grep -a -o 'logits fnv64 [0-9a-f]*' "$1" | tail -n 1 | cut -d' ' -f3; }

for w in 0 1; do
	name=$([ "$w" = 1 ] && echo int4 || echo int8)
	env CHARSIU_SOC=rk3588 CHARSIU_NPU=1 CHARSIU_NPU_QUANT=1 CHARSIU_NPU_LOCK=0 \
		CHARSIU_NPU3588_W4="$w" CHARSIU_NPU_W4V="$w" \
		"$LIN" "$M" "$T" -n "$N" > "$OUT/simhash-linux-$name.txt" 2>&1 \
		|| { tail -n 20 "$OUT/simhash-linux-$name.txt"; fail "charsiu's own simulator build, $name"; }
	env RKNPU_FAKE_SOC=3588 CHARSIU_NPU=1 CHARSIU_NPU_QUANT=1 CHARSIU_NPU_LOCK=0 \
		CHARSIU_NPU3588_W4="$w" CHARSIU_NPU_W4V="$w" \
		"$WIN" "$M" "$T" -n "$N" > "$OUT/simhash-port-$name.txt" 2>&1 \
		|| { tail -n 20 "$OUT/simhash-port-$name.txt"; fail "the port's device layer on the simulator, $name"; }
	a=$(hash_of "$OUT/simhash-linux-$name.txt")
	b=$(hash_of "$OUT/simhash-port-$name.txt")
	[ -n "$a" ] || fail "$name: charsiu's own build printed no logits hash"
	[ "$a" = "$b" ] || fail "$name: logits fnv64 $a from charsiu's own simulator build, ${b:-none} through the port's device layer"
	grep -a -q "rk3588 $name weights" "$OUT/simhash-port-$name.txt" \
		|| fail "$name: the run through the port does not say 'rk3588 $name weights'"
	grep -a -q ' 0 refused to the CPU' "$OUT/simhash-port-$name.txt" \
		|| fail "$name: tensors were refused to the CPU through the port"
	echo "simhash: $name logits fnv64 $a, the same through the port's device layer"
	eval "h$w=\$a"
done
# shellcheck disable=SC2154
[ "$h0" != "$h1" ] || fail "int8 and int4 gave the same hash $h0: int4 was not on"
echo "SIMHASH OK"
