-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Declaration emission: objects, types, subtypes, tagged vtables,
-- packages, renamings, exceptions, and instantiated generics.

with Ada.Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with Asis; use Asis;
with Asis.Store; use Asis.Store;
with A95_Sem; use A95_Sem;
with A95_Sem.Types; use A95_Sem.Types;
with A95_Univ; use type A95_Univ.Static_Val_Kind;
with A95_CG_Expr; use A95_CG_Expr;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Composite;
with A95_CG_Stmt.Conc;
with Pir_Emit; use Pir_Emit;

package body A95_CG_Stmt.Decls is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Resolve_Type_Mark_Local (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Cur);
      begin
         if R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication then
            if Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            end if;
            Cur := R.C1;
         end if;
      end;
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Cur);
      begin
         if R.Elem_Kind = A_Declaration then
            return Cur;
         elsif Node_Valid (R.Sem_Type) then
            return R.Sem_Type;
         elsif Node_Valid (R.Sem_Def) then
            return Decl_Of_Def_Name (R.Sem_Def);
         elsif R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Selected_Component
           and then Node_Valid (R.C2)
         then
            declare
               SR : constant Node_Rec := Get_Node (R.C2);
            begin
               if Node_Valid (SR.Sem_Type) then
                  return SR.Sem_Type;
               elsif Node_Valid (SR.Sem_Def) then
                  return Decl_Of_Def_Name (SR.Sem_Def);
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Type_Mark_Local;

   -- Like Is_Unconstrained, but also walks A_Derived_Type_Definition chains so
   -- unconstrained derived discriminated records (e.g. `type Swapped_Disc is new Base_Disc;`)
   -- are recognized as unconstrained (RM 3.7.1 / 3.3.1).
   function Is_Unconstrained_With_Derived (T : Node_Id) return Boolean is
      Cur : Node_Id := T;
   begin
      if not Node_Valid (Cur) then
         return False;
      end if;
      if Is_Unconstrained (Cur) then
         return True;
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication then
               if Node_Valid (R.C2)
                 and then Get_Node (R.C2).Constraint_Kind in An_Index_Constraint | A_Discriminant_Constraint
               then
                  return False;
               end if;
               Cur := Resolve_Type_Mark_Local (R.C1);
            elsif R.Elem_Kind = A_Declaration and then R.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (R.C2) and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (R.C2).C2)
                 and then Get_Node (Get_Node (R.C2).C2).Constraint_Kind in
                   An_Index_Constraint | A_Discriminant_Constraint
               then
                  return False;
               end if;
               declare
                  Nxt : constant Node_Id :=
                    (if Node_Valid (R.C2) and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication
                     then Resolve_Type_Mark_Local (Get_Node (R.C2).C1)
                     else Full_Type_Decl (Cur));
               begin
                  exit when not Node_Valid (Nxt) or else Nxt = Cur;
                  Cur := Nxt;
               end;
            elsif R.Elem_Kind = A_Declaration then
               declare
                  FT : constant Node_Id := Full_Type_Decl (Cur);
               begin
                  exit when not Node_Valid (FT);
                  declare
                     FR : constant Node_Rec := Get_Node (FT);
                  begin
                     if Node_Valid (FR.C1)
                       and then Get_Node (FR.C1).Def_Kind in
                         A_Known_Discriminant_Part | An_Unknown_Discriminant_Part
                     then
                        return True;
                     end if;
                     if Node_Valid (FR.C2)
                       and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                       and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                       and then Node_Valid (Get_Node (FR.C2).C1)
                     then
                        declare
                           PSub : constant Node_Id := Get_Node (FR.C2).C1;
                        begin
                           if Get_Node (PSub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (PSub).C2)
                             and then Get_Node (Get_Node (PSub).C2).Constraint_Kind in
                               An_Index_Constraint | A_Discriminant_Constraint
                           then
                              return False;
                           end if;
                           declare
                              Par : constant Node_Id := Resolve_Type_Mark_Local (PSub);
                           begin
                              exit when not Node_Valid (Par) or else Par = FT;
                              if Is_Unconstrained (Par) then
                                 return True;
                              end if;
                              Cur := Par;
                           end;
                        end;
                     else
                        exit;
                     end if;
                  end;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Is_Unconstrained_With_Derived;

   function Resolve_Obj_Type (Decl : Node_Id; Def_Name : Node_Id) return Node_Id is
   begin
      -- Preserve inline constrained subtype indications (index, discriminant, or scalar range constraints)
      if Node_Valid (Get_Node (Decl).C1)
        and then Get_Node (Get_Node (Decl).C1).Elem_Kind = A_Definition
        and then Get_Node (Get_Node (Decl).C1).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (Get_Node (Decl).C1).C2)
        and then Get_Node (Get_Node (Get_Node (Decl).C1).C2).Constraint_Kind in
          An_Index_Constraint | A_Discriminant_Constraint
          | A_Simple_Expression_Range | A_Range_Attribute_Reference
          | A_Digits_Constraint | A_Delta_Constraint
      then
         return Get_Node (Decl).C1;
      end if;
      if Node_Valid (Def_Name) and then Node_Valid (Get_Node (Def_Name).Sem_Type) then
         return Get_Node (Def_Name).Sem_Type;
      elsif Node_Valid (Get_Node (Decl).Sem_Type) then
         return Get_Node (Decl).Sem_Type;
      elsif Node_Valid (Get_Node (Decl).C1)
        and then Node_Valid (Get_Node (Get_Node (Decl).C1).Sem_Type)
      then
         return Get_Node (Get_Node (Decl).C1).Sem_Type;
      end if;
      return Nil_Node_Id;
   end Resolve_Obj_Type;

   function Is_Runtime_Unit_Local (Ctx : A95_CG_State.Context) return Boolean is
   begin
      if not Unit_Valid (Ctx.Cur_Unit) then
         return False;
      end if;
      declare
         Nm : constant String := To_Lower (To_String (Get_Unit (Ctx.Cur_Unit).Full_Name));
      begin
         return Nm'Length >= 9 and then Nm (Nm'First .. Nm'First + 8) = "ada95_rt_";
      end;
   end Is_Runtime_Unit_Local;

   function Get_Obj_Sem_Info (Ctx : A95_CG_State.Context; Decl : Node_Id; DN : Node_Id) return Sem_Info_Rec is
      Info : Sem_Info_Rec;
   begin
      if Ctx.Sem = null then
         return Info;
      end if;
      if Node_Valid (Decl) and then Has_Sem (Decl) then
         Info := Get_Sem (Ctx.Sem.all, Decl);
      end if;
      if Node_Valid (DN) and then Has_Sem (DN) then
         declare
            DI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DN);
         begin
            if DI.Is_Imported then Info.Is_Imported := True; end if;
            if DI.Is_Exported then Info.Is_Exported := True; end if;
            if Length (DI.Link_Name) > 0 then Info.Link_Name := DI.Link_Name; end if;
            if DI.Has_Address then
               Info.Has_Address  := True;
               Info.Address_Expr := DI.Address_Expr;
            end if;
         end;
      end if;
      return Info;
   end Get_Obj_Sem_Info;

   function Has_Controlled_Parts_Local
     (Ctx   : in out A95_CG_State.Context;
      T     : Node_Id;
      Depth : Natural := 0) return Boolean;

   function Comp_List_Ctrl_Local
     (Ctx       : in out A95_CG_State.Context;
      Comp_List : List_Slice;
      Depth     : Natural) return Boolean
   is
   begin
      for I in 1 .. List_Length (Comp_List) loop
         declare
            IR : constant Node_Rec := Get_Node (List_Item (Comp_List, I));
         begin
            if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
               declare
                  CT : Node_Id := IR.Sem_Type;
               begin
                  if not Node_Valid (CT) and then Node_Valid (IR.C1) then
                     CT := Get_Node (IR.C1).Sem_Type;
                     if not Node_Valid (CT) and then Node_Valid (Get_Node (IR.C1).C1) then
                        CT := Get_Node (Get_Node (IR.C1).C1).Sem_Type;
                     end if;
                  end if;
                  if Node_Valid (CT) and then Has_Controlled_Parts_Local (Ctx, CT, Depth + 1) then
                     return True;
                  end if;
               end;
            elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
               for V in 1 .. List_Length (IR.L1) loop
                  if Comp_List_Ctrl_Local (Ctx, Get_Node (List_Item (IR.L1, V)).L2, Depth + 1) then
                     return True;
                  end if;
               end loop;
            end if;
         end;
      end loop;
      return False;
   end Comp_List_Ctrl_Local;

   function Has_Controlled_Parts_Local
     (Ctx   : in out A95_CG_State.Context;
      T     : Node_Id;
      Depth : Natural := 0) return Boolean
   is
      TI : Type_Info;
      FT : Node_Id;
   begin
      if not Node_Valid (T) or else Depth > 16 then
         return False;
      end if;
      TI := Get_Type_Info (Ctx, T);
      if TI.Is_Controlled
        or else (Ctx.Sem /= null and then Is_Controlled_Type (Ctx.Sem.all, T))
      then
         return True;
      end if;
      if TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
         return Has_Controlled_Parts_Local (Ctx, TI.Elem_Type, Depth + 1);
      end if;
      if TI.Kind = TK_Record then
         FT := Full_Type_Decl (Base_Type_Decl (T));
         if Node_Valid (FT) and then Get_Node (FT).Elem_Kind = A_Declaration then
            declare
               TDef : constant Node_Id := Get_Node (FT).C2;
            begin
               if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
                  declare
                     TDR     : constant Node_Rec := Get_Node (TDef);
                     Rec_Def : Node_Id := Nil_Node_Id;
                  begin
                     if TDR.Type_Kind in A_Derived_Record_Extension_Definition | A_Derived_Type_Definition
                       and then Node_Valid (TDR.C1)
                     then
                        declare
                           PR : constant Node_Rec := Get_Node (TDR.C1);
                           PT : Node_Id := PR.Sem_Type;
                        begin
                           if not Node_Valid (PT) and then Node_Valid (PR.Sem_Def) then
                              PT := Decl_Of_Def_Name (PR.Sem_Def);
                           end if;
                           if Node_Valid (PT) and then Full_Type_Decl (PT) /= FT
                             and then Has_Controlled_Parts_Local (Ctx, PT, Depth + 1)
                           then
                              return True;
                           end if;
                        end;
                     end if;
                     case TDR.Type_Kind is
                        when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                           Rec_Def := TDR.C1;
                        when A_Derived_Record_Extension_Definition =>
                           Rec_Def := TDR.C2;
                        when others =>
                           null;
                     end case;
                     if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                        return Comp_List_Ctrl_Local (Ctx, Get_Node (Rec_Def).L1, Depth + 1);
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;
      return False;
   end Has_Controlled_Parts_Local;

   type Disc_Exp_Entry is record
      Field_Off : Natural := 0;
      Pir_Ty    : Unbounded_String;
      Align     : Natural := 1;
      Is_Uns    : Boolean := False;
      Exp64     : Unbounded_String;
   end record;

   package Disc_Exp_Vecs is new Ada.Containers.Vectors (Positive, Disc_Exp_Entry);

   -- RM 3.3.1(16)-(18): Evaluate any discriminant constraint on Obj_Type BEFORE
   -- evaluating an object's initialization expression (reusing already-frozen
   -- named-subtype discriminants in Ctx.Vars/Dyn_Sub_Lo without re-evaluation).
   procedure Eval_Obj_Disc_Constraint
     (Ctx       : in out A95_CG_State.Context;
      Obj_Type  : Node_Id;
      Out_Discs : out Disc_Exp_Vecs.Vector)
   is
      Constr : Node_Id := Nil_Node_Id;
      Cur    : Node_Id := Obj_Type;
      Full_R : Node_Id;
   begin
      Out_Discs.Clear;
      if not Node_Valid (Obj_Type) or else Is_Terminated (Ctx.E) then
         return;
      end if;

      -- Find nearest A_Discriminant_Constraint on Obj_Type or its subtype/derived chain
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
               if Node_Valid (CR.C2) and then Get_Node (CR.C2).Constraint_Kind = A_Discriminant_Constraint then
                  Constr := CR.C2;
                  exit;
               end if;
               Cur := Resolve_Type_Mark_Local (CR.C1);
            elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (CR.C2) and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication then
                  if Node_Valid (Get_Node (CR.C2).C2)
                    and then Get_Node (Get_Node (CR.C2).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     Constr := Get_Node (CR.C2).C2;
                     exit;
                  end if;
                  Cur := Resolve_Type_Mark_Local (Get_Node (CR.C2).C1);
               else
                  exit;
               end if;
            elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (CR.C2)
              and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
              and then Get_Node (CR.C2).Type_Kind in
                A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
              and then Node_Valid (Get_Node (CR.C2).C1)
            then
               declare
                  PS : constant Node_Id := Get_Node (CR.C2).C1;
               begin
                  if Get_Node (PS).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (PS).C2)
                    and then Get_Node (Get_Node (PS).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     Constr := Get_Node (PS).C2;
                     exit;
                  end if;
                  Cur := Resolve_Type_Mark_Local (PS);
               end;
            else
               exit;
            end if;
         end;
      end loop;

      if not Node_Valid (Constr) then
         return;
      end if;

      Full_R := Full_Type_Decl (Base_Type_Decl (Obj_Type));
      if not Node_Valid (Full_R) then
         return;
      end if;

      -- Ensure record fields are laid out in Ctx.Fields
      declare
         Dummy_TI : constant Type_Info := Get_Type_Info (Ctx, Full_R);
         pragma Unreferenced (Dummy_TI);
         Disc_DNs : Node_Vecs.Vector;
         Disc_Ts  : Node_Vecs.Vector;
         Probe_R  : Node_Id := Full_R;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Probe_R);
            declare
               PR : constant Node_Rec := Get_Node (Probe_R);
            begin
               if Node_Valid (PR.C1) and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part then
                  for I in 1 .. List_Length (Get_Node (PR.C1).L1) loop
                     declare
                        DS  : constant Node_Id  := List_Item (Get_Node (PR.C1).L1, I);
                        DSR : constant Node_Rec := Get_Node (DS);
                        DT  : Node_Id := DSR.Sem_Type;
                     begin
                        if not Node_Valid (DT) and then Node_Valid (DSR.C1) then
                           DT := Resolve_Type_Mark_Local (DSR.C1);
                        end if;
                        for J in 1 .. List_Length (DSR.L1) loop
                           Disc_DNs.Append (List_Item (DSR.L1, J));
                           Disc_Ts.Append (DT);
                        end loop;
                     end;
                  end loop;
                  exit;
               elsif Node_Valid (PR.C2)
                 and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (PR.C2).Type_Kind in
                   A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                 and then Node_Valid (Get_Node (PR.C2).C1)
               then
                  declare
                     P_Next : constant Node_Id := Full_Type_Decl (Resolve_Type_Mark_Local (Get_Node (PR.C2).C1));
                  begin
                     exit when not Node_Valid (P_Next) or else P_Next = Probe_R;
                     Probe_R := P_Next;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;

         if Disc_DNs.Is_Empty then
            return;
         end if;

         declare
            Assocs  : constant List_Slice := Get_Node (Constr).L1;
            Pos_Idx : Positive := 1;

            procedure Eval_One_Disc (Idx : Positive; Assoc_N, Expr_N : Node_Id) is
               DN  : constant Node_Id := Disc_DNs.Element (Idx);
               DT  : constant Node_Id := Disc_Ts.Element (Idx);
               Key : constant Unsigned_64 := Make_Pair_Key (Full_R, DN);
            begin
               if not Ctx.Fields.Contains (Key) then
                  return;
               end if;
               declare
                  FE    : constant Field_Entry := Ctx.Fields.Element (Key);
                  DTI   : constant Type_Info := Get_Type_Info (Ctx, DT);
                  DPir  : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                  DAln  : constant Natural := Natural'Max (1, Elem_Storage_Align (DTI));
                  Val64 : Unbounded_String;
               begin
                  if Ctx.Vars.Contains (Assoc_N) and then Ctx.Dyn_Sub_Lo.Contains (Assoc_N) then
                     Val64 := Ctx.Dyn_Sub_Lo.Element (Assoc_N);
                  else
                     declare
                        EV  : constant Expr_Val := Emit_Expr (Ctx, Expr_N, DT);
                        Val : constant String :=
                          Emit_Typed_Scalar_Convert
                            (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                             DT, DPir, Check_Range => Ctx.Enable_Checks);
                     begin
                        Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Val, DPir, DTI.Is_Unsigned));
                     end;
                  end if;
                  Out_Discs.Append
                    ((Field_Off => FE.Byte_Offset,
                      Pir_Ty    => To_Unbounded_String (DPir),
                      Align     => DAln,
                      Is_Uns    => DTI.Is_Unsigned,
                      Exp64     => Val64));
               end;
            end Eval_One_Disc;
         begin
            for I in 1 .. List_Length (Assocs) loop
               declare
                  A  : constant Node_Id  := List_Item (Assocs, I);
                  AR : constant Node_Rec := Get_Node (A);
               begin
                  if AR.Elem_Kind = An_Association and then List_Length (AR.L1) > 0 then
                     for S in 1 .. List_Length (AR.L1) loop
                        declare
                           Sel_Nm : constant String := To_Lower (Name_Text (Get_Node (List_Item (AR.L1, S)).Name));
                        begin
                           for K in 1 .. Natural (Disc_DNs.Length) loop
                              if To_Lower (Name_Text (Get_Node (Disc_DNs.Element (K)).Name)) = Sel_Nm then
                                 Eval_One_Disc (K, A, AR.C2);
                                 exit;
                              end if;
                           end loop;
                        end;
                     end loop;
                  else
                     declare
                        Expr_N : constant Node_Id :=
                          (if AR.Elem_Kind = An_Association then AR.C2 else A);
                     begin
                        if Pos_Idx <= Natural (Disc_DNs.Length) then
                           Eval_One_Disc (Pos_Idx, A, Expr_N);
                           Pos_Idx := Pos_Idx + 1;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end;
   end Eval_Obj_Disc_Constraint;

   procedure Emit_Check_Obj_Disc_Values
     (Ctx       : in out A95_CG_State.Context;
      Src_Ptr   : String;
      Exp_Discs : Disc_Exp_Vecs.Vector)
   is
   begin
      if not Ctx.Enable_Checks or else Is_Terminated (Ctx.E) or else Exp_Discs.Is_Empty then
         return;
      end if;
      for D of Exp_Discs loop
         declare
            FP    : Unbounded_String;
            Raw   : constant String := Next_Reg (Ctx.E, "odv");
            Act64 : Unbounded_String;
            Neq   : constant String := Next_Reg (Ctx.E, "odn");
            SP    : constant String := To_String (D.Pir_Ty);
         begin
            if D.Field_Off = 0 then
               FP := To_Unbounded_String (Src_Ptr);
            else
               declare
                  OffP : constant String := Next_Reg (Ctx.E, "odp");
               begin
                  Emit_Inst (Ctx.E, OffP & " = ptr_add.i64 " & Src_Ptr & ", " & Img (D.Field_Off));
                  FP := To_Unbounded_String (OffP);
               end;
            end if;
            Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & To_String (FP) & ", align " & Img (D.Align));
            Act64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, SP, D.Is_Uns));
            Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Act64) & ", " & To_String (D.Exp64));
            Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
         end;
      end loop;
   end Emit_Check_Obj_Disc_Values;

   procedure Emit_Array_Index_Compat_Check
     (Ctx      : in out A95_CG_State.Context;
      Obj_Type : Node_Id;
      TI       : Type_Info;
      Firsts   : Str_Array;
      Lasts    : Str_Array;
      Is_Dyn   : Boolean)
   is
      ND : constant Natural := Natural'Max (1, TI.NDims);
   begin
      if not Ctx.Enable_Checks or else Is_Terminated (Ctx.E) then
         return;
      end if;
      for D in 1 .. ND loop
         declare
            Idx_T : Node_Id := TI.Dims (D).Idx_Type;
         begin
            if not Node_Valid (Idx_T) then
               Idx_T := Array_Index_Type (Base_Type_Decl (Obj_Type), D);
            end if;
            if Node_Valid (Idx_T) then
               declare
                  ITI   : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                  Is_U  : constant Boolean := ITI.Is_Unsigned or else ITI.Is_Modular;
                  ITy   : Unbounded_String;
                  ILo   : Unbounded_String;
                  IHi   : Unbounded_String;
                  ILo64 : Unbounded_String;
                  IHi64 : Unbounded_String;
                  F64   : Unbounded_String;
                  L64   : Unbounded_String;
                  Eff_U : constant Boolean := Is_U and then not ITI.Has_Enum_Rep;
                  CmpLe : constant String := (if Eff_U then "cmp_le_u.i64" else "cmp_le_s.i64");
                  CmpLt : constant String := (if Eff_U then "cmp_lt_u.i64" else "cmp_lt_s.i64");
                  CmpGt : constant String := (if Eff_U then "cmp_gt_u.i64" else "cmp_gt_s.i64");
                  NonN  : constant String := Next_Reg (Ctx.E, "ainn");
                  BLo   : constant String := Next_Reg (Ctx.E, "ailo");
                  BHi   : constant String := Next_Reg (Ctx.E, "aihi");
                  Bad   : constant String := Next_Reg (Ctx.E, "aibd");
                  Fail  : constant String := Next_Reg (Ctx.E, "aifl");
               begin
                  if ITI.Kind = TK_Scalar and then not ITI.Is_Float then
                     Emit_Type_Bounds (Ctx, Idx_T, ITy, ILo, IHi);
                     if Length (ILo) > 0 and then Length (IHi) > 0 then
                        if ITI.Has_Enum_Rep then
                           declare
                              PLo : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (ILo), To_String (ITy), Idx_T);
                              PHi : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (IHi), To_String (ITy), Idx_T);
                           begin
                              ILo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, PLo, To_String (ITy), False));
                              IHi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, PHi, To_String (ITy), False));
                           end;
                        else
                           ILo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (ILo), To_String (ITy), Is_U));
                           IHi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (IHi), To_String (ITy), Is_U));
                        end if;
                        if Is_Dyn then
                           F64 := Firsts (D);
                           L64 := Lasts (D);
                        elsif TI.Dims (D).Is_Static then
                           F64 := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (D).First, "i64", "aif"));
                           L64 := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (D).Last, "i64", "ail"));
                        end if;
                        if Length (F64) > 0 and then Length (L64) > 0 then
                           Emit_Inst (Ctx.E, NonN & " = " & CmpLe & " " & To_String (F64) & ", " & To_String (L64));
                           Emit_Inst (Ctx.E, BLo & " = " & CmpLt & " " & To_String (F64) & ", " & To_String (ILo64));
                           Emit_Inst (Ctx.E, BHi & " = " & CmpGt & " " & To_String (L64) & ", " & To_String (IHi64));
                           Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                           Emit_Inst (Ctx.E, Fail & " = and.i8 " & NonN & ", " & Bad);
                           Emit_Check_Fail_If (Ctx, Fail, Constraint_Error_Tag (Ctx));
                        end if;
                     end if;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Emit_Array_Index_Compat_Check;

   procedure Emit_Range_Compat_Check
     (Ctx      : in out A95_CG_State.Context;
      Parent_T : Node_Id;
      Lo_Reg   : String;
      Hi_Reg   : String;
      Pir_Ty   : String;
      Is_Uns   : Boolean)
   is
      PTy   : Unbounded_String;
      PLo   : Unbounded_String;
      PHi   : Unbounded_String;
      Lo64  : Unbounded_String;
      Hi64  : Unbounded_String;
      PLo64 : Unbounded_String;
      PHi64 : Unbounded_String;
      CmpLe : constant String := (if Is_Uns then "cmp_le_u.i64" else "cmp_le_s.i64");
      CmpLt : constant String := (if Is_Uns then "cmp_lt_u.i64" else "cmp_lt_s.i64");
      CmpGt : constant String := (if Is_Uns then "cmp_gt_u.i64" else "cmp_gt_s.i64");
      NonN  : constant String := Next_Reg (Ctx.E, "rcnn");
      BLo   : constant String := Next_Reg (Ctx.E, "rclo");
      BHi   : constant String := Next_Reg (Ctx.E, "rchi");
      Bad   : constant String := Next_Reg (Ctx.E, "rcbd");
      Fail  : constant String := Next_Reg (Ctx.E, "rcfl");
   begin
      if not Ctx.Enable_Checks or else not Node_Valid (Parent_T) or else Is_Terminated (Ctx.E) then
         return;
      end if;
      Emit_Type_Bounds (Ctx, Parent_T, PTy, PLo, PHi);
      if Length (PLo) = 0 or else Length (PHi) = 0 then
         return;
      end if;
      Lo64  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Lo_Reg, Pir_Ty, Is_Uns));
      Hi64  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Hi_Reg, Pir_Ty, Is_Uns));
      PLo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (PLo), To_String (PTy), Is_Uns));
      PHi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (PHi), To_String (PTy), Is_Uns));
      Emit_Inst (Ctx.E, NonN & " = " & CmpLe & " " & To_String (Lo64) & ", " & To_String (Hi64));
      Emit_Inst (Ctx.E, BLo & " = " & CmpLt & " " & To_String (Lo64) & ", " & To_String (PLo64));
      Emit_Inst (Ctx.E, BHi & " = " & CmpGt & " " & To_String (Hi64) & ", " & To_String (PHi64));
      Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
      Emit_Inst (Ctx.E, Fail & " = and.i8 " & NonN & ", " & Bad);
      Emit_Check_Fail_If (Ctx, Fail, Constraint_Error_Tag (Ctx));
   end Emit_Range_Compat_Check;

   procedure Emit_Float_Range_Compat_Check
     (Ctx      : in out A95_CG_State.Context;
      Parent_T : Node_Id;
      Lo_Reg   : String;
      Hi_Reg   : String;
      Pir_Ty   : String)
   is
      PTy  : Unbounded_String;
      PLo  : Unbounded_String;
      PHi  : Unbounded_String;

      function To_F64 (R : String; Ty : String) return String is
      begin
         if Ty = "f64" then
            return R;
         else
            declare
               Ext : constant String := Next_Reg (Ctx.E, "fext");
            begin
               Emit_Inst (Ctx.E, Ext & " = fpext.f64 " & R);
               return Ext;
            end;
         end if;
      end To_F64;
   begin
      if not Ctx.Enable_Checks or else not Node_Valid (Parent_T) or else Is_Terminated (Ctx.E) then
         return;
      end if;
      Emit_Type_Bounds (Ctx, Parent_T, PTy, PLo, PHi);
      if Length (PLo) = 0 or else Length (PHi) = 0 then
         return;
      end if;
      declare
         Lo64  : constant String := To_F64 (Lo_Reg, Pir_Ty);
         Hi64  : constant String := To_F64 (Hi_Reg, Pir_Ty);
         PLo64 : constant String := To_F64 (To_String (PLo), To_String (PTy));
         PHi64 : constant String := To_F64 (To_String (PHi), To_String (PTy));
         NonN  : constant String := Next_Reg (Ctx.E, "frnn");
         BLo   : constant String := Next_Reg (Ctx.E, "frlo");
         BHi   : constant String := Next_Reg (Ctx.E, "frhi");
         Bad   : constant String := Next_Reg (Ctx.E, "frbd");
         Fail  : constant String := Next_Reg (Ctx.E, "frfl");
      begin
         Emit_Inst (Ctx.E, NonN & " = fcmp_ole.f64 " & Lo64 & ", " & Hi64);
         Emit_Inst (Ctx.E, BLo & " = fcmp_olt.f64 " & Lo64 & ", " & PLo64);
         Emit_Inst (Ctx.E, BHi & " = fcmp_ogt.f64 " & Hi64 & ", " & PHi64);
         Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
         Emit_Inst (Ctx.E, Fail & " = and.i8 " & NonN & ", " & Bad);
         Emit_Check_Fail_If (Ctx, Fail, Constraint_Error_Tag (Ctx));
      end;
   end Emit_Float_Range_Compat_Check;

   function Global_Dsb_Sym
     (Ctx      : A95_CG_State.Context;
      Key_Node : Node_Id;
      Def_Node : Node_Id;
      Sym_Hint : Node_Id := Nil_Node_Id) return String
   is
      Cur      : Node_Id := Key_Node;
      Owner_D  : Node_Id := Nil_Node_Id;
      Item_Idx : Natural := 0;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            CR  : constant Node_Rec := Get_Node (Cur);
            Par : constant Node_Id  := CR.Parent;
         begin
            if Item_Idx = 0 and then Node_Valid (Par) then
               declare
                  PR : constant Node_Rec := Get_Node (Par);
               begin
                  if PR.Elem_Kind = A_Definition and then PR.Def_Kind = A_Constraint
                    and then PR.Constraint_Kind in An_Index_Constraint | A_Discriminant_Constraint
                  then
                     for K in 1 .. List_Length (PR.L1) loop
                        if List_Item (PR.L1, K) = Cur then
                           Item_Idx := K;
                           exit;
                        end if;
                     end loop;
                  end if;
               end;
            end if;
            if CR.Elem_Kind = A_Declaration then
               Owner_D := Cur;
               exit;
            end if;
            Cur := Par;
         end;
      end loop;

      declare
         Anchor : constant Node_Id :=
           (if Node_Valid (Sym_Hint) then Sym_Hint
            elsif Node_Valid (Def_Node) then Def_Node
            else Owner_D);
      begin
         if Node_Valid (Anchor)
           and then Get_Node (Anchor).Elem_Kind in A_Declaration | A_Defining_Name
         then
            declare
               Base : constant String := Mangle_Name (Ctx, Anchor, "dsb");
            begin
               if Item_Idx > 0 then
                  return Base & "_d" & Img (Item_Idx);
               end if;
               return Base;
            end;
         end if;
      end;
      return "";
   end Global_Dsb_Sym;

   procedure Save_Dyn_Subtype_Bounds
     (Ctx        : in out A95_CG_State.Context;
      Key_Node   : Node_Id;
      Def_Node   : Node_Id;
      Lo_P       : Unbounded_String;
      Hi_P       : Unbounded_String;
      PTy        : String;
      Aln        : Natural;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Is_Subtype : Boolean;
      Sym_Hint   : Node_Id := Nil_Node_Id)
   is
      Eff_Aln : constant Natural := Natural'Max (1, Aln);
      Buf_Ptr : Unbounded_String;
      BVI     : Var_Info;
   begin
      if Is_Terminated (Ctx.E) then
         return;
      end if;

      BVI.Pir_Type   := To_Unbounded_String (PTy);
      BVI.Align      := Eff_Aln;
      BVI.Owner_Subp := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);

      if Is_Global then
         declare
            Det : constant String :=
              (if Export_All then Global_Dsb_Sym (Ctx, Key_Node, Def_Node, Sym_Hint) else "");
            Sym : constant String :=
              (if Det'Length > 0 then Det else "@__ada_dsb_" & Img (Next_Sym_Id (Ctx.E)));
            LP  : constant String := (if Export_All then "export " else "");
            GA  : constant String := Next_Reg (Ctx.E, "dsba");
         begin
            Add_Global_Decl (Ctx.E, Sym, LP & Sym & " = global [2 x " & PTy & "] = zeroinit, align " & Img (Natural'Max (8, Eff_Aln)));
            Emit_Inst (Ctx.E, GA & " = addr " & Sym);
            Buf_Ptr      := To_Unbounded_String (GA);
            BVI.Kind     := VK_Global;
            BVI.Pir_Name := To_Unbounded_String (Sym);
         end;
      else
         declare
            Loc : constant String := Next_Reg (Ctx.E, "dsb");
         begin
            Emit_Entry_Alloca (Ctx.E, Loc & " = alloca [2 x " & PTy & "], align " & Img (Natural'Max (8, Eff_Aln)));
            Buf_Ptr      := To_Unbounded_String (Loc);
            BVI.Kind     := VK_Local_Alloca;
            BVI.Pir_Name := To_Unbounded_String (Loc);
         end;
      end if;

      declare
         P0 : constant String := Next_Reg (Ctx.E, "dsbp0");
         P1 : constant String := Next_Reg (Ctx.E, "dsbp1");
      begin
         Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PTy & ", " & To_String (Buf_Ptr) & ", 0");
         Emit_Inst (Ctx.E, "store." & PTy & " " & To_String (Lo_P) & ", " & P0 & ", align " & Img (Eff_Aln));
         Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PTy & ", " & To_String (Buf_Ptr) & ", 1");
         Emit_Inst (Ctx.E, "store." & PTy & " " & To_String (Hi_P) & ", " & P1 & ", align " & Img (Eff_Aln));
      end;

      if not Is_Global then
         Store_In_Capture_Frame (Ctx, (if Is_Subtype then Def_Node else Key_Node), Key_Node, BVI);
      end if;

      Ctx.Vars.Include (Key_Node, BVI);
      if Is_Subtype and then Node_Valid (Def_Node) then
         Ctx.Vars.Include (Def_Node, BVI);
      end if;

      Ctx.Dyn_Sub_Lo.Include (Key_Node, Lo_P);
      Ctx.Dyn_Sub_Hi.Include (Key_Node, Hi_P);
      if Node_Valid (Def_Node) then
         Ctx.Dyn_Sub_Lo.Include (Def_Node, Lo_P);
         Ctx.Dyn_Sub_Hi.Include (Def_Node, Hi_P);
      end if;
   end Save_Dyn_Subtype_Bounds;

   -- Evaluate and freeze dynamic constraints on access type / access subtype /
   -- access object declarations at declaration elaboration time (RM 3.8, 3.3.1).
   -- Stores bounds under the exact AST keys checked by Emit_Type_Bounds and
   -- Emit_Access_Constraint_Check so nested subprograms reload frozen values.
   procedure Elaborate_Access_Constraint_Bounds
     (Ctx        : in out A95_CG_State.Context;
      Sub_Ind    : Node_Id;
      Des_T      : Node_Id;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Sym_Hint   : Node_Id := Nil_Node_Id)
   is
      Ind    : Node_Rec;
      Constr : Node_Id;
      CK     : Constraint_Kinds;
   begin
      if Is_Terminated (Ctx.E) or else not Node_Valid (Sub_Ind) then
         return;
      end if;
      Ind := Get_Node (Sub_Ind);
      if Ind.Elem_Kind /= A_Definition or else Ind.Def_Kind /= A_Subtype_Indication
        or else not Node_Valid (Ind.C2)
      then
         return;
      end if;
      Constr := Ind.C2;
      CK     := Get_Node (Constr).Constraint_Kind;
      if CK in A_Digits_Constraint | A_Delta_Constraint then
         if Node_Valid (Get_Node (Constr).C2) then
            Constr := Get_Node (Constr).C2;
            CK     := Get_Node (Constr).Constraint_Kind;
         else
            return;
         end if;
      end if;

      if CK in A_Simple_Expression_Range | A_Range_Attribute_Reference then
         declare
            DTI : constant Type_Info := Get_Type_Info (Ctx, Sub_Ind);
         begin
            if DTI.Kind = TK_Scalar then
               declare
                  Par_T  : constant Node_Id :=
                    (if Node_Valid (Des_T) then Des_T else Resolve_Type_Mark_Local (Ind.C1));
                  PTy    : constant String  := Elem_Storage_Pir_Type (Ctx, DTI);
                  Is_Uns : constant Boolean := DTI.Is_Unsigned or else DTI.Is_Modular;
                  Lo_P   : Unbounded_String;
                  Hi_P   : Unbounded_String;
               begin
                  if DTI.Is_Float then
                     if CK = A_Simple_Expression_Range then
                        declare
                           Rng : constant Node_Rec := Get_Node (Constr);
                           LV  : constant Expr_Val := Emit_Expr (Ctx, Rng.C1, Par_T);
                           HV  : constant Expr_Val := Emit_Expr (Ctx, Rng.C2, Par_T);
                        begin
                           Lo_P := To_Unbounded_String
                             (Emit_Typed_Scalar_Convert
                                (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type),
                                 Par_T, PTy, Check_Range => False));
                           Hi_P := To_Unbounded_String
                             (Emit_Typed_Scalar_Convert
                                (Ctx, To_String (HV.Reg), HV.Ada_Type, To_String (HV.Pir_Type),
                                 Par_T, PTy, Check_Range => False));
                           Emit_Float_Range_Compat_Check (Ctx, Par_T, To_String (Lo_P), To_String (Hi_P), PTy);
                           Save_Dyn_Subtype_Bounds
                             (Ctx, Sub_Ind, Nil_Node_Id, Lo_P, Hi_P, PTy, DTI.Align,
                              Is_Global, Export_All, Is_Subtype => False, Sym_Hint => Sym_Hint);
                        end;
                     end if;
                  else
                     declare
                        RTy  : Unbounded_String;
                        Lo_R : Unbounded_String;
                        Hi_R : Unbounded_String;
                     begin
                        Emit_Discrete_Range (Ctx, Constr, RTy, Lo_R, Hi_R);
                        if Length (Lo_R) > 0 and then Length (Hi_R) > 0 then
                           Lo_P := To_Unbounded_String
                             (if To_String (RTy) = PTy then To_String (Lo_R)
                              else Emit_Int_Convert (Ctx, To_String (Lo_R), To_String (RTy), PTy, Is_Uns));
                           Hi_P := To_Unbounded_String
                             (if To_String (RTy) = PTy then To_String (Hi_R)
                              else Emit_Int_Convert (Ctx, To_String (Hi_R), To_String (RTy), PTy, Is_Uns));
                           Emit_Range_Compat_Check (Ctx, Par_T, To_String (Lo_P), To_String (Hi_P), PTy, Is_Uns);
                           Save_Dyn_Subtype_Bounds
                             (Ctx, Sub_Ind, Nil_Node_Id, Lo_P, Hi_P, PTy, DTI.Align,
                              Is_Global, Export_All, Is_Subtype => False, Sym_Hint => Sym_Hint);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;

      elsif CK = An_Index_Constraint then
         declare
            CR : constant Node_Rec := Get_Node (Constr);
            ND : constant Natural  := Natural'Min (Max_Array_Dims, List_Length (CR.L1));
         begin
            for D in 1 .. ND loop
               declare
                  Rng_N   : constant Node_Id := List_Item (CR.L1, D);
                  Idx_T   : constant Node_Id :=
                    (if Node_Valid (Des_T) then Array_Index_Type (Des_T, D) else Nil_Node_Id);
                  Idx_Uns : constant Boolean :=
                    (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                     and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                  RPir    : Unbounded_String;
                  RLo     : Unbounded_String;
                  RHi     : Unbounded_String;
               begin
                  Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                  if Length (RLo) > 0 and then Length (RHi) > 0 then
                     if Node_Valid (Idx_T) then
                        Emit_Range_Compat_Check
                          (Ctx, Idx_T, To_String (RLo), To_String (RHi), To_String (RPir), Idx_Uns);
                     end if;
                     declare
                        Has_Rep : constant Boolean :=
                          (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                        Eff_Lo  : constant String :=
                          (if Has_Rep then Emit_Enum_Rep_To_Pos (Ctx, To_String (RLo), To_String (RPir), Idx_T)
                           else To_String (RLo));
                        Eff_Hi  : constant String :=
                          (if Has_Rep then Emit_Enum_Rep_To_Pos (Ctx, To_String (RHi), To_String (RPir), Idx_T)
                           else To_String (RHi));
                        Lo64 : constant Unbounded_String :=
                          To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Eff_Lo, To_String (RPir), Idx_Uns));
                        Hi64 : constant Unbounded_String :=
                          To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Eff_Hi, To_String (RPir), Idx_Uns));
                     begin
                        Save_Dyn_Subtype_Bounds
                          (Ctx, Rng_N, Nil_Node_Id, Lo64, Hi64, "i64", 8,
                           Is_Global, Export_All, Is_Subtype => False, Sym_Hint => Sym_Hint);
                     end;
                  end if;
               end;
            end loop;
         end;

      elsif CK = A_Discriminant_Constraint then
         declare
            CR         : constant Node_Rec := Get_Node (Constr);
            Full_R     : constant Node_Id  := (if Node_Valid (Des_T) then Full_Type_Decl (Des_T) else Nil_Node_Id);
            Disc_Defs  : Node_Vecs.Vector;
            Disc_Types : Node_Vecs.Vector;
            Probe_R    : Node_Id := Full_R;
         begin
            for Step in 1 .. 16 loop
               exit when not Node_Valid (Probe_R);
               declare
                  PR : constant Node_Rec := Get_Node (Probe_R);
               begin
                  if Node_Valid (PR.C1) and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part then
                     declare
                        DList : constant List_Slice := Get_Node (PR.C1).L1;
                     begin
                        for DI in 1 .. List_Length (DList) loop
                           declare
                              DS : constant Node_Id  := List_Item (DList, DI);
                              DR : constant Node_Rec := Get_Node (DS);
                              DT : constant Node_Id  := Resolve_Type_Mark_Local (DR.C1);
                           begin
                              for NI in 1 .. List_Length (DR.L1) loop
                                 Disc_Defs.Append (List_Item (DR.L1, NI));
                                 Disc_Types.Append (DT);
                              end loop;
                           end;
                        end loop;
                     end;
                     exit;
                  elsif Node_Valid (PR.C2)
                    and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
                    and then Get_Node (PR.C2).Type_Kind in
                      A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                    and then Node_Valid (Get_Node (PR.C2).C1)
                  then
                     declare
                        P_Next : constant Node_Id := Full_Type_Decl (Resolve_Type_Mark_Local (Get_Node (PR.C2).C1));
                     begin
                        exit when not Node_Valid (P_Next) or else P_Next = Probe_R;
                        Probe_R := P_Next;
                     end;
                  else
                     exit;
                  end if;
               end;
            end loop;

            for K in 1 .. List_Length (CR.L1) loop
               declare
                  Assoc_N : constant Node_Id  := List_Item (CR.L1, K);
                  AR      : constant Node_Rec := Get_Node (Assoc_N);
                  Expr_N  : constant Node_Id  :=
                    (if AR.Elem_Kind = An_Association then AR.C2 else Assoc_N);
                  D_Idx   : Natural := 0;
               begin
                  if AR.Elem_Kind = An_Association
                    and then (List_Length (AR.L1) >= 1 or else Node_Valid (AR.C1))
                  then
                     declare
                        Sel_N : constant Node_Id :=
                          (if List_Length (AR.L1) >= 1 then List_Item (AR.L1, 1) else AR.C1);
                        Want  : constant String := To_Lower (Name_Text (Get_Node (Sel_N).Name));
                     begin
                        for DI in 1 .. Natural (Disc_Defs.Length) loop
                           if To_Lower (Name_Text (Get_Node (Disc_Defs.Element (DI)).Name)) = Want then
                              D_Idx := DI;
                              exit;
                           end if;
                        end loop;
                     end;
                  elsif K <= Natural (Disc_Defs.Length) then
                     D_Idx := K;
                  end if;

                  declare
                     D_Type : constant Node_Id  :=
                       (if D_Idx > 0 then Disc_Types.Element (D_Idx) else Nil_Node_Id);
                     EV     : constant Expr_Val := Emit_Expr (Ctx, Expr_N, D_Type);
                     DTI    : constant Type_Info :=
                       (if Node_Valid (D_Type) then Get_Type_Info (Ctx, D_Type) else Get_Type_Info (Ctx, EV.Ada_Type));
                     Val64  : Unbounded_String;
                  begin
                     if Node_Valid (D_Type) and then DTI.Kind = TK_Scalar then
                        declare
                           SP : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                           CV : constant String := Emit_Typed_Scalar_Convert
                             (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                              D_Type, SP, Check_Range => Ctx.Enable_Checks);
                        begin
                           Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, CV, SP, DTI.Is_Unsigned));
                        end;
                     else
                        Val64 := To_Unbounded_String
                          (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), DTI.Is_Unsigned));
                     end if;
                     Save_Dyn_Subtype_Bounds
                       (Ctx, Assoc_N, Nil_Node_Id, Val64, Val64, "i64", 8,
                        Is_Global, Export_All, Is_Subtype => False, Sym_Hint => Sym_Hint);
                  end;
               end;
            end loop;
         end;
      end if;
   end Elaborate_Access_Constraint_Bounds;

   -- RM 3.6(11), 3.3.1(16): Elaborate component subtype indication of a
   -- constrained or unconstrained array definition (checks compatibility against
   -- component subtype mark and freezes any dynamic component constraints).
   procedure Elab_Array_Comp_Subtype
     (Ctx        : in out A95_CG_State.Context;
      Arr_Def    : Node_Id;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Sym_Hint   : Node_Id)
   is
   begin
      if Is_Terminated (Ctx.E) or else not Node_Valid (Arr_Def) then
         return;
      end if;
      if Get_Node (Arr_Def).Elem_Kind = A_Definition
        and then Get_Node (Arr_Def).Def_Kind = A_Type_Definition
        and then Get_Node (Arr_Def).Type_Kind in
          A_Constrained_Array_Definition | An_Unconstrained_Array_Definition
        and then Node_Valid (Get_Node (Arr_Def).C1)
      then
         declare
            CDef_N  : constant Node_Id := Get_Node (Arr_Def).C1;
            Sub_Ind : constant Node_Id :=
              (if Get_Node (CDef_N).Elem_Kind = A_Definition
                 and then Get_Node (CDef_N).Def_Kind = A_Component_Definition
               then Get_Node (CDef_N).C1
               else CDef_N);
         begin
            if Node_Valid (Sub_Ind)
              and then Get_Node (Sub_Ind).Elem_Kind = A_Definition
              and then Get_Node (Sub_Ind).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Sub_Ind).C2)
            then
               declare
                  Mark_T : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Sub_Ind).C1);
                  Des_T  : constant Node_Id :=
                    (if Node_Valid (Mark_T) and then Is_Access (Mark_T)
                     then Designated_Type (Mark_T)
                     else Mark_T);
               begin
                  Elaborate_Access_Constraint_Bounds
                    (Ctx, Sub_Ind, Des_T, Is_Global, Export_All, Sym_Hint => Sym_Hint);
               end;
            end if;
         end;
      end if;
   end Elab_Array_Comp_Subtype;

   function Strip_At (S : String) return String is
   begin
      if S'Length > 0 and then S (S'First) = '@' then
         return S (S'First + 1 .. S'Last);
      end if;
      return S;
   end Strip_At;

   function Subp_Elab_Flag_Sym (SI : Subp_Info) return String is
     ("@__ada_elabd_subp_" & Strip_At (To_String (SI.Pir_Name)));

   function Gen_Elab_Flag_Sym (Ctx : A95_CG_State.Context; Gen_Spec : Node_Id) return String is
     ("@__ada_elabd_gen_" & Strip_At (Mangle_Name (Ctx, Gen_Spec, "g")));

   function Sanitize_Ident (S : String) return String is
      Res : String := To_Lower (S);
   begin
      for I in Res'Range loop
         if not (Res (I) in 'a' .. 'z' | '0' .. '9' | '_') then
            Res (I) := '_';
         end if;
      end loop;
      return Res;
   end Sanitize_Ident;

   function Subunit_San_Name (Stub : Node_Id) return String is
      Chain : Node_Vecs.Vector;
      Cur   : Node_Id := Stub;
      U     : constant Unit_Id := Get_Node (Stub).Unit;
      Res   : Unbounded_String;
   begin
      if Unit_Valid (U) then
         Res := To_Unbounded_String (Sanitize_Ident (To_String (Get_Unit (U).Full_Name)));
      end if;
      while Node_Valid (Cur) loop
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if Unit_Valid (U) and then Cur = Get_Unit (U).Unit_Decl then
               exit;
            end if;
            if R.Elem_Kind = A_Declaration then
               declare
                  DN : constant Node_Id := First_Def_Name (Cur);
               begin
                  if Node_Valid (DN) then
                     Chain.Append (DN);
                  end if;
               end;
            end if;
            Cur := R.Parent;
         end;
      end loop;
      for I in reverse 1 .. Natural (Chain.Length) loop
         declare
            Nm : constant String := Sanitize_Ident (Name_Text (Get_Node (Chain.Element (I)).Name));
         begin
            if Length (Res) > 0 then
               Append (Res, "_" & Nm);
            else
               Res := To_Unbounded_String (Nm);
            end if;
         end;
      end loop;
      return To_String (Res);
   end Subunit_San_Name;

   procedure Emit_Dyn_Array_Elem_Init_Loop
     (Ctx       : in out A95_CG_State.Context;
      Dst_Ptr   : String;
      Src_Ptr   : String;
      Tot_Elems : String;
      Elem_Type : Node_Id;
      Elem_Sz   : Natural;
      Elem_Aln  : Natural;
      Has_Src   : Boolean)
   is
      Idx_A  : constant String := Next_Reg (Ctx.E, "dai");
      Has_E  : constant String := Next_Reg (Ctx.E, "dae");
      L_Loop : constant String := Next_Label (Ctx.E, "dalp");
      L_Body : constant String := Next_Label (Ctx.E, "dabd");
      L_Done : constant String := Next_Label (Ctx.E, "dadn");
      Cur_I  : constant String := Next_Reg (Ctx.E, "dac");
      Cont   : constant String := Next_Reg (Ctx.E, "dag");
      Off    : constant String := Next_Reg (Ctx.E, "dao");
      DP     : constant String := Next_Reg (Ctx.E, "dadp");
      Nxt_I  : constant String := Next_Reg (Ctx.E, "dan");
   begin
      Emit_Entry_Alloca (Ctx.E, Idx_A & " = alloca i64, align 8");
      Emit_Inst (Ctx.E, Has_E & " = cmp_gt_s.i64 " & Tot_Elems & ", 0");
      Emit_Term (Ctx.E, "br " & Has_E & ", " & L_Loop & ", " & L_Done);

      Emit_Label (Ctx.E, L_Loop);
      Emit_Inst (Ctx.E, "store.i64 0, " & Idx_A & ", align 8");
      Emit_Term (Ctx.E, "jmp " & L_Body);

      Emit_Label (Ctx.E, L_Body);
      Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & Idx_A & ", align 8");
      Emit_Inst (Ctx.E, Off & " = mul.i64 " & Cur_I & ", " & Img (Natural'Max (1, Elem_Sz)));
      Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & Dst_Ptr & ", " & Off);

      if Has_Src then
         declare
            SP     : constant String := Next_Reg (Ctx.E, "dasp");
            Src_EV : Expr_Val;
         begin
            Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & Src_Ptr & ", " & Off);
            Src_EV.Kind     := EK_Addr;
            Src_EV.Reg      := To_Unbounded_String (SP);
            Src_EV.Pir_Type := To_Unbounded_String ("ptr");
            Src_EV.Ada_Type := Elem_Type;
            Src_EV.Align    := Elem_Aln;
            A95_CG_Expr.Composite.Emit_Copy_Composite
              (Ctx, DP, Src_EV, Elem_Type, Is_Assign => False, Register_Fin => True);
         end;
      else
         A95_CG_Expr.Composite.Emit_Default_Init (Ctx, DP, Elem_Type, Activate_Tasks => False);
      end if;

      Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
      Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & Idx_A & ", align 8");
      Emit_Inst (Ctx.E, Cont & " = cmp_lt_s.i64 " & Nxt_I & ", " & Tot_Elems);
      Emit_Term (Ctx.E, "br " & Cont & ", " & L_Body & ", " & L_Done);

      Emit_Label (Ctx.E, L_Done);
   end Emit_Dyn_Array_Elem_Init_Loop;

   -- Emit a thin forwarding wrapper function for renaming-as-body or renaming of
   -- predefined operators, attributes, and enumeration literals (RM 8.5.4).
   procedure Emit_Subp_Renaming_Wrapper
     (Ctx        : in out A95_CG_State.Context;
      Decl       : Node_Id;
      Spec_D     : Node_Id;
      Export_All : Boolean)
   is
      Rec      : constant Node_Rec := Get_Node (Decl);
      Is_Func  : constant Boolean := Rec.Decl_Kind = A_Function_Renaming_Declaration;
      Ret_T    : constant Node_Id :=
        (if Is_Func and then Node_Valid (Rec.C1) then
           (if Node_Valid (Get_Node (Rec.C1).Sem_Type) then Get_Node (Rec.C1).Sem_Type
            elsif Node_Valid (Get_Node (Rec.C1).Sem_Def) then Decl_Of_Def_Name (Get_Node (Rec.C1).Sem_Def)
            else Nil_Node_Id)
         else Nil_Node_Id);
      Target_E : constant Node_Id := Rec.C2;
      TR       : constant Node_Rec := Get_Node (Target_E);
      Args_V   : Node_Vecs.Vector;
      Assocs_V : Node_Vecs.Vector;
      Body_N   : Node_Id;
      Stmt_N   : Node_Id;
      Call_E   : Node_Id;
      Is_Enum  : Boolean := False;

      function Alloc_Node (R : Node_Rec) return Node_Id is
         N  : constant Node_Id := New_Node (R.Unit, R.Elem_Kind);
         NR : Node_Rec := R;
      begin
         NR.Id := N;
         Set_Node (N, NR);
         return N;
      end Alloc_Node;
   begin
      -- Check if Target_E is an enumeration literal
      if Node_Valid (TR.Sem_Def) and then Get_Node (TR.Sem_Def).Def_Name_Kind = A_Defining_Enumeration_Literal then
         Is_Enum := True;
      elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2)
        and then Node_Valid (Get_Node (TR.C2).Sem_Def)
        and then Get_Node (Get_Node (TR.C2).Sem_Def).Def_Name_Kind = A_Defining_Enumeration_Literal
      then
         Is_Enum := True;
      end if;

      -- Build synthetic argument identifier references to Decl's formal parameters
      for I in 1 .. List_Length (Rec.L2) loop
         declare
            PS  : constant Node_Id := List_Item (Rec.L2, I);
            PSR : constant Node_Rec := Get_Node (PS);
         begin
            for J in 1 .. List_Length (PSR.L1) loop
               declare
                  PDN : constant Node_Id := List_Item (PSR.L1, J);
                  PT  : Node_Id := Get_Node (PDN).Sem_Type;
                  IdR : Node_Rec;
                  IdN : Node_Id;
                  AsR : Node_Rec;
                  AsN : Node_Id;
               begin
                  if not Node_Valid (PT) then
                     PT := PSR.Sem_Type;
                  end if;
                  IdR.Elem_Kind := An_Expression;
                  IdR.Expr_Kind := An_Identifier;
                  IdR.Name      := Get_Node (PDN).Name;
                  IdR.Sem_Def   := PDN;
                  IdR.Sem_Type  := PT;
                  IdR.Unit      := Rec.Unit;
                  IdN := Alloc_Node (IdR);
                  Args_V.Append (IdN);

                  AsR.Elem_Kind  := An_Association;
                  AsR.Assoc_Kind := A_Parameter_Association;
                  AsR.C2         := IdN;
                  AsR.Unit       := Rec.Unit;
                  AsN := Alloc_Node (AsR);
                  Assocs_V.Append (AsN);
               end;
            end loop;
         end;
      end loop;

      if Is_Func then
         if Is_Enum then
            Call_E := Target_E;
         elsif TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Attribute_Reference then
            -- RM 8.5.4(7): renamed attribute function returns the attribute's base subtype,
            -- ignoring any narrower subtype mark written on the renaming declaration.
            declare
               AR         : Node_Rec := TR;
               Attr_Ret_T : Node_Id := Base_Type_Decl (Ret_T);
            begin
               if not Node_Valid (Attr_Ret_T) then
                  Attr_Ret_T := Ret_T;
               end if;
               AR.L1       := Make_List (Args_V);
               AR.Sem_Type := Attr_Ret_T;
               Call_E      := Alloc_Node (AR);
            end;
         else
            declare
               CR : Node_Rec;
            begin
               CR.Elem_Kind      := An_Expression;
               CR.Expr_Kind      := A_Function_Call;
               CR.C1             := Target_E;
               CR.L1             := Make_List (Assocs_V);
               CR.Is_Prefix_Call := True;
               CR.Sem_Type       := Ret_T;
               CR.Unit           := Rec.Unit;
               Call_E := Alloc_Node (CR);
            end;
         end if;

         declare
            RR : Node_Rec;
         begin
            RR.Elem_Kind := A_Statement;
            RR.Stmt_Kind := A_Return_Statement;
            RR.C1        := Call_E;
            RR.Unit      := Rec.Unit;
            Stmt_N := Alloc_Node (RR);
         end;
      else
         declare
            PR : Node_Rec;
         begin
            PR.Elem_Kind := A_Statement;
            PR.Stmt_Kind := A_Procedure_Call_Statement;
            PR.C1        := Target_E;
            PR.L1        := (if TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Attribute_Reference
                             then Make_List (Args_V) else Make_List (Assocs_V));
            PR.Unit      := Rec.Unit;
            Stmt_N := Alloc_Node (PR);
         end;
      end if;

      declare
         BR : Node_Rec;
      begin
         BR.Elem_Kind := A_Declaration;
         BR.Decl_Kind := (if Is_Func then A_Function_Body_Declaration else A_Procedure_Body_Declaration);
         BR.L1        := Rec.L1;
         BR.L2        := Rec.L2;
         if Is_Func and then TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Attribute_Reference
           and then Node_Valid (Ret_T)
         then
            declare
               Base_RT : constant Node_Id := Base_Type_Decl (Ret_T);
               RM      : Node_Rec;
            begin
               if Node_Valid (Base_RT) and then Base_RT /= Ret_T then
                  RM.Elem_Kind := An_Expression;
                  RM.Expr_Kind := An_Identifier;
                  RM.Sem_Type  := Base_RT;
                  RM.Sem_Decl  := Base_RT;
                  RM.Unit      := Rec.Unit;
                  BR.C1        := Alloc_Node (RM);
               else
                  BR.C1 := Rec.C1;
               end if;
            end;
         else
            BR.C1 := Rec.C1;
         end if;
         BR.L4        := Make_List_1 (Stmt_N);
         BR.Parent    := Rec.Parent;
         BR.Unit      := Rec.Unit;
         if Node_Valid (Spec_D) then
            BR.Sem_Decl := Spec_D;
         end if;
         Body_N := Alloc_Node (BR);
      end;

      A95_CG_Stmt.Emit_Subprogram_Body (Ctx, Body_N, Is_Exported => Export_All);

      declare
         Wrap_Info : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Body_N);
         DN        : constant Node_Id := First_Def_Name (Decl);
      begin
         Ctx.Subps.Include (Decl, Wrap_Info);
         if Node_Valid (DN) then
            Ctx.Subps.Include (DN, Wrap_Info);
         end if;
         if Node_Valid (Spec_D) and then Length (Wrap_Info.Elab_Flag) > 0
           and then not Is_Terminated (Ctx.E)
         then
            declare
               FA : constant String := Next_Reg (Ctx.E, "abfa");
            begin
               Emit_Inst (Ctx.E, FA & " = addr " & To_String (Wrap_Info.Elab_Flag));
               Emit_Inst (Ctx.E, "store.i8 1, " & FA & ", align 1");
            end;
         end if;
      end;
   end Emit_Subp_Renaming_Wrapper;

   function Zero_Literal_For (Pir_Ty : String) return String is
   begin
      if Pir_Ty = "ptr" then
         return "null";
      elsif Pir_Ty = "f32" or else Pir_Ty = "f64" then
         return "0.0";
      else
         return "0";
      end if;
   end Zero_Literal_For;

   function Is_Imported_Subp (Ctx : A95_CG_State.Context; Decl : Node_Id) return Boolean is
      DN : constant Node_Id := First_Def_Name (Decl);
   begin
      if Has_Sem (Decl) and then Get_Sem (Ctx.Sem.all, Decl).Is_Imported then
         return True;
      end if;
      if Node_Valid (DN) and then Has_Sem (DN) and then Get_Sem (Ctx.Sem.all, DN).Is_Imported then
         return True;
      end if;
      return False;
   end Is_Imported_Subp;

   function Link_Prefix (Export_All : Boolean) return String is
     (if Export_All then "export " else "");

   -- =========================================================================
   -- Pre_Register_Decls
   -- =========================================================================

   procedure Pre_Register_Decls
     (Ctx        : in out A95_CG_State.Context;
      Items      : List_Slice;
      Parent_Sub : Node_Id;
      Export_All : Boolean)
   is
      procedure Pre_Reg_One (Decl : Node_Id) is
         Rec : Node_Rec;
      begin
         if not Node_Valid (Decl) then
            return;
         end if;
         Rec := Get_Node (Decl);
         if Rec.Elem_Kind /= A_Declaration then
            return;
         end if;

         case Rec.Decl_Kind is
            when A_Procedure_Declaration
               | A_Function_Declaration
               | A_Procedure_Body_Declaration
               | A_Function_Body_Declaration
            =>
               if Rec.Decl_Kind in A_Procedure_Body_Declaration | A_Function_Body_Declaration
                 and then Node_Valid (Rec.Sem_Decl)
                 and then Get_Node (Rec.Sem_Decl).Decl_Kind in
                   A_Generic_Procedure_Declaration | A_Generic_Function_Declaration
               then
                  return;
               end if;
               declare
                  SI : Subp_Info := Resolve_Or_Register_Subp (Ctx, Decl);
               begin
                  if Node_Valid (Parent_Sub) and then not Node_Valid (SI.Parent_Subp) then
                     SI.Parent_Subp := Parent_Sub;
                     SI.Needs_SL    := not SI.Is_C_Import and then not SI.Is_C_Export;
                     Ctx.Subps.Include (Decl, SI);
                     declare
                        DN : constant Node_Id := First_Def_Name (Decl);
                     begin
                        if Node_Valid (DN) then
                           Ctx.Subps.Include (DN, SI);
                        end if;
                     end;
                     if Node_Valid (SI.Decl_Node) and then SI.Decl_Node /= Decl then
                        Ctx.Subps.Include (SI.Decl_Node, SI);
                        declare
                           SDN : constant Node_Id := First_Def_Name (SI.Decl_Node);
                        begin
                           if Node_Valid (SDN) then
                              Ctx.Subps.Include (SDN, SI);
                           end if;
                        end;
                     end if;
                  end if;
                  if Is_Imported_Subp (Ctx, Decl) then
                     Ensure_Extern_Subp (Ctx, SI);
                  end if;
               end;

            when A_Task_Type_Declaration | A_Single_Task_Declaration =>
               if not Ctx.Tasks.Contains (Decl) then
                  A95_CG_Stmt.Conc.Register_Task_Spec (Ctx, Decl, Parent_Sub);
               end if;

            when A_Protected_Type_Declaration | A_Single_Protected_Declaration =>
               A95_CG_Stmt.Conc.Register_Protected_Spec (Ctx, Decl);

            when An_Exception_Declaration =>
               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     DN  : constant Node_Id := List_Item (Rec.L1, I);
                     Tag : constant String := Get_Exc_Tag (Ctx, DN);
                     pragma Unreferenced (Tag);
                  begin
                     null;
                  end;
               end loop;

            when A_Package_Declaration =>
               Pre_Register_Decls (Ctx, Rec.L2, Parent_Sub, Export_All);
               Pre_Register_Decls (Ctx, Rec.L3, Parent_Sub, Export_All);

            when A_Package_Body_Declaration =>
               if not (Node_Valid (Rec.Sem_Decl)
                       and then Get_Node (Rec.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration)
               then
                  Pre_Register_Decls (Ctx, Rec.L2, Parent_Sub, Export_All);
               end if;

            when A_Package_Body_Stub
               | A_Procedure_Body_Stub
               | A_Function_Body_Stub
               | A_Task_Body_Stub
               | A_Protected_Body_Stub
            =>
               if Ctx.Sem /= null and then Ctx.Sem.Subunit_Map.Contains (Decl) then
                  Pre_Reg_One (Ctx.Sem.Subunit_Map.Element (Decl));
               end if;

            when A_Package_Instantiation
               | A_Procedure_Instantiation
               | A_Function_Instantiation
            =>
               if Node_Valid (Rec.Sem_Decl) then
                  Pre_Reg_One (Rec.Sem_Decl);
               end if;
               if Node_Valid (Rec.Sem_Body) then
                  Pre_Reg_One (Rec.Sem_Body);
               end if;

            when others =>
               null;
         end case;
      end Pre_Reg_One;
   begin
      for I in 1 .. List_Length (Items) loop
         Pre_Reg_One (List_Item (Items, I));
      end loop;
   end Pre_Register_Decls;

   -- =========================================================================
   -- Object Declaration Emission
   -- =========================================================================

   procedure Emit_Object_Decl
     (Ctx        : in out A95_CG_State.Context;
      Decl       : Node_Id;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Rec       : constant Node_Rec := Get_Node (Decl);
      Init_Expr : constant Node_Id := Rec.C2;
      Has_Init  : constant Boolean := Node_Valid (Init_Expr);
      Empty_S   : Str_Array;
   begin
      -- Emit each defining identifier in the declaration (RM 3.3.1: elaborate in order)
      for I in 1 .. List_Length (Rec.L1) loop
         declare
            DN       : constant Node_Id := List_Item (Rec.L1, I);
            Raw_Type : constant Node_Id := Resolve_Obj_Type (Decl, DN);
            Obj_Type : Node_Id := Raw_Type;
            TI       : constant Type_Info := Get_Type_Info (Ctx, Raw_Type);
            Al       : constant Natural := Natural'Max (1, TI.Align);
            OSI      : constant Sem_Info_Rec := Get_Obj_Sem_Info (Ctx, Decl, DN);
            Eff_LPfx : constant String :=
              (if Export_All or else OSI.Is_Exported then "export " else "");
            VI       : Var_Info;
            Handled  : Boolean := False;
         begin
            -- For multi-identifier constrained scalar or access declarations
            -- (`S1, S2 : Integer range Lo .. Hi;`, `A, B : Arr_Ptr (1 .. Next);`),
            -- give each identifier after the first a distinct subtype indication node so each keeps
            -- its own frozen constraint values in Ctx.Dyn_Sub_Lo / Ctx.Dyn_Sub_Hi (RM 3.3.1(7)).
            if I > 1 and then TI.Kind = TK_Scalar and then Node_Valid (Obj_Type)
              and then Get_Node (Obj_Type).Elem_Kind = A_Definition
              and then Get_Node (Obj_Type).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Obj_Type).C2)
            then
               declare
                  CK : constant Constraint_Kinds := Get_Node (Get_Node (Obj_Type).C2).Constraint_Kind;
               begin
                  if CK in A_Simple_Expression_Range | A_Range_Attribute_Reference then
                     declare
                        Cln_Map : Node_Node_Maps.Map;
                     begin
                        Obj_Type := Clone_Subtree (Obj_Type, Get_Node (Decl).Unit, Decl, Cln_Map, Mark_Inst => False);
                     end;
                  elsif CK in An_Index_Constraint | A_Discriminant_Constraint then
                     declare
                        Acc_Base : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Obj_Type).C1);
                     begin
                        if Node_Valid (Acc_Base) and then Is_Access (Acc_Base) then
                           declare
                              Cln_Map : Node_Node_Maps.Map;
                           begin
                              Obj_Type := Clone_Subtree (Obj_Type, Get_Node (Decl).Unit, Decl, Cln_Map, Mark_Inst => False);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;

            VI.Ada_Type    := Obj_Type;
            VI.Align       := Al;
            VI.Owner_Subp  := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);
            VI.Is_Volatile := Rec.Is_Volatile or else Get_Node (DN).Is_Volatile;
            VI.Is_Atomic   := Rec.Is_Atomic or else Get_Node (DN).Is_Atomic;

            -- Determine constrainedness for discriminated records (RM 3.7.2(3), 3.10(9))
            if Rec.Decl_Kind = A_Constant_Declaration
              or else (Rec.Is_Aliased and then TI.Kind = TK_Record)
              or else not Is_Unconstrained_With_Derived (Obj_Type)
              or else (Node_Valid (Obj_Type)
                       and then Get_Node (Obj_Type).Elem_Kind = A_Definition
                       and then Get_Node (Obj_Type).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (Obj_Type).C2)
                       and then Get_Node (Get_Node (Obj_Type).C2).Constraint_Kind = A_Discriminant_Constraint)
            then
               VI.Is_Constrained := True;
            end if;

            -- Elaborate inline scalar range constraint (e.g. `I : Integer range 0 .. 1 := 1;` or float range)
            if TI.Kind = TK_Scalar and then not Is_Terminated (Ctx.E)
              and then Node_Valid (Obj_Type)
              and then Get_Node (Obj_Type).Elem_Kind = A_Definition
              and then Get_Node (Obj_Type).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Obj_Type).C2)
              and then Get_Node (Get_Node (Obj_Type).C2).Constraint_Kind in
                A_Simple_Expression_Range | A_Range_Attribute_Reference
            then
               declare
                  Ind    : constant Node_Rec := Get_Node (Obj_Type);
                  Par_T  : Node_Id := Nil_Node_Id;
                  PTy    : constant String := Elem_Storage_Pir_Type (Ctx, TI);
                  Is_Uns : constant Boolean := TI.Is_Unsigned or else TI.Is_Modular;
                  Lo_P   : Unbounded_String;
                  Hi_P   : Unbounded_String;
               begin
                  if Node_Valid (Ind.C1) then
                     if Node_Valid (Get_Node (Ind.C1).Sem_Type) then
                        Par_T := Get_Node (Ind.C1).Sem_Type;
                     elsif Node_Valid (Get_Node (Ind.C1).Sem_Def) then
                        Par_T := Decl_Of_Def_Name (Get_Node (Ind.C1).Sem_Def);
                     end if;
                  end if;
                  if TI.Is_Float then
                     if Get_Node (Ind.C2).Constraint_Kind = A_Simple_Expression_Range then
                        declare
                           Rng : constant Node_Rec := Get_Node (Ind.C2);
                           LV  : constant Expr_Val := Emit_Expr (Ctx, Rng.C1, Par_T);
                           HV  : constant Expr_Val := Emit_Expr (Ctx, Rng.C2, Par_T);
                        begin
                           Lo_P := To_Unbounded_String
                             (Emit_Typed_Scalar_Convert (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type),
                                Par_T, PTy, Check_Range => False));
                           Hi_P := To_Unbounded_String
                             (Emit_Typed_Scalar_Convert (Ctx, To_String (HV.Reg), HV.Ada_Type, To_String (HV.Pir_Type),
                                Par_T, PTy, Check_Range => False));
                           Emit_Float_Range_Compat_Check (Ctx, Par_T, To_String (Lo_P), To_String (Hi_P), PTy);
                           Save_Dyn_Subtype_Bounds
                             (Ctx, Obj_Type, DN, Lo_P, Hi_P, PTy, TI.Align, Is_Global, Export_All, Is_Subtype => False);
                        end;
                     end if;
                  else
                     declare
                        RTy  : Unbounded_String;
                        Lo_R : Unbounded_String;
                        Hi_R : Unbounded_String;
                     begin
                        Emit_Discrete_Range (Ctx, Ind.C2, RTy, Lo_R, Hi_R);
                        Lo_P := To_Unbounded_String
                          (if To_String (RTy) = PTy then To_String (Lo_R)
                           else Emit_Int_Convert (Ctx, To_String (Lo_R), To_String (RTy), PTy, Is_Uns));
                        Hi_P := To_Unbounded_String
                          (if To_String (RTy) = PTy then To_String (Hi_R)
                           else Emit_Int_Convert (Ctx, To_String (Hi_R), To_String (RTy), PTy, Is_Uns));
                        Emit_Range_Compat_Check (Ctx, Par_T, To_String (Lo_P), To_String (Hi_P), PTy, Is_Uns);
                        Save_Dyn_Subtype_Bounds
                          (Ctx, Obj_Type, DN, Lo_P, Hi_P, PTy, TI.Align, Is_Global, Export_All, Is_Subtype => False);
                     end;
                  end if;
               end;
            end if;

            -- Elaborate inline constrained access object declaration (e.g. `PR : Rec_Ptr (M);`, `PA : Arr_Ptr (1 .. M);`)
            if TI.Kind = TK_Scalar and then not Is_Terminated (Ctx.E)
              and then Node_Valid (Obj_Type)
              and then Get_Node (Obj_Type).Elem_Kind = A_Definition
              and then Get_Node (Obj_Type).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Obj_Type).C2)
              and then Get_Node (Get_Node (Obj_Type).C2).Constraint_Kind in
                An_Index_Constraint | A_Discriminant_Constraint
            then
               declare
                  Acc_Base : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Obj_Type).C1);
               begin
                  if Node_Valid (Acc_Base) and then Is_Access (Acc_Base) then
                     Elaborate_Access_Constraint_Bounds
                       (Ctx, Obj_Type, Designated_Type (Acc_Base), Is_Global, Export_All, Sym_Hint => DN);
                  end if;
               end;
            end if;

            -- Handle `for Obj'Address use Addr_Expr;` / `for Obj use at Addr_Expr;` overlay (RM 13.3):
            -- Reserve only the pointer slot here; evaluate Addr_Expr and any Init_Expr at the clause itself
            -- (RM 13.1(22)) so later-declared targets (e.g. `Target'Address`) are already emitted in Ctx.Vars!
            if OSI.Has_Address and then Node_Valid (OSI.Address_Expr) and then not Is_Terminated (Ctx.E) then
               if Is_Global then
                  declare
                     Sym : constant String := Global_Var_Sym (Ctx, DN);
                  begin
                     Add_Global_Decl (Ctx.E, Sym, Eff_LPfx & Sym & " = global ptr = null, align 8");
                     VI.Kind     := VK_Global_Ptr;
                     VI.Pir_Name := To_Unbounded_String (Sym);
                     VI.Pir_Type := (if TI.Kind = TK_Scalar then TI.Pir_Type else To_Unbounded_String ("ptr"));
                  end;
               else
                  declare
                     Loc : constant String := Next_Reg (Ctx.E, "ladp");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                     VI.Kind     := VK_Local_Ptr;
                     VI.Pir_Name := To_Unbounded_String (Loc);
                     VI.Pir_Type := (if TI.Kind = TK_Scalar then TI.Pir_Type else To_Unbounded_String ("ptr"));
                  end;
               end if;
               Handled := True;
            elsif OSI.Is_Imported then
               -- `pragma Import` object: emit extern declaration only, NO storage definition, NO default init!
               declare
                  Sym  : constant String := Global_Var_Sym (Ctx, DN);
                  G_Ty : constant String :=
                    (if TI.Kind = TK_Scalar then Elem_Storage_Pir_Type (Ctx, TI)
                     elsif TI.Kind = TK_Unconstrained_Array
                       or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                     then Get_Arr_Desc_Type (Ctx, Natural'Max (1, TI.NDims))
                     else "[" & Img (Natural'Max (1, TI.Byte_Size)) & " x i8]");
               begin
                  Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & G_Ty);
                  VI.Kind       := VK_Global;
                  VI.Pir_Name   := To_Unbounded_String (Sym);
                  VI.Pir_Type   := (if TI.Kind = TK_Scalar then TI.Pir_Type else To_Unbounded_String ("ptr"));
                  VI.Owner_Subp := Nil_Node_Id;
                  Handled       := True;
               end;
            end if;

            if not Handled then
            case TI.Kind is
               when TK_Scalar =>
                  declare
                     PTy : constant String :=
                       (if Length (TI.Pir_Type) > 0 then To_String (TI.Pir_Type) else "i32");
                     Ptr : Unbounded_String;
                  begin
                     if Is_Global then
                        declare
                           Sym : constant String := Global_Var_Sym (Ctx, DN);
                           A_R : constant String := Next_Reg (Ctx.E, "gva");
                        begin
                           Add_Global_Decl (Ctx.E, Sym,
                             Eff_LPfx & Sym & " = global " & PTy & " = " & Zero_Literal_For (PTy) &
                             ", align " & Img (Al));
                           VI.Kind     := VK_Global;
                           VI.Pir_Name := To_Unbounded_String (Sym);
                           VI.Pir_Type := To_Unbounded_String (PTy);
                           if Has_Init and then not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                              Ptr := To_Unbounded_String (A_R);
                           end if;
                        end;
                     else
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "lv");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (Al));
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String (PTy);
                           Ptr := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if Has_Init and then not Is_Terminated (Ctx.E) then
                        declare
                           IV  : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                           Val : constant String :=
                             Emit_Typed_Scalar_Convert
                               (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type),
                                Obj_Type, PTy, Check_Range => Ctx.Enable_Checks);
                        begin
                           Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & To_String (Ptr) & ", align " & Img (Al));
                        end;
                     elsif not Is_Global and then not Is_Terminated (Ctx.E) and then PTy = "ptr" then
                        -- Default-initialize access objects to null (RM 3.10)
                        Emit_Inst (Ctx.E, "store.ptr null, " & To_String (Ptr) & ", align " & Img (Al));
                     end if;
                  end;

               when TK_Unconstrained_Array =>
                  -- Must be initialized by expression whose bounds determine the object's bounds
                  declare
                     ND   : constant Natural := Natural'Max (1, TI.NDims);
                     DTy  : constant String := Get_Arr_Desc_Type (Ctx, ND);
                     Desc : Unbounded_String;
                  begin
                     if Is_Global then
                        declare
                           DSym : constant String := Global_Var_Sym (Ctx, DN);
                           DA   : constant String := Next_Reg (Ctx.E, "gda");
                        begin
                           Add_Global_Decl (Ctx.E, DSym,
                             Eff_LPfx & DSym & " = global " & DTy & " = zeroinit, align 8");
                           VI.Kind        := VK_Dyn_Array;
                           VI.Pir_Name    := To_Unbounded_String (DSym);
                           VI.Pir_Type    := To_Unbounded_String ("ptr");
                           VI.Has_Desc    := True;
                           VI.Desc_Global := To_Unbounded_String (DSym);
                           VI.NDims       := ND;
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, DA & " = addr " & DSym);
                              Desc := To_Unbounded_String (DA);
                           end if;
                        end;
                     else
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "lad");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & DTy & ", align 8");
                           VI.Kind        := VK_Dyn_Array;
                           VI.Pir_Name    := To_Unbounded_String (Loc);
                           VI.Pir_Type    := To_Unbounded_String ("ptr");
                           VI.Has_Desc    := True;
                           VI.Desc_Global := Null_Unbounded_String;
                           VI.NDims       := ND;
                           Desc := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if Has_Init and then not Is_Terminated (Ctx.E) then
                        declare
                           IV      : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                           ETI     : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                           ESz     : constant Natural :=
                             (if TI.Comp_Stride > 0 then TI.Comp_Stride else Natural'Max (1, Elem_Storage_Size (ETI)));
                           EAl     : constant Natural := Natural'Max (1, Elem_Storage_Align (ETI));
                           Tot_El  : Unbounded_String;
                           Tot_B   : Unbounded_String;
                           Bytes_R : Unbounded_String;
                           Buf_Ptr : Unbounded_String;
                           Firsts  : Str_Array;
                           Lasts   : Str_Array;
                        begin
                           for D in 1 .. ND loop
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, IV, D, Firsts (D), Lasts (D));
                           end loop;
                           Emit_Array_Index_Compat_Check (Ctx, Obj_Type, TI, Firsts, Lasts, Is_Dyn => True);
                           A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, ESz, Tot_El, Tot_B);
                           Bytes_R := Tot_B;
                           if TI.Is_Bit_Packed then
                              declare
                                 P7 : constant String := Next_Reg (Ctx.E, "upk7");
                                 PB : constant String := Next_Reg (Ctx.E, "upkb");
                              begin
                                 Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_El) & ", 7");
                                 Emit_Inst (Ctx.E, PB & " = shr.i64 " & P7 & ", 3");
                                 Bytes_R := To_Unbounded_String (PB);
                              end;
                           end if;
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", To_String (Bytes_R), "ptr", Buf_Ptr);
                           if Has_Controlled_Parts_Local (Ctx, TI.Elem_Type) then
                              Emit_Dyn_Array_Elem_Init_Loop
                                (Ctx, To_String (Buf_Ptr), To_String (IV.Reg), To_String (Tot_El),
                                 TI.Elem_Type, ESz, EAl, Has_Src => True);
                           else
                              declare
                                 Has_B : constant String := Next_Reg (Ctx.E, "ahb");
                                 L_Cp  : constant String := Next_Label (Ctx.E, "acp");
                                 L_Dn  : constant String := Next_Label (Ctx.E, "adn");
                              begin
                                 Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Bytes_R) & ", 0");
                                 Emit_Term (Ctx.E, "br " & Has_B & ", " & L_Cp & ", " & L_Dn);
                                 Emit_Label (Ctx.E, L_Cp);
                                 Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_Ptr) & ", " & To_String (IV.Reg) &
                                   ", " & To_String (Bytes_R) & ", align " & Img (EAl));
                                 Emit_Term (Ctx.E, "jmp " & L_Dn);
                                 Emit_Label (Ctx.E, L_Dn);
                              end;
                           end if;
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                             (Ctx, To_String (Desc), To_String (Buf_Ptr), Firsts, Lasts, ND);
                           VI.First_Regs := Firsts;
                           VI.Last_Regs  := Lasts;
                        end;
                     end if;
                  end;

               when TK_Class_Wide =>
                  -- Allocate dynamically using initializer's runtime tag size (@__ada_tag_size)
                  declare
                     Slot_Ptr : Unbounded_String;
                  begin
                     if Is_Global then
                        declare
                           Sym : constant String := Global_Var_Sym (Ctx, DN);
                           A_R : constant String := Next_Reg (Ctx.E, "gcwa");
                        begin
                           Add_Global_Decl (Ctx.E, Sym, Eff_LPfx & Sym & " = global ptr = null, align 8");
                           VI.Kind     := VK_Global_Ptr;
                           VI.Pir_Name := To_Unbounded_String (Sym);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                              Slot_Ptr := To_Unbounded_String (A_R);
                           end if;
                        end;
                     else
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "lcw");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                           VI.Kind     := VK_Local_Ptr;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           Slot_Ptr := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if Has_Init and then not Is_Terminated (Ctx.E) then
                        declare
                           IV      : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                           Tag_R   : constant String := Next_Reg (Ctx.E, "cwtag");
                           Sz_R    : Unbounded_String;
                           Buf_R   : Unbounded_String;
                        begin
                           Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & To_String (IV.Reg) & ", align 8");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", Tag_R, "i64", Sz_R, Nounwind => True);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", To_String (Sz_R), "ptr", Buf_R);
                           Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_R) & ", " & To_String (IV.Reg) &
                             ", " & To_String (Sz_R) & ", align 8");
                           Emit_Inst (Ctx.E, "store.ptr " & To_String (Buf_R) & ", " & To_String (Slot_Ptr) & ", align 8");
                           if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, Obj_Type) then
                              A95_CG_Expr.Composite.Emit_Controlled_Adjust (Ctx, To_String (Buf_R), Obj_Type);
                              A95_CG_Expr.Composite.Emit_Register_Finalizer (Ctx, To_String (Buf_R), Obj_Type);
                           end if;
                        end;
                     end if;
                  end;

               when TK_Task =>
                  declare
                     Ptr : Unbounded_String;
                  begin
                     if Is_Global then
                        declare
                           Sym : constant String := Global_Var_Sym (Ctx, DN);
                           A_R : constant String := Next_Reg (Ctx.E, "gtka");
                        begin
                           Add_Global_Decl (Ctx.E, Sym, Eff_LPfx & Sym & " = global ptr = null, align 8");
                           VI.Kind     := VK_Global;
                           VI.Pir_Name := To_Unbounded_String (Sym);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                              Ptr := To_Unbounded_String (A_R);
                           end if;
                        end;
                     else
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "ltk");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           Ptr := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if not Is_Terminated (Ctx.E) then
                        declare
                           Act_Now : constant Boolean :=
                             Is_Global and then Length (Ctx.Cur_Master_Reg) = 0;
                           TH : constant String :=
                             A95_CG_Stmt.Conc.Emit_Create_Task (Ctx, Obj_Type, Activate_Now => Act_Now);
                        begin
                           Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & To_String (Ptr) & ", align 8");
                        end;
                     end if;
                  end;

               when TK_Protected =>
                  declare
                     Sz  : constant Natural := Natural'Max (16, TI.Byte_Size);
                     Ptr : Unbounded_String;
                  begin
                     if Is_Global then
                        declare
                           Sym : constant String := Global_Var_Sym (Ctx, DN);
                           A_R : constant String := Next_Reg (Ctx.E, "gpoa");
                        begin
                           Add_Global_Decl (Ctx.E, Sym,
                             Eff_LPfx & Sym & " = global [" & Img (Sz) & " x i8] = zeroinit, align 8");
                           VI.Kind     := VK_Global;
                           VI.Pir_Name := To_Unbounded_String (Sym);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                              Ptr := To_Unbounded_String (A_R);
                           end if;
                        end;
                     else
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "lpo");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca [" & Img (Sz) & " x i8], align 8");
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           Ptr := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if not Is_Terminated (Ctx.E) then
                        A95_CG_Stmt.Conc.Emit_Init_Protected (Ctx, To_String (Ptr), Obj_Type);
                     end if;
                  end;

               when TK_Record | TK_Constrained_Array | TK_Fat_Subp =>
                  if TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic then
                     declare
                        ND      : constant Natural := Natural'Max (1, TI.NDims);
                        DTy     : constant String := Get_Arr_Desc_Type (Ctx, ND);
                        Desc    : Unbounded_String;
                        ETI     : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                        ESz     : constant Natural :=
                          (if TI.Comp_Stride > 0 then TI.Comp_Stride else Natural'Max (1, Elem_Storage_Size (ETI)));
                        EAl     : constant Natural := Natural'Max (1, Elem_Storage_Align (ETI));
                        Firsts  : Str_Array;
                        Lasts   : Str_Array;
                        Tot_El  : Unbounded_String;
                        Tot_B   : Unbounded_String;
                        Bytes_R : Unbounded_String;
                        Buf_Ptr : Unbounded_String;
                        Dummy_V : Expr_Val;
                     begin
                        if Is_Global then
                           declare
                              DSym : constant String := Global_Var_Sym (Ctx, DN);
                              DA   : constant String := Next_Reg (Ctx.E, "gda");
                           begin
                              Add_Global_Decl (Ctx.E, DSym,
                                Eff_LPfx & DSym & " = global " & DTy & " = zeroinit, align 8");
                              VI.Kind        := VK_Dyn_Array;
                              VI.Pir_Name    := To_Unbounded_String (DSym);
                              VI.Pir_Type    := To_Unbounded_String ("ptr");
                              VI.Has_Desc    := True;
                              VI.Desc_Global := To_Unbounded_String (DSym);
                              VI.NDims       := ND;
                              if not Is_Terminated (Ctx.E) then
                                 Emit_Inst (Ctx.E, DA & " = addr " & DSym);
                                 Desc := To_Unbounded_String (DA);
                              end if;
                           end;
                        else
                           declare
                              Loc : constant String := Next_Reg (Ctx.E, "lad");
                           begin
                              Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & DTy & ", align 8");
                              VI.Kind        := VK_Dyn_Array;
                              VI.Pir_Name    := To_Unbounded_String (Loc);
                              VI.Pir_Type    := To_Unbounded_String ("ptr");
                              VI.Has_Desc    := True;
                              VI.Desc_Global := Null_Unbounded_String;
                              VI.NDims       := ND;
                              Desc := To_Unbounded_String (Loc);
                           end;
                        end if;

                        if not Is_Terminated (Ctx.E) then
                           Dummy_V.Ada_Type := Obj_Type;
                           Dummy_V.NDims    := ND;
                           for D in 1 .. ND loop
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy_V, D, Firsts (D), Lasts (D));
                           end loop;
                           Emit_Array_Index_Compat_Check (Ctx, Obj_Type, TI, Firsts, Lasts, Is_Dyn => True);
                           Elab_Array_Comp_Subtype (Ctx, Rec.C1, Is_Global, Export_All, DN);
                           A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, ESz, Tot_El, Tot_B);
                           Bytes_R := Tot_B;
                           if TI.Is_Bit_Packed then
                              declare
                                 P7 : constant String := Next_Reg (Ctx.E, "dpk7");
                                 PB : constant String := Next_Reg (Ctx.E, "dpkb");
                              begin
                                 Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_El) & ", 7");
                                 Emit_Inst (Ctx.E, PB & " = shr.i64 " & P7 & ", 3");
                                 Bytes_R := To_Unbounded_String (PB);
                              end;
                           end if;
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", To_String (Bytes_R), "ptr", Buf_Ptr);
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                             (Ctx, To_String (Desc), To_String (Buf_Ptr), Firsts, Lasts, ND);
                           VI.First_Regs := Firsts;
                           VI.Last_Regs  := Lasts;
                           if Has_Init then
                              declare
                                 IV : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                              begin
                                 if Ctx.Enable_Checks then
                                    declare
                                       LV : Expr_Val;
                                    begin
                                       LV.Kind       := EK_Slice;
                                       LV.Reg        := Buf_Ptr;
                                       LV.Ada_Type   := Obj_Type;
                                       LV.NDims      := ND;
                                       LV.First_Regs := Firsts;
                                       LV.Last_Regs  := Lasts;
                                       A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, LV, IV, ND);
                                    end;
                                 end if;
                                 if Has_Controlled_Parts_Local (Ctx, TI.Elem_Type) then
                                    Emit_Dyn_Array_Elem_Init_Loop
                                      (Ctx, To_String (Buf_Ptr), To_String (IV.Reg), To_String (Tot_El),
                                       TI.Elem_Type, ESz, EAl, Has_Src => True);
                                 else
                                    declare
                                       Has_B : constant String := Next_Reg (Ctx.E, "ahb");
                                       L_Cp  : constant String := Next_Label (Ctx.E, "acp");
                                       L_Dn  : constant String := Next_Label (Ctx.E, "adn");
                                    begin
                                       Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & To_String (Bytes_R) & ", 0");
                                       Emit_Term (Ctx.E, "br " & Has_B & ", " & L_Cp & ", " & L_Dn);
                                       Emit_Label (Ctx.E, L_Cp);
                                       Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_Ptr) & ", " & To_String (IV.Reg) &
                                         ", " & To_String (Bytes_R) & ", align " & Img (EAl));
                                       Emit_Term (Ctx.E, "jmp " & L_Dn);
                                       Emit_Label (Ctx.E, L_Dn);
                                    end;
                                 end if;
                              end;
                           elsif Has_Controlled_Parts_Local (Ctx, TI.Elem_Type)
                             or else ETI.Kind in TK_Record | TK_Task | TK_Protected | TK_Constrained_Array
                           then
                              Emit_Dyn_Array_Elem_Init_Loop
                                (Ctx, To_String (Buf_Ptr), "", To_String (Tot_El),
                                 TI.Elem_Type, ESz, EAl, Has_Src => False);
                           end if;
                        end if;
                     end;
                  else
                  declare
                     Sz  : constant Natural := Natural'Max (1, TI.Byte_Size);
                     Ptr : Unbounded_String;
                  begin
                     if TI.Kind = TK_Constrained_Array then
                        Emit_Array_Index_Compat_Check (Ctx, Obj_Type, TI, Empty_S, Empty_S, Is_Dyn => False);
                        Elab_Array_Comp_Subtype (Ctx, Rec.C1, Is_Global, Export_All, DN);
                     end if;
                     if Is_Global then
                        declare
                           Sym : constant String := Global_Var_Sym (Ctx, DN);
                           A_R : constant String := Next_Reg (Ctx.E, "goba");
                        begin
                           Add_Global_Decl (Ctx.E, Sym,
                             Eff_LPfx & Sym & " = global [" & Img (Sz) & " x i8] = zeroinit, align " & Img (Al));
                           VI.Kind     := VK_Global;
                           VI.Pir_Name := To_Unbounded_String (Sym);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                              Ptr := To_Unbounded_String (A_R);
                           end if;
                        end;
                     else
                        declare
                           Loc : constant String := Next_Reg (Ctx.E, "lob");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca [" & Img (Sz) & " x i8], align " & Img (Al));
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           Ptr := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if not Is_Terminated (Ctx.E) then
                        if Has_Init then
                           declare
                              Exp_Discs : Disc_Exp_Vecs.Vector;
                           begin
                              -- RM 3.3.1(16)-(18): Evaluate record discriminant constraint BEFORE
                              -- evaluating Init_Expr, then verify Init_Expr's discriminants match!
                              if TI.Kind = TK_Record then
                                 Eval_Obj_Disc_Constraint (Ctx, Obj_Type, Exp_Discs);
                              end if;
                              declare
                                 IV : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                              begin
                                 if TI.Kind = TK_Constrained_Array then
                                    declare
                                       LV : Expr_Val;
                                    begin
                                       LV.Kind     := EK_Addr;
                                       LV.Reg      := Ptr;
                                       LV.Pir_Type := To_Unbounded_String ("ptr");
                                       LV.Ada_Type := Obj_Type;
                                       LV.Align    := Al;
                                       LV.NDims    := TI.NDims;
                                       if Ctx.Enable_Checks then
                                          A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, LV, IV, TI.NDims);
                                       end if;
                                    end;
                                    if Has_Controlled_Parts_Local (Ctx, TI.Elem_Type) then
                                       A95_CG_Expr.Composite.Emit_Copy_Composite
                                         (Ctx, To_String (Ptr), IV, Obj_Type, Is_Assign => False, Register_Fin => True);
                                    elsif TI.Byte_Size > 0 then
                                       Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr) & ", " & To_String (IV.Reg) &
                                         ", " & Img (TI.Byte_Size) & ", align " & Img (Al));
                                    end if;
                                 else
                                    if TI.Kind = TK_Record and then not Exp_Discs.Is_Empty then
                                       Emit_Check_Obj_Disc_Values (Ctx, To_String (IV.Reg), Exp_Discs);
                                    end if;
                                    -- Emit_Copy_Composite (Register_Fin => True) already registers finalizer!
                                    A95_CG_Expr.Composite.Emit_Copy_Composite
                                      (Ctx, To_String (Ptr), IV, Obj_Type, Is_Assign => False, Register_Fin => True);
                                 end if;
                              end;
                           end;
                        else
                           -- Emit_Default_Init already applies discriminant constraints (once!),
                           -- initializes components, calls Initialize, and registers the finalizer.
                           A95_CG_Expr.Composite.Emit_Default_Init (Ctx, To_String (Ptr), Obj_Type, Activate_Tasks => False);
                        end if;
                     end if;
                  end;
                  end if;

               when TK_Void =>
                  null;
            end case;
            end if; -- not Handled

            if not Is_Global and then not OSI.Is_Imported then
               Store_In_Capture_Frame (Ctx, DN, Decl, VI);
            end if;
            Ctx.Vars.Include (DN, VI);
            if List_Length (Rec.L1) = 1 then
               Ctx.Vars.Include (Decl, VI);
            end if;

            -- Link multi-identifier deferred constant defining names to this full constant's Var_Info
            if Rec.Decl_Kind = A_Constant_Declaration then
               declare
                  SD : Node_Id := Get_Node (DN).Sem_Decl;
               begin
                  if not Node_Valid (SD) and then List_Length (Rec.L1) = 1 then
                     SD := Rec.Sem_Decl;
                  end if;
                  if Node_Valid (SD) then
                     if Get_Node (SD).Elem_Kind = A_Defining_Name then
                        Ctx.Vars.Include (SD, VI);
                     elsif Get_Node (SD).Elem_Kind = A_Declaration
                       and then Get_Node (SD).Decl_Kind = A_Deferred_Constant_Declaration
                     then
                        declare
                           My_Nm : constant String := To_Lower (Name_Text (Get_Node (DN).Name));
                           DL1   : constant List_Slice := Get_Node (SD).L1;
                        begin
                           for K in 1 .. List_Length (DL1) loop
                              declare
                                 DDN : constant Node_Id := List_Item (DL1, K);
                              begin
                                 if To_Lower (Name_Text (Get_Node (DDN).Name)) = My_Nm then
                                    Ctx.Vars.Include (DDN, VI);
                                    exit;
                                 end if;
                              end;
                           end loop;
                           if List_Length (DL1) = 1 then
                              Ctx.Vars.Include (SD, VI);
                           end if;
                        end;
                     end if;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Emit_Object_Decl;

   -- =========================================================================
   -- Emit_Decl_Item & Emit_Decl_List
   -- =========================================================================

   procedure Emit_Decl_List
     (Ctx        : in out A95_CG_State.Context;
      Items      : List_Slice;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
   begin
      Pre_Register_Decls (Ctx, Items, (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node), Export_All);
      for I in 1 .. List_Length (Items) loop
         Emit_Decl_Item (Ctx, List_Item (Items, I), Is_Global, Export_All);
      end loop;
   end Emit_Decl_List;

   procedure Emit_Decl_Item
     (Ctx        : in out A95_CG_State.Context;
      Decl       : Node_Id;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Rec  : Node_Rec;
      LPfx : constant String := Link_Prefix (Export_All);
   begin
      if not Node_Valid (Decl) then
         return;
      end if;
      Rec := Get_Node (Decl);

      -- Deferred address clauses (`for Overlay'Address use Expr;` / `for Overlay use at Expr;`)
      if Rec.Elem_Kind = A_Clause and then Rec.Clause_Kind = A_Representation_Clause
        and then not Is_Terminated (Ctx.E)
      then
         declare
            Target_N  : Node_Id := Nil_Node_Id;
            Addr_Expr : Node_Id := Nil_Node_Id;
         begin
            if Rec.Rep_Clause_Kind = An_At_Clause then
               Target_N  := Rec.C1;
               Addr_Expr := Rec.C2;
            elsif Rec.Rep_Clause_Kind = An_Attribute_Definition_Clause
              and then Node_Valid (Rec.C1)
              and then Get_Node (Rec.C1).Expr_Kind = An_Attribute_Reference
              and then Node_Valid (Get_Node (Rec.C1).C2)
              and then To_Lower (Name_Text (Get_Node (Get_Node (Rec.C1).C2).Name)) = "address"
            then
               Target_N  := Get_Node (Rec.C1).C1;
               Addr_Expr := Rec.C2;
            end if;

            if Node_Valid (Target_N) and then Node_Valid (Addr_Expr) then
               declare
                  TNR     : constant Node_Rec := Get_Node (Target_N);
                  Ent_Def : Node_Id := TNR.Sem_Def;
                  Obj_D   : Node_Id := TNR.Sem_Decl;
               begin
                  if not Node_Valid (Ent_Def) and then Node_Valid (Obj_D) then
                     Ent_Def := First_Def_Name (Obj_D);
                  end if;
                  if not Node_Valid (Obj_D) and then Node_Valid (Ent_Def) then
                     Obj_D := Decl_Of_Def_Name (Ent_Def);
                  end if;
                  if Node_Valid (Ent_Def) and then Ctx.Vars.Contains (Ent_Def) then
                     declare
                        VI       : constant Var_Info := Ctx.Vars.Element (Ent_Def);
                        AV       : constant Expr_Val := Emit_Expr (Ctx, Addr_Expr);
                        Addr_Ptr : Unbounded_String;
                     begin
                        if VI.Kind in VK_Global_Ptr | VK_Local_Ptr and then not Is_Terminated (Ctx.E) then
                           if To_String (AV.Pir_Type) = "ptr" then
                              Addr_Ptr := AV.Reg;
                           else
                              declare
                                 A64 : constant String :=
                                   Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), True);
                                 AP  : constant String := Next_Reg (Ctx.E, "adp");
                              begin
                                 Emit_Inst (Ctx.E, AP & " = inttoptr.ptr " & A64);
                                 Addr_Ptr := To_Unbounded_String (AP);
                              end;
                           end if;

                           if VI.Kind = VK_Global_Ptr then
                              declare
                                 GA : constant String := Next_Reg (Ctx.E, "gada");
                              begin
                                 Emit_Inst (Ctx.E, GA & " = addr " & To_String (VI.Pir_Name));
                                 Emit_Inst (Ctx.E, "store.ptr " & To_String (Addr_Ptr) & ", " & GA & ", align 8");
                              end;
                           else
                              Emit_Inst
                                (Ctx.E, "store.ptr " & To_String (Addr_Ptr) & ", " & To_String (VI.Pir_Name) & ", align 8");
                           end if;

                           -- Emit optional object initializer now that Addr_Ptr is bound
                           if Node_Valid (Obj_D)
                             and then Get_Node (Obj_D).Decl_Kind in A_Variable_Declaration | A_Constant_Declaration
                             and then Node_Valid (Get_Node (Obj_D).C2)
                             and then not Is_Terminated (Ctx.E)
                           then
                              declare
                                 Init_Expr : constant Node_Id := Get_Node (Obj_D).C2;
                                 Obj_Type  : constant Node_Id := VI.Ada_Type;
                                 TI        : constant Type_Info := Get_Type_Info (Ctx, Obj_Type);
                                 Al        : constant Natural := Natural'Max (1, VI.Align);
                                 IV        : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                              begin
                                 if TI.Kind = TK_Scalar then
                                    declare
                                       PTy : constant String := Elem_Storage_Pir_Type (Ctx, TI);
                                       Val : constant String :=
                                         Emit_Typed_Scalar_Convert
                                           (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type),
                                            Obj_Type, PTy, Check_Range => Ctx.Enable_Checks);
                                    begin
                                       Emit_Inst
                                         (Ctx.E, "store." & PTy & " " & Val & ", " & To_String (Addr_Ptr) & ", align " & Img (Al));
                                    end;
                                 elsif TI.Kind in TK_Record | TK_Constrained_Array | TK_Fat_Subp then
                                    A95_CG_Expr.Composite.Emit_Copy_Composite
                                      (Ctx, To_String (Addr_Ptr), IV, Obj_Type, Is_Assign => False);
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
         return;
      end if;

      if Rec.Elem_Kind /= A_Declaration then
         return;
      end if;

      case Rec.Decl_Kind is
         -- -----------------------------------------------------------------
         -- Types & Subtypes (emit tagged descriptors & register via @__ada_tag_register)
         -- -----------------------------------------------------------------
         when An_Ordinary_Type_Declaration | A_Subtype_Declaration =>
            declare
               TI : constant Type_Info := Get_Type_Info (Ctx, Decl);
            begin
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration
                 and then (TI.Is_Tagged or else Is_Tagged (Decl))
               then
                  declare
                     Tag_Sym : constant String := Ensure_Tag_Descriptor (Ctx, Decl);
                  begin
                     if Tag_Sym'Length > 0 and then not Is_Terminated (Ctx.E) then
                        declare
                           TP    : constant String := Next_Reg (Ctx.E, "tagp");
                           Dummy : Unbounded_String;
                        begin
                           Emit_Inst (Ctx.E, TP & " = addr " & Tag_Sym);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tag_register", TP, "", Dummy, Nounwind => True);
                        end;
                     end if;
                  end;
               end if;

               -- Per-access-type task master binding (RM 9.3(2)-(3)):
               -- Tasks created by an allocator depend on the master elaborating the
               -- access type definition, NOT the subprogram/block executing `new`.
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration
                 and then not Is_Global
                 and then not Is_Runtime_Unit_Local (Ctx)
                 and then not Is_Terminated (Ctx.E)
                 and then Is_Access_To_Object (Decl)
                 and then Length (Ctx.Cur_Master_Reg) > 0
                 and then not Ctx.Vars.Contains (Decl)
               then
                  declare
                     Des_T : constant Node_Id := Designated_Type (Decl);

                     function Local_Type_Has_Tasks (T : Node_Id; Depth : Natural := 0) return Boolean;

                     function Local_Comp_List_Has_Tasks (Items : List_Slice; Depth : Natural) return Boolean is
                     begin
                        for CI in 1 .. List_Length (Items) loop
                           declare
                              IR : constant Node_Rec := Get_Node (List_Item (Items, CI));
                           begin
                              if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                                 declare
                                    CT : Node_Id := IR.Sem_Type;
                                 begin
                                    if not Node_Valid (CT) and then Node_Valid (IR.C1) then
                                       CT := Get_Node (IR.C1).Sem_Type;
                                       if not Node_Valid (CT) and then Node_Valid (Get_Node (IR.C1).C1) then
                                          CT := Get_Node (Get_Node (IR.C1).C1).Sem_Type;
                                       end if;
                                    end if;
                                    if Node_Valid (CT) and then Local_Type_Has_Tasks (CT, Depth + 1) then
                                       return True;
                                    end if;
                                 end;
                              elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                                 for VI in 1 .. List_Length (IR.L1) loop
                                    if Local_Comp_List_Has_Tasks (Get_Node (List_Item (IR.L1, VI)).L2, Depth + 1) then
                                       return True;
                                    end if;
                                 end loop;
                              end if;
                           end;
                        end loop;
                        return False;
                     end Local_Comp_List_Has_Tasks;

                     function Local_Type_Has_Tasks (T : Node_Id; Depth : Natural := 0) return Boolean is
                        FT : Node_Id;
                     begin
                        if not Node_Valid (T) or else Depth > 24 then
                           return False;
                        end if;
                        if Is_Task_Type (T) then
                           return True;
                        elsif Is_Array (T) then
                           return Local_Type_Has_Tasks (Array_Component_Type (T), Depth + 1);
                        elsif Is_Access_To_Object (T) then
                           return False;
                        end if;
                        FT := Full_Type_Decl (Base_Type_Decl (T));
                        if not Node_Valid (FT) then
                           return False;
                        end if;
                        if Is_Task_Type (FT) then
                           return True;
                        elsif Is_Array (FT) then
                           return Local_Type_Has_Tasks (Array_Component_Type (FT), Depth + 1);
                        elsif Is_Access_To_Object (FT) then
                           return False;
                        elsif Is_Record (FT) and then Get_Node (FT).Elem_Kind = A_Declaration then
                           declare
                              TDef : constant Node_Id := Get_Node (FT).C2;
                           begin
                              if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
                                 declare
                                    TDR     : constant Node_Rec := Get_Node (TDef);
                                    Rec_Def : Node_Id := Nil_Node_Id;
                                 begin
                                    if TDR.Type_Kind in A_Derived_Record_Extension_Definition | A_Derived_Type_Definition
                                      and then Node_Valid (TDR.C1)
                                    then
                                       declare
                                          PT : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                       begin
                                          if Node_Valid (PT) and then Full_Type_Decl (PT) /= FT
                                            and then Local_Type_Has_Tasks (PT, Depth + 1)
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end if;
                                    if TDR.Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                                       Rec_Def := TDR.C1;
                                    elsif TDR.Type_Kind = A_Derived_Record_Extension_Definition then
                                       Rec_Def := TDR.C2;
                                    end if;
                                    if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                                       return Local_Comp_List_Has_Tasks (Get_Node (Rec_Def).L1, Depth + 1);
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                        return False;
                     end Local_Type_Has_Tasks;
                  begin
                     if Node_Valid (Des_T) and then Local_Type_Has_Tasks (Des_T) then
                        declare
                           MSym : constant String :=
                             "@__ada_am_" & Img (Next_Sym_Id (Ctx.E));
                           MA   : constant String := Next_Reg (Ctx.E, "ama");
                           MVI  : Var_Info;
                        begin
                           Add_Global_Decl (Ctx.E, MSym, MSym & " = global ptr = null, align 8");
                           Emit_Inst (Ctx.E, MA & " = addr " & MSym);
                           Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MA & ", align 8");
                           MVI.Kind     := VK_Global_Ptr;
                           MVI.Pir_Name := To_Unbounded_String (MSym);
                           MVI.Pir_Type := To_Unbounded_String ("ptr");
                           MVI.Align    := 8;
                           Ctx.Vars.Include (Decl, MVI);
                        end;
                     end if;
                  end;
               end if;

               -- Per-access-type collection finalization list (RM 7.6.1(11))
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration
                 and then not Is_Global
                 and then not Is_Runtime_Unit_Local (Ctx)
                 and then not Is_Terminated (Ctx.E)
                 and then Is_Access_To_Object (Decl)
                 and then not Ctx.Acc_Collections.Contains (Decl)
               then
                  declare
                     Des_T : constant Node_Id := Designated_Type (Decl);
                  begin
                     if Node_Valid (Des_T) and then Has_Controlled_Parts_Local (Ctx, Des_T) then
                        declare
                           Col_Fin : Unbounded_String;
                           DN      : constant Node_Id := First_Def_Name (Decl);
                        begin
                           if Length (Ctx.Cur_Fin_Reg) > 0 then
                              -- Reuse dominated enclosing scope finalization chain if not pre-entered
                              Col_Fin := Ctx.Cur_Fin_Reg;
                           else
                              Emit_Call_Or_Invoke (Ctx, "@__ada_fin_enter", "", "ptr", Col_Fin, Nounwind => True);
                              Push_Cleanup (Ctx, CK_Fin_List, To_String (Col_Fin));
                           end if;
                           Ctx.Acc_Collections.Include (Decl, Col_Fin);
                           if Node_Valid (DN) then
                              Ctx.Acc_Collections.Include (DN, Col_Fin);
                           end if;
                        end;
                     end if;
                  end;
               end if;

               -- Freeze dynamic constraints on access type designated subtype (e.g. `type P is access Integer range 1 .. M;`)
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration
                 and then not Is_Terminated (Ctx.E)
                 and then Node_Valid (Rec.C2)
                 and then Get_Node (Rec.C2).Elem_Kind = A_Definition
                 and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (Rec.C2).Type_Kind = An_Access_Type_Definition
                 and then Node_Valid (Get_Node (Rec.C2).C1)
                 and then Get_Node (Get_Node (Rec.C2).C1).Elem_Kind = A_Definition
                 and then Get_Node (Get_Node (Rec.C2).C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Get_Node (Rec.C2).C1).C2)
               then
                  declare
                     Des_Sub : constant Node_Id := Get_Node (Rec.C2).C1;
                     Des_T   : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Des_Sub).C1);
                  begin
                     Elaborate_Access_Constraint_Bounds
                       (Ctx, Des_Sub, Des_T, Is_Global, Export_All, Sym_Hint => First_Def_Name (Decl));
                  end;
               end if;

               -- RM 3.6(11): Elaborate array component subtype indication (checks compatibility
               -- against component subtype mark even for null or unconstrained array types!)
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration then
                  Elab_Array_Comp_Subtype (Ctx, Rec.C2, Is_Global, Export_All, First_Def_Name (Decl));
               end if;

               -- RM 3.8(10): Elaborate non-discriminant-dependent component subtype constraints
               -- in declaration order when elaborating a record type declaration; for multi-identifier
               -- component declarations (`S1, S2 : Integer range Lo .. Hi;`, `AR1, AR2 : Rec_Ptr (Next_D);`,
               -- `AA1, AA2 : Arr_Ptr (1 .. Next_Hi);`), give each component its own cloned subtype indication
               -- so each component freezes its own distinct constraint bounds.
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration
                 and then not Is_Terminated (Ctx.E)
                 and then Node_Valid (Rec.C2)
                 and then Get_Node (Rec.C2).Elem_Kind = A_Definition
                 and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (Rec.C2).Type_Kind in
                   A_Record_Type_Definition
                   | A_Tagged_Record_Type_Definition
                   | A_Derived_Record_Extension_Definition
               then
                  declare
                     TDR     : constant Node_Rec := Get_Node (Rec.C2);
                     Rec_Def : constant Node_Id :=
                       (if TDR.Type_Kind = A_Derived_Record_Extension_Definition then TDR.C2 else TDR.C1);

                     function Node_Refs_Discriminant (N : Node_Id; Depth : Natural := 0) return Boolean is
                        NR : Node_Rec;
                     begin
                        if not Node_Valid (N) or else Depth > 24 then
                           return False;
                        end if;
                        NR := Get_Node (N);
                        if NR.Elem_Kind = An_Expression and then NR.Expr_Kind = An_Identifier then
                           if Node_Valid (NR.Sem_Def) then
                              declare
                                 PD : constant Node_Id := Decl_Of_Def_Name (NR.Sem_Def);
                              begin
                                 if Node_Valid (PD) and then Get_Node (PD).Elem_Kind = A_Declaration
                                   and then Get_Node (PD).Decl_Kind = A_Discriminant_Specification
                                 then
                                    return True;
                                 end if;
                              end;
                           end if;
                           -- Also match by discriminant name against this record's discriminant part
                           if Node_Valid (Rec.C1)
                             and then Get_Node (Rec.C1).Def_Kind = A_Known_Discriminant_Part
                           then
                              declare
                                 Want : constant String := To_Lower (Name_Text (NR.Name));
                                 DL   : constant List_Slice := Get_Node (Rec.C1).L1;
                              begin
                                 for DI in 1 .. List_Length (DL) loop
                                    declare
                                       DSR : constant Node_Rec := Get_Node (List_Item (DL, DI));
                                    begin
                                       for NJ in 1 .. List_Length (DSR.L1) loop
                                          if To_Lower (Name_Text (Get_Node (List_Item (DSR.L1, NJ)).Name)) = Want then
                                             return True;
                                          end if;
                                       end loop;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end if;
                        if Node_Refs_Discriminant (NR.C1, Depth + 1)
                          or else Node_Refs_Discriminant (NR.C2, Depth + 1)
                          or else Node_Refs_Discriminant (NR.C3, Depth + 1)
                        then
                           return True;
                        end if;
                        for LI in 1 .. List_Length (NR.L1) loop
                           if Node_Refs_Discriminant (List_Item (NR.L1, LI), Depth + 1) then
                              return True;
                           end if;
                        end loop;
                        for LI in 1 .. List_Length (NR.L2) loop
                           if Node_Refs_Discriminant (List_Item (NR.L2, LI), Depth + 1) then
                              return True;
                           end if;
                        end loop;
                        return False;
                     end Node_Refs_Discriminant;

                     procedure Elab_Comp_List (Items : List_Slice) is
                     begin
                        for CI in 1 .. List_Length (Items) loop
                           exit when Is_Terminated (Ctx.E);
                           declare
                              CN : constant Node_Id  := List_Item (Items, CI);
                              CR : constant Node_Rec := Get_Node (CN);
                           begin
                              if CR.Elem_Kind = A_Declaration
                                and then CR.Decl_Kind = A_Component_Declaration
                                and then Node_Valid (CR.C1)
                              then
                                 declare
                                    CDef_N  : constant Node_Id := CR.C1;
                                    Is_CDef : constant Boolean :=
                                      Get_Node (CDef_N).Elem_Kind = A_Definition
                                      and then Get_Node (CDef_N).Def_Kind = A_Component_Definition;
                                    Sub_Ind : constant Node_Id :=
                                      (if Is_CDef then Get_Node (CDef_N).C1 else CDef_N);
                                 begin
                                    if Node_Valid (Sub_Ind)
                                      and then Get_Node (Sub_Ind).Elem_Kind = A_Definition
                                      and then Get_Node (Sub_Ind).Def_Kind = A_Subtype_Indication
                                      and then Node_Valid (Get_Node (Sub_Ind).C2)
                                    then
                                       declare
                                          Constr : constant Node_Id := Get_Node (Sub_Ind).C2;
                                          CK     : constant Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                                          Do_Elab : Boolean := False;
                                          Des_T   : Node_Id := Nil_Node_Id;
                                       begin
                                          if not Node_Refs_Discriminant (Constr) then
                                             if CK in A_Simple_Expression_Range | A_Range_Attribute_Reference then
                                                if Get_Type_Info (Ctx, Sub_Ind).Kind = TK_Scalar then
                                                   Do_Elab := True;
                                                end if;
                                             elsif CK in An_Index_Constraint | A_Discriminant_Constraint then
                                                declare
                                                   Acc_B : constant Node_Id :=
                                                     Resolve_Type_Mark_Local (Get_Node (Sub_Ind).C1);
                                                begin
                                                   if Node_Valid (Acc_B) and then Is_Access (Acc_B) then
                                                      Do_Elab := True;
                                                      Des_T   := Designated_Type (Acc_B);
                                                   end if;
                                                end;
                                             end if;
                                          end if;

                                          if Do_Elab then
                                             for NI in 1 .. List_Length (CR.L1) loop
                                                exit when Is_Terminated (Ctx.E);
                                                declare
                                                   CDN     : constant Node_Id := List_Item (CR.L1, NI);
                                                   Eff_Sub : Node_Id := Sub_Ind;
                                                begin
                                                   if NI > 1 then
                                                      declare
                                                         Cln_Map : Node_Node_Maps.Map;
                                                         New_CD  : Node_Id;
                                                         New_CDr : Node_Rec;
                                                         New_Dec : Node_Id;
                                                         New_DR  : Node_Rec;
                                                         DNR     : Node_Rec;
                                                         FK_Old  : constant Unsigned_64 := Make_Pair_Key (Decl, CDN);
                                                      begin
                                                         Eff_Sub := Clone_Subtree
                                                           (Sub_Ind, CR.Unit, CN, Cln_Map, Mark_Inst => False);
                                                         New_Dec := New_Node (CR.Unit, A_Declaration);
                                                         New_DR  := CR;
                                                         New_DR.Id := New_Dec;
                                                         New_DR.L1 := Make_List_1 (CDN);
                                                         if Is_CDef then
                                                            New_CD  := New_Node (CR.Unit, A_Definition);
                                                            New_CDr := Get_Node (CDef_N);
                                                            New_CDr.Id     := New_CD;
                                                            New_CDr.Parent := New_Dec;
                                                            New_CDr.C1     := Eff_Sub;
                                                            Set_Node (New_CD, New_CDr);
                                                            New_DR.C1 := New_CD;
                                                         else
                                                            New_DR.C1 := Eff_Sub;
                                                         end if;
                                                         Set_Node (New_Dec, New_DR);
                                                         DNR := Get_Node (CDN);
                                                         DNR.Parent := New_Dec;
                                                         Set_Node (CDN, DNR);
                                                         if Ctx.Fields.Contains (FK_Old) then
                                                            Ctx.Fields.Include
                                                              (Make_Pair_Key (Decl, New_Dec),
                                                               Ctx.Fields.Element (FK_Old));
                                                         end if;
                                                      end;
                                                   end if;
                                                   Elaborate_Access_Constraint_Bounds
                                                     (Ctx, Eff_Sub, Des_T, Is_Global, Export_All, Sym_Hint => CDN);
                                                end;
                                             end loop;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Variant_Part then
                                 for VI in 1 .. List_Length (CR.L1) loop
                                    Elab_Comp_List (Get_Node (List_Item (CR.L1, VI)).L2);
                                 end loop;
                              end if;
                           end;
                        end loop;
                     end Elab_Comp_List;
                  begin
                     if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                        Elab_Comp_List (Get_Node (Rec_Def).L1);
                     end if;
                  end;
               end if;

               -- Dynamic scalar (discrete & float) subtype and derived-type elaboration &
               -- compatibility check (RM 3.2.2, 3.4, 3.5), plus index/discriminant constraints
               declare
                  Sub_Ind_N : Node_Id := Nil_Node_Id;
               begin
                  if not Is_Terminated (Ctx.E) and then Node_Valid (Rec.C2) then
                     if Rec.Decl_Kind = A_Subtype_Declaration
                       and then Get_Node (Rec.C2).Def_Kind = A_Subtype_Indication
                     then
                        Sub_Ind_N := Rec.C2;
                     elsif Rec.Decl_Kind = An_Ordinary_Type_Declaration
                       and then Get_Node (Rec.C2).Elem_Kind = A_Definition
                       and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
                       and then Get_Node (Rec.C2).Type_Kind = A_Derived_Type_Definition
                       and then Node_Valid (Get_Node (Rec.C2).C1)
                       and then Get_Node (Get_Node (Rec.C2).C1).Def_Kind = A_Subtype_Indication
                     then
                        Sub_Ind_N := Get_Node (Rec.C2).C1;
                     end if;
                  end if;

                  if Node_Valid (Sub_Ind_N) and then Node_Valid (Get_Node (Sub_Ind_N).C2) then
                     declare
                        Ind     : constant Node_Rec := Get_Node (Sub_Ind_N);
                        Constr  : constant Node_Id := Ind.C2;
                        CK      : constant Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                        Rng_Con : Node_Id := Nil_Node_Id;
                     begin
                        if CK in A_Simple_Expression_Range | A_Range_Attribute_Reference then
                           Rng_Con := Constr;
                        elsif CK in A_Digits_Constraint | A_Delta_Constraint
                          and then Node_Valid (Get_Node (Constr).C2)
                          and then Get_Node (Get_Node (Constr).C2).Constraint_Kind in
                            A_Simple_Expression_Range | A_Range_Attribute_Reference
                        then
                           Rng_Con := Get_Node (Constr).C2;
                        end if;

                        if TI.Kind = TK_Scalar and then Node_Valid (Rng_Con) then
                           declare
                              Par_T      : Node_Id := Nil_Node_Id;
                              PTy        : constant String := Elem_Storage_Pir_Type (Ctx, TI);
                              Is_Uns     : constant Boolean := TI.Is_Unsigned or else TI.Is_Modular;
                              Lo_P       : Unbounded_String;
                              Hi_P       : Unbounded_String;
                              DN         : constant Node_Id := First_Def_Name (Decl);
                              Has_Stat_B : constant Boolean :=
                                Ctx.Sem /= null
                                and then Has_Sem (Decl)
                                and then Get_Sem (Ctx.Sem.all, Decl).Has_Static_Lo
                                and then Get_Sem (Ctx.Sem.all, Decl).Has_Static_Hi;
                           begin
                              if Node_Valid (Ind.C1) then
                                 if Node_Valid (Get_Node (Ind.C1).Sem_Type) then
                                    Par_T := Get_Node (Ind.C1).Sem_Type;
                                 elsif Node_Valid (Get_Node (Ind.C1).Sem_Def) then
                                    Par_T := Decl_Of_Def_Name (Get_Node (Ind.C1).Sem_Def);
                                 end if;
                              end if;
                              if TI.Is_Float then
                                 if Get_Node (Rng_Con).Constraint_Kind = A_Simple_Expression_Range then
                                    declare
                                       Rng : constant Node_Rec := Get_Node (Rng_Con);
                                       LV  : constant Expr_Val := Emit_Expr (Ctx, Rng.C1, Par_T);
                                       HV  : constant Expr_Val := Emit_Expr (Ctx, Rng.C2, Par_T);
                                    begin
                                       Lo_P := To_Unbounded_String
                                         (Emit_Typed_Scalar_Convert (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type),
                                            Par_T, PTy, Check_Range => False));
                                       Hi_P := To_Unbounded_String
                                         (Emit_Typed_Scalar_Convert (Ctx, To_String (HV.Reg), HV.Ada_Type, To_String (HV.Pir_Type),
                                            Par_T, PTy, Check_Range => False));
                                       Emit_Float_Range_Compat_Check (Ctx, Par_T, To_String (Lo_P), To_String (Hi_P), PTy);
                                       if not Has_Stat_B then
                                          Save_Dyn_Subtype_Bounds
                                            (Ctx, Decl, DN, Lo_P, Hi_P, PTy, TI.Align, Is_Global, Export_All, Is_Subtype => True);
                                       end if;
                                    end;
                                 end if;
                              else
                                 declare
                                    RTy  : Unbounded_String;
                                    Lo_R : Unbounded_String;
                                    Hi_R : Unbounded_String;
                                 begin
                                    Emit_Discrete_Range (Ctx, Rng_Con, RTy, Lo_R, Hi_R);
                                    Lo_P := To_Unbounded_String
                                      (if To_String (RTy) = PTy then To_String (Lo_R)
                                       else Emit_Int_Convert (Ctx, To_String (Lo_R), To_String (RTy), PTy, Is_Uns));
                                    Hi_P := To_Unbounded_String
                                      (if To_String (RTy) = PTy then To_String (Hi_R)
                                       else Emit_Int_Convert (Ctx, To_String (Hi_R), To_String (RTy), PTy, Is_Uns));
                                    Emit_Range_Compat_Check (Ctx, Par_T, To_String (Lo_P), To_String (Hi_P), PTy, Is_Uns);
                                    if not Has_Stat_B then
                                       Save_Dyn_Subtype_Bounds
                                         (Ctx, Decl, DN, Lo_P, Hi_P, PTy, TI.Align, Is_Global, Export_All, Is_Subtype => True);
                                    end if;
                                 end;
                              end if;
                           end;
                        elsif CK in An_Index_Constraint | A_Discriminant_Constraint then
                           declare
                              Base_T : constant Node_Id := Resolve_Type_Mark_Local (Ind.C1);
                           begin
                              if Node_Valid (Base_T) and then Is_Access (Base_T) then
                                 Elaborate_Access_Constraint_Bounds
                                   (Ctx, Sub_Ind_N, Designated_Type (Base_T), Is_Global, Export_All,
                                    Sym_Hint => First_Def_Name (Decl));
                              elsif CK = An_Index_Constraint and then TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic then
                                 Elaborate_Access_Constraint_Bounds
                                   (Ctx, Sub_Ind_N, Base_T, Is_Global, Export_All,
                                    Sym_Hint => First_Def_Name (Decl));
                              elsif CK = A_Discriminant_Constraint and then TI.Kind = TK_Record then
                                 Elaborate_Access_Constraint_Bounds
                                   (Ctx, Sub_Ind_N, Base_T, Is_Global, Export_All,
                                    Sym_Hint => First_Def_Name (Decl));
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end;

         when A_Private_Type_Declaration
            | A_Private_Extension_Declaration
            | An_Incomplete_Type_Declaration
         =>
            null;

         -- -----------------------------------------------------------------
         -- Tasks & Protected Types / Single Objects
         -- -----------------------------------------------------------------
         when A_Task_Type_Declaration =>
            declare
               Par_Sub : constant Node_Id := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);
            begin
               if not Ctx.Tasks.Contains (Decl) then
                  A95_CG_Stmt.Conc.Register_Task_Spec (Ctx, Decl, Par_Sub);
               end if;
               -- Second call at declaration elaboration point freezes any dynamic entry family bounds
               A95_CG_Stmt.Conc.Register_Task_Spec (Ctx, Decl, Par_Sub);
            end;

         when A_Protected_Type_Declaration =>
            A95_CG_Stmt.Conc.Register_Protected_Spec (Ctx, Decl);

         when A_Single_Task_Declaration =>
            declare
               Par_Sub : constant Node_Id := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);
            begin
               if not Ctx.Tasks.Contains (Decl) then
                  A95_CG_Stmt.Conc.Register_Task_Spec (Ctx, Decl, Par_Sub);
               end if;
               -- Second call at declaration elaboration point freezes any dynamic entry family bounds
               A95_CG_Stmt.Conc.Register_Task_Spec (Ctx, Decl, Par_Sub);
            end;
            declare
               DN  : constant Node_Id := First_Def_Name (Decl);
               VI  : Var_Info;
               Ptr : Unbounded_String;
            begin
               VI.Ada_Type   := Decl;
               VI.Align      := 8;
               VI.Pir_Type   := To_Unbounded_String ("ptr");
               VI.Owner_Subp := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);
               if Is_Global then
                  declare
                     Sym : constant String := Global_Var_Sym (Ctx, Decl);
                     A_R : constant String := Next_Reg (Ctx.E, "gsta");
                  begin
                     Add_Global_Decl (Ctx.E, Sym, LPfx & Sym & " = global ptr = null, align 8");
                     VI.Kind     := VK_Global;
                     VI.Pir_Name := To_Unbounded_String (Sym);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                        Ptr := To_Unbounded_String (A_R);
                     end if;
                  end;
               else
                  declare
                     Loc : constant String := Next_Reg (Ctx.E, "lst");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                     VI.Kind     := VK_Local_Alloca;
                     VI.Pir_Name := To_Unbounded_String (Loc);
                     Ptr := To_Unbounded_String (Loc);
                  end;
               end if;
               if not Is_Terminated (Ctx.E) then
                  declare
                     Act_Now : constant Boolean :=
                       Is_Global and then Length (Ctx.Cur_Master_Reg) = 0;
                     TH : constant String :=
                       A95_CG_Stmt.Conc.Emit_Create_Task (Ctx, Decl, Activate_Now => Act_Now);
                  begin
                     Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & To_String (Ptr) & ", align 8");
                  end;
               end if;
               if not Is_Global then
                  Store_In_Capture_Frame (Ctx, DN, Decl, VI);
               end if;
               if Node_Valid (DN) then
                  Ctx.Vars.Include (DN, VI);
               end if;
               Ctx.Vars.Include (Decl, VI);
            end;

         when A_Single_Protected_Declaration =>
            A95_CG_Stmt.Conc.Register_Protected_Spec (Ctx, Decl);
            declare
               DN  : constant Node_Id := First_Def_Name (Decl);
               Sz  : constant Natural :=
                 (if Ctx.Prots.Contains (Decl) then Natural'Max (16, Ctx.Prots.Element (Decl).Data_Size) else 16);
               VI  : Var_Info;
               Ptr : Unbounded_String;
            begin
               VI.Ada_Type   := Decl;
               VI.Align      := 8;
               VI.Pir_Type   := To_Unbounded_String ("ptr");
               VI.Owner_Subp := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);
               if Is_Global then
                  declare
                     Sym : constant String := Global_Var_Sym (Ctx, Decl);
                     A_R : constant String := Next_Reg (Ctx.E, "gspa");
                  begin
                     Add_Global_Decl (Ctx.E, Sym,
                       LPfx & Sym & " = global [" & Img (Sz) & " x i8] = zeroinit, align 8");
                     VI.Kind     := VK_Global;
                     VI.Pir_Name := To_Unbounded_String (Sym);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                        Ptr := To_Unbounded_String (A_R);
                     end if;
                  end;
               else
                  declare
                     Loc : constant String := Next_Reg (Ctx.E, "lsp");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Loc & " = alloca [" & Img (Sz) & " x i8], align 8");
                     VI.Kind     := VK_Local_Alloca;
                     VI.Pir_Name := To_Unbounded_String (Loc);
                     Ptr := To_Unbounded_String (Loc);
                  end;
               end if;
               if not Is_Terminated (Ctx.E) then
                  A95_CG_Stmt.Conc.Emit_Init_Protected (Ctx, To_String (Ptr), Decl);
               end if;
               if not Is_Global then
                  Store_In_Capture_Frame (Ctx, DN, Decl, VI);
               end if;
               if Node_Valid (DN) then
                  Ctx.Vars.Include (DN, VI);
               end if;
               Ctx.Vars.Include (Decl, VI);
            end;

         when A_Task_Body_Declaration =>
            A95_CG_Stmt.Conc.Emit_Task_Body (Ctx, Decl);

         when A_Protected_Body_Declaration =>
            A95_CG_Stmt.Conc.Emit_Protected_Body (Ctx, Decl);

         -- -----------------------------------------------------------------
         -- Variables, Constants, Numbers
         -- -----------------------------------------------------------------
         when A_Variable_Declaration | A_Constant_Declaration =>
            Emit_Object_Decl (Ctx, Decl, Is_Global, Export_All);

         when A_Deferred_Constant_Declaration =>
            -- Emit extern global if completed by `pragma Import` (RM B.1(24))
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  DN  : constant Node_Id := List_Item (Rec.L1, I);
                  OSI : constant Sem_Info_Rec := Get_Obj_Sem_Info (Ctx, Decl, DN);
               begin
                  if OSI.Is_Imported then
                     declare
                        Obj_Type : constant Node_Id := Resolve_Obj_Type (Decl, DN);
                        TI       : constant Type_Info := Get_Type_Info (Ctx, Obj_Type);
                        Sym      : constant String := Global_Var_Sym (Ctx, DN);
                        G_Ty     : constant String :=
                          (if TI.Kind = TK_Scalar then Elem_Storage_Pir_Type (Ctx, TI)
                           else "[" & Img (Natural'Max (1, TI.Byte_Size)) & " x i8]");
                        VI       : Var_Info;
                     begin
                        Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & G_Ty);
                        VI.Kind       := VK_Global;
                        VI.Pir_Name   := To_Unbounded_String (Sym);
                        VI.Pir_Type   := (if TI.Kind = TK_Scalar then TI.Pir_Type else To_Unbounded_String ("ptr"));
                        VI.Ada_Type   := Obj_Type;
                        VI.Align      := Natural'Max (1, TI.Align);
                        VI.Owner_Subp := Nil_Node_Id;
                        Ctx.Vars.Include (DN, VI);
                        if List_Length (Rec.L1) = 1 then
                           Ctx.Vars.Include (Decl, VI);
                        end if;
                     end;
                  end if;
               end;
            end loop;

         when An_Integer_Number_Declaration =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  DN : constant Node_Id := List_Item (Rec.L1, I);
                  VI : Var_Info;
               begin
                  VI.Kind := VK_Const_Int;
                  VI.Pir_Type := To_Unbounded_String ("i64");
                  if Has_Sem (Rec.C2) then
                     declare
                        SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Rec.C2);
                     begin
                        if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Int
                          and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
                        then
                           VI.Const_I64 := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                        end if;
                     end;
                  elsif Has_Sem (DN) then
                     declare
                        SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DN);
                     begin
                        if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Int
                          and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
                        then
                           VI.Const_I64 := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                        end if;
                     end;
                  end if;
                  Ctx.Vars.Include (DN, VI);
               end;
            end loop;

         when A_Real_Number_Declaration =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  DN : constant Node_Id := List_Item (Rec.L1, I);
                  VI : Var_Info;
               begin
                  VI.Kind := VK_Const_Float;
                  VI.Pir_Type := To_Unbounded_String ("f64");
                  if Has_Sem (Rec.C2) then
                     declare
                        SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Rec.C2);
                     begin
                        if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Real then
                           VI.Const_F64 := A95_Univ.To_F64 (SI.Static_Val.Real_Val);
                        end if;
                     end;
                  elsif Has_Sem (DN) then
                     declare
                        SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DN);
                     begin
                        if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Real then
                           VI.Const_F64 := A95_Univ.To_F64 (SI.Static_Val.Real_Val);
                        end if;
                     end;
                  end if;
                  Ctx.Vars.Include (DN, VI);
               end;
            end loop;

         -- -----------------------------------------------------------------
         -- Exceptions
         -- -----------------------------------------------------------------
         when An_Exception_Declaration =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  DN   : constant Node_Id := List_Item (Rec.L1, I);
                  Tag  : constant String := Get_Exc_Tag (Ctx, DN);
                  Name : constant String := To_Upper (Name_Text (Get_Node (DN).Name));
               begin
                  Ctx.Exc_Tags.Include (DN, To_Unbounded_String (Tag));
                  if List_Length (Rec.L1) = 1 then
                     Ctx.Exc_Tags.Include (Decl, To_Unbounded_String (Tag));
                  end if;
                  Add_Data_Decl (Ctx.E, Tag,
                    "export " & Tag & " = data align 1 { """ & Escape_Pir_String (Name) & """, 0 }");
               end;
            end loop;

         -- -----------------------------------------------------------------
         -- Renamings
         -- -----------------------------------------------------------------
         when An_Object_Renaming_Declaration =>
            if not Is_Terminated (Ctx.E) and then Node_Valid (Rec.C2) then
               declare
                  function Is_Func_Target (D : Node_Id) return Boolean is
                  begin
                     if not Node_Valid (D) then
                        return False;
                     end if;
                     declare
                        DR : constant Node_Rec := Get_Node (D);
                     begin
                        return DR.Elem_Kind = A_Declaration
                          and then DR.Decl_Kind in A_Function_Declaration
                                                 | A_Function_Body_Declaration
                                                 | A_Function_Renaming_Declaration
                                                 | A_Function_Instantiation
                                                 | A_Function_Body_Stub
                                                 | A_Formal_Function_Declaration;
                     end;
                  end Is_Func_Target;

                  function Is_Paramless_Func_Ref (N : Node_Id) return Boolean is
                     NR : constant Node_Rec := Get_Node (N);
                  begin
                     if NR.Elem_Kind /= An_Expression then
                        return False;
                     end if;
                     if NR.Expr_Kind in An_Identifier | A_Selected_Component then
                        if Is_Func_Target (NR.Sem_Decl) then
                           return True;
                        end if;
                        if Node_Valid (NR.Sem_Def) and then Is_Func_Target (Decl_Of_Def_Name (NR.Sem_Def)) then
                           return True;
                        end if;
                        if NR.Expr_Kind = A_Selected_Component and then Node_Valid (NR.C2) then
                           declare
                              SR : constant Node_Rec := Get_Node (NR.C2);
                           begin
                              if Is_Func_Target (SR.Sem_Decl) then
                                 return True;
                              end if;
                              if Node_Valid (SR.Sem_Def) and then Is_Func_Target (Decl_Of_Def_Name (SR.Sem_Def)) then
                                 return True;
                              end if;
                           end;
                        end if;
                     end if;
                     return False;
                  end Is_Paramless_Func_Ref;

                  DN       : constant Node_Id := First_Def_Name (Decl);
                  Obj_Type : constant Node_Id := Resolve_Obj_Type (Decl, DN);
                  TI       : constant Type_Info := Get_Type_Info (Ctx, Obj_Type);
                  R2       : constant Node_Rec := Get_Node (Rec.C2);
                  Is_RVal  : Boolean :=
                    (R2.Elem_Kind = An_Expression
                    and then R2.Expr_Kind in A_Function_Call
                                           | A_Qualified_Expression
                                           | An_Attribute_Reference
                                           | An_Integer_Literal
                                           | A_Real_Literal
                                           | A_String_Literal
                                           | A_Character_Literal
                                           | An_Enumeration_Literal
                                           | A_Record_Aggregate
                                           | An_Extension_Aggregate
                                           | A_Positional_Array_Aggregate
                                           | A_Named_Array_Aggregate)
                    or else Is_Paramless_Func_Ref (Rec.C2);
                  LV       : Expr_Val;
                  VI       : Var_Info;
               begin
                  if not Is_RVal then
                     LV := Emit_LValue (Ctx, Rec.C2);
                     if LV.Kind = EK_Void or else Length (LV.Reg) = 0 then
                        Is_RVal := True;
                     end if;
                  end if;

                  if Is_RVal then
                     LV := Emit_Expr (Ctx, Rec.C2, Obj_Type);
                     if LV.Kind = EK_Scalar then
                        -- Materialize scalar function-call/rvalue renaming into addressable storage
                        declare
                           PTy : constant String :=
                             (if TI.Kind = TK_Scalar and then Length (TI.Pir_Type) > 0 then To_String (TI.Pir_Type)
                              elsif Length (LV.Pir_Type) > 0 then To_String (LV.Pir_Type)
                              else "i32");
                           Aln : constant Natural := Natural'Max (1, (if TI.Align > 0 then TI.Align else LV.Align));
                           Val : constant String :=
                             (if Length (LV.Pir_Type) > 0 and then To_String (LV.Pir_Type) /= PTy then
                                Emit_Typed_Scalar_Convert
                                  (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type),
                                   Obj_Type, PTy, Check_Range => Ctx.Enable_Checks)
                              else To_String (LV.Reg));
                        begin
                           if Is_Global then
                              declare
                                 TSym : constant String := "@__ada_rnv_" & Img (Next_Sym_Id (Ctx.E));
                                 TA   : constant String := Next_Reg (Ctx.E, "grva");
                              begin
                                 Add_Global_Decl (Ctx.E, TSym,
                                   TSym & " = global " & PTy & " = " & Zero_Literal_For (PTy) & ", align " & Img (Aln));
                                 Emit_Inst (Ctx.E, TA & " = addr " & TSym);
                                 Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & TA & ", align " & Img (Aln));
                                 LV.Kind  := EK_Addr;
                                 LV.Reg   := To_Unbounded_String (TA);
                                 LV.Align := Aln;
                              end;
                           else
                              declare
                                 Tmp : constant String := Next_Reg (Ctx.E, "rnv");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & PTy & ", align " & Img (Aln));
                                 Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & Tmp & ", align " & Img (Aln));
                                 LV.Kind  := EK_Addr;
                                 LV.Reg   := To_Unbounded_String (Tmp);
                                 LV.Align := Aln;
                              end;
                           end if;
                        end;
                     end if;
                  end if;

                  VI.Ada_Type   := (if Node_Valid (Obj_Type) then Obj_Type else LV.Ada_Type);
                  VI.Align      := Natural'Max (1, LV.Align);
                  VI.Owner_Subp := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);

                  -- RM 8.5.1(4) & 3.7.2: Inherit constrainedness (and constrained inline subtype)
                  -- from the renamed object so 'Constrained and discriminant/range checks match!
                  declare
                     Ren_E : constant Node_Id  := Rec.C2;
                     Ren_R : constant Node_Rec := Get_Node (Ren_E);
                     Src_K : Node_Id := Nil_Node_Id;
                  begin
                     if Ren_R.Elem_Kind = An_Expression then
                        if Ren_R.Expr_Kind = An_Identifier then
                           if Node_Valid (Ren_R.Sem_Def) then
                              Src_K := Ren_R.Sem_Def;
                           elsif Node_Valid (Ren_R.Sem_Decl) then
                              Src_K := Ren_R.Sem_Decl;
                           end if;
                        elsif Ren_R.Expr_Kind = A_Selected_Component and then Node_Valid (Ren_R.C2) then
                           declare
                              SDef : constant Node_Id := Get_Node (Ren_R.C2).Sem_Def;
                              SDec : constant Node_Id :=
                                (if Node_Valid (SDef) then Decl_Of_Def_Name (SDef) else Get_Node (Ren_R.C2).Sem_Decl);
                           begin
                              if Node_Valid (SDec)
                                and then Get_Node (SDec).Elem_Kind = A_Declaration
                                and then Get_Node (SDec).Decl_Kind in A_Component_Declaration | A_Discriminant_Specification
                              then
                                 VI.Is_Constrained := True;
                              elsif Node_Valid (SDef) then
                                 Src_K := SDef;
                              elsif Node_Valid (SDec) then
                                 Src_K := SDec;
                              end if;
                           end;
                        elsif Ren_R.Expr_Kind in An_Explicit_Dereference | An_Indexed_Component | A_Function_Call then
                           VI.Is_Constrained := True;
                        end if;
                     end if;

                     if Node_Valid (Src_K) then
                        declare
                           Has_Src : Boolean := False;
                           Src_VI  : Var_Info;
                        begin
                           if Ctx.Vars.Contains (Src_K) then
                              Has_Src := True;
                              Src_VI  := Ctx.Vars.Element (Src_K);
                           elsif Get_Node (Src_K).Elem_Kind = A_Defining_Name
                             and then Node_Valid (Decl_Of_Def_Name (Src_K))
                             and then Ctx.Vars.Contains (Decl_Of_Def_Name (Src_K))
                           then
                              Has_Src := True;
                              Src_VI  := Ctx.Vars.Element (Decl_Of_Def_Name (Src_K));
                           end if;
                           if Has_Src then
                              if Length (Src_VI.Constrained_Reg) > 0 then
                                 VI.Constrained_Reg := Src_VI.Constrained_Reg;
                              else
                                 VI.Is_Constrained := Src_VI.Is_Constrained;
                              end if;
                              -- RM 8.5.1(4): Preserve renamed object's constrained inline subtype
                              if Node_Valid (Src_VI.Ada_Type)
                                and then Get_Node (Src_VI.Ada_Type).Elem_Kind = A_Definition
                                and then Get_Node (Src_VI.Ada_Type).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (Src_VI.Ada_Type).C2)
                              then
                                 VI.Ada_Type := Src_VI.Ada_Type;
                              end if;
                           end if;
                        end;
                     end if;
                  end;

                  if LV.Kind = EK_Slice or else TI.Kind = TK_Unconstrained_Array then
                     declare
                        ND  : constant Natural := Natural'Max (1, LV.NDims);
                        DTy : constant String := Get_Arr_Desc_Type (Ctx, ND);
                     begin
                        if Is_Global then
                           declare
                              DSym : constant String := Global_Var_Sym (Ctx, DN);
                              DA   : constant String := Next_Reg (Ctx.E, "grna");
                           begin
                              Add_Global_Decl (Ctx.E, DSym, LPfx & DSym & " = global " & DTy & " = zeroinit, align 8");
                              Emit_Inst (Ctx.E, DA & " = addr " & DSym);
                              A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                                (Ctx, DA, To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, ND);
                              VI.Kind        := VK_Dyn_Array;
                              VI.Pir_Name    := To_Unbounded_String (DSym);
                              VI.Pir_Type    := To_Unbounded_String ("ptr");
                              VI.Has_Desc    := True;
                              VI.Desc_Global := To_Unbounded_String (DSym);
                              VI.NDims       := ND;
                           end;
                        else
                           VI.Kind       := VK_Uncon_Array_Param;
                           VI.Pir_Name   := LV.Reg;
                           VI.Pir_Type   := To_Unbounded_String ("ptr");
                           VI.NDims      := ND;
                           VI.First_Regs := LV.First_Regs;
                           VI.Last_Regs  := LV.Last_Regs;
                           VI.Has_Desc   := False;
                           Store_In_Capture_Frame (Ctx, DN, Decl, VI);
                        end if;
                     end;
                  elsif Is_Global then
                     declare
                        Sym : constant String := Global_Var_Sym (Ctx, DN);
                        A_R : constant String := Next_Reg (Ctx.E, "grnp");
                     begin
                        Add_Global_Decl (Ctx.E, Sym, LPfx & Sym & " = global ptr = null, align 8");
                        Emit_Inst (Ctx.E, A_R & " = addr " & Sym);
                        Emit_Inst (Ctx.E, "store.ptr " & To_String (LV.Reg) & ", " & A_R & ", align 8");
                        VI.Kind     := VK_Global_Ptr;
                        VI.Pir_Name := To_Unbounded_String (Sym);
                        VI.Pir_Type := (if TI.Kind = TK_Scalar then TI.Pir_Type else To_Unbounded_String ("ptr"));
                     end;
                  else
                     -- Local renaming: allocate `alloca ptr`, store LV.Reg into it (VK_Local_Ptr loads from alloca!)
                     declare
                        PLoc : constant String := Next_Reg (Ctx.E, "lrnp");
                        function Has_Def_Disc_Local (T : Node_Id) return Boolean is
                           FT : Node_Id;
                        begin
                           if not Node_Valid (T) or else Is_Class_Wide (T) or else not Is_Unconstrained (T) then
                              return False;
                           end if;
                           FT := Full_Type_Decl (Base_Type_Decl (T));
                           if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C1)
                             and then Get_Node (Get_Node (FT).C1).Def_Kind = A_Known_Discriminant_Part
                           then
                              declare
                                 DL : constant List_Slice := Get_Node (Get_Node (FT).C1).L1;
                              begin
                                 return List_Length (DL) > 0 and then Node_Valid (Get_Node (List_Item (DL, 1)).C2);
                              end;
                           end if;
                           return False;
                        end Has_Def_Disc_Local;
                     begin
                        Emit_Entry_Alloca (Ctx.E, PLoc & " = alloca ptr, align 8");
                        Emit_Inst (Ctx.E, "store.ptr " & To_String (LV.Reg) & ", " & PLoc & ", align 8");
                        VI.Kind     := VK_Local_Ptr;
                        VI.Pir_Name := To_Unbounded_String (PLoc);
                        VI.Pir_Type := (if TI.Kind = TK_Scalar then TI.Pir_Type else To_Unbounded_String ("ptr"));
                        Store_In_Capture_Frame (Ctx, DN, Decl, VI);
                        -- Spill constrainedness flag into Captured_Slot + 1 for nested subprograms / subunits
                        if VI.Captured_Slot > 0 and then TI.Kind = TK_Record
                          and then Has_Def_Disc_Local (VI.Ada_Type)
                          and then Length (Ctx.Cur_Frame_Reg) > 0
                          and then Length (Ctx.Cur_Frame_Type) > 0
                        then
                           declare
                              Loc_C : constant String := Next_Reg (Ctx.E, "rncon");
                              FP_C  : constant String := Next_Reg (Ctx.E, "cfsrc");
                              CVal  : constant String :=
                                (if Length (VI.Constrained_Reg) > 0 then To_String (VI.Constrained_Reg)
                                 elsif VI.Is_Constrained then "1"
                                 else "0");
                           begin
                              Emit_Entry_Alloca (Ctx.E, Loc_C & " = alloca i8, align 1");
                              Emit_Inst (Ctx.E, "store.i8 " & CVal & ", " & Loc_C & ", align 1");
                              Emit_Inst (Ctx.E, FP_C & " = field_ptr " & To_String (Ctx.Cur_Frame_Type) & ", "
                                & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (VI.Captured_Slot + 1));
                              Emit_Inst (Ctx.E, "store.ptr " & Loc_C & ", " & FP_C & ", align 8");
                           end;
                        end if;
                     end;
                  end if;

                  if Node_Valid (DN) then
                     Ctx.Vars.Include (DN, VI);
                  end if;
                  Ctx.Vars.Include (Decl, VI);
               end;
            end if;

         when An_Exception_Renaming_Declaration =>
            declare
               DN     : constant Node_Id := First_Def_Name (Decl);
               Target : Node_Id := Rec.C2;
            begin
               if Node_Valid (Target) then
                  if Node_Valid (Get_Node (Target).Sem_Def) then
                     Target := Get_Node (Target).Sem_Def;
                  elsif Node_Valid (Get_Node (Target).Sem_Decl) then
                     Target := Get_Node (Target).Sem_Decl;
                  end if;
                  declare
                     Tag : constant String := Get_Exc_Tag (Ctx, Target);
                  begin
                     if Node_Valid (DN) then
                        Ctx.Exc_Tags.Include (DN, To_Unbounded_String (Tag));
                     end if;
                     Ctx.Exc_Tags.Include (Decl, To_Unbounded_String (Tag));
                  end;
               end if;
            end;

         when A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration =>
            declare
               DN      : constant Node_Id := First_Def_Name (Decl);
               Is_Body : constant Boolean :=
                 not Rec.Is_Part_Of_Instance
                 and then Node_Valid (Rec.Sem_Decl)
                 and then Rec.Sem_Decl /= Decl
                 and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Declaration
                 and then Get_Node (Rec.Sem_Decl).Decl_Kind in
                   A_Procedure_Declaration | A_Function_Declaration;
               Target  : Node_Id := Rec.C2;
               Need_Wr : Boolean := Is_Body;
            begin
               if Node_Valid (Target) then
                  declare
                     TR : constant Node_Rec := Get_Node (Target);
                  begin
                     -- Check if renaming an attribute, enum literal, or predefined operator
                     if TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Attribute_Reference then
                        Need_Wr := True;
                     elsif Node_Valid (TR.Sem_Def)
                       and then Get_Node (TR.Sem_Def).Def_Name_Kind = A_Defining_Enumeration_Literal
                     then
                        Need_Wr := True;
                     elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2)
                       and then Node_Valid (Get_Node (TR.C2).Sem_Def)
                       and then Get_Node (Get_Node (TR.C2).Sem_Def).Def_Name_Kind = A_Defining_Enumeration_Literal
                     then
                        Need_Wr := True;
                     elsif TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Operator_Symbol then
                        -- Check if target is a predefined/implicit operator (no PIR body of its own)
                        declare
                           TD : Node_Id := TR.Sem_Decl;
                        begin
                           if not Node_Valid (TD) and then Node_Valid (TR.Sem_Def) then
                              TD := Decl_Of_Def_Name (TR.Sem_Def);
                           end if;
                           if not Node_Valid (TD)
                             or else Get_Node (TD).Is_Part_Of_Implicit
                             or else (Ctx.Sem /= null and then Get_Node (TD).Unit = Ctx.Sem.Std.Std_Unit)
                           then
                              Need_Wr := True;
                           end if;
                        end;
                     elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2)
                       and then Get_Node (TR.C2).Expr_Kind = An_Operator_Symbol
                     then
                        declare
                           TD : Node_Id := Get_Node (TR.C2).Sem_Decl;
                        begin
                           if not Node_Valid (TD) and then Node_Valid (Get_Node (TR.C2).Sem_Def) then
                              TD := Decl_Of_Def_Name (Get_Node (TR.C2).Sem_Def);
                           end if;
                           if not Node_Valid (TD)
                             or else Get_Node (TD).Is_Part_Of_Implicit
                             or else (Ctx.Sem /= null and then Get_Node (TD).Unit = Ctx.Sem.Std.Std_Unit)
                           then
                              Need_Wr := True;
                           end if;
                        end;
                     else
                        -- Check if renaming a task/protected entry or entry family member (RM 8.5.4)
                        declare
                           Probe : Node_Id := Target;
                        begin
                           if TR.Elem_Kind = An_Expression
                             and then TR.Expr_Kind in An_Indexed_Component | A_Function_Call
                             and then Node_Valid (TR.C1)
                           then
                              Probe := TR.C1;
                           end if;
                           if Node_Valid (Probe) and then Get_Node (Probe).Expr_Kind = A_Selected_Component
                             and then Node_Valid (Get_Node (Probe).C2)
                           then
                              Probe := Get_Node (Probe).C2;
                           end if;
                           if Node_Valid (Probe) then
                              declare
                                 PR : constant Node_Rec := Get_Node (Probe);
                                 TD : Node_Id := PR.Sem_Decl;
                              begin
                                 if not Node_Valid (TD) and then Node_Valid (PR.Sem_Def) then
                                    TD := Decl_Of_Def_Name (PR.Sem_Def);
                                 end if;
                                 if not Node_Valid (TD) then
                                    TD := TR.Sem_Decl;
                                    if not Node_Valid (TD) and then Node_Valid (TR.Sem_Def) then
                                       TD := Decl_Of_Def_Name (TR.Sem_Def);
                                    end if;
                                 end if;
                                 if not Node_Valid (TD) and then Node_Valid (Rec.Sem_Decl) then
                                    TD := Rec.Sem_Decl;
                                 end if;
                                 if Node_Valid (TD) and then Get_Node (TD).Decl_Kind = An_Entry_Declaration then
                                    Need_Wr := True;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;

                  if Need_Wr then
                     Emit_Subp_Renaming_Wrapper
                       (Ctx, Decl, (if Is_Body then Rec.Sem_Decl else Nil_Node_Id), Export_All);
                  else
                     if Node_Valid (Get_Node (Target).Sem_Decl) then
                        Target := Get_Node (Target).Sem_Decl;
                     elsif Node_Valid (Get_Node (Target).Sem_Def) then
                        Target := Decl_Of_Def_Name (Get_Node (Target).Sem_Def);
                     elsif Get_Node (Target).Expr_Kind = A_Selected_Component
                       and then Node_Valid (Get_Node (Target).C2)
                     then
                        if Node_Valid (Get_Node (Get_Node (Target).C2).Sem_Decl) then
                           Target := Get_Node (Get_Node (Target).C2).Sem_Decl;
                        elsif Node_Valid (Get_Node (Get_Node (Target).C2).Sem_Def) then
                           Target := Decl_Of_Def_Name (Get_Node (Get_Node (Target).C2).Sem_Def);
                        end if;
                     end if;
                     if Node_Valid (Target) then
                        declare
                           TI_Subp : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Target);
                        begin
                           Ctx.Subps.Include (Decl, TI_Subp);
                           if Node_Valid (DN) then
                              Ctx.Subps.Include (DN, TI_Subp);
                           end if;
                        end;
                     end if;
                  end if;
               end if;
            end;

         when A_Package_Renaming_Declaration
            | A_Generic_Package_Renaming_Declaration
            | A_Generic_Procedure_Renaming_Declaration
            | A_Generic_Function_Renaming_Declaration
         =>
            null;

         -- -----------------------------------------------------------------
         -- Nested Packages
         -- -----------------------------------------------------------------
         when A_Package_Declaration =>
            Emit_Decl_List (Ctx, Rec.L2, Is_Global, Export_All);
            Emit_Decl_List (Ctx, Rec.L3, Is_Global, Export_All);
            -- Link any multi-identifier deferred constants in L2 to their full constants in L3
            for I in 1 .. List_Length (Rec.L2) loop
               declare
                  D  : constant Node_Id := List_Item (Rec.L2, I);
                  DR : constant Node_Rec := Get_Node (D);
               begin
                  if DR.Elem_Kind = A_Declaration and then DR.Decl_Kind = A_Deferred_Constant_Declaration then
                     for J in 1 .. List_Length (DR.L1) loop
                        declare
                           DDN : constant Node_Id := List_Item (DR.L1, J);
                           SB  : Node_Id := Get_Node (DDN).Sem_Body;
                        begin
                           if not Node_Valid (SB) and then List_Length (DR.L1) = 1 then
                              SB := DR.Sem_Body;
                           end if;
                           if Node_Valid (SB) and then not Ctx.Vars.Contains (DDN) then
                              if Ctx.Vars.Contains (SB) then
                                 Ctx.Vars.Include (DDN, Ctx.Vars.Element (SB));
                              elsif Get_Node (SB).Elem_Kind = A_Declaration then
                                 declare
                                    My_Nm : constant String := To_Lower (Name_Text (Get_Node (DDN).Name));
                                    FL1   : constant List_Slice := Get_Node (SB).L1;
                                 begin
                                    for K in 1 .. List_Length (FL1) loop
                                       declare
                                          FDN : constant Node_Id := List_Item (FL1, K);
                                       begin
                                          if To_Lower (Name_Text (Get_Node (FDN).Name)) = My_Nm
                                            and then Ctx.Vars.Contains (FDN)
                                          then
                                             Ctx.Vars.Include (DDN, Ctx.Vars.Element (FDN));
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end;
                              end if;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end loop;

         when A_Package_Body_Declaration =>
            -- Generic package template bodies are never emitted directly (only cloned instances!),
            -- but arm their ABE flag at the generic body elaboration point (RM 3.11(14), 12.3(18)).
            if Node_Valid (Rec.Sem_Decl)
              and then Get_Node (Rec.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration
            then
               if Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
                 and then not Is_Terminated (Ctx.E)
                 and then Unit_Valid (Get_Node (Rec.Sem_Decl).Unit)
                 and then Rec.Sem_Decl /= Get_Unit (Get_Node (Rec.Sem_Decl).Unit).Unit_Decl
               then
                  declare
                     GSym : constant String := Gen_Elab_Flag_Sym (Ctx, Rec.Sem_Decl);
                     GA   : constant String := Next_Reg (Ctx.E, "gbfa");
                  begin
                     Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = global i8 = 0, align 1");
                     Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                     Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                  end;
               end if;
               return;
            end if;
            Emit_Decl_List (Ctx, Rec.L2, Is_Global, Export_All => Export_All);
            -- RM 9.2(2): tasks declared in a nested package spec/body are activated
            -- at the end of the package body's declarative part, BEFORE its statements run.
            if not Is_Terminated (Ctx.E) and then not Is_Runtime_Unit_Local (Ctx)
              and then Length (Ctx.Cur_Master_Reg) > 0
            then
               declare
                  function Var_Type_Has_Task (T : Node_Id; Depth : Natural := 0) return Boolean;

                  function Comps_Have_Task (Items : List_Slice; Depth : Natural) return Boolean is
                  begin
                     for CI in 1 .. List_Length (Items) loop
                        declare
                           C  : constant Node_Id := List_Item (Items, CI);
                           CR : constant Node_Rec := Get_Node (C);
                        begin
                           if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Component_Declaration then
                              if Node_Valid (CR.Sem_Type) and then Var_Type_Has_Task (CR.Sem_Type, Depth + 1) then
                                 return True;
                              end if;
                           elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Variant_Part then
                              for VI in 1 .. List_Length (CR.L1) loop
                                 if Comps_Have_Task (Get_Node (List_Item (CR.L1, VI)).L2, Depth + 1) then
                                    return True;
                                 end if;
                              end loop;
                           end if;
                        end;
                     end loop;
                     return False;
                  end Comps_Have_Task;

                  function Var_Type_Has_Task (T : Node_Id; Depth : Natural := 0) return Boolean is
                     FT : Node_Id;
                  begin
                     if not Node_Valid (T) or else Depth > 8 then
                        return False;
                     end if;
                     FT := Full_Type_Decl (T);
                     if not Node_Valid (FT) then
                        return False;
                     end if;
                     if Is_Task_Type (FT) then
                        return True;
                     elsif Is_Array (FT) then
                        return Var_Type_Has_Task (Array_Component_Type (FT), Depth + 1);
                     elsif Is_Record (FT) then
                        declare
                           TDef : constant Node_Id := Get_Node (FT).C2;
                        begin
                           if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
                              declare
                                 TDR     : constant Node_Rec := Get_Node (TDef);
                                 Rec_Def : Node_Id := Nil_Node_Id;
                              begin
                                 case TDR.Type_Kind is
                                    when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                                       Rec_Def := TDR.C1;
                                    when A_Derived_Record_Extension_Definition =>
                                       Rec_Def := TDR.C2;
                                    when others =>
                                       null;
                                 end case;
                                 if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                                    return Comps_Have_Task (Get_Node (Rec_Def).L1, Depth + 1);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                     return False;
                  end Var_Type_Has_Task;

                  function List_Has_Pkg_Tasks (Items : List_Slice) return Boolean is
                  begin
                     for I in 1 .. List_Length (Items) loop
                        declare
                           D  : constant Node_Id := List_Item (Items, I);
                           DR : constant Node_Rec := Get_Node (D);
                        begin
                           if DR.Elem_Kind = A_Declaration then
                              case DR.Decl_Kind is
                                 when A_Single_Task_Declaration =>
                                    return True;
                                 when A_Variable_Declaration =>
                                    if Node_Valid (DR.Sem_Type) and then Var_Type_Has_Task (DR.Sem_Type) then
                                       return True;
                                    end if;
                                 when A_Package_Declaration =>
                                    if List_Has_Pkg_Tasks (DR.L2) or else List_Has_Pkg_Tasks (DR.L3) then
                                       return True;
                                    end if;
                                 when A_Package_Body_Declaration =>
                                    if List_Has_Pkg_Tasks (DR.L2) then
                                       return True;
                                    end if;
                                 when others =>
                                    null;
                              end case;
                           end if;
                        end;
                     end loop;
                     return False;
                  end List_Has_Pkg_Tasks;

                  Pkg_Has_T : Boolean := List_Has_Pkg_Tasks (Rec.L2);
                  Dummy     : Unbounded_String;
               begin
                  if not Pkg_Has_T and then Node_Valid (Rec.Sem_Decl)
                    and then Get_Node (Rec.Sem_Decl).Decl_Kind = A_Package_Declaration
                  then
                     Pkg_Has_T :=
                       List_Has_Pkg_Tasks (Get_Node (Rec.Sem_Decl).L2)
                       or else List_Has_Pkg_Tasks (Get_Node (Rec.Sem_Decl).L3);
                  end if;
                  if Pkg_Has_T then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate", To_String (Ctx.Cur_Master_Reg), "", Dummy);
                  end if;
               end;
            end if;
            if List_Length (Rec.L3) > 0 and then not Is_Terminated (Ctx.E) then
               if List_Length (Rec.L4) > 0 then
                  declare
                     Hdl_L   : constant String := Next_Label (Ctx.E, "pkg_hdl");
                     After_L : constant String := Next_Label (Ctx.E, "pkg_ok");
                  begin
                     Ctx.Handlers.Append
                       ((Handler_Label => To_Unbounded_String (Hdl_L),
                         Current_Exn   => Null_Unbounded_String,
                         In_Handler    => False,
                         Cleanup_Depth => Cleanup_Depth (Ctx)));
                     Emit_Stmt_List (Ctx, Rec.L3);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & After_L);
                     end if;
                     Ctx.Handlers.Delete_Last;
                     Emit_Exception_Handlers (Ctx, Rec.L4, Hdl_L, After_L);
                     Emit_Label (Ctx.E, After_L);
                  end;
               else
                  Emit_Stmt_List (Ctx, Rec.L3);
               end if;
            end if;

         -- -----------------------------------------------------------------
         -- Subprograms
         -- -----------------------------------------------------------------
         when A_Procedure_Declaration | A_Function_Declaration =>
            declare
               SI : Subp_Info := Resolve_Or_Register_Subp (Ctx, Decl);
            begin
               if Is_Imported_Subp (Ctx, Decl) then
                  Ensure_Extern_Subp (Ctx, SI);
               elsif Ctx.Enable_Checks
                 and then not Is_Global
                 and then not Is_Runtime_Unit_Local (Ctx)
                 and then not Rec.Is_Abstract
                 and then not SI.Is_C_Export
                 and then not Is_Terminated (Ctx.E)
               then
                  -- Arm local Access-Before-Elaboration guard (RM 3.11(14))
                  if Length (SI.Elab_Flag) = 0 then
                     declare
                        FSym : constant String := "@__ada_ef_" & Img (Next_Sym_Id (Ctx.E));
                     begin
                        Add_Global_Decl (Ctx.E, FSym, FSym & " = global i8 = 0, align 1");
                        SI.Elab_Flag := To_Unbounded_String (FSym);
                        Ctx.Subps.Include (Decl, SI);
                        if Node_Valid (First_Def_Name (Decl)) then
                           Ctx.Subps.Include (First_Def_Name (Decl), SI);
                        end if;
                     end;
                  end if;
                  declare
                     FSym : constant String := To_String (SI.Elab_Flag);
                     Save : constant String := Next_Reg (Ctx.E, "abfs");
                     FA   : constant String := Next_Reg (Ctx.E, "abfi");
                     OldV : constant String := Next_Reg (Ctx.E, "abfo");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Save & " = alloca i8, align 1");
                     Emit_Entry_Alloca (Ctx.E, "store.i8 2, " & Save & ", align 1");
                     Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                     Emit_Inst (Ctx.E, OldV & " = load.i8 " & FA & ", align 1");
                     Emit_Inst (Ctx.E, "store.i8 " & OldV & ", " & Save & ", align 1");
                     Emit_Inst (Ctx.E, "store.i8 0, " & FA & ", align 1");
                     Push_Cleanup (Ctx, CK_Fin_List, "__elab:" & FSym & "=" & Save);
                  end;
               end if;
            end;

         when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
            -- Generic subprogram template bodies are never emitted directly (only cloned instances!)
            if Node_Valid (Rec.Sem_Decl)
              and then Get_Node (Rec.Sem_Decl).Decl_Kind in
                A_Generic_Procedure_Declaration | A_Generic_Function_Declaration
            then
               if Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
                 and then not Is_Terminated (Ctx.E)
                 and then Unit_Valid (Get_Node (Rec.Sem_Decl).Unit)
                 and then Rec.Sem_Decl /= Get_Unit (Get_Node (Rec.Sem_Decl).Unit).Unit_Decl
               then
                  declare
                     GSym : constant String := Gen_Elab_Flag_Sym (Ctx, Rec.Sem_Decl);
                     GA   : constant String := Next_Reg (Ctx.E, "gbfa");
                  begin
                     Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = global i8 = 0, align 1");
                     Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                     Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                  end;
               end if;
               return;
            end if;
            -- For library package-body / subunit subprograms, attach a deterministic exported ABE flag
            -- checked at subprogram entry and set to 1 when this body elaborates (RM 3.11(14)).
            if Is_Global and then Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
              and then Unit_Valid (Ctx.Cur_Unit)
              and then Get_Unit (Ctx.Cur_Unit).Kind in A_Package_Body | A_Package_Body_Subunit
            then
               declare
                  SI : Subp_Info := Resolve_Or_Register_Subp (Ctx, Decl);
               begin
                  if not SI.Is_C_Export and then not SI.Is_C_Import and then Length (SI.Elab_Flag) = 0 then
                     declare
                        FSym : constant String := Subp_Elab_Flag_Sym (SI);
                     begin
                        Add_Global_Decl (Ctx.E, FSym, "export " & FSym & " = global i8 = 0, align 1");
                        SI.Elab_Flag := To_Unbounded_String (FSym);
                        if Node_Valid (SI.Decl_Node) then
                           Ctx.Subps.Include (SI.Decl_Node, SI);
                        end if;
                        Ctx.Subps.Include (Decl, SI);
                     end;
                  end if;
               end;
            end if;
            A95_CG_Stmt.Emit_Subprogram_Body (Ctx, Decl, Is_Exported => Export_All);
            -- Mark subprogram body elaborated for ABE guard (RM 3.11(14))
            declare
               SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Decl);
            begin
               if Length (SI.Elab_Flag) > 0 and then not Is_Terminated (Ctx.E) then
                  declare
                     FA : constant String := Next_Reg (Ctx.E, "abfe");
                  begin
                     Emit_Inst (Ctx.E, FA & " = addr " & To_String (SI.Elab_Flag));
                     Emit_Inst (Ctx.E, "store.i8 1, " & FA & ", align 1");
                  end;
               end if;
            end;

         -- -----------------------------------------------------------------
         -- Body Stubs (separate)
         -- -----------------------------------------------------------------
         when A_Procedure_Body_Stub
            | A_Function_Body_Stub
            | A_Package_Body_Stub
            | A_Task_Body_Stub
            | A_Protected_Body_Stub
         =>
            if Node_Valid (Rec.Sem_Decl)
              and then Get_Node (Rec.Sem_Decl).Decl_Kind in
                A_Generic_Package_Declaration
                | A_Generic_Procedure_Declaration
                | A_Generic_Function_Declaration
            then
               -- Generic body stub: arm generic ABE flag at stub elaboration point; do not emit template
               if Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
                 and then not Is_Terminated (Ctx.E)
                 and then Unit_Valid (Get_Node (Rec.Sem_Decl).Unit)
                 and then Rec.Sem_Decl /= Get_Unit (Get_Node (Rec.Sem_Decl).Unit).Unit_Decl
               then
                  declare
                     GSym : constant String := Gen_Elab_Flag_Sym (Ctx, Rec.Sem_Decl);
                     GA   : constant String := Next_Reg (Ctx.E, "gbfa");
                  begin
                     Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = global i8 = 0, align 1");
                     Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                     Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                  end;
               end if;
            elsif Ctx.Sem.Subunit_Map.Contains (Decl) then
               Emit_Decl_Item (Ctx, Ctx.Sem.Subunit_Map.Element (Decl), Is_Global, Export_All);
            elsif Rec.Decl_Kind = A_Package_Body_Stub then
               -- RM 10.1.3(10): separately compiled package body subunit elaborates at its stub site!
               declare
                  Sub_ESym : constant String := "@__ada_elab_subu_" & Subunit_San_Name (Decl);
                  Dummy    : Unbounded_String;
               begin
                  Add_Extern_Func (Ctx.E, Sub_ESym, "extern func " & Sub_ESym & "() -> void cc ""c""");
                  if not Is_Terminated (Ctx.E) then
                     Emit_Call_Or_Invoke (Ctx, Sub_ESym, "", "void", Dummy);
                  end if;
               end;
            elsif Rec.Decl_Kind = A_Procedure_Body_Stub or else Rec.Decl_Kind = A_Function_Body_Stub then
               declare
                  SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Decl);
               begin
                  Ensure_Extern_Subp (Ctx, SI);
                  if Is_Global and then Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
                    and then not SI.Is_C_Export and then not SI.Is_C_Import
                    and then not Is_Terminated (Ctx.E)
                    and then Unit_Valid (Ctx.Cur_Unit)
                    and then Get_Unit (Ctx.Cur_Unit).Kind in A_Package_Body | A_Package_Body_Subunit
                  then
                     declare
                        FSym : constant String := Subp_Elab_Flag_Sym (SI);
                        FA   : constant String := Next_Reg (Ctx.E, "abfe");
                     begin
                        Add_Global_Decl (Ctx.E, FSym, "extern " & FSym & " = global i8");
                        Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                        Emit_Inst (Ctx.E, "store.i8 1, " & FA & ", align 1");
                     end;
                  end if;
               end;
            elsif Rec.Decl_Kind = A_Task_Body_Stub
              and then not Is_Global and then Ctx.Enable_Checks
              and then Node_Valid (Rec.Sem_Decl)
              and then Get_Node (Rec.Sem_Decl).Decl_Kind = A_Task_Type_Declaration
              and then not Is_Terminated (Ctx.E)
            then
               declare
                  FSym : constant String := Mangle_Name (Ctx, Rec.Sem_Decl, "ada_tef");
               begin
                  if Has_Symbol (Ctx.E, FSym) then
                     declare
                        FA : constant String := Next_Reg (Ctx.E, "tefe");
                     begin
                        Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                        Emit_Inst (Ctx.E, "store.i8 1, " & FA & ", align 1");
                     end;
                  end if;
               end;
            end if;

         -- -----------------------------------------------------------------
         -- Generics & Instantiations
         -- -----------------------------------------------------------------
         when A_Generic_Package_Declaration
            | A_Generic_Procedure_Declaration
            | A_Generic_Function_Declaration
         =>
            -- Generic templates are never emitted directly, but arm local generic ABE flags to 0
            -- when the generic has a body so repeated invocations of an enclosing subprogram re-arm it.
            if not Is_Global and then Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
              and then not Is_Terminated (Ctx.E)
              and then Ctx.Sem /= null and then Ctx.Sem.Generic_Bodies.Contains (Decl)
            then
               declare
                  GSym : constant String := Gen_Elab_Flag_Sym (Ctx, Decl);
                  Save : constant String := Next_Reg (Ctx.E, "gbfs");
                  GA   : constant String := Next_Reg (Ctx.E, "gbfi");
                  OldV : constant String := Next_Reg (Ctx.E, "gbfo");
               begin
                  Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = global i8 = 0, align 1");
                  Emit_Entry_Alloca (Ctx.E, Save & " = alloca i8, align 1");
                  Emit_Entry_Alloca (Ctx.E, "store.i8 2, " & Save & ", align 1");
                  Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                  Emit_Inst (Ctx.E, OldV & " = load.i8 " & GA & ", align 1");
                  Emit_Inst (Ctx.E, "store.i8 " & OldV & ", " & Save & ", align 1");
                  Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                  Push_Cleanup (Ctx, CK_Fin_List, "__elab:" & GSym & "=" & Save);
               end;
            end if;

         when A_Package_Instantiation
            | A_Procedure_Instantiation
            | A_Function_Instantiation
         =>
            -- RM 3.11(14), 12.3(18): check generic body ABE flag when instantiating a non-library generic
            if Ctx.Enable_Checks and then not Is_Runtime_Unit_Local (Ctx)
              and then not Is_Terminated (Ctx.E) and then Node_Valid (Rec.C1)
            then
               declare
                  GName    : constant Node_Id := Rec.C1;
                  Gen_Spec : Node_Id := Get_Node (GName).Sem_Decl;
               begin
                  if not Node_Valid (Gen_Spec) and then Node_Valid (Get_Node (GName).Sem_Def) then
                     Gen_Spec := Decl_Of_Def_Name (Get_Node (GName).Sem_Def);
                  elsif not Node_Valid (Gen_Spec)
                    and then Get_Node (GName).Expr_Kind = A_Selected_Component
                    and then Node_Valid (Get_Node (GName).C2)
                  then
                     Gen_Spec := Get_Node (Get_Node (GName).C2).Sem_Decl;
                     if not Node_Valid (Gen_Spec) and then Node_Valid (Get_Node (Get_Node (GName).C2).Sem_Def) then
                        Gen_Spec := Decl_Of_Def_Name (Get_Node (Get_Node (GName).C2).Sem_Def);
                     end if;
                  end if;
                  if Node_Valid (Gen_Spec)
                    and then Get_Node (Gen_Spec).Elem_Kind = A_Declaration
                    and then Get_Node (Gen_Spec).Decl_Kind in
                      A_Generic_Package_Declaration
                      | A_Generic_Procedure_Declaration
                      | A_Generic_Function_Declaration
                    and then Unit_Valid (Get_Node (Gen_Spec).Unit)
                    and then Gen_Spec /= Get_Unit (Get_Node (Gen_Spec).Unit).Unit_Decl
                    and then (Node_Valid (Rec.Sem_Body)
                              or else (Ctx.Sem /= null and then Ctx.Sem.Generic_Bodies.Contains (Gen_Spec)))
                  then
                     declare
                        GSym    : constant String := Gen_Elab_Flag_Sym (Ctx, Gen_Spec);
                        Same_U  : constant Boolean := Get_Node (Gen_Spec).Unit = Ctx.Cur_Unit;
                        GA      : constant String := Next_Reg (Ctx.E, "gba");
                        GV      : constant String := Next_Reg (Ctx.E, "gbv");
                        Bad     : constant String := Next_Reg (Ctx.E, "gbb");
                     begin
                        if Same_U then
                           Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = global i8 = 0, align 1");
                        else
                           Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global i8");
                        end if;
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        Emit_Inst (Ctx.E, GV & " = load.i8 " & GA & ", align 1");
                        Emit_Inst (Ctx.E, Bad & " = cmp_eq.i8 " & GV & ", 0");
                        Emit_Check_Fail_If (Ctx, Bad, Program_Error_Tag (Ctx));
                     end;
                  end if;
               end;
            end if;
            if Ctx.Sem /= null and then Has_Sem (Decl) then
               declare
                  SI_D   : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
                  FObjs  : constant Node_Vecs.Vector := SI_D.Formal_Obj_Decls;
                  FAlias : constant Node_Vecs.Vector := SI_D.Formal_Alias_Defs;
               begin
                  for FI in 1 .. Natural (FObjs.Length) loop
                     Emit_Decl_Item (Ctx, FObjs.Element (FI), Is_Global, Export_All);
                  end loop;
                  for FI in 1 .. Natural (FAlias.Length) loop
                     declare
                        AD : constant Node_Id := Decl_Of_Def_Name (FAlias.Element (FI));
                     begin
                        if Node_Valid (AD)
                          and then Get_Node (AD).Elem_Kind = A_Declaration
                          and then Get_Node (AD).Decl_Kind in
                            A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
                        then
                           Emit_Decl_Item (Ctx, AD, Is_Global, Export_All);
                        end if;
                     end;
                  end loop;
               end;
            end if;
            if Node_Valid (Rec.Sem_Decl) then
               Emit_Decl_Item (Ctx, Rec.Sem_Decl, Is_Global, Export_All);
            end if;
            if Node_Valid (Rec.Sem_Body) then
               Emit_Decl_Item (Ctx, Rec.Sem_Body, Is_Global, Export_All);
            end if;

         when others =>
            null;
      end case;
   end Emit_Decl_Item;

end A95_CG_Stmt.Decls;
