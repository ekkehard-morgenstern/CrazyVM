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
 * fuzz_aot.c — differential fuzzing of translated code (cvm2asm) against
 * the interpreter (06 §9, "instruction fuzzing").
 *
 *   fuzz_aot gen SEED NFUNCS LEN > fuzz.s     random functions
 *   fuzz_aot run fuzz.s                       compare the tiers
 *   fuzz_aot jit SEED NFUNCS LEN [COUNT]      generate COUNT programs from SEED
 *                                             on and compare the JIT with them
 *
 * `run` needs fuzz.s translated in both profiles and linked into this
 * binary (tests/aot.sh does it). Each function starts from random
 * registers and memory, runs LEN random instructions with random register
 * choices (so every aliasing of operands turns up), and finally stores its
 * state into the data segment. Both tiers must agree on the trap (code,
 * function, offset) and on every byte of the data segment.
 *
 * Results the ISA leaves unspecified are kept out of the comparison:
 * vector registers v0-v7 only ever hold FP values of one known kind
 * (scalar or vector, f32 or f64), and are dumped with NaNs made canonical
 * and unspecified upper bits dropped; v8-v15 only hold exact bit patterns;
 * NaN signs (fsgnj takes its sign from a constant);
 * sp values, data addresses and function references (which differ between
 * the two instances) never reach memory; non-saturating float->int
 * conversions are not generated.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/cvm.h"

#ifdef __linux__
#include <sys/prctl.h>
#endif

/* ── Generator ───────────────────────────────────────────────────────────── */

static uint64_t rs;
static FILE *gout;                        /* where gen() writes */
static uint64_t rnd(void) { rs ^= rs >> 12; rs ^= rs << 25; rs ^= rs >> 27; return rs * 0x2545F4914F6CDD1Dull; }
static unsigned rn(unsigned n) { return (unsigned)(rnd() % n); }
static int chance(unsigned pct) { return rn(100) < pct; }

static const char *const G[] = { "a0", "a1", "a2", "a3", "a4", "a5", "t0", "t1", "t2", "s1", "s2", "s3", "s4", "s5" };
#define NG 14
static const char *g(void) { return G[rn(NG)]; }

enum { K_SD, K_SS, K_VD, K_VS };
static int kind[8];                       /* v0-v7 */
static const char *const LT[] = { "b", "h", "w", "l" };

static uint64_t ival(void) {
    static const uint64_t special[] = { 0, 1, (uint64_t)-1, 2, 0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFull,
                                        0x80000000ull, 0x7FFFFFFFull, 0xFFFFFFFFull, 63, 64, 31, 32 };
    unsigned c = rn(10);
    if (c < 3) return (uint64_t)(int64_t)((int)rn(9) - 4);
    if (c < 5) return special[rn(sizeof special / sizeof special[0])];
    return rnd();
}

/* A source register; sometimes loaded with an edge value first (0, -1,
 * INT64_MIN, 32, ...), so that boundary cases are common. */
static void emit(const char *fmt, ...);
static const char *src(void) {
    static const int64_t edge[] = { 0, 0, 1, -1, INT64_MIN, INT64_MAX, INT32_MIN, INT32_MAX, 0xFFFFFFFF, 32, 63, 64 };
    const char *r = g();
    if (chance(20)) emit("li64 %s, 0x%016" PRIX64, r, (uint64_t)edge[rn(sizeof edge / sizeof *edge)]);
    return r;
}

static double dval(void) {
    double x = (double)(int64_t)(rnd() % 2000001) - 1000000.0;
    return chance(50) ? x / 64.0 : x;
}

static int pend_at[8], npend, pend_lbl[8], lbl, pos;

static void emit(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(gout, "    ");
    vfprintf(gout, fmt, ap);
    fprintf(gout, "\n");
    va_end(ap);
}

/* Between two generated groups (a group may be several instructions that
 * belong together): place the labels forward branches are waiting for. */
