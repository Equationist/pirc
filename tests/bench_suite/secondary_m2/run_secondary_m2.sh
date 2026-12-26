#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Secondary Modula-2 (PIM4) Benchmark Suite Runner:
#   Compares m2-pir/pirc against GNU Modula-2 (gm2 -fpim4) on 7 real-world
#   permissive-licensed upstream Modula-2 libraries (GMD Cocktail Apache-2.0
#   and Vrije Universiteit ACK BSD-3-Clause):
#     m2_cocktail_sets    (Cocktail Sets arbitrary-size bitset algebra)
#     m2_cocktail_rel     (Cocktail Relation + Sets Warshall closure & cycle detection)
#     m2_cocktail_sort    (Cocktail Sort generic Quicksort with procedure callbacks)
#     m2_cocktail_lists   (Cocktail Lists generic pointer linked lists)
#     m2_ack_mathlib      (ACK Mathlib 15-KB pure Modula-2 polynomial math)
#     m2_ack_strings_conv (ACK Strings + Conversions string & radix formatting)
#     m2_cocktail_idents  (Cocktail Idents + StringM + DynArray + General)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUITE_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SUITE_DIR/../.." && pwd)"
# shellcheck source=../../lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

PIRC="${PIRC:-$ROOT/build/pirc}"
M2_DIR="$ROOT/frontends/m2-pir"
M2_PIR="${M2_PIR:-$M2_DIR/bin/m2-pir}"
TARGET="${TARGET:-$PIR_HOST_TRIPLE}"
OPT="${OPT:--O3}"
BENCHES="${BENCHES:-all}"
UP="$SUITE_DIR/.upstream"

want_bench() {
    [ "$BENCHES" = "all" ] && return 0
    case " $BENCHES " in *" $1 "*) return 0 ;; *) return 1 ;; esac
}

STD_SBM="$M2_DIR/build/stdlib/$TARGET/sbm"
STD_LIB="$M2_DIR/build/stdlib/$TARGET/libm2stdlib.a"

GM2=""
if [ "${GM2_OFF:-}" != "1" ]; then
    for cand in /opt/homebrew/bin/gm2-16 /opt/homebrew/bin/gm2 \
                "$HOME/.local/opt/gcc16-m2/bin/gm2-16" "$HOME/.local/opt/gcc16-lang/bin/gm2-16" \
                /usr/local/bin/gm2 gm2; do
        if command -v "$cand" >/dev/null 2>&1; then
            GM2="$(command -v "$cand")"
            if [ "$PIR_HOST_OS" = "Darwin" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ]; then
                if file -L "$GM2" 2>/dev/null | grep -q "arm64"; then
                    break
                fi
            else
                break
            fi
        fi
    done
fi

"$SUITE_DIR/fetch_upstream.sh" m2

RESULTS_DIR="$SUITE_DIR/results"
mkdir -p "$RESULTS_DIR"
OUT_TSV="${OUT_TSV:-$RESULTS_DIR/secondary_m2_${OPT#-}.tsv}"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/pirc_sec_m2.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

STATS_REPORT="$TMP/stats_report"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
    "$SUITE_DIR/lib/stats_report.c" -o "$STATS_REPORT" -lm

echo "=== Secondary Modula-2 (PIM4) Benchmark Suite (target=${TARGET}, opt=${OPT}) ==="
echo "  pirc: $("$PIRC" --version)"
echo "  gm2 : ${GM2:-none}"
echo ""

printf "benchmark\tcompiler\tmedian_ms\tmin_ms\tcode_bytes\tchecksum\tstatus\n" > "$OUT_TSV"

get_text_size() { size "$1" 2>/dev/null | awk 'NR==2{print $1}' || echo 0; }
time_binary()   { "$STATS_REPORT" time-binary "$1"; }

