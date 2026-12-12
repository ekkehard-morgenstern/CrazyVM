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

/* czc — the Cz compiler (08-language.md).
 *
 * Milestones 1-4: lexer, parser, semantic analysis, code generation.
 *
 *   czc --dump-tokens file.cz       one line per token
 *   czc --dump-ast [-I dir] file.cz the syntax tree (imports included)
 *   czc --check [-I dir] file.cz    report syntax and type errors
 *   czc --dump-typed file.cz        the tree with types, values and implicit conversions
 *   czc --dump-types file.cz        struct layouts, enums, functions and variables
 *   cpp -undef -nostdinc file.cz | czc --dump-ast -
 *
 * FILE "-" reads standard input. Exit status: 0 without errors, 1 with
 * errors, 2 for usage errors. */
#include <stdio.h>
#include <string.h>

#include "cz/parse.h"
#include "cz/cg.h"
#include "cz/sema.h"

static int usage(FILE *f, int rc) {
    fputs("usage: czc (--dump-tokens | --dump-ast | --check | --dump-typed | --dump-types | -S) [-I DIR]... [-o OUT] FILE\n"
          "  --dump-tokens   print the tokens\n"
          "  --dump-ast      print the syntax tree\n"
          "  --check         report syntax and type errors\n"
          "  --dump-typed    print the syntax tree with types, values and implicit conversions\n"
          "  --dump-types    print struct layouts, enums, and the functions and variables\n"
          "  -S, --emit-asm  write CVM-64 assembly (07-assembly-language.md) to standard output or -o OUT\n"
          "  -I DIR          look for imported files in DIR too\n"
          "FILE \"-\" is standard input. Assemble with cvm-as.\n", f);
    return rc;
}

enum { M_NONE, M_TOKENS, M_AST, M_CHECK, M_TYPED, M_TYPES, M_ASM };

int main(int argc, char **argv) {
    int mode = M_NONE;
    const char *file = NULL, *outfile = NULL;
    const char *inc[64];
    size_t ninc = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--dump-tokens") == 0) mode = M_TOKENS;
        else if (strcmp(a, "--dump-ast") == 0) mode = M_AST;
        else if (strcmp(a, "--check") == 0) mode = M_CHECK;
        else if (strcmp(a, "--dump-typed") == 0) mode = M_TYPED;
        else if (strcmp(a, "--dump-types") == 0) mode = M_TYPES;
        else if (strcmp(a, "-S") == 0 || strcmp(a, "--emit-asm") == 0) mode = M_ASM;
        else if (strcmp(a, "-o") == 0) {
            if (i + 1 >= argc) return usage(stderr, 2);
            outfile = argv[++i];
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) return usage(stdout, 0);
        else if (strncmp(a, "-I", 2) == 0) {
            const char *d = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!d) return usage(stderr, 2);
            if (ninc == sizeof inc / sizeof *inc) {
                fputs("czc: too many -I options\n", stderr);
                return 2;
            }
            inc[ninc++] = d;
        } else if (a[0] == '-' && a[1]) {
            fprintf(stderr, "czc: unknown option '%s'\n", a);
            return usage(stderr, 2);
        } else if (file) {
            fputs("czc: only one input file is supported\n", stderr);
            return 2;
        } else file = a;
    }
    if (!file || mode == M_NONE) return usage(stderr, 2);

    cz_ctx c;
    cz_ctx_init(&c);
    cz_lexer *L = cz_lexer_new(&c);
    if (!L) return 1;
    if (mode == M_TOKENS) {
        cz_tokens t = { 0 };
        cz_lex_file(L, file, &t);
        cz_dump_tokens(&c, t.v, t.n, stdout);
        cz_tokens_free(&t);
    } else {
        cz_parse_opts o = { .incdirs = inc, .nincdirs = ninc };
        cz_node *u = cz_parse_file(&c, L, file, &o);
        if (mode == M_AST) cz_dump_ast(&c, u, stdout);
        else if (mode != M_NONE && mode != M_TOKENS) {
            cz_module m;
            cz_check(&c, u, &m);
            if (mode == M_ASM) {
                if (c.errors == 0) {
                    FILE *out = outfile ? fopen(outfile, "w") : stdout;
                    if (!out) {
                        fprintf(stderr, "czc: cannot write '%s'\n", outfile);
                        return 1;
                    }
                    bool ok = cz_codegen(&c, u, &m, out);
                    if (outfile) {
                        if (fclose(out) != 0) ok = false;
                        if (!ok) remove(outfile);
                    }
                }
            } else if (mode == M_TYPED) cz_dump_ast(&c, u, stdout);
            else if (mode == M_TYPES) cz_dump_module(&c, &m, stdout);
        }
    }
    int rc = c.errors ? 1 : 0;
    cz_lexer_free(L);
    cz_ctx_free(&c);
    return rc;
}
