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
 * test_interp.c — tests for the runtime and the tier-0 interpreter.
 *
 *   test_interp [EXAMPLES.s]
 *
 * Expected values come from the ISA documents (03-instruction-set.md,
 * 02-encoding.md §5), worked out by hand, not from running the interpreter.
 */
#define _POSIX_C_SOURCE 200809L   /* pthreads, nanosleep */
#include <inttypes.h>
#include <pthread.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cvm/asm.h"
#include "cvm/runtime.h"

static int failures = 0;
#define FAIL(...) do { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

static uint64_t d2b(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }
static uint64_t s2b(float f)  { uint32_t b; memcpy(&b, &f, 4); return b; }

/* ── Environment: source -> module -> instance -> thread ─────────────────── */

typedef struct env { cvm_module m; cvm_instance *inst; cvm_thread *t; int ok; } env;

static void asm_diag(void *ctx, const char *msg) { (void)ctx; fprintf(stderr, "  %s\n", msg); }

static int env_open(env *e, const char *src, const cvm_instance_opts *opts) {
    memset(e, 0, sizeof *e);
    cvm_asm_opts ao = { "test.s", asm_diag, NULL, 0, NULL };
    if (cvm_assemble(src, strlen(src), &ao, &e->m) != 0) { FAIL("source does not assemble"); return -1; }
    char err[256];
    if (cvm_instance_new(&e->m, opts, &e->inst, err, sizeof err) != 0) {
        FAIL("instantiation: %s", err);
        cvm_module_free(&e->m);
        return -1;
    }
    e->t = cvm_thread_new(e->inst, NULL);
    e->ok = 1;
    return 0;
}

static void env_close(env *e) {
    if (!e->ok) return;
    cvm_thread_free(e->t);
    cvm_instance_free(e->inst);
    cvm_module_free(&e->m);
    e->ok = 0;
}

static uint32_t fidx(env *e, const char *name) {
    for (uint32_t i = 0; i < e->m.nfuncs; i++)
        if (e->m.funcs[i].name && strcmp(e->m.funcs[i].name, name) == 0) return i;
    FAIL("no function %s", name);
    return 0;
}

static int call3(env *e, const char *name, uint64_t a0, uint64_t a1, uint64_t a2) {
    e->t->r[0] = a0; e->t->r[1] = a1; e->t->r[2] = a2;
    return cvm_invoke(e->t, fidx(e, name));
}

/* ── 1. Instruction cases ────────────────────────────────────────────────── */

#define NOTRAP (-1)
typedef struct icase {
    const char *body;             /* instructions; "ret" is appended            */
    uint64_t a0, a1, a2;          /* inputs                                     */
    uint64_t x0, x1;              /* expected a0 (and a1 if check1)             */
    int check1;
    int trap;                     /* expected trap code, or NOTRAP              */
} icase;

#define I(body, a, b, x)          { body, a, b, 0, x, 0, 0, NOTRAP }
#define I3(body, a, b, c, x)      { body, a, b, c, x, 0, 0, NOTRAP }
#define T(body, a, b, code)       { body, a, b, 0, 0, 0, 0, code }
#define V2(body, lo, hi)          { body, 0, 0, 0, lo, hi, 1, NOTRAP }
#define BR(insn)                  "    " insn ", .t\n    li a0, 0\n    ret\n.t:\n    li a0, 1"
#define FP2(op)  "    fmvf.d v1, a0\n    fmvf.d v2, a1\n    " op "\n    fmvg.d a0, v0"
#define FP3(op)  "    fmvf.d v1, a0\n    fmvf.d v2, a1\n    fmvf.d v3, a2\n    " op "\n    fmvg.d a0, v0"
#define FS2(op)  "    fmvf.s v1, a0\n    fmvf.s v2, a1\n    " op "\n    fmvg.s a0, v0"
#define FS3(op)  "    fmvf.s v1, a0\n    fmvf.s v2, a1\n    fmvf.s v3, a2\n    " op "\n    fmvg.s a0, v0"
#define VOUT     "\n    vextract.l a0, v0, 0\n    vextract.l a1, v0, 1"
#define CANON_D  0x7FF8000000000000ull
#define CANON_S  0x7FC00000ull
#define M1       0xFFFFFFFFFFFFFFFFull
#define MIN64    0x8000000000000000ull
#define MAX64    0x7FFFFFFFFFFFFFFFull

static void run_cases(const char *prelude, const icase *c, size_t n, const char *group) {
    size_t cap = 1 << 16, len = 0;
    char *src = malloc(cap);
    len += (size_t)snprintf(src + len, cap - len, "%s", prelude);
    for (size_t i = 0; i < n; i++) {
        size_t need = strlen(c[i].body) + 64;
        if (len + need >= cap) { cap = (cap + need) * 2; src = realloc(src, cap); }
        len += (size_t)snprintf(src + len, cap - len, ".func c%zu\n%s\n    ret\n.endfunc\n", i, c[i].body);
    }
    env e;
    if (env_open(&e, src, NULL) == 0) {
        for (size_t i = 0; i < n; i++) {
            char name[32];
            snprintf(name, sizeof name, "c%zu", i);
            int rc = call3(&e, name, c[i].a0, c[i].a1, c[i].a2);
            if (c[i].trap != NOTRAP) {
                CHECK(rc == 1 && e.t->trap.code == c[i].trap, "%s case %zu (%s): expected trap %s, got %s",
                      group, i, c[i].body, cvm_trap_name(c[i].trap), rc ? cvm_trap_name(e.t->trap.code) : "no trap");
            } else if (rc) {
                FAIL("%s case %zu (%s): unexpected trap %s", group, i, c[i].body, cvm_trap_name(e.t->trap.code));
            } else {
                CHECK(e.t->r[0] == c[i].x0, "%s case %zu (%s): a0 = 0x%016" PRIX64 ", expected 0x%016" PRIX64,
                      group, i, c[i].body, e.t->r[0], c[i].x0);
                if (c[i].check1)
                    CHECK(e.t->r[1] == c[i].x1, "%s case %zu (%s): a1 = 0x%016" PRIX64 ", expected 0x%016" PRIX64,
                          group, i, c[i].body, e.t->r[1], c[i].x1);
            }
        }
        env_close(&e);
    }
    printf("  %s: %zu cases\n", group, n);
    free(src);
}

