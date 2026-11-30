# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

# Makefile for zig-pir: Zero-upstream-edits Zig AIR -> PIR codegen backend
ROOT         := $(abspath ../..)
PIRC         := $(ROOT)/build/pirc

ZIG_VERSION  ?= 0.17.1
ZIG_SRC_URL  := https://ziglang.org/download/$(ZIG_VERSION)/zig-$(ZIG_VERSION).tar.xz
ZIG_SRC_SHA  := 1e89bf06610b769a8c77676c6c8d54b093a0db60f4891f2f91014829012f0e24

HOST_ARCH    := $(shell uname -m)
HOST_OS      := $(shell uname -s)
ifeq ($(HOST_OS),Darwin)
  ifeq ($(HOST_ARCH),arm64)
    ZIG_BIN_NAME := zig-aarch64-macos-$(ZIG_VERSION)
    ZIG_BIN_SHA  := 75f1bc7a1e9852f17ec9a0c1895f767c4ec56d46bc8a834920eece1d0359dd8d
  else
    ZIG_BIN_NAME := zig-x86_64-macos-$(ZIG_VERSION)
    ZIG_BIN_SHA  :=
  endif
else
  ifeq ($(HOST_ARCH),aarch64)
    ZIG_BIN_NAME := zig-aarch64-linux-$(ZIG_VERSION)
    ZIG_BIN_SHA  :=
  else
    ZIG_BIN_NAME := zig-x86_64-linux-$(ZIG_VERSION)
    ZIG_BIN_SHA  :=
  endif
endif

UPSTREAM_DIR := build/upstream
ZIG_SRC      ?= $(abspath $(UPSTREAM_DIR)/zig-$(ZIG_VERSION))
ZIG_BIN      ?= $(if $(shell command -v zig 2>/dev/null),$(shell command -v zig),$(abspath $(UPSTREAM_DIR)/$(ZIG_BIN_NAME)/zig))
ZIG_OPT      ?= ReleaseFast

MOD_ROOT     := build/mod_root
BIN          := bin/zig-pir

.PHONY: all clean upstream bridge-mod test

all: $(BIN)

$(UPSTREAM_DIR)/zig-$(ZIG_VERSION)/src/Compilation.zig:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[zig-pir] Fetching upstream Zig $(ZIG_VERSION) source (read-only, not vendored)..."
	@curl -fsSL -o $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz "$(ZIG_SRC_URL)"
	@if [ -n "$(ZIG_SRC_SHA)" ]; then \
		echo "$(ZIG_SRC_SHA)  $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz" | shasum -a 256 -c -; \
	fi
	@tar -xf $(UPSTREAM_DIR)/zig-$(ZIG_VERSION).tar.xz -C $(UPSTREAM_DIR)

$(UPSTREAM_DIR)/$(ZIG_BIN_NAME)/zig:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[zig-pir] Fetching Zig $(ZIG_VERSION) host toolchain..."
	@curl -fsSL -o $(UPSTREAM_DIR)/$(ZIG_BIN_NAME).tar.xz "https://ziglang.org/download/$(ZIG_VERSION)/$(ZIG_BIN_NAME).tar.xz"
	@if [ -n "$(ZIG_BIN_SHA)" ]; then \
		echo "$(ZIG_BIN_SHA)  $(UPSTREAM_DIR)/$(ZIG_BIN_NAME).tar.xz" | shasum -a 256 -c -; \
	fi
	@tar -xf $(UPSTREAM_DIR)/$(ZIG_BIN_NAME).tar.xz -C $(UPSTREAM_DIR)

upstream: $(ZIG_SRC)/src/Compilation.zig $(ZIG_BIN)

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

$(BIN): $(MOD_ROOT)/zig_api.zig $(ZIG_BIN) build.zig $(wildcard src/*.zig)
	@mkdir -p bin
	$(ZIG_BIN) build -Doptimize=$(ZIG_OPT) -Dzig-version=$(ZIG_VERSION) --prefix zig-out
	cp zig-out/bin/zig-pir $(BIN)

clean:
	rm -rf bin zig-out .zig-cache $(MOD_ROOT)

distclean: clean
	rm -rf build
