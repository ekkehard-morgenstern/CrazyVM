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
 * x64.c — the x86-64 templates: one host instruction sequence per VM
 * instruction (05-native-mapping.md), for cvm2asm (assembler text,
 * 06 §6.1) and for the template JIT (machine code, 06 §4.4).
 *
 * Templates emit structured instructions (a mnemonic id from
 * x64_mnem.def and cvm_x64_op operands) through a small emission layer.
 * In text mode it prints GNU as Intel syntax; in direct mode it calls the
 * encoder (src/x64asm.c) at once, with labels as numbered symbols, so the
 * JIT never formats or parses text.
 *
 * Register mapping: 05 §2.1 (native) and §2.2 (sandbox). All 16 host GPRs
 * hold VM registers, so templates that need scratch space use the 64-byte
 * translator red zone below rsp (01 §7.5) and never keep anything there
 * from one instruction to the next.
 *
 *   native   VM sp = rsp. Return addresses and saved registers share the VM
 *            stack (the thread's data stack). Before ENTER, rsp points at
 *            the return address, so the VM sp is rsp + 8.
 *   sandbox  VM sp = r15 (a region offset), rsp = a host control stack the
 *            program cannot address, s5 lives in the thread-local block,
 *            memory operands are gs:[32-bit address] (05 §2.3).
 *
 * Target: x86-64-v2 (SSE4.2, POPCNT). Anything without a template becomes
 * a call into the runtime that executes that one instruction with the
 * interpreter (CVM_SVC_STEP), so every verified module translates.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/aot.h"
#include "cvm/opcodes.h"
#include "cvm/verify.h"
#include "aot_abi.h"
#include "x64.h"

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15, MEMR };

static const char *const N64[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                     "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
static const char *const N32[16] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
                                     "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d" };
static const char *const N16[16] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
                                     "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w" };
static const char *const N8[16]  = { "al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil",
                                     "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b" };

/* VM register -> host register (05 §2.1 / §2.2) */
static const int MAP_NAT[16] = { RDI, RSI, RDX, RCX, R8, R9, RAX, R10, R11, RBX, RBP, R12, R13, R14, R15, RSP };
static const int MAP_SBX[16] = { RDI, RSI, RDX, RCX, R8, R9, RAX, R10, R11, RBX, RBP, R12, R13, R14, MEMR, R15 };

/* ── Text buffers ────────────────────────────────────────────────────────── */

typedef struct sbuf { char *p; size_t n, cap; int oom; } sbuf;

static void sb_vadd(sbuf *b, const char *fmt, va_list ap) {
    va_list aq;
    va_copy(aq, ap);
    int k = b->p ? vsnprintf(b->p + b->n, b->cap - b->n, fmt, aq) : vsnprintf(NULL, 0, fmt, aq);
    va_end(aq);
    if (k < 0) { b->oom = 1; return; }
    if (b->p && b->n + (size_t)k < b->cap) { b->n += (size_t)k; return; }   /* it fitted */
    if (b->n + (size_t)k + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 4096;
        while (c < b->n + (size_t)k + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) { b->oom = 1; return; }
        b->p = q;
        b->cap = c;
    }
    vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap);
    b->n += (size_t)k;
}

#define FMT(i) __attribute__((format(printf, i, i + 1)))
static void FMT(2) sb_add(sbuf *b, const char *fmt, ...) { va_list ap; va_start(ap, fmt); sb_vadd(b, fmt, ap); va_end(ap); }

/* ── Labels ──────────────────────────────────────────────────────────────── */

/* A label: a kind and (for the numbered kinds) a number; text ".Lw12".
 *   Lw<word>  VM instruction      Lf<i>   function entry
 *   Lt<n>     trap stub           Lx<n>   local label in a template
 *   Lp/Lpr<n> poll stub / return  Lpb<n>  back-edge poll stub
 *   Lk<n>     constant            Ltb<n>  jump table
 * and the runtime's symbols. */
enum { LW, LF, LT, LX, LP, LPR, LPB, LK, LTB, LCS, LCE, EPOLL, ESVCN, ESVCS, NLK };
static const char *const LNAME[NLK] = { ".Lw", ".Lf", ".Lt", ".Lx", ".Lp", ".Lpr", ".Lpb", ".Lk", ".Ltb",
                                        ".Lcode_start", ".Lcode_end", "cvm__aot_poll_any", "cvm__aot_svc_nat", "cvm__aot_svc_sbx" };
#define NUMBERED(k) ((k) <= LTB)

typedef struct L { uint8_t k; uint32_t n; } L;
static L lbl(int k, uint32_t n) { L l = { (uint8_t)k, n }; return l; }

/* An operand: the encoder's, plus the label of a rip-relative or symbol
 * operand (a symbol in direct mode, printed in text mode). */
typedef struct O { cvm_x64_op o; L l; } O;

/* ── Translator state ────────────────────────────────────────────────────── */

typedef struct tx {
    const cvm_module *m;
    cvm_facts *facts;
    int sbx, ap, det;
    const int *map;
    /* output: text (code, out-of-line stubs, constants) or the encoder */
    sbuf text, ool, ro;
    cvm_x64asm *as;
    uint32_t *lsym[NLK];          /* direct: label -> symbol                   */
    size_t lcap[NLK];
    int stream;                   /* 0 code, 1 constants, 2 out-of-line stubs  */
    int oom;
    unsigned lbl;
    /* current function */
    uint32_t fi, fbase;
    const cvm_facts *fa;
    uint32_t frame;               /* ENTER frame bytes                          */
    unsigned mask, nsave;
    int alloca;                   /* the function uses ALLOCA                   */
    uint32_t below;               /* native: rsp distance to the return address */
    /* current instruction */
    uint32_t off;                 /* module word offset                         */
    const uint32_t *pc;
    uint32_t w;
    int entered;
    /* statistics */
    unsigned long n_insn, n_step, step_op[256];
} tx;

static sbuf *cur(tx *x) { return x->stream == 0 ? &x->text : x->stream == 1 ? &x->ro : &x->ool; }

/* raw text (cvm2asm only) */
static void FMT(2) E(tx *x, const char *fmt, ...) {
    if (x->as) return;
    va_list ap;
    va_start(ap, fmt);
    sb_vadd(&x->text, fmt, ap);
    va_end(ap);
}

static int stream(tx *x, int s) {
    int prev = x->stream;
    x->stream = s;
    if (x->as) cvm__x64asm_section(x->as, s);
    return prev;
}

/* direct mode: the symbol of a label */
static uint32_t symof(tx *x, L l) {
    uint32_t n = NUMBERED(l.k) ? l.n : 0;
    if (n >= x->lcap[l.k]) {
        size_t c = x->lcap[l.k] ? x->lcap[l.k] : 64;
        while (c <= n) c *= 2;
        uint32_t *p = realloc(x->lsym[l.k], c * sizeof *p);
        if (!p) { x->oom = 1; return X64_NOSYM; }
        memset(p + x->lcap[l.k], 0xFF, (c - x->lcap[l.k]) * sizeof *p);
        x->lsym[l.k] = p;
        x->lcap[l.k] = c;
    }
    if (x->lsym[l.k][n] == X64_NOSYM) {
        x->lsym[l.k][n] = cvm__x64asm_newsym(x->as);
        if (x->lsym[l.k][n] == X64_NOSYM) x->oom = 1;
    }
    return x->lsym[l.k][n];
}

static void lname(sbuf *b, L l) {
    if (NUMBERED(l.k)) sb_add(b, "%s%" PRIu32, LNAME[l.k], l.n);
    else sb_add(b, "%s", LNAME[l.k]);
}

static const char *const PTR[17] = { "", "byte ptr ", "word ptr ", "", "dword ptr ", "", "", "", "qword ptr ",
                                     "", "", "", "", "", "", "", "xmmword ptr " };

static void print_op(sbuf *b, const O *p) {
    const cvm_x64_op *o = &p->o;
    switch (o->kind) {
    case X64_REG: {
        const char *const *t = o->size == 8 ? N64 : o->size == 4 ? N32 : o->size == 2 ? N16 : N8;
        sb_add(b, "%s", t[o->reg]);
        break;
    }
    case X64_XMM: sb_add(b, "xmm%u", o->reg); break;
    case X64_IMM: sb_add(b, "%" PRId64, o->val); break;
    case X64_SYM: lname(b, p->l); break;
    case X64_MEM: {
        sb_add(b, "%s%s[", PTR[o->size], o->seg == 0x64 ? "fs:" : o->seg == 0x65 ? "gs:" : "");
        int first = 1;
        if (o->rip) { sb_add(b, "rip + "); lname(b, p->l); first = 0; }
        else if (o->tls) { sb_add(b, "cvm__aot_tls@tpoff"); first = 0; }
        else {
            const char *const *t = o->addr32 ? N32 : N64;
            if (o->base >= 0) { sb_add(b, "%s", t[o->base]); first = 0; }
            if (o->index >= 0) { sb_add(b, "%s%s*%u", first ? "" : " + ", t[o->index], 1u << o->scale); first = 0; }
        }
        if (first) sb_add(b, "%" PRId64, o->val);
        else if (o->val || o->tls) sb_add(b, " %c %" PRIu64, o->val < 0 ? '-' : '+', o->val < 0 ? -(uint64_t)o->val : (uint64_t)o->val);
        sb_add(b, "]");
        break;
    }
    default: break;
    }
}

/* One host instruction. */
static void ins(tx *x, int mn, int cc, int n, const O *ops) {
    if (x->as) {
        cvm_x64_op o[3];
        for (int i = 0; i < n; i++) {
            o[i] = ops[i].o;
            if (o[i].kind == X64_SYM || (o[i].kind == X64_MEM && o[i].rip)) o[i].sym = symof(x, ops[i].l);
        }
        cvm__x64asm_insn(x->as, mn, cc, o, n);
        return;
    }
    sbuf *b = cur(x);
    sb_add(b, "\t%s%s", cvm__x64asm_mnem_name(mn), cc >= 0 ? cvm__x64asm_cc_name(cc) : "");
    for (int i = 0; i < n; i++) {
        sb_add(b, i ? ", " : " ");
        print_op(b, &ops[i]);
    }
    sb_add(b, "\n");
}

