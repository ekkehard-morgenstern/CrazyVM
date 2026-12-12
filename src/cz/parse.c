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

/* Cz parser (08-language.md §7, §8).
 *
 * One function per grammar rule, more or less; each counts the rules it
 * applies (RULE) so the tests can check that every rule is exercised.
 * Children are collected on one stack while a rule is parsed and copied into
 * the arena when its node is closed.
 *
 * Typedef names: the grammar's "decide" points need to know which
 * identifiers name types. The parser keeps a scope stack of all declared
 * names (a later declaration of an ordinary name hides a type name).
 *
 * Errors: the first error sets `panic`; everything unwinds to the nearest
 * block, struct body or file level, which skips to the next ";" or "}" at
 * its own brace depth and goes on. */
#define _XOPEN_SOURCE 700         /* realpath */

#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "parse.h"
#include "sema.h"

static const char *const node_names[] = {
#define CZ_NODE(id) #id,
#include "nodes.def"
};
static const char *const rule_names[] = {
#define CZ_RULE(name) #name,
#include "rules.def"
};

const char *cz_node_name(int kind) { return kind >= 0 && kind < CZ_N_COUNT ? node_names[kind] : "?"; }
const char *cz_rule_name(int rule) { return rule >= 0 && rule < CZ_R_COUNT ? rule_names[rule] : NULL; }

/* ── State ───────────────────────────────────────────────────────────────── */

typedef struct nslot { const char *s; uint32_t len; int32_t head; } nslot;      /* name -> newest entry */
typedef struct nent { const char *s; uint32_t len; int32_t prev; bool type; } nent;

typedef struct ps {
    cz_ctx *c;
    cz_lexer *L;
    const cz_parse_opts *o;
    unsigned *hits, dummy[CZ_R_COUNT];
    const cz_token *t;          /* the tokens of the file being parsed */
    size_t n, i;
    int brace;                  /* "{" depth at the current token */
    bool panic;
    int depth;
    cz_node *none;
    cz_node **stk;              /* children being collected */
    size_t sp, cap;
    nslot *slots;               /* names in scope: open hashing on the spelling */
    size_t nslots, used;
    nent *ents;
    size_t nents, capents;
    size_t *scopes;
    size_t nscopes, capscopes;
    char **seen;                /* real paths of the files read */
    size_t nseen;
} ps;

#define RULE(r) (p->hits[CZ_R_##r]++)

static void *grow(void *v, size_t *cap, size_t need, size_t size) {
    if (need <= *cap) return v;
    size_t c = *cap ? *cap : 16;
    while (c < need) c *= 2;
    v = realloc(v, c * size);
    if (!v) { fputs("czc: out of memory\n", stderr); abort(); }
    *cap = c;
    return v;
}

/* ── Tokens ──────────────────────────────────────────────────────────────── */

static const cz_token *tk(ps *p) { return &p->t[p->i]; }
static const cz_token *la(ps *p, size_t k) { return &p->t[p->i + k < p->n ? p->i + k : p->n - 1]; }
static int K(ps *p) { return p->t[p->i].kind; }

static void next(ps *p) {
    int k = K(p);
    if (k == CZ_T_EOF) return;
    if (k == CZ_P_LBRACE) p->brace++;
    else if (k == CZ_P_RBRACE && p->brace > 0) p->brace--;
    p->i++;
}

static bool accept(ps *p, int k) {
    if (K(p) != k) return false;
    next(p);
    return true;
}

static void describe(const cz_token *t, char *b, size_t n) {
    switch (t->kind) {
    case CZ_T_EOF: snprintf(b, n, "end of file"); break;
    case CZ_T_IDENT: snprintf(b, n, "identifier '%.*s'", t->len > 40 ? 40 : (int)t->len, t->text); break;
    case CZ_T_INT: case CZ_T_FLOAT: case CZ_T_CHAR:
        snprintf(b, n, "constant '%.*s'", t->len > 40 ? 40 : (int)t->len, t->text);
        break;
    case CZ_T_STRING: snprintf(b, n, "string literal"); break;
    case CZ_T_PRAGMA: snprintf(b, n, "#pragma"); break;
    default: snprintf(b, n, "'%s'", cz_tok_name(t->kind)); break;
    }
}

/* Report an error unless one is already being recovered from. */
static void report(ps *p, const cz_token *t, const char *fmt, ...) CZ_PRINTF(3, 4);
static void report(ps *p, const cz_token *t, const char *fmt, ...) {
    if (p->panic) return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    cz_error(p->c, t->pos, "%s", msg);
}

#define FAIL(p, t, ...) do { report(p, t, __VA_ARGS__); (p)->panic = true; } while (0)

static bool expect(ps *p, int k, const char *where) {
    if (p->panic) return false;                 /* leave the token to the recovery */
    if (accept(p, k)) return true;
    char d[96];
    describe(tk(p), d, sizeof d);
    FAIL(p, tk(p), "expected '%s' %s, found %s", cz_tok_name(k), where, d);
    return false;
}

/* Skip to brace depth d and past the next ";" there, or past a "}" that
 * returns to depth d (the end of a function body, say), or to a "}" that
 * would leave depth d (not consumed: it closes the enclosing block). */
static void sync_to(ps *p, int d) {
    while (K(p) != CZ_T_EOF) {
        int k = K(p);
        if (k == CZ_P_RBRACE && p->brace == d) break;
        next(p);
        if ((k == CZ_P_SEMI || k == CZ_P_RBRACE) && p->brace == d) break;
    }
}

static bool enter(ps *p) {
    if (p->depth >= CZ_MAX_NESTING) {
        FAIL(p, tk(p), "nesting is too deep (more than %d levels)", CZ_MAX_NESTING);
        return false;
    }
    p->depth++;
    return true;
}
#define LEAVE (p->depth--)

/* ── Nodes ───────────────────────────────────────────────────────────────── */

static void push(ps *p, cz_node *n) {
    p->stk = grow(p->stk, &p->cap, p->sp + 1, sizeof *p->stk);
    p->stk[p->sp++] = n;
}

static cz_node *new_node(ps *p, int kind, const cz_token *at) {
    cz_node *n = cz_alloc(&p->c->arena, sizeof *n);
    memset(n, 0, sizeof *n);
    n->kind = (uint16_t)kind;
    n->pos = at->pos;
    n->tok.kind = CZ_T_EOF;
    return n;
}

/* Give n the children pushed since mark m. */
static cz_node *finish(ps *p, cz_node *n, size_t m) {
    n->nkids = (uint32_t)(p->sp - m);
    if (n->nkids) {
        n->kids = cz_alloc(&p->c->arena, n->nkids * sizeof *n->kids);
        memcpy(n->kids, p->stk + m, n->nkids * sizeof *n->kids);
    }
    p->sp = m;
    return n;
}

static cz_node *mk(ps *p, int kind, const cz_token *at, int nk, cz_node *a, cz_node *b, cz_node *c) {
    cz_node *n = new_node(p, kind, at);
    size_t m = p->sp;
    if (nk > 0) push(p, a);
    if (nk > 1) push(p, b);
    if (nk > 2) push(p, c);
    if (kind == CZ_N_BINARY || kind == CZ_N_LOGICAL || kind == CZ_N_ASSIGN || kind == CZ_N_UNARY || kind == CZ_N_POSTFIX)
        n->op = (uint16_t)at->kind;
    return finish(p, n, m);
}

static cz_node *error_node(ps *p) { return new_node(p, CZ_N_ERROR, tk(p)); }

/* ── Names in scope ──────────────────────────────────────────────────────── */

static unsigned name_hash(const char *s, uint32_t n) {
    unsigned h = 2166136261u;
    for (uint32_t k = 0; k < n; k++) h = (h ^ (unsigned char)s[k]) * 16777619u;
    return h;
}

static size_t find_slot(const nslot *t, size_t size, const char *s, uint32_t len) {
    size_t k = name_hash(s, len) & (size - 1);
    while (t[k].s && !(t[k].len == len && memcmp(t[k].s, s, len) == 0)) k = (k + 1) & (size - 1);
    return k;
}

