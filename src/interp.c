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
 * interp.c — the tier-0 interpreter: runs verified CODE in place
 * (06-implementation-guide.md §2), native and sandbox profiles.
 *
 * Every handler is written once, in interp_ops.h, and compiled in one of
 * two dispatch modes:
 *
 *   tail-call threading  each opcode is a function that ends in a
 *                        guaranteed tail call to the next handler
 *                        (clang: __attribute__((musttail))), so the hot
 *                        state (t, pc, r, w) stays in argument registers
 *                        and every handler has its own indirect jump;
 *   switch               one loop with a switch, for compilers without
 *                        musttail (GCC < 15), or with -DCVM_INTERP_SWITCH.
 *
 * A trap is a plain `return 1` in both modes: traps are abortive, so the
 * whole chain unwinds to cvm_invoke().
 *
 * The interpreter trusts the verifier (cvm_instance_new always verifies):
 * sp is never a destination, branch targets are instruction starts, frame
 * state is consistent, indices are in range.
 *
 * Where the ISA leaves a result unspecified, the interpreter always takes
 * the DETERMINISTIC choice (01 §9): scalar FP ops zero the upper vector
 * bits, arithmetic NaN results are the canonical quiet NaN
 * (0x7FF8000000000000 / 0x7FC00000), and float->int conversions saturate.
 * That makes it the reference for differential testing of other tiers.
 */
#define _POSIX_C_SOURCE 200809L   /* sigjmp_buf (runtime_internal.h) */
#include <math.h>
#include <string.h>

#include "cvm/opcodes.h"
#include "runtime_internal.h"

#if defined(__has_attribute) && !defined(CVM_INTERP_SWITCH)
#  if __has_attribute(musttail)
#    define CVM_INTERP_TAILCALL 1
#  endif
#endif

__extension__ typedef __int128 cvm_i128;
__extension__ typedef unsigned __int128 cvm_u128;

/* ── Memory: host pointers (each profile's HA() makes them from VM addresses) */

static inline uint64_t ld8(const void *p)  { uint8_t x;  memcpy(&x, p, 1); return x; }
static inline uint64_t ld16(const void *p) { uint16_t x; memcpy(&x, p, 2); return x; }
static inline uint64_t ld32(const void *p) { uint32_t x; memcpy(&x, p, 4); return x; }
static inline uint64_t ld64(const void *p) { uint64_t x; memcpy(&x, p, 8); return x; }
static inline void st8(void *p, uint64_t v)  { uint8_t x = (uint8_t)v;   memcpy(p, &x, 1); }
static inline void st16(void *p, uint64_t v) { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); }
static inline void st32(void *p, uint64_t v) { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); }
static inline void st64(void *p, uint64_t v) { memcpy(p, &v, 8); }

/* Read one byte per page of [p, p+n): faults exactly when an access to the
 * range would. Used where the C library may skip the access (memmove onto
 * itself), so that MCOPY faults the same way in every tier. */
static void probe(const void *p, uint64_t n) {
    const volatile uint8_t *b = p;
    for (uint64_t i = 0; i < n; i += 4096) (void)b[i];
    (void)b[n - 1];
}

static inline uint64_t sx8(uint64_t x)  { return (uint64_t)(int64_t)(int8_t)x; }
static inline uint64_t sx16(uint64_t x) { return (uint64_t)(int64_t)(int16_t)x; }
static inline uint64_t sx32(uint64_t x) { return (uint64_t)(int64_t)(int32_t)x; }

/* Effective address of format X: rB + (rC << s) + sx(disp10). */
#define EA_X(r, w) ((r)[cvm_fb(w)] + ((r)[cvm_fc(w)] << cvm_x_scale(w)) + (uint64_t)(int64_t)cvm_x_disp(w))

/* ── Integer helpers ─────────────────────────────────────────────────────── */

static inline uint64_t ror64(uint64_t x, unsigned n) { n &= 63; return n ? (x >> n) | (x << (64 - n)) : x; }
static inline uint32_t ror32(uint32_t x, unsigned n) { n &= 31; return n ? (x >> n) | (x << (32 - n)) : x; }

