#!/bin/sh
# Automated DWARF & CodeView end-to-end variable and frame debugging test suite.
# Usage: sh tests/run_debug_tests.sh [path/to/pirc]

set -u

PIRC="${1:-./build/pirc-san}"
if [ ! -x "$PIRC" ]; then
    echo "FAIL: pirc binary not found or not executable: $PIRC"
    exit 1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_dbg_tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

ok() {
    echo "  PASS: $1"
    PASS=$((PASS + 1))
}

fail() {
    echo "  FAIL: $1"
    FAIL=$((FAIL + 1))
}

verify_dwarf_obj() {
    obj="$1"
    label="$2"
    vout="$TMP_DIR/verify.txt"
    dout="$TMP_DIR/dinfo.txt"

    if ! dwarfdump --verify "$obj" >"$vout" 2>&1; then
        fail "$label: dwarfdump --verify returned non-zero"
        cat "$vout"
        return 1
    fi
    if grep -Ei 'error:|warning:' "$vout" >/dev/null 2>&1; then
        fail "$label: dwarfdump --verify reported errors/warnings"
        cat "$vout"
        return 1
    fi
    dwarfdump --debug-info "$obj" >"$dout" 2>&1
    if ! grep -Fq "DW_AT_frame_base" "$dout"; then
        fail "$label: missing DW_AT_frame_base in debug_info"
        cat "$dout"
        return 1
    fi
    if ! grep -Fq "DW_AT_location" "$dout"; then
        fail "$label: missing DW_AT_location in debug_info"
        cat "$dout"
        return 1
    fi
    ok "$label (dwarfdump --verify clean + DW_AT_frame_base + DW_AT_location)"
    return 0
}

TEST_FILES="tests/debug/01_scalars_and_structs.pir tests/debug/02_multiframe_and_mem2reg.pir"
HOST_OS="$(uname -s)"
HOST_ARCH="$(uname -m)"

echo "=== [Debug Suite] Verifying PIR HIR syntax ==="
for f in $TEST_FILES; do
    if "$PIRC" --verify-hir "$f" >/dev/null 2>&1; then
        ok "verify-hir $f"
    else
        fail "verify-hir $f"
    fi
done

echo "=== [Debug Suite 1] Mach-O ARM64 (aarch64-apple-darwin) -O0 & -O2 ==="
for f in $TEST_FILES; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        obj="$TMP_DIR/${base}_a64_${opt#-}.o"
        if ! "$PIRC" --target=aarch64-apple-darwin "$opt" -c "$f" -o "$obj" >"$TMP_DIR/err.txt" 2>&1; then
            fail "aarch64-apple-darwin $opt compile $base"
            cat "$TMP_DIR/err.txt"
            continue
        fi
        if command -v dwarfdump >/dev/null 2>&1; then
            verify_dwarf_obj "$obj" "Mach-O ARM64 $base $opt"
        else
            ok "Mach-O ARM64 $base $opt compile (dwarfdump unavailable)"
        fi

        if [ "$HOST_OS" = "Darwin" ] && [ "$HOST_ARCH" = "arm64" ]; then
            exe="$TMP_DIR/${base}_a64_${opt#-}"
            if ! clang -target aarch64-apple-darwin "$obj" -o "$exe" >"$TMP_DIR/err.txt" 2>&1; then
                fail "Mach-O ARM64 $base $opt link"
                cat "$TMP_DIR/err.txt"
                continue
            fi
            if ! "$exe"; then
                fail "Mach-O ARM64 $base $opt runtime exit code != 0"
                continue
            fi
            ok "Mach-O ARM64 $base $opt native execution (rc=0)"

            if command -v lldb >/dev/null 2>&1 && [ "$base" = "02_multiframe_and_mem2reg" ]; then
                lout="$TMP_DIR/lldb_${base}_${opt#-}.txt"
                lldb -b -o "b inner" -o "run" -o "frame variable" -o "bt" -o "c" "$exe" >"$lout" 2>&1 || true
                if grep -Eq '\(int\) a = 17' "$lout" && \
                   grep -Eq '\(int\) b = 25' "$lout" && \
                   grep -Eq '\(int\) sum = 42' "$lout" && \
                   grep -Fq 'inner' "$lout" && \
                   grep -Fq 'outer' "$lout" && \
                   grep -Fq 'main' "$lout" && \
                   grep -Fq 'exited with status = 0' "$lout"; then
                    ok "Mach-O ARM64 lldb $base $opt (a=17, b=25, sum=42, bt inner->outer->main)"
                else
                    fail "Mach-O ARM64 lldb $base $opt mismatch"
                    cat "$lout"
                fi
            fi

            if command -v lldb >/dev/null 2>&1 && [ "$base" = "01_scalars_and_structs" ] && [ "$opt" = "-O0" ]; then
                lout="$TMP_DIR/lldb_${base}_O0.txt"
                lldb -b -o "b calc_packet" -o "run" -o "frame variable" -o "bt" -o "c" "$exe" >"$lout" 2>&1 || true
                if grep -Eq 'px = 10' "$lout" && \
                   grep -Eq 'py = 20' "$lout" && \
                   grep -Eq 'x = 10' "$lout" && \
                   grep -Eq 'y = 20' "$lout" && \
                   grep -Eq 'flags = 5' "$lout" && \
                   grep -Eq 'tag = 3' "$lout" && \
                   grep -Eq 'col = COLOR_GREEN' "$lout" && \
                   grep -Fq 'calc_packet' "$lout" && \
                   grep -Fq 'main' "$lout" && \
                   grep -Fq 'exited with status = 0' "$lout"; then
                    ok "Mach-O ARM64 lldb $base -O0 (px=10, py=20, Packet{x=10,y=20,flags=5,tag=3}, col=COLOR_GREEN)"
                else
                    fail "Mach-O ARM64 lldb $base -O0 mismatch"
                    cat "$lout"
                fi
            fi
        fi
    done
