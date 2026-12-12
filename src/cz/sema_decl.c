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

/* Cz semantic analysis of declarations, initializers and statements
 * (08-language.md §4, §8.2). */
#include <stdio.h>

#include "sema_int.h"

#define IS_ERR(t) ((t)->kind == CZ_TY_ERROR)

/* ── Scopes ──────────────────────────────────────────────────────────────── */

static uint32_t hash_name(const char *p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ (uint8_t)p[i]) * 16777619u;
    return h;
}

static void *map_get(const map *m, const char *name, uint32_t len) {
    if (!m->cap) return NULL;
    uint32_t h = hash_name(name, len), i = h & (m->cap - 1);
    while (m->e[i].name) {
        if (m->e[i].hash == h && m->e[i].len == len && memcmp(m->e[i].name, name, len) == 0) return m->e[i].val;
        i = (i + 1) & (m->cap - 1);
    }
    return NULL;
}

static void map_put(S *s, map *m, const char *name, uint32_t len, void *val) {
    if ((m->n + 1) * 2 > m->cap) {
        uint32_t ncap = m->cap ? m->cap * 2 : 8;
        mentry *ne = cz_alloc(&s->c->arena, ncap * sizeof *ne);
        memset(ne, 0, ncap * sizeof *ne);
        for (uint32_t i = 0; i < m->cap; i++) {
            if (!m->e[i].name) continue;
            uint32_t j = m->e[i].hash & (ncap - 1);
            while (ne[j].name) j = (j + 1) & (ncap - 1);
            ne[j] = m->e[i];
        }
        m->e = ne;
        m->cap = ncap;
    }
    uint32_t h = hash_name(name, len), i = h & (m->cap - 1);
    while (m->e[i].name) {
        if (m->e[i].hash == h && m->e[i].len == len && memcmp(m->e[i].name, name, len) == 0) {
            m->e[i].val = val;
            return;
        }
        i = (i + 1) & (m->cap - 1);
    }
    m->e[i] = (mentry){ name, len, h, val };
    m->n++;
}

static void scope_push(S *s) {
    scope *sc = cz_alloc(&s->c->arena, sizeof *sc);
    memset(sc, 0, sizeof *sc);
    sc->up = s->cur;
    s->cur = sc;
}
static void scope_pop(S *s) { s->cur = s->cur->up; }

cz_sym *sx_lookup(S *s, const char *name, uint32_t len) {
    for (scope *sc = s->cur; sc; sc = sc->up) {
        cz_sym *y = map_get(&sc->syms, name, len);
        if (y) return y;
    }
    return NULL;
}

static cz_type *lookup_tag(S *s, const char *name, uint32_t len, bool all) {
    for (scope *sc = s->cur; sc; sc = all ? sc->up : NULL) {
        cz_type *t = map_get(&sc->tags, name, len);
        if (t) return t;
    }
    return NULL;
}

static cz_sym *new_sym(S *s, int kind, const cz_token *name, cz_type *type) {
    cz_sym *y = cz_alloc(&s->c->arena, sizeof *y);
    memset(y, 0, sizeof *y);
    y->kind = (uint8_t)kind;
    y->name = name->text;
    y->namelen = name->len;
    y->type = type;
    y->pos = name->pos;
    return y;
}

static void *grow_arr(S *s, void *old, size_t n, size_t *cap, size_t esz) {
    if (n < *cap) return old;
    size_t nc = *cap ? *cap * 2 : 16;
    void *p = cz_alloc(&s->c->arena, nc * esz);
    if (n) memcpy(p, old, n * esz);
    *cap = nc;
    return p;
}

static void add_global(S *s, cz_sym *y) {
    cz_module *m = s->m;
    m->globals = grow_arr(s, m->globals, m->nglobals, &s->cap_globals, sizeof *m->globals);
    m->globals[m->nglobals++] = y;
}

static void add_tag(S *s, cz_tag *g) {
    cz_module *m = s->m;
    m->tags = grow_arr(s, m->tags, m->ntags, &s->cap_tags, sizeof *m->tags);
    m->tags[m->ntags++] = g;
}

/* ── Attributes ──────────────────────────────────────────────────────────── */

typedef struct attr_set {
    unsigned flags;
    uint32_t align;
    const char *export_name;
    uint32_t exportlen;
    const char *builtin;
    uint32_t builtinlen;
} attr_set;

static bool name_is(const cz_token *t, const char *s) { return t->len == strlen(s) && memcmp(t->text, s, t->len) == 0; }

static attr_set attributes(S *s, cz_node *attrs) {
    attr_set a = { 0 };
    if (!attrs || attrs->kind != CZ_N_ATTRS) return a;
    for (uint32_t i = 0; i < attrs->nkids; i++) {
        cz_node *at = attrs->kids[i];
        const cz_token *t = &at->tok;
        struct { const char *n; unsigned f; } simple[] = {
            { "entry", CZ_A_ENTRY }, { "pure", CZ_A_PURE }, { "may_trap", CZ_A_MAY_TRAP }, { "noalloc", CZ_A_NOALLOC },
            { "noreturn", CZ_A_NORETURN }, { "readonly", CZ_A_READONLY },
        };
        bool known = false;
        for (size_t k = 0; k < sizeof simple / sizeof *simple; k++) {
            if (!name_is(t, simple[k].n)) continue;
            known = true;
            if (at->nkids) SERR(s, at->pos, "attribute '%s' takes no arguments", simple[k].n);
            a.flags |= simple[k].f;
        }
        if (name_is(t, "export")) {
            known = true;
            a.flags |= CZ_A_EXPORT;
            if (at->nkids > 1) SERR(s, at->pos, "attribute 'export' takes at most one argument");
            else if (at->nkids == 1) {
                cz_node *arg = at->kids[0];
                if (arg->kind != CZ_N_STRING || arg->tok.v.s.len == 0) SERR(s, arg->pos, "attribute 'export' needs a non-empty string");
                else {
                    a.export_name = arg->tok.v.s.ptr;
                    a.exportlen = (uint32_t)arg->tok.v.s.len;
                }
            }
        } else if (name_is(t, "builtin")) {
            known = true;
            a.flags |= CZ_A_BUILTIN;
            cz_node *arg = at->nkids == 1 ? at->kids[0] : NULL;
            if (!arg || arg->kind != CZ_N_STRING) SERR(s, at->pos, "attribute 'builtin' needs one string: the name of the built-in");
            else {
                a.builtin = arg->tok.v.s.ptr;
                a.builtinlen = (uint32_t)arg->tok.v.s.len;
            }
        } else if (name_is(t, "align")) {
            known = true;
            int64_t v;
            if (at->nkids != 1) SERR(s, at->pos, "attribute 'align' needs one argument");
            else if (sx_const_int(s, &at->kids[0], &v, "the alignment")) {
                if (v <= 0 || (v & (v - 1)) || v > 4096) SERR(s, at->kids[0]->pos, "an alignment must be a power of two up to 4096, not %lld", (long long)v);
                else a.align = (uint32_t)v;
            }
        }
        if (!known) SWARN(s, at->pos, "unknown attribute '%.*s' ignored", (int)t->len, t->text);
    }
    return a;
}

/* ── Types from specifiers ───────────────────────────────────────────────── */

typedef struct specs {
    cz_type *type;
    bool is_typedef, is_static, is_extern, is_inline;
    const cz_token *module;     /* extern "module" */
    unsigned quals;
    cz_pos pos;
    bool declares_tag;          /* the type is a struct, union or enum written here */
    cz_node *tagnode;
} specs;

static void static_assert_node(S *s, cz_node *n);
static cz_type *declarator(S *s, cz_type *base, cz_node *d, bool param, const cz_token **name, cz_node **params);

static cz_type *struct_spec(S *s, cz_node *n, bool alone);
static cz_type *enum_spec(S *s, cz_node *n);
static cz_type *inst_struct_fwd(S *s, cz_node *k);

static specs specifiers(S *s, cz_node *sp, bool alone) {
    specs r = { .type = &cz_t_err, .pos = sp->pos };
    int nshort = 0, nlong = 0, nsigned = 0, nunsigned = 0, nint = 0, nchar = 0;
    cz_type *base = NULL;
    bool bad = false;
    for (uint32_t i = 0; i < sp->nkids; i++) {
        cz_node *k = sp->kids[i];
        cz_type *t = NULL;
        switch (k->kind) {
        case CZ_N_SPEC:
            switch (k->op) {
            case CZ_K_TYPEDEF: r.is_typedef = true; break;
            case CZ_K_STATIC: r.is_static = true; break;
            case CZ_K_EXTERN: r.is_extern = true; if (k->tok.kind == CZ_T_STRING) r.module = &k->tok; break;
            case CZ_K_INLINE: r.is_inline = true; break;
            case CZ_K_CONST: r.quals |= CZ_Q_CONST; break;
            case CZ_K_VOLATILE: r.quals |= CZ_Q_VOLATILE; break;
            case CZ_K_RESTRICT:
                SERR(s, k->pos, "'restrict' only applies to pointers");
                bad = true;
                break;
            case CZ_K_SHORT: nshort++; break;
            case CZ_K_LONG: nlong++; break;
            case CZ_K_SIGNED: nsigned++; break;
            case CZ_K_UNSIGNED: nunsigned++; break;
            case CZ_K_INT: nint++; break;
            case CZ_K_CHAR: nchar++; break;
            case CZ_K_VOID: t = &cz_t_void; break;
            case CZ_K_BOOL: t = &cz_t_bool; break;
            case CZ_K_RUNE: t = &cz_t_rune; break;
            case CZ_K_STRING: t = &cz_t_string; break;
            case CZ_K_INT8: t = &cz_t_i8; break;
            case CZ_K_INT16: t = &cz_t_i16; break;
            case CZ_K_INT32: t = &cz_t_i32; break;
            case CZ_K_INT64: case CZ_K_ISIZE: t = &cz_t_i64; break;
            case CZ_K_UINT8: t = &cz_t_u8; break;
            case CZ_K_UINT16: t = &cz_t_u16; break;
            case CZ_K_UINT32: t = &cz_t_u32; break;
            case CZ_K_UINT64: case CZ_K_USIZE: t = &cz_t_u64; break;
            case CZ_K_FLOAT: case CZ_K_FLOAT32: t = &cz_t_f32; break;
            case CZ_K_DOUBLE: case CZ_K_FLOAT64: t = &cz_t_f64; break;
            default:
                SERR(s, k->pos, "unexpected '%s' in a declaration", cz_tok_name(k->op));
                bad = true;
                break;
            }
            break;
        case CZ_N_TYPENAME: {
            cz_sym *y = sx_lookup(s, k->tok.text, k->tok.len);
            if (!y || y->kind != CZ_SYM_TYPEDEF) {
                SERR(s, k->pos, "'%.*s' is not a type name", (int)k->tok.len, k->tok.text);
                bad = true;
            } else t = y->type;
            break;
        }
        case CZ_N_STRUCT: case CZ_N_UNION:
            t = struct_spec(s, k, alone && sp->nkids == 1);
            r.declares_tag = true;
            r.tagnode = k;
            break;
        case CZ_N_INSTANCE:
            t = inst_struct_fwd(s, k);
            break;
        case CZ_N_ENUM:
            t = enum_spec(s, k);
            r.declares_tag = true;
            r.tagnode = k;
            break;
        default: break;
        }
        if (t) {
            if (base) {
                SERR(s, k->pos, "two or more types in one declaration ('%s' and '%s')", cz_ts(base), cz_ts(t));
                bad = true;
            } else base = t;
        }
    }
    if (bad) return r;
    bool mods = nshort || nlong || nsigned || nunsigned;
    if (nsigned && nunsigned) { SERR(s, sp->pos, "both 'signed' and 'unsigned' in one declaration"); return r; }
    if (nshort + nlong > 1 && !(nlong == 2 && !nshort)) { SERR(s, sp->pos, "invalid combination of 'short' and 'long'"); return r; }
    if (nlong == 2) { SERR(s, sp->pos, "'long long' does not exist in Cz; use 'int64'"); return r; }
    if (nint > 1 || nchar > 1) { SERR(s, sp->pos, "duplicate type keyword"); return r; }
    if (base) {
        if (mods || nint || nchar) {
            SERR(s, sp->pos, "'%s' cannot be combined with 'short', 'long', 'signed', 'unsigned', 'int' or 'char'", cz_ts(base));
            return r;
        }
    } else if (nchar) {
        if (nshort || nlong || nint) { SERR(s, sp->pos, "invalid combination with 'char'"); return r; }
        base = nsigned ? &cz_t_i8 : nunsigned ? &cz_t_u8 : &cz_t_char;
    } else if (nint || mods) {
        unsigned bits = nshort ? 16 : nlong ? 64 : 32;
        bool sg = !nunsigned;
        base = bits == 16 ? (sg ? &cz_t_i16 : &cz_t_u16) : bits == 64 ? (sg ? &cz_t_i64 : &cz_t_u64) : (sg ? &cz_t_i32 : &cz_t_u32);
    } else {
        SERR(s, sp->pos, "a declaration needs a type");
        return r;
    }
    r.type = r.quals ? cz_qualified(s->c, base, r.quals) : base;
    return r;
}

