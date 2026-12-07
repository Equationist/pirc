MODULE Test04;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;

  TYPE
    Color = (red, green, blue, yellow, cyan, magenta);
    ColorSet = SET OF Color;

  VAR
    a, b, c: BITSET;
    cs: ColorSet;
    i, cnt: INTEGER;
BEGIN
  a := {0, 2, 4..6};
  b := {2, 5, 10};
  c := a + b;
  cnt := 0;
  FOR i := 0 TO 15 DO IF i IN c THEN INC(cnt) END END;
  WriteString("union="); WriteInt(cnt, 0);

  c := a * b;
  cnt := 0;
  FOR i := 0 TO 15 DO IF i IN c THEN cnt := cnt + i END END;
  WriteString(" inter="); WriteInt(cnt, 0);

  c := a - b;
  cnt := 0;
  FOR i := 0 TO 15 DO IF i IN c THEN cnt := cnt + i END END;
  WriteString(" diff="); WriteInt(cnt, 0);

  c := a / b;
  cnt := 0;
  FOR i := 0 TO 15 DO IF i IN c THEN INC(cnt) END END;
  WriteString(" symdiff="); WriteInt(cnt, 0); WriteLn;

  INCL(b, 0); EXCL(b, 5);
  IF ({0, 2} <= b) & (b >= {0, 10}) & (NOT (5 IN b)) THEN
    WriteString("incl_excl_sub=ok"); WriteLn;
  END;

  cs := ColorSet{red, blue..cyan};
  IF (red IN cs) & (NOT (green IN cs)) & (yellow IN cs) & (cyan IN cs) THEN
    WriteString("enum_set=ok"); WriteLn;
  END;
END Test04.
