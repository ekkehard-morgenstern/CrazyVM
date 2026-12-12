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
 * x64asm.c — the x86-64 encoder of the template JIT, and a text front end
 * for the GNU as subset the templates print (x64asm.h).
 *
 * Instructions become items: runs of encoded bytes (rel32 fields to patch
 * are kept in a fixup list), relaxable jumps, alignment and .long A - B.
 * A label is a position in a run. Text input keeps one run per line, for
 * line_at; direct input appends to the current run. Layout picks
 * the jump sizes the way GNU as does (all short, grow what does not reach,
 * repeat until nothing changes); emit writes the bytes for the final
 * address.
 */
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x64asm.h"

/* ── Items and symbols ───────────────────────────────────────────────────── */

enum { IT_BYTES, IT_BR, IT_ALIGN, IT_LONG };
#define NOSYM X64_NOSYM

typedef struct item {
    uint8_t kind;
    uint8_t cc;                   /* IT_BR: condition 0-15, 16 = jmp          */
    uint8_t big;                  /* IT_BR: near form                          */
    uint8_t align;                /* IT_ALIGN                                  */
    uint32_t len;
    uint32_t sym, sym2;           /* IT_BR target; IT_LONG A - B               */
    uint32_t bytes;               /* IT_BYTES: offset in the byte pool         */
    uint32_t off, line;
} item;

/* a rel32 field in a run: value = target - end of its instruction + add */
typedef struct fixup { uint32_t item, pos, end, sym; int64_t add; } fixup;
typedef struct fvec { fixup *p; size_t n, cap; } fvec;

typedef struct sym {
    char *name;                   /* NULL: an unnamed label                    */
    uint32_t hash;
    uint8_t defined, ext, pend;   /* pend: its label item is still pending     */
    uint8_t sec;                  /* label: its item's section                 */
    uint64_t value;               /* ext: absolute value                       */
    uint32_t item, pos;           /* label: an item and a position in it       */
} sym;

typedef struct ivec { item *p; size_t n, cap; } ivec;

struct cvm_x64asm {
    ivec s[2], pend;              /* code, data; the pending out-of-line items */
    fvec fx[2], fxpend;           /* their fixups                              */
    uint32_t *br;                 /* the branch items (indices into s[0])      */
    size_t nbr, capbr;
    uint32_t *plab;               /* labels defined in the pending items       */
    size_t nplab, capplab;
    int perline;                  /* text input: a run per line                */
    uint8_t *pool;
    size_t npool, cappool;
    sym *syms;
    size_t nsyms, capsyms;
    uint32_t *htab;               /* named symbols; open addressing            */
    size_t hcap;
    int64_t tpoff;
    uint32_t data_start, size;
    int laid_out;
    int sec;
    uint32_t line;
    int lock;
    int failed;                   /* an error in the direct interface          */
    char msg[200];
    char *err;
    size_t errlen;
};

static int fail(cvm_x64asm *a, const char *fmt, const char *arg) {
    char m[160];
    snprintf(m, sizeof m, fmt, arg ? arg : "");
    if (!a->failed) snprintf(a->msg, sizeof a->msg, "line %" PRIu32 ": %s", a->line, m);
    a->failed = 1;
    if (a->err && a->errlen) snprintf(a->err, a->errlen, "%s", a->msg);
    return -1;
}

