IMPLEMENTATION MODULE InOut;

  FROM SYSTEM IMPORT WORD, VAL;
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
    M2RT.WriteCard(LONG(VAL(WORD, x)), n);
  END WriteCard;

  PROCEDURE WriteHex(x, n: CARDINAL);
  BEGIN
    M2RT.WriteHex(LONG(VAL(WORD, x)), n);
  END WriteHex;

  PROCEDURE WriteOct(x, n: CARDINAL);
    VAR buf: ARRAY [0..15] OF CHAR;
        v, k: LONGINT;
        i: INTEGER;
  BEGIN
    v := LONG(VAL(WORD, x));
    i := 0;
    REPEAT
      buf[i] := CHR(ORD("0") + SHORT(v MOD 8D));
      v := v DIV 8D;
      INC(i);
    UNTIL v = 0D;
    k := LONG(VAL(WORD, n)) - LONG(i);
    WHILE k > 0D DO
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
    IF Done THEN
      IF (v >= -32768D) & (v <= 32767D) THEN
        x := SHORT(v);
      ELSE
        Done := FALSE;
      END;
    END;
  END ReadInt;

  PROCEDURE ReadCard(VAR x: CARDINAL);
    VAR v: LONGINT;
  BEGIN
    Done := M2RT.ReadInt(v) # 0;
    IF Done THEN
      IF (v >= 0D) & (v <= 32767D) THEN
        x := SHORT(v);
      ELSE
        Done := FALSE;
      END;
    END;
  END ReadCard;

  PROCEDURE ReadString(VAR s: ARRAY OF CHAR);
    VAR ch: CHAR;
        i, hi: LONGINT;
        ok: BOOLEAN;
  BEGIN
    hi := LONG(HIGH(s));
    i := 0D;
    REPEAT
      ok := M2RT.ReadChar(ch) # 0;
    UNTIL (NOT ok) OR (ch > " ");
    IF NOT ok THEN
      Done := FALSE;
      termCH := 0C;
      IF i <= hi THEN s[i] := 0C END;
      RETURN;
    END;
    Done := TRUE;
    WHILE ok & (ch > " ") DO
      IF i <= hi THEN
        s[i] := ch;
        INC(i);
      END;
      ok := M2RT.ReadChar(ch) # 0;
    END;
    IF ok THEN termCH := ch ELSE termCH := 0C END;
    IF i <= hi THEN s[i] := 0C END;
  END ReadString;

BEGIN
  Done := TRUE;
  termCH := 0C;
END InOut.
