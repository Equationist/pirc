#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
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

# D2. Tutorial language (Pascal-S: Wirth's Pascal-S subset — recursion via fn-name return, var params, 1-based & 2D arrays, records, case, repeat, for to/downto, 1-based string indexing)
cat > "$TMP_DIR/pascal_s_demo.expected" << 'EOF'
fact5=120 gcd=6
swap=25,10
sumsq=55 v3=9
mat=11,23
pt=7,4 rep=5 avg=12.5
grade=2 ch1=80 ch8=83
EOF
check_pir_and_run "pascal_s_tutorial_demo" "$ROOT/tests/pirboot/pascal_s.pml" \
    "$ROOT/tests/pirboot/pascal_s_demo.pas" "$TMP_DIR/pascal_s_demo.expected" 0 1

# D3. Advanced declarative PML power suite (include, multi-file, STR_SLICE, Try/Throw, BlockExpr, TypeOf, BitCast, Intrinsic, is_type, FuncTy)
cat > "$TMP_DIR/pml_power.expected" << 'EOF'
str=hello eq=True len=5 raw3=5 tag=105
inc=11,11 wrap=True
ops=13,4,4,9,1065353216,9876
cb=21 gsum=15 gpi2=7
slice=4,6 blk=20
try_ok=50
caught=42
EOF
"$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" \
    "$ROOT/tests/pirboot/pml_power_lib.src" \
    "$ROOT/tests/pirboot/pml_power_main.src" \
    --target="$TARGET" -o "$TMP_DIR/pml_power.pir"
"$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" \
    "$ROOT/tests/pirboot/pml_power_lib.src" \
    "$ROOT/tests/pirboot/pml_power_main.src" \
    --target="$TARGET" -o "$TMP_DIR/pml_power_det.pir"
if ! diff -u "$TMP_DIR/pml_power.pir" "$TMP_DIR/pml_power_det.pir"; then
    echo "  FAIL [pml_power_suite]: non-deterministic PIR output"
    FAIL=$((FAIL + 1))
elif ! "$PIRC" --verify-hir "$TMP_DIR/pml_power.pir"; then
    echo "  FAIL [pml_power_suite]: pirc --verify-hir failed"
    FAIL=$((FAIL + 1))
else
    "$PIRC" -O0 -c "$TMP_DIR/pml_power.pir" -o "$TMP_DIR/pml_power_o0.o"
    cc "$TMP_DIR/pml_power_o0.o" "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/pml_power_o0" -lm
    "$TMP_DIR/pml_power_o0" > "$TMP_DIR/pml_power_o0.out"
    "$PIRC" -O2 -c "$TMP_DIR/pml_power.pir" -o "$TMP_DIR/pml_power_o2.o"
    cc "$TMP_DIR/pml_power_o2.o" "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/pml_power_o2" -lm
    "$TMP_DIR/pml_power_o2" > "$TMP_DIR/pml_power_o2.out"
    if diff -u "$TMP_DIR/pml_power.expected" "$TMP_DIR/pml_power_o0.out" && \
       diff -u "$TMP_DIR/pml_power.expected" "$TMP_DIR/pml_power_o2.out"; then
        echo "  PASS [pml_power_suite]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [pml_power_suite]: output mismatch"
        FAIL=$((FAIL + 1))
    fi
fi

# D4. Wave-2 declarative generalization suite (Newlines layout, line_continue, custom regex tokens,
#     fallback-safe char_lit, Ada/Intel int bases, operators ty, [..init, last] & [first, ..mid, last],
#     when == / != guards, TPAT_VAR type binding, TupleTy/TupleLit/TupleGet, StructTy/UnionTy,
#     Lambda & nested Func hoisting, i128, f16, VolatileLoad/VolatileStore, module-level Asm)
cat > "$TMP_DIR/pml_general.expected" << 'EOF'
bases=685 ch=65 tags=1,0
lbl=7
tup=4,3
adt=1,12345
lam=18,15,77,81
pir=1000000000042,3.75,99
pat=50,1,0 sz=8,16
EOF
check_pir_and_run "pml_general_suite" "$ROOT/tests/pirboot/pml_general.pml" \
    "$ROOT/tests/pirboot/pml_general.src" "$TMP_DIR/pml_general.expected" 0 1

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

