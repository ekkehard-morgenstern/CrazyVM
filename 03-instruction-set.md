# 03 — Instruction Set Reference

Notation:

| Symbol | Meaning |
|--------|---------|
| `rA`, `rB`, `rC`, `rD` | integer registers selected by fields A, B, C, D |
| `vA` … | vector/FP registers selected by those fields |
| `sx(x)`, `zx(x)` | sign- / zero-extend to 64 bits |
| `lo32(x)` | low 32 bits of `x` |
| `M[ea]ₙ` | `n`-byte little-endian memory access at effective address `ea` |
| `EA(...)` | effective address per the active profile ([01-architecture.md §4](01-architecture.md)) |
| `PC` | address of the current instruction (for describing branches only; never visible) |
| `→ label` | branch target is `PC + 4 × offset` |

Assembly operand order is always **destination first**, matching the encoding (A is the
destination, except for stores and compares, where it is the first source).

---

## 1. Control (row 0x0)

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| 00 | `NOP` | J | `nop` | nothing; `imm24` must be 0 |
| 01 | `TRAP` | J | `trap code` | trap `USER` with 24-bit `code` |
| 02 | `POLL` | J | `poll` | safepoint; may trap `INTERRUPTED` ([01 §10](01-architecture.md)) |
| 03 | `CALL` | J | `call func` | call function index `imm24` (unsigned) |
| 04 | `CALLR` | R | `callr rA` | call the function referenced by `rA` |
| 05 | `TCALL` | J | `tcall func` | tail call function index `imm24` |
| 06 | `TCALLR` | R | `tcallr rA` | tail call through a function reference |
| 07 | `RET` | J | `ret` | tear down the frame (if entered) and return |
| 08 | `JMP` | J | `jmp label` | `PC += 4 × sx(imm24)` |
| 09 | `JMPT` | I + n | `jmpt rA, [l0, l1, ...]` | if `rA <u n`, jump to the `rA`-th table entry; else fall through to after the table |
| 0A | `HCALL` | J | `hcall import` | call host import `imm24` with the VM ABI |
| 0B | `ENTER` | J | `enter frame, {s…}` | set up the frame ([01 §7](01-architecture.md)) |
| 0C | `ALLOCA` | R | `alloca rA, rB` | `rA` = 16-aligned block of `rB` bytes from the alloca stack |
| 0D | `UNREACH` | J | `unreachable` | trap `UNREACHABLE` |
| 0E | `BRK` | J | `brk code` | debugger breakpoint; trap `BREAK` if no debugger is attached |
| 0F | `XOP` | J + 1 | — | extension escape ([02 §6](02-encoding.md)) |

Notes:

- `JMPT` encodes `n` in `imm16` (bits 16–31) and the index register in `A`. `B` must be 0.
  Each table entry is a signed 32-bit word offset relative to the `JMPT` instruction. Bounds
  handling is defined (out-of-range falls through), so switch statements need no separate
  range check. The default case is simply the code after the table.
- `CALL`/`CALLR`/`HCALL` are only valid in the *entered* frame state.
- `RET` and `TCALL*` restore `s0`–`s5` according to the `ENTER` mask, release any alloca
  memory, and restore `sp`.
- `CALLR` with a null fnref (`0`) always traps `BAD_FNREF`. In the sandbox a fnref is the
  function index + 1, and any value outside `[1, number of functions]` traps `BAD_FNREF`.

---

## 2. 64-bit integer ALU (row 0x1, format R, `imm12` = 0)

`rA = rB op rC`

