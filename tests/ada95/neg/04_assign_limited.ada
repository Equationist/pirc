-- Neg 04: Assignment to limited type (RM 5.2(4))
procedure Neg_04_Assign_Limited is
   type Lim is limited record
      X : Integer := 0;
   end record;
   A, B : Lim;
begin
   A := B;
end Neg_04_Assign_Limited;
