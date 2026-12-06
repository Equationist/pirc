separate (W2_0801_C3_Main)
task body Worker2 is
begin
   accept Run do
      Worker1.Put (99);
   end Run;
end Worker2;
