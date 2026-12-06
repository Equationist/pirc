-- A83-13-04: non-object prefixes (enum literal, char literal, named number) for 'Size/'Address
with System;
procedure Audit_Diana_13_04 is
   type E is (EA, EB);
   N : constant := 5;
   X1 : Integer := 'a''Size;
   X2 : Integer := N'Size;
   X3 : System.Address := EA'Address;
begin
   null;
end Audit_Diana_13_04;
