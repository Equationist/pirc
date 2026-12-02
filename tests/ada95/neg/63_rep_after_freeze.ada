-- Neg 63: Representation clause after type is frozen (RM 13.1(9))
procedure Neg_63_Rep_After_Freeze is
   type Small is range 0 .. 15;
   X : Small := 0;
   for Small'Size use 8;
begin
   null;
end Neg_63_Rep_After_Freeze;
