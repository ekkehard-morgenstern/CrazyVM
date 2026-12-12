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
 * cvm-verify — run the load-time verifier on .cvm modules.
 *
 *   cvm-verify [--facts] [--time] [-q] FILE.cvm...
 *     --facts   print the per-function facts the verifier computes
 *     --time    report verification speed (excluding file loading)
 *     -q        only set the exit status
 */
#define _POSIX_C_SOURCE 200809L   /* clock_gettime */
#include <inttypes.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/disasm.h"
#include "cvm/insn.h"
#include "cvm/module.h"
#include "cvm/verify.h"

typedef struct rctx { const char *file; int quiet; } rctx;

static void report(void *c, const cvm_module *m, uint32_t func, uint32_t off, const char *msg) {
    const rctx *x = c;
    if (x->quiet) return;
    if (func == CVM_VERIFY_MODULE) { printf("%s: error: %s\n", x->file, msg); return; }
    const cvm_func *f = &m->funcs[func];
    printf("%s: error: function '%s' +%04" PRIX32 ": %s\n", x->file, f->name ? f->name : "?", off, msg);
    if (off < f->code_words) {
        cvm_insn in;
        const uint32_t *w = m->code + f->code_offset + off;
        char text[256];
        if (cvm_decode(w, f->code_words - off, &in)) cvm_format_insn(&in, NULL, 0, text, sizeof text);
        else snprintf(text, sizeof text, ".inst 0x%08" PRIX32, *w);
        printf("    | %s\n", text);
    }
}

static void regset(const char *what, uint16_t mask, int vec) {
    printf("  %s:", what);
    if (!mask) printf(" -");
    for (int r = 0; r < 16; r++)
        if (mask & (1u << r)) printf(" %s%s", vec ? "v" : cvm_gpr_names[r], vec ? (char[3]){ (char)('0' + r / 10 * (r >= 10)), (char)('0' + r % 10), 0 } + (r < 10) : "");
    printf("\n");
}

static void print_facts(const cvm_module *m, const cvm_facts *fa) {
    for (size_t i = 0; i < m->nfuncs; i++) {
        const cvm_facts *f = &fa[i];
        printf("%s (%" PRIu32 " words, %" PRIu32 " blocks)\n", m->funcs[i].name ? m->funcs[i].name : "?",
               f->code_words, f->nblocks);
        if (f->has_enter) {
            printf("  frame: %" PRIu32 " bytes, saves {", f->frame_size);
            int first = 1;
            for (int s = 0; s < 6; s++)
                if (f->save_mask & (1 << s)) { printf("%ss%d", first ? "" : ", ", s); first = 0; }
            printf("}\n");
        } else {
            printf("  frame: none (never executes ENTER)\n");
        }
        printf("  leaf: %s, alloca: %s, tail calls: %s, unreachable code: %s, max outgoing stack args: %" PRIu32 "\n",
               f->is_leaf ? "yes" : "no", f->uses_alloca ? "yes" : "no", f->has_tailcall ? "yes" : "no",
               f->has_unreachable ? "yes" : "no", f->max_outgoing_stack_args);
        regset("gpr read   ", f->gpr_read, 0);
        regset("gpr written", f->gpr_written, 0);
        regset("vec read   ", f->vreg_read, 1);
        regset("vec written", f->vreg_written, 1);
        printf("  blocks:");
        for (uint32_t b = 0; b < f->nblocks; b++)
            printf(" %04" PRIX32 "%s", f->blocks[b], (f->wflags[f->blocks[b]] & CVM_WF_ENTERED) ? "*" : "");
        printf("   (* = entered)\n");
    }
}

int main(int argc, char **argv) {
    int facts = 0, quiet = 0, bad = 0, files = 0, timing = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--facts") == 0) { facts = 1; continue; }
        if (strcmp(argv[i], "-q") == 0) { quiet = 1; continue; }
        if (strcmp(argv[i], "--time") == 0) { timing = 1; continue; }
        if (argv[i][0] == '-') { fprintf(stderr, "usage: cvm-verify [--facts] [--time] [-q] FILE.cvm...\n"); return 2; }
        files++;
        cvm_module m;
        char err[256];
        if (cvm_module_load_file(argv[i], &m, err, sizeof err)) {
            if (!quiet) printf("%s: error: %s\n", argv[i], err);
            bad = 1;
            continue;
        }
        rctx rc = { argv[i], quiet };
        cvm_verify_opts o = { 0 };
        o.report = report;
        o.ctx = &rc;
        cvm_facts *fa = NULL;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int errors = cvm_verify(&m, &o, facts ? &fa : NULL);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (timing) {
            double s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
            printf("%s: verified %zu words in %.2f ms: %.0f MB/s, %.1f ns/word\n", argv[i], m.code_words,
                   s * 1e3, (double)m.code_words * 4 / s / 1e6, s * 1e9 / (double)(m.code_words ? m.code_words : 1));
        }
        if (errors) bad = 1;
        else if (!quiet) printf("%s: OK (%zu functions)\n", argv[i], m.nfuncs);
        if (fa) { print_facts(&m, fa); cvm_facts_free(fa, m.nfuncs); }
        cvm_module_free(&m);
    }
    if (!files) { fprintf(stderr, "usage: cvm-verify [--facts] [--time] [-q] FILE.cvm...\n"); return 2; }
    return bad;
}
