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
 * opcodes.h — CVM-64 opcode metadata, generated from opcodes.def.
 *
 * Provides:
 *   - enum cvm_opcode   (CVM_OP_ADD = 0x10, ...)
 *   - enum cvm_subop_id (index into cvm_subop_table)
 *   - cvm_opinfo_table[256], cvm_subop_table[]
 *   - inline field-extraction helpers and cvm_insn_words()
 *   - an operand-template parser (shared by assembler, disassembler, verifier)
 */
#ifndef CVM_OPCODES_H
#define CVM_OPCODES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Instruction formats (02-encoding.md §2) ─────────────────────────────── */
typedef enum cvm_format {
    CVM_FMT_NONE = 0,   /* reserved / private slot */
    CVM_FMT_R,          /* op | A | B | C | imm12                 */
    CVM_FMT_R4,         /* op | A | B | C | D | imm8              */
    CVM_FMT_I,          /* op | A | B | imm16                     */
    CVM_FMT_IL,         /* op | A | imm20                         */
    CVM_FMT_J,          /* op | imm24                             */
    CVM_FMT_BI,         /* op | A | imm8 | off12                  */
    CVM_FMT_BB,         /* op | A | bit6 | 00 | off12             */
    CVM_FMT_X,          /* op | A | B | C | s2 | disp10           */
    CVM_FMT_M,          /* op | A | B | C | sz2 | ord2 | 0(8)     */
    CVM_FMT_COUNT
} cvm_format;

/* ── Flags ───────────────────────────────────────────────────────────────── */
enum {
    CVM_F_TERM        = 1u << 0,   /* never falls through                        */
    CVM_F_BRANCH      = 1u << 1,   /* has a code-label target (or a jump table)  */
    CVM_F_COND        = 1u << 2,   /* may fall through even though it branches   */
    CVM_F_VARLEN      = 1u << 3,   /* length depends on the word (JMPT)          */
    CVM_F_LITERAL     = 1u << 4,   /* followed by literal words                  */
    CVM_F_CALL        = 1u << 5,   /* CALL / CALLR / HCALL                       */
    CVM_F_TAILCALL    = 1u << 6,   /* TCALL / TCALLR                             */
    CVM_F_NEEDS_FRAME = 1u << 7,   /* only valid in the *entered* frame state    */
    CVM_F_MAYTRAP     = 1u << 8,   /* may raise a trap                           */
    CVM_F_LOAD        = 1u << 9,   /* reads memory                               */
    CVM_F_STORE       = 1u << 10,  /* writes memory                              */
    CVM_F_ATOMIC      = 1u << 11,  /* takes .size and .order suffixes (format M) */
    CVM_F_ORDER       = 1u << 12,  /* takes an .order suffix only (FENCE)        */
    CVM_F_W32         = 1u << 13,  /* 32-bit operation, zero-extended result     */
    CVM_F_FP          = 1u << 14,  /* scalar floating point                      */
    CVM_F_VEC         = 1u << 15,  /* 128-bit vector                             */
    CVM_F_SUBOP       = 1u << 16,  /* base mnemonic needs a CVM_SUBOP variant    */
    CVM_F_SAFEPOINT   = 1u << 17,  /* POLL                                       */
    CVM_F_EXT         = 1u << 18,  /* extension escape (XOP)                     */
    CVM_F_LANE_IMM8   = 1u << 19,  /* lane type in imm8 (R4) instead of imm12    */
    CVM_F_RESERVED    = 1u << 20,  /* slot reserved by the standard              */
    CVM_F_PRIVATE     = 1u << 21,  /* row 0xF: implementation-private            */
    /* bits 24..29: allowed lane types, see CVM_LANES */
};

/* Vector lane types (02-encoding.md §5.6). Code = bit index. */
enum {
    CVM_LANE_B = 0, CVM_LANE_H = 1, CVM_LANE_W = 2,
    CVM_LANE_L = 3, CVM_LANE_S = 4, CVM_LANE_D = 5,
    CVM_LANE_COUNT = 6
};
#define CVM_L_B    (1u << CVM_LANE_B)
#define CVM_L_H    (1u << CVM_LANE_H)
#define CVM_L_W    (1u << CVM_LANE_W)
#define CVM_L_L    (1u << CVM_LANE_L)
#define CVM_L_S    (1u << CVM_LANE_S)
#define CVM_L_D    (1u << CVM_LANE_D)
#define CVM_L_INT  (CVM_L_B | CVM_L_H | CVM_L_W | CVM_L_L)
#define CVM_L_FP   (CVM_L_S | CVM_L_D)
#define CVM_L_ALL  (CVM_L_INT | CVM_L_FP)

