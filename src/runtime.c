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
 * runtime.c — instances, threads, host entry, WAIT/NOTIFY and POLL.
 */
#define _POSIX_C_SOURCE 200809L   /* pthreads, clock_gettime */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cvm/verify.h"
#include "runtime_internal.h"

const char *cvm_trap_name(int code) {
    static const char *const names[] = {
        "UNREACHABLE", "USER", "DIV_ZERO", "MEM_FAULT", "STACK_OVERFLOW", "BAD_FNREF",
        "OVERFLOW", "MISALIGNED_ATOMIC", "INTERRUPTED", "HOST", "BREAK", "BOUNDS",
    };
    return code >= 0 && code < (int)(sizeof names / sizeof names[0]) ? names[code] : "?";
}

static int fail(char *err, size_t errlen, const char *fmt, ...) {
    if (err && errlen) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* ── Instances ───────────────────────────────────────────────────────────── */

typedef struct first_error { char *buf; size_t len; int seen; } first_error;

static void keep_first(void *ctx, const cvm_module *m, uint32_t func, uint32_t off, const char *msg) {
    first_error *fe = ctx;
    if (fe->seen++) return;
    if (func == CVM_VERIFY_MODULE)
        snprintf(fe->buf, fe->len, "verification failed: %s", msg);
    else
        snprintf(fe->buf, fe->len, "verification failed: function '%s' +%04X: %s",
                 m->funcs[func].name ? m->funcs[func].name : "?", (unsigned)off, msg);
}

int cvm__instance_create(const cvm_module *m, int verified, const cvm_host_func *imports,
                         const cvm_instance_opts *opts, cvm_instance **out, char *err, size_t errlen) {
    *out = NULL;
    if (m->profile != CVM_PROFILE_NATIVE && m->profile != CVM_PROFILE_SANDBOX)
        return fail(err, errlen, "unknown profile %u", (unsigned)m->profile);
    for (size_t i = 0; i < m->nsyms; i++)
        if (m->syms[i].flags & CVM_SF_THREAD_LOCAL)
            return fail(err, errlen, "thread-local data symbols are reserved and not supported");

    /* The interpreter relies on every static guarantee: always verify. */
    if (!verified) {
        first_error fe = { err, errlen, 0 };
        cvm_verify_opts vo = { keep_first, &fe, 1, 0 };
        if (cvm_verify(m, &vo, NULL) != 0) return -1;
    }

    cvm_instance *inst = calloc(1, sizeof *inst);
    if (!inst) { fail(err, errlen, "out of memory"); return -2; }
    inst->m = m;
    inst->sandbox = m->profile == CVM_PROFILE_SANDBOX;
    if (pthread_mutex_init(&inst->wait_lock, NULL) != 0) {
        free(inst);
        { fail(err, errlen, "cannot create a mutex"); return -2; }
    }
    if (pthread_mutex_init(&inst->mem_lock, NULL) != 0) {
        pthread_mutex_destroy(&inst->wait_lock);
        free(inst);
        { fail(err, errlen, "cannot create a mutex"); return -2; }
    }
    size_t nf = m->nfuncs ? m->nfuncs : 1;
    size_t ns = m->nsyms ? m->nsyms : 1;
    inst->entry = malloc(nf * sizeof *inst->entry);
    inst->fdesc = malloc(nf * sizeof *inst->fdesc);
    inst->sym = malloc(ns * sizeof *inst->sym);
    inst->sym_addr = malloc(ns * sizeof *inst->sym_addr);
    inst->imports = calloc(m->nimports ? m->nimports : 1, sizeof *inst->imports);
    if (!inst->entry || !inst->fdesc || !inst->sym || !inst->sym_addr || !inst->imports) {
        cvm_instance_free(inst);
        { fail(err, errlen, "out of memory"); return -2; }
    }

    /* data segment: initialized bytes, zeroed BSS, then relocations */
    if (inst->sandbox) {
        int rc = cvm__sbx_init(inst, err, errlen);
        if (rc != 0) { cvm_instance_free(inst); return rc; }
    } else {
        size_t align = m->data_align < 16 ? 16 : m->data_align;
        inst->data_size = (size_t)((m->data_total + align - 1) / align * align);
        if (inst->data_size == 0) inst->data_size = align;
        inst->data = aligned_alloc(align, inst->data_size);
        if (!inst->data) { cvm_instance_free(inst); { fail(err, errlen, "out of memory"); return -2; } }
        memset(inst->data, 0, inst->data_size);
        if (m->data_init) memcpy(inst->data, m->data, (size_t)m->data_init);
        for (size_t i = 0; i < m->nsyms; i++) {
            inst->sym[i] = inst->data + m->syms[i].offset;
            inst->sym_addr[i] = (uint64_t)(uintptr_t)inst->sym[i];
        }
    }

    inst->auto_poll = (m->flags & CVM_MF_AUTO_POLL) || (opts && opts->force_auto_poll);
    int brc = cvm__aot_bind(inst, opts ? opts->aot : CVM_AOT_AUTO, err, errlen);
    if (brc != 0) {
        cvm_instance_free(inst);
        return brc;
    }

    for (size_t i = 0; i < m->nfuncs; i++) {
        inst->entry[i] = m->code + m->funcs[i].code_offset;
        inst->fdesc[i].inst = inst;
        inst->fdesc[i].index = (uint32_t)i;
    }

    for (size_t i = 0; i < m->nrelocs; i++) {
        const cvm_reloc *rl = &m->relocs[i];
        uint64_t slot;
        memcpy(&slot, inst->data + rl->site, 8);     /* the addend */
        if (rl->kind == CVM_RELOC_DATA) slot += inst->sym_addr[rl->target];
        else                            slot += cvm_instance_fnref(inst, rl->target);
        memcpy(inst->data + rl->site, &slot, 8);
    }

    if (m->nimports) memcpy(inst->imports, imports, m->nimports * sizeof *inst->imports);

    if (opts) { inst->poll = opts->poll; inst->poll_ctx = opts->poll_ctx; }
    atomic_init(&inst->poll_armed, 0);
    *out = inst;
    return 0;
}

int cvm_instance_new(const cvm_module *m, const cvm_instance_opts *opts, cvm_instance **out,
                     char *err, size_t errlen) {
    *out = NULL;
    cvm_host_func *imp = calloc(m->nimports ? m->nimports : 1, sizeof *imp);
    if (!imp) return fail(err, errlen, "out of memory");
    for (size_t i = 0; i < m->nimports; i++) {
        const cvm_import *im = &m->imports[i];
        const cvm_host_func *h = NULL;
        for (size_t k = 0; opts && k < opts->nhost && !h; k++)
            if (strcmp(opts->host[k].module, im->module) == 0 && strcmp(opts->host[k].name, im->name) == 0)
                h = &opts->host[k];
        if (!h || !h->fn) {
            free(imp);
            return fail(err, errlen, "unresolved import \"%s\".\"%s\"", im->module, im->name);
        }
        imp[i] = *h;
    }
    int rc = cvm__instance_create(m, 0, imp, opts, out, err, errlen);
    free(imp);
    return rc;
}

void cvm_instance_free(cvm_instance *inst) {
    if (!inst) return;
    for (size_t i = 0; i < inst->nowned; i++) free(inst->owned[i]);
    free(inst->owned);
    if (inst->on_free) inst->on_free(inst->on_free_ctx);
    if (atomic_exchange(&inst->poll_armed, 0)) atomic_fetch_sub(&cvm__aot_poll_any, 1);
    cvm__aot_unbind(inst);
    pthread_mutex_destroy(&inst->wait_lock);
    pthread_mutex_destroy(&inst->mem_lock);
    if (inst->sandbox) cvm__sbx_free(inst);        /* data lives in the region */
    else free(inst->data);
    free(inst->entry);
    free(inst->fdesc);
    free(inst->sym);
    free(inst->sym_addr);
    free(inst->imports);
    free(inst);
}

atomic_int cvm__aot_poll_any;

void cvm_instance_interrupt(cvm_instance *inst) {
    if (!atomic_exchange_explicit(&inst->poll_armed, 1, memory_order_acq_rel))
        atomic_fetch_add_explicit(&cvm__aot_poll_any, 1, memory_order_release);
}

uint32_t cvm__func_at(const cvm_module *m, uint32_t off) {
    size_t lo = 0, hi = m->nfuncs;      /* functions are laid out in order */
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (m->funcs[mid].code_offset <= off) lo = mid; else hi = mid;
    }
    return (uint32_t)lo;
}

