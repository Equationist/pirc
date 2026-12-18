#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Differential & regression test suite for frontends/fbc-pir (FreeBASIC fbc 1.10.1 -> PIR v1.0.0 HIR).
# Verifies:
#   1. Core language tests (01..09, 13, 16, 18, 19, 21): upstream fbc differential + verify-hir + -O0/-O2/-O3
#   2. Golden native tests (10 C FFI/va_list, 11 -ex/GOSUB, 17 module ctors/dtors + priorities, 20 -exx ERFN)
#   3. Multi-module native & --interp compilation (12_multi_main.bas + 12_multi_lib.bas)
#   4. Pure-PIR LIR interpreter tests (13, 16, 18, 19 on 64-bit & 32-bit, multi-module -g --interp)
#   5. Debug .file/.loc emission & verification (-g --emit-pir)
#   6. NAKED escaped .asm + big-endian WSTRING (.i32) + s390x/ppc64 i32 signext/zeroext + ELF ctor/dtor priority sections
#   7. Cross-target PIR -> assembly lowering (riscv64, x86_64, i386, s390x, ppc64)
#   8. Separate compilation with `-c -m <mod>`
#   9. Native x86_64-apple-darwin execution via Rosetta 2 (if available)
#  10. Negative tests (inline asm rejection, missing CLI option argument rejection)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
# shellcheck source=../lib/frontend_test_lib.sh
. "$ROOT/tests/lib/frontend_test_lib.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
FBC_PIR="${FBC_PIR:-$ROOT/frontends/fbc-pir/bin/fbc-pir}"
FBC_STAGE0="${FBC_STAGE0:-$ROOT/frontends/fbc-pir/build/fbc_stage0}"
FBC_ROOT="${FBC_ROOT:-$ROOT/frontends/fbc-pir/build/upstream/fbc}"
CC="${CC:-cc}"
TMP_DIR="$ROOT/frontends/fbc-pir/build/test_out"
mkdir -p "$TMP_DIR"

case "$PIR_HOST_OS" in
    Darwin)  FB_HOST_OS="darwin" ;;
    FreeBSD) FB_HOST_OS="freebsd" ;;
    OpenBSD) FB_HOST_OS="openbsd" ;;
    NetBSD)  FB_HOST_OS="netbsd" ;;
    *)       FB_HOST_OS="linux" ;;
esac
FB_HOST_TARGET="${FB_HOST_OS}-${PIR_HOST_ARCH_NORM}"
FB_LIBDIR="$FBC_ROOT/lib/freebasic/$FB_HOST_TARGET"

if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc not found at $PIRC" >&2
    exit 1
fi
if [ ! -x "$FBC_PIR" ]; then
    echo "FAIL: fbc-pir not found at $FBC_PIR" >&2
    exit 1
fi
if [ ! -x "$FBC_STAGE0" ]; then
    echo "FAIL: upstream fbc_stage0 not found at $FBC_STAGE0" >&2
    exit 1
fi

PASS=0
FAIL=0

# Compile reference binary via upstream fbc_stage0 -gen gcc + cc + libfb.a
compile_upstream_ref() {
    local out_bin="$1"
    local extra_flags="$2"
    shift 2
    local main_mod
    main_mod="$(basename "$1" .bas)"
    local c_objs=()
    local idx=0
    for src in "$@"; do
        local cfile="$TMP_DIR/ref_${main_mod}_${idx}.c"
        local ofile="$TMP_DIR/ref_${main_mod}_${idx}.o"
        local mflag=""
        if [ "$idx" -eq 0 ]; then
            mflag="-m $main_mod"
        fi
        # shellcheck disable=SC2086
        if ! pir_fe_run_quiet "$TMP_DIR/ref_${main_mod}.err" "$FBC_STAGE0" -target "$FB_HOST_TARGET" -gen gcc -r $mflag $extra_flags -i "$FBC_ROOT/inc" "$src" -o "$cfile"; then
            return 1
        fi
        if ! "$CC" -c -O2 -w -fno-strict-aliasing -fwrapv -fno-ident "$cfile" -o "$ofile" 2>>"$TMP_DIR/ref_${main_mod}.err"; then
            return 1
        fi
        c_objs+=("$ofile")
        idx=$((idx + 1))
    done
    "$CC" -o "$out_bin" "$FB_LIBDIR/fbrt0.o" "${c_objs[@]}" "$FB_LIBDIR/libfb.a" -lncurses -lm -lpthread 2>>"$TMP_DIR/ref_${main_mod}.err"
}

