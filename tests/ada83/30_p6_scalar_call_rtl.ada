-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Pass-6 regression test: Waves W2, W3, W4 (signed enum rep, Unchecked_Conversion,
-- fixed/float attrs & conversions, subprogram calls, access/disc/saved-range checks).

with Text_IO; use Text_IO;
with Unchecked_Conversion;
with Unchecked_Deallocation;

procedure P6_Scalar_Call_Rtl is

   -- W2: Signed enumeration representation clause (negative rep codes)
   type Signed_Enum is (Neg_Ten, Neg_One, Zero_Val, Pos_Five);
   for Signed_Enum use (Neg_Ten => -10, Neg_One => -1, Zero_Val => 0, Pos_Five => 5);
   for Signed_Enum'Size use 8;

   type Small_Int is range -128 .. 127;
   for Small_Int'Size use 8;

   function Enum_To_Int is new Unchecked_Conversion (Signed_Enum, Small_Int);
   function Int_To_Enum is new Unchecked_Conversion (Small_Int, Signed_Enum);

   -- W2: Fixed-point & float conversions
   type Fix_T is delta 0.125 range -16.0 .. 16.0;
   type Fix_Narrow is delta 0.25 range -4.0 .. 4.0;
   type Flt32 is digits 6;
   type Flt64 is digits 15;

   -- W3/W4: Discriminated record + access + slices + view conversions
   type Int_Arr is array (Integer range <>) of Integer;
   type Arr_Acc is access Int_Arr;
   procedure Free_Arr is new Unchecked_Deallocation (Int_Arr, Arr_Acc);

   type Var_Rec (Tag : Integer := 1) is record
      Common : Integer := 0;
      case Tag is
         when 1 => A : Integer := 11;
         when others => B : Fix_Narrow := 0.25;
      end case;
   end record;

   type Rec_Acc is access Var_Rec;
   procedure Free_Rec is new Unchecked_Deallocation (Var_Rec, Rec_Acc);

   type Der_Int is new Integer range -100 .. 100;

   SE    : Signed_Enum := Neg_Ten;
   SI    : Small_Int;
   FX1   : Fix_T := -2.5;
   FX2   : Fix_T := 1.25;
   FXN   : Fix_Narrow;
   F32   : Flt32 := 3.5;
   F64   : Flt64 := 7.25;
   AP    : Arr_Acc;
   RP    : Rec_Acc;
   VR    : Var_Rec (Tag => 2);
   DI    : Der_Int := 12;
   Slice_A : Int_Arr (1 .. 6) := (10, 20, 30, 40, 50, 60);
   Raised : Boolean := False;

   procedure Bump_Slice (S : in out Int_Arr) is
   begin
      for I in S'Range loop
         S (I) := S (I) + 1;
      end loop;
   end Bump_Slice;

   procedure Inc_Int (X : in out Integer) is
   begin
      X := X + 5;
   end Inc_Int;

   function Id (X : Integer) return Integer is
   begin
      return X;
   end Id;

begin
   -- 1. Signed enum representation, ordering, Pos/Val/Succ/Pred, Unchecked_Conversion
   SI := Enum_To_Int (SE);
   if SI /= -10 then
      Put_Line ("FAIL: signed enum rep -10");
      return;
   end if;
   if Int_To_Enum (-1) /= Neg_One or else Int_To_Enum (5) /= Pos_Five then
      Put_Line ("FAIL: Int_To_Enum");
      return;
   end if;
   if Signed_Enum'Pos (Neg_Ten) /= 0 or else Signed_Enum'Pos (Pos_Five) /= 3 then
      Put_Line ("FAIL: Signed_Enum'Pos");
      return;
   end if;
   if Signed_Enum'Val (1) /= Neg_One or else Signed_Enum'Succ (Neg_Ten) /= Neg_One then
      Put_Line ("FAIL: Signed_Enum'Val/Succ");
      return;
   end if;
   if not (Neg_Ten < Neg_One and then Neg_One < Zero_Val and then Zero_Val < Pos_Five) then
      Put_Line ("FAIL: Signed_Enum ordering");
      return;
   end if;
   if Signed_Enum'Image (Neg_One) /= "NEG_ONE"
     or else Signed_Enum'Value ("pos_five") /= Pos_Five
   then
      Put_Line ("FAIL: Signed_Enum Image/Value");
      return;
   end if;

   -- 2. Fixed-point arithmetic & float conversions
   FX1 := FX1 + FX2; -- -1.25
   FXN := Fix_Narrow (FX1);
   if FXN /= -1.25 then
      Put_Line ("FAIL: Fix_Narrow conversion");
      return;
   end if;
   F32 := Flt32 (F64) + F32; -- 10.75
   F64 := Flt64 (F32);
   if F64 < 10.74 or else F64 > 10.76 then
      Put_Line ("FAIL: Flt64 <-> Flt32");
      return;
   end if;
   if Flt32'Mantissa <= 0 or else Flt64'Mantissa <= Flt32'Mantissa then
      Put_Line ("FAIL: Float'Mantissa");
      return;
   end if;

   -- 3. View conversion on IN OUT, slice IN OUT, dynamic subtypes & saved ranges
   Inc_Int (Integer (DI));
   if DI /= 17 then
      Put_Line ("FAIL: view conversion IN OUT");
      return;
   end if;
   Bump_Slice (Slice_A (Id (2) .. Id (4)));
   if Slice_A (1) /= 10 or else Slice_A (2) /= 21 or else Slice_A (4) /= 41 or else Slice_A (5) /= 50 then
      Put_Line ("FAIL: slice IN OUT");
      return;
   end if;

   -- 4. Dynamic subtype saved range + null access deref check
   declare
      subtype Dyn_Sub is Integer range Id (3) .. Id (7);
      V : Dyn_Sub := 5;
   begin
      if Dyn_Sub'First /= 3 or else Dyn_Sub'Last /= 7 or else V /= 5 then
         Put_Line ("FAIL: Dyn_Sub");
         return;
      end if;
      begin
         V := Id (9);
         Put_Line ("FAIL: Dyn_Sub range check missed");
         return;
      exception
         when Constraint_Error =>
            null;
      end;
   end;

   AP := new Int_Arr'(1 => 7, 2 => 8, 3 => 9);
   if AP'Length /= 3 or else AP (2) /= 8 then
      Put_Line ("FAIL: Arr_Acc alloc");
      return;
   end if;
   Free_Arr (AP);
   Raised := False;
   begin
      if AP (1) = 0 then
         null;
      end if;
   exception
      when Constraint_Error =>
         Raised := True;
   end;
   if not Raised then
      Put_Line ("FAIL: null Arr_Acc deref check");
      return;
   end if;

   RP := new Var_Rec'(Tag => 2, Common => 42, B => 1.5);
   VR := RP.all;
   if VR.Common /= 42 or else VR.B /= 1.5 then
      Put_Line ("FAIL: Var_Rec alloc/copy");
      return;
   end if;
   Free_Rec (RP);

   Put_Line ("P6_SCALAR_CALL_RTL_OK");
end P6_Scalar_Call_Rtl;
