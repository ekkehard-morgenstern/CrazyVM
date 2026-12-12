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

/* Cz lexer (08-language.md §6).
 *
 * Token classes are matched with regex(3), using the regexes of part 1 of
 * 08-language.ebnf verbatim (test_czlex checks that). The first character
 * picks the candidate classes; among them the longest match wins, and on a
 * tie the one listed first. Punctuators come from a table and keywords from
 * a hash table. Literal values are decoded after matching.
 *
 * Every regex runs in the C locale, so bracket expressions work on bytes; the
 * file is checked for valid UTF-8 beforehand. Each match is bounded by the
 * end of the current line (REG_STARTEND), so the cost per token does not
 * depend on the size of the file. Only block comments may cross lines. */
#define _POSIX_C_SOURCE 200809L   /* newlocale, uselocale */

#include <errno.h>
#include <float.h>
#include <locale.h>
#include <math.h>
#include <regex.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "lex.h"

/* ── Token regexes (08-language.ebnf part 1, with \n \t \/ resolved) ─────── */

enum { RX_LCOMMENT, RX_BCOMMENT, RX_LINE_MARKER, RX_PRAGMA, RX_IDENT, RX_INT, RX_FLOAT1, RX_FLOAT2, RX_CHAR, RX_STRING, RX_N };

static const struct { const char *rule, *re; } patterns[RX_N] = {
    { "COMMENT",            "//[^\n]*" },
    { "COMMENT",            "/\\*([^*]|\\*+[^*/])*\\*+/" },
    { "LINE_MARKER",        "#[ \t]*(line[ \t]+)?[0-9]+([ \t]+\"([^\"\\\\\n]|\\\\.)*\"([ \t]+[0-9]+)*)?[ \t]*" },
    { "PRAGMA",             "#[ \t]*pragma([ \t][^\n]*)?" },
    { "IDENTIFIER",         "[A-Za-z_][A-Za-z0-9_]*" },
    { "INTEGER_CONSTANT",   "(0[xX][0-9A-Fa-f]+|0[bB][01]+|0[0-7]*|[1-9][0-9]*)[uU]?" },
    { "FLOATING_CONSTANT",  "([0-9]+\\.[0-9]*|\\.[0-9]+)([eE][+-]?[0-9]+)?[fF]?" },
    { "FLOATING_CONSTANT",  "[0-9]+[eE][+-]?[0-9]+[fF]?" },
    { "CHARACTER_CONSTANT", "'([^'\\\\\n]|\\\\.)+'" },
    { "STRING_LITERAL",     "\"([^\"\\\\\n]|\\\\.)*\"" },
};

const char *cz_lex_pattern(int i, const char **rule) {
    if (i < 0 || i >= RX_N) return NULL;
    if (rule) *rule = patterns[i].rule;
    return patterns[i].re;
}

/* ── Keywords and punctuators ────────────────────────────────────────────── */

static const char *const tok_names[CZ_T_COUNT] = {
    [CZ_T_EOF] = "end of file", [CZ_T_IDENT] = "identifier", [CZ_T_INT] = "integer constant",
    [CZ_T_FLOAT] = "floating constant", [CZ_T_CHAR] = "character constant",
    [CZ_T_STRING] = "string literal", [CZ_T_PRAGMA] = "pragma",
#define CZ_KW(id, s) [CZ_K_##id] = s,
#define CZ_PUNCT(id, s) [CZ_P_##id] = s,
#include "tokens.def"
};

const char *cz_tok_name(int kind) {
    return kind >= 0 && kind < CZ_T_COUNT && tok_names[kind] ? tok_names[kind] : "?";
}

static const struct { const char *s; uint8_t len; uint16_t kind; } puncts[] = {
#define CZ_PUNCT(id, s) { s, sizeof s - 1, CZ_P_##id },
#include "tokens.def"
};

enum { KW_RESERVED = CZ_T_COUNT, KW_SLOTS = 256 };

typedef struct kw_slot { const char *s; uint16_t len, kind; } kw_slot;

static unsigned kw_hash(const char *s, size_t n) {
    unsigned h = 2166136261u;                   /* FNV-1a */
    for (size_t k = 0; k < n; k++) h = (h ^ (unsigned char)s[k]) * 16777619u;
    return h;
}

static void kw_add(kw_slot *t, const char *s, uint16_t kind) {
    size_t n = strlen(s);
    unsigned h = kw_hash(s, n) & (KW_SLOTS - 1);
    while (t[h].s) h = (h + 1) & (KW_SLOTS - 1);
    t[h] = (kw_slot){ s, (uint16_t)n, kind };
}

