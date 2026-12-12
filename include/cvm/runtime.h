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
 * runtime.h — instances, threads and the tier-0 interpreter.
 *
 *   cvm_module m;            cvm_module_load_file("prog.cvm", &m, err, sizeof err);
 *   cvm_instance *inst;      cvm_instance_new(&m, &opts, &inst, err, sizeof err);
 *   cvm_thread *t = cvm_thread_new(inst, NULL);
 *   t->r[0] = 30;            // arguments go in the VM argument registers
 *   if (cvm_invoke(t, func) == 0) printf("%llu\n", t->r[0]);
 *   else                     printf("trap: %s\n", cvm_trap_name(t->trap.code));
 *
 * Both memory profiles are implemented. In the sandbox profile, VM
 * addresses (sp, pointer arguments and results) are offsets into the
 * instance's region; see cvm_host_ptr() in cvm.h.
 */
#ifndef CVM_RUNTIME_H
#define CVM_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#include "cvm/module.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Trap codes (01-architecture.md §8). */
typedef enum cvm_trap_code {
    CVM_TRAP_UNREACHABLE = 0,
    CVM_TRAP_USER = 1,
    CVM_TRAP_DIV_ZERO = 2,
    CVM_TRAP_MEM_FAULT = 3,
    CVM_TRAP_STACK_OVERFLOW = 4,
    CVM_TRAP_BAD_FNREF = 5,
    CVM_TRAP_OVERFLOW = 6,
    CVM_TRAP_MISALIGNED_ATOMIC = 7,
    CVM_TRAP_INTERRUPTED = 8,
    CVM_TRAP_HOST = 9,
    CVM_TRAP_BREAK = 10,
    CVM_TRAP_BOUNDS = 11,
} cvm_trap_code;

const char *cvm_trap_name(int code);

typedef struct cvm_instance cvm_instance;
typedef struct cvm_thread cvm_thread;

/* A 128-bit vector register. Lane 0 is the low lane (little-endian). */
typedef union cvm_v128 {
    uint8_t  b[16]; int8_t  sb[16];
    uint16_t h[8];  int16_t sh[8];
    uint32_t w[4];  int32_t sw[4];
    uint64_t l[2];  int64_t sl[2];
    float    s[4];
    double   d[2];
} cvm_v128;

/* A host function, called by HCALL with the VM calling convention: it reads
 * its arguments from t->r[0..5] / t->v[0..7] and writes results to t->r[0..1]
 * / t->v[0..1]. It may clobber the caller-saved registers, may call back
 * into the VM with cvm_invoke() on the same thread, and must preserve
 * s0-s5 and sp. Return 0 on success; anything else traps CVM_TRAP_HOST
 * (the value is reported as trap.user). */
typedef int (*cvm_host_fn)(cvm_thread *t, void *ctx);

typedef struct cvm_host_func {
    const char *module, *name;    /* matched against the module's IMPT entries */
    cvm_host_fn fn;
    void *ctx;
} cvm_host_func;

/* Called at a POLL when the poll is armed. Return 0 to resume execution,
 * nonzero to trap CVM_TRAP_INTERRUPTED. */
typedef int (*cvm_poll_fn)(cvm_thread *t, void *ctx);

/* Translated code: whether an instance runs native code, from an image
 * linked in (cvm2asm, aot.h) or from the template JIT (06 §4). */
enum {
    CVM_AOT_AUTO = 0,             /* use a matching image if one is linked in  */
    CVM_AOT_OFF = 1,              /* always interpret                          */
    CVM_AOT_REQUIRE = 2,          /* fail to instantiate without an image      */
    CVM_AOT_JIT = 3,              /* a linked image, else compile one with the */
                                  /* JIT (fails where there is none: only     */
                                  /* x86-64 Linux so far)                     */
};

typedef struct cvm_instance_opts {
    const cvm_host_func *host;    /* host functions available for import     */
    size_t nhost;
    cvm_poll_fn poll;             /* NULL: an armed POLL traps INTERRUPTED    */
    void *poll_ctx;
    int force_auto_poll;          /* auto-poll even if the module does not ask */
    int aot;                      /* CVM_AOT_*                                */
} cvm_instance_opts;

/* Instantiate a module: verify it, resolve imports, lay out and relocate
 * the data segment. The module must outlive the instance. Returns 0, or
 * -1 with a message in err. */
int  cvm_instance_new(const cvm_module *m, const cvm_instance_opts *opts, cvm_instance **out,
                      char *err, size_t errlen);
void cvm_instance_free(cvm_instance *inst);

/* Arm the poll: the next POLL executed by any thread of the instance runs
 * the poll callback or traps INTERRUPTED. Safe to call from any thread
 * (and from signal handlers). */
void cvm_instance_interrupt(cvm_instance *inst);

/* Host address of data symbol `sym`. */
void    *cvm_instance_sym(const cvm_instance *inst, uint32_t sym);
/* The function reference LFN would produce for function `func`. */
uint64_t cvm_instance_fnref(const cvm_instance *inst, uint32_t func);
/* Look up an export; returns its function or symbol index, or -1. */
int64_t  cvm_instance_export(const cvm_instance *inst, const char *name, uint32_t kind);

typedef struct cvm_thread_opts {
    size_t stack_bytes;           /* VM data stack (where sp points)           */
    size_t alloca_bytes;          /* alloca stack                              */
    size_t max_frames;            /* control-stack depth (calls in flight)     */
} cvm_thread_opts;                /* 0 = module request (.stack) or default    */

typedef struct cvm_trap {
    int      code;                /* cvm_trap_code, or -1 if none              */
    uint32_t user;                /* TRAP / BRK code, host function result     */
    uint32_t func;                /* function that trapped                     */
    uint32_t offset;              /* word offset of the trapping instruction   */
} cvm_trap;

typedef struct cvm_cframe cvm_cframe;

struct cvm_thread {
    /* ── Public: the VM register state ── */
    uint64_t r[16];               /* r15 = sp                                  */
    cvm_v128 v[16];
    cvm_trap trap;                /* filled in when cvm_invoke() returns 1     */

    /* ── Private ── */
    cvm_instance *inst;
    /* VM addresses: host pointers (native) or region offsets (sandbox) */
    uint64_t stack_lo, stack_hi;  /* data stack [stack_lo, stack_hi)          */
    uint64_t alloca_base, alloca_ptr, alloca_limit;
    cvm_cframe *cframes, *cframe_top, *cframe_end;
    int auto_poll;
    const uint32_t *fault_pc;     /* sandbox: instruction of the last access  */
    void *host_mem;               /* native: data + alloca stacks             */
    uint64_t slot_lo, slot_size;  /* sandbox: the thread's slot in the region */
    void *ctl_mem;                /* translated sandbox code: control stack   */
    size_t ctl_size;
    uint64_t ctl_sp;              /* where the next entry starts on it        */
};

cvm_thread *cvm_thread_new(cvm_instance *inst, const cvm_thread_opts *opts);
void        cvm_thread_free(cvm_thread *t);

/* Call function `func` with the arguments already in t->r / t->v. Returns
 * 0 when it returns (results in t->r[0..1] / t->v[0..1]), or 1 when it traps
 * (details in t->trap). After a trap, s0-s5 and sp are as they were before
 * the call; other registers are unspecified. Re-entrant: host functions may
 * call it on the same thread. */
int cvm_invoke(cvm_thread *t, uint32_t func);

/* The same through a function reference (as produced by LFN). */
int cvm_invoke_ref(cvm_thread *t, uint64_t fnref);

#ifdef __cplusplus
}
#endif
#endif /* CVM_RUNTIME_H */
