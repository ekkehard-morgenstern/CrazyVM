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
 * embed.c — the embedding API (include/cvm/cvm.h) on top of runtime.c.
 */
#define _POSIX_C_SOURCE 200809L   /* write, clock_gettime, strdup */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cvm/cvm.h"
#include "cvm/verify.h"
#include "runtime_internal.h"

const char *cvm_status_name(cvm_status s) {
    static const char *const names[] = {
        "OK", "IO", "FORMAT", "VERIFY", "LINK", "UNSUPPORTED", "NOMEM", "ARGS", "NOT_FOUND",
        "EXISTS", "TRAPPED",
    };
    return (unsigned)s < sizeof names / sizeof names[0] ? names[s] : "?";
}

static cvm_status set_err(cvm_error *err, cvm_status st, const char *fmt, ...) {
    if (err) {
        memset(err, 0, sizeof *err);
        err->status = st;
        err->trap.code = -1;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err->msg, sizeof err->msg, fmt, ap);
        va_end(ap);
    }
    return st;
}

static void clear_err(cvm_error *err) {
    if (err) { memset(err, 0, sizeof *err); err->trap.code = -1; }
}

/* ── Programs ────────────────────────────────────────────────────────────── */

struct cvm_program {
    cvm_module m;
    atomic_int refs;
};

static void program_release(void *p_) {
    cvm_program *p = p_;
    if (p && atomic_fetch_sub(&p->refs, 1) == 1) {
        cvm_module_free(&p->m);
        free(p);
    }
}

void cvm_program_free(cvm_program *p) { program_release(p); }
const cvm_module *cvm_program_module(const cvm_program *p) { return &p->m; }

typedef struct verr { cvm_error *err; int seen; } verr;

static void verify_report(void *ctx, const cvm_module *m, uint32_t func, uint32_t off, const char *msg) {
    verr *v = ctx;
    if (v->seen++ || !v->err) return;
    if (func == CVM_VERIFY_MODULE) {
        set_err(v->err, CVM_ERR_VERIFY, "verification failed: %s", msg);
    } else {
        set_err(v->err, CVM_ERR_VERIFY, "verification failed: function '%s' +%04X: %s",
                m->funcs[func].name ? m->funcs[func].name : "?", (unsigned)off, msg);
        v->err->trap.func = func;
        v->err->trap.offset = off;
    }
}

cvm_status cvm_load_module(cvm_module *m, cvm_program **out, cvm_error *err) {
    *out = NULL;
    cvm_program *p = malloc(sizeof *p);
    if (!p) { cvm_module_free(m); return set_err(err, CVM_ERR_NOMEM, "out of memory"); }
    p->m = *m;
    cvm_module_init(m);                    /* ownership moved */
    atomic_init(&p->refs, 1);

    verr v = { err, 0 };
    cvm_verify_opts vo = { verify_report, &v, 1, 0 };
    if (cvm_verify(&p->m, &vo, NULL) != 0) {
        program_release(p);
        return CVM_ERR_VERIFY;
    }
    clear_err(err);
    *out = p;
    return CVM_OK;
}

cvm_status cvm_load(const void *image, size_t len, cvm_program **out, cvm_error *err) {
    *out = NULL;
    cvm_module m;
    char msg[200];
    if (cvm_module_read(image, len, &m, msg, sizeof msg) != 0)
        return set_err(err, CVM_ERR_FORMAT, "malformed module: %s", msg);
    return cvm_load_module(&m, out, err);
}

cvm_status cvm_load_file(const char *path, cvm_program **out, cvm_error *err) {
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return set_err(err, CVM_ERR_IO, "%s: cannot open", path);
    uint8_t *buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (len == cap) {
            uint8_t *nb = realloc(buf, cap = cap ? cap * 2 : 1 << 16);
            if (!nb) { free(buf); fclose(f); return set_err(err, CVM_ERR_NOMEM, "out of memory"); }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) break;
    }
    int bad = ferror(f);
    fclose(f);
    if (bad) { free(buf); return set_err(err, CVM_ERR_IO, "%s: read error", path); }
    cvm_status st = cvm_load(buf, len, out, err);
    free(buf);
    if (st == CVM_ERR_FORMAT && err) {         /* prefix the file name */
        char tmp[sizeof err->msg];
        memcpy(tmp, err->msg, sizeof tmp);
        int n = snprintf(err->msg, sizeof err->msg, "%s: ", path);
        size_t pre = n < 0 ? 0 : (size_t)n < sizeof err->msg ? (size_t)n : sizeof err->msg - 1;
        size_t k = strnlen(tmp, sizeof tmp - 1);
        if (k > sizeof err->msg - 1 - pre) k = sizeof err->msg - 1 - pre;
        memcpy(err->msg + pre, tmp, k);
        err->msg[pre + k] = '\0';
    }
    return st;
}