/* ── Structs, unions, enums ──────────────────────────────────────────────── */

static cz_tag *new_tag(S *s, int kind, const cz_token *name, cz_pos pos) {
    cz_tag *g = cz_alloc(&s->c->arena, sizeof *g);
    memset(g, 0, sizeof *g);
    g->kind = kind;
    g->pos = pos;
    if (name && name->kind == CZ_T_IDENT) {
        g->name = name->text;
        g->namelen = name->len;
    }
    g->align = 1;
    if (kind == CZ_TY_ENUM) g->under = &cz_t_i32;
    add_tag(s, g);
    return g;
}

typedef struct mbuf { cz_member *v; size_t n, cap; } mbuf;

static void add_member(S *s, mbuf *b, cz_member m) {
    b->v = grow_arr(s, b->v, b->n, &b->cap, sizeof *b->v);
    b->v[b->n++] = m;
}

static void define_members(S *s, cz_tag *g, cz_node *body) {
    mbuf mb = { 0 };
    unsigned errs0 = s->c->errors;
    bool is_union = g->kind == CZ_TY_UNION;
    uint32_t user_align = g->user_align;
    for (uint32_t i = 0; i < body->nkids; i++) {
        cz_node *item = body->kids[i];
        if (item->kind == CZ_N_STATIC_ASSERT) { static_assert_node(s, item); continue; }
        if (item->kind != CZ_N_FIELDS) continue;
        specs sp = specifiers(s, item->kids[0], false);
        if (sp.is_typedef || sp.is_static || sp.is_extern || sp.is_inline) {
            SERR(s, item->pos, "a member cannot have a storage class");
            continue;
        }
        if (item->nkids == 1) {     /* an anonymous struct or union member */
            cz_type *t = sp.type;
            if (IS_ERR(t)) continue;
            if ((t->kind == CZ_TY_STRUCT || t->kind == CZ_TY_UNION) && sp.tagnode && sp.tagnode->tok.kind != CZ_T_IDENT && t->tag->complete) {
                cz_member m = { .type = t, .pos = item->pos };
                add_member(s, &mb, m);
            } else {
                SWARN(s, item->pos, "this declaration declares no member");
            }
            continue;
        }
        for (uint32_t j = 1; j < item->nkids; j++) {
            cz_node *f = item->kids[j];
            cz_node *d = f->kids[0], *w = f->kids[1];
            const cz_token *name = NULL;
            cz_type *t = sp.type;
            cz_member m = { .pos = f->pos };
            if (d->kind == CZ_N_DECLARATOR) {
                t = declarator(s, sp.type, d, false, &name, NULL);
                if (name && name->kind == CZ_T_IDENT) { m.name = name->text; m.namelen = name->len; m.pos = name->pos; }
            }
            if (IS_ERR(t)) continue;
            m.type = t;
            if (w->kind != CZ_N_NONE) {
                int64_t width;
                m.is_bit = true;
                if (!sx_const_int(s, &f->kids[1], &width, "a bit-field width")) continue;
                w = f->kids[1];
                if (!cz_is_integer(t)) {
                    SERR(s, f->pos, "a bit-field must have an integer type, not '%s'", cz_ts(t));
                    continue;
                }
                if (width < 0 || (width > (int64_t)(cz_sizeof(t) * 8)) || (t->kind == CZ_TY_BOOL && width > 1)) {
                    SERR(s, w->pos, "the width %lld does not fit '%s'", (long long)width, cz_ts(t));
                    continue;
                }
                if (width == 0 && m.name) {
                    SERR(s, w->pos, "a named bit-field cannot have width 0");
                    continue;
                }
                m.bit_width = (uint32_t)width;
            } else if (!m.name) {
                SERR(s, f->pos, "a member needs a name");
                continue;
            } else {
                if (t->kind == CZ_TY_FUNC) { SERR(s, m.pos, "member '%.*s' is a function; use a function pointer", (int)m.namelen, m.name); continue; }
                bool last = i + 1 == body->nkids && j + 1 == item->nkids;
                if (t->kind == CZ_TY_ARRAY && t->len < 0 && last && !is_union && mb.n > 0) {
                    /* a flexible array member */
                } else if (!cz_is_complete(t)) {
                    SERR(s, m.pos, "member '%.*s' has incomplete type '%s'", (int)m.namelen, m.name, cz_ts(t));
                    continue;
                }
            }
            if (m.name) {
                bool dup = false;
                for (size_t q = 0; q < mb.n; q++)
                    if (mb.v[q].name && mb.v[q].namelen == m.namelen && memcmp(mb.v[q].name, m.name, m.namelen) == 0) dup = true;
                if (dup) { SERR(s, m.pos, "duplicate member '%.*s'", (int)m.namelen, m.name); continue; }
            }
            add_member(s, &mb, m);
        }
    }
    /* A name inside an anonymous member may repeat a name outside it. */
    for (size_t q = 0; q < mb.n; q++) {
        if (mb.v[q].name || mb.v[q].is_bit) continue;
        const cz_type *at = mb.v[q].type;
        for (uint32_t w = 0; w < at->tag->nmembers; w++) {
            const cz_member *im = &at->tag->members[w];
            if (!im->name) continue;
            for (size_t o = 0; o < mb.n; o++) {
                if (o == q || !mb.v[o].name) continue;
                if (mb.v[o].namelen == im->namelen && memcmp(mb.v[o].name, im->name, im->namelen) == 0)
                    SERR(s, mb.v[o].pos, "duplicate member '%.*s'", (int)im->namelen, im->name);
            }
        }
    }
    if (mb.n == 0 && s->c->errors == errs0) SERR(s, g->pos, "a %s needs at least one member", is_union ? "union" : "struct");
    g->members = mb.v;
    g->nmembers = (uint32_t)mb.n;
    g->user_align = user_align;
    g->complete = true;
    if (!cz_layout(g)) {
        SERR(s, g->pos, "the %s is too large", is_union ? "union" : "struct");
        g->size = 0;
    }
}

static cz_type *struct_spec(S *s, cz_node *n, bool alone) {
    int kind = n->kind == CZ_N_STRUCT ? CZ_TY_STRUCT : CZ_TY_UNION;
    const char *kw = kind == CZ_TY_STRUCT ? "struct" : "union";
    bool has_tag = n->tok.kind == CZ_T_IDENT, body = n->op != 0;
    cz_type *t = NULL;
    if (has_tag) {
        t = lookup_tag(s, n->tok.text, n->tok.len, !(body || alone));
        if (t && t->kind != kind) {
            SERR(s, n->pos, "'%.*s' is a %s, not a %s", (int)n->tok.len, n->tok.text, t->kind == CZ_TY_ENUM ? "enum" : t->kind == CZ_TY_STRUCT ? "struct" : "union", kw);
            return &cz_t_err;
        }
    }
    if (!t) {
        cz_tag *g = new_tag(s, kind, &n->tok, n->pos);
        t = cz_tag_type(s->c, g);
        if (has_tag) map_put(s, &s->cur->tags, n->tok.text, n->tok.len, t);
    } else if (body && t->tag->complete) {
        SERR(s, n->pos, "redefinition of '%s %.*s'", kw, (int)n->tok.len, n->tok.text);
        return &cz_t_err;
    }
    if (body) {
        t->tag->pos = n->pos;
        if (s->pending_align) t->tag->user_align = s->pending_align;
        define_members(s, t->tag, n);
    }
    return t;
}

static cz_type *enum_spec(S *s, cz_node *n) {
    bool has_tag = n->tok.kind == CZ_T_IDENT, body = n->op != 0;
    cz_type *t = has_tag ? lookup_tag(s, n->tok.text, n->tok.len, !body) : NULL;
    if (t && t->kind != CZ_TY_ENUM) {
        SERR(s, n->pos, "'%.*s' is not an enum", (int)n->tok.len, n->tok.text);
        return &cz_t_err;
    }
    if (!t) {
        if (has_tag && !body) {
            SERR(s, n->pos, "unknown enum '%.*s'", (int)n->tok.len, n->tok.text);
            return &cz_t_err;
        }
        cz_tag *g = new_tag(s, CZ_TY_ENUM, &n->tok, n->pos);
        t = cz_tag_type(s->c, g);
        if (has_tag) map_put(s, &s->cur->tags, n->tok.text, n->tok.len, t);
    } else if (body && t->tag->complete) {
        SERR(s, n->pos, "redefinition of 'enum %.*s'", (int)n->tok.len, n->tok.text);
        return &cz_t_err;
    }
    if (!body) return t;
    cz_tag *g = t->tag;
    g->complete = true;                 /* the enumerators may use the enum's own type */
    int64_t next = 0;
    cz_i128 lo = 0, hi = 0;
    bool first = true;
    mbuf mb = { 0 };
    for (uint32_t i = 0; i < n->nkids; i++) {
        cz_node *e = n->kids[i];
        if (e->kind != CZ_N_ENUMERATOR) continue;
        int64_t v = next;
        if (e->kids[0]->kind != CZ_N_NONE) {
            if (!sx_const_int(s, &e->kids[0], &v, "an enumerator value")) v = next;
            else if (!cz_signed(e->kids[0]->type) && e->kids[0]->cv.u > INT64_MAX) {
                SERR(s, e->kids[0]->pos, "the enumerator value is too large");
                v = next;
            }
        }
        cz_sym *prev = map_get(&s->cur->syms, e->tok.text, e->tok.len);
        if (prev) SERR(s, e->tok.pos, "redeclaration of '%.*s'", (int)e->tok.len, e->tok.text);
        else {
            cz_sym *y = new_sym(s, CZ_SYM_ENUMCONST, &e->tok, t);
            y->value = v;
            y->has_value = true;
            y->defined = true;
            y->decl = e;
            e->sym = y;
            map_put(s, &s->cur->syms, e->tok.text, e->tok.len, y);
            add_member(s, &mb, (cz_member){ .name = e->tok.text, .namelen = e->tok.len, .type = t, .offset = (uint64_t)v, .pos = e->tok.pos });
        }
        if (first || v < lo) lo = v;
        if (first || v > hi) hi = v;
        first = false;
        next = v + 1;
    }
    g->members = mb.v;
    g->nmembers = (uint32_t)mb.n;
    g->under = (lo < INT32_MIN || hi > INT32_MAX) ? &cz_t_i64 : &cz_t_i32;
    if (n->nkids == 0) g->under = &cz_t_i32;
    return t;
}

