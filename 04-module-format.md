# 04 — Module Format (`.cvm`)

A CVM-64 module is a single file containing code, data, and metadata. Its design goals:

- **mmap and go:** the code section can be interpreted in place, without copying or parsing.
  All structures are naturally aligned and little-endian.
- **One-pass verification:** the verifier walks every function once, plus a small dataflow pass
  for frame state.
- **Independent functions:** every function can be verified, interpreted, JIT-compiled, or
  AOT-compiled on its own, which enables lazy and parallel compilation.

---

## 1. File layout

```
┌──────────────────────────────┐ 0
│ Header (64 bytes)            │
├──────────────────────────────┤ 64
│ Section table (n × 24 bytes) │
├──────────────────────────────┤  (each section aligned to 16 bytes)
│ STRS   string pool           │
│ FUNC   function table        │
│ CODE   instruction words     │
│ DATA   initialized data      │
│ SYMS   data symbols          │
│ IMPT   imports               │
│ EXPT   exports               │
│ RELO   data relocations      │
│ DBUG   debug info (optional) │
│ ...    custom sections       │
└──────────────────────────────┘
```

## 2. Header

| Offset | Size | Field | Notes |
|--------|------|-------|-------|
| 0 | 4 | `magic` | `7F 43 56 4D` (`"\x7FCVM"`) |
| 4 | 2 | `version_major` | 0 for drafts; loaders reject unknown major versions |
| 6 | 2 | `version_minor` | |
| 8 | 1 | `profile` | 0 = native, 1 = sandbox |
| 9 | 1 | `reserved` | 0 |
| 10 | 2 | `section_count` | |
| 12 | 4 | `flags` | see below |
| 16 | 8 | `extensions` | bitmask of required ISA extensions (§2.2) |
| 24 | 4 | `entry_func` | function index of the start function, or `0xFFFFFFFF` |
| 28 | 4 | `min_stack` | requested VM data stack size in KiB (0 = default) |
| 32 | 4 | `min_alloca` | requested alloca stack size in KiB (0 = default) |
| 36 | 4 | `mem_initial` | sandbox: initially committed memory in 64 KiB pages |
| 40 | 4 | `mem_max` | sandbox: maximum memory in 64 KiB pages (≤ 65536) |
| 44 | 4 | `name` | string-pool offset of the module name |
| 48 | 16 | `uuid` | build ID, for caching translated code |

### 2.1 Header flags

| Bit | Name | Meaning |
|-----|------|---------|
| 0 | `DETERMINISTIC` | remove the unspecified-value cases ([01 §9](01-architecture.md)) |
| 1 | `IMPRECISE_TRAPS` | stores may be reordered across potential traps within a basic block |
| 2 | `AUTO_POLL` | requests that the translator insert polls (the embedder may also force this) |
| 3 | `NO_THREADS` | the module never shares memory between threads, so atomics may lower to plain accesses |

### 2.2 Extensions

| Bit | Extension |
|-----|-----------|
| 0 | `XOP.EH`: exception unwinding |
| 1 | `XOP.V256`: 256-bit vectors |
| 2–63 | reserved |

## 3. Section table entry (24 bytes)

| Offset | Size | Field |
|--------|------|-------|
| 0 | 4 | `id`: four ASCII characters, e.g. `"CODE"` |
| 4 | 4 | `flags`: bit 0 = *optional* (loaders may skip unknown optional sections) |
| 8 | 8 | `offset`: file offset, multiple of 16 |
| 16 | 8 | `size` in bytes |

An unknown section without the *optional* bit is a load error. Each standard section appears at
most once.

---

## 4. Standard sections

### 4.1 `STRS`: string pool

UTF-8 strings, each terminated by a zero byte. Other sections refer to strings by byte offset.
Offset 0 is the empty string.

### 4.2 `FUNC`: function table

An array of 24-byte entries. A function's **index** is its position in this array.

