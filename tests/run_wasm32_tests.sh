#!/bin/sh
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# WebAssembly 32-bit (wasm32-unknown-unknown) backend verification gate:
#   1. Differential LIR interpreter oracle (wasm32-unknown-unknown -O0 & -O2)
#   2. WAT text emission (-S) & direct binary .wasm emission (-c --direct-obj)
#   3. Spec validation (WebAssembly.validate) & live V8 execution via Node.js
#   4. Byte-identical determinism check on both .wat and .wasm outputs

set -eu

BIN="${1:-./build/pirc-san}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_wasm32.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

NODE_BIN="${PIRC_NODE:-}"
if [ -z "$NODE_BIN" ]; then
    for cand in node /usr/local/bin/node /opt/homebrew/bin/node; do
        if command -v "$cand" >/dev/null 2>&1; then
            NODE_BIN="$cand"
            break
        fi
    done
fi

echo "[WASM32 gate] Runtime: NODE=${NODE_BIN:-none}"

# Tests requiring native setjmp/longjmp exception unwinding or 64-bit C ABI shims
# are validated with WebAssembly.validate() but skipped for live V8 execution.
is_validate_only() {
    case "$1" in
        16_pal_os_abi|22_mem_and_str_shims|audit_c1_obj_layout_and_relocs|audit_c2_arm64_macho_jt)
            return 0 ;;
        *)
            return 1 ;;
    esac
}

