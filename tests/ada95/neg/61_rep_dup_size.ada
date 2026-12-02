-- Neg 61: Duplicate 'Size representation clause (RM 13.1(10))
procedure Neg_61_Rep_Dup_Size is
   type Small is range 0 .. 15;
   for Small'Size use 8;
   for Small'Size use 8;
begin
   null;
end Neg_61_Rep_Dup_Size;
