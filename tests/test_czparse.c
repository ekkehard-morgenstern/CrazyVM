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

/* test_czparse — checks of the Cz parser beyond the AST dumps.
 *
 *   test_czparse 08-language.ebnf corpus.cz...
 *
 * 1. Grammar: src/cz/rules.def lists exactly the syntax rules of the
 *    grammar file (part 2), in order.
 * 2. Coverage: parsing the corpus applies every syntax rule at least once
 *    (08-language.md milestone 2: "every grammar rule has a test").
 * 3. Limits: deep nesting and long operator chains give an error at the
 *    documented limits, not a crash; just below them they parse.
 * 4. Mutation: corpus files with tokens deleted, duplicated, swapped or
 *    inserted never crash or hang the parser (an alarm catches hangs).
 *    Under the sanitizers this is the parser's fuzz test. */
#define _POSIX_C_SOURCE 200809L   /* alarm */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cz/parse.h"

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

/* ── 1. Rules against the grammar ────────────────────────────────────────── */

static void check_rules(const char *path) {
    size_t len;
    char *g = read_file(path, &len);
    CHECK(g, "cannot read %s", path);
    if (!g) return;
    char *s = strstr(g, "Part 2");
    CHECK(s, "%s: part 2 not found", path);
    if (!s) { free(g); return; }
    /* blank out comments (they nest), then take each "name =" at a line start */
    int depth = 0;
    for (char *q = s; *q; q++) {
        if (q[0] == '(' && q[1] == '*') { depth++; q[0] = q[1] = ' '; q++; continue; }
        if (depth && q[0] == '*' && q[1] == ')') { depth--; q[0] = q[1] = ' '; q++; continue; }
        if (depth && *q != '\n') *q = ' ';
    }
    int r = 0;
    for (char *line = s; line; line = strchr(line, '\n')) {
        if (*line == '\n') line++;
        size_t n = 0;
        while ((line[n] >= 'a' && line[n] <= 'z') || line[n] == '_') n++;
        if (!n) continue;
        const char *q = line + n;
        while (*q == ' ') q++;
        if (*q != '=') continue;
        const char *want = cz_rule_name(r);
        CHECK(want && strlen(want) == n && memcmp(want, line, n) == 0, "rule %d: grammar has '%.*s', rules.def '%s'", r,
              (int)n, line, want ? want : "(none)");
        r++;
    }
    CHECK(r == CZ_R_COUNT, "grammar has %d syntax rules, rules.def %d", r, (int)CZ_R_COUNT);
    free(g);
}

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/* Parse src quietly; returns the number of errors. */
static unsigned parse(const char *name, const char *src, size_t len, unsigned *hits, char *firstmsg, size_t msglen) {
    cz_ctx c;
    cz_ctx_init(&c);
    FILE *f = NULL;
    char *buf = NULL;
    size_t bl = 0;
    if (firstmsg) f = open_memstream(&buf, &bl);
    c.diag = f;
    cz_lexer *L = cz_lexer_new(&c);
    cz_parse_opts o = { .rule_hits = hits };
    cz_parse_source(&c, L, name, src, len, &o);
    unsigned e = c.errors;
    cz_lexer_free(L);
    cz_ctx_free(&c);
    if (f) {
        fclose(f);
        snprintf(firstmsg, msglen, "%s", buf ? buf : "");
        char *nl = strchr(firstmsg, '\n');
        if (nl) *nl = 0;
        free(buf);
    }
    return e;
}

/* ── 3. Limits ───────────────────────────────────────────────────────────── */

static char *repeat(const char *head, const char *rep, int n, const char *mid, const char *rep2, int n2, const char *tail) {
    size_t len = strlen(head) + strlen(rep) * (size_t)n + strlen(mid) + strlen(rep2) * (size_t)n2 + strlen(tail) + 1;
    char *b = malloc(len), *p = b;
    p += sprintf(p, "%s", head);
    for (int i = 0; i < n; i++) p += sprintf(p, "%s", rep);
    p += sprintf(p, "%s", mid);
    for (int i = 0; i < n2; i++) p += sprintf(p, "%s", rep2);
    sprintf(p, "%s", tail);
    return b;
}

static void limit(const char *what, char *src, int want_error, const char *want_msg) {
    char msg[256];
    unsigned e = parse(what, src, strlen(src), NULL, msg, sizeof msg);
    if (want_error) CHECK(e >= 1 && strstr(msg, want_msg), "%s: expected '%s', got '%s'", what, want_msg, msg);
    else CHECK(e == 0, "%s: expected no error, got '%s'", what, msg);
    free(src);
}

