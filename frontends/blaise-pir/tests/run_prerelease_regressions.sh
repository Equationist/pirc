#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Pre-release regression tests covering BLAISE-1 through BLAISE-7:
#   BLAISE-1: signext/zeroext on cc "c" small-int params/returns (DeclRt + interp runtime)
#   BLAISE-2: EmitProcVarCall open-array (ptr, i64) marshaling
#   BLAISE-3: int + ptr arithmetic
#   BLAISE-4: 768-byte exception frame stack slot + portable _longjmp/_XOPEN_SOURCE
#   BLAISE-5: for-in class enumerator released on early Exit / Break / normal end
#   BLAISE-6: _DynArrayRelease / _DynArraySetLengthM element hooks in blaise_pir_rt_interp.pir
#   BLAISE-7: _FormatFloatSpec validation, unsigned negation in _AbsInt/_AbsInt64,
#             and closing prior out_fd in _ProcessExecute

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
# shellcheck source=../../../tests/lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
BLAISE_PIR="${BLAISE_PIR:-$ROOT/frontends/blaise-pir/bin/blaise-pir}"
INTERP_RT="$ROOT/frontends/blaise-pir/runtime/blaise_pir_rt_interp.pir"
SRC="$ROOT/frontends/blaise-pir/tests/reg_prerelease_fixes.pas"
INTERP_SRC="$ROOT/frontends/blaise-pir/tests/reg_prerelease_interp.pas"
TMP_DIR="$ROOT/frontends/blaise-pir/build/test_out/reg_prerelease"
mkdir -p "$TMP_DIR"

echo "[blaise-pir] Running pre-release regression tests (BLAISE-1..BLAISE-7)..."

# 1. Verify blaise_pir_rt_interp.pir standalone HIR validity
"$PIRC" --verify-hir "$INTERP_RT"
echo "  PASS [verify-hir blaise_pir_rt_interp.pir]"

# 2. Emit PIR + verify-hir + PIR assertions (host + ppc64le)
"$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$SRC" -o "$TMP_DIR/pre_host.pir"
"$PIRC" --verify-hir "$TMP_DIR/pre_host.pir"

# BLAISE-4: exception frame stack slot is 768 bytes, __pir_setjmp has signext
grep -q 'alloca\.ptr 768, align 16' "$TMP_DIR/pre_host.pir"
grep -q '^\.proc extern @__pir_setjmp (%buf: ptr) : i32, cc "c", returns_twice, signext$' "$TMP_DIR/pre_host.pir"

# BLAISE-1: zero missing signext/zeroext on any cc "c" i8/i16/i32 param or return
python3 - "$TMP_DIR/pre_host.pir" "$INTERP_RT" <<'PY'
import re, sys
bad = []
for path in sys.argv[1:]:
    with open(path) as f:
        for ln, line in enumerate(f, 1):
            if not (line.startswith(".proc ") or line.startswith(".sig ")):
                continue
            if 'cc "c"' not in line:
                continue
            m = re.search(r"\(([^)]*)\)\s*:\s*([^,\n]+)(.*)", line)
            if not m:
                continue
            params, ret, attrs = m.group(1), m.group(2).strip(), m.group(3)
            for p in params.split(","):
                p = p.strip()
                if not p or p == "...":
                    continue
                if re.search(r"\b(i8|i16|i32)\b", p) and not re.search(r"\b(signext|zeroext)\b", p):
                    bad.append((path, ln, "param", p, line.strip()))
            if ret in ("i8", "i16", "i32") and not re.search(r"\b(signext|zeroext)\b", attrs):
                bad.append((path, ln, "ret", ret, line.strip()))
if bad:
    for item in bad[:10]:
        print("MISSING signext/zeroext:", item, file=sys.stderr)
    sys.exit(1)
PY
echo "  PASS [BLAISE-1/BLAISE-4 PIR audit + verify-hir]"

# Cross-target ppc64le verify-hir
"$BLAISE_PIR" --pirc="$PIRC" --target=powerpc64le-unknown-linux-gnu --emit-pir "$SRC" -o "$TMP_DIR/pre_ppc64le.pir"
"$PIRC" --verify-hir "$TMP_DIR/pre_ppc64le.pir"
echo "  PASS [ppc64le cross-target verify-hir]"

# 3. Native execution (-O0, -O2, and x86_64 via Rosetta)
cat >"$TMP_DIR/pre_exp.out" <<'EOF'
oa_pv=60,0,6,22,123,35,44
int_ptr=33,44,55,22,33,9
exc768=fin1;boom-768;outer:boom-768
forin_vals=100,30,25,30
forin_rc=1:1,2:2,3:3,6:6
abs=42,42,True,1000000000000,1000000000000,True
fltspec=1.50,1.5,1.5,1.5
proc=ok-proc,0
EOF

for opt in -O0 -O2; do
    "$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" "$opt" "$SRC" -o "$TMP_DIR/pre_host_${opt}"
    "$TMP_DIR/pre_host_${opt}" >"$TMP_DIR/pre_host_${opt}.out"
    diff -u "$TMP_DIR/pre_exp.out" "$TMP_DIR/pre_host_${opt}.out"
done
echo "  PASS [reg_prerelease_fixes $TARGET -O0/-O2]"

if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
    "$BLAISE_PIR" --pirc="$PIRC" --target=x86_64-apple-darwin -O2 "$SRC" -o "$TMP_DIR/pre_x64"
    arch -x86_64 "$TMP_DIR/pre_x64" >"$TMP_DIR/pre_x64.out"
    diff -u "$TMP_DIR/pre_exp.out" "$TMP_DIR/pre_x64.out"
    echo "  PASS [reg_prerelease_fixes x86_64 -O2 via Rosetta]"
fi

# 4. BLAISE-6: Interp runtime dynamic-array element hooks (--interp -O0/-O2 + native parity)
cat >"$TMP_DIR/interp_exp.out" <<'EOF'
da_cls=0,0,2,3
da_str=hello-world da_2d=7,8
EOF

"$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" --emit-pir "$INTERP_SRC" -o "$TMP_DIR/interp.pir"
"$PIRC" --verify-hir "$TMP_DIR/interp.pir"
"$BLAISE_PIR" --pirc="$PIRC" --interp -O0 "$INTERP_SRC" >"$TMP_DIR/interp_o0.out"
diff -u "$TMP_DIR/interp_exp.out" "$TMP_DIR/interp_o0.out"
"$BLAISE_PIR" --pirc="$PIRC" --interp -O2 "$INTERP_SRC" >"$TMP_DIR/interp_o2.out"
diff -u "$TMP_DIR/interp_exp.out" "$TMP_DIR/interp_o2.out"
"$BLAISE_PIR" --pirc="$PIRC" --target="$TARGET" -O2 "$INTERP_SRC" -o "$TMP_DIR/interp_nat"
"$TMP_DIR/interp_nat" >"$TMP_DIR/interp_nat.out"
diff -u "$TMP_DIR/interp_exp.out" "$TMP_DIR/interp_nat.out"
echo "  PASS [BLAISE-6 interp + native dynarray element hooks]"

echo "[blaise-pir] All pre-release regressions (BLAISE-1..BLAISE-7) PASSED."
