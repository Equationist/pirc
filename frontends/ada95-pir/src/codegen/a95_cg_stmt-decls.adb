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
            if Node_Valid (R.C1)
              and then Get_Node (R.C1).Elem_Kind = An_Expression
              and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
              and then Get_Node (R.C1).Attr_Kind = A_Base_Attribute
              and then not Node_Valid (R.C2)
            then
               Cur := R.C1;
            elsif Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            else
               Cur := R.C1;
            end if;
         end if;
      end;
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Cur);
      begin
         if R.Elem_Kind = An_Expression and then R.Expr_Kind = An_Attribute_Reference
           and then R.Attr_Kind = A_Base_Attribute
           and then Node_Valid (R.C1)
         then
            return Base_Type_Decl (Resolve_Type_Mark_Local (R.C1));
         elsif R.Elem_Kind = A_Declaration then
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

   -- RM 3.7(9): True only if T (or an ancestor record type) has known
   -- discriminants with default expressions.
   function Has_Default_Discs_Local (T : Node_Id) return Boolean is
      Cur : Node_Id := T;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            FT : constant Node_Id := Full_Type_Decl (Cur);
         begin
            exit when not Node_Valid (FT);
            declare
               FR : constant Node_Rec := Get_Node (FT);
            begin
               if Node_Valid (FR.C1)
                 and then Get_Node (FR.C1).Def_Kind = A_Known_Discriminant_Part
                 and then List_Length (Get_Node (FR.C1).L1) > 0
               then
                  declare
                     DS : constant Node_Id := List_Item (Get_Node (FR.C1).L1, 1);
                  begin
                     return Node_Valid (Get_Node (DS).C2);
                  end;
               elsif Node_Valid (FR.C2)
                 and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (FR.C2).C1)
               then
                  declare
                     PSub : constant Node_Id := Get_Node (FR.C2).C1;
                     Nxt  : constant Node_Id := Resolve_Type_Mark_Local (PSub);
                  begin
                     exit when not Node_Valid (Nxt) or else Nxt = Cur or else Nxt = FT;
                     Cur := Nxt;
                  end;
               else
                  return False;
               end if;
            end;
         end;
      end loop;
      return False;
   end Has_Default_Discs_Local;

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
      -- RM 3.5(15): Unconstrained T'Base subtype mark denotes the unconstrained base subtype
      if Node_Valid (Get_Node (Decl).C1) then
         declare
            C1N  : constant Node_Id  := Get_Node (Decl).C1;
            C1R  : constant Node_Rec := Get_Node (C1N);
            Mark : Node_Id := C1N;
         begin
            if C1R.Elem_Kind = A_Definition and then C1R.Def_Kind = A_Subtype_Indication
              and then not Node_Valid (C1R.C2) and then Node_Valid (C1R.C1)
            then
               Mark := C1R.C1;
            end if;
            if Node_Valid (Mark)
              and then Get_Node (Mark).Elem_Kind = An_Expression
              and then Get_Node (Mark).Expr_Kind = An_Attribute_Reference
              and then Get_Node (Mark).Attr_Kind = A_Base_Attribute
              and then Node_Valid (Get_Node (Mark).C1)
            then
               return Base_Type_Decl (Resolve_Type_Mark_Local (Get_Node (Mark).C1));
            end if;
         end;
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

   function Is_Base_Attr_Obj (Decl : Node_Id) return Boolean is
      C1N : Node_Id;
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      C1N := Get_Node (Decl).C1;
      if not Node_Valid (C1N) then
         return False;
      end if;
      declare
         C1R  : constant Node_Rec := Get_Node (C1N);
         Mark : Node_Id := C1N;
      begin
         if C1R.Elem_Kind = A_Definition and then C1R.Def_Kind = A_Subtype_Indication then
            if Node_Valid (C1R.C2) then
               return False;
            end if;
            Mark := C1R.C1;
         end if;
         return Node_Valid (Mark)
           and then Get_Node (Mark).Elem_Kind = An_Expression
           and then Get_Node (Mark).Expr_Kind = An_Attribute_Reference
           and then Get_Node (Mark).Attr_Kind = A_Base_Attribute;
      end;
   end Is_Base_Attr_Obj;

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
      Info    : Sem_Info_Rec;
      Multi_I : constant Boolean :=
        Node_Valid (Decl) and then List_Length (Get_Node (Decl).L1) > 1;
   begin
      if Ctx.Sem = null then
         return Info;
      end if;
      if Node_Valid (Decl) and then Has_Sem (Decl) then
         Info := Get_Sem (Ctx.Sem.all, Decl);
         -- RM 3.3.1(7): In a multi-identifier object declaration (`C, PTR : Ptr := null;`),
         -- per-object representation clauses (`for PTR use at ...;`, `'Alignment`, `Import`,
         -- `Export`) apply ONLY to the named identifier DN, never to sibling identifiers!
         if Multi_I then
            Info.Has_Address  := False;
            Info.Address_Expr := Nil_Node_Id;
            Info.Has_Align    := False;
            Info.Align_Bytes  := 0;
            Info.Is_Imported  := False;
            Info.Is_Exported  := False;
            Info.Link_Name    := Null_Unbounded_String;
         end if;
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
            if DI.Has_Align then
               Info.Has_Align   := True;
               Info.Align_Bytes := DI.Align_Bytes;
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
      Field_Off  : Natural := 0;
      Pir_Ty     : Unbounded_String;
      Align      : Natural := 1;
      Is_Uns     : Boolean := False;
      Exp64      : Unbounded_String;
      FE         : Field_Entry;
      Byte_Size  : Natural := 0;
      Needs_Sext : Boolean := False;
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
               -- RM 3.4(6), 3.7(18): If the derived type declares its own
               -- known_discriminant_part, the parent subtype indication's
               -- discriminant constraint constrains the parent view, not objects
               -- of the derived type itself.
               if Node_Valid (CR.C1)
                 and then Get_Node (CR.C1).Def_Kind = A_Known_Discriminant_Part
               then
                  exit;
               end if;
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
                  declare
                     Needs_Sext : Boolean := not (DTI.Is_Unsigned or else DTI.Is_Float);
                  begin
                     if Needs_Sext and then Ctx.Sem /= null and then Node_Valid (DT) and then Has_Sem (DT) then
                        declare
                           SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DT);
                        begin
                           if SI.Has_Static_Lo then
                              if SI.Static_Lo.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val) then
                                 Needs_Sext := A95_Univ.To_I64 (SI.Static_Lo.Int_Val) < 0;
                              elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum then
                                 Needs_Sext := False;
                              end if;
                           end if;
                        end;
                     end if;
                     Out_Discs.Append
                       ((Field_Off  => FE.Byte_Offset,
                         Pir_Ty     => To_Unbounded_String (DPir),
                         Align      => DAln,
                         Is_Uns     => DTI.Is_Unsigned,
                         Exp64      => Val64,
                         FE         => FE,
                         Byte_Size  => DTI.Byte_Size,
                         Needs_Sext => Needs_Sext));
                  end;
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
            FP         : Unbounded_String;
            Act64      : Unbounded_String;
            Neq        : constant String := Next_Reg (Ctx.E, "odn");
            SP         : constant String := To_String (D.Pir_Ty);
            Is_Sub_BF  : constant Boolean :=
              D.FE.Has_Explicit_Offset
              and then D.FE.Bit_Size > 0
              and then D.FE.Bit_Size <= 64
              and then (D.FE.Bit_Offset /= 0
                        or else D.FE.Bit_Size not in 8 | 16 | 32 | 64
                        or else (D.Byte_Size > 0 and then D.FE.Bit_Size < D.Byte_Size * 8));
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
            if Is_Sub_BF then
               declare
                  Eff_Bits : constant Natural     := Natural'Min (64, D.FE.Bit_Size);
                  Mask     : constant Unsigned_64 :=
                    (if Eff_Bits >= 64 then Unsigned_64'Last
                     else Shift_Left (Unsigned_64 (1), Eff_Bits) - 1);
                  Mask_I64 : constant Integer_64  :=
                    (if Eff_Bits >= 64 then -1 else Integer_64 (Mask));
                  Msk_R    : constant String      := Emit_Int_Const (Ctx, Mask_I64, "i64", "odbm");
                  Eff_Span : constant Natural     :=
                    Natural'Max (D.FE.Field_Size, (D.FE.Bit_Offset + Eff_Bits + 7) / 8);
                  Val64    : Unbounded_String;
               begin
                  if Eff_Span > 8 and then D.FE.Bit_Offset > 0 then
                     declare
                        Lo64 : constant String := Next_Reg (Ctx.E, "odl64");
                        Hi_P : constant String := Next_Reg (Ctx.E, "odhp");
                        Hi_B : constant String := Next_Reg (Ctx.E, "odhb");
                        Hi64 : constant String := Next_Reg (Ctx.E, "odh64");
                        Sh_L : constant String := Next_Reg (Ctx.E, "odsl");
                        Sh_H : constant String := Next_Reg (Ctx.E, "odsh");
                        Comb : constant String := Next_Reg (Ctx.E, "odcb");
                        V_M  : constant String := Next_Reg (Ctx.E, "odv");
                     begin
                        Emit_Inst (Ctx.E, Lo64 & " = load.i64 " & To_String (FP) & ", align 1");
                        Emit_Inst (Ctx.E, Hi_P & " = ptr_add.i64 " & To_String (FP) & ", 8");
                        Emit_Inst (Ctx.E, Hi_B & " = load.i8 " & Hi_P & ", align 1");
                        Emit_Inst (Ctx.E, Hi64 & " = zext.i64 " & Hi_B);
                        Emit_Inst (Ctx.E, Sh_L & " = shr.i64 " & Lo64 & ", " & Img (D.FE.Bit_Offset));
                        Emit_Inst (Ctx.E, Sh_H & " = shl.i64 " & Hi64 & ", " & Img (64 - D.FE.Bit_Offset));
                        Emit_Inst (Ctx.E, Comb & " = or.i64 " & Sh_L & ", " & Sh_H);
                        if Eff_Bits < 64 then
                           Emit_Inst (Ctx.E, V_M & " = and.i64 " & Comb & ", " & Msk_R);
                           Val64 := To_Unbounded_String (V_M);
                        else
                           Val64 := To_Unbounded_String (Comb);
                        end if;
                     end;
                  else
                     declare
                        Raw64 : constant String := Next_Reg (Ctx.E, "odbr");
                        Sh    : constant String := Next_Reg (Ctx.E, "odbsh");
                        V_M   : constant String := Next_Reg (Ctx.E, "odv");
                     begin
                        if Eff_Span <= 1 then
                           declare
                              B : constant String := Next_Reg (Ctx.E, "odbb");
                           begin
                              Emit_Inst (Ctx.E, B & " = load.i8 " & To_String (FP) & ", align 1");
                              Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & B);
                           end;
                        elsif Eff_Span <= 2 then
                           declare
                              H : constant String := Next_Reg (Ctx.E, "odbh");
                           begin
                              Emit_Inst (Ctx.E, H & " = load.i16 " & To_String (FP) & ", align 1");
                              Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & H);
                           end;
                        elsif Eff_Span <= 4 then
                           declare
                              W : constant String := Next_Reg (Ctx.E, "odbw");
                           begin
                              Emit_Inst (Ctx.E, W & " = load.i32 " & To_String (FP) & ", align 1");
                              Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & W);
                           end;
                        else
                           Emit_Inst (Ctx.E, Raw64 & " = load.i64 " & To_String (FP) & ", align 1");
                        end if;

                        if D.FE.Bit_Offset > 0 then
                           Emit_Inst (Ctx.E, Sh & " = shr.i64 " & Raw64 & ", " & Img (D.FE.Bit_Offset));
                        else
                           Emit_Inst (Ctx.E, Sh & " = add.i64 " & Raw64 & ", 0");
                        end if;
                        if Eff_Bits < 64 then
                           Emit_Inst (Ctx.E, V_M & " = and.i64 " & Sh & ", " & Msk_R);
                           Val64 := To_Unbounded_String (V_M);
                        else
                           Val64 := To_Unbounded_String (Sh);
                        end if;
                     end;
                  end if;

                  if Eff_Bits < 64 and then D.Needs_Sext then
                     declare
                        S_Amt : constant Natural := 64 - Eff_Bits;
                        Sl    : constant String  := Next_Reg (Ctx.E, "odbsl");
                        Sr    : constant String  := Next_Reg (Ctx.E, "odbsr");
                     begin
                        Emit_Inst (Ctx.E, Sl & " = shl.i64 " & To_String (Val64) & ", " & Img (S_Amt));
                        Emit_Inst (Ctx.E, Sr & " = sar.i64 " & Sl & ", " & Img (S_Amt));
                        Act64 := To_Unbounded_String (Sr);
                     end;
                  else
                     Act64 := Val64;
                  end if;
               end;
            else
               declare
                  Raw : constant String  := Next_Reg (Ctx.E, "odv");
                  Al  : constant Natural := (if D.FE.Has_Explicit_Offset then 1 else D.Align);
               begin
                  Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & To_String (FP) & ", align " & Img (Al));
                  Act64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, SP, D.Is_Uns));
               end;
            end if;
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

      procedure Check_Against_Index_Subtype (Idx_T : Node_Id; D : Positive) is
      begin
         if not Node_Valid (Idx_T) or else Is_Terminated (Ctx.E) then
            return;
         end if;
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
      end Check_Against_Index_Subtype;

      Arr_Base : Node_Id := Nil_Node_Id;
   begin
      if not Ctx.Enable_Checks or else Is_Terminated (Ctx.E) then
         return;
      end if;
      if Node_Valid (Obj_Type) then
         if Get_Node (Obj_Type).Elem_Kind = A_Definition
           and then Get_Node (Obj_Type).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (Obj_Type).C1)
         then
            Arr_Base := Base_Type_Decl (Resolve_Type_Mark_Local (Get_Node (Obj_Type).C1));
         else
            Arr_Base := Base_Type_Decl (Obj_Type);
         end if;
      end if;
      for D in 1 .. ND loop
         declare
            Base_Idx_T : constant Node_Id :=
              (if Node_Valid (Arr_Base) then Array_Index_Type (Arr_Base, D) else Nil_Node_Id);
            Dim_Idx_T  : constant Node_Id := TI.Dims (D).Idx_Type;
         begin
            -- RM 3.6.1(7): First check non-null index bounds against the array type's own
            -- index subtype (e.g. `INT_10` for `V : A (INT_9_11)`), then also against any
            -- discrete subtype mark written in the index constraint itself (e.g. `MID_WEEK`).
            if Node_Valid (Base_Idx_T) then
               Check_Against_Index_Subtype (Base_Idx_T, D);
            end if;
            if Node_Valid (Dim_Idx_T) and then Dim_Idx_T /= Base_Idx_T then
               Check_Against_Index_Subtype (Dim_Idx_T, D);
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
                     -- RM 3.6.1(7): If discrete range is `Subtype_Mark range Lo .. Hi`,
                     -- check compatibility with Subtype_Mark as well as the array's index subtype.
                     if Node_Valid (Rng_N)
                       and then Get_Node (Rng_N).Elem_Kind = A_Definition
                       and then Get_Node (Rng_N).Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                       and then Get_Node (Rng_N).Disc_Range_Kind = A_Discrete_Subtype_Indication
                       and then Node_Valid (Get_Node (Rng_N).C1)
                       and then Node_Valid (Get_Node (Rng_N).C2)
                     then
                        declare
                           Sub_T   : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Rng_N).C1);
                           Sub_Uns : constant Boolean :=
                             Node_Valid (Sub_T) and then Get_Type_Info (Ctx, Sub_T).Is_Unsigned
                             and then not Get_Type_Info (Ctx, Sub_T).Has_Enum_Rep;
                        begin
                           if Node_Valid (Sub_T) then
                              Emit_Range_Compat_Check
                                (Ctx, Sub_T, To_String (RLo), To_String (RHi), To_String (RPir), Sub_Uns);
                           end if;
                        end;
                     end if;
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
                  Num_Sel : constant Natural  :=
                    (if AR.Elem_Kind = An_Association and then List_Length (AR.L1) >= 1
                     then List_Length (AR.L1)
                     else 1);
               begin
                  -- RM 3.7.1(12): Evaluate Expr_N once for each discriminant name in AR.L1.
                  for SI_Idx in 1 .. Num_Sel loop
                     declare
                        Sel_N : constant Node_Id :=
                          (if AR.Elem_Kind = An_Association and then List_Length (AR.L1) >= 1
                           then List_Item (AR.L1, SI_Idx)
                           elsif AR.Elem_Kind = An_Association and then Node_Valid (AR.C1)
                           then AR.C1
                           else Nil_Node_Id);
                        D_Idx : Natural := 0;
                     begin
                        if Node_Valid (Sel_N) then
                           declare
                              Want : constant String := To_Lower (Name_Text (Get_Node (Sel_N).Name));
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
                           D_Type  : constant Node_Id  :=
                             (if D_Idx > 0 then Disc_Types.Element (D_Idx) else Nil_Node_Id);
                           Is_Unbound_Disc : Boolean := False;
                        begin
                           -- RM 3.7(18): Discriminant-to-discriminant correspondence in derived
                           -- record types (e.g. `type Child (D2 : Index) is new Parent (D1 => D2);`)
                           -- references a formal discriminant of the derived type, not a runtime value.
                           if Node_Valid (Expr_N) and then Get_Node (Expr_N).Expr_Kind = An_Identifier then
                              declare
                                 EDef  : constant Node_Id := Get_Node (Expr_N).Sem_Def;
                                 EDecl : constant Node_Id :=
                                   (if Node_Valid (EDef) then Decl_Of_Def_Name (EDef) else Nil_Node_Id);
                              begin
                                 if Node_Valid (EDecl)
                                   and then Get_Node (EDecl).Elem_Kind = A_Declaration
                                   and then Get_Node (EDecl).Decl_Kind = A_Discriminant_Specification
                                   and then not Ctx.Vars.Contains (EDef)
                                 then
                                    Is_Unbound_Disc := True;
                                 end if;
                              end;
                           end if;

                           if not Is_Unbound_Disc then
                              declare
                                 EV    : constant Expr_Val := Emit_Expr (Ctx, Expr_N, D_Type);
                                 DTI   : constant Type_Info :=
                                   (if Node_Valid (D_Type) then Get_Type_Info (Ctx, D_Type) else Get_Type_Info (Ctx, EV.Ada_Type));
                                 Val64 : Unbounded_String;
                              begin
                                 if Length (EV.Reg) > 0 and then Length (EV.Pir_Type) > 0 then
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
                                    if Node_Valid (Sel_N) then
                                       Save_Dyn_Subtype_Bounds
                                         (Ctx, Sel_N, Nil_Node_Id, Val64, Val64, "i64", 8,
                                          Is_Global, Export_All, Is_Subtype => False, Sym_Hint => Sym_Hint);
                                    end if;
                                    if SI_Idx = 1 then
                                       Save_Dyn_Subtype_Bounds
                                         (Ctx, Assoc_N, Nil_Node_Id, Val64, Val64, "i64", 8,
                                          Is_Global, Export_All, Is_Subtype => False, Sym_Hint => Sym_Hint);
                                    end if;
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end loop;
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
      Def_N : Node_Id := Arr_Def;
   begin
      if Is_Terminated (Ctx.E) or else not Node_Valid (Def_N) then
         return;
      end if;
      -- Unwrap synthetic anonymous array type declaration to its A_Constrained_Array_Definition
      if Get_Node (Def_N).Elem_Kind = A_Declaration and then Node_Valid (Get_Node (Def_N).C2) then
         Def_N := Get_Node (Def_N).C2;
      end if;
      if Get_Node (Def_N).Elem_Kind = A_Definition
        and then Get_Node (Def_N).Def_Kind = A_Type_Definition
        and then Get_Node (Def_N).Type_Kind in
          A_Constrained_Array_Definition | An_Unconstrained_Array_Definition
        and then Node_Valid (Get_Node (Def_N).C1)
      then
         declare
            CDef_N  : constant Node_Id := Get_Node (Def_N).C1;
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

   -- RM 7.6(17.1) / AI-83: Return True when Expr is a pure aggregate (unwrapping parens/
   -- qualification) whose controlled subcomponent/element expressions are themselves aggregates
   -- (not function calls or object copies whose temporaries still need Adjust).
   function Is_Aggregate_Init
     (Ctx  : in out A95_CG_State.Context;
      Expr : Node_Id) return Boolean
   is
      Cur : Node_Id := Expr;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            exit when R.Elem_Kind /= An_Expression;
            case R.Expr_Kind is
               when A_Parenthesized_Expression =>
                  Cur := R.C1;
               when A_Qualified_Expression =>
                  Cur := R.C2;
               when A_Record_Aggregate
                  | An_Extension_Aggregate
                  | A_Positional_Array_Aggregate
                  | A_Named_Array_Aggregate
               =>
                  for I in 1 .. List_Length (R.L1) loop
                     declare
                        Assoc : constant Node_Id := List_Item (R.L1, I);
                        AR    : constant Node_Rec := Get_Node (Assoc);
                        Val_E : constant Node_Id :=
                          (if AR.Elem_Kind = An_Association then AR.C2 else Assoc);
                     begin
                        if Node_Valid (Val_E) then
                           declare
                              VT : constant Node_Id := Get_Node (Val_E).Sem_Type;
                           begin
                              if Node_Valid (VT)
                                and then Has_Controlled_Parts_Local (Ctx, VT)
                                and then not Is_Aggregate_Init (Ctx, Val_E)
                              then
                                 return False;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
                  return True;
               when others =>
                  return False;
            end case;
         end;
      end loop;
      return False;
   end Is_Aggregate_Init;

   procedure Emit_Dyn_Array_Elem_Init_Loop
     (Ctx         : in out A95_CG_State.Context;
      Dst_Ptr     : String;
      Src_Ptr     : String;
      Tot_Elems   : String;
      Elem_Type   : Node_Id;
      Elem_Sz     : Natural;
      Elem_Aln    : Natural;
      Has_Src     : Boolean;
      Is_Agg_Init : Boolean := False)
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
            if Is_Agg_Init then
               if Elem_Sz > 0 then
                  Emit_Inst (Ctx.E, "memcpy " & DP & ", " & SP & ", " & Img (Elem_Sz) & ", align " & Img (Natural'Max (1, Elem_Aln)));
               end if;
               A95_CG_Expr.Composite.Emit_Register_Finalizer (Ctx, DP, Elem_Type);
            else
               Src_EV.Kind     := EK_Addr;
               Src_EV.Reg      := To_Unbounded_String (SP);
               Src_EV.Pir_Type := To_Unbounded_String ("ptr");
               Src_EV.Ada_Type := Elem_Type;
               Src_EV.Align    := Elem_Aln;
               A95_CG_Expr.Composite.Emit_Copy_Composite
                 (Ctx, DP, Src_EV, Elem_Type, Is_Assign => False, Register_Fin => True);
            end if;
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
      Is_Predef_Tag_Eq : Boolean := False;
      Tag_Eq_Is_Neq    : Boolean := False;
      Tag_Eq_Rec_T     : Node_Id := Nil_Node_Id;
      Tag_Eq_Stmts     : Node_Vecs.Vector;

      function Alloc_Node (R : Node_Rec) return Node_Id is
         N  : constant Node_Id := New_Node (R.Unit, R.Elem_Kind);
         NR : Node_Rec := R;
      begin
         NR.Id := N;
         Set_Node (N, NR);
         return N;
      end Alloc_Node;

      procedure Build_Predef_Tagged_Eq_Stmts (Rec_T : Node_Id; Is_Neq : Boolean) is
         Bool_T : constant Node_Id :=
           (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Ret_T);
         P1_Id  : constant Node_Id := Args_V.Element (1);
         P2_Id  : constant Node_Id := Args_V.Element (2);

         function Make_Bool_Lit (Val : Boolean) return Node_Id is
            BR : Node_Rec;
         begin
            BR.Elem_Kind := An_Expression;
            BR.Expr_Kind := An_Identifier;
            BR.Sem_Def   := (if Ctx.Sem /= null then
                               (if Val then Ctx.Sem.Std.True_Lit else Ctx.Sem.Std.False_Lit)
                             else Nil_Node_Id);
            BR.Sem_Type  := Bool_T;
            BR.Unit      := Rec.Unit;
            return Alloc_Node (BR);
         end Make_Bool_Lit;

         procedure Append_Comp_Cmp (Comp_Def : Node_Id; Comp_T : Node_Id) is
            S1_C2, S2_C2, Sel1, Sel2, Op_N, A1, A2, Cmp_Call, Ret_F, Path_N, If_N : Node_Id;
            R : Node_Rec;
            As_V : Node_Vecs.Vector;
         begin
            if not Node_Valid (Comp_Def) or else not Node_Valid (Comp_T) then
               return;
            end if;
            R := (others => <>);
            R.Elem_Kind := An_Expression;
            R.Expr_Kind := An_Identifier;
            R.Name      := Get_Node (Comp_Def).Name;
            R.Sem_Def   := Comp_Def;
            R.Sem_Type  := Comp_T;
            R.Unit      := Rec.Unit;
            S1_C2 := Alloc_Node (R);
            S2_C2 := Alloc_Node (R);

            R := (others => <>);
            R.Elem_Kind := An_Expression;
            R.Expr_Kind := A_Selected_Component;
            R.C1        := P1_Id;
            R.C2        := S1_C2;
            R.Sem_Type  := Comp_T;
            R.Unit      := Rec.Unit;
            Sel1 := Alloc_Node (R);

            R.C1        := P2_Id;
            R.C2        := S2_C2;
            Sel2 := Alloc_Node (R);

            R := (others => <>);
            R.Elem_Kind := An_Expression;
            R.Expr_Kind := An_Operator_Symbol;
            R.Op_Kind   := A_Not_Equal_Operator;
            R.Unit      := Rec.Unit;
            Op_N := Alloc_Node (R);

            R := (others => <>);
            R.Elem_Kind  := An_Association;
            R.Assoc_Kind := A_Parameter_Association;
            R.C2         := Sel1;
            R.Unit       := Rec.Unit;
            A1 := Alloc_Node (R);
            R.C2         := Sel2;
            A2 := Alloc_Node (R);
            As_V.Append (A1);
            As_V.Append (A2);

            R := (others => <>);
            R.Elem_Kind      := An_Expression;
            R.Expr_Kind      := A_Function_Call;
            R.C1             := Op_N;
            R.L1             := Make_List (As_V);
            R.Is_Prefix_Call := False;
            R.Sem_Type       := Bool_T;
            R.Unit           := Rec.Unit;
            Cmp_Call := Alloc_Node (R);

            R := (others => <>);
            R.Elem_Kind := A_Statement;
            R.Stmt_Kind := A_Return_Statement;
            R.C1        := Make_Bool_Lit (Is_Neq);
            R.Unit      := Rec.Unit;
            Ret_F := Alloc_Node (R);

            R := (others => <>);
            R.Elem_Kind := A_Path;
            R.Path_Kind := An_If_Path;
            R.C1        := Cmp_Call;
            R.L1        := Make_List_1 (Ret_F);
            R.Unit      := Rec.Unit;
            Path_N := Alloc_Node (R);

            R := (others => <>);
            R.Elem_Kind := A_Statement;
            R.Stmt_Kind := An_If_Statement;
            R.L1        := Make_List_1 (Path_N);
            R.Unit      := Rec.Unit;
            If_N := Alloc_Node (R);
            Tag_Eq_Stmts.Append (If_N);
         end Append_Comp_Cmp;

         Chain : Node_Vecs.Vector;
         Cur_T : Node_Id := Full_Type_Decl (Base_Type_Decl (Rec_T));
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur_T);
            Chain.Append (Cur_T);
            declare
               CR : constant Node_Rec := Get_Node (Cur_T);
            begin
               if Node_Valid (CR.C2) and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (CR.C2).Type_Kind in
                   A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                 and then Node_Valid (Get_Node (CR.C2).C1)
               then
                  declare
                     Nxt : constant Node_Id :=
                       Full_Type_Decl (Base_Type_Decl (Resolve_Type_Mark_Local (Get_Node (CR.C2).C1)));
                  begin
                     exit when not Node_Valid (Nxt) or else Nxt = Cur_T;
                     Cur_T := Nxt;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;

         for CI in reverse 1 .. Natural (Chain.Length) loop
            declare
               RN  : constant Node_Id  := Chain.Element (CI);
               RNR : constant Node_Rec := Get_Node (RN);
               RD  : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (RNR.C1) and then Get_Node (RNR.C1).Def_Kind = A_Known_Discriminant_Part then
                  declare
                     DL : constant List_Slice := Get_Node (RNR.C1).L1;
                  begin
                     for DI in 1 .. List_Length (DL) loop
                        declare
                           DS  : constant Node_Id  := List_Item (DL, DI);
                           DSR : constant Node_Rec := Get_Node (DS);
                           DT  : constant Node_Id  := Resolve_Type_Mark_Local (DSR.C1);
                        begin
                           for DJ in 1 .. List_Length (DSR.L1) loop
                              Append_Comp_Cmp (List_Item (DSR.L1, DJ), DT);
                           end loop;
                        end;
                     end loop;
                  end;
               end if;
               if Node_Valid (RNR.C2) and then Get_Node (RNR.C2).Def_Kind = A_Type_Definition then
                  if Get_Node (RNR.C2).Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                     RD := Get_Node (RNR.C2).C1;
                  elsif Get_Node (RNR.C2).Type_Kind = A_Derived_Record_Extension_Definition then
                     RD := Get_Node (RNR.C2).C2;
                  end if;
               end if;
               if Node_Valid (RD) and then Get_Node (RD).Def_Kind = A_Record_Definition then
                  declare
                     CL : constant List_Slice := Get_Node (RD).L1;
                  begin
                     for K in 1 .. List_Length (CL) loop
                        declare
                           CN  : constant Node_Id  := List_Item (CL, K);
                           CNR : constant Node_Rec := Get_Node (CN);
                        begin
                           if CNR.Elem_Kind = A_Declaration and then CNR.Decl_Kind = A_Component_Declaration then
                              for M in 1 .. List_Length (CNR.L1) loop
                                 declare
                                    CDN : constant Node_Id := List_Item (CNR.L1, M);
                                    CT  : Node_Id := Get_Node (CDN).Sem_Type;
                                 begin
                                    if not Node_Valid (CT) then
                                       CT := CNR.Sem_Type;
                                    end if;
                                    if not Node_Valid (CT) and then Node_Valid (CNR.C1) then
                                       CT := Resolve_Type_Mark_Local (CNR.C1);
                                    end if;
                                    Append_Comp_Cmp (CDN, CT);
                                 end;
                              end loop;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end loop;

         declare
            Ret_Ok : Node_Rec;
         begin
            Ret_Ok.Elem_Kind := A_Statement;
            Ret_Ok.Stmt_Kind := A_Return_Statement;
            Ret_Ok.C1        := Make_Bool_Lit (not Is_Neq);
            Ret_Ok.Unit      := Rec.Unit;
            Tag_Eq_Stmts.Append (Alloc_Node (Ret_Ok));
         end;
      end Build_Predef_Tagged_Eq_Stmts;
   begin
      -- Check if Target_E is an enumeration or character literal
      if Node_Valid (TR.Sem_Def)
        and then Get_Node (TR.Sem_Def).Def_Name_Kind in
          A_Defining_Enumeration_Literal | A_Defining_Character_Literal
      then
         Is_Enum := True;
      elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2)
        and then Node_Valid (Get_Node (TR.C2).Sem_Def)
        and then Get_Node (Get_Node (TR.C2).Sem_Def).Def_Name_Kind in
          A_Defining_Enumeration_Literal | A_Defining_Character_Literal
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

      -- RM 8.5.4: Detect a renaming of predefined "=" or "/=" for a tagged record type
      -- (which may be overridden later in the private part, e.g. C854001!). Emit direct
      -- component-wise predefined equality so the wrapper never invokes a later user override.
      if Is_Func and then not Node_Valid (Spec_D) and then Natural (Args_V.Length) = 2 then
         declare
            Op_Node : constant Node_Id :=
              (if TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Operator_Symbol then Target_E
               elsif TR.Elem_Kind = An_Expression and then TR.Expr_Kind = A_Selected_Component
                 and then Node_Valid (TR.C2)
                 and then Get_Node (TR.C2).Expr_Kind = An_Operator_Symbol
               then TR.C2
               else Nil_Node_Id);
         begin
            if Node_Valid (Op_Node) then
               declare
                  ORec  : constant Node_Rec := Get_Node (Op_Node);
                  Op_Nm : constant String   := To_Lower (Name_Text (ORec.Name));
                  TD    : Node_Id := ORec.Sem_Decl;
                  P1_T  : constant Node_Id := Get_Node (Args_V.Element (1)).Sem_Type;
               begin
                  if not Node_Valid (TD) and then Node_Valid (ORec.Sem_Def) then
                     TD := Decl_Of_Def_Name (ORec.Sem_Def);
                  end if;
                  if (ORec.Op_Kind in An_Equal_Operator | A_Not_Equal_Operator
                      or else Op_Nm = """=""" or else Op_Nm = """/=""")
                    and then (not Node_Valid (TD)
                              or else (not Get_Node (TD).Is_Implicit_Neq
                                       and then (Get_Node (TD).Is_Part_Of_Implicit
                                                 or else Get_Node (TD).Is_Predefined)))
                    and then Node_Valid (P1_T)
                    and then Get_Type_Info (Ctx, P1_T).Kind = TK_Record
                    and then (Get_Type_Info (Ctx, P1_T).Is_Tagged or else Is_Tagged (P1_T))
                  then
                     Is_Predef_Tag_Eq := True;
                     Tag_Eq_Is_Neq    := (ORec.Op_Kind = A_Not_Equal_Operator or else Op_Nm = """/=""");
                     Tag_Eq_Rec_T     := P1_T;
                  end if;
               end;
            end if;
         end;
      end if;

      if Is_Predef_Tag_Eq then
         Build_Predef_Tagged_Eq_Stmts (Tag_Eq_Rec_T, Tag_Eq_Is_Neq);
      elsif Is_Func then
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
         if Is_Predef_Tag_Eq then
            BR.L4 := Make_List (Tag_Eq_Stmts);
         else
            BR.L4 := Make_List_1 (Stmt_N);
         end if;
         BR.Parent    := Rec.Parent;
         BR.Unit      := Rec.Unit;
         -- Link Body_N to Spec_D (renaming-as-body) or Decl (standalone renaming wrapper)
         -- so Canonicalize_Body_Or_Stub maps Body_N to Decl's exact PIR symbol (no _h1!).
         BR.Sem_Decl  := (if Node_Valid (Spec_D) then Spec_D else Decl);
         Body_N := Alloc_Node (BR);
      end;

      -- RM 8.5.4(8.a) / AI95-00064: A renaming-as-body requires an elaboration check
      -- even if the renamed subprogram itself has already been elaborated.
      if Node_Valid (Spec_D) and then Ctx.Enable_Checks
        and then not Is_Runtime_Unit_Local (Ctx)
        and then Unit_Valid (Ctx.Cur_Unit)
        and then Get_Unit (Ctx.Cur_Unit).Kind in A_Package_Body | A_Package_Body_Subunit
        and then not Get_Unit (Ctx.Cur_Unit).Is_Pure
      then
         declare
            SI : Subp_Info := Resolve_Or_Register_Subp (Ctx, Body_N);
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
                  Ctx.Subps.Include (Spec_D, SI);
                  Ctx.Subps.Include (Body_N, SI);
               end;
            end if;
         end;
      end if;

      A95_CG_Stmt.Emit_Subprogram_Body (Ctx, Body_N, Is_Exported => Export_All);

      -- For a predefined tagged "=" / "/=" renaming wrapper, link Decl.Sem_Decl to
      -- the concrete non-implicit wrapper body so callers do not bypass the wrapper
      -- into Emit_Record_Equal (which would dispatch to a later private user "=").
      if Is_Predef_Tag_Eq and then not Node_Valid (Spec_D) then
         declare
            DR : Node_Rec := Get_Node (Decl);
         begin
            DR.Sem_Decl := Body_N;
            Set_Node (Decl, DR);
         end;
      end if;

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

   -- RM 9.2(2) & RM 10.2(25): Tasks declared in a library package specification
   -- that has a body (or whose task type is declared in that package spec) must NOT
   -- be activated during spec elaboration; they activate after the package body's
   -- declarative part elaborates (or before main if bodyless).
   function Defer_Lib_Spec_Task_Act
     (Ctx    : A95_CG_State.Context;
      Task_T : Node_Id) return Boolean
   is
      U : constant Unit_Id := Ctx.Cur_Unit;
   begin
      if not Unit_Valid (U) or else Get_Unit (U).Kind /= A_Package then
         return False;
      end if;
      if Unit_Valid (Get_Unit (U).Corresp_Body) then
         return True;
      end if;
      if Node_Valid (Task_T) then
         declare
            Base : constant Node_Id := Resolve_Type_Mark_Local (Task_T);
            RT   : constant Node_Id :=
              (if Node_Valid (Base) then Full_Type_Decl (Root_Type_Decl (Base)) else Nil_Node_Id);
         begin
            if Node_Valid (RT) and then Get_Node (RT).Unit = U then
               return True;
            end if;
         end;
      end if;
      return False;
   end Defer_Lib_Spec_Task_Act;

   -- RM 3.8(18/1), 9.4(11): After Emit_Init_Protected initializes the protected header,
   -- discriminants, and default-initialized private components, initialize/check any
   -- private component whose subtype indication has a discriminant-dependent constraint
   -- (e.g. `C1 : Rec (D3, 1);`) WITHOUT re-evaluating discriminants or non-per-object
   -- component constraints!
   procedure Emit_Init_Prot_Disc_Dep_Comps
     (Ctx      : in out A95_CG_State.Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
      Base  : constant Node_Id := Resolve_Type_Mark_Local (Obj_Type);
      PDecl : constant Node_Id :=
        (if Node_Valid (Base) then Full_Type_Decl (Root_Type_Decl (Base)) else Nil_Node_Id);
   begin
      if Is_Terminated (Ctx.E) or else not Node_Valid (PDecl) then
         return;
      end if;
      if Get_Node (PDecl).Decl_Kind /= A_Protected_Type_Declaration then
         return;
      end if;
      declare
         PR : constant Node_Rec := Get_Node (PDecl);
      begin
         if not Node_Valid (PR.C1)
           or else Get_Node (PR.C1).Def_Kind /= A_Known_Discriminant_Part
           or else not Node_Valid (PR.C2)
           or else Get_Node (PR.C2).Def_Kind /= A_Protected_Definition
         then
            return;
         end if;

         declare
            Priv_Items : constant List_Slice := Get_Node (PR.C2).L2;

            function Refs_Own_Disc (N : Node_Id; Depth : Natural := 0) return Boolean is
               NR : Node_Rec;
            begin
               if not Node_Valid (N) or else Depth > 24 then
                  return False;
               end if;
               NR := Get_Node (N);
               if NR.Elem_Kind = An_Association
                 and then NR.Assoc_Kind = A_Discriminant_Association
               then
                  return Refs_Own_Disc (NR.C2, Depth + 1);
               end if;
               if NR.Elem_Kind = An_Expression and then NR.Expr_Kind = An_Identifier then
                  if Node_Valid (NR.Sem_Def) then
                     declare
                        PD : constant Node_Id := Decl_Of_Def_Name (NR.Sem_Def);
                     begin
                        if Node_Valid (PD) and then Get_Node (PD).Elem_Kind = A_Declaration
                          and then Get_Node (PD).Decl_Kind = A_Discriminant_Specification
                          and then Node_Valid (Get_Node (PD).Parent)
                          and then Get_Node (Get_Node (PD).Parent).Parent = PDecl
                        then
                           return True;
                        end if;
                     end;
                  end if;
                  declare
                     Want : constant String := To_Lower (Name_Text (NR.Name));
                     DL   : constant List_Slice := Get_Node (PR.C1).L1;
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
               if Refs_Own_Disc (NR.C1, Depth + 1)
                 or else Refs_Own_Disc (NR.C2, Depth + 1)
                 or else Refs_Own_Disc (NR.C3, Depth + 1)
               then
                  return True;
               end if;
               for LI in 1 .. List_Length (NR.L1) loop
                  if Refs_Own_Disc (List_Item (NR.L1, LI), Depth + 1) then
                     return True;
                  end if;
               end loop;
               return False;
            end Refs_Own_Disc;
         begin
            for CI in 1 .. List_Length (Priv_Items) loop
               exit when Is_Terminated (Ctx.E);
               declare
                  CN : constant Node_Id  := List_Item (Priv_Items, CI);
                  CR : constant Node_Rec := Get_Node (CN);
               begin
                  if CR.Elem_Kind = A_Declaration
                    and then CR.Decl_Kind = A_Component_Declaration
                    and then not Node_Valid (CR.C2)
                    and then Node_Valid (CR.C1)
                  then
                     declare
                        CDef_N  : constant Node_Id := CR.C1;
                        Sub_Ind : constant Node_Id :=
                          (if Get_Node (CDef_N).Elem_Kind = A_Definition
                              and then Get_Node (CDef_N).Def_Kind = A_Component_Definition
                           then Get_Node (CDef_N).C1 else CDef_N);
                     begin
                        if Node_Valid (Sub_Ind)
                          and then Get_Node (Sub_Ind).Elem_Kind = A_Definition
                          and then Get_Node (Sub_Ind).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (Sub_Ind).C2)
                        then
                           declare
                              Constr : constant Node_Id := Get_Node (Sub_Ind).C2;
                           begin
                              if Get_Node (Constr).Constraint_Kind in
                                A_Discriminant_Constraint | An_Index_Constraint
                                and then Refs_Own_Disc (Constr)
                              then
                                 for J in 1 .. List_Length (CR.L1) loop
                                    exit when Is_Terminated (Ctx.E);
                                    declare
                                       DN  : constant Node_Id     := List_Item (CR.L1, J);
                                       Key : constant Unsigned_64 := Make_Pair_Key (PDecl, DN);
                                    begin
                                       if Ctx.Fields.Contains (Key) then
                                          declare
                                             BOff : constant Natural := Ctx.Fields.Element (Key).Byte_Offset;
                                             CPtr : constant String  := Next_Reg (Ctx.E, "pddc");
                                          begin
                                             Emit_Inst (Ctx.E, CPtr & " = ptr_add.i64 " & Obj_Ptr & ", " & Img (BOff));
                                             A95_CG_Expr.Composite.Emit_Default_Init
                                               (Ctx, CPtr, Sub_Ind, Activate_Tasks => False);
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end;
   end Emit_Init_Prot_Disc_Dep_Comps;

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
            TI       : Type_Info := Get_Type_Info (Ctx, Raw_Type);
            OSI      : constant Sem_Info_Rec := Get_Obj_Sem_Info (Ctx, Decl, DN);
            Al       : Natural := Natural'Max (1, TI.Align);
            Eff_LPfx : constant String :=
              (if Export_All or else OSI.Is_Exported then "export " else "");
            VI       : Var_Info;
            Handled  : Boolean := False;
            Cloned   : Boolean := False;
         begin
            -- For multi-identifier constrained scalar, access, or array declarations
            -- (`S1, S2 : Integer range Lo .. Hi;`, `A, B : Arr_Ptr (1 .. Next);`,
            --  `S3, S4 : array (1 .. F) of Arr (1 .. F);`),
            -- give each identifier after the first a distinct subtype/array definition node so
            -- each keeps its own frozen constraint values in Ctx.Dyn_Sub_Lo / Ctx.Dyn_Sub_Hi (RM 3.3.1(7)).
            if I > 1 and then Node_Valid (Obj_Type) then
               if Get_Node (Obj_Type).Elem_Kind = A_Definition then
                  if TI.Kind = TK_Scalar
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
                              Cloned   := True;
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
                                    Cloned   := True;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  elsif TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic
                    and then (Get_Node (Obj_Type).Def_Kind = A_Subtype_Indication
                              or else (Get_Node (Obj_Type).Def_Kind = A_Type_Definition
                                       and then Get_Node (Obj_Type).Type_Kind = A_Constrained_Array_Definition))
                  then
                     declare
                        Cln_Map : Node_Node_Maps.Map;
                     begin
                        Obj_Type := Clone_Subtree (Obj_Type, Get_Node (Decl).Unit, Decl, Cln_Map, Mark_Inst => False);
                        Cloned   := True;
                     end;
                  end if;
               elsif TI.Kind = TK_Constrained_Array
                 and then Get_Node (Obj_Type).Elem_Kind = A_Declaration
                 and then Get_Node (Obj_Type).Decl_Kind = An_Ordinary_Type_Declaration
                 and then Node_Valid (Get_Node (Obj_Type).C2)
                 and then Get_Node (Get_Node (Obj_Type).C2).Elem_Kind = A_Definition
                 and then Get_Node (Get_Node (Obj_Type).C2).Def_Kind = A_Type_Definition
                 and then Get_Node (Get_Node (Obj_Type).C2).Type_Kind = A_Constrained_Array_Definition
               then
                  -- Anonymous constrained array object declaration (`S3, S4 : array (...) of ...`)
                  declare
                     Cln_Map : Node_Node_Maps.Map;
                  begin
                     Obj_Type := Clone_Subtree (Obj_Type, Get_Node (Decl).Unit, Decl, Cln_Map, Mark_Inst => False);
                     Cloned   := True;
                  end;
               end if;
            end if;

            if Cloned then
               TI := Get_Type_Info (Ctx, Obj_Type);
               Al := Natural'Max (1, TI.Align);
            end if;
            -- RM 13.3(26): Honor explicit object alignment clauses (`for Obj'Alignment use N;`)
            if OSI.Has_Align and then OSI.Align_Bytes > 0
              and then OSI.Align_Bytes <= Integer_64 (Natural'Last)
            then
               Al := Natural (OSI.Align_Bytes);
            end if;

            VI.Ada_Type    := Obj_Type;
            VI.Align       := Al;
            VI.Owner_Subp  := (if Is_Global then Nil_Node_Id else Ctx.Cur_Subp_Node);
            VI.Is_Volatile := Rec.Is_Volatile or else Get_Node (DN).Is_Volatile;
            VI.Is_Atomic   := Rec.Is_Atomic or else Get_Node (DN).Is_Atomic;

            -- Determine constrainedness for discriminated records (RM 3.7.2(3), 3.10(9), 3.3.1(9))
            if Rec.Decl_Kind = A_Constant_Declaration
              or else (Rec.Is_Aliased and then TI.Kind = TK_Record)
              or else (TI.Kind = TK_Record and then not Has_Default_Discs_Local (Obj_Type))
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
                                Obj_Type, PTy, Check_Range => Ctx.Enable_Checks and then not Is_Base_Attr_Obj (Decl));
                        begin
                           Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & To_String (Ptr) & ", align " & Img (Al));
                        end;
                     elsif not Is_Global and then not Is_Terminated (Ctx.E) and then PTy = "ptr" then
                        -- Default-initialize access objects to null (RM 3.10)
                        Emit_Inst (Ctx.E, "store.ptr null, " & To_String (Ptr) & ", align " & Img (Al));
                     elsif not Is_Global and then not Is_Terminated (Ctx.E)
                       and then Node_Valid (Obj_Type)
                     then
                        -- RM 11.4.1(15): Default initial value of Exception_Id is Null_Id (0)
                        declare
                           EFT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Obj_Type));
                           EDN : constant Node_Id := (if Node_Valid (EFT) then First_Def_Name (EFT) else Nil_Node_Id);
                           EU  : constant Unit_Id := (if Node_Valid (EFT) then Get_Node (EFT).Unit else Nil_Unit_Id);
                        begin
                           if Node_Valid (EDN) and then Unit_Valid (EU)
                             and then To_Lower (To_String (Get_Unit (EU).Full_Name) & "." & Name_Text (Get_Node (EDN).Name))
                               = "ada.exceptions.exception_id"
                           then
                              Emit_Inst (Ctx.E, "store." & PTy & " 0, " & To_String (Ptr) & ", align " & Img (Al));
                           end if;
                        end;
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
                                 TI.Elem_Type, ESz, EAl, Has_Src => True,
                                 Is_Agg_Init => Is_Aggregate_Init (Ctx, Init_Expr));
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
                              if not Is_Aggregate_Init (Ctx, Init_Expr) then
                                 A95_CG_Expr.Composite.Emit_Controlled_Adjust (Ctx, To_String (Buf_R), Obj_Type);
                              end if;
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
                             Is_Global
                             and then Length (Ctx.Cur_Master_Reg) = 0
                             and then not Defer_Lib_Spec_Task_Act (Ctx, Obj_Type);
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
                     PAl : constant Natural := Natural'Max (8, Al);
                     Ptr : Unbounded_String;
                  begin
                     if Is_Global then
                        declare
                           Sym : constant String := Global_Var_Sym (Ctx, DN);
                           A_R : constant String := Next_Reg (Ctx.E, "gpoa");
                        begin
                           Add_Global_Decl (Ctx.E, Sym,
                             Eff_LPfx & Sym & " = global [" & Img (Sz) & " x i8] = zeroinit, align " & Img (PAl));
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
                           Emit_Entry_Alloca (Ctx.E, Loc & " = alloca [" & Img (Sz) & " x i8], align " & Img (PAl));
                           VI.Kind     := VK_Local_Alloca;
                           VI.Pir_Name := To_Unbounded_String (Loc);
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                           Ptr := To_Unbounded_String (Loc);
                        end;
                     end if;

                     if not Is_Terminated (Ctx.E) then
                        A95_CG_Stmt.Conc.Emit_Init_Protected (Ctx, To_String (Ptr), Obj_Type);
                        Emit_Init_Prot_Disc_Dep_Comps (Ctx, To_String (Ptr), Obj_Type);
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
                           Elab_Array_Comp_Subtype (Ctx, Obj_Type, Is_Global, Export_All, DN);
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
                                 -- RM 3.3.1(7): Reuse this object's already-evaluated bounds while evaluating
                                 -- its initializer (e.g. `(others => Expr)`) so bounds are not evaluated twice.
                                 Saved_Dyn_Lo : constant Node_Str_Maps.Map := Ctx.Dyn_Sub_Lo;
                                 Saved_Dyn_Hi : constant Node_Str_Maps.Map := Ctx.Dyn_Sub_Hi;
                                 Rng_Slice    : List_Slice := Empty_Slice;
                                 OT_R         : constant Node_Rec := Get_Node (Obj_Type);
                              begin
                                 if OT_R.Elem_Kind = A_Definition
                                   and then OT_R.Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (OT_R.C2)
                                   and then Get_Node (OT_R.C2).Constraint_Kind = An_Index_Constraint
                                 then
                                    Rng_Slice := Get_Node (OT_R.C2).L1;
                                 elsif OT_R.Elem_Kind = A_Definition
                                   and then OT_R.Def_Kind = A_Type_Definition
                                   and then OT_R.Type_Kind = A_Constrained_Array_Definition
                                 then
                                    Rng_Slice := OT_R.L1;
                                 elsif OT_R.Elem_Kind = A_Declaration and then Node_Valid (OT_R.C2) then
                                    declare
                                       C2R : constant Node_Rec := Get_Node (OT_R.C2);
                                    begin
                                       if C2R.Def_Kind = A_Type_Definition
                                         and then C2R.Type_Kind = A_Constrained_Array_Definition
                                       then
                                          Rng_Slice := C2R.L1;
                                       elsif C2R.Def_Kind = A_Subtype_Indication
                                         and then Node_Valid (C2R.C2)
                                         and then Get_Node (C2R.C2).Constraint_Kind = An_Index_Constraint
                                       then
                                          Rng_Slice := Get_Node (C2R.C2).L1;
                                       end if;
                                    end;
                                 end if;
                                 for D in 1 .. Natural'Min (ND, List_Length (Rng_Slice)) loop
                                    declare
                                       Rng_N : constant Node_Id := List_Item (Rng_Slice, D);
                                    begin
                                       if Node_Valid (Rng_N) then
                                          Ctx.Dyn_Sub_Lo.Include (Rng_N, Firsts (D));
                                          Ctx.Dyn_Sub_Hi.Include (Rng_N, Lasts (D));
                                       end if;
                                    end;
                                 end loop;
                                 declare
                                    IV : constant Expr_Val := Emit_Expr (Ctx, Init_Expr, Obj_Type);
                                 begin
                                    Ctx.Dyn_Sub_Lo := Saved_Dyn_Lo;
                                    Ctx.Dyn_Sub_Hi := Saved_Dyn_Hi;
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
                                          TI.Elem_Type, ESz, EAl, Has_Src => True,
                                          Is_Agg_Init => Is_Aggregate_Init (Ctx, Init_Expr));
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
                        Elab_Array_Comp_Subtype (Ctx, Obj_Type, Is_Global, Export_All, DN);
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
                                       if Is_Aggregate_Init (Ctx, Init_Expr) then
                                          -- RM 7.6(17.1) / AI-83: Aggregate initializes object in place (no Adjust)
                                          if TI.Byte_Size > 0 then
                                             Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr) & ", " & To_String (IV.Reg) &
                                               ", " & Img (TI.Byte_Size) & ", align " & Img (Al));
                                          end if;
                                          A95_CG_Expr.Composite.Emit_Register_Finalizer (Ctx, To_String (Ptr), Obj_Type);
                                       else
                                          A95_CG_Expr.Composite.Emit_Copy_Composite
                                            (Ctx, To_String (Ptr), IV, Obj_Type, Is_Assign => False, Register_Fin => True);
                                       end if;
                                    elsif TI.Byte_Size > 0 then
                                       Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr) & ", " & To_String (IV.Reg) &
                                         ", " & Img (TI.Byte_Size) & ", align " & Img (Al));
                                    end if;
                                 else
                                    if TI.Kind = TK_Record and then not Exp_Discs.Is_Empty then
                                       Emit_Check_Obj_Disc_Values (Ctx, To_String (IV.Reg), Exp_Discs);
                                    end if;
                                    if Is_Aggregate_Init (Ctx, Init_Expr) and then Has_Controlled_Parts_Local (Ctx, Obj_Type) then
                                       -- RM 7.6(17.1) / AI-83: Aggregate initializes controlled object in place (no Adjust)
                                       if TI.Byte_Size > 0 then
                                          Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr) & ", " & To_String (IV.Reg) &
                                            ", " & Img (TI.Byte_Size) & ", align " & Img (Al));
                                       end if;
                                       A95_CG_Expr.Composite.Emit_Register_Finalizer (Ctx, To_String (Ptr), Obj_Type);
                                    else
                                       -- Emit_Copy_Composite (Register_Fin => True) already registers finalizer!
                                       A95_CG_Expr.Composite.Emit_Copy_Composite
                                         (Ctx, To_String (Ptr), IV, Obj_Type, Is_Assign => False, Register_Fin => True);
                                    end if;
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
                           if Ctx.Cur_Frame_Slots.Contains (Decl)
                             and then Length (Ctx.Cur_Frame_Reg) > 0
                             and then Length (Ctx.Cur_Frame_Type) > 0
                           then
                              declare
                                 Slot : constant Natural := Natural (Ctx.Cur_Frame_Slots.Element (Decl));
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
                                 Ctx.Vars.Include (Decl, VI);
                                 if Node_Valid (DN) then
                                    Ctx.Vars.Include (DN, VI);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;

               -- Freeze dynamic constraints on access type designated subtype (e.g. `type P is access Integer range 1 .. M;`,
               -- or `type AccA is access Acc (Ident_Int (-1));`)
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
                     Mark_T  : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Des_Sub).C1);
                     Des_T   : constant Node_Id :=
                       (if Node_Valid (Mark_T) and then Is_Access (Mark_T)
                        then Designated_Type (Mark_T)
                        else Mark_T);
                  begin
                     Elaborate_Access_Constraint_Bounds
                       (Ctx, Des_Sub, Des_T, Is_Global, Export_All, Sym_Hint => First_Def_Name (Decl));
                  end;
               end if;

               -- RM 3.6(22), 3.6.1(7): Elaborate discrete index ranges of a constrained array
               -- type declaration (e.g. `type A is array (SubEnum range One .. Three) of Integer;`).
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration
                 and then not Is_Terminated (Ctx.E)
                 and then Node_Valid (Rec.C2)
                 and then Get_Node (Rec.C2).Elem_Kind = A_Definition
                 and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (Rec.C2).Type_Kind = A_Constrained_Array_Definition
               then
                  declare
                     Rngs : constant List_Slice := Get_Node (Rec.C2).L1;
                  begin
                     for DI in 1 .. List_Length (Rngs) loop
                        exit when Is_Terminated (Ctx.E);
                        declare
                           Rng_N : constant Node_Id  := List_Item (Rngs, DI);
                           RR    : constant Node_Rec := Get_Node (Rng_N);
                        begin
                           if RR.Elem_Kind = A_Definition
                             and then RR.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                             and then RR.Disc_Range_Kind = A_Discrete_Subtype_Indication
                             and then Node_Valid (RR.C1)
                             and then Node_Valid (RR.C2)
                           then
                              declare
                                 Sub_T   : constant Node_Id := Resolve_Type_Mark_Local (RR.C1);
                                 Sub_Uns : constant Boolean :=
                                   Node_Valid (Sub_T) and then Get_Type_Info (Ctx, Sub_T).Is_Unsigned
                                   and then not Get_Type_Info (Ctx, Sub_T).Has_Enum_Rep;
                                 RPir    : Unbounded_String;
                                 RLo     : Unbounded_String;
                                 RHi     : Unbounded_String;
                              begin
                                 Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                                 if Node_Valid (Sub_T) and then Length (RLo) > 0 and then Length (RHi) > 0 then
                                    Emit_Range_Compat_Check
                                      (Ctx, Sub_T, To_String (RLo), To_String (RHi), To_String (RPir), Sub_Uns);
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                  end;
               end if;

               -- RM 3.6(11): Elaborate array component subtype indication (checks compatibility
               -- against component subtype mark even for null or unconstrained array types!)
               if Rec.Decl_Kind = An_Ordinary_Type_Declaration then
                  Elab_Array_Comp_Subtype (Ctx, Rec.C2, Is_Global, Export_All, First_Def_Name (Decl));
               end if;

               -- RM 3.8(10), 3.8(18), 3.8(18.1/1): Elaborate component subtype constraints in
               -- declaration order when elaborating a record type declaration. Non-per-object
               -- constraints are evaluated and checked immediately; per-object constraints
               -- (referencing a discriminant or current instance) evaluate and freeze their
               -- non-per-object expressions ONCE at type elaboration (once per choice for
               -- multi-choice named associations) while deferring range/discriminant checks
               -- until object creation.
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
                     Type_DN : constant Node_Id := First_Def_Name (Decl);
                     Type_Nm : constant String  :=
                       (if Node_Valid (Type_DN) then To_Lower (Name_Text (Get_Node (Type_DN).Name)) else "");

                     function Is_Own_Disc_Spec (PD : Node_Id) return Boolean is
                        DPar : constant Node_Id :=
                          (if Node_Valid (PD) then Get_Node (PD).Parent else Nil_Node_Id);
                        Owner : constant Node_Id :=
                          (if Node_Valid (DPar) then Get_Node (DPar).Parent else Nil_Node_Id);
                     begin
                        if not Node_Valid (Owner) then
                           return False;
                        end if;
                        if Owner = Decl then
                           return True;
                        end if;
                        -- Also check ancestors for derived records inheriting discriminants
                        declare
                           Cur : Node_Id := Decl;
                        begin
                           for Step in 1 .. 16 loop
                              exit when not Node_Valid (Cur);
                              declare
                                 CR2 : constant Node_Rec := Get_Node (Cur);
                              begin
                                 if Node_Valid (CR2.C2)
                                   and then Get_Node (CR2.C2).Def_Kind = A_Type_Definition
                                   and then Get_Node (CR2.C2).Type_Kind in
                                     A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                                   and then Node_Valid (Get_Node (CR2.C2).C1)
                                 then
                                    Cur := Full_Type_Decl (Resolve_Type_Mark_Local (Get_Node (CR2.C2).C1));
                                    if Cur = Owner then
                                       return True;
                                    end if;
                                 else
                                    exit;
                                 end if;
                              end;
                           end loop;
                        end;
                        return False;
                     end Is_Own_Disc_Spec;

                     function Node_Is_Per_Object (N : Node_Id; Depth : Natural := 0) return Boolean is
                        NR : Node_Rec;
                     begin
                        if not Node_Valid (N) or else Depth > 24 then
                           return False;
                        end if;
                        NR := Get_Node (N);
                        -- For named discriminant associations (`D => Expr`), inspect ONLY the value
                        -- expression C2, never the target component's discriminant selector names L1!
                        if NR.Elem_Kind = An_Association
                          and then NR.Assoc_Kind = A_Discriminant_Association
                        then
                           return Node_Is_Per_Object (NR.C2, Depth + 1);
                        end if;
                        if NR.Elem_Kind = An_Expression and then NR.Expr_Kind = An_Identifier then
                           -- Current instance reference (e.g. `R1'Access`)
                           if NR.Sem_Decl = Decl
                             or else (Node_Valid (NR.Sem_Def)
                                      and then (NR.Sem_Def = Type_DN or else Decl_Of_Def_Name (NR.Sem_Def) = Decl))
                             or else (Type_Nm'Length > 0 and then To_Lower (Name_Text (NR.Name)) = Type_Nm)
                           then
                              return True;
                           end if;
                           if Node_Valid (NR.Sem_Def) then
                              declare
                                 PD : constant Node_Id := Decl_Of_Def_Name (NR.Sem_Def);
                              begin
                                 if Node_Valid (PD) and then Get_Node (PD).Elem_Kind = A_Declaration
                                   and then Get_Node (PD).Decl_Kind = A_Discriminant_Specification
                                   and then Is_Own_Disc_Spec (PD)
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
                        if Node_Is_Per_Object (NR.C1, Depth + 1)
                          or else Node_Is_Per_Object (NR.C2, Depth + 1)
                          or else Node_Is_Per_Object (NR.C3, Depth + 1)
                        then
                           return True;
                        end if;
                        for LI in 1 .. List_Length (NR.L1) loop
                           if Node_Is_Per_Object (List_Item (NR.L1, LI), Depth + 1) then
                              return True;
                           end if;
                        end loop;
                        for LI in 1 .. List_Length (NR.L2) loop
                           if Node_Is_Per_Object (List_Item (NR.L2, LI), Depth + 1) then
                              return True;
                           end if;
                        end loop;
                        return False;
                     end Node_Is_Per_Object;

                     function Freeze_POE_Expr (Expr_N : Node_Id) return Node_Id is
                     begin
                        if not Node_Valid (Expr_N) or else Is_Terminated (Ctx.E) then
                           return Expr_N;
                        end if;
                        declare
                           ER : constant Node_Rec := Get_Node (Expr_N);
                        begin
                           if ER.Elem_Kind = An_Expression
                             and then ER.Expr_Kind in An_Integer_Literal | A_Real_Literal | A_Character_Literal
                           then
                              return Expr_N;
                           end if;
                           declare
                              EV  : constant Expr_Val := Emit_Expr (Ctx, Expr_N);
                           begin
                              if EV.Kind /= EK_Scalar or else Length (EV.Reg) = 0 or else Length (EV.Pir_Type) = 0 then
                                 return Expr_N;
                              end if;
                              declare
                                 PTy   : constant String  := To_String (EV.Pir_Type);
                                 Aln   : constant Natural := Natural'Max (1, EV.Align);
                                 Sym   : constant String  := "@__ada_poe_" & Img (Next_Sym_Id (Ctx.E));
                                 GA    : constant String  := Next_Reg (Ctx.E, "poea");
                                 Tmp_D : constant Node_Id := New_Node (ER.Unit, A_Declaration);
                                 Tmp_N : constant Node_Id := New_Node (ER.Unit, A_Defining_Name);
                                 Ref_N : constant Node_Id := New_Node (ER.Unit, An_Expression);
                                 TDR2  : Node_Rec;
                                 TNR   : Node_Rec;
                                 RNR   : Node_Rec;
                                 VI    : Var_Info;
                              begin
                                 Add_Global_Decl (Ctx.E, Sym,
                                   Sym & " = global " & PTy & " = " & Zero_Literal_For (PTy) &
                                   ", align " & Img (Aln));
                                 Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                                 Emit_Inst (Ctx.E, "store." & PTy & " " & To_String (EV.Reg) & ", " & GA &
                                   ", align " & Img (Aln));

                                 TNR.Id            := Tmp_N;
                                 TNR.Elem_Kind     := A_Defining_Name;
                                 TNR.Def_Name_Kind := A_Defining_Identifier;
                                 TNR.Parent        := Tmp_D;
                                 TNR.Sem_Decl      := Tmp_D;
                                 TNR.Sem_Type      := EV.Ada_Type;
                                 TNR.Unit          := ER.Unit;
                                 Set_Node (Tmp_N, TNR);

                                 TDR2.Id        := Tmp_D;
                                 TDR2.Elem_Kind := A_Declaration;
                                 TDR2.Decl_Kind := A_Variable_Declaration;
                                 TDR2.L1        := Make_List_1 (Tmp_N);
                                 TDR2.Sem_Type  := EV.Ada_Type;
                                 TDR2.Unit      := ER.Unit;
                                 Set_Node (Tmp_D, TDR2);

                                 VI.Kind     := VK_Global;
                                 VI.Pir_Name := To_Unbounded_String (Sym);
                                 VI.Pir_Type := EV.Pir_Type;
                                 VI.Ada_Type := EV.Ada_Type;
                                 VI.Align    := Aln;
                                 Ctx.Vars.Include (Tmp_N, VI);
                                 Ctx.Vars.Include (Tmp_D, VI);

                                 RNR.Id        := Ref_N;
                                 RNR.Elem_Kind := An_Expression;
                                 RNR.Expr_Kind := An_Identifier;
                                 RNR.Sem_Def   := Tmp_N;
                                 RNR.Sem_Decl  := Tmp_D;
                                 RNR.Sem_Type  := EV.Ada_Type;
                                 RNR.Unit      := ER.Unit;
                                 Set_Node (Ref_N, RNR);
                                 return Ref_N;
                              end;
                           end;
                        end;
                     end Freeze_POE_Expr;

                     procedure Elab_Per_Object_Constraint (Constr : Node_Id) is
                        CR : Node_Rec := Get_Node (Constr);
                        CK : constant Constraint_Kinds := CR.Constraint_Kind;
                     begin
                        if CK = A_Discriminant_Constraint then
                           declare
                              New_Assocs : Node_Vecs.Vector;
                              Changed    : Boolean := False;
                           begin
                              for K in 1 .. List_Length (CR.L1) loop
                                 exit when Is_Terminated (Ctx.E);
                                 declare
                                    As_N : constant Node_Id  := List_Item (CR.L1, K);
                                    AR   : Node_Rec          := Get_Node (As_N);
                                    Ex_N : constant Node_Id  :=
                                      (if AR.Elem_Kind = An_Association then AR.C2 else As_N);
                                    NCh  : constant Natural  :=
                                      (if AR.Elem_Kind = An_Association then List_Length (AR.L1) else 0);
                                 begin
                                    if Node_Is_Per_Object (Ex_N) then
                                       New_Assocs.Append (As_N);
                                    elsif AR.Elem_Kind = An_Association and then NCh > 1 then
                                       -- RM 3.8(18.1/1): Evaluate once per choice in a named association!
                                       Changed := True;
                                       for CI in 1 .. NCh loop
                                          exit when Is_Terminated (Ctx.E);
                                          declare
                                             Frz : constant Node_Id := Freeze_POE_Expr (Ex_N);
                                             NA  : constant Node_Id := New_Node (AR.Unit, An_Association);
                                             NAR : Node_Rec         := AR;
                                          begin
                                             NAR.Id := NA;
                                             NAR.L1 := Make_List_1 (List_Item (AR.L1, CI));
                                             NAR.C2 := Frz;
                                             Set_Node (NA, NAR);
                                             New_Assocs.Append (NA);
                                          end;
                                       end loop;
                                    else
                                       declare
                                          Frz : constant Node_Id := Freeze_POE_Expr (Ex_N);
                                       begin
                                          if Frz /= Ex_N then
                                             if AR.Elem_Kind = An_Association then
                                                AR.C2 := Frz;
                                                Set_Node (As_N, AR);
                                                New_Assocs.Append (As_N);
                                             else
                                                Changed := True;
                                                New_Assocs.Append (Frz);
                                             end if;
                                          else
                                             New_Assocs.Append (As_N);
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end loop;
                              if Changed and then not Is_Terminated (Ctx.E) then
                                 CR.L1 := Make_List (New_Assocs, Parent => Constr);
                                 Set_Node (Constr, CR);
                              end if;
                           end;
                        elsif CK = An_Index_Constraint then
                           for D in 1 .. List_Length (CR.L1) loop
                              exit when Is_Terminated (Ctx.E);
                              declare
                                 Rng_N : constant Node_Id := List_Item (CR.L1, D);
                                 RR    : Node_Rec         := Get_Node (Rng_N);
                              begin
                                 if RR.Elem_Kind = A_Definition
                                   and then RR.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                                 then
                                    if RR.Disc_Range_Kind = A_Discrete_Simple_Expression_Range then
                                       if Node_Valid (RR.C1) and then not Node_Is_Per_Object (RR.C1) then
                                          RR.C1 := Freeze_POE_Expr (RR.C1);
                                       end if;
                                       if Node_Valid (RR.C2) and then not Node_Is_Per_Object (RR.C2) then
                                          RR.C2 := Freeze_POE_Expr (RR.C2);
                                       end if;
                                       Set_Node (Rng_N, RR);
                                    elsif RR.Disc_Range_Kind = A_Discrete_Subtype_Indication
                                      and then Node_Valid (RR.C2)
                                      and then Get_Node (RR.C2).Constraint_Kind = A_Simple_Expression_Range
                                    then
                                       declare
                                          SR : Node_Rec := Get_Node (RR.C2);
                                       begin
                                          if Node_Valid (SR.C1) and then not Node_Is_Per_Object (SR.C1) then
                                             SR.C1 := Freeze_POE_Expr (SR.C1);
                                          end if;
                                          if Node_Valid (SR.C2) and then not Node_Is_Per_Object (SR.C2) then
                                             SR.C2 := Freeze_POE_Expr (SR.C2);
                                          end if;
                                          Set_Node (RR.C2, SR);
                                       end;
                                    end if;
                                 elsif RR.Elem_Kind = A_Definition and then RR.Def_Kind = A_Constraint
                                   and then RR.Constraint_Kind = A_Simple_Expression_Range
                                 then
                                    if Node_Valid (RR.C1) and then not Node_Is_Per_Object (RR.C1) then
                                       RR.C1 := Freeze_POE_Expr (RR.C1);
                                    end if;
                                    if Node_Valid (RR.C2) and then not Node_Is_Per_Object (RR.C2) then
                                       RR.C2 := Freeze_POE_Expr (RR.C2);
                                    end if;
                                    Set_Node (Rng_N, RR);
                                 end if;
                              end;
                           end loop;
                        end if;
                     end Elab_Per_Object_Constraint;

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
                                          Constr  : constant Node_Id := Get_Node (Sub_Ind).C2;
                                          CK      : constant Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                                          Is_POE  : constant Boolean := Node_Is_Per_Object (Constr);
                                          Do_Elab : Boolean := False;
                                          Des_T   : Node_Id := Nil_Node_Id;
                                       begin
                                          if Is_POE then
                                             if CK in A_Discriminant_Constraint | An_Index_Constraint then
                                                Elab_Per_Object_Constraint (Constr);
                                             end if;
                                          else
                                             if CK in A_Simple_Expression_Range | A_Range_Attribute_Reference then
                                                if Get_Type_Info (Ctx, Sub_Ind).Kind = TK_Scalar then
                                                   Do_Elab := True;
                                                end if;
                                             elsif CK in An_Index_Constraint | A_Discriminant_Constraint then
                                                declare
                                                   Mark_T : constant Node_Id :=
                                                     Resolve_Type_Mark_Local (Get_Node (Sub_Ind).C1);
                                                begin
                                                   if Node_Valid (Mark_T) then
                                                      Do_Elab := True;
                                                      if Is_Access (Mark_T) then
                                                         Des_T := Designated_Type (Mark_T);
                                                      else
                                                         Des_T := Mark_T;
                                                      end if;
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

                        -- RM J.3(9): A delta_constraint on a fixed-point subtype or derived
                        -- type is compatible iff New_Delta > 0.0 and New_Delta >= Parent'Delta.
                        if CK = A_Delta_Constraint and then Ctx.Enable_Checks
                          and then Ctx.Sem /= null and then not Is_Terminated (Ctx.E)
                        then
                           declare
                              Par_T : constant Node_Id := Resolve_Type_Mark_Local (Ind.C1);
                              New_I : Sem_Info_Rec;
                              Par_I : Sem_Info_Rec;
                              Cur_P : Node_Id := Par_T;
                           begin
                              if Has_Sem (Decl) then
                                 New_I := Get_Sem (Ctx.Sem.all, Decl);
                              end if;
                              for Step in 1 .. 16 loop
                                 exit when not Node_Valid (Cur_P);
                                 if Has_Sem (Cur_P) and then Get_Sem (Ctx.Sem.all, Cur_P).Has_Delta then
                                    Par_I := Get_Sem (Ctx.Sem.all, Cur_P);
                                    exit;
                                 end if;
                                 declare
                                    BT : constant Node_Id := Base_Type_Decl (Cur_P);
                                 begin
                                    exit when not Node_Valid (BT) or else BT = Cur_P;
                                    Cur_P := BT;
                                 end;
                              end loop;
                              if Par_I.Has_Delta
                                and then (not New_I.Has_Delta
                                          or else A95_Univ."<=" (New_I.Delta_Val, A95_Univ.Real_Zero)
                                          or else A95_Univ."<" (New_I.Delta_Val, Par_I.Delta_Val))
                              then
                                 Emit_Check_Fail_If
                                   (Ctx,
                                    Emit_Int_Const (Ctx, 1, "i8", "dltb"),
                                    Constraint_Error_Tag (Ctx));
                              end if;
                           end;
                        end if;

                        if TI.Kind = TK_Scalar and then Node_Valid (Rng_Con)
                          and then not Is_Terminated (Ctx.E)
                        then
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
                              elsif CK = An_Index_Constraint and then TI.Kind = TK_Constrained_Array then
                                 if TI.Is_Dynamic then
                                    Elaborate_Access_Constraint_Bounds
                                      (Ctx, Sub_Ind_N, Base_T, Is_Global, Export_All,
                                       Sym_Hint => First_Def_Name (Decl));
                                 else
                                    -- RM 3.6.1(7): Static index constraints on derived/subtype array
                                    -- declarations (e.g. `type W is new Week_Array (Mid_Week range Sun .. Tue)`)
                                    -- must still be checked at type/subtype elaboration time!
                                    declare
                                       IC_R : constant Node_Rec := Get_Node (Constr);
                                       ND_I : constant Natural  := Natural'Min (Max_Array_Dims, List_Length (IC_R.L1));
                                    begin
                                       for D in 1 .. ND_I loop
                                          exit when Is_Terminated (Ctx.E);
                                          declare
                                             Rng_N   : constant Node_Id := List_Item (IC_R.L1, D);
                                             Idx_T   : constant Node_Id :=
                                               (if Node_Valid (Base_T) then Array_Index_Type (Base_T, D) else Nil_Node_Id);
                                             Idx_Uns : constant Boolean :=
                                               Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                                               and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep;
                                             RPir    : Unbounded_String;
                                             RLo     : Unbounded_String;
                                             RHi     : Unbounded_String;
                                          begin
                                             Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                                             if Length (RLo) > 0 and then Length (RHi) > 0 then
                                                if Node_Valid (Rng_N)
                                                  and then Get_Node (Rng_N).Elem_Kind = A_Definition
                                                  and then Get_Node (Rng_N).Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                                                  and then Get_Node (Rng_N).Disc_Range_Kind = A_Discrete_Subtype_Indication
                                                  and then Node_Valid (Get_Node (Rng_N).C1)
                                                  and then Node_Valid (Get_Node (Rng_N).C2)
                                                then
                                                   declare
                                                      Sub_T   : constant Node_Id := Resolve_Type_Mark_Local (Get_Node (Rng_N).C1);
                                                      Sub_Uns : constant Boolean :=
                                                        Node_Valid (Sub_T) and then Get_Type_Info (Ctx, Sub_T).Is_Unsigned
                                                        and then not Get_Type_Info (Ctx, Sub_T).Has_Enum_Rep;
                                                   begin
                                                      if Node_Valid (Sub_T) then
                                                         Emit_Range_Compat_Check
                                                           (Ctx, Sub_T, To_String (RLo), To_String (RHi), To_String (RPir), Sub_Uns);
                                                      end if;
                                                   end;
                                                end if;
                                                if Node_Valid (Idx_T) then
                                                   Emit_Range_Compat_Check
                                                     (Ctx, Idx_T, To_String (RLo), To_String (RHi), To_String (RPir), Idx_Uns);
                                                end if;
                                             end if;
                                          end;
                                       end loop;
                                    end;
                                 end if;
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
            -- RM 3.8(18/1): Elaborate private component constraints of a protected type
            -- (evaluating non-discriminant expressions in per-object constraints once!).
            if not Is_Terminated (Ctx.E) and then Node_Valid (Rec.C2)
              and then Get_Node (Rec.C2).Elem_Kind = A_Definition
              and then Get_Node (Rec.C2).Def_Kind = A_Protected_Definition
            then
               declare
                  Priv_Items : constant List_Slice := Get_Node (Rec.C2).L2;

                  function Prot_Refs_Disc (N : Node_Id; Depth : Natural := 0) return Boolean is
                     NR : Node_Rec;
                  begin
                     if not Node_Valid (N) or else Depth > 24 then
                        return False;
                     end if;
                     NR := Get_Node (N);
                     if NR.Elem_Kind = An_Association
                       and then NR.Assoc_Kind = A_Discriminant_Association
                     then
                        return Prot_Refs_Disc (NR.C2, Depth + 1);
                     end if;
                     if NR.Elem_Kind = An_Expression and then NR.Expr_Kind = An_Identifier then
                        if Node_Valid (NR.Sem_Def) then
                           declare
                              PD : constant Node_Id := Decl_Of_Def_Name (NR.Sem_Def);
                           begin
                              if Node_Valid (PD) and then Get_Node (PD).Elem_Kind = A_Declaration
                                and then Get_Node (PD).Decl_Kind = A_Discriminant_Specification
                                and then Node_Valid (Get_Node (PD).Parent)
                                and then Get_Node (Get_Node (PD).Parent).Parent = Decl
                              then
                                 return True;
                              end if;
                           end;
                        end if;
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
                     if Prot_Refs_Disc (NR.C1, Depth + 1)
                       or else Prot_Refs_Disc (NR.C2, Depth + 1)
                       or else Prot_Refs_Disc (NR.C3, Depth + 1)
                     then
                        return True;
                     end if;
                     for LI in 1 .. List_Length (NR.L1) loop
                        if Prot_Refs_Disc (List_Item (NR.L1, LI), Depth + 1) then
                           return True;
                        end if;
                     end loop;
                     return False;
                  end Prot_Refs_Disc;

                  function Freeze_Prot_POE (Expr_N : Node_Id) return Node_Id is
                  begin
                     if not Node_Valid (Expr_N) or else Is_Terminated (Ctx.E) then
                        return Expr_N;
                     end if;
                     declare
                        ER : constant Node_Rec := Get_Node (Expr_N);
                     begin
                        if ER.Elem_Kind = An_Expression
                          and then ER.Expr_Kind in An_Integer_Literal | A_Real_Literal | A_Character_Literal
                        then
                           return Expr_N;
                        end if;
                        declare
                           EV : constant Expr_Val := Emit_Expr (Ctx, Expr_N);
                        begin
                           if EV.Kind /= EK_Scalar or else Length (EV.Reg) = 0 or else Length (EV.Pir_Type) = 0 then
                              return Expr_N;
                           end if;
                           declare
                              PTy   : constant String  := To_String (EV.Pir_Type);
                              Aln   : constant Natural := Natural'Max (1, EV.Align);
                              Sym   : constant String  := "@__ada_poe_" & Img (Next_Sym_Id (Ctx.E));
                              GA    : constant String  := Next_Reg (Ctx.E, "poea");
                              Tmp_D : constant Node_Id := New_Node (ER.Unit, A_Declaration);
                              Tmp_N : constant Node_Id := New_Node (ER.Unit, A_Defining_Name);
                              Ref_N : constant Node_Id := New_Node (ER.Unit, An_Expression);
                              TDR2  : Node_Rec;
                              TNR   : Node_Rec;
                              RNR   : Node_Rec;
                              VI    : Var_Info;
                           begin
                              Add_Global_Decl (Ctx.E, Sym,
                                Sym & " = global " & PTy & " = " & Zero_Literal_For (PTy) &
                                ", align " & Img (Aln));
                              Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                              Emit_Inst (Ctx.E, "store." & PTy & " " & To_String (EV.Reg) & ", " & GA &
                                ", align " & Img (Aln));

                              TNR.Id            := Tmp_N;
                              TNR.Elem_Kind     := A_Defining_Name;
                              TNR.Def_Name_Kind := A_Defining_Identifier;
                              TNR.Parent        := Tmp_D;
                              TNR.Sem_Decl      := Tmp_D;
                              TNR.Sem_Type      := EV.Ada_Type;
                              TNR.Unit          := ER.Unit;
                              Set_Node (Tmp_N, TNR);

                              TDR2.Id        := Tmp_D;
                              TDR2.Elem_Kind := A_Declaration;
                              TDR2.Decl_Kind := A_Variable_Declaration;
                              TDR2.L1        := Make_List_1 (Tmp_N);
                              TDR2.Sem_Type  := EV.Ada_Type;
                              TDR2.Unit      := ER.Unit;
                              Set_Node (Tmp_D, TDR2);

                              VI.Kind     := VK_Global;
                              VI.Pir_Name := To_Unbounded_String (Sym);
                              VI.Pir_Type := EV.Pir_Type;
                              VI.Ada_Type := EV.Ada_Type;
                              VI.Align    := Aln;
                              Ctx.Vars.Include (Tmp_N, VI);
                              Ctx.Vars.Include (Tmp_D, VI);

                              RNR.Id        := Ref_N;
                              RNR.Elem_Kind := An_Expression;
                              RNR.Expr_Kind := An_Identifier;
                              RNR.Sem_Def   := Tmp_N;
                              RNR.Sem_Decl  := Tmp_D;
                              RNR.Sem_Type  := EV.Ada_Type;
                              RNR.Unit      := ER.Unit;
                              Set_Node (Ref_N, RNR);
                              return Ref_N;
                           end;
                        end;
                     end;
                  end Freeze_Prot_POE;

                  procedure Freeze_Prot_Entry_Families (Items : List_Slice) is
                  begin
                     for EI in 1 .. List_Length (Items) loop
                        exit when Is_Terminated (Ctx.E);
                        declare
                           Ent  : constant Node_Id  := List_Item (Items, EI);
                           ERec : constant Node_Rec := Get_Node (Ent);
                        begin
                           if ERec.Elem_Kind = A_Declaration
                             and then ERec.Decl_Kind = An_Entry_Declaration
                             and then Node_Valid (ERec.C1)
                           then
                              declare
                                 Fam_N : constant Node_Id  := ERec.C1;
                                 FR    : constant Node_Rec := Get_Node (Fam_N);
                                 Lo_E  : Node_Id := Nil_Node_Id;
                                 Hi_E  : Node_Id := Nil_Node_Id;
                              begin
                                 if FR.Elem_Kind = A_Definition
                                   and then FR.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                                   and then Prot_Refs_Disc (Fam_N)
                                 then
                                    if FR.Disc_Range_Kind = A_Discrete_Simple_Expression_Range then
                                       Lo_E := FR.C1;
                                       Hi_E := FR.C2;
                                    elsif FR.Disc_Range_Kind = A_Discrete_Subtype_Indication
                                      and then Node_Valid (FR.C2)
                                      and then Get_Node (FR.C2).Constraint_Kind = A_Simple_Expression_Range
                                    then
                                       Lo_E := Get_Node (FR.C2).C1;
                                       Hi_E := Get_Node (FR.C2).C2;
                                    end if;
                                 end if;

                                 if Node_Valid (Lo_E) and then not Prot_Refs_Disc (Lo_E)
                                   and then not Is_Terminated (Ctx.E)
                                 then
                                    declare
                                       Lo_Sym : constant String := Mangle_Name (Ctx, Ent, "ada_eflo");
                                       LV     : constant Expr_Val := Emit_Expr (Ctx, Lo_E);
                                    begin
                                       if LV.Kind = EK_Scalar and then Length (LV.Reg) > 0
                                         and then not Is_Terminated (Ctx.E)
                                       then
                                          declare
                                             L_Uns : constant Boolean :=
                                               Node_Valid (LV.Ada_Type)
                                               and then Get_Type_Info (Ctx, LV.Ada_Type).Is_Unsigned;
                                             L64   : constant String :=
                                               Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), L_Uns);
                                             LA    : constant String := Next_Reg (Ctx.E, "pefl");
                                          begin
                                             Add_Global_Decl (Ctx.E, Lo_Sym,
                                               LPfx & Lo_Sym & " = global i64 = 0, align 8");
                                             Emit_Inst (Ctx.E, LA & " = addr " & Lo_Sym);
                                             Emit_Inst (Ctx.E, "store.i64 " & L64 & ", " & LA & ", align 8");
                                          end;
                                       end if;
                                    end;
                                 end if;

                                 if Node_Valid (Hi_E) and then not Prot_Refs_Disc (Hi_E)
                                   and then not Is_Terminated (Ctx.E)
                                 then
                                    declare
                                       Hi_Sym : constant String := Mangle_Name (Ctx, Ent, "ada_efhi");
                                       HV     : constant Expr_Val := Emit_Expr (Ctx, Hi_E);
                                    begin
                                       if HV.Kind = EK_Scalar and then Length (HV.Reg) > 0
                                         and then not Is_Terminated (Ctx.E)
                                       then
                                          declare
                                             H_Uns : constant Boolean :=
                                               Node_Valid (HV.Ada_Type)
                                               and then Get_Type_Info (Ctx, HV.Ada_Type).Is_Unsigned;
                                             H64   : constant String :=
                                               Emit_Widen_To_I64 (Ctx, To_String (HV.Reg), To_String (HV.Pir_Type), H_Uns);
                                             HA    : constant String := Next_Reg (Ctx.E, "pefh");
                                          begin
                                             Add_Global_Decl (Ctx.E, Hi_Sym,
                                               LPfx & Hi_Sym & " = global i64 = 0, align 8");
                                             Emit_Inst (Ctx.E, HA & " = addr " & Hi_Sym);
                                             Emit_Inst (Ctx.E, "store.i64 " & H64 & ", " & HA & ", align 8");
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                  end Freeze_Prot_Entry_Families;
               begin
                  -- RM 9.5.2(22/1): Evaluate non-per-object bounds of discriminant-dependent
                  -- protected entry families ONCE at protected type elaboration time!
                  Freeze_Prot_Entry_Families (Get_Node (Rec.C2).L1);
                  Freeze_Prot_Entry_Families (Priv_Items);

                  for CI in 1 .. List_Length (Priv_Items) loop
                     exit when Is_Terminated (Ctx.E);
                     declare
                        CN : constant Node_Id  := List_Item (Priv_Items, CI);
                        CR : constant Node_Rec := Get_Node (CN);
                     begin
                        if CR.Elem_Kind = A_Declaration
                          and then CR.Decl_Kind = A_Component_Declaration
                          and then Node_Valid (CR.C1)
                        then
                           declare
                              CDef_N  : constant Node_Id := CR.C1;
                              Sub_Ind : constant Node_Id :=
                                (if Get_Node (CDef_N).Elem_Kind = A_Definition
                                    and then Get_Node (CDef_N).Def_Kind = A_Component_Definition
                                 then Get_Node (CDef_N).C1 else CDef_N);
                           begin
                              if Node_Valid (Sub_Ind)
                                and then Get_Node (Sub_Ind).Elem_Kind = A_Definition
                                and then Get_Node (Sub_Ind).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (Sub_Ind).C2)
                              then
                                 declare
                                    Constr : constant Node_Id  := Get_Node (Sub_Ind).C2;
                                    CnR    : constant Node_Rec := Get_Node (Constr);
                                 begin
                                    if CnR.Constraint_Kind = A_Discriminant_Constraint
                                      and then Prot_Refs_Disc (Constr)
                                    then
                                       for K in 1 .. List_Length (CnR.L1) loop
                                          exit when Is_Terminated (Ctx.E);
                                          declare
                                             As_N : constant Node_Id := List_Item (CnR.L1, K);
                                             AR   : Node_Rec         := Get_Node (As_N);
                                             Ex_N : constant Node_Id :=
                                               (if AR.Elem_Kind = An_Association then AR.C2 else As_N);
                                          begin
                                             if not Prot_Refs_Disc (Ex_N) and then AR.Elem_Kind = An_Association then
                                                AR.C2 := Freeze_Prot_POE (Ex_N);
                                                Set_Node (As_N, AR);
                                             end if;
                                          end;
                                       end loop;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end;
            end if;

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
                       Is_Global
                       and then Length (Ctx.Cur_Master_Reg) = 0
                       and then not (Unit_Valid (Ctx.Cur_Unit)
                                     and then Get_Unit (Ctx.Cur_Unit).Kind = A_Package);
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
                              -- RM 8.5.1(4): Subtype constraint of the renaming declaration is ignored;
                              -- preserve the renamed object's subtype (scalar subtype or constrained inline subtype).
                              if Node_Valid (Src_VI.Ada_Type) and then not Is_Class_Wide (Obj_Type) then
                                 if (Get_Node (Src_VI.Ada_Type).Elem_Kind = A_Definition
                                     and then Get_Node (Src_VI.Ada_Type).Def_Kind = A_Subtype_Indication
                                     and then Node_Valid (Get_Node (Src_VI.Ada_Type).C2))
                                   or else (TI.Kind = TK_Scalar
                                            and then Get_Type_Info (Ctx, Src_VI.Ada_Type).Kind = TK_Scalar
                                            and then Base_Type_Decl (Src_VI.Ada_Type) = Base_Type_Decl (Obj_Type))
                                 then
                                    VI.Ada_Type := Src_VI.Ada_Type;
                                 end if;
                              end if;
                           end if;
                        end;
                     end if;
                  end;

                  if LV.Kind = EK_Slice or else TI.Kind = TK_Unconstrained_Array then
                     declare
                        ND    : constant Natural := Natural'Max (1, Natural'Max (LV.NDims, TI.NDims));
                        DTy   : constant String := Get_Arr_Desc_Type (Ctx, ND);
                        F_Arr : Str_Array;
                        L_Arr : Str_Array;
                     begin
                        for D in 1 .. ND loop
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, LV, D, F_Arr (D), L_Arr (D));
                        end loop;
                        if Is_Global then
                           declare
                              DSym : constant String := Global_Var_Sym (Ctx, DN);
                              DA   : constant String := Next_Reg (Ctx.E, "grna");
                           begin
                              Add_Global_Decl (Ctx.E, DSym, LPfx & DSym & " = global " & DTy & " = zeroinit, align 8");
                              Emit_Inst (Ctx.E, DA & " = addr " & DSym);
                              A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                                (Ctx, DA, To_String (LV.Reg), F_Arr, L_Arr, ND);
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
                           VI.First_Regs := F_Arr;
                           VI.Last_Regs  := L_Arr;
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
                       and then Get_Node (TR.Sem_Def).Def_Name_Kind in
                         A_Defining_Enumeration_Literal | A_Defining_Character_Literal
                     then
                        Need_Wr := True;
                     elsif TR.Expr_Kind = A_Selected_Component and then Node_Valid (TR.C2)
                       and then Node_Valid (Get_Node (TR.C2).Sem_Def)
                       and then Get_Node (Get_Node (TR.C2).Sem_Def).Def_Name_Kind in
                         A_Defining_Enumeration_Literal | A_Defining_Character_Literal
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
            -- RM 9.2(2)-(5): tasks declared in a nested package spec/body are activated
            -- at the end of the package body's declarative part, BEFORE its statements run
            -- and INSIDE its exception handlers (so Program_Error / Tasking_Error is handled
            -- locally by the package body, and sibling tasks in the enclosing block are NOT
            -- prematurely activated!).
            declare
               Do_Pkg_Act : constant Boolean :=
                 not Is_Terminated (Ctx.E)
                 and then not Is_Runtime_Unit_Local (Ctx)
                 and then Length (Ctx.Cur_Master_Reg) > 0;
               Pkg_Spec   : constant Node_Id :=
                 (if Node_Valid (Rec.Sem_Decl)
                    and then Get_Node (Rec.Sem_Decl).Decl_Kind = A_Package_Declaration
                  then Rec.Sem_Decl
                  else Nil_Node_Id);

               function Var_Type_Has_Task (T : Node_Id; Depth : Natural := 0) return Boolean;

               function Comps_Have_Task (Items : List_Slice; Depth : Natural) return Boolean is
               begin
                  for CI in 1 .. List_Length (Items) loop
                     declare
                        C  : constant Node_Id := List_Item (Items, CI);
                        CR : constant Node_Rec := Get_Node (C);
                     begin
                        if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Component_Declaration then
                           declare
                              CT : constant Node_Id :=
                                (if Node_Valid (CR.Sem_Type) then CR.Sem_Type else Resolve_Type_Mark_Local (CR.C1));
                           begin
                              if Node_Valid (CT) and then Var_Type_Has_Task (CT, Depth + 1) then
                                 return True;
                              end if;
                           end;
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
                  FT := Full_Type_Decl (Base_Type_Decl (T));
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
                                    declare
                                       Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                    begin
                                       if Node_Valid (Par_T) and then Par_T /= FT
                                         and then Var_Type_Has_Task (Par_T, Depth + 1)
                                       then
                                          return True;
                                       end if;
                                    end;
                                    Rec_Def := TDR.C2;
                                 when A_Derived_Type_Definition =>
                                    declare
                                       Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                    begin
                                       if Node_Valid (Par_T) and then Par_T /= FT then
                                          return Var_Type_Has_Task (Par_T, Depth + 1);
                                       end if;
                                    end;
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
                                 if not (Node_Valid (DR.Sem_Decl)
                                         and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration)
                                   and then List_Has_Pkg_Tasks (DR.L2)
                                 then
                                    return True;
                                 end if;
                              when A_Package_Instantiation =>
                                 if not Node_Valid (DR.Sem_Body) and then Node_Valid (DR.Sem_Decl)
                                   and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Package_Declaration
                                 then
                                    if List_Has_Pkg_Tasks (Get_Node (DR.Sem_Decl).L2)
                                      or else List_Has_Pkg_Tasks (Get_Node (DR.Sem_Decl).L3)
                                    then
                                       return True;
                                    end if;
                                 end if;
                              when others =>
                                 null;
                           end case;
                        end if;
                     end;
                  end loop;
                  return False;
               end List_Has_Pkg_Tasks;

               function Type_Has_Local_Task_ABE (T : Node_Id; Depth : Natural := 0) return Boolean;

               function Comps_Have_Local_ABE (Items : List_Slice; Depth : Natural) return Boolean is
               begin
                  for CI in 1 .. List_Length (Items) loop
                     declare
                        C  : constant Node_Id := List_Item (Items, CI);
                        CR : constant Node_Rec := Get_Node (C);
                     begin
                        if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Component_Declaration then
                           declare
                              CT : constant Node_Id :=
                                (if Node_Valid (CR.Sem_Type) then CR.Sem_Type else Resolve_Type_Mark_Local (CR.C1));
                           begin
                              if Node_Valid (CT) and then Type_Has_Local_Task_ABE (CT, Depth + 1) then
                                 return True;
                              end if;
                           end;
                        elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Variant_Part then
                           for VI in 1 .. List_Length (CR.L1) loop
                              if Comps_Have_Local_ABE (Get_Node (List_Item (CR.L1, VI)).L2, Depth + 1) then
                                 return True;
                              end if;
                           end loop;
                        end if;
                     end;
                  end loop;
                  return False;
               end Comps_Have_Local_ABE;

               function Is_Local_Task_Type (FT : Node_Id) return Boolean is
                  Cur : Node_Id := FT;
               begin
                  if not Node_Valid (FT)
                    or else Get_Node (FT).Elem_Kind /= A_Declaration
                    or else Get_Node (FT).Decl_Kind /= A_Task_Type_Declaration
                    or else Get_Node (FT).Unit /= Ctx.Cur_Unit
                  then
                     return False;
                  end if;
                  while Node_Valid (Cur) loop
                     declare
                        P : constant Node_Id := Get_Node (Cur).Parent;
                     begin
                        exit when not Node_Valid (P);
                        if Get_Node (P).Elem_Kind = A_Declaration
                          and then Get_Node (P).Decl_Kind in
                            A_Procedure_Body_Declaration | A_Function_Body_Declaration
                            | A_Task_Body_Declaration | An_Entry_Body_Declaration
                        then
                           return True;
                        end if;
                        Cur := P;
                     end;
                  end loop;
                  return False;
               end Is_Local_Task_Type;

               function Type_Has_Local_Task_ABE (T : Node_Id; Depth : Natural := 0) return Boolean is
                  FT : Node_Id;
               begin
                  if not Ctx.Enable_Checks or else not Node_Valid (T) or else Depth > 8 then
                     return False;
                  end if;
                  FT := Full_Type_Decl (Base_Type_Decl (T));
                  if not Node_Valid (FT) then
                     return False;
                  end if;
                  if Is_Local_Task_Type (FT) then
                     return True;
                  elsif Is_Array (FT) then
                     return Type_Has_Local_Task_ABE (Array_Component_Type (FT), Depth + 1);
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
                                    declare
                                       Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                    begin
                                       if Node_Valid (Par_T) and then Par_T /= FT
                                         and then Type_Has_Local_Task_ABE (Par_T, Depth + 1)
                                       then
                                          return True;
                                       end if;
                                    end;
                                    Rec_Def := TDR.C2;
                                 when A_Derived_Type_Definition =>
                                    declare
                                       Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                    begin
                                       if Node_Valid (Par_T) and then Par_T /= FT then
                                          return Type_Has_Local_Task_ABE (Par_T, Depth + 1);
                                       end if;
                                    end;
                                 when others =>
                                    null;
                              end case;
                              if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                                 return Comps_Have_Local_ABE (Get_Node (Rec_Def).L1, Depth + 1);
                              end if;
                           end;
                        end if;
                     end;
                  end if;
                  return False;
               end Type_Has_Local_Task_ABE;

               procedure Emit_Check_Type_ABE (T : Node_Id; Flag_Slot : String; Depth : Natural := 0);

               procedure Emit_Check_Comps_ABE (Items : List_Slice; Flag_Slot : String; Depth : Natural) is
               begin
                  for CI in 1 .. List_Length (Items) loop
                     declare
                        C  : constant Node_Id := List_Item (Items, CI);
                        CR : constant Node_Rec := Get_Node (C);
                     begin
                        if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Component_Declaration then
                           declare
                              CT : constant Node_Id :=
                                (if Node_Valid (CR.Sem_Type) then CR.Sem_Type else Resolve_Type_Mark_Local (CR.C1));
                           begin
                              if Node_Valid (CT) and then Type_Has_Local_Task_ABE (CT, Depth + 1) then
                                 Emit_Check_Type_ABE (CT, Flag_Slot, Depth + 1);
                              end if;
                           end;
                        elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Variant_Part then
                           for VI in 1 .. List_Length (CR.L1) loop
                              Emit_Check_Comps_ABE (Get_Node (List_Item (CR.L1, VI)).L2, Flag_Slot, Depth + 1);
                           end loop;
                        end if;
                     end;
                  end loop;
               end Emit_Check_Comps_ABE;

               procedure Emit_Check_Type_ABE (T : Node_Id; Flag_Slot : String; Depth : Natural := 0) is
                  FT : Node_Id;
               begin
                  if not Ctx.Enable_Checks or else not Node_Valid (T) or else Depth > 8 or else Is_Terminated (Ctx.E) then
                     return;
                  end if;
                  FT := Full_Type_Decl (Base_Type_Decl (T));
                  if not Node_Valid (FT) then
                     return;
                  end if;
                  if Is_Local_Task_Type (FT) then
                     declare
                        FSym : constant String := Mangle_Name (Ctx, FT, "ada_tef");
                        FA   : constant String := Next_Reg (Ctx.E, "paba");
                        FV   : constant String := Next_Reg (Ctx.E, "pabv");
                        Zero : constant String := Next_Reg (Ctx.E, "pabz");
                        OldF : constant String := Next_Reg (Ctx.E, "pabo");
                        NewF : constant String := Next_Reg (Ctx.E, "pabn");
                     begin
                        Add_Global_Decl (Ctx.E, FSym, FSym & " = global i8 = 0, align 1");
                        Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                        Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
                        Emit_Inst (Ctx.E, Zero & " = cmp_eq.i8 " & FV & ", 0");
                        Emit_Inst (Ctx.E, OldF & " = load.i8 " & Flag_Slot & ", align 1");
                        Emit_Inst (Ctx.E, NewF & " = or.i8 " & OldF & ", " & Zero);
                        Emit_Inst (Ctx.E, "store.i8 " & NewF & ", " & Flag_Slot & ", align 1");
                     end;
                  elsif Is_Array (FT) then
                     Emit_Check_Type_ABE (Array_Component_Type (FT), Flag_Slot, Depth + 1);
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
                                    declare
                                       Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                    begin
                                       if Node_Valid (Par_T) and then Par_T /= FT then
                                          Emit_Check_Type_ABE (Par_T, Flag_Slot, Depth + 1);
                                       end if;
                                    end;
                                    Rec_Def := TDR.C2;
                                 when A_Derived_Type_Definition =>
                                    declare
                                       Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                    begin
                                       if Node_Valid (Par_T) and then Par_T /= FT then
                                          Emit_Check_Type_ABE (Par_T, Flag_Slot, Depth + 1);
                                       end if;
                                    end;
                                 when others =>
                                    null;
                              end case;
                              if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                                 Emit_Check_Comps_ABE (Get_Node (Rec_Def).L1, Flag_Slot, Depth + 1);
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end Emit_Check_Type_ABE;

               procedure Emit_Check_List_ABE (Items : List_Slice; Flag_Slot : String) is
               begin
                  for I in 1 .. List_Length (Items) loop
                     declare
                        D  : constant Node_Id := List_Item (Items, I);
                        DR : constant Node_Rec := Get_Node (D);
                     begin
                        if DR.Elem_Kind = A_Declaration then
                           case DR.Decl_Kind is
                              when A_Variable_Declaration =>
                                 if Node_Valid (DR.Sem_Type) and then Type_Has_Local_Task_ABE (DR.Sem_Type) then
                                    Emit_Check_Type_ABE (DR.Sem_Type, Flag_Slot);
                                 end if;
                              when A_Package_Declaration =>
                                 Emit_Check_List_ABE (DR.L2, Flag_Slot);
                                 Emit_Check_List_ABE (DR.L3, Flag_Slot);
                              when A_Package_Instantiation =>
                                 if not Node_Valid (DR.Sem_Body) and then Node_Valid (DR.Sem_Decl)
                                   and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Package_Declaration
                                 then
                                    Emit_Check_List_ABE (Get_Node (DR.Sem_Decl).L2, Flag_Slot);
                                    Emit_Check_List_ABE (Get_Node (DR.Sem_Decl).L3, Flag_Slot);
                                 end if;
                              when others =>
                                 null;
                           end case;
                        end if;
                     end;
                  end loop;
               end Emit_Check_List_ABE;

               procedure Emit_Tasks_In_Obj
                 (Obj_Ptr  : String;
                  T        : Node_Id;
                  Do_Abort : Boolean;
                  Is_Dyn   : Boolean := False;
                  Depth    : Natural := 0);

               procedure Emit_Tasks_In_Rec_Comps
                 (Obj_Ptr  : String;
                  Rec_FT   : Node_Id;
                  Items    : List_Slice;
                  Do_Abort : Boolean;
                  Depth    : Natural)
               is
               begin
                  for CI in 1 .. List_Length (Items) loop
                     exit when Is_Terminated (Ctx.E);
                     declare
                        C  : constant Node_Id := List_Item (Items, CI);
                        CR : constant Node_Rec := Get_Node (C);
                     begin
                        if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Component_Declaration then
                           declare
                              CT : constant Node_Id :=
                                (if Node_Valid (CR.Sem_Type) then CR.Sem_Type else Resolve_Type_Mark_Local (CR.C1));
                           begin
                              if Node_Valid (CT) and then Var_Type_Has_Task (CT, Depth + 1) then
                                 for J in 1 .. List_Length (CR.L1) loop
                                    declare
                                       CDN : constant Node_Id := List_Item (CR.L1, J);
                                       FK  : constant Unsigned_64 := Make_Pair_Key (Rec_FT, CDN);
                                    begin
                                       if Ctx.Fields.Contains (FK) then
                                          declare
                                             FE : constant Field_Entry := Ctx.Fields.Element (FK);
                                          begin
                                             if FE.Byte_Offset = 0 then
                                                Emit_Tasks_In_Obj (Obj_Ptr, CT, Do_Abort, False, Depth + 1);
                                             else
                                                declare
                                                   FP : constant String := Next_Reg (Ctx.E, "ptf");
                                                begin
                                                   Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Obj_Ptr & ", " & Img (FE.Byte_Offset));
                                                   Emit_Tasks_In_Obj (FP, CT, Do_Abort, False, Depth + 1);
                                                end;
                                             end if;
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end Emit_Tasks_In_Rec_Comps;

               procedure Emit_Tasks_In_Obj
                 (Obj_Ptr  : String;
                  T        : Node_Id;
                  Do_Abort : Boolean;
                  Is_Dyn   : Boolean := False;
                  Depth    : Natural := 0)
               is
                  TI    : Type_Info;
                  FT    : Node_Id;
                  Dummy : Unbounded_String;
               begin
                  if Is_Terminated (Ctx.E) or else not Node_Valid (T) or else Depth > 8 then
                     return;
                  end if;
                  TI := Get_Type_Info (Ctx, T);
                  if TI.Kind = TK_Task then
                     declare
                        TH    : constant String := Next_Reg (Ctx.E, "pth");
                        NonN  : constant String := Next_Reg (Ctx.E, "ptnn");
                        L_Do  : constant String := Next_Label (Ctx.E, "ptdo");
                        L_Skp : constant String := Next_Label (Ctx.E, "ptsk");
                     begin
                        Emit_Inst (Ctx.E, TH & " = load.ptr " & Obj_Ptr & ", align 8");
                        Emit_Inst (Ctx.E, NonN & " = cmp_ne.ptr " & TH & ", null");
                        Emit_Term (Ctx.E, "br " & NonN & ", " & L_Do & ", " & L_Skp);
                        Emit_Label (Ctx.E, L_Do);
                        if Do_Abort then
                           Emit_Call_Or_Invoke (Ctx, "@__ada_task_abort", TH, "", Dummy, Nounwind => True);
                        else
                           Emit_Call_Or_Invoke (Ctx, "@__ada_task_activate", TH, "", Dummy);
                        end if;
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & L_Skp);
                        end if;
                        Emit_Label (Ctx.E, L_Skp);
                     end;
                  elsif TI.Kind = TK_Record then
                     FT := Full_Type_Decl (Base_Type_Decl (T));
                     if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2)
                       and then Get_Node (Get_Node (FT).C2).Def_Kind = A_Type_Definition
                     then
                        declare
                           TDR     : constant Node_Rec := Get_Node (Get_Node (FT).C2);
                           Rec_Def : Node_Id := Nil_Node_Id;
                        begin
                           case TDR.Type_Kind is
                              when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                                 Rec_Def := TDR.C1;
                              when A_Derived_Record_Extension_Definition =>
                                 declare
                                    Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                 begin
                                    if Node_Valid (Par_T) and then Par_T /= FT
                                      and then Var_Type_Has_Task (Par_T, Depth + 1)
                                    then
                                       Emit_Tasks_In_Obj (Obj_Ptr, Par_T, Do_Abort, False, Depth + 1);
                                    end if;
                                 end;
                                 Rec_Def := TDR.C2;
                              when A_Derived_Type_Definition =>
                                 declare
                                    Par_T : constant Node_Id := Resolve_Type_Mark_Local (TDR.C1);
                                 begin
                                    if Node_Valid (Par_T) and then Par_T /= FT then
                                       Emit_Tasks_In_Obj (Obj_Ptr, Par_T, Do_Abort, False, Depth + 1);
                                    end if;
                                 end;
                              when others =>
                                 null;
                           end case;
                           if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
                              Emit_Tasks_In_Rec_Comps (Obj_Ptr, FT, Get_Node (Rec_Def).L1, Do_Abort, Depth);
                           end if;
                        end;
                     end if;
                  elsif TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array
                    and then Node_Valid (TI.Elem_Type)
                    and then Var_Type_Has_Task (TI.Elem_Type, Depth + 1)
                  then
                     declare
                        ETI      : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                        ESz      : constant Natural :=
                          (if TI.Comp_Stride > 0 then TI.Comp_Stride else Natural'Max (1, Elem_Storage_Size (ETI)));
                        Data_Ptr : Unbounded_String;
                        Tot_El   : Unbounded_String;
                     begin
                        if Is_Dyn or else TI.Kind = TK_Unconstrained_Array or else TI.Is_Dynamic then
                           declare
                              DP   : constant String := Next_Reg (Ctx.E, "ptdp");
                              ND   : constant Natural := Natural'Max (1, TI.NDims);
                              Acc  : Unbounded_String;
                           begin
                              Emit_Inst (Ctx.E, DP & " = load.ptr " & Obj_Ptr & ", align 8");
                              Data_Ptr := To_Unbounded_String (DP);
                              for D in 1 .. ND loop
                                 declare
                                    Lo_Off : constant Natural := 8 + (D - 1) * 16;
                                    Hi_Off : constant Natural := 16 + (D - 1) * 16;
                                    Lo_P   : constant String := Next_Reg (Ctx.E, "ptlp");
                                    Hi_P   : constant String := Next_Reg (Ctx.E, "pthp");
                                    Lo_V   : constant String := Next_Reg (Ctx.E, "ptlv");
                                    Hi_V   : constant String := Next_Reg (Ctx.E, "pthv");
                                    Ge     : constant String := Next_Reg (Ctx.E, "ptge");
                                    Df     : constant String := Next_Reg (Ctx.E, "ptdf");
                                    Ln     : constant String := Next_Reg (Ctx.E, "ptln");
                                    DL     : constant String := Next_Reg (Ctx.E, "ptdl");
                                 begin
                                    Emit_Inst (Ctx.E, Lo_P & " = ptr_add.i64 " & Obj_Ptr & ", " & Img (Lo_Off));
                                    Emit_Inst (Ctx.E, Lo_V & " = load.i64 " & Lo_P & ", align 8");
                                    Emit_Inst (Ctx.E, Hi_P & " = ptr_add.i64 " & Obj_Ptr & ", " & Img (Hi_Off));
                                    Emit_Inst (Ctx.E, Hi_V & " = load.i64 " & Hi_P & ", align 8");
                                    Emit_Inst (Ctx.E, Ge & " = cmp_ge_s.i64 " & Hi_V & ", " & Lo_V);
                                    Emit_Inst (Ctx.E, Df & " = sub.i64 " & Hi_V & ", " & Lo_V);
                                    Emit_Inst (Ctx.E, Ln & " = add.i64 " & Df & ", 1");
                                    Emit_Inst (Ctx.E, DL & " = select.i64 " & Ge & ", " & Ln & ", 0");
                                    if D = 1 then
                                       Acc := To_Unbounded_String (DL);
                                    else
                                       declare
                                          Pr : constant String := Next_Reg (Ctx.E, "ptpr");
                                       begin
                                          Emit_Inst (Ctx.E, Pr & " = mul.i64 " & To_String (Acc) & ", " & DL);
                                          Acc := To_Unbounded_String (Pr);
                                       end;
                                    end if;
                                 end;
                              end loop;
                              Tot_El := Acc;
                           end;
                        else
                           declare
                              Cnt : Integer_64 := 1;
                              CR  : constant String := Next_Reg (Ctx.E, "pttc");
                           begin
                              for D in 1 .. Natural'Max (1, TI.NDims) loop
                                 if TI.Dims (D).Is_Static then
                                    if TI.Dims (D).Last >= TI.Dims (D).First then
                                       Cnt := Cnt * (TI.Dims (D).Last - TI.Dims (D).First + 1);
                                    else
                                       Cnt := 0;
                                    end if;
                                 end if;
                              end loop;
                              Data_Ptr := To_Unbounded_String (Obj_Ptr);
                              Emit_Inst (Ctx.E, CR & " = const.i64 " & Img (Long_Long_Integer (Cnt)));
                              Tot_El := To_Unbounded_String (CR);
                           end;
                        end if;
                        declare
                           Idx_A  : constant String := Next_Reg (Ctx.E, "pti");
                           L_Hdr  : constant String := Next_Label (Ctx.E, "pth");
                           L_Bdy  : constant String := Next_Label (Ctx.E, "ptb");
                           L_End  : constant String := Next_Label (Ctx.E, "pte");
                           Cur_I  : constant String := Next_Reg (Ctx.E, "ptc");
                           Cond   : constant String := Next_Reg (Ctx.E, "ptk");
                           Off    : constant String := Next_Reg (Ctx.E, "pto");
                           EP     : constant String := Next_Reg (Ctx.E, "ptep");
                           Nxt_I  : constant String := Next_Reg (Ctx.E, "ptn");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Idx_A & " = alloca i64, align 8");
                           Emit_Inst (Ctx.E, "store.i64 0, " & Idx_A & ", align 8");
                           Emit_Term (Ctx.E, "jmp " & L_Hdr);
                           Emit_Label (Ctx.E, L_Hdr);
                           Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & Idx_A & ", align 8");
                           Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_El));
                           Emit_Term (Ctx.E, "br " & Cond & ", " & L_Bdy & ", " & L_End);
                           Emit_Label (Ctx.E, L_Bdy);
                           Emit_Inst (Ctx.E, Off & " = mul.i64 " & Cur_I & ", " & Img (ESz));
                           Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & To_String (Data_Ptr) & ", " & Off);
                           Emit_Tasks_In_Obj (EP, TI.Elem_Type, Do_Abort, False, Depth + 1);
                           if not Is_Terminated (Ctx.E) then
                              Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                              Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & Idx_A & ", align 8");
                              Emit_Term (Ctx.E, "jmp " & L_Hdr);
                           end if;
                           Emit_Label (Ctx.E, L_End);
                        end;
                     end;
                  end if;
               end Emit_Tasks_In_Obj;

               procedure Emit_Tasks_In_List (Items : List_Slice; Do_Abort : Boolean) is
               begin
                  for I in 1 .. List_Length (Items) loop
                     exit when Is_Terminated (Ctx.E);
                     declare
                        D  : constant Node_Id := List_Item (Items, I);
                        DR : constant Node_Rec := Get_Node (D);
                     begin
                        if DR.Elem_Kind = A_Declaration then
                           case DR.Decl_Kind is
                              when A_Single_Task_Declaration =>
                                 declare
                                    DN : constant Node_Id := First_Def_Name (D);
                                    K  : constant Node_Id :=
                                      (if Node_Valid (DN) and then Ctx.Vars.Contains (DN) then DN
                                       elsif Ctx.Vars.Contains (D) then D
                                       else Nil_Node_Id);
                                 begin
                                    if Node_Valid (K) then
                                       declare
                                          VI : constant Var_Info := Ctx.Vars.Element (K);
                                       begin
                                          if VI.Kind = VK_Global then
                                             declare
                                                GA : constant String := Next_Reg (Ctx.E, "ptg");
                                             begin
                                                Emit_Inst (Ctx.E, GA & " = addr " & To_String (VI.Pir_Name));
                                                Emit_Tasks_In_Obj (GA, D, Do_Abort);
                                             end;
                                          elsif VI.Kind = VK_Local_Alloca then
                                             Emit_Tasks_In_Obj (To_String (VI.Pir_Name), D, Do_Abort);
                                          elsif VI.Kind = VK_Local_Ptr then
                                             declare
                                                LP : constant String := Next_Reg (Ctx.E, "ptp");
                                             begin
                                                Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (VI.Pir_Name) & ", align 8");
                                                Emit_Tasks_In_Obj (LP, D, Do_Abort);
                                             end;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              when A_Variable_Declaration =>
                                 if Node_Valid (DR.Sem_Type) and then Var_Type_Has_Task (DR.Sem_Type) then
                                    for J in 1 .. List_Length (DR.L1) loop
                                       exit when Is_Terminated (Ctx.E);
                                       declare
                                          DN : constant Node_Id := List_Item (DR.L1, J);
                                          K  : constant Node_Id :=
                                            (if Node_Valid (DN) and then Ctx.Vars.Contains (DN) then DN
                                             elsif List_Length (DR.L1) = 1 and then Ctx.Vars.Contains (D) then D
                                             else Nil_Node_Id);
                                       begin
                                          if Node_Valid (K) then
                                             declare
                                                VI : constant Var_Info := Ctx.Vars.Element (K);
                                                VT : constant Node_Id :=
                                                  (if Node_Valid (VI.Ada_Type) then VI.Ada_Type else DR.Sem_Type);
                                             begin
                                                if VI.Kind = VK_Global then
                                                   declare
                                                      GA : constant String := Next_Reg (Ctx.E, "ptg");
                                                   begin
                                                      Emit_Inst (Ctx.E, GA & " = addr " & To_String (VI.Pir_Name));
                                                      Emit_Tasks_In_Obj (GA, VT, Do_Abort);
                                                   end;
                                                elsif VI.Kind = VK_Dyn_Array then
                                                   if Length (VI.Desc_Global) > 0 then
                                                      declare
                                                         GA : constant String := Next_Reg (Ctx.E, "ptg");
                                                      begin
                                                         Emit_Inst (Ctx.E, GA & " = addr " & To_String (VI.Desc_Global));
                                                         Emit_Tasks_In_Obj (GA, VT, Do_Abort, Is_Dyn => True);
                                                      end;
                                                   else
                                                      Emit_Tasks_In_Obj (To_String (VI.Pir_Name), VT, Do_Abort, Is_Dyn => True);
                                                   end if;
                                                elsif VI.Kind = VK_Local_Alloca then
                                                   Emit_Tasks_In_Obj (To_String (VI.Pir_Name), VT, Do_Abort);
                                                elsif VI.Kind = VK_Local_Ptr then
                                                   declare
                                                      LP : constant String := Next_Reg (Ctx.E, "ptp");
                                                   begin
                                                      Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (VI.Pir_Name) & ", align 8");
                                                      Emit_Tasks_In_Obj (LP, VT, Do_Abort);
                                                   end;
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                              when A_Package_Declaration =>
                                 Emit_Tasks_In_List (DR.L2, Do_Abort);
                                 Emit_Tasks_In_List (DR.L3, Do_Abort);
                              when A_Package_Instantiation =>
                                 if not Node_Valid (DR.Sem_Body) and then Node_Valid (DR.Sem_Decl)
                                   and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Package_Declaration
                                 then
                                    Emit_Tasks_In_List (Get_Node (DR.Sem_Decl).L2, Do_Abort);
                                    Emit_Tasks_In_List (Get_Node (DR.Sem_Decl).L3, Do_Abort);
                                 end if;
                              when others =>
                                 null;
                           end case;
                        end if;
                     end;
                  end loop;
               end Emit_Tasks_In_List;

               procedure Emit_Pkg_Task_Activation is
                  Has_ABE_Checks : Boolean := False;
               begin
                  Add_Extern_Func (Ctx.E, "@__ada_task_activate",
                    "extern func @__ada_task_activate(%t: ptr) -> void cc ""c""");
                  if Ctx.Enable_Checks then
                     declare
                        function List_Has_ABE (Items : List_Slice) return Boolean is
                        begin
                           for I in 1 .. List_Length (Items) loop
                              declare
                                 D  : constant Node_Id := List_Item (Items, I);
                                 DR : constant Node_Rec := Get_Node (D);
                              begin
                                 if DR.Elem_Kind = A_Declaration then
                                    case DR.Decl_Kind is
                                       when A_Variable_Declaration =>
                                          if Node_Valid (DR.Sem_Type) and then Type_Has_Local_Task_ABE (DR.Sem_Type) then
                                             return True;
                                          end if;
                                       when A_Package_Declaration =>
                                          if List_Has_ABE (DR.L2) or else List_Has_ABE (DR.L3) then
                                             return True;
                                          end if;
                                       when A_Package_Instantiation =>
                                          if not Node_Valid (DR.Sem_Body) and then Node_Valid (DR.Sem_Decl)
                                            and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Package_Declaration
                                          then
                                             if List_Has_ABE (Get_Node (DR.Sem_Decl).L2)
                                               or else List_Has_ABE (Get_Node (DR.Sem_Decl).L3)
                                             then
                                                return True;
                                             end if;
                                          end if;
                                       when others =>
                                          null;
                                    end case;
                                 end if;
                              end;
                           end loop;
                           return False;
                        end List_Has_ABE;
                     begin
                        Has_ABE_Checks := List_Has_ABE (Rec.L2)
                          or else (Node_Valid (Pkg_Spec)
                                   and then (List_Has_ABE (Get_Node (Pkg_Spec).L2)
                                             or else List_Has_ABE (Get_Node (Pkg_Spec).L3)));
                     end;
                  end if;

                  if Has_ABE_Checks then
                     -- RM 9.2(4): Check ALL task bodies in this activation group BEFORE activating any;
                     -- if any task body is unelaborated, terminate all tasks in this package and raise Program_Error.
                     declare
                        Flag_S : constant String := Next_Reg (Ctx.E, "pabe");
                        FV     : constant String := Next_Reg (Ctx.E, "pabfv");
                        Is_Bad : constant String := Next_Reg (Ctx.E, "pabbd");
                        L_Fail : constant String := Next_Label (Ctx.E, "pab_fail");
                        L_Act  : constant String := Next_Label (Ctx.E, "pab_act");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Flag_S & " = alloca i8, align 1");
                        Emit_Inst (Ctx.E, "store.i8 0, " & Flag_S & ", align 1");
                        if Node_Valid (Pkg_Spec) then
                           Emit_Check_List_ABE (Get_Node (Pkg_Spec).L2, Flag_S);
                           Emit_Check_List_ABE (Get_Node (Pkg_Spec).L3, Flag_S);
                        end if;
                        Emit_Check_List_ABE (Rec.L2, Flag_S);
                        Emit_Inst (Ctx.E, FV & " = load.i8 " & Flag_S & ", align 1");
                        Emit_Inst (Ctx.E, Is_Bad & " = cmp_ne.i8 " & FV & ", 0");
                        Emit_Term (Ctx.E, "br " & Is_Bad & ", " & L_Fail & ", " & L_Act);

                        Emit_Label (Ctx.E, L_Fail);
                        if Node_Valid (Pkg_Spec) then
                           Emit_Tasks_In_List (Get_Node (Pkg_Spec).L2, Do_Abort => True);
                           Emit_Tasks_In_List (Get_Node (Pkg_Spec).L3, Do_Abort => True);
                        end if;
                        Emit_Tasks_In_List (Rec.L2, Do_Abort => True);
                        Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));

                        Emit_Label (Ctx.E, L_Act);
                     end;
                  end if;

                  if Node_Valid (Pkg_Spec) then
                     Emit_Tasks_In_List (Get_Node (Pkg_Spec).L2, Do_Abort => False);
                     Emit_Tasks_In_List (Get_Node (Pkg_Spec).L3, Do_Abort => False);
                  end if;
                  Emit_Tasks_In_List (Rec.L2, Do_Abort => False);
               end Emit_Pkg_Task_Activation;

               Pkg_Has_T : constant Boolean :=
                 Do_Pkg_Act
                 and then (List_Has_Pkg_Tasks (Rec.L2)
                           or else (Node_Valid (Pkg_Spec)
                                    and then (List_Has_Pkg_Tasks (Get_Node (Pkg_Spec).L2)
                                              or else List_Has_Pkg_Tasks (Get_Node (Pkg_Spec).L3))));
            begin
               if (Pkg_Has_T or else List_Length (Rec.L3) > 0) and then not Is_Terminated (Ctx.E) then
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
                        if Pkg_Has_T then
                           Emit_Pkg_Task_Activation;
                        end if;
                        if List_Length (Rec.L3) > 0 and then not Is_Terminated (Ctx.E) then
                           Emit_Stmt_List (Ctx, Rec.L3);
                        end if;
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & After_L);
                        end if;
                        Ctx.Handlers.Delete_Last;
                        Emit_Exception_Handlers (Ctx, Rec.L4, Hdl_L, After_L);
                        Emit_Label (Ctx.E, After_L);
                     end;
                  else
                     if Pkg_Has_T then
                        Emit_Pkg_Task_Activation;
                     end if;
                     if List_Length (Rec.L3) > 0 and then not Is_Terminated (Ctx.E) then
                        Emit_Stmt_List (Ctx, Rec.L3);
                     end if;
                  end if;
               end if;
            end;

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
              and then not Get_Unit (Ctx.Cur_Unit).Is_Pure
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
               -- RM 10.1.3(10): separately compiled package body subunit elaborates at its stub site,
               -- receiving the enclosing subprogram's static link frame (or null at library level).
               declare
                  Sub_ESym : constant String := "@__ada_elab_subu_" & Subunit_San_Name (Decl);
                  SL_Arg   : constant String :=
                    (if Length (Ctx.Cur_Frame_Reg) > 0 then To_String (Ctx.Cur_Frame_Reg)
                     elsif Length (Ctx.Cur_SL_Reg) > 0 then To_String (Ctx.Cur_SL_Reg)
                     else "null");
                  Dummy    : Unbounded_String;
               begin
                  Add_Extern_Func (Ctx.E, Sub_ESym, "extern func " & Sub_ESym & "(%__sl: ptr) -> void cc ""c""");
                  if not Is_Terminated (Ctx.E) then
                     Emit_Call_Or_Invoke (Ctx, Sub_ESym, SL_Arg, "void", Dummy);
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
                        GUnit   : constant Unit_Id := Get_Node (Gen_Spec).Unit;
                        GSym    : constant String := Gen_Elab_Flag_Sym (Ctx, Gen_Spec);
                        Same_U  : constant Boolean := GUnit = Ctx.Cur_Unit;
                        GA      : constant String := Next_Reg (Ctx.E, "gba");
                        GV      : constant String := Next_Reg (Ctx.E, "gbv");
                        Bad     : constant String := Next_Reg (Ctx.E, "gbb");
                     begin
                        -- RM 10.2(18): When instantiating a generic declared in another library
                        -- package spec (not our own corresponding spec), ensure that library
                        -- package's body has elaborated first (idempotent via its elab guard;
                        -- genuine elaboration cycles still fail the ABE flag check below).
                        if not Same_U
                          and then Get_Unit (GUnit).Kind = A_Package
                          and then not (Unit_Valid (Ctx.Cur_Unit)
                                        and then Unit_Valid (Get_Unit (Ctx.Cur_Unit).Corresp_Decl)
                                        and then Get_Unit (Ctx.Cur_Unit).Corresp_Decl = GUnit)
                        then
                           declare
                              BSym  : constant String :=
                                "@__ada_elab_body_"
                                & Sanitize_Ident (To_String (Get_Unit (GUnit).Full_Name));
                              Dummy : Unbounded_String;
                           begin
                              Add_Extern_Func (Ctx.E, BSym,
                                "extern func " & BSym & "() -> void cc ""c""");
                              Emit_Call_Or_Invoke (Ctx, BSym, "", "", Dummy);
                           end;
                        end if;
                        if not Is_Terminated (Ctx.E) then
                           if Same_U then
                              Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = global i8 = 0, align 1");
                           else
                              Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global i8");
                           end if;
                           Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                           Emit_Inst (Ctx.E, GV & " = load.i8 " & GA & ", align 1");
                           Emit_Inst (Ctx.E, Bad & " = cmp_eq.i8 " & GV & ", 0");
                           Emit_Check_Fail_If (Ctx, Bad, Program_Error_Tag (Ctx));
                        end if;
                     end;
                  end if;
               end;
            end if;
            if Ctx.Sem /= null and then Has_Sem (Decl) then
               declare
                  SI_D   : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
                  FObjs  : constant Node_Vecs.Vector := SI_D.Formal_Obj_Decls;
                  FAlias : constant Node_Vecs.Vector := SI_D.Formal_Alias_Defs;
                  G_Spec : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Rec.C1) then
                     G_Spec := Get_Node (Rec.C1).Sem_Decl;
                     if not Node_Valid (G_Spec) and then Node_Valid (Get_Node (Rec.C1).Sem_Def) then
                        G_Spec := Decl_Of_Def_Name (Get_Node (Rec.C1).Sem_Def);
                     elsif not Node_Valid (G_Spec)
                       and then Get_Node (Rec.C1).Expr_Kind = A_Selected_Component
                       and then Node_Valid (Get_Node (Rec.C1).C2)
                     then
                        G_Spec := Get_Node (Get_Node (Rec.C1).C2).Sem_Decl;
                        if not Node_Valid (G_Spec) and then Node_Valid (Get_Node (Get_Node (Rec.C1).C2).Sem_Def) then
                           G_Spec := Decl_Of_Def_Name (Get_Node (Get_Node (Rec.C1).C2).Sem_Def);
                        end if;
                     end if;
                  end if;
                  for FI in 1 .. Natural (FObjs.Length) loop
                     declare
                        FObj : constant Node_Id := FObjs.Element (FI);
                        FORc : Node_Rec         := Get_Node (FObj);
                        FDN  : constant Node_Id := First_Def_Name (FObj);
                     begin
                        -- RM 12.4(11): Preserve constrained formal subtype (e.g. constrained access
                        -- subtype `LINK` inside an enclosing generic instance `NEWGEN` stripped by
                        -- Subst_Type to unconstrained `ACCPRIV`) so formal `in` object initialization
                        -- performs the constraint check BEFORE package body elaboration!
                        if FORc.Elem_Kind = A_Declaration
                          and then FORc.Decl_Kind = A_Constant_Declaration
                          and then Node_Valid (FDN)
                          and then Node_Valid (G_Spec)
                          and then Get_Node (G_Spec).Elem_Kind = A_Declaration
                          and then Get_Node (G_Spec).Decl_Kind in
                            A_Generic_Package_Declaration
                            | A_Generic_Procedure_Declaration
                            | A_Generic_Function_Declaration
                        then
                           declare
                              Want_Nm : constant String     := To_Lower (Name_Text (Get_Node (FDN).Name));
                              Formals : constant List_Slice := Get_Node (G_Spec).L5;
                              Cur_B   : constant Node_Id    :=
                                (if Node_Valid (FORc.Sem_Type) then Base_Type_Decl (FORc.Sem_Type) else Nil_Node_Id);
                           begin
                              for FK in 1 .. List_Length (Formals) loop
                                 declare
                                    FD : constant Node_Id  := List_Item (Formals, FK);
                                    FR : constant Node_Rec := Get_Node (FD);
                                 begin
                                    if FR.Elem_Kind = A_Declaration
                                      and then FR.Decl_Kind = A_Formal_Object_Declaration
                                      and then FR.Mode_Kind in A_Default_In_Mode | An_In_Mode
                                      and then Node_Valid (FR.Sem_Type)
                                      and then FR.Sem_Type /= FORc.Sem_Type
                                      and then Get_Node (FR.Sem_Type).Elem_Kind = A_Declaration
                                      and then Get_Node (FR.Sem_Type).Decl_Kind = A_Subtype_Declaration
                                      and then Node_Valid (Get_Node (FR.Sem_Type).C2)
                                      and then Get_Node (Get_Node (FR.Sem_Type).C2).Def_Kind = A_Subtype_Indication
                                      and then Node_Valid (Get_Node (Get_Node (FR.Sem_Type).C2).C2)
                                      and then Node_Valid (Cur_B)
                                      and then Base_Type_Decl (FR.Sem_Type) = Cur_B
                                    then
                                       for FM in 1 .. List_Length (FR.L1) loop
                                          if To_Lower (Name_Text (Get_Node (List_Item (FR.L1, FM)).Name)) = Want_Nm then
                                             FORc.Sem_Type := FR.Sem_Type;
                                             Set_Node (FObj, FORc);
                                             declare
                                                DNR : Node_Rec := Get_Node (FDN);
                                             begin
                                                DNR.Sem_Type := FR.Sem_Type;
                                                Set_Node (FDN, DNR);
                                             end;
                                             exit;
                                          end if;
                                       end loop;
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                        Emit_Decl_Item (Ctx, FObj, Is_Global, Export_All);
                     end;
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
