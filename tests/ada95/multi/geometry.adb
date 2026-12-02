package body Geometry is
   function Make (X, Y : Integer) return Point is
   begin
      return (X => X, Y => Y);
   end Make;

   function Sum (P : Point) return Integer is
   begin
      return P.X + P.Y;
   end Sum;

   function "+" (A, B : Point) return Point is
   begin
      return (X => A.X + B.X, Y => A.Y + B.Y);
   end "+";
end Geometry;
