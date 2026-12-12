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
 * asm.c — CVM-64 assembler.
 *
 * Structure:
 *   1. Line-by-line parse: lexer -> labels -> directive or instruction.
 *      Instructions become cvm_insn values with symbolic references
 *      (labels, functions, imports, data symbols) still unresolved.
 *   2. At the end: resolve names, lay out each function with branch
 *      relaxation, encode, and build the module.
 */
#include "cvm/asm.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/insn.h"

/* ═════════════ Utilities ═════════════ */

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fputs("cvm-as: out of memory\n", stderr); exit(1); }
    return q;
}
static char *xstrndup(const char *s, size_t n) {
    char *d = xrealloc(NULL, n + 1);
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}
static char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }

#define GROW(arr, count, cap) do {                                         \
        if ((count) == (cap)) {                                            \
            (cap) = (cap) ? (cap) * 2 : 16;                                \
            (arr) = xrealloc((arr), (cap) * sizeof *(arr));                \
        }                                                                  \
    } while (0)

/* String -> int map (open addressing, keys owned by the caller). */
typedef struct strmap { const char **keys; int *vals; size_t cap, n; } strmap;

static uint64_t hash_str(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    while (*s) h = (h ^ (unsigned char)*s++) * 0x100000001b3ull;
    return h;
}
static int map_get(const strmap *m, const char *k) {
    if (!m->cap) return -1;
    for (size_t i = hash_str(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->keys[i]) return -1;
        if (strcmp(m->keys[i], k) == 0) return m->vals[i];
    }
}
static void map_put(strmap *m, const char *k, int v) {
    if ((m->n + 1) * 2 > m->cap) {
        strmap n = { 0 };
        n.cap = m->cap ? m->cap * 2 : 64;
        n.keys = calloc(n.cap, sizeof *n.keys);
        n.vals = calloc(n.cap, sizeof *n.vals);
        if (!n.keys || !n.vals) { fputs("cvm-as: out of memory\n", stderr); exit(1); }
        for (size_t i = 0; i < m->cap; i++)
            if (m->keys[i]) map_put(&n, m->keys[i], m->vals[i]);
        free(m->keys); free(m->vals);
        *m = n;
    }
    for (size_t i = hash_str(k) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->keys[i]) { m->keys[i] = k; m->vals[i] = v; m->n++; return; }
        if (strcmp(m->keys[i], k) == 0) { m->vals[i] = v; return; }
    }
}
static void map_free(strmap *m) { free(m->keys); free(m->vals); memset(m, 0, sizeof *m); }

/* ═════════════ Lexer ═════════════ */

typedef enum { TK_IDENT, TK_INT, TK_FLOAT, TK_CHAR, TK_STR, TK_PUNCT } tkind;

typedef struct token {
    tkind       k;
    const char *s;      /* source text */
    size_t      n;
    uint64_t    iv;     /* TK_INT, TK_CHAR */
    int         ovf;    /* TK_INT: did not fit in 64 bits */
    char       *str;    /* TK_STR: decoded bytes (owned by the line) */
    size_t      strn;
} token;

typedef struct slice { const token *t; int n; } slice;

static int is_ident_start(int c) { return isalpha(c) || c == '_' || c == '$'; }
static int is_ident_char(int c)  { return isalnum(c) || c == '_' || c == '$' || c == '.'; }

static int tok_is(const token *t, const char *p) {
    return t->k == TK_PUNCT && t->n == strlen(p) && memcmp(t->s, p, t->n) == 0;
}
static int tok_ident(const token *t, const char *name) {
    return t->k == TK_IDENT && t->n == strlen(name) && memcmp(t->s, name, t->n) == 0;
}

/* ═════════════ Assembler state ═════════════ */

enum { SEC_TEXT, SEC_DATA, SEC_BSS };

typedef struct item {
    enum { IT_INSN, IT_LABEL, IT_RAW } kind;
    int       line;
    cvm_insn  in;
    char     *ref[CVM_MAX_OPERANDS];   /* names for label/func/import/sym operands */
    char    **tabref;                  /* JMPT label names */
    int32_t  *tab;
    uint32_t  raw;
    int       relaxable, longform;
    uint32_t  off;                     /* word offset within the function */
} item;

typedef struct afunc {
    char    *name;
    int      line, closed;
    cvm_func f;
    item    *items; size_t nitems, capitems;
    strmap   labels;                   /* name -> item index */
    uint32_t words;
} afunc;

typedef struct dlabel { char *name; int sec; uint64_t off; int line; } dlabel;
typedef struct asym   { char *name; uint32_t flags; int line; } asym;
typedef struct aimport { char *alias; cvm_import im; } aimport;
typedef struct aexport { char *name; int kind; char *target; int line; } aexport;
typedef struct areloc  { uint64_t site; int kind; char *target; int line; } areloc;
typedef struct aequ    { char *name; int64_t v; } aequ;

typedef struct assembler {
    const cvm_asm_opts *opts;
    const char *fname;
    int line, errors, max_errors;
    int sec;

    cvm_module *m;

    afunc  *funcs;   size_t nfuncs, capfuncs;   strmap funcmap;
    afunc  *cur;                                 /* open .func */
    dlabel *dlabels; size_t ndl, capdl;          strmap dlmap;
    asym   *syms;    size_t nsyms, capsyms;      strmap symmap;
    aimport *imps;   size_t nimps, capimps;      strmap impmap;
    aexport *exps;   size_t nexps, capexps;
    areloc *relocs;  size_t nrel, caprel;
    aequ   *equs;    size_t nequ, capequ;        strmap equmap;
    char   *entry;   int entry_line;

    unsigned *linemap;                           /* per code word */
    uint8_t *data;   size_t dlen, dcap;
    uint64_t bss;
    uint32_t align;

    /* tokens of the current line */
    token *toks; int ntoks, captoks;
    char **strs; int nstrs, capstrs;
} assembler;

static void diag(assembler *a, int line, const char *fmt, ...) {
    char msg[600], full[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    snprintf(full, sizeof full, "%s:%d: error: %s", a->fname, line, msg);
    a->errors++;
    if (a->errors > a->max_errors) return;
    if (a->opts && a->opts->diag) a->opts->diag(a->opts->diag_ctx, full);
    else fprintf(stderr, "%s\n", full);
}
#define ERR(...) diag(a, a->line, __VA_ARGS__)

/* ═════════════ Lexing a line ═════════════ */

static int decode_escape(const char **pp, const char *end, int *out) {
    const char *p = *pp;   /* points after the backslash */
    if (p >= end) return -1;
    switch (*p) {
    case 'n': *out = '\n'; break;
    case 't': *out = '\t'; break;
    case 'r': *out = '\r'; break;
    case '0': *out = 0; break;
    case '\\': *out = '\\'; break;
    case '\'': *out = '\''; break;
    case '"': *out = '"'; break;
    case 'x': {
        int v = 0, k = 0;
        while (k < 2 && p + 1 < end && isxdigit((unsigned char)p[1])) {
            p++; k++;
            v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10));
        }
        if (!k) return -1;
        *out = v;
        break;
    }
    default: return -1;
    }
    *pp = p + 1;
    return 0;
}

static token *push_tok(assembler *a) {
    GROW(a->toks, a->ntoks, a->captoks);
    token *t = &a->toks[a->ntoks++];
    memset(t, 0, sizeof *t);
    return t;
}

static int lex_number(assembler *a, const char *p, const char *end, token *t) {
    const char *s = p;
    int is_float = 0, base = 10;
    if (p + 1 < end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16; p += 2;
        while (p < end && (isxdigit((unsigned char)*p) || *p == '.')) { if (*p == '.') is_float = 1; p++; }
        if (p < end && (*p == 'p' || *p == 'P')) {
            is_float = 1; p++;
            if (p < end && (*p == '+' || *p == '-')) p++;
            while (p < end && isdigit((unsigned char)*p)) p++;
        }
    } else if (p + 1 < end && p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
        base = 2; p += 2;
        while (p < end && (*p == '0' || *p == '1')) p++;
    } else {
        while (p < end && isdigit((unsigned char)*p)) p++;
        if (p < end && *p == '.' && p + 1 < end && isdigit((unsigned char)p[1])) {
            is_float = 1; p++;
            while (p < end && isdigit((unsigned char)*p)) p++;
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            is_float = 1; p++;
            if (p < end && (*p == '+' || *p == '-')) p++;
            while (p < end && isdigit((unsigned char)*p)) p++;
        }
    }
    if (p < end && is_ident_char((unsigned char)*p)) { ERR("malformed number"); return -1; }
    t->s = s; t->n = (size_t)(p - s);
    if (is_float) { t->k = TK_FLOAT; return (int)t->n; }
    t->k = TK_INT;
    const char *d = s + (base == 10 ? 0 : 2);
    if (d == p) { ERR("malformed number"); return -1; }
    uint64_t v = 0;
    for (; d < p; d++) {
        unsigned dig = isdigit((unsigned char)*d) ? (unsigned)(*d - '0') : (unsigned)(tolower((unsigned char)*d) - 'a' + 10);
        if (v > (UINT64_MAX - dig) / base) t->ovf = 1;
        v = v * base + dig;
    }
    t->iv = v;
    return (int)t->n;
}

