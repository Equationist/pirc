-- Separately compiled nested generic (GEN-12-3-04)
generic
   Val : Integer;
package Adv_Sep_Gen_Outer is
   generic
      Add : Integer;
   package Inner is
      function Get return Integer;
   end Inner;
end Adv_Sep_Gen_Outer;
