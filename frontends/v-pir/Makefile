# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for v-pir: Zero-upstream-edits V 0.5.3 SSA -> PIR v1.0.0 HIR backend
ROOT         := $(abspath ../..)
PIRC         := $(ROOT)/build/pirc

V_VERSION    ?= 0.5.3
V_REPO       ?= https://github.com/vlang/v.git

UPSTREAM_DIR := build/upstream
V_SRC        ?= $(abspath $(UPSTREAM_DIR)/v)
V_BIN        ?= $(V_SRC)/v

CC           ?= cc
BIN          := bin/v-pir
V_SRCS       := $(wildcard src/*.v)

.PHONY: all clean distclean upstream test

all: $(BIN)

$(V_SRC)/Makefile:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[v-pir] Cloning upstream V $(V_VERSION) source (read-only, not vendored)..."
	@git clone --depth 1 --branch $(V_VERSION) "$(V_REPO)" "$(V_SRC)"

$(V_BIN): | $(V_SRC)/Makefile
	@echo "[v-pir] Building upstream V $(V_VERSION) compiler from C bootstrap (vlang/vc)..."
	@$(MAKE) -C "$(V_SRC)" CC="$(CC)"

upstream: $(V_BIN)

$(BIN): $(V_BIN) $(V_SRCS)
	@mkdir -p bin
	@echo "[v-pir] Compiling v-pir against unmodified upstream V $(V_VERSION) compiler library..."
	"$(V_BIN)" -gc none -cc "$(CC)" -o "$(BIN).tmp" src
	@mv -f "$(BIN).tmp" "$(BIN)"

test: $(BIN)
	PIRC=$(PIRC) bash $(ROOT)/tests/v/run_v_tests.sh

clean:
	rm -rf bin build/rt_cache build/test_out

distclean: clean
	rm -rf build
