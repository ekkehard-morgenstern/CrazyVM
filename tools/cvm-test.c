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
 * cvm-test — run CVM-64 assembly files that carry their own expectations.
 *
 *   cvm-test [-v] [-p native|sandbox|both] [-t auto|interp|aot|jit] FILE.s...
 *
 * Each file runs once per memory profile (default: both), whatever its
 * .profile directive says, so the two profiles are checked against each
 * other on every file.
 *
 * Environment: CVM_TEST_NO_CORE=1 disables core dumps (Linux).
 *
 * -t picks the tier: interp = always the interpreter; aot = translated code
 * (cvm2asm output linked into this binary) is required; jit = the template
 * JIT (or a linked image); auto (default) = translated code where an image
 * is linked in, else the interpreter.
 *
 * Directives are comments that start with ";!", checked in file order on one
 * instance and one thread (so data written by one call is seen by the next):
 *
 *   ;! call NAME(ARG, ...) => RESULT, ...        [stdout "TEXT"]
 *   ;! call NAME(ARG, ...) => trap NAME [CODE] [at N]   [stdout "TEXT"]
 *                       (N: word offset of the trapping instruction)
 *   ;! call NAME(ARG, ...) => ok                 (results not checked)
 *   ;! error "TEXT"     the file must fail to assemble, verify or link, with
 *                       TEXT somewhere in the first diagnostic
 *   ;! auto_poll        instantiate with forced auto-poll
 *   ;! profile P        run this file only in profile P (native / sandbox)
 *
 * ARG     42, -1, 0xFF                    integer (a0..)
 *         1.5, -2e3, inf, nan, 1.5f       f64 / f32 (v0..)
 *         v128:0x00112233445566778899AABBCCDDEEFF
 *         &sym                            address of data symbol sym
 *         @func                           function reference (LFN)
 *         "text"                          pointer to a NUL-terminated copy
 *                                         (sandbox: in memory grown for it)
 * RESULT  the same literals (exact bit comparison; nan matches any NaN),
 *         or _ (any integer) and _v (any FP/vector value)
 * TEXT    C escapes \n \t \\ \" \0 \xHH
 *
 * NAME is a function name (exported or not). Host functions: the standard
 * library (cvm.h; stdout is captured per call) plus
 *   "test"."apply"(fnref, x) -> fnref(x)      re-entrant call through the API
 *   "test"."fail"(code)                       fails: trap HOST with that code
 *   "test"."interrupt"()                      arms the instance's poll
 *
 * Every tier is checked against the same files: the tier-0 interpreter,
 * cvm2asm's translated code (make test-aot) and the JIT (make test-jit).
 */
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/cvm.h"

#ifdef __linux__
#include <sys/prctl.h>
#endif

static int verbose;
static int tier = CVM_AOT_AUTO;

/* ── Small utilities ─────────────────────────────────────────────────────── */

typedef struct buf { char *p; size_t n, cap; } buf;

static void buf_add(buf *b, const void *data, size_t len) {
    if (b->n + len + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->n + len + 1) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) { perror("cvm-test"); exit(2); }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->n, data, len);
    b->n += len;
    b->p[b->n] = '\0';
}

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    buf b = { 0 };
    char tmp[65536];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_add(&b, tmp, n);
    fclose(f);
    if (!b.p) buf_add(&b, "", 0);
    *len = b.n;
    return b.p;
}

/* Print a byte string with escapes, for diagnostics. */
static void put_escaped(FILE *f, const char *s, size_t n) {
    fputc('"', f);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n') fputs("\\n", f);
        else if (c == '\t') fputs("\\t", f);
        else if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
        else if (c < 32 || c > 126) fprintf(f, "\\x%02X", c);
        else fputc(c, f);
    }
    fputc('"', f);
}

/* ── Directive parsing ───────────────────────────────────────────────────── */

typedef struct lexer { const char *s; const char *err; } lexer;

