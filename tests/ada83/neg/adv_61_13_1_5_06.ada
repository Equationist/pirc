-- Adversarial regression: 13_1_5_rep_clauses / 13_1_5-06
with Text_IO; use Text_IO;
procedure B08_Comp_Too_Small is
   type R is record X : Integer; end record;
   for R use record
      X at 0 range 0 .. 2;
   end record;
   V : R := (X => 1000);
begin
   Put_Line ("V.X=" & Integer'Image (V.X));
end B08_Comp_Too_Small;
