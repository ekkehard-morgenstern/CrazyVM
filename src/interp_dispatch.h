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
 * interp_dispatch.h — the handlers and dispatch for one memory profile.
 * interp.c includes it twice: CVM_SBX 0 (native) and 1 (sandbox), with
 * SFX(name) appending the profile suffix to every handler and table, so
 * neither profile pays for the other's address translation.
 *
 * Handlers get the region base in a register (mb; NULL in the native
 * profile). In the sandbox, every access first records pc in t->fault_pc:
 * a fault on an uncommitted page then reports the exact instruction.
 */

#if CVM_SBX
#  define NOTE_PC() (t->fault_pc = pc)
#  define HA_(a) ((void *)(mb + (uint32_t)(a)))      /* without NOTE_PC */
#  define HA(a) (NOTE_PC(), HA_(a))
#  define FNREF_FUNC(x) ((x) - 1 < (uint64_t)t->inst->m->nfuncs ? (int64_t)((x) - 1) : (int64_t)-1)
#else
#  define NOTE_PC() ((void)0)
#  define HA_(a) ((void *)(uintptr_t)(a))
#  define HA(a) HA_(a)
#  define FNREF_FUNC(x) cvm__fnref_func(t->inst, (x))
#endif
#define LD8(a)  ld8(HA(a))
#define LD16(a) ld16(HA(a))
#define LD32(a) ld32(HA(a))
#define LD64(a) ld64(HA(a))
#define ST8(a, v)  st8(HA(a), (v))
#define ST16(a, v) st16(HA(a), (v))
#define ST32(a, v) st32(HA(a), (v))
#define ST64(a, v) st64(HA(a), (v))

#ifdef CVM_INTERP_TAILCALL

static const handler_fn SFX(dispatch_table)[256];

#define OP(NAME) static int SFX(op_##NAME)(cvm_thread *t, const uint32_t *pc, UNUSED_ uint64_t *r, \
                                           UNUSED_ uint32_t w, UNUSED_ uint8_t *mb)
#define DISPATCH() do { \
    uint32_t nw_ = *pc; \
    __attribute__((musttail)) return SFX(dispatch_table)[nw_ & 0xFF](t, pc, r, nw_, mb); \
} while (0)
#define NEXT(n) do { pc += (n); DISPATCH(); } while (0)

/* Auto-poll check before dispatching pc (a branch target or function entry). */
__attribute__((noinline, cold))
static int SFX(op_poll_dispatch)(cvm_thread *t, const uint32_t *pc, uint64_t *r, uint32_t w, uint8_t *mb);
#define POLL_DISPATCH() do { __attribute__((musttail)) return SFX(op_poll_dispatch)(t, pc, r, w, mb); } while (0)

#include "interp_ops.h"

static int SFX(op_poll_dispatch)(cvm_thread *t, const uint32_t *pc, uint64_t *r, UNUSED_ uint32_t w, uint8_t *mb) {
    if (cvm__poll(t)) TRAP(CVM_TRAP_INTERRUPTED, 0);
    DISPATCH();
}

static int SFX(op_bad)(cvm_thread *t, const uint32_t *pc, uint64_t *r, uint32_t w, uint8_t *mb) {
    (void)r; (void)w; (void)mb;
    TRAP(CVM_TRAP_UNREACHABLE, 0);   /* unreachable for verified code */
}

static const handler_fn SFX(dispatch_table)[256] = {
#define CVM_OP(ID, mnem, op, fmt, words, tmpl, flags) [op] = SFX(op_##ID),
#define CVM_RESERVED(op) [op] = SFX(op_bad),
#define CVM_PRIVATE(op) [op] = SFX(op_bad),
#include "cvm/opcodes.def"
};

static int SFX(run)(cvm_thread *t, const uint32_t *pc) {
    return SFX(dispatch_table)[*pc & 0xFF](t, pc, t->r, *pc, t->inst->mem_base);
}

#else  /* switch dispatch */

#define OP(NAME) case CVM_OP_##NAME:
#define DISPATCH() goto dispatch
#define NEXT(n) do { pc += (n); goto dispatch; } while (0)
#define POLL_DISPATCH() do { if (cvm__poll(t)) TRAP(CVM_TRAP_INTERRUPTED, 0); goto dispatch; } while (0)

static int SFX(run)(cvm_thread *t, const uint32_t *pc) {
    uint64_t *r = t->r;
    uint8_t *mb = t->inst->mem_base;
    (void)mb;
    uint32_t w;
dispatch:
    w = *pc;
    switch (w & 0xFF) {
#include "interp_ops.h"
    default:
        TRAP(CVM_TRAP_UNREACHABLE, 0);   /* unreachable for verified code */
    }
}

#endif

/* Single step, for translated code that leaves an instruction to the
 * interpreter (aot.c): runs the one instruction at pc on t->r / t->v.
 * 0 = done, 1 = trapped. Never used for control flow, frames or calls,
 * which translated code always handles itself (those return 2). */
#undef OP
#undef DISPATCH
#undef NEXT
#undef POLL_DISPATCH
#undef TRAP
#define OP(NAME) case CVM_OP_##NAME:
#define DISPATCH() return 2
#define NEXT(n) return 0
#define POLL_DISPATCH() return 2
#define TRAP(code, user) return step_trap(t, pc, (code), (user))

static int SFX(step)(cvm_thread *t, const uint32_t *pc) {
    uint64_t *r = t->r;
    uint8_t *mb = t->inst->mem_base;
    (void)mb;
    uint32_t w = *pc;
    switch (w & 0xFF) {
#include "interp_ops.h"
    default:
        TRAP(CVM_TRAP_UNREACHABLE, 0);
    }
}

#undef TRAP
#define TRAP(code, user) return trap_at(t, pc, (code), (user))
#undef OP
#undef DISPATCH
#undef NEXT
#undef POLL_DISPATCH
#undef NOTE_PC
#undef HA
#undef HA_
#undef FNREF_FUNC
#undef LD8
#undef LD16
#undef LD32
#undef LD64
#undef ST8
#undef ST16
#undef ST32
#undef ST64
