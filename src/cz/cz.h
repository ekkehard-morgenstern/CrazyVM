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

/* Cz compiler: what all stages share (08-language.md §10).
 *
 * A cz_ctx is one compilation: an arena that owns source text, decoded
 * literals and (later) AST nodes; the table of file names that positions
 * refer to; and the diagnostics counters. Nothing is freed before the
 * context is. */
#ifndef CZ_CZ_H
#define CZ_CZ_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ── Arena ───────────────────────────────────────────────────────────────── */

typedef struct cz_block cz_block;
typedef struct cz_arena {
    cz_block *head;
    char *p, *end;          /* free space in the current block */
} cz_arena;

void *cz_alloc(cz_arena *a, size_t n);                       /* 16-aligned; aborts when out of memory */
char *cz_strndup(cz_arena *a, const char *s, size_t n);      /* NUL-terminated copy */
void cz_arena_free(cz_arena *a);

/* ── Positions and diagnostics ───────────────────────────────────────────── */

/* A source position: file (index into the context's file table), line and
 * column, both counted from 1. Columns count code points, so a tab or an
 * "é" is one column. Line 0 means "the file as a whole". */
typedef struct cz_pos {
    uint32_t file, line, col;
} cz_pos;

typedef struct cz_ctx {
    cz_arena arena;
    char **files;           /* file names, interned (cz_file_id) */
    uint32_t nfiles, capfiles;
    FILE *diag;             /* where messages go; NULL: count them only */
    unsigned errors, warnings;
    unsigned max_errors;    /* report at most this many, then stop (0: no limit) */
    int stop;               /* set when one more error comes: stages finish early */
} cz_ctx;

void cz_ctx_init(cz_ctx *c);                 /* diag = stderr, max_errors = 20 */
void cz_ctx_free(cz_ctx *c);

uint32_t cz_file_id(cz_ctx *c, const char *name, size_t len);
const char *cz_file_name(const cz_ctx *c, uint32_t id);

#if defined(__GNUC__)
#define CZ_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define CZ_PRINTF(f, a)
#endif

/* "file:line:col: error: message", as GCC writes them, so editors can jump
 * to the position. */
void cz_error(cz_ctx *c, cz_pos p, const char *fmt, ...) CZ_PRINTF(3, 4);
void cz_warning(cz_ctx *c, cz_pos p, const char *fmt, ...) CZ_PRINTF(3, 4);

#endif