| Op | Mnemonic | Operation |
|----|----------|-----------|
| 10 | `ADD` | `rB + rC` |
| 11 | `SUB` | `rB - rC` |
| 12 | `MUL` | low 64 bits of `rB × rC` |
| 13 | `MULH` | high 64 bits of signed 128-bit product |
| 14 | `MULHU` | high 64 bits of unsigned 128-bit product |
| 15 | `DIV` | signed division, truncating toward zero |
| 16 | `DIVU` | unsigned division |
| 17 | `REM` | signed remainder (sign follows the dividend) |
| 18 | `REMU` | unsigned remainder |
| 19 | `AND` | `rB & rC` |
| 1A | `OR` | `rB \| rC` |
| 1B | `XOR` | `rB ^ rC` |
| 1C | `SHL` | `rB << (rC & 63)` |
| 1D | `SHR` | logical `rB >> (rC & 63)` |
| 1E | `SAR` | arithmetic `rB >> (rC & 63)` |
| 1F | `ROR` | rotate right by `rC & 63` |

**Division edge cases (fully specified):**

| Case | `DIV`/`DIVU` result | `REM`/`REMU` result |
|------|---------------------|---------------------|
| divisor = 0 | trap `DIV_ZERO` | trap `DIV_ZERO` |
| `INT64_MIN / -1` (signed) | `INT64_MIN` | `0` |

This matches AArch64 and RISC-V, except that those hosts do not trap on a zero divisor
(translators add `cbz`/`beqz`). x86 traps natively on zero (`#DE` → `SIGFPE`) but faults on
`INT64_MIN/-1` too, so translators add a `-1` check (see [05-native-mapping.md §4.2](05-native-mapping.md)).

## 3. 32-bit integer ALU (row 0x2)

Same layout as row 1, with a `W` suffix (`ADDW`, `SUBW`, …). Operations use `lo32(rB)` and
`lo32(rC)`. The 32-bit result is **zero-extended** into `rA`. Shift counts are masked with `31`.
`MULHW`/`MULHUW` return the high 32 bits of the 64-bit product of the 32-bit operands,
zero-extended. The division edge case is `INT32_MIN / -1 = INT32_MIN`.

---

## 4. Immediate ALU and constants (row 0x3)

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| 30 | `ADDI` | I | `addi rA, rB, imm` | `rA = rB + sx(imm16)` |
| 31 | `ADDIW` | I | `addiw rA, rB, imm` | `rA = zx(lo32(rB + sx(imm16)))` |
| 32 | `MULI` | I | `muli rA, rB, imm` | `rA = rB × sx(imm16)` |
| 33 | `ANDI` | I | `andi rA, rB, imm` | `rA = rB & sx(imm16)` |
| 34 | `ORI` | I | `ori rA, rB, imm` | `rA = rB \| sx(imm16)` |
| 35 | `XORI` | I | `xori rA, rB, imm` | `rA = rB ^ sx(imm16)` |
| 36 | `SHLI` | I | `shli rA, rB, n` | `rA = rB << n` (`n` in 0–63, other imm bits 0) |
| 37 | `SHRI` | I | `shri rA, rB, n` | logical right shift |
| 38 | `SARI` | I | `sari rA, rB, n` | arithmetic right shift |
| 39 | `RORI` | I | `rori rA, rB, n` | rotate right |
| 3A | `SHLIW` | I | `shliw rA, rB, n` | 32-bit, `n` in 0–31, zero-extend |
| 3B | `SHRIW` | I | `shriw rA, rB, n` | 32-bit logical, zero-extend |
| 3C | `SARIW` | I | `sariw rA, rB, n` | 32-bit arithmetic, zero-extend |
| 3D | `LI` | IL | `li rA, imm` | `rA = sx(imm20)` (range ±512 K) |
| 3E | `LI32` | IL+1 | `li rA, imm32` | `rA = sx(lit32)`; `imm20` must be 0 |
| 3F | `LI64` | IL+2 | `li rA, imm64` | `rA = lit64`; `imm20` must be 0 |

The assembler picks the shortest of `LI`, `LI32`, or `LI64` for the `li` pseudo-instruction.

Note: `ANDI rA, rB, 0xFF` is a zero-extension from 8 bits. Larger masks such as `0xFFFF` do not
fit in a sign-extended `imm16`. Use `EXT zext16` for those.

---

