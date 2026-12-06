#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause
#
# End-to-end test suite for pirboot (PML declarative compiler bootstrapper)
# and boot/blaise.pml -> PIR v1.0.0 HIR.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc-san}"
PIRBOOT="${PIRBOOT:-$ROOT/build/pirboot-san}"
BLAISE_PML="$ROOT/boot/blaise.pml"
BLAISE_PIR="$ROOT/frontends/blaise-pir/bin/blaise-pir"
BLAISE_UPSTREAM="$ROOT/frontends/blaise-pir/build/upstream/blaise/compiler/target/blaise"
BLAISE_RTL_SRC="$ROOT/frontends/blaise-pir/build/upstream/blaise/compiler/src/main/pascal"
BLAISE_STDLIB_SRC="$ROOT/frontends/blaise-pir/build/upstream/blaise/stdlib/src/main/pascal"
TMP_DIR="$ROOT/build/pirboot_test_out"
mkdir -p "$TMP_DIR"

HOST_ARCH="$(uname -m)"
HOST_OS="$(uname -s)"
if [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "arm64" ]; then
    TARGET="aarch64-apple-darwin"
elif [ "$HOST_OS" = "Darwin" ]; then
    TARGET="x86_64-apple-darwin"
elif [ "$HOST_ARCH" = "aarch64" ]; then
    TARGET="aarch64-unknown-linux-gnu"
else
    TARGET="x86_64-unknown-linux-gnu"
fi

PASS=0
FAIL=0

check_pir_and_run() {
    local name="$1"
    local pml="$2"
    local src="$3"
    local expected_file="${4:-}"
    local diff_blaise="${5:-0}"
    local run_interp="${6:-1}"

    local pir1="$TMP_DIR/${name}.pir"
    local pir2="$TMP_DIR/${name}_det.pir"
    local obj0="$TMP_DIR/${name}_o0.o"
    local obj2="$TMP_DIR/${name}_o2.o"
    local bin0="$TMP_DIR/${name}_o0"
    local bin2="$TMP_DIR/${name}_o2"
    local out0="$TMP_DIR/${name}_o0.out"
    local out2="$TMP_DIR/${name}_o2.out"
    local outi="$TMP_DIR/${name}_interp.out"

    # 1. Emit PIR twice & verify determinism
    if ! "$PIRBOOT" "$pml" "$src" --target="$TARGET" -o "$pir1" 2>"$TMP_DIR/${name}.err"; then
        echo "  FAIL [$name]: pirboot failed:"
        cat "$TMP_DIR/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRBOOT" "$pml" "$src" --target="$TARGET" -o "$pir2"
    if ! diff -u "$pir1" "$pir2"; then
        echo "  FAIL [$name]: non-deterministic PIR output"
        FAIL=$((FAIL + 1))
        return
    fi

    # 2. Verify PIR v1.0.0 HIR
    if ! "$PIRC" --verify-hir "$pir1" 2>"$TMP_DIR/${name}_verify.err"; then
        echo "  FAIL [$name]: pirc --verify-hir failed:"
        cat "$TMP_DIR/${name}_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi

    # 3. Compile & execute native -O0 and -O2
    "$PIRC" -O0 -c "$pir1" -o "$obj0"
    cc "$obj0" -o "$bin0" -lm
    "$bin0" > "$out0"

    "$PIRC" -O2 -c "$pir1" -o "$obj2"
    cc "$obj2" -o "$bin2" -lm
    "$bin2" > "$out2"

    if ! diff -u "$out0" "$out2"; then
        echo "  FAIL [$name]: -O0 vs -O2 native output mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Verify via pirc --interp (LIR sanitizer interpreter) when supported
    if [ "$run_interp" = "1" ]; then
        if ! "$PIRC" --interp -O2 "$pir1" > "$outi" 2>"$TMP_DIR/${name}_interp.err"; then
            echo "  FAIL [$name]: pirc --interp failed:"
            cat "$TMP_DIR/${name}_interp.err"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! diff -u "$out2" "$outi"; then
            echo "  FAIL [$name]: native vs --interp output mismatch"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 5. Compare against expected output file (if provided)
    if [ -n "$expected_file" ]; then
        if ! diff -u "$expected_file" "$out2"; then
            echo "  FAIL [$name]: output mismatch vs expected"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    # 6. Differential comparison against blaise-pir or upstream blaise (if requested)
    if [ "$diff_blaise" = "1" ] && [ -x "$BLAISE_PIR" ]; then
        local ref_bin="$TMP_DIR/${name}_ref"
        local ref_out="$TMP_DIR/${name}_ref.out"
        "$BLAISE_PIR" -O2 "$src" -o "$ref_bin"
        "$ref_bin" > "$ref_out"
        if ! diff -u "$ref_out" "$out2"; then
            echo "  FAIL [$name]: output mismatch vs blaise-pir reference"
            FAIL=$((FAIL + 1))
            return
        fi
    elif [ "$diff_blaise" = "2" ] && [ -x "$BLAISE_UPSTREAM" ]; then
        local ref_bin="$TMP_DIR/${name}_up"
        local ref_out="$TMP_DIR/${name}_up.out"
        "$BLAISE_UPSTREAM" --source "$src" \
            --rtl-src "$BLAISE_RTL_SRC" \
            --unit-path "$BLAISE_STDLIB_SRC" \
            --output "$ref_bin" >"$TMP_DIR/${name}_up.log" 2>&1
        "$ref_bin" > "$ref_out"
        if ! diff -u "$ref_out" "$out2"; then
            echo "  FAIL [$name]: output mismatch vs upstream blaise reference"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [$name]"
    PASS=$((PASS + 1))
}

