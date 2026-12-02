-- Neg 08: Overlapping case choices (RM 5.4(9))
procedure Neg_08_Case_Overlap is
   X : Integer := 5;
   Y : Integer := 0;
begin
   case X is
      when 1 .. 5 => Y := 1;
      when 5 .. 10 => Y := 2;
      when others => Y := 3;
   end case;
end Neg_08_Case_Overlap;
