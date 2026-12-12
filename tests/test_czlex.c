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

/* test_czlex — checks of the Cz lexer beyond the token dumps.
 *
 *   test_czlex 08-language.ebnf corpus.cz...
 *
 * 1. Grammar: the lexer's regexes, keywords, reserved words and punctuators
 *    are exactly those of part 1 of the grammar file.
 * 2. Round trip: for each corpus file that lexes without errors, the tokens'
 *    spellings, one per line, lex to the same kinds and values again.
 * 3. Mutation: random damage to each corpus file (bytes flipped, inserted,
 *    deleted, invalid UTF-8, cut short) never crashes the lexer, and the
 *    token list always ends with EOF. Run under the sanitizers, this is the
 *    lexer's fuzz test. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cz/lex.h"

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

/* ── 1. Against the grammar file ─────────────────────────────────────────── */

/* Part 1 of the grammar with comments (which nest) blanked out. */
static char *grammar_part1(const char *g) {
    const char *a = strstr(g, "Part 1"), *b = strstr(g, "Part 2");
    if (!a || !b || b < a) return NULL;
    a = strstr(a, "*)");                         /* end of the part's header comment */
    if (!a) return NULL;
    a += 2;
    size_t n = (size_t)(b - a);
    char *s = malloc(n + 1);
    memcpy(s, a, n);
    s[n] = 0;
    int depth = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '(' && s[i + 1] == '*') { depth++; s[i] = s[i + 1] = ' '; i++; continue; }
        if (depth && s[i] == '*' && s[i + 1] == ')') { depth--; s[i] = s[i + 1] = ' '; i++; continue; }
        if (depth) s[i] = ' ';
    }
    return s;
}

/* The grammar's notation: \n \t \r \f \v are control characters, \/ is "/",
 * anything else is passed to regcomp unchanged. */
static void convert(const char *in, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '\\' && i + 1 < n) {
            char c = 0;
            switch (in[i + 1]) {
            case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break;
            case 'f': c = '\f'; break; case 'v': c = '\v'; break; case '/': c = '/'; break;
            }
            if (c) { *out++ = c; i++; continue; }
            *out++ = in[i++];                    /* keep pairs such as "\\" together */
        }
        *out++ = in[i];
    }
    *out = 0;
}

/* The rule that starts at the line "NAME = ...", up to its ";" outside
 * quotes and regexes. */
static const char *rule(const char *p1, const char *name, const char **end) {
    size_t n = strlen(name);
    for (const char *p = p1; (p = strstr(p, name)) != NULL; p += n) {
        if ((p != p1 && p[-1] != '\n') || (p[n] != ' ' && p[n] != '=')) continue;
        const char *q = p + n;
        while (*q == ' ') q++;
        if (*q != '=') continue;
        for (const char *e = q + 1; *e; e++) {
            if (*e == '"') { for (e++; *e && *e != '"'; e++) {} continue; }
            if (*e == '/') { for (e++; *e && *e != '/'; e++) if (*e == '\\') e++; continue; }
            if (*e == ';') { *end = e; return q + 1; }
        }
    }
    return NULL;
}

/* The k-th /regex/ (converted) or "terminal" of the rule, or 0 if none. */
static int item(const char *b, const char *e, char kind, int k, char *out) {
    for (const char *p = b; p < e; p++) {
        if (*p != '"' && *p != '/') continue;
        char d = *p;
        const char *s = ++p;
        while (p < e && *p != d) p += (d == '/' && *p == '\\') ? 2 : 1;
        if (d == kind && k-- == 0) {
            if (d == '/') convert(s, (size_t)(p - s), out);
            else { memcpy(out, s, (size_t)(p - s)); out[p - s] = 0; }
            return 1;
        }
    }
    return 0;
}

