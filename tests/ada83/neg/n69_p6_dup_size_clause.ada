-- W9.5: Duplicate 'Size representation clause is illegal (LRM 13.1(5)).
procedure N69_P6_Dup_Size_Clause is
   type T is range 1 .. 10;
   for T'Size use 8;
   for T'Size use 16;
begin
   null;
end N69_P6_Dup_Size_Clause;
