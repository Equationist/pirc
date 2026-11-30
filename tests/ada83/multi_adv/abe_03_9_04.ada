-- ABE regression (03_9_elab_04): calling subunit before body stub elaborated
with Text_IO;
procedure Abe_03_9_04 is
   function F return Integer;
   X : Integer := F;
   function F return Integer is separate;
begin
   Text_IO.Put_Line ("FAIL: X =" & Integer'Image (X));
end Abe_03_9_04;

separate (Abe_03_9_04)
function F return Integer is
begin
   return 77;
end F;
