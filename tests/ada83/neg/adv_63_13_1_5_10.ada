-- Adversarial regression: 13_1_5_rep_clauses / 13_1_5-10
with Text_IO; use Text_IO;
procedure B10_Size_Then_Small is
   type F is delta 0.125 range -1.0 .. 1.0;
   for F'Size use 8;
   for F'Small use 0.001;
begin
   Put_Line ("F'Size=" & Integer'Image (F'Size));
end B10_Size_Then_Small;
