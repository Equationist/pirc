-- Neg 43: Subprogram renaming parameter mode mismatch (RM 8.5.4(6))
procedure Neg_43_Subp_Renaming_Mode is
   procedure Orig (X : in out Integer) is
   begin
      X := X + 1;
   end Orig;
   procedure Bad_Alias (X : in Integer) renames Orig;
begin
   null;
end Neg_43_Subp_Renaming_Mode;
