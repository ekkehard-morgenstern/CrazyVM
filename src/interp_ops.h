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
 * interp_ops.h — one handler per opcode, included by interp.c in either
 * dispatch mode. In scope: t (thread), pc (this instruction), r (= t->r),
 * w (this instruction word). Every handler ends in NEXT, JUMP, DISPATCH,
 * a call/return macro, or TRAP; none falls through.
 *
 * Included once per memory profile (CVM_SBX = 0 native, 1 sandbox): LDn/STn/HA
 * translate VM addresses, and a few handlers differ by profile (#if CVM_SBX).
 *
 * Semantics: 03-instruction-set.md (section numbers below).
 */

/* ── §1 Control (row 0) ── */

OP(NOP)     { NEXT(1); }
OP(TRAP)    { TRAP(CVM_TRAP_USER, cvm_uimm24(w)); }
OP(POLL)    { if (cvm__poll(t)) TRAP(CVM_TRAP_INTERRUPTED, 0); NEXT(1); }
OP(CALL)    { DO_CALL(cvm_uimm24(w), pc + 1); }
OP(CALLR)   {
    int64_t f = FNREF_FUNC(r[FA]);
    if (f < 0) TRAP(CVM_TRAP_BAD_FNREF, 0);
    DO_CALL((uint32_t)f, pc + 1);
}
OP(TCALL)   { DO_TCALL(cvm_uimm24(w)); }
OP(TCALLR)  {
    int64_t f = FNREF_FUNC(r[FA]);
    if (f < 0) TRAP(CVM_TRAP_BAD_FNREF, 0);
    DO_TCALL((uint32_t)f);
}
OP(RET) {
    cvm_cframe *cf = --t->cframe_top;
    teardown(t, cf);
    if (!cf->ret_pc) return 0;          /* back to cvm_invoke */
    pc = cf->ret_pc;
    DISPATCH();
}
OP(JMP)     { JUMP(cvm_imm24(w)); }
OP(JMPT) {
    uint64_t i = r[FA];
    uint32_t n = w >> 16;
    if (i < n) JUMP((int32_t)pc[1 + i]);
    NEXT(1 + n);
}
OP(HCALL) {
    const cvm_host_func *h = &t->inst->imports[cvm_uimm24(w)];
    NOTE_PC();                          /* a region fault in host code is reported here */
    int rc = h->fn(t, h->ctx);
    if (rc) TRAP(CVM_TRAP_HOST, (uint32_t)rc);
    NEXT(1);
}
OP(ENTER) {
    cvm_cframe *cf = t->cframe_top - 1;
    uint32_t frame = cvm_enter_frame(w), mask = cvm_enter_mask(w);
    if (r[15] - t->stack_lo < frame) TRAP(CVM_TRAP_STACK_OVERFLOW, 0);
    cf->entered = 1;
    cf->mask = (uint8_t)mask;
    for (unsigned i = 0; i < 6; i++)
        if (mask & (1u << i)) cf->saved[i] = r[9 + i];
    r[15] -= frame;
    NEXT(1);
}
OP(ALLOCA) {
    uint64_t n = r[FB], avail = t->alloca_limit - t->alloca_ptr;
    if (n > avail || ((n + 15) & ~(uint64_t)15) > avail) TRAP(CVM_TRAP_STACK_OVERFLOW, 0);
    r[FA] = t->alloca_ptr;
    t->alloca_ptr += (n + 15) & ~(uint64_t)15;
    NEXT(1);
}
OP(UNREACH) { TRAP(CVM_TRAP_UNREACHABLE, 0); }
OP(BRK)     { TRAP(CVM_TRAP_BREAK, cvm_uimm24(w)); }
OP(XOP)     { TRAP(CVM_TRAP_UNREACHABLE, 0); }   /* rejected by the verifier */

/* ── §2 64-bit ALU (row 1) ── */

OP(ADD)   { r[FA] = r[FB] + r[FC]; NEXT(1); }
OP(SUB)   { r[FA] = r[FB] - r[FC]; NEXT(1); }
OP(MUL)   { r[FA] = r[FB] * r[FC]; NEXT(1); }
OP(MULH)  { r[FA] = (uint64_t)(((cvm_i128)(int64_t)r[FB] * (int64_t)r[FC]) >> 64); NEXT(1); }
OP(MULHU) { r[FA] = (uint64_t)(((cvm_u128)r[FB] * r[FC]) >> 64); NEXT(1); }
OP(DIV) {
    int64_t b = (int64_t)r[FB], c = (int64_t)r[FC];
    if (c == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = (b == INT64_MIN && c == -1) ? (uint64_t)INT64_MIN : (uint64_t)(b / c);
    NEXT(1);
}
OP(DIVU) {
    if (r[FC] == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = r[FB] / r[FC];
    NEXT(1);
}
OP(REM) {
    int64_t b = (int64_t)r[FB], c = (int64_t)r[FC];
    if (c == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = (c == -1) ? 0 : (uint64_t)(b % c);
    NEXT(1);
}
OP(REMU) {
    if (r[FC] == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = r[FB] % r[FC];
    NEXT(1);
}
OP(AND) { r[FA] = r[FB] & r[FC]; NEXT(1); }
OP(OR)  { r[FA] = r[FB] | r[FC]; NEXT(1); }
OP(XOR) { r[FA] = r[FB] ^ r[FC]; NEXT(1); }
OP(SHL) { r[FA] = r[FB] << (r[FC] & 63); NEXT(1); }
OP(SHR) { r[FA] = r[FB] >> (r[FC] & 63); NEXT(1); }
OP(SAR) { r[FA] = (uint64_t)((int64_t)r[FB] >> (r[FC] & 63)); NEXT(1); }
OP(ROR) { r[FA] = ror64(r[FB], (unsigned)r[FC]); NEXT(1); }

/* ── §3 32-bit ALU (row 2): low 32 bits in, zero-extended result ── */

#define W32(x) ((uint64_t)(uint32_t)(x))
OP(ADDW)   { r[FA] = W32(r[FB] + r[FC]); NEXT(1); }
OP(SUBW)   { r[FA] = W32(r[FB] - r[FC]); NEXT(1); }
OP(MULW)   { r[FA] = W32((uint32_t)r[FB] * (uint32_t)r[FC]); NEXT(1); }
OP(MULHW)  { r[FA] = W32(((int64_t)(int32_t)r[FB] * (int32_t)r[FC]) >> 32); NEXT(1); }
OP(MULHUW) { r[FA] = W32(((uint64_t)(uint32_t)r[FB] * (uint32_t)r[FC]) >> 32); NEXT(1); }
OP(DIVW) {
    int32_t b = (int32_t)r[FB], c = (int32_t)r[FC];
    if (c == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = W32((b == INT32_MIN && c == -1) ? INT32_MIN : b / c);
    NEXT(1);
}
OP(DIVUW) {
    uint32_t b = (uint32_t)r[FB], c = (uint32_t)r[FC];
    if (c == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = b / c;
    NEXT(1);
}
OP(REMW) {
    int32_t b = (int32_t)r[FB], c = (int32_t)r[FC];
    if (c == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = W32(c == -1 ? 0 : b % c);
    NEXT(1);
}
OP(REMUW) {
    uint32_t b = (uint32_t)r[FB], c = (uint32_t)r[FC];
    if (c == 0) TRAP(CVM_TRAP_DIV_ZERO, 0);
    r[FA] = b % c;
    NEXT(1);
}
OP(ANDW) { r[FA] = W32(r[FB] & r[FC]); NEXT(1); }
OP(ORW)  { r[FA] = W32(r[FB] | r[FC]); NEXT(1); }
OP(XORW) { r[FA] = W32(r[FB] ^ r[FC]); NEXT(1); }
OP(SHLW) { r[FA] = W32((uint32_t)r[FB] << (r[FC] & 31)); NEXT(1); }
OP(SHRW) { r[FA] = W32((uint32_t)r[FB] >> (r[FC] & 31)); NEXT(1); }
OP(SARW) { r[FA] = W32((int32_t)r[FB] >> (r[FC] & 31)); NEXT(1); }
OP(RORW) { r[FA] = ror32((uint32_t)r[FB], (unsigned)r[FC]); NEXT(1); }

/* ── §4 Immediates and constants (row 3) ── */

#define SIMM ((uint64_t)(int64_t)cvm_imm16(w))
#define SHAMT ((w >> 16) & 63)
OP(ADDI)  { r[FA] = r[FB] + SIMM; NEXT(1); }
OP(ADDIW) { r[FA] = W32(r[FB] + SIMM); NEXT(1); }
OP(MULI)  { r[FA] = r[FB] * SIMM; NEXT(1); }
OP(ANDI)  { r[FA] = r[FB] & SIMM; NEXT(1); }
OP(ORI)   { r[FA] = r[FB] | SIMM; NEXT(1); }
OP(XORI)  { r[FA] = r[FB] ^ SIMM; NEXT(1); }
OP(SHLI)  { r[FA] = r[FB] << SHAMT; NEXT(1); }
OP(SHRI)  { r[FA] = r[FB] >> SHAMT; NEXT(1); }
OP(SARI)  { r[FA] = (uint64_t)((int64_t)r[FB] >> SHAMT); NEXT(1); }
OP(RORI)  { r[FA] = ror64(r[FB], SHAMT); NEXT(1); }
OP(SHLIW) { r[FA] = W32((uint32_t)r[FB] << (SHAMT & 31)); NEXT(1); }
OP(SHRIW) { r[FA] = W32((uint32_t)r[FB] >> (SHAMT & 31)); NEXT(1); }
OP(SARIW) { r[FA] = W32((int32_t)r[FB] >> (SHAMT & 31)); NEXT(1); }
OP(LI)    { r[FA] = (uint64_t)(int64_t)cvm_imm20(w); NEXT(1); }
OP(LI32)  { r[FA] = sx32(pc[1]); NEXT(2); }
OP(LI64)  { r[FA] = pc[1] | (uint64_t)pc[2] << 32; NEXT(3); }

/* ── §5 Compare, select, move, bits (row 4) ── */

#define SB ((int64_t)r[FB])
#define SC ((int64_t)r[FC])
OP(MOV)  { r[FA] = r[FB]; NEXT(1); }
OP(NEG)  { r[FA] = 0 - r[FB]; NEXT(1); }
OP(NOT)  { r[FA] = ~r[FB]; NEXT(1); }
OP(SEQ)  { r[FA] = r[FB] == r[FC]; NEXT(1); }
OP(SNE)  { r[FA] = r[FB] != r[FC]; NEXT(1); }
OP(SLT)  { r[FA] = SB < SC; NEXT(1); }
OP(SLTU) { r[FA] = r[FB] < r[FC]; NEXT(1); }
OP(SLE)  { r[FA] = SB <= SC; NEXT(1); }
OP(SLEU) { r[FA] = r[FB] <= r[FC]; NEXT(1); }
OP(CSEL) { r[FA] = r[FB] ? r[FC] : r[FD]; NEXT(1); }
OP(MIN)  { r[FA] = SB < SC ? r[FB] : r[FC]; NEXT(1); }
OP(MAX)  { r[FA] = SB > SC ? r[FB] : r[FC]; NEXT(1); }
OP(MINU) { r[FA] = r[FB] < r[FC] ? r[FB] : r[FC]; NEXT(1); }
OP(MAXU) { r[FA] = r[FB] > r[FC] ? r[FB] : r[FC]; NEXT(1); }
OP(EXT)  { r[FA] = ext(cvm_uimm12(w), r[FB]); NEXT(1); }
OP(BITOP){ r[FA] = bitop(cvm_uimm12(w), r[FB]); NEXT(1); }

/* ── §5.1 Extra integer ops (row E) ── */

OP(SEQI)  { r[FA] = r[FB] == SIMM; NEXT(1); }
OP(SNEI)  { r[FA] = r[FB] != SIMM; NEXT(1); }
OP(SLTI)  { r[FA] = SB < (int64_t)SIMM; NEXT(1); }
OP(SLTUI) { r[FA] = r[FB] < SIMM; NEXT(1); }
OP(SGTI)  { r[FA] = SB > (int64_t)SIMM; NEXT(1); }
OP(SGTUI) { r[FA] = r[FB] > SIMM; NEXT(1); }
OP(ANDN)  { r[FA] = r[FB] & ~r[FC]; NEXT(1); }
OP(MADD)  { r[FA] = r[FB] * r[FC] + r[FD]; NEXT(1); }
OP(MSUB)  { r[FA] = r[FD] - r[FB] * r[FC]; NEXT(1); }
OP(ADDT) {
    int64_t x;
    if (__builtin_add_overflow(SB, SC, &x)) TRAP(CVM_TRAP_OVERFLOW, 0);
    r[FA] = (uint64_t)x;
    NEXT(1);
}
OP(SUBT) {
    int64_t x;
    if (__builtin_sub_overflow(SB, SC, &x)) TRAP(CVM_TRAP_OVERFLOW, 0);
    r[FA] = (uint64_t)x;
    NEXT(1);
}
OP(MULT) {
    int64_t x;
    if (__builtin_mul_overflow(SB, SC, &x)) TRAP(CVM_TRAP_OVERFLOW, 0);
    r[FA] = (uint64_t)x;
    NEXT(1);
}
OP(CHK)   { if (r[FA] >= r[FB]) TRAP(CVM_TRAP_BOUNDS, 0); NEXT(1); }

/* ── §6 Branches (row 5) ── */

#define SA ((int64_t)r[FA])
#define BR(cond, off) do { if (cond) JUMP(off); NEXT(1); } while (0)
OP(BEQ)   { BR(r[FA] == r[FB], cvm_imm16(w)); }
OP(BNE)   { BR(r[FA] != r[FB], cvm_imm16(w)); }
OP(BLT)   { BR(SA < SB, cvm_imm16(w)); }
OP(BGE)   { BR(SA >= SB, cvm_imm16(w)); }
OP(BLTU)  { BR(r[FA] < r[FB], cvm_imm16(w)); }
OP(BGEU)  { BR(r[FA] >= r[FB], cvm_imm16(w)); }
OP(BEQI)  { BR(SA == cvm_bi_imm8(w), cvm_off12(w)); }
OP(BNEI)  { BR(SA != cvm_bi_imm8(w), cvm_off12(w)); }
OP(BLTI)  { BR(SA < cvm_bi_imm8(w), cvm_off12(w)); }
OP(BLEI)  { BR(SA <= cvm_bi_imm8(w), cvm_off12(w)); }
OP(BGTI)  { BR(SA > cvm_bi_imm8(w), cvm_off12(w)); }
OP(BGEI)  { BR(SA >= cvm_bi_imm8(w), cvm_off12(w)); }
OP(BLTUI) { BR(r[FA] < cvm_bi_uimm8(w), cvm_off12(w)); }
OP(BGEUI) { BR(r[FA] >= cvm_bi_uimm8(w), cvm_off12(w)); }
OP(BBS)   { BR((r[FA] >> cvm_bb_bit(w)) & 1, cvm_off12(w)); }
OP(BBC)   { BR(!((r[FA] >> cvm_bb_bit(w)) & 1), cvm_off12(w)); }

/* ── §7 Loads (row 6) ── */

#define EA_I (r[FB] + SIMM)
OP(LD8U)  { r[FA] = LD8(EA_I); NEXT(1); }
OP(LD8S)  { r[FA] = sx8(LD8(EA_I)); NEXT(1); }
OP(LD16U) { r[FA] = LD16(EA_I); NEXT(1); }
OP(LD16S) { r[FA] = sx16(LD16(EA_I)); NEXT(1); }
OP(LD32U) { r[FA] = LD32(EA_I); NEXT(1); }
OP(LD32S) { r[FA] = sx32(LD32(EA_I)); NEXT(1); }
OP(LD64)  { r[FA] = LD64(EA_I); NEXT(1); }
OP(LDP) {
    uint64_t ea = r[FB] + (uint64_t)((int64_t)cvm_imm12(w) * 8);
    uint64_t x = LD64(ea), y = LD64(ea + 8);   /* both loads before either write */
    r[FA] = x;
    r[FC] = y;
    NEXT(1);
}
OP(LDX8U)  { r[FA] = LD8(EA_X(r, w)); NEXT(1); }
OP(LDX8S)  { r[FA] = sx8(LD8(EA_X(r, w))); NEXT(1); }
OP(LDX16U) { r[FA] = LD16(EA_X(r, w)); NEXT(1); }
OP(LDX16S) { r[FA] = sx16(LD16(EA_X(r, w))); NEXT(1); }
OP(LDX32U) { r[FA] = LD32(EA_X(r, w)); NEXT(1); }
OP(LDX32S) { r[FA] = sx32(LD32(EA_X(r, w))); NEXT(1); }
OP(LDX64)  { r[FA] = LD64(EA_X(r, w)); NEXT(1); }
OP(LEAX)   { r[FA] = EA_X(r, w); NEXT(1); }

/* ── §8 Stores and memory utilities (row 7) ── */

OP(ST8)   { ST8(EA_I, r[FA]); NEXT(1); }
OP(ST16)  { ST16(EA_I, r[FA]); NEXT(1); }
OP(ST32)  { ST32(EA_I, r[FA]); NEXT(1); }
OP(ST64)  { ST64(EA_I, r[FA]); NEXT(1); }
OP(STX8)  { ST8(EA_X(r, w), r[FA]); NEXT(1); }
OP(STX16) { ST16(EA_X(r, w), r[FA]); NEXT(1); }
OP(STX32) { ST32(EA_X(r, w), r[FA]); NEXT(1); }
OP(STX64) { ST64(EA_X(r, w), r[FA]); NEXT(1); }
OP(STP) {
    uint64_t ea = r[FB] + (uint64_t)((int64_t)cvm_imm12(w) * 8);
    ST64(ea, r[FA]);
    ST64(ea + 8, r[FC]);
    NEXT(1);
}
OP(PREFETCH) { NEXT(1); }   /* a hint; never traps */
#if CVM_SBX
/* A range may not wrap around the end of the region: that is a MEM_FAULT
 * before any byte is written. Inside the region, uncommitted pages fault. */
#define RANGE_OK(a, n) ((n) <= (UINT64_C(1) << 32) - (uint32_t)(a))
OP(MCOPY) {
    uint64_t n = r[FC];
    if (!n) NEXT(1);
    if (!RANGE_OK(r[FA], n) || !RANGE_OK(r[FB], n)) TRAP(CVM_TRAP_MEM_FAULT, 0);
    NOTE_PC();
    if ((uint32_t)r[FA] == (uint32_t)r[FB]) probe(HA_(r[FA]), n);   /* memmove would skip it */
    else memmove(HA_(r[FA]), HA_(r[FB]), (size_t)n);
    NEXT(1);
}
OP(MFILL) {
    uint64_t n = r[FC];
    if (!n) NEXT(1);
    if (!RANGE_OK(r[FA], n)) TRAP(CVM_TRAP_MEM_FAULT, 0);
    memset(HA(r[FA]), (int)(uint8_t)r[FB], (size_t)n);
    NEXT(1);
}
OP(LFN)   { r[FA] = (uint64_t)cvm_uimm20(w) + 1; NEXT(1); }      /* index + 1: 0 stays null */
#else
OP(MCOPY) { if (r[FC]) memmove(HA(r[FA]), HA(r[FB]), (size_t)r[FC]); NEXT(1); }
OP(MFILL) { if (r[FC]) memset(HA(r[FA]), (int)(uint8_t)r[FB], (size_t)r[FC]); NEXT(1); }
OP(LFN)   { r[FA] = (uint64_t)(uintptr_t)&t->inst->fdesc[cvm_uimm20(w)]; NEXT(1); }
#endif
OP(LGA)   { r[FA] = t->inst->sym_addr[cvm_uimm20(w)]; NEXT(1); }
OP(ARGP)  { r[FA] = t->cframe_top[-1].entry_sp + SIMM; NEXT(1); }

/* ── §9 Atomics (row 8) ── */

#define ATOMIC(op) do { \
    unsigned sz_ = cvm_m_size(w); \
    uint64_t ea_ = r[FB]; \
    if (ea_ & ((1u << sz_) - 1)) TRAP(CVM_TRAP_MISALIGNED_ATOMIC, 0); \
    uint64_t old_ = atomic_op((op), sz_, HA(ea_), r[FA], r[FC]); \
    if ((op) != CVM_OP_AST) r[FA] = old_; \
    NEXT(1); \
} while (0)
OP(ALD)   { ATOMIC(CVM_OP_ALD); }
OP(AST)   { ATOMIC(CVM_OP_AST); }
OP(AXCHG) { ATOMIC(CVM_OP_AXCHG); }
OP(ACAS)  { ATOMIC(CVM_OP_ACAS); }
OP(AADD)  { ATOMIC(CVM_OP_AADD); }
OP(AAND)  { ATOMIC(CVM_OP_AAND); }
OP(AOR)   { ATOMIC(CVM_OP_AOR); }
OP(AXOR)  { ATOMIC(CVM_OP_AXOR); }
OP(FENCE) { if (cvm_m_order(w)) __atomic_thread_fence(__ATOMIC_SEQ_CST); NEXT(1); }
OP(WAIT) {
    if (r[FB] & 3) TRAP(CVM_TRAP_MISALIGNED_ATOMIC, 0);
#if CVM_SBX
    /* checked up front: cvm__wait reads the word while holding a lock */
    void *p_ = cvm__sbx_ptr(t->inst, (uint32_t)r[FB], 4);
    if (!p_) TRAP(CVM_TRAP_MEM_FAULT, 0);
    r[FA] = cvm__wait(t->inst, (uint64_t)(uintptr_t)p_, (uint32_t)r[FC], (int64_t)r[FD]);
#else
    r[FA] = cvm__wait(t->inst, r[FB], (uint32_t)r[FC], (int64_t)r[FD]);
#endif
    NEXT(1);
}
OP(NOTIFY) {
    if (r[FB] & 3) TRAP(CVM_TRAP_MISALIGNED_ATOMIC, 0);
    r[FA] = cvm__notify(t->inst, (uint64_t)(uintptr_t)HA(r[FB]), r[FC]);   /* keyed by host address */
    NEXT(1);
}

/* ── §10 Scalar floating point (rows 9 = .d, A = .s) ── */

#define VB_D V(FB).d[0]
#define VC_D V(FC).d[0]
#define VB_S V(FB).s[0]
#define VC_S V(FC).s[0]
OP(FADD_D)  { set_d(&V(FA), cd(VB_D + VC_D)); NEXT(1); }
OP(FSUB_D)  { set_d(&V(FA), cd(VB_D - VC_D)); NEXT(1); }
OP(FMUL_D)  { set_d(&V(FA), cd(VB_D * VC_D)); NEXT(1); }
OP(FDIV_D)  { set_d(&V(FA), cd(VB_D / VC_D)); NEXT(1); }
OP(FSQRT_D) { set_d(&V(FA), cd(sqrt(VB_D))); NEXT(1); }
OP(FMIN_D)  { set_d(&V(FA), dbits(fmin_d(VB_D, VC_D))); NEXT(1); }
OP(FMAX_D)  { set_d(&V(FA), dbits(fmax_d(VB_D, VC_D))); NEXT(1); }
OP(FMADD_D) { set_d(&V(FA), cd(fma(VB_D, VC_D, V(FD).d[0]))); NEXT(1); }
OP(FNEG_D)  { set_d(&V(FA), V(FB).l[0] ^ 0x8000000000000000ull); NEXT(1); }
OP(FABS_D)  { set_d(&V(FA), V(FB).l[0] & 0x7FFFFFFFFFFFFFFFull); NEXT(1); }
OP(FEQ_D)   { r[FA] = VB_D == VC_D; NEXT(1); }
OP(FLT_D)   { r[FA] = VB_D < VC_D; NEXT(1); }
OP(FLE_D)   { r[FA] = VB_D <= VC_D; NEXT(1); }
OP(FMOV_D)  { set_d(&V(FA), V(FB).l[0]); NEXT(1); }
OP(FROUND_D){ set_d(&V(FA), cd(round_d(cvm_uimm12(w), VB_D))); NEXT(1); }
OP(FSGNJ_D) {
    set_d(&V(FA), (V(FB).l[0] & 0x7FFFFFFFFFFFFFFFull) | (V(FC).l[0] & 0x8000000000000000ull));
    NEXT(1);
}
OP(FADD_S)  { set_s(&V(FA), cs(VB_S + VC_S)); NEXT(1); }
OP(FSUB_S)  { set_s(&V(FA), cs(VB_S - VC_S)); NEXT(1); }
OP(FMUL_S)  { set_s(&V(FA), cs(VB_S * VC_S)); NEXT(1); }
OP(FDIV_S)  { set_s(&V(FA), cs(VB_S / VC_S)); NEXT(1); }
OP(FSQRT_S) { set_s(&V(FA), cs(sqrtf(VB_S))); NEXT(1); }
OP(FMIN_S)  { set_s(&V(FA), sbits(fmin_s(VB_S, VC_S))); NEXT(1); }
OP(FMAX_S)  { set_s(&V(FA), sbits(fmax_s(VB_S, VC_S))); NEXT(1); }
OP(FMADD_S) { set_s(&V(FA), cs(fmaf(VB_S, VC_S, V(FD).s[0]))); NEXT(1); }
OP(FNEG_S)  { set_s(&V(FA), V(FB).w[0] ^ 0x80000000u); NEXT(1); }
OP(FABS_S)  { set_s(&V(FA), V(FB).w[0] & 0x7FFFFFFFu); NEXT(1); }
OP(FEQ_S)   { r[FA] = VB_S == VC_S; NEXT(1); }
OP(FLT_S)   { r[FA] = VB_S < VC_S; NEXT(1); }
OP(FLE_S)   { r[FA] = VB_S <= VC_S; NEXT(1); }
OP(FMOV_S)  { set_s(&V(FA), V(FB).w[0]); NEXT(1); }
OP(FROUND_S){ set_s(&V(FA), cs(round_s(cvm_uimm12(w), VB_S))); NEXT(1); }
OP(FSGNJ_S) { set_s(&V(FA), (V(FB).w[0] & 0x7FFFFFFFu) | (V(FC).w[0] & 0x80000000u)); NEXT(1); }

/* ── §10.1 FP memory, conversion, constants (row B) ── */

OP(FLD_S)  { set_s(&V(FA), (uint32_t)LD32(EA_I)); NEXT(1); }
OP(FLD_D)  { set_d(&V(FA), LD64(EA_I)); NEXT(1); }
OP(FST_S)  { ST32(EA_I, V(FA).w[0]); NEXT(1); }
OP(FST_D)  { ST64(EA_I, V(FA).l[0]); NEXT(1); }
OP(FLDX_S) { set_s(&V(FA), (uint32_t)LD32(EA_X(r, w))); NEXT(1); }
OP(FLDX_D) { set_d(&V(FA), LD64(EA_X(r, w))); NEXT(1); }
OP(FSTX_S) { ST32(EA_X(r, w), V(FA).w[0]); NEXT(1); }
OP(FSTX_D) { ST64(EA_X(r, w), V(FA).l[0]); NEXT(1); }
OP(VLD)    { memcpy(&V(FA), HA(EA_I), 16); NEXT(1); }
OP(VST)    { memcpy(HA(EA_I), &V(FA), 16); NEXT(1); }
OP(CVT)    { cvt(t, w); NEXT(1); }
OP(FMVG)   { r[FA] = cvm_uimm12(w) ? (uint64_t)V(FB).w[0] : V(FB).l[0]; NEXT(1); }
OP(FMVF) {
    if (cvm_uimm12(w)) set_s(&V(FA), (uint32_t)r[FB]);
    else               set_d(&V(FA), r[FB]);
    NEXT(1);
}
OP(FLI_D)  { set_d(&V(FA), pc[1] | (uint64_t)pc[2] << 32); NEXT(3); }
OP(FLI_S)  { set_s(&V(FA), pc[1]); NEXT(2); }

/* ── §11 Vectors (rows C, D) ── */

OP(VADD)    { vbin(t, w); NEXT(1); }
OP(VSUB)    { vbin(t, w); NEXT(1); }
OP(VMUL)    { vbin(t, w); NEXT(1); }
OP(VAND)    { V(FA).l[0] = V(FB).l[0] & V(FC).l[0]; V(FA).l[1] = V(FB).l[1] & V(FC).l[1]; NEXT(1); }
OP(VOR)     { V(FA).l[0] = V(FB).l[0] | V(FC).l[0]; V(FA).l[1] = V(FB).l[1] | V(FC).l[1]; NEXT(1); }
OP(VXOR)    { V(FA).l[0] = V(FB).l[0] ^ V(FC).l[0]; V(FA).l[1] = V(FB).l[1] ^ V(FC).l[1]; NEXT(1); }
OP(VANDN)   { V(FA).l[0] = V(FB).l[0] & ~V(FC).l[0]; V(FA).l[1] = V(FB).l[1] & ~V(FC).l[1]; NEXT(1); }
OP(VMIN)    { vbin(t, w); NEXT(1); }
OP(VMAX)    { vbin(t, w); NEXT(1); }
OP(VMINU)   { vbin(t, w); NEXT(1); }
OP(VMAXU)   { vbin(t, w); NEXT(1); }
OP(VCMPEQ)  { vbin(t, w); NEXT(1); }
OP(VCMPLT)  { vbin(t, w); NEXT(1); }
OP(VCMPLTU) { vbin(t, w); NEXT(1); }
OP(VSHLI)   { vun(t, w); NEXT(1); }
OP(VSHRI)   { vun(t, w); NEXT(1); }
OP(VSPLAT)  { vmove(t, w); NEXT(1); }
OP(VEXTRACT){ vmove(t, w); NEXT(1); }
OP(VINSERT) { vmove(t, w); NEXT(1); }
OP(VPERM)   { vmove(t, w); NEXT(1); }
OP(VSEL) {
    for (unsigned i = 0; i < 2; i++)
        V(FA).l[i] = (V(FB).l[i] & V(FD).l[i]) | (V(FC).l[i] & ~V(FD).l[i]);
    NEXT(1);
}
OP(VFMA)    { vfma(t, w); NEXT(1); }
OP(VDIV)    { vbin(t, w); NEXT(1); }
OP(VSQRT)   { vun(t, w); NEXT(1); }
OP(VNEG)    { vun(t, w); NEXT(1); }
OP(VABS)    { vun(t, w); NEXT(1); }
OP(VREDUCE) { vreduce(t, w); NEXT(1); }
OP(VMOVMSK) { vmove(t, w); NEXT(1); }
OP(VCVT)    { vcvt(t, w); NEXT(1); }
OP(VZIP)    { vzip(t, w); NEXT(1); }
OP(VLI) {
    V(FA).l[0] = pc[1] | (uint64_t)pc[2] << 32;
    V(FA).l[1] = pc[3] | (uint64_t)pc[4] << 32;
    NEXT(5);
}
OP(VMOV)    { V(FA) = V(FB); NEXT(1); }
