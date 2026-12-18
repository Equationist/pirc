MODULE Circles;
  IMPORT Shapes;

  TYPE
    Circle* = POINTER TO CircleDesc;
    CircleDesc* = RECORD (Shapes.ShapeDesc)
      radius*: INTEGER
    END ;

  PROCEDURE Make*(id, r: INTEGER): Circle;
    VAR c: Circle;
  BEGIN
    NEW(c);
    Shapes.Register(c, id);
    c.radius := r;
    RETURN c
  END Make;

  PROCEDURE Area3*(s: Shapes.Shape): INTEGER;
    VAR res: INTEGER;
  BEGIN
    IF s IS Circle THEN
      res := 3 * s(Circle).radius * s(Circle).radius
    ELSE
      res := 0
    END ;
    RETURN res
  END Area3;

END Circles.
