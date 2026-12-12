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

/* Random Cz programs for differential testing of code generation (milestone 4).
 *
 *   gen_czprog SEED [FUNCTIONS [EXTRA_DEPTH [FLOATS]]]
 *
 * writes a program in the subset of Cz that is also valid C (with
 * tests/cz/compat.h), so the host compiler computes the expected results:
 * typed integer expressions, locals (more than there are registers),
 * globals, a local array, if/for/while/switch, compound assignments, calls
 * to earlier functions, and "//! call" lines with "=> ?" for
 * tests/cz/cgtest.sh --fill. Left shifts and divisions are guarded so that no
 * C undefined behaviour is involved. Four float64 and two float32 locals take
 * part too (milestone 5); a float becomes an integer only through fq(), which
 * clamps, so no out-of-range conversion occurs. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *name; int bits; int sg; } Ty;
static const Ty TY[8] = {
    { "int8", 8, 1 }, { "uint8", 8, 0 }, { "int16", 16, 1 }, { "uint16", 16, 0 },
    { "int32", 32, 1 }, { "uint32", 32, 0 }, { "int64", 64, 1 }, { "uint64", 64, 0 },
};
#define I32 (&TY[4])

static int ND, NS;             /* float locals declared so far (d0.., s0..) */
static int FLT = 1;            /* use floating point */
static int DEEP;               /* extra expression depth (register pressure) */
static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static int R(int n) { return (int)(rnd() % (uint64_t)n); }

typedef struct { char *s; const Ty *t; } Ex;

static char *fmt(const char *f, ...) {
    char tmp[8192];
    va_list ap;
    va_start(ap, f);
    vsnprintf(tmp, sizeof tmp, f, ap);
    va_end(ap);
    return strdup(tmp);
}

static const Ty *promote(const Ty *t) { return t->bits < 32 ? I32 : t; }
static const Ty *common(const Ty *a, const Ty *b) {
    a = promote(a);
    b = promote(b);
    if (a->bits != b->bits) return a->bits > b->bits ? a : b;
    return a->sg ? b : a;
}

typedef struct { char name[16]; const Ty *t; } Var;
typedef struct {
    Var v[40];
    int n;
    int nfn;        /* functions defined so far */
    int loop;
} Env;

static const Ty *FN_RET[64];
static int FN_IMPURE[64];     /* writes a global, directly or through a call */
static int cur_impure;
static int FN_NP[64];
static const Ty *FN_PT[64][8];
static Var G[4];
static int nloopvar;

static const char *EDGE[] = {
    "0", "1", "2", "3", "7", "8", "15", "16", "31", "32", "63", "64", "100", "127", "128", "255", "256", "1000", "32767",
    "32768", "65535", "65536", "(-1)", "(-2)", "(-7)", "(-128)", "(-129)", "(-32768)", "(-100000)", "2147483647",
    "(-2147483647 - 1)", "0x80000000", "0xFFFFFFFF", "4294967296", "0x7FFFFFFFFFFFFFFF", "0x8000000000000000",
    "0xFFFFFFFFFFFFFFFF", "123456789", "(-987654321)", "0x123456789ABCDEF", "1000000007",
};

static char *konst(void) {
    if (R(3) == 0) return fmt("%d", R(40));
    if (R(5) == 0) return fmt("(%d)", -R(40) - 1);
    if (R(8) == 0) return fmt("0x%llx", (unsigned long long)rnd());
    return strdup(EDGE[R((int)(sizeof EDGE / sizeof *EDGE))]);
}

static Ex expr(Env *e, int depth);

static const char *FK[] = { "0.0", "1.0", "(-2.5)", "0.1", "3.14159", "1e10", "(-1e-3)", "100.0", "0.5", "123456.789", "(-7.0)", "1e300", "2.0" };