static void skip_ws(lexer *L) { while (*L->s == ' ' || *L->s == '\t') L->s++; }

static int accept(lexer *L, const char *tok) {
    skip_ws(L);
    size_t n = strlen(tok);
    if (strncmp(L->s, tok, n) != 0) return 0;
    L->s += n;
    return 1;
}

static int ident(lexer *L, char *out, size_t len) {
    skip_ws(L);
    size_t k = 0;
    while (isalnum((unsigned char)*L->s) || *L->s == '_' || *L->s == '.' || *L->s == '$') {
        if (k + 1 < len) out[k++] = *L->s;
        L->s++;
    }
    out[k] = '\0';
    return k > 0;
}

static int string_lit(lexer *L, buf *out) {
    skip_ws(L);
    if (*L->s != '"') return 0;
    L->s++;
    while (*L->s && *L->s != '"') {
        char c = *L->s++;
        if (c == '\\') {
            char e = *L->s++;
            switch (e) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case '0': c = '\0'; break;
            case '\\': case '"': c = e; break;
            case 'x': {
                char hex[3] = { 0, 0, 0 };
                for (int i = 0; i < 2 && isxdigit((unsigned char)*L->s); i++) hex[i] = *L->s++;
                c = (char)strtol(hex, NULL, 16);
                break;
            }
            default: L->err = "unknown escape in string"; return 0;
            }
        }
        buf_add(out, &c, 1);
    }
    if (*L->s != '"') { L->err = "unterminated string"; return 0; }
    L->s++;
    if (!out->p) buf_add(out, "", 0);
    return 1;
}

typedef enum { V_INT, V_F64, V_F32, V_V128, V_SYM, V_FUNC, V_STR, V_ANY_I, V_ANY_V } vtype;

typedef struct value {
    vtype type;
    int nan;                    /* expected value "nan": any NaN matches */
    cvm_val v;
    char name[64];              /* V_SYM, V_FUNC */
    buf str;                    /* V_STR */
} value;

static int parse_value(lexer *L, value *out) {
    memset(out, 0, sizeof *out);
    skip_ws(L);
    const char *s = L->s;
    if (*s == '&' || *s == '@') {
        L->s++;
        out->type = *s == '&' ? V_SYM : V_FUNC;
        if (!ident(L, out->name, sizeof out->name)) { L->err = "expected a name"; return 0; }
        return 1;
    }
    if (*s == '"') {
        out->type = V_STR;
        return string_lit(L, &out->str);
    }
    if (strncmp(s, "_v", 2) == 0 && !isalnum((unsigned char)s[2])) { L->s += 2; out->type = V_ANY_V; return 1; }
    if (*s == '_' && !isalnum((unsigned char)s[1])) { L->s++; out->type = V_ANY_I; return 1; }
    if (strncmp(s, "v128:0x", 7) == 0) {
        const char *h = s + 7;
        size_t n = 0;
        while (isxdigit((unsigned char)h[n])) n++;
        if (n != 32) { L->err = "v128 needs exactly 32 hex digits"; return 0; }
        char part[17];
        memcpy(part, h, 16); part[16] = 0;
        uint64_t hi = strtoull(part, NULL, 16);
        memcpy(part, h + 16, 16);
        uint64_t lo = strtoull(part, NULL, 16);
        out->type = V_V128;
        out->v.kind = CVM_V128;
        out->v.v128.l[0] = lo;
        out->v.v128.l[1] = hi;
        L->s = h + 32;
        return 1;
    }
    /* numbers */
    const char *p = s;
    int neg = 0;
    if (*p == '-' || *p == '+') { neg = *p == '-'; p++; }
    if (strncmp(p, "inf", 3) == 0 || strncmp(p, "nan", 3) == 0) {
        int isnan_ = p[0] == 'n';
        p += 3;
        double d = isnan_ ? NAN : (neg ? -INFINITY : INFINITY);
        out->nan = isnan_;
        if (*p == 'f') { p++; out->type = V_F32; out->v = CVM_F((float)d); }
        else { out->type = V_F64; out->v = CVM_D(d); }
        L->s = p;
        return 1;
    }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        char *end;
        uint64_t u = strtoull(p, &end, 16);
        if (end == p + 2) { L->err = "bad hex number"; return 0; }
        out->type = V_INT;
        out->v = CVM_I(neg ? (uint64_t)0 - u : u);
        L->s = end;
        return 1;
    }
    if (!isdigit((unsigned char)*p) && *p != '.') { L->err = "expected a value"; return 0; }
    const char *q = p;
    while (isdigit((unsigned char)*q)) q++;
    if (*q == '.' || *q == 'e' || *q == 'E') {
        char *end;
        double d = strtod(s, &end);
        if (*end == 'f') { out->type = V_F32; out->v = CVM_F((float)d); end++; }
        else { out->type = V_F64; out->v = CVM_D(d); }
        L->s = end;
        return 1;
    }
    char *end;
    uint64_t u = strtoull(p, &end, 10);
    out->type = V_INT;
    out->v = CVM_I(neg ? (uint64_t)0 - u : u);
    L->s = end;
    return 1;
}

