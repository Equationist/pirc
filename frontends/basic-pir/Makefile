# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Makefile for basic-pir: Adapted Multics BASIC -> PIR v1.0.0 Compiler.
# Built in 100% PL/I using our self-hosted Multics PL/I compiler (pl1-pir)
# and shared Multics frontend rules (frontends/common/multics_pl1.mk).

ROOT           := $(abspath ../..)
FE_NAME        := basic-pir
BIN            := bin/basic-pir
RT_LIB_NAME    := libbasicrt.a
RT_C           := runtime/basic_pir_rt.c
INC_DIR        := multics/include
MULTICS_SRCS   := multics/basic_data.pl1 multics/basic_next_line.pl1 multics/basic_.pl1
SRC_SRCS       := src/basic_pir_emit.pl1 src/basic_pir_main.pl1
DEF_GLOB_UNITS := m_basic_data

include ../common/multics_pl1.mk