# Stage portable PIM4 shims + Cocktail reuse modules in $TMP/cocktail
stage_cocktail() {
    local d="$TMP/cocktail"
    [ -d "$d" ] && return 0
    mkdir -p "$d"
    cat > "$d/CockIO.def" <<'EOF'
DEFINITION MODULE CockIO;
TYPE tFile = INTEGER;
CONST StdInput = 0; StdOutput = 1; StdError = 2;
PROCEDURE ReadC (f: tFile): CHAR;
PROCEDURE ReadI (f: tFile): INTEGER;
PROCEDURE ReadNl (f: tFile);
PROCEDURE EndOfLine (f: tFile): BOOLEAN;
PROCEDURE WriteC (f: tFile; c: CHAR);
PROCEDURE WriteI (f: tFile; n: INTEGER; FieldWidth: CARDINAL);
PROCEDURE WriteN (f: tFile; n: CARDINAL; FieldWidth, Base: CARDINAL);
PROCEDURE WriteS (f: tFile; s: ARRAY OF CHAR);
PROCEDURE WriteB (f: tFile; b: BOOLEAN);
PROCEDURE WriteNl (f: tFile);
END CockIO.
EOF
    cat > "$d/CockIO.mod" <<'EOF'
IMPLEMENTATION MODULE CockIO;
PROCEDURE ReadC (f: tFile): CHAR; BEGIN RETURN 0C; END ReadC;
PROCEDURE ReadI (f: tFile): INTEGER; BEGIN RETURN 0; END ReadI;
PROCEDURE ReadNl (f: tFile); BEGIN END ReadNl;
PROCEDURE EndOfLine (f: tFile): BOOLEAN; BEGIN RETURN TRUE; END EndOfLine;
PROCEDURE WriteC (f: tFile; c: CHAR); BEGIN END WriteC;
PROCEDURE WriteI (f: tFile; n: INTEGER; FieldWidth: CARDINAL); BEGIN END WriteI;
PROCEDURE WriteN (f: tFile; n: CARDINAL; FieldWidth, Base: CARDINAL); BEGIN END WriteN;
PROCEDURE WriteS (f: tFile; s: ARRAY OF CHAR); BEGIN END WriteS;
PROCEDURE WriteB (f: tFile; b: BOOLEAN); BEGIN END WriteB;
PROCEDURE WriteNl (f: tFile); BEGIN END WriteNl;
END CockIO.
EOF
    cat > "$d/rMemory.def" <<'EOF'
DEFINITION MODULE rMemory;
FROM SYSTEM IMPORT ADDRESS;
VAR MemoryUsed: LONGINT;
PROCEDURE Alloc (ByteCount: LONGINT): ADDRESS;
PROCEDURE Free (ByteCount: LONGINT; a: ADDRESS);
END rMemory.
EOF
    cat > "$d/rMemory.mod" <<'EOF'
IMPLEMENTATION MODULE rMemory;
FROM SYSTEM IMPORT ADDRESS;
FROM Storage IMPORT ALLOCATE, DEALLOCATE;
PROCEDURE Alloc (ByteCount: LONGINT): ADDRESS;
VAR a: ADDRESS;
BEGIN
  ALLOCATE (a, VAL (CARDINAL, ByteCount));
  MemoryUsed := MemoryUsed + ByteCount;
  RETURN a;
END Alloc;
PROCEDURE Free (ByteCount: LONGINT; a: ADDRESS);
BEGIN
  DEALLOCATE (a, VAL (CARDINAL, ByteCount));
  MemoryUsed := MemoryUsed - ByteCount;
END Free;
BEGIN
  MemoryUsed := 0;
END rMemory.
EOF
    cat > "$d/General.def" <<'EOF'
DEFINITION MODULE General;
PROCEDURE Min (a, b: INTEGER): INTEGER;
PROCEDURE Max (a, b: INTEGER): INTEGER;
PROCEDURE Log2 (x: LONGINT): CARDINAL;
PROCEDURE Exp2 (x: CARDINAL): LONGINT;
PROCEDURE Exp10 (x: INTEGER): REAL;
END General.
EOF
    cat > "$d/General.mod" <<'EOF'
IMPLEMENTATION MODULE General;
PROCEDURE Min (a, b: INTEGER): INTEGER;
BEGIN IF a <= b THEN RETURN a ELSE RETURN b END; END Min;
PROCEDURE Max (a, b: INTEGER): INTEGER;
BEGIN IF a >= b THEN RETURN a ELSE RETURN b END; END Max;
PROCEDURE Log2 (x: LONGINT): CARDINAL;
VAR y: CARDINAL;
BEGIN
  y := 0;
  WHILE x >= 2 DO x := x DIV 2; INC (y); END;
  RETURN y;
END Log2;
PROCEDURE Exp2 (x: CARDINAL): LONGINT;
VAR y: LONGINT;
BEGIN
  y := 1;
  WHILE x > 0 DO y := y * 2; DEC (x); END;
  RETURN y;
END Exp2;
PROCEDURE Exp10 (x: INTEGER): REAL;
VAR r: REAL;
BEGIN
  r := 1.0;
  WHILE x > 0 DO r := r * 10.0; DEC (x); END;
  WHILE x < 0 DO r := r / 10.0; INC (x); END;
  RETURN r;
END Exp10;
END General.
EOF
    cat > "$d/DynArray.def" <<'EOF'
DEFINITION MODULE DynArray;
FROM SYSTEM IMPORT ADDRESS;
PROCEDURE MakeArray (VAR ArrayPtr: ADDRESS; VAR ElmtCount: LONGINT; ElmtSize: LONGINT);
PROCEDURE ExtendArray (VAR ArrayPtr: ADDRESS; VAR ElmtCount: LONGINT; ElmtSize: LONGINT);
PROCEDURE ReleaseArray (VAR ArrayPtr: ADDRESS; VAR ElmtCount: LONGINT; ElmtSize: LONGINT);
END DynArray.
EOF
    cat > "$d/DynArray.mod" <<'EOF'
IMPLEMENTATION MODULE DynArray;
FROM SYSTEM IMPORT ADDRESS;
FROM rMemory IMPORT Alloc, Free;
PROCEDURE MakeArray (VAR ArrayPtr: ADDRESS; VAR ElmtCount: LONGINT; ElmtSize: LONGINT);
BEGIN
  ArrayPtr := Alloc (ElmtCount * ElmtSize);
END MakeArray;
PROCEDURE ExtendArray (VAR ArrayPtr: ADDRESS; VAR ElmtCount: LONGINT; ElmtSize: LONGINT);
BEGIN
  ArrayPtr := Alloc (ElmtCount * 2 * ElmtSize);
  ElmtCount := ElmtCount * 2;
END ExtendArray;
PROCEDURE ReleaseArray (VAR ArrayPtr: ADDRESS; VAR ElmtCount: LONGINT; ElmtSize: LONGINT);
BEGIN
  Free (ElmtCount * ElmtSize, ArrayPtr);
  ArrayPtr := NIL;
  ElmtCount := 0;
END ReleaseArray;
END DynArray.
EOF

    cp "$UP/m2_cocktail/Sort.md"  "$d/Sort.def"
    cp "$UP/m2_cocktail/Sort.mi"  "$d/Sort.mod"
    sed 's/FROM IO/FROM CockIO/g' "$UP/m2_cocktail/Lists.md" > "$d/Lists.def"
    sed 's/FROM IO/FROM CockIO/g' "$UP/m2_cocktail/Lists.mi" > "$d/Lists.mod"

    # Adapt Cocktail Sets & Relation for strict single-pass PIM4 (m2-pir & gm2 -fpim4):
    # cap open-pointer array upper bounds, map Mocka SHORTCARD -> CARDINAL, avoid gm2 IO
    # module name collision, and order helper callbacks before callers.
    sed -e 's/1000000/1023/g' -e 's/FROM IO/FROM CockIO/g' "$UP/m2_cocktail/Sets.md" > "$d/Sets.def"
    python3 - "$UP/m2_cocktail/Sets.mi" "$d/Sets.mod" <<'PY'
import sys
s = open(sys.argv[1]).read()
s = s.replace("FROM IO", "FROM CockIO")
s = s.replace("INCL (s, i)", "INCL (s, VAL (CARDINAL, i))")
s = s.replace("LastBitset := ElmtCount - 1;", "LastBitset := VAL (CARDINAL, ElmtCount - 1);")
p1 = s.find("PROCEDURE WriteSet")
p2 = s.find("PROCEDURE WriteElmt")
p3 = s.find("BEGIN\n   AllBits")
if 0 < p1 < p2 < p3:
    s = s[:p1] + s[p2:p3] + s[p1:p2] + s[p3:]
open(sys.argv[2], "w").write(s)
PY
    sed -e 's/100000/255/g' -e 's/SHORTCARD/CARDINAL/g' -e 's/FROM IO/FROM CockIO/g' "$UP/m2_cocktail/Relation.md" > "$d/Relation.def"
    python3 - "$UP/m2_cocktail/Relation.mi" "$d/Relation.mod" <<'PY'
import sys
r = open(sys.argv[1]).read()
r = r.replace("FROM IO", "FROM CockIO")
r = r.replace("SHORTCARD", "CARDINAL")
r = r.replace("ARRAY [0 .. 1000000] OF CARDINAL", "ARRAY [0 .. 1023] OF CARDINAL")
r = r.replace("ARRAY [0 .. 100000] OF CARDINAL", "ARRAY [0 .. 1023] OF CARDINAL")
r = r.replace("ARRAY [0 .. 32767] OF CARDINAL", "ARRAY [0 .. 1023] OF CARDINAL")
q0 = r.rfind("\nPROCEDURE IsCyclic")
q1 = r.find("\nPROCEDURE gPredCount")
q2 = r.find("\nPROCEDURE GetCyclics")
if 0 < q0 < q1 < q2:
    r = r[:q0] + r[q1:q2] + r[q0:q1] + r[q2:]
w0 = r.find("\nPROCEDURE WriteRelation")
w1 = r.find("\nPROCEDURE WritePair")
w2 = r.find("END WritePair;") + len("END WritePair;")
if 0 < w0 < w1 < w2:
    r = r[:w0] + r[w1:w2] + "\n" + r[w0:w1] + r[w2:]
open(sys.argv[2], "w").write(r)
PY
}

