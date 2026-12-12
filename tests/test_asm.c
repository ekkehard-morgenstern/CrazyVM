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
 * test_asm.c — tests for the encoder/decoder, assembler, disassembler and
 * module reader/writer.
 *
 *   test_asm [EXAMPLES.s]
 */
#define _POSIX_C_SOURCE 200809L   /* open_memstream */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/disasm.h"
#include "cvm/insn.h"
#include "cvm/module.h"

static int failures = 0;
#define FAIL(...) do { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

/* ── Growable text buffer ────────────────────────────────────────────────── */
typedef struct tbuf { char *p; size_t len, cap; } tbuf;
static void tb_printf(tbuf *b, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (b->p && b->len + (size_t)n < b->cap) { b->len += (size_t)n; return; }
        b->cap = (b->cap + (size_t)n + 1) * 2;
        b->p = realloc(b->p, b->cap);
        if (!b->p) exit(1);
    }
}

/* ── Diagnostics capture ─────────────────────────────────────────────────── */
static tbuf diags;
static void capture(void *ctx, const char *msg) { (void)ctx; tb_printf(&diags, "%s\n", msg); }

static int assemble(const char *src, cvm_module *m) {
    diags.len = 0;
    if (diags.p) diags.p[0] = '\0';
    cvm_asm_opts o = { "test.s", capture, NULL, 0, NULL };
    return cvm_assemble(src, strlen(src), &o, m);
}

/* ── 1. Every instruction form through text ──────────────────────────────── */

static const unsigned lane_bits[CVM_LANE_COUNT] = { 8, 16, 32, 64, 32, 64 };

/* Fill an instruction with distinctive sample operand values. */
static void sample_operands(cvm_insn *in) {
    static const int32_t table[2] = { 0, 0 };
    for (int i = 0; i < in->nops; i++) {
        cvm_opval *v = &in->val[i];
        const cvm_operand *t = &in->tmpl[i];
        switch ((cvm_opnd_kind)t->kind) {
        case CVM_OPND_GPR: case CVM_OPND_VREG: case CVM_OPND_LREG:
            v->reg = (uint8_t)(t->field == CVM_FIELD_A ? 1 : t->field == CVM_FIELD_B ? 12 :
                               t->field == CVM_FIELD_C ? 3 : 14);
            break;
        case CVM_OPND_MEM_D16:   v->reg = 15; v->disp = -1234; break;
        case CVM_OPND_MEM_D12X8: v->reg = 5;  v->disp = -800; break;
        case CVM_OPND_MEM_IDX:   v->reg = 5;  v->reg2 = 6; v->scale = 2; v->disp = 300; break;
        case CVM_OPND_MEM_BASE:  v->reg = 5;  break;
        case CVM_OPND_S8:    v->v = -100; break;
        case CVM_OPND_U8:    v->v = 200; break;
        case CVM_OPND_S16:   v->v = -30000; break;
        case CVM_OPND_U5:    v->v = 17; break;
        case CVM_OPND_U6:    v->v = 45; break;
        case CVM_OPND_S20:   v->v = -500000; break;
        case CVM_OPND_U24:   v->v = 0xABCDE; break;
        case CVM_OPND_BIT6:  v->v = 37; break;
        case CVM_OPND_VSH:   v->v = in->lane >= 0 && lane_bits[in->lane] - 1 < 5 ? lane_bits[in->lane] - 1 : 5; break;
        case CVM_OPND_LANE:  v->v = 1; break;
        case CVM_OPND_FRAME: v->v = 4096 + 16; break;
        case CVM_OPND_MASK:  v->v = 0x2D; break;
        case CVM_OPND_LIT32: v->v = in->opcode == CVM_OP_LI32 ? -123456789 : 0x12345678; break;
        case CVM_OPND_LIT64: v->lit[0] = 0xFEDCBA9876543210ull; break;
        case CVM_OPND_FLIT32: v->lit[0] = 0x3FC00000u; break;              /* 1.5f   */
        case CVM_OPND_FLIT64: v->lit[0] = 0xC006000000000000ull; break;    /* -2.75  */
        case CVM_OPND_LIT128: v->lit[0] = 0x0011223344556677ull; v->lit[1] = 0x8899AABBCCDDEEFFull; break;
        case CVM_OPND_TABLE: in->ntable = 2; in->table = table; break;
        default: v->v = 0; break;   /* labels (self), fn/imp/sym index 0 */
        }
    }
}

