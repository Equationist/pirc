-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Pure Ada 83 Chapter 14 Input-Output Runtime (replaces ada_io.c).
-- Implements Text_IO, Sequential_IO, Direct_IO, and Low_Level_IO
-- on top of the shared PIR PAL (Ada_Rt_Sys), Ada_Rt_Core, and Ada_Rt_Flt.

with Ada_Rt_Sys;  use Ada_Rt_Sys;
with Ada_Rt_Core;
with Ada_Rt_Flt;

package body Ada_Rt_Io is

   ADA_MAX_FILES : constant := 256;
   ADA_PATH_CAP  : constant := 1024;
   ADA_FORM_CAP  : constant := 256;
   RBUF_CAP      : constant := 1024;
   WBUF_CAP      : constant := 4096;
   EOF_CHAR      : constant := -1;

   ADA_FK_NONE : constant := 0;
   ADA_FK_TEXT : constant := 1;
   ADA_FK_SEQ  : constant := 2;
   ADA_FK_DIR  : constant := 3;

   LEX_K_I64   : constant := 0;
   LEX_K_F64   : constant := 1;
   LEX_K_FIX64 : constant := 2;

   type Path_Buf is array (Integer range 0 .. ADA_PATH_CAP - 1) of Character;
   type Form_Buf is array (Integer range 0 .. ADA_FORM_CAP - 1) of Character;
   type Read_Buf is array (Integer range 0 .. RBUF_CAP - 1) of Character;
   type Write_Buf is array (Integer range 0 .. WBUF_CAP - 1) of Character;
   type Pb_Stack is array (Integer range 0 .. 7) of Integer;

   type Ada_File is record
      Kind        : Integer;
      Is_Open     : Integer;
      Is_Std      : Integer;
      Is_Temp     : Integer;
      Mode        : Integer;
      Gen         : Integer;
      Fd          : Integer;
      Name        : Path_Buf;
      Form        : Form_Buf;
      -- Text_IO layout state
      Line_Len    : Integer;
      Page_Len    : Integer;
      Col         : Long_Integer;
      Line        : Long_Integer;
      Page        : Long_Integer;
      Last_Was_Nl : Integer;
      Last_Was_Ff : Integer;
      Wrote_Any   : Integer;
      Pb          : Pb_Stack;
      Pb_Len      : Integer;
      -- Buffered I/O
      Rbuf        : Read_Buf;
      Rbuf_Pos    : Integer;
      Rbuf_Len    : Integer;
      Wbuf        : Write_Buf;
      Wbuf_Len    : Integer;
      -- Direct_IO / Sequential_IO state
      Dir_Index   : Long_Integer;
      Dir_Size    : Long_Integer;
      Elem_Sz     : Long_Integer;
   end record;

   type File_Table is array (Integer range 0 .. ADA_MAX_FILES - 1) of Ada_File;
   type Mtx_Table  is array (Integer range 0 .. ADA_MAX_FILES - 1) of Long_Integer;

   type Lex_Src is record
      Slot : Integer;      -- > 0 for file mode, 0 for string mode
      Str  : Long_Integer; -- non-zero for string mode
      Pos  : Integer;
      Len  : Integer;
   end record;

   -- Zero-initialized in .bss; lazily initialized via 3-state CAS in Io_Init
   G_Files        : File_Table;
   G_File_Mtx     : Mtx_Table;
   G_Io_Table_Mtx : Long_Integer := 0;
   G_Next_Gen     : Integer := 0;
   G_Io_Init      : Integer := 0;
   G_Cur_Input    : Integer := 0;
   G_Cur_Output   : Integer := 0;

   -- =========================================================================
   -- Unwind-Safe Raise & Handle Helpers
   -- =========================================================================

   procedure Io_Raise (Exc_Id : Integer) is
      Mtx   : constant Long_Integer := Ada_Pir_Tls_Get (TLS_IO_HELD_MTX);
      Depth : Long_Integer := Ada_Pir_Tls_Get (TLS_IO_HELD_DEPTH);
   begin
      while Depth > 0 and then Mtx /= 0 loop
         Depth := Depth - 1;
         Ada_Pir_Tls_Set (TLS_IO_HELD_DEPTH, Depth);
         Pir_Os_Mutex_Unlock (Mtx);
      end loop;
      Ada_Pir_Tls_Set (TLS_IO_HELD_MTX, 0);
      Ada_Pir_Tls_Set (TLS_IO_HELD_DEPTH, 0);
      Ada_Pir_Raise_Id (Exc_Id);
   end Io_Raise;

   procedure Raise_Data_Error is
   begin
      Io_Raise (EXC_DATA_ERROR);
   end Raise_Data_Error;

   function Make_Handle (Slot : Integer; Gen : Integer) return Integer is
      G_Masked : constant Long_Integer := Ada_Pir_And64 (Long_Integer (Gen), 16#7F_FFFF#);
      S_Masked : constant Long_Integer := Ada_Pir_And64 (Long_Integer (Slot), 255);
   begin
      return Integer (Ada_Pir_Or64 (Ada_Pir_Shl64 (G_Masked, 8), S_Masked));
   end Make_Handle;

   function Handle_Slot (H : Integer) return Integer is
   begin
      return Integer (Ada_Pir_And64 (Long_Integer (H), 255));
   end Handle_Slot;

   function Handle_Gen (H : Integer) return Integer is
   begin
      return Integer (Ada_Pir_And64 (Ada_Pir_Shr64 (Long_Integer (H), 8), 16#7F_FFFF#));
   end Handle_Gen;

   -- =========================================================================
   -- Buffered FD I/O Helpers
   -- =========================================================================

   procedure Io_Flush_Write (Slot : Integer) is
      N   : Integer;
      Off : Long_Integer := 0;
      Rem_B : Long_Integer;
      W   : Long_Integer;
   begin
      N := G_Files (Slot).Wbuf_Len;
      if N > 0 and then G_Files (Slot).Fd >= 0 then
         Rem_B := Long_Integer (N);
         while Rem_B > 0 loop
            W := Pir_Os_Fd_Write
              (G_Files (Slot).Fd,
               Long_Integer (G_Files (Slot).Wbuf (0)'Address) + Off,
               Rem_B);
            if W <= 0 then
               G_Files (Slot).Wbuf_Len := 0;
               Io_Raise (EXC_DEVICE_ERROR);
            end if;
            Off   := Off + W;
            Rem_B := Rem_B - W;
         end loop;
         G_Files (Slot).Wbuf_Len := 0;
      end if;
   end Io_Flush_Write;

   procedure Io_Discard_Read (Slot : Integer) is
   begin
      G_Files (Slot).Rbuf_Pos := 0;
      G_Files (Slot).Rbuf_Len := 0;
      G_Files (Slot).Pb_Len   := 0;
   end Io_Discard_Read;

   procedure Tio_Putc (Slot : Integer; C : Integer) is
      Idx : Integer := G_Files (Slot).Wbuf_Len;
   begin
      if Idx >= WBUF_CAP then
         Io_Flush_Write (Slot);
         Idx := 0;
      end if;
      G_Files (Slot).Wbuf (Idx) := Character'Val (Integer (Ada_Pir_And64 (Long_Integer (C), 255)));
      G_Files (Slot).Wbuf_Len   := Idx + 1;
      if G_Files (Slot).Wbuf_Len >= WBUF_CAP or else (G_Files (Slot).Is_Std /= 0 and then C = 10) then
         Io_Flush_Write (Slot);
      end if;
   end Tio_Putc;

   function Tio_Getc (Slot : Integer) return Integer is
      Ch : Character := ASCII.NUL;
      N  : Long_Integer;
   begin
      if G_Files (Slot).Pb_Len > 0 then
         G_Files (Slot).Pb_Len := G_Files (Slot).Pb_Len - 1;
         return G_Files (Slot).Pb (G_Files (Slot).Pb_Len);
      end if;
      if G_Files (Slot).Fd < 0 then
         return EOF_CHAR;
      end if;
      if G_Files (Slot).Is_Std /= 0 then
         N := Pir_Os_Fd_Read (G_Files (Slot).Fd, Long_Integer (Ch'Address), 1);
         if N < 0 then
            Io_Raise (EXC_DEVICE_ERROR);
         elsif N = 0 then
            return EOF_CHAR;
         end if;
         return Character'Pos (Ch);
      end if;
      if G_Files (Slot).Rbuf_Pos >= G_Files (Slot).Rbuf_Len then
         N := Pir_Os_Fd_Read
           (G_Files (Slot).Fd,
            Long_Integer (G_Files (Slot).Rbuf (0)'Address),
            RBUF_CAP);
         if N <= 0 then
            G_Files (Slot).Rbuf_Pos := 0;
            G_Files (Slot).Rbuf_Len := 0;
            if N < 0 then
               Io_Raise (EXC_DEVICE_ERROR);
            end if;
            return EOF_CHAR;
         end if;
         G_Files (Slot).Rbuf_Pos := 0;
         G_Files (Slot).Rbuf_Len := Integer (N);
      end if;
      Ch := G_Files (Slot).Rbuf (G_Files (Slot).Rbuf_Pos);
      G_Files (Slot).Rbuf_Pos := G_Files (Slot).Rbuf_Pos + 1;
      return Character'Pos (Ch);
   end Tio_Getc;

   procedure Tio_Ungetc (Slot : Integer; C : Integer) is
   begin
      if C = EOF_CHAR then
         return;
      end if;
      if G_Files (Slot).Pb_Len < 8 then
         G_Files (Slot).Pb (G_Files (Slot).Pb_Len) := C;
         G_Files (Slot).Pb_Len := G_Files (Slot).Pb_Len + 1;
      end if;
   end Tio_Ungetc;

   function Tio_Peek (Slot : Integer) return Integer is
      C : constant Integer := Tio_Getc (Slot);
   begin
      if C /= EOF_CHAR then
         Tio_Ungetc (Slot, C);
      end if;
      return C;
   end Tio_Peek;

   -- =========================================================================
   -- Initialization & Atexit Cleanup
   -- =========================================================================

   procedure Io_Flush_Write_Nothrow (Slot : Integer) is
      N     : Integer;
      Off   : Long_Integer := 0;
      Rem_B : Long_Integer;
      W     : Long_Integer;
   begin
      N := G_Files (Slot).Wbuf_Len;
      if N > 0 and then G_Files (Slot).Fd >= 0 then
         Rem_B := Long_Integer (N);
         while Rem_B > 0 loop
            W := Pir_Os_Fd_Write
              (G_Files (Slot).Fd,
               Long_Integer (G_Files (Slot).Wbuf (0)'Address) + Off,
               Rem_B);
            if W <= 0 then
               exit;
            end if;
            Off   := Off + W;
            Rem_B := Rem_B - W;
         end loop;
         G_Files (Slot).Wbuf_Len := 0;
      end if;
   end Io_Flush_Write_Nothrow;

   procedure Cleanup_Temps is
      Rc : Integer;
   begin
      if Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Io_Init'Address)) /= 2 then
         return;
      end if;
      if Pir_Os_Mutex_Trylock (G_Io_Table_Mtx) /= 0 then
         return;
      end if;
      -- Flush stdout buffer cleanly at exit without raising out of C atexit()
      if Pir_Os_Mutex_Trylock (G_File_Mtx (2)) = 0 then
         Io_Flush_Write_Nothrow (2);
         Pir_Os_Mutex_Unlock (G_File_Mtx (2));
      end if;
      for I in Integer range 3 .. ADA_MAX_FILES - 1 loop
         if G_Files (I).Is_Open /= 0 and then G_Files (I).Is_Temp /= 0 then
            if Pir_Os_Mutex_Trylock (G_File_Mtx (I)) = 0 then
               if G_Files (I).Fd >= 0 then
                  Io_Flush_Write_Nothrow (I);
                  Rc := Pir_Os_Fd_Close (G_Files (I).Fd);
                  G_Files (I).Fd := -1;
               end if;
               if G_Files (I).Name (0) /= ASCII.NUL then
                  Rc := Pir_Os_Path_Unlink (Long_Integer (G_Files (I).Name (0)'Address));
               end if;
               G_Files (I).Is_Open := 0;
               Pir_Os_Mutex_Unlock (G_File_Mtx (I));
            end if;
         end if;
      end loop;
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
   end Cleanup_Temps;

   procedure Store_Lit_Into_Path (Dst : out Path_Buf; S : String) is
   begin
      for I in Integer range 0 .. S'Length - 1 loop
         Dst (I) := S (S'First + I);
      end loop;
      Dst (S'Length) := ASCII.NUL;
   end Store_Lit_Into_Path;

   procedure Io_Init is
      Rc : Integer;
   begin
      if not Ada_Rt_Core.Once_Begin (Long_Integer (G_Io_Init'Address)) then
         return;
      end if;
      G_Io_Table_Mtx := Pir_Os_Mutex_New (0);
      for I in Integer range 0 .. ADA_MAX_FILES - 1 loop
         G_File_Mtx (I)  := Pir_Os_Mutex_New (1);
         G_Files (I).Fd  := -1;
      end loop;
      G_Next_Gen   := 1;
      G_Cur_Input  := 1;
      G_Cur_Output := 2;

      -- Handle 1 = Standard_Input (fd 0, gen 0)
      G_Files (1).Kind    := ADA_FK_TEXT;
      G_Files (1).Is_Open := 1;
      G_Files (1).Is_Std  := 1;
      G_Files (1).Mode    := 0;
      G_Files (1).Gen     := 0;
      G_Files (1).Fd      := PIR_FD_STDIN;
      Store_Lit_Into_Path (G_Files (1).Name, "STANDARD_INPUT");
      G_Files (1).Col     := 1;
      G_Files (1).Line    := 1;
      G_Files (1).Page    := 1;

      -- Handle 2 = Standard_Output (fd 1, gen 0)
      G_Files (2).Kind    := ADA_FK_TEXT;
      G_Files (2).Is_Open := 1;
      G_Files (2).Is_Std  := 1;
      G_Files (2).Mode    := 1;
      G_Files (2).Gen     := 0;
      G_Files (2).Fd      := PIR_FD_STDOUT;
      Store_Lit_Into_Path (G_Files (2).Name, "STANDARD_OUTPUT");
      G_Files (2).Col     := 1;
      G_Files (2).Line    := 1;
      G_Files (2).Page    := 1;

      Rc := Pir_Os_Atexit (Long_Integer (Cleanup_Temps'Address));
      Ada_Rt_Core.Once_Done (Long_Integer (G_Io_Init'Address));
   end Io_Init;

   -- =========================================================================
   -- File Table Locking & Handle Lookup
   -- =========================================================================

   procedure Ensure_Free_Slot is
   begin
      Io_Init;
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      for I in Integer range 3 .. ADA_MAX_FILES - 1 loop
         if G_Files (I).Is_Open = 0 and then G_Files (I).Fd < 0 then
            Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
            return;
         end if;
      end loop;
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
      Io_Raise (EXC_USE_ERROR);
   end Ensure_Free_Slot;

   function Alloc_Slot_Locked return Integer is
   begin
      for I in Integer range 3 .. ADA_MAX_FILES - 1 loop
         if G_Files (I).Is_Open = 0 and then G_Files (I).Fd < 0 then
            Ada_Pir_Memset (Long_Integer (G_Files (I)'Address), 0, Long_Integer (G_Files (I)'Size / 8));
            G_Files (I).Fd  := -1;
            G_Files (I).Gen := G_Next_Gen;
            G_Next_Gen := G_Next_Gen + 1;
            if G_Next_Gen <= 0 or else G_Next_Gen >= 16#7F_FFFF# then
               G_Next_Gen := 1;
            end if;
            return I;
         end if;
      end loop;
      return 0;
   end Alloc_Slot_Locked;

   function Lookup_Open_Slot_Locked (H : Integer) return Integer is
      Slot : Integer;
      Gen  : Integer;
   begin
      if H <= 0 then
         return 0;
      end if;
      Slot := Handle_Slot (H);
      Gen  := Handle_Gen (H);
      if Slot <= 0 or else Slot >= ADA_MAX_FILES
        or else G_Files (Slot).Is_Open = 0
        or else G_Files (Slot).Fd < 0
        or else G_Files (Slot).Gen /= Gen
      then
         return 0;
      end if;
      return Slot;
   end Lookup_Open_Slot_Locked;

   function Acquire_Open_File (H : Integer) return Integer is
      Slot  : Integer;
      Mtx   : Long_Integer;
      Depth : Long_Integer;
   begin
      Io_Init;
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      Slot := Lookup_Open_Slot_Locked (H);
      if Slot = 0 then
         Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
         Io_Raise (EXC_STATUS_ERROR);
      end if;
      Mtx := G_File_Mtx (Slot);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Tls_Set (TLS_IO_HELD_MTX, Mtx);
      Depth := Ada_Pir_Tls_Get (TLS_IO_HELD_DEPTH) + 1;
      Ada_Pir_Tls_Set (TLS_IO_HELD_DEPTH, Depth);
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
      return Slot;
   end Acquire_Open_File;

   function Acquire_Target_File (F_Ptr : Long_Integer; Is_Output : Boolean) return Integer is
      H : Integer;
   begin
      Io_Init;
      if F_Ptr /= 0 then
         H := Ada_Pir_Atomic_Load_I32 (F_Ptr);
      else
         Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
         if Is_Output then
            H := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Output'Address));
         else
            H := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Input'Address));
         end if;
         Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
      end if;
      return Acquire_Open_File (H);
   end Acquire_Target_File;

   function Acquire_Text_In (F_Ptr : Long_Integer) return Integer is
      Slot : constant Integer := Acquire_Target_File (F_Ptr, False);
   begin
      if G_Files (Slot).Mode /= 0 then
         Io_Raise (EXC_MODE_ERROR);
      end if;
      return Slot;
   end Acquire_Text_In;

   function Acquire_Text_Out (F_Ptr : Long_Integer) return Integer is
      Slot : constant Integer := Acquire_Target_File (F_Ptr, True);
   begin
      if G_Files (Slot).Mode /= 1 then
         Io_Raise (EXC_MODE_ERROR);
      end if;
      return Slot;
   end Acquire_Text_Out;

   procedure Release_Open_File (Slot : Integer) is
      Depth : Long_Integer;
   begin
      if Slot <= 0 then
         return;
      end if;
      Depth := Ada_Pir_Tls_Get (TLS_IO_HELD_DEPTH);
      if Depth > 0 then
         Depth := Depth - 1;
         Ada_Pir_Tls_Set (TLS_IO_HELD_DEPTH, Depth);
      end if;
      if Depth = 0 then
         Ada_Pir_Tls_Set (TLS_IO_HELD_MTX, 0);
      end if;
      Pir_Os_Mutex_Unlock (G_File_Mtx (Slot));
   end Release_Open_File;

   function Read_Handle (F_Ptr : Long_Integer) return Integer is
   begin
      Io_Init;
      if F_Ptr = 0 then
         return 0;
      end if;
      return Ada_Pir_Atomic_Load_I32 (F_Ptr);
   end Read_Handle;

   -- =========================================================================
   -- Path & String Helpers
   -- =========================================================================

   procedure Copy_Ada_Str (Dst : Long_Integer; Dst_Cap : Integer; Src : Long_Integer; Len : Integer) is
      N : Integer;
   begin
      if Src = 0 or else Len <= 0 then
         Ada_Pir_Store_U8 (Dst, 0);
         return;
      end if;
      N := Len;
      if N >= Dst_Cap then
         N := Dst_Cap - 1;
      end if;
      Ada_Pir_Memcpy (Dst, Src, Long_Integer (N));
      Ada_Pir_Store_U8 (Dst + Long_Integer (N), 0);
   end Copy_Ada_Str;

   procedure Copy_Ada_Name (Dst : Long_Integer; Dst_Cap : Integer; Src : Long_Integer; Len : Integer) is
   begin
      if Src = 0 or else Len <= 0 then
         Ada_Pir_Store_U8 (Dst, 0);
         return;
      end if;
      if Len >= Dst_Cap then
         Io_Raise (EXC_NAME_ERROR);
      end if;
      for I in 0 .. Len - 1 loop
         if Ada_Pir_Load_U8 (Src + Long_Integer (I)) = 0 then
            Io_Raise (EXC_NAME_ERROR);
         end if;
      end loop;
      Ada_Pir_Memcpy (Dst, Src, Long_Integer (Len));
      Ada_Pir_Store_U8 (Dst + Long_Integer (Len), 0);
   end Copy_Ada_Name;

   function Is_Ascii_Alpha (B : Integer) return Boolean is
   begin
      return (B >= 65 and then B <= 90) or else (B >= 97 and then B <= 122);
   end Is_Ascii_Alpha;

   function Is_Path_Sep (B : Integer) return Boolean is
   begin
      return B = 47 or else B = 92; -- '/' or '\'
   end Is_Path_Sep;

   function Has_Drive_Abs_Prefix (Addr : Long_Integer; Len : Integer) return Boolean is
   begin
      return Len >= 3
        and then Is_Ascii_Alpha (Ada_Pir_Load_U8 (Addr))
        and then Ada_Pir_Load_U8 (Addr + 1) = 58 -- ':'
        and then Is_Path_Sep (Ada_Pir_Load_U8 (Addr + 2));
   end Has_Drive_Abs_Prefix;

   function Store_Full_Name (Dst : Long_Integer; Cap : Integer; Cname : Long_Integer) return Boolean is
      Clen     : Integer;
      C0       : Integer;
      Cwd      : Path_Buf;
      Cwd_Addr : Long_Integer;
      Wlen     : Integer;
      Last_C   : Integer;
      Sep      : Integer;
   begin
      C0 := Ada_Pir_Load_U8 (Cname);
      if C0 = 0 then
         Ada_Pir_Store_U8 (Dst, 0);
         return True;
      end if;
      Clen := Ada_Rt_Core.Cstr_Len_Addr (Cname);
      if Is_Path_Sep (C0) or else Has_Drive_Abs_Prefix (Cname, Clen) then
         if Clen >= Cap then
            return False;
         end if;
         Ada_Pir_Memcpy (Dst, Cname, Long_Integer (Clen + 1));
         return True;
      end if;
      Cwd_Addr := Long_Integer (Cwd (0)'Address);
      Wlen := Pir_Os_Getcwd (Cwd_Addr, ADA_PATH_CAP);
      if Wlen > 0 then
         Last_C := Ada_Pir_Load_U8 (Cwd_Addr + Long_Integer (Wlen - 1));
         if Is_Path_Sep (Last_C) then
            if Wlen + Clen >= Cap then
               return False;
            end if;
            Ada_Pir_Memcpy (Dst, Cwd_Addr, Long_Integer (Wlen));
            Ada_Pir_Memcpy (Dst + Long_Integer (Wlen), Cname, Long_Integer (Clen + 1));
         else
            if Wlen + 1 + Clen >= Cap then
               return False;
            end if;
            if Ada_Pir_Load_U8 (Cwd_Addr) = 92
              or else (Has_Drive_Abs_Prefix (Cwd_Addr, Wlen) and then Ada_Pir_Load_U8 (Cwd_Addr + 2) = 92)
            then
               Sep := 92; -- '\'
            else
               Sep := 47; -- '/'
            end if;
            Ada_Pir_Memcpy (Dst, Cwd_Addr, Long_Integer (Wlen));
            Ada_Pir_Store_U8 (Dst + Long_Integer (Wlen), Sep);
            Ada_Pir_Memcpy (Dst + Long_Integer (Wlen + 1), Cname, Long_Integer (Clen + 1));
         end if;
         return True;
      end if;
      if Clen >= Cap then
         return False;
      end if;
      Ada_Pir_Memcpy (Dst, Cname, Long_Integer (Clen + 1));
      return True;
   end Store_Full_Name;

   procedure Flush_All_Open_Files is
   begin
      Io_Init;
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      for I in Integer range 3 .. ADA_MAX_FILES - 1 loop
         if G_Files (I).Is_Open /= 0 and then G_Files (I).Fd >= 0 and then G_Files (I).Mode /= 0 then
            Pir_Os_Mutex_Lock (G_File_Mtx (I));
            if G_Files (I).Is_Open /= 0 and then G_Files (I).Fd >= 0 and then G_Files (I).Mode /= 0 then
               Io_Flush_Write (I);
            end if;
            Pir_Os_Mutex_Unlock (G_File_Mtx (I));
         end if;
      end loop;
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
   end Flush_All_Open_Files;

   function Acquire_Bin_File
     (F_Ptr : Long_Integer; Flush_First : Boolean;
      Req_Mode : Integer; Forbid_Mode : Integer) return Integer
   is
      Slot : Integer;
   begin
      if Flush_First then
         Flush_All_Open_Files;
      end if;
      Slot := Acquire_Open_File (Read_Handle (F_Ptr));
      if (Req_Mode >= 0 and then G_Files (Slot).Mode /= Req_Mode)
        or else (Forbid_Mode >= 0 and then G_Files (Slot).Mode = Forbid_Mode)
      then
         Io_Raise (EXC_MODE_ERROR);
      end if;
      return Slot;
   end Acquire_Bin_File;

   procedure Refresh_Dir_Size (Slot : Integer; Elem_Sz : Long_Integer) is
      Sz      : Long_Integer;
      Cnt     : Long_Integer;
      Disk_Sz : Long_Integer;
   begin
      if Slot <= 0 or else G_Files (Slot).Fd < 0 then
         return;
      end if;
      if Elem_Sz > 0 then
         G_Files (Slot).Elem_Sz := Elem_Sz;
      elsif G_Files (Slot).Elem_Sz <= 0 then
         G_Files (Slot).Elem_Sz := 1;
      end if;
      Disk_Sz := G_Files (Slot).Elem_Sz;
      Sz := Pir_Os_Fd_Size (G_Files (Slot).Fd);
      if Sz >= 0 then
         Cnt := Sz / Disk_Sz;
         if Cnt > G_Files (Slot).Dir_Size then
            G_Files (Slot).Dir_Size := Cnt;
         end if;
      end if;
   end Refresh_Dir_Size;

   function Open_Existing_Safe (Cname : Long_Integer; Mode : Integer; Kind : Integer) return Integer is
      Flags : Integer;
      Fd    : Integer;
   begin
      if Mode = 0 then
         Flags := PIR_O_RDONLY;
      elsif Kind = ADA_FK_DIR and then Mode >= 1 then
         Flags := PIR_O_RDWR;
      else
         Flags := PIR_O_RDWR + PIR_O_TRUNC;
      end if;
      Fd := Pir_Os_Fd_Open (Cname, Flags, 8#666#);
      if Fd < 0 then
         if Fd = PIR_ERR_NOENT or else Fd = PIR_ERR_INVAL then
            Io_Raise (EXC_NAME_ERROR);
         end if;
         Io_Raise (EXC_USE_ERROR);
      end if;
      return Fd;
   end Open_Existing_Safe;

   -- =========================================================================
   -- Common File Create / Open / Close / Delete / Reset
   -- =========================================================================

   procedure Io_Open_Or_Create_Common
     (F_Ptr : Long_Integer; Kind : Integer; Mode : Integer; Is_Create : Boolean;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer; Elem_Sz : Long_Integer)
   is
      Old_H        : Integer;
      Already_Open : Boolean;
      Bad_Mode     : Boolean := False;
      Prev_H       : Integer;
      Cur_In       : Integer;
      Cur_Out      : Integer;
      Cname        : Path_Buf;
      Full_Name    : Path_Buf;
      Cform        : Form_Buf;
      Fd           : Integer := -1;
      Is_Temp      : Integer := 0;
      Sz           : Long_Integer := 0;
      Is_Cur_In    : Boolean := False;
      Is_Cur_Out   : Boolean := False;
      Slot         : Integer;
      H            : Integer;

      procedure Fail_Close_Temp (Unlock_Tbl : Boolean; Exc_Id : Integer) is
         Dum : Integer;
      begin
         if Unlock_Tbl then
            Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
         end if;
         Dum := Pir_Os_Fd_Close (Fd);
         if Is_Temp /= 0 and then Cname (0) /= ASCII.NUL then
            Dum := Pir_Os_Path_Unlink (Long_Integer (Cname (0)'Address));
         end if;
         Io_Raise (Exc_Id);
      end Fail_Close_Temp;
   begin
      Io_Init;
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      if F_Ptr /= 0 then
         Old_H := Ada_Pir_Atomic_Load_I32 (F_Ptr);
      else
         Old_H := 0;
      end if;
      Already_Open := Old_H > 0;
      if Kind = ADA_FK_TEXT and then Old_H < 0 then
         Prev_H  := -Old_H;
         Cur_In  := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Input'Address));
         Cur_Out := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Output'Address));
         Bad_Mode := (Prev_H = Cur_In and then Mode /= 0)
           or else (Prev_H = Cur_Out and then Mode /= 1);
      end if;
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
      if Already_Open then
         Io_Raise (EXC_STATUS_ERROR);
      end if;
      if Bad_Mode then
         Io_Raise (EXC_MODE_ERROR);
      end if;

      Copy_Ada_Name (Long_Integer (Cname (0)'Address), ADA_PATH_CAP, Name_P, Name_Len);
      if Kind /= ADA_FK_TEXT and then Form_Len > 0 then
         Io_Raise (EXC_USE_ERROR);
      end if;
      Copy_Ada_Str (Long_Integer (Cform (0)'Address), ADA_FORM_CAP, Form_P, Form_Len);

      if Is_Create then
         if Cname (0) /= ASCII.NUL then
            if not Store_Full_Name (Long_Integer (Full_Name (0)'Address), ADA_PATH_CAP, Long_Integer (Cname (0)'Address)) then
               Io_Raise (EXC_NAME_ERROR);
            end if;
         end if;
      else
         if Cname (0) = ASCII.NUL
           or else not Store_Full_Name (Long_Integer (Full_Name (0)'Address), ADA_PATH_CAP, Long_Integer (Cname (0)'Address))
         then
            Io_Raise (EXC_NAME_ERROR);
         end if;
         Flush_All_Open_Files;
      end if;

      Ensure_Free_Slot;
      if Is_Create then
         if Cname (0) = ASCII.NUL then
            Fd := Pir_Os_Temp_Open (Long_Integer (Cname (0)'Address), ADA_PATH_CAP);
            Is_Temp := 1;
            if Fd < 0 then
               Io_Raise (EXC_USE_ERROR);
            end if;
            if not Store_Full_Name (Long_Integer (Full_Name (0)'Address), ADA_PATH_CAP, Long_Integer (Cname (0)'Address)) then
               Fail_Close_Temp (False, EXC_USE_ERROR);
            end if;
         else
            Fd := Pir_Os_Fd_Open (Long_Integer (Cname (0)'Address), PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC, 8#666#);
            if Fd < 0 then
               if Fd = PIR_ERR_NOENT or else Fd = PIR_ERR_INVAL then
                  Io_Raise (EXC_NAME_ERROR);
               end if;
               Io_Raise (EXC_USE_ERROR);
            end if;
         end if;
      else
         Fd := Open_Existing_Safe (Long_Integer (Cname (0)'Address), Mode, Kind);
         if Kind /= ADA_FK_TEXT then
            Sz := Pir_Os_Fd_Size (Fd);
            if Sz < 0 then
               if Kind = ADA_FK_DIR then
                  Fail_Close_Temp (False, EXC_USE_ERROR);
               end if;
               Sz := 0;
            end if;
         end if;
      end if;

      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      if F_Ptr /= 0 then
         Old_H := Ada_Pir_Atomic_Load_I32 (F_Ptr);
      else
         Old_H := 0;
      end if;
      if Old_H > 0 then
         Fail_Close_Temp (True, EXC_STATUS_ERROR);
      end if;
      if Kind = ADA_FK_TEXT and then Old_H < 0 then
         Prev_H     := -Old_H;
         Is_Cur_In  := Prev_H = Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Input'Address));
         Is_Cur_Out := Prev_H = Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Output'Address));
         if (Is_Cur_In and then Mode /= 0) or else (Is_Cur_Out and then Mode /= 1) then
            Fail_Close_Temp (True, EXC_MODE_ERROR);
         end if;
      end if;
      Slot := Alloc_Slot_Locked;
      if Slot = 0 then
         Fail_Close_Temp (True, EXC_USE_ERROR);
      end if;

      G_Files (Slot).Kind    := Kind;
      G_Files (Slot).Is_Open := 1;
      G_Files (Slot).Is_Temp := Is_Temp;
      G_Files (Slot).Mode    := Mode;
      G_Files (Slot).Fd      := Fd;
      G_Files (Slot).Pb_Len  := 0;
      Ada_Pir_Memcpy
        (Long_Integer (G_Files (Slot).Name (0)'Address),
         Long_Integer (Full_Name (0)'Address),
         ADA_PATH_CAP);
      Ada_Pir_Memcpy
        (Long_Integer (G_Files (Slot).Form (0)'Address),
         Long_Integer (Cform (0)'Address),
         ADA_FORM_CAP);
      if Kind = ADA_FK_TEXT then
         G_Files (Slot).Col  := 1;
         G_Files (Slot).Line := 1;
         G_Files (Slot).Page := 1;
      else
         G_Files (Slot).Dir_Index := 1;
         if Elem_Sz > 0 then
            G_Files (Slot).Elem_Sz := Elem_Sz;
         else
            G_Files (Slot).Elem_Sz := 1;
         end if;
         if not Is_Create and then Sz > 0 then
            G_Files (Slot).Dir_Size := Sz / G_Files (Slot).Elem_Sz;
         else
            G_Files (Slot).Dir_Size := 0;
         end if;
      end if;
      H := Make_Handle (Slot, G_Files (Slot).Gen);
      if F_Ptr /= 0 then
         Ada_Pir_Atomic_Store_I32 (F_Ptr, H);
      end if;
      if Is_Cur_In then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Cur_Input'Address), H);
      end if;
      if Is_Cur_Out then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Cur_Output'Address), H);
      end if;
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
   end Io_Open_Or_Create_Common;

   procedure Tio_Create
     (F_Ptr : Long_Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer) is
   begin
      Io_Open_Or_Create_Common (F_Ptr, ADA_FK_TEXT, Mode, True, Name_P, Name_Len, Form_P, Form_Len, 0);
   end Tio_Create;

   procedure Tio_Open
     (F_Ptr : Long_Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer) is
   begin
      Io_Open_Or_Create_Common (F_Ptr, ADA_FK_TEXT, Mode, False, Name_P, Name_Len, Form_P, Form_Len, 0);
   end Tio_Open;

   procedure Tio_Finalize_Page (Slot : Integer) is
   begin
      if G_Files (Slot).Mode = 1 and then G_Files (Slot).Is_Std = 0 then
         if G_Files (Slot).Col > 1 then
            Tio_Putc (Slot, 10); -- '\n'
            G_Files (Slot).Col         := 1;
            G_Files (Slot).Line        := G_Files (Slot).Line + 1;
            G_Files (Slot).Last_Was_Nl := 1;
            G_Files (Slot).Last_Was_Ff := 0;
            G_Files (Slot).Wrote_Any   := 1;
         end if;
         if G_Files (Slot).Wrote_Any /= 0 and then G_Files (Slot).Last_Was_Ff = 0 then
            Tio_Putc (Slot, 12); -- '\f'
            G_Files (Slot).Last_Was_Ff := 1;
         end if;
         Io_Flush_Write (Slot);
      end if;
   end Tio_Finalize_Page;

   procedure Tio_Close_Or_Delete (F_Ptr : Long_Integer; Is_Delete : Boolean) is
      H           : constant Integer := Read_Handle (F_Ptr);
      Slot        : Integer;
      Mtx         : Long_Integer;
      Unlink_Path : Path_Buf;
      Cur_In      : Integer;
      Cur_Out     : Integer;
      Rc          : Integer;
   begin
      Io_Init;
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      Slot := Lookup_Open_Slot_Locked (H);
      if Slot = 0 then
         Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
         Io_Raise (EXC_STATUS_ERROR);
      end if;
      Mtx := G_File_Mtx (Slot);
      Pir_Os_Mutex_Lock (Mtx);
      if G_Files (Slot).Is_Std /= 0 then
         Pir_Os_Mutex_Unlock (Mtx);
         Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
         Io_Raise (EXC_USE_ERROR);
      end if;
      Unlink_Path (0) := ASCII.NUL;
      if not Is_Delete and then G_Files (Slot).Kind = ADA_FK_TEXT then
         Tio_Finalize_Page (Slot);
      end if;
      if Is_Delete or else (G_Files (Slot).Is_Temp /= 0 and then G_Files (Slot).Name (0) /= ASCII.NUL) then
         Ada_Pir_Memcpy
           (Long_Integer (Unlink_Path (0)'Address),
            Long_Integer (G_Files (Slot).Name (0)'Address),
            ADA_PATH_CAP);
      end if;
      if G_Files (Slot).Fd >= 0 then
         Io_Flush_Write (Slot);
         Rc := Pir_Os_Fd_Close (G_Files (Slot).Fd);
         G_Files (Slot).Fd := -1;
      end if;
      G_Files (Slot).Is_Open := 0;
      Io_Discard_Read (Slot);
      Cur_In  := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Input'Address));
      Cur_Out := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Output'Address));
      if F_Ptr /= 0 then
         if H = Cur_In or else H = Cur_Out then
            Ada_Pir_Atomic_Store_I32 (F_Ptr, -H);
         else
            Ada_Pir_Atomic_Store_I32 (F_Ptr, 0);
         end if;
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
      if Unlink_Path (0) /= ASCII.NUL then
         Rc := Pir_Os_Path_Unlink (Long_Integer (Unlink_Path (0)'Address));
         if Rc /= 0 and then Is_Delete and then Rc /= PIR_ERR_NOENT then
            Io_Raise (EXC_USE_ERROR);
         end if;
      end if;
   end Tio_Close_Or_Delete;

   procedure Tio_Close (F_Ptr : Long_Integer) is
   begin
      Tio_Close_Or_Delete (F_Ptr, False);
   end Tio_Close;

   procedure Tio_Delete (F_Ptr : Long_Integer) is
   begin
      Tio_Close_Or_Delete (F_Ptr, True);
   end Tio_Delete;

   procedure Tio_Reset_Mode_Locked (Slot : Integer; H : Integer; New_Mode : Integer) is
      Cur_In  : Integer;
      Cur_Out : Integer;
      Flags   : Integer;

      procedure Reopen_Or_Rewind (Open_Flags : Integer; Trunc_Temp : Boolean) is
         New_Fd : Integer;
         Rc     : Integer;
         Pos    : Long_Integer;
      begin
         if G_Files (Slot).Is_Temp = 0 and then G_Files (Slot).Name (0) /= ASCII.NUL then
            New_Fd := Pir_Os_Fd_Open (Long_Integer (G_Files (Slot).Name (0)'Address), Open_Flags, 8#666#);
            if New_Fd < 0 then
               Io_Raise (EXC_USE_ERROR);
            end if;
            Rc := Pir_Os_Fd_Close (G_Files (Slot).Fd);
            G_Files (Slot).Fd := New_Fd;
         else
            Pos := Pir_Os_Fd_Seek (G_Files (Slot).Fd, 0, PIR_SEEK_SET);
            if Trunc_Temp and then Pir_Os_Fd_Truncate (G_Files (Slot).Fd, 0) /= 0 then
               Io_Raise (EXC_USE_ERROR);
            end if;
         end if;
         Io_Discard_Read (Slot);
      end Reopen_Or_Rewind;
   begin
      if G_Files (Slot).Is_Std /= 0 then
         if New_Mode /= G_Files (Slot).Mode then
            Io_Raise (EXC_MODE_ERROR);
         end if;
         Io_Discard_Read (Slot);
         G_Files (Slot).Line_Len := 0;
         G_Files (Slot).Page_Len := 0;
         G_Files (Slot).Col      := 1;
         G_Files (Slot).Line     := 1;
         G_Files (Slot).Page     := 1;
         return;
      end if;
      Cur_In  := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Input'Address));
      Cur_Out := Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Output'Address));
      if (H = Cur_In and then New_Mode /= 0) or else (H = Cur_Out and then New_Mode /= 1) then
         Io_Raise (EXC_MODE_ERROR);
      end if;

      if G_Files (Slot).Kind = ADA_FK_TEXT then
         if New_Mode = 1 then
            Io_Flush_Write (Slot);
            Reopen_Or_Rewind (PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC, True);
            G_Files (Slot).Wrote_Any   := 0;
            G_Files (Slot).Last_Was_Nl := 0;
            G_Files (Slot).Last_Was_Ff := 0;
         else
            if G_Files (Slot).Mode = 1 then
               Tio_Finalize_Page (Slot);
            else
               Io_Flush_Write (Slot);
            end if;
            Reopen_Or_Rewind (PIR_O_RDONLY, False);
         end if;
         G_Files (Slot).Mode     := New_Mode;
         G_Files (Slot).Col      := 1;
         G_Files (Slot).Line     := 1;
         G_Files (Slot).Page     := 1;
         G_Files (Slot).Line_Len := 0;
         G_Files (Slot).Page_Len := 0;
      else
         Io_Flush_Write (Slot);
         if New_Mode = 0 then
            Flags := PIR_O_RDONLY;
         elsif G_Files (Slot).Kind = ADA_FK_SEQ then
            Flags := PIR_O_RDWR + PIR_O_CREAT + PIR_O_TRUNC;
         else
            Flags := PIR_O_RDWR;
         end if;
         Reopen_Or_Rewind (Flags, G_Files (Slot).Kind = ADA_FK_SEQ and then New_Mode = 1);
         if G_Files (Slot).Kind = ADA_FK_SEQ and then New_Mode = 1 then
            G_Files (Slot).Dir_Size := 0;
         end if;
         G_Files (Slot).Mode      := New_Mode;
         G_Files (Slot).Dir_Index := 1;
      end if;
   end Tio_Reset_Mode_Locked;

   procedure Tio_Reset_Mode (F_Ptr : Long_Integer; New_Mode : Integer) is
      H    : constant Integer := Read_Handle (F_Ptr);
      Slot : constant Integer := Acquire_Open_File (H);
   begin
      Tio_Reset_Mode_Locked (Slot, H, New_Mode);
      Release_Open_File (Slot);
   end Tio_Reset_Mode;

   procedure Tio_Reset (F_Ptr : Long_Integer) is
      H    : constant Integer := Read_Handle (F_Ptr);
      Slot : constant Integer := Acquire_Open_File (H);
   begin
      Tio_Reset_Mode_Locked (Slot, H, G_Files (Slot).Mode);
      Release_Open_File (Slot);
   end Tio_Reset;

   function Tio_Is_Open (F_Ptr : Long_Integer) return Boolean is
      H : Integer;
      R : Boolean;
   begin
      Io_Init;
      H := Read_Handle (F_Ptr);
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      R := Lookup_Open_Slot_Locked (H) > 0;
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
      return R;
   end Tio_Is_Open;

   function Tio_Mode (F_Ptr : Long_Integer) return U8_Byte is
      Slot : constant Integer := Acquire_Open_File (Read_Handle (F_Ptr));
      M    : constant U8_Byte := U8_Byte (G_Files (Slot).Mode);
   begin
      Release_Open_File (Slot);
      return M;
   end Tio_Mode;

   function Tio_Copy_Field_To_Ss (F_Ptr : Long_Integer; Is_Form : Boolean; Len_Out : Long_Integer) return Long_Integer is
      Slot : constant Integer := Acquire_Open_File (Read_Handle (F_Ptr));
      Tmp  : Path_Buf;
      Src  : Long_Integer;
      Cap  : Integer;
      N    : Integer;
      Alloc_N : Long_Integer;
      P    : Long_Integer;
   begin
      if Is_Form then
         Src := Long_Integer (G_Files (Slot).Form (0)'Address);
         Cap := ADA_FORM_CAP;
      else
         Src := Long_Integer (G_Files (Slot).Name (0)'Address);
         Cap := ADA_PATH_CAP;
      end if;
      N := Ada_Rt_Core.Cstr_Len_Addr (Src);
      if N >= Cap then
         N := Cap - 1;
      end if;
      if N > 0 then
         Ada_Pir_Memcpy (Long_Integer (Tmp (0)'Address), Src, Long_Integer (N));
      end if;
      Release_Open_File (Slot);
      if N > 0 then
         Alloc_N := Long_Integer (N);
      else
         Alloc_N := 1;
      end if;
      P := Ada_Rt_Core.Ss_Alloc_Addr (Alloc_N, 1);
      if N > 0 then
         Ada_Pir_Memcpy (P, Long_Integer (Tmp (0)'Address), Long_Integer (N));
      end if;
      Ada_Pir_Store_I32 (Len_Out, N);
      return P;
   end Tio_Copy_Field_To_Ss;

   function Tio_Name (F_Ptr : Long_Integer; Len_Out : Long_Integer) return Long_Integer is
   begin
      return Tio_Copy_Field_To_Ss (F_Ptr, False, Len_Out);
   end Tio_Name;

   function Tio_Form (F_Ptr : Long_Integer; Len_Out : Long_Integer) return Long_Integer is
   begin
      return Tio_Copy_Field_To_Ss (F_Ptr, True, Len_Out);
   end Tio_Form;

   function Tio_Standard_Input return Integer is
   begin
      Io_Init;
      return 1;
   end Tio_Standard_Input;

   function Tio_Standard_Output return Integer is
   begin
      Io_Init;
      return 2;
   end Tio_Standard_Output;

   function Tio_Current_Input return Integer is
   begin
      Io_Init;
      return Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Input'Address));
   end Tio_Current_Input;

   function Tio_Current_Output return Integer is
   begin
      Io_Init;
      return Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Cur_Output'Address));
   end Tio_Current_Output;

   procedure Tio_Set_Default_File (F_Ptr : Long_Integer; Is_Output : Boolean) is
      H        : Integer;
      Slot     : Integer;
      Need_Mod : Integer;
   begin
      Io_Init;
      H := Read_Handle (F_Ptr);
      Pir_Os_Mutex_Lock (G_Io_Table_Mtx);
      Slot := Lookup_Open_Slot_Locked (H);
      if Slot = 0 then
         Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
         Io_Raise (EXC_STATUS_ERROR);
      end if;
      Pir_Os_Mutex_Lock (G_File_Mtx (Slot));
      if Is_Output then
         Need_Mod := 1;
      else
         Need_Mod := 0;
      end if;
      if G_Files (Slot).Mode /= Need_Mod then
         Pir_Os_Mutex_Unlock (G_File_Mtx (Slot));
         Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
         Io_Raise (EXC_MODE_ERROR);
      end if;
      if Is_Output then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Cur_Output'Address), H);
      else
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Cur_Input'Address), H);
      end if;
      Pir_Os_Mutex_Unlock (G_File_Mtx (Slot));
      Pir_Os_Mutex_Unlock (G_Io_Table_Mtx);
   end Tio_Set_Default_File;

   procedure Tio_Set_Input (F_Ptr : Long_Integer) is
   begin
      Tio_Set_Default_File (F_Ptr, False);
   end Tio_Set_Input;

   procedure Tio_Set_Output (F_Ptr : Long_Integer) is
   begin
      Tio_Set_Default_File (F_Ptr, True);
   end Tio_Set_Output;

   -- =========================================================================
   -- Line/Page Length & Column/Line/Page Control
   -- =========================================================================

   procedure Tio_Set_Line_Length (F_Ptr : Long_Integer; To : Integer) is
      Slot : Integer;
   begin
      if To < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_Out (F_Ptr);
      G_Files (Slot).Line_Len := To;
      Release_Open_File (Slot);
   end Tio_Set_Line_Length;

   procedure Tio_Set_Page_Length (F_Ptr : Long_Integer; To : Integer) is
      Slot : Integer;
   begin
      if To < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_Out (F_Ptr);
      G_Files (Slot).Page_Len := To;
      Release_Open_File (Slot);
   end Tio_Set_Page_Length;

   function Tio_Line_Length (F_Ptr : Long_Integer) return Integer is
      Slot : constant Integer := Acquire_Text_Out (F_Ptr);
      R    : constant Integer := G_Files (Slot).Line_Len;
   begin
      Release_Open_File (Slot);
      return R;
   end Tio_Line_Length;

   function Tio_Page_Length (F_Ptr : Long_Integer) return Integer is
      Slot : constant Integer := Acquire_Text_Out (F_Ptr);
      R    : constant Integer := G_Files (Slot).Page_Len;
   begin
      Release_Open_File (Slot);
      return R;
   end Tio_Page_Length;

   function Tio_Pos_Query (F_Ptr : Long_Integer; Which : Integer) return Integer is
      Slot : constant Integer := Acquire_Target_File (F_Ptr, True);
      V    : Long_Integer;
   begin
      if Which = 0 then
         V := G_Files (Slot).Col;
      elsif Which = 1 then
         V := G_Files (Slot).Line;
      else
         V := G_Files (Slot).Page;
      end if;
      if V > Long_Integer (Integer'Last) then
         Io_Raise (EXC_LAYOUT_ERROR);
      end if;
      Release_Open_File (Slot);
      return Integer (V);
   end Tio_Pos_Query;

   function Tio_Col (F_Ptr : Long_Integer) return Integer is
   begin
      return Tio_Pos_Query (F_Ptr, 0);
   end Tio_Col;

   function Tio_Line (F_Ptr : Long_Integer) return Integer is
   begin
      return Tio_Pos_Query (F_Ptr, 1);
   end Tio_Line;

   function Tio_Page (F_Ptr : Long_Integer) return Integer is
   begin
      return Tio_Pos_Query (F_Ptr, 2);
   end Tio_Page;

   procedure Tio_Write_Nl (Slot : Integer) is
   begin
      Tio_Putc (Slot, 10);
      G_Files (Slot).Col         := 1;
      G_Files (Slot).Wrote_Any   := 1;
      G_Files (Slot).Last_Was_Nl := 1;
      G_Files (Slot).Last_Was_Ff := 0;
      if G_Files (Slot).Page_Len > 0 and then G_Files (Slot).Line >= Long_Integer (G_Files (Slot).Page_Len) then
         Tio_Putc (Slot, 12);
         G_Files (Slot).Line        := 1;
         G_Files (Slot).Page        := G_Files (Slot).Page + 1;
         G_Files (Slot).Last_Was_Nl := 0;
         G_Files (Slot).Last_Was_Ff := 1;
      else
         G_Files (Slot).Line := G_Files (Slot).Line + 1;
      end if;
   end Tio_Write_Nl;

   procedure Tio_New_Page_Locked (Slot : Integer) is
   begin
      if G_Files (Slot).Col > 1 or else (G_Files (Slot).Line = 1 and then G_Files (Slot).Last_Was_Nl = 0) then
         Tio_Putc (Slot, 10);
         G_Files (Slot).Col := 1;
      end if;
      Tio_Putc (Slot, 12);
      G_Files (Slot).Line        := 1;
      G_Files (Slot).Page        := G_Files (Slot).Page + 1;
      G_Files (Slot).Wrote_Any   := 1;
      G_Files (Slot).Last_Was_Nl := 0;
      G_Files (Slot).Last_Was_Ff := 1;
      if G_Files (Slot).Is_Std /= 0 then
         Io_Flush_Write (Slot);
      end if;
   end Tio_New_Page_Locked;

   procedure Tio_New_Line (F_Ptr : Long_Integer; Spacing : Integer) is
      Slot : Integer;
   begin
      if Spacing < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_Out (F_Ptr);
      for I in 1 .. Spacing loop
         Tio_Write_Nl (Slot);
      end loop;
      if G_Files (Slot).Is_Std /= 0 then
         Io_Flush_Write (Slot);
      end if;
      Release_Open_File (Slot);
   end Tio_New_Line;

   procedure Tio_New_Page (F_Ptr : Long_Integer) is
      Slot : constant Integer := Acquire_Text_Out (F_Ptr);
   begin
      Tio_New_Page_Locked (Slot);
      Release_Open_File (Slot);
   end Tio_New_Page;

   function Tio_End_Of_Line_Locked (Slot : Integer) return Integer is
      C : constant Integer := Tio_Peek (Slot);
   begin
      if C = EOF_CHAR or else C = 10 or else C = 12 then
         return 1;
      end if;
      return 0;
   end Tio_End_Of_Line_Locked;

   function Tio_End_Of_Line (F_Ptr : Long_Integer) return Boolean is
      Slot : constant Integer := Acquire_Text_In (F_Ptr);
      Res  : constant Boolean := Tio_End_Of_Line_Locked (Slot) /= 0;
   begin
      Release_Open_File (Slot);
      return Res;
   end Tio_End_Of_Line;

   function Tio_End_Of_Page (F_Ptr : Long_Integer) return Boolean is
      Slot  : constant Integer := Acquire_Text_In (F_Ptr);
      C, C2 : Integer;
      Res   : Boolean := False;
   begin
      C := Tio_Getc (Slot);
      if C = EOF_CHAR or else C = 12 then
         if C /= EOF_CHAR then
            Tio_Ungetc (Slot, C);
         end if;
         Res := True;
      elsif C = 10 then
         C2 := Tio_Getc (Slot);
         if C2 = EOF_CHAR or else C2 = 12 then
            Res := True;
         end if;
         if C2 /= EOF_CHAR then
            Tio_Ungetc (Slot, C2);
         end if;
         Tio_Ungetc (Slot, C);
      else
         Tio_Ungetc (Slot, C);
      end if;
      Release_Open_File (Slot);
      return Res;
   end Tio_End_Of_Page;

   function Tio_End_Of_File (F_Ptr : Long_Integer) return Boolean is
      Slot      : constant Integer := Acquire_Text_In (F_Ptr);
      C, C2, C3 : Integer;
      Res       : Boolean := False;
   begin
      C := Tio_Getc (Slot);
      if C = EOF_CHAR then
         Res := True;
      elsif C = 12 then
         C2 := Tio_Getc (Slot);
         if C2 = EOF_CHAR then
            Res := True;
         else
            Tio_Ungetc (Slot, C2);
         end if;
         Tio_Ungetc (Slot, C);
      elsif C = 10 then
         C2 := Tio_Getc (Slot);
         if C2 = EOF_CHAR then
            Tio_Ungetc (Slot, C);
            Res := True;
         elsif C2 = 12 then
            C3 := Tio_Getc (Slot);
            if C3 = EOF_CHAR then
               Res := True;
            else
               Tio_Ungetc (Slot, C3);
            end if;
            Tio_Ungetc (Slot, C2);
            Tio_Ungetc (Slot, C);
         else
            Tio_Ungetc (Slot, C2);
            Tio_Ungetc (Slot, C);
            Res := False;
         end if;
      else
         Tio_Ungetc (Slot, C);
      end if;
      Release_Open_File (Slot);
      return Res;
   end Tio_End_Of_File;

   procedure Tio_Consume_Eol (Slot : Integer; Term_C : Integer) is
      C2 : Integer;
      Dum : Integer;
   begin
      if Term_C = 10 then
         C2 := Tio_Peek (Slot);
         if C2 = 12 then
            Dum := Tio_Getc (Slot);
            G_Files (Slot).Page := G_Files (Slot).Page + 1;
            G_Files (Slot).Line := 1;
         elsif C2 = EOF_CHAR then
            G_Files (Slot).Page := G_Files (Slot).Page + 1;
            G_Files (Slot).Line := 1;
         else
            G_Files (Slot).Line := G_Files (Slot).Line + 1;
         end if;
         G_Files (Slot).Col := 1;
      else
         G_Files (Slot).Page := G_Files (Slot).Page + 1;
         G_Files (Slot).Line := 1;
         G_Files (Slot).Col  := 1;
      end if;
   end Tio_Consume_Eol;

   procedure Tio_Skip_Line_Locked (Slot : Integer; Spacing : Integer) is
      C : Integer;
   begin
      for I in 1 .. Spacing loop
         C := Tio_Getc (Slot);
         if C = EOF_CHAR then
            Io_Raise (EXC_END_ERROR);
         end if;
         while C /= EOF_CHAR and then C /= 10 and then C /= 12 loop
            C := Tio_Getc (Slot);
         end loop;
         Tio_Consume_Eol (Slot, C);
      end loop;
   end Tio_Skip_Line_Locked;

   procedure Tio_Skip_Line (F_Ptr : Long_Integer; Spacing : Integer) is
      Slot : Integer;
   begin
      if Spacing < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_In (F_Ptr);
      Tio_Skip_Line_Locked (Slot, Spacing);
      Release_Open_File (Slot);
   end Tio_Skip_Line;

   procedure Tio_Skip_Page (F_Ptr : Long_Integer) is
      Slot : constant Integer := Acquire_Text_In (F_Ptr);
      C    : Integer;
   begin
      C := Tio_Getc (Slot);
      if C = EOF_CHAR then
         Io_Raise (EXC_END_ERROR);
      end if;
      while C /= EOF_CHAR and then C /= 12 loop
         C := Tio_Getc (Slot);
      end loop;
      G_Files (Slot).Page := G_Files (Slot).Page + 1;
      G_Files (Slot).Line := 1;
      G_Files (Slot).Col  := 1;
      Release_Open_File (Slot);
   end Tio_Skip_Page;

   procedure Tio_Set_Col (F_Ptr : Long_Integer; To : Integer) is
      Slot : Integer;
      C    : Integer;
   begin
      if To < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Target_File (F_Ptr, True);
      if G_Files (Slot).Mode = 1 then
         if G_Files (Slot).Line_Len > 0 and then To > G_Files (Slot).Line_Len then
            Io_Raise (EXC_LAYOUT_ERROR);
         end if;
         if G_Files (Slot).Col > Long_Integer (To) then
            Tio_Write_Nl (Slot);
         end if;
         while G_Files (Slot).Col < Long_Integer (To) loop
            Tio_Putc (Slot, 32);
            G_Files (Slot).Col         := G_Files (Slot).Col + 1;
            G_Files (Slot).Wrote_Any   := 1;
            G_Files (Slot).Last_Was_Nl := 0;
            G_Files (Slot).Last_Was_Ff := 0;
         end loop;
         if G_Files (Slot).Is_Std /= 0 then
            Io_Flush_Write (Slot);
         end if;
      else
         loop
            exit when G_Files (Slot).Col = Long_Integer (To) and then Tio_End_Of_Line_Locked (Slot) = 0;
            if Tio_End_Of_Line_Locked (Slot) /= 0 then
               Tio_Skip_Line_Locked (Slot, 1);
            else
               C := Tio_Getc (Slot);
               if C = EOF_CHAR then
                  Io_Raise (EXC_END_ERROR);
               end if;
               G_Files (Slot).Col := G_Files (Slot).Col + 1;
            end if;
         end loop;
      end if;
      Release_Open_File (Slot);
   end Tio_Set_Col;

   procedure Tio_Set_Line (F_Ptr : Long_Integer; To : Integer) is
      Slot : Integer;
   begin
      if To < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Target_File (F_Ptr, True);
      if G_Files (Slot).Mode = 1 then
         if G_Files (Slot).Page_Len > 0 and then To > G_Files (Slot).Page_Len then
            Io_Raise (EXC_LAYOUT_ERROR);
         end if;
         if G_Files (Slot).Line > Long_Integer (To) then
            Tio_New_Page_Locked (Slot);
         end if;
         while G_Files (Slot).Line < Long_Integer (To) loop
            Tio_Write_Nl (Slot);
         end loop;
         if G_Files (Slot).Is_Std /= 0 then
            Io_Flush_Write (Slot);
         end if;
      else
         while G_Files (Slot).Line /= Long_Integer (To) loop
            Tio_Skip_Line_Locked (Slot, 1);
         end loop;
      end if;
      Release_Open_File (Slot);
   end Tio_Set_Line;

   -- =========================================================================
   -- Character & String I/O
   -- =========================================================================

   procedure Tio_Put_One (Slot : Integer; C : Integer) is
   begin
      if G_Files (Slot).Line_Len > 0 and then G_Files (Slot).Col > Long_Integer (G_Files (Slot).Line_Len) then
         Tio_Write_Nl (Slot);
      end if;
      Tio_Putc (Slot, C);
      G_Files (Slot).Col         := G_Files (Slot).Col + 1;
      G_Files (Slot).Wrote_Any   := 1;
      G_Files (Slot).Last_Was_Nl := 0;
      G_Files (Slot).Last_Was_Ff := 0;
   end Tio_Put_One;

   procedure Tio_Put_Char (F_Ptr : Long_Integer; C : U8_Byte) is
      Slot : constant Integer := Acquire_Text_Out (F_Ptr);
   begin
      Tio_Put_One (Slot, Integer (C));
      if G_Files (Slot).Is_Std /= 0 then
         Io_Flush_Write (Slot);
      end if;
      Release_Open_File (Slot);
   end Tio_Put_Char;

   procedure Tio_Put_Str_Common
     (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer; Add_Nl : Boolean)
   is
      Slot : constant Integer := Acquire_Text_Out (F_Ptr);
   begin
      for I in 0 .. Len - 1 loop
         Tio_Put_One (Slot, Ada_Pir_Load_U8 (Ptr_A + Long_Integer (I)));
      end loop;
      if Add_Nl then
         Tio_Write_Nl (Slot);
      end if;
      if G_Files (Slot).Is_Std /= 0 then
         Io_Flush_Write (Slot);
      end if;
      Release_Open_File (Slot);
   end Tio_Put_Str_Common;

   procedure Tio_Put_Str (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer) is
   begin
      Tio_Put_Str_Common (F_Ptr, Ptr_A, Len, False);
   end Tio_Put_Str;

   procedure Tio_Put_Line (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer) is
   begin
      Tio_Put_Str_Common (F_Ptr, Ptr_A, Len, True);
   end Tio_Put_Line;

   function Tio_Get_Char_Locked (Slot : Integer) return Integer is
      C : Integer;
   begin
      loop
         C := Tio_Getc (Slot);
         if C = EOF_CHAR then
            Io_Raise (EXC_END_ERROR);
         end if;
         if C = 10 or else C = 12 then
            Tio_Consume_Eol (Slot, C);
         else
            G_Files (Slot).Col := G_Files (Slot).Col + 1;
            return C;
         end if;
      end loop;
   end Tio_Get_Char_Locked;

   function Tio_Get_Char (F_Ptr : Long_Integer) return U8_Byte is
      Slot : constant Integer := Acquire_Text_In (F_Ptr);
      C    : constant Integer := Tio_Get_Char_Locked (Slot);
   begin
      Release_Open_File (Slot);
      return U8_Byte (C);
   end Tio_Get_Char;

   procedure Tio_Get_Str (F_Ptr : Long_Integer; Ptr_A : Long_Integer; Len : Integer) is
      Slot : constant Integer := Acquire_Text_In (F_Ptr);
   begin
      for I in 0 .. Len - 1 loop
         Ada_Pir_Store_U8 (Ptr_A + Long_Integer (I), Tio_Get_Char_Locked (Slot));
      end loop;
      Release_Open_File (Slot);
   end Tio_Get_Str;

   procedure Tio_Get_Line
     (F_Ptr : Long_Integer; Ptr_A : Long_Integer;
      First : Integer; Len : Integer; Last_Out : Long_Integer)
   is
      Slot  : constant Integer := Acquire_Text_In (F_Ptr);
      Count : Integer := 0;
      C     : Integer;
   begin
      if Len <= 0 then
         Ada_Pir_Store_I32 (Last_Out, First - 1);
         Release_Open_File (Slot);
         return;
      end if;
      if Tio_Peek (Slot) = EOF_CHAR then
         Io_Raise (EXC_END_ERROR);
      end if;
      while Count < Len loop
         C := Tio_Getc (Slot);
         if C = EOF_CHAR or else C = 10 or else C = 12 then
            Tio_Consume_Eol (Slot, C);
            exit;
         end if;
         Ada_Pir_Store_U8 (Ptr_A + Long_Integer (Count), C);
         Count := Count + 1;
         G_Files (Slot).Col := G_Files (Slot).Col + 1;
      end loop;
      Ada_Pir_Store_I32 (Last_Out, First + (Count - 1));
      Release_Open_File (Slot);
   end Tio_Get_Line;

   -- =========================================================================
   -- Integer_IO Formatting
   -- =========================================================================

   function Format_Int_Ada (Buf : Long_Integer; Cap : Integer; Val : Long_Integer; Base : Integer) return Integer is
   begin
      if Base < 2 or else Base > 16 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      return Ada_Rt_Core.Format_I64_Base (Buf, Cap, Val, Base, False);
   end Format_Int_Ada;

   procedure Put_Right_Aligned_Str
     (Dst : Long_Integer; Dst_Len : Integer;
      Src : Long_Integer; Src_Len : Integer; Heap_To_Free : Long_Integer)
   is
      Pad : Integer;
   begin
      if Src_Len > Dst_Len then
         if Heap_To_Free /= 0 then
            Pir_Os_Free (Heap_To_Free);
         end if;
         Io_Raise (EXC_LAYOUT_ERROR);
      end if;
      Pad := Dst_Len - Src_Len;
      if Pad > 0 then
         Ada_Pir_Memset (Dst, 32, Long_Integer (Pad));
      end if;
      Ada_Pir_Memcpy (Dst + Long_Integer (Pad), Src, Long_Integer (Src_Len));
      if Heap_To_Free /= 0 then
         Pir_Os_Free (Heap_To_Free);
      end if;
   end Put_Right_Aligned_Str;

   procedure Tio_Put_Field_Locked
     (Slot : Integer; S : Long_Integer; Len : Integer; Pad : Long_Integer;
      Left_Justify : Boolean; Lower_Ident : Boolean; Heap_To_Free : Long_Integer)
   is
      Tot : constant Long_Integer := Pad + Long_Integer (Len);
      C   : Integer;
   begin
      if G_Files (Slot).Line_Len > 0 and then Tot > Long_Integer (G_Files (Slot).Line_Len) then
         if Heap_To_Free /= 0 then
            Pir_Os_Free (Heap_To_Free);
         end if;
         Io_Raise (EXC_LAYOUT_ERROR);
      end if;
      if G_Files (Slot).Line_Len > 0
        and then G_Files (Slot).Col > 1
        and then G_Files (Slot).Col - 1 + Tot > Long_Integer (G_Files (Slot).Line_Len)
      then
         Tio_Write_Nl (Slot);
      end if;
      if not Left_Justify then
         for I in 1 .. Pad loop
            Tio_Put_One (Slot, 32);
         end loop;
      end if;
      for I in 0 .. Len - 1 loop
         C := Ada_Pir_Load_U8 (S + Long_Integer (I));
         if Lower_Ident and then C >= 65 and then C <= 90 then
            C := C + 32;
         end if;
         Tio_Put_One (Slot, C);
      end loop;
      if Left_Justify then
         for I in 1 .. Pad loop
            Tio_Put_One (Slot, 32);
         end loop;
      end if;
      if Heap_To_Free /= 0 then
         Pir_Os_Free (Heap_To_Free);
      end if;
      if G_Files (Slot).Is_Std /= 0 then
         Io_Flush_Write (Slot);
      end if;
   end Tio_Put_Field_Locked;

   procedure Tio_Put_I64 (F_Ptr : Long_Integer; Val : Long_Integer; Width : Integer; Base : Integer) is
      Slot : Integer;
      Num  : array (0 .. 127) of Character;
      Nlen : Integer;
      Pad  : Long_Integer := 0;
   begin
      if Width < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_Out (F_Ptr);
      Nlen := Format_Int_Ada (Long_Integer (Num (0)'Address), 128, Val, Base);
      if Long_Integer (Width) > Long_Integer (Nlen) then
         Pad := Long_Integer (Width) - Long_Integer (Nlen);
      end if;
      Tio_Put_Field_Locked (Slot, Long_Integer (Num (0)'Address), Nlen, Pad, False, False, 0);
      Release_Open_File (Slot);
   end Tio_Put_I64;

   procedure Tio_Put_I64_Str (Dst : Long_Integer; Dst_Len : Integer; Val : Long_Integer; Base : Integer) is
      Num  : array (0 .. 127) of Character;
      Nlen : Integer;
   begin
      Nlen := Format_Int_Ada (Long_Integer (Num (0)'Address), 128, Val, Base);
      Put_Right_Aligned_Str (Dst, Dst_Len, Long_Integer (Num (0)'Address), Nlen, 0);
   end Tio_Put_I64_Str;

   -- =========================================================================
   -- Strict Ada 83 Numeric & Enumeration Lexers (LRM 14.3.7, 14.3.8, 14.3.9)
   -- =========================================================================

   function Is_Alpha (C : Integer) return Boolean is
   begin
      return (C >= 65 and then C <= 90) or else (C >= 97 and then C <= 122);
   end Is_Alpha;

   function Is_Alnum (C : Integer) return Boolean is
   begin
      return Is_Alpha (C) or else (C >= 48 and then C <= 57);
   end Is_Alnum;

   function Lex_Peek (S : Lex_Src) return Integer is
   begin
      if S.Slot > 0 then
         return Tio_Peek (S.Slot);
      end if;
      if S.Pos >= S.Len then
         return EOF_CHAR;
      end if;
      return Ada_Pir_Load_U8 (S.Str + Long_Integer (S.Pos));
   end Lex_Peek;

   procedure Lex_Get (S : in out Lex_Src; Ch : out Integer) is
      C : Integer;
   begin
      if S.Slot > 0 then
         C := Tio_Getc (S.Slot);
         if C /= EOF_CHAR and then C /= 10 and then C /= 12 then
            G_Files (S.Slot).Col := G_Files (S.Slot).Col + 1;
         end if;
         Ch := C;
         return;
      end if;
      if S.Pos >= S.Len then
         Ch := EOF_CHAR;
         return;
      end if;
      Ch := Ada_Pir_Load_U8 (S.Str + Long_Integer (S.Pos));
      S.Pos := S.Pos + 1;
   end Lex_Get;

   procedure Lex_Skip_Leading (S : in out Lex_Src; Ok : out Boolean) is
      C   : Integer;
      Dum : Integer;
   begin
      loop
         C := Lex_Peek (S);
         if C = EOF_CHAR then
            Ok := False;
            return;
         end if;
         if C = 32 or else C = 9 then
            Lex_Get (S, Dum);
         elsif S.Slot > 0 and then (C = 10 or else C = 12) then
            Dum := Tio_Getc (S.Slot);
            Tio_Consume_Eol (S.Slot, C);
         else
            Ok := True;
            return;
         end if;
      end loop;
   end Lex_Skip_Leading;

   procedure Lex_Digits_Ex
     (S : in out Lex_Src; Base : Integer; Allow_Hex : Boolean;
      Out_Buf : Long_Integer; Max_Out : Integer; Strip_Lz : Boolean;
      N_Out : out Integer; Ovf_Out : out Integer;
      Lz_Out : out Integer; Max_Dv_Out : out Integer)
   is
      N        : Integer := 0;
      Seen_Any : Boolean := False;
      Seen_Nz  : Boolean := False;
      Extra    : Integer := 0;
      Lz       : Integer := 0;
      Max_Dv   : Integer := -1;
      C, Dv, Dum : Integer;

      function Decode_Digit (Ch : Integer) return Integer is
      begin
         if Allow_Hex then
            return Ada_Rt_Core.Digit_Val (Ch);
         elsif Ch >= 48 and then Ch <= 57 then
            return Ch - 48;
         end if;
         return -1;
      end Decode_Digit;
   begin
      Ovf_Out    := 0;
      Lz_Out     := 0;
      Max_Dv_Out := -1;
      if Decode_Digit (Lex_Peek (S)) < 0 then
         N_Out := 0;
         return;
      end if;
      loop
         C  := Lex_Peek (S);
         Dv := Decode_Digit (C);
         if Dv >= 0 then
            Lex_Get (S, Dum);
            if Dv >= Base then
               N_Out := -1;
               return;
            end if;
            if Dv > Max_Dv then
               Max_Dv := Dv;
            end if;
            Seen_Any := True;
            if Strip_Lz and then not Seen_Nz and then Dv = 0 then
               Lz := Lz + 1;
            else
               if Dv /= 0 then
                  Seen_Nz := True;
               end if;
               if N < Max_Out - 1 then
                  Ada_Pir_Store_U8 (Out_Buf + Long_Integer (N), C);
                  N := N + 1;
               else
                  Extra := Extra + 1;
               end if;
            end if;
         elsif C = 95 then -- '_'
            Lex_Get (S, Dum);
            if Decode_Digit (Lex_Peek (S)) < 0 then
               N_Out := -1;
               return;
            end if;
         else
            exit;
         end if;
      end loop;
      if Seen_Any and then N = 0 and then Max_Out > 1 then
         Ada_Pir_Store_U8 (Out_Buf, 48);
         N := 1;
      end if;
      Ada_Pir_Store_U8 (Out_Buf + Long_Integer (N), 0);
      N_Out      := N;
      Ovf_Out    := Extra;
      Lz_Out     := Lz;
      Max_Dv_Out := Max_Dv;
   end Lex_Digits_Ex;

   function Lex_Decode_Clamped_U (Digits_P : Long_Integer; N : Integer; Ovf : Integer; Cap : Long_Integer) return Long_Integer is
      V : Long_Integer := 0;
   begin
      if Ovf > 0 then
         return Cap;
      end if;
      for I in 0 .. N - 1 loop
         exit when V >= Cap;
         V := V * 10 + Long_Integer (Ada_Pir_Load_U8 (Digits_P + Long_Integer (I)) - 48);
         if V > Cap then
            V := Cap;
         end if;
      end loop;
      return V;
   end Lex_Decode_Clamped_U;

   procedure Lex_Parse_Exponent
     (S : in out Lex_Src; Allow_Neg : Boolean; Cap : Long_Integer;
      Out_Exp : out Long_Integer; Ok : out Boolean)
   is
      C    : Integer;
      Eneg : Boolean := False;
      Ed   : array (0 .. 63) of Character;
      Ne, Ovfe, Lze, Mde, Dum : Integer;
      Expv : Long_Integer;
   begin
      Out_Exp := 0;
      C := Lex_Peek (S);
      if C /= 69 and then C /= 101 then
         Ok := True;
         return;
      end if;
      Lex_Get (S, Dum);
      C := Lex_Peek (S);
      if C = 43 then
         Lex_Get (S, Dum);
      elsif C = 45 then
         Lex_Get (S, Dum);
         Eneg := True;
      end if;
      Lex_Digits_Ex (S, 10, False, Long_Integer (Ed (0)'Address), 64, True, Ne, Ovfe, Lze, Mde);
      if (not Allow_Neg and then Eneg) or else Ne <= 0 then
         Ok := False;
         return;
      end if;
      Expv := Lex_Decode_Clamped_U (Long_Integer (Ed (0)'Address), Ne, Ovfe, Cap);
      if Eneg then
         Out_Exp := -Expv;
      else
         Out_Exp := Expv;
      end if;
      Ok := True;
   end Lex_Parse_Exponent;

   function Accumulate_Based_Frac (Bf : Long_Integer; Nbf : Integer; Base : Integer) return Long_Float is
      Frac  : Long_Float := 0.0;
      Scale : Long_Float := 1.0 / Long_Float (Base);
      Fkeep : Integer := Nbf;
   begin
      if Fkeep > 64 then
         Fkeep := 64;
      end if;
      for I in 0 .. Fkeep - 1 loop
         Frac  := Frac + Long_Float (Ada_Rt_Core.Digit_Val (Ada_Pir_Load_U8 (Bf + Long_Integer (I)))) * Scale;
         Scale := Scale / Long_Float (Base);
      end loop;
      return Frac;
   end Accumulate_Based_Frac;

   procedure Lex_Parse_I64_Core
     (S : in out Lex_Src; Require_All : Boolean;
      Out_Val : out Long_Integer; Ok : out Boolean)
   is
      Neg    : Boolean := False;
      C, Dum : Integer;
      D1     : array (0 .. 127) of Character;
      N1, Ovf1, Lz1, Md1 : Integer;
      Mag    : Long_Integer := 0;
      Base   : Long_Integer := 10;
      Delim  : Integer;
      B      : Integer;
      Bd     : array (0 .. 127) of Character;
      Nb, Ovfb, Lzb, Max_Bd : Integer;
      Had_Delim : Boolean;
      Dval   : Integer;
      Dv     : Long_Integer;
      Lim_M  : Long_Integer;
      Expv   : Long_Integer := 0;
      Exp_Ok : Boolean := False;
   begin
      Out_Val := 0;
      Ok := False;
      C := Lex_Peek (S);
      if C = 43 or else C = 45 then
         Neg := (C = 45);
         Lex_Get (S, Dum);
      end if;
      Lex_Digits_Ex (S, 10, False, Long_Integer (D1 (0)'Address), 128, True, N1, Ovf1, Lz1, Md1);
      if N1 <= 0 then
         return;
      end if;

      C := Lex_Peek (S);
      if C = 35 or else C = 58 then
         Delim := C;
         Lex_Get (S, Dum);
         B := Integer (Lex_Decode_Clamped_U (Long_Integer (D1 (0)'Address), N1, Ovf1, 100));
         Lex_Digits_Ex (S, 16, True, Long_Integer (Bd (0)'Address), 128, True, Nb, Ovfb, Lzb, Max_Bd);
         Had_Delim := False;
         if Lex_Peek (S) = Delim then
            Lex_Get (S, Dum);
            Had_Delim := True;
         end if;
         if B < 2 or else B > 16 or else Nb <= 0 or else not Had_Delim or else Ovfb > 0 or else Max_Bd >= B then
            return;
         end if;
         Base := Long_Integer (B);
         for I in 0 .. Nb - 1 loop
            Dval := Ada_Rt_Core.Digit_Val (Character'Pos (Bd (I)));
            if Dval < 0 or else Long_Integer (Dval) >= Base then
               return;
            end if;
            Dv    := Long_Integer (Dval);
            Lim_M := Ada_Pir_U64_Div (Ada_Pir_I64_Sub_Wrap (-1, Dv), Base);
            if Ada_Pir_U64_Lt (Lim_M, Mag) /= 0 then
               return;
            end if;
            Mag := Ada_Pir_I64_Add_Wrap (Ada_Pir_I64_Mul_Wrap (Mag, Base), Dv);
         end loop;
      else
         if Ovf1 > 0 then
            return;
         end if;
         for I in 0 .. N1 - 1 loop
            Dv    := Long_Integer (Character'Pos (D1 (I)) - 48);
            Lim_M := Ada_Pir_U64_Div (Ada_Pir_I64_Sub_Wrap (-1, Dv), 10);
            if Ada_Pir_U64_Lt (Lim_M, Mag) /= 0 then
               return;
            end if;
            Mag := Ada_Pir_I64_Add_Wrap (Ada_Pir_I64_Mul_Wrap (Mag, 10), Dv);
         end loop;
      end if;

      Lex_Parse_Exponent (S, False, 1000, Expv, Exp_Ok);
      if not Exp_Ok then
         return;
      end if;
      if Mag /= 0 then
         Lim_M := Ada_Pir_U64_Div (-1, Base);
         for K in 1 .. Expv loop
            if Ada_Pir_U64_Lt (Lim_M, Mag) /= 0 then
               return;
            end if;
            Mag := Ada_Pir_I64_Mul_Wrap (Mag, Base);
         end loop;
      end if;

      if Require_All then
         while Lex_Peek (S) = 32 or else Lex_Peek (S) = 9 loop
            Lex_Get (S, Dum);
         end loop;
         if Lex_Peek (S) /= EOF_CHAR then
            return;
         end if;
      end if;

      Ada_Rt_Core.Try_Apply_Signed_U64 (Mag, 0, Neg, Out_Val, Ok);
   end Lex_Parse_I64_Core;

   function Scale_Base_F64 (Val_In : Long_Float; Base : Integer; Expv : Long_Integer) return Long_Float is
      Val   : Long_Float := Val_In;
      Shift : Integer;
      Tot   : Long_Integer;
      Rem_E : Long_Integer;
      B_F64 : constant Long_Float := Long_Float (Base);
   begin
      if Val = 0.0 or else Expv = 0 then
         return Val;
      end if;
      if Base = 2 or else Base = 4 or else Base = 8 or else Base = 16 then
         if Base = 2 then Shift := 1;
         elsif Base = 4 then Shift := 2;
         elsif Base = 8 then Shift := 3;
         else Shift := 4;
         end if;
         Tot := Expv * Long_Integer (Shift);
         if Tot > 100_000 then Tot := 100_000; end if;
         if Tot < -100_000 then Tot := -100_000; end if;
         return Ada_Rt_Flt.Ldexp_F64 (Val, Integer (Tot));
      end if;
      Rem_E := Expv;
      while Rem_E > 200 loop
         Val   := Val * Ada_Rt_Core.Fpow_Pos_F64 (B_F64, 200);
         Rem_E := Rem_E - 200;
      end loop;
      while Rem_E < -200 loop
         Val   := Val * (1.0 / Ada_Rt_Core.Fpow_Pos_F64 (B_F64, 200));
         Rem_E := Rem_E + 200;
      end loop;
      if Rem_E > 0 then
         Val := Val * Ada_Rt_Core.Fpow_Pos_F64 (B_F64, Rem_E);
      elsif Rem_E < 0 then
         Val := Val * (1.0 / Ada_Rt_Core.Fpow_Pos_F64 (B_F64, -Rem_E));
      end if;
      return Val;
   end Scale_Base_F64;

   procedure Lex_Parse_Real_Core
     (S : in out Lex_Src; Require_All : Boolean; Is_Fix : Boolean;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer;
      Out_F64 : out Long_Float; Out_Fix : out Long_Integer; Ok : out Boolean)
   is
      Neg    : Boolean := False;
      C, Dum : Integer;
      D1     : array (0 .. 255) of Character;
      N1, Ovf1, Lz1, Md1 : Integer;
      Val    : Long_Float := 0.0;
      Ticks  : Long_Integer := 0;
      Base   : Integer := 10;
      Delim  : Integer;
      B      : Integer;
      Bi, Bf : array (0 .. 255) of Character;
      Nbi, Ovf_Bi, Lz_Bi, Max_Bi : Integer;
      Nbf, Ovf_Bf, Lz_Bf, Max_Bf : Integer;
      Int_Zero : Boolean;
      Exp_Adj  : Long_Integer := 0;
      Keep     : Integer;
      Frac     : Long_Float;
      Expv     : Long_Integer := 0;
      Exp_Ok   : Boolean := False;
      D2       : array (0 .. 255) of Character;
      N2, Ovf2, Lz2, Md2 : Integer;
      Dec_Ok   : Boolean := False;
      Sc       : Long_Float;

      procedure Parse_Dec_Real
        (P1 : Long_Integer; Len1 : Integer; Ovf1_V : Integer;
         P2 : Long_Integer; Len2 : Integer; Lz2_V : Integer;
         Int_Z : Boolean; Expv_In : Long_Integer; Ok_Out : out Boolean)
      is
         Adj   : Long_Integer := Long_Integer (Ovf1_V);
         Tot_E : Long_Integer;
         D1_N  : Integer := Len1;
         D2_P  : Long_Integer := P2;
         D2_N  : Integer := Len2;
         Ionly : Boolean := False;
      begin
         if Int_Z then
            Adj := Adj - Long_Integer (Lz2_V);
         end if;
         Tot_E := Expv_In + Adj;
         if Tot_E > 100_000 then Tot_E := 100_000; end if;
         if Tot_E < -100_000 then Tot_E := -100_000; end if;
         if Ovf1_V > 0 then
            D2_P  := 0;
            D2_N  := 0;
            Ionly := True;
         elsif Int_Z then
            D1_N  := 0;
         end if;
         if Is_Fix then
            Ada_Rt_Flt.Parse_Dec_Fix64
              (Neg, P1, D1_N, D2_P, D2_N, Ionly, Tot_E,
               Snum, Sden, Lo, Hi, Ticks, Ok_Out);
         else
            Ada_Rt_Flt.Parse_Dec_F64
              (Neg, P1, D1_N, D2_P, D2_N, Ionly, Tot_E, Val, Ok_Out);
         end if;
      end Parse_Dec_Real;
   begin
      Out_F64 := 0.0;
      Out_Fix := 0;
      Ok := False;
      C := Lex_Peek (S);
      if C = 43 or else C = 45 then
         Neg := (C = 45);
         Lex_Get (S, Dum);
      end if;
      Lex_Digits_Ex (S, 10, False, Long_Integer (D1 (0)'Address), 256, True, N1, Ovf1, Lz1, Md1);
      if N1 <= 0 then
         return;
      end if;

      C := Lex_Peek (S);
      if C = 35 or else C = 58 then
         Delim := C;
         Lex_Get (S, Dum);
         B := Integer (Lex_Decode_Clamped_U (Long_Integer (D1 (0)'Address), N1, Ovf1, 100));
         Lex_Digits_Ex (S, 16, True, Long_Integer (Bi (0)'Address), 256, True, Nbi, Ovf_Bi, Lz_Bi, Max_Bi);
         if Nbi <= 0 or else Lex_Peek (S) /= 46 then
            return;
         end if;
         Lex_Get (S, Dum);
         Int_Zero := (Nbi = 1 and then Bi (0) = '0' and then Ovf_Bi = 0);
         Lex_Digits_Ex
           (S, 16, True, Long_Integer (Bf (0)'Address), 256,
            (B /= 10 or else Int_Zero), Nbf, Ovf_Bf, Lz_Bf, Max_Bf);
         if Nbf <= 0 or else Lex_Peek (S) /= Delim then
            return;
         end if;
         Lex_Get (S, Dum);
         if B < 2 or else B > 16 or else Max_Bi >= B or else Max_Bf >= B then
            return;
         end if;
         Base := B;
         if Base = 10 then
            Lex_Parse_Exponent (S, True, 100_000, Expv, Exp_Ok);
            if not Exp_Ok then
               return;
            end if;
            Parse_Dec_Real
              (Long_Integer (Bi (0)'Address), Nbi, Ovf_Bi,
               Long_Integer (Bf (0)'Address), Nbf, Lz_Bf, Int_Zero, Expv, Dec_Ok);
            if not Dec_Ok then
               return;
            end if;
         else
            if not Int_Zero then
               Keep := Nbi;
               if Keep > 64 then Keep := 64; end if;
               for I in 0 .. Keep - 1 loop
                  Val := Val * Long_Float (Base) + Long_Float (Ada_Rt_Core.Digit_Val (Character'Pos (Bi (I))));
               end loop;
               Exp_Adj := Long_Integer (Nbi - Keep) + Long_Integer (Ovf_Bi);
               if Exp_Adj = 0 and then Lz_Bf < 64 then
                  Frac := Accumulate_Based_Frac (Long_Integer (Bf (0)'Address), Nbf, Base);
                  if Lz_Bf = 0 then
                     Val := Val + Frac;
                  else
                     Val := Val + Scale_Base_F64 (Frac, Base, -Long_Integer (Lz_Bf));
                  end if;
               end if;
            else
               Val := Accumulate_Based_Frac (Long_Integer (Bf (0)'Address), Nbf, Base);
               if Val /= 0.0 then
                  Exp_Adj := -Long_Integer (Lz_Bf);
               end if;
            end if;
            Lex_Parse_Exponent (S, True, 50_000, Expv, Exp_Ok);
            if not Exp_Ok then
               return;
            end if;
            if Val /= 0.0 then
               Val := Scale_Base_F64 (Val, Base, Expv + Exp_Adj);
            end if;
            if Neg then
               Val := -Val;
            end if;
            if Is_Fix then
               if not (Val = Val) or else (Val - Val /= 0.0) then
                  return;
               end if;
               Sc := Val * (Long_Float (Sden) / Long_Float (Snum));
               if not (Sc = Sc) or else Sc < -9_223_372_036_854_775_808.0
                 or else Sc >= 9_223_372_036_854_775_808.0
               then
                  return;
               end if;
               Ticks := Ada_Rt_Core.F64_To_I64_Round (Sc, Long_Integer'First, Long_Integer'Last, 0);
               if Ticks < Lo or else Ticks > Hi then
                  return;
               end if;
            end if;
         end if;
      else
         if C /= 46 then -- '.'
            return;
         end if;
         Lex_Get (S, Dum);
         Int_Zero := (N1 = 1 and then D1 (0) = '0' and then Ovf1 = 0);
         Lex_Digits_Ex (S, 10, False, Long_Integer (D2 (0)'Address), 256, Int_Zero, N2, Ovf2, Lz2, Md2);
         if N2 <= 0 then
            return;
         end if;
         Lex_Parse_Exponent (S, True, 100_000, Expv, Exp_Ok);
         if not Exp_Ok then
            return;
         end if;
         Parse_Dec_Real
           (Long_Integer (D1 (0)'Address), N1, Ovf1,
            Long_Integer (D2 (0)'Address), N2, Lz2, Int_Zero, Expv, Dec_Ok);
         if not Dec_Ok then
            return;
         end if;
      end if;

      if Require_All then
         while Lex_Peek (S) = 32 or else Lex_Peek (S) = 9 loop
            Lex_Get (S, Dum);
         end loop;
         if Lex_Peek (S) /= EOF_CHAR then
            return;
         end if;
      end if;

      if not Is_Fix then
         if not (Val = Val) or else (Val - Val /= 0.0) then
            return;
         end if;
      end if;
      Out_F64 := Val;
      Out_Fix := Ticks;
      Ok := True;
   end Lex_Parse_Real_Core;

   procedure Io_Buf_Grow
     (Buf_Io : in out Long_Integer; Cap_Io : in out Long_Integer;
      Sbuf_Addr : Long_Integer; N : Long_Integer)
   is
      Cap  : constant Long_Integer := Cap_Io;
      Ncap : Long_Integer;
      Nb   : Long_Integer;
   begin
      if N + 1 < Cap then
         return;
      end if;
      if Cap <= Long_Integer'Last / 2 then
         Ncap := Cap * 2;
      else
         Ncap := Long_Integer'Last;
      end if;
      if Ncap <= Cap then
         if Buf_Io /= Sbuf_Addr then
            Pir_Os_Free (Buf_Io);
         end if;
         Io_Raise (EXC_STORAGE_ERROR);
      end if;
      if Buf_Io = Sbuf_Addr then
         Nb := Pir_Os_Alloc (Ncap);
      else
         Nb := Pir_Os_Realloc (Buf_Io, Ncap);
      end if;
      if Nb = 0 then
         if Buf_Io /= Sbuf_Addr then
            Pir_Os_Free (Buf_Io);
         end if;
         Io_Raise (EXC_STORAGE_ERROR);
      end if;
      if Buf_Io = Sbuf_Addr and then N > 0 then
         Ada_Pir_Memcpy (Nb, Sbuf_Addr, N);
      end if;
      Buf_Io := Nb;
      Cap_Io := Ncap;
   end Io_Buf_Grow;

   procedure Lex_Read_Fixed_Width_Alloc
     (Slot : Integer; Width : Integer;
      Sbuf_Addr : Long_Integer; Sbuf_Cap : Long_Integer;
      Out_Buf : out Long_Integer; Out_Len : out Integer)
   is
      Buf : Long_Integer := Sbuf_Addr;
      Cap : Long_Integer := Sbuf_Cap;
      N   : Long_Integer := 0;
      Rem_W : Integer := Width;
      C   : Integer;
   begin
      while Rem_W > 0 loop
         C := Tio_Getc (Slot);
         if C = EOF_CHAR then
            if N = 0 then
               if Buf /= Sbuf_Addr then
                  Pir_Os_Free (Buf);
               end if;
               Out_Buf := Sbuf_Addr;
               Out_Len := -1;
               return;
            end if;
            exit;
         end if;
         if C = 10 or else C = 12 then
            Tio_Ungetc (Slot, C);
            exit;
         end if;
         Io_Buf_Grow (Buf, Cap, Sbuf_Addr, N);
         Ada_Pir_Store_U8 (Buf + N, C);
         N := N + 1;
         G_Files (Slot).Col := G_Files (Slot).Col + 1;
         Rem_W := Rem_W - 1;
      end loop;
      Ada_Pir_Store_U8 (Buf + N, 0);
      Out_Buf := Buf;
      Out_Len := Integer (N);
   end Lex_Read_Fixed_Width_Alloc;

   procedure Lex_Parse_Num_Kind
     (S : in out Lex_Src; Require_All : Boolean; Kind : Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer;
      Out_I64 : out Long_Integer; Out_F64 : out Long_Float; Ok : out Boolean)
   is
   begin
      Out_I64 := 0;
      Out_F64 := 0.0;
      if Kind = LEX_K_I64 then
         Lex_Parse_I64_Core (S, Require_All, Out_I64, Ok);
      elsif Kind = LEX_K_F64 then
         Lex_Parse_Real_Core (S, Require_All, False, 0, 0, 0, 0, Out_F64, Out_I64, Ok);
      else
         Lex_Parse_Real_Core (S, Require_All, True, Snum, Sden, Lo, Hi, Out_F64, Out_I64, Ok);
      end if;
   end Lex_Parse_Num_Kind;

   procedure Tio_Get_Num_File
     (F_Ptr : Long_Integer; Width : Integer; Kind : Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer;
      Out_I64 : out Long_Integer; Out_F64 : out Long_Float)
   is
      Slot : Integer;
      Ok   : Boolean := False;
      Ok2  : Boolean := False;
      Sbuf : array (0 .. 255) of Character;
      Buf  : Long_Integer := 0;
      N    : Integer := 0;
      S    : Lex_Src;
   begin
      Out_I64 := 0;
      Out_F64 := 0.0;
      if Width < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_In (F_Ptr);
      if Width > 0 then
         Lex_Read_Fixed_Width_Alloc (Slot, Width, Long_Integer (Sbuf (0)'Address), 256, Buf, N);
         if N < 0 then
            if Buf /= Long_Integer (Sbuf (0)'Address) then
               Pir_Os_Free (Buf);
            end if;
            Io_Raise (EXC_END_ERROR);
         end if;
         S := (Slot => 0, Str => Buf, Pos => 0, Len => N);
         Lex_Skip_Leading (S, Ok);
         if Ok then
            Lex_Parse_Num_Kind (S, True, Kind, Snum, Sden, Lo, Hi, Out_I64, Out_F64, Ok2);
         end if;
         if Buf /= Long_Integer (Sbuf (0)'Address) then
            Pir_Os_Free (Buf);
         end if;
         if not (Ok and then Ok2) then
            Io_Raise (EXC_DATA_ERROR);
         end if;
      else
         S := (Slot => Slot, Str => 0, Pos => 0, Len => 0);
         Lex_Skip_Leading (S, Ok);
         if not Ok then
            Io_Raise (EXC_END_ERROR);
         end if;
         Lex_Parse_Num_Kind (S, False, Kind, Snum, Sden, Lo, Hi, Out_I64, Out_F64, Ok2);
         if not Ok2 then
            Io_Raise (EXC_DATA_ERROR);
         end if;
      end if;
      Release_Open_File (Slot);
   end Tio_Get_Num_File;

   procedure Lex_Str_Begin (Src : Long_Integer; Len : Integer; S : out Lex_Src) is
      Ls : Lex_Src := (Slot => 0, Str => Src, Pos => 0, Len => Len);
      Ok : Boolean := False;
   begin
      Lex_Skip_Leading (Ls, Ok);
      if not Ok then
         Io_Raise (EXC_END_ERROR);
      end if;
      S := Ls;
   end Lex_Str_Begin;

   procedure Lex_Str_End (S : Lex_Src; First : Integer; Last_Out : Long_Integer; Ok : Boolean) is
   begin
      if not Ok then
         Io_Raise (EXC_DATA_ERROR);
      end if;
      if Last_Out /= 0 then
         Ada_Pir_Store_I32 (Last_Out, First + (S.Pos - 1));
      end if;
   end Lex_Str_End;

   procedure Tio_Get_Num_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer;
      Kind : Integer; Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer;
      Out_I64 : out Long_Integer; Out_F64 : out Long_Float)
   is
      S  : Lex_Src;
      Ok : Boolean := False;
   begin
      Lex_Str_Begin (Src, Len, S);
      Lex_Parse_Num_Kind (S, False, Kind, Snum, Sden, Lo, Hi, Out_I64, Out_F64, Ok);
      Lex_Str_End (S, First, Last_Out, Ok);
   end Tio_Get_Num_Str;

   function Tio_Get_I64 (F_Ptr : Long_Integer; Width : Integer) return Long_Integer is
      Val : Long_Integer := 0;
      Dum : Long_Float := 0.0;
   begin
      Tio_Get_Num_File (F_Ptr, Width, LEX_K_I64, 0, 0, 0, 0, Val, Dum);
      return Val;
   end Tio_Get_I64;

   function Tio_Get_I64_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer)
      return Long_Integer
   is
      Val : Long_Integer := 0;
      Dum : Long_Float := 0.0;
   begin
      Tio_Get_Num_Str (Src, First, Len, Last_Out, LEX_K_I64, 0, 0, 0, 0, Val, Dum);
      return Val;
   end Tio_Get_I64_Str;

   -- =========================================================================
   -- Float_IO / Fixed_IO
   -- =========================================================================

   function Format_Real_Min_Len (Is_Neg : Boolean; Fore : Integer; Aft : Integer; Exp_Digits : Integer) return Long_Integer is
      Min_Before : Long_Integer := 1;
      Eff_Aft    : Long_Integer := Long_Integer (Aft);
      Min_Exp    : Long_Integer := 0;
      Min_W      : Long_Integer;
   begin
      if Is_Neg then
         Min_Before := 2;
      end if;
      if Long_Integer (Fore) > Min_Before then
         Min_Before := Long_Integer (Fore);
      end if;
      if Eff_Aft < 1 then
         Eff_Aft := 1;
      end if;
      if Exp_Digits > 0 then
         if Exp_Digits > 1 then
            Min_W := Long_Integer (Exp_Digits) - 1;
         else
            Min_W := 1;
         end if;
         Min_Exp := 2 + Min_W;
      end if;
      return Min_Before + 1 + Eff_Aft + Min_Exp;
   end Format_Real_Min_Len;

   procedure Tio_Put_Real_Common
     (F_Ptr : Long_Integer; Is_Fix : Boolean;
      Val : Long_Float; Ticks : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Fore : Integer; Aft : Integer; Exp_Digits : Integer)
   is
      Slot       : Integer;
      Raw        : Long_Integer := 0;
      Rlen       : Integer := 0;
      Before_Dot : Integer := 0;
      Pad        : Long_Integer := 0;
      Is_Neg     : Boolean;
   begin
      if Fore < 0 or else Aft < 0 or else Exp_Digits < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_Out (F_Ptr);
      if Is_Fix then
         Is_Neg := (Ticks < 0);
      else
         Is_Neg := (Val < 0.0);
      end if;
      if G_Files (Slot).Line_Len > 0
        and then Format_Real_Min_Len (Is_Neg, Fore, Aft, Exp_Digits) > Long_Integer (G_Files (Slot).Line_Len)
      then
         Io_Raise (EXC_LAYOUT_ERROR);
      end if;
      if Is_Fix then
         Ada_Rt_Flt.Format_Fix64_Raw (Ticks, Snum, Sden, Aft, Exp_Digits, Raw, Rlen, Before_Dot);
      else
         Ada_Rt_Flt.Format_F64_Raw (Val, Aft, Exp_Digits, Raw, Rlen, Before_Dot);
      end if;
      if Raw = 0 then
         Io_Raise (EXC_STORAGE_ERROR);
      end if;
      if Long_Integer (Fore) > Long_Integer (Before_Dot) then
         Pad := Long_Integer (Fore) - Long_Integer (Before_Dot);
      end if;
      Tio_Put_Field_Locked (Slot, Raw, Rlen, Pad, False, False, Raw);
      Release_Open_File (Slot);
   end Tio_Put_Real_Common;

   procedure Tio_Put_Real_Str_Common
     (Dst : Long_Integer; Dst_Len : Integer; Is_Fix : Boolean;
      Val : Long_Float; Ticks : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Aft : Integer; Exp_Digits : Integer)
   is
      Raw        : Long_Integer := 0;
      Rlen       : Integer := 0;
      Before_Dot : Integer := 0;
      Is_Neg     : Boolean;
   begin
      if Aft < 0 or else Exp_Digits < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      if Is_Fix then
         Is_Neg := (Ticks < 0);
      else
         Is_Neg := (Val < 0.0);
      end if;
      if Format_Real_Min_Len (Is_Neg, 0, Aft, Exp_Digits) > Long_Integer (Dst_Len) then
         Io_Raise (EXC_LAYOUT_ERROR);
      end if;
      if Is_Fix then
         Ada_Rt_Flt.Format_Fix64_Raw (Ticks, Snum, Sden, Aft, Exp_Digits, Raw, Rlen, Before_Dot);
      else
         Ada_Rt_Flt.Format_F64_Raw (Val, Aft, Exp_Digits, Raw, Rlen, Before_Dot);
      end if;
      if Raw = 0 then
         Io_Raise (EXC_STORAGE_ERROR);
      end if;
      Put_Right_Aligned_Str (Dst, Dst_Len, Raw, Rlen, Raw);
   end Tio_Put_Real_Str_Common;

   procedure Tio_Put_F64
     (F_Ptr : Long_Integer; Val : Long_Float;
      Fore : Integer; Aft : Integer; Exp_Digits : Integer) is
   begin
      Tio_Put_Real_Common (F_Ptr, False, Val, 0, 0, 0, Fore, Aft, Exp_Digits);
   end Tio_Put_F64;

   procedure Tio_Put_F64_Str
     (Dst : Long_Integer; Dst_Len : Integer; Val : Long_Float;
      Aft : Integer; Exp_Digits : Integer) is
   begin
      Tio_Put_Real_Str_Common (Dst, Dst_Len, False, Val, 0, 0, 0, Aft, Exp_Digits);
   end Tio_Put_F64_Str;

   function Tio_Get_F64 (F_Ptr : Long_Integer; Width : Integer) return Long_Float is
      Dum : Long_Integer := 0;
      Val : Long_Float := 0.0;
   begin
      Tio_Get_Num_File (F_Ptr, Width, LEX_K_F64, 0, 0, 0, 0, Dum, Val);
      return Val;
   end Tio_Get_F64;

   function Tio_Get_F64_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer)
      return Long_Float
   is
      Dum : Long_Integer := 0;
      Val : Long_Float := 0.0;
   begin
      Tio_Get_Num_Str (Src, First, Len, Last_Out, LEX_K_F64, 0, 0, 0, 0, Dum, Val);
      return Val;
   end Tio_Get_F64_Str;

   procedure Tio_Put_Fix64
     (F_Ptr : Long_Integer; Ticks : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Fore : Integer; Aft : Integer; Exp_Digits : Integer) is
   begin
      Tio_Put_Real_Common (F_Ptr, True, 0.0, Ticks, Snum, Sden, Fore, Aft, Exp_Digits);
   end Tio_Put_Fix64;

   procedure Tio_Put_Fix64_Str
     (Dst : Long_Integer; Dst_Len : Integer; Ticks : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Aft : Integer; Exp_Digits : Integer) is
   begin
      Tio_Put_Real_Str_Common (Dst, Dst_Len, True, 0.0, Ticks, Snum, Sden, Aft, Exp_Digits);
   end Tio_Put_Fix64_Str;

   function Tio_Get_Fix64
     (F_Ptr : Long_Integer; Width : Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer) return Long_Integer
   is
      Val : Long_Integer := 0;
      Dum : Long_Float := 0.0;
   begin
      Tio_Get_Num_File (F_Ptr, Width, LEX_K_FIX64, Snum, Sden, Lo, Hi, Val, Dum);
      return Val;
   end Tio_Get_Fix64;

   function Tio_Get_Fix64_Str
     (Src : Long_Integer; First : Integer; Len : Integer; Last_Out : Long_Integer;
      Snum : Long_Integer; Sden : Long_Integer;
      Lo : Long_Integer; Hi : Long_Integer) return Long_Integer
   is
      Val : Long_Integer := 0;
      Dum : Long_Float := 0.0;
   begin
      Tio_Get_Num_Str (Src, First, Len, Last_Out, LEX_K_FIX64, Snum, Sden, Lo, Hi, Val, Dum);
      return Val;
   end Tio_Get_Fix64_Str;

   -- =========================================================================
   -- Enumeration_IO
   -- =========================================================================

   procedure Tio_Put_Enum (F_Ptr : Long_Integer; Lit : Long_Integer; Width : Integer; Lower_Case : Integer) is
      Slot    : Integer;
      Nlen    : Integer := 0;
      Is_Char : Boolean := False;
      Pad     : Long_Integer := 0;
   begin
      if Width < 0 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Text_Out (F_Ptr);
      if Lit /= 0 then
         Nlen := Ada_Rt_Core.Cstr_Len_Addr (Lit);
         Is_Char := (Nlen = 3 and then Ada_Pir_Load_U8 (Lit) = 39 and then Ada_Pir_Load_U8 (Lit + 2) = 39);
      end if;
      if Long_Integer (Width) > Long_Integer (Nlen) then
         Pad := Long_Integer (Width) - Long_Integer (Nlen);
      end if;
      Tio_Put_Field_Locked (Slot, Lit, Nlen, Pad, True, (not Is_Char and then Lower_Case /= 0), 0);
      Release_Open_File (Slot);
   end Tio_Put_Enum;

   procedure Tio_Put_Enum_Str (Dst : Long_Integer; Dst_Len : Integer; Lit : Long_Integer; Lower_Case : Integer) is
      Nlen    : Integer := 0;
      Is_Char : Boolean := False;
      C       : Integer;
   begin
      if Lit /= 0 then
         Nlen := Ada_Rt_Core.Cstr_Len_Addr (Lit);
         Is_Char := (Nlen = 3 and then Ada_Pir_Load_U8 (Lit) = 39 and then Ada_Pir_Load_U8 (Lit + 2) = 39);
      end if;
      if Nlen > Dst_Len then
         Io_Raise (EXC_LAYOUT_ERROR);
      end if;
      for I in 0 .. Nlen - 1 loop
         C := Ada_Pir_Load_U8 (Lit + Long_Integer (I));
         if not Is_Char and then Lower_Case /= 0 and then C >= 65 and then C <= 90 then
            C := C + 32;
         end if;
         Ada_Pir_Store_U8 (Dst + Long_Integer (I), C);
      end loop;
      for I in Nlen .. Dst_Len - 1 loop
         Ada_Pir_Store_U8 (Dst + Long_Integer (I), 32);
      end loop;
   end Tio_Put_Enum_Str;

   procedure Lex_Parse_Enum_Core
     (S : in out Lex_Src; Tbl : Long_Integer; Count : Integer;
      Is_Char_Type : Integer; Out_Idx : out Integer)
   is
      Sbuf    : array (0 .. 255) of Character;
      Tok     : Long_Integer := Long_Integer (Sbuf (0)'Address);
      Tok_Cap : Long_Integer := 256;
      N       : Long_Integer := 0;
      C, Ch, Cl, Nx, Dum : Integer;
      Matched : Integer := -1;
   begin
      Out_Idx := 0;
      C := Lex_Peek (S);
      if C = 39 then -- '\''
         Lex_Get (S, Dum);
         Ch := Lex_Peek (S);
         if Ch < 32 or else Ch > 126 then
            Io_Raise (EXC_DATA_ERROR);
         end if;
         Lex_Get (S, Dum);
         Cl := Lex_Peek (S);
         if Cl /= 39 then
            Io_Raise (EXC_DATA_ERROR);
         end if;
         Lex_Get (S, Dum);
         Ada_Pir_Store_U8 (Tok, 39);
         Ada_Pir_Store_U8 (Tok + 1, Ch);
         Ada_Pir_Store_U8 (Tok + 2, 39);
         Ada_Pir_Store_U8 (Tok + 3, 0);
         N := 3;
      elsif Is_Alpha (C) then
         loop
            C := Lex_Peek (S);
            exit when not (Is_Alnum (C) or else C = 95);
            Lex_Get (S, Dum);
            Io_Buf_Grow (Tok, Tok_Cap, Long_Integer (Sbuf (0)'Address), N);
            if C = 95 then
               Ada_Pir_Store_U8 (Tok + N, 95);
               N := N + 1;
               Nx := Lex_Peek (S);
               if not Is_Alnum (Nx) then
                  if Tok /= Long_Integer (Sbuf (0)'Address) then
                     Pir_Os_Free (Tok);
                  end if;
                  Io_Raise (EXC_DATA_ERROR);
               end if;
            else
               Ada_Pir_Store_U8 (Tok + N, Ada_Rt_Core.Upper_Byte (C));
               N := N + 1;
            end if;
         end loop;
         Ada_Pir_Store_U8 (Tok + N, 0);
         if Is_Char_Type /= 0 then
            if Tok /= Long_Integer (Sbuf (0)'Address) then
               Pir_Os_Free (Tok);
            end if;
            Io_Raise (EXC_DATA_ERROR);
         end if;
      else
         Io_Raise (EXC_DATA_ERROR);
      end if;

      Matched := Ada_Rt_Core.Lookup_Enum_Name (Tok, Integer (N), Tbl, Count);

      if Tok /= Long_Integer (Sbuf (0)'Address) then
         Pir_Os_Free (Tok);
      end if;
      if Matched >= 0 then
         Out_Idx := Matched;
         return;
      end if;
      Io_Raise (EXC_DATA_ERROR);
   end Lex_Parse_Enum_Core;

   function Tio_Get_Enum
     (F_Ptr : Long_Integer; Tbl : Long_Integer; Count : Integer; Is_Char_Type : Integer)
      return Integer
   is
      Slot : constant Integer := Acquire_Text_In (F_Ptr);
      S    : Lex_Src := (Slot => Slot, Str => 0, Pos => 0, Len => 0);
      Ok   : Boolean := False;
      Res  : Integer := 0;
   begin
      Lex_Skip_Leading (S, Ok);
      if not Ok then
         Io_Raise (EXC_END_ERROR);
      end if;
      Lex_Parse_Enum_Core (S, Tbl, Count, Is_Char_Type, Res);
      Release_Open_File (Slot);
      return Res;
   end Tio_Get_Enum;

   function Tio_Get_Enum_Str
     (Src : Long_Integer; First : Integer; Len : Integer;
      Tbl : Long_Integer; Count : Integer; Last_Out : Long_Integer; Is_Char_Type : Integer)
      return Integer
   is
      S   : Lex_Src;
      Res : Integer := 0;
   begin
      Lex_Str_Begin (Src, Len, S);
      Lex_Parse_Enum_Core (S, Tbl, Count, Is_Char_Type, Res);
      Lex_Str_End (S, First, Last_Out, True);
      return Res;
   end Tio_Get_Enum_Str;

   -- =========================================================================
   -- Sequential_IO & Direct_IO Binary File Support
   -- =========================================================================

   procedure Bio_Create
     (F_Ptr : Long_Integer; Kind : Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer; Elem_Sz : Long_Integer) is
   begin
      Io_Open_Or_Create_Common (F_Ptr, Kind, Mode, True, Name_P, Name_Len, Form_P, Form_Len, Elem_Sz);
   end Bio_Create;

   procedure Bio_Open
     (F_Ptr : Long_Integer; Kind : Integer; Mode : Integer;
      Name_P : Long_Integer; Name_Len : Integer;
      Form_P : Long_Integer; Form_Len : Integer; Elem_Sz : Long_Integer) is
   begin
      Io_Open_Or_Create_Common (F_Ptr, Kind, Mode, False, Name_P, Name_Len, Form_P, Form_Len, Elem_Sz);
   end Bio_Open;

   procedure Bio_Read_Exact
     (Slot : Integer; Dst : Long_Integer; Count : Long_Integer;
      Out_Got : out Long_Integer; Out_Err : out Boolean)
   is
      Got : Long_Integer := 0;
      N   : Long_Integer;
   begin
      Out_Err := False;
      while Got < Count and then G_Files (Slot).Pb_Len > 0 loop
         G_Files (Slot).Pb_Len := G_Files (Slot).Pb_Len - 1;
         Ada_Pir_Store_U8 (Dst + Got, G_Files (Slot).Pb (G_Files (Slot).Pb_Len));
         Got := Got + 1;
      end loop;
      while Got < Count loop
         N := Pir_Os_Fd_Read (G_Files (Slot).Fd, Dst + Got, Count - Got);
         if N < 0 then
            Out_Got := Got;
            Out_Err := True;
            return;
         elsif N = 0 then
            exit;
         end if;
         Got := Got + N;
      end loop;
      Out_Got := Got;
   end Bio_Read_Exact;

   procedure Bio_Skip_Forward (Slot : Integer; Count : Long_Integer) is
      Rem_C : Long_Integer := Count;
      Pos   : Long_Integer;
   begin
      while Rem_C > 0 and then G_Files (Slot).Pb_Len > 0 loop
         G_Files (Slot).Pb_Len := G_Files (Slot).Pb_Len - 1;
         Rem_C := Rem_C - 1;
      end loop;
      if Rem_C > 0 then
         Pos := Pir_Os_Fd_Seek (G_Files (Slot).Fd, Rem_C, PIR_SEEK_CUR);
      end if;
   end Bio_Skip_Forward;

   procedure Bio_Read_Into_Safe (Slot : Integer; Item : Long_Integer; Elem_Sz : Long_Integer) is
      Stack_Tmp : array (0 .. 255) of Character;
      Tmp       : Long_Integer;
      Got       : Long_Integer := 0;
      Err       : Boolean := False;
   begin
      if Elem_Sz <= 0 then
         return;
      end if;
      if Elem_Sz <= 256 then
         Tmp := Long_Integer (Stack_Tmp (0)'Address);
      else
         Tmp := Pir_Os_Alloc (Elem_Sz);
         if Tmp = 0 then
            Io_Raise (EXC_STORAGE_ERROR);
         end if;
      end if;
      Bio_Read_Exact (Slot, Tmp, Elem_Sz, Got, Err);
      if Err or else Got /= Elem_Sz then
         if Tmp /= Long_Integer (Stack_Tmp (0)'Address) then
            Pir_Os_Free (Tmp);
         end if;
         if Err then
            Io_Raise (EXC_DEVICE_ERROR);
         else
            Io_Raise (EXC_END_ERROR);
         end if;
      end if;
      Ada_Pir_Memcpy (Item, Tmp, Elem_Sz);
      if Tmp /= Long_Integer (Stack_Tmp (0)'Address) then
         Pir_Os_Free (Tmp);
      end if;
   end Bio_Read_Into_Safe;

   procedure Bio_Write_Exact (Slot : Integer; Src : Long_Integer; Count : Long_Integer) is
      Off   : Long_Integer := 0;
      Rem_B : Long_Integer := Count;
      W     : Long_Integer;
   begin
      while Rem_B > 0 loop
         W := Pir_Os_Fd_Write (G_Files (Slot).Fd, Src + Off, Rem_B);
         if W <= 0 then
            Io_Raise (EXC_DEVICE_ERROR);
         end if;
         Off   := Off + W;
         Rem_B := Rem_B - W;
      end loop;
   end Bio_Write_Exact;

   procedure Bio_Read_Elem (Slot : Integer; Item : Long_Integer; Elem_Sz : Long_Integer) is
      Zero_Mark : Character := ASCII.NUL;
   begin
      if Elem_Sz > 0 then
         Bio_Read_Into_Safe (Slot, Item, Elem_Sz);
      else
         Bio_Read_Into_Safe (Slot, Long_Integer (Zero_Mark'Address), 1);
      end if;
   end Bio_Read_Elem;

   procedure Bio_Write_Elem (Slot : Integer; Item : Long_Integer; Elem_Sz : Long_Integer) is
      Zero_Mark : Character := ASCII.NUL;
   begin
      if Elem_Sz > 0 then
         Bio_Write_Exact (Slot, Item, Elem_Sz);
      else
         Bio_Write_Exact (Slot, Long_Integer (Zero_Mark'Address), 1);
      end if;
   end Bio_Write_Elem;

   procedure Seq_Read (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer) is
      Slot : constant Integer := Acquire_Bin_File (F_Ptr, True, 0, -1);
   begin
      Bio_Read_Elem (Slot, Item, Elem_Sz);
      Release_Open_File (Slot);
   end Seq_Read;

   procedure Seq_Write (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer) is
      Slot : constant Integer := Acquire_Bin_File (F_Ptr, False, 1, -1);
   begin
      Bio_Write_Elem (Slot, Item, Elem_Sz);
      Release_Open_File (Slot);
   end Seq_Write;

   procedure Seq_Read_Framed_Nd
     (F_Ptr : Long_Integer; Item : Long_Integer;
      Ndims : Integer; Lens : Long_Integer; Elem_Sz : Long_Integer)
   is
      Slot         : constant Integer := Acquire_Bin_File (F_Ptr, True, 0, -1);
      F_Nd         : Integer := 0;
      Got          : Long_Integer := 0;
      Err          : Boolean := False;
      F_Lens_Stack : array (0 .. 15) of Long_Integer;
      F_Lens       : Long_Integer := 0;
      F_Sz         : Long_Integer := 0;
      Bytes_L      : Long_Integer;
      Mismatch     : Boolean;

      procedure Free_F_Lens is
      begin
         if F_Lens /= 0 and then F_Lens /= Long_Integer (F_Lens_Stack (0)'Address) then
            Pir_Os_Free (F_Lens);
         end if;
      end Free_F_Lens;
   begin
      Bio_Read_Exact (Slot, Long_Integer (F_Nd'Address), 4, Got, Err);
      if Err then
         Io_Raise (EXC_DEVICE_ERROR);
      elsif Got /= 4 then
         Io_Raise (EXC_END_ERROR);
      end if;
      if F_Nd <= 0 or else F_Nd > 1024 then
         Io_Raise (EXC_DATA_ERROR);
      end if;
      Bytes_L := Long_Integer (F_Nd) * 8;
      if F_Nd <= 16 then
         F_Lens := Long_Integer (F_Lens_Stack (0)'Address);
      else
         F_Lens := Pir_Os_Alloc (Bytes_L);
         if F_Lens = 0 then
            Io_Raise (EXC_STORAGE_ERROR);
         end if;
      end if;
      Bio_Read_Exact (Slot, F_Lens, Bytes_L, Got, Err);
      if Err or else Got /= Bytes_L then
         Free_F_Lens;
         if Err then Io_Raise (EXC_DEVICE_ERROR); else Io_Raise (EXC_DATA_ERROR); end if;
      end if;
      Bio_Read_Exact (Slot, Long_Integer (F_Sz'Address), 8, Got, Err);
      if Err or else Got /= 8 then
         Free_F_Lens;
         if Err then Io_Raise (EXC_DEVICE_ERROR); else Io_Raise (EXC_DATA_ERROR); end if;
      end if;
      Mismatch := (F_Nd /= Ndims) or else (F_Sz /= Elem_Sz) or else (Lens = 0);
      if not Mismatch then
         for I in 0 .. Ndims - 1 loop
            if Ada_Pir_Load_I64 (F_Lens + Long_Integer (I) * 8) /= Ada_Pir_Load_I64 (Lens + Long_Integer (I) * 8) then
               Mismatch := True;
               exit;
            end if;
         end loop;
      end if;
      Free_F_Lens;
      if Mismatch then
         if F_Sz > 0 then
            Bio_Skip_Forward (Slot, F_Sz);
         end if;
         Io_Raise (EXC_DATA_ERROR);
      end if;
      Bio_Read_Into_Safe (Slot, Item, Elem_Sz);
      Release_Open_File (Slot);
   end Seq_Read_Framed_Nd;

   procedure Seq_Write_Framed_Nd
     (F_Ptr : Long_Integer; Item : Long_Integer;
      Ndims : Integer; Lens : Long_Integer; Elem_Sz : Long_Integer)
   is
      Slot    : constant Integer := Acquire_Bin_File (F_Ptr, False, 1, -1);
      Nd      : Integer := Ndims;
      Sz      : Long_Integer := Elem_Sz;
      Bytes_L : Long_Integer;
   begin
      if Ndims <= 0 or else Lens = 0 or else Elem_Sz < 0 then
         Io_Raise (EXC_DEVICE_ERROR);
      end if;
      Bytes_L := Long_Integer (Ndims) * 8;
      Bio_Write_Exact (Slot, Long_Integer (Nd'Address), 4);
      Bio_Write_Exact (Slot, Lens, Bytes_L);
      Bio_Write_Exact (Slot, Long_Integer (Sz'Address), 8);
      if Elem_Sz > 0 then
         Bio_Write_Exact (Slot, Item, Elem_Sz);
      end if;
      Release_Open_File (Slot);
   end Seq_Write_Framed_Nd;

   function Seq_Eof (F_Ptr : Long_Integer) return Boolean is
      Slot : constant Integer := Acquire_Bin_File (F_Ptr, True, 0, -1);
      Ch   : Character := ASCII.NUL;
      N    : Long_Integer;
      Res  : Boolean;
   begin
      if G_Files (Slot).Pb_Len > 0 then
         Res := False;
      else
         N := Pir_Os_Fd_Read (G_Files (Slot).Fd, Long_Integer (Ch'Address), 1);
         if N <= 0 then
            Res := True;
         else
            Tio_Ungetc (Slot, Character'Pos (Ch));
            Res := False;
         end if;
      end if;
      Release_Open_File (Slot);
      return Res;
   end Seq_Eof;

   function Dir_Seek_Elem_Locked
     (Slot : Integer; Elem_Sz : Long_Integer;
      Pos_In : Long_Integer; Has_Pos : Integer; Is_Write : Boolean)
      return Long_Integer
   is
      Idx     : Long_Integer;
      Disk_Sz : Long_Integer := Elem_Sz;
   begin
      if Disk_Sz <= 0 then
         Disk_Sz := 1;
      end if;
      if not Is_Write then
         Refresh_Dir_Size (Slot, Disk_Sz);
      end if;
      Idx := G_Files (Slot).Dir_Index;
      if Has_Pos /= 0 then
         G_Files (Slot).Dir_Index := Pos_In;
         Idx := Pos_In;
      end if;
      if Is_Write then
         if Idx < 1 then
            Io_Raise (EXC_CONSTRAINT_ERROR);
         end if;
         if Idx > Long_Integer (Integer'Last) then
            Io_Raise (EXC_USE_ERROR);
         end if;
      else
         if Idx < 1 or else Idx > G_Files (Slot).Dir_Size then
            Io_Raise (EXC_END_ERROR);
         end if;
      end if;
      if Ada_Pir_U64_Lt (Long_Integer'Last / Disk_Sz, Idx - 1) /= 0 then
         Io_Raise (EXC_USE_ERROR);
      end if;
      Io_Discard_Read (Slot);
      if Pir_Os_Fd_Seek (G_Files (Slot).Fd, (Idx - 1) * Disk_Sz, PIR_SEEK_SET) < 0 then
         Io_Raise (EXC_DEVICE_ERROR);
      end if;
      return Idx;
   end Dir_Seek_Elem_Locked;

   procedure Dir_Read
     (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer;
      From_Pos : Long_Integer; Has_Pos : Integer)
   is
      Slot : Integer;
      Idx  : Long_Integer;
   begin
      if Has_Pos /= 0 and then From_Pos < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Bin_File (F_Ptr, True, -1, 2);
      Idx  := Dir_Seek_Elem_Locked (Slot, Elem_Sz, From_Pos, Has_Pos, False);
      Bio_Read_Elem (Slot, Item, Elem_Sz);
      if Idx < Long_Integer'Last then
         G_Files (Slot).Dir_Index := Idx + 1;
      end if;
      Release_Open_File (Slot);
   end Dir_Read;

   procedure Dir_Write
     (F_Ptr : Long_Integer; Item : Long_Integer; Elem_Sz : Long_Integer;
      To_Pos : Long_Integer; Has_Pos : Integer)
   is
      Slot    : Integer;
      Idx     : Long_Integer;
      Disk_Sz : Long_Integer := Elem_Sz;
   begin
      if Has_Pos /= 0 and then To_Pos < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Bin_File (F_Ptr, False, -1, 0);
      if Disk_Sz <= 0 then
         Disk_Sz := 1;
      end if;
      Idx := Dir_Seek_Elem_Locked (Slot, Disk_Sz, To_Pos, Has_Pos, True);
      G_Files (Slot).Elem_Sz := Disk_Sz;
      Bio_Write_Elem (Slot, Item, Elem_Sz);
      if Idx > G_Files (Slot).Dir_Size then
         G_Files (Slot).Dir_Size := Idx;
      end if;
      if Idx < Long_Integer'Last then
         G_Files (Slot).Dir_Index := Idx + 1;
      end if;
      Release_Open_File (Slot);
   end Dir_Write;

   procedure Dir_Set_Index (F_Ptr : Long_Integer; To_Pos : Long_Integer) is
      Slot : Integer;
   begin
      if To_Pos < 1 then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Slot := Acquire_Bin_File (F_Ptr, False, -1, -1);
      G_Files (Slot).Dir_Index := To_Pos;
      Release_Open_File (Slot);
   end Dir_Set_Index;

   function Dir_Index (F_Ptr : Long_Integer) return Integer is
      Slot : constant Integer := Acquire_Bin_File (F_Ptr, False, -1, -1);
      Res  : Integer;
   begin
      if G_Files (Slot).Dir_Index > Long_Integer (Integer'Last) then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Res := Integer (G_Files (Slot).Dir_Index);
      Release_Open_File (Slot);
      return Res;
   end Dir_Index;

   function Dir_Size (F_Ptr : Long_Integer) return Integer is
      Slot : constant Integer := Acquire_Bin_File (F_Ptr, True, -1, -1);
      Res  : Integer;
   begin
      Refresh_Dir_Size (Slot, 0);
      if G_Files (Slot).Dir_Size > Long_Integer (Integer'Last) then
         Io_Raise (EXC_CONSTRAINT_ERROR);
      end if;
      Res := Integer (G_Files (Slot).Dir_Size);
      Release_Open_File (Slot);
      return Res;
   end Dir_Size;

   function Dir_Eof (F_Ptr : Long_Integer) return Boolean is
      Slot : constant Integer := Acquire_Bin_File (F_Ptr, True, -1, 2);
      Res  : Boolean;
   begin
      Refresh_Dir_Size (Slot, 0);
      Res := G_Files (Slot).Dir_Index > G_Files (Slot).Dir_Size;
      Release_Open_File (Slot);
      return Res;
   end Dir_Eof;

   procedure Llio_Send (Dev : Integer; Data : Long_Integer) is
   begin
      null;
   end Llio_Send;

   procedure Llio_Recv (Dev : Integer; Data : Long_Integer) is
   begin
      null;
   end Llio_Recv;

end Ada_Rt_Io;
