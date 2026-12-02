-- RM 4.6(5), 5.2(5): Untagged value conversion is not a variable (cannot be LHS of assignment)
procedure Neg_80_Untagged_Conv_Lhs is
   X : Integer := 1;
   type My_Int is new Integer;
begin
   My_Int (X) := 2;
end Neg_80_Untagged_Conv_Lhs;