/* Tokenize [p, end). Returns 0 or -1 (error reported). */
static int lex_line(assembler *a, const char *p, const char *end) {
    a->ntoks = 0;
    while (p < end) {
        int c = (unsigned char)*p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f') { p++; continue; }
        if (c == ';' || c == '#') break;
        token *t = push_tok(a);
        if (is_ident_start(c) || (c == '.' && p + 1 < end && is_ident_start((unsigned char)p[1]))) {
            const char *s = p++;
            while (p < end && is_ident_char((unsigned char)*p)) p++;
            t->k = TK_IDENT; t->s = s; t->n = (size_t)(p - s);
        } else if (isdigit(c)) {
            int n = lex_number(a, p, end, t);
            if (n < 0) return -1;
            p += n;
        } else if (c == '\'') {
            const char *s = p++;
            int v;
            if (p < end && *p == '\\') { p++; if (decode_escape(&p, end, &v)) { ERR("bad escape in character literal"); return -1; } }
            else if (p < end && *p != '\'') v = (unsigned char)*p++;
            else { ERR("empty character literal"); return -1; }
            if (p >= end || *p != '\'') { ERR("unterminated character literal"); return -1; }
            p++;
            t->k = TK_CHAR; t->s = s; t->n = (size_t)(p - s); t->iv = (uint64_t)v;
        } else if (c == '"') {
            const char *s = p++;
            char *buf = xrealloc(NULL, (size_t)(end - p) + 1);
            size_t n = 0;
            while (p < end && *p != '"') {
                if (*p == '\\') {
                    p++;
                    int v;
                    if (decode_escape(&p, end, &v)) { free(buf); ERR("bad escape in string"); return -1; }
                    buf[n++] = (char)v;
                } else {
                    buf[n++] = *p++;
                }
            }
            if (p >= end) { free(buf); ERR("unterminated string"); return -1; }
            p++;
            buf[n] = '\0';
            GROW(a->strs, a->nstrs, a->capstrs);
            a->strs[a->nstrs++] = buf;
            t->k = TK_STR; t->s = s; t->n = (size_t)(p - s); t->str = buf; t->strn = n;
        } else if (c == '<' && p + 1 < end && p[1] == '<') {
            t->k = TK_PUNCT; t->s = p; t->n = 2; p += 2;
        } else if (strchr("[]{},+-:=.|*()", c)) {
            t->k = TK_PUNCT; t->s = p; t->n = 1; p++;
        } else {
            a->ntoks--;
            ERR("unexpected character '%c'", c);
            return -1;
        }
    }
    return 0;
}

static void free_line_strs(assembler *a) {
    for (int i = 0; i < a->nstrs; i++) free(a->strs[i]);
    a->nstrs = 0;
}

static char *tok_str(const token *t) { return xstrndup(t->s, t->n); }

/* ═════════════ Expressions and operands ═════════════ */

static int equ_lookup(assembler *a, const token *t, int64_t *v) {
    char *name = tok_str(t);
    int i = map_get(&a->equmap, name);
    free(name);
    if (i < 0) return -1;
    *v = a->equs[i].v;
    return 0;
}

/* term := ['+'|'-'] (INT | CHAR | equ-name) */
static int parse_term(assembler *a, const token *t, int n, int *pos, int64_t *out) {
    int neg = 0;
    while (*pos < n && (tok_is(&t[*pos], "-") || tok_is(&t[*pos], "+"))) {
        if (tok_is(&t[*pos], "-")) neg = !neg;
        (*pos)++;
    }
    if (*pos >= n) { ERR("expected a value"); return -1; }
    const token *k = &t[*pos];
    int64_t v;
    if (k->k == TK_INT) {
        if (k->ovf) { ERR("integer constant does not fit in 64 bits"); return -1; }
        v = (int64_t)k->iv;
    } else if (k->k == TK_CHAR) {
        v = (int64_t)k->iv;
    } else if (k->k == TK_IDENT) {
        if (equ_lookup(a, k, &v)) { ERR("unknown constant '%.*s'", (int)k->n, k->s); return -1; }
    } else {
        ERR("expected a value, got '%.*s'", (int)k->n, k->s);
        return -1;
    }
    (*pos)++;
    *out = neg ? (int64_t)(0 - (uint64_t)v) : v;
    return 0;
}

/* expr := term (('+'|'-') term)*   (64-bit wrapping arithmetic) */
static int parse_expr_at(assembler *a, const token *t, int n, int *pos, int64_t *out) {
    int64_t v;
    if (parse_term(a, t, n, pos, &v)) return -1;
    while (*pos < n && (tok_is(&t[*pos], "+") || tok_is(&t[*pos], "-"))) {
        int minus = tok_is(&t[*pos], "-");
        (*pos)++;
        int64_t w;
        if (parse_term(a, t, n, pos, &w)) return -1;
        v = (int64_t)(minus ? (uint64_t)v - (uint64_t)w : (uint64_t)v + (uint64_t)w);
    }
    *out = v;
    return 0;
}

static int parse_expr(assembler *a, slice s, int64_t *out) {
    int pos = 0;
    if (s.n == 0) { ERR("missing value"); return -1; }
    if (parse_expr_at(a, s.t, s.n, &pos, out)) return -1;
    if (pos != s.n) { ERR("unexpected '%.*s' after value", (int)s.t[pos].n, s.t[pos].s); return -1; }
    return 0;
}

/* Register names. Returns 0 and sets *file (CVM_OPND_GPR/VREG) and *num. */
static int reg_lookup(const token *t, int *file, int *num) {
    if (t->k != TK_IDENT || t->n < 2 || t->n > 3) return -1;
    char b[4] = { 0 };
    memcpy(b, t->s, t->n);
    if (strcmp(b, "sp") == 0) { *file = CVM_OPND_GPR; *num = 15; return 0; }
    if (!isdigit((unsigned char)b[1]) || (b[2] && !isdigit((unsigned char)b[2]))) return -1;
    if (b[1] == '0' && b[2]) return -1;   /* no leading zeros */
    int n = atoi(b + 1);
    switch (b[0]) {
    case 'r': if (n > 15) return -1; *file = CVM_OPND_GPR; *num = n; return 0;
    case 'a': if (n > 5)  return -1; *file = CVM_OPND_GPR; *num = n; return 0;
    case 't': if (n > 2)  return -1; *file = CVM_OPND_GPR; *num = 6 + n; return 0;
    case 's': if (n > 5)  return -1; *file = CVM_OPND_GPR; *num = 9 + n; return 0;
    case 'v': case 'f': if (n > 15) return -1; *file = CVM_OPND_VREG; *num = n; return 0;
    default: return -1;
    }
}

static int parse_reg(assembler *a, slice s, int want_file, uint8_t *out) {
    int file, num;
    if (s.n != 1 || reg_lookup(&s.t[0], &file, &num)) {
        ERR("expected a %s register", want_file == CVM_OPND_VREG ? "vector" : "general-purpose");
        return -1;
    }
    if (file != want_file) {
        ERR("'%.*s' is a %s register; expected a %s register", (int)s.t[0].n, s.t[0].s,
            file == CVM_OPND_VREG ? "vector" : "general-purpose",
            want_file == CVM_OPND_VREG ? "vector" : "general-purpose");
        return -1;
    }
    *out = (uint8_t)num;
    return 0;
}

