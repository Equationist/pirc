-- Adversarial regression: 10_1_2_comp_units / 10_1_2-007
procedure B7_Main is
   procedure Existing is
   begin
      null;
   end Existing;
begin
   Existing;
end B7_Main;

separate (B7_Main)
procedure Ghost is
begin
   null;
end Ghost;

separate (B7_Main)
procedure Existing is
begin
   null;
end Existing;
