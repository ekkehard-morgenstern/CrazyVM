# 06 — Implementation Guide

This document is a guide, not a specification. Implementations may do anything that preserves
the semantics in documents 01–04. The techniques below are the ones the ISA was designed for.

```
                    ┌──────────────┐
  .cvm ─► loader ─► │   verifier   │──► facts (blocks, frames, leafness, ...)
                    └──────┬───────┘
          ┌────────────────┼─────────────────┬───────────────────────┐
          ▼                ▼                 ▼                       ▼
   Tier 0: in-place   Tier 1: predecoded   Tier 2: template JIT   Tier 3: optimizing JIT
   interpreter        interpreter          (1:1 register map)     (SSA, regalloc)
   (debug, cold)      (warm)               (hot)                  (very hot)
                                                                     │
                      AOT (cvm2asm / cvm2obj) ◄── same backend ──────┘
```

---

## 1. Runtime structures

```c
typedef struct cvm_thread {
    uint64_t  r[16];          /* interpreter register file (r[15] = sp)          */
    __m128i   v[16];          /* vector registers                                 */
    uint8_t  *alloca_ptr;     /* alloca stack pointer                             */
    uint8_t  *alloca_limit;
    uint64_t  saved_host_sp;  /* for abortive trap exit                           */
    uint32_t  trap_code;
    uint32_t  trap_user;
    struct cvm_instance *inst;
    /* control stack for interpreted frames: return pc + saved s-regs           */
    struct cvm_frame *cframes, *cframes_end, *cframe_top;
} cvm_thread;
```

The interpreter keeps **all** VM state in `cvm_thread`. Translated code keeps it in host
registers and only writes it back at transitions (calls into the interpreter, traps at `POLL`
safepoints, OSR).

---

## 2. Tier 0: interpreting in place

The module's `CODE` section is `mmap`ed read-only, and the interpreter runs it directly.

### 2.1 Dispatch with guaranteed tail calls (portable C)

```c
#define HANDLER(name) \
    static uint64_t name(cvm_thread *t, const uint32_t *pc, uint64_t *r, uint32_t w)
#define NEXT() do { uint32_t nw = *++pc; \
    __attribute__((musttail)) return dispatch[nw & 0xFF](t, pc, r, nw); } while (0)

HANDLER(op_add) {
    r[(w >> 8) & 15] = r[(w >> 12) & 15] + r[(w >> 16) & 15];
    NEXT();
}

HANDLER(op_addi) {
    r[(w >> 8) & 15] = r[(w >> 12) & 15] + (uint64_t)((int32_t)w >> 16);
    NEXT();
}

HANDLER(op_blt) {
    if ((int64_t)r[(w >> 8) & 15] < (int64_t)r[(w >> 12) & 15]) {
        pc += (int32_t)w >> 16;              /* offset relative to this instruction */
        uint32_t nw = *pc;
        __attribute__((musttail)) return dispatch[nw & 0xFF](t, pc, r, nw);
    }
    NEXT();
}
```

With the four hot values (`t`, `pc`, `r`, `w`) passed as arguments, Clang and GCC keep them in
argument registers across all handlers. Each handler ends in its own indirect jump, which
replicates dispatch and gives the branch predictor per-handler history. That matters for
`ADD`/`BLT`/`LD64` chains in loops.

Writes to `sp`: the verifier guarantees that ordinary handlers never see `A = 15` as a
destination, so they need no special case.

### 2.2 What makes CVM-64 cheap to interpret

| Property | Saved work per instruction |
|----------|----------------------------|
| Opcode in the low byte | no shift before dispatch |
| Immediate at the top | one `sar` instead of `shl` + `sar` or mask + sign-extend |
| Fixed register-field positions | shared extraction code, values computed in parallel |
| Conditions in the opcode | no condition decode in branch handlers |
| No flags | no flag computation on arithmetic |
| Register machine | about 30–40% fewer dispatches than stack bytecode |

Measured speed of the reference tier-0 interpreter (`src/interp.c`, Core i5-2500K, best of 6,
`tests/bench/bench.s` against the same algorithms in C at `-O2`):

| Benchmark | Tail-call threading (clang) | `switch` (gcc 12) |
|-----------|-----------------------------|-------------------|
| `fib(32)`, call-heavy | ~18× slower than native | ~26× |
| ALU loop (`mul`/`xor`/`add`/`addi`/`blt`) | ~16× | ~18× |
| byte sieve to 10⁷, memory-bound | ~6× | ~10× |

