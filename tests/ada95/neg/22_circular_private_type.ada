-- Neg 22: Circular private type completion (RM 3.2.1, b33001a)
procedure Neg_22_Circular_Private_Type is
   package P is
      type T is private;
   private
      type T is record
         Next : T;
      end record;
   end P;
begin
   null;
end Neg_22_Circular_Private_Type;
