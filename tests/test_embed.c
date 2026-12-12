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
 * test_embed.c — tests for the embedding API (include/cvm/cvm.h).
 *
 * The calling convention and trap behaviour are covered by the cvm-test
 * files in tests/conf; this file covers what only C code can see: error
 * statuses and messages, lifetimes (program/linker freed before the
 * instance), isolation of instances, thread defaults, poll callbacks and
 * concurrent use.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cvm/asm.h"
#include "cvm/cvm.h"

static int failures;
#define FAIL(...) do { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

static int assemble(const char *src, cvm_module *m) {
    cvm_asm_opts ao = { 0 };
    ao.filename = "test.s";
    if (cvm_assemble(src, strlen(src), &ao, m) != 0) { FAIL("source does not assemble"); return -1; }
    return 0;
}

static cvm_program *load_src(const char *src) {
    cvm_module m;
    if (assemble(src, &m)) return NULL;
    cvm_program *p;
    cvm_error err;
    if (cvm_load_module(&m, &p, &err) != CVM_OK) { FAIL("load: %s", err.msg); return NULL; }
    return p;
}

static const char *const SRC =
    ".module api\n"
    ".import write = \"libc\".\"write\" iparams=3 iresults=1\n"
    ".import twice = \"host\".\"twice\" iparams=1 iresults=1\n"
    ".data\n"
    "counter: .quad 0\n"
    "text:    .ascii \"ok\\n\"\n"
    ".sym counter export\n"
    ".sym text\n"
    ".text\n"
    ".func bump export iresults=1\n"
    "    lga t0, counter\n    ld64 a0, [t0]\n    addi a0, a0, 1\n    st64 [t0], a0\n    ret\n.endfunc\n"
    ".func say export iresults=1\n"
    "    enter 0, {}\n    li a0, 1\n    lga a1, text\n    li a2, 3\n    hcall write\n    ret\n.endfunc\n"
    ".func quad export iparams=1 iresults=1\n"
    "    enter 0, {}\n    hcall twice\n    hcall twice\n    ret\n.endfunc\n"
    ".func divide export iparams=2 iresults=1\n    div a0, a0, a1\n    ret\n.endfunc\n"
    ".func fib export iparams=1 iresults=1\n"
    "    blti a0, 2, .b\n    enter 0, {s0, s1}\n    mov s0, a0\n    addi a0, s0, -1\n    call fib\n"
    "    mov s1, a0\n    addi a0, s0, -2\n    call fib\n    add a0, a0, s1\n    ret\n.b:\n    ret\n.endfunc\n"
    ".func deep\n    enter 16, {}\n    call deep\n    ret\n.endfunc\n"
    ".func hidden iresults=1\n    li a0, 5\n    ret\n.endfunc\n"
    /* the 9th FP argument is an f32 on the stack */
    ".func f9 vparams=9 vresults=1 stackargs=8\n"
    "    argp t0, 0\n    fld.s v8, [t0]\n    fadd.s v0, v0, v8\n    ret\n.endfunc\n"
    /* 16 stack slots */
    ".func many iparams=22 iresults=1 stackargs=128\n"
    "    argp t0, 0\n    ld64 a0, [t0 + 120]\n    ret\n.endfunc\n"
    ".func spin iparams=1 iresults=1\n    li t0, 0\n.l:\n    addi t0, t0, 1\n    poll\n    blt t0, a0, .l\n    mov a0, t0\n    ret\n.endfunc\n";

static int h_twice(cvm_thread *t, void *ctx) { (void)ctx; t->r[0] *= 2; return 0; }

typedef struct sink { char buf[64]; size_t n; } sink;
static int64_t to_sink(void *ctx, int fd, const void *data, size_t len) {
    sink *s = ctx;
    (void)fd;
    if (s->n + len > sizeof s->buf) return -1;
    memcpy(s->buf + s->n, data, len);
    s->n += len;
    return (int64_t)len;
}

static cvm_linker *std_linker(sink *s) {
    cvm_linker *lk = cvm_linker_new();
    CHECK(cvm_linker_define_stdlib(lk, to_sink, s) == CVM_OK, "define_stdlib");
    CHECK(cvm_linker_define(lk, "host", "twice", "i:i", h_twice, NULL, NULL) == CVM_OK, "define twice");
    return lk;
}

static uint32_t func_of(cvm_instance *inst, const char *name) {
    uint32_t f = 0;
    if (cvm_lookup_ex(inst, name, CVM_LOOKUP_ANY, &f) != CVM_OK) FAIL("no function %s", name);
    return f;
}

