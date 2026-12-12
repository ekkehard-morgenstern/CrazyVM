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
 * disasm.c — instruction formatting and module listing.
 */
#include "cvm/disasm.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ── Small string builder ────────────────────────────────────────────────── */
typedef struct sbuf { char *p; size_t len, cap; size_t total; } sbuf;

static void sb_printf(sbuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t room = b->len < b->cap ? b->cap - b->len : 0;
    int n = vsnprintf(room ? b->p + b->len : NULL, room, fmt, ap);
    va_end(ap);
    if (n > 0) b->len += (size_t)n;
}

/* ── Instruction formatting ──────────────────────────────────────────────── */

int cvm_format_mnemonic(const cvm_insn *in, char *buf, size_t len) {
    const cvm_opinfo *o = &cvm_opinfo_table[in->opcode];
    sbuf b = { buf, 0, len, 0 };
    if (len) buf[0] = '\0';
    sb_printf(&b, "%s", in->subop >= 0 ? cvm_subop_table[in->subop].mnemonic : o->mnemonic);
    if ((o->flags & CVM_F_ATOMIC) && in->size >= 0) sb_printf(&b, ".%s", cvm_size_suffix[in->size]);
    if ((o->flags & (CVM_F_ATOMIC | CVM_F_ORDER)) && in->order >= 0)
        sb_printf(&b, ".%s", cvm_order_suffix[in->order]);
    if (in->lane >= 0) sb_printf(&b, ".%s", cvm_lane_suffix[in->lane]);
    return (int)b.len;
}

static void reg_name(sbuf *b, unsigned file, unsigned reg, int raw) {
    if (file == CVM_OPND_VREG) sb_printf(b, "v%u", reg);
    else if (raw)              sb_printf(b, "r%u", reg);
    else                       sb_printf(b, "%s", cvm_gpr_names[reg & 15]);
}

static void signed_disp(sbuf *b, int64_t d) {
    if (d > 0)      sb_printf(b, " + %" PRId64, d);
    else if (d < 0) sb_printf(b, " - %" PRId64, -d);
}

/* Print a float literal so that the assembler reproduces the exact bits:
 * shortest decimal that round-trips, "inf", or raw bits (0x...) for NaN. */
static void float_lit(sbuf *b, uint64_t bits, int is64) {
    char tmp[64];
    if (is64) {
        double d;
        memcpy(&d, &bits, 8);
        if (isnan(d)) { sb_printf(b, "0x%016" PRIX64, bits); return; }
        if (isinf(d)) { sb_printf(b, "%sinf", d < 0 ? "-" : ""); return; }
        for (int prec = 1; prec <= 17; prec++) {
            snprintf(tmp, sizeof tmp, "%.*g", prec, d);
            if (strtod(tmp, NULL) == d) break;
        }
    } else {
        float f;
        uint32_t u = (uint32_t)bits;
        memcpy(&f, &u, 4);
        if (isnan(f)) { sb_printf(b, "0x%08" PRIX32, u); return; }
        if (isinf(f)) { sb_printf(b, "%sinf", f < 0 ? "-" : ""); return; }
        for (int prec = 1; prec <= 9; prec++) {
            snprintf(tmp, sizeof tmp, "%.*g", prec, (double)f);
            if (strtof(tmp, NULL) == f) break;
        }
    }
    /* make sure it reads as a float literal, not an integer */
    if (!strpbrk(tmp, ".eEn")) strcat(tmp, ".0");
    sb_printf(b, "%s", tmp);
}

static void name_or(sbuf *b, const char *(*fn)(void *, uint32_t), void *ctx, uint32_t idx, const char *fallback) {
    const char *n = fn ? fn(ctx, idx) : NULL;
    if (n) sb_printf(b, "%s", n);
    else   sb_printf(b, "%s#%" PRIu32, fallback, idx);
}

static void label_or(sbuf *b, const cvm_names *names, int64_t rel) {
    const char *n = names && names->label ? names->label(names->ctx, rel) : NULL;
    if (n) sb_printf(b, "%s", n);
    else   sb_printf(b, "@%+" PRId64, rel);
}

