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

/* Cz semantic analysis: what sema_expr.c and sema_decl.c share. */
#ifndef CZ_SEMA_INT_H
#define CZ_SEMA_INT_H

#include <stdlib.h>
#include <string.h>

#include "sema.h"

__extension__ typedef __int128 cz_i128;

/* ── Scopes ──────────────────────────────────────────────────────────────── */

typedef struct mentry { const char *name; uint32_t len, hash; void *val; } mentry;
typedef struct map { mentry *e; uint32_t n, cap; } map;

typedef struct scope {
    struct scope *up;
    map syms;               /* ordinary identifiers: cz_sym * */
    map tags;               /* struct, union and enum tags: cz_type * (the first type made for the tag) */
} scope;

typedef struct case_ent { int64_t v; cz_pos pos; } case_ent;

typedef struct swctx {
    struct swctx *up;
    cz_type *type;          /* the promoted type of the controlled expression */
    case_ent *cases;
    size_t n, cap;
    bool has_default;
} swctx;

typedef struct label_ent {
    const char *name;
    uint32_t len;
    cz_pos pos;             /* the definition, or the first goto */
    bool defined, used;
} label_ent;

typedef struct S {
    cz_ctx *c;
    cz_module *m;
    scope *cur, *global;
    int depth;              /* function nesting of scopes: 0 at file scope */
    cz_sym *fn;             /* the function being checked, or NULL */
    cz_type *ret;
    uint32_t nlocals;
    label_ent *labels;
    size_t nlabels, caplabels;
    swctx *sw;
    int loops, breakables;
    size_t cap_globals, cap_tags, cap_pragmas;
    unsigned pending_align; /* [[align(n)]] of the declaration being processed */
    bool in_static;         /* checking an initializer of static storage: it must be constant */
    struct fnlist *fns;     /* the function bodies still to check (instances of generics are added while checking) */
    unsigned ninst;         /* instances of generics made so far */
} S;

#define SERR(s, p, ...) cz_error((s)->c, (p), __VA_ARGS__)
#define SWARN(s, p, ...) cz_warning((s)->c, (p), __VA_ARGS__)

const char *cz_ts(const cz_type *t);    /* a spelling for messages (one of four rotating buffers) */

/* ── sema_expr.c ─────────────────────────────────────────────────────────── */

cz_type *sx_expr(S *s, cz_node **slot);         /* the type of an expression, with no decay; cz_t_err after an error */
cz_type *sx_rvalue(S *s, cz_node **slot);       /* the same, then arrays and functions decay to pointers */
/* Convert to a type as assignment does; what: "assigning", "passing argument 2", ... */
bool sx_convert(S *s, cz_node **slot, cz_type *to, const char *what);
bool sx_cond(S *s, cz_node **slot);             /* a scalar expression, for if, while, &&, ?: */
bool sx_const_int(S *s, cz_node **slot, int64_t *v, const char *what);
bool sx_static_ok(const cz_node *n);            /* an initializer element that the linker can place */
cz_node *sx_conv(S *s, cz_node *n, cz_type *to);    /* wrap n in a CONV, folding a constant */
int64_t sx_norm(const cz_type *t, uint64_t v);  /* v as a value of integer type t */
void sx_mark_addr(cz_node *n);
cz_type *sx_promote(cz_type *t);

/* ── sema_decl.c ─────────────────────────────────────────────────────────── */

cz_sym *sx_lookup(S *s, const char *name, uint32_t len);
cz_type *sx_type_name(S *s, cz_node *tn);       /* a TYPE_NAME node */
cz_type *sx_compound_lit(S *s, cz_node *n);

/* Generics (08-language.md 8.8) */
#define CZ_MAX_TPARAMS 8
cz_sym *sx_generic_func(S *s, const cz_node *callee);          /* the generic function a NAME refers to, or NULL */
cz_sym *sx_inst_func(S *s, cz_sym *g, cz_type **targs, uint32_t n, cz_pos pos);
bool sx_infer(S *s, cz_sym *g, cz_node **args, uint32_t nargs, cz_type **out, cz_pos pos);
void sx_static_assert(S *s, cz_node *n);

#endif
