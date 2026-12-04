-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Top-level compilation unit, subprogram, package, block, control flow,
-- and exception handler PIR code generation.

with Ada.Strings;
with Ada.Strings.Fixed;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with Asis.Store; use Asis; use Asis.Store;
with A95_Sem; use A95_Sem;
with A95_Sem.Exprs;
with A95_Sem.Types; use A95_Sem.Types;
with A95_Univ; use type A95_Univ.Static_Val_Kind;
with A95_CG_Expr; use A95_CG_Expr;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Attrs;
with A95_CG_Expr.Call;
with A95_CG_Expr.Composite;
with A95_CG_Stmt.Conc;
with A95_CG_Stmt.Decls;
with Pir_Emit; use Pir_Emit;

with A95_Containers;

package body A95_CG_Stmt is

   -- One-shot formal-object initializer helper for library-level generic subprogram instances
   Pending_Lib_Inst_Init_Sym : Unbounded_String := Null_Unbounded_String;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Is_Out_Or_InOut (M : Mode_Kinds) return Boolean is
   begin
      return M = An_Out_Mode or else M = An_In_Out_Mode;
   end Is_Out_Or_InOut;

   function Param_Ada_Type (Param_Spec : Node_Id; Def_Name : Node_Id) return Node_Id is
   begin
      if Node_Valid (Def_Name) and then Node_Valid (Get_Node (Def_Name).Sem_Type) then
         return Get_Node (Def_Name).Sem_Type;
      elsif Node_Valid (Get_Node (Param_Spec).Sem_Type) then
         return Get_Node (Param_Spec).Sem_Type;
      elsif Node_Valid (Get_Node (Param_Spec).C1)
        and then Node_Valid (Get_Node (Get_Node (Param_Spec).C1).Sem_Type)
      then
         return Get_Node (Get_Node (Param_Spec).C1).Sem_Type;
      end if;
      return Nil_Node_Id;
   end Param_Ada_Type;

   -- Extract parameter names (%name) from Build_Param_Sig(..., With_Names => True)
   procedure Parse_Sig_Params
     (Params : String;
      Names  : out Str_Vecs.Vector)
   is
      LParen : constant Natural := Ada.Strings.Fixed.Index (Params, "(");
      RParen : Natural := 0;
      Depth  : Natural := 0;
   begin
      Str_Vecs.Clear (Names);
      if LParen > 0 then
         for K in LParen .. Params'Last loop
            if Params (K) = '(' then
               Depth := Depth + 1;
            elsif Params (K) = ')' then
               if Depth > 0 then
                  Depth := Depth - 1;
               end if;
               if Depth = 0 then
                  RParen := K;
                  exit;
               end if;
            end if;
         end loop;
      end if;

      declare
         StartP : Positive := Params'First;
         EndP   : Natural  := Params'Last;
      begin
         if LParen > 0 then
            StartP := LParen + 1;
         end if;
         if RParen > 0 then
            EndP := RParen - 1;
         end if;
         if StartP <= EndP then
            declare
               Sub : constant String := Params (StartP .. EndP);
               Pos : Positive := Sub'First;
            begin
               while Pos <= Sub'Last loop
                  declare
                     Pct  : constant Natural := Ada.Strings.Fixed.Index (Sub (Pos .. Sub'Last), "%");
                     Col  : Natural;
                     Com  : Natural := 0;
                     PDep : Natural := 0;
                  begin
                     exit when Pct = 0;
                     Col := Ada.Strings.Fixed.Index (Sub (Pct .. Sub'Last), ":");
                     exit when Col = 0;
                     for K in Col + 1 .. Sub'Last loop
                        if Sub (K) = '(' then
                           PDep := PDep + 1;
                        elsif Sub (K) = ')' and then PDep > 0 then
                           PDep := PDep - 1;
                        elsif Sub (K) = ',' and then PDep = 0 then
                           Com := K;
                           exit;
                        end if;
                     end loop;
                     Str_Vecs.Append (Names, To_Unbounded_String
                       (Ada.Strings.Fixed.Trim (Sub (Pct .. Col - 1), Ada.Strings.Both)));
                     exit when Com = 0;
                     Pos := Com + 1;
                  end;
               end loop;
            end;
         end if;
      end;
   end Parse_Sig_Params;

   -- Check if a declarative list declares any task objects or access-to-task types (needs a task master!)
   function Decl_List_Has_Tasks
     (Ctx   : A95_CG_State.Context;
      Items : List_Slice) return Boolean
   is
   begin
      for I in 1 .. List_Length (Items) loop
         declare
            D    : constant Node_Id := List_Item (Items, I);
            DRec : constant Node_Rec := Get_Node (D);
         begin
            if DRec.Elem_Kind = A_Declaration then
               case DRec.Decl_Kind is
                  when A_Single_Task_Declaration =>
                     return True;
                  when A_Variable_Declaration | A_Constant_Declaration =>
                     declare
                        DN : constant Node_Id := First_Def_Name (D);
                        OT : constant Node_Id := Param_Ada_Type (D, DN);
                     begin
                        if Node_Valid (OT) and then Type_Has_Tasks (Ctx, OT) then
                           return True;
                        end if;
                     end;
                  when An_Ordinary_Type_Declaration =>
                     if Is_Access_To_Object (D) and then Type_Has_Tasks (Ctx, Designated_Type (D)) then
                        return True;
                     end if;
                  when A_Package_Declaration =>
                     if Decl_List_Has_Tasks (Ctx, DRec.L2) or else Decl_List_Has_Tasks (Ctx, DRec.L3) then
                        return True;
                     end if;
                  when A_Package_Body_Declaration =>
                     if Decl_List_Has_Tasks (Ctx, DRec.L2) then
                        return True;
                     end if;
                  when A_Package_Instantiation =>
                     if Node_Valid (DRec.Sem_Decl)
                       and then (Decl_List_Has_Tasks (Ctx, Get_Node (DRec.Sem_Decl).L2)
                                 or else Decl_List_Has_Tasks (Ctx, Get_Node (DRec.Sem_Decl).L3))
                     then
                        return True;
                     end if;
                     if Node_Valid (DRec.Sem_Body)
                       and then Decl_List_Has_Tasks (Ctx, Get_Node (DRec.Sem_Body).L2)
                     then
                        return True;
                     end if;
                  when others =>
                     null;
               end case;
            end if;
         end;
      end loop;
      return False;
   end Decl_List_Has_Tasks;

   -- Check if a procedure call target is actually a task/protected entry
   function Is_Entry_Target (Ctx : A95_CG_State.Context; Called : Node_Id) return Boolean is
      N : Node_Id := Called;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      if (Get_Node (N).Expr_Kind = An_Indexed_Component or else Get_Node (N).Expr_Kind = A_Function_Call) then
         N := Get_Node (N).C1;
      end if;
      if not Node_Valid (N) then
         return False;
      end if;
      if Get_Node (N).Expr_Kind = A_Selected_Component then
         N := Get_Node (N).C2;
      end if;
      if not Node_Valid (N) then
         return False;
      end if;
      if Entry_CG_Maps.Contains (Ctx.Entries, N) then
         return True;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Node_Valid (Rec.Sem_Decl)
           and then (Entry_CG_Maps.Contains (Ctx.Entries, Rec.Sem_Decl)
                     or else Get_Node (Rec.Sem_Decl).Decl_Kind = An_Entry_Declaration)
         then
            return True;
         end if;
         if Node_Valid (Rec.Sem_Def) then
            if Entry_CG_Maps.Contains (Ctx.Entries, Rec.Sem_Def) then
               return True;
            end if;
            declare
               D : constant Node_Id := Decl_Of_Def_Name (Rec.Sem_Def);
            begin
               if Node_Valid (D)
                 and then (Entry_CG_Maps.Contains (Ctx.Entries, D)
                           or else Get_Node (D).Decl_Kind = An_Entry_Declaration)
               then
                  return True;
               end if;
            end;
         end if;
      end;
      return False;
   end Is_Entry_Target;

   -- Emit C @main(%argc: i32, %argv: ptr) -> i32 cc "c" calling Main_Sym
   procedure Emit_C_Main_Wrapper (Ctx : A95_CG_State.Context; Main_Sym : String) is
      Saved : Func_Buffer;
   begin
      Begin_Func (Ctx.E, Saved, "export func @main(%argc: i32, %argv: ptr) -> i32 cc ""c""");
      Emit_Inst (Ctx.E, "call @__pir_rt_early_init()");
      Emit_Inst (Ctx.E, "call @__ada_set_cmd_args(%argc, %argv)");
      Emit_Inst (Ctx.E, "%envm = call @__ada_master_env() [nounwind]");
      Emit_Term (Ctx.E, "invoke @__ada_master_activate(%envm) then .env_act_ok unwind .main_unh(exn)");
      Emit_Label (Ctx.E, ".env_act_ok");
      Emit_Term (Ctx.E, "invoke " & Main_Sym & "() then .main_ok unwind .main_unh(exn)");
      Emit_Label (Ctx.E, ".main_ok");
      Emit_Inst (Ctx.E, "%rc = call @__ada_cmd_get_exit_status()");
      Emit_Term (Ctx.E, "ret %rc");
      Emit_Label (Ctx.E, ".main_unh", "%exn: ptr");
      Emit_Inst (Ctx.E, "call @__ada_unhandled_exception(%exn)");
      Emit_Term (Ctx.E, "unreachable");
      End_Func (Ctx.E, Saved);
   end Emit_C_Main_Wrapper;

   -- Emit exported @__ada_main_<unit>() trampoline so ada95_bind links cleanly
   procedure Emit_Binder_Main_Trampoline (Ctx : A95_CG_State.Context; Unit_Name : String; Target_Sym : String) is
      Saved : Func_Buffer;
      Sym   : constant String := "@__ada_main_" & Sanitize_Unit_Name (Unit_Name);
   begin
      if Sym = Target_Sym then
         return;
      end if;
      Begin_Func (Ctx.E, Saved, "export func " & Sym & "() -> void cc ""c""");
      -- RM 9.2(2), 10.2(25): Activate any deferred library-level tasks before main executes.
      Emit_Inst (Ctx.E, "%envm = call @__ada_master_env() [nounwind]");
      Emit_Inst (Ctx.E, "call @__ada_master_activate(%envm)");
      Emit_Inst (Ctx.E, "call " & Target_Sym & "()");
      Emit_Term (Ctx.E, "ret");
      End_Func (Ctx.E, Saved);
   end Emit_Binder_Main_Trampoline;

   -- =========================================================================
   -- Emit_Copy_Outs
   -- =========================================================================

   procedure Emit_Copy_Outs (Ctx : A95_CG_State.Context) is
   begin
      for I in 0 .. Natural (Copy_Out_Vecs.Length (Ctx.Copy_Outs)) - 1 loop
         declare
            CO  : constant Copy_Out_Entry := Copy_Out_Vecs.Element (Ctx.Copy_Outs, I);
            PTy : constant String := To_String (CO.Pir_Type);
            Al  : constant Natural := Natural'Max (1, CO.Align);
         begin
            if CO.Byte_Size > 0 and then PTy = "ptr" then
               Emit_Inst (Ctx.E,
                 "memcpy " & To_String (CO.Ptr_Reg) & ", " & To_String (CO.Loc_Reg) &
                 ", " & Img (CO.Byte_Size) & ", align " & Img (Al));
            else
               declare
                  V : constant String := Next_Reg (Ctx.E, "co");
               begin
                  Emit_Inst (Ctx.E, V & " = load." & PTy & " " & To_String (CO.Loc_Reg) & ", align " & Img (Al));
                  if Ctx.Enable_Checks and then Node_Valid (CO.Ada_Type) then
                     Emit_Range_Check (Ctx, V, PTy, CO.Ada_Type);
                  end if;
                  Emit_Inst (Ctx.E, "store." & PTy & " " & V & ", " & To_String (CO.Ptr_Reg) & ", align " & Img (Al));
               end;
            end if;
         end;
      end loop;
   end Emit_Copy_Outs;

   -- =========================================================================
   -- Emit_Exception_Handlers
   -- =========================================================================

   procedure Emit_Exception_Handlers
     (Ctx       : A95_CG_State.Context;
      Handlers  : List_Slice;
      Hdl_Label : String;
      After_Lbl : String)
   is
      Exn_Reg    : constant String := Next_Reg (Ctx.E, "exn");
      Occ_Id     : Unbounded_String;
      Next_Lbl   : Unbounded_String;
   begin
      Emit_Label (Ctx.E, Hdl_Label, Exn_Reg & ": ptr");
      Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", Exn_Reg, "ptr", Occ_Id, Nounwind => True);

      for I in 1 .. List_Length (Handlers) loop
         declare
            H         : constant Node_Id := List_Item (Handlers, I);
            HRec      : constant Node_Rec := Get_Node (H);
            Choices   : constant List_Slice := HRec.L1;
            Body_Lbl  : constant String := Next_Label (Ctx.E, "hb");
            Fail_Lbl  : constant String := Next_Label (Ctx.E, "hn");
            Is_Others : Boolean := False;
         begin
            if Length (Next_Lbl) > 0 then
               Emit_Label (Ctx.E, To_String (Next_Lbl));
            end if;

            -- Check if this handler has an `others` choice
            for K in 1 .. List_Length (Choices) loop
               declare
                  Ch : constant Node_Id := List_Item (Choices, K);
               begin
                  if Node_Valid (Ch) and then Get_Node (Ch).Def_Kind = An_Others_Choice then
                     Is_Others := True;
                     exit;
                  end if;
               end;
            end loop;

            if Is_Others then
               -- RM 9.8 / 9.7.4: abort/ATC signal (@__ada_exc_abort) must NEVER be swallowed by `when others =>`!
               declare
                  Abt_P  : constant String := Next_Reg (Ctx.E, "eabt");
                  Is_Abt : constant String := Next_Reg (Ctx.E, "eisabt");
               begin
                  Emit_Inst (Ctx.E, Abt_P & " = addr @__ada_exc_abort");
                  Emit_Inst (Ctx.E, Is_Abt & " = cmp_eq.ptr " & To_String (Occ_Id) & ", " & Abt_P);
                  Emit_Term (Ctx.E, "br " & Is_Abt & ", " & Fail_Lbl & ", " & Body_Lbl);
               end;
            else
               for K in 1 .. List_Length (Choices) loop
                  declare
                     Ch      : constant Node_Id := List_Item (Choices, K);
                     Target  : Node_Id := Ch;
                     Tag_Sym : Unbounded_String;
                     TP      : constant String := Next_Reg (Ctx.E, "et");
                     Eq      : constant String := Next_Reg (Ctx.E, "eeq");
                     Nxt_C_U : Unbounded_String;
                  begin
                     if K < List_Length (Choices) then
                        Nxt_C_U := To_Unbounded_String (Next_Label (Ctx.E, "hc"));
                     else
                        Nxt_C_U := To_Unbounded_String (Fail_Lbl);
                     end if;
                     if Node_Valid (Target) then
                        if Node_Valid (Get_Node (Target).Sem_Def) then
                           Target := Get_Node (Target).Sem_Def;
                        elsif Node_Valid (Get_Node (Target).Sem_Decl) then
                           Target := Get_Node (Target).Sem_Decl;
                        end if;
                     end if;
                     Tag_Sym := To_Unbounded_String (Get_Exc_Tag (Ctx, Target));
                     Emit_Inst (Ctx.E, TP & " = addr " & To_String (Tag_Sym));
                     Emit_Inst (Ctx.E, Eq & " = cmp_eq.ptr " & To_String (Occ_Id) & ", " & TP);
                     Emit_Term (Ctx.E, "br " & Eq & ", " & Body_Lbl & ", " & To_String (Nxt_C_U));
                     if K < List_Length (Choices) then
                        Emit_Label (Ctx.E, To_String (Nxt_C_U));
                     end if;
                  end;
               end loop;
            end if;

            -- Handler body
            Emit_Label (Ctx.E, Body_Lbl);

            -- Unconditionally copy %exn into a local stack @AdaExcOcc so nested
            -- raises/handlers cannot clobber the TLS buffer before bare `raise;` (RM 11.3)
            declare
               ELoc : constant String := Next_Reg (Ctx.E, "eocc");
            begin
               Emit_Entry_Alloca (Ctx.E, ELoc & " = alloca @AdaExcOcc, align 8");
               Emit_Inst (Ctx.E, "memcpy " & ELoc & ", " & Exn_Reg & ", " & Img (Ctx.Ptr_Bytes + 264) & ", align " & Img (Ctx.Ptr_Bytes));

               -- Bind optional choice parameter: `when E : Exc =>`
               if Node_Valid (HRec.C1) then
                  declare
                     DN : constant Node_Id := First_Def_Name (HRec.C1);
                     VI : Var_Info;
                  begin
                     VI.Kind       := VK_Local_Alloca;
                     VI.Pir_Name   := To_Unbounded_String (ELoc);
                     VI.Pir_Type   := To_Unbounded_String ("ptr");
                     VI.Ada_Type   := Ctx.Sem.Std.Ada_Exc_Occ;
                     VI.Align      := 8;
                     VI.Owner_Subp := Ctx.Cur_Subp_Node;
                     Store_In_Capture_Frame (Ctx, DN, HRec.C1, VI);
                     if Node_Valid (DN) then
                        Var_Maps.Include (Ctx.Vars, DN, VI);
                     end if;
                     Var_Maps.Include (Ctx.Vars, HRec.C1, VI);
                  end;
               end if;

               -- Push active handler context so bare `raise;` re-raises our saved local occurrence
               declare
                  Outer_Hdl : Unbounded_String := Null_Unbounded_String;
               begin
                  if not Handler_Vecs.Is_Empty (Ctx.Handlers) then
                     Outer_Hdl := Handler_Vecs.Last_Element (Ctx.Handlers).Handler_Label;
                  end if;
                  Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => Outer_Hdl,
                      Current_Exn   => To_Unbounded_String (ELoc),
                      In_Handler    => True,
                      Cleanup_Depth => Cleanup_Depth (Ctx)));
                  Emit_Stmt_List (Ctx, HRec.L2);
                  Handler_Vecs.Delete_Last (Ctx.Handlers);
               end;
            end;

            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & After_Lbl);
            end if;

            Next_Lbl := To_Unbounded_String (Fail_Lbl);
            exit when Is_Others;
         end;
      end loop;

      -- Unmatched exception (or @__ada_exc_abort bypassing `when others`): re-raise to enclosing handler
      if Length (Next_Lbl) > 0 then
         Emit_Label (Ctx.E, To_String (Next_Lbl));
         Emit_Raise_Occurrence (Ctx, Exn_Reg);
      elsif not Is_Terminated (Ctx.E) then
         Emit_Raise_Occurrence (Ctx, Exn_Reg);
      end if;
   end Emit_Exception_Handlers;

   -- =========================================================================
   -- Emit_Block_Body
   -- =========================================================================

   function Is_Runtime_Unit (Ctx : A95_CG_State.Context) return Boolean is
   begin
      if not Unit_Valid (Ctx.Cur_Unit) then
         return False;
      end if;
      declare
         Nm : constant String := To_Lower (To_String (Get_Unit (Ctx.Cur_Unit).Full_Name));
      begin
         return Nm'Length >= 9 and then Nm (Nm'First .. Nm'First + 8) = "ada95_rt_";
      end;
   end Is_Runtime_Unit;

   -- Pre-enter per-access-type collection finalization lists at block entry BEFORE
   -- Emit_Decl_List runs so every CK_Fin_List register strictly dominates .dunw / .cunw / .bext.
   procedure Pre_Enter_Acc_Collections
     (Ctx   : A95_CG_State.Context;
      Decls : List_Slice)
   is
      procedure Scan_Decl (D : Node_Id) is
         DR : Node_Rec;
      begin
         if not Node_Valid (D) or else Is_Terminated (Ctx.E) then
            return;
         end if;
         DR := Get_Node (D);
         if DR.Elem_Kind /= A_Declaration then
            return;
         end if;
         case DR.Decl_Kind is
            when An_Ordinary_Type_Declaration =>
               if Is_Access_To_Object (D) and then not Node_Str_Maps.Contains (Ctx.Acc_Collections, D) then
                  declare
                     Des_T : constant Node_Id := Designated_Type (D);
                  begin
                     if Node_Valid (Des_T)
                       and then (Type_Has_Controlled_Parts (Ctx, Des_T) or else Is_Class_Wide (Des_T))
                     then
                        declare
                           Col_Fin : Unbounded_String;
                           DN      : constant Node_Id := First_Def_Name (D);
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_fin_enter", "", "ptr", Col_Fin, Nounwind => True);
                           Push_Cleanup (Ctx, CK_Fin_List, To_String (Col_Fin));
                           Node_Str_Maps.Include (Ctx.Acc_Collections, D, Col_Fin);
                           if Node_Valid (DN) then
                              Node_Str_Maps.Include (Ctx.Acc_Collections, DN, Col_Fin);
                           end if;
                           -- Spill collection mark so nested subprograms can register into enclosing access collection (RM 7.6.1)
                           if Node_Int_Maps.Contains (Ctx.Cur_Frame_Slots, D)
                             and then Length (Ctx.Cur_Frame_Reg) > 0
                             and then Length (Ctx.Cur_Frame_Type) > 0
                           then
                              declare
                                 Slot : constant Natural := Natural (Node_Int_Maps.Element (Ctx.Cur_Frame_Slots, D));
                                 Loc  : constant String := Next_Reg (Ctx.E, "acsp");
                                 FP   : constant String := Next_Reg (Ctx.E, "acfp");
                                 VI   : Var_Info;
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                                 Emit_Inst (Ctx.E, "store.ptr " & To_String (Col_Fin) & ", " & Loc & ", align 8");
                                 Emit_Inst
                                   (Ctx.E,
                                    FP & " = field_ptr " & To_String (Ctx.Cur_Frame_Type) & ", "
                                    & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (Slot));
                                 Emit_Inst (Ctx.E, "store.ptr " & Loc & ", " & FP & ", align 8");
                                 VI.Kind          := VK_Local_Alloca;
                                 VI.Pir_Name      := To_Unbounded_String (Loc);
                                 VI.Pir_Type      := To_Unbounded_String ("ptr");
                                 VI.Align         := 8;
                                 VI.Owner_Subp    := Ctx.Cur_Subp_Node;
                                 VI.Captured_Slot := Slot;
                                 Var_Maps.Include (Ctx.Vars, D, VI);
                                 if Node_Valid (DN) then
                                    Var_Maps.Include (Ctx.Vars, DN, VI);
                                 end if;
                              end;
                           elsif not Node_Valid (Ctx.Cur_Subp_Node) then
                              declare
                                 GSym : constant String := "@__ada_acoll_" & Img (Integer (D));
                                 GA   : constant String := Next_Reg (Ctx.E, "acga");
                                 VI   : Var_Info;
                              begin
                                 Add_Global_Decl (Ctx.E, GSym, GSym & " = global ptr = null, align 8");
                                 Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                                 Emit_Inst (Ctx.E, "store.ptr " & To_String (Col_Fin) & ", " & GA & ", align 8");
                                 VI.Kind     := VK_Global;
                                 VI.Pir_Name := To_Unbounded_String (GSym);
                                 VI.Pir_Type := To_Unbounded_String ("ptr");
                                 VI.Align    := 8;
                                 Var_Maps.Include (Ctx.Vars, D, VI);
                                 if Node_Valid (DN) then
                                    Var_Maps.Include (Ctx.Vars, DN, VI);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            when A_Package_Declaration =>
               Pre_Enter_Acc_Collections (Ctx, DR.L2);
               Pre_Enter_Acc_Collections (Ctx, DR.L3);
            when A_Package_Body_Declaration =>
               if not (Node_Valid (DR.Sem_Decl)
                       and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration)
               then
                  Pre_Enter_Acc_Collections (Ctx, DR.L2);
               end if;
            when A_Package_Body_Stub =>
               if Ctx.Sem /= null and then Node_Node_Maps.Contains (Ctx.Sem.Subunit_Map, D) then
                  Scan_Decl (Node_Node_Maps.Element (Ctx.Sem.Subunit_Map, D));
               end if;
            when A_Package_Instantiation =>
               Scan_Decl (DR.Sem_Decl);
               Scan_Decl (DR.Sem_Body);
            when others =>
               null;
         end case;
      end Scan_Decl;
   begin
      for I in 1 .. List_Length (Decls) loop
         Scan_Decl (List_Item (Decls, I));
      end loop;
   end Pre_Enter_Acc_Collections;

   -- Conservative check: True iff Decls may register anything on Cur_Fin_Reg
   -- (controlled/class-wide/protected objects, controlled access collections, or nested packages).
   function Decl_List_Needs_Fin
     (Ctx   : A95_CG_State.Context;
      Decls : List_Slice;
      Depth : Natural := 0) return Boolean
   is
      function Check_Decl (D : Node_Id) return Boolean is
         DR : constant Node_Rec := Get_Node (D);
      begin
         if not Node_Valid (D) or else DR.Elem_Kind /= A_Declaration then
            return False;
         end if;
         case DR.Decl_Kind is
            when A_Variable_Declaration | A_Constant_Declaration
               | A_Deferred_Constant_Declaration | An_Object_Renaming_Declaration =>
               declare
                  T : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (DR.Sem_Type) then
                     T := DR.Sem_Type;
                  elsif Node_Valid (DR.C1) then
                     T := Resolve_Type_Mark (DR.C1);
                  end if;
                  if Node_Valid (T)
                    and then (Type_Has_Controlled_Parts (Ctx, T)
                              or else Is_Class_Wide (T)
                              or else Is_Protected_Type (T))
                  then
                     return True;
                  end if;
               end;
            when A_Single_Protected_Declaration =>
               return True;
            when An_Ordinary_Type_Declaration =>
               if Is_Access_To_Object (D) then
                  declare
                     Des_T : constant Node_Id := Designated_Type (D);
                  begin
                     if Node_Valid (Des_T)
                       and then (Type_Has_Controlled_Parts (Ctx, Des_T)
                                 or else Is_Class_Wide (Des_T))
                     then
                        return True;
                     end if;
                  end;
               end if;
            when A_Package_Declaration =>
               if Depth < 8 then
                  return Decl_List_Needs_Fin (Ctx, DR.L2, Depth + 1)
                    or else Decl_List_Needs_Fin (Ctx, DR.L3, Depth + 1);
               end if;
               return True;
            when A_Package_Body_Declaration =>
               if Depth < 8 then
                  return Decl_List_Needs_Fin (Ctx, DR.L2, Depth + 1);
               end if;
               return True;
            when A_Package_Body_Stub | A_Package_Instantiation =>
               return True;
            when others =>
               null;
         end case;
         return False;
      end Check_Decl;
   begin
      for I in 1 .. List_Length (Decls) loop
         if Check_Decl (List_Item (Decls, I)) then
            return True;
         end if;
      end loop;
      return False;
   end Decl_List_Needs_Fin;

   -- Conservative check: True iff Decls/Stmts/Handlers (excluding nested subprogram/task/
   -- protected bodies and nested declare blocks, which manage their own SS marks) may
   -- allocate on the caller's secondary stack (@__ada_ss_alloc).
   function Block_May_Use_SS
     (Ctx      : A95_CG_State.Context;
      Decls    : List_Slice;
      Stmts    : List_Slice;
      Handlers : List_Slice) return Boolean
   is
      function Type_May_Use_SS (T : Node_Id) return Boolean is
         TI : Type_Info;
      begin
         if not Node_Valid (T) then
            return False;
         end if;
         if Is_Class_Wide (T) or else Is_Unconstrained (T) then
            return True;
         end if;
         TI := Get_Type_Info (Ctx, T);
         return (TI.Kind = TK_Unconstrained_Array or else TI.Kind = TK_Class_Wide)
           or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic);
      end Type_May_Use_SS;

      function Scan_Node (N : Node_Id; Depth : Natural) return Boolean;

      function Scan_List (L : List_Slice; Depth : Natural) return Boolean is
      begin
         for I in 1 .. List_Length (L) loop
            if Scan_Node (List_Item (L, I), Depth) then
               return True;
            end if;
         end loop;
         return False;
      end Scan_List;

      function Scan_Node (N : Node_Id; Depth : Natural) return Boolean is
         R : Node_Rec;
      begin
         if not Node_Valid (N) then
            return False;
         end if;
         if Depth > 48 then
            -- Conservative on deep ASTs so we never omit @__ada_ss_mark/@__ada_ss_release
            return True;
         end if;
         R := Get_Node (N);
         case R.Elem_Kind is
            when A_Declaration =>
               case R.Decl_Kind is
                  when A_Procedure_Body_Declaration | A_Function_Body_Declaration
                     | A_Task_Body_Declaration | A_Protected_Body_Declaration
                     | A_Generic_Package_Declaration | A_Generic_Procedure_Declaration
                     | A_Generic_Function_Declaration
                     | A_Procedure_Declaration | A_Function_Declaration
                     | An_Ordinary_Type_Declaration | A_Private_Type_Declaration
                     | A_Private_Extension_Declaration | An_Incomplete_Type_Declaration
                     | A_Subtype_Declaration =>
                     -- Nested bodies manage their own SS marks; specs don't execute code
                     return False;
                  when A_Package_Declaration | A_Package_Body_Declaration
                     | A_Package_Instantiation | A_Package_Body_Stub
                     | A_Procedure_Instantiation | A_Function_Instantiation =>
                     return True;
                  when others =>
                     return Scan_Node (R.C1, Depth + 1)
                       or else Scan_Node (R.C2, Depth + 1)
                       or else Scan_Node (R.C3, Depth + 1)
                       or else Scan_List (R.L2, Depth + 1);
               end case;
            when A_Statement =>
               if R.Stmt_Kind = A_Block_Statement then
                  -- Nested declare block manages its own Emit_Block_Body SS mark
                  return False;
               elsif R.Stmt_Kind = A_Procedure_Call_Statement then
                  -- Predefined RTL procedures (Text_IO, Strings, Interfaces.C, etc.) may use SS
                  declare
                     CD : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (R.C1) then
                        CD := Get_Node (R.C1).Sem_Decl;
                        if not Node_Valid (CD) and then Node_Valid (Get_Node (R.C1).Sem_Def) then
                           CD := Decl_Of_Def_Name (Get_Node (R.C1).Sem_Def);
                        end if;
                     end if;
                     if Node_Valid (CD) then
                        declare
                           U_N : constant String := To_Lower (To_String (Get_Unit (Get_Node (CD).Unit).Full_Name));
                        begin
                           if (U_N'Length >= 4 and then U_N (U_N'First .. U_N'First + 3) = "ada.")
                             or else (U_N'Length >= 10 and then U_N (U_N'First .. U_N'First + 9) = "interfaces")
                             or else U_N = "text_io"
                           then
                              return True;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               return Scan_Node (R.C1, Depth + 1)
                 or else Scan_Node (R.C2, Depth + 1)
                 or else Scan_Node (R.C3, Depth + 1)
                 or else Scan_List (R.L1, Depth + 1)
                 or else Scan_List (R.L2, Depth + 1)
                 or else Scan_List (R.L3, Depth + 1);
            when An_Expression =>
               case R.Expr_Kind is
                  when A_String_Literal | A_Slice
                     | A_Positional_Array_Aggregate | A_Named_Array_Aggregate
                     | An_Allocation_From_Subtype | An_Allocation_From_Qualified_Expression =>
                     return True;
                  when An_Attribute_Reference =>
                     if (R.Attr_Kind = An_Image_Attribute or else R.Attr_Kind = A_Wide_Image_Attribute or else R.Attr_Kind = A_Wide_Value_Attribute or else R.Attr_Kind = An_External_Tag_Attribute or else R.Attr_Kind = An_Input_Attribute)
                     then
                        return True;
                     end if;
                  when A_Function_Call =>
                     if Type_May_Use_SS (R.Sem_Type) then
                        return True;
                     end if;
                     -- Dispatching tagged function calls may allocate a dynamic return buffer
                     -- on the secondary stack (Need_Dyn_Retbuf in a95_cg_expr-call.adb).
                     if Node_Valid (R.Sem_Type)
                       and then Get_Type_Info (Ctx, R.Sem_Type).Is_Tagged
                     then
                        return True;
                     end if;
                     if Node_Valid (R.C1)
                       and then Get_Node (R.C1).Expr_Kind = An_Operator_Symbol
                     then
                        declare
                           OK : constant Asis.Operator_Kinds := Get_Node (R.C1).Op_Kind;
                        begin
                           if OK = A_Concatenate_Operator then
                              return True;
                           elsif (OK = An_And_Operator or else OK = An_Or_Operator or else OK = An_Xor_Operator or else OK = A_Not_Operator)
                             and then Node_Valid (R.Sem_Type)
                             and then (Get_Type_Info (Ctx, R.Sem_Type).Kind = TK_Constrained_Array or else Get_Type_Info (Ctx, R.Sem_Type).Kind = TK_Unconstrained_Array)
                           then
                              -- Emit_Array_Logical allocates result buffer on SS
                              return True;
                           end if;
                        end;
                     end if;
                     if Node_Valid (R.C1) then
                        declare
                           CD : Node_Id := Get_Node (R.C1).Sem_Decl;
                        begin
                           if not Node_Valid (CD) and then Node_Valid (Get_Node (R.C1).Sem_Def) then
                              CD := Decl_Of_Def_Name (Get_Node (R.C1).Sem_Def);
                           end if;
                           if Node_Valid (CD) then
                              declare
                                 DK  : constant Declaration_Kinds := Get_Node (CD).Decl_Kind;
                                 U_N : constant String := To_Lower (To_String (Get_Unit (Get_Node (CD).Unit).Full_Name));
                              begin
                                 if DK = A_Function_Instantiation
                                   or else (U_N'Length >= 4 and then U_N (U_N'First .. U_N'First + 3) = "ada.")
                                   or else (U_N'Length >= 10 and then U_N (U_N'First .. U_N'First + 9) = "interfaces")
                                   or else U_N = "text_io"
                                 then
                                    return True;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  when A_Type_Conversion | A_Qualified_Expression =>
                     if Type_May_Use_SS (R.Sem_Type) then
                        return True;
                     end if;
                     -- Converting between bit-packed and unpacked constrained arrays allocates on SS
                     if Node_Valid (R.Sem_Type)
                       and then Get_Type_Info (Ctx, R.Sem_Type).Kind = TK_Constrained_Array
                     then
                        if Get_Type_Info (Ctx, R.Sem_Type).Is_Bit_Packed then
                           return True;
                        elsif Node_Valid (R.C2)
                          and then Node_Valid (Get_Node (R.C2).Sem_Type)
                          and then Get_Type_Info (Ctx, Get_Node (R.C2).Sem_Type).Is_Bit_Packed
                        then
                           return True;
                        end if;
                     end if;
                  when others =>
                     null;
               end case;
               return Scan_Node (R.C1, Depth + 1)
                 or else Scan_Node (R.C2, Depth + 1)
                 or else Scan_Node (R.C3, Depth + 1)
                 or else Scan_List (R.L1, Depth + 1)
                 or else Scan_List (R.L2, Depth + 1);
            when A_Definition =>
               return Scan_Node (R.C1, Depth + 1)
                 or else Scan_Node (R.C2, Depth + 1)
                 or else Scan_Node (R.C3, Depth + 1)
                 or else Scan_List (R.L1, Depth + 1)
                 or else Scan_List (R.L2, Depth + 1)
                 or else Scan_List (R.L3, Depth + 1);
            when A_Path | An_Exception_Handler | An_Association =>
               return Scan_Node (R.C1, Depth + 1)
                 or else Scan_Node (R.C2, Depth + 1)
                 or else Scan_List (R.L1, Depth + 1)
                 or else Scan_List (R.L2, Depth + 1);
            when others =>
               return False;
         end case;
      end Scan_Node;
   begin
      return Scan_List (Decls, 0)
        or else Scan_List (Stmts, 0)
        or else Scan_List (Handlers, 0);
   end Block_May_Use_SS;

   procedure Emit_Block_Body
     (Ctx       : A95_CG_State.Context;
      Decls     : List_Slice;
      Stmts     : List_Slice;
      Handlers  : List_Slice;
      Is_Subp   : Boolean := False)
   is
      Base_Depth   : constant Natural := Cleanup_Depth (Ctx);
      Old_Master   : constant Unbounded_String := Ctx.Cur_Master_Reg;
      Old_Fin      : constant Unbounded_String := Ctx.Cur_Fin_Reg;
      Old_Dyn_Lo   : Node_Str_Maps.Map;
      Old_Dyn_Hi   : Node_Str_Maps.Map;
      Is_RT        : constant Boolean := Is_Runtime_Unit (Ctx);
      Has_Tasks    : constant Boolean := (not Is_RT) and then Decl_List_Has_Tasks (Ctx, Decls);
      Has_Handlers : constant Boolean := List_Length (Handlers) > 0;
      My_Master    : Unbounded_String;
      My_Fin       : Unbounded_String;
      My_SS        : Unbounded_String;
      Use_Fin      : constant Boolean := (not Is_RT) and then Decl_List_Needs_Fin (Ctx, Decls);
      Use_SS       : constant Boolean :=
        (not Is_RT)
        and then not (Is_Subp and then (Ctx.Cur_Ret_Uncon
                                        or else (Node_Valid (Ctx.Cur_Ret_Type)
                                                 and then Is_Class_Wide (Ctx.Cur_Ret_Type))))
        and then Block_May_Use_SS (Ctx, Decls, Stmts, Handlers);
   begin
      if not Is_Subp then
         Node_Str_Maps.Copy_Map (Old_Dyn_Lo, Ctx.Dyn_Sub_Lo);
         Node_Str_Maps.Copy_Map (Old_Dyn_Hi, Ctx.Dyn_Sub_Hi);
      end if;
      -- 1. Enter task master if local declarations contain tasks (push CK_Master AFTER
      --    CK_Fin_List and CK_SS_Mark so LIFO unwind always waits for dependent tasks FIRST).
      if Has_Tasks then
         Emit_Call_Or_Invoke (Ctx, "@__ada_master_enter", "", "ptr", My_Master, Nounwind => True);
         Ctx.Cur_Master_Reg := My_Master;
      end if;

      -- 2. Enter finalization chain for controlled objects & access collections in this scope
      if Use_Fin then
         Emit_Call_Or_Invoke (Ctx, "@__ada_fin_enter", "", "ptr", My_Fin, Nounwind => True);
         Ctx.Cur_Fin_Reg := My_Fin;
         Push_Cleanup (Ctx, CK_Fin_List, To_String (My_Fin));
         Pre_Enter_Acc_Collections (Ctx, Decls);
      end if;

      -- 3. Mark secondary stack (unless returning variable-size object on caller's SS)
      if Use_SS then
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "ptr", My_SS, Nounwind => True);
         Push_Cleanup (Ctx, CK_SS_Mark, To_String (My_SS));
      end if;

      if Has_Tasks then
         Push_Cleanup (Ctx, CK_Master, To_String (My_Master));
      end if;

      -- 4. Elaborate declarations (wrapped so an exception during elaboration still unwinds cleanups)
      if Cleanup_Depth (Ctx) > Base_Depth then
         declare
            Decl_Unw : constant String := Next_Label (Ctx.E, "dunw");
            Decl_Ok  : constant String := Next_Label (Ctx.E, "dok");
         begin
            Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Decl_Unw),
                Current_Exn   => Null_Unbounded_String,
                In_Handler    => False,
                Cleanup_Depth => Cleanup_Depth (Ctx)));

            declare
               Emit_As_Global : constant Boolean := (not Is_Subp) and then not Node_Valid (Ctx.Cur_Subp_Node);
               function List_Has_Stub (L : List_Slice) return Boolean is
               begin
                  for I in 1 .. List_Length (L) loop
                     declare
                        DN : constant Node_Id  := List_Item (L, I);
                        DR : constant Node_Rec := Get_Node (DN);
                     begin
                        if DR.Elem_Kind = A_Declaration then
                           if (DR.Decl_Kind = A_Package_Body_Stub or else DR.Decl_Kind = A_Procedure_Body_Stub or else DR.Decl_Kind = A_Function_Body_Stub or else DR.Decl_Kind = A_Task_Body_Stub or else DR.Decl_Kind = A_Protected_Body_Stub)
                           then
                              return True;
                           elsif DR.Decl_Kind = A_Package_Declaration then
                              if List_Has_Stub (DR.L2) or else List_Has_Stub (DR.L3) then
                                 return True;
                              end if;
                           elsif DR.Decl_Kind = A_Package_Body_Declaration then
                              if List_Has_Stub (DR.L2) then
                                 return True;
                              end if;
                           end if;
                        end if;
                     end;
                  end loop;
                  return False;
               end List_Has_Stub;
               Has_Stub : constant Boolean := List_Has_Stub (Decls);
            begin
               A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, Decls, Is_Global => Emit_As_Global, Export_All => Has_Stub);
            end;
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & Decl_Ok);
            end if;
            Handler_Vecs.Delete_Last (Ctx.Handlers);

            declare
               DExn : constant String := Next_Reg (Ctx.E, "dexn");
               DLoc : constant String := Next_Reg (Ctx.E, "docc");
            begin
               Emit_Label (Ctx.E, Decl_Unw, DExn & ": ptr");
               -- Save DExn into a local @AdaExcOcc before Emit_Unwind_To so Finalize
               -- cannot clobber the TLS exception occurrence buffer (RM 7.6.1(16)).
               Emit_Entry_Alloca (Ctx.E, DLoc & " = alloca @AdaExcOcc, align 8");
               Emit_Inst (Ctx.E, "memcpy " & DLoc & ", " & DExn & ", " & Img (Ctx.Ptr_Bytes + 264) & ", align " & Img (Ctx.Ptr_Bytes));
               if Use_Fin then
                  declare
                     FExn    : constant String := Next_Reg (Ctx.E, "dfexn");
                     L_FExc  : constant String := Next_Label (Ctx.E, "du_fe");
                     L_ReAbt : constant String := Next_Label (Ctx.E, "du_ab");
                     L_ReFin : constant String := Next_Label (Ctx.E, "du_pe");
                     L_UOrig : constant String := Next_Label (Ctx.E, "du_or");
                     UId     : Unbounded_String;
                     Abt_P   : constant String := Next_Reg (Ctx.E, "duab");
                     Is_Abt  : constant String := Next_Reg (Ctx.E, "duia");
                  begin
                     Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_FExc),
                         Current_Exn   => Null_Unbounded_String,
                         In_Handler    => False,
                         Cleanup_Depth => Base_Depth));
                     Emit_Unwind_To (Ctx, Base_Depth);
                     Handler_Vecs.Delete_Last (Ctx.Handlers);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & L_UOrig);
                     end if;

                     Emit_Label (Ctx.E, L_FExc, FExn & ": ptr");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", DLoc, "ptr", UId, Nounwind => True);
                     Emit_Inst (Ctx.E, Abt_P & " = addr @__ada_exc_abort");
                     Emit_Inst (Ctx.E, Is_Abt & " = cmp_eq.ptr " & To_String (UId) & ", " & Abt_P);
                     Emit_Term (Ctx.E, "br " & Is_Abt & ", " & L_ReAbt & ", " & L_ReFin);

                     Emit_Label (Ctx.E, L_ReAbt);
                     Emit_Raise_Occurrence (Ctx, DLoc);

                     Emit_Label (Ctx.E, L_ReFin);
                     Emit_Raise_Occurrence (Ctx, FExn);

                     Emit_Label (Ctx.E, L_UOrig);
                     Emit_Raise_Occurrence (Ctx, DLoc);
                  end;
               else
                  Emit_Unwind_To (Ctx, Base_Depth);
                  Emit_Raise_Occurrence (Ctx, DLoc);
               end if;
            end;

            Emit_Label (Ctx.E, Decl_Ok);
         end;
      else
         declare
            Emit_As_Global : constant Boolean := (not Is_Subp) and then not Node_Valid (Ctx.Cur_Subp_Node);
         begin
            A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, Decls, Is_Global => Emit_As_Global, Export_All => False);
         end;
      end if;

      -- 5. Execute statements & exception handlers with guaranteed cleanup unwinding.
      --    RM 9.2(5) & 11.2: Task activation happens immediately after the declarative part
      --    and INSIDE the handled_sequence_of_statements so Tasking_Error is handled locally.
      if Cleanup_Depth (Ctx) > Base_Depth or else Has_Handlers then
         declare
            Clean_Unw : constant String := Next_Label (Ctx.E, "cunw");
            After_Blk : constant String := Next_Label (Ctx.E, "bext");
         begin
            if Has_Handlers then
               declare
                  Hdl_Lbl : constant String := Next_Label (Ctx.E, "hdl");
               begin
                  Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Hdl_Lbl),
                      Current_Exn   => Null_Unbounded_String,
                      In_Handler    => False,
                      Cleanup_Depth => Cleanup_Depth (Ctx)));
                  if Has_Tasks and then not Is_Terminated (Ctx.E) then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate", To_String (My_Master));
                  end if;
                  Emit_Stmt_List (Ctx, Stmts);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & After_Blk);
                  end if;
                  Handler_Vecs.Delete_Last (Ctx.Handlers);

                  if Cleanup_Depth (Ctx) > Base_Depth then
                     -- Wrap handlers with cleanup landing pad so escaped/re-raised exceptions unwind cleanups
                     Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Clean_Unw),
                         Current_Exn   => Null_Unbounded_String,
                         In_Handler    => False,
                         Cleanup_Depth => Cleanup_Depth (Ctx)));
                     Emit_Exception_Handlers (Ctx, Handlers, Hdl_Lbl, After_Blk);
                     Handler_Vecs.Delete_Last (Ctx.Handlers);
                  else
                     Emit_Exception_Handlers (Ctx, Handlers, Hdl_Lbl, After_Blk);
                  end if;
               end;
            else
               Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Clean_Unw),
                   Current_Exn   => Null_Unbounded_String,
                   In_Handler    => False,
                   Cleanup_Depth => Cleanup_Depth (Ctx)));
               if Has_Tasks and then not Is_Terminated (Ctx.E) then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate", To_String (My_Master));
               end if;
               Emit_Stmt_List (Ctx, Stmts);
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & After_Blk);
               end if;
               Handler_Vecs.Delete_Last (Ctx.Handlers);
            end if;

            if Cleanup_Depth (Ctx) > Base_Depth then
               -- Cleanup landing pad for exceptions propagating out of this block.
               -- RM 7.6.1(16): if unwinding due to abort/ATC (@__ada_exc_abort), any exception
               -- raised by Finalize must be ignored so @__ada_exc_abort continues propagating;
               -- otherwise (RM 7.6.1(19)) Program_Error from Finalize replaces the propagating exception.
               declare
                  UExn : constant String := Next_Reg (Ctx.E, "uexn");
                  ULoc : constant String := Next_Reg (Ctx.E, "uocc");
               begin
                  Emit_Label (Ctx.E, Clean_Unw, UExn & ": ptr");
                  -- Save UExn into a local @AdaExcOcc before Emit_Unwind_To so a Finalize
                  -- exception cannot clobber the TLS buffer before we test @__ada_exc_abort!
                  Emit_Entry_Alloca (Ctx.E, ULoc & " = alloca @AdaExcOcc, align 8");
                  Emit_Inst (Ctx.E, "memcpy " & ULoc & ", " & UExn & ", " & Img (Ctx.Ptr_Bytes + 264) & ", align " & Img (Ctx.Ptr_Bytes));
                  if Use_Fin then
                     declare
                        FExn    : constant String := Next_Reg (Ctx.E, "fexn");
                        L_FExc  : constant String := Next_Label (Ctx.E, "cu_fe");
                        L_ReAbt : constant String := Next_Label (Ctx.E, "cu_ab");
                        L_ReFin : constant String := Next_Label (Ctx.E, "cu_pe");
                        L_UOrig : constant String := Next_Label (Ctx.E, "cu_or");
                        UId     : Unbounded_String;
                        Abt_P   : constant String := Next_Reg (Ctx.E, "cuab");
                        Is_Abt  : constant String := Next_Reg (Ctx.E, "cuia");
                     begin
                        Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_FExc),
                            Current_Exn   => Null_Unbounded_String,
                            In_Handler    => False,
                            Cleanup_Depth => Base_Depth));
                        Emit_Unwind_To (Ctx, Base_Depth);
                        Handler_Vecs.Delete_Last (Ctx.Handlers);
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & L_UOrig);
                        end if;

                        Emit_Label (Ctx.E, L_FExc, FExn & ": ptr");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", ULoc, "ptr", UId, Nounwind => True);
                        Emit_Inst (Ctx.E, Abt_P & " = addr @__ada_exc_abort");
                        Emit_Inst (Ctx.E, Is_Abt & " = cmp_eq.ptr " & To_String (UId) & ", " & Abt_P);
                        Emit_Term (Ctx.E, "br " & Is_Abt & ", " & L_ReAbt & ", " & L_ReFin);

                        Emit_Label (Ctx.E, L_ReAbt);
                        Emit_Raise_Occurrence (Ctx, ULoc);

                        Emit_Label (Ctx.E, L_ReFin);
                        Emit_Raise_Occurrence (Ctx, FExn);

                        Emit_Label (Ctx.E, L_UOrig);
                        Emit_Raise_Occurrence (Ctx, ULoc);
                     end;
                  else
                     Emit_Unwind_To (Ctx, Base_Depth);
                     Emit_Raise_Occurrence (Ctx, ULoc);
                  end if;
               end;
            end if;

            -- Normal block exit
            Emit_Label (Ctx.E, After_Blk);
            Emit_Unwind_To (Ctx, Base_Depth);
         end;
      else
         Emit_Stmt_List (Ctx, Stmts);
      end if;

      -- 6. Pop our cleanups from the compile-time stack & restore outer master/fin
      while Cleanup_Depth (Ctx) > Base_Depth loop
         Cleanup_Vecs.Delete_Last (Ctx.Cleanups);
      end loop;
      Ctx.Cur_Master_Reg := Old_Master;
      Ctx.Cur_Fin_Reg    := Old_Fin;
      if not Is_Subp then
         Ctx.Dyn_Sub_Lo := Old_Dyn_Lo;
         Ctx.Dyn_Sub_Hi := Old_Dyn_Hi;
      end if;
   end Emit_Block_Body;

   -- =========================================================================
   -- Emit_Subprogram_Body
   -- =========================================================================

   function Handlers_Have_Nested_Capturers (Handlers : List_Slice) return Boolean is
   begin
      for I in 1 .. List_Length (Handlers) loop
         if Stmts_Have_Nested_Capturers (Get_Node (List_Item (Handlers, I)).L2) then
            return True;
         end if;
      end loop;
      return False;
   end Handlers_Have_Nested_Capturers;

   function Stmts_Have_Nested_Capturers (Stmts : List_Slice) return Boolean is
   begin
      for I in 1 .. List_Length (Stmts) loop
         declare
            S  : constant Node_Id := List_Item (Stmts, I);
            SR : constant Node_Rec := Get_Node (S);
         begin
            if SR.Elem_Kind = A_Statement then
               case SR.Stmt_Kind is
                  when A_Block_Statement =>
                     if Decl_List_Has_Nested_Capturers (SR.L1)
                       or else Stmts_Have_Nested_Capturers (SR.L2)
                       or else Handlers_Have_Nested_Capturers (SR.L3)
                     then
                        return True;
                     end if;
                  when An_If_Statement =>
                     for P in 1 .. List_Length (SR.L1) loop
                        if Stmts_Have_Nested_Capturers (Get_Node (List_Item (SR.L1, P)).L1) then
                           return True;
                        end if;
                     end loop;
                  when A_Case_Statement =>
                     for P in 1 .. List_Length (SR.L1) loop
                        if Stmts_Have_Nested_Capturers (Get_Node (List_Item (SR.L1, P)).L2) then
                           return True;
                        end if;
                     end loop;
                  when A_Loop_Statement | A_While_Loop_Statement | A_For_Loop_Statement =>
                     if Stmts_Have_Nested_Capturers (SR.L1) then
                        return True;
                     end if;
                  when An_Accept_Statement =>
                     if Stmts_Have_Nested_Capturers (SR.L2)
                       or else Handlers_Have_Nested_Capturers (SR.L3)
                     then
                        return True;
                     end if;
                  when A_Selective_Accept_Statement
                     | A_Timed_Entry_Call_Statement
                     | A_Conditional_Entry_Call_Statement
                     | An_Asynchronous_Select_Statement =>
                     for P in 1 .. List_Length (SR.L1) loop
                        declare
                           PR : constant Node_Rec := Get_Node (List_Item (SR.L1, P));
                        begin
                           if Stmts_Have_Nested_Capturers (PR.L1)
                             or else Stmts_Have_Nested_Capturers (PR.L2)
                           then
                              return True;
                           end if;
                        end;
                     end loop;
                  when others =>
                     null;
               end case;
            end if;
         end;
      end loop;
      return False;
   end Stmts_Have_Nested_Capturers;

   function Decl_List_Has_Nested_Capturers (Decls : List_Slice) return Boolean is
   begin
      for I in 1 .. List_Length (Decls) loop
         declare
            D  : constant Node_Id := List_Item (Decls, I);
            DR : constant Node_Rec := Get_Node (D);
         begin
            if DR.Elem_Kind = A_Declaration then
               case DR.Decl_Kind is
                  when A_Procedure_Body_Declaration
                     | A_Function_Body_Declaration
                     | A_Procedure_Renaming_Declaration
                     | A_Function_Renaming_Declaration
                     | A_Task_Type_Declaration
                     | A_Single_Task_Declaration
                     | A_Task_Body_Declaration
                     | A_Protected_Type_Declaration
                     | A_Single_Protected_Declaration
                     | A_Protected_Body_Declaration
                     | A_Package_Declaration
                     | A_Package_Body_Declaration
                     | A_Package_Instantiation
                     | A_Procedure_Instantiation
                     | A_Function_Instantiation
                     | A_Procedure_Body_Stub
                     | A_Function_Body_Stub
                     | A_Package_Body_Stub
                     | A_Task_Body_Stub
                     | A_Protected_Body_Stub =>
                     return True;
                  when others =>
                     null;
               end case;
            end if;
         end;
      end loop;
      return False;
   end Decl_List_Has_Nested_Capturers;

   function Is_Dyn_Sub_Key_Node (K : Node_Id) return Boolean is
      R : constant Node_Rec := Get_Node (K);
   begin
      if R.Elem_Kind = A_Definition
        and then (R.Def_Kind = A_Subtype_Indication or else R.Def_Kind = A_Discrete_Range or else R.Def_Kind = A_Discrete_Subtype_Definition or else R.Def_Kind = A_Constraint)
      then
         return True;
      elsif (R.Elem_Kind = An_Association or else R.Elem_Kind = An_Expression) then
         return True;
      elsif R.Elem_Kind = A_Declaration
        and then (R.Decl_Kind = A_Subtype_Declaration
                  or else (R.Decl_Kind = An_Ordinary_Type_Declaration
                           and then Node_Valid (R.C2)
                           and then Get_Node (R.C2).Def_Kind = A_Type_Definition
                           and then Get_Node (R.C2).Type_Kind = A_Derived_Type_Definition))
      then
         return True;
      elsif R.Elem_Kind = A_Defining_Name then
         declare
            D : constant Node_Id := Decl_Of_Def_Name (K);
         begin
            return Node_Valid (D)
              and then (Get_Node (D).Decl_Kind = A_Subtype_Declaration
                        or else (Get_Node (D).Decl_Kind = An_Ordinary_Type_Declaration
                                 and then Node_Valid (Get_Node (D).C2)
                                 and then Get_Node (Get_Node (D).C2).Def_Kind = A_Type_Definition
                                 and then Get_Node (Get_Node (D).C2).Type_Kind = A_Derived_Type_Definition));
         end;
      end if;
      return False;
   end Is_Dyn_Sub_Key_Node;

   function Is_Strict_Ancestor_Subp
     (Ctx : A95_CG_State.Context;
      Anc : Node_Id;
      Cur : Node_Id) return Boolean
   is
      Walk : Node_Id := Cur;
      Hops : Natural := 0;
   begin
      while Node_Valid (Walk) and then Subp_Maps.Contains (Ctx.Subps, Walk) and then Hops < 64 loop
         Walk := Subp_Maps.Element (Ctx.Subps, Walk).Parent_Subp;
         if Walk = Anc then
            return True;
         end if;
         Hops := Hops + 1;
      end loop;
      return False;
   end Is_Strict_Ancestor_Subp;

   -- Reload dynamic subtype bounds ([2 x PTy] globals or captured frame slots) into fresh
   -- SSA registers valid in the current function, discarding stale local SSA names.
   procedure Reload_Dyn_Sub_Bounds
     (Ctx            : A95_CG_State.Context;
      Old_Lo         : Node_Str_Maps.Map;
      Old_Hi         : Node_Str_Maps.Map;
      Allow_Captured : Boolean := False;
      Can_Subp       : Node_Id := Nil_Node_Id)
   is
      Src_Lo : constant Node_Str_Maps.Map := Old_Lo;
      Src_Hi : constant Node_Str_Maps.Map := Old_Hi;
   begin
      Node_Str_Maps.Clear (Ctx.Dyn_Sub_Lo);
      Node_Str_Maps.Clear (Ctx.Dyn_Sub_Hi);
      declare
         C : Node_Str_Maps.Cursor := Node_Str_Maps.First (Src_Lo);
      begin
         while Node_Str_Maps.Has_Element (C) loop
         declare
            K    : constant Node_Id := Node_Str_Maps.Key (C);
            BKey : Node_Id := Nil_Node_Id;
         begin
            if Node_Str_Maps.Contains (Src_Hi, K) then
               if Is_Dyn_Sub_Key_Node (K) and then Var_Maps.Contains (Ctx.Vars, K) then
                  BKey := K;
               elsif Get_Node (K).Elem_Kind = A_Defining_Name then
                  declare
                     PD : constant Node_Id := Decl_Of_Def_Name (K);
                  begin
                     if Node_Valid (PD) and then Node_Valid (Get_Node (PD).C1)
                       and then Var_Maps.Contains (Ctx.Vars, Get_Node (PD).C1)
                     then
                        BKey := Get_Node (PD).C1;
                     end if;
                  end;
               end if;
               if Node_Valid (BKey) then
                  declare
                     BVI      : constant Var_Info := Var_Maps.Element (Ctx.Vars, BKey);
                     Can_Load : constant Boolean :=
                       BVI.Kind = VK_Global
                       or else (Allow_Captured
                                and then Node_Valid (BVI.Owner_Subp)
                                and then Is_Strict_Ancestor_Subp (Ctx, BVI.Owner_Subp, Can_Subp)
                                and then BVI.Captured_Slot > 0
                                and then Subp_Maps.Contains (Ctx.Subps, BVI.Owner_Subp));
                  begin
                     if Can_Load and then Length (BVI.Pir_Type) > 0 then
                        declare
                           PTy : constant String := To_String (BVI.Pir_Type);
                           Aln : constant Natural := Natural'Max (1, BVI.Align);
                           BP  : constant String := Emit_Var_Addr (Ctx, BVI);
                           P0  : constant String := Next_Reg (Ctx.E, "dsgp0");
                           P1  : constant String := Next_Reg (Ctx.E, "dsgp1");
                           LoV : constant String := Next_Reg (Ctx.E, "dsglo");
                           HiV : constant String := Next_Reg (Ctx.E, "dsghi");
                        begin
                           Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PTy & ", " & BP & ", 0");
                           Emit_Inst (Ctx.E, LoV & " = load." & PTy & " " & P0 & ", align " & Img (Aln));
                           Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PTy & ", " & BP & ", 1");
                           Emit_Inst (Ctx.E, HiV & " = load." & PTy & " " & P1 & ", align " & Img (Aln));
                           Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, K, To_Unbounded_String (LoV));
                           Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, K, To_Unbounded_String (HiV));
                        end;
                     end if;
                  end;
               end if;
            end if;
         end;
                  Node_Str_Maps.Next (C);
         end loop;
      end;
   end Reload_Dyn_Sub_Bounds;

   procedure Collect_Subp_Frame_Layout
     (Ctx       : A95_CG_State.Context;
      Body_Node : Node_Id;
      Can_Subp  : Node_Id;
      Slot_Map  : out Node_Int_Maps.Map;
      Slot_Cnt  : out Natural;
      FTy_Name  : out Unbounded_String;
      Bind_Vars : Boolean := False)
   is
      BRec : constant Node_Rec := Get_Node (Body_Node);
      SI   : Subp_Info := Resolve_Or_Register_Subp (Ctx, Body_Node);
      Is_C : constant Boolean := SI.Is_C_Export;

      procedure Add_Frame_Slot (DN : Node_Id; Decl_N : Node_Id := Nil_Node_Id) is
      begin
         if Node_Valid (DN) and then not Node_Int_Maps.Contains (Slot_Map, DN) then
            Slot_Cnt := Slot_Cnt + 1;
            Node_Int_Maps.Include (Slot_Map, DN, Slot_Cnt);
            if Node_Valid (Decl_N) and then not Node_Int_Maps.Contains (Slot_Map, Decl_N) then
               Node_Int_Maps.Include (Slot_Map, Decl_N, Slot_Cnt);
            end if;
         elsif Node_Valid (Decl_N) and then not Node_Int_Maps.Contains (Slot_Map, Decl_N) then
            Slot_Cnt := Slot_Cnt + 1;
            Node_Int_Maps.Include (Slot_Map, Decl_N, Slot_Cnt);
         end if;
      end Add_Frame_Slot;

      procedure Register_Constraint_Items (Items : List_Slice) is
      begin
         for CI in 1 .. List_Length (Items) loop
            declare
               Item_N : constant Node_Id := List_Item (Items, CI);
            begin
               Add_Frame_Slot (Item_N);
               if Bind_Vars and then Node_Valid (Item_N) and then not Var_Maps.Contains (Ctx.Vars, Item_N) then
                  declare
                     BVI : Var_Info;
                  begin
                     BVI.Kind          := VK_Local_Alloca;
                     BVI.Pir_Type      := To_Unbounded_String ("i64");
                     BVI.Align         := 8;
                     BVI.Owner_Subp    := Can_Subp;
                     BVI.Captured_Slot := Node_Int_Maps.Element (Slot_Map, Item_N);
                     Var_Maps.Include (Ctx.Vars, Item_N, BVI);
                     Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, Item_N, To_Unbounded_String ("__captured"));
                     Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, Item_N, To_Unbounded_String ("__captured"));
                  end;
               end if;
            end;
         end loop;
      end Register_Constraint_Items;

      procedure Collect_Frame_Decl (D : Node_Id);
      procedure Collect_Frame_Stmts (Stmts : List_Slice);

      procedure Collect_Frame_List (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            Collect_Frame_Decl (List_Item (Items, I));
         end loop;
      end Collect_Frame_List;

      procedure Collect_Frame_Handlers (Handlers : List_Slice) is
      begin
         for I in 1 .. List_Length (Handlers) loop
            declare
               HR : constant Node_Rec := Get_Node (List_Item (Handlers, I));
            begin
               if Node_Valid (HR.C1) then
                  Add_Frame_Slot (First_Def_Name (HR.C1), HR.C1);
               end if;
               Collect_Frame_Stmts (HR.L2);
            end;
         end loop;
      end Collect_Frame_Handlers;

      procedure Collect_Frame_Stmts (Stmts : List_Slice) is
      begin
         for I in 1 .. List_Length (Stmts) loop
            declare
               SR : constant Node_Rec := Get_Node (List_Item (Stmts, I));
            begin
               if SR.Elem_Kind = A_Statement then
                  case SR.Stmt_Kind is
                     when A_Block_Statement =>
                        Collect_Frame_List (SR.L1);
                        Collect_Frame_Stmts (SR.L2);
                        Collect_Frame_Handlers (SR.L3);
                     when An_If_Statement =>
                        for P in 1 .. List_Length (SR.L1) loop
                           Collect_Frame_Stmts (Get_Node (List_Item (SR.L1, P)).L1);
                        end loop;
                     when A_Case_Statement =>
                        for P in 1 .. List_Length (SR.L1) loop
                           Collect_Frame_Stmts (Get_Node (List_Item (SR.L1, P)).L2);
                        end loop;
                     when A_For_Loop_Statement =>
                        if Node_Valid (SR.C2) then
                           Add_Frame_Slot (First_Def_Name (SR.C2), SR.C2);
                        end if;
                        Collect_Frame_Stmts (SR.L1);
                     when A_Loop_Statement | A_While_Loop_Statement =>
                        Collect_Frame_Stmts (SR.L1);
                     when An_Accept_Statement =>
                        for AI in 1 .. List_Length (SR.L1) loop
                           declare
                              PS   : constant Node_Id := List_Item (SR.L1, AI);
                              PRec : constant Node_Rec := Get_Node (PS);
                           begin
                              for AJ in 1 .. List_Length (PRec.L1) loop
                                 declare
                                    ADN : constant Node_Id := List_Item (PRec.L1, AJ);
                                    APT : constant Node_Id := Param_Ada_Type (PS, ADN);
                                    ATI : constant Type_Info := Get_Type_Info (Ctx, APT);
                                 begin
                                    Add_Frame_Slot (ADN);
                                    if Is_Out_Or_InOut (PRec.Mode_Kind)
                                      and then ATI.Kind = TK_Record
                                      and then Has_Defaulted_Discriminants (APT)
                                    then
                                       Slot_Cnt := Slot_Cnt + 1;
                                    end if;
                                 end;
                              end loop;
                           end;
                        end loop;
                        Collect_Frame_Stmts (SR.L2);
                        Collect_Frame_Handlers (SR.L3);
                     when A_Selective_Accept_Statement
                        | A_Timed_Entry_Call_Statement
                        | A_Conditional_Entry_Call_Statement
                        | An_Asynchronous_Select_Statement =>
                        for P in 1 .. List_Length (SR.L1) loop
                           declare
                              PR : constant Node_Rec := Get_Node (List_Item (SR.L1, P));
                           begin
                              Collect_Frame_Stmts (PR.L1);
                              Collect_Frame_Stmts (PR.L2);
                           end;
                        end loop;
                     when others =>
                        null;
                  end case;
               end if;
            end;
         end loop;
      end Collect_Frame_Stmts;

      procedure Collect_Frame_Decl (D : Node_Id) is
         DR : Node_Rec;
      begin
         if not Node_Valid (D) then
            return;
         end if;
         DR := Get_Node (D);
         if DR.Elem_Kind /= A_Declaration then
            return;
         end if;
         case DR.Decl_Kind is
            when A_Variable_Declaration | A_Constant_Declaration | An_Object_Renaming_Declaration =>
               -- Inline scalar range or constrained access bounds slots (keyed by DR.C1 or constraint items)
               if (DR.Decl_Kind = A_Variable_Declaration or else DR.Decl_Kind = A_Constant_Declaration)
                 and then Node_Valid (DR.C1)
                 and then Get_Node (DR.C1).Elem_Kind = A_Definition
                 and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (DR.C1).C2)
               then
                  declare
                     Constr : constant Node_Id          := Get_Node (DR.C1).C2;
                     CK     : constant Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                  begin
                     if (CK = A_Simple_Expression_Range or else CK = A_Range_Attribute_Reference) then
                        Add_Frame_Slot (DR.C1);
                     elsif (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                        Register_Constraint_Items (Get_Node (Constr).L1);
                     end if;
                  end;
               end if;
               if List_Length (DR.L1) > 0 then
                  for J in 1 .. List_Length (DR.L1) loop
                     declare
                        DN : constant Node_Id := List_Item (DR.L1, J);
                     begin
                        if List_Length (DR.L1) = 1 then
                           Add_Frame_Slot (DN, D);
                        else
                           Add_Frame_Slot (DN, Nil_Node_Id);
                        end if;
                        declare
                           Ren_Mut_Disc : Boolean := False;
                           ROT          : Node_Id := Get_Node (DN).Sem_Type;
                        begin
                           if DR.Decl_Kind = An_Object_Renaming_Declaration then
                              if not Node_Valid (ROT) then
                                 ROT := DR.Sem_Type;
                              end if;
                              if not Node_Valid (ROT) and then Node_Valid (DR.C1) then
                                 ROT := Get_Node (DR.C1).Sem_Type;
                              end if;
                              if Node_Valid (ROT)
                                and then Get_Type_Info (Ctx, ROT).Kind = TK_Record
                                and then Has_Defaulted_Discriminants (ROT)
                              then
                                 -- Reserve slot + 1 for the spilled i8 constrained flag pointer
                                 Slot_Cnt     := Slot_Cnt + 1;
                                 Ren_Mut_Disc := True;
                              end if;
                           end if;
                           if Bind_Vars and then Node_Valid (DN) and then not Var_Maps.Contains (Ctx.Vars, DN) then
                              declare
                                 OT : Node_Id := ROT;
                                 TI : Type_Info;
                                 VI : Var_Info;
                              begin
                                 -- Match Emit_Object_Decl / Resolve_Obj_Type: preserve inline constrained
                                 -- subtype indications (e.g. `S : String (1 .. 3)`) so separate subunits
                                 -- bind statically constrained arrays as VK_Local_Alloca, not VK_Dyn_Array!
                                 if (DR.Decl_Kind = A_Variable_Declaration or else DR.Decl_Kind = A_Constant_Declaration)
                                   and then Node_Valid (DR.C1)
                                   and then Get_Node (DR.C1).Elem_Kind = A_Definition
                                   and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (DR.C1).C2)
                                   and then (Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = An_Index_Constraint or else Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Discriminant_Constraint or else Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Simple_Expression_Range or else Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Range_Attribute_Reference or else Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Digits_Constraint or else Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Delta_Constraint)
                                 then
                                    OT := DR.C1;
                                 end if;
                                 if not Node_Valid (OT) then
                                    OT := DR.Sem_Type;
                                 end if;
                                 if not Node_Valid (OT) and then Node_Valid (DR.C1) then
                                    OT := Get_Node (DR.C1).Sem_Type;
                                 end if;
                                 TI := Get_Type_Info (Ctx, OT);
                                 VI.Ada_Type      := OT;
                                 VI.Align         := Natural'Max (1, TI.Align);
                                 VI.Owner_Subp    := Can_Subp;
                                 VI.Captured_Slot := Node_Int_Maps.Element (Slot_Map, DN);
                                 if DR.Decl_Kind = An_Object_Renaming_Declaration then
                                    VI.Kind     := VK_Local_Ptr;
                                    if TI.Kind = TK_Scalar then
                                       VI.Pir_Type := TI.Pir_Type;
                                    else
                                       VI.Pir_Type := To_Unbounded_String ("ptr");
                                    end if;
                                    if Ren_Mut_Disc then
                                       VI.Constrained_Reg := To_Unbounded_String ("__captured");
                                    end if;
                                 elsif TI.Kind = TK_Scalar then
                                    VI.Kind     := VK_Local_Alloca;
                                    VI.Pir_Type := TI.Pir_Type;
                                 elsif TI.Kind = TK_Class_Wide then
                                    VI.Kind     := VK_Local_Ptr;
                                    VI.Pir_Type := To_Unbounded_String ("ptr");
                                 elsif TI.Kind = TK_Unconstrained_Array
                                   or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                                 then
                                    VI.Kind     := VK_Dyn_Array;
                                    VI.Pir_Type := To_Unbounded_String ("ptr");
                                    VI.NDims    := TI.NDims;
                                    VI.Has_Desc := True;
                                 else
                                    VI.Kind     := VK_Local_Alloca;
                                    VI.Pir_Type := To_Unbounded_String ("ptr");
                                 end if;
                                 Var_Maps.Include (Ctx.Vars, DN, VI);
                                 if List_Length (DR.L1) = 1 then
                                    Var_Maps.Include (Ctx.Vars, D, VI);
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end loop;
               else
                  Add_Frame_Slot (First_Def_Name (D), D);
               end if;
            when An_Ordinary_Type_Declaration =>
               -- Controlled access-type collection finalization handle slot (RM 7.6.1)
               if Is_Access_To_Object (D) then
                  declare
                     Des_T : constant Node_Id := Designated_Type (D);
                     ADN   : constant Node_Id := First_Def_Name (D);
                  begin
                     if Node_Valid (Des_T)
                       and then (Type_Has_Controlled_Parts (Ctx, Des_T) or else Is_Class_Wide (Des_T))
                     then
                        Add_Frame_Slot (ADN, D);
                        if Bind_Vars and then not Var_Maps.Contains (Ctx.Vars, D) then
                           declare
                              AVI : Var_Info;
                           begin
                              AVI.Kind          := VK_Local_Alloca;
                              AVI.Pir_Type      := To_Unbounded_String ("ptr");
                              AVI.Align         := 8;
                              AVI.Owner_Subp    := Can_Subp;
                              AVI.Captured_Slot := Node_Int_Maps.Element (Slot_Map, D);
                              Var_Maps.Include (Ctx.Vars, D, AVI);
                              if Node_Valid (ADN) then
                                 Var_Maps.Include (Ctx.Vars, ADN, AVI);
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;
               -- Frozen dynamic constraints on access type designated subtype (e.g. `type P is access Integer range 1 .. M;`)
               if Node_Valid (DR.C2)
                 and then Get_Node (DR.C2).Elem_Kind = A_Definition
                 and then Get_Node (DR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (DR.C2).Type_Kind = An_Access_Type_Definition
                 and then Node_Valid (Get_Node (DR.C2).C1)
                 and then Get_Node (Get_Node (DR.C2).C1).Elem_Kind = A_Definition
                 and then Get_Node (Get_Node (DR.C2).C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Get_Node (DR.C2).C1).C2)
               then
                  declare
                     Des_Sub : constant Node_Id          := Get_Node (DR.C2).C1;
                     Constr  : constant Node_Id          := Get_Node (Des_Sub).C2;
                     CK      : constant Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                  begin
                     if (CK = A_Simple_Expression_Range or else CK = A_Range_Attribute_Reference) then
                        Add_Frame_Slot (Des_Sub);
                        if Bind_Vars and then not Var_Maps.Contains (Ctx.Vars, Des_Sub) then
                           declare
                              DTI : constant Type_Info := Get_Type_Info (Ctx, Des_Sub);
                              BVI : Var_Info;
                           begin
                              if DTI.Kind = TK_Scalar then
                                 BVI.Kind          := VK_Local_Alloca;
                                 BVI.Pir_Type      := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, DTI));
                                 BVI.Align         := Natural'Max (1, DTI.Align);
                                 BVI.Owner_Subp    := Can_Subp;
                                 BVI.Captured_Slot := Node_Int_Maps.Element (Slot_Map, Des_Sub);
                                 Var_Maps.Include (Ctx.Vars, Des_Sub, BVI);
                                 Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, Des_Sub, To_Unbounded_String ("__captured"));
                                 Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, Des_Sub, To_Unbounded_String ("__captured"));
                              end if;
                           end;
                        end if;
                     elsif (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                        Register_Constraint_Items (Get_Node (Constr).L1);
                     end if;
                  end;
               elsif Node_Valid (DR.C2)
                 and then Get_Node (DR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (DR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (DR.C2).C1)
                 and then Get_Node (Get_Node (DR.C2).C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Get_Node (DR.C2).C1).C2)
               then
                  declare
                     DDN    : constant Node_Id := First_Def_Name (D);
                     Par_S  : constant Node_Id := Get_Node (DR.C2).C1;
                     Constr : constant Node_Id := Get_Node (Par_S).C2;
                     CK     : constant Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                  begin
                     Add_Frame_Slot (DDN, D);
                     if (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                        Register_Constraint_Items (Get_Node (Constr).L1);
                     end if;
                  end;
               end if;
            when A_Subtype_Declaration =>
               declare
                  SDN : constant Node_Id := First_Def_Name (D);
               begin
                  Add_Frame_Slot (SDN, D);
                  if Node_Valid (DR.C2)
                    and then Get_Node (DR.C2).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (DR.C2).C2)
                    and then (Get_Node (Get_Node (DR.C2).C2).Constraint_Kind = An_Index_Constraint or else Get_Node (Get_Node (DR.C2).C2).Constraint_Kind = A_Discriminant_Constraint)
                  then
                     Register_Constraint_Items (Get_Node (Get_Node (DR.C2).C2).L1);
                  end if;
                  if Bind_Vars and then not Var_Maps.Contains (Ctx.Vars, D) then
                     declare
                        STI : constant Type_Info := Get_Type_Info (Ctx, D);
                        BVI : Var_Info;
                     begin
                        if STI.Kind = TK_Scalar
                          and then Node_Valid (DR.C2)
                          and then Get_Node (DR.C2).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (DR.C2).C2)
                          and then (Get_Node (Get_Node (DR.C2).C2).Constraint_Kind = A_Simple_Expression_Range or else Get_Node (Get_Node (DR.C2).C2).Constraint_Kind = A_Range_Attribute_Reference)
                          and then not (Ctx.Sem /= null and then Has_Sem (D)
                                        and then Get_Sem (Ctx.Sem, D).Has_Static_Lo
                                        and then Get_Sem (Ctx.Sem, D).Has_Static_Hi)
                        then
                           BVI.Kind          := VK_Local_Alloca;
                           BVI.Pir_Type      := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, STI));
                           BVI.Align         := Natural'Max (1, STI.Align);
                           BVI.Owner_Subp    := Can_Subp;
                           BVI.Captured_Slot := Node_Int_Maps.Element (Slot_Map, D);
                           Var_Maps.Include (Ctx.Vars, D, BVI);
                           Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, D, To_Unbounded_String ("__captured"));
                           Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, D, To_Unbounded_String ("__captured"));
                           if Node_Valid (SDN) then
                              Var_Maps.Include (Ctx.Vars, SDN, BVI);
                              Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, SDN, To_Unbounded_String ("__captured"));
                              Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, SDN, To_Unbounded_String ("__captured"));
                           end if;
                        end if;
                     end;
                  end if;
               end;
            when A_Single_Task_Declaration | A_Single_Protected_Declaration =>
               Add_Frame_Slot (First_Def_Name (D), D);
            when A_Package_Declaration =>
               Collect_Frame_List (DR.L2);
               Collect_Frame_List (DR.L3);
            when A_Package_Body_Declaration =>
               if not (Node_Valid (DR.Sem_Decl)
                       and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration)
               then
                  Collect_Frame_List (DR.L2);
                  Collect_Frame_Stmts (DR.L3);
                  Collect_Frame_Handlers (DR.L4);
               end if;
            when A_Package_Body_Stub =>
               -- Separate package body subunits emit their own declarations as exported globals
               -- (see Emit_Unit: A_Package_Body_Subunit), never in the enclosing subprogram frame.
               -- Recursing into Subunit_Map here would cause parent and grandchild subunits to
               -- disagree on the frame layout whenever the parent is compiled before the subunit!
               null;
            when A_Package_Instantiation
               | A_Procedure_Instantiation
               | A_Function_Instantiation
            =>
               if Ctx.Sem /= null and then Has_Sem (D) then
                  declare
                     FObjs : constant Node_Vecs.Vector := Get_Sem (Ctx.Sem, D).Formal_Obj_Decls;
                  begin
                     for FI in 1 .. Natural (Node_Vecs.Length (FObjs)) loop
                        Collect_Frame_Decl (Node_Vecs.Element (FObjs, FI));
                     end loop;
                  end;
               end if;
               Collect_Frame_Decl (DR.Sem_Decl);
               Collect_Frame_Decl (DR.Sem_Body);
            when others =>
               null;
         end case;
      end Collect_Frame_Decl;

      Spec_L2 : List_Slice := Empty_Slice;
      Flat_P  : Natural := 0;

      function Spec_Param_At (Idx : Positive) return Node_Id is
         K : Natural := 0;
      begin
         for SI_I in 1 .. List_Length (Spec_L2) loop
            declare
               SPS : constant Node_Id := List_Item (Spec_L2, SI_I);
            begin
               for SI_J in 1 .. List_Length (Get_Node (SPS).L1) loop
                  K := K + 1;
                  if K = Idx then
                     return List_Item (Get_Node (SPS).L1, SI_J);
                  end if;
               end loop;
            end;
         end loop;
         return Nil_Node_Id;
      end Spec_Param_At;
   begin
      if Bind_Vars and then Node_Valid (Can_Subp) and then Can_Subp /= Body_Node then
         Spec_L2 := Get_Node (Can_Subp).L2;
      end if;
      Node_Int_Maps.Clear (Slot_Map);
      Slot_Cnt := 0;

      for I in 1 .. List_Length (BRec.L2) loop
         declare
            PS   : constant Node_Id := List_Item (BRec.L2, I);
            PRec : constant Node_Rec := Get_Node (PS);
            Is_A : constant Boolean := PRec.Trait_Kind = An_Access_Definition_Trait;
         begin
            for J in 1 .. List_Length (PRec.L1) loop
               Flat_P := Flat_P + 1;
               declare
                  DN          : constant Node_Id := List_Item (PRec.L1, J);
                  PT          : constant Node_Id := Param_Ada_Type (PS, DN);
                  TI          : constant Type_Info := Get_Type_Info (Ctx, PT);
                  Is_Mut_Disc : constant Boolean :=
                    not Is_C
                    and then not Is_A
                    and then Is_Out_Or_InOut (PRec.Mode_Kind)
                    and then TI.Kind = TK_Record
                    and then Has_Defaulted_Discriminants (PT);
               begin
                  Add_Frame_Slot (DN);
                  if Is_Mut_Disc then
                     -- Reserve slot + 1 for the spilled i8 constrained flag pointer
                     Slot_Cnt := Slot_Cnt + 1;
                  end if;
                  if Bind_Vars and then Node_Valid (DN) and then not Var_Maps.Contains (Ctx.Vars, DN) then
                     declare
                        VI    : Var_Info;
                        Sp_DN : constant Node_Id := Spec_Param_At (Flat_P);
                     begin
                        VI.Ada_Type      := PT;
                        VI.Align         := Natural'Max (1, TI.Align);
                        VI.Owner_Subp    := Can_Subp;
                        VI.Captured_Slot := Node_Int_Maps.Element (Slot_Map, DN);
                        if Is_A then
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           VI.Align    := 8;
                        elsif TI.Kind = TK_Unconstrained_Array
                          or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                        then
                           VI.Kind     := VK_Uncon_Array_Param;
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           VI.NDims    := Natural'Max (1, TI.NDims);
                           VI.Has_Desc := True;
                        elsif TI.Kind /= TK_Scalar then
                           VI.Kind     := VK_Param_Ptr;
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           if Is_Mut_Disc then
                              VI.Constrained_Reg := To_Unbounded_String ("__captured");
                           elsif not Is_Unconstrained (PT)
                             or else (TI.Kind = TK_Record and then not Has_Defaulted_Discriminants (PT))
                           then
                              VI.Is_Constrained := True;
                           end if;
                        else
                           VI.Kind     := VK_Local_Alloca;
                           if Length (TI.Pir_Type) > 0 then
                              VI.Pir_Type := TI.Pir_Type;
                           else
                              VI.Pir_Type := To_Unbounded_String ("i32");
                           end if;
                        end if;
                        Var_Maps.Include (Ctx.Vars, DN, VI);
                        if Node_Valid (Sp_DN) and then Sp_DN /= DN then
                           Var_Maps.Include (Ctx.Vars, Sp_DN, VI);
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end loop;

      Collect_Frame_List (BRec.L3);
      Collect_Frame_Stmts (BRec.L4);
      Collect_Frame_Handlers (BRec.L5);

      declare
         FNm     : constant String := "@Frame_" & Sanitize_Ident (To_String (SI.Pir_Name));
         FTy_Def : Unbounded_String := To_Unbounded_String ("type " & FNm & " = { ptr");
      begin
         for K in 1 .. Slot_Cnt loop
            Append (FTy_Def, ", ptr");
         end loop;
         Append (FTy_Def, " }");
         Add_Type_Decl (Ctx.E, To_String (FTy_Def));

         SI.Has_Frame  := True;
         SI.Frame_Type := To_Unbounded_String (FNm);
         Subp_Maps.Include (Ctx.Subps, Can_Subp, SI);
         if Body_Node /= Can_Subp then
            Subp_Maps.Include (Ctx.Subps, Body_Node, SI);
         end if;
         FTy_Name := To_Unbounded_String (FNm);
      end;
   end Collect_Subp_Frame_Layout;

   procedure Emit_Subprogram_Body
     (Ctx         : A95_CG_State.Context;
      Body_Node   : Node_Id;
      Is_Exported : Boolean := False)
   is
      BRec         : constant Node_Rec := Get_Node (Body_Node);
      SI           : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Body_Node);
      Snap         : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
      Saved_Labels   : constant Node_Int_Maps.Map := Ctx.Label_Cleanups;
      Saved_Dyn_Lo   : constant Node_Str_Maps.Map := Ctx.Dyn_Sub_Lo;
      Saved_Dyn_Hi   : constant Node_Str_Maps.Map := Ctx.Dyn_Sub_Hi;
      Saved_Acc_Cols : constant Node_Str_Maps.Map := Ctx.Acc_Collections;
      Saved_Cons     : Node_Str_Maps.Map;
      Saved        : Func_Buffer;
      Is_C         : constant Boolean := SI.Is_C_Export;
      Link         : constant String := A95_Containers.Sel_Str (Is_Exported or else Is_C, "export ", "");
      NeedsSL      : constant Boolean := (not Is_C) and then SI.Needs_SL;
      Params       : constant String :=
        Build_Param_Sig (Ctx, Body_Node, NeedsSL, SI.Ret_Composite, SI.Ret_Type,
          With_Names => True, Is_C_ABI => Is_C);
      Ret_Pir      : Unbounded_String;
      CC_Str       : constant String := A95_Containers.Sel_Str (Is_C, """c""", """internal""");
      PNames       : Str_Vecs.Vector;
      PIdx         : Natural := 0;
      Can_Subp     : Node_Id := Body_Node;
      Inst_Init_Sym : constant String := To_String (Pending_Lib_Inst_Init_Sym);
   begin
      if Node_Valid (SI.Decl_Node) then
         Can_Subp := SI.Decl_Node;
      end if;
      Pending_Lib_Inst_Init_Sym := Null_Unbounded_String;
      if not SI.Is_Function or else SI.Ret_Composite then
         Ret_Pir := To_Unbounded_String ("void");
      elsif SI.Ret_Uncon_Arr or else SI.Ret_ClassWide or else SI.Ret_By_Ref then
         Ret_Pir := To_Unbounded_String ("ptr");
      else
         Ret_Pir := Get_Type_Info (Ctx, SI.Ret_Type).Pir_Type;
         if Length (Ret_Pir) = 0 then
            Ret_Pir := To_Unbounded_String ("i32");
         end if;
      end if;

      Reset_Subp_State (Ctx);
      Node_Int_Maps.Clear (Ctx.Label_Cleanups);
      Node_Str_Maps.Clear (Ctx.Acc_Collections);
      if Params'Length > 0 and then Params (Params'First) = '(' then
         Begin_Func (Ctx.E, Saved, Link & "func " & To_String (SI.Pir_Name) & Params);
      else
         Begin_Func (Ctx.E, Saved,
           Link & "func " & To_String (SI.Pir_Name) & "(" & Params & ") -> " &
           To_String (Ret_Pir) & " cc " & CC_Str);
      end if;

      Ctx.Cur_Subp_Node  := Can_Subp;
      Ctx.Cur_Is_Func    := SI.Is_Function;
      Ctx.Cur_Ret_Type   := SI.Ret_Type;
      Ctx.Cur_Ret_Comp   := SI.Ret_Composite;
      Ctx.Cur_Ret_Uncon  := SI.Ret_Uncon_Arr;
      Ctx.Cur_Ret_By_Ref := SI.Ret_By_Ref;

      -- Access-Before-Elaboration check (RM 3.11(14))
      if Ctx.Enable_Checks and then not Is_C and then not Is_Runtime_Unit (Ctx)
        and then Length (SI.Elab_Flag) > 0
      then
         declare
            FA  : constant String := Next_Reg (Ctx.E, "abfa");
            FV  : constant String := Next_Reg (Ctx.E, "abfv");
            Bad : constant String := Next_Reg (Ctx.E, "abbad");
         begin
            Emit_Inst (Ctx.E, FA & " = addr " & To_String (SI.Elab_Flag));
            Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
            Emit_Inst (Ctx.E, Bad & " = cmp_eq.i8 " & FV & ", 0");
            Emit_Check_Fail_If (Ctx, Bad, Program_Error_Tag (Ctx));
         end;
      end if;

      Parse_Sig_Params (Params, PNames);

      if NeedsSL and then Natural (Str_Vecs.Length (PNames)) > PIdx then
         PIdx := PIdx + 1;
         Ctx.Cur_SL_Reg := Str_Vecs.Element (PNames, PIdx);
      end if;
      if SI.Ret_Composite and then Natural (Str_Vecs.Length (PNames)) > PIdx then
         PIdx := PIdx + 1;
         Ctx.Cur_Ret_Ptr := Str_Vecs.Element (PNames, PIdx);
      elsif SI.Ret_Composite then
         Ctx.Cur_Ret_Ptr := To_Unbounded_String ("%__ret_ptr");
      end if;

      -- Preload any captured outer Constrained_Reg flags and dynamic subtype bounds into this function's
      -- entry block so all nested uses (including a95_cg_expr*.adb) see dominating local SSA values!
      declare
         Var_Keys : Node_Vecs.Vector;
      begin
         declare
            C : Var_Maps.Cursor := Var_Maps.First (Ctx.Vars);
         begin
            while Var_Maps.Has_Element (C) loop
            declare
               K  : constant Node_Id := Var_Maps.Key (C);
               VI : constant Var_Info := Var_Maps.Element (C);
            begin
               if Length (VI.Constrained_Reg) > 0
                 and then Node_Valid (VI.Owner_Subp)
                 and then VI.Owner_Subp /= Can_Subp
               then
                  Node_Vecs.Append (Var_Keys, K);
               end if;
            end;
                        Var_Maps.Next (C);
            end loop;
         end;

         for VI_Idx in 1 .. Natural (Node_Vecs.Length (Var_Keys)) loop
            declare
               K  : constant Node_Id := Node_Vecs.Element (Var_Keys, VI_Idx);
               VI : Var_Info := Var_Maps.Element (Ctx.Vars, K);
            begin
               Node_Str_Maps.Include (Saved_Cons, K, VI.Constrained_Reg);
               if not Is_C and then NeedsSL and then VI.Captured_Slot > 0
                 and then Is_Strict_Ancestor_Subp (Ctx, VI.Owner_Subp, Can_Subp)
                 and then Subp_Maps.Contains (Ctx.Subps, VI.Owner_Subp)
                 and then Length (Subp_Maps.Element (Ctx.Subps, VI.Owner_Subp).Frame_Type) > 0
               then
                  declare
                     OInfo : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, VI.Owner_Subp);
                     F_Ptr : constant String := Emit_Static_Link_To (Ctx, VI.Owner_Subp);
                     FP    : constant String := Next_Reg (Ctx.E, "capcf");
                     CP    : constant String := Next_Reg (Ctx.E, "capcp");
                     CV    : constant String := Next_Reg (Ctx.E, "capcon");
                  begin
                     Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (OInfo.Frame_Type) & ", "
                       & F_Ptr & ", " & Img (VI.Captured_Slot + 1));
                     Emit_Inst (Ctx.E, CP & " = load.ptr " & FP & ", align 8");
                     Emit_Inst (Ctx.E, CV & " = load.i8 " & CP & ", align 1");
                     VI.Constrained_Reg := To_Unbounded_String (CV);
                     Var_Maps.Include (Ctx.Vars, K, VI);
                  end;
               else
                  VI.Constrained_Reg := Null_Unbounded_String;
                  Var_Maps.Include (Ctx.Vars, K, VI);
               end if;
            end;
         end loop;

         -- Rebuild Dyn_Sub_Lo / Dyn_Sub_Hi for this function from global or captured-frame [2 x PTy] slots
         Reload_Dyn_Sub_Bounds
           (Ctx, Saved_Dyn_Lo, Saved_Dyn_Hi,
            Allow_Captured => not Is_C and then NeedsSL,
            Can_Subp       => Can_Subp);
      end;

      -- Prepare static-link capture frame if this subprogram contains nested subprograms/tasks/protected units.
      -- Note: even C-exported subprograms (which receive no incoming static link) can contain nested
      -- subprograms that capture their locals/parameters via a local frame with slot 0 = null.
      if Decl_List_Has_Nested_Capturers (BRec.L3)
        or else Stmts_Have_Nested_Capturers (BRec.L4)
        or else Handlers_Have_Nested_Capturers (BRec.L5)
      then
         declare
            Slot_Cnt : Natural := 0;
            FTy_U    : Unbounded_String;
            Frm      : constant String := Next_Reg (Ctx.E, "frame");
            S0       : constant String := Next_Reg (Ctx.E, "fsl");
         begin
            Collect_Subp_Frame_Layout
              (Ctx       => Ctx,
               Body_Node => Body_Node,
               Can_Subp  => Can_Subp,
               Slot_Map  => Ctx.Cur_Frame_Slots,
               Slot_Cnt  => Slot_Cnt,
               FTy_Name  => FTy_U,
               Bind_Vars => False);
            declare
               FTy_Name : constant String := To_String (FTy_U);
               Frm_Sz   : constant Natural := (Slot_Cnt + 1) * 8;
            begin
               Emit_Entry_Alloca (Ctx.E, Frm & " = alloca " & FTy_Name & ", align 8");
               Emit_Inst (Ctx.E, "memset " & Frm & ", 0, " & Img (Frm_Sz) & ", align 8");
               Emit_Inst (Ctx.E, S0 & " = field_ptr " & FTy_Name & ", " & Frm & ", 0");
               if Length (Ctx.Cur_SL_Reg) > 0 then
                  Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_SL_Reg) & ", " & S0 & ", align 8");
               else
                  Emit_Inst (Ctx.E, "store.ptr null, " & S0 & ", align 8");
               end if;
               Ctx.Cur_Frame_Reg  := To_Unbounded_String (Frm);
               Ctx.Cur_Frame_Type := FTy_U;
            end;
         end;
      end if;

      -- Bind formal parameters (L2) to local allocas / ptrs / copy-outs
      for I in 1 .. List_Length (BRec.L2) loop
         declare
            PS   : constant Node_Id := List_Item (BRec.L2, I);
            PRec : constant Node_Rec := Get_Node (PS);
            Mode : constant Mode_Kinds := PRec.Mode_Kind;
            Is_A : constant Boolean := PRec.Trait_Kind = An_Access_Definition_Trait;
         begin
            for J in 1 .. List_Length (PRec.L1) loop
               PIdx := PIdx + 1;
               declare
                  DN          : constant Node_Id := List_Item (PRec.L1, J);
                  PT          : constant Node_Id := Param_Ada_Type (PS, DN);
                  TI          : constant Type_Info := Get_Type_Info (Ctx, PT);
                  Al          : constant Natural := Natural'Max (1, TI.Align);
                  Is_Mut_Disc : constant Boolean :=
                    not Is_C
                    and then not Is_A
                    and then Is_Out_Or_InOut (Mode)
                    and then TI.Kind = TK_Record
                    and then Has_Defaulted_Discriminants (PT);
                  PName_U     : Unbounded_String;
                  VI          : Var_Info;
               begin
                  if PIdx <= Natural (Str_Vecs.Length (PNames)) then
                     PName_U := Str_Vecs.Element (PNames, PIdx);
                  else
                     PName_U := To_Unbounded_String ("%p_" & Img (PIdx));
                  end if;
                  declare
                     PName : constant String := To_String (PName_U);
                  begin
                     VI.Ada_Type   := PT;
                     VI.Align      := Al;
                     VI.Owner_Subp := Can_Subp;

                     if Is_A then
                        -- Anonymous access parameter: ptr value + hidden i32 dynamic accessibility level
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "pacc");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                           Emit_Inst (Ctx.E, "store.ptr " & PName & ", " & Loc & ", align 8");
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           VI.Align    := 8;
                        end;
                        if not Is_C and then PIdx < Natural (Str_Vecs.Length (PNames)) then
                           PIdx := PIdx + 1;
                           VI.Acc_Level_Reg := Str_Vecs.Element (PNames, PIdx);
                        end if;
                     elsif TI.Kind = TK_Unconstrained_Array
                       or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                     then
                        if Is_C then
                           -- RM B.3(69): C ABI unconstrained array parameter is raw element data ptr
                           VI.Kind     := VK_Param_Ptr;
                           VI.Pir_Name := To_Unbounded_String (PName);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           VI.NDims    := Natural'Max (1, TI.NDims);
                        else
                           -- Build_Param_Sig ALWAYS passes Ada unconstrained/dynamic arrays as a single descriptor ptr
                           declare
                              Unp : Expr_Val;
                           begin
                              A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, PName, PT, Unp);
                              VI.Kind        := VK_Uncon_Array_Param;
                              VI.Pir_Name    := Unp.Reg;
                              VI.Pir_Type    := To_Unbounded_String ("ptr");
                              VI.NDims       := Unp.NDims;
                              VI.First_Regs  := Unp.First_Regs;
                              VI.Last_Regs   := Unp.Last_Regs;
                              VI.Has_Desc    := True;
                              VI.Desc_Global := To_Unbounded_String (PName);
                           end;
                        end if;
                     elsif TI.Kind /= TK_Scalar then
                        -- Composite (record, constrained array, class-wide, protected, task, fat_subp) passed by ptr
                        VI.Kind     := VK_Param_Ptr;
                        VI.Pir_Name := To_Unbounded_String (PName);
                        VI.Pir_Type := To_Unbounded_String ("ptr");
                        if Is_Mut_Disc and then PIdx < Natural (Str_Vecs.Length (PNames)) then
                           PIdx := PIdx + 1;
                           VI.Constrained_Reg := Str_Vecs.Element (PNames, PIdx);
                        elsif not Is_Unconstrained (PT)
                          or else (TI.Kind = TK_Record and then not Has_Defaulted_Discriminants (PT))
                        then
                           VI.Is_Constrained := True;
                        end if;
                     elsif Is_Out_Or_InOut (Mode) then
                        -- Scalar OUT / IN OUT: copy-in/copy-out via local alloca (RM 6.2).
                        -- RM 6.4.1(13): Access-type OUT parameters also receive the actual's initial value.
                        declare
                           PTy : constant String :=
                             A95_Containers.Sel_Str (Length (TI.Pir_Type) > 0, To_String (TI.Pir_Type), "i32");
                           Loc : constant String := Next_Reg (Ctx.E, "pio");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (Al));
                           if Mode = An_In_Out_Mode
                             or else (Mode = An_Out_Mode and then Is_Access (PT))
                           then
                              declare
                                 InV : constant String := Next_Reg (Ctx.E, "pin");
                              begin
                                 Emit_Inst (Ctx.E, InV & " = load." & PTy & " " & PName & ", align " & Img (Al));
                                 Emit_Inst (Ctx.E, "store." & PTy & " " & InV & ", " & Loc & ", align " & Img (Al));
                              end;
                           end if;
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String (PTy);
                           Copy_Out_Vecs.Append (Ctx.Copy_Outs, (Ptr_Reg   => To_Unbounded_String (PName),
                               Loc_Reg   => To_Unbounded_String (Loc),
                               Pir_Type  => To_Unbounded_String (PTy),
                               Align     => Al,
                               Ada_Type  => PT,
                               Byte_Size => 0));
                        end;
                     else
                        -- Scalar IN parameter: store into entry alloca for addressability / uniform Var_Info
                        declare
                           PTy : constant String :=
                             A95_Containers.Sel_Str (Length (TI.Pir_Type) > 0, To_String (TI.Pir_Type), "i32");
                           Loc : constant String := Next_Reg (Ctx.E, "pin");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (Al));
                           Emit_Inst (Ctx.E, "store." & PTy & " " & PName & ", " & Loc & ", align " & Img (Al));
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String (PTy);
                        end;
                     end if;
                  end;

                  Store_In_Capture_Frame (Ctx, DN, PS, VI);
                  if Is_Mut_Disc and then Length (VI.Constrained_Reg) > 0
                    and then VI.Captured_Slot > 0
                    and then Length (Ctx.Cur_Frame_Reg) > 0
                    and then Length (Ctx.Cur_Frame_Type) > 0
                  then
                     -- Spill i8 constrained flag into alloca and store ptr into capture frame slot + 1
                     declare
                        Loc_C : constant String := Next_Reg (Ctx.E, "conloc");
                        FS_C  : constant String := Next_Reg (Ctx.E, "cfsc");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Loc_C & " = alloca i8, align 1");
                        Emit_Inst (Ctx.E, "store.i8 " & To_String (VI.Constrained_Reg) & ", " & Loc_C & ", align 1");
                        Emit_Inst (Ctx.E, FS_C & " = field_ptr " & To_String (Ctx.Cur_Frame_Type) & ", "
                          & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (VI.Captured_Slot + 1));
                        Emit_Inst (Ctx.E, "store.ptr " & Loc_C & ", " & FS_C & ", align 8");
                     end;
                  end if;
                  Var_Maps.Include (Ctx.Vars, DN, VI);
               end;
            end loop;
         end;
      end loop;

      -- Reload enclosing access-type collection finalization marks into local SSA registers
      -- so allocators inside nested subprograms register onto the enclosing access type's master (RM 7.6.1).
      declare
         C : Node_Str_Maps.Cursor := Node_Str_Maps.First (Saved_Acc_Cols);
      begin
         while Node_Str_Maps.Has_Element (C) loop
         declare
            AK : constant Node_Id := Node_Str_Maps.Key (C);
         begin
            if Node_Valid (AK) and then Var_Maps.Contains (Ctx.Vars, AK) then
               declare
                  AVI : constant Var_Info := Var_Maps.Element (Ctx.Vars, AK);
               begin
                  if AVI.Kind = VK_Global and then Length (AVI.Pir_Name) > 0 then
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "acga");
                        CM : constant String := Next_Reg (Ctx.E, "accm");
                     begin
                        Emit_Inst (Ctx.E, GA & " = addr " & To_String (AVI.Pir_Name));
                        Emit_Inst (Ctx.E, CM & " = load.ptr " & GA & ", align 8");
                        Node_Str_Maps.Include (Ctx.Acc_Collections, AK, To_Unbounded_String (CM));
                     end;
                  elsif NeedsSL
                    and then Node_Valid (AVI.Owner_Subp)
                    and then AVI.Owner_Subp /= Can_Subp
                    and then AVI.Captured_Slot >= 0
                    and then Subp_Maps.Contains (Ctx.Subps, AVI.Owner_Subp)
                  then
                     declare
                        OInfo : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, AVI.Owner_Subp);
                        F_Ptr : constant String := Emit_Static_Link_To (Ctx, AVI.Owner_Subp);
                        FP    : constant String := Next_Reg (Ctx.E, "acfp");
                        SP    : constant String := Next_Reg (Ctx.E, "acsp");
                        CM    : constant String := Next_Reg (Ctx.E, "accm");
                     begin
                        Emit_Inst
                          (Ctx.E,
                           FP & " = field_ptr " & To_String (OInfo.Frame_Type) & ", "
                           & F_Ptr & ", " & Img (AVI.Captured_Slot));
                        Emit_Inst (Ctx.E, SP & " = load.ptr " & FP & ", align 8");
                        Emit_Inst (Ctx.E, CM & " = load.ptr " & SP & ", align 8");
                        Node_Str_Maps.Include (Ctx.Acc_Collections, AK, To_Unbounded_String (CM));
                     end;
                  end if;
               end;
            end if;
         end;
                  Node_Str_Maps.Next (C);
         end loop;
      end;

      -- Initialize library-level generic subprogram instance formal objects once on first call
      if Inst_Init_Sym'Length > 0 then
         Emit_Call_Or_Invoke (Ctx, Inst_Init_Sym, "");
      end if;

      -- Emit subprogram declarations (L3), statements (L4), and exception handlers (L5)
      Emit_Block_Body (Ctx, BRec.L3, BRec.L4, BRec.L5, Is_Subp => True);

      -- Ensure proper epilogue if control reaches end of subprogram body
      if not Is_Terminated (Ctx.E) then
         if SI.Is_Function then
            -- Reaching end of a function without executing a return raises Program_Error (RM 6.5)
            Emit_Unwind_To (Ctx, 0);
            Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
         else
            Emit_Copy_Outs (Ctx);
            Emit_Unwind_To (Ctx, 0);
            Emit_Term (Ctx.E, "ret");
         end if;
      end if;

      End_Func (Ctx.E, Saved);
      Restore_Subp_State (Ctx, Snap);
      Ctx.Label_Cleanups  := Saved_Labels;
      Ctx.Dyn_Sub_Lo      := Saved_Dyn_Lo;
      Ctx.Dyn_Sub_Hi      := Saved_Dyn_Hi;
      Ctx.Acc_Collections := Saved_Acc_Cols;
      declare
         C : Node_Str_Maps.Cursor := Node_Str_Maps.First (Saved_Cons);
      begin
         while Node_Str_Maps.Has_Element (C) loop
         declare
            K : constant Node_Id := Node_Str_Maps.Key (C);
         begin
            if Var_Maps.Contains (Ctx.Vars, K) then
               declare
                  VI : Var_Info := Var_Maps.Element (Ctx.Vars, K);
               begin
                  VI.Constrained_Reg := Node_Str_Maps.Element (C);
                  Var_Maps.Include (Ctx.Vars, K, VI);
               end;
            end if;
         end;
                  Node_Str_Maps.Next (C);
         end loop;
      end;
   end Emit_Subprogram_Body;

   -- =========================================================================
   -- Statements
   -- =========================================================================

   procedure Emit_Controlled_Array_Copy
     (Ctx       : A95_CG_State.Context;
      Dst_Ptr   : String;
      Src_Ptr   : String;
      Tot_Elems : String;
      Elem_Type : Node_Id;
      Elem_Sz   : Natural;
      Elem_Aln  : Natural;
      Is_Assign : Boolean)
   is
      Idx_A  : constant String := Next_Reg (Ctx.E, "cai");
      Has_E  : constant String := Next_Reg (Ctx.E, "cae");
      L_Hdr  : constant String := Next_Label (Ctx.E, "calp");
      L_Body : constant String := Next_Label (Ctx.E, "cabd");
      L_Step : constant String := Next_Label (Ctx.E, "cast");
      L_Done : constant String := Next_Label (Ctx.E, "cadn");
      Cur_I  : constant String := Next_Reg (Ctx.E, "cac");
      Off    : constant String := Next_Reg (Ctx.E, "cao");
      DP     : constant String := Next_Reg (Ctx.E, "cadp");
      SP     : constant String := Next_Reg (Ctx.E, "casp");
      Src_EV : Expr_Val;
   begin
      if Is_Assign then
         -- RM 5.2(14), 7.6.1(14), 9.8(11): Abort-defer overlapping slice/array assignment,
         -- iterate in reverse when Dst_Ptr > Src_Ptr to preserve unread source elements, and
         -- trap per-element exceptions into Fail_S so all remaining elements still finalize.
         declare
            Step_A : constant String := Next_Reg (Ctx.E, "cas");
            Fail_S : constant String := Next_Reg (Ctx.E, "caf");
            L_Dir  : constant String := Next_Label (Ctx.E, "cadr");
            L_Rev  : constant String := Next_Label (Ctx.E, "carv");
            L_Fwd  : constant String := Next_Label (Ctx.E, "cafw");
            L_Fail : constant String := Next_Label (Ctx.E, "cafl");
            Rev_C  : constant String := Next_Reg (Ctx.E, "car");
            Init_R : constant String := Next_Reg (Ctx.E, "car0");
            Ge0    : constant String := Next_Reg (Ctx.E, "cage");
            LtN    : constant String := Next_Reg (Ctx.E, "calt");
            Cont   : constant String := Next_Reg (Ctx.E, "cag");
            Exn_R  : constant String := Next_Reg (Ctx.E, "caex");
            Cur_I2 : constant String := Next_Reg (Ctx.E, "cac2");
            Stp_V  : constant String := Next_Reg (Ctx.E, "casv");
            Nxt_I  : constant String := Next_Reg (Ctx.E, "can");
            Fail_V : constant String := Next_Reg (Ctx.E, "cafv");
            Is_F   : constant String := Next_Reg (Ctx.E, "cafb");
         begin
            Emit_Entry_Alloca (Ctx.E, Idx_A & " = alloca i64, align 8");
            Emit_Entry_Alloca (Ctx.E, Step_A & " = alloca i64, align 8");
            Emit_Entry_Alloca (Ctx.E, Fail_S & " = alloca i8, align 1");
            Emit_Inst (Ctx.E, "store.i8 0, " & Fail_S & ", align 1");
            Emit_Call_Or_Invoke (Ctx, "@__ada_abort_defer", "", Nounwind => True);

            Emit_Inst (Ctx.E, Has_E & " = cmp_gt_s.i64 " & Tot_Elems & ", 0");
            Emit_Term (Ctx.E, "br " & Has_E & ", " & L_Dir & ", " & L_Done);

            Emit_Label (Ctx.E, L_Dir);
            Emit_Inst (Ctx.E, Rev_C & " = cmp_gt_u.ptr " & Dst_Ptr & ", " & Src_Ptr);
            Emit_Term (Ctx.E, "br " & Rev_C & ", " & L_Rev & ", " & L_Fwd);

            Emit_Label (Ctx.E, L_Rev);
            Emit_Inst (Ctx.E, Init_R & " = sub.i64 " & Tot_Elems & ", 1");
            Emit_Inst (Ctx.E, "store.i64 " & Init_R & ", " & Idx_A & ", align 8");
            Emit_Inst (Ctx.E, "store.i64 -1, " & Step_A & ", align 8");
            Emit_Term (Ctx.E, "jmp " & L_Hdr);

            Emit_Label (Ctx.E, L_Fwd);
            Emit_Inst (Ctx.E, "store.i64 0, " & Idx_A & ", align 8");
            Emit_Inst (Ctx.E, "store.i64 1, " & Step_A & ", align 8");
            Emit_Term (Ctx.E, "jmp " & L_Hdr);

            Emit_Label (Ctx.E, L_Hdr);
            Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & Idx_A & ", align 8");
            Emit_Inst (Ctx.E, Ge0 & " = cmp_ge_s.i64 " & Cur_I & ", 0");
            Emit_Inst (Ctx.E, LtN & " = cmp_lt_s.i64 " & Cur_I & ", " & Tot_Elems);
            Emit_Inst (Ctx.E, Cont & " = and.i8 " & Ge0 & ", " & LtN);
            Emit_Term (Ctx.E, "br " & Cont & ", " & L_Body & ", " & L_Done);

            Emit_Label (Ctx.E, L_Body);
            Emit_Inst (Ctx.E, Off & " = mul.i64 " & Cur_I & ", " & Img (Natural'Max (1, Elem_Sz)));
            Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & Dst_Ptr & ", " & Off);
            Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & Src_Ptr & ", " & Off);

            Src_EV.Kind     := EK_Addr;
            Src_EV.Reg      := To_Unbounded_String (SP);
            Src_EV.Pir_Type := To_Unbounded_String ("ptr");
            Src_EV.Ada_Type := Elem_Type;
            Src_EV.Align    := Elem_Aln;
            Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_Fail),
                Current_Exn   => Null_Unbounded_String,
                In_Handler    => False,
                Cleanup_Depth => Cleanup_Depth (Ctx)));
            A95_CG_Expr.Composite.Emit_Copy_Composite
              (Ctx, DP, Src_EV, Elem_Type, Is_Assign => True, Register_Fin => False);
            Handler_Vecs.Delete_Last (Ctx.Handlers);
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & L_Step);
            end if;

            Emit_Label (Ctx.E, L_Fail, Exn_R & ": ptr");
            Emit_Inst (Ctx.E, "store.i8 1, " & Fail_S & ", align 1");
            Emit_Term (Ctx.E, "jmp " & L_Step);

            Emit_Label (Ctx.E, L_Step);
            Emit_Inst (Ctx.E, Cur_I2 & " = load.i64 " & Idx_A & ", align 8");
            Emit_Inst (Ctx.E, Stp_V & " = load.i64 " & Step_A & ", align 8");
            Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I2 & ", " & Stp_V);
            Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & Idx_A & ", align 8");
            Emit_Term (Ctx.E, "jmp " & L_Hdr);

            Emit_Label (Ctx.E, L_Done);
            Emit_Call_Or_Invoke (Ctx, "@__ada_abort_undefer", "", Nounwind => False);
            Emit_Inst (Ctx.E, Fail_V & " = load.i8 " & Fail_S & ", align 1");
            Emit_Inst (Ctx.E, Is_F & " = cmp_ne.i8 " & Fail_V & ", 0");
            Emit_Check_Fail_If (Ctx, Is_F, Program_Error_Tag (Ctx));
         end;
      else
         declare
            Cont  : constant String := Next_Reg (Ctx.E, "cag");
            Nxt_I : constant String := Next_Reg (Ctx.E, "can");
         begin
            Emit_Entry_Alloca (Ctx.E, Idx_A & " = alloca i64, align 8");
            Emit_Inst (Ctx.E, Has_E & " = cmp_gt_s.i64 " & Tot_Elems & ", 0");
            Emit_Term (Ctx.E, "br " & Has_E & ", " & L_Hdr & ", " & L_Done);

            Emit_Label (Ctx.E, L_Hdr);
            Emit_Inst (Ctx.E, "store.i64 0, " & Idx_A & ", align 8");
            Emit_Term (Ctx.E, "jmp " & L_Body);

            Emit_Label (Ctx.E, L_Body);
            Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & Idx_A & ", align 8");
            Emit_Inst (Ctx.E, Off & " = mul.i64 " & Cur_I & ", " & Img (Natural'Max (1, Elem_Sz)));
            Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & Dst_Ptr & ", " & Off);
            Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & Src_Ptr & ", " & Off);

            Src_EV.Kind     := EK_Addr;
            Src_EV.Reg      := To_Unbounded_String (SP);
            Src_EV.Pir_Type := To_Unbounded_String ("ptr");
            Src_EV.Ada_Type := Elem_Type;
            Src_EV.Align    := Elem_Aln;
            A95_CG_Expr.Composite.Emit_Copy_Composite
              (Ctx, DP, Src_EV, Elem_Type, Is_Assign => False, Register_Fin => False);

            Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
            Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & Idx_A & ", align 8");
            Emit_Inst (Ctx.E, Cont & " = cmp_lt_s.i64 " & Nxt_I & ", " & Tot_Elems);
            Emit_Term (Ctx.E, "br " & Cont & ", " & L_Body & ", " & L_Done);

            Emit_Label (Ctx.E, L_Done);
         end;
      end if;
   end Emit_Controlled_Array_Copy;

   procedure Emit_Stmt_List (Ctx : A95_CG_State.Context; Stmts : List_Slice) is
      Cur_D : constant Integer := Integer (Cleanup_Depth (Ctx));
   begin
      -- Pre-record cleanup depth for labels at this level so forward goto from inner blocks unwinds properly
      for I in 1 .. List_Length (Stmts) loop
         declare
            SRec : constant Node_Rec := Get_Node (List_Item (Stmts, I));
         begin
            for K in 1 .. List_Length (SRec.Labels) loop
               Node_Int_Maps.Include (Ctx.Label_Cleanups, List_Item (SRec.Labels, K), Cur_D);
            end loop;
         end;
      end loop;

      for I in 1 .. List_Length (Stmts) loop
         Emit_Stmt (Ctx, List_Item (Stmts, I));
      end loop;
   end Emit_Stmt_List;

   function Emit_Bit_Load
     (Ctx      : A95_CG_State.Context;
      Base_Ptr : String;
      Bit_Idx  : String) return String
   is
      Byte_I : constant String := Next_Reg (Ctx.E, "pbi");
      Bit_O  : constant String := Next_Reg (Ctx.E, "pbo");
      Bit8   : constant String := Next_Reg (Ctx.E, "pbt");
      BPtr   : constant String := Next_Reg (Ctx.E, "pbp");
      Raw_B  : constant String := Next_Reg (Ctx.E, "pbr");
      Sh     : constant String := Next_Reg (Ctx.E, "pbs");
      Bit    : constant String := Next_Reg (Ctx.E, "pbv");
   begin
      Emit_Inst (Ctx.E, Byte_I & " = shr.i64 " & Bit_Idx & ", 3");
      Emit_Inst (Ctx.E, Bit_O & " = and.i64 " & Bit_Idx & ", 7");
      Emit_Inst (Ctx.E, Bit8 & " = trunc.i8 " & Bit_O);
      Emit_Inst (Ctx.E, BPtr & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_I);
      Emit_Inst (Ctx.E, Raw_B & " = load.i8 " & BPtr & ", align 1");
      Emit_Inst (Ctx.E, Sh & " = shr.i8 " & Raw_B & ", " & Bit8);
      Emit_Inst (Ctx.E, Bit & " = and.i8 " & Sh & ", 1");
      return Bit;
   end Emit_Bit_Load;

   procedure Emit_Bit_Store
     (Ctx      : A95_CG_State.Context;
      Base_Ptr : String;
      Bit_Idx  : String;
      Bit_I8   : String)
   is
      Byte_I : constant String := Next_Reg (Ctx.E, "pbi");
      Bit_O  : constant String := Next_Reg (Ctx.E, "pbo");
      Bit8   : constant String := Next_Reg (Ctx.E, "pbt");
      BPtr   : constant String := Next_Reg (Ctx.E, "pbp");
      Old_B  : constant String := Next_Reg (Ctx.E, "pob");
      Mask   : constant String := Next_Reg (Ctx.E, "pbm");
      InvM   : constant String := Next_Reg (Ctx.E, "pbi2");
      Clr    : constant String := Next_Reg (Ctx.E, "pbc");
      OneB   : constant String := Next_Reg (Ctx.E, "pb1");
      ShV    : constant String := Next_Reg (Ctx.E, "pbs");
      New_B  : constant String := Next_Reg (Ctx.E, "pbn");
   begin
      Emit_Inst (Ctx.E, Byte_I & " = shr.i64 " & Bit_Idx & ", 3");
      Emit_Inst (Ctx.E, Bit_O & " = and.i64 " & Bit_Idx & ", 7");
      Emit_Inst (Ctx.E, Bit8 & " = trunc.i8 " & Bit_O);
      Emit_Inst (Ctx.E, BPtr & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_I);
      Emit_Inst (Ctx.E, Old_B & " = load.i8 " & BPtr & ", align 1");
      Emit_Inst (Ctx.E, Mask & " = shl.i8 1, " & Bit8);
      Emit_Inst (Ctx.E, InvM & " = xor.i8 " & Mask & ", -1");
      Emit_Inst (Ctx.E, Clr & " = and.i8 " & Old_B & ", " & InvM);
      Emit_Inst (Ctx.E, OneB & " = and.i8 " & Bit_I8 & ", 1");
      Emit_Inst (Ctx.E, ShV & " = shl.i8 " & OneB & ", " & Bit8);
      Emit_Inst (Ctx.E, New_B & " = or.i8 " & Clr & ", " & ShV);
      Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & BPtr & ", align 1");
   end Emit_Bit_Store;

   procedure Emit_Assignment_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec : constant Node_Rec := Get_Node (Stmt);
      LHS  : constant Expr_Val := Emit_LValue (Ctx, SRec.C1);
      TI   : constant Type_Info := Get_Type_Info (Ctx, LHS.Ada_Type);
      Al   : constant Natural := Natural'Max (1, LHS.Align);

      -- RM 4.3.3(10, 21): Detect a pure `(others => Expr)` array aggregate so that when
      -- assigning to an unconstrained array formal, renaming, or slice, the aggregate takes
      -- the LHS's runtime bounds instead of the unconstrained index subtype's full range!
      function Pure_Others_Array_Elem (E : Node_Id) return Node_Id is
         Cur : Node_Id := E;
      begin
         while Node_Valid (Cur)
           and then Get_Node (Cur).Elem_Kind = An_Expression
           and then Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
         loop
            Cur := Get_Node (Cur).C1;
         end loop;
         if not Node_Valid (Cur)
           or else Get_Node (Cur).Elem_Kind /= An_Expression
           or else Get_Node (Cur).Expr_Kind /= A_Named_Array_Aggregate
         then
            return Nil_Node_Id;
         end if;
         declare
            Assocs : constant List_Slice := Get_Node (Cur).L1;
         begin
            if List_Length (Assocs) /= 1 then
               return Nil_Node_Id;
            end if;
            declare
               AR : constant Node_Rec := Get_Node (List_Item (Assocs, 1));
            begin
               if List_Length (AR.L1) = 1
                 and then Get_Node (List_Item (AR.L1, 1)).Def_Kind = An_Others_Choice
                 and then Node_Valid (AR.C2)
               then
                  return AR.C2;
               end if;
            end;
         end;
         return Nil_Node_Id;
      end Pure_Others_Array_Elem;

      Oth_Elem : Node_Id := Nil_Node_Id;
      Oth_ND   : Natural := TI.NDims;
   begin
      if LHS.NDims > 0 then
         Oth_ND := LHS.NDims;
      end if;
      if (LHS.Kind = EK_Slice or else TI.Kind = TK_Unconstrained_Array
          or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic))
        and then Natural'Max (1, Oth_ND) = 1
        and then not TI.Is_Bit_Packed and then not LHS.Is_Bit_Packed
      then
         Oth_Elem := Pure_Others_Array_Elem (SRec.C2);
      end if;
      if Is_Terminated (Ctx.E) then
         return;
      end if;

      if Node_Valid (Oth_Elem) then
         declare
            ETI      : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
            ESz      : Natural := Natural'Max (1, Elem_Storage_Size (ETI));
            EAl      : constant Natural := Natural'Max (1, Elem_Storage_Align (ETI));
            F64, L64 : Unbounded_String;
            Firsts   : Str_Array;
            Lasts    : Str_Array;
            Tot_El   : Unbounded_String;
            Tot_B    : Unbounded_String;
            ASz      : constant String := Next_Reg (Ctx.E, "oas");
            Tmp_Buf  : Unbounded_String;
            Idx_Slot : constant String := Next_Reg (Ctx.E, "oai");
            L_Hdr    : constant String := Next_Label (Ctx.E, "oa_h");
            L_Bdy    : constant String := Next_Label (Ctx.E, "oa_b");
            L_End    : constant String := Next_Label (Ctx.E, "oa_e");
            Cur_I    : constant String := Next_Reg (Ctx.E, "oac");
            Cond     : constant String := Next_Reg (Ctx.E, "oak");
            Off      : constant String := Next_Reg (Ctx.E, "oao");
            EP       : constant String := Next_Reg (Ctx.E, "oap");
            Nxt_I    : constant String := Next_Reg (Ctx.E, "oan");
         begin
            if TI.Comp_Stride > 0 then
               ESz := TI.Comp_Stride;
            end if;
            A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, LHS, 1, F64, L64);
            Firsts (1) := F64;
            Lasts (1)  := L64;
            A95_CG_Expr.Arrays.Emit_Array_Byte_Size
              (Ctx, Firsts, Lasts, 1, ESz, Tot_El, Tot_B,
               Is_Unsigned_64 => A95_CG_Expr.Arrays.Arr_Dim_Unsigned_Flags (Ctx, LHS.Ada_Type));
            Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & To_String (Tot_B) & ", " & Img (EAl));
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", ASz & ", " & Img (EAl), "ptr", Tmp_Buf, Nounwind => True);
            Emit_Entry_Alloca (Ctx.E, Idx_Slot & " = alloca i64, align 8");
            Emit_Inst (Ctx.E, "store.i64 0, " & Idx_Slot & ", align 8");
            Emit_Term (Ctx.E, "jmp " & L_Hdr);

            Emit_Label (Ctx.E, L_Hdr);
            Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & Idx_Slot & ", align 8");
            Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_El));
            Emit_Term (Ctx.E, "br " & Cond & ", " & L_Bdy & ", " & L_End);

            Emit_Label (Ctx.E, L_Bdy);
            Emit_Inst (Ctx.E, Off & " = mul.i64 " & Cur_I & ", " & Img (ESz));
            Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (Tmp_Buf) & ", " & Off);
            declare
               EV : constant Expr_Val := Emit_Expr (Ctx, Oth_Elem, TI.Elem_Type);
            begin
               if not Is_Terminated (Ctx.E) then
                  if ETI.Kind = TK_Scalar then
                     declare
                        SP : constant String := Elem_Storage_Pir_Type (Ctx, ETI);
                        CV : constant String := Emit_Typed_Scalar_Convert
                          (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                           TI.Elem_Type, SP, Check_Range => Ctx.Enable_Checks);
                     begin
                        Emit_Inst (Ctx.E, "store." & SP & " " & CV & ", " & EP & ", align " & Img (EAl));
                     end;
                  else
                     A95_CG_Expr.Composite.Emit_Copy_Composite
                       (Ctx, EP, EV, TI.Elem_Type, Is_Assign => False, Register_Fin => False);
                  end if;
               end if;
            end;
            if not Is_Terminated (Ctx.E) then
               Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
               Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & Idx_Slot & ", align 8");
               Emit_Term (Ctx.E, "jmp " & L_Hdr);
            end if;

            Emit_Label (Ctx.E, L_End);
            if Type_Needs_Deep_Copy (Ctx, TI.Elem_Type) then
               Emit_Controlled_Array_Copy
                 (Ctx, To_String (LHS.Reg), To_String (Tmp_Buf), To_String (Tot_El),
                  TI.Elem_Type, ESz, EAl, Is_Assign => True);
            else
               Emit_Inst (Ctx.E, "memcpy " & To_String (LHS.Reg) & ", " & To_String (Tmp_Buf)
                 & ", " & To_String (Tot_B) & ", align " & Img (EAl));
            end if;
            return;
         end;
      end if;

      declare
         Is_Fat_Deref : constant Boolean :=
           Node_Valid (SRec.C2)
           and then Get_Node (SRec.C2).Elem_Kind = An_Expression
           and then Get_Node (SRec.C2).Expr_Kind = An_Explicit_Dereference
           and then Node_Valid (Get_Node (SRec.C2).C1)
           and then Node_Valid (Get_Node (Get_Node (SRec.C2).C1).Sem_Type)
           and then Get_Type_Info (Ctx, Get_Node (Get_Node (SRec.C2).C1).Sem_Type).Kind = TK_Fat_Subp;
         RHS : Expr_Val;
      begin
      if Is_Fat_Deref then
         RHS := A95_CG_Expr.Call.Emit_Subp_Call (Ctx, SRec.C2, Is_Func => True);
      else
         RHS := Emit_Expr (Ctx, SRec.C2, LHS.Ada_Type);
      end if;
      if Is_Terminated (Ctx.E) then
         return;
      end if;

      if LHS.Kind = EK_Slice or else TI.Kind = TK_Unconstrained_Array
        or else (TI.Kind = TK_Constrained_Array
                 and then (TI.Is_Dynamic
                           or else ((LHS.Is_Bit_Packed or else RHS.Is_Bit_Packed)
                                    and then (Length (LHS.Bit_Idx_Reg) > 0
                                              or else Length (RHS.Bit_Idx_Reg) > 0))))
      then
         -- Array slice or unconstrained/dynamic array assignment: length check (allowing sliding) + copy
         declare
            ND     : Natural := Natural'Max (1, TI.NDims);
            ETI    : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
            ESz    : Natural := Natural'Max (1, Elem_Storage_Size (ETI));
            EAl    : constant Natural := Natural'Max (1, Elem_Storage_Align (ETI));
            Firsts : Str_Array;
            Lasts  : Str_Array;
            Tot_El : Unbounded_String;
            Tot_B  : Unbounded_String;
         begin
            if LHS.NDims > 0 then
               ND := LHS.NDims;
            end if;
            if TI.Comp_Stride > 0 then
               ESz := TI.Comp_Stride;
            end if;
            if Ctx.Enable_Checks then
               A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, LHS, RHS, ND);
            end if;
            for D in 1 .. ND loop
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, LHS, D, Firsts (D), Lasts (D));
            end loop;
            A95_CG_Expr.Arrays.Emit_Array_Byte_Size
              (Ctx, Firsts, Lasts, ND, ESz, Tot_El, Tot_B,
               Is_Unsigned_64 => A95_CG_Expr.Arrays.Arr_Dim_Unsigned_Flags (Ctx, LHS.Ada_Type));
            if Type_Needs_Deep_Copy (Ctx, TI.Elem_Type) then
               Emit_Controlled_Array_Copy
                 (Ctx, To_String (LHS.Reg), To_String (RHS.Reg), To_String (Tot_El),
                  TI.Elem_Type, ESz, EAl, Is_Assign => True);
            elsif TI.Is_Bit_Packed or else LHS.Is_Bit_Packed or else RHS.Is_Bit_Packed then
               -- Overlap-safe bit-packed slice / array copy via temp packed buffer (RM 5.2)
               declare
                  Has_El    : constant String := Next_Reg (Ctx.E, "pkhe");
                  L_Cp      : constant String := Next_Label (Ctx.E, "pkcp");
                  L_Rd_Hdr  : constant String := Next_Label (Ctx.E, "pkrdh");
                  L_Rd_Body : constant String := Next_Label (Ctx.E, "pkrdb");
                  L_Rd_Dn   : constant String := Next_Label (Ctx.E, "pkrdd");
                  L_Wr_Hdr  : constant String := Next_Label (Ctx.E, "pkwrh");
                  L_Wr_Body : constant String := Next_Label (Ctx.E, "pkwrb");
                  L_Wr_Dn   : constant String := Next_Label (Ctx.E, "pkwrd");
                  L_Dn      : constant String := Next_Label (Ctx.E, "pkdn");
                  P7        : constant String := Next_Reg (Ctx.E, "pkp7");
                  PB        : constant String := Next_Reg (Ctx.E, "pkb");
                  Idx_Loc   : constant String := Next_Reg (Ctx.E, "pki");
                  Tmp_Buf   : Unbounded_String;
               begin
                  Emit_Entry_Alloca (Ctx.E, Idx_Loc & " = alloca i64, align 8");
                  Emit_Inst (Ctx.E, Has_El & " = cmp_gt_s.i64 " & To_String (Tot_El) & ", 0");
                  Emit_Term (Ctx.E, "br " & Has_El & ", " & L_Cp & ", " & L_Dn);

                  Emit_Label (Ctx.E, L_Cp);
                  Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_El) & ", 7");
                  Emit_Inst (Ctx.E, PB & " = shr.i64 " & P7 & ", 3");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", PB, "ptr", Tmp_Buf, Nounwind => True);
                  Emit_Inst (Ctx.E, "memset " & To_String (Tmp_Buf) & ", 0, " & PB & ", align 1");
                  Emit_Inst (Ctx.E, "store.i64 0, " & Idx_Loc & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & L_Rd_Hdr);

                  -- Pass 1: copy RHS bits -> Tmp_Buf
                  Emit_Label (Ctx.E, L_Rd_Hdr);
                  declare
                     I_Reg  : constant String := Next_Reg (Ctx.E, "pkri");
                     Cond   : constant String := Next_Reg (Ctx.E, "pkrc");
                     Next_I : constant String := Next_Reg (Ctx.E, "pkrn");
                     S_Idx  : Unbounded_String;
                     Bit_V  : Unbounded_String;
                  begin
                     Emit_Inst (Ctx.E, I_Reg & " = load.i64 " & Idx_Loc & ", align 8");
                     Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & I_Reg & ", " & To_String (Tot_El));
                     Emit_Term (Ctx.E, "br " & Cond & ", " & L_Rd_Body & ", " & L_Rd_Dn);

                     Emit_Label (Ctx.E, L_Rd_Body);
                     if RHS.Is_Bit_Packed and then Length (RHS.Bit_Idx_Reg) > 0 then
                        declare
                           SI : constant String := Next_Reg (Ctx.E, "pksi");
                        begin
                           Emit_Inst (Ctx.E, SI & " = add.i64 " & To_String (RHS.Bit_Idx_Reg) & ", " & I_Reg);
                           S_Idx := To_Unbounded_String (SI);
                        end;
                     else
                        S_Idx := To_Unbounded_String (I_Reg);
                     end if;
                     Bit_V := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (RHS.Reg), To_String (S_Idx)));
                     Emit_Bit_Store (Ctx, To_String (Tmp_Buf), I_Reg, To_String (Bit_V));
                     Emit_Inst (Ctx.E, Next_I & " = add.i64 " & I_Reg & ", 1");
                     Emit_Inst (Ctx.E, "store.i64 " & Next_I & ", " & Idx_Loc & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & L_Rd_Hdr);
                  end;

                  -- Pass 2: copy Tmp_Buf bits -> LHS
                  Emit_Label (Ctx.E, L_Rd_Dn);
                  Emit_Inst (Ctx.E, "store.i64 0, " & Idx_Loc & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & L_Wr_Hdr);

                  Emit_Label (Ctx.E, L_Wr_Hdr);
                  declare
                     I_Reg  : constant String := Next_Reg (Ctx.E, "pkwi");
                     Cond   : constant String := Next_Reg (Ctx.E, "pkwc");
                     Next_I : constant String := Next_Reg (Ctx.E, "pkwn");
                     D_Idx  : Unbounded_String;
                     Bit_V  : Unbounded_String;
                  begin
                     Emit_Inst (Ctx.E, I_Reg & " = load.i64 " & Idx_Loc & ", align 8");
                     Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & I_Reg & ", " & To_String (Tot_El));
                     Emit_Term (Ctx.E, "br " & Cond & ", " & L_Wr_Body & ", " & L_Wr_Dn);

                     Emit_Label (Ctx.E, L_Wr_Body);
                     Bit_V := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (Tmp_Buf), I_Reg));
                     if LHS.Is_Bit_Packed and then Length (LHS.Bit_Idx_Reg) > 0 then
                        declare
                           DI : constant String := Next_Reg (Ctx.E, "pkdi");
                        begin
                           Emit_Inst (Ctx.E, DI & " = add.i64 " & To_String (LHS.Bit_Idx_Reg) & ", " & I_Reg);
                           D_Idx := To_Unbounded_String (DI);
                        end;
                     else
                        D_Idx := To_Unbounded_String (I_Reg);
                     end if;
                     Emit_Bit_Store (Ctx, To_String (LHS.Reg), To_String (D_Idx), To_String (Bit_V));
                     Emit_Inst (Ctx.E, Next_I & " = add.i64 " & I_Reg & ", 1");
                     Emit_Inst (Ctx.E, "store.i64 " & Next_I & ", " & Idx_Loc & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & L_Wr_Hdr);
                  end;

                  Emit_Label (Ctx.E, L_Wr_Dn);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_free", To_String (Tmp_Buf), Nounwind => True);
                  Emit_Term (Ctx.E, "jmp " & L_Dn);
                  Emit_Label (Ctx.E, L_Dn);
               end;
            else
               declare
                  Has_B : constant String := Next_Reg (Ctx.E, "shb");
                  L_Cp  : constant String := Next_Label (Ctx.E, "scp");
                  L_Dn  : constant String := Next_Label (Ctx.E, "sdn");
               begin
                  Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Tot_B) & ", 0");
                  Emit_Term (Ctx.E, "br " & Has_B & ", " & L_Cp & ", " & L_Dn);
                  Emit_Label (Ctx.E, L_Cp);
                  Emit_Inst (Ctx.E, "memmove " & To_String (LHS.Reg) & ", " & To_String (RHS.Reg) &
                    ", " & To_String (Tot_B) & ", align " & Img (EAl));
                  Emit_Term (Ctx.E, "jmp " & L_Dn);
                  Emit_Label (Ctx.E, L_Dn);
               end;
            end if;
         end;

      elsif TI.Kind = TK_Scalar or else (LHS.Kind = EK_Scalar and then TI.Kind = TK_Void) then
         declare
            Dst_Pir_U : Unbounded_String := To_Unbounded_String ("i32");
         begin
            if TI.Kind = TK_Scalar then
               Dst_Pir_U := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, TI));
            elsif LHS.Kind /= EK_Addr and then Length (LHS.Pir_Type) > 0 then
               Dst_Pir_U := LHS.Pir_Type;
            end if;
            declare
               Dst_Pir : constant String := To_String (Dst_Pir_U);
               Val     : constant String :=
                 Emit_Typed_Scalar_Convert
                   (Ctx, To_String (RHS.Reg), RHS.Ada_Type, To_String (RHS.Pir_Type),
                    LHS.Ada_Type, Dst_Pir, Check_Range => Ctx.Enable_Checks);
            begin
               -- Enforce inline scalar range constraint if attached to the LHS variable
               if Ctx.Enable_Checks and then Node_Valid (SRec.C1)
                 and then Get_Node (SRec.C1).Elem_Kind = An_Expression
                 and then Get_Node (SRec.C1).Expr_Kind = An_Identifier
                 and then Dst_Pir /= "ptr"
               then
                  declare
                     LDef : constant Node_Id := Get_Node (SRec.C1).Sem_Def;
                  begin
                     if Node_Valid (LDef)
                       and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, LDef)
                       and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Hi, LDef)
                     then
                        declare
                           Is_Uns : constant Boolean := TI.Is_Unsigned or else TI.Is_Modular;
                           Lo_R   : constant String := To_String (Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, LDef));
                           Hi_R   : constant String := To_String (Node_Str_Maps.Element (Ctx.Dyn_Sub_Hi, LDef));
                           Lt_Op  : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_lt_u.", "cmp_lt_s.");
                           Gt_Op  : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_gt_u.", "cmp_gt_s.");
                           BLo    : constant String := Next_Reg (Ctx.E, "rlo");
                           BHi    : constant String := Next_Reg (Ctx.E, "rhi");
                           Bad    : constant String := Next_Reg (Ctx.E, "rbad");
                        begin
                           if TI.Is_Float then
                              Emit_Inst (Ctx.E, BLo & " = fcmp_olt." & Dst_Pir & " " & Val & ", " & Lo_R);
                              Emit_Inst (Ctx.E, BHi & " = fcmp_ogt." & Dst_Pir & " " & Val & ", " & Hi_R);
                              Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                              Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                           else
                              Emit_Inst (Ctx.E, BLo & " = " & Lt_Op & Dst_Pir & " " & Val & ", " & Lo_R);
                              Emit_Inst (Ctx.E, BHi & " = " & Gt_Op & Dst_Pir & " " & Val & ", " & Hi_R);
                              Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                              Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                           end if;
                        end;
                     end if;
                  end;
               end if;

               if LHS.Is_Bitfield then
                  A95_CG_Expr.Composite.Emit_Store_Bitfield
                    (Ctx, To_String (LHS.Reg), Val, Dst_Pir,
                     LHS.Field_Span_Bytes, LHS.Bit_Off, LHS.Bit_Size);
               elsif LHS.Is_Bit_Packed and then Length (LHS.Bit_Idx_Reg) > 0 then
                  -- Packed bit store into byte array
                  declare
                     Byte_I : constant String := Next_Reg (Ctx.E, "pbi");
                     Bit_O  : constant String := Next_Reg (Ctx.E, "pbo");
                     BPtr   : constant String := Next_Reg (Ctx.E, "pbp");
                     Old_B  : constant String := Next_Reg (Ctx.E, "pob");
                     Bit8   : constant String := Next_Reg (Ctx.E, "pbt");
                     Mask   : constant String := Next_Reg (Ctx.E, "pbm");
                     InvM   : constant String := Next_Reg (Ctx.E, "pbi2");
                     Clr    : constant String := Next_Reg (Ctx.E, "pbc");
                     Val8   : constant String := Emit_Int_Convert (Ctx, Val, Dst_Pir, "i8", True);
                     OneB   : constant String := Next_Reg (Ctx.E, "pb1");
                     ShV    : constant String := Next_Reg (Ctx.E, "pbs");
                     New_B  : constant String := Next_Reg (Ctx.E, "pbn");
                  begin
                     Emit_Inst (Ctx.E, Byte_I & " = shr.i64 " & To_String (LHS.Bit_Idx_Reg) & ", 3");
                     Emit_Inst (Ctx.E, Bit_O & " = and.i64 " & To_String (LHS.Bit_Idx_Reg) & ", 7");
                     Emit_Inst (Ctx.E, Bit8 & " = trunc.i8 " & Bit_O);
                     Emit_Inst (Ctx.E, BPtr & " = ptr_add.i64 " & To_String (LHS.Reg) & ", " & Byte_I);
                     Emit_Inst (Ctx.E, Old_B & " = load.i8 " & BPtr & ", align 1");
                     Emit_Inst (Ctx.E, Mask & " = shl.i8 1, " & Bit8);
                     Emit_Inst (Ctx.E, InvM & " = xor.i8 " & Mask & ", -1");
                     Emit_Inst (Ctx.E, Clr & " = and.i8 " & Old_B & ", " & InvM);
                     Emit_Inst (Ctx.E, OneB & " = and.i8 " & Val8 & ", 1");
                     Emit_Inst (Ctx.E, ShV & " = shl.i8 " & OneB & ", " & Bit8);
                     Emit_Inst (Ctx.E, New_B & " = or.i8 " & Clr & ", " & ShV);
                     Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & BPtr & ", align 1");
                  end;
               else
                  Emit_Inst (Ctx.E, "store." & Dst_Pir & " " & Val & ", " & To_String (LHS.Reg) & ", align " & Img (Al));
               end if;
            end;
         end;

      elsif TI.Kind = TK_Constrained_Array then
         if Ctx.Enable_Checks then
            A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, LHS, RHS, TI.NDims);
         end if;
         if Type_Needs_Deep_Copy (Ctx, TI.Elem_Type) then
            A95_CG_Expr.Composite.Emit_Copy_Composite
              (Ctx, To_String (LHS.Reg), RHS, LHS.Ada_Type, Is_Assign => True);
         elsif TI.Byte_Size > 0 then
            Emit_Inst (Ctx.E,
              "memmove " & To_String (LHS.Reg) & ", " & To_String (RHS.Reg) &
              ", " & Img (TI.Byte_Size) & ", align " & Img (Al));
         end if;

      else
         -- Record / Tagged / Class-wide / Fat_Subp composite assignment
         -- (handles tag check, abort-deferral, controlled Finalize + Adjust + discriminant check!)
         declare
            Con_Reg     : Unbounded_String;
            Is_Con_Stat : Boolean := not Is_Unconstrained_With_Derived (LHS.Ada_Type);

            function Comp_Def_Is_Constrained (CDef : Node_Id) return Boolean is
               Sub : Node_Id := CDef;
            begin
               if not Node_Valid (Sub) then
                  return False;
               end if;
               if Get_Node (Sub).Elem_Kind = A_Definition
                 and then Get_Node (Sub).Def_Kind = A_Component_Definition
                 and then Node_Valid (Get_Node (Sub).C1)
               then
                  Sub := Get_Node (Sub).C1;
               end if;
               if Node_Valid (Sub) and then Get_Node (Sub).Elem_Kind = A_Definition
                 and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
               then
                  if Node_Valid (Get_Node (Sub).C2) then
                     return True;
                  end if;
                  if Node_Valid (Get_Node (Sub).Sem_Type) then
                     return not Is_Unconstrained_With_Derived (Get_Node (Sub).Sem_Type);
                  end if;
               end if;
               return False;
            end Comp_Def_Is_Constrained;
         begin
            if Node_Valid (SRec.C1) and then Get_Node (SRec.C1).Elem_Kind = An_Expression then
               declare
                  LR : constant Node_Rec := Get_Node (SRec.C1);
               begin
                  if LR.Expr_Kind = An_Identifier then
                     declare
                        Def : Node_Id := LR.Sem_Decl;
                     begin
                        if Node_Valid (LR.Sem_Def) then
                           Def := LR.Sem_Def;
                        end if;
                        if Node_Valid (Def) and then Var_Maps.Contains (Ctx.Vars, Def) then
                           declare
                              VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, Def);
                           begin
                              if Length (VI.Constrained_Reg) > 0 then
                                 Con_Reg := VI.Constrained_Reg;
                              elsif VI.Is_Constrained then
                                 Is_Con_Stat := True;
                              end if;
                           end;
                        end if;
                     end;
                  elsif LR.Expr_Kind = An_Explicit_Dereference then
                     -- RM 4.8(6) / 3.7.2(3): heap objects of a discriminated type are constrained
                     Is_Con_Stat := True;
                  elsif LR.Expr_Kind = A_Selected_Component and then Node_Valid (LR.C2) then
                     -- RM 3.7.2(3): expanded name of a constrained variable/renaming (e.g. Pkg.Ren_P)
                     -- or record subcomponent whose component subtype is constrained (e.g. Comp : Inner (N))
                     declare
                        Sel   : constant Node_Rec := Get_Node (LR.C2);
                        VDef  : Node_Id := Sel.Sem_Decl;
                        CDecl : Node_Id := Sel.Sem_Decl;
                     begin
                        if Node_Valid (Sel.Sem_Def) then
                           VDef := Sel.Sem_Def;
                        elsif Node_Valid (LR.Sem_Def) then
                           VDef := LR.Sem_Def;
                        end if;
                        if not Node_Valid (CDecl) and then Node_Valid (Sel.Sem_Def) then
                           CDecl := Decl_Of_Def_Name (Sel.Sem_Def);
                        end if;
                        if Node_Valid (VDef) and then Var_Maps.Contains (Ctx.Vars, VDef) then
                           declare
                              VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, VDef);
                           begin
                              if Length (VI.Constrained_Reg) > 0 then
                                 Con_Reg := VI.Constrained_Reg;
                              elsif VI.Is_Constrained then
                                 Is_Con_Stat := True;
                              end if;
                           end;
                        elsif Node_Valid (CDecl) and then Var_Maps.Contains (Ctx.Vars, CDecl) then
                           declare
                              VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, CDecl);
                           begin
                              if Length (VI.Constrained_Reg) > 0 then
                                 Con_Reg := VI.Constrained_Reg;
                              elsif VI.Is_Constrained then
                                 Is_Con_Stat := True;
                              end if;
                           end;
                        elsif Node_Valid (CDecl) and then Get_Node (CDecl).Elem_Kind = A_Declaration
                          and then Get_Node (CDecl).Decl_Kind = A_Component_Declaration
                          and then Comp_Def_Is_Constrained (Get_Node (CDecl).C1)
                        then
                           Is_Con_Stat := True;
                        end if;
                     end;
                  elsif LR.Expr_Kind = An_Indexed_Component and then Node_Valid (LR.C1) then
                     -- RM 3.7.2(3): array element whose component subtype is constrained
                     declare
                        AType : constant Node_Id :=
                          Full_Type_Decl (Base_Type_Decl (Get_Node (LR.C1).Sem_Type));
                     begin
                        if Node_Valid (AType) and then Node_Valid (Get_Node (AType).C2)
                          and then Get_Node (Get_Node (AType).C2).Elem_Kind = A_Definition
                          and then Get_Node (Get_Node (AType).C2).Def_Kind = A_Type_Definition
                          and then Comp_Def_Is_Constrained (Get_Node (Get_Node (AType).C2).C1)
                        then
                           Is_Con_Stat := True;
                        end if;
                     end;
                  end if;
               end;
            end if;

            if Length (Con_Reg) > 0 then
               declare
                  L_Con  : constant String := Next_Label (Ctx.E, "dcon");
                  L_Unc  : constant String := Next_Label (Ctx.E, "dunc");
                  L_Done : constant String := Next_Label (Ctx.E, "ddon");
               begin
                  Emit_Term (Ctx.E, "br " & To_String (Con_Reg) & ", " & L_Con & ", " & L_Unc);
                  Emit_Label (Ctx.E, L_Con);
                  A95_CG_Expr.Composite.Emit_Copy_Composite
                    (Ctx, To_String (LHS.Reg), RHS, LHS.Ada_Type,
                     Is_Assign => True, Dst_Constrained => True);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_Done);
                  end if;
                  Emit_Label (Ctx.E, L_Unc);
                  A95_CG_Expr.Composite.Emit_Copy_Composite
                    (Ctx, To_String (LHS.Reg), RHS, LHS.Ada_Type,
                     Is_Assign => True, Dst_Constrained => False);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_Done);
                  end if;
                  Emit_Label (Ctx.E, L_Done);
               end;
            else
               A95_CG_Expr.Composite.Emit_Copy_Composite
                 (Ctx, To_String (LHS.Reg), RHS, LHS.Ada_Type,
                  Is_Assign => True, Dst_Constrained => Is_Con_Stat);
            end if;
         end;
      end if;
      end;
   end Emit_Assignment_Stmt;

   procedure Emit_If_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec  : constant Node_Rec := Get_Node (Stmt);
      Paths : constant List_Slice := SRec.L1;
      L_End : constant String := Next_Label (Ctx.E, "endif");
   begin
      for I in 1 .. List_Length (Paths) loop
         declare
            P    : constant Node_Id := List_Item (Paths, I);
            PRec : constant Node_Rec := Get_Node (P);
         begin
            if PRec.Path_Kind = An_Else_Path then
               Emit_Stmt_List (Ctx, PRec.L1);
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & L_End);
               end if;
            else
               declare
                  CV    : constant Expr_Val := Emit_Expr (Ctx, PRec.C1);
                  Cond  : constant String := Emit_Int_Convert (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), "i8", True);
                  L_T   : constant String := Next_Label (Ctx.E, "then");
                  L_F_U : Unbounded_String;
               begin
                  if I < List_Length (Paths) then
                     L_F_U := To_Unbounded_String (Next_Label (Ctx.E, "else"));
                  else
                     L_F_U := To_Unbounded_String (L_End);
                  end if;
                  Emit_Term (Ctx.E, "br " & Cond & ", " & L_T & ", " & To_String (L_F_U));
                  Emit_Label (Ctx.E, L_T);
                  Emit_Stmt_List (Ctx, PRec.L1);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_End);
                  end if;
                  if I < List_Length (Paths) then
                     Emit_Label (Ctx.E, To_String (L_F_U));
                  end if;
               end;
            end if;
         end;
      end loop;
      Emit_Label (Ctx.E, L_End);
   end Emit_If_Stmt;

   procedure Emit_Case_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec      : constant Node_Rec := Get_Node (Stmt);
      Sel_Val   : constant Expr_Val := Emit_Expr (Ctx, SRec.C1);
      Sel_TI    : constant Type_Info := Get_Type_Info (Ctx, Sel_Val.Ada_Type);
      Is_Uns    : constant Boolean := Sel_TI.Is_Unsigned or else Sel_TI.Is_Modular;
      Sel_I64   : constant String :=
        Emit_Widen_To_I64 (Ctx, To_String (Sel_Val.Reg), To_String (Sel_Val.Pir_Type), Is_Uns);
      Paths     : constant List_Slice := SRec.L1;
      L_End     : constant String := Next_Label (Ctx.E, "endcase");
      Next_Test : Unbounded_String;
      Has_Oth   : Boolean := False;
      Cmp_Ge    : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_ge_u.i64", "cmp_ge_s.i64");
      Cmp_Le    : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_le_u.i64", "cmp_le_s.i64");
   begin
      for I in 1 .. List_Length (Paths) loop
         declare
            P    : constant Node_Id := List_Item (Paths, I);
            PRec : constant Node_Rec := Get_Node (P);
         begin
            if PRec.Elem_Kind = A_Path and then PRec.Path_Kind = A_Case_Path then
               declare
                  Choices  : constant List_Slice := PRec.L1;
                  Body_Lbl : constant String := Next_Label (Ctx.E, "cb");
                  Fail_Lbl : constant String := Next_Label (Ctx.E, "cn");
                  Is_Oth   : Boolean := False;
               begin
                  if Length (Next_Test) > 0 then
                     Emit_Label (Ctx.E, To_String (Next_Test));
                  end if;

                  for K in 1 .. List_Length (Choices) loop
                     declare
                        Ch : constant Node_Id := List_Item (Choices, K);
                     begin
                        if Node_Valid (Ch) and then Get_Node (Ch).Def_Kind = An_Others_Choice then
                           Is_Oth  := True;
                           Has_Oth := True;
                           exit;
                        end if;
                     end;
                  end loop;

                  if Is_Oth then
                     Emit_Term (Ctx.E, "jmp " & Body_Lbl);
                  else
                     for K in 1 .. List_Length (Choices) loop
                        declare
                           Ch      : constant Node_Id := List_Item (Choices, K);
                           CRec    : constant Node_Rec := Get_Node (Ch);
                           Nxt_C_U : Unbounded_String;
                           Match   : Unbounded_String;
                        begin
                           if K < List_Length (Choices) then
                              Nxt_C_U := To_Unbounded_String (Next_Label (Ctx.E, "cc"));
                           else
                              Nxt_C_U := To_Unbounded_String (Fail_Lbl);
                           end if;
                           if CRec.Elem_Kind = A_Definition
                             and then (CRec.Def_Kind = A_Discrete_Range
                                       or else CRec.Def_Kind = A_Discrete_Subtype_Definition
                                       or else CRec.Def_Kind = A_Constraint)
                           then
                              declare
                                 RTy   : Unbounded_String;
                                 Lo_R  : Unbounded_String;
                                 Hi_R  : Unbounded_String;
                                 Lo64  : Unbounded_String;
                                 Hi64  : Unbounded_String;
                                 C1    : constant String := Next_Reg (Ctx.E, "cge");
                                 C2    : constant String := Next_Reg (Ctx.E, "cle");
                                 Both  : constant String := Next_Reg (Ctx.E, "crg");
                              begin
                                 Emit_Discrete_Range (Ctx, Ch, RTy, Lo_R, Hi_R);
                                 Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (RTy), Is_Uns));
                                 Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (RTy), Is_Uns));
                                 Emit_Inst (Ctx.E, C1 & " = " & Cmp_Ge & " " & Sel_I64 & ", " & To_String (Lo64));
                                 Emit_Inst (Ctx.E, C2 & " = " & Cmp_Le & " " & Sel_I64 & ", " & To_String (Hi64));
                                 Emit_Inst (Ctx.E, Both & " = and.i8 " & C1 & ", " & C2);
                                 Match := To_Unbounded_String (Both);
                              end;
                           else
                              declare
                                 Ch_Type_Decl : Node_Id := Nil_Node_Id;
                              begin
                                 if CRec.Elem_Kind = An_Expression then
                                    declare
                                       SD : Node_Id := CRec.Sem_Decl;
                                    begin
                                       if not Node_Valid (SD) and then Node_Valid (CRec.Sem_Def) then
                                          SD := Decl_Of_Def_Name (CRec.Sem_Def);
                                       end if;
                                       if not Node_Valid (SD) and then CRec.Expr_Kind = A_Selected_Component
                                         and then Node_Valid (CRec.C2)
                                       then
                                          if Node_Valid (Get_Node (CRec.C2).Sem_Decl) then
                                             SD := Get_Node (CRec.C2).Sem_Decl;
                                          elsif Node_Valid (Get_Node (CRec.C2).Sem_Def) then
                                             SD := Decl_Of_Def_Name (Get_Node (CRec.C2).Sem_Def);
                                          end if;
                                       end if;
                                       if Node_Valid (SD)
                                         and then Get_Node (SD).Elem_Kind = A_Declaration
                                         and then (Get_Node (SD).Decl_Kind = An_Ordinary_Type_Declaration or else Get_Node (SD).Decl_Kind = A_Subtype_Declaration)
                                       then
                                          Ch_Type_Decl := SD;
                                       end if;
                                    end;
                                 end if;

                                 if Node_Valid (Ch_Type_Decl) then
                                    declare
                                       RTy  : Unbounded_String;
                                       Lo_R : Unbounded_String;
                                       Hi_R : Unbounded_String;
                                       Lo64 : Unbounded_String;
                                       Hi64 : Unbounded_String;
                                       C1   : constant String := Next_Reg (Ctx.E, "cge");
                                       C2   : constant String := Next_Reg (Ctx.E, "cle");
                                       Both : constant String := Next_Reg (Ctx.E, "crg");
                                    begin
                                       Emit_Type_Bounds (Ctx, Ch_Type_Decl, RTy, Lo_R, Hi_R);
                                       Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (RTy), Is_Uns));
                                       Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (RTy), Is_Uns));
                                       Emit_Inst (Ctx.E, C1 & " = " & Cmp_Ge & " " & Sel_I64 & ", " & To_String (Lo64));
                                       Emit_Inst (Ctx.E, C2 & " = " & Cmp_Le & " " & Sel_I64 & ", " & To_String (Hi64));
                                       Emit_Inst (Ctx.E, Both & " = and.i8 " & C1 & ", " & C2);
                                       Match := To_Unbounded_String (Both);
                                    end;
                                 else
                                    declare
                                       CV  : constant Expr_Val := Emit_Expr (Ctx, Ch, Sel_Val.Ada_Type);
                                       C64 : constant String :=
                                         Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), Is_Uns);
                                       Eq  : constant String := Next_Reg (Ctx.E, "ceq");
                                    begin
                                       Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & Sel_I64 & ", " & C64);
                                       Match := To_Unbounded_String (Eq);
                                    end;
                                 end if;
                              end;
                           end if;

                           Emit_Term (Ctx.E, "br " & To_String (Match) & ", " & Body_Lbl & ", " & To_String (Nxt_C_U));
                           if K < List_Length (Choices) then
                              Emit_Label (Ctx.E, To_String (Nxt_C_U));
                           end if;
                        end;
                     end loop;
                  end if;

                  Emit_Label (Ctx.E, Body_Lbl);
                  Emit_Stmt_List (Ctx, PRec.L2);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_End);
                  end if;

                  Next_Test := To_Unbounded_String (Fail_Lbl);
                  exit when Is_Oth;
               end;
            end if;
         end;
      end loop;

      if not Has_Oth and then Length (Next_Test) > 0 then
         Emit_Label (Ctx.E, To_String (Next_Test));
         Emit_Term (Ctx.E, "jmp " & L_End);
      end if;

      Emit_Label (Ctx.E, L_End);
   end Emit_Case_Stmt;

   procedure Emit_Loop_Atc_Check (Ctx : A95_CG_State.Context) is
      AP   : constant String := Next_Reg (Ctx.E, "atcp");
      AV   : constant String := Next_Reg (Ctx.E, "atcv");
      Act  : constant String := Next_Reg (Ctx.E, "atca");
      Slow : constant String := Next_Label (Ctx.E, "atc_s");
      Cont : constant String := Next_Label (Ctx.E, "atc_c");
   begin
      if Is_Runtime_Unit (Ctx) then
         return;
      end if;
      Emit_Inst (Ctx.E, AP & " = addr @__ada_atc_active");
      Emit_Inst (Ctx.E, AV & " = atomic_load.i32 " & AP & " [acquire]");
      Emit_Inst (Ctx.E, Act & " = cmp_ne.i32 " & AV & ", 0");
      Emit_Term (Ctx.E, "br " & Act & ", " & Slow & ", " & Cont);
      Emit_Label (Ctx.E, Slow);
      Emit_Call_Or_Invoke (Ctx, "@__ada_atc_check", "", Nounwind => False);
      if not Is_Terminated (Ctx.E) then
         Emit_Term (Ctx.E, "jmp " & Cont);
      end if;
      Emit_Label (Ctx.E, Cont);
   end Emit_Loop_Atc_Check;

   -- True iff a for-loop body contains only simple, straight-line scalar/array statements
   -- with no nested loops, subprogram calls, controlled assignments, blocks, or goto/tasking
   -- statements. Used to safely allow canonical 2-block loops without per-iteration ATC polling
   -- for small statically bounded for-loops.
   function Loop_Body_Is_Simple_Bounded
     (Ctx   : A95_CG_State.Context;
      Stmts : List_Slice) return Boolean
   is
      function Check_Node (N : Node_Id; Depth : Natural) return Boolean;

      function Check_List (L : List_Slice; Depth : Natural) return Boolean is
      begin
         for I in 1 .. List_Length (L) loop
            if not Check_Node (List_Item (L, I), Depth) then
               return False;
            end if;
         end loop;
         return True;
      end Check_List;

      function Is_Inline_Predefined_Op (Call_N : Node_Id) return Boolean is
         R   : constant Node_Rec := Get_Node (Call_N);
         C1  : constant Node_Id  := R.C1;
         Def : Node_Id := R.Sem_Def;
         Dec : Node_Id := Nil_Node_Id;
      begin
         if not Node_Valid (C1) or else Get_Node (C1).Elem_Kind /= An_Expression
           or else Get_Node (C1).Expr_Kind /= An_Operator_Symbol
           or else Get_Node (C1).Op_Kind = A_Concatenate_Operator
         then
            return False;
         end if;
         if not Node_Valid (Def) then
            Def := Get_Node (C1).Sem_Def;
         end if;
         if Node_Valid (Def) then
            Dec := Decl_Of_Def_Name (Def);
            if not Node_Valid (Dec) then
               Dec := Def;
            end if;
         elsif Node_Valid (Get_Node (C1).Sem_Decl) then
            Dec := Get_Node (C1).Sem_Decl;
         end if;
         if Node_Valid (Dec) then
            declare
               DR : constant Node_Rec := Get_Node (Dec);
            begin
               if DR.Is_Implicit_Neq then
                  return False;
               end if;
               return DR.Is_Predefined
                 or else DR.Decl_Origin = An_Implicit_Predefined_Declaration;
            end;
         end if;
         return True;
      end Is_Inline_Predefined_Op;

      function Check_Node (N : Node_Id; Depth : Natural) return Boolean is
         R : Node_Rec;
      begin
         if not Node_Valid (N) then
            return True;
         end if;
         if Depth > 32 then
            return False;
         end if;
         R := Get_Node (N);
         case R.Elem_Kind is
            when A_Statement =>
               case R.Stmt_Kind is
                  when A_Null_Statement | An_Exit_Statement | A_Return_Statement | A_Raise_Statement =>
                     return Check_Node (R.C1, Depth + 1)
                       and then Check_Node (R.C2, Depth + 1);
                  when An_Assignment_Statement =>
                     if Node_Valid (R.C1) and then Node_Valid (Get_Node (R.C1).Sem_Type)
                       and then Type_Has_Controlled_Parts (Ctx, Get_Node (R.C1).Sem_Type)
                     then
                        return False;
                     end if;
                     return Check_Node (R.C1, Depth + 1)
                       and then Check_Node (R.C2, Depth + 1);
                  when An_If_Statement | A_Case_Statement =>
                     return Check_Node (R.C1, Depth + 1)
                       and then Check_Node (R.C2, Depth + 1)
                       and then Check_List (R.L1, Depth + 1)
                       and then Check_List (R.L2, Depth + 1);
                  when others =>
                     -- Nested loops, calls, blocks, goto, delay, accept, select, abort, etc.
                     return False;
               end case;
            when An_Expression =>
               case R.Expr_Kind is
                  when A_Function_Call =>
                     if not Is_Inline_Predefined_Op (N) then
                        return False;
                     end if;
                     return Check_List (R.L1, Depth + 1)
                       and then Check_List (R.L2, Depth + 1);
                  when An_Allocation_From_Subtype | An_Allocation_From_Qualified_Expression =>
                     return False;
                  when others =>
                     return Check_Node (R.C1, Depth + 1)
                       and then Check_Node (R.C2, Depth + 1)
                       and then Check_Node (R.C3, Depth + 1)
                       and then Check_List (R.L1, Depth + 1)
                       and then Check_List (R.L2, Depth + 1);
               end case;
            when A_Path | An_Association =>
               return Check_Node (R.C1, Depth + 1)
                 and then Check_Node (R.C2, Depth + 1)
                 and then Check_List (R.L1, Depth + 1)
                 and then Check_List (R.L2, Depth + 1);
            when others =>
               return True;
         end case;
      end Check_Node;
   begin
      return Check_List (Stmts, 0);
   end Loop_Body_Is_Simple_Bounded;

   procedure Emit_Loop_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec    : constant Node_Rec := Get_Node (Stmt);
      L_Head  : constant String := Next_Label (Ctx.E, "lhead");
      L_Body  : constant String := Next_Label (Ctx.E, "lbody");
      L_End   : constant String := Next_Label (Ctx.E, "lend");
   begin
      Loop_Vecs.Append (Ctx.Loops, (Loop_Node     => Stmt,
          Exit_Label    => To_Unbounded_String (L_End),
          Cleanup_Depth => Cleanup_Depth (Ctx)));

      case SRec.Stmt_Kind is
         when A_Loop_Statement =>
            Emit_Term (Ctx.E, "jmp " & L_Head);
            Emit_Label (Ctx.E, L_Head);
            Emit_Loop_Atc_Check (Ctx);
            Emit_Stmt_List (Ctx, SRec.L1);
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & L_Head);
            end if;

         when A_While_Loop_Statement =>
            Emit_Term (Ctx.E, "jmp " & L_Head);
            Emit_Label (Ctx.E, L_Head);
            -- While loops are potentially unbounded even when nested inside an outer loop.
            Emit_Loop_Atc_Check (Ctx);
            declare
               CV   : constant Expr_Val := Emit_Expr (Ctx, SRec.C2);
               Cond : constant String := Emit_Int_Convert (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), "i8", True);
            begin
               Emit_Term (Ctx.E, "br " & Cond & ", " & L_Body & ", " & L_End);
            end;
            Emit_Label (Ctx.E, L_Body);
            Emit_Stmt_List (Ctx, SRec.L1);
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & L_Head);
            end if;

         when A_For_Loop_Statement =>
            declare
               Spec_N  : constant Node_Id := SRec.C2;
               Spec_R  : constant Node_Rec := Get_Node (Spec_N);
               DN      : constant Node_Id := First_Def_Name (Spec_N);
               Is_Rev  : constant Boolean := Spec_R.Is_Reverse or else Spec_R.Trait_Kind = A_Reverse_Trait;
               Rng_Ty  : Unbounded_String;
               Lo_R    : Unbounded_String;
               Hi_R    : Unbounded_String;
               LType   : Node_Id := Nil_Node_Id;
               LTI     : Type_Info;
               Is_Uns  : Boolean := False;
               Al      : Natural := 1;
               Loc     : constant String := Next_Reg (Ctx.E, "lvar");
               L_Step  : constant String := Next_Label (Ctx.E, "lstep");
               VI      : Var_Info;
               Handled_Acc_Range : Boolean := False;
            begin
               if Node_Valid (DN) and then Node_Valid (Get_Node (DN).Sem_Type) then
                  LType := Get_Node (DN).Sem_Type;
               elsif Node_Valid (Spec_R.Sem_Type) then
                  LType := Spec_R.Sem_Type;
               else
                  LType := Get_Node (Spec_R.C1).Sem_Type;
               end if;
               LTI    := Get_Type_Info (Ctx, LType);
               Is_Uns := LTI.Is_Unsigned or else LTI.Is_Modular;
               Al     := Natural'Max (1, LTI.Align);
               -- Handle `for I in Acc_Arr'Range loop` where prefix is an access-to-array object
               -- (RM 4.1.4(9) implicit dereference): derive bounds and index subtype from designated array.
               if Node_Valid (Spec_R.C1) then
                  declare
                     RN     : constant Node_Rec := Get_Node (Spec_R.C1);
                     Attr_N : Node_Id := Nil_Node_Id;
                  begin
                     if RN.Elem_Kind = An_Expression
                       and then RN.Expr_Kind = An_Attribute_Reference
                       and then RN.Attr_Kind = A_Range_Attribute
                     then
                        Attr_N := Spec_R.C1;
                     elsif RN.Elem_Kind = A_Definition
                       and then ((RN.Def_Kind = A_Constraint
                                  and then RN.Constraint_Kind = A_Range_Attribute_Reference)
                                 or else ((RN.Def_Kind = A_Discrete_Range or else RN.Def_Kind = A_Discrete_Subtype_Definition)
                                          and then RN.Disc_Range_Kind = A_Discrete_Range_Attribute_Reference))
                       and then Node_Valid (RN.C3)
                     then
                        Attr_N := RN.C3;
                     end if;

                     if Node_Valid (Attr_N) then
                        declare
                           AR    : constant Node_Rec := Get_Node (Attr_N);
                           Pfx   : constant Node_Id  := AR.C1;
                           Pfx_T : Node_Id := Nil_Node_Id;
                        begin
                           if Node_Valid (Pfx) and then Get_Node (Pfx).Elem_Kind = An_Expression then
                              Pfx_T := Get_Node (Pfx).Sem_Type;
                              if not Node_Valid (Pfx_T) and then Node_Valid (Get_Node (Pfx).Sem_Def) then
                                 Pfx_T := Get_Node (Get_Node (Pfx).Sem_Def).Sem_Type;
                              end if;
                           end if;
                           if Node_Valid (Pfx_T) and then Is_Access (Pfx_T) then
                              declare
                                 Des_T : constant Node_Id := Designated_Type (Pfx_T);
                              begin
                                 if Node_Valid (Des_T) and then Is_Array (Des_T) then
                                    declare
                                       Dim    : Positive := 1;
                                       Ptr_V  : constant Expr_Val := Emit_Expr (Ctx, Pfx);
                                       Des_TI : constant Type_Info := Get_Type_Info (Ctx, Des_T);
                                       Arr    : Expr_Val;
                                       F64    : Unbounded_String;
                                       L64    : Unbounded_String;
                                       Idx_T  : Node_Id;
                                    begin
                                       if List_Length (AR.L1) >= 1 then
                                          declare
                                             DNode : constant Node_Id := List_Item (AR.L1, 1);
                                          begin
                                             if Ctx.Sem /= null and then Has_Sem (DNode) then
                                                declare
                                                   SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, DNode);
                                                begin
                                                   if SI.Has_Static_Val
                                                     and then SI.Static_Val.Kind = A95_Univ.SV_Int
                                                     and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
                                                   then
                                                      Dim := Positive (Integer_64'Max (1, A95_Univ.To_I64 (SI.Static_Val.Int_Val)));
                                                   end if;
                                                end;
                                             else
                                                declare
                                                   BI : A95_Univ.Big_Int;
                                                   Ok : Boolean;
                                                begin
                                                   A95_Univ.Parse_Ada_Int (Name_Text (Get_Node (DNode).Name), BI, Ok);
                                                   if Ok and then A95_Univ.Fits_I64 (BI) then
                                                      Dim := Positive (Integer_64'Max (1, A95_Univ.To_I64 (BI)));
                                                   end if;
                                                end;
                                             end if;
                                          end;
                                       end if;

                                       Emit_Null_Check (Ctx, To_String (Ptr_V.Reg));
                                       if Des_TI.Kind = TK_Unconstrained_Array
                                         or else (Is_Unconstrained (Des_T) and then Is_Array (Des_T))
                                         or else (Des_TI.Kind = TK_Constrained_Array and then Des_TI.Is_Dynamic)
                                       then
                                          A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, To_String (Ptr_V.Reg), Des_T, Arr);
                                       else
                                          Arr.Kind     := EK_Addr;
                                          Arr.Reg      := Ptr_V.Reg;
                                          Arr.Pir_Type := To_Unbounded_String ("ptr");
                                          Arr.Ada_Type := Des_T;
                                          Arr.Align    := Natural'Max (1, Des_TI.Align);
                                          Arr.NDims    := Des_TI.NDims;
                                       end if;

                                       A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Arr, Dim, F64, L64);
                                       Idx_T := Array_Index_Type (Des_T, Dim);
                                       if Node_Valid (Idx_T)
                                         and then (not Node_Valid (LType)
                                                   or else Is_Access (LType)
                                                   or else To_String (LTI.Pir_Type) = "ptr")
                                       then
                                          LType  := Idx_T;
                                          LTI    := Get_Type_Info (Ctx, LType);
                                          Is_Uns := LTI.Is_Unsigned or else LTI.Is_Modular;
                                          Al     := Natural'Max (1, LTI.Align);
                                       end if;

                                       declare
                                          Loop_Pir : constant String :=
                                            A95_Containers.Sel_Str
                                              (LTI.Kind = TK_Scalar
                                               and then Length (LTI.Pir_Type) > 0
                                               and then To_String (LTI.Pir_Type) /= "ptr",
                                               To_String (LTI.Pir_Type),
                                               "i64");
                                       begin
                                          Rng_Ty := To_Unbounded_String (Loop_Pir);
                                          Lo_R   := To_Unbounded_String
                                            (Emit_Int_Convert (Ctx, To_String (F64), "i64", Loop_Pir, Is_Uns));
                                          Hi_R   := To_Unbounded_String
                                            (Emit_Int_Convert (Ctx, To_String (L64), "i64", Loop_Pir, Is_Uns));
                                          Handled_Acc_Range := True;
                                       end;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;

               if not Handled_Acc_Range then
                  Emit_Discrete_Range (Ctx, Spec_R.C1, Rng_Ty, Lo_R, Hi_R);
               end if;
               declare
                  PTy    : constant String := A95_Containers.Sel_Str (Length (Rng_Ty) > 0, To_String (Rng_Ty), "i32");
                  Cmp_Gt : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_gt_u." & PTy, "cmp_gt_s." & PTy);
                  Empty  : constant String := Next_Reg (Ctx.E, "lempty");
                  Init_V : constant String := A95_Containers.Sel_Str (Is_Rev, To_String (Hi_R), To_String (Lo_R));
                  Lim_V  : constant String := A95_Containers.Sel_Str (Is_Rev, To_String (Lo_R), To_String (Hi_R));
               begin
                  -- RM 3.5(4), 5.5(9): For `for I in ST range L .. R loop`, if the range is non-null
                  -- (L <= R), both L and R must lie within ST'First .. ST'Last before entering the loop.
                  if Ctx.Enable_Checks and then not Handled_Acc_Range and then Node_Valid (Spec_R.C1)
                    and then not Is_Terminated (Ctx.E)
                  then
                     declare
                        DR_R : constant Node_Rec := Get_Node (Spec_R.C1);
                     begin
                        if DR_R.Elem_Kind = A_Definition
                          and then (DR_R.Def_Kind = A_Subtype_Indication
                                    or else ((DR_R.Def_Kind = A_Discrete_Range or else DR_R.Def_Kind = A_Discrete_Subtype_Definition)
                                             and then DR_R.Disc_Range_Kind = A_Discrete_Subtype_Indication))
                          and then Node_Valid (DR_R.C1) and then Node_Valid (DR_R.C2)
                        then
                           declare
                              Sub_T : constant Node_Id := Resolve_Type_Mark (DR_R.C1);
                              ST_Ty, SLo_Raw, SHi_Raw : Unbounded_String;
                           begin
                              if Node_Valid (Sub_T) then
                                 Emit_Type_Bounds (Ctx, Sub_T, ST_Ty, SLo_Raw, SHi_Raw);
                                 if Length (SLo_Raw) > 0 and then Length (SHi_Raw) > 0 then
                                    declare
                                       ST_PT  : constant String := A95_Containers.Sel_Str (Length (ST_Ty) > 0, To_String (ST_Ty), PTy);
                                       SLo    : constant String :=
                                         Emit_Int_Convert (Ctx, To_String (SLo_Raw), ST_PT, PTy, Is_Uns);
                                       SHi    : constant String :=
                                         Emit_Int_Convert (Ctx, To_String (SHi_Raw), ST_PT, PTy, Is_Uns);
                                       Cmp_Le : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_le_u." & PTy, "cmp_le_s." & PTy);
                                       Cmp_Lt : constant String := A95_Containers.Sel_Str (Is_Uns, "cmp_lt_u." & PTy, "cmp_lt_s." & PTy);
                                       NonN   : constant String := Next_Reg (Ctx.E, "lrnn");
                                       BadL   : constant String := Next_Reg (Ctx.E, "lrbl");
                                       BadH   : constant String := Next_Reg (Ctx.E, "lrbh");
                                       BadA   : constant String := Next_Reg (Ctx.E, "lrba");
                                       Fail   : constant String := Next_Reg (Ctx.E, "lrfl");
                                    begin
                                       Emit_Inst (Ctx.E, NonN & " = " & Cmp_Le & " " & To_String (Lo_R) & ", " & To_String (Hi_R));
                                       Emit_Inst (Ctx.E, BadL & " = " & Cmp_Lt & " " & To_String (Lo_R) & ", " & SLo);
                                       Emit_Inst (Ctx.E, BadH & " = " & Cmp_Gt & " " & To_String (Hi_R) & ", " & SHi);
                                       Emit_Inst (Ctx.E, BadA & " = or.i8 " & BadL & ", " & BadH);
                                       Emit_Inst (Ctx.E, Fail & " = and.i8 " & NonN & ", " & BadA);
                                       Emit_Check_Fail_If (Ctx, Fail, "loop range check");
                                    end;
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
                  Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (Al));
                  VI.Kind       := VK_Local_Alloca;
                  VI.Pir_Name   := To_Unbounded_String (Loc);
                  VI.Pir_Type   := To_Unbounded_String (PTy);
                  VI.Ada_Type   := LType;
                  VI.Align      := Al;
                  VI.Owner_Subp := Ctx.Cur_Subp_Node;
                  Store_In_Capture_Frame (Ctx, DN, Spec_N, VI);
                  if Node_Valid (DN) then
                     Var_Maps.Include (Ctx.Vars, DN, VI);
                  end if;
                  Var_Maps.Include (Ctx.Vars, Spec_N, VI);

                  -- Skip loop completely if Low > High
                  Emit_Inst (Ctx.E, Empty & " = " & Cmp_Gt & " " & To_String (Lo_R) & ", " & To_String (Hi_R));
                  Emit_Term (Ctx.E, "br " & Empty & ", " & L_End & ", " & L_Head);

                  if LTI.Has_Enum_Rep then
                     -- Custom-rep enumeration: iterate ordinal position and map each step via Emit_Enum_Pos_To_Rep
                     declare
                        Pos_Loc : constant String := Next_Reg (Ctx.E, "lpos");
                        PLo     : Unbounded_String;
                        PHi     : Unbounded_String;
                        PLo64   : Unbounded_String;
                        PHi64   : Unbounded_String;
                        Init_P  : Unbounded_String;
                        Lim_P   : Unbounded_String;
                        Cur_P   : constant String := Next_Reg (Ctx.E, "lcp");
                        Rep_V   : Unbounded_String;
                        AtEnd   : constant String := Next_Reg (Ctx.E, "lae");
                        L_Inc   : constant String := Next_Label (Ctx.E, "linc");
                        Nxt_P   : constant String := Next_Reg (Ctx.E, "lnp");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Pos_Loc & " = alloca i64, align 8");

                        Emit_Label (Ctx.E, L_Head);
                        PLo    := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), PTy, LType));
                        PHi    := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), PTy, LType));
                        PLo64  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (PLo), PTy, Is_Uns));
                        PHi64  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (PHi), PTy, Is_Uns));
                        if Is_Rev then
                           Init_P := PHi64;
                        else
                           Init_P := PLo64;
                        end if;
                        if Is_Rev then
                           Lim_P := PLo64;
                        else
                           Lim_P := PHi64;
                        end if;
                        Emit_Inst (Ctx.E, "store.i64 " & To_String (Init_P) & ", " & Pos_Loc & ", align 8");
                        Emit_Term (Ctx.E, "jmp " & L_Body);

                        Emit_Label (Ctx.E, L_Body);
                        Emit_Loop_Atc_Check (Ctx);
                        Emit_Inst (Ctx.E, Cur_P & " = load.i64 " & Pos_Loc & ", align 8");
                        Rep_V := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, Cur_P, "i64", LType));
                        if Length (LTI.Pir_Type) > 0 and then To_String (LTI.Pir_Type) /= PTy then
                           Rep_V := To_Unbounded_String
                             (Emit_Int_Convert (Ctx, To_String (Rep_V), To_String (LTI.Pir_Type), PTy, Is_Uns));
                        end if;
                        Emit_Inst (Ctx.E, "store." & PTy & " " & To_String (Rep_V) & ", " & Loc & ", align " & Img (Al));
                        Emit_Stmt_List (Ctx, SRec.L1);
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & L_Step);
                        end if;

                        Emit_Label (Ctx.E, L_Step);
                        declare
                           Step_P : constant String := Next_Reg (Ctx.E, "lsp");
                        begin
                           Emit_Inst (Ctx.E, Step_P & " = load.i64 " & Pos_Loc & ", align 8");
                           Emit_Inst (Ctx.E, AtEnd & " = cmp_eq.i64 " & Step_P & ", " & To_String (Lim_P));
                           Emit_Term (Ctx.E, "br " & AtEnd & ", " & L_End & ", " & L_Inc);
                           Emit_Label (Ctx.E, L_Inc);
                           if Is_Rev then
                              Emit_Inst (Ctx.E, Nxt_P & " = sub.i64 " & Step_P & ", 1");
                           else
                              Emit_Inst (Ctx.E, Nxt_P & " = add.i64 " & Step_P & ", 1");
                           end if;
                           Emit_Inst (Ctx.E, "store.i64 " & Nxt_P & ", " & Pos_Loc & ", align 8");
                           Emit_Term (Ctx.E, "jmp " & L_Body);
                        end;
                     end;
                  else
                     declare
                        Hi_Safe_Lt : Boolean := False;
                        Need_Atc   : Boolean := True;
                     begin
                        -- Canonical 2-block cmp_lt_s loop for vectorization when Hi is statically < i32'Last
                        if not Is_Rev and then not Is_Uns and then PTy = "i32"
                          and then Ctx.Sem /= null and then Node_Valid (Spec_R.C1)
                        then
                           declare
                              DR_N : constant Node_Id := Spec_R.C1;
                              DR_R : constant Node_Rec := Get_Node (DR_N);
                              Hi_E : Node_Id := Nil_Node_Id;
                              Lo_E : Node_Id := Nil_Node_Id;
                           begin
                              if DR_R.Elem_Kind = A_Definition
                                and then (DR_R.Def_Kind = A_Discrete_Range or else DR_R.Def_Kind = A_Discrete_Subtype_Definition)
                                and then DR_R.Disc_Range_Kind = A_Discrete_Simple_Expression_Range
                              then
                                 Lo_E := DR_R.C1;
                                 Hi_E := DR_R.C2;
                              elsif DR_R.Elem_Kind = A_Definition
                                and then DR_R.Def_Kind = A_Constraint
                                and then DR_R.Constraint_Kind = A_Simple_Expression_Range
                              then
                                 Lo_E := DR_R.C1;
                                 Hi_E := DR_R.C2;
                              end if;
                              if Node_Valid (Hi_E) then
                                 declare
                                    SV_Hi : constant A95_Univ.Static_Val :=
                                      A95_Sem.Exprs.Eval_Static (Ctx.Sem, Hi_E);
                                    SV_Lo : A95_Univ.Static_Val;
                                 begin
                                    if Node_Valid (Lo_E) then
                                       SV_Lo := A95_Sem.Exprs.Eval_Static (Ctx.Sem, Lo_E);
                                    end if;
                                    if SV_Hi.Kind = A95_Univ.SV_Int
                                      and then A95_Univ.Fits_I64 (SV_Hi.Int_Val)
                                      and then A95_Univ.To_I64 (SV_Hi.Int_Val) < 2_147_483_647
                                    then
                                       Hi_Safe_Lt := True;
                                       if SV_Lo.Kind = A95_Univ.SV_Int
                                         and then A95_Univ.Fits_I64 (SV_Lo.Int_Val)
                                         and then A95_Univ.To_I64 (SV_Lo.Int_Val) >= -2_147_483_648
                                         and then A95_Univ.To_I64 (SV_Hi.Int_Val) - A95_Univ.To_I64 (SV_Lo.Int_Val) <= 262_144
                                         and then Loop_Body_Is_Simple_Bounded (Ctx, SRec.L1)
                                       then
                                          Need_Atc := False;
                                       end if;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;

                        if Hi_Safe_Lt and then not Need_Atc then
                           declare
                              L_Hdr : constant String := Next_Label (Ctx.E, "lhdr");
                              Lim1  : constant String := Next_Reg (Ctx.E, "llim1");
                              Cur_V : constant String := Next_Reg (Ctx.E, "lcv");
                              Cmp_C : constant String := Next_Reg (Ctx.E, "lcmp");
                              Nxt_V : constant String := Next_Reg (Ctx.E, "lnv");
                           begin
                              Emit_Label (Ctx.E, L_Head);
                              Emit_Inst (Ctx.E, "store." & PTy & " " & Init_V & ", " & Loc & ", align " & Img (Al));
                              Emit_Inst (Ctx.E, Lim1 & " = add." & PTy & " " & Lim_V & ", 1");
                              Emit_Term (Ctx.E, "jmp " & L_Hdr);

                              Emit_Label (Ctx.E, L_Hdr);
                              Emit_Inst (Ctx.E, Cur_V & " = load." & PTy & " " & Loc & ", align " & Img (Al));
                              Emit_Inst (Ctx.E, Cmp_C & " = cmp_lt_s." & PTy & " " & Cur_V & ", " & Lim1);
                              Emit_Term (Ctx.E, "br " & Cmp_C & ", " & L_Body & ", " & L_End);

                              Emit_Label (Ctx.E, L_Body);
                              Emit_Stmt_List (Ctx, SRec.L1);
                              if not Is_Terminated (Ctx.E) then
                                 Emit_Inst (Ctx.E, Nxt_V & " = add." & PTy & " " & Cur_V & ", 1");
                                 Emit_Inst (Ctx.E, "store." & PTy & " " & Nxt_V & ", " & Loc & ", align " & Img (Al));
                                 Emit_Term (Ctx.E, "jmp " & L_Hdr);
                              end if;
                           end;
                        else
                           Emit_Label (Ctx.E, L_Head);
                           Emit_Inst (Ctx.E, "store." & PTy & " " & Init_V & ", " & Loc & ", align " & Img (Al));
                           Emit_Term (Ctx.E, "jmp " & L_Body);

                           Emit_Label (Ctx.E, L_Body);
                           if Need_Atc then
                              Emit_Loop_Atc_Check (Ctx);
                           end if;
                           Emit_Stmt_List (Ctx, SRec.L1);
                           if not Is_Terminated (Ctx.E) then
                              Emit_Term (Ctx.E, "jmp " & L_Step);
                           end if;

                           -- Check limit BEFORE stepping so type'First / type'Last never overflows!
                           Emit_Label (Ctx.E, L_Step);
                           declare
                              Cur_V : constant String := Next_Reg (Ctx.E, "lcv");
                              AtEnd : constant String := Next_Reg (Ctx.E, "lae");
                              L_Inc : constant String := Next_Label (Ctx.E, "linc");
                              Nxt_V : constant String := Next_Reg (Ctx.E, "lnv");
                           begin
                              Emit_Inst (Ctx.E, Cur_V & " = load." & PTy & " " & Loc & ", align " & Img (Al));
                              Emit_Inst (Ctx.E, AtEnd & " = cmp_eq." & PTy & " " & Cur_V & ", " & Lim_V);
                              Emit_Term (Ctx.E, "br " & AtEnd & ", " & L_End & ", " & L_Inc);
                              Emit_Label (Ctx.E, L_Inc);
                              if Is_Rev then
                                 Emit_Inst (Ctx.E, Nxt_V & " = sub." & PTy & " " & Cur_V & ", 1");
                              else
                                 Emit_Inst (Ctx.E, Nxt_V & " = add." & PTy & " " & Cur_V & ", 1");
                              end if;
                              Emit_Inst (Ctx.E, "store." & PTy & " " & Nxt_V & ", " & Loc & ", align " & Img (Al));
                              Emit_Term (Ctx.E, "jmp " & L_Body);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end;

         when others =>
            null;
      end case;

      Emit_Label (Ctx.E, L_End);
      Loop_Vecs.Delete_Last (Ctx.Loops);
   end Emit_Loop_Stmt;

   procedure Emit_Exit_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec    : constant Node_Rec := Get_Node (Stmt);
      Target  : Loop_Entry;
      Found   : Boolean := False;
   begin
      if Loop_Vecs.Is_Empty (Ctx.Loops) then
         return;
      end if;

      if Node_Valid (SRec.C1) then
         declare
            TName : constant String := To_Lower (Name_Text (Get_Node (SRec.C1).Name));
            TDef  : constant Node_Id := Get_Node (SRec.C1).Sem_Def;
         begin
            for I in reverse 0 .. Natural (Loop_Vecs.Length (Ctx.Loops)) - 1 loop
               declare
                  LE   : constant Loop_Entry := Loop_Vecs.Element (Ctx.Loops, I);
                  LR   : constant Node_Rec := Get_Node (LE.Loop_Node);
               begin
                  if not (LR.Elem_Kind = A_Statement and then LR.Stmt_Kind = An_Accept_Statement) then
                     declare
                        LId : constant Node_Id := LR.C1;
                     begin
                        if (Node_Valid (TDef) and then (LId = TDef or else LE.Loop_Node = TDef))
                          or else (Node_Valid (LId) and then To_Lower (Name_Text (Get_Node (LId).Name)) = TName)
                        then
                           Target := LE;
                           Found  := True;
                           exit;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;

      if not Found then
         for I in reverse 0 .. Natural (Loop_Vecs.Length (Ctx.Loops)) - 1 loop
            declare
               LE : constant Loop_Entry := Loop_Vecs.Element (Ctx.Loops, I);
               LR : constant Node_Rec := Get_Node (LE.Loop_Node);
            begin
               if not (LR.Elem_Kind = A_Statement and then LR.Stmt_Kind = An_Accept_Statement) then
                  Target := LE;
                  Found  := True;
                  exit;
               end if;
            end;
         end loop;
      end if;

      if not Found then
         return;
      end if;

      if Node_Valid (SRec.C2) then
         declare
            CV    : constant Expr_Val := Emit_Expr (Ctx, SRec.C2);
            Cond  : constant String := Emit_Int_Convert (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), "i8", True);
            L_Do  : constant String := Next_Label (Ctx.E, "ex_do");
            L_Cnt : constant String := Next_Label (Ctx.E, "ex_no");
         begin
            Emit_Term (Ctx.E, "br " & Cond & ", " & L_Do & ", " & L_Cnt);
            Emit_Label (Ctx.E, L_Do);
            Emit_Unwind_To (Ctx, Target.Cleanup_Depth);
            Emit_Term (Ctx.E, "jmp " & To_String (Target.Exit_Label));
            Emit_Label (Ctx.E, L_Cnt);
         end;
      else
         Emit_Unwind_To (Ctx, Target.Cleanup_Depth);
         Emit_Term (Ctx.E, "jmp " & To_String (Target.Exit_Label));
      end if;
   end Emit_Exit_Stmt;

   -- RM 6.5(21): Check if a return-by-reference expression denotes an object view
   -- whose accessibility level is deeper than the master that elaborated Ctx.Cur_Subp_Node.
   function Return_Expr_Deeper_Than_Master
     (Ctx  : A95_CG_State.Context;
      Expr : Node_Id) return Boolean
   is
      Cur : Node_Id := Expr;
   begin
      if not Node_Valid (Ctx.Cur_Subp_Node) then
         return False;
      end if;
      for Step in 1 .. 24 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = An_Expression then
               case R.Expr_Kind is
                  when A_Parenthesized_Expression =>
                     Cur := R.C1;
                  when A_Type_Conversion | A_Qualified_Expression =>
                     Cur := R.C2;
                  when An_Indexed_Component | A_Slice =>
                     Cur := R.C1;
                  when A_Selected_Component =>
                     -- If this is a component of an object (not a package-qualified entity), peel prefix
                     if Node_Valid (R.C1) and then Node_Valid (Get_Node (R.C1).Sem_Type) then
                        Cur := R.C1;
                     else
                        -- Qualified name (Pkg.Obj or Pkg.Func)
                        Cur := R.C2;
                     end if;
                  when A_Function_Call =>
                     declare
                        Cal : Node_Id := R.Sem_Decl;
                     begin
                        if not Node_Valid (Cal) and then Node_Valid (R.C1) then
                           Cal := Get_Node (R.C1).Sem_Decl;
                        end if;
                        if Node_Valid (Cal) and then Subp_Maps.Contains (Ctx.Subps, Cal) then
                           return Subp_Maps.Element (Ctx.Subps, Cal).Parent_Subp = Ctx.Cur_Subp_Node;
                        end if;
                     end;
                     return False;
                  when An_Identifier =>
                     declare
                        DN : Node_Id := R.Sem_Def;
                        DL : constant Node_Id := R.Sem_Decl;
                     begin
                        if not Node_Valid (DN) and then Node_Valid (DL) then
                           DN := First_Def_Name (DL);
                        end if;
                        if Node_Valid (DL)
                          and then Get_Node (DL).Elem_Kind = A_Declaration
                          and then Get_Node (DL).Decl_Kind = An_Object_Renaming_Declaration
                          and then Node_Valid (Get_Node (DL).C2)
                        then
                           Cur := Get_Node (DL).C2;
                        elsif Node_Valid (DL) and then Subp_Maps.Contains (Ctx.Subps, DL) then
                           return Subp_Maps.Element (Ctx.Subps, DL).Parent_Subp = Ctx.Cur_Subp_Node;
                        elsif Node_Valid (DN) and then Var_Maps.Contains (Ctx.Vars, DN) then
                           return Var_Maps.Element (Ctx.Vars, DN).Owner_Subp = Ctx.Cur_Subp_Node;
                        elsif Node_Valid (DL) and then Var_Maps.Contains (Ctx.Vars, DL) then
                           return Var_Maps.Element (Ctx.Vars, DL).Owner_Subp = Ctx.Cur_Subp_Node;
                        else
                           return False;
                        end if;
                     end;
                  when others =>
                     return False;
               end case;
            else
               return False;
            end if;
         end;
      end loop;
      return False;
   end Return_Expr_Deeper_Than_Master;

   -- RM 6.5(21): If a return-by-reference expression dereferences an access parameter P.all
   -- (or subcomponent/renaming thereof) whose Var_Info carries a dynamic Acc_Level_Reg in
   -- the current function, return that i32 register for a runtime accessibility check.
   function Find_Return_Deref_Acc_Level
     (Ctx  : A95_CG_State.Context;
      Expr : Node_Id) return Unbounded_String
   is
      Cur : Node_Id := Expr;

      function Lookup_Acc_Param_Level (P_Expr : Node_Id) return Unbounded_String is
         PCur : Node_Id := P_Expr;
      begin
         for PStep in 1 .. 16 loop
            exit when not Node_Valid (PCur);
            declare
               PR : constant Node_Rec := Get_Node (PCur);
            begin
               if PR.Elem_Kind = An_Expression then
                  case PR.Expr_Kind is
                     when A_Parenthesized_Expression =>
                        PCur := PR.C1;
                     when A_Type_Conversion | A_Qualified_Expression =>
                        PCur := PR.C2;
                     when A_Selected_Component =>
                        if Node_Valid (PR.C1) and then Node_Valid (Get_Node (PR.C1).Sem_Type) then
                           return Null_Unbounded_String;
                        else
                           PCur := PR.C2;
                        end if;
                     when An_Identifier =>
                        declare
                           DN : Node_Id := PR.Sem_Def;
                           DL : constant Node_Id := PR.Sem_Decl;
                        begin
                           if not Node_Valid (DN) and then Node_Valid (DL) then
                              DN := First_Def_Name (DL);
                           end if;
                           if Node_Valid (DL)
                             and then Get_Node (DL).Elem_Kind = A_Declaration
                             and then Get_Node (DL).Decl_Kind = An_Object_Renaming_Declaration
                             and then Node_Valid (Get_Node (DL).C2)
                           then
                              PCur := Get_Node (DL).C2;
                           elsif Node_Valid (DN) and then Var_Maps.Contains (Ctx.Vars, DN) then
                              declare
                                 VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, DN);
                              begin
                                 if VI.Owner_Subp = Ctx.Cur_Subp_Node and then Length (VI.Acc_Level_Reg) > 0 then
                                    return VI.Acc_Level_Reg;
                                 end if;
                              end;
                              return Null_Unbounded_String;
                           elsif Node_Valid (DL) and then Var_Maps.Contains (Ctx.Vars, DL) then
                              declare
                                 VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, DL);
                              begin
                                 if VI.Owner_Subp = Ctx.Cur_Subp_Node and then Length (VI.Acc_Level_Reg) > 0 then
                                    return VI.Acc_Level_Reg;
                                 end if;
                              end;
                              return Null_Unbounded_String;
                           else
                              return Null_Unbounded_String;
                           end if;
                        end;
                     when others =>
                        return Null_Unbounded_String;
                  end case;
               else
                  return Null_Unbounded_String;
               end if;
            end;
         end loop;
         return Null_Unbounded_String;
      end Lookup_Acc_Param_Level;
   begin
      if not Node_Valid (Ctx.Cur_Subp_Node) then
         return Null_Unbounded_String;
      end if;
      for Step in 1 .. 24 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = An_Expression then
               case R.Expr_Kind is
                  when A_Parenthesized_Expression =>
                     Cur := R.C1;
                  when A_Type_Conversion | A_Qualified_Expression =>
                     Cur := R.C2;
                  when An_Indexed_Component | A_Slice =>
                     Cur := R.C1;
                  when A_Selected_Component =>
                     if Node_Valid (R.C1) and then Node_Valid (Get_Node (R.C1).Sem_Type) then
                        Cur := R.C1;
                     else
                        Cur := R.C2;
                     end if;
                  when An_Explicit_Dereference =>
                     return Lookup_Acc_Param_Level (R.C1);
                  when An_Identifier =>
                     declare
                        DL : constant Node_Id := R.Sem_Decl;
                     begin
                        if Node_Valid (DL)
                          and then Get_Node (DL).Elem_Kind = A_Declaration
                          and then Get_Node (DL).Decl_Kind = An_Object_Renaming_Declaration
                          and then Node_Valid (Get_Node (DL).C2)
                        then
                           Cur := Get_Node (DL).C2;
                        else
                           return Null_Unbounded_String;
                        end if;
                     end;
                  when others =>
                     return Null_Unbounded_String;
               end case;
            else
               return Null_Unbounded_String;
            end if;
         end;
      end loop;
      return Null_Unbounded_String;
   end Find_Return_Deref_Acc_Level;

   procedure Emit_Return_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec : constant Node_Rec := Get_Node (Stmt);
   begin
      if Ctx.Cur_Is_Func and then Node_Valid (SRec.C1) then
         declare
            Is_Fat_Deref : constant Boolean :=
              Get_Node (SRec.C1).Elem_Kind = An_Expression
              and then Get_Node (SRec.C1).Expr_Kind = An_Explicit_Dereference
              and then Node_Valid (Get_Node (SRec.C1).C1)
              and then Node_Valid (Get_Node (Get_Node (SRec.C1).C1).Sem_Type)
              and then Get_Type_Info (Ctx, Get_Node (Get_Node (SRec.C1).C1).Sem_Type).Kind = TK_Fat_Subp;
            RTI : constant Type_Info := Get_Type_Info (Ctx, Ctx.Cur_Ret_Type);
            RV  : Expr_Val;
         begin
            if Is_Fat_Deref then
               RV := A95_CG_Expr.Call.Emit_Subp_Call (Ctx, SRec.C1, Is_Func => True);
            elsif Ctx.Cur_Ret_By_Ref and then RTI.Kind /= TK_Task then
               RV := Emit_LValue (Ctx, SRec.C1);
            else
               RV := Emit_Expr (Ctx, SRec.C1, Ctx.Cur_Ret_Type);
            end if;
            -- RM 6.5(21): Return-by-reference accessibility check (raises Program_Error)
            if Ctx.Enable_Checks
              and then not Is_Terminated (Ctx.E)
              and then (Ctx.Cur_Ret_By_Ref or else Is_Return_By_Ref_Type (Ctx, Ctx.Cur_Ret_Type))
            then
               if Return_Expr_Deeper_Than_Master (Ctx, SRec.C1) then
                  Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
                  return;
               else
                  declare
                     Dyn_Lvl : constant Unbounded_String := Find_Return_Deref_Acc_Level (Ctx, SRec.C1);
                  begin
                     if Length (Dyn_Lvl) > 0 then
                        declare
                           Master_Lvl : constant Natural := Accessibility_Level (Ctx.Cur_Subp_Node);
                           Master_C   : constant String :=
                             Emit_Int_Const (Ctx, Integer_64 (Master_Lvl), "i32", "rmlvl");
                           Too_Deep   : constant String := Next_Reg (Ctx.E, "rdep");
                        begin
                           Emit_Inst (Ctx.E, Too_Deep & " = cmp_gt_s.i32 " & To_String (Dyn_Lvl) & ", " & Master_C);
                           Emit_Check_Fail_If (Ctx, Too_Deep, Program_Error_Tag (Ctx));
                        end;
                     end if;
                  end;
               end if;
            end if;

            -- RM 6.5(11-20): Return-by-reference ABI — zero-copy return of live object ptr
            -- (or live data ptr + bounds in caller descriptor for unconstrained/dynamic RBR arrays).
            if Ctx.Cur_Ret_By_Ref then
               if not Ctx.Cur_Ret_Comp then
                  if RTI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                     declare
                        Target_EV : Expr_Val;
                     begin
                        Target_EV.Kind     := EK_Addr;
                        Target_EV.Ada_Type := Ctx.Cur_Ret_Type;
                        Target_EV.NDims    := RTI.NDims;
                        A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Target_EV, RV, RTI.NDims);
                     end;
                  end if;
                  Emit_Copy_Outs (Ctx);
                  Emit_Unwind_To (Ctx, 0);
                  Emit_Term (Ctx.E, "ret " & To_String (RV.Reg));
                  return;
               else
                  declare
                     ND     : Natural := Natural'Max (1, RTI.NDims);
                     Firsts : Str_Array;
                     Lasts  : Str_Array;
                  begin
                     if RV.NDims > 0 then
                        ND := RV.NDims;
                     end if;
                     if RTI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                        declare
                           Target_EV : Expr_Val;
                        begin
                           Target_EV.Kind     := EK_Addr;
                           Target_EV.Reg      := Ctx.Cur_Ret_Ptr;
                           Target_EV.Ada_Type := Ctx.Cur_Ret_Type;
                           Target_EV.NDims    := ND;
                           A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Target_EV, RV, ND);
                        end;
                     end if;
                     for D in 1 .. ND loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, RV, D, Firsts (D), Lasts (D));
                     end loop;
                     A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                       (Ctx, To_String (Ctx.Cur_Ret_Ptr), To_String (RV.Reg), Firsts, Lasts, ND);
                     Emit_Copy_Outs (Ctx);
                     Emit_Unwind_To (Ctx, 0);
                     Emit_Term (Ctx.E, "ret");
                     return;
                  end;
               end if;
            end if;

            if Ctx.Cur_Ret_Uncon or else RTI.Kind = TK_Unconstrained_Array
              or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic)
            then
               -- Unconstrained / dynamic array return: allocate element data on caller's secondary stack,
               -- store descriptor into caller-provided %__ret (Cur_Ret_Ptr), and return void.
               declare
                  ND     : Natural := Natural'Max (1, RTI.NDims);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, RTI.Elem_Type);
                  ESz    : Natural := Natural'Max (1, Elem_Storage_Size (ETI));
                  EAl    : constant Natural := Natural'Max (1, Elem_Storage_Align (ETI));
                  Firsts : Str_Array;
                  Lasts  : Str_Array;
                  Tot_El : Unbounded_String;
                  Tot_B  : Unbounded_String;
                  Data_P : Unbounded_String;
                  Bytes_R : Unbounded_String;
               begin
                  if RV.NDims > 0 then
                     ND := RV.NDims;
                  end if;
                  if RTI.Comp_Stride > 0 then
                     ESz := RTI.Comp_Stride;
                  end if;
                  if RTI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                     declare
                        Target_EV : Expr_Val;
                     begin
                        Target_EV.Kind     := EK_Addr;
                        Target_EV.Reg      := Ctx.Cur_Ret_Ptr;
                        Target_EV.Ada_Type := Ctx.Cur_Ret_Type;
                        Target_EV.NDims    := ND;
                        A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Target_EV, RV, ND);
                     end;
                  end if;
                  for D in 1 .. ND loop
                     A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, RV, D, Firsts (D), Lasts (D));
                  end loop;
                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size
                    (Ctx, Firsts, Lasts, ND, ESz, Tot_El, Tot_B,
                     Is_Unsigned_64 => A95_CG_Expr.Arrays.Arr_Dim_Unsigned_Flags (Ctx, Ctx.Cur_Ret_Type),
                     Is_Bit_Packed  => RTI.Is_Bit_Packed);
                  Bytes_R := Tot_B;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc",
                    To_String (Bytes_R) & ", " & Img (EAl), "ptr", Data_P);
                  if Type_Needs_Deep_Copy (Ctx, RTI.Elem_Type) then
                     Emit_Controlled_Array_Copy
                       (Ctx, To_String (Data_P), To_String (RV.Reg), To_String (Tot_El),
                        RTI.Elem_Type, ESz, EAl, Is_Assign => False);
                  else
                     Emit_Guarded_Memcpy (Ctx, To_String (Data_P), To_String (RV.Reg), To_String (Bytes_R), EAl);
                  end if;
                  if Ctx.Cur_Ret_Comp and then Length (Ctx.Cur_Ret_Ptr) > 0 then
                     A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                       (Ctx, To_String (Ctx.Cur_Ret_Ptr), To_String (Data_P), Firsts, Lasts, ND);
                     Emit_Copy_Outs (Ctx);
                     Emit_Unwind_To (Ctx, 0, Skip_SS => True);
                     Emit_Term (Ctx.E, "ret");
                  else
                     declare
                        Desc_P : Unbounded_String;
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc",
                          Img (Arr_Desc_Size) & ", 8", "ptr", Desc_P);
                        A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                          (Ctx, To_String (Desc_P), To_String (Data_P), Firsts, Lasts, ND);
                        Emit_Copy_Outs (Ctx);
                        Emit_Unwind_To (Ctx, 0, Skip_SS => True);
                        Emit_Term (Ctx.E, "ret " & To_String (Desc_P));
                     end;
                  end if;
               end;

            elsif RTI.Kind = TK_Class_Wide or else Is_Class_Wide (Ctx.Cur_Ret_Type) then
               -- Class-wide return: allocate dynamic tag size on caller's secondary stack,
               -- store ptr into caller-provided %__ret (Cur_Ret_Ptr), and return void.
               declare
                  Tag_R : constant String := Next_Reg (Ctx.E, "rtag");
                  Sz_R  : Unbounded_String;
                  Buf_R : Unbounded_String;
               begin
                  Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & To_String (RV.Reg) & ", align 8");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", Tag_R, "i64", Sz_R, Nounwind => True);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Sz_R) & ", 8", "ptr", Buf_R);
                  Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_R) & ", " & To_String (RV.Reg) &
                    ", " & To_String (Sz_R) & ", align 8");
                  -- RM 7.6(9.1), 7.6.1(16): Deep-adjust class-wide return (handles controlled
                  -- extensions of non-controlled roots and converts Adjust exceptions to Program_Error).
                  A95_CG_Expr.Composite.Emit_Deep_Adjust
                    (Ctx, To_String (Buf_R), Ctx.Cur_Ret_Type, Register_Fin => False);
                  if Ctx.Cur_Ret_Comp and then Length (Ctx.Cur_Ret_Ptr) > 0 then
                     Emit_Inst (Ctx.E, "store.ptr " & To_String (Buf_R) & ", " & To_String (Ctx.Cur_Ret_Ptr) & ", align 8");
                     Emit_Copy_Outs (Ctx);
                     Emit_Unwind_To (Ctx, 0, Skip_SS => True);
                     Emit_Term (Ctx.E, "ret");
                  else
                     Emit_Copy_Outs (Ctx);
                     Emit_Unwind_To (Ctx, 0, Skip_SS => True);
                     Emit_Term (Ctx.E, "ret " & To_String (Buf_R));
                  end if;
               end;

            elsif Ctx.Cur_Ret_Comp then
               -- Fixed-size composite return via caller-provided %__ret (Register_Fin => False: caller owns finalization!)
               if RTI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                  -- RM 6.5(8) / 4.6(51): check returned array length matches constrained result subtype
                  declare
                     Target_EV : Expr_Val;
                  begin
                     Target_EV.Kind     := EK_Addr;
                     Target_EV.Reg      := Ctx.Cur_Ret_Ptr;
                     Target_EV.Ada_Type := Ctx.Cur_Ret_Type;
                     Target_EV.NDims    := RTI.NDims;
                     A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Target_EV, RV, RTI.NDims);
                  end;
               end if;
               if RTI.Kind = TK_Constrained_Array and then not Type_Needs_Deep_Copy (Ctx, RTI.Elem_Type) then
                  if RTI.Byte_Size > 0 then
                     declare
                        Al : constant Natural := Natural'Max (1, RTI.Align);
                     begin
                        Emit_Inst (Ctx.E,
                          "memcpy " & To_String (Ctx.Cur_Ret_Ptr) & ", " & To_String (RV.Reg) &
                          ", " & Img (RTI.Byte_Size) & ", align " & Img (Al));
                     end;
                  end if;
               else
                  A95_CG_Expr.Composite.Emit_Copy_Composite
                    (Ctx, To_String (Ctx.Cur_Ret_Ptr), RV, Ctx.Cur_Ret_Type,
                     Is_Assign => False, Register_Fin => False);
               end if;
               Emit_Copy_Outs (Ctx);
               Emit_Unwind_To (Ctx, 0);
               Emit_Term (Ctx.E, "ret");

            else
               -- Scalar return
               declare
                  Ret_Pir_U : Unbounded_String := To_Unbounded_String ("i32");
               begin
                  if Length (RTI.Pir_Type) > 0 then
                     Ret_Pir_U := RTI.Pir_Type;
                  elsif Length (RV.Pir_Type) > 0 then
                     Ret_Pir_U := RV.Pir_Type;
                  end if;
                  declare
                     Ret_Pir : constant String := To_String (Ret_Pir_U);
                     Val     : constant String :=
                       Emit_Typed_Scalar_Convert
                         (Ctx, To_String (RV.Reg), RV.Ada_Type, To_String (RV.Pir_Type),
                          Ctx.Cur_Ret_Type, Ret_Pir, Check_Range => Ctx.Enable_Checks);
                  begin
                     Emit_Copy_Outs (Ctx);
                     Emit_Unwind_To (Ctx, 0);
                     Emit_Term (Ctx.E, "ret " & Val);
                  end;
               end;
            end if;
         end;
      else
         -- RM 6.5(2): `return;` inside an `accept` statement completes the innermost
         -- enclosing accept statement cleanly (unwinding inner blocks/SS/Fin and ending rendezvous).
         for I in reverse 0 .. Natural (Loop_Vecs.Length (Ctx.Loops)) - 1 loop
            declare
               LE : constant Loop_Entry := Loop_Vecs.Element (Ctx.Loops, I);
               LR : constant Node_Rec := Get_Node (LE.Loop_Node);
            begin
               if LR.Elem_Kind = A_Statement and then LR.Stmt_Kind = An_Accept_Statement then
                  Emit_Unwind_To (Ctx, LE.Cleanup_Depth);
                  Emit_Term (Ctx.E, "jmp " & To_String (LE.Exit_Label));
                  return;
               end if;
            end;
         end loop;

         Emit_Copy_Outs (Ctx);
         Emit_Unwind_To (Ctx, 0);
         if Node_Valid (Ctx.Cur_Subp_Node)
           and then Get_Node (Ctx.Cur_Subp_Node).Elem_Kind = A_Declaration
           and then Get_Node (Ctx.Cur_Subp_Node).Decl_Kind = An_Entry_Body_Declaration
         then
            Emit_Term (Ctx.E, "ret 0");
         else
            Emit_Term (Ctx.E, "ret");
         end if;
      end if;
   end Emit_Return_Stmt;

   procedure Emit_Raise_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec : constant Node_Rec := Get_Node (Stmt);
   begin
      if Node_Valid (SRec.C1) then
         declare
            Target : Node_Id := SRec.C1;
         begin
            if Node_Valid (Get_Node (Target).Sem_Def) then
               Target := Get_Node (Target).Sem_Def;
            elsif Node_Valid (Get_Node (Target).Sem_Decl) then
               Target := Get_Node (Target).Sem_Decl;
            end if;
            Emit_Raise_Tag (Ctx, Get_Exc_Tag (Ctx, Target));
         end;
      else
         -- Bare `raise;`: re-raise active exception occurrence in innermost active handler
         for I in reverse 0 .. Natural (Handler_Vecs.Length (Ctx.Handlers)) - 1 loop
            declare
               H : constant Handler_Entry := Handler_Vecs.Element (Ctx.Handlers, I);
            begin
               if H.In_Handler and then Length (H.Current_Exn) > 0 then
                  Emit_Raise_Occurrence (Ctx, To_String (H.Current_Exn));
                  return;
               end if;
            end;
         end loop;
         Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
      end if;
   end Emit_Raise_Stmt;

   procedure Emit_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec : Node_Rec;
   begin
      if not Node_Valid (Stmt) then
         return;
      end if;
      SRec := Get_Node (Stmt);

      -- Emit any statement labels <<L>> even if previous block was terminated!
      if List_Length (SRec.Labels) > 0 then
         for I in 1 .. List_Length (SRec.Labels) loop
            declare
               LNode : constant Node_Id := List_Item (SRec.Labels, I);
               LName : constant String :=
                 ".lbl_" & Sanitize_Ident (Name_Text (Get_Node (LNode).Name))
                 & "_" & Img (Integer (LNode));
            begin
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & LName);
               end if;
               Emit_Label (Ctx.E, LName);
            end;
         end loop;
      end if;

      if Is_Terminated (Ctx.E) then
         return;
      end if;

      if SRec.Elem_Kind /= A_Statement then
         return;
      end if;

      case SRec.Stmt_Kind is
         when A_Null_Statement | A_Code_Statement | A_Terminate_Alternative_Statement =>
            null;

         when An_Assignment_Statement =>
            Emit_Assignment_Stmt (Ctx, Stmt);

         when An_If_Statement =>
            Emit_If_Stmt (Ctx, Stmt);

         when A_Case_Statement =>
            Emit_Case_Stmt (Ctx, Stmt);

         when A_Loop_Statement | A_While_Loop_Statement | A_For_Loop_Statement =>
            Emit_Loop_Stmt (Ctx, Stmt);

         when A_Block_Statement =>
            Emit_Block_Body (Ctx, SRec.L1, SRec.L2, SRec.L3, Is_Subp => False);

         when An_Exit_Statement =>
            Emit_Exit_Stmt (Ctx, Stmt);

         when A_Goto_Statement =>
            if Node_Valid (SRec.C1) then
               declare
                  C1R        : constant Node_Rec := Get_Node (SRec.C1);
                  Target_Def : Node_Id := C1R.Sem_Def;
                  Raw_Name   : Name_Id := C1R.Name;
                  Tgt_Depth  : Natural := Cleanup_Depth (Ctx);
               begin
                  if not Node_Valid (Target_Def)
                    and then C1R.Elem_Kind = An_Expression
                    and then C1R.Expr_Kind = A_Selected_Component
                    and then Node_Valid (C1R.C2)
                  then
                     Target_Def := Get_Node (C1R.C2).Sem_Def;
                     if Raw_Name = Nil_Name_Id then
                        Raw_Name := Get_Node (C1R.C2).Name;
                     end if;
                  end if;
                  if not Node_Valid (Target_Def) and then Node_Valid (C1R.Sem_Decl) then
                     if Get_Node (C1R.Sem_Decl).Elem_Kind = A_Defining_Name then
                        Target_Def := C1R.Sem_Decl;
                     else
                        Target_Def := First_Def_Name (C1R.Sem_Decl);
                     end if;
                  end if;
                  if Node_Valid (Target_Def) and then Get_Node (Target_Def).Name /= Nil_Name_Id then
                     Raw_Name := Get_Node (Target_Def).Name;
                  end if;
                  if Node_Valid (Target_Def) and then Node_Int_Maps.Contains (Ctx.Label_Cleanups, Target_Def) then
                     Tgt_Depth := Natural (Integer'Max (0, Node_Int_Maps.Element (Ctx.Label_Cleanups, Target_Def)));
                  else
                     declare
                        TName : constant String := To_Lower (Name_Text (Raw_Name));
                     begin
                        declare
                           C : Node_Int_Maps.Cursor := Node_Int_Maps.First (Ctx.Label_Cleanups);
                        begin
                           while Node_Int_Maps.Has_Element (C) loop
                           declare
                              LN : constant Node_Id := Node_Int_Maps.Key (C);
                           begin
                              if Node_Valid (LN) and then To_Lower (Name_Text (Get_Node (LN).Name)) = TName then
                                 Tgt_Depth := Natural (Integer'Max (0, Node_Int_Maps.Element (C)));
                                 if not Node_Valid (Target_Def) then
                                    Target_Def := LN;
                                 end if;
                                 exit;
                              end if;
                           end;
                                                      Node_Int_Maps.Next (C);
                           end loop;
                        end;
                     end;
                  end if;
                  if Tgt_Depth < Cleanup_Depth (Ctx) then
                     Emit_Unwind_To (Ctx, Tgt_Depth);
                  end if;
                  declare
                     LName_U : Unbounded_String :=
                       To_Unbounded_String (".lbl_" & Sanitize_Ident (Name_Text (Raw_Name)));
                  begin
                     if Node_Valid (Target_Def) then
                        Append (LName_U, "_" & Img (Integer (Target_Def)));
                     end if;
                     Emit_Term (Ctx.E, "jmp " & To_String (LName_U));
                  end;
               end;
            end if;

         when A_Return_Statement =>
            Emit_Return_Stmt (Ctx, Stmt);

         when A_Procedure_Call_Statement =>
            if Node_Valid (SRec.C1)
              and then Get_Node (SRec.C1).Elem_Kind = An_Expression
              and then Get_Node (SRec.C1).Expr_Kind = An_Attribute_Reference
            then
               A95_CG_Expr.Attrs.Emit_Attribute_Call_Stmt (Ctx, SRec.C1, SRec.L1);
            elsif Is_Entry_Target (Ctx, SRec.C1) then
               A95_CG_Stmt.Conc.Emit_Entry_Call_Stmt (Ctx, Stmt);
            else
               declare
                  Unused : Expr_Val;
                  pragma Warnings (Off, Unused);
               begin
                  Unused := A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Stmt, Is_Func => False);
               end;
            end if;

         when An_Entry_Call_Statement =>
            A95_CG_Stmt.Conc.Emit_Entry_Call_Stmt (Ctx, Stmt);

         when A_Raise_Statement =>
            Emit_Raise_Stmt (Ctx, Stmt);

         when An_Accept_Statement =>
            A95_CG_Stmt.Conc.Emit_Accept_Stmt (Ctx, Stmt);

         when A_Selective_Accept_Statement
            | A_Timed_Entry_Call_Statement
            | A_Conditional_Entry_Call_Statement
            | An_Asynchronous_Select_Statement
         =>
            A95_CG_Stmt.Conc.Emit_Select_Stmt (Ctx, Stmt);

         when A_Requeue_Statement | A_Requeue_Statement_With_Abort =>
            A95_CG_Stmt.Conc.Emit_Requeue_Stmt (Ctx, Stmt);

         when A_Delay_Until_Statement | A_Delay_Relative_Statement =>
            A95_CG_Stmt.Conc.Emit_Delay_Stmt (Ctx, Stmt);

         when An_Abort_Statement =>
            A95_CG_Stmt.Conc.Emit_Abort_Stmt (Ctx, Stmt);

         when Not_A_Statement =>
            null;
      end case;
   end Emit_Stmt;

   -- =========================================================================
   -- Top-Level Compilation Unit Emission Helpers (ABE & Separate Subunits)
   -- =========================================================================

   -- Check if a package spec instantiates any generic whose body is declared in the package body (RM 3.11(14))
   function Spec_Instantiates_Body_Generic (Spec_Decl : Node_Id; Body_Decl : Node_Id) return Boolean is
      Body_Gens : A95_CG_State.Node_Sets.Set;

      procedure Collect_Body_Generics (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               D  : constant Node_Id := List_Item (Items, I);
               DR : constant Node_Rec := Get_Node (D);
            begin
               if DR.Elem_Kind = A_Declaration
                 and then (DR.Decl_Kind = A_Package_Body_Declaration or else DR.Decl_Kind = A_Procedure_Body_Declaration or else DR.Decl_Kind = A_Function_Body_Declaration or else DR.Decl_Kind = A_Package_Body_Stub or else DR.Decl_Kind = A_Procedure_Body_Stub or else DR.Decl_Kind = A_Function_Body_Stub)
                 and then Node_Valid (DR.Sem_Decl)
                 and then (Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration or else Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Function_Declaration)
               then
                  A95_CG_State.Node_Sets.Include (Body_Gens, DR.Sem_Decl);
               end if;
            end;
         end loop;
      end Collect_Body_Generics;

      function Scan_Spec_Insts (Items : List_Slice) return Boolean is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               D  : constant Node_Id := List_Item (Items, I);
               DR : constant Node_Rec := Get_Node (D);
            begin
               if DR.Elem_Kind = A_Declaration then
                  if (DR.Decl_Kind = A_Package_Instantiation or else DR.Decl_Kind = A_Procedure_Instantiation or else DR.Decl_Kind = A_Function_Instantiation)
                    and then Node_Valid (DR.C1)
                  then
                     declare
                        GN : constant Node_Id := DR.C1;
                        GS : Node_Id := Get_Node (GN).Sem_Decl;
                     begin
                        if not Node_Valid (GS) and then Node_Valid (Get_Node (GN).Sem_Def) then
                           GS := Decl_Of_Def_Name (Get_Node (GN).Sem_Def);
                        elsif not Node_Valid (GS)
                          and then Get_Node (GN).Expr_Kind = A_Selected_Component
                          and then Node_Valid (Get_Node (GN).C2)
                        then
                           GS := Get_Node (Get_Node (GN).C2).Sem_Decl;
                           if not Node_Valid (GS) and then Node_Valid (Get_Node (Get_Node (GN).C2).Sem_Def) then
                              GS := Decl_Of_Def_Name (Get_Node (Get_Node (GN).C2).Sem_Def);
                           end if;
                        end if;
                        if Node_Valid (GS) and then A95_CG_State.Node_Sets.Contains (Body_Gens, GS) then
                           return True;
                        end if;
                     end;
                  elsif DR.Decl_Kind = A_Package_Declaration then
                     if Scan_Spec_Insts (DR.L2) or else Scan_Spec_Insts (DR.L3) then
                        return True;
                     end if;
                  end if;
               end if;
            end;
         end loop;
         return False;
      end Scan_Spec_Insts;
   begin
      if not Node_Valid (Spec_Decl) or else not Node_Valid (Body_Decl) then
         return False;
      end if;
      Collect_Body_Generics (Get_Node (Body_Decl).L2);
      if A95_CG_State.Node_Sets.Is_Empty (Body_Gens) then
         return False;
      end if;
      return Scan_Spec_Insts (Get_Node (Spec_Decl).L2)
        or else Scan_Spec_Insts (Get_Node (Spec_Decl).L3);
   end Spec_Instantiates_Body_Generic;

   -- Return True if any enclosing parent unit of subunit Sub_U is a generic unit
   function Subunit_Has_Generic_Ancestor (Sub_U : Unit_Id) return Boolean is
      Cur_U : Unit_Id := Sub_U;
   begin
      for Step in 1 .. 32 loop
         declare
            UR : constant Unit_Rec := Get_Unit (Cur_U);
         begin
            exit when Length (UR.Separate_Parent) = 0;
            declare
               PN : constant String := To_String (UR.Separate_Parent);
               PU : Unit_Id := Find_Unit (UR.Ctx, PN, Want_Body => True);
            begin
               if not Unit_Valid (PU) then
                  PU := Find_Unit (UR.Ctx, PN, Want_Body => False);
               end if;
               exit when not Unit_Valid (PU) or else PU = Cur_U;
               declare
                  PUR   : constant Unit_Rec := Get_Unit (PU);
                  PDecl : constant Node_Id := PUR.Unit_Decl;
               begin
                  if (PUR.Kind = A_Generic_Package or else PUR.Kind = A_Generic_Procedure or else PUR.Kind = A_Generic_Function) then
                     return True;
                  end if;
                  if Unit_Valid (PUR.Corresp_Decl)
                    and then (Get_Unit (PUR.Corresp_Decl).Kind = A_Generic_Package or else Get_Unit (PUR.Corresp_Decl).Kind = A_Generic_Procedure or else Get_Unit (PUR.Corresp_Decl).Kind = A_Generic_Function)
                  then
                     return True;
                  end if;
                  if Node_Valid (PDecl) and then Node_Valid (Get_Node (PDecl).Sem_Decl)
                    and then (Get_Node (Get_Node (PDecl).Sem_Decl).Decl_Kind = A_Generic_Package_Declaration or else Get_Node (Get_Node (PDecl).Sem_Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Get_Node (PDecl).Sem_Decl).Decl_Kind = A_Generic_Function_Declaration)
                  then
                     return True;
                  end if;
               end;
               Cur_U := PU;
            end;
         end;
      end loop;
      return False;
   end Subunit_Has_Generic_Ancestor;

   -- Reconstruct ancestor package externs and ancestor subprogram capture frames for separate subunits
   procedure Prepare_Subunit_Ancestors
     (Ctx          : A95_CG_State.Context;
      Sub_U        : Unit_Id;
      Par_Is_Pkg_B : out Boolean)
   is
      Chain : Unit_Vecs.Vector;
      Cur_U : Unit_Id := Sub_U;
   begin
      Par_Is_Pkg_B := False;
      for Step in 1 .. 32 loop
         declare
            UR : constant Unit_Rec := Get_Unit (Cur_U);
         begin
            exit when Length (UR.Separate_Parent) = 0;
            declare
               PN : constant String := To_String (UR.Separate_Parent);
               PU : Unit_Id := Find_Unit (UR.Ctx, PN, Want_Body => True);
            begin
               if not Unit_Valid (PU) then
                  PU := Find_Unit (UR.Ctx, PN, Want_Body => False);
               end if;
               exit when not Unit_Valid (PU) or else PU = Cur_U;
               if Step = 1 then
                  Par_Is_Pkg_B := (Get_Unit (PU).Kind = A_Package_Body or else Get_Unit (PU).Kind = A_Package_Body_Subunit);
               end if;
               Unit_Vecs.Append (Chain, PU);
               Cur_U := PU;
            end;
         end;
      end loop;

      -- Process outermost ancestor down to immediate parent
      for I in reverse 1 .. Natural (Unit_Vecs.Length (Chain)) loop
         declare
            AU    : constant Unit_Id := Unit_Vecs.Element (Chain, I);
            AUR   : constant Unit_Rec := Get_Unit (AU);
            ADecl : constant Node_Id := AUR.Unit_Decl;
         begin
            if Node_Valid (ADecl) then
               case AUR.Kind is
                  when A_Package | A_Package_Body | A_Package_Body_Subunit =>
                     if Unit_Valid (AUR.Corresp_Decl) then
                        declare
                           SD : constant Node_Id := Get_Unit (AUR.Corresp_Decl).Unit_Decl;
                        begin
                           if Node_Valid (SD) then
                              A95_CG_Stmt.Decls.Pre_Register_Decls
                                (Ctx, Get_Node (SD).L2, Nil_Node_Id, Export_All => True);
                              A95_CG_Stmt.Decls.Pre_Register_Decls
                                (Ctx, Get_Node (SD).L3, Nil_Node_Id, Export_All => True);
                           end if;
                        end;
                     end if;
                     if Node_Valid (Get_Node (ADecl).Sem_Decl)
                       and then Get_Node (Get_Node (ADecl).Sem_Decl).Decl_Kind = A_Package_Declaration
                     then
                        declare
                           SD : constant Node_Id := Get_Node (ADecl).Sem_Decl;
                        begin
                           A95_CG_Stmt.Decls.Pre_Register_Decls
                             (Ctx, Get_Node (SD).L2, Nil_Node_Id, Export_All => True);
                           A95_CG_Stmt.Decls.Pre_Register_Decls
                             (Ctx, Get_Node (SD).L3, Nil_Node_Id, Export_All => True);
                        end;
                     end if;
                     A95_CG_Stmt.Decls.Pre_Register_Decls
                       (Ctx, Get_Node (ADecl).L2, Nil_Node_Id, Export_All => True);
                     if AUR.Kind = A_Package then
                        A95_CG_Stmt.Decls.Pre_Register_Decls
                          (Ctx, Get_Node (ADecl).L3, Nil_Node_Id, Export_All => True);
                     end if;

                  when A_Procedure_Body | A_Function_Body
                     | A_Procedure_Body_Subunit | A_Function_Body_Subunit =>
                     declare
                        ASI  : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, ADecl);
                        Can  : Node_Id := ADecl;
                        SMap : Node_Int_Maps.Map;
                        SCnt : Natural := 0;
                        FTy  : Unbounded_String;
                     begin
                        if Node_Valid (ASI.Decl_Node) then
                           Can := ASI.Decl_Node;
                        end if;
                        if not (Subp_Maps.Contains (Ctx.Subps, Can) and then Subp_Maps.Element (Ctx.Subps, Can).Has_Frame) then
                           Collect_Subp_Frame_Layout
                             (Ctx       => Ctx,
                              Body_Node => ADecl,
                              Can_Subp  => Can,
                              Slot_Map  => SMap,
                              Slot_Cnt  => SCnt,
                              FTy_Name  => FTy,
                              Bind_Vars => True);
                        end if;
                     end;

                  when others =>
                     null;
               end case;
            end if;
         end;
      end loop;
   end Prepare_Subunit_Ancestors;

   procedure Prepare_Subunit_Ancestors (Ctx : A95_CG_State.Context; U : Unit_Id) is
      Ignored : Boolean;
      pragma Warnings (Off, Ignored);
   begin
      Prepare_Subunit_Ancestors (Ctx, U, Ignored);
   end Prepare_Subunit_Ancestors;

   -- When a separate subunit completes a generic body stub, skip emitting the template directly and
   -- emit any deferred parent-unit instantiations whose Sem_Body is now completed (RM 10.1.3 / 12.3).
   procedure Emit_Deferred_Generic_Subunit_Insts
     (Ctx      : A95_CG_State.Context;
      Sub_U    : Unit_Id;
      Gen_Spec : Node_Id)
   is
      UR    : constant Unit_Rec := Get_Unit (Sub_U);
      Par_U : Unit_Id := Nil_Unit_Id;

      procedure Reg_Extern_Formal_Obj (D : Node_Id) is
         DR : constant Node_Rec := Get_Node (D);
      begin
         if DR.Elem_Kind /= A_Declaration
           or else (DR.Decl_Kind /= A_Variable_Declaration and then DR.Decl_Kind /= A_Constant_Declaration)
         then
            return;
         end if;
         for J in 1 .. List_Length (DR.L1) loop
            declare
               DN : constant Node_Id := List_Item (DR.L1, J);
               OT : Node_Id := Get_Node (DN).Sem_Type;
               TI : Type_Info;
               VI : Var_Info;
            begin
               -- If Prepare_Subunit_Ancestors already bound this formal object as a captured local
               -- in an enclosing subprogram frame (e.g. generic subunit instantiated inside a subprogram),
               -- keep the captured frame binding instead of emitting a nonexistent extern global!
               if Node_Valid (DN) and then Var_Maps.Contains (Ctx.Vars, DN)
                 and then Node_Valid (Var_Maps.Element (Ctx.Vars, DN).Owner_Subp)
                 and then Var_Maps.Element (Ctx.Vars, DN).Captured_Slot >= 0
               then
                  null;
               else
                  if not Node_Valid (OT) then
                     OT := DR.Sem_Type;
                  end if;
                  if not Node_Valid (OT) and then Node_Valid (DR.C1) then
                     OT := Get_Node (DR.C1).Sem_Type;
                  end if;
                  TI := Get_Type_Info (Ctx, OT);
                  declare
                     Sym    : constant String := Global_Var_Sym (Ctx, DN);
                     G_Ty_U : Unbounded_String;
                  begin
                     if TI.Kind = TK_Scalar then
                        G_Ty_U := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, TI));
                     else
                        G_Ty_U := To_Unbounded_String ("[" & Img (Natural'Max (1, TI.Byte_Size)) & " x i8]");
                     end if;
                     Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & To_String (G_Ty_U));
                     VI.Kind       := VK_Global;
                     VI.Pir_Name   := To_Unbounded_String (Sym);
                     if TI.Kind = TK_Scalar then
                        VI.Pir_Type := TI.Pir_Type;
                     else
                        VI.Pir_Type := To_Unbounded_String ("ptr");
                     end if;
                     VI.Ada_Type   := OT;
                     VI.Align      := Natural'Max (1, TI.Align);
                     VI.Owner_Subp := Nil_Node_Id;
                     Var_Maps.Include (Ctx.Vars, DN, VI);
                     if List_Length (DR.L1) = 1 then
                        Var_Maps.Include (Ctx.Vars, D, VI);
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Reg_Extern_Formal_Obj;

      procedure Scan_And_Emit (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               D  : constant Node_Id := List_Item (Items, I);
               DR : constant Node_Rec := Get_Node (D);
            begin
               if DR.Elem_Kind = A_Declaration then
                  if (DR.Decl_Kind = A_Procedure_Instantiation or else DR.Decl_Kind = A_Function_Instantiation or else DR.Decl_Kind = A_Package_Instantiation)
                    and then Node_Valid (DR.Sem_Body)
                    and then Node_Valid (DR.C1)
                  then
                     declare
                        GN : constant Node_Id := DR.C1;
                        GS : Node_Id := Get_Node (GN).Sem_Decl;
                     begin
                        if not Node_Valid (GS) and then Node_Valid (Get_Node (GN).Sem_Def) then
                           GS := Decl_Of_Def_Name (Get_Node (GN).Sem_Def);
                        elsif not Node_Valid (GS)
                          and then Get_Node (GN).Expr_Kind = A_Selected_Component
                          and then Node_Valid (Get_Node (GN).C2)
                        then
                           GS := Get_Node (Get_Node (GN).C2).Sem_Decl;
                           if not Node_Valid (GS) and then Node_Valid (Get_Node (Get_Node (GN).C2).Sem_Def) then
                              GS := Decl_Of_Def_Name (Get_Node (Get_Node (GN).C2).Sem_Def);
                           end if;
                        end if;
                        if GS = Gen_Spec then
                           if Ctx.Sem /= null and then Has_Sem (D) then
                              declare
                                 FObjs : constant Node_Vecs.Vector := Get_Sem (Ctx.Sem, D).Formal_Obj_Decls;
                              begin
                                 for FI in 1 .. Natural (Node_Vecs.Length (FObjs)) loop
                                    Reg_Extern_Formal_Obj (Node_Vecs.Element (FObjs, FI));
                                 end loop;
                              end;
                           end if;
                           if Node_Valid (DR.Sem_Decl)
                             and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Package_Declaration
                           then
                              A95_CG_Stmt.Decls.Pre_Register_Decls
                                (Ctx, Get_Node (DR.Sem_Decl).L2, Nil_Node_Id, Export_All => True);
                              A95_CG_Stmt.Decls.Pre_Register_Decls
                                (Ctx, Get_Node (DR.Sem_Decl).L3, Nil_Node_Id, Export_All => True);
                           end if;
                           if (Get_Node (DR.Sem_Body).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (DR.Sem_Body).Decl_Kind = A_Function_Body_Declaration)
                           then
                              Emit_Subprogram_Body (Ctx, DR.Sem_Body, Is_Exported => True);
                           elsif Get_Node (DR.Sem_Body).Decl_Kind = A_Package_Body_Declaration then
                              declare
                                 BL2 : constant List_Slice := Get_Node (DR.Sem_Body).L2;
                              begin
                                 A95_CG_Stmt.Decls.Pre_Register_Decls (Ctx, BL2, Nil_Node_Id, Export_All => True);
                                 for BI in 1 .. List_Length (BL2) loop
                                    declare
                                       BD : constant Node_Id := List_Item (BL2, BI);
                                    begin
                                       if (Get_Node (BD).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (BD).Decl_Kind = A_Function_Body_Declaration)
                                       then
                                          Emit_Subprogram_Body (Ctx, BD, Is_Exported => True);
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end if;
                     end;
                  elsif DR.Decl_Kind = A_Package_Declaration then
                     Scan_And_Emit (DR.L2);
                     Scan_And_Emit (DR.L3);
                  elsif DR.Decl_Kind = A_Package_Body_Declaration then
                     Scan_And_Emit (DR.L2);
                  end if;
               end if;
            end;
         end loop;
      end Scan_And_Emit;
   begin
      if Length (UR.Separate_Parent) = 0 then
         return;
      end if;
      Par_U := Find_Unit (UR.Ctx, To_String (UR.Separate_Parent), Want_Body => True);
      if not Unit_Valid (Par_U) then
         Par_U := Find_Unit (UR.Ctx, To_String (UR.Separate_Parent), Want_Body => False);
      end if;
      if not Unit_Valid (Par_U) or else not Node_Valid (Get_Unit (Par_U).Unit_Decl) then
         return;
      end if;
      declare
         PD  : constant Node_Id := Get_Unit (Par_U).Unit_Decl;
         PDR : constant Node_Rec := Get_Node (PD);
      begin
         if PDR.Decl_Kind = A_Package_Body_Declaration then
            Scan_And_Emit (PDR.L2);
         elsif PDR.Decl_Kind = A_Package_Declaration then
            Scan_And_Emit (PDR.L2);
            Scan_And_Emit (PDR.L3);
         elsif (PDR.Decl_Kind = A_Procedure_Body_Declaration or else PDR.Decl_Kind = A_Function_Body_Declaration) then
            Scan_And_Emit (PDR.L3);
         end if;
      end;
   end Emit_Deferred_Generic_Subunit_Insts;

   -- Pre-register external library package object renamings and frozen dynamic subtype
   -- bounds from supporter/ancestor package specs so separately compiled clients can
   -- access cross-unit renamings (RM 8.5.1) and frozen package-level constraints (RM 3.3.1).
   procedure Pre_Register_External_Package_Decls
     (Ctx : A95_CG_State.Context;
      U   : Unit_Id)
   is
      Work : Unit_Vecs.Vector;
      Idx  : Positive := 1;

      procedure Enqueue (TU : Unit_Id) is
      begin
         if not Unit_Valid (TU) or else TU = U then
            return;
         end if;
         for I in 1 .. Natural (Unit_Vecs.Length (Work)) loop
            if Unit_Vecs.Element (Work, I) = TU then
               return;
            end if;
         end loop;
         Unit_Vecs.Append (Work, TU);
      end Enqueue;

      procedure Reg_Ext_Dsb
        (Key_N      : Node_Id;
         Def_N      : Node_Id;
         Sym_Anchor : Node_Id;
         Dim_Idx    : Natural;
         PTy        : String;
         Aln        : Natural)
      is
         Base : constant String := Mangle_Name (Ctx, Sym_Anchor, "dsb");
         Sym  : constant String := A95_Containers.Sel_Str (Dim_Idx > 0, Base & "_d" & Img (Dim_Idx), Base);
         BVI  : Var_Info;
      begin
         if not Node_Valid (Key_N) or else Var_Maps.Contains (Ctx.Vars, Key_N)
           or else Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Key_N)
         then
            return;
         end if;
         Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global [2 x " & PTy & "]");
         BVI.Kind       := VK_Global;
         BVI.Pir_Name   := To_Unbounded_String (Sym);
         BVI.Pir_Type   := To_Unbounded_String (PTy);
         BVI.Align      := Natural'Max (1, Aln);
         BVI.Owner_Subp := Nil_Node_Id;
         Var_Maps.Include (Ctx.Vars, Key_N, BVI);
         Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, Key_N, To_Unbounded_String ("__global"));
         Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, Key_N, To_Unbounded_String ("__global"));
         if Node_Valid (Def_N) then
            if not Var_Maps.Contains (Ctx.Vars, Def_N) then
               Var_Maps.Include (Ctx.Vars, Def_N, BVI);
            end if;
            Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, Def_N, To_Unbounded_String ("__global"));
            Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, Def_N, To_Unbounded_String ("__global"));
         end if;
      end Reg_Ext_Dsb;

      procedure Scan_Pkg_Decls (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               D  : constant Node_Id  := List_Item (Items, I);
               DR : constant Node_Rec := Get_Node (D);
            begin
               if DR.Elem_Kind = A_Declaration then
                  case DR.Decl_Kind is
                     when An_Object_Renaming_Declaration =>
                        declare
                           DN : constant Node_Id := First_Def_Name (D);
                        begin
                           if Node_Valid (DN) and then not Var_Maps.Contains (Ctx.Vars, DN) then
                              declare
                                 OT  : Node_Id := Get_Node (DN).Sem_Type;
                                 TI  : Type_Info;
                                 Sym : constant String := Global_Var_Sym (Ctx, DN);
                                 VI  : Var_Info;
                              begin
                                 if not Node_Valid (OT) then
                                    OT := DR.Sem_Type;
                                 end if;
                                 if not Node_Valid (OT) and then Node_Valid (DR.C1) then
                                    OT := Resolve_Type_Mark (DR.C1);
                                 end if;
                                 TI := Get_Type_Info (Ctx, OT);
                                 VI.Ada_Type   := OT;
                                 VI.Align      := Natural'Max (1, TI.Align);
                                 VI.Owner_Subp := Nil_Node_Id;
                                 if TI.Kind = TK_Unconstrained_Array then
                                    declare
                                       ND  : constant Natural := Natural'Max (1, TI.NDims);
                                       DTy : constant String  := Get_Arr_Desc_Type (Ctx, ND);
                                    begin
                                       Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & DTy);
                                       VI.Kind        := VK_Dyn_Array;
                                       VI.Pir_Name    := To_Unbounded_String (Sym);
                                       VI.Pir_Type    := To_Unbounded_String ("ptr");
                                       VI.Has_Desc    := True;
                                       VI.Desc_Global := To_Unbounded_String (Sym);
                                       VI.NDims       := ND;
                                    end;
                                 else
                                    Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global ptr");
                                    VI.Kind     := VK_Global_Ptr;
                                    VI.Pir_Name := To_Unbounded_String (Sym);
                                    if TI.Kind = TK_Scalar then
                                       VI.Pir_Type := TI.Pir_Type;
                                    else
                                       VI.Pir_Type := To_Unbounded_String ("ptr");
                                    end if;
                                 end if;
                                 -- Preserve constrainedness and constrained inline subtype of renamed object
                                 if Node_Valid (DR.C2) then
                                    declare
                                       RR : constant Node_Rec := Get_Node (DR.C2);
                                    begin
                                       if RR.Elem_Kind = An_Expression then
                                          if (RR.Expr_Kind = An_Explicit_Dereference or else RR.Expr_Kind = An_Indexed_Component or else RR.Expr_Kind = A_Function_Call) then
                                             VI.Is_Constrained := True;
                                          elsif RR.Expr_Kind = An_Identifier then
                                             declare
                                                SD : Node_Id := RR.Sem_Decl;
                                             begin
                                                if Node_Valid (RR.Sem_Def) then
                                                   SD := Decl_Of_Def_Name (RR.Sem_Def);
                                                end if;
                                                if Node_Valid (SD) and then Get_Node (SD).Elem_Kind = A_Declaration
                                                  and then (Get_Node (SD).Decl_Kind = A_Variable_Declaration or else Get_Node (SD).Decl_Kind = A_Constant_Declaration)
                                                then
                                                   if Get_Node (SD).Decl_Kind = A_Constant_Declaration then
                                                      VI.Is_Constrained := True;
                                                   end if;
                                                   if Node_Valid (Get_Node (SD).C1)
                                                     and then Get_Node (Get_Node (SD).C1).Elem_Kind = A_Definition
                                                     and then Get_Node (Get_Node (SD).C1).Def_Kind = A_Subtype_Indication
                                                     and then Node_Valid (Get_Node (Get_Node (SD).C1).C2)
                                                   then
                                                      VI.Ada_Type := Get_Node (SD).C1;
                                                      if Get_Node (Get_Node (Get_Node (SD).C1).C2).Constraint_Kind =
                                                        A_Discriminant_Constraint
                                                      then
                                                         VI.Is_Constrained := True;
                                                      end if;
                                                   end if;
                                                end if;
                                             end;
                                          elsif RR.Expr_Kind = A_Selected_Component and then Node_Valid (RR.C2) then
                                             declare
                                                SD : Node_Id := Get_Node (RR.C2).Sem_Decl;
                                             begin
                                                if Node_Valid (Get_Node (RR.C2).Sem_Def) then
                                                   SD := Decl_Of_Def_Name (Get_Node (RR.C2).Sem_Def);
                                                end if;
                                                if Node_Valid (SD) and then Get_Node (SD).Elem_Kind = A_Declaration
                                                  and then (Get_Node (SD).Decl_Kind = A_Component_Declaration or else Get_Node (SD).Decl_Kind = A_Discriminant_Specification)
                                                then
                                                   VI.Is_Constrained := True;
                                                end if;
                                             end;
                                          end if;
                                       end if;
                                    end;
                                 end if;
                                 Var_Maps.Include (Ctx.Vars, DN, VI);
                                 Var_Maps.Include (Ctx.Vars, D, VI);
                              end;
                           end if;
                        end;

                     when A_Variable_Declaration | A_Constant_Declaration =>
                        if Node_Valid (DR.C1)
                          and then Get_Node (DR.C1).Elem_Kind = A_Definition
                          and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (DR.C1).C2)
                          and then List_Length (DR.L1) = 1
                        then
                           declare
                              DN  : constant Node_Id := List_Item (DR.L1, 1);
                              Con : constant Node_Id := Get_Node (DR.C1).C2;
                              CK  : constant Constraint_Kinds := Get_Node (Con).Constraint_Kind;
                              TI  : constant Type_Info := Get_Type_Info (Ctx, DR.C1);
                           begin
                              if TI.Kind = TK_Scalar and then (CK = A_Simple_Expression_Range or else CK = A_Range_Attribute_Reference) then
                                 Reg_Ext_Dsb (DR.C1, Nil_Node_Id, DN, 0, Elem_Storage_Pir_Type (Ctx, TI), TI.Align);
                              elsif TI.Kind = TK_Scalar and then (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                                 declare
                                    Acc_B : constant Node_Id := Resolve_Type_Mark (Get_Node (DR.C1).C1);
                                 begin
                                    if Node_Valid (Acc_B) and then Is_Access (Acc_B) then
                                       for K in 1 .. List_Length (Get_Node (Con).L1) loop
                                          Reg_Ext_Dsb (List_Item (Get_Node (Con).L1, K), Nil_Node_Id, DN, K, "i64", 8);
                                       end loop;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;

                     when A_Subtype_Declaration =>
                        if Node_Valid (DR.C2)
                          and then Get_Node (DR.C2).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (DR.C2).C2)
                        then
                           declare
                              DN  : constant Node_Id := First_Def_Name (D);
                              Con : constant Node_Id := Get_Node (DR.C2).C2;
                              CK  : constant Constraint_Kinds := Get_Node (Con).Constraint_Kind;
                              TI  : constant Type_Info := Get_Type_Info (Ctx, D);
                              Has_Stat_B : constant Boolean :=
                                Ctx.Sem /= null and then Has_Sem (D)
                                and then Get_Sem (Ctx.Sem, D).Has_Static_Lo
                                and then Get_Sem (Ctx.Sem, D).Has_Static_Hi;
                           begin
                              if TI.Kind = TK_Scalar
                                and then (CK = A_Simple_Expression_Range or else CK = A_Range_Attribute_Reference)
                                and then not Has_Stat_B
                              then
                                 Reg_Ext_Dsb (D, DN, DN, 0, Elem_Storage_Pir_Type (Ctx, TI), TI.Align);
                              elsif (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                                 declare
                                    Base_T : constant Node_Id := Resolve_Type_Mark (Get_Node (DR.C2).C1);
                                 begin
                                    if (Node_Valid (Base_T) and then Is_Access (Base_T))
                                      or else (CK = An_Index_Constraint and then TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                                      or else (CK = A_Discriminant_Constraint and then TI.Kind = TK_Record)
                                    then
                                       for K in 1 .. List_Length (Get_Node (Con).L1) loop
                                          Reg_Ext_Dsb (List_Item (Get_Node (Con).L1, K), Nil_Node_Id, DN, K, "i64", 8);
                                       end loop;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;

                     when An_Ordinary_Type_Declaration =>
                        if Node_Valid (DR.C2)
                          and then Get_Node (DR.C2).Elem_Kind = A_Definition
                          and then Get_Node (DR.C2).Def_Kind = A_Type_Definition
                          and then Get_Node (DR.C2).Type_Kind = An_Access_Type_Definition
                          and then Node_Valid (Get_Node (DR.C2).C1)
                          and then Get_Node (Get_Node (DR.C2).C1).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (Get_Node (DR.C2).C1).C2)
                        then
                           declare
                              DN      : constant Node_Id := First_Def_Name (D);
                              Des_Sub : constant Node_Id := Get_Node (DR.C2).C1;
                              Con     : constant Node_Id := Get_Node (Des_Sub).C2;
                              CK      : constant Constraint_Kinds := Get_Node (Con).Constraint_Kind;
                              DTI     : constant Type_Info := Get_Type_Info (Ctx, Des_Sub);
                           begin
                              if (CK = A_Simple_Expression_Range or else CK = A_Range_Attribute_Reference)
                                and then DTI.Kind = TK_Scalar
                              then
                                 Reg_Ext_Dsb (Des_Sub, Nil_Node_Id, DN, 0, Elem_Storage_Pir_Type (Ctx, DTI), DTI.Align);
                              elsif (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                                 for K in 1 .. List_Length (Get_Node (Con).L1) loop
                                    Reg_Ext_Dsb (List_Item (Get_Node (Con).L1, K), Nil_Node_Id, DN, K, "i64", 8);
                                 end loop;
                              end if;
                           end;
                        end if;

                     when A_Package_Declaration =>
                        Scan_Pkg_Decls (DR.L2);
                        Scan_Pkg_Decls (DR.L3);

                     when others =>
                        null;
                  end case;
               end if;
            end;
         end loop;
      end Scan_Pkg_Decls;

      Start_R : constant Unit_Rec := Get_Unit (U);
   begin
      Enqueue (Start_R.Corresp_Decl);
      Enqueue (Start_R.Parent_Unit);
      for SI in 1 .. Natural (Unit_Vecs.Length (Start_R.Supporters)) loop
         Enqueue (Unit_Vecs.Element (Start_R.Supporters, SI));
      end loop;

      while Idx <= Natural (Unit_Vecs.Length (Work)) loop
         declare
            SU  : constant Unit_Id  := Unit_Vecs.Element (Work, Idx);
            SUR : constant Unit_Rec := Get_Unit (SU);
            SNm : constant String   := To_Lower (To_String (SUR.Full_Name));
         begin
            Idx := Idx + 1;
            if SUR.Origin = An_Application_Unit
              and then not (SNm'Length >= 9 and then SNm (SNm'First .. SNm'First + 8) = "ada95_rt_")
            then
               Enqueue (SUR.Corresp_Decl);
               Enqueue (SUR.Parent_Unit);
               for SI in 1 .. Natural (Unit_Vecs.Length (SUR.Supporters)) loop
                  Enqueue (Unit_Vecs.Element (SUR.Supporters, SI));
               end loop;
               if SUR.Kind = A_Package and then Node_Valid (SUR.Unit_Decl) then
                  declare
                     PR : constant Node_Rec := Get_Node (SUR.Unit_Decl);
                  begin
                     Scan_Pkg_Decls (PR.L2);
                     Scan_Pkg_Decls (PR.L3);
                  end;
               end if;
            end if;
         end;
      end loop;
   end Pre_Register_External_Package_Decls;

   -- =========================================================================
   -- Top-Level Compilation Unit Emission
   -- =========================================================================

   procedure Emit_Unit (Ctx : A95_CG_State.Context; U : Unit_Id) is
      URec   : Unit_Rec;
      Root   : Node_Id;
      UName  : Unbounded_String;
      San    : Unbounded_String;

      -- RM 3.11(14): Library-level generic bodies (package/subprogram, excluding subunits)
      -- export their ABE elaboration flag + @__ada_elab_body_<unit>() called by the binder.
      procedure Emit_Generic_Body_Elab_Flag is
         Guard : constant String := "@__ada_elabd_body_" & To_String (San);
         ESym  : constant String := "@__ada_elab_body_" & To_String (San);
         Saved : Func_Buffer;
         Snap  : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
      begin
         if Is_Runtime_Unit (Ctx) then
            return;
         end if;
         Add_Global_Decl (Ctx.E, Guard, "export " & Guard & " = global i8 = 0, align 1");
         Reset_Subp_State (Ctx);
         Begin_Func (Ctx.E, Saved, "export func " & ESym & "() -> void cc ""c""");
         declare
            GA : constant String := Next_Reg (Ctx.E, "ega");
         begin
            Emit_Inst (Ctx.E, GA & " = addr " & Guard);
            Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
            Emit_Term (Ctx.E, "ret");
         end;
         End_Func (Ctx.E, Saved);
         Restore_Subp_State (Ctx, Snap);
      end Emit_Generic_Body_Elab_Flag;

      procedure Emit_Elab_Guard_Prologue
        (Guard        : String;
         Export_Guard : Boolean := False)
      is
         GA : constant String := Next_Reg (Ctx.E, "ega");
         GV : constant String := Next_Reg (Ctx.E, "egv");
         Dn : constant String := Next_Reg (Ctx.E, "egd");
      begin
         Add_Global_Decl
           (Ctx.E, Guard,
            A95_Containers.Sel_Str (Export_Guard, "export ", "") & Guard & " = global i8 = 0, align 1");
         Emit_Inst (Ctx.E, GA & " = addr " & Guard);
         Emit_Inst (Ctx.E, GV & " = load.i8 " & GA & ", align 1");
         Emit_Inst (Ctx.E, Dn & " = cmp_ne.i8 " & GV & ", 0");
         Emit_Term (Ctx.E, "br " & Dn & ", .already, .do_elab");
         Emit_Label (Ctx.E, ".already");
         Emit_Term (Ctx.E, "ret");
         Emit_Label (Ctx.E, ".do_elab");
         Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
      end Emit_Elab_Guard_Prologue;
   begin
      if not Unit_Valid (U) then
         return;
      end if;

      Ctx.Cur_Unit := U;
      Ensure_Runtime_Externs (Ctx);

      URec  := Get_Unit (U);
      Root  := URec.Unit_Decl;
      UName := URec.Full_Name;
      San   := To_Unbounded_String (Sanitize_Unit_Name (To_String (UName)));

      if not Node_Valid (Root) then
         return;
      end if;

      Pre_Register_External_Package_Decls (Ctx, U);

      case URec.Kind is
         when A_Generic_Procedure | A_Generic_Function | A_Generic_Package
            | A_Generic_Procedure_Renaming | A_Generic_Function_Renaming | A_Generic_Package_Renaming
            | Not_A_Unit | A_Nonexistent_Declaration | A_Nonexistent_Body
            | A_Configuration_Compilation | An_Unknown_Unit
         =>
            -- Generic templates & non-code units produce no PIR code directly
            null;

         when A_Procedure | A_Function =>
            -- Library subprogram specification
            declare
               SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Root);
            begin
               Ensure_Extern_Subp (Ctx, SI);
            end;

         when A_Procedure_Body | A_Function_Body =>
            -- Skip generic subprogram bodies (emitted via instantiation clones),
            -- but export ABE guard flag + @__ada_elab_body_<unit>() (RM 3.11(14)).
            if (Unit_Valid (URec.Corresp_Decl)
                and then (Get_Unit (URec.Corresp_Decl).Kind = A_Generic_Procedure or else Get_Unit (URec.Corresp_Decl).Kind = A_Generic_Function))
              or else (Node_Valid (Get_Node (Root).Sem_Decl)
                       and then (Get_Node (Get_Node (Root).Sem_Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Get_Node (Root).Sem_Decl).Decl_Kind = A_Generic_Function_Declaration))
            then
               Emit_Generic_Body_Elab_Flag;
               return;
            end if;
            -- Library subprogram body: if a separate library subprogram spec (A_Procedure/A_Function,
            -- NOT a replaced generic instantiation or earlier body per RM 10.1.4(7)) exists,
            -- emit ABE guard + @__ada_elab_body_<unit>().
            declare
               Sep_Spec_Decl : constant Node_Id := Get_Node (Root).Sem_Decl;
               Has_Sep_Spec  : constant Boolean :=
                 (Unit_Valid (URec.Corresp_Decl)
                  and then (Get_Unit (URec.Corresp_Decl).Kind = A_Procedure or else Get_Unit (URec.Corresp_Decl).Kind = A_Function))
                 or else (Node_Valid (Sep_Spec_Decl)
                          and then Sep_Spec_Decl /= Root
                          and then (Get_Node (Sep_Spec_Decl).Decl_Kind = A_Procedure_Declaration or else Get_Node (Sep_Spec_Decl).Decl_Kind = A_Function_Declaration)
                          and then Unit_Valid (Get_Node (Sep_Spec_Decl).Unit)
                          and then (Get_Unit (Get_Node (Sep_Spec_Decl).Unit).Kind = A_Procedure or else Get_Unit (Get_Node (Sep_Spec_Decl).Unit).Kind = A_Function));
               SI           : Subp_Info := Resolve_Or_Register_Subp (Ctx, Root);
            begin
               if Has_Sep_Spec and then not Is_Runtime_Unit (Ctx)
                 and then not SI.Is_C_Export and then not SI.Is_C_Import
               then
                  declare
                     Guard : constant String := "@__ada_elabd_body_" & To_String (San);
                     ESym  : constant String := "@__ada_elab_body_" & To_String (San);
                     Saved : Func_Buffer;
                     Snap  : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
                  begin
                     Add_Global_Decl (Ctx.E, Guard, "export " & Guard & " = global i8 = 0, align 1");
                     SI.Elab_Flag := To_Unbounded_String (Guard);
                     if Node_Valid (SI.Decl_Node) then
                        Subp_Maps.Include (Ctx.Subps, SI.Decl_Node, SI);
                     end if;
                     Subp_Maps.Include (Ctx.Subps, Root, SI);

                     Reset_Subp_State (Ctx);
                     Begin_Func (Ctx.E, Saved, "export func " & ESym & "() -> void cc ""c""");
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "ega");
                     begin
                        Emit_Inst (Ctx.E, GA & " = addr " & Guard);
                        Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                        Emit_Term (Ctx.E, "ret");
                     end;
                     End_Func (Ctx.E, Saved);
                     Restore_Subp_State (Ctx, Snap);
                  end;
               end if;
            end;
            Emit_Subprogram_Body (Ctx, Root, Is_Exported => True);
            if URec.Kind = A_Procedure_Body and then List_Length (Get_Node (Root).L2) = 0 then
               declare
                  SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Root);
               begin
                  Emit_Binder_Main_Trampoline (Ctx, To_String (UName), To_String (SI.Pir_Name));
                  if Ctx.Emit_Main then
                     Emit_C_Main_Wrapper (Ctx, To_String (SI.Pir_Name));
                  end if;
               end;
            end if;

         when A_Package =>
            -- Library package specification -> @__ada_elab_spec_<unit>
            declare
               RRec   : constant Node_Rec := Get_Node (Root);
               ESym   : constant String := "@__ada_elab_spec_" & To_String (San);
               Guard  : constant String := "@__ada_elabd_spec_" & To_String (San);
               Saved  : Func_Buffer;
               Snap   : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
            begin
               Reset_Subp_State (Ctx);
               Begin_Func (Ctx.E, Saved, "export func " & ESym & "() -> void cc ""c""");
               Emit_Elab_Guard_Prologue (Guard, Export_Guard => False);

               Reload_Dyn_Sub_Bounds (Ctx, Ctx.Dyn_Sub_Lo, Ctx.Dyn_Sub_Hi);

               A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, RRec.L2, Is_Global => True, Export_All => True);
               A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, RRec.L3, Is_Global => True, Export_All => True);

               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "ret");
               end if;
               End_Func (Ctx.E, Saved);
               Restore_Subp_State (Ctx, Snap);
            end;

         when A_Package_Body =>
            -- Skip generic package bodies (emitted via instantiation clones),
            -- but export ABE guard flag + @__ada_elab_body_<unit>() (RM 3.11(14)).
            if (Unit_Valid (URec.Corresp_Decl)
                and then Get_Unit (URec.Corresp_Decl).Kind = A_Generic_Package)
              or else (Node_Valid (Get_Node (Root).Sem_Decl)
                       and then Get_Node (Get_Node (Root).Sem_Decl).Decl_Kind = A_Generic_Package_Declaration)
            then
               Emit_Generic_Body_Elab_Flag;
               return;
            end if;
            -- Library package body -> @__ada_elab_body_<unit>
            declare
               RRec   : constant Node_Rec := Get_Node (Root);
               ESym   : constant String := "@__ada_elab_body_" & To_String (San);
               Guard  : constant String := "@__ada_elabd_body_" & To_String (San);
               Saved  : Func_Buffer;
               Snap   : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
               SDecl  : Node_Id := Nil_Node_Id;
            begin
               -- Pre-register corresponding package spec declarations if loaded in store
               if Unit_Valid (URec.Corresp_Decl) then
                  SDecl := Get_Unit (URec.Corresp_Decl).Unit_Decl;
                  if Node_Valid (SDecl) then
                     A95_CG_Stmt.Decls.Pre_Register_Decls
                       (Ctx, Get_Node (SDecl).L2, Nil_Node_Id, Export_All => True);
                     A95_CG_Stmt.Decls.Pre_Register_Decls
                       (Ctx, Get_Node (SDecl).L3, Nil_Node_Id, Export_All => True);
                  end if;
               end if;

               Reset_Subp_State (Ctx);
               Begin_Func (Ctx.E, Saved, "export func " & ESym & "() -> void cc ""c""");
               Emit_Elab_Guard_Prologue (Guard, Export_Guard => True);

               Reload_Dyn_Sub_Bounds (Ctx, Ctx.Dyn_Sub_Lo, Ctx.Dyn_Sub_Hi);

               -- RM 3.11(14), 12.3(18): if package spec instantiated a generic whose optional body
               -- appears in this package body, spec elaboration preceded body elaboration -> Program_Error!
               if Ctx.Enable_Checks and then not Is_Runtime_Unit (Ctx)
                 and then Spec_Instantiates_Body_Generic (SDecl, Root)
               then
                  Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
               end if;

               A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, RRec.L2, Is_Global => True, Export_All => True);

               -- RM 9.2(2), 10.2(25): Activate library-package spec tasks AFTER the package
               -- body's declarative part has elaborated (including any task bodies declared here)
               -- and BEFORE the package body's statement sequence executes.
               declare
                  procedure Activate_Spec_Task_Sym (Sym : String) is
                     GA    : constant String := Next_Reg (Ctx.E, "lpga");
                     TH    : constant String := Next_Reg (Ctx.E, "lpth");
                     NonN  : constant String := Next_Reg (Ctx.E, "lpnn");
                     L_Do  : constant String := Next_Label (Ctx.E, "lpact");
                     L_Skp : constant String := Next_Label (Ctx.E, "lpskp");
                  begin
                     Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global ptr");
                     Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                     Emit_Inst (Ctx.E, TH & " = load.ptr " & GA & ", align 8");
                     Emit_Inst (Ctx.E, NonN & " = cmp_ne.ptr " & TH & ", null");
                     Emit_Term (Ctx.E, "br " & NonN & ", " & L_Do & ", " & L_Skp);
                     Emit_Label (Ctx.E, L_Do);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_task_activate", TH);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & L_Skp);
                     end if;
                     Emit_Label (Ctx.E, L_Skp);
                  end Activate_Spec_Task_Sym;

                  procedure Activate_Spec_Tasks_In_List (Items : List_Slice) is
                  begin
                     for I in 1 .. List_Length (Items) loop
                        exit when Is_Terminated (Ctx.E);
                        declare
                           D  : constant Node_Id  := List_Item (Items, I);
                           DR : constant Node_Rec := Get_Node (D);
                        begin
                           if DR.Elem_Kind = A_Declaration then
                              case DR.Decl_Kind is
                                 when A_Single_Task_Declaration =>
                                    Activate_Spec_Task_Sym (Global_Var_Sym (Ctx, D));
                                 when A_Variable_Declaration =>
                                    if Node_Valid (DR.Sem_Type)
                                      and then Get_Type_Info (Ctx, DR.Sem_Type).Kind = TK_Task
                                    then
                                       for J in 1 .. List_Length (DR.L1) loop
                                          exit when Is_Terminated (Ctx.E);
                                          Activate_Spec_Task_Sym (Global_Var_Sym (Ctx, List_Item (DR.L1, J)));
                                       end loop;
                                    end if;
                                 when A_Package_Declaration =>
                                    Activate_Spec_Tasks_In_List (DR.L2);
                                    Activate_Spec_Tasks_In_List (DR.L3);
                                 when others =>
                                    null;
                              end case;
                           end if;
                        end;
                     end loop;
                  end Activate_Spec_Tasks_In_List;

                  function List_Has_Direct_Spec_Task (Items : List_Slice) return Boolean is
                  begin
                     for I in 1 .. List_Length (Items) loop
                        declare
                           D  : constant Node_Id  := List_Item (Items, I);
                           DR : constant Node_Rec := Get_Node (D);
                        begin
                           if DR.Elem_Kind = A_Declaration then
                              case DR.Decl_Kind is
                                 when A_Single_Task_Declaration =>
                                    return True;
                                 when A_Variable_Declaration =>
                                    if Node_Valid (DR.Sem_Type)
                                      and then Get_Type_Info (Ctx, DR.Sem_Type).Kind = TK_Task
                                    then
                                       return True;
                                    end if;
                                 when A_Package_Declaration =>
                                    if List_Has_Direct_Spec_Task (DR.L2)
                                      or else List_Has_Direct_Spec_Task (DR.L3)
                                    then
                                       return True;
                                    end if;
                                 when others =>
                                    null;
                              end case;
                           end if;
                        end;
                     end loop;
                     return False;
                  end List_Has_Direct_Spec_Task;

                  Has_Spec_Tasks : constant Boolean :=
                    Node_Valid (SDecl)
                    and then not Is_Runtime_Unit (Ctx)
                    and then (List_Has_Direct_Spec_Task (Get_Node (SDecl).L2)
                              or else List_Has_Direct_Spec_Task (Get_Node (SDecl).L3));
               begin
                  if (Has_Spec_Tasks or else List_Length (RRec.L3) > 0) and then not Is_Terminated (Ctx.E) then
                     if List_Length (RRec.L4) > 0 then
                        declare
                           Hdl_L   : constant String := Next_Label (Ctx.E, "pb_hdl");
                           After_L : constant String := Next_Label (Ctx.E, "pb_ok");
                        begin
                           Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Hdl_L),
                               Current_Exn   => Null_Unbounded_String,
                               In_Handler    => False,
                               Cleanup_Depth => Cleanup_Depth (Ctx)));
                           if Has_Spec_Tasks then
                              Activate_Spec_Tasks_In_List (Get_Node (SDecl).L2);
                              Activate_Spec_Tasks_In_List (Get_Node (SDecl).L3);
                           end if;
                           if List_Length (RRec.L3) > 0 and then not Is_Terminated (Ctx.E) then
                              Emit_Stmt_List (Ctx, RRec.L3);
                           end if;
                           if not Is_Terminated (Ctx.E) then
                              Emit_Term (Ctx.E, "jmp " & After_L);
                           end if;
                           Handler_Vecs.Delete_Last (Ctx.Handlers);
                           Emit_Exception_Handlers (Ctx, RRec.L4, Hdl_L, After_L);
                           Emit_Label (Ctx.E, After_L);
                        end;
                     else
                        if Has_Spec_Tasks then
                           Activate_Spec_Tasks_In_List (Get_Node (SDecl).L2);
                           Activate_Spec_Tasks_In_List (Get_Node (SDecl).L3);
                        end if;
                        if List_Length (RRec.L3) > 0 and then not Is_Terminated (Ctx.E) then
                           Emit_Stmt_List (Ctx, RRec.L3);
                        end if;
                     end if;
                  end if;
               end;

               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "ret");
               end if;
               End_Func (Ctx.E, Saved);
               Restore_Subp_State (Ctx, Snap);
            end;

         when A_Package_Instance =>
            -- Library generic package instantiation: emit cloned Sem_Decl & Sem_Body inside elab_spec!
            declare
               RRec  : constant Node_Rec := Get_Node (Root);
               ESym  : constant String := "@__ada_elab_spec_" & To_String (San);
               Guard : constant String := "@__ada_elabd_spec_" & To_String (San);
               Saved : Func_Buffer;
               Snap  : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
            begin
               Reset_Subp_State (Ctx);
               Begin_Func (Ctx.E, Saved, "export func " & ESym & "() -> void cc ""c""");
               Emit_Elab_Guard_Prologue (Guard, Export_Guard => False);

               Reload_Dyn_Sub_Bounds (Ctx, Ctx.Dyn_Sub_Lo, Ctx.Dyn_Sub_Hi);

               if Ctx.Sem /= null and then Has_Sem (Root) then
                  declare
                     SI_R  : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Root);
                     FObjs : constant Node_Vecs.Vector := SI_R.Formal_Obj_Decls;
                     FAlias : constant Node_Vecs.Vector := SI_R.Formal_Alias_Defs;
                  begin
                     for FI in 1 .. Natural (Node_Vecs.Length (FObjs)) loop
                        A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, Node_Vecs.Element (FObjs, FI), Is_Global => True, Export_All => True);
                     end loop;
                     for FI in 1 .. Natural (Node_Vecs.Length (FAlias)) loop
                        declare
                           AD : constant Node_Id := Decl_Of_Def_Name (Node_Vecs.Element (FAlias, FI));
                        begin
                           if Node_Valid (AD)
                             and then Get_Node (AD).Elem_Kind = A_Declaration
                             and then (Get_Node (AD).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (AD).Decl_Kind = A_Function_Renaming_Declaration)
                           then
                              A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, AD, Is_Global => True, Export_All => True);
                           end if;
                        end;
                     end loop;
                  end;
               end if;
               if Node_Valid (RRec.Sem_Decl) then
                  A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, RRec.Sem_Decl, Is_Global => True, Export_All => True);
               end if;
               if Node_Valid (RRec.Sem_Body) then
                  A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, RRec.Sem_Body, Is_Global => True, Export_All => True);
               end if;

               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "ret");
               end if;
               End_Func (Ctx.E, Saved);
               Restore_Subp_State (Ctx, Snap);
            end;

         when A_Procedure_Instance | A_Function_Instance =>
            -- RM 12.3(21), 10.2(2): Library generic subprogram instantiation elaboration.
            -- Export @__ada_elab_spec_<San>() (guarded idempotently) which checks the
            -- generic body ABE flag and initializes formal objects at library elaboration time.
            declare
               RRec   : constant Node_Rec := Get_Node (Root);
               Body_N : Node_Id := RRec.Sem_Decl;
               ESym   : constant String := "@__ada_elab_spec_" & To_String (San);
               Guard  : constant String := "@__ada_elabd_spec_" & To_String (San);
               Saved  : Func_Buffer;
               Snap   : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
            begin
               if Node_Valid (RRec.Sem_Body) then
                  Body_N := RRec.Sem_Body;
               end if;
               Reset_Subp_State (Ctx);
               Begin_Func (Ctx.E, Saved, "export func " & ESym & "() -> void cc ""c""");
               Emit_Elab_Guard_Prologue (Guard, Export_Guard => False);
               Reload_Dyn_Sub_Bounds (Ctx, Ctx.Dyn_Sub_Lo, Ctx.Dyn_Sub_Hi);

               -- RM 3.11(14), 12.3(18): Check generic body ABE flag
               if Ctx.Enable_Checks and then not Is_Runtime_Unit (Ctx)
                 and then not Is_Terminated (Ctx.E) and then Node_Valid (RRec.C1)
               then
                  declare
                     GName    : constant Node_Id := RRec.C1;
                     Gen_Spec : Node_Id := Get_Node (GName).Sem_Decl;
                  begin
                     if not Node_Valid (Gen_Spec) and then Node_Valid (Get_Node (GName).Sem_Def) then
                        Gen_Spec := Decl_Of_Def_Name (Get_Node (GName).Sem_Def);
                     elsif not Node_Valid (Gen_Spec)
                       and then Get_Node (GName).Expr_Kind = A_Selected_Component
                       and then Node_Valid (Get_Node (GName).C2)
                     then
                        Gen_Spec := Get_Node (Get_Node (GName).C2).Sem_Decl;
                        if not Node_Valid (Gen_Spec)
                          and then Node_Valid (Get_Node (Get_Node (GName).C2).Sem_Def)
                        then
                           Gen_Spec := Decl_Of_Def_Name (Get_Node (Get_Node (GName).C2).Sem_Def);
                        end if;
                     end if;
                     if Node_Valid (Gen_Spec)
                       and then Get_Node (Gen_Spec).Elem_Kind = A_Declaration
                       and then (Get_Node (Gen_Spec).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Gen_Spec).Decl_Kind = A_Generic_Function_Declaration)
                       and then Unit_Valid (Get_Node (Gen_Spec).Unit)
                       and then (Node_Valid (RRec.Sem_Body)
                                 or else (Ctx.Sem /= null and then Node_Node_Maps.Contains (Ctx.Sem.Generic_Bodies, Gen_Spec))
                                 or else (Gen_Spec = Get_Unit (Get_Node (Gen_Spec).Unit).Unit_Decl
                                          and then Unit_Valid (Get_Unit (Get_Node (Gen_Spec).Unit).Corresp_Body)))
                     then
                        declare
                           GUnit      : constant Unit_Id := Get_Node (Gen_Spec).Unit;
                           Is_Lib_Gen : constant Boolean := Gen_Spec = Get_Unit (GUnit).Unit_Decl;
                           GSym_U     : Unbounded_String;
                           GA         : constant String := Next_Reg (Ctx.E, "gba");
                           GV         : constant String := Next_Reg (Ctx.E, "gbv");
                           Bad        : constant String := Next_Reg (Ctx.E, "gbb");
                        begin
                           if Is_Lib_Gen then
                              GSym_U := To_Unbounded_String
                                ("@__ada_elabd_body_" & Sanitize_Unit_Name (To_String (Get_Unit (GUnit).Full_Name)));
                           else
                              GSym_U := To_Unbounded_String
                                ("@__ada_elabd_gen_" & Strip_At (Mangle_Name (Ctx, Gen_Spec, "g")));
                           end if;
                           if GUnit /= Ctx.Cur_Unit and then Get_Unit (GUnit).Kind = A_Package then
                              declare
                                 BSym : constant String :=
                                   "@__ada_elab_body_"
                                   & Sanitize_Unit_Name (To_String (Get_Unit (GUnit).Full_Name));
                              begin
                                 Add_Extern_Func (Ctx.E, BSym,
                                   "extern func " & BSym & "() -> void cc ""c""");
                                 Emit_Call_Or_Invoke (Ctx, BSym, "");
                              end;
                           end if;
                           if not Is_Terminated (Ctx.E) then
                              Add_Global_Decl (Ctx.E, To_String (GSym_U), "extern " & To_String (GSym_U) & " = global i8");
                              Emit_Inst (Ctx.E, GA & " = addr " & To_String (GSym_U));
                              Emit_Inst (Ctx.E, GV & " = load.i8 " & GA & ", align 1");
                              Emit_Inst (Ctx.E, Bad & " = cmp_eq.i8 " & GV & ", 0");
                              Emit_Check_Fail_If (Ctx, Bad, Program_Error_Tag (Ctx));
                           end if;
                        end;
                     end if;
                  end;
               end if;

               if Ctx.Sem /= null and then Has_Sem (Root) then
                  declare
                     SI_R  : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Root);
                     FObjs : constant Node_Vecs.Vector := SI_R.Formal_Obj_Decls;
                  begin
                     for FI in 1 .. Natural (Node_Vecs.Length (FObjs)) loop
                        A95_CG_Stmt.Decls.Emit_Decl_Item
                          (Ctx, Node_Vecs.Element (FObjs, FI), Is_Global => True, Export_All => False);
                     end loop;
                  end;
               end if;
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "ret");
               end if;
               End_Func (Ctx.E, Saved);
               Restore_Subp_State (Ctx, Snap);

               if Ctx.Sem /= null and then Has_Sem (Root) then
                  declare
                     SI_R   : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Root);
                     FAlias : constant Node_Vecs.Vector := SI_R.Formal_Alias_Defs;
                  begin
                     for FI in 1 .. Natural (Node_Vecs.Length (FAlias)) loop
                        declare
                           AD : constant Node_Id := Decl_Of_Def_Name (Node_Vecs.Element (FAlias, FI));
                        begin
                           if Node_Valid (AD)
                             and then Get_Node (AD).Elem_Kind = A_Declaration
                             and then (Get_Node (AD).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (AD).Decl_Kind = A_Function_Renaming_Declaration)
                           then
                              A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, AD, Is_Global => True, Export_All => True);
                           end if;
                        end;
                     end loop;
                  end;
               end if;
               if Node_Valid (RRec.Sem_Decl) and then RRec.Sem_Decl /= Body_N then
                  A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, RRec.Sem_Decl, Is_Global => True, Export_All => True);
               end if;
               if Node_Valid (Body_N) then
                  Pending_Lib_Inst_Init_Sym := To_Unbounded_String (ESym);
                  Emit_Subprogram_Body (Ctx, Body_N, Is_Exported => True);
                  Pending_Lib_Inst_Init_Sym := Null_Unbounded_String;
                  if URec.Kind = A_Procedure_Instance and then List_Length (Get_Node (Body_N).L2) = 0 then
                     declare
                        SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Body_N);
                     begin
                        Emit_Binder_Main_Trampoline (Ctx, To_String (UName), To_String (SI.Pir_Name));
                        if Ctx.Emit_Main then
                           Emit_C_Main_Wrapper (Ctx, To_String (SI.Pir_Name));
                        end if;
                     end;
                  end if;
               end if;
            end;

         when A_Procedure_Body_Subunit | A_Function_Body_Subunit =>
            declare
               Gen_Spec     : Node_Id := Get_Node (Root).Sem_Decl;
               Par_Is_Pkg_B : Boolean := False;
            begin
               if not Subunit_Has_Generic_Ancestor (U) then
                  if Node_Valid (Gen_Spec)
                    and then (Get_Node (Gen_Spec).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (Gen_Spec).Decl_Kind = A_Function_Body_Stub)
                    and then Node_Valid (Get_Node (Gen_Spec).Sem_Decl)
                  then
                     Gen_Spec := Get_Node (Gen_Spec).Sem_Decl;
                  end if;
                  Prepare_Subunit_Ancestors (Ctx, U, Par_Is_Pkg_B);
                  if Node_Valid (Gen_Spec)
                    and then (Get_Node (Gen_Spec).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Gen_Spec).Decl_Kind = A_Generic_Function_Declaration)
                  then
                     Emit_Deferred_Generic_Subunit_Insts (Ctx, U, Gen_Spec);
                  else
                     if Par_Is_Pkg_B and then Ctx.Enable_Checks and then not Is_Runtime_Unit (Ctx) then
                        declare
                           SI : Subp_Info := Resolve_Or_Register_Subp (Ctx, Root);
                        begin
                           if not SI.Is_C_Export and then not SI.Is_C_Import and then Length (SI.Elab_Flag) = 0 then
                              declare
                                 FSym : constant String := "@__ada_elabd_subp_" & Strip_At (To_String (SI.Pir_Name));
                              begin
                                 Add_Global_Decl (Ctx.E, FSym, "export " & FSym & " = global i8 = 0, align 1");
                                 SI.Elab_Flag := To_Unbounded_String (FSym);
                                 if Node_Valid (SI.Decl_Node) then
                                    Subp_Maps.Include (Ctx.Subps, SI.Decl_Node, SI);
                                 end if;
                                 Subp_Maps.Include (Ctx.Subps, Root, SI);
                              end;
                           end if;
                        end;
                     end if;
                     Emit_Subprogram_Body (Ctx, Root, Is_Exported => True);
                  end if;
               end if;
            end;

         when A_Package_Body_Subunit =>
            declare
               Gen_Spec : Node_Id := Get_Node (Root).Sem_Decl;

               procedure Emit_Noop_Binder_Elab_Body is
                  BSym  : constant String := "@__ada_elab_body_" & To_String (San);
                  BSav  : Func_Buffer;
                  BSnap : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
               begin
                  Reset_Subp_State (Ctx);
                  Begin_Func (Ctx.E, BSav, "export func " & BSym & "() -> void cc ""c""");
                  Emit_Term (Ctx.E, "ret");
                  End_Func (Ctx.E, BSav);
                  Restore_Subp_State (Ctx, BSnap);
               end Emit_Noop_Binder_Elab_Body;
            begin
               if Subunit_Has_Generic_Ancestor (U) then
                  Emit_Noop_Binder_Elab_Body;
               else
                  if Node_Valid (Gen_Spec)
                    and then Get_Node (Gen_Spec).Decl_Kind = A_Package_Body_Stub
                    and then Node_Valid (Get_Node (Gen_Spec).Sem_Decl)
                  then
                     Gen_Spec := Get_Node (Gen_Spec).Sem_Decl;
                  end if;
                  Prepare_Subunit_Ancestors (Ctx, U);
                  if Node_Valid (Gen_Spec)
                    and then Get_Node (Gen_Spec).Decl_Kind = A_Generic_Package_Declaration
                  then
                     Emit_Noop_Binder_Elab_Body;
                     Emit_Deferred_Generic_Subunit_Insts (Ctx, U, Gen_Spec);
                  else
                     -- RM 10.1.3(10): package body subunits elaborate ONLY at their stub site
                     -- via @__ada_elab_subu_<San>(%__sl), never prematurely during binder startup.
                     Emit_Noop_Binder_Elab_Body;
                     declare
                        RRec      : constant Node_Rec := Get_Node (Root);
                        ESym      : constant String := "@__ada_elab_subu_" & To_String (San);
                        Guard     : constant String := "@__ada_elabd_body_" & To_String (San);
                        Has_Encl  : Boolean := False;
                        Saved     : Func_Buffer;
                        Snap      : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
                     begin
                        declare
                           Cur_U : Unit_Id := U;
                        begin
                           for Step in 1 .. 32 loop
                              declare
                                 CUR : constant Unit_Rec := Get_Unit (Cur_U);
                              begin
                                 exit when Length (CUR.Separate_Parent) = 0;
                                 declare
                                    PN : constant String := To_String (CUR.Separate_Parent);
                                    PU : Unit_Id := Find_Unit (CUR.Ctx, PN, Want_Body => True);
                                 begin
                                    if not Unit_Valid (PU) then
                                       PU := Find_Unit (CUR.Ctx, PN, Want_Body => False);
                                    end if;
                                    exit when not Unit_Valid (PU) or else PU = Cur_U;
                                    if (Get_Unit (PU).Kind = A_Procedure_Body or else Get_Unit (PU).Kind = A_Function_Body or else Get_Unit (PU).Kind = A_Procedure_Body_Subunit or else Get_Unit (PU).Kind = A_Function_Body_Subunit or else Get_Unit (PU).Kind = A_Task_Body_Subunit)
                                    then
                                       Has_Encl := True;
                                       exit;
                                    end if;
                                    Cur_U := PU;
                                 end;
                              end;
                           end loop;
                        end;
                        Reset_Subp_State (Ctx);
                        Begin_Func (Ctx.E, Saved, "export func " & ESym & "(%__sl: ptr) -> void cc ""c""");
                        if Has_Encl then
                           -- Nested inside an enclosing subprogram: bind %__sl to parent frame and
                           -- elaborate on every invocation of the enclosing subprogram.
                           Ctx.Cur_Subp_Node := Root;
                           Ctx.Cur_SL_Reg    := To_Unbounded_String ("%__sl");
                        else
                           Emit_Elab_Guard_Prologue (Guard, Export_Guard => True);
                           Reload_Dyn_Sub_Bounds (Ctx, Ctx.Dyn_Sub_Lo, Ctx.Dyn_Sub_Hi);
                        end if;
                        A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, RRec.L2, Is_Global => True, Export_All => True);
                        if List_Length (RRec.L3) > 0 and then not Is_Terminated (Ctx.E) then
                           if List_Length (RRec.L4) > 0 then
                              declare
                                 Hdl_L   : constant String := Next_Label (Ctx.E, "pb_hdl");
                                 After_L : constant String := Next_Label (Ctx.E, "pb_ok");
                              begin
                                 Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Hdl_L),
                                     Current_Exn   => Null_Unbounded_String,
                                     In_Handler    => False,
                                     Cleanup_Depth => Cleanup_Depth (Ctx)));
                                 Emit_Stmt_List (Ctx, RRec.L3);
                                 if not Is_Terminated (Ctx.E) then
                                    Emit_Term (Ctx.E, "jmp " & After_L);
                                 end if;
                                 Handler_Vecs.Delete_Last (Ctx.Handlers);
                                 Emit_Exception_Handlers (Ctx, RRec.L4, Hdl_L, After_L);
                                 Emit_Label (Ctx.E, After_L);
                              end;
                           else
                              Emit_Stmt_List (Ctx, RRec.L3);
                           end if;
                        end if;
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "ret");
                        end if;
                        End_Func (Ctx.E, Saved);
                        Restore_Subp_State (Ctx, Snap);
                     end;
                  end if;
               end if;
            end;

         when A_Task_Body_Subunit =>
            if not Subunit_Has_Generic_Ancestor (U) then
               Prepare_Subunit_Ancestors (Ctx, U);
               A95_CG_Stmt.Conc.Emit_Task_Body (Ctx, Root);
            end if;

         when A_Protected_Body_Subunit =>
            if not Subunit_Has_Generic_Ancestor (U) then
               Prepare_Subunit_Ancestors (Ctx, U);
               A95_CG_Stmt.Conc.Emit_Protected_Body (Ctx, Root);
            end if;

         when A_Procedure_Renaming | A_Function_Renaming | A_Package_Renaming =>
            A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, Root, Is_Global => True, Export_All => True);
      end case;

      -- Emit all deferred cross-unit tagged stream & controlled thunks referenced by @AdaTagRec
      while not Asis.Store.Node_Vecs.Is_Empty (Ctx.Pending_Stream_Thunks)
        or else not Asis.Store.Node_Vecs.Is_Empty (Ctx.Pending_Ctrl_Thunks)
      loop
         if not Asis.Store.Node_Vecs.Is_Empty (Ctx.Pending_Stream_Thunks) then
            A95_CG_Expr.Attrs.Emit_Pending_Stream_Thunks (Ctx);
         end if;
         if not Asis.Store.Node_Vecs.Is_Empty (Ctx.Pending_Ctrl_Thunks) then
            A95_CG_Expr.Composite.Emit_Pending_Ctrl_Thunks (Ctx);
         end if;
      end loop;
   end Emit_Unit;

end A95_CG_Stmt;
