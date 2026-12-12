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
 * insn.h — structured instructions: encode to words and decode from words.
 *
 * Shared by the assembler (text -> cvm_insn -> words) and the disassembler
 * (words -> cvm_insn -> text). Encoding and decoding are both driven by the
 * operand templates in opcodes.def, so there is exactly one place that knows
 * where each operand lives in the instruction word.
 */
#ifndef CVM_INSN_H
#define CVM_INSN_H

#include <stddef.h>
#include <stdint.h>

#include "cvm/opcodes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Value of one operand. Which members are used depends on the operand kind:
 *   registers            reg
 *   memory               reg (base), reg2 (index, MEM_IDX), scale, disp (bytes)
 *   integer immediates   v
 *   code labels          v = word offset relative to the instruction
 *   fn/imp/sym indices   v
 *   frame                v = bytes;  mask: v = bit i set <=> s_i saved
 *   lit32                v;  lit64/flit32/flit64: lit[0];  lit128: lit[0] (low), lit[1]
 *   table                see cvm_insn.table */
typedef struct cvm_opval {
    int64_t  v;
    uint64_t lit[2];
    int32_t  disp;
    uint8_t  reg, reg2, scale;
} cvm_opval;

typedef struct cvm_insn {
    uint8_t  opcode;
    int16_t  subop;          /* cvm_subop_id, or -1                            */
    int8_t   lane;           /* CVM_LANE_*, or -1 if the op has no lane type   */
    int8_t   size;           /* CVM_SZ_* for atomics, else -1                  */
    int8_t   order;          /* CVM_ORD_* for atomics and FENCE, else -1       */
    uint8_t  nops;
    cvm_operand tmpl[CVM_MAX_OPERANDS];   /* from the operand template         */
    cvm_opval   val[CVM_MAX_OPERANDS];
    uint32_t       ntable;   /* JMPT: number of entries                        */
    const int32_t *table;    /* JMPT: word offsets relative to the instruction */
} cvm_insn;

/* Prepare `in` for `opcode` (and sub-op, or -1): parses the operand template,
 * clears values, sets lane/size/order to -1. Returns 0, or -1 if the opcode
 * or sub-op is not defined. */
int cvm_insn_init(cvm_insn *in, unsigned opcode, int subop);

/* The operand template for an instruction (the sub-op's if it has one). */
const char *cvm_insn_operands(unsigned opcode, int subop);

/* Fast validity check without building a cvm_insn: returns the instruction
 * length in words if cvm_decode() would accept it, else 0. Optionally
 * returns the sub-op (-1 if none) and lane type (-1 if none). */
unsigned cvm_insn_check(const uint32_t *words, size_t avail, int *subop, int *lane);

/* Allowed lane types for an instruction (0 = takes no lane suffix). */
unsigned cvm_insn_lanes(unsigned opcode, int subop);

/* Number of words cvm_encode will produce. */
unsigned cvm_insn_size(const cvm_insn *in);

/* Encode. Writes cvm_insn_size(in) words to out (cap = capacity in words).
 * Returns 0, or -1 with a message (naming the offending operand) in err. */
int cvm_encode(const cvm_insn *in, uint32_t *out, size_t cap, char *err, size_t errlen);

/* Decode the instruction at words[0] (avail = words available). Returns the
 * number of words consumed, or 0 if the words are not a valid instruction:
 * reserved/private opcode, truncated, unknown sub-op or lane type, or any
 * reserved bit set (checked by re-encoding and comparing).
 * For JMPT, out->table points into `words`. */
unsigned cvm_decode(const uint32_t *words, size_t avail, cvm_insn *out);

/* Names */
extern const char *const cvm_lane_suffix[CVM_LANE_COUNT];   /* "b","h","w","l","s","d" */
extern const char *const cvm_size_suffix[4];                /* "b","h","w","l"         */
extern const char *const cvm_order_suffix[4];               /* "rlx","acq","rel","sc"  */

/* ABI register names: "a0".."a5","t0".."t2","s0".."s5","sp" */
extern const char *const cvm_gpr_names[16];

#ifdef __cplusplus
}
#endif
#endif /* CVM_INSN_H */