typedef struct form_ctx { char label[32]; } form_ctx;
static const char *f_label(void *c, int64_t rel) { return rel == 0 ? ((form_ctx *)c)->label : NULL; }
static const char *f_func(void *c, uint32_t i)   { (void)c; return i == 0 ? "f" : NULL; }
static const char *f_import(void *c, uint32_t i) { (void)c; return i == 0 ? "imp" : NULL; }
static const char *f_sym(void *c, uint32_t i)    { (void)c; return i == 0 ? "d" : NULL; }

static void add_form(tbuf *src, uint32_t **words, size_t *nwords, size_t *cap, cvm_insn *in, int *count) {
    uint32_t w[8];
    char err[200];
    sample_operands(in);
    if (cvm_encode(in, w, 8, err, sizeof err) != 0) {
        char mn[64];
        cvm_format_mnemonic(in, mn, sizeof mn);
        FAIL("encode %s: %s", mn, err);
        return;
    }
    unsigned n = cvm_insn_size(in);

    /* decode must give back an equivalent instruction */
    cvm_insn d;
    unsigned dn = cvm_decode(w, n, &d);
    CHECK(dn == n, "decode length for opcode 0x%02X (got %u, want %u)", in->opcode, dn, n);
    if (dn == n) {
        CHECK(d.opcode == in->opcode && d.subop == in->subop && d.lane == in->lane &&
              d.size == in->size && d.order == in->order, "decode fields for opcode 0x%02X", in->opcode);
    }

    /* every single-bit neighbour: the fast checker must agree with the decoder */
    for (unsigned b = 0; b < 32; b++) {
        uint32_t nb[8];
        memcpy(nb, w, sizeof nb);
        nb[0] ^= 1u << b;
        cvm_insn x;
        int cs, cl;
        unsigned dn2 = cvm_decode(nb, n + 4 < 8 ? n + 4 : 8, &x);
        unsigned cn2 = cvm_insn_check(nb, n + 4 < 8 ? n + 4 : 8, &cs, &cl);
        CHECK(dn2 == cn2 && (!dn2 || (cs == x.subop && cl == x.lane)),
              "cvm_insn_check disagrees with cvm_decode on %08X (bit %u of a valid form): %u vs %u", nb[0], b, cn2, dn2);
    }

    form_ctx fc;
    snprintf(fc.label, sizeof fc.label, ".F%d", *count);
    cvm_names names = { f_label, f_func, f_import, f_sym, &fc };
    char text[256];
    cvm_format_insn(in, &names, (*count) & 1, text, sizeof text);   /* alternate ABI/raw names */
    tb_printf(src, "%s: %s\n", fc.label, text);
    for (unsigned k = 0; k < n; k++) {
        if (*nwords == *cap) { *cap = *cap ? *cap * 2 : 1024; *words = realloc(*words, *cap * 4); }
        (*words)[(*nwords)++] = w[k];
    }
    (*count)++;
}

