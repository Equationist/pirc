with Text_IO;
procedure W2_0801_C3_Main is
   Got : Integer := 0;
   task Worker1 is
      entry Put (V : Integer);
   end Worker1;
   task body Worker1 is
   begin
      accept Put (V : Integer) do
         Got := V;
      end Put;
   end Worker1;
   task Worker2 is
      entry Run;
   end Worker2;
   task body Worker2 is separate;
begin
   Worker2.Run;
   Text_IO.Put_Line ("GOT=" & Integer'Image (Got));
end W2_0801_C3_Main;
