# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for c3-pir: Zero-upstream-edits C3 frontend -> PIR v1.0.0 HIR backend
ROOT          := $(abspath ../..)
PIRC          := $(ROOT)/build/pirc
CC            ?= cc
AR            ?= ar

C3C_REPO      ?= https://github.com/c3lang/c3c.git
C3C_VERSION   ?= v0.8.7

HOST_OS       := $(shell uname -s)
HOST_ARCH     := $(shell uname -m)
ifeq ($(HOST_OS),Darwin)
  C3C_REL_ASSET := c3-macos.zip
else ifeq ($(HOST_OS),FreeBSD)
  C3C_REL_ASSET := c3-freebsd.tar.gz
else ifeq ($(HOST_OS),OpenBSD)
  C3C_REL_ASSET := c3-openbsd.tar.gz
else
  C3C_REL_ASSET := c3-linux.tar.gz
endif
C3C_REL_URL   := https://github.com/c3lang/c3c/releases/download/$(C3C_VERSION)/$(C3C_REL_ASSET)

UPSTREAM_DIR  := build/upstream
C3C_SRC       ?= $(abspath $(UPSTREAM_DIR)/c3c)
C3C_REL_DIR   := $(abspath $(UPSTREAM_DIR)/c3-release)
C3C_REL_BIN   := $(C3C_REL_DIR)/c3c

GEN_DIR       := build/gen
OBJ_DIR       := build/obj
UP_OBJ_DIR    := $(OBJ_DIR)/upstream
BR_OBJ_DIR    := $(OBJ_DIR)/bridge
FRONTEND_LIB  := build/libc3_frontend.a
BIN           := bin/c3-pir

OPT           ?= -O2

C3_COMMON_FLAGS := -std=c11 $(OPT) -g \
	-DLLVM_AVAILABLE=0 \
	-I$(C3C_SRC)/src \
	-I$(C3C_SRC)/dependencies/miniz \
	-I$(C3C_SRC)/dependencies/xz \
	-I$(GEN_DIR)

C3_UPSTREAM_WARN := -Wall -Wno-unused-command-line-argument -Wno-unknown-pragmas \
	-Wno-gnu-auto-type -Wno-gnu-statement-expression-from-macro-expansion \
	-Wno-gnu-zero-variadic-macro-arguments -Wno-unused-result -Wno-unused-function \
	-Wno-unknown-attributes -Wno-unused-variable -Wno-unused-parameter \
	-Wno-char-subscripts -Wno-sign-compare -Wno-missing-field-initializers

BRIDGE_WARN := -Wall -Wextra -Werror -Wno-unused-parameter \
	-Wno-gnu-zero-variadic-macro-arguments -Wno-gnu-statement-expression-from-macro-expansion \
	-Wno-unknown-pragmas -Wno-sign-compare

LDFLAGS := -lm -pthread

# Unmodified upstream C3 frontend sources (excludes main.c, llvm_codegen*.c, c_codegen*.c)
C3_BUILD_SRCS := \
	src/build/build_options.c \
	src/build/builder.c \
	src/build/common_build.c \
	src/build/libraries.c \
	src/build/project.c \
	src/build/project_creation.c \
	src/build/project_manipulation.c