static void scope_push(ps *p) {
    p->scopes = grow(p->scopes, &p->capscopes, p->nscopes + 1, sizeof *p->scopes);
    p->scopes[p->nscopes++] = p->nents;
}

static void scope_pop(ps *p) {
    size_t m = p->scopes[--p->nscopes];
    while (p->nents > m) {
        nent *e = &p->ents[--p->nents];
        p->slots[find_slot(p->slots, p->nslots, e->s, e->len)].head = e->prev;
    }
}

static void declare(ps *p, const cz_token *name, bool type) {
    if (name->kind != CZ_T_IDENT) return;
    if (2 * (p->used + 1) > p->nslots) {
        size_t size = p->nslots ? 2 * p->nslots : 256;
        nslot *t = calloc(size, sizeof *t);
        if (!t) { fputs("czc: out of memory\n", stderr); abort(); }
        for (size_t k = 0; k < p->nslots; k++)
            if (p->slots[k].s) t[find_slot(t, size, p->slots[k].s, p->slots[k].len)] = p->slots[k];
        free(p->slots);
        p->slots = t;
        p->nslots = size;
    }
    size_t k = find_slot(p->slots, p->nslots, name->text, name->len);
    if (!p->slots[k].s) {
        p->slots[k] = (nslot){ name->text, name->len, -1 };
        p->used++;
    }
    p->ents = grow(p->ents, &p->capents, p->nents + 1, sizeof *p->ents);
    p->ents[p->nents] = (nent){ name->text, name->len, p->slots[k].head, type };
    p->slots[k].head = (int32_t)p->nents++;
}

static bool is_type_name(ps *p, const cz_token *t) {
    if (t->kind != CZ_T_IDENT || !p->nslots) return false;
    const nslot *s = &p->slots[find_slot(p->slots, p->nslots, t->text, t->len)];
    return s->s && s->head >= 0 && p->ents[s->head].type;
}

/* ── Token classes ───────────────────────────────────────────────────────── */

static bool is_basic_type(int k) {
    switch (k) {
    case CZ_K_VOID: case CZ_K_BOOL: case CZ_K_CHAR: case CZ_K_RUNE: case CZ_K_STRING:
    case CZ_K_INT8: case CZ_K_INT16: case CZ_K_INT32: case CZ_K_INT64:
    case CZ_K_UINT8: case CZ_K_UINT16: case CZ_K_UINT32: case CZ_K_UINT64:
    case CZ_K_ISIZE: case CZ_K_USIZE: case CZ_K_FLOAT32: case CZ_K_FLOAT64:
    case CZ_K_SHORT: case CZ_K_INT: case CZ_K_LONG: case CZ_K_FLOAT: case CZ_K_DOUBLE:
        return true;
    default:
        return false;
    }
}
static bool is_qualifier(int k) { return k == CZ_K_CONST || k == CZ_K_VOLATILE || k == CZ_K_RESTRICT; }
static bool is_storage(int k) { return k == CZ_K_TYPEDEF || k == CZ_K_EXTERN || k == CZ_K_STATIC; }

/* Can t start a type name (casts, sizeof, compound literals)? */
static bool starts_type(ps *p, const cz_token *t) {
    int k = t->kind;
    return is_basic_type(k) || is_qualifier(k) || k == CZ_K_SIGNED || k == CZ_K_UNSIGNED || k == CZ_K_STRUCT ||
           k == CZ_K_UNION || k == CZ_K_ENUM || is_type_name(p, t);
}

static bool at_attributes(ps *p) { return K(p) == CZ_P_LBRACKET && la(p, 1)->kind == CZ_P_LBRACKET; }

/* Does a declaration start here (in a block)? An identifier that is not a
 * type name but is followed by another identifier is taken as an unknown
 * type name, for a better message. */
static bool starts_declaration(ps *p) {
    int k = K(p);
    if (k == CZ_P_LBRACKET) return at_attributes(p);
    if (is_storage(k) || k == CZ_K_INLINE || starts_type(p, tk(p))) {
        if (k != CZ_T_IDENT) return true;
        return la(p, 1)->kind != CZ_P_COLON;
    }
    return k == CZ_T_IDENT && la(p, 1)->kind == CZ_T_IDENT;
}

/* ── Declarations ────────────────────────────────────────────────────────── */

static cz_node *assign(ps *p);
static cz_node *expression(ps *p);
static cz_node *cond(ps *p);
static cz_node *cast(ps *p);
static cz_node *initializer(ps *p);
static cz_node *braced(ps *p);
static cz_node *statement(ps *p);
static cz_node *compound(ps *p);
static cz_node *specifiers(ps *p, bool sql, bool *is_typedef);
static cz_node *type_name(ps *p);

static cz_node *const_expr(ps *p) {
    RULE(constant_expression);
    return cond(p);
}

static cz_node *attributes(ps *p) {
    if (!at_attributes(p)) return p->none;
    RULE(attributes);
    cz_node *n = new_node(p, CZ_N_ATTRS, tk(p));
    size_t m = p->sp;
    while (at_attributes(p) && !p->panic) {
        RULE(attribute_group);
        next(p);
        next(p);
        if (K(p) != CZ_P_RBRACKET) {
            do {
                RULE(attribute);
                if (K(p) != CZ_T_IDENT) {
                    char d[96];
                    describe(tk(p), d, sizeof d);
                    FAIL(p, tk(p), "expected an attribute name, found %s", d);
                    break;
                }
                cz_node *a = new_node(p, CZ_N_ATTR, tk(p));
                a->tok = *tk(p);
                next(p);
                size_t am = p->sp;
                if (accept(p, CZ_P_LPAREN)) {
                    if (K(p) != CZ_P_RPAREN) {
                        do {
                            RULE(attribute_argument);
                            push(p, cond(p));
                        } while (!p->panic && accept(p, CZ_P_COMMA));
                    }
                    expect(p, CZ_P_RPAREN, "after the attribute arguments");
                }
                push(p, finish(p, a, am));
            } while (!p->panic && accept(p, CZ_P_COMMA));
        }
        if (expect(p, CZ_P_RBRACKET, "to close the attribute list")) expect(p, CZ_P_RBRACKET, "to close the attribute list");
    }
    return finish(p, n, m);
}

static cz_node *static_assertion(ps *p) {
    RULE(static_assertion);
    cz_node *n = new_node(p, CZ_N_STATIC_ASSERT, tk(p));
    size_t m = p->sp;
    next(p);
    expect(p, CZ_P_LPAREN, "after 'static_assert'");
    push(p, const_expr(p));
    if (!p->panic && accept(p, CZ_P_COMMA)) {
        if (K(p) == CZ_T_STRING) {
            cz_node *s = new_node(p, CZ_N_STRING, tk(p));
            s->tok = *tk(p);
            next(p);
            push(p, s);
        } else {
            FAIL(p, tk(p), "expected a string literal as the message of 'static_assert'");
        }
    } else {
        push(p, p->none);
    }
    expect(p, CZ_P_RPAREN, "to close 'static_assert'");
    expect(p, CZ_P_SEMI, "after 'static_assert(...)'");
    return finish(p, n, m);
}

static cz_node *struct_spec(ps *p);
static void type_args(ps *p);
static cz_node *enum_spec(ps *p);