# Shared verification & -O0/-O2/-O3 execution helper (used by both run_one and run_golden)
run_pir_verify_and_exec() {
    local name="$1"
    local src="$2"
    local extra_flags="$3"
    local expected_file="$4"
    local label_suffix="$5"
    local pir="$TMP_DIR/${name}.pir"

    # 1. Emit PIR & verify HIR
    # shellcheck disable=SC2086
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_emit.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" $extra_flags --emit-pir "$src" -o "$pir"; then
        echo "  FAIL [$name]: fbc-pir --emit-pir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_emit.err"
        FAIL=$((FAIL + 1))
        return 1
    fi
    if ! pir_fe_run_quiet "$TMP_DIR/${name}_verify.err" "$PIRC" --verify-hir "$pir"; then
        echo "  FAIL [$name]: pirc --verify-hir failed (rc=$PIR_FE_RC):"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return 1
    fi

    # 2. Native -O0, -O2, -O3 builds & byte-for-byte stdout comparison
    for opt in O0 O2 O3; do
        local bin="$TMP_DIR/${name}_${opt}"
        local out="$TMP_DIR/${name}_${opt}.out"
        local err="$TMP_DIR/${name}_${opt}.err"
        # shellcheck disable=SC2086
        if ! pir_fe_run_quiet "$err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" "-$opt" $extra_flags "$src" -o "$bin"; then
            echo "  FAIL [$name]: native -$opt build failed (rc=$PIR_FE_RC):"
            cat "$err"
            FAIL=$((FAIL + 1))
            return 1
        fi
        if ! pir_fe_run "$out" "$err" "$bin"; then
            echo "  FAIL [$name]: native -$opt execution returned non-zero (rc=$PIR_FE_RC)"
            cat "$err"
            FAIL=$((FAIL + 1))
            return 1
        fi
        if ! pir_fe_diff_output "[$name] -$opt" "$expected_file" "$out"; then
            FAIL=$((FAIL + 1))
            return 1
        fi
    done

    echo "  PASS [$name] (verify-hir + -O0/-O2/-O3 == $label_suffix)"
    PASS=$((PASS + 1))
    return 0
}

run_one() {
    local src="$1"
    local extra_flags="${2:-}"
    local name
    name="$(basename "$src" .bas)"
    local ref_bin="$TMP_DIR/${name}_ref"
    local ref_out="$TMP_DIR/${name}_ref.out"
    local ref_err="$TMP_DIR/${name}_ref_run.err"

    if ! compile_upstream_ref "$ref_bin" "$extra_flags" "$src"; then
        echo "  FAIL [$name]: upstream fbc reference compile failed:"
        cat "$TMP_DIR/ref_${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! pir_fe_run "$ref_out" "$ref_err" "$ref_bin"; then
        echo "  FAIL [$name]: upstream fbc reference run failed (rc=$PIR_FE_RC)"
        cat "$ref_err"
        FAIL=$((FAIL + 1))
        return
    fi

    run_pir_verify_and_exec "$name" "$src" "$extra_flags" "$ref_out" "upstream fbc" || true
}

run_golden() {
    local src="$1"
    local extra_flags="$2"
    local expected="$3"
    local name
    name="$(basename "$src" .bas)"
    local exp_file="$TMP_DIR/${name}_expected.out"
    printf '%s\n' "$expected" > "$exp_file"

    run_pir_verify_and_exec "$name" "$src" "$extra_flags" "$exp_file" "expected" || true
}

echo "[fbc-pir] Running FreeBASIC (fbc 1.10.1) -> PIR differential & regression test suite..."

