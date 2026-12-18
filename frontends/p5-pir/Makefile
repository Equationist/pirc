# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Makefile for p5-pir: Pure-PML zero-binary-bootstrap Pascal-P5 (ISO/IEC 7185) -> PIR compiler
# Builds bin/p5-pir + self-hosted bin/pcom + self-hosted bin/p5_to_pir directly from Pascal
# sources using only make, CC, ar, linker, POSIX sh/awk, $(ROOT)/build/pirc, and $(ROOT)/build/pirboot
# (zero Stage-0 compiler code, zero prebuilt Pascal binaries).

ROOT             := $(abspath ../..)
PIRC             ?= $(ROOT)/build/pirc
PIRBOOT          ?= $(ROOT)/build/pirboot
CC               ?= cc
AR               ?= ar
C99_FLAGS        := -std=c99 -O2 \
                    -Wall -Wextra -Werror -Wswitch-enum -Wconversion \
                    -Wshadow -Wstrict-prototypes -Wmissing-prototypes
PIR_RT_CFLAGS    := -std=c99 -O2

include ../common/host_target.mk

PIRC_ABS         := $(abspath $(PIRC))
PIRBOOT_ABS      := $(abspath $(PIRBOOT))

TARGET_PAL        = $(shell test -x "$(PIRC_ABS)" && "$(PIRC_ABS)" --target="$(TARGET)" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')
PAL_LDFLAGS       = $(if $(filter posix,$(TARGET_PAL)),-lpthread -lm,$(if $(filter win32,$(TARGET_PAL)),-lm,$(if $(TARGET_PAL),,-lpthread -lm)))

HOST_PAL          = $(shell test -x "$(PIRC_ABS)" && "$(PIRC_ABS)" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')
HOST_PAL_LDFLAGS  = $(if $(filter posix,$(HOST_PAL)),-lpthread,$(if $(HOST_PAL),,-lpthread))

BOOT_DIR         := build/boot
BOOT_PML         := $(ROOT)/boot/pascal.pml
STAGE2_DIR       := build/stage2
STAGE3_DIR       := build/stage3
DRIVER_DIR       := build/driver
RT_OUT           := build/runtime/$(TARGET)
RT_LIB           := $(RT_OUT)/libp5rt.a

PCOM_SRC         := src/pcom.pas
MPB_INC          := src/mpb64.inc
PCOM_PP          := $(STAGE2_DIR)/pcom_pp.pas

LOWER_SRC        := src/p5_to_pir.pas
LOWER_PP         := $(STAGE2_DIR)/p5_to_pir_pp.pas

STAGE1_PIR       := $(BOOT_DIR)/pcom_s1.pir
STAGE1_OBJ       := $(BOOT_DIR)/pcom_s1.o
STAGE1_BIN       := $(BOOT_DIR)/pcom_s1

STAGE1_LOWER_PIR := $(BOOT_DIR)/p5_to_pir_s1.pir
STAGE1_LOWER_OBJ := $(BOOT_DIR)/p5_to_pir_s1.o
STAGE1_LOWER_BIN := $(BOOT_DIR)/p5_to_pir_s1

DRIVER_BIN       := bin/p5-pir
DRIVER_OBJ       := $(DRIVER_DIR)/p5_driver.o
DRIVER_PIRRT_OBJ := $(DRIVER_DIR)/pir_rt.o
DRIVER_PIROS_OBJ := $(DRIVER_DIR)/pir_os.o
PCOM_BIN         := bin/pcom
LOWER_BIN        := bin/p5_to_pir

PIR_OS_H         := $(ROOT)/runtime/pir_os.h
PIR_BUFIO_H      := $(ROOT)/runtime/pir_rt_bufio.h
RT_P5_C          := runtime/p5_pir_rt.c
RT_PIR_C         := $(ROOT)/runtime/pir_rt.c
RT_P5_OBJ        := $(RT_OUT)/p5_pir_rt.o
RT_PIR_OBJ       := $(RT_OUT)/pir_rt.o
RT_PIROS_OBJ     := $(RT_OUT)/pir_os.o

.DELETE_ON_ERROR:

.PHONY: all stage1 runtime fixpoint clean distclean

all: $(DRIVER_BIN) $(PCOM_BIN) $(LOWER_BIN) $(RT_LIB)

$(ROOT)/build/pirc:
	$(MAKE) -C $(ROOT) build/pirc

$(ROOT)/build/pirboot:
	$(MAKE) -C $(ROOT) build/pirboot

# ---- Runtime archive (libp5rt.a = p5_pir_rt.o + pir_rt.o + pir_os.o) ----
$(RT_P5_OBJ): $(RT_P5_C) $(PIR_OS_H) $(PIR_BUFIO_H)
	@mkdir -p $(RT_OUT)
	$(CC) $(C99_FLAGS) -c $< -o $@

$(RT_PIR_OBJ): $(RT_PIR_C)
	@mkdir -p $(RT_OUT)
	$(CC) $(PIR_RT_CFLAGS) -c $< -o $@

$(RT_PIROS_OBJ): $(PIR_OS_H) $(PIRC_ABS)
	@mkdir -p $(RT_OUT)
	@pal_rel="$$("$(PIRC_ABS)" --target="$(TARGET)" --print-target-info | sed -n 's/^rt_pal=//p')"; \
	if [ -z "$$pal_rel" ]; then echo "[p5-pir] error: pirc --print-target-info returned empty rt_pal" >&2; exit 1; fi; \
	$(CC) $(PIR_RT_CFLAGS) -c "$(ROOT)/$$pal_rel" -o $@

$(RT_LIB): $(RT_P5_OBJ) $(RT_PIR_OBJ) $(RT_PIROS_OBJ)
	$(AR) rcs $@ $(RT_P5_OBJ) $(RT_PIR_OBJ) $(RT_PIROS_OBJ)

runtime: $(RT_LIB)

# ---- Driver binary (bin/p5-pir = PAL-backed OS-agnostic CLI driver p5_driver.c + pir_rt.o + pir_os.o) ----
$(DRIVER_OBJ): src/p5_driver.c $(PIR_OS_H) $(PIR_BUFIO_H)
	@mkdir -p $(DRIVER_DIR)
	$(CC) $(C99_FLAGS) -c $< -o $@

$(DRIVER_PIRRT_OBJ): $(RT_PIR_C)
	@mkdir -p $(DRIVER_DIR)
	$(CC) $(PIR_RT_CFLAGS) -c $< -o $@

$(DRIVER_PIROS_OBJ): $(PIR_OS_H) $(PIRC_ABS)
	@mkdir -p $(DRIVER_DIR)
	@pal_rel="$$("$(PIRC_ABS)" --print-target-info | sed -n 's/^rt_pal=//p')"; \
	if [ -z "$$pal_rel" ]; then echo "[p5-pir] error: pirc --print-target-info returned empty host rt_pal" >&2; exit 1; fi; \
	$(CC) $(PIR_RT_CFLAGS) -c "$(ROOT)/$$pal_rel" -o $@

$(DRIVER_BIN): $(DRIVER_OBJ) $(DRIVER_PIRRT_OBJ) $(DRIVER_PIROS_OBJ)
	@mkdir -p bin
	$(CC) $(DRIVER_OBJ) $(DRIVER_PIRRT_OBJ) $(DRIVER_PIROS_OBJ) -o $@.tmp $(HOST_PAL_LDFLAGS)
	@mv -f $@.tmp $@

# ---- Stage 1: Pure declarative PML (pirboot + boot/pascal.pml) -> pcom_s1 + p5_to_pir_s1 ----
$(STAGE1_PIR): $(BOOT_PML) $(PCOM_SRC) $(MPB_INC) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[p5-pir] Stage 1: pirboot (pure PML) -> $(STAGE1_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(BOOT_PML) $(PCOM_SRC) -I src -DWRDSIZ64 --target=$(TARGET) -o $@

$(STAGE1_OBJ): $(STAGE1_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_BIN): $(STAGE1_OBJ) $(RT_LIB)
	$(CC) $(STAGE1_OBJ) $(RT_LIB) -o $@ $(PAL_LDFLAGS)

$(STAGE1_LOWER_PIR): $(BOOT_PML) $(LOWER_SRC) $(PIRBOOT_ABS)
	@mkdir -p $(BOOT_DIR)
	@echo "[p5-pir] Stage 1: pirboot (pure PML) -> $(STAGE1_LOWER_PIR) ($(TARGET))..."
	$(PIRBOOT_ABS) $(BOOT_PML) $(LOWER_SRC) --target=$(TARGET) -o $@

$(STAGE1_LOWER_OBJ): $(STAGE1_LOWER_PIR) $(PIRC_ABS)
	$(PIRC_ABS) --verify-hir $<
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $< -o $@

$(STAGE1_LOWER_BIN): $(STAGE1_LOWER_OBJ) $(RT_LIB)
	$(CC) $(STAGE1_LOWER_OBJ) $(RT_LIB) -o $@ $(PAL_LDFLAGS)

stage1: $(STAGE1_BIN) $(STAGE1_LOWER_BIN)

# ---- POSIX awk preprocessor for self-compiling Pascal-P5 sources (WRDSIZ64 + SELF_COMPILE) ----
define P5_PREPROCESS
	@mkdir -p $(STAGE2_DIR)
	@awk -v incdir="src" -v srcfile="$(1)" ' \
		function die(msg) { \
			print "p5-pp: " msg > "/dev/stderr"; \
			failed = 1; exit 1; \
		} \
		function skip_ws() { \
			while (ep <= length(es) && substr(es, ep, 1) ~ /[ \t\r]/) ep++; \
		} \
		function match_tok(t,   n) { \
			skip_ws(); n = length(t); \
			if (substr(es, ep, n) == t) { ep += n; return 1; } \
			return 0; \
		} \
		function read_ident(   s, c) { \
			skip_ws(); s = ""; \
			if (ep <= length(es) && substr(es, ep, 1) ~ /[A-Za-z_]/) { \
				while (ep <= length(es)) { \
					c = substr(es, ep, 1); \
					if (c ~ /[A-Za-z0-9_]/) { s = s c; ep++; } else break; \
				} \
			} \
			return s; \
		} \
		function eval_prim(   v, id, num, c) { \
			skip_ws(); \
			if (match_tok("(")) { \
				v = eval_or(); \
				if (!match_tok(")")) die("missing ) in #if: " es); \
				return v; \
			} \
			c = substr(es, ep, 1); \
			if (c ~ /[0-9]/) { \
				num = ""; \
				while (ep <= length(es) && substr(es, ep, 1) ~ /[0-9]/) { \
					num = num substr(es, ep, 1); ep++; \
				} \
				return (num + 0) != 0 ? 1 : 0; \
			} \
			id = read_ident(); \
			if (id == "defined") { \
				if (match_tok("(")) { \
					id = read_ident(); \
					if (id == "" || !match_tok(")")) die("invalid defined() in #if: " es); \
				} else { \
					id = read_ident(); \
					if (id == "") die("missing identifier after defined in #if: " es); \
				} \
				return (id in defs) ? 1 : 0; \
			} \
			if (id != "") return ((id in defs) && (defs[id] + 0) != 0) ? 1 : 0; \
			die("invalid #if expression: " es); \
		} \
		function eval_not() { \
			if (match_tok("!")) return eval_not() ? 0 : 1; \
			return eval_prim(); \
		} \
		function eval_and(   v, r) { \
			v = eval_not(); \
			while (match_tok("&&")) { r = eval_not(); v = (v && r) ? 1 : 0; } \
			return v; \
		} \
		function eval_or(   v, r) { \
			v = eval_and(); \
			while (match_tok("||")) { r = eval_and(); v = (v || r) ? 1 : 0; } \
			return v; \
		} \
		function eval_expr(s,   v) { \
			es = s; ep = 1; v = eval_or(); skip_ws(); \
			if (ep <= length(es)) die("trailing tokens in #if: " es); \
			return v; \
		} \
		function process_file(path, depth,   line, rc, s, dir, arg, sym, val, fn, v) { \
			if (depth > 32) die("include depth exceeded: " path); \
			while ((rc = (getline line < path)) > 0) { \
				s = line; sub(/^[[:space:]]+/, "", s); \
				if (substr(s, 1, 1) != "#") { if (st[sp]) print line; continue; } \
				sub(/^#[[:space:]]*/, "", s); \
				dir = s; sub(/[[:space:]].*$$/, "", dir); \
				arg = s; sub(/^[^[:space:]]+[[:space:]]*/, "", arg); \
				if (arg == s) arg = ""; \
				sub(/[[:space:]]+$$/, "", arg); \
				if (dir == "if") { \
					v = st[sp] ? eval_expr(arg) : 0; \
					sp++; st[sp] = v; taken[sp] = v; seen_else[sp] = 0; \
				} else if (dir == "ifdef") { \
					sym = arg; sub(/[[:space:]].*$$/, "", sym); \
					if (sym == "") die("missing symbol in #ifdef"); \
					v = (st[sp] && (sym in defs)) ? 1 : 0; \
					sp++; st[sp] = v; taken[sp] = v; seen_else[sp] = 0; \
				} else if (dir == "ifndef") { \
					sym = arg; sub(/[[:space:]].*$$/, "", sym); \
					if (sym == "") die("missing symbol in #ifndef"); \
					v = (st[sp] && !(sym in defs)) ? 1 : 0; \
					sp++; st[sp] = v; taken[sp] = v; seen_else[sp] = 0; \
				} else if (dir == "elif") { \
					if (sp <= 1) die("#elif without #if"); \
					if (seen_else[sp]) die("#elif after #else"); \
					if (st[sp - 1] && !taken[sp]) { \
						v = eval_expr(arg); st[sp] = v; if (v) taken[sp] = 1; \
					} else { st[sp] = 0; } \
				} else if (dir == "else") { \
					if (sp <= 1) die("#else without #if"); \
					if (seen_else[sp]) die("duplicate #else"); \
					seen_else[sp] = 1; \
					st[sp] = (st[sp - 1] && !taken[sp]) ? 1 : 0; \
					if (st[sp]) taken[sp] = 1; \
				} else if (dir == "endif") { \
					if (sp <= 1) die("#endif without #if"); \
					sp--; \
				} else if (dir == "define") { \
					if (st[sp]) { \
						sym = arg; sub(/[[:space:]].*$$/, "", sym); \
						val = arg; sub(/^[^[:space:]]+[[:space:]]*/, "", val); \
						if (val == arg || val == "") val = 1; \
						defs[sym] = val; \
					} \
				} else if (dir == "undef") { \
					if (st[sp]) { \
						sym = arg; sub(/[[:space:]].*$$/, "", sym); \
						delete defs[sym]; \
					} \
				} else if (dir == "include") { \
					if (st[sp]) { \
						fn = arg; sub(/[[:space:]].*$$/, "", fn); gsub(/"/, "", fn); \
						if (fn == "") die("missing filename in #include"); \
						process_file(incdir "/" fn, depth + 1); \
					} \
				} else { \
					if (st[sp]) die("unknown directive: #" dir); \
				} \
			} \
			if (rc < 0) die("cannot read file: " path); \
			close(path); \
		} \
		BEGIN { \
			defs["WRDSIZ64"] = 1; defs["SELF_COMPILE"] = 1; \
			sp = 1; st[1] = 1; failed = 0; \
			process_file(srcfile, 0); \
			exit 0; \
		} \
		END { \
			if (failed) exit 1; \
			if (sp != 1) { print "p5-pp: unterminated #if" > "/dev/stderr"; exit 1; } \
		} \
	' > $(2)
endef

$(PCOM_PP): $(PCOM_SRC) $(MPB_INC) Makefile
	$(call P5_PREPROCESS,$(PCOM_SRC),$@)

$(LOWER_PP): $(LOWER_SRC) Makefile
	$(call P5_PREPROCESS,$(LOWER_SRC),$@)

# ---- Stage 2: Self-hosted Pascal-P5 compiler (bin/pcom) + lowerer (bin/p5_to_pir) ----
$(PCOM_BIN): $(STAGE1_BIN) $(STAGE1_LOWER_BIN) $(DRIVER_BIN) $(PCOM_PP) $(RT_LIB) $(PIRC_ABS)
	@mkdir -p bin $(STAGE2_DIR)
	@echo "[p5-pir] Stage 2: pcom_s1 + p5_to_pir_s1 -> $(PCOM_BIN) ($(TARGET))..."
	./$(DRIVER_BIN) --pirc=$(PIRC_ABS) --pcom=$(STAGE1_BIN) --p5-to-pir=$(STAGE1_LOWER_BIN) --target=$(TARGET) \
		--emit-pcode $(STAGE2_DIR)/pcom.p5 -o $(STAGE2_DIR)/pcom.pir $(PCOM_PP)
	$(PIRC_ABS) --verify-hir $(STAGE2_DIR)/pcom.pir
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $(STAGE2_DIR)/pcom.pir -o $(STAGE2_DIR)/pcom.o
	$(CC) $(STAGE2_DIR)/pcom.o $(RT_LIB) -o $@.tmp $(PAL_LDFLAGS)
	@mv -f $@.tmp $@

$(LOWER_BIN): $(STAGE1_BIN) $(STAGE1_LOWER_BIN) $(DRIVER_BIN) $(LOWER_PP) $(RT_LIB) $(PIRC_ABS)
	@mkdir -p bin $(STAGE2_DIR)
	@echo "[p5-pir] Stage 2: pcom_s1 + p5_to_pir_s1 -> $(LOWER_BIN) ($(TARGET))..."
	./$(DRIVER_BIN) --pirc=$(PIRC_ABS) --pcom=$(STAGE1_BIN) --p5-to-pir=$(STAGE1_LOWER_BIN) --target=$(TARGET) \
		--emit-pcode $(STAGE2_DIR)/p5_to_pir.p5 -o $(STAGE2_DIR)/p5_to_pir.pir $(LOWER_PP)
	$(PIRC_ABS) --verify-hir $(STAGE2_DIR)/p5_to_pir.pir
	$(PIRC_ABS) --target=$(TARGET) -O2 -c $(STAGE2_DIR)/p5_to_pir.pir -o $(STAGE2_DIR)/p5_to_pir.o
	$(CC) $(STAGE2_DIR)/p5_to_pir.o $(RT_LIB) -o $@.tmp $(PAL_LDFLAGS)
	@mv -f $@.tmp $@

# ---- Fixpoint verification: Stage 2 == Stage 3 for BOTH pcom.pas and p5_to_pir.pas (0-byte diff) ----
fixpoint: $(DRIVER_BIN) $(PCOM_BIN) $(LOWER_BIN) $(PCOM_PP) $(LOWER_PP)
	@rm -rf $(STAGE3_DIR)
	@mkdir -p $(STAGE3_DIR)
	@echo "[p5-pir] Fixpoint: compiling pcom.pas + p5_to_pir.pas with self-hosted Stage 2..."
	./$(DRIVER_BIN) --pirc=$(PIRC_ABS) --target=$(TARGET) \
		--emit-pcode $(STAGE3_DIR)/pcom.p5 -o $(STAGE3_DIR)/pcom.pir $(PCOM_PP)
	./$(DRIVER_BIN) --pirc=$(PIRC_ABS) --target=$(TARGET) \
		--emit-pcode $(STAGE3_DIR)/p5_to_pir.p5 -o $(STAGE3_DIR)/p5_to_pir.pir $(LOWER_PP)
	@diff -u $(STAGE2_DIR)/pcom.p5 $(STAGE3_DIR)/pcom.p5
	@diff -u $(STAGE2_DIR)/pcom.pir $(STAGE3_DIR)/pcom.pir
	@diff -u $(STAGE2_DIR)/p5_to_pir.p5 $(STAGE3_DIR)/p5_to_pir.p5
	@diff -u $(STAGE2_DIR)/p5_to_pir.pir $(STAGE3_DIR)/p5_to_pir.pir
	@echo "[p5-pir] FIXPOINT OK: Stage 2 == Stage 3 (pcom: $$(wc -c < $(STAGE3_DIR)/pcom.pir | tr -d ' ') bytes PIR, p5_to_pir: $$(wc -c < $(STAGE3_DIR)/p5_to_pir.pir | tr -d ' ') bytes PIR)"

clean:
	rm -rf bin $(BOOT_DIR) $(DRIVER_DIR) $(STAGE2_DIR) $(STAGE3_DIR) build/runtime build/test_out build/p5_to_pir

distclean: clean
	rm -rf build
