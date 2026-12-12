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
 * aot.c — running translated code (cvm2asm output, aot.h).
 *
 * Translated objects register a cvm_aot_image at start-up. An instance
 * whose module matches one (build ID, profile, auto-poll) runs it: entry
 * goes through an assembly stub (aot_x86_64.S) that loads the VM registers
 * from the thread and calls the function's native code; whatever the code
 * cannot do itself (host calls, polls that fire, traps, instructions
 * without a template) it asks for with a "service call" (CVM_SVC_*), which
 * stores the VM registers in the thread and runs cvm__aot_service on the
 * host stack.
 *
 * Traps and MEM_FAULT unwind with siglongjmp to the cvm__aot_run that
 * entered the VM, using the same recovery frames as the sandboxed
 * interpreter (sandbox.c): a fault inside translated code is located with
 * the image's pc map.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/aot.h"
#include "cvm/opcodes.h"
#include "aot_abi.h"
#include "runtime_internal.h"

#if defined(__x86_64__) && defined(__linux__)
#define CVM_AOT_SUPPORTED 1
#include <asm/prctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

/* ── The thread-local block (layout: aot_abi.h) ──────────────────────────── */

typedef struct cvm_aot_tls {
    uint64_t s5, alloca, stklo, ctllo;
    uint64_t *syms;
    cvm_thread *thread;
    uint64_t hostsp, vmsp;
    uint32_t arg, op;
    uint64_t target, tmp;
} cvm_aot_tls;

_Static_assert(offsetof(cvm_aot_tls, s5) == TLS_S5, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, alloca) == TLS_ALLOCA, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, stklo) == TLS_STKLO, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, ctllo) == TLS_CTLLO, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, syms) == TLS_SYMS, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, thread) == TLS_THREAD, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, hostsp) == TLS_HOSTSP, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, vmsp) == TLS_VMSP, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, arg) == TLS_ARG, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, op) == TLS_OP, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, target) == TLS_TARGET, "TLS layout");
_Static_assert(offsetof(cvm_aot_tls, tmp) == TLS_TMP, "TLS layout");
_Static_assert(sizeof(cvm_aot_tls) == TLS_SIZE, "TLS layout");
_Static_assert(offsetof(cvm_thread, r) == THR_R, "thread layout");
_Static_assert(offsetof(cvm_thread, v) == THR_V, "thread layout");

__thread cvm_aot_tls cvm__aot_tls __attribute__((tls_model("initial-exec")));

/* ── Registry ────────────────────────────────────────────────────────────── */

static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
static cvm_aot_image *registry;

void cvm_aot_register(cvm_aot_image *img) {
    if (img->magic != CVM_AOT_MAGIC || img->abi != CVM_AOT_ABI_VERSION) return;   /* stale object */
    pthread_mutex_lock(&reg_lock);
    img->next = registry;
    registry = img;
    pthread_mutex_unlock(&reg_lock);
}

static int bfail(int rc, char *err, size_t errlen, const char *msg) {
    if (err && errlen) snprintf(err, errlen, "%s", msg);
    return rc;
}

uint64_t cvm__aot_fnref(const cvm_instance *inst, uint32_t func) {
    return (uint64_t)(uintptr_t)inst->aot->entries[func];
}

int64_t cvm__aot_fnref_func(const cvm_instance *inst, uint64_t ref) {
    for (uint32_t i = 0; i < inst->aot->nfuncs; i++)
        if ((uint64_t)(uintptr_t)inst->aot->entries[i] == ref) return i;
    return -1;
}

#ifndef CVM_AOT_SUPPORTED

int cvm__aot_bind(cvm_instance *inst, int mode, char *err, size_t errlen) {
    (void)inst;
    if (mode != CVM_AOT_REQUIRE && mode != CVM_AOT_JIT) return 0;
    return bfail(-3, err, errlen, "translated code needs x86-64 Linux");
}
intptr_t cvm__aot_tls_tpoff(void) { return 0; }
void cvm__aot_unbind(cvm_instance *inst) { (void)inst; }
int cvm__aot_run(cvm_thread *t, uint32_t func) { (void)t; (void)func; return 1; }
void cvm__aot_thread_free(cvm_thread *t) { (void)t; }

#else

void cvm__aot_enter_nat(uint64_t vmsp);
void cvm__aot_enter_sbx(uint64_t vmsp);
void cvm__aot_service(void);

static int set_gs(uint64_t base) { return (int)syscall(SYS_arch_prctl, ARCH_SET_GS, base); }
static uint64_t get_gs(void) {
    unsigned long v = 0;
    syscall(SYS_arch_prctl, ARCH_GET_GS, &v);
    return v;
}

