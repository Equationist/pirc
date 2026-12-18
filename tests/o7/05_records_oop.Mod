MODULE Test05;
  IMPORT Out;

  TYPE
    Shape = POINTER TO ShapeDesc;
    ShapeDesc = RECORD
      id: INTEGER
    END ;

    Circle = POINTER TO CircleDesc;
    CircleDesc = RECORD (ShapeDesc)
      r: INTEGER
    END ;

    Rect = POINTER TO RectDesc;
    RectDesc = RECORD (ShapeDesc)
      w, h: INTEGER
    END ;

    Square = POINTER TO SquareDesc;
    SquareDesc = RECORD (RectDesc)
      tag: INTEGER
    END ;

  VAR
    s1, s2, s3: Shape;
    c: Circle;
    q: Square;
    rBase: ShapeDesc;
    rExt: CircleDesc;

  PROCEDURE DescribePtr(s: Shape): INTEGER;
    VAR res: INTEGER;
  BEGIN
    CASE s OF
      Circle: res := s.id * 100 + s.r
    | Square: res := s.id * 100 + s.w * s.h + s.tag
    | Rect:   res := s.id * 100 + s.w * s.h
    END ;
    RETURN res
  END DescribePtr;

  PROCEDURE CheckVarRec(VAR r: ShapeDesc): INTEGER;
    VAR res: INTEGER;
  BEGIN
    IF r IS CircleDesc THEN res := r(CircleDesc).r + 1000
    ELSIF r IS RectDesc THEN res := r(RectDesc).w * r(RectDesc).h + 2000
    ELSE res := r.id
    END ;
    RETURN res
  END CheckVarRec;

BEGIN
  NEW(c); c.id := 1; c.r := 7;
  NEW(q); q.id := 2; q.w := 5; q.h := 5; q.tag := 3;
  s1 := c; s2 := q;
  NEW(s3); s3.id := 9;

  ASSERT(s1 IS Circle);
  ASSERT(~(s1 IS Rect));
  ASSERT(s2 IS Rect);
  ASSERT(s2 IS Square);
  ASSERT(~(s3 IS Circle));

  Out.String("ptr_case=");
  Out.Int(DescribePtr(s1), 0); Out.Char(",");
  Out.Int(DescribePtr(s2), 0); Out.Ln;

  Out.String("guard="); Out.Int(s1(Circle).r, 0);
  Out.Char(","); Out.Int(s2(Rect).w, 0); Out.Ln;

  Out.String("var_rec=");
  Out.Int(CheckVarRec(c^), 0); Out.Char(",");
  Out.Int(CheckVarRec(q^), 0); Out.Char(",");
  Out.Int(CheckVarRec(s3^), 0); Out.Ln;

  (* Record projection assignment *)
  rExt.id := 77; rExt.r := 99;
  rBase := rExt;
  Out.String("proj="); Out.Int(rBase.id, 0); Out.Ln
END Test05.
