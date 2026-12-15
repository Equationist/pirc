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

# I. Pre-release hardening regression tests (Worker A4)

# I1. Failed .pml open must not read uninitialized PmlSpec on cleanup
set +e
"$PIRBOOT" "$TMP_DIR/nonexistent_spec_999.pml" "$TMP_DIR/audit_wasm_ptr.src" \
    -o "$TMP_DIR/nonexistent.pir" 2>"$TMP_DIR/reg_open.err"
rc_open=$?
set -e
if [ "$rc_open" -ne 0 ] && grep -q "cannot open" "$TMP_DIR/reg_open.err"; then
    echo "  PASS [reg_failed_pml_open]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [reg_failed_pml_open]: rc=$rc_open"
    cat "$TMP_DIR/reg_open.err"
    FAIL=$((FAIL + 1))
fi

# I2. parse_pat_ctor bounds check (>32 pattern args must error cleanly, no stack overflow)
cat > "$TMP_DIR/reg_pat_overflow.pml" << 'EOF'
language "pat-overflow"
grammar start = prog
prog = EOF -> Module([])
rewrite
  | @Big(a0,a1,a2,a3,a4,a5,a6,a7,a8,a9,a10,a11,a12,a13,a14,a15,a16,a17,a18,a19,a20,a21,a22,a23,a24,a25,a26,a27,a28,a29,a30,a31,a32,a33) -> Nop
EOF
touch "$TMP_DIR/reg_pat_overflow.src"
set +e
"$PIRBOOT" "$TMP_DIR/reg_pat_overflow.pml" "$TMP_DIR/reg_pat_overflow.src" \
    -o "$TMP_DIR/reg_pat_overflow.pir" 2>"$TMP_DIR/reg_pat_overflow.err"
rc_pat=$?
set -e
if [ "$rc_pat" -ne 0 ] && grep -q "too many pattern arguments" "$TMP_DIR/reg_pat_overflow.err"; then
    echo "  PASS [reg_pat_ctor_overflow]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [reg_pat_ctor_overflow]: rc=$rc_pat"
    cat "$TMP_DIR/reg_pat_overflow.err"
    FAIL=$((FAIL + 1))
fi

# I3. Struct layout deferred past TypeAlias + ConstDecl SizeOf
cat > "$TMP_DIR/reg_struct_layout.pml" << 'EOF'
language "struct-layout"
lexer
  layout   = Free
  ident    = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit  = /[0-9]+/
  keywords = "type" "struct" "const" "sizeof" "fn" "let" "return" "println" "i32" "i64"
types
  | "i32" -> Int(32, Signed)
  | "i64" -> Int(64, Signed)
grammar start = prog
prog = ds:decl* EOF -> Module(ds)
decl =
  | "type" n:ident "=" "[" k:int_lit "]" t:ty ";" -> TypeAlias(n, Array(t, k))
  | "struct" n:ident "{" fs:fdecl* "}" -> TypeStruct(n, fs, false, None)
  | "const" n:ident "=" "sizeof" "(" t:ty ")" ";" -> ConstDecl(n, Int(64, Signed), SizeOf(t))
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
fdecl = n:ident ":" t:ty ";" -> FieldDecl(n, t)
ty =
  | t:type_keyword -> t
  | n:ident -> Named(n)
stmt =
  | "let" n:ident ":" t:ty ";" -> Let(n, t, None)
  | a:ident "[" i:int_lit "]" "." f:ident "=" v:int_lit ";" -> Assign(Field(Index(Ident(a), LitInt(i)), f), LitInt(v))
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" v:int_lit ";" -> Return(LitInt(v))
expr =
  | a:ident "[" i:int_lit "]" "." f:ident -> Field(Index(Ident(a), LitInt(i)), f)
  | n:ident -> Ident(n)
EOF
cat > "$TMP_DIR/reg_struct_layout.src" << 'EOF'
type PairArr = [4]Pair;
const PAIR_SZ = sizeof(Pair);
const ARR_SZ = sizeof(PairArr);
struct Pair { a: i32; b: i64; }
fn main() {
    let arr: PairArr;
    arr[2].a = 11;
    arr[2].b = 9876543210;
    println(PAIR_SZ);
    println(ARR_SZ);
    println(arr[2].a);
    println(arr[2].b);
    return 0;
}
EOF
cat > "$TMP_DIR/reg_struct_layout.expected" << 'EOF'
16
64
11
9876543210
EOF
check_pir_and_run "reg_struct_layout_before_alias" "$TMP_DIR/reg_struct_layout.pml" \
    "$TMP_DIR/reg_struct_layout.src" "$TMP_DIR/reg_struct_layout.expected" 0 1