static uint32_t hash_str(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static int grow(void **p, size_t *cap, size_t need, size_t elem) {
    if (need <= *cap) return 0;
    size_t c = *cap ? *cap * 2 : 256;
    while (c < need) c *= 2;
    void *q = realloc(*p, c * elem);
    if (!q) return -1;
    *p = q;
    *cap = c;
    return 0;
}

static uint32_t add_sym(cvm_x64asm *a, char *name, uint32_t h) {
    if (grow((void **)&a->syms, &a->capsyms, a->nsyms + 1, sizeof *a->syms)) return NOSYM;
    a->syms[a->nsyms] = (sym){ name, h, 0, 0, 0, 0, 0, 0, 0 };
    return (uint32_t)a->nsyms++;
}

/* The named symbol s[0..n), created if new; NOSYM when out of memory. */
static uint32_t intern(cvm_x64asm *a, const char *s, size_t n) {
    if (a->nsyms * 2 >= a->hcap) {
        size_t nc = a->hcap ? a->hcap * 2 : 1024;
        while (nc < a->nsyms * 2 + 2) nc *= 2;
        uint32_t *t = malloc(nc * sizeof *t);
        if (!t) return NOSYM;
        memset(t, 0xFF, nc * sizeof *t);
        for (size_t i = 0; i < a->nsyms; i++) {
            if (!a->syms[i].name) continue;
            size_t k = a->syms[i].hash & (nc - 1);
            while (t[k] != NOSYM) k = (k + 1) & (nc - 1);
            t[k] = (uint32_t)i;
        }
        free(a->htab);
        a->htab = t;
        a->hcap = nc;
    }
    uint32_t h = hash_str(s, n);
    size_t k = h & (a->hcap - 1);
    for (; a->htab[k] != NOSYM; k = (k + 1) & (a->hcap - 1)) {
        sym *y = &a->syms[a->htab[k]];
        if (y->hash == h && !strncmp(y->name, s, n) && !y->name[n]) return a->htab[k];
    }
    char *nm = malloc(n + 1);
    if (!nm) return NOSYM;
    memcpy(nm, s, n);
    nm[n] = 0;
    uint32_t id = add_sym(a, nm, h);
    if (id == NOSYM) { free(nm); return NOSYM; }
    a->htab[k] = id;
    return id;
}

static uint32_t lookup(const cvm_x64asm *a, const char *s) {
    if (!a->hcap) return NOSYM;
    size_t n = strlen(s);
    uint32_t h = hash_str(s, n);
    for (size_t k = h & (a->hcap - 1); a->htab[k] != NOSYM; k = (k + 1) & (a->hcap - 1)) {
        const sym *y = &a->syms[a->htab[k]];
        if (y->hash == h && !strcmp(y->name, s)) return a->htab[k];
    }
    return NOSYM;
}

static const char *sym_name(const cvm_x64asm *a, uint32_t s, char *buf, size_t len) {
    if (a->syms[s].name) return a->syms[s].name;
    snprintf(buf, len, "(label %" PRIu32 ")", s);
    return buf;
}

static item *new_item(cvm_x64asm *a, int kind) {
    ivec *v = a->sec == 2 ? &a->pend : &a->s[a->sec];
    if (grow((void **)&v->p, &v->cap, v->n + 1, sizeof *v->p)) return NULL;
    item *p = &v->p[v->n++];
    memset(p, 0, sizeof *p);
    p->kind = (uint8_t)kind;
    p->line = a->line;
    p->sym = p->sym2 = NOSYM;
    return p;
}

cvm_x64asm *cvm__x64asm_new(void) { return calloc(1, sizeof(cvm_x64asm)); }

void cvm__x64asm_free(cvm_x64asm *a) {
    if (!a) return;
    for (size_t i = 0; i < a->nsyms; i++) free(a->syms[i].name);
    free(a->syms);
    free(a->htab);
    free(a->s[0].p);
    free(a->s[1].p);
    free(a->pend.p);
    free(a->fx[0].p);
    free(a->fx[1].p);
    free(a->fxpend.p);
    free(a->plab);
    free(a->br);
    free(a->pool);
    free(a);
}

uint32_t cvm__x64asm_newsym(cvm_x64asm *a) { return add_sym(a, NULL, 0); }

uint32_t cvm__x64asm_extern(cvm_x64asm *a, const char *name, uint64_t value) {
    uint32_t s = intern(a, name, strlen(name));
    if (s == NOSYM || a->syms[s].defined) return NOSYM;
    a->syms[s].defined = 1;
    a->syms[s].ext = 1;
    a->syms[s].value = value;
    return s;
}

void cvm__x64asm_tpoff(cvm_x64asm *a, int64_t tpoff) { a->tpoff = tpoff; }
void cvm__x64asm_section(cvm_x64asm *a, int section) { a->sec = section; }

static int add_branch(cvm_x64asm *a, size_t idx) {
    if (grow((void **)&a->br, &a->capbr, a->nbr + 1, sizeof *a->br)) return -1;
    a->br[a->nbr++] = (uint32_t)idx;
    return 0;
}

/* the current item vector, and its run that ends at the end of the pool
 * (where bytes can be appended), or NULL */
static ivec *cur_vec(cvm_x64asm *a) { return a->sec == 2 ? &a->pend : &a->s[a->sec]; }
static item *open_run(cvm_x64asm *a, ivec *v) {
    if (!v->n || a->perline) return NULL;
    item *p = &v->p[v->n - 1];
    return p->kind == IT_BYTES && p->bytes + p->len == a->npool ? p : NULL;
}

void cvm__x64asm_flush(cvm_x64asm *a) {
    if (!a->pend.n) return;
    ivec *v = &a->s[0];
    fvec *f = &a->fx[0];
    size_t base = v->n;
    if (grow((void **)&v->p, &v->cap, v->n + a->pend.n, sizeof *v->p)
        || grow((void **)&f->p, &f->cap, f->n + a->fxpend.n, sizeof *f->p)) { fail(a, "out of memory", NULL); return; }
    memcpy(v->p + base, a->pend.p, a->pend.n * sizeof *v->p);
    for (size_t i = 0; i < a->pend.n; i++)
        if (v->p[base + i].kind == IT_BR && add_branch(a, base + i)) { fail(a, "out of memory", NULL); return; }
    v->n += a->pend.n;
    for (size_t i = 0; i < a->fxpend.n; i++) {
        f->p[f->n] = a->fxpend.p[i];
        f->p[f->n++].item += (uint32_t)base;
    }
    for (size_t i = 0; i < a->nplab; i++) {
        sym *y = &a->syms[a->plab[i]];
        y->item += (uint32_t)base;
        y->pend = 0;
    }
    a->pend.n = a->fxpend.n = a->nplab = 0;
}

int cvm__x64asm_define(cvm_x64asm *a, uint32_t s) {
    if (s >= a->nsyms) return fail(a, "bad label", NULL);
    char nb[32];
    if (a->syms[s].defined) return fail(a, "label '%s' defined twice", sym_name(a, s, nb, sizeof nb));
    ivec *v = cur_vec(a);
    item *it = open_run(a, v);
    if (!it) {
        if (!(it = new_item(a, IT_BYTES))) return fail(a, "out of memory", NULL);
        it->bytes = (uint32_t)a->npool;
    }
    sym *y = &a->syms[s];
    y->defined = 1;
    y->pend = a->sec == 2;
    y->sec = a->sec == 1;
    y->item = (uint32_t)(v->n - 1);
    y->pos = it->len;
    if (y->pend) {
        if (grow((void **)&a->plab, &a->capplab, a->nplab + 1, sizeof *a->plab)) return fail(a, "out of memory", NULL);
        a->plab[a->nplab++] = s;
    }
    return 0;
}

int cvm__x64asm_align(cvm_x64asm *a, unsigned bytes) {
    if (!bytes || (bytes & (bytes - 1)) || bytes > 64) return fail(a, "bad alignment", NULL);
    item *it = new_item(a, IT_ALIGN);
    if (!it) return fail(a, "out of memory", NULL);
    it->align = (uint8_t)bytes;
    return 0;
}

static int add_raw(cvm_x64asm *a, const uint8_t *b, int n, int fixpos, uint32_t sym, int64_t add);

int cvm__x64asm_long(cvm_x64asm *a, uint32_t s, uint32_t minus, int64_t add) {
    if (s == NOSYM) {                                /* a constant: plain bytes */
        uint8_t b[4];
        for (int k = 0; k < 4; k++) b[k] = (uint8_t)((uint64_t)add >> (8 * k));
        return add_raw(a, b, 4, 0, NOSYM, 0);
    }
    item *it = new_item(a, IT_LONG);
    if (!it) return fail(a, "out of memory", NULL);
    it->len = 4;
    it->sym = s;
    it->sym2 = minus;
    (void)add;                                       /* labels only: no addend */
    return 0;
}

/* ── Mnemonics ───────────────────────────────────────────────────────────── */

enum {
    K_ALU, K_MOV, K_MOVABS, K_LEA, K_TEST, K_XCHG, K_XADD, K_IMUL, K_GRP3, K_SHIFT, K_BT, K_SETCC, K_CMOV,
    K_JCC, K_JMP, K_CALL, K_MOVZX, K_MOVSX, K_MOVSXD, K_BITSCAN, K_BSWAP, K_PUSH, K_POP, K_FIXED, K_PREFETCH,
    K_SSE, K_SSEMOV, K_SSESHIFT, K_MOVDQ, K_CVTSI2, K_CVTT, K_PEXTR, K_PINSR, K_MOVMSK, K_CMPP
};

typedef struct mnem {
    const char *name;
    uint8_t kind;
    uint8_t arg;                  /* digit / variant                           */
    uint8_t pfx;                  /* SSE mandatory prefix                      */
    uint8_t oplen;
    uint8_t op[3];                /* SSE: opcode after the prefix; K_FIXED: bytes */
    uint8_t st;                   /* K_SSEMOV: store opcode (last byte)        */
    int8_t imm;                   /* SSE: -1 no imm, 1 explicit imm8           */
} mnem;

static const mnem MN[X64_NMNEM] = {
#define M(id, name, kind, arg, pfx, oplen, o0, o1, o2, st, imm) { name, kind, arg, pfx, oplen, { o0, o1, o2 }, st, imm },
#include "x64_mnem.def"
#undef M
};

static const char *const CCN[16] = { "o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g" };

const char *cvm__x64asm_mnem_name(int m) { return m >= 0 && m < X64_NMNEM ? MN[m].name : "?"; }
const char *cvm__x64asm_cc_name(int cc) { return cc >= 0 && cc < 16 ? CCN[cc] : "?"; }

/* ── Encoding ────────────────────────────────────────────────────────────── */

typedef struct enc {
    uint8_t b[32];
    int n;
    int fixpos;                   /* rel32 field, 0 = none */
    uint32_t sym;
    int64_t add;
} enc;

static int fits8(int64_t v) { return v >= -128 && v <= 127; }
static int fits32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }
static void put(enc *e, uint8_t v) { e->b[e->n++] = v; }
static void put32(enc *e, int64_t v) { for (int i = 0; i < 4; i++) put(e, (uint8_t)((uint64_t)v >> (8 * i))); }
static void putimm(enc *e, int64_t v, int bytes) { for (int i = 0; i < bytes; i++) put(e, (uint8_t)((uint64_t)v >> (8 * i))); }
static int rex8(const cvm_x64_op *o) { return o->kind == X64_REG && o->size == 1 && o->reg >= 4 && o->reg < 8; }

