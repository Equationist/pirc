MODULE Test05;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;

  TYPE
    BinFn = PROCEDURE(INTEGER, INTEGER): INTEGER;

  PROCEDURE IsEven(n: INTEGER): BOOLEAN; FORWARD;

  PROCEDURE IsOdd(n: INTEGER): BOOLEAN;
  BEGIN
    IF n = 0 THEN RETURN FALSE END;
    RETURN IsEven(n - 1);
  END IsOdd;

  PROCEDURE IsEven(n: INTEGER): BOOLEAN;
  BEGIN
    IF n = 0 THEN RETURN TRUE END;
    RETURN IsOdd(n - 1);
  END IsEven;

  PROCEDURE Outer(base: INTEGER): INTEGER;
    VAR acc: INTEGER;

    PROCEDURE Mid(step: INTEGER);
      VAR mult: INTEGER;

      PROCEDURE Deep(k: INTEGER);
      BEGIN
        acc := acc + base + step * mult + k;
      END Deep;

    BEGIN
      mult := 3;
      Deep(2);
      Deep(5);
    END Mid;

  BEGIN
    acc := 0;
    Mid(4);
    Mid(10);
    RETURN acc;
  END Outer;

  PROCEDURE Add(a, b: INTEGER): INTEGER;
  BEGIN RETURN a + b
  END Add;

  PROCEDURE Mul(a, b: INTEGER): INTEGER;
  BEGIN RETURN a * b
  END Mul;

  PROCEDURE Apply(f: BinFn; x, y: INTEGER): INTEGER;
  BEGIN RETURN f(x, y)
  END Apply;

  VAR fn: BinFn;
BEGIN
  WriteString("nested="); WriteInt(Outer(100), 0); WriteLn;
  IF IsEven(10) & IsOdd(11) & (NOT IsEven(7)) THEN
    WriteString("fwd=ok"); WriteLn;
  END;
  fn := Add;
  WriteString("add="); WriteInt(Apply(fn, 13, 29), 0);
  fn := Mul;
  WriteString(" mul="); WriteInt(Apply(fn, 6, 7), 0); WriteLn;
END Test05.