# I4. Coercions: ptr->bool, float->bool, ptr<->i8/i16/i128
cat > "$TMP_DIR/reg_coercions.pml" << 'EOF'
language "coercions"
lexer
  layout    = Free
  ident     = /[A-Za-z_][A-Za-z0-9_]*/
  float_lit = /[0-9]+\.[0-9]+/
  int_lit   = /[0-9]+/
  keywords  = "fn" "let" "if" "else" "return" "println" "null" "cast" "i32" "u8" "u16" "i128" "f64"
types
  | "i32"  -> Int(32, Signed)
  | "u8"   -> Int(8, Unsigned)
  | "u16"  -> Int(16, Unsigned)
  | "i128" -> Int(128, Signed)
  | "f64"  -> Float(64)
grammar start = prog
prog = ds:decl* EOF -> Module(ds)
decl = "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
ty =
  | "*" t:ty -> Ptr(t)
  | t:type_keyword -> t
stmt =
  | "let" n:ident ":" t:ty "=" e:expr ";" -> Let(n, t, e)
  | "if" "(" c:expr ")" "{" t:stmt* "}" "else" "{" f:stmt* "}" -> If(c, Block(t), Block(f))
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
expr =
  | "cast" "(" t:ty "," e:expr ")" -> Cast(t, e)
  | "&" n:ident -> AddrOf(Ident(n))
  | "null" -> LitNull
  | f:float_lit -> LitFloat(f)
  | i:int_lit -> LitInt(i)
  | n:ident -> Ident(n)
EOF
cat > "$TMP_DIR/reg_coercions.src" << 'EOF'
fn main() {
    let x: i32 = 42;
    let p: *i32 = &x;
    let np: *i32 = null;
    let f1: f64 = 0.25;
    let f0: f64 = 0.0;
    if (p) { println(1); } else { println(0); }
    if (np) { println(1); } else { println(0); }
    if (f1) { println(1); } else { println(0); }
    if (f0) { println(1); } else { println(0); }
    let b: u8 = cast(u8, cast(*i32, cast(u8, 7)));
    let w: u16 = cast(u16, cast(*i32, cast(u16, 513)));
    let q: i128 = cast(i128, cast(*i32, cast(i128, 1234)));
    println(cast(i32, b));
    println(cast(i32, w));
    println(cast(i32, q));
    return 0;
}
EOF
cat > "$TMP_DIR/reg_coercions.expected" << 'EOF'
1
0
1
0
7
513
1234
EOF
check_pir_and_run "reg_coerce_ptr_float_bool_int" "$TMP_DIR/reg_coercions.pml" \
    "$TMP_DIR/reg_coercions.src" "$TMP_DIR/reg_coercions.expected" 0 1

# I5. d.pml: for-loop break/continue/return step semantics & interior switch break
cat > "$TMP_DIR/reg_d_ctrl.d" << 'EOF'
extern (C) int printf(const(char)* fmt, ...);

int g_step_count = 0;

int bump(int x) {
    g_step_count += 1;
    return x + 1;
}

int early_ret() {
    for (int i = 0; i < 10; i = bump(i)) {
        if (i == 3) return i;
    }
    return -1;
}

int main() {
    int brk_i = 0;
    for (; brk_i < 10; brk_i++) {
        if (brk_i == 5) break;
    }
    int cont_sum = 0;
    for (int j = 0; j < 5; j++) {
        if (j == 2) continue;
        cont_sum += j;
    }
    int ret_v = early_ret();
    int sw_acc = 0;
    for (int k = 0; k < 4; k++) {
        switch (k) {
            case 0:
                sw_acc += 1;
                break;
            case 1:
                if (k == 1) break;
                sw_acc += 100;
                break;
            case 2:
                sw_acc += 20;
                break;
            default:
                sw_acc += 300;
                break;
        }
    }
    printf("%d %d %d %d %d\n", brk_i, cont_sum, ret_v, g_step_count, sw_acc);
    return 0;
}
EOF
cat > "$TMP_DIR/reg_d_ctrl.expected" << 'EOF'
5 8 3 3 321
EOF
check_pir_and_run "reg_d_for_and_switch_break" "$ROOT/boot/d.pml" \
    "$TMP_DIR/reg_d_ctrl.d" "$TMP_DIR/reg_d_ctrl.expected" 0 1

