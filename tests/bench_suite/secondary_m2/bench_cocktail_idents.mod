(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: GMD Karlsruhe Cocktail Idents + StringM +
 *   DynArray + General (Apache-2.0).
 *   Real compiler identifier table interning, string arena allocation,
 *   hash-bucket lookup with collision chaining, and dynamic array resizing
 *   across multiple table/arena growth generations.
 *)
MODULE BenchCocktailIdents;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM CockStrings IMPORT tString;
FROM StringM IMPORT tStringRef, InitStringMemory, CloseStringMemory,
                    Length, IsEqual;
FROM Idents IMPORT tIdent, NoIdent, MakeIdent, GetString, GetStringRef,
                   GetLength, MaxIdent, InitIdents, CloseIdents;

CONST
  ROUNDS = 60;
  UNIQUE_IDS = 1250;
  LOOKUP_OPS = 2500;

VAR
  round, k, len, j: INTEGER;
  seed, chk: LONGINT;
  s, back: tString;
  id, id2, maxId: tIdent;
  ref: tStringRef;
  ids: ARRAY [0 .. UNIQUE_IDS - 1] OF tIdent;

PROCEDURE MakeToken (idx: INTEGER; VAR st: tString);
VAR
  x: LONGINT;
  n, p: INTEGER;
  c: CHAR;
BEGIN
  n := 5 + (idx MOD 10);
  st.Length := VAL (CARDINAL, n);
  x := VAL (LONGINT, idx) * 37 + 11;
  FOR p := 1 TO n DO
    IF p = 1 THEN
      c := CHR (ORD ('a') + VAL (CARDINAL, x MOD 26));
    ELSIF (p MOD 4) = 0 THEN
      c := '_';
    ELSIF (p MOD 3) = 0 THEN
      c := CHR (ORD ('0') + VAL (CARDINAL, x MOD 10));
    ELSE
      c := CHR (ORD ('a') + VAL (CARDINAL, x MOD 26));
    END;
    st.Chars [p] := c;
    x := (x * 131 + VAL (LONGINT, p) * 17 + 7) MOD 32749;
  END;
END MakeToken;

BEGIN
  seed := 4219;
  chk := 0;

  FOR round := 1 TO ROUNDS DO
    InitStringMemory;
    InitIdents;

    (* 1. Intern UNIQUE_IDS distinct identifiers: triggers DynArray
       ExtendArray on both Idents table (>1024) and StringM arena (>20KB). *)
    FOR k := 0 TO UNIQUE_IDS - 1 DO
      MakeToken (k + round * 13, s);
      id := MakeIdent (s);
      ids [k] := id;
      chk := (chk + VAL (LONGINT, id) * 3 + VAL (LONGINT, GetLength (id))) MOD 10000007;
    END;

    maxId := MaxIdent ();
    chk := (chk + VAL (LONGINT, maxId) * 17) MOD 10000007;

    (* 2. Repeated lookup & interning hits + StringM verification *)
    FOR k := 1 TO LOOKUP_OPS DO
      seed := (seed * 25173 + 13849) MOD 65536;
      j := VAL (INTEGER, seed MOD UNIQUE_IDS);
      MakeToken (j + round * 13, s);
      id2 := MakeIdent (s);
      IF id2 # ids [j] THEN
        chk := -1;
      END;
      IF (k MOD 4) = 0 THEN
        GetString (id2, back);
        ref := GetStringRef (id2);
        IF IsEqual (ref, back) THEN
          len := VAL (INTEGER, Length (ref));
          chk := (chk + VAL (LONGINT, len) * 5 + VAL (LONGINT, ORD (back.Chars [1]))) MOD 10000007;
        END;
      END;
    END;

    IF NoIdent = 1 THEN
      chk := (chk + 1) MOD 10000007;
    END;

    CloseIdents;
    CloseStringMemory;
  END;

  WriteString ("BENCH=m2_cocktail_idents CHK=");
  WriteInt (VAL (INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchCocktailIdents.
