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

# Compile tests/cz/hello/hello.cz, run it in the interpreter (both profiles) and the JIT, compare the output.
#   tests/cz/hello.sh BUILD
set -e
ulimit -c 0
B=$1
for f in tests/cz/hello/*.cz; do
    n=$(basename "$f" .cz)
    "$B/czc" -S -I lib -o "$B/cz_$n.s" "$f"
    opts="--profile native|--profile sandbox|--jit"
    grep -q "^#pragma cvm profile sandbox" "$f" && opts="--profile sandbox|--profile sandbox --jit"
    IFS="|"
    for opt in $opts; do
        IFS=" "; "$B/cvm-run" $opt "$B/cz_$n.s" > "$B/cz_$n.out"
        cmp -s "$B/cz_$n.out" "tests/cz/hello/$n.out" || { echo "FAIL: $f ($opt) prints:"; cat "$B/cz_$n.out"; exit 1; }
        IFS="|"
    done
    IFS=" "
done
echo "czhello: ok"
