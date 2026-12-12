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

/* Cz semantic analysis of expressions: types, conversions, constant folding
 * (08-language.md §4, §8.2). */
#include <math.h>
#include <stdio.h>

#include "sema_int.h"

const char *cz_ts(const cz_type *t) {
    static char buf[4][192];
    static unsigned k;
    char *b = buf[k++ & 3];
    cz_type_str(t, b, sizeof buf[0]);
    return b;
}

#define IS_ERR(t) ((t)->kind == CZ_TY_ERROR)
#define KID(n, i) (&(n)->kids[i])

/* ── Values ──────────────────────────────────────────────────────────────── */

int64_t sx_norm(const cz_type *t, uint64_t v) {
    if (t->kind == CZ_TY_BOOL) return v != 0;
    unsigned bits = cz_bits(t);
    if (bits == 0 || bits >= 64) return (int64_t)v;
    uint64_t mask = ((uint64_t)1 << bits) - 1;
    v &= mask;
    if (cz_signed(t) && (v >> (bits - 1))) v |= ~mask;
    return (int64_t)v;
}

static cz_i128 value_of(const cz_type *t, const cz_node *n) {
    return cz_signed(t) ? (cz_i128)n->cv.i : (cz_i128)n->cv.u;
}

static bool range_of(const cz_type *t, cz_i128 *lo, cz_i128 *hi) {
    if (!cz_is_integer(t) || t->kind == CZ_TY_BOOL) return false;
    unsigned b = cz_bits(t);
    if (cz_signed(t)) {
        *lo = -((cz_i128)1 << (b - 1));
        *hi = ((cz_i128)1 << (b - 1)) - 1;
    } else {
        *lo = 0;
        *hi = ((cz_i128)1 << b) - 1;
    }
    return true;
}

static bool is_float(const cz_type *t) { return t->kind == CZ_TY_FLOAT; }
static bool is_ptr(const cz_type *t) { return t->kind == CZ_TY_PTR; }
static bool is_func_ptr(const cz_type *t) { return t->kind == CZ_TY_PTR && t->base->kind == CZ_TY_FUNC; }
static bool is_int(const cz_type *t) { return cz_is_integer(t); }
static bool is_const(const cz_node *n) { return n->flags & CZ_NF_CONST; }

/* Convert the constant value of n (type from) to type to. False if it does not fit the target at all. */
static bool fold_value(const cz_type *from, const cz_type *to, const cz_node *n, cz_node *out) {
    if (is_float(from)) {
        double d = n->cv.f;
        if (is_float(to)) out->cv.f = to->bytes == 4 ? (double)(float)d : d;
        else if (to->kind == CZ_TY_BOOL) out->cv.i = d != 0;
        else if (is_int(to)) {
            if (isnan(d)) return false;
            cz_i128 lo, hi;
            if (!range_of(to, &lo, &hi)) return false;
            if (d <= -9223372036854775808.0 - 1 || d >= 18446744073709551616.0) return false;
            double t = trunc(d);
            cz_i128 v = t < 0 ? (cz_i128)(int64_t)t : (cz_i128)(uint64_t)t;
            if (v < lo || v > hi) return false;
            out->cv.i = (int64_t)v;
        } else return false;
        return true;
    }
    if (is_float(to)) {
        double d = cz_signed(from) ? (double)n->cv.i : (double)n->cv.u;
        out->cv.f = to->bytes == 4 ? (double)(float)d : d;
        return true;
    }
    out->cv.i = sx_norm(to, n->cv.u);
    return true;
}

cz_node *sx_conv(S *s, cz_node *n, cz_type *to) {
    cz_node *c = cz_alloc(&s->c->arena, sizeof *c);
    memset(c, 0, sizeof *c);
    c->kind = CZ_N_CONV;
    c->pos = n->pos;
    c->tok.kind = CZ_T_EOF;
    c->nkids = 1;
    c->kids = cz_alloc(&s->c->arena, sizeof *c->kids);
    c->kids[0] = n;
    c->type = to;
    if (is_const(n) && to->kind != CZ_TY_VOID && to->kind != CZ_TY_STRING && to->kind != CZ_TY_VEC) {
        if (fold_value(n->type, to, n, c)) c->flags |= CZ_NF_CONST;
    }
    return c;
}

/* ── Decay, promotion, usual arithmetic conversions ──────────────────────── */

void sx_mark_addr(cz_node *n) {
    for (;;) {
        if (n->kind == CZ_N_NAME) {
            if (n->sym) n->sym->addr_taken = true;
            return;
        }
        if (n->kind == CZ_N_MEMBER) n = n->kids[0];
        else return;
    }
}

static void decay(S *s, cz_node **slot) {
    cz_node *n = *slot;
    cz_type *t = n->type;
    if (t->kind == CZ_TY_ARRAY) {
        sx_mark_addr(n);
        *slot = sx_conv(s, n, cz_ptr_to(s->c, t->base, 0));
    } else if (t->kind == CZ_TY_FUNC) {
        *slot = sx_conv(s, n, cz_ptr_to(s->c, t, 0));
    }
}

cz_type *sx_promote(cz_type *t) {
    if (!is_int(t)) return t;
    unsigned bits = cz_bits(t);
    if (bits < 32 || t->kind == CZ_TY_RUNE) return &cz_t_i32;
    return cz_int_of(t);
}

static cz_type *common_type(cz_type *a, cz_type *b) {
    if (is_float(a) || is_float(b)) {
        if (is_float(a) && is_float(b)) return a->bytes >= b->bytes ? a : b;
        return is_float(a) ? a : b;
    }
    a = sx_promote(a);
    b = sx_promote(b);
    unsigned ba = cz_bits(a), bb = cz_bits(b);
    if (ba != bb) return ba > bb ? a : b;
    return cz_signed(a) ? b : a;    /* the same width: unsigned wins */
}

/* Make n's operand slot have exactly type t (no warnings: used for widening). */
static void to_type(S *s, cz_node **slot, cz_type *t) {
    if (!cz_same((*slot)->type, t)) *slot = sx_conv(s, *slot, t);
}

/* ── Narrowing warnings ──────────────────────────────────────────────────── */

static void warn_narrow(S *s, cz_node *n, cz_type *from, cz_type *to) {
    if (is_int(from) && is_int(to) && to->kind != CZ_TY_BOOL) {
        cz_i128 lo, hi;
        if (is_const(n)) {
            if (!range_of(to, &lo, &hi)) return;
            cz_i128 v = value_of(from, n);
            if (v >= lo && v <= hi) return;
            if (v < 0 && !cz_signed(to))
                SWARN(s, n->pos, "negative constant %lld converted to '%s' changes its sign", (long long)v, cz_ts(to));
            else if (v < 0)
                SWARN(s, n->pos, "constant %lld does not fit in '%s'", (long long)v, cz_ts(to));
            else
                SWARN(s, n->pos, "constant %llu does not fit in '%s'", (unsigned long long)v, cz_ts(to));
            return;
        }
        if (cz_bits(to) < cz_bits(from))
            SWARN(s, n->pos, "conversion from '%s' to '%s' may lose information", cz_ts(from), cz_ts(to));
    } else if (is_float(from) && is_float(to)) {
        if (to->bytes < from->bytes && !(is_const(n) && n->cv.f == (double)(float)n->cv.f))
            SWARN(s, n->pos, "conversion from '%s' to '%s' may lose precision", cz_ts(from), cz_ts(to));
    } else if (is_float(from) && is_int(to) && to->kind != CZ_TY_BOOL) {
        if (is_const(n) && n->cv.f == trunc(n->cv.f)) {
            cz_i128 lo, hi;
            if (range_of(to, &lo, &hi) && n->cv.f >= (double)lo && n->cv.f <= (double)hi) return;
        }
        SWARN(s, n->pos, "conversion from '%s' to '%s' discards the fraction", cz_ts(from), cz_ts(to));
    }
}

/* ── Conversions ─────────────────────────────────────────────────────────── */

static bool quals_ok(unsigned from, unsigned to) { return (from & ~to) == 0; }