static void value_free(value *v) { free(v->str.p); }

static void print_value(FILE *f, const value *x) {
    switch (x->type) {
    case V_INT: fprintf(f, "%" PRId64, (int64_t)x->v.i64);
                if (x->v.i64 > 9 && x->v.i64 < (uint64_t)-9) fprintf(f, " (0x%" PRIX64 ")", x->v.i64);
                break;
    case V_F64: fprintf(f, "%.17g", x->v.f64); break;
    case V_F32: fprintf(f, "%.9gf", (double)x->v.f32); break;
    case V_V128: fprintf(f, "v128:0x%016" PRIX64 "%016" PRIX64, x->v.v128.l[1], x->v.v128.l[0]); break;
    default: fputs("_", f); break;
    }
}

/* ── Test host functions ─────────────────────────────────────────────────── */

static int64_t capture(void *ctx, int fd, const void *data, size_t len) {
    if (fd == 1) buf_add(ctx, data, len);
    else if (fd == 2) fwrite(data, 1, len, stderr);
    else return -1;
    return (int64_t)len;
}

static int h_apply(cvm_thread *t, void *ctx) {
    (void)ctx;
    cvm_val arg = CVM_I(t->r[1]), res = CVM_I(0);
    cvm_error err;
    cvm_status st = cvm_call_ref(t, t->r[0], &arg, 1, &res, 1, &err);
    if (st == CVM_TRAPPED) return 1000 + err.trap.code;   /* nested trap -> HOST (1000+code) */
    if (st != CVM_OK) return 999;
    t->r[0] = res.i64;
    return 0;
}

static int h_fail(cvm_thread *t, void *ctx) { (void)ctx; return (int)t->r[0]; }
static int h_interrupt(cvm_thread *t, void *ctx) { (void)ctx; cvm_instance_interrupt(cvm_thread_instance(t)); return 0; }

/* ── Running one file ────────────────────────────────────────────────────── */

typedef struct runner {
    const char *path;
    int profile;                /* CVM_PROFILE_* to force */
    int failures, calls, skipped;
} runner;

static const char *profile_name(int p) { return p == CVM_PROFILE_SANDBOX ? "sandbox" : "native"; }

#define TFAIL(R, line, ...) do { \
    (R)->failures++; \
    fprintf(stderr, "%s:%d: FAIL [%s]: ", (R)->path, (line), profile_name((R)->profile)); \
    fprintf(stderr, __VA_ARGS__); \
    fputc('\n', stderr); \
} while (0)

static void asm_diag(void *ctx, const char *msg) {
    buf *b = ctx;
    if (b->n == 0) buf_add(b, msg, strlen(msg));
}

typedef struct directive { int line; const char *text; } directive;

