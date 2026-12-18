# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for dmd-pir: Zero-binary-bootstrap DMD v2.114.0 frontend -> PIR v1.0.0 HIR bridge
# Builds bin/dmd-pir from source using only make, CC (C99), linker, POSIX sh,
# $(ROOT)/build/pirc, and $(ROOT)/build/pirboot (zero prebuilt D binaries, zero C++).
ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
RT_CFLAGS        := -std=c99 -O2 -Wall -Wextra -Werror

include ../common/host_target.mk

DMD_VERSION      ?= v2.114.0
DMD_REPO         ?= https://github.com/dlang/dmd.git
UPSTREAM_DIR     := build/upstream
DMD_SRC          ?= $(abspath $(UPSTREAM_DIR)/dmd)
DMD_SRC_ABS      := $(abspath $(DMD_SRC))
DMD_COMP_SRC     := $(DMD_SRC_ABS)/compiler/src
DMD_RES_DIR      := $(DMD_COMP_SRC)/dmd/res
DRUNTIME_SHIM    := $(abspath runtime/druntime_shim)

PIRC_ABS         := $(abspath $(PIRC))
PIRBOOT_ABS      := $(abspath $(PIRBOOT))

# Query canonical PIR PAL source & platform from pirc --print-target-info
RT_PAL_REL       := $(shell test -x "$(PIRC_ABS)" && "$(PIRC_ABS)" --target="$(TARGET)" --print-target-info 2>/dev/null | sed -n 's/^rt_pal=//p')
ifeq ($(strip $(RT_PAL_REL)),)
  RT_PAL_REL     := runtime/pir_os_posix.c
