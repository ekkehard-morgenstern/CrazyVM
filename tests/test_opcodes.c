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
 * test_opcodes.c — consistency checks for opcodes.def.
 *
 *   test_opcodes                    run all table checks
 *   test_opcodes --spec FILE.md     also compare against the opcode map in
 *                                   02-encoding.md
 *   test_opcodes --map              print the opcode map (Markdown)
 *   test_opcodes --list             print every op and sub-op
 */
#include "cvm/opcodes.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define FAIL(...) do { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define CHECK(cond, ...) do { if (!(cond)) FAIL(__VA_ARGS__); } while (0)

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static unsigned fmt_bit(cvm_format f) { return 1u << f; }
#define FM(x) fmt_bit(CVM_FMT_##x)

/* Formats in which each register field exists. */
static unsigned field_formats(unsigned field) {
    switch (field) {
    case CVM_FIELD_A: return FM(R) | FM(R4) | FM(I) | FM(IL) | FM(BI) | FM(BB) | FM(X) | FM(M);
    case CVM_FIELD_B: return FM(R) | FM(R4) | FM(I) | FM(X) | FM(M);
    case CVM_FIELD_C: return FM(R) | FM(R4) | FM(X) | FM(M);
    case CVM_FIELD_D: return FM(R4);
    default:          return 0;
    }
}

/* Formats in which each non-register operand kind can be encoded.
 * ~0u = anywhere (literal words live after the instruction word). */
static unsigned kind_formats(cvm_opnd_kind k) {
    switch (k) {
    case CVM_OPND_MEM_D16:   return FM(I);
    case CVM_OPND_MEM_D12X8: return FM(R);
    case CVM_OPND_MEM_IDX:   return FM(X);
    case CVM_OPND_MEM_BASE:  return FM(M) | FM(R) | FM(R4);
    case CVM_OPND_S8: case CVM_OPND_U8:                     return FM(BI);
    case CVM_OPND_S16: case CVM_OPND_U5: case CVM_OPND_U6:  return FM(I);
    case CVM_OPND_S20:                                      return FM(IL);
    case CVM_OPND_U24:                                      return FM(J);
    case CVM_OPND_BIT6:                                     return FM(BB);
    case CVM_OPND_VSH: case CVM_OPND_LANE:                  return FM(R);
    case CVM_OPND_REL12:                                    return FM(BI) | FM(BB);
    case CVM_OPND_REL16:                                    return FM(I);
    case CVM_OPND_REL24:                                    return FM(J);
    case CVM_OPND_FN20: case CVM_OPND_SYM20:                return FM(IL);
    case CVM_OPND_FN24: case CVM_OPND_IMP24:                return FM(J);
    case CVM_OPND_FRAME: case CVM_OPND_MASK:                return FM(J);
    case CVM_OPND_TABLE:                                    return FM(I);
    case CVM_OPND_LIT32: case CVM_OPND_LIT64: case CVM_OPND_FLIT32:
    case CVM_OPND_FLIT64: case CVM_OPND_LIT128:             return ~0u;
    default:                                                return 0;
    }
}

static int is_reg(cvm_opnd_kind k) {
    return k == CVM_OPND_GPR || k == CVM_OPND_VREG || k == CVM_OPND_LREG;
}
static int is_rel(cvm_opnd_kind k) {
    return k == CVM_OPND_REL12 || k == CVM_OPND_REL16 || k == CVM_OPND_REL24;
}

/* Check one template against a format; returns literal words implied. */
static unsigned check_template(const char *who, const char *tmpl, cvm_format fmt,
                               uint32_t flags, int *has_rel, int *has_table) {
    cvm_operand ops[CVM_MAX_OPERANDS];
    int n = cvm_parse_operands(tmpl, ops);
    unsigned lit = 0, fields_used = 0;
    *has_rel = *has_table = 0;
    if (n < 0) {
        FAIL("%s: cannot parse operand template \"%s\"", who, tmpl);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        cvm_opnd_kind k = (cvm_opnd_kind)ops[i].kind;
        if (is_reg(k)) {
            CHECK(field_formats(ops[i].field) & fmt_bit(fmt),
                  "%s: register field %c not present in format %s", who,
                  'A' + ops[i].field - 1, cvm_format_name(fmt));
            if (k == CVM_OPND_LREG)
                CHECK(CVM_FLAGS_LANES(flags), "%s: lane-dependent register without lanes", who);
        } else {
            CHECK(kind_formats(k) & fmt_bit(fmt), "%s: operand %s not encodable in format %s",
                  who, cvm_opnd_kind_name(k), cvm_format_name(fmt));
        }
        /* each register field may appear only once */
        unsigned f1 = ops[i].field ? 1u << ops[i].field : 0;
        unsigned f2 = ops[i].field2 ? 1u << ops[i].field2 : 0;
        CHECK(!(fields_used & (f1 | f2)), "%s: register field used twice", who);
        fields_used |= f1 | f2;
        lit += cvm_opnd_literal_words(k);
        if (is_rel(k)) *has_rel = 1;
        if (k == CVM_OPND_TABLE) *has_table = 1;
    }
    return lit;
}