static void test_integer(void) {
    const icase c[] = {
        /* §2 64-bit ALU */
        I("    add a0, a0, a1", M1, 1, 0),
        I("    sub a0, a0, a1", 0, 1, M1),
        I("    mul a0, a0, a1", 0x100000000ull, 0x100000001ull, 0x100000000ull),
        I("    mulh a0, a0, a1", MIN64, 2, M1),
        I("    mulh a0, a0, a1", M1, M1, 0),
        I("    mulhu a0, a0, a1", MIN64, 4, 2),
        I("    div a0, a0, a1", 7, (uint64_t)-2, (uint64_t)-3),
        I("    div a0, a0, a1", MIN64, M1, MIN64),
        T("    div a0, a0, a1", 1, 0, CVM_TRAP_DIV_ZERO),
        I("    divu a0, a0, a1", M1, 2, MAX64),
        T("    divu a0, a0, a1", 1, 0, CVM_TRAP_DIV_ZERO),
        I("    rem a0, a0, a1", (uint64_t)-7, 2, M1),
        I("    rem a0, a0, a1", MIN64, M1, 0),
        T("    rem a0, a0, a1", 5, 0, CVM_TRAP_DIV_ZERO),
        I("    remu a0, a0, a1", M1, 10, 5),
        T("    remu a0, a0, a1", 5, 0, CVM_TRAP_DIV_ZERO),
        I("    and a0, a0, a1", 0xF0F0, 0xFF00, 0xF000),
        I("    or a0, a0, a1", 0xF0F0, 0xFF00, 0xFFF0),
        I("    xor a0, a0, a1", 0xF0F0, 0xFF00, 0x0FF0),
        I("    shl a0, a0, a1", 1, 65, 2),                 /* count & 63 */
        I("    shr a0, a0, a1", MIN64, 63, 1),
        I("    sar a0, a0, a1", (uint64_t)-8, 1, (uint64_t)-4),
        I("    ror a0, a0, a1", 1, 1, MIN64),
        I("    ror a0, a0, a1", 0x1234, 64, 0x1234),
        /* §3 32-bit ALU */
        I("    addw a0, a0, a1", 0xFFFFFFFF, 1, 0),
        I("    addw a0, a0, a1", 0x123456789ull, 0, 0x23456789),
        I("    subw a0, a0, a1", 0, 1, 0xFFFFFFFF),
        I("    mulw a0, a0, a1", 0x10000, 0x10000, 0),
        I("    mulhw a0, a0, a1", 0xFFFFFFFE, 3, 0xFFFFFFFF),
        I("    mulhuw a0, a0, a1", 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFE),
        I("    divw a0, a0, a1", 0x80000000, 0xFFFFFFFF, 0x80000000),
        I("    divw a0, a0, a1", (uint64_t)-7, 2, 0xFFFFFFFD),
        T("    divw a0, a0, a1", 7, 0x100000000ull, CVM_TRAP_DIV_ZERO),   /* low 32 bits are 0 */
        I("    divuw a0, a0, a1", 0xFFFFFFFF, 2, 0x7FFFFFFF),
        I("    remw a0, a0, a1", 0x80000000, 0xFFFFFFFF, 0),
        I("    remuw a0, a0, a1", 0xFFFFFFFF, 10, 5),
        I("    shlw a0, a0, a1", 1, 33, 2),
        I("    shrw a0, a0, a1", 0x80000000, 31, 1),
        I("    sarw a0, a0, a1", 0x80000000, 4, 0xF8000000),
        I("    rorw a0, a0, a1", 1, 1, 0x80000000),
        I("    andw a0, a0, a1", M1, M1, 0xFFFFFFFF),
        /* §4 immediates */
        I("    addi a0, a0, -1", 0, 0, M1),
        I("    addiw a0, a0, 1", 0xFFFFFFFF, 0, 0),
        I("    muli a0, a0, -3", 5, 0, (uint64_t)-15),
        I("    andi a0, a0, -16", 0x1234, 0, 0x1230),
        I("    ori a0, a0, 0x100", 1, 0, 0x101),
        I("    xori a0, a0, -1", 0, 0, M1),
        I("    shli a0, a0, 63", 1, 0, MIN64),
        I("    shri a0, a0, 60", M1, 0, 15),
        I("    sari a0, a0, 60", MIN64, 0, (uint64_t)-8),
        I("    rori a0, a0, 4", 0x1, 0, 0x1000000000000000ull),
        I("    shliw a0, a0, 31", 3, 0, 0x80000000),
        I("    shriw a0, a0, 4", 0xFFFFFFFF00000010ull, 0, 1),
        I("    sariw a0, a0, 4", 0x80000000, 0, 0xF8000000),
        I("    li a0, -5", 0, 0, (uint64_t)-5),
        I("    li a0, 0x7FFFFFFF", 0, 0, 0x7FFFFFFF),
        I("    li a0, 0xFFFFFFFF80000000", 0, 0, 0xFFFFFFFF80000000ull),
        I("    li a0, 0x123456789ABCDEF0", 0, 0, 0x123456789ABCDEF0ull),
        /* §5 compare, select, bits */
        I("    mov a0, a1", 1, 2, 2),
        I("    neg a0, a0", 1, 0, M1),
        I("    not a0, a0", 0, 0, M1),
        I("    seq a0, a0, a1", 3, 3, 1),
        I("    sne a0, a0, a1", 3, 3, 0),
        I("    slt a0, a0, a1", M1, 0, 1),
        I("    sltu a0, a0, a1", M1, 0, 0),
        I("    sle a0, a0, a1", 5, 5, 1),
        I("    sleu a0, a0, a1", 6, 5, 0),
        I("    sgt a0, a0, a1", 6, 5, 1),
        I3("    csel a0, a0, a1, a2", 0, 7, 9, 9),
        I3("    csel a0, a0, a1, a2", 2, 7, 9, 7),
        I("    min a0, a0, a1", M1, 1, M1),
        I("    max a0, a0, a1", M1, 1, 1),
        I("    minu a0, a0, a1", M1, 1, 1),
        I("    maxu a0, a0, a1", M1, 1, M1),
        I("    sext8 a0, a0", 0x180, 0, 0xFFFFFFFFFFFFFF80ull),
        I("    sext16 a0, a0", 0x8000, 0, 0xFFFFFFFFFFFF8000ull),
        I("    sext32 a0, a0", 0x80000000, 0, 0xFFFFFFFF80000000ull),
        I("    zext8 a0, a0", M1, 0, 0xFF),
        I("    zext16 a0, a0", 0x12345, 0, 0x2345),
        I("    zext32 a0, a0", M1, 0, 0xFFFFFFFF),
        I("    clz a0, a0", 0, 0, 64),
        I("    clz a0, a0", 1, 0, 63),
        I("    ctz a0, a0", 0, 0, 64),
        I("    ctz a0, a0", 0x80, 0, 7),
        I("    popcnt a0, a0", M1, 0, 64),
        I("    bswap a0, a0", 0x0102030405060708ull, 0, 0x0807060504030201ull),
        I("    clzw a0, a0", 0xFFFFFFFF00000000ull, 0, 32),
        I("    clzw a0, a0", 1, 0, 31),
        I("    ctzw a0, a0", 0x100000000ull, 0, 32),
        I("    popcntw a0, a0", 0xFFFFFFFF0000000Full, 0, 4),
        I("    bswapw a0, a0", 0xAABBCCDD11223344ull, 0, 0x44332211),
        I("    bswaph a0, a0", 0xAABB1234, 0, 0x3412),
        I("    brev a0, a0", 1, 0, MIN64),
        I("    brev a0, a0", 0x0F, 0, 0xF000000000000000ull),
        /* §5.1 row E */
        I("    seqi a0, a0, -1", M1, 0, 1),
        I("    snei a0, a0, 5", 5, 0, 0),
        I("    slti a0, a0, -1", (uint64_t)-2, 0, 1),
        I("    sltui a0, a0, -1", 5, 0, 1),            /* imm is sign-extended, compared unsigned */
        I("    sgti a0, a0, 5", 6, 0, 1),
        I("    sgtui a0, a0, 5", M1, 0, 1),
        I("    andn a0, a0, a1", 0xFF, 0x0F, 0xF0),
        I3("    madd a0, a0, a1, a2", 3, 4, 5, 17),
        I3("    msub a0, a0, a1, a2", 3, 4, 5, (uint64_t)-7),
        I("    addt a0, a0, a1", 1, 2, 3),
        T("    addt a0, a0, a1", MAX64, 1, CVM_TRAP_OVERFLOW),
        T("    subt a0, a0, a1", MIN64, 1, CVM_TRAP_OVERFLOW),
        I("    subt a0, a0, a1", 1, 2, M1),
        T("    mult a0, a0, a1", 1ull << 62, 2, CVM_TRAP_OVERFLOW),
        T("    mult a0, a0, a1", M1, MIN64, CVM_TRAP_OVERFLOW),
        I("    mult a0, a0, a1", M1, MAX64, MIN64 + 1),
        I("    chk a0, a1", 9, 10, 9),
        I("    chk a0, a1", 0, M1, 0),
        T("    chk a0, a1", 10, 10, CVM_TRAP_BOUNDS),
        T("    chk a0, a1", M1, 10, CVM_TRAP_BOUNDS),               /* negative = huge unsigned */
        T("    chk a0, a1", 0, 0, CVM_TRAP_BOUNDS),
        /* §6 branches */
        I(BR("beq a0, a1"), 4, 4, 1),
        I(BR("bne a0, a1"), 4, 4, 0),
        I(BR("blt a0, a1"), M1, 0, 1),
        I(BR("bge a0, a1"), M1, 0, 0),
        I(BR("bltu a0, a1"), M1, 0, 0),
        I(BR("bgeu a0, a1"), M1, 0, 1),
        I(BR("bgt a0, a1"), 1, 0, 1),
        I(BR("ble a0, a1"), 1, 0, 0),
        I(BR("beqi a0, -1"), M1, 0, 1),
        I(BR("bnei a0, 0"), 0, 0, 0),
        I(BR("blti a0, -3"), (uint64_t)-4, 0, 1),
        I(BR("blei a0, -3"), (uint64_t)-3, 0, 1),
        I(BR("bgti a0, 127"), 127, 0, 0),
        I(BR("bgei a0, -128"), (uint64_t)-128, 0, 1),
        I(BR("bltui a0, 200"), 199, 0, 1),
        I(BR("bltui a0, 200"), M1, 0, 0),             /* imm8 zero-extended, compare unsigned */
        I(BR("bgeui a0, 255"), 255, 0, 1),
        I(BR("bbs a0, 63"), MIN64, 0, 1),
        I(BR("bbc a0, 0"), 2, 0, 1),
        I(BR("bz a0"), 0, 0, 1),
    };
    run_cases("", c, sizeof c / sizeof c[0], "integer");
}

