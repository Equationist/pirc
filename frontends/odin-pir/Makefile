# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

# Makefile for odin-pir: Zero-upstream-edits Odin compiler frontend -> PIR v1.0.0 HIR backend
# Links directly against unmodified upstream odin-lang/Odin C++ frontend (zero LLVM dependency).

ROOT          := $(abspath ../..)
PIRC          := $(ROOT)/build/pirc
CXX           ?= clang++

ODIN_REPO     ?= https://github.com/odin-lang/Odin.git
ODIN_VERSION  ?= dev-2026-12

HOST_OS       := $(shell uname -s)
HOST_ARCH     := $(shell uname -m)

UPSTREAM_DIR  := build/upstream
ODIN_SRC      ?= $(abspath $(UPSTREAM_DIR)/odin)

GEN_DIR       := build/gen
OBJ_DIR       := build/obj
BIN           := bin/odin-pir

OPT           ?= -O2

CXXFLAGS := -std=c++14 $(OPT) -g \
	-DODIN_VERSION_RAW='"$(ODIN_VERSION)"' \
	-DODIN_DEFAULT_ROOT='"$(ODIN_SRC)"' \
	-I$(GEN_DIR) \
	-I$(ODIN_SRC)/src \
	-Isrc \
	-Wno-switch -Wno-macro-redefined -Wno-unused-value \
	-Wno-unused-function -Wno-unused-variable -Wno-deprecated-declarations \
	-Wno-nullability-completeness

LDFLAGS := -pthread -lm
ifeq ($(HOST_OS),Darwin)
  LDFLAGS += -liconv -ldl
else ifeq ($(HOST_OS),Linux)
  LDFLAGS += -ldl
else ifeq ($(HOST_OS),OpenBSD)
  LDFLAGS += -liconv
endif

BRIDGE_SRCS := \
	src/main.cpp \
	src/pir_internal.hpp \
	src/pir_writer.cpp \
	src/pir_types.cpp \
	src/pir_const.cpp \
	src/pir_builtins.cpp \
	src/pir_expr.cpp \
	src/pir_stmt.cpp \
	src/pir_module.cpp

LIBTOMMATH_OBJ := $(OBJ_DIR)/libtommath.o
MAIN_OBJ       := $(OBJ_DIR)/odin_pir_main.o

LLVM_STUB_UNIX := $(GEN_DIR)/llvm/Config/llvm-config.h
LLVM_STUB_WIN  := $(GEN_DIR)/llvm-c/Config/llvm-config.h

.PHONY: all clean distclean upstream

all: $(BIN)

$(ODIN_SRC)/src/checker.cpp:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[odin-pir] Cloning upstream Odin $(ODIN_VERSION) (read-only, not vendored)..."
	@git clone --depth 1 --branch "$(ODIN_VERSION)" "$(ODIN_REPO)" "$(ODIN_SRC)"

upstream: $(ODIN_SRC)/src/checker.cpp

$(LLVM_STUB_UNIX) $(LLVM_STUB_WIN): | $(ODIN_SRC)/src/checker.cpp
	@mkdir -p $(GEN_DIR)/llvm/Config $(GEN_DIR)/llvm-c/Config
	@printf '#pragma once\n#define LLVM_VERSION_MAJOR 20\n#define LLVM_VERSION_MINOR 1\n#define LLVM_VERSION_PATCH 0\n#define LLVM_VERSION_STRING "20.1.0-pir"\n' > $(LLVM_STUB_UNIX)
	@cp $(LLVM_STUB_UNIX) $(LLVM_STUB_WIN)

$(LIBTOMMATH_OBJ): $(ODIN_SRC)/src/libtommath.cpp | $(ODIN_SRC)/src/checker.cpp
	@mkdir -p $(OBJ_DIR)
	@echo "[odin-pir] Compiling upstream libtommath..."
	@$(CXX) -std=c++14 $(OPT) -g -I$(ODIN_SRC)/src -Wno-everything -c $< -o $@

$(MAIN_OBJ): $(BRIDGE_SRCS) $(LLVM_STUB_UNIX) $(LLVM_STUB_WIN) | $(ODIN_SRC)/src/checker.cpp
	@mkdir -p $(OBJ_DIR)
	@echo "[odin-pir] Compiling odin-pir against unmodified upstream Odin $(ODIN_VERSION) frontend (zero LLVM)..."
	$(CXX) $(CXXFLAGS) -c src/main.cpp -o $@

$(BIN): $(MAIN_OBJ) $(LIBTOMMATH_OBJ)
	@mkdir -p bin
	@echo "[odin-pir] Linking $@..."
	$(CXX) $(OPT) -g -o $@.tmp $(MAIN_OBJ) $(LIBTOMMATH_OBJ) $(LDFLAGS)
	@mv -f $@.tmp $@

clean:
	rm -rf bin $(OBJ_DIR) $(GEN_DIR) build/test_out

distclean: clean
	rm -rf build