/* ── Linker ──────────────────────────────────────────────────────────────── */

#define SIG_ANY 0xFFFFFFFFu   /* packed counts: ip | vp << 8 | ir << 16 | vr << 24 */

typedef struct ldef {
    char *module, *name;
    uint32_t sig;
    cvm_host_fn fn;
    void *ctx;
    size_t ctx_copy;           /* >0: each instance gets its own copy of ctx */
} ldef;

struct cvm_linker {
    ldef *defs;
    size_t n, cap;
    void **owned;              /* contexts the linker allocated (stdlib)   */
    size_t nowned;
};

cvm_linker *cvm_linker_new(void) { return calloc(1, sizeof(cvm_linker)); }

void cvm_linker_free(cvm_linker *lk) {
    if (!lk) return;
    for (size_t i = 0; i < lk->n; i++) { free(lk->defs[i].module); free(lk->defs[i].name); }
    for (size_t i = 0; i < lk->nowned; i++) free(lk->owned[i]);
    free(lk->defs);
    free(lk->owned);
    free(lk);
}

static int parse_sig(const char *s, uint32_t *out) {
    if (!s) { *out = SIG_ANY; return 0; }
    unsigned c[4] = { 0, 0, 0, 0 }, half = 0;
    for (; *s; s++) {
        if (*s == ':' && half == 0) half = 2;
        else if (*s == 'i') c[half]++;
        else if (*s == 'v') c[half + 1]++;
        else return -1;
    }
    if (half != 2 || c[0] > 255 || c[1] > 255 || c[2] > 255 || c[3] > 255) return -1;
    *out = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24;
    return 0;
}

static void format_sig(uint32_t sig, char *buf, size_t len) {
    size_t k = 0;
    unsigned c[4] = { sig & 0xFF, sig >> 8 & 0xFF, sig >> 16 & 0xFF, sig >> 24 };
    for (int h = 0; h < 4; h++) {
        if (h == 2 && k + 1 < len) buf[k++] = ':';
        for (unsigned i = 0; i < c[h] && k + 1 < len; i++) buf[k++] = (h & 1) ? 'v' : 'i';
    }
    buf[k] = '\0';
}

cvm_status cvm_linker_define(cvm_linker *lk, const char *module, const char *name, const char *sig,
                             cvm_host_fn fn, void *ctx, cvm_error *err) {
    uint32_t s;
    if (!module || !name || !fn) return set_err(err, CVM_ERR_ARGS, "module, name and function are required");
    if (parse_sig(sig, &s) != 0)
        return set_err(err, CVM_ERR_ARGS, "bad signature \"%s\" (expected letters i/v around one ':')", sig);
    for (size_t i = 0; i < lk->n; i++)
        if (strcmp(lk->defs[i].module, module) == 0 && strcmp(lk->defs[i].name, name) == 0)
            return set_err(err, CVM_ERR_EXISTS, "\"%s\".\"%s\" is already defined", module, name);
    if (lk->n == lk->cap) {
        size_t nc = lk->cap ? lk->cap * 2 : 16;
        ldef *nd = realloc(lk->defs, nc * sizeof *nd);
        if (!nd) return set_err(err, CVM_ERR_NOMEM, "out of memory");
        lk->defs = nd;
        lk->cap = nc;
    }
    ldef *d = &lk->defs[lk->n];
    d->module = strdup(module);
    d->name = strdup(name);
    if (!d->module || !d->name) {
        free(d->module); free(d->name);
        return set_err(err, CVM_ERR_NOMEM, "out of memory");
    }
    d->sig = s;
    d->fn = fn;
    d->ctx = ctx;
    d->ctx_copy = 0;
    lk->n++;
    clear_err(err);
    return CVM_OK;
}