C3_COMPILER_SRCS := \
	src/compiler/abi/c_abi.c \
	src/compiler/abi/c_abi_aarch64.c \
	src/compiler/abi/c_abi_riscv.c \
	src/compiler/abi/c_abi_wasm.c \
	src/compiler/abi/c_abi_win64.c \
	src/compiler/abi/c_abi_x64.c \
	src/compiler/abi/c_abi_x86.c \
	src/compiler/asm_target.c \
	src/compiler/ast.c \
	src/compiler/bigint.c \
	src/compiler/codegen_asm.c \
	src/compiler/codegen_general.c \
	src/compiler/compiler.c \
	src/compiler/compiler_stats.c \
	src/compiler/context.c \
	src/compiler/copying.c \
	src/compiler/darwin_support.c \
	src/compiler/decltable.c \
	src/compiler/diagnostics.c \
	src/compiler/docgen.c \
	src/compiler/expr.c \
	src/compiler/float.c \
	src/compiler/headers.c \
	src/compiler/json_output.c \
	src/compiler/lexer.c \
	src/compiler/linker.c \
	src/compiler/methodtable.c \
	src/compiler/module.c \
	src/compiler/number.c \
	src/compiler/parse_expr.c \
	src/compiler/parse_global.c \
	src/compiler/parse_stmt.c \
	src/compiler/parser.c \
	src/compiler/sema_asm.c \
	src/compiler/sema_builtins.c \
	src/compiler/sema_casts.c \
	src/compiler/sema_const.c \
	src/compiler/sema_decls.c \
	src/compiler/sema_errors.c \
	src/compiler/sema_expr.c \
	src/compiler/sema_generics.c \
	src/compiler/sema_initializers.c \
	src/compiler/sema_liveness.c \
	src/compiler/sema_name_resolution.c \
	src/compiler/sema_passes.c \
	src/compiler/sema_static_analysis.c \
	src/compiler/sema_stmts.c \
	src/compiler/sema_types.c \
	src/compiler/semantic_analyser.c \
	src/compiler/source_file.c \
	src/compiler/subprocess.c \
	src/compiler/symtab.c \
	src/compiler/target.c \
	src/compiler/tokens.c \
	src/compiler/types.c \
	src/compiler/windows_support.c

C3_UTILS_SRCS := \
	src/utils/byte_buffer.c \
	src/utils/cpio.c \
	src/utils/cpus.c \
	src/utils/errors.c \
	src/utils/file_utils.c \
	src/utils/find_msvc.c \
	src/utils/hostinfo.c \
	src/utils/http.c \
	src/utils/json.c \
	src/utils/malloc.c \
	src/utils/msi.c \
	src/utils/pbzx.c \
	src/utils/sha256.c \
	src/utils/stats.c \
	src/utils/stringutils.c \
	src/utils/sucatalog.c \
	src/utils/symlink.c \
	src/utils/taskqueue.c \
	src/utils/time.c \
	src/utils/unzipper.c \
	src/utils/vmem.c \
	src/utils/whereami.c \
	src/utils/xar.c \
	src/utils/xz_stream.c \
	src/utils/fetch_sdk/android_ndk.c \
	src/utils/fetch_sdk/fetch_sdk.c \
	src/utils/fetch_sdk/fetch_utils.c \
	src/utils/fetch_sdk/macos_sdk.c \
	src/utils/fetch_sdk/windows_sdk.c

C3_TEST_SRCS := \
	src/compiler_tests/benchmark.c \
	src/compiler_tests/tests.c

C3_DEP_SRCS := \
	dependencies/miniz/miniz.c \
	dependencies/miniz/zlib_compat.c \
	dependencies/xz/standalone.c

UPSTREAM_SRCS := $(C3_BUILD_SRCS) $(C3_COMPILER_SRCS) $(C3_UTILS_SRCS) $(C3_TEST_SRCS) $(C3_DEP_SRCS)
UPSTREAM_OBJS := $(patsubst %.c,$(UP_OBJ_DIR)/%.o,$(UPSTREAM_SRCS))

