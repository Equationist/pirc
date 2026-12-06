# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

# Makefile for zig-pir: Zero-upstream-edits Zig AIR -> PIR codegen backend
# Pure-C bootstrap: builds bin/zig-pir using only make, $(CC), linker, and POSIX sh
# (via upstream Zig's stage1/wasm2c.c + stage1/zig1.wasm -> zig1 -> C backend -> $(CC)).
# Zero prebuilt host zig binary download; upstream Zig source stays 100% read-only.

ROOT         := $(abspath ../..)
PIRC         := $(ROOT)/build/pirc

ZIG_VERSION  ?= 0.17.1
ZIG_SRC_URL  := https://ziglang.org/download/$(ZIG_VERSION)/zig-$(ZIG_VERSION).tar.xz
ZIG_SRC_SHA  := 1e89bf06610b769a8c77676c6c8d54b093a0db60f4891f2f91014829012f0e24

CC           ?= cc
CC_OPT       ?= -O2
# ReleaseFast or ReleaseSmall (supported by upstream zig1 bootstrap C backend)
ZIG_OPT      ?= ReleaseFast

HOST_OS      := $(shell uname -s)
HOST_ARCH    := $(shell uname -m)

ifeq ($(HOST_OS),Darwin)
  ZIG_HOST_OS := macos
  STACK_FLAG  := -Wl,-stack_size,0x3000000
else ifeq ($(HOST_OS),FreeBSD)
  ZIG_HOST_OS := freebsd
  STACK_FLAG  := -Wl,-z,stack-size=0x3000000
else
  ZIG_HOST_OS := linux
  STACK_FLAG  := -Wl,-z,stack-size=0x3000000
endif

ifeq ($(HOST_ARCH),arm64)
  ZIG_HOST_ARCH := aarch64
else ifeq ($(HOST_ARCH),aarch64)
  ZIG_HOST_ARCH := aarch64
else ifeq ($(HOST_ARCH),amd64)
  ZIG_HOST_ARCH := x86_64
else
  ZIG_HOST_ARCH := $(HOST_ARCH)
endif

ZIG_HOST_TRIPLE ?= $(ZIG_HOST_ARCH)-$(ZIG_HOST_OS)

# Work around GCC bugs 119085 (union SRA miscompilation) and 94081 (packed-member warnings)
# on C backend output, matching upstream Zig's bootstrap.c.
CC_IS_GCC := $(shell printf '' | $(CC) -dM -E - 2>/dev/null | awk '/__GNUC__/{g=1} /__clang__/{c=1} END{if (g && !c) print 1}')
GCC_WORKAROUND_FLAGS := $(if $(CC_IS_GCC),-fno-tree-sra -Wno-address-of-packed-member,)

UPSTREAM_DIR    := build/upstream
DEFAULT_ZIG_SRC := $(abspath $(UPSTREAM_DIR)/zig-$(ZIG_VERSION))
ZIG_SRC         ?= $(DEFAULT_ZIG_SRC)

MOD_ROOT     := build/mod_root
BOOT_DIR     := build/zig_boot
WASM2C       := $(BOOT_DIR)/zig-wasm2c
ZIG1_C       := $(BOOT_DIR)/zig1.c
ZIG1         := $(BOOT_DIR)/zig1
BOOT_CONFIG  := $(BOOT_DIR)/config.zig
COMPILERRT_C := $(BOOT_DIR)/compiler_rt.c
COMPILERRT_O := $(BOOT_DIR)/compiler_rt.o
ZIG_PIR_C    := $(BOOT_DIR)/zig_pir.c
ZIG_PIR_O    := $(BOOT_DIR)/zig_pir.o
BIN          := bin/zig-pir

ZIG_C_CFLAGS := -std=c99 $(CC_OPT) -fno-stack-protector -fno-strict-aliasing \
                -I$(ZIG_SRC)/stage1 $(GCC_WORKAROUND_FLAGS)
ZIG_LDFLAGS  := $(STACK_FLAG) -lm -pthread

.PHONY: all clean distclean upstream bootstrap bridge-mod test

all: $(BIN)

# Fallback download ONLY when upstream Zig source tree is not already present.
$(DEFAULT_ZIG_SRC)/src/Compilation.zig:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[zig-pir] Fetching upstream Zig $(ZIG_VERSION) source (read-only, not vendored)..."
	@curl -fsSL -o $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz "$(ZIG_SRC_URL)"
	@if [ -n "$(ZIG_SRC_SHA)" ]; then \
		if command -v sha256sum >/dev/null 2>&1; then \
			echo "$(ZIG_SRC_SHA)  $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz" | sha256sum -c -; \
		else \
			echo "$(ZIG_SRC_SHA)  $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz" | shasum -a 256 -c -; \
		fi; \
	fi
	@tar -xf $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz -C $(UPSTREAM_DIR)

upstream: $(ZIG_SRC)/src/Compilation.zig

# Stage 0: build wasm2c translator from unmodified upstream stage1/wasm2c.c
$(WASM2C): $(ZIG_SRC)/src/Compilation.zig
	@mkdir -p $(BOOT_DIR)
	@echo "[zig-pir] Building zig-wasm2c with $(CC)..."
	$(CC) -std=c99 -O2 -o $@ $(ZIG_SRC)/stage1/wasm2c.c

# Stage 1a: translate upstream stage1/zig1.wasm -> build/zig_boot/zig1.c
$(ZIG1_C): $(WASM2C)
	@echo "[zig-pir] Translating stage1/zig1.wasm -> $@..."
	$(WASM2C) $(ZIG_SRC)/stage1/zig1.wasm $@

