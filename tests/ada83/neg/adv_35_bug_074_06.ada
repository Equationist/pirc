-- Adversarial regression: 07_4_private_limited / BUG-074-06
-- Compile with: ada83-pir -O0 -L /tmp/lib -c s11.ada
package S11_Task_Out_Spec_Only is
   type LP is limited private;
   procedure Set (X : out LP);
private
   task type LP is
      entry Ping;
   end LP;
end S11_Task_Out_Spec_Only;