# G. Self-hosting frontends (Blaise, Ada 83): two-stage bootstrap (pirboot -> stage0 -> smoke -> native)
#    plus direct pirboot parity check on each language's smoke test.
check_stage0_lang() {
    local lang="$1"
    local pml="$2"
    local s0_src="$3"
    local smoke="$4"
    local selfhost="${5:-0}"

    local s0_pir="$TMP_DIR/${lang}_s0.pir"
    local s0_obj="$TMP_DIR/${lang}_s0.o"
    local s0_bin="$TMP_DIR/${lang}_s0"
    local sm_pir="$TMP_DIR/${lang}_s0_smoke.pir"
    local sm_obj="$TMP_DIR/${lang}_s0_smoke.o"
    local sm_bin="$TMP_DIR/${lang}_s0_smoke"
    local sm_out="$TMP_DIR/${lang}_s0_smoke.out"
    local dir_pir="$TMP_DIR/${lang}_direct_smoke.pir"
    local dir_obj="$TMP_DIR/${lang}_direct_smoke.o"
    local dir_bin="$TMP_DIR/${lang}_direct_smoke"
    local dir_out="$TMP_DIR/${lang}_direct_smoke.out"

    # 1. Build stage-0 compiler via pirboot -> pirc
    if ! "$PIRBOOT" "$pml" "$s0_src" --target="$TARGET" -o "$s0_pir" 2>"$TMP_DIR/${lang}_s0.err"; then
        echo "  FAIL [stage0_${lang}]: pirboot failed on $s0_src:"
        cat "$TMP_DIR/${lang}_s0.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$s0_pir" 2>"$TMP_DIR/${lang}_s0_verify.err"; then
        echo "  FAIL [stage0_${lang}]: pirc --verify-hir failed on $s0_pir:"
        cat "$TMP_DIR/${lang}_s0_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" -O2 -c "$s0_pir" -o "$s0_obj"
    cc "$s0_obj" -o "$s0_bin" -lm

    # 2. Run stage-0 compiler on smoke test -> verify HIR -> native exec
    if ! "$s0_bin" "$smoke" -o "$sm_pir" 2>"$TMP_DIR/${lang}_sm.err"; then
        echo "  FAIL [stage0_${lang}]: stage-0 compiler failed on $smoke:"
        cat "$TMP_DIR/${lang}_sm.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$sm_pir" 2>"$TMP_DIR/${lang}_sm_verify.err"; then
        echo "  FAIL [stage0_${lang}]: pirc --verify-hir failed on stage-0 output:"
        cat "$TMP_DIR/${lang}_sm_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" -O2 -c "$sm_pir" -o "$sm_obj"
    cc "$sm_obj" -o "$sm_bin" -lm
    "$sm_bin" > "$sm_out"

    # 3. Direct pirboot on smoke test -> verify stdout matches stage-0 byte-for-byte
    if ! "$PIRBOOT" "$pml" "$smoke" --target="$TARGET" -o "$dir_pir" 2>"$TMP_DIR/${lang}_dir.err"; then
        echo "  FAIL [stage0_${lang}]: direct pirboot failed on $smoke:"
        cat "$TMP_DIR/${lang}_dir.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if ! "$PIRC" --verify-hir "$dir_pir" 2>"$TMP_DIR/${lang}_dir_verify.err"; then
        echo "  FAIL [stage0_${lang}]: direct pirboot HIR verify failed:"
        cat "$TMP_DIR/${lang}_dir_verify.err"
        FAIL=$((FAIL + 1))
        return
    fi
    "$PIRC" -O2 -c "$dir_pir" -o "$dir_obj"
    cc "$dir_obj" -o "$dir_bin" -lm
    "$dir_bin" > "$dir_out"

    if ! diff -u "$dir_out" "$sm_out"; then
        echo "  FAIL [stage0_${lang}]: stage-0 vs direct pirboot stdout mismatch"
        FAIL=$((FAIL + 1))
        return
    fi

    # 4. Optional Stage-1 == Stage-2 self-hosting fixpoint check
    if [ "$selfhost" = "1" ]; then
        local s1_pir="$TMP_DIR/${lang}_s1.pir"
        local s1_obj="$TMP_DIR/${lang}_s1.o"
        local s1_bin="$TMP_DIR/${lang}_s1"
        local s2_pir="$TMP_DIR/${lang}_s2.pir"
        "$s0_bin" "$s0_src" -o "$s1_pir"
        "$PIRC" --verify-hir "$s1_pir"
        "$PIRC" -O2 -c "$s1_pir" -o "$s1_obj"
        cc "$s1_obj" -o "$s1_bin" -lm
        "$s1_bin" "$s0_src" -o "$s2_pir"
        if ! diff -u "$s1_pir" "$s2_pir"; then
            echo "  FAIL [stage0_${lang}]: stage-1 vs stage-2 self-host fixpoint diff"
            FAIL=$((FAIL + 1))
            return
        fi
    fi

    echo "  PASS [stage0_${lang}]"
    PASS=$((PASS + 1))
}

