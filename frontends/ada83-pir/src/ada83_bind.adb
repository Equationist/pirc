-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

-- ada83_bind -- Ada 83 Program Library Binder (LRM Chapter 10)
-- Validates library consistency (LRM 10.3/10.5), selects live .o files,
-- and emits binder_main.pir with topological elaboration order.

with A83_OS;
with A83_Strings; use A83_Strings;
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
      A83_OS.Put_Err_Line
        ("Usage: ada83_bind [--lib=<dir>] [--main=<unit>] [--main-obj=<o>] " &
         "[--target=<triple>] [--emit-pir=<pir>] [--objs-out=<txt>] [--check-only] [--skip-checks]");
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
      if Arg = Opt_Name then
         if I + 1 > A83_OS.Argument_Count then
            A83_OS.Put_Err_Line ("ada83_bind: missing value for " & Opt_Name);
            Failed := True;
            Matched := True;
            return;
         end if;
         I := I + 1;
         Raw_Val := To_Unbounded_String (A83_OS.Argument (I));
         Err_Opt := To_Unbounded_String (Opt_Name);
      elsif Arg'Length >= Eq_Prefix'Length
        and then Arg (Arg'First .. Arg'First + Eq_Prefix'Length - 1) = Eq_Prefix
      then
         Raw_Val := To_Unbounded_String (Arg (Arg'First + Eq_Prefix'Length .. Arg'Last));
         Err_Opt := To_Unbounded_String (Eq_Prefix);
      else
         Matched := False;
         return;
      end if;
      if not Allow_Empty and then Length (Raw_Val) = 0 then
         A83_OS.Put_Err_Line ("ada83_bind: empty value for " & To_String (Err_Opt));
         Failed := True;
         Matched := True;
         return;
      end if;
      Out_Val := Raw_Val;
      Matched := True;
   end Match_Opt;
begin
   while I <= A83_OS.Argument_Count loop
      declare
         Arg     : constant String := A83_OS.Argument (I);
         Matched : Boolean := False;
      begin
         if Arg = "-h" or else Arg = "--help" then
            Print_Usage;
            A83_OS.Set_Exit_Status (A83_OS.Success);
            return;
         elsif Arg = "--check-only" then
            Check_Only := True;
         elsif Arg = "--skip-checks" then
            Skip_Checks := True;
         else
            Match_Opt (Arg, "--lib", Lib_Dir, Matched, Allow_Empty => False);
            if not Matched then
               Match_Opt (Arg, "--main", Main_Unit, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--main-obj", Main_Obj, Matched);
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
                  A83_OS.Set_Exit_Status (A83_OS.Failure);
                  return;
               end if;
            else
               A83_OS.Put_Err_Line ("ada83_bind: unknown option: " & Arg);
               A83_OS.Set_Exit_Status (A83_OS.Failure);
               return;
            end if;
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
      A83_OS.Set_Exit_Status (A83_OS.Failure);
   end if;
exception
   when others =>
      A83_OS.Put_Err_Line ("ada83_bind: internal error (unhandled exception)");
      A83_OS.Set_Exit_Status (A83_OS.Failure);
end Ada83_Bind;
