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

/* Cz parser (08-language.md §7, §8): recursive descent over the grammar of
 * 08-language.ebnf, building an AST whose nodes have any number of children.
 *
 *   cz_node *unit = cz_parse_file(&c, L, "prog.cz", &(cz_parse_opts){ 0 });
 *   if (c.errors == 0) cz_dump_ast(&c, unit, stdout);
 *
 * Nodes live in the context's arena. "import" is resolved while parsing (its
 * type names are needed to parse what follows): the IMPORT node's child is
 * the UNIT of the imported file, or NONE if the file was already imported.
 *
 * Children by kind (NONE stands for a missing optional part, so each kind
 * has a fixed number of children unless "..." says otherwise):
 *
 *   UNIT            items...                       (pos.file names the file)
 *   IMPORT          UNIT | NONE                    tok: the file name
 *   PRAGMA          -                              tok: the text after "pragma"
 *   STATIC_ASSERT   expression, STRING | NONE
 *   FUNC            ATTRS | NONE, SPECS, DECLARATOR, BLOCK
 *   DECL            ATTRS | NONE, SPECS, INIT_DECL...
 *   INIT_DECL       DECLARATOR, initializer | NONE
 *   ATTRS           ATTR...
 *   ATTR            arguments...                   tok: the name
 *   SPECS           SPEC | TYPENAME | STRUCT | UNION | ENUM ...
 *   SPEC            -                              op: the keyword; tok: the module of extern "module"
 *   TYPENAME        -                              tok: the typedef name
 *   STRUCT, UNION   FIELDS | STATIC_ASSERT ...     tok: the tag (if any); op: 1 if it has a body
 *   ENUM            ENUMERATOR...                  tok: the tag (if any); op: 1 if it has a body
 *   FIELDS          SPECS, FIELD...                (no FIELD: an anonymous member)
 *   FIELD           DECLARATOR | NONE, width | NONE
 *   ENUMERATOR      value | NONE                   tok: the name
 *   DECLARATOR      PTR | ARRAY | FUNCTION ...     tok: the name (kind CZ_T_EOF if none)
 *   PTR             -                              op: CZ_Q_* qualifiers
 *   ARRAY           size | NONE
 *   FUNCTION        PARAM...                       ("(void)" has none)
 *   PARAM           ATTRS | NONE, SPECS, DECLARATOR
 *   TYPE_NAME       SPECS, DECLARATOR
 *   INIT_LIST       (initializer | DESIG_INIT)...
 *   DESIG_INIT      (DESIG_INDEX | DESIG_FIELD)..., initializer
 *   DESIG_INDEX     expression
 *   DESIG_FIELD     -                              tok: the member
 *   BLOCK           items...
 *   EMPTY           -                              (the statement ";")
 *   IF              condition, then, else | NONE
 *   SWITCH, WHILE   expression, body
 *   DO              body, condition
 *   FOR             DECL | expression | NONE, condition | NONE, step | NONE, body
 *   CASE            value, statement
 *   DEFAULT         statement
 *   LABEL           statement                      tok: the label
 *   GOTO            -                              tok: the label
 *   BREAK, CONTINUE -
 *   RETURN          expression | NONE
 *   BINARY, LOGICAL, ASSIGN   left, right          op: the operator token ("," is a BINARY)
 *   UNARY, POSTFIX  operand                        op: the operator token
 *   COND            condition, then, else
 *   CAST            TYPE_NAME, operand
 *   CALL            callee, arguments...
 *   INDEX           base, index
 *   SLICE           base, start | NONE, end | NONE
 *   MEMBER, ARROW   base                           tok: the member
 *   SIZEOF          TYPE_NAME | expression
 *   ALIGNOF         TYPE_NAME
 *   COMPOUND_LIT    TYPE_NAME, INIT_LIST
 *   NAME            -                              tok: the identifier
 *   INT, FLOAT, CHAR, STRING  -                    tok: the literal
 *   BOOL            -                              op: 1 for true
 *   NULL            -
 *   CONV            operand                        (only after semantic analysis: an implicit conversion to its type)
 *
 * A declarator's children are its derivations read from the name outwards:
 * for "*a[3]" (an array of pointers) they are ARRAY, PTR; for "(*fp)(int)"
 * PTR, FUNCTION. The position of a BINARY, LOGICAL, ASSIGN, COND, CALL,
 * INDEX, SLICE, MEMBER, ARROW or POSTFIX node is that of its operator; of
 * other nodes, that of their first token. */
#ifndef CZ_PARSE_H
#define CZ_PARSE_H

#include "lex.h"

typedef enum cz_nkind {
#define CZ_NODE(id) CZ_N_##id,
#include "nodes.def"
    CZ_N_COUNT
} cz_nkind;

typedef enum cz_rule {
#define CZ_RULE(name) CZ_R_##name,
#include "rules.def"
    CZ_R_COUNT
} cz_rule;

enum { CZ_Q_CONST = 1, CZ_Q_VOLATILE = 2, CZ_Q_RESTRICT = 4 };

typedef struct cz_node {
    uint16_t kind;              /* CZ_N_* */
    uint16_t op;                /* operator token, keyword or flags (see above) */
    uint32_t nkids;
    struct cz_node **kids;
    cz_pos pos;
    cz_token tok;               /* identifier or literal, if any (kind CZ_T_EOF if none) */
    /* Filled in by semantic analysis (sema.h); all zero after parsing. */
    struct cz_type *type;
    struct cz_sym *sym;         /* NAME, and a declarator's or enumerator's symbol */
    void *aux;                  /* INIT_LIST: its cz_init; MEMBER, ARROW: the cz_member */
    union { int64_t i; uint64_t u; double f; } cv;  /* value if CZ_NF_CONST; MEMBER, ARROW: offset */
    uint16_t flags;             /* CZ_NF_* */
} cz_node;

enum { CZ_NF_CONST = 1, CZ_NF_LVALUE = 2 };

typedef struct cz_parse_opts {
    const char *const *incdirs; /* where "import" looks after the importing file's directory */
    size_t nincdirs;
    unsigned *rule_hits;        /* CZ_R_COUNT counters, incremented per rule applied; or NULL */
} cz_parse_opts;

/* Parse a file ("-": standard input) and everything it imports. Errors go to
 * the context; the result is a UNIT even then. */
cz_node *cz_parse_file(cz_ctx *c, cz_lexer *L, const char *path, const cz_parse_opts *o);
cz_node *cz_parse_source(cz_ctx *c, cz_lexer *L, const char *name, const char *src, size_t len, const cz_parse_opts *o);

const char *cz_node_name(int kind);
const char *cz_rule_name(int rule);
void cz_dump_ast(const cz_ctx *c, const cz_node *n, FILE *f);   /* czc --dump-ast */

/* Limits that keep recursion bounded (errors past them). */
enum { CZ_MAX_NESTING = 1000, CZ_MAX_CHAIN = 4096 };

#endif
