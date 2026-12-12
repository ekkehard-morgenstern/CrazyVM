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
 * opcodes.c — tables and helpers generated from include/cvm/opcodes.def.
 */
#include "cvm/opcodes.h"

#include <stdatomic.h>
#include <string.h>

/* ── Main table ──────────────────────────────────────────────────────────── */
const cvm_opinfo cvm_opinfo_table[256] = {
#define CVM_OP(ID, mnem, op, fmt, nwords, tmpl, fl) \
    [op] = { .name = #ID, .mnemonic = (mnem), .operands = (tmpl), .flags = (fl), \
             .opcode = (op), .format = CVM_FMT_##fmt, .words = (nwords) },
#define CVM_RESERVED(op) \
    [op] = { .mnemonic = NULL, .operands = NULL, .flags = CVM_F_RESERVED, \
             .opcode = (op), .format = CVM_FMT_NONE, .words = 0 },
#define CVM_PRIVATE(op) \
    [op] = { .mnemonic = NULL, .operands = NULL, .flags = CVM_F_PRIVATE, \
             .opcode = (op), .format = CVM_FMT_NONE, .words = 0 },
#include "cvm/opcodes.def"
};

const cvm_subopinfo cvm_subop_table[CVM_SUB__COUNT] = {
#define CVM_SUBOP(PARENT, ID, mnem, wh, val, tmpl) \
    [CVM_SUB_##ID] = { .name = #ID, .mnemonic = (mnem), .operands = (tmpl), .value = (val), \
                       .parent = CVM_OP_##PARENT, .where = CVM_SUBOP_##wh },
#include "cvm/opcodes.def"
};

/* ── Lookup ──────────────────────────────────────────────────────────────── */
int cvm_find_op(const char *mnemonic) {
    for (int i = 0; i < 256; i++) {
        const cvm_opinfo *o = &cvm_opinfo_table[i];
        if (o->mnemonic && !(o->flags & CVM_F_SUBOP) && strcmp(o->mnemonic, mnemonic) == 0)
            return i;
    }
    return -1;
}

int cvm_find_subop(const char *mnemonic) {
    for (int i = 0; i < CVM_SUB__COUNT; i++)
        if (strcmp(cvm_subop_table[i].mnemonic, mnemonic) == 0)
            return i;
    return -1;
}

/* ── Derived tables, built once on first use ─────────────────────────────── */
/* Sub-ops grouped by parent, with each parent's selector mask, and every
 * operand template pre-parsed: decoding then does no string work at all. */
static struct { int16_t first, count; uint16_t mask; uint8_t where; } sub_index[256];
static int16_t sub_by_parent[CVM_SUB__COUNT];
static cvm_operand tmpl_cache[256 + CVM_SUB__COUNT][CVM_MAX_OPERANDS];
static int8_t tmpl_count[256 + CVM_SUB__COUNT];
static uint32_t used_bits[256 + CVM_SUB__COUNT];
static cvm_opdesc descs[256 + CVM_SUB__COUNT];
static atomic_int tables_state;   /* 0 = not built, 1 = building, 2 = ready */

/* Bits of the first word occupied by an operand of this kind. */
static uint32_t operand_bits(const cvm_operand *t) {
    static const unsigned shift[] = { [CVM_FIELD_A] = 8, [CVM_FIELD_B] = 12, [CVM_FIELD_C] = 16, [CVM_FIELD_D] = 20 };
    switch ((cvm_opnd_kind)t->kind) {
    case CVM_OPND_GPR: case CVM_OPND_VREG: case CVM_OPND_LREG: return 0xFu << shift[t->field];
    case CVM_OPND_MEM_D16:   return 0xFFFFF000u;
    case CVM_OPND_MEM_D12X8: return 0xFFF0F000u;
    case CVM_OPND_MEM_IDX:   return 0xFFFFF000u;
    case CVM_OPND_MEM_BASE:  return 0x0000F000u;
    case CVM_OPND_S8: case CVM_OPND_U8: return 0xFFu << 12;
    case CVM_OPND_S16: case CVM_OPND_REL16: case CVM_OPND_TABLE: return 0xFFFFu << 16;
    case CVM_OPND_U5:    return 0x1Fu << 16;
    case CVM_OPND_U6:    return 0x3Fu << 16;
    case CVM_OPND_S20: case CVM_OPND_FN20: case CVM_OPND_SYM20: return 0xFFFFFu << 12;
    case CVM_OPND_U24: case CVM_OPND_REL24: case CVM_OPND_FN24: case CVM_OPND_IMP24: return 0xFFFFFFu << 8;
    case CVM_OPND_BIT6:  return 0x3Fu << 12;
    case CVM_OPND_VSH:   return 0x3Fu << 23;
    case CVM_OPND_LANE:  return 0xFu << 23;
    case CVM_OPND_REL12: return 0xFFFu << 20;
    case CVM_OPND_FRAME: return 0x3FFFFu << 14;
    case CVM_OPND_MASK:  return 0x3Fu << 8;
    default:             return 0;   /* literals live in the following words */
    }
}

static uint32_t compute_used_bits(unsigned op, int subop, const cvm_operand *t, int n) {
    const cvm_opinfo *o = &cvm_opinfo_table[op];
    uint32_t m = 0xFF;
    for (int i = 0; i < n; i++) m |= operand_bits(&t[i]);
    if (subop >= 0)
        m |= sub_index[op].where == CVM_SUBOP_A ? (uint32_t)sub_index[op].mask << 8 : (uint32_t)sub_index[op].mask << 20;
    if (CVM_FLAGS_LANES(o->flags)) m |= 7u << ((o->flags & CVM_F_LANE_IMM8) ? 24 : 20);
    if (o->flags & CVM_F_ATOMIC) m |= 0xFu << 20;
    else if (o->flags & CVM_F_ORDER) m |= 3u << 22;
    return m;
}

static void build_tables(void) {
    int k = 0;
    for (unsigned op = 0; op < 256; op++) {
        sub_index[op].first = (int16_t)k;
        for (int i = 0; i < CVM_SUB__COUNT; i++) {
            if (cvm_subop_table[i].parent != op) continue;
            sub_by_parent[k++] = (int16_t)i;
            sub_index[op].where = cvm_subop_table[i].where;
            sub_index[op].mask |= (uint16_t)cvm_subop_table[i].value;
        }
        sub_index[op].count = (int16_t)(k - sub_index[op].first);
        const char *t = cvm_opinfo_table[op].operands;
        tmpl_count[op] = (int8_t)(t ? cvm_parse_operands(t, tmpl_cache[op]) : -1);
    }
    for (int i = 0; i < CVM_SUB__COUNT; i++)
        tmpl_count[256 + i] = (int8_t)cvm_parse_operands(cvm_subop_table[i].operands, tmpl_cache[256 + i]);
    for (unsigned op = 0; op < 256; op++)
        if (tmpl_count[op] >= 0 && !(cvm_opinfo_table[op].flags & CVM_F_SUBOP))
            used_bits[op] = compute_used_bits(op, -1, tmpl_cache[op], tmpl_count[op]);
    for (int i = 0; i < CVM_SUB__COUNT; i++)
        if (tmpl_count[256 + i] >= 0)
            used_bits[256 + i] = compute_used_bits(cvm_subop_table[i].parent, i, tmpl_cache[256 + i], tmpl_count[256 + i]);

    for (int d = 0; d < 256 + CVM_SUB__COUNT; d++) {
        cvm_opdesc *x = &descs[d];
        x->used_bits = used_bits[d];
        x->tmpl = tmpl_cache[d];
        x->nops = tmpl_count[d];
        for (int i = 0; i < x->nops; i++) {
            const cvm_operand *t = &tmpl_cache[d][i];
            uint8_t fb = t->field ? (uint8_t)(1u << (t->field - CVM_FIELD_A)) : 0;
            uint8_t r = (t->access & CVM_ACC_READ) ? fb : 0, w = (t->access & CVM_ACC_WRITE) ? fb : 0;
            switch ((cvm_opnd_kind)t->kind) {
            case CVM_OPND_GPR:  x->gpr_read |= r;  x->gpr_write |= w;  break;
            case CVM_OPND_VREG: x->vreg_read |= r; x->vreg_write |= w; break;
            case CVM_OPND_LREG: x->lreg_read |= r; x->lreg_write |= w; break;
            case CVM_OPND_MEM_D16: case CVM_OPND_MEM_D12X8: case CVM_OPND_MEM_IDX: case CVM_OPND_MEM_BASE:
                x->mem = t->kind; break;
            case CVM_OPND_REL12: case CVM_OPND_REL16: case CVM_OPND_REL24: case CVM_OPND_TABLE:
                x->target = t->kind; break;
            case CVM_OPND_FN20: case CVM_OPND_FN24: case CVM_OPND_IMP24: case CVM_OPND_SYM20:
                x->index = t->kind; break;
            case CVM_OPND_VSH: case CVM_OPND_LANE: x->lane_imm = t->kind; break;
            case CVM_OPND_FRAME: x->enter = 1; break;
            default: break;
            }
        }
    }
}

static void ensure_tables(void) {
    if (atomic_load_explicit(&tables_state, memory_order_acquire) == 2) return;
    int expected = 0;
    if (atomic_compare_exchange_strong(&tables_state, &expected, 1)) {
        build_tables();
        atomic_store_explicit(&tables_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&tables_state, memory_order_acquire) != 2) { /* another thread is building */ }
    }
}

int cvm_op_operands(unsigned opcode, int subop, const cvm_operand **tmpl) {
    ensure_tables();
    int idx = subop >= 0 ? (subop < CVM_SUB__COUNT ? 256 + subop : -1) : (int)(opcode & 0xFF);
    if (idx < 0) return -1;
    *tmpl = tmpl_cache[idx];
    return tmpl_count[idx];
}

const cvm_opdesc *cvm_op_desc(unsigned opcode, int subop) {
    ensure_tables();
    if (subop >= CVM_SUB__COUNT) return NULL;
    return &descs[subop >= 0 ? 256 + subop : (int)(opcode & 0xFF)];
}

/* Fast path of cvm_match_subop() for callers that already ensured the tables. */
static int match_subop_ready(uint32_t w) {
    unsigned op = w & 0xFF;
    if (!sub_index[op].count) return -1;
    uint32_t sel = (sub_index[op].where == CVM_SUBOP_A) ? cvm_fa(w) : cvm_uimm12(w);
    sel &= sub_index[op].mask;
    for (int k = sub_index[op].first, e = k + sub_index[op].count; k < e; k++)
        if (cvm_subop_table[sub_by_parent[k]].value == sel) return sub_by_parent[k];
    return -1;
}

const cvm_opdesc *cvm_op_desc_for_word(uint32_t w, int *subop) {
    ensure_tables();
    int s = match_subop_ready(w);
    *subop = s;
    return &descs[s >= 0 ? 256 + s : (int)(w & 0xFF)];
}

uint32_t cvm_op_used_bits(unsigned opcode, int subop) {
    ensure_tables();
    if (subop >= CVM_SUB__COUNT) return 0;
    return used_bits[subop >= 0 ? 256 + subop : (int)(opcode & 0xFF)];
}

int cvm_match_subop(uint32_t w) {
    unsigned op = cvm_op(w);
    ensure_tables();
    uint32_t sel = (sub_index[op].where == CVM_SUBOP_A) ? cvm_fa(w) : cvm_uimm12(w);
    sel &= sub_index[op].mask;
    for (int k = sub_index[op].first, e = k + sub_index[op].count; k < e; k++)
        if (cvm_subop_table[sub_by_parent[k]].value == sel) return sub_by_parent[k];
    return -1;
}


/* ── Operand-template parser ─────────────────────────────────────────────── */
static const struct { const char *tok; uint8_t kind, field, field2; } simple_tokens[] = {
    { "[rB+s16]",       CVM_OPND_MEM_D16,   CVM_FIELD_B, 0 },
    { "[rB+s12*8]",     CVM_OPND_MEM_D12X8, CVM_FIELD_B, 0 },
    { "[rB+rC<<s+s10]", CVM_OPND_MEM_IDX,   CVM_FIELD_B, CVM_FIELD_C },
    { "[rB]",           CVM_OPND_MEM_BASE,  CVM_FIELD_B, 0 },
    { "s8",     CVM_OPND_S8,     0, 0 }, { "u8",     CVM_OPND_U8,     0, 0 },
    { "s16",    CVM_OPND_S16,    0, 0 }, { "u5",     CVM_OPND_U5,     0, 0 },
    { "u6",     CVM_OPND_U6,     0, 0 }, { "s20",    CVM_OPND_S20,    0, 0 },
    { "u24",    CVM_OPND_U24,    0, 0 }, { "bit6",   CVM_OPND_BIT6,   0, 0 },
    { "vsh",    CVM_OPND_VSH,    0, 0 }, { "lane",   CVM_OPND_LANE,   0, 0 },
    { "@12",    CVM_OPND_REL12,  0, 0 }, { "@16",    CVM_OPND_REL16,  0, 0 },
    { "@24",    CVM_OPND_REL24,  0, 0 }, { "fn20",   CVM_OPND_FN20,   0, 0 },
    { "fn24",   CVM_OPND_FN24,   0, 0 }, { "imp24",  CVM_OPND_IMP24,  0, 0 },
    { "sym20",  CVM_OPND_SYM20,  0, 0 }, { "frame",  CVM_OPND_FRAME,  0, 0 },
    { "mask",   CVM_OPND_MASK,   0, 0 }, { "table",  CVM_OPND_TABLE,  0, 0 },
    { "lit32",  CVM_OPND_LIT32,  0, 0 }, { "lit64",  CVM_OPND_LIT64,  0, 0 },
    { "flit32", CVM_OPND_FLIT32, 0, 0 }, { "flit64", CVM_OPND_FLIT64, 0, 0 },
    { "lit128", CVM_OPND_LIT128, 0, 0 },
};

static int parse_token(const char *t, size_t len, cvm_operand *o) {
    memset(o, 0, sizeof *o);

    /* register: [rvx][ABCD][!^]? */
    if ((len == 2 || len == 3) && strchr("rvx", t[0]) && t[1] >= 'A' && t[1] <= 'D') {
        o->kind  = t[0] == 'r' ? CVM_OPND_GPR : t[0] == 'v' ? CVM_OPND_VREG : CVM_OPND_LREG;
        o->field = (uint8_t)(CVM_FIELD_A + (t[1] - 'A'));
        if (len == 2)            o->access = CVM_ACC_READ;
        else if (t[2] == '!')    o->access = CVM_ACC_WRITE;
        else if (t[2] == '^')    o->access = CVM_ACC_RW;
        else                     return -1;
        return 0;
    }
    for (size_t i = 0; i < sizeof simple_tokens / sizeof simple_tokens[0]; i++) {
        if (strlen(simple_tokens[i].tok) == len && memcmp(simple_tokens[i].tok, t, len) == 0) {
            o->kind   = simple_tokens[i].kind;
            o->field  = simple_tokens[i].field;
            o->field2 = simple_tokens[i].field2;
            return 0;
        }
    }
    return -1;
}

int cvm_parse_operands(const char *tmpl, cvm_operand out[CVM_MAX_OPERANDS]) {
    int n = 0;
    const char *p = tmpl;
    if (!p)
        return -1;
    while (*p == ' ') p++;
    if (*p == '\0')
        return 0;
    for (;;) {
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && end[-1] == ' ') end--;
        if (end == start || n == CVM_MAX_OPERANDS)
            return -1;
        if (parse_token(start, (size_t)(end - start), &out[n++]) != 0)
            return -1;
        if (*p == '\0')
            return n;
        p++;                      /* skip ',' */
        while (*p == ' ') p++;
    }
}