# Stage Cocktail extra modules (General, DynArray, StringM, Idents) in $TMP/cocktail_extra
stage_cocktail_extra() {
    local d="$TMP/cocktail_extra"
    [ -d "$d" ] && return 0
    stage_cocktail
    mkdir -p "$d"
    cp "$TMP/cocktail/CockIO.def"  "$d/CockIO.def"
    cp "$TMP/cocktail/CockIO.mod"  "$d/CockIO.mod"
    cp "$TMP/cocktail/rMemory.def" "$d/rMemory.def"
    cp "$TMP/cocktail/rMemory.mod" "$d/rMemory.mod"

    cat > "$d/CockStrings.def" <<'EOF'
DEFINITION MODULE CockStrings;
FROM CockIO IMPORT tFile;
CONST cMaxStrLength = 255;
TYPE
  tStringIndex = [0 .. cMaxStrLength];
  tString = RECORD
    Chars  : ARRAY [1 .. cMaxStrLength] OF CHAR;
    Length : tStringIndex;
  END;
PROCEDURE WriteS (f: tFile; VAR s: tString);
END CockStrings.
EOF
    cat > "$d/CockStrings.mod" <<'EOF'
IMPLEMENTATION MODULE CockStrings;
FROM CockIO IMPORT tFile, WriteC;
PROCEDURE WriteS (f: tFile; VAR s: tString);
VAR i: tStringIndex;
BEGIN
  FOR i := 1 TO s.Length DO WriteC (f, s.Chars [i]); END;
END WriteS;
END CockStrings.
EOF
    cat > "$d/WStrings.def" <<'EOF'
DEFINITION MODULE WStrings;
FROM CockIO IMPORT tFile;
CONST cMaxStrLength = 63;
TYPE
  WCHAR = CARDINAL;
  tStringIndex = [0 .. cMaxStrLength];
  tString = RECORD
    Chars  : ARRAY [1 .. cMaxStrLength] OF WCHAR;
    Length : tStringIndex;
  END;
  tWString = tString;
PROCEDURE WriteS (f: tFile; VAR s: tWString);
END WStrings.
EOF
    cat > "$d/WStrings.mod" <<'EOF'
IMPLEMENTATION MODULE WStrings;
FROM CockIO IMPORT tFile;
PROCEDURE WriteS (f: tFile; VAR s: tWString);
BEGIN END WriteS;
END WStrings.
EOF

    # Adapt upstream Cocktail General, DynArray, StringM, Idents for strict
    # single-pass PIM4 (m2-pir & gm2 -fpim4): map Mocka LONGCARD -> LONGINT,
    # drop OS argv/BITSET extensions, rename Strings/IO to CockStrings/CockIO,
    # order helpers before callers, and keep pointer-array bounds portable.
    sed 's/LONGCARD/LONGINT/g' "$UP/m2_cocktail_extra/General.md" > "$d/General.def"
    python3 - "$UP/m2_cocktail_extra/General.mi" "$d/General.mod" <<'PY'
import sys
s = open(sys.argv[1]).read()
s = s.replace("LONGCARD", "LONGINT")
s = s.replace("FROM Argument\tIMPORT ArgTable, GetArgs;\n", "")
s = s.replace("FROM rSystem\tIMPORT PutArgs;\n", "")
s = s.replace("VAR\n   argc\t\t: SHORTCARD;\n   argv\t\t: ArgTable;\n", "")
s = s.replace("   AlignMask := {0 .. TSIZE (LONGINT) * 8 - 1} - BITSET (MaxAlign - 1);\n", "   AlignMask := {};\n")
s = s.replace("   GetArgs (argc, argv);\n   PutArgs (argc, argv);\n", "")
open(sys.argv[2], "w").write(s)
PY

    cp "$UP/m2_cocktail_extra/DynArray.md" "$d/DynArray.def"
    python3 - "$UP/m2_cocktail_extra/DynArray.mi" "$d/DynArray.mod" <<'PY'
import sys
s = open(sys.argv[1]).read()
s = s.replace("FROM IO\t\tIMPORT", "FROM CockIO\tIMPORT")
s = s.replace("FROM General\tIMPORT Log2, Exp2, MaxAlign, AlignMask, Max;",
              "FROM General\tIMPORT Log2, Exp2, MaxAlign, Max;")
s = s.replace("VAR\n   MinSizeSmallBlock",
              "TYPE tLongArrPtr = POINTER TO ARRAY [0 .. 4094] OF LONGINT;\n\nVAR\n   MinSizeSmallBlock")
# Move AlignedSize before MakeArray for single-pass PIM4
p_make = s.find("PROCEDURE MakeArray")
p_aln  = s.find("PROCEDURE AlignedSize")
p_beg  = s.find("\nBEGIN\n   MinSizeSmallBlock")
if 0 < p_make < p_aln < p_beg:
    aln = s[p_aln:p_beg]
    s = s[:p_make] + aln + "\n" + s[p_make:p_aln] + s[p_beg:]
# Portable shrink alignment and word-copy loop without Mocka BITSET/ADDRESS casts
s = s.replace(
    "      Source, Target\t: POINTER TO LONGINT;\n",
    "      Source, Target\t: tLongArrPtr;\n"
)
s = s.replace(
    "ByteCount := LONGINT (BITSET (NewElmtCount * ElmtSize + MaxAlign - 1) * AlignMask);",
    "ByteCount := ((NewElmtCount * ElmtSize + MaxAlign - 1) DIV MaxAlign) * MaxAlign;"
)
s = s.replace(
    "Free (OldElmtCount * ElmtSize - ByteCount, ArrayPtr + CARDINAL (ByteCount));",
    "(* shrink skipped for malloc/free *)"
)
s = s.replace(
    "\t    Source := ArrayPtr;\n"
    "\t    Target := NewPtr;\n"
    "\t    FOR i := 1 TO OldElmtCount * ElmtSize DIV TSIZE (LONGINT) DO\n"
    "\t       Target ^ := Source ^;\n"
    "\t       Source := ADDRESS (ADDRESS (Source) + TSIZE (LONGINT));\n"
    "\t       Target := ADDRESS (ADDRESS (Target) + TSIZE (LONGINT));\n"
    "\t    END;",
    "\t    Source := tLongArrPtr (ArrayPtr);\n"
    "\t    Target := tLongArrPtr (NewPtr);\n"
    "\t    FOR i := 0 TO OldElmtCount * ElmtSize DIV VAL (LONGINT, TSIZE (LONGINT)) - 1 DO\n"
    "\t       Target^[i] := Source^[i];\n"
    "\t    END;"
)
s = s.replace("MOD TSIZE (LONGINT)", "MOD VAL (LONGINT, TSIZE (LONGINT))")
s = s.replace("Max (TSIZE (ADDRESS), MaxAlign)", "Max (VAL (INTEGER, TSIZE (ADDRESS)), VAL (INTEGER, MaxAlign))")
open(sys.argv[2], "w").write(s)
PY

    sed -e 's/FROM IO/FROM CockIO/g' -e 's/FROM Strings/FROM CockStrings/g' \
        "$UP/m2_cocktail_extra/StringM.md" > "$d/StringM.def"
    python3 - "$UP/m2_cocktail_extra/StringM.mi" "$d/StringM.mod" <<'PY'
import sys
s = open(sys.argv[1]).read()
s = s.replace("FROM IO", "FROM CockIO")
s = s.replace("FROM Strings", "FROM CockStrings")
s = s.replace("10000000", "32766")
s = s.replace("InitialMemorySize\t= 1024 * 20;", "InitialMemorySize\t= 3072;")
s = s.replace("ADDRESS (MemoryPtr)", "VAL (ADDRESS, MemoryPtr)")
s = s.replace("NeededSpace := s.Length + 2;", "NeededSpace := VAL (LONGINT, s.Length) + 2;")
s = s.replace("NeededSpace := s.Length * TSIZE (WStrings.WCHAR) + 2;",
              "NeededSpace := VAL (LONGINT, s.Length) * VAL (LONGINT, TSIZE (WStrings.WCHAR)) + 2;")
s = s.replace("tStringRef (Length (r))", "VAL (tStringRef, Length (r))")
s = s.replace("sLength := Length (StringPtr) + 2;", "sLength := VAL (LONGINT, Length (StringPtr)) + 2;")
s = s.replace("WriteI (StdOutput, StringPtr, 5);", "WriteI (StdOutput, VAL (INTEGER, StringPtr), 5);")
# Reorder Length before GetString, and BeginStringMemory before InitStringMemory
p_get = s.find("PROCEDURE GetString")
p_len = s.find("PROCEDURE Length")
p_ise = s.find("PROCEDURE IsEqual")
if 0 < p_get < p_len < p_ise:
    s = s[:p_get] + s[p_len:p_ise] + s[p_get:p_len] + s[p_ise:]
p_ini = s.find("PROCEDURE InitStringMemory")
p_beg = s.find("PROCEDURE BeginStringMemory")
p_cls = s.find("PROCEDURE CloseStringMemory")
if 0 < p_ini < p_beg < p_cls:
    s = s[:p_ini] + s[p_beg:p_cls] + s[p_ini:p_beg] + s[p_cls:]
open(sys.argv[2], "w").write(s)
PY

    sed -e 's/FROM IO/FROM CockIO/g' -e 's/FROM Strings/FROM CockStrings/g' \
        -e 's/SHORTCARD/CARDINAL/g' "$UP/m2_cocktail_extra/Idents.md" > "$d/Idents.def"
    python3 - "$UP/m2_cocktail_extra/Idents.mi" "$d/Idents.mod" <<'PY'
import sys
s = open(sys.argv[1]).read()
s = s.replace("FROM IO", "FROM CockIO")
s = s.replace("FROM Strings", "FROM CockStrings")
s = s.replace("IMPORT Strings, WStrings, StringM;", "IMPORT CockStrings, WStrings, StringM;")
s = s.replace("      Strings.WriteS", "      CockStrings.WriteS")
s = s.replace("1000000", "1535")
s = s.replace("lIdentCount := IdentCount;", "lIdentCount := VAL (LONGINT, IdentCount);")
s = s.replace("RETURN StringM.Length (IdentTablePtr^[i].String);",
              "RETURN VAL (INTEGER, StringM.Length (IdentTablePtr^[i].String));")
s = s.replace(
    "PROCEDURE BeginIdents;\n   BEGIN\n      IdentTablePtr\t:= ADR (NoIdentArray);\n      IdentTableSize\t:= 0;\n      IdentCount\t:= 1;\n      HashTable [0]\t:= NoIdent;\n   END BeginIdents;",
    "PROCEDURE BeginIdents;\n   VAR i: HashIndex;\n   BEGIN\n      IdentTablePtr\t:= ADR (NoIdentArray);\n      IdentTableSize\t:= 0;\n      IdentCount\t:= 1;\n      HashTable [0]\t:= NoIdent;\n      FOR i := 1 TO HashTableSize DO HashTable [i] := cNoIdent; END;\n   END BeginIdents;"
)
# Reorder BeginIdents before InitIdents
p_ini = s.find("PROCEDURE InitIdents")
p_beg = s.find("PROCEDURE BeginIdents")
p_cls = s.find("PROCEDURE CloseIdents")
if 0 < p_ini < p_beg < p_cls:
    s = s[:p_ini] + s[p_beg:p_cls] + s[p_ini:p_beg] + s[p_cls:]
open(sys.argv[2], "w").write(s)
PY
}

