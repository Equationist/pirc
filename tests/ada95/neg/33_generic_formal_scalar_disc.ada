-- Neg 33: Generic formal scalar type cannot have discriminants (RM 12.5(2), bc1201a)
procedure Neg_33_Generic_Formal_Scalar_Disc is
   generic
      type T (D : Integer) is (<>);
   package G is
      V : Integer := 0;
   end G;
begin
   null;
end Neg_33_Generic_Formal_Scalar_Disc;