# I6. Ada & Blaise for-loops at INT32_MAX / INT32_MIN (no trap under OVF_TRAP, no wrap/inf-loop)
cat > "$TMP_DIR/reg_ada_for_bounds.adb" << 'EOF'
procedure Main is
   function C_Puts(S : String) return Integer;
   pragma Import(C, C_Puts, "puts");
   Cnt1 : Integer := 0;
   Cnt2 : Integer := 0;
   Last1 : Integer := 0;
   Last2 : Integer := 0;
   Rc : Integer := 0;
begin
   for I in 2147483646 .. 2147483647 loop
      Cnt1 := Cnt1 + 1;
      Last1 := I;
   end loop;
   for J in reverse -2147483648 .. -2147483647 loop
      Cnt2 := Cnt2 + 1;
      Last2 := J;
   end loop;
   if Cnt1 = 2 and Last1 = 2147483647 and Cnt2 = 2 and Last2 = -2147483648 then
      Rc := C_Puts("OK");
   end if;
end Main;
EOF
cat > "$TMP_DIR/reg_ada_for_bounds.expected" << 'EOF'
OK
EOF
check_pir_and_run "reg_ada_for_int_max_min" "$ROOT/boot/ada.pml" \
    "$TMP_DIR/reg_ada_for_bounds.adb" "$TMP_DIR/reg_ada_for_bounds.expected" 0 1

cat > "$TMP_DIR/reg_blaise_for_bounds.pas" << 'EOF'
program RegForBounds;
var
  i, c1, c2: Int32;
begin
  c1 := 0;
  for i := 2147483646 to 2147483647 do
    c1 := c1 + 1;
  c2 := 0;
  for i := -2147483647 downto -2147483648 do
    c2 := c2 + 1;
  WriteLn(c1);
  WriteLn(c2);
end.
EOF
cat > "$TMP_DIR/reg_blaise_for_bounds.expected" << 'EOF'
2
2
EOF
check_pir_and_run "reg_blaise_for_int_max_min" "$ROOT/boot/blaise.pml" \
    "$TMP_DIR/reg_blaise_for_bounds.pas" "$TMP_DIR/reg_blaise_for_bounds.expected" 0 1

# I7. policy string_repr = Slice (global init, embedded NUL, switch, Slice(u8) arg, ArgStr) + D/d float exponents
cat > "$TMP_DIR/reg_str_slice.pml" << 'EOF'
language "str-slice-test"
policy
  case_sensitive = true
  string_repr    = Slice
lexer
  layout     = Free
  ident      = /[A-Za-z_][A-Za-z0-9_]*/
  float_lit  = /[0-9][0-9_]*\.[0-9_]+([eEdD][+-]?[0-9]+)?/
  int_lit    = /[0-9]+/
  string_lit = '"' escape_c '"'
  keywords   = "global" "fn" "let" "switch" "case" "default" "return" "println" "len" "argstr" "str" "u8" "i32" "f64"
types
  | "str" -> String
  | "u8"  -> Int(8, Unsigned)
  | "i32" -> Int(32, Signed)
  | "f64" -> Float(64)
grammar start = prog
prog = ds:decl* EOF -> Module(ds)
decl =
  | "global" n:ident ":" t:ty "=" e:expr ";" -> Global(n, t, e, false, Private)
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
  | "fn" n:ident "(" p:ident ":" t:ty ")" "->" r:ty "{" ss:stmt* "}" -> Func(n, [Param(p, t, ByVal)], r, Block(ss), Internal, Private)
ty =
  | "[" "]" t:ty -> Slice(t)
  | t:type_keyword -> t
stmt =
  | "let" n:ident ":" t:ty "=" e:expr ";" -> Let(n, t, e)
  | "switch" "(" e:expr ")" "{" arms:arm* "default" ":" d:stmt "}" -> Switch(e, arms, d)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
