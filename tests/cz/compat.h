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

/* Lets the host C compiler read the C-compatible subset of Cz, to check the
 * expected results of tests/cz/run/*.cz (tests/cz/cgtest.sh). Build with
 * -std=gnu2x -funsigned-char -fwrapv. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef int8_t int8;
typedef int16_t int16;
typedef int32_t int32;
typedef int64_t int64;
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;
typedef int64_t isize;
typedef uint64_t usize;
typedef int32_t rune;
#define null ((void *)0)
typedef float float32;
typedef double float64;

/* vector types (08 section 8.9) as GCC vector extensions */
typedef int8_t int8x16 __attribute__((vector_size(16)));
typedef int16_t int16x8 __attribute__((vector_size(16)));
typedef int32_t int32x4 __attribute__((vector_size(16)));
typedef int64_t int64x2 __attribute__((vector_size(16)));
typedef uint8_t uint8x16 __attribute__((vector_size(16)));
typedef uint16_t uint16x8 __attribute__((vector_size(16)));
typedef uint32_t uint32x4 __attribute__((vector_size(16)));
typedef uint64_t uint64x2 __attribute__((vector_size(16)));
typedef float float32x4 __attribute__((vector_size(16)));
typedef double float64x2 __attribute__((vector_size(16)));
typedef uint8_t vec128 __attribute__((vector_size(16)));
