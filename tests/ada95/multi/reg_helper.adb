function Reg_Helper (N : Integer) return Integer is
   Imported_Val : Integer;
   pragma Import (C, Imported_Val, "reg_exported_var");
begin
   return N * 3 + Imported_Val;
end Reg_Helper;
