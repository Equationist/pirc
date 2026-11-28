-- W9.5: Huge 'Size values must not trigger uncaught ASSERTION_ERROR or Constraint_Error,
-- and must cleanly reject undersized composite 'Size clauses.
procedure N68_P6_Large_Size_No_Ice is
   type E1 is (A, B, C);
   for E1'Size use 10_000_000_000;
   type A1 is array (1 .. 2) of E1;
   for A1'Size use 16;

   type E2 is (X0, X1);
   for E2'Size use 2_000_000_000;
   type R2 is record
      X, Y : E2;
   end record;
   for R2'Size use 64;
begin
   null;
end N68_P6_Large_Size_No_Ice;