run_wasm_suite() {
    dir="$1"
    echo "[WASM32 gate] Compiling & verifying $dir/*.pir..."
    for f in "$dir"/*.pir; do
        [ -f "$f" ] || continue
        base="$(basename "$f" .pir)"

        # Skip target-specific files containing inline/naked assembly
        if grep -qE '(^[[:space:]]*\.asm([[:space:]]|$)|^\.proc.*,[[:space:]]*naked([^A-Za-z0-9_]|$))' "$f"; then
            continue
        fi

        # Reference interpreter run on wasm32 target (-O0)
        set +e
        "$BIN" --interp --target=wasm32-unknown-unknown -O0 "$f" >"$TMP_DIR/ref.out" 2>"$TMP_DIR/ref.err"
        ref_rc=$?
        set -e

        for opt in -O0 -O2; do
            if [ "$opt" = "-O2" ]; then
                set +e
                "$BIN" --interp --target=wasm32-unknown-unknown -O2 "$f" >"$TMP_DIR/o2.out" 2>"$TMP_DIR/o2.err"
                o2_rc=$?
                set -e
                if [ "$o2_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/o2.out"; then
                    echo "FAIL: WASM32 interp -O0 vs -O2 mismatch on $f (o0=$ref_rc o2=$o2_rc)"
                    FAIL=$((FAIL + 1))
                    continue
                fi
            fi

            wat="$TMP_DIR/${base}_${opt#-}.wat"
            wasm="$TMP_DIR/${base}_${opt#-}.wasm"

            if ! "$BIN" --target=wasm32-unknown-unknown "$opt" -S "$f" -o "$wat" 2>"$TMP_DIR/wat.err"; then
                echo "FAIL: WASM32 WAT emission ($opt) failed on $f:"
                cat "$TMP_DIR/wat.err"
                FAIL=$((FAIL + 1))
                continue
            fi
            if ! grep -q '^(module$' "$wat"; then
                echo "FAIL: WASM32 WAT missing '(module' header on $f"
                FAIL=$((FAIL + 1))
                continue
            fi

            if ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$f" -o "$wasm" 2>"$TMP_DIR/bin.err"; then
                echo "FAIL: WASM32 binary emission ($opt) failed on $f:"
                cat "$TMP_DIR/bin.err"
                FAIL=$((FAIL + 1))
                continue
            fi

            if [ -n "$NODE_BIN" ]; then
                if ! "$NODE_BIN" tests/wasm_run.mjs --validate-only "$wasm" 2>"$TMP_DIR/val.err"; then
                    echo "FAIL: WebAssembly.validate() rejected $f ($opt):"
                    cat "$TMP_DIR/val.err"
                    FAIL=$((FAIL + 1))
                    continue
                fi

                if ! is_validate_only "$base" && ! grep -q '"__pir_setjmp"' "$wat" && [ "$ref_rc" -ne 1 ] && [ "$ref_rc" -ne 134 ]; then
                    set +e
                    "$NODE_BIN" tests/wasm_run.mjs "$wasm" >"$TMP_DIR/run.out" 2>"$TMP_DIR/run.err"
                    run_rc=$?
                    set -e
                    if [ "$run_rc" -ne "$ref_rc" ] || ! cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/run.out"; then
                        echo "FAIL: WASM32 live V8 mismatch on $f ($opt): ref_rc=$ref_rc wasm_rc=$run_rc"
                        echo "  ref_out: $(cat "$TMP_DIR/ref.out")"
                        echo "  run_out: $(cat "$TMP_DIR/run.out")"
                        echo "  run_err: $(cat "$TMP_DIR/run.err")"
                        FAIL=$((FAIL + 1))
                        continue
                    fi
                fi
            fi

            PASS=$((PASS + 1))
        done
    done
}

run_wasm_suite tests/interp_exec
run_wasm_suite tests/hir_exec
run_wasm_suite tests/hir_m4_exec
run_wasm_suite tests/backend_stress

# Default arithmetic trap checks: flagless div_s/rem_s must trap on INT_MIN / -1
# for all integer widths (i8, i16, i32, i64), matching PIR's default [trap] semantics.
echo "[WASM32 gate] Checking default arithmetic traps (div_s/rem_s INT_MIN / -1)..."
check_wasm_trap() {
    name="$1"
    pir_body="$2"
    src="$TMP_DIR/trap_${name}.pir"
    wasm="$TMP_DIR/trap_${name}.wasm"
    printf '%s\n' "$pir_body" > "$src"
    if ! "$BIN" --target=wasm32-unknown-unknown -O0 --direct-obj -c "$src" -o "$wasm" 2>"$TMP_DIR/trap.err"; then
        echo "FAIL: WASM32 trap test [$name] compile failed:"
        cat "$TMP_DIR/trap.err"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" tests/wasm_run.mjs --validate-only "$wasm" 2>"$TMP_DIR/trap.err"; then
            echo "FAIL: WASM32 trap test [$name] invalid wasm"
            FAIL=$((FAIL + 1))
            return
        fi
        set +e
        "$NODE_BIN" tests/wasm_run.mjs "$wasm" >"$TMP_DIR/trap.out" 2>"$TMP_DIR/trap.err"
        trc=$?
        set -e
        if [ "$trc" -eq 0 ]; then
            echo "FAIL: WASM32 trap test [$name] returned 0 instead of trapping!"
            FAIL=$((FAIL + 1))
            return
        fi
    fi
    PASS=$((PASS + 1))
}

check_wasm_trap "div_s_i8" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i8 -128
    %b = const.i8 -1
    %q = div_s.i8 %a, %b
    %r = sext.i32 %q
    ret %r
.endproc'
check_wasm_trap "div_s_i16" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i16 -32768
    %b = const.i16 -1
    %q = div_s.i16 %a, %b
    %r = sext.i32 %q
    ret %r
.endproc'
check_wasm_trap "rem_s_i32" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i32 -2147483648
    %b = const.i32 -1
    %r = rem_s.i32 %a, %b
    ret %r
.endproc'
check_wasm_trap "rem_s_i64" '.proc export @main () : i32, cc "c"
entry:
    %a = const.i64 -9223372036854775808
    %b = const.i64 -1
    %r = rem_s.i64 %a, %b
    %r32 = trunc.i32 %r
    ret %r32
.endproc'

# Determinism check: compile twice and verify byte-identical .wat and .wasm
echo "[WASM32 gate] Checking byte-identical determinism..."
DET_SRC="tests/hir_exec/15_combined_hir_pipeline.pir"
"$BIN" --target=wasm32-unknown-unknown -O2 -S "$DET_SRC" -o "$TMP_DIR/det1.wat"
"$BIN" --target=wasm32-unknown-unknown -O2 -S "$DET_SRC" -o "$TMP_DIR/det2.wat"
"$BIN" --target=wasm32-unknown-unknown -O2 -c "$DET_SRC" -o "$TMP_DIR/det1.wasm"
"$BIN" --target=wasm32-unknown-unknown -O2 -c "$DET_SRC" -o "$TMP_DIR/det2.wasm"
if ! cmp -s "$TMP_DIR/det1.wat" "$TMP_DIR/det2.wat"; then
    echo "FAIL: WASM32 WAT output is non-deterministic"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi
if ! cmp -s "$TMP_DIR/det1.wasm" "$TMP_DIR/det2.wasm"; then
    echo "FAIL: WASM32 binary output is non-deterministic"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

# Regression checks for Audit Issues 01, 02, and 03:
#   - Issue 01: Function & weak-extern symbol byte offsets (addr & static .ptr) at -O0/-O2
#   - Issue 02: Strong .data extern requires host global import (and rejects static .ptr reloc)
#   - Issue 03: Exported data globals, data aliases, and conflicting export names (@memory)
echo "[WASM32 gate] Checking audit regressions (Issues 01, 02, 03)..."

# Issue 01: Function addresses and weak extern symbols preserve byte offsets
cat >"$TMP_DIR/audit_issue01.pir" <<'EOF'
.data weak extern @missing, i32

.proc @fn () : i32, nounwind, noinline
entry:
    ret 7
.endproc

.rodata @sym_ptrs, align 4
    .ptr @fn + 1
    .ptr @missing + 5
.enddata

.proc export @get_fn_base () : i32, cc "c", nounwind, noinline
entry:
    %p = addr @fn
    %i = ptrtoint.i32 %p
    ret %i
.endproc

.proc export @get_fn_plus1 () : i32, cc "c", nounwind, noinline
entry:
    %p = addr @fn + 1
    %i = ptrtoint.i32 %p
    ret %i
.endproc

.proc export @get_fn_minus1 () : i32, cc "c", nounwind, noinline
entry:
    %p = addr @fn - 1
    %i = ptrtoint.i32 %p
    ret %i
.endproc

.proc export @get_data_fn_plus1 () : i32, cc "c", nounwind, noinline
entry:
    %p = load.ptr @sym_ptrs, align 4
    %i = ptrtoint.i32 %p
    ret %i
.endproc

.proc export @get_missing_plus5 () : i32, cc "c", nounwind, noinline
entry:
    %p = addr @missing + 5
    %i = ptrtoint.i32 %p
    ret %i
.endproc

.proc export @get_data_missing_plus5 () : i32, cc "c", nounwind, noinline
entry:
    %p = load.ptr @sym_ptrs + 4, align 4
    %i = ptrtoint.i32 %p
    ret %i
.endproc
EOF

for opt in -O0 -O2; do
    i1_wat="$TMP_DIR/audit_issue01_${opt#-}.wat"
    i1_wasm="$TMP_DIR/audit_issue01_${opt#-}.wasm"
    if ! "$BIN" --target=wasm32-unknown-unknown "$opt" -S "$TMP_DIR/audit_issue01.pir" -o "$i1_wat" 2>"$TMP_DIR/i1.err" ||
       ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$TMP_DIR/audit_issue01.pir" -o "$i1_wasm" 2>"$TMP_DIR/i1.err"; then
        echo "FAIL: WASM32 Issue 01 compile ($opt) failed:"
        cat "$TMP_DIR/i1.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if ! grep -q 'i32\.const 5' "$i1_wat"; then
        echo "FAIL: WASM32 Issue 01 WAT ($opt) missing weak-extern offset i32.const 5"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" -e '
            const fs = require("node:fs");
            const assert = require("node:assert");
            const bytes = fs.readFileSync(process.argv[1]);
            assert.strictEqual(WebAssembly.validate(bytes), true);
            const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes));
            const base = inst.exports.get_fn_base();
            assert(base > 0, "expected nonzero function table slot");
            assert.strictEqual(inst.exports.get_fn_plus1(), base + 1);
            assert.strictEqual(inst.exports.get_fn_minus1(), base - 1);
            assert.strictEqual(inst.exports.get_data_fn_plus1(), base + 1);
            assert.strictEqual(inst.exports.get_missing_plus5(), 5);
            assert.strictEqual(inst.exports.get_data_missing_plus5(), 5);
        ' "$i1_wasm" 2>"$TMP_DIR/i1.err"; then
            echo "FAIL: WASM32 Issue 01 runtime assertion ($opt) failed:"
            cat "$TMP_DIR/i1.err"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

# Issue 02: Strong .data extern emits env.<name> global import and requires host binding
cat >"$TMP_DIR/audit_issue02.pir" <<'EOF'
.data extern @limit, i32

.proc export @read_limit () : i32, cc "c"
entry:
    %slot = alloca i32, align 4
    %v = load.i32 @limit, align 4
    store.i32 %v, %slot, align 4
    %r = load.i32 %slot, align 4
    ret %r
.endproc

.proc export @read_limit_off4 () : i32, cc "c"
entry:
    %p = addr @limit + 4
    %v = load.i32 %p, align 4
    ret %v
.endproc
EOF

for opt in -O0 -O2; do
    i2_wat="$TMP_DIR/audit_issue02_${opt#-}.wat"
    i2_wasm="$TMP_DIR/audit_issue02_${opt#-}.wasm"
    if ! "$BIN" --target=wasm32-unknown-unknown "$opt" -S "$TMP_DIR/audit_issue02.pir" -o "$i2_wat" 2>"$TMP_DIR/i2.err" ||
       ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$TMP_DIR/audit_issue02.pir" -o "$i2_wasm" 2>"$TMP_DIR/i2.err"; then
        echo "FAIL: WASM32 Issue 02 compile ($opt) failed:"
        cat "$TMP_DIR/i2.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if ! grep -q '(import "env" "limit" (global (;0;) i32))' "$i2_wat"; then
        echo "FAIL: WASM32 Issue 02 WAT ($opt) missing env.limit global import"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" -e '
            const fs = require("node:fs");
            const assert = require("node:assert");
            const bytes = fs.readFileSync(process.argv[1]);
            assert.strictEqual(WebAssembly.validate(bytes), true);
            const mod = new WebAssembly.Module(bytes);
            const imps = WebAssembly.Module.imports(mod);
            assert.strictEqual(imps.length, 1);
            assert.strictEqual(imps[0].module, "env");
            assert.strictEqual(imps[0].name, "limit");
            assert.strictEqual(imps[0].kind, "global");
            assert.throws(() => new WebAssembly.Instance(mod, {}), TypeError);
            assert.throws(() => new WebAssembly.Instance(mod, { env: {} }), WebAssembly.LinkError);
            const limitGlobal = new WebAssembly.Global({ value: "i32", mutable: false }, 512);
            const inst = new WebAssembly.Instance(mod, { env: { limit: limitGlobal } });
            const dv = new DataView(inst.exports.memory.buffer);
            dv.setInt32(512, 42, true);
            dv.setInt32(516, 99, true);
            assert.strictEqual(inst.exports.read_limit(), 42);
            assert.strictEqual(inst.exports.read_limit_off4(), 99);
        ' "$i2_wasm" 2>"$TMP_DIR/i2.err"; then
            echo "FAIL: WASM32 Issue 02 runtime assertion ($opt) failed:"
            cat "$TMP_DIR/i2.err"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

# Issue 02 negative: static data relocation referencing imported extern global must fail cleanly
cat >"$TMP_DIR/audit_issue02_bad_reloc.pir" <<'EOF'
.data extern @limit, i32
.data @bad_ptr, ptr, align 4
    .ptr @limit
.enddata
.proc export @main () : i32, cc "c"
entry:
    ret 0
.endproc
EOF

set +e
"$BIN" --target=wasm32-unknown-unknown -O0 --direct-obj -c "$TMP_DIR/audit_issue02_bad_reloc.pir" -o "$TMP_DIR/audit_issue02_bad_reloc.wasm" 2>"$TMP_DIR/i2_bad.err"
i2_bad_rc=$?
set -e
if [ "$i2_bad_rc" -eq 0 ] || ! grep -qi 'extern' "$TMP_DIR/i2_bad.err"; then
    echo "FAIL: WASM32 Issue 02 static reloc to extern global should fail with diagnostic (rc=$i2_bad_rc)"
    cat "$TMP_DIR/i2_bad.err"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

# Issue 03: Exported data globals, data aliases, and conflicting export names (@memory)
cat >"$TMP_DIR/audit_issue03_exports.pir" <<'EOF'
.data export @count, i32, align 4
    .i32 42
.enddata

.alias export @total, @count

.proc export @main () : i32, cc "c"
entry:
    %v = load.i32 @total, align 4
    ret %v
.endproc
EOF

for opt in -O0 -O2; do
    i3_wat="$TMP_DIR/audit_issue03_${opt#-}.wat"
    i3_wasm="$TMP_DIR/audit_issue03_${opt#-}.wasm"
    if ! "$BIN" --target=wasm32-unknown-unknown "$opt" -S "$TMP_DIR/audit_issue03_exports.pir" -o "$i3_wat" 2>"$TMP_DIR/i3.err" ||
       ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$TMP_DIR/audit_issue03_exports.pir" -o "$i3_wasm" 2>"$TMP_DIR/i3.err"; then
        echo "FAIL: WASM32 Issue 03 compile ($opt) failed:"
        cat "$TMP_DIR/i3.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" -e '
            const fs = require("node:fs");
            const assert = require("node:assert");
            const bytes = fs.readFileSync(process.argv[1]);
            assert.strictEqual(WebAssembly.validate(bytes), true);
            const mod = new WebAssembly.Module(bytes);
            const exps = WebAssembly.Module.exports(mod);
            const byName = Object.fromEntries(exps.map(e => [e.name, e.kind]));
            assert.deepStrictEqual(byName, {
                memory: "memory",
                main: "function",
                count: "global",
                total: "global"
            });
            const inst = new WebAssembly.Instance(mod);
            assert(inst.exports.count instanceof WebAssembly.Global);
            assert(inst.exports.total instanceof WebAssembly.Global);
            assert.strictEqual(inst.exports.count.value, inst.exports.total.value);
            assert(inst.exports.count.value >= 1024);
            const dv = new DataView(inst.exports.memory.buffer);
            assert.strictEqual(dv.getInt32(inst.exports.count.value, true), 42);
            assert.strictEqual(inst.exports.main(), 42);
        ' "$i3_wasm" 2>"$TMP_DIR/i3.err"; then
            echo "FAIL: WASM32 Issue 03 runtime assertion ($opt) failed:"
            cat "$TMP_DIR/i3.err"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

cat >"$TMP_DIR/audit_issue03_conflict.pir" <<'EOF'
.proc export @memory () : i32, cc "c"
entry:
    ret 0
.endproc
EOF

set +e
"$BIN" --target=wasm32-unknown-unknown -O0 --direct-obj -c "$TMP_DIR/audit_issue03_conflict.pir" -o "$TMP_DIR/audit_issue03_conflict.wasm" 2>"$TMP_DIR/i3_conf.err"
i3_conf_rc=$?
set -e
if [ "$i3_conf_rc" -eq 0 ] || ! grep -qi 'conflict' "$TMP_DIR/i3_conf.err"; then
    echo "FAIL: WASM32 Issue 03 export @memory conflict should fail with diagnostic (rc=$i3_conf_rc)"
    cat "$TMP_DIR/i3_conf.err"
    FAIL=$((FAIL + 1))
else
    PASS=$((PASS + 1))
fi

# Regression checks for Wasm Deep Scout Bugs W1, W2, and W3:
#   - W1: alloca_dyn & non-entry alloca.ptr preserve 16-byte $__stack_pointer alignment
#   - W2: call @fn : @Sig(...) handles matching & mismatched Wasm signatures cleanly
#   - W3: @raw"..." symbols containing ';)' or '(;' are sanitized in WAT block comments
echo "[WASM32 gate] Checking Wasm Deep Scout regressions (W1, W2, W3)..."

# W1: alloca_dyn 1, align 1 and non-entry alloca i8, align 1 keep $__stack_pointer 16-byte aligned
cat >"$TMP_DIR/audit_w1_alloca_align.pir" <<'EOF'
.proc @callee_align16 () : i32, nounwind, noinline
entry:
    %slot = alloca i64, align 16
    store.i64 0, %slot, align 16
    %i = ptrtoint.i32 %slot
    %rem = and.i32 %i, 15
    ret %rem
.endproc

.proc export @check_alloca_dyn () : i32, cc "c", nounwind, noinline
entry:
    %n = const.i32 1
    %p = alloca_dyn %n, align 1
    store.i8 7, %p, align 1
    %r = call @callee_align16()
    ret %r
.endproc

.proc export @check_non_entry_alloca () : i32, cc "c", nounwind, noinline
entry:
    jmp body
body:
    %p = alloca i8, align 1
    store.i8 9, %p, align 1
    %r = call @callee_align16()
    ret %r
.endproc
EOF

for opt in -O0 -O2; do
    w1_wasm="$TMP_DIR/audit_w1_${opt#-}.wasm"
    if ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$TMP_DIR/audit_w1_alloca_align.pir" -o "$w1_wasm" 2>"$TMP_DIR/w1.err"; then
        echo "FAIL: WASM32 W1 compile ($opt) failed:"
        cat "$TMP_DIR/w1.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" -e '
            const fs = require("node:fs");
            const assert = require("node:assert");
            const bytes = fs.readFileSync(process.argv[1]);
            assert.strictEqual(WebAssembly.validate(bytes), true);
            const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes));
            assert.strictEqual(inst.exports.check_alloca_dyn(), 0);
            assert.strictEqual(inst.exports.check_non_entry_alloca(), 0);
        ' "$w1_wasm" 2>"$TMP_DIR/w1.err"; then
            echo "FAIL: WASM32 W1 runtime assertion ($opt) failed:"
            cat "$TMP_DIR/w1.err"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

# W2: Direct calls with signature override `call @fn : @Sig(...)` (matching & mismatched Wasm sigs)
cat >"$TMP_DIR/audit_w2_call_sig_override.pir" <<'EOF'
.sig @MatchSig (i32) : i32
.sig @MismatchSig (i32, i32) : i64

.proc @target_fn (%x: i32) : i32, nounwind, noinline
entry:
    %r = add.i32 %x, 10
    ret %r
.endproc

.proc export @call_match (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %r = call @target_fn : @MatchSig(%x)
    ret %r
.endproc

.proc export @call_mismatch (%a: i32, %b: i32) : i64, cc "c", nounwind, noinline
entry:
    %r = call @target_fn : @MismatchSig(%a, %b)
    ret %r
.endproc
EOF

for opt in -O0 -O2; do
    w2_wat="$TMP_DIR/audit_w2_${opt#-}.wat"
    w2_wasm="$TMP_DIR/audit_w2_${opt#-}.wasm"
    if ! "$BIN" --target=wasm32-unknown-unknown "$opt" -S "$TMP_DIR/audit_w2_call_sig_override.pir" -o "$w2_wat" 2>"$TMP_DIR/w2.err" ||
       ! "$BIN" --target=wasm32-unknown-unknown "$opt" --direct-obj -c "$TMP_DIR/audit_w2_call_sig_override.pir" -o "$w2_wasm" 2>"$TMP_DIR/w2.err"; then
        echo "FAIL: WASM32 W2 compile ($opt) failed:"
        cat "$TMP_DIR/w2.err"
        FAIL=$((FAIL + 1))
        continue
    fi
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" -e '
            const fs = require("node:fs");
            const assert = require("node:assert");
            const bytes = fs.readFileSync(process.argv[1]);
            assert.strictEqual(WebAssembly.validate(bytes), true);
            const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes));
            assert.strictEqual(inst.exports.call_match(32), 42);
            assert.throws(() => inst.exports.call_mismatch(1, 2), WebAssembly.RuntimeError);
        ' "$w2_wasm" 2>"$TMP_DIR/w2.err"; then
            echo "FAIL: WASM32 W2 runtime assertion ($opt) failed:"
            cat "$TMP_DIR/w2.err"
            FAIL=$((FAIL + 1))
            continue
        fi
    fi
    PASS=$((PASS + 1))
done

# W3: @raw"..." symbols containing ';)' or '(;' must be sanitized inside WAT block comments
cat >"$TMP_DIR/audit_w3_wat_comment_escape.pir" <<'EOF'
.data export @raw"g;)h", i32, align 4
    .i32 123
.enddata

.proc export @raw"a;)b" () : i32, cc "c", nounwind, noinline
entry:
    %v = load.i32 @raw"g;)h", align 4
    ret %v
.endproc
EOF

w3_wat="$TMP_DIR/audit_w3.wat"
w3_wasm="$TMP_DIR/audit_w3.wasm"
if ! "$BIN" --target=wasm32-unknown-unknown -O0 -S "$TMP_DIR/audit_w3_wat_comment_escape.pir" -o "$w3_wat" 2>"$TMP_DIR/w3.err" ||
   ! "$BIN" --target=wasm32-unknown-unknown -O0 --direct-obj -c "$TMP_DIR/audit_w3_wat_comment_escape.pir" -o "$w3_wasm" 2>"$TMP_DIR/w3.err"; then
    echo "FAIL: WASM32 W3 compile failed:"
    cat "$TMP_DIR/w3.err"
    FAIL=$((FAIL + 1))
elif ! grep -q '(;0 a__b;)' "$w3_wat" || ! grep -q '(;1 g__h;)' "$w3_wat" ||
     grep -qE '\(;[^;]*;\)[^)]*;\)' "$w3_wat"; then
    echo "FAIL: WASM32 W3 WAT comment sanitization failed:"
    cat "$w3_wat"
    FAIL=$((FAIL + 1))
else
    if [ -n "$NODE_BIN" ]; then
        if ! "$NODE_BIN" -e '
            const fs = require("node:fs");
            const assert = require("node:assert");
            const bytes = fs.readFileSync(process.argv[1]);
            assert.strictEqual(WebAssembly.validate(bytes), true);
            const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes));
            assert.strictEqual(inst.exports["a;)b"](), 123);
            assert(inst.exports["g;)h"] instanceof WebAssembly.Global);
        ' "$w3_wasm" 2>"$TMP_DIR/w3.err"; then
            echo "FAIL: WASM32 W3 runtime assertion failed:"
            cat "$TMP_DIR/w3.err"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    else
        PASS=$((PASS + 1))
    fi
fi

echo "[WASM32 gate] Summary: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ]
