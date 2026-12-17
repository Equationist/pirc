# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Makefile for p5-pir: Pure-PML zero-binary-bootstrap Pascal-P5 (ISO/IEC 7185) -> PIR compiler
# Builds bin/p5-pir + self-hosted bin/pcom directly from Pascal-P5 sources using only
# make, CC, ar, linker, POSIX sh/awk, $(ROOT)/build/pirc, and $(ROOT)/build/pirboot
# (zero Stage-0 compiler code, zero prebuilt Pascal binaries).

ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
AR               ?= ar
C99_FLAGS        := -std=c99 -D_POSIX_C_SOURCE=200809L -O2 \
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
BOOT_PML         := $(ROOT)/boot/pascal.pml
STAGE2_DIR       := build/stage2
STAGE3_DIR       := build/stage3
RT_OUT           := build/runtime/$(TARGET)
RT_LIB           := $(RT_OUT)/libp5rt.a

PCOM_SRC         := src/pcom.pas
MPB_INC          := src/mpb64.inc
PCOM_PP          := $(STAGE2_DIR)/pcom_pp.pas

STAGE1_PIR       := $(BOOT_DIR)/pcom_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/pcom_s1.o
STAGE1_BIN       := $(BOOT_DIR)/pcom_s1

DRIVER_BIN       := bin/p5-pir
PCOM_BIN         := bin/pcom

RT_P5_C          := runtime/p5_pir_rt.c
RT_PIR_C         := $(ROOT)/runtime/pir_rt.c
RT_P5_OBJ        := $(RT_OUT)/p5_pir_rt.o
RT_PIR_OBJ       := $(RT_OUT)/pir_rt.o

.DELETE_ON_ERROR:

.PHONY: all stage1 runtime fixpoint clean distclean

all: $(DRIVER_BIN) $(PCOM_BIN) $(RT_LIB)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# ---- Runtime archive (libp5rt.a = p5_pir_rt.o + pir_rt.o) ----
$(RT_P5_OBJ): $(RT_P5_C)
	@mkdir -p $(RT_OUT)
	$(CC) $(C99_FLAGS) -c $< -o $@

$(RT_PIR_OBJ): $(RT_PIR_C)
	@mkdir -p $(RT_OUT)
	$(CC) $(C99_FLAGS) -c $< -o $@

$(RT_LIB): $(RT_P5_OBJ) $(RT_PIR_OBJ)
	$(AR) rcs $@ $(RT_P5_OBJ) $(RT_PIR_OBJ)

runtime: $(RT_LIB)

# ---- Driver binary (bin/p5-pir = p5_driver.c + p5_to_pir.c) ----
$(DRIVER_BIN): src/p5_driver.c src/p5_to_pir.c src/p5_to_pir.h
	@mkdir -p bin
	$(CC) $(C99_FLAGS) src/p5_driver.c src/p5_to_pir.c -o $@.tmp
	@mv -f $@.tmp $@

# ---- Stage 1: Pure declarative PML (pirboot + boot/pascal.pml) -> pcom Stage 1 ----
$(STAGE1_PIR): $(BOOT_PML) $(PCOM_SRC) $(MPB_INC) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[p5-pir] Stage 1: pirboot (pure PML) -> $(STAGE1_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(BOOT_PML) $(PCOM_SRC) -I src -DWRDSIZ64 --target=$(TARGET) -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(RT_LIB)
	$(CC) $(STAGE1_OBJ) $(RT_LIB) -o $@ -lm

stage1: $(STAGE1_BIN)

# ---- POSIX awk preprocessor for self-compiling pcom.pas (WRDSIZ64 + SELF_COMPILE) ----
$(PCOM_PP): $(PCOM_SRC) $(MPB_INC)
	@mkdir -p $(STAGE2_DIR)
	@awk -v incdir="src" ' \
		BEGIN { defs["WRDSIZ64"]=1; defs["SELF_COMPILE"]=1; sp=1; st[1]=1; } \
		/^[[:space:]]*#if[[:space:]]+/ { \
			sp++; st[sp]=0; next; \
		} \
		/^[[:space:]]*#ifdef[[:space:]]+/ { \
			s=$$2; sp++; st[sp]=(st[sp-1] && (s in defs)) ? 1 : 0; next; \
		} \
		/^[[:space:]]*#ifndef[[:space:]]+/ { \
			s=$$2; sp++; st[sp]=(st[sp-1] && !(s in defs)) ? 1 : 0; next; \
		} \
		/^[[:space:]]*#else/ { \
			st[sp]=((sp < 2 || st[sp-1]) && !st[sp]) ? 1 : 0; next; \
		} \
		/^[[:space:]]*#endif/ { \
			if (sp > 1) sp--; next; \
		} \
		/^[[:space:]]*#define[[:space:]]+/ { \
			if (st[sp]) defs[$$2]=1; next; \
		} \
		/^[[:space:]]*#include[[:space:]]+/ { \
			if (st[sp]) { \
				fn=$$2; gsub(/"/, "", fn); \
				path=incdir "/" fn; \
				while ((getline line < path) > 0) print line; \
				close(path); \
			} \
			next; \
		} \
		{ if (st[sp]) print; } \
	' $(PCOM_SRC) > $@

# ---- Stage 2: Self-hosted Pascal-P5 compiler (bin/pcom) ----
$(PCOM_BIN): $(STAGE1_BIN) $(DRIVER_BIN) $(PCOM_PP) $(RT_LIB) $(PIRC_ABS)
	@mkdir -p bin $(STAGE2_DIR)
	@echo "[p5-pir] Stage 2: pcom_s1 -> $(PCOM_BIN) ($(TARGET))..."
	./$(DRIVER_BIN) --pcom=$(STAGE1_BIN) --target=$(TARGET) \
		--emit-pcode $(STAGE2_DIR)/pcom.p5 -o $(STAGE2_DIR)/pcom.pir $(PCOM_PP)
	$(PIRC_ABS) --verify-hir $(STAGE2_DIR)/pcom.pir
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $(STAGE2_DIR)/pcom.pir -o $(STAGE2_DIR)/pcom.o
	$(CC) $(STAGE2_DIR)/pcom.o $(RT_LIB) -o $@.tmp -lm
	@mv -f $@.tmp $@

# ---- Fixpoint verification: Stage 2 P5/PIR == Stage 3 P5/PIR (0-byte diff) ----
fixpoint: $(DRIVER_BIN) $(PCOM_BIN) $(PCOM_PP)
	@rm -rf $(STAGE3_DIR)
	@mkdir -p $(STAGE3_DIR)
	@echo "[p5-pir] Fixpoint: compiling pcom.pas with self-hosted Stage 2 $(PCOM_BIN)..."
	./$(DRIVER_BIN) --target=$(TARGET) \
		--emit-pcode $(STAGE3_DIR)/pcom.p5 -o $(STAGE3_DIR)/pcom.pir $(PCOM_PP)
	@diff -u $(STAGE2_DIR)/pcom.p5 $(STAGE3_DIR)/pcom.p5
	@diff -u $(STAGE2_DIR)/pcom.pir $(STAGE3_DIR)/pcom.pir
	@echo "[p5-pir] FIXPOINT OK: Stage 2 and Stage 3 emitted byte-identical P5-IR + PIR ($$(wc -c < $(STAGE3_DIR)/pcom.pir | tr -d ' ') bytes PIR)"

clean:
	rm -rf bin $(BOOT_DIR) $(STAGE2_DIR) $(STAGE3_DIR) build/runtime build/test_out build/p5_to_pir

distclean: clean
	rm -rf build