static void test_memory(void) {
    static const char *prelude =
        ".data\nbuf: .zero 64\nptr: .quad buf + 8\nfp: .fnref seven\n.text\n"
        ".func seven\n    li a0, 7\n    ret\n.endfunc\n";
    const icase c[] = {
        I("    lga t0, buf\n    st64 [t0 + 8], a0\n    ld8s a0, [t0 + 8]", 0x80, 0, 0xFFFFFFFFFFFFFF80ull),
        I("    lga t0, buf\n    st64 [t0 + 8], a0\n    ld8u a0, [t0 + 8]", 0x180, 0, 0x80),
        I("    lga t0, buf\n    st64 [t0], a0\n    ld16u a0, [t0 + 1]", 0x332211, 0, 0x3322),   /* unaligned */
        I("    lga t0, buf\n    st64 [t0], a0\n    ld16s a0, [t0]", 0x8001, 0, 0xFFFFFFFFFFFF8001ull),
        I("    lga t0, buf\n    st32 [t0], a0\n    ld32s a0, [t0]", 0x80000000, 0, 0xFFFFFFFF80000000ull),
        I("    lga t0, buf\n    st32 [t0], a0\n    ld32u a0, [t0]", M1, 0, 0xFFFFFFFF),
        I("    lga t0, buf\n    st64 [t0], a1\n    st8 [t0 + 7], a0\n    ld64 a0, [t0]", 0x1AB, 0, 0xAB00000000000000ull),
        I("    lga t0, buf\n    st64 [t0], a1\n    st16 [t0 + 2], a0\n    ld64 a0, [t0]", 0xABCD, 0, 0xABCD0000ull),
        I("    lga t0, buf\n    stp [t0 + 16], a0, a1\n    ldp a1, a0, [t0 + 16]\n    sub a0, a0, a1", 10, 3, (uint64_t)-7),
        I("    lga t0, buf\n    li t1, 3\n    stx64 [t0 + t1<<3 + 8], a0\n    ld64 a0, [t0 + 32]", 77, 0, 77),
        I("    lga t0, buf\n    li t1, 5\n    st64 [t0], a1\n    stx8 [t0 + t1 - 4], a0\n    ld64 a0, [t0]", 0xEE, 0, 0xEE00),
        I("    lga t0, buf\n    st64 [t0 + 40], a0\n    li t1, 10\n    ldx32s a0, [t0 + t1<<2]", 0xFFFFFFFE, 0, (uint64_t)-2),
        I("    lga t0, buf\n    st64 [t0 + 40], a0\n    li t1, 21\n    ldx16u a0, [t0 + t1<<1 + 2]", 0x0000BEEF00000000ull, 0, 0xBEEF),
        I("    leax a0, [a0 + a1<<2 - 4]", 100, 3, 108),
        I("    leax a0, [a0 + a1]", 1, M1, 0),
        /* MCOPY is memmove: overlapping copies keep the source contents */
        I("    lga t0, buf\n    st64 [t0], a0\n    addi t1, t0, 1\n    li t2, 8\n    mcopy t1, t0, t2\n    ld64 a0, [t0 + 1]",
          0x1122334455667788ull, 0, 0x1122334455667788ull),
        I("    lga t0, buf\n    st64 [t0 + 1], a0\n    addi t1, t0, 1\n    li t2, 8\n    mcopy t0, t1, t2\n    ld64 a0, [t0]",
          0x1122334455667788ull, 0, 0x1122334455667788ull),
        I("    lga t0, buf\n    li t1, 0x1AB\n    li t2, 8\n    mfill t0, t1, t2\n    ld64 a0, [t0]", 0, 0, 0xABABABABABABABABull),
        I("    lga t0, buf\n    li t2, 0\n    mfill t0, t1, t2\n    li a0, 1", 0, 0, 1),       /* length 0 */
        /* relocations: .quad buf + 8 and .fnref seven */
        I("    lga t0, ptr\n    ld64 a0, [t0]\n    lga t1, buf\n    sub a0, a0, t1", 0, 0, 8),
        I("    enter 0, {}\n    lga t0, fp\n    ld64 t0, [t0]\n    callr t0", 0, 0, 7),
        I("    enter 0, {}\n    lfn t0, seven\n    callr t0", 0, 0, 7),
        T("    enter 0, {}\n    li t0, 0\n    callr t0", 0, 0, CVM_TRAP_BAD_FNREF),
        T("    enter 0, {}\n    lfn t0, seven\n    addi t0, t0, 1\n    callr t0", 0, 0, CVM_TRAP_BAD_FNREF),
        T("    lga t0, buf\n    tcallr t0", 0, 0, CVM_TRAP_BAD_FNREF),
        /* atomics */
        I("    lga t0, buf\n    st64 [t0], a1\n    ald.l a0, [t0]", 0, 99, 99),
        I("    lga t0, buf\n    ast.w [t0], a0\n    ld32u a0, [t0]", 0x1FFFFFFFF, 0, 0xFFFFFFFF),
        I("    lga t0, buf\n    li t1, 0xFF\n    st8 [t0], t1\n    li t1, 1\n    aadd.b a0, [t0], t1\n    ld8u t2, [t0]\n    shli t2, t2, 8\n    or a0, a0, t2",
          0, 0, 0xFF),                                   /* old = 0xFF, new = 0x00 (wraps) */
        I("    lga t0, buf\n    li t1, 5\n    st64 [t0], t1\n    li a0, 5\n    li t2, 9\n    acas.l a0, [t0], t2\n    ld64 a1, [t0]\n    add a0, a0, a1",
          0, 0, 14),                                     /* success: old 5, new 9 */
        I("    lga t0, buf\n    li t1, 5\n    st64 [t0], t1\n    li a0, 4\n    li t2, 9\n    acas.l a0, [t0], t2\n    ld64 a1, [t0]\n    add a0, a0, a1",
          0, 0, 10),                                     /* failure: old 5, unchanged */
        I("    lga t0, buf\n    li t1, 0xF0\n    st64 [t0], t1\n    li t1, 0x3C\n    aand.l a0, [t0], t1\n    ld64 a1, [t0]\n    add a0, a0, a1",
          0, 0, 0xF0 + 0x30),
        I("    lga t0, buf\n    li t1, 1\n    st64 [t0], t1\n    li t1, 6\n    aor.l a0, [t0], t1\n    ld64 a1, [t0]\n    add a0, a0, a1",
          0, 0, 1 + 7),
        I("    lga t0, buf\n    li t1, 5\n    st64 [t0], t1\n    li t1, 3\n    axor.l a0, [t0], t1\n    ld64 a1, [t0]\n    add a0, a0, a1",
          0, 0, 5 + 6),
        I("    lga t0, buf\n    li t1, 5\n    st64 [t0], t1\n    li t1, 3\n    axchg.l a0, [t0], t1\n    ld64 a1, [t0]\n    shli a0, a0, 8\n    add a0, a0, a1",
          0, 0, 0x503),
        T("    lga t0, buf\n    addi t0, t0, 2\n    ald.w a0, [t0]", 0, 0, CVM_TRAP_MISALIGNED_ATOMIC),
        T("    lga t0, buf\n    addi t0, t0, 1\n    li t1, 1\n    aadd.h a0, [t0], t1", 0, 0, CVM_TRAP_MISALIGNED_ATOMIC),
        I("    lga t0, buf\n    addi t0, t0, 1\n    ald.b a0, [t0]\n    li a0, 3", 0, 0, 3),   /* bytes are always aligned */
        I("    fence.acq\n    fence.rlx\n    li a0, 1", 0, 0, 1),
        I("    lga t0, buf\n    li t1, 1\n    st32 [t0], t1\n    li t2, 1000\n    wait a0, [t0], a1, t2", 0, 2, 1),   /* mismatch */
        I("    lga t0, buf\n    li t1, 2\n    st32 [t0], t1\n    li t2, 1000000\n    wait a0, [t0], a1, t2", 0, 2, 2),   /* 1 ms timeout */
        I("    lga t0, buf\n    li t1, 10\n    notify a0, [t0], t1", 0, 0, 0),
        T("    lga t0, buf\n    addi t0, t0, 2\n    li t2, 0\n    wait a0, [t0], a1, t2", 0, 0, CVM_TRAP_MISALIGNED_ATOMIC),
        I("    prefetch.w [a0 + 4096]\n    li a0, 5", 0, 0, 5),   /* hint only, even on address 0 */
    };
    run_cases(prelude, c, sizeof c / sizeof c[0], "memory");
}