/* ── Declarators ─────────────────────────────────────────────────────────── */

#define CZ_MAX_ARRAY ((int64_t)1 << 40)

/* The type of a declarator applied to base. A parameter's type is adjusted
 * (arrays and functions become pointers). *params gets the FUNCTION node's
 * PARAM children owner (the DECLARATOR's first FUNCTION), for definitions. */
static cz_type *func_type(S *s, cz_node *fn, cz_type *ret) {
    if (ret->kind == CZ_TY_ARRAY || ret->kind == CZ_TY_FUNC) {
        SERR(s, fn->pos, "a function cannot return '%s'", cz_ts(ret));
        return &cz_t_err;
    }
    cz_type **ps = fn->nkids ? cz_alloc(&s->c->arena, fn->nkids * sizeof *ps) : NULL;
    uint32_t np = 0;
    bool variadic = false;
    for (uint32_t i = 0; i < fn->nkids; i++) {
        cz_node *p = fn->kids[i];
        bool va = p->op == CZ_P_ELLIPSIS;
        attributes(s, p->kids[0]);
        specs sp = specifiers(s, p->kids[1], false);
        if (sp.is_typedef || sp.is_static || sp.is_extern || sp.is_inline) {
            SERR(s, p->pos, "a parameter cannot have a storage class");
            continue;
        }
        cz_type *t = sp.type;
        cz_node *d = p->kids[2];
        if (d->kind == CZ_N_DECLARATOR) t = declarator(s, sp.type, d, true, NULL, NULL);
        if (IS_ERR(t)) { ps[np++] = &cz_t_err; continue; }
        if (t->kind == CZ_TY_ARRAY) t = cz_ptr_to(s->c, t->base, 0);
        else if (t->kind == CZ_TY_FUNC) t = cz_ptr_to(s->c, t, 0);
        if (t->kind == CZ_TY_VOID) {
            SERR(s, p->pos, "a parameter cannot have type void");
            ps[np++] = &cz_t_err;
            continue;
        }
        if (va) {
            if (!cz_is_args_type(t)) {
                SERR(s, p->pos, "the parameter before '...' must be a struct { const T *items; int64 count; } with sizeof(T) == %d, not '%s'", CZ_VA_SIZE, cz_ts(t));
                ps[np++] = &cz_t_err;
                continue;
            }
            variadic = true;
        }
        ps[np++] = cz_unqualified(s->c, t);
    }
    return cz_func_type(s->c, ret, ps, np, variadic);
}

static cz_type *declarator(S *s, cz_type *base, cz_node *d, bool param, const cz_token **name, cz_node **params) {
    (void)param;
    if (name) *name = d->tok.kind == CZ_T_IDENT ? &d->tok : NULL;
    cz_type *t = base;
    for (uint32_t i = d->nkids; i-- > 0;) {
        cz_node *k = d->kids[i];
        if (IS_ERR(t)) return t;
        switch (k->kind) {
        case CZ_N_PTR:
            t = cz_ptr_to(s->c, t, k->op);
            break;
        case CZ_N_ARRAY: {
            int64_t len = -1;
            if (t->kind == CZ_TY_VOID || t->kind == CZ_TY_FUNC || !(cz_is_complete(t))) {
                SERR(s, k->pos, "an array element cannot have type '%s'", cz_ts(t));
                return &cz_t_err;
            }
            if (k->kids[0]->kind != CZ_N_NONE) {
                if (!sx_const_int(s, &k->kids[0], &len, "an array size")) return &cz_t_err;
                if (len <= 0) {
                    SERR(s, k->kids[0]->pos, "an array size must be positive, not %lld", (long long)len);
                    return &cz_t_err;
                }
                if (len > CZ_MAX_ARRAY || (uint64_t)len * cz_sizeof(t) > (uint64_t)CZ_MAX_ARRAY) {
                    SERR(s, k->kids[0]->pos, "the array is too large");
                    return &cz_t_err;
                }
            }
            t = cz_array_of(s->c, t, len);
            break;
        }
        case CZ_N_FUNCTION:
            if (params && i == 0) *params = k;
            t = func_type(s, k, t);
            break;
        default: break;
        }
    }
    return t;
}

cz_type *sx_type_name(S *s, cz_node *tn) {
    if (tn->type) return tn->type;
    specs sp = specifiers(s, tn->kids[0], false);
    cz_type *t = sp.type;
    if (sp.is_typedef || sp.is_static || sp.is_extern || sp.is_inline) {
        SERR(s, tn->pos, "a type name cannot have a storage class");
        t = &cz_t_err;
    }
    if (!IS_ERR(t) && tn->kids[1]->kind == CZ_N_DECLARATOR) t = declarator(s, t, tn->kids[1], false, NULL, NULL);
    tn->type = t;
    return t;
}

/* ── Initializers ────────────────────────────────────────────────────────── */

typedef struct ibuf { cz_init_item *v; size_t n, cap; } ibuf;

typedef struct cursor {
    cz_node **v;
    size_t n, i;
    cz_node *pending;       /* the initializer of a designation, in place of v[i] */
} cursor;

static cz_node *peek(cursor *c) { return c->pending ? c->pending : c->i < c->n ? c->v[c->i] : NULL; }
static void take(cursor *c) { if (c->pending) c->pending = NULL; else c->i++; }

typedef struct ictx {
    S *s;
    ibuf *out;
    bool statics;
} ictx;

static void emit(ictx *x, uint64_t off, cz_type *t, cz_node *e, uint32_t bit_off, uint32_t bit_width) {
    ibuf *b = x->out;
    b->v = grow_arr(x->s, b->v, b->n, &b->cap, sizeof *b->v);
    b->v[b->n++] = (cz_init_item){ off, t, e, bit_off, bit_width };
}

static bool is_char_array(const cz_type *t) {
    return t->kind == CZ_TY_ARRAY && cz_is_byte_type(t->base);
}

static void init_sub(ictx *x, cz_type *t, uint64_t off, cursor *cur, bool elided, uint32_t bit_off, uint32_t bit_width);

static void init_scalar_expr(ictx *x, cz_type *t, uint64_t off, cz_node *e, uint32_t bo, uint32_t bw) {
    S *s = x->s;
    cz_node *ex = e;
    sx_rvalue(s, &ex);
    if (IS_ERR(ex->type)) return;
    if (!sx_convert(s, &ex, cz_unqualified(s->c, t), "initializing")) return;
    if (x->statics && !sx_static_ok(ex)) {
        SERR(s, e->pos, "the initializer is not a constant");
        return;
    }
    emit(x, off, t, ex, bo, bw);
}

static bool try_string_init(ictx *x, cz_type *t, uint64_t off, cz_node *e, int64_t *newlen) {
    if (!is_char_array(t) || e->kind != CZ_N_STRING) return false;
    sx_expr(x->s, &e);
    size_t len = e->tok.v.s.len;
    if (t->len >= 0 && (uint64_t)len > (uint64_t)t->len) {
        SERR(x->s, e->pos, "the string (%zu bytes) is too long for '%s'", len, cz_ts(t));
        return true;
    }
    if (newlen) *newlen = (int64_t)len + 1;
    e->type = t->len >= 0 ? t : cz_array_of(x->s->c, t->base, (int64_t)len + 1);
    emit(x, off, e->type, e, 0, 0);
    return true;
}

static void init_braced(ictx *x, cz_type **pt, uint64_t off, cz_node *list);

static bool find_designated(S *s, cz_type *t, cz_node *des, cz_type **ot, uint64_t *ooff, uint32_t *bo, uint32_t *bw, int64_t *top_index) {
    if (des->kind == CZ_N_DESIG_FIELD) {
        if (t->kind != CZ_TY_STRUCT && t->kind != CZ_TY_UNION) {
            SERR(s, des->pos, "'.%.*s' used on '%s', which is not a struct or union", (int)des->tok.len, des->tok.text, cz_ts(t));
            return false;
        }
        uint64_t o = 0;
        const cz_member *m = cz_find_member(t, des->tok.text, des->tok.len, &o);
        if (!m) {
            SERR(s, des->pos, "'%s' has no member named '%.*s'", cz_ts(t), (int)des->tok.len, des->tok.text);
            return false;
        }
        *ot = m->type;
        *ooff += o;
        *bo = m->bit_off;
        *bw = m->is_bit ? (m->bit_width ? m->bit_width : 0) : 0;
        if (top_index) {
            for (uint32_t i = 0; i < t->tag->nmembers; i++) {
                const cz_member *tm = &t->tag->members[i];
                uint64_t io;
                if ((tm->name && tm->namelen == des->tok.len && memcmp(tm->name, des->tok.text, tm->namelen) == 0) ||
                    (!tm->name && !tm->is_bit && cz_find_member(tm->type, des->tok.text, des->tok.len, &io))) {
                    *top_index = i;
                    break;
                }
            }
        }
        return true;
    }
    if (t->kind != CZ_TY_ARRAY) {
        SERR(s, des->pos, "'[...]' used on '%s', which is not an array", cz_ts(t));
        return false;
    }
    int64_t idx;
    if (!sx_const_int(s, &des->kids[0], &idx, "an array designator")) return false;
    if (idx < 0 || (t->len >= 0 && idx >= t->len)) {
        SERR(s, des->pos, "the index %lld is outside '%s'", (long long)idx, cz_ts(t));
        return false;
    }
    *ot = t->base;
    *ooff += (uint64_t)idx * cz_sizeof(t->base);
    *bo = *bw = 0;
    if (top_index) *top_index = idx;
    return true;
}

static void init_members(ictx *x, cz_type *t, uint64_t off, cursor *cur, bool elided, int64_t start);
static void init_elems(ictx *x, cz_type **pt, uint64_t off, cursor *cur, bool elided, int64_t start, int64_t *max_out);

/* A designation "[i].m = v" (the DESIG_INIT it, designator number di of
 * them) applied to the object t at off. After a nested designation the
 * items that follow continue inside the innermost object (as in C), then
 * in the ones around it. Returns the index of the member or element of t
 * that the first designator named, or -1 after an error. */