static int kw_find(const kw_slot *t, const char *s, size_t n) {
    for (unsigned h = kw_hash(s, n) & (KW_SLOTS - 1); t[h].s; h = (h + 1) & (KW_SLOTS - 1))
        if (t[h].len == n && memcmp(t[h].s, s, n) == 0) return t[h].kind;
    return CZ_T_IDENT;
}

/* ── Lexer object ────────────────────────────────────────────────────────── */

typedef struct cz_buf { char *p; size_t n, cap; } cz_buf;

struct cz_lexer {
    cz_ctx *c;
    locale_t cloc;
    regex_t rx[RX_N];
    kw_slot kw[KW_SLOTS];
    cz_buf str;                 /* the decoded bytes of the string being joined */
    cz_buf name;                /* a file name from a line marker */
};

cz_lexer *cz_lexer_new(cz_ctx *c) {
    cz_lexer *L = calloc(1, sizeof *L);
    if (!L) return NULL;
    L->c = c;
    L->cloc = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    if (L->cloc == (locale_t)0) {
        cz_error(c, (cz_pos){ UINT32_MAX, 0, 0 }, "cannot create the C locale");
        free(L);
        return NULL;
    }
    locale_t old = uselocale(L->cloc);
    int i;
    for (i = 0; i < RX_N; i++) {
        size_t n = strlen(patterns[i].re);
        char *full = malloc(n + 4);
        if (!full) break;
        memcpy(full, "^(", 2);                 /* anchored at the current position */
        memcpy(full + 2, patterns[i].re, n);
        memcpy(full + 2 + n, ")", 2);
        int rc = regcomp(&L->rx[i], full, REG_EXTENDED);
        free(full);
        if (rc) {
            char msg[128];
            regerror(rc, &L->rx[i], msg, sizeof msg);
            cz_error(c, (cz_pos){ UINT32_MAX, 0, 0 }, "regex for %s: %s", patterns[i].rule, msg);
            break;
        }
    }
    uselocale(old);
    if (i < RX_N) {
        while (i--) regfree(&L->rx[i]);
        freelocale(L->cloc);
        free(L);
        return NULL;
    }
#define CZ_KW(id, s) kw_add(L->kw, s, CZ_K_##id);
#define CZ_RESERVED(s) kw_add(L->kw, s, KW_RESERVED);
#include "tokens.def"
    return L;
}

void cz_lexer_free(cz_lexer *L) {
    if (!L) return;
    for (int i = 0; i < RX_N; i++) regfree(&L->rx[i]);
    freelocale(L->cloc);
    free(L->str.p);
    free(L->name.p);
    free(L);
}

void cz_tokens_free(cz_tokens *t) {
    free(t->v);
    t->v = NULL;
    t->n = t->cap = 0;
}

/* ── Scanning state ──────────────────────────────────────────────────────── */

typedef struct lx {
    cz_lexer *L;
    cz_ctx *c;
    cz_tokens *out;
    char *s;                    /* the source (a NUL-terminated copy) */
    size_t n, i;                /* length, current offset */
    uint32_t file, line;        /* presumed file and line (line markers change them) */
    size_t ls;                  /* offset where the current physical line starts */
    size_t eol;                 /* end of the current line (its '\n', or n) */
    size_t cp;                  /* column cache: column cc is at offset cp */
    uint32_t cc;
    bool bol;                   /* no token yet on this line */
    size_t str;                 /* index of the string token being joined, or SIZE_MAX */
} lx;

static void buf_put(cz_buf *b, const void *p, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n) cap *= 2;
        char *nb = realloc(b->p, cap);
        if (!nb) { fputs("czc: out of memory\n", stderr); abort(); }
        b->p = nb;
        b->cap = cap;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static const char *buf_data(const cz_buf *b) { return b->p ? b->p : ""; }

static uint32_t col_at(lx *x, size_t off) {
    if (off < x->cp) { x->cp = x->ls; x->cc = 1; }
    for (; x->cp < off; x->cp++)
        if (((unsigned char)x->s[x->cp] & 0xC0) != 0x80) x->cc++;
    return x->cc;
}

static cz_pos pos_at(lx *x, size_t off) {
    return (cz_pos){ x->file, x->line, col_at(x, off) };
}

