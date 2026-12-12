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

# Check lib/sb.cz's sb_put_f64 against the host's printf on random values (milestone 6).
#   tests/cz/libfmt.sh BUILD [SEEDS]
# Values like 2.25 with one digit are exact binary ties; both sides round them to even.
set -e
ulimit -c 0
B=$1; N=${2:-5}
TMPDIR=${TMPDIR:-/tmp}
${CC_HOST:-cc} -O1 -w -o "$B/gen_czfmt" tests/gen_czfmt.c -lm
for s in $(seq 1 "$N"); do
    "$B/gen_czfmt" "$s" 400 "$B/czfmt$s.cz" "$B/czfmt$s.want"
    "$B/czc" -S -I lib -o "$B/czfmt$s.s" "$B/czfmt$s.cz"
    for opt in "--profile native" "--jit"; do
        "$B/cvm-run" $opt "$B/czfmt$s.s" > "$B/czfmt$s.got"
        cmp -s "$B/czfmt$s.got" "$B/czfmt$s.want" || { echo "FAIL: float formatting differs from printf (seed $s, $opt):"; diff "$B/czfmt$s.got" "$B/czfmt$s.want" | head; exit 1; }
    done
done
echo "czlib: float formatting agrees with printf ($N seeds x 400 values)"