About 6–8 host cycles per VM instruction in tight loops. Decoding in place costs the field
extraction on every instruction, which is why tier 1 (predecoded, §3) exists. The "3–6×" range of
a good register interpreter is the target for tier 1 with superinstructions, not for tier 0.

### 2.3 The reference interpreter

`src/interp.c` implements §2.1 literally. The handler bodies live once in `src/interp_ops.h` and
are compiled either as tail-calling functions (`__attribute__((musttail))`, clang; each handler
ends in its own indirect jump) or into a `switch` loop (compilers without `musttail`, or
`-DCVM_INTERP_SWITCH`). Rare paths stay out of the hot handlers: a trap is a plain `return`
(traps are abortive, so the whole chain unwinds to `cvm_invoke`), and the auto-poll check on
backward branches tail-calls a separate cold handler. That way no branch handler needs a stack
frame.

It runs the **deterministic** variant of every unspecified result (01 §9): scalar FP results zero
the upper vector bits, arithmetic NaN results are the canonical quiet NaN (`0x7FF8…`/`0x7FC0…`),
and float→int conversions saturate. Any other tier can therefore be checked against it
bit for bit when `DETERMINISTIC` is set. Calls use the control-stack scheme of §3.4.

---

## 3. Tier 1: predecoded interpreter

When a function becomes warm, it is converted into an internal **wide format**. This costs a
little memory and removes decode work entirely.

### 3.1 Wide instruction (16 bytes)

```c
typedef struct {
    void     *handler;      /* direct threading: address of the handler code      */
    uint8_t   a, b, c, d;   /* register byte offsets (index × 8), pre-scaled      */
    int32_t   imm;          /* immediate, already sign-extended                   */
} cvm_winsn;                /* literals (LI64, FLI.D, VLI) go in an extra slot    */
```

- **Direct threading:** dispatch is `jmp qword ptr [pc]` on x86, with no table lookup.
- **Pre-scaled register offsets:** the register file is accessed with `[r + a]`.
- **Branch offsets** are rewritten to point directly at wide instructions.
- **Sub-ops are resolved:** `EXT` with sub-op `sext32` becomes its own handler, and `CVT`
  becomes 36 handlers. The secondary decode disappears.

### 3.2 Specialization

Handlers can be specialized on operands at predecode time, using the private opcode row `0xF`:

- `ADDI` with `imm = 1` → `INC`.
- `LD64` with base `sp` → a handler that uses a cached frame pointer.
- Branches with a backward target → a version that counts iterations for tier-up.

### 3.3 Superinstructions

Common pairs and triples are fused into a single handler. Candidates found by profiling
compiler output:

| Sequence | Superinstruction |
|----------|------------------|
| `addi rX, rX, 1` ; `blt rX, rY, L` | `INC_BLT` (the loop latch) |
| `ld64 rX, [rB+d]` ; `add rY, rY, rX` | `LD_ADD` |
| `ldx64 rX, [rB+rC<<3]` ; `bz rX, L` | `LDX_BZ` |
| `slt rX, rA, rB` ; `bnz rX, L` | (the producer should have emitted `blt`; fused anyway) |
| `mov a0, sN` ; `call f` | `MOV_CALL` |

A superinstruction may only cover a sequence that has no branch *target* inside it. The verifier's
block-boundary bitmap tells the predecoder this directly.

### 3.4 Calls in the interpreter

The VM ABI makes interpreted calls cheap. There is **one** register file per thread, and
arguments are already in `r0`–`r5`, so no copying is needed:

```
CALL f:    push {return pc} on the thread's control stack ;  pc = entry(f)
ENTER:     push the masked s-registers onto the control stack ; sp -= frame ; (alloca mark)
RET:       pop the s-registers ; sp += frame ; pc = pop return pc
```

This is like register windows without the windows. A call costs about the same as a branch plus
two or three stores.

---

## 4. Tier 2: template JIT

A single forward pass emits, for each VM instruction, the fixed host sequence from
[05-native-mapping.md](05-native-mapping.md), using the fixed register map. Branch targets come
from the verifier's bitmap, and forward branches are patched at the end of the function (or
emitted with known offsets after a size pre-pass).

### 4.1 Why it is fast

- VM registers **are** host registers, so there are no loads and stores to a register file.
- Fused compare-and-branch → `cmp` + `jcc`, which macro-fuse into a single micro-op.
- `ENTER`/`RET` → the best native prologue and epilogue.
- `CALL` → a native `call`, so the return stack buffer works.

