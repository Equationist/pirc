(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: GMD Karlsruhe Cocktail Relation + Sets (Apache-2.0)
 *   Real compiler directed-graph binary relation engine: Warshall transitive
 *   closure, topological cycle detection (IsCyclic/GetCyclics), Union & Difference.
 *)
MODULE BenchCocktailRel;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM Sets IMPORT tSet, MakeSet, ReleaseSet, Card;
FROM Relation IMPORT tRelation, MakeRelation, ReleaseRelation,
                     Include, IsRelated, Closure, IsCyclic, GetCyclics,
                     HasReflexive, AssignEmpty, Assign, Union, Difference;

CONST
  N = 96;

VAR
  r1, r2, r3: tRelation;
  cyc: tSet;
  round, i, u, v: INTEGER;
  seed, chk: LONGINT;

BEGIN
  MakeRelation (r1, N, N);
  MakeRelation (r2, N, N);
  MakeRelation (r3, N, N);
  MakeSet (cyc, N);

  seed := 24681;
  chk := 0;

  FOR round := 1 TO 65 DO
    AssignEmpty (r1);
    AssignEmpty (r2);
    FOR i := 1 TO 140 DO
      seed := (seed * 25173 + 13849) MOD 65536;
      u := VAL (INTEGER, seed MOD (N + 1));
      seed := (seed * 25173 + 13849) MOD 65536;
      v := VAL (INTEGER, seed MOD (N + 1));
      IF (round MOD 3 = 0) AND (u < v) THEN
        Include (r1, u, v);
      ELSE
        Include (r1, u, v);
      END;
      Include (r2, v, (u + 5) MOD (N + 1));
    END;

    Assign (r3, r1);
    Closure (r3);

    IF IsCyclic (r1) THEN
      chk := (chk + 17) MOD 10000007;
    END;
    IF HasReflexive (r3) THEN
      chk := (chk + 31) MOD 10000007;
    END;

    GetCyclics (r1, cyc);
    chk := (chk + VAL (LONGINT, Card (cyc)) * 11) MOD 10000007;

    Union (r1, r2);
    Difference (r3, r1);
    FOR i := 0 TO N DO
      IF IsRelated (i, (i * 7 + round) MOD (N + 1), r3) THEN
        chk := (chk + VAL (LONGINT, i) * 3 + 1) MOD 10000007;
      END;
    END;
  END;

  ReleaseSet (cyc);
  ReleaseRelation (r1);
  ReleaseRelation (r2);
  ReleaseRelation (r3);

  WriteString ("BENCH=m2_cocktail_rel CHK=");
  WriteInt (VAL (INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchCocktailRel.