#define CVM_LANES_SHIFT   24
#define CVM_LANES(mask)   ((uint32_t)(mask) << CVM_LANES_SHIFT)
#define CVM_FLAGS_LANES(flags) (((flags) >> CVM_LANES_SHIFT) & 0x3Fu)

/* Atomic size / ordering codes (format M) */
enum { CVM_SZ_8 = 0, CVM_SZ_16 = 1, CVM_SZ_32 = 2, CVM_SZ_64 = 3 };
enum { CVM_ORD_RELAXED = 0, CVM_ORD_ACQUIRE = 1, CVM_ORD_RELEASE = 2, CVM_ORD_SEQCST = 3 };

/* ── Opcode and sub-op enums ─────────────────────────────────────────────── */
typedef enum cvm_opcode {
#define CVM_OP(ID, mnem, op, fmt, words, operands, flags) CVM_OP_##ID = (op),
#include "opcodes.def"
    CVM_OP__PRIVATE_FIRST = 0xF0
} cvm_opcode;

typedef enum cvm_subop_id {
#define CVM_SUBOP(PARENT, ID, mnem, where, value, operands) CVM_SUB_##ID,
#include "opcodes.def"
    CVM_SUB__COUNT
} cvm_subop_id;

typedef enum cvm_subop_where {
    CVM_SUBOP_IMM12 = 0,   /* value ORed into imm12 (word bits 20..31) */
    CVM_SUBOP_A     = 1,   /* value placed in register field A          */
} cvm_subop_where;

/* ── Tables ──────────────────────────────────────────────────────────────── */
typedef struct cvm_opinfo {
    const char *name;       /* ID from opcodes.def, e.g. "FADD_D"; NULL if unused */
    const char *mnemonic;   /* NULL for reserved / private slots            */
    const char *operands;   /* operand template, see grammar below          */
    uint32_t    flags;      /* CVM_F_* | CVM_LANES(...)                     */
    uint8_t     opcode;
    uint8_t     format;     /* cvm_format                                   */
    uint8_t     words;      /* total words; 0 = variable (see insn_words)   */
} cvm_opinfo;

typedef struct cvm_subopinfo {
    const char *name;       /* ID from opcodes.def, e.g. "SEXT32"           */
    const char *mnemonic;
    const char *operands;
    uint16_t    value;      /* imm12 bits or field-A value                  */
    uint8_t     parent;     /* cvm_opcode                                   */
    uint8_t     where;      /* cvm_subop_where                              */
} cvm_subopinfo;

extern const cvm_opinfo    cvm_opinfo_table[256];
extern const cvm_subopinfo cvm_subop_table[CVM_SUB__COUNT];

/* Look up by mnemonic (exact match, case-sensitive, lowercase).
 * Ops flagged CVM_F_SUBOP are not returned by cvm_find_op. Returns -1 if absent. */
int cvm_find_op(const char *mnemonic);
int cvm_find_subop(const char *mnemonic);

/* Find the sub-op of `opcode` matching the instruction word `w`, or -1. */
int cvm_match_subop(uint32_t w);

