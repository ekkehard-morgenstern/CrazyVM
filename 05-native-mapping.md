# 05 — Native Mapping

This document shows that CVM-64 is "almost assembly". For each host it gives the register
mapping and the lowering patterns a **template translator** uses: no register allocation, no
global analysis, one VM instruction at a time. An optimizing compiler may ignore all of this and
allocate registers freely. The fixed mapping is the *floor*, not the ceiling.

---

## 1. Host baselines

| Host | Baseline | Recommended | Why |
|------|----------|-------------|-----|
| x86-64 | x86-64-v2 (SSE4.2, POPCNT) | **x86-64-v3** (AVX2, BMI1/2, LZCNT, FMA, MOVBE) | 3-operand AVX FP ops, `shlx`/`sarx` without `cl`, `lzcnt`/`tzcnt`, fused FMA |
| AArch64 | ARMv8.0-A | **ARMv8.1-A** (LSE atomics) | single-instruction `ldadd`, `cas`, `swp` |
| RISC-V | RV64GC | **RV64GC + Zba + Zbb + Zfa** (RVA22/RVA23) | `sh3add`, `add.uw`, `clz`/`cpop`/`rev8`, `fminm` |

On baseline hosts, instructions without a native equivalent (for example `FMADD` without FMA)
are lowered to calls into the runtime. They are correct but slow.

---

## 2. Register mappings

### 2.1 x86-64, System V, native profile

| VM | Host | VM | Host |
|----|------|----|------|
| `r0` a0 | `rdi` | `r8` t2 | `r11` |
| `r1` a1 | `rsi` | `r9` s0 | `rbx` |
| `r2` a2 | `rdx` | `r10` s1 | `rbp` |
| `r3` a3 | `rcx` | `r11` s2 | `r12` |
| `r4` a4 | `r8` | `r12` s3 | `r13` |
| `r5` a5 | `r9` | `r13` s4 | `r14` |
| `r6` t0 | `rax` | `r14` s5 | `r15` |
| `r7` t1 | `r10` | `r15` sp | `rsp` |
| `v0`–`v15` | `xmm0`–`xmm15` | | |

All 16 host GPRs are used. The translator has **no reserved scratch register**. Where it
needs one (division, `JMPT`, `ACAS`), it spills to the 64-byte **translator red zone** below
`rsp` ([01 §7.5](01-architecture.md)). Those instructions are rare, and their sequences are given
below.

Per-thread runtime state (the alloca stack pointer) is reached through host TLS (`fs:[off]`,
initial-exec model). The instance poll flag is a RIP-relative global. The native profile needs
no other pinned state.

### 2.2 x86-64, System V, sandbox profile

| VM | Host |
|----|------|
| `r0`–`r13` | as in native |
| `r14` s5 (*cold*) | **memory**: per-thread slot `fs:[CVM_TLS_S5]` |
| `r15` sp (VM data stack, a region offset) | `r15` |
| control stack (return addresses, saved regs) | `rsp` |
| region base | **`gs` segment base** |

Since `s5` lives in memory, an instruction using it reads or writes the TLS slot directly as a
memory operand (`add rdi, fs:[CVM_TLS_S5]`), so it usually costs no extra instruction. That is
why producers allocate `s5` last.

### 2.3 Sandbox addressing on x86-64

The sandbox effective-address rule ([01 §4.3](01-architecture.md)) is exactly what the CPU
computes for a `gs:`-prefixed access with the `67h` address-size override:

```
linear = GS.base + ((B + C·2^s + disp) mod 2^32)
```

```asm
; ld64   a0, [a1 + 16]           →  mov rdi, qword ptr gs:[esi + 16]
; ldx32u t0, [a0 + a2<<2 - 8]    →  mov eax, dword ptr gs:[edi + edx*4 - 8]
; st8    [s0], a3                →  mov byte ptr gs:[ebx], cl
```

