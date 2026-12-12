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
 * disasm.h — CVM-64 disassembler.
 *
 * cvm_disasm_module() prints a module as assembler source that cvm-as turns
 * back into an identical .cvm file (for modules produced by cvm-as).
 */
#ifndef CVM_DISASM_H
#define CVM_DISASM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cvm/insn.h"
#include "cvm/module.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Name lookups used when formatting a single instruction. Any callback may be
 * NULL or return NULL; a numeric fallback is printed then (e.g. "@+10",
 * "func#3"), which is readable but not re-assemblable. */
typedef struct cvm_names {
    const char *(*label)(void *ctx, int64_t rel_words);   /* relative to the instruction */
    const char *(*func)(void *ctx, uint32_t index);
    const char *(*import)(void *ctx, uint32_t index);
    const char *(*sym)(void *ctx, uint32_t index);
    void *ctx;
} cvm_names;

/* Format the mnemonic with suffixes, e.g. "acas.w.acq", "vreduce.add.w". */
int cvm_format_mnemonic(const cvm_insn *in, char *buf, size_t len);

/* Format "mnemonic operands". raw_regs: print r0..r15 instead of ABI names.
 * Returns the length written (like snprintf). */
int cvm_format_insn(const cvm_insn *in, const cvm_names *names, int raw_regs,
                    char *buf, size_t len);

typedef struct cvm_disasm_opts {
    int raw_regs;        /* r0..r15 instead of a0/t0/s0/sp              */
    int no_comments;     /* omit "; offset: words" comments              */
} cvm_disasm_opts;

/* Print a whole module as assembler source. Returns 0. */
int cvm_disasm_module(const cvm_module *m, FILE *out, const cvm_disasm_opts *opts);

#ifdef __cplusplus
}
#endif
#endif /* CVM_DISASM_H */