static int64_t designate(ictx *x, cz_type *t, uint64_t off, cz_node *it, uint32_t di, cursor *cur) {
    S *s = x->s;
    cz_type *ct = NULL;
    uint64_t o = off;
    uint32_t bo = 0, bw = 0;
    int64_t top = -1;
    if (!find_designated(s, t, it->kids[di], &ct, &o, &bo, &bw, &top)) return -1;
    if (di + 2 == it->nkids) {
        cur->pending = it->kids[it->nkids - 1];
        init_sub(x, ct, o, cur, false, bo, bw);
        cur->pending = NULL;
        return top;
    }
    int64_t inner = designate(x, ct, o, it, di + 1, cur);
    if (inner >= 0) {
        if (ct->kind == CZ_TY_STRUCT || ct->kind == CZ_TY_UNION) init_members(x, ct, o, cur, true, inner + 1);
        else if (ct->kind == CZ_TY_ARRAY) init_elems(x, &ct, o, cur, true, inner + 1, NULL);
    }
    return top;
}

/* Initialize the members of struct or union t, taking items from cur,
 * starting with member number start. If elided, stop at the first
 * designator or when the members are used up. */
static void init_members(ictx *x, cz_type *t, uint64_t off, cursor *cur, bool elided, int64_t start) {
    S *s = x->s;
    cz_tag *g = t->tag;
    bool is_union = t->kind == CZ_TY_UNION;
    int64_t m = start;
    bool any = start > 0 && is_union;
    for (;;) {
        cz_node *it = peek(cur);
        if (!it) break;
        if (it->kind == CZ_N_DESIG_INIT) {
            if (elided) break;
            cur->i++;
            int64_t top = designate(x, t, off, it, 0, cur);
            if (top >= 0) m = top + 1;
            any = true;
            continue;
        }
        while (m < (int64_t)g->nmembers && !g->members[m].name && g->members[m].is_bit) m++;
        if (m >= (int64_t)g->nmembers || (is_union && any)) {
            if (elided) break;
            SERR(s, it->pos, "too many initializers for '%s'", cz_ts(t));
            take(cur);
            continue;
        }
        const cz_member *mm = &g->members[m];
        init_sub(x, mm->type, off + mm->offset, cur, true, mm->bit_off, mm->is_bit ? mm->bit_width : 0);
        m++;
        any = true;
    }
}

static void init_elems(ictx *x, cz_type **pt, uint64_t off, cursor *cur, bool elided, int64_t start, int64_t *max_out) {
    S *s = x->s;
    cz_type *t = *pt;
    int64_t idx = start, max = start;
    cz_type *el = t->base;
    uint64_t esz = cz_sizeof(el);
    for (;;) {
        cz_node *it = peek(cur);
        if (!it) break;
        if (it->kind == CZ_N_DESIG_INIT) {
            if (elided) break;
            cur->i++;
            int64_t top = designate(x, t, off, it, 0, cur);
            if (top >= 0) {
                idx = top + 1;
                if (idx > max) max = idx;
            }
            continue;
        }
        if (t->len >= 0 && idx >= t->len) {
            if (elided) break;
            SERR(s, it->pos, "too many initializers for '%s'", cz_ts(t));
            take(cur);
            continue;
        }
        init_sub(x, el, off + (uint64_t)idx * esz, cur, true, 0, 0);
        idx++;
        if (idx > max) max = idx;
    }
    if (max_out) *max_out = max;
    if (t->len < 0 && !elided) *pt = cz_array_of(s->c, el, max);
}

static void init_sub(ictx *x, cz_type *t, uint64_t off, cursor *cur, bool elided, uint32_t bit_off, uint32_t bit_width) {
    S *s = x->s;
    cz_node *it = peek(cur);
    if (!it) return;
    if (IS_ERR(t)) { take(cur); return; }
    if (it->kind == CZ_N_INIT_LIST) {
        take(cur);
        init_braced(x, &t, off, it);
        return;
    }
    if (it->kind == CZ_N_DESIG_INIT) { take(cur); return; }
    switch (t->kind) {
    case CZ_TY_STRUCT: case CZ_TY_UNION: {
        if (!t->tag->complete) {
            SERR(s, it->pos, "cannot initialize the incomplete type '%s'", cz_ts(t));
            take(cur);
            return;
        }
        cz_node *e = it;
        cz_type *et = sx_rvalue(s, &e);
        if (!IS_ERR(et) && cz_same(et, t)) {
            take(cur);
            if (x->statics && !sx_static_ok(e)) SERR(s, it->pos, "the initializer is not a constant");
            else emit(x, off, t, e, 0, 0);
            return;
        }
        if (IS_ERR(et)) { take(cur); return; }
        init_members(x, t, off, cur, true, 0);
        return;
    }
    case CZ_TY_VEC: {                       /* a vector value, or lanes taken one by one like array elements */
        cz_node *e = it;
        cz_type *et = sx_rvalue(s, &e);
        if (!IS_ERR(et) && et->kind == CZ_TY_VEC) {
            take(cur);
            if (sx_convert(s, &e, cz_unqualified(s->c, t), "initializing")) {
                if (x->statics) SERR(s, it->pos, "the initializer is not a constant");
                else emit(x, off, t, e, 0, 0);
            }
            return;
        }
        if (IS_ERR(et)) { take(cur); return; }
        cz_type *tt = cz_array_of(s->c, t->base, t->len);
        init_elems(x, &tt, off, cur, true, 0, NULL);
        return;
    }
    case CZ_TY_ARRAY: {
        int64_t nl;
        if (try_string_init(x, t, off, it, &nl)) { take(cur); return; }
        cz_type *tt = t;
        init_elems(x, &tt, off, cur, true, 0, NULL);
        return;
    }
    default:
        take(cur);
        init_scalar_expr(x, t, off, it, bit_off, bit_width);
        (void)elided;
        return;
    }
}

/* t: the object's type; an unsized array gets its size from the list. */
static void init_braced(ictx *x, cz_type **pt, uint64_t off, cz_node *list) {
    S *s = x->s;
    cz_type *t = *pt;
    cursor cur = { list->kids, list->nkids, 0, NULL };
    if (IS_ERR(t)) return;
    switch (t->kind) {
    case CZ_TY_STRUCT: case CZ_TY_UNION:
        if (!t->tag->complete) {
            SERR(s, list->pos, "cannot initialize the incomplete type '%s'", cz_ts(t));
            return;
        }
        init_members(x, t, off, &cur, false, 0);
        break;
    case CZ_TY_VEC: {
        if (t->raw) { SERR(s, list->pos, "vec128 has no lanes: initialize a vector type, or cast"); return; }
        if (cur.n > (uint32_t)t->len) { SERR(s, cur.v[t->len]->pos, "too many initializers for '%s'", cz_ts(t)); return; }
        cz_type *tt = cz_array_of(s->c, t->base, t->len);
        init_elems(x, &tt, off, &cur, false, 0, NULL);
        break;
    }
    case CZ_TY_ARRAY:
        if (cur.n == 1 && peek(&cur)->kind == CZ_N_STRING && is_char_array(t)) {
            int64_t nl;
            if (try_string_init(x, t, off, cur.v[0], &nl)) {
                if (t->len < 0) *pt = cz_array_of(s->c, t->base, nl);
                return;
            }
        }
        init_elems(x, pt, off, &cur, false, 0, NULL);
        break;
    case CZ_TY_STRING: {
        /* { ptr, len } */
        if (cur.n == 0) return;
        if (cur.n != 2) {
            SERR(s, list->pos, "a string is initialized from '{ ptr, len }' or from a string");
            return;
        }
        init_scalar_expr(x, cz_string_ptr.type, off, cur.v[0], 0, 0);
        init_scalar_expr(x, cz_string_len.type, off + 8, cur.v[1], 0, 0);
        break;
    }
    default:
        /* braces around a scalar: { value } */
        if (cur.n > 1) SERR(s, cur.v[1]->pos, "too many initializers for '%s'", cz_ts(t));
        if (cur.n) {
            if (cur.v[0]->kind == CZ_N_DESIG_INIT)
                SERR(s, cur.v[0]->pos, "a designator needs a struct, union or array, not '%s'", cz_ts(t));
            else if (cur.v[0]->kind == CZ_N_INIT_LIST)
                SERR(s, cur.v[0]->pos, "too many braces around the initializer of '%s'", cz_ts(t));
            else init_scalar_expr(x, t, off, cur.v[0], 0, 0);
        }
        break;
    }
}

static cz_init *finish_init(S *s, ibuf *b) {
    cz_init *in = cz_alloc(&s->c->arena, sizeof *in);
    in->items = b->v;
    in->n = b->n;
    return in;
}

/* Analyze an initializer for an object of type *pt (an unsized array is
 * completed). Returns false after an error. init is an expression or INIT_LIST. */
static bool initialize(S *s, cz_type **pt, cz_node **slot, bool statics) {
    cz_type *t = *pt;
    cz_node *init = *slot;
    if (IS_ERR(t)) return false;
    unsigned before = s->c->errors;
    ictx x = { s, &(ibuf){ 0 }, statics };
    if (init->kind == CZ_N_INIT_LIST) {
        init_braced(&x, pt, 0, init);
        init->type = *pt;
        init->aux = finish_init(s, x.out);
    } else if (is_char_array(t) && init->kind == CZ_N_STRING) {
        int64_t nl;
        try_string_init(&x, t, 0, init, &nl);
        if (t->len < 0) *pt = cz_array_of(s->c, t->base, nl);
    } else if (t->kind == CZ_TY_ARRAY) {
        SERR(s, init->pos, "an array needs a braced initializer");
    } else if (t->kind == CZ_TY_VEC) {
        cz_node *e = *slot;
        sx_rvalue(s, &e);
        if (!IS_ERR(e->type) && sx_convert(s, &e, cz_unqualified(s->c, t), "initializing")) {
            if (statics) SERR(s, init->pos, "a static vector needs a braced initializer");
            *slot = e;
        }
    } else if (t->kind == CZ_TY_STRUCT || t->kind == CZ_TY_UNION) {
        cz_type *et = sx_rvalue(s, slot);
        if (!IS_ERR(et)) {
            if (!cz_same(et, t)) SERR(s, init->pos, "cannot initialize '%s' from '%s'", cz_ts(t), cz_ts(et));
            else if (statics && !sx_static_ok(*slot)) SERR(s, init->pos, "the initializer is not a constant");
        }
    } else {
        cz_node *e = *slot;
        sx_rvalue(s, &e);
        if (!IS_ERR(e->type) && sx_convert(s, &e, cz_unqualified(s->c, t), "initializing")) {
            if (statics && !sx_static_ok(e)) SERR(s, init->pos, "the initializer is not a constant");
            *slot = e;
        }
    }
    return s->c->errors == before;
}

cz_type *sx_compound_lit(S *s, cz_node *n) {
    cz_type *t = sx_type_name(s, n->kids[0]);
    if (IS_ERR(t)) return t;
    if (t->kind == CZ_TY_VOID || t->kind == CZ_TY_FUNC || (!cz_is_complete(t) && t->kind != CZ_TY_ARRAY)) {
        SERR(s, n->pos, "a compound literal cannot have type '%s'", cz_ts(t));
        return &cz_t_err;
    }
    if (!initialize(s, &t, &n->kids[1], s->depth == 0 || s->in_static)) return &cz_t_err;
    n->aux = n->kids[1]->aux;
    n->flags |= CZ_NF_LVALUE;
    return t;
}