/* Standard library */

typedef struct stdio_ctx { cvm_write_fn write; void *ctx; } stdio_ctx;

static int64_t emit(const stdio_ctx *io, int fd, const void *buf, size_t len) {
    if (io->write) return io->write(io->ctx, fd, buf, len);
    return (int64_t)write(fd, buf, len);
}

static int h_write(cvm_thread *t, void *ctx) {
    const void *p = cvm_host_ptr(t->inst, t->r[1], (size_t)t->r[2]);
    if (!p && t->r[2]) { t->r[0] = (uint64_t)-1; return 0; }
    t->r[0] = (uint64_t)emit(ctx, (int)t->r[0], p, (size_t)t->r[2]);
    return 0;
}

static int print_str(void *ctx, const char *fmt, ...) {
    char buf[64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    emit(ctx, 1, buf, (size_t)n);
    return 0;
}
static int h_print_i64(cvm_thread *t, void *ctx) { return print_str(ctx, "%" PRId64 "\n", (int64_t)t->r[0]); }
static int h_print_u64(cvm_thread *t, void *ctx) { return print_str(ctx, "%" PRIu64 "\n", t->r[0]); }
static int h_print_hex(cvm_thread *t, void *ctx) { return print_str(ctx, "0x%016" PRIX64 "\n", t->r[0]); }
static int h_print_f64(cvm_thread *t, void *ctx) { return print_str(ctx, "%.17g\n", t->v[0].d[0]); }
static int h_memory_size(cvm_thread *t, void *ctx) { (void)ctx; t->r[0] = cvm_memory_size(t->inst); return 0; }
static int h_memory_grow(cvm_thread *t, void *ctx) { (void)ctx; t->r[0] = (uint64_t)cvm_memory_grow(t->inst, t->r[0]); return 0; }
static int h_heap_base(cvm_thread *t, void *ctx) { (void)ctx; t->r[0] = cvm_heap_base(t->inst); return 0; }
static int h_clock_ns(cvm_thread *t, void *ctx) {
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    t->r[0] = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    return 0;
}

cvm_status cvm_linker_define_stdlib(cvm_linker *lk, cvm_write_fn wr, void *wr_ctx) {
    stdio_ctx *io = malloc(sizeof *io);
    void **no = realloc(lk->owned, (lk->nowned + 1) * sizeof *no);
    if (!io || !no) { free(io); if (no) lk->owned = no; return CVM_ERR_NOMEM; }
    lk->owned = no;
    lk->owned[lk->nowned++] = io;
    io->write = wr;
    io->ctx = wr_ctx;
    static const struct { const char *m, *n, *sig; cvm_host_fn fn; } lib[] = {
        { "libc", "write", "iii:i", h_write },
        { "cvm", "print_i64", "i:", h_print_i64 },
        { "cvm", "print_u64", "i:", h_print_u64 },
        { "cvm", "print_hex", "i:", h_print_hex },
        { "cvm", "print_f64", "v:", h_print_f64 },
        { "cvm", "clock_ns", ":i", h_clock_ns },
        { "cvm", "memory_size", ":i", h_memory_size },
        { "cvm", "memory_grow", "i:i", h_memory_grow },
        { "cvm", "heap_base", ":i", h_heap_base },
    };
    for (size_t i = 0; i < sizeof lib / sizeof lib[0]; i++) {
        cvm_status st = cvm_linker_define(lk, lib[i].m, lib[i].n, lib[i].sig, lib[i].fn, io, NULL);
        if (st != CVM_OK) return st;
        lk->defs[lk->n - 1].ctx_copy = sizeof *io;
    }
    return CVM_OK;
}

/* ── Instances ───────────────────────────────────────────────────────────── */

cvm_status cvm_instantiate(cvm_program *p, const cvm_linker *lk, const cvm_config *cfg,
                           cvm_instance **out, cvm_error *err) {
    *out = NULL;
    const cvm_module *m = &p->m;
    for (size_t i = 0; i < m->nsyms; i++)
        if (m->syms[i].flags & CVM_SF_THREAD_LOCAL)
            return set_err(err, CVM_ERR_UNSUPPORTED, "thread-local data symbols are reserved and not supported");

    cvm_host_func *imp = calloc(m->nimports ? m->nimports : 1, sizeof *imp);
    const ldef **used = calloc(m->nimports ? m->nimports : 1, sizeof *used);
    if (!imp || !used) { free(imp); free(used); return set_err(err, CVM_ERR_NOMEM, "out of memory"); }
    for (size_t i = 0; i < m->nimports; i++) {
        const cvm_import *im = &m->imports[i];
        const ldef *d = NULL;
        for (size_t k = 0; lk && k < lk->n && !d; k++)
            if (strcmp(lk->defs[k].module, im->module) == 0 && strcmp(lk->defs[k].name, im->name) == 0)
                d = &lk->defs[k];
        if (!d) {
            free(imp);
            free(used);
            return set_err(err, CVM_ERR_LINK, "unresolved import \"%s\".\"%s\"", im->module, im->name);
        }
        uint32_t want = im->n_iparams | (uint32_t)im->n_vparams << 8 | (uint32_t)im->n_iresults << 16 |
                        (uint32_t)im->n_vresults << 24;
        if (d->sig != SIG_ANY && d->sig != want) {
            char a[600], b[600];
            format_sig(want, a, sizeof a);
            format_sig(d->sig, b, sizeof b);
            free(imp);
            free(used);
            return set_err(err, CVM_ERR_LINK, "import \"%s\".\"%s\" is declared as \"%s\" but the host function is \"%s\"",
                           im->module, im->name, a, b);
        }
        imp[i] = (cvm_host_func){ d->module, d->name, d->fn, d->ctx };
        used[i] = d;
    }

    cvm_instance_opts io = { NULL, 0, cfg ? cfg->poll : NULL, cfg ? cfg->poll_ctx : NULL,
                             cfg ? cfg->force_auto_poll : 0, cfg ? cfg->aot : CVM_AOT_AUTO };
    char msg[200];
    int rc = cvm__instance_create(m, 1, imp, &io, out, msg, sizeof msg);
    free(imp);
    if (rc != 0) {
        free(used);
        return set_err(err, rc == -2 ? CVM_ERR_NOMEM : rc == -3 ? CVM_ERR_UNSUPPORTED : CVM_ERR_FORMAT, "%s", msg);
    }

    cvm_instance *inst = *out;
    /* Nothing may point into the linker: strings come from the module, and
     * contexts the linker owns are copied (one copy per distinct context). */
    for (size_t i = 0; i < m->nimports; i++) {
        inst->imports[i].module = m->imports[i].module;
        inst->imports[i].name = m->imports[i].name;
        if (!used[i]->ctx_copy) continue;
        void *copy = NULL;
        for (size_t k = 0; k < i && !copy; k++)
            if (used[k]->ctx == used[i]->ctx) copy = inst->imports[k].ctx;
        if (!copy) {
            void **no = realloc(inst->owned, (inst->nowned + 1) * sizeof *no);
            copy = no ? malloc(used[i]->ctx_copy) : NULL;
            if (no) inst->owned = no;
            if (!copy) { free(used); cvm_instance_free(inst); *out = NULL; return set_err(err, CVM_ERR_NOMEM, "out of memory"); }
            memcpy(copy, used[i]->ctx, used[i]->ctx_copy);
            inst->owned[inst->nowned++] = copy;
        }
        inst->imports[i].ctx = copy;
    }
    free(used);
    if (cfg) {
        if (cfg->force_auto_poll) inst->auto_poll = 1;
        inst->thread_defaults = cfg->thread;
    }
    atomic_fetch_add(&p->refs, 1);
    inst->on_free = program_release;
    inst->on_free_ctx = p;
    clear_err(err);
    return CVM_OK;
}

const cvm_module *cvm_instance_module(const cvm_instance *inst) { return inst->m; }
cvm_instance *cvm_thread_instance(const cvm_thread *t) { return t->inst; }

cvm_status cvm_lookup_ex(const cvm_instance *inst, const char *name, int how, uint32_t *func) {
    const cvm_module *m = inst->m;
    for (size_t i = 0; i < m->nexports; i++)
        if (m->exports[i].kind == CVM_EXPORT_FUNC && strcmp(m->exports[i].name, name) == 0) {
            *func = m->exports[i].index;
            return CVM_OK;
        }
    if (how == CVM_LOOKUP_ANY)
        for (size_t i = 0; i < m->nfuncs; i++)
            if (m->funcs[i].name && strcmp(m->funcs[i].name, name) == 0) {
                *func = (uint32_t)i;
                return CVM_OK;
            }
    return CVM_ERR_NOT_FOUND;
}

cvm_status cvm_lookup(const cvm_instance *inst, const char *name, uint32_t *func) {
    return cvm_lookup_ex(inst, name, CVM_LOOKUP_EXPORTS, func);
}

cvm_status cvm_lookup_sym(const cvm_instance *inst, const char *name, int how, void **host, uint64_t *vmaddr) {
    const cvm_module *m = inst->m;
    int64_t idx = -1;
    for (size_t i = 0; i < m->nexports && idx < 0; i++)
        if (m->exports[i].kind == CVM_EXPORT_SYM && strcmp(m->exports[i].name, name) == 0) idx = m->exports[i].index;
    for (size_t i = 0; how == CVM_LOOKUP_ANY && i < m->nsyms && idx < 0; i++)
        if (m->syms[i].name && strcmp(m->syms[i].name, name) == 0) idx = (int64_t)i;
    if (idx < 0) return CVM_ERR_NOT_FOUND;
    if (host) *host = inst->sym[idx];
    if (vmaddr) *vmaddr = inst->sym_addr[idx];
    return CVM_OK;
}

void *cvm_host_ptr(const cvm_instance *inst, uint64_t vmaddr, size_t len) {
    if (inst->sandbox) return cvm__sbx_ptr((cvm_instance *)inst, vmaddr, len);
    /* native profile: VM addresses are host addresses */
    if (vmaddr == 0 || vmaddr + len < vmaddr) return NULL;
    return (void *)(uintptr_t)vmaddr;
}

uint64_t cvm_memory_size(const cvm_instance *inst) {
    if (!inst->sandbox) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&inst->mem_lock);
    uint64_t n = inst->mem_size;
    pthread_mutex_unlock((pthread_mutex_t *)&inst->mem_lock);
    return n;
}