/*
 * One instruction with a ModRM byte: prefixes (segment, addr32, operand
 * size, mandatory, lock), REX, opcode, ModRM/SIB/displacement, immediate.
 * reg: the reg field (register number or /digit); rm: a register or memory.
 */
static void modrm(cvm_x64asm *a, enc *e, int osz16, int mand, int w, const uint8_t *op, int oplen,
                  int reg, int reg_rex8, const cvm_x64_op *rm, int immlen, int64_t imm) {
    int mem = rm->kind == X64_MEM;
    if (mem && rm->seg) put(e, rm->seg);
    if (mem && rm->addr32) put(e, 0x67);
    if (osz16) put(e, 0x66);
    if (mand) put(e, (uint8_t)mand);
    if (a->lock) put(e, 0xF0);
    int rex = (w ? 8 : 0) | (reg & 8 ? 4 : 0);
    if (mem) rex |= (rm->index >= 0 && (rm->index & 8) ? 2 : 0) | (rm->base >= 0 && (rm->base & 8) ? 1 : 0);
    else rex |= rm->reg & 8 ? 1 : 0;
    if (rex || reg_rex8 || (!mem && rex8(rm))) put(e, (uint8_t)(0x40 | rex));
    for (int i = 0; i < oplen; i++) put(e, op[i]);
    int r = reg & 7;
    if (!mem) {
        put(e, (uint8_t)(0xC0 | r << 3 | (rm->reg & 7)));
    } else if (rm->rip) {
        put(e, (uint8_t)(r << 3 | 5));
        e->fixpos = e->n;
        e->sym = rm->sym;
        e->add = rm->val;
        put32(e, 0);
    } else {
        int64_t disp = rm->val + (rm->tls ? a->tpoff : 0);
        if (rm->base < 0) {
            put(e, (uint8_t)(r << 3 | 4));
            put(e, (uint8_t)((rm->index >= 0 ? rm->scale << 6 | (rm->index & 7) << 3 : 4 << 3) | 5));
            put32(e, disp);
        } else {
            int mod = (disp == 0 && (rm->base & 7) != 5) ? 0 : fits8(disp) ? 1 : 2;
            if (rm->index >= 0 || (rm->base & 7) == 4) {
                put(e, (uint8_t)(mod << 6 | r << 3 | 4));
                put(e, (uint8_t)((rm->index >= 0 ? rm->scale << 6 | (rm->index & 7) << 3 : 4 << 3) | (rm->base & 7)));
            } else {
                put(e, (uint8_t)(mod << 6 | r << 3 | (rm->base & 7)));
            }
            if (mod == 1) put(e, (uint8_t)disp);
            else if (mod == 2) put32(e, disp);
        }
    }
    putimm(e, imm, immlen);
}

/* A register in the low opcode bits (push, pop, bswap, mov r, imm). */
static void opreg(enc *e, int osz16, int w, const uint8_t *op, int oplen, int reg) {
    if (osz16) put(e, 0x66);
    if (w || (reg & 8)) put(e, (uint8_t)(0x40 | (w ? 8 : 0) | (reg & 8 ? 1 : 0)));
    for (int i = 0; i < oplen - 1; i++) put(e, op[i]);
    put(e, (uint8_t)(op[oplen - 1] + (reg & 7)));
}

static int is_reg(const cvm_x64_op *o) { return o->kind == X64_REG; }
static int is_rm(const cvm_x64_op *o) { return o->kind == X64_REG || o->kind == X64_MEM; }
static int is_xmm(const cvm_x64_op *o) { return o->kind == X64_XMM; }
static int is_xm(const cvm_x64_op *o) { return o->kind == X64_XMM || o->kind == X64_MEM; }

/* append n encoded bytes (a rel32 field at fixpos, if fixpos > 0) */
static int add_raw(cvm_x64asm *a, const uint8_t *b, int n, int fixpos, uint32_t sym, int64_t add) {
    if (grow((void **)&a->pool, &a->cappool, a->npool + (size_t)n, 1)) return fail(a, "out of memory", NULL);
    ivec *v = cur_vec(a);
    item *p = open_run(a, v);
    if (!p) {
        if (!(p = new_item(a, IT_BYTES))) return fail(a, "out of memory", NULL);
        p->bytes = (uint32_t)a->npool;
    }
    if (fixpos) {
        fvec *f = a->sec == 2 ? &a->fxpend : &a->fx[a->sec];
        if (grow((void **)&f->p, &f->cap, f->n + 1, sizeof *f->p)) return fail(a, "out of memory", NULL);
        f->p[f->n++] = (fixup){ (uint32_t)(v->n - 1), p->len + (uint32_t)fixpos, p->len + (uint32_t)n, sym, add };
    }
    memcpy(a->pool + a->npool, b, (size_t)n);
    a->npool += (size_t)n;
    p->len += (uint32_t)n;
    return 0;
}

static int add_bytes(cvm_x64asm *a, const enc *e) { return add_raw(a, e->b, e->n, e->fixpos, e->sym, e->add); }

/* an operation size, from a register operand or the memory size */
static int osize(const cvm_x64_op *x, const cvm_x64_op *y) {
    if (x && x->kind == X64_REG) return x->size;
    if (y && y->kind == X64_REG) return y->size;
    if (x && x->kind == X64_MEM && x->size) return x->size;
    if (y && y->kind == X64_MEM && y->size) return y->size;
    return 0;
}

