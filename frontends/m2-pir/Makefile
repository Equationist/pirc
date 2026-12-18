# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for m2-pir: Pure-PML zero-binary-bootstrap MacMETH Modula-2 (PIM4) -> PIR compiler
# Builds bin/m2-pir directly from unmodified Modula-2 sources using only make, CC, ar,
# linker, POSIX sh, $(ROOT)/build/pirc, and $(ROOT)/build/pirboot (zero Stage-0 compiler,
# zero prebuilt Modula-2 binaries).
ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
AR               ?= ar
RT_CFLAGS        := -std=c99 -O2 -Wall -Wextra -Werror

include ../common/host_target.mk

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
  LINK_LIBS      := -lm
endif

BOOT_DIR         := build/boot
BOOT_PML         := $(ROOT)/boot/m2.pml

STAGE1_PIR       := $(BOOT_DIR)/m2_pir_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/m2_pir_s1.o
STAGE1_RT_OBJ    := $(BOOT_DIR)/m2_pir_rt.o
STAGE1_PIROS_OBJ := $(BOOT_DIR)/pir_os.o
STAGE1_PIRRT_OBJ := $(BOOT_DIR)/pir_rt.o
STAGE1_BIN       := $(BOOT_DIR)/m2_pir_s1

STAGE2_DIR       := build/stage2
STAGE3_DIR       := build/stage3
STDLIB_OUT       := build/stdlib/$(TARGET)
STDLIB_LIB       := $(STDLIB_OUT)/libm2stdlib.a

BIN              := bin/m2-pir
RT_C             := runtime/m2_pir_rt.c
PIR_OS_C         := $(ROOT)/$(RT_PAL_REL)
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
PIR_OS_H         := $(ROOT)/runtime/pir_os.h
PIR_OS_INC       := $(ROOT)/runtime/pir_os_common.inc
PIR_RT_BUFIO_H   := $(ROOT)/runtime/pir_rt_bufio.h

STDLIB_DEFS := \
	stdlib/M2RT.DEF stdlib/System.DEF stdlib/Storage.DEF stdlib/Terminal.DEF \
	stdlib/InOut.DEF stdlib/RealInOut.DEF stdlib/FileSystem.DEF \
	stdlib/FileUtil.DEF stdlib/Args.DEF

STDLIB_MODS := \
	stdlib/System.MOD stdlib/Storage.MOD stdlib/Terminal.MOD \
	stdlib/InOut.MOD stdlib/RealInOut.MOD stdlib/FileSystem.MOD \
	stdlib/FileUtil.MOD stdlib/Args.MOD

COMP_DEFS := \
	src/M2DA.DEF src/M2SA.DEF src/M2TA.DEF src/M2LA.DEF \
	src/M2RA.DEF src/M2HA.DEF src/M2EA.DEF src/M2CA.DEF

COMP_MODS := \
	src/M2DA.MOD src/M2SA.MOD src/M2TA.MOD src/M2LA.MOD \
	src/M2RA.MOD src/M2HA.MOD src/M2EA.MOD src/M2CA.MOD src/M2Pir.MOD

BOOT_SRCS := \
	stdlib/M2RT.DEF \
	stdlib/System.DEF stdlib/System.MOD \
	stdlib/Terminal.DEF stdlib/Terminal.MOD \
	stdlib/Args.DEF stdlib/Args.MOD \
	stdlib/FileSystem.DEF stdlib/FileSystem.MOD \
	stdlib/FileUtil.DEF stdlib/FileUtil.MOD \
	src/M2DA.DEF src/M2DA.MOD \
	src/M2SA.DEF src/M2SA.MOD \
	src/M2TA.DEF src/M2TA.MOD \
	src/M2LA.DEF src/M2LA.MOD \
	src/M2RA.DEF src/M2RA.MOD \
	src/M2HA.DEF src/M2HA.MOD \
	src/M2EA.DEF src/M2EA.MOD \
	src/M2CA.DEF src/M2CA.MOD \
	src/M2Pir.MOD

ALL_DEFS         := $(STDLIB_DEFS) $(COMP_DEFS)
ALL_MODS         := $(STDLIB_MODS) $(COMP_MODS)
ALL_SRCS         := $(ALL_DEFS) $(ALL_MODS)

.DELETE_ON_ERROR:

.PHONY: all stage1 stdlib fixpoint clean distclean

all: $(BIN) $(STDLIB_LIB)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# ---- Stage 1: Pure declarative PML (pirboot + boot/m2.pml) -> m2-pir Stage 1 ----
$(STAGE1_PIR): $(BOOT_PML) $(BOOT_SRCS) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[m2-pir] Stage 1: pirboot (pure PML) -> $(STAGE1_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(BOOT_PML) $(BOOT_SRCS) --target=$(TARGET) -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_RT_OBJ): $(RT_C) $(PIR_OS_H) $(PIR_RT_BUFIO_H)
	@mkdir -p $(BOOT_DIR)
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(STAGE1_PIROS_OBJ): $(PIR_OS_C) $(PIR_OS_H) $(PIR_OS_INC)
	@mkdir -p $(BOOT_DIR)
	$(CC) -std=c99 -O2 -c $< -o $@