static uint64_t bitop(unsigned sub, uint64_t x) {
    uint32_t lo = (uint32_t)x;
    switch (sub) {
    case 0: return x ? (uint64_t)__builtin_clzll(x) : 64;
    case 1: return x ? (uint64_t)__builtin_ctzll(x) : 64;
    case 2: return (uint64_t)__builtin_popcountll(x);
    case 3: return __builtin_bswap64(x);
    case 4: return lo ? (uint64_t)__builtin_clz(lo) : 32;
    case 5: return lo ? (uint64_t)__builtin_ctz(lo) : 32;
    case 6: return (uint64_t)__builtin_popcount(lo);
    case 7: return __builtin_bswap32(lo);
    case 8: return __builtin_bswap16((uint16_t)x);
    default: {   /* 9: brev */
        x = ((x >> 1) & 0x5555555555555555ull) | ((x & 0x5555555555555555ull) << 1);
        x = ((x >> 2) & 0x3333333333333333ull) | ((x & 0x3333333333333333ull) << 2);
        x = ((x >> 4) & 0x0F0F0F0F0F0F0F0Full) | ((x & 0x0F0F0F0F0F0F0F0Full) << 4);
        return __builtin_bswap64(x);
    }
    }
}

static uint64_t ext(unsigned sub, uint64_t x) {
    switch (sub) {
    case 0: return sx8(x);
    case 1: return sx16(x);
    case 2: return sx32(x);
    case 3: return x & 0xFF;
    case 4: return x & 0xFFFF;
    default: return x & 0xFFFFFFFF;
    }
}

/* ── Scalar floating point ───────────────────────────────────────────────── */

#define CANON_D 0x7FF8000000000000ull
#define CANON_S 0x7FC00000u

static inline uint64_t dbits(double x) { uint64_t b; memcpy(&b, &x, 8); return b; }
static inline uint32_t sbits(float x)  { uint32_t b; memcpy(&b, &x, 4); return b; }
static inline double bitsd(uint64_t b) { double x; memcpy(&x, &b, 8); return x; }
static inline float bitss(uint32_t b)  { float x; memcpy(&x, &b, 4); return x; }

/* results of arithmetic: canonical NaN; scalar writes zero the upper bits */
static inline uint64_t cd(double x) { return x != x ? CANON_D : dbits(x); }
static inline uint32_t cs(float x)  { return x != x ? CANON_S : sbits(x); }
static inline void set_d(cvm_v128 *v, uint64_t bits) { v->l[0] = bits; v->l[1] = 0; }
static inline void set_s(cvm_v128 *v, uint32_t bits) { v->l[0] = bits; v->l[1] = 0; }

/* IEEE 754-2019 minimum / maximum: NaN-propagating, -0 < +0 */
static inline double fmin_d(double a, double b) {
    if (a != a || b != b) return bitsd(CANON_D);
    if (a == b) return signbit(a) ? a : b;
    return a < b ? a : b;
}
static inline double fmax_d(double a, double b) {
    if (a != a || b != b) return bitsd(CANON_D);
    if (a == b) return signbit(a) ? b : a;
    return a > b ? a : b;
}
static inline float fmin_s(float a, float b) {
    if (a != a || b != b) return bitss(CANON_S);
    if (a == b) return signbit(a) ? a : b;
    return a < b ? a : b;
}
static inline float fmax_s(float a, float b) {
    if (a != a || b != b) return bitss(CANON_S);
    if (a == b) return signbit(a) ? b : a;
    return a > b ? a : b;
}

static inline double round_d(unsigned mode, double x) {
    switch (mode) { case 0: return nearbyint(x); case 1: return floor(x); case 2: return ceil(x); default: return trunc(x); }
}
static inline float round_s(unsigned mode, float x) {
    switch (mode) { case 0: return nearbyintf(x); case 1: return floorf(x); case 2: return ceilf(x); default: return truncf(x); }
}

/* Saturating float -> int (NaN -> 0). The interpreter uses these for the
 * non-saturating forms too, where the ISA allows any value. */
