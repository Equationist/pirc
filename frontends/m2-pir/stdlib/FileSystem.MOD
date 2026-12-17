IMPLEMENTATION MODULE FileSystem;

  FROM SYSTEM IMPORT WORD, ADDRESS, VAL;
  IMPORT M2RT;

  PROCEDURE Lookup(VAR f: File; filename: ARRAY OF CHAR; new: BOOLEAN);
  BEGIN
    IF new THEN
      f.fd := M2RT.FileOpenWrite(filename);
    ELSE
      f.fd := M2RT.FileOpenRead(filename);
    END;
    f.eof := FALSE;
    IF f.fd > 0 THEN
      f.res := done;
    ELSE
      f.fd := 0;
      f.res := notdone;
    END;
  END Lookup;

  PROCEDURE Close(VAR f: File);
    VAR r: INTEGER;
  BEGIN
    IF f.fd > 0 THEN
      r := M2RT.FileClose(f.fd);
      f.fd := 0;
      IF r = 0 THEN f.res := done ELSE f.res := notdone END;
    ELSE
      f.res := notdone;
    END;
  END Close;

  PROCEDURE Delete(VAR f: File);
    VAR r: INTEGER;
  BEGIN
    IF f.fd > 0 THEN
      r := M2RT.FileDelete(f.fd);
      f.fd := 0;
      IF r = 0 THEN f.res := done ELSE f.res := notdone END;
    ELSE
      f.res := notdone;
    END;
  END Delete;

  PROCEDURE ReadChar(VAR f: File; VAR ch: CHAR);
    VAR b: INTEGER;
  BEGIN
    b := M2RT.FileReadByte(f.fd);
    IF b < 0 THEN
      ch := 0C;
      f.eof := TRUE;
      f.res := notdone;
    ELSE
      ch := CHR(b);
      f.eof := FALSE;
      f.res := done;
    END;
  END ReadChar;

  PROCEDURE WriteChar(VAR f: File; ch: CHAR);
    VAR r: INTEGER;
  BEGIN
    r := M2RT.FileWriteByte(f.fd, ORD(ch));
    IF r = 0 THEN f.res := done ELSE f.res := notdone END;
  END WriteChar;

  PROCEDURE ReadWord(VAR f: File; VAR w: WORD);
    VAR hi, lo: INTEGER;
        val: LONGINT;
  BEGIN
    hi := M2RT.FileReadByte(f.fd);
    lo := M2RT.FileReadByte(f.fd);
    IF (hi < 0) OR (lo < 0) THEN
      w := VAL(WORD, 0);
      f.eof := TRUE;
      f.res := notdone;
    ELSE
      val := LONG(hi) * 256D + LONG(lo);
      IF val >= 32768D THEN val := val - 65536D END;
      w := VAL(WORD, SHORT(val));
      f.eof := FALSE;
      f.res := done;
    END;
  END ReadWord;

  PROCEDURE WriteWord(VAR f: File; w: WORD);
    VAR i: INTEGER;
        val: LONGINT;
        hi, lo, r1, r2: INTEGER;
  BEGIN
    i := VAL(INTEGER, w);
    val := LONG(i);
    IF val < 0D THEN val := val + 65536D END;
    hi := SHORT(val DIV 256D);
    lo := SHORT(val MOD 256D);
    r1 := M2RT.FileWriteByte(f.fd, hi);
    r2 := M2RT.FileWriteByte(f.fd, lo);
    IF (r1 = 0) & (r2 = 0) THEN f.res := done ELSE f.res := notdone END;
  END WriteWord;

  PROCEDURE WriteBytes(VAR f: File; buf: ADDRESS; len: LONGINT);
    VAR r: INTEGER;
  BEGIN
    r := M2RT.FileWriteBuf(f.fd, buf, len);
    IF r = 0 THEN f.res := done ELSE f.res := notdone END;
  END WriteBytes;

  PROCEDURE GetPos(VAR f: File; VAR pos: LONGINT);
  BEGIN
    pos := M2RT.FileGetPos(f.fd);
    IF pos >= 0D THEN f.res := done ELSE f.res := notdone END;
  END GetPos;

  PROCEDURE SetPos(VAR f: File; pos: LONGINT);
    VAR r: INTEGER;
  BEGIN
    r := M2RT.FileSetPos(f.fd, pos);
    IF r = 0 THEN
      f.eof := FALSE;
      f.res := done;
    ELSE
      f.res := notdone;
    END;
  END SetPos;

END FileSystem.