static cz_node *specifiers(ps *p, bool sql, bool *is_typedef) {
    p->hits[sql ? CZ_R_specifier_qualifier_list : CZ_R_declaration_specifiers]++;
    cz_node *n = new_node(p, CZ_N_SPECS, tk(p));
    size_t m = p->sp;
    bool seen_type = false;
    while (!p->panic) {
        const cz_token *t = tk(p);
        int k = t->kind;
        cz_node *s;
        if (!sql && is_storage(k)) {
            RULE(storage_class_specifier);
            s = new_node(p, CZ_N_SPEC, t);
            s->op = (uint16_t)k;
            next(p);
            if (k == CZ_K_EXTERN && K(p) == CZ_T_STRING) {
                s->tok = *tk(p);
                next(p);
            }
            if (k == CZ_K_TYPEDEF && is_typedef) *is_typedef = true;
        } else if (!sql && k == CZ_K_INLINE) {
            RULE(function_specifier);
            s = new_node(p, CZ_N_SPEC, t);
            s->op = (uint16_t)k;
            next(p);
        } else if (is_qualifier(k)) {
            RULE(type_qualifier);
            s = new_node(p, CZ_N_SPEC, t);
            s->op = (uint16_t)k;
            next(p);
        } else if (is_basic_type(k) || k == CZ_K_SIGNED || k == CZ_K_UNSIGNED) {
            RULE(type_specifier);
            if (is_basic_type(k)) RULE(basic_type);
            s = new_node(p, CZ_N_SPEC, t);
            s->op = (uint16_t)k;
            next(p);
            seen_type = true;
        } else if (k == CZ_K_STRUCT || k == CZ_K_UNION) {
            RULE(type_specifier);
            s = struct_spec(p);
            seen_type = true;
        } else if (k == CZ_K_ENUM) {
            RULE(type_specifier);
            s = enum_spec(p);
            seen_type = true;
        } else if (k == CZ_T_IDENT && !seen_type && (is_type_name(p, t) || la(p, 1)->kind == CZ_T_IDENT)) {
            if (!is_type_name(p, t)) report(p, t, "unknown type name '%.*s'", (int)t->len, t->text);
            RULE(type_specifier);
            RULE(typedef_name);
            s = new_node(p, CZ_N_TYPENAME, t);
            s->tok = *t;
            next(p);
            seen_type = true;
        } else {
            break;
        }
        if (!sql) RULE(declaration_specifier);
        push(p, s);
    }
    if (p->sp == m && !p->panic) {
        char d[96];
        describe(tk(p), d, sizeof d);
        FAIL(p, tk(p), "expected a type, found %s", d);
    }
    return finish(p, n, m);
}

static void struct_member(ps *p);

static cz_node *struct_spec(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(struct_or_union_specifier);
    cz_node *n = new_node(p, K(p) == CZ_K_STRUCT ? CZ_N_STRUCT : CZ_N_UNION, tk(p));
    const char *what = K(p) == CZ_K_STRUCT ? "struct" : "union";
    size_t m = p->sp;
    next(p);
    if (K(p) == CZ_T_IDENT) {
        n->tok = *tk(p);
        next(p);
        if (K(p) == CZ_P_LBRACKET && starts_type(p, la(p, 1))) {     /* struct list[int32]: an instance of a generic struct */
            n->kind = CZ_N_INSTANCE;
            n->op = (uint16_t)(what[0] == 's' ? CZ_K_STRUCT : CZ_K_UNION);
            type_args(p);
            LEAVE;
            return finish(p, n, m);
        }
    } else if (K(p) != CZ_P_LBRACE) {
        FAIL(p, tk(p), "expected a name or '{' after '%s'", what);
    }
    if (!p->panic && K(p) == CZ_P_LBRACE) {
        RULE(struct_body);
        n->op = 1;
        next(p);
        int d = p->brace;
        while (K(p) != CZ_P_RBRACE && K(p) != CZ_T_EOF) {
            struct_member(p);
            if (p->panic) {
                sync_to(p, d);
                p->panic = false;
            }
        }
        expect(p, CZ_P_RBRACE, what[0] == 's' ? "to close the struct" : "to close the union");
    }
    LEAVE;
    return finish(p, n, m);
}

static cz_node *declarator(ps *p, int mode);
enum { D_NAMED, D_PARAM, D_ABSTRACT };

static void struct_member(ps *p) {
    RULE(struct_member);
    if (K(p) == CZ_K_STATIC_ASSERT) {
        push(p, static_assertion(p));
        return;
    }
    cz_node *n = new_node(p, CZ_N_FIELDS, tk(p));
    size_t m = p->sp;
    push(p, specifiers(p, true, NULL));
    if (!p->panic && K(p) != CZ_P_SEMI) {
        do {
            RULE(struct_declarator);
            cz_node *f = new_node(p, CZ_N_FIELD, tk(p));
            size_t fm = p->sp;
            push(p, K(p) == CZ_P_COLON ? p->none : declarator(p, D_NAMED));
            push(p, accept(p, CZ_P_COLON) ? const_expr(p) : p->none);
            push(p, finish(p, f, fm));
        } while (!p->panic && accept(p, CZ_P_COMMA));
    }
    expect(p, CZ_P_SEMI, "after the member declaration");
    push(p, finish(p, n, m));
}

static cz_node *enum_spec(ps *p) {
    RULE(enum_specifier);
    cz_node *n = new_node(p, CZ_N_ENUM, tk(p));
    size_t m = p->sp;
    next(p);
    if (K(p) == CZ_T_IDENT) {
        n->tok = *tk(p);
        next(p);
    } else if (K(p) != CZ_P_LBRACE) {
        FAIL(p, tk(p), "expected a name or '{' after 'enum'");
    }
    if (!p->panic && K(p) == CZ_P_LBRACE) {
        RULE(enum_body);
        n->op = 1;
        next(p);
        if (K(p) == CZ_P_RBRACE) report(p, tk(p), "an enum needs at least one enumerator");
        while (!p->panic && K(p) != CZ_P_RBRACE) {
            RULE(enumerator);
            if (K(p) != CZ_T_IDENT) {
                char d[96];
                describe(tk(p), d, sizeof d);
                FAIL(p, tk(p), "expected an enumerator name, found %s", d);
                break;
            }
            cz_node *e = new_node(p, CZ_N_ENUMERATOR, tk(p));
            e->tok = *tk(p);
            next(p);
            size_t em = p->sp;
            push(p, accept(p, CZ_P_ASSIGN) ? const_expr(p) : p->none);
            push(p, finish(p, e, em));
            declare(p, &e->tok, false);
            if (!accept(p, CZ_P_COMMA)) break;     /* a "}" after "," ends the list too */
        }
        expect(p, CZ_P_RBRACE, "to close the enum");
    }
    return finish(p, n, m);
}

/* ── Declarators ─────────────────────────────────────────────────────────── */

static void params(ps *p) {
    RULE(parameter_list);
    scope_push(p);
    size_t m = p->sp;
    if (K(p) != CZ_P_RPAREN) {
        do {
            RULE(parameter_declaration);
            cz_node *d = new_node(p, CZ_N_PARAM, tk(p));
            size_t dm = p->sp;
            push(p, attributes(p));
            push(p, specifiers(p, false, NULL));
            cz_node *decl = declarator(p, D_PARAM);
            push(p, decl);
            declare(p, &decl->tok, false);
            if (accept(p, CZ_P_ELLIPSIS)) {         /* the last parameter collects the extra arguments */
                d->op = CZ_P_ELLIPSIS;
                push(p, finish(p, d, dm));
                break;
            }
            push(p, finish(p, d, dm));
        } while (!p->panic && accept(p, CZ_P_COMMA));
    }
    scope_pop(p);
    if (p->sp - m == 1) {                       /* "(void)" alone: no parameters */
        cz_node *d = p->stk[m], *specs = d->kids[1], *decl = d->kids[2];
        if (d->kids[0] == p->none && specs->nkids == 1 && specs->kids[0]->kind == CZ_N_SPEC &&
            specs->kids[0]->op == CZ_K_VOID && decl->nkids == 0 && decl->tok.kind != CZ_T_IDENT)
            p->sp = m;
    }
}

static void suffix(ps *p) {
    RULE(declarator_suffix);
    if (K(p) == CZ_P_LBRACKET) {
        cz_node *a = new_node(p, CZ_N_ARRAY, tk(p));
        next(p);
        size_t m = p->sp;
        push(p, K(p) == CZ_P_RBRACKET ? p->none : const_expr(p));
        expect(p, CZ_P_RBRACKET, "to close the array size");
        push(p, finish(p, a, m));
    } else {
        cz_node *f = new_node(p, CZ_N_FUNCTION, tk(p));
        next(p);
        size_t m = p->sp;
        params(p);
        expect(p, CZ_P_RPAREN, "to close the parameter list");
        push(p, finish(p, f, m));
    }
}