$(STAGE1_PIRRT_OBJ): $(PIR_RT_C)
	@mkdir -p $(BOOT_DIR)
	$(CC) -std=c99 -O2 -c $< -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(STAGE1_RT_OBJ) $(STAGE1_PIROS_OBJ) $(STAGE1_PIRRT_OBJ)
	$(CC) $^ -o $@ $(LINK_LIBS)

stage1: $(STAGE1_BIN)

# ---- Stage 2: Self-hosted MacMETH m2-pir compiler (bin/m2-pir) ----
$(BIN): $(STAGE1_BIN) $(STAGE1_RT_OBJ) $(STAGE1_PIROS_OBJ) $(STAGE1_PIRRT_OBJ) $(ALL_SRCS) $(PIRC_ABS)
	@mkdir -p bin $(STAGE2_DIR)/sbm $(STAGE2_DIR)/pir $(STAGE2_DIR)/obj
	@echo "[m2-pir] Stage 2: m2_pir_s1 -> $(BIN) ($(TARGET))..."
	@for f in $(ALL_DEFS); do \
		$(STAGE1_BIN) --target=$(TARGET) -I $(STAGE2_DIR)/sbm --out-dir $(STAGE2_DIR)/sbm "$$f" || exit 1; \
	done
	@for f in $(ALL_MODS); do \
		base=$$(basename "$$f" .MOD); \
		$(STAGE1_BIN) --target=$(TARGET) -I $(STAGE2_DIR)/sbm -o "$(STAGE2_DIR)/pir/$$base.pir" "$$f" || exit 1; \
		$(PIRC_ABS) --verify-hir "$(STAGE2_DIR)/pir/$$base.pir" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O2 -c "$(STAGE2_DIR)/pir/$$base.pir" -o "$(STAGE2_DIR)/obj/$$base.o" || exit 1; \
	done
	$(CC) $(STAGE2_DIR)/obj/*.o $(STAGE1_RT_OBJ) $(STAGE1_PIROS_OBJ) $(STAGE1_PIRRT_OBJ) -o $(BIN).tmp $(LINK_LIBS)
	@mv -f $(BIN).tmp $(BIN)

# ---- Prebuilt stdlib .SBM symbols + static archive for user programs ----
$(STDLIB_LIB): $(BIN) $(STDLIB_DEFS) $(STDLIB_MODS) $(STAGE1_RT_OBJ) $(STAGE1_PIROS_OBJ) $(STAGE1_PIRRT_OBJ) $(PIRC_ABS)
	@mkdir -p $(STDLIB_OUT)/sbm $(STDLIB_OUT)/pir $(STDLIB_OUT)/obj
	@echo "[m2-pir] Building stdlib for $(TARGET)..."
	@for f in $(STDLIB_DEFS); do \
		$(BIN) --target=$(TARGET) -I $(STDLIB_OUT)/sbm --out-dir $(STDLIB_OUT)/sbm "$$f" || exit 1; \
	done
	@for f in $(STDLIB_MODS); do \
		base=$$(basename "$$f" .MOD); \
		$(BIN) --target=$(TARGET) -I $(STDLIB_OUT)/sbm -o "$(STDLIB_OUT)/pir/$$base.pir" "$$f" || exit 1; \
		$(PIRC_ABS) --verify-hir "$(STDLIB_OUT)/pir/$$base.pir" || exit 1; \
		$(PIRC_ABS) --target=$(TARGET) -O2 -c "$(STDLIB_OUT)/pir/$$base.pir" -o "$(STDLIB_OUT)/obj/$$base.o" || exit 1; \
	done
	$(AR) rcs $@ $(STDLIB_OUT)/obj/*.o $(STAGE1_RT_OBJ) $(STAGE1_PIROS_OBJ) $(STAGE1_PIRRT_OBJ)

stdlib: $(STDLIB_LIB)

# ---- Fixpoint verification: Stage 1 PIR/SBM == Stage 2 PIR/SBM (0-byte diff) ----
fixpoint: $(STAGE1_BIN) $(BIN) $(ALL_SRCS)
	@rm -rf $(STAGE3_DIR)
	@mkdir -p $(STAGE3_DIR)/sbm $(STAGE3_DIR)/pir
	@echo "[m2-pir] Fixpoint: compiling all modules with Stage 2 $(BIN)..."
	@for f in $(ALL_DEFS); do \
		$(BIN) --target=$(TARGET) -I $(STAGE3_DIR)/sbm --out-dir $(STAGE3_DIR)/sbm "$$f" || exit 1; \
	done
	@for f in $(ALL_MODS); do \
		base=$$(basename "$$f" .MOD); \
		$(BIN) --target=$(TARGET) -I $(STAGE3_DIR)/sbm -o "$(STAGE3_DIR)/pir/$$base.pir" "$$f" || exit 1; \
	done
	@diff -ru $(STAGE2_DIR)/sbm $(STAGE3_DIR)/sbm
	@diff -ru $(STAGE2_DIR)/pir $(STAGE3_DIR)/pir
	@echo "[m2-pir] FIXPOINT OK: Stage 1 and Stage 2 emitted byte-identical SBM + PIR ($$(cat $(STAGE3_DIR)/pir/*.pir | wc -c | tr -d ' ') bytes)"

clean:
	rm -rf bin $(BOOT_DIR) $(STAGE2_DIR) $(STAGE3_DIR) build/stdlib build/test_out

distclean: clean
	rm -rf build
