#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Secondary Algol 68RS Benchmark Suite Runner:
#   Benchmarks a68-pir/pirc (-O0, -O2, -O3) on 6 real-world permissive-licensed
#   UK Defence Research Agency (DRA) Malvern Algol 68RS ctrans compiler and
#   liba68prel prelude libraries (Crown Copyright 1984-1994, LICENCE-DRA):
#     a68_dra_lookup        (ctrans src/lookup.a68, 413 LOC)
#     a68_dra_denotations   (ctrans src/denotations.a68 + incinstallation + centities + strops)
#     a68_dra_modes         (ctrans src/modes.a68, 1,498 LOC + incmode + centities + incvalue)
#     a68_dra_putstrings    (liba68prel putstrings.a68, 626 LOC + iobasics + strops)
#     a68_dra_commandsyntax (liba68prel commandreader.a68 + commandsyntax.a68 + putstrings + messageproc, ~2,200 LOC)
#     a68_dra_msg_options   (liba68prel messageproc.a68 + options.a68 + osmessages + iomessages + strops)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
A68_DIR="$ROOT/frontends/a68-pir"
A68_PIR="${A68_PIR:-$A68_DIR/bin/a68-pir}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
BENCHES="${BENCHES:-all}"
UP="$SUITE_DIR/.upstream"

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

"$SUITE_DIR/fetch_upstream.sh" a68

STD_DIR="$A68_DIR/build/stdlib/$TARGET"
STD_LIB="$STD_DIR/liba68stdlib.a"
RT_LIB="$A68_DIR/build/runtime/$TARGET/liba68rt.a"

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/secondary_a68.tsv}"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sec_a68.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

STATS_REPORT="$TMP/stats_report"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/lib/stats_report.c" -o "$STATS_REPORT" -lm

echo "=== Secondary Algol 68RS Benchmark Suite (target=${TARGET}) ==="
echo "  pirc: $("$PIRC" --version)"
echo "  src : UK DRA Malvern Algol 68RS ctrans & liba68prel (Crown Copyright, LICENCE-DRA)"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

get_text_size() { size "$1" 2>/dev/null | awk 'NR==2{print $1}' || echo 0; }
time_binary()   { "$STATS_REPORT" time-binary "$1"; }

# Stage an upstream DRA .a68 file into $2, preserving its Crown Copyright legend
# and removing only the 1-line ctrans-specific `configinfo A68CONFIG "...";` directive.
stage_dra() {
    local src="$1"
    local dst="$2"
    sed '/^configinfo[[:space:]]*A68CONFIG[[:space:]]*"[^"]*";[[:space:]]*$/d' "$src" > "$dst"
}

