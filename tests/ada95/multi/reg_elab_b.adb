package body Reg_Elab_B is
   Factor : Integer := 0;

   function Get_Factor return Integer is
   begin
      return Factor;
   end Get_Factor;
begin
   Factor := 7;
end Reg_Elab_B;
