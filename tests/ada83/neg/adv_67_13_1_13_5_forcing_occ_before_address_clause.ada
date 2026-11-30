-- Adversarial regression: 13_6_10_sys_unchecked / 13_1_13_5_forcing_occ_before_address_clause
with System; use System;
with Text_IO;
procedure Bug7_Forcing_Occ_Addr is
   X : Integer := 20;
   Z : Integer := X;
   Y : Integer := 10;
   for X use at Y'Address;
begin
   Text_IO.Put_Line ("Z=" & Integer'Image (Z));
end Bug7_Forcing_Occ_Addr;