# Stage ACK Modula-2 modules in $TMP/ack
stage_ack() {
    local d="$TMP/ack"
    [ -d "$d" ] && return 0
    mkdir -p "$d"
    cat > "$d/EM.def" <<'EOF'
DEFINITION MODULE EM;
TYPE TrapHandler = PROCEDURE (INTEGER);
PROCEDURE FIF (arg1, arg2: LONGREAL; VAR intres: LONGREAL): LONGREAL;
PROCEDURE FEF (arg: LONGREAL; VAR exp: INTEGER): LONGREAL;
PROCEDURE TRP (n: INTEGER);
END EM.
EOF
    cat > "$d/EM.mod" <<'EOF'
IMPLEMENTATION MODULE EM;
PROCEDURE FIF (arg1, arg2: LONGREAL; VAR intres: LONGREAL): LONGREAL;
VAR p, t: LONGREAL;
    neg: BOOLEAN;
    iv: LONGINT;
BEGIN
  p := arg1 * arg2;
  neg := p < 0.0;
  IF neg THEN t := -p ELSE t := p END;
  iv := VAL (LONGINT, TRUNC (t));
  intres := VAL (LONGREAL, iv);
  IF neg THEN intres := -intres END;
  RETURN p - intres;
END FIF;
PROCEDURE FEF (arg: LONGREAL; VAR exp: INTEGER): LONGREAL;
VAR neg: BOOLEAN;
    x: LONGREAL;
BEGIN
  exp := 0;
  IF arg = 0.0 THEN RETURN 0.0 END;
  neg := arg < 0.0;
  IF neg THEN x := -arg ELSE x := arg END;
  WHILE x >= 1.0 DO x := x * 0.5; INC (exp); END;
  WHILE x < 0.5 DO x := x * 2.0; DEC (exp); END;
  IF neg THEN x := -x END;
  RETURN x;
END FEF;
PROCEDURE TRP (n: INTEGER);
BEGIN HALT; END TRP;
END EM.
EOF
    cat > "$d/Traps.def" <<'EOF'
DEFINITION MODULE Traps;
PROCEDURE Message (str: ARRAY OF CHAR);
PROCEDURE Trap (n: INTEGER);
END Traps.
EOF
    cat > "$d/Traps.mod" <<'EOF'
IMPLEMENTATION MODULE Traps;
PROCEDURE Message (str: ARRAY OF CHAR); BEGIN END Message;
PROCEDURE Trap (n: INTEGER); BEGIN HALT; END Trap;
END Traps.
EOF
    cp "$UP/m2_ack/Strings.def"     "$d/Strings.def"
    cp "$UP/m2_ack/Strings.mod"     "$d/Strings.mod"
    cp "$UP/m2_ack/Conversions.def" "$d/Conversions.def"
    cp "$UP/m2_ack/Conversions.mod" "$d/Conversions.mod"
    # Normalize ACK D-exponent & SHORT/LONG/FLOATD/TRUNCD extensions to standard PIM4
    sed -E -e 's/([0-9])D([+-]?[0-9])/\1E\2/g' -e 's/([0-9])D([^A-Za-z0-9_]|$)/\1\2/g' \
        "$UP/m2_ack/Mathlib.def" > "$d/Mathlib.def"
    sed -E \
        -e 's/([0-9])D([+-]?[0-9])/\1E\2/g' -e 's/([0-9])D([^A-Za-z0-9_]|$)/\1\2/g' \
        -e 's/SHORT\(/VAL(REAL, /g' -e 's/LONG\(/VAL(LONGREAL, /g' \
        -e 's/FLOATD\(/VAL(LONGREAL, /g' -e 's/TRUNCD\(/TRUNC(/g' \
        "$UP/m2_ack/Mathlib.mod" > "$d/Mathlib.mod"
}

