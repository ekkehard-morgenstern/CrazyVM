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

/* Cz compiler: arena, file table, diagnostics. */
#include <stdlib.h>
#include <string.h>

#include "cz.h"

/* ── Arena ───────────────────────────────────────────────────────────────── */

struct cz_block {
    cz_block *next;
    size_t size;
    _Alignas(16) char data[];
};

enum { BLOCK = 64 * 1024 };

static void oom(void) {
    fputs("czc: out of memory\n", stderr);
    abort();
}

void *cz_alloc(cz_arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (n == 0) n = 16;
    if ((size_t)(a->end - a->p) < n) {
        size_t size = n > BLOCK / 4 ? n : BLOCK;    /* big requests get a block of their own */
        cz_block *b = malloc(sizeof *b + size);
        if (!b) oom();
        b->size = size;
        if (size == n && a->head) {                 /* keep the current block's free space */
            b->next = a->head->next;
            a->head->next = b;
            return b->data;
        }
        b->next = a->head;
        a->head = b;
        a->p = b->data;
        a->end = b->data + size;
    }
    void *r = a->p;
    a->p += n;
    return r;
}

char *cz_strndup(cz_arena *a, const char *s, size_t n) {
    char *r = cz_alloc(a, n + 1);
    if (n) memcpy(r, s, n);
    r[n] = 0;
    return r;
}

void cz_arena_free(cz_arena *a) {
    for (cz_block *b = a->head, *nx; b; b = nx) {
        nx = b->next;
        free(b);
    }
    a->head = NULL;
    a->p = a->end = NULL;
}

/* ── Context ─────────────────────────────────────────────────────────────── */

void cz_ctx_init(cz_ctx *c) {
    memset(c, 0, sizeof *c);
    c->diag = stderr;
    c->max_errors = 20;
}

void cz_ctx_free(cz_ctx *c) {
    free(c->files);
    cz_arena_free(&c->arena);
    memset(c, 0, sizeof *c);
}

uint32_t cz_file_id(cz_ctx *c, const char *name, size_t len) {
    for (uint32_t i = 0; i < c->nfiles; i++)
        if (strlen(c->files[i]) == len && memcmp(c->files[i], name, len) == 0) return i;
    if (c->nfiles == c->capfiles) {
        uint32_t cap = c->capfiles ? 2 * c->capfiles : 8;
        char **f = realloc(c->files, cap * sizeof *f);
        if (!f) oom();
        c->files = f;
        c->capfiles = cap;
    }
    c->files[c->nfiles] = cz_strndup(&c->arena, name, len);
    return c->nfiles++;
}

const char *cz_file_name(const cz_ctx *c, uint32_t id) {
    return id < c->nfiles ? c->files[id] : "czc";
}

/* ── Diagnostics ─────────────────────────────────────────────────────────── */

static void vdiag(cz_ctx *c, cz_pos p, const char *kind, const char *fmt, va_list ap) {
    if (!c->diag) return;
    if (p.line) fprintf(c->diag, "%s:%u:%u: %s: ", cz_file_name(c, p.file), p.line, p.col, kind);
    else fprintf(c->diag, "%s: %s: ", cz_file_name(c, p.file), kind);
    vfprintf(c->diag, fmt, ap);
    fputc('\n', c->diag);
}

void cz_error(cz_ctx *c, cz_pos p, const char *fmt, ...) {
    if (c->stop) return;
    if (c->max_errors && c->errors == c->max_errors) {     /* one more than allowed */
        if (c->diag) fprintf(c->diag, "czc: too many errors, stopping\n");
        c->stop = 1;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vdiag(c, p, "error", fmt, ap);
    va_end(ap);
    c->errors++;
}

void cz_warning(cz_ctx *c, cz_pos p, const char *fmt, ...) {
    if (c->stop) return;
    va_list ap;
    va_start(ap, fmt);
    vdiag(c, p, "warning", fmt, ap);
    va_end(ap);
    c->warnings++;
}