int cvm_format_insn(const cvm_insn *in, const cvm_names *names, int raw, char *buf, size_t len) {
    sbuf b = { buf, 0, len, 0 };
    if (len) buf[0] = '\0';
    char mn[48];
    cvm_format_mnemonic(in, mn, sizeof mn);
    sb_printf(&b, "%s", mn);
    void *ctx = names ? names->ctx : NULL;

    size_t mlen = strlen(mn);
    for (int i = 0; i < in->nops; i++) {
        const cvm_operand *t = &in->tmpl[i];
        const cvm_opval *v = &in->val[i];
        if (i == 0) sb_printf(&b, "%*s", mlen < 11 ? (int)(12 - mlen) : 1, "");   /* operand column */
        else        sb_printf(&b, ", ");
        switch ((cvm_opnd_kind)t->kind) {
        case CVM_OPND_GPR:  reg_name(&b, CVM_OPND_GPR, v->reg, raw); break;
        case CVM_OPND_VREG: reg_name(&b, CVM_OPND_VREG, v->reg, raw); break;
        case CVM_OPND_LREG:
            reg_name(&b, (in->lane >= CVM_LANE_S) ? CVM_OPND_VREG : CVM_OPND_GPR, v->reg, raw);
            break;
        case CVM_OPND_MEM_D16: case CVM_OPND_MEM_D12X8: case CVM_OPND_MEM_BASE:
            sb_printf(&b, "[");
            reg_name(&b, CVM_OPND_GPR, v->reg, raw);
            signed_disp(&b, v->disp);
            sb_printf(&b, "]");
            break;
        case CVM_OPND_MEM_IDX:
            sb_printf(&b, "[");
            reg_name(&b, CVM_OPND_GPR, v->reg, raw);
            sb_printf(&b, " + ");
            reg_name(&b, CVM_OPND_GPR, v->reg2, raw);
            if (v->scale) sb_printf(&b, "<<%u", v->scale);
            signed_disp(&b, v->disp);
            sb_printf(&b, "]");
            break;
        case CVM_OPND_S8: case CVM_OPND_U8: case CVM_OPND_S16: case CVM_OPND_U5:
        case CVM_OPND_U6: case CVM_OPND_S20: case CVM_OPND_U24: case CVM_OPND_BIT6:
        case CVM_OPND_VSH: case CVM_OPND_LANE: case CVM_OPND_FRAME:
            sb_printf(&b, "%" PRId64, v->v);
            break;
        case CVM_OPND_LIT32:
            sb_printf(&b, "%" PRId64, v->v);
            break;
        case CVM_OPND_REL12: case CVM_OPND_REL16: case CVM_OPND_REL24:
            label_or(&b, names, v->v);
            break;
        case CVM_OPND_FN20: case CVM_OPND_FN24:
            name_or(&b, names ? names->func : NULL, ctx, (uint32_t)v->v, "func");
            break;
        case CVM_OPND_IMP24:
            name_or(&b, names ? names->import : NULL, ctx, (uint32_t)v->v, "import");
            break;
        case CVM_OPND_SYM20:
            name_or(&b, names ? names->sym : NULL, ctx, (uint32_t)v->v, "sym");
            break;
        case CVM_OPND_MASK: {
            sb_printf(&b, "{");
            int first = 1;
            for (unsigned s = 0; s < 6; s++)
                if (v->v & (1 << s)) {
                    if (raw) sb_printf(&b, "%sr%u", first ? "" : ", ", 9 + s);
                    else     sb_printf(&b, "%ss%u", first ? "" : ", ", s);
                    first = 0;
                }
            sb_printf(&b, "}");
            break;
        }
        case CVM_OPND_TABLE:
            sb_printf(&b, "[");
            for (uint32_t k = 0; k < in->ntable; k++) {
                if (k) sb_printf(&b, ", ");
                label_or(&b, names, in->table[k]);
            }
            sb_printf(&b, "]");
            break;
        case CVM_OPND_LIT64:  sb_printf(&b, "0x%" PRIX64, v->lit[0]); break;
        case CVM_OPND_FLIT32: float_lit(&b, v->lit[0], 0); break;
        case CVM_OPND_FLIT64: float_lit(&b, v->lit[0], 1); break;
        case CVM_OPND_LIT128: sb_printf(&b, "0x%016" PRIX64 "%016" PRIX64, v->lit[1], v->lit[0]); break;
        default: sb_printf(&b, "?"); break;
        }
    }
    return (int)b.len;
}

/* ── Module listing ──────────────────────────────────────────────────────── */

static int valid_ident(const char *s) {
    if (!s || !*s) return 0;
    if (!(isalpha((unsigned char)*s) || *s == '_' || *s == '$')) return 0;
    for (const char *p = s; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '$' || *p == '.')) return 0;
    return 1;
}

