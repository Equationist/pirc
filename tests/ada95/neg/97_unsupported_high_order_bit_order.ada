-- RM 13.5.3(8): Non-default High_Order_First Bit_Order rejected on little-endian target
with System;
procedure Neg_97_Unsupported_High_Order_Bit_Order is
   type R is record
      A : Integer;
   end record;
   for R'Bit_Order use System.High_Order_First; -- ERROR: RM 13.5.3(8)
   X : R := (A => 1);
begin
   if X.A = 0 then null; end if;
end Neg_97_Unsupported_High_Order_Bit_Order;