static void test_all_forms(void) {
    tbuf src = { 0 };
    uint32_t *words = NULL;
    size_t nwords = 0, cap = 0;
    int count = 0;
    tb_printf(&src, ".import imp = \"m\".\"n\"\n.data\nd: .quad 0\n.sym d\n.text\n.func f\n");

    for (unsigned op = 0; op < 256; op++) {
        const cvm_opinfo *o = &cvm_opinfo_table[op];
        if (!o->mnemonic) continue;
        int subs[80], nsubs = 0;
        if (!(o->flags & CVM_F_SUBOP)) subs[nsubs++] = -1;
        for (int s = 0; s < CVM_SUB__COUNT; s++) if (cvm_subop_table[s].parent == op) subs[nsubs++] = s;
        for (int si = 0; si < nsubs; si++) {
            unsigned lanes = cvm_insn_lanes(op, subs[si]);
            for (int lane = lanes ? 0 : -1; lane < (lanes ? CVM_LANE_COUNT : 0); lane++) {
                if (lane >= 0 && !(lanes & (1u << lane))) continue;
                int nsz = (o->flags & CVM_F_ATOMIC) ? 4 : 1;
                int nord = (o->flags & (CVM_F_ATOMIC | CVM_F_ORDER)) ? 4 : 1;
                for (int sz = 0; sz < nsz; sz++)
                    for (int od = 0; od < nord; od++) {
                        cvm_insn in;
                        cvm_insn_init(&in, op, subs[si]);
                        in.lane = (int8_t)lane;
                        if (o->flags & CVM_F_ATOMIC) in.size = (int8_t)sz;
                        if (o->flags & (CVM_F_ATOMIC | CVM_F_ORDER)) in.order = (int8_t)od;
                        add_form(&src, &words, &nwords, &cap, &in, &count);
                    }
            }
        }
    }
    tb_printf(&src, ".endfunc\n");

    cvm_module m;
    int errs = assemble(src.p, &m);
    CHECK(errs == 0, "all-forms source failed to assemble:\n%s", diags.p);
    if (errs == 0) {
        CHECK(m.code_words == nwords, "all-forms: %zu words assembled, %zu expected", m.code_words, nwords);
        for (size_t i = 0; i < nwords && i < m.code_words; i++)
            if (m.code[i] != words[i]) { FAIL("all-forms: word %zu is %08X, expected %08X", i, m.code[i], words[i]); break; }

        /* and the module-level disassembler must reproduce the same bytes */
        uint8_t *b1, *b2;
        size_t l1, l2;
        char err[200];
        cvm_module_write(&m, &b1, &l1, err, sizeof err);
        char *text; size_t tlen;
        FILE *f = open_memstream(&text, &tlen);
        cvm_disasm_module(&m, f, NULL);
        fclose(f);
        cvm_module m2;
        CHECK(assemble(text, &m2) == 0, "all-forms disassembly does not re-assemble:\n%s", diags.p);
        if (!diags.len) {
            cvm_module_write(&m2, &b2, &l2, err, sizeof err);
            CHECK(l1 == l2 && memcmp(b1, b2, l1) == 0, "all-forms: disassemble/re-assemble differs");
            free(b2);
            cvm_module_free(&m2);
        }
        free(text);
        free(b1);
        cvm_module_free(&m);
    }
    printf("  all forms: %d instruction forms round-tripped\n", count);
    free(src.p);
    free(words);
}

/* ── 2. Random words ─────────────────────────────────────────────────────── */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)rng; }

static void test_random_words(void) {
    tbuf src = { 0 };
    uint32_t *expect = malloc(4 * 400000);
    size_t ne = 0;
    int decoded = 0, tried = 0, mismatches = 0;
    tb_printf(&src, ".func f\n");
    uint32_t buf[8];
    for (tried = 0; tried < 2000000; tried++) {
        for (int k = 0; k < 8; k++) buf[k] = rnd();
        /* bias toward valid opcodes and zero reserved bits sometimes */
        if (tried & 1) buf[0] &= 0x00FFFFFF | (rnd() & 0x0F000000);
        cvm_insn in;
        int csub = -2, clane = -2;
        unsigned n = cvm_decode(buf, 8, &in);
        unsigned cn = cvm_insn_check(buf, 8, &csub, &clane);
        if (cn != n || (n && (csub != in.subop || clane != in.lane))) {
            if (++mismatches <= 5)
                FAIL("cvm_insn_check disagrees with cvm_decode on %08X: %u vs %u", buf[0], cn, n);
            continue;
        }
        if (!n) continue;
        decoded++;
        /* skip operands that refer to labels/functions/imports/symbols */
        int skip = in.opcode == CVM_OP_JMPT;
        for (int i = 0; i < in.nops; i++) {
            cvm_opnd_kind k = (cvm_opnd_kind)in.tmpl[i].kind;
            if (k == CVM_OPND_REL12 || k == CVM_OPND_REL16 || k == CVM_OPND_REL24 || k == CVM_OPND_FN20 ||
                k == CVM_OPND_FN24 || k == CVM_OPND_IMP24 || k == CVM_OPND_SYM20 || k == CVM_OPND_TABLE)
                skip = 1;
        }
        if (skip || ne + n > 400000) continue;
        char text[256];
        cvm_format_insn(&in, NULL, tried & 2, text, sizeof text);
        tb_printf(&src, "    %s\n", text);
        memcpy(expect + ne, buf, n * 4);
        ne += n;
    }
    tb_printf(&src, ".endfunc\n");
    cvm_module m;
    int errs = assemble(src.p, &m);
    CHECK(errs == 0, "random words: text does not re-assemble:\n%.2000s", diags.p);
    if (!errs) {
        CHECK(m.code_words == ne, "random words: %zu words, expected %zu", m.code_words, ne);
        for (size_t i = 0; i < ne && i < m.code_words; i++)
            if (m.code[i] != expect[i]) { FAIL("random words: word %zu is %08X, expected %08X", i, m.code[i], expect[i]); break; }
        cvm_module_free(&m);
    }
    printf("  random words: %d of %d decoded, %zu words round-tripped through text\n", decoded, tried, ne);
    free(src.p);
    free(expect);
}

