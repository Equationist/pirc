# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Makefile for cobol-pir: Adapted Multics COBOL -> PIR v1.0.0 Compiler.
# Built in 100% PL/I using our self-hosted Multics PL/I compiler (pl1-pir)
# and shared Multics frontend rules (frontends/common/multics_pl1.mk).

ROOT           := $(abspath ../..)
FE_NAME        := cobol-pir
BIN            := bin/cobol-pir
RT_LIB_NAME    := libcobolrt.a
RT_C           := runtime/cobol_pir_rt.c
INC_DIR        := multics/include
MULTICS_SRCS   := multics/cobol_reswd_table.pl1 multics/cobol_lex.pl1 multics/cobol_ddsyntax.pl1 multics/cobol_pdstax.pl1
SRC_SRCS       := src/cobol_pir_emit.pl1 src/cobol_pir_main.pl1
DEF_GLOB_UNITS := m_cobol_reswd_table

include ../common/multics_pl1.mk