/* ── Table checks ────────────────────────────────────────────────────────── */

static void check_slots(void) {
    static const unsigned reserved[] = { 0x7F, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F,
                                         0xBF, 0xED, 0xEE, 0xEF };
    int n_ops = 0;
    for (unsigned i = 0; i < 256; i++) {
        const cvm_opinfo *o = &cvm_opinfo_table[i];
        int is_res = (o->flags & CVM_F_RESERVED) != 0;
        int is_prv = (o->flags & CVM_F_PRIVATE) != 0;
        int is_op  = o->mnemonic != NULL;
        CHECK(is_res + is_prv + is_op == 1, "opcode 0x%02X: slot missing or ambiguous", i);
        CHECK(o->opcode == i, "opcode 0x%02X: table entry says 0x%02X", i, o->opcode);
        CHECK(is_prv == (i >= 0xF0), "opcode 0x%02X: private iff row F", i);
        int want_res = 0;
        for (size_t r = 0; r < sizeof reserved / sizeof reserved[0]; r++)
            if (reserved[r] == i) want_res = 1;
        CHECK(is_res == want_res, "opcode 0x%02X: reserved mismatch with spec", i);
        if (is_op) n_ops++;
    }
    CHECK(n_ops == 256 - 16 - 10, "expected 230 defined opcodes, got %d", n_ops);
}

static void check_ops(void) {
    for (unsigned i = 0; i < 256; i++) {
        const cvm_opinfo *o = &cvm_opinfo_table[i];
        if (!o->mnemonic) continue;
        char who[64];
        snprintf(who, sizeof who, "0x%02X %s", i, o->mnemonic);
        uint32_t fl = o->flags;

        CHECK(o->format != CVM_FMT_NONE, "%s: no format", who);
        CHECK(o->name && o->name[0], "%s: no name", who);

        int has_rel, has_table;
        unsigned lit = check_template(who, o->operands, (cvm_format)o->format, fl,
                                      &has_rel, &has_table);

        /* length */
        if (fl & CVM_F_VARLEN) {
            CHECK(i == CVM_OP_JMPT && o->words == 0 && has_table, "%s: bad VARLEN", who);
        } else {
            CHECK(o->words == 1 + lit, "%s: words=%u but template implies %u", who,
                  o->words, 1 + lit);
        }
        CHECK(!!(fl & CVM_F_LITERAL) == (lit > 0 || has_table), "%s: LITERAL flag mismatch", who);

        /* control flow */
        CHECK(!!(fl & CVM_F_BRANCH) == (has_rel || has_table), "%s: BRANCH flag mismatch", who);
        CHECK(!((fl & CVM_F_TERM) && (fl & CVM_F_COND)), "%s: TERM and COND", who);
        if (fl & CVM_F_CALL)  CHECK(fl & CVM_F_NEEDS_FRAME, "%s: call without NEEDS_FRAME", who);
        if (fl & CVM_F_TAILCALL) CHECK(fl & CVM_F_TERM, "%s: tail call must be TERM", who);

        /* memory / atomics */
        if (fl & CVM_F_ATOMIC) CHECK(o->format == CVM_FMT_M, "%s: ATOMIC outside format M", who);
        if (fl & CVM_F_ORDER)  CHECK(o->format == CVM_FMT_M, "%s: ORDER outside format M", who);

        /* lanes */
        uint32_t lanes = CVM_FLAGS_LANES(fl);
        if (lanes) {
            CHECK(fl & CVM_F_VEC, "%s: lanes on non-vector op", who);
            if (fl & CVM_F_LANE_IMM8) CHECK(o->format == CVM_FMT_R4, "%s: LANE_IMM8 not R4", who);
            else                      CHECK(o->format == CVM_FMT_R,  "%s: lanes need format R", who);
        }
        CHECK(!(fl & CVM_F_LANE_IMM8) || lanes, "%s: LANE_IMM8 without lanes", who);

        /* sub-ops */
        int n_sub = 0;
        for (int s = 0; s < CVM_SUB__COUNT; s++)
            if (cvm_subop_table[s].parent == i) n_sub++;
        if (fl & CVM_F_SUBOP) CHECK(n_sub > 0, "%s: SUBOP flag but no sub-ops", who);
    }

    /* row-specific invariants */
    for (unsigned i = 0x50; i <= 0x5F; i++)
        CHECK((cvm_opinfo_table[i].flags & (CVM_F_BRANCH | CVM_F_COND)) == (CVM_F_BRANCH | CVM_F_COND),
              "0x%02X: row 5 must be conditional branches", i);
    for (unsigned i = 0; i < 16; i++) {
        const cvm_opinfo *a = &cvm_opinfo_table[0x10 + i], *b = &cvm_opinfo_table[0x20 + i];
        char want[32];
        snprintf(want, sizeof want, "%sw", a->mnemonic);
        CHECK(strcmp(b->mnemonic, want) == 0, "row 2 must mirror row 1: 0x%02X %s vs %s",
              0x20 + i, b->mnemonic, want);
        CHECK(b->flags == (a->flags | CVM_F_W32) && b->format == a->format,
              "row 2 flags/format must mirror row 1 at 0x%02X", 0x20 + i);
    }
}