/* After "(" where a declarator may start: a nested declarator, or a
 * parameter list? (the grammar's "decide" rules) */
static bool nested(ps *p, int mode) {
    if (mode == D_NAMED) return true;
    const cz_token *t = la(p, 1);
    int k = t->kind;
    if (k == CZ_P_STAR || k == CZ_P_LPAREN || k == CZ_P_LBRACKET) return true;
    return mode == D_PARAM && k == CZ_T_IDENT && !is_type_name(p, t);
}

static void reverse(cz_node **v, size_t n) {
    for (size_t a = 0, b = n; a + 1 < b; a++, b--) {
        cz_node *x = v[a];
        v[a] = v[b - 1];
        v[b - 1] = x;
    }
}

/* Push the derivations of one declarator level (inner ones first, then the
 * suffixes, then the pointers nearest the name first); set the name. */
static void spine(ps *p, int mode, cz_node *d) {
    if (!enter(p)) return;
    static const int outer[] = { CZ_R_declarator, CZ_R_parameter_declarator, CZ_R_abstract_declarator };
    static const int direct[] = { CZ_R_direct_declarator, CZ_R_direct_parameter_declarator, CZ_R_direct_abstract_declarator };
    p->hits[outer[mode]]++;
    size_t m = p->sp;
    while (K(p) == CZ_P_STAR) {
        RULE(pointer);
        cz_node *ptr = new_node(p, CZ_N_PTR, tk(p));
        next(p);
        for (int k; is_qualifier(k = K(p)); next(p)) {
            RULE(type_qualifier);
            ptr->op |= k == CZ_K_CONST ? CZ_Q_CONST : k == CZ_K_VOLATILE ? CZ_Q_VOLATILE : CZ_Q_RESTRICT;
        }
        push(p, ptr);
    }
    size_t np = p->sp - m;
    bool has_direct = false;
    if (K(p) == CZ_T_IDENT && mode != D_ABSTRACT) {
        p->hits[direct[mode]]++;
        d->tok = *tk(p);
        next(p);
        has_direct = true;
    } else if (K(p) == CZ_P_LPAREN && nested(p, mode)) {
        p->hits[direct[mode]]++;
        next(p);
        spine(p, mode, d);
        expect(p, CZ_P_RPAREN, "to close the declarator");
        has_direct = true;
    } else if (mode == D_NAMED) {
        char t[96];
        describe(tk(p), t, sizeof t);
        FAIL(p, tk(p), "expected a name in the declarator, found %s", t);
    }
    while (!p->panic && (K(p) == CZ_P_LBRACKET || K(p) == CZ_P_LPAREN)) {
        if (!has_direct) p->hits[direct[mode]]++;
        has_direct = true;
        suffix(p);
    }
    reverse(p->stk + m, p->sp - m);             /* pointers last, nearest the name first */
    reverse(p->stk + m, p->sp - m - np);
    LEAVE;
}

static cz_node *declarator(ps *p, int mode) {
    cz_node *n = new_node(p, CZ_N_DECLARATOR, tk(p));
    size_t m = p->sp;
    spine(p, mode, n);
    return finish(p, n, m);
}

static cz_node *type_name(ps *p) {
    RULE(type_name);
    cz_node *n = new_node(p, CZ_N_TYPE_NAME, tk(p));
    size_t m = p->sp;
    push(p, specifiers(p, true, NULL));
    push(p, declarator(p, D_ABSTRACT));
    return finish(p, n, m);
}

/* ── Initializers ────────────────────────────────────────────────────────── */

static cz_node *initializer(ps *p) {
    RULE(initializer);
    return K(p) == CZ_P_LBRACE ? braced(p) : assign(p);
}

static cz_node *braced(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(braced_initializer);
    cz_node *n = new_node(p, CZ_N_INIT_LIST, tk(p));
    next(p);
    size_t m = p->sp;
    while (K(p) != CZ_P_RBRACE && !p->panic) {
        RULE(designated_initializer);
        if (K(p) == CZ_P_LBRACKET || K(p) == CZ_P_DOT) {
            RULE(designation);
            cz_node *d = new_node(p, CZ_N_DESIG_INIT, tk(p));
            size_t dm = p->sp;
            while (!p->panic && (K(p) == CZ_P_LBRACKET || K(p) == CZ_P_DOT)) {
                RULE(designator);
                if (K(p) == CZ_P_LBRACKET) {
                    cz_node *x = new_node(p, CZ_N_DESIG_INDEX, tk(p));
                    next(p);
                    size_t xm = p->sp;
                    push(p, const_expr(p));
                    expect(p, CZ_P_RBRACKET, "after the index designator");
                    push(p, finish(p, x, xm));
                } else {
                    next(p);
                    if (K(p) != CZ_T_IDENT) {
                        FAIL(p, tk(p), "expected a member name after '.'");
                        break;
                    }
                    cz_node *x = new_node(p, CZ_N_DESIG_FIELD, tk(p));
                    x->tok = *tk(p);
                    next(p);
                    push(p, x);
                }
            }
            expect(p, CZ_P_ASSIGN, "after the designator");
            push(p, p->panic ? error_node(p) : initializer(p));
            push(p, finish(p, d, dm));
        } else {
            push(p, initializer(p));
        }
        if (!accept(p, CZ_P_COMMA)) break;
    }
    expect(p, CZ_P_RBRACE, "to close the initializer list");
    LEAVE;
    return finish(p, n, m);
}

/* ── Expressions ─────────────────────────────────────────────────────────── */

static cz_node *expression(ps *p) {
    RULE(expression);
    cz_node *a = assign(p);
    while (!p->panic && K(p) == CZ_P_COMMA) {
        cz_token op = *tk(p);
        next(p);
        a = mk(p, CZ_N_BINARY, &op, 2, a, assign(p), NULL);
    }
    return a;
}

static bool is_assign_op(int k) {
    switch (k) {
    case CZ_P_ASSIGN: case CZ_P_MUL_ASSIGN: case CZ_P_DIV_ASSIGN: case CZ_P_MOD_ASSIGN: case CZ_P_ADD_ASSIGN:
    case CZ_P_SUB_ASSIGN: case CZ_P_SHL_ASSIGN: case CZ_P_SHR_ASSIGN: case CZ_P_AND_ASSIGN: case CZ_P_XOR_ASSIGN:
    case CZ_P_OR_ASSIGN:
        return true;
    default:
        return false;
    }
}

static cz_node *assign(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(assignment_expression);
    cz_node *l = cond(p);
    if (!p->panic && is_assign_op(K(p))) {
        RULE(assignment_operator);
        cz_token op = *tk(p);
        next(p);
        l = mk(p, CZ_N_ASSIGN, &op, 2, l, assign(p), NULL);
    }
    LEAVE;
    return l;
}

static cz_node *binary(ps *p, int min);

static cz_node *cond(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(conditional_expression);
    cz_node *c = binary(p, 1);
    if (!p->panic && K(p) == CZ_P_QUESTION) {
        cz_token q = *tk(p);
        next(p);
        cz_node *t = expression(p);
        expect(p, CZ_P_COLON, "in the conditional expression");
        cz_node *e = p->panic ? error_node(p) : cond(p);
        c = mk(p, CZ_N_COND, &q, 3, c, t, e);
    }
    LEAVE;
    return c;
}