## 5. Compare, select, move, bit operations (row 0x4)

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| 40 | `MOV` | R | `mov rA, rB` | `rA = rB` (`rB` may be `sp`) |
| 41 | `NEG` | R | `neg rA, rB` | `rA = -rB` |
| 42 | `NOT` | R | `not rA, rB` | `rA = ~rB` |
| 43 | `SEQ` | R | `seq rA, rB, rC` | `rA = (rB == rC) ? 1 : 0` |
| 44 | `SNE` | R | `sne rA, rB, rC` | `rA = (rB != rC)` |
| 45 | `SLT` | R | `slt rA, rB, rC` | signed `<` |
| 46 | `SLTU` | R | `sltu rA, rB, rC` | unsigned `<` |
| 47 | `SLE` | R | `sle rA, rB, rC` | signed `≤` |
| 48 | `SLEU` | R | `sleu rA, rB, rC` | unsigned `≤` |
| 49 | `CSEL` | R4 | `csel rA, rB, rC, rD` | `rA = (rB != 0) ? rC : rD` |
| 4A | `MIN` | R | `min rA, rB, rC` | signed minimum |
| 4B | `MAX` | R | `max rA, rB, rC` | signed maximum |
| 4C | `MINU` | R | `minu rA, rB, rC` | unsigned minimum |
| 4D | `MAXU` | R | `maxu rA, rB, rC` | unsigned maximum |
| 4E | `EXT` | R | `sext8 rA, rB` … | sign/zero-extension, sub-op in `imm12` ([02 §5.1](02-encoding.md)) |
| 4F | `BITOP` | R | `clz rA, rB` … | bit counting and reversal ([02 §5.2](02-encoding.md)) |

The pseudo-instructions `sgt`, `sge`, `sgtu`, and `sgeu` are assembled as `SLT`/`SLE`/… with
the operands swapped.

### 5.1 Extra integer operations (row 0xE)

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| E0 | `SEQI` | I | `seqi rA, rB, imm` | `rA = (rB == sx(imm16))` |
| E1 | `SNEI` | I | `snei rA, rB, imm` | `rA = (rB != sx(imm16))` |
| E2 | `SLTI` | I | `slti rA, rB, imm` | signed `rB < sx(imm16)` |
| E3 | `SLTUI` | I | `sltui rA, rB, imm` | unsigned `rB < sx(imm16)` |
| E4 | `SGTI` | I | `sgti rA, rB, imm` | signed `rB > sx(imm16)` |
| E5 | `SGTUI` | I | `sgtui rA, rB, imm` | unsigned `rB > sx(imm16)` |
| E6 | `ANDN` | R | `andn rA, rB, rC` | `rA = rB & ~rC` |
| E7 | `MADD` | R4 | `madd rA, rB, rC, rD` | `rA = rB × rC + rD` |
| E8 | `MSUB` | R4 | `msub rA, rB, rC, rD` | `rA = rD − rB × rC` |
| E9 | `ADDT` | R | `addt rA, rB, rC` | `rA = rB + rC`; trap `OVERFLOW` on signed overflow |
| EA | `SUBT` | R | `subt rA, rB, rC` | `rA = rB − rC`; trap on signed overflow |
| EB | `MULT` | R | `mult rA, rB, rC` | `rA = rB × rC`; trap on signed overflow |
| EC | `CHK` | R | `chk rA, rB` | bounds check: trap `BOUNDS` unless `rA < rB` (unsigned); writes nothing |

For the trapping forms, `rA` is unchanged when the trap occurs. That does not matter, because
traps are abortive.

`CHK` is the bounds check of languages with checked indexing: `chk i, len` before an access at
index `i`. A negative index is a huge unsigned number, so one unsigned compare covers both ends.
A range `a ≤ b ≤ len`, as for a slice, takes two checks against `len + 1` and `b + 1`.

---

## 6. Branches (row 0x5)

### 6.1 Register-register (format I, `imm16` = offset)

