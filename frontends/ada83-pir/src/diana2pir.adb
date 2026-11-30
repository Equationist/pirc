-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Command_Line;
with Ada.Exceptions;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Text_IO;
with USERPK; use USERPK;
with DIANA; use DIANA;
with DIANAMAN; use DIANAMAN;
with DIANATTR; use DIANATTR;
with Diana_Util;
with Pir_Emit;
with Cg_State;
with Cg_Stmt;
with Lib_Binder;

procedure Diana2Pir is
   Target_Triple : Unbounded_String := To_Unbounded_String ("aarch64-apple-darwin");
   Output_Path   : Unbounded_String := Null_Unbounded_String;
   Record_Obj    : Unbounded_String := Null_Unbounded_String;
   Lib_Dir       : Unbounded_String := To_Unbounded_String ("ADA__LIB");
   Enable_Checks : Boolean := True;
   Emit_Main     : Boolean := True;
   Diana_Open    : Boolean := False;
   Failed        : Boolean := False;

   I : Natural := 1;

   procedure Fail_Close (Msg : String) is
   begin
      Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, Msg);
      if Diana_Open then
         CLOSE_DIANA;
         Diana_Open := False;
      end if;
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
   end Fail_Close;

   function Match_Opt
     (Arg         : String;
      Opt_Name    : String;
      Out_Val     : in out Unbounded_String;
      Allow_Eq    : Boolean := True;
      Allow_Empty : Boolean := False) return Boolean
   is
      Eq_Prefix : constant String := Opt_Name & "=";
      Raw_Val   : Unbounded_String;
      Err_Opt   : Unbounded_String;
   begin
      if Arg = Opt_Name then
         if I + 1 > Ada.Command_Line.Argument_Count then
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "diana2pir: missing value for " & Opt_Name);
            Failed := True;
            return True;
         end if;
         I := I + 1;
         Raw_Val := To_Unbounded_String (Ada.Command_Line.Argument (I));
         Err_Opt := To_Unbounded_String (Opt_Name);
      elsif Allow_Eq and then Arg'Length >= Eq_Prefix'Length
        and then Arg (Arg'First .. Arg'First + Eq_Prefix'Length - 1) = Eq_Prefix
      then
         Raw_Val := To_Unbounded_String (Arg (Arg'First + Eq_Prefix'Length .. Arg'Last));
         Err_Opt := To_Unbounded_String (Eq_Prefix);
      else
         return False;
      end if;
      if not Allow_Empty and then Length (Raw_Val) = 0 then
         Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "diana2pir: empty value for " & To_String (Err_Opt));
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
         if Arg = "--no-checks" then
            Enable_Checks := False;
         elsif Arg = "--checks" then
            Enable_Checks := True;
         elsif Arg = "--no-main" then
            Emit_Main := False;
         elsif Arg = "--main" then
            Emit_Main := True;
         elsif Match_Opt (Arg, "--target", Target_Triple)
           or else Match_Opt (Arg, "--record-obj", Record_Obj)
           or else Match_Opt (Arg, "--lib", Lib_Dir)
           or else Match_Opt (Arg, "-o", Output_Path, Allow_Eq => False, Allow_Empty => True)
         then
            if Failed then
               Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
               return;
            end if;
         else
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "diana2pir: unknown option: " & Arg);
            Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
            return;
         end if;
      end;
      I := I + 1;
   end loop;

   OPEN_DIANA;
   Diana_Open := True;
   declare
      Err_Cnt   : constant Integer := DI (XD_ERR_COUNT, CONST_ROOT);
      User_Root : TREE;
      Structure : TREE;
      Ctx       : Cg_State.Context;
   begin
      if Err_Cnt > 0 then
         Fail_Close ("diana2pir: aborting due to" & Integer'Image (Err_Cnt) & " frontend error(s)");
         return;
      end if;

      User_Root := D (XD_USER_ROOT, CONST_ROOT);
      if Diana_Util.Is_Void_Tree (User_Root) then
         Fail_Close ("diana2pir: empty or invalid DIANA tree (no user root)");
         return;
      end if;

      Structure := D (XD_STRUCTURE, User_Root);
      if Diana_Util.Is_Void_Tree (Structure) or else KIND (Structure) /= DN_COMPILATION then
         Fail_Close ("diana2pir: empty or invalid DIANA compilation structure");
         return;
      end if;

      declare
         CU_Count : Natural := 0;
         SL_Cnt   : SEQ_TYPE := LIST (D (AS_COMPLTN_UNIT_S, Structure));
         Tmp_CU   : TREE;
      begin
         while not IS_EMPTY (SL_Cnt) loop
            POP (SL_Cnt, Tmp_CU);
            CU_Count := CU_Count + 1;
         end loop;

         -- P3-5.12: In library mode with multiple CUs in one source file, emit one .pir/.o per CU
         -- so partial superseding on later recompilation never causes duplicate-symbol link errors!
         if not Emit_Main and then Length (Record_Obj) > 0 and then CU_Count > 1 then
            if Length (Output_Path) = 0 then
               Fail_Close ("diana2pir: -o <path> is required when compiling multiple compilation units in library mode");
               return;
            end if;
            declare
               Out_S    : constant String := To_String (Output_Path);
               Out_Base : constant String :=
                 (if Out_S'Length > 4 and then Out_S (Out_S'Last - 3 .. Out_S'Last) = ".pir"
                  then Out_S (Out_S'First .. Out_S'Last - 4) else Out_S);
            begin
               for CU_I in 1 .. CU_Count loop
                  declare
                     CU_Ctx : Cg_State.Context;
                  begin
                     Cg_State.Init_Context
                       (Ctx           => CU_Ctx,
                        Target_Triple => To_String (Target_Triple),
                        Enable_Checks => Enable_Checks,
                        Emit_Main     => False);
                     CU_Ctx.Lib_Dir := Lib_Dir;
                     Cg_Stmt.Emit_Compilation (CU_Ctx, Structure, Only_CU => CU_I);
                     Pir_Emit.Write_Module (CU_Ctx.E, Out_Base & "__cu" & Pir_Emit.Img (CU_I) & ".pir");
                  end;
               end loop;
               Lib_Binder.Record_Compilation_Units (Structure, To_String (Record_Obj), To_String (Lib_Dir), Per_CU_Obj => True);
            end;
         else
            Cg_State.Init_Context
              (Ctx           => Ctx,
               Target_Triple => To_String (Target_Triple),
               Enable_Checks => Enable_Checks,
               Emit_Main     => Emit_Main);
            Ctx.Lib_Dir := Lib_Dir;

            Cg_Stmt.Emit_Compilation (Ctx, Structure);
            Pir_Emit.Write_Module (Ctx.E, To_String (Output_Path));
            if Length (Record_Obj) > 0 then
               Lib_Binder.Record_Compilation_Units (Structure, To_String (Record_Obj), To_String (Lib_Dir));
            end if;
         end if;
      end;
   end;
   CLOSE_DIANA;
   Diana_Open := False;
exception
   when Cg_Stmt.Elab_Cycle_Error =>
      if Diana_Open then
         CLOSE_DIANA;
      end if;
      Ada.Command_Line.Set_Exit_Status (Ada.Command_Line.Failure);
   when E : others =>
      Fail_Close ("diana2pir: internal error: " & Ada.Exceptions.Exception_Information (E));
end Diana2Pir;
