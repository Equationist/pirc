package body Reg_Base is
   procedure Add_Global (Delta_Val : Integer) is
   begin
      Global_Counter := Global_Counter + Delta_Val;
   end Add_Global;

   function Get_Global return Integer is
   begin
      return Global_Counter;
   end Get_Global;
end Reg_Base;
