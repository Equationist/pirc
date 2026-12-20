#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

TDIR="$ROOT/tests/ada83"
ADA_CC="$ROOT/frontends/ada-pir/ada-pir"
PIRC="${PIRC:-$ROOT/build/pirc}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
WITH_GNAT="${WITH_GNAT:-0}"
GNAT_LARGS="$(pir_gnat_largs)"

ADA_CFGS=("$TARGET:-O0" "$TARGET:-O2")
if [ "$TARGET" = "aarch64-apple-darwin" ] && pir_has_rosetta; then
    ADA_CFGS+=("x86_64-apple-darwin:-O2")
fi

ada_cc_arch_flags() {
    case "$1" in
        aarch64-apple-darwin) echo "-arch arm64" ;;
        x86_64-apple-darwin)  echo "-arch x86_64" ;;
        *)                    echo "" ;;
    esac
}

ada_rt_suffix() {
    case "$1" in
        x86_64-*) echo "x64" ;;
        *)        echo "arm64" ;;
    esac
}

ada_rt_link_args() {
    local tgt="$1"
    local rtdir="$ROOT/frontends/ada-pir/build"
    local tinfo os="" pal=""
    tinfo="$("$PIRC" --target="$tgt" --print-target-info 2>/dev/null || true)"
    while IFS='=' read -r _k _v; do
        _v="${_v%$'\r'}"
        case "$_k" in
            os)  os="$_v" ;;
            pal) pal="$_v" ;;
        esac
    done <<< "$tinfo"
    local safe_tgt
    safe_tgt="$(printf '%s' "$tgt" | tr -c 'A-Za-z0-9_' '_')"
    local rt_sfx
    rt_sfx="$(ada_rt_suffix "$tgt")"
    if [ "$os" = "macos" ] && [ -f "$rtdir/ada_rt_${rt_sfx}.o" ]; then
        printf '%s\n' \
            "$rtdir/ada_rt_${rt_sfx}.o" \
            "$rtdir/ada_io_${rt_sfx}.o" \
            "$rtdir/ada_task_${rt_sfx}.o" \
            "$rtdir/pir_rt_${rt_sfx}.o" \
            "$rtdir/pir_os_${rt_sfx}.o"
    elif [ -f "$rtdir/rt_cache/${safe_tgt}/.ready" ]; then
        printf '%s\n' \
            "$rtdir/rt_cache/${safe_tgt}/ada_rt_core.o" \
            "$rtdir/rt_cache/${safe_tgt}/ada_rt_pir.o" \
            "$rtdir/rt_cache/${safe_tgt}/ada_rt_flt.o" \
            "$rtdir/rt_cache/${safe_tgt}/ada_rt_io.o" \
            "$rtdir/rt_cache/${safe_tgt}/ada_rt_task.o" \
            "$rtdir/rt_cache/${safe_tgt}/pir_rt.o" \
            "$rtdir/rt_cache/${safe_tgt}/pir_os.o"
    fi
    case "$pal" in
        win32|baremetal|uefi) ;;
        *) printf '%s\n' "-lm" ;;
    esac
    if [ "$pal" = "posix" ]; then
        printf '%s\n' "-lpthread"
    fi
}

run_ada_bin() {
    local tgt="$1"; shift
    if [ "$tgt" = "x86_64-apple-darwin" ] && [ "$PIR_HOST_ARCH_NORM" != "x86_64" ]; then
        arch -x86_64 "$@"
    else
        "$@"
    fi
}

TMP="$(mktemp -d "${TMPDIR:-/tmp}/ada83_tests.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

run_case() {
    local name="$1"
    shift
    local srcs=("$@")

    local ref_out=""
    if [ "$WITH_GNAT" = "1" ]; then
        local gdir="$TMP/gnat_${name}"
        mkdir -p "$gdir"
        local last_src=""
        for s in "${srcs[@]}"; do
            local b="$(basename "$s")"
            # GNAT expects .adb for body/main unless -gnatf; copy .ada -> <unit>.adb
            if [[ "$b" == *.ada ]]; then
                local unit
                unit="$(awk '/^procedure / {print tolower($2); exit}' "$s")"
                cp "$s" "$gdir/${unit}.adb"
                last_src="${unit}.adb"
            else
                cp "$s" "$gdir/$b"
                last_src="$b"
            fi
        done
        if ! (cd "$gdir" && gnatmake -q -gnat83 -O2 "$last_src" -o "$gdir/gnat_bin" $GNAT_LARGS) 2>"$TMP/gnat.err"; then
            echo "FAIL [$name] GNAT compile error:"
            cat "$TMP/gnat.err"
            FAIL=$((FAIL + 1))
            return
        fi
        "$gdir/gnat_bin" >"$TMP/${name}_gnat.out"
        ref_out="$TMP/${name}_gnat.out"
    fi

    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        if ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" "${srcs[@]}" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi

        if [ -z "$ref_out" ]; then
            ref_out="$out"
            PASS=$((PASS + 1))
        elif ! cmp -s "$ref_out" "$out"; then
            echo "FAIL [$name $tgt $opt] output mismatch vs reference!"
            diff -u "$ref_out" "$out" || true
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
    echo "  PASS $name"
}

run_neg_case() {
    local name="$1"
    local src="$2"
    local bin="$TMP/neg_${name}"
    local err="$TMP/neg_${name}.err"
    local rc=0
    "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 "$src" -o "$bin" >"$err" 2>&1 || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "FAIL [neg:$name] unexpectedly compiled cleanly!"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$rc" -ge 128 ] || grep -q "ABORTING\|unhandled exception\|PROGRAM_ERROR\|CONSTRAINT_ERROR\|ASSERTION_ERROR" "$err"; then
        echo "FAIL [neg:$name] compiler crashed/ICE (rc=$rc):"
        cat "$err"
        FAIL=$((FAIL + 1))
        return
    fi
    PASS=$((PASS + 1))
}

run_multi_sep_case() {
    local name="multi_sep"
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local ldir="$TMP/${name}_lib_${tgt}_${opt#-}"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        mkdir -p "$ldir"
        if ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$TDIR/multi/multi_sep_pkg.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$TDIR/multi/multi_sep_pkg.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$TDIR/multi/multi_sep_subunits.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$TDIR/multi/multi_sep_main.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" --bind multi_sep_main -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile/bind failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "MULTI_SEP_OK" "$out"; then
            echo "FAIL [$name $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done

    # Also test binder obsolescence rejection after spec recompilation (P3-5.13/14)
    local odir="$TMP/multi_obs_lib"
    mkdir -p "$odir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$odir" -c "$TDIR/multi/multi_sep_pkg.ads" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$odir" -c "$TDIR/multi/multi_sep_pkg.adb" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$odir" -c "$TDIR/multi/multi_sep_subunits.adb" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$odir" -c "$TDIR/multi/multi_sep_main.adb" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$odir" -c "$TDIR/multi/multi_sep_pkg.ads" 2>/dev/null; then
        if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$odir" --bind multi_sep_main -o "$TMP/obs_bin" 2>/dev/null; then
            echo "FAIL [multi_sep_obsolete] binder failed to reject obsolete client after spec recompile!"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    else
        echo "FAIL [multi_sep_obsolete] setup failed"
        FAIL=$((FAIL + 1))
    fi
    echo "  PASS $name"
}

run_c_iface_case() {
    local name="22_c_iface"
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local cc_arch
        cc_arch="$(ada_cc_arch_flags "$tgt")"
        local cobj="$TMP/c_iface_${tgt}.o"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        if ! cc -std=c99 -O2 $cc_arch -c "$TDIR/c_iface_helper.c" -o "$cobj" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" "$TDIR/22_c_interface_test.ada" "$cobj" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile/link failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "C_INTERFACE_OK" "$out"; then
            echo "FAIL [$name $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
    echo "  PASS $name"
}

