# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for oberon-pir: Pure-PML zero-binary-bootstrap Project Oberon-07 -> PIR compiler
# Builds bin/oberon-pir directly from unmodified Oberon-07 sources using only make, CC, ar,
# linker, POSIX sh, $(ROOT)/build/pirc, and $(ROOT)/build/pirboot (zero Stage-0 compiler,
# zero prebuilt Oberon binaries).
ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
AR               ?= ar
RT_CFLAGS        := -std=c99 -O2 -Wall -Wextra -Werror
PIR_RT_CFLAGS    := -std=c99 -O2

include ../common/host_target.mk

PIRC_ABS         := $(abspath $(PIRC))
PIRBOOT_ABS      := $(abspath $(PIRBOOT))

BOOT_DIR         := build/boot
BOOT_PML         := $(ROOT)/boot/oberon.pml

STAGE1_PIR       := $(BOOT_DIR)/oberon_pir_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/oberon_pir_s1.o
STAGE1_RT_OBJ    := $(BOOT_DIR)/or_pir_rt.o
STAGE1_PIRRT_OBJ := $(BOOT_DIR)/pir_rt.o
STAGE1_PIROS_OBJ := $(BOOT_DIR)/pir_os.o
STAGE1_BIN       := $(BOOT_DIR)/oberon_pir_s1

TARGET_PAL        = $(shell "$(PIRC_ABS)" --target="$(TARGET)" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')
PAL_LDFLAGS       = $(if $(filter posix,$(TARGET_PAL)),-lpthread -lm,-lm)

STAGE2_DIR       := build/stage2
STAGE3_DIR       := build/stage3
STDLIB_OUT       := build/stdlib/$(TARGET)
STDLIB_LIB       := $(STDLIB_OUT)/liboberonstdlib.a

BIN              := bin/oberon-pir
RT_C             := runtime/or_pir_rt.c
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
PIR_OS_H         := $(ROOT)/runtime/pir_os.h
PIR_BUFIO_H      := $(ROOT)/runtime/pir_rt_bufio.h
PIR_OS_DEPS      := $(PIR_OS_H) $(ROOT)/runtime/pir_os_common.inc $(wildcard $(ROOT)/runtime/pir_os_*.c)

# Dependency-ordered Oberon-07 stdlib modules (ORRT is C-backed, sym-only)
STDLIB_SYM_MODS  := stdlib/ORRT.Mod
STDLIB_BOOT_MODS := \
	stdlib/Args.Mod stdlib/Files.Mod stdlib/Texts.Mod stdlib/Oberon.Mod
STDLIB_CODE_MODS := \
	$(STDLIB_BOOT_MODS) stdlib/Out.Mod stdlib/In.Mod stdlib/Strings.Mod stdlib/Math.Mod

# Dependency-ordered compiler modules (ORPir is the --main CLI driver)
COMP_LIB_MODS    := \
	src/ORS.Mod src/ORB.Mod src/ORL.Mod src/ORG.Mod src/ORP.Mod
COMP_MAIN_MOD    := src/ORPir.Mod

BOOT_SRCS        := $(STDLIB_SYM_MODS) $(STDLIB_BOOT_MODS) $(COMP_LIB_MODS) $(COMP_MAIN_MOD)
ALL_SRCS         := $(STDLIB_SYM_MODS) $(STDLIB_CODE_MODS) $(COMP_LIB_MODS) $(COMP_MAIN_MOD)

.DELETE_ON_ERROR:

.PHONY: all stage1 stdlib fixpoint clean distclean

all: $(BIN) $(STDLIB_LIB)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# ---- Stage 1: Pure declarative PML (pirboot + boot/oberon.pml) -> oberon-pir Stage 1 ----
$(STAGE1_PIR): $(BOOT_PML) $(BOOT_SRCS) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[oberon-pir] Stage 1: pirboot (pure PML) -> $(STAGE1_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(BOOT_PML) $(BOOT_SRCS) --target=$(TARGET) -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_RT_OBJ): $(RT_C) $(PIR_OS_H) $(PIR_BUFIO_H)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(STAGE1_PIRRT_OBJ): $(PIR_RT_C)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(PIR_RT_CFLAGS) -c $< -o $@

$(STAGE1_PIROS_OBJ): $(PIR_OS_DEPS) $(PIRC_ABS)
	@mkdir -p $(BOOT_DIR)
	@pal_rel="$$($(PIRC_ABS) --target=$(TARGET) --print-target-info | sed -n 's/^rt_pal=//p')"; \
	if [ -z "$$pal_rel" ]; then echo "[oberon-pir] error: pirc --print-target-info returned empty rt_pal" >&2; exit 1; fi; \
	$(CC) $(PIR_RT_CFLAGS) -c "$(ROOT)/$$pal_rel" -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ)
	$(CC) $^ -o $@ $(PAL_LDFLAGS)

stage1: $(STAGE1_BIN)

