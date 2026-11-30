-- [M8] Type representation clause must be rejected on a generic formal type (LRM 13.1(2)).
procedure N81_R2_Rep_Generic_Formal is
   generic
      type T is (<>);
   package G is
      for T'Size use 16;
   end G;
begin
   null;
end N81_R2_Rep_Generic_Formal;
