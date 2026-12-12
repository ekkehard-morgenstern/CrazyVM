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

/* Cz code generation: module, functions, statements and data
 * (08-language.md §10, milestone 4). Expressions are in cg_expr.c.
 *
 * Every function starts with ENTER and keeps its frame as
 *
 *     [sp + 0, out_area)      outgoing stack arguments (calls with more than 6)
 *     [out_area, ...)         locals and spilled temporaries, in order of use
 *
 * Scalar locals and parameters whose address is never taken and that are
 * used most (weighted by loop depth) live in s0-s5; the others in the frame. */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>

#include "cg_int.h"

/* ── Text buffers ────────────────────────────────────────────────────────── */

void bputn(buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->n + n + 1) cap *= 2;
        b->p = realloc(b->p, cap);
        if (!b->p) abort();
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

void bputs(buf *b, const char *s) { bputn(b, s, strlen(s)); }

void bprintf(buf *b, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { bputn(b, tmp, (size_t)n); return; }
    char *big = malloc((size_t)n + 1);
    if (!big) abort();
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    bputn(b, big, (size_t)n);
    free(big);
}

void E(fn *F, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    bputs(&F->body, "    ");
    bputs(&F->body, tmp);
    bputs(&F->body, "\n");
}

int cg_label(fn *F) { return (int)F->g->nlabels++; }

void Lbl(fn *F, int id) { bprintf(&F->body, ".L%d:\n", id); }

void cg_unsupported(fn *F, cz_pos pos, const char *what) {
    cz_error(F->g->c, pos, "code generation does not support %s yet", what);
    F->g->failed = true;
}

/* ── Symbols ─────────────────────────────────────────────────────────────── */

static cg *cur_g;

static bool reserved_word(const char *s, size_t n) {
    if (n == 2 && s[0] == 's' && s[1] == 'p') return true;
    if (n >= 2 && n <= 3 && (s[0] == 'a' || s[0] == 't' || s[0] == 's' || s[0] == 'r' || s[0] == 'v')) {
        for (size_t i = 1; i < n; i++)
            if (s[i] < '0' || s[i] > '9') return false;
        return true;
    }
    return false;
}

/* The label of a symbol. A name from a generic instance ("max<int32>") has characters the assembler does not
 * allow; each becomes '$' and two hex digits ('$' itself cannot occur in a Cz name, so this is unique). */
static const char *mangle(cg *g, const char *name, size_t n) {
    char *r = cz_alloc(&g->c->arena, 3 * n + 8);
    size_t k = 0;
    if (reserved_word(name, n)) { memcpy(r, "cz_", 3); k = 3; }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (isalnum(c) || c == '_') r[k++] = (char)c;
        else k += (size_t)sprintf(r + k, "$%02x", c);
    }
    r[k] = 0;
    return r;
}

cgsym *cg_symof(cz_sym *y) {
    if (y->cg) return y->cg;
    cgsym *c = cz_alloc(&cur_g->c->arena, sizeof *c);
    memset(c, 0, sizeof *c);
    c->kind = CG_DATA;
    c->label = mangle(cur_g, y->name, y->namelen);
    y->cg = c;
    return c;
}