run_p4_driver_case() {
    # P4-2: Test driver CLI hardening & atomic -L rollback on failed compilation
    if "$ADA_CC" --help >/dev/null 2>&1; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [p4_driver_help] --help did not exit 0"
        FAIL=$((FAIL + 1))
    fi
    if "$ADA_CC" -o >/dev/null 2>&1; then
        echo "FAIL [p4_driver_missing_arg] -o with missing arg did not fail"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
    local rdir="$TMP/p4_rollback_lib"
    mkdir -p "$rdir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$rdir" -c "$TDIR/multi/multi_sep_pkg.ads" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$rdir" -c "$TDIR/multi/multi_sep_pkg.adb" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$rdir" -c "$TDIR/multi/multi_sep_subunits.adb" 2>/dev/null &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$rdir" -c "$TDIR/multi/multi_sep_main.adb" 2>/dev/null; then
        "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$rdir" -c "$TDIR/neg/n53_multi_error_sigpipe.ada" >/dev/null 2>&1 || true
        if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 -L "$rdir" --bind multi_sep_main -o "$TMP/rb_bin" 2>/dev/null &&
           "$TMP/rb_bin" | grep -qx "MULTI_SEP_OK"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [p4_lib_rollback] failed compile corrupted persistent -L library!"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "FAIL [p4_lib_rollback] setup failed"
        FAIL=$((FAIL + 1))
    fi
    echo "  PASS p4_driver"
}

run_p5_driver_binder_case() {
    # P5-R6: Driver CLI hardening + >96-char library main symbol parity + user-named ACVC support unit
    if "$ADA_CC" --lib="" "$TDIR/01_checked_arith_and_exceptions.ada" >/dev/null 2>&1; then
        echo "FAIL [p5_driver_empty_lib] --lib=\"\" did not fail"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
    if "$ADA_CC" -c --emit-pir "$TDIR/01_checked_arith_and_exceptions.ada" >/dev/null 2>&1; then
        echo "FAIL [p5_driver_c_emit_pir] -c --emit-pir did not fail"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
    # >96-char library main procedure compiled with -L -c and bound with --bind
    local ldir="$TMP/p5_long_main_lib"
    local long_name="p5_very_long_library_main_procedure_identifier_exceeding_ninety_six_characters_for_fnv1a_symbol_hash_check"
    mkdir -p "$ldir"
    cat >"$TMP/long_main.ada" <<EOF
with Text_IO; use Text_IO;
procedure ${long_name} is
begin
   Put_Line ("LONG_MAIN_OK");
end ${long_name};
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir" -c "$TMP/long_main.ada" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir" --bind "$long_name" -o "$TMP/long_main_bin" 2>"$TMP/cc.err" &&
       "$TMP/long_main_bin" | grep -qx "LONG_MAIN_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [p5_long_main_bind] >96-char main procedure bind/run failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi
    # User-defined package named Check_File must be elaborated and linked cleanly
    local udir="$TMP/p5_user_checkfile_lib"
    mkdir -p "$udir"
    cat >"$TMP/check_file.ads" <<'EOF'
package Check_File is
   Val : Integer := 41;
end Check_File;
EOF
    cat >"$TMP/use_cf.adb" <<'EOF'
with Text_IO; use Text_IO;
with Check_File;
procedure Use_CF is
begin
   if Check_File.Val = 41 then
      Put_Line ("USER_CHECK_FILE_OK");
   end if;
end Use_CF;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$udir" -c "$TMP/check_file.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$udir" -c "$TMP/use_cf.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$udir" --bind use_cf -o "$TMP/use_cf_bin" 2>"$TMP/cc.err" &&
       "$TMP/use_cf_bin" | grep -qx "USER_CHECK_FILE_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [p5_user_check_file] user-defined Check_File bind/run failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi
    echo "  PASS p5_driver_binder"
}

run_p6_driver_binder_case() {
    # P6-W8: Unified sanitizer (operator vs Op_Plus), soft generic Insts ordering,
    # bodyless library package_inst task activation, strict UNITS.IDX, single-file multi-CU checks.
    local ldir1="$TMP/p6_gen_op_lib"
    mkdir -p "$ldir1"
    cat >"$TMP/p6_gop.ads" <<'EOF'
package P6_Gop is
   type Box is record
      V : Integer;
   end record;
   function "+" (A, B : Box) return Integer;
   function Op_Plus (A, B : Box) return Integer;
end P6_Gop;
EOF
    cat >"$TMP/p6_gop.adb" <<'EOF'
package body P6_Gop is
   function "+" (A, B : Box) return Integer is
   begin
      return A.V + B.V;
   end "+";
   function Op_Plus (A, B : Box) return Integer is
   begin
      return A.V * 10 + B.V;
   end Op_Plus;
end P6_Gop;
EOF
    cat >"$TMP/p6_use_gop.adb" <<'EOF'
with Text_IO; use Text_IO;
with P6_Gop; use P6_Gop;
procedure P6_Use_Gop is
   X : Box := (V => 3);
   Y : Box := (V => 4);
begin
   if (X + Y) = 7 and then Op_Plus (X, Y) = 34 then
      Put_Line ("P6_GEN_OP_OK");
   end if;
end P6_Use_Gop;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir1" -c "$TMP/p6_gop.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir1" -c "$TMP/p6_gop.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir1" -c "$TMP/p6_use_gop.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir1" --bind p6_use_gop -o "$TMP/p6_gop_bin" 2>"$TMP/cc.err" &&
       "$TMP/p6_gop_bin" | grep -qx "P6_GEN_OP_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [p6_gen_op_sanitize] operator + Op_Plus non-collision failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # W8.3 + W8.4: Library generic package with body + task object instantiated WITHOUT pragma Elaborate
    local ldir2="$TMP/p6_soft_task_lib"
    mkdir -p "$ldir2"
    cat >"$TMP/z_gen_task.ads" <<'EOF'
generic
   V : Integer;
package Z_Gen_Task is
   task Worker is
      entry Get (X : out Integer);
   end Worker;
end Z_Gen_Task;
EOF
    cat >"$TMP/z_gen_task.adb" <<'EOF'
package body Z_Gen_Task is
   task body Worker is
   begin
      accept Get (X : out Integer) do
         X := V * 2;
      end Get;
   end Worker;
end Z_Gen_Task;
EOF
    cat >"$TMP/a_inst_task.ads" <<'EOF'
with Z_Gen_Task;
package A_Inst_Task is new Z_Gen_Task (V => 21);
EOF
    cat >"$TMP/p6_main_task.adb" <<'EOF'
with Text_IO; use Text_IO;
with A_Inst_Task;
procedure P6_Main_Task is
   R : Integer := 0;
begin
   A_Inst_Task.Worker.Get (R);
   if R = 42 then
      Put_Line ("P6_SOFT_TASK_OK");
   end if;
end P6_Main_Task;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir2" -c "$TMP/z_gen_task.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir2" -c "$TMP/z_gen_task.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir2" -c "$TMP/a_inst_task.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir2" -c "$TMP/p6_main_task.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir2" --bind p6_main_task -o "$TMP/p6_soft_task_bin" 2>"$TMP/cc.err" &&
       "$TMP/p6_soft_task_bin" | grep -qx "P6_SOFT_TASK_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [p6_soft_inst_task] soft generic elab / library package_inst task activation failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # W8.6: Truncated UNITS.IDX must be rejected by ada83_bind
    local badidx="$TMP/p6_bad_idx"
    mkdir -p "$badidx/ADA__LIB"
    printf 'U|1|procedure_body|main\n' > "$badidx/ADA__LIB/UNITS.IDX"
    if "${ADA83_BIND:-$ROOT/frontends/ada-pir/bin/ada83_bind}" --lib "$badidx/ADA__LIB" --check-only >/dev/null 2>&1; then
        echo "FAIL [p6_bad_units_idx] truncated UNITS.IDX was accepted!"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi

    # W8.7: Single-file multi-CU with missing required body must be rejected (LRM 10.3)
    cat >"$TMP/p6_missing_body.ada" <<'EOF'
package P6_Need_Body is
   procedure Foo;
end P6_Need_Body;
with P6_Need_Body;
procedure P6_Miss_Main is
begin
   null;
end P6_Miss_Main;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 "$TMP/p6_missing_body.ada" -o "$TMP/p6_miss_bin" >/dev/null 2>&1; then
        echo "FAIL [p6_single_file_missing_body] missing body in single-file multi-CU was accepted!"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi

    # W8.7: ada83_bind rejects empty --lib ""
    if "${ADA83_BIND:-$ROOT/frontends/ada-pir/bin/ada83_bind}" --lib "" --check-only >/dev/null 2>&1; then
        echo "FAIL [p6_bind_empty_lib] ada83_bind accepted empty --lib!"
        FAIL=$((FAIL + 1))
    else
        PASS=$((PASS + 1))
    fi
    echo "  PASS p6_driver_binder"
}