bool sx_convert(S *s, cz_node **slot, cz_type *to, const char *what) {
    decay(s, slot);
    cz_node *n = *slot;
    cz_type *from = n->type;
    if (IS_ERR(from) || IS_ERR(to)) return false;
    if (to->kind == CZ_TY_VOID || to->kind == CZ_TY_FUNC || to->kind == CZ_TY_ARRAY) {
        SERR(s, n->pos, "cannot convert '%s' to '%s' when %s", cz_ts(from), cz_ts(to), what);
        return false;
    }
    if (cz_same(from, to)) return true;

    if (cz_is_arith(from) && cz_is_arith(to)) {
        warn_narrow(s, n, from, to);
        *slot = sx_conv(s, n, cz_unqualified(s->c, to));
        return true;
    }
    if (is_ptr(to)) {
        if (from->kind == CZ_TY_NULL) {
            *slot = sx_conv(s, n, cz_unqualified(s->c, to));
            (*slot)->flags |= CZ_NF_CONST;
            (*slot)->cv.i = 0;
            return true;
        }
        if (from->kind == CZ_TY_STRING && n->kind == CZ_N_STRING) {
            const cz_type *b = to->base;
            if (b->kind != CZ_TY_CHAR) {
                SERR(s, n->pos, "cannot convert a string literal to '%s' when %s (only to 'const char *')", cz_ts(to), what);
                return false;
            }
            if (!(b->quals & CZ_Q_CONST)) {
                SERR(s, n->pos, "converting a string literal to '%s' discards 'const' when %s", cz_ts(to), what);
                return false;
            }
            if (memchr(n->tok.v.s.ptr, 0, n->tok.v.s.len))
                SWARN(s, n->pos, "string literal contains a NUL byte: a C-style function will stop there");
            *slot = sx_conv(s, n, cz_unqualified(s->c, to));
            return true;
        }
        if (is_ptr(from)) {
            cz_type *fb = from->base, *tb = to->base;
            bool fvoid = fb->kind == CZ_TY_VOID, tvoid = tb->kind == CZ_TY_VOID;
            if (fvoid || tvoid) {
                if (fb->kind == CZ_TY_FUNC || tb->kind == CZ_TY_FUNC) {
                    SERR(s, n->pos, "cannot convert between a function pointer and a data pointer ('%s' to '%s') when %s", cz_ts(from), cz_ts(to), what);
                    return false;
                }
            } else if (!cz_same(fb, tb)) {
                SERR(s, n->pos, "incompatible pointer types: cannot convert '%s' to '%s' when %s", cz_ts(from), cz_ts(to), what);
                return false;
            }
            if (!quals_ok(fb->quals, tb->quals)) {
                SERR(s, n->pos, "converting '%s' to '%s' discards a qualifier when %s", cz_ts(from), cz_ts(to), what);
                return false;
            }
            *slot = sx_conv(s, n, cz_unqualified(s->c, to));
            return true;
        }
        if (is_int(from)) {
            SERR(s, n->pos, "cannot convert '%s' to a pointer when %s (use a cast, or 'null')", cz_ts(from), what);
            return false;
        }
    }
    if (to->kind == CZ_TY_BOOL && (is_ptr(from) || from->kind == CZ_TY_NULL)) {
        *slot = sx_conv(s, n, &cz_t_bool);
        return true;
    }
    if (from->kind == CZ_TY_VEC && to->kind == CZ_TY_VEC && (from->raw || to->raw)) {       /* vec128 holds any vector's bits */
        *slot = sx_conv(s, n, cz_unqualified(s->c, to));
        return true;
    }
    if (from->kind == CZ_TY_STRING && to->kind == CZ_TY_STRING) return true;
    if (from->kind == CZ_TY_STRING && is_ptr(to)) {
        SERR(s, n->pos, "cannot convert a string to '%s' when %s (only literals convert; use '.ptr' for the bytes)", cz_ts(to), what);
        return false;
    }
    SERR(s, n->pos, "incompatible types: cannot convert '%s' to '%s' when %s", cz_ts(from), cz_ts(to), what);
    return false;
}

bool sx_cond(S *s, cz_node **slot) {
    cz_type *t = sx_rvalue(s, slot);
    if (IS_ERR(t)) return false;
    if (!cz_is_scalar(t)) {
        SERR(s, (*slot)->pos, "a condition needs a number or a pointer, not '%s'", cz_ts(t));
        return false;
    }
    return true;
}

bool sx_const_int(S *s, cz_node **slot, int64_t *v, const char *what) {
    cz_type *t = sx_rvalue(s, slot);
    if (IS_ERR(t)) return false;
    if (!is_int(t)) {
        SERR(s, (*slot)->pos, "%s must be an integer, not '%s'", what, cz_ts(t));
        return false;
    }
    if (!is_const(*slot)) {
        SERR(s, (*slot)->pos, "%s is not a constant expression", what);
        return false;
    }
    *v = (*slot)->cv.i;
    return true;
}

/* ── Address constants ───────────────────────────────────────────────────── */

static bool ptr_ok(const cz_node *n);

static bool addr_ok(const cz_node *n) {
    switch (n->kind) {
    case CZ_N_NAME:
        return n->sym && (n->sym->kind == CZ_SYM_FUNC ||
               (n->sym->kind == CZ_SYM_VAR && (n->sym->storage == CZ_ST_GLOBAL || n->sym->storage == CZ_ST_STATIC ||
                                               n->sym->storage == CZ_ST_STATIC_LOCAL)));
    case CZ_N_MEMBER: return addr_ok(n->kids[0]);
    case CZ_N_ARROW: return ptr_ok(n->kids[0]);
    case CZ_N_INDEX: return ptr_ok(n->kids[0]) && is_const(n->kids[1]);
    case CZ_N_UNARY: return n->op == CZ_P_STAR && ptr_ok(n->kids[0]);
    case CZ_N_COMPOUND_LIT: case CZ_N_STRING: return true;
    case CZ_N_CONV: return n->type->kind == CZ_TY_PTR ? ptr_ok(n) : false;
    default: return false;
    }
}

static bool ptr_ok(const cz_node *n) {
    if (is_const(n)) return true;
    switch (n->kind) {
    case CZ_N_CONV: {
        const cz_node *k = n->kids[0];
        if (k->type->kind == CZ_TY_ARRAY) return addr_ok(k);
        if (k->type->kind == CZ_TY_FUNC || k->type->kind == CZ_TY_STRING) return k->kind == CZ_N_STRING || k->type->kind == CZ_TY_FUNC;
        return ptr_ok(k);
    }
    case CZ_N_UNARY: return n->op == CZ_P_AMP && addr_ok(n->kids[0]);
    case CZ_N_CAST: return ptr_ok(n->kids[1]);
    case CZ_N_BINARY:
        return (n->op == CZ_P_PLUS || n->op == CZ_P_MINUS) && ptr_ok(n->kids[0]) && is_const(n->kids[1]);
    default: return false;
    }
}

bool sx_static_ok(const cz_node *n) {
    if (n->type->kind == CZ_TY_ERROR) return true;
    if (is_const(n)) return true;
    if (n->kind == CZ_N_CAST && cz_is_integer(n->type) && cz_bits(n->type) == 64 && n->kids[1]->type->kind == CZ_TY_PTR)
        return ptr_ok(n->kids[1]);
    switch (n->type->kind) {
    case CZ_TY_PTR: return ptr_ok(n);
    case CZ_TY_STRING:
        return n->kind == CZ_N_STRING || (n->kind == CZ_N_COMPOUND_LIT);
    case CZ_TY_ARRAY: return n->kind == CZ_N_STRING;
    default: return false;
    }
}

/* ── Literals ────────────────────────────────────────────────────────────── */

static cz_type *int_literal(S *s, cz_node *n) {
    const cz_token *t = &n->tok;
    uint64_t v = t->v.i;
    bool decimal = !(t->len > 1 && t->text[0] == '0');
    n->cv.u = v;
    if (t->flags & CZ_TF_UNSIGNED) return v <= 0xffffffffu ? &cz_t_u32 : &cz_t_u64;
    if (v <= 0x7fffffffu) return &cz_t_i32;
    if (!decimal && v <= 0xffffffffu) return &cz_t_u32;
    if (v <= 0x7fffffffffffffffull) return &cz_t_i64;
    if (decimal) SWARN(s, n->pos, "integer constant is so large that it is unsigned");
    return &cz_t_u64;
}

/* ── Folding ─────────────────────────────────────────────────────────────── */

/* Fold a binary operation on integers of type t (the operand type; the
 * operands are already converted to it). Returns false if it cannot be
 * folded (division by zero). */
static bool fold_int(int op, const cz_type *t, uint64_t a, uint64_t b, uint64_t *r) {
    bool sg = cz_signed(t);
    unsigned bits = cz_bits(t);
    int64_t sa = (int64_t)a, sb = (int64_t)b;
    switch (op) {
    case CZ_P_PLUS: *r = a + b; break;
    case CZ_P_MINUS: *r = a - b; break;
    case CZ_P_STAR: *r = a * b; break;
    case CZ_P_SLASH:
        if (b == 0) return false;
        if (sg) *r = (sb == -1) ? (uint64_t)0 - a : (uint64_t)(sa / sb);
        else *r = a / b;
        break;
    case CZ_P_PERCENT:
        if (b == 0) return false;
        if (sg) *r = (sb == -1) ? 0 : (uint64_t)(sa % sb);
        else *r = a % b;
        break;
    case CZ_P_AMP: *r = a & b; break;
    case CZ_P_PIPE: *r = a | b; break;
    case CZ_P_CARET: *r = a ^ b; break;
    case CZ_P_SHL: *r = a << (b & (bits - 1)); break;
    case CZ_P_SHR: *r = sg ? (uint64_t)(sa >> (b & (bits - 1))) : a >> (b & (bits - 1)); break;
    default: return false;
    }
    *r = (uint64_t)sx_norm(t, *r);
    return true;
}