static void I0(tx *x, int mn) { ins(x, mn, -1, 0, NULL); }
static void I1(tx *x, int mn, O a) { ins(x, mn, -1, 1, &a); }
static void I2(tx *x, int mn, O a, O b) { O o[2] = { a, b }; ins(x, mn, -1, 2, o); }
static void I3(tx *x, int mn, O a, O b, O c) { O o[3] = { a, b, c }; ins(x, mn, -1, 3, o); }
static void C1(tx *x, int mn, int cc, O a) { ins(x, mn, cc, 1, &a); }
static void C2(tx *x, int mn, int cc, O a, O b) { O o[2] = { a, b }; ins(x, mn, cc, 2, o); }

static void lab(tx *x, L l) {
    if (x->as) { cvm__x64asm_define(x->as, symof(x, l)); return; }
    lname(cur(x), l);
    sb_add(cur(x), ":\n");
}

static void align(tx *x, unsigned bytes) {
    if (x->as) { cvm__x64asm_align(x->as, bytes); return; }
    sb_add(cur(x), "\t.p2align %d\n", __builtin_ctz(bytes));
}

/* .long value, or .long a - b */
static void dlong(tx *x, const L *a, const L *b, uint32_t value) {
    if (x->as) { cvm__x64asm_long(x->as, a ? symof(x, *a) : X64_NOSYM, b ? symof(x, *b) : X64_NOSYM, a ? 0 : value); return; }
    sbuf *s = cur(x);
    if (!a) { sb_add(s, "\t.long 0x%08" PRIX32 "\n", value); return; }
    sb_add(s, "\t.long ");
    lname(s, *a);
    sb_add(s, " - ");
    lname(s, *b);
    sb_add(s, "\n");
}

/* ── Operands ────────────────────────────────────────────────────────────── */

static O op0(int kind) {
    O r;
    memset(&r, 0, sizeof r);
    r.o.kind = (uint8_t)kind;
    r.o.base = r.o.index = -1;
    r.o.sym = X64_NOSYM;
    return r;
}
static O reg(int h, int size) { O r = op0(X64_REG); r.o.reg = (uint8_t)h; r.o.size = (uint8_t)size; return r; }
static O xmm(unsigned n) { O r = op0(X64_XMM); r.o.reg = (uint8_t)n; r.o.size = 16; return r; }
static O imm(int64_t v) { O r = op0(X64_IMM); r.o.val = v; return r; }
static O sym(L l) { O r = op0(X64_SYM); r.l = l; return r; }
static O mbi(int size, int seg, int addr32, int base, int index, unsigned scale, int64_t disp) {
    O r = op0(X64_MEM);
    r.o.size = (uint8_t)size;
    r.o.seg = (uint8_t)seg;
    r.o.addr32 = (uint8_t)addr32;
    r.o.base = (int8_t)base;
    r.o.index = (int8_t)index;
    r.o.scale = (uint8_t)scale;
    r.o.val = disp;
    return r;
}
/* [base + disp], host memory */
static O mb(int size, int base, int64_t disp) { return mbi(size, 0, 0, base, -1, 0, disp); }
/* fs:[TLS + off]: the runtime's per-thread block (aot_abi.h) */
static O tlsm(int size, int off) { O r = mbi(size, 0x64, 0, -1, -1, 0, off); r.o.tls = 1; return r; }
/* [rip + label] */
static O ripm(int size, L l) { O r = mbi(size, 0, 0, -1, -1, 0, 0); r.o.rip = 1; r.l = l; return r; }

#define S5M() tlsm(8, TLS_S5)

static int H(tx *x, unsigned vr) { return x->map[vr & 15]; }
static O Q(tx *x, unsigned vr) { return reg(H(x, vr), 8); }
static O D(tx *x, unsigned vr) { return reg(H(x, vr), 4); }
static O W(tx *x, unsigned vr) { return reg(H(x, vr), 2); }
static O B8(tx *x, unsigned vr) { return reg(H(x, vr), 1); }
static O R(int h) { return reg(h, 8); }
static O QS(tx *x, unsigned vr) { return H(x, vr) == MEMR ? S5M() : Q(x, vr); }   /* sandbox s5: memory */

/* A VM memory operand: base + index << scale + disp, in the profile's form. */
static O vmem(tx *x, int size, unsigned b, int idx, unsigned scale, int64_t disp) {
    return mbi(size, x->sbx ? 0x65 : 0, x->sbx, H(x, b), idx >= 0 ? H(x, (unsigned)idx) : -1, scale, disp);
}

/* [b + c << scale + disp] for lea; rsp cannot be an index, so a plain sum
 * puts it first (as GNU as does) */
static O sum(int b, int c, unsigned scale, int64_t disp) {
    if (c == RSP && scale == 0) { int t = b; b = c; c = t; }
    return mbi(0, 0, 0, b, c, scale, disp);
}

static unsigned new_label(tx *x) { return x->lbl++; }

/* ── Service calls, traps, polls ─────────────────────────────────────────── */

/* A service call from the current instruction (current stream). */
static void svc(tx *x, unsigned op, uint32_t arg, int entered) {
    if (!x->sbx && !entered) op |= CVM_SVC_NOT_ENTERED;
    I2(x, X64_MOV, tlsm(4, TLS_ARG), imm(arg));
    I2(x, X64_MOV, tlsm(4, TLS_OP), imm(op));
    I1(x, X64_CALL, sym(lbl(x->sbx ? ESVCS : ESVCN, 0)));
}

/* Out-of-line trap stub for the current instruction; returns its label. */
static L trap_stub(tx *x, int code) {
    L l = lbl(LT, new_label(x));
    int prev = stream(x, 2);
    lab(x, l);
    svc(x, CVM_SVC_TRAP | (unsigned)code << 8, x->off, x->entered);
    I0(x, X64_UD2);
    stream(x, prev);
    return l;
}

/* A jump to module word `target`, polling first on back-edges with auto-poll. */
static L target_label(tx *x, uint32_t target) {
    if (!(x->ap && target <= x->off)) return lbl(LW, target);
    L l = lbl(LPB, new_label(x));
    int ent = (x->fa->wflags[target - x->fbase] & CVM_WF_ENTERED) != 0;
    int prev = stream(x, 2);
    lab(x, l);
    I2(x, X64_CMP, ripm(4, lbl(EPOLL, 0)), imm(0));
    C1(x, X64_JCC, CC_E, sym(lbl(LW, target)));
    svc(x, CVM_SVC_POLL, target, ent);
    I1(x, X64_JMP, sym(lbl(LW, target)));
    stream(x, prev);
    return l;
}

/* `if (poll armed) service POLL`, with the call out of line */
static void poll_here(tx *x, uint32_t arg, int entered) {
    unsigned l = new_label(x);
    I2(x, X64_CMP, ripm(4, lbl(EPOLL, 0)), imm(0));
    C1(x, X64_JCC, CC_NE, sym(lbl(LP, l)));
    lab(x, lbl(LPR, l));
    int prev = stream(x, 2);
    lab(x, lbl(LP, l));
    svc(x, CVM_SVC_POLL, arg, entered);
    I1(x, X64_JMP, sym(lbl(LPR, l)));
    stream(x, prev);
}

/* ── Integer templates ───────────────────────────────────────────────────── */

static void mov64(tx *x, unsigned a, unsigned b) { if (H(x, a) != H(x, b)) I2(x, X64_MOV, Q(x, a), Q(x, b)); }

/* A = B op C, op commutative (add, and, imul, ...) */
static void comm(tx *x, int mn, unsigned a, unsigned b, unsigned c, int w32) {
    O (*Rr)(tx *, unsigned) = w32 ? D : Q;
    if (H(x, a) == H(x, b)) I2(x, mn, Rr(x, a), Rr(x, c));
    else if (H(x, a) == H(x, c)) I2(x, mn, Rr(x, a), Rr(x, b));
    else { I2(x, X64_MOV, Rr(x, a), Rr(x, b)); I2(x, mn, Rr(x, a), Rr(x, c)); }
}

/* A = B - C */
static void subtract(tx *x, unsigned a, unsigned b, unsigned c, int w32) {
    O (*Rr)(tx *, unsigned) = w32 ? D : Q;
    if (H(x, b) == H(x, c)) I2(x, X64_XOR, D(x, a), D(x, a));
    else if (H(x, a) == H(x, b)) I2(x, X64_SUB, Rr(x, a), Rr(x, c));
    else if (H(x, a) == H(x, c)) { I1(x, X64_NEG, Rr(x, a)); I2(x, X64_ADD, Rr(x, a), Rr(x, b)); }
    else { I2(x, X64_MOV, Rr(x, a), Rr(x, b)); I2(x, X64_SUB, Rr(x, a), Rr(x, c)); }
}

/* Variable shift/rotate: the count must be in cl, which is VM a3. Works
 * for every aliasing of A, B, C and rcx by going through the red zone. */
static void shift_var(tx *x, int mn, unsigned a, unsigned b, unsigned c, int w32) {
    O cl = reg(RCX, 1);
    if (H(x, c) == RCX && H(x, a) != RCX) {
        if (w32) I2(x, X64_MOV, D(x, a), D(x, b)); else mov64(x, a, b);
        I2(x, mn, w32 ? D(x, a) : Q(x, a), cl);
        return;
    }
    I2(x, X64_MOV, mb(0, RSP, -8), R(RCX));
    I2(x, X64_MOV, mb(0, RSP, -16), Q(x, b));
    I2(x, X64_MOV, R(RCX), Q(x, c));
    I2(x, mn, mb(w32 ? 4 : 8, RSP, -16), cl);
    I2(x, X64_MOV, R(RCX), mb(0, RSP, -8));
    if (w32) I2(x, X64_MOV, D(x, a), mb(4, RSP, -16));
    else     I2(x, X64_MOV, Q(x, a), mb(0, RSP, -16));
}

/* rdx:rax multiply/divide through the red zone: [rsp-24] holds C. */
static void save_rax_rdx(tx *x, unsigned c, int w32) {
    I2(x, X64_MOV, mb(0, RSP, -24), w32 ? D(x, c) : Q(x, c));
    I2(x, X64_MOV, mb(0, RSP, -8), R(RAX));
    I2(x, X64_MOV, mb(0, RSP, -16), R(RDX));
}
static void restore_rax_rdx(tx *x, unsigned a, int w32) {
    I2(x, X64_MOV, R(RAX), mb(0, RSP, -8));
    I2(x, X64_MOV, R(RDX), mb(0, RSP, -16));
    if (w32) I2(x, X64_MOV, D(x, a), mb(4, RSP, -24)); else I2(x, X64_MOV, Q(x, a), mb(0, RSP, -24));
}