- The CPU computes the 32-bit address and wraps it for free. There is **no masking instruction
  and no bounds check**.
- The region is reserved at a 4 GiB-aligned address, with guard regions on both sides. The
  displacement is added *inside* the 32-bit wrap, so it cannot escape either.
- In 64-bit mode, `67h` does not change the ModRM/SIB length, so it does not cause
  length-changing-prefix stalls on current Intel and AMD cores. The cost is one extra prefix
  byte. *(This should be confirmed with benchmarks per microarchitecture. The fallback lowering
  is `lea r32` into a temporary + `[base + r64]`, which needs a scratch register.)*
- The instance VTB sits just below the region, at `gs:[-N]`. Without the `67h` prefix,
  `gs:[reg*8 - TABLE]` reaches the function table with a 64-bit address.
- Setting the GS base: `wrgsbase` (Linux 5.9+ with FSGSBASE) or `arch_prctl(ARCH_SET_GS)`. Each
  VM entry trampoline sets it, and exit restores it if the host uses GS.

### 2.4 AArch64, AAPCS64

| VM | Host | Notes |
|----|------|-------|
| `r0`–`r5` | `x0`–`x5` | arguments match AAPCS64 |
| `r6`–`r8` | `x6`–`x8` | |
| `r9`–`r14` | `x19`–`x24` | callee-saved |
| `r15` sp | native: `sp`; sandbox: `x25` | |
| `v0`–`v15` | `v0`–`v15` | entry trampoline saves `d8`–`d15` |
| — | `x9`–`x17` | **translator scratch** (`x16`/`x17` may be used by veneers) |
| — | `x26` | sandbox region base |
| — | `x27` | poll page pointer (see §6) |
| — | `x28` | per-thread block |
| — | `x29`, `x30` | frame pointer, link register (host use) |

Sandbox addressing:

```asm
; ld64  a0, [a1]            →  ldr  x0, [x26, w1, uxtw]
; ld64  a0, [a1 + 16]       →  add  w9, w1, #16
;                              ldr  x0, [x26, w9, uxtw]
; ldx64 t0, [a0 + a2<<3]    →  add  w9, w0, w2, lsl #3
;                              ldr  x6, [x26, w9, uxtw]
```

The 32-bit `add` into `w9` performs the mod-2³² wrap, and `uxtw` zero-extends. That is at most
two instructions, with no checks.

### 2.5 RISC-V 64 (LP64D)

| VM | Host | Notes |
|----|------|-------|
| `r0`–`r5` | `a0`–`a5` | |
| `r6`–`r8` | `t0`–`t2` | |
| `r9`–`r14` | `s1`–`s6` | |
| `r15` sp | native: `sp`; sandbox: `s8` | |
| `v0`–`v15` | `f0`–`f15` (scalar), RVV `v0`–`v15` (vector) | |
| — | `t3`–`t6`, `a6`, `a7` | translator scratch |
| — | `s7` | sandbox region base |
| — | `s9` | per-thread block |

RISC-V has no indexed or extended-register addressing, so the sandbox costs ALU work:

```asm
; ld64 a0, [a1 + 16]      →  addiw   t3, a1, 16     # sign-extends! so:
;                            zext.w  t3, t3         # (= add.uw t3, t3, zero with Zba)
;                            add     t3, t3, s7
;                            ld      a0, 0(t3)
```

The cost is three extra ALU operations per access, still without branches. RISC-V is the
weakest target for the sandbox profile and works fine with the native profile.

---

## 3. Lowering table (template level)

`A`, `B`, `C` stand for the mapped host registers. "x86" assumes x86-64-v3, the native profile,
and `A ≠ B ≠ C` unless an alias case is shown.

### 3.1 Integer

