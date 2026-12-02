-- RM 9.5.4(3): requeue statement only allowed inside entry body or accept statement
procedure Neg_18_Illegal_Requeue is
   protected P is
      entry E;
   end P;
   protected body P is
      entry E when True is
      begin
         null;
      end E;
   end P;
begin
   requeue P.E;
end Neg_18_Illegal_Requeue;
