# 02 — Instruction Encoding

## 1. Principles

1. **Every instruction starts with one 32-bit little-endian word.** A few instructions are
   followed by 1–4 **literal words**. The total length is always known from the first word, and
   in all but one case (`JMPT`) from the opcode alone.
2. **The opcode is the low byte.** An interpreter dispatches with `movzx ecx, al; jmp [tbl+rcx*8]`.
3. **Register fields are 4-bit nibbles at fixed positions.** `A` is always bits 8–11, `B` always
   12–15, and `C` always 16–19. A field means the same thing in every format that has it.
4. **Immediates always occupy the topmost bits.** Every signed immediate is extracted with *one*
   arithmetic right shift of the whole word, and every unsigned one with one logical right shift.
   No masking and no sign-extension tricks are needed.
5. **There is no secondary decode on hot paths.** Common operations have their own opcodes.
   Condition codes for branches are part of the opcode, not a field. Rare operations (bit
   counting, conversions) share an opcode and use a *sub-op* in the immediate field. An
   interpreter can remove that secondary decode with predecoding
   ([06-implementation-guide.md §3](06-implementation-guide.md)).
6. **Reserved bits must be zero.** The verifier rejects nonzero reserved bits, so they stay
   available for future extensions.

---

## 2. Formats

```
 bit  31 30 29 28 27 26 25 24 23 22 21 20 19 18 17 16 15 14 13 12 11 10  9  8  7 ... 0
     ┌───────────────────────────────────┬───────────┬───────────┬───────────┬────────┐
 R   │              imm12                │     C     │     B     │     A     │   op   │
     ├───────────────────────┬───────────┼───────────┼───────────┼───────────┼────────┤
 R4  │         imm8          │     D     │     C     │     B     │     A     │   op   │
     ├───────────────────────┴───────────┴───────────┼───────────┼───────────┼────────┤
 I   │                    imm16                      │     B     │     A     │   op   │
     ├───────────────────────────────────────────────┴───────────┼───────────┼────────┤
 IL  │                          imm20                            │     A     │   op   │
     ├───────────────────────────────────────────────────────────┴───────────┼────────┤
 J   │                                imm24                                  │   op   │
     ├───────────────────────────────────┬───────────────────────┬───────────┼────────┤
 BI  │              off12                │         imm8          │     A     │   op   │
     ├───────────────────────────────────┼─────┬─────────────────┼───────────┼────────┤
 BB  │              off12                │ 0 0 │      bit6       │     A     │   op   │
     ├─────────────────────────────┬─────┼─────┴─────┬───────────┼───────────┼────────┤
 X   │           disp10            │  s  │     C     │     B     │     A     │   op   │
     ├───────────────────────┬─────┼─────┼───────────┼───────────┼───────────┼────────┤
 M   │       0 (reserved)    │ ord │ sz  │     C     │     B     │     A     │   op   │
     └───────────────────────┴─────┴─────┴───────────┴───────────┴───────────┴────────┘
```

`B`-format branches (reg-reg compare) use the **I** layout, with `imm16` as the branch offset.

| Format | Used by | Immediate extraction (C, `w` = `int32_t` word) |
|--------|---------|------------------------------------------------|
| R | reg-reg ALU, compare-set, FP, vector | `imm12 = w >> 20` (arith.) |
| R4 | `CSEL`, `MADD`, `FMADD`, `VSEL`, `WAIT` | `D = (w >> 20) & 15`, `imm8 = w >> 24` |
| I | imm ALU, loads/stores with disp, reg-reg branches | `imm16 = w >> 16` |
| IL | `LI`, `LFN`, `LGA` | `imm20 = w >> 12` (arith. for `LI`, logical for indices) |
| J | `JMP`, `CALL`, `TCALL`, `HCALL`, `ENTER`, `TRAP` | `imm24 = w >> 8` |
| BI | compare-with-immediate branches | `off12 = w >> 20`, `imm8 = (int8_t)(w >> 12)` |
| BB | bit-test branches | `off12 = w >> 20`, `bit = (w >> 12) & 63` |
| X | indexed loads/stores, `LEAX` | `disp10 = w >> 22`, `s = (w >> 20) & 3` |
| M | atomics | `sz = (w >> 20) & 3`, `ord = (w >> 22) & 3` |

Field extraction for registers is the same everywhere:

```c
A = (w >>  8) & 15;
B = (w >> 12) & 15;
C = (w >> 16) & 15;
```

