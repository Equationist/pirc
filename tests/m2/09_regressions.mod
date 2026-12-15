(*$R=*)
(*$V=*)
MODULE Test09;
  FROM SYSTEM IMPORT ADDRESS, BYTE, WORD, VAL;
  FROM InOut IMPORT WriteString, WriteInt, WriteLongInt, WriteLn;
  IMPORT M2RT;

  VAR
    s: BITSET;
    bit: INTEGER;
    a, a2: ADDRESS;
    b: BYTE;
    ch: CHAR;
    i: INTEGER;
    k: CARDINAL;
    w: WORD;
    l, lim, c: LONGINT;
    r: REAL;
    d: LONGREAL;
    arr: ARRAY [0..3] OF INTEGER;
    rc0, rc7: INTEGER;

  PROCEDURE Idx(n: INTEGER): INTEGER;
  BEGIN
    RETURN arr[n]
  END Idx;

BEGIN
  (* M2-1: EXCL(s, 15) and INCL(s, 15) constant & variable *)
  s := {0, 7, 14, 15};
  EXCL(s, 15);
  IF (NOT (15 IN s)) & (0 IN s) & (7 IN s) & (14 IN s) THEN
    INCL(s, 15);
    bit := 15;
    EXCL(s, bit);
    EXCL(s, 0);
    IF (NOT (15 IN s)) & (NOT (0 IN s)) & (7 IN s) & (14 IN s) THEN
      WriteString("m2_1_excl15=ok"); WriteLn;
    END;
  END;

  (* M2-2: EmitCast ptr -> i8/i16/i32/float & differing-width float <-> int *)
  a := VAL(ADDRESS, 4660D); (* 0x1234 *)
  b := VAL(BYTE, a);
  ch := VAL(CHAR, a);
  i := VAL(INTEGER, a);
  k := VAL(CARDINAL, a);
  w := VAL(WORD, a);
  l := VAL(LONGINT, a);
  WriteString("ptr_casts=");
  WriteInt(ORD(VAL(CHAR, b)), 0); WriteString(",");
  WriteInt(ORD(ch), 0); WriteString(",");
  WriteInt(i, 0); WriteString(",");
  WriteInt(k, 0); WriteString(",");
  WriteInt(VAL(INTEGER, w), 0); WriteString(",");
  WriteLongInt(l, 0); WriteLn;

  (* ptr <-> float round-trip via valid bitcast *)
  r := VAL(REAL, a);
  a2 := VAL(ADDRESS, r);
  l := VAL(LONGINT, a2);
  d := VAL(LONGREAL, a);
  a2 := VAL(ADDRESS, d);
  WriteString("ptr_fp="); WriteLongInt(l, 0); WriteString(",");
  WriteLongInt(VAL(LONGINT, a2), 0); WriteLn;

  (* Differing-width float -> int *)
  r := 42.75;
  i := VAL(INTEGER, r);
  r := -17.5;
  WriteString("f32_to_int="); WriteInt(i, 0); WriteString(",");
  WriteInt(VAL(INTEGER, r), 0); WriteString(",");
  r := 123.9;
  k := VAL(CARDINAL, r);
  WriteInt(k, 0); WriteString(",");
  r := 65.2;
  b := VAL(BYTE, r);
  WriteInt(ORD(VAL(CHAR, b)), 0); WriteLn;

  d := -98765.5D0;
  l := VAL(LONGINT, d);
  d := 321.9D0;
  i := VAL(INTEGER, d);
  d := 200.1D0;
  b := VAL(BYTE, d);
  WriteString("f64_to_int="); WriteLongInt(l, 0); WriteString(",");
  WriteInt(i, 0); WriteString(",");
  WriteInt(ORD(VAL(CHAR, b)), 0); WriteLn;

  (* Differing-width int -> float & equal-width bitwise f32 <-> i32 *)
  i := -42;
  r := VAL(REAL, i);
  b := VAL(BYTE, 200);
  WriteString("int_to_fp="); WriteInt(TRUNC(r), 0); WriteString(",");
  r := VAL(REAL, b);
  WriteInt(TRUNC(r), 0); WriteString(",");
  i := -1234;
  d := VAL(LONGREAL, i);
  WriteLongInt(TRUNCD(d), 0); WriteString(",");
  l := 100000D;
  d := VAL(LONGREAL, l);
  WriteLongInt(TRUNCD(d), 0); WriteString(",");
  r := 1.5;
  l := VAL(LONGINT, r);
  r := VAL(REAL, l);
  WriteInt(TRUNC(r * 10.0), 0); WriteLn;

  (* M2-3: FOR loops at MIN/MAX extrema with positive and negative steps *)
  c := 0D;
  FOR l := MIN(LONGINT) TO MIN(LONGINT) BY 1 DO INC(c) END;
  FOR l := MIN(LONGINT) TO MIN(LONGINT) BY 2 DO INC(c) END;
  FOR l := MIN(LONGINT) TO MIN(LONGINT) + 1D BY 2 DO INC(c) END;
  FOR l := MIN(LONGINT) TO MIN(LONGINT) + 2D BY 2 DO INC(c) END;
  WriteString("for_lmin="); WriteLongInt(c, 0);

  c := 0D;
  FOR l := MAX(LONGINT) TO MAX(LONGINT) BY 1 DO INC(c) END;
  FOR l := MAX(LONGINT) TO MAX(LONGINT) BY -1 DO INC(c) END;
  FOR l := MAX(LONGINT) TO MAX(LONGINT) - 1D BY -2 DO INC(c) END;
  FOR l := MAX(LONGINT) TO MAX(LONGINT) - 2D BY -2 DO INC(c) END;
  FOR l := MAX(LONGINT) - 1D TO MAX(LONGINT) BY 2 DO INC(c) END;
  FOR l := MIN(LONGINT) + 1D TO MIN(LONGINT) BY -2 DO INC(c) END;
  WriteString(" for_lmax="); WriteLongInt(c, 0);

  c := 0D;
  FOR l := MIN(LONGINT) TO MAX(LONGINT) BY 2147483647D DO INC(c) END;
  FOR l := MAX(LONGINT) TO MIN(LONGINT) BY -2147483647D DO INC(c) END;
  WriteString(" for_lspan="); WriteLongInt(c, 0);

  (* Dynamic limit at MIN(LONGINT) and MAX(LONGINT) *)
  c := 0D;
  lim := MIN(LONGINT);
  FOR l := MIN(LONGINT) TO lim BY 1 DO INC(c) END;
  lim := MAX(LONGINT);
  FOR l := MAX(LONGINT) TO lim BY -1 DO INC(c) END;
  WriteString(" for_ldyn="); WriteLongInt(c, 0);

  (* INTEGER, CARDINAL, CHAR extrema *)
  c := 0D;
  FOR i := MIN(INTEGER) TO MIN(INTEGER) BY -1 DO INC(c) END;
  FOR i := MIN(INTEGER) TO MIN(INTEGER) + 1 BY 2 DO INC(c) END;
  FOR i := MAX(INTEGER) TO MAX(INTEGER) BY 1 DO INC(c) END;
  FOR i := MAX(INTEGER) TO MAX(INTEGER) - 1 BY -2 DO INC(c) END;
  FOR k := 0 TO 0 BY -1 DO INC(c) END;
  FOR k := 32767 TO 32767 BY 1 DO INC(c) END;
  FOR ch := 0C TO 0C BY -1 DO INC(c) END;
  FOR ch := 377C TO 377C BY 1 DO INC(c) END;
  WriteString(" for_small="); WriteLongInt(c, 0); WriteLn;

  (* M2-6: unmatched (*$R=*) at top must not break range checks *)
  (*$R-*)
  (*$R=*)
  (*$R=*)
  arr[2] := 77;
  WriteString("rng_pop="); WriteInt(Idx(2), 0); WriteLn;

  (* M2-7b: RunCmd POSIX WIFEXITED/WEXITSTATUS *)
  rc0 := M2RT.RunCmd("exit 0");
  rc7 := M2RT.RunCmd("exit 7");
  WriteString("runcmd="); WriteInt(rc0, 0); WriteString(","); WriteInt(rc7, 0); WriteLn;
END Test09.