static void mulh(tx *x, unsigned a, unsigned b, unsigned c, int sgn) {
    save_rax_rdx(x, c, 0);
    I2(x, X64_MOV, R(RAX), Q(x, b));
    I1(x, sgn ? X64_IMUL : X64_MUL, mb(8, RSP, -24));
    I2(x, X64_MOV, mb(0, RSP, -24), R(RDX));
    restore_rax_rdx(x, a, 0);
}

/* DIV / DIVU / REM / REMU and the W forms. */
static void divide(tx *x, unsigned a, unsigned b, unsigned c, int sgn, int rem, int w32) {
    O (*Rr)(tx *, unsigned) = w32 ? D : Q;
    int sz = w32 ? 4 : 8;
    L tz = trap_stub(x, 2 /* DIV_ZERO */);
    I2(x, X64_TEST, Rr(x, c), Rr(x, c));
    C1(x, X64_JCC, CC_E, sym(tz));
    L done = lbl(LX, new_label(x)), gen = lbl(LX, new_label(x));
    if (sgn) {
        /* x / -1 = -x (wrapping: INT_MIN / -1 = INT_MIN), x % -1 = 0 */
        I2(x, X64_CMP, Rr(x, c), imm(-1));
        C1(x, X64_JCC, CC_NE, sym(gen));
        if (rem) I2(x, X64_XOR, D(x, a), D(x, a));
        else {
            if (w32) I2(x, X64_MOV, D(x, a), D(x, b)); else mov64(x, a, b);
            I1(x, X64_NEG, Rr(x, a));
        }
        I1(x, X64_JMP, sym(done));
        lab(x, gen);
    }
    save_rax_rdx(x, c, w32);
    I2(x, X64_MOV, reg(RAX, sz), Rr(x, b));
    if (sgn) { I0(x, w32 ? X64_CDQ : X64_CQO); I1(x, X64_IDIV, mb(sz, RSP, -24)); }
    else     { I2(x, X64_XOR, reg(RDX, 4), reg(RDX, 4)); I1(x, X64_DIV, mb(sz, RSP, -24)); }
    I2(x, X64_MOV, mb(0, RSP, -24), reg(rem ? RDX : RAX, sz));
    restore_rax_rdx(x, a, w32);
    if (sgn) lab(x, done);
}

static void setcc(tx *x, int cc, unsigned a) {
    C1(x, X64_SETCC, cc, B8(x, a));
    I2(x, X64_MOVZX, D(x, a), B8(x, a));
}

/* ── Frames ──────────────────────────────────────────────────────────────── */

static const int SAVE_NAT[6] = { RBX, RBP, R12, R13, R14, R15 };   /* s0..s5 */

static void epilogue(tx *x) {
    if (!x->entered) return;
    if (x->sbx) {
        if (x->frame) I2(x, X64_ADD, R(R15), imm(x->frame));
    } else {
        uint32_t locals = x->below - 8 * x->nsave - (x->alloca ? 8 : 0);
        if (locals) I2(x, X64_ADD, R(RSP), imm(locals));
    }
    if (x->alloca) I1(x, X64_POP, tlsm(8, TLS_ALLOCA));
    for (int i = 5; i >= 0; i--)
        if (x->mask & (1u << i)) {
            if (x->sbx && i == 5) I1(x, X64_POP, S5M());
            else I1(x, X64_POP, R(SAVE_NAT[i]));
        }
}

static void enter(tx *x) {
    for (int i = 0; i < 6; i++)
        if (x->mask & (1u << i)) {
            if (x->sbx && i == 5) I1(x, X64_PUSH, S5M());
            else I1(x, X64_PUSH, R(SAVE_NAT[i]));
        }
    if (x->alloca) I1(x, X64_PUSH, tlsm(8, TLS_ALLOCA));
    L so = trap_stub(x, 4 /* STACK_OVERFLOW */);
    if (x->sbx) {
        I2(x, X64_CMP, R(RSP), tlsm(8, TLS_CTLLO));
        C1(x, X64_JCC, CC_B, sym(so));
        if (x->frame) I2(x, X64_SUB, R(R15), imm(x->frame));
        I2(x, X64_CMP, R(R15), tlsm(8, TLS_STKLO));
        C1(x, X64_JCC, CC_B, sym(so));
    } else {
        uint32_t locals = x->below - 8 * x->nsave - (x->alloca ? 8 : 0);
        if (locals) I2(x, X64_SUB, R(RSP), imm(locals));
        I2(x, X64_CMP, R(RSP), tlsm(8, TLS_STKLO));
        C1(x, X64_JCC, CC_B, sym(so));
    }
}

/* ── Instruction selection ───────────────────────────────────────────────── */

/* Is VM register r used by this instruction as a GPR (any role)? */
static int uses_gpr(const cvm_opdesc *d, uint32_t w, unsigned r) {
    unsigned f = d->gpr_read | d->gpr_write;
    if ((d->lreg_read | d->lreg_write) && cvm_lane(w) < 4) f |= d->lreg_read | d->lreg_write;
    for (unsigned i = 0; i < 4; i++)
        if ((f & (1u << i)) && ((w >> (8 + 4 * i)) & 15) == r) return 1;
    if (d->mem && cvm_fb(w) == r) return 1;
    if (d->mem == CVM_OPND_MEM_IDX && cvm_fc(w) == r) return 1;
    return 0;
}

/* Native profile: ops whose template copes with rsp as VM sp (as a base
 * register or a plain source). Anything else reading sp is stepped. */
static int sp_ok(unsigned op) {
    switch (op) {
    case CVM_OP_MOV: case CVM_OP_ADDI: case CVM_OP_ADD:
    case CVM_OP_LD8U: case CVM_OP_LD8S: case CVM_OP_LD16U: case CVM_OP_LD16S:
    case CVM_OP_LD32U: case CVM_OP_LD32S: case CVM_OP_LD64: case CVM_OP_LDP:
    case CVM_OP_LDX8U: case CVM_OP_LDX8S: case CVM_OP_LDX16U: case CVM_OP_LDX16S:
    case CVM_OP_LDX32U: case CVM_OP_LDX32S: case CVM_OP_LDX64: case CVM_OP_LEAX:
    case CVM_OP_ST8: case CVM_OP_ST16: case CVM_OP_ST32: case CVM_OP_ST64:
    case CVM_OP_STX8: case CVM_OP_STX16: case CVM_OP_STX32: case CVM_OP_STX64: case CVM_OP_STP:
    case CVM_OP_FLD_S: case CVM_OP_FLD_D: case CVM_OP_FST_S: case CVM_OP_FST_D:
    case CVM_OP_FLDX_S: case CVM_OP_FLDX_D: case CVM_OP_FSTX_S: case CVM_OP_FSTX_D:
    case CVM_OP_VLD: case CVM_OP_VST: case CVM_OP_PREFETCH:
        return 1;
    default:
        return 0;
    }
}

/* A 16-byte constant in the constants section; returns its label. */
static L lit_const(tx *x, const uint32_t *words, unsigned n) {
    L l = lbl(LK, new_label(x));
    int prev = stream(x, 1);
    align(x, 16);
    lab(x, l);
    for (unsigned i = 0; i < n; i++) dlong(x, NULL, NULL, words[i]);
    stream(x, prev);
    return l;
}

/* SSE A = B op C for xmm registers; 0 if the aliasing needs a step. */
static int sse_bin(tx *x, int mn, unsigned a, unsigned b, unsigned c, int commutative) {
    if (a == b) I2(x, mn, xmm(a), xmm(c));
    else if (a == c) {
        if (!commutative) return 0;
        I2(x, mn, xmm(a), xmm(b));
    } else { I2(x, X64_MOVAPS, xmm(a), xmm(b)); I2(x, mn, xmm(a), xmm(c)); }
    return 1;
}

static const int SSE_INT_ADD[4] = { X64_PADDB, X64_PADDW, X64_PADDD, X64_PADDQ };
static const int SSE_INT_SUB[4] = { X64_PSUBB, X64_PSUBW, X64_PSUBD, X64_PSUBQ };

/* Emit the template for the current instruction. Returns 0 when there is
 * none (the caller then steps it with the interpreter). */
