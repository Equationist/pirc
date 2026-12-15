#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
BLAISE_PIR="${BLAISE_PIR:-$ROOT/frontends/blaise-pir/bin/blaise-pir}"
SRC="$ROOT/frontends/blaise-pir/tests/reg_a5b_blaise_fixes.pas"
TMP_DIR="$ROOT/frontends/blaise-pir/build/test_out/reg_a5b"
mkdir -p "$TMP_DIR"

echo "[blaise-pir] Running Track A5b regression tests..."

cat >"$TMP_DIR/c_helpers.c" <<'EOF'
#include <stdint.h>
typedef struct { double x; double y; } Point2D;
typedef struct __attribute__((packed)) { uint8_t tag; int64_t val; } PackedHdr;

Point2D a5b_c_add_points(Point2D a, Point2D b) {
    Point2D r;
    r.x = a.x + b.x;
    r.y = a.y + b.y;
    return r;
}

PackedHdr a5b_c_bump_packed(PackedHdr h) {
    h.tag = (uint8_t)(h.tag + 1u);
    h.val += 42;
    return h;
}

int8_t a5b_c_small_ext(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f) {
    return (int8_t)((int32_t)a + (int32_t)b + (int32_t)c + (int32_t)d + e + (int32_t)f);
}
EOF

cat >"$TMP_DIR/exp.out" <<'EOF'
itp=200,-5,50000,-300
small_abi=10,10
pt=5,7
packed=10,1000000000042
flt=7,4,1,2.5,3
EOF

# 1. Emit PIR & verify HIR on aarch64-apple-darwin
"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin --emit-pir "$SRC" -o "$TMP_DIR/a5b_arm64.pir"
"$PIRC" --verify-hir "$TMP_DIR/a5b_arm64.pir"

# Check C ABI layout types, byval/retbuf, unconditional signext/zeroext, and widened inttoptr
grep -q '^\.type @T_reg_a5b_blaise_fixes_TPoint2D, layout, size 16, align 8$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^\.type @T_reg_a5b_blaise_fixes_TPackedHdr, layout, size 9, align 1$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^    \.at 0, f64$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^    \.at 8, f64$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^    \.at 0, i8$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^    \.at 1, i64$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^\.proc extern @a5b_c_add_points (%sret: retbuf(@T_reg_a5b_blaise_fixes_TPoint2D), %p0: byval(@T_reg_a5b_blaise_fixes_TPoint2D), %p1: byval(@T_reg_a5b_blaise_fixes_TPoint2D)) : void, cc "c"$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^\.proc extern @a5b_c_bump_packed (%sret: retbuf(@T_reg_a5b_blaise_fixes_TPackedHdr), %p0: byval(@T_reg_a5b_blaise_fixes_TPackedHdr)) : void, cc "c"$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^\.proc extern @a5b_c_small_ext (%p0: i8 signext, %p1: i8 zeroext, %p2: i16 signext, %p3: i16 zeroext, %p4: i32 signext, %p5: i32 zeroext) : i8, cc "c", signext$' "$TMP_DIR/a5b_arm64.pir"
grep -q '^\.sig @__sig_i8s_i8z_i16s_i16z_i32s_i32z_r_i8s (i8 signext, i8 zeroext, i16 signext, i16 zeroext, i32 signext, i32 zeroext) : i8, cc "c", signext$' "$TMP_DIR/a5b_arm64.pir"
grep -q 'icvt_u\.i64 ' "$TMP_DIR/a5b_arm64.pir"
grep -q 'icvt_s\.i64 ' "$TMP_DIR/a5b_arm64.pir"
grep -q 'inttoptr\.ptr ' "$TMP_DIR/a5b_arm64.pir"
echo "  PASS [arm64 PIR checks + verify-hir]"

