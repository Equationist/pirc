MODULE Test09;
  IMPORT SYSTEM, Out;

  TYPE
    Base = RECORD
      a: INTEGER
    END ;
    PBase = POINTER TO Base;

    Ext = RECORD (Base)
      b: INTEGER
    END ;
    PExt = POINTER TO Ext;

    Outer = RECORD
      inner: Base;
      x: INTEGER
    END ;
    POuter = POINTER TO Outer;

    OuterExt = RECORD (Outer)
      y: INTEGER
    END ;
    POuterExt = POINTER TO OuterExt;

    BaseArr3 = ARRAY 3 OF Base;
    Bytes4 = ARRAY 4 OF BYTE;

  VAR
    ok: BOOLEAN;
    pb, pb2: PBase;
    pe: PExt;
    po: POuter;
    poe: POuterExt;
    oe: OuterExt;
    arr: BaseArr3;
    i, n, cnt, sum, lo, hi, idx: INTEGER;
    by: BYTE;
    ch: CHAR;
    bl: BOOLEAN;
    rf: REAL;
    st: SET;
    adr, adr2: SYSTEM.ADDRESS;
    b4: Bytes4;

  (* ---- OBERON-1 helpers ---- *)

  PROCEDURE CheckBase(VAR r: Base): INTEGER;
    VAR res: INTEGER;
  BEGIN
    IF r IS Ext THEN res := 1000 + r(Ext).b
    ELSIF r IS Base THEN res := r.a
    ELSE res := -1
    END ;
    RETURN res
  END CheckBase;

  PROCEDURE ForwardBase(VAR r: Base): INTEGER;
  BEGIN RETURN CheckBase(r)
  END ForwardBase;

  PROCEDURE CheckOuterInner(VAR o: Outer): INTEGER;
  BEGIN RETURN CheckBase(o.inner)
  END CheckOuterInner;

  PROCEDURE CheckArrVar(VAR a: BaseArr3): INTEGER;
  BEGIN RETURN CheckBase(a[0]) + CheckBase(a[1]) + CheckBase(a[2])
  END CheckArrVar;

  PROCEDURE CheckArrVal(a: BaseArr3): INTEGER;
    VAR t: Base;
  BEGIN
    t := a[0];
    RETURN CheckBase(t)
  END CheckArrVal;

  PROCEDURE TestCaseNoElse(k: INTEGER): INTEGER;
    VAR res: INTEGER;
  BEGIN
    CASE k OF
      -2147483647 - 1: res := 77
    | 1..3: res := 10 + k
    | 10, 20: res := 200
    END ;
    RETURN res
  END TestCaseNoElse;