# Write minimal pure-Algol 68RS host shims (zero ALIEN/C inline) for DRA modules
write_prel_shims() {
    local wdir="$1"
    cat > "$wdir/osif.a68" << 'EOF'
DECS osif CONTEXT VOID:
  MODE IOSTATUS = INT;
  IOSTATUS io_ok = 0, io_eof = 1, io_error = 2, io_no_newline = 3;
  SKIP
KEEP IOSTATUS, io_ok, io_eof, io_error, io_no_newline
FINISH
EOF
    cat > "$wdir/numberstr.a68" << 'EOF'
DECS numberstr CONTEXT VOID:
  MODE NUMBER = UNION (SHORT INT, INT, LONG INT, REAL);
  PROC whole = (NUMBER n, INT width) REF VECTOR [] CHAR:
  BEGIN
     INT v = CASE n IN (SHORT INT s): LENG s, (INT i): i, (LONG INT l): SHORTEN l, (REAL r): ROUND r ESAC;
     BOOL neg = v < 0;
     INT av := ABS v;
     VECTOR [32] CHAR buf;
     INT pos := 32;
     IF av = 0 THEN buf[pos] := "0"; pos MINUSAB 1
     ELSE WHILE av > 0 DO buf[pos] := REPR (ABS "0" + av MOD 10); pos MINUSAB 1; av OVERAB 10 OD
     FI;
     IF neg THEN buf[pos] := "-"; pos MINUSAB 1 FI;
     INT len = 32 - pos;
     INT w = ABS width;
     IF w <= len THEN HEAP VECTOR [len] CHAR := buf[pos+1:32]
     ELSE
        REF VECTOR [] CHAR out = HEAP VECTOR [w] CHAR;
        FOR i TO w - len DO out[i] := " " OD;
        out[w - len + 1 : w] := buf[pos+1:32];
        out
     FI
  END;
  PROC fixed = (NUMBER n, INT width, INT after) REF VECTOR [] CHAR:
  BEGIN
     REAL rv = CASE n IN (SHORT INT s): LENG s, (INT i): i, (LONG INT l): SHORTEN l, (REAL r): r ESAC;
     INT scale := 1;
     TO after DO scale TIMESAB 10 OD;
     INT iv = ROUND (rv * scale);
     INT ip = ABS iv OVER scale;
     INT fp = ABS iv MOD scale;
     REF VECTOR [] CHAR s1 = whole(IF iv < 0 THEN -ip ELSE ip FI, 0);
     REF VECTOR [] CHAR s2 = whole(fp + scale, 0);
     INT n1 = UPB s1, n2 = after;
     INT tot = n1 + 1 + n2;
     INT w = IF ABS width > tot THEN ABS width ELSE tot FI;
     REF VECTOR [] CHAR out = HEAP VECTOR [w] CHAR;
     FOR i TO w - tot DO out[i] := " " OD;
     INT o = w - tot;
     out[o + 1 : o + n1] := s1;
     out[o + n1 + 1] := ".";
     out[o + n1 + 2 : w] := s2[2 : n2 + 1];
     out
  END;
  PROC float = (NUMBER n, INT width, INT after, INT exp) REF VECTOR [] CHAR: fixed(n, width, after);
  SKIP
KEEP NUMBER, whole, fixed, float
FINISH
EOF
    cat > "$wdir/osinterface.a68" << 'EOF'
DECS osinterface CONTEXT VOID USE osif, putstrings:
  RCH screen := NIL;
  SKIP
KEEP IOSTATUS, io_ok, io_eof, io_error, io_no_newline, screen
FINISH
EOF
}