check_stage0_lang "blaise" "$ROOT/boot/blaise.pml" "$ROOT/boot/stage0/blaise_s0.pas" "$ROOT/tests/pirboot/blaise_s0_smoke.pas" 1
check_stage0_lang "ada"    "$ROOT/boot/ada.pml"    "$ROOT/boot/stage0/ada_s0.adb"    "$ROOT/tests/pirboot/ada_s0_smoke.adb"    0

# G2. Pure-PML Oberon-07 multi-module smoke test (Namespace, ImportAlias, TypeStruct base,
#     2D char arrays, Slice params, SETs, Euclidean DIV/MOD, hex X chars)
cat > "$TMP_DIR/or_helper.Mod" << 'EOF'
MODULE OrHelper;
  TYPE
    Base* = POINTER TO BaseDesc;
    BaseDesc* = RECORD x*: INTEGER END;
    Sub* = POINTER TO SubDesc;
    SubDesc* = RECORD (BaseDesc) y*: INTEGER END;
    Name* = ARRAY 16 OF CHAR;
  VAR
    names*: ARRAY 3 OF Name;

  PROCEDURE Copy*(src: ARRAY OF CHAR; VAR dst: ARRAY OF CHAR);
    VAR i: INTEGER;
  BEGIN i := 0;
    WHILE (i < LEN(src)) & (i < LEN(dst) - 1) & (src[i] # 0X) DO
      dst[i] := src[i]; INC(i)
    END;
    dst[i] := 0X
  END Copy;

  PROCEDURE Sum*(b: Base): INTEGER;
    VAR s: Sub;
  BEGIN s := b(Sub);
    RETURN s.x + s.y
  END Sum;

BEGIN
  Copy("zero", names[0]);
  Copy("one", names[1]);
  Copy("two", names[2])
END OrHelper.
EOF
cat > "$TMP_DIR/or_main.Mod" << 'EOF'
MODULE ORPir;
  IMPORT ORRT, H := OrHelper;
  VAR s: H.Sub;
      st: SET;
      q, r: INTEGER;
BEGIN
  NEW(s); s.x := 17; s.y := 25;
  st := {1..3, 5};
  q := -7 DIV 3;
  r := -7 MOD 3;
  ORRT.WriteInt(H.Sum(s), 0); ORRT.WriteChar(" ");
  ORRT.WriteInt(q, 0); ORRT.WriteChar(" ");
  ORRT.WriteInt(r, 0); ORRT.WriteChar(" ");
  IF (2 IN st) & ~(4 IN st) THEN ORRT.WriteInt(1, 0) ELSE ORRT.WriteInt(0, 0) END;
  ORRT.WriteChar(" ");
  ORRT.WriteStr(H.names[0]); ORRT.WriteChar(",");
  ORRT.WriteStr(H.names[1]); ORRT.WriteChar(",");
  ORRT.WriteStr(H.names[2]); ORRT.WriteChar(0AX)
END ORPir.
EOF
cat > "$TMP_DIR/or_pure_pml.expected" << 'EOF'
42 -3 2 1 zero,one,two
EOF
if ! "$PIRBOOT" "$ROOT/boot/oberon.pml" \
        "$ROOT/frontends/oberon-pir/stdlib/ORRT.Mod" \
        "$TMP_DIR/or_helper.Mod" "$TMP_DIR/or_main.Mod" \
        --target="$TARGET" -o "$TMP_DIR/or_pure_pml.pir" 2>"$TMP_DIR/or_pure_pml.err" || \
   ! "$PIRC" --verify-hir "$TMP_DIR/or_pure_pml.pir" 2>"$TMP_DIR/or_pure_pml_v.err"; then
    echo "  FAIL [pure_pml_oberon07]: pirboot/verify failed"
    cat "$TMP_DIR/or_pure_pml.err" "$TMP_DIR/or_pure_pml_v.err"
    FAIL=$((FAIL + 1))
else
    cc -std=c99 -O2 -c "$ROOT/frontends/oberon-pir/runtime/or_pir_rt.c" -o "$TMP_DIR/or_pir_rt.o"
    "$PIRC" -O0 -c "$TMP_DIR/or_pure_pml.pir" -o "$TMP_DIR/or_pure_pml_o0.o"
    cc "$TMP_DIR/or_pure_pml_o0.o" "$TMP_DIR/or_pir_rt.o" -o "$TMP_DIR/or_pure_pml_o0" -lm
    "$TMP_DIR/or_pure_pml_o0" > "$TMP_DIR/or_pure_pml_o0.out"
    "$PIRC" -O2 -c "$TMP_DIR/or_pure_pml.pir" -o "$TMP_DIR/or_pure_pml_o2.o"
    cc "$TMP_DIR/or_pure_pml_o2.o" "$TMP_DIR/or_pir_rt.o" -o "$TMP_DIR/or_pure_pml_o2" -lm
    "$TMP_DIR/or_pure_pml_o2" > "$TMP_DIR/or_pure_pml_o2.out"
    if diff -u "$TMP_DIR/or_pure_pml.expected" "$TMP_DIR/or_pure_pml_o0.out" && \
       diff -u "$TMP_DIR/or_pure_pml.expected" "$TMP_DIR/or_pure_pml_o2.out"; then
        echo "  PASS [pure_pml_oberon07]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [pure_pml_oberon07]: output mismatch"
        FAIL=$((FAIL + 1))
    fi
fi

# H. Audit regressions:
#    H1: Exceptions across function calls must run active defer blocks in LIFO order
#        (both defers inside `try` and defers in intermediate callees).
cat > "$TMP_DIR/audit_exc_defer.src" << 'EOF'
fn leaf_throw() -> i32 {
    defer println("leaf-defer");
    throw 77;
    return 0;
}

fn mid_call() -> i32 {
    defer println("mid-defer");
    return leaf_throw();
}

fn main() -> i32 {
    try {
        defer println("try-defer-1");
        defer println("try-defer-2");
        let v: i32 = mid_call();
        println(v);
    } catch ex {
        println("caught");
    }
    return 0;
}
EOF
cat > "$TMP_DIR/audit_exc_defer.expected" << 'EOF'
leaf-defer
mid-defer
try-defer-2
try-defer-1
caught
EOF
if ! "$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_exc_defer.src" \
        --target="$TARGET" -o "$TMP_DIR/audit_exc_defer.pir" 2>"$TMP_DIR/audit_exc_defer.err" || \
   ! "$PIRC" --verify-hir "$TMP_DIR/audit_exc_defer.pir" 2>"$TMP_DIR/audit_exc_defer_v.err"; then
    echo "  FAIL [audit_exc_defer]: pirboot/verify failed"
    cat "$TMP_DIR/audit_exc_defer.err" "$TMP_DIR/audit_exc_defer_v.err"
    FAIL=$((FAIL + 1))
else
    "$PIRC" -O0 -c "$TMP_DIR/audit_exc_defer.pir" -o "$TMP_DIR/audit_exc_defer_o0.o"
    cc "$TMP_DIR/audit_exc_defer_o0.o" "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/audit_exc_defer_o0" -lm
    "$TMP_DIR/audit_exc_defer_o0" > "$TMP_DIR/audit_exc_defer_o0.out"
    "$PIRC" -O2 -c "$TMP_DIR/audit_exc_defer.pir" -o "$TMP_DIR/audit_exc_defer_o2.o"
    cc "$TMP_DIR/audit_exc_defer_o2.o" "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/audit_exc_defer_o2" -lm
    "$TMP_DIR/audit_exc_defer_o2" > "$TMP_DIR/audit_exc_defer_o2.out"
    if diff -u "$TMP_DIR/audit_exc_defer.expected" "$TMP_DIR/audit_exc_defer_o0.out" && \
       diff -u "$TMP_DIR/audit_exc_defer.expected" "$TMP_DIR/audit_exc_defer_o2.out"; then
        echo "  PASS [audit_exc_defer]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [audit_exc_defer]: defer cleanup order mismatch"
        FAIL=$((FAIL + 1))
    fi
fi

#    H2: PML structural equality must distinguish distinct float literals (e.g. 0.0 vs 1.0)
cat > "$TMP_DIR/audit_float_eq_assign.pml" << 'EOF'
language "float-eq-assign"
lexer
  layout       = Free
  ident        = /[A-Za-z_][A-Za-z0-9_]*/
  float_lit    = /[0-9]+\.[0-9]+/
  int_lit      = /[0-9]+/
  keywords     = "fn" "let" "return" "println"
grammar start = prog
prog = ds:decl* -> Module(ds)
decl =
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
  | "fn" n:ident "(" p:ident ")" "{" ss:stmt* "}" -> Func(n, [Param(p, Float(64), ByVal)], Int(32, Signed), Block(ss), Internal, Private)
stmt =
  | "let" n:ident "=" "[" a:expr "," b:expr "]" ";" -> Let(n, Array(Int(32, Signed), 2), ArrayLit([a, b]))
  | a:expr "=" b:expr ";"        -> Assign(a, b)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";"          -> Return(e)
expr =
  | b:ident "[" i:expr "]" -> Index(Ident(b), i)
  | n:ident "(" a:expr ")" -> Call(Ident(n), [a])
  | f:float_lit            -> LitFloat(f)
  | i:int_lit              -> LitInt(i)
  | n:ident                -> Ident(n)
rewrite
  | Assign(x, x) -> Nop
EOF
cat > "$TMP_DIR/audit_float_eq_assign.src" << 'EOF'
fn idx(v) {
    return v;
}
fn main() {
    let a = [11, 22];
    a[idx(0.0)] = a[idx(1.0)];
    println(a[0]);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_float_eq_assign.expected" << 'EOF'
22
EOF
check_pir_and_run "audit_float_eq_assign" "$TMP_DIR/audit_float_eq_assign.pml" \
    "$TMP_DIR/audit_float_eq_assign.src" "$TMP_DIR/audit_float_eq_assign.expected" 0 1

#    H3: pirboot --target=wasm32-unknown-unknown must evaluate sizeof(ptr) == 4
cat > "$TMP_DIR/audit_wasm_ptr.src" << 'EOF'
fn main() -> i32 {
    let p: *i32 = null;
    return sizeof(p) as i32;
}
EOF
"$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_wasm_ptr.src" \
    --target=wasm32-unknown-unknown -o "$TMP_DIR/audit_wasm_ptr.pir"
if "$PIRC" --verify-hir "$TMP_DIR/audit_wasm_ptr.pir" && \
   "$PIRC" --interp --target=wasm32-unknown-unknown "$TMP_DIR/audit_wasm_ptr.pir"; then
    echo "  FAIL [audit_wasm_ptr_size]: expected exit 4, got 0"
    FAIL=$((FAIL + 1))
else
    set +e
    "$PIRC" --interp --target=wasm32-unknown-unknown "$TMP_DIR/audit_wasm_ptr.pir"
    wrc=$?
    set -e
    if [ "$wrc" -eq 4 ]; then
        echo "  PASS [audit_wasm_ptr_size]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [audit_wasm_ptr_size]: expected sizeof(ptr)==4, got $wrc"
        FAIL=$((FAIL + 1))
    fi
fi

# I. Verify PIR version was NOT bumped (must remain 1.0.0)
if "$PIRC" --version | grep -q "1\.0\.0"; then
    echo "  PASS [pir_version_1_0_0]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [pir_version_1_0_0]: unexpected pirc --version output"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
