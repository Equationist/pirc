-- Adversarial regression: 03_5_6_8_float / FLT-08
procedure R08_Pred_ICE is
   X : Float := Float'Pred (1.0);
begin
   if X > 0.0 then null; end if;
end R08_Pred_ICE;
