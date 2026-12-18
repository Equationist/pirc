MODULE Test06;
  IMPORT SYSTEM, Out;

  TYPE
    Node = POINTER TO NodeDesc;
    NodeDesc = RECORD
      val: INTEGER;
      next: Node
    END ;

    BinOp = PROCEDURE (a, b: INTEGER): INTEGER;

  VAR
    head, cur, p: Node;
    i, sum, x, y: INTEGER;
    adr: SYSTEM.ADDRESS;
    src, dst: ARRAY 4 OF INTEGER;
    fn: BinOp;

  PROCEDURE Add(a, b: INTEGER): INTEGER;
  BEGIN RETURN a + b
  END Add;

  PROCEDURE Mul(a, b: INTEGER): INTEGER;
  BEGIN RETURN a * b
  END Mul;

  PROCEDURE Apply(op: BinOp; a, b: INTEGER): INTEGER;
  BEGIN RETURN op(a, b)
  END Apply;

  PROCEDURE Fact(n: INTEGER): INTEGER;
    PROCEDURE Inner(k, acc: INTEGER): INTEGER;
      VAR res: INTEGER;
    BEGIN
      IF k <= 1 THEN res := acc ELSE res := Inner(k - 1, acc * k) END ;
      RETURN res
    END Inner;
  BEGIN RETURN Inner(n, 1)
  END Fact;

BEGIN
  (* Linked list *)
  head := NIL;
  FOR i := 5 TO 1 BY -1 DO
    NEW(p); p.val := i * 10; p.next := head; head := p
  END ;
  sum := 0; cur := head;
  Out.String("list=");
  WHILE cur # NIL DO
    IF cur # head THEN Out.Char(",") END ;
    Out.Int(cur.val, 0);
    sum := sum + cur.val;
    cur := cur.next
  END ;
  Out.String(" sum="); Out.Int(sum, 0); Out.Ln;

  (* Nested recursion & procedure variables *)
  Out.String("fact="); Out.Int(Fact(6), 0);
  fn := Add; Out.String(" add="); Out.Int(Apply(fn, 19, 23), 0);
  fn := Mul; Out.String(" mul="); Out.Int(Apply(fn, 6, 7), 0); Out.Ln;

  (* SYSTEM.ADR, GET, PUT, COPY, SIZE, BIT *)
  x := 12345; y := 0;
  adr := SYSTEM.ADR(x);
  SYSTEM.GET(adr, y);
  SYSTEM.PUT(SYSTEM.ADR(x), 67890);
  Out.String("get="); Out.Int(y, 0); Out.String(" put="); Out.Int(x, 0);
  Out.String(" sz="); Out.Int(SYSTEM.SIZE(INTEGER), 0);
  IF SYSTEM.BIT(SYSTEM.ADR(y), 0) THEN Out.String(" bit0=1") ELSE Out.String(" bit0=0") END ;
  Out.Ln;

  FOR i := 0 TO 3 DO src[i] := (i + 1) * 11; dst[i] := 0 END ;
  SYSTEM.COPY(SYSTEM.ADR(src[0]), SYSTEM.ADR(dst[0]), 4);
  Out.String("copy="); Out.Int(dst[0] + dst[1] + dst[2] + dst[3], 0); Out.Ln
END Test06.
