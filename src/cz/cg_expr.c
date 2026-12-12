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

/* Cz code generation of expressions (08-language.md §9, §10).
 *
 * Values live in registers in a normalized form: an integer of a type
 * narrower than 64 bits is sign-extended (signed types) or zero-extended
 * (unsigned types, bool, char, pointers) to the full register. Every
 * operation that can break that form ends with an extension, so compares,
 * divisions and conversions can use the 64-bit instructions. */
#include <stdarg.h>
#include <stdio.h>

#include "cg_int.h"

#define KID(n, i) ((n)->kids[i])
#define IS_CONST(n) ((n)->flags & CZ_NF_CONST)

const char *const cg_regname[32] = {
    "a0", "a1", "a2", "a3", "a4", "a5", "t0", "t1", "t2", "s0", "s1", "s2", "s3", "s4", "s5", "sp",
    "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15"
};

static const int pool[] = { R_T0, R_T1, R_T2, R_A5, R_A4, R_A3, R_A2, R_A1, R_A0 };
#define NPOOL ((int)(sizeof pool / sizeof *pool))
/* v0-v7 carry arguments and results; v8-v15 are the temporaries (a call clobbers all of them) */
static const int fpool[] = { R_V0 + 8, R_V0 + 9, R_V0 + 10, R_V0 + 11, R_V0 + 12, R_V0 + 13, R_V0 + 14, R_V0 + 15 };
#define NFPOOL ((int)(sizeof fpool / sizeof *fpool))

static const char *rn(int r) { return cg_regname[r]; }

/* ── Types ───────────────────────────────────────────────────────────────── */

bool cg_is_scalar_ty(const cz_type *t) {
    return cz_is_integer(t) || t->kind == CZ_TY_PTR || t->kind == CZ_TY_NULL;
}

static unsigned bits_of(const cz_type *t) { return cz_is_integer(t) ? cz_bits(t) : 64; }
static bool signed_of(const cz_type *t) { return cz_is_integer(t) && cz_signed(t); }

/* The type used for memory accesses: size and signedness. */
static const cz_type *promote_ty(const cz_type *t) {
    if (!cz_is_integer(t)) return t;
    if (cz_bits(t) < 32 || t->kind == CZ_TY_RUNE) return &cz_t_i32;
    return cz_int_of((cz_type *)t);
}

static unsigned size_of_acc(const cz_type *t) { return (unsigned)cz_sizeof(t); }


/* ── Handles and registers ───────────────────────────────────────────────── */

void cg_tmp_init(fn *F) {
    memset(F->t, 0, sizeof F->t);
    for (int i = 0; i < 32; i++) F->owner[i] = -1;
    F->retslot = -1;
    F->reserved = 0;
}

void cg_check_tmps(fn *F, cz_pos pos) {
    for (int i = 0; i < MAXT; i++) {
        if (F->t[i].st != T_FREE) {
            cz_error(F->g->c, pos, "internal error: a temporary was left allocated");
            F->g->failed = true;
            cg_tmp_init(F);
            return;
        }
    }
}

static int hreg(fn *F, int h) {
    if (h < 0 || h >= MAXT) abort();
    return F->t[h].reg;
}

static int h_new(fn *F) {
    for (int i = 0; i < MAXT; i++)
        if (F->t[i].st == T_FREE) return i;
    F->g->failed = true;
    cz_error(F->g->c, F->sym->pos, "an expression in '%.*s' is too complex", (int)F->sym->namelen, F->sym->name);
    return MAXT - 1;
}

static int slot_alloc(fn *F) {
    if (F->nfree) return F->free_slots[--F->nfree];
    return cg_frame_alloc(F, 8, 8);
}

static void slot_free(fn *F, int s) {
    if (F->nfree == F->capfree) {
        F->capfree = F->capfree ? F->capfree * 2 : 16;
        F->free_slots = realloc(F->free_slots, (size_t)F->capfree * sizeof *F->free_slots);
        if (!F->free_slots) abort();
    }
    F->free_slots[F->nfree++] = s;
}

int cg_frame_alloc(fn *F, int size, int align) {
    if (align < 1) align = 1;
    F->cur = (F->cur + align - 1) / align * align;
    int off = F->cur;
    F->cur += size;
    if (F->cur > F->max) F->max = F->cur;
    return off;
}

static void spill(fn *F, int h) {
    ctmp *t = &F->t[h];
    if (t->st != T_REG) return;
    t->slot = t->fp == 2 ? cg_frame_alloc(F, 16, 16) : slot_alloc(F);     /* a vector needs 16 bytes (the slot is not reused) */
    E(F, "%s [sp + %d], %s", t->fp == 2 ? "vst" : t->fp ? "fst.d" : "st64", t->slot, rn(t->reg));
    F->owner[t->reg] = -1;
    t->st = T_SPILL;
}

/* Take a register for a new value: a free one, else one that a spilled temporary gives up. */
static int reg_take_k(fn *F, bool fp) {
    const int *pl = fp ? fpool : pool;
    int np = fp ? NFPOOL : NPOOL;
    for (int i = 0; i < np; i++) {
        int r = pl[i];
        if (F->owner[r] < 0 && !(F->reserved & (1u << r))) return r;
    }
    for (int i = 0; i < np; i++) {
        int r = pl[i], h = F->owner[r];
        if (h >= 0 && !F->t[h].pin && !(F->reserved & (1u << r))) {
            spill(F, h);
            return r;
        }
    }
    F->g->failed = true;
    cz_error(F->g->c, F->sym->pos, "an expression in '%.*s' needs more registers than there are", (int)F->sym->namelen, F->sym->name);
    return fp ? fpool[0] : R_T0;
}

static int reg_take(fn *F) { return reg_take_k(F, false); }

int cg_new_reg_handle(fn *F) {
    int r = reg_take(F), h = h_new(F);
    F->t[h] = (ctmp){ T_REG, (int8_t)r, false, 0, 0 };
    F->owner[r] = h;
    return h;
}

int cg_new_fp_handle(fn *F) {
    int r = reg_take_k(F, true), h = h_new(F);
    F->t[h] = (ctmp){ T_REG, (int8_t)r, false, 1, 0 };
    F->owner[r] = h;
    return h;
}

int cg_new_vec_handle(fn *F) {
    int r = reg_take_k(F, true), h = h_new(F);
    F->t[h] = (ctmp){ T_REG, (int8_t)r, false, 2, 0 };
    F->owner[r] = h;
    return h;
}

/* A new register handle for a value of type t (float or vector). */
static int new_fh(fn *F, const cz_type *t) { return t->kind == CZ_TY_VEC ? cg_new_vec_handle(F) : cg_new_fp_handle(F); }
static const char *fp_ldm(const cz_type *t) { return t->kind == CZ_TY_VEC ? "vld" : "fld.d"; }
static const char *fp_stm(const cz_type *t) { return t->kind == CZ_TY_VEC ? "vst" : "fst.d"; }
static const char *fp_movm(const cz_type *t) { return t->kind == CZ_TY_VEC ? "vmov" : "fmov.d"; }

static int h_borrow(fn *F, int sreg) {
    int h = h_new(F);
    F->t[h] = (ctmp){ T_BORROW, (int8_t)sreg, false, 0, 0 };
    return h;
}

void cg_free(fn *F, int h) {
    if (h < 0) return;
    ctmp *t = &F->t[h];
    if (t->st == T_REG) F->owner[t->reg] = -1;
    else if (t->st == T_SPILL) slot_free(F, t->slot);
    t->st = T_FREE;
    t->pin = false;
}

void cg_pin(fn *F, int h, bool on) { if (h >= 0) F->t[h].pin = on; }

int cg_use(fn *F, int h) {
    ctmp *t = &F->t[h];
    if (t->st == T_REG || t->st == T_BORROW) return t->reg;
    int r = reg_take_k(F, t->fp);
    t = &F->t[h];
    E(F, "%s %s, [sp + %d]", t->fp == 2 ? "vld" : t->fp ? "fld.d" : "ld64", rn(r), t->slot);
    slot_free(F, t->slot);
    t->st = T_REG;
    t->reg = (int8_t)r;
    F->owner[r] = h;
    return r;
}

/* A register that holds h and that the caller may change. */
static int own(fn *F, int h) {
    ctmp *t = &F->t[h];
    if (t->st == T_BORROW) {
        int src = t->reg;
        t->pin = true;
        int r = reg_take(F);
        t = &F->t[h];
        t->pin = false;
        E(F, "mov %s, %s", rn(r), rn(src));
        t->st = T_REG;
        t->reg = (int8_t)r;
        F->owner[r] = h;
        return r;
    }
    return cg_use(F, h);
}

void cg_spill_all(fn *F) {
    for (int h = 0; h < MAXT; h++)
        if (F->t[h].st == T_REG) spill(F, h);
}

/* About to write s register r: borrowed copies of it become real copies. */
static void sreg_written(fn *F, int r) {
    F->smask |= 1u << r;
    for (int h = 0; h < MAXT; h++)
        if (F->t[h].st == T_BORROW && F->t[h].reg == r) own(F, h);
}

void cg_mov_to(fn *F, int dst, int h) {
    int r = cg_use(F, h);
    if (dst >= R_S0 && dst <= R_S5) sreg_written(F, dst);
    if (r != dst) E(F, "mov %s, %s", rn(dst), rn(r));
    cg_free(F, h);
}

/* Where a result goes: dst if given, else the register of the owned handle reuse, else a new handle. */
static int out_reg(fn *F, int dst, int reuse, int *oh) {
    if (dst >= 0) {
        if (dst >= R_S0 && dst <= R_S5) sreg_written(F, dst);
        *oh = -1;
        return dst;
    }
    if (reuse >= 0 && F->t[reuse].st == T_REG) {
        *oh = reuse;
        return F->t[reuse].reg;
    }
    *oh = cg_new_reg_handle(F);
    return F->t[*oh].reg;
}

/* ── Normalization and conversion ────────────────────────────────────────── */

void cg_norm(fn *F, int reg, const cz_type *t) {
    if (!cz_is_integer(t) || t->kind == CZ_TY_BOOL) return;
    unsigned b = cz_bits(t);
    if (b >= 64) return;
    E(F, "%s%u %s, %s", cz_signed(t) ? "sext" : "zext", b, rn(reg), rn(reg));
}

/* Is a value of type from, normalized, already normalized as type to? */
static bool conv_free(const cz_type *from, const cz_type *to) {
    unsigned bf = bits_of(from), bt = bits_of(to);
    bool sf = signed_of(from), st = signed_of(to);
    if (bt >= 64) return true;
    if (!sf) return bf < bt || (bf == bt && !st) || (bf < bt);
    return st && bf <= bt;
}

/* Convert the value in reg from type from to type to (in place). */
static void conv_reg(fn *F, int reg, const cz_type *from, const cz_type *to) {
    if (to->kind == CZ_TY_VOID) return;
    if (to->kind == CZ_TY_BOOL) {
        if (from->kind != CZ_TY_BOOL) E(F, "snei %s, %s, 0", rn(reg), rn(reg));
        return;
    }
    if (!cz_is_integer(to)) return;                   /* pointers: nothing */
    if (!conv_free(from, to)) cg_norm(F, reg, to);
}

/* ── Memory access ───────────────────────────────────────────────────────── */

typedef struct addr {
    int base;               /* handle holding the base address, or -1 for sp */
    int idx;                /* handle holding an index, or -1 */
    int sh;                 /* the index is shifted left by sh (0..3) */
    int64_t disp;
} addr;

static bool fits(int64_t v, int bits) { return v >= -((int64_t)1 << (bits - 1)) && v < ((int64_t)1 << (bits - 1)); }

static void unsupported(fn *F, const cz_node *n, const char *what) { cg_unsupported(F, n->pos, what); }

static const char *ldm(unsigned size, bool sg, bool x) {
    static const char *const a[2][4][2] = {
        { { "ld8u", "ldx8u" }, { "ld16u", "ldx16u" }, { "ld32u", "ldx32u" }, { "ld64", "ldx64" } },
        { { "ld8s", "ldx8s" }, { "ld16s", "ldx16s" }, { "ld32s", "ldx32s" }, { "ld64", "ldx64" } },
    };
    int k = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
    return a[sg][k][x];
}

static const char *fldm(unsigned size, bool x) { return size == 4 ? (x ? "fldx.s" : "fld.s") : (x ? "fldx.d" : "fld.d"); }
static const char *fstm(unsigned size, bool x) { return size == 4 ? (x ? "fstx.s" : "fst.s") : (x ? "fstx.d" : "fst.d"); }

static const char *stm(unsigned size, bool x) {
    static const char *const a[4][2] = { { "st8", "stx8" }, { "st16", "stx16" }, { "st32", "stx32" }, { "st64", "stx64" } };
    int k = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
    return a[k][x];
}

static void addr_free(fn *F, addr *a) {
    cg_free(F, a->base);
    cg_free(F, a->idx);
    a->base = a->idx = -1;
}

/* Fold the index into the base: afterwards a has no index. */
static void addr_collapse(fn *F, addr *a) {
    if (a->idx < 0) return;
    int ib = a->base;
    cg_pin(F, ib, true);
    cg_pin(F, a->idx, true);
    int ri = cg_use(F, a->idx), rb = ib >= 0 ? cg_use(F, ib) : R_SP;
    int oh;
    int d = out_reg(F, -1, a->idx, &oh);
    if (a->sh) E(F, "leax %s, [%s + %s<<%d]", rn(d), rn(rb), rn(ri), a->sh);
    else E(F, "add %s, %s, %s", rn(d), rn(rb), rn(ri));
    if (a->idx != oh) cg_free(F, a->idx);
    cg_free(F, ib);
    cg_pin(F, oh, false);
    a->base = oh;
    a->idx = -1;
    a->sh = 0;
}

/* Put the address in a register of its own: a handle holding base + index + disp. */
static int addr_value(fn *F, addr *a, int dst) {
    addr_collapse(F, a);
    int oh, d;
    if (a->base < 0) {
        d = out_reg(F, dst, -1, &oh);
        if (fits(a->disp, 16)) E(F, "addi %s, sp, %lld", rn(d), (long long)a->disp);
        else {
            E(F, "li %s, %lld", rn(d), (long long)a->disp);
            E(F, "add %s, sp, %s", rn(d), rn(d));
        }
        return oh;
    }
    int rb = cg_use(F, a->base);
    d = out_reg(F, dst, a->base, &oh);
    if (a->disp == 0) { if (d != rb) E(F, "mov %s, %s", rn(d), rn(rb)); }
    else if (fits(a->disp, 16)) E(F, "addi %s, %s, %lld", rn(d), rn(rb), (long long)a->disp);
    else {
        int t = cg_new_reg_handle(F), rt = F->t[t].reg;
        E(F, "li %s, %lld", rn(rt), (long long)a->disp);
        E(F, "add %s, %s, %s", rn(d), rn(rb), rn(rt));
        cg_free(F, t);
    }
    if (oh != a->base) cg_free(F, a->base);
    return oh;
}

/* "[base + idx<<s + disp]" text. */
static void mem_text(char *buf, size_t n, int rb, int ri, int sh, int64_t disp) {
    int k = snprintf(buf, n, "[%s", rn(rb));
    if (ri >= 0) k += snprintf(buf + k, n - (size_t)k, " + %s<<%d", rn(ri), sh);
    if (disp < 0) snprintf(buf + k, n - (size_t)k, " - %lld]", (long long)-disp);
    else if (disp > 0) snprintf(buf + k, n - (size_t)k, " + %lld]", (long long)disp);
    else snprintf(buf + k, n - (size_t)k, "]");
}

/* Make a usable: the displacement must fit the access form. */
static void addr_prepare_v(fn *F, addr *a) {
    if (a->idx >= 0) addr_collapse(F, a);
    if (!fits(a->disp, 16)) {
        int h = addr_value(F, a, -1);
        *a = (addr){ h, -1, 0, 0 };
    }
}

static void addr_prepare(fn *F, addr *a) {
    if (a->idx >= 0 && !fits(a->disp, 10)) addr_collapse(F, a);
    if (a->idx < 0 && !fits(a->disp, 16)) {
        int h = addr_value(F, a, -1);          /* base + displacement in one register */
        *a = (addr){ h, -1, 0, 0 };
    }
}

static void do_load(fn *F, const cz_type *t, int dst, addr *a) {
    unsigned sz = size_of_acc(t);
    bool sg = signed_of(t);
    if (a->base >= 0) cg_pin(F, a->base, true);
    if (a->idx >= 0) cg_pin(F, a->idx, true);
    if (sz == 16) addr_prepare_v(F, a); else addr_prepare(F, a);
    int rb = a->base >= 0 ? cg_use(F, a->base) : R_SP, ri = a->idx >= 0 ? cg_use(F, a->idx) : -1;
    char m[80];
    mem_text(m, sizeof m, rb, ri, a->sh, a->disp);
    if (dst >= R_S0 && dst <= R_S5) sreg_written(F, dst);
    E(F, "%s %s, %s", sz == 16 ? "vld" : dst >= R_V0 ? fldm(sz, ri >= 0) : ldm(sz, sg, ri >= 0), rn(dst), m);
}

