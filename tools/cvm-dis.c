/*
    CrazyVM - A VM that doesn't want to be a VM
    Copyright (C) 2026  Ekkehard Morgenstern

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

    CONTACT INFO:
        E-Mail: ekkehard@ekkehardmorgenstern.de
        Mail: Ekkehard Morgenstern, Mozartstr. 1, D-76744 Woerth am Rhein,
              Germany, Europe
*/

/*
 * cvm-dis — disassemble a .cvm module into assembler source.
 *
 *   cvm-dis [-r] [-n] [-o OUT.s] INPUT.cvm
 *     -r   raw register names (r0..r15) instead of ABI names
 *     -n   no "; offset: words" comments
 *
 * The output re-assembles with cvm-as into an identical module (for modules
 * produced by cvm-as).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/disasm.h"
#include "cvm/module.h"

static void usage(void) {
    fprintf(stderr, "usage: cvm-dis [-r] [-n] [-o OUT.s] INPUT.cvm\n");
    exit(2);
}

int main(int argc, char **argv) {
    const char *in = NULL, *out = NULL;
    cvm_disasm_opts opts = { 0, 0 };
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) opts.raw_regs = 1;
        else if (strcmp(argv[i], "-n") == 0) opts.no_comments = 1;
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (argv[i][0] == '-') usage();
        else if (!in) in = argv[i];
        else usage();
    }
    if (!in) usage();

    cvm_module m;
    char err[256];
    if (cvm_module_load_file(in, &m, err, sizeof err)) {
        fprintf(stderr, "cvm-dis: %s\n", err);
        return 1;
    }
    FILE *f = out ? fopen(out, "w") : stdout;
    if (!f) { fprintf(stderr, "cvm-dis: cannot create %s\n", out); cvm_module_free(&m); return 1; }
    cvm_disasm_module(&m, f, &opts);
    int bad = ferror(f);
    if (out) bad |= fclose(f) != 0;
    cvm_module_free(&m);
    if (bad) { fprintf(stderr, "cvm-dis: write error\n"); return 1; }
    return 0;
}