unsigned cvm_opnd_literal_words(cvm_opnd_kind k) {
    switch (k) {
    case CVM_OPND_LIT32:  case CVM_OPND_FLIT32: return 1;
    case CVM_OPND_LIT64:  case CVM_OPND_FLIT64: return 2;
    case CVM_OPND_LIT128:                       return 4;
    default:                                    return 0;
    }
}

const char *cvm_format_name(cvm_format f) {
    static const char *names[CVM_FMT_COUNT] = {
        "-", "R", "R4", "I", "IL", "J", "BI", "BB", "X", "M"
    };
    return (unsigned)f < CVM_FMT_COUNT ? names[f] : "?";
}

const char *cvm_opnd_kind_name(cvm_opnd_kind k) {
    static const char *names[CVM_OPND__COUNT] = {
        "none", "gpr", "vreg", "lreg",
        "mem_d16", "mem_d12x8", "mem_idx", "mem_base",
        "s8", "u8", "s16", "u5", "u6", "s20", "u24", "bit6", "vsh", "lane",
        "rel12", "rel16", "rel24", "fn20", "fn24", "imp24", "sym20",
        "frame", "mask", "table",
        "lit32", "lit64", "flit32", "flit64", "lit128",
    };
    return (unsigned)k < CVM_OPND__COUNT ? names[k] : "?";
}
