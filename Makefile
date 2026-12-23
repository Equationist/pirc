# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# PIR Reference Compiler (pirc) - Strict C99 Makefile
CC        ?= cc
STD       := -std=c99 -D_POSIX_C_SOURCE=200809L
WARN      := -Wall -Wextra -Werror -Wswitch-enum -Wconversion \
             -Wmissing-prototypes -Wstrict-prototypes -Wshadow -Wundef
OPT       ?= -O2
DBG       := -g
CFLAGS    := $(STD) $(WARN) $(OPT) $(DBG) -Isrc
LDFLAGS   := -lm

SAN_OPT     ?= -O2
SAN_FLAGS   := -fsanitize=address,undefined -fno-omit-frame-pointer $(SAN_OPT) -g -DPIR_VERIFY_ALL=1
SAN_CFLAGS  := $(STD) $(WARN) $(SAN_FLAGS) -Isrc
SAN_LDFLAGS := -fsanitize=address,undefined -g $(LDFLAGS)
DEPFLAGS    := -MMD -MP

COMMON_SRCS   := src/common/arena.c src/common/diag.c
TARGET_SRCS   := src/target/target.c src/target/abi_sysv_x64.c src/target/abi_aapcs64.c src/target/abi_win64.c src/target/abi_rv32.c src/target/abi_rv64.c src/target/abi_ppc32.c src/target/abi_ppc64.c src/target/abi_avr.c src/target/abi_m68k.c src/target/abi_sparc32.c src/target/abi_sparc64.c src/target/abi_mips32.c src/target/abi_mips64.c src/target/abi_s390x.c src/target/abi_arm32.c src/target/abi_i386.c src/target/abi_xtensa.c
ANALYSIS_SRCS := src/analysis/cfg.c src/analysis/dom.c src/analysis/loops.c src/analysis/alias.c
IR_SRCS       := src/ir/lexer.c src/ir/parser.c src/ir/printer.c src/ir/verify.c src/ir/merge.c
LOWER_SRCS    := src/lower/lower.c src/lower/exceptions.c src/lower/varargs.c src/lower/cabi.c \
                 src/lower/aggregates.c src/lower/wide_int.c src/lower/soft_float.c src/lower/simd.c src/lower/legalize.c
OPT_SRCS      := src/opt/opt.c src/opt/inline.c src/opt/simplify_cfg.c src/opt/mem2reg.c src/opt/gvn.c \
                 src/opt/licm.c src/opt/dse.c src/opt/dce.c src/opt/loop_vec.c src/opt/slp_vec.c
INTERP_SRCS   := src/interp/interp.c src/interp/runtime_shims.c
OBJ_IO_SRCS   := src/obj/obj_io.c
OBJ_SRCS      := $(OBJ_IO_SRCS) src/obj/obj_buf.c src/obj/obj_elf.c src/obj/obj_macho.c src/obj/obj_coff.c
LD_SRCS       := src/ld/ld_core.c src/ld/ld_script.c src/ld/ld_elf.c src/ld/ld_elf_reloc.c src/ld/ld_macho.c src/ld/ld_pe.c
BACKEND_SRCS  := src/backend/mir.c src/backend/regalloc.c src/backend/sched.c src/backend/asm_common.c src/backend/isel_common.c \
                 src/backend/arm64/arm64_isel.c src/backend/arm64/arm64_frame.c \
                 src/backend/arm64/arm64_asm.c src/backend/arm64/arm64_encode.c \
                 src/backend/x64/x64_isel.c src/backend/x64/x64_frame.c \
                 src/backend/x64/x64_asm.c src/backend/x64/x64_encode.c \
                 src/backend/rv32/rv32_isel.c src/backend/rv32/rv32_frame.c \
                 src/backend/rv32/rv32_asm.c src/backend/rv32/rv32_encode.c \
                 src/backend/rv64/rv64_isel.c src/backend/rv64/rv64_frame.c \
                 src/backend/rv64/rv64_asm.c src/backend/rv64/rv64_encode.c \
                 src/backend/ppc32/ppc32_isel.c src/backend/ppc32/ppc32_frame.c \
                 src/backend/ppc32/ppc32_asm.c src/backend/ppc32/ppc32_encode.c \
                 src/backend/ppc64/ppc64_isel.c src/backend/ppc64/ppc64_frame.c \
                 src/backend/ppc64/ppc64_asm.c src/backend/ppc64/ppc64_encode.c \
                 src/backend/avr/avr_isel.c src/backend/avr/avr_frame.c \
                 src/backend/avr/avr_asm.c src/backend/avr/avr_encode.c \
                 src/backend/msp430/msp430_isel.c src/backend/msp430/msp430_frame.c \
                 src/backend/msp430/msp430_asm.c src/backend/msp430/msp430_encode.c \
                 src/backend/m68k/m68k_isel.c src/backend/m68k/m68k_frame.c \
                 src/backend/m68k/m68k_asm.c src/backend/m68k/m68k_encode.c \
                 src/backend/sparc32/sparc32_isel.c src/backend/sparc32/sparc32_frame.c \
                 src/backend/sparc32/sparc32_asm.c src/backend/sparc32/sparc32_encode.c \
                 src/backend/sparc64/sparc64_isel.c src/backend/sparc64/sparc64_frame.c \
                 src/backend/sparc64/sparc64_asm.c src/backend/sparc64/sparc64_encode.c \
                 src/backend/mips32/mips32_isel.c src/backend/mips32/mips32_frame.c \
                 src/backend/mips32/mips32_asm.c src/backend/mips32/mips32_encode.c \
                 src/backend/mips64/mips64_isel.c src/backend/mips64/mips64_frame.c \
                 src/backend/mips64/mips64_asm.c src/backend/mips64/mips64_encode.c \
                 src/backend/s390x/s390x_isel.c src/backend/s390x/s390x_frame.c \
                 src/backend/s390x/s390x_asm.c src/backend/s390x/s390x_encode.c \
                 src/backend/loongarch64/loongarch64_asm.c src/backend/loongarch64/loongarch64_encode.c \
                 src/backend/thumb2/thumb2_isel.c src/backend/thumb2/thumb2_frame.c \
                 src/backend/thumb2/thumb2_asm.c src/backend/thumb2/thumb2_encode.c \
                 src/backend/thumb1/thumb1_asm.c src/backend/thumb1/thumb1_encode.c \
                 src/backend/arm32/arm32_asm.c src/backend/arm32/arm32_encode.c \
                 src/backend/i386/i386_isel.c src/backend/i386/i386_frame.c \
                 src/backend/i386/i386_asm.c src/backend/i386/i386_encode.c \
                 src/backend/xtensa/xtensa_isel.c src/backend/xtensa/xtensa_frame.c \
                 src/backend/xtensa/xtensa_asm.c src/backend/xtensa/xtensa_encode.c \
                 src/backend/emb16_isel.c src/backend/emb16_frame.c \
                 src/backend/pic18/pic18_asm.c src/backend/pic18/pic18_encode.c \
                 src/backend/pic16/pic16_asm.c src/backend/pic16/pic16_encode.c \
                 src/backend/i8051/i8051_isel.c src/backend/i8051/i8051_frame.c \
                 src/backend/i8051/i8051_asm.c src/backend/i8051/i8051_encode.c \
                 src/backend/z80/z80_asm.c src/backend/z80/z80_encode.c \
                 src/backend/stm8/stm8_frame.c \
                 src/backend/stm8/stm8_asm.c src/backend/stm8/stm8_encode.c \
                 src/backend/mos65/mos6502_emit.c src/backend/mos65/mos65816_emit.c \
                 src/backend/i8086/i8086_isel.c src/backend/i8086/i8086_frame.c \
                 src/backend/i8086/i8086_emit.c \
                 src/backend/pic24/pic24_emit.c