static int emit(tx *x, const cvm_opdesc *d) {
    uint32_t w = x->w;
    unsigned op = cvm_op(w), a = cvm_fa(w), b = cvm_fb(w), c = cvm_fc(w), dd = cvm_fd(w);
    uint32_t next = x->off + cvm_insn_words(w);

    /* Control flow first: these are never stepped. */
    switch (op) {
    case CVM_OP_NOP: return 1;
    case CVM_OP_TRAP: I1(x, X64_JMP, sym(trap_stub(x, 1))); return 1;
    case CVM_OP_UNREACH: I1(x, X64_JMP, sym(trap_stub(x, 0))); return 1;
    case CVM_OP_BRK: I1(x, X64_JMP, sym(trap_stub(x, 10))); return 1;
    case CVM_OP_XOP: I1(x, X64_JMP, sym(trap_stub(x, 0))); return 1;
    case CVM_OP_POLL: poll_here(x, x->off, x->entered); return 1;
    case CVM_OP_CALL: I1(x, X64_CALL, sym(lbl(LF, cvm_uimm24(w)))); return 1;
    case CVM_OP_TCALL: epilogue(x); I1(x, X64_JMP, sym(lbl(LF, cvm_uimm24(w)))); return 1;
    case CVM_OP_RET: epilogue(x); I0(x, X64_RET); return 1;
    case CVM_OP_HCALL: svc(x, CVM_SVC_HCALL, x->off, x->entered); return 1;
    case CVM_OP_ENTER: enter(x); return 1;
    case CVM_OP_CALLR:
    case CVM_OP_TCALLR: {
        L bad = trap_stub(x, 5 /* BAD_FNREF */);
        int tail = op == CVM_OP_TCALLR;
        if (!x->sbx) {
            I2(x, X64_TEST, Q(x, a), Q(x, a));
            C1(x, X64_JCC, CC_E, sym(bad));
            if (!tail) I1(x, X64_CALL, Q(x, a));
            else if (!x->entered) I1(x, X64_JMP, Q(x, a));
            else { I2(x, X64_MOV, tlsm(8, TLS_TMP), Q(x, a)); epilogue(x); I1(x, X64_JMP, tlsm(8, TLS_TMP)); }
            return 1;
        }
        uint32_t vtb = (uint32_t)(((uint64_t)(x->m->nfuncs + 1) * 8 + CVM_AOT_VTB_ALIGN - 1) / CVM_AOT_VTB_ALIGN * CVM_AOT_VTB_ALIGN);
        O ra = QS(x, a);
        I2(x, X64_CMP, ra, imm(0));
        C1(x, X64_JCC, CC_E, sym(bad));
        I2(x, X64_CMP, ra, imm((int64_t)x->m->nfuncs + 1));
        C1(x, X64_JCC, CC_AE, sym(bad));
        int t = H(x, a) == RAX ? RCX : RAX;
        I2(x, X64_MOV, mb(0, RSP, -8), R(t));
        if (H(x, a) == MEMR) {
            I2(x, X64_MOV, R(t), S5M());
            I2(x, X64_MOV, R(t), mbi(8, 0x65, 0, -1, t, 3, -(int64_t)vtb));
        } else {
            I2(x, X64_MOV, R(t), mbi(8, 0x65, 0, -1, H(x, a), 3, -(int64_t)vtb));
        }
        I2(x, X64_MOV, tlsm(8, TLS_TMP), R(t));
        I2(x, X64_MOV, R(t), mb(0, RSP, -8));
        if (!tail) I1(x, X64_CALL, tlsm(8, TLS_TMP));
        else { epilogue(x); I1(x, X64_JMP, tlsm(8, TLS_TMP)); }
        return 1;
    }
    case CVM_OP_JMP:
        I1(x, X64_JMP, sym(target_label(x, (uint32_t)((int64_t)x->off + cvm_imm24(w)))));
        return 1;
    case CVM_OP_JMPT: {
        uint32_t n = w >> 16;
        if (!x->sbx && H(x, a) == RSP) return 1;     /* sp is never a small index */
        L tb = lbl(LTB, new_label(x));
        int sp5 = H(x, a) == MEMR;
        I2(x, X64_CMP, QS(x, a), imm(n));
        C1(x, X64_JCC, CC_AE, sym(lbl(LW, next)));
        int ai = sp5 ? RCX : H(x, a), t = ai == RAX ? RCX : RAX;
        if (sp5) { I2(x, X64_MOV, mb(0, RSP, -24), R(RCX)); I2(x, X64_MOV, R(RCX), S5M()); }
        I2(x, X64_MOV, mb(0, RSP, -16), R(t));
        I2(x, X64_LEA, R(t), ripm(0, tb));
        I2(x, X64_MOVSXD, R(t), mbi(4, 0, 0, t, ai, 2, 0));
        I2(x, X64_MOV, mb(0, RSP, -8), R(t));
        I2(x, X64_LEA, R(t), ripm(0, tb));
        I2(x, X64_ADD, mb(0, RSP, -8), R(t));
        I2(x, X64_MOV, R(t), mb(0, RSP, -16));
        if (sp5) I2(x, X64_MOV, R(RCX), mb(0, RSP, -24));
        I1(x, X64_JMP, mb(8, RSP, -8));
        L targets[64], *tl = n <= 64 ? targets : malloc(n * sizeof *tl);
        if (!tl) { x->oom = 1; return 1; }
        for (uint32_t i = 0; i < n; i++) tl[i] = target_label(x, (uint32_t)((int64_t)x->off + (int32_t)x->pc[1 + i]));
        int prev = stream(x, 1);
        align(x, 4);
        lab(x, tb);
        for (uint32_t i = 0; i < n; i++) dlong(x, &tl[i], &tb, 0);
        stream(x, prev);
        if (tl != targets) free(tl);
        return 1;
    }
    default: break;
    }

    if (cvm_opinfo_table[op].flags & CVM_F_BRANCH) {   /* conditional branches */
        int32_t rel = (op >= CVM_OP_BEQI) ? cvm_off12(w) : cvm_imm16(w);
        L t = target_label(x, (uint32_t)((int64_t)x->off + rel));
        O ra = QS(x, a);
        static const int cc[16] = { CC_E, CC_NE, CC_L, CC_GE, CC_B, CC_AE, CC_E, CC_NE, CC_L, CC_LE, CC_G, CC_GE, CC_B, CC_AE, CC_B, CC_AE };
        if (op <= CVM_OP_BGEU) {
            if (H(x, a) == H(x, b)) I2(x, X64_CMP, R(RAX), R(RAX));
            else I2(x, X64_CMP, ra, QS(x, b));
        } else if (op == CVM_OP_BBS || op == CVM_OP_BBC) {
            I2(x, X64_BT, ra, imm(cvm_bb_bit(w)));
        } else if (op == CVM_OP_BLTUI || op == CVM_OP_BGEUI) {
            I2(x, X64_CMP, ra, imm(cvm_bi_uimm8(w)));
        } else {
            I2(x, X64_CMP, ra, imm(cvm_bi_imm8(w)));
        }
        C1(x, X64_JCC, cc[op - CVM_OP_BEQ], sym(t));
        return 1;
    }

    /* Data operations: the sandbox's s5 is memory, and the native sp is
     * rsp, which only some templates handle; those cases are stepped. */
    if (x->sbx && uses_gpr(d, w, 14)) return 0;
    if (!x->sbx && uses_gpr(d, w, 15) && (!x->entered || !sp_ok(op))) return 0;
    if (!x->sbx && d->mem == CVM_OPND_MEM_IDX && c == 15) return 0;

    int fpdet = x->det && (cvm_opinfo_table[op].flags & (CVM_F_FP | CVM_F_VEC));
    O m1, m2;
    switch (op) {
    /* §2 64-bit ALU */
    case CVM_OP_ADD:
        if (H(x, b) == RSP && H(x, c) == RSP) return 0;
        I2(x, X64_LEA, Q(x, a), sum(H(x, b), H(x, c), 0, 0)); return 1;
    case CVM_OP_SUB: subtract(x, a, b, c, 0); return 1;
    case CVM_OP_MUL: comm(x, X64_IMUL, a, b, c, 0); return 1;
    case CVM_OP_MULH: mulh(x, a, b, c, 1); return 1;
    case CVM_OP_MULHU: mulh(x, a, b, c, 0); return 1;
    case CVM_OP_DIV: divide(x, a, b, c, 1, 0, 0); return 1;
    case CVM_OP_DIVU: divide(x, a, b, c, 0, 0, 0); return 1;
    case CVM_OP_REM: divide(x, a, b, c, 1, 1, 0); return 1;
    case CVM_OP_REMU: divide(x, a, b, c, 0, 1, 0); return 1;
    case CVM_OP_AND: comm(x, X64_AND, a, b, c, 0); return 1;
    case CVM_OP_OR: comm(x, X64_OR, a, b, c, 0); return 1;
    case CVM_OP_XOR: comm(x, X64_XOR, a, b, c, 0); return 1;
    case CVM_OP_SHL: shift_var(x, X64_SHL, a, b, c, 0); return 1;
    case CVM_OP_SHR: shift_var(x, X64_SHR, a, b, c, 0); return 1;
    case CVM_OP_SAR: shift_var(x, X64_SAR, a, b, c, 0); return 1;
    case CVM_OP_ROR: shift_var(x, X64_ROR, a, b, c, 0); return 1;
    /* §3 32-bit ALU */
    case CVM_OP_ADDW: I2(x, X64_LEA, D(x, a), sum(H(x, b), H(x, c), 0, 0)); return 1;
    case CVM_OP_SUBW: subtract(x, a, b, c, 1); return 1;
    case CVM_OP_MULW: comm(x, X64_IMUL, a, b, c, 1); return 1;
    case CVM_OP_DIVW: divide(x, a, b, c, 1, 0, 1); return 1;
    case CVM_OP_DIVUW: divide(x, a, b, c, 0, 0, 1); return 1;
    case CVM_OP_REMW: divide(x, a, b, c, 1, 1, 1); return 1;
    case CVM_OP_REMUW: divide(x, a, b, c, 0, 1, 1); return 1;
    case CVM_OP_ANDW: comm(x, X64_AND, a, b, c, 1); return 1;
    case CVM_OP_ORW: comm(x, X64_OR, a, b, c, 1); return 1;
    case CVM_OP_XORW: comm(x, X64_XOR, a, b, c, 1); return 1;
    case CVM_OP_SHLW: shift_var(x, X64_SHL, a, b, c, 1); return 1;
    case CVM_OP_SHRW: shift_var(x, X64_SHR, a, b, c, 1); return 1;
    case CVM_OP_SARW: shift_var(x, X64_SAR, a, b, c, 1); return 1;
    case CVM_OP_RORW: shift_var(x, X64_ROR, a, b, c, 1); return 1;
    /* §4 immediates */
    case CVM_OP_ADDI: I2(x, X64_LEA, Q(x, a), mb(0, H(x, b), cvm_imm16(w))); return 1;
    case CVM_OP_ADDIW: I2(x, X64_LEA, D(x, a), mb(0, H(x, b), cvm_imm16(w))); return 1;
    case CVM_OP_MULI: I3(x, X64_IMUL, Q(x, a), Q(x, b), imm(cvm_imm16(w))); return 1;
    case CVM_OP_ANDI: case CVM_OP_ORI: case CVM_OP_XORI:
        mov64(x, a, b);
        I2(x, op == CVM_OP_ANDI ? X64_AND : op == CVM_OP_ORI ? X64_OR : X64_XOR, Q(x, a), imm(cvm_imm16(w)));
        return 1;
    case CVM_OP_SHLI: case CVM_OP_SHRI: case CVM_OP_SARI: case CVM_OP_RORI: {
        static const int o[4] = { X64_SHL, X64_SHR, X64_SAR, X64_ROR };
        mov64(x, a, b);
        I2(x, o[op - CVM_OP_SHLI], Q(x, a), imm((w >> 16) & 63));
        return 1;
    }
    case CVM_OP_SHLIW: case CVM_OP_SHRIW: case CVM_OP_SARIW: {
        static const int o[3] = { X64_SHL, X64_SHR, X64_SAR };
        I2(x, X64_MOV, D(x, a), D(x, b));
        I2(x, o[op - CVM_OP_SHLIW], D(x, a), imm((w >> 16) & 31));
        return 1;
    }
    case CVM_OP_LI: I2(x, X64_MOV, Q(x, a), imm(cvm_imm20(w))); return 1;
    case CVM_OP_LI32: I2(x, X64_MOV, Q(x, a), imm((int32_t)x->pc[1])); return 1;
    case CVM_OP_LI64: I2(x, X64_MOVABS, Q(x, a), imm((int64_t)((uint64_t)x->pc[1] | (uint64_t)x->pc[2] << 32))); return 1;
    /* §5 compare, select, move, bits */
    case CVM_OP_MOV: mov64(x, a, b); return 1;
    case CVM_OP_NEG: mov64(x, a, b); I1(x, X64_NEG, Q(x, a)); return 1;
    case CVM_OP_NOT: mov64(x, a, b); I1(x, X64_NOT, Q(x, a)); return 1;
    case CVM_OP_SEQ: case CVM_OP_SNE: case CVM_OP_SLT: case CVM_OP_SLTU: case CVM_OP_SLE: case CVM_OP_SLEU: {
        static const int cc[6] = { CC_E, CC_NE, CC_L, CC_B, CC_LE, CC_BE };
        I2(x, X64_CMP, Q(x, b), Q(x, c));
        setcc(x, cc[op - CVM_OP_SEQ], a);
        return 1;
    }
    case CVM_OP_SEQI: case CVM_OP_SNEI: case CVM_OP_SLTI: case CVM_OP_SLTUI: case CVM_OP_SGTI: case CVM_OP_SGTUI: {
        static const int cc[6] = { CC_E, CC_NE, CC_L, CC_B, CC_G, CC_A };
        I2(x, X64_CMP, Q(x, b), imm(cvm_imm16(w)));
        setcc(x, cc[op - CVM_OP_SEQI], a);
        return 1;
    }
    case CVM_OP_CSEL:
        I2(x, X64_TEST, Q(x, b), Q(x, b));
        if (H(x, a) == H(x, c)) { if (H(x, a) != H(x, dd)) C2(x, X64_CMOVCC, CC_E, Q(x, a), Q(x, dd)); }
        else { mov64(x, a, dd); C2(x, X64_CMOVCC, CC_NE, Q(x, a), Q(x, c)); }
        return 1;
    case CVM_OP_MIN: case CVM_OP_MAX: case CVM_OP_MINU: case CVM_OP_MAXU: {
        /* A = (B cc C) ? B : C */
        static const int cc[4] = { CC_L, CC_G, CC_B, CC_A }, ncc[4] = { CC_GE, CC_LE, CC_AE, CC_BE };
        unsigned k = op - CVM_OP_MIN;
        I2(x, X64_CMP, Q(x, b), Q(x, c));
        if (H(x, a) == H(x, b)) C2(x, X64_CMOVCC, ncc[k], Q(x, a), Q(x, c));
        else { mov64(x, a, c); C2(x, X64_CMOVCC, cc[k], Q(x, a), Q(x, b)); }
        return 1;
    }
    case CVM_OP_EXT:
        switch (cvm_uimm12(w)) {
        case 0: I2(x, X64_MOVSX, Q(x, a), B8(x, b)); return 1;
        case 1: I2(x, X64_MOVSX, Q(x, a), W(x, b)); return 1;
        case 2: I2(x, X64_MOVSXD, Q(x, a), D(x, b)); return 1;
        case 3: I2(x, X64_MOVZX, D(x, a), B8(x, b)); return 1;
        case 4: I2(x, X64_MOVZX, D(x, a), W(x, b)); return 1;
        default: I2(x, X64_MOV, D(x, a), D(x, b)); return 1;
        }
    case CVM_OP_BITOP: {
        L l = lbl(LX, new_label(x));
        unsigned k = cvm_uimm12(w);
        int w64 = k < 4;
        O ra = w64 ? Q(x, a) : D(x, a), rb = w64 ? Q(x, b) : D(x, b);
        switch (k) {
        case 0: case 4:                                  /* clz: 63 - bsr (127 / 63 for zero) */
            I2(x, X64_BSR, ra, rb);
            C1(x, X64_JCC, CC_NE, sym(l));
            I2(x, X64_MOV, D(x, a), imm(w64 ? 127 : 63));
            lab(x, l);
            I2(x, X64_XOR, D(x, a), imm(w64 ? 63 : 31));
            return 1;
        case 1: case 5:                                  /* ctz: bsf (64 / 32 for zero) */
            I2(x, X64_BSF, ra, rb);
            C1(x, X64_JCC, CC_NE, sym(l));
            I2(x, X64_MOV, D(x, a), imm(w64 ? 64 : 32));
            lab(x, l);
            return 1;
        case 2: I2(x, X64_POPCNT, Q(x, a), Q(x, b)); return 1;
        case 3: mov64(x, a, b); I1(x, X64_BSWAP, Q(x, a)); return 1;
        case 6: I2(x, X64_POPCNT, D(x, a), D(x, b)); return 1;
        case 7: I2(x, X64_MOV, D(x, a), D(x, b)); I1(x, X64_BSWAP, D(x, a)); return 1;
        case 8: I2(x, X64_MOVZX, D(x, a), W(x, b)); I2(x, X64_ROL, W(x, a), imm(8)); return 1;
        default: return 0;                         /* brev */
        }
    }
    case CVM_OP_ANDN:
        if (H(x, b) == H(x, c)) I2(x, X64_XOR, D(x, a), D(x, a));
        else if (H(x, a) == H(x, b)) {
            I2(x, X64_MOV, mb(0, RSP, -8), Q(x, c));
            I1(x, X64_NOT, mb(8, RSP, -8));
            I2(x, X64_AND, Q(x, a), mb(0, RSP, -8));
        } else { mov64(x, a, c); I1(x, X64_NOT, Q(x, a)); I2(x, X64_AND, Q(x, a), Q(x, b)); }
        return 1;
    case CVM_OP_MADD: case CVM_OP_MSUB:
        I2(x, X64_MOV, mb(0, RSP, -32), Q(x, dd));
        comm(x, X64_IMUL, a, b, c, 0);
        if (op == CVM_OP_MSUB) I1(x, X64_NEG, Q(x, a));
        I2(x, X64_ADD, Q(x, a), mb(0, RSP, -32));
        return 1;
    case CVM_OP_ADDT: case CVM_OP_SUBT: {
        L ov = trap_stub(x, 6 /* OVERFLOW */);
        I2(x, X64_MOV, mb(0, RSP, -8), Q(x, b));
        I2(x, op == CVM_OP_ADDT ? X64_ADD : X64_SUB, mb(8, RSP, -8), Q(x, c));
        C1(x, X64_JCC, CC_O, sym(ov));
        I2(x, X64_MOV, Q(x, a), mb(0, RSP, -8));
        return 1;
    }
    case CVM_OP_MULT: {
        L ov = trap_stub(x, 6);
        comm(x, X64_IMUL, a, b, c, 0);
        C1(x, X64_JCC, CC_O, sym(ov));
        return 1;
    }
    case CVM_OP_CHK: {                                /* trap BOUNDS unless A < B (unsigned) */
        L ob = trap_stub(x, 11 /* BOUNDS */);
        I2(x, X64_CMP, Q(x, a), Q(x, b));
        C1(x, X64_JCC, CC_AE, sym(ob));
        return 1;
    }

    /* §7 loads, §8 stores */
    case CVM_OP_LD8U: case CVM_OP_LD8S: case CVM_OP_LD16U: case CVM_OP_LD16S:
    case CVM_OP_LD32U: case CVM_OP_LD32S: case CVM_OP_LD64:
    case CVM_OP_LDX8U: case CVM_OP_LDX8S: case CVM_OP_LDX16U: case CVM_OP_LDX16S:
    case CVM_OP_LDX32U: case CVM_OP_LDX32S: case CVM_OP_LDX64: {
        unsigned k = (op - CVM_OP_LD8U) & 7;          /* 0..6 in both rows */
        static const int sz[7] = { 1, 1, 2, 2, 4, 4, 8 };
        if (op >= CVM_OP_LDX8U) m1 = vmem(x, sz[k], b, (int)c, cvm_x_scale(w), cvm_x_disp(w));
        else m1 = vmem(x, sz[k], b, -1, 0, cvm_imm16(w));
        switch (k) {
        case 0: case 2: I2(x, X64_MOVZX, D(x, a), m1); break;
        case 1: case 3: I2(x, X64_MOVSX, Q(x, a), m1); break;
        case 4: I2(x, X64_MOV, D(x, a), m1); break;
        case 5: I2(x, X64_MOVSXD, Q(x, a), m1); break;
        default: I2(x, X64_MOV, Q(x, a), m1); break;
        }
        return 1;
    }
    case CVM_OP_LEAX:
        if (!x->sbx && c == 15) return 0;
        I2(x, X64_LEA, Q(x, a), sum(H(x, b), H(x, c), cvm_x_scale(w), cvm_x_disp(w)));
        return 1;
    case CVM_OP_LDP: case CVM_OP_STP: {
        int64_t disp = (int64_t)cvm_imm12(w) * 8;
        m1 = vmem(x, 8, b, -1, 0, disp);
        m2 = vmem(x, 8, b, -1, 0, disp + 8);
        if (op == CVM_OP_STP) { I2(x, X64_MOV, m1, Q(x, a)); I2(x, X64_MOV, m2, Q(x, c)); return 1; }
        if (H(x, a) == H(x, c)) return 0;
        if (H(x, a) == H(x, b)) { I2(x, X64_MOV, Q(x, c), m2); I2(x, X64_MOV, Q(x, a), m1); }
        else { I2(x, X64_MOV, Q(x, a), m1); I2(x, X64_MOV, Q(x, c), m2); }
        return 1;
    }
    case CVM_OP_ST8: case CVM_OP_ST16: case CVM_OP_ST32: case CVM_OP_ST64:
    case CVM_OP_STX8: case CVM_OP_STX16: case CVM_OP_STX32: case CVM_OP_STX64: {
        unsigned k = (op - CVM_OP_ST8) & 3;
        int bytes = 1 << k;
        if (op >= CVM_OP_STX8) m1 = vmem(x, bytes, b, (int)c, cvm_x_scale(w), cvm_x_disp(w));
        else m1 = vmem(x, bytes, b, -1, 0, cvm_imm16(w));
        I2(x, X64_MOV, m1, reg(H(x, a), bytes));
        return 1;
    }
    case CVM_OP_PREFETCH: {
        static const int pf[4] = { X64_PREFETCHT0, X64_PREFETCHT1, X64_PREFETCHT0, X64_PREFETCHNTA };
        I1(x, pf[a & 3], vmem(x, 1, b, -1, 0, cvm_imm16(w)));
        return 1;
    }
    case CVM_OP_LFN:
        if (x->sbx) I2(x, X64_MOV, Q(x, a), imm(cvm_uimm20(w) + 1));
        else I2(x, X64_LEA, Q(x, a), ripm(0, lbl(LF, cvm_uimm20(w))));
        return 1;
    case CVM_OP_LGA:
        I2(x, X64_MOV, Q(x, a), tlsm(8, TLS_SYMS));
        I2(x, X64_MOV, Q(x, a), mb(8, H(x, a), (int64_t)cvm_uimm20(w) * 8));
        return 1;
    case CVM_OP_ARGP: {
        int64_t base = x->entered ? (x->sbx ? x->frame : x->below + 8) : (x->sbx ? 0 : 8);
        I2(x, X64_LEA, Q(x, a), mb(0, x->sbx ? R15 : RSP, base + cvm_imm16(w)));
        return 1;
    }
    case CVM_OP_ALLOCA:
        return 0;

    /* §9 atomics */
    case CVM_OP_ALD: case CVM_OP_AST: case CVM_OP_AXCHG: case CVM_OP_AADD: {
        unsigned szl = cvm_m_size(w);
        int bytes = 1 << szl;
        if (op != CVM_OP_ALD && op != CVM_OP_AST && H(x, a) == H(x, b)) return 0;
        if (szl) {
            L mis = trap_stub(x, 7 /* MISALIGNED_ATOMIC */);
            I2(x, X64_TEST, D(x, b), imm(bytes - 1));
            C1(x, X64_JCC, CC_NE, sym(mis));
        }
        m1 = vmem(x, bytes, b, -1, 0, 0);
        O ra = reg(H(x, a), bytes);
        switch (op) {
        case CVM_OP_ALD:
            if (szl < 2) I2(x, X64_MOVZX, D(x, a), m1); else I2(x, X64_MOV, ra, m1);
            break;
        case CVM_OP_AST:
            I2(x, X64_MOV, m1, ra);
            if (cvm_m_order(w) == 3) I0(x, X64_MFENCE);
            break;
        default:
            mov64(x, a, c);
            I2(x, op == CVM_OP_AXCHG ? X64_XCHG : X64_LOCK_XADD, m1, ra);
            if (szl < 2) I2(x, X64_MOVZX, D(x, a), ra);
            break;
        }
        return 1;
    }
    case CVM_OP_FENCE: if (cvm_m_order(w)) I0(x, X64_MFENCE); return 1;

    /* §10 scalar floating point */
    case CVM_OP_FADD_D: case CVM_OP_FSUB_D: case CVM_OP_FMUL_D: case CVM_OP_FDIV_D:
    case CVM_OP_FADD_S: case CVM_OP_FSUB_S: case CVM_OP_FMUL_S: case CVM_OP_FDIV_S: {
        if (fpdet) return 0;
        static const int o[2][4] = { { X64_ADDSD, X64_SUBSD, X64_MULSD, X64_DIVSD }, { X64_ADDSS, X64_SUBSS, X64_MULSS, X64_DIVSS } };
        unsigned k = op & 3;
        return sse_bin(x, o[op >= CVM_OP_FADD_S][k], a, b, c, k == 0 || k == 2);
    }
    case CVM_OP_FSQRT_D: if (fpdet) return 0; I2(x, X64_SQRTSD, xmm(a), xmm(b)); return 1;
    case CVM_OP_FSQRT_S: if (fpdet) return 0; I2(x, X64_SQRTSS, xmm(a), xmm(b)); return 1;
    case CVM_OP_FNEG_D: case CVM_OP_FABS_D: case CVM_OP_FNEG_S: case CVM_OP_FABS_S: {
        if (fpdet) return 0;
        int dbl = op < CVM_OP_FADD_S, neg = (op & 15) == 8;
        uint32_t k[4];
        if (dbl) { k[0] = neg ? 0 : 0xFFFFFFFFu; k[1] = neg ? 0x80000000u : 0x7FFFFFFFu; k[2] = k[3] = neg ? 0 : 0xFFFFFFFFu; }
        else { k[0] = neg ? 0x80000000u : 0x7FFFFFFFu; k[1] = k[2] = k[3] = neg ? 0 : 0xFFFFFFFFu; }
        L kl = lit_const(x, k, 4);
        if (a != b) I2(x, X64_MOVAPS, xmm(a), xmm(b));
        I2(x, neg ? X64_XORPS : X64_ANDPS, xmm(a), ripm(16, kl));
        return 1;
    }
    case CVM_OP_FEQ_D: case CVM_OP_FLT_D: case CVM_OP_FLE_D:
    case CVM_OP_FEQ_S: case CVM_OP_FLT_S: case CVM_OP_FLE_S: {
        int uc = op < CVM_OP_FADD_S ? X64_UCOMISD : X64_UCOMISS;
        unsigned k = (op & 15) - 0xA;
        I2(x, X64_XOR, D(x, a), D(x, a));
        if (k == 0) {
            L l = lbl(LX, new_label(x));
            I2(x, uc, xmm(b), xmm(c));
            C1(x, X64_JCC, CC_P, sym(l));
            C1(x, X64_SETCC, CC_E, B8(x, a));
            lab(x, l);
        } else {
            I2(x, uc, xmm(c), xmm(b));
            C1(x, X64_SETCC, k == 1 ? CC_A : CC_AE, B8(x, a));
        }
        return 1;
    }
    case CVM_OP_FMOV_D: case CVM_OP_FMOV_S:
        if (fpdet) return 0;
        if (a != b) I2(x, X64_MOVAPS, xmm(a), xmm(b));
        return 1;
    case CVM_OP_FROUND_D: case CVM_OP_FROUND_S:
        if (fpdet) return 0;
        I3(x, op == CVM_OP_FROUND_D ? X64_ROUNDSD : X64_ROUNDSS, xmm(a), xmm(b), imm(8 + (cvm_uimm12(w) & 3)));
        return 1;
    case CVM_OP_FLD_S: case CVM_OP_FLD_D: case CVM_OP_FLDX_S: case CVM_OP_FLDX_D:
    case CVM_OP_FST_S: case CVM_OP_FST_D: case CVM_OP_FSTX_S: case CVM_OP_FSTX_D: {
        int dbl = op & 1, idx = op >= CVM_OP_FLDX_S, st = (op & 2) != 0;
        if (idx) m1 = vmem(x, dbl ? 8 : 4, b, (int)c, cvm_x_scale(w), cvm_x_disp(w));
        else m1 = vmem(x, dbl ? 8 : 4, b, -1, 0, cvm_imm16(w));
        if (st) I2(x, dbl ? X64_MOVSD : X64_MOVSS, m1, xmm(a));
        else I2(x, dbl ? X64_MOVSD : X64_MOVSS, xmm(a), m1);
        return 1;
    }
    case CVM_OP_VLD: case CVM_OP_VST:
        m1 = vmem(x, 16, b, -1, 0, cvm_imm16(w));
        if (op == CVM_OP_VLD) I2(x, X64_MOVDQU, xmm(a), m1); else I2(x, X64_MOVDQU, m1, xmm(a));
        return 1;
    case CVM_OP_CVT: {
        unsigned s = cvm_uimm12(w);
        if (s & 0x800) return 0;                       /* saturating forms */
        if (fpdet && (s < 8 || s >= 16)) return 0;
        switch (s & 0x1F) {
        case 0: I2(x, X64_CVTSI2SD, xmm(a), Q(x, b)); return 1;
        case 2: I2(x, X64_CVTSI2SD, xmm(a), D(x, b)); return 1;
        case 4: I2(x, X64_CVTSI2SS, xmm(a), Q(x, b)); return 1;
        case 6: I2(x, X64_CVTSI2SS, xmm(a), D(x, b)); return 1;
        case 3: case 7:
            I2(x, X64_MOV, mb(4, RSP, -8), D(x, b));
            I2(x, X64_MOV, mb(4, RSP, -4), imm(0));
            I2(x, (s & 0x1F) == 3 ? X64_CVTSI2SD : X64_CVTSI2SS, xmm(a), mb(8, RSP, -8));
            return 1;
        case 8: I2(x, X64_CVTTSD2SI, Q(x, a), xmm(b)); return 1;
        case 10: I2(x, X64_CVTTSD2SI, D(x, a), xmm(b)); return 1;
        case 11: I2(x, X64_CVTTSD2SI, Q(x, a), xmm(b)); I2(x, X64_MOV, D(x, a), D(x, a)); return 1;
        case 12: I2(x, X64_CVTTSS2SI, Q(x, a), xmm(b)); return 1;
        case 14: I2(x, X64_CVTTSS2SI, D(x, a), xmm(b)); return 1;
        case 15: I2(x, X64_CVTTSS2SI, Q(x, a), xmm(b)); I2(x, X64_MOV, D(x, a), D(x, a)); return 1;
        case 16: I2(x, X64_CVTSS2SD, xmm(a), xmm(b)); return 1;
        case 17: I2(x, X64_CVTSD2SS, xmm(a), xmm(b)); return 1;
        default: return 0;                             /* unsigned 64-bit */
        }
    }
    case CVM_OP_FMVG:
        if (cvm_uimm12(w)) I2(x, X64_MOVD, D(x, a), xmm(b)); else I2(x, X64_MOVQ, Q(x, a), xmm(b));
        return 1;
    case CVM_OP_FMVF:
        if (cvm_uimm12(w)) I2(x, X64_MOVD, xmm(a), D(x, b)); else I2(x, X64_MOVQ, xmm(a), Q(x, b));
        return 1;
    case CVM_OP_FLI_D: {
        uint32_t k[4] = { x->pc[1], x->pc[2], 0, 0 };
        I2(x, X64_MOVSD, xmm(a), ripm(8, lit_const(x, k, 4)));
        return 1;
    }
    case CVM_OP_FLI_S: {
        uint32_t k[4] = { x->pc[1], 0, 0, 0 };
        I2(x, X64_MOVSS, xmm(a), ripm(4, lit_const(x, k, 4)));
        return 1;
    }

    /* §11 vectors */
    case CVM_OP_VLI:
        I2(x, X64_MOVDQA, xmm(a), ripm(16, lit_const(x, x->pc + 1, 4)));
        return 1;
    case CVM_OP_VMOV: if (a != b) I2(x, X64_MOVDQA, xmm(a), xmm(b)); return 1;
    case CVM_OP_VAND: return sse_bin(x, X64_PAND, a, b, c, 1);
    case CVM_OP_VOR:  return sse_bin(x, X64_POR, a, b, c, 1);
    case CVM_OP_VXOR: return sse_bin(x, X64_PXOR, a, b, c, 1);
    case CVM_OP_VANDN:
        if (a == c) { I2(x, X64_PANDN, xmm(a), xmm(b)); return 1; }
        if (a == b) return 0;
        I2(x, X64_MOVDQA, xmm(a), xmm(c));
        I2(x, X64_PANDN, xmm(a), xmm(b));
        return 1;
    case CVM_OP_VADD: case CVM_OP_VSUB: case CVM_OP_VMUL: case CVM_OP_VDIV: {
        unsigned lt = cvm_lane(w);
        if (lt >= 4) {
            if (fpdet) return 0;
            static const int o[2][4] = { { X64_ADDPS, X64_SUBPS, X64_MULPS, X64_DIVPS }, { X64_ADDPD, X64_SUBPD, X64_MULPD, X64_DIVPD } };
            unsigned k = op == CVM_OP_VADD ? 0 : op == CVM_OP_VSUB ? 1 : op == CVM_OP_VMUL ? 2 : 3;
            return sse_bin(x, o[lt != 4][k], a, b, c, k == 0 || k == 2);
        }
        if (op == CVM_OP_VADD) return sse_bin(x, SSE_INT_ADD[lt], a, b, c, 1);
        if (op == CVM_OP_VSUB) return sse_bin(x, SSE_INT_SUB[lt], a, b, c, 0);
        if (op == CVM_OP_VMUL && (lt == 1 || lt == 2)) return sse_bin(x, lt == 1 ? X64_PMULLW : X64_PMULLD, a, b, c, 1);
        return 0;
    }
    case CVM_OP_VMIN: case CVM_OP_VMAX: case CVM_OP_VMINU: case CVM_OP_VMAXU: {
        unsigned lt = cvm_lane(w);
        if (lt > 2) return 0;
        static const int o[4][3] = { { X64_PMINSB, X64_PMINSW, X64_PMINSD }, { X64_PMAXSB, X64_PMAXSW, X64_PMAXSD },
                                     { X64_PMINUB, X64_PMINUW, X64_PMINUD }, { X64_PMAXUB, X64_PMAXUW, X64_PMAXUD } };
        return sse_bin(x, o[op - CVM_OP_VMIN][lt], a, b, c, 1);
    }
    case CVM_OP_VCMPEQ: case CVM_OP_VCMPLT: {
        unsigned lt = cvm_lane(w);
        int eqop = op == CVM_OP_VCMPEQ;
        if (lt >= 4) {
            int mn = lt == 4 ? (eqop ? X64_CMPEQPS : X64_CMPLTPS) : (eqop ? X64_CMPEQPD : X64_CMPLTPD);
            return sse_bin(x, mn, a, b, c, eqop);
        }
        static const int eq[4] = { X64_PCMPEQB, X64_PCMPEQW, X64_PCMPEQD, X64_PCMPEQQ };
        static const int gt[4] = { X64_PCMPGTB, X64_PCMPGTW, X64_PCMPGTD, X64_PCMPGTQ };
        if (eqop) return sse_bin(x, eq[lt], a, b, c, 1);
        /* B < C  <=>  C > B */
        if (a == b) return 0;
        if (a != c) I2(x, X64_MOVDQA, xmm(a), xmm(c));
        I2(x, gt[lt], xmm(a), xmm(b));
        return 1;
    }
    case CVM_OP_VSHLI: case CVM_OP_VSHRI: {
        unsigned lt = cvm_lane(w), sh = (w >> 23) & 63;
        int ar = op == CVM_OP_VSHRI && (cvm_uimm12(w) & 0x200);
        if (lt < 1 || lt > 3 || (ar && lt == 3)) return 0;
        static const int sl[4] = { 0, X64_PSLLW, X64_PSLLD, X64_PSLLQ }, sr[4] = { 0, X64_PSRLW, X64_PSRLD, X64_PSRLQ },
                         sa[3] = { 0, X64_PSRAW, X64_PSRAD };
        if (a != b) I2(x, X64_MOVDQA, xmm(a), xmm(b));
        I2(x, op == CVM_OP_VSHLI ? sl[lt] : ar ? sa[lt] : sr[lt], xmm(a), imm(sh));
        return 1;
    }
    case CVM_OP_VNEG: case CVM_OP_VABS: {
        unsigned lt = cvm_lane(w);
        if (lt >= 4) {
            uint32_t k[4];
            int neg = op == CVM_OP_VNEG;
            for (unsigned i = 0; i < 4; i++)
                k[i] = lt == 4 ? (neg ? 0x80000000u : 0x7FFFFFFFu) : (i & 1) ? (neg ? 0x80000000u : 0x7FFFFFFFu) : (neg ? 0 : 0xFFFFFFFFu);
            L kl = lit_const(x, k, 4);
            if (a != b) I2(x, X64_MOVAPS, xmm(a), xmm(b));
            I2(x, neg ? X64_XORPS : X64_ANDPS, xmm(a), ripm(16, kl));
            return 1;
        }
        if (op == CVM_OP_VABS) {
            if (lt == 3) return 0;
            static const int o[3] = { X64_PABSB, X64_PABSW, X64_PABSD };
            I2(x, o[lt], xmm(a), xmm(b));
            return 1;
        }
        if (a == b) return 0;
        I2(x, X64_PXOR, xmm(a), xmm(a));
        I2(x, SSE_INT_SUB[lt], xmm(a), xmm(b));
        return 1;
    }
    case CVM_OP_VSQRT: {
        unsigned lt = cvm_lane(w);
        if (fpdet || lt < 4) return 0;
        I2(x, lt == 4 ? X64_SQRTPS : X64_SQRTPD, xmm(a), xmm(b));
        return 1;
    }
    case CVM_OP_VMOVMSK: {
        unsigned lt = cvm_lane(w);
        if (lt == 1) return 0;
        I2(x, lt == 0 ? X64_PMOVMSKB : (lt == 2 || lt == 4) ? X64_MOVMSKPS : X64_MOVMSKPD, D(x, a), xmm(b));
        return 1;
    }
    case CVM_OP_VSPLAT: {
        unsigned lt = cvm_lane(w);
        if (lt == 2 || lt == 4) { I2(x, X64_MOVD, xmm(a), D(x, b)); I3(x, X64_PSHUFD, xmm(a), xmm(a), imm(0)); return 1; }
        if (lt == 3 || lt == 5) { I2(x, X64_MOVQ, xmm(a), Q(x, b)); I2(x, X64_PUNPCKLQDQ, xmm(a), xmm(a)); return 1; }
        return 0;
    }
    case CVM_OP_VEXTRACT: {
        unsigned lt = cvm_lane(w), idx = (w >> 23) & 15;
        static const int o[6] = { X64_PEXTRB, X64_PEXTRW, X64_PEXTRD, X64_PEXTRQ, X64_PEXTRD, X64_PEXTRQ };
        I3(x, o[lt], (lt == 3 || lt == 5) ? Q(x, a) : D(x, a), xmm(b), imm(idx));
        return 1;
    }
    case CVM_OP_VINSERT: {
        unsigned lt = cvm_lane(w), idx = (w >> 23) & 15;
        static const int o[6] = { X64_PINSRB, X64_PINSRW, X64_PINSRD, X64_PINSRQ, X64_PINSRD, X64_PINSRQ };
        I3(x, o[lt], xmm(a), (lt == 3 || lt == 5) ? Q(x, b) : D(x, b), imm(idx));
        return 1;
    }
    default:
        return 0;
    }
}

