-- Adversarial regression: 03_8_access / 03_8-BUG-05
procedure Bug05_Reconstrain is
   type Arr is array (Integer range <>) of Integer;
   subtype Arr5 is Arr (1 .. 5);
   type PA is access Arr5;
   subtype SA is PA (1 .. 5);

   type Rec (D : Integer) is record
      X : Integer;
   end record;
   subtype Rec1 is Rec (1);
   type PR is access Rec1;
   subtype SR is PR (2);
begin
   null;
end Bug05_Reconstrain;
