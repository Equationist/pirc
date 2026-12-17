MODULE Test11;
(* Comprehensive audit regression tests for oberon-pir *)
  IMPORT SYSTEM, ORRT, Out, Strings, Texts, Files;

  CONST
    RRel  = 1.0 < 2.0;
    RRelF = 2.0 < 1.0;
    NRel  = NIL = NIL;
    NRelF = NIL # NIL;
    SRel  = "a" < "b";
    SRelF = "b" < "a";
    Pi39  = 3.14159265358979323846264338327950288419;

  TYPE
    Shape = POINTER TO ShapeDesc;
    ShapeDesc = RECORD
      id: INTEGER
    END ;

    Circle = POINTER TO CircleDesc;
    CircleDesc = RECORD (ShapeDesc)
      r: INTEGER
    END ;

    Node = POINTER TO NodeDesc;
    NodeDesc = RECORD
      val: INTEGER
    END ;

    Holder = RECORD
      p: Node
    END ;

    EmptyRec = RECORD END ;

    BigRec = RECORD
      a, b, c, d, e, f, g, h: INTEGER
    END ;

    LongProc = PROCEDURE (p1, p2, p3, p4, p5, p6, p7, p8, p9, p10,
                          p11, p12, p13, p14, p15, p16, p17, p18, p19, p20: INTEGER): INTEGER;

  VAR
    s: Shape;
    c1, c2: Circle;
    nd: Node;
    narr: ARRAY 2 OF Node;
    hld: Holder;
    brec: BigRec;
    iarr: ARRAY 6 OF INTEGER;
    anonExtArr: ARRAY 2 OF RECORD (ShapeDesc) b: INTEGER END ;
    lp: LongProc;
    by: BYTE;
    bytes4: ARRAY 4 OF BYTE;
    bl, never: BOOLEAN;
    i, n, res, sum, forN, rc: INTEGER;
    rf: REAL;
    hx: ARRAY 4 OF CHAR;
    W: Texts.Writer;
    tbufAdr: SYSTEM.ADDRESS;
    tlen: INTEGER;
    tch: CHAR;
    texp: ARRAY 16 OF CHAR;
    f: Files.File;
    r1, r2: Files.Rider;
    fstr: ARRAY 16 OF CHAR;
    noNul: ARRAY 3 OF CHAR;
    emptyStr: ARRAY 1 OF CHAR;

  (* Top-level procedures named G, init, inited (no PIR symbol collisions) *)
  PROCEDURE G(x: INTEGER): INTEGER;
  BEGIN RETURN x + 1
  END G;

  PROCEDURE init(x: INTEGER): INTEGER;
  BEGIN RETURN x + 2
  END init;

  PROCEDURE inited(x: INTEGER): INTEGER;
  BEGIN RETURN x + 3
  END inited;

  (* DeRef clearing rdo on value open-array and value record parameters *)
  PROCEDURE SetVal(a: ARRAY OF Node);
  BEGIN a[0].val := 42
  END SetVal;

  PROCEDURE SetHolderVal(r: Holder);
  BEGIN r.p.val := 99
  END SetHolderVal;

  (* Zero-sized local RECORD END passed to VAR param (%fp must exist) *)
  PROCEDURE CheckEmpty(VAR e: EmptyRec): BOOLEAN;
  BEGIN RETURN e IS EmptyRec
  END CheckEmpty;

  PROCEDURE TestZeroLocal;
    VAR e: EmptyRec;
  BEGIN
    ASSERT(CheckEmpty(e))
  END TestZeroLocal;

  (* Local RECORD in ARRAY and anonymous extended RECORD in ARRAY passed to VAR param *)
  PROCEDURE CheckShapeVar(VAR sh: ShapeDesc): INTEGER;
  BEGIN
    ASSERT(sh IS ShapeDesc);
    RETURN sh.id
  END CheckShapeVar;

  PROCEDURE TestLocalRecordArrays;
    TYPE
      LocalRec = RECORD
        k: INTEGER
      END ;
    VAR
      a1: ARRAY 2 OF LocalRec;

    PROCEDURE CheckLocal(VAR r: LocalRec): INTEGER;
    BEGIN
      ASSERT(r IS LocalRec);
      RETURN r.k
    END CheckLocal;

  BEGIN
    a1[0].k := 11;
    a1[1].k := 22;
    ASSERT(CheckLocal(a1[0]) = 11);
    ASSERT(CheckLocal(a1[1]) = 22);
    anonExtArr[0].id := 30; anonExtArr[0].b := 33;
    anonExtArr[1].id := 40; anonExtArr[1].b := 44;
    ASSERT(CheckShapeVar(anonExtArr[0]) = 30);
    ASSERT(CheckShapeVar(anonExtArr[1]) = 40)
  END TestLocalRecordArrays;

  (* 20-parameter procedure for InternSig indirect call *)
  PROCEDURE Sum20(p1, p2, p3, p4, p5, p6, p7, p8, p9, p10,
                  p11, p12, p13, p14, p15, p16, p17, p18, p19, p20: INTEGER): INTEGER;
  BEGIN
    RETURN p1 + p2 + p3 + p4 + p5 + p6 + p7 + p8 + p9 + p10
         + p11 + p12 + p13 + p14 + p15 + p16 + p17 + p18 + p19 + p20
  END Sum20;

  (* FOR loop hi side effect *)
  PROCEDURE Limit(): INTEGER;
  BEGIN
    forN := 10;
    RETURN 5
  END Limit;

  (* Nested procedure SYSTEM.SIZE(OuterLocalType) *)
  PROCEDURE TestNestedSize(): INTEGER;
    TYPE
      OuterLocalType = RECORD
        x, y, z: INTEGER
      END ;
    PROCEDURE Inner(): INTEGER;
    BEGIN RETURN SYSTEM.SIZE(OuterLocalType)
    END Inner;
  BEGIN
    RETURN Inner()
  END TestNestedSize;