| Op | Mnemonic | Assembly | Taken if |
|----|----------|----------|----------|
| 50 | `BEQ` | `beq rA, rB, label` | `rA == rB` |
| 51 | `BNE` | `bne rA, rB, label` | `rA != rB` |
| 52 | `BLT` | `blt rA, rB, label` | signed `rA < rB` |
| 53 | `BGE` | `bge rA, rB, label` | signed `rA ≥ rB` |
| 54 | `BLTU` | `bltu rA, rB, label` | unsigned `rA < rB` |
| 55 | `BGEU` | `bgeu rA, rB, label` | unsigned `rA ≥ rB` |

`bgt`, `ble`, `bgtu`, and `bleu` are pseudo-instructions that swap the operands.

### 6.2 Register-immediate (format BI)

| Op | Mnemonic | Assembly | Taken if |
|----|----------|----------|----------|
| 56 | `BEQI` | `beqi rA, imm, label` | `rA == sx(imm8)` |
| 57 | `BNEI` | `bnei rA, imm, label` | `rA != sx(imm8)` |
| 58 | `BLTI` | `blti rA, imm, label` | signed `rA < sx(imm8)` |
| 59 | `BLEI` | `blei rA, imm, label` | signed `rA ≤ sx(imm8)` |
| 5A | `BGTI` | `bgti rA, imm, label` | signed `rA > sx(imm8)` |
| 5B | `BGEI` | `bgei rA, imm, label` | signed `rA ≥ sx(imm8)` |
| 5C | `BLTUI` | `bltui rA, imm, label` | unsigned `rA < zx(imm8)` (imm 0–255) |
| 5D | `BGEUI` | `bgeui rA, imm, label` | unsigned `rA ≥ zx(imm8)` |

Pseudo-instructions: `bz rA, label` = `beqi rA, 0, label`, and `bnz rA, label` = `bnei rA, 0, label`.

### 6.3 Bit test (format BB)

| Op | Mnemonic | Assembly | Taken if |
|----|----------|----------|----------|
| 5E | `BBS` | `bbs rA, bit, label` | bit `bit` of `rA` is 1 |
| 5F | `BBC` | `bbc rA, bit, label` | bit `bit` of `rA` is 0 |

`bbs rA, 63, label` is the cheapest "branch if negative". It is `tbnz` on AArch64 and
`test`/`bt` + `jcc` on x86.

---

## 7. Loads and address computation (row 0x6)

### 7.1 Base + displacement (format I)

`rA = ext(M[EA(rB + sx(imm16))]ₙ)`

| Op | Mnemonic | Size | Extension |
|----|----------|------|-----------|
| 60 | `LD8U` | 1 | zero |
| 61 | `LD8S` | 1 | sign |
| 62 | `LD16U` | 2 | zero |
| 63 | `LD16S` | 2 | sign |
| 64 | `LD32U` | 4 | zero |
| 65 | `LD32S` | 4 | sign |
| 66 | `LD64` | 8 | — |

Assembly: `ld64 rA, [rB + disp]`, `ld8u rA, [rB]`, and so on.

### 7.2 Load pair (format R)

| Op | Mnemonic | Assembly | Semantics |
|----|----------|----------|-----------|
| 67 | `LDP` | `ldp rA, rC, [rB + disp]` | `rA = M[EA(rB + 8×sx(imm12))]₈; rC = M[… + 8]₈` |

`A` and `C` must be different registers. `disp` is a multiple of 8 in the range ±16 KiB. This
maps to AArch64 `ldp` and to two `mov`s on x86.

### 7.3 Indexed (format X)

`rA = ext(M[EA(rB + (rC << s) + sx(disp10))]ₙ)`, with `s` ∈ {0,1,2,3} (×1, ×2, ×4, ×8).

| Op | Mnemonic | Size | Extension |
|----|----------|------|-----------|
| 68 | `LDX8U` | 1 | zero |
| 69 | `LDX8S` | 1 | sign |
| 6A | `LDX16U` | 2 | zero |
| 6B | `LDX16S` | 2 | sign |
| 6C | `LDX32U` | 4 | zero |
| 6D | `LDX32S` | 4 | sign |
| 6E | `LDX64` | 8 | — |
| 6F | `LEAX` | — | `rA = rB + (rC << s) + sx(disp10)` (no memory access, full 64-bit arithmetic) |

