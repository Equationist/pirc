MODULE SepC;
  IMPORT SepB;

  TYPE
    T3* = SepB.T2;

  PROCEDURE Bump*(VAR r: T3);
  BEGIN INC(r.x)
  END Bump;
END SepC.
