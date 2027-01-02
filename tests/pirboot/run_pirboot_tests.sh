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
    if ! "$s0_bin" "$smoke" --target="$TARGET" -o "$sm_pir" 2>"$TMP_DIR/${lang}_sm.err"; then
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
        "$s0_bin" "$s0_src" --target="$TARGET" -o "$s1_pir"
        "$PIRC" --verify-hir "$s1_pir"
        "$PIRC" -O2 -c "$s1_pir" -o "$s1_obj"
        cc "$s1_obj" -o "$s1_bin" -lm
        "$s1_bin" "$s0_src" --target="$TARGET" -o "$s2_pir"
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
        "$ROOT/frontends/o7-pir/stdlib/ORRT.Mod" \
        "$TMP_DIR/or_helper.Mod" "$TMP_DIR/or_main.Mod" \
        --target="$TARGET" -o "$TMP_DIR/or_pure_pml.pir" 2>"$TMP_DIR/or_pure_pml.err" || \
   ! "$PIRC" --verify-hir "$TMP_DIR/or_pure_pml.pir" 2>"$TMP_DIR/or_pure_pml_v.err"; then
    echo "  FAIL [pure_pml_oberon07]: pirboot/verify failed"
    cat "$TMP_DIR/or_pure_pml.err" "$TMP_DIR/or_pure_pml_v.err"
    FAIL=$((FAIL + 1))
else
    OR_RT_PAL="$("$PIRC" --target="$TARGET" --print-target-info 2>/dev/null | sed -n 's/^rt_pal=//p')"
    OR_PAL_KIND="$("$PIRC" --target="$TARGET" --print-target-info 2>/dev/null | sed -n 's/^pal=//p')"
    OR_PAL_LDFLAGS="-lm"
    if [ "$OR_PAL_KIND" = "posix" ]; then OR_PAL_LDFLAGS="-lpthread -lm"; fi
    cc -std=c99 -O2 -c "$ROOT/frontends/o7-pir/runtime/or_pir_rt.c" -o "$TMP_DIR/or_pir_rt.o"
    cc -std=c99 -O2 -c "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/or_pir_rt_core.o"
    cc -std=c99 -O2 -c "$ROOT/$OR_RT_PAL" -o "$TMP_DIR/or_pir_os.o"
    "$PIRC" -O0 -c "$TMP_DIR/or_pure_pml.pir" -o "$TMP_DIR/or_pure_pml_o0.o"
    cc "$TMP_DIR/or_pure_pml_o0.o" "$TMP_DIR/or_pir_rt.o" "$TMP_DIR/or_pir_rt_core.o" "$TMP_DIR/or_pir_os.o" -o "$TMP_DIR/or_pure_pml_o0" $OR_PAL_LDFLAGS
    "$TMP_DIR/or_pure_pml_o0" > "$TMP_DIR/or_pure_pml_o0.out"
    "$PIRC" -O2 -c "$TMP_DIR/or_pure_pml.pir" -o "$TMP_DIR/or_pure_pml_o2.o"
    cc "$TMP_DIR/or_pure_pml_o2.o" "$TMP_DIR/or_pir_rt.o" "$TMP_DIR/or_pir_rt_core.o" "$TMP_DIR/or_pir_os.o" -o "$TMP_DIR/or_pure_pml_o2" $OR_PAL_LDFLAGS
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

#    H3: pirboot --target=i386-unknown-linux-gnu must evaluate sizeof(ptr) == 4
cat > "$TMP_DIR/audit_ptr32.src" << 'EOF'
fn main() -> i32 {
    let p: *i32 = null;
    return sizeof(p) as i32;
}
EOF
"$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_ptr32.src" \
    --target=i386-unknown-linux-gnu -o "$TMP_DIR/audit_ptr32.pir"
if "$PIRC" --verify-hir "$TMP_DIR/audit_ptr32.pir" && \
   "$PIRC" --interp --target=i386-unknown-linux-gnu "$TMP_DIR/audit_ptr32.pir"; then
    echo "  FAIL [audit_ptr32_size]: expected exit 4, got 0"
    FAIL=$((FAIL + 1))
else
    set +e
    "$PIRC" --interp --target=i386-unknown-linux-gnu "$TMP_DIR/audit_ptr32.pir"
    wrc=$?
    set -e
    if [ "$wrc" -eq 4 ]; then
        echo "  PASS [audit_ptr32_size]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [audit_ptr32_size]: expected sizeof(ptr)==4, got $wrc"
        FAIL=$((FAIL + 1))
    fi
fi

# I. Pre-release hardening regression tests (Worker A4)

# I1. Failed .pml open must not read uninitialized PmlSpec on cleanup
set +e
"$PIRBOOT" "$TMP_DIR/nonexistent_spec_999.pml" "$TMP_DIR/audit_ptr32.src" \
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

# I11. C-like language bootstrap suite:
#   - policy: logical_ops=Truthy, implicit_zero_arg_call=false, array_decay=true,
#             switch_break=true, legacy_pascal_builtins=false, struct_tags_are_types=false
#   - lexer: preprocess=C (-I, -D, ignore_system_includes=true, #include, #define/#undef,
#            function-like macros with # and ##, #if/#elif/#else/#endif, hide-set recursion),
#            octal_leading_zero=true, octal/unicode escapes, concat_adjacent_strings=true
#   - grammar: declarative `type_name` PEG atom for C typedef disambiguation ((T)x, T *p;)
#   - Core IL: rich global initializers (StructLit, nested ArrayLit, fn ptrs, &global + offset,
#              unsized arrays Array(T, Infer), char[] from LitStr), anonymous union/struct fields,
#              OffsetOf, StaticLet, Label/Goto with Defer unwinding, Switch break + Fallthrough,
#              AssignExpr, single-eval CompoundAssign & StepExpr, typed scoped TypeEnum,
#              Realloc/MemMove/MemCmp intrinsics, Phase-2 typed rewrite on Let, i8->Bool normalization
mkdir -p "$TMP_DIR/c_inc"
cat > "$TMP_DIR/c_inc/defs.h" << 'EOF'
#define BASE_VAL 100
#define COMMENTED_VAL 42 /* trailing block comment */
#define ADD2(a, b) ((a) + (b))
#define STR(x) #x
#define PASTE(a, b) a ## b
#define SELF (SELF + 1)
#if defined(EXTRA_FLAG) && (EXTRA_FLAG == 7) && (COMMENTED_VAL == 42)
#define FEATURE_NUM 77
#elif 0
#define FEATURE_NUM 0
#else
#define FEATURE_NUM 11
#endif
typedef int MyInt;
EOF

cat > "$TMP_DIR/pml_c_like.pml" << 'EOF'
language "c-like-suite"

policy
  case_sensitive         = true
  int_overflow           = Wrap
  int_div                = Trap
  shift_oob              = Mask
  default_cc             = Internal
  aggregate_pass         = ByValue
  string_repr            = CStr
  array_base             = Zero
  implicit_widen         = true
  auto_deref_field       = true
  logical_ops            = Truthy
  implicit_zero_arg_call = false
  array_decay            = true
  switch_break           = true
  legacy_pascal_builtins = false
  struct_tags_are_types  = false

lexer
  layout                  = Free
  preprocess              = C
  ignore_system_includes  = true
  octal_leading_zero      = true
  concat_adjacent_strings = true
  line_comment            = "//"
  block_comment           = "/*" .. "*/"
  ident                   = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit                 = /0[xX][0-9A-Fa-f]+[uUlL]*|[0-9]+[uUlL]*/
  string_lit              = '"' escape_c '"'
  char_lit                = '\'' escape_c '\''
  keywords                = "typedef" "struct" "union" "enum" "static" "const"
                            "if" "else" "while" "for" "switch" "case" "default"
                            "break" "continue" "fallthrough" "goto" "return"
                            "defer" "sizeof" "offsetof" "NULL" "scoped"
                            "println" "realloc_i" "memmove_i" "memcmp_i" "free_i"

types
  | "void"  -> Void
  | "bool"  -> Bool
  | "char"  -> Int(8, Unsigned)
  | "i8"    -> Int(8, Signed)
  | "u8"    -> Int(8, Unsigned)
  | "int"   -> Int(32, Signed)
  | "i64"   -> Int(64, Signed)
  | "f64"   -> Float(64)

operators ty atom = ty_atom
  | 10 postfix : "*" -> Ptr(lhs)

operators expr atom = expr_atom
  | 15 postfix : "++"                          -> StepExpr(PostInc, lhs)
               | "--"                          -> StepExpr(PostDec, lhs)
               | "(" args:(expr sep ",") ")"   -> Call(lhs, args)
               | "->" f:ident                  -> Field(lhs, f)
               | "."  f:ident                  -> Field(lhs, f)
               | "[" i:expr "]"                -> Index(lhs, i)
  | 14 prefix  : "(" t:ty ")"                  -> Cast(t, rhs)
               | "++"                          -> StepExpr(PreInc, rhs)
               | "--"                          -> StepExpr(PreDec, rhs)
               | "-"                           -> UnOp(Neg, rhs)
               | "!"                           -> UnOp(LogNot, rhs)
               | "~"                           -> UnOp(BitNot, rhs)
               | "*"                           -> Deref(rhs)
               | "&"                           -> AddrOf(rhs)
  | 12 left    : "*"                           -> BinOp(Mul, lhs, rhs)
               | "/"                           -> BinOp(Div, lhs, rhs)
               | "%"                           -> BinOp(Rem, lhs, rhs)
  | 11 left    : "+"                           -> BinOp(Add, lhs, rhs)
               | "-"                           -> BinOp(Sub, lhs, rhs)
  |  9 left    : "<="                          -> BinOp(Le, lhs, rhs)
               | ">="                          -> BinOp(Ge, lhs, rhs)
               | "<"                           -> BinOp(Lt, lhs, rhs)
               | ">"                           -> BinOp(Gt, lhs, rhs)
  |  8 left    : "=="                          -> BinOp(Eq, lhs, rhs)
               | "!="                          -> BinOp(Ne, lhs, rhs)
  |  5 left    : "&&"                          -> BinOp(LogAnd, lhs, rhs)
  |  4 left    : "||"                          -> BinOp(LogOr, lhs, rhs)
  |  3 right   : "?" t:expr ":"                -> Ternary(lhs, t, rhs)
  |  2 right   : "="                           -> AssignExpr(lhs, rhs)
               | "+="                          -> CompoundAssign(Add, lhs, rhs)
               | "-="                          -> CompoundAssign(Sub, lhs, rhs)

grammar start = program

program =
  | ds:top_decl* EOF -> Module([..ds])

ty_atom =
  | "struct" name:ident -> Named(name)
  | "union"  name:ident -> Named(name)
  | "enum"   name:ident -> Named(name)
  | t:type_keyword      -> t
  | id:type_name        -> Named(id)

