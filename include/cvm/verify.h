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
 * verify.h — the CVM-64 load-time verifier (04-module-format.md §5).
 *
 * The verifier establishes every static guarantee the translators rely on:
 * valid encodings, control flow that stays inside the function and lands on
 * instruction starts, a consistent frame state on every path, the sp and
 * callee-saved-register rules, and in-range table indices. It also computes
 * per-function facts (04 §5.2) as a by-product.
 */
#ifndef CVM_VERIFY_H
#define CVM_VERIFY_H

#include <stddef.h>
#include <stdint.h>

#include "cvm/module.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Per-word flags in cvm_facts.wflags */
enum {
    CVM_WF_INSN      = 1u << 0,   /* an instruction starts at this word               */
    CVM_WF_BLOCK     = 1u << 1,   /* ... and starts a basic block                     */
    CVM_WF_TARGET    = 1u << 2,   /* ... and is a branch / jump-table target          */
    CVM_WF_REACHABLE = 1u << 3,   /* ... and is reachable from the function entry     */
    CVM_WF_ENTERED   = 1u << 4,   /* frame state before this instruction is *entered* */
};

typedef struct cvm_facts {
    uint32_t  code_words;
    uint8_t  *wflags;               /* code_words entries, CVM_WF_*                         */
    uint32_t *blocks;               /* basic-block start offsets, ascending                 */
    uint32_t  nblocks;

    uint8_t   has_enter;            /* the function executes ENTER on some path            */
    uint8_t   save_mask;            /* ENTER mask: bit i = s_i                              */
    uint32_t  frame_size;           /* ENTER frame in bytes                                 */
    uint8_t   is_leaf;              /* no CALL / CALLR / HCALL                              */
    uint8_t   uses_alloca;
    uint8_t   has_tailcall;
    uint8_t   has_unreachable;      /* some instructions are unreachable                    */
    uint32_t  max_outgoing_stack_args;  /* bytes; from direct CALL targets only             */
    uint16_t  gpr_read, gpr_written;    /* bit r = register r                               */
    uint16_t  vreg_read, vreg_written;
} cvm_facts;

#define CVM_VERIFY_MODULE UINT32_MAX   /* "func" value for module-level errors */

typedef struct cvm_verify_opts {
    /* Called for each error. func = function index or CVM_VERIFY_MODULE;
     * offset = word offset within the function (0 for module-level errors).
     * NULL = print to stderr. */
    void (*report)(void *ctx, const cvm_module *m, uint32_t func, uint32_t offset, const char *msg);
    void *ctx;
    int max_errors;                 /* stop reporting after this many (0 = 100)            */
    uint64_t supported_extensions;  /* extension bits the runtime implements (none yet)    */
} cvm_verify_opts;

/* Verify a module. Returns the number of errors (0 = valid).
 * If facts_out is non-NULL and the module is valid, *facts_out receives an
 * array of m->nfuncs facts; free it with cvm_facts_free(). */
int cvm_verify(const cvm_module *m, const cvm_verify_opts *opts, cvm_facts **facts_out);

void cvm_facts_free(cvm_facts *facts, size_t nfuncs);

#ifdef __cplusplus
}
#endif
#endif /* CVM_VERIFY_H */
