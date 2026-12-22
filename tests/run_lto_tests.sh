#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -eu

BIN="${1:-./build/pirc-san}"
CC_PIR="${CC_PIR:-./frontends/cc-pir/cc-pir}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_lto.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

ok() {
    PASS=$((PASS + 1))
}

fail() {
    echo "FAIL: $1"
    FAIL=$((FAIL + 1))
}

echo "[LTO] Running cross-TU PIR module merge tests with $BIN..."

# =========================================================================
# 1. Cross-TU function call, inlining, and constant folding
# =========================================================================
cat >"$TMP_DIR/t1_a.pir" <<'EOF'
.target "aarch64-apple-darwin"

.proc extern @add_scaled (i32, i32) : i32, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %r = call @add_scaled (10, 4)
    ret %r
.endproc
EOF

cat >"$TMP_DIR/t1_b.pir" <<'EOF'
.target "generic"

.proc export @add_scaled (%x: i32, %y: i32) : i32, cc "c"
entry:
    %m = mul.i32 %x, 3
    %s = add.i32 %m, %y
    ret %s
.endproc
EOF

for lvl in -O0 -O2; do
    set +e
    "$BIN" --interp "$lvl" "$TMP_DIR/t1_a.pir" "$TMP_DIR/t1_b.pir" >"$TMP_DIR/out.txt" 2>"$TMP_DIR/err.txt"
    rc=$?
    set -e
    if [ "$rc" -eq 34 ]; then
        ok
    else
        fail "T1 cross-TU call ($lvl): expected exit 34, got $rc ($(cat "$TMP_DIR/err.txt"))"
    fi
done

if "$BIN" --emit-lir -O2 "$TMP_DIR/t1_a.pir" "$TMP_DIR/t1_b.pir" >"$TMP_DIR/t1.lir" 2>"$TMP_DIR/err.txt" &&
   "$BIN" --verify-lir "$TMP_DIR/t1.lir" >/dev/null 2>"$TMP_DIR/err.txt"; then
    # Verify @add_scaled was inlined & folded in @main (34) and export @add_scaled remains defined.
    if awk '/^\.proc export @main/,/^\.endproc/' "$TMP_DIR/t1.lir" | grep -Eq '(const\.i32 34|ret 34)' &&
       ! awk '/^\.proc export @main/,/^\.endproc/' "$TMP_DIR/t1.lir" | grep -q 'call @add_scaled' &&
       grep -q '^\.proc export @add_scaled ' "$TMP_DIR/t1.lir"; then
        ok
    else
        fail "T1 cross-TU inlining/folding check failed"
        cat "$TMP_DIR/t1.lir"
    fi
else
    fail "T1 --emit-lir/--verify-lir failed: $(cat "$TMP_DIR/err.txt")"
fi

# =========================================================================
# 2. Colliding internal functions/globals across 3 TUs + internal-vs-export
# =========================================================================
cat >"$TMP_DIR/t2_a.pir" <<'EOF'
.target "aarch64-apple-darwin"

.data @secret, i32
    .i32 10
.enddata

.proc @helper () : i32, cc "c"
entry:
    %p = addr @secret
    %v = load.i32 %p, align 4
    %r = add.i32 %v, 1
    ret %r
.endproc

.proc @clash () : i32, cc "c"
entry:
    ret 7
.endproc

.proc extern @tu_b_fn () : i32, cc "c"
.proc extern @tu_c_fn () : i32, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %a = call @helper ()
    %b = call @tu_b_fn ()
    %c = call @tu_c_fn ()
    %d = call @clash ()
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %s1, %c
    %s3 = add.i32 %s2, %d
    ret %s3
.endproc
EOF

cat >"$TMP_DIR/t2_b.pir" <<'EOF'
.target "aarch64-apple-darwin"

.data @secret, i32
    .i32 20
.enddata

.proc @helper () : i32, cc "c"
entry:
    %p = addr @secret
    %v = load.i32 %p, align 4
    %r = add.i32 %v, 2
    ret %r
.endproc

.proc export @clash () : i32, cc "c"
entry:
    ret 50
.endproc

.proc export @tu_b_fn () : i32, cc "c"
entry:
    %r = call @helper ()
    ret %r
.endproc
EOF

cat >"$TMP_DIR/t2_c.pir" <<'EOF'
.target "aarch64-apple-darwin"

