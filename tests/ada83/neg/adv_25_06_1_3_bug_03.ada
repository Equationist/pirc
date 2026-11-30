-- Adversarial regression: 06_1_3_subp_decls / 06_1_3-BUG-03
procedure Bug03 is
   type Arr is array (1 .. 2) of Integer;
   procedure P1 (A : Arr := (1, 2));
   procedure P1 (A : Arr := (99, 100)) is
   begin
      null;
   end P1;
   procedure P2 (X : Integer := Integer'First);
   procedure P2 (X : Integer := Integer'Last) is
   begin
      null;
   end P2;
   procedure P3 (B : Boolean := True and then False);
   procedure P3 (B : Boolean := True or else False) is
   begin
      null;
   end P3;
begin
   P1;
   P2;
   P3;
end Bug03;