/* [base (+|- (index[<<s] | term))*] */
static int parse_mem(assembler *a, slice s, cvm_opnd_kind kind, cvm_opval *v) {
    const token *t = s.t;
    int n = s.n, pos = 0, file, num, have_index = 0;
    if (n < 3 || !tok_is(&t[0], "[") || !tok_is(&t[n - 1], "]")) { ERR("expected a memory operand [base + disp]"); return -1; }
    n--;   /* drop ']' */
    pos = 1;
    if (pos >= n || reg_lookup(&t[pos], &file, &num) || file != CVM_OPND_GPR) {
        ERR("memory operand must start with a base register"); return -1;
    }
    v->reg = (uint8_t)num;
    pos++;
    int64_t disp = 0;
    while (pos < n) {
        int minus;
        if (tok_is(&t[pos], "+")) minus = 0;
        else if (tok_is(&t[pos], "-")) minus = 1;
        else { ERR("expected '+' or '-' in memory operand"); return -1; }
        pos++;
        if (pos < n && reg_lookup(&t[pos], &file, &num) == 0) {
            if (minus || have_index || file != CVM_OPND_GPR) { ERR("bad index register in memory operand"); return -1; }
            have_index = 1;
            v->reg2 = (uint8_t)num;
            pos++;
            if (pos < n && tok_is(&t[pos], "<<")) {
                pos++;
                if (pos >= n || t[pos].k != TK_INT || t[pos].iv > 3) { ERR("index scale must be <<0 .. <<3"); return -1; }
                v->scale = (uint8_t)t[pos].iv;
                pos++;
            }
            continue;
        }
        int64_t term;
        if (parse_term(a, t, n, &pos, &term)) return -1;
        disp = (int64_t)(minus ? (uint64_t)disp - (uint64_t)term : (uint64_t)disp + (uint64_t)term);
    }
    if (kind == CVM_OPND_MEM_IDX && !have_index) { ERR("this instruction needs an indexed operand [base + index<<s + disp]"); return -1; }
    if (kind != CVM_OPND_MEM_IDX && have_index) { ERR("this instruction takes no index register"); return -1; }
    if (disp < INT32_MIN || disp > INT32_MAX) { ERR("displacement out of range"); return -1; }
    v->disp = (int32_t)disp;
    return 0;
}

static int parse_name(assembler *a, slice s, const char *what, char **out) {
    if (s.n != 1 || s.t[0].k != TK_IDENT) { ERR("expected a %s name", what); return -1; }
    *out = tok_str(&s.t[0]);
    return 0;
}

/* Floating-point literal: [sign] (decimal | hex-float | inf | nan | 0x<raw bits>) */
static int parse_float(assembler *a, slice s, int is64, uint64_t *bits) {
    int pos = 0, neg = 0;
    while (pos < s.n && (tok_is(&s.t[pos], "-") || tok_is(&s.t[pos], "+"))) {
        if (tok_is(&s.t[pos], "-")) neg = !neg;
        pos++;
    }
    if (pos != s.n - 1) { ERR("expected a floating-point literal"); return -1; }
    const token *t = &s.t[pos];
    char txt[128];
    if (t->n >= sizeof txt) { ERR("literal too long"); return -1; }
    memcpy(txt, t->s, t->n);
    txt[t->n] = '\0';
    if (t->k == TK_INT && t->n > 2 && txt[0] == '0' && (txt[1] == 'x' || txt[1] == 'X')) {
        /* hex integer without 'p' exponent = raw bit pattern */
        if (neg) { ERR("raw bit patterns cannot be negated"); return -1; }
        if (t->ovf || (!is64 && t->iv > UINT32_MAX)) { ERR("raw bit pattern too wide"); return -1; }
        *bits = t->iv;
        return 0;
    }
    double d = 0;
    float f = 0;
    if (t->k == TK_INT || t->k == TK_FLOAT) {
        if (is64) d = strtod(txt, NULL);
        else      f = strtof(txt, NULL);
    } else if (tok_ident(t, "inf")) {
        d = INFINITY; f = INFINITY;
    } else if (tok_ident(t, "nan")) {
        d = NAN; f = NAN;
    } else {
        ERR("expected a floating-point literal");
        return -1;
    }
    if (is64) {
        if (neg) d = -d;
        memcpy(bits, &d, 8);
    } else {
        if (neg) f = -f;
        uint32_t u;
        memcpy(&u, &f, 4);
        *bits = u;
    }
    return 0;
}

static int parse_lit128(assembler *a, slice s, uint64_t out[2]) {
    if (s.n == 1 && s.t[0].k == TK_INT && s.t[0].n > 2 && s.t[0].s[0] == '0' &&
        (s.t[0].s[1] == 'x' || s.t[0].s[1] == 'X')) {
        const char *p = s.t[0].s + 2, *e = s.t[0].s + s.t[0].n;
        if (e - p > 32) { ERR("128-bit literal has more than 32 hex digits"); return -1; }
        out[0] = out[1] = 0;
        for (; p < e; p++) {
            unsigned d = isdigit((unsigned char)*p) ? (unsigned)(*p - '0') : (unsigned)(tolower((unsigned char)*p) - 'a' + 10);
            out[1] = out[1] << 4 | out[0] >> 60;
            out[0] = out[0] << 4 | d;
        }
        return 0;
    }
    int64_t v;
    if (parse_expr(a, s, &v)) return -1;
    out[0] = (uint64_t)v;
    out[1] = v < 0 ? UINT64_MAX : 0;
    return 0;
}

/* Split tokens at top-level commas (not inside [] {} ()). */
static int split_commas(const token *t, int n, slice *out, int max) {
    int depth = 0, count = 0, start = 0;
    if (n == 0) return 0;
    for (int i = 0; i <= n; i++) {
        if (i < n) {
            if (tok_is(&t[i], "[") || tok_is(&t[i], "{") || tok_is(&t[i], "(")) depth++;
            if (tok_is(&t[i], "]") || tok_is(&t[i], "}") || tok_is(&t[i], ")")) depth--;
        }
        if (i == n || (depth == 0 && tok_is(&t[i], ","))) {
            if (count == max) return -1;
            out[count].t = t + start;
            out[count].n = i - start;
            count++;
            start = i + 1;
        }
    }
    return count;
}

/* ═════════════ Symbols ═════════════ */

static int sym_ref(assembler *a, const char *name) {
    int i = map_get(&a->symmap, name);
    if (i >= 0) return i;
    GROW(a->syms, a->nsyms, a->capsyms);
    asym *s = &a->syms[a->nsyms];
    s->name = xstrdup(name); s->flags = 0; s->line = a->line;
    map_put(&a->symmap, s->name, (int)a->nsyms);
    return (int)a->nsyms++;
}

/* ═════════════ Instructions ═════════════ */

static const char *const lane_names[] = { "b", "h", "w", "l", "s", "d" };

static int suffix_index(const char *s, const char *const *names, int n) {
    for (int i = 0; i < n; i++) if (strcmp(s, names[i]) == 0) return i;
    return -1;
}

static int find_exact(const char *m, int *op, int *sub) {
    int o = cvm_find_op(m);
    if (o >= 0) { *op = o; *sub = -1; return 0; }
    int s = cvm_find_subop(m);
    if (s >= 0) { *op = cvm_subop_table[s].parent; *sub = s; return 0; }
    return -1;
}

/* Resolve a mnemonic with optional suffixes: lane (.w), atomic size+order
 * (.w.acq), or order (fence.sc). */
static int resolve_mnemonic(const char *m, int *op, int *sub, int *lane, int *size, int *order) {
    *lane = *size = *order = -1;
    if (find_exact(m, op, sub) == 0) {
        uint32_t fl = cvm_opinfo_table[*op].flags;
        if (fl & (CVM_F_ATOMIC | CVM_F_ORDER)) *order = CVM_ORD_SEQCST;
        return 0;
    }
    char buf[64];
    if (strlen(m) >= sizeof buf) return -1;
    strcpy(buf, m);
    char *dot = strrchr(buf, '.');
    if (!dot) return -1;
    *dot = '\0';
    const char *suf = dot + 1;

    int ln = suffix_index(suf, lane_names, 6);
    if (ln >= 0 && find_exact(buf, op, sub) == 0 && cvm_insn_lanes((unsigned)*op, *sub)) {
        *lane = ln;
        return 0;
    }
    int sz = suffix_index(suf, cvm_size_suffix, 4);
    if (sz >= 0 && find_exact(buf, op, sub) == 0 && (cvm_opinfo_table[*op].flags & CVM_F_ATOMIC)) {
        *size = sz;
        *order = CVM_ORD_SEQCST;
        return 0;
    }
    int od = suffix_index(suf, cvm_order_suffix, 4);
    if (od >= 0) {
        if (find_exact(buf, op, sub) == 0 && (cvm_opinfo_table[*op].flags & (CVM_F_ORDER | CVM_F_ATOMIC))) {
            *order = od;
            return 0;
        }
        char *dot2 = strrchr(buf, '.');
        if (dot2) {
            *dot2 = '\0';
            sz = suffix_index(dot2 + 1, cvm_size_suffix, 4);
            if (sz >= 0 && find_exact(buf, op, sub) == 0 && (cvm_opinfo_table[*op].flags & CVM_F_ATOMIC)) {
                *size = sz;
                *order = od;
                return 0;
            }
        }
    }
    return -1;
}

static const token tok_zero  = { TK_INT, "0", 1, 0, 0, NULL, 0 };
static const token tok_one   = { TK_INT, "1", 1, 1, 0, NULL, 0 };
static const token tok_mone  = { TK_INT, "-1", 2, UINT64_MAX, 0, NULL, 0 };

