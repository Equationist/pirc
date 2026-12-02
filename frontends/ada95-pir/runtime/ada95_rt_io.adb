-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 I/O Runtime Implementation over PIR PAL + Ada95_Rt_Core.

with Ada95_Rt_Sys;  use Ada95_Rt_Sys;
with Ada95_Rt_Core; use Ada95_Rt_Core;

package body Ada95_Rt_IO is

   -- Text_IO / Binary_IO file struct (64 bytes):
   --   off  0: fd        (i32)
   --   off  4: mode      (i32: 0=In, 1=Out, 2=Append)
   --   off  8: is_std    (i32)
   --   off 12: pushed_ch (i32, -1 if none)
   --   off 16: name_ptr  (i64, null-terminated C string)
   --   off 24: elem_sz   (i64, used for binary I/O)
   --   off 32: col       (i64, 1-based)
   --   off 40: line      (i64, 1-based)
   --   off 48: page      (i64, 1-based)
   --   off 56: name_len  (i32)
   --   off 60: pad       (i32)

   FILE_REC_SIZE : constant := 64;
   MAX_I64_IO    : constant := 9223372036854775807;

   Std_In_Rec  : Long_Integer := 0;
   Std_Out_Rec : Long_Integer := 0;
   Std_Err_Rec : Long_Integer := 0;
   Cur_In_Rec  : Long_Integer := 0;
   Cur_Out_Rec : Long_Integer := 0;
   Cur_Err_Rec : Long_Integer := 0;

   procedure Init_File_Rec
     (F        : Long_Integer;
      Fd       : Integer;
      Mode     : Integer;
      Is_Std   : Integer;
      Name_Ptr : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer)
   is
   begin
      Ada_Pir_Store_I32 (F,      Fd);
      Ada_Pir_Store_I32 (F + 4,  Mode);
      Ada_Pir_Store_I32 (F + 8,  Is_Std);
      Ada_Pir_Store_I32 (F + 12, -1);
      Ada_Pir_Store_I64 (F + 16, Name_Ptr);
      Ada_Pir_Store_I64 (F + 24, Elem_Sz);
      Ada_Pir_Store_I64 (F + 32, 1); -- col
      Ada_Pir_Store_I64 (F + 40, 1); -- line
      Ada_Pir_Store_I64 (F + 48, 1); -- page
      Ada_Pir_Store_I32 (F + 56, Name_Len);
      Ada_Pir_Store_I32 (F + 60, 0);
   end Init_File_Rec;

   procedure Ensure_Std_Files is
   begin
      if Std_Out_Rec /= 0 then
         return;
      end if;
      Std_In_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_In_Rec, PIR_FD_STDIN, 0, 1, 0, 0, 0);

      Std_Out_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_Out_Rec, PIR_FD_STDOUT, 1, 1, 0, 0, 0);

      Std_Err_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_Err_Rec, PIR_FD_STDERR, 1, 1, 0, 0, 0);

      Cur_In_Rec  := Std_In_Rec;
      Cur_Out_Rec := Std_Out_Rec;
      Cur_Err_Rec := Std_Err_Rec;
   end Ensure_Std_Files;

   procedure Update_Pos_Char (F : Long_Integer; C : Integer) is
   begin
      if C = 10 then
         Ada_Pir_Store_I64 (F + 32, 1);
         Ada_Pir_Store_I64 (F + 40, Ada_Pir_Load_I64 (F + 40) + 1);
      elsif C = 12 then
         Ada_Pir_Store_I64 (F + 32, 1);
         Ada_Pir_Store_I64 (F + 40, 1);
         Ada_Pir_Store_I64 (F + 48, Ada_Pir_Load_I64 (F + 48) + 1);
      elsif C /= 13 then
         Ada_Pir_Store_I64 (F + 32, Ada_Pir_Load_I64 (F + 32) + 1);
      end if;
   end Update_Pos_Char;

   function Resolve_Out (File : Long_Integer) return Long_Integer is
   begin
      Ensure_Std_Files;
      if File = 0 then
         return Cur_Out_Rec;
      end if;
      return File;
   end Resolve_Out;

   function Resolve_In (File : Long_Integer) return Long_Integer is
   begin
      Ensure_Std_Files;
      if File = 0 then
         return Cur_In_Rec;
      end if;
      return File;
   end Resolve_In;

   procedure Write_All (Fd : Integer; Buf : Long_Integer; Len : Long_Integer) is
      Off : Long_Integer := 0;
      W   : Long_Integer;
   begin
      while Off < Len loop
         W := Pir_Os_Fd_Write (Fd, Buf + Off, Len - Off);
         if W <= 0 then
            exit;
         end if;
         Off := Off + W;
      end loop;
   end Write_All;

   function Read_Byte (F : Long_Integer) return Integer is
      Pushed : constant Integer := Ada_Pir_Load_I32 (F + 12);
      Fd     : Integer;
      B      : Long_Integer;
      N      : Long_Integer;
      Res    : Integer;
   begin
      if Pushed >= 0 then
         Ada_Pir_Store_I32 (F + 12, -1);
         return Pushed;
      end if;
      Fd := Ada_Pir_Load_I32 (F);
      B := Alloc_Addr (8);
      N := Pir_Os_Fd_Read (Fd, B, 1);
      if N <= 0 then
         Free_Addr (B);
         return -1;
      end if;
      Res := Ada_Pir_Load_U8 (B);
      Free_Addr (B);
      return Res;
   end Read_Byte;

   function Peek_Byte (F : Long_Integer) return Integer is
      C : Integer := Ada_Pir_Load_I32 (F + 12);
   begin
      if C >= 0 then
         return C;
      end if;
      C := Read_Byte (F);
      if C >= 0 then
         Ada_Pir_Store_I32 (F + 12, C);
      end if;
      return C;
   end Peek_Byte;

   procedure Put_Char (File : Long_Integer; C : Integer) is
      F : constant Long_Integer := Resolve_Out (File);
      B : constant Long_Integer := Alloc_Addr (8);
   begin
      Ada_Pir_Store_U8 (B, C);
      Write_All (Ada_Pir_Load_I32 (F), B, 1);
      Update_Pos_Char (F, C);
      Free_Addr (B);
   end Put_Char;

   procedure Put_Str (File : Long_Integer; Buf : Long_Integer; Len : Long_Integer) is
      F : constant Long_Integer := Resolve_Out (File);
      I : Long_Integer := 0;
   begin
      if Len > 0 and then Buf /= 0 then
         Write_All (Ada_Pir_Load_I32 (F), Buf, Len);
         while I < Len loop
            Update_Pos_Char (F, Ada_Pir_Load_U8 (Buf + I));
            I := I + 1;
         end loop;
      end if;
   end Put_Str;

   procedure Put_Line (File : Long_Integer; Buf : Long_Integer; Len : Long_Integer) is
   begin
      Put_Str (File, Buf, Len);
      Put_Char (File, 10);
   end Put_Line;

   procedure New_Line (File : Long_Integer; Spacing : Integer) is
   begin
      for I in 1 .. Spacing loop
         Put_Char (File, 10);
      end loop;
   end New_Line;

   procedure Flush (File : Long_Integer) is
      F : constant Long_Integer := Resolve_Out (File);
      R : Integer;
      pragma Unreferenced (R);
   begin
      R := Pir_Os_Fd_Flush (Ada_Pir_Load_I32 (F));
   end Flush;

   function Get_Char (File : Long_Integer) return Integer is
      F : constant Long_Integer := Resolve_In (File);
      C : Integer;
   begin
      loop
         C := Read_Byte (F);
         if C < 0 then
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
         Update_Pos_Char (F, C);
         exit when C /= 10 and then C /= 13;
      end loop;
      return C;
   end Get_Char;

   function Get_Line (File : Long_Integer; Buf : Long_Integer; Max_Len : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Resolve_In (File);
      N : Long_Integer := 0;
      C : Integer;
   begin
      while N < Max_Len loop
         C := Read_Byte (F);
         if C < 0 then
            if N = 0 then
               Ada_Pir_Raise_Id (EXC_END_ERROR);
            end if;
            exit;
         end if;
         Update_Pos_Char (F, C);
         if C = 10 then
            exit;
         end if;
         if C /= 13 then
            Ada_Pir_Store_U8 (Buf + N, C);
            N := N + 1;
         end if;
      end loop;
      return N;
   end Get_Line;

   procedure Skip_Line (File : Long_Integer; Spacing : Integer) is
      F : constant Long_Integer := Resolve_In (File);
      C : Integer;
   begin
      for S in 1 .. Spacing loop
         loop
            C := Read_Byte (F);
            if C >= 0 then
               Update_Pos_Char (F, C);
            end if;
            exit when C < 0 or else C = 10;
         end loop;
      end loop;
   end Skip_Line;

   function End_Of_Line (File : Long_Integer) return Integer is
      F : constant Long_Integer := Resolve_In (File);
      C : constant Integer := Peek_Byte (F);
   begin
      if C < 0 or else C = 10 or else C = 13 then
         return 1;
      end if;
      return 0;
   end End_Of_Line;

   function End_Of_File (File : Long_Integer) return Integer is
      F : constant Long_Integer := Resolve_In (File);
      C : constant Integer := Peek_Byte (F);
   begin
      if C < 0 then
         return 1;
      end if;
      return 0;
   end End_Of_File;

   function Base_Digit_Char (D : Integer) return Integer is
   begin
      if D < 10 then
         return D + 48;
      end if;
      return (D - 10) + 65;
   end Base_Digit_Char;

   function Format_Int_Buf
     (Val         : Long_Integer;
      Is_Unsigned : Boolean;
      Base        : Integer;
      Buf         : Long_Integer) return Integer
   is
      B       : Integer := Base;
      Tmp_Buf : Long_Integer;
      Len     : Integer;
      Off     : Integer := 0;
      Pos     : Integer := 0;
      Digs    : array (1 .. 72) of Integer;
      DLen    : Integer := 0;
      Neg     : Boolean := False;
      V       : Long_Integer := Val;
      V_Lo    : Long_Integer;
      B64     : Long_Integer;
      Two63_Q : Long_Integer;
      Two63_R : Long_Integer;
      Q       : Long_Integer;
      R       : Long_Integer;
      Min_V   : constant Long_Integer := (-Long_Integer (MAX_I64_IO)) - 1;
   begin
      if B = 0 then
         B := 10;
      end if;
      if B < 2 or else B > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      if B = 10 then
         Tmp_Buf := Alloc_Addr (40);
         if Is_Unsigned then
            Len := Img_U64_Addr (Val, Tmp_Buf);
            if Len > 0 and then Ada_Pir_Load_U8 (Tmp_Buf) = 32 then
               Off := 1;
               Len := Len - 1;
            end if;
         else
            Len := Img_I64_Addr (Val, Tmp_Buf);
            if Val >= 0 and then Len > 0 and then Ada_Pir_Load_U8 (Tmp_Buf) = 32 then
               Off := 1;
               Len := Len - 1;
            end if;
         end if;
         if Len > 0 then
            Ada_Pir_Memcpy (Buf, Tmp_Buf + Long_Integer (Off), Long_Integer (Len));
         end if;
         Free_Addr (Tmp_Buf);
         return Len;
      end if;

      -- Based format: [-]<base>#<UPPER_DIGITS>#
      B64 := Long_Integer (B);
      if not Is_Unsigned and then V < 0 then
         Neg := True;
         if V = Min_V then
            -- Magnitude is 2**63 (formatted via unsigned high-bit path)
            V := Min_V;
         else
            V := -V;
         end if;
      end if;
      if Neg then
         Ada_Pir_Store_U8 (Buf, 45); -- '-'
         Pos := 1;
      end if;
      if B >= 10 then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), (B / 10) + 48);
         Pos := Pos + 1;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), (B mod 10) + 48);
      Pos := Pos + 1;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 35); -- '#'
      Pos := Pos + 1;

      if V = 0 then
         DLen := 1;
         Digs (1) := 48;
      elsif V < 0 then
         -- Unsigned bit-pattern >= 2**63 (or signed MIN_I64 magnitude = 2**63)
         V_Lo := (V + Long_Integer (MAX_I64_IO)) + 1;
         Two63_Q := Long_Integer (MAX_I64_IO) / B64;
         Two63_R := (Long_Integer (MAX_I64_IO) mod B64) + 1;
         Q := (V_Lo / B64) + Two63_Q;
         R := (V_Lo mod B64) + Two63_R;
         while R >= B64 loop
            Q := Q + 1;
            R := R - B64;
         end loop;
         DLen := 1;
         Digs (1) := Base_Digit_Char (Integer (R));
         V := Q;
         while V > 0 loop
            DLen := DLen + 1;
            Digs (DLen) := Base_Digit_Char (Integer (V mod B64));
            V := V / B64;
         end loop;
      else
         while V > 0 loop
            DLen := DLen + 1;
            Digs (DLen) := Base_Digit_Char (Integer (V mod B64));
            V := V / B64;
         end loop;
      end if;

      while DLen > 0 loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), Digs (DLen));
         Pos := Pos + 1;
         DLen := DLen - 1;
      end loop;
      Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 35); -- '#'
      Pos := Pos + 1;
      return Pos;
   end Format_Int_Buf;

   procedure Put_Int (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer) is
      Buf : constant Long_Integer := Alloc_Addr (128);
      Len : Integer;
   begin
      Len := Format_Int_Buf (Val, False, Base, Buf);
      if Width > Len then
         for K in 1 .. Width - Len loop
            Put_Char (File, 32);
         end loop;
      end if;
      Put_Str (File, Buf, Long_Integer (Len));
      Free_Addr (Buf);
   end Put_Int;

   procedure Put_Uint (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer) is
      Buf : constant Long_Integer := Alloc_Addr (128);
      Len : Integer;
   begin
      Len := Format_Int_Buf (Val, True, Base, Buf);
      if Width > Len then
         for K in 1 .. Width - Len loop
            Put_Char (File, 32);
         end loop;
      end if;
      Put_Str (File, Buf, Long_Integer (Len));
      Free_Addr (Buf);
   end Put_Uint;

   function Format_Float_Buf
     (Val  : Long_Float;
      Fore : Integer;
      Aft  : Integer;
      Exp  : Integer;
      Buf  : Long_Integer) return Integer
   is
      A          : Integer := Aft;
      F          : Integer := Fore;
      Tmp        : constant Long_Integer := Alloc_Addr (128);
      TLen       : Integer;
      Off        : Integer := 0;
      Before_Dot : Integer := 0;
      Pad        : Integer := 0;
      Pos        : Integer := 0;
      E_Idx      : Integer := -1;
      Exp_Val    : Integer := 0;
      Min_EDigs  : Integer;
      EDigs      : array (1 .. 8) of Integer;
      EDLen      : Integer := 0;
      I          : Integer;
   begin
      if A < 1 then
         A := 1;
      elsif A > 17 then
         A := 17;
      end if;
      if F < 0 then
         F := 0;
      end if;

      if Exp <= 0 then
         -- Fixed-point notation: [-]<int>.<A digits>
         TLen := Img_Fixed_Addr (Val, A, Tmp);
         if TLen > 0 and then Ada_Pir_Load_U8 (Tmp) = 32 then
            Off := 1;
            TLen := TLen - 1;
         end if;
         Before_Dot := 0;
         while Before_Dot < TLen and then Ada_Pir_Load_U8 (Tmp + Long_Integer (Off + Before_Dot)) /= 46 loop
            Before_Dot := Before_Dot + 1;
         end loop;
         Pad := F - Before_Dot;
         if Pad < 0 then
            Pad := 0;
         end if;
         for K in 1 .. Pad loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 32);
            Pos := Pos + 1;
         end loop;
         if TLen > 0 then
            Ada_Pir_Memcpy (Buf + Long_Integer (Pos), Tmp + Long_Integer (Off), Long_Integer (TLen));
            Pos := Pos + TLen;
         end if;
         Free_Addr (Tmp);
         return Pos;
      end if;

      -- Scientific notation: [-]<d>.<A digits>E[+-]<exp_digits>
      TLen := Img_F64_Prec_Addr (Val, A + 1, Tmp);
      if TLen > 0 and then Ada_Pir_Load_U8 (Tmp) = 32 then
         Off := 1;
         TLen := TLen - 1;
      end if;
      if TLen > 0 and then Ada_Pir_Load_U8 (Tmp + Long_Integer (Off)) = 45 then
         Before_Dot := 2;
      else
         Before_Dot := 1;
      end if;
      Pad := F - Before_Dot;
      if Pad < 0 then
         Pad := 0;
      end if;
      for K in 1 .. Pad loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 32);
         Pos := Pos + 1;
      end loop;
      -- Find 'E'
      I := 0;
      while I < TLen loop
         if Ada_Pir_Load_U8 (Tmp + Long_Integer (Off + I)) = 69 then
            E_Idx := I;
            exit;
         end if;
         I := I + 1;
      end loop;
      if E_Idx < 0 or else E_Idx + 2 > TLen then
         Ada_Pir_Memcpy (Buf + Long_Integer (Pos), Tmp + Long_Integer (Off), Long_Integer (TLen));
         Pos := Pos + TLen;
         Free_Addr (Tmp);
         return Pos;
      end if;
      -- Copy mantissa + 'E' + sign ('+' or '-')
      Ada_Pir_Memcpy (Buf + Long_Integer (Pos), Tmp + Long_Integer (Off), Long_Integer (E_Idx + 2));
      Pos := Pos + E_Idx + 2;
      -- Parse exponent integer value
      I := E_Idx + 2;
      while I < TLen loop
         Exp_Val := Exp_Val * 10 + (Ada_Pir_Load_U8 (Tmp + Long_Integer (Off + I)) - 48);
         I := I + 1;
      end loop;
      Min_EDigs := Exp - 1;
      if Min_EDigs < 1 then
         Min_EDigs := 1;
      end if;
      if Exp_Val = 0 then
         EDLen := 1;
         EDigs (1) := 48;
      else
         while Exp_Val > 0 loop
            EDLen := EDLen + 1;
            EDigs (EDLen) := (Exp_Val mod 10) + 48;
            Exp_Val := Exp_Val / 10;
         end loop;
      end if;
      while EDLen < Min_EDigs loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), 48);
         Pos := Pos + 1;
         Min_EDigs := Min_EDigs - 1;
      end loop;
      while EDLen > 0 loop
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), EDigs (EDLen));
         Pos := Pos + 1;
         EDLen := EDLen - 1;
      end loop;
      Free_Addr (Tmp);
      return Pos;
   end Format_Float_Buf;

   procedure Put_Float (File : Long_Integer; Val : Long_Float; Fore : Integer; Aft : Integer; Exp : Integer) is
      Buf : constant Long_Integer := Alloc_Addr (256);
      Len : Integer;
   begin
      Len := Format_Float_Buf (Val, Fore, Aft, Exp, Buf);
      Put_Str (File, Buf, Long_Integer (Len));
      Free_Addr (Buf);
   end Put_Float;

   procedure Put_Int_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer) is
      Tmp  : constant Long_Integer := Alloc_Addr (128);
      FLen : Integer;
      Pad  : Integer;
   begin
      FLen := Format_Int_Buf (Val, False, Base, Tmp);
      if FLen > Len then
         Free_Addr (Tmp);
         Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
      end if;
      Pad := Len - FLen;
      if Pad > 0 then
         Ada_Pir_Memset (Buf, 32, Long_Integer (Pad));
      end if;
      if FLen > 0 then
         Ada_Pir_Memcpy (Buf + Long_Integer (Pad), Tmp, Long_Integer (FLen));
      end if;
      Free_Addr (Tmp);
   end Put_Int_Str;

   procedure Put_Uint_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer) is
      Tmp  : constant Long_Integer := Alloc_Addr (128);
      FLen : Integer;
      Pad  : Integer;
   begin
      FLen := Format_Int_Buf (Val, True, Base, Tmp);
      if FLen > Len then
         Free_Addr (Tmp);
         Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
      end if;
      Pad := Len - FLen;
      if Pad > 0 then
         Ada_Pir_Memset (Buf, 32, Long_Integer (Pad));
      end if;
      if FLen > 0 then
         Ada_Pir_Memcpy (Buf + Long_Integer (Pad), Tmp, Long_Integer (FLen));
      end if;
      Free_Addr (Tmp);
   end Put_Uint_Str;

   procedure Put_Float_Str (Buf : Long_Integer; Len : Integer; Val : Long_Float; Aft : Integer; Exp : Integer) is
      Tmp  : constant Long_Integer := Alloc_Addr (256);
      FLen : Integer;
      Pad  : Integer;
   begin
      FLen := Format_Float_Buf (Val, 1, Aft, Exp, Tmp);
      if FLen > Len then
         Free_Addr (Tmp);
         Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
      end if;
      Pad := Len - FLen;
      if Pad > 0 then
         Ada_Pir_Memset (Buf, 32, Long_Integer (Pad));
      end if;
      if FLen > 0 then
         Ada_Pir_Memcpy (Buf + Long_Integer (Pad), Tmp, Long_Integer (FLen));
      end if;
      Free_Addr (Tmp);
   end Put_Float_Str;

   function Is_Dec_Digit (C : Integer) return Boolean is
   begin
      return C >= 48 and then C <= 57;
   end Is_Dec_Digit;

   function Ext_Digit_Val (C : Integer) return Integer is
   begin
      if C >= 48 and then C <= 57 then
         return C - 48;
      elsif C >= 65 and then C <= 70 then
         return C - 55;
      elsif C >= 97 and then C <= 102 then
         return C - 87;
      else
         return -1;
      end if;
   end Ext_Digit_Val;

   procedure Raise_Data_Err (Buf : Long_Integer; Free_On_Err : Boolean) is
   begin
      if Free_On_Err and then Buf /= 0 then
         Free_Addr (Buf);
      end if;
      Ada_Pir_Raise_Id (EXC_DATA_ERROR);
   end Raise_Data_Err;

   function Parse_Int_IO
     (Buf         : Long_Integer;
      Len         : Integer;
      Require_All : Boolean;
      Last_Out    : Long_Integer;
      Free_On_Err : Boolean) return Long_Integer
   is
      I        : Integer := 0;
      Ch       : Integer;
      Neg      : Boolean := False;
      Limit    : Long_Integer;
      Acc      : Long_Integer := 0;
      Base_Val : Long_Integer := 0;
      Dec_Ovf  : Boolean := False;
      Delim    : Integer;
      Dig      : Integer;
      Got      : Boolean := False;
      Prev_U   : Boolean := False;
      Save_I   : Integer;
      Exp_Val  : Integer := 0;
      K        : Integer;
      Res      : Long_Integer;
   begin
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         exit when Ch /= 32 and then Ch /= 9;
         I := I + 1;
      end loop;
      if I >= Len then
         Raise_Data_Err (Buf, Free_On_Err);
      end if;
      Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
      if Ch = 45 then
         Neg := True;
         I := I + 1;
      elsif Ch = 43 then
         I := I + 1;
      end if;
      if Neg then
         Limit := (-Long_Integer (MAX_I64_IO)) - 1;
      else
         Limit := -Long_Integer (MAX_I64_IO);
      end if;

      -- Initial decimal numeral (either full decimal literal or base of based literal)
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         if Is_Dec_Digit (Ch) then
            Dig := Ch - 48;
            if not Dec_Ovf then
               if Acc < (Limit + Long_Integer (Dig)) / 10 then
                  Dec_Ovf := True;
               else
                  Acc := Acc * 10 - Long_Integer (Dig);
               end if;
            end if;
            if Base_Val < 100 then
               Base_Val := Base_Val * 10 + Long_Integer (Dig);
            end if;
            Got := True;
            I := I + 1;
         elsif Ch = 95 and then Got and then I + 1 < Len
           and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1)))
         then
            I := I + 1;
         else
            exit;
         end if;
      end loop;
      if not Got then
         Raise_Data_Err (Buf, Free_On_Err);
      end if;

      -- Optional based literal: <base>#<digits># or <base>:<digits>:
      if I < Len
        and then (Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 35
                  or else Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 58)
      then
         if Base_Val < 2 or else Base_Val > 16 then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
         Delim := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         I := I + 1;
         Acc := 0;
         Got := False;
         Prev_U := False;
         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
            if Ch = Delim then
               exit;
            end if;
            Dig := Ext_Digit_Val (Ch);
            if Dig >= 0 and then Long_Integer (Dig) < Base_Val then
               if Acc < (Limit + Long_Integer (Dig)) / Base_Val then
                  Raise_Data_Err (Buf, Free_On_Err);
               end if;
               Acc := Acc * Base_Val - Long_Integer (Dig);
               Got := True;
               Prev_U := False;
               I := I + 1;
            elsif Ch = 95 then
               if not Got or else Prev_U then
                  Raise_Data_Err (Buf, Free_On_Err);
               end if;
               Prev_U := True;
               I := I + 1;
            else
               Raise_Data_Err (Buf, Free_On_Err);
            end if;
         end loop;
         if not Got or else Prev_U or else I >= Len
           or else Ada_Pir_Load_U8 (Buf + Long_Integer (I)) /= Delim
         then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
         I := I + 1;
      else
         Base_Val := 10;
         if Dec_Ovf then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
      end if;

      -- Optional exponent E[+]digits (RM 2.4.1 / A.10.8)
      if I < Len then
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         if Ch = 69 or else Ch = 101 then
            Save_I := I;
            I := I + 1;
            if I < Len and then Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 43 then
               I := I + 1;
            end if;
            Got := False;
            Exp_Val := 0;
            while I < Len loop
               Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
               if Is_Dec_Digit (Ch) then
                  Got := True;
                  if Exp_Val < 1000 then
                     Exp_Val := Exp_Val * 10 + (Ch - 48);
                  end if;
                  I := I + 1;
               elsif Ch = 95 and then Got and then I + 1 < Len
                 and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1)))
               then
                  I := I + 1;
               else
                  exit;
               end if;
            end loop;
            if not Got then
               I := Save_I;
            elsif Acc /= 0 then
               if Exp_Val > 64 then
                  Raise_Data_Err (Buf, Free_On_Err);
               end if;
               K := 0;
               while K < Exp_Val loop
                  if Acc < Limit / Base_Val then
                     Raise_Data_Err (Buf, Free_On_Err);
                  end if;
                  Acc := Acc * Base_Val;
                  K := K + 1;
               end loop;
            end if;
         end if;
      end if;

      if Require_All then
         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
            exit when Ch /= 32 and then Ch /= 9;
            I := I + 1;
         end loop;
         if I < Len then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
      end if;

      if Neg then
         Res := Acc;
      else
         Res := -Acc;
      end if;
      if Last_Out /= 0 then
         Ada_Pir_Store_I32 (Last_Out, I);
      end if;
      return Res;
   end Parse_Int_IO;

   function Get_Int_Str (Buf : Long_Integer; Len : Integer; Last_Out : Long_Integer) return Long_Integer is
   begin
      return Parse_Int_IO (Buf, Len, Require_All => False, Last_Out => Last_Out, Free_On_Err => False);
   end Get_Int_Str;

   function Pow_F64_IO (Base : Long_Float; Exp : Integer) return Long_Float is
      Res : Long_Float := 1.0;
      B   : Long_Float := Base;
      E   : Integer    := Exp;
      Neg : Boolean    := False;
   begin
      if E < 0 then
         Neg := True;
         E   := -E;
      end if;
      while E > 0 loop
         if E mod 2 /= 0 then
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
   end Pow_F64_IO;

   function Parse_Float_IO
     (Buf         : Long_Integer;
      Len         : Integer;
      Require_All : Boolean;
      Last_Out    : Long_Integer) return Long_Float
   is
      I         : Integer := 0;
      Start     : Integer;
      Ch        : Integer;
      Neg       : Boolean := False;
      Got       : Boolean := False;
      Got_Fr    : Boolean := False;
      Base_Val  : Integer := 0;
      Delim     : Integer;
      Dig       : Integer;
      Got_Int_B : Boolean;
      Got_Fr_B  : Boolean;
      Prev_U    : Boolean;
      Base_F    : Long_Float;
      Scale     : Long_Float;
      Exp_Val   : Integer := 0;
      Exp_Neg   : Boolean := False;
      Save_I    : Integer;
      Res       : Long_Float;
   begin
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         exit when Ch /= 32 and then Ch /= 9;
         I := I + 1;
      end loop;
      if I >= Len then
         Ada_Pir_Raise_Id (EXC_DATA_ERROR);
      end if;
      Start := I;
      Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
      if Ch = 45 then
         Neg := True;
         I := I + 1;
      elsif Ch = 43 then
         I := I + 1;
      end if;
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         if Is_Dec_Digit (Ch) then
            Got := True;
            if Base_Val < 100 then
               Base_Val := Base_Val * 10 + (Ch - 48);
            end if;
            I := I + 1;
         elsif Ch = 95 and then Got and then I + 1 < Len
           and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1)))
         then
            I := I + 1;
         else
            exit;
         end if;
      end loop;

      -- RM A.10.9(13), 2.4.2, J.2(4): Based real literal <base>#<int>[.<frac>]#[e[+-]<exp>]
      -- (or with alternate ':' delimiter).
      if Got and then I < Len
        and then (Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 35
                  or else Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 58)
      then
         if Base_Val < 2 or else Base_Val > 16 then
            Ada_Pir_Raise_Id (EXC_DATA_ERROR);
         end if;
         Delim := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         I := I + 1;
         Base_F    := Long_Float (Base_Val);
         Res       := 0.0;
         Scale     := 1.0 / Base_F;
         Got_Int_B := False;
         Got_Fr_B  := False;
         Prev_U    := False;

         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
            if Ch = Delim or else Ch = 46 then
               exit;
            end if;
            Dig := Ext_Digit_Val (Ch);
            if Dig >= 0 and then Dig < Base_Val then
               Got_Int_B := True;
               Prev_U    := False;
               Res       := Res * Base_F + Long_Float (Dig);
               I         := I + 1;
            elsif Ch = 95 then
               if not Got_Int_B or else Prev_U then
                  Ada_Pir_Raise_Id (EXC_DATA_ERROR);
               end if;
               Prev_U := True;
               I      := I + 1;
            else
               Ada_Pir_Raise_Id (EXC_DATA_ERROR);
            end if;
         end loop;
         if not Got_Int_B or else Prev_U or else I >= Len then
            Ada_Pir_Raise_Id (EXC_DATA_ERROR);
         end if;

         if Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 46 then
            I      := I + 1;
            Prev_U := False;
            while I < Len loop
               Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
               if Ch = Delim then
                  exit;
               end if;
               Dig := Ext_Digit_Val (Ch);
               if Dig >= 0 and then Dig < Base_Val then
                  Got_Fr_B := True;
                  Prev_U   := False;
                  Res      := Res + Long_Float (Dig) * Scale;
                  Scale    := Scale / Base_F;
                  I        := I + 1;
               elsif Ch = 95 then
                  if not Got_Fr_B or else Prev_U then
                     Ada_Pir_Raise_Id (EXC_DATA_ERROR);
                  end if;
                  Prev_U := True;
                  I      := I + 1;
               else
                  Ada_Pir_Raise_Id (EXC_DATA_ERROR);
               end if;
            end loop;
            if not Got_Fr_B or else Prev_U or else I >= Len then
               Ada_Pir_Raise_Id (EXC_DATA_ERROR);
            end if;
         end if;

         if I >= Len or else Ada_Pir_Load_U8 (Buf + Long_Integer (I)) /= Delim then
            Ada_Pir_Raise_Id (EXC_DATA_ERROR);
         end if;
         I := I + 1;

         if I < Len then
            Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
            if Ch = 69 or else Ch = 101 then
               Save_I := I;
               I := I + 1;
               if I < Len then
                  Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
                  if Ch = 45 then
                     Exp_Neg := True;
                     I := I + 1;
                  elsif Ch = 43 then
                     I := I + 1;
                  end if;
               end if;
               Got := False;
               while I < Len loop
                  Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
                  if Is_Dec_Digit (Ch) then
                     Got := True;
                     if Exp_Val < 10000 then
                        Exp_Val := Exp_Val * 10 + (Ch - 48);
                     end if;
                     I := I + 1;
                  elsif Ch = 95 and then Got and then I + 1 < Len
                    and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1)))
                  then
                     I := I + 1;
                  else
                     exit;
                  end if;
               end loop;
               if not Got then
                  I       := Save_I;
                  Exp_Val := 0;
                  Exp_Neg := False;
               end if;
            end if;
         end if;

         if Require_All and then I < Len then
            Ada_Pir_Raise_Id (EXC_DATA_ERROR);
         end if;
         if Exp_Neg then
            Exp_Val := -Exp_Val;
         end if;
         if Exp_Val /= 0 then
            Res := Res * Pow_F64_IO (Base_F, Exp_Val);
         end if;
         if Neg then
            Res := -Res;
         end if;
         if Last_Out /= 0 then
            Ada_Pir_Store_I32 (Last_Out, I);
         end if;
         return Res;
      end if;

      -- Decimal real literal
      if I < Len and then Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 46 then
         I := I + 1;
         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
            if Is_Dec_Digit (Ch) then
               Got := True;
               Got_Fr := True;
               I := I + 1;
            elsif Ch = 95 and then Got_Fr and then I + 1 < Len and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1))) then
               I := I + 1;
            else
               exit;
            end if;
         end loop;
      end if;
      if not Got then
         Ada_Pir_Raise_Id (EXC_DATA_ERROR);
      end if;
      if I < Len then
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         if Ch = 69 or else Ch = 101 then
            Save_I := I;
            I := I + 1;
            if I < Len then
               Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
               if Ch = 43 or else Ch = 45 then
                  I := I + 1;
               end if;
            end if;
            Got := False;
            while I < Len loop
               Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
               if Is_Dec_Digit (Ch) then
                  Got := True;
                  I := I + 1;
               elsif Ch = 95 and then Got and then I + 1 < Len and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1))) then
                  I := I + 1;
               else
                  exit;
               end if;
            end loop;
            if not Got then
               I := Save_I;
            end if;
         end if;
      end if;
      if Require_All and then I < Len then
         Ada_Pir_Raise_Id (EXC_DATA_ERROR);
      end if;
      Res := Val_F64_Addr (Buf + Long_Integer (Start), I - Start);
      if Last_Out /= 0 then
         Ada_Pir_Store_I32 (Last_Out, I);
      end if;
      return Res;
   end Parse_Float_IO;

   function Get_Float_Str (Buf : Long_Integer; Len : Integer; Last_Out : Long_Integer) return Long_Float is
   begin
      return Parse_Float_IO (Buf, Len, Require_All => False, Last_Out => Last_Out);
   end Get_Float_Str;

   procedure Set_Col (File : Long_Integer; To : Long_Integer) is
      F   : constant Long_Integer := Resolve_Out (File);
      Cur : Long_Integer;
   begin
      if To < 1 then
         Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
      end if;
      Cur := Ada_Pir_Load_I64 (F + 32);
      if To < Cur then
         New_Line (F, 1);
         Cur := Ada_Pir_Load_I64 (F + 32);
      end if;
      while Cur < To loop
         Put_Char (F, 32);
         Cur := Ada_Pir_Load_I64 (F + 32);
      end loop;
   end Set_Col;

   procedure Set_Line (File : Long_Integer; To : Long_Integer) is
      F   : constant Long_Integer := Resolve_Out (File);
      Cur : Long_Integer;
   begin
      if To < 1 then
         Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
      end if;
      Cur := Ada_Pir_Load_I64 (F + 40);
      while Cur < To loop
         New_Line (F, 1);
         Cur := Ada_Pir_Load_I64 (F + 40);
      end loop;
   end Set_Line;

   function Col (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Resolve_Out (File);
   begin
      return Ada_Pir_Load_I64 (F + 32);
   end Col;

   function Line (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Resolve_Out (File);
   begin
      return Ada_Pir_Load_I64 (F + 40);
   end Line;

   function Page (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Resolve_Out (File);
   begin
      return Ada_Pir_Load_I64 (F + 48);
   end Page;

   function Get_Int (File : Long_Integer; Width : Integer) return Long_Integer is
      F            : constant Long_Integer := Resolve_In (File);
      Cap          : Integer := 256;
      Buf          : Long_Integer;
      N            : Integer := 0;
      C            : Integer;
      Delim        : Integer;
      Got          : Boolean := False;
      Got_B        : Boolean := False;
      Got_E        : Boolean := False;
      Prev_U       : Boolean := False;
      Saw_Based    : Boolean := False;
      Closed_Based : Boolean := False;
      Res          : Long_Integer;
   begin
      if Width > Cap then
         Cap := Width;
      end if;
      Buf := Alloc_Addr (Long_Integer (Cap));

      if Width > 0 then
         -- RM A.10.8(9): fixed-width field up to Width chars or line terminator
         C := Peek_Byte (F);
         if C < 0 then
            Free_Addr (Buf);
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
         while N < Width loop
            C := Peek_Byte (F);
            exit when C < 0 or else C = 10 or else C = 12 or else C = 13;
            C := Read_Byte (F);
            Update_Pos_Char (F, C);
            Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
            N := N + 1;
         end loop;
      else
         -- RM A.10.8(8): skip leading blanks, tabs, line and page terminators
         loop
            C := Peek_Byte (F);
            exit when C < 0
              or else (C /= 32 and then C /= 9 and then C /= 10 and then C /= 12 and then C /= 13);
            C := Read_Byte (F);
            Update_Pos_Char (F, C);
         end loop;
         if C < 0 then
            Free_Addr (Buf);
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;

         -- Optional sign '+' or '-'
         if C = 43 or else C = 45 then
            C := Read_Byte (F);
            Update_Pos_Char (F, C);
            Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
            N := N + 1;
         end if;

         -- Decimal digits and single embedded underscores
         loop
            C := Peek_Byte (F);
            if Is_Dec_Digit (C) then
               C := Read_Byte (F);
               Update_Pos_Char (F, C);
               if N < Cap - 1 then
                  Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                  N := N + 1;
               end if;
               Got := True;
               Prev_U := False;
            elsif C = 95 and then Got and then not Prev_U then
               C := Read_Byte (F);
               Update_Pos_Char (F, C);
               if N < Cap - 1 then
                  Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                  N := N + 1;
               end if;
               Prev_U := True;
            else
               exit;
            end if;
         end loop;

         -- Optional based literal #<ext_digits># or :<ext_digits>: (consumes full based syntax
         -- including closing delimiter even when base is outside 2..16, per RM A.10.8(8))
         if Got and then not Prev_U then
            C := Peek_Byte (F);
            if C = 35 or else C = 58 then
               Saw_Based := True;
               Delim := C;
               C := Read_Byte (F);
               Update_Pos_Char (F, C);
               if N < Cap - 1 then
                  Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                  N := N + 1;
               end if;
               Prev_U := False;
               loop
                  C := Peek_Byte (F);
                  if C = Delim and then Got_B and then not Prev_U then
                     C := Read_Byte (F);
                     Update_Pos_Char (F, C);
                     if N < Cap - 1 then
                        Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                        N := N + 1;
                     end if;
                     Closed_Based := True;
                     exit;
                  elsif Ext_Digit_Val (C) >= 0 then
                     C := Read_Byte (F);
                     Update_Pos_Char (F, C);
                     if N < Cap - 1 then
                        Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                        N := N + 1;
                     end if;
                     Got_B := True;
                     Prev_U := False;
                  elsif C = 95 and then Got_B and then not Prev_U then
                     C := Read_Byte (F);
                     Update_Pos_Char (F, C);
                     if N < Cap - 1 then
                        Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                        N := N + 1;
                     end if;
                     Prev_U := True;
                  else
                     exit;
                  end if;
               end loop;
            end if;
         end if;

         -- Optional exponent E[+]digits
         if Got and then not Prev_U and then (not Saw_Based or else Closed_Based) then
            C := Peek_Byte (F);
            if C = 69 or else C = 101 then
               C := Read_Byte (F);
               Update_Pos_Char (F, C);
               if N < Cap - 1 then
                  Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                  N := N + 1;
               end if;
               C := Peek_Byte (F);
               if C = 43 then
                  C := Read_Byte (F);
                  Update_Pos_Char (F, C);
                  if N < Cap - 1 then
                     Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                     N := N + 1;
                  end if;
               end if;
               Prev_U := False;
               loop
                  C := Peek_Byte (F);
                  if Is_Dec_Digit (C) then
                     C := Read_Byte (F);
                     Update_Pos_Char (F, C);
                     if N < Cap - 1 then
                        Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                        N := N + 1;
                     end if;
                     Got_E := True;
                     Prev_U := False;
                  elsif C = 95 and then Got_E and then not Prev_U then
                     C := Read_Byte (F);
                     Update_Pos_Char (F, C);
                     if N < Cap - 1 then
                        Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
                        N := N + 1;
                     end if;
                     Prev_U := True;
                  else
                     exit;
                  end if;
               end loop;
            end if;
         end if;
      end if;

      Res := Parse_Int_IO (Buf, N, Require_All => True, Last_Out => 0, Free_On_Err => True);
      Free_Addr (Buf);
      return Res;
   end Get_Int;

   function Get_Float (File : Long_Integer; Width : Integer) return Long_Float is
      F   : constant Long_Integer := Resolve_In (File);
      Buf : constant Long_Integer := Alloc_Addr (64);
      N   : Integer := 0;
      C   : Integer;
      Res : Long_Float;
      pragma Unreferenced (Width);
   begin
      loop
         C := Peek_Byte (F);
         exit when C < 0 or else (C /= 32 and then C /= 9 and then C /= 10 and then C /= 13);
         C := Read_Byte (F);
      end loop;
      if C < 0 then
         Free_Addr (Buf);
         Ada_Pir_Raise_Id (EXC_END_ERROR);
      end if;
      while N < 60 loop
         C := Peek_Byte (F);
         exit when C < 0 or else C = 32 or else C = 9 or else C = 10 or else C = 13;
         C := Read_Byte (F);
         Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
         N := N + 1;
      end loop;
      Res := Parse_Float_IO (Buf, N, Require_All => True, Last_Out => 0);
      Free_Addr (Buf);
      return Res;
   end Get_Float;

   function Make_Cstr (Src : Long_Integer; Len : Integer) return Long_Integer is
      P : constant Long_Integer := Alloc_Addr (Long_Integer (Len) + 1);
   begin
      if Len > 0 then
         Ada_Pir_Memcpy (P, Src, Long_Integer (Len));
      end if;
      Ada_Pir_Store_U8 (P + Long_Integer (Len), 0);
      return P;
   end Make_Cstr;

   function File_Create (Mode : Integer; Name : Long_Integer; Name_Len : Integer) return Long_Integer is
      Flags : Integer;
      Fd    : Integer;
      CName : Long_Integer;
      NLen  : Integer := Name_Len;
      F     : Long_Integer;
   begin
      Ensure_Std_Files;
      if Name_Len <= 0 then
         CName := Alloc_Addr (256);
         Fd := Pir_Os_Temp_Open (CName, 256);
         if Fd >= 0 then
            NLen := Cstr_Len_Addr (CName);
         end if;
      else
         CName := Make_Cstr (Name, Name_Len);
         if Mode = 2 then
            Flags := PIR_O_RDWR + PIR_O_CREAT + PIR_O_APPEND;
         else
            Flags := PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC;
         end if;
         Fd := Pir_Os_Fd_Open (CName, Flags, 420); -- 0644
      end if;
      if Fd < 0 then
         Free_Addr (CName);
         Ada_Pir_Raise_Id (EXC_NAME_ERROR);
      end if;
      F := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (F, Fd, Mode, 0, CName, NLen, 0);
      return F;
   end File_Create;

   function File_Open (Mode : Integer; Name : Long_Integer; Name_Len : Integer) return Long_Integer is
      Flags : Integer;
      Fd    : Integer;
      CName : Long_Integer;
      F     : Long_Integer;
   begin
      Ensure_Std_Files;
      CName := Make_Cstr (Name, Name_Len);
      if Mode = 0 then
         Flags := PIR_O_RDONLY;
      elsif Mode = 2 then
         Flags := PIR_O_WRONLY + PIR_O_APPEND;
      else
         Flags := PIR_O_WRONLY + PIR_O_TRUNC;
      end if;
      Fd := Pir_Os_Fd_Open (CName, Flags, 420);
      if Fd < 0 then
         Free_Addr (CName);
         Ada_Pir_Raise_Id (EXC_NAME_ERROR);
      end if;
      F := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (F, Fd, Mode, 0, CName, Name_Len, 0);
      return F;
   end File_Open;

   procedure File_Close (File : Long_Integer) is
      R : Integer;
      pragma Unreferenced (R);
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      if Ada_Pir_Load_I32 (File + 8) = 0 then
         R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (File));
         Free_Addr (Ada_Pir_Load_I64 (File + 16));
         Free_Addr (File);
      end if;
   end File_Close;

   procedure File_Delete (File : Long_Integer) is
      CName : Long_Integer;
      R     : Integer;
      pragma Unreferenced (R);
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      CName := Ada_Pir_Load_I64 (File + 16);
      R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (File));
      if CName /= 0 then
         R := Pir_Os_Path_Unlink (CName);
         Free_Addr (CName);
      end if;
      Free_Addr (File);
   end File_Delete;

   procedure File_Reset (File : Long_Integer; Mode : Integer) is
      Old_Mode : Integer;
      New_Mode : Integer;
      CName    : Long_Integer;
      New_Fd   : Integer;
      Flags    : Integer;
      Pos      : Long_Integer;
      R        : Integer;
      pragma Unreferenced (Pos, R);
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      Old_Mode := Ada_Pir_Load_I32 (File + 4);
      New_Mode := Old_Mode;
      if Mode >= 0 then
         New_Mode := Mode;
      end if;
      CName := Ada_Pir_Load_I64 (File + 16);
      if Ada_Pir_Load_I32 (File + 8) = 0 and then New_Mode /= Old_Mode and then CName /= 0 then
         if New_Mode = 0 then
            Flags := PIR_O_RDONLY;
         elsif New_Mode = 2 then
            Flags := PIR_O_RDWR + PIR_O_APPEND;
         else
            Flags := PIR_O_RDWR + PIR_O_TRUNC;
         end if;
         New_Fd := Pir_Os_Fd_Open (CName, Flags, 420);
         if New_Fd >= 0 then
            R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (File));
            Ada_Pir_Store_I32 (File, New_Fd);
         else
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (File), 0, PIR_SEEK_SET);
         end if;
      else
         if New_Mode = 2 then
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (File), 0, PIR_SEEK_END);
         else
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (File), 0, PIR_SEEK_SET);
         end if;
      end if;
      if Mode >= 0 then
         Ada_Pir_Store_I32 (File + 4, Mode);
      end if;
      Ada_Pir_Store_I32 (File + 12, -1);
      Ada_Pir_Store_I64 (File + 32, 1);
      Ada_Pir_Store_I64 (File + 40, 1);
      Ada_Pir_Store_I64 (File + 48, 1);
   end File_Reset;

   function File_Is_Open (File : Long_Integer) return Integer is
   begin
      if File /= 0 then
         return 1;
      end if;
      return 0;
   end File_Is_Open;

   function File_Mode (File : Long_Integer) return Integer is
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      return Ada_Pir_Load_I32 (File + 4);
   end File_Mode;

   function File_Name (File : Long_Integer) return Long_Integer is
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      return Ada_Pir_Load_I64 (File + 16);
   end File_Name;

   function File_Form (File : Long_Integer) return Long_Integer is
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      return 0;
   end File_Form;

   function Std_Input  return Long_Integer is begin Ensure_Std_Files; return Std_In_Rec; end Std_Input;
   function Std_Output return Long_Integer is begin Ensure_Std_Files; return Std_Out_Rec; end Std_Output;
   function Std_Error  return Long_Integer is begin Ensure_Std_Files; return Std_Err_Rec; end Std_Error;
   function Cur_Input  return Long_Integer is begin Ensure_Std_Files; return Cur_In_Rec; end Cur_Input;
   function Cur_Output return Long_Integer is begin Ensure_Std_Files; return Cur_Out_Rec; end Cur_Output;
   function Cur_Error  return Long_Integer is begin Ensure_Std_Files; return Cur_Err_Rec; end Cur_Error;

   procedure Set_Input  (File : Long_Integer) is begin Ensure_Std_Files; Cur_In_Rec  := File; end Set_Input;
   procedure Set_Output (File : Long_Integer) is begin Ensure_Std_Files; Cur_Out_Rec := File; end Set_Output;
   procedure Set_Error  (File : Long_Integer) is begin Ensure_Std_Files; Cur_Err_Rec := File; end Set_Error;

   -- Binary I/O
   function Bin_Create (Mode : Integer; Name : Long_Integer; Name_Len : Integer; Elem_Sz : Long_Integer) return Long_Integer is
      CName : Long_Integer;
      NLen  : Integer := Name_Len;
      Fd    : Integer;
      F     : Long_Integer;
   begin
      if Name_Len <= 0 then
         CName := Alloc_Addr (256);
         Fd := Pir_Os_Temp_Open (CName, 256);
         if Fd >= 0 then
            NLen := Cstr_Len_Addr (CName);
         end if;
      else
         CName := Make_Cstr (Name, Name_Len);
         Fd := Pir_Os_Fd_Open (CName, PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC, 420);
      end if;
      if Fd < 0 then
         Free_Addr (CName);
         Ada_Pir_Raise_Id (EXC_NAME_ERROR);
      end if;
      F := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (F, Fd, Mode, 0, CName, NLen, Elem_Sz);
      return F;
   end Bin_Create;

   function Bin_Open (Mode : Integer; Name : Long_Integer; Name_Len : Integer; Elem_Sz : Long_Integer) return Long_Integer is
      CName : constant Long_Integer := Make_Cstr (Name, Name_Len);
      Flags : Integer := PIR_O_RDWR;
      Fd    : Integer;
      F     : Long_Integer;
   begin
      if Mode = 0 then
         Flags := PIR_O_RDONLY;
      end if;
      Fd := Pir_Os_Fd_Open (CName, Flags, 420);
      if Fd < 0 then
         Free_Addr (CName);
         Ada_Pir_Raise_Id (EXC_NAME_ERROR);
      end if;
      F := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (F, Fd, Mode, 0, CName, Name_Len, Elem_Sz);
      return F;
   end Bin_Open;

   procedure Bin_Close (File : Long_Integer) is
   begin
      File_Close (File);
   end Bin_Close;

   procedure Bin_Delete (File : Long_Integer) is
   begin
      File_Delete (File);
   end Bin_Delete;

   procedure Bin_Read (File : Long_Integer; Dst : Long_Integer; Elem_Sz : Long_Integer; At_Idx : Long_Integer) is
      Fd  : Integer;
      Pos : Long_Integer;
      N   : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      if File = 0 then Ada_Pir_Raise_Id (EXC_STATUS_ERROR); end if;
      Fd := Ada_Pir_Load_I32 (File);
      if At_Idx > 0 then
         Pos := Pir_Os_Fd_Seek (Fd, (At_Idx - 1) * Elem_Sz, PIR_SEEK_SET);
      end if;
      N := Pir_Os_Fd_Read (Fd, Dst, Elem_Sz);
      if N < Elem_Sz then
         Ada_Pir_Raise_Id (EXC_END_ERROR);
      end if;
   end Bin_Read;

   procedure Bin_Write (File : Long_Integer; Src : Long_Integer; Elem_Sz : Long_Integer; At_Idx : Long_Integer) is
      Fd  : Integer;
      Pos : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      if File = 0 then Ada_Pir_Raise_Id (EXC_STATUS_ERROR); end if;
      Fd := Ada_Pir_Load_I32 (File);
      if At_Idx > 0 then
         Pos := Pir_Os_Fd_Seek (Fd, (At_Idx - 1) * Elem_Sz, PIR_SEEK_SET);
      end if;
      Write_All (Fd, Src, Elem_Sz);
   end Bin_Write;

   function Bin_Eof (File : Long_Integer) return Integer is
      Fd  : Integer;
      Cur : Long_Integer;
      Sz  : Long_Integer;
   begin
      if File = 0 then Ada_Pir_Raise_Id (EXC_STATUS_ERROR); end if;
      Fd  := Ada_Pir_Load_I32 (File);
      Cur := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_CUR);
      Sz  := Pir_Os_Fd_Size (Fd);
      if Cur >= Sz then return 1; end if;
      return 0;
   end Bin_Eof;

   function Bin_Size (File : Long_Integer) return Long_Integer is
      Fd  : Integer;
      Sz  : Long_Integer;
      ES  : Long_Integer;
   begin
      if File = 0 then Ada_Pir_Raise_Id (EXC_STATUS_ERROR); end if;
      Fd := Ada_Pir_Load_I32 (File);
      ES := Ada_Pir_Load_I64 (File + 24);
      if ES <= 0 then return 0; end if;
      Sz := Pir_Os_Fd_Size (Fd);
      return Sz / ES;
   end Bin_Size;

   function Bin_Index (File : Long_Integer) return Long_Integer is
      Fd  : Integer;
      Cur : Long_Integer;
      ES  : Long_Integer;
   begin
      if File = 0 then Ada_Pir_Raise_Id (EXC_STATUS_ERROR); end if;
      Fd  := Ada_Pir_Load_I32 (File);
      ES  := Ada_Pir_Load_I64 (File + 24);
      if ES <= 0 then return 1; end if;
      Cur := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_CUR);
      return (Cur / ES) + 1;
   end Bin_Index;

   procedure Bin_Set_Index (File : Long_Integer; Idx : Long_Integer) is
      Fd  : Integer;
      ES  : Long_Integer;
      Pos : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      if File = 0 then Ada_Pir_Raise_Id (EXC_STATUS_ERROR); end if;
      Fd  := Ada_Pir_Load_I32 (File);
      ES  := Ada_Pir_Load_I64 (File + 24);
      Pos := Pir_Os_Fd_Seek (Fd, (Idx - 1) * ES, PIR_SEEK_SET);
   end Bin_Set_Index;

   function Bin_Is_Open (File : Long_Integer) return Integer is
   begin
      return File_Is_Open (File);
   end Bin_Is_Open;

   procedure Bin_Reset (File : Long_Integer; Mode : Integer) is
      Old_Mode : Integer;
      CName    : Long_Integer;
      New_Fd   : Integer;
      Pos      : Long_Integer;
      R        : Integer;
      pragma Unreferenced (Pos, R);
   begin
      if File = 0 then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      Old_Mode := Ada_Pir_Load_I32 (File + 4);
      CName := Ada_Pir_Load_I64 (File + 16);
      if Mode >= 0 and then Mode /= Old_Mode and then Old_Mode = 0 and then CName /= 0 then
         New_Fd := Pir_Os_Fd_Open (CName, PIR_O_RDWR, 420);
         if New_Fd >= 0 then
            R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (File));
            Ada_Pir_Store_I32 (File, New_Fd);
         end if;
      end if;
      Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (File), 0, PIR_SEEK_SET);
      if Mode >= 0 then
         Ada_Pir_Store_I32 (File + 4, Mode);
      end if;
   end Bin_Reset;

   function Bin_Mode (File : Long_Integer) return Integer is
   begin
      return File_Mode (File);
   end Bin_Mode;

   function Bin_Name (File : Long_Integer) return Long_Integer is
   begin
      return File_Name (File);
   end Bin_Name;

   function Bin_Form (File : Long_Integer) return Long_Integer is
   begin
      return File_Form (File);
   end Bin_Form;

end Ada95_Rt_IO;
