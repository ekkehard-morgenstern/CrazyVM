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
 * x64.h — the x86-64 templates (src/x64.c) for the template JIT
 * (src/jit.c) and the tests. The templates emit structured instructions:
 * as text for cvm2asm (cvm_x64_translate, cvm__x64_generate), or straight
 * into the encoder for the JIT (cvm__x64_compile).
 */
#ifndef CVM_X64_H
#define CVM_X64_H

#include <stddef.h>
#include <stdint.h>

#include "cvm/module.h"
#include "x64asm.h"

/* Text: the code (.Lcode_start ... .Lcode_end, .Lf<i> per function) and
 * the constants, as cvm2asm writes them. */
typedef struct cvm__x64_code {
    char *code;
    size_t code_len;
    char *ro;
    size_t ro_len;
    unsigned long n_insn, n_step;
} cvm__x64_code;

int  cvm__x64_generate(const cvm_module *m, int auto_poll, cvm__x64_code *out, char *err, size_t errlen);
void cvm__x64_code_free(cvm__x64_code *c);

/* Direct: the module's code goes into `as` (sections 0 and 1). In: the
 * symbols of the runtime's poll flag and service stub (externs of `as`).
 * Out: symbols of every function's entry, of the code's bounds, and
 * (sandbox) of every reachable instruction, for the fault map. */
typedef struct cvm__x64_bin {
    uint32_t ext_poll, ext_svc;
    uint32_t *fsym;               /* nfuncs                                    */
    uint32_t code_start, code_end;
    uint32_t *pcwords, *pcsyms;   /* npc: module word, its label               */
    size_t npc;
    unsigned long n_insn, n_step;
} cvm__x64_bin;

int  cvm__x64_compile(const cvm_module *m, int auto_poll, cvm_x64asm *as, cvm__x64_bin *out, char *err, size_t errlen);
void cvm__x64_bin_free(cvm__x64_bin *b);

#endif
