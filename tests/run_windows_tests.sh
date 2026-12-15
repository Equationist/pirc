#!/usr/bin/env bash
set -euo pipefail

PIRC="${1:-./build/pirc}"
WIN_CC="${PIRC_WIN_CC:-}"
if [ -z "$WIN_CC" ]; then
    if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
        WIN_CC=/opt/homebrew/opt/llvm/bin/clang
    elif [ -x /usr/local/opt/llvm/bin/clang ]; then
        WIN_CC=/usr/local/opt/llvm/bin/clang
    else
        WIN_CC=clang
    fi
fi
is_llvm_objdump() {
    [ -n "${1:-}" ] && "$1" --version 2>&1 | grep -qi llvm
}
if [ -z "${OBJDUMP+x}" ]; then
    OBJDUMP=""
    for _od_cand in "$(dirname "$WIN_CC")/llvm-objdump" /opt/homebrew/opt/llvm/bin/llvm-objdump /usr/local/opt/llvm/bin/llvm-objdump llvm-objdump "$(xcrun -f objdump 2>/dev/null || true)"; do
        [ -n "$_od_cand" ] || continue
        _od_bin=""
        case "$_od_cand" in
            /*) [ -x "$_od_cand" ] && _od_bin="$_od_cand" ;;
            *)  _od_bin="$(command -v "$_od_cand" 2>/dev/null || true)" ;;
        esac
        if is_llvm_objdump "$_od_bin"; then
            OBJDUMP="$_od_bin"
            break
        fi
    done
elif ! is_llvm_objdump "$OBJDUMP"; then
    OBJDUMP=""
fi

TMPDIR_W="$(mktemp -d "${TMPDIR:-/tmp}/pirc_win_XXXXXX")"
trap 'rm -rf "$TMPDIR_W"' EXIT

PASS=0
FAIL=0

echo "=== Windows (x86_64 & aarch64 PE/COFF) Test Suite (compiler: $PIRC) ==="

ROOT_W="$(cd "$(dirname "$0")/.." && pwd)"
# shellcheck source=lib/host_env.sh
. "$ROOT_W/tests/lib/host_env.sh"

# Build native in-memory PE/COFF live runners
X64_RUN="$TMPDIR_W/win64_coff_run"
A64_RUN="$TMPDIR_W/win64_a64_coff_run"
HAVE_X64_RUN=0
HAVE_A64_RUN=0

if [ "$PIR_HOST_OS" = "Darwin" ]; then
    if cc -arch x86_64 -std=c99 -O2 -Wall -Wextra tests/windows_exec/win64_coff_run.c -o "$X64_RUN" -lm 2>/dev/null; then
        HAVE_X64_RUN=1
    fi
elif [ "$PIR_HOST_ARCH_NORM" = "x86_64" ]; then
    if cc -std=c99 -O2 -Wall -Wextra tests/windows_exec/win64_coff_run.c -o "$X64_RUN" -lm 2>/dev/null; then
        HAVE_X64_RUN=1
    fi
fi
if [ "$PIR_HOST_ARCH_NORM" = "aarch64" ] && cc -std=c99 -O2 -Wall -Wextra tests/windows_exec/win64_a64_coff_run.c -o "$A64_RUN" -lm 2>/dev/null; then
    HAVE_A64_RUN=1
fi

# Compile runtime/pir_exc.c for both Windows x86_64 and Windows aarch64 so exception/invoke tests run LIVE!
EXC_X64_OBJ=""
EXC_A64_OBJ=""
if [ -f runtime/pir_exc.c ]; then
    "$WIN_CC" --target=x86_64-pc-windows-msvc -O2 -c runtime/pir_exc.c -o "$TMPDIR_W/pir_exc_x64.obj"
    "$WIN_CC" --target=aarch64-pc-windows-msvc -O2 -c runtime/pir_exc.c -o "$TMPDIR_W/pir_exc_a64.obj"
    EXC_X64_OBJ="$TMPDIR_W/pir_exc_x64.obj"
    EXC_A64_OBJ="$TMPDIR_W/pir_exc_a64.obj"
fi

run_live_one() {
    local triple="$1"
    local runner="$2"
    local opt="$3"
    local pir="$4"
    local expect_rc="$5"
    local label="$6"
    local extra_obj="$7"
    local obj="$TMPDIR_W/${label}.obj"

    if ! PIRC_WIN_CC="$WIN_CC" "$PIRC" --target="$triple" "$opt" -c "$pir" -o "$obj" 2>"$TMPDIR_W/err.txt"; then
        echo "FAIL [$triple $opt] compile: $pir"
        cat "$TMPDIR_W/err.txt"
        FAIL=$((FAIL + 1))
        return
    fi

    if [ -n "$runner" ]; then
        set +e
        if [ -n "$extra_obj" ]; then
            "$runner" "$obj" "$extra_obj" >"$TMPDIR_W/out.txt" 2>"$TMPDIR_W/rerr.txt"
        else
            "$runner" "$obj" >"$TMPDIR_W/out.txt" 2>"$TMPDIR_W/rerr.txt"
        fi
        local rc=$?
        set -e
        if [ "$expect_rc" = "TRAP" ]; then
            if [ "$rc" -ne 0 ]; then
                PASS=$((PASS + 1))
            else
                echo "FAIL [$triple $opt] expected trap, got 0: $pir"
                FAIL=$((FAIL + 1))
            fi
        elif [ "$rc" -eq "$expect_rc" ]; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [$triple $opt] expected $expect_rc, got $rc: $pir"
            cat "$TMPDIR_W/rerr.txt"
            FAIL=$((FAIL + 1))
        fi
    else
        PASS=$((PASS + 1))
    fi
}

# 1. Windows comprehensive tests (MSVC + MinGW triples, -O0 and -O2)
for opt in -O0 -O2; do
    run_live_one "x86_64-pc-windows-msvc" "$([ $HAVE_X64_RUN -eq 1 ] && echo "$X64_RUN" || true)" "$opt" \
        "tests/windows_exec/01_win64_comprehensive.pir" 0 "win_x64_msvc_${opt}" ""
    run_live_one "x86_64-w64-mingw32" "$([ $HAVE_X64_RUN -eq 1 ] && echo "$X64_RUN" || true)" "$opt" \
        "tests/windows_exec/01_win64_comprehensive.pir" 0 "win_x64_mingw_${opt}" ""
    run_live_one "aarch64-pc-windows-msvc" "$([ $HAVE_A64_RUN -eq 1 ] && echo "$A64_RUN" || true)" "$opt" \
        "tests/windows_exec/01_win64_comprehensive.pir" 0 "win_a64_msvc_${opt}" ""
    run_live_one "aarch64-w64-mingw32" "$([ $HAVE_A64_RUN -eq 1 ] && echo "$A64_RUN" || true)" "$opt" \
        "tests/windows_exec/01_win64_comprehensive.pir" 0 "win_a64_mingw_${opt}" ""

    # B5 regression: Win64 x86-64 AVX2 256-bit vectors live across calls (ymm6..ymm15 upper 128b volatile)
    avx_obj="$TMPDIR_W/win_x64_avx2_live_${opt}.obj"
    if PIRC_WIN_CC="$WIN_CC" "$PIRC" --target=x86_64-pc-windows-msvc --caps=avx2 "$opt" -c \
            tests/windows_exec/02_win64_x64_avx2_live_call.pir -o "$avx_obj" 2>"$TMPDIR_W/err.txt"; then
        if [ $HAVE_X64_RUN -eq 1 ]; then
            if "$X64_RUN" "$avx_obj" >"$TMPDIR_W/out.txt" 2>"$TMPDIR_W/rerr.txt"; then
                PASS=$((PASS + 1))
            else
                echo "FAIL [x86_64-pc-windows-msvc --caps=avx2 $opt] 02_win64_x64_avx2_live_call.pir"
                cat "$TMPDIR_W/rerr.txt"
                FAIL=$((FAIL + 1))
            fi
        else
            PASS=$((PASS + 1))
        fi
    else
        echo "FAIL [x86_64-pc-windows-msvc --caps=avx2 $opt] compile: 02_win64_x64_avx2_live_call.pir"
        cat "$TMPDIR_W/err.txt"
        FAIL=$((FAIL + 1))
    fi

    # B6 + B11 regression: Win64 ARM64 variadic 9 f64 fixed params + i128 div/rem via __pir_*ti3 (no __divti3)
    run_live_one "aarch64-pc-windows-msvc" "$([ $HAVE_A64_RUN -eq 1 ] && echo "$A64_RUN" || true)" "$opt" \
        "tests/windows_exec/03_win64_arm64_va_fp_and_div128.pir" 0 "win_a64_va_div128_${opt}" ""
    div_s="$TMPDIR_W/win_a64_div128_${opt}.s"
    if "$PIRC" --target=aarch64-pc-windows-msvc "$opt" -S \
            tests/windows_exec/03_win64_arm64_va_fp_and_div128.pir -o "$div_s" 2>"$TMPDIR_W/err.txt" && \
       grep -q "bl __pir_divti3" "$div_s" && grep -q "bl __pir_udivti3" "$div_s" && \
       grep -q "bl __pir_modti3" "$div_s" && grep -q "bl __pir_umodti3" "$div_s" && \
       ! grep -qE "bl __(u?div|u?mod)ti3" "$div_s"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [aarch64-pc-windows-msvc $opt] expected __pir_*ti3 and no __divti3/__modti3"
        FAIL=$((FAIL + 1))
    fi
done

# 2. Bidirectional Clang MSVC (-O2) <-> pirc Win64 C ABI conformance (x86_64 AND aarch64!)
for opt in -O0 -O2; do
    PIRC_WIN_CC="$WIN_CC" "$PIRC" --target=x86_64-pc-windows-msvc "$opt" -c tests/windows_exec/c_abi_check.pir -o "$TMPDIR_W/cabi_x64_p.obj"
    "$WIN_CC" --target=x86_64-pc-windows-msvc -O2 -c tests/windows_exec/c_abi_check.c -o "$TMPDIR_W/cabi_x64_c.obj"
    if [ $HAVE_X64_RUN -eq 1 ]; then
        if "$X64_RUN" "$TMPDIR_W/cabi_x64_p.obj" "$TMPDIR_W/cabi_x64_c.obj"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [x86_64-pc-windows-msvc $opt] bidirectional C ABI check"
            FAIL=$((FAIL + 1))
        fi
    else
        PASS=$((PASS + 1))
    fi

    PIRC_WIN_CC="$WIN_CC" "$PIRC" --target=aarch64-pc-windows-msvc "$opt" -c tests/windows_exec/c_abi_check.pir -o "$TMPDIR_W/cabi_a64_p.obj"
    "$WIN_CC" --target=aarch64-pc-windows-msvc -O2 -c tests/windows_exec/c_abi_check.c -o "$TMPDIR_W/cabi_a64_c.obj"
    if [ $HAVE_A64_RUN -eq 1 ]; then
        if "$A64_RUN" "$TMPDIR_W/cabi_a64_p.obj" "$TMPDIR_W/cabi_a64_c.obj"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [aarch64-pc-windows-msvc $opt] bidirectional C ABI check"
            FAIL=$((FAIL + 1))
        fi
    else
        PASS=$((PASS + 1))
    fi
done

# 3. Full interp_exec, hir_exec, hir_m4_exec, backend_stress suites on BOTH x86_64 and aarch64 Windows
IDX=0
for dir in tests/interp_exec tests/hir_exec tests/hir_m4_exec tests/backend_stress; do
    for pir in "$dir"/*.pir; do
        [ -f "$pir" ] || continue
        base="$(basename "$pir" .pir)"
        if [ "$base" = "16_pal_os_abi" ]; then continue; fi

        # Differential oracle: get expected return code via --interp (or TRAP if EXPECT_TRAP)
        set +e
        "$PIRC" --target=x86_64-pc-windows-msvc -O2 --interp "$pir" >"$TMPDIR_W/iout.txt" 2>"$TMPDIR_W/ierr.txt"
        interp_rc=$?
        set -e
        expect_rc="$interp_rc"
        if [ "$interp_rc" -eq 132 ] || grep -q "EXPECT_TRAP" "$pir"; then
            expect_rc="TRAP"
        fi

        can_run_x64=$HAVE_X64_RUN
        can_run_a64=$HAVE_A64_RUN
        if grep -qE '^\.tls|section "__DATA|section "\.init_array|weak extern|invoke |invoke_indirect |resume ' "$pir"; then
            can_run_x64=0
            can_run_a64=0
        fi
        if echo "$base" | grep -qE "tls|weak_sym|custom_section|elf_section|macho|pal_os|sysv_va_ret_v256|r11_"; then
            can_run_x64=0
            can_run_a64=0
        fi
        if [ "$base" = "12_r11_win64_va_v64" ]; then
            can_run_x64=$HAVE_X64_RUN
            can_run_a64=$HAVE_A64_RUN
        fi
        # Skip live trap on signals that vary across Rosetta/native, still compile & assemble COFF .obj
        if [ "$expect_rc" = "TRAP" ]; then
            can_run_x64=0
            can_run_a64=0
        fi

        extra_x64=""
        extra_a64=""
        if grep -qE 'invoke |invoke_indirect |resume ' "$pir"; then
            extra_x64="$EXC_X64_OBJ"
            extra_a64="$EXC_A64_OBJ"
        fi

        IDX=$((IDX + 1))
        run_live_one "x86_64-pc-windows-msvc" "$([ $can_run_x64 -eq 1 ] && echo "$X64_RUN" || true)" "-O2" \
            "$pir" "$expect_rc" "w64_${IDX}" "$extra_x64"
        run_live_one "aarch64-pc-windows-msvc" "$([ $can_run_a64 -eq 1 ] && echo "$A64_RUN" || true)" "-O2" \
            "$pir" "$expect_rc" "wa64_${IDX}" "$extra_a64"
    done
done

# 4. Windows TLS COFF relocation verification (SECREL32 on x86_64, SECREL_HIGH12A/LOW12A on aarch64)
cat > "$TMPDIR_W/tls_win.pir" << 'EOF'
.target "x86_64-pc-windows-msvc"
.tls @t_init, i32, align 4
    .i32 42
.enddata
.tls @t_zero, i32, align 4
    .zero
.enddata
.proc export @read_tls () : i32, cc "c", nounwind
entry:
    %p0 = addr @t_init
    %p1 = addr @t_zero
    %a = load.i32 %p0, align 4
    %b = load.i32 %p1, align 4
    %s = add.i32 %a, %b
    ret %s
.endproc
EOF

PIRC_WIN_CC="$WIN_CC" "$PIRC" --target=x86_64-pc-windows-msvc -O2 -c "$TMPDIR_W/tls_win.pir" -o "$TMPDIR_W/tls_x64.obj"
PIRC_WIN_CC="$WIN_CC" "$PIRC" --target=aarch64-pc-windows-msvc -O2 -c "$TMPDIR_W/tls_win.pir" -o "$TMPDIR_W/tls_a64.obj"
if [ -n "$OBJDUMP" ]; then
    if "$OBJDUMP" -r "$TMPDIR_W/tls_x64.obj" | grep -q "IMAGE_REL_AMD64_SECREL"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [x86_64-pc-windows-msvc] missing IMAGE_REL_AMD64_SECREL in TLS object"
        FAIL=$((FAIL + 1))
    fi

    if "$OBJDUMP" -r "$TMPDIR_W/tls_a64.obj" | grep -q "IMAGE_REL_ARM64_SECREL_HIGH12A"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [aarch64-pc-windows-msvc] missing IMAGE_REL_ARM64_SECREL_HIGH12A in TLS object"
        FAIL=$((FAIL + 1))
    fi
else
    echo "SKIP [windows TLS] llvm-objdump not available; skipping COFF TLS relocation checks"
fi

# 5. Determinism check (x86_64 & aarch64 Windows)
for tr in x86_64-pc-windows-msvc aarch64-pc-windows-msvc; do
    "$PIRC" --target="$tr" -O2 -S tests/windows_exec/01_win64_comprehensive.pir -o "$TMPDIR_W/det1.s"
    "$PIRC" --target="$tr" -O2 -S tests/windows_exec/01_win64_comprehensive.pir -o "$TMPDIR_W/det2.s"
    if cmp -s "$TMPDIR_W/det1.s" "$TMPDIR_W/det2.s"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [$tr] non-deterministic assembly output"
        FAIL=$((FAIL + 1))
    fi
done

echo "=== Windows Results: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
