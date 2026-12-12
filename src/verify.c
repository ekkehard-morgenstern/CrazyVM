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
 * verify.c — the CVM-64 load-time verifier.
 *
 * Per function:
 *   1. Decode pass: decode every instruction linearly; check state-independent
 *      rules (valid encoding, sp never written, LDP registers distinct, table
 *      indices in range, no unsupported extensions); collect facts.
 *   2. Control-flow pass: every branch / jump-table target is an instruction
 *      start inside the function; no instruction can fall off the end.
 *   3. Frame-state pass: worklist from the entry with state {not entered,
 *      entered}; check ENTER, NEEDS_FRAME ops, callee-saved writes and sp
 *      accesses against the state; reject merges with different states.
 * Module level: function ranges, gaps, relocations, extensions.
 */
#include "cvm/verify.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/insn.h"

/* Per-instruction summary from pass 1, indexed by word offset (only
 * instruction starts are filled in). Passes 2 and 3 never decode again. */
enum {
    R_TERM        = 1u << 0,   /* no fall-through                                   */
    R_REL         = 1u << 1,   /* x = relative branch target                         */
    R_TABLE       = 1u << 2,   /* JMPT: entries in the following len-1 words         */
    R_ENTER       = 1u << 3,   /* x = frame bytes, y = save mask                     */
    R_NEEDS_FRAME = 1u << 4,   /* CALL / CALLR / HCALL                               */
    R_SPACC       = 1u << 5,   /* sp-based access: x = displacement, spsize = bytes  */
    R_SPIDX       = 1u << 6,   /* ... indexed: only the sign of x is checked         */
    R_CALLSA      = 1u << 7,   /* direct CALL: y = callee's stack-argument bytes     */
};
typedef struct vrec {
    uint32_t len;
    int32_t  x;
    uint16_t y;
    uint8_t  flags;
    uint8_t  swrite;   /* callee-saved registers written, bit i = s_i */
    uint8_t  spsize;
    uint8_t  pad_[3];
} vrec;

typedef struct vctx {
    const cvm_module *m;
    const cvm_verify_opts *opts;
    int errors, max_errors;
    int want_facts;     /* compute register-usage facts             */
    vrec *rec;          /* scratch, sized for the largest function */
    uint8_t *state;
    uint32_t *work;
} vctx;

static void report(vctx *v, uint32_t func, uint32_t off, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    v->errors++;
    if (v->errors > v->max_errors) return;
    if (v->opts && v->opts->report) {
        v->opts->report(v->opts->ctx, v->m, func, off, msg);
    } else if (func == CVM_VERIFY_MODULE) {
        fprintf(stderr, "verify: %s\n", msg);
    } else {
        const char *name = v->m->funcs[func].name;
        fprintf(stderr, "verify: function %" PRIu32 " (%s) +%04" PRIX32 ": %s\n",
                func, name ? name : "?", off, msg);
    }
}

static const char *mnem(uint32_t w) {
    int sub = cvm_match_subop(w);
    return sub >= 0 ? cvm_subop_table[sub].mnemonic : cvm_opinfo_table[w & 0xFF].mnemonic;
}

/* Index of the lowest set bit of a 4-bit field set. */
static const uint8_t lowbit[16] = { 0, 0, 1, 0, 2, 0, 1, 0, 3, 0, 1, 0, 2, 0, 1, 0 };

