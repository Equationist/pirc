# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Makefile for pl1-pir: Self-Hosted Multics PL/I -> PIR v1.0.0 Compiler.
# Single lean C99 Stage-0 bootstrap (pl1boot) -> Stage 1 -> Stage 2 (bin/pl1-pir)
# -> Stage 3 0-byte fixpoint verification across all 123 PL/I compilation units.

ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
CC               ?= cc
AR               ?= ar
STRICT_CFLAGS    := -std=c99 -O2 \
                    -Wall -Wextra -Werror -Wswitch-enum -Wconversion \
                    -Wshadow -Wstrict-prototypes -Wmissing-prototypes

include ../common/host_target.mk

PIRC_ABS         := $(abspath $(PIRC))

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

# ---- Source & Target Lists (123 PL/I compilation units) ----
INC_DIR          := multics/include
INC_DEPS         := $(wildcard $(INC_DIR)/*.incl.pl1)

P1_SRCS          := $(sort $(wildcard multics/p1/*.pl1))
P2_SRCS          := $(sort $(wildcard multics/p2/*.pl1))
P3_SRCS          := $(sort $(wildcard multics/p3/*.pl1))
SHIM_SRCS        := $(sort $(wildcard src/shims/*.pl1))
SRC_SRCS         := $(sort $(wildcard src/*.pl1))

P1_NAMES         := $(patsubst multics/p1/%.pl1,p1_%,$(P1_SRCS))
P2_NAMES         := $(patsubst multics/p2/%.pl1,p2_%,$(P2_SRCS))
P3_NAMES         := $(patsubst multics/p3/%.pl1,p3_%,$(P3_SRCS))
SHIM_NAMES       := $(patsubst src/shims/%.pl1,shim_%,$(SHIM_SRCS))
SRC_NAMES        := $(patsubst src/%.pl1,src_%,$(SRC_SRCS))
ALL_NAMES        := $(P1_NAMES) $(P2_NAMES) $(P3_NAMES) $(SHIM_NAMES) $(SRC_NAMES)

# Data-definition units that export external static storage
DEF_GLOB_UNITS   := src_pl1_stat_ src_pl1_nodes_template_ src_pl1_data
UNIT_FLAGS        = $(if $(filter $1,$(DEF_GLOB_UNITS)),--define-globals,)

# ---- Runtime Library (strict C99, PAL-backed, zero POSIX headers) ----
RT_OUT           := build/runtime/$(TARGET)
RT_LIB           := $(RT_OUT)/libpl1rt.a
RT_OBJ           := $(RT_OUT)/pl1_pir_rt.o
PIR_RT_OBJ       := $(RT_OUT)/pir_rt.o
PIR_OS_OBJ       := $(RT_OUT)/pir_os.o

RT_C             := runtime/pl1_pir_rt.c
PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
PIR_OS_C         := $(ROOT)/$(RT_PAL_REL)
PIR_OS_H         := $(ROOT)/runtime/pir_os.h
PIR_BUFIO_H      := $(ROOT)/runtime/pir_rt_bufio.h

# ---- Stage 0: Lean C99 Bootstrap (pl1boot) ----
BOOT_DIR         := build/boot
BOOT_BIN         := $(BOOT_DIR)/pl1boot
BOOT_SRCS        := boot/pl1_lex.c boot/pl1_parse.c boot/pl1_sema.c \
                    boot/pl1_emit.c boot/pl1boot_main.c
BOOT_HDR         := boot/pl1boot.h

# ---- Stage 1 (built by pl1boot) ----
S1_DIR           := build/stage1
S1_PIR_DIR       := $(S1_DIR)/pir
S1_OBJ_DIR       := $(S1_DIR)/obj
S1_PIRS          := $(patsubst %,$(S1_PIR_DIR)/%.pir,$(ALL_NAMES))
S1_OBJS          := $(patsubst %,$(S1_OBJ_DIR)/%.o,$(ALL_NAMES))
S1_BIN           := $(S1_DIR)/pl1-pir

# ---- Stage 2 (built by Stage 1 -> shipped bin/pl1-pir) ----
S2_DIR           := build/stage2
S2_PIR_DIR       := $(S2_DIR)/pir
S2_OBJ_DIR       := $(S2_DIR)/obj
S2_PIRS          := $(patsubst %,$(S2_PIR_DIR)/%.pir,$(ALL_NAMES))
S2_OBJS          := $(patsubst %,$(S2_OBJ_DIR)/%.o,$(ALL_NAMES))
BIN              := bin/pl1-pir

# ---- Stage 3 (self-hosted fixpoint check: Stage 2 == Stage 3) ----
S3_DIR           := build/stage3
S3_PIR_DIR       := $(S3_DIR)/pir
S3_PIRS          := $(patsubst %,$(S3_PIR_DIR)/%.pir,$(ALL_NAMES))

.DELETE_ON_ERROR:

.SECONDARY: $(S1_PIRS) $(S2_PIRS) $(S3_PIRS)

.PHONY: all runtime stage0 stage1 stage2 fixpoint clean distclean

all: $(BIN) $(RT_LIB)

runtime: $(RT_LIB)

stage0: $(BOOT_BIN)

stage1: $(S1_BIN)

stage2: $(BIN)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

# ---- Runtime Library ----
$(RT_OBJ): $(RT_C) $(PIR_OS_H) $(PIR_BUFIO_H)
	@mkdir -p $(RT_OUT)
	$(CC) $(STRICT_CFLAGS) -c $< -o $@

$(PIR_RT_OBJ): $(PIR_RT_C)
	@mkdir -p $(RT_OUT)
	$(CC) -std=c99 -O2 -Wall -Wextra -Werror -c $< -o $@

$(PIR_OS_OBJ): $(PIR_OS_C) $(PIR_OS_H)
	@mkdir -p $(RT_OUT)
	$(CC) -std=c99 -O2 -Wall -Wextra -Werror -c $< -o $@

$(RT_LIB): $(RT_OBJ) $(PIR_RT_OBJ) $(PIR_OS_OBJ)
	$(AR) rcs $@ $^

# ---- Stage 0: pl1boot ----
$(BOOT_BIN): $(BOOT_SRCS) $(BOOT_HDR)
	@mkdir -p $(BOOT_DIR)
	@echo "[pl1-pir] Stage 0: building lean C99 bootstrap $(BOOT_BIN)..."
	$(CC) $(STRICT_CFLAGS) $(BOOT_SRCS) -o $@

# ---- Stage 1 Rules (pl1boot -> PIR -> verified -> native .o -> stage1/pl1-pir) ----
$(S1_PIR_DIR)/p1_%.pir: multics/p1/%.pl1 $(INC_DEPS) $(BOOT_BIN)
	@mkdir -p $(S1_PIR_DIR)
	./$(BOOT_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S1_PIR_DIR)/p2_%.pir: multics/p2/%.pl1 $(INC_DEPS) $(BOOT_BIN)
	@mkdir -p $(S1_PIR_DIR)
	./$(BOOT_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S1_PIR_DIR)/p3_%.pir: multics/p3/%.pl1 $(INC_DEPS) $(BOOT_BIN)
	@mkdir -p $(S1_PIR_DIR)
	./$(BOOT_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S1_PIR_DIR)/shim_%.pir: src/shims/%.pl1 $(INC_DEPS) $(BOOT_BIN)
	@mkdir -p $(S1_PIR_DIR)
	./$(BOOT_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S1_PIR_DIR)/src_%.pir: src/%.pl1 $(INC_DEPS) $(BOOT_BIN)
	@mkdir -p $(S1_PIR_DIR)
	./$(BOOT_BIN) --target=$(TARGET) -I $(INC_DIR) $(call UNIT_FLAGS,src_$*) $< -o $@

$(S1_OBJ_DIR)/%.o: $(S1_PIR_DIR)/%.pir $(PIRC_ABS)
	@mkdir -p $(S1_OBJ_DIR)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(S1_BIN): $(S1_OBJS) $(RT_LIB)
	@mkdir -p $(S1_DIR)
	$(CC) -O2 $(S1_OBJS) $(RT_LIB) $(LINK_LIBS) -o $@
	@echo "[pl1-pir] Stage 1 built: $(S1_BIN) ($(words $(S1_OBJS)) units)"

# ---- Stage 2 Rules (Stage 1 -> PIR -> verified -> native .o -> bin/pl1-pir) ----
$(S2_PIR_DIR)/p1_%.pir: multics/p1/%.pl1 $(INC_DEPS) $(S1_BIN)
	@mkdir -p $(S2_PIR_DIR)
	./$(S1_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S2_PIR_DIR)/p2_%.pir: multics/p2/%.pl1 $(INC_DEPS) $(S1_BIN)
	@mkdir -p $(S2_PIR_DIR)
	./$(S1_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S2_PIR_DIR)/p3_%.pir: multics/p3/%.pl1 $(INC_DEPS) $(S1_BIN)
	@mkdir -p $(S2_PIR_DIR)
	./$(S1_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S2_PIR_DIR)/shim_%.pir: src/shims/%.pl1 $(INC_DEPS) $(S1_BIN)
	@mkdir -p $(S2_PIR_DIR)
	./$(S1_BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@

$(S2_PIR_DIR)/src_%.pir: src/%.pl1 $(INC_DEPS) $(S1_BIN)
	@mkdir -p $(S2_PIR_DIR)
	./$(S1_BIN) --target=$(TARGET) -I $(INC_DIR) $(call UNIT_FLAGS,src_$*) $< -o $@

$(S2_OBJ_DIR)/%.o: $(S2_PIR_DIR)/%.pir $(PIRC_ABS)
	@mkdir -p $(S2_OBJ_DIR)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(BIN): $(S2_OBJS) $(RT_LIB)
	@mkdir -p bin
	$(CC) -O2 $(S2_OBJS) $(RT_LIB) $(LINK_LIBS) -o $@
	@echo "[pl1-pir] Built 100% self-hosted $(BIN) ($(TARGET), $(words $(S2_OBJS)) units)"

# ---- Stage 3 Rules (0-byte Fixpoint Verification: Stage 2 == Stage 3) ----
$(S3_PIR_DIR)/p1_%.pir: multics/p1/%.pl1 $(INC_DEPS) $(BIN) $(PIRC_ABS)
	@mkdir -p $(S3_PIR_DIR)
	./$(BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@
	$(PIRC_ABS) --verify-hir $@

$(S3_PIR_DIR)/p2_%.pir: multics/p2/%.pl1 $(INC_DEPS) $(BIN) $(PIRC_ABS)
	@mkdir -p $(S3_PIR_DIR)
	./$(BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@
	$(PIRC_ABS) --verify-hir $@

$(S3_PIR_DIR)/p3_%.pir: multics/p3/%.pl1 $(INC_DEPS) $(BIN) $(PIRC_ABS)
	@mkdir -p $(S3_PIR_DIR)
	./$(BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@
	$(PIRC_ABS) --verify-hir $@

$(S3_PIR_DIR)/shim_%.pir: src/shims/%.pl1 $(INC_DEPS) $(BIN) $(PIRC_ABS)
	@mkdir -p $(S3_PIR_DIR)
	./$(BIN) --target=$(TARGET) -I $(INC_DIR) $< -o $@
	$(PIRC_ABS) --verify-hir $@

$(S3_PIR_DIR)/src_%.pir: src/%.pl1 $(INC_DEPS) $(BIN) $(PIRC_ABS)
	@mkdir -p $(S3_PIR_DIR)
	./$(BIN) --target=$(TARGET) -I $(INC_DIR) $(call UNIT_FLAGS,src_$*) $< -o $@
	$(PIRC_ABS) --verify-hir $@

fixpoint: $(S2_PIRS) $(S3_PIRS)
	@echo "[pl1-pir] Verifying 0-byte self-hosting fixpoint across $(words $(ALL_NAMES)) units (Stage 2 == Stage 3)..."
	@diff -ru $(S2_PIR_DIR) $(S3_PIR_DIR)
	@echo "[pl1-pir] PASS: 0-byte self-hosting fixpoint verified across all $(words $(ALL_NAMES)) units!"

clean:
	rm -rf build bin

distclean: clean