static int match_trap_name(const char *name) {
    for (int c = 0; c <= CVM_TRAP_BOUNDS; c++)
        if (strcmp(cvm_trap_name(c), name) == 0) return c;
    return -1;
}

static int values_equal(const value *want, const cvm_val *got) {
    switch (want->type) {
    case V_ANY_I: case V_ANY_V: return 1;
    case V_INT: return got->i64 == want->v.i64;
    case V_F64: if (want->nan) return isnan(got->f64);
                return memcmp(&got->f64, &want->v.f64, 8) == 0;
    case V_F32: if (want->nan) return isnan(got->f32);
                return memcmp(&got->f32, &want->v.f32, 4) == 0;
    case V_V128: return memcmp(&got->v128, &want->v.v128, 16) == 0;
    default: return 0;
    }
}

static void run_call(runner *R, int line, const char *text, cvm_instance *inst, cvm_thread *t, buf *out) {
    lexer L = { text, NULL };
    char fname[128];
    value args[16], want[4];
    size_t nargs = 0, nwant = 0;
    int want_trap = -1, want_code = -1, want_at = -1, check_results = 1;
    buf want_out = { 0 };
    int has_out = 0;

    if (!ident(&L, fname, sizeof fname)) { TFAIL(R, line, "call: expected a function name"); return; }
    if (!accept(&L, "(")) { TFAIL(R, line, "call: expected '('"); return; }
    if (!accept(&L, ")")) {
        do {
            if (nargs == 16) { TFAIL(R, line, "call: too many arguments"); goto out; }
            if (!parse_value(&L, &args[nargs])) { TFAIL(R, line, "call: %s", L.err ? L.err : "bad argument"); goto out; }
            nargs++;
        } while (accept(&L, ","));
        if (!accept(&L, ")")) { TFAIL(R, line, "call: expected ')'"); goto out; }
    }
    if (!accept(&L, "=>")) { TFAIL(R, line, "call: expected '=>'"); goto out; }
    if (accept(&L, "trap ")) {
        char tn[32];
        ident(&L, tn, sizeof tn);
        if ((want_trap = match_trap_name(tn)) < 0) { TFAIL(R, line, "unknown trap name '%s'", tn); goto out; }
        skip_ws(&L);
        if (isdigit((unsigned char)*L.s)) want_code = (int)strtol(L.s, (char **)&L.s, 0);
        if (accept(&L, "at")) {
            skip_ws(&L);
            if (!isdigit((unsigned char)*L.s)) { TFAIL(R, line, "at: expected an offset"); goto out; }
            want_at = (int)strtol(L.s, (char **)&L.s, 0);
        }
    } else if (accept(&L, "ok")) {
        check_results = 0;
    } else {
        do {
            if (nwant == 4) { TFAIL(R, line, "call: too many results"); goto out; }
            if (!parse_value(&L, &want[nwant]) || (want[nwant].type >= V_SYM && want[nwant].type <= V_STR)) {
                TFAIL(R, line, "call: %s", L.err ? L.err : "bad result");
                nwant++;
                goto out;
            }
            nwant++;
        } while (accept(&L, ","));
    }
    if (accept(&L, "stdout")) {
        if (!string_lit(&L, &want_out)) { TFAIL(R, line, "stdout: %s", L.err ? L.err : "expected a string"); goto out; }
        has_out = 1;
    }
    skip_ws(&L);
    if (*L.s && *L.s != ';') { TFAIL(R, line, "call: unexpected text '%s'", L.s); goto out; }

    uint32_t func;
    if (cvm_lookup_ex(inst, fname, CVM_LOOKUP_ANY, &func) != CVM_OK) { TFAIL(R, line, "no function '%s'", fname); goto out; }

    cvm_val av[16], rv[4];
    for (size_t i = 0; i < nargs; i++) {
        value *a = &args[i];
        switch (a->type) {
        case V_SYM: {
            uint64_t addr;
            if (cvm_lookup_sym(inst, a->name, CVM_LOOKUP_ANY, NULL, &addr) != CVM_OK) {
                TFAIL(R, line, "no data symbol '%s'", a->name);
                goto out;
            }
            av[i] = CVM_I(addr);
            break;
        }
        case V_FUNC: {
            uint32_t f;
            if (cvm_lookup_ex(inst, a->name, CVM_LOOKUP_ANY, &f) != CVM_OK) { TFAIL(R, line, "no function '%s'", a->name); goto out; }
            av[i] = CVM_I(cvm_instance_fnref(inst, f));
            break;
        }
        case V_STR:
            if (R->profile == CVM_PROFILE_SANDBOX) {
                /* the program can only see its region: copy into fresh pages */
                uint64_t pages = (a->str.n + 1 + 65535) / 65536;
                int64_t old = cvm_memory_grow(inst, pages);
                void *dst = old < 0 ? NULL : cvm_host_ptr(inst, (uint64_t)old * 65536, a->str.n + 1);
                if (!dst) { TFAIL(R, line, "cannot place a string argument in sandbox memory"); goto out; }
                memcpy(dst, a->str.p, a->str.n + 1);
                av[i] = CVM_I((uint64_t)old * 65536);
            } else {
                av[i] = CVM_I((uintptr_t)a->str.p);              /* native: host memory */
            }
            break;
        case V_ANY_I: case V_ANY_V: TFAIL(R, line, "'_' is not an argument"); goto out;
        default: av[i] = a->v; break;
        }
    }
    for (size_t i = 0; i < nwant; i++) {
        rv[i] = want[i].v;
        if (want[i].type == V_ANY_I) rv[i].kind = CVM_I64;
        if (want[i].type == V_ANY_V) rv[i].kind = CVM_V128;
    }

    out->n = 0;
    if (out->p) out->p[0] = '\0';
    cvm_error err;
    cvm_status st = cvm_call(t, func, av, nargs, rv, check_results ? nwant : 0, &err);
    R->calls++;
    if (verbose) printf("%s:%d [%s]: %s(...) -> %s\n", R->path, line, profile_name(R->profile), fname, st == CVM_OK ? "ok" : err.msg);

    if (st != CVM_OK && st != CVM_TRAPPED) { TFAIL(R, line, "%s: %s", fname, err.msg); goto out; }
    if (want_trap >= 0) {
        if (st != CVM_TRAPPED) TFAIL(R, line, "%s: expected trap %s, but it returned", fname, cvm_trap_name(want_trap));
        else if (err.trap.code != want_trap || (want_code >= 0 && err.trap.user != (uint32_t)want_code) ||
                 (want_at >= 0 && err.trap.offset != (uint32_t)want_at))
            TFAIL(R, line, "%s: expected trap %s%s, got %s", fname, cvm_trap_name(want_trap),
                  want_at >= 0 ? " at the given offset" : "", err.msg);
    } else if (st == CVM_TRAPPED) {
        TFAIL(R, line, "%s: unexpected %s", fname, err.msg);
    } else if (check_results) {
        for (size_t i = 0; i < nwant; i++)
            if (!values_equal(&want[i], &rv[i])) {
                value got = want[i];
                got.v = rv[i];
                if (got.type == V_ANY_I || got.type == V_ANY_V) continue;
                R->failures++;
                fprintf(stderr, "%s:%d: FAIL [%s]: %s: result %zu: expected ", R->path, line, profile_name(R->profile), fname, i + 1);
                print_value(stderr, &want[i]);
                fputs(", got ", stderr);
                print_value(stderr, &got);
                fputc('\n', stderr);
            }
    }
    if (has_out && (out->n != want_out.n || memcmp(out->p, want_out.p, out->n) != 0)) {
        R->failures++;
        fprintf(stderr, "%s:%d: FAIL [%s]: %s: stdout ", R->path, line, profile_name(R->profile), fname);
        put_escaped(stderr, out->p ? out->p : "", out->n);
        fputs(", expected ", stderr);
        put_escaped(stderr, want_out.p, want_out.n);
        fputc('\n', stderr);
    }
out:
    for (size_t i = 0; i < nargs; i++) value_free(&args[i]);
    for (size_t i = 0; i < nwant; i++) value_free(&want[i]);
    free(want_out.p);
}