/* ── static_assert ───────────────────────────────────────────────────────── */

static void static_assert_node(S *s, cz_node *n) {
    int64_t v;
    if (!sx_const_int(s, &n->kids[0], &v, "the static_assert condition")) return;
    if (v) return;
    if (n->kids[1]->kind == CZ_N_STRING) {
        SERR(s, n->pos, "static assertion failed: %.*s", (int)n->kids[1]->tok.v.s.len, n->kids[1]->tok.v.s.ptr);
    } else SERR(s, n->pos, "static assertion failed");
}

void sx_static_assert(S *s, cz_node *n) { static_assert_node(s, n); }

/* ── Declarations ────────────────────────────────────────────────────────── */

static bool types_compatible(const cz_type *a, const cz_type *b) {
    if (cz_same_q(a, b)) return true;
    if (a->kind == CZ_TY_ARRAY && b->kind == CZ_TY_ARRAY && cz_same_q(a->base, b->base) && (a->len < 0 || b->len < 0)) return true;
    return false;
}

static void apply_attrs(S *s, cz_sym *y, const attr_set *a, cz_pos pos) {
    y->attrs |= a->flags;
    if (a->align) y->align = a->align;
    if (a->builtin) { y->builtin = a->builtin; y->builtinlen = a->builtinlen; }
    if (a->export_name) { y->export_name = a->export_name; y->exportlen = a->exportlen; }
    if ((a->flags & CZ_A_EXPORT) && y->kind == CZ_SYM_FUNC && y->is_extern && y->module)
        SERR(s, pos, "a host import cannot be exported");
    if ((a->flags & CZ_A_ENTRY) && y->kind == CZ_SYM_FUNC) {
        if (s->m->entry && s->m->entry != y) SERR(s, pos, "a second entry function ('%.*s' is already one)", (int)s->m->entry->namelen, s->m->entry->name);
        else s->m->entry = y;
    }
}

static void check_attr_use(S *s, const attr_set *a, bool is_func, cz_pos pos, const char *what) {
    unsigned fn_only = CZ_A_EXPORT | CZ_A_ENTRY | CZ_A_PURE | CZ_A_MAY_TRAP | CZ_A_NOALLOC | CZ_A_NORETURN | CZ_A_BUILTIN;
    if (!is_func && (a->flags & fn_only))
        SERR(s, pos, "these attributes only apply to functions (%s)", what);
    if (is_func && (a->flags & CZ_A_READONLY)) SERR(s, pos, "'readonly' only applies to variables");
}

static cz_sym *declare(S *s, cz_sym *y) {
    map_put(s, &s->cur->syms, y->name, y->namelen, y);
    return y;
}

/* Declare a function (definition or not) at file scope or in a block.
 * Returns the symbol (existing one if it is a redeclaration). */
static cz_sym *declare_func(S *s, const cz_token *name, cz_type *t, specs *sp, const attr_set *a, cz_node *decl, bool defining) {
    cz_sym *y = map_get(&s->global->syms, name->text, name->len);
    if (y && y->kind != CZ_SYM_FUNC) {
        SERR(s, name->pos, "'%.*s' redeclared as a function", (int)name->len, name->text);
        return NULL;
    }
    if (y) {
        if (!types_compatible(y->type, t)) {
            SERR(s, name->pos, "conflicting types for '%.*s': '%s' and '%s'", (int)name->len, name->text, cz_ts(y->type), cz_ts(t));
            return NULL;
        }
        if (defining && y->defined) {
            SERR(s, name->pos, "redefinition of '%.*s'", (int)name->len, name->text);
            return NULL;
        }
        if (sp->module && (!y->module || y->modlen != sp->module->v.s.len || memcmp(y->module, sp->module->v.s.ptr, y->modlen)))
            SERR(s, name->pos, "'%.*s' was declared with a different 'extern \"module\"'", (int)name->len, name->text);
        if (!sp->module && y->module && defining) SERR(s, name->pos, "'%.*s' is a host import and cannot have a body", (int)name->len, name->text);
    } else {
        y = new_sym(s, CZ_SYM_FUNC, name, t);
        y->storage = sp->is_static ? CZ_ST_STATIC : CZ_ST_GLOBAL;
        if (sp->module) {
            y->module = sp->module->v.s.ptr;
            y->modlen = (uint32_t)sp->module->v.s.len;
        }
        y->is_extern = sp->is_extern;
        add_global(s, y);
        map_put(s, &s->global->syms, y->name, y->namelen, y);
    }
    if (sp->is_inline) y->is_inline = true;
    if (defining) {
        y->defined = true;
        y->decl = decl;
        y->type = t;
    }
    if (decl && !y->decl) y->decl = decl;
    apply_attrs(s, y, a, name->pos);
    return y;
}

static bool const_value_ok(const cz_type *t) {
    return (t->quals & CZ_Q_CONST) && !(t->quals & CZ_Q_VOLATILE) && (cz_is_integer(t) || t->kind == CZ_TY_FLOAT);
}

static void declare_object(S *s, cz_node *id, const cz_token *name, cz_type *t, specs *sp, const attr_set *a, cz_node *decl_attrs_owner) {
    (void)decl_attrs_owner;
    bool file = s->depth == 0;
    cz_node *init = id->kids[1];
    bool has_init = init->kind != CZ_N_NONE;
    cz_sym *y = NULL;
    if (sp->module) {
        SERR(s, name->pos, "extern \"module\" only applies to functions");
        return;
    }
    if (sp->is_inline) SERR(s, name->pos, "'inline' only applies to functions");
    if (t->kind == CZ_TY_VOID) {
        SERR(s, name->pos, "variable '%.*s' has type void", (int)name->len, name->text);
        return;
    }
    if (sp->is_extern && has_init) {
        SERR(s, name->pos, "an extern declaration cannot have an initializer");
        has_init = false;
    }

    bool linked = file || sp->is_extern;                /* the name lives at file scope */
    if (linked) {
        cz_sym *prev = map_get(&s->global->syms, name->text, name->len);
        if (prev && prev->kind != CZ_SYM_VAR) {
            SERR(s, name->pos, "'%.*s' redeclared as a variable", (int)name->len, name->text);
            return;
        }
        if (prev) {
            if (!types_compatible(prev->type, t)) {
                SERR(s, name->pos, "conflicting types for '%.*s': '%s' and '%s'", (int)name->len, name->text, cz_ts(prev->type), cz_ts(t));
                return;
            }
            if (!sp->is_extern && prev->defined) {
                SERR(s, name->pos, "redefinition of '%.*s'", (int)name->len, name->text);
                return;
            }
            y = prev;
            if (t->kind == CZ_TY_ARRAY && t->len >= 0 && y->type->len < 0) y->type = t;
        }
    } else if (map_get(&s->cur->syms, name->text, name->len)) {
        SERR(s, name->pos, "redeclaration of '%.*s'", (int)name->len, name->text);
        return;
    }
    if (!y) {
        y = new_sym(s, CZ_SYM_VAR, name, t);
        if (file) y->storage = sp->is_static ? CZ_ST_STATIC : CZ_ST_GLOBAL;
        else if (sp->is_extern) y->storage = CZ_ST_GLOBAL;
        else if (sp->is_static) y->storage = CZ_ST_STATIC_LOCAL;
        else y->storage = CZ_ST_LOCAL;
        y->is_extern = sp->is_extern;
        if (linked) {
            add_global(s, y);
            map_put(s, &s->global->syms, y->name, y->namelen, y);
        }
        if (!file) y->index = s->nlocals++;
    }
    if (!linked || s->cur != s->global) declare(s, y);
    id->sym = y;
    y->decl = id;
    apply_attrs(s, y, a, name->pos);

    bool is_static = file || sp->is_static || sp->is_extern;
    if (!sp->is_extern) y->defined = true;
    if (!has_init) {
        if (!sp->is_extern && !cz_is_complete(t)) {
            if (t->kind == CZ_TY_ARRAY && t->len < 0) SERR(s, name->pos, "the array '%.*s' needs a size or an initializer", (int)name->len, name->text);
            else SERR(s, name->pos, "variable '%.*s' has incomplete type '%s'", (int)name->len, name->text, cz_ts(t));
        }
        if ((a->flags & CZ_A_READONLY) && !sp->is_extern) SERR(s, name->pos, "a 'readonly' object needs an initializer");
        return;
    }
    cz_type *vt = t;
    bool saved = s->in_static;
    s->in_static = is_static;
    bool ok = initialize(s, &vt, &id->kids[1], is_static);
    s->in_static = saved;
    if (vt != t) { y->type = vt; id->type = vt; }
    if (!ok) return;
    if (!cz_is_complete(vt)) {
        SERR(s, name->pos, "variable '%.*s' has incomplete type '%s'", (int)name->len, name->text, cz_ts(vt));
        return;
    }
    cz_node *e = id->kids[1];
    if (const_value_ok(vt) && e->kind != CZ_N_INIT_LIST && (e->flags & CZ_NF_CONST)) {
        y->has_value = true;
        if (cz_is_integer(vt)) y->value = e->cv.i;
        else y->fvalue = e->cv.f;
    }
}

static void declaration(S *s, cz_node *d) {
    attr_set a = attributes(s, d->kids[0]);
    bool no_declarators = d->nkids == 2;
    s->pending_align = no_declarators ? a.align : 0;
    specs sp = specifiers(s, d->kids[1], no_declarators);
    s->pending_align = 0;
    if (no_declarators) {
        if (!sp.declares_tag && !IS_ERR(sp.type)) SWARN(s, d->pos, "this declaration declares nothing");
        else if (sp.tagnode && sp.tagnode->tok.kind != CZ_T_IDENT && !sp.tagnode->op && !IS_ERR(sp.type))
            SWARN(s, d->pos, "this declaration declares nothing");
        if (a.flags) SERR(s, d->pos, "these attributes need a function or variable to apply to");
        return;
    }
    for (uint32_t i = 2; i < d->nkids; i++) {
        cz_node *id = d->kids[i];
        cz_node *dn = id->kids[0];
        const cz_token *name = NULL;
        cz_node *params = NULL;
        cz_type *t = sp.type;
        if (!IS_ERR(t)) t = declarator(s, t, dn, false, &name, &params);
        dn->type = t;
        id->type = t;
        if (IS_ERR(t)) continue;
        if (!name) { SERR(s, id->pos, "a declaration needs a name"); continue; }
        if (sp.is_typedef) {
            if (id->kids[1]->kind != CZ_N_NONE) { SERR(s, name->pos, "a typedef cannot have an initializer"); continue; }
            if (map_get(&s->cur->syms, name->text, name->len)) { SERR(s, name->pos, "redeclaration of '%.*s'", (int)name->len, name->text); continue; }
            cz_sym *y = new_sym(s, CZ_SYM_TYPEDEF, name, t);
            y->defined = true;
            y->decl = id;
            id->sym = y;
            if ((t->kind == CZ_TY_STRUCT || t->kind == CZ_TY_UNION || t->kind == CZ_TY_ENUM) && !t->tag->name && !t->tag->hint) {
                t->tag->hint = name->text;
                t->tag->hintlen = name->len;
            }
            declare(s, y);
            continue;
        }
        if (t->kind == CZ_TY_FUNC) {
            if (id->kids[1]->kind != CZ_N_NONE) { SERR(s, name->pos, "a function cannot have an initializer"); continue; }
            check_attr_use(s, &a, true, name->pos, "");
            cz_sym *y = declare_func(s, name, t, &sp, &a, NULL, false);
            if (y) {
                id->sym = y;
                if (s->cur != s->global) map_put(s, &s->cur->syms, name->text, name->len, y);
            }
            continue;
        }
        check_attr_use(s, &a, false, name->pos, "a variable");
        declare_object(s, id, name, t, &sp, &a, d);
    }
}

