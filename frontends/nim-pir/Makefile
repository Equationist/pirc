# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for nim-pir: Zero-upstream-edits Nim compiler frontend -> PIR v1.0.0 HIR backend
ROOT         := $(abspath ../..)
PIRC         ?= $(ROOT)/build/pirc

NIM_VERSION  ?= 2.4.4
NIM_TARBALL  := nim-$(NIM_VERSION).tar.xz
NIM_URL      ?= https://nim-lang.org/download/$(NIM_TARBALL)

UPSTREAM_DIR := build/upstream
NIM_SRC      ?= $(abspath $(UPSTREAM_DIR)/nim)
NIM_BIN      ?= $(NIM_SRC)/bin/nim

NIM_CACHE    := build/nimcache
BIN          := bin/nim-pir
NIM_SRCS     := $(wildcard src/*.nim)
RT_C         := runtime/nim_pir_rt.c

NCPU := $(shell sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)

.PHONY: all clean distclean upstream test

all: $(BIN)

$(NIM_SRC)/makefile:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[nim-pir] Fetching upstream Nim $(NIM_VERSION) source tarball (read-only, not vendored)..."
	@curl -fsSL -o $(UPSTREAM_DIR)/$(NIM_TARBALL) "$(NIM_URL)"
	@tar -xJf $(UPSTREAM_DIR)/$(NIM_TARBALL) -C $(UPSTREAM_DIR)
	@rm -rf $(NIM_SRC)
	@mv $(UPSTREAM_DIR)/nim-$(NIM_VERSION) $(NIM_SRC)

$(NIM_BIN): | $(NIM_SRC)/makefile
	@echo "[nim-pir] Building upstream Nim $(NIM_VERSION) compiler from C sources..."
	@$(MAKE) -C $(NIM_SRC) -j$(NCPU)

upstream: $(NIM_BIN)

$(BIN): $(NIM_BIN) $(NIM_SRCS)
	@mkdir -p bin $(NIM_CACHE)
	@echo "[nim-pir] Compiling nim-pir against unmodified upstream Nim $(NIM_VERSION) compiler library..."
	$(NIM_BIN) c \
		--gcc.exe:"$(CC)" \
		--gcc.linkerexe:"$(CC)" \
		--clang.exe:"$(CC)" \
		--clang.linkerexe:"$(CC)" \
		-d:nimcore \
		-d:release \
		--mm:refc \
		--threads:off \
		--hints:off \
		--warnings:off \
		--nimcache:$(NIM_CACHE) \
		--path:$(NIM_SRC) \
		--path:$(NIM_SRC)/dist/checksums/src \
		-o:$(BIN).tmp \
		src/nim_pir.nim
	@mv -f $(BIN).tmp $(BIN)

test: $(BIN)
	@PIRC="$(PIRC)" bash $(ROOT)/tests/nim/run_nim_tests.sh

clean:
	rm -rf bin $(NIM_CACHE) build/rt_cache build/test_out

distclean: clean
	rm -rf build
