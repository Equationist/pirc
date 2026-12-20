(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: GMD Karlsruhe Cocktail Sort (Apache-2.0)
 *   Real generic Quicksort exercising procedure-variable callbacks (IsLess/Swap)
 *   across multi-field record arrays.
 *)
MODULE BenchCocktailSort;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM Sort IMPORT Sort;

CONST
  N = 4096;

TYPE
  Rec = RECORD
    key: INTEGER;
    val: INTEGER;
  END;

VAR
  base, arr: ARRAY [1 .. N] OF Rec;
  i, round: INTEGER;
  seed, chk: LONGINT;

PROCEDURE IsLess (a, b: INTEGER): BOOLEAN;
BEGIN
  IF arr[a].key # arr[b].key THEN
    RETURN arr[a].key < arr[b].key;
  END;
  RETURN arr[a].val < arr[b].val;
END IsLess;

PROCEDURE Swap (a, b: INTEGER);
VAR t: Rec;
BEGIN
  t := arr[a];
  arr[a] := arr[b];
  arr[b] := t;
END Swap;

BEGIN
  seed := 31415;
  FOR i := 1 TO N DO
    seed := (seed * 25173 + 13849) MOD 30000;
    base[i].key := VAL (INTEGER, seed);
    base[i].val := VAL (INTEGER, (VAL (LONGINT, i) * 17) MOD 9973);
  END;

  chk := 0;
  FOR round := 1 TO 140 DO
    FOR i := 1 TO N DO
      arr[i].key := VAL (INTEGER, (VAL (LONGINT, base[i].key) + VAL (LONGINT, round) * 37) MOD 30000);
      arr[i].val := base[i].val;
    END;
    Sort (1, N, IsLess, Swap);
    chk := (chk + VAL (LONGINT, arr[1].key)
                + VAL (LONGINT, arr[N DIV 2].val) * 3
                + VAL (LONGINT, arr[N].key) * 7) MOD 10000007;
  END;

  WriteString ("BENCH=m2_cocktail_sort CHK=");
  WriteInt (VAL (INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchCocktailSort.
