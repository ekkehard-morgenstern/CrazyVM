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

/* Cz semantic analysis (08-language.md §10, milestone 3): scopes, types,
 * conversions, constant folding and layout.
 *
 *   cz_module m;
 *   if (cz_check(&c, unit, &m)) ...      // no errors: the tree is typed
 *   cz_dump_module(&c, &m, stdout);      // czc --dump-types
 *
 * cz_check walks the UNIT that cz_parse_file returned (imports included) and
 * fills in, for every node: type, and for NAME and declarators sym; for
 * constant expressions flags & CZ_NF_CONST with the value in cv. Implicit
 * conversions become CONV nodes, so code generation never has to work out
 * the usual arithmetic conversions again. Array and function names that
 * decay to pointers get a CONV too. See "Typed tree" in 08-language.md §8.2
 * for what each node looks like afterwards. */
#ifndef CZ_SEMA_H
#define CZ_SEMA_H

#include "parse.h"
#include "types.h"

enum {                      /* attributes ([[...]]) a symbol carries */
    CZ_A_EXPORT = 1, CZ_A_ENTRY = 2, CZ_A_PURE = 4, CZ_A_MAY_TRAP = 8,
    CZ_A_NOALLOC = 16, CZ_A_NORETURN = 32, CZ_A_READONLY = 64, CZ_A_BUILTIN = 128
};

typedef enum { CZ_SYM_VAR, CZ_SYM_FUNC, CZ_SYM_TYPEDEF, CZ_SYM_ENUMCONST, CZ_SYM_GENERIC } cz_symkind;   /* GENERIC: decl is the GENERIC node */
typedef enum { CZ_ST_GLOBAL, CZ_ST_STATIC, CZ_ST_LOCAL, CZ_ST_STATIC_LOCAL, CZ_ST_PARAM } cz_storage;

typedef struct cz_sym {
    uint8_t kind;           /* cz_symkind */
    uint8_t storage;        /* cz_storage (variables and functions) */
    bool defined;           /* a function with a body, or a variable that is not just "extern" */
    bool is_extern;         /* declared "extern" (or "extern "module"") */
    bool is_inline;
    bool used, addr_taken;
    bool has_value;         /* an enumerator, or a const object with a constant initializer: value/fvalue */
    const char *name;
    uint32_t namelen;
    cz_type *type;
    cz_pos pos;             /* of the first declaration */
    int64_t value;
    double fvalue;
    unsigned attrs;         /* CZ_A_* */
    uint32_t align;         /* [[align(n)]], or 0 */
    const char *module;     /* extern "module": a host import */
    uint32_t modlen;
    const char *builtin;    /* [[builtin("name")]]: the call is one VM instruction (cg_expr.c) */
    uint32_t builtinlen;
    const char *export_name;/* [[export("name")]], or NULL: the symbol's own name */
    uint32_t exportlen;
    cz_node *decl;          /* FUNC, or the INIT_DECL of a variable, or the ENUMERATOR */
    uint32_t index;         /* parameters: position; locals: number in declaration order within the function */
    void *cg;               /* code generation: where the symbol lives (cg.c) */
} cz_sym;

/* The lowered form of a braced initializer, attached (aux) to its INIT_LIST:
 * one item per scalar (or string, or char array from a string literal) that
 * is set, in source order. Later items override earlier ones at the same
 * place; everything not named is zero. */
typedef struct cz_init_item {
    uint64_t off;           /* byte offset from the start of the object */
    cz_type *type;          /* the type of the element set (its bit-field unit type for a bit-field) */
    cz_node *expr;          /* converted to type */
    uint32_t bit_off, bit_width;    /* bit-fields; bit_width 0: a whole element */
} cz_init_item;

typedef struct cz_init {
    cz_init_item *items;
    size_t n;
} cz_init;

typedef struct cz_module {
    cz_sym **globals;       /* variables and functions, in order of first declaration */
    size_t nglobals;
    cz_tag **tags;          /* every struct, union and enum type, in order of appearance */
    size_t ntags;
    cz_node **pragmas;      /* the PRAGMA nodes, in order */
    size_t npragmas;
    cz_sym *entry;          /* the [[entry]] function, or NULL */
} cz_module;

/* Check a parsed unit. Returns true if it reported no errors (warnings are
 * fine). Does nothing if the context already has parse errors. */
bool cz_check(cz_ctx *c, cz_node *unit, cz_module *m);

/* Types, layouts, enumerators, globals (the module's interface). */
void cz_dump_module(const cz_ctx *c, const cz_module *m, FILE *f);

#endif
