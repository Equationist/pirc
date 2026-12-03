#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
BLAISE_PIR="${BLAISE_PIR:-$ROOT/frontends/blaise-pir/bin/blaise-pir}"
TMP_DIR="$ROOT/frontends/blaise-pir/build/test_out/reg_a3"
mkdir -p "$TMP_DIR"

echo "[blaise-pir] Running Track A3 regression tests..."

# 1. Core regression suite: verify-hir + native arm64 (-O0, -O2) + x86_64 (-O2)
SRC="$ROOT/frontends/blaise-pir/tests/reg_a3_blaise_fixes.pas"
cat >"$TMP_DIR/reg_exp.out" <<'EOF'
exit_tf=42 log=inner;outer;
exit_te=77
raise_after_exit=True
loop_unwind=1:f1;f2;f3;
raise_after_loop=True
str_param=hello-world
cls_param=30 head=10 next=20
dyn_param=3,1,3
fmod_d=1.5 fmod_s=1.5
sm_in=True,True,False,False,False
sm_after_ie=True,True
jm_in=True,True,False,False,False,False
jm_after_ie=True,True
u32_cmp=True,True,True,False,False,True,True
meth_eq=False,True,True,False,True
clos_eq=False,True,True,30
cls_flt=1.25,2.5
fmt_len=202 prefix=1.000
EOF

"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin --emit-pir "$SRC" -o "$TMP_DIR/reg.pir"
"$PIRC" --verify-hir "$TMP_DIR/reg.pir"
"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$SRC" -o "$TMP_DIR/reg_o0"
"$TMP_DIR/reg_o0" >"$TMP_DIR/reg_o0.out"
diff -u "$TMP_DIR/reg_exp.out" "$TMP_DIR/reg_o0.out"
"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$SRC" -o "$TMP_DIR/reg_o2"
"$TMP_DIR/reg_o2" >"$TMP_DIR/reg_o2.out"
diff -u "$TMP_DIR/reg_exp.out" "$TMP_DIR/reg_o2.out"
if arch -x86_64 /usr/bin/true 2>/dev/null; then
    "$BLAISE_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$SRC" -o "$TMP_DIR/reg_x64"
    arch -x86_64 "$TMP_DIR/reg_x64" >"$TMP_DIR/reg_x64.out"
    diff -u "$TMP_DIR/reg_exp.out" "$TMP_DIR/reg_x64.out"
fi
echo "  PASS [reg_a3_blaise_fixes]"

# 2. C variadic default integer & float promotions
CVAR_SRC="$ROOT/frontends/blaise-pir/tests/reg_a3_cvar.pas"
"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin --emit-pir "$CVAR_SRC" -o "$TMP_DIR/cvar.pir"
"$PIRC" --verify-hir "$TMP_DIR/cvar.pir"
"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O0 "$CVAR_SRC" -o "$TMP_DIR/cvar_o0"
"$TMP_DIR/cvar_o0" >"$TMP_DIR/cvar_o0.out"
"$BLAISE_PIR" --pirc="$PIRC" --target=aarch64-apple-darwin -O2 "$CVAR_SRC" -o "$TMP_DIR/cvar_o2"
"$TMP_DIR/cvar_o2" >"$TMP_DIR/cvar_o2.out"
cat >"$TMP_DIR/cvar_exp.out" <<'EOF'
n=28
out=200 -12 -300 50000 1 1.5 2.5
EOF
diff -u "$TMP_DIR/cvar_exp.out" "$TMP_DIR/cvar_o0.out"
diff -u "$TMP_DIR/cvar_exp.out" "$TMP_DIR/cvar_o2.out"
echo "  PASS [reg_a3_cvar]"

# 3. Target validation: reject 32-bit and big-endian targets cleanly
for bad_target in i386-unknown-linux-gnu riscv32-unknown-linux-gnu s390x-unknown-linux-gnu sparc64-unknown-linux-gnu; do
    if "$BLAISE_PIR" --pirc="$PIRC" --target="$bad_target" --emit-pir "$CVAR_SRC" -o "$TMP_DIR/bad.pir" 2>"$TMP_DIR/bad_${bad_target}.err"; then
        echo "  FAIL [reject $bad_target]: expected non-zero exit"
        exit 1
    fi
    if ! grep -q "64-bit little-endian target" "$TMP_DIR/bad_${bad_target}.err"; then
        echo "  FAIL [reject $bad_target]: unexpected error output:"
        cat "$TMP_DIR/bad_${bad_target}.err"
        exit 1
    fi
done
echo "  PASS [reject unsupported 32-bit/big-endian targets]"

# 4. Pure-PIR interp smoke check for _BlaiseFMod
cat >"$TMP_DIR/fmod_interp.pas" <<'EOF'
program fmod_interp;
begin
  WriteLn(5.5 mod 2.0);
end.
EOF
"$BLAISE_PIR" --pirc="$PIRC" --interp -O0 "$TMP_DIR/fmod_interp.pas" >"$TMP_DIR/fmod_interp0.out"
"$BLAISE_PIR" --pirc="$PIRC" --interp -O2 "$TMP_DIR/fmod_interp.pas" >"$TMP_DIR/fmod_interp2.out"
printf '1.5\n' >"$TMP_DIR/fmod_interp.exp"
diff -u "$TMP_DIR/fmod_interp.exp" "$TMP_DIR/fmod_interp0.out"
diff -u "$TMP_DIR/fmod_interp.exp" "$TMP_DIR/fmod_interp2.out"
echo "  PASS [interp _BlaiseFMod]"

echo "[blaise-pir] All Track A3 regressions PASSED."
