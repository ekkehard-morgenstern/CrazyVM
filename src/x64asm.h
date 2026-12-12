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
 * x64asm.h — the x86-64 encoder shared by the template JIT and the tests,
 * with a text front end for the subset of GNU as (Intel syntax) that the
 * templates produce (06 §4.4).
 *
 * The templates (src/x64.c) describe each host instruction as a mnemonic
 * id and structured operands. For the JIT they go straight into this
 * encoder (cvm__x64asm_insn); for cvm2asm they are printed as text. The
 * text front end (cvm__x64asm_parse) reads that text back into the same
 * structures, so tests can check that both paths give the same bytes, and
 * that both match GNU as (tests/test_x64asm.c).
 *
 * Encoding choices follow GNU as 2.40 exactly: short immediates, the
 * accumulator forms, jump relaxation (start short, grow what does not
 * reach, repeat) and NOP fill for code alignment.
 *
 * Sections: 0 code (NOP-aligned), 1 data (zero-aligned, laid out after the
 * code at a 16-byte boundary), 2 pending: code collected aside (the
 * out-of-line stubs of a function) until cvm__x64asm_flush appends it to
 * the code.
 */
#ifndef CVM_X64ASM_H
#define CVM_X64ASM_H

#include <stddef.h>
#include <stdint.h>

typedef struct cvm_x64asm cvm_x64asm;

enum {
#define M(id, name, kind, arg, pfx, oplen, o0, o1, o2, st, imm) X64_##id,
#include "x64_mnem.def"
#undef M
    X64_NMNEM
};

/* condition codes (jcc / setcc / cmovcc) */
enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };

enum { X64_NONE, X64_REG, X64_XMM, X64_IMM, X64_MEM, X64_SYM };
#define X64_NOSYM 0xFFFFFFFFu

typedef struct cvm_x64_op {
    uint8_t kind;
    uint8_t size;                 /* REG: 1 2 4 8; MEM: 0 (unsized) 1 2 4 8 16  */
    uint8_t reg;                  /* REG / XMM                                  */
    int8_t base, index;           /* MEM: host registers, -1 = none             */
    uint8_t scale;                /* MEM: 0-3                                   */
    uint8_t seg;                  /* MEM: 0, 0x64 (fs), 0x65 (gs)               */
    uint8_t addr32;               /* MEM: 32-bit address registers              */
    uint8_t rip;                  /* MEM: [rip + sym + val]                     */
    uint8_t tls;                  /* MEM: [tpoff + val] (the runtime's TLS)     */
    uint32_t sym;                 /* MEM with rip, SYM                          */
    int64_t val;                  /* MEM: displacement; IMM: value              */
} cvm_x64_op;

cvm_x64asm *cvm__x64asm_new(void);
void cvm__x64asm_free(cvm_x64asm *a);

/* Symbols: a new unnamed label, or an external one with an absolute value
 * (for `call sym`, `[rip + sym]`). X64_NOSYM when out of memory. */
uint32_t cvm__x64asm_newsym(cvm_x64asm *a);
uint32_t cvm__x64asm_extern(cvm_x64asm *a, const char *name, uint64_t value);
/* The value TLS operands are relative to (text: cvm__aot_tls@tpoff). */
void cvm__x64asm_tpoff(cvm_x64asm *a, int64_t tpoff);

/* The direct interface. Errors (operands an instruction has no form for)
 * are internal errors of the caller: -1, and the message is kept for
 * cvm__x64asm_layout to report. */
void cvm__x64asm_section(cvm_x64asm *a, int section);
int  cvm__x64asm_insn(cvm_x64asm *a, int mnem, int cc, const cvm_x64_op *ops, int nops);
int  cvm__x64asm_define(cvm_x64asm *a, uint32_t sym);
int  cvm__x64asm_align(cvm_x64asm *a, unsigned bytes);
int  cvm__x64asm_long(cvm_x64asm *a, uint32_t sym, uint32_t minus, int64_t add);   /* sym - minus, sym, or add (sym = X64_NOSYM) */
void cvm__x64asm_flush(cvm_x64asm *a);
const char *cvm__x64asm_mnem_name(int mnem);
const char *cvm__x64asm_cc_name(int cc);

/* The text front end: parse assembler text into the given section (0 or
 * 1). Labels are named symbols. 0, or -1 with a message. */
int cvm__x64asm_parse(cvm_x64asm *a, const char *text, size_t len, int section, char *err, size_t errlen);

/* Choose jump sizes and lay everything out. Returns the total size, or
 * (size_t)-1 with a message (undefined label, an earlier error, ...). */
size_t cvm__x64asm_layout(cvm_x64asm *a, char *err, size_t errlen);

/* Write the bytes for a load address `base`. 0, or -1 with a message (a
 * rel32 out of range, ...). */
int cvm__x64asm_emit(cvm_x64asm *a, uint8_t *out, uint64_t base, char *err, size_t errlen);

/* After layout: the offset of a label, by symbol or by name. 0, or -1. */
int cvm__x64asm_symoff(const cvm_x64asm *a, uint32_t sym, uint32_t *off);
int cvm__x64asm_label(const cvm_x64asm *a, const char *name, uint32_t *off);

/* After layout: the line (text front end: source line, per parse call;
 * direct: the instruction's sequence number) of the item covering byte
 * `off`, and its section; for diagnostics. 0 or -1. */
int cvm__x64asm_line_at(const cvm_x64asm *a, uint32_t off, int *section, uint32_t *line);

/* After layout: where the data section starts. */
uint32_t cvm__x64asm_data_start(const cvm_x64asm *a);

#endif
