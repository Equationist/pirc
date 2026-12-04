-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Interfaces;
with System;

package body A95_OS is

   use type Interfaces.Integer_64;

   function C_Path_Exists (Path : System.Address) return Integer;
   pragma Import (C, C_Path_Exists, "__pir_os_path_exists");

   function C_Mkdir_P (Path : System.Address) return Integer;
   pragma Import (C, C_Mkdir_P, "__pir_os_mkdir_p");

   function C_Getcwd (Buf : System.Address; Cap : Interfaces.Integer_64) return Integer;
   pragma Import (C, C_Getcwd, "__pir_os_getcwd");

   function C_Getenv
     (Name : System.Address;
      Buf  : System.Address;
      Cap  : Interfaces.Integer_64) return Interfaces.Integer_64;
   pragma Import (C, C_Getenv, "__pir_os_getenv");

   function C_Spawn (Prog : System.Address; Argv : System.Address) return Integer;
   pragma Import (C, C_Spawn, "__pir_os_spawn");

   function Path_Is_File (Path : String) return Boolean is
      CStr : String (1 .. Path'Length + 1);
   begin
      if Path'Length = 0 then
         return False;
      end if;
      CStr (1 .. Path'Length) := Path;
      CStr (CStr'Last) := ASCII.NUL;
      return C_Path_Exists (CStr (1)'Address) = 1;
   end Path_Is_File;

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
      pragma Unreferenced (RC);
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
      end;
   end Create_Path;

   function Current_Directory return String is
      Buf : String (1 .. 4096);
      Len : constant Integer := C_Getcwd (Buf (1)'Address, Interfaces.Integer_64 (Buf'Length));
   begin
      if Len <= 0 then
         return ".";
      end if;
      return Buf (1 .. Natural (Len));
   end Current_Directory;

   function Normalize_Abs_Path (Raw : String) return String is
      type Idx_Arr is array (1 .. Raw'Length + 1) of Positive;
      Seg_S  : Idx_Arr;
      Seg_E  : Idx_Arr;
      N_Segs : Natural := 0;
      I      : Integer := Raw'First;
      Res    : String (1 .. Raw'Length + 1);
      Out_P  : Natural := 0;
   begin
      while I <= Raw'Last loop
         while I <= Raw'Last and then Raw (I) = '/' loop
            I := I + 1;
         end loop;
         exit when I > Raw'Last;
         declare
            S : constant Positive := I;
            E : Positive := I;
         begin
            while E < Raw'Last and then Raw (E + 1) /= '/' loop
               E := E + 1;
            end loop;
            declare
               Seg : constant String := Raw (S .. E);
            begin
               if Seg = "." then
                  null;
               elsif Seg = ".." then
                  if N_Segs > 0 then
                     N_Segs := N_Segs - 1;
                  end if;
               else
                  N_Segs := N_Segs + 1;
                  Seg_S (N_Segs) := S;
                  Seg_E (N_Segs) := E;
               end if;
            end;
            I := E + 1;
         end;
      end loop;
      if N_Segs = 0 then
         return "/";
      end if;
      for K in 1 .. N_Segs loop
         Out_P := Out_P + 1;
         Res (Out_P) := '/';
         declare
            L : constant Natural := Seg_E (K) - Seg_S (K) + 1;
         begin
            Res (Out_P + 1 .. Out_P + L) := Raw (Seg_S (K) .. Seg_E (K));
            Out_P := Out_P + L;
         end;
      end loop;
      return Res (1 .. Out_P);
   end Normalize_Abs_Path;

   function Full_Name (Path : String) return String is
   begin
      if Path'Length = 0 then
         declare
            Cwd : constant String := Current_Directory;
         begin
            if Cwd'Length > 0 and then Cwd (Cwd'First) = '/' then
               return Normalize_Abs_Path (Cwd);
            end if;
            return Cwd;
         end;
      end if;
      if Path (Path'First) = '/' then
         return Normalize_Abs_Path (Path);
      end if;
      declare
         Cwd : constant String := Current_Directory;
      begin
         if Cwd = "/" then
            return Normalize_Abs_Path ("/" & Path);
         elsif Cwd'Length > 0 and then Cwd (Cwd'First) = '/' then
            return Normalize_Abs_Path (Cwd & "/" & Path);
         else
            return Cwd & "/" & Path;
         end if;
      end;
   end Full_Name;

   function Containing_Directory (Path : String) return String is
      Last : Integer := Path'Last;
   begin
      if Path'Length = 0 then
         return ".";
      end if;
      while Last > Path'First and then Path (Last) = '/' loop
         Last := Last - 1;
      end loop;
      if Last = Path'First and then Path (Last) = '/' then
         return "/";
      end if;
      for I in reverse Path'First .. Last loop
         if Path (I) = '/' then
            declare
               Sep : Integer := I;
            begin
               while Sep > Path'First and then Path (Sep - 1) = '/' loop
                  Sep := Sep - 1;
               end loop;
               if Sep = Path'First then
                  return "/";
               end if;
               return Path (Path'First .. Sep - 1);
            end;
         end if;
      end loop;
      return ".";
   end Containing_Directory;

   function Locate_Exec_On_Path (Cmd : String) return String is
      Env_Name : constant String (1 .. 5) := "PATH" & ASCII.NUL;
      Buf      : String (1 .. 8192);
      Len      : Interfaces.Integer_64;
      Start_P  : Positive := 1;
      Actual   : Natural;
   begin
      if Cmd'Length = 0 then
         return "";
      end if;
      for I in Cmd'Range loop
         if Cmd (I) = '/' then
            if Path_Is_File (Cmd) then
               return Cmd;
            else
               return "";
            end if;
         end if;
      end loop;
      Len := C_Getenv (Env_Name (1)'Address, Buf (1)'Address, Interfaces.Integer_64 (Buf'Length));
      if Len <= 0 then
         return "";
      end if;
      if Len >= Interfaces.Integer_64 (Buf'Length) then
         Actual := Buf'Length - 1;
      else
         Actual := Natural (Len);
      end if;
      loop
         declare
            End_P : Natural := Start_P;
         begin
            while End_P <= Actual and then Buf (End_P) /= ':' loop
               End_P := End_P + 1;
            end loop;
            if End_P > Start_P then
               declare
                  Dir  : constant String := Buf (Start_P .. End_P - 1);
                  Cand : constant String := Dir & "/" & Cmd;
               begin
                  if Path_Is_File (Cand) then
                     return Cand;
                  end if;
               end;
            else
               declare
                  Cand : constant String := "./" & Cmd;
               begin
                  if Path_Is_File (Cand) then
                     return Cand;
                  end if;
               end;
            end if;
            exit when End_P > Actual;
            Start_P := End_P + 1;
         end;
      end loop;
      return "";
   end Locate_Exec_On_Path;

   function Spawn_5
     (Prog : String;
      Arg1 : String;
      Arg2 : String;
      Arg3 : String;
      Arg4 : String;
      Arg5 : String) return Integer
   is
      type Addr_Array is array (0 .. 6) of System.Address;
      pragma Convention (C, Addr_Array);

      P_Buf : String (1 .. Prog'Length + 1);
      A1_B  : String (1 .. Arg1'Length + 1);
      A2_B  : String (1 .. Arg2'Length + 1);
      A3_B  : String (1 .. Arg3'Length + 1);
      A4_B  : String (1 .. Arg4'Length + 1);
      A5_B  : String (1 .. Arg5'Length + 1);
      Argv  : Addr_Array;
   begin
      P_Buf (1 .. Prog'Length) := Prog;
      P_Buf (P_Buf'Last) := ASCII.NUL;
      A1_B (1 .. Arg1'Length) := Arg1;
      A1_B (A1_B'Last) := ASCII.NUL;
      A2_B (1 .. Arg2'Length) := Arg2;
      A2_B (A2_B'Last) := ASCII.NUL;
      A3_B (1 .. Arg3'Length) := Arg3;
      A3_B (A3_B'Last) := ASCII.NUL;
      A4_B (1 .. Arg4'Length) := Arg4;
      A4_B (A4_B'Last) := ASCII.NUL;
      A5_B (1 .. Arg5'Length) := Arg5;
      A5_B (A5_B'Last) := ASCII.NUL;

      Argv (0) := P_Buf (1)'Address;
      Argv (1) := A1_B (1)'Address;
      Argv (2) := A2_B (1)'Address;
      Argv (3) := A3_B (1)'Address;
      Argv (4) := A4_B (1)'Address;
      Argv (5) := A5_B (1)'Address;
      Argv (6) := System.Null_Address;

      return C_Spawn (P_Buf (1)'Address, Argv (0)'Address);
   end Spawn_5;

end A95_OS;
