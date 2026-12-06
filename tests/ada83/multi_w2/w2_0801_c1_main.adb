with Text_IO;
procedure W2_0801_C1_Main is
   Shared : Integer := 0;
   task Worker is
      entry Set (V : Integer);
   end Worker;
   task body Worker is separate;
begin
   Worker.Set (42);
   Text_IO.Put_Line ("C1=" & Integer'Image (Shared));
end W2_0801_C1_Main;
