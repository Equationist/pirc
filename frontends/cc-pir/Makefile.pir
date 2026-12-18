# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# cc-pir — PIR HIR C Frontend (adapted from slimcc)
# Preserves original slimcc copyright (MIT License: Rui Ueyama, Hsiang-Ying Fu).

CC       ?= cc
CFLAGS   ?= -O2 -g
PIRFLAGS := -DBOOTSTRAP_NO_LDOUBLE -Wno-switch

TARGET_OS ?= $(shell uname -s)
ifeq ($(TARGET_OS),Darwin)
PLAT_SRC := platform/macos-arm64-pir.c
else
# Linux, FreeBSD, OpenBSD, NetBSD, DragonFly, and other POSIX hosts.
PLAT_SRC := platform/linux-pir.c
endif

SRCS := alloc.c bitint.c codegen_pir.c hashmap.c main.c parse.c \
        $(PLAT_SRC) preprocess.c strings.c tokenize.c type.c unicode.c

OBJS := $(SRCS:.c=.pir.o)

.PHONY: all clean

all: cc-pir

platform/%.pir.o: platform/%.c slimcc.h platform/pir-common.h
	$(CC) $(CFLAGS) $(PIRFLAGS) -I. -c -o $@ $<

%.pir.o: %.c slimcc.h
	$(CC) $(CFLAGS) $(PIRFLAGS) -I. -c -o $@ $<

cc-pir: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

clean:
	rm -f cc-pir *.pir.o platform/*.pir.o
