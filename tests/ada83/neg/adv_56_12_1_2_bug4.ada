-- Adversarial regression: 12_1_2_generic_decls / 12_1_2_bug4
with Text_IO; use Text_IO;
procedure Bug4 is
   procedure Real_P is
   begin
      Put_Line ("REAL_P");
   end Real_P;
   generic
      with procedure P;
   package G is
      procedure Run;
   end G;
   package body G is
      procedure P is
      begin
         Put_Line ("ILLEGAL_BODY_P");
      end P;
      procedure Run is
      begin
         P;
      end Run;
   end G;
   package Inst is new G (P => Real_P);
begin
   Inst.Run;
end Bug4;