arm = "case" s:string_lit ":" b:stmt -> CaseArm([CaseVal(LitStr(s))], b)
expr =
  | "len" "(" e:expr ")" -> Intrinsic(Len, [e])
  | "argstr" "(" e:expr ")" -> Intrinsic(ArgStr, [e])
  | n:ident "(" a:expr ")" -> Call(Ident(n), [a])
  | n:ident "[" i:int_lit "]" -> Index(Ident(n), LitInt(i))
  | s:string_lit -> LitStr(s)
  | f:float_lit -> LitFloat(f)
  | i:int_lit -> LitInt(i)
  | n:ident -> Ident(n)
EOF
cat > "$TMP_DIR/reg_str_slice.src" << 'EOF'
global g_hello: str = "world";
fn slice_len(s: []u8) -> i32 {
    return len(s);
}
fn main() {
    let nul_s: str = "a\x00b";
    println(g_hello);
    println(len(g_hello));
    println(len(nul_s));
    println(nul_s[2]);
    println(slice_len(g_hello));
    switch (g_hello) {
        case "nope": println(0);
        case "world": println(77);
        default: println(99);
    }
    let a0: str = argstr(0);
    let ok: i32 = len(a0);
    println(1.5D2);
    println(2.5d-1);
    return 0;
}
EOF
cat > "$TMP_DIR/reg_str_slice.expected" << 'EOF'
world
5
3
98
5
77
150
0.25
EOF
check_pir_and_run "reg_str_slice_and_d_exp" "$TMP_DIR/reg_str_slice.pml" \
    "$TMP_DIR/reg_str_slice.src" "$TMP_DIR/reg_str_slice.expected" 0 0

# I8. Ptr - Ptr, Int + Ptr, ByRef Slice, Defer return double-terminator guard, Float Min/Max/Rem, BSwap i8, Const Shr
cat > "$TMP_DIR/reg_misc_fixes.pml" << 'EOF'
language "misc-fixes"
lexer
  layout   = Free
  ident    = /[A-Za-z_][A-Za-z0-9_]*/
  float_lit = /[0-9]+\.[0-9]+/
  int_lit  = /[0-9]+/
  keywords = "const" "enum" "fn" "ref" "let" "defer" "return" "println" "min" "max" "bswap" "low" "high" "slice" "i32" "u8" "i64" "f64" "bool"
types
  | "i32"  -> Int(32, Signed)
  | "u8"   -> Int(8, Unsigned)
  | "i64"  -> Int(64, Signed)
  | "f64"  -> Float(64)
  | "bool" -> Bool
operators expr atom = expr_atom
  | 12 left : "%" -> BinOp(Rem, lhs, rhs)
  | 11 left : "+" -> BinOp(Add, lhs, rhs)
            | "-" -> BinOp(Sub, lhs, rhs)
  | 10 left : ">>" -> BinOp(Shr, lhs, rhs)
grammar start = prog
prog = ds:decl* EOF -> Module(ds)
decl =
  | "enum" n:ident "{" is:(ident sep+ ",") "}" -> TypeEnum(n, @MkEnums(is))
  | "const" n:ident "=" e:expr ";" -> ConstDecl(n, Int(64, Signed), e)
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
  | "fn" n:ident "(" ps:(param sep ",") ")" "->" r:ty "{" ss:stmt* "}" -> Func(n, ps, r, Block(ss), Internal, Private)
param =
  | "ref" n:ident ":" t:ty -> Param(n, t, ByRef)
  | n:ident ":" t:ty -> Param(n, t, ByVal)
ty =
  | "[" k:int_lit "]" t:ty -> Array(t, k)
  | "[" "]" t:ty -> Slice(t)
  | "*" t:ty -> Ptr(t)
  | t:type_keyword -> t
  | n:ident -> Named(n)
stmt =
  | "let" n:ident ":" t:ty "=" e:expr ";" -> Let(n, t, e)
  | "let" n:ident ":" t:ty ";" -> Let(n, t, None)
  | "defer" "{" ss:stmt* "}" -> Defer(Block(ss))
  | n:ident "=" e:expr ";" -> Assign(Ident(n), e)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
  | e:expr ";" -> ExprStmt(e)