> **Tip for interpreter writers:** keep the register file as `uint64_t regs[16]` and compute
> byte offsets with `(w >> 5) & 0x78` for `A` (that is `A*8`), `(w >> 9) & 0x78` for `B`, and
> `(w >> 13) & 0x78` for `C`. This saves the scaling step on hosts without scaled addressing.
> On x86 the scale is free, so either form works.

### 2.1 Branch offsets

All branch offsets count **32-bit words** and are relative to **the address of the branch
instruction itself** (not the next instruction). An offset of 0 is an infinite loop (valid, and
`POLL`-free, so producers should avoid it).

| Format | Offset bits | Range |
|--------|-------------|-------|
| I (`BEQ`…) | 16 | ±32 K words = ±128 KiB |
| BI, BB | 12 | ±2 K words = ±8 KiB |
| J (`JMP`) | 24 | ±8 M words = ±32 MiB |
| `JMPT` entries | 32 | whole function |

A function may be at most **4 M words (16 MiB)** long, so `JMP` can always reach any point in
it. Assemblers relax out-of-range short branches into an inverted branch over a `JMP`.

### 2.2 `ENTER` immediate layout

```
 31                                  14 13         8 7        0
┌──────────────────────────────────────┬────────────┬──────────┐
│        frame / 16   (18 bits)        │ save mask  │  0x0B    │
└──────────────────────────────────────┴────────────┴──────────┘
  save mask bit i = 1  ⇔  s_i (r9+i) is saved,  i = 0..5
  maximum frame: (2^18 − 1) × 16 B ≈ 4 MiB
```

### 2.3 Literal words

| Instruction | Literal words | Meaning |
|-------------|---------------|---------|
| `LI32` | 1 | 32-bit value, sign-extended |
| `LI64` | 2 | 64-bit value, low word first |
| `FLI.S` | 1 | binary32 bit pattern |
| `FLI.D` | 2 | binary64 bit pattern, low word first |
| `VLI` | 4 | 128-bit value, least significant word first |
| `JMPT` | `n` (= `imm16` of the first word) | signed 32-bit word offsets, relative to the `JMPT` instruction |

Literal words are **never** valid branch targets (the verifier checks this). A disassembler can
therefore decode linearly from the start of any function.

---

## 3. Opcode map

Rows are the high nibble of the opcode and columns the low nibble. Each opcode's format is in
[03-instruction-set.md](03-instruction-set.md). `—` is reserved (verifier rejects it).

|      | x0 | x1 | x2 | x3 | x4 | x5 | x6 | x7 | x8 | x9 | xA | xB | xC | xD | xE | xF |
|------|----|----|----|----|----|----|----|----|----|----|----|----|----|----|----|----|
| **0x** | NOP | TRAP | POLL | CALL | CALLR | TCALL | TCALLR | RET | JMP | JMPT | HCALL | ENTER | ALLOCA | UNREACH | BRK | XOP |
| **1x** | ADD | SUB | MUL | MULH | MULHU | DIV | DIVU | REM | REMU | AND | OR | XOR | SHL | SHR | SAR | ROR |
| **2x** | ADDW | SUBW | MULW | MULHW | MULHUW | DIVW | DIVUW | REMW | REMUW | ANDW | ORW | XORW | SHLW | SHRW | SARW | RORW |
| **3x** | ADDI | ADDIW | MULI | ANDI | ORI | XORI | SHLI | SHRI | SARI | RORI | SHLIW | SHRIW | SARIW | LI | LI32 | LI64 |
| **4x** | MOV | NEG | NOT | SEQ | SNE | SLT | SLTU | SLE | SLEU | CSEL | MIN | MAX | MINU | MAXU | EXT | BITOP |
| **5x** | BEQ | BNE | BLT | BGE | BLTU | BGEU | BEQI | BNEI | BLTI | BLEI | BGTI | BGEI | BLTUI | BGEUI | BBS | BBC |
| **6x** | LD8U | LD8S | LD16U | LD16S | LD32U | LD32S | LD64 | LDP | LDX8U | LDX8S | LDX16U | LDX16S | LDX32U | LDX32S | LDX64 | LEAX |
| **7x** | ST8 | ST16 | ST32 | ST64 | STX8 | STX16 | STX32 | STX64 | STP | PREFETCH | MCOPY | MFILL | LFN | LGA | ARGP | — |
| **8x** | ALD | AST | AXCHG | ACAS | AADD | AAND | AOR | AXOR | FENCE | WAIT | NOTIFY | — | — | — | — | — |
| **9x** | FADD.D | FSUB.D | FMUL.D | FDIV.D | FSQRT.D | FMIN.D | FMAX.D | FMADD.D | FNEG.D | FABS.D | FEQ.D | FLT.D | FLE.D | FMOV.D | FROUND.D | FSGNJ.D |
| **Ax** | FADD.S | FSUB.S | FMUL.S | FDIV.S | FSQRT.S | FMIN.S | FMAX.S | FMADD.S | FNEG.S | FABS.S | FEQ.S | FLT.S | FLE.S | FMOV.S | FROUND.S | FSGNJ.S |
| **Bx** | FLD.S | FLD.D | FST.S | FST.D | FLDX.S | FLDX.D | FSTX.S | FSTX.D | VLD | VST | CVT | FMVG | FMVF | FLI.D | FLI.S | — |
| **Cx** | VADD | VSUB | VMUL | VAND | VOR | VXOR | VANDN | VMIN | VMAX | VMINU | VMAXU | VCMPEQ | VCMPLT | VCMPLTU | VSHLI | VSHRI |
| **Dx** | VSPLAT | VEXTRACT | VINSERT | VPERM | VSEL | VFMA | VDIV | VSQRT | VNEG | VABS | VREDUCE | VMOVMSK | VCVT | VZIP | VLI | VMOV |
| **Ex** | SEQI | SNEI | SLTI | SLTUI | SGTI | SGTUI | ANDN | MADD | MSUB | ADDT | SUBT | MULT | CHK | — | — | — |
| **Fx** | *implementation-private (never valid in modules)* ||||||||||||||||

