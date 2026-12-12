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
 * test_verify.c — tests for the load-time verifier.
 *
 *   test_verify [EXAMPLES.s]
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/insn.h"
#include "cvm/module.h"
#include "cvm/verify.h"

static int failures = 0;
#define FAIL(...) do { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static char msgs[8192];
static size_t msgs_len;

static void collect(void *ctx, const cvm_module *m, uint32_t func, uint32_t off, const char *msg) {
    (void)ctx; (void)m;
    int n = snprintf(msgs + msgs_len, sizeof msgs - msgs_len, "[%" PRIu32 "+%" PRIu32 "] %s\n",
                     func == CVM_VERIFY_MODULE ? 9999u : func, off, msg);
    if (n > 0 && msgs_len + (size_t)n < sizeof msgs) msgs_len += (size_t)n;
}
static void asm_diag(void *ctx, const char *msg) { (void)ctx; fprintf(stderr, "  asm: %s\n", msg); }

static int build(const char *src, cvm_module *m) {
    cvm_asm_opts o = { "t.s", asm_diag, NULL, 0, NULL };
    if (cvm_assemble(src, strlen(src), &o, m) != 0) { FAIL("test source does not assemble:\n%s", src); return -1; }
    return 0;
}

static int verify(const cvm_module *m, cvm_facts **facts) {
    msgs_len = 0;
    msgs[0] = '\0';
    cvm_verify_opts o = { collect, NULL, 0, 0 };
    return cvm_verify(m, &o, facts);
}

static void expect_ok_module(const cvm_module *m, const char *what) {
    int e = verify(m, NULL);
    CHECK(e == 0, "%s: expected to verify, got:\n%s", what, msgs);
}

static void expect_err_module(const cvm_module *m, const char *substr, const char *what) {
    int e = verify(m, NULL);
    CHECK(e > 0, "%s: expected an error containing \"%s\", but it verified", what, substr);
    CHECK(e == 0 || strstr(msgs, substr), "%s: expected \"%s\", got:\n%s", what, substr, msgs);
}

static void expect_ok(const char *src) {
    cvm_module m;
    if (build(src, &m)) return;
    expect_ok_module(&m, src);
    cvm_module_free(&m);
}

static void expect_err(const char *src, const char *substr) {
    cvm_module m;
    if (build(src, &m)) return;
    expect_err_module(&m, substr, src);
    cvm_module_free(&m);
}

/* Re-encode the instruction at word `at` with operand `op` set to `value`. */
static void patch_operand(cvm_module *m, uint32_t at, int op, int64_t value) {
    cvm_insn in;
    unsigned n = cvm_decode(m->code + at, m->code_words - at, &in);
    if (!n) { FAIL("patch: cannot decode word %" PRIu32, at); return; }
    in.val[op].v = value;
    char err[200];
    if (cvm_encode(&in, m->code + at, n, err, sizeof err)) FAIL("patch: %s", err);
}

#define F(body) ".func f\n" body "\n.endfunc\n"

/* ── Valid code ──────────────────────────────────────────────────────────── */

static void test_valid(void) {
    /* shrink-wrapping: return before ENTER on the fast path */
    expect_ok(F("    blti a0, 2, .base\n    enter 0, {s0}\n    mov s0, a0\n    call f\n    add a0, a0, s0\n    ret\n"
                ".base:\n    ret"));
    /* sp may be read (not written) before ENTER; ARGP needs no frame */
    expect_ok(F("    mov a0, sp\n    argp a1, 8\n    ld64 a0, [a1]\n    ret"));
    /* frame accesses at the exact upper bound */
    expect_ok(F("    enter 32, {}\n    st64 [sp + 24], a0\n    stp [sp + 16], a0, a1\n    vld v0, [sp + 16]\n"
                "    ld8u a0, [sp + 31]\n    ret"));
    /* indexed sp accesses are not range-checked (01 §7.5) */
    expect_ok(F("    enter 16, {}\n    ldx64 a0, [sp + a1<<3 + 500]\n    ret"));
    /* prefetch through sp is not an access */
    expect_ok(F("    prefetch.r1 [sp + 4000]\n    ret"));
    /* loops that merge in the entered state; the same ENTER on two paths */
    expect_ok(F("    beqi a0, 0, .b\n    enter 16, {s1}\n    j .m\n.b:\n    enter 16, {s1}\n"
                ".m:\n    li s1, 0\n.loop:\n    addi s1, s1, 1\n    blt s1, a0, .loop\n    ret"));
    /* jump tables: every entry is a target */
    expect_ok(F("    jmpt a0, [.a, .b]\n    ret\n.a:\n    ret\n.b:\n    trap 1"));
    /* tail calls are allowed in both states */
    expect_ok(F("    beqi a0, 0, .t\n    enter 0, {}\n    tcall f\n.t:\n    tcall f"));
    /* stack arguments: caller frame large enough; callee reads them via ARGP */
    expect_ok(".func g stackargs=16\n    argp t0, 0\n    ld64 a0, [t0 + 8]\n    ret\n.endfunc\n"
              F("    enter 16, {}\n    st64 [sp + 8], a0\n    call g\n    ret"));
    /* atomics on the frame are sized by their size suffix */
    expect_ok(F("    enter 16, {}\n    aadd.l t0, [sp], a1\n    ret"));
    /* unreachable code after a terminator is allowed */
    expect_ok(F("    ret\n    ld64 a0, [sp]\n    ret"));
}