BEGIN
  (* ==== OBERON-1: Record VAR param & p^ dynamic type-tag ==== *)
  NEW(pe); pe.a := 5; pe.b := 42;
  pb := pe;
  NEW(pb2); pb2.a := 13;

  (* p^ dynamic tag on VAR param, forwarded VAR param, IS, and type guard *)
  ASSERT(pb^ IS Base);
  ASSERT(pb^ IS Ext);
  ASSERT(~(pb2^ IS Ext));
  ASSERT(pb^(Ext).b = 42);
  ASSERT(CheckBase(pb^) = 1042);
  ASSERT(ForwardBase(pb^) = 1042);
  ASSERT(CheckBase(pb^(Ext)) = 1042);
  ASSERT(CheckBase(pb2^) = 13);

  (* Nested field inside VAR record param must use static Base TD *)
  oe.inner.a := 21; oe.x := 1; oe.y := 2;
  ASSERT(CheckOuterInner(oe) = 21);

  (* Nested field inside dereferenced heap record must use static Base TD *)
  NEW(poe); poe.inner.a := 33; poe.x := 4; poe.y := 5;
  po := poe;
  ASSERT(po^ IS OuterExt);
  ASSERT(CheckBase(po^.inner) = 33);

  (* Array of records passed to VAR param: a[0] must not read stack tag *)
  arr[0].a := 10; arr[1].a := 20; arr[2].a := 30;
  ASSERT(CheckArrVar(arr) = 60);
  ASSERT(CheckArrVal(arr) = 10);
  Out.String("oberon1=ok"); Out.Ln;

  (* ==== OBERON-2: SYSTEM.ADR arithmetic & SYSTEM pointer ops ==== *)
  adr := SYSTEM.ADR(arr[0]);
  adr2 := adr + SYSTEM.SIZE(Base);
  ASSERT(adr2 = SYSTEM.ADR(arr[1]));
  adr2 := SYSTEM.SIZE(Base) + adr;
  ASSERT(adr2 = SYSTEM.ADR(arr[1]));
  n := SYSTEM.VAL(INTEGER, adr2 - adr);
  ASSERT(n = SYSTEM.SIZE(Base));
  SYSTEM.PUT(pb2, 99);
  SYSTEM.GET(pb2, n);
  ASSERT(n = 99);
  ASSERT(SYSTEM.BIT(pb2, 0));
  Out.String("oberon2=ok"); Out.Ln;

  (* ==== OBERON-3: SYSTEM.VAL cross-width/class & BYTE masking ==== *)
  (* Constant BYTE masking *)
  ASSERT(SYSTEM.VAL(BYTE, 300) = 44);
  ASSERT(SYSTEM.VAL(BYTE, -1) = 255);
  ASSERT(SYSTEM.VAL(BYTE, 0) = 0);
  ASSERT(SYSTEM.VAL(CHAR, 321) = "A");
  ASSERT(SYSTEM.VAL(BOOLEAN, 256) = FALSE);
  ASSERT(SYSTEM.VAL(BOOLEAN, 257) = TRUE);

  (* Runtime BYTE masking *)
  n := 300;
  ASSERT(SYSTEM.VAL(BYTE, n) = 44);
  n := -1;
  ASSERT(SYSTEM.VAL(BYTE, n) = 255);

  (* Runtime Real <-> Int/Set/Byte/Char/Bool/Addr/Ptr *)
  rf := 1.0; (* 3F800000H, low byte = 00H *)
  ASSERT(SYSTEM.VAL(INTEGER, rf) = 3F800000H);
  ASSERT(SYSTEM.VAL(BYTE, rf) = 0);
  ASSERT(SYSTEM.VAL(CHAR, rf) = 0X);
  ASSERT(~SYSTEM.VAL(BOOLEAN, rf));

  n := 3F800041H;
  rf := SYSTEM.VAL(REAL, n);
  ASSERT(SYSTEM.VAL(BYTE, rf) = 41H);
  ASSERT(SYSTEM.VAL(CHAR, rf) = "A");
  ASSERT(SYSTEM.VAL(BOOLEAN, rf));
  adr := SYSTEM.VAL(SYSTEM.ADDRESS, rf);
  ASSERT(SYSTEM.VAL(INTEGER, adr) = 3F800041H);
  ASSERT(SYSTEM.VAL(REAL, adr) = rf);

  (* Runtime Char/Bool <-> Real/Int/Set/Addr/Ptr *)
  ch := "A";
  ASSERT(SYSTEM.VAL(INTEGER, ch) = 65);
  ASSERT(SYSTEM.VAL(BYTE, ch) = 65);
  ASSERT(SYSTEM.VAL(BOOLEAN, ch));
  ASSERT(SYSTEM.VAL(INTEGER, SYSTEM.VAL(REAL, ch)) = 65);
  ASSERT(SYSTEM.VAL(INTEGER, SYSTEM.VAL(SYSTEM.ADDRESS, ch)) = 65);
  ASSERT(SYSTEM.VAL(INTEGER, SYSTEM.VAL(PBase, ch)) = 65);

  bl := TRUE;
  ASSERT(SYSTEM.VAL(INTEGER, bl) = 1);
  ASSERT(SYSTEM.VAL(BYTE, bl) = 1);
  ASSERT(SYSTEM.VAL(CHAR, bl) = 1X);
  ASSERT(SYSTEM.VAL(INTEGER, SYSTEM.VAL(REAL, bl)) = 1);
  ASSERT(SYSTEM.VAL(INTEGER, SYSTEM.VAL(SYSTEM.ADDRESS, bl)) = 1);

  (* Runtime Int -> Bool normalization (valid 0/1 for PIR br) *)
  n := 2;
  IF SYSTEM.VAL(BOOLEAN, n) THEN ok := TRUE ELSE ok := FALSE END ;
  ASSERT(ok);
  n := 256;
  IF SYSTEM.VAL(BOOLEAN, n) THEN ok := FALSE ELSE ok := TRUE END ;
  ASSERT(ok);

  (* Pointer / NIL <-> Int/Byte/Char/Bool/Real/Addr *)
  ASSERT(SYSTEM.VAL(INTEGER, NIL) = 0);
  ASSERT(SYSTEM.VAL(BYTE, NIL) = 0);
  ASSERT(SYSTEM.VAL(CHAR, NIL) = 0X);
  ASSERT(~SYSTEM.VAL(BOOLEAN, NIL));
  ASSERT(SYSTEM.VAL(INTEGER, SYSTEM.VAL(REAL, NIL)) = 0);

  adr := SYSTEM.VAL(SYSTEM.ADDRESS, pb);
  ASSERT(SYSTEM.VAL(PBase, adr) = pb);
  ASSERT(SYSTEM.VAL(BYTE, pb) = SYSTEM.VAL(BYTE, adr));
  ASSERT(SYSTEM.VAL(CHAR, pb) = SYSTEM.VAL(CHAR, adr));

  (* Aggregate <-> Scalar reinterpretation *)
  b4[0] := 78H; b4[1] := 56H; b4[2] := 34H; b4[3] := 12H;
  n := SYSTEM.VAL(INTEGER, b4);
  ASSERT((n MOD 256) = 78H);
  b4 := SYSTEM.VAL(Bytes4, 01020304H);
  ASSERT((b4[0] = 4) OR (b4[3] = 4));
  Out.String("oberon3=ok"); Out.Ln;

  (* ==== OBERON-5: Valid CASE without ELSE & INT_MIN label ==== *)
  ASSERT(TestCaseNoElse(-2147483647 - 1) = 77);
  ASSERT(TestCaseNoElse(2) = 12);
  ASSERT(TestCaseNoElse(20) = 200);
  Out.String("oberon5=ok"); Out.Ln;

  (* ==== OBERON-6: FOR loop wraparound at INT_MAX / INT_MIN / BYTE 255 & 0 ==== *)
  cnt := 0;
  FOR i := 2147483645 TO 2147483647 DO INC(cnt) END ;
  ASSERT(cnt = 3);

  cnt := 0;
  FOR i := 2147483640 TO 2147483647 BY 10 DO INC(cnt) END ;
  ASSERT(cnt = 1);

  cnt := 0;
  FOR i := -2147483646 TO -2147483647 - 1 BY -1 DO INC(cnt) END ;
  ASSERT(cnt = 3);

  cnt := 0;
  FOR i := -2147483640 TO -2147483647 - 1 BY -10 DO INC(cnt) END ;
  ASSERT(cnt = 1);

  cnt := 0;
  FOR i := 2147483647 TO -2147483647 - 1 BY -2147483647 DO INC(cnt) END ;
  ASSERT(cnt = 3);

  cnt := 0;
  FOR i := -2147483647 - 1 TO 2147483647 BY 2147483647 DO INC(cnt) END ;
  ASSERT(cnt = 3);

  cnt := 0; sum := 0;
  FOR by := 253 TO 255 DO INC(cnt); sum := sum + by END ;
  ASSERT((cnt = 3) & (sum = 762));

  cnt := 0; sum := 0;
  FOR by := 2 TO 0 BY -1 DO INC(cnt); sum := sum + by END ;
  ASSERT((cnt = 3) & (sum = 3));

  cnt := 0;
  FOR by := 250 TO 255 BY 10 DO INC(cnt) END ;
  ASSERT(cnt = 1);

  cnt := 0;
  FOR by := 253 TO 300 DO INC(cnt) END ;
  ASSERT(cnt = 3);

  cnt := 0;
  FOR i := 2147483647 TO 2147483646 DO INC(cnt) END ;
  ASSERT(cnt = 0);
  Out.String("oberon6=ok"); Out.Ln;

  (* ==== OBERON-8: INT_MIN & SET/Singleton/INCL/EXCL/IN shift guards ==== *)
  n := -2147483647 - 1;
  ASSERT(n < 0);
  ASSERT(n + 1 = -2147483647);

  idx := 32;
  st := {idx};
  ASSERT(st = {});
  idx := -1;
  st := {idx};
  ASSERT(st = {});
  idx := 31;
  st := {idx};
  ASSERT(31 IN st);

  lo := 0; hi := 32;
  st := {lo .. hi};
  ASSERT(st = {});
  lo := -1; hi := 5;
  st := {lo .. hi};
  ASSERT(st = {});
  lo := 32; hi := 35;
  st := {lo .. hi};
  ASSERT(st = {});
  lo := 5; hi := 2;
  st := {lo .. hi};
  ASSERT(st = {});
  lo := 0; hi := 31;
  st := {lo .. hi};
  ASSERT((0 IN st) & (31 IN st));

  idx := 32;
  ASSERT(~(idx IN st));
  idx := -1;
  ASSERT(~(idx IN st));

  st := {0, 31};
  idx := 32; INCL(st, idx);
  idx := -1; INCL(st, idx);
  ASSERT(st = {0, 31});
  idx := 32; EXCL(st, idx);
  idx := -1; EXCL(st, idx);
  ASSERT(st = {0, 31});
  idx := 5; INCL(st, idx);
  ASSERT(st = {0, 5, 31});
  EXCL(st, idx);
  ASSERT(st = {0, 31});
  Out.String("oberon8=ok"); Out.Ln
END Test09.