static void boundary(void) {
    pos++;
    for (int i = 0; i < npend; i++)
        if (pend_at[i] == pos) {
            fprintf(gout, ".b%d:\n", pend_lbl[i]);
            pend_at[i] = pend_at[--npend];
            pend_lbl[i] = pend_lbl[npend];
            i--;
        }
}

/* an FP-class register of kind k, or -1 */
static int fp_of(int k) {
    int c[8], n = 0;
    for (int i = 0; i < 8; i++) if (kind[i] == k) c[n++] = i;
    return n ? c[rn((unsigned)n)] : -1;
}
static int vi(void) { return 8 + (int)rn(8); }
static int vf(void) { return (int)rn(8); }

static void gen_int(void) {
    static const char *const r3[] = { "add", "sub", "mul", "mulh", "mulhu", "div", "divu", "rem", "remu", "and", "or", "xor",
        "shl", "shr", "sar", "ror", "addw", "subw", "mulw", "mulhw", "mulhuw", "divw", "divuw", "remw", "remuw", "andw", "orw",
        "xorw", "shlw", "shrw", "sarw", "rorw", "seq", "sne", "slt", "sltu", "sle", "sleu", "min", "max", "minu", "maxu",
        "andn", "addt", "subt", "mult" };
    static const char *const ri[] = { "addi", "addiw", "muli", "andi", "ori", "xori", "seqi", "snei", "slti", "sltui", "sgti", "sgtui" };
    static const char *const sh[] = { "shli", "shri", "sari", "rori" };
    static const char *const shw[] = { "shliw", "shriw", "sariw" };
    static const char *const un[] = { "mov", "neg", "not", "sext8", "sext16", "sext32", "zext8", "zext16", "zext32", "clz", "ctz",
        "popcnt", "bswap", "clzw", "ctzw", "popcntw", "bswapw", "bswaph", "brev" };
    switch (rn(10)) {
    case 9: {
        /* an op on edge values, its result stored at once: catches special
         * cases (x / -1, INT_MIN, shift by 63, clz(0), ...) reliably */
        static const int64_t edge[] = { 0, 1, -1, -2, INT64_MIN, INT64_MAX, INT32_MIN, INT32_MAX, 0xFFFFFFFF, 0x80000000, 31, 32, 63, 64 };
        const char *d = g(), *b = g(), *c = g();
        while (c == b) c = g();
        emit("li64 %s, 0x%016" PRIX64, b, (uint64_t)edge[rn(sizeof edge / sizeof *edge)]);
        emit("li64 %s, 0x%016" PRIX64, c, (uint64_t)edge[2 + rn(sizeof edge / sizeof *edge - 2)]);  /* no 0, 1: no div trap */
        if (chance(70)) emit("%s %s, %s, %s", r3[rn(sizeof r3 / sizeof *r3)], d, b, c);
        else emit("%s %s, %s", un[rn(sizeof un / sizeof *un)], d, b);
        emit("st64 [s0 + %u], %s", 8 * rn(64), d);
        break;
    }
    case 0: case 1: case 2: {
        /* ops that may trap (division, addt/subt/mult) end the function: keep them rarer */
        const char *o = r3[rn(sizeof r3 / sizeof *r3)];
        while ((strstr(o, "div") || strstr(o, "rem") || !strcmp(o, "addt") || !strcmp(o, "subt") || !strcmp(o, "mult")) && chance(75))
            o = r3[rn(sizeof r3 / sizeof *r3)];
        const char *b = src(), *c = src();
        emit("%s %s, %s, %s", o, g(), b, c);
        break;
    }
    case 3: { const char *b = src(); emit("%s %s, %s, %d", ri[rn(sizeof ri / sizeof *ri)], g(), b, (int)(int16_t)rnd()); break; }
    case 4: if (chance(50)) emit("%s %s, %s, %u", sh[rn(4)], g(), g(), rn(64)); else emit("%s %s, %s, %u", shw[rn(3)], g(), g(), rn(32)); break;
    case 5: { const char *b = src(); emit("%s %s, %s", un[rn(sizeof un / sizeof *un)], g(), b); break; }
    case 6: emit("%s %s, %s, %s, %s", chance(33) ? "csel" : chance(50) ? "madd" : "msub", g(), g(), g(), g()); break;
    case 7:
        switch (rn(3)) {
        case 0: emit("li %s, %d", g(), (int)(rnd() % 1048576) - 524288); break;
        case 1: emit("li32 %s, %d", g(), (int32_t)rnd()); break;
        default: emit("li64 %s, 0x%016" PRIX64, g(), ival()); break;
        }
        break;
    default: emit("leax %s, [%s + %s<<%u %+d]", g(), g(), g(), rn(4), (int)rn(1024) - 512); break;
    }
}