void *cvm_instance_sym(const cvm_instance *inst, uint32_t sym) {
    return sym < inst->m->nsyms ? inst->sym[sym] : NULL;
}

uint64_t cvm_instance_fnref(const cvm_instance *inst, uint32_t func) {
    if (func >= inst->m->nfuncs) return 0;
    if (inst->sandbox) return (uint64_t)func + 1;
    if (inst->aot) return cvm__aot_fnref(inst, func);
    return (uint64_t)(uintptr_t)&inst->fdesc[func];
}

int64_t cvm_instance_export(const cvm_instance *inst, const char *name, uint32_t kind) {
    for (size_t i = 0; i < inst->m->nexports; i++)
        if (inst->m->exports[i].kind == kind && strcmp(inst->m->exports[i].name, name) == 0)
            return inst->m->exports[i].index;
    return -1;
}

/* ── Threads ─────────────────────────────────────────────────────────────── */

cvm_thread *cvm_thread_new(cvm_instance *inst, const cvm_thread_opts *opts) {
    const cvm_module *m = inst->m;
    if (!opts) opts = &inst->thread_defaults;
    size_t stack = opts && opts->stack_bytes ? opts->stack_bytes : m->min_stack ? (size_t)m->min_stack * 1024 : 1u << 20;
    size_t alloca_sz = opts && opts->alloca_bytes ? opts->alloca_bytes : m->min_alloca ? (size_t)m->min_alloca * 1024 : 1u << 20;
    size_t frames = opts && opts->max_frames ? opts->max_frames : 65536;
    stack = (stack + 15) & ~(size_t)15;
    alloca_sz = (alloca_sz + 15) & ~(size_t)15;

    cvm_thread *t = aligned_alloc(16, (sizeof *t + 15) & ~(size_t)15);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->inst = inst;
    t->cframes = malloc(frames * sizeof *t->cframes);   /* outside any region */
    if (!t->cframes) { free(t); return NULL; }
    if (inst->sandbox) {
        if (cvm__sbx_thread_alloc(t, stack, alloca_sz) != 0) { cvm_thread_free(t); return NULL; }
    } else {
        uint8_t *mem = aligned_alloc(16, stack + alloca_sz);
        if (!mem) { cvm_thread_free(t); return NULL; }
        t->host_mem = mem;
        t->stack_lo = (uint64_t)(uintptr_t)mem;
        t->stack_hi = t->stack_lo + stack;
        t->alloca_base = t->stack_hi;
        t->alloca_limit = t->alloca_base + alloca_sz;
    }
    t->alloca_ptr = t->alloca_base;
    t->cframe_top = t->cframes;
    t->cframe_end = t->cframes + frames;
    t->r[15] = t->stack_hi;
    t->auto_poll = inst->auto_poll;
    t->trap.code = -1;
    return t;
}

