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
 * module.c — .cvm reader and writer (04-module-format.md).
 */
#include "cvm/module.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HEADER_SIZE   64
#define SECTION_ENTRY 24
#define FUNC_ENTRY    24
#define SYM_ENTRY     16
#define IMPORT_ENTRY  16
#define EXPORT_ENTRY  12
#define RELOC_ENTRY   16
#define DATA_HEADER   24

static int fail(char *err, size_t errlen, const char *fmt, ...) {
    if (err && errlen) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* ── Little-endian helpers ───────────────────────────────────────────────── */
static void     put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void     put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void     put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

static char *dupstr(const char *s) {   /* strdup is POSIX, not C11 */
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

void cvm_module_init(cvm_module *m) {
    memset(m, 0, sizeof *m);
    m->entry_func = CVM_NO_ENTRY;
    m->data_align = 16;
}

void cvm_module_free(cvm_module *m) {
    free(m->name);
    for (size_t i = 0; i < m->nfuncs; i++)   free(m->funcs[i].name);
    for (size_t i = 0; i < m->nsyms; i++)    free(m->syms[i].name);
    for (size_t i = 0; i < m->nimports; i++) { free(m->imports[i].module); free(m->imports[i].name); }
    for (size_t i = 0; i < m->nexports; i++) free(m->exports[i].name);
    free(m->code); free(m->funcs); free(m->data); free(m->syms);
    free(m->imports); free(m->exports); free(m->relocs);
    cvm_module_init(m);
}

/* ── Writer ──────────────────────────────────────────────────────────────── */

typedef struct strpool { char *buf; size_t len, cap; } strpool;

static uint32_t intern(strpool *sp, const char *s) {
    if (!s || !*s) return 0;
    size_t n = strlen(s);
    /* dedupe: linear search is fine for module-sized pools */
    for (size_t off = 1; off < sp->len; off += strlen(sp->buf + off) + 1)
        if (strcmp(sp->buf + off, s) == 0) return (uint32_t)off;
    if (sp->len + n + 1 > sp->cap) {
        size_t cap = sp->cap ? sp->cap : 256;
        while (cap < sp->len + n + 1) cap *= 2;
        char *nb = realloc(sp->buf, cap);
        if (!nb) return UINT32_MAX;
        sp->buf = nb; sp->cap = cap;
    }
    uint32_t off = (uint32_t)sp->len;
    memcpy(sp->buf + sp->len, s, n + 1);
    sp->len += n + 1;
    return off;
}

/* FNV-1a, two 64-bit lanes with different seeds: a stable build ID, not a
 * cryptographic hash. */
static void hash128(const uint8_t *p, size_t n, uint8_t out[16]) {
    uint64_t h1 = 0xcbf29ce484222325ull, h2 = 0x84222325cbf29ce4ull;
    for (size_t i = 0; i < n; i++) {
        h1 = (h1 ^ p[i]) * 0x100000001b3ull;
        h2 = (h2 ^ p[i] ^ (uint8_t)i) * 0x100000001b3ull;
    }
    put64(out, h1);
    put64(out + 8, h2);
}

enum { S_STRS, S_FUNC, S_CODE, S_DATA, S_SYMS, S_IMPT, S_EXPT, S_RELO, S_COUNT };
static const char section_ids[S_COUNT][5] = { "STRS", "FUNC", "CODE", "DATA", "SYMS", "IMPT", "EXPT", "RELO" };

int cvm_module_write(const cvm_module *m, uint8_t **out, size_t *out_len, char *err, size_t errlen) {
    strpool sp = { 0 };
    uint8_t *sec[S_COUNT] = { 0 };
    size_t   seclen[S_COUNT] = { 0 };
    uint8_t *file = NULL;
    int rc = -1;

    sp.buf = malloc(256); sp.cap = 256; sp.len = 1;
    if (!sp.buf) { fail(err, errlen, "out of memory"); goto done; }
    sp.buf[0] = '\0';

    if (m->data_init > m->data_total) { fail(err, errlen, "data: init_size > total_size"); goto done; }
    if (m->data_align < 16 || (m->data_align & (m->data_align - 1))) {
        fail(err, errlen, "data: alignment %u must be a power of two >= 16", m->data_align); goto done;
    }

    /* Intern strings in a canonical order so that identical modules produce
     * identical bytes. */
    uint32_t name_off = intern(&sp, m->name);

    /* FUNC */
    seclen[S_FUNC] = m->nfuncs * FUNC_ENTRY;
    sec[S_FUNC] = calloc(1, seclen[S_FUNC] + 1);
    for (size_t i = 0; i < m->nfuncs; i++) {
        const cvm_func *f = &m->funcs[i];
        uint8_t *p = sec[S_FUNC] + i * FUNC_ENTRY;
        if ((uint64_t)f->code_offset + f->code_words > m->code_words) {
            fail(err, errlen, "function %zu: code range outside CODE", i); goto done;
        }
        put32(p, f->code_offset); put32(p + 4, f->code_words);
        p[8] = f->n_iparams; p[9] = f->n_vparams; p[10] = f->n_iresults; p[11] = f->n_vresults;
        put16(p + 12, f->flags); put16(p + 14, f->stack_arg_bytes);
        put32(p + 16, intern(&sp, f->name)); put32(p + 20, f->hotness);
    }

    /* CODE */
    seclen[S_CODE] = m->code_words * 4;
    sec[S_CODE] = malloc(seclen[S_CODE] + 1);
    for (size_t i = 0; i < m->code_words; i++) put32(sec[S_CODE] + 4 * i, m->code[i]);

    /* DATA */
    if (m->data_total > 0 || m->data_align != 16) {
        seclen[S_DATA] = DATA_HEADER + m->data_init;
        sec[S_DATA] = calloc(1, seclen[S_DATA]);
        put64(sec[S_DATA], m->data_init); put64(sec[S_DATA] + 8, m->data_total);
        put32(sec[S_DATA] + 16, m->data_align);
        if (m->data_init) memcpy(sec[S_DATA] + DATA_HEADER, m->data, m->data_init);
    }

    /* SYMS */
    seclen[S_SYMS] = m->nsyms * SYM_ENTRY;
    sec[S_SYMS] = calloc(1, seclen[S_SYMS] + 1);
    for (size_t i = 0; i < m->nsyms; i++) {
        uint8_t *p = sec[S_SYMS] + i * SYM_ENTRY;
        put64(p, m->syms[i].offset); put32(p + 8, intern(&sp, m->syms[i].name));
        put32(p + 12, m->syms[i].flags);
    }

    /* IMPT */
    seclen[S_IMPT] = m->nimports * IMPORT_ENTRY;
    sec[S_IMPT] = calloc(1, seclen[S_IMPT] + 1);
    for (size_t i = 0; i < m->nimports; i++) {
        const cvm_import *im = &m->imports[i];
        uint8_t *p = sec[S_IMPT] + i * IMPORT_ENTRY;
        put32(p, intern(&sp, im->module)); put32(p + 4, intern(&sp, im->name));
        p[8] = im->n_iparams; p[9] = im->n_vparams; p[10] = im->n_iresults; p[11] = im->n_vresults;
        put32(p + 12, im->flags);
    }

    /* EXPT */
    seclen[S_EXPT] = m->nexports * EXPORT_ENTRY;
    sec[S_EXPT] = calloc(1, seclen[S_EXPT] + 1);
    for (size_t i = 0; i < m->nexports; i++) {
        uint8_t *p = sec[S_EXPT] + i * EXPORT_ENTRY;
        put32(p, intern(&sp, m->exports[i].name)); put32(p + 4, m->exports[i].kind);
        put32(p + 8, m->exports[i].index);
    }

    /* RELO */
    seclen[S_RELO] = m->nrelocs * RELOC_ENTRY;
    sec[S_RELO] = calloc(1, seclen[S_RELO] + 1);
    for (size_t i = 0; i < m->nrelocs; i++) {
        uint8_t *p = sec[S_RELO] + i * RELOC_ENTRY;
        put64(p, m->relocs[i].site); put32(p + 8, m->relocs[i].kind); put32(p + 12, m->relocs[i].target);
    }

    if (sp.len > UINT32_MAX) { fail(err, errlen, "string pool too large"); goto done; }
    for (int s = 0; s < S_COUNT; s++)
        if (!sec[s] && s != S_STRS && s != S_DATA) { fail(err, errlen, "out of memory"); goto done; }
    sec[S_STRS] = (uint8_t *)sp.buf; seclen[S_STRS] = sp.len;

    /* Layout: header, section table, then each non-empty section 16-aligned. */
    int nsec = 0;
    for (int s = 0; s < S_COUNT; s++) if (seclen[s]) nsec++;
    uint64_t pos = align_up(HEADER_SIZE + (uint64_t)nsec * SECTION_ENTRY, 16);
    uint64_t offs[S_COUNT] = { 0 };
    for (int s = 0; s < S_COUNT; s++) {
        if (!seclen[s]) continue;
        offs[s] = pos;
        pos = align_up(pos + seclen[s], 16);
    }
    size_t total = (size_t)pos;
    file = calloc(1, total);
    if (!file) { fail(err, errlen, "out of memory"); goto done; }

    uint8_t *h = file;
    h[0] = 0x7F; h[1] = 'C'; h[2] = 'V'; h[3] = 'M';
    put16(h + 4, CVM_VERSION_MAJOR); put16(h + 6, CVM_VERSION_MINOR);
    h[8] = m->profile; h[9] = 0; put16(h + 10, (uint16_t)nsec);
    put32(h + 12, m->flags); put64(h + 16, m->extensions); put32(h + 24, m->entry_func);
    put32(h + 28, m->min_stack); put32(h + 32, m->min_alloca);
    put32(h + 36, m->mem_initial); put32(h + 40, m->mem_max); put32(h + 44, name_off);

    uint8_t *st = file + HEADER_SIZE;
    for (int s = 0; s < S_COUNT; s++) {
        if (!seclen[s]) continue;
        memcpy(st, section_ids[s], 4); put32(st + 4, 0);
        put64(st + 8, offs[s]); put64(st + 16, seclen[s]);
        memcpy(file + offs[s], sec[s], seclen[s]);
        st += SECTION_ENTRY;
    }

    static const uint8_t zero16[16];
    if (memcmp(m->uuid, zero16, 16) == 0) hash128(file, total, h + 48);
    else memcpy(h + 48, m->uuid, 16);

    *out = file; *out_len = total; file = NULL;
    rc = 0;
done:
    for (int s = 0; s < S_COUNT; s++) if (s != S_STRS) free(sec[s]);
    free(sp.buf);
    free(file);
    return rc;
}

/* ── Reader ──────────────────────────────────────────────────────────────── */

typedef struct { const uint8_t *strs; size_t strs_len; } rd_ctx;

/* Copy a string-pool string. *ok = 0 on a bad offset. Offset 0 -> NULL. */
static char *rd_str(const rd_ctx *c, uint32_t off, int *ok) {
    if (off == 0) return NULL;
    if (off >= c->strs_len || !memchr(c->strs + off, 0, c->strs_len - off)) { *ok = 0; return NULL; }
    char *s = dupstr((const char *)c->strs + off);
    if (!s) *ok = 0;
    return s;
}

int cvm_module_read(const uint8_t *buf, size_t len, cvm_module *m, char *err, size_t errlen) {
    cvm_module_init(m);
    if (len < HEADER_SIZE) return fail(err, errlen, "file too small for a header");
    if (buf[0] != 0x7F || buf[1] != 'C' || buf[2] != 'V' || buf[3] != 'M')
        return fail(err, errlen, "bad magic (not a .cvm file)");
    if (get16(buf + 4) != CVM_VERSION_MAJOR)
        return fail(err, errlen, "unsupported major version %u", get16(buf + 4));
    if (buf[8] > CVM_PROFILE_SANDBOX) return fail(err, errlen, "unknown profile %u", buf[8]);
    if (buf[9] != 0) return fail(err, errlen, "reserved header byte is nonzero");

    unsigned nsec = get16(buf + 10);
    if ((uint64_t)HEADER_SIZE + (uint64_t)nsec * SECTION_ENTRY > len)
        return fail(err, errlen, "section table outside file");

    const uint8_t *sec[S_COUNT] = { 0 };
    uint64_t seclen[S_COUNT] = { 0 };
    int present[S_COUNT] = { 0 };
    for (unsigned i = 0; i < nsec; i++) {
        const uint8_t *e = buf + HEADER_SIZE + i * SECTION_ENTRY;
        uint32_t flags = get32(e + 4);
        uint64_t off = get64(e + 8), size = get64(e + 16);
        if (off % 16) return fail(err, errlen, "section %.4s: offset not 16-aligned", (const char *)e);
        if (off > len || size > len - off) return fail(err, errlen, "section %.4s: outside file", (const char *)e);
        int which = -1;
        for (int s = 0; s < S_COUNT; s++) if (memcmp(e, section_ids[s], 4) == 0) which = s;
        if (which < 0) {
            if (flags & 1) continue;   /* optional unknown section (e.g. DBUG) */
            return fail(err, errlen, "unknown required section \"%.4s\"", (const char *)e);
        }
        if (present[which]) return fail(err, errlen, "duplicate section %s", section_ids[which]);
        present[which] = 1; sec[which] = buf + off; seclen[which] = size;
    }

    static const uint8_t empty_strs[1] = { 0 };
    rd_ctx c = { sec[S_STRS] ? sec[S_STRS] : empty_strs, sec[S_STRS] ? (size_t)seclen[S_STRS] : 1 };
    if (c.strs_len == 0 || c.strs[0] != 0) return fail(err, errlen, "STRS must start with an empty string");
    int ok = 1;

    m->profile = buf[8];
    m->flags = get32(buf + 12);
    m->extensions = get64(buf + 16);
    m->entry_func = get32(buf + 24);
    m->min_stack = get32(buf + 28); m->min_alloca = get32(buf + 32);
    m->mem_initial = get32(buf + 36); m->mem_max = get32(buf + 40);
    m->name = rd_str(&c, get32(buf + 44), &ok);
    memcpy(m->uuid, buf + 48, 16);

#define TABLE(S, ENTRY, field, count, what) do {                                  \
        if (seclen[S] % (ENTRY)) { cvm_module_free(m); return fail(err, errlen, what " section size"); } \
        m->count = (size_t)(seclen[S] / (ENTRY));                                \
        m->field = calloc(m->count ? m->count : 1, sizeof *m->field);            \
        if (!m->field) { cvm_module_free(m); return fail(err, errlen, "out of memory"); } \
    } while (0)

    /* CODE */
    if (seclen[S_CODE] % 4) { cvm_module_free(m); return fail(err, errlen, "CODE size not a multiple of 4"); }
    m->code_words = (size_t)(seclen[S_CODE] / 4);
    m->code = malloc(m->code_words ? m->code_words * 4 : 4);
    if (!m->code) { cvm_module_free(m); return fail(err, errlen, "out of memory"); }
    for (size_t i = 0; i < m->code_words; i++) m->code[i] = get32(sec[S_CODE] + 4 * i);

    /* FUNC */
    TABLE(S_FUNC, FUNC_ENTRY, funcs, nfuncs, "FUNC");
    for (size_t i = 0; i < m->nfuncs; i++) {
        const uint8_t *p = sec[S_FUNC] + i * FUNC_ENTRY;
        cvm_func *f = &m->funcs[i];
        f->code_offset = get32(p); f->code_words = get32(p + 4);
        f->n_iparams = p[8]; f->n_vparams = p[9]; f->n_iresults = p[10]; f->n_vresults = p[11];
        f->flags = get16(p + 12); f->stack_arg_bytes = get16(p + 14);
        f->name = rd_str(&c, get32(p + 16), &ok); f->hotness = get32(p + 20);
        if ((uint64_t)f->code_offset + f->code_words > m->code_words || f->code_words > CVM_MAX_FUNC_WORDS) {
            cvm_module_free(m); return fail(err, errlen, "function %zu: bad code range", i);
        }
    }
    if (m->entry_func != CVM_NO_ENTRY && m->entry_func >= m->nfuncs) {
        cvm_module_free(m); return fail(err, errlen, "entry function index out of range");
    }

    /* DATA */
    if (sec[S_DATA]) {
        if (seclen[S_DATA] < DATA_HEADER) { cvm_module_free(m); return fail(err, errlen, "DATA too small"); }
        m->data_init = get64(sec[S_DATA]); m->data_total = get64(sec[S_DATA] + 8);
        m->data_align = get32(sec[S_DATA] + 16);
        if (m->data_init != seclen[S_DATA] - DATA_HEADER || m->data_init > m->data_total ||
            m->data_align < 16 || (m->data_align & (m->data_align - 1))) {
            cvm_module_free(m); return fail(err, errlen, "DATA header inconsistent");
        }
        m->data = malloc(m->data_init ? (size_t)m->data_init : 1);
        if (!m->data) { cvm_module_free(m); return fail(err, errlen, "out of memory"); }
        memcpy(m->data, sec[S_DATA] + DATA_HEADER, (size_t)m->data_init);
    }

    /* SYMS */
    TABLE(S_SYMS, SYM_ENTRY, syms, nsyms, "SYMS");
    for (size_t i = 0; i < m->nsyms; i++) {
        const uint8_t *p = sec[S_SYMS] + i * SYM_ENTRY;
        m->syms[i].offset = get64(p); m->syms[i].name = rd_str(&c, get32(p + 8), &ok);
        m->syms[i].flags = get32(p + 12);
        if (m->syms[i].offset > m->data_total) {
            cvm_module_free(m); return fail(err, errlen, "symbol %zu: offset outside data", i);
        }
    }

    /* IMPT */
    TABLE(S_IMPT, IMPORT_ENTRY, imports, nimports, "IMPT");
    for (size_t i = 0; i < m->nimports; i++) {
        const uint8_t *p = sec[S_IMPT] + i * IMPORT_ENTRY;
        cvm_import *im = &m->imports[i];
        im->module = rd_str(&c, get32(p), &ok); im->name = rd_str(&c, get32(p + 4), &ok);
        im->n_iparams = p[8]; im->n_vparams = p[9]; im->n_iresults = p[10]; im->n_vresults = p[11];
        im->flags = get32(p + 12);
    }

    /* EXPT */
    TABLE(S_EXPT, EXPORT_ENTRY, exports, nexports, "EXPT");
    for (size_t i = 0; i < m->nexports; i++) {
        const uint8_t *p = sec[S_EXPT] + i * EXPORT_ENTRY;
        cvm_export *ex = &m->exports[i];
        ex->name = rd_str(&c, get32(p), &ok); ex->kind = get32(p + 4); ex->index = get32(p + 8);
        if ((ex->kind == CVM_EXPORT_FUNC && ex->index >= m->nfuncs) ||
            (ex->kind == CVM_EXPORT_SYM && ex->index >= m->nsyms) || ex->kind > CVM_EXPORT_SYM) {
            cvm_module_free(m); return fail(err, errlen, "export %zu: bad target", i);
        }
    }

    /* RELO */
    TABLE(S_RELO, RELOC_ENTRY, relocs, nrelocs, "RELO");
    for (size_t i = 0; i < m->nrelocs; i++) {
        const uint8_t *p = sec[S_RELO] + i * RELOC_ENTRY;
        cvm_reloc *r = &m->relocs[i];
        r->site = get64(p); r->kind = get32(p + 8); r->target = get32(p + 12);
        if (r->site > m->data_init || m->data_init - r->site < 8 ||
            (r->kind == CVM_RELOC_DATA && r->target >= m->nsyms) ||
            (r->kind == CVM_RELOC_FUNC && r->target >= m->nfuncs) || r->kind > CVM_RELOC_FUNC) {
            cvm_module_free(m); return fail(err, errlen, "relocation %zu: bad site or target", i);
        }
    }
#undef TABLE

    if (!ok) { cvm_module_free(m); return fail(err, errlen, "bad string offset or out of memory"); }
    return 0;
}

/* ── Files ───────────────────────────────────────────────────────────────── */

int cvm_module_load_file(const char *path, cvm_module *m, char *err, size_t errlen) {
    FILE *f = fopen(path, "rb");
    if (!f) return fail(err, errlen, "%s: cannot open", path);
    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (len == cap) {
            cap = cap ? cap * 2 : 65536;
            uint8_t *nb = realloc(buf, cap);
            if (!nb) { free(buf); fclose(f); return fail(err, errlen, "out of memory"); }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) break;
    }
    int bad = ferror(f);
    fclose(f);
    if (bad) { free(buf); return fail(err, errlen, "%s: read error", path); }
    int rc = cvm_module_read(buf, len, m, err, errlen);
    free(buf);
    return rc;
}

int cvm_module_save_file(const char *path, const cvm_module *m, char *err, size_t errlen) {
    uint8_t *buf;
    size_t len;
    if (cvm_module_write(m, &buf, &len, err, errlen) != 0) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) { free(buf); return fail(err, errlen, "%s: cannot create", path); }
    int bad = fwrite(buf, 1, len, f) != len;
    bad |= fclose(f) != 0;
    free(buf);
    return bad ? fail(err, errlen, "%s: write error", path) : 0;
}