static void run_file(runner *R) {
    size_t len;
    char *src = read_file(R->path, &len);
    if (!src) { TFAIL(R, 0, "cannot read the file"); return; }

    /* collect directives */
    directive *dirs = NULL;
    size_t ndirs = 0;
    int line = 1, want_error_line = 0, auto_poll = 0, only_other = 0;
    buf want_error = { 0 };
    for (char *p = src; *p; line++) {
        char *eol = strchr(p, '\n');
        char *bang = strstr(p, ";!");
        if (bang && (!eol || bang < eol)) {
            lexer L = { bang + 2, NULL };
            if (accept(&L, "call ")) {
                directive *nd = realloc(dirs, (ndirs + 1) * sizeof *nd);
                if (!nd) { perror("cvm-test"); exit(2); }
                dirs = nd;
                char *text = malloc((size_t)((eol ? eol : p + strlen(p)) - L.s) + 1);
                if (!text) { perror("cvm-test"); exit(2); }
                size_t n = (size_t)((eol ? eol : p + strlen(p)) - L.s);
                memcpy(text, L.s, n);
                text[n] = '\0';
                dirs[ndirs++] = (directive){ line, text };
            } else if (accept(&L, "error")) {
                want_error_line = line;
                if (!string_lit(&L, &want_error)) TFAIL(R, line, "error: expected a string");
            } else if (accept(&L, "auto_poll")) {
                auto_poll = 1;
            } else if (accept(&L, "profile")) {
                char pn[32];
                ident(&L, pn, sizeof pn);
                if (strcmp(pn, "native") && strcmp(pn, "sandbox")) TFAIL(R, line, "profile: native or sandbox");
                else if (strcmp(pn, profile_name(R->profile))) only_other = 1;
            } else {
                TFAIL(R, line, "unknown directive");
            }
        }
        if (!eol) break;
        p = eol + 1;
    }

    if (only_other) {                     /* pinned to the other profile */
        R->skipped = 1;
        for (size_t i = 0; i < ndirs; i++) free((void *)dirs[i].text);
        free(dirs);
        free(want_error.p);
        free(src);
        return;
    }

    /* assemble, load (verify), link, instantiate */
    buf diag = { 0 };
    cvm_asm_opts ao = { 0 };
    ao.filename = R->path;
    ao.diag = asm_diag;
    ao.diag_ctx = &diag;
    cvm_module m;
    cvm_program *prog = NULL;
    cvm_instance *inst = NULL;
    cvm_linker *lk = NULL;
    buf out = { 0 };
    cvm_error err;
    const char *stage_err = NULL;

    int assembled = cvm_assemble(src, len, &ao, &m) == 0;
    if (assembled) m.profile = (uint8_t)R->profile;
    if (!assembled) {
        stage_err = diag.p ? diag.p : "assembly failed";
    } else if (cvm_load_module(&m, &prog, &err) != CVM_OK) {
        stage_err = err.msg;
    } else {
        lk = cvm_linker_new();
        if (!lk || cvm_linker_define_stdlib(lk, capture, &out) != CVM_OK ||
            cvm_linker_define(lk, "test", "apply", "ii:i", h_apply, NULL, NULL) != CVM_OK ||
            cvm_linker_define(lk, "test", "fail", "i:", h_fail, NULL, NULL) != CVM_OK ||
            cvm_linker_define(lk, "test", "interrupt", ":", h_interrupt, NULL, NULL) != CVM_OK) {
            fprintf(stderr, "cvm-test: out of memory\n");
            exit(2);
        }
        cvm_config cfg = { 0 };
        cfg.force_auto_poll = auto_poll;
        cfg.aot = tier;
        if (cvm_instantiate(prog, lk, &cfg, &inst, &err) != CVM_OK) stage_err = err.msg;
    }

    if (want_error_line) {
        if (!stage_err) TFAIL(R, want_error_line, "expected an error containing \"%s\", but the file loaded", want_error.p);
        else if (!strstr(stage_err, want_error.p))
            TFAIL(R, want_error_line, "expected an error containing \"%s\", got: %s", want_error.p, stage_err);
        else if (verbose) printf("%s:%d [%s]: error as expected: %s\n", R->path, want_error_line, profile_name(R->profile), stage_err);
    } else if (stage_err) {
        TFAIL(R, 1, "%s", stage_err);
    } else {
        cvm_thread *t = cvm_thread_new(inst, NULL);
        if (!t) { fprintf(stderr, "cvm-test: out of memory\n"); exit(2); }
        for (size_t i = 0; i < ndirs; i++) run_call(R, dirs[i].line, dirs[i].text, inst, t, &out);
        cvm_thread_free(t);
    }

    for (size_t i = 0; i < ndirs; i++) free((void *)dirs[i].text);
    free(dirs);
    free(want_error.p);
    free(diag.p);
    cvm_instance_free(inst);
    cvm_program_free(prog);
    cvm_linker_free(lk);
    free(out.p);
    free(src);
}