static void do_store(fn *F, const cz_type *t, int src, addr *a) {
    unsigned sz = size_of_acc(t);
    if (a->base >= 0) cg_pin(F, a->base, true);
    if (a->idx >= 0) cg_pin(F, a->idx, true);
    if (sz == 16) addr_prepare_v(F, a); else addr_prepare(F, a);
    int rb = a->base >= 0 ? cg_use(F, a->base) : R_SP, ri = a->idx >= 0 ? cg_use(F, a->idx) : -1;
    char m[80];
    mem_text(m, sizeof m, rb, ri, a->sh, a->disp);
    E(F, "%s %s, %s", sz == 16 ? "vst" : src >= R_V0 ? fstm(sz, ri >= 0) : stm(sz, ri >= 0), m, rn(src));
}

void cg_ld_frame(fn *F, const cz_type *t, int reg, int64_t off) {
    addr a = { -1, -1, 0, off };
    do_load(F, t, reg, &a);
}

void cg_st_frame(fn *F, const cz_type *t, int reg, int64_t off) {
    addr a = { -1, -1, 0, off };
    do_store(F, t, reg, &a);
}

/* ── Lvalues ─────────────────────────────────────────────────────────────── */

static int gen(fn *F, cz_node *n, int dst);
static void addr_of(fn *F, cz_node *n, addr *a);
static int gen_fp_h(fn *F, cz_node *n);
static int gen_vec_assign(fn *F, cz_node *n, bool discard);
static void gen_effect(fn *F, cz_node *n);
static void agg_of(fn *F, cz_node *n, addr *a, bool *fresh);
static void addr_simple(fn *F, addr *a, uint64_t size);

static int ilog2(uint64_t v) { int k = 0; while (((uint64_t)1 << k) < v) k++; return k; }
static bool pow2(uint64_t v) { return v && !(v & (v - 1)); }

static cgsym *symcg(cz_sym *y) { return cg_symof(y); }

/* Address of a data label in a register. */
static int lga(fn *F, const char *label, int dst) {
    int oh, d = out_reg(F, dst, -1, &oh);
    E(F, "lga %s, %s", rn(d), label);
    return oh;
}

static void addr_of(fn *F, cz_node *n, addr *a) {
    *a = (addr){ -1, -1, 0, 0 };
    switch (n->kind) {
    case CZ_N_NAME: {
        cz_sym *y = n->sym;
        cgsym *c = y ? symcg(y) : NULL;
        if (!c || c->kind == CG_NONE) { unsupported(F, n, "this name"); return; }
        if (c->kind == CG_FRAME) a->disp = c->off;
        else if (c->kind == CG_DATA) a->base = lga(F, c->label, -1);
        else if (c->kind == CG_PTRSLOT) {
            int h = cg_new_reg_handle(F);
            E(F, "ld64 %s, [sp + %lld]", rn(hreg(F, h)), (long long)c->off);
            a->base = h;
        } else unsupported(F, n, "taking the address of a register variable");
        return;
    }
    case CZ_N_MEMBER: {
        cz_node *b = KID(n, 0);
        if (b->flags & CZ_NF_LVALUE) addr_of(F, b, a);
        else { bool f; agg_of(F, b, a, &f); }
        a->disp = wadd(a->disp, (int64_t)n->cv.u);
        return;
    }
    case CZ_N_ARROW:
        a->base = gen(F, KID(n, 0), -1);
        a->disp = (int64_t)n->cv.u;
        return;
    case CZ_N_UNARY:
        a->base = gen(F, KID(n, 0), -1);
        return;
    case CZ_N_INDEX: {
        cz_node *b = KID(n, 0), *ix = KID(n, 1);
        uint64_t es = cz_sizeof(n->type);
        if (b->type->kind == CZ_TY_STRING) {                /* s[i]: checked against the length */
            addr sa;
            bool f;
            agg_of(F, b, &sa, &f);
            addr_simple(F, &sa, 16);
            if (sa.base >= 0) cg_pin(F, sa.base, true);
            int ph = cg_new_reg_handle(F);
            cg_pin(F, ph, true);
            int lh = cg_new_reg_handle(F);
            cg_pin(F, lh, true);
            int rb = sa.base >= 0 ? cg_use(F, sa.base) : R_SP;
            char m[80];
            mem_text(m, sizeof m, rb, -1, 0, sa.disp);
            E(F, "ld64 %s, %s", rn(hreg(F, ph)), m);
            mem_text(m, sizeof m, rb, -1, 0, sa.disp + 8);
            E(F, "ld64 %s, %s", rn(hreg(F, lh)), m);
            addr_free(F, &sa);
            int ih = gen(F, ix, -1);
            E(F, "chk %s, %s", rn(cg_use(F, ih)), rn(cg_use(F, lh)));
            cg_free(F, lh);
            cg_pin(F, ph, false);
            a->base = ph;
            a->idx = ih;
            a->sh = 0;
            return;
        }
        if (b->type->kind == CZ_TY_VEC) {                   /* v[i]: a lane in memory, checked against the lane count */
            if (b->flags & CZ_NF_LVALUE) addr_of(F, b, a);
            else {
                int vh = gen_fp_h(F, b);
                int off = cg_frame_alloc(F, 16, 16);
                addr st = { -1, -1, 0, off };
                do_store(F, b->type, cg_use(F, vh), &st);
                cg_free(F, vh);
                a->disp = off;
            }
            if (IS_CONST(ix)) {
                a->disp = wadd(a->disp, wmul(ix->cv.i, (int64_t)es));
                return;
            }
            if (a->idx >= 0) addr_collapse(F, a);
            if (a->base >= 0) cg_pin(F, a->base, true);
            int ih = gen(F, ix, -1);
            if (a->base >= 0) cg_pin(F, a->base, false);
            cg_pin(F, ih, true);
            int lh = cg_new_reg_handle(F);
            E(F, "li %s, %lld", rn(hreg(F, lh)), (long long)b->type->len);
            E(F, "chk %s, %s", rn(cg_use(F, ih)), rn(hreg(F, lh)));
            cg_free(F, lh);
            cg_pin(F, ih, false);
            a->idx = ih;
            a->sh = ilog2(es);
            return;
        }
        if (b->kind == CZ_N_CONV && b->kids[0]->type->kind == CZ_TY_ARRAY) addr_of(F, b->kids[0], a);
        else a->base = gen(F, b, -1);
        if (IS_CONST(ix)) {
            a->disp = wadd(a->disp, wmul(ix->cv.i, (int64_t)es));
            return;
        }
        if (a->idx >= 0) addr_collapse(F, a);
        cg_pin(F, a->base, true);
        int ih = gen(F, ix, -1);
        cg_pin(F, a->base, false);
        if (es == 1 || es == 2 || es == 4 || es == 8) {
            a->idx = ih;
            a->sh = ilog2(es);
        } else {
            int r = own(F, ih), oh;
            int d = out_reg(F, -1, ih, &oh);
            if (pow2(es)) E(F, "shli %s, %s, %d", rn(d), rn(r), ilog2(es));
            else if (fits((int64_t)es, 16)) E(F, "muli %s, %s, %llu", rn(d), rn(r), (unsigned long long)es);
            else {
                int t = cg_new_reg_handle(F);
                E(F, "li %s, %llu", rn(F->t[t].reg), (unsigned long long)es);
                E(F, "mul %s, %s, %s", rn(d), rn(r), rn(F->t[t].reg));
                cg_free(F, t);
            }
            a->idx = oh;
            a->sh = 0;
        }
        return;
    }
    case CZ_N_COMPOUND_LIT: {
        int off = cg_frame_alloc(F, (int)cz_sizeof(n->type), cz_alignof(n->type) > 16 ? 16 : (int)cz_alignof(n->type));
        cgsym tmpsym = { CG_FRAME, 0, off, NULL, 0, false };
        cz_sym fake = { 0 };
        fake.type = n->type;
        fake.cg = &tmpsym;
        cg_init_local(F, &fake, n);
        a->disp = off;
        return;
    }
    default:
        unsupported(F, n, "this kind of place");
    }
}

static bool has_effect(const cz_node *n);
static int finish(fn *F, int dst, int h);
static int gen_assign(fn *F, cz_node *n, int dst, bool discard);
static void ld_place(fn *F, const cz_node *lhs, const cz_type *t, int reg, addr *a);
static void st_place(fn *F, const cz_node *lhs, const cz_type *t, int h, addr *a);
static int sreg_of(const cz_node *lhs);
static int gen_call(fn *F, cz_node *n, int dst);

/* ── Aggregates (struct, union, string) ──────────────────────────────────── */

/* Make a usable without an index and with a displacement that stays valid for size bytes. */
static void addr_simple(fn *F, addr *a, uint64_t size) {
    addr_collapse(F, a);
    if (!fits(a->disp, 15) || !fits(a->disp + (int64_t)size, 15)) {
        int h = addr_value(F, a, -1);
        *a = (addr){ h, -1, 0, 0 };
    }
}

/* Copy size bytes from s to d (both are consumed). */
static void copy_mem(fn *F, addr *d, addr *s, uint64_t size) {
    if (size == 0) { addr_free(F, d); addr_free(F, s); return; }
    if (size <= 32 && (size == 1 || size == 2 || size == 4 || size % 8 == 0)) {
        addr_simple(F, s, size);
        if (s->base >= 0) cg_pin(F, s->base, true);
        addr_simple(F, d, size);
        if (d->base >= 0) cg_pin(F, d->base, true);
        int t = cg_new_reg_handle(F);
        cg_pin(F, t, true);
        int rt = hreg(F, t);
        int rs = s->base >= 0 ? cg_use(F, s->base) : R_SP, rd = d->base >= 0 ? cg_use(F, d->base) : R_SP;
        unsigned unit = size < 8 ? (unsigned)size : 8;
        for (uint64_t k = 0; k < size; k += unit) {
            char m[80];
            mem_text(m, sizeof m, rs, -1, 0, s->disp + (int64_t)k);
            E(F, "%s %s, %s", ldm(unit, false, false), rn(rt), m);
            mem_text(m, sizeof m, rd, -1, 0, d->disp + (int64_t)k);
            E(F, "%s %s, %s", stm(unit, false), m, rn(rt));
        }
        cg_free(F, t);
        addr_free(F, s);
        addr_free(F, d);
        return;
    }
    int sv = addr_value(F, s, -1);
    cg_pin(F, sv, true);
    int dv = addr_value(F, d, -1);
    cg_pin(F, dv, true);
    int t = cg_new_reg_handle(F);
    E(F, "li %s, %llu", rn(hreg(F, t)), (unsigned long long)size);
    E(F, "mcopy %s, %s, %s", rn(cg_use(F, dv)), rn(cg_use(F, sv)), rn(hreg(F, t)));
    cg_free(F, t);
    cg_free(F, sv);
    cg_free(F, dv);
}

static void agg_of(fn *F, cz_node *n, addr *a, bool *fresh);
static int gen_call_x(fn *F, cz_node *n, int dst, int *aggoff);
static int gen_fp_h(fn *F, cz_node *n);
static int fp_truth(fn *F, cz_node *k, int dst);

static int frame_temp(fn *F, uint64_t size) {
    return cg_frame_alloc(F, (int)((size + 15) / 16 * 16 < 16 ? 16 : (size + 15) / 16 * 16), 8);
}

/* The bytes of the aggregate n at sp+off. If they already are in the frame, that place is used (copy: unless
 * the caller needs a private one); otherwise they are copied into a new temporary. */
static int64_t agg_frame(fn *F, cz_node *n, bool copy) {
    addr a;
    bool fresh;
    agg_of(F, n, &a, &fresh);
    if (a.base < 0 && a.idx < 0 && (fresh || !copy)) return a.disp;
    uint64_t sz = cz_sizeof(n->type);
    int off = frame_temp(F, sz);
    addr d = { -1, -1, 0, off };
    copy_mem(F, &d, &a, sz);
    return off;
}

/* s[a:b] and friends: the new { ptr, len } goes into a frame temporary. */
static void gen_slice(fn *F, cz_node *n, addr *out) {
    cz_node *a = KID(n, 1), *b = KID(n, 2);
    bool has_a = a->kind != CZ_N_NONE, has_b = b->kind != CZ_N_NONE;
    addr s;
    bool fresh;
    agg_of(F, KID(n, 0), &s, &fresh);
    addr_simple(F, &s, 16);
    if (s.base >= 0) cg_pin(F, s.base, true);
    int ph = cg_new_reg_handle(F);
    cg_pin(F, ph, true);
    int lh = cg_new_reg_handle(F);
    cg_pin(F, lh, true);
    {
        int rb = s.base >= 0 ? cg_use(F, s.base) : R_SP;
        char m[80];
        mem_text(m, sizeof m, rb, -1, 0, s.disp);
        E(F, "ld64 %s, %s", rn(hreg(F, ph)), m);
        mem_text(m, sizeof m, rb, -1, 0, s.disp + 8);
        E(F, "ld64 %s, %s", rn(hreg(F, lh)), m);
    }
    addr_free(F, &s);
    int ah = -1, bh = -1;
    if (has_a) { ah = gen(F, a, -1); cg_pin(F, ah, true); }
    if (has_b) { bh = gen(F, b, -1); cg_pin(F, bh, true); }
    int t = cg_new_reg_handle(F);
    int rt = hreg(F, t);
    if (has_b) {                                    /* b <= len */
        E(F, "addi %s, %s, 1", rn(rt), rn(cg_use(F, lh)));
        E(F, "chk %s, %s", rn(cg_use(F, bh)), rn(rt));
    }
    if (has_a) {                                    /* a <= b (or a <= len) */
        E(F, "addi %s, %s, 1", rn(rt), rn(cg_use(F, has_b ? bh : lh)));
        E(F, "chk %s, %s", rn(cg_use(F, ah)), rn(rt));
    }
    cg_free(F, t);
    /* result: ptr + a, (b or len) - a */
    int off = frame_temp(F, 16);
    int rp = cg_use(F, ph);
    if (has_a) E(F, "add %s, %s, %s", rn(rp), rn(rp), rn(cg_use(F, ah)));
    E(F, "st64 [sp + %d], %s", off, rn(rp));
    int rl = cg_use(F, lh);
    if (has_b) E(F, "mov %s, %s", rn(rl), rn(cg_use(F, bh)));
    if (has_a) E(F, "sub %s, %s, %s", rn(rl), rn(rl), rn(cg_use(F, ah)));
    E(F, "st64 [sp + %d], %s", off + 8, rn(rl));
    cg_free(F, ph);
    cg_free(F, lh);
    cg_free(F, ah);
    cg_free(F, bh);
    *out = (addr){ -1, -1, 0, off };
}

static void gen_varargs(fn *F, cz_node *n, addr *out);
static void agg_of(fn *F, cz_node *n, addr *a, bool *fresh) {
    *fresh = false;
    *a = (addr){ -1, -1, 0, 0 };
    switch (n->kind) {
    case CZ_N_CONV: case CZ_N_CAST:
        agg_of(F, KID(n, n->nkids - 1), a, fresh);
        return;
    case CZ_N_STRING: {
        const char *l = cg_str_obj(F->g, n->tok.v.s.ptr, n->tok.v.s.len);
        a->base = lga(F, l, -1);
        return;
    }
    case CZ_N_CALL: {
        int off;
        gen_call_x(F, n, -1, &off);
        a->disp = off;
        *fresh = true;
        return;
    }
    case CZ_N_SLICE:
        gen_slice(F, n, a);
        *fresh = true;
        return;
    case CZ_N_BINARY:
        if (n->op == CZ_P_COMMA) {
            gen_effect(F, KID(n, 0));
            agg_of(F, KID(n, 1), a, fresh);
            return;
        }
        break;
    case CZ_N_ASSIGN:
        if (!has_effect(KID(n, 0))) {
            gen_assign(F, n, -1, true);
            addr_of(F, KID(n, 0), a);
            return;
        }
        break;
    case CZ_N_COND: {
        cg_spill_all(F);
        int le = cg_label(F), lend = cg_label(F);
        uint64_t sz = cz_sizeof(n->type);
        int off = frame_temp(F, sz);
        cg_branch(F, KID(n, 0), false, le);
        for (int arm = 1; arm <= 2; arm++) {
            addr s, d = { -1, -1, 0, off };
            bool f;
            agg_of(F, KID(n, arm), &s, &f);
            copy_mem(F, &d, &s, sz);
            cg_spill_all(F);
            if (arm == 1) { E(F, "jmp .L%d", lend); Lbl(F, le); }
        }
        Lbl(F, lend);
        a->disp = off;
        *fresh = true;
        return;
    }
    case CZ_N_NAME: case CZ_N_MEMBER: case CZ_N_ARROW: case CZ_N_INDEX: case CZ_N_UNARY:
        addr_of(F, n, a);
        return;
    case CZ_N_COMPOUND_LIT:
        addr_of(F, n, a);
        *fresh = true;
        return;
    case CZ_N_VARARGS:
        gen_varargs(F, n, a);
        *fresh = true;
        return;
    default: break;
    }
    unsupported(F, n, "this kind of aggregate value");
}