static void check_subops(void) {
    for (int s = 0; s < CVM_SUB__COUNT; s++) {
        const cvm_subopinfo *so = &cvm_subop_table[s];
        const cvm_opinfo *p = &cvm_opinfo_table[so->parent];
        char who[64];
        snprintf(who, sizeof who, "subop %s", so->mnemonic);
        CHECK(p->mnemonic != NULL, "%s: parent 0x%02X undefined", who, so->parent);
        if (!p->mnemonic) continue;
        if (so->where == CVM_SUBOP_IMM12)
            CHECK(so->value < 4096 && p->format == CVM_FMT_R,
                  "%s: IMM12 sub-op needs a format-R parent", who);
        else
            CHECK(so->value < 16, "%s: field-A value out of range", who);

        int has_rel, has_table;
        unsigned lit = check_template(who, so->operands, (cvm_format)p->format, p->flags,
                                      &has_rel, &has_table);
        CHECK(lit == 0 && !has_rel && !has_table, "%s: sub-ops must be single-word, no labels", who);

        /* sub-op bits must not overlap the lane-type bits (imm12 bits 0..2) */
        if (so->where == CVM_SUBOP_IMM12 && CVM_FLAGS_LANES(p->flags))
            CHECK((so->value & 7u) == 0, "%s: overlaps lane-type bits", who);

        /* values unique among siblings, and matching round-trips */
        for (int t = s + 1; t < CVM_SUB__COUNT; t++)
            if (cvm_subop_table[t].parent == so->parent)
                CHECK(cvm_subop_table[t].value != so->value, "%s: duplicate value", who);

        uint32_t w = so->parent;
        if (so->where == CVM_SUBOP_A) w |= (uint32_t)so->value << 8;
        else                          w |= (uint32_t)so->value << 20;
        CHECK(cvm_match_subop(w) == s, "%s: cvm_match_subop round trip failed", who);
    }
}

static void check_mnemonics(void) {
    /* every assemblable mnemonic (non-SUBOP ops + sub-ops), and every base
     * mnemonic, must be unique */
    const char *names[256 + CVM_SUB__COUNT];
    int n = 0;
    for (unsigned i = 0; i < 256; i++)
        if (cvm_opinfo_table[i].mnemonic) names[n++] = cvm_opinfo_table[i].mnemonic;
    for (int s = 0; s < CVM_SUB__COUNT; s++) names[n++] = cvm_subop_table[s].mnemonic;
    for (int i = 0; i < n; i++) {
        for (const char *c = names[i]; *c; c++)
            CHECK(islower((unsigned char)*c) || isdigit((unsigned char)*c) || *c == '.',
                  "mnemonic \"%s\": only [a-z0-9.] allowed", names[i]);
        for (int j = i + 1; j < n; j++)
            CHECK(strcmp(names[i], names[j]) != 0, "duplicate mnemonic \"%s\"", names[i]);
    }
    for (unsigned i = 0; i < 256; i++) {
        const cvm_opinfo *o = &cvm_opinfo_table[i];
        if (!o->mnemonic) continue;
        if (o->flags & CVM_F_SUBOP) CHECK(cvm_find_op(o->mnemonic) == -1, "%s findable", o->mnemonic);
        else CHECK(cvm_find_op(o->mnemonic) == (int)i, "cvm_find_op(%s) failed", o->mnemonic);
    }
    for (int s = 0; s < CVM_SUB__COUNT; s++)
        CHECK(cvm_find_subop(cvm_subop_table[s].mnemonic) == s, "cvm_find_subop failed");
}

