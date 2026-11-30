-- Adversarial regression: 12_1_2_generic_decls / 12_1_2_bug5
with Text_IO; use Text_IO;
procedure Bug5 is
   generic
      type T is private;
   package G is
      function Get return Integer;
   end G;
   package body G is
      type T is new Integer;
      V : T := 42;
      function Get return Integer is
      begin
         return Integer (V);
      end Get;
   end G;
   package Inst is new G (Boolean);
begin
   Put_Line (Integer'Image (Inst.Get));
end Bug5;
