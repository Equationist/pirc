IMPLEMENTATION MODULE RealInOut;

  IMPORT M2RT;

  PROCEDURE WriteReal(x: REAL; n: CARDINAL);
  BEGIN
    M2RT.WriteReal(LONG(x), n);
  END WriteReal;

  PROCEDURE WriteLongReal(x: LONGREAL; n: CARDINAL);
  BEGIN
    M2RT.WriteReal(x, n);
  END WriteLongReal;

END RealInOut.