# Core & regression differential tests: byte-for-byte vs upstream fbc
for src in \
    "$ROOT/tests/fbc/01_arith_and_bits.bas" \
    "$ROOT/tests/fbc/02_floats_and_math.bas" \
    "$ROOT/tests/fbc/03_control_flow.bas" \
    "$ROOT/tests/fbc/04_procs_and_byref.bas" \
    "$ROOT/tests/fbc/05_strings_and_wstrings.bas" \
    "$ROOT/tests/fbc/06_arrays_static_and_dyn.bas" \
    "$ROOT/tests/fbc/07_udts_unions_bitfields.bas" \
    "$ROOT/tests/fbc/08_classes_oop_virtual.bas" \
    "$ROOT/tests/fbc/09_globals_ctors_data.bas" \
    "$ROOT/tests/fbc/13_interp_suite.bas" \
    "$ROOT/tests/fbc/16_small_byref_nontrivial_udt.bas" \
    "$ROOT/tests/fbc/19_interp_fixstr_cint.bas" \
    "$ROOT/tests/fbc/21_cmdline_lang_qb.bas"; do
    run_one "$src"
done

# Test 10: Pointers, C FFI (snprintf, qsort callback), CVA_* varargs
run_golden "$ROOT/tests/fbc/10_pointers_and_c_ffi.bas" "" \
"ptr_diff= 12
peek=11 22
sorted: 10 20 30 40 50
snprintf=n=42 f=3.25 s=ok
cva= 5005"

# Test 11: Runtime ON ERROR GOTO / RESUME NEXT (-ex) & GOSUB/RETURN
run_golden "$ROOT/tests/fbc/11_error_and_gosub.bas" "-ex" \
"err= 17 after= 1
gosub= 20
ok"

# Test 17: Module CONSTRUCTOR/DESTRUCTOR priorities & Darwin Mach-O destructor execution
run_golden "$ROOT/tests/fbc/17_module_dtor_priorities.bas" "" \
"ctor:101
ctor:200
ctor:default
main
dtor:default
dtor:200
dtor:101"

# Test 17 (ELF): verify .init_array.<prio> and .fini_array.<prio> sections + ELF codegen
if pir_fe_run_quiet "$TMP_DIR/17_elf.err" "$FBC_PIR" --pirc="$PIRC" --target=x86_64-unknown-linux-gnu --emit-pir "$ROOT/tests/fbc/17_module_dtor_priorities.bas" -o "$TMP_DIR/17_elf.pir" \
   && pir_fe_check_cross_asm "$PIRC" "x86_64-unknown-linux-gnu" "$TMP_DIR/17_elf.pir" "$TMP_DIR/17_elf.s" "17_elf" \
   && grep -q 'section "\.init_array\.00101"' "$TMP_DIR/17_elf.pir" \
   && grep -q 'section "\.init_array\.00200"' "$TMP_DIR/17_elf.pir" \
   && grep -q 'section "\.init_array"' "$TMP_DIR/17_elf.pir" \
   && grep -q 'section "\.fini_array\.00101"' "$TMP_DIR/17_elf.pir" \
   && grep -q 'section "\.fini_array\.00200"' "$TMP_DIR/17_elf.pir" \
   && grep -q 'section "\.fini_array"' "$TMP_DIR/17_elf.pir"; then
    echo "  PASS [17_elf_ctor_dtor_prio] (.init_array/.fini_array priority sections + x86_64 ELF -O2 -S)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [17_elf_ctor_dtor_prio]"
    cat "$TMP_DIR/17_elf.err" "$TMP_DIR/17_elf.pir" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 18: Overlapping UDT self-assign (memmove), duplicate ALIAS differing signatures, numeric vs bitcast split
# (Uses run_golden because upstream fbc -gen gcc fails in C on conflicting prototypes for the same ALIAS symbol.)
run_golden "$ROOT/tests/fbc/18_udt_self_assign_and_alias.bas" "" \
"self: 11 22 33 44
alias: 3161
memcmp: 00
num: 102.5 8.5
bits: 1069547520"