run_adv_multi_sep_case() {
    # Adversarial audit separate-compilation, ABE-at-elab, binder obsolescence & priority checks
    local mdir="$TDIR/multi_adv"
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local ldir="$TMP/adv_sep_lib_${tgt}_${opt#-}"
        local bin="$TMP/adv_sep_${tgt}_${opt#-}"
        local out="$TMP/adv_sep_${tgt}_${opt#-}.out"
        mkdir -p "$ldir"
        local ok=1
        for f in adv_sep_helper.ads adv_sep_helper.adb adv_sep_pkg.ads adv_sep_pkg.adb adv_sep_subunits.adb \
                 adv_sep_rec_parent.ads adv_sep_rec_parent.adb adv_sep_rec_child.adb \
                 adv_sep_gen_outer.ads adv_sep_gen_outer.adb adv_sep_gen_inst.ads adv_sep_main.adb; do
            if ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$mdir/$f" 2>"$TMP/cc.err"; then
                ok=0; break
            fi
        done
        if [ "$ok" -eq 0 ] || ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" --bind adv_sep_main -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [adv_multi_sep $tgt $opt] compile/bind failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [adv_multi_sep $tgt $opt] runtime crash:"
            cat "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "ADV_MULTI_SEP_OK" "$out"; then
            echo "FAIL [adv_multi_sep $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done

    # ABE-at-elaboration tests (must raise unhandled PROGRAM_ERROR before main)
    for f in abe_03_9_04.ada abe_10_3_5_01.ada abe_10_3_5_02.ada; do
        local bin="$TMP/${f%.ada}"
        if ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 "$mdir/$f" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [adv_abe:$f] compile failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        local out
        out="$("$bin" 2>&1 || true)"
        if echo "$out" | grep -q "PROGRAM_ERROR"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [adv_abe:$f] expected PROGRAM_ERROR, got: $out"
            FAIL=$((FAIL + 1))
        fi
    done
    local a6dir="$TMP/adv_abe6_lib"
    mkdir -p "$a6dir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$a6dir" -c "$mdir/abe_03_9_06_p.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$a6dir" -c "$mdir/abe_03_9_06_p.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$a6dir" -c "$mdir/abe_03_9_06_m.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$a6dir" --bind abe_03_9_06_m -o "$TMP/adv_abe6_bin" 2>"$TMP/cc.err"; then
        local out6
        out6="$("$TMP/adv_abe6_bin" 2>&1 || true)"
        if echo "$out6" | grep -q "PROGRAM_ERROR"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [adv_abe:03_9_06] expected PROGRAM_ERROR, got: $out6"
            FAIL=$((FAIL + 1))
        fi
    else
        echo "FAIL [adv_abe:03_9_06] compile/bind failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # 10_3_5_04: recompiling generic body does not obsolete non-instantiating with-only spec
    local obsdir="$TMP/adv_obs_lib"
    mkdir -p "$obsdir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_gs.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_gb1.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_cs.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_cb.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_m.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_gb2.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" -c "$mdir/obs_cb.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$obsdir" --bind obs_main -o "$TMP/adv_obs_bin" 2>"$TMP/cc.err" &&
       "$TMP/adv_obs_bin" | grep -qx "OBS_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [adv_obs:10_3_5_04] generic-body recompile obsolescence check failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # ADA83-9.8: illegal/duplicate pragma Priority forms must not take effect in emitted PIR
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 --emit-pir "$mdir/prio_9_8.ada" -o "$TMP/adv_prio.pir" 2>/dev/null &&
       grep -q "set_main_priority" "$TMP/adv_prio.pir" &&
       grep -q "task_set_priority" "$TMP/adv_prio.pir" &&
       ! grep -E "(set_main_priority\((5|8|9)\)|task_set_priority\([^)]*,[[:space:]]*(5|8|9)\))" "$TMP/adv_prio.pir"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [adv_prio:9.8] illegal pragma Priority emitted in PIR!"
        FAIL=$((FAIL + 1))
    fi
    # Audit-B2: Nested subprogram subunit A -> B -> C with spec in A (-L separate compilation)
    local b2dir="$TMP/adv_nested_subp_lib"
    mkdir -p "$b2dir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b2dir" -c "$mdir/adv_nested_subp_a.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b2dir" -c "$mdir/adv_nested_subp_a.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b2dir" -c "$mdir/adv_nested_subp_a_b.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b2dir" -c "$mdir/adv_nested_subp_a_b_c.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b2dir" -c "$mdir/adv_nested_subp_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b2dir" --bind adv_nested_subp_main -o "$TMP/adv_nested_subp_bin" 2>"$TMP/cc.err" &&
       "$TMP/adv_nested_subp_bin" | grep -qx "ADV_NESTED_SUBP_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [adv_nested_subp:Audit-B2] nested subprogram subunit A->B->C failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # Audit-B3: Access-before-elaboration on separate package body subunit (-L separate compilation)
    local b3dir="$TMP/adv_pkg_subu_abe_lib"
    mkdir -p "$b3dir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b3dir" -c "$mdir/adv_pkg_subu_abe.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b3dir" -c "$mdir/adv_pkg_subu_abe_subp.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$b3dir" --bind adv_pkg_subu_abe -o "$TMP/adv_pkg_subu_abe_bin" 2>"$TMP/cc.err" &&
       "$TMP/adv_pkg_subu_abe_bin" | grep -qx "ADV_PKG_SUBU_ABE_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [adv_pkg_subu_abe:Audit-B3] package body subunit ABE check failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    echo "  PASS adv_multi_sep"
}

run_r2_c_abi_case() {
    local name="43_r2_c_abi"
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local cc_arch
        cc_arch="$(ada_cc_arch_flags "$tgt")"
        local cobj="$TMP/c_r2_abi_${tgt}.o"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        if ! cc -std=c99 -O2 $cc_arch -c "$TDIR/c_r2_abi_helper.c" -o "$cobj" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" "$TDIR/43_r2_c_abi_export.ada" "$cobj" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile/link failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "R2_43_C_ABI_OK" "$out"; then
            echo "FAIL [$name $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
    echo "  PASS $name"
}

run_r2_multi_and_driver_case() {
    local mdir="$TDIR/multi_adv"

    # [H7] --no-checks must still elaborate dynamic subtype range snapshots
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 --no-checks \
         "$TDIR/41_r2_expr_gen_io_rt.ada" -o "$TMP/r2_h7_nc_bin" 2>"$TMP/cc.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [r2_h7_no_checks] --no-checks compile/link failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [H8 + M13] --emit-pir single-direct multi-CU mode must not leak parent subunit SSA regs
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 --emit-pir \
         "$TDIR/42_r2_subunits_tasking.ada" -o "$TMP/r2_h8.pir" 2>"$TMP/cc.err" &&
       "$PIRC" --target="$TARGET" -O2 -c "$TMP/r2_h8.pir" -o "$TMP/r2_h8.o" 2>"$TMP/cc.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [r2_h8_emit_pir] --emit-pir single-direct multi-CU failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [L2] -c <file> -o <out.o> without -L must produce a real object file
    rm -f "$TMP/r2_l2_obj.o"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -c \
         "$TDIR/01_checked_arith_and_exceptions.ada" -o "$TMP/r2_l2_obj.o" 2>"$TMP/cc.err" &&
       [ -s "$TMP/r2_l2_obj.o" ]; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [r2_l2_c_o] -c -o without -L failed to produce .o:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [H18 + H19] -L external nested generic referencing outer body-local exc/task/gen inst
    local h18dir="$TMP/r2_h18_lib"
    mkdir -p "$h18dir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" -c "$mdir/r2_h18_helper.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" -c "$mdir/r2_h18_helper.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" -c "$mdir/r2_h18_outer.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" -c "$mdir/r2_h18_outer.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" -c "$mdir/r2_h18_inst.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" -c "$mdir/r2_h18_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h18dir" --bind r2_h18_main -o "$TMP/r2_h18_bin" 2>"$TMP/cc.err" &&
       "$TMP/r2_h18_bin" | grep -qx "R2_H18_H19_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [r2_h18_h19] external nested generic body-local exc/task/gen failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [H23] -L derived task type in library spec inherits entries across CUs
    local h23dir="$TMP/r2_h23_lib"
    mkdir -p "$h23dir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h23dir" -c "$mdir/r2_h23_tasks.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h23dir" -c "$mdir/r2_h23_tasks.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h23dir" -c "$mdir/r2_h23_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h23dir" --bind r2_h23_main -o "$TMP/r2_h23_bin" 2>"$TMP/cc.err" &&
       "$TMP/r2_h23_bin" | grep -qx "R2_H23_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [r2_h23] derived task type across CUs failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [H24] -L parent body instantiating generic whose body is a separate subunit
    local h24dir="$TMP/r2_h24_lib"
    mkdir -p "$h24dir"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h24dir" -c "$mdir/r2_h24_p.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h24dir" -c "$mdir/r2_h24_p.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h24dir" -c "$mdir/r2_h24_p_add_k.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h24dir" -c "$mdir/r2_h24_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$h24dir" --bind r2_h24_main -o "$TMP/r2_h24_bin" 2>"$TMP/cc.err" &&
       "$TMP/r2_h24_bin" | grep -qx "R2_H24_OK"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [r2_h24] generic subunit body instantiated in parent -L failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    echo "  PASS r2_multi_and_driver"
}