### 3.1 How the map is organized

- **Row 1 and row 2 mirror each other** (64-bit and 32-bit ALU). An interpreter can share
  handler code by generating both rows from one template with a width parameter.
- **Row 5 contains only branches**, so `(op & 0xF0) == 0x50` identifies a conditional branch.
  Together with `JMP`, `JMPT`, `RET`, `TCALL*`, `TRAP`, and `UNREACH` from row 0, these are the
  basic-block terminators.
- **Rows 6–8 contain every integer memory access** (plain loads, plain stores, atomics), so
  `(unsigned)((op >> 4) - 6) < 3` is a quick "may access memory" test. The exceptions are
  `LEAX`, `LFN`, `LGA`, and `ARGP`, which only compute values, and the FP/vector loads and stores
  in row B.
- **Row F is never valid in a module.** Implementations use it internally for
  *superinstructions* and specialized handlers produced by predecoding
  ([06-implementation-guide.md §3.3](06-implementation-guide.md)).

---

## 4. Instruction length

```c
static inline unsigned cvm_insn_words(uint32_t w) {
    switch (w & 0xFF) {
    case 0x3E: /* LI32  */ case 0xBE: /* FLI.S */ return 2;
    case 0x0F: /* XOP   */                        return 2;
    case 0x3F: /* LI64  */ case 0xBD: /* FLI.D */ return 3;
    case 0xDE: /* VLI   */                        return 5;
    case 0x09: /* JMPT  */                        return 1 + (w >> 16);
    default:                                      return 1;
    }
}
```

Reserved and private opcodes have no valid length. The reference implementation derives this
function from `include/cvm/opcodes.def`, and returns 0 for them.

`JMPT` with `n = 0` is valid. It always falls through (a "jump table" with only a default case).

---

## 5. Sub-op tables

Sub-ops are stored in `imm12` (R format) as an unsigned value.

### 5.1 `EXT` (0x4E): `rA = ext(rB)`

| Sub-op | Mnemonic | Operation |
|--------|----------|-----------|
| 0 | `sext8` | sign-extend bits 0–7 |
| 1 | `sext16` | sign-extend bits 0–15 |
| 2 | `sext32` | sign-extend bits 0–31 |
| 3 | `zext8` | zero-extend bits 0–7 |
| 4 | `zext16` | zero-extend bits 0–15 |
| 5 | `zext32` | zero-extend bits 0–31 |

### 5.2 `BITOP` (0x4F): `rA = op(rB)`

