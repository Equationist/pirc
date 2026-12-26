#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Secondary Ada 83 Benchmark Suite Runner:
#   Compares ada-pir/pirc against GNAT (GCC Ada -gnat83) on 9 real-world
#   permissive-licensed upstream Ada 83 libraries from the Public Ada Library (ASE2):
#     ada_dlist       (Richard Conn 1988 SIMTEL20 Double_List_With_Sort, 1,800 LOC)
#     ada_stab        (Stanford Anna Compiler Symbol_Table_Manager, 1987, 3,083 LOC)
#     ada_kalle       (Kalle Utilities: generic B_Tree_Avl + Deque_Types + Boolean_Set, 1995)
#     ada_nwg         (ISO/SIGAda Numerics Working Group Generic_Real_Types linear algebra)
#     ada_codywait    (USAF Whitaker & Eicholz Generic_Math_Functions, 1986, 1,856 LOC)
#     ada_sort_search (Stanford Sort_Utilities + Search_Utilities, 1985-88)
#     ada_vstring     (Rational Software Corp Vstring dynamic string library, 17 units, 1990)
#     ada_lparse_gset (Richard Conn Line_Parser 1988 + TI/Booch Ch.15 Set_Package 1985)
#     ada_occ         (Aerospace Corp 1993 MIL-STD-1750A Object Code Compression)
#     ada_fft         (USAF Raduenz/Suter/Christensen 1993 Glassman General-N FFT)
#     ada_matrix      (NADC Roger Lee / Art Adamson 1984-91 MATRIX_PACKAGE)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
ADA_CC="${ADA_CC:-$ROOT/frontends/ada-pir/ada-pir}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
OPT="${OPT:--O3}"
BENCHES="${BENCHES:-all}"
UP="$SUITE_DIR/.upstream"
GNAT_LARGS="$(pir_gnat_largs)"

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

