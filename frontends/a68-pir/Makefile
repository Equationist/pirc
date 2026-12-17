# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Makefile for a68-pir: 100% Self-Hosted Algol 68RS -> PIR v1.0.0 Compiler.
# Pure-PML zero-binary bootstrap directly from vendored DRA/RSRE rscompiler.a68
# and a68_pir.a68 (zero C compiler code, zero prebuilt Algol 68 binaries).

ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
AR               ?= ar
RT_CFLAGS        := -std=c99 -D_POSIX_C_SOURCE=200809L -O2 \
                    -Wall -Wextra -Werror -Wswitch-enum -Wconversion \
                    -Wshadow -Wstrict-prototypes -Wmissing-prototypes

HOST_ARCH        := $(shell uname -m)
HOST_OS          := $(shell uname -s)

ifeq ($(HOST_ARCH),arm64)
  TRIPLE_ARCH    := aarch64
else ifeq ($(HOST_ARCH),aarch64)
  TRIPLE_ARCH    := aarch64
else ifeq ($(HOST_ARCH),amd64)
  TRIPLE_ARCH    := x86_64
else ifeq ($(HOST_ARCH),x86_64)
  TRIPLE_ARCH    := x86_64
else
  TRIPLE_ARCH    := $(HOST_ARCH)
endif

ifeq ($(HOST_OS),Darwin)
  TARGET         ?= $(TRIPLE_ARCH)-apple-darwin
else ifeq ($(HOST_OS),FreeBSD)
  TARGET         ?= $(TRIPLE_ARCH)-unknown-freebsd
else ifeq ($(HOST_OS),OpenBSD)
  TARGET         ?= $(TRIPLE_ARCH)-unknown-openbsd
else ifeq ($(HOST_OS),NetBSD)
  TARGET         ?= $(TRIPLE_ARCH)-unknown-netbsd
else
  TARGET         ?= $(TRIPLE_ARCH)-unknown-linux-gnu
endif

PIRC_ABS         := $(abspath $(PIRC))
PIRBOOT_ABS      := $(abspath $(PIRBOOT))

BOOT_DIR         := build/boot
BOOT_PML         := $(ROOT)/boot/algol68.pml

STAGE1_PIR       := $(BOOT_DIR)/a68_pir_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/a68_pir_s1.o
STAGE1_BIN       := $(BOOT_DIR)/a68_pir_s1

STAGE2_DIR       := build/stage2
STAGE2_BIN       := $(STAGE2_DIR)/a68-pir

STAGE3_DIR       := build/stage3
STAGE4_DIR       := build/stage4

RT_OUT           := build/runtime/$(TARGET)
RT_LIB           := $(RT_OUT)/liba68rt.a
RT_OBJ           := $(RT_OUT)/a68_pir_rt.o
PIR_RT_OBJ       := $(RT_OUT)/pir_rt.o

STDLIB_OUT       := build/stdlib/$(TARGET)
STDLIB_LIB       := $(STDLIB_OUT)/liba68stdlib.a

BIN              := bin/a68-pir
RT_C             := runtime/a68_pir_rt.c
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
COMP_SRCS        := src/rscompiler.a68 src/a68_pir.a68
STDLIB_SRC       := stdlib/standard.a68

.DELETE_ON_ERROR:

.PHONY: all runtime stage1 stage2 stdlib fixpoint clean distclean

all: $(BIN) $(RT_LIB) $(STDLIB_LIB)

runtime: $(RT_LIB)

stage1: $(STAGE1_BIN)

stage2: $(STAGE2_BIN)

stdlib: $(STDLIB_LIB)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# ---- Runtime Library (strict C99, zero external deps) ----
$(RT_OBJ): $(RT_C)
	@mkdir -p $(RT_OUT)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(PIR_RT_OBJ): $(PIR_RT_C)
	@mkdir -p $(RT_OUT)
	$(CC) -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -c $< -o $@

$(RT_LIB): $(RT_OBJ) $(PIR_RT_OBJ)
	$(AR) rcs $@ $^

