-- Neg 38: Generic formal subprogram parameter mode mismatch (RM 12.6(6))
procedure Neg_38_Generic_Formal_Subp_Mode is
   generic
      with procedure Op (X : in out Integer);
   package G is
      V : Integer := 0;
   end G;

   procedure Read_Only (X : in Integer) is
   begin
      null;
   end Read_Only;

   package Inst is new G (Read_Only);
begin
   null;
end Neg_38_Generic_Formal_Subp_Mode;