"$SUITE_DIR/fetch_upstream.sh" ada

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/secondary_ada83_${OPT#-}.tsv}"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sec_ada.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

STATS_REPORT="$TMP/stats_report"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/lib/stats_report.c" -o "$STATS_REPORT" -lm

GNATMAKE="$(pir_find_tool gnatmake || true)"
if [ "${GNAT:-}" = "none" ]; then GNATMAKE=""; fi

echo "=== Secondary Ada 83 Benchmark Suite (target=${TARGET}, opt=${OPT}) ==="
echo "  pirc: $("$PIRC" --version)"
echo "  gnat: ${GNATMAKE:-none}"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

get_text_size() { size "$1" 2>/dev/null | awk 'NR==2{print $1}' || echo 0; }

# run_ada_bench <name> <work_dir> <main_adb> <unit_files...>
#   <unit_files...> must be in Ada 83 library dependency order (specs before bodies).
run_ada_bench() {
    local bname="$1"
    local wdir="$2"
    local main_adb="$3"
    shift 3
    local units=("$@")
    local ref_chk=""

    # 1. ada-pir + pirc
    local pbin="$TMP/${bname}_pirc"
    local plib="$TMP/lib_${bname}"
    local all_srcs=()
    for u in "${units[@]}"; do all_srcs+=("$wdir/$u"); done
    all_srcs+=("$wdir/$main_adb")

    if PIRC="$PIRC" "$ADA_CC" --target="$TARGET" "$OPT" -L "$plib" "${all_srcs[@]}" -o "$pbin" 2>"$TMP/err.txt"; then
        local sz
        sz="$(get_text_size "$pbin")"
        set +e
        local out
        out="$("$pbin" 2>"$TMP/rerr.txt")"
        local rc=$?
        set -e
        if [ "$rc" -ne 0 ]; then
            echo "  [$bname/pirc] RUN FAIL (rc=$rc):"
            cat "$TMP/rerr.txt" | head -n 5 | sed 's/^/    /'
            printf "%s\tpirc\t0\t0\t%s\t\tRUN_FAIL\n" "$bname" "$sz" >> "$OUT_TSV"
        else
            local med min chk
            med="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MEDIAN_MS=/){sub(/^MEDIAN_MS=/,"",$i); print $i}}')"
            min="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MIN_MS=/){sub(/^MIN_MS=/,"",$i); print $i}}')"
            chk="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){sub(/^CHK=/,"",$i); print $i}}')"
            ref_chk="$chk"
            printf "  %-18s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [OK]\n" \
                "$bname" "pirc" "$med" "$min" "$sz" "$chk"
            printf "%s\tpirc\t%s\t%s\t%s\t%s\tOK\n" "$bname" "$med" "$min" "$sz" "$chk" >> "$OUT_TSV"
        fi
    else
        echo "  [$bname/pirc] BUILD FAIL:"
        head -n 10 "$TMP/err.txt" | sed 's/^/    /'
        printf "%s\tpirc\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
    fi

    # 2. GNAT (GCC Ada -gnat83)
    if [ -n "$GNATMAKE" ]; then
        local gdir="$TMP/gnat_${bname}"
        mkdir -p "$gdir"
        cp "$wdir"/*.ad* "$gdir"/
        local gbin="$gdir/$bname"
        # shellcheck disable=SC2086
        if (cd "$gdir" && "$GNATMAKE" -q -gnat83 -gnatq "$OPT" "$main_adb" -o "$gbin" -largs $GNAT_LARGS) 2>"$TMP/gerr.txt"; then
            local sz
            sz="$(get_text_size "$gbin")"
            set +e
            local out
            out="$("$gbin" 2>"$TMP/rerr.txt")"
            local rc=$?
            set -e
            if [ "$rc" -ne 0 ]; then
                echo "  [$bname/gnat] RUN FAIL (rc=$rc):"
                cat "$TMP/rerr.txt" | head -n 5 | sed 's/^/    /'
                printf "%s\tgnat\t0\t0\t%s\t\tRUN_FAIL\n" "$bname" "$sz" >> "$OUT_TSV"
            else
                local med min chk st
                med="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MEDIAN_MS=/){sub(/^MEDIAN_MS=/,"",$i); print $i}}')"
                min="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^MIN_MS=/){sub(/^MIN_MS=/,"",$i); print $i}}')"
                chk="$(echo "$out" | awk '{for(i=1;i<=NF;i++) if($i~/^CHK=/){sub(/^CHK=/,"",$i); print $i}}')"
                st="OK"
                if [ -n "$ref_chk" ] && [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
                printf "  %-18s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                    "$bname" "gnat" "$med" "$min" "$sz" "$chk" "$st"
                printf "%s\tgnat\t%s\t%s\t%s\t%s\t%s\n" "$bname" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
            fi
        else
            echo "  [$bname/gnat] BUILD FAIL:"
            head -n 10 "$TMP/gerr.txt" | sed 's/^/    /'
            printf "%s\tgnat\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        fi
    fi
}

# 1. Richard Conn SIMTEL20 Double_List_With_Sort
if want_bench ada_dlist; then
    W="$TMP/src_dlist"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_dlist/dlist.src" | awk '
        /^--double_list_with_sort\.ada/ { out="s"; next }
        /^--dltest\.sub/                { out=""; next }
        out=="s" && /^package body DOUBLE_LIST_WITH_SORT/ { out="b" }
        out=="s" { print > "'"$W"'/double_list_with_sort.ads" }
        out=="b" { print > "'"$W"'/double_list_with_sort.adb" }
    '
    cp "$SCRIPT_DIR/bench_dlist.adb" "$W/bench_dlist.adb"
    run_ada_bench ada_dlist "$W" bench_dlist.adb \
        double_list_with_sort.ads double_list_with_sort.adb
fi

# 2. Stanford Anna Compiler Symbol_Table_Manager
if want_bench ada_stab; then
    W="$TMP/src_stab"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_stab/stab1.ada" | awk '
        /^package body Symbol_Table_Manager/ { body=1 }
        { if (!body) print > "'"$W"'/symbol_table_manager.ads"; else print > "'"$W"'/symbol_table_manager.adb" }
    '
    cp "$SCRIPT_DIR/bench_stab.adb" "$W/bench_stab.adb"
    run_ada_bench ada_stab "$W" bench_stab.adb \
        symbol_table_manager.ads symbol_table_manager.adb
fi

# 3. Kalle Utilities Library (b_tree_avl, deque_types, boolean_set)
if want_bench ada_kalle; then
    W="$TMP/src_kalle"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_kalle/kalle.src" | LC_ALL=C awk '
        /^--booleset\.ads/ { out="'"$W"'/boolean_set.ads"; next }
        /^--btreeavl\.ads/ { out="'"$W"'/b_tree_avl.ads"; next }
        /^--dequtype\.ads/ { out="'"$W"'/deque_types.ads"; next }
        /^--choice\.ads/   { out=""; next }
        /^--booleset\.adb/ { out="'"$W"'/boolean_set.adb"; next }
        /^--btreeavl\.adb/ { out="'"$W"'/b_tree_avl.adb"; next }
        /^--dequtype\.adb/ { out="'"$W"'/deque_types.adb"; next }
        /^--choice\.adb/   { out=""; next }
        /^--[a-z_]+\.(ads|adb)/ { out=""; next }
        { if (out != "") print > out }
    '
    cp "$SCRIPT_DIR/bench_kalle.adb" "$W/bench_kalle.adb"
    run_ada_bench ada_kalle "$W" bench_kalle.adb \
        b_tree_avl.ads deque_types.ads boolean_set.ads \
        b_tree_avl.adb deque_types.adb boolean_set.adb
fi

# 4. ISO/SIGAda Numerics Working Group Generic_Real_Types
if want_bench ada_nwg; then
    W="$TMP/src_nwg"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/ae.a" | awk '
        /^package body Array_Exceptions/ { body=1 }
        { if (!body) print > "'"$W"'/array_exceptions.ads"; else print > "'"$W"'/array_exceptions.adb" }
    '
    LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/grt.a"   > "$W/generic_real_types.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_nwg1/grt_b.a" > "$W/generic_real_types.adb"
    cp "$SCRIPT_DIR/bench_nwg.adb" "$W/bench_nwg.adb"
    run_ada_bench ada_nwg "$W" bench_nwg.adb \
        array_exceptions.ads array_exceptions.adb \
        generic_real_types.ads generic_real_types.adb
fi

# 5. USAF Whitaker & Eicholz Generic_Math_Functions (Cody-Waite)
if want_bench ada_codywait; then
    W="$TMP/src_codywait"
    mkdir -p "$W"
    # Replace VMS-specific Error_Log file I/O (Name(Standard_Output) -> "/dev/null")
    # and open Error_Log before Log(Xmax) elaboration for POSIX portability.
    LC_ALL=C tr -d '\r' < "$UP/ada_codywait/codywaite.src" | awk '
        NR <= 52 { print > "'"$W"'/generic_math_functions.ads" }
        NR >= 53 {
            if ($0 ~ /^begin$/ && NR > 1840) {
                print > "'"$W"'/generic_math_functions.adb"
                print "    Create (Error_Log, Out_File, \"/dev/null\");" > "'"$W"'/generic_math_functions.adb"
                next
            }
            if ($0 ~ /Create \(Error_Log, Out_File, Name/) {
                print "        null;" > "'"$W"'/generic_math_functions.adb"
                next
            }
            print > "'"$W"'/generic_math_functions.adb"
        }
    '
    cp "$SCRIPT_DIR/bench_codywait.adb" "$W/bench_codywait.adb"
    run_ada_bench ada_codywait "$W" bench_codywait.adb \
        generic_math_functions.ads generic_math_functions.adb
fi

# 6. Stanford Sort_Utilities + Search_Utilities
if want_bench ada_sort_search; then
    W="$TMP/src_sort"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_sortarry/sortarry.ada" | awk '
        /^package body Sort_Utilities/ { body=1 }
        { if (!body) print > "'"$W"'/sort_utilities.ads"; else print > "'"$W"'/sort_utilities.adb" }
    '
    LC_ALL=C tr -d '\r' < "$UP/ada_search/search.ada" | awk '
        /^package body Search_Utilities/ { body=1 }
        { if (!body) print > "'"$W"'/search_utilities.ads"; else print > "'"$W"'/search_utilities.adb" }
    '
    cp "$SCRIPT_DIR/bench_sort_search.adb" "$W/bench_sort_search.adb"
    run_ada_bench ada_sort_search "$W" bench_sort_search.adb \
        sort_utilities.ads search_utilities.ads \
        sort_utilities.adb search_utilities.adb
fi

# 7. Rational Software Corp Vstring Library (17 compilation units)
if want_bench ada_vstring; then
    W="$TMP/src_vstring"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsType_s.a"     > "$W/vstring_type.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsHeap_s.a"     > "$W/vstring_heap.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsHeap_b.a"     > "$W/vstring_heap.adb"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsQuery_s.a2"   > "$W/vstring_query.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsQuery_b.a1"   > "$W/vstring_query.adb"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsAssign_s.a2"  > "$W/vstring_assign.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsAssign_b.a1"  > "$W/vstring_assign.adb"
    # Rational VsCase_s.a initializes 128-entry Ada 83 7-bit ASCII tables; constrain index
    # to Ascii.Nul .. Ascii.Del so GNAT's 256-entry Latin-1 Character also accepts it.
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsCase_s.a" | \
        sed 's/array (Character) of Character/array (Character range Ascii.Nul .. Ascii.Del) of Character/' \
        > "$W/vstring_case.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsCase_b.a"     > "$W/vstring_case.adb"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsCompare_s.a2" > "$W/vstring_compare.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsCompare_b.a1" > "$W/vstring_compare.adb"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsEqual_s.a2"   > "$W/vstring_equal.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsEqual_b.a1"   > "$W/vstring_equal.adb"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsHash_s.a"     > "$W/vstring_hash.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsHash_b.a"     > "$W/vstring_hash.adb"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsScan_s.a"     > "$W/vstring_scan.ads"
    LC_ALL=C tr -d '\r' < "$UP/ada_vstring/VsScan_b.a"     > "$W/vstring_scan.adb"
    cp "$SCRIPT_DIR/bench_vstring.adb" "$W/bench_vstring.adb"
    run_ada_bench ada_vstring "$W" bench_vstring.adb \
        vstring_type.ads vstring_heap.ads vstring_query.ads \
        vstring_assign.ads vstring_case.ads vstring_compare.ads \
        vstring_equal.ads vstring_hash.ads vstring_scan.ads \
        vstring_heap.adb vstring_query.adb vstring_assign.adb \
        vstring_case.adb vstring_compare.adb vstring_equal.adb \
        vstring_hash.adb vstring_scan.adb
fi

# 8. Richard Conn Line_Parser + TI/Booch Ch.15 Set_Package
if want_bench ada_lparse_gset; then
    W="$TMP/src_lparse"
    mkdir -p "$W"
    LC_ALL=C tr -d '\r' < "$UP/ada_lparse/lparse.src" | awk '
        /^--line_parser\.ada/ { in_lp=1; next }
        /^--lptest\.ada/      { in_lp=0; next }
        in_lp && /^package body LINE_PARSER/ { body=1 }
        in_lp { if (!body) print > "'"$W"'/line_parser.ads"; else print > "'"$W"'/line_parser.adb" }
    '
    LC_ALL=C tr -d '\r' < "$UP/ada_gset/gset.ada" | awk '
        /^[Pp][Aa][Cc][Kk][Aa][Gg][Ee][[:space:]]+[Bb][Oo][Dd][Yy][[:space:]]+[Ss]et_[Pp]ackage/ { body=1 }
        { if (!body) print > "'"$W"'/set_package.ads"; else print > "'"$W"'/set_package.adb" }
    '
    cp "$SCRIPT_DIR/bench_lparse_gset.adb" "$W/bench_lparse_gset.adb"
    run_ada_bench ada_lparse_gset "$W" bench_lparse_gset.adb \
        line_parser.ads set_package.ads \
        line_parser.adb set_package.adb
fi

# 9. Aerospace Corporation MIL-STD-1750A Object Code Compression (OCC)
if want_bench ada_occ; then
    W="$TMP/src_occ"
    mkdir -p "$W"
    OCC_DIR="$UP/ada_occ/occ"
    [ -d "$OCC_DIR" ] || OCC_DIR="$UP/ada_occ"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/memory_definition_1750a_.ada" > "$W/memory_definition_1750a.ads"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/memory_definition_1750a.ada"  > "$W/memory_definition_1750a.adb"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/memory_hash_table_.ada"       > "$W/memory_hash_table.ads"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/memory_hash_table.ada"        > "$W/memory_hash_table.adb"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/compression_parameters_.ada"  > "$W/compression_parameters.ads"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/compression_parameters.ada"   > "$W/compression_parameters.adb"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/compression_primitives_.ada"  > "$W/compression_primitives.ads"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/compression_primitives.ada"   > "$W/compression_primitives.adb"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/compression_instance_.ada"    > "$W/compression_instance.ads"
    LC_ALL=C tr -d '\r' < "$OCC_DIR/compression_instance.ada"     > "$W/compression_instance.adb"
    cp "$SCRIPT_DIR/bench_occ.adb" "$W/bench_occ.adb"
    run_ada_bench ada_occ "$W" bench_occ.adb \
        memory_definition_1750a.ads memory_definition_1750a.adb \
        memory_hash_table.ads memory_hash_table.adb \
        compression_parameters.ads compression_parameters.adb \
        compression_primitives.ads compression_primitives.adb \
        compression_instance.ads compression_instance.adb
fi

# 10. USAF Raduenz/Suter/Christensen Glassman General-N FFT (ASE2 6728)
if want_bench ada_fft; then
    W="$TMP/src_fft"
    mkdir -p "$W"
    cat > "$W/complex_pkg.ads" <<'EOF'
package Complex_Pkg is
   type Complex is record
      Re : Float;
      Im : Float;
   end record;
   function Complex_Of (Re, Im : Float) return Complex;
   function Real_Part (Z : Complex) return Float;
   function Imag_Part (Z : Complex) return Float;
   function Conjugate (Z : Complex) return Complex;
   function "+" (L, R : Complex) return Complex;
   function "*" (L, R : Complex) return Complex;
   function "/" (L : Complex; R : Float) return Complex;
end Complex_Pkg;
EOF
    cat > "$W/complex_pkg.adb" <<'EOF'
package body Complex_Pkg is
   function Complex_Of (Re, Im : Float) return Complex is
   begin
      return (Re => Re, Im => Im);
   end Complex_Of;

   function Real_Part (Z : Complex) return Float is
   begin
      return Z.Re;
   end Real_Part;

   function Imag_Part (Z : Complex) return Float is
   begin
      return Z.Im;
   end Imag_Part;

   function Conjugate (Z : Complex) return Complex is
   begin
      return (Re => Z.Re, Im => -Z.Im);
   end Conjugate;

   function "+" (L, R : Complex) return Complex is
   begin
      return (Re => L.Re + R.Re, Im => L.Im + R.Im);
   end "+";

   function "*" (L, R : Complex) return Complex is
   begin
      return (Re => L.Re * R.Re - L.Im * R.Im,
              Im => L.Re * R.Im + L.Im * R.Re);
   end "*";

   function "/" (L : Complex; R : Float) return Complex is
   begin
      return (Re => L.Re / R, Im => L.Im / R);
   end "/";
end Complex_Pkg;
EOF
    cat > "$W/type_package.ads" <<'EOF'
with Complex_Pkg;
use Complex_Pkg;
package Type_Package is
   type Complex_Vector is array (Integer range <>) of Complex;
end Type_Package;
EOF
    cat > "$W/math_lib.ads" <<'EOF'
package Math_Lib is
   function Sin (X : Float) return Float;
   function Cos (X : Float) return Float;
end Math_Lib;
EOF
    cat > "$W/math_lib.adb" <<'EOF'
package body Math_Lib is
   Pi      : constant Long_Float := 3.14159265358979323846;
   Two_Pi  : constant Long_Float := 6.28318530717958647693;
   Half_Pi : constant Long_Float := 1.57079632679489661923;

   function Sin (X : Float) return Float is
      V    : Long_Float := Long_Float(X);
      Sign : Long_Float := 1.0;
      X2, Term, Sum : Long_Float;
   begin
      while V > Pi loop V := V - Two_Pi; end loop;
      while V < -Pi loop V := V + Two_Pi; end loop;
      if V < 0.0 then
         V := -V;
         Sign := -1.0;
      end if;
      if V > Half_Pi then
         V := Pi - V;
      end if;
      X2 := V * V;
      Term := V;
      Sum := V;
      for K in 1 .. 6 loop
         Term := -Term * X2 / Long_Float((2 * K) * (2 * K + 1));
         Sum := Sum + Term;
      end loop;
      return Float(Sign * Sum);
   end Sin;

   function Cos (X : Float) return Float is
      V    : Long_Float := Long_Float(X);
      Sign : Long_Float := 1.0;
      X2, Term, Sum : Long_Float;
   begin
      while V > Pi loop V := V - Two_Pi; end loop;
      while V < -Pi loop V := V + Two_Pi; end loop;
      if V < 0.0 then
         V := -V;
      end if;
      if V > Half_Pi then
         V := Pi - V;
         Sign := -1.0;
      end if;
      X2 := V * V;
      Term := 1.0;
      Sum := 1.0;
      for K in 1 .. 6 loop
         Term := -Term * X2 / Long_Float((2 * K - 1) * (2 * K));
         Sum := Sum + Term;
      end loop;
      return Float(Sign * Sum);
   end Cos;
end Math_Lib;
EOF
    LC_ALL=C tr -d '\r' < "$UP/ada_fft/fft_spec.a" > "$W/fft_pack.ads"
    # Spell universal_integer 'Length conversion via Integer for ada-pir
    LC_ALL=C tr -d '\r' < "$UP/ada_fft/fft_body.a" | \
        sed "s/float(FFT_Data'length)/float(Integer(FFT_Data'length))/" \
        > "$W/fft_pack.adb"
    cp "$SCRIPT_DIR/bench_fft.adb" "$W/bench_fft.adb"
    run_ada_bench ada_fft "$W" bench_fft.adb \
        complex_pkg.ads complex_pkg.adb \
        type_package.ads \
        math_lib.ads math_lib.adb \
        fft_pack.ads fft_pack.adb
fi

# 11. NADC Roger Lee / Art Adamson MATRIX_PACKAGE (SIMTEL20)
if want_bench ada_matrix; then
    W="$TMP/src_matrix"
    mkdir -p "$W"
    # Normalize two Ada 83 portability idioms without altering algorithm logic:
    #   1. Explicit Integer range on mixed Integer/universal_integer loop bound (GNAT -gnat83)
    #   2. Explicit Integer(...) around universal_integer 'Length before Float(...) (ada-pir)
    LC_ALL=C tr -d '\r' < "$UP/ada_matrix/matrix.ada" | \
        sed -e "s/for I in P+1..-1 loop/for I in Integer range P+1..-1 loop/" \
            -e "s/float(A'length(1))/float(Integer(A'length(1)))/" | awk '
        /^package body MATRIX_PACKAGE/ { body=1 }
        { if (!body) print > "'"$W"'/matrix_package.ads"; else print > "'"$W"'/matrix_package.adb" }
    '
    cp "$SCRIPT_DIR/bench_matrix.adb" "$W/bench_matrix.adb"
    run_ada_bench ada_matrix "$W" bench_matrix.adb \
        matrix_package.ads matrix_package.adb
fi

BASE_ADA="${GNATMAKE:+gnat}"
[ -z "$BASE_ADA" ] && BASE_ADA="pirc"
"$STATS_REPORT" mainframe "$OUT_TSV" "$BASE_ADA"
echo ""
echo "Results written to: $OUT_TSV"