| Offset | Size | Field | Notes |
|--------|------|-------|-------|
| 0 | 4 | `code_offset` | word offset into `CODE` |
| 4 | 4 | `code_words` | length in words (≤ 4 M) |
| 8 | 1 | `n_iparams` | integer parameters (0–6 in registers; more means stack arguments) |
| 9 | 1 | `n_vparams` | FP/vector parameters |
| 10 | 1 | `n_iresults` | 0–2 |
| 11 | 1 | `n_vresults` | 0–2 |
| 12 | 2 | `flags` | see below |
| 14 | 2 | `stack_arg_bytes` | size of the incoming stack-argument area |
| 16 | 4 | `name` | string-pool offset (may be 0) |
| 20 | 4 | `hotness` | optional profile hint (0 = unknown); helps tiering decide what to compile ahead of time |

Function flags:

| Bit | Name | Meaning |
|-----|------|---------|
| 0 | `EXPORTED` | (redundant with `EXPT`; for quick checks) |
| 1 | `ADDRESS_TAKEN` | appears in an `LFN` or a function relocation. Functions without this flag can only be called directly, which allows custom calling conventions after inlining analysis |
| 2 | `NORETURN` | never returns (helps the optimizer and debuggers) |
| 3 | `COLD` | rarely executed; place it away from hot code |
| 4 | `INLINE_HINT` | the producer suggests inlining |

Parameter and result counts are **descriptive, not enforced**. Registers are untyped, so a
mismatch produces wrong values, never unsafety ([01 §6](01-architecture.md)).

### 4.3 `CODE`: instructions

A flat array of 32-bit words. Functions occupy the ranges `[code_offset, code_offset + code_words)`
given in `FUNC`. The ranges must not overlap. Gaps are allowed (for alignment padding) and must
contain `NOP`.

### 4.4 `DATA`: initialized data

| Offset | Size | Field |
|--------|------|-------|
| 0 | 8 | `init_size`: bytes of initialized data that follow the header |
| 8 | 8 | `total_size`: `init_size` plus zero-initialized (BSS) bytes |
| 16 | 4 | `align`: required alignment of the data segment (power of two, ≥ 16) |
| 20 | 4 | `reserved` |
| 24 | … | `init_size` bytes |

At instantiation the loader places the segment:

- **Sandbox:** at region offset `align_up(65536, align)`. The first 64 KiB are left unmapped so
  that null-pointer dereferences trap.
- **Native:** anywhere in host memory (usually `mmap`).

### 4.5 `SYMS`: data symbols

An array of 16-byte entries. `LGA rA, i` refers to entry `i`.

| Offset | Size | Field |
|--------|------|-------|
| 0 | 8 | `offset` within the data segment |
| 8 | 4 | `name` (string-pool offset, may be 0) |
| 12 | 4 | `flags`: bit 0 = exported, bit 1 = read-only (the loader may `mprotect` it), bit 2 = thread-local (reserved) |

### 4.6 `IMPT`: imports

An array of 16-byte entries. `HCALL i` calls import `i`.

