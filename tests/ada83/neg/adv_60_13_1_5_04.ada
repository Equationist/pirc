-- Adversarial regression: 13_1_5_rep_clauses / 13_1_5-04
with Text_IO; use Text_IO;
procedure B03_Unaligned_Comp is
   type Nib is range 0 .. 15;
   type Inner is record X, Y : Nib; end record;
   for Inner use record
      X at 0 range 0 .. 3;
      Y at 0 range 4 .. 7;
   end record;
   type Outer is record
      Tag : Nib;
      Sub : Inner;
   end record;
   for Outer use record
      Tag at 0 range 0 .. 3;
      Sub at 0 range 4 .. 11;
   end record;
   O : Outer := (Tag => 5, Sub => (X => 10, Y => 12));
begin
   Put_Line ("Tag=" & Nib'Image (O.Tag) & " X=" & Nib'Image (O.Sub.X) & " Y=" & Nib'Image (O.Sub.Y));
end B03_Unaligned_Comp;