Expected speed: roughly **1.2–2×** slower than `-O2` native code, depending on how well the
producer allocated registers. That is good, because the producer is usually an optimizing
compiler itself.

### 4.2 Peephole improvements that stay template-simple

Even a template JIT can apply cheap local improvements over a window of 2–3 instructions:

- `slt t0, a, b ; bnz t0, L` with `t0` dead afterward → `cmp a, b ; jl L`. Liveness comes from a
  tiny backward scan within the block.
- `li t0, imm ; add a0, a0, t0` → `add rdi, imm32`.
- `mov a0, a1 ; addi a0, a0, 8` → `lea rdi, [rsi+8]`.
- On x86, `sub A,B,C` with `A ∉ {B, C}` → `mov A,B ; sub A,C`. The `mov` is eliminated at rename
  on modern cores, so the cost is nearly zero.

### 4.3 Function linking

- Every function has a **function-table slot**, which initially points to a stub
  `cvm_lazy_compile(fidx)`.
- **Direct `CALL`** first compiles as `call [rip + slot_f]`. When the target is compiled, the
  call site is patched to a direct `call rel32`. Calls are then direct, and the branch predictor
  handles them as ordinary calls.
- **`TCALL`** is patched the same way, as a `jmp`.

### 4.4 The reference template JIT (x86-64)

The reference JIT (`src/jit.c`) has no templates of its own: it uses the `cvm2asm` templates
(§6.1). There is one set of templates for both tiers, so an improvement to a template speeds up
both, and a bug in one shows up in both.

**How the templates emit:** a template does not write text. It emits structured instructions
through a small layer in `src/x64.c`:
- a mnemonic id from `src/x64_mnem.def` and up to three operands: register, xmm, immediate,
  memory (base, index, scale, displacement, segment, 32-bit addressing, rip- or TLS-relative)
  or label;
- labels are numbered per kind (VM instruction, function, trap stub, poll stub, constant, jump
  table), not named;
- out-of-line stubs and constants go to their own streams.

That layer has two back ends:
- **text**, for `cvm2asm`: it prints GNU `as` Intel syntax;
- **direct**, for the JIT: it calls the encoder, `src/x64asm.c`, at once, with labels as
  numbered symbols. No text is formatted or parsed.

The encoder keeps runs of bytes with a list of rel32 fields to patch, relaxable jumps and
alignment. A label is a position in a run. Layout starts all jumps short and grows the ones that
do not reach, re-placing only from the first jump that grew, until nothing changes, as GNU `as`
does.

**Why it can be trusted:** the encoder makes the same encoding choices as GNU `as` 2.40: short
immediates, the accumulator forms, jump relaxation, NOP fill. It also has a parser for the text
the templates print, used only as a test oracle. `tests/test_x64asm.c` checks three ways, for the
conformance files and random programs, in both profiles, with and without auto-poll:
- the direct encoding equals the encoding of the printed text, byte for byte;
- that equals what GNU `as` makes of the same text (about 0.9 MB per `make test`, 3.9 MB in a
  longer run), with no differences;
- the only bytes not compared with `as` are those it leaves to the linker: TLS offsets, calls
  into the runtime, and references from code to `.rodata`.

The rewrite from text to direct emission was checked against a snapshot: 44 translations made
by the old text templates and the new ones, assembled by `as`, have identical `.text` and
`.rodata`.

**How it runs** (with `cvm_config.aot = CVM_AOT_JIT`, `cvm-run --jit`, or `cvm-test -t jit`):
- **When:** the whole module is compiled when the instance is created. All call targets are
  static, so calls are direct `call rel32` from the start. Lazy compilation (§4.3) is not needed
  for that, and is left for when compile time matters.
- **Where:** the code is placed within ±2 GiB of the runtime, because templates reach the poll
  flag and the service stubs rip-relative. TLS is reached through its offset from the thread
  pointer, like the local-exec TLS of a linked image.
- **W^X:** the code is written into read+write memory, then mapped read+execute. It is never
  writable and executable at once.
- **Binding:** the result is an ordinary `cvm_aot_image` (entry points, sandbox fault map), so
  entry, service calls, traps, `MEM_FAULT` and polling are exactly those of linked code.
  `CVM_AOT_JIT` prefers a matching linked image when there is one.
- **Default:** `CVM_AOT_AUTO`, the default, still interprets when no image is linked in. The
  JIT is opt-in while it is new.