static int64_t f2i64(double x) {
    if (x != x) return 0;
    if (x >= 9223372036854775808.0) return INT64_MAX;
    if (x < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)x;
}
static uint64_t f2u64(double x) {
    if (x != x || x < 0) return 0;
    if (x >= 18446744073709551616.0) return UINT64_MAX;
    return (uint64_t)x;
}
static int32_t f2i32(double x) {
    if (x != x) return 0;
    if (x >= 2147483648.0) return INT32_MAX;
    if (x < -2147483648.0) return INT32_MIN;
    return (int32_t)x;
}
static uint32_t f2u32(double x) {
    if (x != x || x < 0) return 0;
    if (x >= 4294967296.0) return UINT32_MAX;
    return (uint32_t)x;
}

/* CVT (02 §5.3): sub-op in imm12 bits 0-4. */
static void cvt(cvm_thread *t, uint32_t w) {
    unsigned sub = cvm_uimm12(w) & 0x1F;
    unsigned a = cvm_fa(w), b = cvm_fb(w);
    uint64_t rb = t->r[b];
    double d = t->v[b].d[0];
    double sd = (double)t->v[b].s[0];   /* exact */
    switch (sub) {
    case 0:  set_d(&t->v[a], cd((double)(int64_t)rb)); break;
    case 1:  set_d(&t->v[a], cd((double)rb)); break;
    case 2:  set_d(&t->v[a], cd((double)(int32_t)rb)); break;
    case 3:  set_d(&t->v[a], cd((double)(uint32_t)rb)); break;
    case 4:  set_s(&t->v[a], cs((float)(int64_t)rb)); break;
    case 5:  set_s(&t->v[a], cs((float)rb)); break;
    case 6:  set_s(&t->v[a], cs((float)(int32_t)rb)); break;
    case 7:  set_s(&t->v[a], cs((float)(uint32_t)rb)); break;
    case 8:  t->r[a] = (uint64_t)f2i64(d); break;
    case 9:  t->r[a] = f2u64(d); break;
    case 10: t->r[a] = (uint32_t)f2i32(d); break;
    case 11: t->r[a] = f2u32(d); break;
    case 12: t->r[a] = (uint64_t)f2i64(sd); break;
    case 13: t->r[a] = f2u64(sd); break;
    case 14: t->r[a] = (uint32_t)f2i32(sd); break;
    case 15: t->r[a] = f2u32(sd); break;
    case 16: set_d(&t->v[a], cd(sd)); break;
    default: set_s(&t->v[a], cs((float)d)); break;   /* 17 */
    }
}

/* ── Vectors (portable lane loops; tier 0 is not about vector speed) ─────── */

enum { LT_B, LT_H, LT_W, LT_L, LT_S, LT_D };
static const unsigned nlanes[6] = { 16, 8, 4, 2, 4, 2 };

static inline uint64_t lget(const cvm_v128 *v, unsigned lt, unsigned i) {
    switch (lt) { case LT_B: return v->b[i]; case LT_H: return v->h[i]; case LT_W: case LT_S: return v->w[i]; default: return v->l[i]; }
}
static inline int64_t lgets(const cvm_v128 *v, unsigned lt, unsigned i) {
    switch (lt) { case LT_B: return v->sb[i]; case LT_H: return v->sh[i]; case LT_W: case LT_S: return v->sw[i]; default: return v->sl[i]; }
}
static inline void lset(cvm_v128 *v, unsigned lt, unsigned i, uint64_t x) {
    switch (lt) {
    case LT_B: v->b[i] = (uint8_t)x; break;
    case LT_H: v->h[i] = (uint16_t)x; break;
    case LT_W: case LT_S: v->w[i] = (uint32_t)x; break;
    default: v->l[i] = x; break;
    }
}
static inline uint64_t lmask(unsigned lt) {
    return lt == LT_B ? 0xFF : lt == LT_H ? 0xFFFF : (lt == LT_W || lt == LT_S) ? 0xFFFFFFFFu : UINT64_MAX;
}