/* Binary operators by precedence climbing; all are left-associative. */
static int precedence(int k, int *rule) {
    switch (k) {
    case CZ_P_OROR: *rule = CZ_R_logical_or_expression; return 1;
    case CZ_P_ANDAND: *rule = CZ_R_logical_and_expression; return 2;
    case CZ_P_PIPE: *rule = CZ_R_inclusive_or_expression; return 3;
    case CZ_P_CARET: *rule = CZ_R_exclusive_or_expression; return 4;
    case CZ_P_AMP: *rule = CZ_R_and_expression; return 5;
    case CZ_P_EQ: case CZ_P_NE: *rule = CZ_R_equality_expression; return 6;
    case CZ_P_LT: case CZ_P_GT: case CZ_P_LE: case CZ_P_GE: *rule = CZ_R_relational_expression; return 7;
    case CZ_P_SHL: case CZ_P_SHR: *rule = CZ_R_shift_expression; return 8;
    case CZ_P_PLUS: case CZ_P_MINUS: *rule = CZ_R_additive_expression; return 9;
    case CZ_P_STAR: case CZ_P_SLASH: case CZ_P_PERCENT: *rule = CZ_R_multiplicative_expression; return 10;
    default: return 0;
    }
}

static cz_node *binary(ps *p, int min) {
    cz_node *l = cast(p);
    int chain = 0;
    for (;;) {
        int rule, pr = precedence(K(p), &rule);
        if (!pr || pr < min || p->panic) break;
        if (++chain > CZ_MAX_CHAIN) {
            FAIL(p, tk(p), "too many operators in one expression (more than %d)", CZ_MAX_CHAIN);
            break;
        }
        p->hits[rule]++;
        cz_token op = *tk(p);
        next(p);
        cz_node *r = binary(p, pr + 1);
        l = mk(p, pr <= 2 ? CZ_N_LOGICAL : CZ_N_BINARY, &op, 2, l, r, NULL);
    }
    return l;
}

static cz_node *unary(ps *p);
static cz_node *postfix_rest(ps *p, cz_node *b);

static cz_node *compound_literal(ps *p, const cz_token *lp, cz_node *tn) {
    RULE(compound_literal_rest);
    cz_node *n = mk(p, CZ_N_COMPOUND_LIT, lp, 2, tn, braced(p), NULL);
    n->op = 0;
    return postfix_rest(p, n);
}

static cz_node *cast(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(cast_expression);
    cz_node *n;
    if (K(p) == CZ_P_LPAREN && starts_type(p, la(p, 1))) {
        cz_token lp = *tk(p);
        next(p);
        cz_node *tn = type_name(p);
        expect(p, CZ_P_RPAREN, "after the type name");
        if (p->panic) n = error_node(p);
        else if (K(p) == CZ_P_LBRACE) n = compound_literal(p, &lp, tn);
        else {
            n = mk(p, CZ_N_CAST, &lp, 2, tn, cast(p), NULL);
            n->op = 0;
        }
    } else {
        n = unary(p);
    }
    LEAVE;
    return n;
}

static cz_node *postfix(ps *p);

static cz_node *unary(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(unary_expression);
    cz_token t = *tk(p);
    cz_node *n;
    switch (t.kind) {
    case CZ_P_INC: case CZ_P_DEC:
        next(p);
        n = mk(p, CZ_N_UNARY, &t, 1, unary(p), NULL, NULL);
        break;
    case CZ_P_AMP: case CZ_P_STAR: case CZ_P_PLUS: case CZ_P_MINUS: case CZ_P_TILDE: case CZ_P_NOT:
        RULE(unary_operator);
        next(p);
        n = mk(p, CZ_N_UNARY, &t, 1, cast(p), NULL, NULL);
        break;
    case CZ_K_SIZEOF: {
        next(p);
        cz_node *x;
        if (K(p) == CZ_P_LPAREN && starts_type(p, la(p, 1))) {
            cz_token lp = *tk(p);
            next(p);
            x = type_name(p);
            expect(p, CZ_P_RPAREN, "after the type name");
            if (!p->panic && K(p) == CZ_P_LBRACE) x = compound_literal(p, &lp, x);
        } else {
            x = unary(p);
        }
        n = mk(p, CZ_N_SIZEOF, &t, 1, x, NULL, NULL);
        n->op = 0;
        break;
    }
    case CZ_K_ALIGNOF:
        next(p);
        expect(p, CZ_P_LPAREN, "after 'alignof'");
        n = mk(p, CZ_N_ALIGNOF, &t, 1, p->panic ? error_node(p) : type_name(p), NULL, NULL);
        n->op = 0;
        expect(p, CZ_P_RPAREN, "after the type name");
        break;
    default:
        n = postfix(p);
        break;
    }
    LEAVE;
    return n;
}

static cz_node *primary(ps *p) {
    RULE(primary_expression);
    const cz_token *t = tk(p);
    cz_node *n;
    switch (t->kind) {
    case CZ_T_IDENT:
        n = new_node(p, CZ_N_NAME, t);
        break;
    case CZ_T_INT: case CZ_T_FLOAT: case CZ_T_CHAR:
        RULE(constant);
        n = new_node(p, t->kind == CZ_T_INT ? CZ_N_INT : t->kind == CZ_T_FLOAT ? CZ_N_FLOAT : CZ_N_CHAR, t);
        break;
    case CZ_T_STRING:
        n = new_node(p, CZ_N_STRING, t);
        break;
    case CZ_K_TRUE: case CZ_K_FALSE:
        RULE(constant);
        n = new_node(p, CZ_N_BOOL, t);
        n->op = t->kind == CZ_K_TRUE;
        next(p);
        return n;
    case CZ_K_NULL:
        RULE(constant);
        next(p);
        return new_node(p, CZ_N_NULL, t);
    case CZ_P_LPAREN:
        next(p);
        n = expression(p);
        expect(p, CZ_P_RPAREN, "to close the parenthesis");
        return n;
    default: {
        char d[96];
        describe(t, d, sizeof d);
        FAIL(p, t, "expected an expression, found %s", d);
        return error_node(p);
    }
    }
    n->tok = *t;
    next(p);
    return n;
}

static cz_node *postfix(ps *p) {
    RULE(postfix_expression);
    return postfix_rest(p, primary(p));
}

static cz_node *postfix_rest(ps *p, cz_node *b) {
    for (int chain = 0; !p->panic; chain++) {
        cz_token t = *tk(p);
        if (chain > CZ_MAX_CHAIN) {
            FAIL(p, &t, "too many postfix operators in one expression (more than %d)", CZ_MAX_CHAIN);
            break;
        }
        switch (t.kind) {
        case CZ_P_LBRACKET: {
            RULE(postfix_suffix);
            if (starts_type(p, la(p, 1))) {         /* f[int32]: an instance of a generic function */
                cz_node *a = new_node(p, CZ_N_TARGS, &t);
                size_t am = p->sp;
                push(p, b);
                type_args(p);
                b = finish(p, a, am);
                break;
            }
            RULE(subscript);
            next(p);
            cz_node *from = p->none, *to = p->none;
            bool slice = false;
            if (K(p) != CZ_P_COLON) from = expression(p);
            if (!p->panic && accept(p, CZ_P_COLON)) {
                slice = true;
                if (K(p) != CZ_P_RBRACKET) to = expression(p);
            }
            b = slice ? mk(p, CZ_N_SLICE, &t, 3, b, from, to) : mk(p, CZ_N_INDEX, &t, 2, b, from, NULL);
            b->op = 0;
            expect(p, CZ_P_RBRACKET, "after the subscript");
            break;
        }
        case CZ_P_LPAREN: {
            RULE(postfix_suffix);
            next(p);
            cz_node *c = new_node(p, CZ_N_CALL, &t);
            size_t m = p->sp;
            push(p, b);
            if (K(p) != CZ_P_RPAREN) {
                RULE(argument_list);
                do push(p, assign(p));
                while (!p->panic && accept(p, CZ_P_COMMA));
            }
            expect(p, CZ_P_RPAREN, "after the arguments");
            b = finish(p, c, m);
            break;
        }
        case CZ_P_DOT: case CZ_P_ARROW: {
            RULE(postfix_suffix);
            next(p);
            if (K(p) != CZ_T_IDENT) {
                FAIL(p, tk(p), "expected a member name after '%s'", cz_tok_name(t.kind));
                return b;
            }
            cz_node *x = mk(p, t.kind == CZ_P_DOT ? CZ_N_MEMBER : CZ_N_ARROW, &t, 1, b, NULL, NULL);
            x->op = 0;
            x->tok = *tk(p);
            next(p);
            b = x;
            break;
        }
        case CZ_P_INC: case CZ_P_DEC:
            RULE(postfix_suffix);
            next(p);
            b = mk(p, CZ_N_POSTFIX, &t, 1, b, NULL, NULL);
            break;
        default:
            return b;
        }
    }
    return b;
}

