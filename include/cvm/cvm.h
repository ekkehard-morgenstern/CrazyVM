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
 * cvm.h — the CVM-64 embedding API.
 *
 *   cvm_error err;
 *   cvm_program *prog;
 *   if (cvm_load_file("prog.cvm", &prog, &err)) die(err.msg);    // parse + verify
 *
 *   cvm_linker *lk = cvm_linker_new();
 *   cvm_linker_define_stdlib(lk, NULL, NULL);                    // libc.write, cvm.print_*, ...
 *   cvm_linker_define(lk, "env", "log", "i:", my_log, NULL, &err);
 *
 *   cvm_instance *inst;
 *   if (cvm_instantiate(prog, lk, NULL, &inst, &err)) die(err.msg);
 *   cvm_program_free(prog);      // the instance keeps its own reference
 *
 *   cvm_thread *t = cvm_thread_new(inst, NULL);
 *   uint32_t fib;
 *   cvm_lookup(inst, "fib", &fib);
 *   cvm_val arg = CVM_I(30), res = CVM_I(0);
 *   if (cvm_call(t, fib, &arg, 1, &res, 1, &err) == CVM_OK) printf("%llu\n", res.i64);
 *   else printf("%s\n", err.msg);                                // "trap DIV_ZERO in f +0005"
 *
 * The lower layer (runtime.h: cvm_invoke, raw register access) stays
 * available; cvm_call adds signature checking, stack arguments and error
 * reporting on top of it. Every function that can fail returns a
 * cvm_status and, if err is non-NULL, fills it in.
 */
#ifndef CVM_CVM_H
#define CVM_CVM_H

#include <stddef.h>
#include <stdint.h>

#include "cvm/module.h"
#include "cvm/runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum cvm_status {
    CVM_OK = 0,
    CVM_ERR_IO,           /* a file could not be read                          */
    CVM_ERR_FORMAT,       /* malformed .cvm image                              */
    CVM_ERR_VERIFY,       /* the verifier rejected the module                  */
    CVM_ERR_LINK,         /* unresolved import or signature mismatch           */
    CVM_ERR_UNSUPPORTED,  /* feature not implemented                           */
    CVM_ERR_NOMEM,
    CVM_ERR_ARGS,         /* wrong argument/result count or kind for cvm_call  */
    CVM_ERR_NOT_FOUND,    /* no such export / function / symbol                */
    CVM_ERR_EXISTS,       /* host function defined twice                       */
    CVM_TRAPPED,          /* the call trapped: see err->trap                   */
} cvm_status;

const char *cvm_status_name(cvm_status s);

typedef struct cvm_error {
    cvm_status status;
    cvm_trap trap;        /* CVM_TRAPPED: code, user code, function, offset;   */
                          /* CVM_ERR_VERIFY: func/offset of the first error    */
    char msg[256];        /* human-readable, never empty after a failure       */
} cvm_error;

/* ── Programs: loaded and verified modules ─────────────────────────────────
 * A program is immutable and reference-counted: any number of instances,
 * in any threads, may be created from it. */

typedef struct cvm_program cvm_program;

cvm_status cvm_load(const void *image, size_t len, cvm_program **out, cvm_error *err);
cvm_status cvm_load_file(const char *path, cvm_program **out, cvm_error *err);
/* Takes ownership of *m (for example the assembler's output) and leaves *m
 * empty, also on failure. */
cvm_status cvm_load_module(cvm_module *m, cvm_program **out, cvm_error *err);
void       cvm_program_free(cvm_program *p);
const cvm_module *cvm_program_module(const cvm_program *p);

/* ── Linker: host functions for imports ────────────────────────────────────
 * sig describes the VM-side signature, "<params>:<results>" with one letter
 * per value: 'i' an integer/pointer register (a0..), 'v' an FP/vector
 * register (v0..). "ii:i" takes two integers and returns one; "v:" takes
 * one double and returns nothing. The counts must match the module's
 * import declaration exactly. NULL accepts any declaration. */

typedef struct cvm_linker cvm_linker;

cvm_linker *cvm_linker_new(void);
void        cvm_linker_free(cvm_linker *lk);
cvm_status  cvm_linker_define(cvm_linker *lk, const char *module, const char *name, const char *sig,
                              cvm_host_fn fn, void *ctx, cvm_error *err);

/* Output sink for the standard library: returns bytes written or -1. */
typedef int64_t (*cvm_write_fn)(void *ctx, int fd, const void *buf, size_t len);

/* The standard host library (write == NULL: the process's file descriptors):
 *   "libc"."write"(fd, buf, len) -> n          ii i : i
 *   "cvm"."print_i64"(x), "cvm"."print_u64"(x), "cvm"."print_hex"(x)
 *                                             i :      (decimal / 0x%016X + newline)
 *   "cvm"."print_f64"(v0)                     v :      (%.17g + newline)
 *   "cvm"."clock_ns"() -> monotonic ns        : i
 *   "cvm"."memory_size"() -> bytes            : i      (sandbox; 0 in native)
 *   "cvm"."memory_grow"(pages) -> old pages   i : i    (sandbox; -1 on failure
 *                                                      and always in native)
 *   "cvm"."heap_base"() -> first free byte    : i      (sandbox; 0 in native) */
cvm_status cvm_linker_define_stdlib(cvm_linker *lk, cvm_write_fn write, void *write_ctx);

