-- [M6] Enumeration representation clause must be rejected on non-enumeration types.
procedure N79_R2_Enum_Rep_Non_Enum is
   type I is new Integer;
   for I use (10, 20);
begin
   null;
end N79_R2_Enum_Rep_Non_Enum;