static bool compare_int(int op, const cz_type *t, uint64_t a, uint64_t b) {
    bool sg = cz_signed(t);
    int c = sg ? ((int64_t)a < (int64_t)b ? -1 : (int64_t)a > (int64_t)b) : (a < b ? -1 : a > b);
    switch (op) {
    case CZ_P_LT: return c < 0;
    case CZ_P_GT: return c > 0;
    case CZ_P_LE: return c <= 0;
    case CZ_P_GE: return c >= 0;
    case CZ_P_EQ: return c == 0;
    default: return c != 0;
    }
}

static bool compare_float(int op, double a, double b) {
    switch (op) {
    case CZ_P_LT: return a < b;
    case CZ_P_GT: return a > b;
    case CZ_P_LE: return a <= b;
    case CZ_P_GE: return a >= b;
    case CZ_P_EQ: return a == b;
    default: return a != b;
    }
}

static bool is_relational(int op) {
    return op == CZ_P_LT || op == CZ_P_GT || op == CZ_P_LE || op == CZ_P_GE || op == CZ_P_EQ || op == CZ_P_NE;
}

/* ── Binary operators ────────────────────────────────────────────────────── */

static bool pointee_ok(S *s, cz_node *n, cz_type *p, const char *op) {
    if (p->base->kind == CZ_TY_VOID || p->base->kind == CZ_TY_FUNC || !cz_is_complete(p->base)) {
        SERR(s, n->pos, "arithmetic on a pointer to '%s' (operator '%s')", cz_ts(p->base), op);
        return false;
    }
    return true;
}

/* ── Vectors (08 section 8.9) ────────────────────────────────────────────── */

static bool vec_is_float(const cz_type *v) { return v->base->kind == CZ_TY_FLOAT; }

/* Check that op works on the vector type v (the lane type decides: the VM has no byte or 64-bit multiply, no integer division). */
static bool vec_op_ok(S *s, cz_pos pos, int op, const cz_type *v) {
    const char *ops = cz_tok_name(op);
    bool fl = vec_is_float(v);
    unsigned lb = (unsigned)cz_sizeof(v->base);
    if (v->raw) {
        if (op == CZ_P_AMP || op == CZ_P_PIPE || op == CZ_P_CARET || op == CZ_P_TILDE) return true;
        SERR(s, pos, "'%s' is not defined for vec128 (only '&', '|', '^' and '~'); cast it to a vector type first", ops);
        return false;
    }
    switch (op) {
    case CZ_P_PLUS: case CZ_P_MINUS: return true;
    case CZ_P_STAR:
        if (!fl && (lb == 1 || lb == 8)) {
            SERR(s, pos, "'*' is not available for '%s': the VM has no multiply for 8-bit and 64-bit lanes", cz_ts(v));
            return false;
        }
        return true;
    case CZ_P_SLASH:
        if (!fl) { SERR(s, pos, "'/' is only defined for float vectors, not '%s'", cz_ts(v)); return false; }
        return true;
    case CZ_P_AMP: case CZ_P_PIPE: case CZ_P_CARET: case CZ_P_TILDE:
        if (fl) { SERR(s, pos, "'%s' is not defined for '%s': cast it to an integer vector first", ops, cz_ts(v)); return false; }
        return true;
    case CZ_P_SHL: case CZ_P_SHR:
        if (fl || lb == 1) { SERR(s, pos, "'%s' is not available for '%s' (16, 32 and 64-bit integer lanes only)", ops, cz_ts(v)); return false; }
        return true;
    case CZ_P_EQ: case CZ_P_NE: case CZ_P_LT: case CZ_P_LE: case CZ_P_GT: case CZ_P_GE: return true;
    default:
        SERR(s, pos, "'%s' is not defined for vectors", ops);
        return false;
    }
}

/* The type of "l op r" with at least one vector operand; the operand slots are converted (a number becomes a splat). */
static cz_type *vec_operands(S *s, cz_pos pos, int op, cz_node **ls, cz_node **rs, bool assign) {
    cz_type *lt = (*ls)->type, *rt = (*rs)->type;
    const char *ops = cz_tok_name(op);
    cz_type *v;
    if (op == CZ_P_SHL || op == CZ_P_SHR) {
        if (lt->kind != CZ_TY_VEC || !is_int(rt) || !is_const(*rs)) {
            SERR(s, pos, "a vector is shifted by a constant number of bits ('%s' and '%s')", cz_ts(lt), cz_ts(rt));
            return &cz_t_err;
        }
        if (!vec_op_ok(s, pos, op, lt)) return &cz_t_err;
        unsigned bits = (unsigned)cz_sizeof(lt->base) * 8;
        if ((*rs)->cv.i < 0 || (uint64_t)(*rs)->cv.i >= bits) {
            SERR(s, (*rs)->pos, "a shift count of %lld is outside 0 to %u for '%s'", (long long)(*rs)->cv.i, bits - 1, cz_ts(lt));
            return &cz_t_err;
        }
        return cz_unqualified(s->c, lt);
    }
    if (lt->kind == CZ_TY_VEC && rt->kind == CZ_TY_VEC) {
        if (!cz_same(lt, rt)) {
            SERR(s, pos, "invalid operands to '%s': '%s' and '%s' (cast one of them)", ops, cz_ts(lt), cz_ts(rt));
            return &cz_t_err;
        }
        v = lt;
    } else if (lt->kind == CZ_TY_VEC && cz_is_arith(rt)) {
        v = lt;
        if (!v->raw && !sx_convert(s, rs, v->base, "using a number as a vector operand")) return &cz_t_err;
        if (v->raw) { SERR(s, pos, "invalid operands to '%s': '%s' and '%s'", ops, cz_ts(lt), cz_ts(rt)); return &cz_t_err; }
        *rs = sx_conv(s, *rs, cz_unqualified(s->c, v));
    } else if (rt->kind == CZ_TY_VEC && cz_is_arith(lt) && !assign) {
        v = rt;
        if (v->raw) { SERR(s, pos, "invalid operands to '%s': '%s' and '%s'", ops, cz_ts(lt), cz_ts(rt)); return &cz_t_err; }
        if (!sx_convert(s, ls, v->base, "using a number as a vector operand")) return &cz_t_err;
        *ls = sx_conv(s, *ls, cz_unqualified(s->c, v));
    } else {
        SERR(s, pos, "invalid operands to '%s': '%s' and '%s'", ops, cz_ts(lt), cz_ts(rt));
        return &cz_t_err;
    }
    if (!vec_op_ok(s, pos, op, v)) return &cz_t_err;
    switch (op) {
    case CZ_P_EQ: case CZ_P_NE: case CZ_P_LT: case CZ_P_LE: case CZ_P_GT: case CZ_P_GE:
        return (cz_type *)cz_vec_mask(v);
    default: return cz_unqualified(s->c, v);
    }
}

static cz_type *vec_binary(S *s, cz_node *n) { return vec_operands(s, n->pos, n->op, &n->kids[0], &n->kids[1], false); }

static cz_type *vec_unary(S *s, cz_node *n, cz_type *t) {
    int op = n->op;
    if (op == CZ_P_NOT) { SERR(s, n->pos, "'!' needs a number or a pointer, not '%s'", cz_ts(t)); return &cz_t_err; }
    if (op != CZ_P_MINUS && op != CZ_P_PLUS && op != CZ_P_TILDE) { SERR(s, n->pos, "invalid operand to unary '%s': '%s'", cz_tok_name(op), cz_ts(t)); return &cz_t_err; }
    if (op == CZ_P_PLUS) { if (t->raw) { SERR(s, n->pos, "unary '+' is not defined for vec128"); return &cz_t_err; } return cz_unqualified(s->c, t); }
    if (op == CZ_P_MINUS && t->raw) { SERR(s, n->pos, "unary '-' is not defined for vec128"); return &cz_t_err; }
    if (!vec_op_ok(s, n->pos, op, t)) return &cz_t_err;
    return cz_unqualified(s->c, t);
}

static int assign_binop(int op) {
    switch (op) {
    case CZ_P_ADD_ASSIGN: return CZ_P_PLUS;
    case CZ_P_SUB_ASSIGN: return CZ_P_MINUS;
    case CZ_P_MUL_ASSIGN: return CZ_P_STAR;
    case CZ_P_DIV_ASSIGN: return CZ_P_SLASH;
    case CZ_P_MOD_ASSIGN: return CZ_P_PERCENT;
    case CZ_P_AND_ASSIGN: return CZ_P_AMP;
    case CZ_P_OR_ASSIGN: return CZ_P_PIPE;
    case CZ_P_XOR_ASSIGN: return CZ_P_CARET;
    case CZ_P_SHL_ASSIGN: return CZ_P_SHL;
    default: return CZ_P_SHR;
    }
}

static cz_type *vec_assign(S *s, cz_node *n, cz_type *res) {
    cz_type *r = vec_operands(s, n->pos, assign_binop(n->op), &n->kids[0], &n->kids[1], true);
    if (IS_ERR(r)) return r;
    if (!cz_same(r, res)) { SERR(s, n->pos, "invalid operands to '%s': '%s' and '%s'", cz_tok_name(n->op), cz_ts(res), cz_ts(n->kids[1]->type)); return &cz_t_err; }
    return res;
}

