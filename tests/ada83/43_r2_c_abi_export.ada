-- Round-2 Regression Test 43: C ABI (H9 signext/zeroext, H10 byval structs,
-- H11 SM_REP enums, H12 rep'd HFA layout) + pragma Import/Export (C).
package R2_CExp_Pkg is
   type Color is (Red, Green, Blue);
   for Color use (Red => 10, Green => 20, Blue => 30);

   type Vec2 is record
      X, Y : Float;
   end record;
   for Vec2 use record
      X at 0 range 0 .. 31;
      Y at 4 range 0 .. 31;
   end record;

   function Ada_Score (C : Color; V : Vec2; S : Short_Integer) return Color;
   pragma Export (C, Ada_Score, "r2_ada_score");
end R2_CExp_Pkg;

package body R2_CExp_Pkg is
   function Ada_Score (C : Color; V : Vec2; S : Short_Integer) return Color is
   begin
      if C = Green and V.X > 1.0 and V.Y > 2.0 and S = -5 then
         return Blue;
      end if;
      return Red;
   end Ada_Score;
end R2_CExp_Pkg;

with R2_CExp_Pkg; use R2_CExp_Pkg;
with Text_IO; use Text_IO;
procedure Test_43_R2_C_ABI is
   type Hfa2 is record
      X, Y : Long_Float;
   end record;
   for Hfa2 use record
      X at 0 range 0 .. 63;
      Y at 8 range 0 .. 63;
   end record;

   type Pair is record
      K : Integer;
      V : Long_Integer;
   end record;

   function C_Check_Short (S : Short_Integer; B : Boolean) return Integer;
   pragma Import (C, C_Check_Short, "r2_c_check_short");

   function C_Make_Hfa (H : Hfa2; Scale : Long_Float) return Hfa2;
   pragma Import (C, C_Make_Hfa, "r2_c_make_hfa");

   function C_Sum_Pair (P : Pair) return Long_Integer;
   pragma Import (C, C_Sum_Pair, "r2_c_sum_pair");

   function C_Next_Color (C : Color) return Color;
   pragma Import (C, C_Next_Color, "r2_c_next_color");

   function C_Call_Export return Integer;
   pragma Import (C, C_Call_Export, "r2_c_call_ada_export");

   H_In  : Hfa2 := (X => 1.5, Y => 2.5);
   H_Out : Hfa2;
   P_In  : Pair := (K => 100, V => 5_000_000_000);
begin
   -- H9: negative Short_Integer signext + Boolean zeroext
   if C_Check_Short (-7, True) /= -13 then
      Put_Line ("FAIL H9");
      raise Program_Error;
   end if;
   -- H10 + H12: rep'd HFA record passed byval and returned in fp regs
   H_Out := C_Make_Hfa (H_In, 3.0);
   if abs (H_Out.X - 4.5) > 0.001 or abs (H_Out.Y - 7.5) > 0.001 then
      Put_Line ("FAIL H10/H12 HFA");
      raise Program_Error;
   end if;
   -- H10: non-HFA struct passed byval
   if C_Sum_Pair (P_In) /= 5_000_000_100 then
      Put_Line ("FAIL H10 Pair");
      raise Program_Error;
   end if;
   -- H11: SM_REP enum encoded to C and decoded from C
   if C_Next_Color (Red) /= Green or C_Next_Color (Green) /= Blue
     or C_Next_Color (Blue) /= Red
   then
      Put_Line ("FAIL H11");
      raise Program_Error;
   end if;
   -- pragma Export (C) called from C with SM_REP + byval + signext
   if C_Call_Export /= 1 then
      Put_Line ("FAIL Export(C)");
      raise Program_Error;
   end if;

   Put_Line ("R2_43_C_ABI_OK");
end Test_43_R2_C_ABI;
