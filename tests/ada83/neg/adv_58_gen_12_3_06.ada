-- Adversarial regression: 12_3_4_generic_inst / GEN-12-3-06
procedure Bug6 is
   generic
      type T is private;
   package G is
      procedure P;
   end G;
   package body G is
      procedure P is
      begin
         null;
      exception
         when others =>
            declare
               X : T;
            begin
               null;
            end;
      end P;
   end G;
   package I is new G (String);
begin
   I.P;
end Bug6;
