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
 * test_x64asm.c — the JIT's in-process assembler (src/x64asm.c) against
 * GNU as: every program given is translated with the cvm2asm templates
 * (both profiles, with and without auto-poll), assembled by both, and the
 * code and constants must be byte-identical. The only bytes not compared
 * are the ones as leaves to the linker (relocations: TLS offsets, calls
 * into the runtime, references from code to .rodata).
 *
 *   test_x64asm FILE.s...        (needs `as` on the PATH; AS overrides)
 */
#define _POSIX_C_SOURCE 200809L
#include <elf.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cvm/asm.h"
#include "../src/x64.h"
#include "../src/x64asm.h"

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (b) b[n] = 0;
    *len = (size_t)n;
    return b;
}

/* a section of the ELF object and a mask of its relocated bytes */
typedef struct sect { const uint8_t *p; size_t n; uint8_t *mask; } sect;

static int elf_section(const uint8_t *img, size_t len, const char *name, sect *out) {
    const Elf64_Ehdr *eh = (const void *)img;
    if (len < sizeof *eh || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64) return -1;
    const Elf64_Shdr *sh = (const void *)(img + eh->e_shoff);
    const char *strs = (const char *)img + sh[eh->e_shstrndx].sh_offset;
    memset(out, 0, sizeof *out);
    int idx = -1;
    for (int i = 0; i < eh->e_shnum; i++)
        if (!strcmp(strs + sh[i].sh_name, name)) idx = i;
    if (idx < 0) { out->mask = calloc(1, 1); return 0; }      /* absent: empty */
    out->p = img + sh[idx].sh_offset;
    out->n = sh[idx].sh_size;
    out->mask = calloc(out->n + 1, 1);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_RELA || (int)sh[i].sh_info != idx) continue;
        const Elf64_Rela *r = (const void *)(img + sh[i].sh_offset);
        for (size_t k = 0; k < sh[i].sh_size / sizeof *r; k++) {
            unsigned type = ELF64_R_TYPE(r[k].r_info), size = type == R_X86_64_64 ? 8 : 4;
            for (unsigned b = 0; b < size && r[k].r_offset + b < out->n; b++) out->mask[r[k].r_offset + b] = 1;
        }
    }
    return 0;
}

static void show_line(const char *text, size_t len, uint32_t line) {
    const char *p = text, *end = text + len;
    for (uint32_t l = 1; l < line && p < end; l++) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        p = nl ? nl + 1 : end;
    }
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    fprintf(stderr, "    %.*s\n", (int)((nl ? nl : end) - p), p);
}

static int compare(const char *what, const sect *ref, const uint8_t *mine, size_t n, uint32_t base_off,
                   const cvm_x64asm *a, const cvm__x64_code *c) {
    if (ref->n != n) {
        fprintf(stderr, "%s: size %zu with as, %zu with x64asm\n", what, ref->n, n);
        /* find the first difference anyway */
    }
    size_t m = ref->n < n ? ref->n : n;
    for (size_t i = 0; i < m; i++) {
        if (ref->mask[i] || ref->p[i] == mine[i]) continue;
        int sec;
        uint32_t line;
        fprintf(stderr, "%s: byte 0x%zx: as %02X, x64asm %02X\n", what, i, ref->p[i], mine[i]);
        if (cvm__x64asm_line_at(a, base_off + (uint32_t)i, &sec, &line) == 0)
            show_line(sec ? c->ro : c->code, sec ? c->ro_len : c->code_len, line);
        fprintf(stderr, "    as:    ");
        for (size_t k = i > 8 ? i - 8 : 0; k < i + 8 && k < ref->n; k++) fprintf(stderr, "%02X ", ref->p[k]);
        fprintf(stderr, "\n    x64asm:");
        for (size_t k = i > 8 ? i - 8 : 0; k < i + 8 && k < n; k++) fprintf(stderr, " %02X", mine[k]);
        fprintf(stderr, "\n");
        return 1;
    }
    return ref->n != n;
}

