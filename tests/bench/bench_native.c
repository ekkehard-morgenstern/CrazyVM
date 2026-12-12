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

/* The same benchmarks in C, for comparison: bench_native NAME ARG */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

__attribute__((noinline)) static uint64_t fib(uint64_t n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

__attribute__((noinline)) static uint64_t loop(uint64_t n) {
    uint64_t acc = 0;
    for (uint64_t i = 0; i < n; i++) { acc ^= i * i; acc += i; }
    return acc;
}

static unsigned char flags[10000000];
__attribute__((noinline)) static uint64_t sieve(uint64_t n) {
    uint64_t count = 0;
    memset(flags, 0, n);
    for (uint64_t i = 2; i < n; i++) {
        if (flags[i]) continue;
        count++;
        for (uint64_t j = i * i; j < n; j += i) flags[j] = 1;
    }
    return count;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    uint64_t n = strtoull(argv[2], NULL, 0), r;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!strcmp(argv[1], "fib")) r = fib(n);
    else if (!strcmp(argv[1], "loop")) r = loop(n);
    else r = sieve(n);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("%llu\n", (unsigned long long)r);
    fprintf(stderr, "native: %.3f ms\n", (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6);
    return 0;
}