/* ── Functions and the module ────────────────────────────────────────────── */

static int function(tx *x, uint32_t fi, char *err, size_t errlen) {
    const cvm_module *m = x->m;
    const cvm_func *f = &m->funcs[fi];
    x->fi = fi;
    x->fbase = f->code_offset;
    x->fa = &x->facts[fi];
    x->frame = x->fa->frame_size;
    x->mask = x->fa->has_enter ? x->fa->save_mask : 0;
    x->nsave = (unsigned)__builtin_popcount(x->mask);
    x->alloca = x->fa->uses_alloca;
    {
        uint32_t pushed = 8 + 8 * x->nsave + (x->alloca ? 8 : 0);   /* incl. the return address */
        uint32_t pad = (pushed + x->frame) % 16 ? 8 : 0;
        x->below = x->frame + pad + 8 * x->nsave + (x->alloca ? 8 : 0);
    }

    E(x, "\n");
    align(x, 16);
    if (f->name && !x->as) {
        E(x, "cvm_");
        for (const char *p = f->name; *p; p++) E(x, "%c", (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' ? *p : '_');
        E(x, "_%" PRIu32 ":\n", fi);
    }
    lab(x, lbl(LF, fi));
    if (x->ap) poll_here(x, x->fbase, 0);

    for (uint32_t i = 0; i < f->code_words;) {
        const uint32_t *pc = m->code + f->code_offset + i;
        uint8_t wf = x->fa->wflags[i];
        unsigned len = cvm_insn_words(*pc);
        x->off = f->code_offset + i;
        x->pc = pc;
        x->w = *pc;
        x->entered = (wf & CVM_WF_ENTERED) != 0;
        lab(x, lbl(LW, x->off));
        if (wf & CVM_WF_REACHABLE) {
            int sub;
            const cvm_opdesc *d = cvm_op_desc_for_word(*pc, &sub);
            int rc = emit(x, d);
            x->n_insn++;
            if (rc == 0) {
                unsigned op = cvm_op(*pc);
                if (cvm_opinfo_table[op].flags & (CVM_F_BRANCH | CVM_F_CALL | CVM_F_TAILCALL | CVM_F_TERM)
                    || op == CVM_OP_ENTER) {
                    snprintf(err, errlen, "internal error: no template for control-flow op 0x%02X", op);
                    return -1;
                }
                x->n_step++;
                x->step_op[op]++;
                svc(x, CVM_SVC_STEP, x->off, x->entered);
            }
        }
        i += len;
    }
    /* Falling off the end is impossible for verified code; trap if it happens. */
    I0(x, X64_UD2);
    /* the out-of-line stubs follow the function */
    if (x->as) cvm__x64asm_flush(x->as);
    else if (x->ool.n) {
        sb_add(&x->text, "%.*s", (int)x->ool.n, x->ool.p);
        x->ool.n = 0;
    }
    return 0;
}

int cvm_aot_module_id(const cvm_module *m, int profile, uint8_t id[16]) {
    cvm_module c = *m;
    memset(c.uuid, 0, sizeof c.uuid);
    if (profile >= 0) c.profile = (uint8_t)profile;
    uint8_t *buf;
    size_t len;
    char err[64];
    if (cvm_module_write(&c, &buf, &len, err, sizeof err) != 0) return -1;
    uint64_t h1 = 0xcbf29ce484222325ull, h2 = 0x84222325cbf29ce4ull;
    for (size_t i = 0; i < len; i++) {
        h1 = (h1 ^ buf[i]) * 0x100000001b3ull;
        h2 = (h2 ^ buf[i]) * 0x100000001b3ull;
        h2 ^= h2 >> 29;
    }
    free(buf);
    for (int i = 0; i < 8; i++) { id[i] = (uint8_t)(h1 >> (8 * i)); id[8 + i] = (uint8_t)(h2 >> (8 * i)); }
    return 0;
}

static void first_err(void *ctx, const cvm_module *m, uint32_t func, uint32_t off, const char *msg) {
    char *e = ctx;
    (void)m;
    if (!e[0]) snprintf(e, 200, "verification failed (function %" PRIu32 " +%04" PRIX32 "): %s", func, off, msg);
}

static void tx_free(tx *x) {
    if (x->facts) cvm_facts_free(x->facts, x->m->nfuncs);
    for (int k = 0; k < NLK; k++) free(x->lsym[k]);
    free(x->text.p);
    free(x->ool.p);
    free(x->ro.p);
    free(x);
}

/* Verify and translate every function, as text (as == NULL: the code in
 * x->text, constants in x->ro) or into the encoder. NULL on failure. */
static tx *generate(const cvm_module *m, int auto_poll, cvm_x64asm *as, const uint32_t ext[2], char *err, size_t errlen) {
    if (m->profile > CVM_PROFILE_SANDBOX) { snprintf(err, errlen, "unknown profile %u", m->profile); return NULL; }
    char verr[200] = "";
    cvm_verify_opts vo = { first_err, verr, 1, 0 };
    tx *x = calloc(1, sizeof *x);
    if (!x) { snprintf(err, errlen, "out of memory"); return NULL; }
    x->m = m;
    if (cvm_verify(m, &vo, &x->facts) != 0) { snprintf(err, errlen, "%s", verr); x->facts = NULL; tx_free(x); return NULL; }
    x->sbx = m->profile == CVM_PROFILE_SANDBOX;
    x->ap = auto_poll || (m->flags & CVM_MF_AUTO_POLL);
    x->det = (m->flags & CVM_MF_DETERMINISTIC) != 0;
    x->map = x->sbx ? MAP_SBX : MAP_NAT;
    x->as = as;
    if (as) {
        /* the runtime's symbols, and room for a label per code word */
        static const int ek[3] = { EPOLL, ESVCN, ESVCS };
        for (int i = 0; i < 3; i++) {
            x->lsym[ek[i]] = malloc(sizeof(uint32_t));
            if (!x->lsym[ek[i]]) { snprintf(err, errlen, "out of memory"); tx_free(x); return NULL; }
            x->lsym[ek[i]][0] = ext[i == 0 ? 0 : 1];
            x->lcap[ek[i]] = 1;
        }
        if (m->code_words) symof(x, lbl(LW, (uint32_t)m->code_words - 1));
        if (m->nfuncs) symof(x, lbl(LF, (uint32_t)m->nfuncs - 1));
    }
    stream(x, 0);
    lab(x, lbl(LCS, 0));
    for (uint32_t fi = 0; fi < m->nfuncs; fi++)
        if (function(x, fi, err, errlen) != 0) { tx_free(x); return NULL; }
    lab(x, lbl(LCE, 0));
    if (x->oom || x->text.oom || x->ool.oom || x->ro.oom) { snprintf(err, errlen, "out of memory"); tx_free(x); return NULL; }
    return x;
}

int cvm__x64_generate(const cvm_module *m, int auto_poll, cvm__x64_code *out, char *err, size_t errlen) {
    memset(out, 0, sizeof *out);
    tx *x = generate(m, auto_poll, NULL, NULL, err, errlen);
    if (!x) return -1;
    out->code = x->text.p;
    out->code_len = x->text.n;
    out->ro = x->ro.p;
    out->ro_len = x->ro.n;
    out->n_insn = x->n_insn;
    out->n_step = x->n_step;
    x->text.p = x->ro.p = NULL;
    tx_free(x);
    return 0;
}

void cvm__x64_code_free(cvm__x64_code *c) {
    free(c->code);
    free(c->ro);
    memset(c, 0, sizeof *c);
}

/* the reachable instructions, which the sandbox's fault map lists */
static size_t count_reachable(const tx *x) {
    const cvm_module *m = x->m;
    size_t n = 0;
    for (uint32_t fi = 0; fi < m->nfuncs; fi++) {
        const cvm_func *f = &m->funcs[fi];
        for (uint32_t i = 0; i < f->code_words; i += cvm_insn_words(m->code[f->code_offset + i]))
            if (x->facts[fi].wflags[i] & CVM_WF_REACHABLE) n++;
    }
    return n;
}

int cvm__x64_compile(const cvm_module *m, int auto_poll, cvm_x64asm *as, cvm__x64_bin *out, char *err, size_t errlen) {
    uint32_t ext[2] = { out->ext_poll, out->ext_svc };
    out->fsym = out->pcwords = out->pcsyms = NULL;
    out->npc = 0;
    tx *x = generate(m, auto_poll, as, ext, err, errlen);
    if (!x) return -1;
    int rc = 0;
    out->fsym = malloc((m->nfuncs ? m->nfuncs : 1) * sizeof *out->fsym);
    if (!out->fsym) rc = -1;
    for (uint32_t fi = 0; rc == 0 && fi < m->nfuncs; fi++) out->fsym[fi] = symof(x, lbl(LF, fi));
    out->code_start = symof(x, lbl(LCS, 0));
    out->code_end = symof(x, lbl(LCE, 0));
    if (rc == 0 && x->sbx) {
        size_t n = count_reachable(x);
        out->pcwords = malloc((n ? n : 1) * sizeof *out->pcwords);
        out->pcsyms = malloc((n ? n : 1) * sizeof *out->pcsyms);
        if (!out->pcwords || !out->pcsyms) rc = -1;
        for (uint32_t fi = 0; rc == 0 && fi < m->nfuncs; fi++) {
            const cvm_func *f = &m->funcs[fi];
            for (uint32_t i = 0; i < f->code_words; i += cvm_insn_words(m->code[f->code_offset + i]))
                if (x->facts[fi].wflags[i] & CVM_WF_REACHABLE) {
                    out->pcwords[out->npc] = f->code_offset + i;
                    out->pcsyms[out->npc++] = symof(x, lbl(LW, f->code_offset + i));
                }
        }
    }
    if (rc != 0 || x->oom) { snprintf(err, errlen, "out of memory"); rc = -1; }
    out->n_insn = x->n_insn;
    out->n_step = x->n_step;
    tx_free(x);
    if (rc) cvm__x64_bin_free(out);
    return rc;
}

void cvm__x64_bin_free(cvm__x64_bin *b) {
    free(b->fsym);
    free(b->pcwords);
    free(b->pcsyms);
    b->fsym = b->pcwords = b->pcsyms = NULL;
    b->npc = 0;
}

int cvm_x64_translate(const cvm_module *m0, const cvm_x64_opts *opts, FILE *out, char *err, size_t errlen) {
    cvm_x64_opts def = { -1, 0, 0 };
    if (!opts) opts = &def;
    cvm_module mc = *m0;
    if (opts->profile >= 0) mc.profile = (uint8_t)opts->profile;
    const cvm_module *m = &mc;
    tx *x = generate(m, opts->auto_poll, NULL, NULL, err, errlen);
    if (!x) return -1;

    uint8_t id[16];
    int rc = cvm_aot_module_id(m, -1, id);
    if (rc != 0) snprintf(err, errlen, "cannot serialize the module");

    if (rc == 0) {
        fprintf(out, "# CVM-64 module translated by cvm2asm (x86-64, %s profile%s)\n", x->sbx ? "sandbox" : "native", x->ap ? ", auto-poll" : "");
        fprintf(out, "\t.intel_syntax noprefix\n\t.text\n");
        /* registration */
        E(x, "\n.Lreg:\n\tlea rdi, [rip + .Limage]\n\tjmp cvm_aot_register\n");
        E(x, "\t.section .init_array,\"aw\"\n\t.p2align 3\n\t.quad .Lreg\n");
        /* constants and jump tables */
        E(x, "\n\t.section .rodata\n%.*s", (int)x->ro.n, x->ro.p ? x->ro.p : "");
        /* fault map: every instruction of the sandbox profile */
        uint32_t npc = 0;
        E(x, "\t.p2align 2\n.Lpcmap:\n");
        if (x->sbx)
            for (uint32_t fi = 0; fi < m->nfuncs; fi++) {
                const cvm_func *f = &m->funcs[fi];
                for (uint32_t i = 0; i < f->code_words; i += cvm_insn_words(m->code[f->code_offset + i])) {
                    if (!(x->facts[fi].wflags[i] & CVM_WF_REACHABLE)) continue;
                    E(x, "\t.long .Lw%" PRIu32 " - .Lcode_start, %" PRIu32 "\n", f->code_offset + i, f->code_offset + i);
                    npc++;
                }
            }
        E(x, "\n\t.section .data.rel.ro,\"aw\"\n\t.p2align 3\n.Lentries:\n");
        for (uint32_t fi = 0; fi < m->nfuncs; fi++) E(x, "\t.quad .Lf%" PRIu32 "\n", fi);
        E(x, "\n\t.data\n\t.p2align 3\n.Limage:\n\t.long 0x%08X, %d\n\t.byte ", CVM_AOT_MAGIC, CVM_AOT_ABI_VERSION);
        for (int i = 0; i < 16; i++) E(x, "%s%u", i ? ", " : "", id[i]);
        E(x, "\n\t.long %u, %u, %zu, %" PRIu32 "\n", m->profile, x->ap ? (unsigned)CVM_AOT_IMG_AUTO_POLL : 0u, m->nfuncs, npc);
        E(x, "\t.quad .Lentries, .Lpcmap, .Lcode_start, .Lcode_end, 0\n");
        E(x, "\n\t.section .note.GNU-stack,\"\",@progbits\n");
        if (x->text.oom) { snprintf(err, errlen, "out of memory"); rc = -1; }
        else if (fwrite(x->text.p, 1, x->text.n, out) != x->text.n) { snprintf(err, errlen, "write error"); rc = -1; }
    }
    if (rc == 0 && opts->stats) {
        fprintf(stderr, "cvm2asm: %lu instructions, %lu with templates, %lu stepped by the interpreter\n",
                x->n_insn, x->n_insn - x->n_step, x->n_step);
        for (unsigned op = 0; op < 256; op++)
            if (x->step_op[op]) fprintf(stderr, "  stepped: %-10s %lu\n", cvm_opinfo_table[op].mnemonic, x->step_op[op]);
    }
    tx_free(x);
    return rc;
}