const char *cg_static_label(cg *g, const cz_sym *y) {
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%.*s.%u", (int)y->namelen, y->name, g->nstatic++);
    for (char *p = tmp; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_') *p = '_';
    return cz_strndup(&g->c->arena, tmp, strlen(tmp));
}

/* Pooled string literals, each with its NUL. */
const char *cg_str_label(cg *g, const char *p, size_t n) {
    for (strlit *s = g->lits; s; s = s->next)
        if (s->n == n && memcmp(s->p, p, n) == 0) return s->label;
    strlit *s = cz_alloc(&g->c->arena, sizeof *s);
    s->p = p;
    s->n = n;
    s->objlabel[0] = 0;
    snprintf(s->label, sizeof s->label, "cz_str%u", g->nlits++);
    s->next = g->lits;
    g->lits = s;
    return s->label;
}

/* ── Constant addresses and data ─────────────────────────────────────────── */

static bool addr_const(cg *g, const cz_node *n, const char **label, int64_t *addend, bool *is_fn);

static bool has_label(const cz_sym *y) {
    return y && y->kind == CZ_SYM_VAR && (y->storage == CZ_ST_GLOBAL || y->storage == CZ_ST_STATIC || y->storage == CZ_ST_STATIC_LOCAL) &&
           !y->module;
}

static bool addr_lv(cg *g, const cz_node *n, const char **label, int64_t *addend) {
    switch (n->kind) {
    case CZ_N_NAME:
        if (!has_label(n->sym)) return false;
        *label = cg_symof(n->sym)->label;
        *addend = 0;
        return true;
    case CZ_N_MEMBER:
        if (!addr_lv(g, n->kids[0], label, addend)) return false;
        *addend = wadd(*addend, (int64_t)n->cv.u);
        return true;
    case CZ_N_ARROW: {
        bool fn;
        if (!addr_const(g, n->kids[0], label, addend, &fn) || fn) return false;
        *addend = wadd(*addend, (int64_t)n->cv.u);
        return true;
    }
    case CZ_N_INDEX: {
        const cz_node *b = n->kids[0], *ix = n->kids[1];
        if (!(ix->flags & CZ_NF_CONST)) return false;
        bool fn;
        if (b->kind == CZ_N_CONV && b->kids[0]->type->kind == CZ_TY_ARRAY) {
            if (!addr_lv(g, b->kids[0], label, addend)) return false;
        } else if (!addr_const(g, b, label, addend, &fn) || fn) return false;
        *addend = wadd(*addend, wmul(ix->cv.i, (int64_t)cz_sizeof(n->type)));
        return true;
    }
    case CZ_N_UNARY: {
        bool fn;
        if (n->op != CZ_P_STAR) return false;
        return addr_const(g, n->kids[0], label, addend, &fn) && !fn;
    }
    default: return false;
    }
}

static bool addr_const(cg *g, const cz_node *n, const char **label, int64_t *addend, bool *is_fn) {
    *is_fn = false;
    if (n->flags & CZ_NF_CONST) {
        if (n->type->kind == CZ_TY_FLOAT) return false;
        *label = NULL;
        *addend = n->cv.i;
        return true;
    }
    switch (n->kind) {
    case CZ_N_CONV: case CZ_N_CAST: {
        const cz_node *k = n->kids[n->nkids - 1];
        const cz_type *from = k->type;
        if (from->kind == CZ_TY_ARRAY) return addr_lv(g, k, label, addend);
        if (from->kind == CZ_TY_FUNC) {
            if (k->kind != CZ_N_NAME || !k->sym) return false;
            *label = cg_symof(k->sym)->label;
            *addend = 0;
            *is_fn = true;
            return true;
        }
        if (k->kind == CZ_N_STRING && from->kind == CZ_TY_STRING) {
            *label = cg_str_label(g, k->tok.v.s.ptr, k->tok.v.s.len);
            *addend = 0;
            return true;
        }
        if ((from->kind == CZ_TY_PTR || (from->kind == CZ_TY_INT && cz_bits(from) == 64)) &&
            (n->type->kind == CZ_TY_PTR || (n->type->kind == CZ_TY_INT && cz_bits(n->type) == 64)))
            return addr_const(g, k, label, addend, is_fn);
        return false;
    }
    case CZ_N_UNARY:
        if (n->op != CZ_P_AMP) return false;
        if (n->kids[0]->type->kind == CZ_TY_FUNC) {
            if (n->kids[0]->kind != CZ_N_NAME || !n->kids[0]->sym) return false;
            *label = cg_symof(n->kids[0]->sym)->label;
            *addend = 0;
            *is_fn = true;
            return true;
        }
        return addr_lv(g, n->kids[0], label, addend);
    case CZ_N_BINARY: {
        if ((n->op != CZ_P_PLUS && n->op != CZ_P_MINUS) || n->type->kind != CZ_TY_PTR) return false;
        const cz_node *p = n->kids[0], *ix = n->kids[1];
        if (p->type->kind != CZ_TY_PTR) { p = n->kids[1]; ix = n->kids[0]; }
        if (!(ix->flags & CZ_NF_CONST) || !addr_const(g, p, label, addend, is_fn) || *is_fn) return false;
        int64_t d = wmul(ix->cv.i, (int64_t)cz_sizeof(n->type->base));
        *addend = wadd(*addend, n->op == CZ_P_PLUS ? d : wneg(d));
        return true;
    }
    default: return false;
    }
}

bool cg_addr_const(cg *g, const cz_node *n, const char **label, int64_t *addend, bool *is_fn) {
    return addr_const(g, n, label, addend, is_fn);
}

typedef struct dobj {
    cg *g;
    uint8_t *bytes;
    uint64_t size;
    reloc *rel;
    size_t nrel, caprel;
    bool bad;
} dobj;

static void put_le(dobj *d, uint64_t off, unsigned size, uint64_t v) {
    for (unsigned i = 0; i < size && off + i < d->size; i++) d->bytes[off + i] = (uint8_t)(v >> (8 * i));
}

static void add_rel(dobj *d, uint64_t off, const char *label, int64_t addend, bool is_fn) {
    if (d->nrel == d->caprel) {
        d->caprel = d->caprel ? d->caprel * 2 : 8;
        d->rel = realloc(d->rel, d->caprel * sizeof *d->rel);
        if (!d->rel) abort();
    }
    d->rel[d->nrel++] = (reloc){ off, label, addend, is_fn };
}

static void clear_rels_in(dobj *d, uint64_t off, uint64_t n) {
    size_t k = 0;
    for (size_t i = 0; i < d->nrel; i++)
        if (!(d->rel[i].off + 8 > off && d->rel[i].off < off + n)) d->rel[k++] = d->rel[i];
    d->nrel = k;
}

static void fill_scalar(dobj *d, uint64_t off, const cz_type *t, const cz_node *e) {
    unsigned sz = (unsigned)cz_sizeof(t);
    clear_rels_in(d, off, sz);
    if (t->kind == CZ_TY_FLOAT) {
        if (!(e->flags & CZ_NF_CONST)) {
            cz_error(d->g->c, e->pos, "this initializer is not a constant");
            d->g->failed = d->bad = true;
            return;
        }
        double v = e->type->kind == CZ_TY_FLOAT ? e->cv.f : cz_signed(e->type) ? (double)e->cv.i : (double)e->cv.u;
        if (sz == 4) { float f = (float)v; uint32_t b; memcpy(&b, &f, 4); put_le(d, off, 4, b); }
        else { uint64_t b; memcpy(&b, &v, 8); put_le(d, off, 8, b); }
        return;
    }
    if (t->kind == CZ_TY_STRING) {
        if (e->kind != CZ_N_STRING) {
            cz_error(d->g->c, e->pos, "a static 'string' can only be set from a string literal");
            d->g->failed = d->bad = true;
            return;
        }
        put_le(d, off, 8, 0);
        add_rel(d, off, cg_str_label(d->g, e->tok.v.s.ptr, e->tok.v.s.len), 0, false);
        put_le(d, off + 8, 8, e->tok.v.s.len);
        return;
    }
    if (!cg_is_scalar_ty(t)) {
        cz_error(d->g->c, e->pos, "code generation does not support a static initializer of this type");
        d->g->failed = d->bad = true;
        return;
    }
    const char *label;
    int64_t add;
    bool fn;
    if (!addr_const(d->g, e, &label, &add, &fn)) {
        cz_error(d->g->c, e->pos, "this initializer is not a constant the code generator can place in data");
        d->g->failed = d->bad = true;
        return;
    }
    if (label) {
        if (sz != 8) {
            cz_error(d->g->c, e->pos, "an address needs a 64-bit object");
            d->g->failed = d->bad = true;
            return;
        }
        put_le(d, off, 8, 0);
        add_rel(d, off, label, add, fn);
    } else put_le(d, off, sz, (uint64_t)add);
}

static void fill_string(dobj *d, uint64_t off, const cz_type *t, const cz_node *e) {
    uint64_t n = e->tok.v.s.len + 1, sz = cz_sizeof(t);
    if (n > sz) n = sz;
    clear_rels_in(d, off, sz);
    memcpy(d->bytes + off, e->tok.v.s.ptr, n);
}

static void fill_init(dobj *d, const cz_type *t, const cz_node *init) {
    if (init->kind == CZ_N_INIT_LIST) {
        const cz_init *in = init->aux;
        for (size_t i = 0; in && i < in->n; i++) {
            const cz_init_item *it = &in->items[i];
            if (it->bit_width) {
                if (!(it->expr->flags & CZ_NF_CONST) || !cz_is_integer(it->expr->type)) {
                    cz_error(d->g->c, it->expr->pos, "a static bit-field needs an integer constant");
                    d->g->failed = d->bad = true;
                    continue;
                }
                unsigned sz = (unsigned)cz_sizeof(it->type), w = it->bit_width, o = it->bit_off;
                uint64_t unit = 0, mask = (w >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << w) - 1));
                for (unsigned k = 0; k < sz; k++) unit |= (uint64_t)d->bytes[it->off + k] << (8 * k);
                unit = (unit & ~(mask << o)) | ((it->expr->cv.u & mask) << o);
                put_le(d, it->off, sz, unit);
                continue;
            }
            if (it->expr->kind == CZ_N_STRING && it->type->kind == CZ_TY_ARRAY) fill_string(d, it->off, it->type, it->expr);
            else fill_scalar(d, it->off, it->type, it->expr);
        }
        return;
    }
    if (init->kind == CZ_N_STRING && t->kind == CZ_TY_ARRAY) { fill_string(d, 0, t, init); return; }
    fill_scalar(d, 0, t, init);
}