Assembly: `ldx64 rA, [rB + rC<<3 + 16]`. This is **exactly the x86 SIB addressing mode** and
lowers to a single instruction there. On AArch64 it is `ldr x, [xB, xC, lsl #3]` when
`disp = 0` and the scale matches the access size, and two instructions otherwise.

---

## 8. Stores and memory utilities (row 0x7)

### 8.1 Stores

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| 70 | `ST8` | I | `st8 [rB + disp], rA` | `M[EA(rB + sx(imm16))]₁ = lo8(rA)` |
| 71 | `ST16` | I | `st16 [rB + disp], rA` | 2 bytes |
| 72 | `ST32` | I | `st32 [rB + disp], rA` | 4 bytes |
| 73 | `ST64` | I | `st64 [rB + disp], rA` | 8 bytes |
| 74 | `STX8` | X | `stx8 [rB + rC<<s + d], rA` | indexed |
| 75 | `STX16` | X | `stx16 …` | |
| 76 | `STX32` | X | `stx32 …` | |
| 77 | `STX64` | X | `stx64 …` | |
| 78 | `STP` | R | `stp [rB + disp], rA, rC` | pair store, `disp = 8×sx(imm12)` |

### 8.2 Utilities

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| 79 | `PREFETCH` | I | `prefetch.r1 [rB + disp]` | hint in field `A`: 0 = `.r1` (read, L1), 1 = `.r2` (read, L2), 2 = `.w` (write), 3 = `.nt` (non-temporal); never traps |
| 7A | `MCOPY` | R | `mcopy rA, rB, rC` | `memmove(dst = rA, src = rB, len = rC)` |
| 7B | `MFILL` | R | `mfill rA, rB, rC` | `memset(dst = rA, byte = lo8(rB), len = rC)` |
| 7C | `LFN` | IL | `lfn rA, func` | `rA` = function reference for function index `imm20` |
| 7D | `LGA` | IL | `lga rA, symbol` | `rA` = address of data symbol `imm20` |
| 7E | `ARGP` | I | `argp rA, disp` | `rA` = address of the caller's outgoing argument area + `sx(imm16)`; `B` = 0 |

`MCOPY` and `MFILL` are not atomic, may perform their accesses in any order and any width, and
trap `MEM_FAULT` partway through if a page is inaccessible. Every byte of both ranges counts as
accessed, even when `rA == rB`. In the sandbox, a range that wraps around the end of the region
traps before any byte is written ([01 §4.3](01-architecture.md)). They exist so translators can emit
`rep movsb` (fast on modern x86 with ERMSB/FSRM), an inline loop, or a call to the host's tuned
`memmove`, whichever is best for the target.

---

## 9. Atomics (row 0x8, format M)

`sz`: 0 = 1 byte, 1 = 2, 2 = 4, 3 = 8. `ord`: 0 = relaxed, 1 = acquire, 2 = release,
3 = seq_cst. The address is `EA(rB)` (no displacement) and must be aligned to `sz`.