/* Bytes accessed by a memory instruction (0 = no access: PREFETCH, LEAX). */
static unsigned access_size(unsigned op, uint32_t w) {
    switch (op) {
    case CVM_OP_LD8U: case CVM_OP_LD8S: case CVM_OP_LDX8U: case CVM_OP_LDX8S:
    case CVM_OP_ST8: case CVM_OP_STX8:                                   return 1;
    case CVM_OP_LD16U: case CVM_OP_LD16S: case CVM_OP_LDX16U: case CVM_OP_LDX16S:
    case CVM_OP_ST16: case CVM_OP_STX16:                                 return 2;
    case CVM_OP_LD32U: case CVM_OP_LD32S: case CVM_OP_LDX32U: case CVM_OP_LDX32S:
    case CVM_OP_ST32: case CVM_OP_STX32: case CVM_OP_FLD_S: case CVM_OP_FST_S:
    case CVM_OP_FLDX_S: case CVM_OP_FSTX_S: case CVM_OP_WAIT: case CVM_OP_NOTIFY: return 4;
    case CVM_OP_LD64: case CVM_OP_LDX64: case CVM_OP_ST64: case CVM_OP_STX64:
    case CVM_OP_FLD_D: case CVM_OP_FST_D: case CVM_OP_FLDX_D: case CVM_OP_FSTX_D: return 8;
    case CVM_OP_LDP: case CVM_OP_STP: case CVM_OP_VLD: case CVM_OP_VST:  return 16;
    default:
        if (cvm_opinfo_table[op].flags & CVM_F_ATOMIC) return 1u << cvm_m_size(w);
        return 0;
    }
}

/* ── Per-function verification ───────────────────────────────────────────── */

enum { ST_NONE = 0, ST_OUT = 1, ST_IN = 2, ST_CONFLICT = 3 };

static void add_block(cvm_facts *f, uint32_t off) {
    if (!(f->wflags[off] & CVM_WF_BLOCK)) {
        f->wflags[off] |= CVM_WF_BLOCK;
        f->nblocks++;
    }
}

