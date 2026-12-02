-- Neg 35: Formal constrained array index cannot have explicit range constraint (RM 12.5.3(2))
procedure Neg_35_Generic_Formal_Arr_Range is
   generic
      type A is array (1 .. 10) of Integer;
   package G is
      V : Integer := 0;
   end G;
begin
   null;
end Neg_35_Generic_Formal_Arr_Range;
