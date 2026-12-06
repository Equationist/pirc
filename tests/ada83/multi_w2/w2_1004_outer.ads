generic
   type T (A, B : Integer) is private;
   Init : Integer;
package W2_1004_Outer is
   generic
   package Inner is
      function Calc return Integer;
      function Bump_Ren return Integer;
   end Inner;
end W2_1004_Outer;
