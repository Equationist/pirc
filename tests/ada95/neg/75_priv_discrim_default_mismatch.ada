-- RM 7.3(12): Private type discriminant defaults must fully conform with full type
procedure Neg_75_Priv_Discrim_Default_Mismatch is
   package P is
      type T (D : Integer := 1) is private;
   private
      type T (D : Integer := 2) is record
         X : Integer := D;
      end record;
   end P;
begin
   null;
end Neg_75_Priv_Discrim_Default_Mismatch;
