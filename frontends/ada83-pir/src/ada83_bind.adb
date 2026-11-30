-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

-- ada83_bind — Ada 83 Program Library Binder (LRM Chapter 10)
-- Validates library consistency (LRM 10.3/10.5), selects live .o files,
-- and emits binder_main.pir with topological elaboration order.

with Ada.Command_Line;
with Ada.Exceptions;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Text_IO;
with Lib_Binder;

procedure Ada83_Bind is
   Lib_Dir       : Unbounded_String := To_Unbounded_String ("ADA__LIB");
   Main_Unit     : Unbounded_String := Null_Unbounded_String;
   Main_Obj      : Unbounded_String := Null_Unbounded_String;
   Target_Triple : Unbounded_String := To_Unbounded_String ("aarch64-apple-darwin");
   Pir_Out       : Unbounded_String := Null_Unbounded_String;
   Objs_Out      : Unbounded_String := Null_Unbounded_String;
   Check_Only    : Boolean := False;
   Skip_Checks   : Boolean := False;
   Failed        : Boolean := False;
   OK            : Boolean := False;

   I : Natural := 1;

   procedure Print_Usage is
   begin
      Ada.Text_IO.Put_Line
        (Ada.Text_IO.Standard_Error,
         "Usage: ada83_bind [--lib=<dir>] [--main=<unit>] [--main-obj=<o>] " &
         "[--target=<triple>] [--emit-pir=<pir>] [--objs-out=<txt>] [--check-only] [--skip-checks]");
   end Print_Usage;

   function Match_Opt
     (Arg         : String;
      Opt_Name    : String;
      Out_Val     : in out Unbounded_String;
      Allow_Empty : Boolean := True) return Boolean
   is
      Eq_Prefix : constant String := Opt_Name & "=";
      Raw_Val   : Unbounded_String;
      Err_Opt   : Unbounded_String;
   begin
      if Arg = Opt_Name then
         if I + 1 > Ada.Command_Line.Argument_Count then
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada83_bind: missing value for " & Opt_Name);
            Failed := True;
            return True;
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
         return False;
      end if;
      if not Allow_Empty and then Length (Raw_Val) = 0 then
         Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada83_bind: empty value for " & To_String (Err_Opt));
         Failed := True;
         return True;
      end if;
      Out_Val := Raw_Val;
      return True;
   end Match_Opt;
begin
   while I <= Ada.Command_Line.Argument_Count loop
      declare
         Arg : constant String := Ada.Command_Line.Argument (I);
      begin
         if Arg = "-h" or else Arg = "--help" then
            Print_Usage;
            Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Success);
            return;
         elsif Arg = "--check-only" then
            Check_Only := True;
         elsif Arg = "--skip-checks" then
            Skip_Checks := True;
         elsif Match_Opt (Arg, "--lib", Lib_Dir, Allow_Empty => False)
           or else Match_Opt (Arg, "--main", Main_Unit)
           or else Match_Opt (Arg, "--main-obj", Main_Obj)
           or else Match_Opt (Arg, "--target", Target_Triple, Allow_Empty => False)
           or else Match_Opt (Arg, "--emit-pir", Pir_Out)
           or else Match_Opt (Arg, "--objs-out", Objs_Out)
         then
            if Failed then
               Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
               return;
            end if;
         else
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada83_bind: unknown option: " & Arg);
            Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
            return;
         end if;
      end;
      I := I + 1;
   end loop;

   Lib_Binder.Bind_Library
     (Lib_Dir       => To_String (Lib_Dir),
      Main_Unit     => To_String (Main_Unit),
      Target_Triple => To_String (Target_Triple),
      Pir_Out_Path  => To_String (Pir_Out),
      Objs_Out_Path => To_String (Objs_Out),
      Check_Only    => Check_Only,
      Skip_Checks   => Skip_Checks,
      Success       => OK,
      Main_Obj      => To_String (Main_Obj));

   if not OK then
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
   end if;
exception
   when E : others =>
      Ada.Text_IO.Put_Line
        (Ada.Text_IO.Standard_Error,
         "ada83_bind: internal error: " & Ada.Exceptions.Exception_Information (E));
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
end Ada83_Bind;