/* Row C lane-wise binary ops, by opcode. */
static void vbin(cvm_thread *t, uint32_t w) {
    unsigned op = cvm_op(w), lt = (w >> 20) & 7;
    const cvm_v128 x = t->v[cvm_fb(w)], y = t->v[cvm_fc(w)];
    cvm_v128 o;
    if (lt == LT_S || lt == LT_D) {
        for (unsigned i = 0; i < nlanes[lt]; i++) {
            if (lt == LT_S) {
                float a = x.s[i], b = y.s[i];
                uint32_t z;
                switch (op) {
                case CVM_OP_VADD:   z = cs(a + b); break;
                case CVM_OP_VSUB:   z = cs(a - b); break;
                case CVM_OP_VMUL:   z = cs(a * b); break;
                case CVM_OP_VDIV:   z = cs(a / b); break;
                case CVM_OP_VMIN:   z = sbits(fmin_s(a, b)); break;
                case CVM_OP_VMAX:   z = sbits(fmax_s(a, b)); break;
                case CVM_OP_VCMPEQ: z = a == b ? UINT32_MAX : 0; break;
                default:            z = a < b ? UINT32_MAX : 0; break;   /* VCMPLT */
                }
                o.w[i] = z;
            } else {
                double a = x.d[i], b = y.d[i];
                uint64_t z;
                switch (op) {
                case CVM_OP_VADD:   z = cd(a + b); break;
                case CVM_OP_VSUB:   z = cd(a - b); break;
                case CVM_OP_VMUL:   z = cd(a * b); break;
                case CVM_OP_VDIV:   z = cd(a / b); break;
                case CVM_OP_VMIN:   z = dbits(fmin_d(a, b)); break;
                case CVM_OP_VMAX:   z = dbits(fmax_d(a, b)); break;
                case CVM_OP_VCMPEQ: z = a == b ? UINT64_MAX : 0; break;
                default:            z = a < b ? UINT64_MAX : 0; break;
                }
                o.l[i] = z;
            }
        }
    } else {
        for (unsigned i = 0; i < nlanes[lt]; i++) {
            uint64_t a = lget(&x, lt, i), b = lget(&y, lt, i);
            int64_t sa = lgets(&x, lt, i), sb = lgets(&y, lt, i);
            uint64_t z;
            switch (op) {
            case CVM_OP_VADD:    z = a + b; break;
            case CVM_OP_VSUB:    z = a - b; break;
            case CVM_OP_VMUL:    z = a * b; break;
            case CVM_OP_VMIN:    z = (uint64_t)(sa < sb ? sa : sb); break;
            case CVM_OP_VMAX:    z = (uint64_t)(sa > sb ? sa : sb); break;
            case CVM_OP_VMINU:   z = a < b ? a : b; break;
            case CVM_OP_VMAXU:   z = a > b ? a : b; break;
            case CVM_OP_VCMPEQ:  z = a == b ? UINT64_MAX : 0; break;
            case CVM_OP_VCMPLT:  z = sa < sb ? UINT64_MAX : 0; break;
            default:             z = a < b ? UINT64_MAX : 0; break;   /* VCMPLTU */
            }
            lset(&o, lt, i, z);
        }
    }
    t->v[cvm_fa(w)] = o;
}

/* Lane-wise unary ops and shifts. */
static void vun(cvm_thread *t, uint32_t w) {
    unsigned op = cvm_op(w), lt = (w >> 20) & 7, sh = (w >> 23) & 63;
    const cvm_v128 x = t->v[cvm_fb(w)];
    cvm_v128 o;
    for (unsigned i = 0; i < nlanes[lt]; i++) {
        if (lt == LT_S) {
            switch (op) {
            case CVM_OP_VSQRT: o.w[i] = cs(sqrtf(x.s[i])); break;
            case CVM_OP_VNEG:  o.w[i] = x.w[i] ^ 0x80000000u; break;
            default:           o.w[i] = x.w[i] & 0x7FFFFFFFu; break;   /* VABS */
            }
        } else if (lt == LT_D) {
            switch (op) {
            case CVM_OP_VSQRT: o.l[i] = cd(sqrt(x.d[i])); break;
            case CVM_OP_VNEG:  o.l[i] = x.l[i] ^ 0x8000000000000000ull; break;
            default:           o.l[i] = x.l[i] & 0x7FFFFFFFFFFFFFFFull; break;
            }
        } else {
            uint64_t a = lget(&x, lt, i);
            int64_t sa = lgets(&x, lt, i);
            unsigned bits = 8u << lt;
            uint64_t z;
            switch (op) {
            case CVM_OP_VNEG:  z = 0 - a; break;
            case CVM_OP_VABS:  z = sa < 0 ? 0 - a : a; break;
            case CVM_OP_VSHLI: z = sh >= bits ? 0 : a << sh; break;
            default:   /* VSHRI / VSARI */
                if (cvm_uimm12(w) & 0x200) z = (uint64_t)(sa >> (sh >= bits ? bits - 1 : sh));
                else                       z = sh >= bits ? 0 : a >> sh;
                break;
            }
            lset(&o, lt, i, z);
        }
    }
    t->v[cvm_fa(w)] = o;
}

