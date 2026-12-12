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

# Dumps of the Cz compiler against expected output (08-language.md §10).
#
#   tests/cz/dump.sh --dump-tokens build/czc tests/cz/lex/*.cz
#   tests/cz/dump.sh --dump-ast    build/czc tests/cz/parse/*.cz
#   tests/cz/dump.sh --dump-typed  build/czc tests/cz/sema/*.cz     (X.typed)
#   tests/cz/dump.sh --dump-types  build/czc tests/cz/sema/*.cz     (X.types)
#   tests/cz/dump.sh -S            build/czc tests/cz/cgerr/*.cz    (X.asm; X.out for err_*)
#
# For each file X.cz, "czc MODE X.cz" (messages first, then the dump, then
# the exit status) must equal X.out (X.typed or X.types for the two modes
# of semantic analysis). A file whose first line has "// cpp:"
# is run through "cpp -undef -nostdinc" first; it is skipped if there is no
# cpp. With UPDATE=1 the .out files are written instead: read every changed
# line before keeping them.
mode=$1; czc=$2; shift 2
fail=0; n=0; skipped=0
tmp=${TMPDIR:-/tmp}/czdump.$$
for f in "$@"; do
    case $mode in
        --dump-typed) want=${f%.cz}.typed ;;
        --dump-types) want=${f%.cz}.types ;;
        -S) case $(basename "$f") in err_*) want=${f%.cz}.out ;; *) want=${f%.cz}.asm ;; esac ;;
        *) want=${f%.cz}.out ;;
    esac
    if head -n 1 "$f" | grep -q '// cpp:'; then
        if ! command -v cpp >/dev/null 2>&1; then skipped=$((skipped + 1)); continue; fi
        { cpp -undef -nostdinc "$f" | "$czc" "$mode" -; echo "exit $?"; } > "$tmp" 2>&1
    else
        { "$czc" "$mode" "$f"; echo "exit $?"; } > "$tmp" 2>&1
    fi
    n=$((n + 1))
    if [ "${UPDATE:-0}" = 1 ]; then
        cp "$tmp" "$want"
    elif ! cmp -s "$tmp" "$want"; then
        echo "FAIL: $f"
        diff -u "$want" "$tmp" | head -n 40
        fail=$((fail + 1))
    fi
done
rm -f "$tmp"
msg="czc $mode: $n file(s), $fail failure(s)"
[ $skipped = 0 ] || msg="$msg, $skipped skipped (no cpp)"
echo "$msg"
[ $fail = 0 ]
