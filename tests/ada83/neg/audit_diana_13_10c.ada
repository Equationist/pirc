-- A83-13-10(C): pragma Shared in package body for spec variable (RM83 9.11(9))
procedure Audit_Diana_13_10c is
   package P is
      X : Integer := 0;
      procedure Dummy;
   end P;
   package body P is
      pragma Shared (X);
      procedure Dummy is begin null; end Dummy;
   end P;
begin
   null;
end Audit_Diana_13_10c;
