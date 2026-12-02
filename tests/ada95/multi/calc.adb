package body Calc is
   function Double (X : Integer) return Integer is separate;

   function Quad (X : Integer) return Integer is
   begin
      return Double (Double (X));
   end Quad;
end Calc;
