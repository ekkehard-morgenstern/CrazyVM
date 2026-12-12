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
 * test_sandbox.c — the sandbox profile beyond what tests/conf/sandbox.s
 * can express (06-implementation-guide.md §9, "sandbox escape tests"):
 *
 *   - random addresses never reach host memory: every access either hits
 *     committed region memory (and only there) or traps MEM_FAULT, and
 *     host canary buffers stay intact;
 *   - the bookkeeping (cvm_host_ptr) agrees with the page protections;
 *   - instances are isolated; thread slots and heap growth share the
 *     region without overlapping;
 *   - faults that are not ours still reach the previous SIGSEGV handler;
 *   - MEM_FAULT works in nested calls, from host code, and in parallel.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "cvm/asm.h"
#include "cvm/cvm.h"

/* ThreadSanitizer cannot recover from a second SIGSEGV after a siglongjmp
 * out of a signal handler (a 20-line program without any CVM code shows
 * it), and MEM_FAULT is exactly that. Under TSan this test only says so. */
#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define UNDER_TSAN 1
#  endif
#endif
#if defined(__SANITIZE_THREAD__)
#  define UNDER_TSAN 1
#endif

static int failures;
#define FAIL(...) do { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

static const char *const SRC =
    ".profile sandbox\n"
    ".memory 4, 64\n"
    ".import nest = \"t\".\"nest\" iresults=1\n"
    ".import touch = \"t\".\"touch\"\n"
    ".data\n"
    "cell: .quad 0\n"
    ".sym cell export\n"
    ".text\n"
    ".func poke export iparams=2 iresults=1\n    st64 [a0], a1\n    ld64 a0, [a0]\n    ret\n.endfunc\n"
    ".func poke8 export iparams=2 iresults=1\n    st8 [a0 + 3], a1\n    ld8u a0, [a0 + 3]\n    ret\n.endfunc\n"
    ".func vpoke export iparams=1 vparams=1 vresults=1\n    vst [a0], v0\n    vld v0, [a0]\n    ret\n.endfunc\n"
    ".func fill export iparams=3\n    mfill a0, a1, a2\n    ret\n.endfunc\n"
    ".func copy export iparams=3\n    mcopy a0, a1, a2\n    ret\n.endfunc\n"
    ".func xadd export iparams=2 iresults=1\n    aadd.l a0, [a0], a1\n    ret\n.endfunc\n"
    ".func null_load export iresults=1\n    li a0, 0\n    ld64 a0, [a0]\n    ret\n.endfunc\n"
    ".func outer export iresults=1\n    enter 0, {s0}\n    li s0, 100\n    hcall nest\n    add a0, a0, s0\n    ret\n.endfunc\n"
    ".func toucher export\n    enter 0, {}\n    nop\n    hcall touch\n    ret\n.endfunc\n"
    ".func set export iparams=1\n    lga t0, cell\n    st64 [t0], a0\n    ret\n.endfunc\n"
    ".func get export iresults=1\n    lga t0, cell\n    ld64 a0, [t0]\n    ret\n.endfunc\n";

/* host function: call null_load (which faults) from inside a VM call */
static int h_nest(cvm_thread *t, void *ctx) {
    (void)ctx;
    uint32_t f;
    cvm_lookup(cvm_thread_instance(t), "null_load", &f);
    cvm_val r = CVM_I(0);
    cvm_error err;
    cvm_status st = cvm_call(t, f, NULL, 0, &r, 1, &err);
    t->r[0] = st == CVM_TRAPPED ? (uint64_t)err.trap.code : 999;
    return 0;
}

/* host function: dereference the region's null page directly */
static int h_touch(cvm_thread *t, void *ctx) {
    (void)ctx;
    cvm_instance *inst = cvm_thread_instance(t);
    volatile uint8_t *base = (uint8_t *)cvm_host_ptr(inst, 0x10000, 1) - 0x10000;
    (void)base[100];
    return 0;
}