/* ── Statements ──────────────────────────────────────────────────────────── */

static cz_node *init_declarator(ps *p, bool td) {
    RULE(init_declarator);
    cz_node *n = new_node(p, CZ_N_INIT_DECL, tk(p));
    size_t m = p->sp;
    cz_node *d = declarator(p, D_NAMED);
    push(p, d);
    declare(p, &d->tok, td);
    push(p, !p->panic && accept(p, CZ_P_ASSIGN) ? initializer(p) : p->none);
    return finish(p, n, m);
}

static cz_node *declaration(ps *p) {
    RULE(declaration);
    cz_node *n = new_node(p, CZ_N_DECL, tk(p));
    size_t m = p->sp;
    push(p, attributes(p));
    bool td = false;
    push(p, specifiers(p, false, &td));
    if (!p->panic && K(p) != CZ_P_SEMI) {
        do push(p, init_declarator(p, td));
        while (!p->panic && accept(p, CZ_P_COMMA));
    }
    expect(p, CZ_P_SEMI, "after the declaration");
    return finish(p, n, m);
}

static cz_node *expression_statement(ps *p) {
    RULE(expression_statement);
    if (K(p) == CZ_P_SEMI) {
        cz_node *n = new_node(p, CZ_N_EMPTY, tk(p));
        next(p);
        return n;
    }
    cz_node *e = expression(p);
    expect(p, CZ_P_SEMI, "after the expression");
    return e;
}

static cz_node *paren_expr(ps *p, const char *after) {
    char where[48];
    snprintf(where, sizeof where, "after '%s'", after);
    if (!expect(p, CZ_P_LPAREN, where)) return error_node(p);
    cz_node *e = expression(p);
    expect(p, CZ_P_RPAREN, "after the condition");
    return e;
}

static cz_node *statement(ps *p) {
    if (!enter(p)) return error_node(p);
    RULE(statement);
    cz_token t = *tk(p);
    cz_node *n, *a, *b;
    switch (t.kind) {
    case CZ_T_IDENT:
        if (la(p, 1)->kind != CZ_P_COLON) {
            n = expression_statement(p);
            break;
        }
        RULE(labeled_statement);
        next(p);
        next(p);
        n = mk(p, CZ_N_LABEL, &t, 1, statement(p), NULL, NULL);
        n->op = 0;
        n->tok = t;
        break;
    case CZ_K_CASE:
        RULE(labeled_statement);
        next(p);
        a = const_expr(p);
        expect(p, CZ_P_COLON, "after the case value");
        n = mk(p, CZ_N_CASE, &t, 2, a, p->panic ? error_node(p) : statement(p), NULL);
        break;
    case CZ_K_DEFAULT:
        RULE(labeled_statement);
        next(p);
        expect(p, CZ_P_COLON, "after 'default'");
        n = mk(p, CZ_N_DEFAULT, &t, 1, p->panic ? error_node(p) : statement(p), NULL, NULL);
        break;
    case CZ_P_LBRACE:
        n = compound(p);
        break;
    case CZ_K_IF: {
        RULE(selection_statement);
        next(p);
        a = paren_expr(p, "if");
        b = p->panic ? error_node(p) : statement(p);
        cz_node *e = !p->panic && accept(p, CZ_K_ELSE) ? statement(p) : p->none;
        n = mk(p, CZ_N_IF, &t, 3, a, b, e);
        break;
    }
    case CZ_K_SWITCH:
        RULE(selection_statement);
        next(p);
        a = paren_expr(p, "switch");
        n = mk(p, CZ_N_SWITCH, &t, 2, a, p->panic ? error_node(p) : statement(p), NULL);
        break;
    case CZ_K_WHILE:
        RULE(iteration_statement);
        next(p);
        a = paren_expr(p, "while");
        n = mk(p, CZ_N_WHILE, &t, 2, a, p->panic ? error_node(p) : statement(p), NULL);
        break;
    case CZ_K_DO:
        RULE(iteration_statement);
        next(p);
        a = statement(p);
        if (expect(p, CZ_K_WHILE, "after the body of 'do'")) {
            b = paren_expr(p, "while");
            expect(p, CZ_P_SEMI, "after 'do ... while (...)'");
        } else {
            b = error_node(p);
        }
        n = mk(p, CZ_N_DO, &t, 2, a, b, NULL);
        break;
    case CZ_K_FOR: {
        RULE(iteration_statement);
        next(p);
        expect(p, CZ_P_LPAREN, "after 'for'");
        scope_push(p);
        cz_node *init = p->none, *c = p->none, *step = p->none, *body;
        if (p->panic) {
            body = error_node(p);
        } else {
            if (starts_declaration(p)) init = declaration(p);
            else if (K(p) == CZ_P_SEMI) expression_statement(p);
            else init = expression_statement(p);
            if (!p->panic && K(p) != CZ_P_SEMI) c = expression(p);
            expect(p, CZ_P_SEMI, "after the loop condition");
            if (!p->panic && K(p) != CZ_P_RPAREN) step = expression(p);
            expect(p, CZ_P_RPAREN, "after the loop header");
            body = p->panic ? error_node(p) : statement(p);
        }
        scope_pop(p);
        n = new_node(p, CZ_N_FOR, &t);
        size_t m = p->sp;
        push(p, init);
        push(p, c);
        push(p, step);
        push(p, body);
        n = finish(p, n, m);
        break;
    }
    case CZ_K_GOTO:
        RULE(jump_statement);
        next(p);
        n = new_node(p, CZ_N_GOTO, &t);
        if (K(p) == CZ_T_IDENT) {
            n->tok = *tk(p);
            next(p);
            expect(p, CZ_P_SEMI, "after the label");
        } else {
            FAIL(p, tk(p), "expected a label after 'goto'");
        }
        break;
    case CZ_K_CONTINUE: case CZ_K_BREAK:
        RULE(jump_statement);
        next(p);
        n = new_node(p, t.kind == CZ_K_BREAK ? CZ_N_BREAK : CZ_N_CONTINUE, &t);
        expect(p, CZ_P_SEMI, t.kind == CZ_K_BREAK ? "after 'break'" : "after 'continue'");
        break;
    case CZ_K_RETURN:
        RULE(jump_statement);
        next(p);
        a = K(p) == CZ_P_SEMI ? p->none : expression(p);
        expect(p, CZ_P_SEMI, "after the return value");
        n = mk(p, CZ_N_RETURN, &t, 1, a, NULL, NULL);
        n->op = 0;
        break;
    default:
        n = expression_statement(p);
        break;
    }
    LEAVE;
    return n;
}

static cz_node *block_item(ps *p) {
    RULE(block_item);
    const cz_token *t = tk(p);
    switch (t->kind) {
    case CZ_T_PRAGMA:
        report(p, t, "#pragma is only allowed at file scope");
        next(p);
        return new_node(p, CZ_N_EMPTY, t);
    case CZ_K_IMPORT:
        FAIL(p, t, "'import' is only allowed at file scope");
        return error_node(p);
    case CZ_K_STATIC_ASSERT:
        return static_assertion(p);
    default:
        return starts_declaration(p) ? declaration(p) : statement(p);
    }
}

