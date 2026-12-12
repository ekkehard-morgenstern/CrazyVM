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

/* Cz types: construction, predicates, comparison, spelling and layout
 * (08-language.md §4). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "parse.h"
#include "types.h"

cz_type cz_t_void = { .kind = CZ_TY_VOID };
cz_type cz_t_bool = { .kind = CZ_TY_BOOL, .bytes = 1 };
cz_type cz_t_char = { .kind = CZ_TY_CHAR, .bytes = 1 };
cz_type cz_t_rune = { .kind = CZ_TY_RUNE, .is_signed = true, .bytes = 4 };
cz_type cz_t_string = { .kind = CZ_TY_STRING };
cz_type cz_t_null = { .kind = CZ_TY_NULL };
cz_type cz_t_err = { .kind = CZ_TY_ERROR };
cz_type cz_t_i8 = { .kind = CZ_TY_INT, .is_signed = true, .bytes = 1 };
cz_type cz_t_i16 = { .kind = CZ_TY_INT, .is_signed = true, .bytes = 2 };
cz_type cz_t_i32 = { .kind = CZ_TY_INT, .is_signed = true, .bytes = 4 };
cz_type cz_t_i64 = { .kind = CZ_TY_INT, .is_signed = true, .bytes = 8 };
cz_type cz_t_u8 = { .kind = CZ_TY_INT, .bytes = 1 };
cz_type cz_t_u16 = { .kind = CZ_TY_INT, .bytes = 2 };
cz_type cz_t_u32 = { .kind = CZ_TY_INT, .bytes = 4 };
cz_type cz_t_u64 = { .kind = CZ_TY_INT, .bytes = 8 };
cz_type cz_t_f32 = { .kind = CZ_TY_FLOAT, .bytes = 4 };
cz_type cz_t_f64 = { .kind = CZ_TY_FLOAT, .bytes = 8 };

static cz_type t_const_char = { .kind = CZ_TY_CHAR, .quals = CZ_Q_CONST, .bytes = 1 };
static cz_type t_ptr_const_char = { .kind = CZ_TY_PTR, .base = &t_const_char };
const cz_member cz_string_ptr = { .name = "ptr", .namelen = 3, .type = &t_ptr_const_char, .offset = 0 };
const cz_member cz_string_len = { .name = "len", .namelen = 3, .type = &cz_t_u64, .offset = 8 };

/* ── Construction ────────────────────────────────────────────────────────── */

static cz_type *fresh(cz_ctx *c, const cz_type *proto) {
    cz_type *t = cz_alloc(&c->arena, sizeof *t);
    *t = *proto;
    return t;
}

cz_type *cz_ptr_to(cz_ctx *c, cz_type *base, unsigned quals) {
    cz_type t = { .kind = CZ_TY_PTR, .quals = (uint8_t)quals, .base = base };
    return fresh(c, &t);
}

cz_type *cz_array_of(cz_ctx *c, cz_type *elem, int64_t len) {
    cz_type t = { .kind = CZ_TY_ARRAY, .base = elem, .len = len };
    return fresh(c, &t);
}

cz_type *cz_func_type(cz_ctx *c, cz_type *ret, cz_type **params, uint32_t n, bool variadic) {
    cz_type t = { .kind = CZ_TY_FUNC, .base = ret, .nparams = n, .variadic = variadic };
    if (n) {
        t.params = cz_alloc(&c->arena, n * sizeof *t.params);
        memcpy(t.params, params, n * sizeof *t.params);
    }
    return fresh(c, &t);
}

cz_type *cz_qualified(cz_ctx *c, cz_type *t, unsigned quals) {
    if ((t->quals | quals) == t->quals) return t;
    cz_type *q = fresh(c, t);
    q->quals = (uint8_t)(t->quals | quals);
    return q;
}

cz_type *cz_unqualified(cz_ctx *c, cz_type *t) {
    if (!t->quals) return t;
    cz_type *q = fresh(c, t);
    q->quals = 0;
    return q;
}