/* ── Instances ───────────────────────────────────────────────────────────── */

typedef struct cvm_config {
    cvm_poll_fn poll;             /* see runtime.h; NULL: armed POLL traps  */
    void *poll_ctx;
    int force_auto_poll;          /* poll at back-edges and entries even if */
                                  /* the module does not ask for it (for    */
                                  /* untrusted code; 01 §10)                */
    cvm_thread_opts thread;       /* defaults for cvm_thread_new(inst, NULL) */
    int aot;                      /* CVM_AOT_AUTO / _OFF / _REQUIRE / _JIT:  */
                                  /* whether to run translated code (aot.h, */
                                  /* the template JIT; runtime.h)           */
} cvm_config;

/* lk and cfg may be NULL. The linker is only read during the call. */
cvm_status cvm_instantiate(cvm_program *p, const cvm_linker *lk, const cvm_config *cfg,
                           cvm_instance **out, cvm_error *err);
/* cvm_instance_free(), cvm_instance_interrupt(), cvm_thread_new() and
 * cvm_thread_free() are declared in runtime.h. */

const cvm_module *cvm_instance_module(const cvm_instance *inst);
cvm_instance     *cvm_thread_instance(const cvm_thread *t);

/* Exported function by name. With CVM_LOOKUP_ANY, also any function by its
 * (debug) name, for tests and tools. */
enum { CVM_LOOKUP_EXPORTS = 0, CVM_LOOKUP_ANY = 1 };
cvm_status cvm_lookup(const cvm_instance *inst, const char *name, uint32_t *func);
cvm_status cvm_lookup_ex(const cvm_instance *inst, const char *name, int how, uint32_t *func);

/* Exported data symbol (CVM_LOOKUP_ANY: any named symbol): its host pointer
 * and its VM address (the value LGA produces). Either out pointer may be NULL. */
cvm_status cvm_lookup_sym(const cvm_instance *inst, const char *name, int how,
                          void **host, uint64_t *vmaddr);

/* Translate a VM address range into a host pointer; NULL if the range is
 * not accessible. Host functions must use this instead of casting their
 * pointer arguments, so that they also work in the sandbox profile.
 * Sandbox: like the ISA, only the low 32 bits of vmaddr count; the whole
 * range must be committed memory (heap or a live thread's stacks). */
void *cvm_host_ptr(const cvm_instance *inst, uint64_t vmaddr, size_t len);

/* Sandbox memory (01 §4.3), all 0 / -1 in the native profile:
 *   cvm_memory_size  committed bytes: [64 KiB, size) is the data segment
 *                    followed by the heap;
 *   cvm_memory_grow  commit `pages` more 64 KiB pages (zeroed); returns the
 *                    old size in pages, or -1 past mem_max or the thread
 *                    stacks at the top of the region;
 *   cvm_heap_base    first byte after the data segment, 16-byte aligned.
 * Memory never shrinks. Thread stacks are not part of the heap. */
uint64_t cvm_memory_size(const cvm_instance *inst);
int64_t  cvm_memory_grow(cvm_instance *inst, uint64_t pages);
uint64_t cvm_heap_base(const cvm_instance *inst);

/* ── Calls ───────────────────────────────────────────────────────────────── */

typedef enum cvm_kind { CVM_I64, CVM_F64, CVM_F32, CVM_V128 } cvm_kind;

typedef struct cvm_val {
    cvm_kind kind;
    union {
        uint64_t i64;
        double f64;
        float f32;
        cvm_v128 v128;
    };
} cvm_val;

#define CVM_I(x)   ((cvm_val){ .kind = CVM_I64, .i64 = (uint64_t)(x) })
#define CVM_D(x)   ((cvm_val){ .kind = CVM_F64, .f64 = (x) })
#define CVM_F(x)   ((cvm_val){ .kind = CVM_F32, .f32 = (x) })

/* Call `func` on thread t.
 *
 * Arguments: I64 values go to a0..a5, the others (F64, F32, V128) to
 * v0..v7, each in order. Values beyond those registers are passed on the
 * stack in argument order (01 §6.1: 8-byte slots, 16-byte aligned slots for
 * V128); the function must declare exactly that many stack-argument bytes.
 * The I64 count and the other count must equal the declared iparams and
 * vparams.
 *
 * Results: the caller sets the kind of each element of results[]; I64
 * elements receive a0, a1 and the others v0, v1, in order. The counts must
 * equal the declared iresults and vresults, except that nresults == 0
 * ignores the results.
 *
 * Returns CVM_OK, CVM_ERR_ARGS (nothing was run) or CVM_TRAPPED (err->trap
 * says where; the thread can be used again). Host functions may call
 * cvm_call on their own thread (re-entrant). */
cvm_status cvm_call(cvm_thread *t, uint32_t func, const cvm_val *args, size_t nargs,
                    cvm_val *results, size_t nresults, cvm_error *err);

/* The same through a function reference (as LFN produces it). */
cvm_status cvm_call_ref(cvm_thread *t, uint64_t fnref, const cvm_val *args, size_t nargs,
                        cvm_val *results, size_t nresults, cvm_error *err);

/* Format a trap the way cvm_call reports it: "trap DIV_ZERO in main +0005". */
void cvm_format_trap(const cvm_instance *inst, const cvm_trap *trap, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
#endif /* CVM_CVM_H */