expr_atom =
  | "min" "(" a:expr "," b:expr ")" -> BinOp(Min, a, b)
  | "max" "(" a:expr "," b:expr ")" -> BinOp(Max, a, b)
  | "bswap" "(" a:expr ")" -> Intrinsic(BSwap, [a])
  | "low" "(" t:ty ")" -> Intrinsic(Low, [t])
  | "high" "(" t:ty ")" -> Intrinsic(High, [t])
  | "slice" "(" t:ty "," p:expr "," l:expr ")" -> SliceLit(t, p, l)
  | "&" n:ident "[" i:int_lit "]" -> AddrOf(Index(Ident(n), LitInt(i)))
  | "*" "(" e:expr ")" -> Deref(e)
  | n:ident "(" as:(expr sep ",") ")" -> Call(Ident(n), as)
  | n:ident "." f:ident -> Field(Ident(n), f)
  | "-" i:int_lit -> UnOp(Neg, LitInt(i))
  | f:float_lit -> LitFloat(f)
  | i:int_lit -> LitInt(i)
  | n:ident -> Ident(n)
rewrite
  | @MkEnums([]) -> []
  | @MkEnums([x, ..xs]) -> [ EnumItem(x, None), ..@MkEnums(xs) ]
EOF
cat > "$TMP_DIR/reg_misc_fixes.src" << 'EOF'
enum Color { Red, Green, Blue }
const NEG_SHR = -8 >> 1;

fn rebind_slice(ref s: []i32, p: *i32) -> i32 {
    s = slice(i32, p, 9);
    return 0;
}

fn defer_ret() -> i32 {
    defer { return 42; }
    return 1;
}

fn main() {
    let a: [4]i32;
    let p0: *i32 = &a[0];
    let p3: *i32 = 3 + p0;
    println(p3 - p0);
    let sl: []i32 = slice(i32, p0, 2);
    rebind_slice(sl, p3);
    println(sl.len);
    println(defer_ret());
    println(min(3.5, 1.5));
    println(max(3.5, 1.5));
    println(7.5 % 2.0);
    let b: u8 = 123;
    println(bswap(b));
    println(low(Color));
    println(high(Color));
    println(low(bool));
    println(high(bool));
    println(NEG_SHR);
    return 0;
}
EOF
cat > "$TMP_DIR/reg_misc_fixes.expected" << 'EOF'
3
9
42
1.5
3.5
1.5
123
0
2
0
1
-4
EOF
check_pir_and_run "reg_misc_fixes" "$TMP_DIR/reg_misc_fixes.pml" \
    "$TMP_DIR/reg_misc_fixes.src" "$TMP_DIR/reg_misc_fixes.expected" 0 0

# I9. TypeEnum referencing ConstDecl (earlier, later, SizeOf) + multi-hop SizeOf -> Array -> SizeOf
cat > "$TMP_DIR/reg_sema_order.pml" << 'EOF'
language "sema-order"
lexer
  layout   = Free
  ident    = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit  = /[0-9]+/
  keywords = "const" "enum" "struct" "sizeof" "low" "high" "fn" "return" "println" "u8" "u16" "i32" "i64"
types
  | "u8"  -> Int(8, Unsigned)
  | "u16" -> Int(16, Unsigned)
  | "i32" -> Int(32, Signed)
  | "i64" -> Int(64, Signed)
grammar start = prog
prog = ds:decl* EOF -> Module(ds)
decl =
  | "const" n:ident "=" e:expr ";" -> ConstDecl(n, Int(64, Signed), e)
  | "enum" n:ident "{" is:(eitem sep+ ",") "}" -> TypeEnum(n, is)
  | "struct" n:ident "{" fs:fdecl* "}" -> TypeStruct(n, fs, false, None)
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
eitem =
  | n:ident "=" e:expr -> EnumItem(n, e)
  | n:ident -> EnumItem(n, None)
fdecl = n:ident ":" t:ty ";" -> FieldDecl(n, t)
ty =
  | "[" k:expr "]" t:ty -> Array(t, k)
  | t:type_keyword -> t
  | n:ident -> Named(n)
stmt =
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
expr =
  | "sizeof" "(" t:ty ")" -> SizeOf(t)
  | "low" "(" t:ty ")" -> Intrinsic(Low, [t])
  | "high" "(" t:ty ")" -> Intrinsic(High, [t])
  | i:int_lit -> LitInt(i)
  | n:ident -> Ident(n)