static size_t line_end(lx *x) {
    if (x->eol < x->i || x->eol == SIZE_MAX) {
        const char *nl = memchr(x->s + x->i, '\n', x->n - x->i);
        x->eol = nl ? (size_t)(nl - x->s) : x->n;
    }
    return x->eol;
}

/* Move to offset `to`, counting the newlines passed. */
static void advance(lx *x, size_t to) {
    const char *p = x->s + x->i, *e = x->s + to;
    while ((p = memchr(p, '\n', (size_t)(e - p))) != NULL) {
        x->line++;
        x->ls = x->cp = (size_t)(p - x->s) + 1;
        x->cc = 1;
        x->bol = true;
        p++;
    }
    x->i = to;
}

/* Length of the match of regex k at the current offset, ending at or before
 * `limit`; 0 if there is none (no token class matches the empty string). */
static size_t rx(lx *x, int k, size_t limit) {
    regmatch_t m[1];
    char *s = x->s + x->i;
    size_t avail = limit - x->i;
#ifdef REG_STARTEND
    m[0].rm_so = 0;
    m[0].rm_eo = (regoff_t)avail;
    if (regexec(&x->L->rx[k], s, 1, m, REG_STARTEND) != 0) return 0;
#else
    char save = s[avail];                       /* the copy is ours: end it at the limit */
    s[avail] = 0;
    int rc = regexec(&x->L->rx[k], s, 1, m, 0);
    s[avail] = save;
    if (rc != 0) return 0;
#endif
    return m[0].rm_so == 0 && m[0].rm_eo > 0 ? (size_t)m[0].rm_eo : 0;
}

static void flush_string(lx *x) {
    if (x->str == SIZE_MAX) return;
    cz_token *t = &x->out->v[x->str];
    t->v.s.ptr = cz_strndup(&x->c->arena, buf_data(&x->L->str), x->L->str.n);
    t->v.s.len = x->L->str.n;
    x->str = SIZE_MAX;
}

static cz_token *emit(lx *x, int kind, size_t start, size_t len) {
    if (kind != CZ_T_STRING) flush_string(x);
    cz_tokens *o = x->out;
    if (o->n == o->cap) {
        size_t cap = o->cap ? 2 * o->cap : 1024;
        cz_token *v = realloc(o->v, cap * sizeof *v);
        if (!v) { fputs("czc: out of memory\n", stderr); abort(); }
        o->v = v;
        o->cap = cap;
    }
    cz_token *t = &o->v[o->n++];
    memset(t, 0, sizeof *t);
    t->kind = (uint16_t)kind;
    t->pos = pos_at(x, start);
    t->text = x->s + start;
    t->len = (uint32_t)len;
    x->bol = false;
    return t;
}

static bool is_ident_char(int ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
}

static int hexval(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    ch |= 0x20;
    return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
}