static void test_fp(void) {
    const icase c[] = {
        I(FP2("fadd.d v0, v1, v2"), d2b(1.5), d2b(2.25), d2b(3.75)),
        I(FP2("fsub.d v0, v1, v2"), d2b(1.5), d2b(2.25), d2b(-0.75)),
        I(FP2("fmul.d v0, v1, v2"), d2b(1.5), d2b(-2), d2b(-3)),
        I(FP2("fdiv.d v0, v1, v2"), d2b(1), d2b(0), 0x7FF0000000000000ull),
        I(FP2("fdiv.d v0, v1, v2"), d2b(0), d2b(0), CANON_D),
        I(FP2("fadd.d v0, v1, v2"), 0x7FF0000000000001ull, d2b(1), CANON_D),   /* NaN payloads are canonicalized */
        I(FP2("fsqrt.d v0, v1"), d2b(2), 0, 0x3FF6A09E667F3BCDull),
        I(FP2("fsqrt.d v0, v1"), d2b(-1), 0, CANON_D),
        I(FP2("fmin.d v0, v1, v2"), d2b(-0.0), d2b(0.0), MIN64),
        I(FP2("fmin.d v0, v1, v2"), d2b(0.0), d2b(-0.0), MIN64),
        I(FP2("fmax.d v0, v1, v2"), d2b(-0.0), d2b(0.0), 0),
        I(FP2("fmin.d v0, v1, v2"), 0x7FF0000000000001ull, d2b(1), CANON_D),
        I(FP2("fmax.d v0, v1, v2"), d2b(1), 0xFFF8000000000000ull, CANON_D),
        I(FP2("fmin.d v0, v1, v2"), d2b(-3), d2b(2), d2b(-3)),
        I3(FP3("fmadd.d v0, v1, v2, v3"), d2b(0.1), d2b(10), d2b(-1), 0x3C90000000000000ull),  /* fused: 2^-54, not 0 */
        I(FP2("fneg.d v0, v1"), 0x7FF0000000000001ull, 0, 0xFFF0000000000001ull),           /* bit op: payload kept */
        I(FP2("fabs.d v0, v1"), d2b(-2.5), 0, d2b(2.5)),
        I(FP2("fmov.d v0, v1"), 0x7FF4000000000000ull, 0, 0x7FF4000000000000ull),
        I(FP2("fsgnj.d v0, v1, v2"), d2b(3), d2b(-0.0), d2b(-3)),
        I(FP2("fround.d.near v0, v1"), d2b(2.5), 0, d2b(2)),
        I(FP2("fround.d.near v0, v1"), d2b(3.5), 0, d2b(4)),
        I(FP2("fround.d.floor v0, v1"), d2b(-1.5), 0, d2b(-2)),
        I(FP2("fround.d.ceil v0, v1"), d2b(-1.5), 0, d2b(-1)),
        I(FP2("fround.d.trunc v0, v1"), d2b(-1.7), 0, d2b(-1)),
        I("    fmvf.d v1, a0\n    fmvf.d v2, a1\n    feq.d a0, v1, v2", CANON_D, CANON_D, 0),
        I("    fmvf.d v1, a0\n    fmvf.d v2, a1\n    feq.d a0, v1, v2", d2b(0.0), d2b(-0.0), 1),
        I("    fmvf.d v1, a0\n    fmvf.d v2, a1\n    flt.d a0, v1, v2", d2b(1), d2b(2), 1),
        I("    fmvf.d v1, a0\n    fmvf.d v2, a1\n    fle.d a0, v1, v2", d2b(2), CANON_D, 0),
        /* conversions (saturating in the interpreter, also for the plain forms) */
        I("    fmvf.d v1, a0\n    cvt.l.d a0, v1", d2b(-2.9), 0, (uint64_t)-2),
        I("    fmvf.d v1, a0\n    cvts.l.d a0, v1", d2b(1e300), 0, MAX64),
        I("    fmvf.d v1, a0\n    cvts.l.d a0, v1", d2b(-1e300), 0, MIN64),
        I("    fmvf.d v1, a0\n    cvts.l.d a0, v1", CANON_D, 0, 0),
        I("    fmvf.d v1, a0\n    cvts.lu.d a0, v1", d2b(-5), 0, 0),
        I("    fmvf.d v1, a0\n    cvts.lu.d a0, v1", d2b(18446744073709551616.0), 0, M1),
        I("    fmvf.d v1, a0\n    cvt.w.d a0, v1", d2b(-1), 0, 0xFFFFFFFF),        /* zero-extended */
        I("    fmvf.d v1, a0\n    cvts.w.d a0, v1", d2b(3e9), 0, 0x7FFFFFFF),
        I("    fmvf.d v1, a0\n    cvt.wu.d a0, v1", d2b(4294967295.0), 0, 0xFFFFFFFF),
        I("    fmvf.s v1, a0\n    cvt.l.s a0, v1", s2b(-3.5f), 0, (uint64_t)-3),
        I("    fmvf.s v1, a0\n    cvts.wu.s a0, v1", s2b(-1.0f), 0, 0),
        I("    cvt.d.l v0, a0\n    fmvg.d a0, v0", (uint64_t)-3, 0, d2b(-3)),
        I("    cvt.d.lu v0, a0\n    fmvg.d a0, v0", M1, 0, 0x43F0000000000000ull),
        I("    cvt.d.w v0, a0\n    fmvg.d a0, v0", 0x1FFFFFFFFull, 0, d2b(-1)),          /* low 32 bits, signed */
        I("    cvt.d.wu v0, a0\n    fmvg.d a0, v0", 0xFFFFFFFF, 0, d2b(4294967295.0)),
        I("    cvt.s.l v0, a0\n    fmvg.s a0, v0", (uint64_t)-2, 0, s2b(-2.0f)),
        I("    cvt.s.wu v0, a0\n    fmvg.s a0, v0", 0xFFFFFFFF, 0, s2b(4294967296.0f)),
        I("    fmvf.d v1, a0\n    cvt.s.d v0, v1\n    fmvg.s a0, v0", d2b(0.1), 0, 0x3DCCCCCD),
        I("    fmvf.s v1, a0\n    cvt.d.s v0, v1\n    fmvg.d a0, v0", 0x3DCCCCCD, 0, 0x3FB99999A0000000ull),
        /* raw moves, literals, scalar writes zero the upper bits */
        I("    fmvf.d v1, a0\n    fmvg.s a0, v1", 0xFFFFFFFF12345678ull, 0, 0x12345678),
        I("    fmvf.s v1, a0\n    fmvg.d a0, v1", 0xFFFFFFFF12345678ull, 0, 0x12345678),
        I("    vli v0, 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\n    fmvf.d v1, a0\n    fadd.d v0, v1, v1\n    vextract.l a0, v0, 1",
          d2b(1), 0, 0),
        I("    fli.d v0, 2.5\n    fmvg.d a0, v0", 0, 0, d2b(2.5)),
        I("    fli.s v0, -0.1\n    fmvg.s a0, v0", 0, 0, s2b(-0.1f)),
        I("    fli.d v0, 0x7FF8000000000001\n    fmvg.d a0, v0", 0, 0, 0x7FF8000000000001ull),
        /* f32 */
        I(FS2("fadd.s v0, v1, v2"), s2b(1.5f), s2b(2.25f), 0x40700000),
        I(FS2("fdiv.s v0, v1, v2"), s2b(0), s2b(0), CANON_S),
        I(FS2("fmin.s v0, v1, v2"), s2b(-0.0f), s2b(0.0f), 0x80000000),
        I(FS2("fsqrt.s v0, v1"), s2b(9), 0, s2b(3)),
        I3(FS3("fmadd.s v0, v1, v2, v3"), s2b(0.1f), s2b(10), s2b(-1), 0x32800000),   /* fused: 2^-26 */
        I(FS2("fneg.s v0, v1"), s2b(1), 0, s2b(-1)),
        I(FS2("fround.s.floor v0, v1"), s2b(-0.5f), 0, s2b(-1)),
        /* FP memory */
        I("    lga t0, buf\n    fmvf.d v1, a0\n    fst.d [t0], v1\n    fld.s v2, [t0 + 4]\n    fmvg.s a0, v2", 0x1122334455667788ull, 0, 0x11223344),
        I("    lga t0, buf\n    fmvf.s v1, a0\n    fst.s [t0 + 4], v1\n    li t1, 1\n    fldx.d v2, [t0 + t1<<2 - 4]\n    fmvg.d a0, v2\n    shri a0, a0, 32",
          0xABCD, 0, 0xABCD),
    };
    run_cases(".data\nbuf: .zero 32\n.text\n", c, sizeof c / sizeof c[0], "floating point");
}