**Speed** (Sandy Bridge, `bench.s`): the same machine code as `cvm2asm`, so the same speed:
- `fib(35)`: 0.053 s, against 0.68 s interpreted;
- `sieve(10⁷)`: 0.069 s, against 0.32 s interpreted.

**Compile speed** (Sandy Bridge, a 136 K-word module of random functions): 21 ms native, 23 ms
sandbox, about 6.5 M words/s or 250 ns per instruction, including a second verification pass
(~5 ms) that recovers the verifier's facts. The first version printed and parsed text and took
124/152 ms. What is left is spread over template selection and encoding with no single hot spot.
The next steps, if instantiation must be faster still, are to keep the verifier's facts from
loading and to compile lazily per function (§4.3).

---

## 5. Tier 3: optimizing JIT

### 5.1 Building SSA

The VM's 16+16 registers are treated as variables. A standard SSA construction (for example
Braun et al., "Simple and Efficient Construction of SSA Form") works directly on CVM-64 blocks.
Several properties make the IR easy to build:

| Guarantee | Consequence for the optimizer |
|-----------|-------------------------------|
| No flags | compares are ordinary value-producing ops |
| `sp` constant within a function | every `[sp + d]` access is a known **stack slot**, which can be promoted with scalar replacement or mem2reg |
| Callee-saved mask declared | `s` registers not in the mask are known untouched |
| Code addresses opaque | the CFG is complete; no indirect jump can land in the middle of a block |
| Abortive traps + store precision | loads can be hoisted and speculated freely; only stores are ordered relative to traps |
| Untyped registers | no type-check insertion; values are just bits |
| `ADDRESS_TAKEN` flag | functions without it can use custom calling conventions after interprocedural analysis |

### 5.2 Recommended passes (in order)

1. SSA construction + stack-slot promotion (`[sp+d]` → SSA values when not address-escaped;
   escape = `sp` copied into a GPR or used with an index).
2. Constant propagation, global value numbering, dead-code elimination.
3. Inlining (using `INLINE_HINT`, size, and profile counts from tiers 1 and 2).
4. Loop-invariant code motion, induction-variable simplification, strength reduction. There
   are no bounds checks to remove, which is the point of the sandbox design.
5. Division by constant → multiply-high + shift (`MULH` patterns).
6. Instruction selection with addressing-mode folding (`LEAX` and SIB patterns).
7. Linear-scan or graph-coloring register allocation, ignoring the template mapping, but
   **keeping VM-ABI registers at call boundaries**, so that tiers can call each other freely.
8. Block layout using `COLD` flags and profile counts.

### 5.3 Vectorization

The producer is expected to vectorize, since the ISA provides 128-bit SIMD. The JIT may
**widen** 128-bit loops to 256 or 512 bits when the host supports it, the loop is recognizable
(a pure `VLD`/`V*`/`VST` loop with a scalar remainder), and no cross-lane operations are present.
This is optional and opportunistic.

---

## 6. Ahead-of-time translation

Because every control-flow target is static ([README §3](README.md)), whole-module translation is
**complete**. No interpreter or JIT is needed at runtime.

### 6.1 `cvm2asm`: translating to assembly text

The simplest AOT translator reuses the tier-2 templates but emits **assembly text** instead of
bytes. The reference version (`tools/cvm2asm.c`, `src/x64.c`) emits GNU `as` Intel syntax for
x86-64 System V, at the x86-64-v2 level (SSE4.2 and POPCNT; no AVX or BMI is needed):

```
cvm2asm --profile native prog.cvm -o prog.native.s     # or prog.s: it is assembled first
cvm2asm --profile sandbox prog.cvm -o prog.sandbox.s   # --auto-poll, --stats as needed
cc -c prog.native.s prog.sandbox.s
cc main.c prog.native.o prog.sandbox.o libcvm.a -lm -pthread -o main
```

**Linking model.** The program is still loaded and instantiated as usual: the runtime keeps
owning data, imports, threads and traps. The object only contributes code. Each object holds an
image descriptor (`include/cvm/aot.h`) that an `.init_array` entry registers at start-up. When
an instance is created, the runtime computes the module's identity, looks for an image, and binds
it:

- **Identity:** a 128-bit hash of the serialized module (UUID zeroed), plus the profile, the
  function count and the auto-poll flag. A module that changed by one byte gets no image.
