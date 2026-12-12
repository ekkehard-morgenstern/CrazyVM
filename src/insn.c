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
 * insn.c — encode/decode structured instructions, driven by operand templates.
 */
#include "cvm/insn.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

const char *const cvm_lane_suffix[CVM_LANE_COUNT] = { "b", "h", "w", "l", "s", "d" };
const char *const cvm_size_suffix[4]  = { "b", "h", "w", "l" };
const char *const cvm_order_suffix[4] = { "rlx", "acq", "rel", "sc" };
const char *const cvm_gpr_names[16] = {
    "a0", "a1", "a2", "a3", "a4", "a5", "t0", "t1",
    "t2", "s0", "s1", "s2", "s3", "s4", "s5", "sp",
};

static int fail(char *err, size_t errlen, const char *fmt, ...) {
    if (err && errlen) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

const char *cvm_insn_operands(unsigned opcode, int subop) {
    if (subop >= 0) return cvm_subop_table[subop].operands;
    return cvm_opinfo_table[opcode & 0xFF].operands;
}

unsigned cvm_insn_lanes(unsigned opcode, int subop) {
    unsigned lanes = CVM_FLAGS_LANES(cvm_opinfo_table[opcode & 0xFF].flags);
    if (opcode == CVM_OP_VCVT && subop >= 0) {
        /* lane type = source type: int sources for itof, FP sources otherwise */
        lanes &= subop == CVM_SUB_VCVT_ITOF ? (CVM_L_W | CVM_L_L) : CVM_L_FP;
    }
    return lanes;
}

int cvm_insn_init(cvm_insn *in, unsigned opcode, int subop) {
    memset(in, 0, sizeof *in);
    const cvm_opinfo *o = &cvm_opinfo_table[opcode & 0xFF];
    if (!o->mnemonic) return -1;
    if (subop >= 0 && (subop >= CVM_SUB__COUNT || cvm_subop_table[subop].parent != opcode)) return -1;
    in->opcode = (uint8_t)opcode;
    in->subop = (int16_t)subop;
    in->lane = in->size = in->order = -1;
    const cvm_operand *t;
    int n = cvm_op_operands(opcode, subop, &t);
    if (n < 0) return -1;
    memcpy(in->tmpl, t, (size_t)n * sizeof *t);
    in->nops = (uint8_t)n;
    return 0;
}

unsigned cvm_insn_size(const cvm_insn *in) {
    if (in->opcode == CVM_OP_JMPT) return 1 + in->ntable;
    return cvm_opinfo_table[in->opcode].words;
}

/* Bits per lane, and lanes per vector, by lane type. */
static const unsigned lane_bits[CVM_LANE_COUNT]  = { 8, 16, 32, 64, 32, 64 };

static const unsigned field_shift[5] = { 0, 8, 12, 16, 20 };   /* by CVM_FIELD_* */

#define RANGE(val, lo, hi, what) do {                                              \
        if ((val) < (lo) || (val) > (hi))                                          \
            return fail(err, errlen, "operand %d: %s %lld out of range [%lld, %lld]", \
                        i + 1, what, (long long)(val), (long long)(lo), (long long)(hi)); \
    } while (0)

