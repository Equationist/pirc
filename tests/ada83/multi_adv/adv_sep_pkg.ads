-- Adversarial separate-compilation package covering:
-- 036-04, 03_7-03, 05_1_2_002, 05_1_2_004, ADV-8.5-01, ADV-8.5-05,
-- 10_1_2-006, 10_3_5_05
with Adv_Sep_Helper;
pragma Elaborate (Adv_Sep_Helper);
package Adv_Sep_Pkg is
   -- 036-04: dynamic array subtype frozen on package elaboration
   type Uncon_Arr is array (Integer range <>) of Integer;
   subtype Dyn_Row is Uncon_Arr (1 .. Adv_Sep_Helper.Next_N);

   -- 03_7-03 & 05_1_2_002: library renaming of heap-allocated mutable record
   type Int_Arr is array (Positive range <>) of Integer;
   type Rec (D : Natural := 2) is record
      A : Int_Arr (1 .. D) := (others => 7);
   end record;
   type Rec_Ptr is access Rec;
   P_Rec : Rec_Ptr := new Rec'(D => 2, A => (10, 20));
   Ren_P : Rec renames P_Rec.all;

   -- 05_1_2_004: dynamic scalar range & access constraint frozen at elab
   type Arr_Ptr is access Int_Arr;
   Limit : Natural := 5;
   V_Dyn : Integer range 1 .. Limit := 1;
   P_Arr : Arr_Ptr (1 .. Limit);

   -- ADV-8.5-01: library renaming of a bitfield record component
   type Small3 is range 0 .. 7;
   type Bf_Rec is record
      Tag  : Small3 := 1;
      Flag : Boolean := False;
      Val  : Small3 := 5;
   end record;
   for Bf_Rec use record
      Tag  at 0 range 0 .. 2;
      Flag at 0 range 3 .. 3;
      Val  at 0 range 4 .. 6;
   end record;
   G_Bf  : Bf_Rec := (Tag => 2, Flag => True, Val => 6);
   R_Val : Small3 renames G_Bf.Val;

   -- ADV-8.5-05: library renaming of dynamic range-constrained scalar
   Lo_B  : Integer := 1;
   Hi_B  : Integer := 10;
   G_Dyn : Integer range Lo_B .. Hi_B := 5;
   R_Dyn : Integer renames G_Dyn;

   -- 10_1_2-006: generic subprogram with separate body subunit
   generic
      type T is private;
   procedure Swap_Sep (A, B : in out T);

   -- 10_3_5_05: generic package with separate body subunit
   generic
   package Gen_Sub_Pkg is
      function Val return Integer;
   end Gen_Sub_Pkg;
end Adv_Sep_Pkg;
