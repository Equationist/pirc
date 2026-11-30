-- Adversarial regression: 08_1_4_visibility_use / vis-03
procedure Min_Bug3 is
   package Pkg is
      F : constant Integer := 42;
      type G is range 1 .. 10;
      generic
      procedure H;
   end Pkg;
   procedure F (X : Integer := Pkg.F) is begin null; end F;
   function G return Pkg.G is begin return 1; end G;
   package body Pkg is
      procedure H is begin null; end H;
   end Pkg;
   procedure H is new Pkg.H;
begin
   F;
   H;
end Min_Bug3;