- **Choice:** `cvm_config.aot` picks the tier. `CVM_AOT_AUTO` (the default) uses an image if one
  is linked in. `CVM_AOT_OFF` interprets. `CVM_AOT_REQUIRE` fails with `CVM_ERR_UNSUPPORTED`
  when no image matches.
- **Linking:** the object must be linked into the executable, not a shared library. That allows
  local-exec TLS, so a template reaches the per-thread block in one `fs:` operand.

**Per-thread block** (`src/aot_abi.h`, TLS). It holds:
- the stack limit;
- the symbol table: `LGA` is `mov r, fs:[SYMS]; mov r, [r + 8·s]`, because data addresses are
  only known once an instance exists, and one image serves every instance;
- the alloca base;
- the host stack pointer;
- in the sandbox, VM `s5`, which has no host register left.

**What becomes what:**

- Each VM function gets a local symbol `cvm_<name>_<index>`. Each instruction gets a label
  `.Lw<offset>`, so branches, `JMPT` tables (`.long target - table` in `.rodata`) and the
  sandbox's fault map are plain label arithmetic.
- `ENTER`/`RET`/`CALL` are the native `push`/`sub rsp`/`call`/`ret` frames from
  [05 §2](05-native-mapping.md). The stack limit check compares against `fs:[STKLO]`.
- Traps (`DIV_ZERO`, `OVERFLOW`, `STACK_OVERFLOW`, ...) are out-of-line stubs after each function.
- `HCALL`, `POLL` (when an interrupt is pending) and traps go through one **service stub**. It
  stores every VM register into the `cvm_thread`, switches to the host stack and calls into the
  runtime. The runtime then sees exactly the state the interpreter would have.
- **Instructions without a template are stepped:** the service stub runs the interpreter on that
  one instruction and returns to the next. Stepping is the fallback that makes the translator
  complete from the first day. Templates are then an optimization per opcode, and
  `cvm2asm --stats` shows what is left.
  - Stepped today: `ALLOCA`, `MCOPY`/`MFILL`, `WAIT`/`NOTIFY`, `ACAS` and the atomic bitwise
    ops, `FMIN`/`FMAX`/`FMADD`/`FSGNJ`, `brev`, the unsigned-64 and saturating conversions,
    and the less common vector ops (`vsel`, `vreduce`, `vzip`, `vperm`, `vfma`, `vcvt`, ...).
  - With the `DETERMINISTIC` flag, FP and vector arithmetic are stepped too, which makes them
    bit-identical to the interpreter.
- **Faults:** in the sandbox, a fault inside translated code finds its VM pc through a sorted
  `(code offset, VM offset)` table in the image. It is reported as `MEM_FAULT` at the right
  instruction, just like the interpreter.

**Sandbox specifics** ([05 §2.2](05-native-mapping.md)):
- VM memory operands are `gs:[addr32]`. The region base is in GS, set with `arch_prctl` on every
  entry, since this target cannot assume `FSGSBASE`.
- VM `sp` lives in `r15` as a 32-bit offset. The host return addresses are on a separate control
  stack that VM code cannot address.
- `CALLR` loads the target from a read-only table just below the region base:
  `gs:[a·8 − VTB]`. It holds code addresses for valid function references and a `BAD_FNREF`
  stub everywhere else, so one load and one compare replace the bounds check.

**Native specifics:**
- A function reference is its code address.
- `CALLR` checks only for null. A non-null reference that did not come from `LFN` is undefined
  behaviour in the native profile ([01 §4.2](01-architecture.md)), as in C.

**Not done yet** (from the original sketch):
- exported C-callable wrappers;
- `.loc` debug lines from `DBUG`;
- direct `call write@PLT` for libc imports, which today go through the service stub.

**Testing.** `make test-aot` (part of `make test` on x86-64 Linux) runs two things:
- **Conformance:** every conformance file is translated in both profiles, all images are linked
  into one `cvm-test` binary, and the suite runs with `-t aot` (translated code required).
- **Differential fuzzing:** `tests/fuzz_aot.c` generates random programs and runs each in both
  tiers. It compares every byte of the resulting state and every trap location. Details in §9.

**Speed** (Sandy Bridge i5-2500K, `tests/bench/bench.s`):

| benchmark | interpreter | translated | gcc -O2 C |
|-----------|-------------|------------|-----------|
| `fib(35)`, native / sandbox | 0.63 s / 0.72 s | 0.050 s / 0.051 s | 0.031 s |
| `sieve(10⁷)`, native / sandbox | 0.31 s / 0.34 s | 0.070 s / 0.068 s | n/a |