/* ── 3. Examples: known encodings and file round trip ────────────────────── */

static void test_examples(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { FAIL("cannot open %s", path); return; }
    char *src = malloc(1 << 20);
    size_t n = fread(src, 1, (1 << 20) - 1, f);
    fclose(f);
    src[n] = '\0';

    cvm_module m;
    if (assemble(src, &m) != 0) { FAIL("examples do not assemble:\n%s", diags.p); free(src); return; }

    /* fib: the encoding table in 07-assembly-language.md §2 (call = function 1 here) */
    static const uint32_t fib[] = { 0x00A02058, 0x0000030B, 0x00000940, 0xFFFF9030, 0x00000103,
                                    0x00000A40, 0xFFFE9030, 0x00000103, 0x000A0010, 0x00000007, 0x00000007 };
    CHECK(m.nfuncs >= 2 && strcmp(m.funcs[1].name, "fib") == 0, "examples: function 1 is fib");
    CHECK(m.funcs[1].code_words == 11 && memcmp(m.code + m.funcs[1].code_offset, fib, sizeof fib) == 0,
          "examples: fib encoding differs from 07-assembly-language.md");
    /* classify: JMPT word and offsets from 07 §4 */
    static const uint32_t jt[] = { 0x00040009, 7, 9, 11, 9 };
    CHECK(memcmp(m.code + m.funcs[3].code_offset, jt, sizeof jt) == 0, "examples: classify jump table");
    CHECK(m.entry_func == 0, "examples: entry is main");
    CHECK(m.funcs[0].flags & CVM_FF_ADDRESS_TAKEN, "examples: main is address-taken (.fnref)");
    CHECK(m.funcs[1].flags & CVM_FF_ADDRESS_TAKEN, "examples: fib is address-taken (lfn)");
    CHECK(!(m.funcs[2].flags & CVM_FF_ADDRESS_TAKEN), "examples: sum is not address-taken");
    CHECK(m.data_align == 64 && m.data_init == 48 && m.data_total == 64 + 4096,
          "examples: data layout (align %u, init %" PRIu64 ", total %" PRIu64 ")",
          m.data_align, m.data_init, m.data_total);
    CHECK(m.nsyms == 4 && m.syms[3].offset == 64, "examples: buffer in BSS at 64");
    CHECK(m.nrelocs == 2 && m.relocs[0].site == 16 && m.relocs[1].kind == CVM_RELOC_FUNC, "examples: relocations");

    /* write -> read -> write is stable; disassemble -> assemble is identical */
    uint8_t *b1, *b2, *b3;
    size_t l1, l2, l3;
    char err[200];
    CHECK(cvm_module_write(&m, &b1, &l1, err, sizeof err) == 0, "write: %s", err);
    cvm_module r;
    CHECK(cvm_module_read(b1, l1, &r, err, sizeof err) == 0, "read: %s", err);
    CHECK(cvm_module_write(&r, &b2, &l2, err, sizeof err) == 0, "rewrite: %s", err);
    CHECK(l1 == l2 && memcmp(b1, b2, l1) == 0, "examples: write/read/write not stable");

    char *text; size_t tlen;
    FILE *mf = open_memstream(&text, &tlen);
    cvm_disasm_opts o = { 1, 1 };   /* raw registers, no comments: another syntax path */
    cvm_disasm_module(&r, mf, &o);
    fclose(mf);
    cvm_module m2;
    CHECK(assemble(text, &m2) == 0, "examples: disassembly does not re-assemble:\n%s", diags.p);
    if (!diags.len) {
        CHECK(cvm_module_write(&m2, &b3, &l3, err, sizeof err) == 0, "write 3");
        CHECK(l1 == l3 && memcmp(b1, b3, l1) == 0, "examples: disassemble/re-assemble differs");
        free(b3);
        cvm_module_free(&m2);
    }
    free(text); free(b1); free(b2); free(src);
    cvm_module_free(&r);
    cvm_module_free(&m);
}