static void test_vector(void) {
    const icase c[] = {
        V2("    vli v1, 0x0102030405060708090A0B0C0D0E0FFF\n    vli v2, 0x01010101010101010101010101010101\n    vadd.b v0, v1, v2" VOUT,
           0x0A0B0C0D0E0F1000ull, 0x0203040506070809ull),
        V2("    vxor v1, v1, v1\n    vli v2, 0x00010001000100010001000100010001\n    vsub.h v0, v1, v2" VOUT, M1, M1),
        V2("    vli v1, 0x00000005000000040000000300000002\n    vli v2, 0x00000002000000020000000200000002\n    vmul.w v0, v1, v2" VOUT,
           0x0000000600000004ull, 0x0000000A00000008ull),
        V2("    vli v1, 0xF0F0F0F0F0F0F0F0F0F0F0F0F0F0F0F0\n    vli v2, 0xFF00FF00FF00FF00FF00FF00FF00FF00\n    vand v0, v1, v2" VOUT,
           0xF000F000F000F000ull, 0xF000F000F000F000ull),
        V2("    vli v1, 0xF0F0F0F0F0F0F0F0F0F0F0F0F0F0F0F0\n    vli v2, 0xFF00FF00FF00FF00FF00FF00FF00FF00\n    vandn v0, v1, v2" VOUT,
           0x00F000F000F000F0ull, 0x00F000F000F000F0ull),
        V2("    vli v1, 0x80\n    vli v2, 0x01\n    vmin.b v0, v1, v2" VOUT, 0x80, 0),
        V2("    vli v1, 0x80\n    vli v2, 0x01\n    vminu.b v0, v1, v2" VOUT, 0x01, 0),
        V2("    vli v1, 0x80\n    vli v2, 0x01\n    vmaxu.b v0, v1, v2" VOUT, 0x80, 0),
        V2("    vli v1, 0x00000004000000030000000200000001\n    vli v2, 0x00000000000000030000000000000001\n    vcmpeq.w v0, v1, v2" VOUT,
           0x00000000FFFFFFFFull, 0x00000000FFFFFFFFull),
        V2("    vli v1, 0x0000000000000005FFFFFFFFFFFFFFFF\n    vli v2, 0x00000000000000050000000000000000\n    vcmplt.l v0, v1, v2" VOUT, M1, 0),
        V2("    vli v1, 0x00FF\n    vli v2, 0x0101\n    vcmpltu.b v0, v1, v2" VOUT, 0xFF00, 0),
        V2("    vli v1, 0x1234\n    vshli.h v0, v1, 4" VOUT, 0x2340, 0),
        V2("    vli v1, 0x80000000\n    vshri.w v0, v1, 4" VOUT, 0x08000000, 0),
        V2("    vli v1, 0x80000000\n    vsari.w v0, v1, 4" VOUT, 0xF8000000, 0),
        V2("    vli v1, 0x80000000000000000000000000000001\n    vsari.l v0, v1, 63" VOUT, 0, M1),
        V2("    li t0, 0x1AB\n    vsplat.b v0, t0" VOUT, 0xABABABABABABABABull, 0xABABABABABABABABull),
        V2("    li t0, 0x4000000000000000\n    vsplat.d v0, t0" VOUT, 0x4000000000000000ull, 0x4000000000000000ull),
        V2("    vxor v0, v0, v0\n    li t0, 0x51234\n    vinsert.h v0, t0, 7" VOUT, 0, 0x1234000000000000ull),
        I("    vli v1, 0xAB000000000000000000000000000000\n    vextract.b a0, v1, 15", 0, 0, 0xAB),
        I("    vli v1, 0x00000000FFFFFFFE0000000000000000\n    vextract.w a0, v1, 2", 0, 0, 0xFFFFFFFE),   /* zero-extended */
        V2("    vli v1, 0x0F0E0D0C0B0A09080706050403020100\n    vli v2, 0x000102030405060708090A0B0C0D0E80\n    vperm v0, v1, v2" VOUT,
           0x08090A0B0C0D0E00ull, 0x0001020304050607ull),
        V2("    vli v1, 0xAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n    vli v2, 0x55555555555555555555555555555555\n"
           "    vli v3, 0xFF00FF00FF00FF00FF00FF00FF00FF00\n    vsel v0, v1, v2, v3" VOUT,
           0xAA55AA55AA55AA55ull, 0xAA55AA55AA55AA55ull),
        V2("    vli v1, 0x1\n    vneg.w v0, v1" VOUT, 0xFFFFFFFF, 0),
        V2("    vli v1, 0xFF80\n    vabs.b v0, v1" VOUT, 0x0180, 0),
        V2("    vli v1, 0x3FF8000000000000\n    vneg.d v0, v1" VOUT, 0xBFF8000000000000ull, 0x8000000000000000ull),
        I("    vli v1, 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\n    vreduce.add.b a0, v1", 0, 0, 0xF0),
        I("    vli v1, 0x0000000000000007FFFFFFFD00000005\n    vreduce.min.w a0, v1", 0, 0, 0xFFFFFFFD),
        I("    vli v1, 0x0000000000000007FFFFFFFD00000005\n    vreduce.minu.w a0, v1", 0, 0, 0),
        I("    vli v1, 0x0000000000000007FFFFFFFD00000005\n    vreduce.max.w a0, v1", 0, 0, 7),
        I("    vli v1, 0x40020000000000003FF8000000000000\n    vreduce.add.d v0, v1\n    fmvg.d a0, v0", 0, 0, d2b(3.75)),
        I("    vli v1, 0x80000000000000000000000000000080\n    vmovmsk.b a0, v1", 0, 0, 0x8001),
        I("    vli v1, 0xBFF00000000000003FF0000000000000\n    vmovmsk.d a0, v1", 0, 0, 2),
        V2("    vli v1, 0xFFFFFFFC00000003FFFFFFFE00000001\n    vcvt.itof.w v0, v1" VOUT,
           0xC00000003F800000ull, 0xC080000040400000ull),
        V2("    vli v1, 0x7FC000004F32D05EC02000003FC00000\n    vcvt.ftoi.s v0, v1" VOUT,
           0xFFFFFFFE00000001ull, 0x000000007FFFFFFFull),
        V2("    vli v1, 0x0F0E0D0C0B0A09080706050403020100\n    vli v2, 0x1F1E1D1C1B1A19181716151413121110\n    vzip.lo.b v0, v1, v2" VOUT,
           0x1303120211011000ull, 0x1707160615051404ull),
        V2("    vli v1, 0x0F0E0D0C0B0A09080706050403020100\n    vli v2, 0x1F1E1D1C1B1A19181716151413121110\n    vzip.hi.b v0, v1, v2" VOUT,
           0x1B0B1A0A19091808ull, 0x1F0F1E0E1D0D1C0Cull),
        V2("    vli v1, 0x00070006000500040003000200010000\n    vli v2, 0x000F000E000D000C000B000A00090008\n    vunzip.odd.h v0, v1, v2" VOUT,
           0x0007000500030001ull, 0x000F000D000B0009ull),
        V2("    vli v1, 0x00070006000500040003000200010000\n    vli v2, 0x000F000E000D000C000B000A00090008\n    vunzip.even.h v0, v1, v2" VOUT,
           0x0006000400020000ull, 0x000E000C000A0008ull),
        V2("    vli v1, 0x40000000000000003FF8000000000000\n    vli v2, 0x40080000000000004000000000000000\n"
           "    vli v3, 0x3FF00000000000003FE0000000000000\n    vfma.d v0, v1, v2, v3" VOUT, 0x400C000000000000ull, 0x401C000000000000ull),
        V2("    vli v1, 0xBFF00000000000004010000000000000\n    vsqrt.d v0, v1" VOUT, 0x4000000000000000ull, CANON_D),
        V2("    vli v1, 0x7FC00000000000003F80000040000000\n    vli v2, 0x3F800000000000004000000000000000\n    vmin.s v0, v1, v2" VOUT,
           0x3F80000000000000ull, 0x7FC0000000000000ull),
        V2("    vli v1, 0x00000000000000008000000000000000\n    vxor v2, v2, v2\n    vmax.d v0, v1, v2" VOUT, 0, 0),
        V2("    vli v1, 0x7FF8000000000000\n    vcmplt.d v0, v1, v1" VOUT, 0, 0),
        V2("    vli v1, 0x40400000\n    vli v2, 0x40000000\n    vdiv.s v0, v1, v2" VOUT, CANON_S << 32 | 0x3FC00000, CANON_S << 32 | CANON_S),
        V2("    vli v1, 0x0123456789ABCDEF0011223344556677\n    vmov v0, v1" VOUT, 0x0011223344556677ull, 0x0123456789ABCDEFull),
    };
    run_cases("", c, sizeof c / sizeof c[0], "vector");
}