static cvm_program *program(void) {
    cvm_module m;
    cvm_asm_opts ao = { 0 };
    ao.filename = "sandbox.s";
    if (cvm_assemble(SRC, strlen(SRC), &ao, &m) != 0) { FAIL("assembly"); exit(1); }
    cvm_program *p;
    cvm_error err;
    if (cvm_load_module(&m, &p, &err) != CVM_OK) { FAIL("load: %s", err.msg); exit(1); }
    return p;
}

static cvm_instance *instance(cvm_program *p) {
    cvm_linker *lk = cvm_linker_new();
    cvm_linker_define(lk, "t", "nest", ":i", h_nest, NULL, NULL);
    cvm_linker_define(lk, "t", "touch", ":", h_touch, NULL, NULL);
    cvm_instance *inst;
    cvm_error err;
    if (cvm_instantiate(p, lk, NULL, &inst, &err) != CVM_OK) { FAIL("instantiate: %s", err.msg); exit(1); }
    cvm_linker_free(lk);
    return inst;
}

static uint32_t fn(cvm_instance *inst, const char *name) {
    uint32_t f = 0;
    if (cvm_lookup(inst, name, &f) != CVM_OK) FAIL("no function %s", name);
    return f;
}

/* ── Escape fuzzing ──────────────────────────────────────────────────────── */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

/* Addresses near every interesting boundary, with random upper bits. */
static uint64_t pick_addr(const uint64_t *spots, size_t nspots) {
    uint64_t hi = (next() & 3) == 0 ? 0 : next() & 0xFFFFFFFF00000000ull;
    switch (next() % 4) {
    case 0: return next();                                         /* anything */
    case 1: return hi | (uint32_t)next();                          /* anywhere in the region */
    default: {
        uint64_t s = spots[next() % nspots];
        int64_t d = (int64_t)(next() % 64) - 32;
        return hi | (uint32_t)(s + (uint64_t)d);
    }
    }
}

#define NCANARY 4
#define CANARY_SIZE (256 * 1024)

