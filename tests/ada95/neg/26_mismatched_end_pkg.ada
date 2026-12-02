-- Neg 26: Mismatched end name on package (RM 7.1(3), b71001a)
procedure Neg_26_Mismatched_End_Pkg is
   package P is
      X : Integer := 0;
   end Q;
begin
   null;
end Neg_26_Mismatched_End_Pkg;
