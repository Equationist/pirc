#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# End-to-end test suite for cobol-pir (adapted Multics COBOL -> PIR v1.0.0).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIRC="${PIRC:-$ROOT/build/pirc}"
COBOL_DIR="$ROOT/frontends/cobol-pir"
COBOL_BIN="$COBOL_DIR/bin/cobol-pir"

TARGET="$("$PIRC" --print-target-info | sed -n 's/^triple=//p')"
RT_LIB="$COBOL_DIR/build/runtime/$TARGET/libcobolrt.a"
PAL="$("$PIRC" --print-target-info | sed -n 's/^pal=//p')"
LINK_LIBS="-lm"
if [ "$PAL" = "posix" ]; then
    LINK_LIBS="-lpthread -lm"
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR" /tmp/cobol_pir_test_io.txt' EXIT

PASS=0
FAIL=0

run_cobol_test() {
    local name="$1"
    local src="$ROOT/tests/cobol/${name}.cob"
    local expected="$2"
    local pir="$TMPDIR/${name}.pir"

    if ! "$COBOL_BIN" --target="$TARGET" "$src" -o "$pir" 2>"$TMPDIR/${name}.err"; then
        echo "  FAIL [$name] cobol-pir compile failed:"
        cat "$TMPDIR/${name}.err"
        FAIL=$((FAIL + 1))
        return
    fi

    if ! "$PIRC" --verify-hir "$pir" 2>"$TMPDIR/${name}.verr"; then
        echo "  FAIL [$name] HIR verify failed:"
        cat "$TMPDIR/${name}.verr"
        FAIL=$((FAIL + 1))
        return
    fi

    local out0="" out2=""
    for opt in O0 O2; do
        local obj="$TMPDIR/${name}_${opt}.o"
        local exe="$TMPDIR/${name}_${opt}"
        if ! "$PIRC" --target="$TARGET" "-${opt}" -c "$pir" -o "$obj" 2>"$TMPDIR/${name}_${opt}.cerr"; then
            echo "  FAIL [$name] pirc -${opt} failed:"
            cat "$TMPDIR/${name}_${opt}.cerr"
            FAIL=$((FAIL + 1))
            return
        fi
        if ! cc "$obj" "$RT_LIB" $LINK_LIBS -o "$exe" 2>"$TMPDIR/${name}_${opt}.lerr"; then
            echo "  FAIL [$name] link -${opt} failed:"
            cat "$TMPDIR/${name}_${opt}.lerr"
            FAIL=$((FAIL + 1))
            return
        fi
        local res
        res="$("$exe")"
        if [ "$opt" = "O0" ]; then out0="$res"; else out2="$res"; fi
    done

    if [ "$out0" != "$expected" ]; then
        echo "  FAIL [$name] -O0 output mismatch:"
        diff -u <(printf '%s\n' "$expected") <(printf '%s\n' "$out0") || true
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$out2" != "$expected" ]; then
        echo "  FAIL [$name] -O2 output mismatch:"
        diff -u <(printf '%s\n' "$expected") <(printf '%s\n' "$out2") || true
        FAIL=$((FAIL + 1))
        return
    fi

    echo "  PASS [$name] (-O0 == -O2 == expected)"
    PASS=$((PASS + 1))
}

echo "[cobol-pir] Running end-to-end Multics COBOL test suite (target=$TARGET)..."

run_cobol_test "01_arith_ctrl" "$(cat <<'EOF'
ADD=+18 SUB=+8
DEC=+0000049.40
RND=0003.33
DIV=+4 REM=+3
CMP=+15
SE=1 TINY=50
C88=B 090
EV=11
VARY=+324
AFTER=+15
PERF=+333
GOTO=20
EOF
)"

run_cobol_test "02_records_tables" "$(cat <<'EOF'
CORR=ALICE :1042:OK
REDEF=2026-12-20 REN=1220
BCD=+00077.10 SSEP=-0042
FLT=15.25
ED=[1,234.50-][   $85.25][    ]
MAT=+198 C23=+23
SRCH=333
INIT=[      ][0000]
EOF
)"

run_cobol_test "03_strings_inspect" "$(cat <<'EOF'
JUST=[     CAT] SLICE=[WORLD] STARS=*****
CLS=2
TALLY=004 REPL=[BONONO BOOT]
CONV=[baNaNa baaT]
STR=[COBOL-PIR] PTR=010
UNS=[RED   ][GREEN ][BLUE  ] C2=05 T=03
EOF
)"

run_cobol_test "04_subprogs_calls" "$(cat <<'EOF'
ISO=+125 +75 RC=7
FACT=+720
PERSIST=+15 +20
VEC=+100 E1=+999
EOF
)"

run_cobol_test "05_file_io" "$(cat <<'EOF'
R01=LINE ONE  
R02=LINE TWO  
R03=LINE THREE
TOTAL=03 STAT=00
EOF
)"

# Cross-target HIR verification across diverse architectures/pointer-widths/endianness
for ct in x86_64-unknown-linux-gnu aarch64-unknown-linux-gnu riscv64-unknown-linux-gnu i386-unknown-linux-gnu sparc64-unknown-linux-gnu avr-unknown-elf; do
    cpir="$TMPDIR/cross_${ct}.pir"
    if "$COBOL_BIN" --target="$ct" "$ROOT/tests/cobol/01_arith_ctrl.cob" -o "$cpir" && \
       "$PIRC" --target="$ct" --verify-hir "$cpir"; then
        echo "  PASS [cross:$ct] (PIR HIR verified)"
        PASS=$((PASS + 1))
    else
        echo "  FAIL [cross:$ct]"
        FAIL=$((FAIL + 1))
    fi
done

echo "[cobol-pir] Results: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
