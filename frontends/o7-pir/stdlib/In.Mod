MODULE In;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Oakwood Guidelines standard In module *)
  IMPORT ORRT;

  VAR Done*: BOOLEAN;

  PROCEDURE Open*;
  BEGIN Done := TRUE
  END Open;

  PROCEDURE Char*(VAR ch: CHAR);
  BEGIN Done := ORRT.ReadChar(ch) # 0
  END Char;

  PROCEDURE Int*(VAR i: INTEGER);
  BEGIN Done := ORRT.ReadInt(i) # 0
  END Int;

  PROCEDURE Line*(VAR s: ARRAY OF CHAR);
    VAR i, lim, rc: INTEGER; ch: CHAR;
  BEGIN i := 0; lim := LEN(s) - 1;
    rc := ORRT.ReadChar(ch);
    Done := rc # 0;
    WHILE (rc # 0) & (ch # 0AX) DO
      IF (ch # 0DX) & (i < lim) THEN s[i] := ch; INC(i) END ;
      rc := ORRT.ReadChar(ch)
    END ;
    IF lim >= 0 THEN s[i] := 0X END
  END Line;

BEGIN Done := TRUE
END In.
