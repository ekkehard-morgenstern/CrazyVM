# CrazyVM: the CVM-64 virtual machine

> *A VM that wants to stop being a VM.*

CrazyVM is a register-based, 64-bit virtual machine with one main goal: **you should be able to
turn its bytecode into real machine code with very little work.** The bytecode should still be
fast in a plain interpreter, simple to JIT-compile, and straightforward to compile ahead of time
into an ordinary object file.

Most bytecode VMs are built for producers, meaning compilers that emit bytecode. CrazyVM is built
for consumers: the interpreter, the template JIT, the optimizing JIT, and the AOT translator.
Every design choice was tested with one question: *"What does this turn into on x86-64, AArch64,
and RISC-V64, and how many host instructions does it take?"*

CrazyVM is the invention of Claude, Anthropic's AI model, which designed the CVM-64 virtual
machine.

This repository holds the design and a working implementation: an assembler and disassembler, a
verifier, an interpreter with a sandbox profile, an AOT translator and a template JIT for x86-64,
and the Cz compiler with a small standard library. [Status](#status) lists what is done.

---

## Document map

| File | Contents |
|------|----------|
| [README.md](README.md) | This overview, design goals, and the reasons behind the main choices |
| [01-architecture.md](01-architecture.md) | Machine state, registers, data types, memory profiles, memory model, ABI, frames, traps |
| [02-encoding.md](02-encoding.md) | Instruction formats, field layout, the full opcode map, and instruction length rules |
| [03-instruction-set.md](03-instruction-set.md) | Reference for every instruction |
| [04-module-format.md](04-module-format.md) | The `.cvm` binary container, loading, and verification rules |
| [05-native-mapping.md](05-native-mapping.md) | Register mappings and lowering patterns for x86-64, AArch64, and RISC-V64 |
| [06-implementation-guide.md](06-implementation-guide.md) | Interpreter, template JIT, optimizing JIT, AOT, traps, tiering |
| [07-assembly-language.md](07-assembly-language.md) | Text assembly syntax and worked examples, with their native translations |
| [08-language.md](08-language.md) | Plan for Cz, a C-like high-level language for the VM, with its formal syntax ([08-language.ebnf](08-language.ebnf)) |

---

## Design goals, in priority order

1. **Mechanical translatability.** Each VM instruction should lower to one native instruction or
   a short fixed sequence, without needing global analysis. A template JIT should be roughly a
   table lookup.
2. **Fast interpretation.** Instructions are fixed-width 32-bit words, the opcode sits in the low
   byte, immediates sit at the top of the word, and no instruction needs a second decode step on
   the hot path.
3. **Static knowability.** All control flow, frame sizes, stack layout, and callee-saved register
   usage are known at load time. Nothing a program does at runtime can create a jump target that
   the translator has not already seen. This is what makes AOT compilation complete instead of
   "best effort".
4. **No hidden state.** There are no flags, no mode bits, no implicit accumulators, and no
   readable program counter. Every input and output of an instruction is named in its encoding.
5. **Two trust profiles, one ISA.** A **native** profile, where pointers are host pointers and
   overhead is zero, and a **sandbox** profile, where the address space is 32-bit and isolated
   using hardware tricks, not bounds checks.
6. **64-bit only.** Registers are 64 bits wide. Hosts are 64-bit and little-endian. 32-bit hosts
   are explicitly not supported.

## Non-goals

- Being a good compile target for dynamic languages *without* a runtime. CVM-64 is a low-level
  target like LLVM IR or WebAssembly, but closer to real hardware. A garbage collector, objects,
  and strings belong in a runtime written *in* CVM-64 or provided through host calls.
- Bit-exact determinism by default. Some corner cases are left as "unspecified value" so that
  each host can use its fastest instruction. An optional **deterministic mode** (see
  [01-architecture.md §9](01-architecture.md#9-determinism)) closes those gaps when needed.
- Portability to 32-bit or big-endian hosts.

---

## The main ideas at a glance

### 1. Sixteen registers, chosen to match the host ABIs

CVM-64 has 16 integer registers (`r0`–`r15`, where `r15` is `sp`) and 16 vector registers
(`v0`–`v15`, 128 bits each, with scalar floating point in the low lanes). The split between
caller-saved and callee-saved registers matches the System V x86-64 and AAPCS64 calling
conventions:

```
r0–r5   a0–a5   arguments / results       → rdi rsi rdx rcx r8 r9   |  x0–x5
r6–r8   t0–t2   caller-saved temporaries  → rax r10 r11              |  x6–x8
r9–r14  s0–s5   callee-saved              → rbx rbp r12 r13 r14 r15  |  x19–x24
r15     sp      stack pointer             → rsp                      |  sp
```

On x86-64 every VM register lives in its own host register, and host calls need no argument
shuffling. On AArch64 and RISC-V there are registers left over for the translator. See
[05-native-mapping.md](05-native-mapping.md).

### 2. Fixed 32-bit words, opcode in the low byte, immediate at the top

```
 31                     20 19    16 15    12 11     8 7            0
┌─────────────────────────┬────────┬────────┬────────┬──────────────┐
│          imm12          │   C    │   B    │   A    │    opcode    │
└─────────────────────────┴────────┴────────┴────────┴──────────────┘
```

An interpreter reads the opcode with one `movzx`. It extracts any signed immediate with **one
arithmetic shift** (`sar eax, 16`, `sar eax, 20`, or `sar eax, 8`), because every format puts its
immediate in the topmost bits. See [02-encoding.md](02-encoding.md).

### 3. Code addresses do not exist

Programs cannot read the program counter, cannot compute a code address, and cannot jump to
arbitrary bytes. Direct branches are encoded relative to the instruction and checked at load time.
Calls go through **function indices**. Indirect calls use opaque **function references**. Switch
statements use an inline jump table (`JMPT`). As a result, every possible control-flow target is
known statically, and a module can be compiled ahead of time to a plain `.o` file with no runtime
fallback to an interpreter.

### 4. Frames are static, and the return address is invisible

`ENTER frame, {s-regs}` declares the frame size and the callee-saved registers the function will
use. `sp` changes **only** at `ENTER`, `RET`, and `TCALL`. Dynamic allocation (`ALLOCA`) is served
from a separate "alloca stack", so the main frame never moves. Where the return address lives is
an implementation detail. On x86 it is on the stack. On AArch64 it is in `x30` and then saved.
In the sandbox it is on a separate host-only stack. The same bytecode becomes the best native
prologue on each host.

### 5. Sandboxing at zero instruction cost

In the **sandbox profile** the VM address space is 4 GiB. Effective addresses wrap modulo 2³².
On x86-64 that rule matches what the hardware already does with an address-size override prefix
on a `gs:`-relative access:

```asm
; VM:  ldx64 t2, [a0 + t1<<3]
mov r11, qword ptr gs:[edi + r10d*8]    ; 67 65 4E 8B 1C D7  (one instruction, no bounds check)
```

The memory region is 4 GiB-aligned and reserved in full, with guard pages around it. A VM
program cannot form an address outside it, so no explicit check is needed. AArch64 does the same
with `ldr x, [base, w, uxtw]`.

### 6. Traps are abortive

Division by zero, memory faults, stack overflow, `UNREACHABLE`, and the other traps unwind
**all** VM frames back to the embedder. Nothing ever resumes after a trap. Because of that, a JIT
does not need precise register state at every potentially faulting instruction. It only
guarantees that stores before the faulting instruction are visible. Traps are detected with
hardware faults and signals, so the fast path costs nothing.

### 7. Untyped registers make indirect calls cheap

Registers are just bits. Calling a function with the "wrong" signature yields garbage values, not
a security hole. So `CALLR` in the sandbox needs only a **bounds check** on the function-table
index, not a type check. In the native profile it is a plain `call reg`.

---

## Why not...

**...a stack machine (like the JVM or WebAssembly)?**
Stack code has to be register-allocated before it can become native code. That is easy in an
optimizing JIT and annoying in a baseline JIT. A register VM with the *same number of registers
as the host* can be translated by template substitution and still produce decent code. Register
bytecode also runs about 30–40% fewer instructions in an interpreter.

**...more registers (32, like RISC-V or AArch64)?**
x86-64 has 16 general-purpose registers. With 32 VM registers, a simple x86 translator would have
to spill. With 16, it maps them 1:1. AArch64 and RISC-V use their extra registers for the
translator's own work (memory base, VM thread block, scratch).

**...condition flags?**
Flags are hidden state that every instruction might touch. Their semantics differ between hosts
(the x86 carry flag is inverted relative to ARM's on subtraction), and RISC-V has none. Fused
compare-and-branch (`BLT a0, a1, label`) maps to `cmp; jl` on x86 (which the CPU macro-fuses), to
`cmp; b.lt` on ARM, and to `blt` on RISC-V.

**...variable-length instructions?**
Variable-length decoding is a serial dependency chain in an interpreter. CVM-64 is fixed at 32
bits. A few instructions carry 1–4 literal words after them, and the length is always known from
the first word.

**...LLVM IR or WebAssembly directly?**
LLVM IR is too large and too slow to load for a runtime format. WebAssembly is a good design,
but its structured control flow, operand stack, and 32-bit-centric choices mean a translator
still has to do real compiler work. CVM-64 sits between WebAssembly and real assembly: closer to
the hardware, but still portable and verifiable.

---

## Status

| Part | Status |
|------|--------|
| ISA specification | Draft 0.1 (this document set) |
| Module format | Draft 0.1 |
| Opcode table (`include/cvm/opcodes.def`) + self-check (`make test`) | Done |
| Assembler / disassembler (`cvm-as`, `cvm-dis`) | Done (byte-exact round trip) |
| Verifier (`src/verify.c`, `cvm-verify`; also run by `cvm-as`) | Done (~90 MB/s) |
| Tier-0 interpreter + runtime (`src/interp.c`, `src/runtime.c`), both memory profiles | Done |
| Embedding API (`include/cvm/cvm.h`), `cvm-run`, conformance runner (`cvm-test`, `tests/conf/`) | Done |
| Sandbox profile (`src/sandbox.c`): 4 GiB guarded region, `MEM_FAULT` via signals, memory growth | Done (interpreter and `cvm2asm`) |
| Template JIT (x86-64): the `cvm2asm` templates encoded straight into memory, no assembler text (`CVM_AOT_JIT`, `cvm-run --jit`) | Done (same code and speed as `cvm2asm`; compiles ~4 M instructions/s) |
| AOT translator (`cvm2asm`, x86-64, both profiles; rare opcodes stepped by the interpreter) | Done (fib 13× the interpreter, 1.6× of C) |
| Cz compiler (`czc`, `src/cz/`; [08-language.md](08-language.md) §10) | Milestones 1–10 done: lexer, parser, semantic analysis, code generation including floats, `string`, structs by value and host imports, and a small standard library in Cz (`lib/`, used with `czc -I lib`), bit-fields, checked arithmetic and atomics as built-ins (`lib/atomic.cz`), variadic functions (`lib/args.cz`), generics (`lib/generic.cz`, `lib/vec.cz`), vector types (`int32x4`, `float32x4`, `vec128`, ...) with lane-wise operators and vector functions (`czc --dump-tokens`, `--dump-ast`, `--check`, `--dump-typed`, `--dump-types`, `-S`) |

A suggested build order is in [06-implementation-guide.md §10](06-implementation-guide.md#10-suggested-implementation-roadmap).
