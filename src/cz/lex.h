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

/* Cz lexer (08-language.md §6; grammar part 1 in 08-language.ebnf).
 *
 *   cz_ctx c;  cz_ctx_init(&c);
 *   cz_lexer *L = cz_lexer_new(&c);
 *   cz_tokens t = {0};
 *   cz_lex_file(L, "prog.cz", &t);      // errors go to c.diag; t ends with CZ_T_EOF
 *   ...
 *   cz_tokens_free(&t);  cz_lexer_free(L);  cz_ctx_free(&c);
 *
 * Token text and decoded literals live in the context's arena, so they stay
 * valid until cz_ctx_free. */
#ifndef CZ_LEX_H
#define CZ_LEX_H

#include "cz.h"

typedef enum cz_tok {
    CZ_T_EOF,
    CZ_T_IDENT,
    CZ_T_INT,               /* v.i; CZ_TF_UNSIGNED for a "u" suffix */
    CZ_T_FLOAT,             /* v.f; CZ_TF_FLOAT32 for an "f" suffix */
    CZ_T_CHAR,              /* v.i: the code point (or byte, for \xHH) */
    CZ_T_STRING,            /* v.s: the decoded bytes; adjacent literals are joined */
    CZ_T_PRAGMA,            /* v.s: the text after "pragma", blanks trimmed */
#define CZ_KW(id, s) CZ_K_##id,
#include "tokens.def"
    CZ_T_KW_END,            /* not a token: keywords lie between CZ_T_PRAGMA and this */
#define CZ_PUNCT(id, s) CZ_P_##id,
#include "tokens.def"
    CZ_T_COUNT
} cz_tok;

#define CZ_IS_KEYWORD(k) ((k) > CZ_T_PRAGMA && (k) < CZ_T_KW_END)
#define CZ_IS_PUNCT(k)   ((k) > CZ_T_KW_END && (k) < CZ_T_COUNT)

enum {
    CZ_TF_UNSIGNED = 1,
    CZ_TF_FLOAT32 = 2,
};

typedef struct cz_token {
    uint16_t kind, flags;
    cz_pos pos;             /* of the first character */
    const char *text;       /* the spelling in the source (for joined strings: */
    uint32_t len;           /*   from the first literal to the end of the last) */
    union {
        uint64_t i;
        double f;
        struct { const char *ptr; size_t len; } s;   /* ptr[len] is a NUL */
    } v;
} cz_token;

typedef struct cz_tokens {
    cz_token *v;
    size_t n, cap;
} cz_tokens;

typedef struct cz_lexer cz_lexer;

cz_lexer *cz_lexer_new(cz_ctx *c);          /* NULL (with a message) if a regex fails to compile */
void cz_lexer_free(cz_lexer *L);

/* Append the tokens of one source text, then a CZ_T_EOF token. The text is
 * copied. Returns the number of errors reported. */
unsigned cz_lex(cz_lexer *L, const char *name, const char *src, size_t len, cz_tokens *out);
unsigned cz_lex_file(cz_lexer *L, const char *path, cz_tokens *out);   /* "-": standard input */

void cz_tokens_free(cz_tokens *t);

const char *cz_tok_name(int kind);          /* "identifier", "while", "<<=", ... */
void cz_dump_tokens(const cz_ctx *c, const cz_token *t, size_t n, FILE *f);
void cz_put_bytes(FILE *f, const char *p, size_t n);   /* quoted; \\ \" \xHH escapes */

/* The token regexes as compiled, in grammar order (for test_czlex).
 * Returns NULL past the end. */
const char *cz_lex_pattern(int i, const char **rule);

#endif
