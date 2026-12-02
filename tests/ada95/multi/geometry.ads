package Geometry is
   type Point is tagged private;
   function Make (X, Y : Integer) return Point;
   function Sum (P : Point) return Integer;
   function "+" (A, B : Point) return Point;
private
   type Point is tagged record
      X : Integer := 0;
      Y : Integer := 0;
   end record;
end Geometry;
