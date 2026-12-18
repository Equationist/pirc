MODULE Test03;
  IMPORT Out, Strings;

  TYPE
    Grid = ARRAY 3, 4 OF INTEGER;

  VAR
    a: ARRAY 5 OF INTEGER;
    g: Grid;
    s1, s2: ARRAY 32 OF CHAR;
    hx: ARRAY 8 OF CHAR;
    i, j, total: INTEGER;

  PROCEDURE SumOpen(arr: ARRAY OF INTEGER): INTEGER;
    VAR k, acc: INTEGER;
  BEGIN acc := 0;
    FOR k := 0 TO LEN(arr) - 1 DO acc := acc + arr[k] END ;
    RETURN acc
  END SumOpen;

  PROCEDURE DoubleOpen(VAR arr: ARRAY OF INTEGER);
    VAR k: INTEGER;
  BEGIN
    FOR k := 0 TO LEN(arr) - 1 DO arr[k] := arr[k] * 2 END
  END DoubleOpen;

BEGIN
  FOR i := 0 TO 4 DO a[i] := i + 1 END ;
  Out.String("open_sum="); Out.Int(SumOpen(a), 0);
  DoubleOpen(a);
  Out.String(" doubled="); Out.Int(SumOpen(a), 0); Out.Ln;

  total := 0;
  FOR i := 0 TO 2 DO
    FOR j := 0 TO 3 DO
      g[i, j] := (i + 1) * 10 + j;
      total := total + g[i, j]
    END
  END ;
  Out.String("grid="); Out.Int(total, 0); Out.Ln;

  s1 := "Oberon";
  Strings.Append("-07", s1);
  s2 := "Oberon-07";
  Out.String("str="); Out.String(s1);
  Out.String(" len="); Out.Int(Strings.Length(s1), 0);
  IF (s1 = s2) & ("Alpha" < "Beta") & ("Zeta" > "Beta") THEN
    Out.String(" cmp=ok")
  ELSE
    Out.String(" cmp=bad")
  END ;
  Out.Ln;

  hx := $4F4B00$;
  Out.String("hex="); Out.String(hx); Out.Ln
END Test03.