# ---- Stage 1: Pure declarative PML (pirboot + boot/algol68.pml) ----
$(STAGE1_PIR): $(BOOT_PML) $(COMP_SRCS) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[a68-pir] Stage 1: pirboot (pure PML) -> $(STAGE1_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(BOOT_PML) $(COMP_SRCS) --target=$(TARGET) -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(RT_LIB)
	$(CC) -O2 $(STAGE1_OBJ) $(RT_LIB) -lm -o $@

# ---- Stage 2: Stage 1 compiles rscompiler.a68 + a68_pir.a68 ----
$(STAGE2_DIR)/rscompiler.pir $(STAGE2_DIR)/rscompiler.a68m: $(STAGE1_BIN) src/rscompiler.a68
	@mkdir -p $(STAGE2_DIR)
	@echo "[a68-pir] Stage 2: compiling src/rscompiler.a68..."
	./$(STAGE1_BIN) --target=$(TARGET) --out-dir $(STAGE2_DIR) src/rscompiler.a68 -o $(STAGE2_DIR)/rscompiler.pir

$(STAGE2_DIR)/a68_pir.pir: $(STAGE1_BIN) $(STAGE2_DIR)/rscompiler.a68m src/a68_pir.a68
	@echo "[a68-pir] Stage 2: compiling src/a68_pir.a68..."
	./$(STAGE1_BIN) --target=$(TARGET) -I $(STAGE2_DIR) src/a68_pir.a68 -o $@

$(STAGE2_DIR)/rscompiler.o: $(STAGE2_DIR)/rscompiler.pir $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE2_DIR)/a68_pir.o: $(STAGE2_DIR)/a68_pir.pir $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE2_BIN): $(STAGE2_DIR)/rscompiler.o $(STAGE2_DIR)/a68_pir.o $(RT_LIB)
	$(CC) -O2 $(STAGE2_DIR)/rscompiler.o $(STAGE2_DIR)/a68_pir.o $(RT_LIB) -lm -o $@

# ---- Stage 3: Stage 2 self-compiles -> bin/a68-pir ----
$(STAGE3_DIR)/rscompiler.pir $(STAGE3_DIR)/rscompiler.a68m: $(STAGE2_BIN) src/rscompiler.a68
	@mkdir -p $(STAGE3_DIR)
	@echo "[a68-pir] Stage 3: self-compiling src/rscompiler.a68..."
	./$(STAGE2_BIN) --target=$(TARGET) --out-dir $(STAGE3_DIR) src/rscompiler.a68 -o $(STAGE3_DIR)/rscompiler.pir

$(STAGE3_DIR)/a68_pir.pir: $(STAGE2_BIN) $(STAGE3_DIR)/rscompiler.a68m src/a68_pir.a68
	@echo "[a68-pir] Stage 3: self-compiling src/a68_pir.a68..."
	./$(STAGE2_BIN) --target=$(TARGET) -I $(STAGE3_DIR) src/a68_pir.a68 -o $@

$(STAGE3_DIR)/rscompiler.o: $(STAGE3_DIR)/rscompiler.pir $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE3_DIR)/a68_pir.o: $(STAGE3_DIR)/a68_pir.pir $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(BIN): $(STAGE3_DIR)/rscompiler.o $(STAGE3_DIR)/a68_pir.o $(RT_LIB)
	@mkdir -p bin
	$(CC) -O2 $(STAGE3_DIR)/rscompiler.o $(STAGE3_DIR)/a68_pir.o $(RT_LIB) -lm -o $@
	@echo "[a68-pir] Built 100% self-hosted $(BIN) ($(TARGET))"

# ---- Standard Library ----
$(STDLIB_OUT)/standard.pir $(STDLIB_OUT)/standard.a68m: $(BIN) $(STDLIB_SRC)
	@mkdir -p $(STDLIB_OUT)
	@echo "[a68-pir] Building stdlib: $(STDLIB_SRC) ($(TARGET))..."
	./$(BIN) --target=$(TARGET) --out-dir $(STDLIB_OUT) $(STDLIB_SRC) -o $(STDLIB_OUT)/standard.pir

$(STDLIB_OUT)/standard.o: $(STDLIB_OUT)/standard.pir $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STDLIB_LIB): $(STDLIB_OUT)/standard.o
	$(AR) rcs $@ $^

# ---- Stage 4: 0-byte Fixpoint Verification (Stage 3 == Stage 4) ----
fixpoint: $(BIN)
	@mkdir -p $(STAGE4_DIR)
	@echo "[a68-pir] Stage 4: verifying 0-byte self-hosting fixpoint..."
	./$(BIN) --target=$(TARGET) --out-dir $(STAGE4_DIR) src/rscompiler.a68 -o $(STAGE4_DIR)/rscompiler.pir
	./$(BIN) --target=$(TARGET) -I $(STAGE4_DIR) src/a68_pir.a68 -o $(STAGE4_DIR)/a68_pir.pir
	diff -u $(STAGE3_DIR)/rscompiler.a68m $(STAGE4_DIR)/rscompiler.a68m
	diff -u $(STAGE3_DIR)/rscompiler.pir $(STAGE4_DIR)/rscompiler.pir
	diff -u $(STAGE3_DIR)/a68_pir.pir $(STAGE4_DIR)/a68_pir.pir
	@echo "[a68-pir] PASS: 0-byte self-hosting fixpoint verified (Stage 3 == Stage 4)!"

clean:
	rm -rf build bin

distclean: clean