/* ── Statements ──────────────────────────────────────────────────────────── */

static void statement(S *s, cz_node *n);

static label_ent *find_label(S *s, const cz_token *t) {
    for (size_t i = 0; i < s->nlabels; i++)
        if (s->labels[i].len == t->len && memcmp(s->labels[i].name, t->text, t->len) == 0) return &s->labels[i];
    return NULL;
}

static label_ent *add_label(S *s, const cz_token *t) {
    s->labels = grow_arr(s, s->labels, s->nlabels, &s->caplabels, sizeof *s->labels);
    label_ent *l = &s->labels[s->nlabels++];
    *l = (label_ent){ t->text, t->len, t->pos, false, false };
    return l;
}

static void block_items(S *s, cz_node *b) {
    for (uint32_t i = 0; i < b->nkids; i++) {
        cz_node *it = b->kids[i];
        if (it->kind == CZ_N_DECL) declaration(s, it);
        else statement(s, it);
    }
}

static void compound(S *s, cz_node *b) {
    scope_push(s);
    s->depth++;
    block_items(s, b);
    s->depth--;
    scope_pop(s);
}

static int cmp_case(const void *a, const void *b) {
    const case_ent *x = a, *y = b;
    if (x->v != y->v) return x->v < y->v ? -1 : 1;
    return (x->pos.line > y->pos.line) - (x->pos.line < y->pos.line);
}

static void switch_end(S *s, swctx *sw) {
    if (sw->n < 2) return;
    case_ent *c = cz_alloc(&s->c->arena, sw->n * sizeof *c);
    memcpy(c, sw->cases, sw->n * sizeof *c);
    qsort(c, sw->n, sizeof *c, cmp_case);
    for (size_t i = 1; i < sw->n; i++)
        if (c[i].v == c[i - 1].v) SERR(s, c[i].pos, "duplicate case value %lld", (long long)c[i].v);
}

static void statement(S *s, cz_node *n) {
    switch (n->kind) {
    case CZ_N_EMPTY: case CZ_N_ERROR: case CZ_N_NONE: break;
    case CZ_N_BLOCK: compound(s, n); break;
    case CZ_N_IF:
        sx_cond(s, &n->kids[0]);
        statement(s, n->kids[1]);
        if (n->kids[2]->kind != CZ_N_NONE) statement(s, n->kids[2]);
        break;
    case CZ_N_WHILE:
        sx_cond(s, &n->kids[0]);
        s->loops++; s->breakables++;
        statement(s, n->kids[1]);
        s->loops--; s->breakables--;
        break;
    case CZ_N_DO:
        s->loops++; s->breakables++;
        statement(s, n->kids[0]);
        s->loops--; s->breakables--;
        sx_cond(s, &n->kids[1]);
        break;
    case CZ_N_FOR: {
        scope_push(s);
        s->depth++;
        cz_node *init = n->kids[0];
        if (init->kind == CZ_N_DECL) declaration(s, init);
        else if (init->kind != CZ_N_NONE) sx_expr(s, &n->kids[0]);
        if (n->kids[1]->kind != CZ_N_NONE) sx_cond(s, &n->kids[1]);
        if (n->kids[2]->kind != CZ_N_NONE) sx_expr(s, &n->kids[2]);
        s->loops++; s->breakables++;
        statement(s, n->kids[3]);
        s->loops--; s->breakables--;
        s->depth--;
        scope_pop(s);
        break;
    }
    case CZ_N_SWITCH: {
        cz_type *t = sx_rvalue(s, &n->kids[0]);
        swctx sw = { .up = s->sw, .type = &cz_t_i32 };
        if (!IS_ERR(t)) {
            if (!cz_is_integer(t)) SERR(s, n->kids[0]->pos, "a switch needs an integer, not '%s'", cz_ts(t));
            else {
                sw.type = sx_promote(t);
                if (!cz_same(n->kids[0]->type, sw.type)) n->kids[0] = sx_conv(s, n->kids[0], sw.type);
            }
        }
        s->sw = &sw;
        s->breakables++;
        statement(s, n->kids[1]);
        s->breakables--;
        s->sw = sw.up;
        switch_end(s, &sw);
        break;
    }
    case CZ_N_CASE: {
        int64_t v = 0;
        if (!s->sw) {
            SERR(s, n->pos, "'case' outside a switch");
            sx_expr(s, &n->kids[0]);
        } else if (sx_const_int(s, &n->kids[0], &v, "a case value")) {
            cz_node *e = n->kids[0];
            cz_i128 val = cz_signed(e->type) ? (cz_i128)e->cv.i : (cz_i128)e->cv.u;
            bool sg = cz_signed(s->sw->type);
            unsigned bits = cz_bits(s->sw->type);
            cz_i128 lo = sg ? -((cz_i128)1 << (bits - 1)) : 0, hi = sg ? ((cz_i128)1 << (bits - 1)) - 1 : ((cz_i128)1 << bits) - 1;
            if (val < lo || val > hi) SWARN(s, e->pos, "the case value %lld does not fit '%s'", (long long)v, cz_ts(s->sw->type));
            else {
                swctx *sw = s->sw;
                sw->cases = grow_arr(s, sw->cases, sw->n, &sw->cap, sizeof *sw->cases);
                sw->cases[sw->n++] = (case_ent){ sx_norm(sw->type, (uint64_t)v), n->pos };
            }
        }
        statement(s, n->kids[1]);
        break;
    }
    case CZ_N_DEFAULT:
        if (!s->sw) SERR(s, n->pos, "'default' outside a switch");
        else if (s->sw->has_default) SERR(s, n->pos, "a second 'default' in one switch");
        else s->sw->has_default = true;
        statement(s, n->kids[0]);
        break;
    case CZ_N_LABEL: {
        label_ent *l = find_label(s, &n->tok);
        if (l && l->defined) SERR(s, n->tok.pos, "label '%.*s' defined twice", (int)n->tok.len, n->tok.text);
        else {
            if (!l) l = add_label(s, &n->tok);
            l->defined = true;
            l->pos = n->tok.pos;
        }
        statement(s, n->kids[0]);
        break;
    }
    case CZ_N_GOTO: {
        label_ent *l = find_label(s, &n->tok);
        if (!l) l = add_label(s, &n->tok);
        l->used = true;
        break;
    }
    case CZ_N_BREAK:
        if (!s->breakables) SERR(s, n->pos, "'break' outside a loop or switch");
        break;
    case CZ_N_CONTINUE:
        if (!s->loops) SERR(s, n->pos, "'continue' outside a loop");
        break;
    case CZ_N_RETURN: {
        cz_node *e = n->kids[0];
        if (e->kind == CZ_N_NONE) {
            if (s->ret->kind != CZ_TY_VOID) SERR(s, n->pos, "this function must return a value of type '%s'", cz_ts(s->ret));
        } else if (s->ret->kind == CZ_TY_VOID) {
            cz_type *t = sx_rvalue(s, &n->kids[0]);
            if (!IS_ERR(t)) SERR(s, n->pos, "a void function cannot return a value");
        } else {
            sx_rvalue(s, &n->kids[0]);
            sx_convert(s, &n->kids[0], s->ret, "returning");
        }
        break;
    }
    case CZ_N_STATIC_ASSERT: static_assert_node(s, n); break;
    case CZ_N_DECL: declaration(s, n); break;
    default:
        sx_expr(s, &n);
        break;
    }
}

/* Can control run off the end of this statement? (for "missing return") */
static bool has_break(const cz_node *n, int depth) {
    if (n->kind == CZ_N_BREAK) return depth == 0;
    bool inner = n->kind == CZ_N_WHILE || n->kind == CZ_N_DO || n->kind == CZ_N_FOR || n->kind == CZ_N_SWITCH;
    if (n->kind == CZ_N_NAME || n->kind >= CZ_N_BINARY) return false;
    for (uint32_t i = 0; i < n->nkids; i++)
        if (has_break(n->kids[i], depth + (inner ? 1 : 0))) return true;
    return false;
}

static bool is_true(const cz_node *c) {
    return c->kind != CZ_N_NONE && (c->flags & CZ_NF_CONST) && (c->type->kind == CZ_TY_FLOAT ? c->cv.f != 0 : c->cv.i != 0);
}

static bool completes(const cz_node *n) {
    switch (n->kind) {
    case CZ_N_RETURN: case CZ_N_GOTO: case CZ_N_BREAK: case CZ_N_CONTINUE: return false;
    case CZ_N_BLOCK: {
        bool cur = true;
        for (uint32_t i = 0; i < n->nkids; i++) {
            const cz_node *k = n->kids[i];
            if (k->kind == CZ_N_LABEL || k->kind == CZ_N_CASE || k->kind == CZ_N_DEFAULT) cur = true;
            if (cur) cur = completes(k);
        }
        return cur;
    }
    case CZ_N_IF: return n->kids[2]->kind == CZ_N_NONE || completes(n->kids[1]) || completes(n->kids[2]);
    case CZ_N_WHILE: return !is_true(n->kids[0]) || has_break(n->kids[1], 0);
    case CZ_N_DO: return !is_true(n->kids[1]) || has_break(n->kids[0], 0);
    case CZ_N_FOR: return (n->kids[1]->kind != CZ_N_NONE && !is_true(n->kids[1])) || has_break(n->kids[3], 0);
    case CZ_N_SWITCH: {
        bool def = false;
        for (uint32_t i = 0; i < n->kids[1]->nkids; i++)
            if (n->kids[1]->kids[i]->kind == CZ_N_DEFAULT) def = true;
        return !def || has_break(n->kids[1], 0) || completes(n->kids[1]);
    }
    case CZ_N_CASE: return completes(n->kids[1]);
    case CZ_N_DEFAULT: case CZ_N_LABEL: return completes(n->kids[0]);
    case CZ_N_CALL: {
        const cz_node *f = n->kids[0];
        if (f->kind == CZ_N_CONV && f->kids[0]->kind == CZ_N_NAME && f->kids[0]->sym && (f->kids[0]->sym->attrs & CZ_A_NORETURN)) return false;
        return true;
    }
    default: return true;
    }
}

/* ── Functions ───────────────────────────────────────────────────────────── */