top_decl =
  | "typedef" "struct" name:ident "{" fs:field_decl* "}" alias:ident ";"
    -> [ TypeStruct(name, fs, false, None), TypeAlias(alias, Named(name)) ]
  | "typedef" ret:ty "(" "*" name:ident ")" "(" ps:(param_ty sep ",") ")" ";"
    -> TypeAlias(name, FuncTy(ps, ret, Internal))
  | "typedef" t:ty name:ident ";"
    -> TypeAlias(name, t)
  | "struct" name:ident "{" fs:field_decl* "}" ";"
    -> TypeStruct(name, fs, false, None)
  | "scoped" "enum" name:ident ":" base:ty "{" is:(enum_item sep "," trailing) "}" ";"
    -> TypeEnum(name, is, base, true)
  | "enum" name:ident "{" is:(enum_item sep "," trailing) "}" ";"
    -> TypeEnum(name, is, None, false)
  | "static"? "const"? ret:ty name:ident "(" ps:(param sep ",") ")" b:block
    -> @FnDecl(name, ps, ret, b)
  | "static"? c:"const"? t:ty name:ident "[" "]" "=" init:expr ";"
    -> Global(name, Array(t, Infer), init, @IsConst(c), Private)
  | "static"? c:"const"? t:ty name:ident "[" n:expr "]" "=" init:expr ";"
    -> Global(name, Array(t, n), init, @IsConst(c), Private)
  | "static"? c:"const"? t:ty name:ident "=" init:expr ";"
    -> Global(name, t, init, @IsConst(c), Private)
  | "static"? c:"const"? t:ty name:ident ";"
    -> Global(name, t, None, @IsConst(c), Private)

field_decl =
  | "union" "{" fs:field_decl* "}" ";" -> FieldDecl("", UnionTy(fs))
  | "struct" "{" fs:field_decl* "}" ";" -> FieldDecl("", StructTy(fs, false))
  | t:ty name:ident ";" -> FieldDecl(name, t)

enum_item =
  | n:ident "=" v:expr -> EnumItem(n, v)
  | n:ident            -> EnumItem(n, None)

param_ty =
  | t:ty ident? -> Param($p, t, ByVal)

param =
  | t:ty n:ident -> Param(n, t, ByVal)

block =
  | "{" ss:stmt* "}" -> Block(ss)

stmt =
  | b:block -> b
  | "if" "(" c:expr ")" t:stmt "else" e:stmt -> If(c, t, e)
  | "if" "(" c:expr ")" t:stmt -> If(c, t, Nop)
  | "while" "(" c:expr ")" b:stmt -> While(c, b)
  | "switch" "(" e:expr ")" "{" arms:case_arm* def:def_arm? "}" -> Switch(e, arms, def ?? Nop)
  | "goto" lbl:ident ";" -> Goto(lbl)
  | "break" ";" -> Break(None)
  | "continue" ";" -> Continue(None)
  | "fallthrough" ";" -> Fallthrough
  | "defer" s:stmt -> Defer(s)
  | "return" e:expr ";" -> Return(e)
  | "return" ";" -> Return(None)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "static" t:ty n:ident "=" init:expr ";" -> StaticLet(n, t, init)
  | "static" t:ty n:ident ";" -> StaticLet(n, t, None)
  | t:ty n:ident "[" "]" "=" init:expr ";" -> Let(n, Array(t, Infer), init)
  | t:ty n:ident "[" k:expr "]" "=" init:expr ";" -> Let(n, Array(t, k), init)
  | t:ty n:ident "[" k:expr "]" ";" -> Let(n, Array(t, k), None)
  | t:ty n:ident "=" init:expr ";" -> Let(n, t, init)
  | t:ty n:ident ";" -> Let(n, t, None)
  | lbl:ident ":" -> Label(lbl)
  | e:expr ";" -> ExprStmt(e)

case_arm =
  | "case" v:expr ":" ss:case_stmt* -> CaseArm([CaseVal(v)], Block(ss))

def_arm =
  | "default" ":" ss:case_stmt* -> Block(ss)

case_stmt =
  | !"case" !"default" !"}" s:stmt -> s

expr_atom =
  | "sizeof" "(" t:ty ")" -> SizeOf(t)
  | "sizeof" "(" e:expr ")" -> SizeOf(e)
  | "offsetof" "(" t:ty "," f:ident ")" -> OffsetOf(t, f)
  | "realloc_i" "(" p:expr "," n:expr ")" -> Intrinsic(Realloc, [p, n])
  | "memmove_i" "(" d:expr "," s:expr "," n:expr ")" -> Intrinsic(MemMove, [d, s, n])
  | "memcmp_i" "(" a:expr "," b:expr "," n:expr ")" -> Intrinsic(MemCmp, [a, b, n])
  | "free_i" "(" p:expr ")" -> Intrinsic(Free, [p])
  | "(" t:ty ")" "{" fs:(struct_init sep "," trailing) "}" -> StructLit(t, fs)
  | "{" es:(expr sep "," trailing) "}" -> ArrayLit(es)
  | "(" e:expr ")" -> e
  | "NULL" -> LitNull
  | c:char_lit -> LitChar(c)
  | n:int_lit -> LitInt(n)
  | s:string_lit -> LitStr(s)
  | id:ident -> Ident(id)

struct_init =
  | "." f:ident "=" v:expr -> FieldInit(f, v)
  | v:expr -> v

rewrite
  | @IsConst("const") -> true
  | @IsConst(_)       -> false

  | @FnDecl("main", ps, ret, body) -> Func("main", ps, ret, body, C, Export)
  | @FnDecl(name, ps, ret, body)   -> Func(name, ps, ret, body, Internal, Private)

  -- Verify Phase-2 typed rewrite fires on Let nodes
  | Let(n, t, LitInt(777)) when t : Int(32, Signed) ->
      Let(n, t, LitInt(888))
EOF

cat > "$TMP_DIR/pml_c_like.src" << 'EOF'
#include <stdio.h>
#include "defs.h"

scoped enum Tok : u8 {
    T_NONE = 0,
    T_PLUS = 10,
    T_MINUS = 20,
};

typedef struct Node {
    int tag;
    union {
        int ival;
        struct {
            int lo;
            int hi;
        };
    };
} Node;

typedef struct Kw {
    char *name;
    int code;
} Kw;

typedef int (*ZeroFn)();
typedef int (*BinFn)(int, int);

int zero_cb() { return 42; }
int op_add(int a, int b) { return a + b; }
int op_sub(int a, int b) { return a - b; }

static const Kw kws[] = {
    (Kw){ .name = "if", .code = 1 },
    (Kw){ .name = "while", .code = 2 },
};

static const BinFn ops[] = { op_add, op_sub };
static const char msg_global[] = "hello";
static const int nums_global[] = { 10, 20, 30, 40 };
static const int *ptr_elem2 = &nums_global[2];
static const int *fwd_ptr = &later_global;
static const int later_global = 314;
static const Node g_node = (Node){ .tag = 5, .hi = 99 };

int next_id() {
    static int counter = 10;
    counter += 1;
    return counter;
}

int bump_calls = 0;
int bump_idx() {
    bump_calls += 1;
    return 1;
}

int call_zero(ZeroFn f) {
    return f();
}

int take_cstr_len(char *p) {
    int n = 0;
    while (*p++) {
        n++;
    }
    return n;
}

int main() {
    // 1. Preprocessor macros, #include, #if, #, ##, hide-set
    int PASTE(var_, 1) = ADD2(BASE_VAL, FEATURE_NUM);
    println(var_1);
    println(STR(hello_macro));

    // 2. Typedef disambiguation: MyInt cast + Node * pointer decl
    MyInt mv = (MyInt)123;
    Node local_n = (Node){ .tag = 3, .ival = 55 };
    Node *np = &local_n;
    println(mv + np->ival);

    // 3. Truthy logical ops (NULL short-circuit + !ptr + i8->Bool normalization)
    Node *null_p = NULL;
    int safe1 = (null_p && null_p->ival) ? 1 : 0;
    int safe2 = (!null_p && np && np->tag) ? 1 : 0;
    i8 five = (i8)5;
    bool b5 = (bool)five;
    bool b1 = (bool)1;
    println(safe1);
    println(safe2);
    println((b5 == b1) ? 1 : 0);

    // 4. implicit_zero_arg_call = false (0-arg fn as value)
    println(call_zero(zero_cb));

    // 5. legacy_pascal_builtins = false (user fn ptr named `write`)
    ZeroFn write = zero_cb;
    println(write());

    // 6. Rich global initializers & unsized arrays & anonymous union fields
    println(memcmp_i(kws[0].name, "if", 3));
    println(kws[1].code);
    println(ops[0](20, 7));
    println(ops[1](20, 7));
    println(*ptr_elem2);
    println(*fwd_ptr);
    println(g_node.tag);
    println(g_node.hi);
    println(offsetof(Node, tag));
    println(offsetof(Node, hi));

    // 7. Array decay & unsized local array
    char local_str[] = "abc" "def";
    println(take_cstr_len(local_str));
    println(take_cstr_len(local_str + 2));
    println(take_cstr_len((char *)msg_global));

    // 8. Octal literals & escapes + Unicode escape
    int oct = 0755;
    char esc_oct = '\101';
    char esc_u = '\u0042';
    println(oct);
    println((int)esc_oct);
    println((int)esc_u);

    // 9. Switch break (inside while loop) + Fallthrough
    int sw_sum = 0;
    int k = 0;
    while (k < 3) {
        switch (k) {
            case 0:
                sw_sum += 1;
                fallthrough;
            case 1:
                sw_sum += 10;
                break;
            default:
                sw_sum += 100;
                break;
        }
        k++;
    }
    println(sw_sum);

    // 10. Single-eval AssignExpr, CompoundAssign, StepExpr (ints & ptrs)
    int arr[] = { 1, 2, 3 };
    int a = 0;
    int b = 0;
    a = b = 7;
    arr[bump_idx()] += 10;
    int pre = ++arr[0];
    int post = arr[2]++;
    int *ap = arr;
    int first_el = *ap++;
    int second_el = *ap;
    println(a + b);
    println(bump_calls);
    println(arr[1]);
    println(pre);
    println(post);
    println(arr[2]);
    println(first_el);
    println(second_el);

    // 11. StaticLet persistent state
    println(next_id());
    println(next_id());

    // 12. Label / Goto with Defer unwinding
    int g_acc = 0;
    {
        defer { g_acc += 5; }
        g_acc += 1;
        goto done_lbl;
        g_acc += 100;
    }
done_lbl:
    println(g_acc);

    // 13. Typed scoped enum (size 1, Tok.T_PLUS in switch)
    println(sizeof(enum Tok));
    enum Tok tk = Tok.T_PLUS;
    switch (tk) {
        case Tok.T_PLUS: println(101); break;
        case Tok.T_MINUS: println(202); break;
        default: println(0); break;
    }

    // 14. Realloc, MemMove (overlapping), MemCmp
    char *buf = (char *)realloc_i(NULL, 16);
    buf[0] = 'a'; buf[1] = 'b'; buf[2] = 'c'; buf[3] = 'd'; buf[4] = '\0';
    memmove_i(buf + 1, buf, 3);
    println((int)buf[1]);
    println(memcmp_i(buf, "aabc", 4));
    free_i(buf);

    // 15. Phase-2 typed rewrite on Let
    int magic = 777;
    println(magic);

    return 0;
}
EOF