/* a float64-valued expression */
static char *fex(Env *e, int depth) {
    if (depth <= 0 || R(5) == 0) {
        switch (R(5)) {
        case 0: return strdup(FK[R((int)(sizeof FK / sizeof *FK))]);
        case 1: if (NS) return fmt("((float64)s%d)", R(NS)); return strdup("1.5");
        case 2: { Ex x = expr(e, 1); return fmt("((float64)(int32)%s)", x.s); }
        default: if (ND) return fmt("d%d", R(ND)); return strdup("0.25");
        }
    }
    switch (R(8)) {
    case 0: case 1: case 2: case 3: {
        static const char *ops[] = { "+", "-", "*", "/" };
        char *a = fex(e, depth - 1), *b = fex(e, depth - 1);
        return fmt("(%s %s %s)", a, ops[R(4)], b);
    }
    case 4: return fmt("(-%s)", fex(e, depth - 1));
    case 5: return fmt("((float64)(float32)%s)", fex(e, depth - 1));
    case 6: {
        Ex c = expr(e, depth - 1);
        char *a = fex(e, depth - 1), *b = fex(e, depth - 1);
        return fmt("(%s ? %s : %s)", c.s, a, b);
    }
    default: if (ND) return fmt("d%d", R(ND)); return strdup("2.0");
    }
}

static Ex leaf(Env *e) {
    if (R(4) == 0) {
        const Ty *t = R(2) ? I32 : &TY[R(8)];
        char *k = konst();
        /* a bare constant has the type of its literal; cast to be sure of the type */
        return (Ex){ fmt("((%s)%s)", t->name, k), t };
    }
    Var *v = R(8) == 0 ? &G[R(4)] : &e->v[R(e->n)];
    return (Ex){ strdup(v->name), v->t };
}

static Ex shiftcount(Env *e, const Ty *left, int depth) {
    Ex c = expr(e, depth);
    return (Ex){ fmt("(%s & %d)", c.s, promote(left)->bits - 1), I32 };
}

static Ex expr(Env *e, int depth) {
    if (depth <= 0 || R(6) == 0) return leaf(e);
    switch (FLT ? R(17) : R(14)) {
    case 14: return (Ex){ fmt("fq(%s)", fex(e, depth - 1)), &TY[6] };
    case 15: {
        static const char *ops[] = { "<", "<=", ">", ">=", "==", "!=" };
        char *a = fex(e, depth - 1), *b = fex(e, depth - 1);
        return (Ex){ fmt("(%s %s %s)", a, ops[R(6)], b), I32 };
    }
    case 16: return (Ex){ fmt("(%s ? 1 : 0)", fex(e, depth - 1)), I32 };
    case 0: case 1: case 2: case 3: {                        /* + - * & | ^ */
        static const char *ops[] = { "+", "-", "*", "&", "|", "^" };
        Ex a = expr(e, depth - 1), b = expr(e, depth - 1);
        return (Ex){ fmt("(%s %s %s)", a.s, ops[R(6)], b.s), common(a.t, b.t) };
    }
    case 4: {                                                /* / % */
        Ex a = expr(e, depth - 1), b = expr(e, depth - 1);
        return (Ex){ fmt("(%s %s ((%s & 127) + 1))", a.s, R(2) ? "/" : "%", b.s), common(a.t, promote(b.t)) };
    }
    case 5: {                                                /* << >> */
        Ex a = expr(e, depth - 1);
        Ex c = shiftcount(e, a.t, depth - 1);
        return (Ex){ fmt("(%s %s %s)", a.s, R(2) ? "<<" : ">>", c.s), promote(a.t) };
    }
    case 6: {                                                /* comparison */
        static const char *ops[] = { "<", "<=", ">", ">=", "==", "!=" };
        Ex a = expr(e, depth - 1), b = expr(e, depth - 1);
        return (Ex){ fmt("(%s %s %s)", a.s, ops[R(6)], b.s), I32 };
    }
    case 7: {                                                /* && || ! */
        Ex a = expr(e, depth - 1), b = expr(e, depth - 1);
        int k = R(3);
        if (k == 2) return (Ex){ fmt("(!%s)", a.s), I32 };
        return (Ex){ fmt("(%s %s %s)", a.s, k ? "&&" : "||", b.s), I32 };
    }
    case 8: {                                                /* unary */
        Ex a = expr(e, depth - 1);
        return (Ex){ fmt("(%s%s)", R(2) ? "-" : "~", a.s), promote(a.t) };
    }
    case 9: {                                                /* cast */
        Ex a = expr(e, depth - 1);
        const Ty *t = &TY[R(8)];
        return (Ex){ fmt("((%s)%s)", t->name, a.s), t };
    }
    case 10: {                                               /* ?: */
        Ex c = expr(e, depth - 1), a = expr(e, depth - 1), b = expr(e, depth - 1);
        return (Ex){ fmt("(%s ? %s : %s)", c.s, a.s, b.s), common(a.t, b.t) };
    }
    case 11: {                                               /* array */
        Ex i = expr(e, depth - 1);
        return (Ex){ fmt("arr[%s & 7]", i.s), I32 };
    }
    case 12: {                                               /* call */
        int pure[64], np = 0;
        for (int i = 0; i < e->nfn; i++) if (!FN_IMPURE[i]) pure[np++] = i;
        if (np == 0) return leaf(e);
        int f = pure[R(np)];
        char *args = strdup("");
        for (int i = 0; i < FN_NP[f]; i++) {
            Ex a = expr(e, depth - 2);
            args = fmt("%s%s%s", args, i ? ", " : "", a.s);
        }
        return (Ex){ fmt("f%d(%s)", f, args), FN_RET[f] };
    }
    default: return leaf(e);
    }
}

