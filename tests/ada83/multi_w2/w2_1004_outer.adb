package body W2_1004_Outer is
   State : Integer := Init;
   R_St  : Integer renames State;
   package body Inner is
      function Calc return Integer is
         V : T (A => 5, B => 6);
      begin
         return V.A * 10 + V.B;
      end Calc;
      function Bump_Ren return Integer is
      begin
         R_St := R_St + 1;
         return R_St;
      end Bump_Ren;
   end Inner;
end W2_1004_Outer;
