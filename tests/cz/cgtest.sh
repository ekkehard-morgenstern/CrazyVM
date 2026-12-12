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

# End-to-end tests of Cz code generation (08-language.md §10, milestone 4).
#
#   tests/cz/cgtest.sh BUILD FILE.cz...        compile and check each file
#   tests/cz/cgtest.sh --fill FILE.cz...       fill in "=> ?" from the host compiler
#
# Each FILE.cz carries its expectations in comments:
#
#   //! call f(1, 2) => 3      checked against the host C compiler too
#   //!v call g(1) => trap DIV_ZERO     for the VM only (traps, imports, strings ...)
#   //!n                       the file is not C-compatible: no host check
#
# "call" lines use the syntax of cvm-test (tools/cvm-test.c). A file is
# (the host compiler runs at -O1: gcc 12 at -O0 turns -(INT_MIN / d) into INT_MIN / -d, which traps for d = 1)
# compiled to BUILD/czrun/FILE.s with czc -S, the expectations are appended as
# ";!" lines, and the result is assembled, verified and run by cvm-test in
# both memory profiles. "make test-aot" and "make test-jit" run the same
# files through cvm2asm's translation and the JIT. With HOST=0 the host
# compiler is not used; CZRUN_ONLY=1 stops after writing the .s files.
set -e
ulimit -c 0
fill=0
if [ "$1" = "--fill" ]; then fill=1; shift; B=build; else B=$1; shift; fi
D=$B/czrun
CC_HOST=${CC_HOST:-cc}
mkdir -p "$D"
TMPDIR=${TMPDIR:-/tmp}
t=$TMPDIR/cgtest.$$
trap 'rm -f $t.c $t.bin $t.out' EXIT
n=0; bad=0

# host C program for the "//! call" lines of $1: prints (fill) or compares
hostprog() {
    echo '#include "tests/cz/compat.h"'
    echo "#include \"$1\""
    echo 'int main(void) { int bad = 0; long long r; (void)r; (void)bad;'
    awk -v fill="$2" '
        /^\/\/! call / {
            line = substr($0, 10)
            i = index(line, " => ")
            call = substr(line, 1, i - 1); want = substr(line, i + 4)
            if (fill) printf "printf(\"%%lld\\n\", (long long)(%s));\n", call
            else printf "r = (long long)(%s); if (r != (long long)(%s)) { printf(\"%%s: got %%lld, want %%lld\\n\", \"%s\", r, (long long)(%s)); bad = 1; }\n", call, want, call, want
        }' "$1"
    echo 'return bad; }'
}

for f in "$@"; do
    case $(basename "$f") in err_*) continue;; esac
    name=$(basename "$f" .cz)
    if [ $fill = 1 ]; then
        hostprog "$f" 1 > $t.c
        $CC_HOST -O1 -std=gnu2x -funsigned-char -fwrapv -w -I. -o $t.bin $t.c
        timeout 30 $t.bin > $t.out
        awk -v out=$t.out '
            /^\/\/! call .* => \?$/ { getline v < out; sub(/\?$/, v); print; next }
            /^\/\/! call / { getline v < out }
            { print }' "$f" > $t.new
        cp $t.new "$f"; rm -f $t.new
        continue
    fi
    if ! "$B/czc" -S -I lib -o "$D/$name.s" "$f" 2> $t.out; then cat $t.out; bad=$((bad + 1)); continue; fi
    if grep -q error: $t.out; then cat $t.out; fi
    sed -n -e 's|^//! call |;! call |p' -e 's|^//!v call |;! call |p' "$f" >> "$D/$name.s"
    n=$((n + 1))
    if [ "${HOST:-1}" = 1 ] && ! grep -q '^//!n' "$f" && grep -q '^//! call' "$f"; then
        hostprog "$f" 0 > $t.c
        if ! $CC_HOST -O1 -std=gnu2x -funsigned-char -fwrapv -w -I. -o $t.bin $t.c 2> $t.out; then
            echo "FAIL: $f does not compile as C:"; head -n 20 $t.out; bad=$((bad + 1)); continue
        fi
        if ! timeout 30 $t.bin > $t.out; then
            echo "FAIL: $f differs from the host compiler:"; cat $t.out; bad=$((bad + 1))
        fi
    fi
done
[ $fill = 1 ] && exit 0
[ $bad = 0 ] || exit 1
if [ "${CZRUN_ONLY:-0}" != 1 ]; then
    CVM_TEST_NO_CORE=1 "$B/cvm-test" $(for f in "$@"; do case $(basename "$f") in err_*) ;; *) echo "$D/$(basename "$f" .cz).s";; esac; done)
fi
echo "czrun: $n file(s) checked against the host compiler and the VM"
