(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Secondary Modula-2 (PIM4) Benchmark 01: Compiler Frontend (Scanner + Parser + SymTab)
 *   MacMETH / Coco-R style recursive-descent compiler frontend compiling a synthetic
 *   expression/statement program repeatedly with hash-chained symbol lookup and constant folding.
 *)
MODULE BenchCompilerFront;

FROM InOut IMPORT WriteString, WriteInt, WriteLn;

CONST
  SRC_MAX = 4096;
  SYM_TAB = 256;
  TK_EOF  = 0;
  TK_ID   = 1;
  TK_NUM  = 2;
  TK_PLUS = 3;
  TK_MINUS = 4;
  TK_STAR = 5;
  TK_SLASH = 6;
  TK_LPAR = 7;
  TK_RPAR = 8;
  TK_EQ   = 9;
  TK_SEMI = 10;

TYPE
  ExprProc = PROCEDURE(): LONGINT;
  SymEntry = RECORD
    hash: LONGINT;
    val:  LONGINT;
    used: BOOLEAN;
  END;

VAR
  parseExprFn: ExprProc;
  src: ARRAY [0..SRC_MAX-1] OF CHAR;
  srcLen: INTEGER;
  pos: INTEGER;
  tokKind: INTEGER;
  tokNum: LONGINT;
  tokHash: LONGINT;
  syms: ARRAY [0..SYM_TAB-1] OF SymEntry;
  chk: LONGINT;
  rep: INTEGER;