run_audit_w2_multi_case() {
    local mdir="$TDIR/multi_w2"
    local rtdir="$ROOT/frontends/ada-pir/build"

    # [A83-06-02] Overloaded subprogram in library generic inst called from separate subunit
    local d0602="$TMP/w2_0602_lib"
    mkdir -p "$d0602"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0602" -c "$mdir/w2_0602_g.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0602" -c "$mdir/w2_0602_g.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0602" -c "$mdir/w2_0602_i.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0602" -c "$mdir/w2_0602_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0602" -c "$mdir/w2_0602_main_sub.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0602" --bind w2_0602_main -o "$TMP/w2_0602_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_0602_bin" >"$TMP/w2_0602.out" 2>"$TMP/run.err" &&
       [ "$(cat "$TMP/w2_0602.out")" = "$(printf 'Called Foo(A : T)\nCalled Foo(B : Integer) = 20\nCalled Foo(A : T)\nCalled Foo(B : Integer) = 200')" ]; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0602] overloaded generic subp from subunit failed:"
        cat "$TMP/cc.err" "$TMP/w2_0602.out" "$TMP/run.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [A83-08-01] Separate task/subprogram subunits share parent locals/tasks/elab flags across threads (no TLS)
    local d0801_1="$TMP/w2_0801_c1_lib"
    mkdir -p "$d0801_1"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_1" -c "$mdir/w2_0801_c1_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_1" -c "$mdir/w2_0801_c1_worker.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_1" --bind w2_0801_c1_main -o "$TMP/w2_0801_c1_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_0801_c1_bin" | grep -qx "C1= 42"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0801_c1] separate task body writing parent local failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    local d0801_2="$TMP/w2_0801_c2_lib"
    mkdir -p "$d0801_2"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_2" -c "$mdir/w2_0801_c2_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_2" -c "$mdir/w2_0801_c2_set.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_2" --bind w2_0801_c2_main -o "$TMP/w2_0801_c2_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_0801_c2_bin" | grep -qx "C2= 42"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0801_c2] local task calling separate procedure subunit failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    local d0801_3="$TMP/w2_0801_c3_lib"
    mkdir -p "$d0801_3"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_3" -c "$mdir/w2_0801_c3_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_3" -c "$mdir/w2_0801_c3_w2.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0801_3" --bind w2_0801_c3_main -o "$TMP/w2_0801_c3_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_0801_c3_bin" | grep -qx "GOT= 99"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0801_c3] separate task body calling sibling task failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [A83-08-02] User library units named Report and Length_Check still get RM83 3.9 ABE Program_Error
    local d0802_1="$TMP/w2_0802_c1_lib"
    mkdir -p "$d0802_1"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_1" -c "$mdir/w2_0802_report.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_1" -c "$mdir/w2_0802_client.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_1" -c "$mdir/w2_0802_report.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_1" -c "$mdir/w2_0802_main1.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_1" --bind w2_0802_main1 -o "$TMP/w2_0802_c1_bin" 2>"$TMP/cc.err" &&
       ! "$TMP/w2_0802_c1_bin" >"$TMP/w2_0802_c1.out" 2>&1 &&
       grep -qi "PROGRAM_ERROR" "$TMP/w2_0802_c1.out"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0802_report] user library unit Report did not raise PROGRAM_ERROR:"
        cat "$TMP/cc.err" "$TMP/w2_0802_c1.out" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    local d0802_2="$TMP/w2_0802_c2_lib"
    mkdir -p "$d0802_2"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_2" -c "$mdir/w2_0802_p.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_2" -c "$mdir/w2_0802_lc.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_2" -c "$mdir/w2_0802_lc.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_2" -c "$mdir/w2_0802_p.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_2" -c "$mdir/w2_0802_main2.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0802_2" --bind w2_0802_main2 -o "$TMP/w2_0802_c2_bin" 2>"$TMP/cc.err" &&
       ! "$TMP/w2_0802_c2_bin" >"$TMP/w2_0802_c2.out" 2>&1 &&
       grep -qi "PROGRAM_ERROR" "$TMP/w2_0802_c2.out"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0802_length_check] user generic Length_Check did not raise PROGRAM_ERROR:"
        cat "$TMP/cc.err" "$TMP/w2_0802_c2.out" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [A83-08-03] Binder invalidates dependent instantiators when obsolete optional generic body is pruned
    local d0803="$TMP/w2_0803_lib"
    mkdir -p "$d0803"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" -c "$mdir/w2_0803_a1.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" -c "$mdir/w2_0803_g.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" -c "$mdir/w2_0803_g.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" -c "$mdir/w2_0803_p.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" -c "$mdir/w2_0803_a2.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" -c "$mdir/w2_0803_main.adb" 2>"$TMP/cc.err" &&
       ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d0803" --bind w2_0803_main -o "$TMP/w2_0803_bin" >"$TMP/w2_0803.err" 2>&1 &&
       grep -qi "obsolete" "$TMP/w2_0803.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0803] binder did not reject stale instantiator after optional generic body obsoleted:"
        cat "$TMP/cc.err" "$TMP/w2_0803.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [A83-08-04] Same-file library unit kind replacement advances Seq & enforces obsolescence
    if ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 "$mdir/w2_0804_kind_replace.ada" -o "$TMP/w2_0804_bin" >"$TMP/w2_0804.err" 2>&1 &&
       grep -qi "obsolete" "$TMP/w2_0804.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0804] same-file library unit kind replacement did not report binder obsolescence:"
        cat "$TMP/w2_0804.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [A83-08-06] Single-file -S/--emit-pir enforces library-subp ABE check & standalone subunit elab cycle
    local cc_arch
    cc_arch="$(ada_cc_arch_flags "$TARGET")"
    local rt_link=()
    while IFS= read -r _rline; do
        [ -n "$_rline" ] && rt_link+=("$_rline")
    done < <(ada_rt_link_args "$TARGET")
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -S "$mdir/w2_0806_abe_subp.ada" -o "$TMP/w2_0806_abe.s" 2>"$TMP/cc.err" &&
       cc $cc_arch "$TMP/w2_0806_abe.s" \
          "${rt_link[@]}" -o "$TMP/w2_0806_abe_bin" 2>"$TMP/cc.err" &&
       ! "$TMP/w2_0806_abe_bin" >"$TMP/w2_0806_abe.out" 2>&1 &&
       grep -qi "PROGRAM_ERROR" "$TMP/w2_0806_abe.out"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0806_abe] single-file -S did not enforce library-subprogram ABE check:"
        cat "$TMP/cc.err" "$TMP/w2_0806_abe.out" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    if ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -S "$mdir/w2_0806_circ_standalone.ada" -o "$TMP/w2_0806_circ.s" >"$TMP/w2_0806_circ.err" 2>&1 &&
       grep -qi "circular" "$TMP/w2_0806_circ.err" &&
       ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 --emit-pir "$mdir/w2_0806_circ_standalone.ada" -o "$TMP/w2_0806_circ.pir" >"$TMP/w2_0806_circ_pir.err" 2>&1 &&
       grep -qi "circular" "$TMP/w2_0806_circ_pir.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_0806_circ] single-file -S/--emit-pir did not reject standalone subunit elab cycle:"
        cat "$TMP/w2_0806_circ.err" "$TMP/w2_0806_circ_pir.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [A83-10-04 + A83-10-06] Separately-compiled nested generic with outer formal private discr & body obj renaming
    local d1004="$TMP/w2_1004_lib"
    mkdir -p "$d1004"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1004" -c "$mdir/w2_1004_recs.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1004" -c "$mdir/w2_1004_outer.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1004" -c "$mdir/w2_1004_outer.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1004" -c "$mdir/w2_1004_inst.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1004" -c "$mdir/w2_1004_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1004" --bind w2_1004_main -o "$TMP/w2_1004_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_1004_bin" | grep -qx "CALC= 56 BUMP= 11"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_1004_1006] separately-compiled nested generic discr/renaming failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [A83-10-07] RM83 12.3.4(4) null int/float/fixed formal array component subtype mismatch raises CE
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 "$mdir/w2_1007_null_match.ada" -o "$TMP/w2_1007_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_1007_bin" >"$TMP/w2_1007.out" 2>"$TMP/run.err" &&
       [ "$(cat "$TMP/w2_1007.out")" = "$(printf 'INT_NULL: CE\nFLT_NULL: CE\nFIX_NULL: CE')" ]; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_1007] null float/fixed formal array component match failed:"
        cat "$TMP/cc.err" "$TMP/w2_1007.out" "$TMP/run.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [A83-11-06] Library-level dynamic constrained array with Address clause across units
    local d1106="$TMP/w2_1106_lib"
    mkdir -p "$d1106"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1106" -c "$mdir/w2_1106_lib.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1106" -c "$mdir/w2_1106_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$d1106" --bind w2_1106_main -o "$TMP/w2_1106_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_1106_bin" | grep -qx "OV4= 40 BUF2= 222 LAST= 4"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_1106] library-level dynamic constrained array with Address clause failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [RM83 6.3.1] Cross-CU attribute & named-assoc default parameter conformance
    local dconf="$TMP/w2_attr_conf_lib"
    mkdir -p "$dconf"
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$dconf" -c "$mdir/w2_attr_conf_p.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$dconf" -c "$mdir/w2_attr_conf_p.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$dconf" -c "$mdir/w2_attr_conf_main.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$dconf" --bind w2_attr_conf_main -o "$TMP/w2_attr_conf_bin" 2>"$TMP/cc.err" &&
       "$TMP/w2_attr_conf_bin" | grep -qx "ATTR_CONF= 8"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [w2_attr_conf] cross-CU attribute/named-assoc default conformance failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    echo "  PASS audit_w2_multi"
}

