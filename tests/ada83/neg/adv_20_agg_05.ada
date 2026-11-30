-- Adversarial regression: 04_3_aggregates / AGG-05
procedure Repro5 is
   N : Integer := 3;
   type Arr is array (Integer range <>) of Integer;
   type R is record
      A : Arr (1 .. 2);
      B : Arr (1 .. N);
   end record;
   X : R := (A | B => (1 => 10, others => 20));
begin
   null;
end Repro5;
