-- Adversarial regression: 03_7_records_discrim / 03_7-06
procedure B6 is
   type A is array (Positive range <>) of Integer;
   type R1 (D : Integer := 1) is record
      X : A (1 .. D + 1);
      Y : A (1 .. (D));
   end record;
   type R2 (D : Integer := 5) is record
      Z : Integer range 1 .. D;
   end record;
begin
   null;
end B6;