# Test 18 (PIR check): confirm duplicate ALIAS with differing signature emits `call @... : @__fb_sig_`
if grep -q 'call @fb_test_poly_sym : @__fb_sig_' "$TMP_DIR/18_udt_self_assign_and_alias.pir" \
   && grep -q 'call @memcmp : @__fb_sig_' "$TMP_DIR/18_udt_self_assign_and_alias.pir"; then
    echo "  PASS [18_alias_call_sig_override] (duplicate ALIAS emits direct call : @Sig)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [18_alias_call_sig_override]: expected call @sym : @__fb_sig_ in PIR"
    FAIL=$((FAIL + 1))
fi

# Test 20: -exx enables FB_COMPOPT_ERRLOCATION (ERFN() and ERL() report procedure name & line)
run_golden "$ROOT/tests/fbc/20_exx_errlocation.bas" "-exx" \
"err= 17 erl= 6 fn=TRIGGER_ERR_HERE
done"

# Test 15: DATA / READ / RESTORE (verify HIR + Linux x86_64 ELF codegen)
if pir_fe_run_quiet "$TMP_DIR/15_data.err" "$FBC_PIR" --pirc="$PIRC" --target=x86_64-unknown-linux-gnu --emit-pir "$ROOT/tests/fbc/15_data_read_restore.bas" -o "$TMP_DIR/15_data.pir" \
   && pir_fe_check_cross_asm "$PIRC" "x86_64-unknown-linux-gnu" "$TMP_DIR/15_data.pir" "$TMP_DIR/15_data.s" "15_data_read_restore"; then
    echo "  PASS [15_data_read_restore] (verify-hir + x86_64 ELF -O2 -S)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [15_data_read_restore]"
    cat "$TMP_DIR/15_data.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 12: Multi-module native compilation
if compile_upstream_ref "$TMP_DIR/12_multi_ref" "" "$ROOT/tests/fbc/12_multi_main.bas" "$ROOT/tests/fbc/12_multi_lib.bas" \
   && pir_fe_run "$TMP_DIR/12_multi_ref.out" "$TMP_DIR/12_multi_ref_run.err" "$TMP_DIR/12_multi_ref" \
   && pir_fe_run_quiet "$TMP_DIR/12_multi.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$ROOT/tests/fbc/12_multi_main.bas" "$ROOT/tests/fbc/12_multi_lib.bas" -o "$TMP_DIR/12_multi_pir" \
   && pir_fe_run "$TMP_DIR/12_multi_pir.out" "$TMP_DIR/12_multi_pir_run.err" "$TMP_DIR/12_multi_pir" \
   && pir_fe_diff_output "[12_multi_module]" "$TMP_DIR/12_multi_ref.out" "$TMP_DIR/12_multi_pir.out"; then
    echo "  PASS [12_multi_module] (multi-file native -O2 == upstream fbc)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [12_multi_module]"
    cat "$TMP_DIR/12_multi.err" "$TMP_DIR/12_multi_pir_run.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 12 (interp): Multi-module --interp with -g (verifies unique module prefixes, .file ids, extern dedup)
if pir_fe_run "$TMP_DIR/12_interp_o0.out" "$TMP_DIR/12_interp.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" -g --interp -O0 "$ROOT/tests/fbc/12_multi_main.bas" "$ROOT/tests/fbc/12_multi_lib.bas" \
   && pir_fe_run "$TMP_DIR/12_interp_o2.out" "$TMP_DIR/12_interp_o2.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" -g --interp -O2 "$ROOT/tests/fbc/12_multi_main.bas" "$ROOT/tests/fbc/12_multi_lib.bas" \
   && pir_fe_diff_output "[12_multi_interp] -O0 vs -O2" "$TMP_DIR/12_interp_o0.out" "$TMP_DIR/12_interp_o2.out" \
   && pir_fe_diff_output "[12_multi_interp] vs native" "$TMP_DIR/12_multi_ref.out" "$TMP_DIR/12_interp_o0.out"; then
    echo "  PASS [12_multi_interp] (multi-module -g --interp -O0/-O2 == upstream fbc)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [12_multi_interp]"
    cat "$TMP_DIR/12_interp.err" "$TMP_DIR/12_interp_o2.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 13 (interp): Pure-PIR LIR interpreter (-O0 and -O2)