static int inverse_branch(unsigned op) {
    switch (op) {
    case CVM_OP_BEQ:   return CVM_OP_BNE;   case CVM_OP_BNE:   return CVM_OP_BEQ;
    case CVM_OP_BLT:   return CVM_OP_BGE;   case CVM_OP_BGE:   return CVM_OP_BLT;
    case CVM_OP_BLTU:  return CVM_OP_BGEU;  case CVM_OP_BGEU:  return CVM_OP_BLTU;
    case CVM_OP_BEQI:  return CVM_OP_BNEI;  case CVM_OP_BNEI:  return CVM_OP_BEQI;
    case CVM_OP_BLTI:  return CVM_OP_BGEI;  case CVM_OP_BGEI:  return CVM_OP_BLTI;
    case CVM_OP_BLEI:  return CVM_OP_BGTI;  case CVM_OP_BGTI:  return CVM_OP_BLEI;
    case CVM_OP_BLTUI: return CVM_OP_BGEUI; case CVM_OP_BGEUI: return CVM_OP_BLTUI;
    case CVM_OP_BBS:   return CVM_OP_BBC;   case CVM_OP_BBC:   return CVM_OP_BBS;
    default:           return -1;
    }
}

static item *new_item(assembler *a, int kind) {
    afunc *f = a->cur;
    GROW(f->items, f->nitems, f->capitems);
    item *it = &f->items[f->nitems++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->line = a->line;
    return it;
}

static void parse_instruction(assembler *a, const token *t, int n) {
    char mn[64];
    if (t[0].n >= sizeof mn) { ERR("unknown instruction"); return; }
    memcpy(mn, t[0].s, t[0].n);
    mn[t[0].n] = '\0';

    slice ops[CVM_MAX_OPERANDS + 2];
    int nops = split_commas(t + 1, n - 1, ops, CVM_MAX_OPERANDS + 2);
    if (nops < 0) { ERR("too many operands"); return; }
    for (int i = 0; i < nops; i++) if (ops[i].n == 0) { ERR("empty operand"); return; }

    /* ── pseudo-instructions ── */
    int forced_op = -1;
    if (strcmp(mn, "li") == 0) {
        if (nops != 2) { ERR("li takes 2 operands"); return; }
        int64_t v;
        if (parse_expr(a, ops[1], &v)) return;
        forced_op = (v >= -524288 && v <= 524287) ? CVM_OP_LI
                  : (v >= INT32_MIN && v <= INT32_MAX) ? CVM_OP_LI32 : CVM_OP_LI64;
    } else if (strcmp(mn, "bz") == 0 || strcmp(mn, "bnz") == 0) {
        if (nops != 2) { ERR("%s takes 2 operands", mn); return; }
        ops[2] = ops[1];
        ops[1].t = &tok_zero; ops[1].n = 1;
        nops = 3;
        strcpy(mn, mn[1] == 'z' ? "beqi" : "bnei");
    } else if (!strcmp(mn, "bgt") || !strcmp(mn, "ble") || !strcmp(mn, "bgtu") || !strcmp(mn, "bleu")) {
        if (nops != 3) { ERR("%s takes 3 operands", mn); return; }
        slice tmp = ops[0]; ops[0] = ops[1]; ops[1] = tmp;
        strcpy(mn, !strcmp(mn, "bgt") ? "blt" : !strcmp(mn, "ble") ? "bge" : !strcmp(mn, "bgtu") ? "bltu" : "bgeu");
    } else if (!strcmp(mn, "sgt") || !strcmp(mn, "sge") || !strcmp(mn, "sgtu") || !strcmp(mn, "sgeu")) {
        if (nops != 3) { ERR("%s takes 3 operands", mn); return; }
        slice tmp = ops[1]; ops[1] = ops[2]; ops[2] = tmp;
        strcpy(mn, !strcmp(mn, "sgt") ? "slt" : !strcmp(mn, "sge") ? "sle" : !strcmp(mn, "sgtu") ? "sltu" : "sleu");
    } else if (strcmp(mn, "j") == 0) {
        strcpy(mn, "jmp");
    } else if (strcmp(mn, "inc") == 0 || strcmp(mn, "dec") == 0) {
        if (nops != 1) { ERR("%s takes 1 operand", mn); return; }
        ops[1] = ops[0];
        ops[2].t = mn[0] == 'i' ? &tok_one : &tok_mone; ops[2].n = 1;
        nops = 3;
        strcpy(mn, "addi");
    }

    int op, sub, lane, size, order;
    if (forced_op >= 0) { op = forced_op; sub = -1; lane = size = order = -1; }
    else if (resolve_mnemonic(mn, &op, &sub, &lane, &size, &order)) {
        /* a bare sub-op parent such as "ext" gets a more helpful message */
        for (int s = 0; s < CVM_SUB__COUNT; s++) {
            const cvm_opinfo *po = &cvm_opinfo_table[cvm_subop_table[s].parent];
            if ((po->flags & CVM_F_SUBOP) && strcmp(po->mnemonic, mn) == 0) {
                ERR("'%s' needs a variant, e.g. '%s'", mn, cvm_subop_table[s].mnemonic);
                return;
            }
        }
        ERR("unknown instruction '%s'", mn);
        return;
    }

    item *it = new_item(a, IT_INSN);
    cvm_insn *in = &it->in;
    cvm_insn_init(in, (unsigned)op, sub);
    in->lane = (int8_t)lane; in->size = (int8_t)size; in->order = (int8_t)order;

    if (nops != in->nops) {
        ERR("'%s' takes %d operand%s, got %d", mn, in->nops, in->nops == 1 ? "" : "s", nops);
        a->cur->nitems--;
        return;
    }

    int bad = 0;
    for (int i = 0; i < nops && !bad; i++) {
        const cvm_operand *tp = &in->tmpl[i];
        cvm_opval *v = &in->val[i];
        slice s = ops[i];
        int64_t x;
        switch ((cvm_opnd_kind)tp->kind) {
        case CVM_OPND_GPR:  bad = parse_reg(a, s, CVM_OPND_GPR, &v->reg); break;
        case CVM_OPND_VREG: bad = parse_reg(a, s, CVM_OPND_VREG, &v->reg); break;
        case CVM_OPND_LREG:
            bad = parse_reg(a, s, lane >= CVM_LANE_S ? CVM_OPND_VREG : CVM_OPND_GPR, &v->reg);
            break;
        case CVM_OPND_MEM_D16: case CVM_OPND_MEM_D12X8: case CVM_OPND_MEM_IDX: case CVM_OPND_MEM_BASE:
            bad = parse_mem(a, s, (cvm_opnd_kind)tp->kind, v);
            break;
        case CVM_OPND_S8: case CVM_OPND_U8: case CVM_OPND_S16: case CVM_OPND_U5: case CVM_OPND_U6:
        case CVM_OPND_S20: case CVM_OPND_U24: case CVM_OPND_BIT6: case CVM_OPND_VSH:
        case CVM_OPND_LANE: case CVM_OPND_FRAME: case CVM_OPND_LIT32:
            bad = parse_expr(a, s, &x);
            v->v = x;
            break;
        case CVM_OPND_LIT64:
            bad = parse_expr(a, s, &x);
            v->lit[0] = (uint64_t)x;
            break;
        case CVM_OPND_FLIT32: bad = parse_float(a, s, 0, &v->lit[0]); break;
        case CVM_OPND_FLIT64: bad = parse_float(a, s, 1, &v->lit[0]); break;
        case CVM_OPND_LIT128: bad = parse_lit128(a, s, v->lit); break;
        case CVM_OPND_REL12: case CVM_OPND_REL16: case CVM_OPND_REL24:
            bad = parse_name(a, s, "label", &it->ref[i]);
            break;
        case CVM_OPND_FN20: case CVM_OPND_FN24:
            bad = parse_name(a, s, "function", &it->ref[i]);
            break;
        case CVM_OPND_IMP24:
            bad = parse_name(a, s, "import", &it->ref[i]);
            break;
        case CVM_OPND_SYM20:
            bad = parse_name(a, s, "data symbol", &it->ref[i]);
            if (!bad) sym_ref(a, it->ref[i]);
            break;
        case CVM_OPND_MASK: {
            if (s.n < 2 || !tok_is(&s.t[0], "{") || !tok_is(&s.t[s.n - 1], "}")) {
                ERR("expected a register set {s0, s1, ...}"); bad = 1; break;
            }
            slice regs[16];
            int nr = split_commas(s.t + 1, s.n - 2, regs, 16);
            if (nr < 0) { ERR("register set too long"); bad = 1; break; }
            v->v = 0;
            for (int r = 0; r < nr && !bad; r++) {
                int file, num;
                if (regs[r].n != 1 || reg_lookup(&regs[r].t[0], &file, &num) || file != CVM_OPND_GPR ||
                    num < 9 || num > 14) {
                    ERR("register sets may only contain s0..s5"); bad = 1; break;
                }
                v->v |= 1 << (num - 9);
            }
            break;
        }
        case CVM_OPND_TABLE: {
            if (s.n < 2 || !tok_is(&s.t[0], "[") || !tok_is(&s.t[s.n - 1], "]")) {
                ERR("expected a jump table [label, ...]"); bad = 1; break;
            }
            int cap = s.n;
            slice *ls = xrealloc(NULL, (size_t)cap * sizeof *ls);
            int nl = split_commas(s.t + 1, s.n - 2, ls, cap);
            it->tabref = xrealloc(NULL, (size_t)(nl > 0 ? nl : 1) * sizeof *it->tabref);
            for (int l = 0; l < nl && !bad; l++) {
                if (ls[l].n != 1 || ls[l].t[0].k != TK_IDENT) { ERR("jump table entries must be labels"); bad = 1; break; }
                it->tabref[l] = tok_str(&ls[l].t[0]);
                in->ntable = (uint32_t)(l + 1);
            }
            free(ls);
            if (nl > 65535) { ERR("jump table has more than 65535 entries"); bad = 1; }
            break;
        }
        default:
            ERR("internal: unsupported operand kind");
            bad = 1;
        }
    }
    if (bad) { a->cur->nitems--; for (int i = 0; i < CVM_MAX_OPERANDS; i++) free(it->ref[i]);
               if (it->tabref) { for (uint32_t k = 0; k < it->in.ntable; k++) free(it->tabref[k]); free(it->tabref); }
               return; }

    if ((op & 0xF0) == 0x50) it->relaxable = 1;

    /* Range-check everything that is already known (labels come later). */
    cvm_insn probe = *in;
    probe.ntable = 0;
    for (int i = 0; i < probe.nops; i++) if (it->ref[i]) probe.val[i].v = 0;
    uint32_t tmp[8];
    char err[200];
    if (op != CVM_OP_JMPT && cvm_encode(&probe, tmp, 8, err, sizeof err) != 0) ERR("%s: %s", mn, err);
}

/* ═════════════ Directives ═════════════ */

static int want_int(assembler *a, const token *t, int n, int64_t *v) {
    slice s = { t, n };
    return parse_expr(a, s, v);
}

static void data_bytes(assembler *a, const void *p, size_t n) {
    if (a->sec == SEC_BSS) { ERR("only .zero, .align and labels are allowed in .bss"); return; }
    while (a->dlen + n > a->dcap) { a->dcap = a->dcap ? a->dcap * 2 : 256; a->data = xrealloc(a->data, a->dcap); }
    memcpy(a->data + a->dlen, p, n);
    a->dlen += n;
}

static void data_int(assembler *a, int64_t v, int size) {
    uint8_t b[8];
    for (int i = 0; i < size; i++) b[i] = (uint8_t)((uint64_t)v >> (8 * i));
    data_bytes(a, b, (size_t)size);
}

static void define_dlabel(assembler *a, const char *name) {
    if (map_get(&a->dlmap, name) >= 0) { ERR("data label '%s' defined twice", name); return; }
    GROW(a->dlabels, a->ndl, a->capdl);
    dlabel *d = &a->dlabels[a->ndl];
    d->name = xstrdup(name); d->sec = a->sec; d->line = a->line;
    d->off = a->sec == SEC_BSS ? a->bss : a->dlen;
    map_put(&a->dlmap, d->name, (int)a->ndl++);
}

static void define_label(assembler *a, const token *t) {
    char *name = tok_str(t);
    if (a->cur) {
        if (map_get(&a->cur->labels, name) >= 0) { ERR("label '%s' defined twice in this function", name); free(name); return; }
        item *it = new_item(a, IT_LABEL);
        it->ref[0] = name;
        map_put(&a->cur->labels, name, (int)(a->cur->nitems - 1));
    } else if (a->sec == SEC_DATA || a->sec == SEC_BSS) {
        if (name[0] == '.') ERR("local labels (starting with '.') are only allowed inside functions");
        else define_dlabel(a, name);
        free(name);
    } else {
        ERR("label '%s' outside of a function or data section", name);
        free(name);
    }
}

static int parse_u8_attr(assembler *a, const token *t, int n, int *i, uint8_t *out) {
    /* name '=' INT */
    if (*i + 2 >= n || !tok_is(&t[*i + 1], "=") || t[*i + 2].k != TK_INT || t[*i + 2].iv > 255) {
        ERR("expected %.*s=<0..255>", (int)t[*i].n, t[*i].s);
        return -1;
    }
    *out = (uint8_t)t[*i + 2].iv;
    *i += 2;
    return 0;
}

static void dir_func(assembler *a, const token *t, int n) {
    if (a->cur) { ERR("nested .func (missing .endfunc?)"); return; }
    if (n < 2 || t[1].k != TK_IDENT || t[1].s[0] == '.') { ERR(".func needs a function name"); return; }
    char *name = tok_str(&t[1]);
    if (map_get(&a->funcmap, name) >= 0) { ERR("function '%s' defined twice", name); free(name); return; }
    GROW(a->funcs, a->nfuncs, a->capfuncs);
    afunc *f = &a->funcs[a->nfuncs];
    memset(f, 0, sizeof *f);
    f->name = name; f->line = a->line;
    map_put(&a->funcmap, name, (int)a->nfuncs++);
    a->cur = f;
    a->sec = SEC_TEXT;
    for (int i = 2; i < n; i++) {
        if (t[i].k != TK_IDENT) { ERR("unexpected '%.*s' in .func", (int)t[i].n, t[i].s); continue; }
        if (tok_ident(&t[i], "export")) {
            f->f.flags |= CVM_FF_EXPORTED;
            GROW(a->exps, a->nexps, a->capexps);
            a->exps[a->nexps++] = (aexport){ xstrdup(name), CVM_EXPORT_FUNC, xstrdup(name), a->line };
        } else if (tok_ident(&t[i], "cold"))     f->f.flags |= CVM_FF_COLD;
        else if (tok_ident(&t[i], "inline"))     f->f.flags |= CVM_FF_INLINE_HINT;
        else if (tok_ident(&t[i], "noreturn"))   f->f.flags |= CVM_FF_NORETURN;
        else if (tok_ident(&t[i], "iparams"))    parse_u8_attr(a, t, n, &i, &f->f.n_iparams);
        else if (tok_ident(&t[i], "vparams"))    parse_u8_attr(a, t, n, &i, &f->f.n_vparams);
        else if (tok_ident(&t[i], "iresults"))   parse_u8_attr(a, t, n, &i, &f->f.n_iresults);
        else if (tok_ident(&t[i], "vresults"))   parse_u8_attr(a, t, n, &i, &f->f.n_vresults);
        else if (tok_ident(&t[i], "stackargs") || tok_ident(&t[i], "hotness")) {
            int is_sa = tok_ident(&t[i], "stackargs");
            if (i + 2 >= n || !tok_is(&t[i + 1], "=") || t[i + 2].k != TK_INT ||
                t[i + 2].iv > (is_sa ? 65535u : UINT32_MAX)) {
                ERR("expected %s=<number>", is_sa ? "stackargs" : "hotness");
            } else if (is_sa) f->f.stack_arg_bytes = (uint16_t)t[i + 2].iv;
            else f->f.hotness = (uint32_t)t[i + 2].iv;
            i += 2;
        } else ERR("unknown function attribute '%.*s'", (int)t[i].n, t[i].s);
    }
}

static void dir_import(assembler *a, const token *t, int n) {
    /* .import alias = "module"."name" attrs */
    if (n < 6 || t[1].k != TK_IDENT || !tok_is(&t[2], "=") || t[3].k != TK_STR ||
        !tok_is(&t[4], ".") || t[5].k != TK_STR) {
        ERR("syntax: .import name = \"module\".\"symbol\" [iparams=n] ...");
        return;
    }
    char *alias = tok_str(&t[1]);
    if (map_get(&a->impmap, alias) >= 0) { ERR("import '%s' declared twice", alias); free(alias); return; }
    GROW(a->imps, a->nimps, a->capimps);
    aimport *im = &a->imps[a->nimps];
    memset(im, 0, sizeof *im);
    im->alias = alias;
    im->im.module = xstrdup(t[3].str);
    im->im.name = xstrdup(t[5].str);
    map_put(&a->impmap, alias, (int)a->nimps++);
    for (int i = 6; i < n; i++) {
        if (tok_ident(&t[i], "iparams"))       parse_u8_attr(a, t, n, &i, &im->im.n_iparams);
        else if (tok_ident(&t[i], "vparams"))  parse_u8_attr(a, t, n, &i, &im->im.n_vparams);
        else if (tok_ident(&t[i], "iresults")) parse_u8_attr(a, t, n, &i, &im->im.n_iresults);
        else if (tok_ident(&t[i], "vresults")) parse_u8_attr(a, t, n, &i, &im->im.n_vresults);
        else if (tok_ident(&t[i], "may_trap")) im->im.flags |= CVM_IF_MAY_TRAP;
        else if (tok_ident(&t[i], "pure"))     im->im.flags |= CVM_IF_PURE;
        else if (tok_ident(&t[i], "noalloc"))  im->im.flags |= CVM_IF_NOALLOC;
        else ERR("unknown import attribute '%.*s'", (int)t[i].n, t[i].s);
    }
}

static void dir_data_values(assembler *a, const char *d, const token *t, int n) {
    slice vals[256];
    int nv = split_commas(t + 1, n - 1, vals, 256);
    if (nv <= 0) { ERR("%s needs at least one value (max 256 per line)", d); return; }
    for (int i = 0; i < nv; i++) {
        slice s = vals[i];
        if (!strcmp(d, ".ascii") || !strcmp(d, ".asciz")) {
            if (s.n != 1 || s.t[0].k != TK_STR) { ERR("%s expects strings", d); return; }
            data_bytes(a, s.t[0].str, s.t[0].strn);
            if (d[5] == 'z') data_int(a, 0, 1);
        } else if (!strcmp(d, ".float") || !strcmp(d, ".double")) {
            uint64_t bits;
            int is64 = d[1] == 'd';
            if (parse_float(a, s, is64, &bits)) return;
            data_int(a, (int64_t)bits, is64 ? 8 : 4);
        } else if (!strcmp(d, ".quad") && s.t[0].k == TK_IDENT && equ_lookup(a, &s.t[0], &(int64_t){0}) != 0) {
            /* symbol [+|- addend] */
            int64_t addend = 0;
            if (s.n > 1) {
                if (!tok_is(&s.t[1], "+") && !tok_is(&s.t[1], "-")) { ERR("expected '+' or '-' after symbol"); return; }
                slice rest = { s.t + 1, s.n - 1 };
                if (parse_expr(a, rest, &addend)) return;
            }
            char *name = tok_str(&s.t[0]);
            sym_ref(a, name);
            GROW(a->relocs, a->nrel, a->caprel);
            a->relocs[a->nrel++] = (areloc){ a->dlen, CVM_RELOC_DATA, name, a->line };
            data_int(a, addend, 8);
        } else {
            int64_t v;
            if (parse_expr(a, s, &v)) return;
            int size = d[1] == 'b' ? 1 : d[1] == 'h' ? 2 : d[1] == 'w' ? 4 : 8;
            if (size < 8) {
                int64_t lo = -(INT64_C(1) << (8 * size - 1)), hi = (INT64_C(1) << (8 * size)) - 1;
                if (v < lo || v > hi) { ERR("value %" PRId64 " does not fit in %s", v, d); return; }
            }
            data_int(a, v, size);
        }
    }
}

static void directive(assembler *a, const token *t, int n) {
    char d[32];
    snprintf(d, sizeof d, "%.*s", (int)t[0].n, t[0].s);
    int64_t v;

    if (!strcmp(d, ".func")) { dir_func(a, t, n); return; }
    if (!strcmp(d, ".endfunc")) {
        if (!a->cur) ERR(".endfunc without .func");
        else { a->cur->closed = 1; a->cur = NULL; }
        return;
    }
    if (!strcmp(d, ".inst")) {
        if (!a->cur) { ERR(".inst is only allowed inside a function"); return; }
        if (want_int(a, t + 1, n - 1, &v)) return;
        if (v < INT32_MIN || v > (int64_t)UINT32_MAX) { ERR(".inst value does not fit in 32 bits"); return; }
        item *it = new_item(a, IT_RAW);
        it->raw = (uint32_t)v;
        return;
    }
    if (a->cur && strcmp(d, ".equ") != 0) { ERR("directive %s is not allowed inside a function (missing .endfunc?)", d); return; }

    if (!strcmp(d, ".text"))  { a->sec = SEC_TEXT; return; }
    if (!strcmp(d, ".data"))  { a->sec = SEC_DATA; return; }
    if (!strcmp(d, ".bss"))   { a->sec = SEC_BSS;  return; }
    if (!strcmp(d, ".module")) {
        if (n != 2 || (t[1].k != TK_IDENT && t[1].k != TK_STR)) { ERR(".module expects a name"); return; }
        free(a->m->name);
        a->m->name = t[1].k == TK_STR ? xstrdup(t[1].str) : tok_str(&t[1]);
        return;
    }
    if (!strcmp(d, ".profile")) {
        if (n == 2 && tok_ident(&t[1], "native"))       a->m->profile = CVM_PROFILE_NATIVE;
        else if (n == 2 && tok_ident(&t[1], "sandbox")) a->m->profile = CVM_PROFILE_SANDBOX;
        else ERR(".profile expects 'native' or 'sandbox'");
        return;
    }
    if (!strcmp(d, ".flags")) {
        for (int i = 1; i < n; i++) {
            if (tok_is(&t[i], ",") || tok_is(&t[i], "|")) continue;
            if (tok_ident(&t[i], "deterministic"))        a->m->flags |= CVM_MF_DETERMINISTIC;
            else if (tok_ident(&t[i], "imprecise_traps")) a->m->flags |= CVM_MF_IMPRECISE_TRAPS;
            else if (tok_ident(&t[i], "auto_poll"))       a->m->flags |= CVM_MF_AUTO_POLL;
            else if (tok_ident(&t[i], "no_threads"))      a->m->flags |= CVM_MF_NO_THREADS;
            else if (t[i].k == TK_INT && t[i].iv <= UINT32_MAX) a->m->flags |= (uint32_t)t[i].iv;
            else ERR("unknown module flag '%.*s'", (int)t[i].n, t[i].s);
        }
        return;
    }
    if (!strcmp(d, ".extensions")) { if (!want_int(a, t + 1, n - 1, &v)) a->m->extensions = (uint64_t)v; return; }
    if (!strcmp(d, ".stack") || !strcmp(d, ".allocastack")) {
        if (want_int(a, t + 1, n - 1, &v)) return;
        if (v < 0 || v > UINT32_MAX) { ERR("%s value out of range", d); return; }
        if (d[1] == 's') a->m->min_stack = (uint32_t)v; else a->m->min_alloca = (uint32_t)v;
        return;
    }
    if (!strcmp(d, ".memory")) {
        slice p[2];
        int np = split_commas(t + 1, n - 1, p, 2);
        int64_t init, max = 0;
        if (np < 1 || parse_expr(a, p[0], &init) || (np == 2 && parse_expr(a, p[1], &max))) {
            if (np < 1) ERR(".memory expects initial[, max] (64 KiB pages)");
            return;
        }
        if (init < 0 || init > 65536 || max < 0 || max > 65536) { ERR(".memory: page counts must be 0..65536"); return; }
        a->m->mem_initial = (uint32_t)init; a->m->mem_max = (uint32_t)max;
        return;
    }
    if (!strcmp(d, ".entry")) {
        if (n != 2 || t[1].k != TK_IDENT) { ERR(".entry expects a function name"); return; }
        free(a->entry);
        a->entry = tok_str(&t[1]); a->entry_line = a->line;
        return;
    }
    if (!strcmp(d, ".equ")) {
        if (n < 4 || t[1].k != TK_IDENT || !(tok_is(&t[2], ",") || tok_is(&t[2], "="))) {
            ERR("syntax: .equ NAME, value"); return;
        }
        if (want_int(a, t + 3, n - 3, &v)) return;
        char *name = tok_str(&t[1]);
        int i = map_get(&a->equmap, name);
        if (i >= 0) { a->equs[i].v = v; free(name); return; }
        GROW(a->equs, a->nequ, a->capequ);
        a->equs[a->nequ] = (aequ){ name, v };
        map_put(&a->equmap, name, (int)a->nequ++);
        return;
    }
    if (!strcmp(d, ".import")) { dir_import(a, t, n); return; }
    if (!strcmp(d, ".export")) {
        /* .export "name"|name = func|sym target */
        if (n != 5 || (t[1].k != TK_STR && t[1].k != TK_IDENT) || !tok_is(&t[2], "=") ||
            !(tok_ident(&t[3], "func") || tok_ident(&t[3], "sym")) || t[4].k != TK_IDENT) {
            ERR("syntax: .export name = func|sym target"); return;
        }
        GROW(a->exps, a->nexps, a->capexps);
        a->exps[a->nexps++] = (aexport){ t[1].k == TK_STR ? xstrdup(t[1].str) : tok_str(&t[1]),
                                         tok_ident(&t[3], "func") ? CVM_EXPORT_FUNC : CVM_EXPORT_SYM,
                                         tok_str(&t[4]), a->line };
        if (tok_ident(&t[3], "sym")) { char *s = tok_str(&t[4]); sym_ref(a, s); free(s); }
        return;
    }
    if (!strcmp(d, ".sym")) {
        if (n < 2 || t[1].k != TK_IDENT) { ERR(".sym expects a data label name"); return; }
        char *name = tok_str(&t[1]);
        int idx = sym_ref(a, name);
        for (int i = 2; i < n; i++) {
            if (tok_ident(&t[i], "export")) {
                if (!(a->syms[idx].flags & CVM_SF_EXPORTED)) {
                    GROW(a->exps, a->nexps, a->capexps);
                    a->exps[a->nexps++] = (aexport){ xstrdup(name), CVM_EXPORT_SYM, xstrdup(name), a->line };
                }
                a->syms[idx].flags |= CVM_SF_EXPORTED;
            } else if (tok_ident(&t[i], "readonly"))    a->syms[idx].flags |= CVM_SF_READONLY;
            else if (tok_ident(&t[i], "threadlocal"))   a->syms[idx].flags |= CVM_SF_THREAD_LOCAL;
            else ERR("unknown symbol attribute '%.*s'", (int)t[i].n, t[i].s);
        }
        free(name);
        return;
    }

    /* data directives */
    int is_data_dir = !strcmp(d, ".byte") || !strcmp(d, ".half") || !strcmp(d, ".word") ||
                      !strcmp(d, ".quad") || !strcmp(d, ".ascii") || !strcmp(d, ".asciz") ||
                      !strcmp(d, ".float") || !strcmp(d, ".double") || !strcmp(d, ".zero") ||
                      !strcmp(d, ".align") || !strcmp(d, ".fnref");
    if (!is_data_dir) { ERR("unknown directive %s", d); return; }
    if (a->sec != SEC_DATA && a->sec != SEC_BSS) { ERR("%s is only allowed in .data or .bss", d); return; }

    if (!strcmp(d, ".zero")) {
        if (want_int(a, t + 1, n - 1, &v)) return;
        if (v < 0 || v > (INT64_C(1) << 32)) { ERR(".zero size out of range"); return; }
        if (a->sec == SEC_BSS) { a->bss += (uint64_t)v; return; }
        for (int64_t k = 0; k < v; k++) data_int(a, 0, 1);
        return;
    }
    if (!strcmp(d, ".align")) {
        if (want_int(a, t + 1, n - 1, &v)) return;
        if (v < 1 || v > 65536 || (v & (v - 1))) { ERR(".align expects a power of two (1..65536)"); return; }
        if ((uint32_t)v > a->align) a->align = (uint32_t)v;
        if (a->sec == SEC_BSS) a->bss = (a->bss + (uint64_t)v - 1) & ~((uint64_t)v - 1);
        else while (a->dlen % (uint64_t)v) data_int(a, 0, 1);
        return;
    }
    if (!strcmp(d, ".fnref")) {
        if (n < 2 || t[1].k != TK_IDENT) { ERR(".fnref expects a function name"); return; }
        int64_t addend = 0;
        if (n > 2) {
            if (!tok_is(&t[2], "+") && !tok_is(&t[2], "-")) { ERR("expected '+' or '-' after function name"); return; }
            if (want_int(a, t + 2, n - 2, &addend)) return;
        }
        GROW(a->relocs, a->nrel, a->caprel);
        a->relocs[a->nrel++] = (areloc){ a->dlen, CVM_RELOC_FUNC, tok_str(&t[1]), a->line };
        data_int(a, addend, 8);
        return;
    }
    dir_data_values(a, d, t, n);
}

/* ═════════════ Line driver ═════════════ */

static void process_line(assembler *a, const char *p, const char *end) {
    if (lex_line(a, p, end)) { free_line_strs(a); return; }
    const token *t = a->toks;
    int n = a->ntoks;
    while (n >= 2 && t[0].k == TK_IDENT && tok_is(&t[1], ":")) {
        define_label(a, &t[0]);
        t += 2; n -= 2;
    }
    if (n > 0) {
        if (t[0].k != TK_IDENT) ERR("expected an instruction or directive");
        else if (t[0].s[0] == '.') directive(a, t, n);
        else if (!a->cur) ERR("instruction outside of a function (use .func ... .endfunc)");
        else parse_instruction(a, t, n);
    }
    free_line_strs(a);
}

/* ═════════════ Layout and encoding ═════════════ */

static int label_target(assembler *a, afunc *f, const char *name, int line, uint32_t *off) {
    int i = map_get(&f->labels, name);
    if (i < 0) { diag(a, line, "undefined label '%s' in function '%s'", name, f->name); return -1; }
    *off = f->items[i].off;
    return 0;
}

static void layout_function(afunc *f) {
    /* Iterate until no more branches need the long form (monotonic). */
    for (int changed = 1; changed;) {
        changed = 0;
        uint32_t off = 0;
        for (size_t i = 0; i < f->nitems; i++) {
            item *it = &f->items[i];
            it->off = off;
            if (it->kind == IT_INSN) off += cvm_insn_size(&it->in) + (it->longform ? 1 : 0);
            else if (it->kind == IT_RAW) off += 1;
        }
        f->words = off;
        for (size_t i = 0; i < f->nitems; i++) {
            item *it = &f->items[i];
            if (it->kind != IT_INSN || !it->relaxable || it->longform) continue;
            for (int k = 0; k < it->in.nops; k++) {
                cvm_opnd_kind kind = (cvm_opnd_kind)it->in.tmpl[k].kind;
                if (kind != CVM_OPND_REL12 && kind != CVM_OPND_REL16) continue;
                int li = map_get(&f->labels, it->ref[k]);
                if (li < 0) continue;   /* reported during encoding */
                int64_t rel = (int64_t)f->items[li].off - it->off;
                int64_t lim = kind == CVM_OPND_REL12 ? 2048 : 32768;
                if (rel < -lim || rel >= lim) { it->longform = 1; changed = 1; }
            }
        }
    }
}

static int resolve_index(assembler *a, strmap *map, const char *name, int line, const char *what) {
    int i = map_get(map, name);
    if (i < 0) diag(a, line, "undefined %s '%s'", what, name);
    return i;
}

static void encode_function(assembler *a, afunc *f, uint32_t *code, unsigned *lines) {
    char err[200];
    for (size_t i = 0; i < f->nitems; i++) {
        item *it = &f->items[i];
        if (it->kind == IT_LABEL) continue;
        uint32_t words = it->kind == IT_RAW ? 1 : cvm_insn_size(&it->in) + (it->longform ? 1 : 0);
        for (uint32_t k = 0; k < words; k++) lines[it->off + k] = (unsigned)it->line;
        if (it->kind == IT_RAW) { code[it->off] = it->raw; continue; }
        cvm_insn in = it->in;
        int ok = 1;
        for (int k = 0; k < in.nops && ok; k++) {
            if (!it->ref[k]) continue;
            uint32_t target;
            int idx;
            switch ((cvm_opnd_kind)in.tmpl[k].kind) {
            case CVM_OPND_REL12: case CVM_OPND_REL16: case CVM_OPND_REL24:
                if (label_target(a, f, it->ref[k], it->line, &target)) { ok = 0; break; }
                in.val[k].v = (int64_t)target - it->off;
                break;
            case CVM_OPND_FN20: case CVM_OPND_FN24:
                idx = resolve_index(a, &a->funcmap, it->ref[k], it->line, "function");
                if (idx < 0) { ok = 0; break; }
                in.val[k].v = idx;
                if (in.opcode == CVM_OP_LFN) a->funcs[idx].f.flags |= CVM_FF_ADDRESS_TAKEN;
                break;
            case CVM_OPND_IMP24:
                idx = resolve_index(a, &a->impmap, it->ref[k], it->line, "import");
                if (idx < 0) { ok = 0; break; }
                in.val[k].v = idx;
                break;
            case CVM_OPND_SYM20:
                in.val[k].v = map_get(&a->symmap, it->ref[k]);
                break;
            default:
                break;
            }
        }
        int32_t *tab = NULL;
        if (in.opcode == CVM_OP_JMPT) {
            tab = xrealloc(NULL, (in.ntable ? in.ntable : 1) * sizeof *tab);
            for (uint32_t e = 0; e < in.ntable && ok; e++) {
                uint32_t target;
                if (label_target(a, f, it->tabref[e], it->line, &target)) ok = 0;
                else tab[e] = (int32_t)((int64_t)target - it->off);
            }
            in.table = tab;
        }
        if (ok) {
            uint32_t at = it->off;
            if (it->longform) {
                /* inverted branch over a JMP: b!cond ..., +2 ; jmp target */
                cvm_insn inv = in, jmp;
                int rel_k = -1;
                for (int k = 0; k < in.nops; k++)
                    if (in.tmpl[k].kind == CVM_OPND_REL12 || in.tmpl[k].kind == CVM_OPND_REL16) rel_k = k;
                int64_t target_rel = in.val[rel_k].v;
                inv.opcode = (uint8_t)inverse_branch(in.opcode);
                inv.val[rel_k].v = 2;
                cvm_insn_init(&jmp, CVM_OP_JMP, -1);
                jmp.val[0].v = target_rel - 1;
                if (cvm_encode(&inv, code + at, 1, err, sizeof err) != 0 ||
                    cvm_encode(&jmp, code + at + 1, 1, err, sizeof err) != 0)
                    diag(a, it->line, "%s", err);
            } else if (cvm_encode(&in, code + at, cvm_insn_size(&in), err, sizeof err) != 0) {
                char mn[48];
                snprintf(mn, sizeof mn, "%s", in.subop >= 0 ? cvm_subop_table[in.subop].mnemonic
                                                            : cvm_opinfo_table[in.opcode].mnemonic);
                diag(a, it->line, "%s: %s", mn, err);
            }
        }
        free(tab);
    }
}

static int cmp_export(const void *x, const void *y) {
    const cvm_export *a = x, *b = y;
    if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
    if (a->index != b->index) return a->index < b->index ? -1 : 1;
    return strcmp(a->name ? a->name : "", b->name ? b->name : "");
}

static void finish(assembler *a) {
    cvm_module *m = a->m;
    if (a->cur) { diag(a, a->cur->line, "function '%s' has no .endfunc", a->cur->name); a->cur = NULL; }

    /* functions: layout, then encode (all indices are known now) */
    uint64_t total = 0;
    for (size_t i = 0; i < a->nfuncs; i++) {
        layout_function(&a->funcs[i]);
        if (a->funcs[i].words > CVM_MAX_FUNC_WORDS)
            diag(a, a->funcs[i].line, "function '%s' is larger than 4M words", a->funcs[i].name);
        total += a->funcs[i].words;
    }
    m->code_words = (size_t)total;
    m->code = calloc(total ? total : 1, 4);
    a->linemap = calloc(total ? total : 1, sizeof *a->linemap);
    m->funcs = calloc(a->nfuncs ? a->nfuncs : 1, sizeof *m->funcs);
    m->nfuncs = a->nfuncs;
    uint32_t off = 0;
    for (size_t i = 0; i < a->nfuncs; i++) {
        afunc *f = &a->funcs[i];
        encode_function(a, f, m->code + off, a->linemap + off);
        if (f->words == 0) diag(a, f->line, "function '%s' is empty", f->name);
        f->f.code_offset = off;
        f->f.code_words = f->words;
        off += f->words;
    }

    /* relocations (may mark functions address-taken) */
    m->relocs = calloc(a->nrel ? a->nrel : 1, sizeof *m->relocs);
    m->nrelocs = a->nrel;
    for (size_t i = 0; i < a->nrel; i++) {
        areloc *r = &a->relocs[i];
        int idx = r->kind == CVM_RELOC_FUNC ? resolve_index(a, &a->funcmap, r->target, r->line, "function")
                                            : map_get(&a->symmap, r->target);
        if (idx >= 0 && r->kind == CVM_RELOC_FUNC) a->funcs[idx].f.flags |= CVM_FF_ADDRESS_TAKEN;
        m->relocs[i] = (cvm_reloc){ r->site, (uint32_t)r->kind, idx < 0 ? 0 : (uint32_t)idx };
    }

    for (size_t i = 0; i < a->nfuncs; i++) {
        m->funcs[i] = a->funcs[i].f;
        m->funcs[i].name = xstrdup(a->funcs[i].name);
    }

    /* data */
    m->data_align = a->align;
    m->data_init = a->dlen;
    uint64_t bss_base = (a->dlen + a->align - 1) & ~((uint64_t)a->align - 1);
    m->data_total = a->bss ? bss_base + a->bss : a->dlen;
    m->data = xrealloc(NULL, a->dlen);
    if (a->dlen) memcpy(m->data, a->data, a->dlen);

    /* symbols */
    m->syms = calloc(a->nsyms ? a->nsyms : 1, sizeof *m->syms);
    m->nsyms = a->nsyms;
    for (size_t i = 0; i < a->nsyms; i++) {
        int dl = map_get(&a->dlmap, a->syms[i].name);
        if (dl < 0) diag(a, a->syms[i].line, "undefined data label '%s'", a->syms[i].name);
        uint64_t o = 0;
        if (dl >= 0) o = a->dlabels[dl].sec == SEC_BSS ? bss_base + a->dlabels[dl].off : a->dlabels[dl].off;
        m->syms[i] = (cvm_sym){ xstrdup(a->syms[i].name), o, a->syms[i].flags };
    }

    /* imports */
    m->imports = calloc(a->nimps ? a->nimps : 1, sizeof *m->imports);
    m->nimports = a->nimps;
    for (size_t i = 0; i < a->nimps; i++) {
        m->imports[i] = a->imps[i].im;
        a->imps[i].im.module = a->imps[i].im.name = NULL;   /* ownership moved */
    }

    /* exports: resolved and sorted canonically */
    m->exports = calloc(a->nexps ? a->nexps : 1, sizeof *m->exports);
    for (size_t i = 0; i < a->nexps; i++) {
        aexport *e = &a->exps[i];
        int idx = e->kind == CVM_EXPORT_FUNC ? resolve_index(a, &a->funcmap, e->target, e->line, "function")
                                             : map_get(&a->symmap, e->target);
        if (idx < 0) continue;
        for (size_t j = 0; j < m->nexports; j++)
            if (strcmp(m->exports[j].name, e->name) == 0) diag(a, e->line, "export '%s' declared twice", e->name);
        m->exports[m->nexports++] = (cvm_export){ xstrdup(e->name), (uint32_t)e->kind, (uint32_t)idx };
    }
    qsort(m->exports, m->nexports, sizeof *m->exports, cmp_export);

    if (a->entry) {
        int idx = resolve_index(a, &a->funcmap, a->entry, a->entry_line, "function");
        if (idx >= 0) m->entry_func = (uint32_t)idx;
    }
}

static void cleanup(assembler *a) {
    for (size_t i = 0; i < a->nfuncs; i++) {
        afunc *f = &a->funcs[i];
        for (size_t k = 0; k < f->nitems; k++) {
            item *it = &f->items[k];
            for (int j = 0; j < CVM_MAX_OPERANDS; j++) free(it->ref[j]);
            if (it->tabref) { for (uint32_t e = 0; e < it->in.ntable; e++) free(it->tabref[e]); free(it->tabref); }
        }
        free(f->items);
        map_free(&f->labels);
        free(f->name);
    }
    free(a->funcs); map_free(&a->funcmap);
    for (size_t i = 0; i < a->ndl; i++) free(a->dlabels[i].name);
    free(a->dlabels); map_free(&a->dlmap);
    for (size_t i = 0; i < a->nsyms; i++) free(a->syms[i].name);
    free(a->syms); map_free(&a->symmap);
    for (size_t i = 0; i < a->nimps; i++) { free(a->imps[i].alias); free(a->imps[i].im.module); free(a->imps[i].im.name); }
    free(a->imps); map_free(&a->impmap);
    for (size_t i = 0; i < a->nexps; i++) { free(a->exps[i].name); free(a->exps[i].target); }
    free(a->exps);
    for (size_t i = 0; i < a->nrel; i++) free(a->relocs[i].target);
    free(a->relocs);
    for (size_t i = 0; i < a->nequ; i++) free(a->equs[i].name);
    free(a->equs); map_free(&a->equmap);
    free(a->entry);
    free(a->data);
    free(a->toks);
    free_line_strs(a);
    free(a->strs);
}

int cvm_assemble(const char *src, size_t len, const cvm_asm_opts *opts, cvm_module *out) {
    assembler a;
    memset(&a, 0, sizeof a);
    a.opts = opts;
    a.fname = opts && opts->filename ? opts->filename : "<input>";
    a.max_errors = opts && opts->max_errors > 0 ? opts->max_errors : 50;
    a.align = 16;
    a.sec = SEC_TEXT;
    a.m = out;
    cvm_module_init(out);

    const char *p = src, *end = src + len;
    while (p < end && a.errors <= a.max_errors) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        a.line++;
        process_line(&a, p, le);
        p = nl ? nl + 1 : end;
    }
    if (a.errors == 0) finish(&a);
    int errors = a.errors;
    if (errors == 0 && opts && opts->line_map) { *opts->line_map = a.linemap; a.linemap = NULL; }
    free(a.linemap);
    cleanup(&a);
    if (errors) cvm_module_free(out);
    return errors;
}
