IMPLEMENTATION MODULE InOut;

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

  PROCEDURE WriteInt(x: INTEGER; n: CARDINAL);
  BEGIN
    M2RT.WriteInt(LONG(x), n);
  END WriteInt;

  PROCEDURE WriteLongInt(x: LONGINT; n: CARDINAL);
  BEGIN
    M2RT.WriteInt(x, n);
  END WriteLongInt;

  PROCEDURE WriteCard(x, n: CARDINAL);
  BEGIN
    M2RT.WriteCard(LONG(x), n);
  END WriteCard;

  PROCEDURE WriteHex(x, n: CARDINAL);
  BEGIN
    M2RT.WriteHex(LONG(x), n);
  END WriteHex;

  PROCEDURE WriteOct(x, n: CARDINAL);
    VAR buf: ARRAY [0..15] OF CHAR;
        i, k: INTEGER;
  BEGIN
    i := 0;
    REPEAT
      buf[i] := CHR(ORD("0") + (x MOD 8));
      x := x DIV 8;
      INC(i);
    UNTIL x = 0;
    k := n - i;
    WHILE k > 0 DO
      M2RT.WriteChar(" ");
      DEC(k);
    END;
    WHILE i > 0 DO
      DEC(i);
      M2RT.WriteChar(buf[i]);
    END;
  END WriteOct;

  PROCEDURE Read(VAR ch: CHAR);
  BEGIN
    Done := M2RT.ReadChar(ch) # 0;
  END Read;

  PROCEDURE ReadInt(VAR x: INTEGER);
    VAR v: LONGINT;
  BEGIN
    Done := M2RT.ReadInt(v) # 0;
    IF Done THEN x := SHORT(v) END;
  END ReadInt;

  PROCEDURE ReadCard(VAR x: CARDINAL);
    VAR v: LONGINT;
  BEGIN
    Done := M2RT.ReadInt(v) # 0;
    IF Done THEN x := SHORT(v) END;
  END ReadCard;

  PROCEDURE ReadString(VAR s: ARRAY OF CHAR);
    VAR ch: CHAR;
        i, hi: INTEGER;
  BEGIN
    hi := HIGH(s);
    i := 0;
    REPEAT
      Done := M2RT.ReadChar(ch) # 0;
    UNTIL (NOT Done) OR (ch > " ");
    WHILE Done & (ch > " ") DO
      IF i <= hi THEN
        s[i] := ch;
        INC(i);
      END;
      Done := M2RT.ReadChar(ch) # 0;
    END;
    termCH := ch;
    IF i <= hi THEN s[i] := 0C END;
  END ReadString;

BEGIN
  Done := TRUE;
  termCH := 0C;
END InOut.
