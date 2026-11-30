-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Exact IEEE-754 binary64 <-> decimal conversion in pure Ada 83.
-- Uses stack-allocated base-2^30 big integers (zero libc/libm dependencies).

with Ada_Rt_Sys; use Ada_Rt_Sys;

package body Ada_Rt_Flt is

   LIMB_BITS : constant := 30;
   LIMB_BASE : constant := 1_073_741_824; -- 2^30
   LIMB_MASK : constant := 1_073_741_823; -- 2^30 - 1
   MAX_LIMB  : constant := 127;           -- 128 * 30 = 3840 bits

   type Limb_Arr is array (0 .. MAX_LIMB) of Integer;
   type Dec320   is array (0 .. 319) of Integer;

   type Big_Int is record
      Len : Integer;
      W   : Limb_Arr;
   end record;

   procedure Big_Zero (B : out Big_Int) is
   begin
      B.Len := 0;
      for I in 0 .. MAX_LIMB loop
         B.W (I) := 0;
      end loop;
   end Big_Zero;

   procedure Big_Trim (B : in out Big_Int) is
   begin
      while B.Len > 0 and then B.W (B.Len - 1) = 0 loop
         B.Len := B.Len - 1;
      end loop;
   end Big_Trim;

   procedure Big_Set_U64 (B : in out Big_Int; V : Long_Integer) is
      Lo, Mid, Hi : Long_Integer;
   begin
      Big_Zero (B);
      if V = 0 then
         return;
      end if;
      Lo  := Ada_Pir_And64 (V, LIMB_MASK);
      Mid := Ada_Pir_And64 (Ada_Pir_Shr64 (V, 30), LIMB_MASK);
      Hi  := Ada_Pir_Shr64 (V, 60);
      B.W (0) := Integer (Lo);
      B.W (1) := Integer (Mid);
      B.W (2) := Integer (Hi);
      B.Len   := 3;
      Big_Trim (B);
   end Big_Set_U64;

   procedure Big_Mul_Add (B : in out Big_Int; Mul : Long_Integer; Add_V : Long_Integer) is
      Carry : Long_Integer := Add_V;
      Prod  : Long_Integer;
   begin
      for I in 0 .. B.Len - 1 loop
         Prod    := Long_Integer (B.W (I)) * Mul + Carry;
         B.W (I) := Integer (Ada_Pir_And64 (Prod, LIMB_MASK));
         Carry   := Ada_Pir_Shr64 (Prod, LIMB_BITS);
      end loop;
      while Carry > 0 and then B.Len <= MAX_LIMB loop
         B.W (B.Len) := Integer (Ada_Pir_And64 (Carry, LIMB_MASK));
         B.Len       := B.Len + 1;
         Carry       := Ada_Pir_Shr64 (Carry, LIMB_BITS);
      end loop;
      Big_Trim (B);
   end Big_Mul_Add;

   procedure Big_Mul_Pow10 (B : in out Big_Int; Exp10 : Integer) is
      Rem_E : Integer := Exp10;
   begin
      while Rem_E >= 9 loop
         Big_Mul_Add (B, 1_000_000_000, 0);
         Rem_E := Rem_E - 9;
      end loop;
      while Rem_E > 0 loop
         Big_Mul_Add (B, 10, 0);
         Rem_E := Rem_E - 1;
      end loop;
   end Big_Mul_Pow10;

   procedure Big_Shl (B : in out Big_Int; Bits : Integer) is
      Wsh   : Integer;
      Bsh   : Integer;
      Carry : Long_Integer := 0;
      Val   : Long_Integer;
      New_L : Integer;
   begin
      if Bits <= 0 or else B.Len = 0 then
         return;
      end if;
      Wsh := Bits / LIMB_BITS;
      Bsh := Bits rem LIMB_BITS;
      if Wsh > 0 then
         New_L := B.Len + Wsh;
         if New_L > MAX_LIMB + 1 then
            New_L := MAX_LIMB + 1;
         end if;
         for I in reverse 0 .. New_L - 1 loop
            if I >= Wsh and then (I - Wsh) < B.Len then
               B.W (I) := B.W (I - Wsh);
            else
               B.W (I) := 0;
            end if;
         end loop;
         B.Len := New_L;
      end if;
      if Bsh > 0 then
         for I in 0 .. B.Len - 1 loop
            Val     := Ada_Pir_Shl64 (Long_Integer (B.W (I)), Bsh) + Carry;
            B.W (I) := Integer (Ada_Pir_And64 (Val, LIMB_MASK));
            Carry   := Ada_Pir_Shr64 (Val, LIMB_BITS);
         end loop;
         if Carry > 0 and then B.Len <= MAX_LIMB then
            B.W (B.Len) := Integer (Carry);
            B.Len       := B.Len + 1;
         end if;
      end if;
      Big_Trim (B);
   end Big_Shl;

   function Big_Bit_Len (B : Big_Int) return Integer is
      Top : Long_Integer;
      Lz  : Integer;
   begin
      if B.Len = 0 then
         return 0;
      end if;
      Top := Long_Integer (B.W (B.Len - 1));
      Lz  := Ada_Pir_Clz64 (Top);
      return (B.Len - 1) * LIMB_BITS + (64 - Lz);
   end Big_Bit_Len;

   function Big_Cmp (A : Big_Int; B : Big_Int) return Integer is
   begin
      if A.Len < B.Len then
         return -1;
      elsif A.Len > B.Len then
         return 1;
      end if;
      for I in reverse 0 .. A.Len - 1 loop
         if A.W (I) < B.W (I) then
            return -1;
         elsif A.W (I) > B.W (I) then
            return 1;
         end if;
      end loop;
      return 0;
   end Big_Cmp;

   -- Assumes A >= B
   procedure Big_Sub (A : in out Big_Int; B : Big_Int) is
      Borrow : Long_Integer := 0;
      Diff   : Long_Integer;
      Bv     : Long_Integer;
   begin
      for I in 0 .. A.Len - 1 loop
         if I < B.Len then
            Bv := Long_Integer (B.W (I));
         else
            Bv := 0;
         end if;
         Diff := Long_Integer (A.W (I)) - Bv - Borrow;
         if Diff < 0 then
            Diff   := Diff + LIMB_BASE;
            Borrow := 1;
         else
            Borrow := 0;
         end if;
         A.W (I) := Integer (Diff);
      end loop;
      Big_Trim (A);
   end Big_Sub;

   procedure Big_Div_Small (B : in out Big_Int; Div : Long_Integer; Rem_Out : out Long_Integer) is
      Rem_V : Long_Integer := 0;
      Cur   : Long_Integer;
   begin
      for I in reverse 0 .. B.Len - 1 loop
         Cur     := Rem_V * LIMB_BASE + Long_Integer (B.W (I));
         B.W (I) := Integer (Cur / Div);
         Rem_V   := Cur rem Div;
      end loop;
      Big_Trim (B);
      Rem_Out := Rem_V;
   end Big_Div_Small;

   -- Extract floor(R * 10 / 2^K) and update R := (R * 10) mod 2^K
   procedure Big_Frac_Step (R : in out Big_Int; K : Integer; Digit : out Integer) is
      W_Idx : constant Integer := K / LIMB_BITS;
      B_Off : constant Integer := K rem LIMB_BITS;
      D_Lo  : Long_Integer := 0;
      D_Hi  : Long_Integer := 0;
      Mask  : Long_Integer;
   begin
      if R.Len = 0 then
         Digit := 0;
         return;
      end if;
      Big_Mul_Add (R, 10, 0);
      if W_Idx < R.Len then
         D_Lo := Ada_Pir_Shr64 (Long_Integer (R.W (W_Idx)), B_Off);
      end if;
      if W_Idx + 1 < R.Len then
         D_Hi := Ada_Pir_Shl64 (Long_Integer (R.W (W_Idx + 1)), LIMB_BITS - B_Off);
      end if;
      Digit := Integer (D_Lo + D_Hi);
      if W_Idx < R.Len then
         Mask        := Ada_Pir_Shl64 (1, B_Off) - 1;
         R.W (W_Idx) := Integer (Ada_Pir_And64 (Long_Integer (R.W (W_Idx)), Mask));
         for I in W_Idx + 1 .. R.Len - 1 loop
            R.W (I) := 0;
         end loop;
         if R.Len > W_Idx + 1 then
            R.Len := W_Idx + 1;
         end if;
         Big_Trim (R);
      end if;
   end Big_Frac_Step;

   -- Compare R (which is < 2^K) against 2^(K-1): returns -1 (<), 0 (=), +1 (>)
   function Big_Cmp_Half (R : Big_Int; K : Integer) return Integer is
      Hw   : constant Integer := (K - 1) / LIMB_BITS;
      Hb   : constant Integer := (K - 1) rem LIMB_BITS;
      Bit  : Long_Integer;
      LowM : Long_Integer;
   begin
      if R.Len = 0 or else Hw >= R.Len then
         return -1;
      end if;
      Bit := Ada_Pir_And64 (Ada_Pir_Shr64 (Long_Integer (R.W (Hw)), Hb), 1);
      if Bit = 0 then
         return -1;
      end if;
      LowM := Ada_Pir_Shl64 (1, Hb) - 1;
      if Ada_Pir_And64 (Long_Integer (R.W (Hw)), LowM) /= 0 then
         return 1;
      end if;
      for I in 0 .. Hw - 1 loop
         if R.W (I) /= 0 then
            return 1;
         end if;
      end loop;
      return 0;
   end Big_Cmp_Half;

   -- =========================================================================
   -- Ldexp_F64
   -- =========================================================================

   function Ldexp_F64 (Val : Long_Float; Exp : Integer) return Long_Float is
      V   : Long_Float := Val;
      E   : Integer := Exp;
      P512 : constant Long_Float := Ada_Pir_Bits_To_F64 (Ada_Pir_Shl64 (1023 + 512, 52));
      M512 : constant Long_Float := Ada_Pir_Bits_To_F64 (Ada_Pir_Shl64 (1023 - 512, 52));
      Sc   : Long_Float;
   begin
      if V = 0.0 or else E = 0 then
         return V;
      end if;
      while E > 512 loop
         V := V * P512;
         E := E - 512;
         exit when V = 0.0 or else (V - V /= 0.0);
      end loop;
      while E < -512 loop
         V := V * M512;
         E := E + 512;
         exit when V = 0.0 or else (V - V /= 0.0);
      end loop;
      if E /= 0 and then V /= 0.0 and then (V - V = 0.0) then
         Sc := Ada_Pir_Bits_To_F64 (Ada_Pir_Shl64 (Long_Integer (1023 + E), 52));
         V  := V * Sc;
      end if;
      return V;
   end Ldexp_F64;

   -- =========================================================================
   -- Format_F64_Raw (Exact IEEE-754 binary64 -> fixed / scientific decimal)
   -- =========================================================================

   procedure Append_Exp
     (Buf : Long_Integer; Pos : in out Integer;
      Dec_Exp : Integer; Exp_Digits : Integer) is
      Min_W : Integer := Exp_Digits - 1;
      Ev    : Integer := Dec_Exp;
      Rev   : array (0 .. 15) of Integer;
      Rlen  : Integer := 0;
   begin
      if Min_W < 1 then
         Min_W := 1;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 69); -- 'E'
      Pos := Pos + 1;
      if Ev < 0 then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 45); -- '-'
         Ev := -Ev;
      else
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 43); -- '+'
      end if;
      Pos := Pos + 1;
      if Ev = 0 then
         Rev (0) := 48;
         Rlen := 1;
      else
         while Ev > 0 and then Rlen < 16 loop
            Rev (Rlen) := 48 + (Ev rem 10);
            Rlen := Rlen + 1;
            Ev := Ev / 10;
         end loop;
      end if;
      if Min_W > Rlen then
         for Z in 1 .. Min_W - Rlen loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
            Pos := Pos + 1;
         end loop;
      end if;
      for I in reverse 0 .. Rlen - 1 loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Rev (I));
         Pos := Pos + 1;
      end loop;
   end Append_Exp;

   -- Convert non-negative Big_Int to decimal digits (MSD first) in Digs(0..N-1)
   procedure Big_To_Dec (B_In : Big_Int; Digs : out Dec320; N_Out : out Integer) is
      B      : Big_Int := B_In;
      Chunks : array (0 .. 39) of Integer;
      Nc     : Integer := 0;
      Rem9   : Long_Integer := 0;
      Val    : Integer;
      Div    : Integer;
      Pos    : Integer := 0;
      Started : Boolean := False;
      D      : Integer;
   begin
      if B.Len = 0 then
         Digs (0) := 0;
         N_Out := 1;
         return;
      end if;
      while B.Len > 0 loop
         Big_Div_Small (B, 1_000_000_000, Rem9);
         Chunks (Nc) := Integer (Rem9);
         Nc := Nc + 1;
      end loop;
      for Ci in reverse 0 .. Nc - 1 loop
         Val := Chunks (Ci);
         Div := 100_000_000;
         for K in 0 .. 8 loop
            D := Val / Div;
            Val := Val rem Div;
            Div := Div / 10;
            if D /= 0 or else Started then
               Started := True;
               Digs (Pos) := D;
               Pos := Pos + 1;
            end if;
         end loop;
      end loop;
      if Pos = 0 then
         Digs (0) := 0;
         Pos := 1;
      end if;
      N_Out := Pos;
   end Big_To_Dec;

   procedure Format_F64_Raw
     (Val            : Long_Float;
      Aft            : Integer;
      Exp_Digits     : Integer;
      Out_Buf        : out Long_Integer;
      Out_Len        : out Integer;
      Out_Before_Dot : out Integer)
   is
      Eff_Aft : Integer := Aft;
      Bits    : Long_Integer;
      Neg     : Boolean;
      AbsB    : Long_Integer;
      ExpB    : Integer;
      Frac    : Long_Integer;
      Sig     : Long_Integer;
      E_Bin   : Integer;
      Buf     : Long_Integer;
      Pos     : Integer := 0;
      Cap     : Long_Integer;
      Big_N   : Big_Int;
      Int_D   : Dec320;
      Int_Len : Integer := 0;
      Dec_Exp : Integer := 0;
      Round_Up : Boolean := False;
      Sticky  : Boolean := False;
      Carry   : Integer;
      K       : Integer;
      Int_Val : Long_Integer;
      Dig     : Integer;
      Cmp     : Integer;
      Min_W   : Integer;
      Keep    : Integer;
      Idx     : Integer;
      Last_D  : Integer;
   begin
      Out_Buf := 0;
      Out_Len := 0;
      Out_Before_Dot := 0;

      if Aft < 0 or else Exp_Digits < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if Eff_Aft < 1 then
         Eff_Aft := 1;
      end if;

      -- Ada 83 has no -0.0 in Float_IO / Fixed_IO Put
      if Val = 0.0 then
         Min_W := 0;
         if Exp_Digits > 0 then
            if Exp_Digits > 1 then
               Min_W := 2 + (Exp_Digits - 1);
            else
               Min_W := 3;
            end if;
         end if;
         Cap := Long_Integer (Eff_Aft) + Long_Integer (Min_W) + 8;
         Buf := Pir_Os_Alloc (Cap);
         if Buf = 0 then
            return;
         end if;
         Ada_Pir_Store_U8 (Buf, 48);     -- '0'
         Ada_Pir_Store_U8 (Buf + 1, 46); -- '.'
         Pos := 2;
         for I in 1 .. Eff_Aft loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
            Pos := Pos + 1;
         end loop;
         if Exp_Digits > 0 then
            Append_Exp (Buf, Pos, 0, Exp_Digits);
         end if;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
         Out_Buf := Buf;
         Out_Len := Pos;
         Out_Before_Dot := 1;
         return;
      end if;

      Bits := Ada_Pir_F64_To_Bits (Val);
      Neg  := Bits < 0;
      AbsB := Ada_Pir_And64 (Bits, Long_Integer'Last);
      ExpB := Integer (Ada_Pir_Shr64 (AbsB, 52));
      Frac := Ada_Pir_And64 (AbsB, 16#000F_FFFF_FFFF_FFFF#);

      if ExpB = 2047 then
         Buf := Pir_Os_Alloc (16);
         if Buf = 0 then
            return;
         end if;
         Pos := 0;
         if Frac /= 0 then
            Ada_Pir_Store_U8 (Buf, 78); Ada_Pir_Store_U8 (Buf + 1, 65); Ada_Pir_Store_U8 (Buf + 2, 78);
            Pos := 3;
         else
            if Neg then
               Ada_Pir_Store_U8 (Buf, 45);
               Pos := 1;
            end if;
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 73);
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 1), 78);
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 2), 70);
            Pos := Pos + 3;
         end if;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
         Out_Buf := Buf;
         Out_Len := Pos;
         Out_Before_Dot := Pos;
         return;
      end if;

      if ExpB > 0 then
         Sig   := Ada_Pir_Or64 (Frac, Ada_Pir_Shl64 (1, 52));
         E_Bin := ExpB - 1075;
      else
         Sig   := Frac;
         E_Bin := -1074;
      end if;

      -- Allocate generous buffer: sign + up to 320 int digits + '.' + Eff_Aft + exp + extra
      Cap := Long_Integer (Eff_Aft) + Long_Integer (Exp_Digits) + 360;
      Buf := Pir_Os_Alloc (Cap);
      if Buf = 0 then
         return;
      end if;

      if E_Bin >= 0 then
         -- Exact integer value: Sig * 2^E_Bin
         Big_Set_U64 (Big_N, Sig);
         Big_Shl (Big_N, E_Bin);
         Big_To_Dec (Big_N, Int_D, Int_Len);

         if Exp_Digits = 0 then
            Pos := 0;
            if Neg then
               Ada_Pir_Store_U8 (Buf, 45);
               Pos := 1;
            end if;
            for I in 0 .. Int_Len - 1 loop
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Int_D (I));
               Pos := Pos + 1;
            end loop;
            Out_Before_Dot := Pos;
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46); -- '.'
            Pos := Pos + 1;
            for I in 1 .. Eff_Aft loop
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
               Pos := Pos + 1;
            end loop;
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
            Out_Buf := Buf;
            Out_Len := Pos;
            return;
         else
            -- Scientific notation for exact integer
            Dec_Exp := Int_Len - 1;
            Keep    := 1 + Eff_Aft;
            if Keep < Int_Len then
               Sticky := False;
               for I in Keep + 1 .. Int_Len - 1 loop
                  if Int_D (I) /= 0 then
                     Sticky := True;
                     exit;
                  end if;
               end loop;
               if Int_D (Keep) > 5
                 or else (Int_D (Keep) = 5 and then (Sticky or else (Int_D (Keep - 1) rem 2) /= 0))
               then
                  Carry := 1;
                  for I in reverse 0 .. Keep - 1 loop
                     Int_D (I) := Int_D (I) + Carry;
                     if Int_D (I) >= 10 then
                        Int_D (I) := 0;
                        Carry := 1;
                     else
                        Carry := 0;
                        exit;
                     end if;
                  end loop;
                  if Carry /= 0 then
                     Int_D (0) := 1;
                     for I in 1 .. Keep - 1 loop
                        Int_D (I) := 0;
                     end loop;
                     Dec_Exp := Dec_Exp + 1;
                  end if;
               end if;
            end if;
            Pos := 0;
            if Neg then
               Ada_Pir_Store_U8 (Buf, 45);
               Pos := 1;
            end if;
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Int_D (0));
            Pos := Pos + 1;
            Out_Before_Dot := Pos;
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46);
            Pos := Pos + 1;
            for I in 1 .. Eff_Aft loop
               if I < Int_Len then
                  Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Int_D (I));
               else
                  Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
               end if;
               Pos := Pos + 1;
            end loop;
            Append_Exp (Buf, Pos, Dec_Exp, Exp_Digits);
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
            Out_Buf := Buf;
            Out_Len := Pos;
            return;
         end if;
      else
         -- Fractional value: Sig / 2^K where K = -E_Bin (1 .. 1074)
         K := -E_Bin;
         if K < 53 then
            Int_Val := Ada_Pir_Shr64 (Sig, K);
            Big_Set_U64 (Big_N, Ada_Pir_And64 (Sig, Ada_Pir_Shl64 (1, K) - 1));
         else
            Int_Val := 0;
            Big_Set_U64 (Big_N, Sig);
         end if;

         if Exp_Digits = 0 then
            -- Fixed notation: Int_Val . frac[0..Eff_Aft-1]
            declare
               Int_Big : Big_Int;
               Dig_Start : Integer;
               Dot_Pos   : Integer;
            begin
               Big_Set_U64 (Int_Big, Int_Val);
               Big_To_Dec (Int_Big, Int_D, Int_Len);
               -- Leave 1 leading byte at index 0 in case rounding carries (e.g. 9.9 -> 10.0)
               Pos := 1;
               if Neg then
                  Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 45);
                  Pos := Pos + 1;
               end if;
               Dig_Start := Pos;
               for I in 0 .. Int_Len - 1 loop
                  Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Int_D (I));
                  Pos := Pos + 1;
               end loop;
               Dot_Pos := Pos;
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46);
               Pos := Pos + 1;
               Last_D := 0;
               for I in 0 .. Eff_Aft - 1 loop
                  Big_Frac_Step (Big_N, K, Dig);
                  Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Dig);
                  Last_D := Dig;
                  Pos := Pos + 1;
               end loop;
               Cmp := Big_Cmp_Half (Big_N, K);
               Round_Up := (Cmp > 0) or else (Cmp = 0 and then (Last_D rem 2) /= 0);
               if Round_Up then
                  Carry := 1;
                  Idx := Pos - 1;
                  while Idx >= Dig_Start and then Carry /= 0 loop
                     if Idx /= Dot_Pos then
                        Dig := Ada_Pir_Load_U8 (Buf + Long_Integer (Idx)) - 48 + Carry;
                        if Dig >= 10 then
                           Ada_Pir_Store_U8 (Buf + Long_Integer (Idx), 48);
                           Carry := 1;
                        else
                           Ada_Pir_Store_U8 (Buf + Long_Integer (Idx), 48 + Dig);
                           Carry := 0;
                        end if;
                     end if;
                     Idx := Idx - 1;
                  end loop;
                  if Carry /= 0 then
                     -- Prepend '1' before Dig_Start (into the reserved leading byte at index 0!)
                     if Neg then
                        Ada_Pir_Store_U8 (Buf, 45);
                        Ada_Pir_Store_U8 (Buf + 1, 49);
                     else
                        Ada_Pir_Store_U8 (Buf, 49);
                     end if;
                     Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
                     Out_Buf := Buf;
                     Out_Len := Pos;
                     Out_Before_Dot := Dot_Pos;
                     return;
                  end if;
               end if;
               -- Shift left by 1 byte to remove unused reserved leading slot
               Ada_Pir_Memcpy (Buf, Buf + 1, Long_Integer (Pos - 1));
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos - 1), 0);
               Out_Buf := Buf;
               Out_Len := Pos - 1;
               Out_Before_Dot := Dot_Pos - 1;
               return;
            end;
         else
            -- Scientific notation for Sig / 2^K
            declare
               Sig_Buf : Long_Integer;
               Have    : Integer := 0;
               Need    : constant Integer := 1 + Eff_Aft;
               Int_Big : Big_Int;
            begin
               Sig_Buf := Pir_Os_Alloc (Long_Integer (Need) + 4);
               if Sig_Buf = 0 then
                  Pir_Os_Free (Buf);
                  Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
               end if;

               if Int_Val > 0 then
                  Big_Set_U64 (Int_Big, Int_Val);
                  Big_To_Dec (Int_Big, Int_D, Int_Len);
                  Dec_Exp := Int_Len - 1;
                  if Int_Len >= Need then
                     for I in 0 .. Need - 1 loop
                        Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (I), Int_D (I));
                     end loop;
                     Sticky := (Big_N.Len > 0);
                     for I in Need + 1 .. Int_Len - 1 loop
                        if Int_D (I) /= 0 then
                           Sticky := True;
                           exit;
                        end if;
                     end loop;
                     if Int_Len > Need then
                        Last_D := Int_D (Need - 1);
                        Round_Up := (Int_D (Need) > 5)
                          or else (Int_D (Need) = 5 and then (Sticky or else (Last_D rem 2) /= 0));
                     else
                        Last_D := Int_D (Need - 1);
                        Cmp := Big_Cmp_Half (Big_N, K);
                        Round_Up := (Cmp > 0) or else (Cmp = 0 and then (Last_D rem 2) /= 0);
                     end if;
                  else
                     for I in 0 .. Int_Len - 1 loop
                        Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (I), Int_D (I));
                     end loop;
                     Have := Int_Len;
                     while Have < Need loop
                        Big_Frac_Step (Big_N, K, Dig);
                        Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (Have), Dig);
                        Have := Have + 1;
                     end loop;
                     Last_D := Ada_Pir_Load_U8 (Sig_Buf + Long_Integer (Need - 1));
                     Cmp := Big_Cmp_Half (Big_N, K);
                     Round_Up := (Cmp > 0) or else (Cmp = 0 and then (Last_D rem 2) /= 0);
                  end if;
               else
                  -- |Val| < 1.0: find first non-zero fractional digit
                  Dec_Exp := 0;
                  loop
                     Big_Frac_Step (Big_N, K, Dig);
                     Dec_Exp := Dec_Exp - 1;
                     exit when Dig /= 0 or else Big_N.Len = 0;
                  end loop;
                  Ada_Pir_Store_U8 (Sig_Buf, Dig);
                  Have := 1;
                  while Have < Need loop
                     Big_Frac_Step (Big_N, K, Dig);
                     Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (Have), Dig);
                     Have := Have + 1;
                  end loop;
                  Last_D := Ada_Pir_Load_U8 (Sig_Buf + Long_Integer (Need - 1));
                  Cmp := Big_Cmp_Half (Big_N, K);
                  Round_Up := (Cmp > 0) or else (Cmp = 0 and then (Last_D rem 2) /= 0);
               end if;

               if Round_Up then
                  Carry := 1;
                  for I in reverse 0 .. Need - 1 loop
                     Dig := Ada_Pir_Load_U8 (Sig_Buf + Long_Integer (I)) + Carry;
                     if Dig >= 10 then
                        Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (I), 0);
                        Carry := 1;
                     else
                        Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (I), Dig);
                        Carry := 0;
                        exit;
                     end if;
                  end loop;
                  if Carry /= 0 then
                     Ada_Pir_Store_U8 (Sig_Buf, 1);
                     for I in 1 .. Need - 1 loop
                        Ada_Pir_Store_U8 (Sig_Buf + Long_Integer (I), 0);
                     end loop;
                     Dec_Exp := Dec_Exp + 1;
                  end if;
               end if;

               Pos := 0;
               if Neg then
                  Ada_Pir_Store_U8 (Buf, 45);
                  Pos := 1;
               end if;
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Ada_Pir_Load_U8 (Sig_Buf));
               Pos := Pos + 1;
               Out_Before_Dot := Pos;
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46);
               Pos := Pos + 1;
               for I in 1 .. Eff_Aft loop
                  Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Ada_Pir_Load_U8 (Sig_Buf + Long_Integer (I)));
                  Pos := Pos + 1;
               end loop;
               Pir_Os_Free (Sig_Buf);
               Append_Exp (Buf, Pos, Dec_Exp, Exp_Digits);
               Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
               Out_Buf := Buf;
               Out_Len := Pos;
               return;
            end;
         end if;
      end if;
   end Format_F64_Raw;

   -- =========================================================================
   -- Parse_Dec_F64 (Exact decimal string -> IEEE-754 binary64)
   -- =========================================================================

   function Pow10_Exact (E : Integer) return Long_Float is
      P : Long_Float := 1.0;
   begin
      for I in 1 .. E loop
         P := P * 10.0;
      end loop;
      return P;
   end Pow10_Exact;

   procedure Parse_Dec_F64
     (Neg      : Boolean;
      D1       : Long_Integer;
      N1       : Integer;
      D2       : Long_Integer;
      N2       : Integer;
      Int_Only : Boolean;
      Tot_Exp  : Long_Integer;
      Out_Val  : out Long_Float;
      Out_Ok   : out Boolean)
   is
      MAX_SIG : constant := 768;
      Sig_D   : array (Integer range 0 .. MAX_SIG - 1) of Integer;
      Sig_N   : Integer := 0;
      Seen_Nz : Boolean := False;
      Sticky  : Boolean := False;
      Dec_Exp : Long_Integer := Tot_Exp;
      C       : Integer;
      Dv      : Integer;
      Mant    : Long_Integer := 0;
      Log10_E : Long_Integer;
      V       : Long_Float;
      Num     : Big_Int;
      Den     : Big_Int;
      Nb, Db  : Integer;
      E_Exp   : Integer;
      Target_S : Integer;
      Q       : Long_Integer := 0;
      Rem2    : Big_Int;
      Cmp     : Integer;
      Round_Up : Boolean;
      Bits    : Long_Integer;
      Biased  : Long_Integer;
      Shift_C : Integer;
   begin
      Out_Val := 0.0;
      Out_Ok  := False;

      -- Collect significant digits from D1 (integer part)
      for I in 0 .. N1 - 1 loop
         C  := Ada_Pir_Load_U8 (D1 + Long_Integer (I));
         Dv := C - 48;
         if Dv /= 0 or else Seen_Nz then
            Seen_Nz := True;
            if Sig_N < MAX_SIG then
               Sig_D (Sig_N) := Dv;
               Sig_N := Sig_N + 1;
            else
               Dec_Exp := Dec_Exp + 1;
               if Dv /= 0 then
                  Sticky := True;
               end if;
            end if;
         end if;
      end loop;

      -- Collect significant digits from D2 (fractional part)
      if not Int_Only then
         for I in 0 .. N2 - 1 loop
            C  := Ada_Pir_Load_U8 (D2 + Long_Integer (I));
            Dv := C - 48;
            if Dv /= 0 or else Seen_Nz then
               Seen_Nz := True;
               if Sig_N < MAX_SIG then
                  Sig_D (Sig_N) := Dv;
                  Sig_N := Sig_N + 1;
                  Dec_Exp := Dec_Exp - 1;
               else
                  if Dv /= 0 then
                     Sticky := True;
                  end if;
               end if;
            else
               Dec_Exp := Dec_Exp - 1;
            end if;
         end loop;
      end if;

      -- Strip trailing zeros from Sig_D
      while Sig_N > 0 and then Sig_D (Sig_N - 1) = 0 loop
         Sig_N := Sig_N - 1;
         Dec_Exp := Dec_Exp + 1;
      end loop;

      if Sig_N = 0 then
         if Neg then
            Out_Val := -0.0;
         else
            Out_Val := 0.0;
         end if;
         Out_Ok := True;
         return;
      end if;

      Log10_E := Dec_Exp + Long_Integer (Sig_N - 1);
      if Log10_E > 310 then
         Out_Ok := False;
         return;
      end if;
      if Log10_E < -326 then
         if Neg then
            Out_Val := -0.0;
         else
            Out_Val := 0.0;
         end if;
         Out_Ok := True;
         return;
      end if;

      -- Provably exact IEEE-754 fast path: <= 15 digits and |Dec_Exp| <= 22
      if Sig_N <= 15 and then not Sticky and then Dec_Exp >= -22 and then Dec_Exp <= 22 then
         Mant := 0;
         for I in 0 .. Sig_N - 1 loop
            Mant := Mant * 10 + Long_Integer (Sig_D (I));
         end loop;
         V := Long_Float (Mant);
         if Dec_Exp > 0 then
            V := V * Pow10_Exact (Integer (Dec_Exp));
         elsif Dec_Exp < 0 then
            V := V / Pow10_Exact (Integer (-Dec_Exp));
         end if;
         if Neg then
            V := -V;
         end if;
         Out_Val := V;
         Out_Ok  := True;
         return;
      end if;

      -- Exact bigint rational path: Value = Num / Den
      Big_Zero (Num);
      for I in 0 .. Sig_N - 1 loop
         Big_Mul_Add (Num, 10, Long_Integer (Sig_D (I)));
      end loop;
      Big_Set_U64 (Den, 1);

      if Dec_Exp > 0 then
         Big_Mul_Pow10 (Num, Integer (Dec_Exp));
      elsif Dec_Exp < 0 then
         Big_Mul_Pow10 (Den, Integer (-Dec_Exp));
      end if;

      Nb := Big_Bit_Len (Num);
      Db := Big_Bit_Len (Den);
      E_Exp := Nb - Db;

      -- Shift Num or Den so we can compare exact magnitude
      declare
         Num_C : Big_Int := Num;
         Den_C : Big_Int := Den;
      begin
         if E_Exp > 0 then
            Big_Shl (Den_C, E_Exp);
         elsif E_Exp < 0 then
            Big_Shl (Num_C, -E_Exp);
         end if;
         if Big_Cmp (Num_C, Den_C) < 0 then
            E_Exp := E_Exp - 1;
         end if;
      end;

      if E_Exp > 1023 then
         Out_Ok := False;
         return;
      end if;
      if E_Exp < -1075 then
         if Neg then
            Out_Val := -0.0;
         else
            Out_Val := 0.0;
         end if;
         Out_Ok := True;
         return;
      end if;

      -- Target scale: normal wants 53 bits (E_Exp - 52); subnormal wants fixed scale -1074
      if E_Exp >= -1022 then
         Target_S := E_Exp - 52;
      else
         Target_S := -1074;
      end if;

      -- Compute exact Q = floor((Num / Den) * 2^(-Target_S))
      if Target_S > 0 then
         Big_Shl (Den, Target_S);
      elsif Target_S < 0 then
         Big_Shl (Num, -Target_S);
      end if;

      -- Binary long division for Q (at most 54 bits)
      declare
         Sh_Den : Big_Int;
      begin
         Q := 0;
         for Bit_I in reverse 0 .. 53 loop
            Sh_Den := Den;
            Big_Shl (Sh_Den, Bit_I);
            if Big_Cmp (Num, Sh_Den) >= 0 then
               Big_Sub (Num, Sh_Den);
               Q := Ada_Pir_Or64 (Q, Ada_Pir_Shl64 (1, Bit_I));
            end if;
         end loop;
      end;

      -- Exact round-to-nearest-even: compare 2 * Num (+ sticky) vs Den
      Rem2 := Num;
      Big_Shl (Rem2, 1);
      Cmp := Big_Cmp (Rem2, Den);
      if Cmp > 0 then
         Round_Up := True;
      elsif Cmp < 0 then
         Round_Up := False;
      else
         Round_Up := Sticky or else (Ada_Pir_And64 (Q, 1) /= 0);
      end if;

      if Round_Up then
         Q := Q + 1;
      end if;

      if E_Exp >= -1022 then
         if Q >= Ada_Pir_Shl64 (1, 53) then
            Q := Ada_Pir_Shr64 (Q, 1);
            E_Exp := E_Exp + 1;
         end if;
         if E_Exp > 1023 then
            Out_Ok := False;
            return;
         end if;
         Biased := Long_Integer (E_Exp + 1023);
         Bits := Ada_Pir_Or64 (Ada_Pir_Shl64 (Biased, 52),
                               Ada_Pir_And64 (Q, 16#000F_FFFF_FFFF_FFFF#));
      else
         -- Subnormal (or rounded up to smallest normal 2^-1022)
         if Q >= Ada_Pir_Shl64 (1, 52) then
            Bits := Ada_Pir_Or64 (Ada_Pir_Shl64 (1, 52),
                                  Ada_Pir_And64 (Q, 16#000F_FFFF_FFFF_FFFF#));
         else
            Bits := Q;
         end if;
      end if;

      if Neg then
         Bits := Ada_Pir_Or64 (Bits, Long_Integer'First);
      end if;
      Out_Val := Ada_Pir_Bits_To_F64 (Bits);
      Out_Ok  := True;
   end Parse_Dec_F64;

   -- Multiply Big_Int by arbitrary unsigned 64-bit integer M
   procedure Big_Mul_U64 (B : in out Big_Int; M : Long_Integer) is
      M0  : constant Long_Integer := Ada_Pir_And64 (M, LIMB_MASK);
      M1  : constant Long_Integer := Ada_Pir_And64 (Ada_Pir_Shr64 (M, 30), LIMB_MASK);
      M2  : constant Long_Integer := Ada_Pir_Shr64 (M, 60);
      Res : Big_Int;
      Tmp : Big_Int;
      Carry : Long_Integer;
      Sum   : Long_Integer;
   begin
      if B.Len = 0 or else M = 0 then
         Big_Zero (B);
         return;
      end if;
      if M1 = 0 and then M2 = 0 then
         Big_Mul_Add (B, M0, 0);
         return;
      end if;
      Big_Zero (Res);
      if M0 /= 0 then
         Tmp := B;
         Big_Mul_Add (Tmp, M0, 0);
         Res := Tmp;
      end if;
      if M1 /= 0 then
         Tmp := B;
         Big_Mul_Add (Tmp, M1, 0);
         Big_Shl (Tmp, 30);
         Carry := 0;
         if Tmp.Len > Res.Len then Res.Len := Tmp.Len; end if;
         for I in 0 .. Res.Len - 1 loop
            Sum := Long_Integer (Res.W (I)) + Long_Integer (Tmp.W (I)) + Carry;
            Res.W (I) := Integer (Ada_Pir_And64 (Sum, LIMB_MASK));
            Carry     := Ada_Pir_Shr64 (Sum, LIMB_BITS);
         end loop;
         if Carry > 0 and then Res.Len <= MAX_LIMB then
            Res.W (Res.Len) := Integer (Carry);
            Res.Len         := Res.Len + 1;
         end if;
      end if;
      if M2 /= 0 then
         Tmp := B;
         Big_Mul_Add (Tmp, M2, 0);
         Big_Shl (Tmp, 60);
         Carry := 0;
         if Tmp.Len > Res.Len then Res.Len := Tmp.Len; end if;
         for I in 0 .. Res.Len - 1 loop
            Sum := Long_Integer (Res.W (I)) + Long_Integer (Tmp.W (I)) + Carry;
            Res.W (I) := Integer (Ada_Pir_And64 (Sum, LIMB_MASK));
            Carry     := Ada_Pir_Shr64 (Sum, LIMB_BITS);
         end loop;
         if Carry > 0 and then Res.Len <= MAX_LIMB then
            Res.W (Res.Len) := Integer (Carry);
            Res.Len         := Res.Len + 1;
         end if;
      end if;
      Big_Trim (Res);
      B := Res;
   end Big_Mul_U64;

   procedure Format_Fix64_Raw
     (Ticks          : Long_Integer;
      Snum           : Long_Integer;
      Sden           : Long_Integer;
      Aft            : Integer;
      Exp_Digits     : Integer;
      Out_Buf        : out Long_Integer;
      Out_Len        : out Integer;
      Out_Before_Dot : out Integer)
   is
      Eff_Aft : Integer := Aft;
      Neg     : Boolean;
      Ut      : Long_Integer;
      P_Lo, P_Hi, Q_Lo, Q_Hi, R_Lo, R_Hi : Long_Integer;
      T_Lo, T_Hi, D_Lo, D_Hi, R2_Lo, R2_Hi : Long_Integer;
      Big_Q   : Big_Int;
      Big_Hi  : Big_Int;
      Int_D   : Dec320;
      Int_Len : Integer := 0;
      Buf     : Long_Integer;
      Cap     : Long_Integer;
      Pos     : Integer := 0;
      Digs_P  : Long_Integer := 0;
      Tot_D   : Integer;
      Dec_Exp : Integer := 0;
      Carry   : Integer;
      Round_Up : Boolean := False;
      Non_Zero : Boolean := False;
      Rem_V   : Long_Integer;
      K       : Integer;
      Dv      : Integer;
      All_Z   : Boolean := True;
      Carry_Out : Boolean := False;
   begin
      Out_Buf := 0;
      Out_Len := 0;
      Out_Before_Dot := 0;
      if Aft < 0 or else Exp_Digits < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if Eff_Aft < 1 then
         Eff_Aft := 1;
      end if;
      if Ticks = 0 or else Snum <= 0 or else Sden <= 0 then
         Format_F64_Raw (0.0, Aft, Exp_Digits, Out_Buf, Out_Len, Out_Before_Dot);
         return;
      end if;

      Neg := (Ticks < 0);
      if Ticks = Long_Integer'First then
         Ut := Long_Integer'First;
      elsif Neg then
         Ut := -Ticks;
      else
         Ut := Ticks;
      end if;

      Ada_Pir_U128_Mul (Ut, Snum, P_Lo, P_Hi);
      Ada_Pir_U128_Divmod (P_Lo, P_Hi, Sden, 0, Q_Lo, Q_Hi, R_Lo, R_Hi);
      Rem_V := R_Lo;

      -- Convert 128-bit Q to decimal digits in Int_D (0 .. Int_Len - 1)
      Big_Set_U64 (Big_Q, Q_Lo);
      if Q_Hi /= 0 then
         Big_Set_U64 (Big_Hi, Q_Hi);
         Big_Shl (Big_Hi, 64);
         Carry := 0;
         if Big_Hi.Len > Big_Q.Len then Big_Q.Len := Big_Hi.Len; end if;
         for I in 0 .. Big_Q.Len - 1 loop
            T_Lo := Long_Integer (Big_Q.W (I)) + Long_Integer (Big_Hi.W (I)) + Long_Integer (Carry);
            Big_Q.W (I) := Integer (Ada_Pir_And64 (T_Lo, LIMB_MASK));
            Carry       := Integer (Ada_Pir_Shr64 (T_Lo, LIMB_BITS));
         end loop;
         if Carry > 0 and then Big_Q.Len <= MAX_LIMB then
            Big_Q.W (Big_Q.Len) := Carry;
            Big_Q.Len           := Big_Q.Len + 1;
         end if;
         Big_Trim (Big_Q);
      end if;
      Big_To_Dec (Big_Q, Int_D, Int_Len);

      if Exp_Digits = 0 then
         Digs_P := Pir_Os_Alloc (Long_Integer (Eff_Aft) + 4);
         if Digs_P = 0 then
            return;
         end if;
         for I in 0 .. Eff_Aft - 1 loop
            Ada_Pir_U128_Mul (Rem_V, 10, T_Lo, T_Hi);
            Ada_Pir_U128_Divmod (T_Lo, T_Hi, Sden, 0, D_Lo, D_Hi, Rem_V, R_Hi);
            Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), Integer (D_Lo));
         end loop;
         Ada_Pir_U128_Add (Rem_V, 0, Rem_V, 0, R2_Lo, R2_Hi);
         if Ada_Pir_U128_Ge (R2_Lo, R2_Hi, Sden, 0) /= 0 then
            Carry := 1;
            for I in reverse 0 .. Eff_Aft - 1 loop
               exit when Carry = 0;
               Dv := Ada_Pir_Load_U8 (Digs_P + Long_Integer (I)) + Carry;
               if Dv >= 10 then
                  Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), Dv - 10);
                  Carry := 1;
               else
                  Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), Dv);
                  Carry := 0;
               end if;
            end loop;
            if Carry > 0 then
               for I in reverse 0 .. Int_Len - 1 loop
                  exit when Carry = 0;
                  Dv := Int_D (I) + Carry;
                  if Dv >= 10 then
                     Int_D (I) := Dv - 10;
                     Carry := 1;
                  else
                     Int_D (I) := Dv;
                     Carry := 0;
                  end if;
               end loop;
               if Carry > 0 then
                  Carry_Out := True;
               end if;
            end if;
         end if;
         Cap := Long_Integer (Int_Len) + Long_Integer (Eff_Aft) + 32;
         Buf := Pir_Os_Alloc (Cap);
         if Buf = 0 then
            Pir_Os_Free (Digs_P);
            return;
         end if;
         Pos := 0;
         if Neg then
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 45);
            Pos := Pos + 1;
         end if;
         if Carry_Out then
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 49);
            Pos := Pos + 1;
         end if;
         for I in 0 .. Int_Len - 1 loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Int_D (I));
            Pos := Pos + 1;
         end loop;
         Out_Before_Dot := Pos;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46);
         Pos := Pos + 1;
         for I in 0 .. Eff_Aft - 1 loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos),
              48 + Ada_Pir_Load_U8 (Digs_P + Long_Integer (I)));
            Pos := Pos + 1;
         end loop;
         Pir_Os_Free (Digs_P);
         Out_Buf := Buf;
         Out_Len := Pos;
         return;
      end if;

      -- Scientific notation (Exp_Digits > 0)
      if Eff_Aft > Integer'Last - 1 then
         return;
      end if;
      Tot_D  := 1 + Eff_Aft;
      Digs_P := Pir_Os_Alloc (Long_Integer (Tot_D) + 4);
      if Digs_P = 0 then
         return;
      end if;
      Non_Zero := not (Int_Len = 1 and then Int_D (0) = 0);
      if Non_Zero then
         Dec_Exp := Int_Len - 1;
         K := 0;
         while K < Tot_D and then K < Int_Len loop
            Ada_Pir_Store_U8 (Digs_P + Long_Integer (K), Int_D (K));
            K := K + 1;
         end loop;
         if K < Tot_D then
            while K < Tot_D loop
               Ada_Pir_U128_Mul (Rem_V, 10, T_Lo, T_Hi);
               Ada_Pir_U128_Divmod (T_Lo, T_Hi, Sden, 0, D_Lo, D_Hi, Rem_V, R_Hi);
               Ada_Pir_Store_U8 (Digs_P + Long_Integer (K), Integer (D_Lo));
               K := K + 1;
            end loop;
            Ada_Pir_U128_Add (Rem_V, 0, Rem_V, 0, R2_Lo, R2_Hi);
            Round_Up := Ada_Pir_U128_Ge (R2_Lo, R2_Hi, Sden, 0) /= 0;
         elsif Tot_D < Int_Len then
            Round_Up := (Int_D (Tot_D) >= 5);
         else
            -- Tot_D = Int_Len: all integer digits kept; next digit comes from Rem_V / Sden
            Ada_Pir_U128_Add (Rem_V, 0, Rem_V, 0, R2_Lo, R2_Hi);
            Round_Up := Ada_Pir_U128_Ge (R2_Lo, R2_Hi, Sden, 0) /= 0;
         end if;
      else
         Dec_Exp := 0;
         loop
            Dec_Exp := Dec_Exp - 1;
            Ada_Pir_U128_Mul (Rem_V, 10, T_Lo, T_Hi);
            Ada_Pir_U128_Divmod (T_Lo, T_Hi, Sden, 0, D_Lo, D_Hi, Rem_V, R_Hi);
            exit when D_Lo /= 0 or else Dec_Exp < -1000;
         end loop;
         Ada_Pir_Store_U8 (Digs_P, Integer (D_Lo));
         for I in 1 .. Tot_D - 1 loop
            Ada_Pir_U128_Mul (Rem_V, 10, T_Lo, T_Hi);
            Ada_Pir_U128_Divmod (T_Lo, T_Hi, Sden, 0, D_Lo, D_Hi, Rem_V, R_Hi);
            Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), Integer (D_Lo));
         end loop;
         Ada_Pir_U128_Add (Rem_V, 0, Rem_V, 0, R2_Lo, R2_Hi);
         Round_Up := Ada_Pir_U128_Ge (R2_Lo, R2_Hi, Sden, 0) /= 0;
      end if;

      if Round_Up then
         Carry := 1;
         for I in reverse 0 .. Tot_D - 1 loop
            exit when Carry = 0;
            Dv := Ada_Pir_Load_U8 (Digs_P + Long_Integer (I)) + Carry;
            if Dv >= 10 then
               Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), Dv - 10);
               Carry := 1;
            else
               Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), Dv);
               Carry := 0;
            end if;
         end loop;
         if Carry > 0 then
            Ada_Pir_Store_U8 (Digs_P, 1);
            for I in 1 .. Tot_D - 1 loop
               Ada_Pir_Store_U8 (Digs_P + Long_Integer (I), 0);
            end loop;
            Dec_Exp := Dec_Exp + 1;
         end if;
      end if;

      Cap := Long_Integer (Tot_D) + Long_Integer (Exp_Digits) + 32;
      Buf := Pir_Os_Alloc (Cap);
      if Buf = 0 then
         Pir_Os_Free (Digs_P);
         return;
      end if;
      Pos := 0;
      if Neg then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 45);
         Pos := Pos + 1;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Ada_Pir_Load_U8 (Digs_P));
      Pos := Pos + 1;
      Out_Before_Dot := Pos;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46);
      Pos := Pos + 1;
      for I in 1 .. Tot_D - 1 loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos),
           48 + Ada_Pir_Load_U8 (Digs_P + Long_Integer (I)));
         Pos := Pos + 1;
      end loop;
      Append_Exp (Buf, Pos, Dec_Exp, Exp_Digits);
      Pir_Os_Free (Digs_P);
      Out_Buf := Buf;
      Out_Len := Pos;
   end Format_Fix64_Raw;

   procedure Parse_Dec_Fix64
     (Neg       : Boolean;
      D1        : Long_Integer;
      N1        : Integer;
      D2        : Long_Integer;
      N2        : Integer;
      Int_Only  : Boolean;
      Tot_Exp   : Long_Integer;
      Snum      : Long_Integer;
      Sden      : Long_Integer;
      Lo        : Long_Integer;
      Hi        : Long_Integer;
      Out_Ticks : out Long_Integer;
      Out_Ok    : out Boolean)
   is
      MAX_SIG : constant := 120;
      Sig_D   : array (0 .. 119) of Integer;
      Sig_N   : Integer := 0;
      Dec_Exp : Long_Integer := Tot_Exp;
      Seen_Nz : Boolean := False;
      Sticky  : Boolean := False;
      C, Dv   : Integer;
      Log10_E : Long_Integer;
      Num, Den, Den_S : Big_Int;
      Nb, Db, Shift : Integer;
      Q_Lo, Q_Hi : Long_Integer := 0;
      Cmp     : Integer;
      V       : Long_Integer;
      Max_Neg : constant Long_Integer := Long_Integer'First;
   begin
      Out_Ticks := 0;
      Out_Ok    := False;
      if Snum <= 0 or else Sden <= 0 then
         return;
      end if;

      for I in 0 .. N1 - 1 loop
         C  := Ada_Pir_Load_U8 (D1 + Long_Integer (I));
         Dv := C - 48;
         if Dv /= 0 or else Seen_Nz then
            Seen_Nz := True;
            if Sig_N < MAX_SIG then
               Sig_D (Sig_N) := Dv;
               Sig_N := Sig_N + 1;
            else
               Dec_Exp := Dec_Exp + 1;
               if Dv /= 0 then Sticky := True; end if;
            end if;
         end if;
      end loop;

      if not Int_Only then
         for I in 0 .. N2 - 1 loop
            C  := Ada_Pir_Load_U8 (D2 + Long_Integer (I));
            Dv := C - 48;
            if Dv /= 0 or else Seen_Nz then
               Seen_Nz := True;
               if Sig_N < MAX_SIG then
                  Sig_D (Sig_N) := Dv;
                  Sig_N := Sig_N + 1;
                  Dec_Exp := Dec_Exp - 1;
               else
                  if Dv /= 0 then Sticky := True; end if;
               end if;
            else
               Dec_Exp := Dec_Exp - 1;
            end if;
         end loop;
      end if;

      while Sig_N > 0 and then Sig_D (Sig_N - 1) = 0 loop
         Sig_N := Sig_N - 1;
         Dec_Exp := Dec_Exp + 1;
      end loop;

      if Sig_N = 0 then
         if 0 >= Lo and then 0 <= Hi then
            Out_Ticks := 0;
            Out_Ok    := True;
         end if;
         return;
      end if;

      Log10_E := Dec_Exp + Long_Integer (Sig_N - 1);
      if Log10_E > 45 then
         return;
      end if;
      if Log10_E < -45 then
         if 0 >= Lo and then 0 <= Hi then
            Out_Ticks := 0;
            Out_Ok    := True;
         end if;
         return;
      end if;

      Big_Zero (Num);
      for I in 0 .. Sig_N - 1 loop
         Big_Mul_Add (Num, 10, Long_Integer (Sig_D (I)));
      end loop;
      Big_Mul_U64 (Num, Sden);
      Big_Set_U64 (Den, Snum);

      if Dec_Exp > 0 then
         if Dec_Exp > 200 then return; end if;
         Big_Mul_Pow10 (Num, Integer (Dec_Exp));
      elsif Dec_Exp < 0 then
         if Dec_Exp < -200 then
            if 0 >= Lo and then 0 <= Hi then
               Out_Ticks := 0;
               Out_Ok    := True;
            end if;
            return;
         end if;
         Big_Mul_Pow10 (Den, Integer (-Dec_Exp));
      end if;

      Nb := Big_Bit_Len (Num);
      Db := Big_Bit_Len (Den);
      if Nb - Db > 65 then
         return;
      end if;

      Shift := Nb - Db;
      if Shift < 0 then Shift := 0; end if;
      Den_S := Den;
      Big_Shl (Den_S, Shift);
      while Big_Cmp (Num, Den_S) >= 0 loop
         if Shift >= 64 then
            return;
         end if;
         Big_Shl (Den_S, 1);
         Shift := Shift + 1;
      end loop;

      for Step in reverse 0 .. Shift - 1 loop
         Den_S := Den;
         Big_Shl (Den_S, Step);
         if Big_Cmp (Num, Den_S) >= 0 then
            Big_Sub (Num, Den_S);
            Q_Lo := Ada_Pir_Or64 (Q_Lo, Ada_Pir_Shl64 (1, Step));
         end if;
      end loop;

      -- Round halfway away from zero: 2 * Rem >= Den
      Big_Shl (Num, 1);
      Cmp := Big_Cmp (Num, Den);
      if Cmp >= 0 then
         Ada_Pir_U128_Add (Q_Lo, Q_Hi, 1, 0, Q_Lo, Q_Hi);
      end if;

      if not Neg then
         if Q_Hi /= 0 or else Ada_Pir_U64_Lt (Long_Integer'Last, Q_Lo) /= 0 then
            return;
         end if;
         V := Q_Lo;
      else
         if Q_Hi /= 0 or else Ada_Pir_U64_Lt (Max_Neg, Q_Lo) /= 0 then
            return;
         end if;
         if Q_Lo = Max_Neg then
            V := Long_Integer'First;
         else
            V := -Q_Lo;
         end if;
      end if;

      if V < Lo or else V > Hi then
         return;
      end if;
      Out_Ticks := V;
      Out_Ok    := True;
   end Parse_Dec_Fix64;

end Ada_Rt_Flt;