/* Decode the UTF-8 sequence at p (already validated); *n gets its length. */
static uint32_t utf8_decode(const unsigned char *p, size_t *n) {
    if (p[0] < 0x80) { *n = 1; return p[0]; }
    if (p[0] < 0xE0) { *n = 2; return (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F); }
    if (p[0] < 0xF0) { *n = 3; return (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F); }
    *n = 4;
    return (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12 | (uint32_t)(p[2] & 0x3F) << 6 | (p[3] & 0x3F);
}

static size_t utf8_encode(uint32_t cp, char *b) {
    if (cp < 0x80) { b[0] = (char)cp; return 1; }
    if (cp < 0x800) { b[0] = (char)(0xC0 | cp >> 6); b[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        b[0] = (char)(0xE0 | cp >> 12); b[1] = (char)(0x80 | (cp >> 6 & 0x3F)); b[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    b[0] = (char)(0xF0 | cp >> 18); b[1] = (char)(0x80 | (cp >> 12 & 0x3F));
    b[2] = (char)(0x80 | (cp >> 6 & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Offset of the first byte that is not valid UTF-8 (or is a NUL), or n. */
static size_t utf8_check(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c < 0x80) {
            if (c == 0) return i;
            i++;
            continue;
        }
        size_t len;
        unsigned lo = 0x80, hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) len = 2;
        else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            if (c == 0xE0) lo = 0xA0;           /* overlong */
            if (c == 0xED) hi = 0x9F;           /* surrogates */
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            if (c == 0xF0) lo = 0x90;           /* overlong */
            if (c == 0xF4) hi = 0x8F;           /* above U+10FFFF */
        } else return i;
        if (n - i < len) return i;
        if (s[i + 1] < lo || s[i + 1] > hi) return i;
        for (size_t k = 2; k < len; k++)
            if ((s[i + k] & 0xC0) != 0x80) return i;
        i += len;
    }
    return n;
}

/* ── Literals ────────────────────────────────────────────────────────────── */

enum { D_CODEPOINT, D_BYTE, D_ERROR };

/* Decode one character or escape sequence of a string or character literal
 * at s[*k] (with *k < end). */
static int decode_one(lx *x, size_t *k, size_t end, uint32_t *val) {
    const unsigned char *s = (const unsigned char *)x->s;
    size_t at = *k;
    if (s[at] != '\\') {
        size_t n;
        *val = utf8_decode(s + at, &n);
        *k = at + n;
        return D_CODEPOINT;
    }
    unsigned char e = s[at + 1];              /* the regex guarantees a character after "\" */
    *k = at + 2;
    switch (e) {
    case 'n': *val = '\n'; return D_CODEPOINT;
    case 't': *val = '\t'; return D_CODEPOINT;
    case 'r': *val = '\r'; return D_CODEPOINT;
    case 'f': *val = '\f'; return D_CODEPOINT;
    case 'v': *val = '\v'; return D_CODEPOINT;
    case 'a': *val = 7; return D_CODEPOINT;
    case 'b': *val = 8; return D_CODEPOINT;
    case 'e': *val = 27; return D_CODEPOINT;
    case '\\': case '\'': case '"': *val = e; return D_CODEPOINT;
    case '0':
        if (*k < end && s[*k] >= '0' && s[*k] <= '7') {
            /* C would read an octal escape here: refuse rather than differ silently */
            cz_error(x->c, pos_at(x, at), "octal escape sequences are not supported; use \\xHH");
            while (*k < end && s[*k] >= '0' && s[*k] <= '7') ++*k;
            return D_ERROR;
        }
        *val = 0;
        return D_BYTE;
    case 'x': case 'u': case 'U': {
        int digits = e == 'x' ? 2 : e == 'u' ? 4 : 8;
        uint32_t v = 0;
        for (int d = 0; d < digits; d++) {
            int h = *k < end ? hexval(s[*k]) : -1;
            if (h < 0) {
                cz_error(x->c, pos_at(x, at), "\\%c must be followed by %d hex digits", e, digits);
                return D_ERROR;
            }
            v = v << 4 | (uint32_t)h;
            ++*k;
        }
        *val = v;
        if (e == 'x') return D_BYTE;
        if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
            cz_error(x->c, pos_at(x, at), "\\%c%0*X is not a Unicode code point", e, digits, v);
            return D_ERROR;
        }
        return D_CODEPOINT;
    }
    default:
        if (e >= 0x80) {
            size_t n;
            uint32_t cp = utf8_decode(s + at + 1, &n);
            *k = at + 1 + n;
            cz_error(x->c, pos_at(x, at), "unknown escape sequence '\\' followed by U+%04X", cp);
        } else if (e >= 0x20 && e < 0x7F) {
            cz_error(x->c, pos_at(x, at), "unknown escape sequence '\\%c'", e);
        } else {
            cz_error(x->c, pos_at(x, at), "unknown escape sequence '\\' followed by U+%04X", e);
        }
        return D_ERROR;
    }
}

static void lex_string(lx *x, size_t start, size_t len) {
    if (x->str == SIZE_MAX) {
        emit(x, CZ_T_STRING, start, len);
        x->str = x->out->n - 1;
        x->L->str.n = 0;
    } else {                                  /* join with the literal before */
        cz_token *t = &x->out->v[x->str];
        t->len = (uint32_t)(start + len - (size_t)(t->text - x->s));
        x->bol = false;
    }
    size_t k = start + 1, end = start + len - 1;
    while (k < end) {
        uint32_t v;
        int r = decode_one(x, &k, end, &v);
        if (r == D_BYTE) {
            char b = (char)v;
            buf_put(&x->L->str, &b, 1);
        } else if (r == D_CODEPOINT) {
            char b[4];
            buf_put(&x->L->str, b, utf8_encode(v, b));
        }
    }
}

static void lex_char(lx *x, size_t start, size_t len) {
    cz_token *t = emit(x, CZ_T_CHAR, start, len);
    size_t k = start + 1, end = start + len - 1;
    uint32_t v = 0;
    int r = decode_one(x, &k, end, &v);
    if (k < end) {
        if (r != D_ERROR)
            cz_error(x->c, t->pos, "a character constant holds one character; use a string literal for more");
        return;
    }
    t = &x->out->v[x->out->n - 1];
    t->v.i = r == D_ERROR ? 0 : v;
}

static void lex_int(lx *x, cz_token *t) {
    const char *p = t->text;
    size_t n = t->len;
    if ((p[n - 1] | 0x20) == 'u') {
        t->flags |= CZ_TF_UNSIGNED;
        n--;
    }
    unsigned base = 10;
    size_t k = 0;
    if (n > 1 && p[0] == '0') {
        if ((p[1] | 0x20) == 'x') base = 16, k = 2;
        else if ((p[1] | 0x20) == 'b') base = 2, k = 2;
        else base = 8, k = 1;
    }
    uint64_t v = 0;
    for (; k < n; k++) {
        unsigned d = (unsigned)hexval((unsigned char)p[k]);
        if (v > (UINT64_MAX - d) / base) {
            cz_error(x->c, t->pos, "integer constant '%.*s' does not fit in 64 bits", (int)t->len, t->text);
            v = 0;
            break;
        }
        v = v * base + d;
    }
    t->v.i = v;
}

static void lex_float(lx *x, cz_token *t) {
    size_t n = t->len;
    if ((t->text[n - 1] | 0x20) == 'f') {
        t->flags |= CZ_TF_FLOAT32;
        n--;
    }
    char buf[64], *b = n < sizeof buf ? buf : malloc(n + 1);
    if (!b) { fputs("czc: out of memory\n", stderr); abort(); }
    memcpy(b, t->text, n);
    b[n] = 0;
    errno = 0;
    double v = strtod(b, NULL);               /* C locale: "." is the decimal point */
    if (b != buf) free(b);
    if (isinf(v) || ((t->flags & CZ_TF_FLOAT32) && fabs(v) > FLT_MAX)) {
        cz_error(x->c, t->pos, "floating constant '%.*s' is too large for %s", (int)t->len, t->text,
                 t->flags & CZ_TF_FLOAT32 ? "float32" : "float64");
        v = 0;
    } else if ((v == 0 && errno == ERANGE) || ((t->flags & CZ_TF_FLOAT32) && v != 0 && (float)v == 0)) {
        cz_warning(x->c, t->pos, "floating constant '%.*s' is too small for %s: it becomes 0", (int)t->len, t->text,
                   t->flags & CZ_TF_FLOAT32 ? "float32" : "float64");
        v = 0;
    }
    t->v.f = v;
}

static void lex_number(lx *x, size_t eol) {
    size_t a = rx(x, RX_INT, eol), b = rx(x, RX_FLOAT1, eol), c = rx(x, RX_FLOAT2, eol);
    size_t start = x->i, len = a;
    int kind = CZ_T_INT;
    if (b > len) len = b, kind = CZ_T_FLOAT;
    if (c > len) len = c, kind = CZ_T_FLOAT;
    size_t end = start + len;
    if (end < eol && (is_ident_char((unsigned char)x->s[end]) || x->s[end] == '.')) {
        /* "1ul", "0x", "08", "1.2.3", "1e": one bad constant, not several tokens */
        while (end < eol && (is_ident_char((unsigned char)x->s[end]) || x->s[end] == '.')) end++;
        cz_token *t = emit(x, kind, start, end - start);
        cz_error(x->c, t->pos, "invalid numeric constant '%.*s'", (int)(end - start), x->s + start);
        x->i = end;
        return;
    }
    cz_token *t = emit(x, kind, start, len);
    if (kind == CZ_T_INT) lex_int(x, t);
    else lex_float(x, t);
    x->i = end;
}

/* ── # lines ─────────────────────────────────────────────────────────────── */

/* "# 12 "name" 1 3" or "#line 12 "name"": the next line is line 12 of name. */
static void line_marker(lx *x, size_t p, size_t end) {
    const char *s = x->s;
    p++;                                        /* "#" */
    while (s[p] == ' ' || s[p] == '\t') p++;
    if (s[p] == 'l') {
        p += 4;
        while (s[p] == ' ' || s[p] == '\t') p++;
    }
    size_t num_at = p;
    uint64_t line = 0;
    while (s[p] >= '0' && s[p] <= '9') {
        line = line * 10 + (uint64_t)(s[p++] - '0');
        if (line > UINT32_MAX - 1) {
            cz_error(x->c, pos_at(x, num_at), "line number in line marker is too large");
            return;
        }
    }
    while (p < end && (s[p] == ' ' || s[p] == '\t')) p++;
    if (p < end && s[p] == '"') {
        /* cpp writes "\\" and "\"" for those characters, and \ooo for others */
        cz_buf *nb = &x->L->name;
        nb->n = 0;
        for (p++; s[p] != '"'; p++) {
            char ch = s[p];
            if (ch == '\\') {
                ch = s[++p];
                if (ch >= '0' && ch <= '7') {
                    int v = 0;
                    for (int d = 0; d < 3 && s[p] >= '0' && s[p] <= '7'; d++) v = v * 8 + (s[p++] - '0');
                    p--;
                    ch = (char)v;
                }
            }
            buf_put(nb, &ch, 1);
        }
        x->file = cz_file_id(x->c, buf_data(nb), nb->n);
    }
    x->line = (uint32_t)line - 1;               /* the newline that follows counts it up */
}

/* The text of a pragma, from offset b to e: comments outside "quotes" become
 * a blank, as cpp would make them, and blanks around it are trimmed. A block
 * comment must end on the pragma's line. */
static void pragma_text(lx *x, cz_token *t, size_t b, size_t e) {
    const char *s = x->s;
    cz_buf *o = &x->L->name;
    o->n = 0;
    bool quoted = false;
    for (size_t k = b; k < e; k++) {
        if (quoted) {
            if (s[k] == '\\' && k + 1 < e) buf_put(o, s + k++, 1);
            else if (s[k] == '"') quoted = false;
        } else if (s[k] == '"') {
            quoted = true;
        } else if (s[k] == '/' && s[k + 1] == '/') {
            break;
        } else if (s[k] == '/' && s[k + 1] == '*') {
            const char *ce = NULL;
            for (size_t q = k + 2; q + 1 < e && !ce; q++)
                if (s[q] == '*' && s[q + 1] == '/') ce = s + q;
            if (!ce) {
                cz_error(x->c, pos_at(x, k), "a comment in a #pragma line must end on that line");
                break;
            }
            buf_put(o, " ", 1);
            k = (size_t)(ce - s) + 1;
            continue;
        }
        buf_put(o, s + k, 1);
    }
    size_t lo = 0, hi = o->n;
    while (lo < hi && (o->p[lo] == ' ' || o->p[lo] == '\t')) lo++;
    while (hi > lo && (o->p[hi - 1] == ' ' || o->p[hi - 1] == '\t')) hi--;
    t->v.s.ptr = cz_strndup(&x->c->arena, buf_data(o) + lo, hi - lo);
    t->v.s.len = hi - lo;
}

static void lex_hash_line(lx *x, size_t eol) {
    size_t start = x->i, end = eol;
    if (end > start && x->s[end - 1] == '\r') end--;
    if (!x->bol) {
        cz_error(x->c, pos_at(x, start), "stray '#': directives must start a line");
        x->i++;
        return;
    }
    size_t m = rx(x, RX_LINE_MARKER, end);
    if (m && start + m == end) {
        line_marker(x, start, end);             /* adjacent literals still join across it, as in C */
        x->i = eol;
        return;
    }
    m = rx(x, RX_PRAGMA, end);
    if (m && start + m == end) {
        cz_token *t = emit(x, CZ_T_PRAGMA, start, end - start);
        pragma_text(x, t, (size_t)((const char *)memchr(t->text, 'p', t->len) + 6 - x->s), end);
        x->i = eol;
        return;
    }
    size_t w = start + 1;
    while (w < end && (x->s[w] == ' ' || x->s[w] == '\t')) w++;
    size_t we = w;
    while (we < end && is_ident_char((unsigned char)x->s[we])) we++;
    if (we > w && ((x->s[w] >= '0' && x->s[w] <= '9') || (we - w == 4 && memcmp(x->s + w, "line", 4) == 0)))
        cz_error(x->c, pos_at(x, start), "malformed line marker: expected '# LINE \"FILE\" FLAGS...'");
    else if (we > w)
        cz_error(x->c, pos_at(x, start), "'#%.*s' is not supported: run the file through cpp first",
                 (int)(we - w), x->s + w);
    else
        cz_error(x->c, pos_at(x, start), "malformed '#' line: only line markers and #pragma are allowed");
    x->i = eol;
}

/* ── Main loop ───────────────────────────────────────────────────────────── */

static void lex_punct_or_bad(lx *x, size_t eol) {
    const char *p = x->s + x->i;
    size_t avail = eol - x->i;
    for (size_t k = 0; k < sizeof puncts / sizeof puncts[0]; k++) {
        if (puncts[k].s[0] == p[0] && puncts[k].len <= avail && memcmp(puncts[k].s, p, puncts[k].len) == 0) {
            emit(x, puncts[k].kind, x->i, puncts[k].len);
            x->i += puncts[k].len;
            return;
        }
    }
    size_t n;
    uint32_t cp = utf8_decode((const unsigned char *)p, &n);
    if (cp > 0x20 && cp < 0x7F) cz_error(x->c, pos_at(x, x->i), "unexpected character '%c'", (int)cp);
    else cz_error(x->c, pos_at(x, x->i), "unexpected character U+%04X", cp);
    x->i += n;
}

static void run(lx *x) {
    const char *s = x->s;
    while (x->i < x->n && !x->c->stop) {
        unsigned char ch = (unsigned char)s[x->i];
        if (ch == '\n') {
            advance(x, x->i + 1);
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\f' || ch == '\v') {
            x->i++;
            continue;
        }
        size_t eol = line_end(x), m;
        if (ch == '/' && s[x->i + 1] == '/') {
            x->i += rx(x, RX_LCOMMENT, eol);
            continue;
        }
        if (ch == '/' && s[x->i + 1] == '*') {
            if (!(m = rx(x, RX_BCOMMENT, x->n))) {
                cz_error(x->c, pos_at(x, x->i), "unterminated comment");
                x->i = x->n;
                break;
            }
            advance(x, x->i + m);
            continue;
        }
        if (ch == '#') {
            lex_hash_line(x, eol);
            continue;
        }
        if (is_ident_char(ch) && !(ch >= '0' && ch <= '9')) {
            m = rx(x, RX_IDENT, eol);
            int kind = kw_find(x->L->kw, s + x->i, m);
            cz_token *t = emit(x, kind == KW_RESERVED ? CZ_T_IDENT : kind, x->i, m);
            if (kind == KW_RESERVED)
                cz_error(x->c, t->pos, "'%.*s' is reserved for a later version of Cz", (int)m, s + x->i);
            x->i += m;
            continue;
        }
        if ((ch >= '0' && ch <= '9') || (ch == '.' && s[x->i + 1] >= '0' && s[x->i + 1] <= '9')) {
            lex_number(x, eol);
            continue;
        }
        if (ch == '"') {
            if (!(m = rx(x, RX_STRING, eol))) {
                cz_error(x->c, pos_at(x, x->i), "unterminated string literal");
                x->i = eol;
                continue;
            }
            lex_string(x, x->i, m);
            x->i += m;
            continue;
        }
        if (ch == '\'') {
            if (!(m = rx(x, RX_CHAR, eol))) {
                bool empty = s[x->i + 1] == '\'';
                cz_error(x->c, pos_at(x, x->i), empty ? "empty character constant" : "unterminated character constant");
                x->i = empty ? x->i + 2 : eol;
                continue;
            }
            lex_char(x, x->i, m);
            x->i += m;
            continue;
        }
        lex_punct_or_bad(x, eol);
    }
    flush_string(x);
}

static unsigned lex_owned(cz_lexer *L, const char *name, char *buf, size_t len, cz_tokens *out) {
    cz_ctx *c = L->c;
    unsigned errors = c->errors;
    lx x = { .L = L, .c = c, .out = out, .s = buf, .n = len, .file = cz_file_id(c, name, strlen(name)),
             .line = 1, .eol = SIZE_MAX, .cc = 1, .bol = true, .str = SIZE_MAX };
    if (len >= 3 && memcmp(buf, "\xEF\xBB\xBF", 3) == 0) x.i = x.ls = x.cp = 3;   /* byte order mark */
    size_t bad = utf8_check((const unsigned char *)buf, len);
    if (bad < len) {
        advance(&x, bad);                       /* for the position */
        if (buf[bad] == 0) cz_error(c, pos_at(&x, bad), "NUL character in source");
        else cz_error(c, pos_at(&x, bad), "invalid UTF-8 (byte 0x%02X)", (unsigned char)buf[bad]);
    } else {
        locale_t old = uselocale(L->cloc);
        run(&x);
        uselocale(old);
    }
    emit(&x, CZ_T_EOF, x.i, 0);
    return c->errors - errors;
}

unsigned cz_lex(cz_lexer *L, const char *name, const char *src, size_t len, cz_tokens *out) {
    return lex_owned(L, name, cz_strndup(&L->c->arena, src, len), len, out);
}

unsigned cz_lex_file(cz_lexer *L, const char *path, cz_tokens *out) {
    bool std = strcmp(path, "-") == 0;
    const char *name = std ? "<stdin>" : path;
    FILE *f = std ? stdin : fopen(path, "rb");
    if (!f) {
        cz_error(L->c, (cz_pos){ cz_file_id(L->c, name, strlen(name)), 0, 0 }, "cannot open: %s", strerror(errno));
        return 1;
    }
    size_t cap = 64 * 1024, len = 0, got;
    char *b = malloc(cap);
    while (b && (got = fread(b + len, 1, cap - len, f)) > 0) {
        len += got;
        if (len == cap) {
            char *nb = realloc(b, cap *= 2);
            if (!nb) free(b);
            b = nb;
        }
    }
    if (!b) { fputs("czc: out of memory\n", stderr); abort(); }
    int rerr = ferror(f);
    if (!std) fclose(f);
    if (rerr) {
        free(b);
        cz_error(L->c, (cz_pos){ cz_file_id(L->c, name, strlen(name)), 0, 0 }, "read error");
        return 1;
    }
    char *src = cz_strndup(&L->c->arena, b, len);
    free(b);
    return lex_owned(L, name, src, len, out);
}

/* ── Dump (czc --dump-tokens) ────────────────────────────────────────────── */

/* The shortest decimal form that reads back as the same value. */
static void put_float(FILE *f, double v, bool f32) {
    char b[40];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(b, sizeof b, "%.*g", prec, v);
        if (f32 ? strtof(b, NULL) == (float)v : strtod(b, NULL) == v) break;
    }
    fputs(b, f);
}

void cz_put_bytes(FILE *f, const char *p, size_t n) {
    fputc('"', f);
    for (size_t k = 0; k < n; k++) {
        unsigned char ch = (unsigned char)p[k];
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch >= 0x20 && ch < 0x7F) fputc(ch, f);
        else fprintf(f, "\\x%02X", ch);
    }
    fputc('"', f);
}

