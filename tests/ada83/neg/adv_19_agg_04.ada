-- Adversarial regression: 04_3_aggregates / AGG-04
procedure Repro4 is
   type UArr is array (Positive range <>) of Integer;
   N : Integer := 3;
   subtype DArr is UArr (1 .. N);
   type Rec is record
      B : DArr;
   end record;
   A : DArr := DArr'(10, others => 20);
   R : Rec := (B => (10, others => 20));
   S : UArr (1 .. 5) := (others => 0);
begin
   S (1 .. N) := (10, others => 20);
end Repro4;