BRIDGE_SRCS   := $(sort $(wildcard src/*.c))
BRIDGE_OBJS   := $(patsubst src/%.c,$(BR_OBJ_DIR)/%.o,$(BRIDGE_SRCS))
BRIDGE_HDRS   := $(wildcard src/*.h)

.PHONY: all clean distclean upstream release-c3c frontend-lib

all: $(BIN)

$(C3C_SRC)/src/compiler/compiler.c:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[c3-pir] Cloning upstream c3c $(C3C_VERSION) (read-only, not vendored)..."
	@git clone --depth 1 --branch "$(C3C_VERSION)" "$(C3C_REPO)" "$(C3C_SRC)"

upstream: $(C3C_SRC)/src/compiler/compiler.c

$(C3C_REL_BIN):
	@rm -rf $(C3C_REL_DIR)
	@mkdir -p $(C3C_REL_DIR)
	@echo "[c3-pir] Fetching upstream c3c $(C3C_VERSION) release binary ($(C3C_REL_ASSET)) for differential testing..."
	@curl -fsSL -o $(UPSTREAM_DIR)/$(C3C_REL_ASSET) "$(C3C_REL_URL)"
ifeq ($(suffix $(C3C_REL_ASSET)),.zip)
	@unzip -q -o $(UPSTREAM_DIR)/$(C3C_REL_ASSET) -d $(C3C_REL_DIR)
	@if [ ! -x "$(C3C_REL_BIN)" ] && [ -x "$(C3C_REL_DIR)/c3/c3c" ]; then \
		mv $(C3C_REL_DIR)/c3/* $(C3C_REL_DIR)/; \
	fi
else
	@tar -xzf $(UPSTREAM_DIR)/$(C3C_REL_ASSET) -C $(C3C_REL_DIR) --strip-components=1
endif
	@chmod +x $(C3C_REL_BIN)
	@touch $@

release-c3c: $(C3C_REL_BIN)

$(GEN_DIR)/git_hash.h: $(C3C_SRC)/src/compiler/compiler.c
	@mkdir -p $(GEN_DIR)
	@hash=$$(git -C "$(C3C_SRC)" rev-parse --short HEAD 2>/dev/null || echo "unknown"); \
	printf '#pragma once\n#define GIT_HASH "%s"\n' "$$hash" > $@

$(GEN_DIR)/docs_template.h: $(C3C_SRC)/src/compiler/compiler.c
	@mkdir -p $(GEN_DIR)
	@printf '#pragma once\nstatic const unsigned char docs_html[] = { 0 };\nstatic const unsigned int docs_html_len = 0;\n' > $@

$(UP_OBJ_DIR)/src/compiler/target.o: $(C3C_SRC)/src/compiler/target.c $(GEN_DIR)/git_hash.h $(GEN_DIR)/docs_template.h Makefile
	@mkdir -p $(dir $@)
	@$(CC) $(C3_COMMON_FLAGS) $(C3_UPSTREAM_WARN) -Dtype_setup=pir_type_setup_hook -c $< -o $@

$(UP_OBJ_DIR)/%.o: $(C3C_SRC)/%.c $(GEN_DIR)/git_hash.h $(GEN_DIR)/docs_template.h
	@mkdir -p $(dir $@)
	@$(CC) $(C3_COMMON_FLAGS) $(C3_UPSTREAM_WARN) -c $< -o $@

$(FRONTEND_LIB): $(UPSTREAM_OBJS)
	@echo "[c3-pir] Archiving unmodified upstream c3c frontend -> $@"
	@$(AR) rcs $@ $(UPSTREAM_OBJS)

frontend-lib: $(FRONTEND_LIB)

$(BR_OBJ_DIR)/%.o: src/%.c $(BRIDGE_HDRS) ../common/pir_bridge_common.h $(GEN_DIR)/git_hash.h $(GEN_DIR)/docs_template.h
	@mkdir -p $(dir $@)
	$(CC) $(C3_COMMON_FLAGS) $(BRIDGE_WARN) -Isrc -I../common -c $< -o $@

$(BIN): $(BRIDGE_OBJS) $(FRONTEND_LIB)
	@mkdir -p bin
	@echo "[c3-pir] Linking $@..."
	$(CC) $(OPT) -g -o $@ $(BRIDGE_OBJS) $(FRONTEND_LIB) $(LDFLAGS)

clean:
	rm -rf bin $(OBJ_DIR) $(GEN_DIR) $(FRONTEND_LIB) build/test_out

distclean: clean
	rm -rf build
