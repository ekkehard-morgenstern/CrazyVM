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
 * cvm-run — run a CVM-64 module with the tier-0 interpreter or the JIT.
 *
 *   cvm-run [-f FUNC] [-t] [--jit] [--auto-poll] [--profile native|sandbox] PROG.cvm|PROG.s [ARG...]
 *
 *   -f FUNC       call this function (by name) instead of the module's entry
 *   -t            print the run time to stderr
 *   --jit         compile with the template JIT instead of interpreting
 *   --auto-poll   force auto-poll; Ctrl-C then interrupts any loop
 *   --profile P   run in memory profile P, whatever the module says
 *   ARG           integers (decimal, 0x hex) or floats (with '.', 'e', inf,
 *                 nan); the count must match the function's signature
 *
 * Results are printed one per line (integers as signed decimal, FP/vector
 * results as doubles). The exit status is the low 8 bits of the first
 * integer result, 0 without one, 128 + code after a trap, 2 on errors.
 * The host functions are the standard library of cvm.h.
 */
#define _POSIX_C_SOURCE 200809L   /* clock_gettime, sigaction */
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cvm/asm.h"
#include "cvm/cvm.h"

static cvm_instance *volatile running;

static void on_sigint(int sig) {
    (void)sig;
    if (running) cvm_instance_interrupt(running);    /* async-signal-safe: one atomic store */
}

static void usage(void) {
    fprintf(stderr, "usage: cvm-run [-f FUNC] [-t] [--jit] [--auto-poll] [--profile native|sandbox] PROG.cvm|PROG.s [ARG...]\n");
    exit(2);
}

static char *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    char *buf = malloc(cap);
    while (buf) {
        n += fread(buf + n, 1, cap - n - 1, f);
        if (n < cap - 1) break;
        char *nb = realloc(buf, cap *= 2);
        if (!nb) { free(buf); buf = NULL; }
        else buf = nb;
    }
    fclose(f);
    if (buf) buf[n] = '\0';
    *len = n;
    return buf;
}

static int parse_arg(const char *s, cvm_val *v) {
    char *end;
    const char *d = s[0] == '-' || s[0] == '+' ? s + 1 : s;
    int hex = d[0] == '0' && (d[1] == 'x' || d[1] == 'X');
    if (!hex && strpbrk(d, ".eEin")) *v = CVM_D(strtod(s, &end));        /* 1.5, 1e3, inf, nan */
    else if (s[0] == '-') *v = CVM_I((uint64_t)strtoll(s, &end, 0));
    else *v = CVM_I(strtoull(s, &end, 0));
    return *end == '\0' && end != s;
}

int main(int argc, char **argv) {
    const char *fname = NULL, *path = NULL;
    int timing = 0, auto_poll = 0, argi = 1, profile = -1, jit = 0;
    for (; argi < argc; argi++) {
        if (strcmp(argv[argi], "-f") == 0 && argi + 1 < argc) fname = argv[++argi];
        else if (strcmp(argv[argi], "-t") == 0) timing = 1;
        else if (strcmp(argv[argi], "--auto-poll") == 0) auto_poll = 1;
        else if (strcmp(argv[argi], "--jit") == 0) jit = 1;
        else if (strcmp(argv[argi], "--profile") == 0 && argi + 1 < argc) {
            const char *pn = argv[++argi];
            if (!strcmp(pn, "native")) profile = CVM_PROFILE_NATIVE;
            else if (!strcmp(pn, "sandbox")) profile = CVM_PROFILE_SANDBOX;
            else usage();
        }
        else if (argv[argi][0] == '-' && argv[argi][1]) usage();
        else { path = argv[argi++]; break; }
    }
    if (!path) usage();

    cvm_error err;
    cvm_program *prog;
    cvm_module m;
    size_t plen = strlen(path);
    if (plen > 2 && strcmp(path + plen - 2, ".s") == 0) {
        size_t len;
        char *src = read_all(path, &len);
        if (!src) { fprintf(stderr, "cvm-run: cannot read %s\n", path); return 2; }
        cvm_asm_opts ao = { 0 };
        ao.filename = path;
        int errors = cvm_assemble(src, len, &ao, &m);
        free(src);
        if (errors) return 2;
    } else {
        char msg[256];
        if (cvm_module_load_file(path, &m, msg, sizeof msg) != 0) { fprintf(stderr, "cvm-run: %s: %s\n", path, msg); return 2; }
    }
    if (profile >= 0) m.profile = (uint8_t)profile;
    if (cvm_load_module(&m, &prog, &err) != CVM_OK) { fprintf(stderr, "cvm-run: %s: %s\n", path, err.msg); return 2; }

    cvm_linker *lk = cvm_linker_new();
    if (!lk || cvm_linker_define_stdlib(lk, NULL, NULL) != CVM_OK) { fprintf(stderr, "cvm-run: out of memory\n"); return 2; }
    cvm_config cfg = { 0 };
    cfg.force_auto_poll = auto_poll;
    if (jit) cfg.aot = CVM_AOT_JIT;
    cvm_instance *inst;
    cvm_status st = cvm_instantiate(prog, lk, &cfg, &inst, &err);
    cvm_linker_free(lk);
    cvm_program_free(prog);
    if (st != CVM_OK) { fprintf(stderr, "cvm-run: %s: %s\n", path, err.msg); return 2; }
    const cvm_module *mod = cvm_instance_module(inst);

    uint32_t func = mod->entry_func;
    if (fname) {
        if (cvm_lookup_ex(inst, fname, CVM_LOOKUP_ANY, &func) != CVM_OK) {
            fprintf(stderr, "cvm-run: no function '%s'\n", fname);
            return 2;
        }
    } else if (func == CVM_NO_ENTRY) {
        fprintf(stderr, "cvm-run: the module has no entry function; use -f FUNC\n");
        return 2;
    }

    cvm_val args[64], res[4];
    size_t nargs = 0, nres = 0;
    for (; argi < argc; argi++) {
        if (nargs == 64) { fprintf(stderr, "cvm-run: too many arguments\n"); return 2; }
        if (!parse_arg(argv[argi], &args[nargs++])) { fprintf(stderr, "cvm-run: bad argument '%s'\n", argv[argi]); return 2; }
    }
    const cvm_func *f = &mod->funcs[func];
    for (unsigned i = 0; i < f->n_iresults && nres < 4; i++) res[nres++] = CVM_I(0);
    for (unsigned i = 0; i < f->n_vresults && nres < 4; i++) res[nres++] = CVM_D(0);

    cvm_thread *t = cvm_thread_new(inst, NULL);
    if (!t) { fprintf(stderr, "cvm-run: out of memory\n"); return 2; }
    running = inst;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    st = cvm_call(t, func, args, nargs, res, nres, &err);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    running = NULL;
    fflush(stdout);

    int status = 0;
    if (st == CVM_OK) {
        for (size_t i = 0; i < nres; i++) {
            if (res[i].kind == CVM_I64) printf("%" PRId64 "\n", (int64_t)res[i].i64);
            else printf("%.17g\n", res[i].f64);
        }
        if (nres && res[0].kind == CVM_I64) status = (int)(res[0].i64 & 0xFF);
    } else {
        fprintf(stderr, "cvm-run: %s\n", err.msg);
        status = st == CVM_TRAPPED ? 128 + err.trap.code : 2;
    }
    if (timing)
        fprintf(stderr, "cvm-run: %.3f ms\n",
                (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6);
    cvm_thread_free(t);
    cvm_instance_free(inst);
    return status;
}