/* Pass 1: check each instruction on its own and summarize it in rec[pc]. */
static int decode_pass(vctx *v, uint32_t fi, const uint32_t *code, uint32_t n, cvm_facts *fa) {
    const cvm_module *m = v->m;
    vrec *rec = v->rec;
    int ok = 1;
    for (uint32_t pc = 0; pc < n;) {
        int subop, lane;
        unsigned k = cvm_insn_check(code + pc, n - pc, &subop, &lane);
        uint32_t w = code[pc];
        if (!k) {
            unsigned want = cvm_insn_words(w);
            if (want && want > n - pc)
                report(v, fi, pc, "instruction 0x%08" PRIX32 " needs %u words but the function ends", w, want);
            else
                report(v, fi, pc, "invalid instruction word 0x%08" PRIX32 " (reserved opcode or reserved bits set)", w);
            ok = 0;
            pc++;
            continue;
        }
        unsigned op = w & 0xFF;
        uint32_t of = cvm_opinfo_table[op].flags;
        vrec *r = &rec[pc];
        memset(r, 0, sizeof *r);
        r->len = k;
        fa->wflags[pc] |= CVM_WF_INSN;
        if (of & CVM_F_TERM)        r->flags |= R_TERM;
        if (of & CVM_F_NEEDS_FRAME) r->flags |= R_NEEDS_FRAME;

        const cvm_opdesc *d = cvm_op_desc(op, subop);

        /* registers: walk only the fields the descriptor marks (field f = bits 8+4f) */
        uint8_t gw = d->gpr_write | (lane >= CVM_LANE_S ? 0 : d->lreg_write);
        for (unsigned set = gw; set; set &= set - 1) {
            unsigned reg = (w >> (8 + 4 * lowbit[set])) & 15;
            if (reg == 15)
                report(v, fi, pc, "%s: sp cannot be a destination (only ENTER/RET/TCALL change it)", mnem(w));
            else if (reg >= 9 && reg <= 14)
                r->swrite |= (uint8_t)(1u << (reg - 9));
            fa->gpr_written |= (uint16_t)(1u << reg);
        }
        if (v->want_facts) {
            uint8_t gr = d->gpr_read, vr = d->vreg_read, vw = d->vreg_write;
            if (lane >= CVM_LANE_S) { vr |= d->lreg_read; vw |= d->lreg_write; }
            else                    gr |= d->lreg_read;
            for (unsigned set = gr; set; set &= set - 1) fa->gpr_read     |= (uint16_t)(1u << ((w >> (8 + 4 * lowbit[set])) & 15));
            for (unsigned set = vr; set; set &= set - 1) fa->vreg_read    |= (uint16_t)(1u << ((w >> (8 + 4 * lowbit[set])) & 15));
            for (unsigned set = vw; set; set &= set - 1) fa->vreg_written |= (uint16_t)(1u << ((w >> (8 + 4 * lowbit[set])) & 15));
        }
        /* LDP rA, rC, [rB + d]: two distinct destinations */
        if (op == CVM_OP_LDP && cvm_fa(w) == cvm_fc(w))
            report(v, fi, pc, "ldp: the two destination registers must be different");

        if (d->mem) {
            unsigned base = cvm_fb(w);
            fa->gpr_read |= (uint16_t)(1u << base);
            if (d->mem == CVM_OPND_MEM_IDX) fa->gpr_read |= (uint16_t)(1u << cvm_fc(w));   /* cheap: kept unconditional */
            unsigned size = base == 15 ? access_size(op, w) : 0;
            if (size) {
                r->flags |= R_SPACC;
                r->spsize = (uint8_t)size;
                switch (d->mem) {
                case CVM_OPND_MEM_D16:   r->x = cvm_imm16(w); break;
                case CVM_OPND_MEM_D12X8: r->x = cvm_imm12(w) * 8; break;
                case CVM_OPND_MEM_IDX:   r->x = cvm_x_disp(w); r->flags |= R_SPIDX; break;
                default:                 r->x = 0; break;
                }
            }
        }
        switch (d->target) {
        case CVM_OPND_REL12: r->flags |= R_REL; r->x = cvm_off12(w); break;
        case CVM_OPND_REL16: r->flags |= R_REL; r->x = cvm_imm16(w); break;
        case CVM_OPND_REL24: r->flags |= R_REL; r->x = cvm_imm24(w); break;
        case CVM_OPND_TABLE: r->flags |= R_TABLE; break;
        default: break;
        }
        if (d->enter) {
            r->flags |= R_ENTER;
            r->x = (int32_t)cvm_enter_frame(w);
            r->y = (uint16_t)cvm_enter_mask(w);
        }
        switch (d->index) {
        case CVM_OPND_FN20: case CVM_OPND_FN24: {
            uint32_t idx = d->index == CVM_OPND_FN20 ? cvm_uimm20(w) : cvm_uimm24(w);
            if (idx >= m->nfuncs) {
                report(v, fi, pc, "%s: function index %" PRIu32 " out of range (module has %zu)", mnem(w), idx, m->nfuncs);
                break;
            }
            const cvm_func *callee = &m->funcs[idx];
            if (op == CVM_OP_TCALL && callee->stack_arg_bytes)
                report(v, fi, pc, "tcall: target '%s' takes stack arguments, which tail calls cannot pass",
                       callee->name ? callee->name : "?");
            if (op == CVM_OP_CALL && callee->stack_arg_bytes) {
                r->flags |= R_CALLSA;
                r->y = callee->stack_arg_bytes;
                if (callee->stack_arg_bytes > fa->max_outgoing_stack_args)
                    fa->max_outgoing_stack_args = callee->stack_arg_bytes;
            }
            break;
        }
        case CVM_OPND_IMP24:
            if (cvm_uimm24(w) >= m->nimports)
                report(v, fi, pc, "hcall: import index %" PRIu32 " out of range (module has %zu)", cvm_uimm24(w), m->nimports);
            break;
        case CVM_OPND_SYM20:
            if (cvm_uimm20(w) >= m->nsyms)
                report(v, fi, pc, "lga: data symbol index %" PRIu32 " out of range (module has %zu)", cvm_uimm20(w), m->nsyms);
            break;
        default:
            break;
        }
        if (of & CVM_F_EXT)   /* no XOP extension has been specified yet */
            report(v, fi, pc, "xop: extension instructions are not supported by this runtime");

        /* implicit register effects of the calling convention (01 §6) */
        if (of & (CVM_F_CALL | CVM_F_TAILCALL)) { fa->gpr_read |= 0x003F; fa->vreg_read |= 0x00FF; }
        if (of & CVM_F_CALL) { fa->gpr_written |= 0x01FF; fa->vreg_written |= 0xFFFF; fa->is_leaf = 0; }
        if (op == CVM_OP_RET) { fa->gpr_read |= 0x0003; fa->vreg_read |= 0x0003; }
        if (of & CVM_F_TAILCALL) fa->has_tailcall = 1;
        if (op == CVM_OP_ALLOCA) fa->uses_alloca = 1;
        pc += k;
    }
    return ok;
}

