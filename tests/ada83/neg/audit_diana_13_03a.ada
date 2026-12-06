-- A83-13-03(A): reading out parameter in address clause (RM83 6.2(5))
with System;
procedure Audit_Diana_13_03a is
   procedure P1 (X : out System.Address) is
      V : Integer;
      for V use at X;
   begin
      X := V'Address;
   end P1;
begin
   null;
end Audit_Diana_13_03a;