| Op | Mnemonic | Assembly | Semantics (atomically) |
|----|----------|----------|------------------------|
| 80 | `ALD` | `ald.l.acq rA, [rB]` | `rA = zx(M[rB])` |
| 81 | `AST` | `ast.l.rel [rB], rA` | `M[rB] = rA` |
| 82 | `AXCHG` | `axchg.l rA, [rB], rC` | `rA = M[rB]; M[rB] = rC` |
| 83 | `ACAS` | `acas.l rA, [rB], rC` | `old = M[rB]; if old == rA then M[rB] = rC; rA = old` |
| 84 | `AADD` | `aadd.l rA, [rB], rC` | `rA = M[rB]; M[rB] += rC` |
| 85 | `AAND` | `aand.l rA, [rB], rC` | fetch-and |
| 86 | `AOR` | `aor.l rA, [rB], rC` | fetch-or |
| 87 | `AXOR` | `axor.l rA, [rB], rC` | fetch-xor |
| 88 | `FENCE` | `fence.sc` | memory fence of order `ord`; `A`, `B`, `C`, `sz` = 0 |
| 89 | `WAIT` | `wait rA, [rB], rC, rD` | if `M[rB]₄ == lo32(rC)`, block until notified or `rD` ns pass (`rD` < 0, e.g. −1: forever). `rA` = 0 woken, 1 value mismatch, 2 timeout. `rB` must be 4-byte aligned (else `MISALIGNED_ATOMIC`), also for `NOTIFY` |
| 8A | `NOTIFY` | `notify rA, [rB], rC` | wake up to `rC` waiters on `rB`; `rA` = number woken |

`ACAS` returns the old value. Success is tested with `beq rA, rExpected`, so the producer keeps
a copy of the expected value. The assembler suffixes are `.b .h .w .l` for size and
`.rlx .acq .rel .sc` for ordering (default `.sc`).

---

## 10. Scalar floating point (rows 0x9 = `.D`, 0xA = `.S`)

All operands are `v` registers (low lane) unless noted. Format R, `imm12` = 0 unless noted.

| Low nibble | Mnemonic | Assembly | Semantics |
|-----------|----------|----------|-----------|
| 0 | `FADD` | `fadd.d vA, vB, vC` | `vB + vC` |
| 1 | `FSUB` | `fsub.d vA, vB, vC` | `vB − vC` |
| 2 | `FMUL` | `fmul.d vA, vB, vC` | `vB × vC` |
| 3 | `FDIV` | `fdiv.d vA, vB, vC` | `vB ÷ vC` |
| 4 | `FSQRT` | `fsqrt.d vA, vB` | `√vB` |
| 5 | `FMIN` | `fmin.d vA, vB, vC` | IEEE 754-2019 `minimum` (NaN-propagating, −0 < +0) |
| 6 | `FMAX` | `fmax.d vA, vB, vC` | IEEE 754-2019 `maximum` |
| 7 | `FMADD` | `fmadd.d vA, vB, vC, vD` | **fused** `vB × vC + vD` (R4) |
| 8 | `FNEG` | `fneg.d vA, vB` | flip the sign bit |
| 9 | `FABS` | `fabs.d vA, vB` | clear the sign bit |
| A | `FEQ` | `feq.d rA, vB, vC` | **GPR** `rA = (vB == vC)` (false if either is NaN) |
| B | `FLT` | `flt.d rA, vB, vC` | GPR `rA = (vB < vC)` |
| C | `FLE` | `fle.d rA, vB, vC` | GPR `rA = (vB ≤ vC)` |
| D | `FMOV` | `fmov.d vA, vB` | copy |
| E | `FROUND` | `fround.d.floor vA, vB` | round to an integral value, mode in `imm12` |
| F | `FSGNJ` | `fsgnj.d vA, vB, vC` | magnitude of `vB`, sign of `vC` (copysign) |

FP branches are done by comparing into a GPR and then using `bnz`/`bz`. Translators fuse
`flt.d t0, v1, v2; bnz t0, L` into `ucomisd; ja` or `fcmp; b.mi`, without materializing `t0`
if it is dead afterward.

### 10.1 FP memory, conversion, and constants (row 0xB)