static void vfma(cvm_thread *t, uint32_t w) {
    unsigned lt = (w >> 24) & 7;
    const cvm_v128 x = t->v[cvm_fb(w)], y = t->v[cvm_fc(w)], z = t->v[cvm_fd(w)];
    cvm_v128 o;
    for (unsigned i = 0; i < nlanes[lt]; i++) {
        if (lt == LT_S) o.w[i] = cs(fmaf(x.s[i], y.s[i], z.s[i]));
        else            o.l[i] = cd(fma(x.d[i], y.d[i], z.d[i]));
    }
    t->v[cvm_fa(w)] = o;
}

/* Lane index of VEXTRACT / VINSERT lives in word bits 23-26. */
static void vmove(cvm_thread *t, uint32_t w) {
    unsigned op = cvm_op(w), lt = (w >> 20) & 7, idx = (w >> 23) & 15;
    unsigned a = cvm_fa(w), b = cvm_fb(w);
    switch (op) {
    case CVM_OP_VSPLAT: {
        cvm_v128 o;
        for (unsigned i = 0; i < nlanes[lt]; i++) lset(&o, lt, i, t->r[b]);
        t->v[a] = o;
        break;
    }
    case CVM_OP_VEXTRACT: t->r[a] = lget(&t->v[b], lt, idx); break;
    case CVM_OP_VINSERT:  lset(&t->v[a], lt, idx, t->r[b]); break;
    case CVM_OP_VPERM: {
        const cvm_v128 x = t->v[b], sel = t->v[cvm_fc(w)];
        cvm_v128 o;
        for (unsigned i = 0; i < 16; i++) o.b[i] = sel.b[i] < 16 ? x.b[sel.b[i]] : 0;
        t->v[a] = o;
        break;
    }
    case CVM_OP_VMOVMSK: {
        uint64_t m = 0;
        unsigned top = (8u << (lt == LT_S ? LT_W : lt == LT_D ? LT_L : lt)) - 1;
        for (unsigned i = 0; i < nlanes[lt]; i++) m |= ((lget(&t->v[b], lt, i) >> top) & 1) << i;
        t->r[a] = m;
        break;
    }
    default: break;
    }
}

/* VREDUCE: op in word bits 23-24. Integer results go to a GPR as the
 * lane-width value, zero-extended; FP results go to lane 0 of vA (other
 * bits zero). FP sums are pairwise: (l0 + l1) + (l2 + l3); for FP lanes
 * minu behaves like min. */
static void vreduce(cvm_thread *t, uint32_t w) {
    unsigned lt = (w >> 20) & 7, op = (w >> 23) & 3;
    const cvm_v128 x = t->v[cvm_fb(w)];
    unsigned a = cvm_fa(w);
    if (lt == LT_S) {
        float r;
        if (op == 0) r = (x.s[0] + x.s[1]) + (x.s[2] + x.s[3]);
        else if (op == 2) r = fmax_s(fmax_s(x.s[0], x.s[1]), fmax_s(x.s[2], x.s[3]));
        else r = fmin_s(fmin_s(x.s[0], x.s[1]), fmin_s(x.s[2], x.s[3]));
        set_s(&t->v[a], cs(r));
    } else if (lt == LT_D) {
        double r = op == 0 ? x.d[0] + x.d[1] : op == 2 ? fmax_d(x.d[0], x.d[1]) : fmin_d(x.d[0], x.d[1]);
        set_d(&t->v[a], cd(r));
    } else {
        uint64_t acc = lget(&x, lt, 0);
        int64_t sacc = lgets(&x, lt, 0);
        for (unsigned i = 1; i < nlanes[lt]; i++) {
            uint64_t v = lget(&x, lt, i);
            int64_t sv = lgets(&x, lt, i);
            switch (op) {
            case 0: acc += v; break;
            case 1: if (sv < sacc) { sacc = sv; acc = v; } break;
            case 2: if (sv > sacc) { sacc = sv; acc = v; } break;
            default: if (v < acc) acc = v; break;
            }
        }
        t->r[a] = acc & lmask(lt);
    }
}

