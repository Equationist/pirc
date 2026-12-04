-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ada95_bind — Ada 95 Program Library Binder (LRM Chapter 10)
-- Validates library consistency, selects live .o files, and emits
-- binder_main.pir with topological elaboration order.

with Ada.Command_Line;
with Ada.Exceptions;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Text_IO;
with A95_Lib;

procedure Ada95_Bind is
   Lib_Dir       : Unbounded_String := To_Unbounded_String ("ADA95__LIB");
   Main_Unit     : Unbounded_String := Null_Unbounded_String;
   Target_Triple : Unbounded_String := To_Unbounded_String ("aarch64-apple-darwin");
   Pir_Out       : Unbounded_String := Null_Unbounded_String;
   Objs_Out      : Unbounded_String := Null_Unbounded_String;
   Failed        : Boolean := False;
   OK            : Boolean := False;

   I : Natural := 1;

   procedure Print_Usage is
   begin
      Ada.Text_IO.Put_Line
        (Ada.Text_IO.Standard_Error,
         "Usage: ada95_bind [--lib=<dir>] [--main=<unit>] [--target=<triple>] " &
         "[--emit-pir=<path>] [--objs-out=<path>]");
   end Print_Usage;

   procedure Match_Opt
     (Arg         : String;
      Opt_Name    : String;
      Out_Val     : in out Unbounded_String;
      Matched     : out Boolean;
      Allow_Empty : Boolean := True)
   is
      Eq_Prefix : constant String := Opt_Name & "=";
      Raw_Val   : Unbounded_String;
      Err_Opt   : Unbounded_String;
   begin
      Matched := False;
      if Arg = Opt_Name then
         if I + 1 > Ada.Command_Line.Argument_Count then
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95_bind: missing value for " & Opt_Name);
            Failed  := True;
            Matched := True;
            return;
         end if;
         I := I + 1;
         Raw_Val := To_Unbounded_String (Ada.Command_Line.Argument (I));
         Err_Opt := To_Unbounded_String (Opt_Name);
      elsif Arg'Length >= Eq_Prefix'Length
        and then Arg (Arg'First .. Arg'First + Eq_Prefix'Length - 1) = Eq_Prefix
      then
         Raw_Val := To_Unbounded_String (Arg (Arg'First + Eq_Prefix'Length .. Arg'Last));
         Err_Opt := To_Unbounded_String (Eq_Prefix);
      else
         return;
      end if;
      if not Allow_Empty and then Length (Raw_Val) = 0 then
         Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95_bind: empty value for " & To_String (Err_Opt));
         Failed  := True;
         Matched := True;
         return;
      end if;
      Out_Val := Raw_Val;
      Matched := True;
   end Match_Opt;
begin
   while I <= Ada.Command_Line.Argument_Count loop
      declare
         Arg     : constant String := Ada.Command_Line.Argument (I);
         Matched : Boolean := False;
      begin
         if Arg = "-h" or else Arg = "--help" then
            Print_Usage;
            Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Success);
            return;
         else
            Match_Opt (Arg, "--lib", Lib_Dir, Matched, Allow_Empty => False);
            if not Matched then
               Match_Opt (Arg, "--main", Main_Unit, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--target", Target_Triple, Matched, Allow_Empty => False);
            end if;
            if not Matched then
               Match_Opt (Arg, "--emit-pir", Pir_Out, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--objs-out", Objs_Out, Matched);
            end if;

            if Matched then
               if Failed then
                  Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
                  return;
               end if;
            else
               Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95_bind: unknown option: " & Arg);
               Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
               return;
            end if;
         end if;
      end;
      I := I + 1;
   end loop;

   A95_Lib.Bind_Library
     (Lib_Dir       => To_String (Lib_Dir),
      Main_Unit     => To_String (Main_Unit),
      Target_Triple => To_String (Target_Triple),
      Pir_Out_Path  => To_String (Pir_Out),
      Objs_Out_Path => To_String (Objs_Out),
      Success       => OK);

   if not OK then
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
   end if;
exception
   when E : others =>
      Ada.Text_IO.Put_Line
        (Ada.Text_IO.Standard_Error,
         "ada95_bind: internal error: " & Ada.Exceptions.Exception_Information (E));
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
end Ada95_Bind;
