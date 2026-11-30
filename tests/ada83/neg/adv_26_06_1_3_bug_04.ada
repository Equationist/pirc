-- Adversarial regression: 06_1_3_subp_decls / 06_1_3-BUG-04
procedure Bug04 is
   type Rec is record F : Integer; end record;
   R1 : Rec := (F => 10);
   R2 : Rec := (F => 99);
   procedure P (X : Integer := R1.F);
   procedure P (X : Integer := R2.F) is
   begin
      null;
   end P;
begin
   P;
end Bug04;