static void gen_mem(void) {
    static const char *const ld[] = { "ld8u", "ld8s", "ld16u", "ld16s", "ld32u", "ld32s", "ld64" };
    static const char *const ldx[] = { "ldx8u", "ldx8s", "ldx16u", "ldx16s", "ldx32u", "ldx32s", "ldx64" };
    static const char *const st[] = { "st8", "st16", "st32", "st64" };
    static const char *const stx[] = { "stx8", "stx16", "stx32", "stx64" };
    const char *ix;
    switch (rn(10)) {
    case 0: case 1: emit("%s %s, [s0 + %u]", ld[rn(7)], g(), rn(505)); break;
    case 2: case 3: emit("%s [s0 + %u], %s", st[rn(4)], rn(505), g()); break;
    case 4: emit("%s %s, [sp + %u]", ld[rn(7)], g(), rn(57)); break;
    case 5: emit("%s [sp + %u], %s", st[rn(4)], rn(57), g()); break;
    case 6:
        ix = g();
        emit("andi %s, %s, 0x78", ix, g());
        if (chance(50)) emit("%s %s, [s0 + %s<<%u + %u]", ldx[rn(7)], g(), ix, rn(2), rn(16));
        else emit("%s [s0 + %s<<%u + %u], %s", stx[rn(4)], ix, rn(2), rn(16), g());
        break;
    case 7: {
        const char *a = g(), *c = g();
        while (c == a) c = g();
        if (chance(50)) emit("ldp %s, %s, [s0 + %u]", a, c, rn(60) * 8);
        else emit("stp [s0 + %u], %s, %s", rn(60) * 8, g(), g());
        break;
    }
    case 8: {   /* atomics on an aligned (rarely misaligned) address */
        static const char *const at[] = { "ald", "ast", "axchg", "acas", "aadd", "aand", "aor", "axor" };
        static const char *const ord[] = { "", ".rlx", ".acq", ".rel", ".sc" };
        unsigned sz = rn(4), op = rn(8);
        const char *b = g();
        emit("addi %s, s0, %u", b, rn(64) * 8 + (chance(5) ? 1 : 0));
        const char *o = ord[rn(5)];
        if (op == 1 && (!strcmp(o, ".acq"))) o = "";
        if (op == 0 && (!strcmp(o, ".rel"))) o = "";
        const char *v = g(), *a = g();          /* the value: not the address */
        while (v == b) v = g();
        if (op == 3) while (a == b) a = g(); /* acas compares rA with memory */
        if (op == 0) emit("ald.%s%s %s, [%s]", LT[sz], o, a, b);
        else if (op == 1) emit("ast.%s%s [%s], %s", LT[sz], o, b, v);
        else emit("%s.%s%s %s, [%s], %s", at[op], LT[sz], o, a, b, v);
        emit("li %s, 0", b);              /* addresses differ between instances */
        break;
    }
    default:
        if (chance(50)) emit("vld v%d, [s0 + %u]", vi(), rn(497));
        else emit("vst [s0 + %u], v%d", rn(497), vi());
        break;
    }
}