static void function_body(S *s, cz_node *f) {
    cz_sym *y = f->sym;
    if (!y) return;
    cz_node *dn = f->kids[2];
    cz_node *fnode = dn->nkids ? dn->kids[0] : NULL;
    cz_type *ft = y->type;
    s->fn = y;
    s->ret = ft->base;
    s->nlocals = 0;
    s->nlabels = 0;
    s->loops = s->breakables = 0;
    s->sw = NULL;
    scope_push(s);
    s->depth = 1;
    if (fnode && fnode->kind == CZ_N_FUNCTION) {
        for (uint32_t i = 0; i < fnode->nkids && i < ft->nparams; i++) {
            cz_node *p = fnode->kids[i];
            cz_node *pd = p->kids[2];
            const cz_token *nm = pd->kind == CZ_N_DECLARATOR && pd->tok.kind == CZ_T_IDENT ? &pd->tok : NULL;
            cz_type *pt = ft->params[i];
            if (IS_ERR(pt)) continue;
            if (!nm) { SERR(s, p->pos, "parameter %u of '%.*s' needs a name in a definition", i + 1, (int)y->namelen, y->name); continue; }
            if (!cz_is_complete(pt)) { SERR(s, nm->pos, "parameter '%.*s' has incomplete type '%s'", (int)nm->len, nm->text, cz_ts(pt)); continue; }
            if (map_get(&s->cur->syms, nm->text, nm->len)) { SERR(s, nm->pos, "duplicate parameter '%.*s'", (int)nm->len, nm->text); continue; }
            cz_sym *ps = new_sym(s, CZ_SYM_VAR, nm, pt);
            ps->storage = CZ_ST_PARAM;
            ps->defined = true;
            ps->index = i;
            ps->decl = p;
            pd->sym = ps;
            pd->type = pt;
            declare(s, ps);
        }
    }
    if (!IS_ERR(s->ret) && s->ret->kind != CZ_TY_VOID && !cz_is_complete(s->ret))
        SERR(s, y->pos, "'%.*s' returns the incomplete type '%s'", (int)y->namelen, y->name, cz_ts(s->ret));
    cz_node *body = f->kids[3];
    block_items(s, body);
    for (size_t i = 0; i < s->nlabels; i++) {
        label_ent *l = &s->labels[i];
        if (!l->defined) SERR(s, l->pos, "label '%.*s' is used but not defined", (int)l->len, l->name);
    }
    if (!IS_ERR(s->ret) && s->ret->kind != CZ_TY_VOID && completes(body) && !s->c->errors)
        SWARN(s, f->kids[2]->tok.kind == CZ_T_IDENT ? f->kids[2]->tok.pos : f->pos, "control reaches the end of '%.*s', which returns '%s'",
              (int)y->namelen, y->name, cz_ts(s->ret));
    s->depth = 0;
    scope_pop(s);
    s->fn = NULL;
}

/* ── The unit ────────────────────────────────────────────────────────────── */

typedef struct fnent { cz_node *n; scope *sc; cz_pos at; } fnent;        /* sc: where to check the body (an instance of a generic), or NULL */
typedef struct fnlist { fnent *v; size_t n, cap; } fnlist;

/* ── Generics ────────────────────────────────────────────────────────────── */

static cz_node *clone_node(S *s, const cz_node *n) {
    if (n->kind == CZ_N_NONE) return (cz_node *)n;
    cz_node *c = cz_alloc(&s->c->arena, sizeof *c);
    *c = *n;
    if (n->nkids) {
        c->kids = cz_alloc(&s->c->arena, n->nkids * sizeof *c->kids);
        for (uint32_t i = 0; i < n->nkids; i++) c->kids[i] = clone_node(s, n->kids[i]);
    }
    return c;
}

static const cz_node *generic_item(const cz_sym *g) { return g->decl->kids[g->decl->nkids - 1]; }
static bool generic_is_func(const cz_sym *g) { return generic_item(g)->kind == CZ_N_FUNC; }
static const cz_node *generic_struct(const cz_sym *g) { return generic_item(g)->kids[1]->kids[0]; }

/* "max<int32, string>": the name an instance has (in messages, and in the symbol table). */
static const char *inst_name(S *s, const cz_sym *g, const char *base, uint32_t baselen, cz_type **targs, uint32_t n, uint32_t *len) {
    (void)g;
    size_t cap = baselen + 4;
    char *parts[CZ_MAX_TPARAMS];
    for (uint32_t i = 0; i < n; i++) {
        char t[4096];
        cz_type_str(targs[i], t, sizeof t);
        size_t l = strlen(t);
        if (l >= sizeof t - 1) { cz_error(s->c, (cz_pos){ 0 }, "a type argument is too long to name an instance"); l = sizeof t - 2; }
        parts[i] = cz_alloc(&s->c->arena, l + 1);
        memcpy(parts[i], t, l + 1);
        cap += l + 2;
    }
    char *r = cz_alloc(&s->c->arena, cap);
    size_t k = 0;
    memcpy(r, base, baselen);
    k = baselen;
    r[k++] = '<';
    for (uint32_t i = 0; i < n; i++) {
        if (i) { r[k++] = ','; r[k++] = ' '; }
        size_t l = strlen(parts[i]);
        memcpy(r + k, parts[i], l);
        k += l;
    }
    r[k++] = '>';
    r[k] = 0;
    *len = (uint32_t)k;
    return r;
}

/* The scope an instance is checked in: the type parameters are typedefs of the type arguments. */
static scope *inst_scope(S *s, const cz_sym *g, cz_type **targs, uint32_t n) {
    scope *sc = cz_alloc(&s->c->arena, sizeof *sc);
    memset(sc, 0, sizeof *sc);
    sc->up = s->global;
    for (uint32_t i = 0; i < n; i++) {
        const cz_token *tp = &g->decl->kids[i]->tok;
        cz_sym *y = new_sym(s, CZ_SYM_TYPEDEF, tp, targs[i]);
        y->defined = true;
        map_put(s, &sc->syms, tp->text, tp->len, y);
    }
    return sc;
}

typedef struct saved { scope *cur; int depth; unsigned align; cz_sym *fn; bool in_static; } saved;
static saved enter_inst(S *s, scope *sc) {
    saved v = { s->cur, s->depth, s->pending_align, s->fn, s->in_static };
    s->cur = sc;
    s->depth = 0;
    s->pending_align = 0;
    s->in_static = false;
    return v;
}
static void leave_inst(S *s, saved v) {
    s->cur = v.cur;
    s->depth = v.depth;
    s->pending_align = v.align;
    s->fn = v.fn;
    s->in_static = v.in_static;
}

static bool inst_limit(S *s, cz_pos pos, const char *name) {
    if (++s->ninst > 2000) {
        SERR(s, pos, "too many instances of generics (more than 2000) while making '%.60s%s': a generic that instantiates itself with ever larger types?", name, strlen(name) > 60 ? "..." : "");
        return false;
    }
    return true;
}

static void func_item(S *s, cz_node *it, scope *sc);

cz_sym *sx_inst_func(S *s, cz_sym *g, cz_type **targs, uint32_t n, cz_pos pos) {
    const cz_node *tpl = generic_item(g);
    uint32_t len;
    const char *name = inst_name(s, g, g->name, g->namelen, targs, n, &len);
    cz_sym *have = map_get(&s->global->syms, name, len);
    if (have) return have;
    if (!inst_limit(s, pos, name)) return NULL;
    cz_node *it = clone_node(s, tpl);
    cz_token *id = &it->kids[2]->tok;
    id->text = name;
    id->len = len;
    scope *sc = inst_scope(s, g, targs, n);
    saved v = enter_inst(s, sc);
    size_t before = s->fns->n;
    func_item(s, it, sc);
    if (s->fns->n > before) s->fns->v[before].at = pos;       /* where the instance was asked for, for messages */
    leave_inst(s, v);
    return map_get(&s->global->syms, name, len);
}

static cz_type *inst_struct(S *s, cz_node *k) {
    cz_sym *g = NULL;
    char key[200];
    snprintf(key, sizeof key, "%s %.*s", k->op == CZ_K_STRUCT ? "struct" : "union", (int)k->tok.len, k->tok.text);
    g = map_get(&s->global->syms, key, (uint32_t)strlen(key));
    if (!g || g->kind != CZ_SYM_GENERIC) {
        SERR(s, k->pos, "'%.*s' is not a generic %s", (int)k->tok.len, k->tok.text, k->op == CZ_K_STRUCT ? "struct" : "union");
        return &cz_t_err;
    }
    uint32_t np = g->decl->op;
    if (k->nkids != np) {
        SERR(s, k->pos, "'%.*s' takes %u type argument%s, not %u", (int)k->tok.len, k->tok.text, np, np == 1 ? "" : "s", k->nkids);
        return &cz_t_err;
    }
    cz_type *targs[CZ_MAX_TPARAMS];
    for (uint32_t i = 0; i < np; i++) {
        targs[i] = sx_type_name(s, k->kids[i]);
        if (IS_ERR(targs[i])) return &cz_t_err;
        if (targs[i]->kind == CZ_TY_VOID || targs[i]->kind == CZ_TY_FUNC) {
            SERR(s, k->kids[i]->pos, "'%s' cannot be a type argument", cz_ts(targs[i]));
            return &cz_t_err;
        }
    }
    uint32_t len;
    const char *name = inst_name(s, g, k->tok.text, k->tok.len, targs, np, &len);
    cz_type *have = map_get(&s->global->tags, name, len);
    if (have) return have;
    if (!inst_limit(s, k->pos, name)) return &cz_t_err;
    const cz_node *tpl = generic_struct(g);
    cz_node *fwd = clone_node(s, tpl), *full = clone_node(s, tpl);
    fwd->tok.text = full->tok.text = name;
    fwd->tok.len = full->tok.len = len;
    fwd->nkids = 0;
    fwd->kids = NULL;
    fwd->op = 0;
    scope *sc = inst_scope(s, g, targs, np);
    saved v = enter_inst(s, sc);
    cz_type *t = struct_spec(s, fwd, true);              /* the incomplete type first: its members may refer to it */
    if (!IS_ERR(t)) {
        map_put(s, &s->global->tags, name, len, t);
        t->tag->generic = g;
        t->tag->gargs = cz_alloc(&s->c->arena, np * sizeof *t->tag->gargs);
        memcpy(t->tag->gargs, targs, np * sizeof *targs);
        t = struct_spec(s, full, false);
    }
    leave_inst(s, v);
    return t;
}

static cz_type *inst_struct_fwd(S *s, cz_node *k) { return inst_struct(s, k); }

cz_sym *sx_generic_func(S *s, const cz_node *callee) {
    if (callee->kind != CZ_N_NAME) return NULL;
    cz_sym *y = sx_lookup(s, callee->tok.text, callee->tok.len);
    return y && y->kind == CZ_SYM_GENERIC && generic_is_func(y) ? y : NULL;
}

/* Deduce the type parameters of g from the (already checked) arguments. Only parameters written as T, T *, T **,
 * const T * and T[] take part; the others are checked normally once the instance exists. */
