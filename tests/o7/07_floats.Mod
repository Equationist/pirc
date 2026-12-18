MODULE Test07;
  IMPORT SYSTEM, Out, Math;

  VAR
    x, y, s: REAL;
    e, k: INTEGER;
BEGIN
  x := 9.0;
  s := Math.sqrt(x);
  Out.String("sqrt="); Out.Int(FLOOR(s * 100.0 + 0.5), 0);

  x := -3.2;
  Out.String(" floor="); Out.Int(FLOOR(x), 0);
  Out.String(" abs="); Out.Int(FLOOR(ABS(x) * 10.0 + 0.5), 0);
  Out.String(" flt="); Out.Int(FLOOR(FLT(7) * 2.5), 0); Out.Ln;

  (* PACK and UNPK *)
  x := 6.0;
  UNPK(x, e);
  Out.String("unpk="); Out.Int(FLOOR(x * 100.0 + 0.5), 0);
  Out.String(" exp="); Out.Int(e, 0);
  PACK(x, e);
  Out.String(" pack="); Out.Int(FLOOR(x * 100.0 + 0.5), 0); Out.Ln;

  (* Hex REAL literal & SYSTEM.VAL *)
  y := 3F800000R;
  k := SYSTEM.VAL(INTEGER, y);
  IF (y = 1.0) & (k = 3F800000H) & (1.5 < 2.5) & (2.5 # 1.5) THEN
    Out.String("real_bits=ok")
  ELSE
    Out.String("real_bits=bad")
  END ;
  Out.Ln
END Test07.
