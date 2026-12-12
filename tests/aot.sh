#!/bin/sh
#    CrazyVM - A VM that doesn't want to be a VM
#    Copyright (C) 2026  Ekkehard Morgenstern
#
#    This program is free software: you can redistribute it and/or modify
#    it under the terms of the GNU General Public License as published by
#    the Free Software Foundation, either version 3 of the License, or
#    (at your option) any later version.
#
#    This program is distributed in the hope that it will be useful,
#    but WITHOUT ANY WARRANTY; without even the implied warranty of
#    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#    GNU General Public License for more details.
#
#    You should have received a copy of the GNU General Public License
#    along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
#    CONTACT INFO:
#        E-Mail: ekkehard@ekkehardmorgenstern.de
#        Mail: Ekkehard Morgenstern, Mozartstr. 1, D-76744 Woerth am Rhein,
#              Germany, Europe

# Differential tests of cvm2asm (06 §9):
#  1. translate every conformance file in both profiles, link all images
#     into one cvm-test binary and run the suite with translated code
#     required (-t aot);
#  2. random programs (tests/fuzz_aot.c): translate, link, and compare
#     every byte of state with the interpreter.
# Usage: tests/aot.sh BUILD "CC CFLAGS" SEEDS FILE.s...
set -e
B=$1; CC=$2; SEEDS=$3; shift 3
D=${B:?usage: tests/aot.sh BUILD "CC CFLAGS" SEEDS FILE.s...}/aot
rm -rf "$D"; mkdir -p "$D"
CVM_TEST_NO_CORE=1; export CVM_TEST_NO_CORE

translate() {   # FILE.s NAME [--auto-poll]  ->  $D/NAME.{native,sandbox}.o
    for p in native sandbox; do
        "$B/cvm2asm" --profile $p $3 -o "$D/$2.$p.s" "$1"
        ${CC%% *} -c "$D/$2.$p.s" -o "$D/$2.$p.o"
    done
}

objs=
for f in "$@"; do
    case $(basename "$f") in err_*) continue;; esac
    n=$(basename "$f" .s)
    if grep -q '^;! auto_poll' "$f"; then translate "$f" "$n" --auto-poll; else translate "$f" "$n"; fi
    objs="$objs $D/$n.native.o $D/$n.sandbox.o"
done
$CC tools/cvm-test.c $objs "$B/libcvm.a" -lm -pthread -o "$D/cvm-test-aot"
"$D/cvm-test-aot" -t aot "$@"

$CC tests/fuzz_aot.c "$B/libcvm.a" -lm -pthread -o "$D/fuzz_gen"
seed=1
while [ $seed -le "$SEEDS" ]; do
    "$D/fuzz_gen" gen $seed 20 80 > "$D/fuzz$seed.s"
    translate "$D/fuzz$seed.s" fuzz$seed
    $CC tests/fuzz_aot.c "$D/fuzz$seed.native.o" "$D/fuzz$seed.sandbox.o" \
        "$B/libcvm.a" -lm -pthread -o "$D/fuzz_run"
    "$D/fuzz_run" run "$D/fuzz$seed.s"
    seed=$((seed + 1))
done
