-- Neg 34: Generic formal "/=" operator returning Boolean is illegal (RM 6.6(6), bc1303a)
procedure Neg_34_Generic_Formal_Neq_Bool is
   generic
      type T is private;
      with function "/=" (L, R : T) return Boolean;
   package G is
      V : Integer := 0;
   end G;
begin
   null;
end Neg_34_Generic_Formal_Neq_Bool;
