-- Adversarial regression: 03_5_9_10_fixed / FIX-08
with Text_IO; use Text_IO;
procedure Repro_Fix08 is
   package FIO is new Float_IO (Long_Float);
   type F is delta 0.1 range -10.0 .. 10.0;
   C : constant := F'Small;
   for F'Small use 0.1;
begin
   FIO.Put (Long_Float (C), 1, 4, 0); Put (" ");
   FIO.Put (Long_Float (F'Small), 1, 4, 0); New_Line;
end Repro_Fix08;