static int rel_cmp(const void *a, const void *b) {
    const reloc *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void put_bytes(buf *b, const uint8_t *p, uint64_t n) {
    uint64_t i = 0;
    while (i < n) {
        uint64_t z = 0;
        while (i + z < n && p[i + z] == 0) z++;
        if (z >= 8) {
            bprintf(b, "    .zero %llu\n", (unsigned long long)z);
            i += z;
            continue;
        }
        bputs(b, "    .byte ");
        uint64_t k = 0;
        while (i < n && k < 16) {
            bprintf(b, "%s%u", k ? ", " : "", p[i]);
            i++;
            k++;
        }
        bputs(b, "\n");
    }
}

void cg_emit_object(cg *g, const char *label, const cz_type *t, uint32_t align, bool readonly, const cz_node *init) {
    uint64_t size = cz_sizeof(t);
    uint32_t al = align ? align : cz_alignof(t);
    if (al < 1) al = 1;
    dobj d = { .g = g, .size = size };
    d.bytes = calloc(size ? size : 1, 1);
    if (!d.bytes) abort();
    if (init) fill_init(&d, t, init);
    bool zero = d.nrel == 0;
    for (uint64_t i = 0; zero && i < size; i++) if (d.bytes[i]) zero = false;
    buf *b = zero ? &g->bss : &g->data;
    if (al > 1) bprintf(b, ".align %u\n", al);
    bprintf(b, "%s:\n", label);
    if (zero) bprintf(b, "    .zero %llu\n", (unsigned long long)(size ? size : 1));
    else {
        if (d.nrel) qsort(d.rel, d.nrel, sizeof *d.rel, rel_cmp);
        uint64_t at = 0;
        for (size_t i = 0; i < d.nrel; i++) {
            put_bytes(b, d.bytes + at, d.rel[i].off - at);
            if (d.rel[i].is_fn) bprintf(b, "    .fnref %s", d.rel[i].label);
            else bprintf(b, "    .quad %s", d.rel[i].label);
            if (d.rel[i].addend > 0) bprintf(b, " + %lld", (long long)d.rel[i].addend);
            else if (d.rel[i].addend < 0) bprintf(b, " - %lld", (long long)-d.rel[i].addend);
            bputs(b, "\n");
            at = d.rel[i].off + 8;
        }
        put_bytes(b, d.bytes + at, size - at);
    }
    if (readonly) bprintf(&g->head, ".sym %s readonly\n", label);
    free(d.bytes);
    free(d.rel);
}

/* ── Calling convention of the language (08 §9) ──────────────────────────── */

bool cg_is_fp(const cz_type *t) { return t->kind == CZ_TY_FLOAT || t->kind == CZ_TY_VEC; }
bool cg_is_vec(const cz_type *t) { return t->kind == CZ_TY_VEC; }
bool cg_is_agg(const cz_type *t) { return t->kind == CZ_TY_STRUCT || t->kind == CZ_TY_UNION || t->kind == CZ_TY_STRING; }
bool cg_is_reg_ty(const cz_type *t) { return cg_is_scalar_ty(t) || cg_is_fp(t); }

static bool has_fp(const cz_type *t) {
    switch (t->kind) {
    case CZ_TY_FLOAT: case CZ_TY_VEC: return true;
    case CZ_TY_ARRAY: return has_fp(t->base);
    case CZ_TY_STRUCT: case CZ_TY_UNION:
        for (uint32_t i = 0; i < t->tag->nmembers; i++)
            if (has_fp(t->tag->members[i].type)) return true;
        return false;
    default: return false;
    }
}

int cg_cls(const cz_type *t) {
    if (t->kind == CZ_TY_VOID) return AC_VOID;
    if (t->kind == CZ_TY_FLOAT || t->kind == CZ_TY_VEC) return AC_FP;
    if (t->kind == CZ_TY_STRING) return AC_PAIR;
    if (t->kind == CZ_TY_STRUCT || t->kind == CZ_TY_UNION) return cz_sizeof(t) <= 16 && !has_fp(t) ? AC_PAIR : AC_MEM;
    return AC_INT;
}

/* A vector as a parameter or the result of the function type ft. */
bool cg_has_vec(const cz_type *ft) {
    if (ft->base->kind == CZ_TY_VEC) return true;
    for (uint32_t i = 0; i < ft->nparams; i++) if (ft->params[i]->kind == CZ_TY_VEC) return true;
    return false;
}

static int pair_words(const cz_type *t) { uint64_t n = (cz_sizeof(t) + 7) / 8; return n ? (int)n : 1; }

void cg_abi(const cz_type *ft, argloc *loc, abisum *sum) {
    memset(sum, 0, sizeof *sum);
    int ni = 0, nf = 0, st = 0;
    sum->ret.cls = (uint8_t)cg_cls(ft->base);
    sum->ret.reg = -1;
    if (sum->ret.cls == AC_MEM) { sum->hidden = true; ni = 1; sum->nint = 1; }
    if (sum->ret.cls == AC_PAIR) sum->ret.nreg = (int8_t)pair_words(ft->base);
    for (uint32_t i = 0; i < ft->nparams; i++) {
        const cz_type *t = ft->params[i];
        argloc *l = &loc[i];
        memset(l, 0, sizeof *l);
        l->cls = (uint8_t)cg_cls(t);
        l->reg = -1;
        int words = l->cls == AC_PAIR ? pair_words(t) : 1;
        l->nreg = (int8_t)words;
        if (l->cls == AC_FP) {
            sum->nfp++;
            if (nf < 8) l->reg = (int8_t)nf++;
            else if (t->kind == CZ_TY_VEC) { st = (st + 15) / 16 * 16; l->stack = st; st += 16; }   /* 16-byte slot, 16-aligned (01 section 6.1) */
            else { l->stack = st; st += 8; }
        } else {
            sum->nint += words;
            if (ni + words <= 6) { l->reg = (int8_t)ni; ni += words; }
            else { l->stack = st; st += 8 * words; }
        }
    }
    sum->stack = st;
}

/* A string literal as a 16-byte object { ptr, len } in the data. */
const char *cg_str_obj(cg *g, const char *p, size_t n) {
    const char *l = cg_str_label(g, p, n);
    strlit *s = g->lits;
    while (s && strcmp(s->label, l) != 0) s = s->next;
    if (!s) return l;
    if (!s->objlabel[0]) {
        snprintf(s->objlabel, sizeof s->objlabel, "%so", s->label);
        bprintf(&g->data, ".align 8\n%s:\n    .quad %s\n    .quad %zu\n", s->objlabel, s->label, n);
    }
    return s->objlabel;
}

/* ── Function pre-pass: uses, loop depth, outgoing arguments ─────────────── */

typedef struct scan {
    fn *F;
    cz_sym **syms;
    size_t n, cap;
} scan;

static void note_sym(scan *s, cz_sym *y) {
    if (y->cg) return;
    cgsym *c = cz_alloc(&s->F->g->c->arena, sizeof *c);
    memset(c, 0, sizeof *c);
    y->cg = c;
    if (y->storage == CZ_ST_STATIC_LOCAL) {
        c->kind = CG_DATA;
        c->label = cg_static_label(s->F->g, y);
        return;
    }
    c->kind = CG_FRAME;
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 32;
        s->syms = realloc(s->syms, s->cap * sizeof *s->syms);
        if (!s->syms) abort();
    }
    s->syms[s->n++] = y;
}

