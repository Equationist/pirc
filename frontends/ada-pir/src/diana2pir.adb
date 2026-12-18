-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_OS;
with A83_Strings; use A83_Strings;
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
   Target_Triple : Unbounded_String := To_Unbounded_String ("generic");
   Ptr_Bytes_Opt : Unbounded_String := Null_Unbounded_String;
   Ptr_Align_Opt : Unbounded_String := Null_Unbounded_String;
   Output_Path   : Unbounded_String := Null_Unbounded_String;
   Record_Obj    : Unbounded_String := Null_Unbounded_String;
   Lib_Dir       : Unbounded_String := To_Unbounded_String ("ADA__LIB");
   Enable_Checks : Boolean := True;
   Emit_Main     : Boolean := True;
   Emit_Debug    : Boolean := False;
   Diana_Open    : Boolean := False;
   Failed        : Boolean := False;

   I : Natural := 1;

   function Parse_Nat_Opt (S : String) return Natural is
      V : Natural := 0;
   begin
      for K in S'Range loop
         if S (K) >= '0' and then S (K) <= '9' then
            if V <= 100_000 then
               V := V * 10 + (Character'Pos (S (K)) - Character'Pos ('0'));
            end if;
         else
            return 0;
         end if;
      end loop;
      return V;
   end Parse_Nat_Opt;

   procedure Fail_Close (Msg : String) is
   begin
      A83_OS.Put_Err_Line (Msg);
      if Diana_Open then
         CLOSE_DIANA;
         Diana_Open := False;
      end if;
      A83_OS.Set_Exit_Status (A83_OS.Failure);
   end Fail_Close;

   procedure Match_Opt
     (Arg         : String;
      Opt_Name    : String;
      Out_Val     : in out Unbounded_String;
      Matched     : out Boolean;
      Allow_Eq    : Boolean := True;
      Allow_Empty : Boolean := False)
   is
   begin
      A83_OS.Match_Opt ("diana2pir", Arg, I, Opt_Name, Out_Val, Matched, Failed, Allow_Eq, Allow_Empty);
   end Match_Opt;
begin
   while I <= A83_OS.Argument_Count loop
      declare
         Arg     : constant String := A83_OS.Argument (I);
         Matched : Boolean := False;
      begin
         if Arg = "--no-checks" then
            Enable_Checks := False;
         elsif Arg = "--checks" then
            Enable_Checks := True;
         elsif Arg = "--no-main" then
            Emit_Main := False;
         elsif Arg = "--main" then
            Emit_Main := True;
         elsif Arg = "-g" or else Arg = "--debug" then
            Emit_Debug := True;
         else
            Match_Opt (Arg, "--target", Target_Triple, Matched);
            if not Matched then
               Match_Opt (Arg, "--ptr-bytes", Ptr_Bytes_Opt, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--ptr-align", Ptr_Align_Opt, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--record-obj", Record_Obj, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "--lib", Lib_Dir, Matched);
            end if;
            if not Matched then
               Match_Opt (Arg, "-o", Output_Path, Matched, Allow_Eq => False, Allow_Empty => True);
            end if;
            if Matched then
               if Failed then
                  A83_OS.Set_Exit_Status (A83_OS.Failure);
                  return;
               end if;
            else
               A83_OS.Put_Err_Line ("diana2pir: unknown option: " & Arg);
               A83_OS.Set_Exit_Status (A83_OS.Failure);
               return;
            end if;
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
         Src_File : constant String := Diana_Util.Get_Source_File_Name (User_Root);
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
               Out_Base : Unbounded_String;
            begin
               if Out_S'Length > 4 and then Out_S (Out_S'Last - 3 .. Out_S'Last) = ".pir" then
                  Out_Base := To_Unbounded_String (Out_S (Out_S'First .. Out_S'Last - 4));
               else
                  Out_Base := To_Unbounded_String (Out_S);
               end if;
               for CU_I in 1 .. CU_Count loop
                  declare
                     CU_Ctx : Cg_State.Context;
                  begin
                     Cg_State.Init_Context
                       (Ctx           => CU_Ctx,
                        Target_Triple => To_String (Target_Triple),
                        Enable_Checks => Enable_Checks,
                        Emit_Main     => False,
                        Emit_Debug    => Emit_Debug,
                        Source_File   => Src_File,
                        Ptr_Bytes     => Parse_Nat_Opt (To_String (Ptr_Bytes_Opt)),
                        Ptr_Align     => Parse_Nat_Opt (To_String (Ptr_Align_Opt)));
                     CU_Ctx.Lib_Dir := Lib_Dir;
                     Cg_Stmt.Emit_Compilation (CU_Ctx, Structure, Only_CU => CU_I);
                     Pir_Emit.Write_Module (CU_Ctx.E, To_String (Out_Base) & "__cu" & Pir_Emit.Img (CU_I) & ".pir");
                  end;
               end loop;
               Lib_Binder.Record_Compilation_Units (Structure, To_String (Record_Obj), To_String (Lib_Dir), Per_CU_Obj => True);
            end;
         else
            Cg_State.Init_Context
              (Ctx           => Ctx,
               Target_Triple => To_String (Target_Triple),
               Enable_Checks => Enable_Checks,
               Emit_Main     => Emit_Main,
               Emit_Debug    => Emit_Debug,
               Source_File   => Src_File,
               Ptr_Bytes     => Parse_Nat_Opt (To_String (Ptr_Bytes_Opt)),
               Ptr_Align     => Parse_Nat_Opt (To_String (Ptr_Align_Opt)));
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
      A83_OS.Set_Exit_Status (A83_OS.Failure);
   when others =>
      Fail_Close ("diana2pir: internal error (unhandled exception)");
end Diana2Pir;
