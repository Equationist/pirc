MODULE Test02;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;

  VAR i, j, sum, hits: INTEGER;
      p: POINTER TO INTEGER;
      ok: BOOLEAN;
BEGIN
  (* FOR ascending and descending *)
  sum := 0;
  FOR i := 1 TO 10 DO sum := sum + i END;
  WriteString("for_up="); WriteInt(sum, 0); WriteLn;

  sum := 0;
  FOR i := 10 TO 1 BY -2 DO sum := sum + i END;
  WriteString("for_down="); WriteInt(sum, 0); WriteLn;

  (* FOR boundary near MAX(INTEGER) *)
  hits := 0;
  FOR i := 32765 TO 32767 DO INC(hits) END;
  WriteString("for_max="); WriteInt(hits, 0); WriteLn;

  (* CASE with ranges and ELSE *)
  sum := 0;
  FOR i := 0 TO 12 DO
    CASE i OF
      0: sum := sum + 1
    | 1..3: sum := sum + 10
    | 4, 6, 8: sum := sum + 100
    | 10..11: sum := sum + 1000
    ELSE
      sum := sum + 2
    END;
  END;
  WriteString("case="); WriteInt(sum, 0); WriteLn;

  (* Nested LOOP / EXIT *)
  sum := 0;
  i := 0;
  LOOP
    INC(i);
    IF i > 5 THEN EXIT END;
    j := 0;
    LOOP
      INC(j);
      IF j = 3 THEN EXIT END;
      sum := sum + i * 10 + j;
    END;
  END;
  WriteString("loop="); WriteInt(sum, 0); WriteLn;

  (* Short-circuit AND / OR must not dereference NIL *)
  p := NIL;
  ok := (p # NIL) & (p^ = 99);
  IF NOT ok THEN WriteString("sc_and=ok ") END;
  ok := (p = NIL) OR (p^ = 99);
  IF ok THEN WriteString("sc_or=ok") END;
  WriteLn;
END Test02.
