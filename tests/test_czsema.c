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

/* test_czsema — checks of Cz semantic analysis beyond the dumps.
 *
 *   test_czsema corpus.cz...
 *
 * 1. Layout: struct, union and bit-field layouts equal what the host C
 *    compiler makes of the same text (sizes, alignments, member offsets).
 *    The host is LP64 and Cz's int, long and pointer sizes are the same, so
 *    the two must agree (08-language.md §4.4).
 * 2. Constant folding: about 1000 integer and float expressions, written once
 *    for both languages, give the value the host C compiler computes for them.
 * 3. Limits: deep nesting and long chains give an error or work, never a
 *    crash.
 * 4. Mutation: corpus files with tokens deleted, duplicated, swapped or
 *    inserted never crash or hang the parser or the checker. Under the
 *    sanitizers this is the checker's fuzz test. */
#define _POSIX_C_SOURCE 200809L   /* alarm, open_memstream */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cz/sema.h"

#pragma GCC diagnostic ignored "-Woverflow"
#pragma GCC diagnostic ignored "-Wshift-count-overflow"
#pragma GCC diagnostic ignored "-Wdiv-by-zero"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wshift-negative-value"
#pragma GCC diagnostic ignored "-Wtype-limits"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f);
    b[n] = 0;
    *len = (size_t)n;
    return b;
}

/* Parse and check a source text. Returns the number of errors; the first
 * message goes to firstmsg if given. If m is not NULL, the context and the
 * module stay alive in *keep for the caller to inspect and free. */
typedef struct run { cz_ctx c; cz_lexer *L; cz_module m; cz_node *unit; char *buf; size_t bl; FILE *f; } run;

static unsigned check_src(run *r, const char *name, const char *src, size_t len) {
    memset(r, 0, sizeof *r);
    cz_ctx_init(&r->c);
    r->f = open_memstream(&r->buf, &r->bl);
    r->c.diag = r->f;
    r->L = cz_lexer_new(&r->c);
    cz_parse_opts o = { 0 };
    r->unit = cz_parse_source(&r->c, r->L, name, src, len, &o);
    cz_check(&r->c, r->unit, &r->m);
    fflush(r->f);
    return r->c.errors;
}

static void run_free(run *r) {
    cz_lexer_free(r->L);
    cz_ctx_free(&r->c);
    fclose(r->f);
    free(r->buf);
}

/* ── 1. Layout against the host compiler ─────────────────────────────────── */

typedef struct { const char *p; unsigned long n; } string;

#define STR_(...) #__VA_ARGS__
#define STR(...) STR_(__VA_ARGS__)

/* Each case: S_name is the member list, M_name(X) names the members that are not bit-fields. */
#define S_l1 char c; long n; short h; string s;
#define M_l1(X) X(c) X(n) X(h) X(s)
#define S_l2 char a; char b; short c; char d;
#define M_l2(X) X(a) X(b) X(c) X(d)
#define S_l3 char c; double d; char e;
#define M_l3(X) X(c) X(d) X(e)
#define S_l4 int a[3]; char b; short c[2]; void *p;
#define M_l4(X) X(a) X(b) X(c) X(p)
#define S_l5 struct l2 x; char y; struct l2 z[3]; char w;
#define M_l5(X) X(x) X(y) X(z) X(w)
#define S_l6 int kind; union { int i; double d; }; struct { char x, y; }; char tail;
#define M_l6(X) X(kind) X(tail)
#define S_l7 char c; long double_pad[2]; short s;
#define M_l7(X) X(c) X(double_pad) X(s)
#define S_l8 unsigned a : 1, b : 3; unsigned : 4; unsigned c : 8;
#define M_l8(X)
#define S_l9 unsigned char a : 3; unsigned b : 30; unsigned char c;
#define M_l9(X) X(c)
#define S_l10 unsigned short a : 4; unsigned short : 0; unsigned short b : 4;
#define M_l10(X)
#define S_l11 char c; unsigned x : 5; char d;
#define M_l11(X) X(c) X(d)
#define S_l12 int a : 31; int b : 2; int c : 31; long d;
#define M_l12(X) X(d)
#define S_l13 char c; unsigned long u : 40; char d;
#define M_l13(X) X(c) X(d)
#define S_l14 short a : 9; short b : 9; short c : 9;
#define M_l14(X)
#define S_l15 float f; double g; float h; char i;
#define M_l15(X) X(f) X(g) X(h) X(i)
#define S_l16 char *p; char (*fp)(int); int (*table[3])(void); char c;
#define M_l16(X) X(p) X(fp) X(table) X(c)
#define S_l17 struct l1 a; char b; struct l1 *c;
#define M_l17(X) X(a) X(b) X(c)
#define S_l18 char c; _Bool b; unsigned short u;
#define M_l18(X) X(c) X(b) X(u)

