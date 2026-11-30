package body Adv_Sep_Gen_Outer is
   State : Integer := Val;
   package body Inner is
      function Get return Integer is
      begin
         return State + Add;
      end Get;
   end Inner;
end Adv_Sep_Gen_Outer;