/* Choose printable, unique names: the stored name if usable, else prefix<N>. */
static char **make_names(size_t n, const char *(*get)(const cvm_module *, size_t),
                         const cvm_module *m, const char *prefix) {
    char **out = calloc(n ? n : 1, sizeof *out);
    for (size_t i = 0; i < n; i++) {
        const char *s = get(m, i);
        int ok = valid_ident(s);
        for (size_t j = 0; ok && j < i; j++)
            if (strcmp(out[j], s) == 0) ok = 0;
        char tmp[32];
        if (!ok) snprintf(tmp, sizeof tmp, "%s%zu", prefix, i);
        const char *src = ok ? s : tmp;
        out[i] = malloc(strlen(src) + 1);
        strcpy(out[i], src);
    }
    return out;
}
static const char *get_func(const cvm_module *m, size_t i)   { return m->funcs[i].name; }
static const char *get_sym(const cvm_module *m, size_t i)    { return m->syms[i].name; }
static const char *get_import(const cvm_module *m, size_t i) { return m->imports[i].name; }

static void free_names(char **v, size_t n) {
    for (size_t i = 0; i < n; i++) free(v[i]);
    free(v);
}

static void print_quoted(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p == '\n') fputs("\\n", out);
        else if (*p == '\t') fputs("\\t", out);
        else if (*p < 0x20 || *p == 0x7F) fprintf(out, "\\x%02X", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}

typedef struct lst_ctx {
    const cvm_module *m;
    char **fnames, **snames, **inames;
    /* current function, for labels */
    const uint8_t *is_target;   /* per word of the function */
    int64_t cur;                /* word offset of the instruction being printed */
    uint32_t fwords;
    char lbuf[32];
} lst_ctx;

static const char *cb_label(void *c, int64_t rel) {
    lst_ctx *x = c;
    int64_t t = x->cur + rel;
    if (t < 0 || t >= (int64_t)x->fwords) return NULL;
    snprintf(x->lbuf, sizeof x->lbuf, ".L%" PRId64, t);
    return x->lbuf;
}
static const char *cb_func(void *c, uint32_t i)   { lst_ctx *x = c; return i < x->m->nfuncs ? x->fnames[i] : NULL; }
static const char *cb_import(void *c, uint32_t i) { lst_ctx *x = c; return i < x->m->nimports ? x->inames[i] : NULL; }
static const char *cb_sym(void *c, uint32_t i)    { lst_ctx *x = c; return i < x->m->nsyms ? x->snames[i] : NULL; }

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

static void print_header(const cvm_module *m, FILE *out, lst_ctx *x) {
    fprintf(out, "; CrazyVM module, disassembled by cvm-dis\n");
    fprintf(out, "; uuid ");
    for (int i = 0; i < 16; i++) fprintf(out, "%02x", m->uuid[i]);
    fprintf(out, "\n\n");
    if (m->name) {
        fprintf(out, ".module ");
        if (valid_ident(m->name)) fprintf(out, "%s\n", m->name);
        else { print_quoted(out, m->name); fputc('\n', out); }
    }
    fprintf(out, ".profile %s\n", m->profile == CVM_PROFILE_SANDBOX ? "sandbox" : "native");
    if (m->flags) {
        static const char *fl[] = { "deterministic", "imprecise_traps", "auto_poll", "no_threads" };
        fprintf(out, ".flags");
        for (int i = 0; i < 4; i++) if (m->flags & (1u << i)) fprintf(out, " %s", fl[i]);
        if (m->flags & ~0xFu) fprintf(out, " 0x%" PRIX32, m->flags & ~0xFu);
        fputc('\n', out);
    }
    if (m->extensions) fprintf(out, ".extensions 0x%" PRIX64 "\n", m->extensions);
    if (m->min_stack)  fprintf(out, ".stack %" PRIu32 "\n", m->min_stack);
    if (m->min_alloca) fprintf(out, ".allocastack %" PRIu32 "\n", m->min_alloca);
    if (m->mem_initial || m->mem_max)
        fprintf(out, ".memory %" PRIu32 ", %" PRIu32 "\n", m->mem_initial, m->mem_max);
    if (m->entry_func != CVM_NO_ENTRY && m->entry_func < m->nfuncs)
        fprintf(out, ".entry %s\n", x->fnames[m->entry_func]);

    for (size_t i = 0; i < m->nimports; i++) {
        const cvm_import *im = &m->imports[i];
        fprintf(out, ".import %s = ", x->inames[i]);
        print_quoted(out, im->module);
        fputc('.', out);
        print_quoted(out, im->name);
        if (im->n_iparams)  fprintf(out, " iparams=%u", im->n_iparams);
        if (im->n_vparams)  fprintf(out, " vparams=%u", im->n_vparams);
        if (im->n_iresults) fprintf(out, " iresults=%u", im->n_iresults);
        if (im->n_vresults) fprintf(out, " vresults=%u", im->n_vresults);
        if (im->flags & CVM_IF_MAY_TRAP) fprintf(out, " may_trap");
        if (im->flags & CVM_IF_PURE)     fprintf(out, " pure");
        if (im->flags & CVM_IF_NOALLOC)  fprintf(out, " noalloc");
        fputc('\n', out);
    }
}

