CC      ?= gcc
CFLAGS  ?= -std=c11 -O3 -Wall -Wextra -Werror
BUILD   := build
BIN     := $(BUILD)/tas

SRCS := src/ast.c \
        src/lexer.c \
        src/parser.c \
        src/supercompiler.c \
        src/elf_arm64.c \
        src/elf_x64.c \
        src/codegen_c.c \
        src/main.c

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))
HDRS := src/tas.h src/backend.h

.PHONY: all test selfhost test-native bench bench-stdlib clean

all: $(BIN)

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@

test: $(BIN)
	@./$(BIN) test tests/core_tests.tas
	@./$(BIN) test tests/perturbed_tests.tas
	@./$(BIN) test tests/adversarial_tests.tas
	@./$(BIN) test tests/stdlib_tests.tas
	@./$(BIN) test tests/stage0_ext_tests.tas
	@./$(BIN) diff tests/stage0_ext_tests.tas
	@bash tests/run_diff_tests.sh ./$(BIN)

selfhost: $(BIN)
	@bash bootstrap/verify_selfhost.sh selfhost

test-native: $(BIN)
	@bash bootstrap/verify_selfhost.sh test-native
	@bash tests/run_ergonomics.sh ./$(BUILD)/tas-stage2 tests/test_ergonomics.tas

bench: $(BIN)
	@bash bench/run_bench.sh

bench-stdlib: $(BIN)
	@bash bench/run_stdlib.sh

clean:
	rm -rf $(BUILD) bench/bin
