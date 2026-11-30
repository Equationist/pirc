-- [M7] Type representation clause must be rejected on derived type with derived subprograms (LRM 13.1(10)).
procedure N80_R2_Rep_Derived_With_Subp is
   package P is
      type T is (A, B, C);
      function F (X : T) return Integer;
   end P;
   package body P is
      function F (X : T) return Integer is
      begin
         return T'Pos (X);
      end F;
   end P;
   type D is new P.T;
   for D use (A => 10, B => 20, C => 30);
begin
   null;
end N80_R2_Rep_Derived_With_Subp;