/* ── Loading ─────────────────────────────────────────────────────────────── */

static void test_load(void) {
    cvm_program *p;
    cvm_error err;
    CHECK(cvm_load("garbage", 7, &p, &err) == CVM_ERR_FORMAT && err.status == CVM_ERR_FORMAT && p == NULL,
          "garbage is FORMAT (%s)", err.msg);
    CHECK(cvm_load_file("/nonexistent/x.cvm", &p, &err) == CVM_ERR_IO && strstr(err.msg, "/nonexistent/x.cvm"),
          "missing file is IO (%s)", err.msg);

    /* a real image, whole and truncated */
    cvm_module m;
    if (assemble(SRC, &m)) return;
    uint8_t *img;
    size_t len;
    char msg[256];
    CHECK(cvm_module_write(&m, &img, &len, msg, sizeof msg) == 0, "write image: %s", msg);
    cvm_module_free(&m);
    CHECK(cvm_load(img, len, &p, &err) == CVM_OK && err.status == CVM_OK, "load image: %s", err.msg);
    CHECK(cvm_program_module(p)->nfuncs == 10, "program module");
    cvm_program_free(p);
    /* Every cut into the header, the section table or a section must be
     * rejected; the alignment padding after the last section carries no data. */
    size_t end = 64, nsec = (size_t)(img[10] | img[11] << 8);
    for (size_t i = 0; i < nsec; i++) {
        uint64_t off, size;
        memcpy(&off, img + 64 + 24 * i + 8, 8);
        memcpy(&size, img + 64 + 24 * i + 16, 8);
        if (off + size > end) end = (size_t)(off + size);
    }
    CHECK(end <= len && len - end < 16, "only padding follows the last section");
    size_t bad = 0;
    for (size_t cut = 0; cut < end; cut++) {
        if (cvm_load(img, cut, &p, &err) == CVM_OK) {
            bad++;
            fprintf(stderr, "  truncated to %zu of %zu bytes: loads\n", cut, len);
            cvm_program_free(p);
        } else if (err.status != CVM_ERR_FORMAT || !err.msg[0]) {
            bad++;
            fprintf(stderr, "  truncated to %zu of %zu bytes: %s %s\n", cut, len, cvm_status_name(err.status), err.msg);
        }
    }
    CHECK(bad == 0, "every truncation of the image is rejected as FORMAT (%zu not)", bad);
    for (size_t cut = end; cut < len; cut++) {
        CHECK(cvm_load(img, cut, &p, &err) == CVM_OK, "cutting padding only (%zu bytes) still loads", cut);
        if (err.status == CVM_OK) cvm_program_free(p);
    }
    free(img);

    /* verification errors carry the function and the offset */
    if (assemble(".func ok\n    ret\n.endfunc\n.func bad\n    nop\n    li s1, 1\n    ret\n.endfunc\n", &m)) return;
    CHECK(cvm_load_module(&m, &p, &err) == CVM_ERR_VERIFY && err.trap.func == 1 && err.trap.offset == 1 &&
          strstr(err.msg, "function 'bad' +0001"), "verify error location (%s)", err.msg);
    CHECK(m.nfuncs == 0 && m.code == NULL, "cvm_load_module empties the module also on failure");
}

/* ── Linking and instantiation ───────────────────────────────────────────── */