/* ── Invalid code ────────────────────────────────────────────────────────── */

static void test_invalid(void) {
    /* sp is never a destination */
    expect_err(F("    mov sp, a0\n    ret"), "sp cannot be a destination");
    expect_err(F("    enter 16, {}\n    addi sp, sp, -16\n    ret"), "sp cannot be a destination");
    expect_err(F("    ldp a0, sp, [a1]\n    ret"), "sp cannot be a destination");
    /* callee-saved registers */
    expect_err(F("    li s0, 1\n    ret"), "writes callee-saved register s0 before ENTER");
    expect_err(F("    enter 0, {s0, s2}\n    mov s1, a0\n    ret"), "s1, which is not in the ENTER save mask");
    expect_err(F("    enter 0, {}\n    ldp s5, a0, [a1]\n    ret"), "s5, which is not in the ENTER save mask");
    /* frame state */
    expect_err(F("    call f\n    ret"), "call: only allowed after ENTER");
    expect_err(".import h = \"m\".\"h\"\n" F("    hcall h\n    ret"), "hcall: only allowed after ENTER");
    expect_err(F("    callr a0\n    ret"), "callr: only allowed after ENTER");
    expect_err(F("    enter 0, {}\n    enter 0, {}\n    ret"), "already entered");
    expect_err(F("    beqi a0, 0, .x\n    enter 16, {}\n.x:\n    ret"), "merges here with and without ENTER");
    expect_err(F(".l:\n    enter 0, {}\n    j .l"), "merges here with and without ENTER");
    expect_err(F("    beqi a0, 0, .b\n    enter 16, {}\n    ret\n.b:\n    enter 32, {}\n    ret"),
               "same frame size and save mask");
    /* stack accesses */
    expect_err(F("    ld64 a0, [sp + 0]\n    ret"), "stack access before ENTER");
    expect_err(F("    enter 32, {}\n    ld64 a0, [sp + 32]\n    ret"), "outside the frame [0, 32)");
    expect_err(F("    enter 32, {}\n    stp [sp + 24], a0, a1\n    ret"), "outside the frame");
    expect_err(F("    enter 32, {}\n    st64 [sp - 8], a0\n    ret"), "negative sp displacement");
    expect_err(F("    enter 0, {}\n    acas.w t0, [sp], t1\n    ret"), "outside the frame [0, 0)");
    expect_err(F("    enter 16, {}\n    ldx64 a0, [sp + a1 - 8]\n    ret"), "negative sp displacement");
    /* control flow */
    expect_err(F("    add a0, a0, a1"), "fall off the end");
    expect_err(F("    beqi a0, 0, .x\n.x:\n    nop"), "fall off the end");
    expect_err(F("    ldp a0, a0, [a1]\n    ret"), "must be different");
    /* stack arguments */
    expect_err(".func g stackargs=16\n    ret\n.endfunc\n" F("    tcall g"), "tail calls cannot pass");
    expect_err(".func g stackargs=32\n    ret\n.endfunc\n" F("    enter 16, {}\n    call g\n    ret"),
               "32 bytes of stack arguments, more than this frame (16 bytes)");
    /* module-level */
    expect_err(".extensions 1\n" F("    ret"), "requires ISA extensions 0x1");
}

