-- Adversarial regression: 12_1_2_generic_decls / 12_1_2_bug1
procedure Bug1 is
   type Rec (D : Positive := 1) is record
      V : Integer;
   end record;
   generic
      type A1 is access Integer range 1 .. 10;
      type A2 is access String (1 .. 5);
      type A3 is access Rec (1);
   package G is
   end G;
begin
   null;
end Bug1;
