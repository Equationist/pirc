-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 I/O Runtime Implementation over PIR PAL + Ada95_Rt_Core.

with Ada95_Rt_Sys;  use Ada95_Rt_Sys;
with Ada95_Rt_Core; use Ada95_Rt_Core;

package body Ada95_Rt_IO is

   -- Text_IO / Binary_IO file struct (96 bytes):
   --   off  0: fd        (i32)
   --   off  4: mode      (i32: Text/Seq: 0=In, 1=Out, 2=Append; Dir: 0=In, 1=Inout, 2=Out)
   --   off  8: is_std    (i32)
   --   off 12: push1     (i32, -1 if none)
   --   off 16: name_ptr  (i64, null-terminated C string)
   --   off 24: elem_sz   (i64, used for binary I/O)
   --   off 32: col       (i64, 1-based)
   --   off 40: line      (i64, 1-based)
   --   off 48: page      (i64, 1-based)
   --   off 56: name_len  (i32)
   --   off 60: kind      (i32: 0=Text_IO, 1=Sequential_IO, 2=Direct_IO)
   --   off 64: line_len  (i64, 0=Unbounded)
   --   off 72: page_len  (i64, 0=Unbounded)
   --   off 80: push2     (i32, -1 if none)
   --   off 84: push3     (i32, -1 if none)
   --   off 88: self_fh   (i64, stores F itself so F+88 is a valid File_Access)

   FILE_REC_SIZE     : constant := 96;
   OFF_FD            : constant := 0;
   OFF_MODE          : constant := 4;
   OFF_IS_STD        : constant := 8;
   OFF_PUSH1         : constant := 12;
   OFF_NAME_PTR      : constant := 16;
   OFF_ELEM_SZ       : constant := 24;
   OFF_COL           : constant := 32;
   OFF_LINE          : constant := 40;
   OFF_PAGE          : constant := 48;
   OFF_NAME_LEN      : constant := 56;
   OFF_KIND          : constant := 60;
   OFF_LINE_LEN      : constant := 64;
   OFF_PAGE_LEN      : constant := 72;
   OFF_PUSH2         : constant := 80;
   OFF_PUSH3         : constant := 84;
   OFF_SELF          : constant := 88;

   KIND_TEXT         : constant := 0;
   KIND_SEQ          : constant := 1;
   KIND_DIR          : constant := 2;

   OPEN_TBL_INIT_CAP : constant := 256;
   MAX_I64_IO        : constant := 9223372036854775807;

   Std_In_Rec  : Long_Integer := 0;
   Std_Out_Rec : Long_Integer := 0;
   Std_Err_Rec : Long_Integer := 0;
   Cur_In_Rec  : Long_Integer := 0;
   Cur_Out_Rec : Long_Integer := 0;
   Cur_Err_Rec : Long_Integer := 0;

   Open_Tbl    : Long_Integer := 0;
   Open_Cap    : Long_Integer := 0;
   Open_Hi     : Long_Integer := 0;

   procedure Init_File_Rec
     (F        : Long_Integer;
      Fd       : Integer;
      Mode     : Integer;
      Is_Std   : Integer;
      Name_Ptr : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer;
      Kind     : Integer)
   is
   begin
      Ada_Pir_Store_I32 (F + OFF_FD,       Fd);
      Ada_Pir_Store_I32 (F + OFF_MODE,     Mode);
      Ada_Pir_Store_I32 (F + OFF_IS_STD,   Is_Std);
      Ada_Pir_Store_I32 (F + OFF_PUSH1,    -1);
      Ada_Pir_Store_I64 (F + OFF_NAME_PTR, Name_Ptr);
      Ada_Pir_Store_I64 (F + OFF_ELEM_SZ,  Elem_Sz);
      Ada_Pir_Store_I64 (F + OFF_COL,      1);
      Ada_Pir_Store_I64 (F + OFF_LINE,     1);
      Ada_Pir_Store_I64 (F + OFF_PAGE,     1);
      Ada_Pir_Store_I32 (F + OFF_NAME_LEN, Name_Len);
      Ada_Pir_Store_I32 (F + OFF_KIND,     Kind);
      Ada_Pir_Store_I64 (F + OFF_LINE_LEN, 0);
      Ada_Pir_Store_I64 (F + OFF_PAGE_LEN, 0);
      Ada_Pir_Store_I32 (F + OFF_PUSH2,    -1);
      Ada_Pir_Store_I32 (F + OFF_PUSH3,    -1);
      Ada_Pir_Store_I64 (F + OFF_SELF,     F);
   end Init_File_Rec;

   procedure Ensure_Std_Files is
   begin
      if Std_Out_Rec /= 0 then
         return;
      end if;
      Open_Cap := OPEN_TBL_INIT_CAP;
      Open_Tbl := Alloc_Addr (Open_Cap * 8);
      Ada_Pir_Memset (Open_Tbl, 0, Open_Cap * 8);
      Open_Hi := 0;

      Std_In_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_In_Rec, PIR_FD_STDIN, 0, 1, 0, 0, 0, KIND_TEXT);

      Std_Out_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_Out_Rec, PIR_FD_STDOUT, 1, 1, 0, 0, 0, KIND_TEXT);

      Std_Err_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_Err_Rec, PIR_FD_STDERR, 1, 1, 0, 0, 0, KIND_TEXT);

      Cur_In_Rec  := Std_In_Rec;
      Cur_Out_Rec := Std_Out_Rec;
      Cur_Err_Rec := Std_Err_Rec;
   end Ensure_Std_Files;

   function Is_Valid_Open_Handle (F : Long_Integer) return Boolean is
      I : Long_Integer := 0;
   begin
      Ensure_Std_Files;
      if F = 0 then
         return False;
      end if;
      if F = Std_In_Rec or else F = Std_Out_Rec or else F = Std_Err_Rec then
         return True;
      end if;
      while I < Open_Hi loop
         if Ada_Pir_Load_I64 (Open_Tbl + I * 8) = F then
            return True;
         end if;
         I := I + 1;
      end loop;
      return False;
   end Is_Valid_Open_Handle;

   procedure Register_Open_Handle (F : Long_Integer) is
      I       : Long_Integer := 0;
      New_Cap : Long_Integer;
      New_Tbl : Long_Integer;
   begin
      Ensure_Std_Files;
      while I < Open_Hi loop
         if Ada_Pir_Load_I64 (Open_Tbl + I * 8) = 0 then
            Ada_Pir_Store_I64 (Open_Tbl + I * 8, F);
            return;
         end if;
         I := I + 1;
      end loop;
      if Open_Hi >= Open_Cap then
         New_Cap := Open_Cap * 2;
         New_Tbl := Alloc_Addr (New_Cap * 8);
         Ada_Pir_Memset (New_Tbl, 0, New_Cap * 8);
         Ada_Pir_Memcpy (New_Tbl, Open_Tbl, Open_Cap * 8);
         Free_Addr (Open_Tbl);
         Open_Tbl := New_Tbl;
         Open_Cap := New_Cap;
      end if;
      Ada_Pir_Store_I64 (Open_Tbl + Open_Hi * 8, F);
      Open_Hi := Open_Hi + 1;
   end Register_Open_Handle;

   procedure Unregister_Open_Handle (F : Long_Integer) is
      I : Long_Integer := 0;
   begin
      if Open_Tbl = 0 or else F = 0 then
         return;
      end if;
      while I < Open_Hi loop
         if Ada_Pir_Load_I64 (Open_Tbl + I * 8) = F then
            Ada_Pir_Store_I64 (Open_Tbl + I * 8, 0);
            while Open_Hi > 0 and then Ada_Pir_Load_I64 (Open_Tbl + (Open_Hi - 1) * 8) = 0 loop
               Open_Hi := Open_Hi - 1;
            end loop;
            return;
         end if;
         I := I + 1;
      end loop;
   end Unregister_Open_Handle;

   function Check_Open (File : Long_Integer) return Long_Integer is
   begin
      if not Is_Valid_Open_Handle (File) then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
      return File;
   end Check_Open;

   function Check_Open_Out (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      if Ada_Pir_Load_I32 (F + OFF_MODE) = 0 then
         Ada_Pir_Raise_Id (EXC_MODE_ERROR);
      end if;
      return F;
   end Check_Open_Out;

   function Check_Open_In (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      if Ada_Pir_Load_I32 (F + OFF_MODE) /= 0 then
         Ada_Pir_Raise_Id (EXC_MODE_ERROR);
      end if;
      return F;
   end Check_Open_In;

   procedure Update_Pos_Char (F : Long_Integer; C : Integer) is
   begin
      if C = 10 then
         Ada_Pir_Store_I64 (F + OFF_COL,  1);
         Ada_Pir_Store_I64 (F + OFF_LINE, Ada_Pir_Load_I64 (F + OFF_LINE) + 1);
      elsif C = 12 then
         Ada_Pir_Store_I64 (F + OFF_COL,  1);
         Ada_Pir_Store_I64 (F + OFF_LINE, 1);
         Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
      elsif C /= 13 then
         Ada_Pir_Store_I64 (F + OFF_COL,  Ada_Pir_Load_I64 (F + OFF_COL) + 1);
      end if;
   end Update_Pos_Char;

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

   procedure Write_Raw_Byte (Fd : Integer; C : Integer) is
      B : constant Long_Integer := Alloc_Addr (8);
   begin
      Ada_Pir_Store_U8 (B, C);
      Write_All (Fd, B, 1);
      Free_Addr (B);
   end Write_Raw_Byte;

   function Read_Raw_Byte (Fd : Integer) return Integer is
      B   : constant Long_Integer := Alloc_Addr (8);
      N   : Long_Integer;
      Res : Integer;
   begin
      N := Pir_Os_Fd_Read (Fd, B, 1);
      if N <= 0 then
         Free_Addr (B);
         return -1;
      end if;
      Res := Ada_Pir_Load_U8 (B);
      Free_Addr (B);
      return Res;
   end Read_Raw_Byte;

   procedure Clear_Pushed (F : Long_Integer) is
   begin
      Ada_Pir_Store_I32 (F + OFF_PUSH1, -1);
      Ada_Pir_Store_I32 (F + OFF_PUSH2, -1);
      Ada_Pir_Store_I32 (F + OFF_PUSH3, -1);
   end Clear_Pushed;

   function Read_Byte (F : Long_Integer) return Integer is
      P1 : constant Integer := Ada_Pir_Load_I32 (F + OFF_PUSH1);
   begin
      if P1 >= 0 then
         Ada_Pir_Store_I32 (F + OFF_PUSH1, Ada_Pir_Load_I32 (F + OFF_PUSH2));
         Ada_Pir_Store_I32 (F + OFF_PUSH2, Ada_Pir_Load_I32 (F + OFF_PUSH3));
         Ada_Pir_Store_I32 (F + OFF_PUSH3, -1);
         return P1;
      end if;
      return Read_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD));
   end Read_Byte;

   function Peek_Byte (F : Long_Integer) return Integer is
      C : Integer := Ada_Pir_Load_I32 (F + OFF_PUSH1);
   begin
      if C >= 0 then
         return C;
      end if;
      C := Read_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD));
      if C >= 0 then
         Ada_Pir_Store_I32 (F + OFF_PUSH1, C);
      end if;
      return C;
   end Peek_Byte;

   function Peek_Second (F : Long_Integer) return Integer is
      C : Integer := Ada_Pir_Load_I32 (F + OFF_PUSH2);
   begin
      if C >= 0 then
         return C;
      end if;
      C := Read_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD));
      if C >= 0 then
         Ada_Pir_Store_I32 (F + OFF_PUSH2, C);
      end if;
      return C;
   end Peek_Second;

   function Peek_Third (F : Long_Integer) return Integer is
      C : Integer := Ada_Pir_Load_I32 (F + OFF_PUSH3);
   begin
      if C >= 0 then
         return C;
      end if;
      C := Read_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD));
      if C >= 0 then
         Ada_Pir_Store_I32 (F + OFF_PUSH3, C);
      end if;
      return C;
   end Peek_Third;

   procedure New_Line (File : Long_Integer; Spacing : Integer) is
      F        : Long_Integer;
      Fd       : Integer;
      PL       : Long_Integer;
      Cur_Line : Long_Integer;
   begin
      if Spacing < 1 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F  := Check_Open_Out (File);
      Fd := Ada_Pir_Load_I32 (F + OFF_FD);
      PL := Ada_Pir_Load_I64 (F + OFF_PAGE_LEN);
      for I in 1 .. Spacing loop
         Write_Raw_Byte (Fd, 10);
         Cur_Line := Ada_Pir_Load_I64 (F + OFF_LINE);
         if PL > 0 and then Cur_Line >= PL then
            Write_Raw_Byte (Fd, 12);
            Ada_Pir_Store_I64 (F + OFF_COL,  1);
            Ada_Pir_Store_I64 (F + OFF_LINE, 1);
            Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
         else
            Ada_Pir_Store_I64 (F + OFF_COL,  1);
            Ada_Pir_Store_I64 (F + OFF_LINE, Cur_Line + 1);
         end if;
      end loop;
   end New_Line;

   procedure New_Page (File : Long_Integer) is
      F       : constant Long_Integer := Check_Open_Out (File);
      Fd      : constant Integer      := Ada_Pir_Load_I32 (F + OFF_FD);
      Cur_Col : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_COL);
      Cur_Ln  : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_LINE);
   begin
      -- RM A.10.5(26): output line terminator before page terminator if
      -- current line is not terminated (Col > 1) or current page is terminated (Line = 1).
      if Cur_Col > 1 or else Cur_Ln = 1 then
         Write_Raw_Byte (Fd, 10);
      end if;
      Write_Raw_Byte (Fd, 12);
      Ada_Pir_Store_I64 (F + OFF_COL,  1);
      Ada_Pir_Store_I64 (F + OFF_LINE, 1);
      Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
   end New_Page;

   procedure Put_Char (File : Long_Integer; C : Integer) is
      F  : constant Long_Integer := Check_Open_Out (File);
      LL : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
   begin
      if LL > 0 and then Ada_Pir_Load_I64 (F + OFF_COL) > LL then
         New_Line (F, 1);
      end if;
      Write_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD), C);
      Update_Pos_Char (F, C);
   end Put_Char;

   procedure Put_Str (File : Long_Integer; Buf : Long_Integer; Len : Long_Integer) is
      F  : constant Long_Integer := Check_Open_Out (File);
      LL : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
      I  : Long_Integer := 0;
   begin
      if Len > 0 and then Buf /= 0 then
         if LL = 0 then
            Write_All (Ada_Pir_Load_I32 (F + OFF_FD), Buf, Len);
            while I < Len loop
               Update_Pos_Char (F, Ada_Pir_Load_U8 (Buf + I));
               I := I + 1;
            end loop;
         else
            while I < Len loop
               Put_Char (F, Ada_Pir_Load_U8 (Buf + I));
               I := I + 1;
            end loop;
         end if;
      end if;
   end Put_Str;

   procedure Put_Line (File : Long_Integer; Buf : Long_Integer; Len : Long_Integer) is
      F : constant Long_Integer := Check_Open_Out (File);
   begin
      Put_Str (F, Buf, Len);
      New_Line (F, 1);
   end Put_Line;

   procedure Flush (File : Long_Integer) is
      F : constant Long_Integer := Check_Open_Out (File);
      R : Integer;
      pragma Unreferenced (R);
   begin
      R := Pir_Os_Fd_Flush (Ada_Pir_Load_I32 (F + OFF_FD));
   end Flush;

   function Get_Char (File : Long_Integer) return Integer is
      F : constant Long_Integer := Check_Open_In (File);
      C : Integer;
   begin
      loop
         C := Read_Byte (F);
         if C < 0 then
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
         Update_Pos_Char (F, C);
         exit when C /= 10 and then C /= 12 and then C /= 13;
      end loop;
      return C;
   end Get_Char;

   function Get_Line (File : Long_Integer; Buf : Long_Integer; Max_Len : Long_Integer) return Long_Integer is
      F  : constant Long_Integer := Check_Open_In (File);
      N  : Long_Integer := 0;
      C  : Integer;
      C2 : Integer;
   begin
      if Max_Len <= 0 then
         return 0;
      end if;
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
            C2 := Peek_Byte (F);
            if C2 = 12 then
               C2 := Read_Byte (F);
               Update_Pos_Char (F, C2);
            elsif C2 < 0 then
               Ada_Pir_Store_I64 (F + OFF_COL,  1);
               Ada_Pir_Store_I64 (F + OFF_LINE, 1);
               Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
            end if;
            exit;
         end if;
         if C /= 13 and then C /= 12 then
            Ada_Pir_Store_U8 (Buf + N, C);
            N := N + 1;
         end if;
      end loop;
      return N;
   end Get_Line;

   procedure Skip_Line (File : Long_Integer; Spacing : Integer) is
      F  : Long_Integer;
      C  : Integer;
      C2 : Integer;
   begin
      if Spacing < 1 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open_In (File);
      for S in 1 .. Spacing loop
         if Peek_Byte (F) < 0 then
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
         loop
            C := Read_Byte (F);
            if C < 0 then
               Ada_Pir_Raise_Id (EXC_END_ERROR);
            end if;
            Update_Pos_Char (F, C);
            exit when C = 10;
         end loop;
         C2 := Peek_Byte (F);
         if C2 = 12 then
            C2 := Read_Byte (F);
            Update_Pos_Char (F, C2);
         elsif C2 < 0 then
            Ada_Pir_Store_I64 (F + OFF_COL,  1);
            Ada_Pir_Store_I64 (F + OFF_LINE, 1);
            Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
         end if;
      end loop;
   end Skip_Line;

   procedure Skip_Page (File : Long_Integer) is
      F  : constant Long_Integer := Check_Open_In (File);
      C  : Integer;
      C2 : Integer;
   begin
      if Peek_Byte (F) < 0 then
         Ada_Pir_Raise_Id (EXC_END_ERROR);
      end if;
      loop
         C := Read_Byte (F);
         if C < 0 then
            Ada_Pir_Store_I64 (F + OFF_COL,  1);
            Ada_Pir_Store_I64 (F + OFF_LINE, 1);
            Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
            exit;
         end if;
         Update_Pos_Char (F, C);
         if C = 12 then
            exit;
         end if;
         if C = 10 then
            C2 := Peek_Byte (F);
            if C2 < 0 then
               Ada_Pir_Store_I64 (F + OFF_COL,  1);
               Ada_Pir_Store_I64 (F + OFF_LINE, 1);
               Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
               exit;
            elsif C2 = 12 then
               C2 := Read_Byte (F);
               Update_Pos_Char (F, C2);
               exit;
            end if;
         end if;
      end loop;
   end Skip_Page;

   function End_Of_Line (File : Long_Integer) return Integer is
      F : constant Long_Integer := Check_Open_In (File);
      C : constant Integer      := Peek_Byte (F);
   begin
      if C < 0 or else C = 10 or else C = 13 or else C = 12 then
         return 1;
      end if;
      return 0;
   end End_Of_Line;

   function End_Of_Page (File : Long_Integer) return Integer is
      F  : constant Long_Integer := Check_Open_In (File);
      C1 : constant Integer      := Peek_Byte (F);
      C2 : Integer;
      C3 : Integer;
   begin
      if C1 < 0 or else C1 = 12 then
         return 1;
      end if;
      if C1 = 10 then
         C2 := Peek_Second (F);
         if C2 < 0 or else C2 = 12 then
            return 1;
         end if;
         return 0;
      end if;
      if C1 = 13 then
         C2 := Peek_Second (F);
         if C2 < 0 or else C2 = 12 then
            return 1;
         elsif C2 = 10 then
            C3 := Peek_Third (F);
            if C3 < 0 or else C3 = 12 then
               return 1;
            end if;
         end if;
         return 0;
      end if;
      return 0;
   end End_Of_Page;

   function End_Of_File (File : Long_Integer) return Integer is
      F  : constant Long_Integer := Check_Open_In (File);
      C1 : constant Integer      := Peek_Byte (F);
      C2 : Integer;
      C3 : Integer;
   begin
      if C1 < 0 then
         return 1;
      end if;
      if C1 = 12 then
         C2 := Peek_Second (F);
         if C2 < 0 then
            return 1;
         end if;
         return 0;
      end if;
      if C1 = 10 then
         C2 := Peek_Second (F);
         if C2 < 0 then
            return 1;
         end if;
         if C2 = 12 then
            C3 := Peek_Third (F);
            if C3 < 0 then
               return 1;
            end if;
         end if;
         return 0;
      end if;
      if C1 = 13 then
         C2 := Peek_Second (F);
         if C2 < 0 then
            return 1;
         end if;
         if C2 = 10 then
            C3 := Peek_Third (F);
            if C3 < 0 then
               return 1;
            end if;
         end if;
         return 0;
      end if;
      return 0;
   end End_Of_File;

   function Look_Ahead (File : Long_Integer; Eol_Out : Long_Integer) return Integer is
      F : constant Long_Integer := Check_Open_In (File);
      C : constant Integer      := Peek_Byte (F);
   begin
      if C < 0 or else C = 10 or else C = 13 or else C = 12 then
         if Eol_Out /= 0 then
            Ada_Pir_Store_I32 (Eol_Out, 1);
         end if;
         return 0;
      end if;
      if Eol_Out /= 0 then
         Ada_Pir_Store_I32 (Eol_Out, 0);
      end if;
      return C;
   end Look_Ahead;

   function Get_Immediate (File : Long_Integer) return Integer is
      F : constant Long_Integer := Check_Open_In (File);
      C : constant Integer      := Read_Byte (F);
   begin
      if C < 0 then
         Ada_Pir_Raise_Id (EXC_END_ERROR);
      end if;
      return C;
   end Get_Immediate;

   function Get_Immediate_Avail (File : Long_Integer; Avail_Out : Long_Integer) return Integer is
      F : constant Long_Integer := Check_Open_In (File);
      C : constant Integer      := Read_Byte (F);
   begin
      if C < 0 then
         Ada_Pir_Raise_Id (EXC_END_ERROR);
      end if;
      if Avail_Out /= 0 then
         Ada_Pir_Store_I32 (Avail_Out, 1);
      end if;
      return C;
   end Get_Immediate_Avail;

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
      B       : constant Integer := Base;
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
      F         : Long_Integer;
      Buf       : Long_Integer;
      Len       : Integer;
      Total_Len : Integer;
      LL        : Long_Integer;
   begin
      if Width < 0 or else Base < 2 or else Base > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F   := Check_Open_Out (File);
      Buf := Alloc_Addr (128);
      Len := Format_Int_Buf (Val, False, Base, Buf);
      if Width > Len then
         Total_Len := Width;
      else
         Total_Len := Len;
      end if;
      LL := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
      if LL > 0 then
         if Long_Integer (Total_Len) > LL then
            Free_Addr (Buf);
            Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
         end if;
         if Ada_Pir_Load_I64 (F + OFF_COL) + Long_Integer (Total_Len) - 1 > LL then
            New_Line (F, 1);
         end if;
      end if;
      if Width > Len then
         for K in 1 .. Width - Len loop
            Put_Char (F, 32);
         end loop;
      end if;
      Put_Str (F, Buf, Long_Integer (Len));
      Free_Addr (Buf);
   end Put_Int;

   procedure Put_Uint (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer) is
      F         : Long_Integer;
      Buf       : Long_Integer;
      Len       : Integer;
      Total_Len : Integer;
      LL        : Long_Integer;
   begin
      if Width < 0 or else Base < 2 or else Base > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F   := Check_Open_Out (File);
      Buf := Alloc_Addr (128);
      Len := Format_Int_Buf (Val, True, Base, Buf);
      if Width > Len then
         Total_Len := Width;
      else
         Total_Len := Len;
      end if;
      LL := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
      if LL > 0 then
         if Long_Integer (Total_Len) > LL then
            Free_Addr (Buf);
            Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
         end if;
         if Ada_Pir_Load_I64 (F + OFF_COL) + Long_Integer (Total_Len) - 1 > LL then
            New_Line (F, 1);
         end if;
      end if;
      if Width > Len then
         for K in 1 .. Width - Len loop
            Put_Char (F, 32);
         end loop;
      end if;
      Put_Str (F, Buf, Long_Integer (Len));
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
      F   : Long_Integer;
      Buf : Long_Integer;
      Len : Integer;
      LL  : Long_Integer;
   begin
      if Fore < 0 or else Aft < 0 or else Exp < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F   := Check_Open_Out (File);
      Buf := Alloc_Addr (256);
      Len := Format_Float_Buf (Val, Fore, Aft, Exp, Buf);
      LL  := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
      if LL > 0 then
         if Long_Integer (Len) > LL then
            Free_Addr (Buf);
            Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
         end if;
         if Ada_Pir_Load_I64 (F + OFF_COL) + Long_Integer (Len) - 1 > LL then
            New_Line (F, 1);
         end if;
      end if;
      Put_Str (F, Buf, Long_Integer (Len));
      Free_Addr (Buf);
   end Put_Float;

   procedure Put_Int_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer) is
      Tmp  : Long_Integer;
      FLen : Integer;
      Pad  : Integer;
   begin
      if Base < 2 or else Base > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Tmp  := Alloc_Addr (128);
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
      Tmp  : Long_Integer;
      FLen : Integer;
      Pad  : Integer;
   begin
      if Base < 2 or else Base > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Tmp  := Alloc_Addr (128);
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
      Tmp  : Long_Integer;
      FLen : Integer;
      Pad  : Integer;
   begin
      if Aft < 0 or else Exp < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Tmp  := Alloc_Addr (256);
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
     (Buf              : Long_Integer;
      Len              : Integer;
      Require_All      : Boolean;
      End_Err_On_Empty : Boolean;
      Last_Out         : Long_Integer;
      Free_On_Err      : Boolean) return Long_Integer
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
         if End_Err_On_Empty then
            if Free_On_Err and then Buf /= 0 then
               Free_Addr (Buf);
            end if;
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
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
            if I < Len then
               Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
               if Ch = 45 then
                  Raise_Data_Err (Buf, Free_On_Err);
               elsif Ch = 43 then
                  I := I + 1;
               end if;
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
      return Parse_Int_IO
        (Buf, Len, Require_All => False, End_Err_On_Empty => True, Last_Out => Last_Out, Free_On_Err => False);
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
     (Buf              : Long_Integer;
      Len              : Integer;
      Require_All      : Boolean;
      End_Err_On_Empty : Boolean;
      Last_Out         : Long_Integer;
      Free_On_Err      : Boolean) return Long_Float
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
         if End_Err_On_Empty then
            if Free_On_Err and then Buf /= 0 then
               Free_Addr (Buf);
            end if;
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
         Raise_Data_Err (Buf, Free_On_Err);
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
            Raise_Data_Err (Buf, Free_On_Err);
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
                  Raise_Data_Err (Buf, Free_On_Err);
               end if;
               Prev_U := True;
               I      := I + 1;
            else
               Raise_Data_Err (Buf, Free_On_Err);
            end if;
         end loop;
         if not Got_Int_B or else Prev_U or else I >= Len then
            Raise_Data_Err (Buf, Free_On_Err);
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
                     Raise_Data_Err (Buf, Free_On_Err);
                  end if;
                  Prev_U := True;
                  I      := I + 1;
               else
                  Raise_Data_Err (Buf, Free_On_Err);
               end if;
            end loop;
            if not Got_Fr_B or else Prev_U or else I >= Len then
               Raise_Data_Err (Buf, Free_On_Err);
            end if;
         end if;

         if I >= Len or else Ada_Pir_Load_U8 (Buf + Long_Integer (I)) /= Delim then
            Raise_Data_Err (Buf, Free_On_Err);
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
            Raise_Data_Err (Buf, Free_On_Err);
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
         Raise_Data_Err (Buf, Free_On_Err);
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
         Raise_Data_Err (Buf, Free_On_Err);
      end if;
      Res := Val_F64_Addr (Buf + Long_Integer (Start), I - Start);
      if Last_Out /= 0 then
         Ada_Pir_Store_I32 (Last_Out, I);
      end if;
      return Res;
   end Parse_Float_IO;

   function Get_Float_Str (Buf : Long_Integer; Len : Integer; Last_Out : Long_Integer) return Long_Float is
   begin
      return Parse_Float_IO
        (Buf, Len, Require_All => False, End_Err_On_Empty => True, Last_Out => Last_Out, Free_On_Err => False);
   end Get_Float_Str;

   procedure Set_Line_Length (File : Long_Integer; To : Long_Integer) is
      F : Long_Integer;
   begin
      if To < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open_Out (File);
      Ada_Pir_Store_I64 (F + OFF_LINE_LEN, To);
   end Set_Line_Length;

   procedure Set_Page_Length (File : Long_Integer; To : Long_Integer) is
      F : Long_Integer;
   begin
      if To < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open_Out (File);
      Ada_Pir_Store_I64 (F + OFF_PAGE_LEN, To);
   end Set_Page_Length;

   function Line_Length (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open_Out (File);
   begin
      return Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
   end Line_Length;

   function Page_Length (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open_Out (File);
   begin
      return Ada_Pir_Load_I64 (F + OFF_PAGE_LEN);
   end Page_Length;

   procedure Set_Col (File : Long_Integer; To : Long_Integer) is
      F   : Long_Integer;
      Cur : Long_Integer;
      LL  : Long_Integer;
      C   : Integer;
   begin
      if To < 1 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open (File);
      if Ada_Pir_Load_I32 (F + OFF_MODE) = 0 then
         -- RM A.10.5(39): input file - advance until Col = To and not End_Of_Line
         loop
            Cur := Ada_Pir_Load_I64 (F + OFF_COL);
            if Cur = To and then End_Of_Line (F) = 0 then
               exit;
            end if;
            C := Read_Byte (F);
            if C < 0 then
               Ada_Pir_Raise_Id (EXC_END_ERROR);
            end if;
            Update_Pos_Char (F, C);
         end loop;
      else
         -- RM A.10.5(37-38): output file - Layout_Error if To > Line_Length (bounded)
         LL := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
         if LL > 0 and then To > LL then
            Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
         end if;
         Cur := Ada_Pir_Load_I64 (F + OFF_COL);
         if To < Cur then
            New_Line (F, 1);
            Cur := Ada_Pir_Load_I64 (F + OFF_COL);
         end if;
         while Cur < To loop
            Put_Char (F, 32);
            Cur := Ada_Pir_Load_I64 (F + OFF_COL);
         end loop;
      end if;
   end Set_Col;

   procedure Set_Line (File : Long_Integer; To : Long_Integer) is
      F   : Long_Integer;
      Cur : Long_Integer;
      PL  : Long_Integer;
   begin
      if To < 1 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open (File);
      if Ada_Pir_Load_I32 (F + OFF_MODE) = 0 then
         -- RM A.10.5(45): input file - Skip_Line until Line = To
         while Ada_Pir_Load_I64 (F + OFF_LINE) /= To loop
            Skip_Line (F, 1);
         end loop;
      else
         -- RM A.10.5(43-44): output file - Layout_Error if To > Page_Length (bounded)
         PL := Ada_Pir_Load_I64 (F + OFF_PAGE_LEN);
         if PL > 0 and then To > PL then
            Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
         end if;
         Cur := Ada_Pir_Load_I64 (F + OFF_LINE);
         if To > Cur then
            New_Line (F, Integer (To - Cur));
         elsif To < Cur then
            New_Page (F);
            if To > 1 then
               New_Line (F, Integer (To - 1));
            end if;
         end if;
      end if;
   end Set_Line;

   function Col (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      return Ada_Pir_Load_I64 (F + OFF_COL);
   end Col;

   function Line (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      return Ada_Pir_Load_I64 (F + OFF_LINE);
   end Line;

   function Page (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      return Ada_Pir_Load_I64 (F + OFF_PAGE);
   end Page;

   function Get_Int (File : Long_Integer; Width : Integer) return Long_Integer is
      F            : Long_Integer;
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
      if Width < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open_In (File);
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

         -- Optional exponent E[+-]digits (RM 2.4.1 / A.10.8(8): consume negative exponent
         -- syntactically so file stops after exponent digits before raising Data_Error)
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
               if C = 43 or else C = 45 then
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

      Res := Parse_Int_IO
        (Buf, N, Require_All => True, End_Err_On_Empty => False, Last_Out => 0, Free_On_Err => True);
      Free_Addr (Buf);
      return Res;
   end Get_Int;

   function Get_Float (File : Long_Integer; Width : Integer) return Long_Float is
      F   : Long_Integer;
      Cap : Integer := 256;
      Buf : Long_Integer;
      N   : Integer := 0;
      C   : Integer;
      Res : Long_Float;
   begin
      if Width < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open_In (File);
      if Width > Cap then
         Cap := Width;
      end if;
      Buf := Alloc_Addr (Long_Integer (Cap));
      if Width > 0 then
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
         while N < Cap - 1 loop
            C := Peek_Byte (F);
            exit when C < 0 or else C = 32 or else C = 9 or else C = 10 or else C = 12 or else C = 13;
            C := Read_Byte (F);
            Update_Pos_Char (F, C);
            Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
            N := N + 1;
         end loop;
      end if;
      Res := Parse_Float_IO
        (Buf, N, Require_All => True, End_Err_On_Empty => False, Last_Out => 0, Free_On_Err => True);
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
      Init_File_Rec (F, Fd, Mode, 0, CName, NLen, 0, KIND_TEXT);
      Register_Open_Handle (F);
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
      Init_File_Rec (F, Fd, Mode, 0, CName, Name_Len, 0, KIND_TEXT);
      Register_Open_Handle (F);
      return F;
   end File_Open;

   procedure File_Close (File : Long_Integer) is
      F : constant Long_Integer := Check_Open (File);
      R : Integer;
      pragma Unreferenced (R);
   begin
      if Ada_Pir_Load_I32 (F + OFF_IS_STD) = 0 then
         if Ada_Pir_Load_I32 (F + OFF_KIND) = KIND_TEXT
           and then Ada_Pir_Load_I32 (F + OFF_MODE) /= 0
         then
            if Ada_Pir_Load_I64 (F + OFF_COL) > 1
              or else (Ada_Pir_Load_I32 (F + OFF_MODE) = 1
                       and then Ada_Pir_Load_I64 (F + OFF_LINE) = 1
                       and then Ada_Pir_Load_I64 (F + OFF_PAGE) = 1)
            then
               Write_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD), 10);
            end if;
         end if;
         Unregister_Open_Handle (F);
         R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (F + OFF_FD));
         Free_Addr (Ada_Pir_Load_I64 (F + OFF_NAME_PTR));
         Free_Addr (F);
      end if;
   end File_Close;

   procedure File_Delete (File : Long_Integer) is
      F     : constant Long_Integer := Check_Open (File);
      CName : Long_Integer;
      R     : Integer;
      pragma Unreferenced (R);
   begin
      if Ada_Pir_Load_I32 (F + OFF_IS_STD) /= 0 then
         Ada_Pir_Raise_Id (EXC_USE_ERROR);
      end if;
      CName := Ada_Pir_Load_I64 (F + OFF_NAME_PTR);
      Unregister_Open_Handle (F);
      R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (F + OFF_FD));
      if CName /= 0 then
         R := Pir_Os_Path_Unlink (CName);
         Free_Addr (CName);
      end if;
      Free_Addr (F);
   end File_Delete;

   procedure File_Reset (File : Long_Integer; Mode : Integer) is
      F        : constant Long_Integer := Check_Open (File);
      Old_Mode : Integer;
      New_Mode : Integer;
      CName    : Long_Integer;
      New_Fd   : Integer;
      Flags    : Integer;
      Pos      : Long_Integer;
      R        : Integer;
      pragma Unreferenced (Pos, R);
   begin
      Old_Mode := Ada_Pir_Load_I32 (F + OFF_MODE);
      New_Mode := Old_Mode;
      if Mode >= 0 then
         New_Mode := Mode;
      end if;
      -- RM A.10.2(6): Mode_Error if changing mode of current default input/output/error file
      if F = Cur_In_Rec and then New_Mode /= 0 then
         Ada_Pir_Raise_Id (EXC_MODE_ERROR);
      end if;
      if (F = Cur_Out_Rec or else F = Cur_Err_Rec) and then New_Mode = 0 then
         Ada_Pir_Raise_Id (EXC_MODE_ERROR);
      end if;
      if Ada_Pir_Load_I32 (F + OFF_IS_STD) /= 0 and then New_Mode /= Old_Mode then
         Ada_Pir_Raise_Id (EXC_MODE_ERROR);
      end if;
      if Ada_Pir_Load_I32 (F + OFF_IS_STD) = 0
        and then Old_Mode /= 0
        and then New_Mode /= 1
      then
         if Ada_Pir_Load_I64 (F + OFF_COL) > 1
           or else (New_Mode = 0
                    and then Old_Mode = 1
                    and then Ada_Pir_Load_I64 (F + OFF_LINE) = 1
                    and then Ada_Pir_Load_I64 (F + OFF_PAGE) = 1)
         then
            Write_Raw_Byte (Ada_Pir_Load_I32 (F + OFF_FD), 10);
         end if;
      end if;
      CName := Ada_Pir_Load_I64 (F + OFF_NAME_PTR);
      if Ada_Pir_Load_I32 (F + OFF_IS_STD) = 0
        and then (New_Mode /= Old_Mode or else New_Mode = 1)
        and then CName /= 0
      then
         if New_Mode = 0 then
            Flags := PIR_O_RDONLY;
         elsif New_Mode = 2 then
            Flags := PIR_O_RDWR + PIR_O_APPEND;
         else
            Flags := PIR_O_RDWR + PIR_O_TRUNC;
         end if;
         New_Fd := Pir_Os_Fd_Open (CName, Flags, 420);
         if New_Fd >= 0 then
            R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (F + OFF_FD));
            Ada_Pir_Store_I32 (F + OFF_FD, New_Fd);
         else
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (F + OFF_FD), 0, PIR_SEEK_SET);
         end if;
      else
         if New_Mode = 2 then
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (F + OFF_FD), 0, PIR_SEEK_END);
         else
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (F + OFF_FD), 0, PIR_SEEK_SET);
         end if;
      end if;
      Ada_Pir_Store_I32 (F + OFF_MODE, New_Mode);
      Clear_Pushed (F);
      Ada_Pir_Store_I64 (F + OFF_COL,      1);
      Ada_Pir_Store_I64 (F + OFF_LINE,     1);
      Ada_Pir_Store_I64 (F + OFF_PAGE,     1);
      Ada_Pir_Store_I64 (F + OFF_LINE_LEN, 0);
      Ada_Pir_Store_I64 (F + OFF_PAGE_LEN, 0);
   end File_Reset;

   function File_Is_Open (File : Long_Integer) return Integer is
   begin
      if Is_Valid_Open_Handle (File) then
         return 1;
      end if;
      return 0;
   end File_Is_Open;

   function File_Mode (File : Long_Integer) return Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      return Ada_Pir_Load_I32 (F + OFF_MODE);
   end File_Mode;

   function File_Name (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
   begin
      return Ada_Pir_Load_I64 (F + OFF_NAME_PTR);
   end File_Name;

   function File_Form (File : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open (File);
      pragma Unreferenced (F);
   begin
      return 0;
   end File_Form;

   function Std_Input  return Long_Integer is begin Ensure_Std_Files; return Std_In_Rec; end Std_Input;
   function Std_Output return Long_Integer is begin Ensure_Std_Files; return Std_Out_Rec; end Std_Output;
   function Std_Error  return Long_Integer is begin Ensure_Std_Files; return Std_Err_Rec; end Std_Error;
   function Cur_Input  return Long_Integer is begin Ensure_Std_Files; return Cur_In_Rec; end Cur_Input;
   function Cur_Output return Long_Integer is begin Ensure_Std_Files; return Cur_Out_Rec; end Cur_Output;
   function Cur_Error  return Long_Integer is begin Ensure_Std_Files; return Cur_Err_Rec; end Cur_Error;

   function Std_Input_Access  return Long_Integer is begin Ensure_Std_Files; return Std_In_Rec  + OFF_SELF; end Std_Input_Access;
   function Std_Output_Access return Long_Integer is begin Ensure_Std_Files; return Std_Out_Rec + OFF_SELF; end Std_Output_Access;
   function Std_Error_Access  return Long_Integer is begin Ensure_Std_Files; return Std_Err_Rec + OFF_SELF; end Std_Error_Access;
   function Cur_Input_Access  return Long_Integer is begin Ensure_Std_Files; return Cur_In_Rec  + OFF_SELF; end Cur_Input_Access;
   function Cur_Output_Access return Long_Integer is begin Ensure_Std_Files; return Cur_Out_Rec + OFF_SELF; end Cur_Output_Access;
   function Cur_Error_Access  return Long_Integer is begin Ensure_Std_Files; return Cur_Err_Rec + OFF_SELF; end Cur_Error_Access;

   procedure Set_Input (File : Long_Integer) is
      F : constant Long_Integer := Check_Open_In (File);
   begin
      Cur_In_Rec := F;
   end Set_Input;

   procedure Set_Output (File : Long_Integer) is
      F : constant Long_Integer := Check_Open_Out (File);
   begin
      Cur_Out_Rec := F;
   end Set_Output;

   procedure Set_Error (File : Long_Integer) is
      F : constant Long_Integer := Check_Open_Out (File);
   begin
      Cur_Err_Rec := F;
   end Set_Error;

   procedure Check_Not_Open (File : Long_Integer) is
   begin
      if Is_Valid_Open_Handle (File) then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
   end Check_Not_Open;

   -- Binary I/O (Sequential_IO & Direct_IO)
   function Bin_Create_Kind
     (Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer;
      Kind     : Integer) return Long_Integer
   is
      CName : Long_Integer;
      NLen  : Integer := Name_Len;
      Flags : Integer;
      Fd    : Integer;
      Pos   : Long_Integer;
      F     : Long_Integer;
      pragma Unreferenced (Pos);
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
         if Kind = KIND_SEQ and then Mode = 2 then
            Flags := PIR_O_RDWR + PIR_O_CREAT + PIR_O_APPEND;
         else
            Flags := PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC;
         end if;
         Fd := Pir_Os_Fd_Open (CName, Flags, 420);
      end if;
      if Fd < 0 then
         Free_Addr (CName);
         Ada_Pir_Raise_Id (EXC_NAME_ERROR);
      end if;
      if Kind = KIND_SEQ and then Mode = 2 then
         Pos := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_END);
      end if;
      F := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (F, Fd, Mode, 0, CName, NLen, Elem_Sz, Kind);
      Register_Open_Handle (F);
      return F;
   end Bin_Create_Kind;

   function Bin_Open_Kind
     (Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer;
      Kind     : Integer) return Long_Integer
   is
      CName : Long_Integer;
      Flags : Integer := PIR_O_RDWR;
      Fd    : Integer;
      Pos   : Long_Integer;
      F     : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      Ensure_Std_Files;
      CName := Make_Cstr (Name, Name_Len);
      if Mode = 0 then
         Flags := PIR_O_RDONLY;
      elsif Kind = KIND_SEQ then
         if Mode = 2 then
            Flags := PIR_O_RDWR + PIR_O_APPEND;
         else
            Flags := PIR_O_RDWR + PIR_O_TRUNC;
         end if;
      end if;
      Fd := Pir_Os_Fd_Open (CName, Flags, 420);
      if Fd < 0 and then Kind = KIND_SEQ and then Mode = 2 then
         Fd := Pir_Os_Fd_Open (CName, PIR_O_WRONLY + PIR_O_APPEND, 420);
      end if;
      if Fd < 0 then
         Free_Addr (CName);
         Ada_Pir_Raise_Id (EXC_NAME_ERROR);
      end if;
      if Kind = KIND_SEQ and then Mode = 2 then
         Pos := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_END);
      end if;
      F := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (F, Fd, Mode, 0, CName, Name_Len, Elem_Sz, Kind);
      Register_Open_Handle (F);
      return F;
   end Bin_Open_Kind;

   function Seq_Create
     (Cur_File : Long_Integer;
      Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer) return Long_Integer
   is
   begin
      Check_Not_Open (Cur_File);
      return Bin_Create_Kind (Mode, Name, Name_Len, Elem_Sz, KIND_SEQ);
   end Seq_Create;

   function Seq_Open
     (Cur_File : Long_Integer;
      Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer) return Long_Integer
   is
   begin
      Check_Not_Open (Cur_File);
      return Bin_Open_Kind (Mode, Name, Name_Len, Elem_Sz, KIND_SEQ);
   end Seq_Open;

   function Dir_Create
     (Cur_File : Long_Integer;
      Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer) return Long_Integer
   is
   begin
      Check_Not_Open (Cur_File);
      return Bin_Create_Kind (Mode, Name, Name_Len, Elem_Sz, KIND_DIR);
   end Dir_Create;

   function Dir_Open
     (Cur_File : Long_Integer;
      Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer) return Long_Integer
   is
   begin
      Check_Not_Open (Cur_File);
      return Bin_Open_Kind (Mode, Name, Name_Len, Elem_Sz, KIND_DIR);
   end Dir_Open;

   function Bin_Create (Mode : Integer; Name : Long_Integer; Name_Len : Integer; Elem_Sz : Long_Integer) return Long_Integer is
   begin
      return Bin_Create_Kind (Mode, Name, Name_Len, Elem_Sz, KIND_DIR);
   end Bin_Create;

   function Bin_Open (Mode : Integer; Name : Long_Integer; Name_Len : Integer; Elem_Sz : Long_Integer) return Long_Integer is
   begin
      return Bin_Open_Kind (Mode, Name, Name_Len, Elem_Sz, KIND_DIR);
   end Bin_Open;

   procedure Bin_Close (File : Long_Integer) is
   begin
      File_Close (File);
   end Bin_Close;

   procedure Bin_Delete (File : Long_Integer) is
   begin
      File_Delete (File);
   end Bin_Delete;

   procedure Check_Bin_Read_Mode (F : Long_Integer) is
      M : constant Integer := Ada_Pir_Load_I32 (F + OFF_MODE);
      K : constant Integer := Ada_Pir_Load_I32 (F + OFF_KIND);
   begin
      if K = KIND_SEQ then
         if M /= 0 then
            Ada_Pir_Raise_Id (EXC_MODE_ERROR);
         end if;
      else
         if M = 2 then
            Ada_Pir_Raise_Id (EXC_MODE_ERROR);
         end if;
      end if;
   end Check_Bin_Read_Mode;

   procedure Bin_Read (File : Long_Integer; Dst : Long_Integer; Elem_Sz : Long_Integer; At_Idx : Long_Integer) is
      F   : constant Long_Integer := Check_Open (File);
      Fd  : Integer;
      Pos : Long_Integer;
      N   : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      Check_Bin_Read_Mode (F);
      Fd := Ada_Pir_Load_I32 (F + OFF_FD);
      if At_Idx > 0 then
         Pos := Pir_Os_Fd_Seek (Fd, (At_Idx - 1) * Elem_Sz, PIR_SEEK_SET);
      end if;
      N := Pir_Os_Fd_Read (Fd, Dst, Elem_Sz);
      if N < Elem_Sz then
         Ada_Pir_Raise_Id (EXC_END_ERROR);
      end if;
   end Bin_Read;

   procedure Bin_Write (File : Long_Integer; Src : Long_Integer; Elem_Sz : Long_Integer; At_Idx : Long_Integer) is
      F   : constant Long_Integer := Check_Open (File);
      Fd  : Integer;
      Pos : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      if Ada_Pir_Load_I32 (F + OFF_MODE) = 0 then
         Ada_Pir_Raise_Id (EXC_MODE_ERROR);
      end if;
      Fd := Ada_Pir_Load_I32 (F + OFF_FD);
      if At_Idx > 0 then
         Pos := Pir_Os_Fd_Seek (Fd, (At_Idx - 1) * Elem_Sz, PIR_SEEK_SET);
      end if;
      Write_All (Fd, Src, Elem_Sz);
   end Bin_Write;

   function Bin_Eof (File : Long_Integer) return Integer is
      F   : constant Long_Integer := Check_Open (File);
      Fd  : Integer;
      Cur : Long_Integer;
      Sz  : Long_Integer;
   begin
      Check_Bin_Read_Mode (F);
      Fd  := Ada_Pir_Load_I32 (F + OFF_FD);
      Cur := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_CUR);
      Sz  := Pir_Os_Fd_Size (Fd);
      if Cur >= Sz then
         return 1;
      end if;
      return 0;
   end Bin_Eof;

   function Bin_Size (File : Long_Integer) return Long_Integer is
      F  : constant Long_Integer := Check_Open (File);
      Fd : Integer;
      Sz : Long_Integer;
      ES : Long_Integer;
   begin
      Fd := Ada_Pir_Load_I32 (F + OFF_FD);
      ES := Ada_Pir_Load_I64 (F + OFF_ELEM_SZ);
      if ES <= 0 then
         return 0;
      end if;
      Sz := Pir_Os_Fd_Size (Fd);
      return Sz / ES;
   end Bin_Size;

   function Bin_Index (File : Long_Integer) return Long_Integer is
      F   : constant Long_Integer := Check_Open (File);
      Fd  : Integer;
      Cur : Long_Integer;
      ES  : Long_Integer;
   begin
      Fd := Ada_Pir_Load_I32 (F + OFF_FD);
      ES := Ada_Pir_Load_I64 (F + OFF_ELEM_SZ);
      if ES <= 0 then
         return 1;
      end if;
      Cur := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_CUR);
      return (Cur / ES) + 1;
   end Bin_Index;

   procedure Bin_Set_Index (File : Long_Integer; Idx : Long_Integer) is
      F   : Long_Integer;
      Fd  : Integer;
      ES  : Long_Integer;
      Pos : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      if Idx < 1 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F   := Check_Open (File);
      Fd  := Ada_Pir_Load_I32 (F + OFF_FD);
      ES  := Ada_Pir_Load_I64 (F + OFF_ELEM_SZ);
      Pos := Pir_Os_Fd_Seek (Fd, (Idx - 1) * ES, PIR_SEEK_SET);
   end Bin_Set_Index;

   function Bin_Is_Open (File : Long_Integer) return Integer is
   begin
      return File_Is_Open (File);
   end Bin_Is_Open;

   procedure Bin_Reset (File : Long_Integer; Mode : Integer) is
      F        : constant Long_Integer := Check_Open (File);
      Old_Mode : Integer;
      New_Mode : Integer;
      Kind     : Integer;
      CName    : Long_Integer;
      Flags    : Integer;
      New_Fd   : Integer;
      Pos      : Long_Integer;
      R        : Integer;
      pragma Unreferenced (Pos, R);
   begin
      Old_Mode := Ada_Pir_Load_I32 (F + OFF_MODE);
      New_Mode := Old_Mode;
      if Mode >= 0 then
         New_Mode := Mode;
      end if;
      Kind  := Ada_Pir_Load_I32 (F + OFF_KIND);
      CName := Ada_Pir_Load_I64 (F + OFF_NAME_PTR);
      if Kind = KIND_SEQ then
         if CName /= 0 and then (New_Mode /= Old_Mode or else New_Mode = 1) then
            if New_Mode = 0 then
               Flags := PIR_O_RDONLY;
            elsif New_Mode = 2 then
               Flags := PIR_O_RDWR + PIR_O_APPEND;
            else
               Flags := PIR_O_RDWR + PIR_O_TRUNC;
            end if;
            New_Fd := Pir_Os_Fd_Open (CName, Flags, 420);
            if New_Fd >= 0 then
               R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (F + OFF_FD));
               Ada_Pir_Store_I32 (F + OFF_FD, New_Fd);
            end if;
         end if;
         if New_Mode = 2 then
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (F + OFF_FD), 0, PIR_SEEK_END);
         else
            Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (F + OFF_FD), 0, PIR_SEEK_SET);
         end if;
      else
         if New_Mode /= Old_Mode and then Old_Mode = 0 and then CName /= 0 then
            New_Fd := Pir_Os_Fd_Open (CName, PIR_O_RDWR, 420);
            if New_Fd >= 0 then
               R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (F + OFF_FD));
               Ada_Pir_Store_I32 (F + OFF_FD, New_Fd);
            end if;
         end if;
         Pos := Pir_Os_Fd_Seek (Ada_Pir_Load_I32 (F + OFF_FD), 0, PIR_SEEK_SET);
      end if;
      Ada_Pir_Store_I32 (F + OFF_MODE, New_Mode);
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