static const cvm_reloc *reloc_at(const cvm_module *m, uint64_t off) {
    for (size_t i = 0; i < m->nrelocs; i++)
        if (m->relocs[i].site == off) return &m->relocs[i];
    return NULL;
}

static int sym_label_at(const cvm_module *m, uint64_t off) {
    for (size_t i = 0; i < m->nsyms; i++)
        if (m->syms[i].offset == off) return 1;
    return 0;
}

static void print_sym_labels(const cvm_module *m, FILE *out, lst_ctx *x, uint64_t off) {
    for (size_t i = 0; i < m->nsyms; i++)
        if (m->syms[i].offset == off) fprintf(out, "%s:\n", x->snames[i]);
}

static void print_data(const cvm_module *m, FILE *out, lst_ctx *x) {
    if (m->data_total == 0 && m->nsyms == 0 && m->data_align == 16) return;
    fprintf(out, "\n.data\n");
    if (m->data_align != 16) fprintf(out, ".align %" PRIu32 "\n", m->data_align);
    for (size_t i = 0; i < m->nsyms; i++) {
        fprintf(out, ".sym %s", x->snames[i]);
        if (m->syms[i].flags & CVM_SF_EXPORTED)     fprintf(out, " export");
        if (m->syms[i].flags & CVM_SF_READONLY)     fprintf(out, " readonly");
        if (m->syms[i].flags & CVM_SF_THREAD_LOCAL) fprintf(out, " threadlocal");
        fputc('\n', out);
    }

    uint64_t off = 0;
    while (off < m->data_init) {
        print_sym_labels(m, out, x, off);
        const cvm_reloc *r = reloc_at(m, off);
        if (r) {
            int64_t addend = 0;
            for (int k = 7; k >= 0; k--) addend = (int64_t)((uint64_t)addend << 8 | m->data[off + k]);
            if (r->kind == CVM_RELOC_FUNC) fprintf(out, "    .fnref  %s", x->fnames[r->target]);
            else                           fprintf(out, "    .quad   %s", x->snames[r->target]);
            if (addend > 0) fprintf(out, " + %" PRId64, addend);
            if (addend < 0) fprintf(out, " - %" PRIu64, (uint64_t)0 - (uint64_t)addend);
            fputc('\n', out);
            off += 8;
            continue;
        }
        /* run of bytes up to the next label or relocation (max 16 per line) */
        uint64_t end = off + 1;
        while (end < m->data_init && end - off < 16 && !sym_label_at(m, end) && !reloc_at(m, end)) end++;
        /* printable text? */
        int text = end - off >= 4;
        for (uint64_t k = off; k < end && text; k++)
            if ((m->data[k] < 0x20 && m->data[k] != '\n' && m->data[k] != '\t') || m->data[k] >= 0x7F) text = 0;
        if (text) {
            fprintf(out, "    .ascii  \"");
            for (uint64_t k = off; k < end; k++) {
                if (m->data[k] == '\n') fputs("\\n", out);
                else if (m->data[k] == '\t') fputs("\\t", out);
                else {
                    if (m->data[k] == '"' || m->data[k] == '\\') fputc('\\', out);
                    fputc(m->data[k], out);
                }
            }
            fprintf(out, "\"\n");
        } else {
            fprintf(out, "    .byte   ");
            for (uint64_t k = off; k < end; k++)
                fprintf(out, "%s0x%02X", k == off ? "" : ", ", m->data[k]);
            fputc('\n', out);
        }
        off = end;
    }
    /* symbols exactly at the end of the initialized data */
    if (m->data_total == m->data_init) print_sym_labels(m, out, x, m->data_init);

    if (m->data_total > m->data_init) {
        uint64_t base = align_up(m->data_init, m->data_align);
        if (base > m->data_total) {
            fprintf(out, "; warning: BSS layout cannot be represented\n");
            return;
        }
        for (size_t i = 0; i < m->nsyms; i++)
            if (m->syms[i].offset >= m->data_init && m->syms[i].offset < base)
                fprintf(out, "; warning: symbol %s lies in padding before BSS\n", x->snames[i]);
        fprintf(out, "\n.bss\n");
        uint64_t pos = base;
        for (;;) {
            /* next symbol offset >= pos */
            uint64_t next = m->data_total;
            for (size_t i = 0; i < m->nsyms; i++)
                if (m->syms[i].offset >= pos && m->syms[i].offset < next) next = m->syms[i].offset;
            if (next > pos) { fprintf(out, "    .zero   %" PRIu64 "\n", next - pos); pos = next; }
            if (pos >= m->data_total) break;
            print_sym_labels(m, out, x, pos);
            uint64_t after = m->data_total;
            for (size_t i = 0; i < m->nsyms; i++)
                if (m->syms[i].offset > pos && m->syms[i].offset < after) after = m->syms[i].offset;
            fprintf(out, "    .zero   %" PRIu64 "\n", after - pos);
            pos = after;
            if (pos >= m->data_total) break;
        }
        print_sym_labels(m, out, x, m->data_total);
    }
}

