(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: GMD Karlsruhe Cocktail Lists (Apache-2.0)
 *   Real generic pointer linked-list library (MakeList, Append, Insert,
 *   Head, Tail, Last, IsEmpty, Length) over dynamically allocated payloads.
 *)
MODULE BenchCocktailLists;

FROM SYSTEM IMPORT ADDRESS, ADR;
FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM Lists IMPORT tList, MakeList, Append, Insert, Head, Tail, Last, IsEmpty, Length;

CONST
  POOL_N = 1024;

TYPE
  NodePtr = POINTER TO INTEGER;

VAR
  pool: ARRAY [0 .. POOL_N - 1] OF INTEGER;
  l1, l2: tList;
  round, i: INTEGER;
  p: NodePtr;
  seed, chk: LONGINT;

BEGIN
  FOR i := 0 TO POOL_N - 1 DO
    pool[i] := VAL (INTEGER, (VAL (LONGINT, i) * 37 + 13) MOD 9973);
  END;

  seed := 4242;
  chk := 0;

  FOR round := 1 TO 120 DO
    MakeList (l1);
    MakeList (l2);
    FOR i := 0 TO POOL_N - 1 DO
      seed := (seed * 25173 + 13849) MOD 65536;
      IF (i MOD 2) = 0 THEN
        Append (l1, ADR (pool[VAL (INTEGER, seed MOD POOL_N)]));
      ELSE
        Insert (l2, ADR (pool[VAL (INTEGER, seed MOD POOL_N)]));
      END;
    END;

    chk := (chk + VAL (LONGINT, Length (l1)) * 5 + VAL (LONGINT, Length (l2)) * 3) MOD 10000007;
    p := Last (l1);
    chk := (chk + VAL (LONGINT, p^)) MOD 10000007;

    WHILE NOT IsEmpty (l1) DO
      p := Head (l1);
      chk := (chk + VAL (LONGINT, p^)) MOD 10000007;
      Tail (l1);
    END;
    WHILE NOT IsEmpty (l2) DO
      p := Head (l2);
      chk := (chk + VAL (LONGINT, p^) * 3) MOD 10000007;
      Tail (l2);
    END;
  END;

  WriteString ("BENCH=m2_cocktail_lists CHK=");
  WriteInt (VAL (INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchCocktailLists.
