# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for blaise-pir: Zero-binary-bootstrap Blaise ICodeGen -> PIR backend
# Builds bin/blaise-pir from source using only make, CC, linker, POSIX sh,
# $(ROOT)/build/pirc, and $(ROOT)/build/pirboot (no prebuilt Blaise binaries).
ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
RT_CFLAGS        := -std=c99 -O2 -Wall -Wextra -Werror
PIR_RT_CFLAGS    := -std=c99 -O2

include ../common/host_target.mk

BLAISE_REPO      ?= https://github.com/graemeg/blaise.git
BLAISE_COMMIT    ?= 68762431b7224e1bb72a27e2b5f12b983c7bbe18
UPSTREAM_DIR     := build/upstream
BLAISE_SRC       ?= $(abspath $(UPSTREAM_DIR)/blaise)
BLAISE_SRC_ABS   := $(abspath $(BLAISE_SRC))
BLAISE_COMP_DIR  := $(BLAISE_SRC_ABS)/compiler/src/main/pascal
BLAISE_STD_DIR   := $(BLAISE_SRC_ABS)/stdlib/src/main/pascal

PIRC_ABS         := $(abspath $(PIRC))
PIRBOOT_ABS      := $(abspath $(PIRBOOT))

BOOT_DIR         := build/boot
STAGE0_PML       := $(ROOT)/boot/blaise.pml
STAGE0_SRC       := $(ROOT)/boot/stage0/blaise_s0.pas
STAGE0_PIR       := $(BOOT_DIR)/blaise_s0.pir
STAGE0_OBJ       := $(BOOT_DIR)/blaise_s0.o
STAGE0_BIN       := $(BOOT_DIR)/blaise_s0

STAGE1_PIR       := $(BOOT_DIR)/blaise_pir_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/blaise_pir_s1.o
STAGE1_RT_OBJ    := $(BOOT_DIR)/blaise_pir_rt.o
STAGE1_PIRRT_OBJ := $(BOOT_DIR)/pir_rt.o
STAGE1_PIROS_OBJ := $(BOOT_DIR)/pir_os.o
STAGE1_BIN       := $(BOOT_DIR)/blaise_pir_s1

