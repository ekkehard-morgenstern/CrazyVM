# SESSION.md: working notes

Project knowledge for the next session. The rules are in `CLAUDE.md`. Facts here
were checked on 2026-12-12; verify anything that may have changed since.

## What this is

CrazyVM / CVM-64: a register-based 64-bit VM built to translate easily into native
code, plus **Cz**, a C-like language for it. C11, GPL v3 or later, x86-64 Linux host.

| Where | What |
|---|---|
| `01`–`05-*.md` | Specification: architecture, encoding, instructions, module format, native mapping |
| `06-implementation-guide.md` | Implementation notes; roadmap in §10 |
| `07-assembly-language.md` | Assembly syntax |
| `08-language.md`, `.ebnf` | Cz design and grammar; milestones §10, decisions §11 |
| `include/cvm/` | Public headers; `opcodes.def` is the single opcode table |
| `src/` | VM: assembler, verifier, interpreter, sandbox, AOT (`aot.c`, `x64.c`), JIT (`jit.c`, `x64asm.c`) |
| `src/cz/` | Cz compiler |
| `lib/` | Cz standard library (`czc -I lib`) |
| `tools/`, `tests/` | Command-line tools; test suites |

## State

- Roadmap steps 1–8 are done (up to the x86-64 AOT translator and template JIT).
  Open: AArch64 templates (9), predecoded interpreter (10), optimizing tier (11).
- All ten Cz milestones are done. Anything after version 1 gets its own design
  note before work starts (08 §10).
- `README.md` credits CrazyVM as Claude's own invention (the user asked for
  this). The copyright in the file headers is Ekkehard Morgenstern's.
- Code files start with the GPL header from `head` (git-ignored): `src/`,
  `include/`, `tools/`, `lib/`, the C files and shell scripts in `tests/`,
  `tests/cz/compat.h` and the `Makefile`. Give new code files the same header
  (`#` comments in scripts, after the `#!` line). Test inputs and expected
  outputs have none on purpose: it would shift the recorded line numbers.

## Build and test

```sh
make                          # library, tools, test programs, into build/
TMPDIR="$PWD/tmp" make test   # everything, including the AOT and JIT runs
```

- Always set `TMPDIR` as above: the Makefile and test scripts default to `/tmp`.
- Warnings are errors (`-Wall -Wextra -Wpedantic -Werror`).
- The last full run logged in `tmp/test2.log` passed.
- The test scripts use `ulimit -c 0`, which does not stop core dumps on this
  machine (see `CLAUDE.md`).
- `build-asan/` and `build-san/` are clang 14 builds, presumably with sanitizers.
  The Makefile has no target for them and their flags are not recorded.
- TSan: `tests/test_sandbox.c` skips itself; run other suites with
  `cvm-test -p native` (06, around line 520).

## Keeping things consistent

- Opcodes: `opcodes.def` is checked against the opcode map in `02-encoding.md`.
  Change both.
- Cz grammar: `08-language.ebnf` is checked against `src/cz/rules.def` and the
  lexer tables (`tokens.def`). Change them together.
- A new source file must be listed in the Makefile (`LIB_SRCS` or `CZ_SRCS`).
- Cz dump tests: `UPDATE=1 tests/cz/dump.sh ...` rewrites expected output. Read
  every changed line before keeping it.
- Cz run tests: expectations are `//! call` comments;
  `tests/cz/cgtest.sh --fill FILE.cz` fills `=> ?` from the host compiler.

## Repository and backups

- Git holds only the initial commit. Nearly all the work is **untracked**, so Git
  cannot restore an overwritten or deleted file. Be careful.
- `./backup` (the user's script) writes a numbered archive to `arc/` and rsyncs the
  tree to an external drive. Do not run it unless asked.
- `arc/`, `backup`, `head`, `tmp`, `build*/` and `.obsidian/` are git-ignored.