| Op | Mnemonic | Fmt | Assembly | Semantics |
|----|----------|-----|----------|-----------|
| B0 | `FLD.S` | I | `fld.s vA, [rB + disp]` | load f32 into the low lane |
| B1 | `FLD.D` | I | `fld.d vA, [rB + disp]` | load f64 |
| B2 | `FST.S` | I | `fst.s [rB + disp], vA` | store f32 |
| B3 | `FST.D` | I | `fst.d [rB + disp], vA` | store f64 |
| B4 | `FLDX.S` | X | `fldx.s vA, [rB + rC<<s + d]` | indexed |
| B5 | `FLDX.D` | X | `fldx.d …` | |
| B6 | `FSTX.S` | X | `fstx.s …` | |
| B7 | `FSTX.D` | X | `fstx.d …` | |
| B8 | `VLD` | I | `vld vA, [rB + disp]` | load 128 bits (unaligned allowed) |
| B9 | `VST` | I | `vst [rB + disp], vA` | store 128 bits |
| BA | `CVT` | R | `cvt.d.l v1, a0` … | conversions ([02 §5.3](02-encoding.md)) |
| BB | `FMVG` | R | `fmvg.d rA, vB` | GPR ← FP bits |
| BC | `FMVF` | R | `fmvf.d vA, rB` | FP ← GPR bits |
| BD | `FLI.D` | I+2 | `fli.d vA, 3.14159` | f64 literal; `B` and `imm16` = 0 |
| BE | `FLI.S` | I+1 | `fli.s vA, 1.5` | f32 literal |

---

## 11. Vectors (rows 0xC, 0xD; 128-bit)

Lane type `T` is in `imm12` bits 0–2 ([02 §5.6](02-encoding.md)). Assembly suffixes: `.b .h .w .l .s .d`.

### 11.1 Lane-wise arithmetic (row C)

| Op | Mnemonic | Valid `T` | Semantics, per lane |
|----|----------|-----------|---------------------|
| C0 | `VADD` | all | `vB + vC` (integers wrap) |
| C1 | `VSUB` | all | `vB − vC` |
| C2 | `VMUL` | h, w, s, d | `vB × vC` (`.l` is excluded: there is no SSE equivalent) |
| C3 | `VAND` | any (ignored) | bitwise |
| C4 | `VOR` | any | bitwise |
| C5 | `VXOR` | any | bitwise |
| C6 | `VANDN` | any | `vB & ~vC` |
| C7 | `VMIN` | b, h, w, s, d | signed / IEEE `minimum` |
| C8 | `VMAX` | b, h, w, s, d | signed / IEEE `maximum` |
| C9 | `VMINU` | b, h, w | unsigned |
| CA | `VMAXU` | b, h, w | unsigned |
| CB | `VCMPEQ` | all | lane = all-ones if equal, else 0 |
| CC | `VCMPLT` | all | signed / ordered FP less-than mask |
| CD | `VCMPLTU` | b, h, w, l | unsigned less-than mask |
| CE | `VSHLI` | h, w, l | shift left by `imm12` bits 3–8 |
| CF | `VSHRI` | h, w, l | shift right by bits 3–8; bit 9 = 1: arithmetic (mnemonic `vsari`) |

### 11.2 Data movement and specials (row D)

| Op | Mnemonic | Assembly | Semantics |
|----|----------|----------|-----------|
| D0 | `VSPLAT` | `vsplat.w vA, rB` | broadcast the low lane of GPR `rB` (for f types: bits of `rB`) |
| D1 | `VEXTRACT` | `vextract.w rA, vB, idx` | GPR `rA` = zero-extended lane `idx` (bits 3–6) |
| D2 | `VINSERT` | `vinsert.w vA, rB, idx` | replace lane `idx` of `vA` with `rB` |
| D3 | `VPERM` | `vperm vA, vB, vC` | byte shuffle: `vA[i] = vC[i] < 16 ? vB[vC[i]] : 0` |
| D4 | `VSEL` | `vsel vA, vB, vC, vD` | bitwise select: `(vB & vD) \| (vC & ~vD)` (R4) |
| D5 | `VFMA` | `vfma.s vA, vB, vC, vD` | fused `vB × vC + vD` per lane (R4, `T` in `imm8`) |
| D6 | `VDIV` | `vdiv.d vA, vB, vC` | FP only |
| D7 | `VSQRT` | `vsqrt.s vA, vB` | FP only |
| D8 | `VNEG` | `vneg.w vA, vB` | |
| D9 | `VABS` | `vabs.w vA, vB` | |
| DA | `VREDUCE` | `vreduce.add.w rA, vB` | horizontal reduction into GPR (integer) or lane 0 of `vA` (FP); op in bits 3–4: 0 add, 1 min, 2 max, 3 minu |
| DB | `VMOVMSK` | `vmovmsk.b rA, vB` | GPR bit `i` = top bit of lane `i` |
| DC | `VCVT` | `vcvt.itof.w vA, vB` | lane-wise convert; the lane type is the **source** type. Bits 3–4: 0 `vcvt.itof` (`.w` i32→f32, `.l` i64→f64), 1 `vcvt.ftoi` (`.s` f32→i32, `.d` f64→i64, truncating, unspecified value if out of range), 2 `vcvt.ftois` (the same, saturating, NaN → 0) |
| DD | `VZIP` | `vzip.lo.b vA, vB, vC` | interleave; bits 3–4: 0 `vzip.lo`, 1 `vzip.hi`, 2 `vunzip.even`, 3 `vunzip.odd` |
| DE | `VLI` | `vli vA, 0x…` | 128-bit literal (4 literal words) |
| DF | `VMOV` | `vmov vA, vB` | 128-bit copy |