| VM | x86-64 | AArch64 | RISC-V (+Zba/Zbb) |
|----|--------|---------|-------------------|
| `add A,B,C` | `lea A,[B+C]` (or `add A,C` if A=B) | `add A,B,C` | `add A,B,C` |
| `sub A,B,C` | `mov A,B; sub A,C` / A=C: `neg A; add A,B` | `sub A,B,C` | `sub A,B,C` |
| `addi A,B,i` | `lea A,[B+i]` | `add/sub A,B,#i` (or `mov`+`add`) | `addi A,B,i` (`lui` if > 12 bit) |
| `mul A,B,C` | `imul A,B,C`* | `mul A,B,C` | `mul A,B,C` |
| `muli A,B,i` | `imul A,B,i` | `mov x9,#i; mul A,B,x9` | `li t3,i; mul A,B,t3` |
| `and/or/xor` | `mov A,B; op A,C` | `and/orr/eor` | `and/or/xor` |
| `andn A,B,C` | `andn A,C,B` (BMI1) | `bic A,B,C` | `andn A,B,C` |
| `shl A,B,C` | `shlx A,B,C` | `lsl A,B,C` | `sll A,B,C` |
| `sar A,B,C` | `sarx A,B,C` | `asr A,B,C` | `sra A,B,C` |
| `ror A,B,C` | `mov A,B; ror A,cl`† | `ror A,B,C` | `ror A,B,C` |
| `shli A,B,n` | `mov A,B; shl A,n` (n≤3: `lea A,[B*2ⁿ]`) | `lsl A,B,#n` | `slli A,B,n` |
| `rori A,B,n` | `rorx A,B,n` | `ror A,B,#n` | `rori A,B,n` |
| `addw A,B,C` | `lea A32,[B+C]` (writes zero-extend) | `add wA,wB,wC` | `addw A,B,C; zext.w A,A` |
| `li A,i` | `mov A32,i` / `mov A,i` (sign) / `movabs` | `movz`/`movk` (1–4) | `li` (1–8, or `ld` from constant pool) |
| `mov A,B` | `mov A,B` | `mov A,B` | `mv A,B` |
| `neg A,B` | `mov A,B; neg A` | `neg A,B` | `neg A,B` |
| `slt A,B,C` | `cmp B,C; setl A8; movzx A,A8` | `cmp B,C; cset A,lt` | `slt A,B,C` |
| `csel A,B,C,D` | `test B,B; mov A,D; cmovnz A,C`‡ | `cmp B,#0; csel A,C,D,ne` | `czero.eqz`/`nez` (Zicond) or branch |
| `min A,B,C` | `cmp B,C; mov A,C; cmovl A,B` | `cmp; csel A,B,C,lt` | `min A,B,C` |
| `sext32 A,B` | `movsxd A,B32` | `sxtw A,wB` | `sext.w A,B` |
| `zext32 A,B` | `mov A32,B32` | `mov wA,wB` | `zext.w A,B` |
| `clz A,B` | `lzcnt A,B` | `clz A,B` | `clz A,B` |
| `ctz A,B` | `tzcnt A,B` | `rbit x9,B; clz A,x9` | `ctz A,B` |
| `popcnt A,B` | `popcnt A,B` | `fmov d16,B; cnt v16.8b,v16.8b; addv b16,v16.8b; fmov A,d16` | `cpop A,B` |
| `bswap A,B` | `mov A,B; bswap A` | `rev A,B` | `rev8 A,B` |
| `madd A,B,C,D` | `imul`, `add` (+ alias handling) | `madd A,B,C,D` | `mul t3,B,C; add A,t3,D` |
| `addt A,B,C` | `mov A,B; add A,C; jo trap` | `adds A,B,C; b.vs trap` | `add; xor/slt` overflow check sequence |
| `chk A,B` | `cmp A,B; jae trap` | `cmp A,B; b.hs trap` | `bgeu A,B,trap` |
| `leax A,B,C,s,d` | `lea A,[B+C*2ˢ+d]` | `add A,B,C,lsl #s` (+ `add #d`) | `shNadd A,C,B` (+ `addi d`) |