done

echo "=== [Debug Suite 2] Mach-O x86-64 (x86_64-apple-darwin) -O0 & -O2 ==="
for f in $TEST_FILES; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        obj="$TMP_DIR/${base}_x64_macho_${opt#-}.o"
        if ! "$PIRC" --target=x86_64-apple-darwin "$opt" -c "$f" -o "$obj" >"$TMP_DIR/err.txt" 2>&1; then
            fail "x86_64-apple-darwin $opt compile $base"
            cat "$TMP_DIR/err.txt"
            continue
        fi
        if command -v dwarfdump >/dev/null 2>&1; then
            verify_dwarf_obj "$obj" "Mach-O x86-64 $base $opt"
        else
            ok "Mach-O x86-64 $base $opt compile"
        fi
    done
done

echo "=== [Debug Suite 3] ELF x86-64 (x86_64-unknown-linux-gnu) -O0 & -O2 ==="
for f in $TEST_FILES; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/${base}_x64_elf_${opt#-}.s"
        obj="$TMP_DIR/${base}_x64_elf_${opt#-}.o"
        if ! "$PIRC" --target=x86_64-unknown-linux-gnu "$opt" -S "$f" -o "$asm" >"$TMP_DIR/err.txt" 2>&1; then
            fail "x86_64-unknown-linux-gnu $opt asm $base"
            cat "$TMP_DIR/err.txt"
            continue
        fi
        if grep -Fq '.section .debug_abbrev' "$asm" && \
           grep -Fq '.section .debug_info' "$asm" && \
           grep -Fq '.cfi_def_cfa_offset 16' "$asm" && \
           grep -Fq '.cfi_def_cfa_register rbp' "$asm" && \
           grep -Fq 'prologue_end' "$asm"; then
            ok "ELF x86-64 $base $opt asm DWARF + CFI directives"
        else
            fail "ELF x86-64 $base $opt asm missing DWARF/CFI directives"
            continue
        fi
        if clang -target x86_64-unknown-linux-gnu -c "$asm" -o "$obj" >"$TMP_DIR/err.txt" 2>&1; then
            if command -v dwarfdump >/dev/null 2>&1; then
                verify_dwarf_obj "$obj" "ELF x86-64 $base $opt"
            fi
        else
            echo "  NOTE: clang could not assemble ELF x86-64 object; skipped ELF dwarfdump"
        fi
    done
done

echo "=== [Debug Suite 4] ELF RV64 (riscv64-unknown-linux-gnu) -O0 & -O2 ==="
for f in $TEST_FILES; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/${base}_rv64_elf_${opt#-}.s"
        if ! "$PIRC" --target=riscv64-unknown-linux-gnu "$opt" -S "$f" -o "$asm" >"$TMP_DIR/err.txt" 2>&1; then
            fail "riscv64-unknown-linux-gnu $opt asm $base"
            cat "$TMP_DIR/err.txt"
            continue
        fi
        if grep -Fq '.section .debug_abbrev' "$asm" && \
           grep -Fq '.section .debug_info' "$asm" && \
           grep -Fq '.cfi_def_cfa s0, 0' "$asm" && \
           grep -Fq '.byte 1, 0x58' "$asm" && \
           grep -Fq 'prologue_end' "$asm"; then
            ok "ELF RV64 $base $opt asm DWARF + frame_base(s0) + CFI directives"
        else
            fail "ELF RV64 $base $opt asm missing DWARF/CFI directives"
        fi
    done
done

echo "=== [Debug Suite 5] Windows COFF (x86_64-pc-windows-msvc) CodeView -O0 & -O2 ==="
for f in $TEST_FILES; do
    base="$(basename "$f" .pir)"
    for opt in -O0 -O2; do
        asm="$TMP_DIR/${base}_win64_${opt#-}.s"
        if ! "$PIRC" --target=x86_64-pc-windows-msvc "$opt" -S "$f" -o "$asm" >"$TMP_DIR/err.txt" 2>&1; then
            fail "x86_64-pc-windows-msvc $opt asm $base"
            cat "$TMP_DIR/err.txt"
            continue
        fi
        if grep -Fq '.section .debug$T' "$asm" && \
           grep -Fq '.section .debug$S' "$asm" && \
           grep -Fq '0x113E' "$asm" && \
           (grep -Fq '0x1142' "$asm" || grep -Fq '0x1141' "$asm"); then
            ok "Windows COFF $base $opt CodeView (.debug\$T + .debug\$S + S_LOCAL + S_DEFRANGE_*)"
        else
            fail "Windows COFF $base $opt missing CodeView sections/records"
        fi
    done
done

if [ -x "./frontends/cc-pir/cc-pir" ] && [ "$(uname -s)" = "Darwin" ] && [ "$(uname -m)" = "arm64" ]; then
    echo "=== [Debug Suite 6] C Frontend End-to-End (cc-pir -g -> pirc -> dwarfdump + lldb) ==="
    CDBG_SRC="$TMP_DIR/c_demo.c"
    CDBG_OBJ="$TMP_DIR/c_demo.o"
    CDBG_EXE="$TMP_DIR/c_demo"
    cat > "$CDBG_SRC" <<'EOF'
struct Pair { int x; int y; };
enum Mode { MODE_OFF = 0, MODE_ON = 7 };
__attribute__((noinline))
int compute(struct Pair p, enum Mode m, int scale) {
    int sum = p.x + p.y;
    int res = sum * scale + (int)m;
    return res;
}
int main(void) {
    struct Pair pt = { 12, 30 };
    int ans = compute(pt, MODE_ON, 2);
    return ans == 91 ? 0 : 1;
}
EOF
    if ./frontends/cc-pir/cc-pir -g -O0 --pirc="$PIRC" -c "$CDBG_SRC" -o "$CDBG_OBJ" 2>"$TMP_DIR/cdbg.err"; then
        if dwarfdump --verify "$CDBG_OBJ" >"$TMP_DIR/cdbg_ver.out" 2>&1; then
            echo "  PASS: cc-pir -g dwarfdump --verify clean"
            PASS=$((PASS + 1))
        else
            echo "  FAIL: cc-pir -g dwarfdump --verify failed:"
            cat "$TMP_DIR/cdbg_ver.out"
            FAIL=$((FAIL + 1))
        fi
        if cc "$CDBG_OBJ" -o "$CDBG_EXE" 2>"$TMP_DIR/cdbg_ld.err" && "$CDBG_EXE"; then
            if command -v lldb >/dev/null 2>&1; then
                lldb -b -o "b compute" -o "run" -o "frame variable" -o "bt" -o "c" "$CDBG_EXE" >"$TMP_DIR/cdbg_lldb.out" 2>&1
                if grep -q "x = 12, y = 30" "$TMP_DIR/cdbg_lldb.out" && \
                   grep -q "MODE_ON" "$TMP_DIR/cdbg_lldb.out" && \
                   grep -q "scale = 2" "$TMP_DIR/cdbg_lldb.out" && \
                   grep -q "main" "$TMP_DIR/cdbg_lldb.out"; then
                    echo "  PASS: cc-pir -g live lldb (Pair{x=12,y=30}, m=MODE_ON, scale=2, bt compute->main)"
                    PASS=$((PASS + 1))
                else
                    echo "  FAIL: cc-pir -g live lldb check:"
                    cat "$TMP_DIR/cdbg_lldb.out"
                    FAIL=$((FAIL + 1))
                fi
            fi
        else
            echo "  FAIL: cc-pir -g link/exec failed:"
            cat "$TMP_DIR/cdbg_ld.err"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "  FAIL: cc-pir -g compile failed:"
        cat "$TMP_DIR/cdbg.err"
        FAIL=$((FAIL + 1))
    fi
fi

echo "========================================="
echo "Debug test suite summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
