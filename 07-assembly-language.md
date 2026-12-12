# 07 — Assembly Language and Worked Examples

## 1. Syntax

```asm
; comment (to end of line); '#' is also accepted
.module   hello                 ; module name
.profile  native                ; native | sandbox
.flags    auto_poll             ; deterministic | imprecise_traps | auto_poll | no_threads

.import   write = "libc"."write"   iparams=3 iresults=1

.data
.align 16
msg:      .ascii  "Hello, CrazyVM!\n"
.sym      msg readonly              ; optional: symbol attributes (see §1.3)
table:    .quad   msg               ; data relocation (kind 0)
          .fnref  main              ; function-reference relocation (kind 1)
counter:  .zero   8

.text
.func main export iresults=1        ; .func <name> [export] [iparams=n] [vparams=n] [iresults=n]
main:                               ;   [vresults=n] [cold] [inline] [noreturn] [stackargs=n] [hotness=n]
          enter   0, {}
          li      a0, 1
          lga     a1, msg
          li      a2, 16
          hcall   write
          li      a0, 0
          ret
.endfunc
```

### 1.1 Operands

| Form | Example | Meaning |
|------|---------|---------|
| register | `a0`, `r9`, `s0`, `sp`, `v3`, `f3` | ABI names and raw names are interchangeable |
| immediate | `42`, `-1`, `0x7F`, `'A'` | range-checked against the format |
| base + disp | `[a0]`, `[sp + 16]`, `[a1 - 8]` | formats I and R (`ldp`/`stp`) |
| indexed | `[a0 + t1<<3]`, `[a0 + t1<<2 + 12]` | format X; scale 0–3, disp10 in −512…511 |
| label | `.loop`, `fib` | local labels start with `.` and are scoped to the enclosing `.func` |
| register set | `{s0, s1, s2}`, `{}` | `ENTER` mask |
| jump table | `[.l0, .l1, .l2]` | `JMPT` |

### 1.2 Pseudo-instructions

| Pseudo | Expands to |
|--------|-----------|
| `li rA, imm` | `LI` / `LI32` / `LI64`, whichever is shortest |
| `fli.d vA, 3.5` | `FLI.D` |
| `bz rA, L` / `bnz rA, L` | `beqi rA, 0, L` / `bnei rA, 0, L` |
| `bgt a, b, L` / `ble` / `bgtu` / `bleu` | `blt` / `bge` / `bltu` / `bgeu` with operands swapped |
| `sgt` / `sge` / `sgtu` / `sgeu` | `slt` / `sle` / … with operands swapped |
| `j L` | `jmp L` |
| `inc rA` / `dec rA` | `addi rA, rA, ±1` |
| `zext32 rA, rB` etc. | `EXT` with the right sub-op |
| any branch out of range | inverted short branch over a `jmp` (automatic relaxation) |

`li32` and `li64` name the long forms explicitly. The disassembler prints them, so its output
re-assembles to exactly the same words.

### 1.3 Directives

| Directive | Meaning |
|-----------|---------|
| `.module name` / `.module "name"` | module name |
| `.profile native\|sandbox` | memory profile |
| `.flags f1 f2 ...` | `deterministic`, `imprecise_traps`, `auto_poll`, `no_threads` (or a number) |
| `.extensions n` | required-extension bitmask |
| `.stack KiB` / `.allocastack KiB` | requested stack sizes |
| `.memory initial[, max]` | sandbox memory, in 64 KiB pages |
| `.entry func` | start function |
| `.equ NAME, value` | integer constant, usable in any immediate after its definition |
| `.import alias = "module"."name" [iparams=n] [vparams=n] [iresults=n] [vresults=n] [may_trap] [pure] [noalloc]` | host import; `hcall alias` calls it |
| `.export "name" = func f` / `.export "name" = sym s` | export under a different name (`export` on `.func`/`.sym` exports under the same name) |
| `.text` / `.data` / `.bss` | select a section (`.func` implies `.text`) |
| `.func name attrs` … `.endfunc` | a function; its index is its position in the file |
| `.sym label [export] [readonly] [threadlocal]` | declare a data symbol with attributes |
| `.byte`, `.half`, `.word`, `.quad` | integers (1, 2, 4, 8 bytes); `.quad label [± n]` emits a data relocation |
| `.fnref func [± n]` | 8-byte function reference (relocation) |
| `.float`, `.double` | IEEE floats |
| `.ascii "…"`, `.asciz "…"` | strings (escapes `\n \t \r \0 \\ \" \' \xNN`) |
| `.zero n`, `.align n` | fill and align (the only data directives allowed in `.bss`) |
| `.inst 0xNNNNNNNN` | a raw instruction word (used by the disassembler for undecodable words) |

