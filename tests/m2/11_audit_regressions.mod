MODULE Test11;
  (* Intentionally IMPORT SYSTEM (not FROM SYSTEM IMPORT VAL) to test
     qualified SYSTEM.SIZE alongside pervasive VAL. *)
  IMPORT SYSTEM, FileSystem, FileUtil;
  FROM InOut IMPORT WriteString, WriteInt, WriteLongInt, WriteLn;

  CONST
    (* LONGCARD constant folding *)
    LC_A = MAX(SYSTEM.LONGCARD) - 1;
    LC_B = MIN(SYSTEM.LONGCARD) + 10;
    LC_C = MAX(SYSTEM.LONGCARD) DIV 2;
    LC_D = MAX(SYSTEM.LONGCARD) MOD 10;
    LC_E = VAL(SYSTEM.LONGCARD, 3) * 4;
    LC_F = MAX(SYSTEM.LONGCARD) > 0;

    (* Constant folding: VAL(BITSET), TRUNC, 2-arg LONG, NIL=NIL, out-of-range IN *)
    CF_S = VAL(BITSET, 5);
    CF_T = TRUNC(3.14);
    CF_L = LONG(1, 2);
    CF_E = (NIL = NIL);
    CF_IN_BIG = 65536D IN {0};

    (* Scanner float edge-case literals *)
    FL_BIG  = 1000000000000000.0;
    FL_TINY = 0.0000000000000005D20;
    FL_SUB  = 1000000.0D-310;

  TYPE
    IntPtr  = POINTER TO INTEGER;
    Color   = (red, green, blue);
    CSet    = SET OF Color;
    Sub47   = [4..7];
    SubSet  = SET OF Sub47;
    CardSub = [MIN(CARDINAL)..10];

    Rec1 = RECORD c: CHAR END;
    Rec2 = RECORD a, b: CHAR END;
    OddWrap = RECORD
                pad: CHAR;
                r2: Rec2;
              END;

    BigRec = RECORD
               data: ARRAY [0..63] OF INTEGER;
             END;

    Str5 = ARRAY [0..4] OF CHAR;
    Str1 = ARRAY [0..0] OF CHAR;

    (* Forward pointer inside RECORD (CheckUDP) *)
    Node = RECORD
             val: INTEGER;
             next: POINTER TO Node;
           END;

  VAR
    ok: BOOLEAN;
    ip: IntPtr;
    z, i, gFor: INTEGER;
    lv: LONGINT;
    lc1, lc2: SYSTEM.LONGCARD;
    a1, a2, a3: SYSTEM.ADDRESS;
    s: BITSET;
    w: SYSTEM.WORD;
    b: SYSTEM.BYTE;
    ch: CHAR;
    col: Color;
    cs: CSet;
    ss: SubSet;
    csub: CardSub;
    r1: Rec1;
    r2: Rec2;
    odd: OddWrap;
    big: BigRec;
    s5: Str5;
    s1: Str1;
    arr4: ARRAY [0..3] OF INTEGER;
    arrCh: ARRAY CHAR OF INTEGER;
    arrBool: ARRAY BOOLEAN OF INTEGER;
    n1, n2: Node;
    p: PROC;
    inited: BOOLEAN;
    sharedX: INTEGER;
    fKeep, fZero, fRead: FileSystem.File;
    outPath, relPath: ARRAY [0..63] OF CHAR;
    rf: REAL;
    df1, df2: LONGREAL;

  (* Top-level private procedure G to ensure no collision with local modules *)
  PROCEDURE G(): INTEGER;
  BEGIN
    RETURN 7
  END G;

  PROCEDURE Foo;
  BEGIN
  END Foo;

  (* Local modules M1 and M2 both define private Helper (no PIR symbol clash) *)
  MODULE M1;
    EXPORT Call1;
    VAR inited: BOOLEAN;
    PROCEDURE Helper(): INTEGER;
    BEGIN
      IF inited THEN RETURN 11 ELSE RETURN 0 END
    END Helper;
    PROCEDURE Call1(): INTEGER;
    BEGIN
      RETURN Helper()
    END Call1;
  BEGIN
    inited := TRUE;
  END M1;

  MODULE M2;
    EXPORT Call2;
    VAR inited: BOOLEAN;
    PROCEDURE Helper(): INTEGER;
    BEGIN
      IF inited THEN RETURN 22 ELSE RETURN 0 END
    END Helper;
    PROCEDURE Call2(): INTEGER;
    BEGIN
      RETURN Helper()
    END Call2;
  BEGIN
    inited := TRUE;
  END M2;

  (* Local module M3: EXPORT QUALIFIED enum + re-export imported var *)
  MODULE M3;
    IMPORT sharedX;
    EXPORT QUALIFIED sharedX, LColor, GetSum;

    TYPE LColor = (LRed, LGreen);

    MODULE Inner;
      EXPORT IEnum, InnerVal;
      TYPE IEnum = (iZero, iOne, iTwo);
      PROCEDURE InnerVal(e: IEnum): INTEGER;
      BEGIN
        RETURN ORD(e) * 10
      END InnerVal;
    END Inner;

    PROCEDURE GetSum(): INTEGER;
    BEGIN
      RETURN sharedX + ORD(LGreen) + InnerVal(iTwo)
    END GetSum;
  BEGIN
    sharedX := 5;
  END M3;

  (* Local module M4: IMPORT x; EXPORT x; (unqualified re-export) *)
  MODULE M4;
    FROM M3 IMPORT GetSum;
    EXPORT GetSum;
  END M4;

  (* Local module inside a procedure whose BEGIN body writes enclosing local var *)
  PROCEDURE ProcWithLocalMod(seed: INTEGER): INTEGER;
    VAR acc: INTEGER;

    MODULE LocalInit;
      IMPORT acc, seed;
    BEGIN
      acc := seed * 3 + 4;
    END LocalInit;

  BEGIN
    RETURN acc
  END ProcWithLocalMod;

  (* Self-assignment MoveBlock (memmove) *)
  PROCEDURE CopyBig(VAR dst, src: BigRec);
  BEGIN
    dst := src;
  END CopyBig;

  (* Exact-fit fixed-size string value parameter *)
  PROCEDURE CheckStr5(s: Str5): BOOLEAN;
  BEGIN
    RETURN (s[0] = "H") & (s[1] = "E") & (s[2] = "L") & (s[3] = "L") & (s[4] = "O")
  END CheckStr5;

  (* Open array helpers *)
  PROCEDURE SumOpenInt(VAR a: ARRAY OF INTEGER): LONGINT;
    VAR k: INTEGER; tot: LONGINT;
  BEGIN
    tot := 0D;
    FOR k := 0 TO HIGH(a) DO
      tot := tot + LONG(a[k]);
    END;
    RETURN tot
  END SumOpenInt;

  PROCEDURE ByteHighVal(a: ARRAY OF SYSTEM.BYTE): INTEGER;
  BEGIN
    RETURN HIGH(a)
  END ByteHighVal;

  PROCEDURE ByteHighVar(VAR a: ARRAY OF SYSTEM.BYTE): INTEGER;
  BEGIN
    RETURN HIGH(a)
  END ByteHighVar;

  PROCEDURE ForwardIntToByte(VAR a: ARRAY OF INTEGER): INTEGER;
  BEGIN
    RETURN ByteHighVar(a)
  END ForwardIntToByte;

  PROCEDURE WordHighVar(VAR a: ARRAY OF SYSTEM.WORD): INTEGER;
  BEGIN
    RETURN HIGH(a)
  END WordHighVar;

  PROCEDURE ForwardIntToWord(VAR a: ARRAY OF INTEGER): INTEGER;
  BEGIN
    RETURN WordHighVar(a)
  END ForwardIntToWord;

  (* FOR loop side-effect helper *)
  PROCEDURE Bump(): INTEGER;
  BEGIN
    gFor := 10;
    RETURN 5
  END Bump;

  (* Long signature: 16 INTEGER parameters (> 174 char PIR signature) *)
  PROCEDURE Sum16(a1, a2, a3, a4, a5, a6, a7, a8,
                  a9, a10, a11, a12, a13, a14, a15, a16: INTEGER): INTEGER;
  BEGIN
    RETURN a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 +
           a9 + a10 + a11 + a12 + a13 + a14 + a15 + a16
  END Sum16;

  (* Scanner: comment with *$R- in expression must NOT disable range checks *)
  (* price = qty*$R-discount *)
  PROCEDURE CheckedAfterFakePragma(idx: INTEGER): INTEGER;
  BEGIN
    RETURN arr4[idx]
  END CheckedAfterFakePragma;

  (* Large frame near 32KB (curFrameSz in 32761..32767) must NOT shrink %fp to 8 bytes *)
  PROCEDURE Near32KFrame(v: INTEGER): INTEGER;
    VAR buf: ARRAY [0..32751] OF CHAR;
        tail: INTEGER;
  BEGIN
    buf[0] := CHR(v);
    buf[32751] := CHR(v + 2);
    tail := ORD(buf[0]) + ORD(buf[32751]);
    RETURN tail
  END Near32KFrame;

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
  inited := TRUE;

  (* 1. Short-circuit constant LHS *)
  ip := NIL;
  z := 0;
  ok := TRUE;
  IF FALSE & (ip^ > 0) THEN ok := FALSE END;
  IF FALSE & (1 DIV z = 0) THEN ok := FALSE END;
  IF NOT (TRUE OR (ip^ = 0)) THEN ok := FALSE END;
  IF ok THEN WriteString("sc_const=ok") ELSE WriteString("sc_const=FAIL") END;
  WriteLn;

  (* 2. LONGCARD constant folding & LONGCARD + ADDRESS *)
  arr4[0] := 10; arr4[1] := 20; arr4[2] := 30; arr4[3] := 40;
  a1 := SYSTEM.ADR(arr4[0]);
  lc1 := VAL(SYSTEM.LONGCARD, 0);
  a2 := lc1 + a1;
  lc2 := VAL(SYSTEM.LONGCARD, 2 * SYSTEM.SIZE(INTEGER));
  a3 := lc2 + a1;
  ok := (LC_A = VAL(SYSTEM.LONGCARD, -2D)) &
        (LC_B = VAL(SYSTEM.LONGCARD, 10)) &
        (LC_C = VAL(SYSTEM.LONGCARD, 2147483647D)) &
        (LC_D = VAL(SYSTEM.LONGCARD, 5)) &
        (LC_E = VAL(SYSTEM.LONGCARD, 12)) &
        LC_F & (a2 = a1) & (a3 = SYSTEM.ADR(arr4[2]));
  IF ok THEN WriteString("longcard=ok") ELSE WriteString("longcard=FAIL") END;
  WriteLn;

  (* 3. Unsigned LONG / VAL constant vs runtime *)
  s := BITSET{15};
  w := VAL(SYSTEM.WORD, 0FFFFH);
  ok := (LONG(BITSET{15}) = LONG(s)) & (LONG(s) = 32768D) &
        (VAL(SYSTEM.LONGCARD, VAL(SYSTEM.WORD, 0FFFFH)) = VAL(SYSTEM.LONGCARD, w)) &
        (VAL(SYSTEM.LONGCARD, w) = VAL(SYSTEM.LONGCARD, 65535D));
  IF ok THEN WriteString("ulong_val=ok") ELSE WriteString("ulong_val=FAIL") END;
  WriteLn;

  (* 4. VAL(BOOLEAN, x) normalized to 0/1 *)
  i := 2;
  ok := (VAL(BOOLEAN, 2) = TRUE) &
        (VAL(BOOLEAN, i) = TRUE) &
        (ORD(VAL(BOOLEAN, i)) = 1);
  i := 256;
  ok := ok & (VAL(BOOLEAN, 256) = TRUE) &
        (VAL(BOOLEAN, i) = TRUE) &
        (ORD(VAL(BOOLEAN, i)) = 1);
  i := 0;
  ok := ok & (VAL(BOOLEAN, i) = FALSE) & (ORD(VAL(BOOLEAN, i)) = 0);
  IF ok THEN WriteString("val_bool=ok") ELSE WriteString("val_bool=FAIL") END;
  WriteLn;

  (* 5. SYSTEM.ASH / LSH / ROT / MSK *)
  b := VAL(SYSTEM.BYTE, 80H);
  i := 130;
  a1 := VAL(SYSTEM.ADDRESS, 123456H);
  a2 := SYSTEM.MSK(a1, 12);
  ok := (SYSTEM.LSH(1, 16) = 0) &
        (SYSTEM.LSH(1D, 32) = 0D) &
        (SYSTEM.ASH(100, -16) = 0) &
        (SYSTEM.ASH(-100, -16) = -1) &
        (ORD(VAL(CHAR, SYSTEM.LSH(VAL(SYSTEM.BYTE, 80H), 130))) = 0) &
        (ORD(VAL(CHAR, SYSTEM.LSH(b, i))) = 0) &
        (VAL(CARDINAL, SYSTEM.ROT(VAL(SYSTEM.WORD, 8001H), 1)) = 3) &
        (a2 = VAL(SYSTEM.ADDRESS, 456H));
  IF ok THEN WriteString("shifts_msk=ok") ELSE WriteString("shifts_msk=FAIL") END;
  WriteLn;

  (* 6. 1/2-byte RECORD <-> BYTE/WORD & odd-offset VAL(WORD, r2) *)
  r1.c := "Z";
  b := r1;
  r2.a := "A";
  r2.b := "B";
  w := r2;
  odd.pad := "X";
  odd.r2 := r2;
  i := VAL(INTEGER, w);
  r2 := VAL(Rec2, i + 1);
  ok := (ORD(VAL(CHAR, b)) = ORD("Z")) &
        (VAL(INTEGER, VAL(SYSTEM.WORD, odd.r2)) = i) &
        (VAL(INTEGER, VAL(SYSTEM.WORD, r2)) = i + 1);
  IF ok THEN WriteString("rec_word=ok") ELSE WriteString("rec_word=FAIL") END;
  WriteLn;

  (* 7. Self-assignment MoveBlock (memmove) *)
  FOR i := 0 TO 63 DO big.data[i] := i * 3 + 1 END;
  CopyBig(big, big);
  ok := TRUE;
  FOR i := 0 TO 63 DO
    IF big.data[i] # i * 3 + 1 THEN ok := FALSE END;
  END;
  IF ok THEN WriteString("self_copy=ok") ELSE WriteString("self_copy=FAIL") END;
  WriteLn;

  (* 8. Exact-fit string literal assignment & value param *)
  s5 := "HELLO";
  s1 := "A";
  ok := (s5[0] = "H") & (s5[4] = "O") & (s1[0] = "A") & CheckStr5("HELLO");
  IF ok THEN WriteString("exact_str=ok") ELSE WriteString("exact_str=FAIL") END;
  WriteLn;

  (* 9. CASE with LONGINT ranges and MIN(INTEGER) *)
  lv := -50000D;
  CASE lv OF
    -100000D..10D: z := 1
  | 100000D:       z := 2
  ELSE             z := 3
  END;
  lv := 100000D;
  CASE lv OF
    -100000D..10D: z := z + 10
  | 100000D:       z := z + 20
  ELSE             z := z + 30
  END;
  i := MIN(INTEGER);
  CASE i OF
    MIN(INTEGER): z := z + 100
  | 0:            z := z + 200
  ELSE            z := z + 300
  END;
  WriteString("case_ext="); WriteInt(z, 0); WriteLn;

  (* 10. Open arrays: ARRAY CHAR, ARRAY BOOLEAN, ARRAY OF BYTE/WORD *)
  FOR ch := 0C TO 377C DO arrCh[ch] := 1 END;
  arrBool[FALSE] := 10;
  arrBool[TRUE] := 20;
  ok := (HIGH(arrCh) = 377C) & (SumOpenInt(arrCh) = 256D) &
        (HIGH(arrBool) = TRUE) & (SumOpenInt(arrBool) = 30D) &
        (ByteHighVal(arr4) = 7) & (ByteHighVar(arr4) = 7) &
        (ForwardIntToByte(arr4) = 7) &
        (WordHighVar(lv) = 1) & (ForwardIntToWord(arr4) = 3);
  IF ok THEN WriteString("open_arr=ok") ELSE WriteString("open_arr=FAIL") END;
  WriteLn;

  (* 11. FOR loop e1 before e2 side effects & LONGINT var with INTEGER bounds *)
  gFor := 1;
  z := 0;
  FOR i := gFor TO Bump() DO
    z := z + i;
  END;
  i := -2;
  gFor := 3;
  lv := 0D;
  FOR lv := i TO gFor DO
    z := z + SHORT(lv);
  END;
  WriteString("for_ord="); WriteInt(z, 0); WriteLn;

  (* 12. Sets & IN: 65536D IN {0} & unary '-' on enum/subrange sets *)
  lv := 65536D;
  s := {0};
  cs := CSet{red};
  ss := SubSet{4};
  ok := (NOT CF_IN_BIG) & (NOT (lv IN s)) &
        (-CSet{red} = CSet{green, blue}) &
        (-cs = CSet{green, blue}) &
        (NOT (0 IN VAL(BITSET, -ss))) &
        (-ss = SubSet{5, 6, 7});
  IF ok THEN WriteString("sets_in=ok") ELSE WriteString("sets_in=FAIL") END;
  WriteLn;

  (* 13. PROC comparisons *)
  p := NIL;
  ok := (p = NIL) & (p # Foo);
  p := Foo;
  ok := ok & (p # NIL) & (p = Foo);
  IF ok THEN WriteString("proc_cmp=ok") ELSE WriteString("proc_cmp=FAIL") END;
  WriteLn;

  (* 14. 2-arg INC/DEC on CHAR and Enum *)
  ch := "A";
  INC(ch, 3);
  DEC(ch, 1);
  col := red;
  INC(col, 2);
  DEC(col, 1);
  ok := (ch = "C") & (col = green);
  IF ok THEN WriteString("inc_dec2=ok") ELSE WriteString("inc_dec2=FAIL") END;
  WriteLn;

  (* 15. Constant folding, LONGINT const array index, MIN(CARDINAL) subrange *)
  csub := 10;
  ok := (CF_S = {0, 2}) & (CF_T = 3) & (CF_L = 65538D) & CF_E &
        (arr4[3D] = 40) & (csub = 10) & (SYSTEM.SIZE(INTEGER) = 2);
  IF ok THEN WriteString("cfold=ok") ELSE WriteString("cfold=FAIL") END;
  WriteLn;

  (* 16. Forward pointer inside RECORD (CheckUDP) *)
  n2.val := 99;
  n2.next := NIL;
  n1.val := 42;
  n1.next := SYSTEM.ADR(n2);
  WriteString("udp_rec="); WriteInt(n1.val + n1.next^.val, 0); WriteLn;

  (* 17. Local modules *)
  ok := inited & (G() = 7) & (Call1() = 11) & (Call2() = 22) &
        (GetSum() = 26) & (M3.sharedX = 5) &
        (ORD(M3.LRed) = 0) & (ORD(M3.LGreen) = 1) &
        (ProcWithLocalMod(10) = 34);
  IF ok THEN WriteString("local_mod=ok") ELSE WriteString("local_mod=FAIL") END;
  WriteLn;

  (* 18. Long PROCEDURE signature (>14 INTEGER params) *)
  WriteString("sum16=");
  WriteInt(Sum16(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16), 0);
  WriteLn;

  (* 19. Scanner floats & fake pragma *)
  rf := FL_BIG;
  df1 := FL_TINY;
  df2 := FL_SUB;
  ok := (rf > 9.0E14) & (df1 > 4.0D4) & (df1 < 6.0D4) & (df2 > 0.0D0) &
        (CheckedAfterFakePragma(2) = 30);
  IF ok THEN WriteString("scanner=ok") ELSE WriteString("scanner=FAIL") END;
  WriteLn;

  (* 20. Near-32KB frame *)
  WriteString("frame32k="); WriteInt(Near32KFrame(20), 0); WriteLn;

  (* 21. FileSystem (fd=0 isolation + SetPos clears eof) & FileUtil.MakeOutPath *)
  FileSystem.Lookup(fKeep, "/tmp/m2_audit_keep.txt", TRUE);
  FileSystem.WriteChar(fKeep, "A");
  FileSystem.WriteChar(fKeep, "B");
  fZero.fd := 0;
  fZero.eof := FALSE;
  fZero.res := FileSystem.done;
  FileSystem.Delete(fZero);
  ok := (fZero.res = FileSystem.notdone) & (fKeep.res = FileSystem.done);
  FileSystem.Close(fKeep);

  FileSystem.Lookup(fRead, "/tmp/m2_audit_keep.txt", FALSE);
  ok := ok & (fRead.res = FileSystem.done);
  FileSystem.ReadChar(fRead, ch); ok := ok & (ch = "A");
  FileSystem.ReadChar(fRead, ch); ok := ok & (ch = "B");
  FileSystem.ReadChar(fRead, ch); ok := ok & fRead.eof;
  FileSystem.SetPos(fRead, 0D);
  ok := ok & (NOT fRead.eof);
  FileSystem.ReadChar(fRead, ch); ok := ok & (ch = "A") & (NOT fRead.eof);
  FileSystem.Delete(fRead);

  FileUtil.SetOutDir("build");
  FileUtil.MakeOutPath("/tmp/a.sbm", outPath);
  FileUtil.MakeOutPath("a.sbm", relPath);
  ok := ok & StrEq(outPath, "/tmp/a.sbm") & StrEq(relPath, "build/a.sbm");
  IF ok THEN WriteString("fs_util=ok") ELSE WriteString("fs_util=FAIL") END;
  WriteLn;
END Test11.
