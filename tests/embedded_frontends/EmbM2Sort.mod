(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded Modula-2 (PIM4) MCU Benchmark: GMD Karlsruhe Cocktail Sort (Apache-2.0)
 *   Zero-heap, zero-I/O bare-metal generic Quicksort with procedure-variable
 *   callbacks (IsLess / Swap) across structured records.
 *)
IMPLEMENTATION MODULE EmbM2Sort;

FROM Sort IMPORT Sort;

CONST
  N = 192;

TYPE
  Rec = RECORD
    key: INTEGER;
    val: INTEGER;
  END;

VAR
  base, arr: ARRAY [1 .. N] OF Rec;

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

PROCEDURE EmbRun (): LONGINT;
VAR
  i, round: INTEGER;
  seed, s1, s2: LONGINT;
BEGIN
  seed := 31415D;
  FOR i := 1 TO N DO
    seed := (seed * 25173D + 13849D) MOD 30000D;
    base[i].key := INTEGER(seed);
    base[i].val := INTEGER((LONG(i) * 17D) MOD 9973D);
  END;

  s1 := 1D;
  s2 := 0D;
  FOR round := 1 TO 12 DO
    FOR i := 1 TO N DO
      arr[i].key := INTEGER((LONG(base[i].key) + LONG(round) * 37D) MOD 30000D);
      arr[i].val := base[i].val;
    END;
    Sort (1, N, IsLess, Swap);
    s1 := (s1 + LONG(arr[1].key) + LONG(arr[N DIV 2].val) * 3D + LONG(arr[N].key) * 7D) MOD 65521D;
    s2 := (s2 + s1) MOD 32749D;
  END;
  RETURN s2 * 65536D + s1;
END EmbRun;

END EmbM2Sort.