static void check_limits(void) {
    /* each parenthesis level is 4 levels of the parser's nesting count */
    limit("parens ok", repeat("int x = ", "(", 240, "1", ")", 240, ";"), 0, "");
    limit("parens deep", repeat("int x = ", "(", 300, "1", ")", 300, ";"), 1, "nesting is too deep");
    limit("unary deep", repeat("int x = ", "-", 5000, "1", "", 0, ";"), 1, "nesting is too deep");
    limit("else-if ok", repeat("void f(void) { if (a) b(); ", "else if (a) b(); ", 900, "", "", 0, "}"), 0, "");
    limit("else-if deep", repeat("void f(void) { if (a) b(); ", "else if (a) b(); ", 1100, "", "", 0, "}"), 1,
          "nesting is too deep");
    limit("blocks deep", repeat("void f(void) ", "{", 1100, "", "}", 1100, ""), 1, "nesting is too deep");
    limit("declarator deep", repeat("int ", "(", 1100, "x", ")", 1100, ";"), 1, "nesting is too deep");
    limit("init deep", repeat("int x = ", "{", 1100, "1", "}", 1100, ";"), 1, "nesting is too deep");
    limit("chain ok", repeat("int x = 1", " + 1", CZ_MAX_CHAIN, "", "", 0, ";"), 0, "");
    limit("chain long", repeat("int x = 1", " + 1", CZ_MAX_CHAIN + 1, "", "", 0, ";"), 1, "too many operators");
    limit("postfix long", repeat("int x = a", "[0]", CZ_MAX_CHAIN + 2, "", "", 0, ";"), 1, "too many postfix operators");
}

/* ── 4. Mutation ─────────────────────────────────────────────────────────── */

static uint64_t rng = 0x2545F4914F6CDD1Dull;
static unsigned rn(unsigned n) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (unsigned)(rng % n);
}

typedef struct piece { const char *p; size_t n; } piece;

/* Rebuild a source from token spellings, one per line (so a pragma keeps a
 * line of its own), with a few token-level changes, and parse it. */
static void mutate(const char *path, const char *src, size_t len, int rounds) {
    static const char *const frag[] = { "{", "}", "(", ")", "[", "]", "[[", "]]", ";", ",", "*", "typedef", "struct",
        "if", "else", "for", "?", ":", "=", "\"s\"", "int", "T", "(int)", "sizeof", ".", "->", "import", "case",
        "static_assert", "x", "1", "void", "enum", "&&", "++" };
    cz_ctx c;
    cz_ctx_init(&c);
    c.diag = NULL;
    cz_lexer *L = cz_lexer_new(&c);
    cz_tokens t = { 0 };
    cz_lex(L, path, src, len, &t);
    size_t nt = t.n - 1;                        /* without EOF */
    piece *v = malloc((2 * nt + 64) * sizeof *v);
    for (int r = 0; r < rounds && nt; r++) {
        size_t n = nt;
        for (size_t i = 0; i < nt; i++) v[i] = (piece){ t.v[i].text, t.v[i].len };
        for (int k = 1 + (int)rn(6); k > 0; k--) {
            size_t i = rn((unsigned)n + 1), j = rn((unsigned)nt);
            switch (rn(4)) {
            case 0:                             /* delete */
                if (i < n) { memmove(v + i, v + i + 1, (n - i - 1) * sizeof *v); n--; }
                break;
            case 1:                             /* duplicate another token here */
                if (n < 2 * nt + 60) { memmove(v + i + 1, v + i, (n - i) * sizeof *v); v[i] = (piece){ t.v[j].text, t.v[j].len }; n++; }
                break;
            case 2:                             /* swap two neighbours */
                if (i + 1 < n) { piece x = v[i]; v[i] = v[i + 1]; v[i + 1] = x; }
                break;
            default: {                          /* insert a fragment */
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
        parse(path, b, (size_t)(q - b), NULL, NULL, 0);
        free(b);
    }
    free(v);
    cz_tokens_free(&t);
    cz_lexer_free(L);
    cz_ctx_free(&c);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fputs("usage: test_czparse 08-language.ebnf [corpus.cz...]\n", stderr);
        return 2;
    }
    alarm(600);                                 /* a hang is a failure */
    check_rules(argv[1]);
    check_limits();
    unsigned hits[CZ_R_COUNT] = { 0 };
    int rounds = getenv("CZPARSE_ROUNDS") ? atoi(getenv("CZPARSE_ROUNDS")) : 200, files = 0;
    for (int i = 2; i < argc; i++) {
        size_t len;
        char *src = read_file(argv[i], &len);
        CHECK(src, "cannot read %s", argv[i]);
        if (!src) continue;
        parse(argv[i], src, len, hits, NULL, 0);
        mutate(argv[i], src, len, rounds);
        free(src);
        files++;
    }
    int missing = 0;
    if (files) {
        for (int r = 0; r < CZ_R_COUNT; r++)
            if (!hits[r]) {
                CHECK(0, "no test applies the grammar rule '%s'", cz_rule_name(r));
                missing++;
            }
    }
    printf("test_czparse: %d rule(s) checked against the grammar, %d of them covered by %d file(s); "
               "limits checked; %d mutation(s) per file; %d failure(s)\n",
               (int)CZ_R_COUNT, files ? (int)CZ_R_COUNT - missing : 0, files, rounds, fails);
    return fails ? 1 : 0;
}