/* ── Floating point ──────────────────────────────────────────────────────── */

static const char *fx(const cz_type *t) { return cz_sizeof(t) == 4 ? "s" : "d"; }

static int fp_const(fn *F, const cz_type *t, double v) {
    int h = cg_new_fp_handle(F);
    if (cz_sizeof(t) == 4) {
        float f = (float)v;
        uint32_t b;
        memcpy(&b, &f, 4);
        E(F, "fli.s %s, 0x%08x", rn(hreg(F, h)), b);
    } else {
        uint64_t b;
        memcpy(&b, &v, 8);
        E(F, "fli.d %s, 0x%016llx", rn(hreg(F, h)), (unsigned long long)b);
    }
    return h;
}

static int fp_load(fn *F, cz_node *n) {
    addr a;
    addr_of(F, n, &a);
    if (a.base >= 0) cg_pin(F, a.base, true);
    if (a.idx >= 0) cg_pin(F, a.idx, true);
    int d = new_fh(F, n->type);
    do_load(F, n->type, hreg(F, d), &a);
    addr_free(F, &a);
    return d;
}

/* Convert the fp value in handle h from type from to type to (in place). */
static void fp_conv(fn *F, int h, const cz_type *from, const cz_type *to) {
    if (cz_sizeof(from) == cz_sizeof(to)) return;
    int r = cg_use(F, h);
    E(F, "cvt.%s.%s %s, %s", cz_sizeof(to) == 4 ? "s" : "d", cz_sizeof(from) == 4 ? "s" : "d", rn(r), rn(r));
}

/* An integer value converted from a float: saturating (NaN is 0); types narrower than 32 bits wrap after int32. */
static int conv_fp_int(fn *F, cz_node *k, const cz_type *to, int dst) {
    const cz_type *from = k->type;
    if (to->kind == CZ_TY_BOOL) return fp_truth(F, k, dst);
    int h = gen_fp_h(F, k);
    int rv = cg_use(F, h);
    int oh, d = out_reg(F, dst, -1, &oh);
    unsigned bits = bits_of(to);
    bool sg = signed_of(to);
    const char *src = fx(from);
    if (bits == 64) E(F, "cvts.%s.%s %s, %s", sg ? "l" : "lu", src, rn(d), rn(rv));
    else if (bits == 32 && !sg) E(F, "cvts.wu.%s %s, %s", src, rn(d), rn(rv));
    else {
        E(F, "cvts.w.%s %s, %s", src, rn(d), rn(rv));       /* zero-extended into 64 bits: normalize */
        cg_norm(F, d, to);
    }
    cg_free(F, h);
    return oh;
}

/* x != 0 for a float, as an integer 0/1. */
static int fp_truth(fn *F, cz_node *k, int dst) {
    int h = gen_fp_h(F, k);
    int z = fp_const(F, k->type, 0.0);
    int oh, d = out_reg(F, dst, -1, &oh);
    E(F, "feq.%s %s, %s, %s", fx(k->type), rn(d), rn(cg_use(F, h)), rn(cg_use(F, z)));
    E(F, "seqi %s, %s, 0", rn(d), rn(d));
    cg_free(F, h);
    cg_free(F, z);
    return oh;
}

static int gen_fp_compare(fn *F, cz_node *n, int dst) {
    cz_node *l = KID(n, 0), *r = KID(n, 1);
    int lh = gen_fp_h(F, l);
    int rh = gen_fp_h(F, r);
    cg_pin(F, lh, true);
    cg_pin(F, rh, true);
    int rl = cg_use(F, lh), rr = cg_use(F, rh);
    int oh, d = out_reg(F, dst, -1, &oh);
    const char *x = fx(l->type);
    switch (n->op) {
    case CZ_P_EQ: E(F, "feq.%s %s, %s, %s", x, rn(d), rn(rl), rn(rr)); break;
    case CZ_P_NE: E(F, "feq.%s %s, %s, %s", x, rn(d), rn(rl), rn(rr)); E(F, "seqi %s, %s, 0", rn(d), rn(d)); break;
    case CZ_P_LT: E(F, "flt.%s %s, %s, %s", x, rn(d), rn(rl), rn(rr)); break;
    case CZ_P_LE: E(F, "fle.%s %s, %s, %s", x, rn(d), rn(rl), rn(rr)); break;
    case CZ_P_GT: E(F, "flt.%s %s, %s, %s", x, rn(d), rn(rr), rn(rl)); break;
    default: E(F, "fle.%s %s, %s, %s", x, rn(d), rn(rr), rn(rl)); break;
    }
    cg_free(F, lh);
    cg_free(F, rh);
    return oh;
}

static const char *fop(int bop) {
    switch (bop) {
    case CZ_P_PLUS: return "fadd";
    case CZ_P_MINUS: return "fsub";
    case CZ_P_STAR: return "fmul";
    default: return "fdiv";
    }
}

static int fbop(int assign_op) {
    switch (assign_op) {
    case CZ_P_ADD_ASSIGN: return CZ_P_PLUS;
    case CZ_P_SUB_ASSIGN: return CZ_P_MINUS;
    case CZ_P_MUL_ASSIGN: return CZ_P_STAR;
    default: return CZ_P_SLASH;
    }
}

/* Assignment where a float is involved: the left side is a float, or the right side is (compound assignment to an integer). */
static int gen_fp_assign(fn *F, cz_node *n, int dst, bool discard) {
    cz_node *lhs = KID(n, 0), *rhs = KID(n, 1);
    const cz_type *lt = lhs->type;
    bool lfp = cg_is_fp(lt);
    if (n->op == CZ_P_ASSIGN) {
        int h = gen_fp_h(F, rhs);
        cg_pin(F, h, true);
        addr a;
        addr_of(F, lhs, &a);
        do_store(F, lt, cg_use(F, h), &a);
        addr_free(F, &a);
        cg_pin(F, h, false);
        if (discard) { cg_free(F, h); return -1; }
        return h;
    }
    if (lt->kind == CZ_TY_VEC) return gen_vec_assign(F, n, discard);
    if (n->op != CZ_P_ADD_ASSIGN && n->op != CZ_P_SUB_ASSIGN && n->op != CZ_P_MUL_ASSIGN && n->op != CZ_P_DIV_ASSIGN) {
        unsupported(F, n, "this compound assignment on a float");
        return -1;
    }
    const cz_type *ct = rhs->type;              /* the common arithmetic type */
    int rh = gen_fp_h(F, rhs);
    cg_pin(F, rh, true);
    int sreg = sreg_of(lhs);
    addr a = { -1, -1, 0, 0 };
    if (sreg < 0) addr_of(F, lhs, &a);
    if (a.base >= 0) cg_pin(F, a.base, true);
    if (a.idx >= 0) cg_pin(F, a.idx, true);
    int cur = cg_new_fp_handle(F);
    cg_pin(F, cur, true);
    if (lfp) {
        do_load(F, lt, hreg(F, cur), &a);
        fp_conv(F, cur, lt, ct);
    } else {                                    /* an integer on the left: convert to ct */
        int ih = cg_new_reg_handle(F);
        if (sreg >= 0) E(F, "mov %s, %s", rn(hreg(F, ih)), rn(sreg));
        else ld_place(F, lhs, lt, hreg(F, ih), &a);
        E(F, "cvt.%s.%s %s, %s", fx(ct), signed_of(lt) ? "l" : "lu", rn(hreg(F, cur)), rn(hreg(F, ih)));
        cg_free(F, ih);
    }
    int rc = cg_use(F, cur), rr = cg_use(F, rh);
    E(F, "%s.%s %s, %s, %s", fop(fbop(n->op)), fx(ct), rn(rc), rn(rc), rn(rr));
    cg_free(F, rh);
    if (lfp) {
        fp_conv(F, cur, ct, lt);
        do_store(F, lt, cg_use(F, cur), &a);
        addr_free(F, &a);
        cg_pin(F, cur, false);
        if (discard) { cg_free(F, cur); return -1; }
        return cur;
    }
    /* back to the integer */
    int oh = cg_new_reg_handle(F), d = hreg(F, oh);
    unsigned bits = bits_of(lt);
    bool sg = signed_of(lt);
    const char *src = fx(ct);
    int rv = cg_use(F, cur);
    if (bits == 64) E(F, "cvts.%s.%s %s, %s", sg ? "l" : "lu", src, rn(d), rn(rv));
    else if (bits == 32 && !sg) E(F, "cvts.wu.%s %s, %s", src, rn(d), rn(rv));
    else { E(F, "cvts.w.%s %s, %s", src, rn(d), rn(rv)); cg_norm(F, d, lt); }
    cg_free(F, cur);
    if (sreg >= 0) {
        sreg_written(F, sreg);
        E(F, "mov %s, %s", rn(sreg), rn(d));
    } else {
        st_place(F, lhs, lt, oh, &a);
        addr_free(F, &a);
        cg_pin(F, oh, false);
    }
    if (discard) { cg_free(F, oh); return -1; }
    return finish(F, dst, oh);
}

static int gen_fp_incdec(fn *F, cz_node *n, bool discard) {
    bool post = n->kind == CZ_N_POSTFIX;
    cz_node *x = KID(n, 0);
    const cz_type *t = x->type;
    addr a;
    addr_of(F, x, &a);
    if (a.base >= 0) cg_pin(F, a.base, true);
    if (a.idx >= 0) cg_pin(F, a.idx, true);
    int cur = cg_new_fp_handle(F);
    cg_pin(F, cur, true);
    do_load(F, t, hreg(F, cur), &a);
    int nw = cur, old = -1;
    if (post && !discard) {
        old = cur;
        nw = cg_new_fp_handle(F);
        cg_pin(F, nw, true);
        E(F, "fmov.d %s, %s", rn(hreg(F, nw)), rn(hreg(F, old)));
    }
    int one = fp_const(F, t, 1.0);
    E(F, "%s.%s %s, %s, %s", n->op == CZ_P_INC ? "fadd" : "fsub", fx(t), rn(cg_use(F, nw)), rn(cg_use(F, nw)), rn(cg_use(F, one)));
    cg_free(F, one);
    do_store(F, t, cg_use(F, nw), &a);
    addr_free(F, &a);
    cg_pin(F, cur, false);
    cg_pin(F, nw, false);
    if (discard) { cg_free(F, nw); return -1; }
    if (post) { cg_free(F, nw); return old; }
    return nw;
}

/* ── Vectors (08 section 8.9) ────────────────────────────────────────────── */

static int gen_vec_h(fn *F, cz_node *n);
static int gen_vec_intrinsic(fn *F, cz_node *n, int dst);

/* The lane type suffix of the VM mnemonics: b h w l for integers, s d for floats. */
static const char *lane_sfx(const cz_type *v) {
    const cz_type *b = v->base;
    if (v->raw) return "b";
    if (b->kind == CZ_TY_FLOAT) return b->bytes == 4 ? "s" : "d";
    switch (cz_sizeof(b)) {
    case 1: return "b";
    case 2: return "h";
    case 4: return "w";
    default: return "l";
    }
}

static const char *lane_isfx(const cz_type *v) {          /* by lane size only: for splat, whatever the lane type */
    switch (cz_sizeof(v->base)) {
    case 1: return "b";
    case 2: return "h";
    case 4: return "w";
    default: return "l";
    }
}

static bool lane_signed(const cz_type *v) { return v->base->kind == CZ_TY_FLOAT || v->base->is_signed; }

/* A vector with every bit set. */
static int vec_ones(fn *F) {
    int t = cg_new_reg_handle(F);
    E(F, "li %s, -1", rn(hreg(F, t)));
    int d = cg_new_vec_handle(F);
    E(F, "vsplat.b %s, %s", rn(hreg(F, d)), rn(cg_use(F, t)));
    cg_free(F, t);
    return d;
}

/* The lane value k (a number of the lane type) in every lane of a vector of type vt. */
static int vec_splat(fn *F, cz_node *k, const cz_type *vt) {
    int gh;
    if (k->type->kind == CZ_TY_FLOAT) {                  /* through the frame: a float register to an integer one */
        int fh = gen_fp_h(F, k);
        int slot = slot_alloc(F);
        bool w = cz_sizeof(k->type) == 4;
        E(F, "%s [sp + %d], %s", w ? "fst.s" : "fst.d", slot, rn(cg_use(F, fh)));
        cg_free(F, fh);
        gh = cg_new_reg_handle(F);
        E(F, "%s %s, [sp + %d]", w ? "ld32u" : "ld64", rn(hreg(F, gh)), slot);
        slot_free(F, slot);
    } else gh = gen(F, k, -1);
    cg_pin(F, gh, true);
    int d = cg_new_vec_handle(F);
    E(F, "vsplat.%s %s, %s", lane_isfx(vt), rn(hreg(F, d)), rn(cg_use(F, gh)));
    cg_free(F, gh);
    return d;
}

static int vbop(int assign_op) {
    switch (assign_op) {
    case CZ_P_ADD_ASSIGN: return CZ_P_PLUS;
    case CZ_P_SUB_ASSIGN: return CZ_P_MINUS;
    case CZ_P_MUL_ASSIGN: return CZ_P_STAR;
    case CZ_P_DIV_ASSIGN: return CZ_P_SLASH;
    case CZ_P_AND_ASSIGN: return CZ_P_AMP;
    case CZ_P_OR_ASSIGN: return CZ_P_PIPE;
    case CZ_P_XOR_ASSIGN: return CZ_P_CARET;
    case CZ_P_SHL_ASSIGN: return CZ_P_SHL;
    default: return CZ_P_SHR;
    }
}

/* d = a op b for a lane-wise operator (not a comparison); a shift takes its constant count in sh. */
static void vec_arith(fn *F, int op, const cz_type *v, int d, int a, int b, int64_t sh) {
    const char *x = lane_sfx(v);
    switch (op) {
    case CZ_P_PLUS: E(F, "vadd.%s %s, %s, %s", x, rn(d), rn(a), rn(b)); break;
    case CZ_P_MINUS: E(F, "vsub.%s %s, %s, %s", x, rn(d), rn(a), rn(b)); break;
    case CZ_P_STAR: E(F, "vmul.%s %s, %s, %s", x, rn(d), rn(a), rn(b)); break;
    case CZ_P_SLASH: E(F, "vdiv.%s %s, %s, %s", x, rn(d), rn(a), rn(b)); break;
    case CZ_P_AMP: E(F, "vand %s, %s, %s", rn(d), rn(a), rn(b)); break;
    case CZ_P_PIPE: E(F, "vor %s, %s, %s", rn(d), rn(a), rn(b)); break;
    case CZ_P_CARET: E(F, "vxor %s, %s, %s", rn(d), rn(a), rn(b)); break;
    case CZ_P_SHL: E(F, "vshli.%s %s, %s, %lld", x, rn(d), rn(a), (long long)sh); break;
    default: E(F, "%s.%s %s, %s, %lld", lane_signed(v) ? "vsari" : "vshri", x, rn(d), rn(a), (long long)sh); break;
    }
}

/* Handle dh = the mask of "l op r"; lh and rh are handles of vectors of type v. */
static void vec_cmp(fn *F, int op, const cz_type *v, int dh, int lh, int rh) {
    cg_pin(F, dh, true);
    cg_pin(F, lh, true);
    cg_pin(F, rh, true);
    const char *x = lane_sfx(v);
    const char *lt = lane_signed(v) ? "vcmplt" : "vcmpltu";
    int a = cg_use(F, lh), b = cg_use(F, rh), d = cg_use(F, dh);
    switch (op) {
    case CZ_P_EQ: E(F, "vcmpeq.%s %s, %s, %s", x, rn(d), rn(a), rn(b)); break;
    case CZ_P_NE: {
        E(F, "vcmpeq.%s %s, %s, %s", x, rn(d), rn(a), rn(b));
        int o = vec_ones(F);
        E(F, "vxor %s, %s, %s", rn(cg_use(F, dh)), rn(cg_use(F, dh)), rn(cg_use(F, o)));
        cg_free(F, o);
        break;
    }
    case CZ_P_LT: E(F, "%s.%s %s, %s, %s", lt, x, rn(d), rn(a), rn(b)); break;
    case CZ_P_GT: E(F, "%s.%s %s, %s, %s", lt, x, rn(d), rn(b), rn(a)); break;
    default: {                                            /* <= and >=: less (or greater) or equal */
        if (op == CZ_P_LE) E(F, "%s.%s %s, %s, %s", lt, x, rn(d), rn(a), rn(b));
        else E(F, "%s.%s %s, %s, %s", lt, x, rn(d), rn(b), rn(a));
        int t = cg_new_vec_handle(F);
        a = cg_use(F, lh); b = cg_use(F, rh); d = cg_use(F, dh);
        E(F, "vcmpeq.%s %s, %s, %s", x, rn(hreg(F, t)), rn(a), rn(b));
        E(F, "vor %s, %s, %s", rn(d), rn(d), rn(hreg(F, t)));
        cg_free(F, t);
        break;
    }
    }
    cg_pin(F, dh, false);
    cg_pin(F, lh, false);
    cg_pin(F, rh, false);
}