# 2. Cross-target powerpc64le-unknown-linux-gnu: target-agnostic i32 signext/zeroext + verify-hir
"$BLAISE_PIR" --pirc="$PIRC" --target=powerpc64le-unknown-linux-gnu --emit-pir "$SRC" -o "$TMP_DIR/a5b_ppc64le.pir"
"$PIRC" --verify-hir "$TMP_DIR/a5b_ppc64le.pir"
grep -q '^\.proc extern @a5b_c_small_ext (%p0: i8 signext, %p1: i8 zeroext, %p2: i16 signext, %p3: i16 zeroext, %p4: i32 signext, %p5: i32 zeroext) : i8, cc "c", signext$' "$TMP_DIR/a5b_ppc64le.pir"
grep -q '^\.sig @__sig_i8s_i8z_i16s_i16z_i32s_i32z_r_i8s (i8 signext, i8 zeroext, i16 signext, i16 zeroext, i32 signext, i32 zeroext) : i8, cc "c", signext$' "$TMP_DIR/a5b_ppc64le.pir"
echo "  PASS [ppc64le i32 signext/zeroext + verify-hir]"

# 3. Native ARM64 execution (-O0 and -O2) with real C ABI record byval/retbuf helpers
RT_C="$ROOT/frontends/blaise-pir/runtime/blaise_pir_rt.c"
PIR_RT_C="$ROOT/runtime/pir_rt.c"
cc -arch arm64 -std=c99 -O2 -c "$TMP_DIR/c_helpers.c" -o "$TMP_DIR/c_helpers_arm64.o"
cc -arch arm64 -std=c99 -O2 -c "$RT_C" -o "$TMP_DIR/blaise_rt_arm64.o"
cc -arch arm64 -std=c99 -O2 -c "$PIR_RT_C" -o "$TMP_DIR/pir_rt_arm64.o"

for opt in -O0 -O2; do
    "$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin "$opt" -c "$SRC" -o "$TMP_DIR/a5b_arm64_${opt}.o"
    cc -arch arm64 "$TMP_DIR/a5b_arm64_${opt}.o" "$TMP_DIR/c_helpers_arm64.o" \
        "$TMP_DIR/blaise_rt_arm64.o" "$TMP_DIR/pir_rt_arm64.o" -lm -o "$TMP_DIR/a5b_arm64_${opt}"
    "$TMP_DIR/a5b_arm64_${opt}" >"$TMP_DIR/a5b_arm64_${opt}.out"
    diff -u "$TMP_DIR/exp.out" "$TMP_DIR/a5b_arm64_${opt}.out"
done
echo "  PASS [arm64 native -O0/-O2 C-ABI record byval/retbuf + inttoptr]"

# 4. Native x86_64 execution (-O2 via Rosetta)
if arch -x86_64 /usr/bin/true 2>/dev/null; then
    cc -arch x86_64 -std=c99 -O2 -c "$TMP_DIR/c_helpers.c" -o "$TMP_DIR/c_helpers_x64.o"
    cc -arch x86_64 -std=c99 -O2 -c "$RT_C" -o "$TMP_DIR/blaise_rt_x64.o"
    cc -arch x86_64 -std=c99 -O2 -c "$PIR_RT_C" -o "$TMP_DIR/pir_rt_x64.o"
    "$BLAISE_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 -c "$SRC" -o "$TMP_DIR/a5b_x64_o2.o"
    cc -arch x86_64 "$TMP_DIR/a5b_x64_o2.o" "$TMP_DIR/c_helpers_x64.o" \
        "$TMP_DIR/blaise_rt_x64.o" "$TMP_DIR/pir_rt_x64.o" -lm -o "$TMP_DIR/a5b_x64_o2"
    arch -x86_64 "$TMP_DIR/a5b_x64_o2" >"$TMP_DIR/a5b_x64_o2.out"
    diff -u "$TMP_DIR/exp.out" "$TMP_DIR/a5b_x64_o2.out"
    echo "  PASS [x86_64 native -O2 via Rosetta]"
fi

# 5. Target validation: reject 16-bit, 32-bit, and big-endian targets cleanly
for bad_target in avr-unknown-none i386-unknown-linux-gnu riscv32-unknown-linux-gnu s390x-unknown-linux-gnu sparc64-unknown-linux-gnu; do
    if "$BLAISE_PIR" --pirc="$PIRC" --target="$bad_target" --emit-pir "$SRC" -o "$TMP_DIR/bad.pir" 2>"$TMP_DIR/bad_${bad_target}.err"; then
        echo "  FAIL [reject $bad_target]: expected non-zero exit"
        exit 1
    fi
    grep -q "64-bit little-endian target" "$TMP_DIR/bad_${bad_target}.err"
done
echo "  PASS [reject 16-bit/32-bit/big-endian targets]"

echo "[blaise-pir] All Track A5b regressions PASSED."
