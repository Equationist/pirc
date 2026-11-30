-- Adversarial regression: 10_1_2_comp_units / 10_1_2-009
procedure B8b_Main is
   procedure S is separate;
begin
   S;
end B8b_Main;

separate (B8b_Main)
package body S is
begin
   null;
end S;
