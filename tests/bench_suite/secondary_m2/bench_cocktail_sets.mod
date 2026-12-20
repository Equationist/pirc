(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 Benchmark: GMD Karlsruhe Cocktail Sets (Apache-2.0)
 *   Real compiler arbitrary-size bitset algebra (MakeSet, Union, Intersection,
 *   Difference, SymDiff, Complement, Extract, Card, IsSubset, ForallDo).
 *)
MODULE BenchCocktailSets;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;
FROM Sets IMPORT tSet, MakeSet, ReleaseSet, Include, Exclude,
                 Union, Intersection, Difference, SymDiff, Complement,
                 Card, Extract, IsSubset, IsEmpty, Assign, AssignEmpty,
                 ForallDo;

CONST
  MAX_ELMT = 1023;

VAR
  s1, s2, s3, s4: tSet;
  round, i: INTEGER;
  seed, chk, cbAcc: LONGINT;

PROCEDURE AccumElmt (e: CARDINAL);
BEGIN
  cbAcc := (cbAcc + VAL (LONGINT, e) * 3) MOD 10000007;
END AccumElmt;

BEGIN
  MakeSet (s1, MAX_ELMT);
  MakeSet (s2, MAX_ELMT);
  MakeSet (s3, MAX_ELMT);
  MakeSet (s4, MAX_ELMT);

  seed := 13579;
  chk := 0;

  FOR round := 1 TO 600 DO
    AssignEmpty (s1);
    AssignEmpty (s2);
    FOR i := 1 TO 120 DO
      seed := (seed * 25173 + 13849) MOD 65536;
      Include (s1, VAL (CARDINAL, seed MOD (MAX_ELMT + 1)));
      seed := (seed * 25173 + 13849) MOD 65536;
      Include (s2, VAL (CARDINAL, seed MOD (MAX_ELMT + 1)));
    END;

    Assign (s3, s1);
    Union (s3, s2);
    Assign (s4, s1);
    Intersection (s4, s2);
    Difference (s3, s4);
    SymDiff (s1, s2);

    IF IsSubset (s4, s3) THEN
      chk := chk + 1;
    END;
    chk := (chk + VAL (LONGINT, Card (s3)) * 7 + VAL (LONGINT, Card (s1)) * 3) MOD 10000007;

    cbAcc := 0;
    ForallDo (s4, AccumElmt);
    chk := (chk + cbAcc) MOD 10000007;

    Complement (s4);
    Intersection (s4, s3);
    WHILE NOT IsEmpty (s4) DO
      chk := (chk + VAL (LONGINT, Extract (s4))) MOD 10000007;
    END;
  END;

  ReleaseSet (s1);
  ReleaseSet (s2);
  ReleaseSet (s3);
  ReleaseSet (s4);

  WriteString ("BENCH=m2_cocktail_sets CHK=");
  WriteInt (VAL (INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchCocktailSets.
