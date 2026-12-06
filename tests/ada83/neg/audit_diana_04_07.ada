-- A83-04-07: enum literal for 'Address and character literal for 'Size (RM83 13.7.2(2),(4))
with System;
procedure Audit_Diana_04_07 is
   A : System.Address := True'Address;
   N : Integer := 'a''Size;
begin
   null;
end Audit_Diana_04_07;