if pir_fe_run "$TMP_DIR/13_interp_o0.out" "$TMP_DIR/13_interp.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" --interp -O0 "$ROOT/tests/fbc/13_interp_suite.bas" \
   && pir_fe_run "$TMP_DIR/13_interp_o2.out" "$TMP_DIR/13_interp_o2.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" --interp -O2 "$ROOT/tests/fbc/13_interp_suite.bas" \
   && pir_fe_diff_output "[13_interp_suite] -O0 vs -O2" "$TMP_DIR/13_interp_o0.out" "$TMP_DIR/13_interp_o2.out" \
   && grep -q "interp_ok 14 55" "$TMP_DIR/13_interp_o0.out" \
   && grep -q "sw= 164" "$TMP_DIR/13_interp_o0.out"; then
    echo "  PASS [13_interp_suite] (pirc --interp -O0 == -O2)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [13_interp_suite] (--interp)"
    cat "$TMP_DIR/13_interp.err" "$TMP_DIR/13_interp_o2.err" "$TMP_DIR/13_interp_o0.out" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 16 & 18 (interp): Verify zero stack-OOB and zero overlapping-memcpy UB under sanitizer --interp
for pair in \
    "16_small_byref_nontrivial_udt:$TMP_DIR/16_small_byref_nontrivial_udt_ref.out" \
    "18_udt_self_assign_and_alias:$TMP_DIR/18_udt_self_assign_and_alias_expected.out"; do
    itest="${pair%%:*}"
    iexp="${pair#*:}"
    if pir_fe_run "$TMP_DIR/${itest}_interp_o0.out" "$TMP_DIR/${itest}_interp.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" --interp -O0 "$ROOT/tests/fbc/${itest}.bas" \
       && pir_fe_run "$TMP_DIR/${itest}_interp_o2.out" "$TMP_DIR/${itest}_interp_o2.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" --interp -O2 "$ROOT/tests/fbc/${itest}.bas" \
       && pir_fe_diff_output "[${itest}:interp] -O0 vs -O2" "$TMP_DIR/${itest}_interp_o0.out" "$TMP_DIR/${itest}_interp_o2.out" \
       && pir_fe_diff_output "[${itest}:interp] vs expected" "$iexp" "$TMP_DIR/${itest}_interp_o0.out"; then
        echo "  PASS [${itest}:interp] (pirc --interp sanitizer -O0/-O2 == expected)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [${itest}:interp]"
        cat "$TMP_DIR/${itest}_interp.err" "$TMP_DIR/${itest}_interp_o2.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi
done

# Test 19 (interp 64-bit & 32-bit): fixed-length STRING*N, ZSTRING*N, CINT nearbyint, libc extern dedup
for itarget in "$TARGET" i386-unknown-linux-gnu; do
    if pir_fe_run "$TMP_DIR/19_interp_${itarget}_o0.out" "$TMP_DIR/19_interp_${itarget}.err" "$FBC_PIR" --pirc="$PIRC" --target="$itarget" --interp -O0 "$ROOT/tests/fbc/19_interp_fixstr_cint.bas" \
       && pir_fe_run "$TMP_DIR/19_interp_${itarget}_o2.out" "$TMP_DIR/19_interp_${itarget}_o2.err" "$FBC_PIR" --pirc="$PIRC" --target="$itarget" --interp -O2 "$ROOT/tests/fbc/19_interp_fixstr_cint.bas" \
       && pir_fe_diff_output "[19_interp:$itarget] -O0 vs -O2" "$TMP_DIR/19_interp_${itarget}_o0.out" "$TMP_DIR/19_interp_${itarget}_o2.out" \
       && pir_fe_diff_output "[19_interp:$itarget] vs native" "$TMP_DIR/19_interp_fixstr_cint_ref.out" "$TMP_DIR/19_interp_${itarget}_o0.out"; then
        echo "  PASS [19_interp:$itarget] (STRING*N + nearbyint + libc dedup -O0/-O2 == upstream)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [19_interp:$itarget]"
        cat "$TMP_DIR/19_interp_${itarget}.err" "$TMP_DIR/19_interp_${itarget}_o2.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi
done

# Test 22: NAKED procedure escaped .asm string + underscore prefix
if pir_fe_run_quiet "$TMP_DIR/22_naked.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$ROOT/tests/fbc/22_naked_escaped_asm.bas" -o "$TMP_DIR/22_naked.pir" \
   && pir_fe_run_quiet "$TMP_DIR/22_naked_v.err" "$PIRC" --verify-hir "$TMP_DIR/22_naked.pir" \
   && grep -q '\.asm ".*\\"quoted\\\\ttext\\"' "$TMP_DIR/22_naked.pir" \
   && ( [ "$FB_HOST_OS" != "darwin" ] || grep -q '_G_NAKED_SYM' "$TMP_DIR/22_naked.pir" ); then
    echo "  PASS [22_naked_escaped_asm] (escaped .asm + underscore prefix verified by pirc)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [22_naked_escaped_asm]"
    cat "$TMP_DIR/22_naked.err" "$TMP_DIR/22_naked_v.err" "$TMP_DIR/22_naked.pir" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 23: Big-endian WSTRING (.i32) + i32 signext/zeroext ABI on s390x & ppc64
for betarget in s390x-unknown-linux-gnu ppc64-unknown-linux-gnu; do
    if pir_fe_run_quiet "$TMP_DIR/23_${betarget}.err" "$FBC_PIR" --pirc="$PIRC" --target="$betarget" --emit-pir "$ROOT/tests/fbc/23_be_wstr_and_i32_abi.bas" -o "$TMP_DIR/23_${betarget}.pir" \
       && pir_fe_check_cross_asm "$PIRC" "$betarget" "$TMP_DIR/23_${betarget}.pir" "$TMP_DIR/23_${betarget}.s" "23_${betarget}" \
       && grep -q '\.i32 65, 66, 67, 0' "$TMP_DIR/23_${betarget}.pir" \
       && grep -q 'i32 signext,.*i32 zeroext.*) : i32, cc "c", signext' "$TMP_DIR/23_${betarget}.pir" \
       && grep -q 'i32 zeroext) : i32, cc "c", zeroext' "$TMP_DIR/23_${betarget}.pir" \
       && grep -q 'call @c_varfn (%t[0-9]*, %t[0-9]*: i32, %t[0-9]*: i32)' "$TMP_DIR/23_${betarget}.pir"; then
        echo "  PASS [23_be_wstr_i32_abi:$betarget] (.i32 WSTRING + i32 signext/zeroext + -O2 -S)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [23_be_wstr_i32_abi:$betarget]"
        cat "$TMP_DIR/23_${betarget}.err" "$TMP_DIR/23_${betarget}.pir" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi
done

# Test `-c -m <mod>` sets is_main=TRUE and links cleanly with a second -c object
if pir_fe_run_quiet "$TMP_DIR/cm_main.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" -O2 -c -m 12_multi_main "$ROOT/tests/fbc/12_multi_main.bas" -o "$TMP_DIR/cm_main.o" \
   && pir_fe_run_quiet "$TMP_DIR/cm_lib.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" -O2 -c "$ROOT/tests/fbc/12_multi_lib.bas" -o "$TMP_DIR/cm_lib.o" \
   && "$CC" -o "$TMP_DIR/cm_exe" "$FB_LIBDIR/fbrt0.o" "$TMP_DIR/cm_main.o" "$TMP_DIR/cm_lib.o" "$FB_LIBDIR/libfb.a" -lncurses -lm -lpthread 2>"$TMP_DIR/cm_link.err" \
   && pir_fe_run "$TMP_DIR/cm_exe.out" "$TMP_DIR/cm_run.err" "$TMP_DIR/cm_exe" \
   && pir_fe_diff_output "[separate_c_m_flag]" "$TMP_DIR/12_multi_ref.out" "$TMP_DIR/cm_exe.out"; then
    echo "  PASS [separate_c_m_flag] (-c -m <mod> emits @main & links cleanly)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [separate_c_m_flag]"
    cat "$TMP_DIR/cm_main.err" "$TMP_DIR/cm_lib.err" "$TMP_DIR/cm_link.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Test 14 (negative): inline asm must be cleanly rejected
