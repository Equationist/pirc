-- W9.4: Non-type prefix for 'Succ / 'Range and range as generic formal object actual.
procedure N67_P6_Pkg_Attr_No_Quit is
   package Pkg is end Pkg;
   generic
      X : Integer;
   package G is end G;
   function F (X : Integer) return Integer renames Pkg'Succ;
   type T is array (Pkg'Range) of Integer;
   package I is new G (1 .. 5);
begin
   null;
end N67_P6_Pkg_Attr_No_Quit;