run_a83_support_lib_case() {
    local name="45_a83_support_lib"
    local sdir="$ROOT/frontends/ada-pir/src"
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local ldir="$TMP/${name}_lib_${tgt}_${opt#-}"
        local odir="$TMP/${name}_os_${tgt}_${opt#-}"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        mkdir -p "$ldir" "$odir"
        if ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_bits.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_bits.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_strings.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_strings.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_vectors.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_vectors.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_hash_maps.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_hash_maps.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_hash_sets.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_hash_sets.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_os.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$sdir/a83_os.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" -c "$TDIR/45_a83_support_lib_test.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" --bind test_a83_support_lib -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile/bind failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" "$odir" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$out" "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "A83_SUPPORT_LIB_OK" "$out"; then
            echo "FAIL [$name $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
    echo "  PASS $name"
}

run_prerel_fixes_case() {
    local name="49_prerel_fixes"
    local rtpir="$ROOT/frontends/ada-pir/runtime/ada_rt_pir.pir"
    local sdir="$ROOT/frontends/ada-pir/src"

    # [ADA-1] Verify ada_rt_pir.pir HIR + RV64 LIR lowering + signext annotations on all cc "c" i32 params/returns
    if "$PIRC" --verify-hir "$rtpir" 2>"$TMP/cc.err" &&
       "$PIRC" --target=riscv64-unknown-linux-gnu --emit-lir "$rtpir" -o /dev/null 2>>"$TMP/cc.err" &&
       ! grep -E '^\.proc .*cc "c".*(: i32[,\)]|\) : i32, cc "c"$)' "$rtpir" >/dev/null; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [ADA-1] ada_rt_pir.pir signext/HIR/LIR verification failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [ADA-2, ADA-3, ADA-5, ADA-6] Run 49_prerel_fixes.ada + c_prerel_helper.c across all ADA_CFGS
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local cc_arch
        cc_arch="$(ada_cc_arch_flags "$tgt")"
        local cobj="$TMP/c_prerel_${tgt}.o"
        local bin="$TMP/${name}_${tgt}_${opt#-}"
        local out="$TMP/${name}_${tgt}_${opt#-}.out"
        if ! cc -std=c99 -O2 $cc_arch -c "$TDIR/c_prerel_helper.c" -o "$cobj" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" "$TDIR/49_prerel_fixes.ada" "$cobj" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile/link failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$out" "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "PREREL_49_OK" "$out"; then
            echo "FAIL [$name $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done

    # [ADA-2 + ADA-5] Verify emitted PIR uses fabs.f32/fabs.f64 and retbuf(...) for non-record C exports
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O0 --emit-pir "$TDIR/49_prerel_fixes.ada" -o "$TMP/prerel49.pir" 2>"$TMP/cc.err" &&
       "$PIRC" --verify-hir "$TMP/prerel49.pir" 2>>"$TMP/cc.err" &&
       grep -q "fabs\.f32" "$TMP/prerel49.pir" &&
       grep -q "fabs\.f64" "$TMP/prerel49.pir" &&
       grep -q "@prerel_make_vec4 (%__ret: retbuf(" "$TMP/prerel49.pir" &&
       grep -q "@prerel_make_vec6 (%__ret: retbuf(" "$TMP/prerel49.pir" &&
       grep -q "@prerel_make_tag (%__ret: retbuf(" "$TMP/prerel49.pir"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [ADA-2/ADA-5] emitted PIR missing fabs.f32/fabs.f64 or retbuf(...) on C exports:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    # [ADA-4] Cleanup_Temps must flush safely without raising out of C atexit() on closed stdout
    cat >"$TMP/ada4_atexit.ada" <<'EOF'
with Text_IO; use Text_IO;
procedure Ada4_Atexit is
   function C_Close (Fd : Integer) return Integer;
   pragma Import (C, C_Close, "close");
   F  : File_Type;
   Rc : Integer;
begin
   Create (F, Out_File, "");
   Put (F, "temp_buffered");
   Put ("stdout_buffered_no_newline");
   Rc := C_Close (1);
   if Rc /= 0 then
      raise Program_Error;
   end if;
end Ada4_Atexit;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 "$TMP/ada4_atexit.ada" -o "$TMP/ada4_atexit_bin" 2>"$TMP/cc.err" &&
       "$TMP/ada4_atexit_bin" >/dev/null 2>"$TMP/ada4.err" &&
       [ ! -s "$TMP/ada4.err" ]; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [ADA-4] Cleanup_Temps raised or failed during atexit() on closed stdout:"
        cat "$TMP/cc.err" "$TMP/ada4.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [ADA-7] Pir_Emit.Extract_Sym_At handles quoted @"..." and @raw"..." symbols
    local ldir7="$TMP/ada7_lib"
    mkdir -p "$ldir7"
    cat >"$TMP/test_ada7_pir_emit.adb" <<'EOF'
with A83_OS;
with A83_Strings; use A83_Strings;
with Pir_Emit;
with Text_IO; use Text_IO;
procedure Test_Ada7_Pir_Emit is
   E     : Pir_Emit.Emitter;
   Saved : Pir_Emit.Func_Buffer;
   Out_P : constant String := A83_OS.Argument (1);
begin
   Pir_Emit.Init (E, "generic");
   Pir_Emit.Add_Type_Decl (E, ".type @""my, (type) = 1"", struct" & ASCII.LF & "    .field i32" & ASCII.LF & ".endtype");
   Pir_Emit.Add_Type_Decl (E, ".type @""my, (type) = 1"", struct" & ASCII.LF & "    .field i32" & ASCII.LF & ".endtype");
   Pir_Emit.Add_Extern_Func (E, "@""quoted, (sym) = 1""", ".proc extern @""quoted, (sym) = 1"" () : void, cc ""c""");
   Pir_Emit.Add_Extern_Func (E, "@raw""raw, (sym)""", ".proc extern @raw""raw, (sym)"" () : void, cc ""c""");
   Pir_Emit.Begin_Func (E, Saved, ".proc export @""quoted, (sym) = 1"" () : void, cc ""c""");
   Pir_Emit.Emit_Term (E, "ret");
   Pir_Emit.End_Func (E, Saved);
   Pir_Emit.Begin_Func (E, Saved, ".proc export @raw""raw, (sym)"" () : void, cc ""c""");
   Pir_Emit.Emit_Term (E, "ret");
   Pir_Emit.End_Func (E, Saved);
   Pir_Emit.Write_Module (E, Out_P);
   Put_Line ("ADA7_OK");
end Test_Ada7_Pir_Emit;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_bits.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_bits.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_strings.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_strings.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_vectors.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_vectors.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_hash_sets.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_hash_sets.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_os.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/a83_os.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/pir_emit.ads" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$sdir/pir_emit.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" -c "$TMP/test_ada7_pir_emit.adb" 2>"$TMP/cc.err" &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir7" --bind test_ada7_pir_emit -o "$TMP/ada7_bin" 2>"$TMP/cc.err" &&
       "$TMP/ada7_bin" "$TMP/ada7_out.pir" | grep -qx "ADA7_OK" &&
       "$PIRC" --verify-hir "$TMP/ada7_out.pir" 2>"$TMP/cc.err" &&
       [ "$(grep -c '\.type @"my, (type) = 1"' "$TMP/ada7_out.pir")" -eq 1 ] &&
       ! grep -q '\.proc extern @"quoted' "$TMP/ada7_out.pir" &&
       ! grep -q '\.proc extern @raw"raw' "$TMP/ada7_out.pir"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [ADA-7] Extract_Sym_At quoted symbol handling failed:"
        cat "$TMP/cc.err" "$TMP/ada7_out.pir" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # [ADA-8] Emit_Elab_Globals emits sorted, deterministic @ada_gelab__ and @ada_selab__ symbols
    local ldir8="$TMP/ada8_lib"
    mkdir -p "$ldir8"
    for u in z a m b; do
        cat >"$TMP/ada8_g_${u}.ads" <<EOF
generic
package Ada8_G_${u} is
   function Val return Integer;
end Ada8_G_${u};
EOF
        cat >"$TMP/ada8_g_${u}.adb" <<EOF
package body Ada8_G_${u} is
   function Val return Integer is
   begin
      return 1;
   end Val;
end Ada8_G_${u};
EOF
        cat >"$TMP/ada8_s_${u}.ads" <<EOF
function Ada8_S_${u} return Integer;
EOF
        cat >"$TMP/ada8_s_${u}.adb" <<EOF
function Ada8_S_${u} return Integer is
begin
   return 1;
end Ada8_S_${u};
EOF
    done
    cat >"$TMP/ada8_main.adb" <<'EOF'
with Ada8_G_Z, Ada8_G_A, Ada8_G_M, Ada8_G_B;
with Ada8_S_Z, Ada8_S_A, Ada8_S_M, Ada8_S_B;
procedure Ada8_Main is
   package IZ is new Ada8_G_Z;
   package IA is new Ada8_G_A;
   package IM is new Ada8_G_M;
   package IB is new Ada8_G_B;
   X : Integer := IZ.Val + IA.Val + IM.Val + IB.Val
                + Ada8_S_Z + Ada8_S_A + Ada8_S_M + Ada8_S_B;
begin
   if X /= 8 then
      raise Program_Error;
   end if;
end Ada8_Main;
EOF
    local ok8=1
    for u in z a m b; do
        if ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir8" -c "$TMP/ada8_g_${u}.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir8" -c "$TMP/ada8_g_${u}.adb" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir8" -c "$TMP/ada8_s_${u}.ads" 2>"$TMP/cc.err" ||
           ! "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir8" -c "$TMP/ada8_s_${u}.adb" 2>"$TMP/cc.err"; then
            ok8=0; break
        fi
    done
    if [ "$ok8" -eq 1 ] &&
       "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$ldir8" -c "$TMP/ada8_main.adb" 2>"$TMP/cc.err" &&
       "${ADA83_BIND:-$ROOT/frontends/ada-pir/bin/ada83_bind}" --lib "$ldir8/ADA__LIB" --main ada8_main --target "$TARGET" --emit-pir "$TMP/ada8_bind.pir" 2>"$TMP/cc.err"; then
        grep '^\.data export @ada_gelab__' "$TMP/ada8_bind.pir" | awk '{print $3}' >"$TMP/ada8_gsyms.txt"
        grep '^\.data export @ada_selab__' "$TMP/ada8_bind.pir" | awk '{print $3}' >"$TMP/ada8_ssyms.txt"
        LC_ALL=C sort "$TMP/ada8_gsyms.txt" >"$TMP/ada8_gsyms_sorted.txt"
        LC_ALL=C sort "$TMP/ada8_ssyms.txt" >"$TMP/ada8_ssyms_sorted.txt"
        if [ "$(wc -l < "$TMP/ada8_gsyms.txt")" -ge 4 ] &&
           [ "$(wc -l < "$TMP/ada8_ssyms.txt")" -ge 4 ] &&
           cmp -s "$TMP/ada8_gsyms.txt" "$TMP/ada8_gsyms_sorted.txt" &&
           cmp -s "$TMP/ada8_ssyms.txt" "$TMP/ada8_ssyms_sorted.txt"; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [ADA-8] Emit_Elab_Globals symbols not sorted lexicographically:"
            diff -u "$TMP/ada8_gsyms_sorted.txt" "$TMP/ada8_gsyms.txt" || true
            diff -u "$TMP/ada8_ssyms_sorted.txt" "$TMP/ada8_ssyms.txt" || true
            FAIL=$((FAIL + 1))
        fi
    else
        echo "FAIL [ADA-8] binder invocation failed:"
        cat "$TMP/cc.err"
        FAIL=$((FAIL + 1))
    fi

    echo "  PASS $name"
}