static void indent(int n) { for (int i = 0; i < n; i++) fputs("    ", stdout); }

static Var *pick_lvalue(Env *e) {
    if (R(6) == 0) { cur_impure = 1; return &G[R(4)]; }
    for (int tries = 0; tries < 50; tries++) {
        Var *v = &e->v[R(e->n)];
        if (v->name[0] != 'i') return v;                   /* loop variables stay as they are */
    }
    cur_impure = 1;
    return &G[0];
}

static void stmt(Env *e, int ind, int depth);

static void block(Env *e, int ind, int depth, int n) {
    int saved = e->n;
    for (int i = 0; i < n; i++) stmt(e, ind, depth);
    e->n = saved;
}

static void stmt(Env *e, int ind, int depth) {
    int k = R(depth > 0 ? 14 : 8);
    if (k == 6 && e->nfn > 0 && R(2)) k = 99;
    if (FLT && R(7) == 0) k = 100;
    indent(ind);
    switch (k) {
    case 0: case 1: case 2: {                                /* v = E */
        Var *v = pick_lvalue(e);
        Ex x = expr(e, 3 + DEEP);
        printf("%s = %s;\n", v->name, x.s);
        return;
    }
    case 3: case 4: {                                        /* v op= E */
        static const char *ops[] = { "+=", "-=", "*=", "&=", "|=", "^=" };
        Var *v = pick_lvalue(e);
        Ex x = expr(e, 3 + DEEP);
        printf("%s %s %s;\n", v->name, ops[R(6)], x.s);
        return;
    }
    case 5: {                                                /* shifts and division */
        Var *v = pick_lvalue(e);
        Ex x = expr(e, 2 + DEEP);
        int m = R(3);
        if (m == 0) printf("%s <<= (%s & %d);\n", v->name, x.s, promote(v->t)->bits - 1);
        else if (m == 1) printf("%s >>= (%s & %d);\n", v->name, x.s, promote(v->t)->bits - 1);
        else printf("%s %s= ((%s & 127) + 1);\n", v->name, R(2) ? "/" : "%", x.s);
        return;
    }
    case 6: {                                                /* ++ -- */
        Var *v = pick_lvalue(e);
        int m = R(4);
        printf(m == 0 ? "%s++;\n" : m == 1 ? "%s--;\n" : m == 2 ? "++%s;\n" : "--%s;\n", v->name);
        return;
    }
    case 7: {                                                /* arr[i] op= E */
        Ex i = expr(e, 2 + DEEP), x = expr(e, 3 + DEEP);
        static const char *ops[] = { "=", "+=", "-=", "^=", "|=" };
        printf("arr[%s & 7] %s %s;\n", i.s, ops[R(5)], x.s);
        return;
    }
    case 8: case 9: {                                        /* if */
        Ex c = expr(e, 3 + DEEP);
        printf("if (%s) {\n", c.s);
        block(e, ind + 1, depth - 1, 1 + R(3));
        indent(ind);
        if (R(2)) {
            printf("} else {\n");
            block(e, ind + 1, depth - 1, 1 + R(3));
            indent(ind);
        }
        printf("}\n");
        return;
    }
    case 10: {                                               /* for */
        int id = nloopvar++;
        printf("for (int32 i%d = 0; i%d < %d; i%d++) {\n", id, id, 1 + R(5), id);
        int saved = e->n;
        snprintf(e->v[e->n].name, sizeof e->v[0].name, "i%d", id);
        e->v[e->n++].t = I32;
        block(e, ind + 1, depth - 1, 1 + R(4));
        e->n = saved;
        indent(ind);
        printf("}\n");
        return;
    }
    case 11: {                                               /* while with a counter */
        int id = nloopvar++;
        printf("{\n");
        indent(ind + 1);
        printf("int32 i%d = %d;\n", id, 1 + R(4));
        indent(ind + 1);
        printf("while (i%d > 0) {\n", id);
        int saved = e->n;
        snprintf(e->v[e->n].name, sizeof e->v[0].name, "i%d", id);
        e->v[e->n++].t = I32;
        block(e, ind + 2, depth - 1, 1 + R(3));
        e->n = saved;
        indent(ind + 2);
        printf("i%d--;\n", id);
        if (R(3) == 0) {
            Ex c = expr(e, 2 + DEEP);
            indent(ind + 2);
            printf("if (%s) break;\n", c.s);
        }
        indent(ind + 1);
        printf("}\n");
        indent(ind);
        printf("}\n");
        return;
    }
    case 12: {                                               /* switch */
        Ex c = expr(e, 2 + DEEP);
        printf("switch (%s & 7) {\n", c.s);
        int ncase = 2 + R(4);
        for (int i = 0; i < ncase; i++) {
            indent(ind);
            printf("case %d:\n", i * (R(2) ? 1 : 1) + (R(3) == 0 ? 0 : 0));
            block(e, ind + 1, depth - 1, 1 + R(2));
            if (R(3)) { indent(ind + 1); printf("break;\n"); }
        }
        indent(ind);
        printf("default:\n");
        block(e, ind + 1, depth - 1, 1);
        indent(ind);
        printf("}\n");
        return;
    }
    case 100: {                                              /* float statements */
        int v = R(4), m = R(7);
        if (m == 0) printf("d%d = %s;\n", v, fex(e, 3 + DEEP));
        else if (m == 1) printf("d%d += %s;\n", v, fex(e, 3 + DEEP));
        else if (m == 2) printf("d%d *= %s;\n", v, fex(e, 2 + DEEP));
        else if (m == 3) printf("s%d = (float32)%s;\n", R(2), fex(e, 3 + DEEP));
        else if (m == 4) printf("s%d -= (float32)%s;\n", R(2), fex(e, 2 + DEEP));
        else if (m == 5) printf(R(2) ? "d%d++;\n" : "--d%d;\n", v);
        else printf("if (%s < %s) d%d /= 2.0; else s%d += 1.5f;\n", fex(e, 2 + DEEP), fex(e, 2 + DEEP), v, R(2));
        return;
    }
    case 99: {                                               /* v = f(...): the only place a call may write globals */
        int f = R(e->nfn);
        Var *v = pick_lvalue(e);
        char *args = strdup("");
        for (int i = 0; i < FN_NP[f]; i++) {
            Ex a = expr(e, 2 + DEEP);
            args = fmt("%s%s%s", args, i ? ", " : "", a.s);
        }
        if (FN_IMPURE[f]) cur_impure = 1;
        printf("%s = f%d(%s);\n", v->name, f, args);
        return;
    }
    default: {                                               /* early return */
        Ex c = expr(e, 3 + DEEP), x = expr(e, 3 + DEEP);
        printf("if (%s) return (int64)%s;\n", c.s, x.s);
        return;
    }
    }
}