static void test_link(void) {
    cvm_error err;
    cvm_linker *lk = cvm_linker_new();
    CHECK(cvm_linker_define(lk, "m", "f", "ix:", h_twice, NULL, &err) == CVM_ERR_ARGS, "bad signature letter");
    CHECK(cvm_linker_define(lk, "m", "f", "ii", h_twice, NULL, &err) == CVM_ERR_ARGS, "signature without ':'");
    CHECK(cvm_linker_define(lk, "m", "f", "i:i:", h_twice, NULL, &err) == CVM_ERR_ARGS, "two ':'");
    CHECK(cvm_linker_define(lk, "m", "f", NULL, NULL, NULL, &err) == CVM_ERR_ARGS, "NULL function");
    CHECK(cvm_linker_define(lk, "m", "f", ":", h_twice, NULL, &err) == CVM_OK, "define");
    CHECK(cvm_linker_define(lk, "m", "f", ":", h_twice, NULL, &err) == CVM_ERR_EXISTS &&
          strstr(err.msg, "\"m\".\"f\" is already defined"), "duplicate (%s)", err.msg);
    cvm_linker_free(lk);

    cvm_program *p = load_src(SRC);
    if (!p) return;
    cvm_instance *inst;
    CHECK(cvm_instantiate(p, NULL, NULL, &inst, &err) == CVM_ERR_LINK && inst == NULL &&
          strstr(err.msg, "unresolved import \"libc\".\"write\""), "no linker (%s)", err.msg);

    lk = cvm_linker_new();
    cvm_linker_define_stdlib(lk, NULL, NULL);
    cvm_linker_define(lk, "host", "twice", "ii:i", h_twice, NULL, NULL);
    CHECK(cvm_instantiate(p, lk, NULL, &inst, &err) == CVM_ERR_LINK &&
          strstr(err.msg, "\"host\".\"twice\" is declared as \"i:i\" but the host function is \"ii:i\""),
          "signature mismatch (%s)", err.msg);
    cvm_linker_free(lk);

    lk = cvm_linker_new();
    cvm_linker_define_stdlib(lk, NULL, NULL);
    cvm_linker_define(lk, "host", "twice", NULL, h_twice, NULL, NULL);
    CHECK(cvm_instantiate(p, lk, NULL, &inst, &err) == CVM_OK, "NULL signature accepts any (%s)", err.msg);
    cvm_instance_free(inst);
    cvm_linker_free(lk);
    cvm_program_free(p);

    cvm_module m;
    if (assemble(".profile sandbox\n.memory 4, 2\n.func f\n    ret\n.endfunc\n", &m)) return;
    if (cvm_load_module(&m, &p, &err) == CVM_OK) {
        CHECK(cvm_instantiate(p, NULL, NULL, &inst, &err) == CVM_ERR_FORMAT && strstr(err.msg, "exceeds mem_max"),
              "impossible memory request is FORMAT (%s)", err.msg);
        cvm_program_free(p);
    } else {
        FAIL("sandbox module does not load: %s", err.msg);
    }
}

/* Program and linker may go away as soon as the instance exists. */
static void test_lifetimes(void) {
    sink s = { { 0 }, 0 };
    cvm_program *p = load_src(SRC);
    if (!p) return;
    cvm_linker *lk = std_linker(&s);
    cvm_instance *a, *b;
    cvm_error err;
    CHECK(cvm_instantiate(p, lk, NULL, &a, &err) == CVM_OK, "instance a: %s", err.msg);
    CHECK(cvm_instantiate(p, lk, NULL, &b, &err) == CVM_OK, "instance b: %s", err.msg);
    cvm_linker_free(lk);
    cvm_program_free(p);

    cvm_thread *ta = cvm_thread_new(a, NULL), *tb = cvm_thread_new(b, NULL);
    cvm_val r = CVM_I(0);
    for (int i = 0; i < 3; i++) cvm_call(ta, func_of(a, "bump"), NULL, 0, &r, 1, &err);
    CHECK(r.i64 == 3, "instance a counted to 3");
    cvm_call(tb, func_of(b, "bump"), NULL, 0, &r, 1, &err);
    CHECK(r.i64 == 1, "instance b has its own data (%" PRIu64 ")", r.i64);

    CHECK(cvm_call(ta, func_of(a, "say"), NULL, 0, &r, 1, &err) == CVM_OK && r.i64 == 3 && s.n == 3 &&
          memcmp(s.buf, "ok\n", 3) == 0, "stdlib writer after the linker is gone (%s)", err.msg);
    cvm_val x = CVM_I(5);
    CHECK(cvm_call(tb, func_of(b, "quad"), &x, 1, &r, 1, &err) == CVM_OK && r.i64 == 20, "host function ctx");

    /* lookups */
    uint32_t f;
    CHECK(cvm_lookup(a, "fib", &f) == CVM_OK && f == func_of(a, "fib"), "lookup export");
    CHECK(cvm_lookup(a, "hidden", &f) == CVM_ERR_NOT_FOUND, "unexported function not found by cvm_lookup");
    CHECK(cvm_lookup_ex(a, "hidden", CVM_LOOKUP_ANY, &f) == CVM_OK, "CVM_LOOKUP_ANY finds it");
    void *host;
    uint64_t vm;
    CHECK(cvm_lookup_sym(a, "counter", CVM_LOOKUP_EXPORTS, &host, &vm) == CVM_OK && *(uint64_t *)host == 3 &&
          cvm_host_ptr(a, vm, 8) == host, "exported symbol");
    CHECK(cvm_lookup_sym(a, "text", CVM_LOOKUP_EXPORTS, &host, NULL) == CVM_ERR_NOT_FOUND, "unexported symbol");
    CHECK(cvm_lookup_sym(a, "text", CVM_LOOKUP_ANY, &host, NULL) == CVM_OK && memcmp(host, "ok\n", 3) == 0, "any symbol");
    CHECK(cvm_host_ptr(a, 0, 1) == NULL && cvm_host_ptr(a, UINT64_MAX, 2) == NULL, "host_ptr rejects null and wraparound");
    CHECK(cvm_instance_module(a)->nfuncs == 10 && cvm_thread_instance(ta) == a, "accessors");

    cvm_thread_free(ta);
    cvm_thread_free(tb);
    cvm_instance_free(a);
    cvm_instance_free(b);
}