static cz_node *compound(ps *p) {
    RULE(compound_statement);
    cz_node *n = new_node(p, CZ_N_BLOCK, tk(p));
    next(p);
    int d = p->brace;
    size_t m = p->sp;
    scope_push(p);
    while (K(p) != CZ_P_RBRACE && K(p) != CZ_T_EOF) {
        push(p, block_item(p));
        if (p->panic) {
            sync_to(p, d);
            p->panic = false;
        }
    }
    scope_pop(p);
    expect(p, CZ_P_RBRACE, "to close the block");
    return finish(p, n, m);
}

/* ── Files ───────────────────────────────────────────────────────────────── */

static cz_node *unit(ps *p, const char *name);

static bool seen_file(ps *p, const char *path) {
    char *real = realpath(path, NULL);
    if (!real) return false;
    for (size_t k = 0; k < p->nseen; k++)
        if (strcmp(p->seen[k], real) == 0) {
            free(real);
            return true;
        }
    p->seen = realloc(p->seen, (p->nseen + 1) * sizeof *p->seen);
    if (!p->seen) { fputs("czc: out of memory\n", stderr); abort(); }
    p->seen[p->nseen++] = real;
    return false;
}

static cz_node *parse_tokens(ps *p, cz_tokens *t, const char *name) {
    const cz_token *ot = p->t;
    size_t on = p->n, oi = p->i;
    int ob = p->brace;
    p->t = t->v;
    p->n = t->n;
    p->i = 0;
    p->brace = 0;
    cz_node *u = unit(p, name);
    p->t = ot;
    p->n = on;
    p->i = oi;
    p->brace = ob;
    return u;
}

/* Find the file of `import "name"`: next to the importing file, then in
 * each include directory. Returns a malloc'd path, or NULL. */
static char *find_import(ps *p, const char *name, uint32_t from) {
    const char *dirs[2 + 64];
    size_t nd = 0;
    char *own = NULL;
    if (name[0] == '/') {
        dirs[nd++] = "";
    } else {
        const char *f = cz_file_name(p->c, from), *slash = strrchr(f, '/');
        if (slash) {
            own = cz_strndup(&p->c->arena, f, (size_t)(slash - f + 1));
            dirs[nd++] = own;
        } else {
            dirs[nd++] = "";
        }
        for (size_t k = 0; p->o && k < p->o->nincdirs && nd < sizeof dirs / sizeof *dirs; k++) dirs[nd++] = p->o->incdirs[k];
    }
    for (size_t k = 0; k < nd; k++) {
        size_t dl = strlen(dirs[k]), nl = strlen(name);
        bool sep = dl && dirs[k][dl - 1] != '/' && k > 0;
        char *path = malloc(dl + sep + nl + 1);
        if (!path) { fputs("czc: out of memory\n", stderr); abort(); }
        memcpy(path, dirs[k], dl);
        if (sep) path[dl] = '/';
        memcpy(path + dl + sep, name, nl + 1);
        if (access(path, R_OK) == 0) return path;
        free(path);
    }
    return NULL;
}

static cz_node *import(ps *p) {
    RULE(import_declaration);
    cz_node *n = new_node(p, CZ_N_IMPORT, tk(p));
    size_t m = p->sp;
    next(p);
    if (K(p) != CZ_T_STRING) {
        FAIL(p, tk(p), "expected a file name after 'import'");
        return n;
    }
    n->tok = *tk(p);
    next(p);
    if (!expect(p, CZ_P_SEMI, "after the import")) return n;
    const char *name = n->tok.v.s.ptr;
    if (n->tok.v.s.len == 0 || memchr(name, 0, n->tok.v.s.len)) {
        report(p, &n->tok, "invalid file name in import");
        push(p, p->none);
        return finish(p, n, m);
    }
    char *path = find_import(p, name, n->tok.pos.file);
    if (!path) {
        report(p, &n->tok, "cannot find the imported file \"%s\"", name);
        push(p, p->none);
    } else if (seen_file(p, path)) {
        push(p, p->none);
    } else {
        cz_tokens t = { 0 };
        cz_lex_file(p->L, path, &t);
        push(p, parse_tokens(p, &t, path));
        cz_tokens_free(&t);
    }
    free(path);
    return finish(p, n, m);
}

/* "[" type_name { "," type_name } "]": pushes the type names. */
static void type_args(ps *p) {
    RULE(type_arguments);
    next(p);
    do push(p, type_name(p));
    while (!p->panic && accept(p, CZ_P_COMMA));
    expect(p, CZ_P_RBRACKET, "to close the type arguments");
}

static cz_node *external_declaration(ps *p);

static cz_node *generic_declaration(ps *p) {
    RULE(generic_declaration);
    cz_node *n = new_node(p, CZ_N_GENERIC, tk(p));
    size_t m = p->sp;
    next(p);
    expect(p, CZ_P_LBRACKET, "after 'generic'");
    scope_push(p);                                      /* the type parameters are type names in the declaration */
    unsigned np = 0;
    while (!p->panic) {
        if (K(p) != CZ_T_IDENT) { FAIL(p, tk(p), "expected a type parameter name, found %s", cz_tok_name(K(p))); break; }
        cz_node *a = new_node(p, CZ_N_NAME, tk(p));
        a->tok = *tk(p);
        push(p, a);
        declare(p, tk(p), true);
        np++;
        next(p);
        if (!accept(p, CZ_P_COMMA)) break;
    }
    if (!p->panic) expect(p, CZ_P_RBRACKET, "to close the type parameters");
    n->op = (uint16_t)np;
    push(p, p->panic ? error_node(p) : external_declaration(p));
    scope_pop(p);
    return finish(p, n, m);
}

static cz_node *external_declaration(ps *p) {
    RULE(external_declaration);
    cz_node *n = new_node(p, CZ_N_DECL, tk(p));
    size_t m = p->sp;
    push(p, attributes(p));
    bool td = false;
    push(p, specifiers(p, false, &td));
    if (p->panic || accept(p, CZ_P_SEMI)) return finish(p, n, m);
    cz_node *d = declarator(p, D_NAMED);
    if (!p->panic && K(p) == CZ_P_LBRACE) {             /* a function definition */
        n->kind = CZ_N_FUNC;
        if (d->nkids == 0 || d->kids[0]->kind != CZ_N_FUNCTION)
            report(p, tk(p), "only a function declarator can be followed by a body");
        declare(p, &d->tok, false);
        push(p, d);
        scope_push(p);                          /* the parameters are visible in the body */
        if (d->nkids && d->kids[0]->kind == CZ_N_FUNCTION)
            for (uint32_t k = 0; k < d->kids[0]->nkids; k++) declare(p, &d->kids[0]->kids[k]->kids[2]->tok, false);
        push(p, compound(p));
        scope_pop(p);
        return finish(p, n, m);
    }
    RULE(declaration_rest);
    declare(p, &d->tok, td);
    cz_node *i = new_node(p, CZ_N_INIT_DECL, &(cz_token){ .pos = d->pos });
    size_t im = p->sp;
    push(p, d);
    push(p, !p->panic && accept(p, CZ_P_ASSIGN) ? initializer(p) : p->none);
    push(p, finish(p, i, im));
    while (!p->panic && accept(p, CZ_P_COMMA)) push(p, init_declarator(p, td));
    expect(p, CZ_P_SEMI, "after the declaration");
    return finish(p, n, m);
}

static cz_node *external_item(ps *p) {
    RULE(external_item);
    const cz_token *t = tk(p);
    switch (t->kind) {
    case CZ_T_PRAGMA: {
        cz_node *n = new_node(p, CZ_N_PRAGMA, t);
        n->tok = *t;
        next(p);
        return n;
    }
    case CZ_K_IMPORT:
        return import(p);
    case CZ_K_STATIC_ASSERT:
        return static_assertion(p);
    case CZ_K_GENERIC:
        return generic_declaration(p);
    case CZ_P_SEMI:
        next(p);
        return NULL;
    case CZ_P_RBRACE:
        report(p, t, "unexpected '}'");
        next(p);
        return NULL;
    default:
        return external_declaration(p);
    }
}

