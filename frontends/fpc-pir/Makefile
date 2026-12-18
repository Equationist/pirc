# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for fpc-pir: Zero-binary-bootstrap FreePascal 3.2.4 -> PIR v1.0.0 backend.
# Reuses $(ROOT)/boot/blaise.pml + $(ROOT)/boot/stage0/blaise_s0.pas (--fpc-rt)
# to bootstrap unmodified upstream FreePascal 3.2.4 with zero prebuilt fpc binary.
ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
RT_CFLAGS        := -std=c99 -O2 -Wall -Wextra -Werror
PIR_RT_CFLAGS    := -std=c99 -O2

include ../common/host_target.mk

FPC_REPO         ?= https://gitlab.com/freepascal.org/fpc/source.git
FPC_TAG          ?= release_3_2_4
UPSTREAM_DIR     := build/upstream
FPC_SRC          ?= $(abspath $(UPSTREAM_DIR)/fpc)
FPC_SRC_ABS      := $(abspath $(FPC_SRC))
FPC_COMP_DIR     := $(FPC_SRC_ABS)/compiler
FPC_CPU_DIR      := $(FPC_COMP_DIR)/aarch64
FPC_SYS_DIR      := $(FPC_COMP_DIR)/systems
FPC_CHARMAPS_DIR := $(FPC_SRC_ABS)/rtl/charmaps

PIRC_ABS         := $(abspath $(PIRC))
PIRBOOT_ABS      := $(abspath $(PIRBOOT))

BOOT_DIR         := build/boot
RTL_S1_DIR       := build/rtl_cache_s1
RTL_CACHE_DIR    := build/rtl_cache
STAGE2_DIR       := build/stage2
STAGE3_DIR       := build/stage3
STAGE4_DIR       := build/stage4

STAGE0_PML       := $(ROOT)/boot/blaise.pml
STAGE0_SRC       := $(ROOT)/boot/stage0/blaise_s0.pas
STAGE0_PIR       := $(BOOT_DIR)/blaise_s0.pir
STAGE0_OBJ       := $(BOOT_DIR)/blaise_s0.o
STAGE0_BIN       := $(BOOT_DIR)/blaise_s0

STAGE1_PIR       := $(BOOT_DIR)/fpc_pir_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/fpc_pir_s1.o
STAGE1_RT_OBJ    := $(BOOT_DIR)/fpc_pir_rt.o
STAGE1_PIRRT_OBJ := $(BOOT_DIR)/pir_rt.o
STAGE1_PIROS_OBJ := $(BOOT_DIR)/pir_os.o
STAGE1_BIN       := $(BOOT_DIR)/fpc_pir_s1
STAGE2_BIN       := $(BOOT_DIR)/fpc_pir_s2

TARGET_PAL        = $(shell $(PIRC_ABS) --target=$(TARGET) --print-target-info 2>/dev/null | sed -n 's/^pal=//p')
PAL_LDFLAGS       = $(if $(filter posix,$(TARGET_PAL)),-lpthread -lm,$(if $(filter win32,$(TARGET_PAL)),-lm,))