write_ctrans_shims() {
    local wdir="$1"
    cat > "$wdir/cif.a68" << 'EOF'
DECS cif CONTEXT VOID:
  MODE CCHARPTR = REF VECTOR [] CHAR;
  SKIP
KEEP CCHARPTR
FINISH
EOF
    cat > "$wdir/usefulops.a68" << 'EOF'
DECS usefulops CONTEXT VOID USE strops:
  PROC charinstring = (CHAR c, REF INT pos, VECTOR [] CHAR s) BOOL:
  BEGIN
     BOOL found := FALSE;
     FOR i TO UPB s WHILE NOT found DO
        IF s[i] = c THEN pos := i; found := TRUE FI
     OD;
     found
  END;
  OP CHARINVEC = (CHAR c, VECTOR [] CHAR s) INT:
  BEGIN INT p := 0; IF charinstring(c, p, s) THEN p ELSE 0 FI END;
  OP CAPITALISED = (VECTOR [] CHAR s) VECTOR [] CHAR:
  BEGIN
     VECTOR [UPB s] CHAR r := s;
     FOR i TO UPB r DO
        INT a = ABS r[i];
        IF a >= ABS "a" AND a <= ABS "z" THEN r[i] := REPR (a - 32) FI
     OD;
     r
  END;
  OP SCANTO = (CHAR c, VECTOR [] CHAR s) VECTOR [] CHAR:
  BEGIN
     INT p := 0;
     IF charinstring(c, p, s) THEN s[:p-1] ELSE s FI
  END;
  PROC whole = (UNION (INT, LONG INT) n, INT w) VECTOR [] CHAR:
  BEGIN
     INT v = CASE n IN (INT i): i, (LONG INT l): SHORTEN l ESAC;
     intchars(v)
  END;
  PROC upb = (VECTOR [] CHAR s) INT: UPB s;
  SKIP
KEEP RVC, STR, charinstring, CHARINVEC(CHAR, VECTOR [] CHAR),
     CAPITALISED(VECTOR [] CHAR), SCANTO(CHAR, VECTOR [] CHAR),
     concat, MAKERVC(STR), MAKERVC(CHAR), intchars, whole, upb
FINISH
EOF
    cat > "$wdir/environment.a68" << 'EOF'
DECS environment CONTEXT VOID:
  BOOL long long option := TRUE;
  BOOL verbose option := FALSE;
  BOOL no struct result option := FALSE;
  BOOL check option := FALSE;
  BOOL debug option := FALSE;
  LONG INT longmaxint = LONG 9223372036854775807;
  INT maxabschar = 255;
  PROC fault = (VECTOR [] CHAR msg, INT n) VOID: SKIP;
  PROC error = (INT n) VOID: SKIP;
  PROC terminal error = (INT n) VOID: SKIP;
  PROC warning = (INT n) VOID: SKIP;
  PROC message = (INT n) VECTOR [] CHAR: "";
  PROC list = (VECTOR [] CHAR s) VOID: SKIP;
  OP ASSERT = (VECTOR [] CHAR msg, BOOL cond) VOID: SKIP;
  SKIP
KEEP long long option, verbose option, no struct result option, check option, debug option,
     longmaxint, maxabschar, fault, error, terminal error, warning, message, list,
     ASSERT(VECTOR [] CHAR, BOOL)
FINISH
EOF
    cat > "$wdir/common.a68" << 'EOF'
DECS common CONTEXT VOID USE incinstallation:
  MODE ID = STRUCT 32 CHAR;
  MODE AMODELIST,
       AMODE = STRUCT (INT mode, modeproc, REF AMODELIST el),
       AMODELIST = STRUCT (REF AMODE am, REF AMODELIST rest);
  MODE MODELIST = STRUCT (INT mode, REF MODELIST rest),
       PRIMITIVE = INT,
       PRC = STRUCT (INT deproc),
       UNN = STRUCT (INT rdenno, REF MODELIST modelist),
       PROCP = STRUCT (INT deproc, REF MODELIST pars),
       SELIST = STRUCT (INT mode, fieldno, ID name, REF SELIST rest),
       STRCT = STRUCT (INT rdenno, deflex, REF SELIST sels),
       ISTRUCT = STRUCT (INT rdenno, imode, length, deflex),
       VCTOR = STRUCT (INT rdenno, vecmode, deflex),
       ARRAY = STRUCT (INT rdenno, mode, nods, deflex),
       STENLIST = STRUCT (INT mode, rdenno, REF STENLIST rest),
       STEN = STRUCT (INT mode, REF STENLIST stenlist),
       SAMEAS = STRUCT (INT mode),
       MDE = UNION (PRIMITIVE, REF UNN, REF PROCP, REF STRCT,
                    REF ISTRUCT, REF PRC, REF VCTOR,
                    REF ARRAY, REF STEN, REF AMODE, SAMEAS);
  SKIP
KEEP ID, AMODELIST, AMODE, MODELIST, PRIMITIVE, PRC, UNN, PROCP, SELIST,
     STRCT, ISTRUCT, VCTOR, ARRAY, STENLIST, STEN, SAMEAS, MDE
FINISH
EOF
    cat > "$wdir/environ.a68" << 'EOF'
DECS environ CONTEXT VOID USE incenviron:
  PROC current level = INT: 0;
  INT modes stream = 1;
  OP LOCDECSTREAM = (INT lvl) INT: lvl;
  SKIP
KEEP current level, modes stream, LOCDECSTREAM(INT)
FINISH
EOF
    cat > "$wdir/uniquenameserver.a68" << 'EOF'
DECS uniquenameserver CONTEXT VOID USE incinstallation:
  INT seq := 0;
  PROC new unique name = UNAME:
  BEGIN
     seq PLUSAB 1;
     UNAME u := ("A", "A", "A", "A", "A", "A", "A");
     INT v := seq;
     FOR i FROM 7 BY -1 TO 1 DO
        u[i] := REPR (ABS "A" + v MOD 26);
        v OVERAB 26
     OD;
     u
  END;
  SKIP
KEEP new unique name
FINISH
EOF
    cat > "$wdir/coutput.a68" << 'EOF'
DECS coutput CONTEXT VOID USE centities:
  MODE COUTPUTMODE = UNION (CFRAGMENT, CHAR, CNEWLINE);
  INT coutput_acc := 0;
  PROC write c stream = (VECTOR [] COUTPUTMODE strs, INT stream) VOID:
  BEGIN
     FOR i TO UPB strs DO
        CASE strs[i] IN
        (CFRAGMENT s):
           FOR j TO UPB s DO
              coutput_acc := (coutput_acc * 31 + ABS s[j]) MOD 100000007
           OD,
        (CHAR c):
           coutput_acc := (coutput_acc * 31 + ABS c) MOD 100000007,
        (CNEWLINE):
           coutput_acc := (coutput_acc * 31 + 10) MOD 100000007
        ESAC
     OD
  END;
  PROC mode stream = (INT lvl) INT: lvl;
  PROC nonlocals stream = (INT lvl) INT: lvl;
  PROC code stream = (INT lvl) INT: lvl;
  SKIP
KEEP COUTPUTMODE, coutput_acc, write c stream, mode stream, nonlocals stream, code stream
FINISH
EOF
    cat > "$wdir/moduletracer.a68" << 'EOF'
DECS moduletracer CONTEXT VOID:
  OP TRACELEVEL = (VECTOR [] CHAR s) INT: 0;
  PROC trace = (INT lvl, VECTOR [] CHAR msg) VOID: SKIP;
  SKIP
KEEP TRACELEVEL(VECTOR [] CHAR), trace
FINISH
EOF
}

