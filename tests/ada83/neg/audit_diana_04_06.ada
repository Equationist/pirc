-- A83-04-06: named number is not an object, illegal for 'Size and 'Address (RM83 3.2(2), 13.7.2)
with System;
procedure Audit_Diana_04_06 is
   K : constant := 5;
   N : Integer := K'Size;
   A : System.Address := K'Address;
begin
   null;
end Audit_Diana_04_06;