static bool is_cmp_op(int op) {
    return op == CZ_P_EQ || op == CZ_P_NE || op == CZ_P_LT || op == CZ_P_LE || op == CZ_P_GT || op == CZ_P_GE;
}

/* A compound assignment to a vector: v op= x. */
static int gen_vec_assign(fn *F, cz_node *n, bool discard) {
    cz_node *lhs = KID(n, 0), *rhs = KID(n, 1);
    const cz_type *lt = lhs->type;
    int op = vbop(n->op);
    bool shift = op == CZ_P_SHL || op == CZ_P_SHR;
    int rh = -1;
    if (!shift) { rh = gen_vec_h(F, rhs); cg_pin(F, rh, true); }
    addr a;
    addr_of(F, lhs, &a);
    if (a.base >= 0) cg_pin(F, a.base, true);
    if (a.idx >= 0) cg_pin(F, a.idx, true);
    int cur = cg_new_vec_handle(F);
    cg_pin(F, cur, true);
    do_load(F, lt, hreg(F, cur), &a);
    int rc = cg_use(F, cur);
    vec_arith(F, op, lt, rc, rc, shift ? rc : cg_use(F, rh), shift ? rhs->cv.i : 0);
    do_store(F, lt, rc, &a);
    addr_free(F, &a);
    if (rh >= 0) cg_free(F, rh);
    cg_pin(F, cur, false);
    if (discard) { cg_free(F, cur); return -1; }
    return cur;
}

static int gen_vec_h(fn *F, cz_node *n) {
    const cz_type *t = n->type;
    switch (n->kind) {
    case CZ_N_NAME: case CZ_N_INDEX: case CZ_N_MEMBER: case CZ_N_ARROW: case CZ_N_COMPOUND_LIT:
        return fp_load(F, n);
    case CZ_N_CONV: case CZ_N_CAST: {
        cz_node *k = KID(n, n->nkids - 1);
        if (k->type->kind == CZ_TY_VEC) return gen_vec_h(F, k);       /* the same bits */
        return vec_splat(F, k, t);
    }
    case CZ_N_UNARY: {
        cz_node *k = KID(n, 0);
        switch (n->op) {
        case CZ_P_STAR: return fp_load(F, n);
        case CZ_P_PLUS: return gen_vec_h(F, k);
        case CZ_P_MINUS: {
            int h = gen_vec_h(F, k), r = cg_use(F, h);
            E(F, "vneg.%s %s, %s", lane_sfx(t), rn(r), rn(r));
            return h;
        }
        default: {                                         /* ~ */
            int h = gen_vec_h(F, k);
            cg_pin(F, h, true);
            int o = vec_ones(F);
            int r = cg_use(F, h);
            E(F, "vxor %s, %s, %s", rn(r), rn(r), rn(cg_use(F, o)));
            cg_free(F, o);
            cg_pin(F, h, false);
            return h;
        }
        }
    }
    case CZ_N_BINARY: {
        if (n->op == CZ_P_COMMA) {
            gen_effect(F, KID(n, 0));
            return gen_vec_h(F, KID(n, 1));
        }
        cz_node *l = KID(n, 0), *r = KID(n, 1);
        if (n->op == CZ_P_SHL || n->op == CZ_P_SHR) {
            int h = gen_vec_h(F, l), rg = cg_use(F, h);
            vec_arith(F, n->op, t, rg, rg, rg, r->cv.i);
            return h;
        }
        int lh = gen_vec_h(F, l);
        int rh = gen_vec_h(F, r);
        if (is_cmp_op(n->op)) {
            cg_pin(F, lh, true);
            cg_pin(F, rh, true);
            int d = cg_new_vec_handle(F);
            vec_cmp(F, n->op, l->type, d, lh, rh);
            cg_free(F, lh);
            cg_free(F, rh);
            return d;
        }
        cg_pin(F, lh, true);
        cg_pin(F, rh, true);
        int rl = cg_use(F, lh), rr = cg_use(F, rh);
        vec_arith(F, n->op, t, rl, rl, rr, 0);
        cg_free(F, rh);
        cg_pin(F, lh, false);
        return lh;
    }
    case CZ_N_ASSIGN: return gen_fp_assign(F, n, -1, false);
    case CZ_N_COND: {
        cg_spill_all(F);
        int le = cg_label(F), lend = cg_label(F);
        int slot = cg_frame_alloc(F, 16, 16);
        cg_branch(F, KID(n, 0), false, le);
        for (int arm = 1; arm <= 2; arm++) {
            int h = gen_vec_h(F, KID(n, arm));
            E(F, "vst [sp + %d], %s", slot, rn(cg_use(F, h)));
            cg_free(F, h);
            if (arm == 1) { E(F, "jmp .L%d", lend); Lbl(F, le); }
        }
        Lbl(F, lend);
        int d = cg_new_vec_handle(F);
        E(F, "vld %s, [sp + %d]", rn(hreg(F, d)), slot);
        return d;
    }
    case CZ_N_CALL: {
        int off;
        return gen_call_x(F, n, -1, &off);
    }
    default:
        unsupported(F, n, "this vector expression");
        return cg_new_vec_handle(F);
    }
}

static bool vi_is(const cz_node *callee, const char *name) {
    return strlen(name) == callee->tok.len && memcmp(name, callee->tok.text, callee->tok.len) == 0;
}

/* vmin, vmax, vabs, ... (sema_expr.c): one or a few VM instructions each. */
static int gen_vec_intrinsic(fn *F, cz_node *n, int dst) {
    cz_node *cal = KID(n, 0);
    uint32_t na = n->nkids - 1;
    int h[3] = { -1, -1, -1 };
    for (uint32_t i = 0; i < na; i++) { h[i] = gen_vec_h(F, KID(n, i + 1)); cg_pin(F, h[i], true); }
    const cz_type *at = KID(n, 1)->type;                  /* the first argument's type, or (vselect) the mask's */
    if (vi_is(cal, "vselect")) at = KID(n, 2)->type;
    const cz_type *rt = n->type;
    const char *x = lane_sfx(at);
    bool fl = at->base->kind == CZ_TY_FLOAT, sg = lane_signed(at);
    int a = cg_use(F, h[0]);
    int b = na > 1 ? cg_use(F, h[1]) : -1, c = na > 2 ? cg_use(F, h[2]) : -1;
    bool scalar_int = false;
    int d = -1;
    if (vi_is(cal, "vsum") || vi_is(cal, "vhmin") || vi_is(cal, "vhmax")) {
        const char *op = vi_is(cal, "vsum") ? "add" : vi_is(cal, "vhmin") ? (sg ? "min" : "minu") : "max";
        if (fl) {
            d = cg_new_fp_handle(F);
            a = cg_use(F, h[0]);
            E(F, "vreduce.%s.%s %s, %s", op, x, rn(hreg(F, d)), rn(a));
        } else {
            int oh, r = out_reg(F, dst, -1, &oh);
            a = cg_use(F, h[0]);
            E(F, "vreduce.%s.%s %s, %s", op, x, rn(r), rn(a));
            cg_norm(F, r, rt);
            scalar_int = true;
            d = oh;
        }
    } else if (vi_is(cal, "vmask")) {
        int oh, r = out_reg(F, dst, -1, &oh);
        a = cg_use(F, h[0]);
        E(F, "vmovmsk.%s %s, %s", lane_isfx(at), rn(r), rn(a));
        scalar_int = true;
        d = oh;
    } else {
        d = cg_new_vec_handle(F);
        a = cg_use(F, h[0]);
        if (na > 1) b = cg_use(F, h[1]);
        if (na > 2) c = cg_use(F, h[2]);
        int rd = hreg(F, d);
        if (vi_is(cal, "vmin")) E(F, "%s.%s %s, %s, %s", fl || sg ? "vmin" : "vminu", x, rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vmax")) E(F, "%s.%s %s, %s, %s", fl || sg ? "vmax" : "vmaxu", x, rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vabs")) E(F, "vabs.%s %s, %s", x, rn(rd), rn(a));
        else if (vi_is(cal, "vsqrt")) E(F, "vsqrt.%s %s, %s", x, rn(rd), rn(a));
        else if (vi_is(cal, "vfma")) E(F, "vfma.%s %s, %s, %s, %s", x, rn(rd), rn(a), rn(b), rn(c));
        else if (vi_is(cal, "vselect")) E(F, "vsel %s, %s, %s, %s", rn(rd), rn(b), rn(c), rn(a));
        else if (vi_is(cal, "vshuffle")) E(F, "vperm %s, %s, %s", rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vzip_lo")) E(F, "vzip.lo.%s %s, %s, %s", x, rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vzip_hi")) E(F, "vzip.hi.%s %s, %s, %s", x, rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vunzip_even")) E(F, "vunzip.even.%s %s, %s, %s", x, rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vunzip_odd")) E(F, "vunzip.odd.%s %s, %s, %s", x, rn(rd), rn(a), rn(b));
        else if (vi_is(cal, "vtofloat")) E(F, "vcvt.itof.%s %s, %s", cz_sizeof(at->base) == 4 ? "w" : "l", rn(rd), rn(a));
        else if (vi_is(cal, "vtoint")) E(F, "vcvt.ftois.%s %s, %s", x, rn(rd), rn(a));
        else unsupported(F, n, "this vector function");
    }
    (void)scalar_int;
    for (uint32_t i = 0; i < na; i++) cg_free(F, h[i]);
    return d;
}

static int gen_fp_h(fn *F, cz_node *n) {
    const cz_type *t = n->type;
    if (t->kind == CZ_TY_VEC) return gen_vec_h(F, n);
    if (IS_CONST(n)) return fp_const(F, t, n->cv.f);
    switch (n->kind) {
    case CZ_N_NAME: case CZ_N_INDEX: case CZ_N_MEMBER: case CZ_N_ARROW: case CZ_N_COMPOUND_LIT:
        return fp_load(F, n);
    case CZ_N_CONV: case CZ_N_CAST: {
        cz_node *k = KID(n, n->nkids - 1);
        const cz_type *from = k->type;
        if (cg_is_fp(from)) {
            int h = gen_fp_h(F, k);
            fp_conv(F, h, from, t);
            return h;
        }
        if (cg_is_scalar_ty(from)) {
            int h = gen(F, k, -1);
            int r = cg_use(F, h);
            int d = cg_new_fp_handle(F);
            E(F, "cvt.%s.%s %s, %s", fx(t), signed_of(from) ? "l" : "lu", rn(hreg(F, d)), rn(r));
            cg_free(F, h);
            return d;
        }
        unsupported(F, n, "converting this type to a float");
        return fp_const(F, t, 0.0);
    }
    case CZ_N_UNARY: {
        cz_node *k = KID(n, 0);
        switch (n->op) {
        case CZ_P_STAR: return fp_load(F, n);
        case CZ_P_PLUS: return gen_fp_h(F, k);
        case CZ_P_MINUS: {
            int h = gen_fp_h(F, k);
            int r = cg_use(F, h);
            E(F, "fneg.%s %s, %s", fx(t), rn(r), rn(r));
            return h;
        }
        default: return gen_fp_incdec(F, n, false);
        }
    }
    case CZ_N_POSTFIX: return gen_fp_incdec(F, n, false);
    case CZ_N_BINARY: {
        if (n->op == CZ_P_COMMA) {
            gen_effect(F, KID(n, 0));
            return gen_fp_h(F, KID(n, 1));
        }
        int lh = gen_fp_h(F, KID(n, 0));
        int rh = gen_fp_h(F, KID(n, 1));
        cg_pin(F, lh, true);
        cg_pin(F, rh, true);
        int rl = cg_use(F, lh), rr = cg_use(F, rh);
        E(F, "%s.%s %s, %s, %s", fop(n->op), fx(t), rn(rl), rn(rl), rn(rr));
        cg_free(F, rh);
        cg_pin(F, lh, false);
        return lh;
    }
    case CZ_N_ASSIGN: return gen_fp_assign(F, n, -1, false);
    case CZ_N_COND: {
        cg_spill_all(F);
        int le = cg_label(F), lend = cg_label(F);
        int slot = slot_alloc(F);
        cg_branch(F, KID(n, 0), false, le);
        for (int arm = 1; arm <= 2; arm++) {
            int h = gen_fp_h(F, KID(n, arm));
            E(F, "fst.d [sp + %d], %s", slot, rn(cg_use(F, h)));
            cg_free(F, h);
            if (arm == 1) { E(F, "jmp .L%d", lend); Lbl(F, le); }
        }
        Lbl(F, lend);
        int d = cg_new_fp_handle(F);
        E(F, "fld.d %s, [sp + %d]", rn(hreg(F, d)), slot);
        slot_free(F, slot);
        return d;
    }
    case CZ_N_CALL: {
        int off;
        return gen_call_x(F, n, -1, &off);
    }
    default:
        unsupported(F, n, "this floating-point expression");
        return fp_const(F, t, 0.0);
    }
}

static int gen_fp(fn *F, cz_node *n, int dst) {
    int h = gen_fp_h(F, n);
    if (dst < 0) return h;
    if (dst >= R_V0) {
        E(F, "%s %s, %s", fp_movm(n->type), rn(dst), rn(cg_use(F, h)));
        cg_free(F, h);
        return -1;
    }
    unsupported(F, n, "a float in an integer register");
    cg_free(F, h);
    return -1;
}

/* ── Calls ───────────────────────────────────────────────────────────────── */

/* Does evaluating n change anything a later argument could read? */
static bool has_effect(const cz_node *n) {
    if (!n || n->kind == CZ_N_SIZEOF || n->kind == CZ_N_ALIGNOF) return false;
    if (n->kind == CZ_N_CALL || n->kind == CZ_N_ASSIGN || n->kind == CZ_N_POSTFIX) return true;
    if (n->kind == CZ_N_UNARY && (n->op == CZ_P_INC || n->op == CZ_P_DEC)) return true;
    for (uint32_t i = 0; i < n->nkids; i++)
        if (has_effect(n->kids[i])) return true;
    return false;
}

/* A value that nothing evaluated later can change: a constant, an address, a local whose address is not taken. */
static bool stable(const cz_node *n) {
    if (IS_CONST(n)) return true;
    switch (n->kind) {
    case CZ_N_NAME:
        return n->sym && n->sym->kind == CZ_SYM_VAR && (n->sym->storage == CZ_ST_LOCAL || n->sym->storage == CZ_ST_PARAM) &&
               !n->sym->addr_taken && cg_is_scalar_ty(n->type);
    case CZ_N_CONV: case CZ_N_CAST: return stable(n->kids[n->nkids - 1]) || n->kids[n->nkids - 1]->type->kind == CZ_TY_FUNC;
    case CZ_N_UNARY: return n->op == CZ_P_AMP && n->kids[0]->kind == CZ_N_NAME && n->kids[0]->sym &&
                            (n->kids[0]->sym->storage == CZ_ST_GLOBAL || n->kids[0]->sym->storage == CZ_ST_STATIC ||
                             n->kids[0]->sym->storage == CZ_ST_STATIC_LOCAL || n->kids[0]->sym->kind == CZ_SYM_FUNC);
    default: return false;
    }
}

static int gen_call(fn *F, cz_node *n, int dst) {
    int off;
    int h = gen_call_x(F, n, dst, &off);
    return h;
}

/* The extra arguments of a call of a variadic function: each becomes a 24-byte { kind, a, b } in a frame temporary
 * (08 section 8.7), in order; the result is the { items, count } the callee receives as its last parameter. */
