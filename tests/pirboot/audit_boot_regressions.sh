#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Regression test suite for the 4 verified pirboot bug fixes:
#   7. ptr_bytes_for_target missing 16-bit & 32-bit target architectures
#   8. Unsigned 64-bit integer literals >= 2^63 mis-typed as signed i32/i64
#   9. TY_FUNC == TY_FUNC comparison truncating 64-bit function pointers to i32
#  10. Aggregate store ignoring packed source alignment & missing TY_ARRAY->TY_SLICE coercion

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${1:-$ROOT/build/pirc}"
PIRBOOT="${2:-$ROOT/build/pirboot}"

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

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/audit_boot_reg.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

pass() { PASS=$((PASS + 1)); echo "  PASS: $*"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $*"; }

# Shared minimal test language PML supporting packed structs, slices, arrays, fn pointers, u64
cat > "$TMP_DIR/reg.pml" << 'EOF'
language "reg-test"

policy
  case_sensitive = true
  int_overflow = Wrap
  string_repr = CStr
  implicit_zero_arg_call = false
  legacy_pascal_builtins = false

lexer
  line_comment = "//"
  int_lit = /0[xX][0-9A-Fa-f]+|[0-9]+/
  keywords = "fn" "let" "return" "struct" "packed" "null" "sizeof" "len" "println"

types
  | "void" -> Void
  | "bool" -> Bool
  | "u8"   -> Int(8, Unsigned)
  | "i32"  -> Int(32, Signed)
  | "i64"  -> Int(64, Signed)
  | "u64"  -> Int(64, Unsigned)
  | "ptr"  -> Ptr(Void)

operators expr atom = primary
  | 90 postfix : "[" idx:expr "]"          -> Index(lhs, idx)
  | 90 postfix : "." f:ident               -> Field(lhs, f)
  | 90 postfix : "(" args:(expr sep ",") ")" -> Call(lhs, args)
  | 70 left    : "/"                       -> BinOp(Div, lhs, rhs)
  | 60 left    : "+"                       -> BinOp(Add, lhs, rhs)
  | 50 left    : ">>"                      -> BinOp(Shr, lhs, rhs)
  | 40 left    : "<"                       -> BinOp(Lt, lhs, rhs)
  | 40 left    : ">"                       -> BinOp(Gt, lhs, rhs)
  | 35 left    : "=="                      -> BinOp(Eq, lhs, rhs)
  | 35 left    : "!="                      -> BinOp(Ne, lhs, rhs)

grammar start = module

module =
  | decls:decl* EOF -> Module(decls)

decl =
  | "packed" "struct" n:ident "{" fs:field_decl* "}" -> TypeStruct(n, fs, true, None)
  | "struct" n:ident "{" fs:field_decl* "}"          -> TypeStruct(n, fs, false, None)
  | "fn" n:ident "(" ps:(param sep ",") ")" ":" r:ty body:block
      -> Func(n, ps, r, body, C, Export)

field_decl =
  | n:ident ":" t:ty ";" -> FieldDecl(n, t)

param =
  | n:ident ":" t:ty -> Param(n, t, ByVal)

ty =
  | "fn" "(" ps:(ty sep ",") ")" ":" r:ty -> FuncTy(ps, r, C)
  | "[" n:int_lit "]" e:ty                -> Array(e, n)
  | "[" "]" e:ty                          -> Slice(e)
  | "*" e:ty                              -> Ptr(e)
  | t:type_keyword                        -> t
  | n:ident                               -> Named(n)

block =
  | "{" ss:stmt* "}" -> Block(ss)

stmt =
  | "let" n:ident ":" t:ty "=" e:expr ";" -> Let(n, t, e)
  | "let" n:ident "=" e:expr ";"          -> Let(n, Infer, e)
  | "return" e:expr ";"                   -> Return(e)
  | "println" "(" a:expr ")" ";"          -> ExprStmt(Intrinsic(Println, [a]))
  | l:expr "=" r:expr ";"                 -> Assign(l, r)
  | e:expr ";"                            -> ExprStmt(e)

primary =
  | "sizeof" "(" t:type_keyword ")"        -> SizeOf(t)
  | "sizeof" "(" e:expr ")"                -> SizeOf(e)
  | "len" "(" e:expr ")"                   -> Intrinsic(Len, [e])
  | "null"                                 -> LitNull
  | "[" es:(expr sep ",") "]"              -> ArrayLit(es)
  | n:ident "{" fs:(finit sep ",") "}"     -> StructLit(Named(n), fs)
  | "(" e:expr ")"                         -> e
  | v:int_lit                              -> LitInt(v)
  | n:ident                                -> Ident(n)

finit =
  | n:ident ":" e:expr -> FieldInit(n, e)
EOF

echo "=== Audit Pirboot Regression Tests (pirboot=$PIRBOOT, pirc=$PIRC) ==="

# -------------------------------------------------------------------------
# Test 7: ptr_bytes_for_target for 16-bit & 32-bit targets
# -------------------------------------------------------------------------
cat > "$TMP_DIR/t7_ptr.src" << 'EOF'
fn main(): i32 {
    let n: i64 = sizeof(ptr);
    return 0;
}
EOF

t7_ok=1
for arch2 in z80 stm8 mos6502 mos65c02 mos65816; do
    "$PIRBOOT" "$TMP_DIR/reg.pml" "$TMP_DIR/t7_ptr.src" --target="${arch2}-none-elf" -o "$TMP_DIR/t7_${arch2}.pir"
    if ! grep -q "const.i64 2$" "$TMP_DIR/t7_${arch2}.pir"; then
        fail "Bug 7 (${arch2}): expected sizeof(ptr)==2"
        t7_ok=0
    fi
done
for arch4 in riscv32ec rv32ec riscv32e rv32e armv4t armv5te armv5t armv6 armv6k armv6kz armv6j thumbv8m.main armv8m.main thumbv8m.base armv8m.base; do
    "$PIRBOOT" "$TMP_DIR/reg.pml" "$TMP_DIR/t7_ptr.src" --target="${arch4}-none-elf" -o "$TMP_DIR/t7_${arch4}.pir"
    if ! grep -q "const.i64 4$" "$TMP_DIR/t7_${arch4}.pir"; then
        fail "Bug 7 (${arch4}): expected sizeof(ptr)==4"
        t7_ok=0
    fi
done
"$PIRBOOT" "$TMP_DIR/reg.pml" "$TMP_DIR/t7_ptr.src" --target="aarch64-apple-darwin" -o "$TMP_DIR/t7_a64.pir"
if ! grep -q "const.i64 8$" "$TMP_DIR/t7_a64.pir"; then
    fail "Bug 7 (aarch64): expected sizeof(ptr)==8"
    t7_ok=0
fi
if [ "$t7_ok" -eq 1 ]; then
    pass "Bug 7: ptr_bytes_for_target returns 2B for 16-bit and 4B for 32-bit arches"
fi

# -------------------------------------------------------------------------
# Test 8: Unsigned 64-bit integer literals >= 2^63
# -------------------------------------------------------------------------
cat > "$TMP_DIR/t8_u64.src" << 'EOF'
fn main(): i32 {
    let a = 0xFFFFFFFFFFFFFFFF;
    let b = 0x8000000000000000;
    println(sizeof(a));
    println(a > 0);
    println(a >> 63);
    println(a / 2);
    println(b > 0);
    println(b >> 63);
    println(b < a);
    return 0;
}
EOF

"$PIRBOOT" "$TMP_DIR/reg.pml" "$TMP_DIR/t8_u64.src" --target="$TARGET" -o "$TMP_DIR/t8_u64.pir"
if ! grep -q "const.i64 18446744073709551615" "$TMP_DIR/t8_u64.pir"; then
    fail "Bug 8: PIR did not emit const.i64 18446744073709551615"
elif grep -q "sar.i64" "$TMP_DIR/t8_u64.pir"; then
    fail "Bug 8: PIR emitted signed sar.i64 instead of unsigned shr.i64"
else
    "$PIRC" --verify-hir "$TMP_DIR/t8_u64.pir"
    "$PIRC" -O2 -c "$TMP_DIR/t8_u64.pir" -o "$TMP_DIR/t8_u64.o"
    cc "$TMP_DIR/t8_u64.o" -o "$TMP_DIR/t8_u64.bin"
    out8="$("$TMP_DIR/t8_u64.bin")"
    exp8="$(printf '8\nTrue\n1\n9223372036854775807\nTrue\n1\nTrue')"
    if [ "$out8" = "$exp8" ]; then
        pass "Bug 8: unsigned 64-bit literals >= 2^63 typed as u64 (cmp, shr, div, sizeof)"
    else
        fail "Bug 8: output mismatch: got=[$out8] expected=[$exp8]"
    fi
fi

# -------------------------------------------------------------------------
# Test 9: TY_FUNC == TY_FUNC comparison uses cmp_eq.ptr / cmp_ne.ptr
# -------------------------------------------------------------------------
cat > "$TMP_DIR/t9_fnptr.src" << 'EOF'
fn f1(x: i32): i32 { return x + 1; }
fn f2(x: i32): i32 { return x + 2; }

fn main(): i32 {
    let p: fn(i32): i32 = f1;
    let q: fn(i32): i32 = f2;
    println(f1 == f1);
    println(f1 != f2);
    println(f1 == f2);
    println(p == f1);
    println(p != q);
    println(p != null);
    return 0;
}
EOF

"$PIRBOOT" "$TMP_DIR/reg.pml" "$TMP_DIR/t9_fnptr.src" --target="$TARGET" -o "$TMP_DIR/t9_fnptr.pir"
if grep -q "ptrtoint.i32" "$TMP_DIR/t9_fnptr.pir"; then
    fail "Bug 9: PIR truncated TY_FUNC via ptrtoint.i32"
elif ! grep -q "cmp_eq.ptr" "$TMP_DIR/t9_fnptr.pir" || ! grep -q "cmp_ne.ptr" "$TMP_DIR/t9_fnptr.pir"; then
    fail "Bug 9: PIR missing cmp_eq.ptr / cmp_ne.ptr for TY_FUNC comparison"
else
    "$PIRC" --verify-hir "$TMP_DIR/t9_fnptr.pir"
    "$PIRC" -O2 -c "$TMP_DIR/t9_fnptr.pir" -o "$TMP_DIR/t9_fnptr.o"
    cc "$TMP_DIR/t9_fnptr.o" -o "$TMP_DIR/t9_fnptr.bin"
    out9="$("$TMP_DIR/t9_fnptr.bin")"
    exp9="$(printf 'True\nTrue\nFalse\nTrue\nTrue\nTrue')"
    if [ "$out9" = "$exp9" ]; then
        pass "Bug 9: TY_FUNC == TY_FUNC uses full-width cmp_eq.ptr / cmp_ne.ptr"
    else
        fail "Bug 9: output mismatch: got=[$out9] expected=[$exp9]"
    fi
fi

# -------------------------------------------------------------------------
# Test 10: Aggregate store packed source alignment & TY_ARRAY -> TY_SLICE
# -------------------------------------------------------------------------
cat > "$TMP_DIR/t10_agg.src" << 'EOF'
struct Pair {
    a: i64;
    b: i64;
}

packed struct PackedWrap {
    pad: u8;
    p: Pair;
}

fn main(): i32 {
    let w: PackedWrap = PackedWrap { pad: 7, p: Pair { a: 111111111111, b: 222222222222 } };
    let dst: Pair = w.p;
    println(dst.a);
    println(dst.b);

    let arr1: [4]i32 = [11, 22, 33, 44];
    let arr2: [3]i32 = [55, 66, 77];
    let s: []i32 = arr1;
    println(len(s));
    println(s[0]);
    println(s[3]);
    s = arr2;
    println(len(s));
    println(s[0]);
    println(s[2]);
    return 0;
}
EOF

"$PIRBOOT" "$TMP_DIR/reg.pml" "$TMP_DIR/t10_agg.src" --target="$TARGET" -o "$TMP_DIR/t10_agg.pir"
if grep -q "memcpy .*, 16, align 8" "$TMP_DIR/t10_agg.pir"; then
    fail "Bug 10a: packed source aggregate store emitted over-aligned memcpy align 8"
elif ! grep -q "memcpy .*, 16, align 1" "$TMP_DIR/t10_agg.pir"; then
    fail "Bug 10a: expected memcpy ..., 16, align 1 for packed source field copy"
else
    "$PIRC" --verify-hir "$TMP_DIR/t10_agg.pir"
    "$PIRC" -O2 -c "$TMP_DIR/t10_agg.pir" -o "$TMP_DIR/t10_agg.o"
    cc "$TMP_DIR/t10_agg.o" -o "$TMP_DIR/t10_agg.bin"
    out10="$("$TMP_DIR/t10_agg.bin")"
    exp10="$(printf '111111111111\n222222222222\n4\n11\n44\n3\n55\n77')"
    if [ "$out10" = "$exp10" ]; then
        pass "Bug 10: packed source memcpy uses align 1 & TY_ARRAY->TY_SLICE packs {ptr, len}"
    else
        fail "Bug 10: output mismatch: got=[$out10] expected=[$exp10]"
    fi
fi

echo "=== Audit Pirboot Regressions: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