cz_type *cz_tag_type(cz_ctx *c, cz_tag *tag) {
    cz_type t = { .kind = (uint8_t)tag->kind, .tag = tag };
    return fresh(c, &t);
}

/* ── Predicates ──────────────────────────────────────────────────────────── */

bool cz_is_integer(const cz_type *t) {
    return t->kind == CZ_TY_BOOL || t->kind == CZ_TY_CHAR || t->kind == CZ_TY_RUNE ||
           t->kind == CZ_TY_INT || t->kind == CZ_TY_ENUM;
}
bool cz_is_arith(const cz_type *t) { return cz_is_integer(t) || t->kind == CZ_TY_FLOAT; }
bool cz_is_scalar(const cz_type *t) {
    return cz_is_arith(t) || t->kind == CZ_TY_PTR || t->kind == CZ_TY_NULL;
}
/* ── Vectors ─────────────────────────────────────────────────────────────── */

cz_type cz_t_vec[CZ_NVEC] = {
    { .kind = CZ_TY_VEC, .base = &cz_t_i8, .len = 16 },  { .kind = CZ_TY_VEC, .base = &cz_t_i16, .len = 8 },
    { .kind = CZ_TY_VEC, .base = &cz_t_i32, .len = 4 },  { .kind = CZ_TY_VEC, .base = &cz_t_i64, .len = 2 },
    { .kind = CZ_TY_VEC, .base = &cz_t_u8, .len = 16 },  { .kind = CZ_TY_VEC, .base = &cz_t_u16, .len = 8 },
    { .kind = CZ_TY_VEC, .base = &cz_t_u32, .len = 4 },  { .kind = CZ_TY_VEC, .base = &cz_t_u64, .len = 2 },
    { .kind = CZ_TY_VEC, .base = &cz_t_f32, .len = 4 },  { .kind = CZ_TY_VEC, .base = &cz_t_f64, .len = 2 },
    { .kind = CZ_TY_VEC, .base = &cz_t_u8, .len = 16, .raw = true },
};

static const char *const vec_names[CZ_NVEC] = { "int8x16", "int16x8", "int32x4", "int64x2", "uint8x16", "uint16x8", "uint32x4", "uint64x2",
                                                  "float32x4", "float64x2", "vec128" };

const char *cz_vec_name(const cz_type *t) {
    for (int i = 0; i < CZ_NVEC; i++) if (cz_same(t, &cz_t_vec[i])) return vec_names[i];
    return "vector";
}

const cz_type *cz_vec_mask(const cz_type *t) {
    switch (cz_sizeof(t->base)) {
    case 1: return &cz_t_vec[0];
    case 2: return &cz_t_vec[1];
    case 4: return &cz_t_vec[2];
    default: return &cz_t_vec[3];
    }
}

int cz_vararg_kind(const cz_type *t) {
    switch (t->kind) {
    case CZ_TY_BOOL: case CZ_TY_CHAR: case CZ_TY_RUNE: return CZ_VA_UINT;
    case CZ_TY_ENUM: return CZ_VA_INT;
    case CZ_TY_INT: return t->is_signed ? CZ_VA_INT : CZ_VA_UINT;
    case CZ_TY_FLOAT: return CZ_VA_FLOAT;
    case CZ_TY_STRING: return CZ_VA_STRING;
    case CZ_TY_PTR: case CZ_TY_NULL: return CZ_VA_PTR;
    default: return 0;
    }
}

bool cz_is_args_type(const cz_type *t) {
    if (t->kind != CZ_TY_STRUCT || !t->tag->complete || t->tag->nmembers != 2) return false;
    const cz_member *m0 = &t->tag->members[0], *m1 = &t->tag->members[1];
    return m0->type->kind == CZ_TY_PTR && m0->type->base->kind == CZ_TY_STRUCT && cz_is_complete(m0->type->base) &&
           cz_sizeof(m0->type->base) == CZ_VA_SIZE && m1->type->kind == CZ_TY_INT && m1->type->bytes == 8 && m1->type->is_signed;
}