/* Destination for a result of kind k. While a forward branch is pending,
 * a register's kind may not change (it would depend on the path taken). */
static int pick(int k) { return npend ? fp_of(k) : vf(); }
#define DEST(K) if ((d = pick(K)) < 0) break

static void gen_fp(void) {
    int k = rn(2) ? K_SD : K_SS, d, b = fp_of(k), c = fp_of(k), e = fp_of(k);
    int ok = k == K_SD ? K_SS : K_SD;
    const char *s = k == K_SD ? "d" : "s";
    static const char *const bin[] = { "fadd", "fsub", "fmul", "fdiv", "fmin", "fmax", "fsgnj" };
    unsigned op;
    static const char *const un[] = { "fsqrt", "fneg", "fabs", "fmov", "fround.%s.near", "fround.%s.floor", "fround.%s.ceil", "fround.%s.trunc" };
    switch (rn(10)) {
    case 0: case 1:
        if (b < 0 || c < 0) break;
        DEST(k);
        if ((op = rn(7)) == 6) {   /* the sign of a NaN is unspecified: take the sign from a constant */
            emit("fli.%s v%d, %.17g", s, d, dval());
            c = d;
        }
        emit("%s.%s v%d, v%d, v%d", bin[op], s, d, b, c); kind[d] = k; break;
    case 2: {
        if (b < 0) break;
        unsigned u = rn(8);
        char m[32];
        if (u >= 4) snprintf(m, sizeof m, un[u], s); else snprintf(m, sizeof m, "%s.%s", un[u], s);
        DEST(k); emit("%s v%d, v%d", m, d, b); kind[d] = k; break;
    }
    case 3: if (b < 0 || c < 0 || e < 0) break; DEST(k); emit("fmadd.%s v%d, v%d, v%d, v%d", s, d, b, c, e); kind[d] = k; break;
    case 4: if (b < 0 || c < 0) break; emit("%s.%s %s, v%d, v%d", rn(3) == 0 ? "feq" : rn(2) ? "flt" : "fle", s, g(), b, c); break;
    case 5: {
        static const char *const src[] = { "l", "lu", "w", "wu" };
        DEST(k); emit("cvt.%s.%s v%d, %s", s, src[rn(4)], d, g()); kind[d] = k; break;
    }
    case 6:
        if (b < 0) break;
        if (chance(50)) { static const char *const dst[] = { "l", "lu", "w", "wu" }; emit("cvts.%s.%s %s, v%d", dst[rn(4)], s, g(), b); }
        else { DEST(ok); emit("cvt.%s.%s v%d, v%d", k == K_SD ? "s" : "d", s, d, b); kind[d] = ok; }
        break;
    case 7: DEST(k); emit("fmvf.%s v%d, %s", s, d, g()); kind[d] = k; break;
    case 8: DEST(k); emit("fli.%s v%d, %.17g", s, d, dval()); kind[d] = k; break;
    default:
        if (chance(50)) { DEST(k); emit("fld.%s v%d, [s0 + %u]", s, d, rn(505)); kind[d] = k; }
        else emit("fst.%s [s0 + %u], v%d", s, rn(505), vi());
        break;
    }
}

