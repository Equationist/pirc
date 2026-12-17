IMPLEMENTATION MODULE Terminal;

  IMPORT M2RT;

  PROCEDURE Write(ch: CHAR);
  BEGIN
    M2RT.WriteChar(ch);
  END Write;

  PROCEDURE WriteLn;
  BEGIN
    M2RT.WriteLn;
  END WriteLn;

  PROCEDURE WriteString(s: ARRAY OF CHAR);
  BEGIN
    M2RT.WriteStr(s);
  END WriteString;

  PROCEDURE WriteErr(ch: CHAR);
  BEGIN
    M2RT.WriteErrChar(ch);
  END WriteErr;

  PROCEDURE WriteErrLn;
  BEGIN
    M2RT.WriteErrLn;
  END WriteErrLn;

  PROCEDURE WriteErrString(s: ARRAY OF CHAR);
  BEGIN
    M2RT.WriteErrStr(s);
  END WriteErrString;

  PROCEDURE WriteErrInt(v: LONGINT);
    VAR buf: ARRAY [0..15] OF CHAR;
        i: INTEGER;
        d: INTEGER;
  BEGIN
    IF v = 0D THEN
      M2RT.WriteErrChar("0");
      RETURN;
    END;
    IF v < 0D THEN
      M2RT.WriteErrChar("-");
      IF v = -2147483647D - 1D THEN
        M2RT.WriteErrStr("2147483648");
        RETURN;
      END;
      v := -v;
    END;
    i := 0;
    WHILE v > 0D DO
      d := SHORT(v MOD 10D);
      buf[i] := CHR(ORD("0") + d);
      v := v DIV 10D;
      INC(i);
    END;
    WHILE i > 0 DO
      DEC(i);
      M2RT.WriteErrChar(buf[i]);
    END;
  END WriteErrInt;

  PROCEDURE Read(VAR ch: CHAR);
    VAR r: INTEGER;
  BEGIN
    r := M2RT.ReadChar(ch);
  END Read;

  PROCEDURE BusyRead(VAR ch: CHAR);
    VAR r: INTEGER;
  BEGIN
    r := M2RT.BusyReadChar(ch);
    IF r = 0 THEN ch := 0C END;
  END BusyRead;

END Terminal.