.data @secret, i32
    .i32 30
.enddata

.proc @helper () : i32, cc "c"
entry:
    %p = addr @secret
    %v = load.i32 %p, align 4
    %r = add.i32 %v, 3
    ret %r
.endproc

.proc extern @clash () : i32, cc "c"

.proc export @tu_c_fn () : i32, cc "c"
entry:
    %h = call @helper ()
    %k = call @clash ()
    %r = add.i32 %h, %k
    ret %r
.endproc
EOF

# Expected: a=11, b=22, c=(33+50)=83, d=7 => 11 + 22 + 83 + 7 = 123
for lvl in -O0 -O2; do
    set +e
    "$BIN" --interp "$lvl" "$TMP_DIR/t2_a.pir" "$TMP_DIR/t2_b.pir" "$TMP_DIR/t2_c.pir" >"$TMP_DIR/out.txt" 2>"$TMP_DIR/err.txt"
    rc=$?
    set -e
    if [ "$rc" -eq 123 ]; then
        ok
    else
        fail "T2 internal collision ($lvl): expected 123, got $rc ($(cat "$TMP_DIR/err.txt"))"
    fi
done

# =========================================================================
# 3. Cross-TU extern global, weak/COMMON merging, and global ptr relocs
# =========================================================================
cat >"$TMP_DIR/t3_a.pir" <<'EOF'
.target "aarch64-apple-darwin"

.sig @Fn0 () : i32, cc "c"

.data extern @g_val, i32
.data weak @common_blk, align 8
    .zero 8
.enddata
.data weak @init_or_zero, align 4
    .zero 4
.enddata
.rodata @fn_tbl, align 8
    .ptr @tu_b_target
.enddata

.proc extern @tu_b_target () : i32, cc "c"
.proc extern @tu_b_touch_common () : i32, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %pg = addr @g_val
    %v1 = load.i32 %pg, align 4
    %pi = addr @init_or_zero
    %v2 = load.i32 %pi, align 4
    %pt = addr @fn_tbl
    %fp = load.ptr %pt, align 8
    %v3 = call_indirect @Fn0, %fp ()
    %v4 = call @tu_b_touch_common ()
    %s1 = add.i32 %v1, %v2
    %s2 = add.i32 %s1, %v3
    %s3 = add.i32 %s2, %v4
    ret %s3
.endproc
EOF

cat >"$TMP_DIR/t3_b.pir" <<'EOF'
.target "aarch64-apple-darwin"

.data export @g_val, i32, align 4
    .i32 15
.enddata
.data weak @common_blk, align 16
    .zero 32
.enddata
.data weak @init_or_zero, align 4
    .i32 25
.enddata

.proc export @tu_b_target () : i32, cc "c"
entry:
    ret 12
.endproc

.proc export @tu_b_touch_common () : i32, cc "c"
entry:
    %base = addr @common_blk
    %p24 = ptr_add.i64 %base, 24
    store.i32 7, %p24, align 4
    %v = load.i32 %p24, align 4
    ret %v
.endproc
EOF

# Expected: 15 + 25 + 12 + 7 = 59
for lvl in -O0 -O2; do
    set +e
    "$BIN" --interp "$lvl" "$TMP_DIR/t3_a.pir" "$TMP_DIR/t3_b.pir" >"$TMP_DIR/out.txt" 2>"$TMP_DIR/err.txt"
    rc=$?
    set -e
    if [ "$rc" -eq 59 ]; then
        ok
    else
        fail "T3 weak/COMMON/reloc ($lvl): expected 59, got $rc ($(cat "$TMP_DIR/err.txt"))"
    fi
done

if "$BIN" --verify-hir --print "$TMP_DIR/t3_a.pir" "$TMP_DIR/t3_b.pir" >"$TMP_DIR/t3.pir" 2>"$TMP_DIR/err.txt" &&
   grep -q '\.data weak @common_blk, align 16' "$TMP_DIR/t3.pir" &&
   grep -q '\.zero 32' "$TMP_DIR/t3.pir"; then
    ok
else
    fail "T3 weak/COMMON size+align merge check failed"
    cat "$TMP_DIR/t3.pir"
fi

# =========================================================================
# 4. Shared & colliding named struct types + byval(@T) cross-TU call
# =========================================================================
cat >"$TMP_DIR/t4_a.pir" <<'EOF'
.target "aarch64-apple-darwin"