\* `imul A,B,C` is not an x86 form. Read it as `mov A,B; imul A,C`, or `imul A,B` if A=C
(multiplication is commutative).
† Without BMI2 there is no `rorx` with a register count. The translator saves `rcx` (= `a3`) to
the red zone if `C ≠ rcx`. Variable rotates are rare, and the optimizing tier avoids the issue.
‡ If `A = C`, emit `test B,B; cmovz A,D` instead. `A = B` is safe because `test` comes first.

### 3.2 Branches

| VM | x86-64 | AArch64 | RISC-V |
|----|--------|---------|--------|
| `blt A,B,L` | `cmp A,B; jl L` (macro-fused) | `cmp A,B; b.lt L` | `blt A,B,L` |
| `bltu A,B,L` | `cmp A,B; jb L` | `cmp A,B; b.lo L` | `bltu A,B,L` |
| `blti A,i,L` | `cmp A,i; jl L` | `cmp A,#i; b.lt L` (`cmn` if negative) | `li t3,i; blt A,t3,L` |
| `bz A,L` | `test A,A; jz L` | `cbz A,L` | `beqz A,L` |
| `bbs A,n,L` | `bt A,n; jc L` (or `test A,1<<n; jnz`) | `tbnz A,#n,L` | `bexti t3,A,n; bnez t3,L` |
| `jmp L` | `jmp L` | `b L` | `j L` |

### 3.3 Memory (native profile)

| VM | x86-64 | AArch64 | RISC-V |
|----|--------|---------|--------|
| `ld64 A,[B+d]` | `mov A,[B+d]` | `ldr A,[B,#d]` / `ldur` | `ld A,d(B)` |
| `ld32s A,[B+d]` | `movsxd A,dword [B+d]` | `ldrsw A,[B,#d]` | `lw A,d(B)` |
| `ld8u A,[B+d]` | `movzx A32,byte [B+d]` | `ldrb wA,[B,#d]` | `lbu A,d(B)` |
| `ldx64 A,[B+C<<3]` | `mov A,[B+C*8]` | `ldr A,[B,C,lsl #3]` | `sh3add t3,C,B; ld A,0(t3)` |
| `ldx64 A,[B+C<<3+d]` | `mov A,[B+C*8+d]` | `add x9,B,C,lsl #3; ldur A,[x9,#d]` | `sh3add t3,C,B; ld A,d(t3)` |
| `ldp A,C,[B+d]` | `mov A,[B+d]; mov C,[B+d+8]`§ | `ldp A,C,[B,#d]` | `ld A,d(B); ld C,d+8(B)` |
| `st64 [B+d],A` | `mov [B+d],A` | `str A,[B,#d]` | `sd A,d(B)` |
| `mcopy A,B,C` | `call cvm_memmove` / inline `rep movsb` | `call` / inline `ldp`/`stp` loop | `call` |

§ If `A = B`, load `C` first.

### 3.4 Floating point

| VM | x86-64 (AVX) | AArch64 | RISC-V |
|----|--------------|---------|--------|
| `fadd.d A,B,C` | `vaddsd A,B,C` | `fadd dA,dB,dC` | `fadd.d A,B,C` |
| `fmadd.d A,B,C,D` | `vmovapd A,D; vfmadd231sd A,B,C` (alias variants: 132/213) | `fmadd dA,dB,dC,dD` | `fmadd.d A,B,C,D` |
| `flt.d A,B,C` | `xor A32,A32; vucomisd C,B; seta A8` | `fcmp dB,dC; cset A,mi` | `flt.d A,B,C` |
| `fmin.d A,B,C` | 5–6 instruction sequence (`vminsd` + NaN/±0 fix-up); `vminmaxsd` on AVX10.2 | `fmin dA,dB,dC` | `fminm.d` (Zfa), else a sequence |
| `cvt.l.d A,B` | `vcvttsd2si A,B` | `fcvtzs A,dB` | `fcvt.l.d A,B,rtz` |
| `cvts.l.d A,B` (saturating) | `vcvttsd2si` + fix-up for `0x8000…` | `fcvtzs` (already saturates, NaN → 0) | `fcvt.l.d` (already saturates; NaN needs a fix-up) |
| `fround.d.floor A,B` | `vroundsd A,B,B,9` | `frintm dA,dB` | `fround.d` (Zfa), else a sequence |
| `fli.d A,c` | `vmovsd A,[rip+const]` | `fmov dA,#c` (if encodable) / `ldr dA,=c` | `fld A,const` |