static int instruction(cvm_x64asm *a, int id, int cc, const cvm_x64_op *o, int no) {
    const mnem *mn = &MN[id];
    enc e = { .n = 0 };
    int sz;
    uint8_t op[4];
    const cvm_x64_op *x = no > 0 ? &o[0] : NULL, *y = no > 1 ? &o[1] : NULL;
    a->lock = id == X64_LOCK_XADD;
#define NEED(c) do { if (!(c)) { a->lock = 0; return fail(a, "bad operands for '%s'", mn->name); } } while (0)
#define R8X(o) rex8(o)
    switch (mn->kind) {
    case K_ALU: {
        NEED(no == 2);
        sz = osize(x, y);
        NEED(sz);
        int base = mn->arg * 8, w = sz == 8, b8 = sz == 1;
        if (y->kind == X64_IMM) {
            NEED(is_rm(x));
            int64_t v = y->val;
            if (b8) {
                if (is_reg(x) && x->reg == 0) { put(&e, (uint8_t)(base + 4)); put(&e, (uint8_t)v); }
                else { op[0] = 0x80; modrm(a, &e, 0, 0, 0, op, 1, mn->arg, 0, x, 1, v); }
            } else if (fits8(v)) {
                op[0] = 0x83; modrm(a, &e, sz == 2, 0, w, op, 1, mn->arg, 0, x, 1, v);
            } else if (is_reg(x) && x->reg == 0) {
                if (sz == 2) put(&e, 0x66);
                if (w) put(&e, 0x48);
                put(&e, (uint8_t)(base + 5));
                putimm(&e, v, sz == 2 ? 2 : 4);
            } else {
                op[0] = 0x81; modrm(a, &e, sz == 2, 0, w, op, 1, mn->arg, 0, x, sz == 2 ? 2 : 4, v);
            }
        } else if (is_reg(y) && is_rm(x)) {
            op[0] = (uint8_t)(base + (b8 ? 0 : 1));
            modrm(a, &e, sz == 2, 0, w, op, 1, y->reg, R8X(y), x, 0, 0);
        } else {
            NEED(is_reg(x) && y->kind == X64_MEM);
            op[0] = (uint8_t)(base + (b8 ? 2 : 3));
            modrm(a, &e, sz == 2, 0, w, op, 1, x->reg, R8X(x), y, 0, 0);
        }
        break;
    }
    case K_MOV:
        NEED(no == 2);
        sz = osize(x, y);
        NEED(sz);
        if (y->kind == X64_IMM) {
            int64_t v = y->val;
            if (is_reg(x)) {
                if (sz == 8 && !fits32(v)) { op[0] = 0xB8; opreg(&e, 0, 1, op, 1, x->reg); putimm(&e, v, 8); }
                else if (sz == 8) { op[0] = 0xC7; modrm(a, &e, 0, 0, 1, op, 1, 0, 0, x, 4, v); }
                else if (sz == 1) { NEED(!R8X(x)); op[0] = 0xB0; opreg(&e, 0, 0, op, 1, x->reg); putimm(&e, v, 1); }
                else { op[0] = 0xB8; opreg(&e, sz == 2, 0, op, 1, x->reg); putimm(&e, v, sz); }
            } else {
                op[0] = sz == 1 ? 0xC6 : 0xC7;
                modrm(a, &e, sz == 2, 0, sz == 8, op, 1, 0, 0, x, sz == 1 ? 1 : sz == 2 ? 2 : 4, v);
            }
        } else if (is_reg(y) && is_rm(x)) {
            op[0] = sz == 1 ? 0x88 : 0x89;
            modrm(a, &e, sz == 2, 0, sz == 8, op, 1, y->reg, R8X(y), x, 0, 0);
        } else {
            NEED(is_reg(x) && y->kind == X64_MEM);
            op[0] = sz == 1 ? 0x8A : 0x8B;
            modrm(a, &e, sz == 2, 0, sz == 8, op, 1, x->reg, R8X(x), y, 0, 0);
        }
        break;
    case K_MOVABS:
        NEED(no == 2 && is_reg(x) && x->size == 8 && y->kind == X64_IMM);
        op[0] = 0xB8;
        opreg(&e, 0, 1, op, 1, x->reg);
        putimm(&e, y->val, 8);
        break;
    case K_LEA:
        NEED(no == 2 && is_reg(x) && x->size >= 4 && y->kind == X64_MEM);
        op[0] = 0x8D;
        modrm(a, &e, 0, 0, x->size == 8, op, 1, x->reg, 0, y, 0, 0);
        break;
    case K_TEST:
        NEED(no == 2);
        sz = osize(x, y);
        NEED(sz);
        if (y->kind == X64_IMM) {
            if (is_reg(x) && x->reg == 0) {
                if (sz == 2) put(&e, 0x66);
                if (sz == 8) put(&e, 0x48);
                put(&e, sz == 1 ? 0xA8 : 0xA9);
                putimm(&e, y->val, sz == 1 ? 1 : sz == 2 ? 2 : 4);
            } else {
                op[0] = sz == 1 ? 0xF6 : 0xF7;
                modrm(a, &e, sz == 2, 0, sz == 8, op, 1, 0, 0, x, sz == 1 ? 1 : sz == 2 ? 2 : 4, y->val);
            }
        } else {
            NEED(is_reg(y) && is_rm(x));
            op[0] = sz == 1 ? 0x84 : 0x85;
            modrm(a, &e, sz == 2, 0, sz == 8, op, 1, y->reg, R8X(y), x, 0, 0);
        }
        break;
    case K_XCHG: case K_XADD: {
        NEED(no == 2 && is_reg(y) && is_rm(x));
        sz = y->size;
        int n = 0;
        if (mn->kind == K_XADD) op[n++] = 0x0F;
        op[n++] = (uint8_t)((mn->kind == K_XADD ? 0xC0 : 0x86) + (sz != 1));
        modrm(a, &e, sz == 2, 0, sz == 8, op, n, y->reg, R8X(y), x, 0, 0);
        break;
    }
    case K_IMUL:
        if (no == 1) {
            NEED(is_rm(x) && (sz = osize(x, NULL)) >= 2);
            op[0] = 0xF7;
            modrm(a, &e, sz == 2, 0, sz == 8, op, 1, 5, 0, x, 0, 0);
        } else if (no == 2) {
            NEED(is_reg(x) && is_rm(y) && x->size >= 2);
            op[0] = 0x0F; op[1] = 0xAF;
            modrm(a, &e, x->size == 2, 0, x->size == 8, op, 2, x->reg, 0, y, 0, 0);
        } else {
            NEED(no == 3 && is_reg(x) && is_rm(y) && o[2].kind == X64_IMM && x->size >= 2);
            int small = fits8(o[2].val);
            op[0] = small ? 0x6B : 0x69;
            modrm(a, &e, x->size == 2, 0, x->size == 8, op, 1, x->reg, 0, y, small ? 1 : x->size == 2 ? 2 : 4, o[2].val);
        }
        break;
    case K_GRP3:
        NEED(no == 1 && is_rm(x) && (sz = osize(x, NULL)));
        op[0] = sz == 1 ? 0xF6 : 0xF7;
        modrm(a, &e, sz == 2, 0, sz == 8, op, 1, mn->arg, 0, x, 0, 0);
        break;
    case K_SHIFT:
        NEED(no == 2 && is_rm(x) && (sz = osize(x, NULL)));
        if (y->kind == X64_REG) {
            NEED(y->size == 1 && y->reg == 1);
            op[0] = sz == 1 ? 0xD2 : 0xD3;
            modrm(a, &e, sz == 2, 0, sz == 8, op, 1, mn->arg, 0, x, 0, 0);
        } else {
            NEED(y->kind == X64_IMM);
            if (y->val == 1) { op[0] = sz == 1 ? 0xD0 : 0xD1; modrm(a, &e, sz == 2, 0, sz == 8, op, 1, mn->arg, 0, x, 0, 0); }
            else { op[0] = sz == 1 ? 0xC0 : 0xC1; modrm(a, &e, sz == 2, 0, sz == 8, op, 1, mn->arg, 0, x, 1, y->val); }
        }
        break;
    case K_BT:
        NEED(no == 2 && is_rm(x) && y->kind == X64_IMM && (sz = osize(x, NULL)) >= 2);
        op[0] = 0x0F; op[1] = 0xBA;
        modrm(a, &e, sz == 2, 0, sz == 8, op, 2, 4, 0, x, 1, y->val);
        break;
    case K_SETCC:
        NEED(no == 1 && is_rm(x) && osize(x, NULL) <= 1 && cc >= 0 && cc < 16);
        op[0] = 0x0F; op[1] = (uint8_t)(0x90 + cc);
        modrm(a, &e, 0, 0, 0, op, 2, 0, 0, x, 0, 0);
        break;
    case K_CMOV:
        NEED(no == 2 && is_reg(x) && is_rm(y) && x->size >= 2 && cc >= 0 && cc < 16);
        op[0] = 0x0F; op[1] = (uint8_t)(0x40 + cc);
        modrm(a, &e, x->size == 2, 0, x->size == 8, op, 2, x->reg, 0, y, 0, 0);
        break;
    case K_MOVZX: case K_MOVSX:
        NEED(no == 2 && is_reg(x) && is_rm(y) && (y->size == 1 || y->size == 2));
        op[0] = 0x0F;
        op[1] = (uint8_t)((mn->kind == K_MOVZX ? 0xB6 : 0xBE) + (y->size == 2));
        modrm(a, &e, x->size == 2, 0, x->size == 8, op, 2, x->reg, 0, y, 0, 0);
        break;
    case K_MOVSXD:
        NEED(no == 2 && is_reg(x) && x->size == 8 && is_rm(y));
        op[0] = 0x63;
        modrm(a, &e, 0, 0, 1, op, 1, x->reg, 0, y, 0, 0);
        break;
    case K_BITSCAN:
        NEED(no == 2 && is_reg(x) && is_rm(y) && x->size >= 2);
        modrm(a, &e, x->size == 2, mn->pfx, x->size == 8, mn->op, mn->oplen, x->reg, 0, y, 0, 0);
        break;
    case K_BSWAP:
        NEED(no == 1 && is_reg(x) && x->size >= 4);
        op[0] = 0x0F; op[1] = 0xC8;
        opreg(&e, 0, x->size == 8, op, 2, x->reg);
        break;
    case K_PUSH: case K_POP:
        NEED(no == 1);
        if (is_reg(x)) { NEED(x->size == 8); op[0] = mn->kind == K_PUSH ? 0x50 : 0x58; opreg(&e, 0, 0, op, 1, x->reg); }
        else { NEED(x->kind == X64_MEM); op[0] = mn->kind == K_PUSH ? 0xFF : 0x8F; modrm(a, &e, 0, 0, 0, op, 1, mn->kind == K_PUSH ? 6 : 0, 0, x, 0, 0); }
        break;
    case K_FIXED:
        NEED(no == 0);
        for (int i = 0; i < mn->oplen; i++) put(&e, mn->op[i]);
        break;
    case K_PREFETCH:
        NEED(no == 1 && x->kind == X64_MEM);
        op[0] = 0x0F; op[1] = 0x18;
        modrm(a, &e, 0, 0, 0, op, 2, mn->arg, 0, x, 0, 0);
        break;
    case K_JMP: case K_CALL: case K_JCC:
        NEED(no == 1 && (mn->kind != K_JCC || (cc >= 0 && cc < 16)));
        if (x->kind == X64_SYM) {
            NEED(x->sym < a->nsyms);
            if (mn->kind == K_CALL || a->syms[x->sym].ext) {
                if (mn->kind == K_JCC) { put(&e, 0x0F); put(&e, (uint8_t)(0x80 + cc)); }
                else put(&e, mn->kind == K_CALL ? 0xE8 : 0xE9);
                e.fixpos = e.n;
                e.sym = x->sym;
                put32(&e, 0);
                break;
            }
            if (a->sec == 1) return fail(a, "a jump in the data section", NULL);
            item *p = new_item(a, IT_BR);
            if (!p || (a->sec == 0 && add_branch(a, a->s[0].n - 1))) return fail(a, "out of memory", NULL);
            p->cc = (uint8_t)(mn->kind == K_JCC ? cc : 16);
            p->sym = x->sym;
            p->len = 2;
            return 0;
        }
        NEED(mn->kind != K_JCC && is_rm(x));
        op[0] = 0xFF;
        modrm(a, &e, 0, 0, 0, op, 1, mn->kind == K_CALL ? 2 : 4, 0, x, 0, 0);
        break;
    case K_SSE: {
        NEED(no >= 2 && is_xmm(x) && is_xm(y));
        int64_t imm = 0;
        int il = 0;
        if (mn->imm == 1) { NEED(no == 3 && o[2].kind == X64_IMM); imm = o[2].val; il = 1; }
        else NEED(no == 2);
        modrm(a, &e, 0, mn->pfx, 0, mn->op, mn->oplen, x->reg, 0, y, il, imm);
        break;
    }
    case K_CMPP:
        NEED(no == 2 && is_xmm(x) && is_xm(y));
        op[0] = 0x0F; op[1] = 0xC2;
        modrm(a, &e, 0, mn->pfx, 0, op, 2, x->reg, 0, y, 1, mn->arg);
        break;
    case K_SSEMOV:
        NEED(no == 2);
        if (is_xmm(x) && is_xm(y)) modrm(a, &e, 0, mn->pfx, 0, mn->op, mn->oplen, x->reg, 0, y, 0, 0);
        else {
            NEED(x->kind == X64_MEM && is_xmm(y));
            op[0] = mn->op[0]; op[1] = mn->st;
            modrm(a, &e, 0, mn->pfx, 0, op, 2, y->reg, 0, x, 0, 0);
        }
        break;
    case K_SSESHIFT:
        NEED(no == 2 && is_xmm(x) && y->kind == X64_IMM);
        op[0] = 0x0F; op[1] = mn->op[0];
        modrm(a, &e, 0, 0x66, 0, op, 2, mn->arg, 0, x, 1, y->val);
        break;
    case K_MOVDQ: {
        NEED(no == 2);
        int w = mn->arg;            /* movq */
        op[0] = 0x0F;
        if (is_xmm(x) && is_reg(y)) { op[1] = 0x6E; modrm(a, &e, 0, 0x66, w, op, 2, x->reg, 0, y, 0, 0); }
        else { NEED(is_xmm(y) && is_reg(x)); op[1] = 0x7E; modrm(a, &e, 0, 0x66, w, op, 2, y->reg, 0, x, 0, 0); }
        break;
    }
    case K_CVTSI2:
        NEED(no == 2 && is_xmm(x) && is_rm(y));
        sz = osize(y, NULL);
        NEED(sz == 4 || sz == 8);
        op[0] = 0x0F; op[1] = 0x2A;
        modrm(a, &e, 0, mn->pfx, sz == 8, op, 2, x->reg, 0, y, 0, 0);
        break;
    case K_CVTT:
        NEED(no == 2 && is_reg(x) && x->size >= 4 && is_xm(y));
        op[0] = 0x0F; op[1] = 0x2C;
        modrm(a, &e, 0, mn->pfx, x->size == 8, op, 2, x->reg, 0, y, 0, 0);
        break;
    case K_PEXTR:
        NEED(no == 3 && is_rm(x) && is_xmm(y) && o[2].kind == X64_IMM);
        if (mn->arg == 1) { op[0] = 0x0F; op[1] = 0xC5; NEED(is_reg(x)); modrm(a, &e, 0, 0x66, 0, op, 2, x->reg, 0, y, 1, o[2].val); }
        else {
            op[0] = 0x0F; op[1] = 0x3A; op[2] = mn->arg == 0 ? 0x14 : 0x16;
            modrm(a, &e, 0, 0x66, mn->arg == 3, op, 3, y->reg, 0, x, 1, o[2].val);
        }
        break;
    case K_PINSR:
        NEED(no == 3 && is_xmm(x) && is_rm(y) && o[2].kind == X64_IMM);
        if (mn->arg == 1) { op[0] = 0x0F; op[1] = 0xC4; modrm(a, &e, 0, 0x66, 0, op, 2, x->reg, 0, y, 1, o[2].val); }
        else {
            op[0] = 0x0F; op[1] = 0x3A; op[2] = mn->arg == 0 ? 0x20 : 0x22;
            modrm(a, &e, 0, 0x66, mn->arg == 3, op, 3, x->reg, 0, y, 1, o[2].val);
        }
        break;
    case K_MOVMSK:
        NEED(no == 2 && is_reg(x) && x->size >= 4 && is_xmm(y));
        modrm(a, &e, 0, mn->pfx, 0, mn->op, mn->oplen, x->reg, 0, y, 0, 0);
        break;
    default:
        NEED(0);
    }
#undef NEED
#undef R8X
    a->lock = 0;
    for (int i = 0; i < no; i++)
        if (o[i].kind == X64_MEM && !o[i].rip && !fits32(o[i].val + (o[i].tls ? a->tpoff : 0)))
            return fail(a, "displacement out of range in '%s'", mn->name);
    return add_bytes(a, &e);
}