cat > "$TMP_DIR/pml_c_like.expected" << 'EOF'
177
hello_macro
178
0
1
1
42
42
0
2
27
13
30
314
5
99
0
8
6
4
5
493
65
66
121
14
1
12
2
3
4
2
12
11
12
6
1
101
97
0
888
EOF

# Run pml_c_like_suite with -I and -D flags (determinism, verify-hir, -O0, -O2, --interp)
if "$PIRBOOT" "$TMP_DIR/pml_c_like.pml" "$TMP_DIR/pml_c_like.src" -I "$TMP_DIR/c_inc" -D EXTRA_FLAG=7 --target="$TARGET" -o "$TMP_DIR/pml_c_like.pir" 2>"$TMP_DIR/pml_c_like.err" && \
   "$PIRBOOT" "$TMP_DIR/pml_c_like.pml" "$TMP_DIR/pml_c_like.src" -I "$TMP_DIR/c_inc" -D EXTRA_FLAG=7 --target="$TARGET" -o "$TMP_DIR/pml_c_like_det.pir" && \
   diff -u "$TMP_DIR/pml_c_like.pir" "$TMP_DIR/pml_c_like_det.pir" && \
   "$PIRC" --verify-hir "$TMP_DIR/pml_c_like.pir" 2>"$TMP_DIR/pml_c_like_v.err" && \
   "$PIRC" -O0 -c "$TMP_DIR/pml_c_like.pir" -o "$TMP_DIR/pml_c_like_o0.o" && \
   cc "$TMP_DIR/pml_c_like_o0.o" -o "$TMP_DIR/pml_c_like_o0" -lm && \
   "$TMP_DIR/pml_c_like_o0" > "$TMP_DIR/pml_c_like_o0.out" && \
   "$PIRC" -O2 -c "$TMP_DIR/pml_c_like.pir" -o "$TMP_DIR/pml_c_like_o2.o" && \
   cc "$TMP_DIR/pml_c_like_o2.o" -o "$TMP_DIR/pml_c_like_o2" -lm && \
   "$TMP_DIR/pml_c_like_o2" > "$TMP_DIR/pml_c_like_o2.out" && \
   "$PIRC" --interp -O2 "$TMP_DIR/pml_c_like.pir" > "$TMP_DIR/pml_c_like_interp.out" && \
   diff -u "$TMP_DIR/pml_c_like.expected" "$TMP_DIR/pml_c_like_o0.out" && \
   diff -u "$TMP_DIR/pml_c_like.expected" "$TMP_DIR/pml_c_like_o2.out" && \
   diff -u "$TMP_DIR/pml_c_like.expected" "$TMP_DIR/pml_c_like_interp.out"; then
    echo "  PASS [pml_c_like_suite]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [pml_c_like_suite]"
    cat "$TMP_DIR/pml_c_like.err" "$TMP_DIR/pml_c_like_v.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# I12. Classic Pascal-like suite:
#   - string_repr = Pascal (256-byte ShortString: Len, 1-based indexing, concat, cmp, switch, global, print)
#   - preprocess = Pascal ({$I}, {$DEFINE}, {$IFDEF}/{$ELSE}/{$ENDIF})
#   - overlapping variant records via anonymous embedded UnionTy + With accessing anonymous fields
#   - classic Pascal label / goto + StaticLet typed local const
cat > "$TMP_DIR/pas_helper.inc" << 'EOF'
function AddOne(x: integer): integer;
begin
    AddOne := x + 1;
end;
EOF

cat > "$TMP_DIR/pml_pascal_classic.pml" << 'EOF'
language "pascal-classic"

policy
  case_sensitive   = false
  string_repr      = Pascal
  array_base       = Explicit
  auto_deref_field = true

lexer
  layout        = Free
  preprocess    = Pascal
  line_comment  = "//"
  block_comment = "{" .. "}"
  block_comment = "(*" .. "*)"
  ident         = /[A-Za-z_][A-Za-z0-9_]*/
  int_lit       = /[0-9]+/
  string_lit    = '\'' escape_pascal '\''
  keywords      = "program" "type" "record" "case" "of" "var" "const" "static"
                  "function" "procedure" "begin" "end" "if" "then" "else"
                  "with" "do" "goto" "label" "sizeof" "length" "println"

types
  | "integer" -> Int(32, Signed)
  | "u32"     -> Int(32, Unsigned)
  | "char"    -> Int(8, Unsigned)
  | "boolean" -> Bool
  | "string"  -> String

operators expr atom = expr_atom
  | 11 postfix : "(" args:(expr sep ",") ")" -> Call(lhs, args)
               | "." f:ident                 -> Field(lhs, f)
               | "[" i:expr "]"              -> Index(lhs, i)
  |  9 left    : "+" -> BinOp(Add, lhs, rhs)
               | "-" -> BinOp(Sub, lhs, rhs)
  |  7 non     : "=" -> BinOp(Eq, lhs, rhs)
               | "<" -> BinOp(Lt, lhs, rhs)

grammar start = prog

prog =
  | "program" ident ";" ds:decl* main:compound "." EOF
    -> Module([
         ..ds,
         Func("main", [], Int(32, Signed), Block([main, Return(LitInt(0))]), C, Export)
       ])

ty =
  | t:type_keyword -> t
  | id:ident -> Named(id)

decl =
  | "type" ts:tdef+ -> ts
  | "var" vs:gvar+ -> vs
  | fn:fdef -> fn

tdef =
  | name:ident "=" "record" fs:fitem+ "end" ";" -> TypeStruct(name, fs, false, None)

fitem =
  | "case" tag:ident ":" t:ty "of" arms:varm+ -> [FieldDecl(tag, t), FieldDecl("", UnionTy(arms))]
  | n:ident ":" t:ty ";" -> FieldDecl(n, t)

varm =
  | int_lit ":" "(" n:ident ":" t:ty ")" ";" -> FieldDecl(n, t)

gvar =
  | n:ident ":" t:ty "=" v:expr ";" -> Global(n, t, v, false, Private)
  | n:ident ":" t:ty ";" -> Global(n, t, None, false, Private)

fdef =
  | "function" n:ident "(" ps:(param sep ";") ")" ":" ret:ty ";" ls:lvar* b:compound ";"
    -> Func(n, ps, ret, Block([Let(n, ret, None), ..ls, b, Return(Ident(n))]), Internal, Private)

param = n:ident ":" t:ty -> Param(n, t, ByVal)

lvar =
  | "static" n:ident ":" t:ty "=" v:expr ";" -> StaticLet(n, t, v)
  | "var" n:ident ":" t:ty ";" -> Let(n, t, None)
  | "label" int_lit ";" -> Nop

compound = "begin" ss:(stmt sep ";" trailing) "end" -> Block(ss)

stmt =
  | b:compound -> b
  | "with" e:expr "do" b:stmt -> With(e, b)
  | "if" c:expr "then" t:stmt "else" e:stmt -> If(c, t, e)
  | "if" c:expr "then" t:stmt -> If(c, t, Nop)
  | "case" e:expr "of" arms:carm+ "else" d:stmt "end" -> Switch(e, arms, d)
  | "goto" lbl:int_lit -> Goto(concat("L_", lbl))
  | "println" "(" e:expr ")" -> ExprStmt(Intrinsic(Println, [e]))
  | lbl:int_lit ":" s:stmt -> Block([Label(concat("L_", lbl)), s])
  | lhs:expr ":=" rhs:expr -> Assign(lhs, rhs)
  | e:expr -> ExprStmt(e)

carm = v:expr ":" b:stmt ";" -> CaseArm([CaseVal(v)], b)

expr_atom =
  | "sizeof" "(" t:ty ")" -> SizeOf(t)
  | "length" "(" e:expr ")" -> Intrinsic(Len, [e])
  | "(" e:expr ")" -> e
  | n:int_lit -> LitInt(n)
  | s:string_lit -> LitStr(s)
  | id:ident -> Ident(id)
EOF

cat > "$TMP_DIR/pml_pascal_classic.src" << 'EOF'
program ClassicTest;

{$DEFINE USE_EXTRA}
(* {$DEFINE SHOULD_NOT_DEFINE} *)
{$I pas_helper.inc}

type
  TVal = record
    tag: integer;
    case kind: integer of
      0: (ival: integer);
      1: (uval: u32);
  end;

var
  greeting: string = 'Hi';
  rec: TVal;

function BumpStatic(x: integer): integer;
  static acc: integer = 50;
begin
  acc := acc + x;
  BumpStatic := acc;
end;

begin
  println(greeting);
  println(length(greeting));
  greeting := greeting + '!';
  println(greeting);
  println(length(greeting));
  println(greeting[1]);
  if greeting = 'Hi!' then println(1) else println(0);
  if 'Abc' < 'Abd' then println(1) else println(0);

  case greeting of
    'No': println(0);
    'Hi!': println(77);
  else
    println(99)
  end;

  // Overlapping variant record: 4 + 4 + max(4,4) = 12 bytes
  println(sizeof(TVal));
  with rec do begin
    tag := 1;
    ival := 12345;
  end;
  println(rec.uval);

  // Pascal preprocess + static local + classic label/goto
  {$IFDEF USE_EXTRA}
  println(AddOne(40));
  {$ELSE}
  println(0);
  {$ENDIF}
  {$IFDEF SHOULD_NOT_DEFINE}
  println(999);
  {$ELSE}
  println(1);
  {$ENDIF}
  println(BumpStatic(5));
  println(BumpStatic(7));

  goto 99;
  println(999);
99:
  println(100);
end.
EOF

cat > "$TMP_DIR/pml_pascal_classic.expected" << 'EOF'
Hi
2
Hi!
3
72
1
1
77
12
12345
41
1
55
62
100
EOF

check_pir_and_run "pml_pascal_classic_suite" "$TMP_DIR/pml_pascal_classic.pml" \
    "$TMP_DIR/pml_pascal_classic.src" "$TMP_DIR/pml_pascal_classic.expected" 0 1

# I13. Multi-file `type_name` propagation across compilation units + Intrinsic(Exit, [0])
cat > "$TMP_DIR/c_multi_types.src" << 'EOF'
typedef struct Pair {
    int a;
    int b;
} Pair;
typedef int Num;
EOF
cat > "$TMP_DIR/c_multi_main.src" << 'EOF'
int main() {
    Pair p = (Pair){ .a = (Num)15, .b = (Num)27 };
    Pair *pp = &p;
    println(pp->a + pp->b);
    return 0;
}
EOF
cat > "$TMP_DIR/c_multi.expected" << 'EOF'
42
EOF
if "$PIRBOOT" "$TMP_DIR/pml_c_like.pml" "$TMP_DIR/c_multi_types.src" "$TMP_DIR/c_multi_main.src" \
     --target="$TARGET" -o "$TMP_DIR/c_multi.pir" 2>"$TMP_DIR/c_multi.err" && \
   "$PIRC" --verify-hir "$TMP_DIR/c_multi.pir" && \
   "$PIRC" --interp -O2 "$TMP_DIR/c_multi.pir" > "$TMP_DIR/c_multi.out" && \
   diff -u "$TMP_DIR/c_multi.expected" "$TMP_DIR/c_multi.out"; then
    echo "  PASS [pml_multifile_typename]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [pml_multifile_typename]"
    cat "$TMP_DIR/c_multi.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# K1. Regression (Issue 02): floating-point global & const expressions + non-constant rejection