static void function(int idx, int nfn_before) {
    Env e = { .nfn = nfn_before };
    cur_impure = 0;
    int np = 1 + R(8);
    const Ty *rt = &TY[R(8)];
    FN_RET[idx] = rt;
    FN_NP[idx] = np;
    printf("[[export]] %s f%d(", rt->name, idx);
    for (int i = 0; i < np; i++) {
        const Ty *t = &TY[R(8)];
        FN_PT[idx][i] = t;
        snprintf(e.v[e.n].name, sizeof e.v[0].name, "p%d", i);
        e.v[e.n++].t = t;
        printf("%s%s p%d", i ? ", " : "", t->name, i);
    }
    printf(") {\n");
    int nl = R(11);
    int base = e.n;
    printf("    int32 arr[8] = { 0 };\n");
    ND = NS = 0;
    if (FLT) {
        for (int i = 0; i < 4; i++) { printf("    float64 d%d = %s;\n", i, fex(&e, 1 + DEEP)); ND++; }
        for (int i = 0; i < 2; i++) { printf("    float32 s%d = (float32)%s;\n", i, fex(&e, 1)); NS++; }
    }
    for (int i = 0; i < nl; i++) {
        const Ty *t = &TY[R(8)];
        Ex x = expr(&e, 2 + DEEP);
        snprintf(e.v[e.n].name, sizeof e.v[0].name, "l%d", i);
        e.v[e.n].t = t;
        printf("    %s l%d = %s;\n", t->name, i, x.s);
        e.n++;
    }
    int nst = 3 + R(8);
    for (int i = 0; i < nst; i++) stmt(&e, 1, 2);
    /* a result that depends on everything */
    printf("    int64 h = 1469598103;\n");
    for (int i = 0; i < e.n; i++) printf("    h = (h * 31) ^ (int64)%s;\n", e.v[i].name);
    for (int i = 0; i < 8; i += 3) printf("    h = (h * 31) ^ (int64)arr[%d];\n", i);
    if (FLT) {
        for (int i = 0; i < 4; i++) printf("    h = (h * 31) ^ fq(d%d);\n", i);
        for (int i = 0; i < 2; i++) printf("    h = (h * 31) ^ fq(s%d);\n", i);
    }
    (void)base;
    printf("    return (%s)h;\n}\n\n", rt->name);
    FN_IMPURE[idx] = cur_impure;
}

