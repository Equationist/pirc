package Reg_Base is
   Global_Counter : Integer := 10;

   Exported_Val : Integer := 77;
   pragma Export (C, Exported_Val, "reg_exported_var");

   procedure Add_Global (Delta_Val : Integer);
   function Get_Global return Integer;
private
   Secret_Bias : constant Integer := 100;
end Reg_Base;
