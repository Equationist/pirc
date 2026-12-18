# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for hare-pir: Zero-upstream-edits Hare checked-AST -> PIR v1.0.0 backend
# Links directly against unmodified upstream harec's 13 pure frontend files (zero QBE code).
include ../common/host_target.mk

ROOT          := $(abspath ../..)
PIRC          ?= $(ROOT)/build/pirc

HAREC_REPO    ?= https://git.sr.ht/~sircmpwn/harec
HAREC_VERSION ?= 0.26.3

ifeq ($(TRIPLE_ARCH),aarch64)
  HAREC_DEFAULT_ARCH := aarch64
else ifeq ($(TRIPLE_ARCH),riscv64)
  HAREC_DEFAULT_ARCH := riscv64
else ifeq ($(TRIPLE_ARCH),ppc64le)
  HAREC_DEFAULT_ARCH := ppc64le
else
  HAREC_DEFAULT_ARCH := x86_64
endif

UPSTREAM_DIR  := build/upstream
HAREC_SRC     ?= $(abspath $(UPSTREAM_DIR)/harec)

OBJ_DIR       := build/obj
UPSTREAM_OBJ  := $(OBJ_DIR)/upstream
BRIDGE_OBJ    := $(OBJ_DIR)/bridge
BIN           := bin/hare-pir

CC            ?= cc
STD_FLAGS     := -std=c11
ifeq ($(HOST_OS),Darwin)
  POSIX_FLAGS := -D_DARWIN_C_SOURCE
else
  POSIX_FLAGS := -D_XOPEN_SOURCE=700
endif

OPT           ?= -O2
DBG           := -g

UPSTREAM_CFLAGS := $(STD_FLAGS) $(POSIX_FLAGS) $(OPT) $(DBG) \
                   -I$(HAREC_SRC)/include \
                   -DVERSION='"$(HAREC_VERSION)"' \
                   -DDEFAULT_TARGET='"$(HAREC_DEFAULT_ARCH)"' \
                   -Wall -Wextra -Wno-unused-parameter

BRIDGE_CFLAGS   := $(STD_FLAGS) $(POSIX_FLAGS) $(OPT) $(DBG) \
                   -Isrc -I$(HAREC_SRC)/include \
                   -DVERSION='"$(HAREC_VERSION)"' \
                   -DDEFAULT_TARGET='"$(HAREC_DEFAULT_ARCH)"' \
                   -Wall -Wextra -Werror -Wno-unused-parameter

LDFLAGS       :=
LIBS          := -lm

# Unmodified upstream harec pure frontend sources (100% QBE-free: no gen/qbe/emit/qinstr/qtype)
UPSTREAM_SRCS := \
	check.c \
	eval.c \
	expr.c \
	identifier.c \
	lex.c \
	mod.c \
	parse.c \
	scope.c \
	type_store.c \
	typedef.c \
	types.c \
	utf8.c \
	util.c

UPSTREAM_OBJS := $(patsubst %.c,$(UPSTREAM_OBJ)/%.o,$(UPSTREAM_SRCS))

BRIDGE_SRCS   := src/main.c src/pir_writer.c src/pir_types.c src/gen_pir.c
BRIDGE_HDRS   := src/pir_writer.h src/pir_types.h src/gen_pir.h ../common/pir_bridge_common.h
BRIDGE_OBJS   := $(patsubst src/%.c,$(BRIDGE_OBJ)/%.o,$(BRIDGE_SRCS))

.PHONY: all clean distclean upstream test

all: $(BIN)

$(HAREC_SRC)/include/check.h:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[hare-pir] Cloning upstream harec $(HAREC_VERSION) (read-only, not vendored)..."
	@git clone --depth 1 --branch "$(HAREC_VERSION)" "$(HAREC_REPO)" "$(HAREC_SRC)"

upstream: $(HAREC_SRC)/include/check.h

$(UPSTREAM_OBJ) $(BRIDGE_OBJ) bin:
	@mkdir -p $@

$(UPSTREAM_OBJ)/%.o: $(HAREC_SRC)/src/%.c | $(UPSTREAM_OBJ) $(HAREC_SRC)/include/check.h
	$(CC) $(UPSTREAM_CFLAGS) -c -o $@ $<

$(BRIDGE_OBJ)/%.o: src/%.c $(BRIDGE_HDRS) | $(BRIDGE_OBJ) $(HAREC_SRC)/include/check.h
	$(CC) $(BRIDGE_CFLAGS) -c -o $@ $<

$(BIN): $(UPSTREAM_OBJS) $(BRIDGE_OBJS) | bin
	@echo "[hare-pir] Linking hare-pir against unmodified upstream harec $(HAREC_VERSION) frontend..."
	$(CC) $(LDFLAGS) -o $@.tmp $(UPSTREAM_OBJS) $(BRIDGE_OBJS) $(LIBS)
	@mv -f $@.tmp $@

test: $(BIN)
	PIRC="$(PIRC)" HARE_PIR="$(abspath $(BIN))" bash "$(ROOT)/tests/hare/run_hare_tests.sh"
	PIRC="$(PIRC)" HARE_PIR="$(abspath $(BIN))" bash tests/run_regressions.sh
	PIRC="$(PIRC)" HARE_PIR="$(abspath $(BIN))" bash tests/run_a5a_regressions.sh

clean:
	rm -rf bin $(OBJ_DIR) build/rt_cache build/test_out

distclean: clean
	rm -rf build
