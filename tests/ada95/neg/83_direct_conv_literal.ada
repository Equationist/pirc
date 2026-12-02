-- RM 4.6(6): Operand of a type conversion cannot be a string literal directly
procedure Neg_83_Direct_Conv_Literal is
   S : constant String := String ("abc");
begin
   null;
end Neg_83_Direct_Conv_Literal;