static void check_grammar(const char *path) {
    size_t len;
    char *g = read_file(path, &len);
    CHECK(g, "cannot read %s", path);
    if (!g) return;
    char *p1 = grammar_part1(g);
    CHECK(p1, "%s: part 1 not found", path);
    if (!p1) { free(g); return; }

    /* regexes, in the lexer's order */
    const char *names[] = { "COMMENT", "COMMENT", "LINE_MARKER", "PRAGMA", "IDENTIFIER", "INTEGER_CONSTANT",
                            "FLOATING_CONSTANT", "FLOATING_CONSTANT", "CHARACTER_CONSTANT", "STRING_LITERAL" };
    int nth = 0, i;
    for (i = 0; i < 10; i++) {
        const char *rname, *re = cz_lex_pattern(i, &rname), *e, *b = rule(p1, names[i], &e);
        nth = i > 0 && !strcmp(names[i], names[i - 1]) ? nth + 1 : 0;
        char want[512];
        CHECK(re && !strcmp(rname, names[i]), "lexer regex %d should be for %s", i, names[i]);
        CHECK(b && item(b, e, '/', nth, want), "grammar: no regex %d in %s", nth, names[i]);
        if (re && b && item(b, e, '/', nth, want))
            CHECK(!strcmp(re, want), "%s regex %d differs from the grammar:\n  lexer:   %s\n  grammar: %s",
                  names[i], nth, re, want);
    }
    CHECK(cz_lex_pattern(10, NULL) == NULL, "the lexer has more regexes than the grammar");
    {   /* the lexer skips whitespace by hand: it must be this set */
        const char *e, *b = rule(p1, "WHITESPACE", &e);
        char want[64];
        CHECK(b && item(b, e, '/', 0, want) && !strcmp(want, "[ \t\r\n\f\v]+"), "WHITESPACE differs from the lexer's set");
    }

    /* keywords and punctuators, in order */
    static const char *const kws[] = {
#define CZ_KW(id, s) s,
#include "cz/tokens.def"
    };
    static const char *const puns[] = {
#define CZ_PUNCT(id, s) s,
#include "cz/tokens.def"
    };
    struct { const char *rule; const char *const *v; int n; } lists[] = {
        { "KEYWORD", kws, (int)(sizeof kws / sizeof *kws) },
        { "PUNCTUATOR", puns, (int)(sizeof puns / sizeof *puns) },
    };
    for (int l = 0; l < 2; l++) {
        const char *e, *b = rule(p1, lists[l].rule, &e);
        CHECK(b, "grammar: no rule %s", lists[l].rule);
        if (!b) continue;
        char w[64];
        for (i = 0; item(b, e, '"', i, w); i++)
            CHECK(i < lists[l].n && !strcmp(lists[l].v[i], w), "%s %d: grammar \"%s\", lexer \"%s\"", lists[l].rule, i, w,
                  i < lists[l].n ? lists[l].v[i] : "(none)");
        CHECK(i == lists[l].n, "%s: grammar has %d entries, lexer %d", lists[l].rule, i, lists[l].n);
    }

    /* reserved words: in a comment of the grammar, "Reserved for later versions" */
    static const char *const res[] = {
#define CZ_RESERVED(s) s,
#include "cz/tokens.def"
    };
    const char *r = strstr(g, "Reserved for later versions"), *re = r ? strstr(r, "*)") : NULL;
    CHECK(r && re, "grammar: reserved word list not found");
    if (r && re) {
        char w[64];
        for (i = 0; item(r, re, '"', i, w); i++)
            CHECK(i < (int)(sizeof res / sizeof *res) && !strcmp(res[i], w), "reserved %d: grammar \"%s\"", i, w);
        CHECK(i == (int)(sizeof res / sizeof *res), "reserved: grammar has %d, lexer %d", i, (int)(sizeof res / sizeof *res));
    }
    free(p1);
    free(g);
}

/* ── 2. Round trip ───────────────────────────────────────────────────────── */

static int same_value(const cz_token *a, const cz_token *b) {
    if (a->kind != b->kind || a->flags != b->flags) return 0;
    switch (a->kind) {
    case CZ_T_INT: case CZ_T_CHAR: return a->v.i == b->v.i;
    case CZ_T_FLOAT: return memcmp(&a->v.f, &b->v.f, sizeof a->v.f) == 0;
    case CZ_T_STRING: case CZ_T_PRAGMA:
        return a->v.s.len == b->v.s.len && memcmp(a->v.s.ptr, b->v.s.ptr, a->v.s.len) == 0;
    case CZ_T_IDENT: return a->len == b->len && memcmp(a->text, b->text, a->len) == 0;
    default: return 1;
    }
}

