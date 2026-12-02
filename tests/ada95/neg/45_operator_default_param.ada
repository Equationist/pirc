-- Neg 45: Default expression not allowed on operator parameter (RM 6.6(4))
procedure Neg_45_Operator_Default_Param is
   type T is new Integer;
   function "+" (L : T; R : T := 1) return T is
   begin
      return T (Integer (L) + Integer (R));
   end "+";
begin
   null;
end Neg_45_Operator_Default_Param;
