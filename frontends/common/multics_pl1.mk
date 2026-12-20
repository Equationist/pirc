# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Shared Make rules for PL/I-hosted Multics frontends (basic-pir, future
# cobol-pir, etc.) compiled by our self-hosted pl1-pir -> pirc pipeline.
#
# Including Makefile sets:
#   ROOT         := $(abspath ../..)
#   FE_NAME      := basic-pir
#   BIN          := bin/basic-pir
#   RT_LIB_NAME  := libbasicrt.a
#   RT_C         := runtime/basic_pir_rt.c
#   INC_DIR      := multics/include
#   MULTICS_SRCS := ...
#   SRC_SRCS     := ...
#   DEF_GLOB_UNITS := ...

PIRC             ?= $(ROOT)/build/pirc
PL1_DIR          := $(ROOT)/frontends/pl1-pir
PL1_BIN          := $(PL1_DIR)/bin/pl1-pir
COMMON_PL1_DIR   := $(ROOT)/frontends/common/multics
CC               ?= cc
AR               ?= ar
STRICT_CFLAGS    := -std=c99 -O2 \
                    -Wall -Wextra -Werror -Wswitch-enum -Wconversion \
                    -Wshadow -Wstrict-prototypes -Wmissing-prototypes

include $(ROOT)/frontends/common/host_target.mk

PIRC_ABS         := $(abspath $(PIRC))
PL1_RT_LIB       := $(PL1_DIR)/build/runtime/$(TARGET)/libpl1rt.a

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

# Shared + frontend include dependencies
INC_DEPS         := $(wildcard $(INC_DIR)/*.incl.pl1) $(wildcard $(COMMON_PL1_DIR)/*.incl.pl1)
PL1_INC_FLAGS    := -I $(INC_DIR) -I $(COMMON_PL1_DIR)

# Shared common PL/I units (pir_emit_util) + frontend units
COMMON_NAMES     := c_pir_emit_util
MULTICS_NAMES    := $(patsubst multics/%.pl1,m_%,$(MULTICS_SRCS))
SRC_NAMES        := $(patsubst src/%.pl1,s_%,$(SRC_SRCS))
ALL_NAMES        := $(COMMON_NAMES) $(MULTICS_NAMES) $(SRC_NAMES)

UNIT_FLAGS        = $(if $(filter $1,$(DEF_GLOB_UNITS)),--define-globals,)

PIR_DIR          := build/pir
OBJ_DIR          := build/obj
PIRS             := $(patsubst %,$(PIR_DIR)/%.pir,$(ALL_NAMES))
OBJS             := $(patsubst %,$(OBJ_DIR)/%.o,$(ALL_NAMES))

# Runtime library (strict C99, PAL-backed, zero POSIX headers)
RT_OUT           := build/runtime/$(TARGET)
RT_LIB           := $(RT_OUT)/$(RT_LIB_NAME)
RT_OBJ           := $(RT_OUT)/fe_rt.o
PIR_RT_OBJ       := $(RT_OUT)/pir_rt.o
PIR_OS_OBJ       := $(RT_OUT)/pir_os.o

PIR_RT_C         := $(ROOT)/runtime/pir_rt.c
PIR_OS_C         := $(ROOT)/$(RT_PAL_REL)
PIR_OS_H         := $(ROOT)/runtime/pir_os.h
PIR_BUFIO_H      := $(ROOT)/runtime/pir_rt_bufio.h

.DELETE_ON_ERROR:
.SECONDARY: $(PIRS)

.PHONY: all runtime clean distclean

all: $(BIN) $(RT_LIB)

runtime: $(RT_LIB)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(PL1_BIN) $(PL1_RT_LIB):
	$(MAKE) -C $(PL1_DIR) all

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

$(PIR_DIR)/c_%.pir: $(COMMON_PL1_DIR)/%.pl1 $(INC_DEPS) $(PL1_BIN)
	@mkdir -p $(PIR_DIR)
	$(PL1_BIN) --target=$(TARGET) $(PL1_INC_FLAGS) $< -o $@

$(PIR_DIR)/m_%.pir: multics/%.pl1 $(INC_DEPS) $(PL1_BIN)
	@mkdir -p $(PIR_DIR)
	$(PL1_BIN) --target=$(TARGET) $(PL1_INC_FLAGS) $(call UNIT_FLAGS,m_$*) $< -o $@

$(PIR_DIR)/s_%.pir: src/%.pl1 $(INC_DEPS) $(PL1_BIN)
	@mkdir -p $(PIR_DIR)
	$(PL1_BIN) --target=$(TARGET) $(PL1_INC_FLAGS) $(call UNIT_FLAGS,s_$*) $< -o $@

$(OBJ_DIR)/%.o: $(PIR_DIR)/%.pir $(PIRC_ABS)
	@mkdir -p $(OBJ_DIR)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(BIN): $(OBJS) $(PL1_RT_LIB)
	@mkdir -p bin
	$(CC) -O2 $(OBJS) $(PL1_RT_LIB) $(LINK_LIBS) -o $@
	@echo "[$(FE_NAME)] Built $(BIN) via pl1-pir ($(TARGET), $(words $(OBJS)) PL/I units)"

clean:
	rm -rf build

distclean: clean
	rm -rf bin
