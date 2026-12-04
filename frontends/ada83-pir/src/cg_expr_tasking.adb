-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Checks;

package body Cg_Expr_Tasking is

   function Emit_Create_Task_Handle
     (Ctx          : Context;
      Task_Spec    : TREE;
      Activate_Now : Boolean := False) return String
   is
      TS : constant TREE := Subst_Resolve_Type (Ctx, Task_Spec);
      TK : constant Unsigned_32 := Tree_Key (TS);
      TI : Task_Info;
      M_Reg  : Unbounded_String := Ctx.Cur_Master_Reg;
      Fn_Ptr : constant String := Next_Reg (Ctx.E, "tfn");
      Env_R  : Unbounded_String := To_Unbounded_String ("0");
      TH_Reg : Unbounded_String;
   begin
      Register_Task_Spec (Ctx, TS, Ctx.Cur_Subp_Key);
      if not Task_Maps.Contains (Ctx.Tasks, TK) then
         declare
            Z : constant String := Next_Reg (Ctx.E, "t0");
         begin
            Emit_Inst (Ctx.E, Z & " = const.ptr 0");
            return Z;
         end;
      end if;
      TI := Task_Maps.Element (Ctx.Tasks, TK);
      if Length (M_Reg) = 0 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_global_master", "", "ptr", M_Reg, Nounwind => True);
      end if;
      if TI.Parent_Subp /= 0 then
         Env_R := To_Unbounded_String (Emit_Parent_Frame_Ptr (Ctx, TI.Parent_Subp));
      end if;
      Add_Extern_Func (Ctx.E, To_String (TI.Body_Fn),
        "extern func " & To_String (TI.Body_Fn) & "(%__sl: ptr, %__self: ptr) -> void cc ""c""");
      Emit_Inst (Ctx.E, Fn_Ptr & " = addr " & To_String (TI.Body_Fn));
      declare
         NE_Arg : Unbounded_String := To_Unbounded_String (Img (TI.Num_Entries));

         function Emit_Elab_Flag_Addr return String is
         begin
            if TI.Elab_Is_Local then
               if TI.Elab_Owner = Ctx.Cur_Subp_Key then
                  return To_String (TI.Elab_Flag);
               elsif TI.Elab_Cap_Slot > 0 then
                  declare
                     SP : constant String := Emit_Captured_Slot_Ptr (Ctx, TI.Elab_Owner, Integer (TI.Elab_Cap_Slot));
                  begin
                     if SP /= "0" then
                        declare
                           LP : constant String := Next_Reg (Ctx.E, "tfl");
                        begin
                           Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align 8");
                           return LP;
                        end;
                     end if;
                  end;
               end if;
               if Length (TI.Elab_Fallback) > 0 then
                  declare
                     FA : constant String := Next_Reg (Ctx.E, "tfa");
                  begin
                     Emit_Inst (Ctx.E, FA & " = addr " & To_String (TI.Elab_Fallback));
                     return FA;
                  end;
               end if;
               return "";
            else
               declare
                  FSym : constant String := To_String (TI.Elab_Flag);
                  FA   : constant String := Next_Reg (Ctx.E, "tfa");
                  SK   : constant String := A83_Strings.Sel_Str (TI.Elab_Is_Tls, "tls ", "global ");
               begin
                  Add_Global_Decl (Ctx.E, FSym, "extern " & FSym & " = " & SK & "i8, align 1");
                  Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                  return FA;
               end;
            end if;
         end Emit_Elab_Flag_Addr;
      begin
         if TI.Has_Dyn_Entries then
            declare
               Loc_DP : Unbounded_String;
            begin
               if TI.Dyn_Is_Local then
                  Loc_DP := To_Unbounded_String
                    (Cg_Expr_Checks.Emit_Local_Or_Captured_Ptr (Ctx, TI.Dyn_Owner, TI.Dyn_Local_Reg, Natural (TI.Dyn_Cap_Slot), "tnel"));
               end if;
               if Length (Loc_DP) > 0 then
                  declare
                     DV : constant String := Next_Reg (Ctx.E, "tnev");
                  begin
                     Emit_Inst (Ctx.E, DV & " = load.i32 " & To_String (Loc_DP) & ", align 4");
                     NE_Arg := To_Unbounded_String (DV);
                  end;
               elsif Length (TI.Dyn_Entries_Sym) > 0 then
                  declare
                     DSym : constant String := To_String (TI.Dyn_Entries_Sym);
                     DA   : constant String := Next_Reg (Ctx.E, "tnea");
                     DV   : constant String := Next_Reg (Ctx.E, "tnev");
                  begin
                     if TI.Dyn_Entries_Exp then
                        Add_Global_Decl (Ctx.E, DSym, "extern " & DSym & " = global i32, align 4");
                     else
                        Add_Global_Decl (Ctx.E, DSym, DSym & " = global i32 = " & Img (TI.Num_Entries) & ", align 4");
                     end if;
                     Emit_Inst (Ctx.E, DA & " = addr " & DSym);
                     Emit_Inst (Ctx.E, DV & " = load.i32 " & DA & ", align 4");
                     NE_Arg := To_Unbounded_String (DV);
                  end;
               end if;
            end;
         end if;
      declare
         Has_Dyn_SS : constant Boolean :=
           not Is_Void_Tree (TI.Storage_Size_Exp)
           and then Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, Tree_Key (TI.Storage_Size_Exp))
           and then (Saved_Expr_Maps.Element (Ctx.Saved_Expr_Vals, Tree_Key (TI.Storage_Size_Exp)).Is_Global
                     or else Saved_Expr_Maps.Element (Ctx.Saved_Expr_Vals, Tree_Key (TI.Storage_Size_Exp)).Owner_Subp = Ctx.Cur_Subp_Key
                     or else Saved_Expr_Maps.Element (Ctx.Saved_Expr_Vals, Tree_Key (TI.Storage_Size_Exp)).Cap_Slot > 0);
         procedure Emit_Set_Task_SS (TH : String) is
            Dummy_S : Unbounded_String;
         begin
            if TI.Storage_Size > 0 then
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_stack_size",
                 TH & ", " & Img (Long_Integer (TI.Storage_Size)), "", Dummy_S, Nounwind => True);
            elsif Has_Dyn_SS then
               declare
                  SE_V     : Expr_Val;
                  SE_Found : Boolean;
                  S64      : Unbounded_String;
               begin
                  Cg_Expr_Checks.Try_Load_Saved_Expr (Ctx, TI.Storage_Size_Exp, SE_V, SE_Found);
                  if SE_Found then
                     S64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (SE_V.Reg), To_String (SE_V.Pir_Type), SE_V.Ada_Type));
                     Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_stack_size",
                       TH & ", " & To_String (S64), "", Dummy_S, Nounwind => True);
                  end if;
               end;
            end if;
         end Emit_Set_Task_SS;
      begin
      if Activate_Now then
         if Ctx.Enable_Checks and then Length (TI.Elab_Flag) > 0 then
            declare
               FA : constant String := Emit_Elab_Flag_Addr;
            begin
               if FA'Length > 0 then
                  declare
                     FV : constant String := Next_Reg (Ctx.E, "tfv");
                     NE : constant String := Next_Reg (Ctx.E, "tne");
                  begin
                     Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
                     Emit_Inst (Ctx.E, NE & " = cmp_eq.i8 " & FV & ", 0");
                     Emit_Check_Fail_If (Ctx, NE, Program_Error_Tag (Ctx));
                  end;
               end if;
            end;
         end if;
         if TI.Has_Priority or else TI.Storage_Size > 0 or else Has_Dyn_SS then
            declare
               Mk    : Unbounded_String;
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_mark", To_String (M_Reg), "ptr", Mk);
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_create",
                 To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_R) & ", " & To_String (NE_Arg),
                 "ptr", TH_Reg);
               if TI.Has_Priority then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_priority",
                    To_String (TH_Reg) & ", " & Img (TI.Priority), "", Dummy, Nounwind => True);
               end if;
               Emit_Set_Task_SS (To_String (TH_Reg));
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate_since",
                 To_String (M_Reg) & ", " & To_String (Mk), "", Dummy);
            end;
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_task_create_and_activate",
              To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_R) & ", " & To_String (NE_Arg),
              "ptr", TH_Reg);
         end if;
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_task_create",
           To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_R) & ", " & To_String (NE_Arg),
           "ptr", TH_Reg);
         if TI.Has_Priority then
            declare
               Dummy_P : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_priority",
                 To_String (TH_Reg) & ", " & Img (TI.Priority), "", Dummy_P, Nounwind => True);
            end;
         end if;
         Emit_Set_Task_SS (To_String (TH_Reg));
         if Ctx.Cur_Task_Group_Id /= 0 then
            declare
               Dummy_G : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_group",
                 To_String (TH_Reg) & ", " & Img (Long_Integer (Ctx.Cur_Task_Group_Id)), "", Dummy_G, Nounwind => True);
            end;
         end if;
         if Ctx.Enable_Checks and then Length (TI.Elab_Flag) > 0 then
            declare
               FA    : constant String := Emit_Elab_Flag_Addr;
               Dummy : Unbounded_String;
            begin
               if FA'Length > 0 then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_elab_flag",
                    To_String (TH_Reg) & ", " & FA, "", Dummy, Nounwind => True);
               end if;
            end;
         end if;
      end if;
      end;
      end;
      return To_String (TH_Reg);
   end Emit_Create_Task_Handle;

   function Emit_Entry_Index_Reg
     (Ctx     : Context;
      EI      : Entry_Info;
      Fam_Exp : TREE) return String
   is
      Base_R    : Unbounded_String;
      Loc_Fam_P : Unbounded_String;
   begin
      if EI.Fam_Is_Local then
         Loc_Fam_P := To_Unbounded_String
           (Cg_Expr_Checks.Emit_Local_Or_Captured_Ptr (Ctx, EI.Fam_Owner, EI.Fam_Local_Reg, Natural (EI.Fam_Cap_Slot), "eflp"));
      end if;

      if Length (Loc_Fam_P) > 0 then
         declare
            BP : constant String := Next_Reg (Ctx.E, "eflbp");
            BV : constant String := Next_Reg (Ctx.E, "efbv");
         begin
            Add_Type_Decl (Ctx.E, "type @__ada_ef_loc = { i64, i64, i32 }");
            Emit_Inst (Ctx.E, BP & " = field_ptr @__ada_ef_loc, " & To_String (Loc_Fam_P) & ", 2");
            Emit_Inst (Ctx.E, BV & " = load.i32 " & BP & ", align 4");
            Base_R := To_Unbounded_String (BV);
         end;
      elsif Length (EI.Fam_Base_Sym) > 0 then
         declare
            BSym : constant String := To_String (EI.Fam_Base_Sym);
            BA   : constant String := Next_Reg (Ctx.E, "efba");
            BV   : constant String := Next_Reg (Ctx.E, "efbv");
         begin
            if EI.Fam_Exported then
               Add_Global_Decl (Ctx.E, BSym, "extern " & BSym & " = global i32, align 4");
            else
               Add_Global_Decl (Ctx.E, BSym, BSym & " = global i32 = " & Img (EI.Base_Idx) & ", align 4");
            end if;
            Emit_Inst (Ctx.E, BA & " = addr " & BSym);
            Emit_Inst (Ctx.E, BV & " = load.i32 " & BA & ", align 4");
            Base_R := To_Unbounded_String (BV);
         end;
      else
         declare
            C : constant String := Next_Reg (Ctx.E, "efi");
         begin
            Emit_Inst (Ctx.E, C & " = const.i32 " & Img (EI.Base_Idx));
            Base_R := To_Unbounded_String (C);
         end;
      end if;

      if EI.Is_Family and then not Is_Void_Tree (Fam_Exp) then
         declare
            IV  : constant Expr_Val := Emit_Expr (Ctx, Fam_Exp);
            I64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), IV.Ada_Type);
            D64 : constant String := Next_Reg (Ctx.E, "efd64");
            D1  : Unbounded_String;
            A1  : constant String := Next_Reg (Ctx.E, "efa");
         begin
            if EI.Fam_Is_Static then
               if Ctx.Enable_Checks then
                  Emit_I64_Bounds_Check (Ctx, I64, Img (Long_Integer (EI.Fam_Lo)), Img (Long_Integer (EI.Fam_Hi)));
               end if;
               Emit_Inst (Ctx.E, D64 & " = sub.i64 " & I64 & ", " & Img (Long_Integer (EI.Fam_Lo)));
            else
               declare
                  Lo64, Hi64 : Unbounded_String;
               begin
                  if Length (Loc_Fam_P) > 0 then
                     declare
                        LP : constant String := Next_Reg (Ctx.E, "efllp");
                        LV : constant String := Next_Reg (Ctx.E, "eflv");
                        HP : constant String := Next_Reg (Ctx.E, "eflhp");
                        HV : constant String := Next_Reg (Ctx.E, "efhv");
                     begin
                        Emit_Inst (Ctx.E, LP & " = field_ptr @__ada_ef_loc, " & To_String (Loc_Fam_P) & ", 0");
                        Emit_Inst (Ctx.E, LV & " = load.i64 " & LP & ", align 8");
                        Emit_Inst (Ctx.E, HP & " = field_ptr @__ada_ef_loc, " & To_String (Loc_Fam_P) & ", 1");
                        Emit_Inst (Ctx.E, HV & " = load.i64 " & HP & ", align 8");
                        Lo64 := To_Unbounded_String (LV);
                        Hi64 := To_Unbounded_String (HV);
                     end;
                  elsif Length (EI.Fam_Lo_Sym) > 0 and then Length (EI.Fam_Hi_Sym) > 0 then
                     declare
                        LSym : constant String := To_String (EI.Fam_Lo_Sym);
                        HSym : constant String := To_String (EI.Fam_Hi_Sym);
                        LA   : constant String := Next_Reg (Ctx.E, "efla");
                        LV   : constant String := Next_Reg (Ctx.E, "eflv");
                        HA   : constant String := Next_Reg (Ctx.E, "efha");
                        HV   : constant String := Next_Reg (Ctx.E, "efhv");
                     begin
                        if EI.Fam_Exported then
                           Add_Global_Decl (Ctx.E, LSym, "extern " & LSym & " = global i64, align 8");
                           Add_Global_Decl (Ctx.E, HSym, "extern " & HSym & " = global i64, align 8");
                        else
                           Add_Global_Decl (Ctx.E, LSym, LSym & " = global i64 = 0, align 8");
                           Add_Global_Decl (Ctx.E, HSym, HSym & " = global i64 = -1, align 8");
                        end if;
                        Emit_Inst (Ctx.E, LA & " = addr " & LSym);
                        Emit_Inst (Ctx.E, LV & " = load.i64 " & LA & ", align 8");
                        Emit_Inst (Ctx.E, HA & " = addr " & HSym);
                        Emit_Inst (Ctx.E, HV & " = load.i64 " & HA & ", align 8");
                        Lo64 := To_Unbounded_String (LV);
                        Hi64 := To_Unbounded_String (HV);
                     end;
                  else
                     declare
                        RT2, LoR, HiR : Unbounded_String;
                        Fam_T : TREE := IV.Ada_Type;
                     begin
                        if not Is_Void_Tree (EI.Fam_DR) and then KIND (EI.Fam_DR) = DN_RANGE
                          and then not Is_Void_Tree (D (AS_EXP1, EI.Fam_DR))
                          and then KIND (D (AS_EXP1, EI.Fam_DR)) in CLASS_EXP
                        then
                           Fam_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, D (AS_EXP1, EI.Fam_DR)));
                        end if;
                        Emit_Discrete_Range (Ctx, EI.Fam_DR, RT2, LoR, HiR);
                        Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (RT2), Fam_T));
                        Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HiR), To_String (RT2), Fam_T));
                     end;
                  end if;
                  if Ctx.Enable_Checks then
                     Emit_I64_Bounds_Check (Ctx, I64, To_String (Lo64), To_String (Hi64));
                  end if;
                  Emit_Inst (Ctx.E, D64 & " = sub.i64 " & I64 & ", " & To_String (Lo64));
               end;
            end if;
            D1 := To_Unbounded_String (Emit_Int_Convert (Ctx, D64, "i64", "i32"));
            Emit_Inst (Ctx.E, A1 & " = add.i32 " & To_String (D1) & ", " & To_String (Base_R));
            return A1;
         end;
      else
         return To_String (Base_R);
      end if;
   end Emit_Entry_Index_Reg;

   function Emit_Duration_Ns
     (Ctx     : Context;
      Dur_Exp : TREE) return String
   is
      V   : constant Expr_Val := Emit_Expr (Ctx, Dur_Exp);
      PT  : constant String := To_String (V.Pir_Type);
      F64 : Unbounded_String;
      Sc  : constant String := Next_Reg (Ctx.E, "dns");
      Ns  : constant String := Next_Reg (Ctx.E, "dni");
   begin
      if PT = "f32" or else PT = "f64" then
         declare
            Chk : constant String := A83_Strings.Sel_Str (Ctx.Enable_Checks, "1", "0");
            NsU : Unbounded_String;
         begin
            F64 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (V.Reg), PT, "f64"));
            Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & To_String (F64) & ", 1.0E+9");
            Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
              Sc & ", -1152921504606846975, 1152921504606846975, " & Chk, "i64", NsU);
            return To_String (NsU);
         end;
      elsif Is_Fixed_Type (Subst_Resolve_Type (Ctx, V.Ada_Type)) then
         declare
            Fl : constant String := Next_Reg (Ctx.E, "dfl");
            Sm : constant IEEE_Float_64 := Fixed_Small (Subst_Resolve_Type (Ctx, V.Ada_Type)) * 1.0E9;
         begin
            Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & To_String (V.Reg));
            Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (Sm));
            Emit_Inst (Ctx.E, Ns & " = fptosi.i64 " & Sc & " [sat]");
            return Ns;
         end;
      else
         return Emit_Int_Convert (Ctx, To_String (V.Reg), PT, "i64");
      end if;
   end Emit_Duration_Ns;

end Cg_Expr_Tasking;
