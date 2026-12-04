# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

# Makefile for ada83-pir (DIANA Ada 83 -> PIR frontend + runtime + RTL image)
ROOT      := $(abspath ../..)
DIANA_DIR := $(abspath ../diana)
SDK_PATH  := $(shell xcrun --show-sdk-path 2>/dev/null || echo /Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk)
LINKER_FL := -B/usr/bin -Wl,-syslibroot,$(SDK_PATH)
CC        ?= cc
CFLAGS    ?= -std=c99 -O2 -Wall -Wextra -Werror

PIRC      := $(ROOT)/build/pirc
RTL_IMG   := build/rtl_lib
BIN       := bin/diana2pir
BIND_BIN  := bin/ada83_bind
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

ADA_RT_SRCS := \
	runtime/ada_rt_sys.ads \
	runtime/ada_rt_core.ads runtime/ada_rt_core.adb \
	runtime/ada_rt_flt.ads runtime/ada_rt_flt.adb \
	runtime/ada_rt_io.ads runtime/ada_rt_io.adb \
	runtime/ada_rt_task.ads runtime/ada_rt_task.adb \
	runtime/ada_rt_pir.pir

.DELETE_ON_ERROR:

.PHONY: all clean diana2pir rtl runtime selfhost

all: $(BIN) $(BIND_BIN) $(RTL_IMG)/.ready $(RT_ARM64) $(IO_ARM64) $(TK_ARM64) $(PIR_ARM64) $(POS_ARM64) $(RT_X64) $(IO_X64) $(TK_X64) $(PIR_X64) $(POS_X64)

diana2pir: $(BIN) $(BIND_BIN)

STAGE0_SHIM := build/gnat_stage0_shim.o
HOST_ARCH   := $(shell uname -m)
ifeq ($(HOST_ARCH),arm64)
POS_HOST    := $(POS_ARM64)
PIR_HOST    := $(PIR_ARM64)
else
POS_HOST    := $(POS_X64)
PIR_HOST    := $(PIR_X64)
endif
STAGE0_OBJS := $(abspath $(POS_HOST)) $(abspath $(PIR_HOST)) $(abspath $(STAGE0_SHIM))

$(STAGE0_SHIM): gnat_stage0_shim.c | build
	$(CC) $(CFLAGS) -c gnat_stage0_shim.c -o $@

$(BIN) $(BIND_BIN): obj/.bins_ready
	@test -x $@ || gprbuild -j0 -p -P ada83_pir.gpr -largs $(STAGE0_OBJS) $(LINKER_FL)

