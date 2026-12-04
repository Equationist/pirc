-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ada95c — Ada 95 (ISO/IEC 8652:1995) to PIR v1.0.0 compiler CLI.

with Ada.Command_Line;
with Ada.Exceptions;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Text_IO;
with A95_Ids; use A95_Ids;
with A95_Diag;
with A95_Parser;
with A95_Sem;
with A95_CG_State;
with A95_CG_Stmt;
with A95_Lib;
with Asis;
with Asis.Ada_Environments;
with Asis.Implementation;
with Asis.Store;
with Pir_Emit;

procedure Ada95c is

   package Str_Vecs renames Asis.Store.Str_Vecs;

   Target_Triple : Unbounded_String := To_Unbounded_String ("aarch64-apple-darwin");
   Ptr_Bytes_Str : Unbounded_String := To_Unbounded_String ("8");
   Ptr_Bytes     : Positive := 8;
   Enable_Checks : Boolean := True;
   Emit_Main     : Boolean := True;
   Check_Only    : Boolean := False;
   Dump_Asis     : Boolean := False;
   Lib_Dir       : Unbounded_String := To_Unbounded_String ("ADA95__LIB");
   Rtl_Dir       : Unbounded_String := Null_Unbounded_String;
   Record_Obj    : Unbounded_String := Null_Unbounded_String;
   Output_Path   : Unbounded_String := Null_Unbounded_String;
   Sources       : Str_Vecs.Vector;
   Failed        : Boolean := False;
   I             : Natural := 1;

   procedure Print_Usage is
   begin
      Ada.Text_IO.Put_Line
        (Ada.Text_IO.Standard_Error,
         "Usage: ada95c [--target=<triple>] [--checks|--no-checks] [--main|--no-main] " &
         "[--check-only] [--dump-asis] [--lib=<dir>] [--rtl=<dir>] [--record-obj=<path>] " &
         "[-o <path>] <source.ada ...>");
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
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95c: missing value for " & Opt_Name);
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
         Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95c: empty value for " & To_String (Err_Opt));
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
         elsif Arg = "--checks" then
            Enable_Checks := True;
         elsif Arg = "--no-checks" then
            Enable_Checks := False;
         elsif Arg = "--main" then
            Emit_Main := True;
         elsif Arg = "--no-main" then
            Emit_Main := False;
         elsif Arg = "--check-only" then
            Check_Only := True;
         elsif Arg = "--dump-asis" then
            Dump_Asis := True;
         else
            Match_Opt (Arg, "--target", Target_Triple, Matched, Allow_Empty => False);
            if not Matched then
               Match_Opt (Arg, "--ptr-bytes", Ptr_Bytes_Str, Matched, Allow_Empty => False);
            end if;
            if not Matched then
               Match_Opt (Arg, "--lib", Lib_Dir, Matched, Allow_Empty => False);
            end if;
            if not Matched then
               Match_Opt (Arg, "--rtl", Rtl_Dir, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--record-obj", Record_Obj, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "-o", Output_Path, Matched, Allow_Empty => False);
            end if;

            if Matched then
               if Failed then
                  Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
                  return;
               end if;
            elsif Arg'Length > 0 and then Arg (Arg'First) = '-' then
               Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95c: unknown option: " & Arg);
               Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
               return;
            else
               Str_Vecs.Append (Sources, To_Unbounded_String (Arg));
            end if;
         end if;
      end;
      I := I + 1;
   end loop;

   if To_String (Ptr_Bytes_Str) = "4" then
      Ptr_Bytes := 4;
   elsif To_String (Ptr_Bytes_Str) = "8" then
      Ptr_Bytes := 8;
   elsif To_String (Ptr_Bytes_Str) = "2" then
      Ptr_Bytes := 2;
   else
      Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95c: unsupported --ptr-bytes: " & To_String (Ptr_Bytes_Str));
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
      return;
   end if;

   if Str_Vecs.Is_Empty (Sources) then
      Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95c: no input source files");
      Print_Usage;
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
      return;
   end if;

   Asis.Implementation.Initialize;

   declare
      Asis_Ctx  : Asis.Context;
      Ctx_Id    : Context_Id;
      Diags     : aliased A95_Diag.Diag_Bag;
      All_Units : Asis.Store.Unit_Vecs.Vector;
      Sem       : A95_Sem.Sem_Context;
      CG        : A95_CG_State.Context;

      procedure Cleanup_Asis is
      begin
         if Asis.Ada_Environments.Is_Open (Asis_Ctx) then
            Asis.Ada_Environments.Close (Asis_Ctx);
         end if;
         if Asis.Ada_Environments.Has_Associations (Asis_Ctx) then
            Asis.Ada_Environments.Dissociate (Asis_Ctx);
         end if;
         if Asis.Implementation.Is_Initialized then
            Asis.Implementation.Finalize;
         end if;
      end Cleanup_Asis;
   begin
      Asis.Ada_Environments.Associate
        (The_Context => Asis_Ctx,
         Name        => "ada95c",
         Parameters  => Asis.Store.To_Wide (To_String (Lib_Dir)));
      Asis.Ada_Environments.Open (Asis_Ctx);
      Ctx_Id := Asis.Store.Get_Context_Id (Asis_Ctx);
      Asis.Store.Set_Context_Lib_Dir (Ctx_Id, To_String (Lib_Dir));

      -- Parse all source files
      for SI in 1 .. Natural (Str_Vecs.Length (Sources)) loop
         declare
            Src        : constant Unbounded_String := Str_Vecs.Element (Sources, SI);
            File_Units : Asis.Store.Unit_Vecs.Vector;
         begin
            A95_Parser.Parse_File
              (Ctx         => Ctx_Id,
               Source_File => To_String (Src),
               Origin      => Asis.An_Application_Unit,
               Units       => File_Units,
               Diags       => Diags);
            for UI in 1 .. Natural (Asis.Store.Unit_Vecs.Length (File_Units)) loop
               Asis.Store.Unit_Vecs.Append
                 (All_Units, Asis.Store.Unit_Vecs.Element (File_Units, UI));
            end loop;
         end;
      end loop;

      if A95_Diag.Has_Errors (Diags) then
         A95_Diag.Print_All (Diags);
         Cleanup_Asis;
         Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
         return;
      end if;

      -- Semantic analysis
      A95_Sem.Init_Sem
        (S       => Sem,
         Ctx     => Ctx_Id,
         Lib_Dir => To_String (Lib_Dir),
         Rtl_Dir => To_String (Rtl_Dir),
         Diags   => Diags'Unchecked_Access);
      A95_Sem.Analyze_Units (Sem, All_Units);

      if A95_Diag.Has_Errors (Diags) then
         A95_Diag.Print_All (Diags);
         Cleanup_Asis;
         Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
         return;
      end if;

      if Diags.Warning_Count > 0 then
         A95_Diag.Print_All (Diags);
      end if;

      if Dump_Asis then
         for UI in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_Units)) loop
            Asis.Store.Dump_Tree
              (Asis.Store.Get_Unit (Asis.Store.Unit_Vecs.Element (All_Units, UI)).Unit_Decl);
         end loop;
      end if;

      if Check_Only then
         Cleanup_Asis;
         Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Success);
         return;
      end if;

      -- PIR Code Generation
      A95_CG_State.Init_Context
        (Ctx           => CG,
         Sem           => Sem,
         Target_Triple => To_String (Target_Triple),
         Enable_Checks => Enable_Checks,
         Emit_Main     => Emit_Main,
         Ptr_Bytes     => Ptr_Bytes);

      for UI in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_Units)) loop
         A95_CG_Stmt.Emit_Unit (CG, Asis.Store.Unit_Vecs.Element (All_Units, UI));
      end loop;

      Pir_Emit.Write_Module (CG.E, To_String (Output_Path));

      if Length (Record_Obj) > 0 then
         for UI in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_Units)) loop
            A95_Lib.Record_Unit
              (Asis.Store.Unit_Vecs.Element (All_Units, UI),
               To_String (Record_Obj),
               To_String (Lib_Dir));
         end loop;
      end if;

      Cleanup_Asis;
   exception
      when others =>
         Cleanup_Asis;
         raise;
   end;
exception
   when E : others =>
      Ada.Text_IO.Put_Line
        (Ada.Text_IO.Standard_Error,
         "ada95c: internal error: " & Ada.Exceptions.Exception_Information (E));
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
end Ada95c;
