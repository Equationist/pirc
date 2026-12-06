with Text_IO;
procedure W2_0801_C2_Main is
   Shared : Integer := 0;
   procedure Set_Shared (V : Integer) is separate;
   task Worker is
      entry Go;
   end Worker;
   task body Worker is
   begin
      accept Go do
         Set_Shared (42);
      end Go;
   end Worker;
begin
   Worker.Go;
   Text_IO.Put_Line ("C2=" & Integer'Image (Shared));
end W2_0801_C2_Main;
