MODULE Texts;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Portable Project Oberon Texts module for CLI compiler *)
  IMPORT Files, ORRT;

  CONST
    BufSize = 4096;

  TYPE
    Text* = POINTER TO TextDesc;
    TextDesc* = RECORD
      len*: INTEGER;
      f: Files.File
    END ;
    Buffer* = POINTER TO BufDesc;
    BufDesc* = RECORD
      len: INTEGER;
      data: ARRAY BufSize OF CHAR
    END ;
    Reader* = RECORD
      eot*: BOOLEAN;
      r: Files.Rider
    END ;
    Writer* = RECORD
      buf*: Buffer
    END ;

  PROCEDURE Open*(T: Text; name: ARRAY OF CHAR);
    VAR fd: INTEGER; f: Files.File;
  BEGIN T.len := 0; T.f := NIL;
    fd := ORRT.FileOpenRead(name);
    IF fd >= 0 THEN
      (* Re-open through Files so Rider works uniformly *)
      fd := ORRT.FileClose(fd);
      f := Files.Old(name);
      IF f # NIL THEN T.f := f; T.len := Files.Length(f) END
    END
  END Open;

  PROCEDURE Close*(T: Text);
  BEGIN
    IF (T # NIL) & (T.f # NIL) THEN
      Files.Close(T.f); T.f := NIL
    END
  END Close;

  PROCEDURE OpenReader*(VAR R: Reader; T: Text; pos: INTEGER);
  BEGIN
    IF (T # NIL) & (T.f # NIL) THEN
      Files.Set(R.r, T.f, pos); R.eot := FALSE
    ELSE R.eot := TRUE
    END
  END OpenReader;

  PROCEDURE Read*(VAR R: Reader; VAR ch: CHAR);
  BEGIN
    IF R.eot THEN ch := 0X
    ELSE Files.Read(R.r, ch);
      IF R.r.eof THEN R.eot := TRUE; ch := 0X END
    END
  END Read;

  PROCEDURE Pos*(VAR R: Reader): INTEGER;
  BEGIN RETURN Files.Pos(R.r)
  END Pos;

  PROCEDURE OpenBuf*(B: Buffer);
  BEGIN B.len := 0
  END OpenBuf;

  PROCEDURE OpenWriter*(VAR W: Writer);
  BEGIN NEW(W.buf); W.buf.len := 0
  END OpenWriter;

  PROCEDURE Write*(VAR W: Writer; ch: CHAR);
  BEGIN
    IF W.buf.len < BufSize - 1 THEN
      W.buf.data[W.buf.len] := ch; INC(W.buf.len)
    END
  END Write;

  PROCEDURE WriteLn*(VAR W: Writer);
  BEGIN Write(W, 0AX)
  END WriteLn;

  PROCEDURE WriteString*(VAR W: Writer; s: ARRAY OF CHAR);
    VAR i: INTEGER;
  BEGIN i := 0;
    WHILE (i < LEN(s)) & (s[i] # 0X) DO Write(W, s[i]); INC(i) END
  END WriteString;

  PROCEDURE WriteInt*(VAR W: Writer; x, n: INTEGER);
    VAR i: INTEGER; x0: INTEGER;
      a: ARRAY 12 OF CHAR;
  BEGIN
    IF x = -2147483647 - 1 THEN
      WriteString(W, "-2147483648")
    ELSE
      IF x < 0 THEN DEC(n); x0 := -x ELSE x0 := x END ;
      i := 0;
      REPEAT a[i] := CHR(x0 MOD 10 + 30H); x0 := x0 DIV 10; INC(i) UNTIL x0 = 0;
      WHILE n > i DO Write(W, " "); DEC(n) END ;
      IF x < 0 THEN Write(W, "-") END ;
      REPEAT DEC(i); Write(W, a[i]) UNTIL i = 0
    END
  END WriteInt;

  PROCEDURE WriteHex*(VAR W: Writer; x: INTEGER);
    VAR i, d: INTEGER;
  BEGIN Write(W, " ");
    i := 28;
    WHILE i >= 0 DO
      d := ASR(x, i) MOD 16;
      IF d < 10 THEN Write(W, CHR(d + 30H)) ELSE Write(W, CHR(d - 10 + 41H)) END ;
      DEC(i, 4)
    END
  END WriteHex;

  PROCEDURE Append*(T: Text; B: Buffer);
    VAR i: INTEGER;
  BEGIN
    IF B # NIL THEN
      i := 0;
      WHILE i < B.len DO ORRT.WriteErrChar(B.data[i]); INC(i) END ;
      B.len := 0
    END
  END Append;

END Texts.
