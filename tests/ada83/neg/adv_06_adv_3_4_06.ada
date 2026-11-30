-- Adversarial regression: 03_3_4_types_derived / ADV-3.4-06
package P09b2_Pkg is
   type E is (A, B);
   function F (X : E) return E;
   package Inner is
      type D is new E;
   end Inner;
end P09b2_Pkg;

package body P09b2_Pkg is
   function F (X : E) return E is begin return B; end;
end P09b2_Pkg;

with P09b2_Pkg;
procedure P09b2_Main is
   X : P09b2_Pkg.Inner.D := P09b2_Pkg.Inner.A;
begin
   X := P09b2_Pkg.Inner.F (X);
end P09b2_Main;