This is the "easily converted to actual assembly language" path: ~1 k lines of templates
(`src/x64.c`) plus ~0.5 k lines of runtime glue.

### 6.2 `cvm2obj`: optimized AOT

This runs the tier-3 pipeline on the whole module and emits ELF, Mach-O, or COFF objects
directly. Whole-module knowledge allows interprocedural register allocation for
non-`ADDRESS_TAKEN` functions.

### 6.3 Mixing AOT and JIT

AOT output is a cache entry ([04 §6](04-module-format.md)). A runtime can load precompiled
native code for most functions and still JIT any function whose cached code is missing or was
built for a different CPU feature set.

---

## 7. Per-thread and per-instance state

| Data | Scope | Access from translated code |
|------|-------|-----------------------------|
| Function table, its size | instance | sandbox: `gs:[-…]` / `[x26 - …]`; native: not needed (fnrefs are pointers) |
| Poll flag / poll page | instance | RIP-relative global, or `x27` |
| Alloca pointer and limit | thread | host TLS (`fs:` / `tpidr_el0` → `x28`) |
| `s5` (x86 sandbox only) | thread | `fs:[CVM_TLS_S5]` |
| Saved host `sp` (for trap exit) | thread | TLS, written by the entry trampoline |
| Stack guard ranges | thread | used only by the signal handler |

### 7.1 Entry trampoline (host → VM)

1. Save host callee-saved registers (and on Windows `xmm6`–`xmm15`, on AArch64 `d8`–`d15`).
2. Store the host `sp` in the thread block (for trap exit).
3. Sandbox: set the GS base, or load `x26`/`s7`. Set the VM data `sp` from the thread's data
   stack.
4. Move host arguments into VM argument registers (a no-op on System V and AAPCS64 for ≤ 6 ints).
5. `call` the VM function.
6. Move the VM result into the host return register (`mov rax, rdi` on x86-64).
7. Restore and return.

### 7.2 Trap exit

The signal handler, or an explicit trap stub, writes `trap_code`, sets the host PC to
`cvm_trap_exit`, and returns from the signal. `cvm_trap_exit` loads the saved host `sp`, pops
the callee-saved registers the trampoline saved, and returns an error to the embedder. This is
equivalent to a `longjmp` that costs nothing until a trap actually happens.

### 7.3 The embedding API

`include/cvm/cvm.h` is the interface for applications. Its objects follow the loading pipeline
of [04 §5](04-module-format.md):

| Object | Made by | Notes |
|--------|---------|-------|
| `cvm_program` | `cvm_load`, `cvm_load_file`, `cvm_load_module` | parsed **and verified**; immutable and reference-counted, so any number of instances can share it |
| `cvm_linker` | `cvm_linker_define`, `cvm_linker_define_stdlib` | host functions by `"module"."name"`, each with a signature such as `"iii:i"` that must match the import's declared counts |
| `cvm_instance` | `cvm_instantiate` | data segment, resolved imports, poll state. It keeps its program alive and copies what it needs from the linker |
| `cvm_thread` | `cvm_thread_new` | registers, data stack, alloca stack, control stack. One per host thread |

`cvm_call(thread, func, args, nargs, results, nresults, &err)` passes typed values
(`CVM_I64`, `CVM_F64`, `CVM_F32`, `CVM_V128`) by the VM ABI. It places arguments beyond `a5`/`v7`
on the stack, as 01 §6.1 lays out. It checks the counts against the function table
(the registers themselves are untyped) and reports a trap as `CVM_TRAPPED`, with code, function
and offset (`"trap DIV_ZERO in main +0005"`). Every fallible call returns a `cvm_status` and fills
an optional `cvm_error`. `cvm_host_ptr` translates VM addresses for host functions. In the native
profile it is the identity. In the sandbox profile it checks that the whole range is committed
memory, so host code written against it works in both profiles. `cvm_memory_size`,
`cvm_memory_grow` and `cvm_heap_base` manage sandbox memory.

### 7.4 The sandbox in the reference runtime

`src/sandbox.c` implements 01 §4.3/§4.4 for the interpreter:

- **Region:** one `PROT_NONE`, `MAP_NORESERVE` reservation of 2 GiB guard + 4 GiB + 2 GiB guard,
  with the 4 GiB part aligned to 4 GiB (12 GiB are reserved, then both ends are trimmed).
  Committing is `mprotect`. Releasing a thread's stacks maps fresh `PROT_NONE` pages over
  them, which returns the memory to the OS. The 64 KiB below `base` stay reserved for the VTB
  that translated code will use.