if pir_fe_run_quiet "$TMP_DIR/14_neg.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$ROOT/tests/fbc/14_neg_inline_asm.bas" -o "$TMP_DIR/14_neg.pir"; then
    echo "  FAIL [14_neg_inline_asm]: expected failure on inline asm"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [14_neg_inline_asm] (inline asm rejected cleanly, rc=$PIR_FE_RC)"
    PASS=$((PASS + 1))
fi

# Negative CLI validation: missing option argument must fail cleanly
if pir_fe_run_quiet "$TMP_DIR/cli_neg.err" "$FBC_PIR" -o; then
    echo "  FAIL [cli_missing_arg]: expected error for missing -o argument"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [cli_missing_arg] (missing -o argument rejected cleanly, rc=$PIR_FE_RC)"
    PASS=$((PASS + 1))
fi

# Debug line info check (-g --emit-pir)
if pir_fe_run_quiet "$TMP_DIR/dbg.err" "$FBC_PIR" --pirc="$PIRC" --target="$TARGET" -g --emit-pir "$ROOT/tests/fbc/01_arith_and_bits.bas" -o "$TMP_DIR/dbg.pir" \
   && pir_fe_check_debug_pir "$PIRC" "$TMP_DIR/dbg.pir" "debug_loc"; then
    echo "  PASS [debug_loc] (-g emits valid .file/.loc verified by pirc)"
    PASS=$((PASS + 1))
else
    echo "  FAIL [debug_loc]"
    cat "$TMP_DIR/dbg.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Cross-target PIR -> assembly lowering checks (64-bit RV64, 64-bit x86_64 Linux, 32-bit i386 Linux)
for xtarget in riscv64-unknown-linux-gnu x86_64-unknown-linux-gnu i386-unknown-linux-gnu; do
    if pir_fe_run_quiet "$TMP_DIR/x_${xtarget}.err" "$FBC_PIR" --pirc="$PIRC" --target="$xtarget" --emit-pir "$ROOT/tests/fbc/07_udts_unions_bitfields.bas" -o "$TMP_DIR/x_${xtarget}.pir" \
       && pir_fe_check_cross_asm "$PIRC" "$xtarget" "$TMP_DIR/x_${xtarget}.pir" "$TMP_DIR/x_${xtarget}.s" "cross:$xtarget"; then
        echo "  PASS [cross:$xtarget] (verify-hir + -O2 -S lowering & codegen)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [cross:$xtarget]"
        cat "$TMP_DIR/x_${xtarget}.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi
done

# Optional Rosetta 2 x86_64-apple-darwin execution test on Apple Silicon
if pir_has_rosetta && [ -f "$FBC_ROOT/lib/freebasic/darwin-x86_64/libfb.a" ]; then
    if pir_fe_run_quiet "$TMP_DIR/07_x64.err" "$FBC_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$ROOT/tests/fbc/07_udts_unions_bitfields.bas" -o "$TMP_DIR/07_x64" \
       && pir_fe_run "$TMP_DIR/07_x64.out" "$TMP_DIR/07_x64_run.err" arch -x86_64 "$TMP_DIR/07_x64" \
       && pir_fe_diff_output "[rosetta:x86_64-apple-darwin]" "$TMP_DIR/07_udts_unions_bitfields_ref.out" "$TMP_DIR/07_x64.out"; then
        echo "  PASS [rosetta:x86_64-apple-darwin] (07_udts_unions_bitfields -O2 == upstream)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [rosetta:x86_64-apple-darwin]"
        cat "$TMP_DIR/07_x64.err" "$TMP_DIR/07_x64_run.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi
fi

pir_fe_summary "fbc-pir" "$PASS" "$FAIL"
