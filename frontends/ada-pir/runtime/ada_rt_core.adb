-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure Ada 83 Core Runtime Implementation (replaces ada_rt.c).
-- Compiled with ada-pir --no-checks; zero OS headers or libc dependencies.

with Ada_Rt_Sys; use Ada_Rt_Sys;
with Unchecked_Conversion;

package body Ada_Rt_Core is

   -- =========================================================================
   -- Constants & Low-Level Helpers
   -- =========================================================================

   -- 1901-01-01 to 1970-01-01 = 25202 days = 2177452800 seconds
   ADA_EPOCH_OFFSET_NS : constant := 2_177_452_800_000_000_000;
   ADA_TICKS_PER_SEC   : constant := 1_000_000_000;
   ADA_TICKS_PER_DAY   : constant := 86_400_000_000_000;
   ADA_TOTAL_DAYS_2099 : constant := 72_684;
   ADA_MAX_TIME_TICKS  : constant := 6_279_897_600_000_000_000;

   -- 0xADA83A110C55AA11 / 12 / 13 in signed two's complement i64
   ADA_HEAP_MAGIC_SLAB    : constant := -5_933_429_230_716_900_847;
   ADA_HEAP_MAGIC_DIRECT  : constant := -5_933_429_230_716_900_846;
   ADA_HEAP_MAGIC_ALIGNED : constant := -5_933_429_230_716_900_845;
   ADA_HEAP_HDR_SZ        : constant := 32;
   ADA_HEAP_SMALL_MAX     : constant := 256;
   ADA_HEAP_NUM_CLASSES   : constant := 16;      -- 16, 32, ..., 256 byte payloads
   ADA_HEAP_SLAB_MIN_SZ   : constant := 16_384;  -- 16 KB initial slab (embedded-friendly)
   ADA_HEAP_SLAB_MAX_SZ   : constant := 262_144; -- 256 KB max slab chunk

   type U256_Arr is array (0 .. 3) of Long_Integer;

   type I64_Ref is access Long_Integer;
   function Addr_To_I64 is new Unchecked_Conversion (Long_Integer, I64_Ref);

   type Small_Words_Arr is array (Integer range 0 .. 31) of Long_Integer;
   type Small_Words_Ref is access Small_Words_Arr;
   function Addr_To_Words is new Unchecked_Conversion (Long_Integer, Small_Words_Ref);

   type Free_List_Arr is array (Integer range 0 .. ADA_HEAP_NUM_CLASSES - 1) of Long_Integer;

   -- AdaSSChunk layout (48 bytes = 16-byte aligned data[] at offset 48):
   --   +0:  prev (ptr/i64)
   --   +8:  next (ptr/i64)
   --   +16: base_offset (u64)
   --   +24: cap (u64)
   --   +32: used (u64)
   --   +40: pad (u64)
   --   +48: data[]
   SS_OFF_PREV : constant := 0;
   SS_OFF_NEXT : constant := 8;
   SS_OFF_BASE : constant := 16;
   SS_OFF_CAP  : constant := 24;
   SS_OFF_USED : constant := 32;
   SS_HDR_SZ   : constant := 48;

   -- Package state (zero-initialized in .bss; lazily initialized via 3-state CAS)
   G_Heap_Lock     : Integer := 0;
   G_Heap_Used     : Long_Integer := 0;
   G_Heap_Limit    : Long_Integer := 0;
   G_Heap_Init     : Integer := 0;
   G_Free_Heads    : Free_List_Arr;
   G_Slab_Cur      : Long_Integer := 0;
   G_Slab_Rem      : Long_Integer := 0;
   G_Slab_Next_Sz  : Long_Integer := 0;

   G_Ss_Key        : Long_Integer := 0;
   G_Ss_Key_Init   : Integer := 0;

   function Once_Begin (State_Addr : Long_Integer) return Boolean is
   begin
      if Ada_Pir_Atomic_Load_I32 (State_Addr) = 2 then
         return False;
      end if;
      if Ada_Pir_Atomic_Cas_I32 (State_Addr, 0, 1) /= 0 then
         return True;
      end if;
      while Ada_Pir_Atomic_Load_I32 (State_Addr) /= 2 loop
         Pir_Os_Thread_Yield;
      end loop;
      return False;
   end Once_Begin;

   procedure Once_Done (State_Addr : Long_Integer) is
   begin
      Ada_Pir_Atomic_Store_I32 (State_Addr, 2);
   end Once_Done;

   function Abs_U64 (V : Long_Integer) return Long_Integer is
   begin
      if V >= 0 then
         return V;
      end if;
      return Ada_Pir_I64_Add_Wrap (-(V + 1), 1);
   end Abs_U64;

   function Max_Abs_Range_U64 (Lo : Long_Integer; Hi : Long_Integer) return Long_Integer is
      Alo : constant Long_Integer := Abs_U64 (Lo);
      Ahi : constant Long_Integer := Abs_U64 (Hi);
   begin
      if Ada_Pir_U64_Lt (Ahi, Alo) /= 0 then
         return Alo;
      end if;
      return Ahi;
   end Max_Abs_Range_U64;

   procedure Try_Apply_Signed_U64
     (Q_Lo : Long_Integer; Q_Hi : Long_Integer; Neg : Boolean;
      Out_Val : out Long_Integer; Ok : out Boolean)
   is
      Max_Neg : constant Long_Integer := Long_Integer'First; -- 0x8000_0000_0000_0000 as u64
   begin
      if Q_Hi /= 0 then
         Ok := False;
         if Neg then Out_Val := Long_Integer'First; else Out_Val := Long_Integer'Last; end if;
         return;
      end if;
      if Neg then
         if Ada_Pir_U64_Lt (Max_Neg, Q_Lo) /= 0 then
            Ok := False;
            Out_Val := Long_Integer'First;
            return;
         end if;
         Ok := True;
         if Q_Lo = Max_Neg then
            Out_Val := Long_Integer'First;
         else
            Out_Val := -Q_Lo;
         end if;
      else
         if Ada_Pir_U64_Lt (Long_Integer'Last, Q_Lo) /= 0 then
            Ok := False;
            Out_Val := Long_Integer'Last;
            return;
         end if;
         Ok := True;
         Out_Val := Q_Lo;
      end if;
   end Try_Apply_Signed_U64;

   function Gcd_U64 (A_In : Long_Integer; B_In : Long_Integer) return Long_Integer is
      A : Long_Integer := A_In;
      B : Long_Integer := B_In;
      T : Long_Integer;
   begin
      while B /= 0 loop
         T := Ada_Pir_U64_Rem (A, B);
         A := B;
         B := T;
      end loop;
      return A;
   end Gcd_U64;

   function F64_Is_Finite (X : Long_Float) return Boolean is
      Bits : constant Long_Integer := Ada_Pir_F64_To_Bits (X);
      AbsB : constant Long_Integer := Ada_Pir_And64 (Bits, Long_Integer'Last);
      ExpB : constant Integer := Integer (Ada_Pir_Shr64 (AbsB, 52));
   begin
      return ExpB < 2047;
   end F64_Is_Finite;

   function F32_Is_Finite (X : Float) return Boolean is
      Bits : constant Integer := Ada_Pir_F32_To_Bits (X);
      AbsB : constant Long_Integer := Ada_Pir_And64 (Long_Integer (Bits), 16#7FFF_FFFF#);
      ExpB : constant Integer := Integer (Ada_Pir_Shr64 (AbsB, 23));
   begin
      return ExpB < 255;
   end F32_Is_Finite;

   -- =========================================================================
   -- Calendar Runtime Support
   -- =========================================================================

   function Is_Leap (Y : Integer) return Boolean is
   begin
      return ((Y rem 4 = 0) and then (Y rem 100 /= 0)) or else (Y rem 400 = 0);
   end Is_Leap;

   function Days_In_Month (Y : Integer; M : Integer) return Integer is
   begin
      case M is
         when 1 | 3 | 5 | 7 | 8 | 10 | 12 => return 31;
         when 4 | 6 | 9 | 11 => return 30;
         when 2 =>
            if Is_Leap (Y) then
               return 29;
            else
               return 28;
            end if;
         when others => return 0;
      end case;
   end Days_In_Month;

   function Cal_Checked_Addsub
     (A, B : Long_Integer; Is_Sub : Integer; Lo, Hi : Long_Integer) return Long_Integer
   is
      Res : Long_Integer := 0;
      Ok  : Integer := 0;
   begin
      Ada_Pir_Addsub_I128_Range (A, B, Is_Sub, Lo, Hi, Res, Ok);
      if Ok = 0 then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      return Res;
   end Cal_Checked_Addsub;

   function Clock_Ns return Long_Integer is
      Wall : constant Long_Integer := Pir_Os_Clock_Wall_Ns;
   begin
      if Wall = Long_Integer'First then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      return Cal_Checked_Addsub (Wall, ADA_EPOCH_OFFSET_NS, 0, 0, ADA_MAX_TIME_TICKS - 1);
   end Clock_Ns;

   function Cal_Time_Of (Year : Integer; Month : Integer; Day : Integer; Sec_Ticks : Long_Integer) return Long_Integer is
      Dim  : Integer;
      Days : Long_Integer := 0;
      Sec  : Long_Integer := Sec_Ticks;
   begin
      if Year < 1901 or else Year > 2099 or else Month < 1 or else Month > 12 then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      Dim := Days_In_Month (Year, Month);
      if Day < 1 or else Day > Dim or else Sec < 0 or else Sec > ADA_TICKS_PER_DAY then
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
      if Sec = ADA_TICKS_PER_DAY then
         Days := Days + 1;
         Sec := 0;
      end if;
      if Days >= ADA_TOTAL_DAYS_2099 then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      return Days * ADA_TICKS_PER_DAY + Sec;
   end Cal_Time_Of;

   procedure Cal_Split (Date_Ticks : Long_Integer; Y_Out : Long_Integer; M_Out : Long_Integer; D_Out : Long_Integer; S_Out : Long_Integer) is
      Days : Long_Integer;
      Rem_T : Long_Integer;
      Y    : Integer := 1901;
      M    : Integer := 1;
      Dy   : Integer;
      Dm   : Integer;
   begin
      if Date_Ticks < 0 or else Date_Ticks >= ADA_MAX_TIME_TICKS then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      Days  := Date_Ticks / ADA_TICKS_PER_DAY;
      Rem_T := Date_Ticks rem ADA_TICKS_PER_DAY;
      while Y <= 2099 loop
         if Is_Leap (Y) then
            Dy := 366;
         else
            Dy := 365;
         end if;
         exit when Days < Long_Integer (Dy);
         Days := Days - Long_Integer (Dy);
         Y := Y + 1;
      end loop;
      if Y > 2099 then
         Ada_Pir_Raise_Id (EXC_TIME_ERROR);
      end if;
      while M <= 12 loop
         Dm := Days_In_Month (Y, M);
         exit when Days < Long_Integer (Dm);
         Days := Days - Long_Integer (Dm);
         M := M + 1;
      end loop;
      if Y_Out /= 0 then
         Ada_Pir_Store_I32 (Y_Out, Y);
      end if;
      if M_Out /= 0 then
         Ada_Pir_Store_I32 (M_Out, M);
      end if;
      if D_Out /= 0 then
         Ada_Pir_Store_I32 (D_Out, Integer (Days) + 1);
      end if;
      if S_Out /= 0 then
         Ada_Pir_Store_I64 (S_Out, Rem_T);
      end if;
   end Cal_Split;

   function Cal_Add (T : Long_Integer; D : Long_Integer) return Long_Integer is
   begin
      return Cal_Checked_Addsub (T, D, 0, 0, ADA_MAX_TIME_TICKS - 1);
   end Cal_Add;

   function Cal_Sub_Dur (T : Long_Integer; D : Long_Integer) return Long_Integer is
   begin
      return Cal_Checked_Addsub (T, D, 1, 0, ADA_MAX_TIME_TICKS - 1);
   end Cal_Sub_Dur;

   function Cal_Sub_Time (T1 : Long_Integer; T2 : Long_Integer) return Long_Integer is
   begin
      return Cal_Checked_Addsub (T1, T2, 1, -ADA_TICKS_PER_DAY, ADA_TICKS_PER_DAY);
   end Cal_Sub_Time;

   function Cal_Year (Date_Ns : Long_Integer) return Integer is
      Y : Integer := 1901;
   begin
      Cal_Split (Date_Ns, Long_Integer (Y'Address), 0, 0, 0);
      return Y;
   end Cal_Year;

   function Cal_Month (Date_Ns : Long_Integer) return Integer is
      M : Integer := 1;
   begin
      Cal_Split (Date_Ns, 0, Long_Integer (M'Address), 0, 0);
      return M;
   end Cal_Month;

   function Cal_Day (Date_Ns : Long_Integer) return Integer is
      D : Integer := 1;
   begin
      Cal_Split (Date_Ns, 0, 0, Long_Integer (D'Address), 0);
      return D;
   end Cal_Day;

   function Cal_Seconds (Date_Ns : Long_Integer) return Long_Integer is
      S : Long_Integer := 0;
   begin
      Cal_Split (Date_Ns, 0, 0, 0, Long_Integer (S'Address));
      return S;
   end Cal_Seconds;

   -- =========================================================================
   -- 'Image and 'Value Attribute Runtime Support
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

   function Cstr_Len_Addr (S : Long_Integer) return Integer is
   begin
      return Cstr_Len (S);
   end Cstr_Len_Addr;

   function Ss_Alloc_Addr (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer is
   begin
      return Ss_Alloc (Bytes, Align);
   end Ss_Alloc_Addr;

   function Format_I64_Base
     (Buf : Long_Integer; Cap : Integer; Val : Long_Integer;
      Base : Integer; Leading_Space : Boolean) return Integer
   is
      Digits_S : constant String := "0123456789ABCDEF";
      Rev      : array (0 .. 95) of Integer;
      Rlen     : Integer := 0;
      U        : Long_Integer;
      Pos      : Integer := 0;
      D        : Long_Integer;
      Lim      : Integer;
   begin
      if Buf = 0 or else Cap <= 1 then
         return 0;
      end if;
      U := Abs_U64 (Val);
      if U = 0 then
         Rev (0) := 48; -- '0'
         Rlen    := 1;
      else
         while U /= 0 loop
            D := Ada_Pir_U64_Rem (U, Long_Integer (Base));
            Rev (Rlen) := Character'Pos (Digits_S (1 + Integer (D)));
            Rlen := Rlen + 1;
            U := Ada_Pir_U64_Div (U, Long_Integer (Base));
         end loop;
      end if;
      if Val < 0 then
         Ada_Pir_Store_U8 (Buf, 45); -- '-'
         Pos := 1;
      elsif Leading_Space then
         Ada_Pir_Store_U8 (Buf, 32); -- ' '
         Pos := 1;
      end if;
      if Base /= 10 then
         if Base >= 10 then
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 49); -- '1'
            Pos := Pos + 1;
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + (Base - 10));
            Pos := Pos + 1;
         else
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48 + Base);
            Pos := Pos + 1;
         end if;
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 35); -- '#'
         Pos := Pos + 1;
         Lim := Cap - 2;
      else
         Lim := Cap - 1;
      end if;
      for I in reverse 0 .. Rlen - 1 loop
         if Pos < Lim then
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Rev (I));
            Pos := Pos + 1;
         end if;
      end loop;
      if Base /= 10 then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 35); -- '#'
         Pos := Pos + 1;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 0);
      return Pos;
   end Format_I64_Base;

   function Img_I64 (Val : Long_Integer; Buf : Long_Integer) return Integer is
   begin
      return Format_I64_Base (Buf, 32, Val, 10, True);
   end Img_I64;

   procedure Get_Ctrl_Name (Code : Integer; Name : out String; Len : out Integer) is
   begin
      Name := "   ";
      case Code is
         when 0  => Name := "NUL"; Len := 3;
         when 1  => Name := "SOH"; Len := 3;
         when 2  => Name := "STX"; Len := 3;
         when 3  => Name := "ETX"; Len := 3;
         when 4  => Name := "EOT"; Len := 3;
         when 5  => Name := "ENQ"; Len := 3;
         when 6  => Name := "ACK"; Len := 3;
         when 7  => Name := "BEL"; Len := 3;
         when 8  => Name := "BS "; Len := 2;
         when 9  => Name := "HT "; Len := 2;
         when 10 => Name := "LF "; Len := 2;
         when 11 => Name := "VT "; Len := 2;
         when 12 => Name := "FF "; Len := 2;
         when 13 => Name := "CR "; Len := 2;
         when 14 => Name := "SO "; Len := 2;
         when 15 => Name := "SI "; Len := 2;
         when 16 => Name := "DLE"; Len := 3;
         when 17 => Name := "DC1"; Len := 3;
         when 18 => Name := "DC2"; Len := 3;
         when 19 => Name := "DC3"; Len := 3;
         when 20 => Name := "DC4"; Len := 3;
         when 21 => Name := "NAK"; Len := 3;
         when 22 => Name := "SYN"; Len := 3;
         when 23 => Name := "ETB"; Len := 3;
         when 24 => Name := "CAN"; Len := 3;
         when 25 => Name := "EM "; Len := 2;
         when 26 => Name := "SUB"; Len := 3;
         when 27 => Name := "ESC"; Len := 3;
         when 28 => Name := "FS "; Len := 2;
         when 29 => Name := "GS "; Len := 2;
         when 30 => Name := "RS "; Len := 2;
         when 31 => Name := "US "; Len := 2;
         when 127 => Name := "DEL"; Len := 3;
         when others => Len := 0;
      end case;
   end Get_Ctrl_Name;

   function Img_Char (C : U8_Byte; Buf : Long_Integer) return Integer is
      Uc   : constant Integer := Integer (C);
      Nm   : String (1 .. 3);
      Nlen : Integer := 0;
   begin
      if Uc < 32 or else Uc = 127 then
         Get_Ctrl_Name (Uc, Nm, Nlen);
         for I in 0 .. Nlen - 1 loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (I), Character'Pos (Nm (I + 1)));
         end loop;
         return Nlen;
      else
         Ada_Pir_Store_U8 (Buf, 39);     -- '\''
         Ada_Pir_Store_U8 (Buf + 1, Uc);
         Ada_Pir_Store_U8 (Buf + 2, 39); -- '\''
         return 3;
      end if;
   end Img_Char;

   function Upper_Byte (C : Integer) return Integer is
   begin
      if C >= 97 and then C <= 122 then
         return C - 32;
      end if;
      return C;
   end Upper_Byte;

   function Ci_Eq_Str (A : Long_Integer; Alen : Integer; B : String; Blen : Integer) return Boolean is
      Ca, Cb : Integer;
   begin
      if Alen /= Blen then
         return False;
      end if;
      for I in 0 .. Alen - 1 loop
         Ca := Upper_Byte (Ada_Pir_Load_U8 (A + Long_Integer (I)));
         Cb := Upper_Byte (Character'Pos (B (B'First + I)));
         if Ca /= Cb then
            return False;
         end if;
      end loop;
      return True;
   end Ci_Eq_Str;

   function Ci_Eq_Cstr (A : Long_Integer; Alen : Integer; B : Long_Integer) return Boolean is
      Blen : constant Integer := Cstr_Len (B);
      Ca, Cb : Integer;
   begin
      if Alen /= Blen then
         return False;
      end if;
      for I in 0 .. Alen - 1 loop
         Ca := Upper_Byte (Ada_Pir_Load_U8 (A + Long_Integer (I)));
         Cb := Upper_Byte (Ada_Pir_Load_U8 (B + Long_Integer (I)));
         if Ca /= Cb then
            return False;
         end if;
      end loop;
      return True;
   end Ci_Eq_Cstr;

   function Val_Char (Ptr_A : Long_Integer; Len : Integer) return U8_Byte is
      S    : Integer := 0;
      E    : Integer := Len;
      N    : Integer;
      Uc   : Integer;
      Nm   : String (1 .. 3);
      Nlen : Integer;
   begin
      if Ptr_A = 0 or else Len <= 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      while S < E and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S)) = 32 loop
         S := S + 1;
      end loop;
      while E > S and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (E - 1)) = 32 loop
         E := E - 1;
      end loop;
      N := E - S;
      if N = 3
        and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S)) = 39
        and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S + 2)) = 39
      then
         Uc := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S + 1));
         if Uc >= 32 and then Uc <= 126 then
            return U8_Byte (Uc);
         end if;
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      for I in 0 .. 31 loop
         Get_Ctrl_Name (I, Nm, Nlen);
         if Ci_Eq_Str (Ptr_A + Long_Integer (S), N, Nm, Nlen) then
            return U8_Byte (I);
         end if;
      end loop;
      if Ci_Eq_Str (Ptr_A + Long_Integer (S), N, "DEL", 3) then
         return 127;
      end if;
      Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      return 0;
   end Val_Char;

   function Lookup_Enum_Name
     (Ptr_A : Long_Integer; Len : Integer; Tbl : Long_Integer; Cnt : Integer) return Integer
   is
      Is_Char_Lit : Boolean;
      Entry_P     : Long_Integer;
   begin
      if Ptr_A = 0 or else Len <= 0 or else Tbl = 0 or else Cnt <= 0 then
         return -1;
      end if;
      Is_Char_Lit := (Len = 3
                      and then Ada_Pir_Load_U8 (Ptr_A) = 39
                      and then Ada_Pir_Load_U8 (Ptr_A + 2) = 39);
      for I in 0 .. Cnt - 1 loop
         Entry_P := Ada_Pir_Load_I64 (Tbl + Long_Integer (I) * 8);
         if Entry_P /= 0 then
            if Is_Char_Lit then
               if Cstr_Len (Entry_P) = 3
                 and then Ada_Pir_Load_U8 (Entry_P) = Ada_Pir_Load_U8 (Ptr_A)
                 and then Ada_Pir_Load_U8 (Entry_P + 1) = Ada_Pir_Load_U8 (Ptr_A + 1)
                 and then Ada_Pir_Load_U8 (Entry_P + 2) = Ada_Pir_Load_U8 (Ptr_A + 2)
               then
                  return I;
               end if;
            elsif Ci_Eq_Cstr (Ptr_A, Len, Entry_P) then
               return I;
            end if;
         end if;
      end loop;
      return -1;
   end Lookup_Enum_Name;

   function Val_Enum (Ptr_A : Long_Integer; Len : Integer; Tbl : Long_Integer; Cnt : Integer) return Integer is
      S   : Integer := 0;
      E   : Integer := Len;
      Idx : Integer;
   begin
      if Ptr_A = 0 or else Len <= 0 or else Tbl = 0 or else Cnt <= 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      while S < E and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S)) = 32 loop
         S := S + 1;
      end loop;
      while E > S and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (E - 1)) = 32 loop
         E := E - 1;
      end loop;
      Idx := Lookup_Enum_Name (Ptr_A + Long_Integer (S), E - S, Tbl, Cnt);
      if Idx < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return Idx;
   end Val_Enum;

   function Digit_Val (C : Integer) return Integer is
   begin
      if C >= 48 and then C <= 57 then
         return C - 48;
      elsif C >= 65 and then C <= 70 then
         return C - 65 + 10;
      elsif C >= 97 and then C <= 102 then
         return C - 97 + 10;
      else
         return -1;
      end if;
   end Digit_Val;

   function Val_I64 (Ptr_A : Long_Integer; Len : Integer) return Long_Integer is
      S       : Integer := 0;
      E       : Integer := Len;
      Neg     : Boolean := False;
      I       : Integer;
      Acc_Lo  : Long_Integer := 0;
      Acc_Hi  : Long_Integer := 0;
      Base    : Long_Integer := 10;
      C       : Integer;
      Delim   : Integer;
      Expv    : Long_Integer;
      P_Lo, P_Hi : Long_Integer;
      Out_Val : Long_Integer := 0;
      Ok      : Boolean := False;

      procedure Scan_Base_Digits (Stop_Ch : Integer; Cur_Base : Long_Integer; Out_Lo : out Long_Integer; Out_Hi : out Long_Integer) is
         Prev_Us : Boolean := True;
         Got     : Boolean := False;
         Ch, Dv  : Integer;
         Lo, Hi, PL, PH, TH : Long_Integer := 0;
      begin
         while I < E loop
            Ch := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
            if Stop_Ch >= 0 then
               exit when Ch = Stop_Ch;
            else
               exit when not ((Ch >= 48 and then Ch <= 57) or else Ch = 95);
            end if;
            if Ch = 95 then
               if Prev_Us then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Prev_Us := True;
            else
               Dv := Digit_Val (Ch);
               if Dv < 0 or else Long_Integer (Dv) >= Cur_Base then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Ada_Pir_U128_Mul (Lo, Cur_Base, PL, PH);
               TH := Ada_Pir_I64_Add_Wrap (PH, Ada_Pir_I64_Mul_Wrap (Hi, Cur_Base));
               Ada_Pir_U128_Add (PL, TH, Long_Integer (Dv), 0, Lo, Hi);
               if Ada_Pir_U64_Lt (2, Hi) /= 0 then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Prev_Us := False;
               Got := True;
            end if;
            I := I + 1;
         end loop;
         if not Got or else Prev_Us then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         Out_Lo := Lo;
         Out_Hi := Hi;
      end Scan_Base_Digits;
   begin
      if Ptr_A = 0 or else Len <= 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      while S < E and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S)) = 32 loop
         S := S + 1;
      end loop;
      while E > S and then Ada_Pir_Load_U8 (Ptr_A + Long_Integer (E - 1)) = 32 loop
         E := E - 1;
      end loop;
      if S >= E then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;

      C := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (S));
      if C = 43 then -- '+'
         S := S + 1;
      elsif C = 45 then -- '-'
         Neg := True;
         S := S + 1;
      end if;
      if S >= E then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;

      I := S;
      Scan_Base_Digits (-1, 10, Acc_Lo, Acc_Hi);

      if I < E then
         C := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if C = 35 or else C = 58 then -- '#' or ':'
            Delim := C;
            I := I + 1;
            if Acc_Hi /= 0 or else Acc_Lo < 2 or else Acc_Lo > 16 then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            Base := Acc_Lo;
            Scan_Base_Digits (Delim, Base, Acc_Lo, Acc_Hi);
            if I >= E or else Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)) /= Delim then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            I := I + 1;
         end if;
      end if;

      if I < E then
         C := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
         if C = 69 or else C = 101 then -- 'E' or 'e'
            I := I + 1;
            if I < E then
               C := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
               if C = 43 then
                  I := I + 1;
               elsif C = 45 then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
            end if;
            declare
               Prev_Us : Boolean := True;
               Got     : Boolean := False;
            begin
               Expv := 0;
               while I < E loop
                  C := Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I));
                  if C = 95 then
                     if Prev_Us then
                        Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                     end if;
                     Prev_Us := True;
                  elsif C >= 48 and then C <= 57 then
                     if Expv < 1_000_000 then
                        Expv := Expv * 10 + Long_Integer (C - 48);
                     end if;
                     if Expv > 1000 and then (Acc_Lo /= 0 or else Acc_Hi /= 0) then
                        Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                     end if;
                     Prev_Us := False;
                     Got := True;
                  else
                     Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                  end if;
                  I := I + 1;
               end loop;
               if not Got or else Prev_Us then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
            end;
            if Acc_Lo /= 0 or else Acc_Hi /= 0 then
               for K in 1 .. Expv loop
                  Ada_Pir_U128_Mul (Acc_Lo, Base, P_Lo, P_Hi);
                  Acc_Hi := Ada_Pir_I64_Add_Wrap (P_Hi, Ada_Pir_I64_Mul_Wrap (Acc_Hi, Base));
                  Acc_Lo := P_Lo;
                  if Ada_Pir_U64_Lt (1, Acc_Hi) /= 0 then
                     Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
                  end if;
               end loop;
            end if;
         end if;
      end if;

      if I /= E then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Try_Apply_Signed_U64 (Acc_Lo, Acc_Hi, Neg, Out_Val, Ok);
      if not Ok then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return Out_Val;
   end Val_I64;

   -- =========================================================================
   -- Exponentiation & Rounding
   -- =========================================================================

   function Ipow_I64 (Base : Long_Integer; Exp : Integer; Checked : Integer) return Long_Integer is
      Res  : Long_Integer := 1;
      B    : Long_Integer := Base;
      E    : Integer := Exp;
      Prod : Long_Integer := 0;
      Ovf  : Integer := 0;
   begin
      if E < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      while E > 0 loop
         if (E rem 2) /= 0 then
            if Checked /= 0 then
               Ada_Pir_Mul_Ovf_I64 (Res, B, Prod, Ovf);
               if Ovf /= 0 then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               Res := Prod;
            else
               Res := Ada_Pir_I64_Mul_Wrap (Res, B);
            end if;
         end if;
         E := E / 2;
         if E > 0 then
            if Checked /= 0 then
               Ada_Pir_Mul_Ovf_I64 (B, B, Prod, Ovf);
               if Ovf /= 0 then
                  Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
               end if;
               B := Prod;
            else
               B := Ada_Pir_I64_Mul_Wrap (B, B);
            end if;
         end if;
      end loop;
      return Res;
   end Ipow_I64;

   function Ipow_I32 (Base : Integer; Exp : Integer; Checked : Integer) return Integer is
      R : Long_Integer;
   begin
      if Exp < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      R := Ipow_I64 (Long_Integer (Base), Exp, Checked);
      if Checked /= 0 and then (R < Long_Integer (Integer'First) or else R > Long_Integer (Integer'Last)) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return Integer (R);
   end Ipow_I32;

   function Fpow_Pos_F64 (Base : Long_Float; Ue_In : Long_Integer) return Long_Float is
      Res : Long_Float := 1.0;
      B   : Long_Float := Base;
      E   : Long_Integer := Ue_In;
   begin
      while E /= 0 loop
         if Ada_Pir_And64 (E, 1) /= 0 then
            Res := Res * B;
         end if;
         E := Ada_Pir_Shr64 (E, 1);
         if E /= 0 then
            B := B * B;
         end if;
      end loop;
      return Res;
   end Fpow_Pos_F64;

   function Fpow_F64 (Base : Long_Float; Exp : Integer) return Long_Float is
      Ue  : Long_Integer;
      Pos : Long_Float;
      Res : Long_Float;
   begin
      if Exp = 0 then
         return 1.0;
      end if;
      if Exp < 0 then
         if Base = 0.0 then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         Ue := -Long_Integer (Exp);
         Pos := Fpow_Pos_F64 (Base, Ue);
         if F64_Is_Finite (Pos) then
            Res := 1.0 / Pos;
         else
            Res := Fpow_Pos_F64 (1.0 / Base, Ue);
         end if;
         if not F64_Is_Finite (Res) then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return Res;
      end if;
      Res := Fpow_Pos_F64 (Base, Long_Integer (Exp));
      if not F64_Is_Finite (Res) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return Res;
   end Fpow_F64;

   function Fpow_F32 (Base : Float; Exp : Integer) return Float is
      R : constant Long_Float := Fpow_F64 (Long_Float (Base), Exp);
      F : constant Float := Float (R);
   begin
      if not F32_Is_Finite (F) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return F;
   end Fpow_F32;

   function F64_To_I64_Round (X : Long_Float; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer is
      Bits  : constant Long_Integer := Ada_Pir_F64_To_Bits (X);
      Neg   : constant Boolean := Bits < 0;
      AbsB  : constant Long_Integer := Ada_Pir_And64 (Bits, Long_Integer'Last);
      ExpB  : constant Integer := Integer (Ada_Pir_Shr64 (AbsB, 52));
      FracB : constant Long_Integer := Ada_Pir_And64 (AbsB, 16#000F_FFFF_FFFF_FFFF#);
      Sig   : Long_Integer;
      Shift : Integer;
      Mag   : Long_Integer;
      Half  : Long_Integer;
      V     : Long_Integer;
   begin
      if ExpB = 2047 then
         if Chk /= 0 then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return 0;
      end if;

      if ExpB < 1022 then
         V := 0;
      elsif ExpB = 1022 then
         if Neg then
            V := -1;
         else
            V := 1;
         end if;
      elsif ExpB >= 1086 then
         -- |X| >= 2^63: only exact -2^63 fits in signed i64
         if Neg and then ExpB = 1086 and then FracB = 0 then
            V := Long_Integer'First;
         else
            if Chk /= 0 then
               Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
            end if;
            if Neg then
               return Long_Integer'First;
            else
               return Long_Integer'Last;
            end if;
         end if;
      else
         Sig := Ada_Pir_Or64 (FracB, Ada_Pir_Shl64 (1, 52));
         if ExpB < 1075 then
            Shift := 1075 - ExpB;
            Mag   := Ada_Pir_Shr64 (Sig, Shift);
            Half  := Ada_Pir_And64 (Ada_Pir_Shr64 (Sig, Shift - 1), 1);
            Mag   := Mag + Half;
         else
            Mag := Ada_Pir_Shl64 (Sig, ExpB - 1075);
         end if;
         if Neg then
            V := -Mag;
         else
            V := Mag;
         end if;
      end if;

      if Chk /= 0 and then (V < Lo or else V > Hi) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return V;
   end F64_To_I64_Round;

   -- =========================================================================
   -- Heap & Storage Pool Allocator
   -- =========================================================================

   -- Cold one-time initialization of G_Heap_Limit (kept out of hot path so
   -- stack env buffers are never allocated/zeroed on normal allocations).
   function Init_Heap_Limit return Long_Integer is
      Env_Name : String (1 .. 18) := "ADA_HEAP_LIMIT_MB ";
      Env_Buf  : array (0 .. 63) of Character;
      Env_Len  : Long_Integer;
      Lim      : Long_Integer := 256 * 1024 * 1024;
      Mb       : Long_Integer := 0;
      Ok       : Boolean := True;
      C        : Integer;
   begin
      if Once_Begin (Long_Integer (G_Heap_Init'Address)) then
         Env_Name (18) := ASCII.NUL;
         Env_Len := Pir_Os_Getenv (Long_Integer (Env_Name (1)'Address), Long_Integer (Env_Buf (0)'Address), 64);
         if Env_Len > 0 and then Env_Len < 20 then
            for I in 0 .. Integer (Env_Len) - 1 loop
               C := Character'Pos (Env_Buf (I));
               if C >= 48 and then C <= 57 then
                  Mb := Mb * 10 + Long_Integer (C - 48);
                  if Mb > 65536 then
                     Ok := False;
                     exit;
                  end if;
               else
                  Ok := False;
                  exit;
               end if;
            end loop;
            if Ok and then Mb >= 1 and then Mb <= 65536 then
               Lim := Mb * 1024 * 1024;
            end if;
         end if;
         Ada_Pir_Atomic_Store_I64 (Long_Integer (G_Heap_Limit'Address), Lim);
         Once_Done (Long_Integer (G_Heap_Init'Address));
      end if;
      return Ada_Pir_Atomic_Load_I64 (Long_Integer (G_Heap_Limit'Address));
   end Init_Heap_Limit;

   -- Header immediately preceding every returned 16-byte-aligned pointer P:
   --   Small slab block (1 .. 256 B, Align <= 16):
   --     [P - 16] = ADA_HEAP_MAGIC_SLAB (cleared to 0 under G_Heap_Lock on free)
   --     [P - 8]  = Exact accounted byte size Sz (or next free pointer while on freelist)
   --   Direct OS block (Sz > 256 B or slab fallback, Align <= 16, Raw mod 16 = 0):
   --     [P - 16] = ADA_HEAP_MAGIC_DIRECT (atomically cleared on free); Raw = P - 16
   --     [P - 8]  = Exact accounted byte size Sz
   --   Over-aligned OS block (Align > 16 or unaligned Raw):
   --     [P - 24] = Raw base pointer to pass to Pir_Os_Free
   --     [P - 16] = ADA_HEAP_MAGIC_ALIGNED (atomically cleared on free)
   --     [P - 8]  = Exact accounted byte size Sz

   function Alloc_Direct_Slow (Sz : Long_Integer; Al : Long_Integer; Lim : Long_Integer) return Long_Integer is
      Raw   : Long_Integer;
      P     : Long_Integer;
      Rem_A : Long_Integer;
   begin
      if Sz > Lim or else Al > Lim or else Sz > Long_Integer'Last - ADA_HEAP_HDR_SZ - Al then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
         Pir_Os_Thread_Yield;
      end loop;
      if G_Heap_Used > Lim or else Sz > Lim - G_Heap_Used then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      G_Heap_Used := G_Heap_Used + Sz;
      Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);

      -- Fast 16-byte-header direct path for Align <= 16 (avoids 32B extra pad & U64_Rem)
      if Al <= 16 then
         Raw := Pir_Os_Calloc (1, 16 + Sz);
         if Raw = 0 then
            while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
               Pir_Os_Thread_Yield;
            end loop;
            G_Heap_Used := G_Heap_Used - Sz;
            Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         if Ada_Pir_And64 (Raw, 15) = 0 then
            P := Raw + 16;
            Addr_To_I64 (P - 8).all := Sz;
            Ada_Pir_Atomic_Store_I64 (P - 16, ADA_HEAP_MAGIC_DIRECT);
            return P;
         end if;
         -- Rare bare-metal target with PIR_RT_HEAP_ALIGN < 16: fall through to aligned path
         Pir_Os_Free (Raw);
      end if;

      Raw := Pir_Os_Calloc (1, ADA_HEAP_HDR_SZ + Al + Sz);
      if Raw = 0 then
         while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
            Pir_Os_Thread_Yield;
         end loop;
         G_Heap_Used := G_Heap_Used - Sz;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      P := Ada_Pir_I64_Add_Wrap (Raw, ADA_HEAP_HDR_SZ + Al - 1);
      if Ada_Pir_And64 (Al, Al - 1) = 0 then
         P := Ada_Pir_I64_Sub_Wrap (P, Ada_Pir_And64 (P, Al - 1));
      else
         Rem_A := Ada_Pir_U64_Rem (P, Al);
         P := Ada_Pir_I64_Sub_Wrap (P, Rem_A);
      end if;
      Addr_To_I64 (P - 24).all := Raw;
      Addr_To_I64 (P - 8).all  := Sz;
      Ada_Pir_Atomic_Store_I64 (P - 16, ADA_HEAP_MAGIC_ALIGNED);
      return P;
   end Alloc_Direct_Slow;

   -- Entered with G_Heap_Lock HELD; unlocks before calling Pir_Os_Calloc.
   function Alloc_Slab_Refill_Locked
     (Sz : Long_Integer; Stride : Long_Integer; Lim : Long_Integer) return Long_Integer
   is
      Slab_Sz    : Long_Integer;
      Raw        : Long_Integer;
      Mis        : Long_Integer;
      Pad        : Long_Integer;
      New_Cur    : Long_Integer;
      New_Rem    : Long_Integer;
      Unused_Raw : Long_Integer := 0;
      P          : Long_Integer;
   begin
      Slab_Sz := G_Slab_Next_Sz;
      if Slab_Sz < ADA_HEAP_SLAB_MIN_SZ then
         Slab_Sz := ADA_HEAP_SLAB_MIN_SZ;
      end if;
      if Slab_Sz < ADA_HEAP_SLAB_MAX_SZ then
         G_Slab_Next_Sz := Slab_Sz * 2;
      end if;
      Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);

      Raw := Pir_Os_Calloc (1, Slab_Sz);
      if Raw = 0 then
         -- Tight RAM target (e.g. small embedded MCU): fall back to single-object allocation
         return Alloc_Direct_Slow (Sz, 16, Lim);
      end if;

      Mis := Ada_Pir_And64 (Raw, 15);
      if Mis /= 0 then
         Pad := 16 - Mis;
      else
         Pad := 0;
      end if;
      New_Cur := Raw + Pad;
      New_Rem := Slab_Sz - Pad;

      while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
         Pir_Os_Thread_Yield;
      end loop;
      if G_Heap_Used > Lim or else Sz > Lim - G_Heap_Used then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         Pir_Os_Free (Raw);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      if G_Slab_Rem < Stride then
         G_Slab_Cur := New_Cur;
         G_Slab_Rem := New_Rem;
      else
         Unused_Raw := Raw;
      end if;
      P := G_Slab_Cur + 16;
      G_Slab_Cur := G_Slab_Cur + Stride;
      G_Slab_Rem := G_Slab_Rem - Stride;
      Addr_To_I64 (P - 8).all  := Sz;
      Addr_To_I64 (P - 16).all := ADA_HEAP_MAGIC_SLAB;
      G_Heap_Used := G_Heap_Used + Sz;
      Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);

      if Unused_Raw /= 0 then
         Pir_Os_Free (Unused_Raw);
      end if;
      return P;
   end Alloc_Slab_Refill_Locked;

   function Alloc (Bytes : Long_Integer) return Long_Integer is
      Sz     : Long_Integer;
      Lim    : Long_Integer;
      Cls    : Integer;
      Stride : Long_Integer;
      P      : Long_Integer;
      Words  : Small_Words_Ref;
      N_W    : Integer;
   begin
      if Bytes < 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      if Bytes > 0 then
         Sz := Bytes;
      else
         Sz := 1;
      end if;
      Lim := G_Heap_Limit;
      if G_Heap_Init /= 2 or else Lim = 0 then
         Lim := Init_Heap_Limit;
      end if;
      if Sz > ADA_HEAP_SMALL_MAX then
         return Alloc_Direct_Slow (Sz, 16, Lim);
      end if;

      Cls := Integer ((Sz - 1) / 16);
      while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
         Pir_Os_Thread_Yield;
      end loop;
      if G_Heap_Used > Lim or else Sz > Lim - G_Heap_Used then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;

      P := G_Free_Heads (Cls);
      if P /= 0 then
         G_Free_Heads (Cls) := Addr_To_I64 (P - 8).all;
         Addr_To_I64 (P - 8).all  := Sz;
         Addr_To_I64 (P - 16).all := ADA_HEAP_MAGIC_SLAB;
         G_Heap_Used := G_Heap_Used + Sz;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         Words := Addr_To_Words (P);
         N_W   := (Cls + 1) * 2;
         for W in 0 .. N_W - 1 loop
            Words (W) := 0;
         end loop;
         return P;
      end if;

      Stride := Long_Integer (Cls + 2) * 16;
      if G_Slab_Rem >= Stride then
         P := G_Slab_Cur + 16;
         G_Slab_Cur := G_Slab_Cur + Stride;
         G_Slab_Rem := G_Slab_Rem - Stride;
         Addr_To_I64 (P - 8).all  := Sz;
         Addr_To_I64 (P - 16).all := ADA_HEAP_MAGIC_SLAB;
         G_Heap_Used := G_Heap_Used + Sz;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         return P;
      end if;

      return Alloc_Slab_Refill_Locked (Sz, Stride, Lim);
   end Alloc;

   function Alloc_Aligned (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer is
      Sz  : Long_Integer;
      Al  : Long_Integer := Align;
      Lim : Long_Integer;
   begin
      if Bytes < 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      if Bytes > 0 then
         Sz := Bytes;
      else
         Sz := 1;
      end if;
      if Al <= 16 then
         if Sz <= ADA_HEAP_SMALL_MAX then
            return Alloc (Sz);
         end if;
         Al := 16;
      end if;
      Lim := G_Heap_Limit;
      if G_Heap_Init /= 2 or else Lim = 0 then
         Lim := Init_Heap_Limit;
      end if;
      return Alloc_Direct_Slow (Sz, Al, Lim);
   end Alloc_Aligned;

   procedure Free_Slow (Used_P : Long_Integer; P : Long_Integer; Tag_Hint : Long_Integer) is
      Tag : Long_Integer;
      Raw : Long_Integer;
      Sz  : Long_Integer;
      Dum : Long_Integer;
   begin
      if Tag_Hint /= ADA_HEAP_MAGIC_DIRECT and then Tag_Hint /= ADA_HEAP_MAGIC_ALIGNED then
         return;
      end if;
      Tag := Ada_Pir_Atomic_Xchg_I64 (P - 16, 0);
      if Tag = ADA_HEAP_MAGIC_DIRECT then
         Sz  := Addr_To_I64 (P - 8).all;
         Raw := P - 16;
      elsif Tag = ADA_HEAP_MAGIC_ALIGNED then
         Sz  := Addr_To_I64 (P - 8).all;
         Raw := Addr_To_I64 (P - 24).all;
      else
         return;
      end if;
      while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
         Pir_Os_Thread_Yield;
      end loop;
      G_Heap_Used := G_Heap_Used - Sz;
      Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
      if Used_P /= 0 then
         Dum := Ada_Pir_Atomic_Sub_I64 (Used_P, Sz);
      end if;
      Pir_Os_Free (Raw);
   end Free_Slow;

   procedure Free (P : Long_Integer) is
      Tag : Long_Integer;
      Sz  : Long_Integer;
      Cls : Integer;
   begin
      if P = 0 then
         return;
      end if;
      Tag := Addr_To_I64 (P - 16).all;
      if Tag = ADA_HEAP_MAGIC_SLAB then
         while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
            Pir_Os_Thread_Yield;
         end loop;
         if Addr_To_I64 (P - 16).all = ADA_HEAP_MAGIC_SLAB then
            Addr_To_I64 (P - 16).all := 0;
            Sz  := Addr_To_I64 (P - 8).all;
            Cls := Integer ((Sz - 1) / 16);
            Addr_To_I64 (P - 8).all := G_Free_Heads (Cls);
            G_Free_Heads (Cls) := P;
            G_Heap_Used := G_Heap_Used - Sz;
         end if;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         return;
      end if;
      Free_Slow (0, P, Tag);
   end Free;

   function Pool_Alloc_Aligned
     (Used_P : Long_Integer; Limit : Long_Integer; Bytes : Long_Integer; Align : Long_Integer)
      return Long_Integer
   is
      Req : Long_Integer;
      Cur : Long_Integer;
      P   : Long_Integer;
   begin
      if Used_P = 0 or else Limit <= 0 or else Bytes < 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      if Bytes > 0 then
         Req := Bytes;
      else
         Req := 1;
      end if;
      if Req > Limit then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Cur := Ada_Pir_Atomic_Load_I64 (Used_P);
      if Cur < 0 or else Cur > Limit - Req then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      if Align <= 16 then
         P := Alloc (Req);
      else
         P := Alloc_Aligned (Req, Align);
      end if;
      loop
         Cur := Ada_Pir_Atomic_Load_I64 (Used_P);
         if Cur < 0 or else Cur > Limit - Req then
            Free (P);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         exit when Ada_Pir_Atomic_Cas_I64 (Used_P, Cur, Cur + Req) /= 0;
      end loop;
      return P;
   end Pool_Alloc_Aligned;

   function Pool_Alloc (Used_P : Long_Integer; Limit : Long_Integer; Bytes : Long_Integer) return Long_Integer is
   begin
      return Pool_Alloc_Aligned (Used_P, Limit, Bytes, 16);
   end Pool_Alloc;

   procedure Pool_Free (Used_P : Long_Integer; P : Long_Integer) is
      Tag : Long_Integer;
      Sz  : Long_Integer := 0;
      Cls : Integer;
      Dum : Long_Integer;
   begin
      if P = 0 then
         return;
      end if;
      Tag := Addr_To_I64 (P - 16).all;
      if Tag = ADA_HEAP_MAGIC_SLAB then
         while Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Heap_Lock'Address), 0, 1) = 0 loop
            Pir_Os_Thread_Yield;
         end loop;
         if Addr_To_I64 (P - 16).all = ADA_HEAP_MAGIC_SLAB then
            Addr_To_I64 (P - 16).all := 0;
            Sz  := Addr_To_I64 (P - 8).all;
            Cls := Integer ((Sz - 1) / 16);
            Addr_To_I64 (P - 8).all := G_Free_Heads (Cls);
            G_Free_Heads (Cls) := P;
            G_Heap_Used := G_Heap_Used - Sz;
         end if;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Heap_Lock'Address), 0);
         if Sz /= 0 and then Used_P /= 0 then
            Dum := Ada_Pir_Atomic_Sub_I64 (Used_P, Sz);
         end if;
         return;
      end if;
      Free_Slow (Used_P, P, Tag);
   end Pool_Free;

   -- =========================================================================
   -- Stack Overflow Handler
   -- =========================================================================

   function Install_Stack_Overflow_Handler return Long_Integer is
   begin
      Pir_Os_Set_Stack_Overflow_Tag (Ada_Pir_Exc_Tag (EXC_STORAGE_ERROR));
      return Pir_Os_Stack_Guard_Install;
   end Install_Stack_Overflow_Handler;

   procedure Uninstall_Stack_Overflow_Handler (Alt_Buf : Long_Integer) is
   begin
      Ss_Destroy;
      Pir_Os_Stack_Guard_Uninstall (Alt_Buf);
   end Uninstall_Stack_Overflow_Handler;

   -- =========================================================================
   -- Secondary Stack
   -- =========================================================================

   procedure Ensure_Ss_Key is
      K : Long_Integer;
   begin
      if Once_Begin (Long_Integer (G_Ss_Key_Init'Address)) then
         K := Pir_Os_Tls_Key_New (Long_Integer (Ss_Tls_Dtor'Address));
         Ada_Pir_Atomic_Store_I64 (Long_Integer (G_Ss_Key'Address), K);
         Once_Done (Long_Integer (G_Ss_Key_Init'Address));
      end if;
   end Ensure_Ss_Key;

   procedure Ss_Set_Cur (C : Long_Integer; Ensure_Key : Boolean := False) is
      K : Long_Integer;
   begin
      Ada_Pir_Tls_Set (TLS_SS_CUR, C);
      if Ensure_Key then
         Ensure_Ss_Key;
      end if;
      K := Ada_Pir_Atomic_Load_I64 (Long_Integer (G_Ss_Key'Address));
      if K /= 0 then
         Pir_Os_Tls_Key_Set (K, C);
      end if;
   end Ss_Set_Cur;

   procedure Ss_Free_Forward (Head : Long_Integer) is
      C  : Long_Integer := Head;
      Nx : Long_Integer;
   begin
      while C /= 0 loop
         Nx := Ada_Pir_Load_I64 (C + SS_OFF_NEXT);
         Pir_Os_Free (C);
         C := Nx;
      end loop;
   end Ss_Free_Forward;

   procedure Ss_Free_Chain (C_In : Long_Integer) is
      C  : Long_Integer := C_In;
      Pv : Long_Integer;
   begin
      if C = 0 then
         return;
      end if;
      loop
         Pv := Ada_Pir_Load_I64 (C + SS_OFF_PREV);
         exit when Pv = 0;
         C := Pv;
      end loop;
      Ss_Free_Forward (C);
   end Ss_Free_Chain;

   procedure Ss_Tls_Dtor (Val : Long_Integer) is
   begin
      if Val = Ada_Pir_Tls_Get (TLS_SS_CUR) then
         Ada_Pir_Tls_Set (TLS_SS_CUR, 0);
      end if;
      Ss_Free_Chain (Val);
   end Ss_Tls_Dtor;

   procedure Ss_Destroy is
      C : constant Long_Integer := Ada_Pir_Tls_Get (TLS_SS_CUR);
   begin
      Ss_Set_Cur (0, Ensure_Key => True);
      Ss_Free_Chain (C);
   end Ss_Destroy;

   function Ss_New_Chunk (Cap_In : Long_Integer; Base_Off : Long_Integer) return Long_Integer is
      Cap : Long_Integer := Cap_In;
      C   : Long_Integer;
   begin
      if Cap < 65536 then
         Cap := 65536;
      end if;
      if Cap > Long_Integer'Last - SS_HDR_SZ then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      C := Pir_Os_Alloc (SS_HDR_SZ + Cap);
      if C = 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Addr_To_I64 (C + SS_OFF_PREV).all := 0;
      Addr_To_I64 (C + SS_OFF_NEXT).all := 0;
      Addr_To_I64 (C + SS_OFF_BASE).all := Base_Off;
      Addr_To_I64 (C + SS_OFF_CAP).all  := Cap;
      Addr_To_I64 (C + SS_OFF_USED).all := 0;
      -- Store low 4 bits of C in pad slot (+40): 0 means (C + SS_HDR_SZ) is 16-byte aligned.
      Addr_To_I64 (C + 40).all          := Ada_Pir_And64 (C, 15);
      return C;
   end Ss_New_Chunk;

   function Ss_Mark return Long_Integer is
      Cur : constant Long_Integer := Ada_Pir_Tls_Get (TLS_SS_CUR);
   begin
      if Cur = 0 then
         return 0;
      end if;
      return Addr_To_I64 (Cur + SS_OFF_BASE).all + Addr_To_I64 (Cur + SS_OFF_USED).all;
   end Ss_Mark;

   procedure Ss_Try_Alloc_In_Chunk
     (C : Long_Integer; Sz : Long_Integer; Al : Long_Integer;
      Out_P : out Long_Integer; Ok : out Boolean) is
      Base_Addr : constant Long_Integer := C + SS_HDR_SZ;
      Cap       : constant Long_Integer := Addr_To_I64 (C + SS_OFF_CAP).all;
      Used      : constant Long_Integer := Addr_To_I64 (C + SS_OFF_USED).all;
      Cur_Addr  : Long_Integer;
      Mis       : Long_Integer;
      Pad       : Long_Integer;
      Aligned   : Long_Integer;
   begin
      Out_P := 0;
      Ok    := False;
      if Used > Cap then
         return;
      end if;
      Cur_Addr := Base_Addr + Used;
      Mis := Ada_Pir_And64 (Cur_Addr, Al - 1);
      if Mis = 0 then
         Pad := 0;
      else
         Pad := Al - Mis;
      end if;
      if Pad > Cap - Used then
         return;
      end if;
      Aligned := Used + Pad;
      if Sz > Cap - Aligned then
         return;
      end if;
      Out_P := Base_Addr + Aligned;
      Addr_To_I64 (C + SS_OFF_USED).all := Aligned + Sz;
      Ok := True;
   end Ss_Try_Alloc_In_Chunk;

   function Ss_Alloc (Bytes : Long_Integer; Align : Long_Integer) return Long_Integer is
      Sz       : Long_Integer;
      Al       : Long_Integer;
      Cur      : Long_Integer;
      P        : Long_Integer := 0;
      Ok       : Boolean := False;
      Used     : Long_Integer;
      Aligned  : Long_Integer;
      Nx       : Long_Integer;
      Need     : Long_Integer;
      Cap      : Long_Integer;
      Doubled  : Long_Integer;
      Next_Cap : Long_Integer;
      Next_Base : Long_Integer;
      Nc       : Long_Integer;
      Max_Grow : constant Long_Integer := 4 * 1024 * 1024;
   begin
      if Bytes < 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      if Bytes > 0 then
         Sz := Bytes;
      else
         Sz := 1;
      end if;

      -- Hot fast path: Align <= 16 and current chunk exists with 16-byte-aligned base
      if Align <= 16 then
         if Align <= 8 then
            Al := 8;
         else
            Al := 16;
         end if;
         Cur := Ada_Pir_Tls_Get (TLS_SS_CUR);
         if Cur /= 0 and then Addr_To_I64 (Cur + 40).all = 0 then
            Cap  := Addr_To_I64 (Cur + SS_OFF_CAP).all;
            Used := Addr_To_I64 (Cur + SS_OFF_USED).all;
            if Used <= Cap then
               if Al = 8 then
                  Aligned := ((Used + 7) / 8) * 8;
               else
                  Aligned := ((Used + 15) / 16) * 16;
               end if;
               if Aligned <= Cap and then Sz <= Cap - Aligned then
                  Addr_To_I64 (Cur + SS_OFF_USED).all := Aligned + Sz;
                  return Cur + SS_HDR_SZ + Aligned;
               end if;
            end if;
         end if;
      else
         Al := Align;
         if Ada_Pir_And64 (Al, Al - 1) /= 0 or else Al > 4096 then
            Al := 16;
         end if;
         Cur := Ada_Pir_Tls_Get (TLS_SS_CUR);
      end if;

      if Sz > Long_Integer'Last - Al then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;

      if Cur = 0 then
         Need := Sz + Al;
         if Need < 65536 then
            Need := 65536;
         end if;
         Cur := Ss_New_Chunk (Need, 0);
         Ss_Set_Cur (Cur, Ensure_Key => True);
      end if;

      Ss_Try_Alloc_In_Chunk (Cur, Sz, Al, P, Ok);
      if Ok then
         return P;
      end if;

      Nx := Addr_To_I64 (Cur + SS_OFF_NEXT).all;
      if Nx /= 0 then
         Addr_To_I64 (Nx + SS_OFF_USED).all := 0;
         Ss_Try_Alloc_In_Chunk (Nx, Sz, Al, P, Ok);
         if Ok then
            Ss_Set_Cur (Nx);
            return P;
         end if;
      end if;

      Ss_Free_Forward (Nx);
      Addr_To_I64 (Cur + SS_OFF_NEXT).all := 0;

      Need := Sz + Al;
      Cap  := Addr_To_I64 (Cur + SS_OFF_CAP).all;
      if Cap <= Long_Integer'Last / 2 then
         Doubled := Cap * 2;
      else
         Doubled := Long_Integer'Last;
      end if;
      if Doubled > Max_Grow then
         Next_Cap := Max_Grow;
      else
         Next_Cap := Doubled;
      end if;
      if Next_Cap < Need then
         Next_Cap := Need;
      end if;
      Next_Base := Addr_To_I64 (Cur + SS_OFF_BASE).all + Cap;
      Nc := Ss_New_Chunk (Next_Cap, Next_Base);
      Addr_To_I64 (Nc + SS_OFF_PREV).all := Cur;
      Addr_To_I64 (Cur + SS_OFF_NEXT).all := Nc;
      Ss_Set_Cur (Nc);
      Ss_Try_Alloc_In_Chunk (Nc, Sz, Al, P, Ok);
      if not Ok then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      return P;
   end Ss_Alloc;

   procedure Ss_Release (Mark : Long_Integer) is
      Cur  : Long_Integer := Ada_Pir_Tls_Get (TLS_SS_CUR);
      Pv   : Long_Integer;
      Base : Long_Integer;
      Cap  : Long_Integer;
      Off  : Long_Integer;
      Keep : Long_Integer;
      Nx   : Long_Integer;
      Tail : Long_Integer;
   begin
      if Cur = 0 then
         return;
      end if;
      -- Fast path: release within the current chunk (avoids chunk-chain walk and TLS/pthread_setspecific).
      Base := Addr_To_I64 (Cur + SS_OFF_BASE).all;
      Off  := Mark - Base;
      Cap  := Addr_To_I64 (Cur + SS_OFF_CAP).all;
      if Base >= 0 and then Off >= 0 and then Off <= Cap then
         if Addr_To_I64 (Cur + SS_OFF_USED).all /= Off then
            Addr_To_I64 (Cur + SS_OFF_USED).all := Off;
         end if;
         return;
      end if;
      loop
         Pv   := Ada_Pir_Load_I64 (Cur + SS_OFF_PREV);
         Base := Ada_Pir_Load_I64 (Cur + SS_OFF_BASE);
         exit when Pv = 0 or else Ada_Pir_U64_Le (Base, Mark) /= 0;
         Ada_Pir_Store_I64 (Cur + SS_OFF_USED, 0);
         Cur := Pv;
      end loop;
      Base := Ada_Pir_Load_I64 (Cur + SS_OFF_BASE);
      Cap  := Ada_Pir_Load_I64 (Cur + SS_OFF_CAP);
      if Ada_Pir_U64_Le (Base, Mark) /= 0 then
         Off := Ada_Pir_I64_Sub_Wrap (Mark, Base);
         if Ada_Pir_U64_Le (Off, Cap) /= 0 then
            Ada_Pir_Store_I64 (Cur + SS_OFF_USED, Off);
         else
            Ada_Pir_Store_I64 (Cur + SS_OFF_USED, Cap);
         end if;
      else
         Ada_Pir_Store_I64 (Cur + SS_OFF_USED, 0);
      end if;
      Keep := Cur;
      Nx := Ada_Pir_Load_I64 (Keep + SS_OFF_NEXT);
      if Nx /= 0 and then Ada_Pir_Load_I64 (Nx + SS_OFF_CAP) <= 1024 * 1024 then
         Keep := Nx;
      end if;
      Tail := Ada_Pir_Load_I64 (Keep + SS_OFF_NEXT);
      Ada_Pir_Store_I64 (Keep + SS_OFF_NEXT, 0);
      Ss_Free_Forward (Tail);
      Ss_Set_Cur (Cur);
   end Ss_Release;

   -- =========================================================================
   -- Dynamic Discrete 'WIDTH & Fixed-Point Attributes / Exact Arithmetic
   -- =========================================================================

   function Int_Width (Lo : Long_Integer; Hi : Long_Integer) return Integer is
      B1 : array (0 .. 31) of Character;
      B2 : array (0 .. 31) of Character;
      N1, N2 : Integer;
   begin
      if Hi < Lo then
         return 0;
      end if;
      N1 := Img_I64 (Lo, Long_Integer (B1 (0)'Address));
      N2 := Img_I64 (Hi, Long_Integer (B2 (0)'Address));
      if N1 > N2 then
         return N1;
      end if;
      return N2;
   end Int_Width;

   function Enum_Width (Tbl : Long_Integer; Cnt : Integer; Lo : Long_Integer; Hi : Long_Integer) return Integer is
      S, E : Long_Integer;
      W    : Integer := 0;
      Len  : Integer;
      Ep   : Long_Integer;
   begin
      if Hi < Lo or else Cnt <= 0 or else Tbl = 0 then
         return 0;
      end if;
      if Lo < 0 then
         S := 0;
      else
         S := Lo;
      end if;
      if Hi >= Long_Integer (Cnt) then
         E := Long_Integer (Cnt - 1);
      else
         E := Hi;
      end if;
      for I in S .. E loop
         Ep := Ada_Pir_Load_I64 (Tbl + I * 8);
         Len := Cstr_Len (Ep);
         if Len > W then
            W := Len;
         end if;
      end loop;
      return W;
   end Enum_Width;

   procedure Fixed_Pow2_Ratio
     (Sub_Small : Long_Float; Base_Small : Long_Float;
      K_Out : out Integer; Ok : out Boolean) is
      R    : Long_Float;
      Bits : Long_Integer;
      ExpB : Integer;
      Frac : Long_Integer;
   begin
      K_Out := 0;
      Ok    := False;
      if not (Sub_Small >= Base_Small) then
         return;
      end if;
      R := Sub_Small / Base_Small;
      Bits := Ada_Pir_F64_To_Bits (R);
      if Bits <= 0 then
         return;
      end if;
      Frac := Ada_Pir_And64 (Bits, 16#000F_FFFF_FFFF_FFFF#);
      if Frac /= 0 then
         return;
      end if;
      ExpB := Integer (Ada_Pir_Shr64 (Bits, 52));
      if ExpB >= 1023 and then ExpB <= 1023 + 62 then
         K_Out := ExpB - 1023;
         Ok := True;
      end if;
   end Fixed_Pow2_Ratio;

   function Fixed_Mantissa (Lo : Long_Integer; Hi : Long_Integer; Base_Small : Long_Float; Sub_Small : Long_Float) return Integer is
      Mt      : Long_Integer;
      K, P, B : Integer;
      Ok      : Boolean;
      R, P2   : Long_Float;
   begin
      if Hi < Lo then
         return 0;
      end if;
      Mt := Max_Abs_Range_U64 (Lo, Hi);
      if Mt = 0 then
         return 0;
      end if;
      if not (Base_Small > 0.0) or else not (Sub_Small > 0.0) then
         return 1;
      end if;
      Fixed_Pow2_Ratio (Sub_Small, Base_Small, K, Ok);
      if Ok then
         if Ada_Pir_U64_Le (Mt, 1) /= 0 then
            P := 0;
         else
            P := 64 - Ada_Pir_Clz64 (Ada_Pir_I64_Sub_Wrap (Mt, 1));
         end if;
         B := P - K;
         if B < 1 then B := 1; end if;
         if B > 63 then B := 63; end if;
         return B;
      end if;
      R := Ada_Pir_U64_To_F64 (Mt) * (Base_Small / Sub_Small);
      if not (R > 0.0) then
         return 1;
      end if;
      B := 1;
      P2 := 2.0;
      while B < 63 and then P2 < R loop
         P2 := P2 * 2.0;
         B := B + 1;
      end loop;
      return B;
   end Fixed_Mantissa;

   function Fixed_Large_Ticks (Lo : Long_Integer; Hi : Long_Integer; Base_Small : Long_Float; Sub_Small : Long_Float) return Long_Integer is
      B   : constant Integer := Fixed_Mantissa (Lo, Hi, Base_Small, Sub_Small);
      Mag : Long_Integer;
      K   : Integer;
      Ok  : Boolean;
      V, R : Long_Float;
   begin
      if B <= 0 then
         return 0;
      end if;
      if B >= 63 then
         Mag := Long_Integer'Last;
      else
         Mag := Ada_Pir_I64_Sub_Wrap (Ada_Pir_Shl64 (1, B), 1);
      end if;
      if not (Base_Small > 0.0) or else not (Sub_Small > 0.0) then
         return Mag;
      end if;
      Fixed_Pow2_Ratio (Sub_Small, Base_Small, K, Ok);
      if Ok then
         if K >= 63 or else Ada_Pir_U64_Lt (Ada_Pir_Shr64 (Long_Integer'Last, K), Mag) /= 0 then
            return Long_Integer'Last;
         end if;
         return Ada_Pir_Shl64 (Mag, K);
      end if;
      V := Ada_Pir_U64_To_F64 (Mag) * (Sub_Small / Base_Small);
      if not (V >= 0.0) then
         return 0;
      end if;
      if not (V < 9_223_372_036_854_775_808.0) then
         return Long_Integer'Last;
      end if;
      R := V + 0.5;
      if not (R < 9_223_372_036_854_775_808.0) then
         return Long_Integer'Last;
      end if;
      -- Exact floor of R in [0 .. 2^63 - 1]
      return F64_To_I64_Round (V, 0, Long_Integer'Last, 0);
   end Fixed_Large_Ticks;

   function Fixed_Fore (Lo : Long_Integer; Hi : Long_Integer; Base_Small : Long_Float) return Integer is
      Mt     : Long_Integer;
      M, P10 : Long_Float;
      N      : Integer := 2;
   begin
      if Hi < Lo then
         return 2;
      end if;
      Mt := Max_Abs_Range_U64 (Lo, Hi);
      M := Ada_Pir_U64_To_F64 (Mt) * Base_Small;
      P10 := 10.0;
      while N < 39 and then M >= P10 loop
         N := N + 1;
         P10 := P10 * 10.0;
      end loop;
      return N;
   end Fixed_Fore;

   function Fixed_Fore_Rat (Lo : Long_Integer; Hi : Long_Integer; Sm_Num : Long_Integer; Sm_Den : Long_Integer) return Integer is
      Mt               : Long_Integer;
      Prod_Lo, Prod_Hi : Long_Integer;
      Thr_Lo, Thr_Hi   : Long_Integer;
      Max_Lo, Max_Hi   : Long_Integer;
      R_Lo, R_Hi       : Long_Integer;
      T_Lo, T_Hi       : Long_Integer;
      N : Integer := 2;
   begin
      if Hi < Lo then
         return 2;
      end if;
      if Sm_Num <= 0 or else Sm_Den <= 0 then
         return Fixed_Fore (Lo, Hi, 1.0);
      end if;
      Mt := Max_Abs_Range_U64 (Lo, Hi);
      Ada_Pir_U128_Mul (Mt, Sm_Num, Prod_Lo, Prod_Hi);
      Ada_Pir_U128_Mul (Sm_Den, 10, Thr_Lo, Thr_Hi);
      Ada_Pir_U128_Divmod (-1, -1, 10, 0, Max_Lo, Max_Hi, R_Lo, R_Hi);
      while N < 39 and then Ada_Pir_U128_Ge (Prod_Lo, Prod_Hi, Thr_Lo, Thr_Hi) /= 0 loop
         N := N + 1;
         exit when Ada_Pir_U128_Ge (Thr_Lo, Thr_Hi, Max_Lo, Max_Hi) /= 0 and then not (Thr_Lo = Max_Lo and then Thr_Hi = Max_Hi);
         Ada_Pir_U128_Mul (Thr_Lo, 10, T_Lo, T_Hi);
         Thr_Hi := Ada_Pir_I64_Add_Wrap (T_Hi, Ada_Pir_I64_Mul_Wrap (Thr_Hi, 10));
         Thr_Lo := T_Lo;
      end loop;
      return N;
   end Fixed_Fore_Rat;

   function Apply_Signed_Q (Q_Lo : Long_Integer; Q_Hi : Long_Integer; Neg : Boolean; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer is
      V  : Long_Integer := 0;
      Ok : Boolean := False;
   begin
      Try_Apply_Signed_U64 (Q_Lo, Q_Hi, Neg, V, Ok);
      if not Ok then
         if Chk /= 0 then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return V;
      end if;
      if Chk /= 0 and then (V < Lo or else V > Hi) then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      return V;
   end Apply_Signed_Q;

   function Fixed_Mul_I64 (A : Long_Integer; B : Long_Integer; Snum : Long_Integer; Sden : Long_Integer; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer is
      Neg : Boolean;
      Ua, Ub, Usn, Ud, G : Long_Integer;
      P_Lo, P_Hi : Long_Integer;
      W0, C0, T1_Lo, T1_Hi, W1, W2 : Long_Integer;
      Q2, R2, Q1_Lo, Q1_Hi, R1_Lo, R1_Hi : Long_Integer;
      Q_Lo, Q_Hi, R_Lo, R_Hi : Long_Integer;
      R2x_Lo, R2x_Hi : Long_Integer;
   begin
      if Sden = 0 then
         if Chk /= 0 then Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR); end if;
         return 0;
      end if;
      if A = 0 or else B = 0 or else Snum = 0 then
         if Chk /= 0 and then (0 < Lo or else 0 > Hi) then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return 0;
      end if;
      Neg := (A < 0) xor (B < 0) xor (Snum < 0) xor (Sden < 0);
      Ua  := Abs_U64 (A);
      Ub  := Abs_U64 (B);
      Usn := Abs_U64 (Snum);
      Ud  := Abs_U64 (Sden);

      G := Gcd_U64 (Usn, Ud);
      Usn := Ada_Pir_U64_Div (Usn, G);
      Ud  := Ada_Pir_U64_Div (Ud, G);
      if Ada_Pir_U64_Lt (1, Ud) /= 0 then
         G  := Gcd_U64 (Ua, Ud);
         Ua := Ada_Pir_U64_Div (Ua, G);
         Ud := Ada_Pir_U64_Div (Ud, G);
      end if;
      if Ada_Pir_U64_Lt (1, Ud) /= 0 then
         G  := Gcd_U64 (Ub, Ud);
         Ub := Ada_Pir_U64_Div (Ub, G);
         Ud := Ada_Pir_U64_Div (Ud, G);
      end if;

      -- 192-bit numerator: (W2 : W1 : W0) = Ua * Ub * Usn
      Ada_Pir_U128_Mul (Ua, Ub, P_Lo, P_Hi);
      Ada_Pir_U128_Mul (P_Lo, Usn, W0, C0);
      Ada_Pir_U128_Mul (P_Hi, Usn, T1_Lo, T1_Hi);
      Ada_Pir_U128_Add (T1_Lo, T1_Hi, C0, 0, W1, W2);

      -- Divide 192-bit by 64-bit Ud
      Q2 := Ada_Pir_U64_Div (W2, Ud);
      R2 := Ada_Pir_U64_Rem (W2, Ud);
      if Q2 /= 0 then
         if Chk /= 0 then Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR); end if;
         if Neg then return Long_Integer'First; else return Long_Integer'Last; end if;
      end if;
      Ada_Pir_U128_Divmod (W1, R2, Ud, 0, Q1_Lo, Q1_Hi, R1_Lo, R1_Hi);
      if Q1_Lo /= 0 or else Q1_Hi /= 0 then
         if Chk /= 0 then Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR); end if;
         if Neg then return Long_Integer'First; else return Long_Integer'Last; end if;
      end if;
      Ada_Pir_U128_Divmod (W0, R1_Lo, Ud, 0, Q_Lo, Q_Hi, R_Lo, R_Hi);
      -- Round halfway away from zero: if 2 * R >= Ud, Q += 1
      Ada_Pir_U128_Add (R_Lo, R_Hi, R_Lo, R_Hi, R2x_Lo, R2x_Hi);
      if Ada_Pir_U128_Ge (R2x_Lo, R2x_Hi, Ud, 0) /= 0 then
         Ada_Pir_U128_Add (Q_Lo, Q_Hi, 1, 0, Q_Lo, Q_Hi);
      end if;
      return Apply_Signed_Q (Q_Lo, Q_Hi, Neg, Lo, Hi, Chk);
   end Fixed_Mul_I64;

   function Fixed_Div_I64 (A : Long_Integer; B : Long_Integer; Snum : Long_Integer; Sden : Long_Integer; Lo : Long_Integer; Hi : Long_Integer; Chk : Integer) return Long_Integer is
      Neg : Boolean;
      Ua, Ub, Usn, Ud : Long_Integer;
      N_Lo, N_Hi, D_Lo, D_Hi : Long_Integer;
      Q_Lo, Q_Hi, R_Lo, R_Hi : Long_Integer;
      R2x_Lo, R2x_Hi : Long_Integer;
   begin
      if B = 0 or else Sden = 0 then
         if Chk /= 0 then Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR); end if;
         return 0;
      end if;
      if A = 0 or else Snum = 0 then
         if Chk /= 0 and then (0 < Lo or else 0 > Hi) then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return 0;
      end if;
      Neg := (A < 0) xor (B < 0) xor (Snum < 0) xor (Sden < 0);
      Ua  := Abs_U64 (A);
      Ub  := Abs_U64 (B);
      Usn := Abs_U64 (Snum);
      Ud  := Abs_U64 (Sden);
      Ada_Pir_U128_Mul (Ua, Usn, N_Lo, N_Hi);
      Ada_Pir_U128_Mul (Ub, Ud, D_Lo, D_Hi);
      Ada_Pir_U128_Divmod (N_Lo, N_Hi, D_Lo, D_Hi, Q_Lo, Q_Hi, R_Lo, R_Hi);
      Ada_Pir_U128_Add (R_Lo, R_Hi, R_Lo, R_Hi, R2x_Lo, R2x_Hi);
      if Ada_Pir_U128_Ge (R2x_Lo, R2x_Hi, D_Lo, D_Hi) /= 0 then
         Ada_Pir_U128_Add (Q_Lo, Q_Hi, 1, 0, Q_Lo, Q_Hi);
      end if;
      return Apply_Signed_Q (Q_Lo, Q_Hi, Neg, Lo, Hi, Chk);
   end Fixed_Div_I64;

   procedure U256_Mul_U64 (X : in out U256_Arr; M : Long_Integer) is
      Carry : Long_Integer := 0;
      P_Lo, P_Hi, S_Lo, S_Hi : Long_Integer;
   begin
      for I in 0 .. 3 loop
         Ada_Pir_U128_Mul (X (I), M, P_Lo, P_Hi);
         Ada_Pir_U128_Add (P_Lo, P_Hi, Carry, 0, S_Lo, S_Hi);
         X (I) := S_Lo;
         Carry := S_Hi;
      end loop;
   end U256_Mul_U64;

   function U256_Ge (A : U256_Arr; B : U256_Arr) return Boolean is
   begin
      for I in reverse 0 .. 3 loop
         if A (I) /= B (I) then
            return Ada_Pir_U64_Lt (A (I), B (I)) = 0;
         end if;
      end loop;
      return True;
   end U256_Ge;

   procedure U256_Sub (A : in out U256_Arr; B : U256_Arr) is
      Borrow : Long_Integer := 0;
      Ai, Bi, T1, T2 : Long_Integer;
      B1, B2 : Boolean;
   begin
      for I in 0 .. 3 loop
         Ai := A (I);
         Bi := B (I);
         B1 := Ada_Pir_U64_Lt (Ai, Bi) /= 0;
         T1 := Ada_Pir_I64_Sub_Wrap (Ai, Bi);
         B2 := Ada_Pir_U64_Lt (T1, Borrow) /= 0;
         T2 := Ada_Pir_I64_Sub_Wrap (T1, Borrow);
         A (I) := T2;
         if B1 or else B2 then
            Borrow := 1;
         else
            Borrow := 0;
         end if;
      end loop;
   end U256_Sub;

   procedure U256_Shl1 (A : in out U256_Arr; Carry_In : Long_Integer) is
      C : Long_Integer := Carry_In;
      Next_C : Long_Integer;
   begin
      for I in 0 .. 3 loop
         Next_C := Ada_Pir_Shr64 (A (I), 63);
         A (I)  := Ada_Pir_Or64 (Ada_Pir_Shl64 (A (I), 1), C);
         C      := Next_C;
      end loop;
   end U256_Shl1;

   procedure U256_Div_Round
     (Num    : U256_Arr;
      Den    : U256_Arr;
      Q_Lo   : out Long_Integer;
      Q_Hi   : out Long_Integer;
      Ovf    : out Boolean)
   is
      Rem_V : U256_Arr := (0, 0, 0, 0);
      QL    : Long_Integer := 0;
      QH    : Long_Integer := 0;
      Bit   : Long_Integer;
      W_Idx : Integer;
      B_Idx : Integer;
   begin
      Ovf := False;
      for I in reverse 0 .. 255 loop
         W_Idx := I / 64;
         B_Idx := I rem 64;
         Bit   := Ada_Pir_And64 (Ada_Pir_Shr64 (Num (W_Idx), B_Idx), 1);
         U256_Shl1 (Rem_V, Bit);
         if U256_Ge (Rem_V, Den) then
            U256_Sub (Rem_V, Den);
            if I >= 64 then
               Q_Lo := 0;
               Q_Hi := 1;
               Ovf  := True;
               return;
            end if;
            QL := Ada_Pir_Or64 (QL, Ada_Pir_Shl64 (1, I));
         end if;
      end loop;
      U256_Shl1 (Rem_V, 0);
      if U256_Ge (Rem_V, Den) then
         Ada_Pir_U128_Add (QL, QH, 1, 0, QL, QH);
      end if;
      Q_Lo := QL;
      Q_Hi := QH;
   end U256_Div_Round;

   function Fixed_Rat_Op_I64
     (A, B, F1, F2, G1, G2, Lo, Hi : Long_Integer;
      Chk : Integer; Is_Div : Boolean) return Long_Integer
   is
      Neg  : Boolean;
      Num  : U256_Arr := (0, 0, 0, 0);
      Den  : U256_Arr := (0, 0, 0, 0);
      Q_Lo, Q_Hi : Long_Integer := 0;
      Ovf  : Boolean := False;
   begin
      if G1 = 0 or else G2 = 0 or else (Is_Div and then B = 0) then
         if Chk /= 0 then Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR); end if;
         return 0;
      end if;
      if A = 0 or else F1 = 0 or else F2 = 0 or else (not Is_Div and then B = 0) then
         if Chk /= 0 and then (0 < Lo or else 0 > Hi) then
            Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
         end if;
         return 0;
      end if;
      Neg := (A < 0) xor (B < 0) xor (F1 < 0) xor (F2 < 0) xor (G1 < 0) xor (G2 < 0);
      Num (0) := Abs_U64 (A);
      if not Is_Div then
         U256_Mul_U64 (Num, Abs_U64 (B));
      end if;
      U256_Mul_U64 (Num, Abs_U64 (F1));
      U256_Mul_U64 (Num, Abs_U64 (F2));
      if Is_Div then
         Den (0) := Abs_U64 (B);
         U256_Mul_U64 (Den, Abs_U64 (G1));
      else
         Den (0) := Abs_U64 (G1);
      end if;
      U256_Mul_U64 (Den, Abs_U64 (G2));
      U256_Div_Round (Num, Den, Q_Lo, Q_Hi, Ovf);
      if Ovf then
         if Chk /= 0 then Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR); end if;
         if Neg then return Long_Integer'First; else return Long_Integer'Last; end if;
      end if;
      return Apply_Signed_Q (Q_Lo, Q_Hi, Neg, Lo, Hi, Chk);
   end Fixed_Rat_Op_I64;

   function Fixed_Mul_Rat_I64
     (A : Long_Integer; B : Long_Integer; F1 : Long_Integer; F2 : Long_Integer;
      G1 : Long_Integer; G2 : Long_Integer; Lo : Long_Integer; Hi : Long_Integer;
      Chk : Integer) return Long_Integer
   is
   begin
      return Fixed_Rat_Op_I64 (A, B, F1, F2, G1, G2, Lo, Hi, Chk, Is_Div => False);
   end Fixed_Mul_Rat_I64;

   function Fixed_Div_Rat_I64
     (A : Long_Integer; B : Long_Integer; F1 : Long_Integer; F2 : Long_Integer;
      G1 : Long_Integer; G2 : Long_Integer; Lo : Long_Integer; Hi : Long_Integer;
      Chk : Integer) return Long_Integer
   is
   begin
      return Fixed_Rat_Op_I64 (A, B, F1, F2, G1, G2, Lo, Hi, Chk, Is_Div => True);
   end Fixed_Div_Rat_I64;

end Ada_Rt_Core;
