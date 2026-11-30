-- Adversarial regression: 05_3_4_if_case / 05_3_4_BUG_01
with Text_IO; use Text_IO;
procedure Bug1 is
   package P is
      type T is private;
      C : constant T;
      procedure Check (X : T);
   private
      type T is range 1 .. 10;
      C : constant T := 7;
   end P;
   package body P is
      procedure Check (X : T) is
      begin
         case X is
            when 1 .. 5 => Put_Line ("LOW");
         end case;
      end Check;
   end P;
begin
   P.Check (P.C);
   Put_Line ("DONE");
end Bug1;
