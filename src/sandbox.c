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
 * sandbox.c — the sandbox profile (01-architecture.md §4.3, §4.4).
 *
 * Region layout (host addresses; base is a multiple of 4 GiB):
 *
 *   base - 2 GiB   guard, PROT_NONE            ┐
 *   base           [0, 64 KiB) never mapped    │ one reservation
 *                  data segment, then heap     │ (MAP_NORESERVE)
 *                  ... up to mem_size          │
 *                  uncommitted                 │
 *                  thread slots, from the top  │
 *   base + 4 GiB   guard, PROT_NONE            ┘
 *   base + 6 GiB
 *
 * Every VM address is base + (low 32 bits), so no access can leave the
 * reservation: the worst it can do is fault on a PROT_NONE page. Such a
 * fault is turned into a MEM_FAULT trap by a SIGSEGV/SIGBUS handler that
 * siglongjmps back to the innermost cvm__sbx_run of the faulting thread.
 *
 * Thread slots: [guard][alloca stack][guard][data stack], 64 KiB granular,
 * allocated downward from 4 GiB - 64 KiB. Memory growth stops one guard
 * page below the lowest slot. The control stack (cframes) is host memory
 * outside the region, so programs cannot reach return addresses.
 */
#define _GNU_SOURCE               /* MAP_NORESERVE, MAP_ANONYMOUS, REG_RIP */
#define _POSIX_C_SOURCE 200809L   /* sigaction, siginfo_t, sigsetjmp */
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#include "runtime_internal.h"

typedef struct cvm_slot {
    uint64_t lo, size;            /* region offsets */
    uint64_t alloca_sz, stack_sz;
    int used;
    struct cvm_slot *next;
} cvm_slot;

static int sfail(char *err, size_t errlen, const char *fmt, ...) {
    if (err && errlen) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static uint64_t align_up(uint64_t x, uint64_t a) { return (x + a - 1) & ~(a - 1); }

static int commit(cvm_instance *inst, uint64_t off, uint64_t len) {
    return len ? mprotect(inst->mem_base + off, (size_t)len, PROT_READ | PROT_WRITE) : 0;
}

/* Give the pages back to the OS and make them inaccessible again. */
static void decommit(cvm_instance *inst, uint64_t off, uint64_t len) {
    if (!len) return;
    void *p = mmap(inst->mem_base + off, (size_t)len, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    (void)p;
}

/* ── MEM_FAULT: signal handler and recovery point ────────────────────────── */

typedef cvm__fault_frame fault_frame;
_Thread_local cvm__fault_frame *cvm__fault_top;
#define fault_top cvm__fault_top
static struct sigaction old_segv, old_bus;
static pthread_once_t install_once = PTHREAD_ONCE_INIT;

static void on_fault(int sig, siginfo_t *si, void *uc) {
    fault_frame *fr = fault_top;
    uintptr_t a = (uintptr_t)si->si_addr;
    if (fr && a >= fr->lo && a < fr->hi) {
#if defined(__x86_64__) && defined(REG_RIP)
        fr->rip = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
        siglongjmp(fr->jb, 1);    /* SA_NODEFER: no mask to restore */
    }

    /* not ours: hand it on */
    struct sigaction *old = sig == SIGBUS ? &old_bus : &old_segv;
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) { old->sa_sigaction(sig, si, uc); return; }
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
        return;
    }
    /* default action: uninstall and return; the access faults again and
     * the process gets the default behaviour (core dump) */
    signal(sig, SIG_DFL);
}

static void install_handler(void);
void cvm__sbx_install_handler(void) { pthread_once(&install_once, install_handler); }

static void install_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);
}

int cvm__sbx_run(cvm_thread *t, const uint32_t *pc) {
    fault_frame fr;
    fr.rip = 0;
    fr.lo = (uintptr_t)t->inst->reserve;
    fr.hi = fr.lo + t->inst->reserve_len;
    fr.prev = fault_top;
    t->fault_pc = NULL;
    if (sigsetjmp(fr.jb, 0)) {
        fault_top = fr.prev;
        const cvm_cframe *cf = t->cframe_top - 1;
        const cvm_module *m = t->inst->m;
        const uint32_t *start = m->code + m->funcs[cf->func].code_offset;
        t->trap.code = CVM_TRAP_MEM_FAULT;
        t->trap.user = 0;
        t->trap.func = cf->func;
        t->trap.offset = t->fault_pc && t->fault_pc >= start && t->fault_pc < start + m->funcs[cf->func].code_words
                             ? (uint32_t)(t->fault_pc - start) : 0;
        return 1;
    }
    fault_top = &fr;
    int rc = cvm__interp_run(t, pc);
    fault_top = fr.prev;
    return rc;
}