static void test_escape(cvm_program *p) {
    uint8_t *canary[NCANARY];
    for (int i = 0; i < NCANARY; i++) {
        canary[i] = malloc(CANARY_SIZE);
        memset(canary[i], 0xA5 ^ i, CANARY_SIZE);
    }
    cvm_instance *inst = instance(p);
    cvm_thread *t = cvm_thread_new(inst, NULL);
    cvm_error err;

    /* region base: 4 GiB aligned */
    void *host;
    uint64_t vm;
    cvm_lookup_sym(inst, "cell", CVM_LOOKUP_EXPORTS, &host, &vm);
    CHECK((((uintptr_t)host - vm) & 0xFFFFFFFFu) == 0 && vm == 0x10000, "region base is 4 GiB aligned, data at 64 KiB");

    uint64_t msize = cvm_memory_size(inst);
    uint64_t spots[] = { 0, 0x10000, msize, msize - 8, 0xFFFFFFF8, 0x100000000ull - 0x10000,
                         t->stack_lo, t->stack_hi, t->alloca_base, t->alloca_limit, t->slot_lo, 0x80000000 };
    size_t nspots = sizeof spots / sizeof spots[0];

    uint32_t poke = fn(inst, "poke"), poke8 = fn(inst, "poke8"), vpoke = fn(inst, "vpoke"),
             fill = fn(inst, "fill"), copy = fn(inst, "copy"), xadd = fn(inst, "xadd");
    unsigned ok = 0, faults = 0, bad = 0, n = 0;
    for (n = 0; n < 200000 && bad < 10; n++) {
        uint64_t a = pick_addr(spots, nspots), v = next();
        unsigned kind = (unsigned)(next() % 6);
        cvm_val args[3], res = CVM_I(0);
        cvm_status st;
        uint64_t len;
        uint64_t a32 = a & 0xFFFFFFFFu;
        if (kind == 0) {
            args[0] = CVM_I(a); args[1] = CVM_I(v);
            st = cvm_call(t, poke, args, 2, &res, 1, &err);
            len = 8;
            if (st == CVM_OK && res.i64 != v) { bad++; FAIL("poke %" PRIx64 ": read back a different value", a); }
        } else if (kind == 1) {
            args[0] = CVM_I(a); args[1] = CVM_I(v);
            st = cvm_call(t, poke8, args, 2, &res, 1, &err);
            a32 = (a32 + 3) & 0xFFFFFFFFu;
            len = 1;
            if (st == CVM_OK && res.i64 != (v & 0xFF)) { bad++; FAIL("poke8: read back a different value"); }
        } else if (kind == 2) {
            args[0] = CVM_I(a);
            args[1].kind = CVM_V128;
            args[1].v128.l[0] = v; args[1].v128.l[1] = ~v;
            res.kind = CVM_V128;
            st = cvm_call(t, vpoke, args, 2, &res, 1, &err);
            len = 16;
            if (st == CVM_OK && (res.v128.l[0] != v || res.v128.l[1] != ~v)) { bad++; FAIL("vpoke: different value"); }
        } else if (kind == 3) {
            len = next() % 3 == 0 ? next() : next() % 100000;
            args[0] = CVM_I(a); args[1] = CVM_I(v); args[2] = CVM_I(len);
            st = cvm_call(t, fill, args, 3, NULL, 0, &err);
        } else if (kind == 4) {
            uint64_t src = pick_addr(spots, nspots);
            len = next() % 3 == 0 ? next() : next() % 100000;
            args[0] = CVM_I(a); args[1] = CVM_I(src); args[2] = CVM_I(len);
            st = cvm_call(t, copy, args, 3, NULL, 0, &err);
            /* a copy needs both ranges; checked as one condition below */
            if (st == CVM_OK && len && !cvm_host_ptr(inst, src, len)) {
                bad++;
                FAIL("mcopy from %" PRIx64 " to %" PRIx64 " (+%" PRIu64 ") read outside committed memory", src, a, len);
            }
        } else {
            args[0] = CVM_I(a); args[1] = CVM_I(v);
            st = cvm_call(t, xadd, args, 2, &res, 1, &err);
            len = 8;
            if (st == CVM_TRAPPED && err.trap.code == CVM_TRAP_MISALIGNED_ATOMIC) {
                if (!(a & 7)) { bad++; FAIL("aligned atomic reported misaligned"); }
                continue;
            }
        }
        int accessible = len == 0 || cvm_host_ptr(inst, a32, len) != NULL;
        if (st == CVM_OK) {
            ok++;
            if (!accessible) { bad++; FAIL("op %u at %" PRIx64 " (+%" PRIu64 ") succeeded outside committed memory", kind, a, len); }
        } else if (st == CVM_TRAPPED && err.trap.code == CVM_TRAP_MEM_FAULT) {
            faults++;
            if (accessible && kind != 4) { bad++; FAIL("op %u at %" PRIx64 " (+%" PRIu64 ") faulted on committed memory", kind, a, len); }
        } else {
            bad++;
            FAIL("op %u at %" PRIx64 ": unexpected %s", kind, a, err.msg);
        }
    }
    printf("  escape fuzz: %u accesses, %u succeeded, %u faulted\n", n, ok, faults);
    CHECK(ok > 1000 && faults > 1000, "both outcomes are exercised");
    for (int i = 0; i < NCANARY; i++) {
        size_t k = 0;
        while (k < CANARY_SIZE && canary[i][k] == (uint8_t)(0xA5 ^ i)) k++;
        CHECK(k == CANARY_SIZE, "host canary %d intact (first change at %zu)", i, k);
        free(canary[i]);
    }
    cvm_thread_free(t);
    cvm_instance_free(inst);
}

/* ── Isolation, threads and growth ───────────────────────────────────────── */

static void test_isolation(cvm_program *p) {
    cvm_instance *a = instance(p), *b = instance(p);
    cvm_thread *ta = cvm_thread_new(a, NULL), *tb = cvm_thread_new(b, NULL);
    cvm_val v = CVM_I(1234), r = CVM_I(0);
    cvm_call(ta, fn(a, "set"), &v, 1, NULL, 0, NULL);
    cvm_call(tb, fn(b, "get"), NULL, 0, &r, 1, NULL);
    CHECK(r.i64 == 0, "instance b does not see instance a's store");
    cvm_call(ta, fn(a, "get"), NULL, 0, &r, 1, NULL);
    CHECK(r.i64 == 1234, "instance a sees its own store");
    CHECK(cvm_host_ptr(a, 0x10000, 8) != cvm_host_ptr(b, 0x10000, 8), "separate regions");
    cvm_thread_free(ta);
    cvm_thread_free(tb);
    cvm_instance_free(a);
    cvm_instance_free(b);
}

