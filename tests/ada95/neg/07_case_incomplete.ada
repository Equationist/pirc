-- Neg 07: Missing case alternative on static discrete subtype (RM 5.4(7))
procedure Neg_07_Case_Incomplete is
   type Dir is (North, South, East, West);
   D : Dir := North;
   X : Integer := 0;
begin
   case D is
      when North => X := 1;
      when South => X := 2;
      when East  => X := 3;
   end case;
end Neg_07_Case_Incomplete;