/* Per-word decode state for one function. */
typedef struct wordinfo { uint8_t start, ok, target; uint32_t n; } wordinfo;

static void print_function(const cvm_module *m, FILE *out, lst_ctx *x, size_t fi,
                           const cvm_disasm_opts *opts) {
    const cvm_func *f = &m->funcs[fi];
    const uint32_t *code = m->code + f->code_offset;
    uint32_t nw = f->code_words;
    wordinfo *wi = calloc(nw ? nw : 1, sizeof *wi);
    cvm_insn in;

    /* Pass 1: decode linearly. */
    for (uint32_t pc = 0; pc < nw;) {
        unsigned n = cvm_decode(code + pc, nw - pc, &in);
        wi[pc].start = 1;
        wi[pc].ok = n != 0;
        wi[pc].n = n ? n : 1;
        pc += wi[pc].n;
    }
    /* Pass 2: every target must be an instruction start; otherwise print the
     * instruction as raw words (which only adds starts, so iterate). */
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t pc = 0; pc < nw; pc++) {
            if (!wi[pc].start || !wi[pc].ok) continue;
            cvm_decode(code + pc, nw - pc, &in);
            int bad = 0;
            for (int i = 0; i < in.nops; i++) {
                cvm_opnd_kind k = (cvm_opnd_kind)in.tmpl[i].kind;
                if (k == CVM_OPND_REL12 || k == CVM_OPND_REL16 || k == CVM_OPND_REL24) {
                    int64_t t = (int64_t)pc + in.val[i].v;
                    if (t < 0 || t >= nw || !wi[t].start) bad = 1;
                } else if (k == CVM_OPND_TABLE) {
                    for (uint32_t e = 0; e < in.ntable; e++) {
                        int64_t t = (int64_t)pc + in.table[e];
                        if (t < 0 || t >= nw || !wi[t].start) bad = 1;
                    }
                }
            }
            if (bad) {
                for (uint32_t k = 0; k < wi[pc].n; k++) { wi[pc + k].start = 1; wi[pc + k].ok = 0; wi[pc + k].n = 1; }
                changed = 1;
            }
        }
    }
    /* Pass 3: mark targets. */
    for (uint32_t pc = 0; pc < nw; pc++) {
        if (!wi[pc].start || !wi[pc].ok) continue;
        cvm_decode(code + pc, nw - pc, &in);
        for (int i = 0; i < in.nops; i++) {
            cvm_opnd_kind k = (cvm_opnd_kind)in.tmpl[i].kind;
            if (k == CVM_OPND_REL12 || k == CVM_OPND_REL16 || k == CVM_OPND_REL24)
                wi[pc + in.val[i].v].target = 1;
            else if (k == CVM_OPND_TABLE)
                for (uint32_t e = 0; e < in.ntable; e++) wi[pc + in.table[e]].target = 1;
        }
    }

    fprintf(out, "\n.func %s", x->fnames[fi]);
    if (f->flags & CVM_FF_EXPORTED)    fprintf(out, " export");
    if (f->flags & CVM_FF_COLD)        fprintf(out, " cold");
    if (f->flags & CVM_FF_INLINE_HINT) fprintf(out, " inline");
    if (f->flags & CVM_FF_NORETURN)    fprintf(out, " noreturn");
    if (f->n_iparams)  fprintf(out, " iparams=%u", f->n_iparams);
    if (f->n_vparams)  fprintf(out, " vparams=%u", f->n_vparams);
    if (f->n_iresults) fprintf(out, " iresults=%u", f->n_iresults);
    if (f->n_vresults) fprintf(out, " vresults=%u", f->n_vresults);
    if (f->stack_arg_bytes) fprintf(out, " stackargs=%u", f->stack_arg_bytes);
    if (f->hotness)    fprintf(out, " hotness=%" PRIu32, f->hotness);
    fputc('\n', out);

    cvm_names names = { cb_label, cb_func, cb_import, cb_sym, x };
    x->is_target = NULL;
    x->fwords = nw;
    char line[1024];
    for (uint32_t pc = 0; pc < nw; pc += wi[pc].n) {
        if (wi[pc].target) fprintf(out, ".L%" PRIu32 ":\n", pc);
        int len;
        if (wi[pc].ok) {
            cvm_decode(code + pc, nw - pc, &in);
            x->cur = pc;
            len = cvm_format_insn(&in, &names, opts->raw_regs, line, sizeof line);
        } else {
            len = snprintf(line, sizeof line, ".inst       0x%08" PRIX32, code[pc]);
        }
        if (opts->no_comments) {
            fprintf(out, "    %s\n", line);
        } else {
            fprintf(out, "    %-40s ; %04" PRIX32 ":", line, pc);
            uint32_t shown = wi[pc].n < 5 ? wi[pc].n : 5;
            for (uint32_t k = 0; k < shown; k++) fprintf(out, " %08" PRIX32, code[pc + k]);
            if (wi[pc].n > shown) fprintf(out, " ...");
            fputc('\n', out);
        }
        (void)len;
    }
    fprintf(out, ".endfunc\n");
    free(wi);
}

