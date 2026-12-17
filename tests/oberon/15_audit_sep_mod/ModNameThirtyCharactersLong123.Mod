MODULE ModNameThirtyCharactersLong123;
  CONST Tag* = 30;
  TYPE Rec* = RECORD v*: INTEGER END ;
  PROCEDURE Add*(VAR r: Rec; d: INTEGER): INTEGER;
  BEGIN INC(r.v, d); RETURN r.v
  END Add;
END ModNameThirtyCharactersLong123.
