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
 * cvm-as — assemble CVM-64 source into a .cvm module.
 *
 *   cvm-as [-o OUT.cvm] [--no-verify] INPUT.s
 *
 * The module is run through the verifier before it is written; verifier
 * errors are reported at the source line of the offending instruction.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/module.h"
#include "cvm/verify.h"

typedef struct vreport_ctx { const char *file; const unsigned *lines; } vreport_ctx;

static void vreport(void *c, const cvm_module *m, uint32_t func, uint32_t off, const char *msg) {
    const vreport_ctx *x = c;
    if (func == CVM_VERIFY_MODULE) {
        fprintf(stderr, "%s: error: %s\n", x->file, msg);
        return;
    }
    unsigned line = x->lines ? x->lines[m->funcs[func].code_offset + off] : 0;
    fprintf(stderr, "%s:%u: error: %s (in function '%s')\n", x->file, line, msg,
            m->funcs[func].name ? m->funcs[func].name : "?");
}

static char *read_file(const char *path, size_t *len) {
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 65536, n = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (!buf) break;
        n += fread(buf + n, 1, cap - n, f);
        if (n < cap) break;
        char *nb = realloc(buf, cap *= 2);
        if (!nb) { free(buf); buf = NULL; break; }
        buf = nb;
    }
    if (f != stdin) fclose(f);
    *len = n;
    return buf;
}

static void usage(void) {
    fprintf(stderr, "usage: cvm-as [-o OUT.cvm] [--no-verify] INPUT.s\n");
    exit(2);
}

int main(int argc, char **argv) {
    const char *in = NULL, *out = NULL;
    int verify = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "--no-verify") == 0) verify = 0;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) usage();
        else if (argv[i][0] == '-' && argv[i][1]) usage();
        else if (!in) in = argv[i];
        else usage();
    }
    if (!in) usage();

    char *outbuf = NULL;
    if (!out) {
        if (strcmp(in, "-") == 0) { fprintf(stderr, "cvm-as: -o is required when reading stdin\n"); return 2; }
        size_t n = strlen(in);
        const char *dot = strrchr(in, '.');
        const char *slash = strrchr(in, '/');
        if (dot && (!slash || dot > slash)) n = (size_t)(dot - in);
        outbuf = malloc(n + 5);
        if (!outbuf) return 1;
        memcpy(outbuf, in, n);
        strcpy(outbuf + n, ".cvm");
        out = outbuf;
    }

    size_t len;
    char *src = read_file(in, &len);
    if (!src) { fprintf(stderr, "cvm-as: cannot read %s\n", in); free(outbuf); return 1; }

    cvm_asm_opts opts = { 0 };
    unsigned *lines = NULL;
    opts.filename = in;
    opts.line_map = &lines;
    cvm_module m;
    int errors = cvm_assemble(src, len, &opts, &m);
    if (!errors && verify) {
        vreport_ctx vc = { in, lines };
        cvm_verify_opts vo = { 0 };
        vo.report = vreport;
        vo.ctx = &vc;
        errors = cvm_verify(&m, &vo, NULL);
        if (errors) cvm_module_free(&m);
    }
    free(lines);
    free(src);
    if (errors) {
        fprintf(stderr, "cvm-as: %d error%s\n", errors, errors == 1 ? "" : "s");
        free(outbuf);
        return 1;
    }

    char err[256];
    int rc = cvm_module_save_file(out, &m, err, sizeof err);
    if (rc) fprintf(stderr, "cvm-as: %s\n", err);
    cvm_module_free(&m);
    free(outbuf);
    return rc ? 1 : 0;
}