/* Vector functions that need no declaration (a program's own function of the same name wins). */
enum { VI_MIN, VI_MAX, VI_ABS, VI_SQRT, VI_FMA, VI_SELECT, VI_SUM, VI_HMIN, VI_HMAX, VI_MASK, VI_SHUFFLE, VI_ZIP_LO, VI_ZIP_HI,
       VI_UNZIP_EVEN, VI_UNZIP_ODD, VI_TOFLOAT, VI_TOINT, VI_COUNT };
static const struct { const char *name; int nargs; } vi_table[VI_COUNT] = {
    { "vmin", 2 }, { "vmax", 2 }, { "vabs", 1 }, { "vsqrt", 1 }, { "vfma", 3 }, { "vselect", 3 }, { "vsum", 1 }, { "vhmin", 1 },
    { "vhmax", 1 }, { "vmask", 1 }, { "vshuffle", 2 }, { "vzip_lo", 2 }, { "vzip_hi", 2 }, { "vunzip_even", 2 }, { "vunzip_odd", 2 },
    { "vtofloat", 1 }, { "vtoint", 1 },
};

static int vi_find(const cz_token *t) {
    for (int i = 0; i < VI_COUNT; i++)
        if (strlen(vi_table[i].name) == t->len && memcmp(vi_table[i].name, t->text, t->len) == 0) return i;
    return -1;
}

static cz_type *vec_intrinsic(S *s, cz_node *n, int id) {
    cz_node *callee = n->kids[0];
    const char *nm = vi_table[id].name;
    uint32_t na = n->nkids - 1;
    bool bad = false;
    for (uint32_t i = 1; i < n->nkids; i++) if (IS_ERR(sx_rvalue(s, KID(n, i)))) bad = true;
    if (bad) return &cz_t_err;
    if (na != (uint32_t)vi_table[id].nargs) {
        SERR(s, n->pos, "too %s arguments to '%s': expected %d, got %u", na < (uint32_t)vi_table[id].nargs ? "few" : "many", nm, vi_table[id].nargs, na);
        return &cz_t_err;
    }
    cz_type *a = n->kids[1]->type;
    for (uint32_t i = 1; i <= na; i++)
        if (n->kids[i]->type->kind != CZ_TY_VEC) {
            SERR(s, n->kids[i]->pos, "argument %u of '%s' must be a vector, not '%s'", i, nm, cz_ts(n->kids[i]->type));
            return &cz_t_err;
        }
    if (id != VI_SELECT && id != VI_MASK && id != VI_SHUFFLE && a->raw) {
        SERR(s, n->pos, "'%s' needs a vector with lanes, not vec128", nm);
        return &cz_t_err;
    }
    cz_type *res = cz_unqualified(s->c, a);
    bool fl = vec_is_float(a);
    unsigned lb = (unsigned)cz_sizeof(a->base);
    /* the arguments after the first must have the first one's type (except where noted) */
    for (uint32_t i = 2; i <= na; i++) {
        if (id == VI_SELECT && i == 2) continue;
        if (id == VI_SHUFFLE) continue;
        if (!cz_same(n->kids[i]->type, id == VI_SELECT ? n->kids[2]->type : a)) {
            if (id == VI_SELECT && i == 3) {
                if (!cz_same(n->kids[3]->type, n->kids[2]->type)) {
                    SERR(s, n->kids[3]->pos, "'vselect' needs two vectors of the same type, not '%s' and '%s'", cz_ts(n->kids[2]->type), cz_ts(n->kids[3]->type));
                    return &cz_t_err;
                }
                continue;
            }
            SERR(s, n->kids[i]->pos, "argument %u of '%s' must be '%s', not '%s'", i, nm, cz_ts(a), cz_ts(n->kids[i]->type));
            return &cz_t_err;
        }
    }
    switch (id) {
    case VI_MIN: case VI_MAX:
        if (!fl && lb == 8) { SERR(s, n->pos, "'%s' is not available for 64-bit integer lanes", nm); return &cz_t_err; }
        break;
    case VI_ABS:
        if (!fl && !a->base->is_signed) { SERR(s, n->pos, "'vabs' needs a float or signed integer vector, not '%s'", cz_ts(a)); return &cz_t_err; }
        break;
    case VI_SQRT: case VI_FMA:
        if (!fl) { SERR(s, n->pos, "'%s' needs a float vector, not '%s'", nm, cz_ts(a)); return &cz_t_err; }
        break;
    case VI_SELECT: res = cz_unqualified(s->c, n->kids[2]->type); break;
    case VI_SUM: case VI_HMIN: case VI_HMAX:
        if (id == VI_HMAX && !fl && !a->base->is_signed) { SERR(s, n->pos, "'vhmax' is not available for unsigned lanes"); return &cz_t_err; }
        if (id == VI_HMIN && !fl && !a->base->is_signed && lb == 8) { SERR(s, n->pos, "'vhmin' is not available for 64-bit unsigned lanes"); return &cz_t_err; }
        res = cz_unqualified(s->c, a->base);
        break;
    case VI_MASK: res = &cz_t_u32; break;
    case VI_SHUFFLE:
        if (n->kids[2]->type->kind != CZ_TY_VEC || cz_sizeof(n->kids[2]->type) != 16) { SERR(s, n->pos, "the second argument of 'vshuffle' is a vector of byte indices"); return &cz_t_err; }
        break;
    case VI_ZIP_LO: case VI_ZIP_HI: case VI_UNZIP_EVEN: case VI_UNZIP_ODD: break;
    case VI_TOFLOAT:
        if (a->base->kind != CZ_TY_INT || !a->base->is_signed || (lb != 4 && lb != 8)) { SERR(s, n->pos, "'vtofloat' converts int32x4 or int64x2, not '%s'", cz_ts(a)); return &cz_t_err; }
        res = lb == 4 ? &cz_t_vec[8] : &cz_t_vec[9];
        break;
    case VI_TOINT:
        if (!fl) { SERR(s, n->pos, "'vtoint' converts float32x4 or float64x2, not '%s'", cz_ts(a)); return &cz_t_err; }
        res = lb == 4 ? &cz_t_vec[2] : &cz_t_vec[3];
        break;
    default: break;
    }
    callee->type = &cz_t_void;                       /* marks the callee as done: the node is not a function reference */
    callee->cv.i = id;
    callee->aux = (void *)&vi_table[id];
    return res;
}