static void test_patched(void) {
    cvm_module m;

    /* a branch into the literal word of LI64 */
    if (!build(F("    jmp .x\n.x:\n    li64 a0, 0x123456789\n    ret"), &m)) {
        expect_ok_module(&m, "jmp baseline");
        patch_operand(&m, 0, 0, 2);
        expect_err_module(&m, "jmp: target +2 is not an instruction start", "jmp into literal");
        patch_operand(&m, 0, 0, 100);
        expect_err_module(&m, "jmp: target +100 is outside the function", "jmp outside");
        patch_operand(&m, 0, 0, -1);
        expect_err_module(&m, "jmp: target -1 is outside the function", "jmp before start");
        cvm_module_free(&m);
    }
    /* a jump-table entry into a literal word */
    if (!build(F("    jmpt a0, [.a]\n.a:\n    fli.d v0, 1.5\n    ret"), &m)) {
        expect_ok_module(&m, "jmpt baseline");
        m.code[1] += 1;   /* entry .a (+2) -> +3: the literal of FLI.D */
        expect_err_module(&m, "jmpt: target +3 is not an instruction start", "jmpt into literal");
        cvm_module_free(&m);
    }
    /* out-of-range indices */
    if (!build(".import h = \"m\".\"h\"\n.data\nd: .quad 0\n.text\n"
               F("    enter 0, {}\n    call f\n    hcall h\n    lga a0, d\n    lfn a1, f\n    tcall f"), &m)) {
        expect_ok_module(&m, "index baseline");
        patch_operand(&m, 1, 0, 1);
        expect_err_module(&m, "call: function index 1 out of range (module has 1)", "call index");
        patch_operand(&m, 1, 0, 0);
        patch_operand(&m, 2, 0, 5);
        expect_err_module(&m, "hcall: import index 5 out of range (module has 1)", "hcall index");
        patch_operand(&m, 2, 0, 0);
        patch_operand(&m, 3, 1, 1);
        expect_err_module(&m, "lga: data symbol index 1 out of range (module has 1)", "lga index");
        patch_operand(&m, 3, 1, 0);
        patch_operand(&m, 4, 1, 7);
        expect_err_module(&m, "lfn: function index 7", "lfn index");
        patch_operand(&m, 4, 1, 0);
        patch_operand(&m, 5, 0, 3);
        expect_err_module(&m, "tcall: function index 3", "tcall index");
        cvm_module_free(&m);
    }
    /* invalid words */
    if (!build(F("    nop\n    ret"), &m)) {
        m.code[0] = 0x0000007F;           /* reserved opcode */
        expect_err_module(&m, "invalid instruction word 0x0000007F", "reserved opcode");
        m.code[0] = 0x000000F3;           /* row F: implementation-private */
        expect_err_module(&m, "invalid instruction word 0x000000F3", "private opcode");
        m.code[0] = 0xF0000007;           /* RET with reserved bits set */
        expect_err_module(&m, "invalid instruction word", "reserved bits");
        m.code[0] = 0x0000003F;           /* LI64 (needs 3 words) with only 2 words left */
        expect_err_module(&m, "needs 3 words but the function ends", "truncated literal");
        cvm_module_free(&m);
    }
    /* module layout */
    if (!build(F("    ret") ".func g\n    ret\n.endfunc\n", &m)) {
        expect_ok_module(&m, "layout baseline");
        m.funcs[1].code_offset = 0;
        expect_err_module(&m, "overlaps another function", "overlap");
        m.funcs[1].code_offset = 1;
        m.funcs[1].code_words = 0;
        expect_err_module(&m, "function is empty", "empty function");
        expect_err_module(&m, "outside every function and is not a NOP", "stray word");
        cvm_module_free(&m);
    }
    if (!build(".data\na: .quad b\nb: .quad a\n" F("    ret"), &m)) {
        expect_ok_module(&m, "relocation baseline");
        m.relocs[1].site = 4;
        expect_err_module(&m, "relocations at data offsets 0 and 4 overlap", "relocation overlap");
        cvm_module_free(&m);
    }
}

/* ── Facts ───────────────────────────────────────────────────────────────── */

static void test_facts(const char *examples) {
    FILE *f = fopen(examples, "rb");
    if (!f) { FAIL("cannot open %s", examples); return; }
    static char src[1 << 20];
    size_t n = fread(src, 1, sizeof src - 1, f);
    fclose(f);
    src[n] = '\0';
    cvm_module m;
    if (build(src, &m)) return;
    cvm_facts *fa = NULL;
    int e = verify(&m, &fa);
    CHECK(e == 0 && fa, "examples do not verify:\n%s", msgs);
    if (!fa) { cvm_module_free(&m); return; }

    /* fib: blti(0) enter(1) ... ret(9) .base: ret(10) */
    const cvm_facts *fib = &fa[1];
    CHECK(fib->has_enter && fib->frame_size == 0 && fib->save_mask == 0x03, "fib: frame facts");
    CHECK(!fib->is_leaf && !fib->has_tailcall && !fib->has_unreachable, "fib: flags");
    CHECK(fib->nblocks == 3 && fib->blocks[0] == 0 && fib->blocks[1] == 1 && fib->blocks[2] == 10,
          "fib: blocks (%" PRIu32 ")", fib->nblocks);
    CHECK(!(fib->wflags[1] & CVM_WF_ENTERED) && (fib->wflags[2] & CVM_WF_ENTERED) &&
          !(fib->wflags[10] & CVM_WF_ENTERED), "fib: frame state per instruction");
    CHECK((fib->wflags[10] & CVM_WF_TARGET) && !(fib->wflags[1] & CVM_WF_TARGET), "fib: targets");
    CHECK(fib->gpr_written & (1u << 9) && fib->gpr_written & (1u << 10) && !(fib->gpr_written & (1u << 11)),
          "fib: s0, s1 written; s2 not");

    /* sum: a leaf without ENTER that never touches vectors */
    const cvm_facts *sum = &fa[2];
    CHECK(!sum->has_enter && sum->is_leaf && sum->vreg_written == 0 && sum->vreg_read == 0x0003,
          "sum: leaf facts (ret reads v0/v1 by convention)");
    /* classify: jump-table targets are blocks */
    const cvm_facts *cl = &fa[3];
    CHECK(cl->nblocks == 5, "classify: 5 blocks, got %" PRIu32, cl->nblocks);
    for (uint32_t w = 0; w < cl->code_words; w++)
        if (cl->wflags[w] & CVM_WF_INSN) CHECK(cl->wflags[w] & CVM_WF_REACHABLE, "classify: word %u unreachable", w);

    cvm_facts_free(fa, m.nfuncs);
    cvm_module_free(&m);
}