int cvm__x64asm_insn(cvm_x64asm *a, int mnem, int cc, const cvm_x64_op *ops, int nops) {
    if (mnem < 0 || mnem >= X64_NMNEM || nops < 0 || nops > 3) return fail(a, "bad instruction", NULL);
    a->line++;
    return instruction(a, mnem, cc, ops, nops);
}

/* ── Text front end ──────────────────────────────────────────────────────── */

static const char *const R64[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                     "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
static const char *const R32[16] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
                                     "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d" };
static const char *const R16[16] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
                                     "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w" };
static const char *const R8[16]  = { "al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil",
                                     "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b" };
static const char *const XMM[16] = { "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                                     "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15" };

static int eq(const char *s, size_t n, const char *lit) { return strlen(lit) == n && !memcmp(s, lit, n); }

/* Register names and mnemonics are looked up through small hash tables
 * built once. */
#define NAMES_CAP 1024
typedef struct name_ent { const char *name; uint8_t len; int16_t val; } name_ent;
static name_ent reg_tab[NAMES_CAP], mn_tab[NAMES_CAP];
static pthread_once_t tabs_once = PTHREAD_ONCE_INIT;

static void tab_put(name_ent *t, const char *name, int val) {
    size_t n = strlen(name);
    uint32_t k = hash_str(name, n) & (NAMES_CAP - 1);
    while (t[k].name) k = (k + 1) & (NAMES_CAP - 1);
    t[k] = (name_ent){ name, (uint8_t)n, (int16_t)val };
}
static int tab_get(const name_ent *t, const char *s, size_t n) {
    if (n > 255) return -1;
    for (uint32_t k = hash_str(s, n) & (NAMES_CAP - 1); t[k].name; k = (k + 1) & (NAMES_CAP - 1))
        if (t[k].len == n && !memcmp(t[k].name, s, n)) return t[k].val;
    return -1;
}
static void build_tabs(void) {
    static const char *const *const tabs[5] = { R64, R32, R16, R8, XMM };
    for (int t = 0; t < 5; t++)
        for (int r = 0; r < 16; r++) tab_put(reg_tab, tabs[t][r], t << 4 | r);
    for (int i = 0; i < X64_NMNEM; i++)
        if (MN[i].kind != K_JCC && MN[i].kind != K_SETCC && MN[i].kind != K_CMOV && i != X64_LOCK_XADD) tab_put(mn_tab, MN[i].name, i);
}

/* A register name: sets kind/size/reg; 0 if it is not one. */
static int parse_reg(const char *s, size_t n, cvm_x64_op *o) {
    pthread_once(&tabs_once, build_tabs);
    int v = tab_get(reg_tab, s, n);
    if (v < 0) return 0;
    static const int sizes[5] = { 8, 4, 2, 1, 16 };
    int t = v >> 4;
    o->kind = t == 4 ? X64_XMM : X64_REG;
    o->size = (uint8_t)sizes[t];
    o->reg = (uint8_t)(v & 15);
    return 1;
}

static int parse_num(const char *s, size_t n, int64_t *v) {
    int neg = 0;
    size_t i = 0;
    if (i < n && (s[i] == '-' || s[i] == '+')) { neg = s[i] == '-'; i++; }
    if (i >= n) return 0;
    uint64_t x = 0;
    if (n - i > 2 && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        for (i += 2; i < n; i++) {
            int c = s[i], d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return 0;
            x = x * 16 + (uint64_t)d;
        }
    } else {
        for (; i < n; i++) {
            if (s[i] < '0' || s[i] > '9') return 0;
            x = x * 10 + (uint64_t)(s[i] - '0');
        }
    }
    *v = (int64_t)(neg ? 0 - x : x);              /* two's complement, INT64_MIN included */
    return 1;
}

static int is_ident(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '@' || c == '$';
}

static void trim(const char **s, size_t *n) {
    while (*n && (**s == ' ' || **s == '\t')) { (*s)++; (*n)--; }
    while (*n && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t' || (*s)[*n - 1] == '\r')) (*n)--;
}

static int parse_mem(cvm_x64asm *a, const char *s, size_t n, cvm_x64_op *o) {
    o->kind = X64_MEM;
    o->base = o->index = -1;
    o->sym = NOSYM;
    const char *lb = memchr(s, '[', n);
    const char *p = s, *e = lb;
    /* prefix: [size ptr] [fs:|gs:] */
    while (p < e) {
        while (p < e && *p == ' ') p++;
        const char *q = p;
        while (q < e && *q != ' ' && *q != ':') q++;
        size_t k = (size_t)(q - p);
        if (!k) break;
        if (q < e && *q == ':') {
            if (eq(p, k, "fs")) o->seg = 0x64;
            else if (eq(p, k, "gs")) o->seg = 0x65;
            else return fail(a, "unknown segment", NULL);
            q++;
        } else if (eq(p, k, "byte")) o->size = 1;
        else if (eq(p, k, "word")) o->size = 2;
        else if (eq(p, k, "dword")) o->size = 4;
        else if (eq(p, k, "qword")) o->size = 8;
        else if (eq(p, k, "xmmword")) o->size = 16;
        else if (!eq(p, k, "ptr")) return fail(a, "bad memory operand prefix", NULL);
        p = q;
    }
    const char *rb = memchr(lb, ']', (size_t)(s + n - lb));
    if (!rb) return fail(a, "missing ']'", NULL);
    p = lb + 1;
    int regsz = 0;
    while (p < rb) {
        while (p < rb && *p == ' ') p++;
        if (p >= rb) break;
        int sign = 1;
        if (*p == '+' || *p == '-') { sign = *p == '-' ? -1 : 1; p++; }
        while (p < rb && *p == ' ') p++;
        const char *q = p;
        while (q < rb && is_ident(*q)) q++;
        size_t k = (size_t)(q - p);
        if (!k) return fail(a, "bad memory operand", NULL);
        cvm_x64_op r = { 0 };
        int64_t v;
        if (eq(p, k, "rip")) {
            o->rip = 1;
        } else if (eq(p, k, "cvm__aot_tls@tpoff")) {
            if (sign < 0) return fail(a, "bad TLS operand", NULL);
            o->tls = 1;
        } else if (parse_reg(p, k, &r)) {
            if (r.kind != X64_REG || r.size < 4 || sign < 0) return fail(a, "bad address register", NULL);
            if (regsz && regsz != r.size) return fail(a, "mixed address sizes", NULL);
            regsz = r.size;
            int scale = 0, idx = 0;
            if (q < rb && *q == '*') {
                q++;
                int sc = *q++ - '0';
                scale = sc == 1 ? 0 : sc == 2 ? 1 : sc == 4 ? 2 : sc == 8 ? 3 : -1;
                if (scale < 0) return fail(a, "bad scale", NULL);
                idx = 1;
            }
            if (!idx && o->base < 0) o->base = (int8_t)r.reg;
            else if (o->index < 0) { o->index = (int8_t)r.reg; o->scale = (uint8_t)scale; }
            else return fail(a, "too many address registers", NULL);
        } else if (parse_num(p, k, &v)) {
            o->val += sign * v;
        } else {
            if (sign < 0 || o->sym != NOSYM) return fail(a, "bad symbol in memory operand", NULL);
            uint32_t y = intern(a, p, k);
            if (y == NOSYM) return fail(a, "out of memory", NULL);
            o->sym = y;
        }
        p = q;
    }
    o->addr32 = regsz == 4;
    if (o->sym != NOSYM && !o->rip) return fail(a, "symbol '%s' needs rip", a->syms[o->sym].name);
    if (o->rip && (o->base >= 0 || o->index >= 0 || o->sym == NOSYM)) return fail(a, "bad rip operand", NULL);
    return 0;
}

static int parse_opnd(cvm_x64asm *a, const char *s, size_t n, cvm_x64_op *o) {
    memset(o, 0, sizeof *o);
    o->sym = NOSYM;
    trim(&s, &n);
    if (!n) return fail(a, "empty operand", NULL);
    if (memchr(s, '[', n)) return parse_mem(a, s, n, o);
    if (parse_reg(s, n, o)) return 0;
    if (parse_num(s, n, &o->val)) { o->kind = X64_IMM; return 0; }
    for (size_t i = 0; i < n; i++)
        if (!is_ident(s[i])) return fail(a, "bad operand", NULL);
    o->kind = X64_SYM;
    o->sym = intern(a, s, n);
    return o->sym == NOSYM ? fail(a, "out of memory", NULL) : 0;
}

static int parse_cc(const char *s, size_t n) {
    static const struct { const char *n; int cc; } T[] = {
        { "o", 0 }, { "no", 1 }, { "b", 2 }, { "c", 2 }, { "nae", 2 }, { "ae", 3 }, { "nb", 3 }, { "nc", 3 },
        { "e", 4 }, { "z", 4 }, { "ne", 5 }, { "nz", 5 }, { "be", 6 }, { "na", 6 }, { "a", 7 }, { "nbe", 7 },
        { "s", 8 }, { "ns", 9 }, { "p", 10 }, { "pe", 10 }, { "np", 11 }, { "po", 11 }, { "l", 12 }, { "nge", 12 },
        { "ge", 13 }, { "nl", 13 }, { "le", 14 }, { "ng", 14 }, { "g", 15 }, { "nle", 15 },
    };
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        if (eq(s, n, T[i].n)) return T[i].cc;
    return -1;
}

/* mnemonic id (and condition) for a name; -1 if unknown */
static int find_mnem(const char *s, size_t n, int *cc) {
    pthread_once(&tabs_once, build_tabs);
    *cc = -1;
    int i = tab_get(mn_tab, s, n);
    if (i >= 0) return i;
    if (n > 1 && s[0] == 'j' && (*cc = parse_cc(s + 1, n - 1)) >= 0) return X64_JCC;
    if (n > 3 && !memcmp(s, "set", 3) && (*cc = parse_cc(s + 3, n - 3)) >= 0) return X64_SETCC;
    if (n > 4 && !memcmp(s, "cmov", 4) && (*cc = parse_cc(s + 4, n - 4)) >= 0) return X64_CMOVCC;
    return -1;
}

static int directive(cvm_x64asm *a, const char *s, size_t n) {
    const char *p = s;
    while (p < s + n && *p != ' ' && *p != '\t') p++;
    size_t k = (size_t)(p - s);
    const char *rest = p;
    size_t rn = n - k;
    trim(&rest, &rn);
    if (eq(s, k, ".p2align")) {
        int64_t v;
        if (!parse_num(rest, rn, &v) || v < 0 || v > 6) return fail(a, "bad .p2align", NULL);
        return cvm__x64asm_align(a, 1u << v);
    }
    if (eq(s, k, ".long")) {
        while (rn) {
            const char *c = memchr(rest, ',', rn);
            size_t len = c ? (size_t)(c - rest) : rn;
            const char *t = rest;
            size_t tn = len;
            trim(&t, &tn);
            int64_t v;
            if (parse_num(t, tn, &v)) {
                if (cvm__x64asm_long(a, NOSYM, NOSYM, v)) return -1;
            } else {
                /* A or A - B */
                const char *m = memchr(t, '-', tn);
                const char *u = t;
                size_t un = m ? (size_t)(m - t) : tn;
                trim(&u, &un);
                uint32_t s1 = intern(a, u, un), s2 = NOSYM;
                if (m) {
                    const char *w = m + 1;
                    size_t wn = tn - (size_t)(w - t);
                    trim(&w, &wn);
                    s2 = intern(a, w, wn);
                    if (s2 == NOSYM) return fail(a, "out of memory", NULL);
                }
                if (s1 == NOSYM) return fail(a, "out of memory", NULL);
                if (cvm__x64asm_long(a, s1, s2, 0)) return -1;
            }
            if (!c) break;
            rn -= len + 1;
            rest = c + 1;
        }
        return 0;
    }
    if (eq(s, k, ".intel_syntax") || eq(s, k, ".text") || eq(s, k, ".section") || eq(s, k, ".globl")) return 0;
    return fail(a, "unsupported directive", NULL);
}

static int line(cvm_x64asm *a, const char *s, size_t n) {
    trim(&s, &n);
    if (!n || s[0] == '#') return 0;
    if (s[n - 1] == ':') {
        uint32_t y = intern(a, s, n - 1);
        if (y == NOSYM) return fail(a, "out of memory", NULL);
        return cvm__x64asm_define(a, y);
    }
    if (s[0] == '.') return directive(a, s, n);
    const char *end = s + n, *p = s;
    while (p < end && *p != ' ' && *p != '\t') p++;
    int locked = 0;
    if (eq(s, (size_t)(p - s), "lock")) {          /* lock prefix: the mnemonic follows */
        locked = 1;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        s = p;
        while (p < end && *p != ' ' && *p != '\t') p++;
    }
    size_t k = (size_t)(p - s);
    int cc, id = find_mnem(s, k, &cc);
    if (locked) id = id == X64_XADD ? X64_LOCK_XADD : -1;
    if (id < 0) {
        char m[32];
        snprintf(m, sizeof m, "%.*s", (int)(k < 31 ? k : 31), s);
        return fail(a, "unknown instruction '%s'", m);
    }
    cvm_x64_op o[3];
    int no = 0;
    const char *q = p;
    while (q < end && (*q == ' ' || *q == '\t')) q++;
    while (q < end) {
        if (no == 3) return fail(a, "too many operands", NULL);
        const char *c = memchr(q, ',', (size_t)(end - q));
        size_t len = c ? (size_t)(c - q) : (size_t)(end - q);
        if (parse_opnd(a, q, len, &o[no])) return -1;
        no++;
        if (!c) break;
        q = c + 1;
    }
    return instruction(a, id, cc, o, no);
}

int cvm__x64asm_parse(cvm_x64asm *a, const char *text, size_t len, int section, char *err, size_t errlen) {
    a->err = err;
    a->errlen = errlen;
    a->sec = section ? 1 : 0;
    a->line = 0;
    a->laid_out = 0;
    a->perline = 1;
    if (!text) return 0;                           /* empty (no constants, ...) */
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        a->line++;
        if (line(a, p, (size_t)(le - p))) return -1;
        p = nl ? nl + 1 : end;
    }
    return 0;
}

/* ── Layout and output ───────────────────────────────────────────────────── */

static uint32_t label_off(const cvm_x64asm *a, uint32_t s) {
    const sym *y = &a->syms[s];
    return a->s[y->sec].p[y->item].off + y->pos;
}

/* Offsets of the items of section `sec` from index `from` on: the section
 * starts at `start`, item `from` (> 0) is where it was. Returns the end. */
static uint32_t place(cvm_x64asm *a, int sec, size_t from, uint32_t start) {
    ivec *v = &a->s[sec];
    uint32_t cur = from && from < v->n ? v->p[from].off : start;
    for (size_t i = from; i < v->n; i++) {
        item *p = &v->p[i];
        p->off = cur;
        switch (p->kind) {
        case IT_BR: p->len = !p->big ? 2u : p->cc == 16 ? 5u : 6u; break;
        case IT_ALIGN: p->len = (p->align - (cur & (p->align - 1u))) & (p->align - 1u); break;
        default: break;
        }
        cur += p->len;
    }
    return cur;
}

size_t cvm__x64asm_layout(cvm_x64asm *a, char *err, size_t errlen) {
    a->err = err;
    a->errlen = errlen;
    if (a->failed) {
        if (err && errlen) snprintf(err, errlen, "%s", a->msg);
        return (size_t)-1;
    }
    cvm__x64asm_flush(a);
    a->line = 0;
    char nb[32];
    for (size_t i = 0; i < a->nsyms; i++)
        if (!a->syms[i].defined) { fail(a, "undefined symbol '%s'", sym_name(a, (uint32_t)i, nb, sizeof nb)); return (size_t)-1; }
    for (int sec = 0; sec < 2; sec++)
        for (size_t i = 0; i < a->s[sec].n; i++) {
            const item *p = &a->s[sec].p[i];
            if ((p->kind == IT_BR && a->syms[p->sym].ext)
                || (p->kind == IT_LONG && p->sym != NOSYM && (a->syms[p->sym].ext || (p->sym2 != NOSYM && a->syms[p->sym2].ext)))) {
                a->line = p->line;
                fail(a, "bad use of an external symbol", NULL);
                return (size_t)-1;
            }
        }
    /* Jumps start short; those that do not reach grow, which moves what
     * follows them, until nothing changes (as GNU as does). */
    item *code = a->s[0].p;
    uint32_t end = place(a, 0, 0, 0);
    for (;;) {
        size_t first = (size_t)-1;
        for (size_t k = 0; k < a->nbr; k++) {
            item *p = &code[a->br[k]];
            if (p->big) continue;
            int64_t d = (int64_t)label_off(a, p->sym) - (int64_t)(p->off + 2);
            if (!fits8(d)) { p->big = 1; if (a->br[k] < first) first = a->br[k]; }
        }
        if (first == (size_t)-1) break;
        end = place(a, 0, first, 0);
    }
    a->data_start = (end + 15) & ~15u;
    a->size = place(a, 1, 0, a->data_start);
    a->laid_out = 1;
    return a->size;
}

static const uint8_t NOPS[11][11] = {
    { 0x90 }, { 0x66, 0x90 }, { 0x0F, 0x1F, 0x00 }, { 0x0F, 0x1F, 0x40, 0x00 }, { 0x0F, 0x1F, 0x44, 0x00, 0x00 },
    { 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 }, { 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00 },
    { 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 }, { 0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
    { 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
    { 0x66, 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
};

int cvm__x64asm_emit(cvm_x64asm *a, uint8_t *out, uint64_t base, char *err, size_t errlen) {
    a->err = err;
    a->errlen = errlen;
    if (!a->laid_out) { a->line = 0; return fail(a, "not laid out", NULL); }
    memset(out, 0xCC, a->size);
    char nb[32];
    for (int sec = 0; sec < 2; sec++)
    for (size_t i = 0; i < a->s[sec].n; i++) {
        const item *p = &a->s[sec].p[i];
        uint8_t *d = out + p->off;
        a->line = p->line;
        switch (p->kind) {
        case IT_BYTES:
            memcpy(d, a->pool + p->bytes, p->len);
            break;
        case IT_BR: {
            int64_t v = (int64_t)label_off(a, p->sym) - (int64_t)(p->off + p->len);
            if (!p->big) { d[0] = (uint8_t)(p->cc == 16 ? 0xEB : 0x70 + p->cc); d[1] = (uint8_t)v; }
            else if (p->cc == 16) { d[0] = 0xE9; for (int k = 0; k < 4; k++) d[1 + k] = (uint8_t)((uint64_t)v >> (8 * k)); }
            else { d[0] = 0x0F; d[1] = (uint8_t)(0x80 + p->cc); for (int k = 0; k < 4; k++) d[2 + k] = (uint8_t)((uint64_t)v >> (8 * k)); }
            break;
        }
        case IT_ALIGN:
            if (sec == 0) {
                unsigned n = p->len;
                uint8_t *q = d;
                while (n) {
                    unsigned k = n > 11 ? 11 : n;
                    memcpy(q, NOPS[k - 1], k);
                    q += k;
                    n -= k;
                }
            } else {
                memset(d, 0, p->len);
            }
            break;
        case IT_LONG: {
            int64_t v = p->sym2 != NOSYM ? (int64_t)label_off(a, p->sym) - (int64_t)label_off(a, p->sym2)
                                         : (int64_t)(base + label_off(a, p->sym));
            for (int k = 0; k < 4; k++) d[k] = (uint8_t)((uint64_t)v >> (8 * k));
            break;
        }
        default:
            break;
        }
    }
    /* the rel32 fields */
    for (int sec = 0; sec < 2; sec++)
        for (size_t i = 0; i < a->fx[sec].n; i++) {
            const fixup *f = &a->fx[sec].p[i];
            const item *p = &a->s[sec].p[f->item];
            const sym *s = &a->syms[f->sym];
            a->line = p->line;
            uint64_t target = s->ext ? s->value : base + label_off(a, f->sym);
            int64_t v = (int64_t)(target - (base + p->off + f->end)) + f->add;
            if (!fits32(v)) return fail(a, "'%s' is out of rel32 range", sym_name(a, f->sym, nb, sizeof nb));
            uint8_t *d = out + p->off + f->pos;
            for (int k = 0; k < 4; k++) d[k] = (uint8_t)((uint64_t)v >> (8 * k));
        }
    return 0;
}

int cvm__x64asm_symoff(const cvm_x64asm *a, uint32_t s, uint32_t *off) {
    if (s >= a->nsyms || !a->syms[s].defined || a->syms[s].ext || !a->laid_out) return -1;
    *off = label_off(a, s);
    return 0;
}

int cvm__x64asm_label(const cvm_x64asm *a, const char *name, uint32_t *off) {
    return cvm__x64asm_symoff(a, lookup(a, name), off);
}

int cvm__x64asm_line_at(const cvm_x64asm *a, uint32_t off, int *section, uint32_t *ln) {
    for (int sec = 0; sec < 2; sec++)
    for (size_t i = 0; i < a->s[sec].n; i++) {
        const item *p = &a->s[sec].p[i];
        if (p->kind == IT_ALIGN) continue;
        if (off >= p->off && off < p->off + p->len) { *section = sec; *ln = p->line; return 0; }
    }
    return -1;
}

uint32_t cvm__x64asm_data_start(const cvm_x64asm *a) { return a->data_start; }