/* ── Region ──────────────────────────────────────────────────────────────── */

int cvm__sbx_init(cvm_instance *inst, char *err, size_t errlen) {
    const cvm_module *m = inst->m;
    pthread_once(&install_once, install_handler);

    if (m->mem_max > 65536) return sfail(err, errlen, "mem_max is %u pages; at most 65536 (4 GiB)", m->mem_max);
    inst->mem_limit = m->mem_max ? (uint64_t)m->mem_max * CVM_SBX_PAGE : CVM_SBX_REGION;
    if ((uint64_t)m->mem_initial * CVM_SBX_PAGE > inst->mem_limit)
        return sfail(err, errlen, "mem_initial (%u pages) exceeds mem_max (%u pages)", m->mem_initial, m->mem_max);

    uint64_t align = m->data_align < 16 ? 16 : m->data_align;
    uint64_t data_off = align_up(CVM_SBX_NULL, align);
    uint64_t data_end = data_off + m->data_total;
    uint64_t initial = align_up(data_end, CVM_SBX_PAGE);
    if ((uint64_t)m->mem_initial * CVM_SBX_PAGE > initial) initial = (uint64_t)m->mem_initial * CVM_SBX_PAGE;
    if (data_end > CVM_SBX_REGION / 2 || initial > inst->mem_limit)
        return sfail(err, errlen, "the data segment (%llu bytes) does not fit in the memory limit",
                     (unsigned long long)m->data_total);

    /* Reserve guard + 4 GiB + guard at a 4 GiB boundary: over-reserve by
     * 4 GiB, then trim both ends. */
    size_t want = (size_t)(CVM_SBX_GUARD + CVM_SBX_REGION + CVM_SBX_GUARD + CVM_SBX_REGION);
    uint8_t *p = mmap(NULL, want, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        return sfail(err, errlen, "cannot reserve address space for the sandbox region: %s", strerror(errno)), -2;
    uintptr_t base = (uintptr_t)align_up((uint64_t)(uintptr_t)p + CVM_SBX_GUARD, CVM_SBX_REGION);
    uint8_t *lo = (uint8_t *)(base - CVM_SBX_GUARD), *hi = (uint8_t *)(base + CVM_SBX_REGION + CVM_SBX_GUARD);
    if (lo > p) munmap(p, (size_t)(lo - p));
    if (p + want > hi) munmap(hi, (size_t)(p + want - hi));
    inst->reserve = lo;
    inst->reserve_len = (size_t)(hi - lo);
    inst->mem_base = (uint8_t *)base;

    if (commit(inst, CVM_SBX_NULL, initial > CVM_SBX_NULL ? initial - CVM_SBX_NULL : 0) != 0)
        return sfail(err, errlen, "cannot commit sandbox memory: %s", strerror(errno)), -2;
    inst->mem_size = initial > CVM_SBX_NULL ? initial : CVM_SBX_NULL;
    inst->stack_floor = CVM_SBX_REGION - CVM_SBX_PAGE;    /* keep sp < 2^32 */
    inst->heap_base = align_up(data_end, 16);

    inst->data = inst->mem_base + data_off;
    inst->data_size = (size_t)m->data_total;
    if (m->data_init) memcpy(inst->data, m->data, (size_t)m->data_init);
    for (size_t i = 0; i < m->nsyms; i++) {
        inst->sym[i] = inst->data + m->syms[i].offset;
        inst->sym_addr[i] = data_off + m->syms[i].offset;
    }
    return 0;
}

void cvm__sbx_free(cvm_instance *inst) {
    for (cvm_slot *s = inst->slots, *n; s; s = n) { n = s->next; free(s); }
    inst->slots = NULL;
    if (inst->reserve) munmap(inst->reserve, inst->reserve_len);
    inst->reserve = NULL;
    inst->mem_base = NULL;
}

/* ── Threads ─────────────────────────────────────────────────────────────── */

int cvm__sbx_thread_alloc(cvm_thread *t, uint64_t stack, uint64_t alloca_sz) {
    cvm_instance *inst = t->inst;
    uint64_t S = align_up(stack ? stack : 1, CVM_SBX_PAGE), A = align_up(alloca_sz ? alloca_sz : 1, CVM_SBX_PAGE);
    if (S > CVM_SBX_REGION / 4 || A > CVM_SBX_REGION / 4) return -1;
    uint64_t size = CVM_SBX_PAGE + A + CVM_SBX_PAGE + S;

    pthread_mutex_lock(&inst->mem_lock);
    cvm_slot *slot = NULL;
    for (cvm_slot *s = inst->slots; s && !slot; s = s->next)
        if (!s->used && s->stack_sz == S && s->alloca_sz == A) slot = s;
    if (!slot) {
        if (inst->stack_floor < size || inst->stack_floor - size < inst->mem_size + CVM_SBX_PAGE) {
            pthread_mutex_unlock(&inst->mem_lock);
            return -1;                                  /* no room between the heap and the slots */
        }
        slot = calloc(1, sizeof *slot);
        if (!slot) { pthread_mutex_unlock(&inst->mem_lock); return -1; }
        slot->lo = inst->stack_floor - size;
        slot->size = size;
        slot->alloca_sz = A;
        slot->stack_sz = S;
        slot->next = inst->slots;
        inst->slots = slot;
        inst->stack_floor = slot->lo;
    }
    uint64_t alloca_lo = slot->lo + CVM_SBX_PAGE, stack_lo = alloca_lo + A + CVM_SBX_PAGE;
    if (commit(inst, alloca_lo, A) != 0 || commit(inst, stack_lo, S) != 0) {
        decommit(inst, alloca_lo, A);
        pthread_mutex_unlock(&inst->mem_lock);
        return -1;
    }
    slot->used = 1;
    pthread_mutex_unlock(&inst->mem_lock);

    t->slot_lo = slot->lo;
    t->slot_size = size;
    t->alloca_base = alloca_lo;
    t->alloca_limit = alloca_lo + A;
    t->stack_lo = stack_lo;
    t->stack_hi = stack_lo + S;
    return 0;
}

void cvm__sbx_thread_free(cvm_thread *t) {
    cvm_instance *inst = t->inst;
    if (!t->slot_size) return;
    pthread_mutex_lock(&inst->mem_lock);
    for (cvm_slot *s = inst->slots; s; s = s->next)
        if (s->lo == t->slot_lo && s->used) {
            decommit(inst, s->lo, s->size);             /* the next owner starts from zeroes */
            s->used = 0;
            break;
        }
    pthread_mutex_unlock(&inst->mem_lock);
    t->slot_size = 0;
}

/* ── Host access and growth ──────────────────────────────────────────────── */

void *cvm__sbx_ptr(cvm_instance *inst, uint64_t off, uint64_t len) {
    off &= 0xFFFFFFFFu;                                 /* the ISA's address rule */
    if (len > CVM_SBX_REGION - off) return NULL;
    void *p = NULL;
    pthread_mutex_lock(&inst->mem_lock);
    if (off >= CVM_SBX_NULL && off + len <= inst->mem_size) {
        p = inst->mem_base + off;
    } else {
        for (cvm_slot *s = inst->slots; s && !p; s = s->next) {
            if (!s->used) continue;
            uint64_t a = s->lo + CVM_SBX_PAGE, st = a + s->alloca_sz + CVM_SBX_PAGE;
            if ((off >= a && off + len <= a + s->alloca_sz) || (off >= st && off + len <= st + s->stack_sz))
                p = inst->mem_base + off;
        }
    }
    pthread_mutex_unlock(&inst->mem_lock);
    return p;
}

int64_t cvm__sbx_grow(cvm_instance *inst, uint64_t pages) {
    pthread_mutex_lock(&inst->mem_lock);
    int64_t old = (int64_t)(inst->mem_size / CVM_SBX_PAGE);
    if (pages > 65536) old = -1;
    else if (pages) {
        uint64_t nsize = inst->mem_size + pages * CVM_SBX_PAGE;
        if (nsize > inst->mem_limit || nsize + CVM_SBX_PAGE > inst->stack_floor ||
            commit(inst, inst->mem_size, nsize - inst->mem_size) != 0)
            old = -1;
        else
            inst->mem_size = nsize;
    }
    pthread_mutex_unlock(&inst->mem_lock);
    return old;
}
