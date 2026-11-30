-- Adversarial regression: 04_3_aggregates / AGG-03
procedure Repro3 is
   type Arr is array (Integer range <>) of Integer;
   A : Arr (1 .. 3) := (1 .. 0 => 5, 1 .. 3 => 6);
   B : Arr (1 .. 2) := (1 .. 0 | 1 .. 2 => 5);
   C : Arr (1 .. 3) := (5 .. 3 => 1, others => 2);
begin
   null;
end Repro3;