endif
TARGET_PAL       := $(shell test -x "$(PIRC_ABS)" && "$(PIRC_ABS)" --target="$(TARGET)" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')
ifeq ($(strip $(TARGET_PAL)),)
  TARGET_PAL     := posix
endif
ifeq ($(TARGET_PAL),posix)
  LINK_LIBS      := -lpthread -lm
else
  LINK_LIBS      :=
endif

BOOT_DIR         := build/boot
STAGE0_PML       := $(ROOT)/boot/d.pml
STAGE0_SRCS      := $(ROOT)/boot/stage0/d_s0/common.d \
                    $(ROOT)/boot/stage0/d_s0/lex.d \
                    $(ROOT)/boot/stage0/d_s0/ast.d \
                    $(ROOT)/boot/stage0/d_s0/parse_expr.d \
                    $(ROOT)/boot/stage0/d_s0/parse_decl.d \
                    $(ROOT)/boot/stage0/d_s0/types.d \
                    $(ROOT)/boot/stage0/d_s0/ctfe.d \
                    $(ROOT)/boot/stage0/d_s0/sema.d \
                    $(ROOT)/boot/stage0/d_s0/emit.d \
                    $(ROOT)/boot/stage0/d_s0/main.d
STAGE0_PIR       := $(BOOT_DIR)/d_s0.pir
STAGE0_OBJ       := $(BOOT_DIR)/d_s0.o
STAGE0_BIN       := $(BOOT_DIR)/d_s0

STAGE1_PIR       := $(BOOT_DIR)/dmd_pir_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/dmd_pir_s1.o
STAGE1_RT_OBJ    := $(BOOT_DIR)/dmd_pir_rt_dmd.o
STAGE1_PIRRT_OBJ := $(BOOT_DIR)/pir_rt.o
STAGE1_PIROS_OBJ := $(BOOT_DIR)/pir_os.o
STAGE1_BIN       := $(BOOT_DIR)/dmd_pir_s1

STAGE2_PIR       := $(BOOT_DIR)/dmd_pir_s2.pir
STAGE2_OBJ       := $(BOOT_DIR)/dmd_pir_s2.o

FIXPOINT_S2_PIR  := $(BOOT_DIR)/fixpoint_s2.pir
FIXPOINT_S3_OBJ  := $(BOOT_DIR)/dmd_pir_s3.o
FIXPOINT_S3_BIN  := $(BOOT_DIR)/dmd_pir_s3
FIXPOINT_S3_PIR  := $(BOOT_DIR)/fixpoint_s3.pir

BIN              := bin/dmd-pir
BRIDGE_SRCS      := src/pir_writer.d src/pir_types.d src/pir_codegen.d src/main.d
SHIM_SRCS        := $(wildcard \
                    runtime/druntime_shim/*.d \
                    runtime/druntime_shim/core/*.d \
                    runtime/druntime_shim/core/stdc/*.d \
                    runtime/druntime_shim/core/gc/*.d \
                    runtime/druntime_shim/core/internal/gc/impl/conservative/*.d \
                    runtime/druntime_shim/core/thread/*.d \
                    runtime/druntime_shim/core/sys/posix/*.d \
                    runtime/druntime_shim/core/sys/posix/sys/*.d \
                    runtime/druntime_shim/core/sys/windows/*.d)
RT_C             := runtime/dmd_pir_rt.c
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
PIR_OS_C         := $(ROOT)/$(RT_PAL_REL)
PIR_OS_H         := $(ROOT)/runtime/pir_os.h

DMD_FLAGS        := -Isrc \
                    -I$(DRUNTIME_SHIM) \
                    -I$(DMD_COMP_SRC) \
                    -J$(DMD_SRC_ABS) \
                    -J$(DMD_RES_DIR) \
                    -version=MARS -version=NoBackend -version=NoMain -version=CallbackAPI

.DELETE_ON_ERROR:

.PHONY: all stage0 stage1 stage2 fixpoint test clean distclean upstream

all: $(BIN)

# Ensure host pirc and pirboot exist when not overridden
$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# Clone unmodified upstream DMD v2.114.0 sources (read-only, not vendored)
$(DMD_COMP_SRC)/dmd/dmodule.d:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[dmd-pir] Cloning upstream DMD $(DMD_VERSION) source (read-only, not vendored)..."
	@git clone --depth 1 --branch $(DMD_VERSION) "$(DMD_REPO)" "$(DMD_SRC_ABS)"

upstream: $(DMD_COMP_SRC)/dmd/dmodule.d

# ---- Runtime object files (strict C99; DMD_PIR_NO_ALLOCMEMORY avoids collision with dmd.root.rmem._d_allocmemory) ----
$(STAGE1_RT_OBJ): $(RT_C) $(PIR_OS_H)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(RT_CFLAGS) -DDMD_PIR_NO_ALLOCMEMORY -c $< -o $@

$(STAGE1_PIRRT_OBJ): $(PIR_RT_C)
	@mkdir -p $(BOOT_DIR)
	$(CC) -std=c99 -O2 -c $< -o $@

$(STAGE1_PIROS_OBJ): $(PIR_OS_C) $(PIR_OS_H)
	@mkdir -p $(BOOT_DIR)
	$(CC) -std=c99 -O2 -c $< -o $@

# ---- Stage 0: PML declarative bootstrapper -> stage-0 D compiler (d_s0) ----
$(STAGE0_PIR): $(STAGE0_PML) $(STAGE0_SRCS) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[dmd-pir] Stage 0: pirboot -> $(STAGE0_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(STAGE0_PML) $(STAGE0_SRCS) --target=$(TARGET) -o $@

$(STAGE0_OBJ): $(STAGE0_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE0_BIN): $(STAGE0_OBJ)
	$(CC) $< -o $@ -lm

stage0: $(STAGE0_BIN)

# ---- Stage 1: Stage-0 d_s0 compiles unmodified DMD v2.114.0 + dmd-pir bridge -> dmd_pir_s1 ----
$(STAGE1_PIR): $(STAGE0_BIN) $(BRIDGE_SRCS) $(SHIM_SRCS) | $(DMD_COMP_SRC)/dmd/dmodule.d
	@mkdir -p $(BOOT_DIR)
	@echo "[dmd-pir] Stage 1: d_s0 -> $(STAGE1_PIR) ($(TARGET))..."
	$(STAGE0_BIN) $(DMD_FLAGS) --target=$(TARGET) src/main.d -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) -O0 -c $< -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ)
	$(CC) $^ -o $@ $(LINK_LIBS)

stage1: $(STAGE1_BIN)

# ---- Stage 2: Stage-1 dmd_pir_s1 compiles unmodified DMD v2.114.0 + dmd-pir bridge -> bin/dmd-pir ----
$(STAGE2_PIR): $(STAGE1_BIN) $(BRIDGE_SRCS) $(SHIM_SRCS) | $(DMD_COMP_SRC)/dmd/dmodule.d
	@mkdir -p $(BOOT_DIR)
	@echo "[dmd-pir] Stage 2: dmd_pir_s1 -> $(STAGE2_PIR) ($(TARGET))..."
	$(STAGE1_BIN) $(DMD_FLAGS) --target=$(TARGET) --pirc=$(PIRC_ABS) --emit-pir src/main.d -o $@

STAGE2_OPT       ?= -O0

$(STAGE2_OBJ): $(STAGE2_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) $(STAGE2_OPT) -c $< -o $@

$(BIN): $(STAGE2_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ)
	@mkdir -p bin
	$(CC) $^ -o $@.tmp $(LINK_LIBS)
	@mv -f $@.tmp $@
	@echo "[dmd-pir] Built $(BIN) (Stage 2 self-hosted DMD v2.114.0 -> PIR compiler)"

stage2: $(BIN)

# ---- Fixpoint Verification: Stage 2 PIR vs Stage 3 PIR (0-byte self-hosting diff) ----
fixpoint: $(BIN)
	@echo "[dmd-pir] Verifying Stage 2 vs Stage 3 self-hosting fixpoint..."
	$(BIN) $(DMD_FLAGS) --target=$(TARGET) --pirc=$(PIRC_ABS) --emit-pir src/main.d -o $(FIXPOINT_S2_PIR)
	$(PIRC_ABS) --target=$(TARGET) $(STAGE2_OPT) -c $(FIXPOINT_S2_PIR) -o $(FIXPOINT_S3_OBJ)
	$(CC) $(FIXPOINT_S3_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) -o $(FIXPOINT_S3_BIN) $(LINK_LIBS)
	$(FIXPOINT_S3_BIN) $(DMD_FLAGS) --target=$(TARGET) --pirc=$(PIRC_ABS) --emit-pir src/main.d -o $(FIXPOINT_S3_PIR)
	cmp $(FIXPOINT_S2_PIR) $(FIXPOINT_S3_PIR)
	@echo "[dmd-pir] PASS: 0-byte self-hosting fixpoint verified ($(FIXPOINT_S2_PIR) == $(FIXPOINT_S3_PIR))"

test: $(BIN)
	PIRC=$(PIRC_ABS) bash $(ROOT)/tests/dmd/run_dmd_tests.sh

clean:
	rm -rf bin $(BOOT_DIR) build/test_out build/rt_cache

distclean: clean
	rm -rf build
