separate (W2_0801_C1_Main)
task body Worker is
begin
   accept Set (V : Integer) do
      Shared := V;
   end Set;
end Worker;