/* Encode the first word and any literal words (not JMPT's table). */
static int encode_core(const cvm_insn *in, uint32_t *w0, uint32_t lit[4], unsigned *nlit,
                       char *err, size_t errlen) {
    const cvm_opinfo *o = &cvm_opinfo_table[in->opcode];
    if (!o->mnemonic) return fail(err, errlen, "opcode 0x%02X is not defined", in->opcode);
    uint32_t w = in->opcode;
    *nlit = 0;
    int i = -1;   /* for RANGE messages before operands */

    /* sub-op */
    if ((o->flags & CVM_F_SUBOP) && in->subop < 0)
        return fail(err, errlen, "'%s' needs a variant", o->mnemonic);
    if (in->subop >= 0) {
        const cvm_subopinfo *s = &cvm_subop_table[in->subop];
        if (s->parent != in->opcode) return fail(err, errlen, "sub-op does not belong to opcode");
        w |= s->where == CVM_SUBOP_A ? (uint32_t)s->value << 8 : (uint32_t)s->value << 20;
    }

    /* lane type */
    unsigned lanes = cvm_insn_lanes(in->opcode, in->subop);
    if (lanes) {
        if (in->lane < 0) return fail(err, errlen, "missing lane-type suffix");
        if (in->lane >= CVM_LANE_COUNT || !(lanes & (1u << in->lane)))
            return fail(err, errlen, "lane type .%s not allowed here",
                        in->lane < CVM_LANE_COUNT ? cvm_lane_suffix[in->lane] : "?");
        w |= (uint32_t)in->lane << ((o->flags & CVM_F_LANE_IMM8) ? 24 : 20);
    } else if (in->lane >= 0) {
        return fail(err, errlen, "this instruction takes no lane-type suffix");
    }

    /* atomic size / ordering */
    if (o->flags & CVM_F_ATOMIC) {
        if (in->size < 0 || in->size > 3) return fail(err, errlen, "missing size suffix (.b .h .w .l)");
        if (in->order < 0 || in->order > 3) return fail(err, errlen, "missing ordering suffix");
        w |= (uint32_t)in->size << 20 | (uint32_t)in->order << 22;
    } else if (o->flags & CVM_F_ORDER) {
        if (in->order < 0 || in->order > 3) return fail(err, errlen, "missing ordering suffix");
        if (in->size >= 0) return fail(err, errlen, "no size suffix allowed");
        w |= (uint32_t)in->order << 22;
    } else if (in->size >= 0 || in->order >= 0) {
        return fail(err, errlen, "this instruction takes no size/ordering suffix");
    }

    for (i = 0; i < in->nops; i++) {
        const cvm_operand *t = &in->tmpl[i];
        const cvm_opval *v = &in->val[i];
        switch ((cvm_opnd_kind)t->kind) {
        case CVM_OPND_GPR: case CVM_OPND_VREG: case CVM_OPND_LREG:
            RANGE(v->reg, 0, 15, "register");
            w |= (uint32_t)v->reg << field_shift[t->field];
            break;
        case CVM_OPND_MEM_D16:
            RANGE(v->reg, 0, 15, "base register");
            RANGE(v->disp, -32768, 32767, "displacement");
            w |= (uint32_t)v->reg << 12 | ((uint32_t)v->disp & 0xFFFF) << 16;
            break;
        case CVM_OPND_MEM_D12X8:
            RANGE(v->reg, 0, 15, "base register");
            if (v->disp % 8) return fail(err, errlen, "operand %d: displacement must be a multiple of 8", i + 1);
            RANGE(v->disp, -2048 * 8, 2047 * 8, "displacement");
            w |= (uint32_t)v->reg << 12 | ((uint32_t)(v->disp / 8) & 0xFFF) << 20;
            break;
        case CVM_OPND_MEM_IDX:
            RANGE(v->reg, 0, 15, "base register");
            RANGE(v->reg2, 0, 15, "index register");
            RANGE(v->scale, 0, 3, "scale shift");
            RANGE(v->disp, -512, 511, "displacement");
            w |= (uint32_t)v->reg << 12 | (uint32_t)v->reg2 << 16 | (uint32_t)v->scale << 20 |
                 ((uint32_t)v->disp & 0x3FF) << 22;
            break;
        case CVM_OPND_MEM_BASE:
            RANGE(v->reg, 0, 15, "base register");
            if (v->disp != 0) return fail(err, errlen, "operand %d: no displacement allowed", i + 1);
            w |= (uint32_t)v->reg << 12;
            break;
        case CVM_OPND_S8:   RANGE(v->v, -128, 127, "immediate");   w |= ((uint32_t)v->v & 0xFF) << 12; break;
        case CVM_OPND_U8:   RANGE(v->v, 0, 255, "immediate");      w |= (uint32_t)v->v << 12; break;
        case CVM_OPND_S16:  RANGE(v->v, -32768, 32767, "immediate"); w |= ((uint32_t)v->v & 0xFFFF) << 16; break;
        case CVM_OPND_U5:   RANGE(v->v, 0, 31, "shift amount");    w |= (uint32_t)v->v << 16; break;
        case CVM_OPND_U6:   RANGE(v->v, 0, 63, "shift amount");    w |= (uint32_t)v->v << 16; break;
        case CVM_OPND_S20:  RANGE(v->v, -524288, 524287, "immediate"); w |= ((uint32_t)v->v & 0xFFFFF) << 12; break;
        case CVM_OPND_U24:  RANGE(v->v, 0, 0xFFFFFF, "code");      w |= (uint32_t)v->v << 8; break;
        case CVM_OPND_BIT6: RANGE(v->v, 0, 63, "bit index");       w |= (uint32_t)v->v << 12; break;
        case CVM_OPND_VSH: {
            int64_t max = in->lane >= 0 ? (int64_t)lane_bits[in->lane] - 1 : 63;
            RANGE(v->v, 0, max, "shift amount");
            w |= (uint32_t)v->v << 23;
            break;
        }
        case CVM_OPND_LANE: {
            int64_t max = in->lane >= 0 ? 128 / (int64_t)lane_bits[in->lane] - 1 : 15;
            RANGE(v->v, 0, max, "lane index");
            w |= (uint32_t)v->v << 23;
            break;
        }
        case CVM_OPND_REL12: RANGE(v->v, -2048, 2047, "branch offset"); w |= ((uint32_t)v->v & 0xFFF) << 20; break;
        case CVM_OPND_REL16: RANGE(v->v, -32768, 32767, "branch offset"); w |= ((uint32_t)v->v & 0xFFFF) << 16; break;
        case CVM_OPND_REL24: RANGE(v->v, -(1 << 23), (1 << 23) - 1, "branch offset"); w |= ((uint32_t)v->v & 0xFFFFFF) << 8; break;
        case CVM_OPND_FN20:  RANGE(v->v, 0, 0xFFFFF, "function index"); w |= (uint32_t)v->v << 12; break;
        case CVM_OPND_SYM20: RANGE(v->v, 0, 0xFFFFF, "symbol index");   w |= (uint32_t)v->v << 12; break;
        case CVM_OPND_FN24:  RANGE(v->v, 0, 0xFFFFFF, "function index"); w |= (uint32_t)v->v << 8; break;
        case CVM_OPND_IMP24: RANGE(v->v, 0, 0xFFFFFF, "import index");   w |= (uint32_t)v->v << 8; break;
        case CVM_OPND_FRAME:
            if (v->v % 16) return fail(err, errlen, "operand %d: frame size must be a multiple of 16", i + 1);
            RANGE(v->v, 0, ((1ll << 18) - 1) * 16, "frame size");
            w |= (uint32_t)(v->v / 16) << 14;
            break;
        case CVM_OPND_MASK:  RANGE(v->v, 0, 63, "save mask"); w |= (uint32_t)v->v << 8; break;
        case CVM_OPND_TABLE: RANGE((int64_t)in->ntable, 0, 65535, "table size"); w |= in->ntable << 16; break;
        case CVM_OPND_LIT32:
            if (in->opcode == CVM_OP_LI32) RANGE(v->v, INT32_MIN, INT32_MAX, "immediate");
            else                           RANGE(v->v, INT32_MIN, (int64_t)UINT32_MAX, "literal");
            lit[(*nlit)++] = (uint32_t)v->v;
            break;
        case CVM_OPND_FLIT32:
            lit[(*nlit)++] = (uint32_t)v->lit[0];
            break;
        case CVM_OPND_LIT64: case CVM_OPND_FLIT64:
            lit[(*nlit)++] = (uint32_t)v->lit[0];
            lit[(*nlit)++] = (uint32_t)(v->lit[0] >> 32);
            break;
        case CVM_OPND_LIT128:
            lit[(*nlit)++] = (uint32_t)v->lit[0];
            lit[(*nlit)++] = (uint32_t)(v->lit[0] >> 32);
            lit[(*nlit)++] = (uint32_t)v->lit[1];
            lit[(*nlit)++] = (uint32_t)(v->lit[1] >> 32);
            break;
        default:
            return fail(err, errlen, "operand %d: unsupported kind", i + 1);
        }
    }
    *w0 = w;
    return 0;
}

