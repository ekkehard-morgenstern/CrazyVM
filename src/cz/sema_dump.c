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

/* czc --dump-types: the module's interface after semantic analysis. */
#include <stdio.h>

#include "sema.h"

static void put_name(FILE *f, const char *p, uint32_t n) { fprintf(f, "%.*s", (int)n, p); }

static void dump_tag(const cz_tag *g, FILE *f) {
    const char *kw = g->kind == CZ_TY_STRUCT ? "struct" : g->kind == CZ_TY_UNION ? "union" : "enum";
    fprintf(f, "%s ", kw);
    if (g->name) put_name(f, g->name, g->namelen);
    else if (g->hint) { fputc('<', f); put_name(f, g->hint, g->hintlen); fputc('>', f); }
    else fputs("<anonymous>", f);
    if (!g->complete) { fputs(" (incomplete)\n", f); return; }
    if (g->kind == CZ_TY_ENUM) {
        char tb[64];
        cz_type_str(g->under, tb, sizeof tb);
        fprintf(f, " : %s {", tb);
        for (uint32_t i = 0; i < g->nmembers; i++) {
            fputs(i ? ", " : " ", f);
            put_name(f, g->members[i].name, g->members[i].namelen);
            fprintf(f, " = %lld", (long long)g->members[i].offset);
        }
        fputs(" }\n", f);
        return;
    }
    fprintf(f, "  size %llu  align %u%s\n", (unsigned long long)g->size, g->align, g->flexible ? "  flexible" : "");
    for (uint32_t i = 0; i < g->nmembers; i++) {
        const cz_member *m = &g->members[i];
        char tb[256];
        cz_type_str(m->type, tb, sizeof tb);
        fprintf(f, "  +%-4llu ", (unsigned long long)m->offset);
        if (m->is_bit) fprintf(f, "bit %u:%u  ", m->bit_off, m->bit_width);
        if (m->name) put_name(f, m->name, m->namelen);
        else fputs("<unnamed>", f);
        fprintf(f, " : %s\n", tb);
    }
}

void cz_dump_module(const cz_ctx *c, const cz_module *m, FILE *f) {
    (void)c;
    for (size_t i = 0; i < m->ntags; i++) dump_tag(m->tags[i], f);
    for (size_t i = 0; i < m->nglobals; i++) {
        const cz_sym *y = m->globals[i];
        char tb[256];
        cz_type_str(y->type, tb, sizeof tb);
        fprintf(f, "%s ", y->kind == CZ_SYM_FUNC ? "func" : "var");
        put_name(f, y->name, y->namelen);
        fprintf(f, " : %s", tb);
        if (y->has_value) {
            if (y->type->kind == CZ_TY_FLOAT) fprintf(f, " = %.17g", y->fvalue);
            else fprintf(f, " = %lld", (long long)y->value);
        }
        if (y->storage == CZ_ST_STATIC) fputs(" static", f);
        if (y->is_extern) fputs(" extern", f);
        if (y->is_inline) fputs(" inline", f);
        if (y->kind == CZ_SYM_FUNC && !y->defined) fputs(" declared", f);
        if (y->module) { fputs(" import ", f); cz_put_bytes(f, y->module, y->modlen); }
        if (y->attrs & CZ_A_EXPORT) {
            fputs(" export", f);
            if (y->export_name) { fputc(' ', f); cz_put_bytes(f, y->export_name, y->exportlen); }
        }
        if (y->attrs & CZ_A_ENTRY) fputs(" entry", f);
        if (y->attrs & CZ_A_PURE) fputs(" pure", f);
        if (y->attrs & CZ_A_MAY_TRAP) fputs(" may_trap", f);
        if (y->attrs & CZ_A_NOALLOC) fputs(" noalloc", f);
        if (y->attrs & CZ_A_NORETURN) fputs(" noreturn", f);
        if (y->attrs & CZ_A_READONLY) fputs(" readonly", f);
        if (y->align) fprintf(f, " align %u", y->align);
        fputc('\n', f);
    }
    for (size_t i = 0; i < m->npragmas; i++) {
        fputs("pragma ", f);
        cz_put_bytes(f, m->pragmas[i]->tok.v.s.ptr, m->pragmas[i]->tok.v.s.len);
        fputc('\n', f);
    }
}