run_host_target_agnostic_case() {
    local name="50_host_target_agnostic"
    local d2p="$ROOT/frontends/ada-pir/bin/diana2pir"
    local abind="${ADA83_BIND:-$ROOT/frontends/ada-pir/bin/ada83_bind}"
    local dbin="$ROOT/frontends/ada-pir/diana/bin"
    local rtl="$ROOT/frontends/ada-pir/build/rtl_lib"

    # 1. Verify ada83_bind defaults to .target "generic" when --target is omitted
    local bdir="$TMP/ht_bind_lib"
    mkdir -p "$bdir"
    cat >"$TMP/ht_hello.ada" <<'EOF'
with Text_IO; use Text_IO;
procedure Ht_Hello is
begin
   Put_Line ("HT_OK");
end Ht_Hello;
EOF
    if "$ADA_CC" --pirc="$PIRC" --target="$TARGET" -O2 -L "$bdir" -c "$TMP/ht_hello.ada" 2>"$TMP/cc.err" &&
       "$abind" --lib "$bdir/ADA__LIB" --main ht_hello --emit-pir "$TMP/ht_bind_default.pir" 2>"$TMP/cc.err" &&
       head -n 1 "$TMP/ht_bind_default.pir" | grep -qx '\.target "generic"' &&
       ! grep -q "aarch64-apple-darwin" "$TMP/ht_bind_default.pir" &&
       "$PIRC" --verify-hir "$TMP/ht_bind_default.pir" 2>"$TMP/cc.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [ht_bind_default_target] ada83_bind did not default to .target \"generic\":"
        head -n 5 "$TMP/ht_bind_default.pir" 2>/dev/null || true
        cat "$TMP/cc.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # 2. Verify diana2pir defaults to .target "generic" when --target is omitted
    local dw="$TMP/ht_d2p_work"
    mkdir -p "$dw/ADA__LIB"
    cp "$rtl/PARSE.VM" "$rtl/PARSE.BIN" "$rtl/DIANA.BIN" "$rtl/ADA__LIB.CTL" "$dw/"
    cp -R "$rtl/ADA__LIB/." "$dw/ADA__LIB"
    chmod -R u+w "$dw"
    if (
        cd "$dw"
        cp "$TMP/ht_hello.ada" '$$$PGM.TMP'
        cp PARSE.VM '$$$.TMP'
        "$dbin/parphase" >/dev/null 2>&1 &&
        "$dbin/libphase" >/dev/null 2>&1 &&
        cp '$$$.TMP' SEMPHASE.TMP &&
        "$dbin/semphase" >/dev/null 2>&1 &&
        "$d2p" --main -o "$TMP/ht_d2p_default.pir"
    ) 2>"$TMP/cc.err" &&
       head -n 1 "$TMP/ht_d2p_default.pir" | grep -qx '\.target "generic"' &&
       ! grep -q "aarch64-apple-darwin" "$TMP/ht_d2p_default.pir" &&
       "$PIRC" --verify-hir "$TMP/ht_d2p_default.pir" 2>"$TMP/cc.err"; then
        PASS=$((PASS + 1))
    else
        echo "FAIL [ht_d2p_default_target] diana2pir did not default to .target \"generic\":"
        head -n 5 "$TMP/ht_d2p_default.pir" 2>/dev/null || true
        cat "$TMP/cc.err" 2>/dev/null || true
        FAIL=$((FAIL + 1))
    fi

    # 3. Verify cross-target --emit-pir + --verify-hir + -c on non-Darwin targets
    for xtgt in x86_64-unknown-linux-gnu riscv64-unknown-linux-gnu x86_64-pc-windows-msvc; do
        local xpir="$TMP/ht_cross_${xtgt}.pir"
        local xobj="$TMP/ht_cross_${xtgt}.o"
        if "$ADA_CC" --pirc="$PIRC" --target="$xtgt" -O0 --emit-pir "$TMP/ht_hello.ada" -o "$xpir" 2>"$TMP/cc.err" &&
           head -n 1 "$xpir" | grep -qx "\.target \"$xtgt\"" &&
           ! grep -q "aarch64-apple-darwin" "$xpir" &&
           "$PIRC" --target="$xtgt" --verify-hir "$xpir" 2>"$TMP/cc.err" &&
           "$ADA_CC" --pirc="$PIRC" --target="$xtgt" -O2 -c "$TMP/ht_hello.ada" -o "$xobj" 2>"$TMP/cc.err" &&
           [ -s "$xobj" ]; then
            PASS=$((PASS + 1))
        else
            echo "FAIL [ht_cross:$xtgt] cross-target --emit-pir/-c failed:"
            head -n 5 "$xpir" 2>/dev/null || true
            cat "$TMP/cc.err" 2>/dev/null || true
            FAIL=$((FAIL + 1))
        fi
    done

    # 4. Verify Store_Full_Name handles relative, POSIX absolute, and Windows absolute path forms
    local pdir="$TMP/ht_path_work"
    mkdir -p "$pdir/C:" "$pdir/c:"
    local abs_file="$pdir/posix_abs.txt"
    cat >"$TMP/ht_paths.ada" <<EOF
with Text_IO; use Text_IO;
procedure Ht_Paths is
   F : File_Type;
   procedure Check_Exact (Path : String) is
   begin
      Create (F, Out_File, Path);
      declare
         Got : constant String := Name (F);
      begin
         Delete (F);
         if Got /= Path then
            Put_Line ("MISMATCH: expected=" & Path & " got=" & Got);
            raise Program_Error;
         end if;
      end;
   end Check_Exact;
begin
   -- Relative path must be expanded with cwd prefix
   Create (F, Out_File, "rel_file.txt");
   declare
      Got : constant String := Name (F);
      Sfx : constant String := "/rel_file.txt";
   begin
      Delete (F);
      if Got'Length <= Sfx'Length
        or else (Got (Got'First) /= '/' and then Got (Got'First) /= '\'
                 and then not (Got'Length >= 3 and then Got (Got'First + 1) = ':'))
        or else Got (Got'Last - Sfx'Length + 1 .. Got'Last) /= Sfx
      then
         Put_Line ("REL_MISMATCH: " & Got);
         raise Program_Error;
      end if;
   end;

   -- POSIX absolute path must NOT be prefixed with cwd
   Check_Exact ("${abs_file}");

   -- Windows absolute path forms must NOT be prefixed with cwd
   Check_Exact ("\win_bs_file.txt");
   Check_Exact ("C:\win_drv_bs.txt");
   Check_Exact ("C:/win_drv_fwd.txt");
   Check_Exact ("c:/win_drv_low.txt");
   Put_Line ("HT_PATHS_OK");
end Ht_Paths;
EOF
    local target_os
    target_os="$("$PIRC" --target="$TARGET" --print-target-info 2>/dev/null | sed -n 's/^os=//p' | tr -d '\r')"
    if [ "$target_os" != "windows" ]; then
        for cfg in "${ADA_CFGS[@]}"; do
            local tgt="${cfg%%:*}"
            local opt="${cfg##*:}"
            local pbin="$TMP/ht_paths_${tgt}_${opt#-}"
            local pout="$TMP/ht_paths_${tgt}_${opt#-}.out"
            if "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" "$TMP/ht_paths.ada" -o "$pbin" 2>"$TMP/cc.err" &&
               (cd "$pdir" && run_ada_bin "$tgt" "$pbin") >"$pout" 2>"$TMP/run.err" &&
               grep -qx "HT_PATHS_OK" "$pout"; then
                PASS=$((PASS + 1))
            else
                echo "FAIL [ht_paths $tgt $opt] Store_Full_Name path handling failed:"
                cat "$TMP/cc.err" "$pout" "$TMP/run.err" 2>/dev/null || true
                FAIL=$((FAIL + 1))
            fi
        done
    fi

    echo "  PASS $name"
}

