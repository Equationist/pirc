-- Adversarial regression: 06_1_3_subp_decls / 06_1_3-BUG-05
procedure Bug05 is
   function F (A : Integer; B : Integer) return Integer;
   procedure P (X : Integer := F (A => 1, B => 2));
   function F (A : Integer; B : Integer) return Integer is
   begin
      return A * 10 + B;
   end F;
   procedure P (X : Integer := F (B => 1, A => 2)) is
   begin
      null;
   end P;
begin
   P;
end Bug05;
