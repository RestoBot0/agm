# AGMtMC — build, test and benchmark.
#
#   make            build bin/agmtmc
#   make test       run the language test suite
#   make bench      run the benchmark suite (writes benchmarks/RESULTS.md)

CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Werror -fPIC -D_GNU_SOURCE
DEPFLAGS := -MMD -MP
PYTHON  ?= python3
ROOT    := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
SRC     := $(ROOT)/src
BUILD   := $(ROOT)/build
BIN     := $(ROOT)/bin/agmtmc

CORE_SRC := src/aot.c src/value.c src/arith.c src/lexer.c src/parser.c src/compile.c \
            src/vm.c src/contract.c src/rls.c src/modules.c src/ad.c src/wave.c src/ast.c \
            src/tier.c src/native.c src/native_fast.c src/x64.c src/native_elf.c src/accel.c
CORE_OBJ := $(patsubst src/%.c,$(BUILD)/%.o,$(CORE_SRC))

# Runtime pieces linked into natively compiled AGMtMC programs.
RT_SRC  := src/value.c src/arith.c src/vm.c src/contract.c src/rls.c \
           src/modules.c src/ad.c src/wave.c src/ast.c src/tier.c src/rt_main.c
RT_OBJ  := $(patsubst src/%.c,$(BUILD)/rt_%.o,$(RT_SRC))
RUNTIME := $(ROOT)/lib/libagmtmc_rt.a

# The native backend needs a runtime library that the generated program
# loads when it starts. It is built from the sources of AGMtMC itself.
NATIVE_RT_SRC := src/value.c src/arith.c src/vm.c src/contract.c src/rls.c \
                 src/modules.c src/ad.c src/wave.c src/ast.c src/tier.c src/native_rt.c src/accel.c
RUNTIME_SO := $(ROOT)/lib/libagmtmc_rt.so

.PHONY: all clean test bench check runtime runtime-so

all: $(BIN)

$(BUILD) $(ROOT)/bin $(ROOT)/lib:
	mkdir -p $@

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) $(DEPFLAGS) -DAGMTMC_SRC_DIR='"$(SRC)"' \
	      -DAGMTMC_ROOT_DIR='"$(ROOT)"' \
	      -DAGMTMC_RUNTIME_PATH='"$(ROOT)/lib"' -c $< -o $@

$(BUILD)/rt_%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) $(DEPFLAGS) -DAGMTMC_SRC_DIR='"$(SRC)"' \
	      -DAGMTMC_ROOT_DIR='"$(ROOT)"' -c $< -o $@

$(BIN): $(CORE_OBJ) $(BUILD)/main.o | $(ROOT)/bin
	$(CC) $(CFLAGS) -o $@ $(CORE_OBJ) $(BUILD)/main.o -lm -lpthread

# The shared library the native programs load.
$(RUNTIME_SO): $(NATIVE_RT_SRC) | $(ROOT)/lib
	$(CC) $(CFLAGS) -shared -Wl,-soname,libagmtmc_rt.so -o $@ $(NATIVE_RT_SRC) \
	      -lm -lpthread

# The static host of typed programs. Never sanitized: it is linked
# -static. A typed program copies it and writes its code into the slot,
# so it starts without a dynamic loader.
STUB := $(ROOT)/lib/agmstub
$(STUB): src/native_stub.c $(NATIVE_RT_SRC) | $(ROOT)/lib
	$(CC) -O2 -std=c11 -D_GNU_SOURCE -static -no-pie -s -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-u,agm_tab -o $@ src/native_stub.c $(NATIVE_RT_SRC) \
	      -Wl,--section-start=.agmcode=0x7000000 -Wl,--section-start=.agmtab=0x8000000 \
	      -lm -lpthread 2>/dev/null || echo "no static libc: typed programs will link dynamically"

# The runtime archive lets a generated program be linked without rebuilding
# the runtime every time.
runtime: $(RUNTIME) $(RUNTIME_SO) $(STUB)

runtime-so: $(RUNTIME_SO)

$(RUNTIME): $(RT_OBJ)
	@mkdir -p $(ROOT)/lib
	$(AR) rcs $@ $(RT_OBJ)

test: $(BIN) $(RUNTIME_SO) $(STUB)
	$(PYTHON) $(ROOT)/tests/run_tests.py

check: $(BIN)
	$(BIN) check $(ROOT)/examples/hello.agmt

bench: $(BIN)
	$(PYTHON) $(ROOT)/benchmarks/run_benchmarks.py

clean:
	rm -rf $(BUILD) $(ROOT)/bin $(ROOT)/lib

# Header dependencies: every object rebuilds when agmtmc.h changes, so a
# changed struct layout never mixes old and new translation units.
-include $(wildcard $(BUILD)/*.d)