int cvm__aot_bind(cvm_instance *inst, int mode, char *err, size_t errlen) {
    if (mode == CVM_AOT_OFF) return 0;
    pthread_mutex_lock(&reg_lock);
    cvm_aot_image *list = registry;
    pthread_mutex_unlock(&reg_lock);
    if (!list && mode == CVM_AOT_AUTO) return 0;
    if (mode < CVM_AOT_AUTO || mode > CVM_AOT_JIT) return bfail(-3, err, errlen, "unknown CVM_AOT_ mode");

    const cvm_module *m = inst->m;
    uint8_t id[16];
    if (list && cvm_aot_module_id(m, -1, id) != 0) return bfail(-2, err, errlen, "out of memory");
    const cvm_aot_image *img = NULL;
    for (cvm_aot_image *p = list; p && !img; p = p->next)
        if (!memcmp(p->module_id, id, 16) && p->profile == m->profile && p->nfuncs == m->nfuncs
            && !(p->flags & CVM_AOT_IMG_AUTO_POLL) == !inst->auto_poll)
            img = p;
    if (!img && mode == CVM_AOT_JIT) {
        cvm_aot_image *j;
        if (cvm__jit_compile(m, inst->auto_poll, &j, err, errlen) != 0) return -3;
        inst->jit = j;
        img = j;
    }
    if (!img) {
        if (mode != CVM_AOT_REQUIRE) return 0;
        if (err && errlen)
            snprintf(err, errlen, "no translated code is linked in for this module (%s profile%s)",
                     m->profile ? "sandbox" : "native", inst->auto_poll ? ", auto-poll" : "");
        return -3;
    }

    if (inst->sandbox) {
        /* the function table, read-only, just below the region (05 §5.2) */
        size_t len = ((size_t)(m->nfuncs + 1) * 8 + CVM_AOT_VTB_ALIGN - 1) / CVM_AOT_VTB_ALIGN * CVM_AOT_VTB_ALIGN;
        uint64_t *vtb = (uint64_t *)(inst->mem_base - len);
        if (mprotect(vtb, len, PROT_READ | PROT_WRITE) != 0) return bfail(-2, err, errlen, "cannot map the function table");
        vtb[0] = 0;
        for (size_t i = 0; i < m->nfuncs; i++) vtb[i + 1] = (uint64_t)(uintptr_t)img->entries[i];
        mprotect(vtb, len, PROT_READ);
        inst->vtb = vtb;
        inst->vtb_len = len;
        /* the gs base must be settable */
        uint64_t old = get_gs();
        if (set_gs((uint64_t)(uintptr_t)inst->mem_base) != 0) return bfail(-2, err, errlen, "cannot set the gs base");
        set_gs(old);
        cvm__sbx_install_handler();
    }
    inst->aot = img;
    return 0;
}

void cvm__aot_unbind(cvm_instance *inst) {
    if (inst->vtb) mprotect(inst->vtb, inst->vtb_len, PROT_NONE);
    inst->vtb = NULL;
    inst->aot = NULL;
    cvm__jit_free(inst->jit);
    inst->jit = NULL;
}

intptr_t cvm__aot_tls_tpoff(void) {
    uintptr_t tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    return (intptr_t)((uintptr_t)&cvm__aot_tls - tp);
}

void cvm__aot_thread_free(cvm_thread *t) {
    if (t->ctl_mem) munmap(t->ctl_mem, t->ctl_size);
    t->ctl_mem = NULL;
}

/* ── Traps ───────────────────────────────────────────────────────────────── */

__attribute__((noreturn)) static void unwind(void) {
    siglongjmp(cvm__fault_top->jb, 2);
}

__attribute__((noreturn)) static void trap_at(cvm_thread *t, int code, uint32_t user, uint32_t off) {
    const cvm_module *m = t->inst->m;
    uint32_t f = cvm__func_at(m, off);
    t->trap.code = code;
    t->trap.user = user;
    t->trap.func = f;
    t->trap.offset = off - m->funcs[f].code_offset;
    unwind();
}

/* Where a MEM_FAULT happened: in translated code (pc map) or in C code
 * that recorded the instruction (stepped instructions, host calls). */
static void fault_location(cvm_thread *t, uintptr_t rip, uint32_t func) {
    const cvm_aot_image *img = t->inst->aot;
    const cvm_module *m = t->inst->m;
    int have = 0;
    uint32_t off = 0;
    if (rip >= (uintptr_t)img->code_start && rip < (uintptr_t)img->code_end && img->npcmap) {
        uint32_t h = (uint32_t)(rip - (uintptr_t)img->code_start);
        size_t lo = 0, hi = img->npcmap;
        while (hi - lo > 1) {
            size_t mid = (lo + hi) / 2;
            if (img->pcmap[2 * mid] <= h) lo = mid; else hi = mid;
        }
        off = img->pcmap[2 * lo + 1];
        have = 1;
    } else if (t->fault_pc) {
        off = (uint32_t)(t->fault_pc - m->code);
        have = 1;
    }
    t->trap.code = CVM_TRAP_MEM_FAULT;
    t->trap.user = 0;
    if (have) {
        t->trap.func = cvm__func_at(m, off);
        t->trap.offset = off - m->funcs[t->trap.func].code_offset;
    } else {
        t->trap.func = func;
        t->trap.offset = 0;
    }
}