void cz_dump_tokens(const cz_ctx *c, const cz_token *t, size_t n, FILE *f) {
    uint32_t file = UINT32_MAX;
    locale_t cloc = newlocale(LC_ALL_MASK, "C", (locale_t)0), old = cloc ? uselocale(cloc) : (locale_t)0;
    for (size_t i = 0; i < n; i++, t++) {
        if (t->pos.file != file) {
            file = t->pos.file;
            fprintf(f, "file %s\n", cz_file_name(c, file));
        }
        fprintf(f, "%u:%u ", t->pos.line, t->pos.col);
        switch (t->kind) {
        case CZ_T_EOF: fputs("eof", f); break;
        case CZ_T_IDENT: fprintf(f, "ident %.*s", (int)t->len, t->text); break;
        case CZ_T_INT:
            fprintf(f, "int %.*s = %llu%s", (int)t->len, t->text, (unsigned long long)t->v.i,
                    t->flags & CZ_TF_UNSIGNED ? " unsigned" : "");
            break;
        case CZ_T_FLOAT:
            fprintf(f, "float %.*s = ", (int)t->len, t->text);
            put_float(f, t->v.f, t->flags & CZ_TF_FLOAT32);
            if (t->flags & CZ_TF_FLOAT32) fputs(" float32", f);
            break;
        case CZ_T_CHAR: fprintf(f, "char %.*s = U+%04llX", (int)t->len, t->text, (unsigned long long)t->v.i); break;
        case CZ_T_STRING:
            fputs("string ", f);
            cz_put_bytes(f, t->v.s.ptr, t->v.s.len);
            fprintf(f, " (%zu byte%s)", t->v.s.len, t->v.s.len == 1 ? "" : "s");
            break;
        case CZ_T_PRAGMA:
            fputs("pragma ", f);
            cz_put_bytes(f, t->v.s.ptr, t->v.s.len);
            break;
        default: fprintf(f, "%s %s", CZ_IS_KEYWORD(t->kind) ? "keyword" : "punct", cz_tok_name(t->kind)); break;
        }
        fputc('\n', f);
    }
    if (cloc) {
        uselocale(old);
        freelocale(cloc);
    }
}