**Data symbols.** A data label becomes a symbol (a `SYMS` entry) when `lga`, `.quad`, `.sym`, or
`.export` refers to it. Symbol indices follow the order of first mention, so the disassembler
emits all `.sym` lines first to keep the indices stable.

**Layout.** The `.bss` area starts after the initialized data, rounded up to the data segment's
alignment (the largest `.align` used, at least 16).

### 1.4 Suffixes and literals

- **Vector lane type:** the last suffix, e.g. `vadd.w`, `vreduce.max.s`, `vcvt.itof.l`.
- **Atomics:** size then ordering, e.g. `acas.w.acq`. The size is required. The ordering
  defaults to `.sc`. `fence` takes only an ordering (`fence.rel`, default `.sc`).
- **Sub-ops** have their own mnemonics (`sext32`, `clz`, `cvt.d.l`, `cvts.w.d`,
  `fround.d.floor`, `prefetch.w`, `vsari`, `vzip.lo`, …). `build/test_opcodes --list` prints
  them all.
- **Integers:** decimal, `0x` hex, `0b` binary, `'c'` characters, combined with `+` and `-`.
  Arithmetic wraps at 64 bits, so `li a0, 0xFFFFFFFFFFFFFFFF` loads −1.
- **Floating point** (`fli.*`, `.float`, `.double`): decimal (`2.5`, `1e-3`), C hex floats
  (`0x1.8p1`), `inf`, `nan`, or a hex integer *without* a `p` exponent, which is taken as the
  **raw bit pattern** (`fli.d v0, 0x7FF8000000000001`). The disassembler uses raw bits for NaNs,
  so payloads survive a round trip.
- **128-bit literals** (`vli`): up to 32 hex digits, most significant first.

### 1.5 Tools

```
make                                   # builds build/cvm-as, build/cvm-dis, build/libcvm.a
build/cvm-as  prog.s                   # -> prog.cvm   (-o to choose the output)
build/cvm-dis prog.cvm                 # listing to stdout; -r raw registers, -n no comments
make test                              # all self-checks
```

`cvm-dis` output re-assembles with `cvm-as` into a byte-identical module. Each instruction line
carries a `; offset: words` comment, which the assembler ignores.

---

## 2. Encoding example: recursive Fibonacci

```asm
.func fib export iparams=1 iresults=1
fib:
    blti    a0, 2, .base          ; n < 2 → return n   (shrink-wrapped: no frame yet)
    enter   0, {s0, s1}
    mov     s0, a0
    addi    a0, s0, -1
    call    fib
    mov     s1, a0
    addi    a0, s0, -2
    call    fib
    add     a0, a0, s1
    ret
.base:
    ret
.endfunc
```

Assembled (function index 0):

| Word | Hex | Decoded |
|------|-----|---------|
| 0 | `00A02058` | `58`=BLTI, A=0 (a0), imm8=2, off12=+10 |
| 1 | `0000030B` | `0B`=ENTER, mask=`000011` (s0, s1), frame=0 |
| 2 | `00000940` | `40`=MOV, A=9 (s0), B=0 (a0) |
| 3 | `FFFF9030` | `30`=ADDI, A=0, B=9, imm16=−1 |
| 4 | `00000003` | `03`=CALL, func=0 |
| 5 | `00000A40` | `40`=MOV, A=10 (s1), B=0 |
| 6 | `FFFE9030` | `30`=ADDI, A=0, B=9, imm16=−2 |
| 7 | `00000003` | `03`=CALL, func=0 |
| 8 | `000A0010` | `10`=ADD, A=0, B=0, C=10 |
| 9 | `00000007` | `07`=RET |
| 10 | `00000007` | `07`=RET |