/* Encodings worked out by hand in 07-assembly-language.md and 02-encoding.md. */
static void check_known_encodings(void) {
    uint32_t w;

    w = 0x00A02058;   /* blti a0, 2, +10 */
    CHECK(cvm_op(w) == CVM_OP_BLTI && cvm_fa(w) == 0 && cvm_bi_imm8(w) == 2 && cvm_off12(w) == 10,
          "decode blti");
    w = 0x0000030B;   /* enter 0, {s0, s1} */
    CHECK(cvm_op(w) == CVM_OP_ENTER && cvm_enter_mask(w) == 3 && cvm_enter_frame(w) == 0,
          "decode enter");
    w = 0xFFFF9030;   /* addi a0, s0, -1 */
    CHECK(cvm_op(w) == CVM_OP_ADDI && cvm_fa(w) == 0 && cvm_fb(w) == 9 && cvm_imm16(w) == -1,
          "decode addi");
    w = 0x000A0010;   /* add a0, a0, s1 */
    CHECK(cvm_op(w) == CVM_OP_ADD && cvm_fa(w) == 0 && cvm_fb(w) == 0 && cvm_fc(w) == 10,
          "decode add");
    w = 0x0037086E;   /* ldx64 t2, [a0 + t1<<3] */
    CHECK(cvm_op(w) == CVM_OP_LDX64 && cvm_fa(w) == 8 && cvm_fb(w) == 0 && cvm_fc(w) == 7 &&
          cvm_x_scale(w) == 3 && cvm_x_disp(w) == 0, "decode ldx64");
    w = 0xFFC0006E;   /* ldx64 a0, [a0 + a0<<0 - 1] : disp10 = -1 */
    CHECK(cvm_x_disp(w) == -1 && cvm_x_scale(w) == 0, "decode negative disp10");
    CHECK(cvm_insn_words(CVM_OP_XOP) == 2, "XOP length");

    /* lengths */
    CHECK(cvm_insn_words(CVM_OP_ADD) == 1, "len add");
    CHECK(cvm_insn_words(CVM_OP_LI32) == 2, "len li32");
    CHECK(cvm_insn_words(CVM_OP_LI64) == 3, "len li64");
    CHECK(cvm_insn_words(CVM_OP_FLI_S) == 2, "len fli.s");
    CHECK(cvm_insn_words(CVM_OP_FLI_D) == 3, "len fli.d");
    CHECK(cvm_insn_words(CVM_OP_VLI) == 5, "len vli");
    CHECK(cvm_insn_words(0x00040009) == 5, "len jmpt n=4");
    CHECK(cvm_insn_words(0x00000009) == 1, "len jmpt n=0");
    CHECK(cvm_insn_words(0x7F) == 0 && cvm_insn_words(0xF3) == 0, "len reserved/private");

    /* sub-op matching */
    CHECK(cvm_match_subop(CVM_OP_EXT | 2u << 20) == CVM_SUB_SEXT32, "match sext32");
    CHECK(cvm_match_subop(CVM_OP_CVT | 0x80Au << 20) == CVM_SUB_CVTS_W_D, "match cvts.w.d");
    CHECK(cvm_match_subop(CVM_OP_VREDUCE | (CVM_LANE_W | 2u << 3) << 20) == CVM_SUB_VREDUCE_MAX,
          "match vreduce.max.w");
    CHECK(cvm_match_subop(CVM_OP_VSHRI | (CVM_LANE_W | 5u << 3 | 0x200u) << 20) == CVM_SUB_VSARI,
          "match vsari.w 5");
    CHECK(cvm_match_subop(CVM_OP_VSHRI | (CVM_LANE_W | 5u << 3) << 20) == -1,
          "plain vshri has no sub-op");
    CHECK(cvm_match_subop(CVM_OP_PREFETCH | 2u << 8) == CVM_SUB_PREFETCH_W, "match prefetch.w");
}

/* ── Comparison with the spec's opcode map ───────────────────────────────── */