- **Addressing:** the handlers are compiled twice from the same source (`src/interp_dispatch.h`).
  The sandbox copy computes `base + (uint32_t)ea`, with `base` passed in a register alongside
  `pc`. The native copy is unchanged, so neither profile pays for the other.
- **`MEM_FAULT`:** a process-wide `SIGSEGV`/`SIGBUS` handler (`SA_NODEFER | SA_ONSTACK`) checks
  whether the fault address lies in the reservation of the instance that this thread is
  running. If it does, it `siglongjmp`s to that call's recovery point. Before each memory access
  the sandbox handlers store `pc` in the thread (one store, off the critical path), so the trap
  names the exact instruction. A fault in host code that touches the region during `HCALL` is
  reported at the `HCALL`. All other faults go to the previously installed handler, or get the
  default action.
- **Checks instead of faults:** `WAIT` checks its word with `cvm_host_ptr` first, because it
  reads the word while holding a lock. `MCOPY`/`MFILL` reject ranges that wrap.
- **Cost:** in tier 0 the sandbox is within measurement noise of native (the benchmarks in §2.2
  vary by ±20% run to run on the test machine).
- **ThreadSanitizer** cannot recover from repeated faults via `siglongjmp`, so `test_sandbox`
  skips itself under it. The other suites run under TSan with `cvm-test -p native`.

---

## 8. Tiering and on-stack replacement

- **Counters:** tier-1 handlers for backward branches and `ENTER` increment a per-function
  counter. Tier-2 code counts with an `inc [rip+ctr]` at loop headers that a later pass removes.
- **Tier-up at call boundaries:** the function-table slot is updated, and new calls go to the
  new code.
- **OSR at `POLL`:** the VM register state at a `POLL` is architectural, and the frame state is
  static. That makes OSR unusually simple:
  1. The optimizing compiler emits an OSR entry at each `POLL` it wants to support. The entry
     expects the 16+16 VM registers in the **template mapping**, plus the current frame contents
     at `[sp, sp+F)`.
  2. Interpreter → JIT: copy `r[]`/`v[]` into host registers and jump to the OSR entry. The
     frame memory is already where `sp` points. (In tier 1, frames live on the VM data stack in
     the same layout, which is a deliberate choice.)
  3. JIT → interpreter (deoptimization) is the reverse, and is only needed if the optimizer
     speculated. A non-speculating optimizer never deoptimizes.

The interpreter's control stack (return PCs and saved `s` registers) differs from the native
stack. Mixing frames therefore needs adapter frames at tier boundaries, the same as in other
mixed-mode VMs. Calls between tiers always go through the function table, so the adapters only
exist at the tier-0/1 ↔ tier-2/3 boundary.

---

## 9. Testing strategy

- **Differential testing:** every tier must produce the same results (registers and memory) as
  the tier-0 reference interpreter at function returns and traps. With the `DETERMINISTIC` flag,
  results must be bit-identical.
- **Instruction fuzzing:** generate random verified functions (the verifier is the generator's
  oracle) and compare all tiers. `tests/fuzz_aot.c` does this for `cvm2asm`:
  - Each random function loads random and edge values into every register, then runs random
    instructions with random operand choices, so every operand aliasing case turns up.
  - Its whole state is stored into memory at the end. Both tiers must agree on every byte and
    on any trap.
  - Values the ISA leaves unspecified are kept out of the comparison: NaN payloads and signs,
    upper vector bits after scalar ops, addresses, and out-of-range `cvt` results.
  - Bugs planted in the templates for testing (wrong `x / −1`, `x % −1`, operand order in
    shifts) are found within a few seeds.
  - A seed's program depends on the compiler that built the generator, because argument
    evaluation order differs between compilers. The failing `.s` file is kept in `build/aot/`.
- **Sandbox escape tests:** random address arithmetic must never touch memory outside the region.
  Run under a host-side `mprotect` canary layout. `tests/test_sandbox.c` does this with 200 000
  random loads, stores, vector, block and atomic accesses aimed at every boundary. Each one must
  either succeed inside committed memory (as `cvm_host_ptr` sees it) or trap `MEM_FAULT`, and
  host canary buffers must stay intact. `cvm-test` runs every conformance file in both profiles.