#define UNION_u1 char b[5]; int i; float f;
#define UNION_u2 char c; double d; short s[5];
#define UNION_u3 unsigned a : 5; char b;
#define UNION_u4 struct l2 s; long n;

#define STRUCTS(X) X(l1) X(l2) X(l3) X(l4) X(l5) X(l6) X(l7) X(l8) X(l9) X(l10) X(l11) X(l12) X(l13) X(l14) X(l15) X(l16) X(l17) X(l18)
#define UNIONS(X) X(u1) X(u2) X(u3) X(u4)

#define DEFINE_S(n) struct n { S_##n };
#define DEFINE_U(n) union n { UNION_##n };
STRUCTS(DEFINE_S)
UNIONS(DEFINE_U)

typedef struct off { const char *name; size_t off; } off;
typedef struct lay { const char *name; int is_union; size_t size, align; const off *offs; size_t noffs; const char *body; } lay;

/* One table per struct: the macro above is per name, so spell them out. */
#define DEF_OFFS(n) static const off offs_##n[] = { M_##n(OFFX_##n) { NULL, 0 } };
#define OFFX_l1(m) { #m, offsetof(struct l1, m) },
#define OFFX_l2(m) { #m, offsetof(struct l2, m) },
#define OFFX_l3(m) { #m, offsetof(struct l3, m) },
#define OFFX_l4(m) { #m, offsetof(struct l4, m) },
#define OFFX_l5(m) { #m, offsetof(struct l5, m) },
#define OFFX_l6(m) { #m, offsetof(struct l6, m) },
#define OFFX_l7(m) { #m, offsetof(struct l7, m) },
#define OFFX_l8(m) { #m, offsetof(struct l8, m) },
#define OFFX_l9(m) { #m, offsetof(struct l9, m) },
#define OFFX_l10(m) { #m, offsetof(struct l10, m) },
#define OFFX_l11(m) { #m, offsetof(struct l11, m) },
#define OFFX_l12(m) { #m, offsetof(struct l12, m) },
#define OFFX_l13(m) { #m, offsetof(struct l13, m) },
#define OFFX_l14(m) { #m, offsetof(struct l14, m) },
#define OFFX_l15(m) { #m, offsetof(struct l15, m) },
#define OFFX_l16(m) { #m, offsetof(struct l16, m) },
#define OFFX_l17(m) { #m, offsetof(struct l17, m) },
#define OFFX_l18(m) { #m, offsetof(struct l18, m) },
STRUCTS(DEF_OFFS)

#define LAYS(n) { #n, 0, sizeof(struct n), _Alignof(struct n), offs_##n, 0, STR(S_##n) },
#define LAYU(n) { #n, 1, sizeof(union n), _Alignof(union n), NULL, 0, STR(UNION_##n) },
static const lay lays[] = { STRUCTS(LAYS) UNIONS(LAYU) };

static void check_layout(void) {
    /* One Cz source with every type, with the C bodies as they are (Cz reads
     * the same C text, except _Bool). */
    char *src = malloc(1 << 16);
    size_t n = 0;
    for (size_t i = 0; i < sizeof lays / sizeof *lays; i++) {
        const char *body = lays[i].body;
        char fixed[1024];
        const char *b = strstr(body, "_Bool");
        if (b) {
            snprintf(fixed, sizeof fixed, "%.*sbool%s", (int)(b - body), body, b + 5);
            body = fixed;
        }
        n += (size_t)sprintf(src + n, "%s %s { %s };\n", lays[i].is_union ? "union" : "struct", lays[i].name, body);
    }
    run r;
    unsigned e = check_src(&r, "layout.cz", src, n);
    CHECK(e == 0, "layout source: %s", r.buf ? r.buf : "");
    if (!e) {
        for (size_t i = 0; i < sizeof lays / sizeof *lays; i++) {
            const lay *l = &lays[i];
            const cz_tag *g = NULL;
            for (size_t t = 0; t < r.m.ntags; t++)
                if (r.m.tags[t]->name && strlen(l->name) == r.m.tags[t]->namelen && memcmp(r.m.tags[t]->name, l->name, r.m.tags[t]->namelen) == 0)
                    g = r.m.tags[t];
            CHECK(g, "%s: no such type", l->name);
            if (!g) continue;
            CHECK(g->size == l->size, "%s: size %llu, host %zu", l->name, (unsigned long long)g->size, l->size);
            CHECK(g->align == l->align, "%s: align %u, host %zu", l->name, g->align, l->align);
            for (const off *o = l->offs; o && o->name; o++) {
                cz_type ty = { .kind = (uint8_t)g->kind, .tag = (cz_tag *)g };
                uint64_t got = 0;
                const cz_member *m = cz_find_member(&ty, o->name, (uint32_t)strlen(o->name), &got);
                CHECK(m, "%s.%s: no such member", l->name, o->name);
                if (m) CHECK(got == o->off, "%s.%s: offset %llu, host %zu", l->name, o->name, (unsigned long long)got, o->off);
            }
        }
    }
    run_free(&r);
    free(src);
}