bool cz_is_aggregate(const cz_type *t) {
    return t->kind == CZ_TY_STRUCT || t->kind == CZ_TY_UNION || t->kind == CZ_TY_ARRAY;
}
bool cz_is_complete(const cz_type *t) {
    switch (t->kind) {
    case CZ_TY_VOID: case CZ_TY_FUNC: return false;
    case CZ_TY_ARRAY: return t->len >= 0 && cz_is_complete(t->base);
    case CZ_TY_STRUCT: case CZ_TY_UNION: case CZ_TY_ENUM: return t->tag->complete;
    default: return true;
    }
}
bool cz_is_byte_type(const cz_type *t) {
    return t->kind == CZ_TY_CHAR || (t->kind == CZ_TY_INT && t->bytes == 1);
}

bool cz_signed(const cz_type *t) {
    if (t->kind == CZ_TY_ENUM) return cz_signed(t->tag->under);
    return t->kind == CZ_TY_INT || t->kind == CZ_TY_RUNE ? t->is_signed : false;
}

unsigned cz_bits(const cz_type *t) {
    switch (t->kind) {
    case CZ_TY_BOOL: case CZ_TY_CHAR: return 8;
    case CZ_TY_RUNE: return 32;
    case CZ_TY_INT: case CZ_TY_FLOAT: return t->bytes * 8u;
    case CZ_TY_ENUM: return cz_bits(t->tag->under);
    default: return 0;
    }
}

cz_type *cz_int_of(cz_type *t) {
    unsigned bits = cz_bits(t);
    bool s = cz_signed(t);
    switch (bits) {
    case 8: return s ? &cz_t_i8 : &cz_t_u8;
    case 16: return s ? &cz_t_i16 : &cz_t_u16;
    case 32: return s ? &cz_t_i32 : &cz_t_u32;
    default: return s ? &cz_t_i64 : &cz_t_u64;
    }
}

/* ── Size and alignment ──────────────────────────────────────────────────── */

uint64_t cz_sizeof(const cz_type *t) {
    switch (t->kind) {
    case CZ_TY_VEC: return 16;
    case CZ_TY_BOOL: case CZ_TY_CHAR: return 1;
    case CZ_TY_RUNE: return 4;
    case CZ_TY_INT: case CZ_TY_FLOAT: return t->bytes;
    case CZ_TY_STRING: return 16;
    case CZ_TY_PTR: case CZ_TY_NULL: return 8;
    case CZ_TY_ARRAY: return t->len < 0 ? 0 : (uint64_t)t->len * cz_sizeof(t->base);
    case CZ_TY_STRUCT: case CZ_TY_UNION: return t->tag->size;
    case CZ_TY_ENUM: return cz_sizeof(t->tag->under);
    default: return 0;
    }
}

uint32_t cz_alignof(const cz_type *t) {
    switch (t->kind) {
    case CZ_TY_ARRAY: return cz_alignof(t->base);
    case CZ_TY_STRING: case CZ_TY_PTR: case CZ_TY_NULL: return 8;
    case CZ_TY_STRUCT: case CZ_TY_UNION: return t->tag->align;
    case CZ_TY_ENUM: return cz_alignof(t->tag->under);
    case CZ_TY_VOID: case CZ_TY_FUNC: return 1;
    default: return (uint32_t)cz_sizeof(t);
    }
}

/* ── Comparison ──────────────────────────────────────────────────────────── */

bool cz_same_q(const cz_type *a, const cz_type *b) {
    return a->quals == b->quals && cz_same(a, b);
}

