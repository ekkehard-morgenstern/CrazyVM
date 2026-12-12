# 08 — Cz: a C-like Language for CVM-64 (plan)

**Status:** design agreed (decisions in §11). Milestones 1 (lexer, §6.1), 2 (parser, §8.1), 3 (semantic analysis, §8.2), 4 (code generation, §8.3) and 5 (floats, strings and structs by value, §8.4) 6 (the standard library, §8.5) 7 (bit-fields, checked arithmetic, atomics, §8.6) and 8 (variadic functions, §8.7) and 9 (generics, §8.8) and 10 (vector types, §8.9) are done. Source files are `.cz`, and
the compiler is `czc`.

Cz is a systems language for CVM-64. Its syntax is ANSI C with a few changes. Every basic data
type is built in, including fixed-width integers, `bool` and a `string` type. Source text is
always UTF-8. A Cz program needs no preprocessor, but it can be run through the C preprocessor
(`cpp` from GCC) first.

The formal syntax is in §7, and also in [08-language.ebnf](08-language.ebnf). The two copies are
identical.

---

## 1. Goals and non-goals

**Goals**

- **Familiar:** a C programmer can read Cz at once, and most C code that avoids the
  preprocessor ports by renaming a few types.
- **Made for CVM-64:** every construct maps to a short, obvious instruction sequence (05, 07).
  The language exposes what the VM offers: host imports, exports, the two memory profiles,
  traps, vectors and atomics.
- **No preprocessor needed:** constants, inline functions, imports, enums and static
  assertions cover what C uses macros for. `cpp` still works for those who want it.
- **Usable as a back end:** other high-level languages can compile to Cz source. A built-in,
  binary-safe `string` type helps with that.
- **Simple to implement:** a regex-driven lexer, a recursive descent parser that builds an AST
  whose nodes have any number of children, then semantic analysis and code generation to CVM
  assembly text (07), which `cvm-as` turns into a module.

**Non-goals (for now)**

- Being a C compiler. Cz is not meant to compile existing C code unchanged.
- Garbage collection, classes or exceptions. These belong in a runtime written in Cz
  (README "Non-goals").
- Optimization beyond what a simple code generator does. The VM's tiers do the rest.

---

## 2. Decisions at a glance

| Topic | Decision | Why |
|---|---|---|
| Syntax | ANSI C declarations, statements and expressions, plus a few C99 and C23 forms (`//` comments, declarations in `for`, designated initializers, compound literals, `[[attributes]]`, `static_assert`) | Familiar; a recursive descent parser handles it |
| Basic types | All built-in keywords: `int8`…`uint64`, `float32`, `float64`, `bool`, `char`, `rune`, `isize`, `usize`, `string`; C spellings (`int`, `long`, `unsigned`, …) are aliases | No headers needed for `stdint.h`, `stdbool.h`, `stddef.h` |
| Character set | UTF-8, fixed; `char` is a byte (a UTF-8 code unit), `rune` a code point | One encoding, no locale dependence |
| Strings | A built-in immutable `string` value: a pointer and a length. Binary-safe: any bytes, NUL included. Indexing and slicing are always bounds-checked (VM trap `BOUNDS`) | Safe text and byte handling; a target for other languages |
| Preprocessor | Not needed. If used, it is plain `cpp`; the lexer reads its line markers and passes its `#pragma` lines on | Both work with one lexer |
| Files | `import "file.cz";` reads a file once. One compiler run makes one CVM module | The VM has no linking between modules (04) |
| Host calls | `extern "module" T f(...);` declares an import, called with `HCALL` | Matches the `IMPT` section |
| Overflow | Integers wrap; division by zero traps (`DIV_ZERO`) | What the VM does (01 §3, §8); no undefined behaviour here |
| `int` | 32 bits | Compatibility with C |
| Narrowing conversions | Implicit, with a warning | Compatibility with C |
| Arrays | As in C: no bounds checks, decay to pointers | Kept for now |
| Variadic functions | A trailing parameter collects the extra arguments as an array of tagged values (§8.7) | The VM ABI has no `va_list`; this is type-safe and needs no ABI change |
| Generics | `generic[T] ...` declarations, instances `f[int32]` and `struct list[int32]`, made once per type list (§8.8) | Monomorphization costs nothing at run time and needs no ABI change |
| Vector types | Eleven predeclared type names (`int32x4`, `float32x4`, `vec128`, ...); operators act on all lanes; vector functions without a declaration (§8.9) | They map one to one onto the VM's vector instructions and need no new syntax |
| Typedef names | Kept; the parser tracks them (the classic "lexer hack", done in the parser) | Needed for C syntax |

---

## 3. Differences from C

**Removed**

- The preprocessor as part of the language. `#` lines other than line markers and pragmas are
  errors. Run `cpp` first to use macros.
- K&R function definitions, implicit `int`, trigraphs, digraphs.
- `auto` and `register` (reserved), `long long`, `long double`, `_Bool`, `_Complex`.
- C-style variadic functions (`va_list`, `<stdarg.h>`); Cz has its own form (§8.7).
- Undefined behaviour on signed overflow, and on shift counts too large for the type. Integers
  wrap. A shift count is masked to the operand's width, as the VM does.

**Changed**

- Basic types are built-in keywords (§4). `char` is always unsigned and 8 bits.
- String literals have type `string`. A literal also converts to `const char *`, pointing at the
  same bytes followed by a NUL, so C-style functions can take it.
- Strings are binary-safe. Their length is stored, not found by searching for a NUL, so a
  string can hold any bytes, NUL included.
- Character constants have type `rune` (the code point).
- `const` objects whose initializer is a constant expression are compile-time constants, usable
  as array sizes and `case` labels, as in C++.

**Added**

- `bool`, `true`, `false`, `null`.
- `string`, string slicing `s[a:b]`, and the members `.ptr` and `.len`.
- `import "file";`.
- `extern "module"` for host imports.
- Attributes: `[[export]]`, `[[export("name")]]`, `[[entry]]`, `[[pure]]`, `[[may_trap]]`,
  `[[noalloc]]`, `[[noreturn]]`, `[[align(n)]]`, `[[readonly]]`.
- `static_assert` and `alignof`.

---

## 4. Types

### 4.1 Built-in types

| Type | Size | Align | Meaning | VM |
|---|---|---|---|---|
| `void` | — | — | no value | — |
| `bool` | 1 | 1 | `false` or `true` (0 or 1) | `ld8u`/`st8` |
| `char` | 1 | 1 | a UTF-8 code unit (unsigned) | `ld8u`/`st8` |
| `rune` | 4 | 4 | a Unicode code point | `ld32u`/`st32` |
| `int8`, `int16`, `int32`, `int64` | 1, 2, 4, 8 | = size | signed two's complement | sign-extending loads, `W` ops for 32 bits |
| `uint8`, `uint16`, `uint32`, `uint64` | 1, 2, 4, 8 | = size | unsigned | zero-extending loads |
| `isize`, `usize` | 8 | 8 | pointer differences, sizes and indices | 64-bit ops |
| `float32`, `float64` | 4, 8 | = size | IEEE 754 binary32, binary64 | `.S`, `.D` instructions, `v` registers |
| `string` | 16 | 8 | immutable UTF-8 text: pointer and length | two registers (§4.5) |
| `T *` | 8 | 8 | pointer | 64 bits; the sandbox uses the low 32 (01 §3) |
| `T (*)(…)` | 8 | 8 | function pointer, a VM `fnref` | `lfn`, `callr` |

**C spellings** are aliases: `short` = `int16`, `int` = `int32`, `long` = `int64`, `float` =
`float32`, `double` = `float64`. `signed` and `unsigned` combine with `char`, `short`, `int` and
`long`. Alone, they mean `int32` and `uint32`. `unsigned char` is `uint8` and `signed char` is
`int8`. `int` is 32 bits, as in C on 64-bit hosts, so ported code behaves the same.

### 4.2 Integer arithmetic

- **Promotion:** operands narrower than 32 bits are widened to `int32` first, as in C. This fits
  the VM's 32-bit `W` instructions.
- **Usual arithmetic conversions,** as in C but by width: the narrower operand converts to the
  wider type. At the same width, signed converts to unsigned.
- **Narrowing** (to a smaller integer type, from `float64` to `float32`, or from a float to an
  integer) is implicit, as in C, and the compiler warns about it. A constant that fits does not warn
  (§8.2). An explicit cast silences the warning. The compiler also
  warns when a conversion changes the sign of a negative constant.
- **Overflow wraps.** `+`, `-` and `*` wrap. Checked arithmetic is available through built-ins
  that use `ADDT`, `SUBT` and `MULT` (trap `OVERFLOW`).