BEGIN
  (* 1. Pointer type guard as lvalue preserving pointee fields *)
  NEW(c1); c1.id := 11; c1.r := 22;
  NEW(c2); c2.id := 33; c2.r := 44;
  s := c1;
  s(Circle) := c2;
  ASSERT((s = c2) & (c1.id = 11) & (c1.r = 22) & (c2.id = 33) & (c2.r = 44));
  s(Circle) := NIL;
  ASSERT((s = NIL) & (c2.id = 33) & (c2.r = 44));
  Out.String("guard_lval=ok"); Out.Ln;

  (* 2. NIL IS Circle/Shape = FALSE, CASE on NIL skips arm *)
  s := NIL;
  ASSERT(~(s IS Circle));
  ASSERT(~(s IS Shape));
  res := 7;
  CASE s OF
    Circle: res := 99
  END ;
  ASSERT(res = 7);
  res := 8;
  CASE s OF
    Circle: res := 99
  | Shape:  res := 88
  END ;
  ASSERT(res = 8);
  Out.String("nil_type=ok"); Out.Ln;

  (* 3. DeRef clearing rdo *)
  NEW(nd); nd.val := 1;
  narr[0] := nd;
  SetVal(narr);
  ASSERT(nd.val = 42);
  hld.p := nd;
  SetHolderVal(hld);
  ASSERT(nd.val = 99);
  Out.String("deref_rdo=ok"); Out.Ln;

  (* 4. Zero-sized local RECORD END passed to VAR param *)
  TestZeroLocal;
  Out.String("zero_local=ok"); Out.Ln;

  (* 5. Local RECORD & anonymous extended RECORD inside ARRAY passed to VAR param *)
  TestLocalRecordArrays;
  Out.String("local_rec_arr=ok"); Out.Ln;

  (* 6. Top-level procedures named G, init, inited *)
  ASSERT(G(10) = 11);
  ASSERT(init(10) = 12);
  ASSERT(inited(10) = 13);
  Out.String("proc_names=ok"); Out.Ln;

  (* 7. Importing ORRT with untaken ORRT.Trap alongside array bounds check *)
  never := FALSE;
  IF never THEN ORRT.Trap(99, 0) END ;
  iarr[0] := 10; iarr[1] := 20;
  n := 1;
  ASSERT(iarr[n] = 20);
  Out.String("orrt_trap=ok"); Out.Ln;

  (* 8. 20-param indirect call via InternSig *)
  lp := Sum20;
  ASSERT(lp(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20) = 210);
  Out.String("long_sig=ok"); Out.Ln;

  (* 9. Constant folding: RRel, NRel, SRel + CASE & FOR BY with ORD(bool const) *)
  ASSERT(RRel & (~RRelF) & NRel & (~NRelF) & SRel & (~SRelF));
  n := 0;
  CASE n OF
    ORD(FALSE & TRUE): res := 10
  | ORD(TRUE OR FALSE): res := 20
  ELSE res := -1
  END ;
  ASSERT(res = 10);
  n := 1;
  CASE n OF
    ORD(FALSE & TRUE): res := 10
  | ORD(TRUE OR FALSE): res := 20
  ELSE res := -1
  END ;
  ASSERT(res = 20);
  sum := 0;
  FOR i := 1 TO 5 BY ORD(TRUE OR FALSE) DO sum := sum + i END ;
  ASSERT(sum = 15);
  Out.String("const_fold=ok"); Out.Ln;

  (* 10. PACK overflow/underflow clamping *)
  rf := 1.5; PACK(rf, -128);
  ASSERT(rf = 0.0);
  rf := 1.5; PACK(rf, -200);
  ASSERT(rf = 0.0);
  rf := 1.5; PACK(rf, 200);
  ASSERT(rf > 0.0);
  rf := -1.5; PACK(rf, 200);
  ASSERT(rf < 0.0);
  Out.String("pack_clamp=ok"); Out.Ln;

  (* 11. SYSTEM.VAL(BYTE, LSL(b, 8)) and SYSTEM.VAL(ADDRESS, -1) *)
  by := 55H;
  ASSERT(SYSTEM.VAL(BYTE, LSL(by, 8)) = 0);
  n := -1;
  ASSERT(SYSTEM.VAL(SYSTEM.ADDRESS, -1) = SYSTEM.VAL(SYSTEM.ADDRESS, n));
  Out.String("sys_val=ok"); Out.Ln;

  (* 12. SYSTEM.PUT 1-byte char, SYSTEM.VAL(INTEGER, "A"), SYSTEM.GET bool normalization *)
  bytes4[0] := 0AAH; bytes4[1] := 0BBH; bytes4[2] := 0CCH; bytes4[3] := 0DDH;
  SYSTEM.PUT(SYSTEM.ADR(bytes4[0]), "A");
  ASSERT((bytes4[0] = 65) & (bytes4[1] = 0BBH) & (bytes4[2] = 0CCH) & (bytes4[3] = 0DDH));
  ASSERT(SYSTEM.VAL(INTEGER, "A") = 65);
  bytes4[0] := 2;
  SYSTEM.GET(SYSTEM.ADR(bytes4[0]), bl);
  ASSERT(bl & (ORD(bl) = 1));
  bytes4[0] := 0;
  SYSTEM.GET(SYSTEM.ADR(bytes4[0]), bl);
  ASSERT((~bl) & (ORD(bl) = 0));
  Out.String("sys_putget=ok"); Out.Ln;

  (* 13. StoreStruct self-assignment + SYSTEM.COPY overlapping & negative count *)
  brec.a := 1; brec.b := 2; brec.c := 3; brec.d := 4;
  brec.e := 5; brec.f := 6; brec.g := 7; brec.h := 8;
  brec := brec;
  ASSERT((brec.a = 1) & (brec.d = 4) & (brec.h = 8));

  FOR i := 0 TO 5 DO iarr[i] := i + 1 END ;
  iarr := iarr;
  ASSERT((iarr[0] = 1) & (iarr[5] = 6));

  (* Forward overlap: src=0..3 -> dst=1..4 => [1, 1, 2, 3, 4, 6] *)
  SYSTEM.COPY(SYSTEM.ADR(iarr[0]), SYSTEM.ADR(iarr[1]), 4);
  ASSERT((iarr[0] = 1) & (iarr[1] = 1) & (iarr[2] = 2) & (iarr[3] = 3) & (iarr[4] = 4) & (iarr[5] = 6));

  (* Backward overlap: src=2..5 -> dst=0..3 => [2, 3, 4, 6, 4, 6] *)
  SYSTEM.COPY(SYSTEM.ADR(iarr[2]), SYSTEM.ADR(iarr[0]), 4);
  ASSERT((iarr[0] = 2) & (iarr[1] = 3) & (iarr[2] = 4) & (iarr[3] = 6) & (iarr[4] = 4) & (iarr[5] = 6));

  (* Negative count: no-op *)
  n := -1;
  SYSTEM.COPY(SYSTEM.ADR(iarr[0]), SYSTEM.ADR(iarr[1]), n);
  ASSERT((iarr[0] = 2) & (iarr[1] = 3) & (iarr[2] = 4) & (iarr[3] = 6) & (iarr[4] = 4) & (iarr[5] = 6));
  Out.String("copy_self=ok"); Out.Ln;

  (* 14. FOR loop lo evaluated before hi side effects *)
  forN := 2;
  sum := 0;
  FOR i := forN TO Limit() DO sum := sum + i END ;
  ASSERT((sum = 14) & (forN = 10));
  Out.String("for_order=ok"); Out.Ln;

  (* 15. Nested procedure SYSTEM.SIZE(OuterLocalType) *)
  ASSERT(TestNestedSize() = 12);
  Out.String("nested_size=ok"); Out.Ln;

  (* 16. Scanner literals *)
  rf := 1.5E-38;
  ASSERT(rf > 0.0);
  rf := 1.234567E-35;
  ASSERT(rf > 0.0);
  rf := Pi39;
  ASSERT((rf > 3.14) & (rf < 3.15));
  rf := 0.0E100;
  ASSERT(rf = 0.0);
  ASSERT(0FFFFFFFFH = -1);
  hx := $41 42 $;
  ASSERT((hx[0] = "A") & (hx[1] = "B"));
  Out.String("literals=ok"); Out.Ln;

  (* 17a. Stdlib Strings.Pos *)
  ASSERT(Strings.Pos("a", "hello", 2147483647) = -1);
  ASSERT(Strings.Pos("", "abc", 100) = -1);
  ASSERT(Strings.Pos("", "abc", 3) = 3);
  ASSERT(Strings.Pos("ll", "hello", 0) = 2);
  Out.String("strings_pos=ok"); Out.Ln;

  (* 17b. Stdlib Texts.WriteInt(W, INT_MIN, 15) -> "    -2147483648" (length 15) *)
  Texts.OpenWriter(W);
  Texts.WriteInt(W, -2147483647 - 1, 15);
  tbufAdr := SYSTEM.VAL(SYSTEM.ADDRESS, W.buf);
  SYSTEM.GET(tbufAdr, tlen);
  ASSERT(tlen = 15);
  texp := "    -2147483648";
  FOR i := 0 TO 14 DO
    SYSTEM.GET(tbufAdr + 4 + i, tch);
    ASSERT(tch = texp[i])
  END ;
  Out.String("texts_intmin=ok"); Out.Ln;

  (* 17c. Stdlib Files: interleaved riders, w+b mixed write/read, WriteString empty, RO WriteByte *)
  f := Files.New("/tmp/or_pir_test11_files.dat");
  ASSERT(f # NIL);
  Files.Set(r1, f, 0);
  Files.Set(r2, f, 4);
  Files.WriteByte(r1, 10); Files.WriteByte(r2, 50);
  Files.WriteByte(r1, 20); Files.WriteByte(r2, 60);
  Files.WriteByte(r1, 30); Files.WriteByte(r2, 70);
  Files.WriteByte(r1, 40); Files.WriteByte(r2, 80);
  ASSERT((r1.res = 0) & (r2.res = 0));

  (* Mixed write/read on "w+b" without closing, interleaved across two riders *)
  Files.Set(r1, f, 0);
  Files.Set(r2, f, 4);
  Files.ReadByte(r1, by); ASSERT(by = 10);
  Files.ReadByte(r2, by); ASSERT(by = 50);
  Files.ReadByte(r1, by); ASSERT(by = 20);
  Files.ReadByte(r2, by); ASSERT(by = 60);
  Files.ReadByte(r1, by); ASSERT(by = 30);
  Files.ReadByte(r2, by); ASSERT(by = 70);
  Files.ReadByte(r1, by); ASSERT(by = 40);
  Files.ReadByte(r2, by); ASSERT(by = 80);

  (* WriteString on empty open array & non-NUL-terminated char array *)
  Files.Set(r1, f, 8);
  emptyStr[0] := 0X;
  Files.WriteString(r1, emptyStr);
  Files.WriteString(r1, "");
  noNul[0] := "X"; noNul[1] := "Y"; noNul[2] := "Z";
  Files.WriteString(r1, noNul);
  Files.Set(r2, f, 8);
  Files.ReadString(r2, fstr); ASSERT(fstr = "");
  Files.ReadString(r2, fstr); ASSERT(fstr = "");
  Files.ReadString(r2, fstr); ASSERT(fstr = "XYZ");
  Files.Register(f);

  (* WriteByte on read-only file sets r.res # 0 *)
  f := Files.Old("/tmp/or_pir_test11_files.dat");
  ASSERT(f # NIL);
  Files.Set(r1, f, 0);
  Files.ReadByte(r1, by); ASSERT(by = 10);
  Files.WriteByte(r1, 99);
  ASSERT(r1.res # 0);
  Files.Close(f);
  rc := ORRT.FileDelete("/tmp/or_pir_test11_files.dat");
  ASSERT(rc = 0);
  Out.String("files_ops=ok"); Out.Ln
END Test11.
