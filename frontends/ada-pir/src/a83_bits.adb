-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with Unchecked_Conversion;

package body A83_Bits is

   Pow2_32 : constant Long_Integer := 4_294_967_296;
   Pow2_31 : constant Long_Integer := 2_147_483_648;
   Pow2_16 : constant Long_Integer := 65_536;

   type Pow2_Arr is array (0 .. 31) of Long_Integer;
   Pow2 : constant Pow2_Arr :=
     (1, 2, 4, 8, 16, 32, 64, 128,
      256, 512, 1024, 2048, 4096, 8192, 16384, 32768,
      65536, 131072, 262144, 524288, 1048576, 2097152, 4194304, 8388608,
      16777216, 33554432, 67108864, 134217728, 268435456, 536870912, 1073741824, 2147483648);

   function F64_Bits_To_I64 is new Unchecked_Conversion (Long_Float, Long_Integer);
   function I64_Bits_To_F64 is new Unchecked_Conversion (Long_Integer, Long_Float);

   function U32_Mod (V : Long_Integer) return Unsigned_32 is
      R : Long_Integer;
   begin
      if V >= 0 then
         return V mod Pow2_32;
      else
         R := (V - Long_Integer'First) mod Pow2_32;
         return R;
      end if;
   end U32_Mod;

   function U32_And (A, B : Unsigned_32) return Unsigned_32 is
      X   : Unsigned_32 := A;
      Y   : Unsigned_32 := B;
      Res : Unsigned_32 := 0;
      Bit : Long_Integer := 1;
   begin
      while X /= 0 and then Y /= 0 loop
         if (X mod 2) = 1 and then (Y mod 2) = 1 then
            Res := Res + Bit;
         end if;
         X := X / 2;
         Y := Y / 2;
         Bit := Bit * 2;
      end loop;
      return Res;
   end U32_And;

   function U32_Or (A, B : Unsigned_32) return Unsigned_32 is
      X   : Unsigned_32 := A;
      Y   : Unsigned_32 := B;
      Res : Unsigned_32 := 0;
      Bit : Long_Integer := 1;
   begin
      while X /= 0 and then Y /= 0 loop
         if (X mod 2) = 1 or else (Y mod 2) = 1 then
            Res := Res + Bit;
         end if;
         X := X / 2;
         Y := Y / 2;
         Bit := Bit * 2;
      end loop;
      if X /= 0 then
         Res := Res + X * Bit;
      elsif Y /= 0 then
         Res := Res + Y * Bit;
      end if;
      return Res;
   end U32_Or;

   function U32_Xor (A, B : Unsigned_32) return Unsigned_32 is
      X   : Unsigned_32 := A;
      Y   : Unsigned_32 := B;
      Res : Unsigned_32 := 0;
      Bit : Long_Integer := 1;
   begin
      while X /= 0 and then Y /= 0 loop
         if (X mod 2) /= (Y mod 2) then
            Res := Res + Bit;
         end if;
         X := X / 2;
         Y := Y / 2;
         Bit := Bit * 2;
      end loop;
      if X /= 0 then
         Res := Res + X * Bit;
      elsif Y /= 0 then
         Res := Res + Y * Bit;
      end if;
      return Res;
   end U32_Xor;

   function U32_Shl (A : Unsigned_32; N : Natural) return Unsigned_32 is
   begin
      if N = 0 then
         return A;
      elsif N >= 32 then
         return 0;
      else
         return (A mod Pow2 (32 - N)) * Pow2 (N);
      end if;
   end U32_Shl;

   function U32_Shr (A : Unsigned_32; N : Natural) return Unsigned_32 is
   begin
      if N >= 32 then
         return 0;
      else
         return A / Pow2 (N);
      end if;
   end U32_Shr;

   function U32_Hash (K : Unsigned_32) return Natural is
      H : Long_Integer := K;
   begin
      H := ((H mod 2_147_483_647) * 265_443_576 + H / 16) mod 2_147_483_647;
      if H < 0 then
         H := -H;
      end if;
      return Natural (H);
   end U32_Hash;

   function To_U64 (V : Long_Integer) return Unsigned_64 is
   begin
      return U64_Mod (V);
   end To_U64;

   function U64_Mod (V : Long_Integer) return Unsigned_64 is
      Adj : Long_Integer;
   begin
      if V >= 0 then
         return (Lo => V mod Pow2_32, Hi => V / Pow2_32);
      else
         Adj := V - Long_Integer'First;
         return (Lo => Adj mod Pow2_32, Hi => Pow2_31 + Adj / Pow2_32);
      end if;
   end U64_Mod;

   function To_I64 (U : Unsigned_64) return Integer_64 is
   begin
      if U.Hi < Pow2_31 then
         return U.Hi * Pow2_32 + U.Lo;
      else
         return Long_Integer'First + (U.Hi - Pow2_31) * Pow2_32 + U.Lo;
      end if;
   end To_I64;

   function U64_From_Halves (Hi, Lo : Unsigned_32) return Unsigned_64 is
   begin
      return (Lo => Lo, Hi => Hi);
   end U64_From_Halves;

   function U64_Hash (K : Unsigned_64) return Natural is
      H : Long_Integer := (K.Lo + K.Hi * 31) mod 2_147_483_647;
   begin
      H := (H * 1_664_525 + 1_013_904_223) mod 2_147_483_647;
      if H < 0 then
         H := -H;
      end if;
      return Natural (H);
   end U64_Hash;

   function F64_To_U64 (V : Long_Float) return Unsigned_64 is
   begin
      return U64_Mod (F64_Bits_To_I64 (V));
   end F64_To_U64;

   function U64_To_F64 (U : Unsigned_64) return Long_Float is
   begin
      return I64_Bits_To_F64 (To_I64 (U));
   end U64_To_F64;

   function Is_Finite_F64 (V : IEEE_Float_64) return Boolean is
      Bits : constant Unsigned_64 := F64_To_U64 (V);
   begin
      return U32_And (Bits.Hi, 16#7FF0_0000#) /= 16#7FF0_0000#;
   end Is_Finite_F64;

   function F64_Neg_Zero return IEEE_Float_64 is
   begin
      return U64_To_F64 (U64_From_Halves (16#8000_0000#, 0));
   end F64_Neg_Zero;

   function F64_Floor (V : IEEE_Float_64) return IEEE_Float_64 is
      I : Long_Integer;
      F : IEEE_Float_64;
   begin
      if V = 0.0 or else not (V = V)
        or else V >= 4503599627370496.0 or else V <= -4503599627370496.0
      then
         return V;
      end if;
      I := Long_Integer (V);
      F := IEEE_Float_64 (I);
      if F > V then
         F := F - 1.0;
      elsif F + 1.0 <= V then
         F := F + 1.0;
      end if;
      return F;
   end F64_Floor;

   function F64_Ceiling (V : IEEE_Float_64) return IEEE_Float_64 is
      I : Long_Integer;
      F : IEEE_Float_64;
   begin
      if V = 0.0 or else not (V = V)
        or else V >= 4503599627370496.0 or else V <= -4503599627370496.0
      then
         return V;
      end if;
      I := Long_Integer (V);
      F := IEEE_Float_64 (I);
      if F < V then
         F := F + 1.0;
      elsif F - 1.0 >= V then
         F := F - 1.0;
      end if;
      if F = 0.0 and then V < 0.0 then
         return F64_Neg_Zero;
      end if;
      return F;
   end F64_Ceiling;

   function F64_Rounding (V : IEEE_Float_64) return IEEE_Float_64 is
      F : IEEE_Float_64;
   begin
      if V = 0.0 or else not (V = V)
        or else V >= 4503599627370496.0 or else V <= -4503599627370496.0
      then
         return V;
      end if;
      if V >= 0.0 then
         F := F64_Floor (V);
         if V - F >= 0.5 then
            return F + 1.0;
         else
            return F;
         end if;
      else
         F := F64_Ceiling (V);
         if F - V >= 0.5 then
            return F - 1.0;
         else
            return F;
         end if;
      end if;
   end F64_Rounding;

   function Min_Nat (A, B : Natural) return Natural is
   begin
      if A <= B then
         return A;
      else
         return B;
      end if;
   end Min_Nat;

   function Max_Nat (A, B : Natural) return Natural is
   begin
      if A >= B then
         return A;
      else
         return B;
      end if;
   end Max_Nat;

   function Min_Int (A, B : Integer) return Integer is
   begin
      if A <= B then
         return A;
      else
         return B;
      end if;
   end Min_Int;

   function Max_Int (A, B : Integer) return Integer is
   begin
      if A >= B then
         return A;
      else
         return B;
      end if;
   end Max_Int;

   function Min_I64 (A, B : Integer_64) return Integer_64 is
   begin
      if A <= B then
         return A;
      else
         return B;
      end if;
   end Min_I64;

   function Max_I64 (A, B : Integer_64) return Integer_64 is
   begin
      if A >= B then
         return A;
      else
         return B;
      end if;
   end Max_I64;

   function "+" (A, B : Unsigned_64) return Unsigned_64 is
      Sum_Lo : Long_Integer := A.Lo + B.Lo;
      Carry  : Long_Integer := 0;
      Sum_Hi : Long_Integer;
   begin
      if Sum_Lo >= Pow2_32 then
         Sum_Lo := Sum_Lo - Pow2_32;
         Carry := 1;
      end if;
      Sum_Hi := (A.Hi + B.Hi + Carry) mod Pow2_32;
      return (Lo => Sum_Lo, Hi => Sum_Hi);
   end "+";

   function "-" (A, B : Unsigned_64) return Unsigned_64 is
      Diff_Lo : Long_Integer := A.Lo - B.Lo;
      Borrow  : Long_Integer := 0;
      Diff_Hi : Long_Integer;
   begin
      if Diff_Lo < 0 then
         Diff_Lo := Diff_Lo + Pow2_32;
         Borrow := 1;
      end if;
      Diff_Hi := A.Hi - B.Hi - Borrow;
      if Diff_Hi < 0 then
         Diff_Hi := Diff_Hi + Pow2_32;
      end if;
      return (Lo => Diff_Lo, Hi => Diff_Hi);
   end "-";

   function "*" (A, B : Unsigned_64) return Unsigned_64 is
      -- 16-bit limb multiplication mod 2**64
      A0 : constant Long_Integer := A.Lo mod Pow2_16;
      A1 : constant Long_Integer := A.Lo / Pow2_16;
      A2 : constant Long_Integer := A.Hi mod Pow2_16;
      A3 : constant Long_Integer := A.Hi / Pow2_16;
      B0 : constant Long_Integer := B.Lo mod Pow2_16;
      B1 : constant Long_Integer := B.Lo / Pow2_16;
      B2 : constant Long_Integer := B.Hi mod Pow2_16;
      B3 : constant Long_Integer := B.Hi / Pow2_16;
      P0, P1, P2, P3 : Long_Integer;
      C0, C1, C2     : Long_Integer;
      R0, R1, R2, R3 : Long_Integer;
   begin
      P0 := A0 * B0;
      R0 := P0 mod Pow2_16;
      C0 := P0 / Pow2_16;

      P1 := A0 * B1 + A1 * B0 + C0;
      R1 := P1 mod Pow2_16;
      C1 := P1 / Pow2_16;

      P2 := A0 * B2 + A1 * B1 + A2 * B0 + C1;
      R2 := P2 mod Pow2_16;
      C2 := P2 / Pow2_16;

      P3 := A0 * B3 + A1 * B2 + A2 * B1 + A3 * B0 + C2;
      R3 := P3 mod Pow2_16;

      return (Lo => R1 * Pow2_16 + R0, Hi => R3 * Pow2_16 + R2);
   end "*";

   procedure Div_Mod_U64 (A, B : Unsigned_64; Q_Out, R_Out : out Unsigned_64) is
      Q       : Unsigned_64 := U64_Zero;
      R       : Unsigned_64 := U64_Zero;
      Bit_Idx : Integer := 63;
      Bit_Val : Unsigned_32;
   begin
      if B = U64_Zero then
         raise Numeric_Error;
      end if;
      if A.Hi = 0 and then B.Hi = 0 then
         Q_Out := (Lo => A.Lo / B.Lo, Hi => 0);
         R_Out := (Lo => A.Lo mod B.Lo, Hi => 0);
         return;
      end if;
      if A.Hi < Pow2_31 and then B.Hi < Pow2_31 then
         declare
            AI : constant Long_Integer := A.Hi * Pow2_32 + A.Lo;
            BI : constant Long_Integer := B.Hi * Pow2_32 + B.Lo;
            QI : constant Long_Integer := AI / BI;
            RI : constant Long_Integer := AI mod BI;
         begin
            Q_Out := (Lo => QI mod Pow2_32, Hi => QI / Pow2_32);
            R_Out := (Lo => RI mod Pow2_32, Hi => RI / Pow2_32);
            return;
         end;
      end if;
      while Bit_Idx >= 0 loop
         R.Hi := (R.Hi mod Pow2_31) * 2 + (R.Lo / Pow2_31);
         R.Lo := (R.Lo mod Pow2_31) * 2;
         if Bit_Idx >= 32 then
            Bit_Val := (A.Hi / Pow2 (Bit_Idx - 32)) mod 2;
         else
            Bit_Val := (A.Lo / Pow2 (Bit_Idx)) mod 2;
         end if;
         if Bit_Val = 1 then
            R.Lo := R.Lo + 1;
         end if;
         if R >= B then
            R := R - B;
            if Bit_Idx >= 32 then
               Q.Hi := Q.Hi + Pow2 (Bit_Idx - 32);
            else
               Q.Lo := Q.Lo + Pow2 (Bit_Idx);
            end if;
         end if;
         Bit_Idx := Bit_Idx - 1;
      end loop;
      Q_Out := Q;
      R_Out := R;
   end Div_Mod_U64;

   function "/" (A, B : Unsigned_64) return Unsigned_64 is
      Q, R : Unsigned_64;
   begin
      Div_Mod_U64 (A, B, Q, R);
      return Q;
   end "/";

   function "mod" (A, B : Unsigned_64) return Unsigned_64 is
      Q, R : Unsigned_64;
   begin
      Div_Mod_U64 (A, B, Q, R);
      return R;
   end "mod";

   procedure Cancel_U64 (X, Y : in out Unsigned_64) is
      A : Unsigned_64 := X;
      B : Unsigned_64 := Y;
      T : Unsigned_64;
   begin
      while B /= U64_Zero loop
         T := A mod B;
         A := B;
         B := T;
      end loop;
      if A > U64_One then
         X := X / A;
         Y := Y / A;
      end if;
   end Cancel_U64;

   function "<" (A, B : Unsigned_64) return Boolean is
   begin
      if A.Hi /= B.Hi then
         return A.Hi < B.Hi;
      end if;
      return A.Lo < B.Lo;
   end "<";

   function "<=" (A, B : Unsigned_64) return Boolean is
   begin
      return not (B < A);
   end "<=";

   function ">" (A, B : Unsigned_64) return Boolean is
   begin
      return B < A;
   end ">";

   function ">=" (A, B : Unsigned_64) return Boolean is
   begin
      return not (A < B);
   end ">=";

   function Bit_And (A, B : Unsigned_64) return Unsigned_64 is
   begin
      return (Lo => U32_And (A.Lo, B.Lo), Hi => U32_And (A.Hi, B.Hi));
   end Bit_And;

   function Bit_Or (A, B : Unsigned_64) return Unsigned_64 is
   begin
      return (Lo => U32_Or (A.Lo, B.Lo), Hi => U32_Or (A.Hi, B.Hi));
   end Bit_Or;

   function Bit_Xor (A, B : Unsigned_64) return Unsigned_64 is
   begin
      return (Lo => U32_Xor (A.Lo, B.Lo), Hi => U32_Xor (A.Hi, B.Hi));
   end Bit_Xor;

   function Shift_Left (A : Unsigned_64; N : Natural) return Unsigned_64 is
   begin
      if N = 0 then
         return A;
      elsif N >= 64 then
         return U64_Zero;
      elsif N >= 32 then
         return (Lo => 0, Hi => U32_Shl (A.Lo, N - 32));
      else
         return (Lo => U32_Shl (A.Lo, N),
                 Hi => U32_Shl (A.Hi, N) + U32_Shr (A.Lo, 32 - N));
      end if;
   end Shift_Left;

   function Shift_Right (A : Unsigned_64; N : Natural) return Unsigned_64 is
   begin
      if N = 0 then
         return A;
      elsif N >= 64 then
         return U64_Zero;
      elsif N >= 32 then
         return (Lo => U32_Shr (A.Hi, N - 32), Hi => 0);
      else
         return (Lo => U32_Shr (A.Lo, N) + U32_Shl (A.Hi, 32 - N),
                 Hi => U32_Shr (A.Hi, N));
      end if;
   end Shift_Right;

end A83_Bits;