### 3.5 Vectors (selection)

| VM | x86-64 (AVX2) | AArch64 NEON |
|----|---------------|--------------|
| `vadd.w A,B,C` | `vpaddd A,B,C` | `add vA.4s,vB.4s,vC.4s` |
| `vmul.s A,B,C` | `vmulps A,B,C` | `fmul vA.4s,vB.4s,vC.4s` |
| `vcmpeq.b A,B,C` | `vpcmpeqb A,B,C` | `cmeq vA.16b,vB.16b,vC.16b` |
| `vsel A,B,C,D` | `vpand t,B,D; vpandn A,D,C; vpor A,A,t` (`vpternlogq` on AVX-512) | `mov vA,vD; bsl vA.16b,vB.16b,vC.16b` |
| `vperm A,B,C` | `vpaddusb t,C,[0x70..]; vpshufb A,B,t` | `tbl vA.16b,{vB.16b},vC.16b` |
| `vmovmsk.b A,B` | `vpmovmskb A32,B` | `ushr`/`usra`/`addv` sequence (≈ 5) |
| `vsplat.w A,B` | `vmovd A,B32; vpbroadcastd A,A` | `dup vA.4s,wB` |
| `vld A,[B+d]` | `vmovdqu A,[B+d]` | `ldr qA,[B,#d]` |

---

## 4. Special sequences on x86-64

### 4.1 `MULH`/`MULHU`

`mulx` (BMI2) reads `rdx` implicitly. VM `a2` lives in `rdx`:

```asm
; mulhu A, B, C           (general case, A ≠ rdx)
mov   [rsp-8], rdx        ; save a2 (red zone)
mov   rdx, B
mulx  A, A, C             ; dest1 = dest2 → A receives the high half
mov   rdx, [rsp-8]        ; restore a2   (omitted if A = rdx)
```

Signed `MULH` uses one-operand `imul` with `rax`/`rdx`, saved and restored the same way.

### 4.2 `DIV`

```asm
; div A, B, C   (signed, 64-bit)
test  C, C
jz    trap_div_zero        ; #DE would also trap, but this keeps INT_MIN/-1 separate
cmp   C, -1
je    .neg                 ; INT64_MIN / -1 → INT64_MIN (wrap), any x / -1 = -x
mov   [rsp-8],  rax
mov   [rsp-16], rdx
mov   rax, B
cqo
idiv  C'                   ; C' = C, or the spilled copy if C was rax/rdx
mov   A, rax               ; via red zone if A ∈ {rax, rdx}
...restore rax/rdx except A...
jmp   .done
.neg: mov A, B ; neg A
.done:
```

Division is slow anyway (20–90 cycles), so the extra moves are negligible. An optimizing tier
assigns the operands to `rax`/`rdx` directly and drops the `-1` check if it can prove `C ≠ -1`.
Division by a constant is never lowered to `idiv` (see [06 §5](06-implementation-guide.md)).

### 4.3 `JMPT`