static void gen_vfp(void) {
    int k = rn(2) ? K_VD : K_VS, d, b = fp_of(k), c = fp_of(k), e = fp_of(k);
    int sk = k == K_VD ? K_SD : K_SS;
    const char *s = k == K_VD ? "d" : "s";
    static const char *const bin[] = { "vadd", "vsub", "vmul", "vdiv", "vmin", "vmax" };
    switch (rn(7)) {
    case 0: case 1: if (b < 0 || c < 0) break; DEST(k); emit("%s.%s v%d, v%d, v%d", bin[rn(6)], s, d, b, c); kind[d] = k; break;
    case 2: if (b < 0) break; DEST(k); emit("%s.%s v%d, v%d", rn(3) == 0 ? "vsqrt" : rn(2) ? "vneg" : "vabs", s, d, b); kind[d] = k; break;
    case 3: if (b < 0 || c < 0 || e < 0) break; DEST(k); emit("vfma.%s v%d, v%d, v%d, v%d", s, d, b, c, e); kind[d] = k; break;
    case 4: if (b < 0 || c < 0) break; emit("%s.%s v%d, v%d, v%d", chance(50) ? "vcmpeq" : "vcmplt", s, vi(), b, c); break;
    case 5:
        if (chance(50)) { DEST(k); emit("vcvt.itof.%s v%d, v%d", k == K_VD ? "l" : "w", d, vi()); kind[d] = k; }
        else if (b >= 0) emit("vcvt.ftois.%s v%d, v%d", s, vi(), b);
        break;
    default:
        if (b < 0) break;
        DEST(sk);
        emit("vreduce.%s.%s v%d, v%d", rn(3) == 0 ? "add" : rn(2) ? "min" : "max", s, d, b);
        kind[d] = sk;
        break;
    }
}

static void gen_vint(void) {
    unsigned lt = rn(4);
    int a = vi(), b = vi(), c = vi();
    switch (rn(14)) {
    case 0: case 1: emit("%s.%s v%d, v%d, v%d", rn(2) ? "vadd" : "vsub", LT[lt], a, b, c); break;
    case 2: emit("vmul.%s v%d, v%d, v%d", LT[1 + rn(2)], a, b, c); break;
    case 3: { static const char *const o[] = { "vand", "vor", "vxor", "vandn", "vperm" }; emit("%s v%d, v%d, v%d", o[rn(5)], a, b, c); break; }
    case 4: { static const char *const o[] = { "vmin", "vmax", "vminu", "vmaxu" }; emit("%s.%s v%d, v%d, v%d", o[rn(4)], LT[rn(3)], a, b, c); break; }
    case 5: { static const char *const o[] = { "vcmpeq", "vcmplt", "vcmpltu" }; emit("%s.%s v%d, v%d, v%d", o[rn(3)], LT[lt], a, b, c); break; }
    case 6: {
        static const char *const o[] = { "vshli", "vshri", "vsari" };
        unsigned l = 1 + rn(3);
        emit("%s.%s v%d, v%d, %u", o[rn(3)], LT[l], a, b, rn(8u << l));
        break;
    }
    case 7: emit("%s.%s v%d, v%d", rn(2) ? "vneg" : "vabs", LT[lt], a, b); break;
    case 8: emit("vsplat.%s v%d, %s", LT[lt], a, g()); break;
    case 9: emit("vextract.%s %s, v%d, %u", LT[lt], g(), b, rn(16u >> lt)); break;
    case 10: emit("vinsert.%s v%d, %s, %u", LT[lt], a, g(), rn(16u >> lt)); break;
    case 11: emit("vsel v%d, v%d, v%d, v%d", a, b, c, vi()); break;
    case 12: {
        static const char *const o[] = { "vzip.lo", "vzip.hi", "vunzip.even", "vunzip.odd" };
        if (chance(50)) emit("%s.%s v%d, v%d, v%d", o[rn(4)], LT[lt], a, b, c);
        else emit("vmovmsk.%s %s, v%d", LT[lt], g(), b);
        break;
    }
    default:
        if (chance(50)) emit("vreduce.%s.%s %s, v%d", rn(4) == 0 ? "add" : rn(3) == 0 ? "min" : rn(2) ? "max" : "minu", LT[lt], g(), b);
        else if (chance(50)) emit("vmov v%d, v%d", a, b);
        else emit("vli v%d, 0x%016" PRIX64 "%016" PRIX64, a, rnd(), rnd());
        break;
    }
}