static int round_trip(const char *path, const char *src, size_t len) {
    cz_ctx c;
    cz_ctx_init(&c);
    c.diag = NULL;
    cz_lexer *L = cz_lexer_new(&c);
    cz_tokens t = { 0 }, u = { 0 };
    int done = cz_lex(L, path, src, len, &t) == 0;
    if (done) {
        size_t cap = len * 2 + 16, n = 0;
        char *b = malloc(cap);
        for (size_t i = 0; i + 1 < t.n; i++) {
            if (n + t.v[i].len + 2 > cap) b = realloc(b, cap = 2 * (n + t.v[i].len + 2));
            memcpy(b + n, t.v[i].text, t.v[i].len);
            n += t.v[i].len;
            b[n++] = '\n';
        }
        unsigned e = cz_lex(L, "roundtrip", b, n, &u);
        CHECK(e == 0, "%s: round trip has %u error(s)", path, e);
        CHECK(u.n == t.n, "%s: round trip gives %zu tokens, not %zu", path, u.n, t.n);
        for (size_t i = 0; i < t.n && i < u.n; i++)
            if (!same_value(&t.v[i], &u.v[i])) {
                CHECK(0, "%s:%u:%u: round trip changes token %zu (%s)", path, t.v[i].pos.line, t.v[i].pos.col, i,
                      cz_tok_name(t.v[i].kind));
                break;
            }
        free(b);
    }
    cz_tokens_free(&t);
    cz_tokens_free(&u);
    cz_lexer_free(L);
    cz_ctx_free(&c);
    return done;
}

/* ── 3. Mutation ─────────────────────────────────────────────────────────── */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static unsigned rn(unsigned n) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (unsigned)(rng % n);
}

static int mutate(const char *path, const char *src, size_t len, int rounds) {
    static const char *const bits[] = { "\"", "'", "\\", "/*", "*/", "//", "\n", "#", "# 9 \"x\"\n", "#pragma a\n", "0x",
        "1e", ".", "\\u", "\\x", "\xC3", "\xE2\x82", "\xFF", "\xED\xA0\x80", "\xEF\xBB\xBF", "\r\n", "\0", "\\0",
        "register", "\"\\", "''", "\n#" };
    int bad = 0;
    char *b = malloc(len + 64 * 16 + 1);
    for (int r = 0; r < rounds; r++) {
        size_t n = len;
        memcpy(b, src, len);
        for (int k = 1 + (int)rn(8); k > 0; k--) {
            size_t at = n ? rn((unsigned)n + 1) : 0;
            switch (rn(4)) {
            case 0: if (at < n) b[at] = (char)rn(256); break;
            case 1: if (at < n) { size_t d = 1 + rn(8); if (d > n - at) d = n - at; memmove(b + at, b + at + d, n - at - d); n -= d; } break;
            case 2: {
                const char *s = bits[rn(sizeof bits / sizeof *bits)];
                size_t sl = s[0] ? strlen(s) : 1;
                memmove(b + at + sl, b + at, n - at);
                memcpy(b + at, s, sl);
                n += sl;
                break;
            }
            default: if (rn(4) == 0) n = at; break;
            }
        }
        cz_ctx c;
        cz_ctx_init(&c);
        c.diag = NULL;
        c.max_errors = rn(2) ? 20 : 0;
        cz_lexer *L = cz_lexer_new(&c);
        cz_tokens t = { 0 };
        cz_lex(L, path, b, n, &t);
        if (!(t.n >= 1 && t.v[t.n - 1].kind == CZ_T_EOF)) bad++;
        for (size_t i = 0; i < t.n; i++)
            if (t.v[i].kind == CZ_T_STRING && !t.v[i].v.s.ptr) bad++;
        cz_tokens_free(&t);
        cz_lexer_free(L);
        cz_ctx_free(&c);
    }
    free(b);
    return bad;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fputs("usage: test_czlex 08-language.ebnf [corpus.cz...]\n", stderr);
        return 2;
    }
    check_grammar(argv[1]);
    int files = 0, trips = 0, rounds = getenv("CZLEX_ROUNDS") ? atoi(getenv("CZLEX_ROUNDS")) : 300;
    for (int i = 2; i < argc; i++) {
        size_t len;
        char *src = read_file(argv[i], &len);
        CHECK(src, "cannot read %s", argv[i]);
        if (!src) continue;
        trips += round_trip(argv[i], src, len);
        int bad = mutate(argv[i], src, len, rounds);
        CHECK(bad == 0, "%s: %d mutated input(s) gave a bad token list", argv[i], bad);
        free(src);
        files++;
    }
    printf("test_czlex: grammar checked; %d file(s) mutated %d times each, %d without errors round-tripped; %d failure(s)\n",
           files, rounds, trips, fails);
    return fails ? 1 : 0;
}