static void scan_node(scan *s, cz_node *n, int depth) {
    if (!n) return;
    switch (n->kind) {
    case CZ_N_SIZEOF: case CZ_N_ALIGNOF: return;
    case CZ_N_NAME:
        if (n->sym && n->sym->kind == CZ_SYM_VAR && (n->sym->storage == CZ_ST_LOCAL || n->sym->storage == CZ_ST_PARAM ||
                                                       n->sym->storage == CZ_ST_STATIC_LOCAL)) {
            note_sym(s, n->sym);
            cgsym *c = n->sym->cg;
            if (c->kind == CG_FRAME) c->weight += 1u << (2 * (depth > 5 ? 5 : depth));
        }
        return;
    case CZ_N_INIT_DECL:
        if (n->sym && n->sym->kind == CZ_SYM_VAR && (n->sym->storage == CZ_ST_LOCAL || n->sym->storage == CZ_ST_STATIC_LOCAL))
            note_sym(s, n->sym);
        break;
    case CZ_N_CALL: {
        const cz_type *ct = n->kids[0]->type;
        if (ct && ct->kind == CZ_TY_PTR && ct->base->kind == CZ_TY_FUNC && ct->base->nparams) {
            argloc *loc = calloc(ct->base->nparams, sizeof *loc);
            abisum sum;
            cg_abi(ct->base, loc, &sum);
            free(loc);
            if (sum.stack > s->F->out_area) s->F->out_area = sum.stack;
        }
        break;
    }
    case CZ_N_WHILE: case CZ_N_DO: case CZ_N_FOR:
        for (uint32_t i = 0; i < n->nkids; i++) scan_node(s, n->kids[i], depth + 1);
        return;
    case CZ_N_INIT_LIST:
        if (n->aux) {
            cz_init *in = n->aux;
            for (size_t i = 0; i < in->n; i++) scan_node(s, in->items[i].expr, depth);
            return;
        }
        break;
    default: break;
    }
    for (uint32_t i = 0; i < n->nkids; i++) scan_node(s, n->kids[i], depth);
}

/* ── Statements ──────────────────────────────────────────────────────────── */

static void stmt(fn *F, cz_node *n);

static int user_label(fn *F, const cz_token *t) {
    for (int i = 0; i < F->nulabels; i++)
        if (F->ulabels[i].len == t->len && memcmp(F->ulabels[i].name, t->text, t->len) == 0) return F->ulabels[i].id;
    if (F->nulabels == F->capulabels) {
        F->capulabels = F->capulabels ? F->capulabels * 2 : 8;
        F->ulabels = realloc(F->ulabels, (size_t)F->capulabels * sizeof *F->ulabels);
        if (!F->ulabels) abort();
    }
    int id = cg_label(F);
    F->ulabels[F->nulabels].name = t->text;
    F->ulabels[F->nulabels].len = t->len;
    F->ulabels[F->nulabels].id = id;
    F->nulabels++;
    return id;
}

static void local_decl(fn *F, cz_node *d) {
    for (uint32_t i = 2; i < d->nkids; i++) {
        cz_node *id = d->kids[i];
        cz_sym *y = id->kind == CZ_N_INIT_DECL ? id->sym : NULL;
        if (!y || y->kind != CZ_SYM_VAR || !y->cg) continue;
        cgsym *c = y->cg;
        if (y->storage == CZ_ST_STATIC_LOCAL) {
            cg_emit_object(F->g, c->label, y->type, y->align, (y->type->quals & CZ_Q_CONST) != 0,
                           id->kids[1]->kind == CZ_N_NONE ? NULL : id->kids[1]);
            continue;
        }
        if (y->storage != CZ_ST_LOCAL) continue;
        if (c->kind == CG_FRAME) {
            uint32_t al = y->align ? y->align : cz_alignof(y->type);
            if (al > 16) { cg_unsupported(F, id->pos, "an alignment above 16 for a local"); return; }
            c->off = cg_frame_alloc(F, (int)cz_sizeof(y->type), (int)al);
        }
        if (!cg_is_reg_ty(y->type) && y->type->kind != CZ_TY_ARRAY && !cg_is_agg(y->type)) {
            cg_unsupported(F, id->pos, "a local of this type");
            continue;
        }
        cg_init_local(F, y, id);
        cg_check_tmps(F, id->pos);
    }
}

typedef struct swcase { int64_t v; int label; } swcase;

static void collect_cases(fn *F, cz_node *n, swcase **cs, size_t *ncs, size_t *cap, int *dflt) {
    if (!n) return;
    if (n->kind == CZ_N_CASE || n->kind == CZ_N_DEFAULT) {
        int l = cg_label(F);
        n->aux = (void *)(intptr_t)(l + 1);
        if (n->kind == CZ_N_DEFAULT) *dflt = l;
        else {
            if (*ncs == *cap) {
                *cap = *cap ? *cap * 2 : 16;
                *cs = realloc(*cs, *cap * sizeof **cs);
                if (!*cs) abort();
            }
            (*cs)[(*ncs)++] = (swcase){ n->kids[0]->cv.i, l };
        }
    }
    if (n->kind == CZ_N_SWITCH) return;
    for (uint32_t i = 0; i < n->nkids; i++) collect_cases(F, n->kids[i], cs, ncs, cap, dflt);
}

