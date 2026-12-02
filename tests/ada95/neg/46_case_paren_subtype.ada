-- Neg 46: Parenthesized case expression uses base subtype (RM 5.4(7))
procedure Neg_46_Case_Paren_Subtype is
   subtype Small is Integer range 1 .. 3;
   X : Small := 1;
begin
   case (X) is
      when 1 => null;
      when 2 => null;
      when 3 => null;
   end case;
end Neg_46_Case_Paren_Subtype;