bool cz_same(const cz_type *a, const cz_type *b) {
    if (a == b) return true;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case CZ_TY_INT: return a->is_signed == b->is_signed && a->bytes == b->bytes;
    case CZ_TY_FLOAT: return a->bytes == b->bytes;
    case CZ_TY_PTR: return cz_same_q(a->base, b->base);
    case CZ_TY_ARRAY: return a->len == b->len && cz_same_q(a->base, b->base);
    case CZ_TY_VEC: return a->raw == b->raw && a->len == b->len && cz_same(a->base, b->base);
    case CZ_TY_FUNC:
        if (!cz_same_q(a->base, b->base) || a->nparams != b->nparams || a->variadic != b->variadic) return false;
        for (uint32_t i = 0; i < a->nparams; i++)
            if (!cz_same_q(a->params[i], b->params[i])) return false;
        return true;
    case CZ_TY_STRUCT: case CZ_TY_UNION: case CZ_TY_ENUM: return a->tag == b->tag;
    default: return true;
    }
}

/* ── Spelling ────────────────────────────────────────────────────────────── */

typedef struct sbuf { char *p; size_t n, cap; } sbuf;

static void put(sbuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        b->p = realloc(b->p, b->cap);
        if (!b->p) abort();
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void puts_(sbuf *b, const char *s) { put(b, s, strlen(s)); }

static void quals_str(sbuf *b, unsigned q) {
    if (q & CZ_Q_CONST) puts_(b, "const ");
    if (q & CZ_Q_VOLATILE) puts_(b, "volatile ");
}

static void spell(sbuf *b, const cz_type *t, const char *decl);

static void spell_base(sbuf *b, const cz_type *t, const char *decl) {
    quals_str(b, t->quals);
    switch (t->kind) {
    case CZ_TY_VOID: puts_(b, "void"); break;
    case CZ_TY_BOOL: puts_(b, "bool"); break;
    case CZ_TY_CHAR: puts_(b, "char"); break;
    case CZ_TY_RUNE: puts_(b, "rune"); break;
    case CZ_TY_STRING: puts_(b, "string"); break;
    case CZ_TY_NULL: puts_(b, "null"); break;
    case CZ_TY_ERROR: puts_(b, "<error>"); break;
    case CZ_TY_INT: {
        char s[16];
        snprintf(s, sizeof s, "%sint%u", t->is_signed ? "" : "u", t->bytes * 8u);
        puts_(b, s);
        break;
    }
    case CZ_TY_FLOAT: puts_(b, t->bytes == 4 ? "float32" : "float64"); break;
    case CZ_TY_VEC: puts_(b, cz_vec_name(t)); break;
    case CZ_TY_STRUCT: case CZ_TY_UNION: case CZ_TY_ENUM: {
        const cz_tag *g = t->tag;
        puts_(b, t->kind == CZ_TY_STRUCT ? "struct " : t->kind == CZ_TY_UNION ? "union " : "enum ");
        if (g->name) put(b, g->name, g->namelen);
        else if (g->hint) put(b, g->hint, g->hintlen);
        else puts_(b, "<anonymous>");
        break;
    }
    default: break;
    }
    if (*decl) {
        if (*decl == '*' || *decl == '(') puts_(b, " ");
        puts_(b, decl);
    }
}

static void spell(sbuf *b, const cz_type *t, const char *decl) {
    sbuf d = { 0 };
    switch (t->kind) {
    case CZ_TY_PTR: {
        bool paren = t->base->kind == CZ_TY_ARRAY || t->base->kind == CZ_TY_FUNC;
        if (paren) puts_(&d, "(");
        puts_(&d, "*");
        const char *sp = *decl ? " " : "";
        if (t->quals & CZ_Q_CONST) { puts_(&d, "const"); puts_(&d, sp); }
        if (t->quals & CZ_Q_VOLATILE) { puts_(&d, "volatile"); puts_(&d, sp); }
        if (t->quals & CZ_Q_RESTRICT) { puts_(&d, "restrict"); puts_(&d, sp); }
        puts_(&d, decl);
        if (paren) puts_(&d, ")");
        spell(b, t->base, d.p);
        break;
    }
    case CZ_TY_ARRAY: {
        char s[32];
        puts_(&d, decl);
        if (t->len >= 0) snprintf(s, sizeof s, "[%lld]", (long long)t->len);
        else strcpy(s, "[]");
        puts_(&d, s);
        spell(b, t->base, d.p);
        break;
    }
    case CZ_TY_FUNC: {
        puts_(&d, decl);
        puts_(&d, "(");
        for (uint32_t i = 0; i < t->nparams; i++) {
            if (i) puts_(&d, ", ");
            spell(&d, t->params[i], "");
            if (t->variadic && i + 1 == t->nparams) puts_(&d, "...");
        }
        if (!t->nparams) puts_(&d, "void");
        puts_(&d, ")");
        spell(b, t->base, d.p);
        break;
    }
    default:
        spell_base(b, t, decl);
        break;
    }
    free(d.p);
}

void cz_type_str(const cz_type *t, char *buf, size_t n) {
    sbuf b = { 0 };
    spell(&b, t, "");
    snprintf(buf, n, "%s", b.p ? b.p : "");
    free(b.p);
}

/* ── Layout ──────────────────────────────────────────────────────────────── */

static uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

#define CZ_MAX_OBJECT ((uint64_t)1 << 40)

bool cz_layout(cz_tag *tag) {
    bool is_union = tag->kind == CZ_TY_UNION;
    uint64_t bits = 0, usize_ = 0;      /* struct: next free bit; union: largest member in bytes */
    uint32_t align = 1;
    tag->flexible = false;
    for (uint32_t i = 0; i < tag->nmembers; i++) {
        cz_member *m = &tag->members[i];
        const cz_type *t = m->type;
        if (m->is_bit) {
            uint64_t sz = cz_sizeof(t), ub = sz * 8, w = m->bit_width;
            if (is_union) {
                m->offset = 0;
                m->bit_off = 0;
                if ((w + 7) / 8 > usize_) usize_ = (w + 7) / 8;
            } else if (w == 0) {
                bits = round_up(bits, ub);
                m->offset = bits / 8;
                m->bit_off = 0;
            } else {
                if (bits / ub != (bits + w - 1) / ub) bits = round_up(bits, ub);
                m->offset = bits / ub * sz;
                m->bit_off = (uint32_t)(bits % ub);
                bits += w;
            }
            if (m->name && cz_alignof(t) > align) align = cz_alignof(t);
            continue;
        }
        uint32_t a = cz_alignof(t);
        uint64_t sz = cz_sizeof(t);
        if (t->kind == CZ_TY_ARRAY && t->len < 0) tag->flexible = true;
        if (a > align) align = a;
        if (is_union) {
            m->offset = 0;
            if (sz > usize_) usize_ = sz;
        } else {
            bits = round_up(bits, (uint64_t)a * 8);
            m->offset = bits / 8;
            bits += sz * 8;
        }
        if (bits / 8 > CZ_MAX_OBJECT || usize_ > CZ_MAX_OBJECT) return false;
    }
    if (tag->user_align > align) align = tag->user_align;
    tag->align = align;
    tag->size = round_up(is_union ? usize_ : (bits + 7) / 8, align);
    return tag->size <= CZ_MAX_OBJECT;
}

const cz_member *cz_find_member(const cz_type *t, const char *name, uint32_t len, uint64_t *offset) {
    if (t->kind == CZ_TY_STRING) {
        const cz_member *m = len == 3 && memcmp(name, "ptr", 3) == 0 ? &cz_string_ptr
                           : len == 3 && memcmp(name, "len", 3) == 0 ? &cz_string_len : NULL;
        if (m && offset) *offset = m->offset;
        return m;
    }
    if (t->kind != CZ_TY_STRUCT && t->kind != CZ_TY_UNION) return NULL;
    const cz_tag *g = t->tag;
    for (uint32_t i = 0; i < g->nmembers; i++) {
        const cz_member *m = &g->members[i];
        if (m->name) {
            if (m->namelen == len && memcmp(m->name, name, len) == 0) {
                if (offset) *offset = m->offset;
                return m;
            }
        } else if (!m->is_bit) {
            uint64_t inner;
            const cz_member *r = cz_find_member(m->type, name, len, &inner);
            if (r) {
                if (offset) *offset = m->offset + inner;
                return r;
            }
        }
    }
    return NULL;
}