static int sw_cmp(const void *a, const void *b) {
    const swcase *x = a, *y = b;
    return x->v < y->v ? -1 : x->v > y->v;
}

static void do_switch(fn *F, cz_node *n) {
    cz_node *ex = n->kids[0];
    swcase *cs = NULL;
    size_t ncs = 0, cap = 0;
    int dflt = -1;
    collect_cases(F, n->kids[1], &cs, &ncs, &cap, &dflt);
    int end = cg_label(F);
    if (dflt < 0) dflt = end;
    int h = cg_expr(F, ex, -1);
    int r = cg_use(F, h);
    if (ncs) qsort(cs, ncs, sizeof *cs, sw_cmp);
    bool table = false;
    if (ncs >= 4) {
        uint64_t span = (uint64_t)cs[ncs - 1].v - (uint64_t)cs[0].v;
        table = cs[ncs - 1].v >= cs[0].v && span < 4096 && span <= (uint64_t)ncs * 3 + 8;
    }
    if (table) {
        int t = -1, rt = r;
        int64_t lo = cs[0].v;
        if (lo != 0) {
            t = cg_new_reg_handle(F);
            rt = F->t[t].reg;
            if (lo >= -32767 && lo <= 32767) E(F, "addi %s, %s, %lld", cg_regname[rt], cg_regname[r], (long long)wneg(lo));
            else {
                int t2 = cg_new_reg_handle(F);
                E(F, "li %s, %lld", cg_regname[F->t[t2].reg], (long long)lo);
                E(F, "sub %s, %s, %s", cg_regname[rt], cg_regname[r], cg_regname[F->t[t2].reg]);
                cg_free(F, t2);
            }
        }
        uint64_t span = (uint64_t)cs[ncs - 1].v - (uint64_t)lo;
        bprintf(&F->body, "    jmpt %s, [", cg_regname[rt]);
        size_t k = 0;
        for (uint64_t v = 0; v <= span; v++) {
            while (k < ncs && (uint64_t)cs[k].v - (uint64_t)lo < v) k++;
            int l = k < ncs && (uint64_t)cs[k].v - (uint64_t)lo == v ? cs[k].label : dflt;
            bprintf(&F->body, "%s.L%d", v ? ", " : "", l);
        }
        bputs(&F->body, "]\n");
        E(F, "jmp .L%d", dflt);
        cg_free(F, t);
    } else {
        for (size_t i = 0; i < ncs; i++) {
            if (cs[i].v >= -128 && cs[i].v <= 127) E(F, "beqi %s, %lld, .L%d", cg_regname[r], (long long)cs[i].v, cs[i].label);
            else {
                int t = cg_new_reg_handle(F);
                E(F, "li %s, %lld", cg_regname[F->t[t].reg], (long long)cs[i].v);
                E(F, "beq %s, %s, .L%d", cg_regname[r], cg_regname[F->t[t].reg], cs[i].label);
                cg_free(F, t);
            }
        }
        E(F, "jmp .L%d", dflt);
    }
    cg_free(F, h);
    int sb = F->brk;
    F->brk = end;
    stmt(F, n->kids[1]);
    F->brk = sb;
    Lbl(F, end);
    free(cs);
}

static void poll(fn *F) {
    if (!F->g->auto_poll) E(F, "poll");
}

static void stmt(fn *F, cz_node *n) {
    switch (n->kind) {
    case CZ_N_NONE: case CZ_N_EMPTY: case CZ_N_STATIC_ASSERT: return;
    case CZ_N_BLOCK:
        for (uint32_t i = 0; i < n->nkids; i++) stmt(F, n->kids[i]);
        return;
    case CZ_N_DECL: local_decl(F, n); return;
    case CZ_N_IF: {
        cz_node *els = n->kids[2];
        int le = cg_label(F);
        cg_branch(F, n->kids[0], false, le);
        cg_check_tmps(F, n->pos);
        stmt(F, n->kids[1]);
        if (els->kind != CZ_N_NONE) {
            int lend = cg_label(F);
            E(F, "jmp .L%d", lend);
            Lbl(F, le);
            stmt(F, els);
            Lbl(F, lend);
        } else Lbl(F, le);
        return;
    }
    case CZ_N_WHILE: case CZ_N_FOR: {
        bool isfor = n->kind == CZ_N_FOR;
        cz_node *cond = isfor ? n->kids[1] : n->kids[0], *step = isfor ? n->kids[2] : NULL, *body = n->kids[isfor ? 3 : 1];
        if (isfor) {
            cz_node *init = n->kids[0];
            if (init->kind == CZ_N_DECL) local_decl(F, init);
            else if (init->kind != CZ_N_NONE) { cg_effect(F, init); cg_check_tmps(F, init->pos); }
        }
        int lbody = cg_label(F), lcont = cg_label(F), lcond = cg_label(F), lend = cg_label(F);
        E(F, "jmp .L%d", lcond);
        Lbl(F, lbody);
        int sb = F->brk, sc = F->cont;
        F->brk = lend;
        F->cont = lcont;
        stmt(F, body);
        F->brk = sb;
        F->cont = sc;
        Lbl(F, lcont);
        if (step && step->kind != CZ_N_NONE) { cg_effect(F, step); cg_check_tmps(F, step->pos); }
        poll(F);
        Lbl(F, lcond);
        if (cond->kind == CZ_N_NONE) E(F, "jmp .L%d", lbody);
        else cg_branch(F, cond, true, lbody);
        cg_check_tmps(F, n->pos);
        Lbl(F, lend);
        return;
    }
    case CZ_N_DO: {
        int lbody = cg_label(F), lcont = cg_label(F), lend = cg_label(F);
        Lbl(F, lbody);
        int sb = F->brk, sc = F->cont;
        F->brk = lend;
        F->cont = lcont;
        stmt(F, n->kids[0]);
        F->brk = sb;
        F->cont = sc;
        Lbl(F, lcont);
        poll(F);
        cg_branch(F, n->kids[1], true, lbody);
        cg_check_tmps(F, n->pos);
        Lbl(F, lend);
        return;
    }
    case CZ_N_SWITCH: do_switch(F, n); cg_check_tmps(F, n->pos); return;
    case CZ_N_CASE: case CZ_N_DEFAULT:
        Lbl(F, (int)(intptr_t)n->aux - 1);
        stmt(F, n->kids[n->kind == CZ_N_CASE ? 1 : 0]);
        return;
    case CZ_N_LABEL:
        Lbl(F, user_label(F, &n->tok));
        stmt(F, n->kids[0]);
        return;
    case CZ_N_GOTO: E(F, "jmp .L%d", user_label(F, &n->tok)); return;
    case CZ_N_BREAK: E(F, "jmp .L%d", F->brk); return;
    case CZ_N_CONTINUE: E(F, "jmp .L%d", F->cont); return;
    case CZ_N_RETURN: {
        cz_node *e = n->kids[0];
        if (e->kind != CZ_N_NONE) {
            if (cg_is_scalar_ty(F->ret)) cg_expr(F, e, R_A0);
            else if (cg_is_fp(F->ret)) cg_expr(F, e, R_V0);
            else if (cg_is_agg(F->ret)) cg_return_agg(F, e);
            else { cg_unsupported(F, n->pos, "returning a value of this type"); return; }
            cg_check_tmps(F, n->pos);
        }
        E(F, "ret");
        return;
    }
    default:
        /* an expression statement */
        cg_effect(F, n);
        cg_check_tmps(F, n->pos);
        return;
    }
}