static cz_node *unit(ps *p, const char *name) {
    RULE(translation_unit);
    cz_node *n = new_node(p, CZ_N_UNIT, tk(p));
    n->pos = (cz_pos){ cz_file_id(p->c, name, strlen(name)), 1, 1 };     /* the file as read */
    size_t m = p->sp;
    while (K(p) != CZ_T_EOF && !p->c->stop) {
        cz_node *it = external_item(p);
        if (it) push(p, it);
        if (p->panic) {
            sync_to(p, 0);
            p->panic = false;
        }
    }
    return finish(p, n, m);
}

static cz_node *parse(cz_ctx *c, cz_lexer *L, const char *name, const char *path, cz_tokens *t, const cz_parse_opts *o) {
    ps P = { .c = c, .L = L, .o = o };
    ps *p = &P;
    p->hits = o && o->rule_hits ? o->rule_hits : p->dummy;
    p->none = cz_alloc(&c->arena, sizeof *p->none);
    memset(p->none, 0, sizeof *p->none);
    p->none->kind = CZ_N_NONE;
    p->none->tok.kind = CZ_T_EOF;
    scope_push(p);                              /* file scope, shared by all imported files */
    for (int i = 0; i < CZ_NVEC; i++) {         /* the vector types are predeclared type names (08 8.9) */
        const char *nm = cz_vec_name(&cz_t_vec[i]);
        cz_token vt = { .kind = CZ_T_IDENT, .text = nm, .len = (uint32_t)strlen(nm) };
        declare(p, &vt, true);
    }
    if (path) seen_file(p, path);
    cz_node *u = parse_tokens(p, t, name);
    for (size_t k = 0; k < p->nseen; k++) free(p->seen[k]);
    free(p->seen);
    free(p->stk);
    free(p->slots);
    free(p->ents);
    free(p->scopes);
    return u;
}

cz_node *cz_parse_file(cz_ctx *c, cz_lexer *L, const char *path, const cz_parse_opts *o) {
    cz_tokens t = { 0 };
    cz_lex_file(L, path, &t);
    bool std = strcmp(path, "-") == 0;
    cz_node *u = parse(c, L, std ? "<stdin>" : path, std ? NULL : path, &t, o);
    cz_tokens_free(&t);
    return u;
}

cz_node *cz_parse_source(cz_ctx *c, cz_lexer *L, const char *name, const char *src, size_t len, const cz_parse_opts *o) {
    cz_tokens t = { 0 };
    cz_lex(L, name, src, len, &t);
    cz_node *u = parse(c, L, name, NULL, &t, o);
    cz_tokens_free(&t);
    return u;
}

/* ── Dump (czc --dump-ast) ───────────────────────────────────────────────── */

typedef struct dump_buf { char *p; size_t n, cap; } dump_buf;

static void label(const cz_ctx *c, const cz_node *n, uint32_t parent_file, FILE *f) {
    fputs(node_names[n->kind], f);
    const cz_token *t = &n->tok;
    switch (n->kind) {
    case CZ_N_NONE:
        return;
    case CZ_N_BINARY: case CZ_N_LOGICAL: case CZ_N_ASSIGN: case CZ_N_UNARY: case CZ_N_POSTFIX:
        fprintf(f, "(%s)", cz_tok_name(n->op));
        break;
    case CZ_N_SPEC:
        fprintf(f, " %s", cz_tok_name(n->op));
        if (t->kind == CZ_T_STRING) {
            fputc(' ', f);
            cz_put_bytes(f, t->v.s.ptr, t->v.s.len);
        }
        break;
    case CZ_N_PTR:
        if (n->op & CZ_Q_CONST) fputs(" const", f);
        if (n->op & CZ_Q_VOLATILE) fputs(" volatile", f);
        if (n->op & CZ_Q_RESTRICT) fputs(" restrict", f);
        break;
    case CZ_N_INSTANCE:
        fprintf(f, " %s %.*s", n->op == CZ_K_STRUCT ? "struct" : "union", (int)t->len, t->text);
        break;
    case CZ_N_GENERIC:
        fprintf(f, " [%u]", (unsigned)n->op);
        break;
    case CZ_N_STRUCT: case CZ_N_UNION: case CZ_N_ENUM:
        if (t->kind == CZ_T_IDENT) fprintf(f, " %.*s", (int)t->len, t->text);
        if (n->op) fputs(" {}", f);
        break;
    case CZ_N_INT: case CZ_N_FLOAT: case CZ_N_CHAR:
        fprintf(f, " %.*s", (int)t->len, t->text);
        break;
    case CZ_N_STRING: case CZ_N_IMPORT: case CZ_N_PRAGMA:
        if (t->kind == CZ_T_STRING || t->kind == CZ_T_PRAGMA) {
            fputc(' ', f);
            cz_put_bytes(f, t->v.s.ptr, t->v.s.len);
        }
        break;
    case CZ_N_PARAM:
        if (n->op == CZ_P_ELLIPSIS) fputs(" ...", f);
        break;
    case CZ_N_BOOL:
        fputs(n->op ? " true" : " false", f);
        break;
    case CZ_N_UNIT:
        fprintf(f, " %s\n", cz_file_name(c, n->pos.file));
        return;
    default:
        if (t->kind == CZ_T_IDENT) fprintf(f, " %.*s", (int)t->len, t->text);
        break;
    }
    if (n->type) {
        char tb[256];
        cz_type_str(n->type, tb, sizeof tb);
        fprintf(f, " : %s", tb);
        if (n->flags & CZ_NF_CONST) {
            if (n->type->kind == CZ_TY_FLOAT) fprintf(f, " = %.17g", n->cv.f);
            else if (n->type->kind == CZ_TY_BOOL) fputs(n->cv.i ? " = true" : " = false", f);
            else if (cz_signed(n->type)) fprintf(f, " = %lld", (long long)n->cv.i);
            else fprintf(f, " = %llu", (unsigned long long)n->cv.u);
        }
        if (n->flags & CZ_NF_LVALUE) fputs(" lv", f);
    }
    if (n->pos.file != parent_file) fprintf(f, " @%s:%u:%u", cz_file_name(c, n->pos.file), n->pos.line, n->pos.col);
    else fprintf(f, " @%u:%u", n->pos.line, n->pos.col);
}

static void push_prefix(dump_buf *pre, const char *add) {
    size_t al = strlen(add);
    pre->p = grow(pre->p, &pre->cap, pre->n + al, 1);
    memcpy(pre->p + pre->n, add, al);
    pre->n += al;
}

static void dump(const cz_ctx *c, const cz_node *n, uint32_t parent_file, FILE *f, dump_buf *pre) {
    label(c, n, parent_file, f);
    if (n->kind != CZ_N_UNIT) fputc('\n', f);
    uint32_t file = n->kind == CZ_N_NONE ? parent_file : n->pos.file;
    const cz_init *in = n->kind == CZ_N_INIT_LIST ? n->aux : NULL;
    size_t count = in ? in->n : n->nkids;
    for (size_t k = 0; k < count; k++) {
        bool last = k + 1 == count;
        fwrite(pre->p, 1, pre->n, f);
        fputs(last ? "└── " : "├── ", f);
        size_t old = pre->n;
        push_prefix(pre, last ? "    " : "│   ");
        if (in) {
            const cz_init_item *it = &in->items[k];
            char tb[256];
            cz_type_str(it->type, tb, sizeof tb);
            fprintf(f, "ITEM +%llu : %s", (unsigned long long)it->off, tb);
            if (it->bit_width) fprintf(f, " bits %u:%u", it->bit_off, it->bit_width);
            fputc('\n', f);
            fwrite(pre->p, 1, pre->n, f);
            fputs("└── ", f);
            push_prefix(pre, "    ");
            dump(c, it->expr, file, f, pre);
        } else {
            dump(c, n->kids[k], file, f, pre);
        }
        pre->n = old;
    }
}

void cz_dump_ast(const cz_ctx *c, const cz_node *n, FILE *f) {
    dump_buf pre = { 0 };
    dump(c, n, n->pos.file, f, &pre);
    free(pre.p);
}