int64_t cvm_memory_grow(cvm_instance *inst, uint64_t pages) {
    return inst->sandbox ? cvm__sbx_grow(inst, pages) : -1;
}

uint64_t cvm_heap_base(const cvm_instance *inst) { return inst->sandbox ? inst->heap_base : 0; }

/* ── Calls ───────────────────────────────────────────────────────────────── */

void cvm_format_trap(const cvm_instance *inst, const cvm_trap *tr, char *buf, size_t len) {
    const cvm_module *m = inst->m;
    const char *fn = tr->func < m->nfuncs && m->funcs[tr->func].name ? m->funcs[tr->func].name : "?";
    int c = tr->code;
    if (c == CVM_TRAP_USER || c == CVM_TRAP_HOST || c == CVM_TRAP_BREAK)
        snprintf(buf, len, "trap %s (code %" PRIu32 ") in %s +%04" PRIX32, cvm_trap_name(c), tr->user, fn, tr->offset);
    else
        snprintf(buf, len, "trap %s in %s +%04" PRIX32, cvm_trap_name(c), fn, tr->offset);
}

static cvm_status trapped(cvm_thread *t, cvm_error *err) {
    if (err) {
        clear_err(err);
        err->status = CVM_TRAPPED;
        err->trap = t->trap;
        cvm_format_trap(t->inst, &t->trap, err->msg, sizeof err->msg);
    }
    return CVM_TRAPPED;
}

