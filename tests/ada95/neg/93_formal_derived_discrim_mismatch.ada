-- RM 12.5.1(7): Formal derived type with known discriminants must match ancestor discriminants
procedure Neg_93_Formal_Derived_Discrim_Mismatch is
   type Base (D : Integer) is record
      X : Integer := D;
   end record;

   generic
      type Bad (A : Boolean) is new Base; -- ERROR: RM 12.5.1(7)
   package G is
   end G;
begin
   null;
end Neg_93_Formal_Derived_Discrim_Mismatch;
