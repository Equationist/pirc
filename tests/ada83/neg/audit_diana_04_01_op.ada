-- A83-04-01: overloaded bare operator symbol attribute prefix must produce clean error (no ICE)
with System;
procedure Audit_Diana_04_01_Op is
   type Color is (Red, Green, Blue);
   A : System.Address;
   function "abs" (X : Color) return Color is begin return X; end "abs";
begin
   A := "abs"'Address;
end Audit_Diana_04_01_Op;
