-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with System;

package body A83_OS is

   function C_Arg_Count return Integer;
   pragma Import (C, C_Arg_Count, "__ada_cmd_arg_count");

   function C_Arg_Len (Idx : Integer) return Integer;
   pragma Import (C, C_Arg_Len, "__ada_cmd_arg_len");

   function C_Arg_Copy (Idx : Integer; Buf : System.Address; Max_Len : Integer) return Integer;
   pragma Import (C, C_Arg_Copy, "__ada_cmd_arg_copy");

   procedure C_Set_Exit_Status (Code : Integer);
   pragma Import (C, C_Set_Exit_Status, "__ada_cmd_set_exit_status");

   function C_Path_Exists (Path : System.Address) return Integer;
   pragma Import (C, C_Path_Exists, "__pir_os_path_exists");

   function C_Mkdir_P (Path : System.Address) return Integer;
   pragma Import (C, C_Mkdir_P, "__pir_os_mkdir_p");

   function C_Fd_Open (Path : System.Address; Flags : Integer; Mode : Integer) return Integer;
   pragma Import (C, C_Fd_Open, "__pir_os_fd_open");

   function C_Fd_Close (Fd : Integer) return Integer;
   pragma Import (C, C_Fd_Close, "__pir_os_fd_close");

   function C_Fd_Write (Fd : Integer; Buf : System.Address; Len : Long_Integer) return Long_Integer;
   pragma Import (C, C_Fd_Write, "__pir_os_fd_write");

   function Argument_Count return Natural is
      N : constant Integer := C_Arg_Count;
   begin
      if N < 0 then
         return 0;
      end if;
      return Natural (N);
   end Argument_Count;

   function Argument (Number : Positive) return String is
      L : constant Integer := C_Arg_Len (Integer (Number));
   begin
      if L <= 0 then
         return "";
      end if;
      declare
         Buf : String (1 .. Natural (L));
         Got : Integer;
      begin
         Got := C_Arg_Copy (Integer (Number), Buf (1)'Address, L);
         if Got <= 0 then
            return "";
         end if;
         return Buf (1 .. Natural (Got));
      end;
   end Argument;

   procedure Set_Exit_Status (Code : Integer) is
   begin
      C_Set_Exit_Status (Code);
   end Set_Exit_Status;

   function Exists (Path : String) return Boolean is
   begin
      if Path'Length = 0 then
         return False;
      end if;
      declare
         C_Str : String (1 .. Path'Length + 1);
      begin
         C_Str (1 .. Path'Length) := Path;
         C_Str (C_Str'Last) := ASCII.NUL;
         return C_Path_Exists (C_Str (1)'Address) > 0;
      end;
   end Exists;

   procedure Create_Path (Path : String) is
      RC : Integer;
   begin
      if Path'Length = 0 then
         return;
      end if;
      declare
         C_Str : String (1 .. Path'Length + 1);
      begin
         C_Str (1 .. Path'Length) := Path;
         C_Str (C_Str'Last) := ASCII.NUL;
         RC := C_Mkdir_P (C_Str (1)'Address);
         if RC < 0 then
            null;
         end if;
      end;
   end Create_Path;

   function Write_All (Fd : Integer; Item : String) return Boolean is
      Pos     : Integer := Item'First;
      Rem_Len : Long_Integer;
      W       : Long_Integer;
   begin
      while Pos <= Item'Last loop
         Rem_Len := Long_Integer (Item'Last - Pos + 1);
         W := C_Fd_Write (Fd, Item (Pos)'Address, Rem_Len);
         if W <= 0 then
            return False;
         end if;
         if W >= Rem_Len then
            return True;
         end if;
         Pos := Pos + Integer (W);
      end loop;
      return True;
   end Write_All;

   procedure Put_Err (Item : String) is
      OK : Boolean;
   begin
      OK := Write_All (2, Item);
      if not OK then
         null;
      end if;
   end Put_Err;

   procedure Put_Err_Line (Item : String) is
      OK : Boolean;
   begin
      OK := Write_All (2, Item & ASCII.LF);
      if not OK then
         null;
      end if;
   end Put_Err_Line;

   procedure Put_Out (Item : String) is
      OK : Boolean;
   begin
      OK := Write_All (1, Item);
      if not OK then
         null;
      end if;
   end Put_Out;

   procedure Write_File (Path : String; Content : String) is
      -- PIR_O_WRONLY (2) + PIR_O_CREAT (8) + PIR_O_TRUNC (16) = 26
      Flags : constant Integer := 26;
      Fd    : Integer;
      OK    : Boolean;
      RC    : Integer;
   begin
      if Path'Length = 0 then
         raise Constraint_Error;
      end if;
      declare
         C_Path : String (1 .. Path'Length + 1);
      begin
         C_Path (1 .. Path'Length) := Path;
         C_Path (C_Path'Last) := ASCII.NUL;
         Fd := C_Fd_Open (C_Path (1)'Address, Flags, 8#644#);
      end;
      if Fd < 0 then
         raise Constraint_Error;
      end if;
      OK := Write_All (Fd, Content);
      RC := C_Fd_Close (Fd);
      if not OK or else RC < 0 then
         raise Constraint_Error;
      end if;
   end Write_File;

   procedure Match_Opt
     (Prog_Name   : String;
      Arg         : String;
      Arg_Idx     : in out Natural;
      Opt_Name    : String;
      Out_Val     : in out A83_Strings.Unbounded_String;
      Matched     : out Boolean;
      Failed      : in out Boolean;
      Allow_Eq    : Boolean := True;
      Allow_Empty : Boolean := False)
   is
      Eq_Prefix : constant String := Opt_Name & "=";
      Raw_Val   : A83_Strings.Unbounded_String;
      Err_Opt   : A83_Strings.Unbounded_String;
   begin
      if Arg = Opt_Name then
         if Arg_Idx + 1 > Argument_Count then
            Put_Err_Line (Prog_Name & ": missing value for " & Opt_Name);
            Failed  := True;
            Matched := True;
            return;
         end if;
         Arg_Idx := Arg_Idx + 1;
         Raw_Val := A83_Strings.To_Unbounded_String (Argument (Arg_Idx));
         Err_Opt := A83_Strings.To_Unbounded_String (Opt_Name);
      elsif Allow_Eq and then Arg'Length >= Eq_Prefix'Length
        and then Arg (Arg'First .. Arg'First + Eq_Prefix'Length - 1) = Eq_Prefix
      then
         Raw_Val := A83_Strings.To_Unbounded_String (Arg (Arg'First + Eq_Prefix'Length .. Arg'Last));
         Err_Opt := A83_Strings.To_Unbounded_String (Eq_Prefix);
      else
         Matched := False;
         return;
      end if;
      if not Allow_Empty and then A83_Strings.Length (Raw_Val) = 0 then
         Put_Err_Line (Prog_Name & ": empty value for " & A83_Strings.To_String (Err_Opt));
         Failed  := True;
         Matched := True;
         return;
      end if;
      Out_Val := Raw_Val;
      Matched := True;
   end Match_Opt;

end A83_OS;