/* ── Functions ───────────────────────────────────────────────────────────── */

static int weight_cmp(const void *a, const void *b) {
    const cz_sym *x = *(cz_sym *const *)a, *y = *(cz_sym *const *)b;
    const cgsym *cx = x->cg, *cy = y->cg;
    return cx->weight < cy->weight ? 1 : cx->weight > cy->weight ? -1 : x->index < y->index ? -1 : x->index > y->index;
}

static void function(cg *g, cz_sym *y) {
    cz_node *f = y->decl;
    cz_type *ft = y->type;
    fn F = { .g = g, .sym = y, .ret = ft->base, .brk = -1, .cont = -1 };
    cg_tmp_init(&F);
    cgsym *fc = cg_symof(y);
    uint32_t np = ft->nparams;
    cz_node *fnode = f->kids[2]->nkids ? f->kids[2]->kids[0] : NULL;
    cz_sym **params = np ? calloc(np, sizeof *params) : NULL;
    argloc *loc = NULL;
    for (uint32_t i = 0; i < np; i++) {
        cz_node *pd = fnode && fnode->kind == CZ_N_FUNCTION && i < fnode->nkids ? fnode->kids[i]->kids[2] : NULL;
        params[i] = pd ? pd->sym : NULL;
        if (!cg_is_reg_ty(ft->params[i]) && !cg_is_agg(ft->params[i])) {
            cg_unsupported(&F, f->pos, "a parameter of this type");
            goto done;
        }
    }
    if (ft->base->kind != CZ_TY_VOID && !cg_is_reg_ty(ft->base) && !cg_is_agg(ft->base)) {
        cg_unsupported(&F, f->pos, "a result of this type");
        goto done;
    }
    loc = np ? calloc(np, sizeof *loc) : NULL;
    abisum abi;
    cg_abi(ft, loc, &abi);
    scan sc = { .F = &F };
    for (uint32_t i = 0; i < np; i++) if (params[i]) note_sym(&sc, params[i]);
    scan_node(&sc, f->kids[3], 0);
    /* registers for the busiest scalars */
    cz_sym **cand = sc.n ? malloc(sc.n * sizeof *cand) : NULL;
    size_t nc = 0;
    for (size_t i = 0; i < sc.n; i++) {
        cz_sym *s = sc.syms[i];
        cgsym *c = s->cg;
        if (cg_is_scalar_ty(s->type) && !s->addr_taken && c->weight >= 1) cand[nc++] = s;
    }
    if (nc) qsort(cand, nc, sizeof *cand, weight_cmp);
    unsigned mask = 0;
    for (size_t i = 0; i < nc && i < 6; i++) {
        cgsym *c = cand[i]->cg;
        c->kind = CG_SREG;
        c->reg = R_S0 + (int)i;
        mask |= 1u << c->reg;
    }
    free(cand);
    F.cur = F.max = (F.out_area + 15) / 16 * 16;
    /* parameters */
    if (abi.hidden) {
        F.retslot = cg_frame_alloc(&F, 8, 8);
        E(&F, "st64 [sp + %d], a0", F.retslot);
    }
    for (uint32_t i = 0; i < np; i++) {
        cz_sym *p = params[i];
        if (!p || !p->cg) continue;
        cgsym *c = p->cg;
        argloc *l = &loc[i];
        if (l->cls == AC_INT) {
            bool narrow = cz_is_integer(p->type) && cz_bits(p->type) < 64 && p->type->kind != CZ_TY_BOOL;
            int src = l->reg;
            if (l->reg < 0) {
                E(&F, "argp t0, %d", l->stack);
                E(&F, "ld64 t1, [t0]");
                src = R_T1;
            }
            if (narrow && (y->attrs & (CZ_A_EXPORT | CZ_A_ENTRY))) cg_norm(&F, src, p->type);
            if (c->kind == CG_SREG) E(&F, "mov %s, %s", cg_regname[c->reg], cg_regname[src]);
            else if (c->kind == CG_FRAME) {
                c->off = cg_frame_alloc(&F, 8, 8);
                cg_st_frame(&F, p->type, src, c->off);
            }
        } else if (l->cls == AC_FP) {
            c->kind = CG_FRAME;
            bool vp = p->type->kind == CZ_TY_VEC;
            c->off = vp ? cg_frame_alloc(&F, 16, 16) : cg_frame_alloc(&F, 8, 8);
            if (l->reg >= 0) E(&F, "%s [sp + %lld], v%d", vp ? "vst" : "fst.d", (long long)c->off, l->reg);
            else if (vp) {
                E(&F, "argp t0, %d", l->stack);
                E(&F, "ld64 t1, [t0]");
                E(&F, "st64 [sp + %lld], t1", (long long)c->off);
                E(&F, "ld64 t1, [t0 + 8]");
                E(&F, "st64 [sp + %lld], t1", (long long)c->off + 8);
            } else {
                E(&F, "argp t0, %d", l->stack);
                E(&F, "ld64 t1, [t0]");
                E(&F, "st64 [sp + %lld], t1", (long long)c->off);
            }
        } else if (l->cls == AC_PAIR && l->reg >= 0) {
            c->kind = CG_FRAME;
            c->off = cg_frame_alloc(&F, 16, 8);
            E(&F, "st64 [sp + %lld], %s", (long long)c->off, cg_regname[l->reg]);
            if (l->nreg == 2) E(&F, "st64 [sp + %lld], %s", (long long)c->off + 8, cg_regname[l->reg + 1]);
        } else {                                   /* the address of the bytes: a copy in the caller's frame, or a stack slot */
            c->kind = CG_PTRSLOT;
            c->off = cg_frame_alloc(&F, 8, 8);
            if (l->reg >= 0) E(&F, "st64 [sp + %lld], %s", (long long)c->off, cg_regname[l->reg]);
            else {
                E(&F, "argp t0, %d", l->stack);
                if (l->cls == AC_MEM) E(&F, "ld64 t0, [t0]");
                E(&F, "st64 [sp + %lld], t0", (long long)c->off);
            }
        }
    }
    stmt(&F, f->kids[3]);
    if (F.body.n < 8 || strcmp(F.body.p + F.body.n - 8, "    ret\n") != 0) E(&F, "ret");
    int frame = (F.max + 15) / 16 * 16;
    if ((y->attrs & (CZ_A_EXPORT | CZ_A_ENTRY)) && cg_has_vec(y->type)) {
        cz_error(g->c, y->pos, "'%.*s' is exported and has a vector in its signature: the host's calling interface has no 128-bit values",
                 (int)y->namelen, y->name);
        g->failed = true;
    }
    if (frame > 32000) {
        cz_error(g->c, y->pos, "the frame of '%.*s' needs %d bytes; code generation allows 32000 for now (use a static or a global for big arrays)",
                 (int)y->namelen, y->name, frame);
        g->failed = true;
    }
    {
        bool exp = (y->attrs & CZ_A_EXPORT) != 0;
        buf *t = &g->text;
        bprintf(t, "\n.func %s%s iparams=%d", fc->label, exp && !y->export_name ? " export" : "", abi.nint);
        if (abi.nfp) bprintf(t, " vparams=%d", abi.nfp);
        bprintf(t, " iresults=%d", abi.ret.cls == AC_INT ? 1 : abi.ret.cls == AC_PAIR ? abi.ret.nreg : abi.ret.cls == AC_MEM ? 1 : 0);
        if (abi.ret.cls == AC_FP) bputs(t, " vresults=1");
        if (abi.stack) bprintf(t, " stackargs=%d", abi.stack);
        if (y->attrs & CZ_A_NORETURN) bputs(t, " noreturn");
        if (y->is_inline) bputs(t, " inline");
        bputs(t, "\n");
        bprintf(t, "    enter %d, {", frame);
        bool first = true;
        for (int r = R_S0; r <= R_S5; r++)
            if (mask & (1u << r)) { bprintf(t, "%s%s", first ? "" : ", ", cg_regname[r]); first = false; }
        bputs(t, "}\n");
        bputn(t, F.body.p ? F.body.p : "", F.body.n);
        bputs(t, ".endfunc\n");
        if (exp && y->export_name) bprintf(&g->head, ".export \"%.*s\" = func %s\n", (int)y->exportlen, y->export_name, fc->label);
        if (y->attrs & CZ_A_ENTRY) bprintf(&g->head, ".entry %s\n", fc->label);
    }
    free(sc.syms);
done:
    free(loc);
    free(params);
    free(F.body.p);
    free(F.free_slots);
    free(F.ulabels);
}