The whole function is 11 words (44 bytes), one word per instruction. Every field is
nibble-aligned, so you can read the encoding straight from a hex dump.

**x86-64 (template JIT, native profile):**

```asm
fib:    cmp     rdi, 2
        jl      .base
        push    rbx                 ; enter: s0
        push    rbp                 ;        s1
        sub     rsp, 8              ;        8 + 16 + 8 = 32 → aligned
        mov     rbx, rdi
        lea     rdi, [rbx - 1]
        call    fib
        mov     rbp, rdi
        lea     rdi, [rbx - 2]
        call    fib
        add     rdi, rbp            ; add a0, a0, s1  (A = B form)
        add     rsp, 8              ; ret: tear down
        pop     rbp
        pop     rbx
        ret
.base:  ret
```

**AArch64 (template JIT, native profile):**

```asm
fib:    cmp     x0, #2
        b.lt    .base
        stp     x29, x30, [sp, #-32]!
        stp     x19, x20, [sp, #16]
        mov     x19, x0
        sub     x0, x19, #1
        bl      fib
        mov     x20, x0
        sub     x0, x19, #2
        bl      fib
        add     x0, x0, x20
        ldp     x19, x20, [sp, #16]
        ldp     x29, x30, [sp], #32
        ret
.base:  ret
```

Neither translation needs register allocation, a stack map, or any analysis beyond "is this
function a leaf?". This is what `-O1` C compilers produce for the same function.

---

## 3. Loop with indexed loads: summing an array

```asm
; u64 sum(const u64 *p, u64 n)
.func sum export iparams=2 iresults=1
sum:
    li      t0, 0                   ; acc
    li      t1, 0                   ; i
    bgeu    t1, a1, .done
.loop:
    ldx64   t2, [a0 + t1<<3]
    add     t0, t0, t2
    inc     t1
    poll
    bltu    t1, a1, .loop
.done:
    mov     a0, t0
    ret
.endfunc
```

**x86-64, native profile** (`t0`=`rax`, `t1`=`r10`, `t2`=`r11`):

```asm
sum:    xor     eax, eax                    ; li 0 → peephole to xor
        xor     r10d, r10d
        cmp     r10, rsi
        jae     .done
.loop:  mov     r11, [rdi + r10*8]
        add     rax, r11
        add     r10, 1
        cmp     byte ptr [rip + cvm_poll_flag], 0
        jne     .poll_slow                  ; out-of-line, almost never taken
        cmp     r10, rsi
        jb      .loop
.done:  mov     rdi, rax
        ret
```

**x86-64, sandbox profile:** the only change is the load:

```asm
.loop:  mov     r11, qword ptr gs:[edi + r10d*8]     ; 32-bit wrap + region base, no bounds check
```

**AArch64, sandbox profile** (`t0`=`x6`, `t1`=`x7`, `t2`=`x8`, region base `x26`):

```asm
.loop:  add     w9, w0, w7, lsl #3
        ldr     x8, [x26, w9, uxtw]
        add     x6, x6, x8
        add     x7, x7, #1
        ldrb    w10, [x28, #CVM_POLL]
        cbnz    w10, .poll_slow
        cmp     x7, x1
        b.lo    .loop
```

---

## 4. `switch` with an inline jump table

```asm
; i64 classify(u64 k)
.func classify export iparams=1 iresults=1
classify:
    jmpt    a0, [.k0, .k1, .k2, .k1]     ; k ≥ 4 falls through to the default case
    li      a0, -1
    ret
.k0: li     a0, 100
    ret
.k1: li     a0, 200
    ret
.k2: li     a0, 300
    ret
.endfunc
```

