-- Adversarial regression: 13_6_10_sys_unchecked / 13_1_13_5_duplicate_address_clause
with System; use System;
procedure Bug6_Dup_Addr_Clause is
   Y1 : Integer := 10;
   Y2 : Integer := 20;
   X  : Integer;
   for X use at Y1'Address;
   for X use at Y2'Address;
begin
   null;
end Bug6_Dup_Addr_Clause;