static char *argval(const Ty *t) {
    (void)t;
    int k = R(5);
    if (k == 0) return fmt("%d", R(20));
    if (k == 1) return fmt("-%d", R(20) + 1);
    if (k == 2) return fmt("%lld", (long long)(int64_t)rnd());
    if (k == 3) return fmt("0x%llx", (unsigned long long)rnd());
    static const char *E[] = { "0", "1", "-1", "127", "128", "255", "256", "32767", "32768", "65535", "65536", "2147483647",
                               "2147483648", "4294967295", "4294967296", "9223372036854775807", "-9223372036854775808",
                               "0xFFFFFFFFFFFFFFFF", "-128", "-129", "-32768" };
    return strdup(E[R((int)(sizeof E / sizeof *E))]);
}

int main(int argc, char **argv) {
    uint64_t seed = argc > 1 ? strtoull(argv[1], 0, 10) : 1;
    int nf = argc > 2 ? atoi(argv[2]) : 12;
    DEEP = argc > 3 ? atoi(argv[3]) : 0;
    FLT = argc > 4 ? atoi(argv[4]) : 1;
    if (nf > 60) nf = 60;
    rs = seed * 0x9E3779B97F4A7C15ull + 0x1234567;
    for (int i = 0; i < 10; i++) rnd();
    printf("// generated by tests/gen_czprog.c, seed %llu\n", (unsigned long long)seed);
    if (FLT)
        printf("static int64 fq(float64 x) { return x != x ? 0 : x > 1e15 ? 1000000000000000 : x < -1e15 ? -1000000000000000 : (int64)x; }\n");
    for (int i = 0; i < 4; i++) {
        G[i].t = &TY[R(8)];
        snprintf(G[i].name, sizeof G[i].name, "g%d", i);
        printf("%s g%d = %s;\n", G[i].t->name, i, konst());
    }
    printf("\n");
    for (int i = 0; i < nf; i++) function(i, i);
    for (int i = 0; i < nf; i++) {
        int ncalls = 2 + R(3);
        for (int c = 0; c < ncalls; c++) {
            printf("//! call f%d(", i);
            for (int a = 0; a < FN_NP[i]; a++) printf("%s%s", a ? ", " : "", argval(FN_PT[i][a]));
            printf(") => ?\n");
        }
    }
    return 0;
}