# run_a68_bench <name> <work_dir> <staredit_or_dash> <mod_files...> -- <main_a68>
run_a68_bench() {
    local bname="$1"
    local wdir="$2"
    local staredit="$3"
    shift 3
    local extra=()
    if [ "$staredit" != "-" ]; then
        extra=(--staredit "$staredit")
    fi

    local pirs=()
    local fe_ok=1
    for f in "$@"; do
        local stem
        stem="$(basename "$f" .a68)"
        local pir="$wdir/${stem}.pir"
        if ! "$A68_PIR" --target="$TARGET" -I "$STD_DIR" -I "$wdir" --out-dir "$wdir" \
                ${extra[@]+"${extra[@]}"} -o "$pir" "$wdir/$f" 2>"$TMP/err.txt"; then
            echo "  [$bname/a68-pir] FRONTEND FAIL on $f:"
            head -n 10 "$TMP/err.txt" | sed 's/^/    /'
            fe_ok=0
            break
        fi
        pirs+=("$pir")
    done
    if [ "$fe_ok" -eq 0 ]; then
        printf "%s\tpirc_O2\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        return 0
    fi

    local ref_chk=""
    for opt_lbl in "pirc_O0:-O0" "pirc_O2:-O2" "pirc_O3:-O3"; do
        IFS=: read -r lbl oflag <<< "$opt_lbl"
        local objs=()
        local ok=1
        for pir in "${pirs[@]}"; do
            local obj="${pir%.pir}_${lbl}.o"
            if ! "$PIRC" --target="$TARGET" "$oflag" -c "$pir" -o "$obj" 2>"$TMP/err.txt"; then
                echo "  [$bname/$lbl] BACKEND FAIL on $(basename "$pir"):"
                head -n 8 "$TMP/err.txt" | sed 's/^/    /'
                ok=0
                break
            fi
            objs+=("$obj")
        done
        local pbin="$TMP/${bname}_${lbl}"
        if [ "$ok" -eq 1 ] && cc "${objs[@]}" "$STD_LIB" "$RT_LIB" -lm -lpthread -o "$pbin" 2>"$TMP/err.txt"; then
            local sz
            sz="$(get_text_size "$pbin")"
            set +e
            local tres
            tres="$(time_binary "$pbin" 2>"$TMP/rerr.txt")"
            local rc=$?
            set -e
            if [ "$rc" -ne 0 ]; then
                echo "  [$bname/$lbl] RUN FAIL (rc=$rc):"
                "$pbin" >/dev/null 2>"$TMP/rerr2.txt" || echo "    exit=$?"
                head -n 5 "$TMP/rerr2.txt" | sed 's/^/    /'
                printf "%s\t%s\t0\t0\t%s\t\tRUN_FAIL\n" "$bname" "$lbl" "$sz" >> "$OUT_TSV"
            else
                local med min chk st
                read -r med min chk <<< "$tres"
                st="OK"
                if [ -z "$ref_chk" ]; then ref_chk="$chk"; elif [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
                printf "  %-22s %-8s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                    "$bname" "$lbl" "$med" "$min" "$sz" "$chk" "$st"
                printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n" "$bname" "$lbl" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
            fi
        else
            if [ "$ok" -eq 1 ]; then
                echo "  [$bname/$lbl] LINK FAIL:"
                head -n 8 "$TMP/err.txt" | sed 's/^/    /'
            fi
            printf "%s\t%s\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" "$lbl" >> "$OUT_TSV"
        fi
    done
}

# 1. DRA Malvern ctrans keyword lookup (src/lookup.a68)
if want_bench a68_dra_lookup; then
    W="$TMP/src_lookup"
    mkdir -p "$W"
    write_ctrans_shims "$W"
    stage_dra "$UP/a68_dra_src/lookup.a68" "$W/lookup.a68"
    cp "$SCRIPT_DIR/bench_dra_lookup.a68" "$W/bench_dra_lookup.a68"
    run_a68_bench a68_dra_lookup "$W" - \
        environment.a68 lookup.a68 bench_dra_lookup.a68
fi

# 2. DRA Malvern ctrans denotation & radix translator (src/denotations.a68)
if want_bench a68_dra_denotations; then
    W="$TMP/src_denotations"
    mkdir -p "$W"
    write_ctrans_shims "$W"
    stage_dra "$UP/a68_dra_prel/strops.a68"        "$W/strops.a68"
    stage_dra "$UP/a68_dra_src/incinstallation.a68" "$W/incinstallation.a68"
    stage_dra "$UP/a68_dra_src/centities.a68"       "$W/centities.a68"
    stage_dra "$UP/a68_dra_src/denotations.a68"     "$W/denotations.a68"
    cp "$SCRIPT_DIR/bench_dra_denotations.a68" "$W/bench_dra_denotations.a68"
    run_a68_bench a68_dra_denotations "$W" L \
        strops.a68 cif.a68 usefulops.a68 incinstallation.a68 centities.a68 \
        environment.a68 denotations.a68 bench_dra_denotations.a68
fi

# 3. DRA Malvern ctrans structural mode table & C-type generator (src/modes.a68, 1,498 LOC)
if want_bench a68_dra_modes; then
    W="$TMP/src_modes"
    mkdir -p "$W"
    write_ctrans_shims "$W"
    stage_dra "$UP/a68_dra_prel/strops.a68"         "$W/strops.a68"
    stage_dra "$UP/a68_dra_src/incinstallation.a68" "$W/incinstallation.a68"
    stage_dra "$UP/a68_dra_src/incmode.a68"         "$W/incmode.a68"
    stage_dra "$UP/a68_dra_src/incenviron.a68"      "$W/incenviron.a68"
    stage_dra "$UP/a68_dra_src/centities.a68"       "$W/centities.a68"
    stage_dra "$UP/a68_dra_src/incvalue.a68"        "$W/incvalue.a68"
    stage_dra "$UP/a68_dra_src/modes.a68"           "$W/modes.a68"
    cp "$SCRIPT_DIR/bench_dra_modes.a68" "$W/bench_dra_modes.a68"
    run_a68_bench a68_dra_modes "$W" L \
        strops.a68 usefulops.a68 incinstallation.a68 incmode.a68 incenviron.a68 \
        centities.a68 incvalue.a68 environment.a68 common.a68 environ.a68 \
        uniquenameserver.a68 coutput.a68 moduletracer.a68 modes.a68 \
        bench_dra_modes.a68
fi

# 4. DRA Malvern ELLA/Algol 68RS formatted transput (liba68prel/putstrings.a68)
if want_bench a68_dra_putstrings; then
    W="$TMP/src_putstrings"
    mkdir -p "$W"
    write_prel_shims "$W"
    stage_dra "$UP/a68_dra_prel/strops.a68"     "$W/strops.a68"
    stage_dra "$UP/a68_dra_prel/iobasics.a68"   "$W/iobasics.a68"
    stage_dra "$UP/a68_dra_prel/putstrings.a68" "$W/putstrings.a68"
    cp "$SCRIPT_DIR/bench_dra_putstrings.a68" "$W/bench_dra_putstrings.a68"
    run_a68_bench a68_dra_putstrings "$W" - \
        osif.a68 strops.a68 numberstr.a68 iobasics.a68 putstrings.a68 \
        bench_dra_putstrings.a68
fi

# 5. DRA Malvern ELLA recursive-descent command syntax & reader (~2,200 LOC)
if want_bench a68_dra_commandsyntax; then
    W="$TMP/src_commandsyntax"
    mkdir -p "$W"
    write_prel_shims "$W"
    stage_dra "$UP/a68_dra_prel/strops.a68"        "$W/strops.a68"
    stage_dra "$UP/a68_dra_prel/messageproc.a68"   "$W/messageproc.a68"
    stage_dra "$UP/a68_dra_prel/iobasics.a68"      "$W/iobasics.a68"
    stage_dra "$UP/a68_dra_prel/putstrings.a68"    "$W/putstrings.a68"
    stage_dra "$UP/a68_dra_prel/commandsyntax.a68" "$W/commandsyntax.a68"
    stage_dra "$UP/a68_dra_prel/commandreader.a68" "$W/commandreader.a68"
    cp "$SCRIPT_DIR/bench_dra_commandsyntax.a68" "$W/bench_dra_commandsyntax.a68"
    run_a68_bench a68_dra_commandsyntax "$W" - \
        osif.a68 strops.a68 messageproc.a68 numberstr.a68 iobasics.a68 \
        putstrings.a68 osinterface.a68 commandsyntax.a68 commandreader.a68 \
        bench_dra_commandsyntax.a68
fi

# 6. DRA Malvern structured diagnostic messages & options bitset algebra
if want_bench a68_dra_msg_options; then
    W="$TMP/src_msg_options"
    mkdir -p "$W"
    stage_dra "$UP/a68_dra_prel/strops.a68"      "$W/strops.a68"
    stage_dra "$UP/a68_dra_prel/options.a68"     "$W/options.a68"
    stage_dra "$UP/a68_dra_prel/messageproc.a68" "$W/messageproc.a68"
    stage_dra "$UP/a68_dra_prel/osmessages.a68"  "$W/osmessages.a68"
    stage_dra "$UP/a68_dra_prel/iomessages.a68"  "$W/iomessages.a68"
    cp "$SCRIPT_DIR/bench_dra_msg_options.a68" "$W/bench_dra_msg_options.a68"
    run_a68_bench a68_dra_msg_options "$W" - \
        strops.a68 options.a68 messageproc.a68 osmessages.a68 iomessages.a68 \
        bench_dra_msg_options.a68
fi

"$STATS_REPORT" mainframe "$OUT_TSV" "pirc_O0"
echo ""
echo "Results written to: $OUT_TSV"