static void gen_varargs(fn *F, cz_node *n, addr *out) {
    int nx = (int)n->nkids;
    int slots = frame_temp(F, (uint64_t)nx * CZ_VA_SIZE);
    int pair = frame_temp(F, 16);
    for (int i = 0; i < nx; i++) {
        cz_node *k = KID(n, i);
        int o = slots + i * CZ_VA_SIZE;
        int kind = cz_vararg_kind(k->type);
        if (kind == CZ_VA_FLOAT) {
            int h = gen_fp_h(F, k);
            addr d = { -1, -1, 0, o + 8 };
            do_store(F, &cz_t_f64, cg_use(F, h), &d);
            cg_free(F, h);
        } else if (kind == CZ_VA_STRING) {
            addr src;
            bool fresh;
            agg_of(F, k, &src, &fresh);
            addr d = { -1, -1, 0, o + 8 };
            copy_mem(F, &d, &src, 16);
        } else {
            int h = gen(F, k, -1);
            E(F, "st64 [sp + %d], %s", o + 8, rn(cg_use(F, h)));
            cg_free(F, h);
        }
        int t = cg_new_reg_handle(F);
        E(F, "li %s, %d", rn(hreg(F, t)), kind);
        E(F, "st64 [sp + %d], %s", o, rn(hreg(F, t)));
        if (kind != CZ_VA_STRING) {
            E(F, "li %s, 0", rn(hreg(F, t)));
            E(F, "st64 [sp + %d], %s", o + 16, rn(hreg(F, t)));
        }
        cg_free(F, t);
    }
    int t = cg_new_reg_handle(F);
    E(F, "addi %s, sp, %d", rn(hreg(F, t)), slots);
    E(F, "st64 [sp + %d], %s", pair, rn(hreg(F, t)));
    E(F, "li %s, %d", rn(hreg(F, t)), nx);
    E(F, "st64 [sp + %d], %s", pair + 8, rn(hreg(F, t)));
    cg_free(F, t);
    *out = (addr){ -1, -1, 0, pair };
}

/* A call of a [[builtin("name")]] function: one VM instruction (or two, for the traps). The names:
 *   mcopy mfill                    memory (dst, src or byte, n); the result is dst
 *   fsqrt                          float square root
 *   addt subt mult                 64-bit arithmetic that traps OVERFLOW (03 row E)
 *   trap_overflow                  traps OVERFLOW
 *   ald.W.O ast.W.O                atomic load and store, W = w (32 bits) or l (64), O = rlx acq rel sc
 *   axchg.W aadd.W aand.W aor.W axor.W acas.W     atomic read-modify-write; the old value is the result
 *   fence.O  wait  notify          03 §9 */
static bool bn_is(const char *nm, const char *s) { return strcmp(nm, s) == 0; }

static int gen_builtin(fn *F, cz_node *n, cz_sym *y, int dst) {
    char nm[40];
    if (y->builtinlen >= sizeof nm) { unsupported(F, n, "an unknown built-in"); return -1; }
    memcpy(nm, y->builtin, y->builtinlen);
    nm[y->builtinlen] = 0;
    char base[16];
    size_t bl = strcspn(nm, ".");
    if (bl >= sizeof base) bl = sizeof base - 1;
    memcpy(base, nm, bl);
    base[bl] = 0;
    int na = (int)n->nkids - 1;
    bool mc = bn_is(nm, "mcopy"), mf = bn_is(nm, "mfill");
    if ((mc || mf) && na == 3) {
        int h0 = gen(F, KID(n, 1), -1);
        int h1 = gen(F, KID(n, 2), -1);
        int h2 = gen(F, KID(n, 3), -1);
        cg_pin(F, h0, true);
        cg_pin(F, h1, true);
        cg_pin(F, h2, true);
        int r0 = cg_use(F, h0), r1 = cg_use(F, h1), r2 = cg_use(F, h2);
        E(F, "%s %s, %s, %s", mc ? "mcopy" : "mfill", rn(r0), rn(r1), rn(r2));
        cg_free(F, h1);
        cg_free(F, h2);
        cg_pin(F, h0, false);
        return finish(F, dst, h0);
    }
    if (bn_is(nm, "fsqrt") && na == 1 && cg_is_fp(n->type)) {
        int h = gen_fp_h(F, KID(n, 1));
        int r = cg_use(F, h);
        E(F, "fsqrt.%s %s, %s", fx(n->type), rn(r), rn(r));
        return h;
    }
    if ((bn_is(nm, "addt") || bn_is(nm, "subt") || bn_is(nm, "mult")) && na == 2) {
        int lh = gen(F, KID(n, 1), -1);
        int rh = gen(F, KID(n, 2), -1);
        cg_pin(F, lh, true);
        cg_pin(F, rh, true);
        int rl = cg_use(F, lh), rr = cg_use(F, rh), oh, d = out_reg(F, -1, lh, &oh);
        E(F, "%s %s, %s, %s", nm, rn(d), rn(rl), rn(rr));
        cg_pin(F, lh, false);
        if (oh != lh) cg_free(F, lh);
        cg_free(F, rh);
        return finish(F, dst, oh);
    }
    if (bn_is(nm, "trap_overflow") && na == 0) {
        int h = cg_new_reg_handle(F);
        E(F, "li %s, 0x4000000000000000", rn(hreg(F, h)));
        E(F, "addt %s, %s, %s", rn(hreg(F, h)), rn(hreg(F, h)), rn(hreg(F, h)));
        cg_free(F, h);
        return -1;
    }
    /* atomics */
    bool rmw = bn_is(base, "axchg") || bn_is(base, "aadd") || bn_is(base, "aand") || bn_is(base, "aor") || bn_is(base, "axor");
    if (bn_is(base, "fence") && na == 0) { E(F, "%s", nm); return -1; }
    if (bn_is(base, "ald") && na == 1) {
        int ph = gen(F, KID(n, 1), -1);
        cg_pin(F, ph, true);
        int rp = cg_use(F, ph);
        int d = cg_new_reg_handle(F);
        E(F, "%s %s, [%s]", nm, rn(hreg(F, d)), rn(rp));
        cg_free(F, ph);
        return finish(F, dst, d);
    }
    if (bn_is(base, "ast") && na == 2) {
        int ph = gen(F, KID(n, 1), -1);
        int vh = gen(F, KID(n, 2), -1);
        cg_pin(F, ph, true);
        cg_pin(F, vh, true);
        int rp = cg_use(F, ph), rv = cg_use(F, vh);
        E(F, "%s [%s], %s", nm, rn(rp), rn(rv));
        cg_free(F, ph);
        cg_free(F, vh);
        return -1;
    }
    if ((rmw && na == 2) || (bn_is(base, "notify") && na == 2)) {
        int ph = gen(F, KID(n, 1), -1);
        int vh = gen(F, KID(n, 2), -1);
        cg_pin(F, ph, true);
        cg_pin(F, vh, true);
        int rp = cg_use(F, ph), rv = cg_use(F, vh);
        int d = cg_new_reg_handle(F);
        E(F, "%s %s, [%s], %s", nm, rn(hreg(F, d)), rn(rp), rn(rv));
        cg_free(F, ph);
        cg_free(F, vh);
        return finish(F, dst, d);
    }
    if (bn_is(base, "acas") && na == 3) {
        int ph = gen(F, KID(n, 1), -1);
        int eh = gen(F, KID(n, 2), -1);
        int dh = gen(F, KID(n, 3), -1);
        cg_pin(F, ph, true);
        cg_pin(F, eh, true);
        cg_pin(F, dh, true);
        int re = own(F, eh), rp = cg_use(F, ph), rd = cg_use(F, dh);
        E(F, "%s %s, [%s], %s", nm, rn(re), rn(rp), rn(rd));
        cg_free(F, ph);
        cg_free(F, dh);
        cg_pin(F, eh, false);
        return finish(F, dst, eh);
    }
    if (bn_is(base, "wait") && na == 3) {
        int ph = gen(F, KID(n, 1), -1);
        int vh = gen(F, KID(n, 2), -1);
        int th = gen(F, KID(n, 3), -1);
        cg_pin(F, ph, true);
        cg_pin(F, vh, true);
        cg_pin(F, th, true);
        int rp = cg_use(F, ph), rv = cg_use(F, vh), rt = cg_use(F, th);
        int d = cg_new_reg_handle(F);
        E(F, "wait %s, [%s], %s, %s", rn(hreg(F, d)), rn(rp), rn(rv), rn(rt));
        cg_free(F, ph);
        cg_free(F, vh);
        cg_free(F, th);
        return finish(F, dst, d);
    }
    unsupported(F, n, "an unknown built-in or one called with the wrong arguments");
    return -1;
}

/* A call. The result is a handle (integer or float), -1 for void or when it went to dst, or for an
 * aggregate result its place in the frame (*aggoff). */
static int gen_call_x(fn *F, cz_node *n, int dst, int *aggoff) {
    cz_node *callee = KID(n, 0);
    uint32_t nargs = n->nkids - 1;
    cz_sym *direct = NULL;
    *aggoff = -1;
    if (callee->kind == CZ_N_NAME && callee->type->kind == CZ_TY_VOID) return gen_vec_intrinsic(F, n, dst);
    if (callee->kind == CZ_N_CONV && callee->kids[0]->kind == CZ_N_NAME && callee->kids[0]->sym && callee->kids[0]->sym->builtin)
        return gen_builtin(F, n, callee->kids[0]->sym, dst);
    unsigned saved_reserved = F->reserved;
    if (callee->kind == CZ_N_CONV && callee->kids[0]->kind == CZ_N_NAME && callee->kids[0]->sym &&
        callee->kids[0]->sym->kind == CZ_SYM_FUNC) direct = callee->kids[0]->sym;
    cz_type *ft = callee->type->base;
    if (nargs != ft->nparams) {
        unsupported(F, n, "a call with a different number of arguments than parameters (variadic functions)");
        return -1;
    }
    argloc *loc = nargs ? calloc(nargs, sizeof *loc) : NULL;
    abisum sum;
    cg_abi(ft, loc, &sum);
    F->has_call = true;
    int *slots = nargs ? calloc(nargs, sizeof *slots) : NULL;     /* parked scalar or float arguments */
    int64_t *offs = nargs ? calloc(nargs, sizeof *offs) : NULL;   /* aggregate arguments in the frame */
    int fslot = -1;
    int resoff = -1;
    if (sum.ret.cls == AC_MEM || sum.ret.cls == AC_PAIR) resoff = frame_temp(F, cz_sizeof(ft->base));
    /* 1. everything complicated is computed first and parked in the frame */
    if (!direct) {
        int h = gen(F, callee, -1);
        own(F, h);
        spill(F, h);
        fslot = F->t[h].slot;
        F->t[h].st = T_FREE;                   /* keep the slot; it is freed below */
    }
    /* Arguments are evaluated left to right: those up to the last one with side effects are computed
     * and parked in the frame (unless nothing can change them); the rest are computed straight into place. */
    int last = -1;
    for (uint32_t i = 0; i < nargs; i++) if (has_effect(KID(n, i + 1))) last = (int)i;
    for (uint32_t i = 0; i < nargs; i++) {
        cz_node *a = KID(n, i + 1);
        slots[i] = -1;
        offs[i] = -1;
        switch (loc[i].cls) {
        case AC_INT:
            if ((int)i > last || stable(a)) continue;
            {
                int h = gen(F, a, -1);
                own(F, h);
                spill(F, h);
                slots[i] = F->t[h].slot;
                F->t[h].st = T_FREE;
            }
            break;
        case AC_FP:
            if ((int)i > last || IS_CONST(a)) continue;
            {
                int h = gen_fp_h(F, a);
                own(F, h);
                spill(F, h);
                slots[i] = F->t[h].slot;
                F->t[h].st = T_FREE;
            }
            break;
        case AC_PAIR:
            if ((int)i > last && cz_sizeof(a->type) % 8 == 0) continue;
            offs[i] = agg_frame(F, a, true);
            break;
        default:                                /* AC_MEM: the callee gets its own copy */
            offs[i] = agg_frame(F, a, true);
            break;
        }
    }
    cg_spill_all(F);
    /* 2. stack arguments, then register arguments */
    for (uint32_t i = 0; i < nargs; i++) {
        if (loc[i].reg >= 0) continue;
        cz_node *a = KID(n, i + 1);
        int so = loc[i].stack;
        switch (loc[i].cls) {
        case AC_INT: {
            int t = cg_new_reg_handle(F), r = F->t[t].reg;
            if (slots[i] >= 0) { E(F, "ld64 %s, [sp + %d]", rn(r), slots[i]); slot_free(F, slots[i]); }
            else gen(F, a, r);
            E(F, "st64 [sp + %d], %s", so, rn(r));
            cg_free(F, t);
            break;
        }
        case AC_FP: {
            int h;
            if (slots[i] >= 0) {
                h = new_fh(F, a->type);
                E(F, "%s %s, [sp + %d]", fp_ldm(a->type), rn(hreg(F, h)), slots[i]);
                slot_free(F, slots[i]);
            } else h = gen_fp_h(F, a);
            E(F, "%s [sp + %d], %s", fp_stm(a->type), so, rn(cg_use(F, h)));
            cg_free(F, h);
            break;
        }
        case AC_PAIR: {
            addr s, d = { -1, -1, 0, so };
            bool f;
            uint64_t sz = cz_sizeof(a->type);
            if (offs[i] >= 0) s = (addr){ -1, -1, 0, offs[i] };
            else agg_of(F, a, &s, &f);
            copy_mem(F, &d, &s, sz);
            break;
        }
        default: {
            int t = cg_new_reg_handle(F), r = F->t[t].reg;
            E(F, "addi %s, sp, %lld", rn(r), (long long)offs[i]);
            E(F, "st64 [sp + %d], %s", so, rn(r));
            cg_free(F, t);
            break;
        }
        }
    }
    if (sum.ret.cls == AC_MEM) {
        E(F, "addi a0, sp, %d", resoff);
        F->reserved |= 1u << R_A0;
    }
    for (uint32_t i = 0; i < nargs; i++) {
        if (loc[i].reg < 0) continue;
        cz_node *a = KID(n, i + 1);
        int r = loc[i].reg;
        switch (loc[i].cls) {
        case AC_INT:
            if (slots[i] >= 0) { E(F, "ld64 %s, [sp + %d]", rn(r), slots[i]); slot_free(F, slots[i]); }
            else gen(F, a, r);
            F->reserved |= 1u << r;
            break;
        case AC_FP: {
            int v = R_V0 + r;
            if (slots[i] >= 0) { E(F, "%s %s, [sp + %d]", fp_ldm(a->type), rn(v), slots[i]); slot_free(F, slots[i]); }
            else {
                int h = gen_fp_h(F, a);
                E(F, "%s %s, %s", fp_movm(a->type), rn(v), rn(cg_use(F, h)));
                cg_free(F, h);
            }
            break;
        }
        case AC_PAIR: {
            int nw = loc[i].nreg;
            unsigned bits = 1u << r;
            if (nw == 2) bits |= 1u << (r + 1);
            F->reserved |= bits;
            addr s;
            bool f;
            if (offs[i] >= 0) s = (addr){ -1, -1, 0, offs[i] };
            else agg_of(F, a, &s, &f);
            addr_simple(F, &s, 16);
            if (s.base >= 0) cg_pin(F, s.base, true);
            int rb = s.base >= 0 ? cg_use(F, s.base) : R_SP;
            char m[80];
            for (int w = 0; w < nw; w++) {
                mem_text(m, sizeof m, rb, -1, 0, s.disp + 8 * w);
                E(F, "ld64 %s, %s", rn(r + w), m);
            }
            addr_free(F, &s);
            break;
        }
        default:
            E(F, "addi %s, sp, %lld", rn(r), (long long)offs[i]);
            F->reserved |= 1u << r;
            break;
        }
    }
    int callr = -1;
    if (!direct) {
        callr = R_T0;
        E(F, "ld64 t0, [sp + %d]", fslot);
        slot_free(F, fslot);
    }
    F->reserved = saved_reserved;
    if (direct) {
        cgsym *c = symcg(direct);
        if (direct->module) E(F, "hcall %s", c->label);
        else E(F, "call %s", c->label);
    } else E(F, "callr %s", rn(callr));
    free(loc);
    free(slots);
    free(offs);
    switch (sum.ret.cls) {
    case AC_VOID: return -1;
    case AC_PAIR:
        E(F, "st64 [sp + %d], a0", resoff);
        if (sum.ret.nreg == 2) E(F, "st64 [sp + %d], a1", resoff + 8);
        *aggoff = resoff;
        return -1;
    case AC_MEM:
        *aggoff = resoff;
        return -1;
    case AC_FP: {
        int h = new_fh(F, ft->base);
        E(F, "%s %s, v0", fp_movm(ft->base), rn(hreg(F, h)));
        return h;
    }
    default: break;
    }
    if (direct && direct->module) cg_norm(F, R_A0, ft->base);
    if (dst >= 0) {
        if (dst >= R_S0 && dst <= R_S5) sreg_written(F, dst);
        if (dst != R_A0) E(F, "mov %s, a0", rn(dst));
        return -1;
    }
    int h = h_new(F);
    F->t[h] = (ctmp){ T_REG, R_A0, false, false, 0 };
    F->owner[R_A0] = h;
    return h;
}