# ---- Stage 2: Self-hosted Project Oberon-07 compiler (bin/oberon-pir) ----
$(BIN): $(STAGE1_BIN) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) $(ALL_SRCS) $(PIRC_ABS)
	@mkdir -p bin $(STAGE2_DIR)/smb $(STAGE2_DIR)/pir $(STAGE2_DIR)/obj
	@echo "[oberon-pir] Stage 2: oberon_pir_s1 -> $(BIN) ($(TARGET))..."
	@for f in $(STDLIB_SYM_MODS); do \
		$(STAGE1_BIN) --target=$(TARGET) -I $(STAGE2_DIR)/smb --out-dir $(STAGE2_DIR)/smb --sym-only "$$f" || exit 1; \
	done
	@for f in $(STDLIB_CODE_MODS) $(COMP_LIB_MODS); do \
		base=$$(basename "$$f" .Mod); \
		$(STAGE1_BIN) --target=$(TARGET) -I $(STAGE2_DIR)/smb --out-dir $(STAGE2_DIR)/smb -o "$(STAGE2_DIR)/pir/$$base.pir" "$$f" || exit 1; \
		$(PIRC_ABS) --verify-hir "$(STAGE2_DIR)/pir/$$base.pir" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O2 -c "$(STAGE2_DIR)/pir/$$base.pir" -o "$(STAGE2_DIR)/obj/$$base.o" || exit 1; \
	done
	@$(STAGE1_BIN) --target=$(TARGET) -I $(STAGE2_DIR)/smb --out-dir $(STAGE2_DIR)/smb --main -o "$(STAGE2_DIR)/pir/ORPir.pir" "$(COMP_MAIN_MOD)"
	@$(PIRC_ABS) --verify-hir "$(STAGE2_DIR)/pir/ORPir.pir"
	@$(PIRC_ABS) --target=$(TARGET) -O2 -c "$(STAGE2_DIR)/pir/ORPir.pir" -o "$(STAGE2_DIR)/obj/ORPir.o"
	$(CC) $(STAGE2_DIR)/obj/*.o $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) -o $(BIN).tmp $(PAL_LDFLAGS)
	@mv -f $(BIN).tmp $(BIN)

# ---- Prebuilt stdlib .smb symbols + static archive for user programs ----
$(STDLIB_LIB): $(BIN) $(STDLIB_SYM_MODS) $(STDLIB_CODE_MODS) $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ) $(PIRC_ABS)
	@mkdir -p $(STDLIB_OUT)/smb $(STDLIB_OUT)/pir $(STDLIB_OUT)/obj
	@echo "[oberon-pir] Building stdlib for $(TARGET)..."
	@for f in $(STDLIB_SYM_MODS); do \
		$(BIN) --target=$(TARGET) -I $(STDLIB_OUT)/smb --out-dir $(STDLIB_OUT)/smb --sym-only "$$f" || exit 1; \
	done
	@for f in $(STDLIB_CODE_MODS); do \
		base=$$(basename "$$f" .Mod); \
		$(BIN) --target=$(TARGET) -I $(STDLIB_OUT)/smb --out-dir $(STDLIB_OUT)/smb -o "$(STDLIB_OUT)/pir/$$base.pir" "$$f" || exit 1; \
		$(PIRC_ABS) --verify-hir "$(STDLIB_OUT)/pir/$$base.pir" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O2 -c "$(STDLIB_OUT)/pir/$$base.pir" -o "$(STDLIB_OUT)/obj/$$base.o" || exit 1; \
	done
	rm -f $@
	$(AR) rcs $@ $(STDLIB_OUT)/obj/*.o $(STAGE1_RT_OBJ) $(STAGE1_PIRRT_OBJ) $(STAGE1_PIROS_OBJ)

stdlib: $(STDLIB_LIB)

# ---- Fixpoint verification: Stage 1 PIR/SMB == Stage 2 PIR/SMB (0-byte diff) ----
fixpoint: $(STAGE1_BIN) $(BIN) $(ALL_SRCS)
	@rm -rf $(STAGE3_DIR)
	@mkdir -p $(STAGE3_DIR)/smb $(STAGE3_DIR)/pir
	@echo "[oberon-pir] Fixpoint: compiling all modules with Stage 2 $(BIN)..."
	@for f in $(STDLIB_SYM_MODS); do \
		$(BIN) --target=$(TARGET) -I $(STAGE3_DIR)/smb --out-dir $(STAGE3_DIR)/smb --sym-only "$$f" || exit 1; \
	done
	@for f in $(STDLIB_CODE_MODS) $(COMP_LIB_MODS); do \
		base=$$(basename "$$f" .Mod); \
		$(BIN) --target=$(TARGET) -I $(STAGE3_DIR)/smb --out-dir $(STAGE3_DIR)/smb -o "$(STAGE3_DIR)/pir/$$base.pir" "$$f" || exit 1; \
	done
	@$(BIN) --target=$(TARGET) -I $(STAGE3_DIR)/smb --out-dir $(STAGE3_DIR)/smb --main -o "$(STAGE3_DIR)/pir/ORPir.pir" "$(COMP_MAIN_MOD)"
	@diff -ru $(STAGE2_DIR)/smb $(STAGE3_DIR)/smb
	@diff -ru $(STAGE2_DIR)/pir $(STAGE3_DIR)/pir
	@echo "[oberon-pir] FIXPOINT OK: Stage 1 and Stage 2 emitted byte-identical SMB + PIR ($$(cat $(STAGE3_DIR)/pir/*.pir | wc -c | tr -d ' ') bytes)"

clean:
	rm -rf bin $(BOOT_DIR) $(STAGE2_DIR) $(STAGE3_DIR) build/stdlib build/test_out

distclean: clean
	rm -rf build