/* ── 2. Constant folding against the host compiler ───────────────────────── */

typedef int8_t int8;
typedef uint8_t uint8;
typedef int16_t int16;
typedef uint16_t uint16;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint64_t uint64;
typedef float float32;
typedef double float64;

typedef struct fold { const char *text; uint64_t value; } fold;

#define E(...) { #__VA_ARGS__, (uint64_t)(__VA_ARGS__) },

#define INT_TYPES(X) X(int8) X(uint8) X(int16) X(uint16) X(int32) X(uint32) X(int64) X(uint64)

/* Every pair of integer types under every binary operator. */
#define PAIR(T1, T2) \
    E(((T1)-100) + ((T2)7)) E(((T1)-100) - ((T2)7)) E(((T1)-100) * ((T2)7)) E(((T1)-100) / ((T2)7)) \
    E(((T1)-100) % ((T2)7)) E(((T1)100) / ((T2)-7)) E(((T1)100) % ((T2)-7)) E(((T1)-100) & ((T2)0x5A)) \
    E(((T1)-100) | ((T2)0x5A)) E(((T1)-100) ^ ((T2)0x5A)) E(((T1)-100) < ((T2)7)) E(((T1)-100) == ((T2)-100)) \
    E(((T1)-100) >= ((T2)-100)) E(((T1)100) > ((T2)-7)) E(((T1)-100) != ((T2)7)) E(((T1)-100) << ((T2)3)) \
    E(((T1)-100) >> ((T2)3)) E(((T1)1) << ((T2)7)) E(((T1)-100) && ((T2)0)) E(((T1)0) || ((T2)-1)) \
    E((((T1)1) ? ((T2)-2) : ((T1)3)))
#define PAIRS_T2(T1) PAIR(T1, int8) PAIR(T1, uint8) PAIR(T1, int16) PAIR(T1, uint16) PAIR(T1, int32) PAIR(T1, uint32) PAIR(T1, int64) PAIR(T1, uint64)

#define UNARY1(T) \
    E(-((T)100)) E(-((T)-100)) E(~((T)100)) E(~((T)-100)) E(+((T)-5)) E(!((T)0)) E(!((T)-3)) \
    E((int8)((T)-1000)) E((uint8)((T)-1000)) E((int16)((T)70000)) E((uint16)((T)-70000)) \
    E((int32)((T)-5000000000)) E((uint32)((T)-5000000000)) E((int64)((T)-5)) E((uint64)((T)-5)) \
    E((T)-1 < 0) E((T)0 - 1 > 0) E((T)1 << 3) E((T)-8 >> 1)

#define FLOATS(T1, T2) \
    E((int64)((((T1)-100) + ((T2)2.5)) * 8)) E((int64)((((T1)7) - ((T2)0.25)) * 8)) \
    E((int64)((((T1)3) * ((T2)1.5)) * 8)) E(((T1)-100) < ((T2)-99.5)) E(((T1)5) == ((T2)5.0)) \
    E(((T1)5) != ((T2)5.5)) E(((T1)5) >= ((T2)5.5))
#define SMALL_TYPES(X) X(int8) X(uint8) X(int16) X(uint16) X(int32) X(uint32)
#define FLOAT_T2(T1) FLOATS(T1, float32) FLOATS(T1, float64)