static void gen_branch(void) {
    static const char *const b2[] = { "beq", "bne", "blt", "bge", "bltu", "bgeu" };
    static const char *const bi[] = { "beqi", "bnei", "blti", "blei", "bgti", "bgei" };
    if (npend == 8) return;
    int l = lbl++;
    switch (rn(4)) {
    case 0: emit("%s %s, %s, .b%d", b2[rn(6)], g(), g(), l); break;
    case 1: emit("%s %s, %d, .b%d", bi[rn(6)], g(), (int)rn(9) - 4, l); break;
    case 2: emit("%s %s, %u, .b%d", rn(2) ? "bltui" : "bgeui", g(), rn(256), l); break;
    default: emit("%s %s, %u, .b%d", rn(2) ? "bbs" : "bbc", g(), rn(64), l); break;
    }
    pend_lbl[npend] = l;
    pend_at[npend++] = pos + 1 + (int)rn(6);
}

static void gen_func(int fi, int len) {
    fprintf(gout, "\n.func f%d export\n", fi);
    pos = 0;
    npend = 0;
    emit("enter 64, {s0, s1, s2, s3, s4, s5}");
    emit("lga s0, work");
    for (int i = 0; i < NG; i++) emit("li64 %s, 0x%016" PRIX64, G[i], ival());
    for (int i = 0; i < 8; i++) emit("st64 [sp + %d], %s", 8 * i, g());
    for (int i = 0; i < 8; i++) {
        kind[i] = (int)rn(4);
        if (kind[i] == K_SD) emit("fli.d v%d, %.17g", i, dval());
        else if (kind[i] == K_SS) emit("fli.s v%d, %.9g", i, (double)(float)dval());
        else if (kind[i] == K_VD) {
            double x[2] = { dval(), dval() };
            uint64_t u[2];
            memcpy(u, x, 16);
            emit("vli v%d, 0x%016" PRIX64 "%016" PRIX64, i, u[1], u[0]);
        } else {
            float x[4] = { (float)dval(), (float)dval(), (float)dval(), (float)dval() };
            uint64_t u[2];
            memcpy(u, x, 16);
            emit("vli v%d, 0x%016" PRIX64 "%016" PRIX64, i, u[1], u[0]);
        }
    }
    for (int i = 8; i < 16; i++) emit("vli v%d, 0x%016" PRIX64 "%016" PRIX64, i, rnd(), rnd());

    for (int n = 0; n < len; n++) {
        unsigned c = rn(100);
        boundary();
        if (c < 34) gen_int();
        else if (c < 52) gen_mem();
        else if (c < 64) gen_fp();
        else if (c < 72) gen_vfp();
        else if (c < 86) gen_vint();
        else if (c < 94) gen_branch();
        else if (c < 96) emit("call helper");
        else if (c < 98) { emit("lfn t1, helper"); emit("callr t1"); }   /* helper overwrites t1 */
        else emit("poll");
    }
    while (npend) { emit("nop"); boundary(); }

    /* dump: GPRs, exact vectors, FP vectors made comparable, the stack */
    for (int i = 0; i < NG; i++) emit("st64 [s0 + %d], %s", 512 + 8 * i, G[i]);
    for (int i = 8; i < 16; i++) emit("vst [s0 + %d], v%d", 640 + 16 * (i - 8), i);
    for (int i = 0; i < 8; i++) {
        int off = 768 + 16 * i;
        switch (kind[i]) {
        case K_SD:
            emit("fmvg.d t0, v%d", i); emit("feq.d t1, v%d, v%d", i, i); emit("li64 t2, 0x7FF8000000000000");
            emit("csel t0, t1, t0, t2"); emit("st64 [s0 + %d], t0", off); break;
        case K_SS:
            emit("fmvg.s t0, v%d", i); emit("feq.s t1, v%d, v%d", i, i); emit("li32 t2, 0x7FC00000");
            emit("csel t0, t1, t0, t2"); emit("st64 [s0 + %d], t0", off); break;
        default: {
            const char *s = kind[i] == K_VD ? "d" : "s";
            emit("vcmpeq.%s v15, v%d, v%d", s, i, i);
            emit("vli v14, %s", kind[i] == K_VD ? "0x7FF80000000000007FF8000000000000" : "0x7FC000007FC000007FC000007FC00000");
            emit("vsel v%d, v%d, v14, v15", i, i);
            emit("vst [s0 + %d], v%d", off, i);
        }
        }
    }
    for (int i = 0; i < 8; i++) { emit("ld64 t0, [sp + %d]", 8 * i); emit("st64 [s0 + %d], t0", 896 + 8 * i); }
    emit("ret");
    fprintf(gout, ".endfunc\n");
}

