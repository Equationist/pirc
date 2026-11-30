-- Adversarial regression: 08_5_7_renaming_overload / ADV-8.5-04
with System;
procedure Min4_Addr_Ren is
   X : Integer := 1;
   Y : Integer := 2;
   R : Integer renames X;
   for R use at Y'Address;
   package P1 is A : Integer := 1; end P1;
   package P2 renames P1;
   for P2 use at Y'Address;
begin
   null;
end Min4_Addr_Ren;