/* ── Expressions ─────────────────────────────────────────────────────────── */

static int finish(fn *F, int dst, int h) {
    if (dst < 0) return h;
    cg_mov_to(F, dst, h);
    return -1;
}

static int load_const(fn *F, int64_t v, int dst) {
    int oh, d = out_reg(F, dst, -1, &oh);
    E(F, "li %s, %lld", rn(d), (long long)v);
    return oh;
}

/* The value of the variable y, as a handle (or in dst). */
static int load_var(fn *F, cz_node *n, int dst) {
    cz_sym *y = n->sym;
    cgsym *c = symcg(y);
    if (!c || c->kind == CG_NONE) { unsupported(F, n, "this name"); return load_const(F, 0, dst); }
    if (c->kind == CG_SREG) {
        if (dst >= 0) {
            if (dst != c->reg) {
                if (dst >= R_S0 && dst <= R_S5) sreg_written(F, dst);
                E(F, "mov %s, %s", rn(dst), rn(c->reg));
            }
            return -1;
        }
        return h_borrow(F, c->reg);
    }
    addr a = { -1, -1, 0, 0 };
    if (c->kind == CG_FRAME) a.disp = c->off;
    else {
        int oh, d = out_reg(F, dst, -1, &oh);
        E(F, "lga %s, %s", rn(d), c->label);
        a.base = oh >= 0 ? oh : -2;
        if (oh < 0) {
            /* dst holds the address: load through it */
            char m[40];
            mem_text(m, sizeof m, d, -1, 0, 0);
            E(F, "%s %s, %s", ldm(size_of_acc(n->type), signed_of(n->type), false), rn(d), m);
            return -1;
        }
    }
    if (dst >= 0) {
        do_load(F, n->type, dst, &a);
        addr_free(F, &a);
        return -1;
    }
    int oh;
    int d;
    if (a.base >= 0) {
        d = out_reg(F, -1, a.base, &oh);
        a.disp = a.disp;
        cg_pin(F, a.base, true);
        do_load(F, n->type, d, &a);
        if (oh != a.base) cg_free(F, a.base);
        cg_pin(F, oh, false);
        return oh;
    }
    d = out_reg(F, -1, -1, &oh);
    do_load(F, n->type, d, &a);
    return oh;
}

static const char *cmp_set(int op, bool sg, bool *swap) {
    *swap = false;
    switch (op) {
    case CZ_P_EQ: return "seq";
    case CZ_P_NE: return "sne";
    case CZ_P_LT: return sg ? "slt" : "sltu";
    case CZ_P_LE: return sg ? "sle" : "sleu";
    case CZ_P_GT: *swap = true; return sg ? "slt" : "sltu";
    default: *swap = true; return sg ? "sle" : "sleu";
    }
}

static bool is_cmp(int op) {
    return op == CZ_P_LT || op == CZ_P_GT || op == CZ_P_LE || op == CZ_P_GE || op == CZ_P_EQ || op == CZ_P_NE;
}

static int gen_str_compare(fn *F, cz_node *n, int dst) {
    cz_node *l = KID(n, 0), *r = KID(n, 1);
    int64_t lo = agg_frame(F, l, has_effect(r));
    int64_t ro = agg_frame(F, r, false);
    bool eq = n->op == CZ_P_EQ || n->op == CZ_P_NE;
    if (eq) F->g->need_streq = true;
    else F->g->need_strcmp = true;
    F->has_call = true;
    cg_spill_all(F);
    E(F, "ld64 a0, [sp + %lld]", (long long)lo);
    E(F, "ld64 a1, [sp + %lld]", (long long)lo + 8);
    E(F, "ld64 a2, [sp + %lld]", (long long)ro);
    E(F, "ld64 a3, [sp + %lld]", (long long)ro + 8);
    E(F, "call %s", eq ? "cz__streq" : "cz__strcmp");
    int h = h_new(F);
    F->t[h] = (ctmp){ T_REG, R_A0, false, false, 0 };
    F->owner[R_A0] = h;
    int oh, d = out_reg(F, dst, h, &oh);
    switch (n->op) {
    case CZ_P_EQ: if (d != R_A0) E(F, "mov %s, a0", rn(d)); break;
    case CZ_P_NE: E(F, "seqi %s, a0, 0", rn(d)); break;
    case CZ_P_LT: E(F, "slti %s, a0, 0", rn(d)); break;
    case CZ_P_LE: E(F, "slti %s, a0, 1", rn(d)); break;
    case CZ_P_GT: E(F, "sgti %s, a0, 0", rn(d)); break;
    default: E(F, "sgti %s, a0, -1", rn(d)); break;
    }
    if (oh != h) cg_free(F, h);
    return oh;
}

static int gen_compare(fn *F, cz_node *n, int dst) {
    cz_node *l = KID(n, 0), *r = KID(n, 1);
    const cz_type *t = l->type;
    if (t->kind == CZ_TY_STRING) return gen_str_compare(F, n, dst);
    if (cg_is_fp(t)) return gen_fp_compare(F, n, dst);
    if (!cg_is_scalar_ty(t) && t->kind != CZ_TY_NULL) { unsupported(F, n, "comparing this type"); return load_const(F, 0, dst); }
    bool sg = signed_of(t);
    int op = n->op;
    int lh = gen(F, l, -1);
    if (IS_CONST(r) && fits(r->cv.i, 16) && (op == CZ_P_EQ || op == CZ_P_NE || (sg && (op == CZ_P_LT || op == CZ_P_GT)) ||
                                              (!sg && op == CZ_P_LT && r->cv.i >= 0))) {
        int rl = cg_use(F, lh), oh, d = out_reg(F, dst, lh, &oh);
        const char *m = op == CZ_P_EQ ? "seqi" : op == CZ_P_NE ? "snei" : op == CZ_P_LT ? (sg ? "slti" : "sltui") : "sgti";
        E(F, "%s %s, %s, %lld", m, rn(d), rn(rl), (long long)r->cv.i);
        if (oh != lh) cg_free(F, lh);
        return oh;
    }
    int rh = gen(F, r, -1);
    cg_pin(F, lh, true);
    cg_pin(F, rh, true);
    int rl = cg_use(F, lh), rr = cg_use(F, rh), oh, d = out_reg(F, dst, lh, &oh);
    bool swap;
    const char *m = cmp_set(op, sg, &swap);
    if (op == CZ_P_GE || op == CZ_P_GT) swap = true; else swap = false;
    /* a > b is b < a; a >= b is b <= a */
    if (op == CZ_P_GT) m = sg ? "slt" : "sltu";
    if (op == CZ_P_GE) m = sg ? "sle" : "sleu";
    E(F, "%s %s, %s, %s", m, rn(d), rn(swap ? rr : rl), rn(swap ? rl : rr));
    cg_pin(F, lh, false);
    if (oh != lh) cg_free(F, lh);
    cg_free(F, rh);
    return oh;
}

/* d = rl <bop> rr for integers of type ct (normalized in, normalized out). */
static void emit_op(fn *F, int bop, const cz_type *ct, int d, int rl, int rr) {
    unsigned bits = bits_of(ct);
    bool sg = signed_of(ct);
    bool shift = bop == CZ_P_SHL || bop == CZ_P_SHR;
    const char *m;
    switch (bop) {
    case CZ_P_PLUS: m = "add"; break;
    case CZ_P_MINUS: m = "sub"; break;
    case CZ_P_STAR: m = "mul"; break;
    case CZ_P_SLASH: m = sg ? "div" : "divu"; break;
    case CZ_P_PERCENT: m = sg ? "rem" : "remu"; break;
    case CZ_P_AMP: m = "and"; break;
    case CZ_P_PIPE: m = "or"; break;
    case CZ_P_CARET: m = "xor"; break;
    case CZ_P_SHL: m = "shl"; break;
    default: m = sg ? "sar" : "shr"; break;
    }
    if (shift && bits < 64) {
        int t = cg_new_reg_handle(F), rt = F->t[t].reg;
        E(F, "andi %s, %s, %u", rn(rt), rn(rr), bits - 1);
        E(F, "%s %s, %s, %s", m, rn(d), rn(rl), rn(rt));
        cg_free(F, t);
    } else {
        E(F, "%s %s, %s, %s", m, rn(d), rn(rl), rn(rr));
    }
    if (bits < 64 && (bop == CZ_P_PLUS || bop == CZ_P_MINUS || bop == CZ_P_STAR || bop == CZ_P_SHL || bop == CZ_P_SLASH))
        cg_norm(F, d, ct);
}

static int gen_arith(fn *F, cz_node *n, int dst) {
    int op = n->op;
    cz_node *l = KID(n, 0), *r = KID(n, 1);
    const cz_type *t = n->type;
    unsigned bits = bits_of(t);
    bool sg = signed_of(t);
    bool shift = op == CZ_P_SHL || op == CZ_P_SHR;
    const char *ri_m = NULL;
    switch (op) {
    case CZ_P_PLUS: case CZ_P_MINUS: ri_m = "addi"; break;
    case CZ_P_STAR: ri_m = "muli"; break;
    case CZ_P_AMP: ri_m = "andi"; break;
    case CZ_P_PIPE: ri_m = "ori"; break;
    case CZ_P_CARET: ri_m = "xori"; break;
    case CZ_P_SHL: ri_m = "shli"; break;
    case CZ_P_SHR: ri_m = sg ? "sari" : "shri"; break;
    default: break;
    }
    int lh = gen(F, l, -1);
    bool wrap = bits < 64 && (op == CZ_P_PLUS || op == CZ_P_MINUS || op == CZ_P_STAR || op == CZ_P_SHL);
    if (IS_CONST(r) && ri_m) {
        int64_t c = r->cv.i;
        if (shift) c &= (int64_t)bits - 1;
        else if (op == CZ_P_MINUS) c = wneg(c);
        if (fits(c, 16) && !(op == CZ_P_SHR && false)) {
            int rl = cg_use(F, lh), oh, d = out_reg(F, dst, lh, &oh);
            E(F, "%s %s, %s, %lld", ri_m, rn(d), rn(rl), (long long)c);
            if (wrap) cg_norm(F, d, t);
            if (oh != lh) cg_free(F, lh);
            return oh;
        }
    }
    int rh = gen(F, r, -1);
    cg_pin(F, lh, true);
    cg_pin(F, rh, true);
    int rl = cg_use(F, lh), rr = cg_use(F, rh), oh, d = out_reg(F, dst, lh, &oh);
    emit_op(F, op, t, d, rl, rr);
    cg_pin(F, lh, false);
    if (oh != lh) cg_free(F, lh);
    cg_free(F, rh);
    return oh;
}

static int gen_ptr_arith(fn *F, cz_node *n, int dst) {
    int op = n->op;
    cz_node *l = KID(n, 0), *r = KID(n, 1);
    bool lp = l->type->kind == CZ_TY_PTR, rp = r->type->kind == CZ_TY_PTR;
    if (lp && rp) {                       /* ptr - ptr */
        uint64_t es = cz_sizeof(l->type->base);
        int lh = gen(F, l, -1), rh = gen(F, r, -1);
        cg_pin(F, lh, true);
        cg_pin(F, rh, true);
        int rl = cg_use(F, lh), rr = cg_use(F, rh), oh, d = out_reg(F, dst, lh, &oh);
        E(F, "sub %s, %s, %s", rn(d), rn(rl), rn(rr));
        if (es > 1) {
            if (pow2(es)) E(F, "sari %s, %s, %d", rn(d), rn(d), ilog2(es));
            else {
                int t = cg_new_reg_handle(F);
                E(F, "li %s, %llu", rn(F->t[t].reg), (unsigned long long)es);
                E(F, "div %s, %s, %s", rn(d), rn(d), rn(F->t[t].reg));
                cg_free(F, t);
            }
        }
        cg_pin(F, lh, false);
        if (oh != lh) cg_free(F, lh);
        cg_free(F, rh);
        return oh;
    }
    cz_node *p = lp ? l : r, *ix = lp ? r : l;
    uint64_t es = cz_sizeof(p->type->base);
    int ph = gen(F, p, -1);
    if (IS_CONST(ix)) {
        int64_t c = wmul(ix->cv.i, (int64_t)es);
        if (op == CZ_P_MINUS) c = wneg(c);
        int rp_ = cg_use(F, ph), oh, d = out_reg(F, dst, ph, &oh);
        if (fits(c, 16)) E(F, "addi %s, %s, %lld", rn(d), rn(rp_), (long long)c);
        else {
            int t = cg_new_reg_handle(F);
            E(F, "li %s, %lld", rn(F->t[t].reg), (long long)c);
            E(F, "add %s, %s, %s", rn(d), rn(rp_), rn(F->t[t].reg));
            cg_free(F, t);
        }
        if (oh != ph) cg_free(F, ph);
        return oh;
    }
    cg_pin(F, ph, true);
    int ih = gen(F, ix, -1);
    cg_pin(F, ih, true);
    int rp_ = cg_use(F, ph), ri = cg_use(F, ih), oh, d = out_reg(F, dst, ph, &oh);
    if (op == CZ_P_PLUS && (es == 1 || es == 2 || es == 4 || es == 8)) {
        if (es == 1) E(F, "add %s, %s, %s", rn(d), rn(rp_), rn(ri));
        else E(F, "leax %s, [%s + %s<<%d]", rn(d), rn(rp_), rn(ri), ilog2(es));
    } else {
        int t = cg_new_reg_handle(F), rt = F->t[t].reg;
        if (es == 1) E(F, "mov %s, %s", rn(rt), rn(ri));
        else if (pow2(es)) E(F, "shli %s, %s, %d", rn(rt), rn(ri), ilog2(es));
        else if (fits((int64_t)es, 16)) E(F, "muli %s, %s, %llu", rn(rt), rn(ri), (unsigned long long)es);
        else {
            E(F, "li %s, %llu", rn(rt), (unsigned long long)es);
            E(F, "mul %s, %s, %s", rn(rt), rn(ri), rn(rt));
        }
        E(F, "%s %s, %s, %s", op == CZ_P_PLUS ? "add" : "sub", rn(d), rn(rp_), rn(rt));
        cg_free(F, t);
    }
    cg_pin(F, ph, false);
    cg_pin(F, ih, false);
    if (oh != ph) cg_free(F, ph);
    cg_free(F, ih);
    return oh;
}

/* Branch on n: jump to label if n is true (sense) or false (!sense). */
void cg_branch(fn *F, cz_node *n, bool sense, int label) {
    if (IS_CONST(n) && cg_is_scalar_ty(n->type)) {
        bool v = n->cv.i != 0;
        if (v == sense) E(F, "jmp .L%d", label);
        return;
    }
    if (n->kind == CZ_N_UNARY && n->op == CZ_P_NOT) {
        cg_branch(F, KID(n, 0), !sense, label);
        return;
    }
    if (n->kind == CZ_N_LOGICAL) {
        bool andand = n->op == CZ_P_ANDAND;
        if (andand == sense) {              /* both must hold: skip if the first fails */
            int skip = cg_label(F);
            cg_branch(F, KID(n, 0), !sense, skip);
            cg_branch(F, KID(n, 1), sense, label);
            Lbl(F, skip);
        } else {
            cg_branch(F, KID(n, 0), sense, label);
            cg_branch(F, KID(n, 1), sense, label);
        }
        return;
    }
    if (n->kind == CZ_N_BINARY && is_cmp(n->op) && cg_is_scalar_ty(KID(n, 0)->type)) {
        cz_node *l = KID(n, 0), *r = KID(n, 1);
        bool sg = signed_of(l->type);
        int op = n->op;
        if (!sense) {
            switch (op) {
            case CZ_P_EQ: op = CZ_P_NE; break;
            case CZ_P_NE: op = CZ_P_EQ; break;
            case CZ_P_LT: op = CZ_P_GE; break;
            case CZ_P_GE: op = CZ_P_LT; break;
            case CZ_P_GT: op = CZ_P_LE; break;
            default: op = CZ_P_GT; break;
            }
        }
        int lh = gen(F, l, -1);
        if (IS_CONST(r) && r->cv.i >= -128 && r->cv.i <= 127 &&
            (op == CZ_P_EQ || op == CZ_P_NE || sg || ((op == CZ_P_LT || op == CZ_P_GE) && r->cv.i >= 0))) {
            const char *m;
            switch (op) {
            case CZ_P_EQ: m = "beqi"; break;
            case CZ_P_NE: m = "bnei"; break;
            case CZ_P_LT: m = sg ? "blti" : "bltui"; break;
            case CZ_P_LE: m = "blei"; break;
            case CZ_P_GT: m = "bgti"; break;
            default: m = sg ? "bgei" : "bgeui"; break;
            }
            E(F, "%s %s, %lld, .L%d", m, rn(cg_use(F, lh)), (long long)r->cv.i, label);
            cg_free(F, lh);
            return;
        }
        int rh = gen(F, r, -1);
        cg_pin(F, lh, true);
        cg_pin(F, rh, true);
        int rl = cg_use(F, lh), rr = cg_use(F, rh);
        const char *m;
        switch (op) {
        case CZ_P_EQ: m = "beq"; break;
        case CZ_P_NE: m = "bne"; break;
        case CZ_P_LT: m = sg ? "blt" : "bltu"; break;
        case CZ_P_LE: m = sg ? "ble" : "bleu"; break;
        case CZ_P_GT: m = sg ? "bgt" : "bgtu"; break;
        default: m = sg ? "bge" : "bgeu"; break;
        }
        E(F, "%s %s, %s, .L%d", m, rn(rl), rn(rr), label);
        cg_free(F, lh);
        cg_free(F, rh);
        return;
    }
    if (cg_is_fp(n->type)) {
        int h = fp_truth(F, n, -1);
        E(F, "%s %s, .L%d", sense ? "bnz" : "bz", rn(cg_use(F, h)), label);
        cg_free(F, h);
        return;
    }
    if (!cg_is_scalar_ty(n->type)) {
        unsupported(F, n, "a condition of this type");
        return;
    }
    int h = gen(F, n, -1);
    E(F, "%s %s, .L%d", sense ? "bnz" : "bz", rn(cg_use(F, h)), label);
    cg_free(F, h);
}

