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
 * asm.h — CVM-64 assembler (syntax: 07-assembly-language.md).
 */
#ifndef CVM_ASM_H
#define CVM_ASM_H

#include <stddef.h>

#include "cvm/module.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cvm_asm_opts {
    const char *filename;     /* used in diagnostics; default "<input>"          */
    /* Receives each diagnostic, already formatted as "file:line: error: msg".
     * NULL = print to stderr. */
    void (*diag)(void *ctx, const char *msg);
    void *diag_ctx;
    int max_errors;           /* stop after this many errors (0 = 50)            */
    /* Optional: if non-NULL and assembly succeeds, receives a malloc'ed array
     * with the source line of every code word (out->code_words entries). */
    unsigned **line_map;
} cvm_asm_opts;

/* Assemble source text into *out (initialized by this function).
 * Returns the number of errors; on 0 the module is complete. On errors the
 * module is freed and left empty. */
int cvm_assemble(const char *src, size_t len, const cvm_asm_opts *opts, cvm_module *out);

#ifdef __cplusplus
}
#endif
#endif /* CVM_ASM_H */
