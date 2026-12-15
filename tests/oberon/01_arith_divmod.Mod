MODULE Test01;
  IMPORT Out;

  VAR
    a, b, q, r: INTEGER;
    by: BYTE;
    ok: BOOLEAN;
BEGIN
  (* Euclidean DIV and MOD *)
  a := -7; b := 3;
  q := a DIV b; r := a MOD b;
  Out.String("div="); Out.Int(q, 0); Out.String(" mod="); Out.Int(r, 0); Out.Ln;

  a := 7; b := 3;
  Out.String("pos_div="); Out.Int(a DIV b, 0);
  Out.String(" pos_mod="); Out.Int(a MOD b, 0); Out.Ln;

  a := -6; b := 3;
  Out.String("exact_div="); Out.Int(a DIV b, 0);
  Out.String(" exact_mod="); Out.Int(a MOD b, 0); Out.Ln;

  (* ABS, ODD, INC, DEC, BYTE *)
  a := -42;
  Out.String("abs="); Out.Int(ABS(a), 0);
  ok := ODD(7) & (~ODD(8));
  IF ok THEN Out.String(" odd=ok") ELSE Out.String(" odd=bad") END ;
  a := 10; INC(a, 5); DEC(a, 10);
  Out.String(" incdec="); Out.Int(a, 0); Out.Ln;

  by := 200; INC(by, 5);
  Out.String("byte="); Out.Int(by, 0);
  Out.String(" chr="); Out.Char(CHR(65));
  Out.String(" ord="); Out.Int(ORD("Z"), 0); Out.Ln;

  (* LSL, ASR, ROR *)
  a := 3;
  Out.String("lsl="); Out.Int(LSL(a, 4), 0);
  a := -16;
  Out.String(" asr="); Out.Int(ASR(a, 2), 0);
  a := 1;
  Out.String(" ror="); Out.Int(ROR(16, 2), 0); Out.Ln
END Test01.
