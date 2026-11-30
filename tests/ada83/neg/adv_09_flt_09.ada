-- Adversarial regression: 03_5_6_8_float / FLT-09
with Text_IO;
procedure R09_Float_Discr is
   type R (D : Float) is record
      X : Integer;
   end record;
begin
   Text_IO.Put_Line ("ACCEPTED_INVALID");
end R09_Float_Discr;
