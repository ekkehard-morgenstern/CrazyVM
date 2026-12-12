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

/* Random float formatting for lib/sb.cz (milestone 6).
 *
 *   gen_czfmt SEED COUNT PROG.cz EXPECTED.txt
 *
 * writes a Cz program that formats COUNT random values with sb_put_f64 and the output the host's printf
 * gives for the same values and digit counts. tests/cz/libfmt.sh compares them. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }

int main(int argc, char **argv) {
    if (argc < 5) return 2;
    rs = strtoull(argv[1], 0, 10) * 0x9E3779B97F4A7C15ull + 1;
    int n = atoi(argv[2]);
    FILE *cz = fopen(argv[3], "w"), *ex = fopen(argv[4], "w");
    if (!cz || !ex) return 2;
    fprintf(cz, "import \"std.cz\";\n"
                "static void p(float64 v, uint32 d) { char b[64]; struct Builder s; sb_init(&s, b, sizeof b); sb_put_f64(&s, v, d); sb_putc(&s, 10); io_write(1, sb_str(&s)); }\n"
                "[[entry]] void main(void) {\n");
    for (int i = 0; i < n; i++) {
        static const int mag[] = { 0, 1, 2, 3, 5, 8, 12 };
        double v = (double)(rnd() >> 11) / 9007199254740992.0 * pow(10, mag[rnd() % 7]);
        if (rnd() % 3 == 0) { double k = pow(10, (int)(rnd() % 5)); v = floor(v * k + 0.5) / k; }   /* short decimals */
        if (rnd() % 3 == 0) v = -v;
        int d = (int)(rnd() % 7);
        char lit[64];
        snprintf(lit, sizeof lit, "%.17g", v);
        if (!strpbrk(lit, ".e")) strcat(lit, ".0");              /* "-0" would be an integer */
        fprintf(cz, "    p(%s, %d);\n", lit, d);
        fprintf(ex, "%.*f\n", d, v);
    }
    fprintf(cz, "}\n");
    fclose(cz);
    fclose(ex);
    return 0;
}