bool sx_infer(S *s, cz_sym *g, cz_node **args, uint32_t nargs, cz_type **out, cz_pos pos) {
    uint32_t np = g->decl->op;
    bool have[CZ_MAX_TPARAMS] = { false }, strong[CZ_MAX_TPARAMS] = { false };
    const cz_node *fnode = generic_item(g)->kids[2]->nkids ? generic_item(g)->kids[2]->kids[0] : NULL;
    for (int pass = 0; pass < 2; pass++)            /* pass 0: from instances of generic structs (exact); pass 1: from T, T * ... */
    for (uint32_t i = 0; fnode && fnode->kind == CZ_N_FUNCTION && i < fnode->nkids && i < nargs; i++) {
        const cz_node *p = fnode->kids[i];
        const cz_node *specs_n = p->kids[1], *dcl = p->kids[2];
        int which = -1;
        const cz_node *inst = NULL;
        for (uint32_t k = 0; k < specs_n->nkids; k++) {
            const cz_node *sk = specs_n->kids[k];
            if (sk->kind == CZ_N_INSTANCE) inst = sk;
            if (sk->kind != CZ_N_TYPENAME) continue;
            for (uint32_t j = 0; j < np; j++) {
                const cz_token *tp = &g->decl->kids[j]->tok;
                if (tp->len == sk->tok.len && memcmp(tp->text, sk->tok.text, tp->len) == 0) which = (int)j;
            }
        }
        if (pass == 0) {
            if (!inst) continue;
            unsigned d0 = 0;
            if (dcl->kind == CZ_N_DECLARATOR) for (uint32_t k = 0; k < dcl->nkids; k++) if (dcl->kids[k]->kind == CZ_N_PTR) d0++;
            cz_type *at0 = args[i]->type;
            for (unsigned d = 0; d < d0 && at0; d++) at0 = at0->kind == CZ_TY_PTR ? at0->base : NULL;
            if (!at0 || at0->kind != CZ_TY_STRUCT || !at0->tag->generic) continue;
            const cz_sym *g2 = at0->tag->generic;
            if (g2->namelen != inst->tok.len || memcmp(g2->name, inst->tok.text, inst->tok.len) != 0) continue;
            for (uint32_t a = 0; a < inst->nkids; a++) {                  /* struct list[T]: the a-th argument is exactly T */
                const cz_node *tn = inst->kids[a];
                if (tn->nkids != 2 || tn->kids[0]->nkids != 1 || tn->kids[0]->kids[0]->kind != CZ_N_TYPENAME || tn->kids[1]->nkids) continue;
                for (uint32_t j = 0; j < np; j++) {
                    const cz_token *tp = &g->decl->kids[j]->tok;
                    const cz_token *u = &tn->kids[0]->kids[0]->tok;
                    if (tp->len == u->len && memcmp(tp->text, u->text, u->len) == 0 && a < (uint32_t)((cz_node *)g2->decl)->op) {
                        out[j] = at0->tag->gargs[a];
                        have[j] = strong[j] = true;
                    }
                }
            }
            continue;
        }
        if (which < 0) continue;
        if (strong[which]) continue;
        unsigned depth = 0;
        bool simple = true;
        if (dcl->kind == CZ_N_DECLARATOR)
            for (uint32_t k = 0; k < dcl->nkids; k++) {
                if (dcl->kids[k]->kind == CZ_N_PTR) depth++;
                else if (dcl->kids[k]->kind == CZ_N_ARRAY) depth++;
                else simple = false;
            }
        cz_type *at = args[i]->type;
        if (!simple || !at || IS_ERR(at)) continue;
        for (unsigned d = 0; d < depth && at; d++) at = at->kind == CZ_TY_PTR ? at->base : NULL;
        if (!at || IS_ERR(at)) continue;
        at = cz_unqualified(s->c, at);
        if (at->kind == CZ_TY_NULL || at->kind == CZ_TY_VOID) continue;
        if (have[which] && !cz_same_q(out[which], at)) {
            SERR(s, args[i]->pos, "conflicting types for '%.*s': '%s' and '%s'; write %.*s[Type](...) to choose", (int)g->decl->kids[which]->tok.len,
                 g->decl->kids[which]->tok.text, cz_ts(out[which]), cz_ts(at), (int)g->namelen, g->name);
            return false;
        }
        out[which] = at;
        have[which] = true;
    }
    for (uint32_t j = 0; j < np; j++)
        if (!have[j]) {
            SERR(s, pos, "cannot deduce the type parameter '%.*s' of '%.*s'; write %.*s[Type](...)", (int)g->decl->kids[j]->tok.len,
                 g->decl->kids[j]->tok.text, (int)g->namelen, g->name, (int)g->namelen, g->name);
            return false;
        }
    return true;
}

static void generic_decl(S *s, cz_node *it) {
    uint32_t np = it->op;
    const cz_node *item = it->kids[it->nkids - 1];
    if (it->nkids != np + 1 || np == 0 || item->kind == CZ_N_ERROR) return;
    if (np > CZ_MAX_TPARAMS) { SERR(s, it->pos, "a generic can have at most %d type parameters", CZ_MAX_TPARAMS); return; }
    for (uint32_t i = 0; i < np; i++)
        for (uint32_t j = 0; j < i; j++)
            if (it->kids[i]->tok.len == it->kids[j]->tok.len && memcmp(it->kids[i]->tok.text, it->kids[j]->tok.text, it->kids[i]->tok.len) == 0)
                SERR(s, it->kids[i]->pos, "duplicate type parameter '%.*s'", (int)it->kids[i]->tok.len, it->kids[i]->tok.text);
    cz_token name;
    char key[200];
    if (item->kind == CZ_N_FUNC) {
        const cz_node *dn = item->kids[2];
        if (dn->tok.kind != CZ_T_IDENT || !dn->nkids || dn->kids[0]->kind != CZ_N_FUNCTION) { SERR(s, item->pos, "this is not a function definition"); return; }
        if (item->kids[0]->nkids) { SERR(s, item->kids[0]->pos, "attributes on a generic function are not supported"); return; }
        name = dn->tok;
        snprintf(key, sizeof key, "%.*s", (int)(name.len < 190 ? name.len : 190), name.text);
    } else if (item->kind == CZ_N_DECL && item->nkids == 2 && item->kids[1]->nkids == 1 &&
               (item->kids[1]->kids[0]->kind == CZ_N_STRUCT || item->kids[1]->kids[0]->kind == CZ_N_UNION) &&
               item->kids[1]->kids[0]->tok.kind == CZ_T_IDENT && item->kids[1]->kids[0]->op) {
        const cz_node *st = item->kids[1]->kids[0];
        name = st->tok;
        snprintf(key, sizeof key, "%s %.*s", st->kind == CZ_N_STRUCT ? "struct" : "union", (int)(name.len < 180 ? name.len : 180), name.text);
    } else {
        SERR(s, item->pos, "'generic' must be followed by a function definition or by a struct or union with a name and a body");
        return;
    }
    if (map_get(&s->global->syms, key, (uint32_t)strlen(key))) { SERR(s, name.pos, "'%s' is already declared", key); return; }
    cz_sym *y = new_sym(s, CZ_SYM_GENERIC, &name, &cz_t_err);
    y->decl = it;
    y->defined = true;
    char *k2 = cz_alloc(&s->c->arena, strlen(key) + 1);
    strcpy(k2, key);
    map_put(s, &s->global->syms, k2, (uint32_t)strlen(k2), y);
}

static void pragma_check(S *s, cz_node *n) {
    cz_module *m = s->m;
    m->pragmas = grow_arr(s, m->pragmas, m->npragmas, &s->cap_pragmas, sizeof *m->pragmas);
    m->pragmas[m->npragmas++] = n;
    const char *p = n->tok.v.s.ptr;
    size_t len = n->tok.v.s.len;
    if (len >= 3 && memcmp(p, "cvm", 3) == 0 && (len == 3 || p[3] == ' ')) {
        static const char *const known[] = { "profile", "memory", "stack", "flags" };
        const char *w = p + 3;
        while (w < p + len && *w == ' ') w++;
        size_t wl = 0;
        while (w + wl < p + len && w[wl] != ' ') wl++;
        bool ok = false;
        for (size_t i = 0; i < sizeof known / sizeof *known; i++)
            if (wl == strlen(known[i]) && memcmp(w, known[i], wl) == 0) ok = true;
        if (!ok) SERR(s, n->pos, "unknown module setting 'cvm %.*s' (profile, memory, stack or flags)", (int)wl, w);
    }
}

static void func_item(S *s, cz_node *it, scope *sc) {
    fnlist *fns = s->fns;
    attr_set a = attributes(s, it->kids[0]);
    specs sp = specifiers(s, it->kids[1], false);
    cz_node *dn = it->kids[2];
    const cz_token *name = NULL;
    cz_type *t = sp.type;
    if (!IS_ERR(t)) t = declarator(s, t, dn, false, &name, NULL);
    dn->type = t;
    if (IS_ERR(t)) return;
    if (t->kind != CZ_TY_FUNC || !name) { SERR(s, it->pos, "this is not a function definition"); return; }
    if (sp.is_typedef || sp.module) { SERR(s, name->pos, "a function definition cannot be a typedef or a host import"); return; }
    check_attr_use(s, &a, true, name->pos, "");
    cz_sym *y = declare_func(s, name, t, &sp, &a, it, true);
    it->sym = y;
    dn->sym = y;
    it->type = t;
    if (y) {
        fns->v = grow_arr(s, fns->v, fns->n, &fns->cap, sizeof *fns->v);
        fns->v[fns->n++] = (fnent){ it, sc, it->pos };
    }
}

static void unit_items(S *s, cz_node *u) {
    for (uint32_t i = 0; i < u->nkids; i++) {
        cz_node *it = u->kids[i];
        switch (it->kind) {
        case CZ_N_IMPORT:
            if (it->kids[0]->kind == CZ_N_UNIT) unit_items(s, it->kids[0]);
            break;
        case CZ_N_PRAGMA: pragma_check(s, it); break;
        case CZ_N_STATIC_ASSERT: static_assert_node(s, it); break;
        case CZ_N_DECL: declaration(s, it); break;
        case CZ_N_FUNC: func_item(s, it, NULL); break;
        case CZ_N_GENERIC: generic_decl(s, it); break;
        default: break;
        }
    }
}

bool cz_check(cz_ctx *c, cz_node *unit, cz_module *m) {
    memset(m, 0, sizeof *m);
    if (c->errors) return false;
    S s;
    memset(&s, 0, sizeof s);
    s.c = c;
    s.m = m;
    scope_push(&s);
    s.global = s.cur;
    for (int i = 0; i < CZ_NVEC; i++) {         /* the vector types: predeclared type names */
        const char *nm = cz_vec_name(&cz_t_vec[i]);
        cz_token vt = { .kind = CZ_T_IDENT, .text = nm, .len = (uint32_t)strlen(nm) };
        cz_sym *y = new_sym(&s, CZ_SYM_TYPEDEF, &vt, &cz_t_vec[i]);
        y->defined = true;
        map_put(&s, &s.global->syms, nm, vt.len, y);
    }
    fnlist fns = { 0 };
    s.fns = &fns;
    unit_items(&s, unit);
    for (size_t i = 0; i < fns.n && !c->stop; i++) {        /* instances of generics are added while the bodies are checked */
        s.cur = fns.v[i].sc ? fns.v[i].sc : s.global;
        s.depth = 0;
        unsigned errs = c->errors;
        function_body(&s, fns.v[i].n);
        if (fns.v[i].sc && c->errors > errs && fns.v[i].n->sym)
            SERR(&s, fns.v[i].at, "...while making '%.*s' here", (int)fns.v[i].n->sym->namelen > 80 ? 80 : (int)fns.v[i].n->sym->namelen, fns.v[i].n->sym->name);
    }
    return c->errors == 0;
}
