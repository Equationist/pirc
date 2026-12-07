MODULE Test07;
  FROM InOut IMPORT WriteString, WriteInt, WriteLongInt, WriteLn;
  FROM SYSTEM IMPORT Sqrt, Entier, Round;

  VAR
    r, r2: REAL;
    d, d2: LONGREAL;
BEGIN
  r := FLOAT(9);
  r2 := Sqrt(r);
  WriteString("sqrt32="); WriteInt(TRUNC(r2 * FLOAT(100)), 0); WriteLn;

  d := FLOATD(2);
  d2 := Sqrt(d);
  WriteString("sqrt64="); WriteLongInt(TRUNCD(d2 * FLOATD(10000)), 0); WriteLn;

  d := FLOATD(-7) / FLOATD(2); (* -3.5 *)
  WriteString("entier="); WriteLongInt(Entier(d), 0);
  WriteString(" round="); WriteLongInt(Round(d), 0);
  WriteString(" abs="); WriteLongInt(TRUNCD(ABS(d) * FLOATD(10)), 0); WriteLn;

  r := SHORT(d);
  IF (r < FLOAT(-3)) & (r > FLOAT(-4)) THEN
    WriteString("short_cmp=ok"); WriteLn;
  END;
END Test07.
