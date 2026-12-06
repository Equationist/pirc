-- A83-13-10(A): pragma Pack in package body for spec type (RM83 13.1(3))
procedure Audit_Diana_13_10a is
   package P is
      type A is array (1 .. 8) of Boolean;
      procedure Dummy;
   end P;
   package body P is
      pragma Pack (A);
      procedure Dummy is begin null; end Dummy;
   end P;
begin
   null;
end Audit_Diana_13_10a;