static cz_type *binary(S *s, cz_node *n) {
    int op = n->op;
    cz_type *lt = sx_rvalue(s, KID(n, 0));
    cz_type *rt = sx_rvalue(s, KID(n, 1));
    if (IS_ERR(lt) || IS_ERR(rt)) return &cz_t_err;
    const char *ops = cz_tok_name(op);
    cz_node *l = n->kids[0], *r = n->kids[1];

    if (op == CZ_P_COMMA) return rt->kind == CZ_TY_NULL ? rt : cz_unqualified(s->c, rt);
    if (lt->kind == CZ_TY_VEC || rt->kind == CZ_TY_VEC) return vec_binary(s, n);

    if (is_relational(op)) {
        bool eq = op == CZ_P_EQ || op == CZ_P_NE;
        if (cz_is_arith(lt) && cz_is_arith(rt)) {
            cz_type *ct = common_type(lt, rt);
            to_type(s, KID(n, 0), ct);
            to_type(s, KID(n, 1), ct);
            l = n->kids[0];
            r = n->kids[1];
            if (is_const(l) && is_const(r)) {
                n->flags |= CZ_NF_CONST;
                n->cv.i = is_float(ct) ? compare_float(op, l->cv.f, r->cv.f) : compare_int(op, ct, l->cv.u, r->cv.u);
            }
            return &cz_t_bool;
        }
        bool lp = is_ptr(lt) || lt->kind == CZ_TY_NULL, rp = is_ptr(rt) || rt->kind == CZ_TY_NULL;
        if (lp && rp) {
            if (lt->kind == CZ_TY_NULL && rt->kind == CZ_TY_NULL) return &cz_t_bool;
            if (lt->kind == CZ_TY_NULL) { if (!sx_convert(s, KID(n, 0), rt, "comparing")) return &cz_t_err; return &cz_t_bool; }
            if (rt->kind == CZ_TY_NULL) { if (!sx_convert(s, KID(n, 1), lt, "comparing")) return &cz_t_err; return &cz_t_bool; }
            bool lv = lt->base->kind == CZ_TY_VOID, rv = rt->base->kind == CZ_TY_VOID;
            if (!(cz_same(lt->base, rt->base) || ((lv || rv) && !is_func_ptr(lt) && !is_func_ptr(rt)))) {
                SERR(s, n->pos, "comparison of distinct pointer types '%s' and '%s'", cz_ts(lt), cz_ts(rt));
                return &cz_t_err;
            }
            if (!eq && is_func_ptr(lt)) {
                SERR(s, n->pos, "function pointers cannot be ordered with '%s'", ops);
                return &cz_t_err;
            }
            return &cz_t_bool;
        }
        if (lt->kind == CZ_TY_STRING && rt->kind == CZ_TY_STRING) return &cz_t_bool;
        SERR(s, n->pos, "invalid operands to '%s': '%s' and '%s'", ops, cz_ts(lt), cz_ts(rt));
        return &cz_t_err;
    }

    if (op == CZ_P_PLUS || op == CZ_P_MINUS) {
        if (is_ptr(lt) && is_int(rt)) {
            if (!pointee_ok(s, n, lt, ops)) return &cz_t_err;
            to_type(s, KID(n, 1), &cz_t_i64);
            return cz_unqualified(s->c, lt);
        }
        if (op == CZ_P_PLUS && is_int(lt) && is_ptr(rt)) {
            if (!pointee_ok(s, n, rt, ops)) return &cz_t_err;
            to_type(s, KID(n, 0), &cz_t_i64);
            return cz_unqualified(s->c, rt);
        }
        if (op == CZ_P_MINUS && is_ptr(lt) && is_ptr(rt)) {
            if (!pointee_ok(s, n, lt, ops)) return &cz_t_err;
            if (!cz_same(lt->base, rt->base)) {
                SERR(s, n->pos, "subtracting pointers of distinct types '%s' and '%s'", cz_ts(lt), cz_ts(rt));
                return &cz_t_err;
            }
            return &cz_t_i64;
        }
    }

    bool need_int = op == CZ_P_PERCENT || op == CZ_P_SHL || op == CZ_P_SHR || op == CZ_P_AMP ||
                    op == CZ_P_PIPE || op == CZ_P_CARET;
    if (!cz_is_arith(lt) || !cz_is_arith(rt) || (need_int && (is_float(lt) || is_float(rt)))) {
        SERR(s, n->pos, "invalid operands to '%s': '%s' and '%s'", ops, cz_ts(lt), cz_ts(rt));
        return &cz_t_err;
    }
    cz_type *ct;
    if (op == CZ_P_SHL || op == CZ_P_SHR) {
        ct = sx_promote(lt);
        to_type(s, KID(n, 0), ct);
        to_type(s, KID(n, 1), sx_promote(rt));
        r = n->kids[1];
        if (is_const(r) && (r->cv.i < 0 || (uint64_t)r->cv.i >= cz_bits(ct)))
            SWARN(s, r->pos, "shift count %lld is out of range for '%s' (it is masked to %u bits)",
                  (long long)r->cv.i, cz_ts(ct), cz_bits(ct));
    } else {
        ct = common_type(lt, rt);
        to_type(s, KID(n, 0), ct);
        to_type(s, KID(n, 1), ct);
    }
    l = n->kids[0];
    r = n->kids[1];
    if (is_const(l) && is_const(r)) {
        if (is_float(ct)) {
            double a = l->cv.f, b = r->cv.f, v = 0;
            switch (op) {
            case CZ_P_PLUS: v = a + b; break;
            case CZ_P_MINUS: v = a - b; break;
            case CZ_P_STAR: v = a * b; break;
            default: v = a / b; break;
            }
            n->cv.f = ct->bytes == 4 ? (double)(float)v : v;
            n->flags |= CZ_NF_CONST;
        } else {
            uint64_t v;
            if (fold_int(op, ct, l->cv.u, r->cv.u, &v)) {
                n->cv.u = v;
                n->flags |= CZ_NF_CONST;
            } else {
                SWARN(s, n->pos, "division by zero (it traps at run time)");
            }
        }
    } else if ((op == CZ_P_SLASH || op == CZ_P_PERCENT) && !is_float(ct) && is_const(r) && r->cv.i == 0) {
        SWARN(s, n->pos, "division by zero (it traps at run time)");
    }
    return ct;
}

/* ── Unary operators ─────────────────────────────────────────────────────── */

static bool modifiable(S *s, cz_node *n, const char *what) {
    cz_type *t = n->type;
    if (IS_ERR(t)) return false;
    if (!(n->flags & CZ_NF_LVALUE)) {
        SERR(s, n->pos, "%s needs a variable or other assignable place, not an expression of type '%s'", what, cz_ts(t));
        return false;
    }
    if (t->kind == CZ_TY_ARRAY || t->kind == CZ_TY_FUNC) {
        SERR(s, n->pos, "%s: cannot assign to '%s'", what, cz_ts(t));
        return false;
    }
    if (t->quals & CZ_Q_CONST) {
        SERR(s, n->pos, "%s: '%s' is read-only", what, cz_ts(t));
        return false;
    }
    if (!cz_is_complete(t)) {
        SERR(s, n->pos, "%s: '%s' is incomplete", what, cz_ts(t));
        return false;
    }
    return true;
}

static bool is_bitfield(const cz_node *n) {
    return (n->kind == CZ_N_MEMBER || n->kind == CZ_N_ARROW) && n->aux && ((const cz_member *)n->aux)->is_bit;
}

static cz_type *unary(S *s, cz_node *n) {
    int op = n->op;
    cz_node **k = KID(n, 0);
    switch (op) {
    case CZ_P_AMP: {
        cz_type *t = sx_expr(s, k);
        if (IS_ERR(t)) return t;
        if (t->kind == CZ_TY_FUNC) return cz_ptr_to(s->c, t, 0);
        if (!((*k)->flags & CZ_NF_LVALUE)) {
            SERR(s, n->pos, "cannot take the address of an expression of type '%s'", cz_ts(t));
            return &cz_t_err;
        }
        if (is_bitfield(*k)) {
            SERR(s, n->pos, "cannot take the address of a bit-field");
            return &cz_t_err;
        }
        sx_mark_addr(*k);
        return cz_ptr_to(s->c, t, 0);
    }
    case CZ_P_STAR: {
        cz_type *t = sx_rvalue(s, k);
        if (IS_ERR(t)) return t;
        if (!is_ptr(t)) {
            SERR(s, n->pos, "cannot dereference '%s'", cz_ts(t));
            return &cz_t_err;
        }
        if (t->base->kind == CZ_TY_VOID) {
            SERR(s, n->pos, "cannot dereference a pointer to void");
            return &cz_t_err;
        }
        if (t->base->kind != CZ_TY_FUNC) n->flags |= CZ_NF_LVALUE;
        return t->base;
    }
    case CZ_P_INC: case CZ_P_DEC: {
        cz_type *t = sx_expr(s, k);
        if (IS_ERR(t)) return t;
        if (!modifiable(s, *k, cz_tok_name(op))) return &cz_t_err;
        if (!cz_is_arith(t) && !(is_ptr(t) && pointee_ok(s, n, t, cz_tok_name(op)))) {
            if (!is_ptr(t)) SERR(s, n->pos, "'%s' needs a number or a pointer, not '%s'", cz_tok_name(op), cz_ts(t));
            return &cz_t_err;
        }
        return cz_unqualified(s->c, t);
    }
    default: break;
    }
    cz_type *t = sx_rvalue(s, k);
    if (IS_ERR(t)) return t;
    cz_node *a = *k;
    if (t->kind == CZ_TY_VEC) return vec_unary(s, n, t);
    if (op == CZ_P_NOT) {
        if (!cz_is_scalar(t)) {
            SERR(s, n->pos, "'!' needs a number or a pointer, not '%s'", cz_ts(t));
            return &cz_t_err;
        }
        if (is_const(a)) {
            n->flags |= CZ_NF_CONST;
            n->cv.i = is_float(t) ? a->cv.f == 0 : a->cv.i == 0;
        }
        return &cz_t_bool;
    }
    if (!cz_is_arith(t) || (op == CZ_P_TILDE && is_float(t))) {
        SERR(s, n->pos, "invalid operand to unary '%s': '%s'", cz_tok_name(op), cz_ts(t));
        return &cz_t_err;
    }
    cz_type *pt = sx_promote(t);
    to_type(s, k, pt);
    a = *k;
    if (is_const(a)) {
        n->flags |= CZ_NF_CONST;
        if (is_float(pt)) n->cv.f = op == CZ_P_MINUS ? -a->cv.f : a->cv.f;
        else if (op == CZ_P_MINUS) n->cv.i = sx_norm(pt, 0 - a->cv.u);
        else if (op == CZ_P_TILDE) n->cv.i = sx_norm(pt, ~a->cv.u);
        else n->cv.i = a->cv.i;
    }
    return pt;
}

/* ── Assignment ──────────────────────────────────────────────────────────── */