# run_m2_bench <name> <lib_dir> <main_mod> <lib_mod_names...>
run_m2_bench() {
    local bname="$1"
    local ldir="$2"
    local main_mod="$3"
    shift 3
    local mods=("$@")
    local ref_chk=""

    # 1. m2-pir + pirc
    local sbm_dir="$TMP/sbm_${bname}"
    local obj_dir="$TMP/obj_${bname}"
    mkdir -p "$sbm_dir" "$obj_dir"
    local pobjs=()
    local pbuild_ok=1
    for m in "${mods[@]}"; do
        if ! "$M2_PIR" -I "$STD_SBM" -I "$sbm_dir" --out-dir "$sbm_dir" "$ldir/${m}.def" 2>"$TMP/err.txt" || \
           ! "$M2_PIR" -I "$STD_SBM" -I "$sbm_dir" -o "$obj_dir/${m}.pir" "$ldir/${m}.mod" 2>>"$TMP/err.txt" || \
           ! "$PIRC" --target="$TARGET" "$OPT" -c "$obj_dir/${m}.pir" -o "$obj_dir/${m}.o" 2>>"$TMP/err.txt"; then
            pbuild_ok=0
            break
        fi
        pobjs+=("$obj_dir/${m}.o")
    done
    local pbin="$TMP/${bname}_pirc"
    if [ "$pbuild_ok" = "1" ] && \
       "$M2_PIR" -I "$STD_SBM" -I "$sbm_dir" -o "$obj_dir/main.pir" "$main_mod" 2>"$TMP/err.txt" && \
       "$PIRC" --target="$TARGET" "$OPT" -c "$obj_dir/main.pir" -o "$obj_dir/main.o" 2>>"$TMP/err.txt" && \
       cc "${pobjs[@]}" "$obj_dir/main.o" "$STD_LIB" -lm -lpthread -o "$pbin" 2>>"$TMP/err.txt"; then
        local sz
        sz="$(get_text_size "$pbin")"
        read -r med min chk <<< "$(time_binary "$pbin")"
        ref_chk="$chk"
        printf "  %-22s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [OK]\n" \
            "$bname" "pirc" "$med" "$min" "$sz" "$chk"
        printf "%s\tpirc\t%s\t%s\t%s\t%s\tOK\n" "$bname" "$med" "$min" "$sz" "$chk" >> "$OUT_TSV"
    else
        echo "  [$bname/pirc] BUILD FAIL:"
        head -n 8 "$TMP/err.txt" | sed 's/^/    /'
        printf "%s\tpirc\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
    fi

    # 2. gm2 (GNU Modula-2 -fpim4)
    if [ -n "$GM2" ]; then
        local gbin="$TMP/${bname}_gm2"
        local gobjs=()
        local gbuild_ok=1
        for m in "${mods[@]}"; do
            if ! "$GM2" -fpim4 "$OPT" -I"$ldir" -c "$ldir/${m}.mod" -o "$obj_dir/${m}_gm2.o" 2>"$TMP/gerr.txt"; then
                gbuild_ok=0
                break
            fi
            gobjs+=("$obj_dir/${m}_gm2.o")
        done
        if [ "$gbuild_ok" = "1" ] && \
           "$GM2" -fpim4 "$OPT" -I"$ldir" "$main_mod" "${gobjs[@]}" -o "$gbin" 2>"$TMP/gerr.txt"; then
            local sz st
            sz="$(get_text_size "$gbin")"
            read -r med min chk <<< "$(time_binary "$gbin")"
            st="OK"
            if [ -n "$ref_chk" ] && [ "$chk" != "$ref_chk" ]; then st="CHK_MISMATCH"; fi
            printf "  %-22s %-6s %8s ms  (min %7s ms)  .text=%7s B  CHK=%s  [%s]\n" \
                "$bname" "gm2" "$med" "$min" "$sz" "$chk" "$st"
            printf "%s\tgm2\t%s\t%s\t%s\t%s\t%s\n" "$bname" "$med" "$min" "$sz" "$chk" "$st" >> "$OUT_TSV"
        else
            echo "  [$bname/gm2] BUILD FAIL:"
            head -n 8 "$TMP/gerr.txt" | sed 's/^/    /'
            printf "%s\tgm2\t0\t0\t0\t\tBUILD_FAIL\n" "$bname" >> "$OUT_TSV"
        fi
    fi
}