/* ── Field extraction (02-encoding.md §2) ────────────────────────────────── */
static inline unsigned cvm_op(uint32_t w)     { return w & 0xFFu; }
static inline unsigned cvm_fa(uint32_t w)     { return (w >> 8)  & 15u; }
static inline unsigned cvm_fb(uint32_t w)     { return (w >> 12) & 15u; }
static inline unsigned cvm_fc(uint32_t w)     { return (w >> 16) & 15u; }
static inline unsigned cvm_fd(uint32_t w)     { return (w >> 20) & 15u; }   /* R4 */
static inline int32_t  cvm_imm12(uint32_t w)  { return (int32_t)w >> 20; }  /* R  */
static inline uint32_t cvm_uimm12(uint32_t w) { return w >> 20; }
static inline int32_t  cvm_imm8r4(uint32_t w) { return (int32_t)w >> 24; }  /* R4 */
static inline int32_t  cvm_imm16(uint32_t w)  { return (int32_t)w >> 16; }  /* I  */
static inline uint32_t cvm_uimm16(uint32_t w) { return w >> 16; }
static inline int32_t  cvm_imm20(uint32_t w)  { return (int32_t)w >> 12; }  /* IL */
static inline uint32_t cvm_uimm20(uint32_t w) { return w >> 12; }
static inline int32_t  cvm_imm24(uint32_t w)  { return (int32_t)w >> 8; }   /* J  */
static inline uint32_t cvm_uimm24(uint32_t w) { return w >> 8; }
static inline int32_t  cvm_off12(uint32_t w)  { return (int32_t)w >> 20; }  /* BI, BB */
static inline int32_t  cvm_bi_imm8(uint32_t w){ return (int8_t)(uint8_t)(w >> 12); }
static inline uint32_t cvm_bi_uimm8(uint32_t w){ return (w >> 12) & 0xFFu; }
static inline unsigned cvm_bb_bit(uint32_t w) { return (w >> 12) & 63u; }
static inline unsigned cvm_x_scale(uint32_t w){ return (w >> 20) & 3u; }    /* X  */
static inline int32_t  cvm_x_disp(uint32_t w) { return (int32_t)w >> 22; }
static inline unsigned cvm_m_size(uint32_t w) { return (w >> 20) & 3u; }    /* M  */
static inline unsigned cvm_m_order(uint32_t w){ return (w >> 22) & 3u; }
static inline unsigned cvm_lane(uint32_t w)   { return (w >> 20) & 7u; }    /* vector, R */
static inline unsigned cvm_lane_r4(uint32_t w){ return (w >> 24) & 7u; }    /* vector, R4 */

/* ENTER (02-encoding.md §2.2) */
static inline unsigned cvm_enter_mask(uint32_t w)  { return (w >> 8) & 0x3Fu; }
static inline uint32_t cvm_enter_frame(uint32_t w) { return (w >> 14) * 16u; }

/* Total instruction length in words, from the first word. 0 = invalid opcode. */
static inline unsigned cvm_insn_words(uint32_t w) {
    unsigned n = cvm_opinfo_table[w & 0xFFu].words;
    if (n == 0 && (w & 0xFFu) == CVM_OP_JMPT)
        n = 1u + (w >> 16);
    return n;
}

/* ── Operand templates ───────────────────────────────────────────────────────
 *
 * A template is a comma-separated list of tokens, in assembly order:
 *
 *   Registers:  <file><field>[access]
 *     file    r = GPR, v = vector/FP, x = depends on lane type (GPR for integer
 *             lanes, vector for FP lanes; VREDUCE)
 *     field   A | B | C | D
 *     access  (none) = read, '!' = write, '^' = read and write
 *
 *   Memory:     [rB+s16]        base + sign-extended imm16        (I)
 *               [rB+s12*8]      base + 8 * sign-extended imm12    (R: LDP/STP)
 *               [rB+rC<<s+s10]  base + index << scale + disp10    (X)
 *               [rB]            base only                          (M, R, R4)
 *
 *   Immediates: s8 u8 (BI imm8)   s16 u5 u6 (I imm16)   s20 (IL)   u24 (J)
 *               bit6 (BB)   vsh (imm12 bits 3..8)   lane (imm12 bits 3..6)
 *   Code:       @12 (BI/BB off12)   @16 (I imm16)   @24 (J imm24)
 *               fn20 (IL)   fn24 (J)   imp24 (J)   sym20 (IL)
 *   Special:    frame, mask (ENTER)   table (JMPT: imm16 = count + literal words)
 *               lit32 lit64 flit32 flit64 lit128 (trailing literal words)
 */
