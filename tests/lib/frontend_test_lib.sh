# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Shared Bash test helpers for upstream frontend bridge test runners
# (tests/{zig,dmd,nim,c2,c3,hare,v,blaise,fpc,fbc}/run_*_tests.sh).
#
# Usage:
#   SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
#   ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
#   . "$ROOT/tests/lib/frontend_test_lib.sh"

# shellcheck source=host_env.sh
. "$ROOT/tests/lib/host_env.sh"

# pir_fe_run <out_file> <err_file> <cmd...>
# Runs a command capturing stdout/stderr without losing the real exit status
# (avoids the bash `if ! cmd; then ... ($?)` pitfall where $? is always 0).
# Sets global PIR_FE_RC to the command's actual exit code and returns it.
pir_fe_run() {
    local _out="$1"
    local _err="$2"
    shift 2
    PIR_FE_RC=0
    "$@" >"$_out" 2>"$_err" || PIR_FE_RC=$?
    return "$PIR_FE_RC"
}

# pir_fe_run_quiet <err_file> <cmd...>
# Runs a command discarding stdout and capturing stderr into <err_file>.
# Sets global PIR_FE_RC to the command's actual exit code and returns it.
pir_fe_run_quiet() {
    local _err="$1"
    shift
    PIR_FE_RC=0
    "$@" >/dev/null 2>"$_err" || PIR_FE_RC=$?
    return "$PIR_FE_RC"
}

# pir_fe_diff_output <label> <expected_file> <actual_file>
# Compares <expected_file> vs <actual_file>; prints unified diff on mismatch.
pir_fe_diff_output() {
    local _label="$1"
    local _exp="$2"
    local _act="$3"
    if ! diff -u "$_exp" "$_act"; then
        echo "  FAIL: $_label output mismatch"
        return 1
    fi
    return 0
}

# pir_fe_check_debug_pir <pirc_bin> <pir_file> <label>
# Verifies that <pir_file> passes --verify-hir and contains .file and .loc lines.
pir_fe_check_debug_pir() {
    local _pirc="$1"
    local _pir="$2"
    local _label="$3"
    if ! "$_pirc" --verify-hir "$_pir"; then
        echo "  FAIL: $_label HIR verification failed"
        return 1
    fi
    if ! grep -q '^\.file ' "$_pir"; then
        echo "  FAIL: $_label missing .file directive"
        return 1
    fi
    if ! grep -q '^\s*\.loc ' "$_pir"; then
        echo "  FAIL: $_label missing .loc directive"
        return 1
    fi
    return 0
}

# pir_fe_check_cross_asm <pirc_bin> <target_triple> <pir_file> <asm_file> <label>
# Compiles <pir_file> to assembly for <target_triple> at -O2 and checks non-empty output.
pir_fe_check_cross_asm() {
    local _pirc="$1"
    local _triple="$2"
    local _pir="$3"
    local _asm="$4"
    local _label="$5"
    local _err="${_asm}.err"
    if ! "$_pirc" --verify-hir "$_pir" 2>"$_err"; then
        echo "  FAIL: $_label HIR verification failed"
        cat "$_err"
        return 1
    fi
    if ! "$_pirc" --target="$_triple" -O2 -S "$_pir" -o "$_asm" 2>"$_err"; then
        echo "  FAIL: $_label codegen failed for $_triple"
        cat "$_err"
        return 1
    fi
    if [ ! -s "$_asm" ]; then
        echo "  FAIL: $_label produced empty assembly for $_triple"
        return 1
    fi
    return 0
}

# pir_fe_summary <suite_name> <pass_count> <fail_count>
pir_fe_summary() {
    local _suite="$1"
    local _pass="$2"
    local _fail="$3"
    echo ""
    echo "============================================================"
    echo "$_suite summary: $_pass passed, $_fail failed"
    echo "============================================================"
    [ "$_fail" -eq 0 ]
}
