-- [M9] Enumeration rep clause must be rejected after composite record rep clause (LRM 13.1(6)).
procedure N82_R2_Enum_Rep_After_Rec_Rep is
   type Color is (Red, Green, Blue);
   type Rec is record
      C : Color;
   end record;
   for Rec use record
      C at 0 range 0 .. 7;
   end record;
   for Color use (Red => 10, Green => 20, Blue => 30);
begin
   null;
end N82_R2_Enum_Rep_After_Rec_Rep;