# Stage 1b: compile zig1 native bootstrap compiler with $(CC)
$(ZIG1): $(ZIG1_C)
	@echo "[zig-pir] Compiling bootstrap zig1 with $(CC)..."
	$(CC) -std=c99 -Os -fno-strict-aliasing -I$(ZIG_SRC)/stage1 \
		-o $@ $(ZIG1_C) $(ZIG_SRC)/stage1/wasi.c -lm

bootstrap: $(ZIG1)

# Build options module matching build.zig (have_llvm = false, dev = .cbe)
$(BOOT_CONFIG): Makefile
	@mkdir -p $(BOOT_DIR)
	@printf '%s\n' \
		'// Auto-generated build_options for zig-pir pure-C bootstrap.' \
		'pub const mem_leak_frames: u32 = 0;' \
		'pub const have_llvm = false;' \
		'pub const llvm_has_m68k = false;' \
		'pub const llvm_has_csky = false;' \
		'pub const llvm_has_arc = false;' \
		'pub const llvm_has_xtensa = false;' \
		'pub const debug_gpa = false;' \
		'pub const version: [:0]const u8 = "$(ZIG_VERSION)";' \
		'pub const semver = @import("std").SemanticVersion.parse(version) catch unreachable;' \
		'pub const enable_debug_extensions = true;' \
		'pub const enable_logging = false;' \
		'pub const enable_link_snapshots = false;' \
		'pub const enable_tracy = false;' \
		'pub const enable_tracy_callstack = false;' \
		'pub const enable_tracy_allocation = false;' \
		'pub const tracy_callstack_depth: u32 = 0;' \
		'pub const value_tracing = false;' \
		'pub const skip_non_native = false;' \
		'pub const dev = .cbe;' \
		'pub const io_mode: enum { threaded, evented } = .threaded;' \
		'pub const value_interpret_mode: enum { direct, by_name } = .direct;' \
		> $@

# Read-only facade exposing upstream Zig compiler frontend (zero upstream edits)
$(MOD_ROOT)/zig_api.zig: $(ZIG_SRC)/src/Compilation.zig
	@mkdir -p $(MOD_ROOT)
	@ln -sfn $(ZIG_SRC)/src $(MOD_ROOT)/upstream
	@printf '%s\n' \
		'// Auto-generated read-only facade over upstream Zig compiler frontend.' \
		'pub const Compilation = @import("upstream/Compilation.zig");' \
		'pub const Zcu = @import("upstream/Zcu.zig");' \
		'pub const Air = @import("upstream/Air.zig");' \
		'pub const Sema = @import("upstream/Sema.zig");' \
		'pub const InternPool = @import("upstream/InternPool.zig");' \
		'pub const Type = @import("upstream/Type.zig");' \
		'pub const Value = @import("upstream/Value.zig");' \
		'pub const Module = @import("upstream/Module.zig");' \
		'pub const target_util = @import("upstream/target.zig");' \
		'pub const codegen = @import("upstream/codegen.zig");' \
		'pub const link = @import("upstream/link.zig");' \
		'pub const dev = @import("upstream/dev.zig");' \
		> $@

bridge-mod: $(MOD_ROOT)/zig_api.zig

# Emit compiler_rt.c via zig1 C backend and compile to object file
$(COMPILERRT_C): $(ZIG1)
	@echo "[zig-pir] Emitting compiler_rt.c via zig1..."
	$(ZIG1) $(ZIG_SRC)/lib build-obj \
		-ofmt=c -lc -OReleaseSmall \
		--name compiler_rt -femit-bin=$@ \
		-target $(ZIG_HOST_TRIPLE) \
		-Mroot=/lib/compiler_rt.zig

$(COMPILERRT_O): $(COMPILERRT_C)
	@echo "[zig-pir] Compiling compiler_rt.c with $(CC)..."
	$(CC) $(ZIG_C_CFLAGS) -c -o $@ $<

# Emit zig_pir.c via zig1 C backend directly from src/main.zig
$(ZIG_PIR_C): $(ZIG1) $(MOD_ROOT)/zig_api.zig $(BOOT_CONFIG) $(wildcard src/*.zig)
	@echo "[zig-pir] Emitting zig_pir.c via zig1 (-O$(ZIG_OPT))..."
	$(ZIG1) $(ZIG_SRC)/lib build-exe \
		-ofmt=c -lc -O$(ZIG_OPT) \
		--name zig-pir -femit-bin=$@ \
		-target $(ZIG_HOST_TRIPLE) \
		--dep zig_compiler --dep build_options -Mroot=src/main.zig \
		--dep build_options -Mzig_compiler=$(MOD_ROOT)/zig_api.zig \
		-Mbuild_options=$(BOOT_CONFIG)

$(ZIG_PIR_O): $(ZIG_PIR_C)
	@echo "[zig-pir] Compiling zig_pir.c with $(CC)..."
	$(CC) $(ZIG_C_CFLAGS) -c -o $@ $<

$(BIN): $(ZIG_PIR_O) $(COMPILERRT_O)
	@mkdir -p bin
	@echo "[zig-pir] Linking $@..."
	$(CC) -o $@ $(ZIG_PIR_O) $(COMPILERRT_O) $(ZIG_LDFLAGS)

test: $(BIN)
	PIRC=$(PIRC) bash $(ROOT)/tests/zig/run_zig_tests.sh

clean:
	rm -rf bin zig-out .zig-cache $(MOD_ROOT) $(BOOT_DIR)

distclean: clean
	rm -rf build
