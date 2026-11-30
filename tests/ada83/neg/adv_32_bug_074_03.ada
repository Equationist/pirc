-- Adversarial regression: 07_4_private_limited / BUG-074-03
procedure S05_Missing_Full_Priv is
   package P is
      type T is private;
   end P;
begin
   null;
end S05_Missing_Full_Priv;