/* ── 4. Branch relaxation ────────────────────────────────────────────────── */

static void test_relaxation(void) {
    tbuf src = { 0 };
    tb_printf(&src, ".func f\n.top:\n    blti a0, 2, .far\n    beq a0, a1, .veryfar\n");
    for (int i = 0; i < 3000; i++) tb_printf(&src, "    nop\n");
    tb_printf(&src, ".far:\n    bbs a0, 63, .top\n");
    for (int i = 0; i < 40000; i++) tb_printf(&src, "    nop\n");
    tb_printf(&src, ".veryfar:\n    bne a0, a1, .top\n    ret\n.endfunc\n");
    cvm_module m;
    if (assemble(src.p, &m) != 0) { FAIL("relaxation source: %s", diags.p); free(src.p); return; }
    const uint32_t *c = m.code;
    /* blti -> bgei +2 ; jmp .far */
    uint32_t far = 4 + 3000;           /* words: bgei, jmp, bne, jmp, 3000 nops */
    CHECK(cvm_op(c[0]) == CVM_OP_BGEI && cvm_off12(c[0]) == 2 && cvm_bi_imm8(c[0]) == 2, "relax: inverted blti");
    CHECK(cvm_op(c[1]) == CVM_OP_JMP && 1 + cvm_imm24(c[1]) == (int32_t)far, "relax: jmp to .far");
    CHECK(cvm_op(c[2]) == CVM_OP_BNE && cvm_imm16(c[2]) == 2, "relax: inverted beq");
    /* .far: bbs ... .top (backward 3004 > 2048) -> bbc +2 ; jmp .top */
    CHECK(cvm_op(c[far]) == CVM_OP_BBC && cvm_bb_bit(c[far]) == 63, "relax: inverted bbs");
    CHECK(cvm_op(c[far + 1]) == CVM_OP_JMP && (int64_t)far + 1 + cvm_imm24(c[far + 1]) == 0, "relax: jmp back to .top");
    uint32_t veryfar = far + 2 + 40000;
    CHECK(3 + cvm_imm24(c[3]) == (int32_t)veryfar, "relax: jmp to .veryfar");
    CHECK(cvm_op(c[veryfar]) == CVM_OP_BEQ && cvm_op(c[veryfar + 1]) == CVM_OP_JMP, "relax: backward beq");
    cvm_module_free(&m);
    free(src.p);
}

/* ── 5. Error messages ───────────────────────────────────────────────────── */

static void expect_error(const char *src, const char *substr) {
    cvm_module m;
    int errs = assemble(src, &m);
    if (errs == 0) { FAIL("expected an error containing \"%s\" for:\n%s", substr, src); cvm_module_free(&m); return; }
    CHECK(strstr(diags.p, substr) != NULL, "expected \"%s\", got:\n%s", substr, diags.p);
}

#define IN_FUNC(body) ".func f\n" body "\n    ret\n.endfunc\n"