CORE_SRCS     := $(COMMON_SRCS) $(TARGET_SRCS) $(ANALYSIS_SRCS) $(IR_SRCS) $(LOWER_SRCS) $(OPT_SRCS) $(INTERP_SRCS) $(OBJ_SRCS) $(LD_SRCS) $(BACKEND_SRCS)

BUILD_DIR     := build
OBJ_DIR       := $(BUILD_DIR)/obj
OBJ_SAN_DIR   := $(BUILD_DIR)/obj_san
CORE_OBJS     := $(patsubst %.c,$(OBJ_DIR)/%.o,$(CORE_SRCS))
CORE_SAN_OBJS := $(patsubst %.c,$(OBJ_SAN_DIR)/%.o,$(CORE_SRCS))
LD_OBJS       := $(patsubst %.c,$(OBJ_DIR)/%.o,src/ld/ld_main.c $(LD_SRCS) $(OBJ_IO_SRCS))
LD_SAN_OBJS   := $(patsubst %.c,$(OBJ_SAN_DIR)/%.o,src/ld/ld_main.c $(LD_SRCS) $(OBJ_IO_SRCS))
ENTRY_SRCS    := src/main.c src/ld/ld_main.c tests/test_m0_ir.c tests/test_m1_cfg_dom.c
ALL_DEPS      := $(CORE_OBJS:.o=.d) $(CORE_SAN_OBJS:.o=.d) \
                 $(patsubst %.c,$(OBJ_DIR)/%.d,$(ENTRY_SRCS)) \
                 $(patsubst %.c,$(OBJ_SAN_DIR)/%.d,$(ENTRY_SRCS))
BOOT_SRCS     := src/boot/main.c src/boot/pml_parse.c src/boot/preproc.c src/boot/lex.c src/boot/parse.c \
                 src/boot/rewrite.c src/boot/sema.c src/boot/pir_emit.c
BOOT_HEADERS  := src/boot/boot.h
BOOT_BIN      := $(BUILD_DIR)/pirboot
BOOT_BIN_SAN  := $(BUILD_DIR)/pirboot-san
LD_BIN        := $(BUILD_DIR)/pirld
LD_BIN_SAN    := $(BUILD_DIR)/pirld-san
BIN         := $(BUILD_DIR)/pirc
BIN_SAN     := $(BUILD_DIR)/pirc-san
TEST_M0     := $(BUILD_DIR)/test_m0_ir
TEST_M0_SAN := $(BUILD_DIR)/test_m0_ir_san
TEST_M1     := $(BUILD_DIR)/test_m1_cfg_dom
TEST_M1_SAN := $(BUILD_DIR)/test_m1_cfg_dom_san

.PHONY: all suite release release-macos-arm64 release-linux-x64 release-musl-x64 release-checksums clean pirld pirld-san test-ld test test-m0 test-m1 test-m0-san test-m1-san test-interp test-m3 test-m4 test-m5 test-lto test-m6 test-m7 test-m8 test-debug test-rv32 test-rv32ec test-rv64 test-ppc32 test-ppc64 test-ppc64be test-avr test-msp430 test-m68k test-sparc32 test-sparc64 test-mips32 test-mips64 test-s390x test-loongarch64 test-thumb2 test-thumb1 test-arm32 test-arm-variants test-i386 test-xtensa test-pic18 test-pic16 test-i8051 test-z80 test-stm8 test-mos65 test-i8086 test-pic24 test-windows test-uefi test-freebsd test-openbsd test-direct-obj test-target-matrix test-frontend-qemu-matrix test-embedded-frontends test-portability test-portability-arch test-san test-san-core test-roundtrip test-verifier-neg bench cc-pir f77-pir test-f77 bootstrap test-c99 test-c17 ada-pir test-ada test-acvc83 bench-ada selfhost-ada zig-pir test-zig blaise-pir test-blaise fpc-pir test-fpc hare-pir test-hare c2-pir test-c2 c3-pir test-c3 nim-pir test-nim v-pir test-v m2-pir test-m2 o7-pir test-o7 p5-pir test-p5 a68-pir test-a68 pl1-pir test-pl1 basic-pir test-basic cobol-pir test-cobol dmd-pir test-dmd fbc-pir test-fbc pirboot pirboot-san test-pirboot