static const fold folds[] = {
    INT_TYPES(PAIRS_T2)
    INT_TYPES(UNARY1)
    SMALL_TYPES(FLOAT_T2)
    E(1 + 2 * 3) E((1 + 2) * 3) E(-7 / 2) E(-7 % 3) E(7 % -3) E(2147483647 + 0) E(2147483648) E(-2147483648)
    E(0xFFFFFFFF) E(0xFFFFFFFF + 1) E(4294967296) E(0x7FFFFFFFFFFFFFFF) E(0x8000000000000000)
    E(1u << 31) E(0xFFFFFFFFu >> 28) E(~0u) E(~0) E(-1 < 0u) E(-1 < 0) E((uint32)-1 > 0)
    E((int8)200) E((int8)-129) E((uint8)256) E((uint16)-1) E((uint64)(int8)-1) E((int64)(uint32)-1)
    E((int32)3.99) E((int32)-3.99) E((uint8)3.7) E((float64)1 / 4 == 0.25) E((float32)0.1 != 0.1)
    E(3.5 > 3) E(7.0 / 2 == 3.5) E((int32)(2.5 * 4)) E((int64)(1e10)) E((int32)1e9)
    E(1 ? 2 : 3) E(0 ? 2 : 3) E(!0) E(!!5) E(1 && 2) E(0 || 0) E(5 & 3) E(5 | 3) E(5 ^ 3)
    E('a' + 1) E('\n') E('\x41')
    E(sizeof(int8) + sizeof(int16) + sizeof(int32) + sizeof(int64)) E(sizeof(float32) + sizeof(float64))
    E(-5 >> 1) E(-5 / 2) E(5u / 2) E(-5 % 2) E(1000000 * (int64)1000000) E(65535 * 65535u) E(0xFFFFu * 0xFFFFu)
    E((uint32)65535 * 65535) E((int64)-1 * (uint64)3) E(18446744073709551615u / 3) E(18446744073709551615u % 1000)
    E((uint8)200 + (uint8)100) E((int8)100 + (int8)100) E((uint16)65535 + 1) E((int16)32767 + 1)
};

static void check_folds(void) {
    size_t nf = sizeof folds / sizeof *folds;
    size_t cap = nf * 160 + 1024, n = 0;
    char *src = malloc(cap);
    for (size_t i = 0; i < nf; i++)
        n += (size_t)snprintf(src + n, cap - n, "static_assert((uint64)(%s) == %lluu);\n", folds[i].text, (unsigned long long)folds[i].value);
    run r;
    /* Messages have the line number, which is the index of the failing case. */
    unsigned e = check_src(&r, "fold.cz", src, n);
    /* "1 << 31 < 0"-like warnings and "uint32" casts are fine; only errors count. */
    if (e) {
        int shown = 0;
        for (char *p = r.buf; p && *p && shown < 12; ) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = 0;
            if (strstr(p, "error")) {
                int line = 0;
                const char *q = strstr(p, "fold.cz:");
                if (q) line = atoi(q + 8);
                printf("FAIL: fold %d: %s\n   %s\n", line - 1, line >= 1 && (size_t)line <= nf ? folds[line - 1].text : "?", p);
                fails++;
                shown++;
            }
            if (!nl) break;
            p = nl + 1;
        }
        if (!shown) CHECK(0, "fold source: %s", r.buf);
    }
    run_free(&r);
    free(src);
    printf("test_czsema: %zu folded expressions checked against the host compiler\n", nf);
}

/* ── 3. Limits ───────────────────────────────────────────────────────────── */

static char *repeat(const char *head, const char *rep, int n, const char *mid, const char *rep2, int n2, const char *tail) {
    size_t hl = strlen(head), rl = strlen(rep), ml = strlen(mid), r2 = strlen(rep2), tl = strlen(tail);
    char *b = malloc(hl + rl * (size_t)n + ml + r2 * (size_t)n2 + tl + 1), *p = b;
    memcpy(p, head, hl); p += hl;
    for (int i = 0; i < n; i++) { memcpy(p, rep, rl); p += rl; }
    memcpy(p, mid, ml); p += ml;
    for (int i = 0; i < n2; i++) { memcpy(p, rep2, r2); p += r2; }
    memcpy(p, tail, tl + 1);
    return b;
}

static void limit(const char *what, char *src, int want_errors) {
    run r;
    unsigned e = check_src(&r, "limit.cz", src, strlen(src));
    CHECK((e != 0) == (want_errors != 0), "%s: %u error(s): %.200s", what, e, r.buf ? r.buf : "");
    run_free(&r);
    free(src);
}