# 1. Cocktail Sets
if want_bench m2_cocktail_sets; then
    stage_cocktail
    run_m2_bench m2_cocktail_sets "$TMP/cocktail" "$SCRIPT_DIR/bench_cocktail_sets.mod" \
        CockIO rMemory General DynArray Sets
fi

# 2. Cocktail Relation + Sets
if want_bench m2_cocktail_rel; then
    stage_cocktail
    run_m2_bench m2_cocktail_rel "$TMP/cocktail" "$SCRIPT_DIR/bench_cocktail_rel.mod" \
        CockIO rMemory General DynArray Sets Relation
fi

# 3. Cocktail Sort
if want_bench m2_cocktail_sort; then
    stage_cocktail
    run_m2_bench m2_cocktail_sort "$TMP/cocktail" "$SCRIPT_DIR/bench_cocktail_sort.mod" \
        Sort
fi

# 4. Cocktail Lists
if want_bench m2_cocktail_lists; then
    stage_cocktail
    run_m2_bench m2_cocktail_lists "$TMP/cocktail" "$SCRIPT_DIR/bench_cocktail_lists.mod" \
        CockIO rMemory Lists
fi

# 5. ACK Mathlib
if want_bench m2_ack_mathlib; then
    stage_ack
    run_m2_bench m2_ack_mathlib "$TMP/ack" "$SCRIPT_DIR/bench_ack_mathlib.mod" \
        EM Traps Mathlib
fi

# 6. ACK Strings + Conversions
if want_bench m2_ack_strings_conv; then
    stage_ack
    run_m2_bench m2_ack_strings_conv "$TMP/ack" "$SCRIPT_DIR/bench_ack_strings_conv.mod" \
        Strings Conversions
fi

# 7. Cocktail Idents + StringM + DynArray + General
if want_bench m2_cocktail_idents; then
    stage_cocktail_extra
    run_m2_bench m2_cocktail_idents "$TMP/cocktail_extra" "$SCRIPT_DIR/bench_cocktail_idents.mod" \
        CockIO rMemory CockStrings WStrings General DynArray StringM Idents
fi

BASE_M2="${GM2:+gm2}"
[ -z "$BASE_M2" ] && BASE_M2="pirc"
"$STATS_REPORT" mainframe "$OUT_TSV" "$BASE_M2"
echo ""
echo "Results written to: $OUT_TSV"
