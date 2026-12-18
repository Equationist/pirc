# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

# Makefile for ada-pir (DIANA Ada 83 -> PIR frontend + runtime + RTL image)
# 100% zero-GNAT, zero-prebuilt-binary bootstrap via pirboot + boot/stage0/ada_s0.adb.
ROOT       := $(abspath ../..)
DIANA_DIR  := $(abspath ../diana)
DIANA_SRC  := $(DIANA_DIR)/source
DIANA_FE   := $(DIANA_DIR)/frontend
CC         ?= cc
CFLAGS     ?= -std=c99 -O2 -Wall -Wextra -Werror

PIRC       ?= $(ROOT)/build/pirc
PIRBOOT    ?= $(ROOT)/build/pirboot
ADA_PML    := $(ROOT)/boot/ada.pml
ADA_S0_SRC := $(ROOT)/boot/stage0/ada_s0.adb

include ../common/host_target.mk

# Query canonical host target metadata from pirc --print-target-info (single source of truth)
PIRC_ABS         := $(abspath $(PIRC))
PIRC_TINFO       := $(shell test -x "$(PIRC_ABS)" && "$(PIRC_ABS)" --print-target-info 2>/dev/null)
HOST_TRIPLE      := $(or $(patsubst triple=%,%,$(filter triple=%,$(PIRC_TINFO))),$(TARGET))
PIRC_OS          := $(patsubst os=%,%,$(filter os=%,$(PIRC_TINFO)))
ifeq ($(strip $(PIRC_OS)),)
  ifeq ($(HOST_OS),Darwin)
    PIRC_OS      := macos
  endif
endif
PIRC_PAL         := $(or $(patsubst pal=%,%,$(filter pal=%,$(PIRC_TINFO))),posix)
PIRC_RT_PAL      := $(or $(patsubst rt_pal=%,%,$(filter rt_pal=%,$(PIRC_TINFO))),runtime/pir_os_posix.c)
PIR_OS_C         := $(ROOT)/$(PIRC_RT_PAL)
SAFE_HOST_TRIPLE := $(subst -,_,$(HOST_TRIPLE))

ifeq ($(filter win32 baremetal uefi,$(PIRC_PAL)),)
  HOST_LIBM      := -lm
else
  HOST_LIBM      :=
endif
ifeq ($(PIRC_PAL),posix)
  HOST_LIBPTHREAD := -lpthread
else
  HOST_LIBPTHREAD :=
endif
HOST_PAL_LIBS    := $(HOST_LIBM) $(HOST_LIBPTHREAD)

# Final native self-hosted toolchain outputs (Stage 2)
DIANA_PROGS := errphase fixpre libphase loadgrmr parphase prettydi semphase writelib
DIANA_BINS  := $(addprefix $(DIANA_DIR)/bin/,$(DIANA_PROGS))
BIN         := bin/diana2pir
BIND_BIN    := bin/ada83_bind
RTL_IMG     := build/rtl_lib

# Bootstrap stage directories
ADA_S0      := build/boot/ada_s0
S1_DIR      := build/stage1
S1_BIN_DIR  := $(S1_DIR)/bin
S1_OBJ_DIR  := $(S1_DIR)/obj
S1_PIR_DIR  := $(S1_DIR)/pir
S1_RTL_IMG  := $(S1_DIR)/rtl_lib
S1_RT_DIR   := $(S1_DIR)/rt
S1_PIR_RT   := $(S1_OBJ_DIR)/pir_rt.o
S1_PIR_OS   := $(S1_OBJ_DIR)/pir_os.o
S1_ALL_BINS := $(addprefix $(S1_BIN_DIR)/,$(DIANA_PROGS) ada83_bind diana2pir)

