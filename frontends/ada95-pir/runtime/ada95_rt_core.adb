-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 Core Runtime Implementation over PIR PAL + ada95_rt_pir.pir.

with Ada95_Rt_Sys; use Ada95_Rt_Sys;

package body Ada95_Rt_Core is

   -- Secondary stack chunk layout (32-byte header + payload):
   --   off  0: prev_chunk (i64)
   --   off  8: capacity   (i64)
   --   off 16: used       (i64)
   --   off 24: pad        (i64, keeps header 32-byte aligned)
   SS_HDR_SIZE     : constant := 32;
   SS_DEFAULT_CAP  : constant := 65536;

   -- Finalization node layout (24 bytes):
   --   off  0: next_node (i64)
   --   off  8: obj_ptr   (i64)
   --   off 16: fin_fn    (i64)
   -- TLS slots private to Ada95_Rt_Core (0..4 in Ada95_Rt_Sys, 7..15 in Ada95_Rt_Conc):
   TLS_FIN_FREE    : constant := 5;
   TLS_ABORT_DEFER : constant := 7;  -- matches Ada95_Rt_Conc.TLS_ABORT_DEFER (RM 9.8(5)/(11))

   -- Tag registry (fixed-capacity array protected by RT_MTX_TAGS)
   Max_Tags : constant := 2048;
   type Tag_Arr is array (1 .. Max_Tags) of Long_Integer;
   Reg_Tags  : Tag_Arr := (others => 0);
   Reg_Count : Integer := 0;

   -- Saved exit status & PRNG nonce
   Exit_Code  : Integer := 0;
   Rand_Nonce : Long_Integer := 0;

   MAX_I64    : constant := 9223372036854775807;

   type U64 is mod 2**64;

   function I64_To_U64 (V : Long_Integer) return U64 is
   begin
      if V >= 0 then
         return U64 (V);
      else
         return U64 ((V + MAX_I64) + 1) + 9223372036854775808;
      end if;
   end I64_To_U64;

   function U64_To_I64 (U : U64) return Long_Integer is
   begin
      if U <= 9223372036854775807 then
         return Long_Integer (U);
      else
         return Long_Integer (U - 9223372036854775808) - MAX_I64 - 1;
      end if;
   end U64_To_I64;

   -- Unix epoch (1970-01-01) minus Ada epoch (1901-01-01) in seconds:
   -- 69 years = 17 leap years (1904..1968) -> 69*365 + 17 = 25202 days
   -- Ada.Calendar span (1901..2099 inclusive): 199*365 + 49 leap days = 72684 days
   ADA_TO_UNIX_DAYS : constant := 25202;
   MAX_CAL_DAYS     : constant := 72684;
   NS_PER_SEC       : constant := 1_000_000_000;
   NS_PER_DAY       : constant := 86_400 * NS_PER_SEC;
   MAX_CAL_NS       : constant := MAX_CAL_DAYS * NS_PER_DAY;

   function Is_Leap (Y : Integer) return Boolean is
   begin
      return (Y mod 4 = 0) and then ((Y mod 100 /= 0) or else (Y mod 400 = 0));
   end Is_Leap;

   function Days_In_Month (Y, M : Integer) return Integer is
   begin
      case M is
         when 1 | 3 | 5 | 7 | 8 | 10 | 12 => return 31;
         when 4 | 6 | 9 | 11              => return 30;
         when 2 =>
            if Is_Leap (Y) then
               return 29;
            else
               return 28;
            end if;
         when others => return 0;
      end case;
   end Days_In_Month;

   function Alloc_Addr (Bytes : Long_Integer) return Long_Integer is
   begin
      return Alloc (Bytes);
   end Alloc_Addr;

   procedure Free_Addr (P : Long_Integer) is
   begin
      Free (P);
   end Free_Addr;

   function Ss_Alloc_Addr (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer is
   begin
      return Ss_Alloc (Bytes, Align);
   end Ss_Alloc_Addr;

   function Cstr_Len_Addr (S : Long_Integer) return Integer is
   begin
      return Cstr_Len (S);
   end Cstr_Len_Addr;

   function Img_I64_Addr (Val : Long_Integer; Buf : Long_Integer) return Integer is
   begin
      return Img_I64 (Val, Buf);
   end Img_I64_Addr;

   function Img_U64_Addr (Val : Long_Integer; Buf : Long_Integer) return Integer is
   begin
      return Img_U64 (Val, Buf);
   end Img_U64_Addr;

   function Img_F64_Prec_Addr (Val : Long_Float; Digs : Integer; Buf : Long_Integer) return Integer is
   begin
      return Img_F64_Prec (Val, Digs, Buf);
   end Img_F64_Prec_Addr;

   function Img_Fixed_Addr (Val : Long_Float; Aft : Integer; Buf : Long_Integer) return Integer is
   begin
      return Img_Fixed (Val, Aft, Buf);
   end Img_Fixed_Addr;

   function Val_F64_Addr (Ptr_A : Long_Integer; Len : Integer) return Long_Float is
   begin
      return Val_F64 (Ptr_A, Len);
   end Val_F64_Addr;

   -- =========================================================================
   -- Heap & Secondary Stack
   -- =========================================================================

   function Alloc (Bytes : Long_Integer) return Long_Integer is
      Sz : Long_Integer := Bytes;
      P  : Long_Integer;
   begin
      if Sz <= 0 then
         Sz := 1;
      end if;
      P := Pir_Os_Alloc (Sz);
      if P = 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      return P;
   end Alloc;

   function Alloc_Aligned (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer is
      A  : Long_Integer := 16;
      Sz : Long_Integer := Bytes;
      P  : Long_Integer;
   begin
      if Align <= 16 then
         return Alloc (Bytes);
      end if;
      -- Round alignment up to a power of 2 >= 16 and size up to a multiple of A (C11 aligned_alloc)
      while A < Align and then A < 16777216 loop
         A := A * 2;
      end loop;
      if Sz <= 0 then
         Sz := A;
      else
         Sz := ((Sz + A - 1) / A) * A;
      end if;
      P := C_Aligned_Alloc (A, Sz);
      if P = 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      return P;
   end Alloc_Aligned;

   procedure Free (P : Long_Integer) is
   begin
      if P /= 0 then
         Pir_Os_Free (P);
      end if;
   end Free;

   function Ss_Mark return Long_Integer is
      Cur : constant Long_Integer := Ada_Pir_Tls_Get (TLS_SS_CUR);
   begin
      if Cur = 0 then
         return 0;
      end if;
      return Cur + SS_HDR_SIZE + Ada_Pir_Load_I64 (Cur + 16);
   end Ss_Mark;

   function Align_Up_Addr (Addr : Long_Integer; Align : Long_Integer) return Long_Integer is
      AU : constant U64 := I64_To_U64 (Addr);
      LU : constant U64 := I64_To_U64 (Align);
   begin
      return U64_To_I64 (((AU + LU - 1) / LU) * LU);
   end Align_Up_Addr;

   function Alloc_Ss_Chunk (Cap : Long_Integer; Align : Long_Integer) return Long_Integer is
   begin
      if Align > 16 then
         return Alloc_Aligned (SS_HDR_SIZE + Cap, Align);
      end if;
      return Alloc (SS_HDR_SIZE + Cap);
   end Alloc_Ss_Chunk;

   function Ss_Alloc (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer is
      Cur     : Long_Integer := Ada_Pir_Tls_Get (TLS_SS_CUR);
      A       : Long_Integer := 8;
      Sz      : Long_Integer := Bytes;
      Cap     : Long_Integer;
      Used    : Long_Integer;
      Base    : Long_Integer;
      Aligned : Long_Integer;
      Off     : Long_Integer;
      NChunk  : Long_Integer;
   begin
      while A < Align and then A < 16777216 loop
         A := A * 2;
      end loop;
      if Sz < 1 then
         Sz := 1;
      end if;
      if Cur = 0 then
         Cap := SS_DEFAULT_CAP;
         if Sz + A > Cap then
            Cap := Sz + A + 1024;
         end if;
         Cur := Alloc_Ss_Chunk (Cap, A);
         Ada_Pir_Store_I64 (Cur, 0);
         Ada_Pir_Store_I64 (Cur + 8, Cap);
         Ada_Pir_Store_I64 (Cur + 16, 0);
         Ada_Pir_Tls_Set (TLS_SS_CUR, Cur);
      end if;
      Cap     := Ada_Pir_Load_I64 (Cur + 8);
      Used    := Ada_Pir_Load_I64 (Cur + 16);
      Base    := Cur + SS_HDR_SIZE;
      Aligned := Align_Up_Addr (Base + Used, A);
      Off     := Aligned - Base;
      if Off + Sz > Cap then
         -- Grow secondary stack by pushing a new chunk
         Cap := SS_DEFAULT_CAP;
         if Sz + A > Cap then
            Cap := Sz + A + 1024;
         end if;
         NChunk  := Alloc_Ss_Chunk (Cap, A);
         Base    := NChunk + SS_HDR_SIZE;
         Aligned := Align_Up_Addr (Base, A);
         Off     := Aligned - Base;
         Ada_Pir_Store_I64 (NChunk, Cur);
         Ada_Pir_Store_I64 (NChunk + 8, Cap);
         Ada_Pir_Store_I64 (NChunk + 16, Off + Sz);
         Ada_Pir_Tls_Set (TLS_SS_CUR, NChunk);
         return Aligned;
      end if;
      Ada_Pir_Store_I64 (Cur + 16, Off + Sz);
      return Aligned;
   end Ss_Alloc;

   procedure Ss_Release (Mark : Long_Integer) is
      Cur  : Long_Integer := Ada_Pir_Tls_Get (TLS_SS_CUR);
      Prev : Long_Integer;
      Base : Long_Integer;
      Cap  : Long_Integer;
   begin
      if Cur = 0 then
         return;
      end if;
      if Mark = 0 then
         while Cur /= 0 loop
            Prev := Ada_Pir_Load_I64 (Cur);
            if Prev = 0 and then Ada_Pir_Load_I64 (Cur + 8) = SS_DEFAULT_CAP then
               Ada_Pir_Store_I64 (Cur + 16, 0);
               Ada_Pir_Tls_Set (TLS_SS_CUR, Cur);
               return;
            end if;
            Free (Cur);
            Cur := Prev;
         end loop;
         Ada_Pir_Tls_Set (TLS_SS_CUR, 0);
         return;
      end if;
      while Cur /= 0 loop
         Base := Cur + SS_HDR_SIZE;
         Cap  := Ada_Pir_Load_I64 (Cur + 8);
         if Mark >= Base and then Mark <= Base + Cap then
            Ada_Pir_Store_I64 (Cur + 16, Mark - Base);
            Ada_Pir_Tls_Set (TLS_SS_CUR, Cur);
            return;
         end if;
         Prev := Ada_Pir_Load_I64 (Cur);
         Free (Cur);
         Cur := Prev;
      end loop;
      Ada_Pir_Tls_Set (TLS_SS_CUR, 0);
   end Ss_Release;

   -- =========================================================================
   -- C-String, 'Image, 'Value
   -- =========================================================================

   function Cstr_Len (S : Long_Integer) return Integer is
      N : Integer := 0;
   begin
      if S = 0 then
         return 0;
      end if;
      while Ada_Pir_Load_U8 (S + Long_Integer (N)) /= 0 loop
         N := N + 1;
      end loop;
      return N;
   end Cstr_Len;

   function Cstr_Nlen (S : Long_Integer; Max_Len : Long_Integer) return Long_Integer is
      N : Long_Integer := 0;
   begin
      if S = 0 or else Max_Len <= 0 then
         return 0;
      end if;
      while N < Max_Len and then Ada_Pir_Load_U8 (S + N) /= 0 loop
         N := N + 1;
      end loop;
      return N;
   end Cstr_Nlen;

   function Img_U64_Core (Val : U64; Sign_Ch : Integer; Buf : Long_Integer) return Integer is
      Tmp : array (1 .. 32) of Integer;
      Len : Integer := 0;
      Pos : Integer := 1;
      U   : U64 := Val;
   begin
      Ada_Pir_Store_U8 (Buf, Sign_Ch);
      if U = 0 then
         Ada_Pir_Store_U8 (Buf + 1, 48);
         return 2;
      end if;
      while U > 0 loop
         Len := Len + 1;
         Tmp (Len) := Integer (U mod 10) + 48;
         U := U / 10;
      end loop;
      while Len > 0 loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Tmp (Len));
         Pos := Pos + 1;
         Len := Len - 1;
      end loop;
      return Pos;
   end Img_U64_Core;

   function Img_I64 (Val : Long_Integer; Buf : Long_Integer) return Integer is
   begin
      if Val >= 0 then
         return Img_U64_Core (U64 (Val), 32, Buf);
      end if;
      return Img_U64_Core (0 - I64_To_U64 (Val), 45, Buf);
   end Img_I64;

   function Img_U64 (Val : Long_Integer; Buf : Long_Integer) return Integer is
   begin
      return Img_U64_Core (I64_To_U64 (Val), 32, Buf);
   end Img_U64;

   function Img_F64_Prec (Val : Long_Float; Digs : Integer; Buf : Long_Integer) return Integer is
      Pos      : Integer := 1;
      X        : Long_Float := Val;
      Exp      : Integer := 0;
      Aft      : Integer := Digs - 1;
      Digs_Arr : array (0 .. 20) of Integer;
      Dig      : Integer;
      Carry    : Integer;
      K        : Integer;
      I        : Integer;
   begin
      if Aft < 1 then
         Aft := 1;
      elsif Aft > 17 then
         Aft := 17;
      end if;
      if X < 0.0 then
         Ada_Pir_Store_U8 (Buf, 45); -- '-'
         X := -X;
      else
         Ada_Pir_Store_U8 (Buf, 32); -- ' '
      end if;
      if X = 0.0 then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48); -- '0'
         Pos := Pos + 1;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46); -- '.'
         Pos := Pos + 1;
         for J in 1 .. Aft loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
            Pos := Pos + 1;
         end loop;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 69); -- 'E'
         Pos := Pos + 1;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 43); -- '+'
         Pos := Pos + 1;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
         Pos := Pos + 1;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
         Pos := Pos + 1;
         return Pos;
      end if;
      while X >= 10.0 and then Exp < 400 loop
         X := X / 10.0;
         Exp := Exp + 1;
      end loop;
      while X < 1.0 and then Exp > -400 loop
         X := X * 10.0;
         Exp := Exp - 1;
      end loop;
      for J in 0 .. Aft + 1 loop
         Dig := Integer (Long_Float'Truncation (X));
         if Dig < 0 then
            Dig := 0;
         elsif Dig > 9 then
            Dig := 9;
         end if;
         Digs_Arr (J) := Dig;
         X := (X - Long_Float (Dig)) * 10.0;
      end loop;
      if Digs_Arr (Aft + 1) >= 5 then
         Carry := 1;
         K := Aft;
         while K >= 0 and then Carry > 0 loop
            Digs_Arr (K) := Digs_Arr (K) + Carry;
            if Digs_Arr (K) >= 10 then
               Digs_Arr (K) := 0;
               Carry := 1;
            else
               Carry := 0;
            end if;
            K := K - 1;
         end loop;
         if Carry > 0 then
            Digs_Arr (0) := 1;
            for J in 1 .. Aft loop
               Digs_Arr (J) := 0;
            end loop;
            Exp := Exp + 1;
         end if;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Digs_Arr (0) + 48);
      Pos := Pos + 1;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46); -- '.'
      Pos := Pos + 1;
      for J in 1 .. Aft loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Digs_Arr (J) + 48);
         Pos := Pos + 1;
      end loop;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 69); -- 'E'
      Pos := Pos + 1;
      if Exp < 0 then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 45);
         Exp := -Exp;
      else
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 43);
      end if;
      Pos := Pos + 1;
      if Exp >= 100 then
         I := Exp / 100;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), I + 48);
         Pos := Pos + 1;
         Exp := Exp mod 100;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), (Exp / 10) + 48);
      Pos := Pos + 1;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), (Exp mod 10) + 48);
      Pos := Pos + 1;
      return Pos;
   end Img_F64_Prec;

   function Img_F64 (Val : Long_Float; Buf : Long_Integer) return Integer is
   begin
      return Img_F64_Prec (Val, 7, Buf);
   end Img_F64;

   function Img_Fixed (Val : Long_Float; Aft : Integer; Buf : Long_Integer) return Integer is
      A     : Integer := Aft;
      Pos   : Integer := 1;
      X     : Long_Float := Val;
      Half  : Long_Float := 0.5;
      Int_P : Long_Integer;
      Frac  : Long_Float;
      Tmp   : array (1 .. 32) of Integer;
      ILen  : Integer := 0;
      Dig   : Integer;
   begin
      if A < 1 then
         A := 1;
      elsif A > 15 then
         A := 15;
      end if;
      if X < 0.0 then
         Ada_Pir_Store_U8 (Buf, 45); -- '-'
         X := -X;
      else
         Ada_Pir_Store_U8 (Buf, 32); -- ' '
      end if;
      for K in 1 .. A loop
         Half := Half * 0.1;
      end loop;
      X := X + Half;
      if X >= 9.0e18 then
         return Img_F64_Prec (Val, A + 1, Buf);
      end if;
      Int_P := Ada_Pir_Fptosi_I64 (Long_Float'Truncation (X));
      Frac := X - Long_Float (Int_P);
      if Frac < 0.0 then
         Frac := 0.0;
      end if;
      if Int_P = 0 then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
         Pos := Pos + 1;
      else
         while Int_P > 0 loop
            ILen := ILen + 1;
            Tmp (ILen) := Integer (Int_P mod 10) + 48;
            Int_P := Int_P / 10;
         end loop;
         while ILen > 0 loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Tmp (ILen));
            Pos := Pos + 1;
            ILen := ILen - 1;
         end loop;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 46); -- '.'
      Pos := Pos + 1;
      for K in 1 .. A loop
         Frac := Frac * 10.0;
         Dig := Integer (Long_Float'Truncation (Frac));
         if Dig < 0 then
            Dig := 0;
         elsif Dig > 9 then
            Dig := 9;
         end if;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Dig + 48);
         Pos := Pos + 1;
         Frac := Frac - Long_Float (Dig);
      end loop;
      return Pos;
   end Img_Fixed;

   function Write_C2 (Buf : Long_Integer; A, B : Integer) return Integer is
   begin
      Ada_Pir_Store_U8 (Buf, A);
      Ada_Pir_Store_U8 (Buf + 1, B);
      return 2;
   end Write_C2;

   function Write_C3 (Buf : Long_Integer; A, B, C : Integer) return Integer is
   begin
      Ada_Pir_Store_U8 (Buf, A);
      Ada_Pir_Store_U8 (Buf + 1, B);
      Ada_Pir_Store_U8 (Buf + 2, C);
      return 3;
   end Write_C3;

   function Write_C4 (Buf : Long_Integer; A, B, C, D : Integer) return Integer is
   begin
      Ada_Pir_Store_U8 (Buf, A);
      Ada_Pir_Store_U8 (Buf + 1, B);
      Ada_Pir_Store_U8 (Buf + 2, C);
      Ada_Pir_Store_U8 (Buf + 3, D);
      return 4;
   end Write_C4;

   function Write_Reserved (Buf : Long_Integer; D1, D2, D3 : Integer) return Integer is
   begin
      Ada_Pir_Store_U8 (Buf, 82);      -- R
      Ada_Pir_Store_U8 (Buf + 1, 69);  -- E
      Ada_Pir_Store_U8 (Buf + 2, 83);  -- S
      Ada_Pir_Store_U8 (Buf + 3, 69);  -- E
      Ada_Pir_Store_U8 (Buf + 4, 82);  -- R
      Ada_Pir_Store_U8 (Buf + 5, 86);  -- V
      Ada_Pir_Store_U8 (Buf + 6, 69);  -- E
      Ada_Pir_Store_U8 (Buf + 7, 68);  -- D
      Ada_Pir_Store_U8 (Buf + 8, 95);  -- _
      Ada_Pir_Store_U8 (Buf + 9, D1);
      Ada_Pir_Store_U8 (Buf + 10, D2);
      Ada_Pir_Store_U8 (Buf + 11, D3);
      return 12;
   end Write_Reserved;

   function Img_Char (C : Integer; Buf : Long_Integer) return Integer is
   begin
      case C is
         when 0     => return Write_C3 (Buf, 78, 85, 76); -- NUL
         when 1     => return Write_C3 (Buf, 83, 79, 72); -- SOH
         when 2     => return Write_C3 (Buf, 83, 84, 88); -- STX
         when 3     => return Write_C3 (Buf, 69, 84, 88); -- ETX
         when 4     => return Write_C3 (Buf, 69, 79, 84); -- EOT
         when 5     => return Write_C3 (Buf, 69, 78, 81); -- ENQ
         when 6     => return Write_C3 (Buf, 65, 67, 75); -- ACK
         when 7     => return Write_C3 (Buf, 66, 69, 76); -- BEL
         when 8     => return Write_C2 (Buf, 66, 83);     -- BS
         when 9     => return Write_C2 (Buf, 72, 84);     -- HT
         when 10    => return Write_C2 (Buf, 76, 70);     -- LF
         when 11    => return Write_C2 (Buf, 86, 84);     -- VT
         when 12    => return Write_C2 (Buf, 70, 70);     -- FF
         when 13    => return Write_C2 (Buf, 67, 82);     -- CR
         when 14    => return Write_C2 (Buf, 83, 79);     -- SO
         when 15    => return Write_C2 (Buf, 83, 73);     -- SI
         when 16    => return Write_C3 (Buf, 68, 76, 69); -- DLE
         when 17    => return Write_C3 (Buf, 68, 67, 49); -- DC1
         when 18    => return Write_C3 (Buf, 68, 67, 50); -- DC2
         when 19    => return Write_C3 (Buf, 68, 67, 51); -- DC3
         when 20    => return Write_C3 (Buf, 68, 67, 52); -- DC4
         when 21    => return Write_C3 (Buf, 78, 65, 75); -- NAK
         when 22    => return Write_C3 (Buf, 83, 89, 78); -- SYN
         when 23    => return Write_C3 (Buf, 69, 84, 66); -- ETB
         when 24    => return Write_C3 (Buf, 67, 65, 78); -- CAN
         when 25    => return Write_C2 (Buf, 69, 77);     -- EM
         when 26    => return Write_C3 (Buf, 83, 85, 66); -- SUB
         when 27    => return Write_C3 (Buf, 69, 83, 67); -- ESC
         when 28    => return Write_C2 (Buf, 70, 83);     -- FS
         when 29    => return Write_C2 (Buf, 71, 83);     -- GS
         when 30    => return Write_C2 (Buf, 82, 83);     -- RS
         when 31    => return Write_C2 (Buf, 85, 83);     -- US
         when 127   => return Write_C3 (Buf, 68, 69, 76); -- DEL
         when 128   => return Write_Reserved (Buf, 49, 50, 56); -- RESERVED_128
         when 129   => return Write_Reserved (Buf, 49, 50, 57); -- RESERVED_129
         when 130   => return Write_C3 (Buf, 66, 80, 72); -- BPH
         when 131   => return Write_C3 (Buf, 78, 66, 72); -- NBH
         when 132   => return Write_Reserved (Buf, 49, 51, 50); -- RESERVED_132
         when 133   => return Write_C3 (Buf, 78, 69, 76); -- NEL
         when 134   => return Write_C3 (Buf, 83, 83, 65); -- SSA
         when 135   => return Write_C3 (Buf, 69, 83, 65); -- ESA
         when 136   => return Write_C3 (Buf, 72, 84, 83); -- HTS
         when 137   => return Write_C3 (Buf, 72, 84, 74); -- HTJ
         when 138   => return Write_C3 (Buf, 86, 84, 83); -- VTS
         when 139   => return Write_C3 (Buf, 80, 76, 68); -- PLD
         when 140   => return Write_C3 (Buf, 80, 76, 85); -- PLU
         when 141   => return Write_C2 (Buf, 82, 73);     -- RI
         when 142   => return Write_C3 (Buf, 83, 83, 50); -- SS2
         when 143   => return Write_C3 (Buf, 83, 83, 51); -- SS3
         when 144   => return Write_C3 (Buf, 68, 67, 83); -- DCS
         when 145   => return Write_C3 (Buf, 80, 85, 49); -- PU1
         when 146   => return Write_C3 (Buf, 80, 85, 50); -- PU2
         when 147   => return Write_C3 (Buf, 83, 84, 83); -- STS
         when 148   => return Write_C3 (Buf, 67, 67, 72); -- CCH
         when 149   => return Write_C2 (Buf, 77, 87);     -- MW
         when 150   => return Write_C3 (Buf, 83, 80, 65); -- SPA
         when 151   => return Write_C3 (Buf, 69, 80, 65); -- EPA
         when 152   => return Write_C3 (Buf, 83, 79, 83); -- SOS
         when 153   => return Write_Reserved (Buf, 49, 53, 51); -- RESERVED_153
         when 154   => return Write_C3 (Buf, 83, 67, 73); -- SCI
         when 155   => return Write_C3 (Buf, 67, 83, 73); -- CSI
         when 156   => return Write_C2 (Buf, 83, 84);     -- ST
         when 157   => return Write_C3 (Buf, 79, 83, 67); -- OSC
         when 158   => return Write_C2 (Buf, 80, 77);     -- PM
         when 159   => return Write_C3 (Buf, 65, 80, 67); -- APC
         when 65534 => return Write_C4 (Buf, 70, 70, 70, 69); -- FFFE
         when 65535 => return Write_C4 (Buf, 70, 70, 70, 70); -- FFFF
         when others =>
            Ada_Pir_Store_U8 (Buf, 39);
            Ada_Pir_Store_U8 (Buf + 1, C);
            Ada_Pir_Store_U8 (Buf + 2, 39);
            return 3;
      end case;
   end Img_Char;

   function Upper_Byte (C : Integer) return Integer is
   begin
      if C >= 97 and then C <= 122 then
         return C - 32;
      end if;
      return C;
   end Upper_Byte;

   function Hex_Val (C : Integer) return Integer is
      U : constant Integer := Upper_Byte (C);
   begin
      if U >= 48 and then U <= 57 then
         return U - 48;
      elsif U >= 65 and then U <= 70 then
         return U - 65 + 10;
      end if;
      return -1;
   end Hex_Val;

   function Val_Char (Ptr_A : Long_Integer; Len : Integer) return Integer is
      Lo : Integer := 0;
      Hi : Integer := Len - 1;
      N  : Integer;
      C0, C1, C2, C3 : Integer;
   begin
      while Lo <= Hi and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo)) = 32 loop
         Lo := Lo + 1;
      end loop;
      while Hi >= Lo and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Hi)) = 32 loop
         Hi := Hi - 1;
      end loop;
      N := Hi - Lo + 1;
      if N <= 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if N = 3 then
         C0 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo));
         C1 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 1));
         C2 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 2));
         if C0 = 39 and then C2 = 39 then
            if (C1 >= 32 and then C1 <= 126) or else (C1 >= 160 and then C1 <= 255) then
               return C1;
            end if;
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         C0 := Upper_Byte (C0);
         C1 := Upper_Byte (C1);
         C2 := Upper_Byte (C2);
         if    C0 = 78 and then C1 = 85 and then C2 = 76 then return 0;   -- NUL
         elsif C0 = 83 and then C1 = 79 and then C2 = 72 then return 1;   -- SOH
         elsif C0 = 83 and then C1 = 84 and then C2 = 88 then return 2;   -- STX
         elsif C0 = 69 and then C1 = 84 and then C2 = 88 then return 3;   -- ETX
         elsif C0 = 69 and then C1 = 79 and then C2 = 84 then return 4;   -- EOT
         elsif C0 = 69 and then C1 = 78 and then C2 = 81 then return 5;   -- ENQ
         elsif C0 = 65 and then C1 = 67 and then C2 = 75 then return 6;   -- ACK
         elsif C0 = 66 and then C1 = 69 and then C2 = 76 then return 7;   -- BEL
         elsif C0 = 68 and then C1 = 76 and then C2 = 69 then return 16;  -- DLE
         elsif C0 = 68 and then C1 = 67 and then C2 = 49 then return 17;  -- DC1
         elsif C0 = 68 and then C1 = 67 and then C2 = 50 then return 18;  -- DC2
         elsif C0 = 68 and then C1 = 67 and then C2 = 51 then return 19;  -- DC3
         elsif C0 = 68 and then C1 = 67 and then C2 = 52 then return 20;  -- DC4
         elsif C0 = 78 and then C1 = 65 and then C2 = 75 then return 21;  -- NAK
         elsif C0 = 83 and then C1 = 89 and then C2 = 78 then return 22;  -- SYN
         elsif C0 = 69 and then C1 = 84 and then C2 = 66 then return 23;  -- ETB
         elsif C0 = 67 and then C1 = 65 and then C2 = 78 then return 24;  -- CAN
         elsif C0 = 83 and then C1 = 85 and then C2 = 66 then return 26;  -- SUB
         elsif C0 = 69 and then C1 = 83 and then C2 = 67 then return 27;  -- ESC
         elsif C0 = 68 and then C1 = 69 and then C2 = 76 then return 127; -- DEL
         elsif C0 = 66 and then C1 = 80 and then C2 = 72 then return 130; -- BPH
         elsif C0 = 78 and then C1 = 66 and then C2 = 72 then return 131; -- NBH
         elsif C0 = 78 and then C1 = 69 and then C2 = 76 then return 133; -- NEL
         elsif C0 = 83 and then C1 = 83 and then C2 = 65 then return 134; -- SSA
         elsif C0 = 69 and then C1 = 83 and then C2 = 65 then return 135; -- ESA
         elsif C0 = 72 and then C1 = 84 and then C2 = 83 then return 136; -- HTS
         elsif C0 = 72 and then C1 = 84 and then C2 = 74 then return 137; -- HTJ
         elsif C0 = 86 and then C1 = 84 and then C2 = 83 then return 138; -- VTS
         elsif C0 = 80 and then C1 = 76 and then C2 = 68 then return 139; -- PLD
         elsif C0 = 80 and then C1 = 76 and then C2 = 85 then return 140; -- PLU
         elsif C0 = 83 and then C1 = 83 and then C2 = 50 then return 142; -- SS2
         elsif C0 = 83 and then C1 = 83 and then C2 = 51 then return 143; -- SS3
         elsif C0 = 68 and then C1 = 67 and then C2 = 83 then return 144; -- DCS
         elsif C0 = 80 and then C1 = 85 and then C2 = 49 then return 145; -- PU1
         elsif C0 = 80 and then C1 = 85 and then C2 = 50 then return 146; -- PU2
         elsif C0 = 83 and then C1 = 84 and then C2 = 83 then return 147; -- STS
         elsif C0 = 67 and then C1 = 67 and then C2 = 72 then return 148; -- CCH
         elsif C0 = 83 and then C1 = 80 and then C2 = 65 then return 150; -- SPA
         elsif C0 = 69 and then C1 = 80 and then C2 = 65 then return 151; -- EPA
         elsif C0 = 83 and then C1 = 79 and then C2 = 83 then return 152; -- SOS
         elsif C0 = 83 and then C1 = 67 and then C2 = 73 then return 154; -- SCI
         elsif C0 = 67 and then C1 = 83 and then C2 = 73 then return 155; -- CSI
         elsif C0 = 79 and then C1 = 83 and then C2 = 67 then return 157; -- OSC
         elsif C0 = 65 and then C1 = 80 and then C2 = 67 then return 159; -- APC
         end if;
      elsif N = 2 then
         C0 := Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo)));
         C1 := Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 1)));
         if    C0 = 66 and then C1 = 83 then return 8;   -- BS
         elsif C0 = 72 and then C1 = 84 then return 9;   -- HT
         elsif C0 = 76 and then C1 = 70 then return 10;  -- LF
         elsif C0 = 86 and then C1 = 84 then return 11;  -- VT
         elsif C0 = 70 and then C1 = 70 then return 12;  -- FF
         elsif C0 = 67 and then C1 = 82 then return 13;  -- CR
         elsif C0 = 83 and then C1 = 79 then return 14;  -- SO
         elsif C0 = 83 and then C1 = 73 then return 15;  -- SI
         elsif C0 = 69 and then C1 = 77 then return 25;  -- EM
         elsif C0 = 70 and then C1 = 83 then return 28;  -- FS
         elsif C0 = 71 and then C1 = 83 then return 29;  -- GS
         elsif C0 = 82 and then C1 = 83 then return 30;  -- RS
         elsif C0 = 85 and then C1 = 83 then return 31;  -- US
         elsif C0 = 82 and then C1 = 73 then return 141; -- RI
         elsif C0 = 77 and then C1 = 87 then return 149; -- MW
         elsif C0 = 83 and then C1 = 84 then return 156; -- ST
         elsif C0 = 80 and then C1 = 77 then return 158; -- PM
         end if;
      elsif N = 4 then
         C0 := Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo)));
         C1 := Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 1)));
         C2 := Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 2)));
         C3 := Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 3)));
         if C0 = 70 and then C1 = 70 and then C2 = 70 then
            if C3 = 69 then
               return 65534; -- FFFE
            elsif C3 = 70 then
               return 65535; -- FFFF
            end if;
         end if;
      elsif N = 12 then
         if Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo))) = 82
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 1))) = 69
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 2))) = 83
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 3))) = 69
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 4))) = 82
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 5))) = 86
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 6))) = 69
           and then Upper_Byte (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 7))) = 68
           and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 8)) = 95
         then
            C0 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 9));
            C1 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 10));
            C2 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + 11));
            if    C0 = 49 and then C1 = 50 and then C2 = 56 then return 128; -- RESERVED_128
            elsif C0 = 49 and then C1 = 50 and then C2 = 57 then return 129; -- RESERVED_129
            elsif C0 = 49 and then C1 = 51 and then C2 = 50 then return 132; -- RESERVED_132
            elsif C0 = 49 and then C1 = 53 and then C2 = 51 then return 153; -- RESERVED_153
            end if;
         end if;
      end if;
      Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      return 0;
   end Val_Char;

   procedure Skip_Val_Spaces (Ptr_A : Long_Integer; Len : Integer; I : in out Integer) is
   begin
      while I < Len and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) = 32 loop
         I := I + 1;
      end loop;
   end Skip_Val_Spaces;

   procedure Parse_Val_Sign (Ptr_A : Long_Integer; Len : Integer; I : in out Integer; Neg : out Boolean) is
      Ch : Integer;
   begin
      Neg := False;
      if I < Len then
         Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Ch = 45 then
            Neg := True;
            I := I + 1;
         elsif Ch = 43 then
            I := I + 1;
         end if;
      end if;
   end Parse_Val_Sign;

   procedure Parse_Val_Exp
     (Ptr_A     : Long_Integer;
      Len       : Integer;
      I         : in out Integer;
      Allow_Neg : Boolean;
      Max_Cap   : Integer;
      Has_Exp   : out Boolean;
      ENeg      : out Boolean;
      Exp       : out Integer)
   is
      Ch         : Integer;
      Got_Exp    : Boolean := False;
      Prev_Under : Boolean := False;
   begin
      Has_Exp := False;
      ENeg    := False;
      Exp     := 0;
      if I >= Len then
         return;
      end if;
      Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
      if Ch /= 69 and then Ch /= 101 then
         return;
      end if;
      Has_Exp := True;
      I := I + 1;
      if I < Len then
         Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Ch = 43 then
            I := I + 1;
         elsif Ch = 45 and then Allow_Neg then
            ENeg := True;
            I := I + 1;
         end if;
      end if;
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Ch >= 48 and then Ch <= 57 then
            Got_Exp := True;
            Prev_Under := False;
            if Exp < Max_Cap then
               Exp := Exp * 10 + (Ch - 48);
            end if;
         elsif Ch = 95 then
            if not Got_Exp or else Prev_Under then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            Prev_Under := True;
         else
            exit;
         end if;
         I := I + 1;
      end loop;
      if not Got_Exp or else Prev_Under then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
   end Parse_Val_Exp;

   procedure Check_Val_Trailing (Ptr_A : Long_Integer; Len : Integer; I : in out Integer) is
   begin
      Skip_Val_Spaces (Ptr_A, Len, I);
      if I < Len then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
   end Check_Val_Trailing;

   function Val_I64 (Ptr_A : Long_Integer; Len : Integer) return Long_Integer is
      I          : Integer := 0;
      Neg        : Boolean := False;
      Limit      : Long_Integer;
      Acc        : Long_Integer := 0;
      Base       : Long_Integer := 10;
      Delim      : Integer := 0;
      Ch         : Integer;
      D          : Integer;
      Got        : Boolean := False;
      Prev_Under : Boolean := False;
      Has_Exp    : Boolean := False;
      ENeg       : Boolean := False;
      Exp        : Integer := 0;
   begin
      Skip_Val_Spaces (Ptr_A, Len, I);
      Parse_Val_Sign (Ptr_A, Len, I, Neg);
      if Neg then
         Limit := (-Long_Integer (MAX_I64)) - 1;
      else
         Limit := -Long_Integer (MAX_I64);
      end if;
      -- Parse initial decimal digits (either full integer or base of based literal)
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Ch >= 48 and then Ch <= 57 then
            D := Ch - 48;
            if Acc < (Limit + Long_Integer (D)) / 10 then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            Acc := Acc * 10 - Long_Integer (D);
            Got := True;
            Prev_Under := False;
         elsif Ch = 95 then
            if not Got or else Prev_Under then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            Prev_Under := True;
         else
            exit;
         end if;
         I := I + 1;
      end loop;
      if not Got or else Prev_Under then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      -- Check for based literal: B#digits# or B:digits:
      if I < Len then
         Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Ch = 35 or else Ch = 58 then
            Delim := Ch;
            Base := -Acc;
            if Base < 2 or else Base > 16 then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            I := I + 1;
            Acc := 0;
            Got := False;
            Prev_Under := False;
            while I < Len loop
               Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
               if Ch = Delim then
                  exit;
               elsif Ch = 95 then
                  if not Got or else Prev_Under then
                     Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                  end if;
                  Prev_Under := True;
               else
                  D := Hex_Val (Ch);
                  if D < 0 or else Long_Integer (D) >= Base then
                     Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                  end if;
                  if Acc < (Limit + Long_Integer (D)) / Base then
                     Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                  end if;
                  Acc := Acc * Base - Long_Integer (D);
                  Got := True;
                  Prev_Under := False;
               end if;
               I := I + 1;
            end loop;
            if not Got or else Prev_Under or else I >= Len or else Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) /= Delim then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            I := I + 1;
         end if;
      end if;
      -- Optional positive integer exponent: E[+]digits
      Parse_Val_Exp (Ptr_A, Len, I, False, 1000, Has_Exp, ENeg, Exp);
      if Has_Exp and then Acc /= 0 then
         if Exp > 64 then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         for K in 1 .. Exp loop
            if Acc < Limit / Base then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            Acc := Acc * Base;
         end loop;
      end if;
      Check_Val_Trailing (Ptr_A, Len, I);
      if Neg then
         return Acc;
      end if;
      return -Acc;
   end Val_I64;

   function Val_F64 (Ptr_A : Long_Integer; Len : Integer) return Long_Float is
      I          : Integer := 0;
      Neg        : Boolean := False;
      Res        : Long_Float := 0.0;
      Base       : Integer := 10;
      Base_Acc   : Integer := 0;
      BF         : Long_Float := 10.0;
      Scale      : Long_Float := 0.1;
      In_Fr      : Boolean := False;
      Got_Int    : Boolean := False;
      Got_Fr     : Boolean := False;
      Prev_Under : Boolean := False;
      Delim      : Integer := 0;
      Has_Exp    : Boolean := False;
      ENeg       : Boolean := False;
      Exp        : Integer := 0;
      Ch         : Integer;
      D          : Integer;
      Rem_E      : Integer;
      Step       : Integer;
   begin
      Skip_Val_Spaces (Ptr_A, Len, I);
      Parse_Val_Sign (Ptr_A, Len, I, Neg);
      -- Parse initial decimal integer part (or base of based real/integer literal)
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Ch >= 48 and then Ch <= 57 then
            D := Ch - 48;
            Got_Int := True;
            Prev_Under := False;
            Res := Res * 10.0 + Long_Float (D);
            if Base_Acc < 100 then
               Base_Acc := Base_Acc * 10 + D;
            end if;
         elsif Ch = 95 then
            if not Got_Int or else Prev_Under then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            Prev_Under := True;
         else
            exit;
         end if;
         I := I + 1;
      end loop;
      if not Got_Int or else Prev_Under then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;

      -- Check for based literal: B#digits[.digits]# or B:digits[.digits]:
      if I < Len and then (Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) = 35
                           or else Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) = 58)
      then
         Delim := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if Base_Acc < 2 or else Base_Acc > 16 then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         Base := Base_Acc;
         BF := Long_Float (Base);
         Scale := 1.0 / BF;
         I := I + 1;
         Res := 0.0;
         Got_Int := False;
         In_Fr := False;
         Got_Fr := False;
         Prev_Under := False;
         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
            if Ch = Delim then
               exit;
            elsif Ch = 46 and then not In_Fr then
               if not Got_Int or else Prev_Under then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               In_Fr := True;
               Prev_Under := False;
            elsif Ch = 95 then
               if (not In_Fr and then not Got_Int)
                 or else (In_Fr and then not Got_Fr)
                 or else Prev_Under
               then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Prev_Under := True;
            else
               D := Hex_Val (Ch);
               if D < 0 or else D >= Base then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Prev_Under := False;
               if not In_Fr then
                  Got_Int := True;
                  Res := Res * BF + Long_Float (D);
               else
                  Got_Fr := True;
                  Res := Res + Long_Float (D) * Scale;
                  Scale := Scale / BF;
               end if;
            end if;
            I := I + 1;
         end loop;
         if not Got_Int or else (In_Fr and then not Got_Fr) or else Prev_Under
           or else I >= Len or else Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) /= Delim
         then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         I := I + 1;
      elsif I < Len and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) = 46 then
         -- Decimal fractional part (must have at least one digit after '.')
         In_Fr := True;
         Prev_Under := False;
         I := I + 1;
         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
            if Ch >= 48 and then Ch <= 57 then
               Got_Fr := True;
               Prev_Under := False;
               Res := Res + Long_Float (Ch - 48) * Scale;
               Scale := Scale * 0.1;
            elsif Ch = 95 then
               if not Got_Fr or else Prev_Under then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Prev_Under := True;
            else
               exit;
            end if;
            I := I + 1;
         end loop;
         if not Got_Fr or else Prev_Under then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
      end if;

      -- Optional signed exponent: E[+|-]digits
      Parse_Val_Exp (Ptr_A, Len, I, True, 10000, Has_Exp, ENeg, Exp);
      Check_Val_Trailing (Ptr_A, Len, I);

      if ENeg then
         Exp := -Exp;
      end if;
      -- Split |Exp| > 200 scaling so subnormals and large based/decimal powers stay accurate
      if Res /= 0.0 and then Exp /= 0 then
         Rem_E := Exp;
         while Rem_E /= 0 loop
            if Rem_E > 200 then
               Step := 200;
            elsif Rem_E < -200 then
               Step := -200;
            else
               Step := Rem_E;
            end if;
            if Step > 0 then
               Res := Res * Fpow_F64 (BF, Step);
            else
               Res := Res / Fpow_F64 (BF, -Step);
            end if;
            Rem_E := Rem_E - Step;
            exit when Res = 0.0 or else not (Res = Res and then (Res - Res) = 0.0);
         end loop;
      end if;
      -- Reject non-finite overflow (Inf / NaN)
      if not (Res = Res and then (Res - Res) = 0.0) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if Neg then
         Res := -Res;
      end if;
      return Res;
   end Val_F64;

   function Val_Enum (Ptr_A : Long_Integer; Len : Integer; Tbl : Long_Integer; Cnt : Integer) return Integer is
      Lo          : Integer := 0;
      Hi          : Integer := Len - 1;
      N           : Integer;
      Ep          : Long_Integer;
      EL          : Integer;
      Eq          : Boolean;
      Is_Char_Lit : Boolean;
      C1, C2      : Integer;
   begin
      while Lo <= Hi and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo)) = 32 loop
         Lo := Lo + 1;
      end loop;
      while Hi >= Lo and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Hi)) = 32 loop
         Hi := Hi - 1;
      end loop;
      N := Hi - Lo + 1;
      if N <= 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Is_Char_Lit := (N = 3
                      and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo)) = 39
                      and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Hi)) = 39);
      for K in 0 .. Cnt - 1 loop
         Ep := Ada_Pir_Load_I64 (Tbl + Long_Integer (K) * 8);
         EL := Cstr_Len (Ep);
         if EL = N then
            Eq := True;
            for J in 0 .. N - 1 loop
               C1 := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (Lo + J));
               C2 := Ada_Pir_Load_U8 (Ep + Long_Integer (J));
               if Is_Char_Lit then
                  if C1 /= C2 then
                     Eq := False;
                     exit;
                  end if;
               else
                  if Upper_Byte (C1) /= Upper_Byte (C2) then
                     Eq := False;
                     exit;
                  end if;
               end if;
            end loop;
            if Eq then
               return K;
            end if;
         end if;
      end loop;
      Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      return 0;
   end Val_Enum;

   -- =========================================================================
   -- Exponentiation & Rounding
   -- =========================================================================

   function Mul_Checked_I64 (A : Long_Integer; B : Long_Integer) return Long_Integer is
      Min_V : constant Long_Integer := (-Long_Integer (MAX_I64)) - 1;
      UA    : Long_Integer;
      UB    : Long_Integer;
   begin
      if A = 0 or else B = 0 then
         return 0;
      end if;
      if A = 1 then
         return B;
      end if;
      if B = 1 then
         return A;
      end if;
      if A = -1 then
         if B = Min_V then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return -B;
      end if;
      if B = -1 then
         if A = Min_V then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return -A;
      end if;
      if A = Min_V or else B = Min_V then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if (A > 0 and then B > 0) or else (A < 0 and then B < 0) then
         if A < 0 then UA := -A; else UA := A; end if;
         if B < 0 then UB := -B; else UB := B; end if;
         if UA > Long_Integer (MAX_I64) / UB then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
      else
         if A > 0 then
            if A > Min_V / B then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
         else
            if B > Min_V / A then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
         end if;
      end if;
      return A * B;
   end Mul_Checked_I64;

   function Ipow_I64 (Base : Long_Integer; Exp : Integer; Checked : Integer) return Long_Integer is
      E   : Integer := Exp;
      B   : Long_Integer := Base;
      Res : Long_Integer := 1;
   begin
      if E < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      while E > 0 loop
         if (E mod 2) /= 0 then
            if Checked /= 0 then
               Res := Mul_Checked_I64 (Res, B);
            else
               Res := Res * B;
            end if;
         end if;
         E := E / 2;
         if E > 0 then
            if Checked /= 0 then
               B := Mul_Checked_I64 (B, B);
            else
               B := B * B;
            end if;
         end if;
      end loop;
      return Res;
   end Ipow_I64;

   function Mul_Mod_U64 (X : U64; Y : U64; M : U64) return U64 is
      Acc : U64 := 0;
      A   : U64 := X mod M;
      B2  : U64 := Y mod M;
   begin
      if M <= 3_000_000_000 then
         return (A * B2) mod M;
      end if;
      while B2 > 0 loop
         if (B2 mod 2) /= 0 then
            if Acc >= M - A then
               Acc := Acc - (M - A);
            else
               Acc := Acc + A;
            end if;
         end if;
         if A >= M - A then
            A := A - (M - A);
         else
            A := A + A;
         end if;
         B2 := B2 / 2;
      end loop;
      return Acc;
   end Mul_Mod_U64;

   function Mpow_U64 (Base : Long_Integer; Exp : Integer; Modulus : Long_Integer) return Long_Integer is
      E   : Integer := Exp;
      B   : U64 := I64_To_U64 (Base);
      M   : constant U64 := I64_To_U64 (Modulus);
      Res : U64 := 1;
   begin
      if E < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if Modulus = 1 then
         return 0;
      end if;
      if M /= 0 then
         B := B mod M;
         Res := 1 mod M;
      end if;
      while E > 0 loop
         if (E mod 2) /= 0 then
            if M = 0 then
               Res := Res * B;
            else
               Res := Mul_Mod_U64 (Res, B, M);
            end if;
         end if;
         E := E / 2;
         if E > 0 then
            if M = 0 then
               B := B * B;
            else
               B := Mul_Mod_U64 (B, B, M);
            end if;
         end if;
      end loop;
      return U64_To_I64 (Res);
   end Mpow_U64;

   function Fpow_F64 (Base : Long_Float; Exp : Integer) return Long_Float is
      Neg : constant Boolean := Exp < 0;
      E   : Long_Integer := abs Long_Integer (Exp);
      B   : Long_Float := Base;
      Res : Long_Float := 1.0;
   begin
      while E > 0 loop
         if (E mod 2) /= 0 then
            Res := Res * B;
         end if;
         E := E / 2;
         if E > 0 then
            B := B * B;
         end if;
      end loop;
      if Neg then
         return 1.0 / Res;
      end if;
      return Res;
   end Fpow_F64;

   function F64_To_I64_Round (X : Long_Float; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer is
      V : Long_Integer;
   begin
      if not (X >= -9223372036854775808.0 and then X < 9223372036854775808.0) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      V := Ada_Pir_Fptosi_I64 (Ada_F64_Round (X));
      if Chk /= 0 and then (V < Lo or else V > Hi) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return V;
   end F64_To_I64_Round;

   -- =========================================================================
   -- Calendar & Real_Time
   -- =========================================================================

   function Clock_Ns return Long_Integer is
   begin
      return Pir_Os_Clock_Wall_Ns + ADA_TO_UNIX_DAYS * NS_PER_DAY;
   end Clock_Ns;

   function Mono_Clock_Ns return Long_Integer is
   begin
      return Pir_Os_Clock_Mono_Ns;
   end Mono_Clock_Ns;

   function Cal_Time_Of (Year, Month, Day : Integer; Sec_Ns : Long_Integer) return Long_Integer is
      Days : Long_Integer := 0;
      Res  : Long_Integer;
   begin
      if Year < 1901 or else Year > 2099 or else Month < 1 or else Month > 12
        or else Day < 1 or else Day > Days_In_Month (Year, Month)
        or else Sec_Ns < 0 or else Sec_Ns > NS_PER_DAY
      then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      for Y in 1901 .. Year - 1 loop
         if Is_Leap (Y) then
            Days := Days + 366;
         else
            Days := Days + 365;
         end if;
      end loop;
      for M in 1 .. Month - 1 loop
         Days := Days + Long_Integer (Days_In_Month (Year, M));
      end loop;
      Days := Days + Long_Integer (Day - 1);
      Res  := Days * NS_PER_DAY + Sec_Ns;
      if Res >= MAX_CAL_NS then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      return Res;
   end Cal_Time_Of;

   procedure Cal_Split (Date_Ns : Long_Integer; Y_Out, M_Out, D_Out, S_Out : Long_Integer) is
      Days : Long_Integer;
      Sec  : Long_Integer;
      Y    : Integer := 1901;
      M    : Integer := 1;
      YD   : Long_Integer;
      MD   : Long_Integer;
   begin
      if Date_Ns < 0 or else Date_Ns >= MAX_CAL_NS then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      Days := Date_Ns / NS_PER_DAY;
      Sec  := Date_Ns rem NS_PER_DAY;
      while Y < 2099 loop
         if Is_Leap (Y) then
            YD := 366;
         else
            YD := 365;
         end if;
         exit when Days < YD;
         Days := Days - YD;
         Y := Y + 1;
      end loop;
      while M < 12 loop
         MD := Long_Integer (Days_In_Month (Y, M));
         exit when Days < MD;
         Days := Days - MD;
         M := M + 1;
      end loop;
      Ada_Pir_Store_I32 (Y_Out, Y);
      Ada_Pir_Store_I32 (M_Out, M);
      Ada_Pir_Store_I32 (D_Out, Integer (Days) + 1);
      Ada_Pir_Store_I64 (S_Out, Sec);
   end Cal_Split;

   -- =========================================================================
   -- Ada.Finalization Scope & Collection Chains (RM 7.6.1)
   --
   -- Each Fin_Enter allocates an independent 24-byte Fin_List header:
   --   offset 0:  next_list (ptr)
   --   offset 8:  prev_list (ptr)
   --   offset 16: head_node (ptr) -> LIFO chain of { next(0), obj(8), fn(16) }
   -- Active Fin_Lists are doubly-linked from TLS_FIN_HEAD so Fin_Unregister
   -- can unlink freed heap objects from any collection, while Fin_Leave ONLY
   -- finalizes nodes belonging to its own Scope_Mark list!
   -- =========================================================================

   function Fin_Enter return Long_Integer is
      Lst  : Long_Integer := Ada_Pir_Tls_Get (TLS_FIN_FREE);
      Head : constant Long_Integer := Ada_Pir_Tls_Get (TLS_FIN_HEAD);
   begin
      if Lst /= 0 then
         Ada_Pir_Tls_Set (TLS_FIN_FREE, Ada_Pir_Load_I64 (Lst));
      else
         Lst := Alloc (24);
      end if;
      Ada_Pir_Store_I64 (Lst, Head);
      Ada_Pir_Store_I64 (Lst + 8, 0);
      Ada_Pir_Store_I64 (Lst + 16, 0);
      if Head /= 0 then
         Ada_Pir_Store_I64 (Head + 8, Lst);
      end if;
      Ada_Pir_Tls_Set (TLS_FIN_HEAD, Lst);
      return Lst;
   end Fin_Enter;

   procedure Fin_Register (Scope_Mark : Long_Integer; Obj_Ptr : Long_Integer; Fin_Fn : Long_Integer) is
      Node : Long_Integer;
      Lst  : Long_Integer := Scope_Mark;
      Head : Long_Integer;
   begin
      if Obj_Ptr = 0 or else Fin_Fn = 0 then
         return;
      end if;
      if Lst = 0 then
         Lst := Ada_Pir_Tls_Get (TLS_FIN_HEAD);
      end if;
      if Lst = 0 then
         return;
      end if;
      Head := Ada_Pir_Load_I64 (Lst + 16);
      Node := Alloc (24);
      Ada_Pir_Store_I64 (Node, Head);
      Ada_Pir_Store_I64 (Node + 8, Obj_Ptr);
      Ada_Pir_Store_I64 (Node + 16, Fin_Fn);
      Ada_Pir_Store_I64 (Lst + 16, Node);
   end Fin_Register;

   procedure Fin_Unregister (Obj_Ptr : Long_Integer) is
      Lst  : Long_Integer := Ada_Pir_Tls_Get (TLS_FIN_HEAD);
      Prev : Long_Integer;
      Cur  : Long_Integer;
      Nxt  : Long_Integer;
   begin
      if Obj_Ptr = 0 then
         return;
      end if;
      while Lst /= 0 loop
         Prev := 0;
         Cur  := Ada_Pir_Load_I64 (Lst + 16);
         while Cur /= 0 loop
            Nxt := Ada_Pir_Load_I64 (Cur);
            if Ada_Pir_Load_I64 (Cur + 8) = Obj_Ptr then
               if Prev = 0 then
                  Ada_Pir_Store_I64 (Lst + 16, Nxt);
               else
                  Ada_Pir_Store_I64 (Prev, Nxt);
               end if;
               Free (Cur);
            else
               Prev := Cur;
            end if;
            Cur := Nxt;
         end loop;
         Lst := Ada_Pir_Load_I64 (Lst);
      end loop;
   end Fin_Unregister;

   procedure Invoke_Finalizer (Fn : Long_Integer; Obj : Long_Integer) is
   begin
      Ada_Pir_Call_Finalizer (Fn, Obj);
   end Invoke_Finalizer;

   procedure Unlink_Fin_List (Scope_Mark : Long_Integer) is
      NextL : constant Long_Integer := Ada_Pir_Load_I64 (Scope_Mark);
      PrevL : constant Long_Integer := Ada_Pir_Load_I64 (Scope_Mark + 8);
   begin
      if PrevL /= 0 then
         Ada_Pir_Store_I64 (PrevL, NextL);
      elsif Ada_Pir_Tls_Get (TLS_FIN_HEAD) = Scope_Mark then
         Ada_Pir_Tls_Set (TLS_FIN_HEAD, NextL);
      end if;
      if NextL /= 0 then
         Ada_Pir_Store_I64 (NextL + 8, PrevL);
      end if;
      Ada_Pir_Store_I64 (Scope_Mark, Ada_Pir_Tls_Get (TLS_FIN_FREE));
      Ada_Pir_Tls_Set (TLS_FIN_FREE, Scope_Mark);
   end Unlink_Fin_List;

   -- Slow path for Fin_Leave when at least one controlled object is registered.
   -- Separated from Fin_Leave so empty-scope unwinding keeps a tiny leaf-sized
   -- stack frame (cannot double-fault during stack-overflow unwinding) and never
   -- calls libc free().
   procedure Fin_Leave_Run (Scope_Mark : Long_Integer) is
      type Occ_Words is array (0 .. 33) of Long_Integer;
      Saved_Occ : Occ_Words;
      Occ_Addr  : constant Long_Integer := Ada_Pir_Tls_Occ_Addr;
      Cur       : Long_Integer;
      Nxt       : Long_Integer;
      Obj       : Long_Integer;
      Fn        : Long_Integer;
      Prev_D    : Long_Integer;
      Had_Exc   : Boolean := False;
   begin
      -- Preserve thread's active Exception_Occurrence across finalizers in case a
      -- finalizer internally raises and handles an exception while another exception
      -- is unwinding through this scope.
      for K in 0 .. 33 loop
         Saved_Occ (K) := Ada_Pir_Load_I64 (Occ_Addr + Long_Integer (K) * 8);
      end loop;

      -- RM 9.8(5)/(11): Finalization of controlled objects is abort-deferred.
      Prev_D := Ada_Pir_Tls_Get (TLS_ABORT_DEFER);
      Ada_Pir_Tls_Set (TLS_ABORT_DEFER, Prev_D + 1);

      Cur := Ada_Pir_Load_I64 (Scope_Mark + 16);
      while Cur /= 0 loop
         Nxt := Ada_Pir_Load_I64 (Cur);
         Obj := Ada_Pir_Load_I64 (Cur + 8);
         Fn  := Ada_Pir_Load_I64 (Cur + 16);
         Ada_Pir_Store_I64 (Scope_Mark + 16, Nxt);
         Free (Cur);
         begin
            Invoke_Finalizer (Fn, Obj);
         exception
            when others =>
               Had_Exc := True;
         end;
         Cur := Ada_Pir_Load_I64 (Scope_Mark + 16);
      end loop;

      Unlink_Fin_List (Scope_Mark);
      Ada_Pir_Tls_Set (TLS_ABORT_DEFER, Prev_D);

      if Had_Exc then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      for K in 0 .. 33 loop
         Ada_Pir_Store_I64 (Occ_Addr + Long_Integer (K) * 8, Saved_Occ (K));
      end loop;
   end Fin_Leave_Run;

   procedure Fin_Leave (Scope_Mark : Long_Integer) is
   begin
      if Scope_Mark = 0 then
         return;
      end if;
      if Ada_Pir_Load_I64 (Scope_Mark + 16) /= 0 then
         Fin_Leave_Run (Scope_Mark);
         return;
      end if;
      Unlink_Fin_List (Scope_Mark);
   end Fin_Leave;

   -- =========================================================================
   -- Ada.Exceptions Information Formatting
   -- =========================================================================

   function Format_Exc_Info (Occ : Long_Integer; Buf : Long_Integer; Cap : Integer) return Integer is
      Id      : Long_Integer;
      NLen    : Integer;
      Msg_Len : Integer;
      Pos     : Integer := 0;
      Avail   : Integer;
   begin
      if Occ = 0 or else Buf = 0 or else Cap <= 0 then
         return 0;
      end if;
      Id := Ada_Pir_Load_I64 (Occ);
      if Id = 0 then
         return 0;
      end if;
      if Cap < 16 then
         return 0;
      end if;
      -- "Exception name: " (16 bytes)
      Ada_Pir_Store_U8 (Buf + 0,  69);  -- E
      Ada_Pir_Store_U8 (Buf + 1,  120); -- x
      Ada_Pir_Store_U8 (Buf + 2,  99);  -- c
      Ada_Pir_Store_U8 (Buf + 3,  101); -- e
      Ada_Pir_Store_U8 (Buf + 4,  112); -- p
      Ada_Pir_Store_U8 (Buf + 5,  116); -- t
      Ada_Pir_Store_U8 (Buf + 6,  105); -- i
      Ada_Pir_Store_U8 (Buf + 7,  111); -- o
      Ada_Pir_Store_U8 (Buf + 8,  110); -- n
      Ada_Pir_Store_U8 (Buf + 9,  32);  -- ' '
      Ada_Pir_Store_U8 (Buf + 10, 110); -- n
      Ada_Pir_Store_U8 (Buf + 11, 97);  -- a
      Ada_Pir_Store_U8 (Buf + 12, 109); -- m
      Ada_Pir_Store_U8 (Buf + 13, 101); -- e
      Ada_Pir_Store_U8 (Buf + 14, 58);  -- :
      Ada_Pir_Store_U8 (Buf + 15, 32);  -- ' '
      Pos := 16;
      NLen := Cstr_Len (Id);
      Avail := Cap - Pos;
      if NLen > Avail then
         NLen := Avail;
      end if;
      if NLen > 0 then
         Ada_Pir_Memcpy (Buf + Long_Integer (Pos), Id, Long_Integer (NLen));
         Pos := Pos + NLen;
      end if;
      Msg_Len := Ada_Pir_Load_I32 (Occ + 8);
      if Msg_Len < 0 then
         Msg_Len := 0;
      elsif Msg_Len > 255 then
         Msg_Len := 255;
      end if;
      if Msg_Len > 0 and then Pos + 10 <= Cap then
         -- LF & "Message: " (10 bytes)
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 0), 10);  -- LF
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 1), 77);  -- M
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 2), 101); -- e
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 3), 115); -- s
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 4), 115); -- s
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 5), 97);  -- a
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 6), 103); -- g
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 7), 101); -- e
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 8), 58);  -- :
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos + 9), 32);  -- ' '
         Pos := Pos + 10;
         Avail := Cap - Pos;
         if Msg_Len > Avail then
            Msg_Len := Avail;
         end if;
         if Msg_Len > 0 then
            Ada_Pir_Memcpy (Buf + Long_Integer (Pos), Occ + 16, Long_Integer (Msg_Len));
            Pos := Pos + Msg_Len;
         end if;
      end if;
      return Pos;
   end Format_Exc_Info;

   function Exc_Info (Occ : Long_Integer; Buf : Long_Integer) return Integer is
   begin
      return Format_Exc_Info (Occ, Buf, 512);
   end Exc_Info;

   function Exc_Info_Ss (Occ : Long_Integer; Out_Len : Long_Integer) return Long_Integer is
      Id      : Long_Integer;
      NLen    : Integer;
      Msg_Len : Integer;
      Need    : Integer;
      Buf     : Long_Integer;
      Len     : Integer;
   begin
      if Occ = 0 then
         if Out_Len /= 0 then
            Ada_Pir_Store_I32 (Out_Len, 0);
         end if;
         return 0;
      end if;
      Id := Ada_Pir_Load_I64 (Occ);
      if Id = 0 then
         if Out_Len /= 0 then
            Ada_Pir_Store_I32 (Out_Len, 0);
         end if;
         return 0;
      end if;
      NLen := Cstr_Len (Id);
      Msg_Len := Ada_Pir_Load_I32 (Occ + 8);
      if Msg_Len < 0 then
         Msg_Len := 0;
      elsif Msg_Len > 255 then
         Msg_Len := 255;
      end if;
      Need := 16 + NLen + 10 + Msg_Len + 1;
      Buf  := Ss_Alloc (Long_Integer (Need), 1);
      Len  := Format_Exc_Info (Occ, Buf, Need);
      if Out_Len /= 0 then
         Ada_Pir_Store_I32 (Out_Len, Len);
      end if;
      return Buf;
   end Exc_Info_Ss;

   -- =========================================================================
   -- Ada.Numerics Random Number Generator (xorshift64*)
   -- =========================================================================

   procedure Rand_Reset (Gen : Long_Integer; Seed : Integer; Has_Seed : Integer) is
      S : U64;
   begin
      if Gen = 0 then
         return;
      end if;
      if Has_Seed /= 0 then
         S := I64_To_U64 (Long_Integer (Seed));
         S := (S + 11400714819323198485) * 6364136223846793005 + 1442695040888963407;
      else
         Rand_Nonce := Rand_Nonce + 1;
         S := I64_To_U64 (Pir_Os_Clock_Mono_Ns) xor (I64_To_U64 (Rand_Nonce) * 6364136223846793005 + 1442695040888963407);
      end if;
      if S = 0 then
         S := 88172645463325252;
      end if;
      Ada_Pir_Store_I64 (Gen, U64_To_I64 (S));
   end Rand_Reset;

   function Rand_Next_U64 (Gen : Long_Integer) return Long_Integer is
      X : U64 := 88172645463325252;
   begin
      if Gen /= 0 then
         X := I64_To_U64 (Ada_Pir_Load_I64 (Gen));
         if X = 0 then
            X := 88172645463325252;
         end if;
      end if;
      X := X xor (X * 8192);
      X := X xor (X / 131072);
      X := X xor (X * 32);
      if Gen /= 0 then
         Ada_Pir_Store_I64 (Gen, U64_To_I64 (X));
      end if;
      return U64_To_I64 (X * 2685821657736338717);
   end Rand_Next_U64;

   function Rand_Next_F64 (Gen : Long_Integer) return Long_Float is
      U     : constant U64 := I64_To_U64 (Rand_Next_U64 (Gen));
      Top53 : constant Long_Integer := Long_Integer (U / 2048);
   begin
      return Long_Float (Top53) / 9007199254740992.0;
   end Rand_Next_F64;

   -- =========================================================================
   -- Ada.Tags External Tag Registry (RM 3.9)
   -- =========================================================================

   procedure Tag_Register (Tag_Ptr : Long_Integer) is
      Mtx : Long_Integer;
   begin
      if Tag_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Get_Rt_Mutex (RT_MTX_TAGS, 0);
      Pir_Os_Mutex_Lock (Mtx);
      for I in 1 .. Reg_Count loop
         if Reg_Tags (I) = Tag_Ptr then
            Pir_Os_Mutex_Unlock (Mtx);
            return;
         end if;
      end loop;
      if Reg_Count < Max_Tags then
         Reg_Count := Reg_Count + 1;
         Reg_Tags (Reg_Count) := Tag_Ptr;
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
   end Tag_Register;

   function Tag_Lookup_External (Ext_Ptr : Long_Integer; Ext_Len : Integer) return Long_Integer is
      Mtx : Long_Integer;
      TP  : Long_Integer;
      EP  : Long_Integer;
      EL  : Integer;
      Eq  : Boolean;
   begin
      Mtx := Ada_Pir_Get_Rt_Mutex (RT_MTX_TAGS, 0);
      Pir_Os_Mutex_Lock (Mtx);
      for I in 1 .. Reg_Count loop
         TP := Reg_Tags (I);
         EP := Ada_Pir_Load_I64 (TP); -- offset 0 of @AdaTagRec = external_tag C string
         EL := Cstr_Len (EP);
         if EL = Ext_Len then
            Eq := True;
            for J in 0 .. Ext_Len - 1 loop
               if Ada_Pir_Load_U8 (Ext_Ptr + Long_Integer (J)) /= Ada_Pir_Load_U8 (EP + Long_Integer (J)) then
                  Eq := False;
                  exit;
               end if;
            end loop;
            if Eq then
               Pir_Os_Mutex_Unlock (Mtx);
               return TP;
            end if;
         end if;
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);
      Ada_Pir_Raise_Id (EXC_TAG_ERROR);
      return 0;
   end Tag_Lookup_External;

   -- =========================================================================
   -- Ada.Command_Line
   -- =========================================================================

   -- Accessed via PIR globals @__ada_argc / @__ada_argv
   Argc_Global : Integer;
   pragma Import (C, Argc_Global, "__ada_argc");

   Argv_Global : Long_Integer;
   pragma Import (C, Argv_Global, "__ada_argv");

   function Cmd_Arg_Count return Integer is
   begin
      if Argc_Global <= 1 then
         return 0;
      end if;
      return Argc_Global - 1;
   end Cmd_Arg_Count;

   function Cmd_Arg_Ptr (Idx : Integer) return Long_Integer is
   begin
      if Idx < 0 or else Idx >= Argc_Global or else Argv_Global = 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return Ada_Pir_Load_I64 (Argv_Global + Long_Integer (Idx) * 8);
   end Cmd_Arg_Ptr;

   procedure Cmd_Set_Exit_Status (Code : Integer) is
   begin
      Exit_Code := Code;
   end Cmd_Set_Exit_Status;

   function Cmd_Get_Exit_Status return Integer is
   begin
      return Exit_Code;
   end Cmd_Get_Exit_Status;

end Ada95_Rt_Core;