typedef enum cvm_opnd_kind {
    CVM_OPND_NONE = 0,
    CVM_OPND_GPR, CVM_OPND_VREG, CVM_OPND_LREG,          /* register        */
    CVM_OPND_MEM_D16, CVM_OPND_MEM_D12X8,                 /* memory          */
    CVM_OPND_MEM_IDX, CVM_OPND_MEM_BASE,
    CVM_OPND_S8, CVM_OPND_U8, CVM_OPND_S16, CVM_OPND_U5,  /* immediates      */
    CVM_OPND_U6, CVM_OPND_S20, CVM_OPND_U24, CVM_OPND_BIT6,
    CVM_OPND_VSH, CVM_OPND_LANE,
    CVM_OPND_REL12, CVM_OPND_REL16, CVM_OPND_REL24,       /* code            */
    CVM_OPND_FN20, CVM_OPND_FN24, CVM_OPND_IMP24, CVM_OPND_SYM20,
    CVM_OPND_FRAME, CVM_OPND_MASK, CVM_OPND_TABLE,        /* special         */
    CVM_OPND_LIT32, CVM_OPND_LIT64, CVM_OPND_FLIT32,
    CVM_OPND_FLIT64, CVM_OPND_LIT128,
    CVM_OPND__COUNT
} cvm_opnd_kind;

enum { CVM_FIELD_NONE = 0, CVM_FIELD_A, CVM_FIELD_B, CVM_FIELD_C, CVM_FIELD_D };
enum { CVM_ACC_READ = 1, CVM_ACC_WRITE = 2, CVM_ACC_RW = 3 };

typedef struct cvm_operand {
    uint8_t kind;     /* cvm_opnd_kind                                        */
    uint8_t field;    /* register field for registers; base field for memory  */
    uint8_t field2;   /* index field for MEM_IDX                              */
    uint8_t access;   /* registers only                                       */
} cvm_operand;

#define CVM_MAX_OPERANDS 6

/* Parse a template. Returns the operand count (0..CVM_MAX_OPERANDS), or -1
 * on a syntax error. */
int cvm_parse_operands(const char *tmpl, cvm_operand out[CVM_MAX_OPERANDS]);

/* The parsed operand template of an op (subop < 0) or sub-op, from a table
 * built once on first use (thread-safe). Returns the operand count, or -1
 * for reserved/private opcodes. */
int cvm_op_operands(unsigned opcode, int subop, const cvm_operand **tmpl);

/* Bits of the first instruction word that are defined for this op/sub-op:
 * opcode, sub-op selector, lane type, size/ordering and operand fields.
 * A word with any other bit set is invalid. 0 for reserved opcodes. */
uint32_t cvm_op_used_bits(unsigned opcode, int subop);

/* Everything a decoder, verifier or translator needs to know about one
 * op / sub-op without walking its operand template. Register-field sets
 * use bit (f - CVM_FIELD_A) for field f, i.e. bit 0 = A ... bit 3 = D. */
typedef struct cvm_opdesc {
    uint32_t used_bits;              /* see cvm_op_used_bits()                         */
    const cvm_operand *tmpl;         /* parsed operand template                        */
    int8_t  nops;                    /* operand count, -1 = undefined opcode           */
    uint8_t gpr_read, gpr_write;     /* fields that name general-purpose registers     */
    uint8_t vreg_read, vreg_write;   /* fields that name vector registers              */
    uint8_t lreg_read, lreg_write;   /* fields whose file depends on the lane type     */
    uint8_t mem;                     /* memory operand kind (CVM_OPND_MEM_*), 0 = none */
    uint8_t target;                  /* CVM_OPND_REL12/16/24 or CVM_OPND_TABLE, 0 = none */
    uint8_t index;                   /* CVM_OPND_FN20/FN24/IMP24/SYM20, 0 = none       */
    uint8_t lane_imm;                /* CVM_OPND_VSH or CVM_OPND_LANE, 0 = none        */
    uint8_t enter;                   /* has frame/mask operands (ENTER)                */
} cvm_opdesc;

/* Descriptor of an op (subop < 0) or sub-op; NULL if out of range. Built
 * once on first use, thread-safe. Undefined opcodes have nops = -1. */
const cvm_opdesc *cvm_op_desc(unsigned opcode, int subop);

/* Match the sub-op of an instruction word (or -1) and return the
 * descriptor of what the word encodes: the sub-op's if one matches, else
 * the opcode's. Faster than cvm_match_subop() + cvm_op_desc(). */
const cvm_opdesc *cvm_op_desc_for_word(uint32_t w, int *subop);

/* Number of literal words an operand kind implies (TABLE: 0, variable). */
unsigned cvm_opnd_literal_words(cvm_opnd_kind k);

const char *cvm_format_name(cvm_format f);
const char *cvm_opnd_kind_name(cvm_opnd_kind k);

#ifdef __cplusplus
}
#endif
#endif /* CVM_OPCODES_H */