/* ── Calls ───────────────────────────────────────────────────────────────── */

static void test_calls(void) {
    sink s = { { 0 }, 0 };
    cvm_program *p = load_src(SRC);
    if (!p) return;
    cvm_linker *lk = std_linker(&s);
    cvm_instance *inst;
    cvm_error err;
    cvm_config cfg = { 0 };
    cfg.thread.max_frames = 100;
    cfg.thread.stack_bytes = 4096;
    if (cvm_instantiate(p, lk, &cfg, &inst, &err) != CVM_OK) { FAIL("instantiate: %s", err.msg); return; }
    cvm_linker_free(lk);
    cvm_program_free(p);
    cvm_thread *t = cvm_thread_new(inst, NULL);
    uint32_t divide = func_of(inst, "divide");
    cvm_val args[24], r[2];

    /* argument checking runs nothing */
    args[0] = CVM_I(1);
    r[0] = CVM_I(0);
    CHECK(cvm_call(t, divide, args, 1, r, 1, &err) == CVM_ERR_ARGS &&
          strstr(err.msg, "divide takes 2 integer and 0 FP/vector arguments, got 1 and 0"), "too few (%s)", err.msg);
    args[1] = CVM_D(2.0);
    CHECK(cvm_call(t, divide, args, 2, r, 1, &err) == CVM_ERR_ARGS, "wrong kind");
    args[1] = CVM_I(2);
    args[1].kind = (cvm_kind)9;
    CHECK(cvm_call(t, divide, args, 2, r, 1, &err) == CVM_ERR_ARGS && strstr(err.msg, "invalid kind"), "invalid kind");
    args[1] = CVM_I(2);
    r[0] = CVM_D(0);
    CHECK(cvm_call(t, divide, args, 2, r, 1, &err) == CVM_ERR_ARGS && strstr(err.msg, "results"), "result kind");
    CHECK(cvm_call(t, 9999, NULL, 0, NULL, 0, &err) == CVM_ERR_NOT_FOUND, "bad function index");
    CHECK(cvm_call(t, divide, args, 2, NULL, 0, &err) == CVM_OK, "results may be ignored");
    r[0] = CVM_I(0);
    CHECK(cvm_call(t, divide, args, 2, r, 1, NULL) == CVM_OK && r[0].i64 == 0, "err may be NULL");
    args[0] = CVM_I(9);
    CHECK(cvm_call(t, divide, args, 2, r, 1, &err) == CVM_OK && r[0].i64 == 4 && err.status == CVM_OK, "9/2");

    /* a trap: message, location, and the caller's s0..s5 and sp survive */
    t->r[9] = 0x5555;
    t->r[14] = 0xEEEE;
    uint64_t sp = t->r[15];
    args[1] = CVM_I(0);
    CHECK(cvm_call(t, divide, args, 2, r, 1, &err) == CVM_TRAPPED && err.trap.code == CVM_TRAP_DIV_ZERO &&
          err.trap.func == divide && err.trap.offset == 0 && strcmp(err.msg, "trap DIV_ZERO in divide +0000") == 0,
          "trap report (%s)", err.msg);
    CHECK(t->r[9] == 0x5555 && t->r[14] == 0xEEEE && t->r[15] == sp, "s0, s5 and sp survive the trap");

    /* thread defaults from cvm_config: 100 frames */
    CHECK(cvm_call(t, func_of(inst, "deep"), NULL, 0, NULL, 0, &err) == CVM_TRAPPED &&
          err.trap.code == CVM_TRAP_STACK_OVERFLOW, "max_frames default (%s)", err.msg);
    args[0] = CVM_I(15);
    CHECK(cvm_call(t, func_of(inst, "fib"), args, 1, r, 1, &err) == CVM_OK && r[0].i64 == 610, "fib after traps");

    /* an f32 stack argument */
    for (int i = 0; i < 8; i++) args[i] = CVM_F(0.0f);
    args[0] = CVM_F(1.5f);
    args[8] = CVM_F(2.25f);
    r[0] = CVM_F(0);
    CHECK(cvm_call(t, func_of(inst, "f9"), args, 9, r, 1, &err) == CVM_OK && r[0].f32 == 3.75f,
          "f32 on the stack (%s)", err.msg);
    CHECK(t->r[15] == sp, "sp restored after a call with stack arguments");

    /* stack arguments must fit: 128 bytes on a 4 KiB stack are fine... */
    for (int i = 0; i < 22; i++) args[i] = CVM_I(i);
    r[0] = CVM_I(0);
    CHECK(cvm_call(t, func_of(inst, "many"), args, 22, r, 1, &err) == CVM_OK && r[0].i64 == 21, "16 stack slots");
    /* ...but not when the host has used up the stack */
    t->r[15] = sp - 4000;
    CHECK(cvm_call(t, func_of(inst, "many"), args, 22, r, 1, &err) == CVM_TRAPPED &&
          err.trap.code == CVM_TRAP_STACK_OVERFLOW, "stack arguments overflow");
    t->r[15] = sp;

    /* function references */
    args[0] = CVM_I(10);
    CHECK(cvm_call_ref(t, cvm_instance_fnref(inst, func_of(inst, "fib")), args, 1, r, 1, &err) == CVM_OK &&
          r[0].i64 == 55, "call_ref");
    CHECK(cvm_call_ref(t, 0x1234, args, 1, r, 1, &err) == CVM_TRAPPED && err.trap.code == CVM_TRAP_BAD_FNREF,
          "call_ref with a bad reference (%s)", err.msg);

    cvm_thread_free(t);
    cvm_instance_free(inst);
}

