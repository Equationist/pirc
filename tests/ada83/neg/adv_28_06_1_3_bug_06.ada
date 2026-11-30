-- Adversarial regression: 06_1_3_subp_decls / 06_1_3-BUG-06
procedure Bug06 is
   procedure P1 (X : Integer := 1 + 2);
   procedure P1 (X : Integer := "+" (1, 2)) is
   begin
      null;
   end P1;
   procedure P2 (X : in Integer);
   procedure P2 (X : Integer) is
   begin
      null;
   end P2;
begin
   P1;
   P2 (1);
end Bug06;