```asm
; jmpt A, [L0, L1, ..., Ln-1]       T = any host register other than A (e.g. rax, or rcx if A = rax)
cmp   A, n
jae   .after_table
mov   [rsp-16], T                   ; spill T into the translator red zone
lea   T, [rip + .tbl]               ; .tbl: n absolute 8-byte code addresses (relocated)
mov   T, qword ptr [T + A*8]
mov   [rsp-8], T                    ; park the target in the red zone
mov   T, [rsp-16]                   ; restore T: all VM registers are intact again
jmp   qword ptr [rsp-8]             ; memory-indirect jump
```

A JIT that places code below 2 GiB (`MAP_32BIT`) can instead use the single instruction
`jmp [.tbl + A*8]` with an absolute 32-bit table address. In practice the optimizing tier has
free registers after allocation, and the template tier's red-zone version is good enough for
switch statements.

### 4.4 `ACAS`

`lock cmpxchg` compares against `rax` implicitly. VM `rax` is `t0`. The translator swaps
through the red zone when `A ≠ rax`, which takes 4 extra moves. Producers that write CAS loops
can use `t0` as the expected-value register (`acas t0, [B], C`), and the sequence becomes just
`lock cmpxchg [B], C`.

### 4.5 Atomics summary

| VM | x86-64 | AArch64 (LSE) |
|----|--------|---------------|
| `ald.l.acq A,[B]` | `mov A,[B]` | `ldar A,[B]` |
| `ast.l.rel [B],A` | `mov [B],A` | `stlr A,[B]` |
| `ast.l.sc [B],A` | `xchg [B],A'` (A' = copy) | `stlr A,[B]` |
| `aadd.l A,[B],C` | `mov A,C; lock xadd [B],A` | `ldaddal C,A,[B]` |
| `axchg.l A,[B],C` | `mov A,C; xchg [B],A` | `swpal C,A,[B]` |
| `acas.l A,[B],C` | `lock cmpxchg [B],C` (see §4.4) | `casal A,C,[B]` |
| `fence.sc` | `mfence` (or `lock or [rsp],0`) | `dmb ish` |

---

## 5. Calls, frames, and returns

### 5.1 x86-64 native

```asm
; enter F, {s0, s1, s2}           k = 3 saved registers
push  rbx                          ; s0
push  rbp                          ; s1
push  r12                          ; s2
sub   rsp, F + pad                 ; pad: (8 + 8k + F + pad) % 16 == 0
                                   ; (if F + pad ≥ 4096: stack probe loop or __chkstk-style)
; ...
; ret
add   rsp, F + pad
pop   r12
pop   rbp
pop   rbx
ret
```

| VM | x86-64 |
|----|--------|
| `call f` | `call f` |
| `callr A` | `call A` (null → `#GP`/`SIGSEGV` at address 0 → `BAD_FNREF`) |
| `tcall f` | epilogue without `ret`, then `jmp f` |
| `hcall i` | `call [rip + import_i]`; then `mov rdi, rax` if it returns an integer |
| `argp A, d` | `lea A, [rsp + F + pad + 8k + 8 + d]` |
| `lfn A, f` | `lea A, [rip + f]` |
| `lga A, s` | `lea A, [rip + s]` (or a GOT load if the data is in another DSO) |

### 5.2 x86-64 sandbox

Saved registers and the return address go to `rsp` (control stack). The local frame comes from
`r15` (VM data stack):

```asm
; enter F, {s0, s1}
push  rbx
push  rbp
sub   rsp, 8                       ; control-stack alignment
sub   r15d, F                      ; VM sp (32-bit wrap; guard pages catch overflow)
; frames ≥ guard size: probe gs:[r15d + k·4096] for each page
; ...
; ret
add   r15d, F
add   rsp, 8
pop   rbp
pop   rbx
ret
```

```asm
; callr A          (fnref = function index + 1; table slot 0 is a stub that traps BAD_FNREF,
;                   so the null fnref needs no extra test)
cmp   A, qword ptr gs:[-CVM_VTB_NSLOTS]         ; number of functions + 1
jae   trap_bad_fnref
call  qword ptr gs:[A*8 - CVM_VTB_FTABLE]      ; no 67h: 64-bit address, VTB below region
```

### 5.3 AArch64 native

```asm
; enter F, {s0, s1}       (non-leaf)
stp   x29, x30, [sp, #-32]!
stp   x19, x20, [sp, #16]
mov   x29, sp                       ; optional: keeps the native unwinder and profiler happy
sub   sp, sp, #F
; ...
; ret
add   sp, sp, #F
ldp   x19, x20, [sp, #16]
ldp   x29, x30, [sp], #32
ret
```

Leaf functions (as reported by the verifier) skip saving `x29`/`x30`.

---

## 6. `POLL`

| Strategy | x86-64 | AArch64 | Trade-off |
|----------|--------|---------|-----------|
| Flag check | `cmp byte ptr [rip+poll], 0; jne .slow` | `ldrb w9,[x28,#POLL]; cbnz w9,.slow` | 2 instructions, no signal handling |
| Poll page | `test eax, dword ptr [rip+pollpage]` | `ldr wzr, [x27]` (`x27` = poll page) | 1 instruction; arming = `mprotect`; slow path via `SIGSEGV` |

Both are about as cheap as instructions get. A branch that is never taken, or a load that hits
L1, has near-zero cost in a loop.

---

## 7. Trap detection

| Trap | Detection |
|------|-----------|
| `MEM_FAULT` | `SIGSEGV`/`SIGBUS` with a faulting PC inside translated code, and an address in the region or a guard region |
| `STACK_OVERFLOW` | `SIGSEGV` on a stack guard page (handled on `sigaltstack`); explicit alloca-limit check |
| `DIV_ZERO` | explicit `test; jz` (x86 could rely on `#DE`, but the explicit check keeps the INT_MIN/-1 path simple); `cbz` on ARM |
| `UNREACHABLE` | `ud2` / `udf #0` → `SIGILL`, with the trap code taken from a side table keyed by PC |
| `USER` | `ud2` + side table, or `call cvm_trap` with the code in a register |
| `BAD_FNREF` | explicit check (sandbox) or a fault at address 0 (native null) |
| `OVERFLOW` | `jo`/`b.vs` to an out-of-line stub |
| `BOUNDS` | `cmp; jae` / `cmp; b.hs` / `bgeu` to an out-of-line stub |

The signal handler maps the host PC to "inside translated code?" with a sorted code-range table.
It then sets the thread's trap record and redirects the PC to the **trap exit stub**, which
restores the host `rsp` saved by the entry trampoline and returns to the embedder. No VM frames
are walked, because traps are abortive.

---

## 8. Other host ABIs

- **Windows x64:** arguments are passed in `rcx, rdx, r8, r9`. `rsi`, `rdi`, and
  `xmm6`–`xmm15` are callee-saved, and there is no red zone. The translator uses the **System V
  mapping internally** for VM-to-VM calls, because the VM ABI is private. Entry trampolines and
  `HCALL` thunks convert between the two (4 `mov`s, 32 bytes of shadow space, saving
  `xmm6`–`xmm15` at entry). Because Windows has no red zone, the translator must reserve the
  64-byte translator area explicitly in every `ENTER` (`sub rsp, F + 64 + pad`) and address it
  above `rsp`. GS holds the TEB on Windows, so the sandbox base needs another approach: a pinned
  register, with `s5` moving to memory as on Linux, plus a second "warm" register spilled to the
  VTB. Sandbox on Windows is therefore somewhat slower.
- **macOS AArch64:** the same as AAPCS64, except that `x18` is reserved, which the mapping does
  not use anyway. JIT code must be written using `MAP_JIT` with `pthread_jit_write_protect_np`
  toggling.
- **Apple x86-64 / BSDs:** System V. Some BSDs restrict GS-base use; fall back to a pinned
  base register as on Windows.
