-- Neg 13: Type mismatch in assignment (RM 5.2)
procedure Neg_13_Type_Mismatch is
   X : Integer := 1;
   B : Boolean := True;
begin
   X := B;
end Neg_13_Type_Mismatch;
