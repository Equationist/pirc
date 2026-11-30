-- Adversarial regression: 12_1_2_generic_decls / 12_1_2_bug3
procedure Bug3 is
   generic
      type LT is limited private;
   package G is
      task T is
         entry E (X : out LT);
      end T;
   end G;
   package body G is
      task body T is
      begin
         accept E (X : out LT) do
            null;
         end E;
      end T;
   end G;
begin
   null;
end Bug3;
