-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 OS / CLI / Filesystem / Stderr interface backed by PIR PAL
-- (__pir_os_*) and our Ada 83 runtime (__ada_cmd_*).

with A83_Strings;

package A83_OS is

   Success : constant Integer := 0;
   Failure : constant Integer := 1;

   function Argument_Count return Natural;
   function Argument (Number : Positive) return String;
   procedure Set_Exit_Status (Code : Integer);

   -- Shared CLI option parser supporting both `--opt val` and `--opt=val`
   procedure Match_Opt
     (Prog_Name   : String;
      Arg         : String;
      Arg_Idx     : in out Natural;
      Opt_Name    : String;
      Out_Val     : in out A83_Strings.Unbounded_String;
      Matched     : out Boolean;
      Failed      : in out Boolean;
      Allow_Eq    : Boolean := True;
      Allow_Empty : Boolean := False);

   function Exists (Path : String) return Boolean;
   procedure Create_Path (Path : String);

   procedure Put_Err (Item : String);
   procedure Put_Err_Line (Item : String);
   procedure Put_Out (Item : String);
   procedure Write_File (Path : String; Content : String);

end A83_OS;
