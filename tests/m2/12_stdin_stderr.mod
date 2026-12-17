MODULE Test12;
  IMPORT InOut, Terminal;

  VAR
    c: CARDINAL;
    x: INTEGER;
    s1, s2: ARRAY [0..15] OF CHAR;
    okCard, okInt, okStr: BOOLEAN;

  PROCEDURE StrEq(a, b: ARRAY OF CHAR): BOOLEAN;
    VAR k: INTEGER;
  BEGIN
    k := 0;
    WHILE (k <= HIGH(a)) & (k <= HIGH(b)) & (a[k] = b[k]) & (a[k] # 0C) DO
      INC(k);
    END;
    IF (k <= HIGH(a)) & (a[k] # 0C) THEN RETURN FALSE END;
    IF (k <= HIGH(b)) & (b[k] # 0C) THEN RETURN FALSE END;
    RETURN TRUE
  END StrEq;

BEGIN
  (* ReadCard: "-1", "40000", "65537" -> Done=FALSE; "12345" -> Done=TRUE, c=12345 *)
  okCard := TRUE;
  c := 77;
  InOut.ReadCard(c);
  IF InOut.Done THEN okCard := FALSE END;
  InOut.ReadCard(c);
  IF InOut.Done THEN okCard := FALSE END;
  InOut.ReadCard(c);
  IF InOut.Done THEN okCard := FALSE END;
  InOut.ReadCard(c);
  IF (NOT InOut.Done) OR (c # 12345) THEN okCard := FALSE END;

  (* ReadInt: "40000", "4294967296", "99999999999999999999999999" -> Done=FALSE; "-32768" -> Done=TRUE *)
  okInt := TRUE;
  x := 99;
  InOut.ReadInt(x);
  IF InOut.Done THEN okInt := FALSE END;
  InOut.ReadInt(x);
  IF InOut.Done THEN okInt := FALSE END;
  InOut.ReadInt(x);
  IF InOut.Done THEN okInt := FALSE END;
  InOut.ReadInt(x);
  IF (NOT InOut.Done) OR (x # MIN(INTEGER)) THEN okInt := FALSE END;

  (* ReadString on "foo bar" (no trailing newline): reads BOTH with Done=TRUE *)
  okStr := TRUE;
  InOut.ReadString(s1);
  IF (NOT InOut.Done) OR (NOT StrEq(s1, "foo")) THEN okStr := FALSE END;
  InOut.ReadString(s2);
  IF (NOT InOut.Done) OR (NOT StrEq(s2, "bar")) THEN okStr := FALSE END;

  IF okCard THEN InOut.WriteString("readcard=ok") ELSE InOut.WriteString("readcard=FAIL") END;
  InOut.WriteLn;
  IF okInt THEN InOut.WriteString("readint=ok") ELSE InOut.WriteString("readint=FAIL") END;
  InOut.WriteLn;
  IF okStr THEN InOut.WriteString("readstr=ok") ELSE InOut.WriteString("readstr=FAIL") END;
  InOut.WriteLn;

  (* Terminal.WriteErrInt(MIN(LONGINT)) *)
  Terminal.WriteErrInt(-2147483647D - 1D);
END Test12.
