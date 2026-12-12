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
 * module.h — in-memory CVM-64 module and the .cvm container (04-module-format.md).
 */
#ifndef CVM_MODULE_H
#define CVM_MODULE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CVM_VERSION_MAJOR 0
#define CVM_VERSION_MINOR 1

enum { CVM_PROFILE_NATIVE = 0, CVM_PROFILE_SANDBOX = 1 };

/* Header flags (04 §2.1) */
enum {
    CVM_MF_DETERMINISTIC   = 1u << 0,
    CVM_MF_IMPRECISE_TRAPS = 1u << 1,
    CVM_MF_AUTO_POLL       = 1u << 2,
    CVM_MF_NO_THREADS      = 1u << 3,
};

/* Function flags (04 §4.2) */
enum {
    CVM_FF_EXPORTED      = 1u << 0,
    CVM_FF_ADDRESS_TAKEN = 1u << 1,
    CVM_FF_NORETURN      = 1u << 2,
    CVM_FF_COLD          = 1u << 3,
    CVM_FF_INLINE_HINT   = 1u << 4,
};

/* Data-symbol flags (04 §4.5) */
enum { CVM_SF_EXPORTED = 1u << 0, CVM_SF_READONLY = 1u << 1, CVM_SF_THREAD_LOCAL = 1u << 2 };

/* Import flags (04 §4.6) */
enum { CVM_IF_MAY_TRAP = 1u << 0, CVM_IF_PURE = 1u << 1, CVM_IF_NOALLOC = 1u << 2 };

enum { CVM_EXPORT_FUNC = 0, CVM_EXPORT_SYM = 1 };
enum { CVM_RELOC_DATA = 0, CVM_RELOC_FUNC = 1 };

#define CVM_NO_ENTRY 0xFFFFFFFFu
#define CVM_MAX_FUNC_WORDS (4u << 20)

typedef struct cvm_func {
    char    *name;             /* may be NULL */
    uint32_t code_offset;      /* in words */
    uint32_t code_words;
    uint8_t  n_iparams, n_vparams, n_iresults, n_vresults;
    uint16_t flags;            /* CVM_FF_* */
    uint16_t stack_arg_bytes;
    uint32_t hotness;
} cvm_func;

typedef struct cvm_sym {
    char    *name;             /* may be NULL */
    uint64_t offset;           /* within the data segment */
    uint32_t flags;            /* CVM_SF_* */
} cvm_sym;

typedef struct cvm_import {
    char    *module, *name;
    uint8_t  n_iparams, n_vparams, n_iresults, n_vresults;
    uint32_t flags;            /* CVM_IF_* */
} cvm_import;

typedef struct cvm_export {
    char    *name;
    uint32_t kind;             /* CVM_EXPORT_* */
    uint32_t index;
} cvm_export;

typedef struct cvm_reloc {
    uint64_t site;             /* offset of a 64-bit slot in the data segment */
    uint32_t kind;             /* CVM_RELOC_* */
    uint32_t target;           /* symbol or function index */
} cvm_reloc;

typedef struct cvm_module {
    char    *name;
    uint8_t  profile;
    uint32_t flags;            /* CVM_MF_* */
    uint64_t extensions;
    uint32_t entry_func;       /* CVM_NO_ENTRY if none */
    uint32_t min_stack, min_alloca, mem_initial, mem_max;
    uint8_t  uuid[16];         /* all zero: computed by cvm_module_write */

    uint32_t   *code;    size_t code_words;
    cvm_func   *funcs;   size_t nfuncs;
    uint8_t    *data;    uint64_t data_init, data_total; uint32_t data_align;
    cvm_sym    *syms;    size_t nsyms;
    cvm_import *imports; size_t nimports;
    cvm_export *exports; size_t nexports;
    cvm_reloc  *relocs;  size_t nrelocs;
} cvm_module;

/* Initialize an empty module (entry = none, data_align = 16). */
void cvm_module_init(cvm_module *m);
/* Free everything the module owns (all pointers above are malloc'ed). */
void cvm_module_free(cvm_module *m);

/* Serialize. If m->uuid is all zero, the written uuid is a 128-bit hash of the
 * file contents (with the uuid field zeroed), so identical modules get
 * identical build IDs. Returns 0, or -1 with a message in err. */
int cvm_module_write(const cvm_module *m, uint8_t **out, size_t *out_len,
                     char *err, size_t errlen);

/* Parse and structurally validate a .cvm image (header, sections, table
 * bounds, strings). Does not verify code; see the verifier. Returns 0, or -1
 * with a message in err. On failure *m is left empty. */
int cvm_module_read(const uint8_t *buf, size_t len, cvm_module *m,
                    char *err, size_t errlen);

/* File helpers. */
int cvm_module_load_file(const char *path, cvm_module *m, char *err, size_t errlen);
int cvm_module_save_file(const char *path, const cvm_module *m, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
#endif /* CVM_MODULE_H */
