# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

# Makefile for blaise-pir: Zero-upstream-edits Blaise ICodeGen -> PIR backend
ROOT           := $(abspath ../..)
PIRC           := $(ROOT)/build/pirc

BLAISE_REPO    ?= https://github.com/graemeg/blaise.git
BLAISE_RELEASE ?= v0.16.1

HOST_ARCH      := $(shell uname -m)
HOST_OS        := $(shell uname -s)
ifeq ($(HOST_OS),Darwin)
  BLAISE_REL_ASSET := blaise-$(BLAISE_RELEASE)-macos-arm64.tar.gz
else ifeq ($(HOST_OS),FreeBSD)
  BLAISE_REL_ASSET := blaise-$(BLAISE_RELEASE)-freebsd-x86_64.tar.gz
else
  BLAISE_REL_ASSET := blaise-$(BLAISE_RELEASE)-linux-x86_64.tar.gz
endif
BLAISE_REL_URL := https://github.com/graemeg/blaise/releases/download/$(BLAISE_RELEASE)/$(BLAISE_REL_ASSET)

UPSTREAM_DIR   := build/upstream
BLAISE_SRC     ?= $(abspath $(UPSTREAM_DIR)/blaise)
BLAISE_REL_BIN := $(BLAISE_SRC)/releases/$(BLAISE_RELEASE)/blaise
BLAISE_BIN     ?= $(BLAISE_SRC)/compiler/target/blaise

UNIT_CACHE     := build/unit-cache
BIN            := bin/blaise-pir
PAS_SRCS       := $(wildcard src/*.pas)
RT_C           := runtime/blaise_pir_rt.c

.PHONY: all clean distclean upstream bootstrap-blaise test

all: $(BIN)

$(BLAISE_SRC)/compiler/src/main/pascal/Blaise.pas:
	@mkdir -p $(UPSTREAM_DIR)
	@echo "[blaise-pir] Cloning upstream Blaise (read-only, not vendored)..."
	@git clone "$(BLAISE_REPO)" "$(BLAISE_SRC)"

$(BLAISE_REL_BIN): | $(BLAISE_SRC)/compiler/src/main/pascal/Blaise.pas
	@rm -rf $(BLAISE_SRC)/releases/$(BLAISE_RELEASE)
	@mkdir -p $(BLAISE_SRC)/releases/$(BLAISE_RELEASE)
	@echo "[blaise-pir] Fetching Blaise $(BLAISE_RELEASE) bootstrap release binary..."
	@curl -fsSL -o $(BLAISE_SRC)/releases/$(BLAISE_REL_ASSET) "$(BLAISE_REL_URL)"
	@tar -xzf $(BLAISE_SRC)/releases/$(BLAISE_REL_ASSET) -C $(BLAISE_SRC)/releases/$(BLAISE_RELEASE) --strip-components=1
	@touch $@

$(BLAISE_BIN): | $(BLAISE_REL_BIN)
	@echo "[blaise-pir] Bootstrapping upstream Blaise compiler (stage 1 -> 2 -> 3 fixpoint)..."
ifeq ($(HOST_OS),Darwin)
	@cd $(BLAISE_SRC) && ./scripts/macos-dev.sh fixpoint --install
else
	@mkdir -p $(BLAISE_SRC)/compiler/target
	@$(BLAISE_REL_BIN) \
		--source $(BLAISE_SRC)/compiler/src/main/pascal/Blaise.pas \
		--rtl-src $(BLAISE_SRC)/compiler/src/main/pascal \
		--unit-path $(BLAISE_SRC)/compiler/src/main/pascal \
		--unit-path $(BLAISE_SRC)/stdlib/src/main/pascal \
		--output $(BLAISE_BIN)
	@cd $(BLAISE_SRC) && ./scripts/fixpoint-binary.sh --compiler $(BLAISE_BIN)
endif

upstream: $(BLAISE_BIN)
bootstrap-blaise: $(BLAISE_BIN)

$(BIN): $(BLAISE_BIN) $(PAS_SRCS)
	@mkdir -p bin $(UNIT_CACHE)
	@echo "[blaise-pir] Compiling blaise-pir against unmodified upstream Blaise frontend..."
	$(BLAISE_BIN) \
		--source src/blaise_pir.pas \
		--rtl-src $(BLAISE_SRC)/compiler/src/main/pascal \
		--unit-path src \
		--unit-path $(BLAISE_SRC)/compiler/src/main/pascal \
		--unit-path $(BLAISE_SRC)/stdlib/src/main/pascal \
		--unit-cache $(UNIT_CACHE) \
		--output $(BIN).tmp
	@mv -f $(BIN).tmp $(BIN)

clean:
	rm -rf bin $(UNIT_CACHE) build/rt_cache build/test_out

distclean: clean
	rm -rf build