| Offset | Size | Field |
|--------|------|-------|
| 0 | 4 | `module`: string-pool offset (e.g. `"env"`, `"libc"`) |
| 4 | 4 | `name`: string-pool offset (e.g. `"write"`) |
| 8 | 1 | `n_iparams` |
| 9 | 1 | `n_vparams` |
| 10 | 1 | `n_iresults` |
| 11 | 1 | `n_vresults` |
| 12 | 4 | `flags`: bit 0 = `MAY_TRAP`, bit 1 = `PURE` (no side effects; may be CSE'd), bit 2 = `NOALLOC` |

Unlike VM functions, imports **are** checked against the signature the embedder provides when
it links them. Host code is typed even though VM registers are not.

### 4.7 `EXPT`: exports

An array of 12-byte entries.

| Offset | Size | Field |
|--------|------|-------|
| 0 | 4 | `name` |
| 4 | 4 | `kind`: 0 = function, 1 = data symbol |
| 8 | 4 | `index` |

### 4.8 `RELO`: data relocations

The data segment may contain addresses of data or functions (for example vtables and
function-pointer tables). Their values depend on the profile and the load address, so they are
listed here and patched at instantiation:

| Offset | Size | Field |
|--------|------|-------|
| 0 | 8 | `site`: offset within the data segment of a 64-bit slot |
| 8 | 4 | `kind`: 0 = data address, 1 = function reference |
| 12 | 4 | `target`: data symbol index (kind 0) or function index (kind 1) |

The patched slot value is `symbol_address + addend`, where the addend is the slot's original
contents. For function references it is the same value `LFN` would produce (sandbox: function
index + 1). The loader patches
each slot once. In the sandbox, relocated data slots hold 32-bit offsets zero-extended into
64 bits.

### 4.9 `DBUG`: debug information (optional)

A line table that maps code word offsets to `(file, line, column)` triples, using a compact
delta encoding similar to DWARF's line program. It also lists register names per function range
(for example "`s0` is variable `i` in words 12–40"). The format will be specified separately.
The translator carries this through to native DWARF, so native debuggers can step through
AOT-compiled CVM code.

---

## 5. Loading pipeline

```
 open/mmap ─► header & section checks ─► verify all (or lazily, per function) ─► instantiate
                                                    │                                │
                                                    ▼                                ▼
                                         per-function facts:            memory/data/relocs,
                                         frame-state map, leaf?,        link imports, build
                                         uses ALLOCA?, max call         function table (all
                                         args, block boundaries         entries → "compile me"
                                                                         stub, or the interpreter)
```

### 5.1 Verification algorithm (per function)

One linear pass plus one worklist pass:

1. **Decode pass:** walk the words with `cvm_insn_words()`. Mark each instruction start in a
   bitmap. Check opcodes, reserved fields, register restrictions (`sp` not a destination), and
   index bounds. Record branch targets (including `JMPT` entries).
2. **Target check:** every recorded target must be marked as an instruction start in the bitmap.
3. **Frame-state pass:** a worklist over basic blocks, where the state is
   `{not entered, entered}`. `ENTER` in the *entered* state is an error, and so is a merge of
   different states. Check the frame-state-dependent rules (`CALL` only when entered, `s` writes
   only when entered and in the mask, `sp` accesses within `[0, frame)`).
4. **Termination:** the last instruction of the function, and every instruction before a gap,
   must be a terminator.

Module-level checks: function ranges lie inside `CODE` and do not overlap; code words that
belong to no function are `NOP` (alignment padding); relocation slots do not overlap.

The whole check is O(n) in code size. Each instruction is decoded once, in step 1, into a
16-byte summary, and steps 2–4 work on those summaries only. Validity of a word is a mask test
against a precomputed per-op "used bits" mask plus a few lane-dependent range checks. The
reference implementation (`src/verify.c`) verifies about **90 MB/s of code (45 ns per
instruction) on a 2011 desktop CPU** (Core i5-2500K), measured with `cvm-verify --time`. That is
far faster than any translation tier, so lazy verification is optional, not a necessity.

### 5.2 Facts that the verifier passes to translators

The verifier collects the following essentially for free and passes it on, so translators do
not need to recompute it:

- basic-block boundaries (from the branch-target bitmap),
- frame state per block, frame size, and save mask,
- `is_leaf` (no calls), `uses_alloca`, `max_outgoing_stack_args`,
- which registers are ever read and written (lets a template JIT skip loads and stores of unused
  VM registers in an interpreter↔JIT transition). This includes the implicit uses of the
  calling convention: calls read `a0`–`a5`/`v0`–`v7` and clobber `a0`–`a5`, `t0`–`t2` and all
  vector registers; `RET` reads `a0`, `a1`, `v0`, `v1`.

In the reference implementation these are `cvm_facts` (`include/cvm/verify.h`), with a
per-word flag array (instruction start, block start, branch target, reachable, entered).
`cvm-verify --facts` prints them.

---

## 6. Caching translated code

Translated native code can be cached on disk, keyed by
`(module uuid, profile, flags, host CPU feature set, translator version)`. AOT output
([06-implementation-guide.md §6](06-implementation-guide.md)) is a cache entry produced ahead of time.
