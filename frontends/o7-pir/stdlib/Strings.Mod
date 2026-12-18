MODULE Strings;
(* Copyright (c) 2026 Ummon Karpe *)
(* SPDX-License-Identifier: MIT *)
(* Oakwood Guidelines standard Strings module *)

  PROCEDURE Length*(s: ARRAY OF CHAR): INTEGER;
    VAR i, n: INTEGER;
  BEGIN i := 0; n := LEN(s);
    WHILE (i < n) & (s[i] # 0X) DO INC(i) END ;
    RETURN i
  END Length;

  PROCEDURE Append*(extra: ARRAY OF CHAR; VAR dest: ARRAY OF CHAR);
    VAR i, j, dlen, elen: INTEGER;
  BEGIN dlen := Length(dest); elen := Length(extra);
    i := dlen; j := 0;
    WHILE (j < elen) & (i < LEN(dest) - 1) DO
      dest[i] := extra[j]; INC(i); INC(j)
    END ;
    IF i < LEN(dest) THEN dest[i] := 0X END
  END Append;

  PROCEDURE Extract*(source: ARRAY OF CHAR; pos, n: INTEGER; VAR dest: ARRAY OF CHAR);
    VAR i, slen, lim: INTEGER;
  BEGIN slen := Length(source);
    IF pos < 0 THEN pos := 0 END ;
    IF pos > slen THEN pos := slen END ;
    lim := LEN(dest) - 1;
    IF n > lim THEN n := lim END ;
    i := 0;
    WHILE (i < n) & (pos + i < slen) DO
      dest[i] := source[pos + i]; INC(i)
    END ;
    IF i < LEN(dest) THEN dest[i] := 0X END
  END Extract;

  PROCEDURE Pos*(pattern, s: ARRAY OF CHAR; pos: INTEGER): INTEGER;
    VAR i, j, plen, slen, res: INTEGER;
  BEGIN plen := Length(pattern); slen := Length(s);
    IF pos < 0 THEN pos := 0 END ;
    res := -1;
    IF plen = 0 THEN
      IF pos <= slen THEN res := pos END
    ELSE i := pos;
      WHILE (res < 0) & (i <= slen - plen) DO
        j := 0;
        WHILE (j < plen) & (s[i + j] = pattern[j]) DO INC(j) END ;
        IF j = plen THEN res := i ELSE INC(i) END
      END
    END ;
    RETURN res
  END Pos;

  PROCEDURE Cap*(VAR s: ARRAY OF CHAR);
    VAR i, n: INTEGER;
  BEGIN i := 0; n := LEN(s);
    WHILE (i < n) & (s[i] # 0X) DO
      IF (s[i] >= "a") & (s[i] <= "z") THEN
        s[i] := CHR(ORD(s[i]) - 32)
      END ;
      INC(i)
    END
  END Cap;

END Strings.