cvm_status cvm_call(cvm_thread *t, uint32_t func, const cvm_val *args, size_t nargs,
                    cvm_val *results, size_t nresults, cvm_error *err) {
    const cvm_module *m = t->inst->m;
    if (func >= m->nfuncs) return set_err(err, CVM_ERR_NOT_FOUND, "no function %" PRIu32, func);
    const cvm_func *f = &m->funcs[func];
    const char *fname = f->name ? f->name : "?";

    /* layout: count, check, then place */
    size_t ni = 0, nv = 0, stack = 0;
    for (size_t i = 0; i < nargs; i++) {
        if ((unsigned)args[i].kind > CVM_V128)
            return set_err(err, CVM_ERR_ARGS, "%s: argument %zu has an invalid kind", fname, i + 1);
        if (args[i].kind == CVM_I64) { if (ni++ >= 6) stack += 8; }
        else if (nv++ >= 8) {
            if (args[i].kind == CVM_V128) stack = ((stack + 15) & ~(size_t)15) + 16;
            else stack += 8;
        }
    }
    if (ni != f->n_iparams || nv != f->n_vparams)
        return set_err(err, CVM_ERR_ARGS, "%s takes %u integer and %u FP/vector arguments, got %zu and %zu",
                       fname, f->n_iparams, f->n_vparams, ni, nv);
    if (stack != f->stack_arg_bytes)
        return set_err(err, CVM_ERR_ARGS, "%s declares %u bytes of stack arguments, the arguments need %zu",
                       fname, f->stack_arg_bytes, stack);
    if (nresults) {
        size_t ri = 0, rv = 0;
        for (size_t i = 0; i < nresults; i++) {
            if ((unsigned)results[i].kind > CVM_V128)
                return set_err(err, CVM_ERR_ARGS, "%s: result %zu has an invalid kind", fname, i + 1);
            if (results[i].kind == CVM_I64) ri++; else rv++;
        }
        if (ri != f->n_iresults || rv != f->n_vresults)
            return set_err(err, CVM_ERR_ARGS, "%s returns %u integer and %u FP/vector results, %zu and %zu requested",
                           fname, f->n_iresults, f->n_vresults, ri, rv);
    }

    uint64_t sp = t->r[15];
    uint64_t area = (stack + 15) & ~(uint64_t)15;
    uint8_t *out = NULL;
    if (area) {
        if (sp - t->stack_lo < area || sp > t->stack_hi) {
            t->trap = (cvm_trap){ CVM_TRAP_STACK_OVERFLOW, 0, func, 0 };
            return trapped(t, err);
        }
        out = cvm_host_ptr(t->inst, sp - area, area);
        if (!out) {
            t->trap = (cvm_trap){ CVM_TRAP_MEM_FAULT, 0, func, 0 };
            return trapped(t, err);
        }
    }
    size_t ki = 0, kv = 0, off = 0;
    for (size_t i = 0; i < nargs; i++) {
        const cvm_val *a = &args[i];
        if (a->kind == CVM_I64) {
            if (ki < 6) t->r[ki] = a->i64;
            else { memcpy(out + off, &a->i64, 8); off += 8; }
            ki++;
            continue;
        }
        cvm_v128 v;
        memset(&v, 0, sizeof v);
        if (a->kind == CVM_F64) v.d[0] = a->f64;
        else if (a->kind == CVM_F32) v.s[0] = a->f32;
        else v = a->v128;
        if (kv < 8) t->v[kv] = v;
        else if (a->kind == CVM_V128) { off = (off + 15) & ~(size_t)15; memcpy(out + off, &v, 16); off += 16; }
        else { memcpy(out + off, &v, 8); off += 8; }
        kv++;
    }

    t->r[15] = sp - area;
    int rc = cvm_invoke(t, func);
    t->r[15] = sp;
    if (rc) return trapped(t, err);

    size_t ri = 0, rv = 0;
    for (size_t i = 0; i < nresults; i++) {
        cvm_val *r = &results[i];
        switch (r->kind) {
        case CVM_I64: r->i64 = t->r[ri++]; break;
        case CVM_F64: r->f64 = t->v[rv++].d[0]; break;
        case CVM_F32: r->f32 = t->v[rv++].s[0]; break;
        case CVM_V128: r->v128 = t->v[rv++]; break;
        }
    }
    clear_err(err);
    return CVM_OK;
}

cvm_status cvm_call_ref(cvm_thread *t, uint64_t fnref, const cvm_val *args, size_t nargs,
                        cvm_val *results, size_t nresults, cvm_error *err) {
    int64_t f = cvm__fnref_func(t->inst, fnref);
    if (f < 0) {
        t->trap = (cvm_trap){ CVM_TRAP_BAD_FNREF, 0, 0, 0 };
        if (err) {
            clear_err(err);
            err->status = CVM_TRAPPED;
            err->trap = t->trap;
            snprintf(err->msg, sizeof err->msg, "trap BAD_FNREF: 0x%" PRIX64 " is not a function reference", fnref);
        }
        return CVM_TRAPPED;
    }
    return cvm_call(t, (uint32_t)f, args, nargs, results, nresults, err);
}
