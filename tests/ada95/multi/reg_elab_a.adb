with Reg_Elab_B;
pragma Elaborate (Reg_Elab_B);
package body Reg_Elab_A is
   Computed : Integer := 0;

   function Get_Computed return Integer is
   begin
      return Computed;
   end Get_Computed;
begin
   Computed := Reg_Elab_B.Get_Factor * 6;
end Reg_Elab_A;
