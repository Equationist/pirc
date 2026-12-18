# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# f77-pir -- Fortran 77 -> PIR v1.0.0 Frontend (adapted from AT&T/Bellcore f2c)
# Preserves upstream AT&T/Lucent/Bellcore copyright (see Notice).

ROOT      := $(abspath ../..)
PIRC      ?= $(ROOT)/build/pirc
PIRC_ABS  := $(abspath $(PIRC))

include ../common/host_target.mk

CC        ?= cc
AR        ?= ar
OPT       ?= -O2
DBG       ?= -g
CC_VER    := $(shell $(CC) --version 2>&1)
F2C_WARN  := -Wno-parentheses -Wno-dangling-else -Wno-strict-prototypes
ifneq (,$(findstring clang,$(CC_VER))$(findstring Clang,$(CC_VER)))
F2C_WARN  += -Wno-logical-op-parentheses -Wno-shift-op-parentheses \
             -Wno-bitwise-op-parentheses -Wno-deprecated-non-prototype
endif
F2C_FLAGS := $(OPT) $(DBG) $(F2C_WARN)
PIR_FLAGS := -std=c99 -D_POSIX_C_SOURCE=200809L $(OPT) $(DBG) -Wall -Wextra -Werror
RT_FLAGS  := -std=c99 $(OPT) $(DBG) -Wall -Wextra -Werror

# Query canonical PIR PAL source from pirc --print-target-info
PIRC_PROBE := $(if $(wildcard $(PIRC_ABS)),$(PIRC_ABS),$(if $(wildcard $(ROOT)/build/pirc-san),$(ROOT)/build/pirc-san,))
RT_PAL_REL := $(shell test -x "$(PIRC_PROBE)" && "$(PIRC_PROBE)" --target="$(TARGET)" --print-target-info 2>/dev/null | sed -n 's/^rt_pal=//p')
ifeq ($(strip $(RT_PAL_REL)),)
  RT_PAL_REL := runtime/pir_os_posix.c
endif
RT_PAL_SRC := $(ROOT)/$(RT_PAL_REL)

BUILD_DIR := build
OBJ_DIR   := $(BUILD_DIR)/obj

COMMON_HDRS := defs.h ftypes.h defines.h machdefs.h sysdep.h pir_emit.h
F2C_HDRS    := $(COMMON_HDRS) names.h p1defs.h parse.h iob.h pccdefs.h tokdefs.h usignal.h

F2C_SRCS  := main.c init.c gram.c lex.c proc.c equiv.c data.c expr.c exec.c \
             intr.c io.c misc.c error.c mem.c names.c p1output.c put.c \
             putpcc.c vax.c parse_args.c cds.c sysdep.c version.c
PIR_SRCS  := pir_emit.c pir_data.c

F2C_OBJS  := $(patsubst %.c,$(OBJ_DIR)/%.o,$(F2C_SRCS))
PIR_OBJS  := $(patsubst %.c,$(OBJ_DIR)/%.o,$(PIR_SRCS))

BIN       := f77-pir
RT_OBJ    := $(OBJ_DIR)/f77_pir_rt.o
PIRRT_OBJ := $(OBJ_DIR)/pir_rt.o
PAL_OBJ   := $(OBJ_DIR)/pir_os.o
RT_LIB    := $(BUILD_DIR)/libf77rt.a

.PHONY: all clean

all: $(BIN) $(RT_LIB)

$(OBJ_DIR):
	@mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/%.o: %.c $(F2C_HDRS) | $(OBJ_DIR)
	$(CC) $(F2C_FLAGS) -I. -c $< -o $@

$(OBJ_DIR)/pir_emit.o: pir_emit.c $(COMMON_HDRS) p1defs.h names.h iob.h ../common/pir_bridge_common.h | $(OBJ_DIR)
	$(CC) $(PIR_FLAGS) -Wno-unused-parameter -DF77_PIR_REPO_ROOT=\"$(ROOT)\" -I. -c $< -o $@

$(OBJ_DIR)/pir_data.o: pir_data.c $(COMMON_HDRS) | $(OBJ_DIR)
	$(CC) $(PIR_FLAGS) -Wno-unused-parameter -I. -c $< -o $@

$(BIN): $(F2C_OBJS) $(PIR_OBJS)
	$(CC) $(OPT) $(DBG) -o $@ $(F2C_OBJS) $(PIR_OBJS)

$(RT_OBJ): runtime/f77_pir_rt.c $(ROOT)/runtime/pir_os.h $(ROOT)/runtime/pir_rt_bufio.h | $(OBJ_DIR)
	$(CC) $(RT_FLAGS) -I$(ROOT)/runtime -c $< -o $@

$(PIRRT_OBJ): $(ROOT)/runtime/pir_rt.c | $(OBJ_DIR)
	$(CC) $(RT_FLAGS) -I$(ROOT)/runtime -c $< -o $@

$(PAL_OBJ): $(RT_PAL_SRC) $(ROOT)/runtime/pir_os.h | $(OBJ_DIR)
	$(CC) $(RT_FLAGS) -I$(ROOT)/runtime -c $< -o $@

$(RT_LIB): $(RT_OBJ) $(PIRRT_OBJ) $(PAL_OBJ)
	$(AR) rcs $@ $(RT_OBJ) $(PIRRT_OBJ) $(PAL_OBJ)

clean:
	rm -rf $(BUILD_DIR) $(BIN)