- **Encoding round trip:** assembler → disassembler → assembler must reproduce identical bytes.
- **Conformance files:** `cvm-test` runs assembly files that state their own expectations in
  `;!` comments, so every tier can be checked against the same files:

  ```
  ;! call fib(20) => 6765
  ;! call vec10(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.5, 10.25) => 55.75   ; 2 on the stack
  ;! call t_div(1, 0) => trap DIV_ZERO
  ;! call greet() => 3 stdout "hi\n"
  ;! error "unresolved import \"nope\".\"missing\""
  ```

  The suite is in `tests/conf/`; `tests/asm/examples.s` and `tests/bench/bench.s` carry
  expectations too. The full grammar is at the top of `tools/cvm-test.c`.

---

## 10. Suggested implementation roadmap

| Step | Deliverable | Size estimate |
|------|-------------|---------------|
| 1 | Header with opcode tables generated from a single `opcodes.def` (X-macro: mnemonic, opcode, format, length, flags) | small |
| 2 | Assembler + disassembler (driven by the same tables): **done**, `src/asm.c`, `src/disasm.c`, `src/insn.c` | ~1.5 k LOC (actual: ~2.5 k) |
| 3 | Verifier: **done**, `src/verify.c` (+ fast word check `cvm_insn_check` and per-op descriptors `cvm_op_desc` in the library) | ~1 k LOC (actual: ~0.5 k) |
| 4 | Tier-0 interpreter (C, `musttail`), native profile: **done**, `src/interp.c`, `src/interp_ops.h`, `src/runtime.c`, `cvm-run` | ~2 k LOC (actual: ~1.5 k) |
| 5 | Embedding API (`cvm_load`, `cvm_instantiate`, `cvm_call`) + test runner: **done**, `include/cvm/cvm.h`, `src/embed.c`, `cvm-test` + `tests/conf/` | ~1 k LOC (actual: ~1.3 k) |
| 6 | Sandbox profile: region reservation, GS/base setup, signal handling: **done** for the interpreter, `src/sandbox.c` (GS setup belongs to the translators, steps 7–8) | ~1 k LOC (actual: ~0.4 k + tests) |
| 7 | `cvm2asm` for x86-64 (template-driven text output): **done**, `src/x64.c`, `src/aot.c`, `src/aot_x86_64.S`, `tools/cvm2asm.c`; unsupported opcodes are stepped by the interpreter (§6.1) | ~2 k LOC (actual: ~1.6 k + ~0.5 k tests) |
| 8 | Template JIT for x86-64 (the same templates, emitting bytes): **done**, `src/jit.c` + the encoder `src/x64asm.c` (byte-identical to GNU as; templates emit into it directly, no text), §4.4 | ~3 k LOC (actual: ~1.6 k + ~0.2 k tests) |
| 9 | AArch64 templates (`cvm2asm` + JIT) | ~3 k LOC |
| 10 | Predecoded tier-1 interpreter with superinstructions | ~2 k LOC |
| 11 | Optimizing tier (or: an LLVM-based `cvm2obj` as a shortcut) | large |

A single **`opcodes.def`** table should drive the assembler, disassembler, verifier, interpreter
dispatch table, and translator templates. The ISA is regular enough to make this practical:

This table exists: [`include/cvm/opcodes.def`](include/cvm/opcodes.def). Each entry carries
an **operand template** that the assembler, disassembler, and verifier all interpret the same
way (grammar in `include/cvm/opcodes.h`):

```c
/*     ID     mnemonic op    fmt words operands              flags */
CVM_OP(ADD,   "add",   0x10, R,  1, "rA!, rB, rC",          0)
CVM_OP(BLT,   "blt",   0x52, I,  1, "rA, rB, @16",          CVM_F_BRANCH | CVM_F_COND)
CVM_OP(LDX64, "ldx64", 0x6E, X,  1, "rA!, [rB+rC<<s+s10]",  CVM_F_LOAD | CVM_F_MAYTRAP)
CVM_OP(LI64,  "li64",  0x3F, IL, 3, "rA!, lit64",           CVM_F_LITERAL)
CVM_OP(JMPT,  "jmpt",  0x09, I,  0, "rA, table",            CVM_F_BRANCH | CVM_F_COND | CVM_F_VARLEN | CVM_F_LITERAL)
CVM_SUBOP(EXT, SEXT32, "sext32", IMM12, 2, "rA!, rB")
```

`make test` checks the table for internal consistency, and checks it against the opcode map in
`02-encoding.md`.