/* Pass 2: branch targets land on instruction starts inside the function;
 * nothing falls off the end. Also marks basic-block starts. */
static void flow_pass(vctx *v, uint32_t fi, const uint32_t *code, uint32_t n, cvm_facts *fa) {
    const vrec *rec = v->rec;
    add_block(fa, 0);
    for (uint32_t pc = 0; pc < n; pc += rec[pc].len) {
        const vrec *r = &rec[pc];
        uint32_t ntargets = (r->flags & R_REL) ? 1 : (r->flags & R_TABLE) ? r->len - 1 : 0;
        for (uint32_t e = 0; e < ntargets; e++) {
            int64_t rel = (r->flags & R_REL) ? r->x : (int32_t)code[pc + 1 + e];
            int64_t tg = (int64_t)pc + rel;
            if (tg < 0 || tg >= (int64_t)n)
                report(v, fi, pc, "%s: target %+" PRId64 " is outside the function", mnem(code[pc]), rel);
            else if (!(fa->wflags[tg] & CVM_WF_INSN))
                report(v, fi, pc, "%s: target %+" PRId64 " is not an instruction start "
                       "(it is inside a multi-word instruction)", mnem(code[pc]), rel);
            else {
                fa->wflags[tg] |= CVM_WF_TARGET;
                add_block(fa, (uint32_t)tg);
            }
        }
        if (!(r->flags & R_TERM) && (uint64_t)pc + r->len >= n)
            report(v, fi, pc, "%s: execution can fall off the end of the function", mnem(code[pc]));
        if ((r->flags & (R_TERM | R_REL | R_TABLE)) && (uint64_t)pc + r->len < n)
            add_block(fa, pc + r->len);
    }
}

static void check_in_state(vctx *v, uint32_t fi, const uint32_t *code, uint32_t pc, int s, cvm_facts *fa) {
    const vrec *r = &v->rec[pc];
    const cvm_module *m = v->m;
    if (r->flags & R_ENTER) {
        if (s == ST_IN) report(v, fi, pc, "enter: the frame is already entered on this path");
        if (fa->has_enter && (fa->frame_size != (uint32_t)r->x || fa->save_mask != r->y))
            report(v, fi, pc, "enter: all ENTER instructions of a function must have the same "
                   "frame size and save mask (first: %" PRIu32 ", mask 0x%02X)", fa->frame_size, fa->save_mask);
        if (!fa->has_enter) { fa->has_enter = 1; fa->frame_size = (uint32_t)r->x; fa->save_mask = (uint8_t)r->y; }
    }
    if ((r->flags & R_NEEDS_FRAME) && s == ST_OUT)
        report(v, fi, pc, "%s: only allowed after ENTER (the frame is not entered on this path)", mnem(code[pc]));
    if ((r->flags & R_CALLSA) && s == ST_IN && r->y > fa->frame_size)
        report(v, fi, pc, "call: '%s' takes %u bytes of stack arguments, more than this frame (%" PRIu32 " bytes)",
               m->funcs[cvm_uimm24(code[pc])].name ? m->funcs[cvm_uimm24(code[pc])].name : "?",
               (unsigned)r->y, fa->frame_size);
    if (r->swrite) {
        unsigned bad = s == ST_IN ? r->swrite & ~fa->save_mask : r->swrite;
        for (unsigned sn = 0; bad; sn++, bad >>= 1)
            if (bad & 1) {
                if (s == ST_OUT)
                    report(v, fi, pc, "%s: writes callee-saved register s%u before ENTER", mnem(code[pc]), sn);
                else
                    report(v, fi, pc, "%s: writes s%u, which is not in the ENTER save mask", mnem(code[pc]), sn);
            }
    }
    if (r->flags & R_SPACC) {
        if (s == ST_OUT)
            report(v, fi, pc, "%s: stack access before ENTER (the function owns no stack memory)", mnem(code[pc]));
        else if (r->x < 0)
            report(v, fi, pc, "%s: negative sp displacement %" PRId32 " (memory below sp is off limits)", mnem(code[pc]), r->x);
        else if (!(r->flags & R_SPIDX) && (uint64_t)r->x + r->spsize > fa->frame_size)
            report(v, fi, pc, "%s: [sp + %" PRId32 "] (%u bytes) is outside the frame [0, %" PRIu32 ")",
                   mnem(code[pc]), r->x, (unsigned)r->spsize, fa->frame_size);
    }
}