static int gen(FILE *out, uint64_t seed, int nfuncs, int len) {
    gout = out;
    rs = seed * 0x9E3779B97F4A7C15ull + 1;
    fprintf(gout, "; generated by fuzz_aot gen %" PRIu64 " %d %d\n.module fuzz\n", seed, nfuncs, len);
    fprintf(gout, "\n.func helper\n    add a0, a0, a1\n    xor a1, a0, a2\n    mul t0, a3, a4\n    sub a2, t0, a5\n"
           "    shri t1, a0, 7\n    or a3, t1, t2\n    ret\n.endfunc\n");
    for (int i = 0; i < nfuncs; i++) gen_func(i, len);
    fprintf(gout, "\n.data\n.align 16\nwork:\n");
    for (int i = 0; i < 64; i++) fprintf(gout, "    .quad 0x%016" PRIX64 "\n", rnd());
    fprintf(gout, "    .zero 512\n");
    return 0;
}

/* ── Runner ──────────────────────────────────────────────────────────────── */

static char *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (b) b[n] = 0;
    *len = (size_t)n;
    return b;
}

static int open_tier(const char *src, size_t len, const char *path, int profile, int aot,
                     cvm_program **pp, cvm_instance **ip, cvm_thread **tp) {
    cvm_module m;
    cvm_asm_opts ao = { 0 };
    ao.filename = path;
    if (cvm_assemble(src, len, &ao, &m)) return -1;
    m.profile = (uint8_t)profile;
    cvm_error err;
    if (cvm_load_module(&m, pp, &err) != CVM_OK) { fprintf(stderr, "fuzz_aot: %s\n", err.msg); return -1; }
    cvm_linker *lk = cvm_linker_new();
    cvm_config cfg = { 0 };
    cfg.aot = aot;
    cvm_status st = cvm_instantiate(*pp, lk, &cfg, ip, &err);
    cvm_linker_free(lk);
    if (st != CVM_OK) { fprintf(stderr, "fuzz_aot: %s\n", err.msg); return -1; }
    *tp = cvm_thread_new(*ip, NULL);
    return *tp ? 0 : -1;
}