PROCEDURE AppendStr(s: ARRAY OF CHAR);
VAR i: CARDINAL;
BEGIN
  i := 0;
  WHILE (i <= HIGH(s)) AND (s[i] # 0C) AND (srcLen < SRC_MAX - 1) DO
    src[srcLen] := s[i];
    INC(srcLen);
    INC(i);
  END;
END AppendStr;

PROCEDURE BuildProgram;
VAR i: INTEGER;
BEGIN
  srcLen := 0;
  AppendStr("a = 17; b = 29; c = 43; d = 5; ");
  FOR i := 1 TO 60 DO
    AppendStr("x = (a * 3 + b) - (c / d) + 7; ");
    AppendStr("y = (x + a * 2) * 3 - (b + 11); ");
    AppendStr("a = (y + c) / 2 - d; ");
  END;
  src[srcLen] := 0C;
END BuildProgram;

PROCEDURE ClearSyms;
VAR i: INTEGER;
BEGIN
  FOR i := 0 TO SYM_TAB - 1 DO
    syms[i].used := FALSE;
    syms[i].hash := 0;
    syms[i].val  := 0;
  END;
END ClearSyms;

PROCEDURE SymPut(h, v: LONGINT);
VAR idx: INTEGER;
BEGIN
  idx := VAL(INTEGER, h MOD SYM_TAB);
  IF idx < 0 THEN idx := idx + SYM_TAB END;
  LOOP
    IF (NOT syms[idx].used) OR (syms[idx].hash = h) THEN
      syms[idx].used := TRUE;
      syms[idx].hash := h;
      syms[idx].val  := v;
      RETURN;
    END;
    idx := (idx + 1) MOD SYM_TAB;
  END;
END SymPut;

PROCEDURE SymGet(h: LONGINT): LONGINT;
VAR idx: INTEGER;
BEGIN
  idx := VAL(INTEGER, h MOD SYM_TAB);
  IF idx < 0 THEN idx := idx + SYM_TAB END;
  LOOP
    IF NOT syms[idx].used THEN RETURN 0 END;
    IF syms[idx].hash = h THEN RETURN syms[idx].val END;
    idx := (idx + 1) MOD SYM_TAB;
  END;
END SymGet;

PROCEDURE NextTok;
VAR ch: CHAR;
BEGIN
  WHILE (pos < srcLen) AND ((src[pos] = ' ') OR (src[pos] = 12C)) DO
    INC(pos);
  END;
  IF pos >= srcLen THEN
    tokKind := TK_EOF;
    RETURN;
  END;
  ch := src[pos];
  IF ((ch >= 'a') AND (ch <= 'z')) OR ((ch >= 'A') AND (ch <= 'Z')) THEN
    tokHash := 5381;
    WHILE (pos < srcLen) AND (((src[pos] >= 'a') AND (src[pos] <= 'z')) OR
                              ((src[pos] >= '0') AND (src[pos] <= '9'))) DO
      tokHash := (tokHash * 33 + VAL(LONGINT, ORD(src[pos]))) MOD 1000003;
      INC(pos);
    END;
    tokKind := TK_ID;
  ELSIF (ch >= '0') AND (ch <= '9') THEN
    tokNum := 0;
    WHILE (pos < srcLen) AND (src[pos] >= '0') AND (src[pos] <= '9') DO
      tokNum := tokNum * 10 + VAL(LONGINT, ORD(src[pos]) - ORD('0'));
      INC(pos);
    END;
    tokKind := TK_NUM;
  ELSE
    INC(pos);
    IF    ch = '+' THEN tokKind := TK_PLUS;
    ELSIF ch = '-' THEN tokKind := TK_MINUS;
    ELSIF ch = '*' THEN tokKind := TK_STAR;
    ELSIF ch = '/' THEN tokKind := TK_SLASH;
    ELSIF ch = '(' THEN tokKind := TK_LPAR;
    ELSIF ch = ')' THEN tokKind := TK_RPAR;
    ELSIF ch = '=' THEN tokKind := TK_EQ;
    ELSIF ch = ';' THEN tokKind := TK_SEMI;
    ELSE tokKind := TK_EOF;
    END;
  END;
END NextTok;

PROCEDURE ParseFactor(): LONGINT;
VAR v: LONGINT;
BEGIN
  IF tokKind = TK_NUM THEN
    v := tokNum;
    NextTok;
    RETURN v;
  ELSIF tokKind = TK_ID THEN
    v := SymGet(tokHash);
    NextTok;
    RETURN v;
  ELSIF tokKind = TK_LPAR THEN
    NextTok;
    v := parseExprFn();
    IF tokKind = TK_RPAR THEN NextTok END;
    RETURN v;
  ELSIF tokKind = TK_MINUS THEN
    NextTok;
    RETURN -ParseFactor();
  END;
  RETURN 0;
END ParseFactor;

PROCEDURE ParseTerm(): LONGINT;
VAR v, rhs: LONGINT;
    op: INTEGER;
BEGIN
  v := ParseFactor();
  WHILE (tokKind = TK_STAR) OR (tokKind = TK_SLASH) DO
    op := tokKind;
    NextTok;
    rhs := ParseFactor();
    IF op = TK_STAR THEN
      v := (v * rhs) MOD 10000007;
    ELSE
      IF rhs # 0 THEN v := v DIV rhs END;
    END;
  END;
  RETURN v;
END ParseTerm;

PROCEDURE ParseExpr(): LONGINT;
VAR v, rhs: LONGINT;
    op: INTEGER;
BEGIN
  v := ParseTerm();
  WHILE (tokKind = TK_PLUS) OR (tokKind = TK_MINUS) DO
    op := tokKind;
    NextTok;
    rhs := ParseTerm();
    IF op = TK_PLUS THEN v := (v + rhs) MOD 10000007
    ELSE v := (v - rhs) MOD 10000007
    END;
  END;
  RETURN v;
END ParseExpr;

PROCEDURE EvalProgram(): LONGINT;
VAR lhsH, v, acc: LONGINT;
BEGIN
  ClearSyms;
  pos := 0;
  acc := 0;
  NextTok;
  WHILE tokKind = TK_ID DO
    lhsH := tokHash;
    NextTok;
    IF tokKind = TK_EQ THEN
      NextTok;
      v := ParseExpr();
      SymPut(lhsH, v);
      acc := (acc * 3 + v) MOD 10000007;
    END;
    IF tokKind = TK_SEMI THEN NextTok END;
  END;
  RETURN acc;
END EvalProgram;

BEGIN
  parseExprFn := ParseExpr;
  BuildProgram;
  chk := 0;
  FOR rep := 1 TO 900 DO
    chk := (chk + EvalProgram()) MOD 10000007;
  END;
  WriteString("BENCH=m2_compiler CHK=");
  WriteInt(VAL(INTEGER, chk MOD 30000), 1);
  WriteLn;
END BenchCompilerFront.