static void test_slots_and_growth(void) {
    /* no mem_max: the heap may grow until it meets the thread slots */
    const char *src = ".profile sandbox\n.func f iresults=1\n    mov a0, sp\n    ret\n.endfunc\n";
    cvm_module m;
    cvm_asm_opts ao = { 0 };
    if (cvm_assemble(src, strlen(src), &ao, &m) != 0) { FAIL("assembly"); return; }
    cvm_program *p;
    cvm_error err;
    if (cvm_load_module(&m, &p, &err) != CVM_OK) { FAIL("load: %s", err.msg); return; }
    cvm_instance *inst;
    if (cvm_instantiate(p, NULL, NULL, &inst, &err) != CVM_OK) { FAIL("instantiate: %s", err.msg); return; }
    cvm_program_free(p);

    /* many small threads: distinct slots, reused after free */
    cvm_thread *th[16];
    for (int i = 0; i < 16; i++) th[i] = cvm_thread_new(inst, NULL);
    int distinct = 1;
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < i; k++)
            if (!th[i] || !th[k] || th[i]->slot_lo == th[k]->slot_lo) distinct = 0;
    CHECK(distinct, "16 threads get 16 slots");
    uint64_t lo5 = th[5]->slot_lo;
    cvm_val r = CVM_I(0);
    CHECK(cvm_call(th[5], 0, NULL, 0, &r, 1, &err) == CVM_OK && r.i64 == th[5]->stack_hi && r.i64 < (1ull << 32),
          "sp is a region offset at the top of the thread's data stack");
    cvm_thread_free(th[5]);
    th[5] = cvm_thread_new(inst, NULL);
    CHECK(th[5] && th[5]->slot_lo == lo5, "a freed slot is reused");

    /* a 1 GiB stack, then grow the heap until it meets the slots */
    cvm_thread_opts big = { 1u << 30, 0, 0 };
    cvm_thread *tb = cvm_thread_new(inst, &big);
    CHECK(tb != NULL, "a thread with a 1 GiB stack");
    uint64_t floor = tb ? tb->slot_lo : 0;
    int64_t g = cvm_memory_grow(inst, 32768);                    /* 2 GiB */
    if (g < 0) {
        printf("  growth test skipped: the host refused to commit 2 GiB\n");
    } else {
        for (uint64_t step = 8192; step; step /= 2)              /* then binary-search the end */
            while (cvm_memory_grow(inst, step) >= 0) {}
        uint64_t size = cvm_memory_size(inst);
        CHECK(size + 65536 <= floor && size + 2 * 65536 > floor,
              "the heap stops one guard page below the lowest slot (size %" PRIx64 ", floor %" PRIx64 ")", size, floor);
        CHECK(cvm_thread_new(inst, NULL) == NULL, "no new slot fits between heap and slots");
        cvm_thread_free(th[3]);
        th[3] = cvm_thread_new(inst, NULL);
        CHECK(th[3] != NULL, "but a freed slot of the same size can be reused");
        CHECK(cvm_host_ptr(inst, size - 8, 8) && !cvm_host_ptr(inst, size - 8, 16), "host_ptr ends at the heap");
    }
    cvm_thread_free(tb);
    for (int i = 0; i < 16; i++) cvm_thread_free(th[i]);
    cvm_instance_free(inst);
}

/* ── Faults: nested, from host code, in parallel ─────────────────────────── */