static cz_type *assign(S *s, cz_node *n) {
    int op = n->op;
    cz_type *lt = sx_expr(s, KID(n, 0));
    cz_type *rt = sx_rvalue(s, KID(n, 1));
    if (IS_ERR(lt) || IS_ERR(rt)) return &cz_t_err;
    if (!modifiable(s, n->kids[0], "assignment")) return &cz_t_err;
    cz_type *res = cz_unqualified(s->c, lt);
    if (op == CZ_P_ASSIGN) {
        if (!sx_convert(s, KID(n, 1), res, "assigning")) return &cz_t_err;
        return res;
    }
    const char *ops = cz_tok_name(op);
    if (lt->kind == CZ_TY_VEC) return vec_assign(s, n, res);
    if ((op == CZ_P_ADD_ASSIGN || op == CZ_P_SUB_ASSIGN) && is_ptr(lt) && is_int(rt)) {
        if (!pointee_ok(s, n, lt, ops)) return &cz_t_err;
        to_type(s, KID(n, 1), &cz_t_i64);
        return res;
    }
    bool need_int = op != CZ_P_ADD_ASSIGN && op != CZ_P_SUB_ASSIGN && op != CZ_P_MUL_ASSIGN && op != CZ_P_DIV_ASSIGN;
    if (!cz_is_arith(lt) || !cz_is_arith(rt) || (need_int && (is_float(lt) || is_float(rt)))) {
        SERR(s, n->pos, "invalid operands to '%s': '%s' and '%s'", ops, cz_ts(lt), cz_ts(rt));
        return &cz_t_err;
    }
    if (op == CZ_P_SHL_ASSIGN || op == CZ_P_SHR_ASSIGN) to_type(s, KID(n, 1), sx_promote(rt));
    else to_type(s, KID(n, 1), common_type(lt, rt));
    if ((op == CZ_P_DIV_ASSIGN || op == CZ_P_MOD_ASSIGN) && !is_float(rt) && is_const(n->kids[1]) && n->kids[1]->cv.i == 0)
        SWARN(s, n->pos, "division by zero (it traps at run time)");
    return res;
}

/* ── Conditional ─────────────────────────────────────────────────────────── */

static cz_type *conditional(S *s, cz_node *n) {
    bool ok = sx_cond(s, KID(n, 0));
    cz_type *a = sx_rvalue(s, KID(n, 1));
    cz_type *b = sx_rvalue(s, KID(n, 2));
    if (!ok || IS_ERR(a) || IS_ERR(b)) return &cz_t_err;
    cz_type *res;
    if (cz_is_arith(a) && cz_is_arith(b)) {
        res = common_type(a, b);
        if (a->kind == CZ_TY_BOOL && b->kind == CZ_TY_BOOL) res = &cz_t_bool;
        to_type(s, KID(n, 1), res);
        to_type(s, KID(n, 2), res);
    } else if (a->kind == CZ_TY_VOID && b->kind == CZ_TY_VOID) {
        res = &cz_t_void;
    } else if (is_ptr(a) || is_ptr(b) || a->kind == CZ_TY_NULL || b->kind == CZ_TY_NULL) {
        if (a->kind == CZ_TY_NULL && b->kind == CZ_TY_NULL) res = a;
        else if (a->kind == CZ_TY_NULL) { res = cz_unqualified(s->c, b); if (!is_ptr(b)) goto bad; }
        else if (b->kind == CZ_TY_NULL) { res = cz_unqualified(s->c, a); if (!is_ptr(a)) goto bad; }
        else if (!is_ptr(a) || !is_ptr(b)) goto bad;
        else if (cz_same(a->base, b->base)) res = cz_ptr_to(s->c, cz_qualified(s->c, a->base, b->base->quals), 0);
        else if (a->base->kind == CZ_TY_VOID && b->base->kind != CZ_TY_FUNC) res = cz_ptr_to(s->c, cz_qualified(s->c, a->base, b->base->quals), 0);
        else if (b->base->kind == CZ_TY_VOID && a->base->kind != CZ_TY_FUNC) res = cz_ptr_to(s->c, cz_qualified(s->c, b->base, a->base->quals), 0);
        else {
            SERR(s, n->pos, "'?:' branches have distinct pointer types '%s' and '%s'", cz_ts(a), cz_ts(b));
            return &cz_t_err;
        }
        if (res->kind == CZ_TY_PTR) {
            if (!sx_convert(s, KID(n, 1), res, "converting a '?:' branch") || !sx_convert(s, KID(n, 2), res, "converting a '?:' branch"))
                return &cz_t_err;
        }
    } else if (cz_same(a, b) && (a->kind == CZ_TY_STRING || a->kind == CZ_TY_STRUCT || a->kind == CZ_TY_UNION || a->kind == CZ_TY_VEC)) {
        res = cz_unqualified(s->c, a);
    } else {
    bad:
        SERR(s, n->pos, "'?:' branches have incompatible types '%s' and '%s'", cz_ts(a), cz_ts(b));
        return &cz_t_err;
    }
    cz_node *c = n->kids[0], *x = n->kids[1], *y = n->kids[2];
    if (is_const(c) && res->kind != CZ_TY_VOID) {
        bool t = is_float(c->type) ? c->cv.f != 0 : c->cv.i != 0;
        const cz_node *pick = t ? x : y;
        if (is_const(pick)) {
            n->flags |= CZ_NF_CONST;
            n->cv = pick->cv;
        }
    }
    return res;
}

/* ── Casts ───────────────────────────────────────────────────────────────── */

static cz_type *cast(S *s, cz_node *n) {
    cz_type *to = sx_type_name(s, n->kids[0]);
    cz_type *from = sx_rvalue(s, KID(n, 1));
    if (IS_ERR(to) || IS_ERR(from)) return &cz_t_err;
    cz_node *x = n->kids[1];
    cz_type *res = cz_unqualified(s->c, to);
    if (to->kind == CZ_TY_VOID) return res;
    bool ok = false;
    if (to->kind == CZ_TY_VEC) {                     /* another vector (same bits), or a number (in every lane) */
        if (from->kind == CZ_TY_VEC) {
            if (cz_sizeof(from) != cz_sizeof(to)) { SERR(s, n->pos, "cannot cast '%s' to '%s'", cz_ts(from), cz_ts(to)); return &cz_t_err; }
        } else if (cz_is_arith(from)) {
            n->kids[1] = sx_conv(s, n->kids[1], to->base);
        } else { SERR(s, n->pos, "cannot cast '%s' to '%s'", cz_ts(from), cz_ts(to)); return &cz_t_err; }
        return res;
    }
    if (from->kind == CZ_TY_VEC && !cz_same(from, to)) { SERR(s, n->pos, "cannot cast the vector '%s' to '%s' (use v[i] for a lane)", cz_ts(from), cz_ts(to)); return &cz_t_err; }
    if (cz_same(from, to)) ok = true;
    else if (to->kind == CZ_TY_ARRAY || to->kind == CZ_TY_FUNC || to->kind == CZ_TY_STRUCT || to->kind == CZ_TY_UNION ||
             to->kind == CZ_TY_STRING) ok = false;
    else if (cz_is_arith(to) && cz_is_arith(from)) ok = true;
    else if (to->kind == CZ_TY_BOOL && (is_ptr(from) || from->kind == CZ_TY_NULL)) ok = true;
    else if (is_ptr(to)) {
        if (from->kind == CZ_TY_NULL) ok = true;
        else if (is_ptr(from)) ok = is_func_ptr(from) == is_func_ptr(to);
        else if (is_int(from)) ok = !is_func_ptr(to) || (is_const(x) && x->cv.i == 0);
        if (is_ptr(from) && is_func_ptr(from) != is_func_ptr(to)) {
            SERR(s, n->pos, "cannot cast between a function pointer and a data pointer ('%s' to '%s')", cz_ts(from), cz_ts(to));
            return &cz_t_err;
        }
    } else if (is_int(to) && (is_ptr(from) || from->kind == CZ_TY_NULL)) {
        ok = !is_func_ptr(from) || cz_bits(to) == 64;
        if (!ok) {
            SERR(s, n->pos, "a function pointer can only be cast to a 64-bit integer, not '%s'", cz_ts(to));
            return &cz_t_err;
        }
    }
    if (!ok) {
        SERR(s, n->pos, "cannot cast '%s' to '%s'", cz_ts(from), cz_ts(to));
        return &cz_t_err;
    }
    if (is_const(x) && (cz_is_arith(res) || is_ptr(res))) {
        cz_node tmp = *n;
        if (fold_value(from, res, x, &tmp)) {
            n->cv = tmp.cv;
            n->flags |= CZ_NF_CONST;
        } else if (is_float(from) && is_int(res)) {
            SWARN(s, n->pos, "constant %g does not fit in '%s'", x->cv.f, cz_ts(res));
        }
    }
    return res;
}

/* ── Calls, members, subscripts ──────────────────────────────────────────── */

