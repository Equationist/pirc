# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Shared host OS / architecture / canonical PIR target-triple detection for
# frontend bridge Makefiles.

HOST_ARCH      := $(shell uname -m)
HOST_OS        := $(shell uname -s)
NCPU           ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)

ifeq ($(HOST_ARCH),arm64)
  TRIPLE_ARCH  := aarch64
else ifeq ($(HOST_ARCH),aarch64)
  TRIPLE_ARCH  := aarch64
else ifeq ($(HOST_ARCH),amd64)
  TRIPLE_ARCH  := x86_64
else
  TRIPLE_ARCH  := $(HOST_ARCH)
endif

ifeq ($(HOST_OS),Darwin)
  TARGET       ?= $(TRIPLE_ARCH)-apple-darwin
else ifeq ($(HOST_OS),FreeBSD)
  TARGET       ?= $(TRIPLE_ARCH)-unknown-freebsd
else ifeq ($(HOST_OS),OpenBSD)
  TARGET       ?= $(TRIPLE_ARCH)-unknown-openbsd
else ifeq ($(HOST_OS),NetBSD)
  TARGET       ?= $(TRIPLE_ARCH)-unknown-netbsd
else
  TARGET       ?= $(TRIPLE_ARCH)-unknown-linux-gnu
endif