| Sub-op | Mnemonic | Operation |
|--------|----------|-----------|
| 0 | `clz` | count leading zeros (64-bit; `clz(0) = 64`) |
| 1 | `ctz` | count trailing zeros (`ctz(0) = 64`) |
| 2 | `popcnt` | population count |
| 3 | `bswap` | reverse byte order (64-bit) |
| 4 | `clzw` | 32-bit `clz` (`clzw(0) = 32`) |
| 5 | `ctzw` | 32-bit `ctz` (`ctzw(0) = 32`) |
| 6 | `popcntw` | 32-bit popcount |
| 7 | `bswapw` | reverse the low 4 bytes, zero-extend |
| 8 | `bswaph` | reverse the low 2 bytes, zero-extend |
| 9 | `brev` | reverse all 64 bits |

### 5.3 `CVT` (0xBA): conversions between GPRs and FP registers

Bit 11 of `imm12` (the sign bit, so a negative `imm12` value) selects the **saturating** form.
Bits 0–4 are the sub-op. `A` is the destination and `B` the source. Their register files depend
on the direction.

| Sub-op | Mnemonic | Dest | Src | Operation |
|--------|----------|------|-----|-----------|
| 0 | `cvt.d.l` | v | r | i64 → f64 |
| 1 | `cvt.d.lu` | v | r | u64 → f64 |
| 2 | `cvt.d.w` | v | r | i32 → f64 |
| 3 | `cvt.d.wu` | v | r | u32 → f64 |
| 4 | `cvt.s.l` | v | r | i64 → f32 |
| 5 | `cvt.s.lu` | v | r | u64 → f32 |
| 6 | `cvt.s.w` | v | r | i32 → f32 |
| 7 | `cvt.s.wu` | v | r | u32 → f32 |
| 8 | `cvt.l.d` | r | v | f64 → i64, truncate |
| 9 | `cvt.lu.d` | r | v | f64 → u64, truncate |
| 10 | `cvt.w.d` | r | v | f64 → i32, truncate, zero-extended into 64 |
| 11 | `cvt.wu.d` | r | v | f64 → u32, truncate |
| 12 | `cvt.l.s` | r | v | f32 → i64, truncate |
| 13 | `cvt.lu.s` | r | v | f32 → u64, truncate |
| 14 | `cvt.w.s` | r | v | f32 → i32, truncate |
| 15 | `cvt.wu.s` | r | v | f32 → u32, truncate |
| 16 | `cvt.d.s` | v | v | f32 → f64 |
| 17 | `cvt.s.d` | v | v | f64 → f32 (round to nearest even) |

Non-saturating float→int with a NaN or out-of-range input yields an **unspecified value**.
The saturating form (`cvts.*` in assembly) clamps to the target range, and NaN becomes 0.

### 5.4 `FMVG` (0xBB) / `FMVF` (0xBC): raw bit moves

`imm12` = 0: 64-bit (`fmvg.d` / `fmvf.d`), 1: 32-bit (`fmvg.s` / `fmvf.s`, zero-extended in the
GPR).

### 5.5 `FROUND.*` (0x9E / 0xAE)

`imm12` = 0: nearest-even, 1: floor (toward −∞), 2: ceil (toward +∞), 3: truncate (toward 0).

### 5.6 Vector lane types

Vector instructions (rows C and D) use `imm12` bits 0–2 (word bits 20–22) as the **lane type**:

| Code | Lane | Suffix |
|------|------|--------|
| 0 | 16 × i8 | `.b` |
| 1 | 8 × i16 | `.h` |
| 2 | 4 × i32 | `.w` |
| 3 | 2 × i64 | `.l` |
| 4 | 4 × f32 | `.s` |
| 5 | 2 × f64 | `.d` |

The remaining `imm12` bits (word bits 23–31) are instruction-specific: shift counts for
`VSHLI`/`VSHRI`, lane indices for `VEXTRACT`/`VINSERT`, and the operation for `VREDUCE` and
`VZIP`. See [03-instruction-set.md §11](03-instruction-set.md).

---

## 6. Extension space

- **`XOP` (0x0F):** the first word's `imm24` holds a 24-bit *extended opcode*. The instruction
  is followed by one operand word whose layout depends on that extended opcode. It is reserved
  for:
  - zero-cost exception unwinding (`XOP.LANDINGPAD`, `XOP.THROW`),
  - 256-bit and wider vectors (`XOP.V256.*`) for AVX2/SVE hosts,
  - debug metadata markers.
- **Reserved slots** in rows 7, 8, B, and E are for future single-word instructions.
- **Row F** stays private to implementations and is never part of the standard.

A module declares which extensions it uses in its header ([04-module-format.md](04-module-format.md)).
Loaders reject modules that use extensions they do not implement, before running any code.