static void spec_name(const char *id, char *out, size_t cap) {
    /* opcodes.def IDs use '_' where the spec map uses '.' (FADD_D -> FADD.D) */
    snprintf(out, cap, "%s", id);
    for (char *c = out; *c; c++) if (*c == '_') *c = '.';
}

static void check_spec_map(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { FAIL("cannot open %s", path); return; }
    char line[2048];
    int rows = 0;
    while (fgets(line, sizeof line, f)) {
        /* rows look like: | **3x** | ADDI | ADDIW | ... | */
        if (strncmp(line, "| **", 4) != 0 || line[5] != 'x') continue;
        int row = isdigit((unsigned char)line[4]) ? line[4] - '0' : line[4] - 'A' + 10;
        if (row == 0xF) { rows++; continue; }   /* private row */
        char *p = strstr(line, "** |");
        if (!p) continue;
        p += 4;
        for (int col = 0; col < 16; col++) {
            while (*p == ' ') p++;
            char cell[64]; size_t n = 0;
            while (*p && *p != '|' && n < sizeof cell - 1) cell[n++] = *p++;
            while (n && cell[n - 1] == ' ') n--;
            cell[n] = '\0';
            if (*p == '|') p++;
            unsigned op = (unsigned)(row << 4 | col);
            const cvm_opinfo *o = &cvm_opinfo_table[op];
            if (strcmp(cell, "—") == 0) {
                CHECK(o->flags & CVM_F_RESERVED, "spec: 0x%02X reserved in spec, defined in table", op);
            } else {
                char want[64];
                spec_name(o->name ? o->name : "(none)", want, sizeof want);
                CHECK(strcmp(cell, want) == 0, "spec: 0x%02X is %s in spec, %s in table",
                      op, cell, want);
            }
        }
        rows++;
    }
    fclose(f);
    CHECK(rows == 16, "spec: found %d opcode-map rows, expected 16", rows);
}

/* ── Output modes ────────────────────────────────────────────────────────── */

static void print_map(void) {
    printf("|      |");
    for (int c = 0; c < 16; c++) printf(" x%X |", c);
    printf("\n|------|");
    for (int c = 0; c < 16; c++) printf("----|");
    printf("\n");
    for (int r = 0; r < 16; r++) {
        printf("| **%Xx** |", r);
        for (int c = 0; c < 16; c++) {
            const cvm_opinfo *o = &cvm_opinfo_table[r << 4 | c];
            char nm[64];
            if (o->name) spec_name(o->name, nm, sizeof nm);
            else snprintf(nm, sizeof nm, "%s", (o->flags & CVM_F_PRIVATE) ? "priv" : "—");
            printf(" %s |", nm);
        }
        printf("\n");
    }
}

static void print_list(void) {
    for (unsigned i = 0; i < 256; i++) {
        const cvm_opinfo *o = &cvm_opinfo_table[i];
        if (!o->mnemonic) continue;
        printf("0x%02X  %-12s %-3s %u  %s\n", i, o->mnemonic, cvm_format_name((cvm_format)o->format),
               o->words, o->operands);
        for (int s = 0; s < CVM_SUB__COUNT; s++)
            if (cvm_subop_table[s].parent == i)
                printf("        %-16s %s=0x%03X  %s\n", cvm_subop_table[s].mnemonic,
                       cvm_subop_table[s].where == CVM_SUBOP_A ? "A" : "imm12",
                       cvm_subop_table[s].value, cvm_subop_table[s].operands);
    }
}

int main(int argc, char **argv) {
    const char *spec = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--map") == 0)  { print_map();  return 0; }
        if (strcmp(argv[i], "--list") == 0) { print_list(); return 0; }
        if (strcmp(argv[i], "--spec") == 0 && i + 1 < argc) { spec = argv[++i]; continue; }
        fprintf(stderr, "usage: %s [--spec 02-encoding.md] [--map] [--list]\n", argv[0]);
        return 2;
    }

    check_slots();
    check_ops();
    check_subops();
    check_mnemonics();
    check_known_encodings();
    if (spec) check_spec_map(spec);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    int n_ops = 0;
    for (unsigned i = 0; i < 256; i++) n_ops += cvm_opinfo_table[i].mnemonic != NULL;
    printf("opcodes OK: %d ops, %d sub-ops%s\n", n_ops, (int)CVM_SUB__COUNT,
           spec ? ", matches spec opcode map" : "");
    return 0;
}
