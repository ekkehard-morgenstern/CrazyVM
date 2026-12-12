# 01 — Architecture

This document defines the abstract machine: what state exists, what it means, and what
guarantees a program can rely on. Encodings are in [02-encoding.md](02-encoding.md), and
per-instruction semantics are in [03-instruction-set.md](03-instruction-set.md).

Conventions: "must" and "must not" describe requirements on programs or implementations.
"Unspecified value" means the result is some bit pattern of the right width, possibly different
between implementations or runs, but **never undefined behavior**. The machine stays in a valid
state and nothing outside the result is affected.

---

## 1. Machine state

Each VM **thread** has the following state:

| State | Size | Visible to programs? |
|-------|------|----------------------|
| `r0`–`r14` | 15 × 64 bits | yes |
| `sp` (`r15`) | 64 bits | readable; written only by `ENTER`/`RET`/`TCALL` |
| `v0`–`v15` | 16 × 128 bits | yes |
| Program counter | — | **no**: not readable, not writable, not storable |
| Control stack (return addresses, saved registers) | implementation-defined | **no** |
| Alloca stack pointer | 64 bits | no (managed by `ALLOCA`/`RET`) |
| Frame state (*entered* / *not entered*) | 1 bit | no (statically known per instruction) |
| VM Thread Block (VTB) | implementation-defined | no |

State shared by all threads of an **instance**:

| State | Notes |
|-------|-------|
| Linear memory | The whole address space (native profile) or a 4 GiB region (sandbox profile) |
| Function table | Maps function indices to entry points |
| Import table | Maps import indices to host functions |
| Data segment | The module's globals, placed in memory at instantiation |

There are **no condition flags, no FP status/control register visible to programs, and no
mode bits**. The FP rounding mode is always round-to-nearest-even. FP exception flags are not
observable.

---

## 2. Registers

### 2.1 Integer registers

| Register | ABI name | Role | Preserved across calls? |
|----------|----------|------|--------------------------|
| `r0` | `a0` | argument 0, result 0 | no |
| `r1` | `a1` | argument 1, result 1 | no |
| `r2` | `a2` | argument 2 | no |
| `r3` | `a3` | argument 3 | no |
| `r4` | `a4` | argument 4 | no |
| `r5` | `a5` | argument 5 | no |
| `r6` | `t0` | temporary | no |
| `r7` | `t1` | temporary | no |
| `r8` | `t2` | temporary | no |
| `r9` | `s0` | saved | **yes** |
| `r10` | `s1` | saved | **yes** |
| `r11` | `s2` | saved | **yes** |
| `r12` | `s3` | saved | **yes** |
| `r13` | `s4` | saved | **yes** |
| `r14` | `s5` | saved, *cold* | **yes** |
| `r15` | `sp` | stack pointer | **yes** (restored by `RET`) |

**The cold register.** `r14`/`s5` is the register a producer should allocate **last**. Some host
mappings, such as the sandbox profile on x86-64, keep it in memory (a per-thread slot) instead
of a host register. It works correctly everywhere, and is only slower on some hosts.

**`sp` restrictions.** `sp` may be used as a source operand or a memory base anywhere. It may
**not** be the destination of any instruction (the verifier rejects that). The only instructions
that change it are `ENTER` (decrease), `RET`, and `TCALL` (restore). Inside a function body,
`sp` is therefore constant, and every `sp`-relative address is a compile-time frame offset.

### 2.2 Vector / floating-point registers

`v0`–`v15` are 128 bits wide. Scalar floating-point instructions (`.S`, `.D`) read and write the
**low lane** (bits 0–31 or 0–63). After a scalar FP instruction, the upper bits of the destination
hold an **unspecified value**. This lets x86 use `addsd`, which preserves the upper bits, and lets
ARM use `fadd d`, which zeroes them, both without extra instructions.

The assembler accepts `f0`–`f15` as aliases for `v0`–`v15` in scalar contexts.

| Register | Role | Preserved across calls? |
|----------|------|--------------------------|
| `v0`–`v7` | FP/vector arguments and results | no |
| `v8`–`v15` | temporaries | no |

*All* vector registers are caller-saved. This matches System V x86-64. On AArch64, where
`d8`–`d15` are callee-saved in the host ABI, the entry trampoline saves them once when entering
the VM, and VM-internal calls never need to.

---