BIN              := bin/fpc-pir
PAS_SRCS         := $(wildcard src/*.pas)
RTL_SHIM_DIR     := $(abspath runtime/fpc_rtl_shim)
RTL_SHIM_SRCS    := $(wildcard runtime/fpc_rtl_shim/*.pas)
RTL_UNITS        := objpas strings math dos baseunix unix sysutils charset unixcp fpwidestring fpintres si_c
RT_C             := runtime/fpc_pir_rt.c
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c

FPC_DEFS         := -dAARCH64 -dNOAGCPUGAS -dNoRaarmgas -dNoDbgDwarf

.DELETE_ON_ERROR:

.PHONY: all upstream stage0 stage1 stage2 rtl stage3 fixpoint test clean distclean

all: $(BIN)

# Ensure host pirc and pirboot exist when not overridden
$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# Read-only clone of unmodified upstream FreePascal 3.2.4 (gitignored, never modified)
$(FPC_COMP_DIR)/compiler.pas:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[fpc-pir] Cloning upstream FreePascal $(FPC_TAG) (read-only, not vendored)..."
	@git clone --depth 1 --branch "$(FPC_TAG)" "$(FPC_REPO)" "$(FPC_SRC_ABS)"

upstream: $(FPC_COMP_DIR)/compiler.pas

# ---- Stage 0: Shared PML declarative bootstrapper -> stage-0 Pascal compiler ----
$(STAGE0_PIR): $(STAGE0_PML) $(STAGE0_SRC) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[fpc-pir] Stage 0: pirboot -> $(STAGE0_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(STAGE0_PML) $(STAGE0_SRC) --target=$(TARGET) -o $@

$(STAGE0_OBJ): $(STAGE0_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) -O1 -c $< -o $@

$(STAGE0_BIN): $(STAGE0_OBJ)
	$(CC) $< -o $@ -lm

stage0: $(STAGE0_BIN)

# ---- Runtime object files ----
$(STAGE1_RT_OBJ): $(RT_C) $(ROOT)/runtime/pir_os.h $(ROOT)/frontends/common/pir_rt_common.h
	@mkdir -p $(BOOT_DIR)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(STAGE1_PIRRT_OBJ): $(PIR_RT_C)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(PIR_RT_CFLAGS) -c $< -o $@

$(STAGE1_PIROS_OBJ): $(ROOT)/runtime/pir_os.h $(PIRC_ABS)
	@mkdir -p $(BOOT_DIR)
	@pal_rel="$$($(PIRC_ABS) --target=$(TARGET) --print-target-info | sed -n 's/^rt_pal=//p')"; \
	if [ -z "$$pal_rel" ]; then echo "[fpc-pir] error: pirc --print-target-info returned empty rt_pal" >&2; exit 1; fi; \
	$(CC) $(PIR_RT_CFLAGS) -c "$(ROOT)/$$pal_rel" -o $@

# ---- Stage 1: Stage-0 compiler (--fpc-rt) -> fpc-pir Stage 1 ----
$(STAGE1_PIR): $(STAGE0_BIN) $(PAS_SRCS) $(RTL_SHIM_SRCS) | $(FPC_COMP_DIR)/compiler.pas
	@mkdir -p $(BOOT_DIR)
	@echo "[fpc-pir] Stage 1: blaise_s0 --fpc-rt -> $(STAGE1_PIR) ($(TARGET))..."
	$(STAGE0_BIN) --fpc-rt --target=$(TARGET) \
		-Fu$(abspath src) \
		-Fu$(RTL_SHIM_DIR) \
		-Fu$(FPC_COMP_DIR) \
		-Fu$(FPC_CPU_DIR) \
		-Fu$(FPC_SYS_DIR) \
		-Fi$(FPC_COMP_DIR) \
		-Fi$(FPC_CPU_DIR) \
		-dFPC_PIR_STAGE0 $(FPC_DEFS) \
		$(abspath src/fpc_pir.pas) -o $@
	$(PIRC_ABS) --verify-hir $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --target=$(TARGET) -O1 -c $< -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ)
	$(CC) $^ -o $@ $(PAL_LDFLAGS)

stage1: $(STAGE1_BIN)

# ---- Stage-1 RTL shim cache (for Stage 2) ----
$(RTL_S1_DIR)/si_c.o: $(STAGE1_BIN) $(RTL_SHIM_SRCS) $(PIRC_ABS)
	@rm -rf $(RTL_S1_DIR) && mkdir -p $(RTL_S1_DIR)
	@echo "[fpc-pir] Building Stage-1 RTL shim cache in $(RTL_S1_DIR)..."
	$(STAGE1_BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) -Us \
		-Fu$(RTL_SHIM_DIR) -FE$(abspath $(RTL_S1_DIR)) -FU$(abspath $(RTL_S1_DIR)) \
		$(RTL_SHIM_DIR)/system.pas
	@for u in $(RTL_UNITS); do \
		$(STAGE1_BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) \
			-Fu$(abspath $(RTL_S1_DIR)) -Fu$(RTL_SHIM_DIR) \
			-FE$(abspath $(RTL_S1_DIR)) -FU$(abspath $(RTL_S1_DIR)) \
			"$(RTL_SHIM_DIR)/$$u.pas" || exit 1; \
	done
	@for p in $(RTL_S1_DIR)/*.pir; do \
		o="$${p%.pir}.o"; \
		$(PIRC_ABS) --verify-hir "$$p" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O1 -c "$$p" -o "$$o" || exit 1; \
	done

# ---- Stage 2: First full real-FPC compiler built by Stage 1 ----
$(STAGE2_BIN): $(STAGE1_BIN) $(RTL_S1_DIR)/si_c.o $(PAS_SRCS) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) $(PIRC_ABS) | $(FPC_COMP_DIR)/compiler.pas
	@mkdir -p $(BOOT_DIR)
	@rm -rf $(STAGE2_DIR) && mkdir -p $(STAGE2_DIR)
	@echo "[fpc-pir] Stage 2: fpc_pir_s1 -> $(STAGE2_BIN) ($(TARGET))..."
	@ulimit -n 4096 2>/dev/null || true; \
	$(STAGE1_BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) \
		-Fu$(abspath $(RTL_S1_DIR)) \
		-Fu$(abspath src) \
		-Fu$(FPC_COMP_DIR) \
		-Fu$(FPC_CPU_DIR) \
		-Fu$(FPC_SYS_DIR) \
		-Fu$(FPC_CHARMAPS_DIR) \
		-Fi$(FPC_COMP_DIR) \
		-Fi$(FPC_CPU_DIR) \
		$(FPC_DEFS) \
		-FE$(abspath $(STAGE2_DIR)) -FU$(abspath $(STAGE2_DIR)) \
		$(abspath src/fpc_pir.pas)
	@for p in $(STAGE2_DIR)/*.pir; do \
		o="$${p%.pir}.o"; \
		$(PIRC_ABS) --target=$(TARGET) -O1 -c "$$p" -o "$$o" || exit 1; \
	done
	$(CC) $(STAGE2_DIR)/*.o $(RTL_S1_DIR)/*.o $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) $(PAL_LDFLAGS) -o $@.tmp
	@mv -f $@.tmp $@

stage2: $(STAGE2_BIN)

# ---- Canonical RTL shim PPU + PIR + object cache (built by Stage 2 real FPC) ----
$(RTL_CACHE_DIR)/si_c.o: $(STAGE2_BIN) $(RTL_SHIM_SRCS) $(PIRC_ABS)
	@rm -rf $(RTL_CACHE_DIR) && mkdir -p $(RTL_CACHE_DIR)
	@echo "[fpc-pir] Building RTL shim cache in $(RTL_CACHE_DIR)..."
	$(STAGE2_BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) -Us \
		-Fu$(RTL_SHIM_DIR) -FE$(abspath $(RTL_CACHE_DIR)) -FU$(abspath $(RTL_CACHE_DIR)) \
		$(RTL_SHIM_DIR)/system.pas
	@for u in $(RTL_UNITS); do \
		$(STAGE2_BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) \
			-Fu$(abspath $(RTL_CACHE_DIR)) -Fu$(RTL_SHIM_DIR) \
			-FE$(abspath $(RTL_CACHE_DIR)) -FU$(abspath $(RTL_CACHE_DIR)) \
			"$(RTL_SHIM_DIR)/$$u.pas" || exit 1; \
	done
	@for p in $(RTL_CACHE_DIR)/*.pir; do \
		o="$${p%.pir}.o"; \
		$(PIRC_ABS) --verify-hir "$$p" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O1 -c "$$p" -o "$$o" || exit 1; \
	done

rtl: $(RTL_CACHE_DIR)/si_c.o

# ---- Stage 3: Canonical self-hosted fpc-pir compiler (bin/fpc-pir) ----
$(BIN): $(STAGE2_BIN) $(RTL_CACHE_DIR)/si_c.o $(PAS_SRCS) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) $(PIRC_ABS) | $(FPC_COMP_DIR)/compiler.pas
	@mkdir -p bin
	@rm -rf $(STAGE3_DIR) && mkdir -p $(STAGE3_DIR)
	@echo "[fpc-pir] Stage 3: fpc_pir_s2 -> $(BIN) (self-hosted, $(TARGET))..."
	@ulimit -n 4096 2>/dev/null || true; \
	$(STAGE2_BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) \
		-Fu$(abspath $(RTL_CACHE_DIR)) \
		-Fu$(abspath src) \
		-Fu$(FPC_COMP_DIR) \
		-Fu$(FPC_CPU_DIR) \
		-Fu$(FPC_SYS_DIR) \
		-Fu$(FPC_CHARMAPS_DIR) \
		-Fi$(FPC_COMP_DIR) \
		-Fi$(FPC_CPU_DIR) \
		$(FPC_DEFS) \
		-FE$(abspath $(STAGE3_DIR)) -FU$(abspath $(STAGE3_DIR)) \
		$(abspath src/fpc_pir.pas)
	@for p in $(STAGE3_DIR)/*.pir; do \
		o="$${p%.pir}.o"; \
		$(PIRC_ABS) --verify-hir "$$p" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O1 -c "$$p" -o "$$o" || exit 1; \
	done
	$(CC) $(STAGE3_DIR)/*.o $(RTL_CACHE_DIR)/*.o $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) $(PAL_LDFLAGS) -o $(BIN).tmp
	@mv -f $(BIN).tmp $(BIN)

stage3: $(BIN)

# ---- Fixpoint verification: Stage 3 PIR == Stage 4 PIR (0-byte diff) ----
fixpoint: $(BIN) | $(FPC_COMP_DIR)/compiler.pas
	@rm -rf $(STAGE4_DIR) && mkdir -p $(STAGE4_DIR)
	@echo "[fpc-pir] Fixpoint: Stage 3 ($(BIN)) compiling itself -> $(STAGE4_DIR)..."
	@ulimit -n 4096 2>/dev/null || true; \
	$(BIN) --pirc=$(PIRC_ABS) --no-auto-rtl --per-unit-pir --target=$(TARGET) \
		-Fu$(abspath $(RTL_CACHE_DIR)) \
		-Fu$(abspath src) \
		-Fu$(FPC_COMP_DIR) \
		-Fu$(FPC_CPU_DIR) \
		-Fu$(FPC_SYS_DIR) \
		-Fu$(FPC_CHARMAPS_DIR) \
		-Fi$(FPC_COMP_DIR) \
		-Fi$(FPC_CPU_DIR) \
		$(FPC_DEFS) \
		-FE$(abspath $(STAGE4_DIR)) -FU$(abspath $(STAGE4_DIR)) \
		$(abspath src/fpc_pir.pas)
	@for p in $(STAGE3_DIR)/*.pir; do \
		b="$$(basename "$$p")"; \
		diff -u "$$p" "$(STAGE4_DIR)/$$b" || exit 1; \
	done
	@echo "[fpc-pir] FIXPOINT OK: Stage 3 and Stage 4 emitted byte-identical PIR across $$(ls $(STAGE4_DIR)/*.pir | wc -l | tr -d ' ') units"

test: $(BIN)
	PIRC="$(PIRC_ABS)" bash $(ROOT)/tests/fpc/run_fpc_tests.sh

clean:
	rm -rf bin $(BOOT_DIR) $(RTL_S1_DIR) $(RTL_CACHE_DIR) $(STAGE2_DIR) $(STAGE3_DIR) $(STAGE4_DIR) build/test_out build/fpc_pir_rt*.o build/pir_rt*.o build/pir_os*.o

distclean: clean
	rm -rf build
