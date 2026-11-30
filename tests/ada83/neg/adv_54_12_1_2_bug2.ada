-- Adversarial regression: 12_1_2_generic_decls / 12_1_2_bug2
procedure Bug2 is
   generic
      type E is private;
      type T1 (D : Float) is private;
      type T2 (D : E) is limited private;
   package G is
   end G;
begin
   null;
end Bug2;
