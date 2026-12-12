#    CrazyVM - A VM that doesn't want to be a VM
#    Copyright (C) 2026  Ekkehard Morgenstern
#
#    This program is free software: you can redistribute it and/or modify
#    it under the terms of the GNU General Public License as published by
#    the Free Software Foundation, either version 3 of the License, or
#    (at your option) any later version.
#
#    This program is distributed in the hope that it will be useful,
#    but WITHOUT ANY WARRANTY; without even the implied warranty of
#    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#    GNU General Public License for more details.
#
#    You should have received a copy of the GNU General Public License
#    along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
#    CONTACT INFO:
#        E-Mail: ekkehard@ekkehardmorgenstern.de
#        Mail: Ekkehard Morgenstern, Mozartstr. 1, D-76744 Woerth am Rhein,
#              Germany, Europe

# CrazyVM — build and self-checks
CC      ?= cc
CFLAGS  ?= -O2 -g
override CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Werror -Iinclude
BUILD   := build

LIB_SRCS := src/opcodes.c src/module.c src/insn.c src/asm.c src/disasm.c src/verify.c src/runtime.c src/interp.c src/embed.c src/sandbox.c \
            src/aot.c src/x64.c src/x64asm.c src/jit.c
LIB_OBJS := $(LIB_SRCS:src/%.c=$(BUILD)/%.o) $(BUILD)/aot_x86_64.o
HEADERS  := $(wildcard include/cvm/*.h) include/cvm/opcodes.def $(wildcard src/*.h)
# the Cz compiler (08-language.md): its own library, src/cz/
CZ_SRCS    := src/cz/util.c src/cz/lex.c src/cz/parse.c src/cz/types.c src/cz/sema_expr.c src/cz/sema_decl.c src/cz/sema_dump.c src/cz/cg.c src/cz/cg_expr.c
CZ_OBJS    := $(CZ_SRCS:src/cz/%.c=$(BUILD)/cz/%.o)
CZ_HEADERS := $(wildcard src/cz/*.h) $(wildcard src/cz/*.def)
TOOLS    := $(BUILD)/czc $(BUILD)/cvm-as $(BUILD)/cvm-dis $(BUILD)/cvm-verify $(BUILD)/cvm-run $(BUILD)/cvm-test $(BUILD)/cvm2asm

.PHONY: all test test-aot test-jit czrun-s clean map
# translated code (cvm2asm) is only tested where it can run
AOT_HOST := $(shell [ "$$(uname -s)-$$(uname -m)" = Linux-x86_64 ] && echo yes)
AOT_SEEDS ?= 10
JIT_PROGRAMS ?= 50
CZ_RUN := $(wildcard tests/cz/run/*.cz)
CZFUZZ_SEEDS ?= 20
all: $(BUILD)/libcvm.a $(TOOLS) $(BUILD)/test_opcodes $(BUILD)/test_asm $(BUILD)/test_verify $(BUILD)/test_interp $(BUILD)/test_embed $(BUILD)/test_sandbox \
     $(BUILD)/test_czlex $(BUILD)/test_czparse $(BUILD)/test_czsema

$(BUILD) $(BUILD)/cz:
	mkdir -p $@

$(BUILD)/cz/%.o: src/cz/%.c $(CZ_HEADERS) | $(BUILD)/cz
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libcz.a: $(CZ_OBJS)
	$(AR) rcs $@ $^

$(BUILD)/czc: tools/czc.c $(BUILD)/libcz.a $(CZ_HEADERS)
	$(CC) $(CFLAGS) -Isrc $< $(BUILD)/libcz.a -lm -o $@

$(BUILD)/test_czlex: tests/test_czlex.c $(BUILD)/libcz.a $(CZ_HEADERS)
	$(CC) $(CFLAGS) -Isrc $< $(BUILD)/libcz.a -lm -o $@

$(BUILD)/test_czparse: tests/test_czparse.c $(BUILD)/libcz.a $(CZ_HEADERS)
	$(CC) $(CFLAGS) -Isrc $< $(BUILD)/libcz.a -lm -o $@

$(BUILD)/test_czsema: tests/test_czsema.c $(BUILD)/libcz.a $(CZ_HEADERS)
	$(CC) $(CFLAGS) -Isrc $< $(BUILD)/libcz.a -lm -o $@

$(BUILD)/%.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/aot_x86_64.o: src/aot_x86_64.S src/aot_abi.h | $(BUILD)
	$(CC) -Isrc -c $< -o $@

$(BUILD)/cvm2asm: tools/cvm2asm.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/libcvm.a: $(LIB_OBJS)
	$(AR) rcs $@ $^

$(BUILD)/cvm-%: tools/cvm-%.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/test_opcodes: tests/test_opcodes.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -o $@

$(BUILD)/test_asm: tests/test_asm.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/test_verify: tests/test_verify.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/test_interp: tests/test_interp.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/test_embed: tests/test_embed.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/test_czmt: tests/test_czmt.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/test_sandbox: tests/test_sandbox.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

test: all $(BUILD)/test_czmt
	$(BUILD)/test_opcodes --spec 02-encoding.md
	$(BUILD)/test_asm tests/asm/examples.s
	$(BUILD)/test_verify tests/asm/examples.s
	$(BUILD)/test_interp tests/asm/examples.s
	$(BUILD)/test_embed
	$(BUILD)/test_sandbox
	$(BUILD)/cvm-test tests/conf/*.s tests/asm/examples.s tests/bench/bench.s
	@# command-line round trip: .s -> .cvm -> .s -> .cvm must be byte-identical
	$(BUILD)/cvm-as -o $(BUILD)/examples.cvm tests/asm/examples.s
	$(BUILD)/cvm-dis -o $(BUILD)/examples.dis.s $(BUILD)/examples.cvm
	$(BUILD)/cvm-as -o $(BUILD)/examples2.cvm $(BUILD)/examples.dis.s
	cmp $(BUILD)/examples.cvm $(BUILD)/examples2.cvm
	$(BUILD)/cvm-verify $(BUILD)/examples.cvm
	@# run the example program: it must print the greeting and return 0
	$(BUILD)/cvm-run $(BUILD)/examples.cvm | grep -qx 'Hello, CrazyVM!'
	$(BUILD)/cvm-run -f fib tests/bench/bench.s 20 | grep -qx 6765
	@# Cz: lexer and parser against the grammar file, fuzzed; dumps of the corpus
	$(BUILD)/test_czlex 08-language.ebnf tests/cz/lex/*.cz
	tests/cz/dump.sh --dump-tokens $(BUILD)/czc tests/cz/lex/*.cz
	$(BUILD)/test_czparse 08-language.ebnf tests/cz/parse/*.cz tests/cz/lex/basic.cz
	tests/cz/dump.sh --dump-ast $(BUILD)/czc tests/cz/parse/*.cz
	@# Cz: semantic analysis: layouts and constant folding against the host compiler, fuzzed; dumps
	$(BUILD)/test_czsema tests/cz/sema/*.cz tests/cz/parse/exprs.cz
	tests/cz/dump.sh --check $(BUILD)/czc tests/cz/sema/*.cz
	tests/cz/dump.sh --dump-types $(BUILD)/czc $(filter-out tests/cz/sema/err_%,$(wildcard tests/cz/sema/*.cz))
	tests/cz/dump.sh --dump-typed $(BUILD)/czc $(filter-out tests/cz/sema/err_%,$(wildcard tests/cz/sema/*.cz))
	@# Cz code generation: programs checked against the host compiler and run on the VM, then random programs
	rm -rf $(BUILD)/czrun
	tests/cz/dump.sh -S $(BUILD)/czc tests/cz/cgerr/*.cz
	tests/cz/cgtest.sh $(BUILD) $(CZ_RUN)
	tests/cz/hello.sh $(BUILD)
	$(BUILD)/czc -S -I lib tests/cz/mt.cz -o $(BUILD)/mt.s
	$(BUILD)/test_czmt $(BUILD)/mt.s
	$(BUILD)/test_czmt $(BUILD)/mt.s --jit
	tests/cz/libfmt.sh $(BUILD) 5
	tests/cz/fuzzcg.sh $(BUILD) $(CZFUZZ_SEEDS)
ifeq ($(AOT_HOST),yes)
	$(MAKE) --no-print-directory test-aot test-jit
endif
	@echo "all tests passed"

# cvm2asm: the conformance suite with translated code required, and
# AOT_SEEDS random programs compared with the interpreter byte for byte
test-aot: all czrun-s
	tests/aot.sh $(BUILD) "$(CC) $(CFLAGS)" $(AOT_SEEDS) tests/conf/*.s tests/asm/examples.s tests/bench/bench.s $(BUILD)/czrun/*.s

# the template JIT: its assembler against GNU as (byte for byte), the
# conformance suite, and JIT_PROGRAMS random programs against the interpreter
test-jit: all czrun-s $(BUILD)/test_x64asm $(BUILD)/fuzz_aot
	$(BUILD)/fuzz_aot gen 1 40 80 > $(BUILD)/fuzz_asm1.s
	$(BUILD)/fuzz_aot gen 2 40 80 > $(BUILD)/fuzz_asm2.s
	$(BUILD)/test_x64asm tests/conf/*.s tests/asm/examples.s tests/bench/bench.s $(BUILD)/fuzz_asm1.s $(BUILD)/fuzz_asm2.s
	CVM_TEST_NO_CORE=1 $(BUILD)/cvm-test -t jit tests/conf/*.s tests/asm/examples.s tests/bench/bench.s $(BUILD)/czrun/*.s
	TMPDIR=$${TMPDIR:-/tmp} $(BUILD)/fuzz_aot jit 1000 40 80 $(JIT_PROGRAMS)

# the Cz programs of the test target as assembly with their expectations, for the translated and JIT runs
czrun-s: all
	rm -rf $(BUILD)/czrun
	CZRUN_ONLY=1 tests/cz/cgtest.sh $(BUILD) $(CZ_RUN)
	CZRUN_ONLY=1 tests/cz/fuzzcg.sh $(BUILD) $(CZFUZZ_SEEDS)

$(BUILD)/test_x64asm: tests/test_x64asm.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

$(BUILD)/fuzz_aot: tests/fuzz_aot.c $(BUILD)/libcvm.a $(HEADERS)
	$(CC) $(CFLAGS) $< $(BUILD)/libcvm.a -lm -pthread -o $@

map: $(BUILD)/test_opcodes
	@$(BUILD)/test_opcodes --map

clean:
	rm -rf $(BUILD)