## 3. Data types

Registers are **untyped bit containers**. Instructions give the bits their meaning.

| Type | Width | Used by |
|------|-------|---------|
| `i8`, `i16`, `i32`, `i64` | 8–64 | integer ALU, loads/stores |
| `f32` | 32 | `.S` FP instructions (IEEE 754 binary32) |
| `f64` | 64 | `.D` FP instructions (IEEE 754 binary64) |
| `v128` | 128 | vector instructions, interpreted as `16×i8`, `8×i16`, `4×i32`, `2×i64`, `4×f32`, `2×f64` |
| `ptr` | 64 | addresses (native profile: 64 bits used; sandbox: low 32 bits used) |
| `fnref` | 64 | opaque function reference (from `LFN`), used by `CALLR`/`TCALLR` |

**32-bit operations (`W` suffix)** operate on the low 32 bits of their sources and
**zero-extend** the result to 64 bits. This matches x86-64 and AArch64, where writing a 32-bit
register clears the top half. RISC-V sign-extends instead and needs one extra instruction, or
`add.uw` with Zba (see [05-native-mapping.md](05-native-mapping.md)).

**Integer overflow** wraps (two's complement) for all ordinary arithmetic. The `ADDT`, `SUBT`,
and `MULT` instructions trap on signed overflow instead.

---

## 4. Memory and profiles

### 4.1 Common rules

- **Little-endian.** Always.
- **Unaligned plain accesses are allowed** for all integer, FP, and vector loads and stores.
  Atomic accesses must be naturally aligned (otherwise they trap with `MISALIGNED_ATOMIC`).
- Byte-addressed. Plain aligned accesses of up to 8 bytes are **single-copy atomic**: a racing
  reader sees either the old or the new value, never a mix. Unaligned or 16-byte accesses may
  tear.
- There is no memory-mapped program code. Programs cannot read their own instructions.

### 4.2 Native profile (`profile = 0`)

- Pointers are host virtual addresses. The effective address of `[rB + disp]` is
  `rB + sext(disp)` computed modulo 2⁶⁴.
- Memory protection is the host's. An access to an unmapped page raises `MEM_FAULT` if the
  embedder installed a fault handler; otherwise the process gets the host's normal behavior.
- `LGA` yields absolute addresses, and `LFN` yields native code pointers.
- This profile is for **trusted code**: system components, AOT-compiled applications, and
  language runtimes. It can call host C functions with raw pointers directly.

### 4.3 Sandbox profile (`profile = 1`)

- The instance owns a **memory region** of `2³²` bytes, reserved (not committed) at a host
  address that is a **multiple of 2³²**. It is surrounded by guard regions of at least 64 KiB,
  and 2 GiB is recommended.
- **Effective address rule:** for every memory access,

  ```
  EA32  = (rB + (rC << s) + sext(disp)) mod 2³²      ; only the low 32 bits of every term matter
  host  = region_base + EA32
  ```

  The upper 32 bits of address registers are **ignored**. A program cannot form an address
  outside its region, so isolation needs no instructions at all. The rule is exactly x86-64
  32-bit address-size arithmetic (prefix `67h`) and AArch64's `uxtw` extended-register
  addressing.
- The committed part of the region (`[0, mem_size)`) is accessible. Accesses beyond it hit
  `PROT_NONE` pages and trap with `MEM_FAULT`. The embedder can commit more memory (grow)
  through a host import. Nothing in the ISA changes.
- The **VM data stack** (where `sp` points) lives *inside* the region. The **control stack**
  (return addresses and saved callee-saved registers) lives *outside* it, in host memory the
  program cannot address. A sandboxed program therefore **cannot corrupt return addresses**.
- `LGA` yields 32-bit region offsets. `LFN` yields **function index + 1**, so that `0` is never a
  function and stays the null fnref. `CALLR`/`TCALLR` check `fnref - 1 < number of functions`
  (all 64 bits count: a fnref is not an address).
- **Layout** (sandbox loaders must follow it, because programs can observe it): `[0, 64 KiB)` is
  never mapped, so null dereferences trap. The data segment starts at `align_up(64 KiB, align)`,
  and the heap follows it. Thread stacks (data and alloca stack, each with a guard page below)
  are placed downward from the top of the region, ending 64 KiB below 4 GiB, so `sp` stays
  below 2³². Memory grows upward in 64 KiB pages, up to `mem_max` and at most to one guard page
  below the lowest thread stack. The standard host library offers `"cvm"."memory_size"`,
  `"cvm"."memory_grow"` and `"cvm"."heap_base"` for this.
- **Range operations:** an `MCOPY`/`MFILL` range that would wrap around the end of the region
  traps `MEM_FAULT` before anything is written. Inside the region, an inaccessible page traps
  partway through, as for any `MCOPY`/`MFILL`. Every byte of both ranges counts as accessed,
  also when source and destination coincide.

### 4.4 Address-space layout of a sandbox instance (recommended)

```
 host address
 ────────────────────────────────────────────────────────────────────
  base - 2 GiB   ┌───────────────────────────────┐
                 │ guard (PROT_NONE)             │
  base - 64 KiB  ├───────────────────────────────┤
                 │ VTB: thread block, function   │  ← reachable via negative
                 │ table, poll word, limits      │     offsets from gs / x26
  base           ├───────────────────────────────┤  ← 4 GiB aligned (gs base)
                 │ data segment (globals)        │
                 │ heap ...                      │
                 │            ...                │
                 │ VM data stacks (per thread)   │
  base+mem_size  ├───────────────────────────────┤
                 │ reserved, PROT_NONE           │
  base + 4 GiB   ├───────────────────────────────┤
                 │ guard (PROT_NONE)             │
                 └───────────────────────────────┘
```

Because the VTB sits immediately below `base`, a host translator reaches it with a negative
displacement from the same base register (or the same segment base) that it uses for memory.
It does not need an extra pinned register. See [05-native-mapping.md §2.3](05-native-mapping.md).

> **Note.** Placing the VTB below `base` means it is shared by all threads of the instance, so it
> holds *instance-wide* data such as the function table and the poll word. Per-thread data (stack
> limit, alloca pointer) is kept in a per-thread block, found either through the host's TLS or
> through a separate per-thread `gs` base. See [06-implementation-guide.md §7](06-implementation-guide.md).

---

## 5. Memory model

CVM-64 uses a simplified C++11-style model.

### 5.1 Plain accesses

- Within a single thread, accesses appear in program order.
- Between threads, plain accesses are unordered. A racing plain read returns the value of *some*
  write to that location (subject to the tearing rules in §4.1). There is **no undefined
  behavior** on data races. Producers that need ordering must use atomics or fences.

### 5.2 Atomic accesses

Atomic instructions (`ALD`, `AST`, `AXCHG`, `ACAS`, `AADD`, `AAND`, `AOR`, `AXOR`) carry an
explicit ordering in their encoding:

| Code | Ordering | x86-64 | AArch64 | RISC-V |
|------|----------|--------|---------|--------|
| 0 | relaxed | plain `mov` / `lock` op | `ldr`/`str`/LSE op | plain / `amo*` |
| 1 | acquire | `mov` | `ldapr` / `ldar` / LSE `*a` | `amo*.aq`, `ld; fence r,rw` |
| 2 | release | `mov` | `stlr` / LSE `*l` | `amo*.rl`, `fence rw,w; sd` |
| 3 | seq_cst | `xchg` for stores; `mov` for loads | `ldar`/`stlr`/LSE `*al` | `.aqrl` + fences |

`FENCE` takes the same ordering codes (a relaxed fence is a no-op).

### 5.3 Wait / notify

`WAIT` and `NOTIFY` provide futex-style blocking on a 32-bit memory word. They let a language
runtime build mutexes and condition variables without a host import for every lock. In the
sandbox they map to the host futex on the translated address.

---

## 6. Calling convention (VM ABI)

There is exactly **one** calling convention inside the VM. Host calls (`HCALL`) use the same
register assignment, which on System V x86-64 and AAPCS64 *is* the host convention for the first
six integer arguments.

### 6.1 Arguments and results

- Integer and pointer arguments: `a0`–`a5` (`r0`–`r5`), in order.
- FP and vector arguments: `v0`–`v7`, in order, assigned separately from integer arguments.
- More arguments: placed by the caller in its own frame at `[sp + 0]`, `[sp + 8]`, ...
  (8-byte slots; 16-byte slots for `v128`, aligned to 16). The callee finds them with
  `ARGP rd, off`, which gives the address of the caller's outgoing area.
- Integer results: `a0` (and `a1` for a second word). FP and vector results: `v0` (and `v1`).
- Functions declare their parameter and result counts in the module's function table. The VM
  does not enforce them, because registers are untyped. They exist for host interop, export
  trampolines, debuggers, and optimizers.

### 6.2 Preservation

| Preserved by callee | Clobbered by call |
|--------------------|--------------------|
| `s0`–`s5` (`r9`–`r14`), `sp` | `a0`–`a5`, `t0`–`t2`, `v0`–`v15` |

The alloca stack pointer is also restored on return (see §7.3).

### 6.3 Tail calls

`TCALL fidx` and `TCALLR rA` tear down the current frame (restore saved registers, release
alloca memory, reset `sp`) and jump to the target, which returns directly to the current
function's caller. Arguments passed in registers work for any signature. Stack arguments are
**not** allowed with tail calls, because the caller's outgoing area would be freed.

---

## 7. Frames and the stack

### 7.1 Frame state

Every instruction in a function has a statically known **frame state**: *entered* or *not
entered*. At function entry the state is *not entered*. Executing `ENTER` switches it to
*entered*. The verifier runs a dataflow pass and rejects code where two paths that merge reach
the same instruction in different frame states.

This allows **shrink-wrapping**. A fast path can return before `ENTER`:

```asm
fib:    blti   a0, 2, .base        ; not entered
        enter  0, {s0, s1}         ; entered from here on
        ...
        ret                        ; tears down the frame
.base:  ret                        ; not entered: a bare return
```

### 7.2 `ENTER frame, {mask}`

- `mask` lists the callee-saved registers (`s0`–`s5`) the function may write. The verifier
  rejects writes to any callee-saved register not in the mask, on every path, including in the
  *not entered* state, where no `s` register may be written at all.
- `frame` is the size of the local area in bytes, a multiple of 16. After `ENTER`, the program
  owns `[sp, sp + frame)`, and `sp` is 16-byte aligned.
- Where the saved registers and return address live is **implementation-defined** and not
  addressable by the program:
  - x86-64 native: on the host stack above the local area (`push` + `sub rsp`).
  - AArch64 native: `stp` pairs with `x29`/`x30` above the local area.
  - Sandbox profiles: on the host *control stack*. Only the local area is on the VM data stack.
- `CALL`, `CALLR`, and `HCALL` are only allowed in the *entered* state. This guarantees host
  stack alignment for calls. `TCALL` and `TCALLR` are allowed in both states.
- `ENTER` checks for stack overflow (trap `STACK_OVERFLOW`). Implementations may use a guard
  page for small frames, and an explicit comparison with the stack limit for frames larger than
  the guard area.

### 7.3 Dynamic allocation: the alloca stack

`ALLOCA rA, rB` allocates `rB` bytes (rounded up to 16) and returns a 16-byte-aligned pointer
in `rA`. The memory comes from a **separate per-thread alloca stack**, not from the main stack:

- `sp` never moves inside a function, so all `sp`-relative offsets stay static, and the
  translator never needs a frame pointer.
- A function containing `ALLOCA` saves the alloca stack pointer in `ENTER` and restores it in
  `RET` and `TCALL`. The cost is two memory operations, paid only by functions that use
  `ALLOCA`.
- In the sandbox profile, the alloca stack lives inside the region (it is data). In the native
  profile it is a host-allocated per-thread buffer.
- Exhausting the alloca stack traps with `STACK_OVERFLOW`.

### 7.4 `sp` in the *not entered* state

A function that has not executed `ENTER` owns **no stack memory**. The verifier rejects
`sp`-based loads and stores in the *not entered* state. Reading `sp` (for example `MOV rd, sp`)
returns the caller's `sp` at the call site, so `ARGP` and stack arguments work the same in both
states. The translator applies the static correction: on x86-64 native, `lea rd, [rsp + 8]`
skips the pushed return address.

### 7.5 The translator red zone

The **64 bytes below the host stack pointer** are reserved for the *translator* (for example,
x86 code that temporarily spills `rax`/`rdx` around `div`). Programs must never access memory
below their own `sp`:

- The verifier rejects `sp`-relative accesses with a **negative displacement**.
- In the **sandbox profile**, the host stack is the control stack, which the program cannot
  address at all, so the red zone is always protected.
- In the **native profile**, a computed address below `sp` (for example `ldx64 t0, [sp + t1<<3]`
  with a negative `t1`) is a program bug. The result is the same as corrupting a native stack.

> Implementations must make signal handlers run on an alternate stack (`sigaltstack`) so that
> host signal delivery never clobbers the red zone.

---

## 8. Traps

A **trap** is a synchronous error. Every trap is **abortive**:

1. Execution of the current VM call stops.
2. All VM frames, back to the most recent entry from the host, are discarded. Callee-saved host
   registers are restored by the entry trampoline, not by unwinding each frame.
3. The embedder's `cvm_call` returns a trap code (and, for `TRAP`, the user code).

**Store precision:** every store that comes before the trapping instruction in program order has
been performed. Stores that come after it have not. Loads and pure computations may be freely
reordered by optimizers across potentially trapping instructions. Modules may set the
`IMPRECISE_TRAPS` flag to also allow stores to be reordered within a basic block.

| Code | Name | Raised by |
|------|------|-----------|
| 0 | `UNREACHABLE` | `UNREACHABLE` |
| 1 | `USER` | `TRAP imm24` (the 24-bit code is reported) |
| 2 | `DIV_ZERO` | `DIV*`, `REM*` with a zero divisor |
| 3 | `MEM_FAULT` | access to inaccessible memory |
| 4 | `STACK_OVERFLOW` | `ENTER` past the stack limit, alloca stack exhausted |
| 5 | `BAD_FNREF` | `CALLR`/`TCALLR` with an out-of-range index (sandbox), or a null fnref |
| 6 | `OVERFLOW` | `ADDT`/`SUBT`/`MULT` signed overflow |
| 7 | `MISALIGNED_ATOMIC` | atomic access that is not naturally aligned |
| 8 | `INTERRUPTED` | `POLL` when the embedder requested an interrupt |
| 9 | `HOST` | a host function signaled an error |
| 10 | `BREAK` | `BRK` without an attached debugger |
| 11 | `BOUNDS` | `CHK` with an index that is not below its limit |

There is **no in-VM exception handling**. Language-level exceptions are implemented by the
producer, using return codes or explicit unwinding through a runtime library. A future extension
reserves `XOP` space for zero-cost unwind tables (see [02-encoding.md §6](02-encoding.md)).

---

## 9. Determinism

These corner cases produce **unspecified values** by default, so that each host can use its
fastest instruction:

| Case | x86-64 natural result | AArch64 natural result |
|------|----------------------|------------------------|
| Upper bits of a vector register after a scalar FP operation | preserved | zeroed |
| NaN payload and sign of NaN results | "default NaN" with sign set | canonical NaN |
| `CVT` float→int out of range (non-saturating form) | `0x8000…` | saturated |
| Racing unaligned accesses | may tear differently | may tear differently |

The module flag `DETERMINISTIC` asks the translator to remove these differences: zero the upper
vector bits, canonicalize NaNs on FP results that are stored or moved to GPRs, and treat `CVT`
like the saturating form. This costs a few percent on FP-heavy code, and nothing on integer code.

Everything else, including all integer arithmetic, shifts (counts are masked to 6 or 5 bits),
division edge cases, and the result of `CLZ(0)`, is **fully specified**.

---

## 10. Interruption and polling

The `POLL` instruction is a **safepoint**. The embedder may *arm* the poll at any time from
another thread, and the next `POLL` executed by any VM thread of the instance traps with
`INTERRUPTED`. Embedders that run a GC or a debugger may instead register a *poll callback*,
which runs at the safepoint and then resumes execution. That makes `POLL` the one place where
execution may continue after the embedder intervenes.

Producers should place `POLL` on loop back-edges and in long straight-line code. Embedders that
need *guaranteed* interruptibility for untrusted code can load modules with **auto-poll**. The
translator then inserts a poll on every back-edge and every function entry, and redundant
`POLL`s in the bytecode are merged with them.

Lowering is a single instruction on every host (see [05-native-mapping.md §6](05-native-mapping.md)):
either a load from a *poll page* that the embedder `mprotect`s to arm, or a compare of a byte in
the VTB followed by a branch that is almost never taken.

At a `POLL`, the full VM register state is **architecturally defined and recoverable**. Tiered
implementations use `POLL` sites as their on-stack-replacement points
([06-implementation-guide.md §8](06-implementation-guide.md)).
