-- A83-13-10(E): pragma Suppress inside statement sequence (RM83 11.7(2))
procedure Audit_Diana_13_10e is
begin
   pragma Suppress (Range_Check);
   null;
end Audit_Diana_13_10e;
