-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Arbitrary-precision Universal Integer (Big_Int) and Universal Real
-- (exact rational Univ_Real) arithmetic for Ada 95 RM 4.9 static evaluation.

with Ada.Exceptions;
with Ada.Unchecked_Conversion;

with A95_Containers;

package body A95_Univ is

   Base_Bits : constant := 30;
   Base      : constant Unsigned_64 := 16#4000_0000#; -- 2**30
   Limb_Mask : constant Unsigned_64 := 16#3FFF_FFFF#;
   Half_Base : constant Unsigned_64 := 16#2000_0000#; -- 2**29

   Max_Parse_Exp : constant Natural := 1_000_000;

   function F64_To_U64 is new Ada.Unchecked_Conversion
     (Source => IEEE_Float_64, Target => Unsigned_64);
   function U64_To_F64 is new Ada.Unchecked_Conversion
     (Source => Unsigned_64, Target => IEEE_Float_64);

   -- =========================================================================
   -- Internal Helpers for Big_Int
   -- =========================================================================

   function Copy_Big (A : Big_Int) return Big_Int is
      Res : Big_Int;
   begin
      Res.Neg := A.Neg;
      Limb_Vecs.Copy_Vector (Res.Limbs, A.Limbs);
      return Res;
   end Copy_Big;

   function Eff_Len (A : Big_Int) return Natural is
      N : Natural := Natural (Limb_Vecs.Length (A.Limbs));
   begin
      while N > 0 and then Limb_Vecs.Element (A.Limbs, N) = 0 loop
         N := N - 1;
      end loop;
      return N;
   end Eff_Len;

   procedure Normalize (A : in out Big_Int) is
   begin
      while not Limb_Vecs.Is_Empty (A.Limbs) and then Limb_Vecs.Last_Element (A.Limbs) = 0 loop
         Limb_Vecs.Delete_Last (A.Limbs);
      end loop;
      if Limb_Vecs.Is_Empty (A.Limbs) then
         A.Neg := False;
      end if;
   end Normalize;

   function Cmp_Mag (A, B : Big_Int) return Integer is
      Na : constant Natural := Eff_Len (A);
      Nb : constant Natural := Eff_Len (B);
   begin
      if Na < Nb then
         return -1;
      elsif Na > Nb then
         return 1;
      end if;

      for I in reverse 1 .. Na loop
         declare
            La : constant Limb := Limb_Vecs.Element (A.Limbs, I);
            Lb : constant Limb := Limb_Vecs.Element (B.Limbs, I);
         begin
            if La < Lb then
               return -1;
            elsif La > Lb then
               return 1;
            end if;
         end;
      end loop;
      return 0;
   end Cmp_Mag;

   function Add_Mag (A, B : Big_Int) return Big_Int is
      Na    : constant Natural := Eff_Len (A);
      Nb    : constant Natural := Eff_Len (B);
      Max_N : constant Natural := Natural'Max (Na, Nb);
      Res   : Big_Int;
      Carry : Unsigned_64 := 0;
   begin
      if Max_N = 0 then
         return Zero;
      end if;
      Limb_Vecs.Reserve_Capacity (Res.Limbs, A95_Containers.Count_Type (Max_N + 1));
      for I in 1 .. Max_N loop
         declare
            La  : Unsigned_64 := 0;
            Lb  : Unsigned_64 := 0;
            Sum : Unsigned_64;
         begin
            if I <= Na then
               La := Unsigned_64 (Limb_Vecs.Element (A.Limbs, I));
            end if;
            if I <= Nb then
               Lb := Unsigned_64 (Limb_Vecs.Element (B.Limbs, I));
            end if;
            Sum := La + Lb + Carry;
            Limb_Vecs.Append (Res.Limbs, Limb (Sum and Limb_Mask));
            Carry := Shift_Right (Sum, Base_Bits);
         end;
      end loop;
      if Carry /= 0 then
         Limb_Vecs.Append (Res.Limbs, Limb (Carry));
      end if;
      Normalize (Res);
      return Res;
   end Add_Mag;

   -- Precondition: |A| >= |B|
   function Sub_Mag (A, B : Big_Int) return Big_Int is
      Na     : constant Natural := Eff_Len (A);
      Nb     : constant Natural := Eff_Len (B);
      Res    : Big_Int;
      Borrow : Unsigned_64 := 0;
   begin
      if Na = 0 then
         return Zero;
      end if;
      Limb_Vecs.Reserve_Capacity (Res.Limbs, A95_Containers.Count_Type (Na));
      for I in 1 .. Na loop
         declare
            La   : constant Unsigned_64 := Unsigned_64 (Limb_Vecs.Element (A.Limbs, I));
            Lb   : Unsigned_64 := 0;
            Diff : Unsigned_64;
         begin
            if I <= Nb then
               Lb := Unsigned_64 (Limb_Vecs.Element (B.Limbs, I));
            end if;
            Diff := La + Base - Lb - Borrow;
            if Diff >= Base then
               Limb_Vecs.Append (Res.Limbs, Limb (Diff - Base));
               Borrow := 0;
            else
               Limb_Vecs.Append (Res.Limbs, Limb (Diff));
               Borrow := 1;
            end if;
         end;
      end loop;
      Normalize (Res);
      return Res;
   end Sub_Mag;

   function Mul_Mag (A, B : Big_Int) return Big_Int is
      Na  : constant Natural := Eff_Len (A);
      Nb  : constant Natural := Eff_Len (B);
      Res : Big_Int;
   begin
      if Na = 0 or else Nb = 0 then
         return Zero;
      end if;

      declare
         Prod_Arr : array (1 .. Na + Nb) of Unsigned_64 := (others => 0);
      begin
         for I in 1 .. Na loop
            declare
               La    : constant Unsigned_64 := Unsigned_64 (Limb_Vecs.Element (A.Limbs, I));
               Carry : Unsigned_64 := 0;
            begin
               if La /= 0 then
                  for J in 1 .. Nb loop
                     declare
                        Lb : constant Unsigned_64 :=
                          Unsigned_64 (Limb_Vecs.Element (B.Limbs, J));
                        P  : constant Unsigned_64 :=
                          La * Lb + Prod_Arr (I + J - 1) + Carry;
                     begin
                        Prod_Arr (I + J - 1) := P and Limb_Mask;
                        Carry := Shift_Right (P, Base_Bits);
                     end;
                  end loop;
                  Prod_Arr (I + Nb) := Prod_Arr (I + Nb) + Carry;
               end if;
            end;
         end loop;

         Limb_Vecs.Reserve_Capacity (Res.Limbs, A95_Containers.Count_Type (Na + Nb));
         for K in Prod_Arr'Range loop
            Limb_Vecs.Append (Res.Limbs, Limb (Prod_Arr (K)));
         end loop;
      end;

      Normalize (Res);
      return Res;
   end Mul_Mag;

   -- Divide |A| by D (0 < D <= Unsigned_32'Last)
   procedure Div_Mod_Small
     (A : Big_Int;
      D : Unsigned_32;
      Q : out Big_Int;
      R : out Unsigned_32)
   is
      Na      : constant Natural := Eff_Len (A);
      D64     : constant Unsigned_64 := Unsigned_64 (D);
      Rem_Val : Unsigned_64 := 0;
   begin
      if D = 0 then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "division by zero");
      end if;
      Q := Zero;
      if Na = 0 then
         R := 0;
         return;
      end if;

      declare
         Qv : array (1 .. Na) of Limb := (others => 0);
      begin
         for I in reverse 1 .. Na loop
            declare
               Cur : constant Unsigned_64 :=
                 Shift_Left (Rem_Val, Base_Bits)
                 or Unsigned_64 (Limb_Vecs.Element (A.Limbs, I));
            begin
               Qv (I)  := Limb (Cur / D64);
               Rem_Val := Cur mod D64;
            end;
         end loop;

         Limb_Vecs.Reserve_Capacity (Q.Limbs, A95_Containers.Count_Type (Na));
         for I in 1 .. Na loop
            Limb_Vecs.Append (Q.Limbs, Qv (I));
         end loop;
      end;

      Normalize (Q);
      R := Unsigned_32 (Rem_Val);
   end Div_Mod_Small;

   -- Knuth Algorithm D: unsigned division |A| = Q * |B| + R, 0 <= R < |B|
   procedure Div_Mod_Mag
     (A, B : Big_Int;
      Q, R : out Big_Int)
   is
      Na  : constant Natural := Eff_Len (A);
      Nb  : constant Natural := Eff_Len (B);
      Cmp : Integer;
   begin
      if Nb = 0 then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "division by zero");
      end if;

      Cmp := Cmp_Mag (A, B);
      if Cmp < 0 then
         Q := Zero;
         R := abs A;
         return;
      elsif Cmp = 0 then
         Q := One;
         R := Zero;
         return;
      end if;

      if Nb = 1 then
         declare
            Rem32 : Unsigned_32;
         begin
            Div_Mod_Small (A, Unsigned_32 (Limb_Vecs.Element (B.Limbs, 1)), Q, Rem32);
            R := From_U64 (Unsigned_64 (Rem32));
            return;
         end;
      end if;

      -- Na >= Nb >= 2: Knuth Algorithm D in base 2**30
      declare
         M : constant Natural := Na - Nb;
         S : Natural := 0;
         V_Top : Unsigned_64 := Unsigned_64 (Limb_Vecs.Element (B.Limbs, Nb));

         U  : array (0 .. Na) of Unsigned_64 := (others => 0);
         V  : array (0 .. Nb - 1) of Unsigned_64 := (others => 0);
         Qv : array (0 .. M) of Unsigned_64 := (others => 0);
      begin
         while V_Top < Half_Base loop
            V_Top := Shift_Left (V_Top, 1);
            S := S + 1;
         end loop;

         -- Shift B left by S bits into V
         declare
            Carry : Unsigned_64 := 0;
         begin
            for I in 0 .. Nb - 1 loop
               declare
                  Val : constant Unsigned_64 :=
                    Shift_Left (Unsigned_64 (Limb_Vecs.Element (B.Limbs, I + 1)), S) or Carry;
               begin
                  V (I) := Val and Limb_Mask;
                  Carry := Shift_Right (Val, Base_Bits);
               end;
            end loop;
         end;

         -- Shift A left by S bits into U
         declare
            Carry : Unsigned_64 := 0;
         begin
            for I in 0 .. Na - 1 loop
               declare
                  Val : constant Unsigned_64 :=
                    Shift_Left (Unsigned_64 (Limb_Vecs.Element (A.Limbs, I + 1)), S) or Carry;
               begin
                  U (I) := Val and Limb_Mask;
                  Carry := Shift_Right (Val, Base_Bits);
               end;
            end loop;
            U (Na) := Carry;
         end;

         -- Main loop
         for J in reverse 0 .. M loop
            declare
               Top2    : constant Unsigned_64 :=
                 Shift_Left (U (J + Nb), Base_Bits) or U (J + Nb - 1);
               Qhat    : Unsigned_64 := Top2 / V (Nb - 1);
               Rhat    : Unsigned_64 := Top2 mod V (Nb - 1);
               Carry   : Unsigned_64 := 0;
               Borrow  : Unsigned_64 := 0;
               Neg_Rem : Boolean := False;
            begin
               while Qhat >= Base loop
                  Qhat := Qhat - 1;
                  Rhat := Rhat + V (Nb - 1);
               end loop;

               while Rhat < Base and then
                     Qhat * V (Nb - 2) >
                     (Shift_Left (Rhat, Base_Bits) or U (J + Nb - 2))
               loop
                  Qhat := Qhat - 1;
                  Rhat := Rhat + V (Nb - 1);
               end loop;

               -- Multiply and subtract: U(J .. J + Nb) -= Qhat * V(0 .. Nb - 1)
               for I in 0 .. Nb - 1 loop
                  declare
                     Prod    : constant Unsigned_64 := Qhat * V (I) + Carry;
                     P_Limb  : constant Unsigned_64 := Prod and Limb_Mask;
                     Sub_Val : constant Unsigned_64 := P_Limb + Borrow;
                  begin
                     Carry := Shift_Right (Prod, Base_Bits);
                     if U (J + I) >= Sub_Val then
                        U (J + I) := U (J + I) - Sub_Val;
                        Borrow := 0;
                     else
                        U (J + I) := U (J + I) + Base - Sub_Val;
                        Borrow := 1;
                     end if;
                  end;
               end loop;

               declare
                  Sub_Val : constant Unsigned_64 := Carry + Borrow;
               begin
                  if U (J + Nb) >= Sub_Val then
                     U (J + Nb) := U (J + Nb) - Sub_Val;
                  else
                     U (J + Nb) := U (J + Nb) + Base - Sub_Val;
                     Neg_Rem := True;
                  end if;
               end;

               -- Rare add-back step (Knuth D6)
               if Neg_Rem then
                  Qhat := Qhat - 1;
                  declare
                     Add_Carry : Unsigned_64 := 0;
                  begin
                     for I in 0 .. Nb - 1 loop
                        declare
                           Sum : constant Unsigned_64 :=
                             U (J + I) + V (I) + Add_Carry;
                        begin
                           U (J + I) := Sum and Limb_Mask;
                           Add_Carry := Shift_Right (Sum, Base_Bits);
                        end;
                     end loop;
                     U (J + Nb) := (U (J + Nb) + Add_Carry) and Limb_Mask;
                  end;
               end if;

               Qv (J) := Qhat;
            end;
         end loop;

         -- Copy Q
         Q := Zero;
         Limb_Vecs.Reserve_Capacity (Q.Limbs, A95_Containers.Count_Type (M + 1));
         for J in 0 .. M loop
            Limb_Vecs.Append (Q.Limbs, Limb (Qv (J)));
         end loop;
         Normalize (Q);

         -- Unnormalize remainder U (0 .. Nb - 1) >> S into R
         R := Zero;
         Limb_Vecs.Reserve_Capacity (R.Limbs, A95_Containers.Count_Type (Nb));
         if S = 0 then
            for I in 0 .. Nb - 1 loop
               Limb_Vecs.Append (R.Limbs, Limb (U (I)));
            end loop;
         else
            declare
               Inv_S : constant Natural := Base_Bits - S;
            begin
               for I in 0 .. Nb - 1 loop
                  declare
                     Lo : constant Unsigned_64 := Shift_Right (U (I), S);
                     Hi : Unsigned_64 := 0;
                  begin
                     if I + 1 < Nb then
                        Hi := Shift_Left (U (I + 1), Inv_S) and Limb_Mask;
                     end if;
                     Limb_Vecs.Append (R.Limbs, Limb (Lo or Hi));
                  end;
               end loop;
            end;
         end if;
         Normalize (R);
      end;
   end Div_Mod_Mag;

   function Shift_Left_Big (A : Big_Int; Bits : Natural) return Big_Int is
      Na         : constant Natural := Eff_Len (A);
      Word_Shift : constant Natural := Bits / Base_Bits;
      Bit_Shift  : constant Natural := Bits mod Base_Bits;
      Res        : Big_Int;
      Carry      : Unsigned_64 := 0;
   begin
      if Na = 0 then
         return Zero;
      end if;
      if Bits = 0 then
         return Copy_Big (A);
      end if;

      Res.Neg := A.Neg;
      Limb_Vecs.Reserve_Capacity (Res.Limbs, A95_Containers.Count_Type (Na + Word_Shift + 1));
      for I in 1 .. Word_Shift loop
         Limb_Vecs.Append (Res.Limbs, 0);
      end loop;

      for I in 1 .. Na loop
         declare
            Val : constant Unsigned_64 :=
              Shift_Left (Unsigned_64 (Limb_Vecs.Element (A.Limbs, I)), Bit_Shift) or Carry;
         begin
            Limb_Vecs.Append (Res.Limbs, Limb (Val and Limb_Mask));
            Carry := Shift_Right (Val, Base_Bits);
         end;
      end loop;

      if Carry /= 0 then
         Limb_Vecs.Append (Res.Limbs, Limb (Carry));
      end if;
      Normalize (Res);
      return Res;
   end Shift_Left_Big;

   function Bit_Len (A : Big_Int) return Natural is
      Na   : constant Natural := Eff_Len (A);
      Top  : Unsigned_32;
      Bits : Natural := 0;
   begin
      if Na = 0 then
         return 0;
      end if;
      Top := Unsigned_32 (Limb_Vecs.Element (A.Limbs, Na));
      while Top /= 0 loop
         Bits := Bits + 1;
         Top  := Shift_Right (Top, 1);
      end loop;
      return (Na - 1) * Base_Bits + Bits;
   end Bit_Len;

   function Safe_Den (R : Univ_Real) return Big_Int is
   begin
      if Is_Zero (R.Den) and then Is_Zero (R.Num) then
         return One;
      else
         return R.Den;
      end if;
   end Safe_Den;

   -- =========================================================================
   -- Big_Int Constructors & Conversions
   -- =========================================================================

   function Zero return Big_Int is
   begin
      return (Neg => False, Limbs => Limb_Vecs.Empty_Vector);
   end Zero;

   function One return Big_Int is
      R : Big_Int;
   begin
      Limb_Vecs.Append (R.Limbs, 1);
      return R;
   end One;

   function From_U64 (V : Unsigned_64) return Big_Int is
      T   : Unsigned_64 := V;
      Res : Big_Int;
   begin
      while T /= 0 loop
         Limb_Vecs.Append (Res.Limbs, Limb (T and Limb_Mask));
         T := Shift_Right (T, Base_Bits);
      end loop;
      return Res;
   end From_U64;

   function From_I64 (V : Integer_64) return Big_Int is
      Res : Big_Int;
   begin
      if V = 0 then
         return Zero;
      elsif V > 0 then
         return From_U64 (Unsigned_64 (V));
      elsif V = Integer_64'First then
         Res := From_U64 (16#8000_0000_0000_0000#);
         Res.Neg := True;
         return Res;
      else
         Res := From_U64 (Unsigned_64 (-V));
         Res.Neg := True;
         return Res;
      end if;
   end From_I64;

   function Is_Zero (A : Big_Int) return Boolean is
   begin
      return Eff_Len (A) = 0;
   end Is_Zero;

   function Is_Neg (A : Big_Int) return Boolean is
   begin
      return A.Neg and then not Is_Zero (A);
   end Is_Neg;

   procedure Mag_To_U64_If_Fits
     (A    : Big_Int;
      Val  : out Unsigned_64;
      Fits : out Boolean)
   is
      Na  : constant Natural := Eff_Len (A);
      Acc : Unsigned_64 := 0;
   begin
      Val  := 0;
      Fits := False;
      if Na = 0 then
         Fits := True;
         return;
      elsif Na > 3 then
         return;
      elsif Na = 3 and then Limb_Vecs.Element (A.Limbs, 3) > 15 then
         return;
      end if;

      if Na >= 1 then
         Acc := Acc or Unsigned_64 (Limb_Vecs.Element (A.Limbs, 1));
      end if;
      if Na >= 2 then
         Acc := Acc or Shift_Left (Unsigned_64 (Limb_Vecs.Element (A.Limbs, 2)), 30);
      end if;
      if Na >= 3 then
         Acc := Acc or Shift_Left (Unsigned_64 (Limb_Vecs.Element (A.Limbs, 3)), 60);
      end if;
      Val  := Acc;
      Fits := True;
   end Mag_To_U64_If_Fits;

   function Fits_U64 (A : Big_Int) return Boolean is
      Dummy : Unsigned_64;
      Ok    : Boolean;
   begin
      if Is_Neg (A) then
         return False;
      end if;
      Mag_To_U64_If_Fits (A, Dummy, Ok);
      return Ok;
   end Fits_U64;

   function Fits_I64 (A : Big_Int) return Boolean is
      Mag : Unsigned_64;
      Ok  : Boolean;
   begin
      if Is_Zero (A) then
         return True;
      end if;
      Mag_To_U64_If_Fits (A, Mag, Ok);
      if not Ok then
         return False;
      end if;
      if A.Neg then
         return Mag <= 16#8000_0000_0000_0000#;
      else
         return Mag <= 16#7FFF_FFFF_FFFF_FFFF#;
      end if;
   end Fits_I64;

   function To_U64 (A : Big_Int) return Unsigned_64 is
      Mag : Unsigned_64;
      Ok  : Boolean;
   begin
      if Is_Neg (A) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "Big_Int out of Unsigned_64 range");
      end if;
      Mag_To_U64_If_Fits (A, Mag, Ok);
      if not Ok then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "Big_Int out of Unsigned_64 range");
      end if;
      return Mag;
   end To_U64;

   function To_I64 (A : Big_Int) return Integer_64 is
      Mag : Unsigned_64;
      Ok  : Boolean;
   begin
      if Is_Zero (A) then
         return 0;
      end if;
      Mag_To_U64_If_Fits (A, Mag, Ok);
      if not Ok then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "Big_Int out of Integer_64 range");
      end if;
      if A.Neg then
         if Mag = 16#8000_0000_0000_0000# then
            return Integer_64'First;
         elsif Mag < 16#8000_0000_0000_0000# then
            return -Integer_64 (Mag);
         else
            Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "Big_Int out of Integer_64 range");
         end if;
      else
         if Mag <= 16#7FFF_FFFF_FFFF_FFFF# then
            return Integer_64 (Mag);
         else
            Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "Big_Int out of Integer_64 range");
         end if;
      end if;
   end To_I64;

   function To_F64 (A : Big_Int) return IEEE_Float_64 is
   begin
      return To_F64 (From_Big_Int (A));
   end To_F64;

   function Image (A : Big_Int) return String is
      Chunk_Base : constant Unsigned_32 := 1_000_000_000;
      package U32_Vecs is new A95_Containers.Vectors (Positive, Unsigned_32);
      Chunks : U32_Vecs.Vector;
      Cur    : Big_Int := abs A;
      Q      : Big_Int;
      Rem32  : Unsigned_32;
      Out_S  : Unbounded_String;
   begin
      if Is_Zero (A) then
         return "0";
      end if;

      while not Is_Zero (Cur) loop
         Div_Mod_Small (Cur, Chunk_Base, Q, Rem32);
         U32_Vecs.Append (Chunks, Rem32);
         Cur := Q;
      end loop;

      if A.Neg then
         Append (Out_S, '-');
      end if;

      for I in reverse 1 .. Natural (U32_Vecs.Length (Chunks)) loop
         declare
            V   : Unsigned_32 := U32_Vecs.Element (Chunks, I);
            Buf : String (1 .. 9) := (others => '0');
         begin
            for Pos in reverse 1 .. 9 loop
               Buf (Pos) := Character'Val (Character'Pos ('0') + Natural (V mod 10));
               V := V / 10;
            end loop;

            if I = Natural (U32_Vecs.Length (Chunks)) then
               declare
                  First_NZ : Positive := 1;
               begin
                  while First_NZ < 9 and then Buf (First_NZ) = '0' loop
                     First_NZ := First_NZ + 1;
                  end loop;
                  Append (Out_S, Buf (First_NZ .. 9));
               end;
            else
               Append (Out_S, Buf);
            end if;
         end;
      end loop;

      return To_String (Out_S);
   end Image;

   -- =========================================================================
   -- Big_Int Arithmetic & Comparisons
   -- =========================================================================

   function "=" (A, B : Big_Int) return Boolean is
      Za : constant Boolean := Is_Zero (A);
      Zb : constant Boolean := Is_Zero (B);
   begin
      if Za and then Zb then
         return True;
      elsif Za or else Zb then
         return False;
      else
         return A.Neg = B.Neg and then Cmp_Mag (A, B) = 0;
      end if;
   end "=";

   function "<" (A, B : Big_Int) return Boolean is
      Na : constant Boolean := Is_Neg (A);
      Nb : constant Boolean := Is_Neg (B);
   begin
      if Na /= Nb then
         return Na;
      end if;
      if Na then
         return Cmp_Mag (A, B) > 0;
      else
         return Cmp_Mag (A, B) < 0;
      end if;
   end "<";

   function "<=" (A, B : Big_Int) return Boolean is
   begin
      return not (B < A);
   end "<=";

   function ">" (A, B : Big_Int) return Boolean is
   begin
      return B < A;
   end ">";

   function ">=" (A, B : Big_Int) return Boolean is
   begin
      return not (A < B);
   end ">=";

   function "-" (A : Big_Int) return Big_Int is
      Res : Big_Int := Copy_Big (A);
   begin
      Normalize (Res);
      if not Is_Zero (Res) then
         Res.Neg := not Res.Neg;
      end if;
      return Res;
   end "-";

   function "abs" (A : Big_Int) return Big_Int is
      Res : Big_Int := Copy_Big (A);
   begin
      Normalize (Res);
      Res.Neg := False;
      return Res;
   end "abs";

   function "+" (A, B : Big_Int) return Big_Int is
      Res : Big_Int;
      Cmp : Integer;
   begin
      if Is_Zero (A) then
         Res := Copy_Big (B);
         Normalize (Res);
         return Res;
      elsif Is_Zero (B) then
         Res := Copy_Big (A);
         Normalize (Res);
         return Res;
      end if;

      if A.Neg = B.Neg then
         Res := Add_Mag (A, B);
         Res.Neg := A.Neg and then not Is_Zero (Res);
         return Res;
      else
         Cmp := Cmp_Mag (A, B);
         if Cmp = 0 then
            return Zero;
         elsif Cmp > 0 then
            Res := Sub_Mag (A, B);
            Res.Neg := A.Neg and then not Is_Zero (Res);
            return Res;
         else
            Res := Sub_Mag (A => B, B => A);
            Res.Neg := B.Neg and then not Is_Zero (Res);
            return Res;
         end if;
      end if;
   end "+";

   function "-" (A, B : Big_Int) return Big_Int is
   begin
      return A + (-B);
   end "-";

   function "*" (A, B : Big_Int) return Big_Int is
      Res : Big_Int;
   begin
      if Is_Zero (A) or else Is_Zero (B) then
         return Zero;
      end if;
      Res := Mul_Mag (A, B);
      Res.Neg := (A.Neg /= B.Neg) and then not Is_Zero (Res);
      return Res;
   end "*";

   function "/" (A, B : Big_Int) return Big_Int is
      Q, R : Big_Int;
   begin
      if Is_Zero (B) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "division by zero");
      end if;
      Div_Mod_Mag (A, B, Q, R);
      Q.Neg := (A.Neg /= B.Neg) and then not Is_Zero (Q);
      return Q;
   end "/";

   function "rem" (A, B : Big_Int) return Big_Int is
      Q, R : Big_Int;
   begin
      if Is_Zero (B) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "rem by zero");
      end if;
      Div_Mod_Mag (A, B, Q, R);
      R.Neg := A.Neg and then not Is_Zero (R);
      return R;
   end "rem";

   function "mod" (A, B : Big_Int) return Big_Int is
      Q, R : Big_Int;
   begin
      if Is_Zero (B) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "mod by zero");
      end if;
      Div_Mod_Mag (A, B, Q, R);
      if Is_Zero (R) then
         return Zero;
      end if;
      if A.Neg = B.Neg then
         R.Neg := B.Neg;
         return R;
      else
         declare
            Res : Big_Int := Sub_Mag (B, R);
         begin
            Res.Neg := B.Neg and then not Is_Zero (Res);
            return Res;
         end;
      end if;
   end "mod";

   function "**" (A : Big_Int; Exp : Natural) return Big_Int is
      Res      : Big_Int := One;
      Base_Val : Big_Int := Copy_Big (A);
      E        : Natural := Exp;
   begin
      Normalize (Base_Val);
      while E > 0 loop
         if (E mod 2) = 1 then
            Res := Res * Base_Val;
         end if;
         E := E / 2;
         if E > 0 then
            Base_Val := Base_Val * Base_Val;
         end if;
      end loop;
      return Res;
   end "**";

   function GCD (A, B : Big_Int) return Big_Int is
      X    : Big_Int := abs A;
      Y    : Big_Int := abs B;
      Q, R : Big_Int;
   begin
      while not Is_Zero (Y) loop
         Div_Mod_Mag (X, Y, Q, R);
         X := Y;
         Y := R;
      end loop;
      return X;
   end GCD;

   -- =========================================================================
   -- Numeric Literal Parsing Helpers
   -- =========================================================================

   function Digit_Value (C : Character) return Integer is
   begin
      case C is
         when '0' .. '9' =>
            return Character'Pos (C) - Character'Pos ('0');
         when 'A' .. 'F' =>
            return 10 + Character'Pos (C) - Character'Pos ('A');
         when 'a' .. 'f' =>
            return 10 + Character'Pos (C) - Character'Pos ('a');
         when others =>
            return -1;
      end case;
   end Digit_Value;

   -- Parse a sequence of digits in base `Num_Base` with single underscores
   -- allowed strictly between digits. Updates Pos past the parsed digits.
   procedure Parse_Digits
     (Img      : String;
      Pos      : in out Positive;
      Num_Base : Positive;
      Is_Based : Boolean;
      Acc      : in out Big_Int;
      Count    : out Natural;
      Ok       : out Boolean)
   is
      Last      : constant Natural := Img'Last;
      Base_Big  : constant Big_Int := From_U64 (Unsigned_64 (Num_Base));
      Prev_Und  : Boolean := False;
      Digit_Cnt : Natural := 0;
   begin
      Count := 0;
      Ok    := False;

      if Pos > Last then
         return;
      end if;

      -- First character must be a valid digit (no leading underscore)
      declare
         D0 : constant Integer := Digit_Value (Img (Pos));
      begin
         if D0 < 0 or else D0 >= Num_Base then
            return;
         end if;
      end;

      while Pos <= Last loop
         declare
            C : constant Character := Img (Pos);
         begin
            if C = '_' then
               if Prev_Und then
                  return; -- consecutive underscores
               end if;
               Prev_Und := True;
               Pos := Pos + 1;
            else
               declare
                  D : constant Integer := Digit_Value (C);
               begin
                  if D >= 0 and then D < Num_Base then
                     Acc := Acc * Base_Big + From_U64 (Unsigned_64 (D));
                     Digit_Cnt := Digit_Cnt + 1;
                     Prev_Und := False;
                     Pos := Pos + 1;
                  elsif Is_Based and then D >= Num_Base then
                     -- Extended digit out of range for base
                     return;
                  else
                     exit;
                  end if;
               end;
            end if;
         end;
      end loop;

      if Prev_Und or else Digit_Cnt = 0 then
         return; -- trailing underscore or no digits
      end if;

      Count := Digit_Cnt;
      Ok    := True;
   end Parse_Digits;

   procedure Parse_Exponent
     (Img       : String;
      Pos       : in out Positive;
      Allow_Neg : Boolean;
      Exp_Neg   : out Boolean;
      Exp_Val   : out Big_Int;
      Ok        : out Boolean)
   is
      Last : constant Natural := Img'Last;
      Cnt  : Natural;
      Sub_Ok : Boolean;
   begin
      Exp_Neg := False;
      Exp_Val := Zero;
      Ok      := False;

      if Pos > Last or else (Img (Pos) /= 'E' and then Img (Pos) /= 'e') then
         return;
      end if;
      Pos := Pos + 1;

      if Pos <= Last then
         if Img (Pos) = '+' then
            Pos := Pos + 1;
         elsif Img (Pos) = '-' then
            if not Allow_Neg then
               return;
            end if;
            Exp_Neg := True;
            Pos := Pos + 1;
         end if;
      end if;

      Parse_Digits (Img, Pos, 10, False, Exp_Val, Cnt, Sub_Ok);
      if not Sub_Ok or else Cnt = 0 then
         return;
      end if;

      Ok := True;
   end Parse_Exponent;

   -- Parse leading decimal integer or based integer prefix (`base#based_int`
   -- or RM J.2 `base:based_int`, stopping before any `.` or closing `#`/`:`).
   procedure Parse_Leading_Base_And_Int
     (Img         : String;
      Pos         : in out Positive;
      Num_Base    : out Positive;
      Mant        : out Big_Int;
      Is_Based    : out Boolean;
      Based_Delim : out Character;
      Ok          : out Boolean)
   is
      Last    : constant Natural := Img'Last;
      First_N : Big_Int := Zero;
      Cnt     : Natural;
      Sub_Ok  : Boolean;
   begin
      Num_Base    := 10;
      Mant        := Zero;
      Is_Based    := False;
      Based_Delim := '#';
      Ok          := False;

      if Img'Length = 0 then
         return;
      end if;

      Parse_Digits (Img, Pos, 10, False, First_N, Cnt, Sub_Ok);
      if not Sub_Ok then
         return;
      end if;

      if Pos <= Last and then (Img (Pos) = '#' or else Img (Pos) = ':') then
         -- Based literal (RM 2.4.2 / RM J.2 alternate ':' delimiter)
         Is_Based    := True;
         Based_Delim := Img (Pos);
         if not Fits_U64 (First_N) then
            return;
         end if;
         declare
            B_U64 : constant Unsigned_64 := To_U64 (First_N);
         begin
            if B_U64 < 2 or else B_U64 > 16 then
               return;
            end if;
            Num_Base := Positive (B_U64);
         end;

         Pos := Pos + 1; -- skip '#' or ':'
         Parse_Digits (Img, Pos, Num_Base, True, Mant, Cnt, Sub_Ok);
         if not Sub_Ok then
            return;
         end if;
      else
         Mant := First_N;
      end if;

      Ok := True;
   end Parse_Leading_Base_And_Int;

   procedure Parse_Ada_Int
     (Img : String;
      Val : out Big_Int;
      Ok  : out Boolean)
   is
      Pos         : Positive := Img'First;
      Last        : constant Natural := Img'Last;
      Sub_Ok      : Boolean;
      Num_Base    : Positive;
      Mant        : Big_Int;
      Is_Based    : Boolean;
      Based_Delim : Character;
      Exp_Neg     : Boolean := False;
      Exp_Big     : Big_Int := Zero;
      Has_Exp     : Boolean := False;
   begin
      Val := Zero;
      Ok  := False;

      Parse_Leading_Base_And_Int
        (Img, Pos, Num_Base, Mant, Is_Based, Based_Delim, Sub_Ok);
      if not Sub_Ok then
         return;
      end if;

      if Is_Based then
         if Pos > Last or else Img (Pos) /= Based_Delim then
            return;
         end if;
         Pos := Pos + 1; -- skip closing '#' or ':'
      end if;

      if Pos <= Last and then (Img (Pos) = 'E' or else Img (Pos) = 'e') then
         Parse_Exponent (Img, Pos, Allow_Neg => False,
                         Exp_Neg => Exp_Neg, Exp_Val => Exp_Big, Ok => Sub_Ok);
         if not Sub_Ok then
            return;
         end if;
         Has_Exp := True;
      end if;

      if Pos <= Last then
         return; -- trailing junk
      end if;

      if not Has_Exp or else Is_Zero (Exp_Big) or else Is_Zero (Mant) then
         Val := Mant;
         Ok  := True;
         return;
      end if;

      if not Fits_U64 (Exp_Big) or else To_U64 (Exp_Big) > Unsigned_64 (Max_Parse_Exp) then
         return;
      end if;

      declare
         E : constant Natural := Natural (To_U64 (Exp_Big));
      begin
         Val := Mant * (From_U64 (Unsigned_64 (Num_Base)) ** E);
         Ok  := True;
      end;
   end Parse_Ada_Int;

   -- =========================================================================
   -- Univ_Real Constructors & Conversions
   -- =========================================================================

   function Real_Zero return Univ_Real is
   begin
      return (Num => Zero, Den => One);
   end Real_Zero;

   function Real_One return Univ_Real is
   begin
      return (Num => One, Den => One);
   end Real_One;

   function Make_Real (N, D : Big_Int) return Univ_Real is
      Num : Big_Int := Copy_Big (N);
      Den : Big_Int := Copy_Big (D);
      G   : Big_Int;
   begin
      Normalize (Num);
      Normalize (Den);
      if Is_Zero (Den) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "rational denominator is zero");
      end if;
      if Is_Zero (Num) then
         return Real_Zero;
      end if;
      if Den.Neg then
         Num := -Num;
         Den := -Den;
      end if;
      G := GCD (Num, Den);
      if G /= One then
         Num := Num / G;
         Den := Den / G;
      end if;
      return (Num => Num, Den => Den);
   end Make_Real;

   function From_Big_Int (A : Big_Int) return Univ_Real is
      N : Big_Int := Copy_Big (A);
   begin
      Normalize (N);
      return (Num => N, Den => One);
   end From_Big_Int;

   function From_I64_Real (V : Integer_64) return Univ_Real is
   begin
      return (Num => From_I64 (V), Den => One);
   end From_I64_Real;

   function From_F64 (V : IEEE_Float_64) return Univ_Real is
      Bits      : constant Unsigned_64 := F64_To_U64 (V);
      Sign      : constant Boolean := (Shift_Right (Bits, 63) and 1) /= 0;
      Exp_Bits  : constant Integer := Integer (Shift_Right (Bits, 52) and 16#7FF#);
      Frac_Bits : constant Unsigned_64 := Bits and 16#000F_FFFF_FFFF_FFFF#;
      Mant      : Unsigned_64;
      E         : Integer;
      Num, Den  : Big_Int;
   begin
      if Exp_Bits = 2047 then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "cannot convert non-finite IEEE_Float_64 to Univ_Real");
      end if;

      if Exp_Bits = 0 then
         if Frac_Bits = 0 then
            return Real_Zero;
         end if;
         Mant := Frac_Bits;
         E    := -1074;
      else
         Mant := Frac_Bits or 16#0010_0000_0000_0000#;
         E    := Exp_Bits - 1023 - 52;
      end if;

      -- Remove trailing binary zeros so gcd(Mant, 2**|E|) = 1 automatically
      while (Mant and 1) = 0 loop
         Mant := Shift_Right (Mant, 1);
         E    := E + 1;
      end loop;

      if E >= 0 then
         Num := Shift_Left_Big (From_U64 (Mant), Natural (E));
         Den := One;
      else
         Num := From_U64 (Mant);
         Den := Shift_Left_Big (One, Natural (-E));
      end if;

      if Sign then
         Num.Neg := True;
      end if;
      return (Num => Num, Den => Den);
   end From_F64;

   function To_F64 (R : Univ_Real) return IEEE_Float_64 is
      Sign_Bit : constant Unsigned_64 := 16#8000_0000_0000_0000#;
      Inf_Bits : constant Unsigned_64 := 16#7FF0_0000_0000_0000#;
      Neg      : Boolean;
      N, D     : Big_Int;
      Bn, Bd   : Natural;
      E, Exp   : Integer;
      Shift    : Integer;
      Scaled_N : Big_Int;
      Scaled_D : Big_Int;
      Q, Rem_B : Big_Int;
      Q_U64    : Unsigned_64;
      Cmp      : Integer;
      Bits     : Unsigned_64;
   begin
      if Is_Zero (R) then
         return 0.0;
      end if;

      Neg := Is_Neg (R);
      N   := abs R.Num;
      D   := Safe_Den (R);
      if Is_Zero (D) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "rational denominator is zero");
      end if;

      Bn := Bit_Len (N);
      Bd := Bit_Len (D);
      E  := Integer (Bn) - Integer (Bd);

      -- Determine exact floor(log2(N / D)) in {E - 1, E}
      if E >= 0 then
         Cmp := Cmp_Mag (N, Shift_Left_Big (D, Natural (E)));
      else
         Cmp := Cmp_Mag (Shift_Left_Big (N, Natural (-E)), D);
      end if;

      if Cmp < 0 then
         Exp := E - 1;
      else
         Exp := E;
      end if;

      if Exp > 1023 then
         Bits := Inf_Bits;
         if Neg then
            Bits := Bits or Sign_Bit;
         end if;
         return U64_To_F64 (Bits);
      elsif Exp < -1075 then
         return 0.0;
      end if;

      if Exp >= -1022 then
         Shift := 52 - Exp;
      else
         Shift := 1074;
      end if;

      if Shift >= 0 then
         Scaled_N := Shift_Left_Big (N, Natural (Shift));
         Scaled_D := D;
      else
         Scaled_N := N;
         Scaled_D := Shift_Left_Big (D, Natural (-Shift));
      end if;

      Div_Mod_Mag (Scaled_N, Scaled_D, Q, Rem_B);
      Q_U64 := To_U64 (Q);

      -- Round to nearest, ties to even
      Cmp := Cmp_Mag (Shift_Left_Big (Rem_B, 1), Scaled_D);
      if Cmp > 0 or else (Cmp = 0 and then (Q_U64 and 1) = 1) then
         Q_U64 := Q_U64 + 1;
      end if;

      if Exp >= -1022 then
         if Q_U64 = 16#0020_0000_0000_0000# then
            Q_U64 := 16#0010_0000_0000_0000#;
            Exp   := Exp + 1;
         end if;

         if Exp > 1023 then
            Bits := Inf_Bits;
         else
            Bits := Shift_Left (Unsigned_64 (Exp + 1023), 52)
              or (Q_U64 and 16#000F_FFFF_FFFF_FFFF#);
         end if;
      else
         if Q_U64 = 16#0010_0000_0000_0000# then
            -- Rounded up into smallest normal number (2**-1022)
            Bits := Shift_Left (Unsigned_64 (1), 52);
         else
            Bits := Q_U64;
         end if;
      end if;

      if Neg and then Bits /= 0 then
         Bits := Bits or Sign_Bit;
      end if;
      return U64_To_F64 (Bits);
   end To_F64;

   function Is_Zero (R : Univ_Real) return Boolean is
   begin
      return Is_Zero (R.Num);
   end Is_Zero;

   function Is_Neg (R : Univ_Real) return Boolean is
   begin
      return Is_Neg (R.Num);
   end Is_Neg;

   -- =========================================================================
   -- Univ_Real Rounding / Conversion to Big_Int
   -- =========================================================================

   function Trunc_To_Int (R : Univ_Real) return Big_Int is
   begin
      if Is_Zero (R) then
         return Zero;
      end if;
      return R.Num / Safe_Den (R);
   end Trunc_To_Int;

   -- Ada RM 4.6: half away from zero
   function Round_To_Int (R : Univ_Real) return Big_Int is
      D    : constant Big_Int := Safe_Den (R);
      Q, M : Big_Int;
   begin
      if Is_Zero (R) then
         return Zero;
      end if;
      Div_Mod_Mag (R.Num, D, Q, M);
      if Cmp_Mag (Shift_Left_Big (M, 1), D) >= 0 then
         Q := Q + One;
      end if;
      Q.Neg := Is_Neg (R) and then not Is_Zero (Q);
      return Q;
   end Round_To_Int;

   function Floor_To_Int (R : Univ_Real) return Big_Int is
      D    : constant Big_Int := Safe_Den (R);
      Q, M : Big_Int;
   begin
      if Is_Zero (R) then
         return Zero;
      end if;
      Div_Mod_Mag (R.Num, D, Q, M);
      if not Is_Neg (R) then
         return Q;
      else
         if Is_Zero (M) then
            Q.Neg := not Is_Zero (Q);
            return Q;
         else
            Q := Q + One;
            Q.Neg := True;
            return Q;
         end if;
      end if;
   end Floor_To_Int;

   function Ceil_To_Int (R : Univ_Real) return Big_Int is
      D    : constant Big_Int := Safe_Den (R);
      Q, M : Big_Int;
   begin
      if Is_Zero (R) then
         return Zero;
      end if;
      Div_Mod_Mag (R.Num, D, Q, M);
      if Is_Neg (R) then
         Q.Neg := not Is_Zero (Q);
         return Q;
      else
         if Is_Zero (M) then
            return Q;
         else
            return Q + One;
         end if;
      end if;
   end Ceil_To_Int;

   -- =========================================================================
   -- Univ_Real Arithmetic & Comparisons
   -- =========================================================================

   function "=" (A, B : Univ_Real) return Boolean is
   begin
      return A.Num * Safe_Den (B) = B.Num * Safe_Den (A);
   end "=";

   function "<" (A, B : Univ_Real) return Boolean is
   begin
      return A.Num * Safe_Den (B) < B.Num * Safe_Den (A);
   end "<";

   function "<=" (A, B : Univ_Real) return Boolean is
   begin
      return not (B < A);
   end "<=";

   function ">" (A, B : Univ_Real) return Boolean is
   begin
      return B < A;
   end ">";

   function ">=" (A, B : Univ_Real) return Boolean is
   begin
      return not (A < B);
   end ">=";

   function "-" (A : Univ_Real) return Univ_Real is
   begin
      if Is_Zero (A) then
         return Real_Zero;
      end if;
      return (Num => -A.Num, Den => Copy_Big (Safe_Den (A)));
   end "-";

   function "abs" (A : Univ_Real) return Univ_Real is
   begin
      if Is_Zero (A) then
         return Real_Zero;
      end if;
      return (Num => abs A.Num, Den => Copy_Big (Safe_Den (A)));
   end "abs";

   function "+" (A, B : Univ_Real) return Univ_Real is
      Da : constant Big_Int := Safe_Den (A);
      Db : constant Big_Int := Safe_Den (B);
   begin
      return Make_Real (A.Num * Db + B.Num * Da, Da * Db);
   end "+";

   function "-" (A, B : Univ_Real) return Univ_Real is
      Da : constant Big_Int := Safe_Den (A);
      Db : constant Big_Int := Safe_Den (B);
   begin
      return Make_Real (A.Num * Db - B.Num * Da, Da * Db);
   end "-";

   function "*" (A, B : Univ_Real) return Univ_Real is
      Da : constant Big_Int := Safe_Den (A);
      Db : constant Big_Int := Safe_Den (B);
   begin
      if Is_Zero (A) or else Is_Zero (B) then
         return Real_Zero;
      end if;
      return Make_Real (A.Num * B.Num, Da * Db);
   end "*";

   function "/" (A, B : Univ_Real) return Univ_Real is
      Da : constant Big_Int := Safe_Den (A);
      Db : constant Big_Int := Safe_Den (B);
   begin
      if Is_Zero (B) then
         Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "real division by zero");
      end if;
      if Is_Zero (A) then
         return Real_Zero;
      end if;
      return Make_Real (A.Num * Db, Da * B.Num);
   end "/";

   function "**" (A : Univ_Real; Exp : Integer) return Univ_Real is
      Da : constant Big_Int := Safe_Den (A);
   begin
      if Exp = 0 then
         return Real_One;
      elsif Exp > 0 then
         if Is_Zero (A) then
            return Real_Zero;
         end if;
         return Make_Real (A.Num ** Natural (Exp), Da ** Natural (Exp));
      else
         if Is_Zero (A) then
            Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "zero raised to negative power");
         end if;
         if Exp = Integer'First then
            Ada.Exceptions.Raise_Exception (Constraint_Error'Identity, "exponent out of range");
         end if;
         declare
            Pos_E : constant Natural := Natural (-Exp);
            Inv   : constant Univ_Real := Make_Real (Da, A.Num);
         begin
            return Make_Real (Inv.Num ** Pos_E, Inv.Den ** Pos_E);
         end;
      end if;
   end "**";

   -- =========================================================================
   -- Parse Ada 95 Real Literal
   -- =========================================================================

   procedure Parse_Ada_Real
     (Img : String;
      Val : out Univ_Real;
      Ok  : out Boolean)
   is
      Pos         : Positive := Img'First;
      Last        : constant Natural := Img'Last;
      Frac_Cnt    : Natural := 0;
      Sub_Ok      : Boolean;
      Num_Base    : Positive;
      Mant        : Big_Int;
      Is_Based    : Boolean;
      Based_Delim : Character;
      Exp_Neg     : Boolean := False;
      Exp_Big     : Big_Int := Zero;
      Has_Exp     : Boolean := False;
   begin
      Val := Real_Zero;
      Ok  := False;

      Parse_Leading_Base_And_Int
        (Img, Pos, Num_Base, Mant, Is_Based, Based_Delim, Sub_Ok);
      if not Sub_Ok then
         return;
      end if;

      -- Require '.' followed by fractional digits
      if Pos > Last or else Img (Pos) /= '.' then
         return;
      end if;
      Pos := Pos + 1;

      Parse_Digits (Img, Pos, Num_Base, Is_Based, Mant, Frac_Cnt, Sub_Ok);
      if not Sub_Ok or else Frac_Cnt = 0 then
         return;
      end if;

      if Is_Based then
         if Pos > Last or else Img (Pos) /= Based_Delim then
            return;
         end if;
         Pos := Pos + 1;
      end if;

      if Pos <= Last and then (Img (Pos) = 'E' or else Img (Pos) = 'e') then
         Parse_Exponent (Img, Pos, Allow_Neg => True,
                         Exp_Neg => Exp_Neg, Exp_Val => Exp_Big, Ok => Sub_Ok);
         if not Sub_Ok then
            return;
         end if;
         Has_Exp := True;
      end if;

      if Pos <= Last then
         return; -- trailing junk
      end if;

      if Is_Zero (Mant) then
         Val := Real_Zero;
         Ok  := True;
         return;
      end if;

      declare
         Signed_Exp : Integer_64 := 0;
         Net_Exp    : Integer_64;
      begin
         if Has_Exp then
            if not Fits_U64 (Exp_Big)
               or else To_U64 (Exp_Big) > Unsigned_64 (Max_Parse_Exp)
            then
               return;
            end if;
            Signed_Exp := Integer_64 (To_U64 (Exp_Big));
            if Exp_Neg then
               Signed_Exp := -Signed_Exp;
            end if;
         end if;

         Net_Exp := Signed_Exp - Integer_64 (Frac_Cnt);

         if abs Net_Exp > Integer_64 (Max_Parse_Exp) then
            return;
         end if;

         if Net_Exp >= 0 then
            Val := Make_Real
              (Mant * (From_U64 (Unsigned_64 (Num_Base)) ** Natural (Net_Exp)),
               One);
         else
            Val := Make_Real
              (Mant,
               From_U64 (Unsigned_64 (Num_Base)) ** Natural (-Net_Exp));
         end if;
         Ok := True;
      end;
   end Parse_Ada_Real;

   -- =========================================================================
   -- Static_Val Convenience Constructors
   -- =========================================================================

   function Make_SV_Int (V : Big_Int) return Static_Val is
   begin
      return
        (Kind     => SV_Int,
         Int_Val  => V,
         Real_Val => Real_Zero,
         Enum_Pos => 0,
         Str_Val  => Null_Unbounded_String);
   end Make_SV_Int;

   function Make_SV_Int (V : Integer_64) return Static_Val is
   begin
      return Make_SV_Int (From_I64 (V));
   end Make_SV_Int;

   function Make_SV_Real (V : Univ_Real) return Static_Val is
   begin
      return
        (Kind     => SV_Real,
         Int_Val  => Zero,
         Real_Val => V,
         Enum_Pos => 0,
         Str_Val  => Null_Unbounded_String);
   end Make_SV_Real;

   function Make_SV_Enum (Pos : Integer_64) return Static_Val is
   begin
      return
        (Kind     => SV_Enum,
         Int_Val  => Zero,
         Real_Val => Real_Zero,
         Enum_Pos => Pos,
         Str_Val  => Null_Unbounded_String);
   end Make_SV_Enum;

   function Make_SV_String (S : String) return Static_Val is
   begin
      return
        (Kind     => SV_String,
         Int_Val  => Zero,
         Real_Val => Real_Zero,
         Enum_Pos => 0,
         Str_Val  => To_Unbounded_String (S));
   end Make_SV_String;

end A95_Univ;
