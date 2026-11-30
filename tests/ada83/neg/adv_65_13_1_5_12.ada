-- Adversarial regression: 13_1_5_rep_clauses / 13_1_5-12
with Text_IO; use Text_IO;
procedure B12_Rec_Size_Lt_Rep is
   type S is range 0 .. 15;
   type R is record A, B : S; end record;
   for R use record
      A at 0 range 0 .. 3;
      B at 8 range 0 .. 3;
   end record;
   for R'Size use 16;
   Obj : R;
begin
   Put_Line ("R'Size=" & Integer'Image (R'Size) & " Obj'Size=" & Integer'Image (Obj'Size));
end B12_Rec_Size_Lt_Rep;