static void import_decl(cg *g, cz_sym *y) {
    cgsym *c = cg_symof(y);
    cz_type *ft = y->type;
    argloc *loc = ft->nparams ? calloc(ft->nparams, sizeof *loc) : NULL;
    abisum sum;
    cg_abi(ft, loc, &sum);
    free(loc);
    bool bad = sum.stack || sum.ret.cls == AC_MEM;
    for (uint32_t i = 0; i < ft->nparams; i++)
        if (!cg_is_reg_ty(ft->params[i]) && !cg_is_agg(ft->params[i])) bad = true;
    if (cg_has_vec(ft)) {
        cz_error(g->c, y->pos, "the import '%.*s' has a vector in its signature: the host's calling interface has no 128-bit values",
                 (int)y->namelen, y->name);
        g->failed = true;
        return;
    }
    if (bad || (ft->base->kind != CZ_TY_VOID && !cg_is_reg_ty(ft->base) && !cg_is_agg(ft->base))) {
        cz_error(g->c, y->pos, "the import '%.*s' needs more than the registers (more than 6 integer or 8 float arguments, or a large struct)",
                 (int)y->namelen, y->name);
        g->failed = true;
        return;
    }
    bprintf(&g->head, ".import %s = \"%.*s\".\"%.*s\" iparams=%d", c->label, (int)y->modlen, y->module, (int)y->namelen, y->name, sum.nint);
    if (sum.nfp) bprintf(&g->head, " vparams=%d", sum.nfp);
    bprintf(&g->head, " iresults=%d", sum.ret.cls == AC_INT ? 1 : sum.ret.cls == AC_PAIR ? sum.ret.nreg : 0);
    if (sum.ret.cls == AC_FP) bputs(&g->head, " vresults=1");
    if (y->attrs & CZ_A_MAY_TRAP) bputs(&g->head, " may_trap");
    if (y->attrs & CZ_A_PURE) bputs(&g->head, " pure");
    if (y->attrs & CZ_A_NOALLOC) bputs(&g->head, " noalloc");
    bputs(&g->head, "\n");
}

/* ── Module ──────────────────────────────────────────────────────────────── */

static void pragma(cg *g, const cz_node *p) {
    const char *s = p->tok.v.s.ptr;
    size_t n = p->tok.v.s.len;
    if (n < 4 || memcmp(s, "cvm ", 4) != 0) return;
    s += 4;
    n -= 4;
    while (n && *s == ' ') { s++; n--; }
    const char *w = s;
    size_t wl = 0;
    while (wl < n && w[wl] != ' ' && w[wl] != '\t') wl++;
    const char *rest = w + wl;
    size_t rl = n - wl;
    while (rl && (*rest == ' ' || *rest == '\t')) { rest++; rl--; }
    if (wl == 7 && memcmp(w, "profile", 7) == 0) bprintf(&g->head, ".profile %.*s\n", (int)rl, rest);
    else if (wl == 6 && memcmp(w, "memory", 6) == 0) bprintf(&g->head, ".memory %.*s\n", (int)rl, rest);
    else if (wl == 5 && memcmp(w, "stack", 5) == 0) bprintf(&g->head, ".stack %.*s\n", (int)rl, rest);
    else if (wl == 5 && memcmp(w, "flags", 5) == 0) {
        bprintf(&g->head, ".flags %.*s\n", (int)rl, rest);
        if (strstr(rest, "auto_poll")) g->auto_poll = true;
    }
}