/* VCVT: op in word bits 23-24; the lane type is the source type. */
static void vcvt(cvm_thread *t, uint32_t w) {
    unsigned lt = (w >> 20) & 7, op = (w >> 23) & 3;
    const cvm_v128 x = t->v[cvm_fb(w)];
    cvm_v128 o;
    for (unsigned i = 0; i < nlanes[lt]; i++) {
        if (op == 0) {   /* itof: .w i32->f32, .l i64->f64 */
            if (lt == LT_W) o.w[i] = cs((float)x.sw[i]);
            else            o.l[i] = cd((double)x.sl[i]);
        } else {         /* ftoi / ftois: .s f32->i32, .d f64->i64 (saturating) */
            if (lt == LT_S) o.sw[i] = f2i32((double)x.s[i]);
            else            o.sl[i] = f2i64(x.d[i]);
        }
    }
    t->v[cvm_fa(w)] = o;
}

/* VZIP: op in word bits 23-24 (lo, hi, unzip.even, unzip.odd). */
static void vzip(cvm_thread *t, uint32_t w) {
    unsigned lt = (w >> 20) & 7, op = (w >> 23) & 3, n = nlanes[lt], h = n / 2;
    const cvm_v128 x = t->v[cvm_fb(w)], y = t->v[cvm_fc(w)];
    cvm_v128 o;
    for (unsigned i = 0; i < h; i++) {
        if (op <= 1) {
            unsigned s = op == 0 ? i : i + h;
            lset(&o, lt, 2 * i, lget(&x, lt, s));
            lset(&o, lt, 2 * i + 1, lget(&y, lt, s));
        } else {
            unsigned s = 2 * i + (op == 3);
            lset(&o, lt, i, lget(&x, lt, s));
            lset(&o, lt, h + i, lget(&y, lt, s));
        }
    }
    t->v[cvm_fa(w)] = o;
}

/* ── Atomics (tier 0 always uses seq_cst: stronger is always correct) ────── */

static uint64_t atomic_op(unsigned op, unsigned sz, void *addr, uint64_t a, uint64_t c) {
#define AT(T) do { \
    T *p = (T *)addr; \
    switch (op) { \
    case CVM_OP_ALD:   return __atomic_load_n(p, __ATOMIC_SEQ_CST); \
    case CVM_OP_AST:   __atomic_store_n(p, (T)a, __ATOMIC_SEQ_CST); return 0; \
    case CVM_OP_AXCHG: return __atomic_exchange_n(p, (T)c, __ATOMIC_SEQ_CST); \
    case CVM_OP_ACAS:  { T e = (T)a; __atomic_compare_exchange_n(p, &e, (T)c, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return e; } \
    case CVM_OP_AADD:  return __atomic_fetch_add(p, (T)c, __ATOMIC_SEQ_CST); \
    case CVM_OP_AAND:  return __atomic_fetch_and(p, (T)c, __ATOMIC_SEQ_CST); \
    case CVM_OP_AOR:   return __atomic_fetch_or(p, (T)c, __ATOMIC_SEQ_CST); \
    default:           return __atomic_fetch_xor(p, (T)c, __ATOMIC_SEQ_CST); \
    } } while (0)
    switch (sz) {
    case 0: AT(uint8_t);
    case 1: AT(uint16_t);
    case 2: AT(uint32_t);
    default: AT(uint64_t);
    }
#undef AT
}

/* ── Traps ───────────────────────────────────────────────────────────────── */

__attribute__((noinline, cold))
static int trap_at(cvm_thread *t, const uint32_t *pc, int code, uint32_t user) {
    const cvm_cframe *cf = t->cframe_top - 1;
    const cvm_module *m = t->inst->m;
    t->trap.code = code;
    t->trap.user = user;
    t->trap.func = cf->func;
    t->trap.offset = (uint32_t)(pc - (m->code + m->funcs[cf->func].code_offset));
    return 1;
}

