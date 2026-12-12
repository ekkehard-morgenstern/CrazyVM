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
 * cvm2asm — translate a CVM-64 module to x86-64 assembly (06 §6.1).
 *
 *   cvm2asm [--profile native|sandbox] [--auto-poll] [--stats] [-o OUT.s] PROG.cvm|PROG.s
 *
 *   --profile P   translate for memory profile P, whatever the module says
 *   --auto-poll   poll at every back-edge and function entry (01 §10)
 *   --stats       report how many instructions have templates
 *
 * The output assembles with `cc -c` and must be linked into an executable
 * together with libcvm.a; see include/cvm/aot.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/aot.h"
#include "cvm/asm.h"

static char *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    char *buf = malloc(cap);
    while (buf) {
        n += fread(buf + n, 1, cap - n - 1, f);
        if (n < cap - 1) break;
        char *nb = realloc(buf, cap *= 2);
        if (!nb) { free(buf); buf = NULL; }
        else buf = nb;
    }
    fclose(f);
    if (buf) buf[n] = '\0';
    *len = n;
    return buf;
}

static void usage(void) {
    fprintf(stderr, "usage: cvm2asm [--profile native|sandbox] [--auto-poll] [--stats] [-o OUT.s] PROG.cvm|PROG.s\n");
    exit(2);
}

int main(int argc, char **argv) {
    cvm_x64_opts o = { -1, 0, 0 };
    const char *in = NULL, *outp = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--profile") && i + 1 < argc) {
            const char *p = argv[++i];
            if (!strcmp(p, "native")) o.profile = CVM_PROFILE_NATIVE;
            else if (!strcmp(p, "sandbox")) o.profile = CVM_PROFILE_SANDBOX;
            else usage();
        } else if (!strcmp(argv[i], "--auto-poll")) o.auto_poll = 1;
        else if (!strcmp(argv[i], "--stats")) o.stats = 1;
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) outp = argv[++i];
        else if (argv[i][0] == '-' || in) usage();
        else in = argv[i];
    }
    if (!in) usage();

    cvm_module m;
    size_t plen = strlen(in);
    if (plen > 2 && !strcmp(in + plen - 2, ".s")) {
        size_t len;
        char *src = read_all(in, &len);
        if (!src) { fprintf(stderr, "cvm2asm: cannot read %s\n", in); return 2; }
        cvm_asm_opts ao = { 0 };
        ao.filename = in;
        int errors = cvm_assemble(src, len, &ao, &m);
        free(src);
        if (errors) return 1;
    } else {
        char msg[256];
        if (cvm_module_load_file(in, &m, msg, sizeof msg) != 0) { fprintf(stderr, "cvm2asm: %s: %s\n", in, msg); return 1; }
    }

    FILE *out = outp ? fopen(outp, "w") : stdout;
    if (!out) { fprintf(stderr, "cvm2asm: cannot write %s\n", outp); cvm_module_free(&m); return 2; }
    char err[256];
    int rc = cvm_x64_translate(&m, &o, out, err, sizeof err);
    if (outp && fclose(out) != 0 && rc == 0) { snprintf(err, sizeof err, "write error"); rc = -1; }
    if (rc != 0) {
        fprintf(stderr, "cvm2asm: %s: %s\n", in, err);
        if (outp) remove(outp);
    }
    cvm_module_free(&m);
    return rc ? 1 : 0;
}
