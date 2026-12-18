MODULE SepA;
  CONST
    Msg* = "hello";

  TYPE
    Base* = RECORD
      id*: INTEGER
    END ;

    T1* = RECORD
      x*: INTEGER
    END ;

    Hidden = RECORD (Base)
      secret: INTEGER
    END ;

    Box* = RECORD
      h*: POINTER TO RECORD (Base) tag*: INTEGER END ;
      oh*: POINTER TO Hidden
    END ;

  VAR
    p*, q*: POINTER TO RECORD k*: INTEGER END ;

BEGIN
  NEW(p); p.k := 55; q := p
END SepA.
