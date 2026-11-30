-- Adversarial regression: 13_1_5_rep_clauses / 13_1_5-09
with Text_IO; use Text_IO;
procedure B09_Forcing_Attr is
   type T is range 0 .. 15;
   S : constant Integer := T'Size;
   for T'Size use 16;
begin
   Put_Line ("S=" & Integer'Image (S) & " T'Size=" & Integer'Image (T'Size));
end B09_Forcing_Attr;
