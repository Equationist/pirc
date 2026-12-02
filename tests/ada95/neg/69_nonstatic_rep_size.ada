-- Neg 69: Non-static expression in 'Size attribute definition clause (RM 13.3(49))
procedure Neg_69_Nonstatic_Rep_Size is
   N : Integer := 16;
   type Small is range 0 .. 15;
   for Small'Size use N;
begin
   null;
end Neg_69_Nonstatic_Rep_Size;
