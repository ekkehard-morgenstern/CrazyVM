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

/* Cz code generation: what cg.c and cg_expr.c share. */
#ifndef CZ_CG_INT_H
#define CZ_CG_INT_H

#include <stdlib.h>
#include <string.h>

#include "cg.h"

/* Signed arithmetic that wraps (constants of programs may overflow). */
static inline int64_t wadd(int64_t a, int64_t b) { return (int64_t)((uint64_t)a + (uint64_t)b); }
static inline int64_t wmul(int64_t a, int64_t b) { return (int64_t)((uint64_t)a * (uint64_t)b); }
static inline int64_t wneg(int64_t a) { return (int64_t)(0 - (uint64_t)a); }

typedef struct buf { char *p; size_t n, cap; } buf;
void bputs(buf *b, const char *s);
void bputn(buf *b, const char *s, size_t n);
void bprintf(buf *b, const char *fmt, ...) CZ_PRINTF(2, 3);

/* Registers, by number (02 §2.1). */
enum { R_A0, R_A1, R_A2, R_A3, R_A4, R_A5, R_T0, R_T1, R_T2, R_S0, R_S1, R_S2, R_S3, R_S4, R_S5, R_SP,
       R_V0 /* v0..v15 are 16..31 */ };
#define R_ISFP(r) ((r) >= R_V0)
extern const char *const cg_regname[32];

/* A constant data object waiting to be written. */
typedef struct reloc { uint64_t off; const char *label; int64_t addend; bool is_fn; } reloc;

typedef struct strlit { const char *p; size_t n; char label[24]; char objlabel[28]; struct strlit *next; } strlit;

/* How a symbol is reached. */
typedef struct cgsym {
    uint8_t kind;           /* CG_NONE, CG_SREG, CG_FRAME, CG_DATA, CG_PTRSLOT */
    int reg;                /* CG_SREG */
    int64_t off;            /* CG_FRAME: from sp */
    const char *label;      /* CG_DATA, and every function */
    unsigned weight;        /* uses, weighted by loop depth (register choice) */
    bool reach;             /* a function that something compiled refers to (library functions only if reached) */
} cgsym;
enum { CG_NONE, CG_SREG, CG_FRAME, CG_DATA, CG_PTRSLOT /* the object's address is in the frame slot at off */ };

typedef struct cg {
    cz_ctx *c;
    cz_module *m;
    FILE *out;
    buf data, bss, text, head;
    strlit *lits;
    unsigned nlits, nlabels, nstatic;
    bool failed;
    bool auto_poll;
    bool need_streq, need_strcmp;       /* library routines to append */
} cg;

#define MAXT 128
enum { T_FREE, T_REG, T_SPILL, T_BORROW };
typedef struct ctmp { uint8_t st; int8_t reg; bool pin; uint8_t fp; /* 0 integer, 1 float, 2 vector */ int slot; } ctmp;

typedef struct loopctx { int brk, cont; } loopctx;

typedef struct fn {
    cg *g;
    cz_sym *sym;
    cz_type *ret;
    buf body;
    ctmp t[MAXT];
    int owner[32];              /* handle owning a register, or -1 */
    unsigned reserved;          /* registers that temporaries must not take (argument registers being set up) */
    int out_area;               /* bytes of outgoing stack arguments at sp+0 */
    int cur, max;               /* frame bytes in use / ever used */
    int *free_slots;
    int nfree, capfree;
    unsigned smask;             /* s registers written */
    bool has_call, exported;
    loopctx loops[64];
    int nloops;
    int brk, cont;              /* current break/continue labels (-1 if none) */
    struct { const char *name; uint32_t len; int id; } *ulabels;
    int nulabels, capulabels;
    int unsupported;
    int retslot;                /* frame slot holding the hidden result pointer, or -1 */
    int ret_cls;                /* AC_* of the result */
} fn;

/* Where the parts of a call go (the language's ABI on top of the VM's, 08 §9). */
enum { AC_VOID, AC_INT, AC_FP, AC_PAIR /* one or two integer registers */, AC_MEM /* by address of a copy */ };
typedef struct argloc {
    uint8_t cls;
    int8_t reg;             /* first register (integer or FP number), -1: on the stack */
    int8_t nreg;            /* integer registers used (PAIR: 1 or 2) */
    int stack;              /* byte offset in the stack area when reg < 0 */
} argloc;
typedef struct abisum {
    argloc ret;             /* for AC_MEM the caller passes the destination in a0 (hidden) */
    bool hidden;
    int nint, nfp;          /* values of integer and FP class, as .func iparams and vparams count them */
    int stack;              /* bytes of stack arguments */
} abisum;
void cg_abi(const cz_type *ft, argloc *loc, abisum *sum);       /* loc has ft->nparams entries */
int cg_cls(const cz_type *t);
bool cg_is_fp(const cz_type *t);              /* a float or a vector: lives in the v registers */
bool cg_is_vec(const cz_type *t);
bool cg_has_vec(const cz_type *ft);       /* a vector among the parameters or the result of a function type */
bool cg_is_agg(const cz_type *t);                               /* struct, union or string: lives in memory */
bool cg_is_reg_ty(const cz_type *t);                            /* integer, pointer or float */

/* cg.c */
cgsym *cg_symof(cz_sym *y);                         /* where a global, function or static local lives */
int cg_label(fn *F);
void E(fn *F, const char *fmt, ...) CZ_PRINTF(2, 3);
void Lbl(fn *F, int id);
void cg_unsupported(fn *F, cz_pos pos, const char *what);
const char *cg_str_obj(cg *g, const char *p, size_t n);     /* a 16-byte { ptr, len } object for a literal */
const char *cg_str_label(cg *g, const char *p, size_t n);   /* pooled string literal, with its NUL */
bool cg_addr_const(cg *g, const cz_node *n, const char **label, int64_t *addend, bool *is_fn);
const char *cg_static_label(cg *g, const cz_sym *y);
void cg_emit_object(cg *g, const char *label, const cz_type *t, uint32_t align, bool readonly, const cz_node *init);

/* cg_expr.c */
int cg_expr(fn *F, cz_node *n, int dst);                /* handle holding the value, or -1 when it went to dst */
void cg_effect(fn *F, cz_node *n);                      /* evaluate for side effects only */
void cg_branch(fn *F, cz_node *n, bool sense, int label);   /* jump to label if n is true (sense) / false (!sense) */
void cg_free(fn *F, int h);
int cg_use(fn *F, int h);                               /* the register holding h (reloading it if needed) */
void cg_spill_all(fn *F);
int cg_frame_alloc(fn *F, int size, int align);
void cg_init_local(fn *F, cz_sym *y, cz_node *id);
void cg_store_to_sym(fn *F, cz_sym *y, int h);
int cg_new_reg_handle(fn *F);
int cg_new_fp_handle(fn *F);
int cg_new_vec_handle(fn *F);
void cg_return_agg(fn *F, cz_node *e);
void cg_agg_param(fn *F, cz_sym *p, int word0_reg, int nwords, const cz_type *t);
void cg_pin(fn *F, int h, bool on);
void cg_norm(fn *F, int reg, const cz_type *t);
void cg_mov_to(fn *F, int dst, int h);
void cg_ld_frame(fn *F, const cz_type *t, int reg, int64_t off);
void cg_st_frame(fn *F, const cz_type *t, int reg, int64_t off);
void cg_tmp_init(fn *F);
void cg_check_tmps(fn *F, cz_pos pos);
bool cg_is_scalar_ty(const cz_type *t);

#endif