static void test_errors(void) {
    expect_error(IN_FUNC("    addi a0, a0, 40000"), "out of range");
    expect_error(IN_FUNC("    frobnicate a0"), "unknown instruction 'frobnicate'");
    expect_error(IN_FUNC("    beq a0, a1, .nowhere"), "undefined label '.nowhere'");
    expect_error(IN_FUNC("    vadd.w v0, v1"), "takes 3 operands");
    expect_error(IN_FUNC("    vadd v0, v1, v2"), "missing lane-type suffix");
    expect_error(IN_FUNC("    vmul.l v0, v1, v2"), "lane type .l not allowed");
    expect_error(IN_FUNC("    vand.w v0, v1, v2"), "unknown instruction");
    expect_error(IN_FUNC("    ald a0, [a1]"), "missing size suffix");
    expect_error(IN_FUNC("    ext a0, a1"), "needs a variant");
    expect_error(IN_FUNC("    add a0, v1, a2"), "vector register");
    expect_error(IN_FUNC("    fadd.d v0, a1, v2"), "general-purpose register");
    expect_error(IN_FUNC("    ld64 a0, [a1 + a2]"), "no index register");
    expect_error(IN_FUNC("    ldx64 a0, [a1 + 8]"), "indexed operand");
    expect_error(IN_FUNC("    ldx64 a0, [a1 + a2<<4]"), "<<0 .. <<3");
    expect_error(IN_FUNC("    ldx64 a0, [a1 + a2 + 600]"), "out of range");
    expect_error(IN_FUNC("    ldp a0, a1, [a2 + 4]"), "multiple of 8");
    expect_error(IN_FUNC("    call nofunc"), "undefined function 'nofunc'");
    expect_error(IN_FUNC("    hcall nothing"), "undefined import 'nothing'");
    expect_error(IN_FUNC("    lga a0, nosym"), "undefined data label 'nosym'");
    expect_error(IN_FUNC("    enter 8, {}"), "multiple of 16");
    expect_error(IN_FUNC("    enter 16, {a0}"), "s0..s5");
    expect_error(IN_FUNC("    shli a0, a0, 64"), "out of range");
    expect_error(IN_FUNC("    vshli.h v0, v1, 16"), "out of range");
    expect_error(IN_FUNC("    vextract.d a0, v1, 2"), "out of range");
    expect_error(IN_FUNC("    li32 a0, 0x80000000"), "out of range");
    expect_error(IN_FUNC("    fli.s v0, 0x123456789"), "too wide");
    expect_error(IN_FUNC(".x:\n.x:"), "defined twice");
    expect_error(IN_FUNC("    li a0, 99999999999999999999"), "does not fit in 64 bits");
    expect_error(IN_FUNC("    li a0, UNDEFINED_CONST"), "unknown constant");
    expect_error("    add a0, a0, a0\n", "outside of a function");
    expect_error(".func f\n    ret\n", "no .endfunc");
    expect_error(".data\nx: .byte 300\n", "does not fit");
    expect_error(".bss\n.byte 1\n", "only .zero, .align and labels");
    expect_error(".data\n.align 3\n", "power of two");
    expect_error(".frob\n", "unknown directive .frob");
    expect_error(".func f\n.func g\n", "nested .func");
    expect_error(".func f\n.endfunc\n", "is empty");
    expect_error(".entry nobody\n" IN_FUNC(""), "undefined function 'nobody'");
    expect_error(IN_FUNC("    li a0, \"str\""), "expected a value");
    expect_error(IN_FUNC("    mov a0, a1 @"), "unexpected character");
}

/* ── 6. Module reader robustness ─────────────────────────────────────────── */

static void test_reader(void) {
    cvm_module m, r;
    char err[200];
    CHECK(assemble(".module t\n.profile sandbox\n.flags deterministic no_threads\n.stack 256\n"
                   ".allocastack 64\n.memory 16, 1024\n.extensions 2\n" IN_FUNC(""), &m) == 0,
          "reader: base module: %s", diags.p);
    uint8_t *b;
    size_t l;
    cvm_module_write(&m, &b, &l, err, sizeof err);
    CHECK(cvm_module_read(b, l, &r, err, sizeof err) == 0, "reader: %s", err);
    CHECK(r.profile == CVM_PROFILE_SANDBOX && r.flags == (CVM_MF_DETERMINISTIC | CVM_MF_NO_THREADS) &&
          r.min_stack == 256 && r.min_alloca == 64 && r.mem_initial == 16 && r.mem_max == 1024 &&
          r.extensions == 2 && strcmp(r.name, "t") == 0, "reader: header fields");
    cvm_module_free(&r);

    /* every truncation must be rejected cleanly (and never crash) */
    int rejected = 0;
    for (size_t cut = 0; cut < l; cut++)
        if (cvm_module_read(b, cut, &r, err, sizeof err) != 0) rejected++;
        else cvm_module_free(&r);
    CHECK(rejected > 0, "reader: truncations accepted");

    /* single-byte corruptions must never crash (accepted or rejected) */
    for (size_t i = 0; i < l; i++) {
        uint8_t save = b[i];
        b[i] ^= 0xFF;
        if (cvm_module_read(b, l, &r, err, sizeof err) == 0) cvm_module_free(&r);
        b[i] = save;
    }
    b[0] = 0;
    CHECK(cvm_module_read(b, l, &r, err, sizeof err) != 0 && strstr(err, "magic"), "reader: bad magic");
    free(b);
    cvm_module_free(&m);
}

int main(int argc, char **argv) {
    test_all_forms();
    test_random_words();
    if (argc > 1) test_examples(argv[1]);
    test_relaxation();
    test_errors();
    test_reader();
    free(diags.p);
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("assembler/disassembler OK\n");
    return 0;
}
