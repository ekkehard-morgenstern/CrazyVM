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

# Random differential test of Cz code generation (milestone 4):
#
#   tests/cz/fuzzcg.sh BUILD SEEDS [FUNCTIONS [EXTRA_DEPTH]]
#
# For seeds 1..SEEDS, tests/gen_czprog.c writes a random program; the host C
# compiler fills in the expected results (tests/cz/cgtest.sh --fill); czc
# compiles it and cvm-test runs it in both memory profiles. The programs are
# left in BUILD/czfuzz/ (fzN.cz, fzN.s) for "make test-aot" and "make
# test-jit" to run through translated code and the JIT as well.
set -e
B=$1; SEEDS=$2; NF=${3:-12}; DEEP=${4:-0}
D=$B/czfuzz
rm -rf "$D"; mkdir -p "$D"
TMPDIR=${TMPDIR:-/tmp}
${CC_HOST:-cc} -O1 -w -o "$D/gen_czprog" tests/gen_czprog.c
i=1
files=
while [ $i -le "$SEEDS" ]; do
    "$D/gen_czprog" $i "$NF" "$DEEP" > "$D/fz$i.cz"
    files="$files $D/fz$i.cz"
    i=$((i + 1))
done
tests/cz/cgtest.sh --fill $files
mkdir -p "$B/czrun"
HOST=0 tests/cz/cgtest.sh "$B" $files
echo "czfuzz: $SEEDS program(s) of $NF function(s) agree with the host compiler"
