-- A83-04-01 / A83-13-05: string literal attribute prefix must produce clean error (no ICE)
procedure Audit_Diana_04_01_Str is
   N1 : Integer := "abc"'Length;
   N2 : Integer := "abc"'Size;
begin
   null;
end Audit_Diana_04_01_Str;