.type @Same, struct
    .field i32
    .field i32
.endtype

.type @Clash, struct
    .field i32
    .field i32
.endtype

.type @PairA, struct
    .field i32
    .field i32
.endtype

.proc extern @sum_pair (byval(@PairA)) : i32, cc "c"
.proc extern @use_clash_b () : i32, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %p = alloca @PairA, align 4
    %f0 = field_ptr @PairA, %p, 0
    store.i32 19, %f0, align 4
    %f1 = field_ptr @PairA, %p, 1
    store.i32 23, %f1, align 4
    %s = call @sum_pair (%p: byval(@PairA))
    %c = call @use_clash_b ()
    %r = add.i32 %s, %c
    ret %r
.endproc
EOF

cat >"$TMP_DIR/t4_b.pir" <<'EOF'
.target "aarch64-apple-darwin"

.type @Same, struct
    .field i32
    .field i32
.endtype

.type @Clash, struct
    .field i64
    .field f64
.endtype

.type @PairB, struct
    .field i32
    .field i32
.endtype

.proc export @sum_pair (%p: byval(@PairB)) : i32, cc "c"
entry:
    %f0 = field_ptr @PairB, %p, 0
    %a = load.i32 %f0, align 4
    %f1 = field_ptr @PairB, %p, 1
    %b = load.i32 %f1, align 4
    %r = add.i32 %a, %b
    ret %r
.endproc

.proc export @use_clash_b () : i32, cc "c"
entry:
    %c = alloca @Clash, align 8
    %f0 = field_ptr @Clash, %c, 0
    store.i64 5, %f0, align 8
    %v = load.i64 %f0, align 8
    %r = trunc.i32 %v
    ret %r
.endproc
EOF

# Expected: 19 + 23 + 5 = 47
for lvl in -O0 -O2; do
    set +e
    "$BIN" --interp "$lvl" "$TMP_DIR/t4_a.pir" "$TMP_DIR/t4_b.pir" >"$TMP_DIR/out.txt" 2>"$TMP_DIR/err.txt"
    rc=$?
    set -e
    if [ "$rc" -eq 47 ]; then
        ok
    else
        fail "T4 struct/byval merge ($lvl): expected 47, got $rc ($(cat "$TMP_DIR/err.txt"))"
    fi
done

if "$BIN" --verify-hir --print "$TMP_DIR/t4_a.pir" "$TMP_DIR/t4_b.pir" >"$TMP_DIR/t4.pir" 2>"$TMP_DIR/err.txt" &&
   "$BIN" --verify-hir "$TMP_DIR/t4.pir" >/dev/null 2>"$TMP_DIR/err.txt"; then
    ok
else
    fail "T4 round-trip print/verify failed: $(cat "$TMP_DIR/err.txt")"
fi

# =========================================================================
# 5. Cross-TU implicit/mismatched extern signature (F77/K&R callback pattern)
# =========================================================================
cat >"$TMP_DIR/t5_a.pir" <<'EOF'
.target "aarch64-apple-darwin"

.proc extern @f77_cb () : i32, cc "c"
.proc extern @invoke_cb (ptr, i32) : i32, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %fp = addr @f77_cb
    %r = call @invoke_cb (%fp, 33)
    ret %r
.endproc
EOF

cat >"$TMP_DIR/t5_b.pir" <<'EOF'
.target "aarch64-apple-darwin"

.sig @CbSig (i32) : i32, cc "c"

.proc export @f77_cb (%x: i32) : i32, cc "c"
entry:
    %r = add.i32 %x, 9
    ret %r
.endproc

.proc export @invoke_cb (%fp: ptr, %x: i32) : i32, cc "c"
entry:
    %r = call_indirect @CbSig, %fp (%x)
    ret %r
.endproc
EOF

for lvl in -O0 -O2; do
    set +e
    "$BIN" --interp "$lvl" "$TMP_DIR/t5_a.pir" "$TMP_DIR/t5_b.pir" >"$TMP_DIR/out.txt" 2>"$TMP_DIR/err.txt"
    rc=$?
    set -e
    if [ "$rc" -eq 42 ]; then
        ok
    else
        fail "T5 implicit extern callback ($lvl): expected 42, got $rc ($(cat "$TMP_DIR/err.txt"))"
    fi
done