static int gen_logical_value(fn *F, cz_node *n, int dst) {
    cg_spill_all(F);
    int lf = cg_label(F), le = cg_label(F);
    cg_branch(F, n, false, lf);
    int oh, d = out_reg(F, dst, -1, &oh);
    E(F, "li %s, 1", rn(d));
    E(F, "jmp .L%d", le);
    Lbl(F, lf);
    E(F, "li %s, 0", rn(d));
    Lbl(F, le);
    return oh;
}

static int gen_cond(fn *F, cz_node *n, int dst) {
    cg_spill_all(F);
    int le = cg_label(F), lend = cg_label(F);
    bool value = n->type->kind != CZ_TY_VOID;
    if (value && !cg_is_scalar_ty(n->type)) { unsupported(F, n, "a '?:' of this type"); return load_const(F, 0, dst); }
    int slot = value ? slot_alloc(F) : 0;
    cg_branch(F, KID(n, 0), false, le);
    for (int arm = 1; arm <= 2; arm++) {
        if (value) {
            int h = gen(F, KID(n, arm), -1);
            E(F, "st64 [sp + %d], %s", slot, rn(cg_use(F, h)));
            cg_free(F, h);
        } else gen_effect(F, KID(n, arm));
        if (arm == 1) {
            E(F, "jmp .L%d", lend);
            Lbl(F, le);
        }
    }
    Lbl(F, lend);
    if (!value) return -1;
    int oh, d = out_reg(F, dst, -1, &oh);
    E(F, "ld64 %s, [sp + %d]", rn(d), slot);
    slot_free(F, slot);
    return oh;
}

/* ── Bit-fields ──────────────────────────────────────────────────────────── */

/* A bit-field lives in a storage unit of its declared type (the member's offset is the unit's), from bit
 * bit_off up (little endian). Reading loads the unit and shifts the field out; writing is a
 * read-modify-write of the unit. */
static const cz_member *bf_of(const cz_node *n) {
    if ((n->kind == CZ_N_MEMBER || n->kind == CZ_N_ARROW) && n->aux && ((const cz_member *)n->aux)->is_bit) return n->aux;
    return NULL;
}

static const cz_type *unit_ty(const cz_type *t) {
    switch (cz_sizeof(t)) {
    case 1: return &cz_t_u8;
    case 2: return &cz_t_u16;
    case 4: return &cz_t_u32;
    default: return &cz_t_u64;
    }
}

/* The field in the low w bits of reg (the rest is unspecified) becomes a normalized value of type t. */
static void bf_ext(fn *F, int reg, const cz_type *t, unsigned w) {
    if (w >= 64) return;
    E(F, "shli %s, %s, %u", rn(reg), rn(reg), 64 - w);
    E(F, "%s %s, %s, %u", signed_of(t) ? "sari" : "shri", rn(reg), rn(reg), 64 - w);
}

static void bf_load(fn *F, const cz_type *t, unsigned off, unsigned w, int dst, addr *a) {
    do_load(F, unit_ty(t), dst, a);
    unsigned left = 64 - off - w;
    if (left) E(F, "shli %s, %s, %u", rn(dst), rn(dst), left);
    if (w < 64) E(F, "%s %s, %s, %u", signed_of(t) ? "sari" : "shri", rn(dst), rn(dst), 64 - w);
}

/* Put the low w bits of handle sh into the field. sh is unchanged. */
static void bf_store(fn *F, const cz_type *t, unsigned off, unsigned w, int sh, addr *a) {
    cg_pin(F, sh, true);
    int uh = cg_new_reg_handle(F);
    cg_pin(F, uh, true);
    do_load(F, unit_ty(t), hreg(F, uh), a);
    int mh = cg_new_reg_handle(F);
    cg_pin(F, mh, true);
    uint64_t mask = (w >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << w) - 1)) << off;
    E(F, "li %s, %lld", rn(hreg(F, mh)), (long long)~mask);
    E(F, "and %s, %s, %s", rn(hreg(F, uh)), rn(hreg(F, uh)), rn(hreg(F, mh)));
    int rs = cg_use(F, sh);
    unsigned l = 64 - w, r = 64 - w - off;
    if (l) {
        E(F, "shli %s, %s, %u", rn(hreg(F, mh)), rn(rs), l);
        if (r) E(F, "shri %s, %s, %u", rn(hreg(F, mh)), rn(hreg(F, mh)), r);
    } else E(F, "mov %s, %s", rn(hreg(F, mh)), rn(rs));
    E(F, "or %s, %s, %s", rn(hreg(F, uh)), rn(hreg(F, uh)), rn(hreg(F, mh)));
    do_store(F, unit_ty(t), hreg(F, uh), a);
    cg_free(F, mh);
    cg_free(F, uh);
    cg_pin(F, sh, false);
}

/* Load the place lhs (type t) from a into reg; a bit-field is extracted. */
static void ld_place(fn *F, const cz_node *lhs, const cz_type *t, int reg, addr *a) {
    const cz_member *bf = bf_of(lhs);
    if (bf) bf_load(F, t, bf->bit_off, bf->bit_width, reg, a);
    else do_load(F, t, reg, a);
}

/* Store handle h into the place lhs at a. For a bit-field h is first cut to the field's width (so that
 * the value of an assignment expression is right). */
static void st_place(fn *F, const cz_node *lhs, const cz_type *t, int h, addr *a) {
    const cz_member *bf = bf_of(lhs);
    if (bf) {
        int r = own(F, h);
        bf_ext(F, r, t, bf->bit_width);
        bf_store(F, t, bf->bit_off, bf->bit_width, h, a);
    } else {
        cg_pin(F, h, true);
        do_store(F, t, cg_use(F, h), a);
    }
}

/* Store the value h into the place a; the value stays in h. */
static void store_to(fn *F, cz_node *lhs, int h, int dstsreg) {
    (void)dstsreg;
    addr a;
    cg_pin(F, h, true);
    addr_of(F, lhs, &a);
    st_place(F, lhs, lhs->type, h, &a);
    addr_free(F, &a);
    cg_pin(F, h, false);
}

static int sreg_of(const cz_node *lhs) {
    if (lhs->kind != CZ_N_NAME || !lhs->sym) return -1;
    cgsym *c = symcg(lhs->sym);
    return c && c->kind == CG_SREG ? c->reg : -1;
}

static bool borrowed(fn *F, int reg) {
    for (int h = 0; h < MAXT; h++)
        if (F->t[h].st == T_BORROW && F->t[h].reg == reg) return true;
    return false;
}

static int gen_assign(fn *F, cz_node *n, int dst, bool discard) {
    cz_node *lhs = KID(n, 0), *rhs = KID(n, 1);
    int op = n->op;
    const cz_type *lt = lhs->type;
    if (cg_is_fp(lt) || (op != CZ_P_ASSIGN && cg_is_fp(rhs->type))) return gen_fp_assign(F, n, dst, discard);
    if (!cg_is_scalar_ty(lt)) {
        if (cg_is_agg(lt) && op == CZ_P_ASSIGN) {
            addr d, sa;
            bool f;
            agg_of(F, rhs, &sa, &f);
            addr_of(F, lhs, &d);
            copy_mem(F, &d, &sa, cz_sizeof(lt));
            return -1;
        }
        unsupported(F, n, "assigning a value of this type");
        return -1;
    }
    int sr = sreg_of(lhs);
    if (op == CZ_P_ASSIGN) {
        if (sr >= 0) {
            if (!borrowed(F, sr)) {
                F->smask |= 1u << sr;
                gen(F, rhs, sr);
            } else {
                int h = gen(F, rhs, -1);
                cg_mov_to(F, sr, h);
            }
            if (discard) return -1;
            if (dst >= 0) { E(F, "mov %s, %s", rn(dst), rn(sr)); return -1; }
            return h_borrow(F, sr);
        }
        int h = gen(F, rhs, -1);
        own(F, h);
        store_to(F, lhs, h, -1);
        if (discard) { cg_free(F, h); return -1; }
        return finish(F, dst, h);
    }
    /* compound assignment: lhs = (L)((ct)lhs op rhs) */
    const cz_type *ct;
    bool ptr = lt->kind == CZ_TY_PTR;
    int bop;
    switch (op) {
    case CZ_P_ADD_ASSIGN: bop = CZ_P_PLUS; break;
    case CZ_P_SUB_ASSIGN: bop = CZ_P_MINUS; break;
    case CZ_P_MUL_ASSIGN: bop = CZ_P_STAR; break;
    case CZ_P_DIV_ASSIGN: bop = CZ_P_SLASH; break;
    case CZ_P_MOD_ASSIGN: bop = CZ_P_PERCENT; break;
    case CZ_P_AND_ASSIGN: bop = CZ_P_AMP; break;
    case CZ_P_OR_ASSIGN: bop = CZ_P_PIPE; break;
    case CZ_P_XOR_ASSIGN: bop = CZ_P_CARET; break;
    case CZ_P_SHL_ASSIGN: bop = CZ_P_SHL; break;
    default: bop = CZ_P_SHR; break;
    }
    bool shift = bop == CZ_P_SHL || bop == CZ_P_SHR;
    ct = ptr ? lt : shift ? promote_ty(lt) : rhs->type;
    int rh = gen(F, rhs, -1);
    cg_pin(F, rh, true);
    if (sr >= 0 && !ptr && lt->kind != CZ_TY_BOOL && bits_of(ct) == bits_of(lt) && signed_of(ct) == signed_of(lt)) {
        /* the s register is updated in place */
        int rr = cg_use(F, rh);
        for (int h = 0; h < MAXT; h++)
            if (h != rh && F->t[h].st == T_BORROW && F->t[h].reg == sr) own(F, h);
        F->smask |= 1u << sr;
        emit_op(F, bop, ct, sr, sr, rr);
        cg_free(F, rh);
        if (discard) return -1;
        if (dst >= 0) { E(F, "mov %s, %s", rn(dst), rn(sr)); return -1; }
        return h_borrow(F, sr);
    }
    addr a;
    int cur;                                  /* handle with the current value converted to ct */
    if (sr >= 0) {
        a = (addr){ -1, -1, 0, 0 };
        cur = cg_new_reg_handle(F);
        E(F, "mov %s, %s", rn(F->t[cur].reg), rn(sr));
    } else {
        addr_of(F, lhs, &a);
        cur = cg_new_reg_handle(F);
        cg_pin(F, cur, true);
        ld_place(F, lhs, lt, hreg(F, cur), &a);
        cg_pin(F, cur, false);
    }
    cg_pin(F, cur, true);
    int rc = cg_use(F, cur), rr = cg_use(F, rh);
    if (ptr) {
        uint64_t es = cz_sizeof(lt->base);
        int t = cg_new_reg_handle(F), rt = F->t[t].reg;
        if (es == 1) E(F, "mov %s, %s", rn(rt), rn(rr));
        else if (pow2(es)) E(F, "shli %s, %s, %d", rn(rt), rn(rr), ilog2(es));
        else { E(F, "li %s, %llu", rn(rt), (unsigned long long)es); E(F, "mul %s, %s, %s", rn(rt), rn(rr), rn(rt)); }
        E(F, "%s %s, %s, %s", bop == CZ_P_PLUS ? "add" : "sub", rn(rc), rn(rc), rn(rt));
        cg_free(F, t);
    } else {
        conv_reg(F, rc, lt, ct);
        emit_op(F, bop, ct, rc, rc, rr);
        conv_reg(F, rc, ct, lt);
    }
    cg_free(F, rh);
    cg_pin(F, cur, false);
    if (sr >= 0) {
        cg_mov_to(F, sr, cur);
        if (discard) return -1;
        if (dst >= 0) { E(F, "mov %s, %s", rn(dst), rn(sr)); return -1; }
        return h_borrow(F, sr);
    }
    cg_pin(F, cur, true);
    st_place(F, lhs, lt, cur, &a);
    addr_free(F, &a);
    cg_pin(F, cur, false);
    if (discard) { cg_free(F, cur); return -1; }
    return finish(F, dst, cur);
}

static int gen_incdec(fn *F, cz_node *n, int dst, bool discard) {
    bool post = n->kind == CZ_N_POSTFIX;
    cz_node *x = KID(n, 0);
    const cz_type *t = x->type;
    int64_t step = n->op == CZ_P_INC ? 1 : -1;
    if (t->kind == CZ_TY_PTR) step *= (int64_t)cz_sizeof(t->base);
    if (cg_is_fp(t)) return gen_fp_incdec(F, n, discard);
    if (!cg_is_scalar_ty(t)) { unsupported(F, n, "++ or -- on this type"); return -1; }
    int sr = sreg_of(x);
    if (sr >= 0) {
        int old = -1;
        if (post && !discard) {
            old = cg_new_reg_handle(F);
            E(F, "mov %s, %s", rn(F->t[old].reg), rn(sr));
        }
        sreg_written(F, sr);
        if (fits(step, 16)) E(F, "addi %s, %s, %lld", rn(sr), rn(sr), (long long)step);
        else {
            int t2 = cg_new_reg_handle(F);
            E(F, "li %s, %lld", rn(F->t[t2].reg), (long long)step);
            E(F, "add %s, %s, %s", rn(sr), rn(sr), rn(F->t[t2].reg));
            cg_free(F, t2);
        }
        cg_norm(F, sr, t);
        if (discard) return -1;
        if (post) return finish(F, dst, old);
        if (dst >= 0) { E(F, "mov %s, %s", rn(dst), rn(sr)); return -1; }
        return h_borrow(F, sr);
    }
    addr a;
    addr_of(F, x, &a);
    int cur = cg_new_reg_handle(F);
    cg_pin(F, cur, true);
    ld_place(F, x, t, F->t[cur].reg, &a);
    int nw = cur, old = -1;
    if (post && !discard) {
        old = cur;
        nw = cg_new_reg_handle(F);
        cg_pin(F, nw, true);
        E(F, "mov %s, %s", rn(F->t[nw].reg), rn(F->t[old].reg));
    }
    int r = cg_use(F, nw);
    if (fits(step, 16)) E(F, "addi %s, %s, %lld", rn(r), rn(r), (long long)step);
    else {
        int t2 = cg_new_reg_handle(F);
        E(F, "li %s, %lld", rn(F->t[t2].reg), (long long)step);
        E(F, "add %s, %s, %s", rn(r), rn(r), rn(F->t[t2].reg));
        cg_free(F, t2);
    }
    cg_norm(F, r, t);
    st_place(F, x, t, nw, &a);
    addr_free(F, &a);
    cg_pin(F, cur, false);
    cg_pin(F, nw, false);
    if (discard) { cg_free(F, nw); return -1; }
    if (post) { cg_free(F, nw); return finish(F, dst, old); }
    return finish(F, dst, nw);
}