void cvm_thread_free(cvm_thread *t) {
    if (!t) return;
    if (t->inst->sandbox) cvm__sbx_thread_free(t);
    cvm__aot_thread_free(t);
    free(t->host_mem);
    free(t->cframes);
    free(t);
}

/* ── Host → VM ───────────────────────────────────────────────────────────── */

static int host_trap(cvm_thread *t, int code, uint32_t func) {
    t->trap.code = code;
    t->trap.user = 0;
    t->trap.func = func;
    t->trap.offset = 0;
    return 1;
}

int cvm_invoke(cvm_thread *t, uint32_t func) {
    const cvm_instance *inst = t->inst;
    if (func >= inst->m->nfuncs) return host_trap(t, CVM_TRAP_BAD_FNREF, func);
    if (t->cframe_top == t->cframe_end) return host_trap(t, CVM_TRAP_STACK_OVERFLOW, func);

    /* The host is a caller like any other: s0-s5 and sp survive the call,
     * even when it traps and the frames in between are discarded. */
    uint64_t saved[7];
    memcpy(saved, &t->r[9], sizeof saved);
    uint64_t alloca_saved = t->alloca_ptr;
    const uint32_t *fault_pc_saved = t->fault_pc;     /* a nested call must not change the caller's */
    cvm_cframe *base = t->cframe_top;

    cvm_cframe *cf = t->cframe_top++;
    cf->ret_pc = NULL;
    cf->entry_sp = t->r[15];
    cf->alloca_mark = t->alloca_ptr;
    cf->func = func;
    cf->mask = 0;
    cf->entered = 0;
    t->trap.code = -1;

    int rc;
    if (t->auto_poll && cvm__poll(t)) rc = host_trap(t, CVM_TRAP_INTERRUPTED, func);
    else if (inst->aot) rc = cvm__aot_run(t, func);
    else if (inst->sandbox) rc = cvm__sbx_run(t, inst->entry[func]);
    else rc = cvm__interp_run(t, inst->entry[func]);
    t->fault_pc = fault_pc_saved;
    if (rc) {
        t->cframe_top = base;
        memcpy(&t->r[9], saved, sizeof saved);
        t->alloca_ptr = alloca_saved;
    }
    return rc;
}

