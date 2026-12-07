MODULE Test03;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;

  TYPE
    Kind = (kInt, kPair);
    Rec = RECORD
            tag: Kind;
            CASE :Kind OF
              kInt:  v: INTEGER
            | kPair: a, b: INTEGER
            END;
          END;
    Grid = ARRAY [-2..2], [1..3] OF INTEGER;

  VAR
    g: Grid;
    r: Rec;
    arr: ARRAY [0..4] OF INTEGER;
    msg: ARRAY [0..15] OF CHAR;
    i, j, s: INTEGER;

  PROCEDURE SumOpen(a: ARRAY OF INTEGER): INTEGER;
    VAR k, total: INTEGER;
  BEGIN
    total := 0;
    FOR k := 0 TO HIGH(a) DO
      total := total + a[k];
      a[k] := 999; (* value open array: must NOT mutate caller! *)
    END;
    RETURN total;
  END SumOpen;

  PROCEDURE DoubleVar(VAR a: ARRAY OF INTEGER);
    VAR k: INTEGER;
  BEGIN
    FOR k := 0 TO HIGH(a) DO
      a[k] := a[k] * 2;
    END;
  END DoubleVar;

  PROCEDURE StrLen(s: ARRAY OF CHAR): INTEGER;
    VAR k: INTEGER;
  BEGIN
    k := 0;
    WHILE (k <= HIGH(s)) & (s[k] # 0C) DO INC(k) END;
    RETURN k;
  END StrLen;

BEGIN
  FOR i := 0 TO 4 DO arr[i] := i + 1 END;
  WriteString("val_open="); WriteInt(SumOpen(arr), 0);
  WriteString(" after="); WriteInt(arr[0], 0); WriteLn;

  DoubleVar(arr);
  WriteString("var_open="); WriteInt(SumOpen(arr), 0); WriteLn;

  s := 0;
  FOR i := -2 TO 2 DO
    FOR j := 1 TO 3 DO
      g[i, j] := (i + 3) * 10 + j;
      s := s + g[i, j];
    END;
  END;
  WriteString("grid="); WriteInt(s, 0); WriteLn;

  WITH r DO
    tag := kPair;
    a := 17;
    b := 25;
    WriteString("with="); WriteInt(a + b, 0); WriteLn;
  END;

  msg := "Modula-2";
  WriteString("str="); WriteString(msg);
  WriteString(" len="); WriteInt(StrLen(msg), 0); WriteLn;
END Test03.
