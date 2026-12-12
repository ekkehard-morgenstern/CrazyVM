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
 * runtime_internal.h — structures shared by runtime.c and interp.c.
 */
#ifndef CVM_RUNTIME_INTERNAL_H
#define CVM_RUNTIME_INTERNAL_H

#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>

#include "cvm/runtime.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "CVM-64 memory is little-endian; the native-profile interpreter needs a little-endian host"
#endif

/* One activation on the thread's control stack (06 §3.4). Program code
 * cannot address it, so return addresses cannot be corrupted. */
struct cvm_cframe {
    const uint32_t *ret_pc;       /* NULL: return to the host (cvm_invoke)      */
    uint64_t entry_sp;            /* sp at function entry = caller's sp (ARGP)  */
    uint64_t alloca_mark;         /* alloca pointer to restore on RET / TCALL   */
    uint64_t saved[6];            /* s0-s5 saved by ENTER (only those in mask)  */
    uint32_t func;
    uint8_t  mask;                /* ENTER save mask                            */
    uint8_t  entered;             /* frame state                                */
};

/* Function references (native profile) point at one of these. */
typedef struct cvm_fdesc {
    const cvm_instance *inst;
    uint32_t index;
} cvm_fdesc;

typedef struct cvm_waiter {
    uint64_t addr;
    pthread_cond_t cv;
    int woken;
    struct cvm_waiter *next;
} cvm_waiter;

struct cvm_instance {
    const cvm_module *m;
    const uint32_t **entry;       /* code pointer per function                  */
    cvm_fdesc *fdesc;             /* per function: what fnrefs point to         */
    uint8_t *data;                /* data segment                               */
    size_t data_size;
    uint8_t **sym;                /* host address per data symbol               */
    uint64_t *sym_addr;           /* VM address per data symbol (what LGA gives) */
    cvm_host_func *imports;       /* resolved host function per import          */
    cvm_poll_fn poll;
    void *poll_ctx;
    atomic_int poll_armed;
    int auto_poll;
    pthread_mutex_t wait_lock;    /* WAIT / NOTIFY                              */
    cvm_waiter *waiters;
    cvm_thread_opts thread_defaults; /* used when cvm_thread_new gets no opts   */
    void (*on_free)(void *);      /* embedding layer: release the program       */
    void *on_free_ctx;
    void **owned;                 /* embedding layer: host contexts to free     */
    size_t nowned;

    /* ── Translated code (aot.c) ── */
    const struct cvm_aot_image *aot;  /* NULL: interpreted                    */
    struct cvm_aot_image *jit;    /* the image, when the JIT made it (owned)   */
    void *vtb;                    /* sandbox: function table below the region  */
    size_t vtb_len;

    /* ── Sandbox profile (01 §4.3/4.4) ── */
    int sandbox;
    uint8_t *mem_base;            /* region base, 4 GiB aligned (NULL: native)  */
    void *reserve;                /* the whole reservation, guards included     */
    size_t reserve_len;
    pthread_mutex_t mem_lock;     /* everything below                           */
    uint64_t mem_size;            /* committed: [CVM_SBX_NULL, mem_size)        */
    uint64_t mem_limit;           /* the module's mem_max in bytes              */
    uint64_t heap_base;           /* first byte after the data segment          */
    uint64_t stack_floor;         /* lowest thread slot; memory stays below     */
    struct cvm_slot *slots;       /* thread slots, free and used                */
};

/* ── Sandbox (sandbox.c) ── */

#define CVM_SBX_REGION  (UINT64_C(1) << 32)
#define CVM_SBX_GUARD   (UINT64_C(2) << 30)      /* 2 GiB on each side          */
#define CVM_SBX_PAGE    (UINT64_C(64) << 10)     /* memory is managed in 64 KiB */
#define CVM_SBX_NULL    CVM_SBX_PAGE             /* [0, 64 KiB) is never mapped */

/* Reserve the region, commit the initial memory, place and copy the data
 * segment (sets data/sym/sym_addr/heap_base). 0, or -1 with err. */
int  cvm__sbx_init(cvm_instance *inst, char *err, size_t errlen);
void cvm__sbx_free(cvm_instance *inst);
/* Thread stacks inside the region: 0 or -1. */
int  cvm__sbx_thread_alloc(cvm_thread *t, uint64_t stack, uint64_t alloca_sz);
void cvm__sbx_thread_free(cvm_thread *t);
/* Host pointer for [off, off+len) if all of it is committed, else NULL. */
void *cvm__sbx_ptr(cvm_instance *inst, uint64_t off, uint64_t len);
/* Grow committed memory by `pages` 64 KiB pages: old size in pages, or -1. */
int64_t cvm__sbx_grow(cvm_instance *inst, uint64_t pages);
/* Run the interpreter with MEM_FAULT recovery: like cvm__interp_run. */
int  cvm__sbx_run(cvm_thread *t, const uint32_t *pc);
/* Make sure the SIGSEGV/SIGBUS handler is installed. */
void cvm__sbx_install_handler(void);

