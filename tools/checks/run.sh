#!/usr/bin/env bash
#
# Every check that needs neither Windows nor a board.
#
#   tools/checks/run.sh             all of them, a few seconds
#   tools/checks/run.sh inf script  those whose name has one of the words
#
# Needs bash, python3 and gcc. The same script runs for every push and pull
# request (.github/workflows/quick-checks.yml).
#
# SPDX-License-Identifier: GPL-2.0-only
#
set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.." || exit 1
export PYTHONDONTWRITEBYTECODE=1
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
WORDS=("$@")
names=() results=() times=() failed=0

run() {     # name, command...
    local name="$1" start result=ok w hit=0
    shift
    for w in ${WORDS[@]+"${WORDS[@]}"}; do [[ "$name" == *"$w"* ]] && hit=1; done
    [ "${#WORDS[@]}" -eq 0 ] || [ "$hit" = 1 ] || return 0
    start=$(date +%s%N)
    "$@" >"$OUT/log" 2>&1 || { result=FAIL; failed=1; }
    names+=("$name") results+=("$result")
    times+=("$(( ($(date +%s%N) - start) / 1000000 ))")
    echo "== $name: $result"
    if [ "$result" = FAIL ]; then
        tail -n 200 "$OUT/log"
        echo "   again: tools/checks/run.sh $name"
    else
        grep -E '^known:' "$OUT/log"
    fi
    return 0
}

both() { python3 "$1" --selftest && python3 "$@"; }

tool() {    # program, extra flags and files, "--", arguments
    local exe="$OUT/$1"
    local cc=()
    shift
    while [ "$1" != -- ]; do cc+=("$1"); shift; done
    shift
    [ -x "$exe" ] || gcc -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -pedantic -Iinclude \
        -o "$exe" tools/rknputest/main.c ${cc[@]+"${cc[@]}"} || return 1
    "$exe" "$@"
}
FAKE=(rknputest-fake -DRKNPU_FAKE_DEVICE tools/rknputest/fakedev.c -lpthread --)

K="--known tools/checks/known.txt"
# shellcheck disable=SC2086
{
run inf-files   both tools/checks/inf.py $K drivers
run scripts     both tools/checks/scripts.py $K tools drivers win
run interrupts  both tools/checks/isr.py $K --root NmInterruptRoutine drivers
run cert-dates  both tools/checks/cert.py
}
run interface   tool rknputest -- selftest
run jobs        tool "${FAKE[@]}" m3 --iters 2 --map
run two-devices tool "${FAKE[@]}" m6 --iters 8 --mb 128

{
    echo
    echo "| test | result | seconds |"
    echo "| --- | --- | --- |"
    for i in "${!names[@]}"; do
        printf '| %s | %s | %d.%d |\n' "${names[$i]}" "${results[$i]}" "$((times[i] / 1000))" "$((times[i] % 1000 / 100))"
    done
} | tee -a "${GITHUB_STEP_SUMMARY:-/dev/null}"
[ "${#names[@]}" -gt 0 ] || { echo "no test of that name"; exit 1; }
exit "$failed"
