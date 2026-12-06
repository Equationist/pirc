-- A83-13-10(B): pragma Pack after forcing occurrence (RM83 13.1(6))
procedure Audit_Diana_13_10b is
   type B is array (1 .. 8) of Boolean;
   V : B := (others => False);
   pragma Pack (B);
begin
   null;
end Audit_Diana_13_10b;