int cvm_invoke_ref(cvm_thread *t, uint64_t fnref) {
    int64_t f = cvm__fnref_func(t->inst, fnref);
    if (f < 0) return host_trap(t, CVM_TRAP_BAD_FNREF, 0);
    return cvm_invoke(t, (uint32_t)f);
}

/* ── POLL ────────────────────────────────────────────────────────────────── */

int cvm__poll_slow(cvm_thread *t) {
    cvm_instance *inst = t->inst;
    if (!atomic_exchange_explicit(&inst->poll_armed, 0, memory_order_acq_rel)) return 0;
    atomic_fetch_sub_explicit(&cvm__aot_poll_any, 1, memory_order_relaxed);
    if (inst->poll) return inst->poll(t, inst->poll_ctx) != 0;
    return 1;
}

/* ── WAIT / NOTIFY (01 §5.3) ─────────────────────────────────────────────── */

uint64_t cvm__wait(cvm_instance *inst, uint64_t addr, uint32_t expect, int64_t timeout_ns) {
    pthread_mutex_lock(&inst->wait_lock);
    uint32_t cur = __atomic_load_n((const uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST);
    if (cur != expect) {
        pthread_mutex_unlock(&inst->wait_lock);
        return 1;
    }
    cvm_waiter me;
    memset(&me, 0, sizeof me);
    me.addr = addr;
    me.next = inst->waiters;
    pthread_cond_init(&me.cv, NULL);
    inst->waiters = &me;

    struct timespec deadline = { 0, 0 };
    if (timeout_ns >= 0) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += (time_t)(timeout_ns / 1000000000);
        deadline.tv_nsec += (long)(timeout_ns % 1000000000);
        if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
    }
    int timed_out = 0;
    while (!me.woken && !timed_out) {
        if (timeout_ns < 0) pthread_cond_wait(&me.cv, &inst->wait_lock);
        else if (pthread_cond_timedwait(&me.cv, &inst->wait_lock, &deadline) == ETIMEDOUT) timed_out = 1;
    }
    for (cvm_waiter **p = &inst->waiters; *p; p = &(*p)->next)
        if (*p == &me) { *p = me.next; break; }
    pthread_mutex_unlock(&inst->wait_lock);
    pthread_cond_destroy(&me.cv);
    return me.woken ? 0 : 2;
}

uint64_t cvm__notify(cvm_instance *inst, uint64_t addr, uint64_t count) {
    uint64_t n = 0;
    pthread_mutex_lock(&inst->wait_lock);
    for (cvm_waiter *w = inst->waiters; w && n < count; w = w->next)
        if (w->addr == addr && !w->woken) {
            w->woken = 1;
            pthread_cond_signal(&w->cv);
            n++;
        }
    pthread_mutex_unlock(&inst->wait_lock);
    return n;
}
