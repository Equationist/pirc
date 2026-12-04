# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# Makefile for ada95-pir (Ada 95 -> ASIS 2.0 -> Checker -> PIR frontend + runtime)

ROOT      := $(abspath ../..)
HOST_OS   := $(shell uname -s)
ifeq ($(HOST_OS),Darwin)
SDK_PATH  := $(shell xcrun --show-sdk-path 2>/dev/null || echo /Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk)
LINKER_FL := -B/usr/bin -Wl,-syslibroot,$(SDK_PATH)
else
LINKER_FL :=
endif
CC        ?= cc
CFLAGS    ?= -std=c99 -O2 -Wall -Wextra -Werror

PIRC       := $(ROOT)/build/pirc
BIN        := bin/ada95c
BIND_BIN   := bin/ada95_bind
RT_ARM64   := build/ada95_rt_arm64.o
RT_X64     := build/ada95_rt_x64.o
IO_ARM64   := build/ada95_io_arm64.o
IO_X64     := build/ada95_io_x64.o
CONC_ARM64 := build/ada95_conc_arm64.o
CONC_X64   := build/ada95_conc_x64.o
PIR_ARM64  := build/pir_rt_arm64.o
PIR_X64    := build/pir_rt_x64.o
POS_ARM64  := build/pir_os_arm64.o
POS_X64    := build/pir_os_x64.o

ADA_RT_SRCS := \
	runtime/ada95_rt_sys.ads \
	runtime/ada95_rt_core.ads runtime/ada95_rt_core.adb \
	runtime/ada95_rt_io.ads runtime/ada95_rt_io.adb \
	runtime/ada95_rt_conc.ads runtime/ada95_rt_conc.adb \
	runtime/ada95_rt_pir.pir

.DELETE_ON_ERROR:

.PHONY: all clean compiler runtime selfhost

all: $(BIN) $(BIND_BIN) $(RT_ARM64) $(IO_ARM64) $(CONC_ARM64) $(PIR_ARM64) $(POS_ARM64) $(RT_X64) $(IO_X64) $(CONC_X64) $(PIR_X64) $(POS_X64)

compiler: $(BIN) $(BIND_BIN)

HOST_ARCH := $(shell uname -m)
ifeq ($(HOST_ARCH),arm64)
POS_HOST  := $(POS_ARM64)
PIR_HOST  := $(PIR_ARM64)
else
POS_HOST  := $(POS_X64)
PIR_HOST  := $(PIR_X64)
endif
STAGE0_OBJS := $(abspath $(POS_HOST)) $(abspath $(PIR_HOST))

$(BIN) $(BIND_BIN): obj/.bins_ready
	@test -x $@ || gprbuild -j0 -p -P ada95_pir.gpr -largs $(STAGE0_OBJS) $(LINKER_FL)

obj/.bins_ready: ada95_pir.gpr src/support/*.ads src/support/*.adb src/asis/*.ads src/asis/*.adb src/frontend/*.ads src/frontend/*.adb src/sem/*.ads src/sem/*.adb src/codegen/*.ads src/codegen/*.adb src/tools/*.adb $(POS_HOST) $(PIR_HOST)
	gprbuild -j0 -p -P ada95_pir.gpr -largs $(STAGE0_OBJS) $(LINKER_FL)
	@chmod +x ada95-pir
	@touch $@

selfhost: all
	./build_selfhost.sh build/bootstrap --verify-stage2

runtime: $(RT_ARM64) $(IO_ARM64) $(CONC_ARM64) $(PIR_ARM64) $(POS_ARM64) $(RT_X64) $(IO_X64) $(CONC_X64) $(PIR_X64) $(POS_X64)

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

define BUILD_RT_ARCH
build/.rt_$(1)_ready: $(ADA_RT_SRCS) $(BIN) $(PIRC) | build
	@rm -rf build/rt_lib_$(1)
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_sys.ads
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_core.ads
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_core.adb -o build/rt_lib_$(1)/ada95_rt_core.o
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_io.ads
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_io.adb -o build/rt_lib_$(1)/ada95_rt_io.o
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_conc.ads
	@./ada95-pir --no-checks -O2 --target=$(3) -L build/rt_lib_$(1) -c runtime/ada95_rt_conc.adb -o build/rt_lib_$(1)/ada95_rt_conc.o
	@$(PIRC) --target=$(3) -O2 -c runtime/ada95_rt_pir.pir -o build/rt_lib_$(1)/ada95_rt_pir.o
	@ld -r -arch $(2) build/rt_lib_$(1)/ada95_rt_core.o build/rt_lib_$(1)/ada95_rt_pir.o -o $(4)
	@cp build/rt_lib_$(1)/ada95_rt_io.o $(5)
	@cp build/rt_lib_$(1)/ada95_rt_conc.o $(6)
	@touch $$@
	@echo "[ada95-pir] Built pure-Ada 95 + PIR runtime ($(2))"

$(4) $(5) $(6): build/.rt_$(1)_ready
	@test -f $$@
endef

$(eval $(call BUILD_RT_ARCH,arm64,arm64,aarch64-apple-darwin,$(RT_ARM64),$(IO_ARM64),$(CONC_ARM64)))
$(eval $(call BUILD_RT_ARCH,x64,x86_64,x86_64-apple-darwin,$(RT_X64),$(IO_X64),$(CONC_X64)))

clean:
	rm -rf bin obj build
