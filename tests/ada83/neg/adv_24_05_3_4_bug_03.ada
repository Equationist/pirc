-- Adversarial regression: 05_3_4_if_case / 05_3_4_BUG_03
with Text_IO; use Text_IO;
procedure Bug3 is
   subtype Small is Integer range 1 .. 5;
   X : Integer := 7;
begin
   case X is
      when Small range 1 .. 10 => Put_Line ("MATCHED_7");
      when others => Put_Line ("OTHERS");
   end case;
end Bug3;
