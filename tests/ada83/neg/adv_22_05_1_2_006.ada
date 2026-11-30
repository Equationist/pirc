-- Adversarial regression: 05_1_2_assign / 05_1_2_006
procedure Bug6_Uncon_Others_Lhs is
   type Int_Arr is array (Positive range <>) of Integer;
   V  : Int_Arr (1 .. 5) := (1, 2, 3, 4, 5);
   Lo : Integer := 2;
   Hi : Integer := 4;
   procedure P (X : in out Int_Arr) is
   begin
      X := (others => 0);
      X := (1, 2, others => 3);
   end P;
begin
   P (V);
   V (Lo .. Hi) := (10, others => 20);
end Bug6_Uncon_Others_Lhs;
