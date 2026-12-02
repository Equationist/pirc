-- Neg 28: Duplicate statement labels in same declarative region (RM 5.1(12), b83a01a)
procedure Neg_28_Dup_Sibling_Labels is
   X : Integer := 0;
begin
   <<Here>>
   X := X + 1;
   <<Here>>
   X := X + 2;
end Neg_28_Dup_Sibling_Labels;
