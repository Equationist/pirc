-- A83-13-10(D): pragma Priority inside package specification (RM83 9.8(1))
procedure Audit_Diana_13_10d is
   package P is
      pragma Priority (5);
   end P;
begin
   null;
end Audit_Diana_13_10d;