/* ── Service calls from translated code ──────────────────────────────────── */

void cvm__aot_service(void) {
    cvm_aot_tls *tl = &cvm__aot_tls;
    cvm_thread *t = tl->thread;
    cvm_instance *inst = t->inst;
    const cvm_module *m = inst->m;
    uint32_t off = tl->arg, op = tl->op;
    const uint32_t *pc = m->code + off;
    uint64_t sp = t->r[15];

    if (inst->sandbox) t->r[14] = tl->s5;
    else if (op & CVM_SVC_NOT_ENTERED) t->r[15] += 8;      /* the return address is not VM stack */
    t->alloca_ptr = tl->alloca;

    switch (op & 0xFF) {
    case CVM_SVC_STEP:
        if (cvm__interp_step(t, pc)) unwind();
        break;
    case CVM_SVC_POLL:
        if (cvm__poll(t)) trap_at(t, CVM_TRAP_INTERRUPTED, 0, off);
        break;
    case CVM_SVC_HCALL: {
        const cvm_host_func *h = &inst->imports[cvm_uimm24(*pc)];
        uint64_t ctl = t->ctl_sp;
        const uint32_t *fpc = t->fault_pc;
        /* A nested entry must start below the words this call occupies. */
        uint64_t below = (tl->vmsp - 128) & ~(uint64_t)15;
        if (inst->sandbox) t->ctl_sp = below; else t->r[15] = below;
        t->fault_pc = pc;                    /* a region fault in host code is reported here */
        int rc = h->fn(t, h->ctx);
        t->fault_pc = fpc;
        t->ctl_sp = ctl;
        if (rc) trap_at(t, CVM_TRAP_HOST, (uint32_t)rc, off);
        break;
    }
    case CVM_SVC_TRAP: {
        int code = (int)((op >> 8) & 0xFF);
        uint32_t user = (code == CVM_TRAP_USER || code == CVM_TRAP_BREAK) ? cvm_uimm24(*pc) : 0;
        trap_at(t, code, user, off);
    }
    default:
        trap_at(t, CVM_TRAP_UNREACHABLE, 0, off);
    }

    t->r[15] = sp;
    tl->alloca = t->alloca_ptr;
    if (inst->sandbox) tl->s5 = t->r[14];
}

/* ── Entry ───────────────────────────────────────────────────────────────── */

int cvm__aot_run(cvm_thread *t, uint32_t func) {
    cvm_instance *inst = t->inst;
    const cvm_aot_image *img = inst->aot;
    cvm_aot_tls *tl = &cvm__aot_tls;

    if (inst->sandbox && !t->ctl_mem) {
        size_t frames = (size_t)(t->cframe_end - t->cframes);
        size_t size = frames * 64 < (64u << 10) ? (64u << 10) : frames * 64;
        void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) {
            t->trap = (cvm_trap){ CVM_TRAP_STACK_OVERFLOW, 0, func, 0 };
            return 1;
        }
        t->ctl_mem = p;
        t->ctl_size = size;
        t->ctl_sp = (uint64_t)(uintptr_t)p + size;
    }

    cvm_aot_tls saved = *tl;
    volatile uint64_t gs_old = 0;
    if (inst->sandbox) {
        gs_old = get_gs();
        set_gs((uint64_t)(uintptr_t)inst->mem_base);
    }

    cvm__fault_frame fr;
    fr.lo = inst->sandbox ? (uintptr_t)inst->reserve : 0;
    fr.hi = inst->sandbox ? fr.lo + inst->reserve_len : 0;
    fr.rip = 0;
    fr.prev = cvm__fault_top;
    const uint32_t *fault_pc_saved = t->fault_pc;
    t->fault_pc = NULL;

    volatile int rc = 0;
    int j = sigsetjmp(fr.jb, 0);
    if (j == 0) {
        cvm__fault_top = &fr;
        tl->s5 = t->r[14];
        tl->alloca = t->alloca_ptr;
        tl->stklo = inst->sandbox ? t->stack_lo : t->stack_lo + 256;   /* native: room for pushes */
        tl->ctllo = inst->sandbox ? (uint64_t)(uintptr_t)t->ctl_mem + 1024 : 0;
        tl->syms = inst->sym_addr;
        tl->thread = t;
        tl->target = (uint64_t)(uintptr_t)img->entries[func];
        if (inst->sandbox) cvm__aot_enter_sbx(t->ctl_sp);
        else cvm__aot_enter_nat(t->r[15]);
        if (inst->sandbox) t->r[14] = tl->s5;
        t->alloca_ptr = tl->alloca;
        t->cframe_top--;                     /* the activation cvm_invoke pushed */
    } else {
        rc = 1;
        if (j == 1) fault_location(t, fr.rip, func);
    }
    cvm__fault_top = fr.prev;
    t->fault_pc = fault_pc_saved;
    *tl = saved;
    if (inst->sandbox) set_gs(gs_old);
    return rc;
}

#endif
