package body Adv_Sep_Helper is
   function Next_N return Integer is
   begin
      Calls := Calls + 1;
      return 2 + Calls;
   end Next_N;
end Adv_Sep_Helper;
