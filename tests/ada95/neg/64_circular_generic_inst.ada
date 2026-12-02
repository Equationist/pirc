-- Neg 64: Circular/recursive generic instantiation (RM 12.3)
procedure Neg_64_Circular_Generic_Inst is
   generic
   package G is
      package Self is new G;
   end G;
begin
   null;
end Neg_64_Circular_Generic_Inst;
