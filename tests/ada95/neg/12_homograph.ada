-- Neg 12: Homograph declaration collision in same scope (RM 8.3)
procedure Neg_12_Homograph is
   X : Integer := 1;
   X : Integer := 2;
begin
   null;
end Neg_12_Homograph;
