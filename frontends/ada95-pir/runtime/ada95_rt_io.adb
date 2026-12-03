-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 I/O Runtime Implementation over PIR PAL + Ada95_Rt_Core.

with Ada95_Rt_Sys;  use Ada95_Rt_Sys;
with Ada95_Rt_Core; use Ada95_Rt_Core;

package body Ada95_Rt_IO is

   -- Text_IO / Binary_IO file struct (104 bytes):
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
   --   off 96: scratch   (i64, 1-byte I/O scratch slot avoiding per-byte alloc/free)

   FILE_REC_SIZE     : constant := 104;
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
   OFF_SCRATCH       : constant := 96;

   KIND_TEXT         : constant := 0;
   KIND_SEQ          : constant := 1;
   KIND_DIR          : constant := 2;

   OPEN_TBL_INIT_CAP : constant := 256;
   MAX_I64_IO        : constant := 9223372036854775807;

   Std_In_Rec      : Long_Integer := 0;
   Std_Out_Rec     : Long_Integer := 0;
   Std_Err_Rec     : Long_Integer := 0;
   Cur_In_Rec      : Long_Integer := 0;
   Cur_Out_Rec     : Long_Integer := 0;
   Cur_Err_Rec     : Long_Integer := 0;
   Closed_Slot_Ptr : Long_Integer := 0;

   Open_Tbl    : Long_Integer := 0;
   Open_Cap    : Long_Integer := 0;
   Open_Hi     : Long_Integer := 0;

   function Io_Lock return Long_Integer is
      Mtx : constant Long_Integer := Ada_Pir_Get_Rt_Mutex (RT_MTX_IO, 1);
   begin
      Pir_Os_Mutex_Lock (Mtx);
      return Mtx;
   end Io_Lock;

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

   procedure Ensure_Std_Files_Locked is
   begin
      if Std_Out_Rec /= 0 then
         return;
      end if;
      Open_Cap := OPEN_TBL_INIT_CAP;
      Open_Tbl := Alloc_Addr (Open_Cap * 8);
      Ada_Pir_Memset (Open_Tbl, 0, Open_Cap * 8);
      Open_Hi := 0;

      Closed_Slot_Ptr := Alloc_Addr (8);
      Ada_Pir_Store_I64 (Closed_Slot_Ptr, 0);

      Std_In_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_In_Rec, PIR_FD_STDIN, 0, 1, 0, 0, 0, KIND_TEXT);

      Std_Out_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_Out_Rec, PIR_FD_STDOUT, 1, 1, 0, 0, 0, KIND_TEXT);

      Std_Err_Rec := Alloc_Addr (FILE_REC_SIZE);
      Init_File_Rec (Std_Err_Rec, PIR_FD_STDERR, 1, 1, 0, 0, 0, KIND_TEXT);

      Cur_In_Rec  := Std_In_Rec;
      Cur_Out_Rec := Std_Out_Rec;
      Cur_Err_Rec := Std_Err_Rec;
   end Ensure_Std_Files_Locked;

   procedure Ensure_Std_Files is
      Mtx : Long_Integer;
   begin
      if Std_Out_Rec /= 0 then
         return;
      end if;
      Mtx := Io_Lock;
      Ensure_Std_Files_Locked;
      Pir_Os_Mutex_Unlock (Mtx);
   end Ensure_Std_Files;

   function Is_Valid_Open_Handle (F : Long_Integer) return Boolean is
      Mtx : constant Long_Integer := Io_Lock;
      I   : Long_Integer := 0;
   begin
      Ensure_Std_Files_Locked;
      if F = 0 then
         Pir_Os_Mutex_Unlock (Mtx);
         return False;
      end if;
      if F = Std_In_Rec or else F = Std_Out_Rec or else F = Std_Err_Rec then
         Pir_Os_Mutex_Unlock (Mtx);
         return True;
      end if;
      while I < Open_Hi loop
         if Ada_Pir_Load_I64 (Open_Tbl + I * 8) = F then
            Pir_Os_Mutex_Unlock (Mtx);
            return True;
         end if;
         I := I + 1;
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);
      return False;
   end Is_Valid_Open_Handle;

   procedure Register_Open_Handle (F : Long_Integer) is
      Mtx     : constant Long_Integer := Io_Lock;
      I       : Long_Integer := 0;
      New_Cap : Long_Integer;
      New_Tbl : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      while I < Open_Hi loop
         if Ada_Pir_Load_I64 (Open_Tbl + I * 8) = 0 then
            Ada_Pir_Store_I64 (Open_Tbl + I * 8, F);
            Pir_Os_Mutex_Unlock (Mtx);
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
      Pir_Os_Mutex_Unlock (Mtx);
   end Register_Open_Handle;

   procedure Unregister_Open_Handle (F : Long_Integer) is
      Mtx : constant Long_Integer := Io_Lock;
      I   : Long_Integer := 0;
   begin
      if Open_Tbl = 0 or else F = 0 then
         Pir_Os_Mutex_Unlock (Mtx);
         return;
      end if;
      while I < Open_Hi loop
         if Ada_Pir_Load_I64 (Open_Tbl + I * 8) = F then
            Ada_Pir_Store_I64 (Open_Tbl + I * 8, 0);
            while Open_Hi > 0 and then Ada_Pir_Load_I64 (Open_Tbl + (Open_Hi - 1) * 8) = 0 loop
               Open_Hi := Open_Hi - 1;
            end loop;
            Pir_Os_Mutex_Unlock (Mtx);
            return;
         end if;
         I := I + 1;
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);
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

   procedure Write_Raw_Byte (F : Long_Integer; C : Integer) is
   begin
      Ada_Pir_Store_U8 (F + OFF_SCRATCH, C);
      Write_All (Ada_Pir_Load_I32 (F + OFF_FD), F + OFF_SCRATCH, 1);
   end Write_Raw_Byte;

   function Read_Raw_Byte (F : Long_Integer) return Integer is
      N : constant Long_Integer := Pir_Os_Fd_Read (Ada_Pir_Load_I32 (F + OFF_FD), F + OFF_SCRATCH, 1);
   begin
      if N <= 0 then
         return -1;
      end if;
      return Ada_Pir_Load_U8 (F + OFF_SCRATCH);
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
      return Read_Raw_Byte (F);
   end Read_Byte;

   function Peek_Slot (F : Long_Integer; Off : Long_Integer) return Integer is
      C : Integer := Ada_Pir_Load_I32 (F + Off);
   begin
      if C >= 0 then
         return C;
      end if;
      C := Read_Raw_Byte (F);
      if C >= 0 then
         Ada_Pir_Store_I32 (F + Off, C);
      end if;
      return C;
   end Peek_Slot;

   function Peek_Byte (F : Long_Integer) return Integer is
   begin
      return Peek_Slot (F, OFF_PUSH1);
   end Peek_Byte;

   procedure New_Line (File : Long_Integer; Spacing : Integer) is
      F        : Long_Integer;
      PL       : Long_Integer;
      Cur_Line : Long_Integer;
   begin
      if Spacing < 1 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F  := Check_Open_Out (File);
      PL := Ada_Pir_Load_I64 (F + OFF_PAGE_LEN);
      for I in 1 .. Spacing loop
         Write_Raw_Byte (F, 10);
         Cur_Line := Ada_Pir_Load_I64 (F + OFF_LINE);
         if PL > 0 and then Cur_Line >= PL then
            Write_Raw_Byte (F, 12);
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
      Cur_Col : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_COL);
      Cur_Ln  : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_LINE);
   begin
      -- RM A.10.5(26): output line terminator before page terminator if
      -- current line is not terminated (Col > 1) or current page is terminated (Line = 1).
      if Cur_Col > 1 or else Cur_Ln = 1 then
         Write_Raw_Byte (F, 10);
      end if;
      Write_Raw_Byte (F, 12);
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
      Write_Raw_Byte (F, C);
      Update_Pos_Char (F, C);
   end Put_Char;

   procedure Wput_Char (File : Long_Integer; Ch : Integer) is
      F  : constant Long_Integer := Check_Open_Out (File);
      LL : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
      C  : Integer := Ch;
   begin
      if C < 0 then
         C := 0;
      elsif C > 65535 then
         C := C mod 65536;
      end if;
      if LL > 0 and then Ada_Pir_Load_I64 (F + OFF_COL) > LL then
         New_Line (F, 1);
      end if;
      if C < 128 then
         Write_Raw_Byte (F, C);
         Update_Pos_Char (F, C);
      elsif C < 2048 then
         Write_Raw_Byte (F, 192 + (C / 64));
         Write_Raw_Byte (F, 128 + (C mod 64));
         Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
      else
         Write_Raw_Byte (F, 224 + (C / 4096));
         Write_Raw_Byte (F, 128 + ((C / 64) mod 64));
         Write_Raw_Byte (F, 128 + (C mod 64));
         Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
      end if;
   end Wput_Char;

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

   function Wget_Char (File : Long_Integer) return Integer is
      F  : constant Long_Integer := Check_Open_In (File);
      B0 : Integer;
      B1 : Integer;
      B2 : Integer;
   begin
      loop
         B0 := Read_Byte (F);
         if B0 < 0 then
            Ada_Pir_Raise_Id (EXC_END_ERROR);
         end if;
         if B0 = 10 or else B0 = 12 or else B0 = 13 then
            Update_Pos_Char (F, B0);
         elsif B0 < 128 then
            Update_Pos_Char (F, B0);
            return B0;
         elsif B0 >= 192 and then B0 < 224 then
            B1 := Peek_Byte (F);
            if B1 >= 128 and then B1 < 192 then
               B1 := Read_Byte (F);
               Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
               return (B0 - 192) * 64 + (B1 - 128);
            end if;
            Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
            return B0;
         elsif B0 >= 224 and then B0 < 240 then
            B1 := Peek_Byte (F);
            B2 := Peek_Slot (F, OFF_PUSH2);
            if B1 >= 128 and then B1 < 192 and then B2 >= 128 and then B2 < 192 then
               B1 := Read_Byte (F);
               B2 := Read_Byte (F);
               Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
               return (B0 - 224) * 4096 + (B1 - 128) * 64 + (B2 - 128);
            end if;
            Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
            return B0;
         else
            Ada_Pir_Store_I64 (F + OFF_COL, Ada_Pir_Load_I64 (F + OFF_COL) + 1);
            return B0;
         end if;
      end loop;
   end Wget_Char;

   function Consume_Optional_Page_After_LF (F : Long_Integer) return Boolean is
      C2 : Integer := Peek_Byte (F);
   begin
      if C2 = 12 then
         C2 := Read_Byte (F);
         Update_Pos_Char (F, C2);
         return True;
      elsif C2 < 0 then
         Ada_Pir_Store_I64 (F + OFF_COL,  1);
         Ada_Pir_Store_I64 (F + OFF_LINE, 1);
         Ada_Pir_Store_I64 (F + OFF_PAGE, Ada_Pir_Load_I64 (F + OFF_PAGE) + 1);
         return True;
      end if;
      return False;
   end Consume_Optional_Page_After_LF;

   function Get_Line (File : Long_Integer; Buf : Long_Integer; Max_Len : Long_Integer) return Long_Integer is
      F : constant Long_Integer := Check_Open_In (File);
      N : Long_Integer := 0;
      C : Integer;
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
            if Consume_Optional_Page_After_LF (F) then
               null;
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
      F : Long_Integer;
      C : Integer;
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
         if Consume_Optional_Page_After_LF (F) then
            null;
         end if;
      end loop;
   end Skip_Line;

   procedure Skip_Page (File : Long_Integer) is
      F : constant Long_Integer := Check_Open_In (File);
      C : Integer;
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
         exit when C = 12;
         if C = 10 then
            exit when Consume_Optional_Page_After_LF (F);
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
         C2 := Peek_Slot (F, OFF_PUSH2);
         if C2 < 0 or else C2 = 12 then
            return 1;
         end if;
         return 0;
      end if;
      if C1 = 13 then
         C2 := Peek_Slot (F, OFF_PUSH2);
         if C2 < 0 or else C2 = 12 then
            return 1;
         elsif C2 = 10 then
            C3 := Peek_Slot (F, OFF_PUSH3);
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
         C2 := Peek_Slot (F, OFF_PUSH2);
         if C2 < 0 then
            return 1;
         end if;
         return 0;
      end if;
      if C1 = 10 then
         C2 := Peek_Slot (F, OFF_PUSH2);
         if C2 < 0 then
            return 1;
         end if;
         if C2 = 12 then
            C3 := Peek_Slot (F, OFF_PUSH3);
            if C3 < 0 then
               return 1;
            end if;
         end if;
         return 0;
      end if;
      if C1 = 13 then
         C2 := Peek_Slot (F, OFF_PUSH2);
         if C2 < 0 then
            return 1;
         end if;
         if C2 = 10 then
            C3 := Peek_Slot (F, OFF_PUSH3);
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

   procedure Put_Formatted_Bounded
     (F         : Long_Integer;
      Buf       : Long_Integer;
      Len       : Integer;
      Pad_Width : Integer)
   is
      Total_Len : Integer := Len;
      LL        : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_LINE_LEN);
   begin
      if Pad_Width > Total_Len then
         Total_Len := Pad_Width;
      end if;
      if LL > 0 then
         if Long_Integer (Total_Len) > LL then
            Free_Addr (Buf);
            Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
         end if;
         if Ada_Pir_Load_I64 (F + OFF_COL) + Long_Integer (Total_Len) - 1 > LL then
            New_Line (F, 1);
         end if;
      end if;
      if Pad_Width > Len then
         for K in 1 .. Pad_Width - Len loop
            Put_Char (F, 32);
         end loop;
      end if;
      Put_Str (F, Buf, Long_Integer (Len));
      Free_Addr (Buf);
   end Put_Formatted_Bounded;

   procedure Put_Int_Common
     (File        : Long_Integer;
      Val         : Long_Integer;
      Is_Unsigned : Boolean;
      Width       : Integer;
      Base        : Integer)
   is
      F   : Long_Integer;
      Buf : Long_Integer;
      Len : Integer;
   begin
      if Width < 0 or else Base < 2 or else Base > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F   := Check_Open_Out (File);
      Buf := Alloc_Addr (128);
      Len := Format_Int_Buf (Val, Is_Unsigned, Base, Buf);
      Put_Formatted_Bounded (F, Buf, Len, Width);
   end Put_Int_Common;

   procedure Put_Int (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer) is
   begin
      Put_Int_Common (File, Val, False, Width, Base);
   end Put_Int;

   procedure Put_Uint (File : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer) is
   begin
      Put_Int_Common (File, Val, True, Width, Base);
   end Put_Uint;

   procedure Emit_Buf_Byte (Buf : Long_Integer; Cap : Integer; Pos : in out Integer; B : Integer) is
   begin
      if Pos < Cap then
         Ada_Pir_Store_U8 (Buf + Long_Integer (Pos), B);
         Pos := Pos + 1;
      end if;
   end Emit_Buf_Byte;

   procedure Emit_Buf_Slice (Buf : Long_Integer; Cap : Integer; Pos : in out Integer; Src : Long_Integer; Len : Integer) is
      Copy_N : Integer := Len;
   begin
      if Copy_N <= 0 or else Pos >= Cap then
         return;
      end if;
      if Pos + Copy_N > Cap then
         Copy_N := Cap - Pos;
      end if;
      Ada_Pir_Memcpy (Buf + Long_Integer (Pos), Src, Long_Integer (Copy_N));
      Pos := Pos + Copy_N;
   end Emit_Buf_Slice;

   function Float_Buf_Cap (Fore : Integer; Aft : Integer; Exp : Integer) return Integer is
      Sz : Long_Integer := Long_Integer (Fore) + Long_Integer (Aft) + Long_Integer (Exp) + 64;
   begin
      if Sz < 256 then
         Sz := 256;
      end if;
      return Integer (Sz);
   end Float_Buf_Cap;

   function Format_Float_Buf
     (Val  : Long_Float;
      Fore : Integer;
      Aft  : Integer;
      Exp  : Integer;
      Buf  : Long_Integer;
      Cap  : Integer) return Integer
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
            Emit_Buf_Byte (Buf, Cap, Pos, 32);
         end loop;
         Emit_Buf_Slice (Buf, Cap, Pos, Tmp + Long_Integer (Off), TLen);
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
         Emit_Buf_Byte (Buf, Cap, Pos, 32);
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
         Emit_Buf_Slice (Buf, Cap, Pos, Tmp + Long_Integer (Off), TLen);
         Free_Addr (Tmp);
         return Pos;
      end if;
      -- Copy mantissa + 'E' + sign ('+' or '-')
      Emit_Buf_Slice (Buf, Cap, Pos, Tmp + Long_Integer (Off), E_Idx + 2);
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
         Emit_Buf_Byte (Buf, Cap, Pos, 48);
         Min_EDigs := Min_EDigs - 1;
      end loop;
      while EDLen > 0 loop
         Emit_Buf_Byte (Buf, Cap, Pos, EDigs (EDLen));
         EDLen := EDLen - 1;
      end loop;
      Free_Addr (Tmp);
      return Pos;
   end Format_Float_Buf;

   procedure Put_Float (File : Long_Integer; Val : Long_Float; Fore : Integer; Aft : Integer; Exp : Integer) is
      F   : Long_Integer;
      Cap : Integer;
      Buf : Long_Integer;
      Len : Integer;
   begin
      if Fore < 0 or else Aft < 0 or else Exp < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F   := Check_Open_Out (File);
      Cap := Float_Buf_Cap (Fore, Aft, Exp);
      Buf := Alloc_Addr (Long_Integer (Cap));
      Len := Format_Float_Buf (Val, Fore, Aft, Exp, Buf, Cap);
      Put_Formatted_Bounded (F, Buf, Len, 0);
   end Put_Float;

   procedure Copy_Right_Justified
     (Dst  : Long_Integer;
      Len  : Integer;
      Tmp  : Long_Integer;
      FLen : Integer)
   is
      Pad : Integer;
   begin
      if FLen > Len then
         Free_Addr (Tmp);
         Ada_Pir_Raise_Id (EXC_LAYOUT_ERROR);
      end if;
      Pad := Len - FLen;
      if Pad > 0 then
         Ada_Pir_Memset (Dst, 32, Long_Integer (Pad));
      end if;
      if FLen > 0 then
         Ada_Pir_Memcpy (Dst + Long_Integer (Pad), Tmp, Long_Integer (FLen));
      end if;
      Free_Addr (Tmp);
   end Copy_Right_Justified;

   procedure Put_Int_Str_Common
     (Buf         : Long_Integer;
      Len         : Integer;
      Val         : Long_Integer;
      Is_Unsigned : Boolean;
      Base        : Integer)
   is
      Tmp  : Long_Integer;
      FLen : Integer;
   begin
      if Base < 2 or else Base > 16 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Tmp  := Alloc_Addr (128);
      FLen := Format_Int_Buf (Val, Is_Unsigned, Base, Tmp);
      Copy_Right_Justified (Buf, Len, Tmp, FLen);
   end Put_Int_Str_Common;

   procedure Put_Int_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer) is
   begin
      Put_Int_Str_Common (Buf, Len, Val, False, Base);
   end Put_Int_Str;

   procedure Put_Uint_Str (Buf : Long_Integer; Len : Integer; Val : Long_Integer; Base : Integer) is
   begin
      Put_Int_Str_Common (Buf, Len, Val, True, Base);
   end Put_Uint_Str;

   procedure Put_Float_Str (Buf : Long_Integer; Len : Integer; Val : Long_Float; Aft : Integer; Exp : Integer) is
      Cap  : Integer;
      Tmp  : Long_Integer;
      FLen : Integer;
   begin
      if Aft < 0 or else Exp < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      Cap  := Float_Buf_Cap (1, Aft, Exp);
      Tmp  := Alloc_Addr (Long_Integer (Cap));
      FLen := Format_Float_Buf (Val, 1, Aft, Exp, Tmp, Cap);
      Copy_Right_Justified (Buf, Len, Tmp, FLen);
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

   procedure Skip_Buf_WS (Buf : Long_Integer; Len : Integer; I : in out Integer) is
      Ch : Integer;
   begin
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         exit when Ch /= 32 and then Ch /= 9;
         I := I + 1;
      end loop;
   end Skip_Buf_WS;

   procedure Check_Trailing_WS
     (Buf         : Long_Integer;
      Len         : Integer;
      I           : in out Integer;
      Require_All : Boolean;
      Free_On_Err : Boolean)
   is
   begin
      if Require_All then
         Skip_Buf_WS (Buf, Len, I);
         if I < Len then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
      end if;
   end Check_Trailing_WS;

   procedure Parse_Exp_Part
     (Buf         : Long_Integer;
      Len         : Integer;
      I           : in out Integer;
      Allow_Neg   : Boolean;
      Max_Cap     : Integer;
      Free_On_Err : Boolean;
      Has_Exp     : out Boolean;
      Exp_Neg     : out Boolean;
      Exp_Val     : out Integer)
   is
      Save_I : Integer;
      Ch     : Integer;
      Got    : Boolean := False;
   begin
      Has_Exp := False;
      Exp_Neg := False;
      Exp_Val := 0;
      if I >= Len then
         return;
      end if;
      Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
      if Ch /= 69 and then Ch /= 101 then
         return;
      end if;
      Save_I := I;
      I := I + 1;
      if I < Len then
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         if Ch = 45 then
            if not Allow_Neg then
               Raise_Data_Err (Buf, Free_On_Err);
            end if;
            Exp_Neg := True;
            I := I + 1;
         elsif Ch = 43 then
            I := I + 1;
         end if;
      end if;
      while I < Len loop
         Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
         if Is_Dec_Digit (Ch) then
            Got := True;
            if Exp_Val < Max_Cap then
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
         Exp_Neg := False;
         Exp_Val := 0;
      else
         Has_Exp := True;
      end if;
   end Parse_Exp_Part;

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
      Has_Exp  : Boolean := False;
      Exp_Neg  : Boolean := False;
      Exp_Val  : Integer := 0;
      K        : Integer;
      Res      : Long_Integer;
   begin
      Skip_Buf_WS (Buf, Len, I);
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
      Parse_Exp_Part (Buf, Len, I, False, 1000, Free_On_Err, Has_Exp, Exp_Neg, Exp_Val);
      if Has_Exp and then Acc /= 0 then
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

      Check_Trailing_WS (Buf, Len, I, Require_All, Free_On_Err);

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
      End_I     : Integer;
      Ch        : Integer;
      Neg       : Boolean := False;
      Got       : Boolean := False;
      Saw_Dot   : Boolean := False;
      Got_Fr    : Boolean := False;
      Base_Val  : Integer := 0;
      Delim     : Integer;
      Dig       : Integer;
      Got_Int_B : Boolean;
      Got_Fr_B  : Boolean;
      Prev_U    : Boolean;
      Base_F    : Long_Float;
      Scale     : Long_Float;
      Has_Exp   : Boolean := False;
      Exp_Val   : Integer := 0;
      Exp_Neg   : Boolean := False;
      Rem_E     : Integer;
      Step      : Integer;
      Res       : Long_Float;
   begin
      Skip_Buf_WS (Buf, Len, I);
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
      -- RM 2.4.1(2), A.10.9(13): must have at least one digit before '.' or '#'
      if not Got then
         Raise_Data_Err (Buf, Free_On_Err);
      end if;

      -- RM A.10.9(13), 2.4.2, J.2(4): Based real literal <base>#<int>[.<frac>]#[e[+-]<exp>]
      -- (or with alternate ':' delimiter).
      if I < Len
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

         Parse_Exp_Part (Buf, Len, I, True, 10000, Free_On_Err, Has_Exp, Exp_Neg, Exp_Val);
         End_I := I;
         Check_Trailing_WS (Buf, Len, I, Require_All, Free_On_Err);

         if Exp_Neg then
            Exp_Val := -Exp_Val;
         end if;
         if Res /= 0.0 and then Exp_Val /= 0 then
            Rem_E := Exp_Val;
            while Rem_E /= 0 loop
               if Rem_E > 200 then
                  Step := 200;
               elsif Rem_E < -200 then
                  Step := -200;
               else
                  Step := Rem_E;
               end if;
               if Step > 0 then
                  Res := Res * Ada95_Rt_Core.Fpow_F64 (Base_F, Step);
               else
                  Res := Res / Ada95_Rt_Core.Fpow_F64 (Base_F, -Step);
               end if;
               Rem_E := Rem_E - Step;
               exit when Res = 0.0 or else not (Res = Res and then (Res - Res) = 0.0);
            end loop;
         end if;
         if not (Res = Res and then (Res - Res) = 0.0) then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
         if Neg then
            Res := -Res;
         end if;
         if Last_Out /= 0 then
            Ada_Pir_Store_I32 (Last_Out, End_I);
         end if;
         return Res;
      end if;

      -- Decimal real literal: must have digits after '.' if '.' is present
      if I < Len and then Ada_Pir_Load_U8 (Buf + Long_Integer (I)) = 46 then
         Saw_Dot := True;
         I := I + 1;
         while I < Len loop
            Ch := Ada_Pir_Load_U8 (Buf + Long_Integer (I));
            if Is_Dec_Digit (Ch) then
               Got_Fr := True;
               I := I + 1;
            elsif Ch = 95 and then Got_Fr and then I + 1 < Len
              and then Is_Dec_Digit (Ada_Pir_Load_U8 (Buf + Long_Integer (I + 1)))
            then
               I := I + 1;
            else
               exit;
            end if;
         end loop;
         if not Got_Fr then
            Raise_Data_Err (Buf, Free_On_Err);
         end if;
      end if;
      pragma Unreferenced (Saw_Dot);
      Parse_Exp_Part (Buf, Len, I, True, 10000, Free_On_Err, Has_Exp, Exp_Neg, Exp_Val);
      End_I := I;
      Check_Trailing_WS (Buf, Len, I, Require_All, Free_On_Err);
      begin
         Res := Val_F64_Addr (Buf + Long_Integer (Start), End_I - Start);
      exception
         when others =>
            Raise_Data_Err (Buf, Free_On_Err);
      end;
      if Last_Out /= 0 then
         Ada_Pir_Store_I32 (Last_Out, End_I);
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

   procedure Consume_And_Store
     (F   : Long_Integer;
      Buf : in out Long_Integer;
      Cap : in out Integer;
      N   : in out Integer)
   is
      C       : constant Integer := Read_Byte (F);
      New_Cap : Integer;
      New_Buf : Long_Integer;
   begin
      Update_Pos_Char (F, C);
      if N >= Cap - 1 then
         New_Cap := Cap * 2;
         New_Buf := Alloc_Addr (Long_Integer (New_Cap));
         if N > 0 then
            Ada_Pir_Memcpy (New_Buf, Buf, Long_Integer (N));
         end if;
         Free_Addr (Buf);
         Buf := New_Buf;
         Cap := New_Cap;
      end if;
      Ada_Pir_Store_U8 (Buf + Long_Integer (N), C);
      N := N + 1;
   end Consume_And_Store;

   function Read_Fixed_Width_Field
     (F     : Long_Integer;
      Buf   : Long_Integer;
      Width : Integer) return Integer
   is
      N : Integer := 0;
      C : Integer := Peek_Byte (F);
   begin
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
      return N;
   end Read_Fixed_Width_Field;

   procedure Skip_Leading_Text_WS (F : Long_Integer; Buf : Long_Integer) is
      C : Integer;
   begin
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
   end Skip_Leading_Text_WS;

   procedure Read_Numeral
     (F        : Long_Integer;
      Buf      : in out Long_Integer;
      Cap      : in out Integer;
      N        : in out Integer;
      Extended : Boolean;
      Got      : out Boolean;
      Prev_U   : out Boolean)
   is
      C     : Integer;
      Is_Ok : Boolean;
   begin
      Got    := False;
      Prev_U := False;
      loop
         C := Peek_Byte (F);
         if Extended then
            Is_Ok := Ext_Digit_Val (C) >= 0;
         else
            Is_Ok := Is_Dec_Digit (C);
         end if;
         if Is_Ok then
            Consume_And_Store (F, Buf, Cap, N);
            Got    := True;
            Prev_U := False;
         elsif C = 95 and then Got and then not Prev_U then
            Consume_And_Store (F, Buf, Cap, N);
            Prev_U := True;
         else
            exit;
         end if;
      end loop;
   end Read_Numeral;

   procedure Read_Optional_Exponent
     (F   : Long_Integer;
      Buf : in out Long_Integer;
      Cap : in out Integer;
      N   : in out Integer)
   is
      C      : Integer := Peek_Byte (F);
      Got_E  : Boolean;
      Prev_U : Boolean;
      pragma Unreferenced (Got_E, Prev_U);
   begin
      if C = 69 or else C = 101 then
         Consume_And_Store (F, Buf, Cap, N);
         C := Peek_Byte (F);
         if C = 43 or else C = 45 then
            Consume_And_Store (F, Buf, Cap, N);
         end if;
         Read_Numeral (F, Buf, Cap, N, False, Got_E, Prev_U);
      end if;
   end Read_Optional_Exponent;

   procedure Scan_Num_Token
     (File       : Long_Integer;
      Width      : Integer;
      Allow_Frac : Boolean;
      Buf        : out Long_Integer;
      N          : out Integer)
   is
      F            : Long_Integer;
      Cap          : Integer := 256;
      C            : Integer;
      Delim        : Integer;
      Got          : Boolean := False;
      Got_B        : Boolean := False;
      Got_Fr       : Boolean := False;
      Prev_U       : Boolean := False;
      Saw_Based    : Boolean := False;
      Closed_Based : Boolean := False;
      Can_Exp      : Boolean := True;
   begin
      if Width < 0 then
         Ada_Pir_Raise_Id (EXC_CONSTRAINT_ERROR);
      end if;
      F := Check_Open_In (File);
      if Width > Cap then
         Cap := Width;
      end if;
      Buf := Alloc_Addr (Long_Integer (Cap));
      N   := 0;

      if Width > 0 then
         N := Read_Fixed_Width_Field (F, Buf, Width);
         return;
      end if;

      Skip_Leading_Text_WS (F, Buf);

      C := Peek_Byte (F);
      if C = 43 or else C = 45 then
         Consume_And_Store (F, Buf, Cap, N);
      end if;

      Read_Numeral (F, Buf, Cap, N, False, Got, Prev_U);

      if Got and then not Prev_U then
         C := Peek_Byte (F);
         if C = 35 or else C = 58 then
            Saw_Based := True;
            Delim     := C;
            Consume_And_Store (F, Buf, Cap, N);
            Read_Numeral (F, Buf, Cap, N, True, Got_B, Prev_U);
            if Allow_Frac and then Got_B and then not Prev_U and then Peek_Byte (F) = 46 then
               Consume_And_Store (F, Buf, Cap, N);
               Read_Numeral (F, Buf, Cap, N, True, Got_B, Prev_U);
            end if;
            if Got_B and then not Prev_U and then Peek_Byte (F) = Delim then
               Consume_And_Store (F, Buf, Cap, N);
               Closed_Based := True;
            end if;
         elsif Allow_Frac and then C = 46 then
            Consume_And_Store (F, Buf, Cap, N);
            Read_Numeral (F, Buf, Cap, N, False, Got_Fr, Prev_U);
            if not Got_Fr then
               Can_Exp := False;
            end if;
         end if;
      end if;

      if Got and then not Prev_U and then Can_Exp and then (not Saw_Based or else Closed_Based) then
         Read_Optional_Exponent (F, Buf, Cap, N);
      end if;
   end Scan_Num_Token;

   function Get_Int (File : Long_Integer; Width : Integer) return Long_Integer is
      Buf : Long_Integer;
      N   : Integer;
      Res : Long_Integer;
   begin
      Scan_Num_Token (File, Width, False, Buf, N);
      Res := Parse_Int_IO
        (Buf, N, Require_All => True, End_Err_On_Empty => False, Last_Out => 0, Free_On_Err => True);
      Free_Addr (Buf);
      return Res;
   end Get_Int;

   function Get_Float (File : Long_Integer; Width : Integer) return Long_Float is
      Buf : Long_Integer;
      N   : Integer;
      Res : Long_Float;
   begin
      Scan_Num_Token (File, Width, True, Buf, N);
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

   function Mode_To_Open_Flags (Kind : Integer; Mode : Integer; For_Create : Boolean) return Integer is
   begin
      if For_Create then
         if Kind = KIND_TEXT and then Mode = 2 then
            return PIR_O_RDWR + PIR_O_CREAT + PIR_O_APPEND;
         elsif Kind = KIND_SEQ and then Mode = 2 then
            -- Stream_IO/Sequential_IO Append_File seeks to EOF; omit O_APPEND so Set_Index works (RM A.12.1(29-31))
            return PIR_O_RDWR + PIR_O_CREAT;
         end if;
         return PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC;
      end if;
      if Mode = 0 then
         return PIR_O_RDONLY;
      elsif Kind = KIND_TEXT then
         if Mode = 2 then
            return PIR_O_WRONLY + PIR_O_APPEND;
         end if;
         return PIR_O_WRONLY + PIR_O_TRUNC;
      elsif Kind = KIND_SEQ then
         if Mode = 2 then
            return PIR_O_RDWR;
         end if;
         return PIR_O_RDWR + PIR_O_TRUNC;
      end if;
      return PIR_O_RDWR;
   end Mode_To_Open_Flags;

   function Create_File_Common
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
         Flags := Mode_To_Open_Flags (Kind, Mode, True);
         Fd := Pir_Os_Fd_Open (CName, Flags, 420); -- 0644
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
   end Create_File_Common;

   function Open_File_Common
     (Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer;
      Kind     : Integer) return Long_Integer
   is
      CName : Long_Integer;
      Flags : Integer;
      Fd    : Integer;
      Pos   : Long_Integer;
      F     : Long_Integer;
      pragma Unreferenced (Pos);
   begin
      Ensure_Std_Files;
      CName := Make_Cstr (Name, Name_Len);
      Flags := Mode_To_Open_Flags (Kind, Mode, False);
      Fd := Pir_Os_Fd_Open (CName, Flags, 420);
      if Fd < 0 and then Kind = KIND_SEQ and then Mode = 2 then
         Fd := Pir_Os_Fd_Open (CName, PIR_O_WRONLY, 420);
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
   end Open_File_Common;

   function File_Create (Mode : Integer; Name : Long_Integer; Name_Len : Integer) return Long_Integer is
   begin
      return Create_File_Common (Mode, Name, Name_Len, 0, KIND_TEXT);
   end File_Create;

   function File_Open (Mode : Integer; Name : Long_Integer; Name_Len : Integer) return Long_Integer is
   begin
      return Open_File_Common (Mode, Name, Name_Len, 0, KIND_TEXT);
   end File_Open;

   procedure Clear_Default_File_Refs (F : Long_Integer) is
      Mtx : constant Long_Integer := Io_Lock;
   begin
      if Cur_In_Rec = F then
         Cur_In_Rec := 0;
      end if;
      if Cur_Out_Rec = F then
         Cur_Out_Rec := 0;
      end if;
      if Cur_Err_Rec = F then
         Cur_Err_Rec := 0;
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
   end Clear_Default_File_Refs;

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
               Write_Raw_Byte (F, 10);
            end if;
         end if;
         Unregister_Open_Handle (F);
         Clear_Default_File_Refs (F);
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
      Clear_Default_File_Refs (F);
      R := Pir_Os_Fd_Close (Ada_Pir_Load_I32 (F + OFF_FD));
      if CName /= 0 then
         R := Pir_Os_Path_Unlink (CName);
         Free_Addr (CName);
      end if;
      Free_Addr (F);
   end File_Delete;

   procedure File_Reset (File : Long_Integer; Mode : Integer) is
      F        : constant Long_Integer := Check_Open (File);
      Mtx      : Long_Integer;
      Old_Mode : Integer;
      New_Mode : Integer;
      Bad_Def  : Boolean := False;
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
      Mtx := Io_Lock;
      if (F = Cur_In_Rec and then New_Mode /= 0)
        or else ((F = Cur_Out_Rec or else F = Cur_Err_Rec) and then New_Mode = 0)
      then
         Bad_Def := True;
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
      if Bad_Def then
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
            Write_Raw_Byte (F, 10);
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

   function Std_Input return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Std_In_Rec;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Std_Input;

   function Std_Output return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Std_Out_Rec;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Std_Output;

   function Std_Error return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Std_Err_Rec;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Std_Error;

   function Cur_Input return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Cur_In_Rec;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Cur_Input;

   function Cur_Output return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Cur_Out_Rec;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Cur_Output;

   function Cur_Error return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Cur_Err_Rec;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Cur_Error;

   function Std_Input_Access  return Long_Integer is begin return Std_Input  + OFF_SELF; end Std_Input_Access;
   function Std_Output_Access return Long_Integer is begin return Std_Output + OFF_SELF; end Std_Output_Access;
   function Std_Error_Access  return Long_Integer is begin return Std_Error  + OFF_SELF; end Std_Error_Access;

   function Cur_Access_Or_Closed (Rec : Long_Integer) return Long_Integer is
   begin
      if Rec = 0 then
         return Closed_Slot_Ptr;
      end if;
      return Rec + OFF_SELF;
   end Cur_Access_Or_Closed;

   function Cur_Input_Access return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Cur_Access_Or_Closed (Cur_In_Rec);
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Cur_Input_Access;

   function Cur_Output_Access return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Cur_Access_Or_Closed (Cur_Out_Rec);
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Cur_Output_Access;

   function Cur_Error_Access return Long_Integer is
      Mtx : constant Long_Integer := Io_Lock;
      Res : Long_Integer;
   begin
      Ensure_Std_Files_Locked;
      Res := Cur_Access_Or_Closed (Cur_Err_Rec);
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Cur_Error_Access;

   procedure Set_Input (File : Long_Integer) is
      F   : constant Long_Integer := Check_Open_In (File);
      Mtx : constant Long_Integer := Io_Lock;
   begin
      Cur_In_Rec := F;
      Pir_Os_Mutex_Unlock (Mtx);
   end Set_Input;

   procedure Set_Output (File : Long_Integer) is
      F   : constant Long_Integer := Check_Open_Out (File);
      Mtx : constant Long_Integer := Io_Lock;
   begin
      Cur_Out_Rec := F;
      Pir_Os_Mutex_Unlock (Mtx);
   end Set_Output;

   procedure Set_Error (File : Long_Integer) is
      F   : constant Long_Integer := Check_Open_Out (File);
      Mtx : constant Long_Integer := Io_Lock;
   begin
      Cur_Err_Rec := F;
      Pir_Os_Mutex_Unlock (Mtx);
   end Set_Error;

   procedure Check_Not_Open (File : Long_Integer) is
   begin
      if Is_Valid_Open_Handle (File) then
         Ada_Pir_Raise_Id (EXC_STATUS_ERROR);
      end if;
   end Check_Not_Open;

   -- Binary I/O (Sequential_IO & Direct_IO)
   function Seq_Create
     (Cur_File : Long_Integer;
      Mode     : Integer;
      Name     : Long_Integer;
      Name_Len : Integer;
      Elem_Sz  : Long_Integer) return Long_Integer
   is
   begin
      Check_Not_Open (Cur_File);
      return Create_File_Common (Mode, Name, Name_Len, Elem_Sz, KIND_SEQ);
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
      return Open_File_Common (Mode, Name, Name_Len, Elem_Sz, KIND_SEQ);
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
      return Create_File_Common (Mode, Name, Name_Len, Elem_Sz, KIND_DIR);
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
      return Open_File_Common (Mode, Name, Name_Len, Elem_Sz, KIND_DIR);
   end Dir_Open;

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
            Flags := Mode_To_Open_Flags (KIND_SEQ, New_Mode, False);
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

   -- RM A.12.1(24-25): Ada.Streams.Stream_IO.Set_Mode changes mode without
   -- truncating the file and preserves current position (or seeks to end for Append_File).
   procedure Sio_Set_Mode (File : Long_Integer; Mode : Integer) is
      F         : constant Long_Integer := Check_Open (File);
      Fd        : constant Integer      := Ada_Pir_Load_I32 (F + OFF_FD);
      CName     : constant Long_Integer := Ada_Pir_Load_I64 (F + OFF_NAME_PTR);
      Saved_Pos : Long_Integer;
      Flags     : Integer;
      New_Fd    : Integer;
      Pos       : Long_Integer;
      R         : Integer;
      pragma Unreferenced (Pos, R);
   begin
      if CName = 0 then
         Ada_Pir_Raise_Id (EXC_USE_ERROR);
      end if;
      Saved_Pos := Pir_Os_Fd_Seek (Fd, 0, PIR_SEEK_CUR);
      if Saved_Pos < 0 then
         Saved_Pos := 0;
      end if;
      if Mode = 0 then
         Flags := PIR_O_RDONLY;
      else
         -- Omit PIR_O_APPEND for Append_File (Mode=2) so Set_Index + Write obeys RM A.12.1(29-31)
         Flags := PIR_O_RDWR;
      end if;
      New_Fd := Pir_Os_Fd_Open (CName, Flags, 420);
      if New_Fd < 0 and then Mode /= 0 then
         New_Fd := Pir_Os_Fd_Open (CName, PIR_O_WRONLY, 420);
      end if;
      if New_Fd < 0 then
         Ada_Pir_Raise_Id (EXC_USE_ERROR);
      end if;
      R := Pir_Os_Fd_Close (Fd);
      Ada_Pir_Store_I32 (F + OFF_FD, New_Fd);
      if Mode = 2 then
         Pos := Pir_Os_Fd_Seek (New_Fd, 0, PIR_SEEK_END);
      else
         Pos := Pir_Os_Fd_Seek (New_Fd, Saved_Pos, PIR_SEEK_SET);
      end if;
      Ada_Pir_Store_I32 (F + OFF_MODE, Mode);
   end Sio_Set_Mode;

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