# =========================================================================
# 6. Debug metadata (.file, .dbg_*, .loc, .dbg_value) merge across 2 TUs
# =========================================================================
cat >"$TMP_DIR/t6_a.pir" <<'EOF'
.target "aarch64-apple-darwin"
.file 1, "a.c"

.dbg_cu !cu0, producer="test", lang="c", dir="/tmp", opt=2
.dbg_base !t0, name="int", bits=32, enc=signed
.dbg_proc_type !ft0, ret=!t0, params=()
.dbg_proc !fn0, name="main", file=1, line=1, type=!ft0, scope=!cu0
.dbg_var !v0, name="x", type=!t0, file=1, line=2, scope=!fn0

.proc extern @foo (i32) : i32, cc "c"

.proc export @main () : i32, cc "c", !dbg !fn0
entry:
    .loc 1, 2, 5, scope !fn0
    %x = call @foo (10)
    .dbg_value !v0, %x
    ret %x
.endproc
EOF

cat >"$TMP_DIR/t6_b.pir" <<'EOF'
.target "aarch64-apple-darwin"
.file 1, "b.c"

.dbg_cu !cu0, producer="test", lang="c", dir="/tmp", opt=2
.dbg_base !t0, name="int", bits=32, enc=signed
.dbg_proc_type !ft0, ret=!t0, params=(!t0)
.dbg_proc !fn0, name="foo", file=1, line=1, type=!ft0, scope=!cu0
.dbg_var !v0, name="n", type=!t0, file=1, line=1, scope=!fn0, arg=1

.proc export @foo (%n: i32) : i32, cc "c", !dbg !fn0
entry:
    .loc 1, 2, 5, scope !fn0
    .dbg_value !v0, %n
    %r = add.i32 %n, 5
    ret %r
.endproc
EOF

if "$BIN" --verify-hir --print "$TMP_DIR/t6_a.pir" "$TMP_DIR/t6_b.pir" >"$TMP_DIR/t6.pir" 2>"$TMP_DIR/err.txt" &&
   "$BIN" --verify-hir "$TMP_DIR/t6.pir" >/dev/null 2>"$TMP_DIR/err.txt" &&
   "$BIN" --emit-lir -O2 "$TMP_DIR/t6_a.pir" "$TMP_DIR/t6_b.pir" >"$TMP_DIR/t6.lir" 2>"$TMP_DIR/err.txt" &&
   "$BIN" --verify-lir "$TMP_DIR/t6.lir" >/dev/null 2>"$TMP_DIR/err.txt"; then
    ok
else
    fail "T6 debug metadata merge failed: $(cat "$TMP_DIR/err.txt")"
fi

# =========================================================================
# 7. Negative tests: duplicate strong func, duplicate strong global, triple clash
# =========================================================================
cat >"$TMP_DIR/neg_f1.pir" <<'EOF'
.target "aarch64-apple-darwin"
.proc export @dup () : i32, cc "c"
entry:
    ret 1
.endproc
EOF
cat >"$TMP_DIR/neg_f2.pir" <<'EOF'
.target "aarch64-apple-darwin"
.proc export @dup () : i32, cc "c"
entry:
    ret 2
.endproc
EOF

if "$BIN" --verify-hir "$TMP_DIR/neg_f1.pir" "$TMP_DIR/neg_f2.pir" >/dev/null 2>"$TMP_DIR/err.txt"; then
    fail "T7a expected error on duplicate strong func"
elif grep -q "error:" "$TMP_DIR/err.txt"; then
    ok
else
    fail "T7a missing error: diagnostic: $(cat "$TMP_DIR/err.txt")"
fi

cat >"$TMP_DIR/neg_g1.pir" <<'EOF'
.target "aarch64-apple-darwin"
.data export @gdup, i32
    .i32 1
.enddata
EOF
cat >"$TMP_DIR/neg_g2.pir" <<'EOF'
.target "aarch64-apple-darwin"
.data export @gdup, i32
    .i32 2
.enddata
EOF

if "$BIN" --verify-hir "$TMP_DIR/neg_g1.pir" "$TMP_DIR/neg_g2.pir" >/dev/null 2>"$TMP_DIR/err.txt"; then
    fail "T7b expected error on duplicate strong global"
elif grep -q "error:" "$TMP_DIR/err.txt"; then
    ok
else
    fail "T7b missing error: diagnostic: $(cat "$TMP_DIR/err.txt")"