/* Pass 3: frame state {not entered, entered} over all reachable paths. */
static void frame_pass(vctx *v, uint32_t fi, const uint32_t *code, uint32_t n, cvm_facts *fa) {
    const vrec *rec = v->rec;
    uint8_t *state = v->state;
    uint32_t *work = v->work;
    memset(state, 0, n);
    uint32_t nw = 0;
    state[0] = ST_OUT;
    work[nw++] = 0;
    while (nw) {
        uint32_t pc = work[--nw];
        int s = state[pc];
        if (s == ST_CONFLICT) continue;
        const vrec *r = &rec[pc];
        check_in_state(v, fi, code, pc, s, fa);
        int out = (r->flags & R_ENTER) ? ST_IN : s;

        uint32_t nsucc = (r->flags & R_TERM) ? 0 : 1;
        nsucc += (r->flags & R_REL) ? 1 : (r->flags & R_TABLE) ? r->len - 1 : 0;
        for (uint32_t e = 0; e < nsucc; e++) {
            uint32_t tg;
            if (e == 0 && !(r->flags & R_TERM)) tg = pc + r->len;
            else {
                uint32_t j = (r->flags & R_TERM) ? e : e - 1;
                tg = (uint32_t)((int64_t)pc + ((r->flags & R_REL) ? r->x : (int32_t)code[pc + 1 + j]));
            }
            if (state[tg] == ST_NONE) {
                state[tg] = (uint8_t)out;
                work[nw++] = tg;   /* each word enters the worklist at most once */
            } else if (state[tg] != out && state[tg] != ST_CONFLICT) {
                report(v, fi, tg, "control flow merges here with and without ENTER executed "
                       "(the frame state must be the same on every path)");
                state[tg] = ST_CONFLICT;
            }
        }
    }
    for (uint32_t pc = 0; pc < n; pc += rec[pc].len) {
        if (state[pc]) fa->wflags[pc] |= CVM_WF_REACHABLE;
        else fa->has_unreachable = 1;
        if (state[pc] == ST_IN) fa->wflags[pc] |= CVM_WF_ENTERED;
    }
}

static void verify_function(vctx *v, uint32_t fi, cvm_facts *fa) {
    const cvm_func *fn = &v->m->funcs[fi];
    const uint32_t *code = v->m->code + fn->code_offset;
    const uint32_t n = fn->code_words;
    int errors_before = v->errors;

    memset(fa, 0, sizeof *fa);
    fa->code_words = n;
    fa->is_leaf = 1;
    if (n == 0) { report(v, fi, 0, "function is empty"); return; }
    fa->wflags = calloc(n, 1);
    if (!fa->wflags) { report(v, fi, 0, "out of memory"); return; }

    if (!decode_pass(v, fi, code, n, fa)) return;
    flow_pass(v, fi, code, n, fa);
    if (v->errors != errors_before) return;
    frame_pass(v, fi, code, n, fa);
    if (v->errors != errors_before) return;

    fa->blocks = malloc(fa->nblocks * sizeof *fa->blocks);
    if (!fa->blocks) { report(v, fi, 0, "out of memory"); return; }
    uint32_t b = 0;
    for (uint32_t pc = 0; pc < n; pc++)
        if (fa->wflags[pc] & CVM_WF_BLOCK) fa->blocks[b++] = pc;
}

