separate (Adv_Sep_Pkg)
procedure Swap_Sep (A, B : in out T) is
   Tmp : T := A;
begin
   A := B;
   B := Tmp;
end Swap_Sep;

separate (Adv_Sep_Pkg)
package body Gen_Sub_Pkg is
   function Val return Integer is
   begin
      return 42;
   end Val;
end Gen_Sub_Pkg;