static int run(const char *path, int tier, int quiet) {
    size_t len;
    char *src = read_all(path, &len);
    if (!src) { fprintf(stderr, "fuzz_aot: cannot read %s\n", path); return 2; }
    int bad = 0, calls = 0, traps = 0;
    for (int profile = 0; profile < 2; profile++) {
        cvm_program *p[2];
        cvm_instance *in[2];
        cvm_thread *t[2];
        if (open_tier(src, len, path, profile, CVM_AOT_OFF, &p[0], &in[0], &t[0]) ||
            open_tier(src, len, path, profile, tier, &p[1], &in[1], &t[1])) { free(src); return 2; }
        uint8_t *mem[2];
        for (int k = 0; k < 2; k++) cvm_lookup_sym(in[k], "work", CVM_LOOKUP_ANY, (void **)&mem[k], NULL);
        const cvm_module *m = cvm_program_module(p[0]);
        for (uint32_t f = 0; f < m->nfuncs && bad < 5; f++) {
            if (!m->funcs[f].name || m->funcs[f].name[0] != 'f') continue;
            cvm_error e[2];
            cvm_status st[2];
            if (getenv("FUZZ_TRACE")) fprintf(stderr, "[%s] %s\n", profile ? "sandbox" : "native", m->funcs[f].name);
            for (int k = 0; k < 2; k++) st[k] = cvm_call(t[k], f, NULL, 0, NULL, 0, &e[k]);
            calls++;
            const char *pn = profile ? "sandbox" : "native";
            if (st[0] != st[1] || (st[0] == CVM_TRAPPED && (e[0].trap.code != e[1].trap.code || e[0].trap.func != e[1].trap.func
                                                         || e[0].trap.offset != e[1].trap.offset || e[0].trap.user != e[1].trap.user))) {
                fprintf(stderr, "%s [%s] %s: interpreter: %s / translated: %s\n", path, pn, m->funcs[f].name,
                        st[0] == CVM_TRAPPED ? e[0].msg : "returned", st[1] == CVM_TRAPPED ? e[1].msg : "returned");
                bad++;
                continue;
            }
            if (st[0] == CVM_TRAPPED) traps++;
            for (int off = 0; off < 1024; off += 8) {
                uint64_t x, y;
                memcpy(&x, mem[0] + off, 8);
                memcpy(&y, mem[1] + off, 8);
                if (x == y) continue;
                const char *what = off < 512 ? "work" : off < 640 ? "gpr" : off < 768 ? "v8-15" : off < 896 ? "v0-7" : "stack";
                fprintf(stderr, "%s [%s] %s: %s byte %d: interpreter %016" PRIX64 ", translated %016" PRIX64 "%s\n",
                        path, pn, m->funcs[f].name, what, off, x, y, st[0] == CVM_TRAPPED ? " (after a trap)" : "");
                if (off >= 512 && off < 640) fprintf(stderr, "    register %s\n", G[(off - 512) / 8]);
                bad++;
                memcpy(mem[1], mem[0], 1024);    /* resynchronize, keep going */
                break;
            }
        }
        for (int k = 0; k < 2; k++) { cvm_thread_free(t[k]); cvm_instance_free(in[k]); cvm_program_free(p[k]); }
    }
    free(src);
    if (!quiet || bad) printf("fuzz_aot: %s: %d call(s), %d trap(s), %d mismatch(es)\n", path, calls, traps, bad);
    return bad ? 1 : 0;
}

int main(int argc, char **argv) {
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0);            /* a crashing tier must not leave a core dump */
#endif
    if (argc == 5 && !strcmp(argv[1], "gen")) return gen(stdout, strtoull(argv[2], NULL, 0), atoi(argv[3]), atoi(argv[4]));
    if (argc == 3 && !strcmp(argv[1], "run")) return run(argv[2], CVM_AOT_REQUIRE, 0);
    if ((argc == 5 || argc == 6) && !strcmp(argv[1], "jit")) {
        /* the JIT needs no linking: generate into $TMPDIR and compare at once */
        uint64_t seed = strtoull(argv[2], NULL, 0);
        int count = argc == 6 ? atoi(argv[5]) : 1, bad = 0;
        const char *dir = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
        for (int i = 0; i < count; i++, seed++) {
            char path[512];
            snprintf(path, sizeof path, "%s/fuzz_jit_%" PRIu64 ".s", dir, seed);
            FILE *f = fopen(path, "w");
            if (!f) { fprintf(stderr, "fuzz_aot: cannot write %s\n", path); return 2; }
            gen(f, seed, atoi(argv[3]), atoi(argv[4]));
            if (fclose(f) != 0) { fprintf(stderr, "fuzz_aot: cannot write %s\n", path); return 2; }
            int rc = run(path, CVM_AOT_JIT, 1);
            if (rc == 0) remove(path);                 /* keep failing programs */
            else bad++;
        }
        printf("fuzz_aot: %d JIT program(s), %d with mismatches\n", count, bad);
        return bad ? 1 : 0;
    }
    fprintf(stderr, "usage: fuzz_aot gen SEED NFUNCS LEN > fuzz.s | fuzz_aot run fuzz.s | fuzz_aot jit SEED NFUNCS LEN [COUNT]\n");
    return 2;
}
