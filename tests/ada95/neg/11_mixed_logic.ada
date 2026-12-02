-- Neg 11: Mixing logical operators without parentheses (RM 4.4)
procedure Neg_11_Mixed_Logic is
   A, B, C : Boolean := True;
   R : Boolean;
begin
   R := A and B or C;
end Neg_11_Mixed_Logic;
