MODULE Test10;
  IMPORT Out;

  VAR x, y: INTEGER;

BEGIN
  x := 42;
  y := 0;
  CASE x OF
    1: y := 10
  | 2..5: y := 20
  END ;
  Out.Int(y, 0); Out.Ln
END Test10.
