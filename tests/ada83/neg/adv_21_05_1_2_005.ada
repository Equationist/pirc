-- Adversarial regression: 05_1_2_assign / 05_1_2_005
procedure Bug5_Conv_Prefix_Lhs is
   type Rec is record F : Integer; end record;
   type P1 is access Rec;
   type P2 is new P1;
   X : P1 := new Rec'(F => 1);
begin
   P2 (X).all := (F => 2);
   P2 (X).F := 3;
end Bug5_Conv_Prefix_Lhs;
