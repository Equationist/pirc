MODULE Shapes;
  TYPE
    Shape* = POINTER TO ShapeDesc;
    ShapeDesc* = RECORD
      id*: INTEGER
    END ;

  VAR count*: INTEGER;

  PROCEDURE Register*(s: Shape; id: INTEGER);
  BEGIN
    INC(count);
    s.id := id
  END Register;

BEGIN count := 100
END Shapes.
