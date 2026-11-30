-- Adversarial regression: 08_1_4_visibility_use / vis-02
procedure T01b_Rec_Comp_Silent is
   A : constant Integer := 10;
   type R is record
      A : Integer := 1;
      B : Integer := A;
   end record;
   V : R := (A => 1, B => 2);
begin
   null;
end T01b_Rec_Comp_Silent;
