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

/* test_czmt.c — Cz atomics on real threads. Usage: test_czmt FILE.s [--jit] */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/cvm.h"

#define NT 4
static cvm_instance *inst;
static int failures;

static uint32_t fn(const char *name) {
    uint32_t f;
    if (cvm_lookup_ex(inst, name, CVM_LOOKUP_ANY, &f) != CVM_OK) { fprintf(stderr, "no function %s\n", name); exit(2); }
    return f;
}

typedef struct { uint32_t f; int64_t arg; int rc; } job;

static void *run(void *p) {
    job *j = p;
    cvm_thread *t = cvm_thread_new(inst, NULL);
    cvm_val a = CVM_I(j->arg);
    cvm_error err;
    j->rc = cvm_call(t, j->f, &a, 1, NULL, 0, &err);
    cvm_thread_free(t);
    return NULL;
}

static void par(const char *name, int64_t arg_or_thread, int per_thread) {
    pthread_t th[NT];
    job jobs[NT];
    for (int i = 0; i < NT; i++) {
        jobs[i] = (job){ fn(name), per_thread ? i : arg_or_thread, -1 };
        pthread_create(&th[i], NULL, run, &jobs[i]);
    }
    for (int i = 0; i < NT; i++) {
        pthread_join(th[i], NULL);
        if (jobs[i].rc != CVM_OK) { failures++; fprintf(stderr, "FAIL: %s on thread %d: status %d\n", name, i, jobs[i].rc); }
    }
}

static int64_t get(const char *name) {
    cvm_thread *t = cvm_thread_new(inst, NULL);
    cvm_val r = CVM_I(0);
    cvm_error err;
    cvm_call(t, fn(name), NULL, 0, &r, 1, &err);
    cvm_thread_free(t);
    return r.i64;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *src = malloc((size_t)n + 1);
    if (fread(src, 1, (size_t)n, f) != (size_t)n) return 2;
    fclose(f);
    cvm_module m;
    cvm_asm_opts ao = { 0 };
    ao.filename = argv[1];
    if (cvm_assemble(src, (size_t)n, &ao, &m) != 0) return 2;
    cvm_program *p;
    cvm_error err;
    if (cvm_load_module(&m, &p, &err) != CVM_OK) { fprintf(stderr, "%s\n", err.msg); return 2; }
    cvm_config cfg = { 0 };
    if (argc > 2 && strcmp(argv[2], "--jit") == 0) cfg.aot = CVM_AOT_JIT;
    if (cvm_instantiate(p, NULL, &cfg, &inst, &err) != CVM_OK) { fprintf(stderr, "%s\n", err.msg); return 2; }

    par("t_add", 200000, 0);
    if (get("t_counter") != NT * 200000) { failures++; fprintf(stderr, "FAIL: counter %lld\n", (long long)get("t_counter")); }
    par("t_locked", 50000, 0);
    if (get("t_guarded") != NT * 50000) { failures++; fprintf(stderr, "FAIL: guarded %lld\n", (long long)get("t_guarded")); }
    par("t_bits", 0, 1);
    if (get("t_mask") != (1 << NT) - 1) { failures++; fprintf(stderr, "FAIL: mask %lld\n", (long long)get("t_mask")); }
    if (failures) return 1;
    printf("czmt OK%s\n", argc > 2 ? " (jit)" : "");
    return 0;
}
