MODULE Test01;
  FROM InOut IMPORT WriteString, WriteInt, WriteLongInt, WriteLn;

  VAR a, b, c: INTEGER;
      x, y: LONGINT;
BEGIN
  a := -7; b := 3;
  WriteString("div="); WriteInt(a DIV b, 0);
  WriteString(" mod="); WriteInt(a MOD b, 0); WriteLn;

  a := 7; b := 3;
  WriteString("pos_div="); WriteInt(a DIV b, 0);
  WriteString(" pos_mod="); WriteInt(a MOD b, 0); WriteLn;

  a := -6; b := 3;
  WriteString("exact_div="); WriteInt(a DIV b, 0);
  WriteString(" exact_mod="); WriteInt(a MOD b, 0); WriteLn;

  x := -100000D; y := 7D;
  WriteString("ldiv="); WriteLongInt(x DIV y, 0);
  WriteString(" lmod="); WriteLongInt(x MOD y, 0); WriteLn;

  c := -42;
  WriteString("abs="); WriteInt(ABS(c), 0);
  IF ODD(7) & (NOT ODD(8)) THEN WriteString(" odd=ok") END;
  INC(c, 50); DEC(c, 3);
  WriteString(" incdec="); WriteInt(c, 0); WriteLn;

  WriteString("minmax="); WriteInt(MIN(INTEGER), 0);
  WriteString(","); WriteInt(MAX(INTEGER), 0); WriteLn;
END Test01.