/* ── Poll callback and concurrent threads ────────────────────────────────── */

static int polls;
static int poll_cb(cvm_thread *t, void *ctx) { (void)t; (void)ctx; polls++; return polls >= 3; }

typedef struct job { cvm_instance *inst; uint64_t n, result; int rc; } job;
static void *worker(void *arg) {
    job *j = arg;
    cvm_thread *t = cvm_thread_new(j->inst, NULL);
    cvm_val a = CVM_I(j->n), r = CVM_I(0);
    j->rc = cvm_call(t, func_of(j->inst, "fib"), &a, 1, &r, 1, NULL);
    j->result = r.i64;
    cvm_thread_free(t);
    return NULL;
}

static void test_poll_and_threads(void) {
    sink s = { { 0 }, 0 };
    cvm_program *p = load_src(SRC);
    if (!p) return;
    cvm_linker *lk = std_linker(&s);
    cvm_instance *inst;
    cvm_error err;
    cvm_config cfg = { 0 };
    cfg.poll = poll_cb;
    if (cvm_instantiate(p, lk, &cfg, &inst, &err) != CVM_OK) { FAIL("instantiate: %s", err.msg); return; }
    cvm_linker_free(lk);
    cvm_program_free(p);

    /* the callback resumes twice, then asks for INTERRUPTED */
    cvm_thread *t = cvm_thread_new(inst, NULL);
    cvm_val a = CVM_I(10), r = CVM_I(0);
    for (int i = 0; i < 3; i++) {
        cvm_instance_interrupt(inst);
        cvm_status st = cvm_call(t, func_of(inst, "spin"), &a, 1, &r, 1, &err);
        if (i < 2) CHECK(st == CVM_OK && r.i64 == 10, "poll callback resumes (%d)", i);
        else CHECK(st == CVM_TRAPPED && err.trap.code == CVM_TRAP_INTERRUPTED, "poll callback interrupts");
    }
    CHECK(polls == 3, "callback ran 3 times (%d)", polls);
    cvm_thread_free(t);

    /* one instance, four host threads */
    pthread_t th[4];
    job jobs[4];
    for (int i = 0; i < 4; i++) {
        jobs[i] = (job){ inst, 20 + (uint64_t)i, 0, -1 };
        pthread_create(&th[i], NULL, worker, &jobs[i]);
    }
    static const uint64_t want[4] = { 6765, 10946, 17711, 28657 };
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        CHECK(jobs[i].rc == CVM_OK && jobs[i].result == want[i], "thread %d: fib = %" PRIu64, i, jobs[i].result);
    }
    cvm_instance_free(inst);
}

int main(void) {
    test_load();
    test_link();
    test_lifetimes();
    test_calls();
    test_poll_and_threads();
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("embedding API OK\n");
    return 0;
}
