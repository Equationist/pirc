-- A83-13-07: duplicate address clause on task type (RM83 13.1(5), 13.5(2))
with System;
procedure Audit_Diana_13_07 is
   V : Integer;
   task type T;
   for T use at V'Address;
   for T use at V'Address;
   task body T is begin null; end T;
begin
   null;
end Audit_Diana_13_07;