/* ── Robustness: random code never crashes the verifier ──────────────────── */

static uint64_t rng = 0x243F6A8885A308D3ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)rng; }

static void fuzz_random(void) {
    cvm_module m;
    if (build(".import h = \"m\".\"h\"\n.data\nd: .quad 0\n.text\n" F("    ret") ".func g\n    ret\n.endfunc\n", &m))
        return;
    uint32_t code[64];
    uint32_t *orig = m.code;
    size_t orig_words = m.code_words;
    m.code = code;
    m.code_words = 64;
    m.funcs[0].code_offset = 0; m.funcs[0].code_words = 40;
    m.funcs[1].code_offset = 40; m.funcs[1].code_words = 24;
    int runs = 20000;
    for (int r = 0; r < runs; r++) {
        for (int i = 0; i < 64; i++) code[i] = rnd();
        cvm_facts *fa = NULL;
        if (verify(&m, &fa) == 0) cvm_facts_free(fa, m.nfuncs);
    }
    m.code = orig;
    m.code_words = orig_words;
    cvm_module_free(&m);
}

/* Mutate valid code (bit flips, word swaps, copied words): exercises the
 * accept paths and the frame-state pass, not only early rejection. */
static void fuzz_mutate(const char *examples) {
    FILE *f = fopen(examples, "rb");
    if (!f) return;
    static char src[1 << 20];
    size_t n = fread(src, 1, sizeof src - 1, f);
    fclose(f);
    src[n] = '\0';
    cvm_module m;
    if (build(src, &m)) return;
    uint32_t *orig = malloc(m.code_words * 4);
    memcpy(orig, m.code, m.code_words * 4);
    int runs = 200000, valid = 0, rejected = 0;
    for (int r = 0; r < runs; r++) {
        memcpy(m.code, orig, m.code_words * 4);
        int edits = 1 + (int)(rnd() % 3);
        for (int e = 0; e < edits; e++) {
            uint32_t at = rnd() % (uint32_t)m.code_words;
            switch (rnd() % 3) {
            case 0: m.code[at] ^= 1u << (rnd() % 32); break;
            case 1: m.code[at] = orig[rnd() % m.code_words]; break;
            default: m.code[at] = (m.code[at] & ~0xFFu) | (orig[rnd() % m.code_words] & 0xFF); break;
            }
        }
        cvm_facts *fa = NULL;
        if (verify(&m, &fa) == 0) {
            valid++;
            /* facts must be self-consistent for accepted code */
            for (size_t fi = 0; fi < m.nfuncs; fi++) {
                const cvm_facts *x = &fa[fi];
                CHECK(x->nblocks >= 1 && x->blocks[0] == 0, "mutate: entry is not a block");
                for (uint32_t b = 0; b < x->nblocks; b++)
                    CHECK(x->wflags[x->blocks[b]] & CVM_WF_INSN, "mutate: block start is not an instruction");
            }
            cvm_facts_free(fa, m.nfuncs);
        } else {
            rejected++;
        }
    }
    printf("  fuzz: %d mutated modules: %d accepted, %d rejected\n", runs, valid, rejected);
    CHECK(valid > runs / 50 && rejected > runs / 50, "mutate: expected a mix of accepted and rejected modules");
    free(orig);
    cvm_module_free(&m);
}

int main(int argc, char **argv) {
    test_valid();
    test_invalid();
    test_patched();
    if (argc > 1) test_facts(argv[1]);
    fuzz_random();
    if (argc > 1) fuzz_mutate(argv[1]);
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("verifier OK\n");
    return 0;
}
