-- Neg 58: pragma Elaborate names unit not in with clause (RM 10.2.1(25))
pragma Elaborate (Ada.Text_IO);
procedure Neg_58_Pragma_Elaborate_Unwithed is
begin
   null;
end Neg_58_Pragma_Elaborate_Unwithed;