cat > "$TMP_DIR/audit_k1_float_glob.src" << 'EOF'
global g64: f64 = 1.5 + 2.5;
global g32: f32 = (7.0 as f32) - (3.5 as f32);
global gmul: f64 = 1.5 * 4.0 + 1.0;
fn main() -> i32 {
    let l64: f64 = 1.5 + 2.5;
    let l32: f32 = (7.0 as f32) - (3.5 as f32);
    let lmul: f64 = 1.5 * 4.0 + 1.0;
    println(g64 as i32, ",", l64 as i32);
    println((g32 * (2.0 as f32)) as i32, ",", (l32 * (2.0 as f32)) as i32);
    println(gmul as i32, ",", lmul as i32);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_k1_float_glob.expected" << 'EOF'
4,4
7,7
7,7
EOF
check_pir_and_run "audit_k1_float_globals" "$ROOT/tests/pirboot/pml_power.pml" \
    "$TMP_DIR/audit_k1_float_glob.src" "$TMP_DIR/audit_k1_float_glob.expected" 0 1

cat > "$TMP_DIR/audit_k1_float_bad.src" << 'EOF'
fn get_f() -> f64 { return 1.5; }
global g_bad: f64 = get_f() + 1.0;
fn main() -> i32 { return 0; }
EOF
if "$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_k1_float_bad.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_k1_float_bad.pir" 2>"$TMP_DIR/audit_k1_float_bad.err"; then
    echo "  FAIL [audit_k1_float_nonconst_reject]: expected non-constant float global to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_k1_float_nonconst_reject]"
    PASS=$((PASS + 1))
fi

# K2. Regression (Issue 03): policy- and width-aware integer constant folding
cat > "$TMP_DIR/audit_k2_const_policy.src" << 'EOF'
global g_and: i32 = 6 && 3;
global g_or: i32 = 4 || 2;
global g_shl: i32 = (1 as i32) << (32 as i32);
global g_shl31: i32 = (1 as i32) << (31 as i32);
global g_shl64: i64 = (1 as i64) << (32 as i64);
fn main() -> i32 {
    let l_and: i32 = 6 && 3;
    let l_or: i32 = 4 || 2;
    let l_shl: i32 = (1 as i32) << (32 as i32);
    let l_shl31: i32 = (1 as i32) << (31 as i32);
    let l_shl64: i64 = (1 as i64) << (32 as i64);
    println(g_and, ",", l_and);
    println(g_or, ",", l_or);
    println(g_shl, ",", l_shl);
    println(g_shl31 == l_shl31);
    println(g_shl64 == l_shl64);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_k2_const_policy.expected" << 'EOF'
2,2
6,6
1,1
True
True
EOF
check_pir_and_run "audit_k2_const_policy_strict" "$ROOT/tests/pirboot/pml_power.pml" \
    "$TMP_DIR/audit_k2_const_policy.src" "$TMP_DIR/audit_k2_const_policy.expected" 0 1

# K3. Regression (Issue 04): defer lexical binding under shadowing (return, break, mutation)
cat > "$TMP_DIR/audit_k3_defer_shadow.src" << 'EOF'
fn test_return() -> i32 {
    let x: i32 = 7;
    defer println(x);
    if true {
        let x: i32 = 9;
        println(x);
        return 0;
    }
    return 0;
}
fn test_mutate() -> i32 {
    let x: i32 = 7;
    defer println(x);
    x = 12;
    if true {
        let x: i32 = 99;
        println(x);
        return 0;
    }
    return 0;
}
fn test_break() -> i32 {
    let i: i32 = 0;
    while i < 1 {
        let x: i32 = 21;
        defer println(x);
        x = 22;
        if true {
            let x: i32 = 33;
            println(x);
            break;
        }
        i = i + 1;
    }
    return 0;
}
fn test_same_scope_shadow() -> i32 {
    let x: i32 = 55;
    defer println(x);
    let x: i32 = 66;
    println(x);
    return 0;
}
fn main() -> i32 {
    test_return();
    test_mutate();
    test_break();
    test_same_scope_shadow();
    return 0;
}
EOF
cat > "$TMP_DIR/audit_k3_defer_shadow.expected" << 'EOF'
9
7
99
12
33
22
66
55
EOF
check_pir_and_run "audit_k3_defer_shadowing" "$ROOT/tests/pirboot/pml_power.pml" \
    "$TMP_DIR/audit_k3_defer_shadow.src" "$TMP_DIR/audit_k3_defer_shadow.expected" 0 1

# K4. Regression (Issue 05 & Issue 08): C preprocessor unsigned #if/#elif and macro alias rescan
cp "$ROOT/tests/pirboot/pml_power_inc.pml" "$TMP_DIR/pml_power_inc.pml"
awk '
    /^lexer$/ { print; print "  preprocess = C"; next }
    { print }
' "$ROOT/tests/pirboot/pml_power.pml" > "$TMP_DIR/audit_k4_preproc.pml"

cat > "$TMP_DIR/audit_k4_if_unsigned.src" << 'EOF'
#if -1 < 1U // defined(NONEXISTENT) should be ignored in comment
#define R1 7
#else
#define R1 42
#endif

#if -1 < 1
#define R2 10
#else
#define R2 99
#endif

#if -1 < 0U
#define R3 1
#elif -2 < 1U
#define R3 2
#elif 2U > 1
#define R3 3
#else
#define R3 4
#endif

#if (-1 >> 1) < 0 && !((-1U >> 1) < 0)
#define R4 1
#else
#define R4 0
#endif

#if (1 ? -1 : 1U) < 0
#define R5 0
#else
#define R5 1
#endif

fn main() -> i32 {
    println(R1, ",", R2, ",", R3, ",", R4, ",", R5);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_k4_if_unsigned.expected" << 'EOF'
42,10,3,1,1
EOF
check_pir_and_run "audit_k4_preproc_unsigned_if" "$TMP_DIR/audit_k4_preproc.pml" \
    "$TMP_DIR/audit_k4_if_unsigned.src" "$TMP_DIR/audit_k4_if_unsigned.expected" 0 1

# Cross-check #if/#elif branch selection against host C preprocessor
if cc -E -P -x c "$TMP_DIR/audit_k4_if_unsigned.src" 2>/dev/null | grep -q '42, ",", 10, ",", 3, ",", 1, ",", 1'; then
    echo "  PASS [audit_k4_preproc_matches_cc]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [audit_k4_preproc_matches_cc]: cc -E -P disagreed with expected values"
    FAIL=$((FAIL + 1))
fi

cat > "$TMP_DIR/audit_k4_macro_rescan.src" << 'EOF'
#define ADD(a,b) ((a)+(b))
#define SUM ADD
#define CHAIN1 SUM
#define CHAIN2 CHAIN1
#define GET_ADD() ADD
#define SELF SELF
#define REC(x) REC(x)

fn SELF() -> i32 { return 5; }
fn REC(x: i32) -> i32 { return x + 1; }

fn main() -> i32 {
    let a: i32 = ADD(20, 22);
    let b: i32 = SUM /* comment */ (40, 2);
    let c: i32 = CHAIN2(30, 12);
    let d: i32 = SUM(SUM(10, 11), 21);
    let e: i32 = GET_ADD()(19, 23);
    let f: i32 = SELF();
    let g: i32 = REC(41);
    println(a, ",", b, ",", c, ",", d, ",", e, ",", f, ",", g);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_k4_macro_rescan.expected" << 'EOF'
42,42,42,42,42,5,42
EOF
check_pir_and_run "audit_k4_macro_alias_rescan" "$TMP_DIR/audit_k4_preproc.pml" \
    "$TMP_DIR/audit_k4_macro_rescan.src" "$TMP_DIR/audit_k4_macro_rescan.expected" 0 1

# K5. Regression (Issue 06): float compound remainder + single lvalue eval + unsupported op rejection
awk '
    /^stmt =$/ {
        print
        print "  | x:expr \"%=\" y:expr \";\" -> ExprStmt(CompoundAssign(Rem, x, y))"
        print "  | x:expr \"&=\" y:expr \";\" -> ExprStmt(CompoundAssign(BitAnd, x, y))"
        next
    }
    { print }
' "$ROOT/tests/pirboot/pml_power.pml" > "$TMP_DIR/audit_k5_compound.pml"

cat > "$TMP_DIR/audit_k5_compound.src" << 'EOF'
global hits: i32 = 0;
fn pick_idx() -> i32 {
    hits = hits + 1;
    return 0;
}
fn main() -> i32 {
    let y: f64 = 7.0;
    y %= 2.0;
    let arr: [2]f64 = [9.5, 0.0];
    arr[pick_idx()] %= 3.0;
    println(y as i32, ",", (arr[0] * 2.0) as i32, ",", hits);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_k5_compound.expected" << 'EOF'
1,1,1
EOF
check_pir_and_run "audit_k5_float_compound_rem" "$TMP_DIR/audit_k5_compound.pml" \
    "$TMP_DIR/audit_k5_compound.src" "$TMP_DIR/audit_k5_compound.expected" 0 1

cat > "$TMP_DIR/audit_k5_compound_bad.src" << 'EOF'
fn main() -> i32 {
    let y: f64 = 7.0;
    y &= 2.0;
    return 0;
}
EOF
if "$PIRBOOT" "$TMP_DIR/audit_k5_compound.pml" "$TMP_DIR/audit_k5_compound_bad.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_k5_compound_bad.pir" 2>"$TMP_DIR/audit_k5_compound_bad.err"; then
    echo "  FAIL [audit_k5_float_compound_bad_reject]: expected float &= to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_k5_float_compound_bad_reject]"
    PASS=$((PASS + 1))
fi

# K6. Regression (Issue 07): long namespace + symbol names (>260 chars) must not truncate or collide
cat > "$TMP_DIR/audit_k6_long_ns.pml" << 'EOF'
language "LongNsTest"
policy
  case_sensitive = true
lexer
  layout = Free
  keywords = "ns" "fn" "return"
grammar start = prog
prog = decls:ns_decl* -> Module(decls)
ns_decl =
  | "ns" name:ident "{" fns:fn_decl* "}" -> Namespace(name, [], fns)
  | f:fn_decl -> f
fn_decl =
  | "fn" name:ident "(" ")" "{" "return" v:int_lit ";" "}" -> Func(name, [], Int(32, Signed), Block([Return(LitInt(v))]), C, Export)
  | "fn" name:ident "(" ")" "=" a:ident "." b:ident "+" c:ident "." d:ident ";" ->
      Func(name, [], Int(32, Signed), Block([
        ExprStmt(Intrinsic(Println, [BinOp(Add, Call(Qual(a, b), []), Call(Qual(c, d), []))])),
        Return(LitInt(0))
      ]), C, Export)
EOF
LONG_NS="LongNamespacePrefix_0123456789_0123456789_0123456789_0123456789_0123456789_0123456789_0123456789_0123456789_0123456789_0123456789_0123456789"
LONG_FN="VeryLongFunctionIdentifier_abcdefghijklmnopqrstuvwxyz_abcdefghijklmnopqrstuvwxyz_abcdefghijklmnopqrstuvwxyz_abcdefghijklmnopqrstuvwxyz_tail"
cat > "$TMP_DIR/audit_k6_long_ns.src" << EOF
ns ${LONG_NS} {
    fn ${LONG_FN}_ALPHA() { return 19; }
    fn ${LONG_FN}_BETA() { return 23; }
}
fn main() = ${LONG_NS}.${LONG_FN}_ALPHA + ${LONG_NS}.${LONG_FN}_BETA;
EOF
cat > "$TMP_DIR/audit_k6_long_ns.expected" << 'EOF'
42
EOF
check_pir_and_run "audit_k6_long_mangled_names" "$TMP_DIR/audit_k6_long_ns.pml" \
    "$TMP_DIR/audit_k6_long_ns.src" "$TMP_DIR/audit_k6_long_ns.expected" 0 1

# L1. Regression (3P-04, 3P-09, Boot #3): overflow policy, wrapping ops, wrapping div/rem, >64-bit guard
cat > "$TMP_DIR/audit_l1_ovf_ok.src" << 'EOF'
global g_wrap_add: i32 = (2147483647 as i32) +% (1 as i32);
global g_ok_add: i32 = (100 as i32) + (23 as i32);
fn main() -> i32 {
    println(g_wrap_add);
    println(g_ok_add);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l1_ovf_ok.expected" << 'EOF'
-2147483648
123
EOF
check_pir_and_run "audit_l1_const_wrap_op_under_trap" "$ROOT/tests/pirboot/pml_power.pml" \
    "$TMP_DIR/audit_l1_ovf_ok.src" "$TMP_DIR/audit_l1_ovf_ok.expected" 0 1

for ovf_case in \
    "add:global g: i32 = (2147483647 as i32) + (1 as i32);" \
    "sub:global g: i32 = ((-2147483647 as i32) - (1 as i32)) - (1 as i32);" \
    "mul:global g: i32 = (100000 as i32) * (100000 as i32);" \
    "neg:global g: i32 = -((-2147483647 as i32) - (1 as i32));" \
    "div:global g: i32 = ((-2147483647 as i32) - (1 as i32)) / (-1 as i32);" \
    "rem:global g: i32 = ((-2147483647 as i32) - (1 as i32)) % (-1 as i32);"
do
    cname="${ovf_case%%:*}"
    cbody="${ovf_case#*:}"
    cat > "$TMP_DIR/audit_l1_bad_${cname}.src" << EOF
${cbody}
fn main() -> i32 { return 0; }
EOF
    if "$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_l1_bad_${cname}.src" \
         --target="$TARGET" -o "$TMP_DIR/audit_l1_bad_${cname}.pir" 2>"$TMP_DIR/audit_l1_bad_${cname}.err"; then
        echo "  FAIL [audit_l1_trap_reject_${cname}]: expected trapping overflow to fail"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [audit_l1_trap_reject_${cname}]"
        PASS=$((PASS + 1))
    fi
done

# Wrapping div/rem policy (3P-09): INT_MIN / -1 == INT_MIN, INT_MIN % -1 == 0 without host UB
awk '
    /int_div[[:space:]]*=[[:space:]]*Trap/ { print "  int_div = Wrap"; next }
    { print }
' "$ROOT/tests/pirboot/pml_power.pml" > "$TMP_DIR/audit_l1_divwrap.pml"
cat > "$TMP_DIR/audit_l1_divwrap.src" << 'EOF'
global g_div32: i32 = ((-2147483647 as i32) - (1 as i32)) / (-1 as i32);
global g_rem32: i32 = ((-2147483647 as i32) - (1 as i32)) % (-1 as i32);
fn main() -> i32 {
    println(g_div32, ",", g_rem32);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l1_divwrap.expected" << 'EOF'
-2147483648,0
EOF
check_pir_and_run "audit_l1_div_rem_wrap_policy" "$TMP_DIR/audit_l1_divwrap.pml" \
    "$TMP_DIR/audit_l1_divwrap.src" "$TMP_DIR/audit_l1_divwrap.expected" 0 1

# >64-bit i128 constant folding guard (Boot #3): must not trigger UBSan shift >= 64
cat > "$TMP_DIR/audit_l1_i128.pml" << 'EOF'
language "i128-guard"
policy
  case_sensitive = true
lexer
  layout = Free
  keywords = "global" "fn" "return" "as"
types
  | "i32"  -> Int(32, Signed)
  | "i128" -> Int(128, Signed)
  | "f64"  -> Float(64)
operators expr atom = atom
  | 12 postfix : "as" t:type_keyword -> Cast(t, lhs)
grammar start = unit
unit = ds:decl* -> Module(ds)
decl =
  | "global" n:ident ":" t:type_keyword "=" v:expr ";" -> Global(n, t, v, false)
  | "fn" "main" "(" ")" "{" "return" "0" ";" "}" -> Func("main", [], Int(32, Signed), Block([Return(LitInt(0))]), C, Export)
atom =
  | "(" e:expr ")" -> e
  | f:float_lit -> LitFloat(f)
  | i:int_lit -> LitInt(i)
EOF
cat > "$TMP_DIR/audit_l1_i128.src" << 'EOF'
global g: i128 = 1.5 as i128;
fn main() { return 0; }
EOF
if "$PIRBOOT" "$TMP_DIR/audit_l1_i128.pml" "$TMP_DIR/audit_l1_i128.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_l1_i128.pir" 2>"$TMP_DIR/audit_l1_i128.err"; then
    echo "  FAIL [audit_l1_i128_guard]: expected >64-bit float-to-i128 constant fold to fail cleanly"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_l1_i128_guard]"
    PASS=$((PASS + 1))
fi

# L2. Regression (3P-07, 3P-08, Boot #4): int->f32 double-rounding, bool(NaN), float/string ConstDecl
cat > "$TMP_DIR/audit_l2_f32_nan.src" << 'EOF'
global g_f32_cast: f32 = (18014399583223809 as i64) as f32;
global g_f32_impl: f32 = 18014399583223809;
global g_nan_bool: bool = (0.0 / 0.0) as bool;
global g_zero_bool: bool = 0.0 as bool;
global g_nz_bool: bool = (-0.5) as bool;
fn main() -> i32 {
    let x: i64 = 18014399583223809;
    let l_f32: f32 = x as f32;
    let z: f64 = 0.0;
    let l_nan_bool: bool = (z / z) as bool;
    println(bitcast(u32, g_f32_cast) == bitcast(u32, l_f32));
    println(bitcast(u32, g_f32_impl) == bitcast(u32, l_f32));
    println((g_f32_cast as f64) == 18014400656965632.0);
    println(g_nan_bool, ",", l_nan_bool, ",", g_zero_bool, ",", g_nz_bool);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l2_f32_nan.expected" << 'EOF'
True
True
True
True,True,False,True
EOF
check_pir_and_run "audit_l2_int_to_f32_and_bool_nan" "$ROOT/tests/pirboot/pml_power.pml" \
    "$TMP_DIR/audit_l2_f32_nan.src" "$TMP_DIR/audit_l2_f32_nan.expected" 0 1

# Boot #4: float ConstDecl must not be accepted as integer constant (0)
awk '
    /^decl =$/ {
        print
        print "  | \"const\" name:ident \":\" t:ty \"=\" v:expr \";\" -> ConstDecl(name, t, v)"
        next
    }
    /^  keywords       =/ { print; print "                   \"const\""; next }
    { print }
' "$ROOT/tests/pirboot/pml_power.pml" > "$TMP_DIR/audit_l2_const.pml"
cat > "$TMP_DIR/audit_l2_const_bad.src" << 'EOF'
const F_CONST: f64 = 3.5;
global bad_i: i32 = F_CONST;
fn main() -> i32 { return 0; }
EOF
if "$PIRBOOT" "$TMP_DIR/audit_l2_const.pml" "$TMP_DIR/audit_l2_const_bad.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_l2_const_bad.pir" 2>"$TMP_DIR/audit_l2_const_bad.err"; then
    echo "  FAIL [audit_l2_float_const_in_int_reject]: expected float ConstDecl in int global to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_l2_float_const_in_int_reject]"
    PASS=$((PASS + 1))
fi

# L3. Regression (3P-05, 3P-06, Boot #17): recursive const ptr resolution & rejecting non-const global inits
cat > "$TMP_DIR/audit_l3_const_ptr.src" << 'EOF'
struct Pair { a: i32, b: i32 }
struct Wrap { tag: i32, arr: [3]Pair }

global pairs: [2]Pair = [Pair { a: 10, b: 20 }, Pair { a: 30, b: 42 }];
global w: Wrap = Wrap { tag: 9, arr: [Pair { a: 1, b: 2 }, Pair { a: 3, b: 4 }, Pair { a: 77, b: 88 }] };
global mat: [2][3]i32 = [[1, 2, 3], [4, 5, 66]];

global p_pair1_b: *i32 = &pairs[1].b;
global p_wrap_arr2_a: *i32 = &w.arr[2].a;
global p_mat12: *i32 = &mat[1][2];
global p_deref_chain: *i32 = &((&pairs[1]).*).b;

fn main() -> i32 {
    println(p_pair1_b.*, ",", p_wrap_arr2_a.*, ",", p_mat12.*, ",", p_deref_chain.*);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l3_const_ptr.expected" << 'EOF'
42,77,66,42
EOF
check_pir_and_run "audit_l3_const_ptr_recursive" "$ROOT/tests/pirboot/pml_power.pml" \
    "$TMP_DIR/audit_l3_const_ptr.src" "$TMP_DIR/audit_l3_const_ptr.expected" 0 1

for bad_init in \
    "ptr:fn gp() -> *i32 { return null; } global g: *i32 = gp();" \
    "arr:fn ga() -> [2]i32 { return [1, 2]; } global g: [2]i32 = ga();" \
    "slicelen:fn gl() -> i32 { return 3; } global a: [3]i32 = [1, 2, 3]; global g: []i32 = slice(i32, &a[0], gl());" \
    "struct:struct S { x: i32 } fn gs() -> S { return S { x: 1 }; } global g: S = gs();"
do
    bname="${bad_init%%:*}"
    bbody="${bad_init#*:}"
    cat > "$TMP_DIR/audit_l3_bad_${bname}.src" << EOF
${bbody}
fn main() -> i32 { return 0; }
EOF
    if "$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_l3_bad_${bname}.src" \
         --target="$TARGET" -o "$TMP_DIR/audit_l3_bad_${bname}.pir" 2>"$TMP_DIR/audit_l3_bad_${bname}.err"; then
        echo "  FAIL [audit_l3_reject_nonconst_${bname}]: expected non-const global init to fail"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [audit_l3_reject_nonconst_${bname}]"
        PASS=$((PASS + 1))
    fi
done

# L4. Regression (Boot #1, Boot #2, Boot #12): non-32-bit enum coercion, u64 switch range, 32-bit libc ABI
cat > "$TMP_DIR/audit_l4_enum_abi.pml" << 'EOF'
language "enum-abi"
policy
  case_sensitive = true
  int_overflow   = Wrap
lexer
  layout = Free
  keywords = "enum" "fn" "let" "switch" "case" "default" "return" "println"
             "alloc" "realloc" "free" "memcmp" "len" "int2str" "str2int" "as"
types
  | "i8"   -> Int(8, Signed)
  | "u8"   -> Int(8, Unsigned)
  | "i32"  -> Int(32, Signed)
  | "i64"  -> Int(64, Signed)
  | "u64"  -> Int(64, Unsigned)
  | "ptr"  -> Ptr(Void)
  | "str"  -> String
operators expr atom = atom
  | 12 postfix : "as" t:ty -> Cast(t, lhs)
               | "." f:ident -> Field(lhs, f)
  | 11 prefix  : "-" -> UnOp(Neg, rhs)
  |  9 left    : "+" -> BinOp(Add, lhs, rhs)
grammar start = unit
unit = ds:decl* -> Module(ds)
decl =
  | "enum" n:ident ":" bt:ty "{" is:(eitem sep "," trailing) "}" -> TypeEnum(n, is, bt, true)
  | "fn" "main" "(" ")" "{" ss:stmt* "}" -> Func("main", [], Int(32, Signed), Block(ss), C, Export)
eitem = n:ident "=" v:expr -> EnumItem(n, v)
ty =
  | t:type_keyword -> t
  | id:ident -> Named(id)
stmt =
  | "let" n:ident ":" t:ty "=" v:expr ";" -> Let(n, t, v)
  | "switch" "(" e:expr ")" "{" arms:carm* def:("default" ":" stmt)? "}" -> Switch(e, arms, def ?? Nop)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
  | e:expr ";" -> ExprStmt(e)
carm =
  | "case" lo:expr ".." hi:expr ":" s:stmt -> CaseArm([CaseRange(lo, hi)], s)
  | "case" v:expr ":" s:stmt -> CaseArm([CaseVal(v)], s)
atom =
  | "alloc" "(" n:expr ")" -> Intrinsic(Alloc, [n])
  | "realloc" "(" p:expr "," n:expr ")" -> Intrinsic(Realloc, [p, n])
  | "free" "(" p:expr ")" -> Intrinsic(Free, [p])
  | "memcmp" "(" a:expr "," b:expr "," n:expr ")" -> Intrinsic(MemCmp, [a, b, n])
  | "len" "(" s:expr ")" -> Intrinsic(Len, [s])
  | "int2str" "(" v:expr ")" -> Intrinsic(IntToStr, [v])
  | "str2int" "(" s:expr ")" -> Intrinsic(StrToInt, [s])
  | "(" e:expr ")" -> e
  | n:int_lit -> LitInt(n)
  | s:string_lit -> LitStr(s)
  | id:ident -> Ident(id)
EOF
cat > "$TMP_DIR/audit_l4_enum_abi.src" << 'EOF'
enum Small : u8 { A = 1, B = 200 }
enum Signed8 : i8 { NEG = -5, POS = 7 }
enum Big : u64 { LO = 1, HI = 18446744073709551610 }

fn main() {
    let s: Small = Small.B;
    let s64: i64 = s as i64;
    let sn: Signed8 = Signed8.NEG;
    let sn64: i64 = sn as i64;
    let sp: ptr = s as ptr;
    let sb: Small = sp as Small;
    let b: Big = Big.HI;
    println(s64);
    println(sn64);
    println(sb as i32);
    switch (b) {
        case 0..10: println(1);
        case 9223372036854775808..18446744073709551615: println(99);
        default: println(0);
    }
    switch (sn) {
        case -5: println(55);
        default: println(0);
    }
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l4_enum_abi.expected" << 'EOF'
200
-5
200
99
55
EOF
check_pir_and_run "audit_l4_enum_coercion_and_u64_switch" "$TMP_DIR/audit_l4_enum_abi.pml" \
    "$TMP_DIR/audit_l4_enum_abi.src" "$TMP_DIR/audit_l4_enum_abi.expected" 0 1

# Non-constant switch case must be rejected (Boot #12)
cat > "$TMP_DIR/audit_l4_bad_switch.src" << 'EOF'
fn main() {
    let x: i32 = 1;
    let k: i32 = 1;
    switch (x) {
        case k: println(1);
        default: println(0);
    }
    return 0;
}
EOF
if "$PIRBOOT" "$TMP_DIR/audit_l4_enum_abi.pml" "$TMP_DIR/audit_l4_bad_switch.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_l4_bad_switch.pir" 2>"$TMP_DIR/audit_l4_bad_switch.err"; then
    echo "  FAIL [audit_l4_nonconst_switch_reject]: expected non-constant switch case to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_l4_nonconst_switch_reject]"
    PASS=$((PASS + 1))
fi

# 32-bit target libc extern ABI check (Boot #2): iptr for size_t & @strtoll instead of @strtol
cat > "$TMP_DIR/audit_l4_abi32.src" << 'EOF'
fn main() {
    let p: ptr = alloc(16);
    let p2: ptr = realloc(p, 32);
    let c: i32 = memcmp(p2, p2, 4);
    let n: i64 = len("hello");
    let st: str = int2str(42);
    let v: i64 = str2int("12345");
    free(p2);
    free(st as ptr);
    println(c);
    println(n + v);
    return 0;
}
EOF
if "$PIRBOOT" "$TMP_DIR/audit_l4_enum_abi.pml" "$TMP_DIR/audit_l4_abi32.src" \
     --target=i386-unknown-linux-gnu -o "$TMP_DIR/audit_l4_abi32.pir" 2>"$TMP_DIR/audit_l4_abi32.err" && \
   "$PIRC" --verify-hir "$TMP_DIR/audit_l4_abi32.pir" && \
   grep -q '@malloc (%n: iptr)' "$TMP_DIR/audit_l4_abi32.pir" && \
   grep -q '@realloc (%p: ptr, %n: iptr)' "$TMP_DIR/audit_l4_abi32.pir" && \
   grep -q '@strlen (%s: ptr) : iptr' "$TMP_DIR/audit_l4_abi32.pir" && \
   grep -q '@memcmp (%a: ptr, %b: ptr, %n: iptr)' "$TMP_DIR/audit_l4_abi32.pir" && \
   grep -q '@snprintf (%b: ptr, %n: iptr' "$TMP_DIR/audit_l4_abi32.pir" && \
   grep -q '@strtoll ' "$TMP_DIR/audit_l4_abi32.pir" && \
   ! grep -q '@strtol ' "$TMP_DIR/audit_l4_abi32.pir"; then
    echo "  PASS [audit_l4_32bit_libc_abi]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [audit_l4_32bit_libc_abi]"
    cat "$TMP_DIR/audit_l4_abi32.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# L5. Regression (Boot #8): defer inside catch, outer defer not caught by inner catch, agg return before defer, fallthrough defer
cat > "$TMP_DIR/audit_l5_defer_unwind.src" << 'EOF'
struct Box { v: i32 }

fn test_agg_return_before_defer() -> Box {
    let b: Box = Box { v: 10 };
    defer b.v = 999;
    return b;
}

fn test_catch_defer() -> i32 {
    try {
        throw 1;
    } catch ex {
        defer println(202);
        println(201);
    }
    return 0;
}

fn outer_helper() -> i32 {
    defer throw 77;
    try {
        return 0;
    } catch ex {
        println(9999);
    }
    return 1;
}

fn test_outer_defer_escapes_inner_catch() -> i32 {
    try {
        outer_helper();
    } catch ex {
        println(303);
    }
    return 0;
}

fn test_defer_nested_try(early: bool) -> i32 {
    defer try {
        throw 1;
    } catch ex_d {
        println(404);
    }
    try {
        if early {
            return 0;
        }
        throw 2;
    } catch ex_o {
        println(505);
    }
    return 1;
}

fn main() -> i32 {
    let r: Box = test_agg_return_before_defer();
    println(r.v);
    test_catch_defer();
    test_outer_defer_escapes_inner_catch();
    test_defer_nested_try(true);
    test_defer_nested_try(false);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l5_defer_unwind.expected" << 'EOF'
10
201
202
303
404
505
404
EOF
if "$PIRBOOT" "$ROOT/tests/pirboot/pml_power.pml" "$TMP_DIR/audit_l5_defer_unwind.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_l5_defer_unwind.pir" 2>"$TMP_DIR/audit_l5_defer_unwind.err" && \
   "$PIRC" --verify-hir "$TMP_DIR/audit_l5_defer_unwind.pir" && \
   "$PIRC" -O0 -c "$TMP_DIR/audit_l5_defer_unwind.pir" -o "$TMP_DIR/audit_l5_defer_unwind_o0.o" && \
   cc "$TMP_DIR/audit_l5_defer_unwind_o0.o" "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/audit_l5_defer_unwind_o0" -lm && \
   "$TMP_DIR/audit_l5_defer_unwind_o0" > "$TMP_DIR/audit_l5_defer_unwind_o0.out" && \
   "$PIRC" -O2 -c "$TMP_DIR/audit_l5_defer_unwind.pir" -o "$TMP_DIR/audit_l5_defer_unwind_o2.o" && \
   cc "$TMP_DIR/audit_l5_defer_unwind_o2.o" "$ROOT/runtime/pir_rt.c" -o "$TMP_DIR/audit_l5_defer_unwind_o2" -lm && \
   "$TMP_DIR/audit_l5_defer_unwind_o2" > "$TMP_DIR/audit_l5_defer_unwind_o2.out" && \
   "$PIRC" --interp -O2 "$TMP_DIR/audit_l5_defer_unwind.pir" > "$TMP_DIR/audit_l5_defer_unwind_interp.out" && \
   diff -u "$TMP_DIR/audit_l5_defer_unwind.expected" "$TMP_DIR/audit_l5_defer_unwind_o0.out" && \
   diff -u "$TMP_DIR/audit_l5_defer_unwind.expected" "$TMP_DIR/audit_l5_defer_unwind_o2.out" && \
   diff -u "$TMP_DIR/audit_l5_defer_unwind.expected" "$TMP_DIR/audit_l5_defer_unwind_interp.out"; then
    echo "  PASS [audit_l5_defer_catch_and_agg_return]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [audit_l5_defer_catch_and_agg_return]"
    cat "$TMP_DIR/audit_l5_defer_unwind.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# Fallthrough defer test using pml_c_like.pml
cat > "$TMP_DIR/audit_l5_ft_defer.src" << 'EOF'
int main() {
    int acc = 0;
    switch (0) {
        case 0:
            defer { acc += 10; }
            acc += 1;
            fallthrough;
        case 1:
            acc += 100;
            break;
        default:
            break;
    }
    println(acc);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l5_ft_defer.expected" << 'EOF'
111
EOF
check_pir_and_run "audit_l5_fallthrough_runs_defer" "$TMP_DIR/pml_c_like.pml" \
    "$TMP_DIR/audit_l5_ft_defer.src" "$TMP_DIR/audit_l5_ft_defer.expected" 0 1

# L6. Regression (Boot #9, #13, #14): ternary array decay, packed auto-deref align, STR_PASCAL slice/len/str2int
cat > "$TMP_DIR/audit_l6_ternary_decay.src" << 'EOF'
int main() {
    int a[] = { 10, 20 };
    int b[] = { 30, 40, 50 };
    int *p1 = 1 ? a : b;
    int *p2 = 0 ? a : b;
    println(p1[1]);
    println(p2[2]);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l6_ternary_decay.expected" << 'EOF'
20
50
EOF
check_pir_and_run "audit_l6_ternary_array_decay" "$TMP_DIR/pml_c_like.pml" \
    "$TMP_DIR/audit_l6_ternary_decay.src" "$TMP_DIR/audit_l6_ternary_decay.expected" 0 1

# Packed struct auto-deref alignment (Boot #13)
awk '
    /^decl =$/ {
        print
        print "  | \"packed\" \"struct\" name:ident \"{\" fs:(field_decl sep (\",\" | \";\") trailing) \"}\" -> TypeStruct(name=name, fields=fs, packed=true)"
        next
    }
    /^  keywords       =/ { print; print "                   \"packed\""; next }
    { print }
' "$ROOT/tests/pirboot/pml_power.pml" > "$TMP_DIR/audit_l6_packed.pml"
cat > "$TMP_DIR/audit_l6_packed.src" << 'EOF'
struct Target { x: i64, y: i64 }
packed struct Holder { tag: u8, tp: *Target }
fn main() -> i32 {
    let t: Target = Target { x: 111, y: 222 };
    let h: Holder = Holder { tag: 1 as u8, tp: &t };
    println(h.tp.x, ",", h.tp.y);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l6_packed.expected" << 'EOF'
111,222
EOF
check_pir_and_run "audit_l6_packed_autoderef_align" "$TMP_DIR/audit_l6_packed.pml" \
    "$TMP_DIR/audit_l6_packed.src" "$TMP_DIR/audit_l6_packed.expected" 0 1
if grep -q 'load.ptr .*, align 1' "$TMP_DIR/audit_l6_packed_autoderef_align.pir"; then
    echo "  PASS [audit_l6_packed_autoderef_align_ir]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [audit_l6_packed_autoderef_align_ir]: expected align 1 on packed ptr load"
    FAIL=$((FAIL + 1))
fi

# STR_PASCAL slice expr, TY_SLICE param coercion, IntToStr/StrToInt (Boot #14)
awk '
    /string_repr[[:space:]]*=[[:space:]]*Slice/ { print "  string_repr = Pascal"; next }
    { print }
' "$ROOT/tests/pirboot/pml_power.pml" > "$TMP_DIR/audit_l6_pascal_str.pml"
cat > "$TMP_DIR/audit_l6_pascal_str.src" << 'EOF'
fn sum_bytes(bs: []u8) -> i32 {
    let i: i32 = 0;
    let s: i32 = 0;
    while i < (len(bs) as i32) {
        s = s + (bs[i] as i32);
        i = i + 1;
    }
    return s;
}
fn main() -> i32 {
    let s: str = "ABCDE";
    let sub: []u8 = s[1..4];
    let num_s: str = int2str(1234);
    let back: i64 = str2int(num_s);
    println(len(s), ",", len(sub), ",", sum_bytes(sub), ",", sum_bytes(s), ",", back);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l6_pascal_str.expected" << 'EOF'
5,3,201,335,1234
EOF
check_pir_and_run "audit_l6_pascal_str_slice_and_conv" "$TMP_DIR/audit_l6_pascal_str.pml" \
    "$TMP_DIR/audit_l6_pascal_str.src" "$TMP_DIR/audit_l6_pascal_str.expected" 0 0

# L7. Regression (Boot #10, #11): rewrite lexical scoping (ns inner-over-outer, try/lambda/scoped-enum, anon With)
cat > "$TMP_DIR/audit_l7_scoping.pml" << 'EOF'
language "rewrite-scope"
policy
  case_sensitive = true
lexer
  layout = Free
  keywords = "ns" "fn" "let" "static" "const" "enum" "try" "catch" "throw"
             "with" "return" "println" "anon" "lambda"
types
  | "i32" -> Int(32, Signed)
  | "ptr" -> Ptr(Void)
operators expr atom = atom
  | 12 postfix : "(" args:(expr sep ",") ")" -> Call(lhs, args)
               | "." f:ident -> Field(lhs, f)
  |  9 left    : "+" -> BinOp(Add, lhs, rhs)
grammar start = unit
unit = ds:decl* -> Module(ds)
decl =
  | "ns" n:ident "{" ds:decl* "}" -> Namespace(n, [], ds)
  | "enum" n:ident "{" is:(eitem sep "," trailing) "}" -> TypeEnum(n, is, Int(32, Signed), true)
  | "const" n:ident "=" v:expr ";" -> ConstDecl(n, Int(32, Signed), v)
  | "fn" "main" "(" ")" b:block -> Func("main", [], Int(32, Signed), b, C, Export)
  | "fn" n:ident "(" ps:(param sep ",") ")" "->" rt:ty b:block -> Func(n, ps, rt, b, Internal, Private)
eitem = n:ident "=" v:expr -> EnumItem(n, v)
param = n:ident ":" t:ty -> Param(n, t, ByVal)
ty =
  | "anon" "{" fs:(fdecl sep "," trailing) "}" -> StructTy(fs, false)
  | "fn" "(" ps:(ty sep ",") ")" "->" rt:ty -> FuncTy(ps, rt, Internal)
  | t:type_keyword -> t
  | id:ident -> Named(id)
fdecl = n:ident ":" t:ty -> FieldDecl(n, t)
block = "{" ss:stmt* "}" -> Block(ss)
stmt =
  | "const" n:ident "=" v:expr ";" -> ConstDecl(n, Int(32, Signed), v)
  | "static" n:ident ":" t:ty "=" v:expr ";" -> StaticLet(n, t, v)
  | "let" n:ident ":" t:ty "=" v:expr ";" -> Let(n, t, v)
  | "let" n:ident "=" v:expr ";" -> Let(n, Infer, v)
  | "try" b:block "catch" ex:ident cb:block -> Try(b, ex, cb)
  | "throw" e:expr ";" -> Throw(e)
  | "with" e:expr b:block -> With(e, b)
  | "println" "(" e:expr ")" ";" -> ExprStmt(Intrinsic(Println, [e]))
  | "return" e:expr ";" -> Return(e)
  | b:block -> b
  | lhs:expr "=" rhs:expr ";" -> Assign(lhs, rhs)
  | e:expr ";" -> ExprStmt(e)
atom =
  | "lambda" "(" ps:(param sep ",") ")" "->" rt:ty b:block -> Lambda(ps, rt, b, Internal)
  | "anon" "{" fs:(finit sep "," trailing) "}" -> StructLit(StructTy([FieldDecl("x", Int(32, Signed)), FieldDecl("y", Int(32, Signed))], false), fs)
  | "(" e:expr ")" -> e
  | n:int_lit -> LitInt(n)
  | id:ident -> Ident(id)
finit = n:ident ":" v:expr -> FieldInit(n, v)
EOF
cat > "$TMP_DIR/audit_l7_scoping.src" << 'EOF'
ns M {
    enum Tag { x = 99 }
    const x = 10;

    fn test_ns() -> i32 {
        const y = 100;
        let r = 0;
        {
            let y = 7;
            r = y;
        }
        let f: fn(i32) -> i32 = lambda(x: i32) -> i32 { return x + 1; };
        static s: i32 = 50;
        let g: fn(i32) -> i32 = lambda(s: i32) -> i32 { return s + 2; };
        let caught: i32 = 0;
        try {
            throw 0;
        } catch s {
            caught = 1;
        }
        return r + f(20) + g(30) + x + caught + Tag.x;
    }

    fn main() {
        let a: anon { x: i32, y: i32 } = anon { x: 11, y: 22 };
        let sum: i32 = 0;
        with a {
            let fn_shadow: fn(i32) -> i32 = lambda(x: i32) -> i32 { return x; };
            let fn_const: fn(i32) -> i32 = lambda(z: i32) -> i32 { return x + z; };
            sum = x + y + fn_shadow(5) + fn_const(5);
        }
        println(test_ns());
        println(sum);
        return 0;
    }
}
EOF
cat > "$TMP_DIR/audit_l7_scoping.expected" << 'EOF'
170
53
EOF
check_pir_and_run "audit_l7_rewrite_scoping_and_anon_with" "$TMP_DIR/audit_l7_scoping.pml" \
    "$TMP_DIR/audit_l7_scoping.src" "$TMP_DIR/audit_l7_scoping.expected" 0 1

# L8. Regression (3P-10, 3P-11, 3P-12, Boot #5, #6, #7): C & Pascal preprocessor fixes
cat > "$TMP_DIR/audit_l8_preproc_c.src" << 'EOF'
#define ID(x) x
#define ON 1
#define ADD(a, b) ((a) + (b))
#define AFTER_COMMENT 77

#if defined /* note */ (ON) && defined /* note */ ON && defined(__LINE__) && defined(__FILE__)
#define D1 1
#else
#define D1 0
#endif

#ifdef __LINE__
#define D2 1
#else
#define D2 0
#endif

#if '\x41' == 65 && '\101' == 65 && '\n' == 10
#define D3 1
#else
#define D3 0
#endif

fn main() -> i32 {
    let X: i32 = 20;
#define X (1 + X)
    let r_hide: i32 = ID(X);
#undef X
    let r_c1: i32 = ADD(10 /* ) */, 5);
    let r_c2: i32 = ADD(10 /* , */, 6);
    let r_ml: i32 = ADD(
        19,
        23
    );
    /* multiline
       block comment */ let r_ac: i32 = AFTER_COMMENT;
    println(r_hide, ",", r_c1, ",", r_c2, ",", r_ml, ",", r_ac, ",", D1, ",", D2, ",", D3);
    return 0;
}
EOF
cat > "$TMP_DIR/audit_l8_preproc_c.expected" << 'EOF'
21,15,16,42,77,1,1,1
EOF
check_pir_and_run "audit_l8_preproc_c_hideset_comments_multiline" "$TMP_DIR/audit_k4_preproc.pml" \
    "$TMP_DIR/audit_l8_preproc_c.src" "$TMP_DIR/audit_l8_preproc_c.expected" 0 1

# Negative preprocessor #if tests: trailing token & unterminated char literal
cat > "$TMP_DIR/audit_l8_bad_trail.src" << 'EOF'
#if 1 2
#endif
fn main() -> i32 { return 0; }
EOF
if "$PIRBOOT" "$TMP_DIR/audit_k4_preproc.pml" "$TMP_DIR/audit_l8_bad_trail.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_l8_bad_trail.pir" 2>"$TMP_DIR/audit_l8_bad_trail.err"; then
    echo "  FAIL [audit_l8_preproc_if_trailing_reject]: expected '#if 1 2' to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_l8_preproc_if_trailing_reject]"
    PASS=$((PASS + 1))
fi

cat > "$TMP_DIR/audit_l8_bad_char.src" << 'EOF'
#if 'a == 97
#endif
fn main() -> i32 { return 0; }
EOF
if "$PIRBOOT" "$TMP_DIR/audit_k4_preproc.pml" "$TMP_DIR/audit_l8_bad_char.src" \
     --target="$TARGET" -o "$TMP_DIR/audit_l8_bad_char.pir" 2>"$TMP_DIR/audit_l8_bad_char.err"; then
    echo "  FAIL [audit_l8_preproc_if_bad_char_reject]: expected unterminated char in #if to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [audit_l8_preproc_if_bad_char_reject]"
    PASS=$((PASS + 1))
fi

# Pascal { ... } comment containing apostrophe must not swallow subsequent {$DEFINE}/{$IFDEF}
cat > "$TMP_DIR/audit_l8_pascal_comment.src" << 'EOF'
program CommentApos;
{ don't break on apostrophes in Pascal comments! }
{$DEFINE AFTER_APOS}
begin
{$IFDEF AFTER_APOS}
  println(42);
{$ELSE}
  println(0);
{$ENDIF}
end.
EOF
cat > "$TMP_DIR/audit_l8_pascal_comment.expected" << 'EOF'
42
EOF
check_pir_and_run "audit_l8_preproc_pascal_brace_comment" "$TMP_DIR/pml_pascal_classic.pml" \
    "$TMP_DIR/audit_l8_pascal_comment.src" "$TMP_DIR/audit_l8_pascal_comment.expected" 0 1

# L9. Regression (Group 5): bare-metal runtime vsnprintf/snprintf dynamic * width/precision and %s formatting
cat > "$TMP_DIR/audit_l9_bare_printf.c" << 'EOF'
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Test pir_rt_vformat directly with a freestanding-style wrapper */
static void test_putc(unsigned char c) { (void)c; }
static void test_halt(int c) __attribute__((noreturn));
static void test_halt(int c) { _Exit(c); }
unsigned char __heap_start[64];
unsigned char __heap_end[1];
void __pir_longjmp(void *buf, int val) __attribute__((noreturn));
void __pir_longjmp(void *buf, int val) { (void)buf; _Exit(val ? val : 1); }
#define PIR_RT_PUTC(c) test_putc((unsigned char)(c))
#define PIR_RT_EXIT(c) test_halt((int)(c))
#define putchar   bare_putchar
#define puts      bare_puts
#define vsnprintf bare_vsnprintf
#define snprintf  bare_snprintf
#define printf    bare_printf
#define exit      bare_exit
#define abort     bare_abort
#define malloc    bare_malloc
#define calloc    bare_calloc
#define realloc   bare_realloc
#define free      bare_free
#define memcpy    bare_memcpy
#define memmove   bare_memmove
#define memset    bare_memset
#define memcmp    bare_memcmp
#define strlen    bare_strlen
#define strcmp    bare_strcmp
#include "runtime/pir_rt_bare_common.h"
#undef putchar
#undef puts
#undef vsnprintf
#undef snprintf
#undef printf
#undef exit
#undef abort
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef memcpy
#undef memmove
#undef memset
#undef memcmp
#undef strlen
#undef strcmp

static int check_eq(const char *got, const char *want, const char *label) {
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "FAIL %s: got '%s', want '%s'\n", label, got, want);
        return 1;
    }
    return 0;
}

int main(void) {
    char buf[64];
    int fails = 0;
    /* Non-NUL-terminated 3-byte slice printed via %.*s */
    char *raw = (char *)malloc(3);
    raw[0] = 'A'; raw[1] = 'B'; raw[2] = 'C';
    bare_snprintf(buf, sizeof(buf), "[%.*s]", 3, raw);
    fails += check_eq(buf, "[ABC]", "%.*s non-NUL");
    free(raw);

    bare_snprintf(buf, sizeof(buf), "[%.*s]", 2, "hello");
    fails += check_eq(buf, "[he]", "%.*s trunc");

    bare_snprintf(buf, sizeof(buf), "[%.3s]", "abcdef");
    fails += check_eq(buf, "[abc]", "%.3s");

    bare_snprintf(buf, sizeof(buf), "[%*s]", 5, "hi");
    fails += check_eq(buf, "[   hi]", "%*s right");

    bare_snprintf(buf, sizeof(buf), "[%*s]", -5, "hi");
    fails += check_eq(buf, "[hi   ]", "%*s neg left");

    bare_snprintf(buf, sizeof(buf), "[%-5.3s]", "abcdef");
    fails += check_eq(buf, "[abc  ]", "%-5.3s");

    bare_snprintf(buf, sizeof(buf), "[%*.*s]", 6, 3, "abcdef");
    fails += check_eq(buf, "[   abc]", "%*.*s");

    bare_snprintf(buf, sizeof(buf), "[%.*s]", -1, "hi");
    fails += check_eq(buf, "[hi]", "%.*s neg prec");

    bare_snprintf(buf, sizeof(buf), "[%*d]", 4, 7);
    fails += check_eq(buf, "[   7]", "%*d");

    return fails ? 1 : 0;
}
EOF
if cc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined -I"$ROOT" \
     "$TMP_DIR/audit_l9_bare_printf.c" -o "$TMP_DIR/audit_l9_bare_printf" 2>"$TMP_DIR/audit_l9.err" && \
   "$TMP_DIR/audit_l9_bare_printf" 2>>"$TMP_DIR/audit_l9.err"; then
    echo "  PASS [audit_l9_bare_printf_width_prec]"
    PASS=$((PASS + 1))
else
    echo "  FAIL [audit_l9_bare_printf_width_prec]"
    cat "$TMP_DIR/audit_l9.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
fi

# M. Pure-PML Axial v0 Bootstrap (boot/axial.pml)
cat > "$TMP_DIR/axial_smoke.expected" << 'EOF'
lits 16711850 165 63 65536 1065353216
arith 4 251 255 0 255 127 -128 52 18581050405
hdr 2 3 1024
px 100 50 25 255 128
pid 100 -30
ast 9
bad_err 2
match 11 1 2 0 -1 2
ctrl 55 25 123 77 12
EOF
check_pir_and_run "axial_bootstrap_smoke" "$ROOT/boot/axial.pml" \
    "$ROOT/tests/pirboot/axial_bootstrap_smoke.axl" "$TMP_DIR/axial_smoke.expected" 0 1

cat > "$TMP_DIR/axial_multi.expected" << 'EOF'
multi 10 10 2 48 30 0 11 15
EOF
if ! "$PIRBOOT" "$ROOT/boot/axial.pml" \
        "$ROOT/tests/pirboot/axial_multi_lib.axl" \
        "$ROOT/tests/pirboot/axial_multi_main.axl" \
        --target="$TARGET" -o "$TMP_DIR/axial_multi1.pir" 2>"$TMP_DIR/axial_multi.err" || \
   ! "$PIRBOOT" "$ROOT/boot/axial.pml" \
        "$ROOT/tests/pirboot/axial_multi_lib.axl" \
        "$ROOT/tests/pirboot/axial_multi_main.axl" \
        --target="$TARGET" -o "$TMP_DIR/axial_multi2.pir" 2>>"$TMP_DIR/axial_multi.err" || \
   ! diff -u "$TMP_DIR/axial_multi1.pir" "$TMP_DIR/axial_multi2.pir" || \
   ! "$PIRC" --verify-hir "$TMP_DIR/axial_multi1.pir" 2>"$TMP_DIR/axial_multi_v.err"; then
    echo "  FAIL [axial_bootstrap_multi]: pirboot/verify failed"
    cat "$TMP_DIR/axial_multi.err" "$TMP_DIR/axial_multi_v.err" 2>/dev/null || true
    FAIL=$((FAIL + 1))
else
    "$PIRC" -O0 -c "$TMP_DIR/axial_multi1.pir" -o "$TMP_DIR/axial_multi_o0.o"
    cc "$TMP_DIR/axial_multi_o0.o" -o "$TMP_DIR/axial_multi_o0" -lm
    "$TMP_DIR/axial_multi_o0" > "$TMP_DIR/axial_multi_o0.out"
    "$PIRC" -O2 -c "$TMP_DIR/axial_multi1.pir" -o "$TMP_DIR/axial_multi_o2.o"
    cc "$TMP_DIR/axial_multi_o2.o" -o "$TMP_DIR/axial_multi_o2" -lm
    "$TMP_DIR/axial_multi_o2" > "$TMP_DIR/axial_multi_o2.out"
    "$PIRC" --interp -O2 "$TMP_DIR/axial_multi1.pir" > "$TMP_DIR/axial_multi_interp.out"
    if diff -u "$TMP_DIR/axial_multi.expected" "$TMP_DIR/axial_multi_o0.out" && \
       diff -u "$TMP_DIR/axial_multi.expected" "$TMP_DIR/axial_multi_o2.out" && \
       diff -u "$TMP_DIR/axial_multi.expected" "$TMP_DIR/axial_multi_interp.out"; then
        echo "  PASS [axial_bootstrap_multi]"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [axial_bootstrap_multi]: output mismatch"
        FAIL=$((FAIL + 1))
    fi
fi

# Negative check: chained comparisons must be rejected (non-associative level 3)
cat > "$TMP_DIR/axial_chained_cmp.axl" << 'EOF'
public routine main() -> i32 is
    if 1 < 2 < 3 then
        return 1;
    end if;
    return 0;
end routine;
EOF
if "$PIRBOOT" "$ROOT/boot/axial.pml" "$TMP_DIR/axial_chained_cmp.axl" \
     --target="$TARGET" -o "$TMP_DIR/axial_chained_cmp.pir" 2>"$TMP_DIR/axial_chained_cmp.err"; then
    echo "  FAIL [axial_chained_cmp_reject]: expected chained comparison to fail"
    FAIL=$((FAIL + 1))
else
    echo "  PASS [axial_chained_cmp_reject]"
    PASS=$((PASS + 1))
fi

# Negative checks: removed `.len` / `.ptr` attributes on Slice, String, Array must be rejected
for kind in slice_len slice_ptr str_len str_ptr arr_len; do
    case "$kind" in
        slice_len) BODY='variable a: Array[u8, 4] := default; variable s: Slice[u8] := a[0 .. 4]; return i32(s.len);' ;;
        slice_ptr) BODY='variable a: Array[u8, 4] := default; variable s: Slice[u8] := a[0 .. 4]; constant p := s.ptr; return i32(p[0]);' ;;
        str_len)   BODY='constant s: String := "hi"; return i32(s.len);' ;;
        str_ptr)   BODY='constant s: String := "hi"; constant p := s.ptr; return i32(p[0]);' ;;
        arr_len)   BODY='variable a: Array[u8, 4] := default; return i32(a.len);' ;;
    esac
    cat > "$TMP_DIR/axial_reject_${kind}.axl" << EOF
public routine main() -> i32 is
    $BODY
end routine;
EOF
    if "$PIRBOOT" "$ROOT/boot/axial.pml" "$TMP_DIR/axial_reject_${kind}.axl" \
         --target="$TARGET" -o "$TMP_DIR/axial_reject_${kind}.pir" 2>"$TMP_DIR/axial_reject_${kind}.err"; then
        echo "  FAIL [axial_reject_${kind}]: expected legacy attribute to fail"
        FAIL=$((FAIL + 1))
    else
        echo "  PASS [axial_reject_${kind}]"
        PASS=$((PASS + 1))
    fi
done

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