int main(int argc, char **argv) {
#ifdef __linux__
    /* CVM_TEST_NO_CORE=1: no core dump if a tier under test crashes */
    if (getenv("CVM_TEST_NO_CORE")) prctl(PR_SET_DUMPABLE, 0);
#endif
    int nruns = 0, failures = 0, calls = 0, failed_runs = 0, nfiles = 0;
    int profiles[2] = { CVM_PROFILE_NATIVE, CVM_PROFILE_SANDBOX }, nprof = 2;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) { verbose = 1; continue; }
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (!strcmp(p, "native")) { profiles[0] = CVM_PROFILE_NATIVE; nprof = 1; }
            else if (!strcmp(p, "sandbox")) { profiles[0] = CVM_PROFILE_SANDBOX; nprof = 1; }
            else if (!strcmp(p, "both")) { profiles[0] = CVM_PROFILE_NATIVE; nprof = 2; }
            else { fprintf(stderr, "cvm-test: -p native|sandbox|both\n"); return 2; }
            continue;
        }
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (!strcmp(p, "auto")) tier = CVM_AOT_AUTO;
            else if (!strcmp(p, "interp")) tier = CVM_AOT_OFF;
            else if (!strcmp(p, "aot")) tier = CVM_AOT_REQUIRE;
            else if (!strcmp(p, "jit")) tier = CVM_AOT_JIT;
            else { fprintf(stderr, "cvm-test: -t auto|interp|aot|jit\n"); return 2; }
            continue;
        }
        if (argv[i][0] == '-') { fprintf(stderr, "usage: cvm-test [-v] [-p native|sandbox|both] [-t auto|interp|aot|jit] FILE.s...\n"); return 2; }
        nfiles++;
        for (int k = 0; k < nprof; k++) {
            runner R = { argv[i], profiles[k], 0, 0, 0 };
            run_file(&R);
            if (R.skipped) continue;
            nruns++;
            calls += R.calls;
            failures += R.failures;
            if (R.failures) failed_runs++;
        }
    }
    if (!nfiles) { fprintf(stderr, "usage: cvm-test [-v] [-p native|sandbox|both] [-t auto|interp|aot|jit] FILE.s...\n"); return 2; }
    printf("cvm-test: %d file(s), %d run(s), %d call(s), %d failure(s) in %d run(s)\n",
           nfiles, nruns, calls, failures, failed_runs);
    return failures ? 1 : 0;
}