echo "[pirboot] Running Blaise bootstrap & PML engine test suite..."

# A. Real unmodified upstream-compatible Blaise tests (differential vs blaise-pir)
check_pir_and_run "01_arith_and_bits"    "$BLAISE_PML" "$ROOT/tests/blaise/01_arith_and_bits.pas"    "" 1 1
check_pir_and_run "02_floats_and_math"   "$BLAISE_PML" "$ROOT/tests/blaise/02_floats_and_math.pas"   "" 1 0
check_pir_and_run "03_control_flow"      "$BLAISE_PML" "$ROOT/tests/blaise/03_control_flow.pas"      "" 1 0
check_pir_and_run "14_pointers_and_c_abi" "$BLAISE_PML" "$ROOT/tests/blaise/14_pointers_and_c_abi.pas" "" 1 0

# B. Record methods (Struct/Ptr type-shape guards), packed records, slices, hygienic nested for
cat > "$TMP_DIR/blaise_records_methods.expected" << 'EOF'
dot=11
lensq=25
scaled=9,12 ptr-lensq=225
packed=6:7,1000,9
enum=0,10,11
arr=1..5 len=5 a3=30
slice=150
nested=216
swap=22,11
EOF
check_pir_and_run "blaise_records_methods" "$BLAISE_PML" "$ROOT/tests/pirboot/blaise_records_methods.pas" \
    "$TMP_DIR/blaise_records_methods.expected" 0 1

# C. Self-contained expression compiler + bytecode VM written in Blaise (also diff vs upstream blaise!)
cat > "$TMP_DIR/blaise_mini_compiler.expected" << 'EOF'
e1=7
e2=30
e3=48
EOF
check_pir_and_run "blaise_mini_compiler" "$BLAISE_PML" "$ROOT/tests/pirboot/blaise_mini_compiler.pas" \
    "$TMP_DIR/blaise_mini_compiler.expected" 2 1

# D. Indented layout (INDENT/DEDENT/NEWLINE) + Defer LIFO + case_sensitive
cat > "$TMP_DIR/indent_test.expected" << 'EOF'
acc=112
defer-2
defer-1
ret=112
EOF
check_pir_and_run "indent_layout_defer" "$ROOT/tests/pirboot/indent_lang.pml" \
    "$ROOT/tests/pirboot/indent_test.src" "$TMP_DIR/indent_test.expected" 0 1

# E. Cross-target lowering sanity (riscv64-unknown-linux-gnu)
"$PIRBOOT" "$BLAISE_PML" "$ROOT/tests/pirboot/blaise_mini_compiler.pas" \
    --target=riscv64-unknown-linux-gnu -o "$TMP_DIR/mini_rv64.pir"
if "$PIRC" --target=riscv64-unknown-linux-gnu -O2 -S "$TMP_DIR/mini_rv64.pir" -o "$TMP_DIR/mini_rv64.s"; then
    echo "  PASS [cross_target_riscv64]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [cross_target_riscv64]"
    FAIL=$((FAIL + 1))
fi

# F. Negative test: unrewritten @Sugar node must be rejected cleanly
cat > "$TMP_DIR/neg_sugar.pml" << 'EOF'
language "neg-sugar"
lexer
  ident = /[A-Za-z_]+/
  keywords = "ok"
grammar start = root
root =
  | "ok" -> Module([@LeftoverSugar(LitInt(1))])
EOF
echo "ok" > "$TMP_DIR/neg_sugar.src"
if "$PIRBOOT" "$TMP_DIR/neg_sugar.pml" "$TMP_DIR/neg_sugar.src" > /dev/null 2>"$TMP_DIR/neg_sugar.err"; then
    echo "  FAIL [neg_leftover_sugar]: expected failure on unrewritten sugar"
    FAIL=$((FAIL + 1))
elif grep -q "unrewritten sugar node @LeftoverSugar" "$TMP_DIR/neg_sugar.err"; then
    echo "  PASS [neg_leftover_sugar]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [neg_leftover_sugar]: unexpected error message:"
    cat "$TMP_DIR/neg_sugar.err"
    FAIL=$((FAIL + 1))
fi

# G. Verify PIR version was NOT bumped (must remain 1.0.0)
if "$PIRC" --version | grep -q "1\.0\.0"; then
    echo "  PASS [pir_version_1_0_0]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [pir_version_1_0_0]: unexpected pirc --version output"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