fi

cat >"$TMP_DIR/neg_t1.pir" <<'EOF'
.target "aarch64-apple-darwin"
.proc export @f1 () : i32, cc "c"
entry:
    ret 1
.endproc
EOF
cat >"$TMP_DIR/neg_t2.pir" <<'EOF'
.target "x86_64-unknown-linux-gnu"
.proc export @f2 () : i32, cc "c"
entry:
    ret 2
.endproc
EOF

if "$BIN" --verify-hir "$TMP_DIR/neg_t1.pir" "$TMP_DIR/neg_t2.pir" >/dev/null 2>"$TMP_DIR/err.txt"; then
    fail "T7c expected error on conflicting target triples"
elif grep -q "error:" "$TMP_DIR/err.txt"; then
    ok
else
    fail "T7c missing error: diagnostic: $(cat "$TMP_DIR/err.txt")"
fi

# =========================================================================
# 8. Multi-architecture codegen (-S & --direct-obj -c) on merged PIR
# =========================================================================
for tgt in aarch64-apple-darwin x86_64-unknown-linux-gnu riscv64-unknown-linux-gnu thumbv7em-none-eabihf msp430-unknown-elf; do
    if "$BIN" --target="$tgt" -O2 -S "$TMP_DIR/t2_a.pir" "$TMP_DIR/t2_b.pir" "$TMP_DIR/t2_c.pir" \
            -o "$TMP_DIR/t2_${tgt}.s" 2>"$TMP_DIR/err.txt" &&
       "$BIN" --target="$tgt" -O2 --direct-obj -c "$TMP_DIR/t2_a.pir" "$TMP_DIR/t2_b.pir" "$TMP_DIR/t2_c.pir" \
            -o "$TMP_DIR/t2_${tgt}.o" 2>"$TMP_DIR/err.txt"; then
        ok
    else
        fail "T8 multi-arch codegen/direct-obj failed for $tgt: $(cat "$TMP_DIR/err.txt")"
    fi
done

# =========================================================================
# 9. cc-pir -flto two-step (-flto -c + link) and one-shot (-flto a.c b.c)
# =========================================================================
if [ -x "$CC_PIR" ]; then
    cat >"$TMP_DIR/c_a.c" <<'EOF'
static int s_val = 10;
static int helper(int x) { return x + s_val; }
struct Pair { int a; int b; };
extern int from_b(struct Pair p);
extern int clash_fn(void);
int main(void) {
    struct Pair p = { 7, 13 };
    return (helper(5) + from_b(p) + clash_fn() == 100) ? 0 : 1;
}
EOF
    cat >"$TMP_DIR/c_b.c" <<'EOF'
static int s_val = 20;
static int helper(int x) { return x + s_val; }
struct Pair { int a; int b; };
int from_b(struct Pair p) { return helper(p.a + p.b); }
int clash_fn(void) { return 45; }
EOF
    # Two-step: -flto -c then link (both with and without -flto on link step)
    if "$CC_PIR" --pirc="$BIN" -O2 -flto -c "$TMP_DIR/c_a.c" -o "$TMP_DIR/c_a.o" 2>"$TMP_DIR/err.txt" &&
       "$CC_PIR" --pirc="$BIN" -O2 -flto -c "$TMP_DIR/c_b.c" -o "$TMP_DIR/c_b.o" 2>"$TMP_DIR/err.txt" &&
       "$CC_PIR" --pirc="$BIN" -O2 "$TMP_DIR/c_a.o" "$TMP_DIR/c_b.o" -o "$TMP_DIR/c_twostep" 2>"$TMP_DIR/err.txt" &&
       "$TMP_DIR/c_twostep"; then
        ok
    else
        fail "T9a cc-pir -flto two-step failed: $(cat "$TMP_DIR/err.txt")"
    fi

    # One-shot: -flto a.c b.c -o bin
    if "$CC_PIR" --pirc="$BIN" -O2 -flto "$TMP_DIR/c_a.c" "$TMP_DIR/c_b.c" -o "$TMP_DIR/c_oneshot" 2>"$TMP_DIR/err.txt" &&
       "$TMP_DIR/c_oneshot"; then
        ok
    else
        fail "T9b cc-pir -flto one-shot failed: $(cat "$TMP_DIR/err.txt")"
    fi
fi

echo "[LTO] Results: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