static cz_type *call(S *s, cz_node *n) {
    if (n->kids[0]->kind == CZ_N_NAME && !sx_lookup(s, n->kids[0]->tok.text, n->kids[0]->tok.len)) {
        int id = vi_find(&n->kids[0]->tok);
        if (id >= 0) return vec_intrinsic(s, n, id);
    }
    bool args_done = false;
    cz_sym *gen = sx_generic_func(s, n->kids[0]);
    if (gen) {                          /* a generic function called by name: the argument types give the type arguments */
        cz_node *callee = n->kids[0];
        cz_type *ta[CZ_MAX_TPARAMS] = { 0 };
        bool ok = true;
        for (uint32_t i = 1; i < n->nkids; i++) if (IS_ERR(sx_rvalue(s, KID(n, i)))) ok = false;
        args_done = true;
        if (!ok || !sx_infer(s, gen, n->kids + 1, n->nkids - 1, ta, n->pos)) return &cz_t_err;
        cz_sym *inst = sx_inst_func(s, gen, ta, ((cz_node *)gen->decl)->op, n->pos);
        if (!inst) return &cz_t_err;
        callee->tok.text = inst->name;
        callee->tok.len = inst->namelen;
    }
    cz_type *ft = sx_rvalue(s, KID(n, 0));
    bool bad = IS_ERR(ft);
    for (uint32_t i = 1; i < n->nkids && !args_done; i++) {
        sx_rvalue(s, KID(n, i));
    }
    if (bad) return &cz_t_err;
    if (!is_ptr(ft) || ft->base->kind != CZ_TY_FUNC) {
        SERR(s, n->pos, "'%s' is not a function", cz_ts(ft));
        return &cz_t_err;
    }
    cz_type *f = ft->base;
    cz_node *callee = n->kids[0];
    const char *name = "the function";
    char buf[96];
    if (callee->kind == CZ_N_CONV && callee->kids[0]->kind == CZ_N_NAME) {
        const cz_token *t = &callee->kids[0]->tok;
        snprintf(buf, sizeof buf, "'%.*s'", (int)t->len, t->text);
        name = buf;
    }
    uint32_t nargs = n->nkids - 1;
    uint32_t nfixed = f->variadic ? f->nparams - 1 : f->nparams;
    if (f->variadic ? nargs < nfixed : nargs != f->nparams) {
        SERR(s, n->pos, "too %s arguments to %s: expected %s%u, got %u", nargs < nfixed ? "few" : "many", name, f->variadic ? "at least " : "", nfixed, nargs);
        return &cz_t_err;
    }
    bool ok = true;
    bool forward = f->variadic && nargs == nfixed + 1 && !IS_ERR(n->kids[nargs]->type) &&
                   cz_same_q(n->kids[nargs]->type, f->params[nfixed]);      /* f(a, xs): pass the collected arguments on */
    if (forward) nfixed++;
    if (f->variadic && !forward) {  /* the extra arguments become one VARARGS node of the type of the last parameter */
        uint32_t nx = nargs - nfixed;
        cz_node *va = cz_alloc(&s->c->arena, sizeof *va);
        memset(va, 0, sizeof *va);
        va->kind = CZ_N_VARARGS;
        va->pos = nx ? n->kids[nfixed + 1]->pos : n->pos;
        va->tok.kind = CZ_T_EOF;
        va->nkids = nx;
        va->kids = nx ? cz_alloc(&s->c->arena, nx * sizeof *va->kids) : NULL;
        va->type = f->params[nfixed];
        for (uint32_t i = 0; i < nx; i++) {
            cz_node **slot = &n->kids[nfixed + 1 + i];
            cz_type *t = (*slot)->type;
            if (IS_ERR(t)) { ok = false; va->kids[i] = *slot; continue; }
            if (t->kind == CZ_TY_FLOAT && t->bytes == 4) {
                if (!sx_convert(s, slot, &cz_t_f64, "passing a float32 as an extra argument")) ok = false;
            } else if (!cz_vararg_kind(t)) {
                SERR(s, (*slot)->pos, "extra argument %u has type '%s'; pass a number, a string or a pointer", i + 1, cz_ts(t));
                ok = false;
            }
            va->kids[i] = *slot;
        }
        cz_node **nk = cz_alloc(&s->c->arena, (nfixed + 2) * sizeof *nk);
        memcpy(nk, n->kids, (nfixed + 1) * sizeof *nk);
        nk[nfixed + 1] = va;
        n->kids = nk;
        n->nkids = nfixed + 2;
        nargs = nfixed + 1;
    }
    for (uint32_t i = 0; i < (f->variadic && !forward ? nfixed : nargs); i++) {
        char what[64];
        snprintf(what, sizeof what, "passing argument %u", i + 1);
        if (IS_ERR(n->kids[i + 1]->type)) { ok = false; continue; }
        if (!sx_convert(s, KID(n, i + 1), f->params[i], what)) ok = false;
        else if ((f->params[i]->kind == CZ_TY_STRUCT || f->params[i]->kind == CZ_TY_UNION) && !cz_is_complete(f->params[i])) {
            SERR(s, n->kids[i + 1]->pos, "argument %u has incomplete type '%s'", i + 1, cz_ts(f->params[i]));
            ok = false;
        }
    }
    if (!ok) return &cz_t_err;
    if (f->base->kind != CZ_TY_VOID && !cz_is_complete(f->base)) {
        SERR(s, n->pos, "the function returns the incomplete type '%s'", cz_ts(f->base));
        return &cz_t_err;
    }
    return cz_unqualified(s->c, f->base);
}

static cz_type *member(S *s, cz_node *n) {
    bool arrow = n->kind == CZ_N_ARROW;
    cz_type *bt = arrow ? sx_rvalue(s, KID(n, 0)) : sx_expr(s, KID(n, 0));
    if (IS_ERR(bt)) return bt;
    cz_node *base = n->kids[0];
    cz_type *agg = bt;
    unsigned quals = 0;
    bool base_lv = base->flags & CZ_NF_LVALUE;
    if (arrow) {
        if (!is_ptr(bt) || !(bt->base->kind == CZ_TY_STRUCT || bt->base->kind == CZ_TY_UNION || bt->base->kind == CZ_TY_STRING)) {
            SERR(s, n->pos, "'->' needs a pointer to a struct or union, not '%s'", cz_ts(bt));
            return &cz_t_err;
        }
        agg = bt->base;
        base_lv = true;
    } else if (!(bt->kind == CZ_TY_STRUCT || bt->kind == CZ_TY_UNION || bt->kind == CZ_TY_STRING)) {
        SERR(s, n->pos, "'.' needs a struct or union, not '%s'", cz_ts(bt));
        return &cz_t_err;
    }
    quals = agg->quals;
    if ((agg->kind == CZ_TY_STRUCT || agg->kind == CZ_TY_UNION) && !agg->tag->complete) {
        SERR(s, n->pos, "'%s' is incomplete: it has no members yet", cz_ts(agg));
        return &cz_t_err;
    }
    uint64_t off = 0;
    const cz_member *m = cz_find_member(agg, n->tok.text, n->tok.len, &off);
    if (!m) {
        SERR(s, n->pos, "'%s' has no member named '%.*s'", cz_ts(agg), (int)n->tok.len, n->tok.text);
        return &cz_t_err;
    }
    n->aux = (void *)m;
    n->cv.u = off;
    if (agg->kind != CZ_TY_STRING && base_lv) n->flags |= CZ_NF_LVALUE;
    cz_type *t = m->type;
    if (quals && t->kind != CZ_TY_ARRAY) t = cz_qualified(s->c, t, quals & (CZ_Q_CONST | CZ_Q_VOLATILE));
    else if (quals && t->kind == CZ_TY_ARRAY) t = cz_array_of(s->c, cz_qualified(s->c, t->base, quals & (CZ_Q_CONST | CZ_Q_VOLATILE)), t->len);
    return t;
}

static cz_type *index_(S *s, cz_node *n) {
    cz_type *bt = sx_rvalue(s, KID(n, 0));
    cz_type *it = sx_rvalue(s, KID(n, 1));
    if (IS_ERR(bt) || IS_ERR(it)) return &cz_t_err;
    if (!is_int(it)) {
        SERR(s, n->kids[1]->pos, "an index must be an integer, not '%s'", cz_ts(it));
        return &cz_t_err;
    }
    if (bt->kind == CZ_TY_STRING) {
        if (!sx_convert(s, KID(n, 1), &cz_t_u64, "indexing a string")) return &cz_t_err;
        return &cz_t_char;
    }
    if (bt->kind == CZ_TY_VEC) {                     /* a lane; checked like a string index (trap BOUNDS) */
        if (bt->raw) { SERR(s, n->pos, "vec128 has no lanes: cast it to a vector type first"); return &cz_t_err; }
        cz_node *idx = n->kids[1];
        if (is_const(idx) && (idx->cv.i < 0 || idx->cv.i >= bt->len)) {
            SERR(s, idx->pos, "lane %lld is outside '%s' (0 to %lld)", (long long)idx->cv.i, cz_ts(bt), (long long)bt->len - 1);
            return &cz_t_err;
        }
        to_type(s, KID(n, 1), &cz_t_i64);
        if (n->kids[0]->flags & CZ_NF_LVALUE) n->flags |= CZ_NF_LVALUE;
        return cz_qualified(s->c, bt->base, bt->quals & (CZ_Q_CONST | CZ_Q_VOLATILE));
    }
    if (!is_ptr(bt)) {
        SERR(s, n->pos, "cannot index '%s'", cz_ts(bt));
        return &cz_t_err;
    }
    if (bt->base->kind == CZ_TY_VOID || bt->base->kind == CZ_TY_FUNC || !cz_is_complete(bt->base)) {
        SERR(s, n->pos, "cannot index a pointer to '%s'", cz_ts(bt->base));
        return &cz_t_err;
    }
    cz_node *idx = n->kids[1], *base = n->kids[0];
    if (is_const(idx) && base->kind == CZ_N_CONV && base->kids[0]->type->kind == CZ_TY_ARRAY) {
        const cz_type *at = base->kids[0]->type;
        if (at->len >= 0 && (idx->cv.i < 0 || idx->cv.i >= at->len))
            SWARN(s, idx->pos, "index %lld is outside '%s'", (long long)idx->cv.i, cz_ts(at));
    }
    to_type(s, KID(n, 1), &cz_t_i64);
    n->flags |= CZ_NF_LVALUE;
    return bt->base;
}