int cvm_encode(const cvm_insn *in, uint32_t *out, size_t cap, char *err, size_t errlen) {
    uint32_t w0, lit[4];
    unsigned nlit;
    if (encode_core(in, &w0, lit, &nlit, err, errlen) != 0) return -1;
    size_t need = cvm_insn_size(in);
    if (cap < need) return fail(err, errlen, "output buffer too small");
    out[0] = w0;
    if (in->opcode == CVM_OP_JMPT) {
        for (uint32_t k = 0; k < in->ntable; k++) out[1 + k] = (uint32_t)in->table[k];
    } else {
        if (1 + nlit != need) return fail(err, errlen, "internal: literal count mismatch");
        memcpy(out + 1, lit, nlit * sizeof lit[0]);
    }
    return 0;
}

unsigned cvm_insn_check(const uint32_t *words, size_t avail, int *subop_out, int *lane_out) {
    if (avail == 0) return 0;
    uint32_t w = words[0];
    unsigned op = w & 0xFF;
    const cvm_opinfo *o = &cvm_opinfo_table[op];
    if (!o->mnemonic) return 0;
    unsigned n = cvm_insn_words(w);
    if (n == 0 || n > avail) return 0;
    int subop;
    const cvm_opdesc *d = cvm_op_desc_for_word(w, &subop);   /* also optional sub-ops (VSHRI -> VSARI) */
    if ((o->flags & CVM_F_SUBOP) && subop < 0) return 0;
    if (w & ~d->used_bits) return 0;
    int lane = -1;
    if (CVM_FLAGS_LANES(o->flags)) {
        unsigned lanes = cvm_insn_lanes(op, subop);
        lane = (int)((o->flags & CVM_F_LANE_IMM8) ? (w >> 24) & 7 : (w >> 20) & 7);
        if (lane >= CVM_LANE_COUNT || !(lanes & (1u << lane))) return 0;
        /* the only lane-dependent immediates: shift count and lane index */
        uint32_t v = (w >> 23) & 0x3F;
        if (d->lane_imm == CVM_OPND_VSH  && v > lane_bits[lane] - 1u) return 0;
        if (d->lane_imm == CVM_OPND_LANE && v > 128u / lane_bits[lane] - 1u) return 0;
    }
    if (subop_out) *subop_out = subop;
    if (lane_out) *lane_out = lane;
    return n;
}

