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

/* Cz code generation (08-language.md §9, §10, milestone 4): typed tree to
 * CVM-64 assembly text (07-assembly-language.md).
 *
 *   cz_module m;
 *   if (cz_check(&c, unit, &m)) cz_codegen(&c, unit, &m, stdout);
 *
 * Version 1 is a tree walk. Expressions are evaluated into temporary
 * registers; scalar locals whose address is not taken live in s0-s5, the
 * rest in the frame. Floating point, strings as values, bit-fields and
 * structs passed or returned by value are reported as "not supported yet". */
#ifndef CZ_CG_H
#define CZ_CG_H

#include "sema.h"

/* Writes the module as assembly. Returns false (after messages) if
 * something is not supported yet. */
bool cz_codegen(cz_ctx *c, cz_node *unit, cz_module *m, FILE *out);

#endif