/* Functions from imported files are compiled only when something refers to them. */
static void mark(cz_node *n);
static void reach_fn(cz_sym *y) {
    cgsym *c = cg_symof(y);
    if (c->reach) return;
    c->reach = true;
    if (y->defined && y->decl) mark(y->decl);
}

static void mark(cz_node *n) {
    if (!n) return;
    if (n->kind == CZ_N_NAME && n->sym && n->sym->kind == CZ_SYM_FUNC) reach_fn(n->sym);
    if (n->kind == CZ_N_INIT_LIST && n->aux) {
        cz_init *in = n->aux;
        for (size_t i = 0; i < in->n; i++) mark(in->items[i].expr);
    }
    for (uint32_t i = 0; i < n->nkids; i++) mark(n->kids[i]);
}

bool cz_codegen(cz_ctx *c, cz_node *unit, cz_module *m, FILE *out) {
    cg g = { .c = c, .m = m, .out = out };
    cur_g = &g;
    /* module name from the file name */
    const char *file = cz_file_name(c, unit->pos.file);
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    char name[64];
    size_t k = 0;
    for (; base[k] && base[k] != '.' && k < sizeof name - 1; k++)
        name[k] = (base[k] >= '0' && base[k] <= '9') || (base[k] >= 'a' && base[k] <= 'z') || (base[k] >= 'A' && base[k] <= 'Z') ? base[k] : '_';
    name[k] = 0;
    bprintf(&g.head, ".module %s\n", k ? name : "cz");
    for (size_t i = 0; i < m->npragmas; i++) pragma(&g, m->pragmas[i]);
    for (size_t i = 0; i < m->nglobals; i++) {
        cz_sym *y = m->globals[i];
        if (y->storage == CZ_ST_STATIC_LOCAL) continue;
        bool home = y->pos.file == unit->pos.file;
        if (home && y->kind == CZ_SYM_FUNC && !y->module) reach_fn(y);
        if (y->kind == CZ_SYM_VAR && y->defined && y->decl) mark(y->decl);
    }
    for (size_t i = 0; i < m->nglobals; i++) {
        cz_sym *y = m->globals[i];
        if (y->storage == CZ_ST_STATIC_LOCAL) continue;
        bool home = y->pos.file == unit->pos.file;
        if (y->kind == CZ_SYM_FUNC) {
            bool want = home || ((cgsym *)cg_symof(y))->reach;
            if (y->module) { if (y->used && want) import_decl(&g, y); }
            else if (!want) continue;
            else if (y->defined && y->decl) function(&g, y);
            else if (y->used && !y->builtin) {
                cz_error(c, y->pos, "the function '%.*s' is used but not defined", (int)y->namelen, y->name);
                g.failed = true;
            }
        } else if (y->kind == CZ_SYM_VAR) {
            if (y->module) {
                if (y->used) { cz_error(c, y->pos, "code generation does not support the imported variable '%.*s'", (int)y->namelen, y->name); g.failed = true; }
            } else if (y->defined && y->decl) {
                cgsym *cs = cg_symof(y);
                if (!cg_is_reg_ty(y->type) && y->type->kind != CZ_TY_ARRAY && !cg_is_agg(y->type)) {
                    cz_error(c, y->pos, "code generation does not support a global of this type yet");
                    g.failed = true;
                    continue;
                }
                cz_node *init = y->decl->kind == CZ_N_INIT_DECL && y->decl->nkids > 1 && y->decl->kids[1]->kind != CZ_N_NONE ? y->decl->kids[1] : NULL;
                cg_emit_object(&g, cs->label, y->type, y->align, (y->type->quals & CZ_Q_CONST) != 0, init);
                if (y->attrs & CZ_A_EXPORT)
                    bprintf(&g.head, ".sym %s export\n", cs->label);
            } else if (y->used) {
                cz_error(c, y->pos, "the variable '%.*s' is used but not defined", (int)y->namelen, y->name);
                g.failed = true;
            }
        }
    }
    /* library routines for string comparison */
    {
        const char *poll = g.auto_poll ? "" : "        poll\n";
        if (g.need_streq)
            bprintf(&g.text, "\n.func cz__streq iparams=4 iresults=1\n    bne a1, a3, .L2\n.L0:\n    beqi a1, 0, .L1\n"
                    "    ld8u t0, [a0]\n    ld8u t1, [a2]\n    bne t0, t1, .L2\n    addi a0, a0, 1\n    addi a2, a2, 1\n"
                    "    addi a1, a1, -1\n%s    jmp .L0\n.L1:\n    li a0, 1\n    ret\n.L2:\n    li a0, 0\n    ret\n.endfunc\n", poll);
        if (g.need_strcmp)
            bprintf(&g.text, "\n.func cz__strcmp iparams=4 iresults=1\n    mov t2, a1\n    bleu a1, a3, .L0\n    mov t2, a3\n.L0:\n"
                    "    beqi t2, 0, .L4\n    ld8u t0, [a0]\n    ld8u t1, [a2]\n    bne t0, t1, .L3\n    addi a0, a0, 1\n"
                    "    addi a2, a2, 1\n    addi t2, t2, -1\n%s    jmp .L0\n"
                    ".L3:\n    bltu t0, t1, .L2\n    li a0, 1\n    ret\n.L2:\n    li a0, -1\n    ret\n"
                    ".L4:\n    beq a1, a3, .L5\n    bltu a1, a3, .L2\n    li a0, 1\n    ret\n.L5:\n    li a0, 0\n    ret\n.endfunc\n", poll);
    }
    /* string literals */
    for (strlit *s = g.lits; s; s = s->next) {
        bprintf(&g.data, "%s:\n", s->label);
        put_bytes(&g.data, (const uint8_t *)s->p, s->n + 1);
    }
    if (!g.failed && !c->errors) {
        fputs(g.head.p ? g.head.p : "", out);
        if (g.data.n) { fputs("\n.data\n", out); fputs(g.data.p, out); }
        if (g.bss.n) { fputs("\n.bss\n", out); fputs(g.bss.p, out); }
        fputs("\n.text", out);
        fputs(g.text.p ? g.text.p : "", out);
    }
    free(g.head.p);
    free(g.data.p);
    free(g.bss.p);
    free(g.text.p);
    cur_g = NULL;
    return !g.failed && !c->errors;
}