unsigned cvm_decode(const uint32_t *words, size_t avail, cvm_insn *out) {
    if (avail == 0) return 0;
    uint32_t w = words[0];
    unsigned op = w & 0xFF;
    const cvm_opinfo *o = &cvm_opinfo_table[op];
    if (!o->mnemonic) return 0;
    unsigned n = cvm_insn_words(w);
    if (n == 0 || n > avail) return 0;

    int subop = cvm_match_subop(w);
    if ((o->flags & CVM_F_SUBOP) && subop < 0) return 0;
    if (cvm_insn_init(out, op, subop) != 0) return 0;

    unsigned lanes = cvm_insn_lanes(op, subop);
    if (lanes) {
        unsigned lane = (o->flags & CVM_F_LANE_IMM8) ? (w >> 24) & 7 : (w >> 20) & 7;
        if (lane >= CVM_LANE_COUNT || !(lanes & (1u << lane))) return 0;
        out->lane = (int8_t)lane;
    }
    if (o->flags & CVM_F_ATOMIC) { out->size = (int8_t)cvm_m_size(w); out->order = (int8_t)cvm_m_order(w); }
    if (o->flags & CVM_F_ORDER)  out->order = (int8_t)cvm_m_order(w);

    unsigned k = 1;   /* next literal word */
    for (int i = 0; i < out->nops; i++) {
        const cvm_operand *t = &out->tmpl[i];
        cvm_opval *v = &out->val[i];
        switch ((cvm_opnd_kind)t->kind) {
        case CVM_OPND_GPR: case CVM_OPND_VREG: case CVM_OPND_LREG:
            v->reg = (uint8_t)((w >> field_shift[t->field]) & 15); break;
        case CVM_OPND_MEM_D16:   v->reg = (uint8_t)cvm_fb(w); v->disp = cvm_imm16(w); break;
        case CVM_OPND_MEM_D12X8: v->reg = (uint8_t)cvm_fb(w); v->disp = cvm_imm12(w) * 8; break;
        case CVM_OPND_MEM_IDX:
            v->reg = (uint8_t)cvm_fb(w); v->reg2 = (uint8_t)cvm_fc(w);
            v->scale = (uint8_t)cvm_x_scale(w); v->disp = cvm_x_disp(w);
            break;
        case CVM_OPND_MEM_BASE:  v->reg = (uint8_t)cvm_fb(w); break;
        case CVM_OPND_S8:    v->v = cvm_bi_imm8(w); break;
        case CVM_OPND_U8:    v->v = cvm_bi_uimm8(w); break;
        case CVM_OPND_S16:   v->v = cvm_imm16(w); break;
        case CVM_OPND_U5: case CVM_OPND_U6: v->v = cvm_uimm16(w); break;
        case CVM_OPND_S20:   v->v = cvm_imm20(w); break;
        case CVM_OPND_U24:   v->v = cvm_uimm24(w); break;
        case CVM_OPND_BIT6:  v->v = cvm_bb_bit(w); break;
        case CVM_OPND_VSH:   v->v = (w >> 23) & 0x3F; break;
        case CVM_OPND_LANE:  v->v = (w >> 23) & 0xF; break;
        case CVM_OPND_REL12: v->v = cvm_off12(w); break;
        case CVM_OPND_REL16: v->v = cvm_imm16(w); break;
        case CVM_OPND_REL24: v->v = cvm_imm24(w); break;
        case CVM_OPND_FN20: case CVM_OPND_SYM20: v->v = cvm_uimm20(w); break;
        case CVM_OPND_FN24: case CVM_OPND_IMP24: v->v = cvm_uimm24(w); break;
        case CVM_OPND_FRAME: v->v = cvm_enter_frame(w); break;
        case CVM_OPND_MASK:  v->v = cvm_enter_mask(w); break;
        case CVM_OPND_TABLE:
            out->ntable = w >> 16;
            out->table = (const int32_t *)(const void *)(words + 1);
            break;
        case CVM_OPND_LIT32:  v->v = (int32_t)words[k++]; break;
        case CVM_OPND_FLIT32: v->lit[0] = words[k++]; break;
        case CVM_OPND_LIT64: case CVM_OPND_FLIT64:
            v->lit[0] = words[k] | (uint64_t)words[k + 1] << 32; k += 2; break;
        case CVM_OPND_LIT128:
            v->lit[0] = words[k] | (uint64_t)words[k + 1] << 32;
            v->lit[1] = words[k + 2] | (uint64_t)words[k + 3] << 32;
            k += 4;
            break;
        default:
            return 0;
        }
    }

    /* Re-encode: any bit we did not account for (reserved fields, unused
     * register fields, bad ranges) makes the instruction invalid. */
    uint32_t w0, lit[4];
    unsigned nlit;
    if (encode_core(out, &w0, lit, &nlit, NULL, 0) != 0 || w0 != w) return 0;
    if (op != CVM_OP_JMPT)
        for (unsigned j = 0; j < nlit; j++)
            if (lit[j] != words[1 + j]) return 0;
    return n;
}
