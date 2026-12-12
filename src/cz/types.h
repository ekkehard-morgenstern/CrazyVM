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

/* Cz types (08-language.md §4) and their layout.
 *
 * Types are small structs, compared with cz_same (structurally, except that
 * struct, union and enum types are identified by their tag). A qualified
 * type is a copy that shares everything with the original. The basic types
 * are shared constants (cz_t_*); isize and usize are int64 and uint64. */
#ifndef CZ_TYPES_H
#define CZ_TYPES_H

#include <stdbool.h>

#include "cz.h"

typedef enum cz_tkind {
    CZ_TY_VOID, CZ_TY_BOOL, CZ_TY_CHAR, CZ_TY_RUNE, CZ_TY_INT, CZ_TY_FLOAT, CZ_TY_STRING,
    CZ_TY_PTR, CZ_TY_ARRAY, CZ_TY_FUNC, CZ_TY_STRUCT, CZ_TY_UNION, CZ_TY_ENUM,
    CZ_TY_VEC,                  /* a 128-bit vector: base is the lane type, len the lane count (08 §8.9) */
    CZ_TY_NULL,                 /* the type of "null" */
    CZ_TY_ERROR                 /* the type of an expression that had an error (no more messages) */
} cz_tkind;

struct cz_type;

/* A member of a struct or union, after layout. */
typedef struct cz_member {
    const char *name;           /* NULL for an anonymous struct/union member or padding */
    uint32_t namelen;
    struct cz_type *type;
    uint64_t offset;            /* bytes from the start of the aggregate; for a bit-field the start of its storage unit */
    bool is_bit;                /* a bit-field (possibly unnamed, possibly of width 0) */
    uint32_t bit_off, bit_width;/* bit-field: first bit within the unit, and width */
    cz_pos pos;
} cz_member;

/* The part of a struct, union or enum type that all its qualified copies share. */
typedef struct cz_tag {
    int kind;                   /* CZ_TY_STRUCT, CZ_TY_UNION, CZ_TY_ENUM */
    const char *name;           /* the tag, or NULL */
    uint32_t namelen;
    const char *hint;           /* a typedef name for an anonymous tag, for messages */
    uint32_t hintlen;
    bool complete;
    bool flexible;              /* the last member is an array of unknown size */
    uint64_t size;
    uint32_t align;
    uint32_t user_align;        /* [[align(n)]], or 0 */
    cz_member *members;         /* struct, union: the members; enum: the enumerators (offset holds the value) */
    uint32_t nmembers;
    struct cz_type *under;      /* enum: int32 or int64 */
    const void *generic;        /* an instance of a generic struct: the generic (a cz_sym) and its type arguments */
    struct cz_type **gargs;
    cz_pos pos;
} cz_tag;

typedef struct cz_type {
    uint8_t kind;
    uint8_t quals;              /* CZ_Q_CONST | CZ_Q_VOLATILE | CZ_Q_RESTRICT (parse.h) */
    bool is_signed;             /* CZ_TY_INT */
    uint8_t bytes;              /* CZ_TY_INT: 1, 2, 4, 8; CZ_TY_FLOAT: 4, 8 */
    struct cz_type *base;       /* pointee, element or return type */
    int64_t len;                /* array: element count, -1 if not known */
    struct cz_type **params;    /* function */
    uint32_t nparams;
    bool raw;                   /* vec128: no lane type; bitwise operations only */
    bool variadic;              /* function: the last parameter collects the extra arguments (08 §8.7) */
    cz_tag *tag;                /* struct, union, enum */
} cz_type;

extern cz_type cz_t_err;
extern cz_type cz_t_void, cz_t_bool, cz_t_char, cz_t_rune, cz_t_string, cz_t_null;
extern cz_type cz_t_i8, cz_t_i16, cz_t_i32, cz_t_i64, cz_t_u8, cz_t_u16, cz_t_u32, cz_t_u64;
extern cz_type cz_t_f32, cz_t_f64;

#define CZ_T_ISIZE (&cz_t_i64)
#define CZ_T_USIZE (&cz_t_u64)

cz_type *cz_ptr_to(cz_ctx *c, cz_type *base, unsigned quals);
cz_type *cz_array_of(cz_ctx *c, cz_type *elem, int64_t len);
cz_type *cz_func_type(cz_ctx *c, cz_type *ret, cz_type **params, uint32_t n, bool variadic);
cz_type *cz_qualified(cz_ctx *c, cz_type *t, unsigned quals);   /* adds qualifiers */
cz_type *cz_unqualified(cz_ctx *c, cz_type *t);
cz_type *cz_tag_type(cz_ctx *c, cz_tag *tag);                    /* a new struct/union/enum type */

bool cz_is_integer(const cz_type *t);       /* bool, char, rune, int, enum */
bool cz_is_arith(const cz_type *t);         /* integer or float */
bool cz_is_scalar(const cz_type *t);
const char *cz_vec_name(const cz_type *t);   /* "float32x4", ... */
const cz_type *cz_vec_mask(const cz_type *t); /* the signed integer vector with the same lane width: what a comparison gives */
enum { CZ_NVEC = 11 };
extern cz_type cz_t_vec[CZ_NVEC];           /* int8x16 int16x8 int32x4 int64x2 uint8x16 uint16x8 uint32x4 uint64x2 float32x4 float64x2 vec128 */
int cz_vararg_kind(const cz_type *t);      /* the tag of an extra argument of this type (CZ_VA_*), 0 if not allowed */
bool cz_is_args_type(const cz_type *t);    /* a struct { const T *items; int64 count; } with sizeof(T) == 24 */
enum { CZ_VA_INT = 1, CZ_VA_UINT, CZ_VA_FLOAT, CZ_VA_STRING, CZ_VA_PTR, CZ_VA_SIZE = 24 };        /* arithmetic, pointer, null */
bool cz_is_aggregate(const cz_type *t);     /* struct, union, array */
bool cz_is_complete(const cz_type *t);
bool cz_is_byte_type(const cz_type *t);     /* char, int8, uint8 */
cz_type *cz_int_of(cz_type *t);             /* an integer type's underlying int type (enum: its int) */
bool cz_signed(const cz_type *t);           /* integer: is it signed? */
unsigned cz_bits(const cz_type *t);         /* integer or float: width in bits */

uint64_t cz_sizeof(const cz_type *t);       /* t must be complete */
uint32_t cz_alignof(const cz_type *t);

/* Same type, ignoring the qualifiers of the outermost level. */
bool cz_same(const cz_type *a, const cz_type *b);
/* Same type including all qualifiers. */
bool cz_same_q(const cz_type *a, const cz_type *b);

/* A readable spelling for messages: "int32", "const char *", "int32[4]". */
void cz_type_str(const cz_type *t, char *buf, size_t n);

/* Lay out a struct or union whose members' types and bit widths are set.
 * Fills in offset, size and align. Returns false if it is too large. */
bool cz_layout(cz_tag *tag);

/* Find a member by name, looking into anonymous members; *offset gets the
 * byte offset from the start of the aggregate. */
const cz_member *cz_find_member(const cz_type *t, const char *name, uint32_t len, uint64_t *offset);

/* The two members of a string, for initializers and member access. */
extern const cz_member cz_string_ptr, cz_string_len;

#endif