EOF
cat > "$TMP_DIR/reg_sema_order.src" << 'EOF'
const BASE = 10;
enum E { A = BASE, B }
enum F { FX = LATE_BASE, FY }
const LATE_BASE = 30;

struct S1 { x: i64; }
const SZ_S1 = sizeof(S1);
struct S2 { buf: [SZ_S1]u8; }
const SZ_S2 = sizeof(S2);
struct S3 { arr: [SZ_S2]u16; }
const SZ_S3 = sizeof(S3);

enum SzEnum { SE0 = sizeof(S2), SE1 }

fn main() {
    println(A);
    println(B);
    println(low(E));
    println(high(E));
    println(FX);
    println(FY);
    println(low(F));
    println(high(F));
    println(SZ_S1);
    println(SZ_S2);
    println(SZ_S3);
    println(sizeof(S2));
    println(sizeof(S3));
    println(SE0);
    println(SE1);
    println(low(SzEnum));
    println(high(SzEnum));
    return 0;
}
EOF
cat > "$TMP_DIR/reg_sema_order.expected" << 'EOF'
10
11
10
11
30
31
30
31
8
8
16
8
16
8
9
8
9
EOF
check_pir_and_run "reg_enum_const_and_multihop_sizeof" "$TMP_DIR/reg_sema_order.pml" \
    "$TMP_DIR/reg_sema_order.src" "$TMP_DIR/reg_sema_order.expected" 0 1

# I10. Empty STR_SLICE Switch must short-circuit zero-length before @memcmp (no memcmp(NULL, ptr, 0) UB)
cat > "$TMP_DIR/reg_str_slice_empty_sw.pml" << 'EOF'
language "str-slice-empty-sw"
policy
  case_sensitive = true
  string_repr    = Slice
lexer
  layout     = Free
  ident      = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit    = /[0-9]+/
  string_lit = '"' escape_c '"'
  keywords   = "global" "fn" "let" "switch" "case" "default" "return" "println" "str" "i32"
types
  | "str" -> String
  | "i32" -> Int(32, Signed)
grammar start = prog
prog = ds:decl* EOF -> Module(ds)
decl =
  | "global" n:ident ":" t:ty ";" -> Global(n, t, None, false, Private)
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
ty = t:type_keyword -> t
stmt =
  | "let" n:ident ":" t:ty "=" e:expr ";" -> Let(n, t, e)
  | "switch" "(" e:expr ")" "{" arms:arm* "default" ":" d:stmt "}" -> Switch(e, arms, d)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
arm = "case" s:string_lit ":" b:stmt -> CaseArm([CaseVal(LitStr(s))], b)
expr =
  | s:string_lit -> LitStr(s)
  | i:int_lit -> LitInt(i)
  | n:ident -> Ident(n)
EOF
cat > "$TMP_DIR/reg_str_slice_empty_sw.src" << 'EOF'
global g_null_empty: str;
fn main() {
    switch (g_null_empty) {
        case "nonempty": println(1);
        case "": println(10);
        default: println(99);
    }
    let lit_empty: str = "";
    switch (lit_empty) {
        case "": println(20);
        default: println(99);
    }
    let hi: str = "hi";
    switch (hi) {
        case "": println(1);
        case "hi": println(30);
        default: println(99);
    }
    return 0;
}
EOF
cat > "$TMP_DIR/reg_str_slice_empty_sw.expected" << 'EOF'
10
20
30
EOF
check_pir_and_run "reg_str_slice_empty_switch" "$TMP_DIR/reg_str_slice_empty_sw.pml" \
    "$TMP_DIR/reg_str_slice_empty_sw.src" "$TMP_DIR/reg_str_slice_empty_sw.expected" 0 1
if grep -q "cmp_eq\.iptr .*, 0" "$TMP_DIR/reg_str_slice_empty_switch.pir"; then
    echo "  PASS [reg_str_slice_empty_switch_pir_shortcircuit]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [reg_str_slice_empty_switch_pir_shortcircuit]: missing cmp_eq.iptr ..., 0 guard"
    FAIL=$((FAIL + 1))
fi

# J. Verify PIR version was NOT bumped (must remain 1.0.0)
if "$PIRC" --version | grep -q "1\.0\.0"; then
    echo "  PASS [pir_version_1_0_0]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [pir_version_1_0_0]: unexpected pirc --version output"
    FAIL=$((FAIL + 1))
fi

echo "[pirboot] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
