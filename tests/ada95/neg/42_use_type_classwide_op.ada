-- Neg 42: use type does not make class-wide operators visible (RM 8.4(8))
procedure Neg_42_Use_Type_Classwide_Op is
   package P is
      type T is tagged record
         V : Integer := 0;
      end record;
      function "+" (L, R : T'Class) return Integer;
   end P;
   package body P is
      function "+" (L, R : T'Class) return Integer is
      begin
         return L.V + R.V;
      end "+";
   end P;
   use type P.T;
   A, B : P.T;
   R : Integer := A + B;
begin
   null;
end Neg_42_Use_Type_Classwide_Op;