/* ── Module level ────────────────────────────────────────────────────────── */

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Returns 0 if a function range lies outside the code section (then no
 * per-function check can run safely). */
static int verify_module_layout(vctx *v) {
    const cvm_module *m = v->m;
    for (size_t i = 0; i < m->nfuncs; i++)
        if ((uint64_t)m->funcs[i].code_offset + m->funcs[i].code_words > m->code_words) {
            report(v, CVM_VERIFY_MODULE, 0, "function %zu lies outside the code section", i);
            return 0;
        }
    uint64_t sup = v->opts ? v->opts->supported_extensions : 0;
    if (m->extensions & ~sup)
        report(v, CVM_VERIFY_MODULE, 0, "module requires ISA extensions 0x%" PRIX64 " that this runtime does not implement",
               m->extensions & ~sup);

    /* Function ranges must not overlap; words outside every function must be NOP. */
    uint8_t *covered = calloc(m->code_words ? m->code_words : 1, 1);
    for (size_t i = 0; covered && i < m->nfuncs; i++) {
        const cvm_func *f = &m->funcs[i];
        for (uint32_t k = 0; k < f->code_words; k++) {
            if (covered[f->code_offset + k]) {
                report(v, CVM_VERIFY_MODULE, 0, "function %zu (%s) overlaps another function at code word %" PRIu32,
                       i, f->name ? f->name : "?", f->code_offset + k);
                break;
            }
            covered[f->code_offset + k] = 1;
        }
    }
    for (size_t w = 0; covered && w < m->code_words; w++)
        if (!covered[w] && m->code[w] != 0) {   /* 0x00000000 = NOP */
            report(v, CVM_VERIFY_MODULE, 0, "code word %zu lies outside every function and is not a NOP", w);
            break;
        }
    free(covered);

    /* Relocation slots (8 bytes) must not overlap. */
    if (m->nrelocs > 1) {
        uint64_t *sites = malloc(m->nrelocs * sizeof *sites);
        if (sites) {
            for (size_t i = 0; i < m->nrelocs; i++) sites[i] = m->relocs[i].site;
            qsort(sites, m->nrelocs, sizeof *sites, cmp_u64);
            for (size_t i = 1; i < m->nrelocs; i++)
                if (sites[i] - sites[i - 1] < 8) {
                    report(v, CVM_VERIFY_MODULE, 0, "relocations at data offsets %" PRIu64 " and %" PRIu64 " overlap",
                           sites[i - 1], sites[i]);
                    break;
                }
            free(sites);
        }
    }
    return 1;
}

void cvm_facts_free(cvm_facts *facts, size_t nfuncs) {
    if (!facts) return;
    for (size_t i = 0; i < nfuncs; i++) { free(facts[i].wflags); free(facts[i].blocks); }
    free(facts);
}

int cvm_verify(const cvm_module *m, const cvm_verify_opts *opts, cvm_facts **facts_out) {
    vctx v = { m, opts, 0, opts && opts->max_errors > 0 ? opts->max_errors : 100, facts_out != NULL, NULL, NULL, NULL };
    if (facts_out) *facts_out = NULL;
    if (!verify_module_layout(&v)) return v.errors;

    size_t maxn = 1;
    for (size_t i = 0; i < m->nfuncs; i++)
        if (m->funcs[i].code_words > maxn) maxn = m->funcs[i].code_words;
    cvm_facts *facts = calloc(m->nfuncs ? m->nfuncs : 1, sizeof *facts);
    v.rec = malloc(maxn * sizeof *v.rec);
    v.state = malloc(maxn);
    v.work = malloc(maxn * sizeof *v.work);
    if (!facts || !v.rec || !v.state || !v.work) {
        report(&v, CVM_VERIFY_MODULE, 0, "out of memory");
    } else {
        for (uint32_t i = 0; i < m->nfuncs; i++) verify_function(&v, i, &facts[i]);
    }
    free(v.rec); free(v.state); free(v.work);
    if (!facts) return v.errors;
    if (facts_out && v.errors == 0) *facts_out = facts;
    else cvm_facts_free(facts, m->nfuncs);
    return v.errors;
}