static void test_faults(cvm_program *p) {
    cvm_instance *inst = instance(p);
    cvm_thread *t = cvm_thread_new(inst, NULL);
    cvm_val r = CVM_I(0);
    cvm_error err;
    CHECK(cvm_call(t, fn(inst, "outer"), NULL, 0, &r, 1, &err) == CVM_OK && r.i64 == 100 + CVM_TRAP_MEM_FAULT,
          "a nested call faults, the outer call continues (%s, %" PRIu64 ")", err.msg, r.i64);
    CHECK(cvm_call(t, fn(inst, "toucher"), NULL, 0, NULL, 0, &err) == CVM_TRAPPED &&
          err.trap.code == CVM_TRAP_MEM_FAULT && err.trap.offset == 2,
          "host code touching the null page: MEM_FAULT at the HCALL (%s)", err.msg);
    cvm_thread_free(t);
    cvm_instance_free(inst);
}

typedef struct job { cvm_instance *inst; int faults, oks; } job;
static void *faulter(void *arg) {
    job *j = arg;
    cvm_thread *t = cvm_thread_new(j->inst, NULL);
    uint32_t nl = fn(j->inst, "null_load"), get = fn(j->inst, "get");
    for (int i = 0; i < 5000; i++) {
        cvm_val r = CVM_I(0);
        cvm_error err;
        if (cvm_call(t, nl, NULL, 0, &r, 1, &err) == CVM_TRAPPED && err.trap.code == CVM_TRAP_MEM_FAULT) j->faults++;
        if (cvm_call(t, get, NULL, 0, &r, 1, &err) == CVM_OK) j->oks++;
    }
    cvm_thread_free(t);
    return NULL;
}

static void test_parallel(cvm_program *p) {
    cvm_instance *inst = instance(p);
    pthread_t th[4];
    job jobs[4];
    for (int i = 0; i < 4; i++) {
        jobs[i] = (job){ inst, 0, 0 };
        pthread_create(&th[i], NULL, faulter, &jobs[i]);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK(jobs[i].faults == 5000 && jobs[i].oks == 5000, "thread %d: %d faults, %d ok", i, jobs[i].faults, jobs[i].oks);
    }
    cvm_instance_free(inst);
}

/* ── Faults that are not ours (forked children) ──────────────────────────── */

static void user_handler(int sig) { (void)sig; _exit(42); }

static int child(int with_user_handler) {
    pid_t pid = fork();
    if (pid == 0) {
        if (with_user_handler) {
            struct sigaction sa;
            memset(&sa, 0, sizeof sa);
            sa.sa_handler = user_handler;
            sigaction(SIGSEGV, &sa, NULL);
        }
        cvm_program *p = program();
        cvm_instance *inst = instance(p);                         /* installs our handler */
        cvm_thread *t = cvm_thread_new(inst, NULL);
        cvm_val r = CVM_I(0);
        cvm_error err;
        if (cvm_call(t, fn(inst, "null_load"), NULL, 0, &r, 1, &err) != CVM_TRAPPED) _exit(3);
        volatile int *np = NULL;
        *np = 1;                                                  /* a genuine crash */
        _exit(4);
    }
    int status;
    waitpid(pid, &status, 0);
    return status;
}

static void test_chaining(void) {
    int st = child(1);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "a fault outside the region reaches the previous handler (status %d)", st);
    st = child(0);
    CHECK(!(WIFEXITED(st) && (WEXITSTATUS(st) == 0 || WEXITSTATUS(st) == 3 || WEXITSTATUS(st) == 4)),
          "a fault outside the region still crashes the process (status %d)", st);
    if (WIFSIGNALED(st)) CHECK(WTERMSIG(st) == SIGSEGV, "by SIGSEGV");
}

int main(void) {
#ifdef __linux__
    /* No core dumps from this test: its children crash on purpose, and a
     * sanitizer build's core can be as large as its shadow memory. */
    prctl(PR_SET_DUMPABLE, 0);
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef UNDER_TSAN
    printf("sandbox: skipped under ThreadSanitizer (no fault recovery by siglongjmp)\n");
    return 0;
#endif
    test_chaining();                  /* first: before this process installs the handler */
    cvm_program *p = program();
    test_escape(p);
    test_isolation(p);
    test_faults(p);
    test_parallel(p);
    cvm_program_free(p);
    test_slots_and_growth();
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("sandbox OK\n");
    return 0;
}