# Source lists
DIANA_SRCS  := $(wildcard $(DIANA_SRC)/*.a $(DIANA_FE)/*/src/*.a)
A83_SRCS    := $(wildcard src/*.ads src/*.adb)
RTL_SRCS    := \
	rtl/_standrd.aa rtl/system.aa rtl/calendar.aa rtl/text_io.aa \
	rtl/seq__io.aa rtl/dir__io.aa rtl/low__io.aa \
	$(DIANA_DIR)/share/diana/rtl/io__exc.aa \
	$(DIANA_DIR)/share/diana/rtl/unc__dea.aa \
	$(DIANA_DIR)/share/diana/rtl/unc__con.aa
ADA_RT_SRCS := \
	runtime/ada_rt_sys.ads \
	runtime/ada_rt_core.ads runtime/ada_rt_core.adb \
	runtime/ada_rt_flt.ads runtime/ada_rt_flt.adb \
	runtime/ada_rt_io.ads runtime/ada_rt_io.adb \
	runtime/ada_rt_task.ads runtime/ada_rt_task.adb \
	runtime/ada_rt_pir.pir

# Runtime object targets (dual-arch arm64 + x86_64 on macOS; host-only on other OSes)
ifeq ($(PIRC_OS),macos)
  RT_ARM64  := build/ada_rt_arm64.o
  RT_X64    := build/ada_rt_x64.o
  IO_ARM64  := build/ada_io_arm64.o
  IO_X64    := build/ada_io_x64.o
  TK_ARM64  := build/ada_task_arm64.o
  TK_X64    := build/ada_task_x64.o
  PIR_ARM64 := build/pir_rt_arm64.o
  PIR_X64   := build/pir_rt_x64.o
  POS_ARM64 := build/pir_os_arm64.o
  POS_X64   := build/pir_os_x64.o
  RUNTIME_TARGETS := \
	$(RT_ARM64) $(IO_ARM64) $(TK_ARM64) $(PIR_ARM64) $(POS_ARM64) \
	$(RT_X64) $(IO_X64) $(TK_X64) $(PIR_X64) $(POS_X64)
else
  RT_HOST_DIR := build/rt_cache/$(SAFE_HOST_TRIPLE)
  RUNTIME_TARGETS := $(RT_HOST_DIR)/.ready
endif

.DELETE_ON_ERROR:

.PHONY: all clean stage0 stage1 diana2pir rtl runtime selfhost

all: $(BIN) $(BIND_BIN) $(DIANA_BINS) $(RTL_IMG)/.ready $(RUNTIME_TARGETS)

stage0: $(ADA_S0)

stage1: $(S1_ALL_BINS) $(S1_RTL_IMG)/.ready $(S1_RT_DIR)/.ready

diana2pir: $(BIN) $(BIND_BIN) $(DIANA_BINS)

rtl: $(RTL_IMG)/.ready

runtime: $(RUNTIME_TARGETS)

build:
	@mkdir -p build

# ==============================================================================
# Stage 0: Compile boot/stage0/ada_s0.adb via pirboot -> pirc -> $(CC)
# ==============================================================================
$(ADA_S0): $(ADA_S0_SRC) $(ADA_PML) $(PIRBOOT) $(PIRC)
	@mkdir -p build/boot
	@$(PIRBOOT) $(ADA_PML) $(ADA_S0_SRC) --target=$(HOST_TRIPLE) -o build/boot/ada_s0.pir
	@$(PIRC) --target=$(HOST_TRIPLE) -O2 -c build/boot/ada_s0.pir -o build/boot/ada_s0.o
	@$(CC) build/boot/ada_s0.o -o $@ $(HOST_LIBM)
	@echo "[ada-pir] Stage 0 (pirboot): built $@"

# ==============================================================================
# Stage 0 -> Stage 1: Compile all 10 tools with ada_s0 (zero GNAT)
# ==============================================================================
$(S1_PIR_RT): $(ROOT)/runtime/pir_rt.c
	@mkdir -p $(S1_OBJ_DIR)
	@$(CC) $(CFLAGS) -c $< -o $@

$(S1_PIR_OS): $(PIR_OS_C) $(ROOT)/runtime/pir_os.h
	@mkdir -p $(S1_OBJ_DIR)
	@$(CC) $(CFLAGS) -c $< -o $@

define BUILD_S1_DIANA
$(S1_BIN_DIR)/$(1): $(ADA_S0) $(DIANA_SRCS) $(PIRC)
	@mkdir -p $(S1_BIN_DIR) $(S1_OBJ_DIR) $(S1_PIR_DIR)
	@$(ADA_S0) --target=$(HOST_TRIPLE) -I $(DIANA_SRC) $(2) -o $(S1_PIR_DIR)/$(1).pir
	@$(PIRC) --target=$(HOST_TRIPLE) -O2 -c $(S1_PIR_DIR)/$(1).pir -o $(S1_OBJ_DIR)/$(1).o
	@$(CC) $(S1_OBJ_DIR)/$(1).o -o $$@ $(HOST_LIBM)
	@echo "[ada-pir] Stage 1 (ada_s0): $$@"
endef

$(eval $(call BUILD_S1_DIANA,loadgrmr,$(DIANA_FE)/loadgrmr/src/loadgrmr.a))
$(eval $(call BUILD_S1_DIANA,fixpre,$(DIANA_FE)/semphase/src/fixpre.a))
$(eval $(call BUILD_S1_DIANA,parphase,$(DIANA_FE)/parphase/src/parphase.a))
$(eval $(call BUILD_S1_DIANA,libphase,$(DIANA_FE)/libphase/src/libphase.a))
$(eval $(call BUILD_S1_DIANA,semphase,$(DIANA_FE)/semphase/src/semphase.a))
$(eval $(call BUILD_S1_DIANA,errphase,$(DIANA_FE)/errphase/src/errphase.a))
$(eval $(call BUILD_S1_DIANA,writelib,$(DIANA_FE)/writelib/src/writelib.a))
$(eval $(call BUILD_S1_DIANA,prettydi,$(DIANA_FE)/prettydi/src/prettydi.a))

define BUILD_S1_A83
$(S1_BIN_DIR)/$(1): $(ADA_S0) $(A83_SRCS) $(DIANA_SRCS) $(S1_PIR_RT) $(S1_PIR_OS) $(PIRC)
	@mkdir -p $(S1_BIN_DIR) $(S1_OBJ_DIR) $(S1_PIR_DIR)
	@$(ADA_S0) --target=$(HOST_TRIPLE) -I src -I $(DIANA_SRC) src/$(1).adb -o $(S1_PIR_DIR)/$(1).pir
	@$(PIRC) --target=$(HOST_TRIPLE) -O2 -c $(S1_PIR_DIR)/$(1).pir -o $(S1_OBJ_DIR)/$(1).o
	@$(CC) $(S1_OBJ_DIR)/$(1).o $(S1_PIR_RT) $(S1_PIR_OS) -o $$@ $(HOST_PAL_LIBS)
	@echo "[ada-pir] Stage 1 (ada_s0): $$@"
endef

$(eval $(call BUILD_S1_A83,ada83_bind))
$(eval $(call BUILD_S1_A83,diana2pir))

# Parameterized RTL library image build: $(1)=output dir, $(2)=DIANA bin dir, $(3)=label
define BUILD_RTL_IMG
$(1)/.ready: $(RTL_SRCS) $(addprefix $(2)/,loadgrmr fixpre parphase libphase semphase errphase writelib) build_selfhost.sh
	@sh ./build_selfhost.sh --build-rtl "$(abspath $(2))" "$(abspath $(1))"
	@echo "[ada-pir] Built $(3) Ada 83 RTL library image in $(1)"
endef

# Stage-1 RTL image (4-byte enum layout matching ada_s0 Stage-1 binaries)
$(eval $(call BUILD_RTL_IMG,$(S1_RTL_IMG),$(S1_BIN_DIR),Stage-1))

# Stage-1 pure-Ada host runtime (used to link Stage-2 native binaries)
$(S1_RT_DIR)/.ready: $(ADA_RT_SRCS) $(S1_ALL_BINS) $(S1_RTL_IMG)/.ready $(S1_PIR_RT) $(S1_PIR_OS) $(PIRC) ada-pir
	@rm -rf $(S1_RT_DIR)
	@mkdir -p $(S1_RT_DIR)
	@env DIANA_BIN="$(abspath $(S1_BIN_DIR))" DIANA2PIR="$(abspath $(S1_BIN_DIR))/diana2pir" \
		ADA83_BIND="$(abspath $(S1_BIN_DIR))/ada83_bind" RTL_IMG="$(abspath $(S1_RTL_IMG))" PIRC="$(PIRC)" \
		sh -c ' \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_sys.ads && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_core.ads && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_core.adb -o $(S1_RT_DIR)/ada_rt_core.o && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_flt.ads && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_flt.adb -o $(S1_RT_DIR)/ada_rt_flt.o && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_io.ads && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_io.adb -o $(S1_RT_DIR)/ada_rt_io.o && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_task.ads && \
			./ada-pir --no-checks -O2 --target=$(HOST_TRIPLE) -L $(S1_RT_DIR)/lib -c runtime/ada_rt_task.adb -o $(S1_RT_DIR)/ada_rt_task.o'
	@$(PIRC) --target=$(HOST_TRIPLE) -O2 -c runtime/ada_rt_pir.pir -o $(S1_RT_DIR)/ada_rt_pir.o
	@cp $(S1_PIR_RT) $(S1_RT_DIR)/pir_rt.o
	@cp $(S1_PIR_OS) $(S1_RT_DIR)/pir_os.o
	@touch $@
	@echo "[ada-pir] Stage 1: built pure-Ada host runtime ($(HOST_TRIPLE))"

# ==============================================================================
# Stage 1 -> Stage 2: 100% self-hosted native toolchain (all 10 executables)
# ==============================================================================
build/stage2/.ready: $(S1_ALL_BINS) $(S1_RTL_IMG)/.ready $(S1_RT_DIR)/.ready $(DIANA_SRCS) $(A83_SRCS) $(PIRC) ada-pir build_selfhost.sh
	@echo "[ada-pir] Stage 1 -> Stage 2: building 100% self-hosted Ada 83 + DIANA toolchain..."
	@env DIANA_BIN="$(abspath $(S1_BIN_DIR))" \
		DIANA2PIR="$(abspath $(S1_BIN_DIR))/diana2pir" \
		ADA83_BIND="$(abspath $(S1_BIN_DIR))/ada83_bind" \
		RTL_IMG="$(abspath $(S1_RTL_IMG))" \
		ADA_RT_DIR="$(abspath $(S1_RT_DIR))" \
		PIRC="$(PIRC)" \
		sh ./build_selfhost.sh build/stage2 --install
	@touch $@

$(BIN) $(BIND_BIN) $(DIANA_BINS): build/stage2/.ready
	@if [ ! -x "$@" ]; then \
		mkdir -p "$(dir $@)"; \
		cp "build/stage2/bin/$(notdir $@)" "$@"; \
	fi

# ==============================================================================
# Native Stage-2 RTL library image (1-byte packed enums, 6,748 B DIANA.BIN)
# ==============================================================================
$(eval $(call BUILD_RTL_IMG,$(RTL_IMG),$(DIANA_DIR)/bin,native 64-bit))

# ==============================================================================
# Native Stage-2 pure-Ada + PIR runtime objects
# ==============================================================================
ifeq ($(PIRC_OS),macos)
$(PIR_ARM64): $(ROOT)/runtime/pir_rt.c | build
	$(CC) $(CFLAGS) -arch arm64 -c $< -o $@

$(PIR_X64): $(ROOT)/runtime/pir_rt.c | build
	$(CC) $(CFLAGS) -arch x86_64 -c $< -o $@

$(POS_ARM64): $(PIR_OS_C) $(ROOT)/runtime/pir_os.h | build
	$(CC) $(CFLAGS) -arch arm64 -c $< -o $@

$(POS_X64): $(PIR_OS_C) $(ROOT)/runtime/pir_os.h | build
	$(CC) $(CFLAGS) -arch x86_64 -c $< -o $@

# Parameterized pure-Ada + PIR runtime build: $(1)=short arch, $(2)=cc/ld arch, $(3)=target triple, $(4)=rt.o, $(5)=io.o, $(6)=tk.o
define BUILD_RT_ARCH
build/.rt_$(1)_ready: $(ADA_RT_SRCS) $(BIN) $(BIND_BIN) $(DIANA_BINS) $(RTL_IMG)/.ready $(PIRC) ada-pir | build
	@rm -rf build/rt_lib_$(1)
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_sys.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_core.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_core.adb -o build/rt_lib_$(1)/ada_rt_core.o
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_flt.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_flt.adb -o build/rt_lib_$(1)/ada_rt_flt.o
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_io.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_io.adb -o build/rt_lib_$(1)/ada_rt_io.o
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_task.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_task.adb -o build/rt_lib_$(1)/ada_rt_task.o
	@$(PIRC) --target=$(3) -O2 -c runtime/ada_rt_pir.pir -o build/rt_lib_$(1)/ada_rt_pir.o
	@ld -r -arch $(2) build/rt_lib_$(1)/ada_rt_core.o build/rt_lib_$(1)/ada_rt_pir.o -o $(4)
	@ld -r -arch $(2) build/rt_lib_$(1)/ada_rt_flt.o build/rt_lib_$(1)/ada_rt_io.o -o $(5)
	@cp build/rt_lib_$(1)/ada_rt_task.o $(6)
	@touch $$@
	@echo "[ada-pir] Built pure-Ada + PIR runtime ($(2))"

$(4) $(5) $(6): build/.rt_$(1)_ready
	@test -f $$@
endef

$(eval $(call BUILD_RT_ARCH,arm64,arm64,aarch64-apple-darwin,$(RT_ARM64),$(IO_ARM64),$(TK_ARM64)))
$(eval $(call BUILD_RT_ARCH,x64,x86_64,x86_64-apple-darwin,$(RT_X64),$(IO_X64),$(TK_X64)))
else
$(RT_HOST_DIR)/.ready: $(ADA_RT_SRCS) $(ROOT)/runtime/pir_rt.c $(PIR_OS_C) $(ROOT)/runtime/pir_os.h $(BIN) $(BIND_BIN) $(DIANA_BINS) $(RTL_IMG)/.ready $(PIRC) ada-pir
	@rm -rf $(RT_HOST_DIR)
	@mkdir -p $(RT_HOST_DIR)
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_sys.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_core.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_core.adb -o $(RT_HOST_DIR)/ada_rt_core.o
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_flt.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_flt.adb -o $(RT_HOST_DIR)/ada_rt_flt.o
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_io.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_io.adb -o $(RT_HOST_DIR)/ada_rt_io.o
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_task.ads
	@./ada-pir --no-checks -O2 --pirc=$(PIRC) --target=$(HOST_TRIPLE) -L $(RT_HOST_DIR)/lib -c runtime/ada_rt_task.adb -o $(RT_HOST_DIR)/ada_rt_task.o
	@$(PIRC) --target=$(HOST_TRIPLE) -O2 -c runtime/ada_rt_pir.pir -o $(RT_HOST_DIR)/ada_rt_pir.o
	@$(CC) $(CFLAGS) -c $(ROOT)/runtime/pir_rt.c -o $(RT_HOST_DIR)/pir_rt.o
	@$(CC) $(CFLAGS) -c $(PIR_OS_C) -o $(RT_HOST_DIR)/pir_os.o
	@touch $@
	@echo "[ada-pir] Built pure-Ada + PIR host runtime ($(HOST_TRIPLE))"
endif

# ==============================================================================
# Self-hosting fixed-point verification (142/142 bit-exact PIR)
# ==============================================================================
selfhost: all
	@PIRC="$(PIRC)" sh ./build_selfhost.sh build/bootstrap --verify-stage2

clean:
	rm -rf bin obj build $(DIANA_DIR)/bin
