-- Neg 36: Generic actual array component subtype mismatch (RM 12.5.3(5,7))
procedure Neg_36_Generic_Formal_Arr_Mismatch is
   generic
      type Elem is private;
      type Arr is array (Integer range <>) of Elem;
   package G is
      V : Integer := 0;
   end G;

   type Float_Arr is array (Integer range <>) of Float;
   package Bad is new G (Integer, Float_Arr);
begin
   null;
end Neg_36_Generic_Formal_Arr_Mismatch;