/* ── 2. Calls, frames, traps ─────────────────────────────────────────────── */

static int host_add(cvm_thread *t, void *ctx) { (void)ctx; t->r[0] = t->r[0] + t->r[1]; t->r[6] = 0xDEAD; return 0; }
static int host_fail(cvm_thread *t, void *ctx) { (void)ctx; (void)t; return 42; }
static int host_sum_vec(cvm_thread *t, void *ctx) { (void)ctx; t->v[0].d[0] = t->v[0].d[0] + t->v[1].d[0]; return 0; }

/* Calls back into the VM: f(a0) = callback(a0) + 1, reporting nested traps in a1. */
typedef struct reenter_ctx { uint32_t func; int nested_rc; } reenter_ctx;
static int host_reenter(cvm_thread *t, void *ctx) {
    reenter_ctx *rc = ctx;
    rc->nested_rc = cvm_invoke(t, rc->func);
    if (rc->nested_rc == 0) t->r[0] += 1;
    else t->r[0] = 1000 + (uint64_t)t->trap.code;
    return 0;
}

static void test_calls(void) {
    reenter_ctx rctx = { 0, 0 };
    cvm_host_func host[] = {
        { "env", "add", host_add, NULL },
        { "env", "fail", host_fail, NULL },
        { "env", "vsum", host_sum_vec, NULL },
        { "env", "reenter", host_reenter, &rctx },
    };
    cvm_instance_opts opts = { host, 4, NULL, NULL, 0, 0 };
    static const char *src =
        ".import add = \"env\".\"add\"\n.import fail = \"env\".\"fail\"\n"
        ".import vsum = \"env\".\"vsum\"\n.import reenter = \"env\".\"reenter\"\n"
        ".func clobber\n    li a0, -1\n    li t0, -1\n    ret\n.endfunc\n"
        /* s registers survive calls; callee-saved restore by RET */
        ".func keeps\n    enter 16, {s0, s1, s5}\n    li s0, 11\n    li s1, 22\n    li s5, 55\n"
        "    call writes_s\n    add a0, s0, s1\n    add a0, a0, s5\n    ret\n.endfunc\n"
        ".func writes_s\n    enter 0, {s0, s1, s5}\n    li s0, 1\n    li s1, 2\n    li s5, 3\n    ret\n.endfunc\n"
        /* frame memory and sp */
        ".func frame\n    enter 32, {}\n    st64 [sp + 0], a0\n    st64 [sp + 24], a1\n    call clobber\n"
        "    ld64 a0, [sp + 0]\n    ld64 a1, [sp + 24]\n    add a0, a0, a1\n    ret\n.endfunc\n"
        ".func getsp\n    mov a0, sp\n    ret\n.endfunc\n"
        ".func sp_after\n    enter 64, {}\n    mov t0, sp\n    st64 [sp], t0\n    call getsp\n    ld64 t0, [sp]\n    sub a0, a0, t0\n    ret\n.endfunc\n"
        ".func spframe\n    enter 64, {}\n    mov a0, sp\n    ret\n.endfunc\n"
        /* stack arguments via ARGP */
        ".func callee7 stackargs=16\n    argp t0, 0\n    ld64 t1, [t0]\n    ld64 t2, [t0 + 8]\n    sub a0, t1, t2\n    ret\n.endfunc\n"
        ".func caller7\n    enter 16, {}\n    st64 [sp], a0\n    st64 [sp + 8], a1\n    call callee7\n    ret\n.endfunc\n"
        /* tail calls: a long loop must not grow the control stack; TCALL restores s regs */
        ".func countdown\n    bz a0, .done\n    addi a0, a0, -1\n    addi a1, a1, 1\n    tcall countdown\n.done:\n    mov a0, a1\n    ret\n.endfunc\n"
        ".func tc_s\n    enter 0, {s2}\n    li s2, 99\n    tcall get_s2\n.endfunc\n"
        ".func get_s2\n    mov a0, s2\n    ret\n.endfunc\n"
        ".func tc_s_outer\n    enter 0, {s2}\n    li s2, 7\n    call tc_s\n    add a0, a0, s2\n    ret\n.endfunc\n"
        /* recursion */
        ".func fact\n    blti a0, 2, .one\n    enter 0, {s0}\n    mov s0, a0\n    addi a0, a0, -1\n    call fact\n    mul a0, a0, s0\n    ret\n"
        ".one:\n    li a0, 1\n    ret\n.endfunc\n"
        ".func deep\n    enter 4096, {}\n    call deep\n    ret\n.endfunc\n"
        ".func deep_noframe\n    enter 0, {}\n    call deep_noframe\n    ret\n.endfunc\n"
        /* alloca: released by RET, so repeated calls never run out */
        ".func use_alloca\n    enter 0, {}\n    li t0, 100000\n    alloca a0, t0\n    li t1, 99992\n    add t1, a0, t1\n    st64 [t1], t0\n"
        "    alloca a1, a1\n    sub a0, a1, a0\n    ret\n.endfunc\n"
        ".func alloca_loop\n    enter 0, {s0}\n    li s0, 1000\n.l:\n    li a1, 1\n    call use_alloca\n    addi s0, s0, -1\n    bnz s0, .l\n    ret\n.endfunc\n"
        ".func alloca_big\n    enter 0, {}\n    li t0, -1\n    alloca a0, t0\n    ret\n.endfunc\n"
        /* host calls */
        ".func hadd\n    enter 0, {}\n    hcall add\n    ret\n.endfunc\n"
        ".func hfail\n    enter 0, {}\n    nop\n    hcall fail\n    ret\n.endfunc\n"
        ".func hvec\n    enter 0, {}\n    fli.d v0, 1.25\n    fli.d v1, 2.5\n    hcall vsum\n    fmvg.d a0, v0\n    ret\n.endfunc\n"
        ".func hreenter\n    enter 0, {s0}\n    li s0, 5\n    hcall reenter\n    add a0, a0, s0\n    ret\n.endfunc\n"
        ".func plus10\n    addi a0, a0, 10\n    ret\n.endfunc\n"
        ".func traps_s\n    enter 0, {s0}\n    li s0, 12345\n    trap 77\n.endfunc\n"
        /* traps */
        ".func t_user\n    nop\n    nop\n    trap 0xABCDEF\n.endfunc\n"
        ".func t_unreach\n    unreachable\n.endfunc\n"
        ".func t_brk\n    brk 3\n    ret\n.endfunc\n"
        ".func t_nested\n    enter 0, {}\n    call t_user\n    ret\n.endfunc\n"
        /* jump table */
        ".func jt\n    jmpt a0, [.a, .b, .c]\n    li a0, -1\n    ret\n.a:\n    li a0, 10\n    ret\n.b:\n    li a0, 20\n    ret\n.c:\n    li a0, 30\n    ret\n.endfunc\n";
    env e;
    if (env_open(&e, src, &opts) != 0) return;
    cvm_thread *t = e.t;
    rctx.func = fidx(&e, "plus10");

    CHECK(call3(&e, "keeps", 0, 0, 0) == 0 && t->r[0] == 88, "callee-saved registers survive a call (%" PRIu64 ")", t->r[0]);
    CHECK(call3(&e, "frame", 5, 6, 0) == 0 && t->r[0] == 11, "frame memory survives a call");
    uint64_t sp0 = t->r[15];
    CHECK(call3(&e, "sp_after", 0, 0, 0) == 0 && t->r[0] == 0, "a callee without ENTER sees the caller's sp (%" PRId64 ")", (int64_t)t->r[0]);
    CHECK(call3(&e, "getsp", 0, 0, 0) == 0 && t->r[0] == sp0, "sp seen from the host's first call");
    CHECK(call3(&e, "spframe", 0, 0, 0) == 0 && t->r[0] == sp0 - 64, "ENTER 64 lowers sp by 64");
    CHECK(call3(&e, "caller7", 50, 8, 0) == 0 && t->r[0] == 42, "stack arguments via ARGP");
    CHECK(t->r[15] == sp0, "sp restored after the call");
    CHECK(call3(&e, "countdown", 1000000, 0, 0) == 0 && t->r[0] == 1000000, "1e6 tail calls in constant control stack");
    CHECK(call3(&e, "tc_s_outer", 0, 0, 0) == 0 && t->r[0] == 7 + 7, "TCALL restores s2 before the target runs (%" PRIu64 ")", t->r[0]);
    CHECK(call3(&e, "fact", 20, 0, 0) == 0 && t->r[0] == 2432902008176640000ull, "factorial(20)");
    CHECK(call3(&e, "deep", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_STACK_OVERFLOW, "data stack overflow traps");
    CHECK(t->r[15] == sp0, "sp restored after a trap");
    CHECK(call3(&e, "deep_noframe", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_STACK_OVERFLOW, "control stack overflow traps");
    CHECK(t->cframe_top == t->cframes, "control stack empty after a trap");
    CHECK(call3(&e, "alloca_loop", 0, 0, 0) == 0, "alloca released by RET (%s)", cvm_trap_name(t->trap.code));
    CHECK(call3(&e, "use_alloca", 0, 17, 0) == 0 && t->r[0] == 100000, "alloca rounds up to 16 (%" PRIu64 ")", t->r[0]);
    CHECK(call3(&e, "use_alloca", 0, 0, 0) == 0 && (t->r[0] & 15) == 0, "alloca pointer is 16-aligned");
    CHECK(call3(&e, "alloca_big", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_STACK_OVERFLOW, "alloca overflow traps");
    CHECK(t->alloca_ptr == t->alloca_base, "alloca stack empty again");

    CHECK(call3(&e, "hadd", 40, 2, 0) == 0 && t->r[0] == 42, "HCALL passes arguments and results");
    CHECK(call3(&e, "hfail", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_HOST && t->trap.user == 42 &&
          t->trap.offset == 2 && t->trap.func == fidx(&e, "hfail"), "host error traps HOST at the HCALL");
    CHECK(call3(&e, "hvec", 0, 0, 0) == 0 && t->r[0] == d2b(3.75), "HCALL with FP arguments");
    CHECK(call3(&e, "hreenter", 1, 0, 0) == 0 && t->r[0] == 1 + 10 + 1 + 5, "host re-enters the VM (%" PRIu64 ")", t->r[0]);
    rctx.func = fidx(&e, "traps_s");
    CHECK(call3(&e, "hreenter", 1, 0, 0) == 0 && rctx.nested_rc == 1 && t->r[0] == 1000 + CVM_TRAP_USER + 5,
          "a nested trap returns to the host function and keeps the outer s0 (%" PRIu64 ")", t->r[0]);

    t->r[9] = 0x5050;
    CHECK(call3(&e, "t_user", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_USER && t->trap.user == 0xABCDEF &&
          t->trap.offset == 2, "TRAP reports code and location");
    CHECK(call3(&e, "t_nested", 0, 0, 0) == 1 && t->trap.func == fidx(&e, "t_user"), "trap location is the innermost function");
    CHECK(call3(&e, "traps_s", 0, 0, 0) == 1 && t->r[9] == 0x5050, "s0 restored after a trap");
    CHECK(call3(&e, "t_unreach", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_UNREACHABLE, "UNREACHABLE");
    CHECK(call3(&e, "t_brk", 0, 0, 0) == 1 && t->trap.code == CVM_TRAP_BREAK && t->trap.user == 3, "BRK");
    for (uint64_t k = 0; k < 5; k++) {
        static const uint64_t want[] = { 10, 20, 30, (uint64_t)-1, (uint64_t)-1 };
        CHECK(call3(&e, "jt", k, 0, 0) == 0 && t->r[0] == want[k], "jmpt %" PRIu64, k);
    }
    CHECK(call3(&e, "jt", M1, 0, 0) == 0 && t->r[0] == M1, "jmpt index -1 is out of range (unsigned)");
    CHECK(cvm_invoke(t, 9999) == 1 && t->trap.code == CVM_TRAP_BAD_FNREF, "invoke with a bad index");
    CHECK(cvm_invoke_ref(t, cvm_instance_fnref(e.inst, fidx(&e, "plus10"))) == 0, "invoke through a fnref");
    env_close(&e);
}

/* ── 3. Examples, polling, threads ───────────────────────────────────────── */

static char written[256];
static int host_write(cvm_thread *t, void *ctx) {
    (void)ctx;
    size_t n = (size_t)t->r[2] < sizeof written - 1 ? (size_t)t->r[2] : sizeof written - 1;
    memcpy(written, (const void *)(uintptr_t)t->r[1], n);
    written[n] = '\0';
    t->r[0] = t->r[2];
    return 0;
}

static void *interrupter(void *arg) {
    struct timespec ts = { 0, 20 * 1000000 };
    nanosleep(&ts, NULL);
    cvm_instance_interrupt(arg);
    return NULL;
}

typedef struct lock_job { env *e; uint32_t *counter; uint32_t *lockword; int iters; int rc; } lock_job;
static void *locker(void *arg) {
    lock_job *j = arg;
    cvm_thread *t = cvm_thread_new(j->e->inst, NULL);
    uint32_t lock = fidx(j->e, "lock"), unlock = fidx(j->e, "unlock");
    for (int i = 0; i < j->iters && !j->rc; i++) {
        t->r[0] = (uint64_t)(uintptr_t)j->lockword;
        j->rc |= cvm_invoke(t, lock);
        uint32_t v = *(volatile uint32_t *)j->counter;   /* protected by the VM lock */
        *(volatile uint32_t *)j->counter = v + 1;
        t->r[0] = (uint64_t)(uintptr_t)j->lockword;
        j->rc |= cvm_invoke(t, unlock);
    }
    cvm_thread_free(t);
    return NULL;
}

static int poll_count;
static int poll_resume(cvm_thread *t, void *ctx) { (void)t; (void)ctx; poll_count++; return 0; }

static void test_examples(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { FAIL("cannot open %s", path); return; }
    static char src[1 << 16];
    size_t n = fread(src, 1, sizeof src - 1, f);
    fclose(f);
    src[n] = '\0';
    cvm_host_func host[] = { { "libc", "write", host_write, NULL } };
    cvm_instance_opts opts = { host, 1, NULL, NULL, 0, 0 };
    env e;
    if (env_open(&e, src, &opts) != 0) return;
    cvm_thread *t = e.t;

    CHECK(call3(&e, "main", 0, 0, 0) == 0 && t->r[0] == 0 && strcmp(written, "Hello, CrazyVM!\n") == 0, "main writes the greeting");
    CHECK(call3(&e, "fib", 20, 0, 0) == 0 && t->r[0] == 6765, "fib(20)");
    uint64_t arr[100];
    for (int i = 0; i < 100; i++) arr[i] = (uint64_t)i * i;
    CHECK(call3(&e, "sum", (uint64_t)(uintptr_t)arr, 100, 0) == 0 && t->r[0] == 328350, "sum of squares");
    CHECK(call3(&e, "sum", (uint64_t)(uintptr_t)arr, 0, 0) == 0 && t->r[0] == 0, "empty sum");
    static const int64_t cls[] = { 100, 200, 300, 200, -1 };
    for (int k = 0; k < 5; k++) CHECK(call3(&e, "classify", (uint64_t)k, 0, 0) == 0 && (int64_t)t->r[0] == cls[k], "classify(%d)", k);
    /* strlen reads whole aligned 16-byte blocks: give it padded buffers */
    _Alignas(16) char s[64];
    for (int len = 0; len < 40; len++)
        for (int off = 0; off < 16; off += 5) {
            memset(s, 'x', sizeof s);
            s[off + len] = '\0';
            CHECK(call3(&e, "strlen", (uint64_t)(uintptr_t)(s + off), 0, 0) == 0 && t->r[0] == (uint64_t)len,
                  "strlen(len %d, offset %d) = %" PRIu64, len, off, t->r[0]);
        }

    /* data segment: table[0] = &msg (relocated), table[1] = fnref(main) */
    int64_t table_sym = cvm_instance_export(e.inst, "table", CVM_EXPORT_SYM);
    CHECK(table_sym >= 0, "table is exported");
    if (table_sym >= 0) {
        const uint64_t *tab = cvm_instance_sym(e.inst, (uint32_t)table_sym);
        CHECK(strncmp((const char *)(uintptr_t)tab[0], "Hello", 5) == 0, "data relocation points at msg");
        CHECK(tab[1] == cvm_instance_fnref(e.inst, fidx(&e, "main")), "fnref relocation equals LFN's value");
        CHECK((((uintptr_t)tab - e.m.syms[table_sym].offset) & 63) == 0, "data segment honours .align 64");
    }

    /* auto_poll: an endless loop is interruptible from another thread */
    cvm_module spin;
    static const char *spin_src = ".flags auto_poll\n.func spin\n.l:\n    addi a0, a0, 1\n    j .l\n.endfunc\n";
    cvm_asm_opts ao = { "spin.s", asm_diag, NULL, 0, NULL };
    if (cvm_assemble(spin_src, strlen(spin_src), &ao, &spin) == 0) {
        cvm_instance *si;
        char err[200];
        if (cvm_instance_new(&spin, NULL, &si, err, sizeof err) == 0) {
            cvm_thread *st = cvm_thread_new(si, NULL);
            pthread_t th;
            pthread_create(&th, NULL, interrupter, si);
            st->r[0] = 0;
            int rc = cvm_invoke(st, 0);
            pthread_join(th, NULL);
            CHECK(rc == 1 && st->trap.code == CVM_TRAP_INTERRUPTED, "auto_poll loop interrupted");
            printf("  auto_poll: loop ran %" PRIu64 " iterations before the interrupt\n", st->r[0]);
            cvm_thread_free(st);
            cvm_instance_free(si);
        }
        cvm_module_free(&spin);
    }

    /* POLL with a resuming callback: execution continues */
    cvm_instance_opts popts = { host, 1, poll_resume, NULL, 0, 0 };
    cvm_instance *pi;
    char err[200];
    if (cvm_instance_new(&e.m, &popts, &pi, err, sizeof err) == 0) {
        cvm_thread *pt = cvm_thread_new(pi, NULL);
        cvm_instance_interrupt(pi);
        pt->r[0] = (uint64_t)(uintptr_t)arr; pt->r[1] = 100;
        CHECK(cvm_invoke(pt, fidx(&e, "sum")) == 0 && pt->r[0] == 328350 && poll_count == 1, "poll callback resumes");
        cvm_thread_free(pt);
        cvm_instance_free(pi);
    }
    /* Without a callback an armed POLL traps (here: the explicit poll in sum) */
    cvm_instance_interrupt(e.inst);
    CHECK(call3(&e, "sum", (uint64_t)(uintptr_t)arr, 100, 0) == 1 && t->trap.code == CVM_TRAP_INTERRUPTED, "armed POLL traps");
    CHECK(call3(&e, "sum", (uint64_t)(uintptr_t)arr, 100, 0) == 0, "the interrupt is consumed by one trap");

    /* lock/unlock (ACAS + WAIT/NOTIFY) from four host threads */
    uint32_t counter = 0, lockword = 0;
    lock_job jobs[4];
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        jobs[i] = (lock_job){ &e, &counter, &lockword, 20000, 0 };
        pthread_create(&th[i], NULL, locker, &jobs[i]);
    }
    int rcs = 0;
    for (int i = 0; i < 4; i++) { pthread_join(th[i], NULL); rcs |= jobs[i].rc; }
    CHECK(rcs == 0 && counter == 80000, "VM mutex: counter %u, expected 80000", counter);
    env_close(&e);
}

/* ── 4. Instantiation errors ─────────────────────────────────────────────── */

static void expect_inst_error(const char *src, const char *substr) {
    cvm_module m;
    cvm_asm_opts ao = { "e.s", asm_diag, NULL, 0, NULL };
    if (cvm_assemble(src, strlen(src), &ao, &m) != 0) { FAIL("does not assemble"); return; }
    cvm_instance *inst;
    char err[256] = "";
    int rc = cvm_instance_new(&m, NULL, &inst, err, sizeof err);
    CHECK(rc != 0 && strstr(err, substr), "expected instantiation error \"%s\", got \"%s\"", substr, rc ? err : "(success)");
    if (rc == 0) cvm_instance_free(inst);
    cvm_module_free(&m);
}

static void test_instantiation(void) {
    expect_inst_error(".import x = \"env\".\"nope\"\n.func f\n    ret\n.endfunc\n", "unresolved import \"env\".\"nope\"");
    expect_inst_error(".profile sandbox\n.memory 4, 2\n.func f\n    ret\n.endfunc\n", "mem_initial (4 pages) exceeds mem_max (2 pages)");
    expect_inst_error(".func f\n    mov sp, a0\n    ret\n.endfunc\n", "verification failed: function 'f' +0000: mov: sp cannot be a destination");
    expect_inst_error(".data\nx: .quad 0\n.sym x threadlocal\n.func f\n    ret\n.endfunc\n", "thread-local");
}

int main(int argc, char **argv) {
    test_integer();
    test_memory();
    test_fp();
    test_vector();
    test_calls();
    if (argc > 1) test_examples(argv[1]);
    test_instantiation();
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("interpreter OK\n");
    return 0;
}