echo "=== Ada 83 -> DIANA -> PIR Conformance Suite (PIRC=$PIRC, WITH_GNAT=$WITH_GNAT) ==="
run_case "01_exc"     "$TDIR/01_checked_arith_and_exceptions.ada"
run_case "02_nested"  "$TDIR/02_nested_subprograms_static_link.ada"
run_case "03_arrays"  "$TDIR/03_arrays_slices_and_bounds.ada"
run_case "04_records" "$TDIR/04_records_variants_and_access.ada"
run_case "05_genctrl" "$TDIR/05_generics_and_control_flow.ada"
run_case "06_pkg"     "$TDIR/math_pkg.ads" "$TDIR/math_pkg.adb" "$TDIR/06_use_math.ada"
run_case "07_strings" "$TDIR/07_strings_and_fixed.ada"
run_case "08_stress"  "$TDIR/08_non_c_semantics_stress.ada"
run_case "09_retarr"  "$TDIR/09_returned_arrays_and_lifetimes.ada"
run_case "10_p2s1"    "$TDIR/10_pass2_stage1_rt_task_io.ada"
run_case "11_p2s2"    "$TDIR/11_pass2_stage2_scalar_arr_arith.ada"
run_case "12_p2s3"    "$TDIR/12_pass2_stage3_generics_binder.ada"
run_case "13_p2s4"    "$TDIR/13_pass2_stage4_ch13_rep_unchk.ada"
run_case "14_p2s5"    "$TDIR/14_pass2_stage5_frontend_legality.ada"
run_case "15_p3s1"    "$TDIR/15_pass3_stage1_scalars_arrays_mem.ada"
run_case "16_p3s2"    "$TDIR/16_pass3_stage2_fixed_float_arith.ada"
run_case "17_p3s3"    "$TDIR/17_pass3_stage3_records_aggs_subps.ada"
run_case "18_p3s4"    "$TDIR/18_pass3_stage4_tasks_select_shared.ada"
run_case "19_p3s5"    "$TDIR/19_pass3_stage5_generics_exc.ada"
run_case "20_p3s6"    "$TDIR/20_pass3_stage6_rep_interface_io.ada"
run_case "21_p3s7"    "$TDIR/21_pass3_stage7_frontend_valid.ada"
run_case "23_p4_rt"   "$TDIR/23_pass4_rt_task_io_core.ada"
run_case "24_p4_expr" "$TDIR/24_pass4_expr_checks_rep.ada"
run_case "25_p4_stmt" "$TDIR/25_pass4_stmt_task.ada"
run_case "26_64bit"   "$TDIR/26_refactor_64bit_bounds.ada"
run_case "27_p5_sc"   "$TDIR/27_p5_scalar_array.ada"
run_case "28_p5_cmp"  "$TDIR/28_p5_composite_call_rtl.ada"
run_case "29_p5_stm"  "$TDIR/29_p5_stmt_task_rt.ada"
run_case "30_p6_sc"   "$TDIR/30_p6_scalar_call_rtl.ada"
run_case "31_p6_cmp"  "$TDIR/31_p6_comp_stmt_gen.ada"
run_case "32_p6_rt"   "$TDIR/32_p6_task_io_rt.ada"
run_case "33_p2_ref"  "$TDIR/33_refactor_pass2_regressions.ada"
run_case "34_adv_c23" "$TDIR/34_adv_ch02_03_decls_scalars.ada"
run_case "35_adv_c34" "$TDIR/35_adv_ch03_04_comp_exprs.ada"
run_case "36_adv_c58" "$TDIR/36_adv_ch05_08_stmts_pkgs_vis.ada"
run_case "37_adv_c09" "$TDIR/37_adv_ch09_tasking_calendar.ada"
run_case "38_adv_c12" "$TDIR/38_adv_ch10_12_subunits_exc_gen.ada"
run_case "39_adv_c14" "$TDIR/39_adv_ch13_14_rep_io.ada"
run_case "40_r2_pack" "$TDIR/40_r2_packed_bool_and_rep.ada"
run_case "41_r2_expr" "$TDIR/41_r2_expr_gen_io_rt.ada"
run_case "42_r2_subu" "$TDIR/42_r2_subunits_tasking.ada"
run_case "44_sh7bit"  "$TDIR/44_selfhost_7bit_and_lines.ada"
run_case "46_diana"   "$TDIR/46_audit_diana_reg.ada"
run_case "47_packio"  "$TDIR/47_audit_pack_marshal_io.ada"
run_case "48_tgre"    "$TDIR/48_audit_types_gen_rep_elab.ada"
run_multi_sep_case
run_c_iface_case
run_r2_c_abi_case
run_p4_driver_case
run_p5_driver_binder_case
run_p6_driver_binder_case
run_adv_multi_sep_case
run_r2_multi_and_driver_case
run_audit_w2_multi_case
run_a83_support_lib_case
run_prerel_fixes_case
run_host_target_agnostic_case