int cvm_disasm_module(const cvm_module *m, FILE *out, const cvm_disasm_opts *opts) {
    static const cvm_disasm_opts defaults = { 0, 0 };
    if (!opts) opts = &defaults;
    lst_ctx x = { 0 };
    x.m = m;
    x.fnames = make_names(m->nfuncs, get_func, m, "f");
    x.snames = make_names(m->nsyms, get_sym, m, "sym");
    x.inames = make_names(m->nimports, get_import, m, "imp");

    print_header(m, out, &x);
    print_data(m, out, &x);

    /* exports not expressed by "export" attributes */
    for (size_t i = 0; i < m->nexports; i++) {
        const cvm_export *e = &m->exports[i];
        int covered = 0;
        if (e->kind == CVM_EXPORT_FUNC)
            covered = (m->funcs[e->index].flags & CVM_FF_EXPORTED) && e->name &&
                      strcmp(e->name, x.fnames[e->index]) == 0;
        else
            covered = (m->syms[e->index].flags & CVM_SF_EXPORTED) && e->name &&
                      strcmp(e->name, x.snames[e->index]) == 0;
        if (covered) continue;
        fprintf(out, ".export ");
        print_quoted(out, e->name);
        fprintf(out, " = %s %s\n", e->kind == CVM_EXPORT_FUNC ? "func" : "sym",
                e->kind == CVM_EXPORT_FUNC ? x.fnames[e->index] : x.snames[e->index]);
    }

    if (m->nfuncs) fprintf(out, "\n.text\n");
    uint32_t expect = 0;
    for (size_t i = 0; i < m->nfuncs; i++) {
        if (m->funcs[i].code_offset != expect)
            fprintf(out, "; note: code gap or overlap before this function (offset %" PRIu32 ")\n",
                    m->funcs[i].code_offset);
        print_function(m, out, &x, i, opts);
        expect = m->funcs[i].code_offset + m->funcs[i].code_words;
    }

    free_names(x.fnames, m->nfuncs);
    free_names(x.snames, m->nsyms);
    free_names(x.inames, m->nimports);
    return 0;
}