Encoding: `JMPT` is word 0 (`0x00040009`: `n` = 4 in `imm16`, `A` = 0), followed by four literal
words containing the offsets `+7, +9, +11, +9` (relative to the `JMPT` word). The verifier
checks that each offset points to an instruction start, and never to one of the literal words.

---

## 5. SIMD `strlen`

```asm
; u64 strlen(const char *s)
; Aligned 16-byte loads never cross a page boundary, so reading past the
; terminator cannot fault (in either profile).
.func strlen export iparams=1 iresults=1
strlen:
    andi        t0, a0, -16          ; aligned block containing s
    vxor        v1, v1, v1           ; v1 = 0
    vld         v0, [t0]
    vcmpeq.b    v0, v0, v1
    vmovmsk.b   t1, v0               ; bit i set ⇔ byte i == 0
    andi        t2, a0, 15
    shr         t1, t1, t2           ; discard bytes before s
    bnz         t1, .first
.loop:
    addi        t0, t0, 16
    vld         v0, [t0]
    vcmpeq.b    v0, v0, v1
    vmovmsk.b   t1, v0
    poll
    bz          t1, .loop
    ctz         t1, t1
    add         t0, t0, t1
    sub         a0, t0, a0
    ret
.first:
    ctz         a0, t1
    ret
.endfunc
```

On x86-64 the inner loop is `vmovdqu`/`vpcmpeqb`/`vpmovmskb`/`test`/`jz`, the same as a
hand-written SSE `strlen`.

---

## 6. A spinlock with `WAIT`/`NOTIFY`

```asm
; void lock(u32 *l)  — 0 = free, 1 = held
.func lock export iparams=1
lock:
.retry:
    li          t0, 0                    ; expected (t0 → rax on x86: lock cmpxchg needs no shuffling)
    li          t1, 1                    ; desired
    acas.w.acq  t0, [a0], t1
    bnz         t0, .contended
    ret
.contended:
    li          t2, -1                   ; no timeout
    wait        t0, [a0], t1, t2         ; sleep while *l == 1
    jmp         .retry
.endfunc

; void unlock(u32 *l)
.func unlock export iparams=1
unlock:
    li          t0, 0
    ast.w.rel   [a0], t0
    li          t1, 1
    notify      t0, [a0], t1
    ret
.endfunc
```

(A production lock tracks a "has waiters" state so `unlock` can skip `NOTIFY` when nobody waits.
This example is kept short.)

**AArch64 (LSE):** `acas.w.acq t0, [a0], t1` → `casa w6, w7, [x0]`. One instruction.

---

## 7. Calling the host: hello world

The program from §1 on x86-64 (native profile, via `cvm2asm`):

```asm
cvm_hello_main:
        sub     rsp, 8                   ; enter 0, {}   (alignment only)
        mov     edi, 1                   ; li a0, 1
        lea     rsi, [rip + msg]         ; lga a1, msg
        mov     edx, 16                  ; li a2, 16
        call    write@PLT                ; hcall write   (args already in SysV registers)
                                         ; (mov rdi, rax omitted: a0 is overwritten next)
        xor     edi, edi                 ; li a0, 0
        add     rsp, 8
        ret
```

---

## 8. Style guide for producers

1. **Allocate registers in this order:** `t0`–`t2`, `a5`→`a0` (when not holding arguments),
   then `s0`–`s4`, and `s5` last.
2. **Prefer fused branches** (`blt a, b, L`) over `slt` + `bnz`.
3. **Use `ldx*`/`stx*` and `leax`** for array indexing. They are a single x86 instruction.
4. **Put `POLL` on loop back-edges** unless the module is loaded with `auto_poll`.
5. **Shrink-wrap:** test early-exit conditions before `ENTER`.
6. **Keep `ENTER` masks tight.** Each saved register costs a push and a pop.
7. **Use `t0` as the expected-value register for `ACAS`**, and `a0`/`a2` placement for
   `MULH`/`DIV` hot paths on x86 (`rax` = `t0`, `rdx` = `a2`).
8. **Mark cold functions** (`cold`) and set `ADDRESS_TAKEN` correctly. Optimizers depend on both.