run_gen_incomplete_and_nested_lib_case() {
    local name="50_gen_inc_nested_lib"
    local wdir="$TMP/$name"
    mkdir -p "$wdir"
    cat > "$wdir/gen_inc_node.ads" << 'EOF'
generic
   type Item_Type is private;
package Gen_Inc_Node is
   type Tree_Type is limited private;
   procedure Put (T : in out Tree_Type; V : Item_Type);
   function Get (T : Tree_Type) return Item_Type;
private
   type Node;
   type Tree_Type is access Node;
end Gen_Inc_Node;
EOF
    cat > "$wdir/gen_inc_node.adb" << 'EOF'
package body Gen_Inc_Node is
   type Node is record
      Val  : Item_Type;
      Next : Tree_Type;
   end record;
   procedure Put (T : in out Tree_Type; V : Item_Type) is
   begin
      T := new Node'(Val => V, Next => T);
   end Put;
   function Get (T : Tree_Type) return Item_Type is
   begin
      return T.Val;
   end Get;
end Gen_Inc_Node;
EOF
    cat > "$wdir/inner_lib_gen.ads" << 'EOF'
generic
   type T is (<>);
package Inner_Lib_Gen is
   procedure Add (X : T);
   function Get return Integer;
end Inner_Lib_Gen;
EOF
    cat > "$wdir/inner_lib_gen.adb" << 'EOF'
package body Inner_Lib_Gen is
   Acc : Integer := 0;
   procedure Add (X : T) is
   begin
      Acc := Acc + T'Pos(X);
   end Add;
   function Get return Integer is
   begin
      return Acc;
   end Get;
end Inner_Lib_Gen;
EOF
    cat > "$wdir/outer_lib_gen.ads" << 'EOF'
generic
   type E is (<>);
package Outer_Lib_Gen is
   function Run (A, B : E) return Integer;
end Outer_Lib_Gen;
EOF
    cat > "$wdir/outer_lib_gen.adb" << 'EOF'
with Inner_Lib_Gen;
package body Outer_Lib_Gen is
   function Run (A, B : E) return Integer is
      package H is new Inner_Lib_Gen (T => E);
   begin
      H.Add (A);
      H.Add (B);
      return H.Get;
   end Run;
end Outer_Lib_Gen;
EOF
    cat > "$wdir/main_50.adb" << 'EOF'
with Gen_Inc_Node; with Outer_Lib_Gen; with Text_IO;
procedure Main_50 is
   package Int_Tree is new Gen_Inc_Node (Integer);
   type Pair is record A, B : Integer; end record;
   package Pair_Tree is new Gen_Inc_Node (Pair);
   package Outer_Int is new Outer_Lib_Gen (E => Integer);
   T1 : Int_Tree.Tree_Type;
   T2 : Pair_Tree.Tree_Type;
begin
   Int_Tree.Put (T1, 42);
   Pair_Tree.Put (T2, (A => 10, B => 20));
   if Int_Tree.Get (T1) = 42
     and then Pair_Tree.Get (T2).A + Pair_Tree.Get (T2).B = 30
     and then Outer_Int.Run (15, 27) = 42
   then
      Text_IO.Put_Line ("GEN_50_OK");
   end if;
end Main_50;
EOF
    for cfg in "${ADA_CFGS[@]}"; do
        local tgt="${cfg%%:*}"
        local opt="${cfg##*:}"
        local ldir="$wdir/lib_${tgt}_${opt#-}"
        local bin="$wdir/bin_${tgt}_${opt#-}"
        local out="$wdir/out_${tgt}_${opt#-}"
        rm -rf "$ldir"
        if ! "$ADA_CC" --pirc="$PIRC" --target="$tgt" "$opt" -L "$ldir" \
                "$wdir/gen_inc_node.ads" "$wdir/gen_inc_node.adb" \
                "$wdir/inner_lib_gen.ads" "$wdir/inner_lib_gen.adb" \
                "$wdir/outer_lib_gen.ads" "$wdir/outer_lib_gen.adb" \
                "$wdir/main_50.adb" -o "$bin" 2>"$TMP/cc.err"; then
            echo "FAIL [$name $tgt $opt] compile/link failed:"
            cat "$TMP/cc.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! run_ada_bin "$tgt" "$bin" >"$out" 2>"$TMP/run.err"; then
            echo "FAIL [$name $tgt $opt] runtime crash:"
            cat "$out" "$TMP/run.err"
            FAIL=$((FAIL + 1))
            continue
        fi
        if ! grep -qx "GEN_50_OK" "$out"; then
            echo "FAIL [$name $tgt $opt] unexpected output:"
            cat "$out"
            FAIL=$((FAIL + 1))
        else
            PASS=$((PASS + 1))
        fi
    done
    echo "  DONE $name"
}
run_gen_incomplete_and_nested_lib_case

NEG_OK=0
NEG_FAIL_BEFORE=$FAIL
for nsrc in "$TDIR"/neg/*.ada; do
    nbase="$(basename "$nsrc" .ada)"
    run_neg_case "$nbase" "$nsrc"
    NEG_OK=$((NEG_OK + 1))
done
echo "  DONE negative legality/binder suite ($NEG_OK cases, new failures=$((FAIL - NEG_FAIL_BEFORE)))"

echo "=== Ada 83 Conformance Results: PASS=$PASS FAIL=$FAIL ==="
[ "$FAIL" -eq 0 ]