all: $(BIN) $(LD_BIN)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(LD_BIN): $(LD_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(LD_OBJS)

$(LD_BIN_SAN): $(LD_SAN_OBJS) | $(BUILD_DIR)
	$(CC) -o $@ $(LD_SAN_OBJS) $(SAN_LDFLAGS)

pirld: $(LD_BIN)
pirld-san: $(LD_BIN_SAN)

$(OBJ_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(OBJ_SAN_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(SAN_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BIN): $(OBJ_DIR)/src/main.o $(CORE_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(OBJ_DIR)/src/main.o $(CORE_OBJS) $(LDFLAGS)

$(BIN_SAN): $(OBJ_SAN_DIR)/src/main.o $(CORE_SAN_OBJS) | $(BUILD_DIR)
	$(CC) -o $@ $(OBJ_SAN_DIR)/src/main.o $(CORE_SAN_OBJS) $(SAN_LDFLAGS)

$(TEST_M0): $(OBJ_DIR)/tests/test_m0_ir.o $(CORE_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(OBJ_DIR)/tests/test_m0_ir.o $(CORE_OBJS) $(LDFLAGS)

$(TEST_M0_SAN): $(OBJ_SAN_DIR)/tests/test_m0_ir.o $(CORE_SAN_OBJS) | $(BUILD_DIR)
	$(CC) -o $@ $(OBJ_SAN_DIR)/tests/test_m0_ir.o $(CORE_SAN_OBJS) $(SAN_LDFLAGS)

$(TEST_M1): $(OBJ_DIR)/tests/test_m1_cfg_dom.o $(CORE_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(OBJ_DIR)/tests/test_m1_cfg_dom.o $(CORE_OBJS) $(LDFLAGS)

$(TEST_M1_SAN): $(OBJ_SAN_DIR)/tests/test_m1_cfg_dom.o $(CORE_SAN_OBJS) | $(BUILD_DIR)
	$(CC) -o $@ $(OBJ_SAN_DIR)/tests/test_m1_cfg_dom.o $(CORE_SAN_OBJS) $(SAN_LDFLAGS)

-include $(ALL_DEPS)

test-m0: $(TEST_M0)
	./$(TEST_M0)

test-m1: $(TEST_M1)
	./$(TEST_M1)

test-roundtrip: $(BIN_SAN)
	@echo "[M1 gate] Running round-trip tests in tests/roundtrip/*.pir..."
	@for f in tests/roundtrip/*.pir; do \
		echo "  ROUNDTRIP $$f"; \
		./$(BIN_SAN) --verify-hir --print "$$f" > $(BUILD_DIR)/rt1.pir || exit 1; \
		./$(BIN_SAN) --verify-hir --print $(BUILD_DIR)/rt1.pir > $(BUILD_DIR)/rt2.pir || exit 1; \
		diff -u $(BUILD_DIR)/rt1.pir $(BUILD_DIR)/rt2.pir || exit 1; \
	done
	@./$(BIN_SAN) --verify-lir tests/roundtrip/12_lir_subset.pir || exit 1
	@./$(BIN_SAN) --verify-lir tests/roundtrip/31_lir_full_subset.pir || exit 1

test-verifier-neg: $(BIN_SAN)
	@echo "[M1 gate] Running negative verifier tests in tests/verifier_neg/*.pir..."
	@for f in tests/verifier_neg/*.pir; do \
		mode="--verify-hir"; \
		caps=""; \
		if grep -q "MODE: LIR" "$$f"; then mode="--verify-lir"; fi; \
		cap_val=$$(sed -n 's|^; CAPS: ||p' "$$f" | head -n 1); \
		if [ -n "$$cap_val" ]; then caps="--caps=$$cap_val"; fi; \
		echo "  NEG ($$mode $$caps) $$f"; \
		err=$$(./$(BIN_SAN) $$mode $$caps "$$f" 2>&1 >/dev/null); \
		rc=$$?; \
		if [ $$rc -eq 0 ]; then \
			echo "FAIL: expected verification failure on $$f"; exit 1; \
		fi; \
		if ! printf '%s\n' "$$err" | grep -q "error:"; then \
			echo "FAIL: missing diagnostic error on $$f: $$err"; exit 1; \
		fi; \
	done

test-interp: $(BIN_SAN)
	sh tests/run_interp_tests.sh ./$(BIN_SAN)

test-m3: $(BIN_SAN)
	sh tests/run_m3_tests.sh ./$(BIN_SAN)

test-m4: $(BIN_SAN)
	sh tests/run_m4_tests.sh ./$(BIN_SAN)

test-m5: $(BIN_SAN)
	sh tests/run_m5_tests.sh ./$(BIN_SAN)

test-lto: $(BIN_SAN)
	sh tests/run_lto_tests.sh ./$(BIN_SAN)

test-m6: $(BIN_SAN)
	sh tests/run_m6_tests.sh ./$(BIN_SAN)

test-m7: $(BIN_SAN)
	PIRC=./$(BIN_SAN) bash tests/c_abi_conformance/run_c_abi.sh

test-m8: $(BIN_SAN)
	sh tests/run_m8_tests.sh ./$(BIN_SAN)

test-rv32: $(BIN_SAN) $(LD_BIN)
	sh tests/run_rv32_tests.sh ./$(BIN_SAN)

test-rv32ec: $(BIN_SAN) $(LD_BIN)
	sh tests/run_rv32ec_tests.sh ./$(BIN_SAN)

test-rv64: $(BIN_SAN) $(LD_BIN)
	sh tests/run_rv64_tests.sh ./$(BIN_SAN)

test-ppc32: $(BIN_SAN) $(LD_BIN)
	sh tests/run_ppc32_tests.sh ./$(BIN_SAN)

test-avr: $(BIN_SAN) $(LD_BIN)
	sh tests/run_avr_tests.sh ./$(BIN_SAN)

test-thumb2: $(BIN_SAN) $(LD_BIN)
	sh tests/run_thumb2_tests.sh ./$(BIN_SAN)

test-msp430: $(BIN_SAN) $(LD_BIN)
	sh tests/run_msp430_tests.sh ./$(BIN_SAN)

test-m68k: $(BIN_SAN)
	sh tests/run_m68k_tests.sh ./$(BIN_SAN)

test-sparc32: $(BIN_SAN) $(LD_BIN)
	sh tests/run_sparc32_tests.sh ./$(BIN_SAN)

test-sparc64: $(BIN_SAN) $(LD_BIN)
	sh tests/run_sparc64_tests.sh ./$(BIN_SAN)

test-mips32: $(BIN_SAN) $(LD_BIN)
	sh tests/run_mips32_tests.sh ./$(BIN_SAN)

test-mips64: $(BIN_SAN) $(LD_BIN)
	sh tests/run_mips64_tests.sh ./$(BIN_SAN)

test-ppc64: $(BIN_SAN) $(LD_BIN)
	sh tests/run_ppc64_tests.sh ./$(BIN_SAN)

test-ppc64be: $(BIN_SAN) $(LD_BIN)
	sh tests/run_ppc64be_tests.sh ./$(BIN_SAN)

test-s390x: $(BIN_SAN) $(LD_BIN)
	sh tests/run_s390x_tests.sh ./$(BIN_SAN)

test-loongarch64: $(BIN_SAN) $(LD_BIN)
	sh tests/run_loongarch64_tests.sh ./$(BIN_SAN)

test-arm32: $(BIN_SAN) $(LD_BIN)
	sh tests/run_arm32_tests.sh ./$(BIN_SAN)

test-arm-variants: $(BIN_SAN) $(LD_BIN)
	sh tests/run_arm_variants_tests.sh ./$(BIN_SAN)

test-i386: $(BIN_SAN) $(LD_BIN)
	sh tests/run_i386_tests.sh ./$(BIN_SAN)

test-windows: $(BIN_SAN)
	bash tests/run_windows_tests.sh ./$(BIN_SAN)

test-uefi: $(BIN_SAN) $(LD_BIN_SAN)
	bash tests/run_uefi_tests.sh ./$(BIN_SAN) ./$(LD_BIN_SAN)

test-freebsd: $(BIN_SAN) $(LD_BIN)
	bash tests/run_freebsd_tests.sh ./$(BIN_SAN)

test-openbsd: $(BIN_SAN) $(LD_BIN)
	bash tests/run_openbsd_tests.sh ./$(BIN_SAN)

test-thumb1: $(BIN_SAN) $(LD_BIN)
	sh tests/run_thumb1_tests.sh ./$(BIN_SAN)

test-xtensa: $(BIN_SAN)
	sh tests/run_xtensa_tests.sh ./$(BIN_SAN)

test-pic18: $(BIN_SAN)
	sh tests/run_pic18_tests.sh ./$(BIN_SAN)

test-pic16: $(BIN_SAN)
	sh tests/run_pic16_tests.sh ./$(BIN_SAN)

test-i8051: $(BIN_SAN)
	sh tests/run_i8051_tests.sh ./$(BIN_SAN)

test-z80: $(BIN_SAN) $(LD_BIN_SAN)
	sh tests/run_z80_tests.sh ./$(BIN_SAN) ./$(LD_BIN_SAN)

test-stm8: $(BIN_SAN) $(LD_BIN)
	sh tests/run_stm8_tests.sh ./$(BIN_SAN) ./$(LD_BIN)

test-mos65: $(BIN_SAN) $(LD_BIN)
	sh tests/run_mos65_tests.sh ./$(BIN_SAN)

test-i8086: $(BIN_SAN) $(LD_BIN)
	sh tests/run_i8086_tests.sh ./$(BIN_SAN) ./$(LD_BIN)

test-pic24: $(BIN_SAN) $(LD_BIN)
	sh tests/run_pic24_tests.sh ./$(BIN_SAN) ./$(LD_BIN)

test-debug: $(BIN_SAN)
	sh tests/run_debug_tests.sh ./$(BIN_SAN)

test-ld: $(BIN_SAN) $(LD_BIN_SAN)
	bash tests/run_ld_tests.sh ./$(BIN_SAN) ./$(LD_BIN_SAN)

test-m0-san: $(TEST_M0_SAN)
	./$(TEST_M0_SAN)

test-m1-san: $(TEST_M1_SAN)
	./$(TEST_M1_SAN)

SAN_CORE_TARGETS := test-m0-san test-m1-san test-roundtrip test-verifier-neg test-interp test-m3 test-m4 test-m5 test-lto test-m6 test-m7 test-m8 test-debug test-ld
SAN_ARCH_TARGETS := test-rv32 test-rv32ec test-rv64 test-ppc32 test-ppc64 test-ppc64be test-avr test-msp430 test-m68k test-sparc32 test-sparc64 test-mips32 test-mips64 test-s390x test-loongarch64 test-thumb2 test-thumb1 test-arm32 test-arm-variants test-i386 test-xtensa test-pic18 test-pic16 test-i8051 test-z80 test-stm8 test-mos65 test-i8086 test-pic24 test-windows test-uefi test-freebsd test-openbsd

test-san-core: $(BIN_SAN) $(SAN_CORE_TARGETS)
	./$(BIN_SAN) --version

test-san: $(BIN_SAN) $(SAN_CORE_TARGETS) $(SAN_ARCH_TARGETS)
	./$(BIN_SAN) --version

test: $(BIN) $(LD_BIN) test-m0 test-m1
	@echo "[M1 gate] Running release round-trip & negative verifier tests..."
	@for f in tests/roundtrip/*.pir; do \
		./$(BIN) --verify-hir --print "$$f" > $(BUILD_DIR)/rt1.pir || exit 1; \
		./$(BIN) --verify-hir --print $(BUILD_DIR)/rt1.pir > $(BUILD_DIR)/rt2.pir || exit 1; \
		diff -u $(BUILD_DIR)/rt1.pir $(BUILD_DIR)/rt2.pir || exit 1; \
	done
	@./$(BIN) --verify-lir tests/roundtrip/12_lir_subset.pir || exit 1
	@./$(BIN) --verify-lir tests/roundtrip/31_lir_full_subset.pir || exit 1
	@for f in tests/verifier_neg/*.pir; do \
		mode="--verify-hir"; \
		caps=""; \
		if grep -q "MODE: LIR" "$$f"; then mode="--verify-lir"; fi; \
		cap_val=$$(sed -n 's|^; CAPS: ||p' "$$f" | head -n 1); \
		if [ -n "$$cap_val" ]; then caps="--caps=$$cap_val"; fi; \
		if ./$(BIN) $$mode $$caps "$$f" >/dev/null 2>&1; then \
			echo "FAIL: expected verification failure on $$f"; exit 1; \
		fi; \
	done
	sh tests/run_interp_tests.sh ./$(BIN)
	sh tests/run_m3_tests.sh ./$(BIN)
	sh tests/run_m4_tests.sh ./$(BIN)
	sh tests/run_m5_tests.sh ./$(BIN)
	sh tests/run_lto_tests.sh ./$(BIN)
	sh tests/run_m6_tests.sh ./$(BIN)
	PIRC=./$(BIN) bash tests/c_abi_conformance/run_c_abi.sh
	sh tests/run_m8_tests.sh ./$(BIN)
	bash tests/run_ld_tests.sh ./$(BIN) ./$(LD_BIN)
	sh tests/run_rv32_tests.sh ./$(BIN)
	sh tests/run_rv32ec_tests.sh ./$(BIN)
	sh tests/run_rv64_tests.sh ./$(BIN)
	sh tests/run_ppc32_tests.sh ./$(BIN)
	sh tests/run_ppc64_tests.sh ./$(BIN)
	sh tests/run_ppc64be_tests.sh ./$(BIN)
	sh tests/run_avr_tests.sh ./$(BIN)
	sh tests/run_msp430_tests.sh ./$(BIN)
	sh tests/run_m68k_tests.sh ./$(BIN)
	sh tests/run_sparc32_tests.sh ./$(BIN)
	sh tests/run_sparc64_tests.sh ./$(BIN)
	sh tests/run_mips32_tests.sh ./$(BIN)
	sh tests/run_mips64_tests.sh ./$(BIN)
	sh tests/run_s390x_tests.sh ./$(BIN)
	sh tests/run_loongarch64_tests.sh ./$(BIN)
	sh tests/run_thumb2_tests.sh ./$(BIN)
	sh tests/run_arm32_tests.sh ./$(BIN)
	sh tests/run_arm_variants_tests.sh ./$(BIN)
	sh tests/run_i386_tests.sh ./$(BIN)
	bash tests/run_windows_tests.sh ./$(BIN)
	bash tests/run_uefi_tests.sh ./$(BIN) ./$(LD_BIN)
	bash tests/run_freebsd_tests.sh ./$(BIN)
	bash tests/run_openbsd_tests.sh ./$(BIN)
	sh tests/run_thumb1_tests.sh ./$(BIN)
	sh tests/run_xtensa_tests.sh ./$(BIN)
	sh tests/run_pic18_tests.sh ./$(BIN)
	sh tests/run_pic16_tests.sh ./$(BIN)
	sh tests/run_i8051_tests.sh ./$(BIN)
	sh tests/run_z80_tests.sh ./$(BIN) ./$(LD_BIN)
	@echo "ALL M0-M8 + RV32 + RV32EC + RV64 + PPC32 + PPC64 + PPC64BE + AVR + MSP430 + M68K + SPARC32 + SPARC64 + MIPS32 + MIPS64 + S390X + LOONGARCH64 + THUMB2 + THUMB1 + ARM32 + ARM_VARIANTS + I386 + XTENSA + PIC18 + PIC16 + I8051 + Z80 + WINDOWS + UEFI + FREEBSD + OPENBSD TESTS PASSED"

bench: $(BIN)
	PIRC=./$(BIN) bash tests/benchmarks/run_benchmarks.sh

# M7.5: cc-pir frontend & 3-stage self-hosting bootstrap
CC_PIR      ?= frontends/cc-pir/cc-pir
CC_PIR_DEPS := $(wildcard frontends/cc-pir/*.c frontends/cc-pir/*.h frontends/cc-pir/platform/*.c frontends/cc-pir/platform/*.h)
$(CC_PIR): $(CC_PIR_DEPS)
	$(MAKE) -C frontends/cc-pir -f Makefile.pir
cc-pir: $(CC_PIR)

bootstrap: $(BIN) cc-pir
	PIRC_SRCS="src/main.c $(CORE_SRCS)" sh tests/bootstrap/run_bootstrap.sh

test-cc-realworld: $(BIN) cc-pir
	PIRC=./$(BIN) bash tests/slimcc_realworld/run_realworld_tests.sh

test-c99: $(BIN) cc-pir
	$(MAKE) -C tests/c99_conformance all
	./tests/c99_conformance/run_c99

test-c17: $(BIN) cc-pir
	$(MAKE) -C tests/c17_conformance all
	./tests/c17_conformance/run_c17

# Ada 83 -> PIR frontend (zero-GNAT pirboot bootstrap of DIANA + diana2pir)
ada-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/ada-pir all

selfhost-ada: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/ada-pir selfhost

test-ada: $(BIN_SAN) ada-pir
	PIRC=./$(BIN_SAN) bash tests/ada83/run_ada83_tests.sh

test-acvc83: $(BIN) ada-pir
	$(MAKE) -C tests/acvc83 all
	./tests/acvc83/run_acvc83

bench-ada: $(BIN)
	PIRC=./$(BIN) bash tests/benchmarks_ada83/run_ada_benchmarks.sh

# Cross-target Arch x OS matrix gate (all 90 canonical targets)
test-target-matrix: $(BIN)
	bash tests/run_target_matrix.sh ./$(BIN)

test-frontend-qemu-matrix: $(BIN) $(LD_BIN)
	bash tests/run_frontend_qemu_matrix.sh ./$(BIN)

# Bare-metal MCU cycle-accurate test suite for benchmarked non-C frontends (Ada 83, F77, Modula-2, Algol 68)
test-embedded-frontends: $(BIN) $(LD_BIN) ada-pir f77-pir m2-pir a68-pir
	PIRC="$${PIRC:-./$(BIN)}" PIRLD="$${PIRLD:-./$(LD_BIN)}" bash tests/embedded_frontends/run_embedded_frontends.sh

# Infrequent full cross-frontend x cross-target live emulator portability suite
# (19 frontends x all 119 canonical target triples; use test-portability-arch for 1 per ISA/ABI/OS profile)
test-portability: $(BIN) $(LD_BIN)
	bash tests/portability/run_portability_matrix.sh --pirc=./$(BIN) --pirld=./$(LD_BIN) --all

test-portability-arch: $(BIN) $(LD_BIN)
	bash tests/portability/run_portability_matrix.sh --pirc=./$(BIN) --pirld=./$(LD_BIN) --arch-rep

test-direct-obj: $(BIN) $(LD_BIN)
	bash tests/run_direct_obj_tests.sh ./$(BIN)

# Zig -> PIR frontend (zero-upstream-edits AIR -> PIR backend)
zig-pir:
	$(MAKE) -C frontends/zig-pir all

test-zig: $(BIN_SAN) zig-pir
	PIRC=./$(BIN_SAN) bash tests/zig/run_zig_tests.sh

# Blaise -> PIR frontend (zero-binary pirboot bootstrap of ICodeGen -> PIR backend)
blaise-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/blaise-pir all

test-blaise: $(BIN_SAN) blaise-pir
	$(MAKE) -C frontends/blaise-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/blaise/run_blaise_tests.sh

# FreePascal (fpc 3.2.4) -> PIR frontend (zero-binary pirboot bootstrap of pass_2 -> PIR backend)
fpc-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/fpc-pir all

test-fpc: $(BIN_SAN) fpc-pir
	$(MAKE) -C frontends/fpc-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/fpc/run_fpc_tests.sh

# Hare -> PIR frontend (zero-upstream-edits checked-AST -> PIR backend)
hare-pir:
	$(MAKE) -C frontends/hare-pir all

test-hare: $(BIN_SAN) hare-pir
	PIRC=./$(BIN_SAN) bash tests/hare/run_hare_tests.sh

# C2 -> PIR frontend (zero-upstream-edits c2compiler frontend -> PIR backend)
c2-pir:
	$(MAKE) -C frontends/c2-pir all

test-c2: $(BIN_SAN) c2-pir
	PIRC=./$(BIN_SAN) bash tests/c2/run_c2_tests.sh

# C3 -> PIR frontend (zero-upstream-edits c3c frontend -> PIR backend)
c3-pir:
	$(MAKE) -C frontends/c3-pir all

test-c3: $(BIN_SAN) c3-pir
	$(MAKE) -C frontends/c3-pir release-c3c
	PIRC=./$(BIN_SAN) bash tests/c3/run_c3_tests.sh

# Nim -> PIR frontend (zero-upstream-edits Nim 2.4 compiler library -> PIR backend)
nim-pir:
	$(MAKE) -C frontends/nim-pir all

test-nim: $(BIN_SAN) nim-pir
	PIRC=./$(BIN_SAN) bash tests/nim/run_nim_tests.sh

# V -> PIR frontend (zero-upstream-edits V 0.5.3 SSA -> PIR backend)
v-pir:
	$(MAKE) -C frontends/v-pir all

test-v: $(BIN_SAN) v-pir
	PIRC=./$(BIN_SAN) bash tests/v/run_v_tests.sh

# Modula-2 (MacMETH PIM4) -> PIR frontend (zero-binary pirboot self-hosted bootstrap)
m2-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/m2-pir all

test-m2: $(BIN_SAN) m2-pir
	$(MAKE) -C frontends/m2-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/m2/run_m2_tests.sh

# Oberon-07 (Project Oberon 2013) -> PIR frontend (zero-binary pirboot self-hosted bootstrap)
o7-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/o7-pir all

test-o7: $(BIN_SAN) o7-pir
	$(MAKE) -C frontends/o7-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/o7/run_o7_tests.sh

# Pascal-P5 (ISO/IEC 7185 Standard Pascal) -> PIR frontend (zero-binary pirboot self-hosted bootstrap)
p5-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/p5-pir all

test-p5: $(BIN_SAN) p5-pir
	$(MAKE) -C frontends/p5-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/p5/run_p5_tests.sh

# Algol 68RS (DRA/RSRE ctrans) -> PIR frontend (100% self-hosted, zero-binary pirboot bootstrap)
a68-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/a68-pir all

test-a68: $(BIN_SAN) a68-pir
	$(MAKE) -C frontends/a68-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/a68/run_a68_tests.sh

# Multics PL/I (bound_pl1_) -> PIR frontend (100% self-hosted, lean C99 Stage-0 bootstrap)
pl1-pir: $(BIN)
	$(MAKE) -C frontends/pl1-pir all

test-pl1: $(BIN_SAN) pl1-pir
	$(MAKE) -C frontends/pl1-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/pl1/run_pl1_tests.sh

# Multics BASIC (bound_basic_) -> PIR frontend (adapted PL/I compiled by self-hosted pl1-pir)
basic-pir: $(BIN) pl1-pir
	$(MAKE) -C frontends/basic-pir all

test-basic: $(BIN_SAN) basic-pir
	PIRC=./$(BIN_SAN) bash tests/basic/run_basic_tests.sh

# Multics COBOL (bound_cobol_front_) -> PIR frontend (adapted PL/I compiled by self-hosted pl1-pir)
cobol-pir: $(BIN) pl1-pir
	$(MAKE) -C frontends/cobol-pir all

test-cobol: $(BIN_SAN) cobol-pir
	PIRC=./$(BIN_SAN) bash tests/cobol/run_cobol_tests.sh

# D2 (DMD v2.114.0) -> PIR frontend (zero-upstream-edits, zero-binary pirboot self-hosted bootstrap)
dmd-pir: $(BIN) $(BOOT_BIN)
	$(MAKE) -C frontends/dmd-pir all

test-dmd: $(BIN_SAN) dmd-pir
	$(MAKE) -C frontends/dmd-pir fixpoint
	PIRC=./$(BIN_SAN) bash tests/dmd/run_dmd_tests.sh

# FreeBASIC (fbc 1.10.1) -> PIR frontend (zero-upstream-edits IR_VTBL -> PIR backend)
fbc-pir: $(BIN)
	$(MAKE) -C frontends/fbc-pir all

test-fbc: $(BIN_SAN) fbc-pir
	PIRC=./$(BIN_SAN) bash tests/fbc/run_fbc_tests.sh

# Declarative PML compiler bootstrapper (pirboot)
$(BOOT_BIN): $(BOOT_SRCS) $(BOOT_HEADERS) | $(BUILD_DIR)
	$(CC) -std=c11 -D_POSIX_C_SOURCE=200809L $(WARN) $(OPT) $(DBG) -Isrc -o $@ $(BOOT_SRCS) $(LDFLAGS)

$(BOOT_BIN_SAN): $(BOOT_SRCS) $(BOOT_HEADERS) | $(BUILD_DIR)
	$(CC) -std=c11 -D_POSIX_C_SOURCE=200809L $(WARN) $(SAN_FLAGS) -Isrc -o $@ $(BOOT_SRCS) $(SAN_LDFLAGS)

pirboot: $(BOOT_BIN)

pirboot-san: $(BOOT_BIN_SAN)

test-pirboot: $(BIN_SAN) $(BOOT_BIN_SAN)
	PIRC=./$(BIN_SAN) PIRBOOT=./$(BOOT_BIN_SAN) bash tests/pirboot/run_pirboot_tests.sh

# Fortran 77 -> PIR frontend (adapted from f2c)
f77-pir:
	$(MAKE) -C frontends/f77-pir all

test-f77: $(BIN_SAN) f77-pir
	PIRC=./$(BIN_SAN) bash tests/f77/run_f77_tests.sh

# Build entire compiler suite (only Make, a bootstrap C compiler, linker/ar, and POSIX sh needed)
suite: $(BIN) $(LD_BIN) $(BOOT_BIN) cc-pir f77-pir ada-pir blaise-pir fpc-pir hare-pir c2-pir c3-pir nim-pir v-pir zig-pir m2-pir o7-pir p5-pir a68-pir pl1-pir basic-pir cobol-pir dmd-pir fbc-pir

# Package prebuilt self-hosted (-O3) core + full toolchain tarballs + SHA256SUMS.txt for GitHub Releases.
# - `make release` builds both aarch64-apple-darwin (on macOS)
#   and static x86_64-unknown-linux-musl (using SHA-256-pinned musl + pirld on macOS or Linux).
# - Individual targets: `make release-macos-arm64`, `make release-linux-x64`.
RELEASE_VERSION ?= 1.2.0
RELEASE_DIR     ?= $(BUILD_DIR)/release
RELEASE_CLANG   ?= clang
RELEASE_OPT     ?= -O3
MUSL_VERSION    := 1.2.5
MUSL_URL        := https://musl.libc.org/releases/musl-$(MUSL_VERSION).tar.gz
MUSL_MIRROR_URL := https://deb.debian.org/debian/pool/main/m/musl/musl_$(MUSL_VERSION).orig.tar.gz
MUSL_SHA256     := a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4
MUSL_TARBALL    := $(RELEASE_DIR)/cache/musl-$(MUSL_VERSION).tar.gz
MUSL_X64_DIR    := $(RELEASE_DIR)/musl-x86_64
MUSL_X64_STAMP  := $(MUSL_X64_DIR)/.built

HOST_OS_NAME    := $(shell uname -s)
HOST_ARCH_NAME  := $(shell uname -m)

CC_PIR_COMMON_SRCS := \
	frontends/cc-pir/alloc.c frontends/cc-pir/bitint.c frontends/cc-pir/codegen_pir.c \
	frontends/cc-pir/hashmap.c frontends/cc-pir/main.c frontends/cc-pir/parse.c \
	frontends/cc-pir/preprocess.c frontends/cc-pir/strings.c frontends/cc-pir/tokenize.c \
	frontends/cc-pir/type.c frontends/cc-pir/unicode.c
CC_PIR_MACOS_SRCS := $(CC_PIR_COMMON_SRCS) frontends/cc-pir/platform/macos-arm64-pir.c
CC_PIR_LX64_SRCS  := $(CC_PIR_COMMON_SRCS) frontends/cc-pir/platform/linux-pir.c
F77_PIR_F2C_SRCS  := \
	frontends/f77-pir/main.c frontends/f77-pir/init.c frontends/f77-pir/gram.c \
	frontends/f77-pir/lex.c frontends/f77-pir/proc.c frontends/f77-pir/equiv.c \
	frontends/f77-pir/data.c frontends/f77-pir/expr.c frontends/f77-pir/exec.c \
	frontends/f77-pir/intr.c frontends/f77-pir/io.c frontends/f77-pir/misc.c \
	frontends/f77-pir/error.c frontends/f77-pir/mem.c frontends/f77-pir/names.c \
	frontends/f77-pir/p1output.c frontends/f77-pir/put.c frontends/f77-pir/putpcc.c \
	frontends/f77-pir/vax.c frontends/f77-pir/parse_args.c frontends/f77-pir/cds.c \
	frontends/f77-pir/sysdep.c frontends/f77-pir/version.c
F77_PIR_PIR_SRCS  := frontends/f77-pir/pir_emit.c frontends/f77-pir/pir_data.c

# ---- macOS ARM64 self-hosted release build (Stage 0 -> Stage 1 -> Stage 2 at -O3) ----
MACOS_S1_OBJ_DIR := $(RELEASE_DIR)/obj-s1-macos-arm64
MACOS_S1_BIN_DIR := $(RELEASE_DIR)/bin-s1-macos-arm64
MACOS_OBJ_DIR    := $(RELEASE_DIR)/obj-macos-arm64
MACOS_BIN_DIR    := $(RELEASE_DIR)/bin-macos-arm64

MACOS_S1_PIRC_OBJS := $(patsubst %.c,$(MACOS_S1_OBJ_DIR)/%.o,src/main.c $(CORE_SRCS))
MACOS_S1_CC_OBJS   := $(patsubst %.c,$(MACOS_S1_OBJ_DIR)/%.o,$(CC_PIR_MACOS_SRCS))

MACOS_PIRC_OBJS    := $(patsubst %.c,$(MACOS_OBJ_DIR)/%.o,src/main.c $(CORE_SRCS))
MACOS_LD_OBJS      := $(patsubst %.c,$(MACOS_OBJ_DIR)/%.o,src/ld/ld_main.c $(LD_SRCS) $(OBJ_IO_SRCS))
MACOS_BOOT_OBJS    := $(patsubst %.c,$(MACOS_OBJ_DIR)/%.o,$(BOOT_SRCS))
MACOS_CC_OBJS      := $(patsubst %.c,$(MACOS_OBJ_DIR)/%.o,$(CC_PIR_MACOS_SRCS))
MACOS_F77_OBJS     := $(patsubst %.c,$(MACOS_OBJ_DIR)/%.o,$(F77_PIR_F2C_SRCS) $(F77_PIR_PIR_SRCS))

$(MACOS_S1_OBJ_DIR)/frontends/cc-pir/%.o: frontends/cc-pir/%.c $(BIN) $(CC_PIR)
	@mkdir -p $(dir $@)
	./$(CC_PIR) --pirc=./$(BIN) $(RELEASE_OPT) -Ifrontends/cc-pir -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(MACOS_S1_OBJ_DIR)/%.o: %.c $(BIN) $(CC_PIR)
	@mkdir -p $(dir $@)
	./$(CC_PIR) --pirc=./$(BIN) $(RELEASE_OPT) -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(MACOS_S1_BIN_DIR)/pirc: $(MACOS_S1_PIRC_OBJS)
	@mkdir -p $(MACOS_S1_BIN_DIR)
	$(CC) $(MACOS_S1_PIRC_OBJS) -lm -o $@

$(MACOS_S1_BIN_DIR)/cc-pir: $(MACOS_S1_CC_OBJS)
	@mkdir -p $(MACOS_S1_BIN_DIR)
	$(CC) $(MACOS_S1_CC_OBJS) -o $@

$(MACOS_OBJ_DIR)/frontends/cc-pir/%.o: frontends/cc-pir/%.c $(MACOS_S1_BIN_DIR)/pirc $(MACOS_S1_BIN_DIR)/cc-pir
	@mkdir -p $(dir $@)
	./$(MACOS_S1_BIN_DIR)/cc-pir --pirc=./$(MACOS_S1_BIN_DIR)/pirc $(RELEASE_OPT) -Ifrontends/cc-pir -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(MACOS_OBJ_DIR)/frontends/f77-pir/pir_emit.o: frontends/f77-pir/pir_emit.c $(MACOS_S1_BIN_DIR)/pirc $(MACOS_S1_BIN_DIR)/cc-pir
	@mkdir -p $(dir $@)
	./$(MACOS_S1_BIN_DIR)/cc-pir --pirc=./$(MACOS_S1_BIN_DIR)/pirc $(RELEASE_OPT) -Ifrontends/f77-pir -D_POSIX_C_SOURCE=200809L -DF77_PIR_REPO_ROOT=\"\" -c $< -o $@

$(MACOS_OBJ_DIR)/frontends/f77-pir/pir_data.o: frontends/f77-pir/pir_data.c $(MACOS_S1_BIN_DIR)/pirc $(MACOS_S1_BIN_DIR)/cc-pir
	@mkdir -p $(dir $@)
	./$(MACOS_S1_BIN_DIR)/cc-pir --pirc=./$(MACOS_S1_BIN_DIR)/pirc $(RELEASE_OPT) -Ifrontends/f77-pir -D_POSIX_C_SOURCE=200809L -c $< -o $@

$(MACOS_OBJ_DIR)/frontends/f77-pir/%.o: frontends/f77-pir/%.c $(MACOS_S1_BIN_DIR)/pirc $(MACOS_S1_BIN_DIR)/cc-pir
	@mkdir -p $(dir $@)
	./$(MACOS_S1_BIN_DIR)/cc-pir --pirc=./$(MACOS_S1_BIN_DIR)/pirc $(RELEASE_OPT) -Ifrontends/f77-pir -c $< -o $@

$(MACOS_OBJ_DIR)/%.o: %.c $(MACOS_S1_BIN_DIR)/pirc $(MACOS_S1_BIN_DIR)/cc-pir
	@mkdir -p $(dir $@)
	./$(MACOS_S1_BIN_DIR)/cc-pir --pirc=./$(MACOS_S1_BIN_DIR)/pirc $(RELEASE_OPT) -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(MACOS_BIN_DIR)/pirc: $(MACOS_PIRC_OBJS)
	@mkdir -p $(MACOS_BIN_DIR)
	$(CC) $(MACOS_PIRC_OBJS) -lm -o $@

$(MACOS_BIN_DIR)/pirld: $(MACOS_LD_OBJS)
	@mkdir -p $(MACOS_BIN_DIR)
	$(CC) $(MACOS_LD_OBJS) -o $@

$(MACOS_BIN_DIR)/pirboot: $(MACOS_BOOT_OBJS)
	@mkdir -p $(MACOS_BIN_DIR)
	$(CC) $(MACOS_BOOT_OBJS) -lm -o $@

$(MACOS_BIN_DIR)/cc-pir: $(MACOS_CC_OBJS)
	@mkdir -p $(MACOS_BIN_DIR)
	$(CC) $(MACOS_CC_OBJS) -o $@

$(MACOS_BIN_DIR)/f77-pir: $(MACOS_F77_OBJS)
	@mkdir -p $(MACOS_BIN_DIR)
	$(CC) $(MACOS_F77_OBJS) -o $@

# ---- Linux x86_64 static musl self-hosted release build (Stage 0 -> Stage 1 -> Stage 2 at -O3) ----
LX64_S1_OBJ_DIR := $(RELEASE_DIR)/obj-s1-linux-x64
LX64_S1_BIN_DIR := $(RELEASE_DIR)/bin-s1-linux-x64
LX64_OBJ_DIR    := $(RELEASE_DIR)/obj-linux-x64
LX64_BIN_DIR    := $(RELEASE_DIR)/bin-linux-x64

LX64_MUSL_SYSINC := -nostdinc -isystem frontends/cc-pir/slimcc_headers/include -isystem $(MUSL_X64_DIR)/sysroot/include

LX64_S1_PIRC_OBJS := $(patsubst %.c,$(LX64_S1_OBJ_DIR)/%.o,src/main.c $(CORE_SRCS))
LX64_S1_LD_OBJS   := $(patsubst %.c,$(LX64_S1_OBJ_DIR)/%.o,src/ld/ld_main.c $(LD_SRCS) $(OBJ_IO_SRCS))
LX64_S1_CC_OBJS   := $(patsubst %.c,$(LX64_S1_OBJ_DIR)/%.o,$(CC_PIR_LX64_SRCS))

LX64_CORE_OBJS  := $(patsubst %.c,$(LX64_OBJ_DIR)/%.o,$(CORE_SRCS))
LX64_PIRC_OBJS  := $(LX64_OBJ_DIR)/src/main.o $(LX64_CORE_OBJS)
LX64_LD_OBJS    := $(patsubst %.c,$(LX64_OBJ_DIR)/%.o,src/ld/ld_main.c $(LD_SRCS) $(OBJ_IO_SRCS))
LX64_BOOT_OBJS  := $(patsubst %.c,$(LX64_OBJ_DIR)/%.o,$(BOOT_SRCS))
LX64_CC_OBJS    := $(patsubst %.c,$(LX64_OBJ_DIR)/%.o,$(CC_PIR_LX64_SRCS))
LX64_F77_OBJS   := $(patsubst %.c,$(LX64_OBJ_DIR)/%.o,$(F77_PIR_F2C_SRCS) $(F77_PIR_PIR_SRCS))

# Stage-2 compiler/linker used to emit the released static Linux x86_64 binaries:
# - On Linux x86_64: Stage-1 self-hosted static musl cc-pir + pirc + pirld (native!).
# - On macOS ARM64:  Stage-1 self-hosted macOS ARM64 cc-pir + pirc + Stage-2 pirld (cross!).
# - On other hosts:  Stage-0 cc-pir + pirc + pirld.
ifeq ($(HOST_OS_NAME)/$(HOST_ARCH_NAME),Linux/x86_64)
  LX64_S2_PIRC   := $(LX64_S1_BIN_DIR)/pirc
  LX64_S2_CC_PIR := $(LX64_S1_BIN_DIR)/cc-pir
  LX64_S2_PIRLD  := $(LX64_S1_BIN_DIR)/pirld
else ifeq ($(HOST_OS_NAME)/$(HOST_ARCH_NAME),Darwin/arm64)
  LX64_S2_PIRC   := $(MACOS_S1_BIN_DIR)/pirc
  LX64_S2_CC_PIR := $(MACOS_S1_BIN_DIR)/cc-pir
  LX64_S2_PIRLD  := $(MACOS_BIN_DIR)/pirld
else
  LX64_S2_PIRC   := $(BIN)
  LX64_S2_CC_PIR := $(CC_PIR)
  LX64_S2_PIRLD  := $(LD_BIN)
endif

$(MUSL_X64_STAMP):
	@set -e; \
	mkdir -p "$(RELEASE_DIR)/cache" "$(MUSL_X64_DIR)"; \
	if [ ! -f "$(MUSL_TARBALL)" ]; then \
		echo "[release] Downloading musl $(MUSL_VERSION)..."; \
		curl -fsSL --connect-timeout 15 --retry 2 "$(MUSL_URL)" -o "$(MUSL_TARBALL).tmp" || \
			curl -fsSL --connect-timeout 15 --retry 2 "$(MUSL_MIRROR_URL)" -o "$(MUSL_TARBALL).tmp"; \
		mv "$(MUSL_TARBALL).tmp" "$(MUSL_TARBALL)"; \
	fi; \
	if command -v sha256sum >/dev/null 2>&1; then \
		actual="$$(sha256sum "$(MUSL_TARBALL)" | awk '{print $$1}')"; \
	else \
		actual="$$(shasum -a 256 "$(MUSL_TARBALL)" | awk '{print $$1}')"; \
	fi; \
	if [ "$$actual" != "$(MUSL_SHA256)" ]; then \
		echo "ERROR: musl $(MUSL_VERSION) SHA-256 mismatch!" >&2; \
		echo "  expected: $(MUSL_SHA256)" >&2; \
		echo "  actual:   $$actual" >&2; \
		rm -f "$(MUSL_TARBALL)"; \
		exit 1; \
	fi; \
	echo "[release] Verified musl $(MUSL_VERSION) SHA-256 ($$actual)"; \
	rm -rf "$(MUSL_X64_DIR)/src" "$(MUSL_X64_DIR)/sysroot"; \
	mkdir -p "$(MUSL_X64_DIR)/src" "$(MUSL_X64_DIR)/sysroot"; \
	tar -xzf "$(MUSL_TARBALL)" -C "$(MUSL_X64_DIR)/src"; \
	abs_sysroot="$$(cd "$(MUSL_X64_DIR)/sysroot" && pwd)"; \
	ncpu="$$( (nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4) )"; \
	( cd "$(MUSL_X64_DIR)/src/musl-$(MUSL_VERSION)" && \
		./configure \
			--target=x86_64-linux-musl \
			--prefix="$$abs_sysroot" \
			--disable-shared \
			CC="$(RELEASE_CLANG) --target=x86_64-unknown-linux-musl -fno-stack-protector -mno-red-zone" \
			LIBCC="" \
			AR=ar RANLIB=true >/dev/null && \
		$(MAKE) -j"$$ncpu" install-headers lib/crt1.o lib/crti.o lib/crtn.o >/dev/null && \
		$(MAKE) -j"$$ncpu" lib/libc.a RANLIB=true >/dev/null 2>&1 || true; \
		rm -f lib/libc.a && \
		ar rcS lib/libc.a $$(find obj/src -name '*.lo' | sort) && \
		mkdir -p "$$abs_sysroot/lib" && \
		cp lib/libc.a lib/crt1.o lib/crti.o lib/crtn.o "$$abs_sysroot/lib/" ); \
	touch "$@"

release-musl-x64: $(MUSL_X64_STAMP)

$(LX64_S1_OBJ_DIR)/frontends/cc-pir/%.o: frontends/cc-pir/%.c $(BIN) $(CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(BIN) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Ifrontends/cc-pir -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(LX64_S1_OBJ_DIR)/%.o: %.c $(BIN) $(CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(BIN) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(LX64_S1_BIN_DIR)/pirc: $(LX64_S1_PIRC_OBJS) $(LD_BIN) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_S1_BIN_DIR)
	./$(LD_BIN) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_S1_PIRC_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_S1_BIN_DIR)/pirld: $(LX64_S1_LD_OBJS) $(LD_BIN) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_S1_BIN_DIR)
	./$(LD_BIN) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_S1_LD_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_S1_BIN_DIR)/cc-pir: $(LX64_S1_CC_OBJS) $(LD_BIN) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_S1_BIN_DIR)
	./$(LD_BIN) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_S1_CC_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_OBJ_DIR)/frontends/cc-pir/%.o: frontends/cc-pir/%.c $(LX64_S2_PIRC) $(LX64_S2_CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(LX64_S2_CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(LX64_S2_PIRC) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Ifrontends/cc-pir -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(LX64_OBJ_DIR)/frontends/f77-pir/pir_emit.o: frontends/f77-pir/pir_emit.c $(LX64_S2_PIRC) $(LX64_S2_CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(LX64_S2_CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(LX64_S2_PIRC) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Ifrontends/f77-pir -D_POSIX_C_SOURCE=200809L -DF77_PIR_REPO_ROOT=\"\" -c $< -o $@

$(LX64_OBJ_DIR)/frontends/f77-pir/pir_data.o: frontends/f77-pir/pir_data.c $(LX64_S2_PIRC) $(LX64_S2_CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(LX64_S2_CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(LX64_S2_PIRC) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Ifrontends/f77-pir -D_POSIX_C_SOURCE=200809L -c $< -o $@

$(LX64_OBJ_DIR)/frontends/f77-pir/%.o: frontends/f77-pir/%.c $(LX64_S2_PIRC) $(LX64_S2_CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(LX64_S2_CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(LX64_S2_PIRC) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Ifrontends/f77-pir -c $< -o $@

$(LX64_OBJ_DIR)/%.o: %.c $(LX64_S2_PIRC) $(LX64_S2_CC_PIR) | $(MUSL_X64_STAMP)
	@mkdir -p $(dir $@)
	./$(LX64_S2_CC_PIR) --target=x86_64-unknown-linux-gnu --pirc=./$(LX64_S2_PIRC) $(RELEASE_OPT) $(LX64_MUSL_SYSINC) -Isrc -D_POSIX_C_SOURCE=200809L -DBOOTSTRAP_NO_LDOUBLE -c $< -o $@

$(LX64_BIN_DIR)/pirc: $(LX64_PIRC_OBJS) $(LX64_S2_PIRLD) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_BIN_DIR)
	./$(LX64_S2_PIRLD) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_PIRC_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_BIN_DIR)/pirld: $(LX64_LD_OBJS) $(LX64_S2_PIRLD) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_BIN_DIR)
	./$(LX64_S2_PIRLD) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_LD_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_BIN_DIR)/pirboot: $(LX64_BOOT_OBJS) $(LX64_S2_PIRLD) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_BIN_DIR)
	./$(LX64_S2_PIRLD) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_BOOT_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_BIN_DIR)/cc-pir: $(LX64_CC_OBJS) $(LX64_S2_PIRLD) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_BIN_DIR)
	./$(LX64_S2_PIRLD) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_CC_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

$(LX64_BIN_DIR)/f77-pir: $(LX64_F77_OBJS) $(LX64_S2_PIRLD) $(MUSL_X64_STAMP)
	@mkdir -p $(LX64_BIN_DIR)
	./$(LX64_S2_PIRLD) --format=elf -e _start \
		$(MUSL_X64_DIR)/sysroot/lib/crt1.o $(MUSL_X64_DIR)/sysroot/lib/crti.o \
		$(LX64_F77_OBJS) \
		$(MUSL_X64_DIR)/sysroot/lib/libc.a $(MUSL_X64_DIR)/sysroot/lib/crtn.o \
		-o $@

release-linux-x64: $(LX64_BIN_DIR)/pirc $(LX64_BIN_DIR)/pirld $(LX64_BIN_DIR)/pirboot $(LX64_BIN_DIR)/cc-pir $(LX64_BIN_DIR)/f77-pir
	@RELEASE_CLANG="$(RELEASE_CLANG)" OPT="$(RELEASE_OPT)" MAKE="$(MAKE)" \
		PIRC_SELFHOST="$(LX64_S2_PIRC)" CC_PIR_SELFHOST="$(LX64_S2_CC_PIR)" PIRLD_SELFHOST="$(LX64_S2_PIRLD)" \
		sh scripts/package_release.sh linux-x64 "$(RELEASE_VERSION)" "$(RELEASE_DIR)"
	@$(MAKE) --no-print-directory release-checksums

release-macos-arm64: $(MACOS_BIN_DIR)/pirc $(MACOS_BIN_DIR)/pirld $(MACOS_BIN_DIR)/pirboot $(MACOS_BIN_DIR)/cc-pir $(MACOS_BIN_DIR)/f77-pir
	@RELEASE_CLANG="$(RELEASE_CLANG)" OPT="$(RELEASE_OPT)" MAKE="$(MAKE)" \
		sh scripts/package_release.sh macos-arm64 "$(RELEASE_VERSION)" "$(RELEASE_DIR)"
	@$(MAKE) --no-print-directory release-checksums

release-checksums:
	@set -e; \
	if ls "$(RELEASE_DIR)"/pirc-$(RELEASE_VERSION)-*.tar.gz >/dev/null 2>&1; then \
		if command -v sha256sum >/dev/null 2>&1; then \
			(cd "$(RELEASE_DIR)" && sha256sum pirc-$(RELEASE_VERSION)-*.tar.gz > SHA256SUMS.txt); \
		else \
			(cd "$(RELEASE_DIR)" && shasum -a 256 pirc-$(RELEASE_VERSION)-*.tar.gz > SHA256SUMS.txt); \
		fi; \
		cat "$(RELEASE_DIR)/SHA256SUMS.txt"; \
	fi

release: release-linux-x64
	@set -e; \
	if [ "$$(uname -s)" = "Darwin" ] && [ "$$(uname -m)" = "arm64" ]; then \
		$(MAKE) --no-print-directory release-macos-arm64; \
	else \
		echo "[release] Skipping aarch64-apple-darwin on $$(uname -s)/$$(uname -m) (build macOS release on Apple Silicon macOS)"; \
	fi

# Scientific benchmark suite (Mainframe C/F77, Secondary Ada/Modula-2/Algol 68, 7-target Embedded C)
bench-mainframe-c: $(BIN) cc-pir
	bash tests/bench_suite/mainframe_c/run_mainframe_c.sh

bench-mainframe-f77: $(BIN) f77-pir
	bash tests/bench_suite/mainframe_f77/run_mainframe_f77.sh

bench-secondary: $(BIN) ada-pir m2-pir a68-pir
	bash tests/bench_suite/run_all.sh secondary

bench-embedded: $(BIN) $(LD_BIN) cc-pir
	bash tests/bench_suite/embedded_c/run_embedded_c.sh

bench-all: $(BIN) $(LD_BIN) cc-pir f77-pir ada-pir m2-pir a68-pir
	bash tests/bench_suite/run_all.sh all

clean:
	rm -rf $(BUILD_DIR)
	$(MAKE) -C frontends/cc-pir -f Makefile.pir clean
	$(MAKE) -C frontends/f77-pir clean
	$(MAKE) -C frontends/a68-pir clean
	$(MAKE) -C frontends/pl1-pir clean
	$(MAKE) -C frontends/basic-pir clean
	$(MAKE) -C frontends/cobol-pir clean
	$(MAKE) -C tests/tools clean
	$(MAKE) -C tests/c99_conformance clean
	$(MAKE) -C tests/c17_conformance clean
	$(MAKE) -C tests/acvc83 clean