static int check(const char *path, const cvm_module *m0, int profile, int ap, const char *dir, unsigned long *bytes) {
    cvm_module m = *m0;
    m.profile = (uint8_t)profile;
    char err[256] = "", what[512];
    snprintf(what, sizeof what, "%s [%s%s]", path, profile ? "sandbox" : "native", ap ? ", auto-poll" : "");
    cvm__x64_code c;
    if (cvm__x64_generate(&m, ap, &c, err, sizeof err)) { fprintf(stderr, "%s: %s\n", what, err); return 1; }

    /* ours */
    cvm_x64asm *a = cvm__x64asm_new();
    const uint64_t base = 0x40000000;
    int rc = 1;
    uint8_t *mine = NULL, *obj = NULL;
    size_t size;
    if (!a || cvm__x64asm_extern(a, "cvm__aot_poll_any", base - 0x1000) == X64_NOSYM
        || cvm__x64asm_extern(a, "cvm__aot_svc_nat", base - 0x2000) == X64_NOSYM
        || cvm__x64asm_extern(a, "cvm__aot_svc_sbx", base - 0x3000) == X64_NOSYM
        || cvm__x64asm_parse(a, c.code, c.code_len, 0, err, sizeof err) || cvm__x64asm_parse(a, c.ro, c.ro_len, 1, err, sizeof err)
        || (size = cvm__x64asm_layout(a, err, sizeof err)) == (size_t)-1 || !(mine = malloc(size + 1))
        || cvm__x64asm_emit(a, mine, base, err, sizeof err)) {
        fprintf(stderr, "%s: x64asm: %s\n", what, err);
        goto out;
    }

    /* the JIT's path: the templates straight into the encoder */
    {
        cvm_x64asm *d = cvm__x64asm_new();
        cvm__x64_bin bin;
        memset(&bin, 0, sizeof bin);
        uint8_t *direct = NULL;
        size_t dsize = 0;
        int bad = 1;
        if (d) {
            bin.ext_poll = cvm__x64asm_extern(d, "cvm__aot_poll_any", base - 0x1000);
            bin.ext_svc = profile ? cvm__x64asm_extern(d, "cvm__aot_svc_sbx", base - 0x3000)
                                  : cvm__x64asm_extern(d, "cvm__aot_svc_nat", base - 0x2000);
        }
        if (!d || cvm__x64_compile(&m, ap, d, &bin, err, sizeof err)
            || (dsize = cvm__x64asm_layout(d, err, sizeof err)) == (size_t)-1 || !(direct = malloc(dsize + 1))
            || cvm__x64asm_emit(d, direct, base, err, sizeof err))
            fprintf(stderr, "%s: direct: %s\n", what, err);
        else if (dsize != size || memcmp(direct, mine, size)) {
            size_t i = 0;
            while (i < size && i < dsize && direct[i] == mine[i]) i++;
            fprintf(stderr, "%s: direct encoding differs from the text's at byte 0x%zx (size %zu vs %zu)\n", what, i, dsize, size);
            int sec;
            uint32_t line;
            if (cvm__x64asm_line_at(a, (uint32_t)i, &sec, &line) == 0)
                show_line(sec ? c.ro : c.code, sec ? c.ro_len : c.code_len, line);
        } else
            bad = 0;
        free(direct);
        cvm__x64_bin_free(&bin);
        cvm__x64asm_free(d);
        if (bad) goto out;
    }

    /* GNU as */
    char sfile[600], ofile[600], cmd[1400];
    snprintf(sfile, sizeof sfile, "%s/x64asm.s", dir);
    snprintf(ofile, sizeof ofile, "%s/x64asm.o", dir);
    FILE *f = fopen(sfile, "w");
    if (!f) { fprintf(stderr, "cannot write %s\n", sfile); goto out; }
    fprintf(f, "\t.intel_syntax noprefix\n\t.text\n%.*s\n\t.section .rodata\n%.*s", (int)c.code_len, c.code, (int)c.ro_len, c.ro ? c.ro : "");
    fclose(f);
    const char *as = getenv("AS") ? getenv("AS") : "as";
    snprintf(cmd, sizeof cmd, "%s -o %s %s", as, ofile, sfile);
    if (system(cmd) != 0) { fprintf(stderr, "%s: as failed\n", what); goto out; }
    size_t olen;
    obj = (uint8_t *)read_file(ofile, &olen);
    sect text, ro;
    if (!obj || elf_section(obj, olen, ".text", &text) || elf_section(obj, olen, ".rodata", &ro)) {
        fprintf(stderr, "%s: cannot read %s\n", what, ofile);
        goto out;
    }
    uint32_t ds = cvm__x64asm_data_start(a), cs, ce;
    cvm__x64asm_label(a, ".Lcode_end", &ce);
    cvm__x64asm_label(a, ".Lcode_start", &cs);
    char w2[600];
    snprintf(w2, sizeof w2, "%s .text", what);
    rc = compare(w2, &text, mine, ce, 0, a, &c);
    snprintf(w2, sizeof w2, "%s .rodata", what);
    if (!rc) rc = compare(w2, &ro, mine + ds, size - ds, ds, a, &c);
    *bytes += size;
    free(text.mask);
    free(ro.mask);
    (void)cs;
out:
    free(obj);
    free(mine);
    cvm__x64asm_free(a);
    cvm__x64_code_free(&c);
    return rc;
}

int main(int argc, char **argv) {
    const char *dir = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
    char d[512];
    snprintf(d, sizeof d, "%s/test_x64asm.%ld", dir, (long)getpid());
    char cmd[600];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", d);
    if (system(cmd) != 0) return 2;
    int bad = 0, runs = 0;
    unsigned long bytes = 0;
    for (int i = 1; i < argc; i++) {
        const char *bn = strrchr(argv[i], '/');
        bn = bn ? bn + 1 : argv[i];
        if (!strncmp(bn, "err_", 4)) continue;          /* meant to fail */
        size_t len;
        char *src = read_file(argv[i], &len);
        if (!src) { fprintf(stderr, "cannot read %s\n", argv[i]); bad++; continue; }
        cvm_module m;
        cvm_asm_opts ao = { 0 };
        ao.filename = argv[i];
        if (cvm_assemble(src, len, &ao, &m) != 0) { free(src); bad++; continue; }
        for (int profile = 0; profile < 2; profile++)
            for (int ap = 0; ap < 2; ap++) {
                runs++;
                bad += check(argv[i], &m, profile, ap, d, &bytes);
            }
        cvm_module_free(&m);
        free(src);
    }
    char f1[600], f2[600];
    snprintf(f1, sizeof f1, "%s/x64asm.s", d);
    snprintf(f2, sizeof f2, "%s/x64asm.o", d);
    remove(f1);
    remove(f2);
    rmdir(d);
    printf("x64asm: %d translation(s), %lu bytes, %d mismatch(es) with as\n", runs, bytes, bad);
    return bad ? 1 : 0;
}