/* Recovery points, innermost first, per thread. A fault on an address in
 * [lo, hi) siglongjmps to the innermost frame with value 1 (rip = the
 * faulting instruction); translated code's explicit traps use value 2. */
typedef struct cvm__fault_frame {
    sigjmp_buf jb;
    uintptr_t lo, hi;
    uintptr_t rip;
    struct cvm__fault_frame *prev;
} cvm__fault_frame;
extern _Thread_local cvm__fault_frame *cvm__fault_top;

/* ── Translated code (aot.c) ── */

/* Bind a registered image to a new instance (after its memory exists,
 * before relocations), or with CVM_AOT_JIT compile one: 0; -3 with err
 * when CVM_AOT_REQUIRE finds no image or the JIT cannot run; -2 when
 * setting it up fails. */
int  cvm__aot_bind(cvm_instance *inst, int mode, char *err, size_t errlen);
void cvm__aot_unbind(cvm_instance *inst);
/* Run function `func` in translated code: like cvm__interp_run. */
int  cvm__aot_run(cvm_thread *t, uint32_t func);
void cvm__aot_thread_free(cvm_thread *t);
/* Function reference of an instance running translated native code. */
uint64_t cvm__aot_fnref(const cvm_instance *inst, uint32_t func);
int64_t  cvm__aot_fnref_func(const cvm_instance *inst, uint64_t ref);

/* The template JIT (jit.c): compile a module into an image like a linked
 * one; 0, or nonzero with a message. */
int  cvm__jit_compile(const cvm_module *m, int auto_poll, struct cvm_aot_image **out, char *err, size_t errlen);
void cvm__jit_free(struct cvm_aot_image *img);
/* The offset of the TLS block from the thread pointer (local-exec). */
intptr_t cvm__aot_tls_tpoff(void);

/* Execute the one instruction at pc (translated code's fallback). */
int cvm__interp_step(cvm_thread *t, const uint32_t *pc);
/* The function containing module word offset `off`. */
uint32_t cvm__func_at(const cvm_module *m, uint32_t off);

/* Number of instances with an armed poll: translated code checks this one
 * global word and asks the runtime only when it is nonzero. */
extern atomic_int cvm__aot_poll_any;

/* Create an instance. `imports` holds the resolved host function of every
 * import (m->nimports entries, copied). `verified` skips the verifier for
 * modules that the caller has already verified. Returns 0, or with a message
 * in err: -1 (the module cannot be instantiated), -2 (out of resources) or
 * -3 (translated code was required, but no matching image is linked in). */
int cvm__instance_create(const cvm_module *m, int verified, const cvm_host_func *imports,
                         const cvm_instance_opts *opts, cvm_instance **out, char *err, size_t errlen);

/* Run from pc (an entry point) until the frame on top of the control stack
 * returns to the host: 0 = returned, 1 = trapped (t->trap filled in). */
int cvm__interp_run(cvm_thread *t, const uint32_t *pc);

/* Function index for a fnref of this instance, or -1. Sandbox fnrefs are
 * function index + 1, so that 0 is never a function. */
static inline int64_t cvm__fnref_func(const cvm_instance *inst, uint64_t ref) {
    if (inst->sandbox) return ref - 1 < (uint64_t)inst->m->nfuncs ? (int64_t)(ref - 1) : -1;
    if (inst->aot) return cvm__aot_fnref_func(inst, ref);
    uintptr_t base = (uintptr_t)inst->fdesc, p = (uintptr_t)ref;
    size_t n = inst->m->nfuncs;
    if (p < base || p >= base + n * sizeof(cvm_fdesc) || (p - base) % sizeof(cvm_fdesc)) return -1;
    return (int64_t)((p - base) / sizeof(cvm_fdesc));
}

/* POLL: 0 = continue, 1 = trap INTERRUPTED. */
int cvm__poll_slow(cvm_thread *t);
static inline int cvm__poll(cvm_thread *t) {
    if (!atomic_load_explicit(&t->inst->poll_armed, memory_order_relaxed)) return 0;
    return cvm__poll_slow(t);
}

/* WAIT: 0 = woken, 1 = value mismatch, 2 = timeout. NOTIFY: number woken. */
uint64_t cvm__wait(cvm_instance *inst, uint64_t addr, uint32_t expect, int64_t timeout_ns);
uint64_t cvm__notify(cvm_instance *inst, uint64_t addr, uint64_t count);

#endif