/* A trap in a single step (translated code): no control frames to consult. */
__attribute__((noinline, cold))
static int step_trap(cvm_thread *t, const uint32_t *pc, int code, uint32_t user) {
    const cvm_module *m = t->inst->m;
    uint32_t off = (uint32_t)(pc - m->code), f = cvm__func_at(m, off);
    t->trap.code = code;
    t->trap.user = user;
    t->trap.func = f;
    t->trap.offset = off - m->funcs[f].code_offset;
    return 1;
}

/* Tear down the current activation (RET / TCALL). */
static inline void teardown(cvm_thread *t, cvm_cframe *cf) {
    if (cf->entered) {
        for (unsigned i = 0; i < 6; i++)
            if (cf->mask & (1u << i)) t->r[9 + i] = cf->saved[i];
        t->r[15] = cf->entry_sp;
    }
    t->alloca_ptr = cf->alloca_mark;
}

/* ── Dispatch machinery ──────────────────────────────────────────────────── */

#define FA cvm_fa(w)
#define FB cvm_fb(w)
#define FC cvm_fc(w)
#define FD cvm_fd(w)
#define V(i) t->v[i]
#define TRAP(code, user) return trap_at(t, pc, (code), (user))

/* Taken branch: pc-relative jump; with auto-poll, backward branches poll.
 * The poll itself is out of line (POLL_DISPATCH), so branch handlers
 * contain no call and need no stack frame in tail-call mode. */
#define JUMP(off) do { \
    int32_t o_ = (int32_t)(off); \
    pc += o_; \
    if (o_ <= 0 && t->auto_poll) POLL_DISPATCH(); \
    DISPATCH(); \
} while (0)

/* Enter function f with a new activation returning to ret. */
#define DO_CALL(f, ret) do { \
    uint32_t f_ = (f); \
    if (t->cframe_top == t->cframe_end) TRAP(CVM_TRAP_STACK_OVERFLOW, 0); \
    cvm_cframe *cf_ = t->cframe_top++; \
    cf_->ret_pc = (ret); cf_->entry_sp = r[15]; cf_->alloca_mark = t->alloca_ptr; \
    cf_->func = f_; cf_->mask = 0; cf_->entered = 0; \
    pc = t->inst->entry[f_]; \
    if (t->auto_poll) POLL_DISPATCH(); \
    DISPATCH(); \
} while (0)

/* Replace the current activation with function f. */
#define DO_TCALL(f) do { \
    uint32_t f_ = (f); \
    cvm_cframe *cf_ = t->cframe_top - 1; \
    teardown(t, cf_); \
    cf_->func = f_; cf_->mask = 0; cf_->entered = 0; \
    pc = t->inst->entry[f_]; \
    if (t->auto_poll) POLL_DISPATCH(); \
    DISPATCH(); \
} while (0)

#ifdef CVM_INTERP_TAILCALL
#define UNUSED_ __attribute__((unused))
typedef int (*handler_fn)(cvm_thread *t, const uint32_t *pc, uint64_t *r, uint32_t w, uint8_t *mb);
#endif

#define CVM_CAT_(a, b) a##b
#define CVM_CAT(a, b) CVM_CAT_(a, b)
#define SFX(name) CVM_CAT(name, CVM_SUFFIX)

/* The native profile: VM addresses are host addresses. */
#define CVM_SBX 0
#define CVM_SUFFIX _nat
#include "interp_dispatch.h"
#undef CVM_SBX
#undef CVM_SUFFIX

/* The sandbox profile: host = region base + low 32 bits (01 §4.3). */
#define CVM_SBX 1
#define CVM_SUFFIX _sbx
#include "interp_dispatch.h"

int cvm__interp_run(cvm_thread *t, const uint32_t *pc) {
    return t->inst->sandbox ? run_sbx(t, pc) : run_nat(t, pc);
}

int cvm__interp_step(cvm_thread *t, const uint32_t *pc) {
    return t->inst->sandbox ? step_sbx(t, pc) : step_nat(t, pc);
}