obj/.bins_ready: ada83_pir.gpr src/*.ads src/*.adb $(DIANA_DIR)/lib/libdiana.a $(POS_HOST) $(PIR_HOST) $(STAGE0_SHIM)
	gprbuild -j0 -p -P ada83_pir.gpr -largs $(STAGE0_OBJS) $(LINKER_FL)
	@touch $@

rtl: $(RTL_IMG)/.ready

$(RTL_IMG)/.ready: rtl/_standrd.aa rtl/system.aa rtl/calendar.aa rtl/text_io.aa rtl/seq__io.aa rtl/dir__io.aa rtl/low__io.aa \
                   $(DIANA_DIR)/share/diana/rtl/io__exc.aa $(DIANA_DIR)/share/diana/rtl/unc__dea.aa $(DIANA_DIR)/share/diana/rtl/unc__con.aa \
                   $(DIANA_DIR)/bin/loadgrmr $(DIANA_DIR)/bin/fixpre $(DIANA_DIR)/bin/parphase $(DIANA_DIR)/bin/libphase $(DIANA_DIR)/bin/semphase $(DIANA_DIR)/bin/errphase $(DIANA_DIR)/bin/writelib
	@rm -rf $(RTL_IMG).tmp $(RTL_IMG)
	@mkdir -p $(RTL_IMG).tmp/ADA__LIB
	@cd $(RTL_IMG).tmp && \
		ln -sf $(DIANA_DIR)/bin exe && \
		cp $(DIANA_DIR)/share/diana/data/PARSE.TBL . && \
		cp $(DIANA_DIR)/share/diana/data/DIANA.TBL . && \
		cp $(DIANA_DIR)/share/diana/data/ADA__LIB.CTL . && \
		exe/loadgrmr >/dev/null && \
		rm -f PARSE.TBL DIANA.TBL && \
		mv '$$$$$$.TMP' PARSE.VM && \
		cp $(abspath rtl/_standrd.aa) _standrd.aa && \
		sh $(DIANA_DIR)/share/diana/scripts/makepre >/dev/null && \
		for f in $(abspath rtl/system.aa) \
		         $(DIANA_DIR)/share/diana/rtl/io__exc.aa \
		         $(abspath rtl/text_io.aa) \
		         $(abspath rtl/seq__io.aa) \
		         $(abspath rtl/dir__io.aa) \
		         $(abspath rtl/low__io.aa) \
		         $(abspath rtl/calendar.aa) \
		         $(DIANA_DIR)/share/diana/rtl/unc__dea.aa \
		         $(DIANA_DIR)/share/diana/rtl/unc__con.aa; do \
			sh $(DIANA_DIR)/share/diana/scripts/front "$$f" >/dev/null || exit 1; \
		done && \
		rm -f *.TMP _standrd.aa && \
		touch .ready
	@mv $(RTL_IMG).tmp $(RTL_IMG)
	@echo "[ada83-pir] Built 64-bit Ada 83 RTL library image in $(RTL_IMG)"

runtime: $(RT_ARM64) $(IO_ARM64) $(TK_ARM64) $(PIR_ARM64) $(POS_ARM64) $(RT_X64) $(IO_X64) $(TK_X64) $(PIR_X64) $(POS_X64)

build:
	@mkdir -p build

$(PIR_ARM64): $(ROOT)/runtime/pir_rt.c | build
	$(CC) $(CFLAGS) -arch arm64 -c $(ROOT)/runtime/pir_rt.c -o $@

$(PIR_X64): $(ROOT)/runtime/pir_rt.c | build
	$(CC) $(CFLAGS) -arch x86_64 -c $(ROOT)/runtime/pir_rt.c -o $@

$(POS_ARM64): $(ROOT)/runtime/pir_os_posix.c $(ROOT)/runtime/pir_os.h | build
	$(CC) $(CFLAGS) -arch arm64 -c $(ROOT)/runtime/pir_os_posix.c -o $@

$(POS_X64): $(ROOT)/runtime/pir_os_posix.c $(ROOT)/runtime/pir_os.h | build
	$(CC) $(CFLAGS) -arch x86_64 -c $(ROOT)/runtime/pir_os_posix.c -o $@

# Parameterized pure-Ada + PIR runtime build: $(1)=short arch, $(2)=cc/ld arch, $(3)=target triple, $(4)=rt.o, $(5)=io.o, $(6)=tk.o
define BUILD_RT_ARCH
build/.rt_$(1)_ready: $(ADA_RT_SRCS) $(BIN) $(RTL_IMG)/.ready $(PIRC) | build
	@rm -rf build/rt_lib_$(1)
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_sys.ads
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_core.ads
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_core.adb -o build/rt_lib_$(1)/ada_rt_core.o
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_flt.ads
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_flt.adb -o build/rt_lib_$(1)/ada_rt_flt.o
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_io.ads
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_io.adb -o build/rt_lib_$(1)/ada_rt_io.o
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_task.ads
	@./ada83-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada_rt_task.adb -o build/rt_lib_$(1)/ada_rt_task.o
	@$(PIRC) --target=$(3) -O2 -c runtime/ada_rt_pir.pir -o build/rt_lib_$(1)/ada_rt_pir.o
	@ld -r -arch $(2) build/rt_lib_$(1)/ada_rt_core.o build/rt_lib_$(1)/ada_rt_pir.o -o $(4)
	@ld -r -arch $(2) build/rt_lib_$(1)/ada_rt_flt.o build/rt_lib_$(1)/ada_rt_io.o -o $(5)
	@cp build/rt_lib_$(1)/ada_rt_task.o $(6)
	@touch $$@
	@echo "[ada83-pir] Built pure-Ada + PIR runtime ($(2))"

$(4) $(5) $(6): build/.rt_$(1)_ready
	@test -f $$@
endef

$(eval $(call BUILD_RT_ARCH,arm64,arm64,aarch64-apple-darwin,$(RT_ARM64),$(IO_ARM64),$(TK_ARM64)))
$(eval $(call BUILD_RT_ARCH,x64,x86_64,x86_64-apple-darwin,$(RT_X64),$(IO_X64),$(TK_X64)))

selfhost: all
	./build_selfhost.sh build/bootstrap --verify-stage2

clean:
	rm -rf bin obj build