static cz_type *slice(S *s, cz_node *n) {
    cz_type *bt = sx_rvalue(s, KID(n, 0));
    bool ok = !IS_ERR(bt);
    if (ok && bt->kind != CZ_TY_STRING) {
        SERR(s, n->pos, "only a string can be sliced, not '%s'", cz_ts(bt));
        ok = false;
    }
    for (int i = 1; i <= 2; i++) {
        if (n->kids[i]->kind == CZ_N_NONE) continue;
        cz_type *t = sx_rvalue(s, KID(n, i));
        if (IS_ERR(t)) { ok = false; continue; }
        if (!is_int(t)) {
            SERR(s, n->kids[i]->pos, "a slice bound must be an integer, not '%s'", cz_ts(t));
            ok = false;
        } else to_type(s, KID(n, i), &cz_t_u64);
    }
    if (!ok) return &cz_t_err;
    cz_node *a = n->kids[1], *b = n->kids[2];
    if (a->kind != CZ_N_NONE && b->kind != CZ_N_NONE && is_const(a) && is_const(b) && a->cv.u > b->cv.u)
        SWARN(s, n->pos, "the slice start %llu is after its end %llu (it traps at run time)",
              (unsigned long long)a->cv.u, (unsigned long long)b->cv.u);
    return &cz_t_string;
}

static cz_type *size_of(S *s, cz_node *n) {
    cz_type *t;
    cz_node *k = n->kids[0];
    if (k->kind == CZ_N_TYPE_NAME) t = sx_type_name(s, k);
    else t = sx_expr(s, KID(n, 0));
    if (IS_ERR(t)) return t;
    bool al = n->kind == CZ_N_ALIGNOF;
    if (!cz_is_complete(t)) {
        SERR(s, n->pos, "invalid application of '%s' to '%s'", al ? "alignof" : "sizeof", cz_ts(t));
        return &cz_t_err;
    }
    n->flags |= CZ_NF_CONST;
    n->cv.u = al ? cz_alignof(t) : cz_sizeof(t);
    return &cz_t_u64;
}

/* ── Entry ───────────────────────────────────────────────────────────────── */

cz_type *sx_expr(S *s, cz_node **slot) {
    cz_node *n = *slot;
    if (n->type) return n->type;
    cz_type *t = &cz_t_err;
    switch (n->kind) {
    case CZ_N_ERROR: break;
    case CZ_N_INT:
        t = int_literal(s, n);
        n->flags |= CZ_NF_CONST;
        break;
    case CZ_N_FLOAT:
        t = n->tok.flags & CZ_TF_FLOAT32 ? &cz_t_f32 : &cz_t_f64;
        n->cv.f = t->bytes == 4 ? (double)(float)n->tok.v.f : n->tok.v.f;
        n->flags |= CZ_NF_CONST;
        break;
    case CZ_N_CHAR:
        t = &cz_t_rune;
        n->cv.i = (int64_t)n->tok.v.i;
        n->flags |= CZ_NF_CONST;
        break;
    case CZ_N_STRING: t = &cz_t_string; break;
    case CZ_N_BOOL:
        t = &cz_t_bool;
        n->cv.i = n->op;
        n->flags |= CZ_NF_CONST;
        break;
    case CZ_N_NULL:
        t = &cz_t_null;
        n->flags |= CZ_NF_CONST;
        break;
    case CZ_N_TARGS: {                 /* max[int32]: the instance of a generic function, then a plain name */
        cz_node *b = n->kids[0];
        cz_sym *g = sx_generic_func(s, b);
        if (!g) {
            SERR(s, n->pos, "type arguments need the name of a generic function before '['");
            break;
        }
        uint32_t np = n->nkids - 1;
        if (np != ((cz_node *)g->decl)->op) {
            SERR(s, n->pos, "'%.*s' takes %u type argument%s, not %u", (int)g->namelen, g->name, (unsigned)((cz_node *)g->decl)->op,
                 ((cz_node *)g->decl)->op == 1 ? "" : "s", np);
            break;
        }
        cz_type *ta[CZ_MAX_TPARAMS];
        bool ok = true;
        for (uint32_t i = 0; i < np; i++) {
            ta[i] = sx_type_name(s, n->kids[i + 1]);
            if (IS_ERR(ta[i])) ok = false;
            else if (ta[i]->kind == CZ_TY_VOID || ta[i]->kind == CZ_TY_FUNC) {
                SERR(s, n->kids[i + 1]->pos, "'%s' cannot be a type argument", cz_ts(ta[i]));
                ok = false;
            }
        }
        if (!ok) break;
        cz_sym *inst = sx_inst_func(s, g, ta, np, n->pos);
        if (!inst) break;
        n->kind = CZ_N_NAME;
        n->tok = b->tok;
        n->tok.text = inst->name;
        n->tok.len = inst->namelen;
        n->nkids = 0;
        n->kids = NULL;
        return sx_expr(s, slot);
    }
    case CZ_N_NAME: {
        cz_sym *sym = sx_lookup(s, n->tok.text, n->tok.len);
        if (!sym) {
            SERR(s, n->pos, "'%.*s' is not declared", (int)n->tok.len, n->tok.text);
            break;
        }
        n->sym = sym;
        sym->used = true;
        t = sym->type;
        switch (sym->kind) {
        case CZ_SYM_TYPEDEF:
            SERR(s, n->pos, "'%.*s' is a type, not a value", (int)n->tok.len, n->tok.text);
            t = &cz_t_err;
            break;
        case CZ_SYM_GENERIC:
            SERR(s, n->pos, "'%.*s' is generic: call it, or write %.*s[Type]", (int)n->tok.len, n->tok.text, (int)n->tok.len, n->tok.text);
            t = &cz_t_err;
            break;
        case CZ_SYM_ENUMCONST:
            n->flags |= CZ_NF_CONST;
            n->cv.i = sym->value;
            break;
        case CZ_SYM_VAR:
            n->flags |= CZ_NF_LVALUE;
            if (sym->has_value) {
                n->flags |= CZ_NF_CONST;
                if (is_float(t)) n->cv.f = sym->fvalue;
                else n->cv.i = sym->value;
            }
            break;
        default: break;
        }
        break;
    }
    case CZ_N_UNARY: t = unary(s, n); break;
    case CZ_N_POSTFIX: {
        cz_type *o = sx_expr(s, KID(n, 0));
        if (IS_ERR(o)) break;
        if (!modifiable(s, n->kids[0], cz_tok_name(n->op))) break;
        if (!cz_is_arith(o) && !(is_ptr(o) && pointee_ok(s, n, o, cz_tok_name(n->op)))) {
            if (!is_ptr(o)) SERR(s, n->pos, "'%s' needs a number or a pointer, not '%s'", cz_tok_name(n->op), cz_ts(o));
            break;
        }
        t = cz_unqualified(s->c, o);
        break;
    }
    case CZ_N_BINARY: t = binary(s, n); break;
    case CZ_N_LOGICAL: {
        bool a = sx_cond(s, KID(n, 0)), b = sx_cond(s, KID(n, 1));
        if (!a || !b) break;
        t = &cz_t_bool;
        cz_node *l = n->kids[0], *r = n->kids[1];
        bool andand = n->op == CZ_P_ANDAND;
        if (is_const(l)) {
            bool lv = is_float(l->type) ? l->cv.f != 0 : l->cv.i != 0;
            if (lv != andand) { n->flags |= CZ_NF_CONST; n->cv.i = lv; }
            else if (is_const(r)) {
                n->flags |= CZ_NF_CONST;
                n->cv.i = is_float(r->type) ? r->cv.f != 0 : r->cv.i != 0;
            }
        }
        break;
    }
    case CZ_N_ASSIGN: t = assign(s, n); break;
    case CZ_N_COND: t = conditional(s, n); break;
    case CZ_N_CAST: t = cast(s, n); break;
    case CZ_N_CALL: t = call(s, n); break;
    case CZ_N_INDEX: t = index_(s, n); break;
    case CZ_N_SLICE: t = slice(s, n); break;
    case CZ_N_MEMBER: case CZ_N_ARROW: t = member(s, n); break;
    case CZ_N_SIZEOF: case CZ_N_ALIGNOF: t = size_of(s, n); break;
    case CZ_N_COMPOUND_LIT: t = sx_compound_lit(s, n); break;
    default:
        SERR(s, n->pos, "internal error: unexpected %s in an expression", cz_node_name(n->kind));
        break;
    }
    n->type = t;
    if (IS_ERR(t)) n->flags &= (uint16_t)~CZ_NF_CONST;
    return t;
}

cz_type *sx_rvalue(S *s, cz_node **slot) {
    cz_type *t = sx_expr(s, slot);
    if (IS_ERR(t)) return t;
    decay(s, slot);
    return (*slot)->type;
}
