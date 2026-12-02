package body Geometry.Scaled is
   function Scale (P : Point; Factor : Integer) return Point is
   begin
      return (X => P.X * Factor, Y => P.Y * Factor);
   end Scale;
end Geometry.Scaled;