- **Float to integer** truncates toward zero and saturates: a value past the range of the target gives its
  smallest or largest value, and NaN gives 0 (the VM's `cvts` forms). Targets narrower than 32 bits convert
  to `int32` first and then wrap like any `int32` conversion. C leaves these cases undefined.
- **Division:** by zero traps `DIV_ZERO`. `INT_MIN / -1` wraps to `INT_MIN`; `INT_MIN % -1` is 0.
- **Shifts:** the count is masked to the width (`& 31` or `& 63`). `>>` is arithmetic for signed
  types and logical for unsigned ones.

### 4.3 Pointers and function pointers

- **Data pointers** are 64-bit addresses. In the sandbox profile, only the low 32 bits are used,
  and an access outside the sandbox traps `MEM_FAULT`. The same source compiles for both
  profiles.
- **Function pointers** are VM function references (`LFN`, called with `CALLR`). In the sandbox
  they are not addresses, so converting between function pointers and data pointers or integers
  is not allowed (casts to `usize` excepted, for hashing).
- **`null`** is the null pointer constant for both kinds. Calling a null function pointer traps
  `BAD_FNREF`.

### 4.4 Structs, unions, enums, arrays

- **Structs and unions** use C layout: members in order, each at its natural alignment, with
  the size rounded up to the largest alignment. `[[align(n)]]` raises the alignment.
- **Bit-fields** follow the C layout (§8.2) and are read, written and initialized like other members (§8.6). They have no address.
- **Enums** have type `int32` unless a value does not fit, in which case they are `int64`.
- **Arrays** are as in C: they decay to pointers, and indexing them is not bounds-checked. Only
  strings are checked.

### 4.5 `string`

A `string` is a value of two words: `ptr` (the address of the first byte) and `len` (the
number of bytes). The bytes are never changed through a `string`.

**Binary-safe:** the length is stored, not found by looking for a NUL. A string can hold any
bytes, NUL and invalid UTF-8 included. Nothing in the language checks the bytes. Text is UTF-8
by convention, and library functions that decode text say how they treat invalid sequences.

| Operation | Meaning | Cost |
|---|---|---|
| `"text"` | a literal; its bytes, plus a NUL that is not part of `len`, live in read-only data. `\0` and `\xHH` put any byte in it | none at run time |
| `s.len`, `s.ptr` | the length in bytes (`usize`), and a pointer to the first byte (`const char *`) | free |
| `s[i]` | the byte at `i` (`char`); traps `BOUNDS` if `i >= s.len` | `chk`, then a load |
| `s[a:b]`, `s[a:]`, `s[:b]`, `s[:]` | the bytes from `a` up to `b`, as a new view of the same bytes; traps `BOUNDS` unless `a <= b <= s.len` | two `chk` |
| `a == b`, `a != b` | equal lengths and equal bytes | a library call |
| `<`, `<=`, `>`, `>=` | byte by byte as unsigned values; a string that is a prefix of the other is the smaller one. For valid UTF-8 this is code point order | a library call |
| `(string){ p, n }` | make a string from a pointer and a length (not checked) | free |

**Rules:**
- **Bounds checks are always on.** There is no switch to turn them off. They use the VM's `chk`
  instruction (03, row E), which traps `BOUNDS` (01 §8): `chk i, len` before an access, and
  `chk b, len+1` and `chk a, b+1` for a slice. Each is one compare and a branch to an
  out-of-line stub in translated code.
- **No allocation:** the core language never allocates. Building strings (concatenation,
  formatting, conversion from numbers) is done by library functions that take a buffer or an
  allocator. This keeps the VM free of a hidden heap and garbage collector.
- **To C-style functions:** only literals convert to `const char *` implicitly, because only
  they are known to end in a NUL. Other strings go through `s.ptr` together with `s.len`. A
  function that expects a NUL-terminated string would also stop at an embedded NUL, so the
  compiler warns when a literal that contains `\0` converts to `const char *`.
- **Passing:** a `string` argument uses two consecutive integer argument registers (for example
  `a0` = `ptr`, `a1` = `len`). A `string` result comes back in `a0` and `a1`. Both fit the VM ABI
  (01 §6.1).

---

## 5. Source files and the preprocessor

### 5.1 Character set

- **UTF-8 only:** source files are UTF-8. The lexer rejects invalid UTF-8, and a byte order mark
  at the start of a file is skipped.
- **Identifiers are ASCII** (`[A-Za-z_][A-Za-z0-9_]*`). Other UTF-8 text may appear in comments,
  string literals and character constants. Non-ASCII identifiers can be allowed later without
  breaking anything.
- **Escapes** in string literals and character constants: `\n \t \r \f \v \a \b \e \0 \\ \' \"`,
  `\xHH` (one byte), and `\uHHHH`, `\UHHHHHHHH` (a code point, written as UTF-8). With `\0` and
  `\xHH` a string literal can hold any byte, even though the source file itself is valid UTF-8.

### 5.2 Without a preprocessor

What C needs macros for, Cz does directly:

| C | Cz |
|---|---|
| `#include "x.h"` | `import "x.cz";` reads the file once per program; later imports of the same file do nothing |
| `#define N 64` | `const usize N = 64;` or an `enum` |
| `#define MAX(a,b) ...` | a `static inline` function |
| `#if` for profiles | `#pragma` options and `static_assert`; conditional compilation needs `cpp` |
| `NULL`, `true`, `false` | keywords |
| `stdint.h`, `stdbool.h`, `stddef.h` | built-in types |

**Imports:**
- Paths are relative to the importing file, then to the directories given with `-I`.
- All files of one compilation make one CVM module, and all their top-level names share one
  namespace. `static` gives a top-level name file scope.
- A declaration can come after its use in another function: the compiler collects all top-level
  declarations before checking function bodies.

**Module settings** come from pragmas. The VM's module directives (07 §1.3) map one to one:

```c
#pragma cvm profile sandbox
#pragma cvm memory 16, 256        // initial and maximum 64 KiB pages
#pragma cvm stack 256             // KiB
#pragma cvm flags deterministic auto_poll
```

### 5.3 With `cpp`

```
cpp -undef -nostdinc -I include prog.cz | czc - -o prog.s
cvm-as prog.s -o prog.cvm
```

- **`-undef`** keeps out host macros such as `linux` and `__x86_64__`, which say nothing about
  the VM. **`-nostdinc`** keeps out the C library headers.
- **Line markers:** the lexer reads the markers `cpp` writes (`# 12 "file.cz" 2`), so error
  messages point at the original files.
- **Pragmas:** `cpp` passes `#pragma` lines through unchanged, so §5.2 works the same way.
- **Imports:** `import` still works after `cpp`, and mixing it with `#include` is allowed.
- **Predefined macro:** `czc -E` is planned to run `cpp` itself and define `__CZ__`.

---

## 6. Lexical analysis

The tokens and their regular expressions are in part 1 of the grammar (§7). The lexer works
like this:

1. **Read and check:** read the whole file into memory and check that it is valid UTF-8.
2. **Compile the regexes once:** call `regcomp(REG_EXTENDED)` on each token class, under the
   `C` locale so that bracket expressions work on bytes. Each pattern is anchored with
   `^( … )`.
3. **At each position:**
   - **`#` lines:** at the start of a line, try `LINE_MARKER` and `PRAGMA`. The match must reach
     the end of the line.
   - **All other tokens:** skip whitespace and comments. The first character picks the
     candidate classes (a digit: numbers; a letter: identifiers; a quote: literals), and only
     their regexes run. The longest match wins (maximal munch). If two match the same length,
     the one listed first wins, so `1.5` is a `FLOATING_CONSTANT`, not `1` and `.5`.
   - **Bounded matching:** every match is limited to the end of the current line
     (`REG_STARTEND`), so the cost per token does not grow with the file. Only block comments
     may cross lines.
   - **Punctuators:** these are fixed strings. A small table, longest first, is faster than a
     regex and gives the same result.
   - **Keywords:** an `IDENTIFIER` is looked up in a keyword hash table.
4. **What a token records:** its kind, its text (a pointer and length into the buffer), and its
   file, line and column. Line markers change the file and line numbers.
5. **Decoding:** the values of literals (numbers, escapes, joined string literals) are decoded
   after matching. Errors such as a bad escape are reported at the token.

**Speed:** measured on a generated file of 149,000 lines (1.19 million tokens), lexing takes
about 0.3 s, roughly 500,000 lines per second. About 60% of that is in `regexec`. If it ever
matters, all classes can go into one alternation, using the subexpression offsets to see which
one matched.

### 6.1 Implementation (milestone 1)

The lexer is `src/cz/lex.c`, and its keyword and punctuator tables are `src/cz/tokens.def`.
`czc --dump-tokens FILE` prints one line per token. Its tests:
- **`tests/cz/lex/*.cz`:** each file's dump and messages must equal its `.out` file. The
  corpus covers every keyword and punctuator, all literal forms, line markers, pragmas, a byte
  order mark with CRLF line ends, real `cpp` output, and one file for each kind of error.
- **`tests/test_czlex.c`:**
  - checks that the lexer's regexes, keywords, reserved words and punctuators are exactly those
    of `08-language.ebnf`;
  - re-lexes each error-free file from its token spellings and compares the values;
  - lexes randomly damaged copies of the corpus, which is the fuzz test under ASan and UBSan.

These rules were settled while writing it:

| Case | Rule |
|---|---|
| A number followed at once by a letter, digit, `_` or `.` (`1ul`, `0x`, `08`, `1.2.3`, `1e`) | one invalid constant, not several tokens |
| `\0` followed by an octal digit | an error: C would read an octal escape, and Cz has none, so it refuses rather than differ silently |
| `\x`, `\u`, `\U` | exactly 2, 4 or 8 hex digits; `\u` and `\U` must name a code point (no surrogates, at most U+10FFFF) |
| `\xHH` in a character constant | the value `HH` |
| Integer constant above 2⁶⁴ − 1 | an error |
| Floating constant too large for its type | an error |
| Floating constant that becomes 0 | a warning |
| Adjacent string literals | joined across comments, newlines and line markers (as in C), but not across a pragma |
| Comments in a `#pragma` line | removed from the pragma's text, as `cpp` would. A block comment there must end on that line |
| Invalid UTF-8 or a NUL byte | one error at that byte; the rest of the file is not lexed |
| Columns | counted in code points, so a tab or an `é` is one column |
| Messages | `file:line:col: error: text`, as GCC writes them; at most 20 errors, then the lexer stops |
| Line ends | `\n` or `\r\n` |

---

## 7. Formal syntax (EBNF)

The grammar below is also in [08-language.ebnf](08-language.ebnf).

**Notation:**

| Form | Meaning |
|---|---|
| `rule = … ;` | a production |
| `"text"` | a terminal |
| `/regex/` | a terminal matched by a POSIX extended regular expression |
| `a b` | sequence |
| `a \| b` | alternative |
| `( … )` | grouping |
| `[ … ]` | optional |
| `{ … }` | zero or more times |
| `(* … *)` | comment (comments nest) |

**Parsing:**
- **Lookahead:** the parser is recursive descent with one token of lookahead. A few places need
  more, or need to know whether an identifier names a type; the grammar marks them with
  `(* decide: … *)`.
- **Type names:** the parser keeps a scope stack of `typedef` names, so it can tell `T * x;` (a
  declaration) from `a * b;` (an expression), as every C parser must.
- **Labels:** an identifier followed by `:` at the start of a statement is a label. This is the
  only place that needs two tokens of lookahead.

```ebnf
(* ===========================================================================
   Cz — a C-like language for CVM-64: formal syntax (draft 1)
   Companion to 08-language.md, which explains the design.

   Notation
     rule = expression ;      a production; every rule ends with ";"
     "text"                    a terminal, written exactly as shown
     /regex/                   a terminal matched by a POSIX extended regular
                               expression (regcomp with REG_EXTENDED, C locale,
                               so bracket expressions work on bytes); inside
                               /.../ the sequences \n \t \r \f \v stand for the
                               control characters and \/ for "/", all other text
                               is passed to regcomp unchanged
     a b                       sequence
     a | b                     alternative
     ( ... )                   grouping
     [ ... ]                   optional: zero or one time
     { ... }                   repetition: zero or more times
     (* ... *)                 comment; comments nest

   Rule names in UPPER CASE are tokens produced by the lexical analyzer
   (part 1). Rule names in lower case are syntax rules (part 2). In part 2,
   quoted terminals stand for the punctuator or keyword token of that text.

   The grammar is written for a recursive descent parser with one token of
   lookahead. The few places that need more, or need to know which
   identifiers name types, are marked "(* decide: ... *)".
   =========================================================================== *)


(* ---------------------------------------------------------------------------
   Part 1: lexical grammar
   The lexer skips WHITESPACE and COMMENTs, takes the longest match among all
   token rules at the current position (maximal munch), and turns an
   IDENTIFIER spelled like a keyword into that keyword.
   --------------------------------------------------------------------------- *)

WHITESPACE          = /[ \t\r\n\f\v]+/ ;

COMMENT             = /\/\/[^\n]*/                              (* to end of line *)
                    | /\/\*([^*]|\*+[^*\/])*\*+\//              (* not nested     *)
                    ;

(* A line that starts with "#" (after optional blanks). Only the two forms
   below are allowed: the line markers that cpp writes, and pragmas, which
   cpp passes through unchanged. The match must reach the end of the line
   ("#pragmatic" is not a pragma). Any other "#" line is an error: run cpp
   first. *)
LINE_MARKER         = /#[ \t]*(line[ \t]+)?[0-9]+([ \t]+"([^"\\\n]|\\.)*"([ \t]+[0-9]+)*)?[ \t]*/ ;
PRAGMA              = /#[ \t]*pragma([ \t][^\n]*)?/ ;

IDENTIFIER          = /[A-Za-z_][A-Za-z0-9_]*/ ;                (* and not a KEYWORD *)

KEYWORD             = "alignof" | "bool" | "break" | "case" | "char" | "const"
                    | "continue" | "default" | "do" | "double" | "else" | "enum"
                    | "extern" | "false" | "float" | "float32" | "float64" | "for"
                    | "generic" | "goto" | "if" | "import" | "inline" | "int" | "int8"
                    | "int16" | "int32" | "int64" | "isize" | "long" | "null"
                    | "restrict" | "return" | "rune" | "short" | "signed"
                    | "sizeof" | "static" | "static_assert" | "string" | "struct"
                    | "switch" | "true" | "typedef" | "uint8" | "uint16"
                    | "uint32" | "uint64" | "union" | "unsigned" | "usize"
                    | "void" | "volatile" | "while"
                    ;
(* Reserved for later versions; rejected as identifiers:
   "defer", "auto", "register", "asm", "_Generic". *)

INTEGER_CONSTANT    = /(0[xX][0-9A-Fa-f]+|0[bB][01]+|0[0-7]*|[1-9][0-9]*)[uU]?/ ;

FLOATING_CONSTANT   = /([0-9]+\.[0-9]*|\.[0-9]+)([eE][+-]?[0-9]+)?[fF]?/
                    | /[0-9]+[eE][+-]?[0-9]+[fF]?/
                    ;

(* The text between the quotes is UTF-8. Escapes: \n \t \r \f \v \a \b \e
   \0 \\ \' \" \xHH (one byte), \uHHHH and \UHHHHHHHH (a code point, stored
   as UTF-8). The lexer checks escapes and UTF-8 after matching. With \0
   and \xHH a string literal can hold any byte: strings are binary-safe. *)
CHARACTER_CONSTANT  = /'([^'\\\n]|\\.)+'/ ;                     (* one code point *)
STRING_LITERAL      = /"([^"\\\n]|\\.)*"/ ;

PUNCTUATOR          = "..." | "<<=" | ">>=" | "->" | "++" | "--" | "<<" | ">>" | "<="
                    | ">=" | "==" | "!=" | "&&" | "||" | "*=" | "/=" | "%="
                    | "+=" | "-=" | "&=" | "^=" | "|=" | "[" | "]" | "(" | ")"
                    | "{" | "}" | "." | "&" | "*" | "+" | "-" | "~" | "!" | "/"
                    | "%" | "<" | ">" | "^" | "|" | "?" | ":" | ";" | "=" | ","
                    ;


(* ---------------------------------------------------------------------------
   Part 2: syntax
   --------------------------------------------------------------------------- *)

(* ---- Translation unit ---------------------------------------------------- *)

translation_unit    = { external_item } ;

external_item       = import_declaration
                    | PRAGMA
                    | static_assertion
                    | generic_declaration
                    | external_declaration
                    | ";"
                    ;

import_declaration  = "import" STRING_LITERAL ";" ;

static_assertion    = "static_assert" "(" constant_expression [ "," STRING_LITERAL ] ")" ";" ;

(* The names are types inside the declaration. It must be a function definition or a
   struct or union declaration with a body and no declarator (see 8.8). *)
generic_declaration = "generic" "[" IDENTIFIER { "," IDENTIFIER } "]" external_declaration ;

(* A function definition when the declarator declares a function and a body
   follows; otherwise a declaration. *)
external_declaration = [ attributes ] declaration_specifiers
                       ( ";"
                       | declarator ( compound_statement | declaration_rest ) )
                    ;

declaration_rest    = [ "=" initializer ] { "," init_declarator } ";" ;


(* ---- Attributes ---------------------------------------------------------- *)

(* [[export]], [[export("name")]], [[entry]], [[pure]], [[may_trap]],
   [[noalloc]], [[noreturn]], [[align(16)]], [[readonly]] *)
attributes          = attribute_group { attribute_group } ;
attribute_group     = "[" "[" [ attribute { "," attribute } ] "]" "]" ;
attribute           = IDENTIFIER [ "(" [ attribute_argument { "," attribute_argument } ] ")" ] ;
attribute_argument  = conditional_expression ;


(* ---- Declarations -------------------------------------------------------- *)

declaration         = [ attributes ] declaration_specifiers
                      [ init_declarator { "," init_declarator } ] ";"
                    ;

init_declarator     = declarator [ "=" initializer ] ;

(* Any order, as in C ("static const int32", "unsigned long"). Which
   combinations are valid is checked after parsing. *)
declaration_specifiers = declaration_specifier { declaration_specifier } ;

declaration_specifier = storage_class_specifier
                    | type_qualifier
                    | function_specifier
                    | type_specifier
                    ;

(* extern "module" declares a host import (HCALL), e.g.
   extern "libc" int64 write(int32 fd, const char *buf, usize n); *)
storage_class_specifier = "typedef"
                    | "extern" [ STRING_LITERAL ]
                    | "static"
                    ;

type_qualifier      = "const" | "volatile" | "restrict" ;

function_specifier  = "inline" ;

type_specifier      = basic_type
                    | "signed" | "unsigned"
                    | struct_or_union_specifier
                    | enum_specifier
                    | typedef_name
                    ;

basic_type          = "void" | "bool" | "char" | "rune" | "string"
                    | "int8" | "int16" | "int32" | "int64"
                    | "uint8" | "uint16" | "uint32" | "uint64"
                    | "isize" | "usize" | "float32" | "float64"
                    | "short" | "int" | "long" | "float" | "double"
                    ;

(* decide: an IDENTIFIER declared by "typedef" in an enclosing scope, and
   only while no other type_specifier has been seen in the same
   declaration_specifiers (so that "typedef int32 T; { T T; }" works). The
   parser keeps its own scope stack of type names for this. *)
typedef_name        = IDENTIFIER ;

struct_or_union_specifier = ( "struct" | "union" )
                      ( IDENTIFIER [ struct_body | type_arguments ] | struct_body )
                    ;

struct_body         = "{" { struct_member } "}" ;

(* "[" followed by a type: the type arguments of a generic struct or function.
   In an expression, "x[T]" is an index unless T starts a type (a type keyword or a
   type name), which no index expression can. *)
type_arguments      = "[" type_name { "," type_name } "]" ;

(* Without a declarator: an anonymous struct or union member. *)
struct_member       = specifier_qualifier_list
                      [ struct_declarator { "," struct_declarator } ] ";"
                    | static_assertion
                    ;

specifier_qualifier_list = ( type_specifier | type_qualifier )
                      { type_specifier | type_qualifier }
                    ;

struct_declarator   = declarator [ ":" constant_expression ]
                    | ":" constant_expression                   (* padding bit-field *)
                    ;

enum_specifier      = "enum" ( IDENTIFIER [ enum_body ] | enum_body ) ;

(* A trailing comma is allowed: after ",", a "}" ends the list. *)
enum_body           = "{" enumerator { "," enumerator } [ "," ] "}" ;

enumerator          = IDENTIFIER [ "=" constant_expression ] ;


(* ---- Declarators --------------------------------------------------------- *)

declarator          = { pointer } direct_declarator ;

pointer             = "*" { type_qualifier } ;

direct_declarator   = ( IDENTIFIER | "(" declarator ")" ) { declarator_suffix } ;

declarator_suffix   = "[" [ constant_expression ] "]"
                    | "(" parameter_list ")"
                    ;

(* "( void )" alone means no parameters. A "..." after the last parameter makes the
   function variadic: that parameter collects the extra arguments (see 8.7). *)
parameter_list      = [ parameter_declaration { "," parameter_declaration } [ "..." ] ] ;

parameter_declaration = [ attributes ] declaration_specifiers [ parameter_declarator ] ;

(* A declarator whose name may be left out. decide: after "(", a nested
   declarator follows if the next token is "*", "(", "[" or an IDENTIFIER
   that is not a type name; otherwise (a type keyword, a type name, or ")")
   the "(" opens a parameter list. *)
parameter_declarator = { pointer } [ direct_parameter_declarator ] ;

direct_parameter_declarator = ( IDENTIFIER | "(" parameter_declarator ")" ) { declarator_suffix }
                    | declarator_suffix { declarator_suffix }
                    ;

type_name           = specifier_qualifier_list [ abstract_declarator ] ;

abstract_declarator = { pointer } [ direct_abstract_declarator ] ;

(* decide: as for parameter_declarator, "(" "*" or "(" "(" or "(" "["
   starts a nested abstract declarator; anything else a parameter list. *)
direct_abstract_declarator = ( "(" abstract_declarator ")" | declarator_suffix )
                      { declarator_suffix }
                    ;


(* ---- Initializers -------------------------------------------------------- *)

initializer         = assignment_expression
                    | braced_initializer
                    ;

(* "{}" is allowed and zero-fills. A trailing comma is allowed. *)
braced_initializer  = "{" [ designated_initializer { "," designated_initializer } [ "," ] ] "}" ;

designated_initializer = [ designation "=" ] initializer ;

designation         = designator { designator } ;

designator          = "[" constant_expression "]"
                    | "." IDENTIFIER
                    ;


(* ---- Statements ---------------------------------------------------------- *)

compound_statement  = "{" { block_item } "}" ;

(* decide: a declaration starts with "[", static_assert, a storage class,
   type qualifier, function specifier, type keyword, "struct", "union",
   "enum", or a type name that is not followed by ":". *)
block_item          = declaration
                    | static_assertion
                    | statement
                    ;

statement           = labeled_statement
                    | compound_statement
                    | expression_statement
                    | selection_statement
                    | iteration_statement
                    | jump_statement
                    ;

(* decide: IDENTIFIER followed by ":" is a label (two tokens of lookahead). *)
labeled_statement   = IDENTIFIER ":" statement
                    | "case" constant_expression ":" statement
                    | "default" ":" statement
                    ;

expression_statement = [ expression ] ";" ;

selection_statement = "if" "(" expression ")" statement [ "else" statement ]
                    | "switch" "(" expression ")" statement
                    ;

iteration_statement = "while" "(" expression ")" statement
                    | "do" statement "while" "(" expression ")" ";"
                    | "for" "(" ( declaration | expression_statement )
                      [ expression ] ";" [ expression ] ")" statement
                    ;

jump_statement      = "goto" IDENTIFIER ";"
                    | "continue" ";"
                    | "break" ";"
                    | "return" [ expression ] ";"
                    ;


(* ---- Expressions, lowest precedence first --------------------------------- *)

expression          = assignment_expression { "," assignment_expression } ;

(* The left side must be an lvalue; that is checked after parsing. *)
assignment_expression = conditional_expression
                      [ assignment_operator assignment_expression ]
                    ;

assignment_operator = "=" | "*=" | "/=" | "%=" | "+=" | "-="
                    | "<<=" | ">>=" | "&=" | "^=" | "|="
                    ;

conditional_expression = logical_or_expression
                      [ "?" expression ":" conditional_expression ]
                    ;

constant_expression = conditional_expression ;

logical_or_expression  = logical_and_expression { "||" logical_and_expression } ;
logical_and_expression = inclusive_or_expression { "&&" inclusive_or_expression } ;
inclusive_or_expression = exclusive_or_expression { "|" exclusive_or_expression } ;
exclusive_or_expression = and_expression { "^" and_expression } ;
and_expression      = equality_expression { "&" equality_expression } ;
equality_expression = relational_expression { ( "==" | "!=" ) relational_expression } ;
relational_expression = shift_expression { ( "<" | ">" | "<=" | ">=" ) shift_expression } ;
shift_expression    = additive_expression { ( "<<" | ">>" ) additive_expression } ;
additive_expression = multiplicative_expression { ( "+" | "-" ) multiplicative_expression } ;
multiplicative_expression = cast_expression { ( "*" | "/" | "%" ) cast_expression } ;

(* decide: "(" followed by a type keyword, "struct", "union", "enum", a type
   qualifier or a type name starts a cast, or a compound literal if a "{"
   follows the ")". *)
cast_expression     = "(" type_name ")" ( cast_expression | compound_literal_rest )
                    | unary_expression
                    ;

compound_literal_rest = braced_initializer { postfix_suffix } ;

unary_expression    = postfix_expression
                    | ( "++" | "--" ) unary_expression
                    | unary_operator cast_expression
                    | "sizeof" ( "(" type_name ")" | unary_expression )   (* decide: as for casts *)
                    | "alignof" "(" type_name ")"
                    ;

unary_operator      = "&" | "*" | "+" | "-" | "~" | "!" ;

postfix_expression  = primary_expression { postfix_suffix } ;

postfix_suffix      = "[" subscript "]"
                    | type_arguments
                    | "(" [ argument_list ] ")"
                    | "." IDENTIFIER
                    | "->" IDENTIFIER
                    | "++"
                    | "--"
                    ;

(* "s[i]" indexes; "s[a:b]", "s[a:]", "s[:b]" and "s[:]" slice a string. *)
subscript           = expression [ ":" [ expression ] ]
                    | ":" [ expression ]
                    ;

argument_list       = assignment_expression { "," assignment_expression } ;

(* Adjacent string literals are joined, as in C. *)
primary_expression  = IDENTIFIER
                    | constant
                    | STRING_LITERAL { STRING_LITERAL }
                    | "(" expression ")"
                    ;

constant            = INTEGER_CONSTANT
                    | FLOATING_CONSTANT
                    | CHARACTER_CONSTANT
                    | "true" | "false" | "null"
                    ;
```

---

## 8. Abstract syntax tree

**The node:** every node has the same shape, and any number of children.

```c
typedef struct cz_node {
    uint16_t kind;              /* CZ_N_*: the list is src/cz/nodes.def */
    uint16_t op;                /* operator token, keyword or flags */
    uint32_t nkids;
    struct cz_node **kids;      /* ordered children */
    cz_pos pos;                 /* file, line, column (of the operator, for operators) */
    cz_token tok;               /* identifier or literal, if any */
    struct cz_type *type;       /* filled in by semantic analysis */
    struct cz_sym *sym;         /* resolved name, filled in later */
} cz_node;
```

**Allocation:** nodes come from the compilation's arena, which is freed at once at the end.
Children are collected on one stack while a rule is parsed, then copied into the arena.

**Fixed shape:** a part that may be missing is a `NONE` node, so each kind has a fixed number
of children (except the lists, marked "..."). The full table is in the header comment of
`src/cz/parse.h`. In short:

| Kind | Children |
|---|---|
| `UNIT` | one per external item (`pos.file` is the file as read) |
| `IMPORT` | the `UNIT` of the imported file, or `NONE` if it was already imported |
| `PRAGMA` | none (the token holds the text) |
| `STATIC_ASSERT` | expression, message (`STRING` or `NONE`) |
| `FUNC` | attributes (`ATTRS` or `NONE`), `SPECS`, `DECLARATOR`, `BLOCK` |
| `DECL` | attributes, `SPECS`, then one `INIT_DECL` per declarator |
| `INIT_DECL` | `DECLARATOR`, initializer (or `NONE`) |
| `ATTRS` | one `ATTR` per attribute, each with its arguments |
| `SPECS` | one per specifier: `SPEC` (keyword in `op`), `TYPENAME`, `STRUCT`, `UNION` or `ENUM` |
| `STRUCT`, `UNION` | `FIELDS` and `STATIC_ASSERT` members (`op` is 1 if there is a body) |
| `FIELDS` | `SPECS`, then one `FIELD` (`DECLARATOR` or `NONE`, bit width or `NONE`) per declarator |
| `ENUM` | one `ENUMERATOR` (value or `NONE`) per name |
| `DECLARATOR` | the type spine: `PTR`, `ARRAY` and `FUNCTION` nodes (see below); the name is the token |
| `PARAM` | attributes, `SPECS`, `DECLARATOR` |
| `TYPE_NAME` | `SPECS`, `DECLARATOR` |
| `INIT_LIST` | the elements; one with a designation is a `DESIG_INIT` (designators, then the initializer) |
| `BLOCK` | one per block item |
| `IF` | condition, then, else (or `NONE`) |
| `WHILE`, `SWITCH` | expression, body |
| `DO` | body, condition (source order) |
| `FOR` | init (`DECL`, expression or `NONE`), condition or `NONE`, step or `NONE`, body |
| `CASE` | value, statement |
| `DEFAULT` | statement |
| `LABEL` | statement (the name is the token) |
| `GOTO`, `BREAK`, `CONTINUE`, `EMPTY` | none |
| `RETURN` | expression (or `NONE`) |
| `BINARY`, `ASSIGN`, `LOGICAL` | left, right (operator in `op`; `,` is a `BINARY`) |
| `UNARY`, `POSTFIX` | operand |
| `COND` | condition, then, else |
| `CAST` | `TYPE_NAME`, operand |
| `CALL` | callee, then the arguments |
| `INDEX` | base, index |
| `SLICE` | base, start or `NONE`, end or `NONE` |
| `MEMBER`, `ARROW` | base (the member name is the token) |
| `SIZEOF` | a `TYPE_NAME`, a `COMPOUND_LIT` or an expression |
| `ALIGNOF` | a `TYPE_NAME` |
| `COMPOUND_LIT` | `TYPE_NAME`, `INIT_LIST` |
| `NAME`, `TYPENAME`, `INT`, `FLOAT`, `CHAR`, `STRING`, `BOOL`, `NULL` | none |

Parentheses leave no node: `(a + b) * c` is a `BINARY(*)` whose left child is the `BINARY(+)`.

**The type spine.** A declarator's children are its derivations read from the name outwards, so
"a is an array of pointers to ..." gives `ARRAY`, `PTR`, ...:

| Declaration | Spine |
|---|---|
| `int *a[3]` | `ARRAY`, `PTR` (an array of pointers) |
| `int (*fp)(int)` | `PTR`, `FUNCTION` (a pointer to a function) |
| `int *(*t[4])(void)` | `ARRAY`, `PTR`, `FUNCTION`, `PTR` |
| `char *const *p` | `PTR`, `PTR const` (a pointer to a const pointer) |

Semantic analysis builds the type by wrapping the base type from the last child back to the
first. `(void)` as the whole parameter list gives a `FUNCTION` with no children.

**Example:** `x = a[i] + f(2, s.len);` parses to:

```
ASSIGN(=)
├── NAME x
└── BINARY(+)
    ├── INDEX
    │   ├── NAME a
    │   └── NAME i
    └── CALL
        ├── NAME f
        ├── INT 2
        └── MEMBER len
            └── NAME s
```

**Printing:** `czc --dump-ast` prints this tree, with the position of each node (the file
only where it differs from the parent's, as in `cpp` output). The parser tests compare such dumps
with expected text.

### 8.1 Implementation (milestone 2)

The parser is `src/cz/parse.c`. `czc --dump-ast FILE` prints the tree and `czc --check FILE` only
reports errors; `-I DIR` adds a directory for `import`.

**How it works:**
- **Names of types:** the grammar's "decide" points need to know which identifiers are type
  names. The parser keeps a scope stack of all declared names (a hash table with a list of
  entries per scope). A name declared in an inner scope hides an outer type name, so
  `typedef int32 T; { T T; T = 1; }` works. Parameters are in scope in the function body.
- **`import` is resolved while parsing,** because the typedefs of an imported file are needed to
  parse what follows it. The file is looked for next to the importing file (as the lexer's
  file name from the line markers says), then in each `-I` directory. A file is read once; a
  second import gives `NONE`.
- **Binary operators** use precedence climbing, one loop for the ten levels of the grammar. All
  are left-associative. `&&` and `||` are `LOGICAL` nodes.
- **Unknown type names:** an identifier that is not a type name but is followed by another
  identifier (`foo x;`) is reported as "unknown type name 'foo'", and parsing goes on as if it
  were a type.
- **Recovery:** after an error the parser skips to the next `;` at its own brace depth (or past
  the `}` that ends a function body), then goes on, so one mistake gives one message. At
  most 20 errors are reported.
- **Limits:** nesting (blocks, parentheses, `else if` chains, initializers) is limited to 1000
  levels, and an operator chain (`a + b + ...`) or a run of postfix operators to 4096, so that
  recursion over the tree cannot overflow the stack. Past a limit the parser reports an error.
- **Not parsed here:** `#pragma` inside a function is an error ("only allowed at file scope").
  A `[[attribute]]` is stored with its name and arguments; whether it is known is checked later.

**Tests:**
- **`tests/cz/parse/*.cz`:** each file's tree and messages must equal its `.out` file.
  They cover declarations (every kind of declarator), statements, expressions, imports, one
  file for each kind of syntax error, and `cpp` output with an include and macros.
- **Every grammar rule:** each parse function counts the grammar rule it applies.
  `tests/test_czparse.c` checks that the list of rules (`src/cz/rules.def`) is exactly that of
  part 2 of `08-language.ebnf`, in order, and that the corpus applies all of them (now 77 of
  77).
- **Limits and fuzzing:** the same test checks each limit at its edge, and parses corpus files
  with tokens deleted, duplicated, swapped or inserted (a hang counts as a failure). Under
  ASan and UBSan, 60,000 such inputs ran clean.
- **Speed:** a valid file of 177,000 lines parses in about 0.6 s, including lexing.

### 8.2 Semantic analysis (milestone 3)

`cz_check` (`src/cz/sema_*.c`, `types.c`) walks the tree that the parser returned and fills in the
fields `type`, `sym`, `flags`, `cv` and `aux` of each node. `czc --check` reports the errors and
warnings; `czc --dump-typed` prints the tree with its types; `czc --dump-types` prints the module's
interface: struct layouts, enums, functions and variables.

**How it works:**
- **Two passes:** the first pass declares everything at file scope, in order (imports included), and
  checks global initializers. The second checks the function bodies. So a function may call another
  that is defined later, as §5.2 promises.
- **Scopes:** one hash table for identifiers and one for tags (`struct`, `union`, `enum`) per
  block. A name in an inner scope hides an outer one, so `T T;` works. Parameters and the
  outermost block of a function share a scope, as in C.
- **Types:** `src/cz/types.h`. A type is a small struct, compared structurally; structs, unions
  and enums are compared by their tag. A qualified type is a copy. `isize` and `usize` are
  `int64` and `uint64`.
- **Errors do not cascade:** an expression that had an error gets the type `<error>`, and every
  rule accepts it without another message.

**Typed tree.** After a successful check:

| Node field | Meaning |
|---|---|
| `type` | the type of the expression, of a declarator, a `FUNC` or a `TYPE_NAME` |
| `flags & CZ_NF_CONST` | the value is known: `cv.i` (integers, `bool`, enums, pointers: 0 for `null`) or `cv.f` (floats). Integers are stored as 64 bits, sign-extended for signed types and zero-extended for unsigned ones |
| `flags & CZ_NF_LVALUE` | the expression names a place: a variable, `*p`, `a[i]`, `s.m` of an lvalue, `p->m`, a compound literal |
| `sym` | the `cz_sym` of a `NAME`; of an `INIT_DECL`, a `FUNC` or a parameter's declarator |
| `MEMBER`, `ARROW` | `aux`: the `cz_member`; `cv.u`: its byte offset from the start of the base (through anonymous members) |
| `INIT_LIST` | `aux`: the `cz_init`, a flat list of `ITEM`s (below) |

**Implicit conversions are nodes.** The checker wraps an operand in a `CONV` node whenever its type
has to change, so code generation never works out conversions again. A `CONV` has one child and the
type it converts to. They appear for:

| Where | Conversion |
|---|---|
| operands of `+ - * / % & \| ^ < > <= >= == !=` | the usual arithmetic conversions (§4.2) |
| unary `+ - ~` | the promotion; `!` and `&&`, `\|\|` leave the operand as it is |
| shifts | the left operand is promoted; the count is promoted separately |
| `p + i`, `p - i`, `p += i`, `a[i]` | the integer becomes `int64` |
| `s[i]` and slice bounds | the integer becomes `uint64` |
| assignment, initializers, arguments, `return` | the value converts to the target type |
| `switch` | the controlling expression is promoted; the `case` values are checked against that type |
| an array or function used as a value | a `CONV` to a pointer (this is the "decay") |
| `?:` | both branches convert to the common type |

`CAST` is itself the conversion: its operand is not wrapped. `sizeof` does not evaluate its
operand, and the operand's subtree is typed but must not be compiled. Constants fold at the
`CONV` as well, so `(uint8)300` and `uint8 x = 300` both end up with a constant value.

**Initializers.** `{ ... }` follows C: a missing part is zero, designators `[i]` and `.m` can be
chained (`.b.x = 1`), later items override earlier ones, and braces may be left out for nested
aggregates. After a nested designator the following items continue inside the innermost aggregate,
then in the ones around it, as in C. The checker flattens the list into `ITEM`s with a byte offset,
the type of the scalar (or string) set, and for a bit-field its bit offset and width. A `char` or
`uint8` array can be initialized by a string literal (an unsized one gets `len + 1`). A `string`
takes `"text"` or `{ ptr, len }`. At file scope and for `static` objects every item must be a
constant, or the address of a static object (plus a constant), a string literal or a function.

**Rules this milestone fixed** (the plan left them open):

| Topic | Rule |
|---|---|
| Result of comparisons, `!`, `&&`, `\|\|` | `bool` |
| `rune` | a signed 32-bit integer in arithmetic; `char`, `bool`, `int8`, `int16` and the unsigned 8 and 16 bit types promote to `int32` |
| Integer literals | decimal: `int32`, else `int64`, else `uint64` (with a warning); hexadecimal, octal and binary: `int32`, `uint32`, `int64`, `uint64`; with `u`: `uint32`, else `uint64` |
| Narrowing warnings | for assignment, initialization, arguments and `return`: a conversion to a narrower integer, `float64` to `float32`, or a float to an integer. A constant that fits does not warn; one that does not fit warns and says so (a negative constant to an unsigned type "changes its sign"). Compound assignments, `++` and `--` do not warn. A cast silences it |
| Pointers | `T *` converts to `const T *` and to and from `void *`, not the other way round without a cast; two different pointer types and an integer do not convert implicitly. Function pointers and data pointers never convert, even through `void *` |
| Casts | between numbers; between data pointers; between a data pointer and any integer; a function pointer only to a 64-bit integer; `0` to a function pointer; nothing to a struct, union, array or `string` except the same type |
| Enums | a distinct type that converts to and from every integer type. `int32`, or `int64` if a value needs it |
| Arrays | a size must be a positive constant integer; only the outermost size may be missing; as a parameter `T a[]` is `T *` |
| Functions | `f()` and `f(void)` both have no parameters; a parameter is adjusted like an array; a definition needs a name for every parameter |
| Constants | a `const` integer or float object with a constant initializer is a constant expression, also inside a function |
| Redeclaration | `extern` and prototypes may repeat if the types are the same; a definition and a tentative one may not; an unsized array completes with the later size |
| Divide by zero | a constant divisor of 0 is a warning ("it traps at run time"), not an error, and is not folded |
| Other warnings | shift counts out of range (they are masked); an index outside an array of known size; a slice whose start is after its end; a string literal with `\0` converted to `const char *`; an unknown attribute; control reaching the end of a non-void function (a call to a `[[noreturn]]` function ends control) |
| Attributes | `export`, `entry`, `pure`, `may_trap`, `noalloc`, `noreturn` only on functions (`export` not on a host import); `readonly` only on variables, which then need an initializer; `align(n)` takes a power of two up to 4096 and applies to the object, or, on a declaration without declarators, to the struct or union it defines; at most one `entry` |
| Pragmas | `#pragma cvm` takes `profile`, `memory`, `stack` or `flags`; other words are an error, other pragmas are passed on |
| Layout | C layout (§4.4). A bit-field goes into the next unit of its declared type if it would cross one; `:0` starts a new unit; an unnamed bit-field does not raise the alignment. Anonymous struct and union members are searched when a member is looked up |

**Tests:**
- **`tests/cz/sema/*.cz`:** a corpus whose `.types`, `.typed` and `.out` files hold the expected
  dumps and messages: types and layouts, expressions, initializers, statements, imports and
  attributes, `cpp` output, and one file for each kind of error (17 files).
- **Layouts against the host:** `tests/test_czsema.c` defines 22 structs and unions (bit-fields,
  anonymous members, nested arrays and others) once as C source, compiles them with the host
  compiler, and checks that the sizes, alignments and member offsets from `cz_layout` equal what
  the host made. The host is LP64, as Cz's types are.
- **Folding against the host:** the same test checks 1,645 constant expressions (every pair of
  integer types under 21 operators, unary operators and conversions, mixed integer and float
  arithmetic) against the values the host C compiler computes for the same text. Injected bugs in
  the layout and the shift fold were both caught.
- **Limits and fuzzing:** long operator chains, deep nesting and huge arrays give an error or work;
  corpus files with tokens deleted, duplicated, swapped or inserted ran 40,000 times through the
  parser and the checker under ASan and UBSan with no crash or hang.

### 8.3 Code generation (milestone 4; floats, strings and structs by value are in §8.4)

`czc -S [-o out.s] file.cz` (also `--emit-asm`) writes the module as `.s` text in 07 syntax. Then
`cvm-as` makes the `.cvm`, `cvm-verify` checks it, and `cvm-run`, `cvm2asm` and the JIT run it. The
generator is `src/cz/cg.c` (module, data, functions, statements) and `src/cz/cg_expr.c`
(expressions, registers); the interface is `cg.h`.

**What it covers:** integers of all widths, `bool`, `char`, `rune`, enums and pointers, including
function pointers; `if`, `while`, `do`, `for`, `switch`, `break`, `continue`, `goto`, `return`;
calls (direct, through a pointer, to host imports); globals, `static` objects and locals;
arrays, structs, unions and their initializers; struct assignment; string literals as
`const char *`. Not yet: tail calls, and frames above
32000 bytes. Each of these is reported as an error with a position
(`tests/cz/cgerr/err_unsupported.cz`).

**Values.** An integer in a register is always *normalized*: sign-extended to 64 bits if its type
is signed, zero-extended if not (pointers and `bool` too). Every operation that can leave that
form ends with `sext8`/`zext16`/... so compares, divisions and conversions use the 64-bit
instructions. A conversion that does not change the bits (`int32` to `int64`, `uint8` to
`int32`) emits nothing.

**Registers.** Temporaries use `t0`–`t2`, then `a5` down to `a0` (07 §8's allocation order).
Scalar locals and parameters whose address is never taken are counted, each use weighted by
`4^loop depth`; the busiest six get `s0`–`s5`. Everything else lives in the frame. When the
temporaries run out one is stored to a frame slot and loaded again when needed. An `s` register
read as a value is not copied: the temporary just refers to it, and becomes a real copy only if
the register is written first. `enter` lists exactly the `s` registers that were assigned.

**Frame.** `[sp, out_area)` holds the outgoing stack arguments (calls with more than six),
then come locals and spill slots, then the frame is rounded up to 16. The generator rejects a
frame above 32000 bytes so that every `sp` offset fits a 16-bit displacement.

**Calls.** Integer and pointer arguments go in `a0`–`a5`, the rest at `[sp + 8k]`; a callee reads
its stack parameters with `argp`. Host imports (`extern "module"`) become `.import` entries and
`hcall`; function pointers use `lfn` and `callr`. A function with `[[export]]` or `[[entry]]`
re-normalizes its narrow parameters, because the host may pass any 64-bit value; internal calls
rely on the caller having converted.

**Order of evaluation.** Left to right: operands of a binary operator, then the arguments of
a call (`f(x, g())` reads `x` before `g` runs), then the call. In an assignment the right side is
evaluated before the place on the left. C leaves all of this unspecified. The code that keeps the
order for arguments is "everything up to the last argument with a side effect goes to a frame
slot (unless it cannot change: a constant, an address, an unaliased local), the rest is computed
straight into its register".

**Arithmetic.** `+ - * << ~ -` on types narrower than 64 bits are followed by an extension. `/`
and `%` use `div`/`rem` (`divu`/`remu` for unsigned types) and trap with `DIV_ZERO`;
`INT_MIN / -1` wraps (the VM defines it, C does not). Shift counts are masked to the width of the
promoted left operand, as in `shl`. Constants that fit 16 bits use the immediate forms
(`addi`, `andi`, `shli`, `seqi`, ...), comparisons with small constants use `beqi`, `blti`, ...

**Control flow.** Loops are inverted (test at the bottom) and get a `poll` on the back edge, unless
the module has `#pragma cvm flags auto_poll`. `&&`, `||` and `!` in a condition become branches, not
values. A `switch` with at least four cases whose values span at most `3n + 8` (and under 4096)
becomes `jmpt`; any other becomes a chain of `beqi`/`beq`.

**Data.** Initialized objects go to `.data`, all-zero ones to `.bss`, each aligned to its type (or
`[[align]]`); a `const` object also gets `.sym name readonly`. An initializer that is an address
(`&x`, `&a[2]`, an array or function name, a string literal, any of those plus a constant)
becomes `.quad label + n` or `.fnref`. String literals are pooled, with a NUL after the
`len` bytes. `#pragma cvm profile|memory|stack|flags` become `.profile`, `.memory`, `.stack` and
`.flags`.

**Tests** (all in `make test`; the three execution tiers are the interpreter, `cvm2asm`'s
translation and the JIT):
- **`tests/cz/run/*.cz`:** arithmetic, control flow, calls and memory, 786 calls with expectations
  written as `//! call f(args) => result`. The expected values are *computed by the host C
  compiler* from the same source (`tests/cz/compat.h` maps `int32` etc.; `cgtest.sh --fill` writes
  them in, and every run checks them again), so they are not my guesses. Lines marked `//!v` are
  VM-only (traps, host imports, `INT_MIN / -1`). `czhost.cz` covers imports, exports, `[[entry]]`
  and pragmas.
- **Random programs:** `tests/gen_czprog.c` writes programs in the C-compatible subset with typed
  expressions, more locals than registers, globals, arrays, loops, `switch` and calls; the host
  compiler gives the results. Calls with side effects on globals only occur as whole statements,
  because C does not order them. 20 programs run in `make test`; 120 programs (10,024 calls) and 40
  deep-expression programs (2,444 calls) agreed in both profiles, in the JIT, and (a subset) in translated
  code. Two injected bugs (a dropped 16-bit extension, `<=` compiled as `<`) were caught at once.
- **`tests/cz/cgerr/`:** the messages for what is not supported yet and for undefined functions
  and variables, a frame that is too big, and `shapes.cz` with its expected assembly, so a change in
  the shape of the code shows up in review.
- **Sanitizers:** all test inputs (146 files) through an ASan/UBSan build of `czc`: clean. It found two
  real bugs: `qsort` on an empty array and signed overflow in constant arithmetic.

**Bugs the tests found while writing this** (kept as regressions): narrow parameters passed on the
stack were not normalized in exported functions; arguments with calls were evaluated before
arguments without; the displacement of an address whose offset did not fit 16 bits was dropped.

### 8.4 Floats, strings and structs by value (milestone 5)

**Floats.** `float32` and `float64` values live in `v8`–`v15` while an expression is evaluated; `v0`–`v7`
carry arguments and the result. The VM preserves no `v` register across a call, so every float temporary is
stored in the frame before a call and loaded again afterwards, and a float local or parameter always lives in
the frame (only integers get `s0`–`s5`). `+ - * /` and unary `-` map to `fadd`, `fsub`, `fmul`, `fdiv`
and `fneg` with the `.s` or `.d` suffix. Comparisons use `feq`, `flt` and `fle` into an integer register
(`>` and `>=` swap the operands, `!=` is `feq` followed by `seqi 0`), so every comparison with a NaN is false
except `!=`. A float used as a condition means `x != 0`. Integer to float uses `cvt.*.l` or `cvt.*.lu`
(by signedness), float to float `cvt.d.s` and `cvt.s.d`, float to integer is the saturating `cvts` form
(§4.2). Constants are loaded with `fli`, written as raw bits so that every value, NaN included, is exact. Static
data takes the bits directly. Compound assignment between an integer and a float (`i += 1.5`) converts to
the float type, operates, and converts back, as C does.

**Aggregates.** A `struct`, `union` or `string` is never held in a register. An expression of one of these
types is evaluated to *where its bytes are*: the object itself for a variable, member, element or
dereference, a 16-byte object in the data for a string literal, or a temporary in the frame for a call, a slice, a
`?:` or a compound literal. Copies of up to 32 bytes (a multiple of 8, or 1, 2, 4) are word loads and stores, larger
ones `mcopy`. A callee changes its own copy only: a big struct is copied by the caller before the call, and a
struct that fits two registers is stored into the callee's frame in the prologue. The parameter is then an
ordinary object whose address can be taken.

**Strings** are the 16-byte aggregate `{ ptr, len }`, so `s.len`, `s.ptr`, passing, returning, arrays of strings,
and strings inside structs need nothing special.
- `s[i]` loads `ptr` and `len`, then `chk i, len`, then the byte.
- `s[a:b]` makes a new `{ ptr + a, b - a }` in a frame temporary after `chk b, len + 1` and `chk a, b + 1`;
  the open forms leave out a check (`s[a:]` checks `a` against `len + 1`; `s[:b]` has `a = 0`). All the checks trap
  `BOUNDS`.
- `==` and `!=` call the library routine `cz__streq`, the order comparisons `cz__strcmp` (-1, 0 or 1,
  bytes as unsigned values; a prefix is smaller). The compiler appends each routine to a module that uses it.
  Both stop at the length, never at a NUL, so `"a\0b" != "a\0c"`. Both poll in their loops unless the module
  uses `auto_poll`.
- A static `string` can only be set from a literal (`.quad label` and the length).
- Host functions take `s.ptr` and `s.len` as two arguments (`"libc"."write"(fd, s.ptr, s.len)` in the hello-world test).

**Tests** (`make test`):
- **`tests/cz/run/czfloat.cz`**, 105 calls checked against the host compiler: arithmetic in both
  widths, all integer widths to and from floats, comparisons with NaN, conditions, `++`/`--`, compound
  assignment in both directions, `?:`, arrays, globals and struct members, calls with 10 float arguments
  (two on the stack), mixed integer and float argument lists, recursion, function pointers, loops,
  a 10-deep right-nested expression that has to spill, constants.
- **`tests/cz/run/czstruct.cz`**, 64 calls checked against the host compiler: 1, 8, 12, 16, 24 and
  32-byte structs, a union, a struct with an array, one with a float, as arguments and results, nested
  and in arrays, a callee that changes its copy, a parameter list that crosses the register limit with
  a pair, a big struct and floats in the middle, chained calls, struct assignment, `?:`, `,`, compound
  literals, a member of a returned struct, recursion, function pointers. The evaluation order of
  struct arguments is pinned by VM-only lines, because C does not define it.
- **`tests/cz/run/czstring.cz`**, 29 VM-only calls with hand-computed results: literals, `len`, `ptr`,
  indexing and its traps, every slice form and its traps, the six comparisons (prefixes, embedded NUL,
  bytes above 127), strings in arrays and structs and static data, four strings as arguments (the last
  on the stack), a string result from `?:`, a compound literal, assignment, a hash loop, a slice of a slice.
- **`tests/cz/hello/`**: hello world through `"libc"."write"`, an integer and a float printed by
  `"cvm"."print_i64"` and `"print_f64"`, in the interpreter (both profiles) and the JIT.
- **Random programs** now also use four `float64` and two `float32` locals (arithmetic, casts through
  `float32`, comparisons, `?:`, `++`, compound assignment). A float reaches the integer hash only through a
  clamping function, which keeps C's undefined out-of-range conversion out of the programs. 120 programs
  (10,102 calls) and 40 deep-expression programs (3,330 calls) agreed with the host compiler in both
  profiles; the JIT agreed on all of them and on the hand tests (11,268 calls). Two injected bugs (`<`
  compiled as `<=` on floats, `fneg` replaced by `fabs`) failed 30 and 396 checks.
- **Sanitizers:** all inputs through the ASan/UBSan build of `czc`: clean.

**Limits:** a struct with a float member passed in registers
(it goes by address; a register form would need a per-member classification), imports that need stack
arguments or a by-address result.

### 8.5 The standard library (milestone 6)

The library is ordinary Cz in `lib/`. A program uses it with `import "std.cz";` and `czc -I lib`. One
module holds everything, and the compiler **compiles only the functions that something refers to**
(from an exported or entry function, from the program's own file, or from a global initializer), so
`import "std.cz"` costs nothing for what is not used; a hello world that formats one number is 21 functions.
Nothing allocates: every function that produces text or objects works in memory the caller gives it.

Two compiler additions made it possible:
- **`[[builtin("name")]]`** on a function declaration without a body: calls become one VM instruction
  (`mcopy`, `mfill`, `fsqrt`). Taking such a function's address is an error.
- **Dead-function elimination** for functions and host imports that come from imported files, as above.

| File | Contents |
|---|---|
| `mem.cz` | `mem_copy` (memmove), `mem_fill` (the instructions), `mem_zero`, `mem_cmp`, `mem_eq`, `mem_find`, `mem_swap` |
| `math.cz` | `f64_sqrt` (instruction), `f64_abs/min/max`, `i64_abs/min/max/clamp`, `u64_min/max/gcd/pow/isqrt` |
| `str.cz` | `str_from_cstr`, `cstr_len`, `str_starts_with`, `str_ends_with`, `str_find`, `str_find_byte`, `str_trim`, `str_split_byte`, `str_copy`, `str_to_i64` (base 2–36, rejects overflow and junk), UTF-8: `utf8_decode`, `utf8_encode`, `utf8_count` |
| `sb.cz` | `struct Builder` over your buffer (`sb_init`, `sb_put`, `sb_putc`, `sb_fill`, `sb_put_rune`, `sb_put_u64`, `sb_put_i64`, `sb_put_f64`, `sb_str`, `sb_cstr`); a full buffer drops the rest and sets `overflow` |
| `fmt.cz` | `sb_format(&b, "x = {}, y = {.2}", (struct Arg[]){ arg_i(5), arg_f(2.5) }, 2)`: placeholders `{[<\|>][0][width][.digits][x\|X\|b\|o\|c]}`, `{{` and `}}`; `arg_i`, `arg_u`, `arg_f`, `arg_s`, `arg_c` |
| `io.cz` | `io_write`, `print`, `println`, `eprint`, `print_fmt` through `"libc"."write"` |
| `alloc.cz` | `struct Arena` bump allocator: `arena_init`, `arena_alloc` (aligned, null when full), `arena_alloc_zero`, `arena_dup`, `arena_mark/release/reset`, and `arena_init_heap` over pages from `"cvm"."memory_grow"` (sandbox profile) |
| `sort.cz` | `sort` (heapsort: no recursion, no extra memory, not stable) and `search` for any element size with a comparison function, `sort_i64`, `search_i64` |

**Behaviour that is decided here:**
- **Formatting:** `sb_format` takes an array of tagged `struct Arg` values; `sb_printf` and `printf` take the
  values as extra arguments (§8.7) and use it. The placeholder syntax is the same.
- **Floats:** `sb_put_f64` rounds to nearest with ties to even, exactly like `printf("%.Nf")` for up to 15 digits
  (it computes the product of the fraction and 10^N exactly with Dekker's two-product). From 1e15 up,
  and for nonzero values under 1e-4, it writes `d.ddde+X` with about 15 digits. `-0.0` prints its sign; NaN is
  `nan`, infinities `inf` and `-inf`.
- **UTF-8:** an invalid sequence (stray continuation byte, truncated or overlong sequence, surrogate, above
  U+10FFFF) decodes as U+FFFD and consumes one byte; `utf8_decode` returns -1 at the end.
- **Errors:** nothing traps except what the language does (a failing `chk`, division by zero). Parsing returns
  `false`, a full arena `null`, a full builder sets `overflow`.

**Tests** (`make test`):
- `tests/cz/run/czlib_mem.cz`, `czlib_str.cz`, `czlib_fmt.cz`: 28 self-checking calls (each returns the number
  of the first failed check, or 0) over every function: overlapping copies against a plain loop, signed
  and unsigned compares, sorting 0 to 1000 random elements, with equal keys, of bytes and of a 28-byte
  struct that contains a string, every `str_to_i64` border (`INT64_MIN`, `INT64_MAX`, one past each),
  every UTF-8 length and six kinds of invalid input, every formatting option, truncation.
- `tests/cz/libfmt.sh`: 400 random floats with 0 to 6 digits per seed, formatted by `sb_put_f64` and by the
  host's `printf`, compared byte for byte, in the interpreter and the JIT (5 seeds in `make test`, 40
  seeds = 16,000 values by hand). It found two real differences while the library was written (the sign of
  `-0.0`, and rounding of exact ties and near-ties), both fixed.
- `tests/cz/hello/libhello.cz` (formatting, printing, sorting strings by length, an arena, parsing) and
  `heap.cz` (an arena over `memory_grow` pages, sandbox profile only) compare the printed output in the
  interpreter (both profiles where the program allows) and the JIT.
- **Mutation check:** seven deliberate bugs in six library files (swapped compare result, surrogate
  check, rounding, heap sift direction, overflow check, alignment, zero padding) were each caught.
- The AOT and JIT passes of `make test` run the `czlib_*` files too; the ASan/UBSan build of `czc` is clean on
  `lib/` and the tests.

**Not in the library yet:** a general heap allocator (`malloc`/`free`; the arena covers the common cases), file
and time functions, hash tables and other containers beyond `vec` (§8.8) and `float` parsing.

---

### 8.6 Bit-fields, checked arithmetic and atomics (milestone 7)

**Bit-fields.** A bit-field lives in a storage unit of its declared type (1, 2, 4 or 8 bytes; the member's
offset is the unit's) at bit `bit_off` from the low end. Reading loads the unit, shifts the field to the top of
the register and back down: `sari` for a signed type, `shri` for an unsigned one or `bool`. Writing is a
read-modify-write of the whole unit: clear the field's bits, put the new value's low `width` bits in. The value
of an assignment, `++` and `--` is the value stored (cut to the field's width and sign), as in C. Compound
assignments, `++`/`--` and float conversions go through the same two places (`ld_place`, `st_place` in
`cg_expr.c`), so a bit-field works anywhere a member does: through pointers, in arrays and nested structs, in
unions, as a loop variable and as an argument. A bit-field has its declared type; the
usual conversions apply to it like to any other member of that type.
Static data (globals, `static` locals) is written byte-wise into the unit at compile time and must be a
constant. The address of a bit-field is an error (reported by the semantic analysis).

**Built-ins.** `[[builtin("name")]]` on a function declaration without a body turns a call into one VM
instruction. `lib/atomic.cz` declares them with readable names; `import "atomic.cz";` (with `-I lib`) is all
that is needed.

| Names | Instruction | Notes |
|---|---|---|
| `add_checked`, `sub_checked`, `mul_checked` | `addt`, `subt`, `mult` | 64-bit; trap `OVERFLOW` on signed overflow |
| `trap_overflow` | `addt` of two large values | always traps `OVERFLOW` |
| `atomic_load64/32`, `_acq` | `ald` | the address must be aligned to the size |
| `atomic_store64/32`, `_rel` | `ast` | |
| `atomic_swap`, `_add`, `_and`, `_or`, `_xor` (64 and 32) | `axchg`, `aadd`, `aand`, `aor`, `axor` | return the old value |
| `atomic_cas64/32(p, expected, desired)` | `acas` | returns the old value; it worked if that equals `expected` |
| `fence` | `fence.sc` | |
| `futex_wait(p, expected, ns)`, `futex_notify(p, n)` | `wait`, `notify` | results as in 03 §9 |

The suffix of the built-in's name gives the width and order (`ald.l.acq`), so a library can declare more variants
without changing the compiler. Checked arithmetic for narrower types is left to the caller: do it in `int64`
and compare.

**Checks:**
- **`tests/cz/run/czbits.cz`:** 119 calls against the host compiler (read, write, compound, `++`/`--`, value
  of assignments, packing in units, `:0` and unnamed fields, unions, nested and arrays, static data, bool
  and 64-bit fields, floats stored into fields, passing by value, loops). Both memory profiles, `cvm2asm` and the JIT.
- **Mutation check:** two deliberate bugs in the field mask and in signed extraction gave 186 and 190 failures.
- **`tests/cz/run/czatomic.cz`:** 32 hand-computed calls, including the traps.
- **`tests/test_czmt.c`:** four host threads on one instance (interpreter and JIT): 800000 atomic adds, a CAS
  spin lock around a non-atomic counter, and fetch-or/and/xor on disjoint bits. All counts are exact.
- **Errors:** `err_bitaddr.cz` (address of a bit-field, non-constant static initializer) and `err_unsupported.cz`.

**Limits:** only 32 and 64-bit atomics have declarations (the instructions also do 8 and 16); checked
arithmetic is 64-bit only; no `volatile` or `_Atomic` types.

### 8.7 Variadic functions (milestone 8)

**Design.** The VM ABI has no `va_list`, so the arguments of a variadic call are not walked in registers. The
caller packs them into an array in its frame and passes a pointer and a count. That is type-safe (each argument
carries its kind) and needs no ABI change: the collected arguments are one ordinary struct parameter, passed
in two integer registers like any 16-byte struct.

**Syntax.** `...` follows the last parameter and makes it the collecting one. The grammar of §7 has one new
production, `[ "..." ]` at the end of `parameter_list`.

```
struct VArgs { const struct VArg *items; int64 count; };         // lib/args.cz
int64 total(string label, struct VArgs xs...);                   // a function type: int64(string, struct VArgs...)
total("sum", 1, 2.5, "three", &x);
```

**The type of the collecting parameter** must be a struct of exactly two members: a pointer to a struct of 24
bytes, and an `int64`. The checker reports anything else. The element is fixed by the language:

| Offset | Field | |
|---|---|---|
| 0 | kind | 1 signed integer, 2 unsigned integer, 3 float, 4 string, 5 pointer |
| 8 | a | the integer (sign or zero extended to 64 bits), the bits of a `float64`, the string's pointer, or the address |
| 16 | b | the string's length, else 0 |

**At a call** the arguments before `...` are checked like any others, and each extra argument becomes one
element, in order (evaluation is left to right, as always): `bool`, `char`, `rune` and unsigned integers are kind
2, signed integers and enums kind 1, `float32` is widened to `float64` (kind 3), a `string` is kind 4, and
pointers, arrays, functions and `null` are kind 5. Structs and unions cannot be extra arguments (pass a pointer).
The checker puts the extras in one `VARARGS` node of the parameter's type; the code generator builds the array in a
frame temporary, so it lives until the call returns. **Forwarding:** if the only extra argument already has the type
of the collecting parameter, it is passed as it is (`sum(first + 1, xs)`); this cannot be mistaken for a struct
argument, because those are not allowed.

**The callee** sees an ordinary struct parameter: `xs.count`, `xs.items[i]`. `lib/args.cz` has `struct VArg`,
`struct VArgs`, the kind constants `VA_INT` … `VA_PTR` and the accessors `va_at` (null when out of range),
`va_int`, `va_uint`, `va_float`, `va_string` and `va_ptr`. Nothing is checked at run time beyond what the
callee does: it reads the kinds and decides. A variadic function can be exported; the host then sees
`(fixed..., items, count)`. Host imports keep fixed signatures. A function pointer type can be variadic, and
two function types are the same only if both are.

**The library.** `sb_printf(&b, "x = {}", x)` and `printf("{} {x}\n", a, b)` (in `io.cz`) take their values as
extra arguments and use `sb_format`, so the placeholder syntax of §8.5 is unchanged. At most 32 values are used.

**Also fixed:** `(*fp)(x)` (a call through a dereferenced function pointer) did not compile; the dereference
now yields the pointer.

**Checks:**
- **`tests/cz/run/czvarargs.cz`:** 21 hand-computed calls (zero to 20 extras, every integer width and sign, bool, char,
  rune, enums, float32 and float64, strings and slices, pointers and `null`, left-to-right order, nested
  variadic calls as extras, forwarding, a function pointer, recursion, a loop, and an exported variadic function
  called from the host). Both memory profiles, `cvm2asm` and the JIT. Each value was also worked out by hand,
  independently of the compiler.
- **Parser and checker corpora:** `parse/variadic.cz`, `parse/err_variadic.cz`, `sema/variadic.cz` and
  `sema/err_variadic.cz`; the AST dump shows `PARAM ...`.
- **Library:** `czlib_fmt.cz` checks `sb_printf` against `sb_format` with the same values.

**Limits:** no `va_list`-style walking and no way to pass the extras on *and* add more (`f(a, xs, b)` is an error:
only the lone-argument form forwards); extras are not type-checked against a format string; the collecting
parameter must name the 24-byte element (use `lib/args.cz`).

### 8.8 Generics (milestone 9)

**Design.** A generic function or struct is a template. Using it with concrete types makes an *instance*: a copy of
the declaration in which each type parameter is a typedef of the type given, checked and compiled like hand-written
code (monomorphization, as in C++ and Rust). There is no run-time cost and no change to the VM or the ABI. The
syntax avoids the `<` ambiguity of C++: type arguments use square brackets, which cannot be mistaken for an index
because no index expression starts with a type.

```
generic[T] T max(T a, T b) { return a > b ? a : b; }          // a generic function
generic[T, U] struct pair { T first; U second; };             // a generic struct (or union)
generic[T] struct node { T value; struct node[T] *next; };    // it may refer to itself

max(1, 2)               // the type is deduced: int32
max[int64](1, 2)        // or given
struct pair[int32, string] p;
typedef struct node[float64] fnode;
```

**Grammar.** `generic "[" names "]"` before an external declaration (`generic_declaration`), and `type_arguments`
(`"[" type_name { "," type_name } "]"`) after a struct or union tag or after an expression. `generic` is a new
keyword. A `generic` declaration must be a function definition, or a struct or union with a name and a body.

**Instances.** The name of an instance is `max<int32>` or `struct pair<int32, string>`, built from the spelling of
the type arguments, so the same types always give the same instance, whatever the order in which they are asked
for. A function instance is a function like any other (own statics, own address, can be called through a
pointer); its label in the assembly has the characters the assembler does not allow written as `$` and two hex
digits (`max$3cint32$3e`). A struct instance is made in two steps (an incomplete type first, then the members),
so a generic struct can contain a pointer to itself, also through another generic. Function instances are checked
after the function that asked for them; they may ask for more. A program can make at most 2000 instances, so a
generic that instantiates itself with ever larger types ends with an error.

**Deduction.** In a call by name, the type parameters are deduced from the arguments. A parameter written as `T`,
`T *`, `T **`, `const T *` or `T a[]` gives `T` the argument's type with the same number of pointer levels removed
(the *weak* rule: a literal `5` gives `int32`). A parameter written as an instance of a generic struct, such as
`struct vec[T] *v`, gives `T` the type argument of the argument's struct (the *strong* rule, which wins: in
`vec_push(&v, 5)` on a `vec[int64]`, `T` is `int64`). Two weak deductions that disagree are an error, as is a
parameter that cannot be deduced; write the type arguments in those cases. Anything else about a parameter (a
function pointer, `T` nested in another type) takes no part, and is checked against the instance afterwards.

**Checking.** The body of a template is not checked until it is instantiated: a mistake in it shows up with the
first use, reported at its place in the template and followed by "...while making 'f<int32>' here" at the use.
A template that is never used is never checked, but it is parsed. Type arguments cannot be `void` or a function type.
Two different types with the same spelling (two local structs of the same name) would share an instance.

**Library.** `lib/generic.cz`: `min`, `max`, `clamp` and `swap`. `lib/vec.cz`: `struct vec[T]`, a growable array
in an arena, with `vec_init`, `vec_reserve`, `vec_push`, `vec_pop` and `vec_at`. Both are imported by `std.cz`; a program
that defines its own `max` or `swap` should import the files it needs instead.

**Checks:**
- **`tests/cz/run/czgeneric.cz`:** 16 hand-computed calls (deduction and explicit instances, several
  type parameters, nested instances, self-referential and array-containing structs, a generic union, recursion,
  an instance asking for another, one static per instance, the library functions and `vec` of `int32` and `string`,
  and the strong rule). Both memory profiles, `cvm2asm` and the JIT. Each value was worked out by hand.
- **Corpora:** `parse/generic.cz`, `parse/err_generic.cz`, `sema/generic.cz` (with its typed and type dumps, which
  list the instances) and `sema/err_generic.cz`. The lexer and parser tests cover the new keyword and the two
  new grammar rules.
- **Mutation checks:** never reusing a struct instance gave 21 failures; dropping the strong rule gave 2.

**Limits:** no generic typedefs, enums or variables; no default or constrained type arguments (a type that does not
support `>` fails in the instance); no deduction through function pointers or nested types; `[[attributes]]` on a
generic function are rejected; the type arguments of two instances must differ in spelling to be told apart.

### 8.9 Vector types (milestone 10)

**Design.** The VM has sixteen 128-bit vector registers (03 §11), shared with the float registers. Cz exposes them as
eleven **predeclared type names**, not keywords, so there is no new syntax: they begin declarations, casts and compound
literals like any typedef name. (`vec128` used to be a reserved word; it is now one of these names.)

| Type | Lanes | Type | Lanes |
|---|---|---|---|
| `int8x16`, `uint8x16` | 16 of 8 bits | `int64x2`, `uint64x2` | 2 of 64 bits |
| `int16x8`, `uint16x8` | 8 of 16 bits | `float32x4` | 4 of `float32` |
| `int32x4`, `uint32x4` | 4 of 32 bits | `float64x2` | 2 of `float64` |
| `vec128` | no lanes: 128 bits | | |

A vector is 16 bytes with 16-byte alignment. It can be a local, a global, a struct member, an array element, a
parameter, a result and the target of a pointer. In a call it travels in a `v` register like a float (the first eight),
then in a 16-byte, 16-aligned stack slot (01 §6.1). A struct with a vector member is passed by address, like a struct
with a float. Vectors cannot cross the host boundary (imports, exports and entry points): the host interface has no
128-bit values, and `czc` says so. They cannot be variadic arguments either.

**Initializers.** A vector is initialized like an array of its lane type: `float32x4 a = { 1, 2, 3, 4 };`. Missing
lanes are zero, extra ones are an error, and `(int32x4){ a, b }` is a compound literal. A vector can also be copied from
another vector of the same type.

**Operators.** They act on every lane, as in GCC's vector extensions:

| Operators | On | Notes |
|---|---|---|
| `+ - ` and unary `-` | all lane types | integer lanes wrap |
| `*` | 16, 32-bit integer lanes and floats | the VM has no multiply for 8 and 64-bit integer lanes |
| `/` | floats | there is no vector integer division and no `%` |
| `& \| ^ ~` | integer lanes and `vec128` | on a float vector, cast to an integer vector first |
| `<< >>` | 16, 32, 64-bit integer lanes | by a **constant** count below the lane width; `>>` is arithmetic for signed lanes |
| `== != < <= > >=` | all lane types | the result is a signed integer vector of the same lane width: all ones where true, 0 where false |

Both operands must have the same type. A single number is allowed instead of one operand and fills every lane
(`a * 2`, `1 - v`); it is converted to the lane type first. `v op= x` works too. `?:` takes two vectors of one type (the
condition stays a scalar); for a per-lane choice use `vselect`. There is no `!`, `++`, `--` or truth value of a vector.
Comparisons with NaN follow C: `<`, `<=`, `>`, `>=` and `==` are false, `!=` is true.

**Lanes.** `v[i]` reads or writes one lane. A constant `i` is checked by the compiler; any other index is checked at run
time like a string index: outside `0 .. lanes - 1` the program traps `BOUNDS`. A vector lane is memory, so `&v[i]` works,
and a vector that is not a variable is first stored in the frame.

**Casts.** `(T)v` between two vector types reinterprets the 128 bits (no conversion of values; use `vtofloat` and
`vtoint`). `(T)x` from a number converts it to the lane type and fills every lane. A vector cannot be cast to a number,
a pointer or a struct. `vec128` converts implicitly to and from every vector type (assignment, arguments, results); it has
only `& | ^ ~`.

**Vector functions.** These are known to the compiler and need no declaration (a function of your own with the same name
wins). Each is one VM instruction or a few.

| Function | Result | Notes |
|---|---|---|
| `vmin(a, b)`, `vmax(a, b)` | lane-wise | not for 64-bit integer lanes; unsigned lanes compare unsigned |
| `vabs(a)` | lane-wise | float or signed lanes |
| `vsqrt(a)`, `vfma(a, b, c)` | lane-wise | floats; `vfma` is `a * b + c` fused |
| `vselect(m, a, b)` | lane-wise | `a` where the mask `m` has ones, else `b`: `(m & a) \| (~m & b)`; `m` is any vector, `a` and `b` have one type |
| `vsum(a)`, `vhmin(a)`, `vhmax(a)` | one lane type value | reductions. Integer sums wrap at the lane width; float sums add in pairs, `(l0 + l1) + (l2 + l3)`; `vhmax` is not available for unsigned lanes, `vhmin` not for 64-bit unsigned |
| `vmask(m)` | `uint32` | bit `i` is the top bit of lane `i`; any vector |
| `vshuffle(a, idx)` | `a`'s type | byte shuffle: byte `i` of the result is byte `idx[i]` of `a`, or 0 if `idx[i] >= 16` |
| `vzip_lo(a, b)`, `vzip_hi(a, b)` | `a`'s type | interleave the low or high halves: `a0 b0 a1 b1` |
| `vunzip_even(a, b)`, `vunzip_odd(a, b)` | `a`'s type | the even or odd lanes of `a`, then of `b` |
| `vtofloat(a)`, `vtoint(a)` | `float32x4` or `float64x2`; `int32x4` or `int64x2` | lane-wise conversion of `int32x4`/`int64x2`; float to integer truncates and saturates, NaN is 0 (as the scalar conversion, §4.2) |

**Code.** A vector value lives in a `v8`..`v15` register or, when the registers run out or a call comes, in a 16-byte
frame slot (`vst`/`vld`; unaligned accesses are allowed). Splatting a number is a `vsplat`; a float goes through the
frame first. A comparison is a `vcmpeq` or `vcmplt`/`vcmpltu` (a greater-than swaps the operands; `<=` is `<` or `==`; `!=`
is `==` inverted).

**Checks.**
- **`tests/cz/run/czvec.cz`:** 292 calls on all eleven vector types, checked against the host compiler (GCC vector
  extensions, `tests/cz/compat.h`): every operator on every lane type, compound assignment, lanes with constant and
  variable index, casts and `vec128`, parameters and results (ten vector arguments, so two go on the stack), structs
  with vector members, function pointers, recursion, globals, arrays and pointers of vectors, `?:`, compound literals
  NaN comparisons and more live vectors than registers. Both memory profiles, `cvm2asm` and the JIT.
- **`tests/cz/run/czvec2.cz`:** 64 calls with hand-computed results: the vector functions, a number cast to a vector,
  `vec128`, and the `BOUNDS` trap on reads, writes, rvalues and negative indexes.
- **Corpora:** `parse/vector.cz`, `sema/vector.cz` (with typed and type dumps), `sema/err_vector.cz`,
  `err_vector2.cz`, `err_vector3.cz` and `cgerr/err_vecabi.cz`.

**Limits:** only the 128-bit width; no multiply for 8 and 64-bit integer lanes, no integer division, shift counts are
constants; a comparison gives a mask, not a `bool`; no vector literals in static initializers except braced lane lists;
no vectors across the host boundary or in variadic calls.

## 9. Mapping to CVM-64

**The module:**
- **One module per run:** one compiler run produces one CVM module (`.s` in 07 syntax, then
  `cvm-as`).
- **Functions:** each function becomes a `.func`.
- **Global and static variables** go into `.data`, `.bss` or read-only data (for `const`). Each
  is reached with `lga`. Initializers that contain addresses become `.quad`/`.fnref` relocations.
- **Exports and the entry point:** `[[export]]` makes an export, and `[[entry]]` marks the
  start function.
- **Host imports:** `extern "module"` functions become `.import` entries, and calls to them
  become `hcall`. `[[pure]]`, `[[may_trap]]` and `[[noalloc]]` set the import flags.

**Calls:**
- **Arguments and results** follow the VM ABI (01 §6): integers and pointers in `a0`–`a5`,
  floats in `v0`–`v7`, the rest on the stack (read with `argp`).
- **Structs** of up to 16 bytes that hold only integers and pointers use one or two integer
  registers, like `string`; if both do not fit in what is left of `a0`–`a5`, the whole value goes
  on the stack. Larger structs, and any struct with a float member, go by the address of a copy that the
  caller makes (one integer argument).
- **Struct results** of up to 16 bytes without floats come back in `a0` and `a1`. Other results use a
  hidden pointer from the caller, passed in `a0` (the other integer arguments move up by one) and
  returned in `a0`.
- **Tail calls:** a `return f(...);` whose arguments fit in registers becomes `tcall` (not done yet: milestone 4 emits `call` + `ret`).

**Statements:**
- `switch` over dense `case` values becomes `jmpt`; sparse ones become compare chains or a
  binary search.
- Loops can get `poll` instructions on their back edges, or the module can use the `auto_poll`
  flag.

**Locals:** locals whose address is not taken live in registers. The others live in the frame
(`enter`), and variable-sized arrays use the alloca stack.

---

## 10. Compiler architecture and milestones

```
source ──► lexer ──► parser ──► AST ──► semantic analysis ──► typed AST ──► code generator ──► .s ──► cvm-as ──► .cvm
            (regex)   (recursive    (scopes, types,                 (tree walk, simple
                       descent)      constants, layout)              register allocation)
```

**Code generation, version 1:**
- **Method:** a tree walk that evaluates expressions into temporary registers.
- **Register use:**
  - `t0`–`t2` and argument registers for short-lived values;
  - `s0`–`s4` for the locals used most;
  - `s5` last, because it is the "cold" register (01 §2.1).
- **Spilling:** when registers run out, values go to frame slots.
- **Later:** an SSA-based register allocator, only once it is needed.

**Milestones** (each with its own tests):

| # | Step | Done when |
|---|---|---|
| 1 | Lexer: regex token classes, UTF-8 checks, line markers, literal decoding | token dumps for the test corpus match; errors have correct positions. **Done** (§6.1) |
| 2 | Parser: the whole grammar of §7, AST, `--dump-ast` | every grammar rule has a test; real `cpp` output parses. **Done** (§8.1) |
| 3 | Semantic analysis: scopes, types, conversions, constant folding, layout | type errors are reported; `sizeof` and offsets match §4. **Done** (§8.2) |
| 4 | Code generation for integers, pointers, control flow, calls | output passes `cvm-verify`; test programs give the same results under the interpreter, `cvm2asm` and the JIT. **Done** (§8.3) |
| 5 | Floats, structs by value, strings, imports and exports, pragmas | hello world through a host import; string tests. **Done** (§8.4) |
| 6 | Small standard library in Cz: memory, string building, formatting | used by the tests. **Done** (§8.5) |
| 7 | Bit-fields, checked arithmetic, atomics as built-ins | bit-fields agree with the host compiler; the built-ins give the expected results, also on four threads. **Done** (§8.6) |
| 8 | Variadic functions | calls with any mix of numbers, strings and pointers give the expected values in the interpreter, `cvm2asm` and the JIT. **Done** (§8.7) |
| 9 | Generics | generic functions and structs give the expected results in the interpreter, `cvm2asm` and the JIT; `vec` in the library. **Done** (§8.8) |
| 10 | Vector types | vector programs give the same results as the host compiler (GCC vector extensions) in the interpreter, `cvm2asm` and the JIT; the vector functions give the hand-computed results. **Done** (§8.9) |

All ten milestones are done. What may come after version 1 (a 256-bit vector width, tail calls, bigger frames, a
format checker for `sb_printf`) gets its own design note before work starts.

`czc` would go in `tools/czc.c`, with the compiler in `src/cz/`. The tests would go in
`tests/cz/`: source files with expected output, run by `make test` like the other suites.

---

## 11. Decisions

Agreed on 2026-12-11:

| Question | Decision |
|---|---|
| Name | Cz (`.cz`, `czc`) |
| Size of `int` | 32 bits, for compatibility with C |
| Narrowing conversions | Implicit, with a warning |
| String bounds checks | Always on. The VM got a dedicated trap, `BOUNDS` (code 11), raised by the new instruction `chk rA, rB` (opcode `0xEC`): trap unless `rA < rB`, unsigned |
| String contents | Binary-safe: the length is stored, so any byte, NUL included, may occur |
| Arrays | As in C for now |
| Variadic functions | A trailing `T xs...` parameter; the caller packs the extra arguments (§8.7) |
| Generics | `generic[T] ...`; one instance per type list, made by cloning the declaration (§8.8) |
| Vector types | Predeclared type names with lane-wise operators, and vector functions that need no declaration (§8.9) |
