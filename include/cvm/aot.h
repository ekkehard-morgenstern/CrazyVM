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
 * aot.h — ahead-of-time translation to x86-64 assembly (06 §6.1).
 *
 *   cvm2asm prog.cvm -o prog.s          (or cvm_x64_translate below)
 *   cc -c prog.s -o prog.o
 *   cc main.c prog.o libcvm.a -lm -pthread -o prog
 *
 * The generated object registers itself at program start-up (an
 * .init_array entry calls cvm_aot_register). When a module is instantiated
 * whose build ID, profile and auto-poll setting match a registered image,
 * the instance runs the native code instead of the interpreter (see
 * cvm_instance_opts.aot / cvm_config.aot). The object must be linked into
 * the executable together with libcvm.a: it reaches per-thread runtime
 * state through local-exec TLS.
 *
 * Instructions without a template (rare ones: FMA without hardware FMA,
 * IEEE min/max, most shuffles, WAIT/NOTIFY, MCOPY/MFILL, ...) are executed
 * by calling into the interpreter for that one instruction, so every
 * verified module translates.
 */
#ifndef CVM_AOT_H
#define CVM_AOT_H

#include <stdint.h>
#include <stdio.h>

#include "cvm/module.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What a translated object describes itself with. Layout fixed by the
 * translator (src/x64.c); do not change without bumping the ABI version
 * in src/aot_abi.h. */
typedef struct cvm_aot_image {
    uint32_t magic, abi;
    uint8_t  module_id[16];          /* cvm_aot_module_id() of the source module   */
    uint32_t profile;
    uint32_t flags;                  /* CVM_AOT_IMG_*                               */
    uint32_t nfuncs;
    uint32_t npcmap;
    const void *const *entries;      /* native entry point per function            */
    const uint32_t *pcmap;           /* npcmap pairs {code offset, module word}     */
    const uint8_t *code_start, *code_end;
    struct cvm_aot_image *next;      /* registry link                               */
} cvm_aot_image;

enum { CVM_AOT_IMG_AUTO_POLL = 1u << 0 };

/* Called by every translated object at start-up. */
void cvm_aot_register(cvm_aot_image *img);

/* The identity an image is matched by: a 128-bit hash of the serialized
 * module with `profile` (or the module's own, if negative). 0 or -1. */
int cvm_aot_module_id(const cvm_module *m, int profile, uint8_t id[16]);

typedef struct cvm_x64_opts {
    int profile;                     /* -1: the module's; else CVM_PROFILE_*        */
    int auto_poll;                   /* poll at back-edges and entries (01 §10)     */
    int stats;                       /* print template coverage to stderr           */
} cvm_x64_opts;

/* Translate a module to GNU assembler source (Intel syntax) for x86-64
 * Linux, System V. The module is verified first. Returns 0, or -1 with a
 * message in err. */
int cvm_x64_translate(const cvm_module *m, const cvm_x64_opts *opts, FILE *out,
                      char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
#endif