TARGET_PAL        = $(shell "$(PIRC_ABS)" --target="$(TARGET)" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')
PAL_LDFLAGS       = $(if $(filter posix,$(TARGET_PAL)),-lpthread,) $(if $(filter win32 baremetal uefi,$(TARGET_PAL)),,-lm)

FIXPOINT_S1_PIR  := $(BOOT_DIR)/fixpoint_s1.pir
FIXPOINT_S2_PIR  := $(BOOT_DIR)/fixpoint_s2.pir

BIN              := bin/blaise-pir
PAS_SRCS         := $(wildcard src/*.pas)
RT_C             := runtime/blaise_pir_rt.c
RT_COMMON_H      := $(ROOT)/frontends/common/pir_rt_common.h
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
PIR_OS_H         := $(ROOT)/runtime/pir_os.h
PIR_OS_INC       := $(ROOT)/runtime/pir_os_common.inc
PIR_OS_SRCS      := $(wildcard $(ROOT)/runtime/pir_os_*.c)

.DELETE_ON_ERROR:

.PHONY: all stage0 stage1 fixpoint clean distclean upstream

all: $(BIN)

# Ensure host pirc and pirboot exist when not overridden
$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# Fallback clone of unmodified upstream Blaise Pascal sources (pinned to BLAISE_COMMIT)
$(BLAISE_COMP_DIR)/Blaise.pas:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[blaise-pir] Cloning upstream Blaise sources at $(BLAISE_COMMIT) (read-only, not vendored)..."
	@git clone "$(BLAISE_REPO)" "$(BLAISE_SRC_ABS)"
	@git -C "$(BLAISE_SRC_ABS)" checkout --detach "$(BLAISE_COMMIT)"

upstream: $(BLAISE_COMP_DIR)/Blaise.pas

# ---- Stage 0: PML declarative bootstrapper -> stage-0 Blaise compiler ----
$(STAGE0_PIR): $(STAGE0_PML) $(STAGE0_SRC) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[blaise-pir] Stage 0: pirboot -> $(STAGE0_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(STAGE0_PML) $(STAGE0_SRC) --target=$(TARGET) -o $@

$(STAGE0_OBJ): $(STAGE0_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE0_BIN): $(STAGE0_OBJ)
	$(CC) $< -o $@ -lm

stage0: $(STAGE0_BIN)

# ---- Stage 1: Stage-0 compiler -> blaise-pir Stage 1 ----
$(STAGE1_PIR): $(STAGE0_BIN) $(PAS_SRCS) | $(BLAISE_COMP_DIR)/Blaise.pas
	@mkdir -p $(BOOT_DIR)
	@echo "[blaise-pir] Stage 1: blaise_s0 -> $(STAGE1_PIR) ($(TARGET))..."
	$(STAGE0_BIN) --blaise-rt --target=$(TARGET) \
		--unit-path src \
		--unit-path $(BLAISE_COMP_DIR) \
		--unit-path $(BLAISE_STD_DIR) \
		src/blaise_pir.pas -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_RT_OBJ): $(RT_C) $(RT_COMMON_H) $(PIR_OS_H)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(STAGE1_PIRRT_OBJ): $(PIR_RT_C)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(PIR_RT_CFLAGS) -c $< -o $@

$(STAGE1_PIROS_OBJ): $(PIR_OS_H) $(PIR_OS_INC) $(PIR_OS_SRCS) $(PIRC_ABS)
	@mkdir -p $(BOOT_DIR)
	@pal_rel="$$("$(PIRC_ABS)" --target="$(TARGET)" --print-target-info | sed -n 's/^rt_pal=//p')"; \
	if [ -z "$$pal_rel" ]; then echo "[blaise-pir] error: pirc --print-target-info returned empty rt_pal" >&2; exit 1; fi; \
	$(CC) $(PIR_RT_CFLAGS) -c "$(ROOT)/$$pal_rel" -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ)
	$(CC) $^ -o $@ $(PAL_LDFLAGS)

stage1: $(STAGE1_BIN)

# ---- Stage 2: Self-hosted full blaise-pir compiler (bin/blaise-pir) ----
$(BIN): $(STAGE1_BIN) $(PAS_SRCS) $(RT_C) $(RT_COMMON_H) $(PIR_RT_C) $(PIR_OS_H) $(PIR_OS_INC) $(PIR_OS_SRCS) $(PIRC_ABS) | $(BLAISE_COMP_DIR)/Blaise.pas
	@mkdir -p bin
	@echo "[blaise-pir] Stage 2: blaise_pir_s1 -> $(BIN) ($(TARGET))..."
	cd $(ROOT) && PIRC="$(PIRC_ABS)" CC="$(CC)" "$(abspath $(STAGE1_BIN))" \
		-O2 --target=$(TARGET) \
		--unit-path "$(abspath src)" \
		--unit-path "$(BLAISE_COMP_DIR)" \
		--unit-path "$(BLAISE_STD_DIR)" \
		"$(abspath src/blaise_pir.pas)" -o "$(abspath $(BIN).tmp)"
	@mv -f $(BIN).tmp $(BIN)

# ---- Fixpoint verification: Stage 1 PIR == Stage 2 PIR (0-byte diff) ----
fixpoint: $(STAGE1_BIN) $(BIN) | $(BLAISE_COMP_DIR)/Blaise.pas
	@mkdir -p $(BOOT_DIR)
	@echo "[blaise-pir] Fixpoint: emitting PIR with Stage 1 and Stage 2..."
	cd $(ROOT) && PIRC="$(PIRC_ABS)" "$(abspath $(STAGE1_BIN))" \
		--emit-pir --target=$(TARGET) \
		--unit-path "$(abspath src)" \
		--unit-path "$(BLAISE_COMP_DIR)" \
		--unit-path "$(BLAISE_STD_DIR)" \
		"$(abspath src/blaise_pir.pas)" -o "$(abspath $(FIXPOINT_S1_PIR))"
	cd $(ROOT) && PIRC="$(PIRC_ABS)" "$(abspath $(BIN))" \
		--emit-pir --target=$(TARGET) \
		--unit-path "$(abspath src)" \
		--unit-path "$(BLAISE_COMP_DIR)" \
		--unit-path "$(BLAISE_STD_DIR)" \
		"$(abspath src/blaise_pir.pas)" -o "$(abspath $(FIXPOINT_S2_PIR))"
	@diff -u $(FIXPOINT_S1_PIR) $(FIXPOINT_S2_PIR)
	@echo "[blaise-pir] FIXPOINT OK: Stage 1 and Stage 2 emitted byte-identical PIR ($$(wc -c < $(FIXPOINT_S2_PIR) | tr -d ' ') bytes)"

clean:
	rm -rf bin $(BOOT_DIR) build/unit-cache build/rt_cache build/test_out

distclean: clean
	rm -rf build