static void check_limits(void) {
    limit("chain of 4096 additions", repeat("void f(int32 a) { int32 b = a", " + a", 4095, ";", "", 0, " }"), 0);
    limit("a long comma chain", repeat("int32 f(int32 a) { return (a", ", a", 4000, ")", "", 0, "; }"), 0);
    limit("parentheses 240 deep", repeat("int32 a = ", "(", 240, "1", ")", 240, ";"), 0);
    limit("nested blocks 900 deep", repeat("void f(void) ", "{ ", 900, "", "} ", 900, ""), 0);
    limit("a large array of arrays", repeat("int32 a", "[1]", 200, ";", "", 0, ""), 0);
    limit("200 pointer levels", repeat("int32 ", "*", 200, "p;", "", 0, ""), 0);
    limit("sizeof of a huge array", repeat("char big[1000000000][1000000000]", "", 0, ";", "", 0, ""), 1);
    limit("self-referential struct", repeat("struct s { struct s a; };", "", 0, "", "", 0, ""), 1);
    limit("unterminated everything", repeat("struct s { int32 a[", "", 0, "", "", 0, ""), 1);
}

/* ── 4. Mutation ─────────────────────────────────────────────────────────── */

static uint64_t rng = 0x2545F4914F6CDD1Dull;
static unsigned rn(unsigned n) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (unsigned)(rng % n);
}

typedef struct piece { const char *p; size_t n; } piece;

static void mutate(const char *path, const char *src, size_t len, int rounds) {
    static const char *const frag[] = { "{", "}", "(", ")", "[", "]", ";", ",", "*", "&", "typedef", "struct", "union",
        "if", "else", "for", "while", "switch", "case", "default", "return", "goto", "break", "?", ":", "=", "\"s\"",
        "int32", "T", "(int8)", "sizeof", "alignof", ".", "->", "static_assert", "x", "1", "0", "-1", "1.5", "void",
        "enum", "&&", "||", "++", "--", "null", "string", "const", "extern", "static", "[[", "]]", "<<", "/", "%" };
    cz_ctx c;
    cz_ctx_init(&c);
    c.diag = NULL;
    cz_lexer *L = cz_lexer_new(&c);
    cz_tokens t = { 0 };
    cz_lex(L, path, src, len, &t);
    size_t nt = t.n - 1;
    piece *v = malloc((2 * nt + 64) * sizeof *v);
    for (int r = 0; r < rounds && nt; r++) {
        size_t n = nt;
        for (size_t i = 0; i < nt; i++) v[i] = (piece){ t.v[i].text, t.v[i].len };
        for (int k = 1 + (int)rn(6); k > 0; k--) {
            size_t i = rn((unsigned)n + 1), j = rn((unsigned)nt);
            switch (rn(4)) {
            case 0:
                if (i < n) { memmove(v + i, v + i + 1, (n - i - 1) * sizeof *v); n--; }
                break;
            case 1:
                if (n < 2 * nt + 60) { memmove(v + i + 1, v + i, (n - i) * sizeof *v); v[i] = (piece){ t.v[j].text, t.v[j].len }; n++; }
                break;
            case 2:
                if (i + 1 < n) { piece x = v[i]; v[i] = v[i + 1]; v[i + 1] = x; }
                break;
            default: {
                const char *f = frag[rn(sizeof frag / sizeof *frag)];
                if (n < 2 * nt + 60) { memmove(v + i + 1, v + i, (n - i) * sizeof *v); v[i] = (piece){ f, strlen(f) }; n++; }
                break;
            }
            }
        }
        size_t total = 0;
        for (size_t i = 0; i < n; i++) total += v[i].n + 1;
        char *b = malloc(total + 1), *q = b;
        for (size_t i = 0; i < n; i++) {
            memcpy(q, v[i].p, v[i].n);
            q += v[i].n;
            *q++ = '\n';
        }
        run rr;
        check_src(&rr, path, b, (size_t)(q - b));
        run_free(&rr);
        free(b);
    }
    free(v);
    cz_tokens_free(&t);
    cz_lexer_free(L);
    cz_ctx_free(&c);
}

int main(int argc, char **argv) {
    alarm(900);                                 /* a hang is a failure */
    check_layout();
    check_folds();
    check_limits();
    int rounds = getenv("CZSEMA_ROUNDS") ? atoi(getenv("CZSEMA_ROUNDS")) : 200, files = 0;
    for (int i = 1; i < argc; i++) {
        size_t len;
        char *src = read_file(argv[i], &len);
        CHECK(src, "cannot read %s", argv[i]);
        if (!src) continue;
        run r;
        check_src(&r, argv[i], src, len);
        run_free(&r);
        mutate(argv[i], src, len, rounds);
        free(src);
        files++;
    }
    printf("test_czsema: %zu layouts checked against the host compiler; limits checked; "
           "%d file(s) mutated %d times each; %d failure(s)\n",
           sizeof lays / sizeof *lays, files, rounds, fails);
    return fails ? 1 : 0;
}