Design notes:

- `VPERM`'s out-of-range rule (index ≥ 16 gives 0) matches AArch64 `tbl`. On x86, `pshufb`
  zeroes only when bit 7 is set, so translators first emit `paddusb idx, [0x70 × 16]`, which
  saturates every index ≥ 16 into the range with bit 7 set. If the index vector is a literal,
  the translator fixes it up at load time instead.
- `VMOVMSK` is one instruction on x86 (`pmovmskb`, `movmskps`, `movmskpd`). On AArch64 it is a
  short `ushr`/`usra`/`addv` or `shrn` sequence. It is included because string and parsing code
  depends on it heavily.
- `VREDUCE` with an integer lane type writes the lane-width result **zero-extended** into `rA`
  (like `VEXTRACT`); sums wrap at the lane width. With an FP lane type the result goes to lane 0
  of `vA`, and the other bits become zero. FP sums are evaluated **pairwise**:
  `(l0 + l1) + (l2 + l3)` for `.s`, `l0 + l1` for `.d`, which matches `haddps`/`faddp`. For FP lanes,
  `minu` behaves like `min`.
- A 256-bit extension is reserved in `XOP` space. The 128-bit baseline maps to SSE4.1, NEON, and
  RVV (VLEN ≥ 128) without exceptions.

---

## 12. Summary of the verifier's per-instruction rules

- Reserved fields and reserved opcodes are zero or absent. Row `F` never appears.
- `sp` (`r15`) is never a destination, except implicitly in `ENTER`/`RET`/`TCALL`.
- `s0`–`s5` are only written in the *entered* state and only if they are in the `ENTER` mask.
- `CALL`/`CALLR`/`HCALL` only appear in the *entered* state.
- `sp`-based loads and stores only appear in the *entered* state, and their static displacement
  range stays within `[0, frame)`. Indexed accesses with base `sp` are allowed and unchecked.
- Branch targets are instruction starts (not literal words) within the same function.
- `CALL`/`TCALL`/`LFN` indices are < the number of functions, `HCALL` indices < the number of
  imports, and `LGA` indices < the number of data symbols.
- Shift-immediate fields are within the operand width. Lane types are valid for the instruction.
- Every path through a function ends in a terminator (no falling off the end).
- All `ENTER` instructions of a function (on different paths) have the same frame size and
  save mask, so the frame layout is a per-function constant.
- `LDP` has two different destination registers.
- A direct `CALL` to a function with stack arguments needs a frame at least as large as the
  callee's stack-argument area. `TCALL` to such a function is rejected (§6.3 of 01).
- `XOP` is rejected until an extension is specified, and so is a module whose `extensions`
  field names an extension the runtime does not implement.
- Unreachable instructions are checked for valid encoding only. They have no frame state, so
  translators must not translate them (or must replace them with a trap).