static int gen_conv(fn *F, cz_node *n, int dst) {
    cz_node *k = n->nkids == 2 ? KID(n, 1) : KID(n, 0);      /* CAST: kids are TYPE_NAME, operand */
    const cz_type *to = n->type, *from = k->type;
    if (n->kind == CZ_N_CONV) {
        if (from->kind == CZ_TY_ARRAY) {
            addr a;
            addr_of(F, k, &a);
            return addr_value(F, &a, dst);
        }
        if (from->kind == CZ_TY_FUNC && k->kind == CZ_N_UNARY && k->op == CZ_P_STAR) return gen(F, KID(k, 0), dst);   /* (*fp)(x) */
        if (from->kind == CZ_TY_FUNC) {
            int oh, d = out_reg(F, dst, -1, &oh);
            const char *l = k->sym ? symcg(k->sym)->label : NULL;
            if (!l) { unsupported(F, n, "this function reference"); return oh; }
            E(F, "lfn %s, %s", rn(d), l);
            return oh;
        }
        if (from->kind == CZ_TY_STRING && k->kind == CZ_N_STRING) {
            const char *l = cg_str_label(F->g, k->tok.v.s.ptr, k->tok.v.s.len);
            return lga(F, l, dst);
        }
        if (from->kind == CZ_TY_NULL) return load_const(F, 0, dst);
    }
    if (to->kind == CZ_TY_VOID) {
        gen_effect(F, k);
        return -1;
    }
    if (cg_is_fp(from) && cz_is_integer(to)) return conv_fp_int(F, k, to, dst);
    if (!cg_is_scalar_ty(from) || !cg_is_scalar_ty(to)) {
        unsupported(F, n, "converting between these types");
        return load_const(F, 0, dst);
    }
    int h = gen(F, k, -1);
    bool need = !conv_free(from, to) || (to->kind == CZ_TY_BOOL && from->kind != CZ_TY_BOOL);
    if (!need && dst < 0) return h;                       /* the same bits: no code */
    int r = cg_use(F, h), oh, d = out_reg(F, dst, h, &oh);
    if (d != r && cz_is_integer(to) && to->kind != CZ_TY_BOOL && bits_of(to) < 64 && !conv_free(from, to)) {
        E(F, "%s%u %s, %s", signed_of(to) ? "sext" : "zext", bits_of(to), rn(d), rn(r));   /* extend while copying */
    } else {
        if (d != r) E(F, "mov %s, %s", rn(d), rn(r));
        conv_reg(F, d, from, to);
    }
    if (oh != h) cg_free(F, h);
    return oh;
}

static int gen(fn *F, cz_node *n, int dst) {
    const cz_type *t = n->type;
    if (cg_is_fp(t)) return gen_fp(F, n, dst);
    if (IS_CONST(n) && cg_is_scalar_ty(t)) return load_const(F, n->cv.i, dst);
    switch (n->kind) {
    case CZ_N_NAME:
        if (!cg_is_scalar_ty(t)) { unsupported(F, n, "using this value"); return load_const(F, 0, dst); }
        return load_var(F, n, dst);
    case CZ_N_CONV: case CZ_N_CAST: return gen_conv(F, n, dst);
    case CZ_N_UNARY: {
        cz_node *k = KID(n, 0);
        switch (n->op) {
        case CZ_P_AMP:
            if (k->type->kind == CZ_TY_FUNC) {
                int oh, d = out_reg(F, dst, -1, &oh);
                E(F, "lfn %s, %s", rn(d), symcg(k->sym)->label);
                return oh;
            } else {
                addr a;
                addr_of(F, k, &a);
                return addr_value(F, &a, dst);
            }
        case CZ_P_STAR:
            if (!cg_is_scalar_ty(t)) { unsupported(F, n, "using this value"); return load_const(F, 0, dst); }
            goto load;
        case CZ_P_NOT: {
            if (cg_is_fp(k->type)) {
                int fh = gen_fp_h(F, k), z = fp_const(F, k->type, 0.0);
                int oh, d = out_reg(F, dst, -1, &oh);
                E(F, "feq.%s %s, %s, %s", fx(k->type), rn(d), rn(cg_use(F, fh)), rn(cg_use(F, z)));
                cg_free(F, fh);
                cg_free(F, z);
                return oh;
            }
            if (KID(n, 0)->kind == CZ_N_LOGICAL || KID(n, 0)->kind == CZ_N_UNARY) return gen_logical_value(F, n, dst);
            int h = gen(F, k, -1);
            int r = cg_use(F, h), oh, d = out_reg(F, dst, h, &oh);
            E(F, "seqi %s, %s, 0", rn(d), rn(r));
            if (oh != h) cg_free(F, h);
            return oh;
        }
        case CZ_P_MINUS: case CZ_P_TILDE: {
            int h = gen(F, k, -1);
            int r = cg_use(F, h), oh, d = out_reg(F, dst, h, &oh);
            E(F, "%s %s, %s", n->op == CZ_P_MINUS ? "neg" : "not", rn(d), rn(r));
            if (n->op == CZ_P_MINUS || !signed_of(t)) cg_norm(F, d, t);
            if (oh != h) cg_free(F, h);
            return oh;
        }
        case CZ_P_PLUS: return gen(F, k, dst);
        default: return gen_incdec(F, n, dst, false);
        }
    }
    case CZ_N_POSTFIX: return gen_incdec(F, n, dst, false);
    case CZ_N_BINARY: {
        if (n->op == CZ_P_COMMA) {
            gen_effect(F, KID(n, 0));
            return gen(F, KID(n, 1), dst);
        }
        if (is_cmp(n->op)) return gen_compare(F, n, dst);
        if (KID(n, 0)->type->kind == CZ_TY_PTR || KID(n, 1)->type->kind == CZ_TY_PTR) return gen_ptr_arith(F, n, dst);
        return gen_arith(F, n, dst);
    }
    case CZ_N_LOGICAL: return gen_logical_value(F, n, dst);
    case CZ_N_ASSIGN: return gen_assign(F, n, dst, false);
    case CZ_N_COND: return gen_cond(F, n, dst);
    case CZ_N_CALL: return gen_call(F, n, dst);
    case CZ_N_INDEX: case CZ_N_MEMBER: case CZ_N_ARROW: case CZ_N_COMPOUND_LIT:
    load: {
        if (!cg_is_scalar_ty(t)) { unsupported(F, n, "using a value of this type"); return load_const(F, 0, dst); }
        addr a;
        addr_of(F, n, &a);
        if (a.base >= 0) cg_pin(F, a.base, true);
        if (a.idx >= 0) cg_pin(F, a.idx, true);
        int oh, d = out_reg(F, dst, a.base >= 0 ? a.base : a.idx, &oh);
        ld_place(F, n, t, d, &a);
        if (a.base >= 0 && a.base != oh) cg_free(F, a.base);
        if (a.idx >= 0 && a.idx != oh) cg_free(F, a.idx);
        if (oh >= 0) cg_pin(F, oh, false);
        return oh;
    }
    case CZ_N_STRING:
        unsupported(F, n, "a string as a value");
        return load_const(F, 0, dst);
    default:
        unsupported(F, n, "this expression");
        return load_const(F, 0, dst);
    }
}

static void gen_effect(fn *F, cz_node *n) {
    if (IS_CONST(n)) return;
    switch (n->kind) {
    case CZ_N_ASSIGN: gen_assign(F, n, -1, true); return;
    case CZ_N_POSTFIX: gen_incdec(F, n, -1, true); return;
    case CZ_N_UNARY:
        if (n->op == CZ_P_INC || n->op == CZ_P_DEC) { gen_incdec(F, n, -1, true); return; }
        break;
    case CZ_N_BINARY:
        if (n->op == CZ_P_COMMA) { gen_effect(F, KID(n, 0)); gen_effect(F, KID(n, 1)); return; }
        break;
    case CZ_N_COND:
        if (n->type->kind == CZ_TY_VOID) { gen_cond(F, n, -1); return; }
        break;
    case CZ_N_CAST: case CZ_N_CONV:
        if (n->type->kind == CZ_TY_VOID) { gen_effect(F, KID(n, n->nkids - 1)); return; }
        break;
    default: break;
    }
    if (n->type->kind == CZ_TY_VOID) { gen(F, n, -1); return; }
    if (n->type->kind == CZ_TY_STRUCT || n->type->kind == CZ_TY_UNION || n->type->kind == CZ_TY_ARRAY || n->type->kind == CZ_TY_STRING) {
        if (n->kind == CZ_N_CALL) { int off; gen_call_x(F, n, -1, &off); }
        return;
    }
    int h = gen(F, n, -1);
    cg_free(F, h);
}

int cg_expr(fn *F, cz_node *n, int dst) { return gen(F, n, dst); }
void cg_effect(fn *F, cz_node *n) { gen_effect(F, n); }

/* Store the value of handle h into the variable y (a local or a global). */
void cg_store_to_sym(fn *F, cz_sym *y, int h) {
    cgsym *c = symcg(y);
    if (c->kind == CG_SREG) { cg_mov_to(F, c->reg, h); return; }
    addr a = { -1, -1, 0, 0 };
    if (c->kind == CG_FRAME) a.disp = c->off;
    else a.base = lga(F, c->label, -1);
    cg_pin(F, h, true);
    do_store(F, y->type, cg_use(F, h), &a);
    addr_free(F, &a);
    cg_free(F, h);
}

/* return e; for a struct, union or string result */
void cg_return_agg(fn *F, cz_node *e) {
    const cz_type *t = F->ret;
    uint64_t sz = cz_sizeof(t);
    addr s;
    bool f;
    if (cg_cls(t) == AC_PAIR) {
        int nw = sz > 8 ? 2 : 1;
        F->reserved |= (1u << R_A0) | (nw == 2 ? 1u << R_A1 : 0);
        if (sz % 8 != 0) s = (addr){ -1, -1, 0, (int64_t)agg_frame(F, e, true) };
        else agg_of(F, e, &s, &f);
        addr_simple(F, &s, 16);
        if (s.base >= 0) cg_pin(F, s.base, true);
        int rb = s.base >= 0 ? cg_use(F, s.base) : R_SP;
        char m[80];
        mem_text(m, sizeof m, rb, -1, 0, s.disp);
        E(F, "ld64 a0, %s", m);
        if (nw == 2) {
            mem_text(m, sizeof m, rb, -1, 0, s.disp + 8);
            E(F, "ld64 a1, %s", m);
        }
        addr_free(F, &s);
        F->reserved = 0;
        return;
    }
    agg_of(F, e, &s, &f);                      /* big result: copy to the caller's buffer, and return its address */
    int ph = cg_new_reg_handle(F);
    E(F, "ld64 %s, [sp + %d]", rn(hreg(F, ph)), F->retslot);
    addr d = { ph, -1, 0, 0 };
    copy_mem(F, &d, &s, sz);
    E(F, "ld64 a0, [sp + %d]", F->retslot);
}

/* ── Local initializers ──────────────────────────────────────────────────── */

static void zero_frame(fn *F, int64_t off, uint64_t size) {
    if (size == 0) return;
    if (size <= 64) {
        int t = cg_new_reg_handle(F), r = F->t[t].reg;
        E(F, "li %s, 0", rn(r));
        uint64_t k = 0;
        while (size - k >= 8) { E(F, "st64 [sp + %lld], %s", (long long)(off + (int64_t)k), rn(r)); k += 8; }
        if (size - k >= 4) { E(F, "st32 [sp + %lld], %s", (long long)(off + (int64_t)k), rn(r)); k += 4; }
        if (size - k >= 2) { E(F, "st16 [sp + %lld], %s", (long long)(off + (int64_t)k), rn(r)); k += 2; }
        if (size - k >= 1) { E(F, "st8 [sp + %lld], %s", (long long)(off + (int64_t)k), rn(r)); }
        cg_free(F, t);
        return;
    }
    int a = cg_new_reg_handle(F), b = cg_new_reg_handle(F), c = cg_new_reg_handle(F);
    E(F, "addi %s, sp, %lld", rn(F->t[a].reg), (long long)off);
    E(F, "li %s, 0", rn(F->t[b].reg));
    E(F, "li %s, %llu", rn(F->t[c].reg), (unsigned long long)size);
    E(F, "mfill %s, %s, %s", rn(F->t[a].reg), rn(F->t[b].reg), rn(F->t[c].reg));
    cg_free(F, a);
    cg_free(F, b);
    cg_free(F, c);
}

static void copy_from_label(fn *F, int64_t off, const char *label, uint64_t n) {
    int a = cg_new_reg_handle(F), b = cg_new_reg_handle(F), c = cg_new_reg_handle(F);
    E(F, "addi %s, sp, %lld", rn(F->t[a].reg), (long long)off);
    E(F, "lga %s, %s", rn(F->t[b].reg), label);
    E(F, "li %s, %llu", rn(F->t[c].reg), (unsigned long long)n);
    E(F, "mcopy %s, %s, %s", rn(F->t[a].reg), rn(F->t[b].reg), rn(F->t[c].reg));
    cg_free(F, a);
    cg_free(F, b);
    cg_free(F, c);
}

/* Set the aggregate of type t at sp+off from the expression e. */
static void init_agg(fn *F, int64_t off, const cz_type *t, cz_node *e) {
    if (e->kind == CZ_N_STRING && t->kind == CZ_TY_STRING) {
        int h = cg_new_reg_handle(F);
        E(F, "lga %s, %s", rn(hreg(F, h)), cg_str_label(F->g, e->tok.v.s.ptr, e->tok.v.s.len));
        E(F, "st64 [sp + %lld], %s", (long long)off, rn(hreg(F, h)));
        E(F, "li %s, %llu", rn(hreg(F, h)), (unsigned long long)e->tok.v.s.len);
        E(F, "st64 [sp + %lld], %s", (long long)off + 8, rn(hreg(F, h)));
        cg_free(F, h);
        return;
    }
    addr sa, d = { -1, -1, 0, off };
    bool f;
    agg_of(F, e, &sa, &f);
    copy_mem(F, &d, &sa, cz_sizeof(t));
}

/* Initialize the local y (a variable, or a compound literal's object) from id: an INIT_DECL or COMPOUND_LIT. */
void cg_init_local(fn *F, cz_sym *y, cz_node *id) {
    cgsym *c = symcg(y);
    cz_node *init = id->kind == CZ_N_COMPOUND_LIT ? id->kids[1] : id->kids[1];
    const cz_type *t = y->type;
    if (init->kind == CZ_N_NONE) return;
    if (c->kind == CG_SREG) {
        gen(F, init, c->reg);
        F->smask |= 1u << c->reg;
        return;
    }
    if (c->kind != CG_FRAME) return;
    int64_t base = c->off;
    if (cg_is_agg(t) && init->kind != CZ_N_INIT_LIST) {
        init_agg(F, base, t, init);
        return;
    }
    if ((cg_is_scalar_ty(t) || cg_is_fp(t)) && init->kind != CZ_N_INIT_LIST) {
        int h = gen(F, init, -1);
        cg_pin(F, h, true);
        int r = cg_use(F, h);
        cg_st_frame(F, t, r, base);
        cg_free(F, h);
        return;
    }
    if (init->kind == CZ_N_STRING && t->kind == CZ_TY_ARRAY) {
        const char *l = cg_str_label(F->g, init->tok.v.s.ptr, init->tok.v.s.len);
        uint64_t sz = cz_sizeof(t), n = init->tok.v.s.len + 1;
        if (n > sz) n = sz;
        if (sz > n) zero_frame(F, base + (int64_t)n, sz - n);
        copy_from_label(F, base, l, n);
        return;
    }
    if (init->kind != CZ_N_INIT_LIST) {
        unsupported(F, init, "this initializer");
        return;
    }
    cz_init *in = init->aux;
    zero_frame(F, base, cz_sizeof(t));
    for (size_t i = 0; in && i < in->n; i++) {
        cz_init_item *it = &in->items[i];
        if (it->bit_width) {
            int h = gen(F, it->expr, -1);
            addr a = { -1, -1, 0, base + (int64_t)it->off };
            bf_store(F, it->type, it->bit_off, it->bit_width, h, &a);
            cg_free(F, h);
            continue;
        }
        if (it->expr->kind == CZ_N_STRING && it->type->kind == CZ_TY_ARRAY) {
            const char *l = cg_str_label(F->g, it->expr->tok.v.s.ptr, it->expr->tok.v.s.len);
            uint64_t n = it->expr->tok.v.s.len + 1, sz = cz_sizeof(it->type);
            if (n > sz) n = sz;
            copy_from_label(F, base + (int64_t)it->off, l, n);
            continue;
        }
        if (cg_is_agg(it->type)) {
            init_agg(F, base + (int64_t)it->off, it->type, it->expr);
            continue;
        }
        if (!cg_is_scalar_ty(it->type) && !cg_is_fp(it->type)) {
            unsupported(F, it->expr, "an initializer item of this type");
            continue;
        }
        int h = gen(F, it->expr, -1);
        cg_pin(F, h, true);
        cg_st_frame(F, it->type, cg_use(F, h), base + (int64_t)it->off);
        cg_free(F, h);
    }
}
