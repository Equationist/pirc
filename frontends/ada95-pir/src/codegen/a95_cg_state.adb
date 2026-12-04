-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Code generation state, type layouts, tagged vtable/Tag descriptors,
-- variable/subprogram/task/protected bindings, static links, and unified
-- scope cleanup (masters, finalization, secondary stack, dynamic stack).

with Ada.Strings.Fixed;
with A95_Lib;
with A95_Sem.Types;
with Asis; use Asis;

with A95_Containers;

package body A95_CG_State is

   use A95_Sem;
   use A95_Sem.Types;
   use Asis.Store;
   use type A95_Univ.Static_Val_Kind;
   use type A95_Containers.Count_Type;

   -- =========================================================================
   -- Internal Utilities
   -- =========================================================================

   function Strip_At (S : String) return String is
   begin
      if S'Length > 0 and then S (S'First) = '@' then
         return S (S'First + 1 .. S'Last);
      end if;
      return S;
   end Strip_At;

   function Safe_Align (A : Natural) return Positive is
   begin
      if A = 0 then
         return 1;
      else
         return A;
      end if;
   end Safe_Align;

   function Sel_Node (Cond : Boolean; T, F : Node_Id) return Node_Id is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Node;

   function Sel_Slice (Cond : Boolean; T, F : List_Slice) return List_Slice is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Slice;

   function Safe_C1 (N : Node_Id) return Node_Id is
   begin
      if Node_Valid (N) then
         return Get_Node (N).C1;
      else
         return Nil_Node_Id;
      end if;
   end Safe_C1;

   function Safe_C2 (N : Node_Id) return Node_Id is
   begin
      if Node_Valid (N) then
         return Get_Node (N).C2;
      else
         return Nil_Node_Id;
      end if;
   end Safe_C2;

   function Safe_Decl_Of_Def (Def : Node_Id) return Node_Id is
   begin
      if Node_Valid (Def) then
         return Decl_Of_Def_Name (Def);
      else
         return Nil_Node_Id;
      end if;
   end Safe_Decl_Of_Def;

   function Safe_Full_Base (T : Node_Id) return Node_Id is
   begin
      if Node_Valid (T) then
         return Full_Type_Decl (Base_Type_Decl (T));
      else
         return Nil_Node_Id;
      end if;
   end Safe_Full_Base;

   function Opt_Pir_Type (U : Unbounded_String; Fallback : String) return String is
   begin
      if Length (U) > 0 then
         return To_String (U);
      else
         return Fallback;
      end if;
   end Opt_Pir_Type;

   procedure Find_Registered_Var
     (Ctx   : Context;
      Def   : Node_Id;
      Decl  : Node_Id;
      V     : out Var_Info;
      Found : out Boolean)
   is
      Cur     : Var_Maps.Cursor;
      Empty_V : Var_Info;
   begin
      Found := False;
      V     := Empty_V;
      if Node_Valid (Def) then
         Cur := Var_Maps.Find (Ctx.Vars, Def);
         if Var_Maps.Has_Element (Cur) then
            V     := Var_Maps.Element (Cur);
            Found := True;
            return;
         end if;
      end if;
      if Node_Valid (Decl) then
         Cur := Var_Maps.Find (Ctx.Vars, Decl);
         if Var_Maps.Has_Element (Cur) then
            V     := Var_Maps.Element (Cur);
            Found := True;
            return;
         end if;
         declare
            DN : constant Node_Id := First_Def_Name (Decl);
         begin
            if Node_Valid (DN) then
               Cur := Var_Maps.Find (Ctx.Vars, DN);
               if Var_Maps.Has_Element (Cur) then
                  V     := Var_Maps.Element (Cur);
                  Found := True;
                  return;
               end if;
            end if;
         end;
      end if;
   end Find_Registered_Var;

   function Align_Up (Val : Natural; Align : Natural) return Natural is
      A : constant Natural := Natural'Max (1, Align);
      R : constant Natural := Val mod A;
   begin
      if R = 0 then
         return Val;
      else
         return Val + (A - R);
      end if;
   end Align_Up;

   function Clamp_Nat (V : Integer_64) return Natural is
   begin
      if V <= 0 then
         return 0;
      elsif V >= Integer_64 (Natural'Last) then
         return Natural'Last;
      else
         return Natural (V);
      end if;
   end Clamp_Nat;

   function Sanitize_Ident (S : String) return String is
      Low : constant String := To_Lower (S);
      Hex : constant String := "0123456789ABCDEF";
      Res : Unbounded_String;
   begin
      if Low = """+""" then return "op_plus";
      elsif Low = """-""" then return "op_minus";
      elsif Low = """*""" then return "op_mul";
      elsif Low = """/""" then return "op_div";
      elsif Low = """=""" then return "op_eq";
      elsif Low = """/=""" then return "op_ne";
      elsif Low = """<""" then return "op_lt";
      elsif Low = """<=""" then return "op_le";
      elsif Low = """>""" then return "op_gt";
      elsif Low = """>=""" then return "op_ge";
      elsif Low = """&""" then return "op_cat";
      elsif Low = """**""" then return "op_pow";
      elsif Low = """mod""" then return "op_mod";
      elsif Low = """rem""" then return "op_rem";
      elsif Low = """abs""" then return "op_abs";
      elsif Low = """not""" then return "op_not";
      elsif Low = """and""" then return "op_and";
      elsif Low = """or""" then return "op_or";
      elsif Low = """xor""" then return "op_xor";
      end if;

      for I in Low'Range loop
         declare
            C : constant Character := Low (I);
            P : Natural := Character'Pos (C);
         begin
            if (C >= 'a' and then C <= 'z')
              or else (C >= '0' and then C <= '9')
              or else C = '_'
            then
               Append (Res, C);
            elsif C = '.' then
               Append (Res, "__");
            elsif P >= 128 then
               -- Lossless Latin-1 lowercase normalization (RM 2.1/2.3)
               if (P >= 16#C0# and then P <= 16#D6#)
                 or else (P >= 16#D8# and then P <= 16#DE#)
               then
                  P := P + 32;
               end if;
               Append (Res, "_x");
               Append (Res, Hex (P / 16 + 1));
               Append (Res, Hex (P mod 16 + 1));
               Append (Res, '_');
            elsif C /= '"' and then C /= ''' then
               Append (Res, '_');
            end if;
         end;
      end loop;

      if Length (Res) = 0 then
         return "anon";
      end if;
      return To_String (Res);
   end Sanitize_Ident;

   function Sanitize_Unit_Name (S : String) return String is
      Res : String := To_Lower (S);
   begin
      for I in Res'Range loop
         if not ((Res (I) in 'a' .. 'z' or else Res (I) in '0' .. '9' or else Res (I) = '_')) then
            Res (I) := '_';
         end if;
      end loop;
      return Res;
   end Sanitize_Unit_Name;

   function Resolve_Type_Mark (Mark : Node_Id) return Node_Id is
      M : Node_Id := Mark;
   begin
      if not Node_Valid (M) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (M);
      begin
         if R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication then
            if Node_Valid (R.C1)
              and then Get_Node (R.C1).Elem_Kind = An_Expression
              and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
              and then Get_Node (R.C1).Attr_Kind = A_Base_Attribute
              and then not Node_Valid (R.C2)
            then
               M := R.C1;
            elsif Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            else
               M := R.C1;
            end if;
         elsif R.Elem_Kind = A_Definition and then R.Def_Kind = A_Component_Definition then
            if Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            end if;
            return Resolve_Type_Mark (R.C1);
         end if;
      end;

      if not Node_Valid (M) then
         return Nil_Node_Id;
      end if;

      declare
         R : constant Node_Rec := Get_Node (M);
      begin
         if R.Elem_Kind = An_Expression and then R.Expr_Kind = An_Attribute_Reference then
            if R.Attr_Kind = A_Base_Attribute and then Node_Valid (R.C1) then
               return Base_Type_Decl (Resolve_Type_Mark (R.C1));
            elsif R.Attr_Kind = A_Class_Attribute then
               if Node_Valid (R.Sem_Type) then
                  return R.Sem_Type;
               elsif Node_Valid (R.C1) then
                  return Resolve_Type_Mark (R.C1);
               end if;
            end if;
         end if;

         if R.Elem_Kind = A_Declaration then
            return M;
         elsif Node_Valid (R.Sem_Type) then
            return R.Sem_Type;
         elsif Node_Valid (R.Sem_Def) then
            return Decl_Of_Def_Name (R.Sem_Def);
         elsif Node_Valid (R.Sem_Decl) then
            return R.Sem_Decl;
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
               elsif Node_Valid (SR.Sem_Decl) then
                  return SR.Sem_Decl;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Type_Mark;

   function Resolve_Type_From_Mark (Mark : Node_Id) return Node_Id is
   begin
      return Resolve_Type_Mark (Mark);
   end Resolve_Type_From_Mark;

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
                 and then (Get_Node (R.C2).Constraint_Kind = An_Index_Constraint or else Get_Node (R.C2).Constraint_Kind = A_Discriminant_Constraint)
               then
                  return False;
               end if;
               Cur := Resolve_Type_Mark (R.C1);
            elsif R.Elem_Kind = A_Declaration and then R.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (R.C2) and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (R.C2).C2)
                 and then (Get_Node (Get_Node (R.C2).C2).Constraint_Kind = An_Index_Constraint or else Get_Node (Get_Node (R.C2).C2).Constraint_Kind = A_Discriminant_Constraint)
               then
                  return False;
               end if;
               declare
                  Nxt : Node_Id;
               begin
                  if Node_Valid (R.C2) and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication then
                     Nxt := Resolve_Type_Mark (Get_Node (R.C2).C1);
                  else
                     Nxt := Full_Type_Decl (Cur);
                  end if;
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
                       and then (Get_Node (FR.C1).Def_Kind = A_Known_Discriminant_Part or else Get_Node (FR.C1).Def_Kind = An_Unknown_Discriminant_Part)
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
                             and then (Get_Node (Get_Node (PSub).C2).Constraint_Kind = An_Index_Constraint or else Get_Node (Get_Node (PSub).C2).Constraint_Kind = A_Discriminant_Constraint)
                           then
                              return False;
                           end if;
                           declare
                              Par : constant Node_Id := Resolve_Type_Mark (PSub);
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

   procedure Collect_Record_Discs
     (Rec_Type   : Node_Id;
      Disc_Defs  : out Asis.Store.Node_Vecs.Vector;
      Disc_Types : out Asis.Store.Node_Vecs.Vector)
   is
      Probe_R : Node_Id := Nil_Node_Id;
   begin
      if Node_Valid (Rec_Type) then
         Probe_R := Full_Type_Decl (Base_Type_Decl (Rec_Type));
      end if;
      Asis.Store.Node_Vecs.Clear (Disc_Defs);
      Asis.Store.Node_Vecs.Clear (Disc_Types);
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
                        DT : Node_Id           := Resolve_Type_Mark (DR.C1);
                     begin
                        if not Node_Valid (DT) then
                           DT := DR.Sem_Type;
                        end if;
                        for NI in 1 .. List_Length (DR.L1) loop
                           declare
                              DN : constant Node_Id := List_Item (DR.L1, NI);
                           begin
                              Asis.Store.Node_Vecs.Append (Disc_Defs, DN);
                              if Node_Valid (DT) then
                                 Asis.Store.Node_Vecs.Append (Disc_Types, DT);
                              else
                                 Asis.Store.Node_Vecs.Append (Disc_Types, Get_Node (DN).Sem_Type);
                              end if;
                           end;
                        end loop;
                     end;
                  end loop;
               end;
               exit;
            elsif Node_Valid (PR.C2)
              and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
              and then (Get_Node (PR.C2).Type_Kind = A_Derived_Type_Definition or else Get_Node (PR.C2).Type_Kind = A_Derived_Record_Extension_Definition)
              and then Node_Valid (Get_Node (PR.C2).C1)
            then
               declare
                  Par_M  : constant Node_Id := Resolve_Type_Mark (Get_Node (PR.C2).C1);
                  P_Next : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Par_M) then
                     P_Next := Full_Type_Decl (Base_Type_Decl (Par_M));
                  end if;
                  exit when not Node_Valid (P_Next) or else P_Next = Probe_R;
                  Probe_R := P_Next;
               end;
            else
               exit;
            end if;
         end;
      end loop;
   end Collect_Record_Discs;

   function Resolve_Disc_Assoc_Index
     (Disc_Defs : Asis.Store.Node_Vecs.Vector;
      Sel_Node  : Node_Id;
      Pos_Idx   : Positive) return Natural
   is
   begin
      if Node_Valid (Sel_Node) then
         declare
            SR : constant Node_Rec := Get_Node (Sel_Node);
         begin
            if SR.Name /= Nil_Name_Id then
               declare
                  Want : constant String := To_Lower (Name_Text (SR.Name));
               begin
                  for DI in 1 .. Natural (Asis.Store.Node_Vecs.Length (Disc_Defs)) loop
                     declare
                        DN : constant Node_Id := Asis.Store.Node_Vecs.Element (Disc_Defs, DI);
                     begin
                        if Get_Node (DN).Name /= Nil_Name_Id
                          and then To_Lower (Name_Text (Get_Node (DN).Name)) = Want
                        then
                           return DI;
                        end if;
                     end;
                  end loop;
               end;
            end if;
            if Node_Valid (SR.Sem_Def) then
               for DI in 1 .. Natural (Asis.Store.Node_Vecs.Length (Disc_Defs)) loop
                  if Asis.Store.Node_Vecs.Element (Disc_Defs, DI) = SR.Sem_Def then
                     return DI;
                  end if;
               end loop;
            end if;
         end;
         return 0;
      elsif Pos_Idx <= Natural (Asis.Store.Node_Vecs.Length (Disc_Defs)) then
         return Pos_Idx;
      end if;
      return 0;
   end Resolve_Disc_Assoc_Index;

   function Find_Storage_Pool_Expr (Acc_T : Node_Id) return Node_Id is
      function Search (T : Node_Id; Depth : Natural) return Node_Id is
         Cur : Node_Id := Nil_Node_Id;

         function Scan_Slice (L : List_Slice; Target : Node_Id) return Node_Id is
            T_Full : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Target));
         begin
            for I in 1 .. List_Length (L) loop
               declare
                  It : constant Node_Id  := List_Item (L, I);
                  IR : constant Node_Rec := Get_Node (It);
               begin
                  if IR.Elem_Kind = A_Clause
                    and then IR.Clause_Kind = A_Representation_Clause
                    and then IR.Rep_Clause_Kind = An_Attribute_Definition_Clause
                    and then Node_Valid (IR.C1)
                    and then Get_Node (IR.C1).Expr_Kind = An_Attribute_Reference
                    and then Get_Node (IR.C1).Attr_Kind = A_Storage_Pool_Attribute
                    and then Node_Valid (IR.C2)
                  then
                     declare
                        Pfx_T  : constant Node_Id := Resolve_Type_Mark (Get_Node (IR.C1).C1);
                        P_Full : Node_Id := Nil_Node_Id;
                     begin
                        if Node_Valid (Pfx_T) then
                           P_Full := Full_Type_Decl (Base_Type_Decl (Pfx_T));
                        end if;
                        if P_Full = T_Full or else Pfx_T = Target then
                           return IR.C2;
                        end if;
                     end;
                  end if;
               end;
            end loop;
            return Nil_Node_Id;
         end Scan_Slice;
      begin
         if Node_Valid (T) then
            Cur := Full_Type_Decl (Base_Type_Decl (T));
         end if;
         if Depth > 8 then
            return Nil_Node_Id;
         end if;
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            declare
               Par : constant Node_Id := Get_Node (Cur).Parent;
               Hit : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Par) then
                  declare
                     PR : constant Node_Rec := Get_Node (Par);
                  begin
                     Hit := Scan_Slice (PR.L1, Cur);
                     if not Node_Valid (Hit) then
                        Hit := Scan_Slice (PR.L2, Cur);
                     end if;
                     if not Node_Valid (Hit) then
                        Hit := Scan_Slice (PR.L3, Cur);
                     end if;
                     if not Node_Valid (Hit) then
                        Hit := Scan_Slice (PR.L4, Cur);
                     end if;
                     if Node_Valid (Hit) then
                        -- Chase `for T2'Storage_Pool use T1'Storage_Pool;` chains (RM 13.11)
                        if Get_Node (Hit).Elem_Kind = An_Expression
                          and then Get_Node (Hit).Expr_Kind = An_Attribute_Reference
                          and then Get_Node (Hit).Attr_Kind = A_Storage_Pool_Attribute
                          and then Node_Valid (Get_Node (Hit).C1)
                        then
                           return Search (Resolve_Type_Mark (Get_Node (Hit).C1), Depth + 1);
                        end if;
                        return Hit;
                     end if;
                  end;
               end if;
            end;
            -- RM 13.11(15): Derived access type inherits parent's storage pool unless specified
            declare
               C2 : constant Node_Id := Get_Node (Cur).C2;
            begin
               if Node_Valid (C2)
                 and then Get_Node (C2).Elem_Kind = A_Definition
                 and then Get_Node (C2).Def_Kind = A_Type_Definition
                 and then Get_Node (C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (C2).C1)
               then
                  declare
                     Sub : Node_Id := Get_Node (C2).C1;
                  begin
                     if Get_Node (Sub).Elem_Kind = A_Definition
                       and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (Sub).C1)
                     then
                        Sub := Get_Node (Sub).C1;
                     end if;
                     declare
                        Nxt : constant Node_Id := Resolve_Type_Mark (Sub);
                        NF  : Node_Id := Nil_Node_Id;
                     begin
                        if Node_Valid (Nxt) then
                           NF := Full_Type_Decl (Base_Type_Decl (Nxt));
                        end if;
                        exit when not Node_Valid (NF) or else NF = Cur;
                        Cur := NF;
                     end;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;
         return Nil_Node_Id;
      end Search;
   begin
      return Search (Acc_T, 0);
   end Find_Storage_Pool_Expr;

   function Find_Pool_Subp
     (Ctx           : Context;
      Pool_T        : Node_Id;
      Subp_Name_Low : String) return Node_Id
   is
      pragma Unreferenced (Ctx);
      Want_Low : constant String  := To_Lower (Subp_Name_Low);
      Is_SS    : constant Boolean := (Want_Low = "storage_size");
      Base_P   : Node_Id := Pool_T;
      Cur      : Node_Id := Nil_Node_Id;

      function Scan_Decls (L : List_Slice; Spec_T : Node_Id) return Node_Id is
         U_Spec : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Spec_T));
      begin
         for I in 1 .. List_Length (L) loop
            declare
               PD      : constant Node_Id  := List_Item (L, I);
               PR      : constant Node_Rec := Get_Node (PD);
               Kind_OK : Boolean := False;
            begin
               if PR.Elem_Kind = A_Declaration then
                  if Is_SS then
                     Kind_OK := (PR.Decl_Kind = A_Function_Declaration
                                 or else PR.Decl_Kind = A_Function_Body_Declaration
                                 or else PR.Decl_Kind = A_Function_Renaming_Declaration);
                  else
                     Kind_OK := (PR.Decl_Kind = A_Procedure_Declaration
                                 or else PR.Decl_Kind = A_Procedure_Body_Declaration
                                 or else PR.Decl_Kind = A_Procedure_Renaming_Declaration);
                  end if;
               end if;
               if Kind_OK then
                  declare
                     DN : constant Node_Id := First_Def_Name (PD);
                  begin
                     if Node_Valid (DN) and then To_Lower (Name_Text (Get_Node (DN).Name)) = Want_Low then
                        declare
                           P_Cnt    : Natural := 0;
                           Match    : Boolean := False;
                           Want_Cnt : constant Natural := A95_Containers.Sel_Int (Is_SS, 1, 4);
                        begin
                           for J in 1 .. List_Length (PR.L2) loop
                              declare
                                 PS  : constant Node_Id  := List_Item (PR.L2, J);
                                 PSR : constant Node_Rec := Get_Node (PS);
                              begin
                                 if P_Cnt = 0 then
                                    declare
                                       PT_Raw : constant Node_Id := Resolve_Type_Mark (PSR.C1);
                                       PT     : Node_Id := Nil_Node_Id;
                                    begin
                                       if Node_Valid (PT_Raw) then
                                          PT := Full_Type_Decl (Base_Type_Decl (PT_Raw));
                                       elsif Node_Valid (PSR.Sem_Type) then
                                          PT := Full_Type_Decl (Base_Type_Decl (PSR.Sem_Type));
                                       end if;
                                       Match := (Node_Valid (PT) and then PT = U_Spec);
                                    end;
                                 end if;
                                 P_Cnt := P_Cnt + List_Length (PSR.L1);
                              end;
                           end loop;
                           if Match and then P_Cnt = Want_Cnt then
                              return PD;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
         return Nil_Node_Id;
      end Scan_Decls;
   begin
      if Node_Valid (Pool_T) and then Is_Class_Wide (Pool_T) then
         Base_P := Specific_Type_Of (Pool_T);
      end if;
      if Node_Valid (Base_P) then
         Cur := Full_Type_Decl (Base_Type_Decl (Base_P));
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            Par : constant Node_Id := Get_Node (Cur).Parent;
            Hit : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (Par) then
               declare
                  PR : constant Node_Rec := Get_Node (Par);
               begin
                  Hit := Scan_Decls (PR.L1, Cur);
                  if not Node_Valid (Hit) then
                     Hit := Scan_Decls (PR.L2, Cur);
                  end if;
                  if not Node_Valid (Hit) then
                     Hit := Scan_Decls (PR.L3, Cur);
                  end if;
                  if Node_Valid (Hit) then
                     return Hit;
                  end if;
               end;
            end if;
         end;
         declare
            CR  : constant Node_Rec := Get_Node (Cur);
            C2  : constant Node_Id  := CR.C2;
            Sub : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (C2)
              and then Get_Node (C2).Elem_Kind = A_Definition
              and then Get_Node (C2).Def_Kind = A_Type_Definition
              and then (Get_Node (C2).Type_Kind = A_Derived_Record_Extension_Definition or else Get_Node (C2).Type_Kind = A_Derived_Type_Definition)
              and then Node_Valid (Get_Node (C2).C1)
            then
               Sub := Get_Node (C2).C1;
            elsif CR.Elem_Kind = A_Declaration
              and then CR.Decl_Kind = A_Private_Extension_Declaration
              and then Node_Valid (CR.C1)
            then
               Sub := CR.C1;
            end if;
            exit when not Node_Valid (Sub);
            if Get_Node (Sub).Elem_Kind = A_Definition
              and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Sub).C1)
            then
               Sub := Get_Node (Sub).C1;
            end if;
            declare
               Nxt : constant Node_Id := Resolve_Type_Mark (Sub);
               NF  : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Nxt) then
                  NF := Full_Type_Decl (Base_Type_Decl (Nxt));
               end if;
               exit when not Node_Valid (NF) or else NF = Cur;
               Cur := NF;
            end;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Pool_Subp;

   function Is_Protected_Subp (Decl : Node_Id) return Boolean is
      Cur : Node_Id := Decl;
   begin
      while Node_Valid (Cur) loop
         declare
            P : constant Node_Id := Get_Node (Cur).Parent;
         begin
            if not Node_Valid (P) then
               return False;
            end if;
            declare
               PR : constant Node_Rec := Get_Node (P);
            begin
               if (PR.Elem_Kind = A_Definition and then PR.Def_Kind = A_Protected_Definition)
                 or else (PR.Elem_Kind = A_Declaration
                          and then (PR.Decl_Kind = A_Protected_Type_Declaration or else PR.Decl_Kind = A_Single_Protected_Declaration or else PR.Decl_Kind = A_Protected_Body_Declaration))
               then
                  return True;
               elsif PR.Elem_Kind = A_Declaration
                 and then (PR.Decl_Kind = A_Procedure_Body_Declaration or else PR.Decl_Kind = A_Function_Body_Declaration or else PR.Decl_Kind = A_Package_Declaration or else PR.Decl_Kind = A_Package_Body_Declaration or else PR.Decl_Kind = A_Task_Body_Declaration)
               then
                  return False;
               end if;
            end;
            Cur := P;
         end;
      end loop;
      return False;
   end Is_Protected_Subp;

   function Find_Enclosing_Subp (Decl : Node_Id) return Node_Id is
      Cur : Node_Id := Decl;
   begin
      while Node_Valid (Cur) loop
         declare
            CR : constant Node_Rec := Get_Node (Cur);
            P  : constant Node_Id := CR.Parent;
         begin
            if not Node_Valid (P) then
               -- For separate subunits, jump via Sem_Decl to the parent unit's body stub
               if CR.Elem_Kind = A_Declaration
                 and then Node_Valid (CR.Sem_Decl)
                 and then CR.Sem_Decl /= Cur
                 and then Get_Node (CR.Sem_Decl).Elem_Kind = A_Declaration
                 and then ((Get_Node (CR.Sem_Decl).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (CR.Sem_Decl).Decl_Kind = A_Function_Body_Stub or else Get_Node (CR.Sem_Decl).Decl_Kind = A_Package_Body_Stub or else Get_Node (CR.Sem_Decl).Decl_Kind = A_Task_Body_Stub or else Get_Node (CR.Sem_Decl).Decl_Kind = A_Protected_Body_Stub)
                           or else (CR.Decl_Kind = A_Package_Body_Declaration
                                    and then Get_Node (CR.Sem_Decl).Decl_Kind = A_Package_Declaration
                                    and then Get_Node (CR.Sem_Decl).Unit /= CR.Unit))
               then
                  Cur := CR.Sem_Decl;
               else
                  return Nil_Node_Id;
               end if;
            else
               declare
                  PR : constant Node_Rec := Get_Node (P);
               begin
                  if PR.Elem_Kind = A_Declaration then
                     case PR.Decl_Kind is
                        when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
                           if Node_Valid (PR.Sem_Decl) then
                              return PR.Sem_Decl;
                           end if;
                           return P;
                        when A_Task_Body_Declaration | An_Entry_Body_Declaration =>
                           -- Task & entry bodies register their capture frame under the body node itself
                           return P;
                        when A_Protected_Type_Declaration
                           | A_Single_Protected_Declaration
                           | A_Protected_Body_Declaration =>
                           -- Protected subprograms receive %__prot rather than an enclosing subp SL
                           -- unless the protected object itself is nested inside a subprogram
                           null;
                        when others =>
                           null;
                     end case;
                  end if;
               end;
               Cur := P;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Enclosing_Subp;

   function Get_Decl_Sem_Info (Ctx : Context; Decl : Node_Id) return Sem_Info_Rec is
      Info : Sem_Info_Rec;
      Def  : Node_Id;
   begin
      if Ctx.Sem = null or else not Node_Valid (Decl) then
         return Info;
      end if;
      if Has_Sem (Decl) then
         Info := Get_Sem (Ctx.Sem, Decl);
      end if;
      Def := First_Def_Name (Decl);
      if Node_Valid (Def) and then Has_Sem (Def) then
         declare
            DI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Def);
         begin
            if not Info.Is_Imported and then DI.Is_Imported then
               Info.Is_Imported := True;
            end if;
            if not Info.Is_Exported and then DI.Is_Exported then
               Info.Is_Exported := True;
            end if;
            if Length (Info.Link_Name) = 0 and then Length (DI.Link_Name) > 0 then
               Info.Link_Name := DI.Link_Name;
            end if;
            if Info.Convention = Conv_Ada and then DI.Convention /= Conv_Ada then
               Info.Convention := DI.Convention;
            end if;
            if not Info.Has_Size and then DI.Has_Size then
               Info.Has_Size  := True;
               Info.Size_Bits := DI.Size_Bits;
            end if;
            if not Info.Has_Align and then DI.Has_Align then
               Info.Has_Align   := True;
               Info.Align_Bytes := DI.Align_Bytes;
            end if;
            if not Info.Has_Comp_Size and then DI.Has_Comp_Size then
               Info.Has_Comp_Size  := True;
               Info.Comp_Size_Bits := DI.Comp_Size_Bits;
            end if;
            if not Info.Has_Address and then DI.Has_Address then
               Info.Has_Address  := True;
               Info.Address_Expr := DI.Address_Expr;
            end if;
            if not Info.Has_Comp_Clause and then DI.Has_Comp_Clause then
               Info.Has_Comp_Clause := True;
               Info.Comp_Pos_Bytes  := DI.Comp_Pos_Bytes;
               Info.Comp_First_Bit  := DI.Comp_First_Bit;
               Info.Comp_Last_Bit   := DI.Comp_Last_Bit;
            end if;
            if not Info.Has_Ext_Tag and then DI.Has_Ext_Tag then
               Info.Has_Ext_Tag := True;
               Info.Ext_Tag_Str := DI.Ext_Tag_Str;
            end if;
         end;
      end if;
      return Info;
   end Get_Decl_Sem_Info;

   procedure Try_Get_Static_I64
     (Ctx   : Context;
      Expr  : Node_Id;
      Val   : out Integer_64;
      Found : out Boolean)
   is
   begin
      Val   := 0;
      Found := False;
      if not Node_Valid (Expr) then
         return;
      end if;
      if Ctx.Sem /= null and then Has_Sem (Expr) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Expr);
         begin
            if SI.Has_Static_Val then
               if SI.Static_Val.Kind = A95_Univ.SV_Int
                 and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
               then
                  Val   := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                  Found := True;
                  return;
               elsif SI.Static_Val.Kind = A95_Univ.SV_Enum then
                  Val   := SI.Static_Val.Enum_Pos;
                  Found := True;
                  return;
               end if;
            end if;
         end;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind = An_Expression then
            if R.Expr_Kind = An_Integer_Literal then
               declare
                  BI : A95_Univ.Big_Int;
                  Ok : Boolean;
               begin
                  A95_Univ.Parse_Ada_Int (Name_Text (R.Name), BI, Ok);
                  if Ok and then A95_Univ.Fits_I64 (BI) then
                     Val   := A95_Univ.To_I64 (BI);
                     Found := True;
                     return;
                  end if;
               end;
            elsif R.Expr_Kind = A_Character_Literal then
               declare
                  S : constant String := Name_Text (R.Name);
               begin
                  if S'Length = 3 and then S (S'First) = ''' and then S (S'Last) = ''' then
                     Val   := Integer_64 (Character'Pos (S (S'First + 1)));
                     Found := True;
                     return;
                  end if;
               end;
            elsif R.Expr_Kind = A_Parenthesized_Expression then
               Try_Get_Static_I64 (Ctx, R.C1, Val, Found);
               return;
            elsif R.Expr_Kind = A_Function_Call and then not R.Is_Prefix_Call
              and then Node_Valid (R.C1) and then List_Length (R.L1) = 1
            then
               declare
                  Op_R   : constant Node_Rec := Get_Node (R.C1);
                  A1     : constant Node_Id := Get_Node (List_Item (R.L1, 1)).C2;
                  Sub    : Integer_64;
                  Sub_Ok : Boolean;
               begin
                  if Op_R.Op_Kind = A_Unary_Minus_Operator then
                     Try_Get_Static_I64 (Ctx, A1, Sub, Sub_Ok);
                     if Sub_Ok then
                        Val   := -Sub;
                        Found := True;
                        return;
                     end if;
                  elsif Op_R.Op_Kind = A_Unary_Plus_Operator then
                     Try_Get_Static_I64 (Ctx, A1, Sub, Sub_Ok);
                     if Sub_Ok then
                        Val   := Sub;
                        Found := True;
                        return;
                     end if;
                  end if;
               end;
            elsif R.Expr_Kind = An_Identifier then
               declare
                  Decl : Node_Id := R.Sem_Decl;
               begin
                  if not Node_Valid (Decl) and then Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if Node_Valid (Decl) then
                     declare
                        DR : constant Node_Rec := Get_Node (Decl);
                     begin
                        if DR.Decl_Kind = A_Constant_Declaration
                          and then DR.Is_Part_Of_Instance
                          and then Node_Valid (DR.Sem_Inst_From)
                          and then Get_Node (DR.Sem_Inst_From).Decl_Kind = A_Formal_Object_Declaration
                          and then Unit_Valid (Get_Node (DR.Sem_Inst_From).Unit)
                          and then Get_Unit (Get_Node (DR.Sem_Inst_From).Unit).Origin = A_Predefined_Unit
                          and then Node_Valid (DR.C2)
                        then
                           Try_Get_Static_I64 (Ctx, DR.C2, Val, Found);
                           return;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end if;
      end;
   end Try_Get_Static_I64;

   procedure Try_Get_Discrete_Range_Static
     (Ctx    : Context;
      DR     : Node_Id;
      Lo     : out Integer_64;
      Hi     : out Integer_64;
      Idx_T  : out Node_Id;
      Found  : out Boolean)
   is
      R : Node_Rec;
   begin
      Lo    := 0;
      Hi    := -1;
      Idx_T := Nil_Node_Id;
      Found := False;
      if not Node_Valid (DR) then
         return;
      end if;
      R := Get_Node (DR);
      Idx_T := R.Sem_Type;

      -- Range attribute references (`S_Dyn'Range`, `Arr_T'Range`):
      -- Do NOT trust Get_Sem(DR).Has_Static_Lo/Hi, because semantic analysis
      -- stamps the index base type's static bounds onto DR even when the prefix
      -- is a dynamically-constrained array object (`S_Dyn'Range`).
      if R.Elem_Kind = A_Definition
        and then ((R.Def_Kind = A_Constraint
                   and then R.Constraint_Kind = A_Range_Attribute_Reference)
                  or else ((R.Def_Kind = A_Discrete_Subtype_Definition or else R.Def_Kind = A_Discrete_Range)
                           and then R.Disc_Range_Kind = A_Discrete_Range_Attribute_Reference))
      then
         declare
            Attr : constant Node_Id := R.C3;
            Pfx  : Node_Id := Nil_Node_Id;
            PD   : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (Attr) then
               Pfx := Get_Node (Attr).C1;
            end if;
            if Node_Valid (Pfx) then
               declare
                  PR : constant Node_Rec := Get_Node (Pfx);
               begin
                  if PR.Elem_Kind = An_Expression and then PR.Expr_Kind = A_Selected_Component
                    and then Node_Valid (PR.C2)
                  then
                     if Node_Valid (Get_Node (PR.C2).Sem_Decl) then
                        PD := Get_Node (PR.C2).Sem_Decl;
                     elsif Node_Valid (Get_Node (PR.C2).Sem_Def) then
                        PD := Decl_Of_Def_Name (Get_Node (PR.C2).Sem_Def);
                     end if;
                  else
                     if Node_Valid (PR.Sem_Decl) then
                        PD := PR.Sem_Decl;
                     elsif Node_Valid (PR.Sem_Def) then
                        PD := Decl_Of_Def_Name (PR.Sem_Def);
                     end if;
                  end if;
               end;
            end if;
            -- Only treat as static if the prefix itself is a static scalar subtype/type mark
            if Node_Valid (PD) and then Get_Node (PD).Elem_Kind = A_Declaration
              and then (Get_Node (PD).Decl_Kind in A_Type_Declaration or else Get_Node (PD).Decl_Kind = A_Subtype_Declaration)
              and then not Is_Array (PD)
              and then not Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, PD)
              and then Ctx.Sem /= null and then Has_Sem (PD)
            then
               declare
                  PSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, PD);
               begin
                  if PSI.Has_Static_Lo and then PSI.Has_Static_Hi then
                     if PSI.Static_Lo.Kind = A95_Univ.SV_Int
                       and then PSI.Static_Hi.Kind = A95_Univ.SV_Int
                       and then A95_Univ.Fits_I64 (PSI.Static_Lo.Int_Val)
                       and then A95_Univ.Fits_I64 (PSI.Static_Hi.Int_Val)
                     then
                        Lo    := A95_Univ.To_I64 (PSI.Static_Lo.Int_Val);
                        Hi    := A95_Univ.To_I64 (PSI.Static_Hi.Int_Val);
                        Found := True;
                        return;
                     elsif PSI.Static_Lo.Kind = A95_Univ.SV_Enum
                       and then PSI.Static_Hi.Kind = A95_Univ.SV_Enum
                     then
                        Lo    := PSI.Static_Lo.Enum_Pos;
                        Hi    := PSI.Static_Hi.Enum_Pos;
                        Found := True;
                        return;
                     end if;
                  end if;
               end;
            end if;
            return;
         end;
      end if;

      if Ctx.Sem /= null and then Has_Sem (DR) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, DR);
         begin
            if SI.Has_Static_Lo and then SI.Has_Static_Hi then
               if SI.Static_Lo.Kind = A95_Univ.SV_Int
                 and then SI.Static_Hi.Kind = A95_Univ.SV_Int
                 and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val)
                 and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val)
               then
                  Lo    := A95_Univ.To_I64 (SI.Static_Lo.Int_Val);
                  Hi    := A95_Univ.To_I64 (SI.Static_Hi.Int_Val);
                  Found := True;
                  return;
               elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum
                 and then SI.Static_Hi.Kind = A95_Univ.SV_Enum
               then
                  Lo    := SI.Static_Lo.Enum_Pos;
                  Hi    := SI.Static_Hi.Enum_Pos;
                  Found := True;
                  return;
               end if;
            end if;
         end;
      end if;

      if R.Elem_Kind = A_Definition then
         if (R.Def_Kind = A_Discrete_Subtype_Definition or else R.Def_Kind = A_Discrete_Range) then
            case R.Disc_Range_Kind is
               when A_Discrete_Simple_Expression_Range =>
                  declare
                     Ok1, Ok2 : Boolean;
                  begin
                     Try_Get_Static_I64 (Ctx, R.C1, Lo, Ok1);
                     if Ok1 then
                        Try_Get_Static_I64 (Ctx, R.C2, Hi, Ok2);
                        Found := Ok2;
                     end if;
                     return;
                  end;
               when A_Discrete_Subtype_Indication =>
                  if Node_Valid (R.C2) then
                     declare
                        OK   : Boolean;
                        TmpT : Node_Id;
                     begin
                        Try_Get_Discrete_Range_Static (Ctx, R.C2, Lo, Hi, TmpT, OK);
                        if not Node_Valid (TmpT) and then Node_Valid (R.C1) then
                           TmpT := Resolve_Type_From_Mark (R.C1);
                        end if;
                        Idx_T := TmpT;
                        Found := OK;
                        return;
                     end;
                  else
                     declare
                        MT : constant Node_Id := Resolve_Type_From_Mark (R.C1);
                     begin
                        if Node_Valid (MT) then
                           Idx_T := MT;
                           if Ctx.Sem /= null and then Has_Sem (MT) then
                              declare
                                 SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, MT);
                              begin
                                 if SI.Has_Static_Lo and then SI.Has_Static_Hi then
                                    if SI.Static_Lo.Kind = A95_Univ.SV_Int
                                      and then SI.Static_Hi.Kind = A95_Univ.SV_Int
                                      and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val)
                                      and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val)
                                    then
                                       Lo    := A95_Univ.To_I64 (SI.Static_Lo.Int_Val);
                                       Hi    := A95_Univ.To_I64 (SI.Static_Hi.Int_Val);
                                       Found := True;
                                       return;
                                    elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum
                                      and then SI.Static_Hi.Kind = A95_Univ.SV_Enum
                                    then
                                       Lo    := SI.Static_Lo.Enum_Pos;
                                       Hi    := SI.Static_Hi.Enum_Pos;
                                       Found := True;
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
               when others =>
                  return;
            end case;
         elsif R.Def_Kind = A_Constraint and then R.Constraint_Kind = A_Simple_Expression_Range then
            declare
               Ok1, Ok2 : Boolean;
            begin
               Try_Get_Static_I64 (Ctx, R.C1, Lo, Ok1);
               if Ok1 then
                  Try_Get_Static_I64 (Ctx, R.C2, Hi, Ok2);
                  Found := Ok2;
               end if;
               return;
            end;
         elsif R.Def_Kind = A_Subtype_Indication then
            if Node_Valid (R.C2) then
               Try_Get_Discrete_Range_Static (Ctx, R.C2, Lo, Hi, Idx_T, Found);
               return;
            end if;
         end if;
      end if;
   end Try_Get_Discrete_Range_Static;

   -- =========================================================================
   -- Pair Key Hashing
   -- =========================================================================

   function Pair_Hash (K : Unsigned_64) return A95_Containers.Hash_Type is
      Mixed : constant Unsigned_64 := (K xor Shift_Right (K, 32)) * 16#9E37_79B1#;
   begin
      return A95_Containers.Hash_Type (Mixed and 16#FFFF_FFFF#);
   end Pair_Hash;

   function Field_Is_Inline_Array (FE : Field_Entry; CTI : Type_Info) return Boolean is
   begin
      return FE.Has_Explicit_Offset
        and then (CTI.Kind = TK_Unconstrained_Array
                  or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic));
   end Field_Is_Inline_Array;

   function Make_Pair_Key (A, B : Node_Id) return Unsigned_64 is
   begin
      return Shift_Left (Unsigned_64 (A), 32) or Unsigned_64 (B);
   end Make_Pair_Key;

   -- =========================================================================
   -- Context Lifecycle & Subprogram State Snapshots
   -- =========================================================================

   procedure Reset_Subp_State (Ctx : Context) is
   begin
      Ctx.Cur_Subp_Node  := Nil_Node_Id;
      Ctx.Cur_Ret_Type   := Nil_Node_Id;
      Ctx.Cur_Ret_Comp   := False;
      Ctx.Cur_Ret_Uncon  := False;
      Ctx.Cur_Ret_By_Ref := False;
      Ctx.Cur_Ret_Ptr    := Null_Unbounded_String;
      Ctx.Cur_Frame_Reg  := Null_Unbounded_String;
      Ctx.Cur_Frame_Type := Null_Unbounded_String;
      Node_Int_Maps.Clear (Ctx.Cur_Frame_Slots);
      Ctx.Cur_SL_Reg     := Null_Unbounded_String;
      Ctx.Cur_Master_Reg := Null_Unbounded_String;
      Ctx.Cur_Fin_Reg    := Null_Unbounded_String;
      Ctx.Cur_Task_Reg   := Null_Unbounded_String;
      Ctx.Cur_Prot_Reg   := Null_Unbounded_String;
      Ctx.Cur_Is_Func    := False;
      Loop_Vecs.Clear (Ctx.Loops);
      Handler_Vecs.Clear (Ctx.Handlers);
      Cleanup_Vecs.Clear (Ctx.Cleanups);
      Copy_Out_Vecs.Clear (Ctx.Copy_Outs);
   end Reset_Subp_State;

   procedure Init_Context
     (Ctx           : in out Context;
      Sem           : A95_Sem.Sem_Context;
      Target_Triple : String;
      Enable_Checks : Boolean;
      Emit_Main     : Boolean;
      Ptr_Bytes     : Positive := 8)
   is
   begin
      if Ctx = null then
         Ctx := new Context_Rec;
      end if;
      Pir_Emit.Init (Ctx.E, Target_Triple);
      Ctx.Sem           := Sem;
      Ctx.Enable_Checks := Enable_Checks;
      Ctx.Emit_Main     := Emit_Main;
      Ctx.Target_Triple := To_Unbounded_String (Target_Triple);
      Ctx.Ptr_Bytes     := Ptr_Bytes;
      Ctx.Cur_Unit      := Nil_Unit_Id;

      Type_Maps.Clear (Ctx.Types);
      Node_Sets.Clear (Ctx.In_Prog_Recs);
      Field_Maps.Clear (Ctx.Fields);
      Var_Maps.Clear (Ctx.Vars);
      Subp_Maps.Clear (Ctx.Subps);
      Task_CG_Maps.Clear (Ctx.Tasks);
      Prot_CG_Maps.Clear (Ctx.Prots);
      Entry_CG_Maps.Clear (Ctx.Entries);
      Node_Str_Maps.Clear (Ctx.Exc_Tags);
      Node_Str_Maps.Clear (Ctx.Tag_Syms);
      Str_Str_Maps.Clear (Ctx.C_Extern_Sigs);
      Str_Str_Maps.Clear (Ctx.Str_Literals);
      Node_Int_Maps.Clear (Ctx.Label_Cleanups);
      Node_Str_Maps.Clear (Ctx.Dyn_Sub_Lo);
      Node_Str_Maps.Clear (Ctx.Dyn_Sub_Hi);
      Node_Str_Maps.Clear (Ctx.Acc_Collections);
      Asis.Store.Node_Vecs.Clear (Ctx.Pending_Stream_Thunks);
      Node_Sets.Clear (Ctx.Emitted_Stream_Thunks);
      Asis.Store.Node_Vecs.Clear (Ctx.Pending_Ctrl_Thunks);
      Node_Sets.Clear (Ctx.Emitted_Ctrl_Thunks);

      Reset_Subp_State (Ctx);

      -- Core Ada 95 runtime structural types
      -- @AdaTagRec places 4 ptrs + 2 i32s before i64 type_size so i64 is 8-byte aligned
      -- with zero struct padding on BOTH 32-bit (24B) and 64-bit (40B) targets.
      Pir_Emit.Add_Type_Decl (Ctx.E, "type @AdaExcOcc = { ptr, i32, i32, [256 x i8] }");
      Pir_Emit.Add_Type_Decl
        (Ctx.E,
         "type @AdaTagRec = { ptr, ptr, ptr, ptr, i32, i32, i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr }");
      Pir_Emit.Add_Type_Decl (Ctx.E, "type @AdaFatSubp = { ptr, ptr }");

      Ensure_Runtime_Externs (Ctx);
   end Init_Context;

   function Save_Subp_State (Ctx : Context) return Subp_State_Snapshot is
      Snap : Subp_State_Snapshot;
   begin
      Snap.Cur_Subp_Node  := Ctx.Cur_Subp_Node;
      Snap.Cur_Ret_Type   := Ctx.Cur_Ret_Type;
      Snap.Cur_Ret_Comp   := Ctx.Cur_Ret_Comp;
      Snap.Cur_Ret_Uncon  := Ctx.Cur_Ret_Uncon;
      Snap.Cur_Ret_By_Ref := Ctx.Cur_Ret_By_Ref;
      Snap.Cur_Ret_Ptr    := Ctx.Cur_Ret_Ptr;
      Snap.Cur_Frame_Reg  := Ctx.Cur_Frame_Reg;
      Snap.Cur_Frame_Type := Ctx.Cur_Frame_Type;
      Node_Int_Maps.Copy_Map (Snap.Cur_Frame_Slots, Ctx.Cur_Frame_Slots);
      Snap.Cur_SL_Reg     := Ctx.Cur_SL_Reg;
      Snap.Cur_Master_Reg := Ctx.Cur_Master_Reg;
      Snap.Cur_Fin_Reg    := Ctx.Cur_Fin_Reg;
      Snap.Cur_Task_Reg   := Ctx.Cur_Task_Reg;
      Snap.Cur_Prot_Reg   := Ctx.Cur_Prot_Reg;
      Snap.Cur_Is_Func    := Ctx.Cur_Is_Func;
      Loop_Vecs.Copy_Vector (Snap.Loops, Ctx.Loops);
      Handler_Vecs.Copy_Vector (Snap.Handlers, Ctx.Handlers);
      Cleanup_Vecs.Copy_Vector (Snap.Cleanups, Ctx.Cleanups);
      Copy_Out_Vecs.Copy_Vector (Snap.Copy_Outs, Ctx.Copy_Outs);
      return Snap;
   end Save_Subp_State;

   procedure Restore_Subp_State (Ctx : Context; Snap : Subp_State_Snapshot) is
   begin
      Ctx.Cur_Subp_Node  := Snap.Cur_Subp_Node;
      Ctx.Cur_Ret_Type   := Snap.Cur_Ret_Type;
      Ctx.Cur_Ret_Comp   := Snap.Cur_Ret_Comp;
      Ctx.Cur_Ret_Uncon  := Snap.Cur_Ret_Uncon;
      Ctx.Cur_Ret_By_Ref := Snap.Cur_Ret_By_Ref;
      Ctx.Cur_Ret_Ptr    := Snap.Cur_Ret_Ptr;
      Ctx.Cur_Frame_Reg  := Snap.Cur_Frame_Reg;
      Ctx.Cur_Frame_Type := Snap.Cur_Frame_Type;
      Node_Int_Maps.Copy_Map (Ctx.Cur_Frame_Slots, Snap.Cur_Frame_Slots);
      Ctx.Cur_SL_Reg     := Snap.Cur_SL_Reg;
      Ctx.Cur_Master_Reg := Snap.Cur_Master_Reg;
      Ctx.Cur_Fin_Reg    := Snap.Cur_Fin_Reg;
      Ctx.Cur_Task_Reg   := Snap.Cur_Task_Reg;
      Ctx.Cur_Prot_Reg   := Snap.Cur_Prot_Reg;
      Ctx.Cur_Is_Func    := Snap.Cur_Is_Func;
      Loop_Vecs.Copy_Vector (Ctx.Loops, Snap.Loops);
      Handler_Vecs.Copy_Vector (Ctx.Handlers, Snap.Handlers);
      Cleanup_Vecs.Copy_Vector (Ctx.Cleanups, Snap.Cleanups);
      Copy_Out_Vecs.Copy_Vector (Ctx.Copy_Outs, Snap.Copy_Outs);
   end Restore_Subp_State;

   -- =========================================================================
   -- Storage & Descriptor Type Helpers
   -- =========================================================================

   function Get_Arr_Desc_Type (Ctx : Context; NDims : Natural) return String is
      ND   : constant Positive := Positive'Max (1, Natural'Min (Max_Array_Dims, NDims));
      Name : constant String := "@AdaArrDesc" & Pir_Emit.Img (ND);
      Decl : Unbounded_String := To_Unbounded_String ("type " & Name & " = { ptr");
   begin
      for I in 1 .. ND loop
         Append (Decl, ", i64, i64");
      end loop;
      Append (Decl, " }");
      Pir_Emit.Add_Type_Decl (Ctx.E, To_String (Decl));
      return Name;
   end Get_Arr_Desc_Type;

   function Elem_Storage_Size (TI : Type_Info) return Natural is
   begin
      case TI.Kind is
         when TK_Void =>
            return 0;
         when TK_Fat_Subp =>
            return 16;
         when TK_Class_Wide | TK_Task =>
            return 8;
         when TK_Unconstrained_Array =>
            return 8 + 2 * Positive'Max (1, TI.NDims) * 8;
         when TK_Constrained_Array =>
            if TI.Is_Dynamic then
               return 8 + 2 * Positive'Max (1, TI.NDims) * 8;
            end if;
            return TI.Byte_Size;
         when TK_Scalar | TK_Record | TK_Protected =>
            return TI.Byte_Size;
      end case;
   end Elem_Storage_Size;

   function Elem_Storage_Align (TI : Type_Info) return Natural is
   begin
      if TI.Align = 0 then
         return 1;
      end if;
      return TI.Align;
   end Elem_Storage_Align;

   function Elem_Storage_Pir_Type (Ctx : Context; TI : Type_Info) return String is
   begin
      case TI.Kind is
         when TK_Void =>
            return "void";
         when TK_Fat_Subp =>
            return "@AdaFatSubp";
         when TK_Class_Wide | TK_Task =>
            return "ptr";
         when TK_Unconstrained_Array =>
            return Get_Arr_Desc_Type (Ctx, TI.NDims);
         when TK_Constrained_Array =>
            if TI.Is_Dynamic then
               return Get_Arr_Desc_Type (Ctx, TI.NDims);
            elsif Length (TI.Pir_Type) > 0 then
               return To_String (TI.Pir_Type);
            else
               return "[1 x i8]";
            end if;
         when TK_Scalar | TK_Record | TK_Protected =>
            if Length (TI.Pir_Type) > 0 then
               return To_String (TI.Pir_Type);
            else
               return "i32";
            end if;
      end case;
   end Elem_Storage_Pir_Type;

   -- =========================================================================
   -- Type Layout & PIR Type Emission
   -- =========================================================================

   type Rec_Field_Item is record
      Def_Node   : Node_Id := Nil_Node_Id;
      Pir_Ty     : Unbounded_String;
      Byte_Off   : Natural := 0;
      Byte_Size  : Natural := 0;
      Align      : Natural := 1;
      Has_Exp    : Boolean := False;
      Bit_Off    : Natural := 0;
      Bit_Size   : Natural := 0;
      In_Variant : Boolean := False;
   end record;

   package Rec_Field_Vecs is new A95_Containers.Vectors (Natural, Rec_Field_Item);

   procedure Collect_Record_Fields
     (Ctx        : Context;
      Type_Decl  : Node_Id;
      Target_Rec : Node_Id;
      Fields     : in out Rec_Field_Vecs.Vector;
      Cur_Off    : in out Natural;
      Max_Align  : in out Natural;
      Use_Layout : in out Boolean);

   procedure Lookup_Comp_Clause
     (Ctx        : Context;
      Target_Rec : Node_Id;
      Item       : Node_Id;
      DN         : Node_Id;
      Decl_SI    : Sem_Info_Rec;
      Has_CC     : out Boolean;
      CC         : out Comp_Clause_Rec)
   is
   begin
      Has_CC := False;
      CC     := (Comp_Def => Nil_Node_Id, Pos_Bytes => 0, First_Bit => 0, Last_Bit => 0);
      if Ctx.Sem /= null and then Node_Valid (Target_Rec) then
         A95_Sem.Find_Comp_Clause (Ctx.Sem, Target_Rec, DN, Has_CC, CC);
         if not Has_CC and then Item /= DN then
            A95_Sem.Find_Comp_Clause (Ctx.Sem, Target_Rec, Item, Has_CC, CC);
         end if;
      end if;
      if not Has_CC then
         declare
            DN_SI : Sem_Info_Rec := Decl_SI;
         begin
            if Ctx.Sem /= null and then Has_Sem (DN) then
               declare
                  S2 : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, DN);
               begin
                  if S2.Has_Comp_Clause then
                     DN_SI := S2;
                  end if;
               end;
            end if;
            if DN_SI.Has_Comp_Clause then
               Has_CC := True;
               CC :=
                 (Comp_Def  => DN,
                  Pos_Bytes => DN_SI.Comp_Pos_Bytes,
                  First_Bit => DN_SI.Comp_First_Bit,
                  Last_Bit  => DN_SI.Comp_Last_Bit);
            end if;
         end;
      end if;
   end Lookup_Comp_Clause;

   procedure Collect_Comp_List
     (Ctx        : Context;
      Target_Rec : Node_Id;
      Comp_List  : List_Slice;
      Fields     : in out Rec_Field_Vecs.Vector;
      Cur_Off    : in out Natural;
      Max_Align  : in out Natural;
      Use_Layout : in out Boolean;
      In_Var     : Boolean)
   is
      N_Items     : constant Natural := List_Length (Comp_List);
      Max_Exp_End : Natural := 0;

      procedure Scan_Max_Exp_End (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               Item : constant Node_Id  := List_Item (Items, I);
               IR   : constant Node_Rec := Get_Node (Item);
            begin
               if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                  declare
                     Decl_SI : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Item);
                  begin
                     for J in 1 .. List_Length (IR.L1) loop
                        declare
                           DN     : constant Node_Id := List_Item (IR.L1, J);
                           Has_CC : Boolean;
                           CC     : Comp_Clause_Rec;
                        begin
                           Lookup_Comp_Clause (Ctx, Target_Rec, Item, DN, Decl_SI, Has_CC, CC);
                           if Has_CC then
                              declare
                                 B_Off  : constant Natural := Clamp_Nat (CC.First_Bit mod 8);
                                 B_Size : Natural := 8;
                                 Span   : Natural;
                                 End_B  : Natural;
                              begin
                                 if CC.Last_Bit >= CC.First_Bit then
                                    B_Size := Clamp_Nat (CC.Last_Bit - CC.First_Bit + 1);
                                 end if;
                                 Span  := Natural'Max (1, (B_Off + B_Size + 7) / 8);
                                 End_B := Clamp_Nat (CC.Pos_Bytes + CC.First_Bit / 8) + Span;
                                 if End_B > Max_Exp_End then
                                    Max_Exp_End := End_B;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                  end;
               elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                  for V in 1 .. List_Length (IR.L1) loop
                     Scan_Max_Exp_End (Get_Node (List_Item (IR.L1, V)).L2);
                  end loop;
               end if;
            end;
         end loop;
      end Scan_Max_Exp_End;
   begin
      -- RM 13.5.1(16): Pre-scan explicit component clauses so unspecified earlier
      -- components never alias a later component placed at an explicit offset.
      Scan_Max_Exp_End (Comp_List);

      for I in 1 .. N_Items loop
         declare
            Item : constant Node_Id := List_Item (Comp_List, I);
            IR   : constant Node_Rec := Get_Node (Item);
         begin
            if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
               declare
                  Comp_T : constant Node_Id := Resolve_Type_From_Mark (IR.C1);
                  CTI    : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
                  CSz    : constant Natural := Elem_Storage_Size (CTI);
                  CAlign : constant Natural := Elem_Storage_Align (CTI);
                  CPir   : constant String := Elem_Storage_Pir_Type (Ctx, CTI);
                  Names  : constant List_Slice := IR.L1;
                  Decl_SI : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Item);
               begin
                  for J in 1 .. List_Length (Names) loop
                     declare
                        DN     : constant Node_Id := List_Item (Names, J);
                        Has_CC : Boolean;
                        CC     : Comp_Clause_Rec;
                        Off    : Natural;
                        FItem  : Rec_Field_Item;
                     begin
                        Lookup_Comp_Clause (Ctx, Target_Rec, Item, DN, Decl_SI, Has_CC, CC);

                        if Has_CC then
                           declare
                              B_Off  : constant Natural := Clamp_Nat (CC.First_Bit mod 8);
                              B_Size : Natural := CSz * 8;
                              Span   : Natural;
                              F_Pir  : Unbounded_String;
                           begin
                              if CC.Last_Bit >= CC.First_Bit then
                                 B_Size := Clamp_Nat (CC.Last_Bit - CC.First_Bit + 1);
                              end if;
                              Span := Natural'Max (1, (B_Off + B_Size + 7) / 8);
                              if Span /= CSz
                                or else CTI.Kind = TK_Unconstrained_Array
                                or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic)
                              then
                                 F_Pir := To_Unbounded_String ("[" & Pir_Emit.Img (Span) & " x i8]");
                              else
                                 F_Pir := To_Unbounded_String (CPir);
                              end if;
                              Use_Layout := True;
                              Off := Clamp_Nat (CC.Pos_Bytes + CC.First_Bit / 8);
                              FItem :=
                                (Def_Node   => DN,
                                 Pir_Ty     => F_Pir,
                                 Byte_Off   => Off,
                                 Byte_Size  => Span,
                                 Align      => CAlign,
                                 Has_Exp    => True,
                                 Bit_Off    => B_Off,
                                 Bit_Size   => B_Size,
                                 In_Variant => In_Var);
                              if Off + Span > Cur_Off then
                                 Cur_Off := Off + Span;
                              end if;
                           end;
                        else
                           Cur_Off := Natural'Max (Cur_Off, Max_Exp_End);
                           Off := Align_Up (Cur_Off, CAlign);
                           FItem :=
                             (Def_Node   => DN,
                              Pir_Ty     => To_Unbounded_String (CPir),
                              Byte_Off   => Off,
                              Byte_Size  => CSz,
                              Align      => CAlign,
                              Has_Exp    => False,
                              Bit_Off    => 0,
                              Bit_Size   => CSz * 8,
                              In_Variant => In_Var);
                           Cur_Off := Off + CSz;
                        end if;
                        if CAlign > Max_Align then
                           Max_Align := CAlign;
                        end if;
                        Rec_Field_Vecs.Append (Fields, FItem);
                     end;
                  end loop;
               end;
            elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
               declare
                  Var_Start : constant Natural := Cur_Off;
                  Max_End   : Natural := Cur_Off;
                  Variants  : constant List_Slice := IR.L1;
               begin
                  Use_Layout := True;
                  for V in 1 .. List_Length (Variants) loop
                     declare
                        VNode : constant Node_Id := List_Item (Variants, V);
                        VOff  : Natural := Var_Start;
                     begin
                        Collect_Comp_List
                          (Ctx        => Ctx,
                           Target_Rec => Target_Rec,
                           Comp_List  => Get_Node (VNode).L2,
                           Fields     => Fields,
                           Cur_Off    => VOff,
                           Max_Align  => Max_Align,
                           Use_Layout => Use_Layout,
                           In_Var     => True);
                        if VOff > Max_End then
                           Max_End := VOff;
                        end if;
                     end;
                  end loop;
                  Cur_Off := Max_End;
               end;
            end if;
         end;
      end loop;
   end Collect_Comp_List;

   procedure Collect_Record_Fields
     (Ctx        : Context;
      Type_Decl  : Node_Id;
      Target_Rec : Node_Id;
      Fields     : in out Rec_Field_Vecs.Vector;
      Cur_Off    : in out Natural;
      Max_Align  : in out Natural;
      Use_Layout : in out Boolean)
   is
      Full_T   : constant Node_Id := Full_Type_Decl (Type_Decl);
      TR       : constant Node_Rec := Get_Node (Full_T);
      TDef     : constant Node_Id := TR.C2;
      TDR      : Node_Rec;
      Parent_T : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (TDef) then
         return;
      end if;
      TDR := Get_Node (TDef);

      -- 1. If derived record extension or derived record, collect ancestor fields first!
      if TDR.Elem_Kind = A_Definition and then TDR.Def_Kind = A_Type_Definition then
         if (TDR.Type_Kind = A_Derived_Record_Extension_Definition or else TDR.Type_Kind = A_Derived_Type_Definition) then
            Parent_T := Resolve_Type_From_Mark (TDR.C1);
            if Node_Valid (Parent_T) and then Full_Type_Decl (Parent_T) /= Full_T then
               Collect_Record_Fields (Ctx, Parent_T, Target_Rec, Fields, Cur_Off, Max_Align, Use_Layout);
            end if;
         end if;
      end if;

      -- 2. If root tagged record (no tagged parent already added _tag), place _tag : ptr at offset 0!
      if Rec_Field_Vecs.Is_Empty (Fields)
        and then (TR.Is_Tagged
                  or else (TDR.Def_Kind = A_Type_Definition
                           and then (TDR.Type_Kind = A_Tagged_Record_Type_Definition or else TDR.Type_Kind = A_Derived_Record_Extension_Definition))
                  or else A95_Sem.Types.Is_Tagged (Full_T))
      then
         Rec_Field_Vecs.Append (Fields, (Def_Node   => Nil_Node_Id,
             Pir_Ty     => To_Unbounded_String ("ptr"),
             Byte_Off   => 0,
             Byte_Size  => Ctx.Ptr_Bytes,
             Align      => Ctx.Ptr_Bytes,
             Has_Exp    => False,
             Bit_Off    => 0,
             Bit_Size   => Ctx.Ptr_Bytes * 8,
             In_Variant => False));
         Cur_Off   := Ctx.Ptr_Bytes;
         Max_Align := Natural'Max (Max_Align, Ctx.Ptr_Bytes);
      end if;

      -- 3. Known discriminants (for root types AND derived record extensions declaring new discriminants)
      if Node_Valid (TR.C1) and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part then
         declare
            Discs        : constant List_Slice := Get_Node (TR.C1).L1;
            Disc_Exp_End : Natural := 0;
         begin
            if Ctx.Sem /= null and then Node_Valid (Target_Rec) and then Has_Sem (Target_Rec) then
               declare
                  RSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Target_Rec);
               begin
                  for CCI in 1 .. Natural (Comp_Clause_Vecs.Length (RSI.Comp_Clauses)) loop
                     declare
                        CC     : constant Comp_Clause_Rec := Comp_Clause_Vecs.Element (RSI.Comp_Clauses, CCI);
                        B_Off  : constant Natural := Clamp_Nat (CC.First_Bit mod 8);
                        B_Size : Natural := 8;
                        Span   : Natural;
                        End_B  : Natural;
                     begin
                        if CC.Last_Bit >= CC.First_Bit then
                           B_Size := Clamp_Nat (CC.Last_Bit - CC.First_Bit + 1);
                        end if;
                        Span  := Natural'Max (1, (B_Off + B_Size + 7) / 8);
                        End_B := Clamp_Nat (CC.Pos_Bytes + CC.First_Bit / 8) + Span;
                        if End_B > Disc_Exp_End then
                           Disc_Exp_End := End_B;
                        end if;
                     end;
                  end loop;
               end;
            end if;
            for I in 1 .. List_Length (Discs) loop
               declare
                  DS      : constant Node_Id := List_Item (Discs, I);
                  DSR     : constant Node_Rec := Get_Node (DS);
                  DT      : constant Node_Id := Resolve_Type_From_Mark (DSR.C1);
                  DTI     : constant Type_Info := Get_Type_Info (Ctx, DT);
                  DSz     : Natural;
                  DAln    : Natural;
                  DPir    : Unbounded_String;
                  Decl_SI : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, DS);
               begin
                  if DSR.Trait_Kind = An_Access_Definition_Trait then
                     DSz  := Ctx.Ptr_Bytes;
                     DAln := Ctx.Ptr_Bytes;
                     DPir := To_Unbounded_String ("ptr");
                  else
                     DSz  := Elem_Storage_Size (DTI);
                     DAln := Elem_Storage_Align (DTI);
                     DPir := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, DTI));
                  end if;
                  for J in 1 .. List_Length (DSR.L1) loop
                     declare
                        DN     : constant Node_Id := List_Item (DSR.L1, J);
                        Has_CC : Boolean;
                        CC     : Comp_Clause_Rec;
                        Off    : Natural;
                     begin
                        Lookup_Comp_Clause (Ctx, Target_Rec, DS, DN, Decl_SI, Has_CC, CC);

                        if Has_CC then
                           declare
                              B_Off  : constant Natural := Clamp_Nat (CC.First_Bit mod 8);
                              B_Size : Natural := DSz * 8;
                              Span   : Natural;
                              F_Pir  : Unbounded_String;
                           begin
                              if CC.Last_Bit >= CC.First_Bit then
                                 B_Size := Clamp_Nat (CC.Last_Bit - CC.First_Bit + 1);
                              end if;
                              Span := Natural'Max (1, (B_Off + B_Size + 7) / 8);
                              if Span /= DSz then
                                 F_Pir := To_Unbounded_String ("[" & Pir_Emit.Img (Span) & " x i8]");
                              else
                                 F_Pir := DPir;
                              end if;
                              Use_Layout := True;
                              Off := Clamp_Nat (CC.Pos_Bytes + CC.First_Bit / 8);
                              Rec_Field_Vecs.Append (Fields, (Def_Node   => DN,
                                  Pir_Ty     => F_Pir,
                                  Byte_Off   => Off,
                                  Byte_Size  => Span,
                                  Align      => DAln,
                                  Has_Exp    => True,
                                  Bit_Off    => B_Off,
                                  Bit_Size   => B_Size,
                                  In_Variant => False));
                              if Off + Span > Cur_Off then
                                 Cur_Off := Off + Span;
                              end if;
                           end;
                        else
                           Cur_Off := Natural'Max (Cur_Off, Disc_Exp_End);
                           Off := Align_Up (Cur_Off, DAln);
                           Rec_Field_Vecs.Append (Fields, (Def_Node   => DN,
                               Pir_Ty     => DPir,
                               Byte_Off   => Off,
                               Byte_Size  => DSz,
                               Align      => DAln,
                               Has_Exp    => False,
                               Bit_Off    => 0,
                               Bit_Size   => DSz * 8,
                               In_Variant => False));
                           Cur_Off := Off + DSz;
                        end if;
                        if DAln > Max_Align then
                           Max_Align := DAln;
                        end if;
                     end;
                  end loop;
               end;
            end loop;
         end;
      end if;

      -- 4. Own record components (from Record_Def in C1 or extension part in C2)
      declare
         Rec_Def : Node_Id := Nil_Node_Id;
      begin
         if TDR.Def_Kind = A_Type_Definition then
            case TDR.Type_Kind is
               when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                  Rec_Def := TDR.C1;
               when A_Derived_Record_Extension_Definition =>
                  Rec_Def := TDR.C2;
               when others =>
                  null;
            end case;
         end if;
         if Node_Valid (Rec_Def) and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
            Collect_Comp_List
              (Ctx        => Ctx,
               Target_Rec => Target_Rec,
               Comp_List  => Get_Node (Rec_Def).L1,
               Fields     => Fields,
               Cur_Off    => Cur_Off,
               Max_Align  => Max_Align,
               Use_Layout => Use_Layout,
               In_Var     => False);
         end if;
      end;
   end Collect_Record_Fields;

   function Layout_Record_Type (Ctx : Context; Full_T : Node_Id) return Type_Info is
      TI         : Type_Info;
      Fields     : Rec_Field_Vecs.Vector;
      Cur_Off    : Natural := 0;
      Max_Align  : Natural := 1;
      Use_Layout : Boolean := False;
      Rec_Sym    : constant String := "@Rec_" & Strip_At (Mangle_Name (Ctx, Full_T, "t"));
      Decl_Buf   : Unbounded_String;
      SI         : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Full_T);
      Tot_Size   : Natural;
   begin
      TI.Kind          := TK_Record;
      TI.Pir_Type      := To_Unbounded_String (Rec_Sym);
      TI.Is_Tagged     := Get_Node (Full_T).Is_Tagged or else A95_Sem.Types.Is_Tagged (Full_T);
      TI.Is_Controlled := (Ctx.Sem /= null and then Is_Controlled_Type (Ctx.Sem, Full_T));

      if Node_Sets.Contains (Ctx.In_Prog_Recs, Full_T) then
         TI.Byte_Size := 8;
         TI.Align     := 8;
         return TI;
      end if;

      Node_Sets.Include (Ctx.In_Prog_Recs, Full_T);
      Collect_Record_Fields (Ctx, Full_T, Full_T, Fields, Cur_Off, Max_Align, Use_Layout);
      Node_Sets.Exclude (Ctx.In_Prog_Recs, Full_T);

      if SI.Has_Align and then Clamp_Nat (SI.Align_Bytes) > Max_Align then
         Max_Align := Clamp_Nat (SI.Align_Bytes);
      end if;
      Tot_Size := Align_Up (Cur_Off, Max_Align);
      if SI.Has_Size and then SI.Size_Bits > 0 then
         declare
            Req_Bytes : constant Natural := Clamp_Nat ((SI.Size_Bits + 7) / 8);
         begin
            if Req_Bytes > Tot_Size then
               Tot_Size := Align_Up (Req_Bytes, Max_Align);
            end if;
         end;
      end if;

      if Rec_Field_Vecs.Is_Empty (Fields) then
         -- Empty / null record (non-tagged): 0-byte struct or 1-byte safe storage
         Pir_Emit.Add_Type_Decl (Ctx.E, "type " & Rec_Sym & " = {}");
         TI.Byte_Size := 0;
         TI.Align     := Max_Align;
      elsif Use_Layout then
         Decl_Buf := To_Unbounded_String
           ("type " & Rec_Sym & " = layout(size " & Pir_Emit.Img (Tot_Size)
            & ", align " & Pir_Emit.Img (Max_Align) & ") { ");
         for I in 0 .. Natural (Rec_Field_Vecs.Length (Fields)) - 1 loop
            declare
               F : constant Rec_Field_Item := Rec_Field_Vecs.Element (Fields, I);
            begin
               if I > 0 then
                  Append (Decl_Buf, ", ");
               end if;
               Append (Decl_Buf, "@" & Pir_Emit.Img (F.Byte_Off) & ": " & To_String (F.Pir_Ty));
            end;
         end loop;
         Append (Decl_Buf, " }");
         Pir_Emit.Add_Type_Decl (Ctx.E, To_String (Decl_Buf));
         TI.Byte_Size := Tot_Size;
         TI.Align     := Max_Align;
      else
         Decl_Buf := To_Unbounded_String ("type " & Rec_Sym & " = { ");
         for I in 0 .. Natural (Rec_Field_Vecs.Length (Fields)) - 1 loop
            declare
               F : constant Rec_Field_Item := Rec_Field_Vecs.Element (Fields, I);
            begin
               if I > 0 then
                  Append (Decl_Buf, ", ");
               end if;
               Append (Decl_Buf, To_String (F.Pir_Ty));
            end;
         end loop;
         Append (Decl_Buf, " }");
         if SI.Has_Align and then SI.Align_Bytes > 1 then
            Append (Decl_Buf, ", align " & Pir_Emit.Img (Clamp_Nat (SI.Align_Bytes)));
         end if;
         Pir_Emit.Add_Type_Decl (Ctx.E, To_String (Decl_Buf));
         TI.Byte_Size := Tot_Size;
         TI.Align     := Max_Align;
      end if;

      -- Record every field in Ctx.Fields under Full_T (and also its owning Component_Declaration)
      for I in 0 .. Natural (Rec_Field_Vecs.Length (Fields)) - 1 loop
         declare
            F  : constant Rec_Field_Item := Rec_Field_Vecs.Element (Fields, I);
            FE : constant Field_Entry :=
              (Field_Idx           => I,
               Byte_Offset         => F.Byte_Off,
               Field_Size          => F.Byte_Size,
               Has_Explicit_Offset => F.Has_Exp,
               Bit_Offset          => F.Bit_Off,
               Bit_Size            => F.Bit_Size,
               In_Variant          => F.In_Variant);
         begin
            if Node_Valid (F.Def_Node) then
               Field_Maps.Include (Ctx.Fields, Make_Pair_Key (Full_T, F.Def_Node), FE);
               declare
                  Par : constant Node_Id := Get_Node (F.Def_Node).Parent;
               begin
                  if Node_Valid (Par) then
                     Field_Maps.Include (Ctx.Fields, Make_Pair_Key (Full_T, Par), FE);
                  end if;
               end;
            end if;
         end;
      end loop;

      return TI;
   end Layout_Record_Type;

   function Layout_Protected_Type (Ctx : Context; Full_T : Node_Id) return Type_Info is
      TI         : Type_Info;
      Fields     : Rec_Field_Vecs.Vector;
      Cur_Off    : Natural := 16;
      Max_Align  : Natural := 8;
      Use_Layout : Boolean := False;
      Prot_Sym   : constant String := "@Prot_" & Strip_At (Mangle_Name (Ctx, Full_T, "t"));
      TR         : constant Node_Rec := Get_Node (Full_T);
      PDef       : Node_Id := Nil_Node_Id;
      Decl_Buf   : Unbounded_String;
   begin
      TI.Kind     := TK_Protected;
      TI.Pir_Type := To_Unbounded_String (Prot_Sym);

      -- Field 0 (offset 0) is always the runtime protected header pointer (%hdr: ptr)
      Rec_Field_Vecs.Append (Fields, (Def_Node   => Nil_Node_Id,
          Pir_Ty     => To_Unbounded_String ("ptr"),
          Byte_Off   => 0,
          Byte_Size  => 8,
          Align      => 8,
          Has_Exp    => False,
          Bit_Off    => 0,
          Bit_Size   => 64,
          In_Variant => False));

      -- Field 1 (offset 8) is the hidden enclosing static-link pointer (%__sl: ptr)
      Rec_Field_Vecs.Append (Fields, (Def_Node   => Nil_Node_Id,
          Pir_Ty     => To_Unbounded_String ("ptr"),
          Byte_Off   => 8,
          Byte_Size  => 8,
          Align      => 8,
          Has_Exp    => False,
          Bit_Off    => 0,
          Bit_Size   => 64,
          In_Variant => False));

      -- Discriminants if any
      if Node_Valid (TR.C1) and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part then
         declare
            Discs : constant List_Slice := Get_Node (TR.C1).L1;
         begin
            for I in 1 .. List_Length (Discs) loop
               declare
                  DS   : constant Node_Id := List_Item (Discs, I);
                  DSR  : constant Node_Rec := Get_Node (DS);
                  DT   : constant Node_Id := Resolve_Type_From_Mark (DSR.C1);
                  DTI  : constant Type_Info := Get_Type_Info (Ctx, DT);
                  DSz  : constant Natural := Elem_Storage_Size (DTI);
                  DAln : constant Natural := Elem_Storage_Align (DTI);
                  DPir : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
               begin
                  for J in 1 .. List_Length (DSR.L1) loop
                     declare
                        DN  : constant Node_Id := List_Item (DSR.L1, J);
                        Off : constant Natural := Align_Up (Cur_Off, DAln);
                     begin
                        Rec_Field_Vecs.Append (Fields, (Def_Node   => DN,
                            Pir_Ty     => To_Unbounded_String (DPir),
                            Byte_Off   => Off,
                            Byte_Size  => DSz,
                            Align      => DAln,
                            Has_Exp    => False,
                            Bit_Off    => 0,
                            Bit_Size   => DSz * 8,
                            In_Variant => False));
                        Cur_Off := Off + DSz;
                        if DAln > Max_Align then
                           Max_Align := DAln;
                        end if;
                     end;
                  end loop;
               end;
            end loop;
         end;
      end if;

      -- Protected private data components (A_Protected_Definition.L2)
      if TR.Decl_Kind = A_Protected_Type_Declaration then
         PDef := TR.C2;
      elsif TR.Decl_Kind = A_Single_Protected_Declaration then
         PDef := TR.C1;
      end if;

      if Node_Valid (PDef) and then Get_Node (PDef).Def_Kind = A_Protected_Definition then
         Collect_Comp_List
           (Ctx        => Ctx,
            Target_Rec => Nil_Node_Id,
            Comp_List  => Get_Node (PDef).L2,
            Fields     => Fields,
            Cur_Off    => Cur_Off,
            Max_Align  => Max_Align,
            Use_Layout => Use_Layout,
            In_Var     => False);
      end if;

      Decl_Buf := To_Unbounded_String ("type " & Prot_Sym & " = { ");
      for I in 0 .. Natural (Rec_Field_Vecs.Length (Fields)) - 1 loop
         if I > 0 then
            Append (Decl_Buf, ", ");
         end if;
         Append (Decl_Buf, To_String (Rec_Field_Vecs.Element (Fields, I).Pir_Ty));
      end loop;
      Append (Decl_Buf, " }");
      Pir_Emit.Add_Type_Decl (Ctx.E, To_String (Decl_Buf));

      TI.Byte_Size := Align_Up (Cur_Off, Max_Align);
      TI.Align     := Max_Align;

      for I in 0 .. Natural (Rec_Field_Vecs.Length (Fields)) - 1 loop
         declare
            F  : constant Rec_Field_Item := Rec_Field_Vecs.Element (Fields, I);
            FE : constant Field_Entry :=
              (Field_Idx           => I,
               Byte_Offset         => F.Byte_Off,
               Field_Size          => F.Byte_Size,
               Has_Explicit_Offset => F.Has_Exp,
               Bit_Offset          => F.Bit_Off,
               Bit_Size            => F.Bit_Size,
               In_Variant          => False);
         begin
            if Node_Valid (F.Def_Node) then
               Field_Maps.Include (Ctx.Fields, Make_Pair_Key (Full_T, F.Def_Node), FE);
               declare
                  Par : constant Node_Id := Get_Node (F.Def_Node).Parent;
               begin
                  if Node_Valid (Par) then
                     Field_Maps.Include (Ctx.Fields, Make_Pair_Key (Full_T, Par), FE);
                  end if;
               end;
            end if;
         end;
      end loop;

      return TI;
   end Layout_Protected_Type;

   function Is_1Bit_Elem_Type (Ctx : Context; Elem_T : Node_Id) return Boolean is
      Full_T : Node_Id;
   begin
      if not Node_Valid (Elem_T) then
         return False;
      end if;
      if Ctx.Sem /= null and then Is_Boolean_Type (Ctx.Sem, Elem_T) then
         return True;
      end if;
      Full_T := Full_Type_Decl (Base_Type_Decl (Elem_T));
      if Node_Valid (Full_T) and then Get_Node (Full_T).Elem_Kind = A_Declaration then
         declare
            TDef : constant Node_Id := Get_Node (Full_T).C2;
         begin
            if Node_Valid (TDef)
              and then Get_Node (TDef).Def_Kind = A_Type_Definition
              and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition
              and then List_Length (Get_Node (TDef).L1) = 2
            then
               for I in 1 .. 2 loop
                  declare
                     Lit    : constant Node_Id := List_Item (Get_Node (TDef).L1, I);
                     DN     : Node_Id := Lit;
                     RV     : Integer_64 := 0;
                     Has_RV : Boolean := False;
                  begin
                     if Get_Node (Lit).Elem_Kind = A_Declaration then
                        DN := First_Def_Name (Lit);
                     end if;
                     if Ctx.Sem /= null then
                        A95_Sem.Has_Enum_Rep_Val (Ctx.Sem, Elem_T, I - 1, RV, Has_RV);
                     end if;
                     if Has_RV then
                        if RV not in 0 .. 1 then
                           return False;
                        end if;
                     elsif Ctx.Sem /= null and then Node_Valid (DN) and then Has_Sem (DN) then
                        declare
                           LSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, DN);
                        begin
                           if LSI.Has_Enum_Rep and then LSI.Enum_Rep_Val not in 0 .. 1 then
                              return False;
                           end if;
                        end;
                     elsif Ctx.Sem /= null and then Has_Sem (Lit) then
                        declare
                           LSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Lit);
                        begin
                           if LSI.Has_Enum_Rep and then LSI.Enum_Rep_Val not in 0 .. 1 then
                              return False;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_1Bit_Elem_Type;

   function Layout_Constrained_Array
     (Ctx            : Context;
      Elem_T         : Node_Id;
      Ranges         : List_Slice;
      Is_Packed      : Boolean;
      Comp_Size_Bits : Natural := 0) return Type_Info
   is
      TI         : Type_Info;
      ND         : constant Natural := Natural'Min (Max_Array_Dims, List_Length (Ranges));
      ETI        : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
      All_Static : Boolean := True;
      Tot_Elems  : Integer_64 := 1;
      Can_BitPk  : constant Boolean := ETI.Kind = TK_Scalar and then Is_1Bit_Elem_Type (Ctx, Elem_T);
   begin
      TI.Kind      := TK_Constrained_Array;
      TI.NDims     := ND;
      TI.Elem_Type := Elem_T;
      if Comp_Size_Bits = 1 and then Can_BitPk then
         TI.Is_Bit_Packed := True;
         TI.Comp_Stride   := 0;
      elsif Comp_Size_Bits > 0 then
         TI.Is_Bit_Packed := False;
         TI.Comp_Stride   := (Comp_Size_Bits + 7) / 8;
      else
         TI.Is_Bit_Packed := Is_Packed and then Can_BitPk;
         if not TI.Is_Bit_Packed
           and then Node_Valid (Elem_T)
           and then Get_Node (Elem_T).Elem_Kind = A_Definition
           and then Get_Node (Elem_T).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (Elem_T).C2)
           and then ETI.Kind = TK_Constrained_Array
           and then not ETI.Is_Dynamic
           and then ETI.Byte_Size > 0
         then
            TI.Comp_Stride := ETI.Byte_Size;
         else
            TI.Comp_Stride := 0;
         end if;
      end if;

      for D in 1 .. ND loop
         declare
            DR   : constant Node_Id := List_Item (Ranges, D);
            Lo   : Integer_64;
            Hi   : Integer_64;
            IdxT : Node_Id;
            Ok_R : Boolean;
         begin
            Try_Get_Discrete_Range_Static (Ctx, DR, Lo, Hi, IdxT, Ok_R);
            if Ok_R then
               TI.Dims (D) :=
                 (Is_Static => True,
                  First     => Lo,
                  Last      => Hi,
                  Idx_Type  => IdxT);
               -- Overflow-safe static element count (e.g. Long_Long_Integer'First .. 'Last must fall back to dynamic checked size)
               if Hi < Lo then
                  Tot_Elems := 0;
               elsif (Lo < 0 and then Hi >= 0
                      and then (Hi > Integer_64 (Natural'Last) or else Lo < -Integer_64 (Natural'Last)))
                 or else (Hi - Lo >= Integer_64 (Natural'Last))
               then
                  All_Static := False;
               else
                  declare
                     Len : constant Integer_64 := Hi - Lo + 1;
                  begin
                     if Tot_Elems > 0 and then Tot_Elems <= Integer_64 (Natural'Last) / Len then
                        Tot_Elems := Tot_Elems * Len;
                     else
                        All_Static := False;
                     end if;
                  end;
               end if;
            else
               TI.Dims (D) :=
                 (Is_Static => False,
                  First     => 0,
                  Last      => -1,
                  Idx_Type  => IdxT);
               All_Static := False;
            end if;
         end;
      end loop;

      if All_Static and then not ETI.Is_Dynamic
        and then ETI.Kind /= TK_Unconstrained_Array
      then
         declare
            ESz    : constant Natural := Elem_Storage_Size (ETI);
            EAln   : constant Natural := Elem_Storage_Align (ETI);
            EPir   : constant String := Elem_Storage_Pir_Type (Ctx, ETI);
            Cnt    : constant Natural := Natural (Integer_64'Max (0, Tot_Elems));
            Stride : Natural := ESz;
         begin
            if TI.Comp_Stride > 0 then
               Stride := TI.Comp_Stride;
            end if;
            TI.Is_Dynamic := False;
            if TI.Is_Bit_Packed then
               declare
                  NBytes : constant Natural := (Cnt + 7) / 8;
               begin
                  TI.Align     := 1;
                  TI.Byte_Size := NBytes;
                  TI.Pir_Type  := To_Unbounded_String ("[" & Pir_Emit.Img (NBytes) & " x i8]");
               end;
            elsif TI.Comp_Stride > 0 and then TI.Comp_Stride /= ESz then
               TI.Align     := Natural'Max (EAln, Natural'Min (8, TI.Comp_Stride));
               TI.Byte_Size := Cnt * Stride;
               TI.Pir_Type  := To_Unbounded_String ("[" & Pir_Emit.Img (TI.Byte_Size) & " x i8]");
            else
               TI.Align     := EAln;
               TI.Byte_Size := Cnt * ESz;
               TI.Pir_Type  := To_Unbounded_String ("[" & Pir_Emit.Img (Cnt) & " x " & EPir & "]");
            end if;
         end;
      else
         TI.Is_Dynamic := True;
         TI.Align      := 8;
         TI.Byte_Size  := 8 + 2 * Positive'Max (1, ND) * 8;
         TI.Pir_Type   := To_Unbounded_String (Get_Arr_Desc_Type (Ctx, ND));
      end if;

      return TI;
   end Layout_Constrained_Array;

   function Choose_Signed_Scalar (Lo, Hi : Integer_64; Size_Bits : Integer_64 := 0) return Type_Info is
      TI : Type_Info;
   begin
      TI.Kind := TK_Scalar;
      if Size_Bits > 0 then
         if Size_Bits <= 8 then
            TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
            if Lo >= 0 and then Hi > 127 then
               TI.Is_Unsigned := True;
            end if;
            return TI;
         elsif Size_Bits <= 16 then
            TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
            if Lo >= 0 and then Hi > 32767 then
               TI.Is_Unsigned := True;
            end if;
            return TI;
         elsif Size_Bits <= 32 then
            TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
            if Lo >= 0 and then Hi > 2_147_483_647 then
               TI.Is_Unsigned := True;
            end if;
            return TI;
         else
            TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8; return TI;
         end if;
      end if;

      if Lo >= -128 and then Hi <= 127 then
         TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
      elsif Lo >= -32768 and then Hi <= 32767 then
         TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
      elsif Lo >= -2_147_483_648 and then Hi <= 2_147_483_647 then
         TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
      else
         TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8;
      end if;
      return TI;
   end Choose_Signed_Scalar;

   procedure Apply_Enum_Rep_Layout
     (TI      : in out Type_Info;
      SI      : Sem_Info_Rec;
      Has_Rep : Boolean;
      Has_Neg : Boolean;
      Min_Rep : Integer_64;
      Max_Rep : Integer_64)
   is
   begin
      TI.Kind         := TK_Scalar;
      TI.Has_Enum_Rep := Has_Rep;
      TI.Is_Unsigned  := not Has_Neg;
      if SI.Has_Size and then SI.Size_Bits > 0 then
         if SI.Size_Bits <= 8 then
            TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
         elsif SI.Size_Bits <= 16 then
            TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
         elsif SI.Size_Bits <= 32 then
            TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
         else
            TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8;
         end if;
      elsif Has_Neg then
         if Min_Rep >= -128 and then Max_Rep <= 127 then
            TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
         elsif Min_Rep >= -32768 and then Max_Rep <= 32767 then
            TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
         elsif Min_Rep >= -2_147_483_648 and then Max_Rep <= 2_147_483_647 then
            TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
         else
            TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8;
         end if;
      elsif Max_Rep <= 255 then
         TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
      elsif Max_Rep <= 65535 then
         TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
      elsif Max_Rep <= 2_147_483_647 then
         TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
      else
         TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8;
      end if;
   end Apply_Enum_Rep_Layout;

   function Get_Type_Info (Ctx : Context; T : Node_Id) return Type_Info is
      TI : Type_Info;
   begin
      if not Node_Valid (T) then
         TI.Kind      := TK_Void;
         TI.Pir_Type  := To_Unbounded_String ("void");
         TI.Byte_Size := 0;
         TI.Align     := 1;
         return TI;
      end if;

      if Type_Maps.Contains (Ctx.Types, T) then
         return Type_Maps.Element (Ctx.Types, T);
      end if;

      -- Class-wide T'Class
      if Is_Class_Wide (T) then
         TI.Kind      := TK_Class_Wide;
         TI.Pir_Type  := To_Unbounded_String ("ptr");
         TI.Byte_Size := 8;
         TI.Align     := 8;
         TI.Is_Tagged := True;
         Type_Maps.Include (Ctx.Types, T, TI);
         return TI;
      end if;

      -- Fast-path Standard predefined types
      if Ctx.Sem /= null then
         declare
            Std : Std_Env renames Ctx.Sem.Std;
         begin
            if T = Std.Boolean_Decl or else T = Std.Character_Decl then
               TI.Kind        := TK_Scalar;
               TI.Pir_Type    := To_Unbounded_String ("i8");
               TI.Byte_Size   := 1;
               TI.Align       := 1;
               TI.Is_Unsigned := True;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Wide_Char_Decl then
               TI.Kind        := TK_Scalar;
               TI.Pir_Type    := To_Unbounded_String ("i16");
               TI.Byte_Size   := 2;
               TI.Align       := 2;
               TI.Is_Unsigned := True;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Short_Short_Int then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i8");
               TI.Byte_Size := 1; TI.Align := 1;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Short_Int then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i16");
               TI.Byte_Size := 2; TI.Align := 2;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Integer_Decl or else T = Std.Natural_Decl or else T = Std.Positive_Decl then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i32");
               TI.Byte_Size := 4; TI.Align := 4;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Long_Int or else T = Std.Long_Long_Int
              or else T = Std.Root_Int_Decl or else T = Std.Univ_Int_Decl
            then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i64");
               TI.Byte_Size := 8; TI.Align := 8;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Float_Decl then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("f32");
               TI.Byte_Size := 4; TI.Align := 4; TI.Is_Float := True;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Long_Float_Decl or else T = Std.Root_Real_Decl
              or else T = Std.Univ_Real_Decl
            then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("f64");
               TI.Byte_Size := 8; TI.Align := 8; TI.Is_Float := True;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Duration_Decl or else T = Std.Univ_Fixed_Decl then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i64");
               TI.Byte_Size := 8; TI.Align := 8; TI.Is_Fixed := True;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Univ_Access_Decl then
               TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("ptr");
               TI.Byte_Size := 8; TI.Align := 8; TI.Is_Unsigned := True;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.String_Decl then
               TI.Kind      := TK_Unconstrained_Array;
               TI.NDims     := 1;
               TI.Elem_Type := Std.Character_Decl;
               TI.Dims (1)  := (Is_Static => False, First => 1, Last => 0, Idx_Type => Std.Positive_Decl);
               TI.Pir_Type  := To_Unbounded_String (Get_Arr_Desc_Type (Ctx, 1));
               TI.Byte_Size := 24;
               TI.Align     := 8;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            elsif T = Std.Wide_String_Decl then
               TI.Kind      := TK_Unconstrained_Array;
               TI.NDims     := 1;
               TI.Elem_Type := Std.Wide_Char_Decl;
               TI.Dims (1)  := (Is_Static => False, First => 1, Last => 0, Idx_Type => Std.Positive_Decl);
               TI.Pir_Type  := To_Unbounded_String (Get_Arr_Desc_Type (Ctx, 1));
               TI.Byte_Size := 24;
               TI.Align     := 8;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            end if;
         end;
      end if;

      declare
         R : constant Node_Rec := Get_Node (T);
      begin
         -- Subtype declaration: check for index constraint on unconstrained array, else inherit parent
         if R.Elem_Kind = A_Declaration and then R.Decl_Kind = A_Subtype_Declaration then
            declare
               Ind    : constant Node_Id := R.C2;
               Base_T : Node_Id := Nil_Node_Id;
               Constr : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Ind) and then Get_Node (Ind).Def_Kind = A_Subtype_Indication then
                  Base_T := Resolve_Type_From_Mark (Get_Node (Ind).C1);
                  Constr := Get_Node (Ind).C2;
               else
                  Base_T := Resolve_Type_From_Mark (Ind);
               end if;
               if not Node_Valid (Base_T) then
                  Base_T := Base_Type_Decl (T);
               end if;

               if Node_Valid (Base_T) and then Base_T /= T then
                  TI := Get_Type_Info (Ctx, Base_T);
                  declare
                     SI  : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, T);
                     CSB : Natural := 0;
                  begin
                     if SI.Has_Comp_Size then
                        CSB := Clamp_Nat (SI.Comp_Size_Bits);
                     elsif TI.Comp_Stride > 0 then
                        CSB := TI.Comp_Stride * 8;
                     end if;
                     if TI.Kind = TK_Unconstrained_Array
                       and then Node_Valid (Constr)
                       and then Get_Node (Constr).Def_Kind = A_Constraint
                       and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint
                     then
                        TI := Layout_Constrained_Array
                          (Ctx            => Ctx,
                           Elem_T         => TI.Elem_Type,
                           Ranges         => Get_Node (Constr).L1,
                           Is_Packed      => R.Is_Packed
                                             or else TI.Is_Bit_Packed
                                             or else Get_Node (Full_Type_Decl (Base_T)).Is_Packed,
                           Comp_Size_Bits => CSB);
                     end if;
                     -- Respect explicit size/align on subtype if any
                     if SI.Has_Align and then SI.Align_Bytes > 0 then
                        TI.Align := Clamp_Nat (SI.Align_Bytes);
                     end if;
                  end;
                  Type_Maps.Include (Ctx.Types, T, TI);
                  return TI;
               end if;
            end;
         end if;

         -- Anonymous subtype indication passed directly (must run BEFORE Full_Type_Decl unwraps it!)
         if R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication then
            declare
               Base_T : constant Node_Id := Resolve_Type_From_Mark (R.C1);
            begin
               TI := Get_Type_Info (Ctx, Base_T);
               if TI.Kind = TK_Unconstrained_Array
                 and then Node_Valid (R.C2)
                 and then Get_Node (R.C2).Constraint_Kind = An_Index_Constraint
               then
                  declare
                     CSB : Natural := 0;
                  begin
                     if TI.Comp_Stride > 0 then
                        CSB := TI.Comp_Stride * 8;
                     end if;
                     TI := Layout_Constrained_Array
                       (Ctx            => Ctx,
                        Elem_T         => TI.Elem_Type,
                        Ranges         => Get_Node (R.C2).L1,
                        Is_Packed      => TI.Is_Bit_Packed
                                          or else Get_Node (Full_Type_Decl (Base_T)).Is_Packed,
                        Comp_Size_Bits => CSB);
                  end;
               end if;
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            end;
         end if;

         -- Unwrap private/incomplete/formal views to full type declaration
         declare
            Full_T : constant Node_Id := Full_Type_Decl (T);
         begin
            if Node_Valid (Full_T) and then Full_T /= T then
               TI := Get_Type_Info (Ctx, Full_T);
               Type_Maps.Include (Ctx.Types, T, TI);
               return TI;
            end if;
         end;

         -- Task type / single task
         if R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind = A_Task_Type_Declaration or else R.Decl_Kind = A_Single_Task_Declaration)
         then
            TI.Kind      := TK_Task;
            TI.Pir_Type  := To_Unbounded_String ("ptr");
            TI.Byte_Size := 8;
            TI.Align     := 8;
            Type_Maps.Include (Ctx.Types, T, TI);
            return TI;
         end if;

         -- Protected type / single protected
         if R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind = A_Protected_Type_Declaration or else R.Decl_Kind = A_Single_Protected_Declaration)
         then
            TI := Layout_Protected_Type (Ctx, T);
            Type_Maps.Include (Ctx.Types, T, TI);
            return TI;
         end if;

         -- Anonymous subtype indication / component definition / type definition passed directly
         if R.Elem_Kind = A_Definition then
            if R.Def_Kind = A_Subtype_Indication then
               declare
                  Base_T : constant Node_Id := Resolve_Type_From_Mark (R.C1);
               begin
                  TI := Get_Type_Info (Ctx, Base_T);
                  if TI.Kind = TK_Unconstrained_Array
                    and then Node_Valid (R.C2)
                    and then Get_Node (R.C2).Constraint_Kind = An_Index_Constraint
                  then
                     declare
                        CSB : Natural := 0;
                     begin
                        if TI.Is_Bit_Packed then
                           CSB := 1;
                        elsif TI.Comp_Stride > 0 then
                           CSB := TI.Comp_Stride * 8;
                        end if;
                        TI := Layout_Constrained_Array
                          (Ctx            => Ctx,
                           Elem_T         => TI.Elem_Type,
                           Ranges         => Get_Node (R.C2).L1,
                           Is_Packed      => TI.Is_Bit_Packed,
                           Comp_Size_Bits => CSB);
                     end;
                  end if;
                  Type_Maps.Include (Ctx.Types, T, TI);
                  return TI;
               end;
            elsif R.Def_Kind = A_Type_Definition then
               -- Anonymous array/access definition inside an object declaration
               null;
            end if;
         end if;

         -- Ordinary full type declaration
         declare
            TDef : Node_Id := R.C2;
            SI   : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, T);
         begin
            if R.Elem_Kind = A_Definition then
               TDef := T;
            end if;
            if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
               declare
                  TDR : constant Node_Rec := Get_Node (TDef);
               begin
                  case TDR.Type_Kind is
                     when A_Signed_Integer_Type_Definition =>
                        declare
                           Lo : Integer_64 := -2_147_483_648;
                           Hi : Integer_64 :=  2_147_483_647;
                           SB : Integer_64 := 0;
                        begin
                           if SI.Has_Static_Lo and then SI.Has_Static_Hi
                             and then SI.Static_Lo.Kind = A95_Univ.SV_Int
                             and then SI.Static_Hi.Kind = A95_Univ.SV_Int
                             and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val)
                             and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val)
                           then
                              Lo := A95_Univ.To_I64 (SI.Static_Lo.Int_Val);
                              Hi := A95_Univ.To_I64 (SI.Static_Hi.Int_Val);
                           elsif Node_Valid (TDR.C1) then
                              declare
                                 Dummy_T : Node_Id;
                                 Ok_R    : Boolean;
                              begin
                                 Try_Get_Discrete_Range_Static (Ctx, TDR.C1, Lo, Hi, Dummy_T, Ok_R);
                                 if not Ok_R then
                                    Lo := -2_147_483_648;
                                    Hi :=  2_147_483_647;
                                 end if;
                              end;
                           end if;
                           if SI.Has_Size then
                              SB := SI.Size_Bits;
                           end if;
                           TI := Choose_Signed_Scalar (Lo, Hi, SB);
                        end;

                     when A_Modular_Type_Definition =>
                        TI.Kind        := TK_Scalar;
                        TI.Is_Unsigned := True;
                        TI.Is_Modular  := True;
                        declare
                           Mod_U64 : Unsigned_64 := 0;
                           Is_2_64 : Boolean := False;
                        begin
                           if SI.Has_Modulus then
                              if A95_Univ.Fits_U64 (SI.Modulus) then
                                 Mod_U64 := A95_Univ.To_U64 (SI.Modulus);
                              else
                                 Is_2_64 := True;
                                 Mod_U64 := 0;
                              end if;
                           elsif Node_Valid (TDR.C1) then
                              declare
                                 MV   : Integer_64;
                                 Ok_M : Boolean;
                              begin
                                 Try_Get_Static_I64 (Ctx, TDR.C1, MV, Ok_M);
                                 if Ok_M and then MV > 0 then
                                    Mod_U64 := Unsigned_64 (MV);
                                 end if;
                              end;
                           end if;
                           TI.Modulus_U64 := Mod_U64;

                           if SI.Has_Size and then SI.Size_Bits > 0 then
                              if SI.Size_Bits <= 8 then
                                 TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
                              elsif SI.Size_Bits <= 16 then
                                 TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
                              elsif SI.Size_Bits <= 32 then
                                 TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
                              else
                                 TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8;
                              end if;
                           elsif Is_2_64 or else Mod_U64 = 0 or else Mod_U64 > 16#1_0000_0000# then
                              TI.Pir_Type := To_Unbounded_String ("i64"); TI.Byte_Size := 8; TI.Align := 8;
                           elsif Mod_U64 <= 256 then
                              TI.Pir_Type := To_Unbounded_String ("i8");  TI.Byte_Size := 1; TI.Align := 1;
                           elsif Mod_U64 <= 65536 then
                              TI.Pir_Type := To_Unbounded_String ("i16"); TI.Byte_Size := 2; TI.Align := 2;
                           else
                              TI.Pir_Type := To_Unbounded_String ("i32"); TI.Byte_Size := 4; TI.Align := 4;
                           end if;
                        end;

                     when An_Enumeration_Type_Definition =>
                        declare
                           NLits   : constant Natural := List_Length (TDR.L1);
                           Max_Rep : Integer_64 := Integer_64 (Natural'Max (1, NLits) - 1);
                           Min_Rep : Integer_64 := 0;
                           Has_Neg : Boolean := False;
                           Has_Rep : Boolean := False;
                        begin
                           for I in 1 .. NLits loop
                              declare
                                 Lit : constant Node_Id := List_Item (TDR.L1, I);
                                 DN  : Node_Id := Lit;
                                 LSI : Sem_Info_Rec;
                                 RV  : Integer_64 := 0;
                                 Got : Boolean := False;
                              begin
                                 if Get_Node (Lit).Elem_Kind = A_Declaration then
                                    DN := First_Def_Name (Lit);
                                 end if;
                                 if Ctx.Sem /= null then
                                    A95_Sem.Has_Enum_Rep_Val (Ctx.Sem, T, I - 1, RV, Got);
                                 end if;
                                 if not Got then
                                    if Ctx.Sem /= null and then Node_Valid (DN) and then Has_Sem (DN) then
                                       LSI := Get_Sem (Ctx.Sem, DN);
                                       if LSI.Has_Enum_Rep then
                                          Got := True;
                                          RV  := LSI.Enum_Rep_Val;
                                       end if;
                                    end if;
                                    if not Got and then Ctx.Sem /= null and then Has_Sem (Lit) then
                                       LSI := Get_Sem (Ctx.Sem, Lit);
                                       if LSI.Has_Enum_Rep then
                                          Got := True;
                                          RV  := LSI.Enum_Rep_Val;
                                       end if;
                                    end if;
                                 end if;
                                 if Got then
                                    Has_Rep := True;
                                    if RV < 0 then
                                       Has_Neg := True;
                                    end if;
                                    if RV < Min_Rep then
                                       Min_Rep := RV;
                                    end if;
                                    if RV > Max_Rep then
                                       Max_Rep := RV;
                                    end if;
                                 end if;
                              end;
                           end loop;

                           Apply_Enum_Rep_Layout (TI, SI, Has_Rep, Has_Neg, Min_Rep, Max_Rep);
                        end;

                     when A_Root_Type_Definition =>
                        TI.Kind := TK_Scalar;
                        if (TDR.Root_Type_Kind = A_Root_Real_Definition or else TDR.Root_Type_Kind = A_Universal_Real_Definition) then
                           TI.Pir_Type := To_Unbounded_String ("f64");
                           TI.Is_Float := True;
                        elsif TDR.Root_Type_Kind = A_Universal_Fixed_Definition then
                           TI.Pir_Type := To_Unbounded_String ("i64");
                           TI.Is_Fixed := True;
                        else
                           TI.Pir_Type := To_Unbounded_String ("i64");
                        end if;
                        TI.Byte_Size := 8;
                        TI.Align     := 8;

                     when A_Floating_Point_Definition =>
                        TI.Kind     := TK_Scalar;
                        TI.Is_Float := True;
                        declare
                           Digs : Natural := SI.Digits_Val;
                        begin
                           if Digs = 0 and then Node_Valid (TDR.C1) then
                              declare
                                 DV   : Integer_64;
                                 Ok_D : Boolean;
                              begin
                                 Try_Get_Static_I64 (Ctx, TDR.C1, DV, Ok_D);
                                 if Ok_D and then DV > 0 then
                                    Digs := Natural (DV);
                                 end if;
                              end;
                           end if;
                           if (SI.Has_Size and then SI.Size_Bits = 32)
                             or else (not SI.Has_Size and then Digs > 0 and then Digs <= 6)
                           then
                              TI.Pir_Type  := To_Unbounded_String ("f32");
                              TI.Byte_Size := 4;
                              TI.Align     := 4;
                           else
                              TI.Pir_Type  := To_Unbounded_String ("f64");
                              TI.Byte_Size := 8;
                              TI.Align     := 8;
                           end if;
                        end;

                     when An_Ordinary_Fixed_Point_Definition | A_Decimal_Fixed_Point_Definition =>
                        TI.Kind     := TK_Scalar;
                        TI.Is_Fixed := True;
                        if SI.Has_Size and then SI.Size_Bits <= 32 then
                           TI.Pir_Type  := To_Unbounded_String ("i32");
                           TI.Byte_Size := 4;
                           TI.Align     := 4;
                        else
                           TI.Pir_Type  := To_Unbounded_String ("i64");
                           TI.Byte_Size := 8;
                           TI.Align     := 8;
                        end if;

                     when An_Access_Type_Definition =>
                        if TDR.Access_Type_Kind in Access_To_Subprogram_Definition then
                           TI.Kind      := TK_Fat_Subp;
                           TI.Pir_Type  := To_Unbounded_String ("@AdaFatSubp");
                           TI.Byte_Size := 16;
                           TI.Align     := 8;
                        else
                           TI.Kind        := TK_Scalar;
                           TI.Pir_Type    := To_Unbounded_String ("ptr");
                           TI.Byte_Size   := 8;
                           TI.Align       := 8;
                           TI.Is_Unsigned := True;
                        end if;

                     when An_Unconstrained_Array_Definition =>
                        declare
                           ND        : constant Natural := Natural'Min (Max_Array_Dims, List_Length (TDR.L1));
                           Comp_Sub  : Node_Id := TDR.C1;
                           Elem_T    : Node_Id;
                           ETI       : Type_Info;
                           Can_BitPk : Boolean;
                        begin
                           if Node_Valid (TDR.C1)
                             and then Get_Node (TDR.C1).Elem_Kind = A_Definition
                             and then Get_Node (TDR.C1).Def_Kind = A_Component_Definition
                           then
                              Comp_Sub := Get_Node (TDR.C1).C1;
                           end if;
                           if Node_Valid (Comp_Sub)
                             and then Get_Node (Comp_Sub).Elem_Kind = A_Definition
                             and then Get_Node (Comp_Sub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (Comp_Sub).C2)
                           then
                              Elem_T := Comp_Sub;
                           else
                              Elem_T := Resolve_Type_From_Mark (TDR.C1);
                           end if;
                           ETI       := Get_Type_Info (Ctx, Elem_T);
                           Can_BitPk := ETI.Kind = TK_Scalar and then Is_1Bit_Elem_Type (Ctx, Elem_T);
                           TI.Kind      := TK_Unconstrained_Array;
                           TI.NDims     := ND;
                           TI.Elem_Type := Elem_T;
                           if SI.Has_Comp_Size and then SI.Comp_Size_Bits = 1 and then Can_BitPk then
                              TI.Is_Bit_Packed := True;
                              TI.Comp_Stride   := 0;
                           elsif SI.Has_Comp_Size and then SI.Comp_Size_Bits > 0 then
                              TI.Is_Bit_Packed := False;
                              TI.Comp_Stride   := Clamp_Nat ((SI.Comp_Size_Bits + 7) / 8);
                           else
                              TI.Is_Bit_Packed := R.Is_Packed and then Can_BitPk;
                              if not TI.Is_Bit_Packed
                                and then Node_Valid (Elem_T)
                                and then Get_Node (Elem_T).Elem_Kind = A_Definition
                                and then Get_Node (Elem_T).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (Elem_T).C2)
                                and then ETI.Kind = TK_Constrained_Array
                                and then not ETI.Is_Dynamic
                                and then ETI.Byte_Size > 0
                              then
                                 TI.Comp_Stride := ETI.Byte_Size;
                              else
                                 TI.Comp_Stride := 0;
                              end if;
                           end if;
                           for D in 1 .. ND loop
                              TI.Dims (D) :=
                                (Is_Static => False,
                                 First     => 0,
                                 Last      => -1,
                                 Idx_Type  => Resolve_Type_From_Mark (List_Item (TDR.L1, D)));
                           end loop;
                           TI.Pir_Type  := To_Unbounded_String (Get_Arr_Desc_Type (Ctx, ND));
                           TI.Byte_Size := 8 + 2 * Positive'Max (1, ND) * 8;
                           TI.Align     := 8;
                        end;

                     when A_Constrained_Array_Definition =>
                        declare
                           Comp_Sub : Node_Id := TDR.C1;
                           Elem_T   : Node_Id;
                           CSB      : Natural := 0;
                        begin
                           if Node_Valid (TDR.C1)
                             and then Get_Node (TDR.C1).Elem_Kind = A_Definition
                             and then Get_Node (TDR.C1).Def_Kind = A_Component_Definition
                           then
                              Comp_Sub := Get_Node (TDR.C1).C1;
                           end if;
                           if Node_Valid (Comp_Sub)
                             and then Get_Node (Comp_Sub).Elem_Kind = A_Definition
                             and then Get_Node (Comp_Sub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (Comp_Sub).C2)
                           then
                              Elem_T := Comp_Sub;
                           else
                              Elem_T := Resolve_Type_From_Mark (TDR.C1);
                           end if;
                           if SI.Has_Comp_Size then
                              CSB := Clamp_Nat (SI.Comp_Size_Bits);
                           end if;
                           TI := Layout_Constrained_Array
                             (Ctx            => Ctx,
                              Elem_T         => Elem_T,
                              Ranges         => TDR.L1,
                              Is_Packed      => R.Is_Packed,
                              Comp_Size_Bits => CSB);
                        end;

                     when A_Record_Type_Definition
                        | A_Tagged_Record_Type_Definition
                        | A_Derived_Record_Extension_Definition =>
                        TI := Layout_Record_Type (Ctx, T);

                     when A_Derived_Type_Definition =>
                        declare
                           Par_Ind : constant Node_Id := TDR.C1;
                           Par_T   : Node_Id := Nil_Node_Id;
                           Constr  : Node_Id := Nil_Node_Id;
                        begin
                           if Node_Valid (Par_Ind)
                             and then Get_Node (Par_Ind).Def_Kind = A_Subtype_Indication
                           then
                              Par_T  := Resolve_Type_From_Mark (Get_Node (Par_Ind).C1);
                              Constr := Get_Node (Par_Ind).C2;
                           else
                              Par_T := Resolve_Type_From_Mark (Par_Ind);
                           end if;

                           if Node_Valid (Par_T) and then Par_T /= T then
                              declare
                                 PTI : constant Type_Info := Get_Type_Info (Ctx, Par_T);
                              begin
                                 if PTI.Kind = TK_Record then
                                    TI := Layout_Record_Type (Ctx, T);
                                 elsif PTI.Kind = TK_Unconstrained_Array
                                   and then Node_Valid (Constr)
                                   and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint
                                 then
                                    declare
                                       CSB : Natural := 0;
                                    begin
                                       if SI.Has_Comp_Size then
                                          CSB := Clamp_Nat (SI.Comp_Size_Bits);
                                       elsif PTI.Comp_Stride > 0 then
                                          CSB := PTI.Comp_Stride * 8;
                                       end if;
                                       TI := Layout_Constrained_Array
                                         (Ctx            => Ctx,
                                          Elem_T         => PTI.Elem_Type,
                                          Ranges         => Get_Node (Constr).L1,
                                          Is_Packed      => R.Is_Packed or else PTI.Is_Bit_Packed,
                                          Comp_Size_Bits => CSB);
                                    end;
                                 else
                                    TI := PTI;
                                    if PTI.Kind = TK_Scalar
                                      and then not I64_Vecs.Is_Empty (SI.Enum_Rep_Vals)
                                    then
                                       declare
                                          Min_Rep : Integer_64 := 0;
                                          Max_Rep : Integer_64 := 0;
                                          Has_Neg : Boolean := False;
                                       begin
                                          for RI in 1 .. Natural (I64_Vecs.Length (SI.Enum_Rep_Vals)) loop
                                             declare
                                                RV : constant Integer_64 := I64_Vecs.Element (SI.Enum_Rep_Vals, RI);
                                             begin
                                                if RV < 0 then
                                                   Has_Neg := True;
                                                end if;
                                                if RV < Min_Rep then
                                                   Min_Rep := RV;
                                                end if;
                                                if RV > Max_Rep then
                                                   Max_Rep := RV;
                                                end if;
                                             end;
                                          end loop;
                                          Apply_Enum_Rep_Layout (TI, SI, True, Has_Neg, Min_Rep, Max_Rep);
                                       end;
                                    end if;
                                 end if;
                              end;
                           else
                              TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i32");
                              TI.Byte_Size := 4; TI.Align := 4;
                           end if;
                        end;

                     when Not_A_Type_Definition =>
                        TI.Kind := TK_Scalar; TI.Pir_Type := To_Unbounded_String ("i32");
                        TI.Byte_Size := 4; TI.Align := 4;
                  end case;

                  if SI.Has_Align and then Clamp_Nat (SI.Align_Bytes) > TI.Align then
                     TI.Align := Clamp_Nat (SI.Align_Bytes);
                  end if;
               end;
            else
               -- Fallback for unresolved/private types without completion
               TI.Kind      := TK_Scalar;
               TI.Pir_Type  := To_Unbounded_String ("i64");
               TI.Byte_Size := 8;
               TI.Align     := 8;
            end if;
         end;
      end;

      Type_Maps.Include (Ctx.Types, T, TI);
      return TI;
   end Get_Type_Info;

   type Type_Query_Kind is (TQ_Deep_Copy, TQ_Tasks, TQ_Controlled);

   function Type_Query_Walk
     (Ctx        : Context;
      T          : Node_Id;
      Query      : Type_Query_Kind;
      Init_Depth : Natural := 0) return Boolean
   is
      Visited : Node_Sets.Set;

      function Check_Type (Cur_T : Node_Id; Depth : Natural) return Boolean;

      function Check_Comp_List (Comp_List : List_Slice; Depth : Natural) return Boolean is
      begin
         for I in 1 .. List_Length (Comp_List) loop
            declare
               Item : constant Node_Id  := List_Item (Comp_List, I);
               IR   : constant Node_Rec := Get_Node (Item);
            begin
               if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                  declare
                     CT : Node_Id;
                  begin
                     if Query = TQ_Deep_Copy then
                        CT := Resolve_Type_Mark (IR.C1);
                     else
                        CT := IR.Sem_Type;
                     end if;
                     if not Node_Valid (CT) then
                        if Query = TQ_Deep_Copy then
                           CT := IR.Sem_Type;
                        else
                           CT := Resolve_Type_Mark (IR.C1);
                        end if;
                     end if;
                     if Node_Valid (CT) and then Check_Type (CT, Depth + 1) then
                        return True;
                     end if;
                  end;
               elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                  for V in 1 .. List_Length (IR.L1) loop
                     if Check_Comp_List (Get_Node (List_Item (IR.L1, V)).L2, Depth + 1) then
                        return True;
                     end if;
                  end loop;
               end if;
            end;
         end loop;
         return False;
      end Check_Comp_List;

      function Check_Type (Cur_T : Node_Id; Depth : Natural) return Boolean is
         TI : Type_Info;
         FT : Node_Id;
      begin
         if not Node_Valid (Cur_T) or else Depth > 32 then
            return False;
         end if;

         if Query = TQ_Tasks then
            if Get_Node (Cur_T).Elem_Kind = A_Definition
              and then Get_Node (Cur_T).Def_Kind = A_Subtype_Indication
            then
               declare
                  RT : constant Node_Id := Resolve_Type_Mark (Cur_T);
               begin
                  if Node_Valid (RT) and then RT /= Cur_T then
                     return Check_Type (RT, Depth + 1);
                  end if;
                  return False;
               end;
            end if;
            -- RM 9.3(2): Objects of an access-to-task type do NOT depend on the master
            -- where the variable is declared; allocated tasks depend on the access type's master.
            if Is_Access_To_Object (Cur_T) then
               return False;
            end if;
            if Is_Task_Type (Cur_T) then
               return True;
            end if;
            if Is_Array (Cur_T) then
               return Check_Type (Array_Component_Type (Cur_T), Depth + 1);
            end if;
         end if;

         TI := Get_Type_Info (Ctx, Cur_T);
         case Query is
            when TQ_Deep_Copy =>
               if TI.Is_Controlled
                 or else (Ctx.Sem /= null and then Is_Controlled_Type (Ctx.Sem, Cur_T))
                 or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
               then
                  return True;
               end if;
            when TQ_Tasks =>
               if TI.Kind = TK_Task then
                  return True;
               end if;
            when TQ_Controlled =>
               if TI.Is_Controlled
                 or else (Ctx.Sem /= null and then Is_Controlled_Type (Ctx.Sem, Cur_T))
                 or else TI.Kind = TK_Protected
                 or else Is_Protected_Type (Cur_T)
               then
                  return True;
               end if;
         end case;

         if (TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array) then
            declare
               ET : Node_Id := TI.Elem_Type;
            begin
               if not Node_Valid (ET) then
                  ET := Array_Component_Type (Cur_T);
               end if;
               return Check_Type (ET, Depth + 1);
            end;
         end if;

         if Query /= TQ_Tasks and then TI.Kind /= TK_Record then
            return False;
         end if;

         FT := Full_Type_Decl (Base_Type_Decl (Cur_T));
         if not Node_Valid (FT) or else Node_Sets.Contains (Visited, FT) then
            return False;
         end if;
         Node_Sets.Include (Visited, FT);

         if Query = TQ_Tasks then
            if Is_Access_To_Object (FT) then
               return False;
            end if;
            if Is_Task_Type (FT) then
               return True;
            end if;
            if Is_Array (FT) then
               return Check_Type (Array_Component_Type (FT), Depth + 1);
            end if;
         end if;

         if Get_Node (FT).Elem_Kind = A_Declaration then
            declare
               TDef : constant Node_Id := Get_Node (FT).C2;
            begin
               if Query = TQ_Tasks
                 and then Node_Valid (TDef)
                 and then Get_Node (TDef).Def_Kind = A_Protected_Definition
               then
                  return Check_Comp_List (Get_Node (TDef).L2, Depth + 1);
               elsif Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
                  declare
                     TDR     : constant Node_Rec := Get_Node (TDef);
                     Rec_Def : Node_Id := Nil_Node_Id;
                  begin
                     if (TDR.Type_Kind = A_Derived_Record_Extension_Definition or else TDR.Type_Kind = A_Derived_Type_Definition)
                       and then Node_Valid (TDR.C1)
                     then
                        declare
                           PT : constant Node_Id := Resolve_Type_Mark (TDR.C1);
                        begin
                           if Node_Valid (PT) and then Full_Type_Decl (PT) /= FT
                             and then Check_Type (PT, Depth + 1)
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
                        return Check_Comp_List (Get_Node (Rec_Def).L1, Depth + 1);
                     end if;
                  end;
               end if;
            end;
         end if;
         return False;
      end Check_Type;
   begin
      return Check_Type (T, Init_Depth);
   end Type_Query_Walk;

   function Type_Needs_Deep_Copy (Ctx : Context; T : Node_Id) return Boolean is
   begin
      return Type_Query_Walk (Ctx, T, TQ_Deep_Copy);
   end Type_Needs_Deep_Copy;

   function Type_Has_Tasks (Ctx : Context; T : Node_Id) return Boolean is
   begin
      return Type_Query_Walk (Ctx, T, TQ_Tasks);
   end Type_Has_Tasks;

   function Type_Has_Controlled_Parts
     (Ctx   : Context;
      T     : Node_Id;
      Depth : Natural := 0) return Boolean
   is
   begin
      return Type_Query_Walk (Ctx, T, TQ_Controlled, Depth);
   end Type_Has_Controlled_Parts;

   function Comp_List_Is_Return_By_Ref
     (Ctx   : Context;
      Items : List_Slice;
      Depth : Natural) return Boolean
   is
   begin
      for I in 1 .. List_Length (Items) loop
         declare
            It : constant Node_Id  := List_Item (Items, I);
            IR : constant Node_Rec := Get_Node (It);
         begin
            if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
               declare
                  CT : Node_Id := Resolve_Type_Mark (IR.C1);
               begin
                  if not Node_Valid (CT) then
                     CT := IR.Sem_Type;
                  end if;
                  if Node_Valid (CT) and then Is_Return_By_Ref_Type (Ctx, CT, Depth + 1) then
                     return True;
                  end if;
               end;
            elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
               for V in 1 .. List_Length (IR.L1) loop
                  if Comp_List_Is_Return_By_Ref (Ctx, Get_Node (List_Item (IR.L1, V)).L2, Depth + 1) then
                     return True;
                  end if;
               end loop;
            end if;
         end;
      end loop;
      return False;
   end Comp_List_Is_Return_By_Ref;

   function Is_Return_By_Ref_Type
     (Ctx   : Context;
      T     : Node_Id;
      Depth : Natural := 0) return Boolean
   is
      Spec_T : Node_Id;
      Full_T : Node_Id;
      TI     : Type_Info;
   begin
      if not Node_Valid (T) or else Depth > 16 then
         return False;
      end if;
      if Get_Node (T).Elem_Kind = A_Definition
        and then Get_Node (T).Def_Kind = A_Subtype_Indication
      then
         return Is_Return_By_Ref_Type (Ctx, Resolve_Type_Mark (T), Depth + 1);
      end if;
      Spec_T := Specific_Type_Of (T);
      if not Node_Valid (Spec_T) then
         Spec_T := T;
      end if;
      Full_T := Full_Type_Decl (Base_Type_Decl (Spec_T));
      if not Node_Valid (Full_T) then
         Full_T := Spec_T;
      end if;

      TI := Get_Type_Info (Ctx, Full_T);
      if (TI.Kind = TK_Task or else TI.Kind = TK_Protected) then
         return True;
      end if;
      if (TI.Is_Tagged or else Is_Tagged (Full_T)) and then Is_Limited (Full_T) then
         return True;
      end if;
      if (TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array) then
         declare
            ET : Node_Id := TI.Elem_Type;
         begin
            if not Node_Valid (ET) then
               ET := Array_Component_Type (Full_T);
            end if;
            return Node_Valid (ET) and then Is_Return_By_Ref_Type (Ctx, ET, Depth + 1);
         end;
      end if;

      if Get_Node (Full_T).Elem_Kind = A_Declaration then
         declare
            FR   : constant Node_Rec := Get_Node (Full_T);
            TDef : constant Node_Id  := FR.C2;
         begin
            if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
               declare
                  TDR : constant Node_Rec := Get_Node (TDef);
               begin
                  -- RM 6.5(14): Explicit untagged `limited record` (reserved word `limited` in
                  -- the type definition itself, NOT a record that is merely limited because it
                  -- has a `limited private` component whose full type is non-return-by-ref).
                  if TDR.Type_Kind = A_Record_Type_Definition
                    and then (Trait_Is_Limited (FR.Trait_Kind)
                              or else Trait_Is_Limited (TDR.Trait_Kind))
                  then
                     return True;
                  end if;
                  if (TDR.Type_Kind = A_Derived_Type_Definition or else TDR.Type_Kind = A_Derived_Record_Extension_Definition) then
                     declare
                        Par_T : constant Node_Id := Resolve_Type_Mark (TDR.C1);
                     begin
                        if Node_Valid (Par_T)
                          and then Full_Type_Decl (Base_Type_Decl (Par_T)) /= Full_T
                          and then Is_Return_By_Ref_Type (Ctx, Par_T, Depth + 1)
                        then
                           return True;
                        end if;
                     end;
                  end if;
                  if (TDR.Type_Kind = A_Record_Type_Definition or else TDR.Type_Kind = A_Tagged_Record_Type_Definition)
                    and then Node_Valid (TDR.C1)
                  then
                     return Comp_List_Is_Return_By_Ref (Ctx, Get_Node (TDR.C1).L1, Depth + 1);
                  elsif TDR.Type_Kind = A_Derived_Record_Extension_Definition
                    and then Node_Valid (TDR.C2)
                  then
                     return Comp_List_Is_Return_By_Ref (Ctx, Get_Node (TDR.C2).L1, Depth + 1);
                  end if;
               end;
            end if;
         end;
      end if;
      return False;
   end Is_Return_By_Ref_Type;

   function Get_Fixed_Small_UR (Ctx : Context; T : Node_Id) return A95_Univ.Univ_Real is
      Cur       : Node_Id := T;
      Has_Small : Boolean := False;
      Has_Delta : Boolean := False;
      Small_V   : A95_Univ.Univ_Real := A95_Univ.Real_Zero;
      Delta_V   : A95_Univ.Univ_Real := A95_Univ.Real_Zero;

      procedure Probe (N : Node_Id) is
      begin
         if Ctx.Sem /= null and then Node_Valid (N) and then Has_Sem (N) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, N);
            begin
               if not Has_Small and then SI.Has_Small then
                  Has_Small := True;
                  Small_V   := SI.Small_Val;
               end if;
               if not Has_Delta and then SI.Has_Delta then
                  Has_Delta := True;
                  Delta_V   := SI.Delta_Val;
               end if;
            end;
         end if;
      end Probe;
   begin
      if not Node_Valid (T) then
         return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
      end if;
      if Ctx.Sem /= null and then Base_Type_Decl (T) = Ctx.Sem.Std.Duration_Decl then
         return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         Probe (Cur);
         declare
            FT : constant Node_Id := Full_Type_Decl (Cur);
         begin
            if Node_Valid (FT) and then FT /= Cur then
               Probe (FT);
            end if;
            exit when Has_Small;
            declare
               CR  : constant Node_Rec := Get_Node (Cur);
               FR  : Node_Rec := CR;
               Nxt : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (FT) then
                  FR := Get_Node (FT);
               end if;
               if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
                  Nxt := Resolve_Type_Mark (CR.C1);
               elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.C2)
               then
                  Nxt := Resolve_Type_Mark (CR.C2);
               elsif Node_Valid (FR.C2)
                 and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (FR.C2).C1)
               then
                  Nxt := Resolve_Type_Mark (Get_Node (FR.C2).C1);
               elsif Node_Valid (FT) and then Base_Type_Decl (FT) /= Cur and then Base_Type_Decl (FT) /= FT then
                  Nxt := Base_Type_Decl (FT);
               end if;
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      if Has_Small then
         return Small_V;
      elsif Has_Delta then
         return Delta_V;
      end if;
      return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
   end Get_Fixed_Small_UR;

   function Get_Fixed_Small_F64 (Ctx : Context; T : Node_Id) return IEEE_Float_64 is
   begin
      return A95_Univ.To_F64 (Get_Fixed_Small_UR (Ctx, T));
   end Get_Fixed_Small_F64;

   function Get_Fixed_Inv_Small_F64 (Ctx : Context; T : Node_Id) return IEEE_Float_64 is
   begin
      return A95_Univ.To_F64 (A95_Univ."/" (A95_Univ.Real_One, Get_Fixed_Small_UR (Ctx, T)));
   end Get_Fixed_Inv_Small_F64;

   procedure Is_Unbounded_String_Type
     (T       : Node_Id;
      Found   : out Boolean;
      Is_Wide : out Boolean)
   is
   begin
      Found   := False;
      Is_Wide := False;
      if not Node_Valid (T) then
         return;
      end if;
      declare
         Spec_T : constant Node_Id := Specific_Type_Of (T);
         Base_N : Node_Id := T;
         FT     : Node_Id;
         DN     : Node_Id := Nil_Node_Id;
         U      : Unit_Id := Nil_Unit_Id;
      begin
         if Node_Valid (Spec_T) then
            Base_N := Spec_T;
         end if;
         FT := Full_Type_Decl (Base_Type_Decl (Base_N));
         if Node_Valid (FT) then
            DN := First_Def_Name (FT);
            U  := Get_Node (FT).Unit;
         end if;
         if Node_Valid (DN) and then Unit_Valid (U) then
            declare
               TNm : constant String :=
                 To_Upper (To_String (Get_Unit (U).Full_Name) & "." & Name_Text (Get_Node (DN).Name));
            begin
               if TNm = "ADA.STRINGS.UNBOUNDED.UNBOUNDED_STRING" then
                  Is_Wide := False;
                  Found   := True;
               elsif TNm = "ADA.STRINGS.WIDE_UNBOUNDED.UNBOUNDED_WIDE_STRING" then
                  Is_Wide := True;
                  Found   := True;
               end if;
            end;
         end if;
      end;
   end Is_Unbounded_String_Type;

   -- =========================================================================
   -- Symbol Mangling & Exception Tags
   -- =========================================================================

   function Expanded_Ada_Name (N : Node_Id) return String is
      Chain : Node_Vecs.Vector;
      Cur   : Node_Id := N;
      Res   : Unbounded_String;
      U     : Unit_Id;
   begin
      if not Node_Valid (N) then
         return "UNKNOWN";
      end if;
      U := Get_Node (N).Unit;
      if Unit_Valid (U) then
         declare
            UR : constant Unit_Rec := Get_Unit (U);
         begin
            Res := To_Unbounded_String (To_Upper (To_String (UR.Full_Name)));
         end;
      end if;

      while Node_Valid (Cur) loop
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = A_Defining_Name then
               Node_Vecs.Append (Chain, Cur);
               if Node_Valid (R.Parent) and then Get_Node (R.Parent).Elem_Kind = A_Declaration then
                  Cur := Get_Node (R.Parent).Parent;
               else
                  Cur := R.Parent;
               end if;
            elsif R.Elem_Kind = A_Declaration then
               -- RM 11.4.1(12): Skip the cloned spec/body owned by a generic instantiation
               -- so the instance name is not duplicated (e.g. "MAIN.I.E" instead of "MAIN.I.I.E").
               declare
                  Skip_Inst_Clone : constant Boolean :=
                    Node_Valid (R.Parent)
                    and then Get_Node (R.Parent).Elem_Kind = A_Declaration
                    and then (Get_Node (R.Parent).Decl_Kind = A_Package_Instantiation or else Get_Node (R.Parent).Decl_Kind = A_Procedure_Instantiation or else Get_Node (R.Parent).Decl_Kind = A_Function_Instantiation)
                    and then (Get_Node (R.Parent).Sem_Decl = Cur
                              or else Get_Node (R.Parent).Sem_Body = Cur);
               begin
                  if not Skip_Inst_Clone then
                     declare
                        DN : constant Node_Id := First_Def_Name (Cur);
                     begin
                        if Node_Valid (DN) then
                           Node_Vecs.Append (Chain, DN);
                        end if;
                     end;
                  end if;
               end;
               Cur := R.Parent;
            elsif R.Elem_Kind = A_Statement
              and then R.Stmt_Kind = A_Block_Statement
              and then Node_Valid (R.C1)
              and then Get_Node (R.C1).Name /= Nil_Name_Id
            then
               -- RM 11.4.1(12): Include enclosing named block_statement labels (e.g. "MAIN.BLK.E").
               Node_Vecs.Append (Chain, R.C1);
               Cur := R.Parent;
            else
               Cur := R.Parent;
            end if;
         end;
      end loop;

      -- Append from outermost (skipping unit root if already covered by Full_Name)
      if not Node_Vecs.Is_Empty (Chain) then
         declare
            Start_Idx : Integer := Integer (Node_Vecs.Last_Index (Chain));
         begin
            if Length (Res) > 0 then
               Start_Idx := Start_Idx - 1;
            end if;
            for I in reverse 1 .. Start_Idx loop
               declare
                  NM : constant String := To_Upper (Name_Text (Get_Node (Node_Vecs.Element (Chain, I)).Name));
               begin
                  if Length (Res) > 0 then
                     Append (Res, ".");
                  end if;
                  Append (Res, NM);
               end;
            end loop;
         end;
      end if;

      if Length (Res) = 0 then
         return "ANON";
      end if;
      return To_String (Res);
   end Expanded_Ada_Name;

   function Type_Mangle_Tag (T : Node_Id) return String is
      BT : Node_Id;
   begin
      if not Node_Valid (T) then
         return "u";
      end if;
      BT := Base_Type_Decl (T);
      if not Node_Valid (BT) then
         BT := T;
      end if;
      declare
         DN : constant Node_Id := First_Def_Name (BT);
      begin
         if Node_Valid (DN) then
            declare
               S : constant String := Sanitize_Ident (Name_Text (Get_Node (DN).Name));
            begin
               if Is_Class_Wide (T) then
                  return S & "_cw";
               end if;
               return S;
            end;
         end if;
      end;
      return "t";
   end Type_Mangle_Tag;

   function Subp_Overload_Suffix (Decl : Node_Id) return String is
      R   : constant Node_Rec := Get_Node (Decl);
      Buf : Unbounded_String;
   begin
      if (R.Decl_Kind /= A_Procedure_Declaration and then R.Decl_Kind /= A_Function_Declaration and then R.Decl_Kind /= A_Procedure_Body_Declaration and then R.Decl_Kind /= A_Function_Body_Declaration and then R.Decl_Kind /= A_Procedure_Body_Stub and then R.Decl_Kind /= A_Function_Body_Stub and then R.Decl_Kind /= A_Procedure_Renaming_Declaration and then R.Decl_Kind /= A_Function_Renaming_Declaration and then R.Decl_Kind /= An_Entry_Declaration and then R.Decl_Kind /= An_Entry_Body_Declaration)
      then
         return "";
      end if;

      if List_Length (R.L2) > 0 then
         Append (Buf, "_p");
         for I in 1 .. List_Length (R.L2) loop
            declare
               PS : constant Node_Id := List_Item (R.L2, I);
               PR : constant Node_Rec := Get_Node (PS);
               PT : constant Node_Id := Resolve_Type_From_Mark (PR.C1);
               NT : constant String := Type_Mangle_Tag (PT);
            begin
               for J in 1 .. List_Length (PR.L1) loop
                  pragma Unreferenced (J);
                  Append (Buf, "_" & NT);
               end loop;
            end;
         end loop;
      end if;

      if (R.Decl_Kind = A_Function_Declaration or else R.Decl_Kind = A_Function_Body_Declaration or else R.Decl_Kind = A_Function_Body_Stub or else R.Decl_Kind = A_Function_Renaming_Declaration)
        and then Node_Valid (R.C1)
      then
         Append (Buf, "_r_" & Type_Mangle_Tag (Resolve_Type_From_Mark (R.C1)));
      end if;

      return To_String (Buf);
   end Subp_Overload_Suffix;

   function Canonicalize_Body_Or_Stub (D : Node_Id) return Node_Id is
      Cur : Node_Id := D;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         exit when Get_Node (Cur).Elem_Kind /= A_Declaration;
         declare
            DR : constant Node_Rec := Get_Node (Cur);
         begin
            if (DR.Decl_Kind = A_Procedure_Body_Declaration or else DR.Decl_Kind = A_Function_Body_Declaration or else DR.Decl_Kind = A_Procedure_Body_Stub or else DR.Decl_Kind = A_Function_Body_Stub or else DR.Decl_Kind = A_Package_Body_Declaration or else DR.Decl_Kind = A_Package_Body_Stub or else DR.Decl_Kind = A_Task_Body_Declaration or else DR.Decl_Kind = A_Task_Body_Stub or else DR.Decl_Kind = A_Protected_Body_Declaration or else DR.Decl_Kind = A_Protected_Body_Stub)
              and then Node_Valid (DR.Sem_Decl)
              and then DR.Sem_Decl /= Cur
            then
               Cur := DR.Sem_Decl;
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Canonicalize_Body_Or_Stub;

   -- RM 12.3(11): Two distinct explicit subprograms in the same generic instance
   -- (e.g. `procedure P (X : S)` and `procedure P (X : T)` when S => Integer, T => Integer)
   -- can share the same name and parameter-type overload suffix. Disambiguate them
   -- deterministically by ordinal within their enclosing declarative region so both
   -- defining and client units always agree on the mangled PIR symbol.
   function Subp_Homograph_Suffix (Decl : Node_Id) return String is
      DR  : Node_Rec;
      DN  : Node_Id;
      Par : Node_Id;
   begin
      if not Node_Valid (Decl) or else Get_Node (Decl).Elem_Kind /= A_Declaration then
         return "";
      end if;
      DR := Get_Node (Decl);
      if (DR.Decl_Kind /= A_Procedure_Declaration and then DR.Decl_Kind /= A_Function_Declaration and then DR.Decl_Kind /= A_Procedure_Body_Declaration and then DR.Decl_Kind /= A_Function_Body_Declaration and then DR.Decl_Kind /= A_Procedure_Body_Stub and then DR.Decl_Kind /= A_Function_Body_Stub and then DR.Decl_Kind /= A_Procedure_Renaming_Declaration and then DR.Decl_Kind /= A_Function_Renaming_Declaration)
        or else DR.Is_Part_Of_Inherited
        or else DR.Is_Part_Of_Implicit
      then
         return "";
      end if;
      DN := First_Def_Name (Decl);
      if not Node_Valid (DN) then
         return "";
      end if;
      Par := DR.Parent;
      if not Node_Valid (Par) then
         return "";
      end if;

      declare
         My_Nm   : constant String := Sanitize_Ident (Name_Text (Get_Node (DN).Name));
         My_Sfx  : constant String := Subp_Overload_Suffix (Decl);
         Count   : Natural := 0;
         Reached : Boolean := False;

         procedure Scan_Slice (Items : List_Slice; Skip_Completions : Boolean := False) is
         begin
            for I in 1 .. List_Length (Items) loop
               exit when Reached;
               declare
                  It : constant Node_Id := List_Item (Items, I);
               begin
                  if It = Decl then
                     Reached := True;
                     exit;
                  end if;
                  if Node_Valid (It) and then Get_Node (It).Elem_Kind = A_Declaration then
                     declare
                        IR : constant Node_Rec := Get_Node (It);
                     begin
                        if (IR.Decl_Kind = A_Procedure_Declaration or else IR.Decl_Kind = A_Function_Declaration or else IR.Decl_Kind = A_Procedure_Body_Declaration or else IR.Decl_Kind = A_Function_Body_Declaration or else IR.Decl_Kind = A_Procedure_Body_Stub or else IR.Decl_Kind = A_Function_Body_Stub or else IR.Decl_Kind = A_Procedure_Renaming_Declaration or else IR.Decl_Kind = A_Function_Renaming_Declaration)
                          and then not IR.Is_Part_Of_Inherited
                          and then not IR.Is_Part_Of_Implicit
                          and then (not Skip_Completions or else Canonicalize_Body_Or_Stub (It) = It)
                        then
                           declare
                              IDN : constant Node_Id := First_Def_Name (It);
                           begin
                              if Node_Valid (IDN)
                                and then Sanitize_Ident (Name_Text (Get_Node (IDN).Name)) = My_Nm
                                and then Subp_Overload_Suffix (It) = My_Sfx
                              then
                                 Count := Count + 1;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end Scan_Slice;

         PR : constant Node_Rec := Get_Node (Par);
      begin
         if PR.Elem_Kind = A_Declaration then
            case PR.Decl_Kind is
               when A_Package_Declaration =>
                  Scan_Slice (PR.L2);
                  if not Reached then
                     Scan_Slice (PR.L3);
                  end if;
               when A_Package_Body_Declaration =>
                  if Node_Valid (PR.Sem_Decl)
                    and then Get_Node (PR.Sem_Decl).Elem_Kind = A_Declaration
                    and then Get_Node (PR.Sem_Decl).Decl_Kind = A_Package_Declaration
                  then
                     Scan_Slice (Get_Node (PR.Sem_Decl).L2);
                     Scan_Slice (Get_Node (PR.Sem_Decl).L3);
                  end if;
                  if not Reached then
                     Scan_Slice (PR.L2, Skip_Completions => True);
                  end if;
               when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
                  Scan_Slice (PR.L3, Skip_Completions => True);
               when A_Task_Body_Declaration | A_Protected_Body_Declaration =>
                  Scan_Slice (PR.L2, Skip_Completions => True);
               when others =>
                  null;
            end case;
         elsif PR.Elem_Kind = A_Statement and then PR.Stmt_Kind = A_Block_Statement then
            Scan_Slice (PR.L1, Skip_Completions => True);
         elsif PR.Elem_Kind = A_Definition and then PR.Def_Kind = A_Protected_Definition then
            Scan_Slice (PR.L1);
            if not Reached then
               Scan_Slice (PR.L2);
            end if;
         end if;

         if Count > 0 then
            return "_h" & Pir_Emit.Img (Count);
         end if;
         return "";
      end;
   end Subp_Homograph_Suffix;

   function Mangle_Name (Ctx : Context; Def_Or_Decl : Node_Id; Prefix : String := "ada") return String is
      Decl     : Node_Id := Def_Or_Decl;
      Def_Name : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (Def_Or_Decl) then
         return "@" & Prefix & "_nil";
      end if;

      -- 1. Canonicalize defining name -> owning declaration
      if Get_Node (Decl).Elem_Kind = A_Defining_Name then
         Def_Name := Decl;
         Decl     := Get_Node (Decl).Parent;
      else
         Def_Name := First_Def_Name (Decl);
      end if;

      -- 2. Canonicalize body / body stub -> spec declaration so specs, stubs, subunits, and clients match 100%!
      declare
         Can_D : constant Node_Id := Canonicalize_Body_Or_Stub (Decl);
      begin
         if Can_D /= Decl then
            Decl     := Can_D;
            Def_Name := First_Def_Name (Decl);
         end if;
      end;

      -- 3. Respect pragma Import / Export explicit C link name
      if Prefix = "ada" then
         if Ctx.Sem /= null and then Node_Valid (Def_Name) and then Has_Sem (Def_Name) then
            declare
               DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Def_Name);
            begin
               if (DSI.Is_Imported or else DSI.Is_Exported) and then Length (DSI.Link_Name) > 0 then
                  return "@" & Strip_At (To_String (DSI.Link_Name));
               end if;
            end;
         end if;
         if Node_Valid (Decl) then
            declare
               SI : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Decl);
            begin
               if (SI.Is_Imported or else SI.Is_Exported) and then Length (SI.Link_Name) > 0 then
                  return "@" & Strip_At (To_String (SI.Link_Name));
               end if;
            end;
         end if;
      end if;

      -- 4. Build deterministic path: @<Prefix>_<unit_full_name>_<enclosing_scopes>_<name>[<overload>]
      declare
         U         : Unit_Id := Get_Node (Def_Or_Decl).Unit;
         Res       : Unbounded_String := To_Unbounded_String ("@" & Prefix);
         Chain     : Node_Vecs.Vector;
         Cur       : Node_Id := Nil_Node_Id;
         Unit_Root : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (Decl) then
            U   := Get_Node (Decl).Unit;
            Cur := Get_Node (Decl).Parent;
         end if;
         if Unit_Valid (U) then
            declare
               UR : constant Unit_Rec := Get_Unit (U);
            begin
               Unit_Root := UR.Unit_Decl;
               if Length (UR.Full_Name) > 0 then
                  Append (Res, "_" & Sanitize_Ident (To_String (UR.Full_Name)));
               end if;
            end;
         end if;

         while Node_Valid (Cur) loop
            exit when Cur = Unit_Root;
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Elem_Kind = A_Declaration then
                  Node_Vecs.Append (Chain, Cur);
               elsif CR.Elem_Kind = A_Statement and then CR.Stmt_Kind = A_Block_Statement then
                  Node_Vecs.Append (Chain, Cur);
               end if;
               Cur := CR.Parent;
            end;
         end loop;

         for I in reverse 1 .. Natural (Node_Vecs.Length (Chain)) loop
            declare
               CN : constant Node_Id := Node_Vecs.Element (Chain, I);
               CR : constant Node_Rec := Get_Node (CN);
            begin
               if CR.Elem_Kind = A_Declaration then
                  declare
                     DN : constant Node_Id := First_Def_Name (CN);
                  begin
                     if Node_Valid (DN) then
                        Append (Res, "_" & Sanitize_Ident (Name_Text (Get_Node (DN).Name)));
                        if (CR.Decl_Kind = A_Procedure_Body_Declaration or else CR.Decl_Kind = A_Function_Body_Declaration) then
                           declare
                              Can_N : Node_Id := CN;
                           begin
                              if Node_Valid (CR.Sem_Decl) then
                                 Can_N := CR.Sem_Decl;
                              end if;
                              Append (Res, Subp_Overload_Suffix (Can_N));
                              Append (Res, Subp_Homograph_Suffix (Can_N));
                           end;
                        end if;
                     end if;
                  end;
               elsif CR.Elem_Kind = A_Statement and then CR.Stmt_Kind = A_Block_Statement then
                  if Node_Valid (CR.C1) then
                     Append (Res, "_" & Sanitize_Ident (Name_Text (Get_Node (CR.C1).Name)));
                  else
                     Append (Res, "_blk" & Pir_Emit.Img (Integer (CN)));
                  end if;
               end if;
            end;
         end loop;

         if Decl /= Unit_Root then
            if Node_Valid (Def_Name) then
               Append (Res, "_" & Sanitize_Ident (Name_Text (Get_Node (Def_Name).Name)));
            end if;
         end if;

         if Node_Valid (Decl) and then Get_Node (Decl).Elem_Kind = A_Declaration then
            Append (Res, Subp_Overload_Suffix (Decl));
            Append (Res, Subp_Homograph_Suffix (Decl));
         end if;

         return To_String (Res);
      end;
   end Mangle_Name;

   function Global_Var_Sym (Ctx : Context; Def_Or_Decl : Node_Id) return String is
      Par : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (Def_Or_Decl) then
         return "@ada_nil";
      end if;

      if Ctx.Sem /= null then
         if Has_Sem (Def_Or_Decl) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Def_Or_Decl);
            begin
               if (SI.Is_Imported or else SI.Is_Exported) and then Length (SI.Link_Name) > 0 then
                  return "@" & Strip_At (To_String (SI.Link_Name));
               end if;
            end;
         end if;

         if Get_Node (Def_Or_Decl).Elem_Kind = A_Defining_Name then
            Par := Get_Node (Def_Or_Decl).Parent;
            if Node_Valid (Par) and then Has_Sem (Par) then
               declare
                  PSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Par);
               begin
                  if (PSI.Is_Imported or else PSI.Is_Exported) and then Length (PSI.Link_Name) > 0 then
                     return "@" & Strip_At (To_String (PSI.Link_Name));
                  end if;
               end;
            end if;
         elsif Get_Node (Def_Or_Decl).Elem_Kind = A_Declaration then
            declare
               DN : constant Node_Id := First_Def_Name (Def_Or_Decl);
            begin
               if Node_Valid (DN) and then Has_Sem (DN) then
                  declare
                     DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, DN);
                  begin
                     if (DSI.Is_Imported or else DSI.Is_Exported) and then Length (DSI.Link_Name) > 0 then
                        return "@" & Strip_At (To_String (DSI.Link_Name));
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;

      return Mangle_Name (Ctx, Def_Or_Decl, "ada");
   end Global_Var_Sym;

   -- =========================================================================
   -- Tagged Type Descriptors & Vtables
   -- =========================================================================

   function Tag_Thunk_Sym
     (Ctx    : Context;
      Spec_T : Node_Id;
      Kind   : String) return String
   is
      FT : Node_Id := Nil_Node_Id;
   begin
      if Node_Valid (Spec_T) then
         FT := Full_Type_Decl (Specific_Type_Of (Spec_T));
      end if;
      if Node_Valid (FT) then
         return "@__ada_" & Kind & "_" & Strip_At (Mangle_Name (Ctx, FT, "t"));
      else
         return "@__ada_" & Kind & "_" & Strip_At (Mangle_Name (Ctx, Spec_T, "t"));
      end if;
   end Tag_Thunk_Sym;

   function Tag_Stream_Thunk_Sym (Ctx : Context; Spec_T : Node_Id; Kind : String) return String is
   begin
      return Tag_Thunk_Sym (Ctx, Spec_T, Kind);
   end Tag_Stream_Thunk_Sym;

   function Tag_Ctrl_Thunk_Sym (Ctx : Context; Spec_T : Node_Id; Kind : String) return String is
   begin
      return Tag_Thunk_Sym (Ctx, Spec_T, Kind);
   end Tag_Ctrl_Thunk_Sym;

   function Ensure_Tag_Descriptor (Ctx : Context; Type_Decl : Node_Id) return String is
      Spec_T : constant Node_Id := Full_Type_Decl (Specific_Type_Of (Type_Decl));
   begin
      if not Node_Valid (Spec_T) then
         return "@__ada_tag_null";
      end if;

      if Node_Str_Maps.Contains (Ctx.Tag_Syms, Spec_T) then
         return To_String (Node_Str_Maps.Element (Ctx.Tag_Syms, Spec_T));
      end if;

      declare
         Base_Name : constant String := Strip_At (Mangle_Name (Ctx, Spec_T, "t"));
         Tag_Sym   : constant String := "@__ada_tag_" & Base_Name;
         Anc_Sym   : constant String := "@__ada_anc_" & Base_Name;
         VT_Sym    : constant String := "@__ada_vt_"  & Base_Name;
         TU        : constant Unit_Id := Get_Node (Spec_T).Unit;
         Is_Predef : Boolean := False;
         Is_Local  : Boolean := False;
      begin
         Node_Str_Maps.Include (Ctx.Tag_Syms, Spec_T, To_Unbounded_String (Tag_Sym));

         if Unit_Valid (TU) then
            declare
               UR : constant Unit_Rec := Get_Unit (TU);
            begin
               Is_Predef := UR.Origin = A_Predefined_Unit
                 or else A95_Lib.Is_Predefined_Unit (To_Lower (To_String (UR.Full_Name)));
               Is_Local := (TU = Ctx.Cur_Unit);
            end;
         else
            Is_Local := True;
         end if;

         -- If this tagged type belongs to another non-predefined unit, emit extern decl only
         if not Is_Local and then not Is_Predef then
            Pir_Emit.Add_Data_Decl (Ctx.E, Tag_Sym, "extern " & Tag_Sym & " = data @AdaTagRec");
            return Tag_Sym;
         end if;

         declare
            Linkage   : constant String := A95_Containers.Sel_Str (Is_Predef, "weak ", "export ");
            TI        : Type_Info := Get_Type_Info (Ctx, Spec_T);
            SI        : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Spec_T);
            Exp_Name  : constant String := Expanded_Ada_Name (Spec_T);
            Ext_U     : Unbounded_String;
            Ext_Sym   : Unbounded_String;
            Exp_Sym   : constant String := Intern_C_String (Ctx, Exp_Name);
            Anc_Chain : Node_Vecs.Vector;
            Cur_Anc   : Node_Id := Spec_T;
            Parent_Sym : Unbounded_String := To_Unbounded_String ("null");
            Anc_Buf   : Unbounded_String;
            VT_Buf    : Unbounded_String;
            Num_Prims : constant Natural := Natural (Node_Vecs.Length (SI.Primitives));
            Depth     : Natural := 0;
         begin
            if SI.Has_Ext_Tag and then Length (SI.Ext_Tag_Str) > 0 then
               Ext_U := SI.Ext_Tag_Str;
            else
               Ext_U := To_Unbounded_String (Exp_Name);
            end if;
            Ext_Sym := To_Unbounded_String (Intern_C_String (Ctx, To_String (Ext_U)));
            -- Collect ancestor chain from Spec_T up to root
            while Node_Valid (Cur_Anc) loop
               Node_Vecs.Append (Anc_Chain, Cur_Anc);
               declare
                  ASI : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Cur_Anc);
                  Par : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (ASI.Parent_Tagged) then
                     Par := Full_Type_Decl (ASI.Parent_Tagged);
                  else
                     -- Fallback: inspect A_Derived_Record_Extension_Definition.C1
                     declare
                        TDef : constant Node_Id := Get_Node (Cur_Anc).C2;
                     begin
                        if Node_Valid (TDef)
                          and then Get_Node (TDef).Type_Kind = A_Derived_Record_Extension_Definition
                        then
                           Par := Full_Type_Decl (Resolve_Type_From_Mark (Get_Node (TDef).C1));
                        end if;
                     end;
                  end if;
                  exit when not Node_Valid (Par) or else Par = Cur_Anc;
                  Cur_Anc := Par;
               end;
            end loop;

            Depth := Natural (Node_Vecs.Length (Anc_Chain)) - 1;

            if Node_Vecs.Length (Anc_Chain) >= 2 then
               Parent_Sym := To_Unbounded_String
                 (Ensure_Tag_Descriptor (Ctx, Node_Vecs.Element (Anc_Chain, 2)));
            end if;

            -- Emit @__ada_anc_<T> = [root_tag, ..., self_tag]
            Anc_Buf := To_Unbounded_String (Linkage & Anc_Sym & " = data align 8 { ");
            for I in reverse 1 .. Natural (Node_Vecs.Length (Anc_Chain)) loop
               if I < Natural (Node_Vecs.Length (Anc_Chain)) then
                  Append (Anc_Buf, ", ");
               end if;
               if Node_Vecs.Element (Anc_Chain, I) = Spec_T then
                  Append (Anc_Buf, "ptr " & Tag_Sym);
               else
                  Append (Anc_Buf, "ptr " & Ensure_Tag_Descriptor (Ctx, Node_Vecs.Element (Anc_Chain, I)));
               end if;
            end loop;
            Append (Anc_Buf, " }");
            Pir_Emit.Add_Data_Decl (Ctx.E, Anc_Sym, To_String (Anc_Buf));

            -- Emit @__ada_vt_<T> = [prim0, prim1, ...]
            VT_Buf := To_Unbounded_String (Linkage & VT_Sym & " = data align 8 { ");
            if Num_Prims = 0 then
               Append (VT_Buf, "ptr null");
            else
               for I in 1 .. Num_Prims loop
                  if I > 1 then
                     Append (VT_Buf, ", ");
                  end if;
                  declare
                     PDecl : constant Node_Id := Node_Vecs.Element (SI.Primitives, I);
                  begin
                     if not Node_Valid (PDecl) or else Get_Node (PDecl).Is_Abstract then
                        Append (VT_Buf, "ptr null");
                     else
                        declare
                           PInfo : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, PDecl);
                           PRec  : constant Node_Rec  := Get_Node (PInfo.Decl_Node);
                        begin
                           if PRec.Is_Implicit_Neq and then Node_Valid (PRec.Sem_Decl) then
                              declare
                                 Eq_Info : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, PRec.Sem_Decl);
                              begin
                                 if Get_Node (Eq_Info.Decl_Node).Is_Abstract then
                                    Append (VT_Buf, "ptr null");
                                 else
                                    if PRec.Unit = Ctx.Cur_Unit then
                                       declare
                                          Ne_Sym  : constant String := To_String (PInfo.Pir_Name);
                                          Ne_Sig  : constant String := Build_Param_Sig
                                            (Ctx        => Ctx,
                                             Decl_Node  => PInfo.Decl_Node,
                                             Needs_SL   => PInfo.Needs_SL,
                                             Ret_Comp   => PInfo.Ret_Composite,
                                             Ret_Type   => PInfo.Ret_Type,
                                             With_Names => True,
                                             Is_C_ABI   => False);
                                          Saved   : Pir_Emit.Func_Buffer;
                                          Call_A  : Unbounded_String;
                                       begin
                                          Ensure_Extern_Subp (Ctx, Eq_Info);
                                          if Eq_Info.Needs_SL then
                                             Call_A := To_Unbounded_String ("%__sl, %arg_0, %arg_1");
                                          else
                                             Call_A := To_Unbounded_String ("%arg_0, %arg_1");
                                          end if;
                                          Pir_Emit.Begin_Func (Ctx.E, Saved, Linkage & "func " & Ne_Sym & Ne_Sig);
                                          declare
                                             ER : constant String := Pir_Emit.Next_Reg (Ctx.E, "eq");
                                             NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "ne");
                                          begin
                                             Pir_Emit.Emit_Inst
                                               (Ctx.E, ER & " = call " & To_String (Eq_Info.Pir_Name)
                                                & "(" & To_String (Call_A) & ")");
                                             Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & ER & ", 1");
                                             Pir_Emit.Emit_Term (Ctx.E, "ret " & NR);
                                          end;
                                          Pir_Emit.End_Func (Ctx.E, Saved);
                                       end;
                                    else
                                       Ensure_Extern_Subp (Ctx, PInfo);
                                    end if;
                                    Append (VT_Buf, "ptr " & To_String (PInfo.Pir_Name));
                                 end if;
                              end;
                           else
                              Ensure_Extern_Subp (Ctx, PInfo);
                              Append (VT_Buf, "ptr " & To_String (PInfo.Pir_Name));
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end if;
            Append (VT_Buf, " }");
            Pir_Emit.Add_Data_Decl (Ctx.E, VT_Sym, To_String (VT_Buf));

            -- Emit @__ada_tag_<T> matching @AdaTagRec (14 fields):
            -- { external_tag, expanded_name, parent_tag, depth, num_prims, type_size,
            --   ancestors, vtable, stream_write, stream_read, stream_output, stream_input,
            --   deep_adjust, deep_finalize }
            declare
               Is_Abs            : constant Boolean := Is_Abstract_Type (Spec_T);
               Is_Lim            : constant Boolean := Is_Limited (Spec_T);
               Need_Stream_Thunk : Boolean := False;

               function Stream_Slot_Sym (AK : Attribute_Kinds; Kind_Str : String) return String is
                  Has_Ovr   : Boolean := False;
                  Has_SL_Op : Boolean := False;

                  procedure Check_Op (Sub : Node_Id; Counts_As_Ovr : Boolean := True) is
                  begin
                     if Node_Valid (Sub) then
                        if Counts_As_Ovr then
                           Has_Ovr := True;
                        end if;
                        if Resolve_Or_Register_Subp (Ctx, Sub).Needs_SL then
                           Has_SL_Op := True;
                        end if;
                     end if;
                  end Check_Op;
               begin
                  if Is_Abs then
                     return "null";
                  end if;
                  if Ctx.Sem /= null then
                     for AI in 1 .. Natural (Node_Vecs.Length (Anc_Chain)) loop
                        declare
                           Anc : constant Node_Id := Node_Vecs.Element (Anc_Chain, AI);
                        begin
                           if Has_Sem (Anc) then
                              declare
                                 ASI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Anc);
                              begin
                                 case AK is
                                    when A_Write_Attribute =>
                                       Check_Op (ASI.Stream_Write);
                                    when A_Read_Attribute =>
                                       Check_Op (ASI.Stream_Read);
                                    when An_Output_Attribute =>
                                       Check_Op (ASI.Stream_Output);
                                       Check_Op (ASI.Stream_Write);
                                    when An_Input_Attribute =>
                                       Check_Op (ASI.Stream_Input);
                                       if not Node_Valid (ASI.Stream_Input) then
                                          Check_Op (ASI.Stream_Read, Counts_As_Ovr => False);
                                       end if;
                                    when others =>
                                       null;
                                 end case;
                              end;
                           end if;
                        end;
                     end loop;
                  end if;
                  if Has_SL_Op then
                     return "null";
                  end if;
                  if Is_Lim and then not Has_Ovr then
                     return "null";
                  end if;
                  Need_Stream_Thunk := True;
                  return Tag_Stream_Thunk_Sym (Ctx, Spec_T, Kind_Str);
               end Stream_Slot_Sym;

               Stw_Sym  : constant String := Stream_Slot_Sym (A_Write_Attribute, "stw");
               Str_Sym  : constant String := Stream_Slot_Sym (A_Read_Attribute, "str");
               Sto_Sym  : constant String := Stream_Slot_Sym (An_Output_Attribute, "sto");
               Sti_Sym  : constant String := Stream_Slot_Sym (An_Input_Attribute, "sti");
               Has_Ctrl : constant Boolean :=
                 not Is_Abs
                 and then not Node_Valid (Find_Enclosing_Subp (Spec_T))
                 and then Type_Has_Controlled_Parts (Ctx, Spec_T);
               Cadj_Sym : Unbounded_String := To_Unbounded_String ("null");
               Cfin_Sym : Unbounded_String := To_Unbounded_String ("null");
            begin
               if Has_Ctrl and then not Is_Lim then
                  Cadj_Sym := To_Unbounded_String (Tag_Ctrl_Thunk_Sym (Ctx, Spec_T, "cadj"));
               end if;
               if Has_Ctrl then
                  Cfin_Sym := To_Unbounded_String (Tag_Ctrl_Thunk_Sym (Ctx, Spec_T, "cfin"));
               end if;
               if Need_Stream_Thunk and then not Node_Sets.Contains (Ctx.Emitted_Stream_Thunks, Spec_T) then
                  Asis.Store.Node_Vecs.Append (Ctx.Pending_Stream_Thunks, Spec_T);
               end if;
               if Has_Ctrl and then not Node_Sets.Contains (Ctx.Emitted_Ctrl_Thunks, Spec_T) then
                  Asis.Store.Node_Vecs.Append (Ctx.Pending_Ctrl_Thunks, Spec_T);
               end if;

               Pir_Emit.Add_Data_Decl
                 (Ctx.E, Tag_Sym,
                  Linkage & Tag_Sym & " = data align 8 { "
                  & "ptr " & To_String (Ext_Sym) & ", "
                  & "ptr " & Exp_Sym & ", "
                  & "ptr " & To_String (Parent_Sym) & ", "
                  & "ptr " & Anc_Sym & ", "
                  & "i32 " & Pir_Emit.Img (Depth) & ", "
                  & "i32 " & Pir_Emit.Img (Num_Prims) & ", "
                  & "i64 " & Pir_Emit.Img (Natural'Max (Ctx.Ptr_Bytes, TI.Byte_Size)) & ", "
                  & "ptr " & VT_Sym & ", "
                  & "ptr " & Stw_Sym & ", "
                  & "ptr " & Str_Sym & ", "
                  & "ptr " & Sto_Sym & ", "
                  & "ptr " & Sti_Sym & ", "
                  & "ptr " & To_String (Cadj_Sym) & ", "
                  & "ptr " & To_String (Cfin_Sym) & " }");
            end;

            TI.Tag_Sym    := To_Unbounded_String (Tag_Sym);
            TI.Vtable_Sym := To_Unbounded_String (VT_Sym);
            TI.Num_Prims  := Num_Prims;
            Type_Maps.Include (Ctx.Types, Spec_T, TI);

            return Tag_Sym;
         end;
      end;
   end Ensure_Tag_Descriptor;

   -- =========================================================================
   -- Exception Tags & String Literal Interning
   -- =========================================================================

   function Predef_Exc_Tag (Ctx : Context; Sym : String) return String is
   begin
      Pir_Emit.Add_Data_Decl (Ctx.E, Sym, "extern " & Sym & " = data [1 x i8]");
      return Sym;
   end Predef_Exc_Tag;

   function Constraint_Error_Tag (Ctx : Context) return String is
   begin
      return Predef_Exc_Tag (Ctx, "@__ada_exc_constraint_error");
   end Constraint_Error_Tag;

   function Program_Error_Tag (Ctx : Context) return String is
   begin
      return Predef_Exc_Tag (Ctx, "@__ada_exc_program_error");
   end Program_Error_Tag;

   function Storage_Error_Tag (Ctx : Context) return String is
   begin
      return Predef_Exc_Tag (Ctx, "@__ada_exc_storage_error");
   end Storage_Error_Tag;

   function Tasking_Error_Tag (Ctx : Context) return String is
   begin
      return Predef_Exc_Tag (Ctx, "@__ada_exc_tasking_error");
   end Tasking_Error_Tag;

   function Get_Exc_Tag (Ctx : Context; Exc_Decl : Node_Id) return String is
      Target : Node_Id := Exc_Decl;
   begin
      if not Node_Valid (Target) then
         return Program_Error_Tag (Ctx);
      end if;

      -- Keep distinct defining names for multi-id `E1, E2 : exception;`,
      -- while canonicalizing single-id exception declarations to First_Def_Name
      -- and renaming defining names to their renaming declaration.
      if Get_Node (Target).Elem_Kind = A_Defining_Name then
         declare
            Par : constant Node_Id := Get_Node (Target).Parent;
         begin
            if Node_Valid (Par)
              and then Get_Node (Par).Elem_Kind = A_Declaration
              and then Get_Node (Par).Decl_Kind /= An_Exception_Declaration
            then
               Target := Par;
            end if;
         end;
      elsif Get_Node (Target).Elem_Kind = A_Declaration
        and then Get_Node (Target).Decl_Kind = An_Exception_Declaration
      then
         declare
            DN : constant Node_Id := First_Def_Name (Target);
         begin
            if Node_Valid (DN) then
               Target := DN;
            end if;
         end;
      end if;

      -- Follow exception renaming chain
      while Node_Valid (Target)
        and then Get_Node (Target).Elem_Kind = A_Declaration
        and then Get_Node (Target).Decl_Kind = An_Exception_Renaming_Declaration
      loop
         declare
            Ren : constant Node_Id := Get_Node (Target).C2;
            Def : Node_Id := Nil_Node_Id;
         begin
            exit when not Node_Valid (Ren);
            if Node_Valid (Get_Node (Ren).Sem_Def) then
               Def := Get_Node (Ren).Sem_Def;
            elsif Get_Node (Ren).Expr_Kind = A_Selected_Component
              and then Node_Valid (Get_Node (Ren).C2)
              and then Node_Valid (Get_Node (Get_Node (Ren).C2).Sem_Def)
            then
               Def := Get_Node (Get_Node (Ren).C2).Sem_Def;
            else
               exit;
            end if;
            declare
               Par : constant Node_Id := Get_Node (Def).Parent;
            begin
               if Node_Valid (Par)
                 and then Get_Node (Par).Elem_Kind = A_Declaration
                 and then Get_Node (Par).Decl_Kind = An_Exception_Declaration
               then
                  Target := Def;
               else
                  Target := Decl_Of_Def_Name (Def);
               end if;
            end;
         end;
      end loop;

      if Node_Str_Maps.Contains (Ctx.Exc_Tags, Target) then
         return To_String (Node_Str_Maps.Element (Ctx.Exc_Tags, Target));
      end if;

      -- Check predefined Standard & RTL exceptions
      if Ctx.Sem /= null then
         declare
            Std    : Std_Env renames Ctx.Sem.Std;
            Decl_N : Node_Id := Target;
         begin
            if Get_Node (Target).Elem_Kind = A_Defining_Name then
               Decl_N := Get_Node (Target).Parent;
            end if;
            if Target = Std.Constraint_Error or else Decl_N = Std.Constraint_Error
              or else Target = Std.Numeric_Error or else Decl_N = Std.Numeric_Error
            then
               return Constraint_Error_Tag (Ctx);
            elsif Target = Std.Program_Error or else Decl_N = Std.Program_Error then
               return Program_Error_Tag (Ctx);
            elsif Target = Std.Storage_Error or else Decl_N = Std.Storage_Error then
               return Storage_Error_Tag (Ctx);
            elsif Target = Std.Tasking_Error or else Decl_N = Std.Tasking_Error then
               return Tasking_Error_Tag (Ctx);
            end if;
         end;
      end if;

      -- Check well-known predefined RTL exceptions by expanded name
      declare
         Full_U : constant String := Expanded_Ada_Name (Target);
         Pre_Sym : Unbounded_String;
      begin
         if Full_U = "STANDARD.CONSTRAINT_ERROR" or else Full_U = "STANDARD.NUMERIC_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_constraint_error");
         elsif Full_U = "STANDARD.PROGRAM_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_program_error");
         elsif Full_U = "STANDARD.STORAGE_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_storage_error");
         elsif Full_U = "STANDARD.TASKING_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_tasking_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.STATUS_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_status_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.MODE_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_mode_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.NAME_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_name_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.USE_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_use_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.DEVICE_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_device_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.END_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_end_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.DATA_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_data_error");
         elsif Full_U = "ADA.IO_EXCEPTIONS.LAYOUT_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_layout_error");
         elsif Full_U = "ADA.CALENDAR.TIME_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_time_error");
         elsif Full_U = "ADA.TAGS.TAG_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_tag_error");
         elsif Full_U = "ADA.NUMERICS.ARGUMENT_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_argument_error");
         elsif Full_U = "ADA.STRINGS.INDEX_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_index_error");
         elsif Full_U = "ADA.STRINGS.LENGTH_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_length_error");
         elsif Full_U = "ADA.STRINGS.PATTERN_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_pattern_error");
         elsif Full_U = "ADA.STRINGS.TRANSLATION_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_translation_error");
         elsif Full_U = "INTERFACES.C.TERMINATOR_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_terminator_error");
         elsif Full_U = "INTERFACES.C.STRINGS.DEREFERENCE_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_dereference_error");
         elsif Full_U = "INTERFACES.C.POINTERS.POINTER_ERROR" then
            Pre_Sym := To_Unbounded_String ("@__ada_exc_pointer_error");
         end if;

         if Length (Pre_Sym) > 0 then
            declare
               PS : constant String := To_String (Pre_Sym);
            begin
               Pir_Emit.Add_Data_Decl (Ctx.E, PS, "extern " & PS & " = data [1 x i8]");
               Node_Str_Maps.Include (Ctx.Exc_Tags, Target, Pre_Sym);
               return PS;
            end;
         end if;

         -- User-defined exception
         declare
            Sym : constant String := Mangle_Name (Ctx, Target, "exc");
            TU  : Unit_Id := Get_Node (Target).Unit;
         begin
            if not Unit_Valid (TU) and then Node_Valid (Get_Node (Target).Parent) then
               TU := Get_Node (Get_Node (Target).Parent).Unit;
            end if;
            declare
               Is_Predef : constant Boolean :=
                 Unit_Valid (TU)
                 and then (Get_Unit (TU).Origin = A_Predefined_Unit
                           or else A95_Lib.Is_Predefined_Unit
                                     (To_Lower (To_String (Get_Unit (TU).Full_Name))));
               Is_Local : constant Boolean := (not Unit_Valid (TU)) or else (TU = Ctx.Cur_Unit);
            begin
               if Is_Predef then
                  Pir_Emit.Add_Data_Decl
                    (Ctx.E, Sym,
                     "weak " & Sym & " = data align 1 { """
                     & Pir_Emit.Escape_Pir_String (Full_U) & """, 0 }");
               elsif Is_Local then
                  Pir_Emit.Add_Data_Decl
                    (Ctx.E, Sym,
                     "export " & Sym & " = data align 1 { """
                     & Pir_Emit.Escape_Pir_String (Full_U) & """, 0 }");
               else
                  Pir_Emit.Add_Data_Decl
                    (Ctx.E, Sym, "extern " & Sym & " = data [1 x i8]");
               end if;
               Node_Str_Maps.Include (Ctx.Exc_Tags, Target, To_Unbounded_String (Sym));
               return Sym;
            end;
         end;
      end;
   end Get_Exc_Tag;

   function Intern_C_String (Ctx : Context; S : String) return String is
   begin
      if Str_Str_Maps.Contains (Ctx.Str_Literals, S) then
         return To_String (Str_Str_Maps.Element (Ctx.Str_Literals, S));
      end if;
      declare
         Id  : constant Natural := Pir_Emit.Next_Sym_Id (Ctx.E);
         Sym : constant String := "@__ada_str_" & Pir_Emit.Img (Id);
      begin
         Pir_Emit.Add_Data_Decl
           (Ctx.E, Sym,
            Sym & " = data align 1 { """ & Pir_Emit.Escape_Pir_String (S) & """, 0 }");
         Str_Str_Maps.Include (Ctx.Str_Literals, S, To_Unbounded_String (Sym));
         return Sym;
      end;
   end Intern_C_String;

   -- =========================================================================
   -- Runtime Extern Declarations
   -- =========================================================================

   procedure Ensure_Runtime_Externs (Ctx : Context) is
      procedure Ext_F (Name : String; Decl : String) is
      begin
         Pir_Emit.Add_Extern_Func (Ctx.E, Name, Decl);
      end Ext_F;

      procedure Ext_Exc (Name : String) is
      begin
         Pir_Emit.Add_Data_Decl (Ctx.E, Name, "extern " & Name & " = data [1 x i8]");
      end Ext_Exc;
   begin
      -- Predefined exception tags (runtime/ada95_rt_pir.pir)
      Ext_Exc ("@__ada_exc_constraint_error");
      Ext_Exc ("@__ada_exc_numeric_error");
      Ext_Exc ("@__ada_exc_program_error");
      Ext_Exc ("@__ada_exc_storage_error");
      Ext_Exc ("@__ada_exc_tasking_error");
      Ext_Exc ("@__ada_exc_status_error");
      Ext_Exc ("@__ada_exc_mode_error");
      Ext_Exc ("@__ada_exc_name_error");
      Ext_Exc ("@__ada_exc_use_error");
      Ext_Exc ("@__ada_exc_device_error");
      Ext_Exc ("@__ada_exc_end_error");
      Ext_Exc ("@__ada_exc_data_error");
      Ext_Exc ("@__ada_exc_layout_error");
      Ext_Exc ("@__ada_exc_time_error");
      Ext_Exc ("@__ada_exc_tag_error");
      Ext_Exc ("@__ada_exc_argument_error");
      Ext_Exc ("@__ada_exc_index_error");
      Ext_Exc ("@__ada_exc_length_error");
      Ext_Exc ("@__ada_exc_pattern_error");
      Ext_Exc ("@__ada_exc_translation_error");
      Ext_Exc ("@__ada_exc_terminator_error");
      Ext_Exc ("@__ada_exc_dereference_error");
      Ext_Exc ("@__ada_exc_pointer_error");
      Pir_Emit.Add_Data_Decl (Ctx.E, "@__ada_exc_abort", "extern @__ada_exc_abort = data [19 x i8]");
      Pir_Emit.Add_Global_Decl (Ctx.E, "@__ada_atc_active", "extern @__ada_atc_active = global i32");

      -- Exceptions, Unwind & Tags (runtime/ada95_rt_pir.pir)
      Ext_F ("@__pir_rt_early_init",     "extern func @__pir_rt_early_init() -> void cc ""c""");
      Ext_F ("@__ada_set_cmd_args",      "extern func @__ada_set_cmd_args(%argc: i32, %argv: ptr) -> void cc ""c""");
      Ext_F ("@__ada_raise",             "extern func @__ada_raise(%id: ptr) -> void cc ""c"" noreturn");
      Ext_F ("@__ada_raise_msg",         "extern func @__ada_raise_msg(%id: ptr, %msg: ptr, %len: i32) -> void cc ""c"" noreturn");
      Ext_F ("@__ada_reraise_occ",       "extern func @__ada_reraise_occ(%occ: ptr) -> void cc ""c"" noreturn");
      Ext_F ("@__ada_occ_id",            "extern func @__ada_occ_id(%occ: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_occ_msg_ptr",       "extern func @__ada_occ_msg_ptr(%occ: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_occ_msg_len",       "extern func @__ada_occ_msg_len(%occ: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_unhandled_exception", "extern func @__ada_unhandled_exception(%exn: ptr) -> void cc ""c"" noreturn");

      Ext_F ("@__ada_tag_is_descendant", "extern func @__ada_tag_is_descendant(%obj_tag: ptr, %target_tag: ptr) -> i8 cc ""c""");
      Ext_F ("@__ada_tag_size",          "extern func @__ada_tag_size(%tag: ptr) -> i64 cc ""c""");
      Ext_F ("@__ada_tag_vtable",        "extern func @__ada_tag_vtable(%tag: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_tag_expanded_name", "extern func @__ada_tag_expanded_name(%tag: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_tag_external_tag",  "extern func @__ada_tag_external_tag(%tag: ptr) -> ptr cc ""c""");

      -- Standard C library helpers (size_t matches target pointer width)
      declare
         Size_T : Unbounded_String;
      begin
         if Ctx.Ptr_Bytes = 2 then
            Size_T := To_Unbounded_String ("i16");
         elsif Ctx.Ptr_Bytes = 4 then
            Size_T := To_Unbounded_String ("i32");
         else
            Size_T := To_Unbounded_String ("i64");
         end if;
         Ext_F ("@memset", "extern func @memset(%dst: ptr, %c: i32, %n: " & To_String (Size_T) & ") -> ptr cc ""c""");
      end;

      -- Elementary math & float rounding (runtime/ada95_rt_pir.pir)
      Ext_F ("@__ada_f64_sin",   "extern func @__ada_f64_sin(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_cos",   "extern func @__ada_f64_cos(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_tan",   "extern func @__ada_f64_tan(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_asin",  "extern func @__ada_f64_asin(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_acos",  "extern func @__ada_f64_acos(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_atan",  "extern func @__ada_f64_atan(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_atan2", "extern func @__ada_f64_atan2(%y: f64, %x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_sinh",  "extern func @__ada_f64_sinh(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_cosh",  "extern func @__ada_f64_cosh(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_tanh",  "extern func @__ada_f64_tanh(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_exp",   "extern func @__ada_f64_exp(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_log",   "extern func @__ada_f64_log(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_sqrt",  "extern func @__ada_f64_sqrt(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_pow",   "extern func @__ada_f64_pow(%x: f64, %y: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_floor", "extern func @__ada_f64_floor(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_ceil",  "extern func @__ada_f64_ceil(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_trunc", "extern func @__ada_f64_trunc(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_round", "extern func @__ada_f64_round(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_rint",         "extern func @__ada_f64_rint(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_remainder",    "extern func @__ada_f64_remainder(%x: f64, %y: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_nextafter",    "extern func @__ada_f64_nextafter(%x: f64, %y: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_copysign",     "extern func @__ada_f64_copysign(%x: f64, %y: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_frexp_exp",    "extern func @__ada_f64_frexp_exp(%x: f64) -> i32 cc ""c""");
      Ext_F ("@__ada_f64_frexp_frac",   "extern func @__ada_f64_frexp_frac(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_ldexp",        "extern func @__ada_f64_ldexp(%x: f64, %e: i32) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_leading_part", "extern func @__ada_f64_leading_part(%x: f64, %d: i32) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_asinh",        "extern func @__ada_f64_asinh(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_acosh",        "extern func @__ada_f64_acosh(%x: f64) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_atanh",        "extern func @__ada_f64_atanh(%x: f64) -> f64 cc ""c""");

      -- Core runtime (runtime/ada95_rt_core.ads)
      Ext_F ("@__ada_alloc",               "extern func @__ada_alloc(%bytes: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_alloc_aligned",       "extern func @__ada_alloc_aligned(%bytes: i64, %align: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_free",                "extern func @__ada_free(%p: ptr) -> void cc ""c""");
      Ext_F ("@__ada_ss_mark",             "extern func @__ada_ss_mark() -> ptr cc ""c""");
      Ext_F ("@__ada_ss_alloc",            "extern func @__ada_ss_alloc(%bytes: i64, %align: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_ss_release",          "extern func @__ada_ss_release(%mark: ptr) -> void cc ""c""");
      Ext_F ("@__ada_cstr_len",            "extern func @__ada_cstr_len(%s: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_cstr_nlen",           "extern func @__ada_cstr_nlen(%s: ptr, %max: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_img_i64",             "extern func @__ada_img_i64(%val: i64, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_img_u64",             "extern func @__ada_img_u64(%val: i64, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_img_f64",             "extern func @__ada_img_f64(%val: f64, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_img_char",            "extern func @__ada_img_char(%c: i32, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_val_i64",             "extern func @__ada_val_i64(%p: ptr, %len: i32) -> i64 cc ""c""");
      Ext_F ("@__ada_val_f64",             "extern func @__ada_val_f64(%p: ptr, %len: i32) -> f64 cc ""c""");
      Ext_F ("@__ada_val_enum",            "extern func @__ada_val_enum(%p: ptr, %len: i32, %tbl: ptr, %cnt: i32) -> i32 cc ""c""");
      Ext_F ("@__ada_ipow_i64",            "extern func @__ada_ipow_i64(%base: i64, %exp: i32, %checked: i32) -> i64 cc ""c""");
      Ext_F ("@__ada_fpow_f64",            "extern func @__ada_fpow_f64(%base: f64, %exp: i32) -> f64 cc ""c""");
      Ext_F ("@__ada_f64_to_i64_round",    "extern func @__ada_f64_to_i64_round(%x: f64, %lo: i64, %hi: i64, %chk: i32) -> i64 cc ""c""");
      Ext_F ("@__ada_clock_ns",            "extern func @__ada_clock_ns() -> i64 cc ""c""");
      Ext_F ("@__ada_mono_clock_ns",       "extern func @__ada_mono_clock_ns() -> i64 cc ""c""");
      Ext_F ("@__ada_cal_time_of",         "extern func @__ada_cal_time_of(%y: i32, %m: i32, %d: i32, %s: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_cal_split",           "extern func @__ada_cal_split(%dt: i64, %yo: ptr, %mo: ptr, %do: ptr, %so: ptr) -> void cc ""c""");
      Ext_F ("@__ada_fin_enter",           "extern func @__ada_fin_enter() -> ptr cc ""c""");
      Ext_F ("@__ada_fin_register",        "extern func @__ada_fin_register(%mark: ptr, %obj: ptr, %fn: ptr) -> void cc ""c""");
      Ext_F ("@__ada_fin_leave",           "extern func @__ada_fin_leave(%mark: ptr) -> void cc ""c""");
      Ext_F ("@__ada_tag_register",        "extern func @__ada_tag_register(%tag: ptr) -> void cc ""c""");
      Ext_F ("@__ada_tag_lookup_external", "extern func @__ada_tag_lookup_external(%p: ptr, %len: i32) -> ptr cc ""c""");
      Ext_F ("@__ada_cmd_arg_count",       "extern func @__ada_cmd_arg_count() -> i32 cc ""c""");
      Ext_F ("@__ada_cmd_arg_ptr",         "extern func @__ada_cmd_arg_ptr(%idx: i32) -> ptr cc ""c""");
      Ext_F ("@__ada_cmd_set_exit_status", "extern func @__ada_cmd_set_exit_status(%code: i32) -> void cc ""c""");
      Ext_F ("@__ada_cmd_get_exit_status", "extern func @__ada_cmd_get_exit_status() -> i32 cc ""c""");
      Ext_F ("@__ada_val_char",            "extern func @__ada_val_char(%ptr: ptr, %len: i32) -> i32 cc ""c""");
      Ext_F ("@__ada_img_f64_prec",        "extern func @__ada_img_f64_prec(%val: f64, %digs: i32, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_img_fixed",           "extern func @__ada_img_fixed(%val: f64, %aft: i32, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_mpow_u64",            "extern func @__ada_mpow_u64(%base: i64, %exp: i32, %modulus: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_fin_unregister",      "extern func @__ada_fin_unregister(%obj: ptr) -> void cc ""c""");
      Ext_F ("@__ada_exc_info",            "extern func @__ada_exc_info(%occ: ptr, %buf: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_exc_info_ss",         "extern func @__ada_exc_info_ss(%occ: ptr, %out_len: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_rand_reset",          "extern func @__ada_rand_reset(%gen: ptr, %seed: i32, %has_seed: i32) -> void cc ""c""");
      Ext_F ("@__ada_rand_next_f64",       "extern func @__ada_rand_next_f64(%gen: ptr) -> f64 cc ""c""");
      Ext_F ("@__ada_rand_next_u64",       "extern func @__ada_rand_next_u64(%gen: ptr) -> i64 cc ""c""");

      -- I/O runtime (runtime/ada95_rt_io.ads)
      Ext_F ("@__ada_tio_put_char",  "extern func @__ada_tio_put_char(%f: i64, %c: i32) -> void cc ""c""");
      Ext_F ("@__ada_wtio_put_char", "extern func @__ada_wtio_put_char(%f: i64, %c: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_put_str",   "extern func @__ada_tio_put_str(%f: i64, %buf: ptr, %len: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_put_line",  "extern func @__ada_tio_put_line(%f: i64, %buf: ptr, %len: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_new_line",  "extern func @__ada_tio_new_line(%f: i64, %sp: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_flush",     "extern func @__ada_tio_flush(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_get_char",  "extern func @__ada_tio_get_char(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_wtio_get_char", "extern func @__ada_wtio_get_char(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_get_line",  "extern func @__ada_tio_get_line(%f: i64, %buf: ptr, %max: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_skip_line", "extern func @__ada_tio_skip_line(%f: i64, %sp: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_eol",       "extern func @__ada_tio_eol(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_end_of_page", "extern func @__ada_tio_end_of_page(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_eof",       "extern func @__ada_tio_eof(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_new_page",  "extern func @__ada_tio_new_page(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_skip_page", "extern func @__ada_tio_skip_page(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_look_ahead", "extern func @__ada_tio_look_ahead(%f: i64, %eol: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_get_immediate", "extern func @__ada_tio_get_immediate(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_get_immediate_avail", "extern func @__ada_tio_get_immediate_avail(%f: i64, %avail: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_put_int",   "extern func @__ada_tio_put_int(%f: i64, %v: i64, %w: i32, %b: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_put_uint",  "extern func @__ada_tio_put_uint(%f: i64, %v: i64, %w: i32, %b: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_put_float", "extern func @__ada_tio_put_float(%f: i64, %v: f64, %fore: i32, %aft: i32, %exp: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_get_int",   "extern func @__ada_tio_get_int(%f: i64, %w: i32) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_get_float", "extern func @__ada_tio_get_float(%f: i64, %w: i32) -> f64 cc ""c""");
      Ext_F ("@__ada_tio_create",    "extern func @__ada_tio_create(%mode: i32, %nm: ptr, %nl: i32) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_open",      "extern func @__ada_tio_open(%mode: i32, %nm: ptr, %nl: i32) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_close",     "extern func @__ada_tio_close(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_delete",    "extern func @__ada_tio_delete(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_reset",     "extern func @__ada_tio_reset(%f: i64, %mode: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_is_open",   "extern func @__ada_tio_is_open(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_mode",      "extern func @__ada_tio_mode(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_tio_std_in",    "extern func @__ada_tio_std_in() -> i64 cc ""c""");
      Ext_F ("@__ada_tio_std_out",   "extern func @__ada_tio_std_out() -> i64 cc ""c""");
      Ext_F ("@__ada_tio_std_err",   "extern func @__ada_tio_std_err() -> i64 cc ""c""");
      Ext_F ("@__ada_tio_cur_in",    "extern func @__ada_tio_cur_in() -> i64 cc ""c""");
      Ext_F ("@__ada_tio_cur_out",   "extern func @__ada_tio_cur_out() -> i64 cc ""c""");
      Ext_F ("@__ada_tio_cur_err",   "extern func @__ada_tio_cur_err() -> i64 cc ""c""");
      Ext_F ("@__ada_tio_std_in_acc",  "extern func @__ada_tio_std_in_acc() -> ptr cc ""c""");
      Ext_F ("@__ada_tio_std_out_acc", "extern func @__ada_tio_std_out_acc() -> ptr cc ""c""");
      Ext_F ("@__ada_tio_std_err_acc", "extern func @__ada_tio_std_err_acc() -> ptr cc ""c""");
      Ext_F ("@__ada_tio_cur_in_acc",  "extern func @__ada_tio_cur_in_acc() -> ptr cc ""c""");
      Ext_F ("@__ada_tio_cur_out_acc", "extern func @__ada_tio_cur_out_acc() -> ptr cc ""c""");
      Ext_F ("@__ada_tio_cur_err_acc", "extern func @__ada_tio_cur_err_acc() -> ptr cc ""c""");
      Ext_F ("@__ada_tio_set_in",    "extern func @__ada_tio_set_in(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_set_out",   "extern func @__ada_tio_set_out(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_set_err",   "extern func @__ada_tio_set_err(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_io_check_not_open", "extern func @__ada_io_check_not_open(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_set_line_length", "extern func @__ada_tio_set_line_length(%f: i64, %to: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_set_page_length", "extern func @__ada_tio_set_page_length(%f: i64, %to: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_line_length",     "extern func @__ada_tio_line_length(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_page_length",     "extern func @__ada_tio_page_length(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_set_col",       "extern func @__ada_tio_set_col(%f: i64, %to: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_set_line",      "extern func @__ada_tio_set_line(%f: i64, %to: i64) -> void cc ""c""");
      Ext_F ("@__ada_tio_col",           "extern func @__ada_tio_col(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_line",          "extern func @__ada_tio_line(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_page",          "extern func @__ada_tio_page(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_name",          "extern func @__ada_tio_name(%f: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_tio_form",          "extern func @__ada_tio_form(%f: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_tio_put_int_str",   "extern func @__ada_tio_put_int_str(%buf: ptr, %len: i32, %val: i64, %base: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_put_uint_str",  "extern func @__ada_tio_put_uint_str(%buf: ptr, %len: i32, %val: i64, %base: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_put_float_str", "extern func @__ada_tio_put_float_str(%buf: ptr, %len: i32, %val: f64, %aft: i32, %exp: i32) -> void cc ""c""");
      Ext_F ("@__ada_tio_get_int_str",   "extern func @__ada_tio_get_int_str(%buf: ptr, %len: i32, %last_out: ptr) -> i64 cc ""c""");
      Ext_F ("@__ada_tio_get_float_str", "extern func @__ada_tio_get_float_str(%buf: ptr, %len: i32, %last_out: ptr) -> f64 cc ""c""");

      Ext_F ("@__ada_seq_create",    "extern func @__ada_seq_create(%cur: i64, %mode: i32, %nm: ptr, %nl: i32, %esz: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_seq_open",      "extern func @__ada_seq_open(%cur: i64, %mode: i32, %nm: ptr, %nl: i32, %esz: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_dir_create",    "extern func @__ada_dir_create(%cur: i64, %mode: i32, %nm: ptr, %nl: i32, %esz: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_dir_open",      "extern func @__ada_dir_open(%cur: i64, %mode: i32, %nm: ptr, %nl: i32, %esz: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_bio_close",     "extern func @__ada_bio_close(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_bio_delete",    "extern func @__ada_bio_delete(%f: i64) -> void cc ""c""");
      Ext_F ("@__ada_bio_read",      "extern func @__ada_bio_read(%f: i64, %dst: ptr, %esz: i64, %idx: i64) -> void cc ""c""");
      Ext_F ("@__ada_bio_write",     "extern func @__ada_bio_write(%f: i64, %src: ptr, %esz: i64, %idx: i64) -> void cc ""c""");
      Ext_F ("@__ada_bio_eof",       "extern func @__ada_bio_eof(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_bio_size",      "extern func @__ada_bio_size(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_bio_index",     "extern func @__ada_bio_index(%f: i64) -> i64 cc ""c""");
      Ext_F ("@__ada_bio_set_index", "extern func @__ada_bio_set_index(%f: i64, %idx: i64) -> void cc ""c""");
      Ext_F ("@__ada_bio_is_open",   "extern func @__ada_bio_is_open(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_bio_reset",     "extern func @__ada_bio_reset(%f: i64, %mode: i32) -> void cc ""c""");
      Ext_F ("@__ada_bio_mode",      "extern func @__ada_bio_mode(%f: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_bio_name",      "extern func @__ada_bio_name(%f: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_bio_form",      "extern func @__ada_bio_form(%f: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_sio_set_mode",  "extern func @__ada_sio_set_mode(%f: i64, %mode: i32) -> void cc ""c""");

      -- Concurrency runtime (runtime/ada95_rt_conc.ads)
      Ext_F ("@__ada_master_env",           "extern func @__ada_master_env() -> ptr cc ""c""");
      Ext_F ("@__ada_master_enter",         "extern func @__ada_master_enter() -> ptr cc ""c""");
      Ext_F ("@__ada_master_activate",      "extern func @__ada_master_activate(%m: ptr) -> void cc ""c""");
      Ext_F ("@__ada_master_leave",         "extern func @__ada_master_leave(%m: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_create",          "extern func @__ada_task_create(%m: ptr, %fn: ptr, %env: ptr, %ne: i32) -> ptr cc ""c""");
      Ext_F ("@__ada_task_create_ex",       "extern func @__ada_task_create_ex(%m: ptr, %fn: ptr, %env: ptr, %disc: ptr, %ne: i32) -> ptr cc ""c""");
      Ext_F ("@__ada_task_disc",            "extern func @__ada_task_disc(%t: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_task_activate",        "extern func @__ada_task_activate(%t: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_activated",       "extern func @__ada_task_activated(%self: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_completed",       "extern func @__ada_task_completed(%self: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_body_completed",  "extern func @__ada_task_body_completed(%self: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_set_elab_flag",   "extern func @__ada_task_set_elab_flag(%t: ptr, %f: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_abort",           "extern func @__ada_task_abort(%t: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_self",            "extern func @__ada_task_self() -> ptr cc ""c""");
      Ext_F ("@__ada_task_callable",        "extern func @__ada_task_callable(%t: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_task_terminated",      "extern func @__ada_task_terminated(%t: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_task_current_id",      "extern func @__ada_task_current_id() -> ptr cc ""c""");
      Ext_F ("@__ada_task_id_terminated",   "extern func @__ada_task_id_terminated(%t: ptr) -> i8 cc ""c""");
      Ext_F ("@__ada_task_id_callable",     "extern func @__ada_task_id_callable(%t: ptr) -> i8 cc ""c""");
      Ext_F ("@__ada_task_id_abort",        "extern func @__ada_task_id_abort(%t: ptr) -> void cc ""c""");
      Ext_F ("@__ada_task_id_image",        "extern func @__ada_task_id_image(%t: ptr, %out_len: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_entry_count",          "extern func @__ada_entry_count(%t: ptr, %idx: i32) -> i32 cc ""c""");
      Ext_F ("@__ada_delay_rel",            "extern func @__ada_delay_rel(%ns: i64) -> void cc ""c""");
      Ext_F ("@__ada_delay_until_wall",     "extern func @__ada_delay_until_wall(%ns: i64) -> void cc ""c""");
      Ext_F ("@__ada_delay_until_mono",     "extern func @__ada_delay_until_mono(%ns: i64) -> void cc ""c""");
      Ext_F ("@__ada_entry_call",           "extern func @__ada_entry_call(%t: ptr, %idx: i32, %pkt: ptr) -> void cc ""c""");
      Ext_F ("@__ada_entry_call_cond",      "extern func @__ada_entry_call_cond(%t: ptr, %idx: i32, %pkt: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_entry_call_timed",     "extern func @__ada_entry_call_timed(%t: ptr, %idx: i32, %pkt: ptr, %ns: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_accept_begin",         "extern func @__ada_accept_begin(%self: ptr, %idx: i32, %pout: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_accept_end",           "extern func @__ada_accept_end(%self: ptr, %call: ptr, %exc: ptr) -> void cc ""c""");
      Ext_F ("@__ada_select_wait",          "extern func @__ada_select_wait(%self: ptr, %n: i32, %k: ptr, %idx: ptr, %del: ptr, %he: i32, %po: ptr, %co: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_prot_create",          "extern func @__ada_prot_create(%obj: ptr, %ne: i32, %bt: ptr, %et: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_prot_fin_obj",         "extern func @__ada_prot_fin_obj(%obj: ptr) -> void cc ""c""");
      Ext_F ("@__ada_prot_lock",            "extern func @__ada_prot_lock(%hdr: ptr) -> void cc ""c""");
      Ext_F ("@__ada_prot_unlock",          "extern func @__ada_prot_unlock(%hdr: ptr) -> void cc ""c""");
      Ext_F ("@__ada_prot_unlock_service",  "extern func @__ada_prot_unlock_service(%hdr: ptr) -> void cc ""c""");
      Ext_F ("@__ada_prot_entry_call",      "extern func @__ada_prot_entry_call(%hdr: ptr, %idx: i32, %pkt: ptr) -> void cc ""c""");
      Ext_F ("@__ada_prot_entry_call_cond", "extern func @__ada_prot_entry_call_cond(%hdr: ptr, %idx: i32, %pkt: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_prot_entry_call_timed", "extern func @__ada_prot_entry_call_timed(%hdr: ptr, %idx: i32, %pkt: ptr, %ns: i64) -> i32 cc ""c""");
      Ext_F ("@__ada_prot_entry_count",     "extern func @__ada_prot_entry_count(%hdr: ptr, %idx: i32) -> i32 cc ""c""");
      Ext_F ("@__ada_prot_requeue",         "extern func @__ada_prot_requeue(%hdr: ptr, %idx: i32, %wa: i32) -> void cc ""c""");
      Ext_F ("@__ada_accept_end_requeue",   "extern func @__ada_accept_end_requeue(%s: ptr, %c: ptr, %tk: i32, %th: ptr, %ti: i32, %wa: i32) -> void cc ""c""");
      Ext_F ("@__ada_prot_requeue_ex",      "extern func @__ada_prot_requeue_ex(%tk: i32, %th: ptr, %ti: i32, %wa: i32) -> void cc ""c""");
      Ext_F ("@__ada_atc_delay_enter",      "extern func @__ada_atc_delay_enter(%d: i64) -> ptr cc ""c""");
      Ext_F ("@__ada_atc_entry_enter",      "extern func @__ada_atc_entry_enter(%tk: i32, %t: ptr, %ei: i32, %pkt: ptr) -> ptr cc ""c""");
      Ext_F ("@__ada_atc_leave",            "extern func @__ada_atc_leave(%a: ptr) -> i32 cc ""c""");
      Ext_F ("@__ada_atc_cancel",           "extern func @__ada_atc_cancel(%a: ptr) -> void cc ""c""");
      Ext_F ("@__ada_atc_check",            "extern func @__ada_atc_check() -> void cc ""c""");
      Ext_F ("@__ada_abort_defer",          "extern func @__ada_abort_defer() -> void cc ""c""");
      Ext_F ("@__ada_abort_undefer",        "extern func @__ada_abort_undefer() -> void cc ""c""");
   end Ensure_Runtime_Externs;

   -- =========================================================================
   -- Subprogram Registration & Signature Building
   -- =========================================================================

   function Resolve_Or_Register_Subp (Ctx : Context; Subp_Decl : Node_Id) return Subp_Info is
      Decl : Node_Id := Subp_Decl;
      Info : Subp_Info;
   begin
      if not Node_Valid (Decl) then
         return Info;
      end if;

      if Get_Node (Decl).Elem_Kind = A_Defining_Name then
         Decl := Get_Node (Decl).Parent;
      end if;

      -- RM 10.1.4(7): If a library generic subprogram instantiation was replaced in the
      -- program library by a standalone library subprogram body, redirect external
      -- client references from the superseded instantiation to the active library body.
      if Ctx.Sem /= null and then Length (Ctx.Sem.Lib_Dir) > 0 and then Node_Valid (Decl) then
         declare
            DU : constant Unit_Id := Get_Node (Decl).Unit;
         begin
            if Unit_Valid (DU) and then DU /= Ctx.Cur_Unit
              and then (Get_Unit (DU).Kind = A_Procedure_Instance or else Get_Unit (DU).Kind = A_Function_Instance)
              and then (Decl = Get_Unit (DU).Unit_Decl
                        or else Get_Node (Decl).Parent = Get_Unit (DU).Unit_Decl)
            then
               declare
                  Lib_S    : constant String := To_String (Ctx.Sem.Lib_Dir);
                  Full_Nm  : constant String := To_String (Get_Unit (DU).Full_Name);
                  Low_Nm   : constant String := To_Lower (Full_Nm);
                  Rec_Spec : constant String :=
                    A95_Lib.Find_Recorded_Source (Lib_S, Full_Nm, Want_Body => False);
                  Rec_Body : constant String :=
                    A95_Lib.Find_Recorded_Source (Lib_S, Full_Nm, Want_Body => True);
               begin
                  if Rec_Spec'Length = 0 and then Rec_Body'Length > 0 then
                     declare
                        All_U    : constant Unit_Vecs.Vector := Context_Units (Ctx.Sem.Ctx);
                        Exact_U  : Unit_Id := Nil_Unit_Id;
                        Fallback : Unit_Id := Nil_Unit_Id;
                     begin
                        for UI in 1 .. Natural (Unit_Vecs.Length (All_U)) loop
                           declare
                              CU  : constant Unit_Id  := Unit_Vecs.Element (All_U, UI);
                              CUR : constant Unit_Rec := Get_Unit (CU);
                           begin
                              if CUR.Kind in A_Subprogram_Body
                                and then To_Lower (To_String (CUR.Full_Name)) = Low_Nm
                                and then Node_Valid (CUR.Unit_Decl)
                              then
                                 Fallback := CU;
                                 if To_String (CUR.Source_File) = Rec_Body then
                                    Exact_U := CU;
                                 end if;
                              end if;
                           end;
                        end loop;
                        declare
                           Target_U : Unit_Id := Fallback;

                           function Resolve_Unanalyzed_Mark
                             (Mark : Node_Id; Hint_T : Node_Id) return Node_Id
                           is
                              Cur : constant Node_Id := Resolve_Type_From_Mark (Mark);
                           begin
                              if Node_Valid (Cur) then
                                 return Cur;
                              end if;
                              if Node_Valid (Mark) then
                                 declare
                                    MR : constant Node_Rec := Get_Node (Mark);
                                    Nm : Unbounded_String;
                                 begin
                                    if MR.Elem_Kind = An_Expression and then MR.Expr_Kind = An_Identifier then
                                       Nm := To_Unbounded_String (To_Lower (Name_Text (MR.Name)));
                                    elsif MR.Elem_Kind = An_Expression
                                      and then MR.Expr_Kind = A_Selected_Component
                                      and then Node_Valid (MR.C2)
                                    then
                                       Nm := To_Unbounded_String (To_Lower (Name_Text (Get_Node (MR.C2).Name)));
                                    end if;
                                    if Length (Nm) > 0 and then Node_Valid (Ctx.Sem.Std.Std_Pkg) then
                                       declare
                                          SL  : constant List_Slice := Get_Node (Ctx.Sem.Std.Std_Pkg).L2;
                                          NmS : constant String := To_String (Nm);
                                       begin
                                          for SI in 1 .. List_Length (SL) loop
                                             declare
                                                SD  : constant Node_Id := List_Item (SL, SI);
                                                SDN : constant Node_Id := First_Def_Name (SD);
                                             begin
                                                if Node_Valid (SDN)
                                                  and then To_Lower (Name_Text (Get_Node (SDN).Name)) = NmS
                                                then
                                                   return SD;
                                                end if;
                                             end;
                                          end loop;
                                       end;
                                    end if;
                                 end;
                              end if;
                              return Hint_T;
                           end Resolve_Unanalyzed_Mark;

                           procedure Patch_Replacement_Body_Profile (Body_D : Node_Id; Orig_D : Node_Id) is
                              BR   : Node_Rec := Get_Node (Body_D);
                              SrcD : Node_Id  := Orig_D;
                           begin
                              if Node_Valid (SrcD)
                                and then (Get_Node (SrcD).Decl_Kind = A_Procedure_Instantiation or else Get_Node (SrcD).Decl_Kind = A_Function_Instantiation)
                                and then Node_Valid (Get_Node (SrcD).Sem_Decl)
                              then
                                 SrcD := Get_Node (SrcD).Sem_Decl;
                              end if;
                              declare
                                 SR : Node_Rec := BR;
                              begin
                                 if Node_Valid (SrcD) then
                                    SR := Get_Node (SrcD);
                                 end if;
                                 -- Patch formal parameter subtype marks if not yet semantically resolved
                                 for PI in 1 .. List_Length (BR.L2) loop
                                    declare
                                       PS     : constant Node_Id := List_Item (BR.L2, PI);
                                       PR     : Node_Rec         := Get_Node (PS);
                                       Hint_T : Node_Id          := Nil_Node_Id;
                                       PT     : Node_Id;
                                    begin
                                       if Node_Valid (SrcD) and then PI <= List_Length (SR.L2) then
                                          Hint_T := Resolve_Type_From_Mark (Get_Node (List_Item (SR.L2, PI)).C1);
                                       end if;
                                       PT := Resolve_Unanalyzed_Mark (PR.C1, Hint_T);
                                       if Node_Valid (PT) and then not Node_Valid (Resolve_Type_From_Mark (PR.C1)) then
                                          declare
                                             MR : Node_Rec := Get_Node (PR.C1);
                                          begin
                                             MR.Sem_Type := PT;
                                             MR.Sem_Def  := First_Def_Name (PT);
                                             Set_Node (PR.C1, MR);
                                          end;
                                          PR.Sem_Type := PT;
                                          Set_Node (PS, PR);
                                          for PJ in 1 .. List_Length (PR.L1) loop
                                             declare
                                                PN  : constant Node_Id := List_Item (PR.L1, PJ);
                                                PNR : Node_Rec         := Get_Node (PN);
                                             begin
                                                if not Node_Valid (PNR.Sem_Type) then
                                                   PNR.Sem_Type := PT;
                                                   Set_Node (PN, PNR);
                                                end if;
                                             end;
                                          end loop;
                                       end if;
                                    end;
                                 end loop;
                                 -- Patch function return subtype mark if not yet semantically resolved
                                 if (BR.Decl_Kind = A_Function_Declaration or else BR.Decl_Kind = A_Function_Body_Declaration)
                                   and then Node_Valid (BR.C1)
                                   and then not Node_Valid (Resolve_Type_From_Mark (BR.C1))
                                 then
                                    declare
                                       Hint_R : Node_Id := Nil_Node_Id;
                                       RT     : Node_Id;
                                    begin
                                       if Node_Valid (SrcD) and then Node_Valid (SR.C1) then
                                          Hint_R := Resolve_Type_From_Mark (SR.C1);
                                       end if;
                                       RT := Resolve_Unanalyzed_Mark (BR.C1, Hint_R);
                                       if Node_Valid (RT) then
                                          declare
                                             MR : Node_Rec := Get_Node (BR.C1);
                                          begin
                                             MR.Sem_Type := RT;
                                             MR.Sem_Def  := First_Def_Name (RT);
                                             Set_Node (BR.C1, MR);
                                          end;
                                          BR.Sem_Type := RT;
                                          Set_Node (Body_D, BR);
                                       end if;
                                    end;
                                 end if;
                              end;
                           end Patch_Replacement_Body_Profile;
                        begin
                           if Unit_Valid (Exact_U) then
                              Target_U := Exact_U;
                           end if;
                           if Unit_Valid (Target_U) then
                              declare
                                 TD : constant Node_Id := Get_Unit (Target_U).Unit_Decl;
                              begin
                                 if Node_Valid (TD) then
                                    Patch_Replacement_Body_Profile (TD, Decl);
                                    Decl := TD;
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- Unwrap body/stub, generic instantiation, inherited primitive, and subprogram renaming
      -- chains in a single combined loop (e.g., generic formal renaming an inherited primitive).
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Decl);
         Decl := Canonicalize_Body_Or_Stub (Decl);

         -- RM 8.6(17): Inside an instantiated generic subprogram (or a nested subprogram inside it),
         -- a recursive call referencing the generic template denotes the current instance.
         if Node_Valid (Decl)
           and then (Get_Node (Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Decl).Decl_Kind = A_Generic_Function_Declaration)
           and then Node_Valid (Ctx.Cur_Subp_Node)
         then
            declare
               Walk  : Node_Id := Ctx.Cur_Subp_Node;
               Found : Node_Id := Nil_Node_Id;
            begin
               for WStep in 1 .. 64 loop
                  exit when not Node_Valid (Walk);
                  declare
                     WR : constant Node_Rec := Get_Node (Walk);
                  begin
                     if WR.Elem_Kind = A_Declaration then
                        if (WR.Decl_Kind = A_Procedure_Instantiation or else WR.Decl_Kind = A_Function_Instantiation)
                          and then Node_Valid (WR.Sem_Decl)
                        then
                           declare
                              Spec_N : constant Node_Id := WR.Sem_Decl;
                              Orig   : Node_Id := Get_Node (Spec_N).Sem_Inst_From;
                           begin
                              if not Node_Valid (Orig) and then Node_Valid (WR.Sem_Body) then
                                 Orig := Canonicalize_Body_Or_Stub (Get_Node (WR.Sem_Body).Sem_Inst_From);
                              end if;
                              if not Node_Valid (Orig) and then Node_Valid (WR.C1) then
                                 Orig := Get_Node (WR.C1).Sem_Decl;
                                 if not Node_Valid (Orig) and then Node_Valid (Get_Node (WR.C1).Sem_Def) then
                                    Orig := Decl_Of_Def_Name (Get_Node (WR.C1).Sem_Def);
                                 end if;
                              end if;
                              if Orig = Decl then
                                 Found := Spec_N;
                                 exit;
                              end if;
                           end;
                        elsif (WR.Decl_Kind = A_Procedure_Body_Declaration or else WR.Decl_Kind = A_Function_Body_Declaration)
                          and then Node_Valid (WR.Sem_Inst_From)
                          and then Canonicalize_Body_Or_Stub (WR.Sem_Inst_From) = Decl
                          and then Node_Valid (WR.Sem_Decl)
                        then
                           Found := WR.Sem_Decl;
                           exit;
                        elsif (WR.Decl_Kind = A_Procedure_Declaration or else WR.Decl_Kind = A_Function_Declaration)
                          and then WR.Sem_Inst_From = Decl
                        then
                           Found := Walk;
                           exit;
                        end if;
                     end if;
                     Walk := WR.Parent;
                  end;
               end loop;
               if Node_Valid (Found) and then Found /= Decl then
                  Decl := Found;
               end if;
            end;
         end if;

         if Node_Valid (Decl)
           and then (Get_Node (Decl).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Decl).Decl_Kind = A_Function_Instantiation)
           and then Node_Valid (Get_Node (Decl).Sem_Decl)
           and then Get_Node (Decl).Sem_Decl /= Decl
         then
            Decl := Get_Node (Decl).Sem_Decl;
         elsif Node_Valid (Decl)
           and then Get_Node (Decl).Is_Part_Of_Inherited
           and then not Get_Node (Decl).Is_Abstract
           and then Node_Valid (Get_Node (Decl).Sem_Extra)
           and then Get_Node (Decl).Sem_Extra /= Decl
         then
            Decl := Get_Node (Decl).Sem_Extra;
         elsif Subp_Maps.Contains (Ctx.Subps, Decl) then
            return Subp_Maps.Element (Ctx.Subps, Decl);
         elsif Node_Valid (Decl)
           and then (Get_Node (Decl).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Renaming_Declaration)
         then
            declare
               DR       : constant Node_Rec := Get_Node (Decl);
               Ren      : constant Node_Id := DR.C2;
               Needs_Wr : Boolean := False;
            begin
               if Node_Valid (Ren) then
                  declare
                     RR    : constant Node_Rec := Get_Node (Ren);
                     Probe : Node_Id := Ren;
                  begin
                     if RR.Elem_Kind = An_Expression and then RR.Expr_Kind = An_Attribute_Reference then
                        Needs_Wr := True;
                     elsif Node_Valid (RR.Sem_Def)
                       and then (Get_Node (RR.Sem_Def).Def_Name_Kind = A_Defining_Enumeration_Literal or else Get_Node (RR.Sem_Def).Def_Name_Kind = A_Defining_Character_Literal)
                     then
                        Needs_Wr := True;
                     elsif RR.Expr_Kind = A_Selected_Component and then Node_Valid (RR.C2)
                       and then Node_Valid (Get_Node (RR.C2).Sem_Def)
                       and then (Get_Node (Get_Node (RR.C2).Sem_Def).Def_Name_Kind = A_Defining_Enumeration_Literal or else Get_Node (Get_Node (RR.C2).Sem_Def).Def_Name_Kind = A_Defining_Character_Literal)
                     then
                        Needs_Wr := True;
                     else
                        -- Unwrap entry family indexing or selected component to check entry/implicit-op target
                        if RR.Elem_Kind = An_Expression
                          and then (RR.Expr_Kind = An_Indexed_Component or else RR.Expr_Kind = A_Function_Call)
                          and then Node_Valid (RR.C1)
                        then
                           Probe := RR.C1;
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
                              if not Node_Valid (TD) and then Node_Valid (DR.Sem_Decl) then
                                 TD := DR.Sem_Decl;
                              end if;
                              if Node_Valid (TD) and then Get_Node (TD).Decl_Kind = An_Entry_Declaration then
                                 Needs_Wr := True;
                              elsif PR.Elem_Kind = An_Expression and then PR.Expr_Kind = An_Operator_Symbol then
                                 if not Node_Valid (TD)
                                   or else Get_Node (TD).Is_Part_Of_Implicit
                                   or else (Ctx.Sem /= null and then Get_Node (TD).Unit = Ctx.Sem.Std.Std_Unit)
                                 then
                                    Needs_Wr := True;
                                 end if;
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;

               exit when Needs_Wr;

               if Node_Valid (DR.Sem_Decl) and then DR.Sem_Decl /= Decl then
                  Decl := DR.Sem_Decl;
               elsif not Node_Valid (Ren) then
                  exit;
               elsif Node_Valid (Get_Node (Ren).Sem_Def) then
                  Decl := Decl_Of_Def_Name (Get_Node (Ren).Sem_Def);
               elsif Get_Node (Ren).Expr_Kind = A_Selected_Component
                 and then Node_Valid (Get_Node (Ren).C2)
                 and then Node_Valid (Get_Node (Get_Node (Ren).C2).Sem_Def)
               then
                  Decl := Decl_Of_Def_Name (Get_Node (Get_Node (Ren).C2).Sem_Def);
               else
                  exit;
               end if;
            end;
         else
            exit;
         end if;
      end loop;

      if Subp_Maps.Contains (Ctx.Subps, Decl) then
         return Subp_Maps.Element (Ctx.Subps, Decl);
      end if;

      declare
         R     : constant Node_Rec := Get_Node (Decl);
         SI    : constant Sem_Info_Rec := Get_Decl_Sem_Info (Ctx, Decl);
         Par_S : constant Node_Id := Find_Enclosing_Subp (Decl);
         Is_Pr : constant Boolean := Is_Protected_Subp (Decl);
      begin
         Info.Decl_Node   := Decl;
         Info.Pir_Name    := To_Unbounded_String (Mangle_Name (Ctx, Decl));
         Info.Is_C_Import := SI.Is_Imported;
         Info.Is_C_Export := SI.Is_Exported;
         -- Defensive fallback: if two distinct non-C-ABI declarations still collide on
         -- the same mangled PIR symbol (e.g., homographs across complex generic nesting),
         -- append a unique declaration disambiguator.
         if not Info.Is_C_Import and then not Info.Is_C_Export then
            declare
               Cand      : constant String := To_String (Info.Pir_Name);
               Collision : Boolean := False;
            begin
               declare
                  Cur : Subp_Maps.Cursor := Subp_Maps.First (Ctx.Subps);
               begin
                  while Subp_Maps.Has_Element (Cur) loop
                  declare
                     E : constant Subp_Info := Subp_Maps.Element (Cur);
                  begin
                     if E.Decl_Node /= Decl and then To_String (E.Pir_Name) = Cand then
                        Collision := True;
                        exit;
                     end if;
                  end;
                                    Subp_Maps.Next (Cur);
                  end loop;
               end;
               if Collision then
                  Info.Pir_Name := To_Unbounded_String (Cand & "_d" & Pir_Emit.Img (Integer (Decl)));
               end if;
            end;
         end if;
         Info.Parent_Subp := Par_S;
         Info.Needs_SL    := Node_Valid (Par_S)
                             and then not Is_Pr
                             and then not Info.Is_C_Import
                             and then not Info.Is_C_Export;
         Info.Is_Function := (R.Decl_Kind = A_Function_Declaration or else R.Decl_Kind = A_Function_Body_Declaration or else R.Decl_Kind = A_Function_Body_Stub or else R.Decl_Kind = A_Function_Renaming_Declaration or else R.Decl_Kind = A_Formal_Function_Declaration);

         if Info.Is_Function and then Node_Valid (R.C1) then
            declare
               RT  : constant Node_Id := Resolve_Type_From_Mark (R.C1);
               RTI : constant Type_Info := Get_Type_Info (Ctx, RT);
            begin
               Info.Ret_Type      := RT;
               Info.Ret_By_Ref    := Is_Return_By_Ref_Type (Ctx, RT);
               Info.Ret_Uncon_Arr := (RTI.Kind = TK_Unconstrained_Array)
                                     or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic);
               Info.Ret_ClassWide := (RTI.Kind = TK_Class_Wide);
               if Info.Ret_By_Ref then
                  Info.Ret_Composite := Info.Ret_Uncon_Arr;
               else
                  Info.Ret_Composite := (RTI.Kind = TK_Record or else RTI.Kind = TK_Constrained_Array or else RTI.Kind = TK_Unconstrained_Array or else RTI.Kind = TK_Fat_Subp or else RTI.Kind = TK_Class_Wide or else RTI.Kind = TK_Protected);
               end if;
            end;
         end if;
      end;

      Subp_Maps.Include (Ctx.Subps, Decl, Info);
      return Info;
   end Resolve_Or_Register_Subp;

   function Has_Defaulted_Discriminants (T : Node_Id) return Boolean is
      Cur : Node_Id;
   begin
      if not Node_Valid (T) or else Is_Class_Wide (T) then
         return False;
      end if;
      if not Is_Unconstrained_With_Derived (T) then
         return False;
      end if;
      Cur := Full_Type_Decl (Base_Type_Decl (T));
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            TR : constant Node_Rec := Get_Node (Cur);
         begin
            if Node_Valid (TR.C1)
              and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part
            then
               declare
                  Discs : constant List_Slice := Get_Node (TR.C1).L1;
               begin
                  if List_Length (Discs) > 0 then
                     return Node_Valid (Get_Node (List_Item (Discs, 1)).C2);
                  end if;
               end;
               return False;
            end if;
            if Node_Valid (TR.C2)
              and then Get_Node (TR.C2).Def_Kind = A_Type_Definition
              and then (Get_Node (TR.C2).Type_Kind = A_Derived_Type_Definition or else Get_Node (TR.C2).Type_Kind = A_Derived_Record_Extension_Definition)
              and then Node_Valid (Get_Node (TR.C2).C1)
            then
               declare
                  PSub : constant Node_Id := Get_Node (TR.C2).C1;
                  Par  : Node_Id;
               begin
                  if Get_Node (PSub).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (PSub).C2)
                    and then (Get_Node (Get_Node (PSub).C2).Constraint_Kind = An_Index_Constraint or else Get_Node (Get_Node (PSub).C2).Constraint_Kind = A_Discriminant_Constraint)
                  then
                     return False;
                  end if;
                  Par := Resolve_Type_Mark (PSub);
                  if Node_Valid (Par) then
                     Par := Full_Type_Decl (Base_Type_Decl (Par));
                  end if;
                  exit when not Node_Valid (Par) or else Par = Cur;
                  Cur := Par;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Has_Defaulted_Discriminants;

   function C_ABI_Ext_Suffix (TI : Type_Info) return String is
   begin
      if TI.Kind = TK_Scalar and then not TI.Is_Float then
         declare
            PT : constant String := To_String (TI.Pir_Type);
         begin
            if PT = "i8" or else PT = "i16" then
               if TI.Is_Unsigned or else TI.Is_Modular then
                  return " zeroext";
               else
                  return " signext";
               end if;
            end if;
         end;
      end if;
      return "";
   end C_ABI_Ext_Suffix;

   function Is_C_Byval_Record (TI : Type_Info) return Boolean is
   begin
      return TI.Kind = TK_Record
        and then Length (TI.Pir_Type) > 0
        and then Ada.Strings.Unbounded.Element (TI.Pir_Type, 1) = '@';
   end Is_C_Byval_Record;

   function Build_Param_Sig
     (Ctx        : Context;
      Decl_Node  : Node_Id;
      Needs_SL   : Boolean;
      Ret_Comp   : Boolean;
      Ret_Type   : Node_Id;
      With_Names : Boolean;
      Is_C_ABI   : Boolean := False) return String
   is
      Buf      : Unbounded_String := To_Unbounded_String ("(");
      First    : Boolean := True;
      Arg_Idx  : Natural := 0;
      Is_Prot  : constant Boolean := Node_Valid (Decl_Node) and then Is_Protected_Subp (Decl_Node);

      procedure Add_P (PName : String; PTy : String) is
      begin
         if not First then
            Append (Buf, ", ");
         end if;
         First := False;
         if With_Names then
            Append (Buf, PName & ": " & PTy);
         else
            Append (Buf, PTy);
         end if;
      end Add_P;

      Ret_Str : Unbounded_String := To_Unbounded_String ("void");
      Ret_Ext : Unbounded_String;
   begin
      if Is_Prot and then not Is_C_ABI then
         Add_P ("%__prot", "ptr");
      elsif Needs_SL and then not Is_C_ABI then
         Add_P ("%__sl", "ptr");
      end if;

      if Ret_Comp then
         if not Is_C_ABI then
            Add_P ("%__ret", "ptr");
         elsif Node_Valid (Ret_Type) then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_Type);
            begin
               if Is_C_Byval_Record (RTI) then
                  -- PIR HIR C ABI returns aggregate structs via parameter 0 retbuf(@Rec) -> void cc "c"
                  Add_P ("%__ret", "retbuf(" & To_String (RTI.Pir_Type) & ")");
               end if;
            end;
         end if;
      end if;

      if Node_Valid (Decl_Node) then
         declare
            DR     : constant Node_Rec := Get_Node (Decl_Node);
            Params : List_Slice := DR.L2;
         begin
            if DR.Elem_Kind = A_Definition and then DR.Def_Kind = A_Type_Definition then
               Params := DR.L1;
            end if;
            for I in 1 .. List_Length (Params) loop
               declare
                  PS          : constant Node_Id := List_Item (Params, I);
                  PSR         : constant Node_Rec := Get_Node (PS);
                  PT          : constant Node_Id := Resolve_Type_From_Mark (PSR.C1);
                  PTI         : constant Type_Info := Get_Type_Info (Ctx, PT);
                  Is_O        : constant Boolean := (PSR.Mode_Kind = An_Out_Mode or else PSR.Mode_Kind = An_In_Out_Mode);
                  Is_A        : constant Boolean := PSR.Trait_Kind = An_Access_Definition_Trait;
                  Is_Mut_Disc : constant Boolean :=
                    not Is_C_ABI
                    and then not Is_A
                    and then Is_O
                    and then PTI.Kind = TK_Record
                    and then Has_Defaulted_Discriminants (PT);
                  PTy         : Unbounded_String;
               begin
                  if Is_A then
                     PTy := To_Unbounded_String ("ptr");
                  elsif PTI.Kind = TK_Scalar then
                     if Is_O then
                        PTy := To_Unbounded_String ("ptr");
                     elsif Is_C_ABI then
                        PTy := PTI.Pir_Type & To_Unbounded_String (C_ABI_Ext_Suffix (PTI));
                     else
                        PTy := PTI.Pir_Type;
                     end if;
                  elsif Is_C_ABI and then not Is_O and then Is_C_Byval_Record (PTI) then
                     PTy := To_Unbounded_String ("byval(" & To_String (PTI.Pir_Type) & ")");
                  else
                     -- Out/in out composites and C-ABI arrays (RM B.3(69)) pass raw element/object ptr
                     PTy := To_Unbounded_String ("ptr");
                  end if;

                  for J in 1 .. List_Length (PSR.L1) loop
                     declare
                        PDef : constant Node_Id := List_Item (PSR.L1, J);
                        PNm  : Unbounded_String;
                     begin
                        if Node_Valid (PDef) and then Get_Node (PDef).Name /= Nil_Name_Id then
                           PNm := To_Unbounded_String (Sanitize_Ident (Name_Text (Get_Node (PDef).Name)));
                        else
                           PNm := To_Unbounded_String (Pir_Emit.Img (Arg_Idx));
                        end if;
                        Add_P ("%arg_" & Pir_Emit.Img (Arg_Idx), To_String (PTy));
                        Arg_Idx := Arg_Idx + 1;
                        if Is_A and then not Is_C_ABI then
                           Add_P ("%__al_" & To_String (PNm), "i32");
                        elsif Is_Mut_Disc then
                           Add_P ("%__con_" & To_String (PNm), "i8");
                        end if;
                     end;
                  end loop;
               end;
            end loop;
         end;
      end if;

      Append (Buf, ") -> ");

      if Node_Valid (Ret_Type) and then not Ret_Comp then
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_Type);
         begin
            if RTI.Kind = TK_Scalar then
               Ret_Str := RTI.Pir_Type;
               if Is_C_ABI then
                  Ret_Ext := To_Unbounded_String (C_ABI_Ext_Suffix (RTI));
               end if;
            elsif RTI.Kind = TK_Task or else Is_Return_By_Ref_Type (Ctx, Ret_Type) then
               Ret_Str := To_Unbounded_String ("ptr");
            end if;
         end;
      end if;

      Append (Buf, Ret_Str);
      Append (Buf, " cc ""c""");
      if Length (Ret_Ext) > 0 then
         Append (Buf, Ret_Ext);
      end if;
      return To_String (Buf);
   end Build_Param_Sig;

   function Ensure_Latin1_To_Basic_Table (Ctx : Context) return String is
      Sym : constant String := "@__ada_latin1_to_basic";
      Buf : Unbounded_String;
      V   : Natural;
   begin
      if Pir_Emit.Has_Symbol (Ctx.E, Sym) then
         return Sym;
      end if;
      Buf := To_Unbounded_String (Sym & " = data align 1 { ");
      for C in 0 .. 255 loop
         if C > 0 then
            Append (Buf, ", ");
         end if;
         case C is
            when 192 .. 197 => V := 65;   -- A
            when 199        => V := 67;   -- C
            when 200 .. 203 => V := 69;   -- E
            when 204 .. 207 => V := 73;   -- I
            when 209        => V := 78;   -- N
            when 210 .. 214 => V := 79;   -- O
            when 216        => V := 79;   -- O (Ø)
            when 217 .. 220 => V := 85;   -- U
            when 221        => V := 89;   -- Y
            when 224 .. 229 => V := 97;   -- a
            when 231        => V := 99;   -- c
            when 232 .. 235 => V := 101;  -- e
            when 236 .. 239 => V := 105;  -- i
            when 241        => V := 110;  -- n
            when 242 .. 246 => V := 111;  -- o
            when 248        => V := 111;  -- o (ø)
            when 249 .. 252 => V := 117;  -- u
            when 253 | 255  => V := 121;  -- y
            when others     => V := C;
         end case;
         Append (Buf, "i8 " & Pir_Emit.Img (V));
      end loop;
      Append (Buf, " }");
      Pir_Emit.Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
      return Sym;
   end Ensure_Latin1_To_Basic_Table;

   procedure Ensure_Extern_Subp (Ctx : Context; Info : Subp_Info) is
      Sym : constant String := To_String (Info.Pir_Name);
      Sig : constant String := Build_Param_Sig
        (Ctx        => Ctx,
         Decl_Node  => Info.Decl_Node,
         Needs_SL   => Info.Needs_SL,
         Ret_Comp   => Info.Ret_Composite,
         Ret_Type   => Info.Ret_Type,
         With_Names => True,
         Is_C_ABI   => Info.Is_C_Import or else Info.Is_C_Export);
   begin
      if Sym'Length = 0 then
         return;
      end if;

      -- Ada.Strings.Wide_Unbounded controlled primitives ({ _tag(0), Data(8), Len(16), Cap(20) })
      if Sym = "@ada_ada__strings__wide_unbounded_initialize_p_unbounded_wide_string" then
         if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            declare
               Saved : Pir_Emit.Func_Buffer;
            begin
               Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Sym & "(%obj: ptr) -> void cc ""c""");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_data = ptr_add.i64 %obj, 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, %p_data, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_len = ptr_add.i64 %obj, 16");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 0, %p_len, align 4");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_cap = ptr_add.i64 %obj, 20");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 0, %p_cap, align 4");
               Pir_Emit.Emit_Term (Ctx.E, "ret");
               Pir_Emit.End_Func (Ctx.E, Saved);
            end;
         end if;
         return;
      elsif Sym = "@ada_ada__strings__wide_unbounded_adjust_p_unbounded_wide_string" then
         if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            declare
               Saved : Pir_Emit.Func_Buffer;
            begin
               Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Sym & "(%obj: ptr) -> void cc ""c""");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_data = ptr_add.i64 %obj, 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%old = load.ptr %p_data, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_len = ptr_add.i64 %obj, 16");
               Pir_Emit.Emit_Inst (Ctx.E, "%len32 = load.i32 %p_len, align 4");
               Pir_Emit.Emit_Inst (Ctx.E, "%is_null = cmp_eq.ptr %old, null");
               Pir_Emit.Emit_Term (Ctx.E, "br %is_null, .done, .chk_len");
               Pir_Emit.Emit_Label (Ctx.E, ".chk_len");
               Pir_Emit.Emit_Inst (Ctx.E, "%has_len = cmp_gt_s.i32 %len32, 0");
               Pir_Emit.Emit_Term (Ctx.E, "br %has_len, .copy, .clear");
               Pir_Emit.Emit_Label (Ctx.E, ".copy");
               Pir_Emit.Emit_Inst (Ctx.E, "%len64 = sext.i64 %len32");
               Pir_Emit.Emit_Inst (Ctx.E, "%nbytes = shl.i64 %len64, 1");
               Pir_Emit.Emit_Inst (Ctx.E, "%nbuf = call @__ada_alloc(%nbytes)");
               Pir_Emit.Emit_Inst (Ctx.E, "memcpy %nbuf, %old, %nbytes, align 2");
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr %nbuf, %p_data, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_cap = ptr_add.i64 %obj, 20");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 %len32, %p_cap, align 4");
               Pir_Emit.Emit_Term (Ctx.E, "ret");
               Pir_Emit.Emit_Label (Ctx.E, ".clear");
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, %p_data, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_cap2 = ptr_add.i64 %obj, 20");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 0, %p_cap2, align 4");
               Pir_Emit.Emit_Term (Ctx.E, "ret");
               Pir_Emit.Emit_Label (Ctx.E, ".done");
               Pir_Emit.Emit_Term (Ctx.E, "ret");
               Pir_Emit.End_Func (Ctx.E, Saved);
            end;
         end if;
         return;
      elsif Sym = "@ada_ada__strings__wide_unbounded_finalize_p_unbounded_wide_string" then
         if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            declare
               Saved : Pir_Emit.Func_Buffer;
            begin
               Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Sym & "(%obj: ptr) -> void cc ""c""");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_data = ptr_add.i64 %obj, 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%old = load.ptr %p_data, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%is_null = cmp_eq.ptr %old, null");
               Pir_Emit.Emit_Term (Ctx.E, "br %is_null, .done, .do_free");
               Pir_Emit.Emit_Label (Ctx.E, ".do_free");
               Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_free(%old)");
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, %p_data, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_len = ptr_add.i64 %obj, 16");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 0, %p_len, align 4");
               Pir_Emit.Emit_Inst (Ctx.E, "%p_cap = ptr_add.i64 %obj, 20");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 0, %p_cap, align 4");
               Pir_Emit.Emit_Term (Ctx.E, "ret");
               Pir_Emit.Emit_Label (Ctx.E, ".done");
               Pir_Emit.Emit_Term (Ctx.E, "ret");
               Pir_Emit.End_Func (Ctx.E, Saved);
            end;
         end if;
         return;
      elsif Sym = "@ada_ada__characters__handling_to_lower_p_character_r_character" then
         -- RM A.3.2: Latin-1 Character -> Character To_Lower for 'Access / indirect calls
         if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            declare
               Saved : Pir_Emit.Func_Buffer;
            begin
               Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Sym & "(%c: i8) -> i8 cc ""c""");
               Pir_Emit.Emit_Inst (Ctx.E, "%ge1 = cmp_ge_u.i8 %c, 65");
               Pir_Emit.Emit_Inst (Ctx.E, "%le1 = cmp_le_u.i8 %c, 90");
               Pir_Emit.Emit_Inst (Ctx.E, "%r1 = and.i8 %ge1, %le1");
               Pir_Emit.Emit_Inst (Ctx.E, "%ge2 = cmp_ge_u.i8 %c, 192");
               Pir_Emit.Emit_Inst (Ctx.E, "%le2 = cmp_le_u.i8 %c, 214");
               Pir_Emit.Emit_Inst (Ctx.E, "%r2 = and.i8 %ge2, %le2");
               Pir_Emit.Emit_Inst (Ctx.E, "%ge3 = cmp_ge_u.i8 %c, 216");
               Pir_Emit.Emit_Inst (Ctx.E, "%le3 = cmp_le_u.i8 %c, 222");
               Pir_Emit.Emit_Inst (Ctx.E, "%r3 = and.i8 %ge3, %le3");
               Pir_Emit.Emit_Inst (Ctx.E, "%r12 = or.i8 %r1, %r2");
               Pir_Emit.Emit_Inst (Ctx.E, "%is_up = or.i8 %r12, %r3");
               Pir_Emit.Emit_Inst (Ctx.E, "%sh = add.i8 %c, 32");
               Pir_Emit.Emit_Inst (Ctx.E, "%res = select.i8 %is_up, %sh, %c");
               Pir_Emit.Emit_Term (Ctx.E, "ret %res");
               Pir_Emit.End_Func (Ctx.E, Saved);
            end;
         end if;
         return;
      elsif Sym = "@ada_ada__characters__handling_to_upper_p_character_r_character" then
         -- RM A.3.2: Latin-1 Character -> Character To_Upper for 'Access / indirect calls
         if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            declare
               Saved : Pir_Emit.Func_Buffer;
            begin
               Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Sym & "(%c: i8) -> i8 cc ""c""");
               Pir_Emit.Emit_Inst (Ctx.E, "%ge1 = cmp_ge_u.i8 %c, 97");
               Pir_Emit.Emit_Inst (Ctx.E, "%le1 = cmp_le_u.i8 %c, 122");
               Pir_Emit.Emit_Inst (Ctx.E, "%r1 = and.i8 %ge1, %le1");
               Pir_Emit.Emit_Inst (Ctx.E, "%ge2 = cmp_ge_u.i8 %c, 224");
               Pir_Emit.Emit_Inst (Ctx.E, "%le2 = cmp_le_u.i8 %c, 246");
               Pir_Emit.Emit_Inst (Ctx.E, "%r2 = and.i8 %ge2, %le2");
               Pir_Emit.Emit_Inst (Ctx.E, "%ge3 = cmp_ge_u.i8 %c, 248");
               Pir_Emit.Emit_Inst (Ctx.E, "%le3 = cmp_le_u.i8 %c, 254");
               Pir_Emit.Emit_Inst (Ctx.E, "%r3 = and.i8 %ge3, %le3");
               Pir_Emit.Emit_Inst (Ctx.E, "%r12 = or.i8 %r1, %r2");
               Pir_Emit.Emit_Inst (Ctx.E, "%is_lo = or.i8 %r12, %r3");
               Pir_Emit.Emit_Inst (Ctx.E, "%sh = sub.i8 %c, 32");
               Pir_Emit.Emit_Inst (Ctx.E, "%res = select.i8 %is_lo, %sh, %c");
               Pir_Emit.Emit_Term (Ctx.E, "ret %res");
               Pir_Emit.End_Func (Ctx.E, Saved);
            end;
         end if;
         return;
      elsif Sym = "@ada_ada__characters__handling_to_basic_p_character_r_character" then
         -- RM A.3.2: Latin-1 Character -> Character To_Basic for 'Access / indirect calls
         if not Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            declare
               Tbl_Sym : constant String := Ensure_Latin1_To_Basic_Table (Ctx);
               Saved   : Pir_Emit.Func_Buffer;
            begin
               Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Sym & "(%c: i8) -> i8 cc ""c""");
               Pir_Emit.Emit_Inst (Ctx.E, "%ta = addr " & Tbl_Sym);
               Pir_Emit.Emit_Inst (Ctx.E, "%c64 = zext.i64 %c");
               Pir_Emit.Emit_Inst (Ctx.E, "%ep = ptr_add.i64 %ta, %c64");
               Pir_Emit.Emit_Inst (Ctx.E, "%res = load.i8 %ep, align 1");
               Pir_Emit.Emit_Term (Ctx.E, "ret %res");
               Pir_Emit.End_Func (Ctx.E, Saved);
            end;
         end if;
         return;
      end if;

      Pir_Emit.Add_Extern_Func (Ctx.E, Sym, "extern func " & Sym & Sig);
   end Ensure_Extern_Subp;

   -- =========================================================================
   -- Calls, Invokes & Exception Raising
   -- =========================================================================

   function Active_Handler_Label (Ctx : Context) return String is
   begin
      if Handler_Vecs.Is_Empty (Ctx.Handlers) then
         return "";
      end if;
      for I in reverse 0 .. Integer (Handler_Vecs.Length (Ctx.Handlers)) - 1 loop
         declare
            H : constant Handler_Entry := Handler_Vecs.Element (Ctx.Handlers, I);
         begin
            if not H.In_Handler and then Length (H.Handler_Label) > 0 then
               return To_String (H.Handler_Label);
            end if;
         end;
      end loop;
      return "";
   end Active_Handler_Label;

   procedure Emit_Call_Or_Invoke
     (Ctx      : Context;
      Func_Sym : String;
      Args_Str : String;
      Ret_Type : String;
      Res_Reg  : out Unbounded_String;
      Nounwind : Boolean := False)
   is
      Hdl_U   : Unbounded_String;
      Is_Void : constant Boolean := (Ret_Type'Length = 0) or else (Ret_Type = "void");
   begin
      Res_Reg := Null_Unbounded_String;
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      if not Nounwind then
         Hdl_U := To_Unbounded_String (Active_Handler_Label (Ctx));
      end if;

      if Length (Hdl_U) > 0 then
         declare
            Hdl    : constant String := To_String (Hdl_U);
            Ok_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "ok");
         begin
            if Is_Void then
               Pir_Emit.Emit_Term
                 (Ctx.E,
                  "invoke " & Func_Sym & "(" & Args_Str & ") then "
                  & Ok_Lbl & " unwind " & Hdl & "(exn)");
               Pir_Emit.Emit_Label (Ctx.E, Ok_Lbl);
            else
               declare
                  R : constant String := Pir_Emit.Next_Reg (Ctx.E, "rv");
               begin
                  Pir_Emit.Emit_Term
                    (Ctx.E,
                     "invoke " & Func_Sym & "(" & Args_Str & ") then "
                     & Ok_Lbl & "(ret) unwind " & Hdl & "(exn)");
                  Pir_Emit.Emit_Label (Ctx.E, Ok_Lbl, R & ": " & Ret_Type);
                  Res_Reg := To_Unbounded_String (R);
               end;
            end if;
         end;
      else
         declare
            NW : constant String := A95_Containers.Sel_Str (Nounwind, " [nounwind]", "");
         begin
            if Is_Void then
               Pir_Emit.Emit_Inst (Ctx.E, "call " & Func_Sym & "(" & Args_Str & ")" & NW);
            else
               declare
                  R : constant String := Pir_Emit.Next_Reg (Ctx.E, "rv");
               begin
                  Pir_Emit.Emit_Inst
                    (Ctx.E, R & " = call " & Func_Sym & "(" & Args_Str & ")" & NW);
                  Res_Reg := To_Unbounded_String (R);
               end;
            end if;
         end;
      end if;
   end Emit_Call_Or_Invoke;

   procedure Emit_Call_Or_Invoke
     (Ctx      : Context;
      Func_Sym : String;
      Args_Str : String;
      Nounwind : Boolean := False)
   is
      Dummy : Unbounded_String;
   begin
      Emit_Call_Or_Invoke (Ctx, Func_Sym, Args_Str, "void", Dummy, Nounwind => Nounwind);
   end Emit_Call_Or_Invoke;

   procedure Emit_Indirect_Call_Or_Invoke
     (Ctx      : Context;
      Sig_Sym  : String;
      Fn_Ptr   : String;
      Args_Str : String;
      Ret_Type : String;
      Res_Reg  : out Unbounded_String)
   is
      Hdl     : constant String := Active_Handler_Label (Ctx);
      Is_Void : constant Boolean := (Ret_Type'Length = 0) or else (Ret_Type = "void");
   begin
      Res_Reg := Null_Unbounded_String;
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;

      if Hdl'Length > 0 then
         declare
            Ok_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "ok");
         begin
            if Is_Void then
               Pir_Emit.Emit_Term
                 (Ctx.E,
                  "invoke_indirect " & Sig_Sym & ", " & Fn_Ptr & "(" & Args_Str
                  & ") then " & Ok_Lbl & " unwind " & Hdl & "(exn)");
               Pir_Emit.Emit_Label (Ctx.E, Ok_Lbl);
            else
               declare
                  R : constant String := Pir_Emit.Next_Reg (Ctx.E, "rv");
               begin
                  Pir_Emit.Emit_Term
                    (Ctx.E,
                     "invoke_indirect " & Sig_Sym & ", " & Fn_Ptr & "(" & Args_Str
                     & ") then " & Ok_Lbl & "(ret) unwind " & Hdl & "(exn)");
                  Pir_Emit.Emit_Label (Ctx.E, Ok_Lbl, R & ": " & Ret_Type);
                  Res_Reg := To_Unbounded_String (R);
               end;
            end if;
         end;
      else
         if Is_Void then
            Pir_Emit.Emit_Inst
              (Ctx.E, "call_indirect " & Sig_Sym & ", " & Fn_Ptr & "(" & Args_Str & ")");
         else
            declare
               R : constant String := Pir_Emit.Next_Reg (Ctx.E, "rv");
            begin
               Pir_Emit.Emit_Inst
                 (Ctx.E,
                  R & " = call_indirect " & Sig_Sym & ", " & Fn_Ptr & "(" & Args_Str & ")");
               Res_Reg := To_Unbounded_String (R);
            end;
         end if;
      end if;
   end Emit_Indirect_Call_Or_Invoke;

   procedure Emit_Raise_Tag
     (Ctx     : Context;
      Tag_Sym : String;
      Msg_Ptr : String := "0";
      Msg_Len : String := "0")
   is
      Tag_Reg : constant String := Pir_Emit.Next_Reg (Ctx.E, "etag");
      Dummy   : Unbounded_String;
   begin
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      Pir_Emit.Emit_Inst (Ctx.E, Tag_Reg & " = addr " & Tag_Sym);
      if Msg_Ptr = "0" and then Msg_Len = "0" then
         Emit_Call_Or_Invoke (Ctx, "@__ada_raise", Tag_Reg, "void", Dummy, Nounwind => False);
      else
         Emit_Call_Or_Invoke
           (Ctx, "@__ada_raise_msg",
            Tag_Reg & ", " & Msg_Ptr & ", " & Msg_Len,
            "void", Dummy, Nounwind => False);
      end if;
      Pir_Emit.Emit_Term (Ctx.E, "unreachable");
   end Emit_Raise_Tag;

   procedure Emit_Raise_Occurrence (Ctx : Context; Occ_Reg : String) is
      Dummy : Unbounded_String;
   begin
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      Emit_Call_Or_Invoke (Ctx, "@__ada_reraise_occ", Occ_Reg, "void", Dummy, Nounwind => False);
      Pir_Emit.Emit_Term (Ctx.E, "unreachable");
   end Emit_Raise_Occurrence;

   -- =========================================================================
   -- Variable Address & Element Pointer Helpers
   -- =========================================================================

   function Emit_Static_Link_To (Ctx : Context; Target_Subp : Node_Id) return String is
      Cur_Sub : Node_Id := Ctx.Cur_Subp_Node;
      Cur_Ptr : Unbounded_String;
   begin
      if not Node_Valid (Target_Subp) then
         return "null";
      end if;
      if Target_Subp = Cur_Sub and then Length (Ctx.Cur_Frame_Reg) > 0 then
         return To_String (Ctx.Cur_Frame_Reg);
      end if;

      Cur_Ptr := Ctx.Cur_SL_Reg;
      if Length (Cur_Ptr) = 0 then
         return "null";
      end if;

      if Node_Valid (Cur_Sub) then
         if Subp_Maps.Contains (Ctx.Subps, Cur_Sub) then
            Cur_Sub := Subp_Maps.Element (Ctx.Subps, Cur_Sub).Parent_Subp;
         else
            -- Inside a nested task body or protected body: %__env / %__sl points directly to
            -- the immediately enclosing subprogram's capture frame.
            Cur_Sub := Find_Enclosing_Subp (Cur_Sub);
         end if;
      end if;

      while Node_Valid (Cur_Sub) and then Cur_Sub /= Target_Subp loop
         if not Subp_Maps.Contains (Ctx.Subps, Cur_Sub) then
            exit;
         end if;
         declare
            SInfo : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Cur_Sub);
            Nxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sl");
         begin
            -- Slot 0 of every display frame holds the enclosing static link pointer
            Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = load.ptr " & To_String (Cur_Ptr) & ", align 8");
            Cur_Ptr := To_Unbounded_String (Nxt);
            Cur_Sub := SInfo.Parent_Subp;
         end;
      end loop;

      return To_String (Cur_Ptr);
   end Emit_Static_Link_To;

   procedure Store_In_Capture_Frame
     (Ctx       : Context;
      Def_Node  : Node_Id;
      Decl_Node : Node_Id;
      VI        : in out Var_Info)
   is
      Slot : Integer := -1;
   begin
      if Length (Ctx.Cur_Frame_Reg) = 0
        or else Length (Ctx.Cur_Frame_Type) = 0
        or else not Node_Valid (VI.Owner_Subp)
        or else VI.Owner_Subp /= Ctx.Cur_Subp_Node
        or else Pir_Emit.Is_Terminated (Ctx.E)
      then
         return;
      end if;

      if Node_Valid (Def_Node) and then Node_Int_Maps.Contains (Ctx.Cur_Frame_Slots, Def_Node) then
         Slot := Node_Int_Maps.Element (Ctx.Cur_Frame_Slots, Def_Node);
      elsif Node_Valid (Decl_Node) and then Node_Int_Maps.Contains (Ctx.Cur_Frame_Slots, Decl_Node) then
         Slot := Node_Int_Maps.Element (Ctx.Cur_Frame_Slots, Decl_Node);
      end if;

      if Slot <= 0 then
         return;
      end if;

      declare
         Ptr_Reg : Unbounded_String;
         FS      : constant String := Pir_Emit.Next_Reg (Ctx.E, "cfs");
      begin
         case VI.Kind is
            when VK_Local_Alloca | VK_Param_Ptr | VK_Local_Ptr | VK_Dyn_Array =>
               Ptr_Reg := VI.Pir_Name;
            when VK_Uncon_Array_Param =>
               if VI.Has_Desc and then Length (VI.Desc_Global) > 0 then
                  Ptr_Reg := VI.Desc_Global;
               else
                  declare
                     ND  : constant Positive := Positive'Max (1, VI.NDims);
                     DTy : constant String := Get_Arr_Desc_Type (Ctx, ND);
                     Loc : constant String := Pir_Emit.Next_Reg (Ctx.E, "cfad");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & DTy & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (VI.Pir_Name) & ", " & Loc & ", align 8");
                     for D in 1 .. ND loop
                        declare
                           Off_Lo : constant Natural := 8 + (D - 1) * 16;
                           Off_Hi : constant Natural := 16 + (D - 1) * 16;
                           PLo    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cflo");
                           PHi    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cfhi");
                           FR     : Unbounded_String := To_Unbounded_String ("1");
                           LR     : Unbounded_String := To_Unbounded_String ("0");
                        begin
                           if Length (VI.First_Regs (D)) > 0 then
                              FR := VI.First_Regs (D);
                           end if;
                           if Length (VI.Last_Regs (D)) > 0 then
                              LR := VI.Last_Regs (D);
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, PLo & " = ptr_add.i64 " & Loc & ", " & Pir_Emit.Img (Off_Lo));
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (FR) & ", " & PLo & ", align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, PHi & " = ptr_add.i64 " & Loc & ", " & Pir_Emit.Img (Off_Hi));
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (LR) & ", " & PHi & ", align 8");
                        end;
                     end loop;
                     Ptr_Reg := To_Unbounded_String (Loc);
                  end;
               end if;
            when others =>
               return;
         end case;

         if Length (Ptr_Reg) > 0 then
            VI.Captured_Slot := Slot;
            Pir_Emit.Emit_Inst
              (Ctx.E,
               FS & " = field_ptr " & To_String (Ctx.Cur_Frame_Type) & ", "
               & To_String (Ctx.Cur_Frame_Reg) & ", " & Pir_Emit.Img (Slot));
            Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (Ptr_Reg) & ", " & FS & ", align 8");
         end if;
      end;
   end Store_In_Capture_Frame;

   function Emit_Var_Addr (Ctx : Context; V : Var_Info) return String is
   begin
      case V.Kind is
         when VK_Global =>
            declare
               R : constant String := Pir_Emit.Next_Reg (Ctx.E, "ga");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, R & " = addr " & To_String (V.Pir_Name));
               return R;
            end;

         when VK_Global_Ptr =>
            declare
               GA : constant String := Pir_Emit.Next_Reg (Ctx.E, "gap");
               R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "gp");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, GA & " = addr " & To_String (V.Pir_Name));
               Pir_Emit.Emit_Inst (Ctx.E, R & " = load.ptr " & GA & ", align 8");
               return R;
            end;

         when VK_Local_Alloca | VK_Param_Ptr | VK_Uncon_Array_Param | VK_Local_Ptr | VK_Dyn_Array =>
            -- Up-level reference through static link frame (every slot 1..K holds a ptr to storage)
            if Node_Valid (V.Owner_Subp)
              and then V.Owner_Subp /= Ctx.Cur_Subp_Node
              and then V.Captured_Slot >= 0
              and then Subp_Maps.Contains (Ctx.Subps, V.Owner_Subp)
            then
               declare
                  OInfo : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, V.Owner_Subp);
                  F_Ptr : constant String := Emit_Static_Link_To (Ctx, V.Owner_Subp);
                  FP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cap");
                  LP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "capp");
               begin
                  if F_Ptr = "%__sl" and then To_String (Ctx.Cur_SL_Reg) = "%__sl" then
                     -- Enclosing frame slot holds an immutable storage address; hoist to entry so
                     -- inner loops see a loop-invariant base pointer (enabling LICM & SIMD loop_vec).
                     Pir_Emit.Emit_Entry_Alloca
                       (Ctx.E,
                        FP & " = field_ptr " & To_String (OInfo.Frame_Type) & ", "
                        & F_Ptr & ", " & Pir_Emit.Img (V.Captured_Slot));
                     Pir_Emit.Emit_Entry_Alloca
                       (Ctx.E, LP & " = load.ptr " & FP & ", align " & Pir_Emit.Img (Ctx.Ptr_Bytes));
                  else
                     Pir_Emit.Emit_Inst
                       (Ctx.E,
                        FP & " = field_ptr " & To_String (OInfo.Frame_Type) & ", "
                        & F_Ptr & ", " & Pir_Emit.Img (V.Captured_Slot));
                     Pir_Emit.Emit_Inst
                       (Ctx.E, LP & " = load.ptr " & FP & ", align " & Pir_Emit.Img (Ctx.Ptr_Bytes));
                  end if;
                  if V.Kind = VK_Local_Ptr then
                     declare
                        LP2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "capp2");
                     begin
                        Pir_Emit.Emit_Inst
                          (Ctx.E, LP2 & " = load.ptr " & LP & ", align " & Pir_Emit.Img (Ctx.Ptr_Bytes));
                        return LP2;
                     end;
                  end if;
                  return LP;
               end;
            end if;

            if V.Kind = VK_Local_Ptr then
               declare
                  R : constant String := Pir_Emit.Next_Reg (Ctx.E, "lp");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, R & " = load.ptr " & To_String (V.Pir_Name) & ", align 8");
                  return R;
               end;
            end if;

            return To_String (V.Pir_Name);

         when VK_Param_Val =>
            if Node_Valid (V.Owner_Subp)
              and then V.Owner_Subp /= Ctx.Cur_Subp_Node
              and then V.Captured_Slot >= 0
              and then Subp_Maps.Contains (Ctx.Subps, V.Owner_Subp)
            then
               declare
                  OInfo : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, V.Owner_Subp);
                  F_Ptr : constant String := Emit_Static_Link_To (Ctx, V.Owner_Subp);
                  FP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cap");
               begin
                  Pir_Emit.Emit_Inst
                    (Ctx.E,
                     FP & " = field_ptr " & To_String (OInfo.Frame_Type) & ", "
                     & F_Ptr & ", " & Pir_Emit.Img (V.Captured_Slot));
                  return FP;
               end;
            end if;

            declare
               Spill : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp");
               PTy   : constant String := To_String (V.Pir_Type);
               Aln   : constant Natural := Natural'Max (1, V.Align);
            begin
               Pir_Emit.Emit_Entry_Alloca
                 (Ctx.E, Spill & " = alloca " & PTy & ", align " & Pir_Emit.Img (Aln));
               Pir_Emit.Emit_Inst
                 (Ctx.E, "store." & PTy & " " & To_String (V.Pir_Name)
                  & ", " & Spill & ", align " & Pir_Emit.Img (Aln));
               return Spill;
            end;

         when VK_Const_Int =>
            declare
               Spill : constant String := Pir_Emit.Next_Reg (Ctx.E, "ci");
               PTy   : Unbounded_String := To_Unbounded_String ("i64");
               Aln   : constant Natural := Natural'Max (1, V.Align);
            begin
               if Length (V.Pir_Type) > 0 then
                  PTy := V.Pir_Type;
               end if;
               Pir_Emit.Emit_Entry_Alloca
                 (Ctx.E, Spill & " = alloca " & To_String (PTy) & ", align " & Pir_Emit.Img (Aln));
               Pir_Emit.Emit_Inst
                 (Ctx.E, "store." & To_String (PTy) & " " & Pir_Emit.Img (Long_Long_Integer (V.Const_I64))
                  & ", " & Spill & ", align " & Pir_Emit.Img (Aln));
               return Spill;
            end;

         when VK_Const_Float =>
            declare
               Spill : constant String := Pir_Emit.Next_Reg (Ctx.E, "cf");
               PTy   : Unbounded_String := To_Unbounded_String ("f64");
               Aln   : constant Natural := Natural'Max (4, V.Align);
            begin
               if Length (V.Pir_Type) > 0 then
                  PTy := V.Pir_Type;
               end if;
               Pir_Emit.Emit_Entry_Alloca
                 (Ctx.E, Spill & " = alloca " & To_String (PTy) & ", align " & Pir_Emit.Img (Aln));
               Pir_Emit.Emit_Inst
                 (Ctx.E, "store." & To_String (PTy) & " " & Ada.Strings.Fixed.Trim (IEEE_Float_64'Image (V.Const_F64), Ada.Strings.Both)
                  & ", " & Spill & ", align " & Pir_Emit.Img (Aln));
               return Spill;
            end;
      end case;
   end Emit_Var_Addr;

   function Emit_Elem_Ptr (Ctx : Context; ETI : Type_Info; Base_Ptr : String; Idx_64 : String) return String is
      Sz : constant Natural := Elem_Storage_Size (ETI);
   begin
      if Sz = 0 then
         return Base_Ptr;
      end if;

      if ETI.Kind = TK_Scalar and then Length (ETI.Pir_Type) > 0 then
         declare
            EP : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
         begin
            Pir_Emit.Emit_Inst
              (Ctx.E, EP & " = elem_ptr " & To_String (ETI.Pir_Type) & ", " & Base_Ptr & ", " & Idx_64);
            return EP;
         end;
      else
         declare
            Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "eoff");
            EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx_64 & ", " & Pir_Emit.Img (Sz));
            Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & Base_Ptr & ", " & Off);
            return EP;
         end;
      end if;
   end Emit_Elem_Ptr;

   procedure Emit_Guarded_Memset_Zero
     (Ctx      : Context;
      Dst_Ptr  : String;
      Byte_Len : String;
      Align    : Positive := 1)
   is
      Pos_C  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mzpos");
      Do_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "mz_do");
      En_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "mz_end");
   begin
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      Pir_Emit.Emit_Inst (Ctx.E, Pos_C & " = cmp_gt_s.i64 " & Byte_Len & ", 0");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Pos_C & ", " & Do_Lbl & ", " & En_Lbl);
      Pir_Emit.Emit_Label (Ctx.E, Do_Lbl);
      Pir_Emit.Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Byte_Len & ", align " & Pir_Emit.Img (Align));
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & En_Lbl);
      Pir_Emit.Emit_Label (Ctx.E, En_Lbl);
   end Emit_Guarded_Memset_Zero;

   procedure Emit_Guarded_Memcpy
     (Ctx      : Context;
      Dst_Ptr  : String;
      Src_Ptr  : String;
      Byte_Len : String;
      Align    : Positive := 1)
   is
      Pos_C  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mcpos");
      Do_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "mc_do");
      En_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "mc_end");
   begin
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      Pir_Emit.Emit_Inst (Ctx.E, Pos_C & " = cmp_gt_s.i64 " & Byte_Len & ", 0");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Pos_C & ", " & Do_Lbl & ", " & En_Lbl);
      Pir_Emit.Emit_Label (Ctx.E, Do_Lbl);
      Pir_Emit.Emit_Inst
        (Ctx.E, "memcpy " & Dst_Ptr & ", " & Src_Ptr & ", " & Byte_Len & ", align " & Pir_Emit.Img (Align));
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & En_Lbl);
      Pir_Emit.Emit_Label (Ctx.E, En_Lbl);
   end Emit_Guarded_Memcpy;

   -- =========================================================================
   -- Unified LIFO Cleanup Stack
   -- =========================================================================

   function Cleanup_Depth (Ctx : Context) return Natural is
   begin
      return Natural (Cleanup_Vecs.Length (Ctx.Cleanups));
   end Cleanup_Depth;

   procedure Push_Cleanup (Ctx : Context; Kind : Cleanup_Kind; Reg : String) is
   begin
      Cleanup_Vecs.Append (Ctx.Cleanups, (Kind => Kind, Reg => To_Unbounded_String (Reg)));
   end Push_Cleanup;

   procedure Pop_Cleanup (Ctx : Context; Expected : Cleanup_Kind) is
   begin
      if not Cleanup_Vecs.Is_Empty (Ctx.Cleanups) then
         declare
            Top : constant Cleanup_Entry := Cleanup_Vecs.Last_Element (Ctx.Cleanups);
         begin
            if Top.Kind = Expected then
               Cleanup_Vecs.Delete_Last (Ctx.Cleanups);
            end if;
         end;
      end if;
   end Pop_Cleanup;

   procedure Emit_Unwind_To
     (Ctx          : Context;
      Target_Depth : Natural;
      Skip_SS      : Boolean := False)
   is
      Cur_D        : constant Natural := Natural (Cleanup_Vecs.Length (Ctx.Cleanups));
      Has_Real_Fin : Boolean := False;
      In_Task_Done : constant Boolean :=
        Target_Depth = 0
        and then Node_Valid (Ctx.Cur_Subp_Node)
        and then Get_Node (Ctx.Cur_Subp_Node).Elem_Kind = A_Declaration
        and then Get_Node (Ctx.Cur_Subp_Node).Decl_Kind = A_Task_Body_Declaration;
      Fin_Exc_Slot : Unbounded_String;

      function Find_Target_Handler return String is
      begin
         for HIdx in reverse Handler_Vecs.First_Index (Ctx.Handlers) .. Handler_Vecs.Last_Index (Ctx.Handlers) loop
            declare
               H : constant Handler_Entry := Handler_Vecs.Element (Ctx.Handlers, HIdx);
            begin
               if not H.In_Handler
                 and then H.Cleanup_Depth <= Target_Depth
                 and then Length (H.Handler_Label) > 0
               then
                  return To_String (H.Handler_Label);
               end if;
            end;
         end loop;
         return "";
      end Find_Target_Handler;
   begin
      if Pir_Emit.Is_Terminated (Ctx.E) or else Cur_D <= Target_Depth then
         return;
      end if;

      for I in reverse Target_Depth .. Cur_D - 1 loop
         declare
            C : constant Cleanup_Entry := Cleanup_Vecs.Element (Ctx.Cleanups, I);
            R : constant String := To_String (C.Reg);
         begin
            if C.Kind = CK_Fin_List
              and then not (R'Length > 7 and then R (R'First .. R'First + 6) = "__elab:")
            then
               Has_Real_Fin := True;
               exit;
            end if;
         end;
      end loop;

      if Has_Real_Fin and then not In_Task_Done then
         declare
            Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "fex");
         begin
            Pir_Emit.Emit_Entry_Alloca (Ctx.E, Slot & " = alloca i8, align 1");
            Pir_Emit.Emit_Inst (Ctx.E, "store.i8 0, " & Slot & ", align 1");
            Fin_Exc_Slot := To_Unbounded_String (Slot);
         end;
      end if;

      for I in reverse Target_Depth .. Cur_D - 1 loop
         declare
            C : constant Cleanup_Entry := Cleanup_Vecs.Element (Ctx.Cleanups, I);
            R : constant String := To_String (C.Reg);
         begin
            case C.Kind is
               when CK_Master =>
                  Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_master_leave(" & R & ")");
               when CK_Fin_List =>
                  if R'Length > 7 and then R (R'First .. R'First + 6) = "__elab:" then
                     declare
                        Eq_Idx : constant Natural := Ada.Strings.Fixed.Index (R, "=");
                     begin
                        if Eq_Idx > R'First + 7 and then Eq_Idx < R'Last then
                           declare
                              Flag_Sym  : constant String := R (R'First + 7 .. Eq_Idx - 1);
                              Save_Slot : constant String := R (Eq_Idx + 1 .. R'Last);
                              Val_R     : constant String := Pir_Emit.Next_Reg (Ctx.E, "abrv");
                              Ok_R      : constant String := Pir_Emit.Next_Reg (Ctx.E, "abok");
                              Addr_R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "abra");
                              L_Rst     : constant String := Pir_Emit.Next_Label (Ctx.E, "ab_rst");
                              L_Skp     : constant String := Pir_Emit.Next_Label (Ctx.E, "ab_skp");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Val_R & " = load.i8 " & Save_Slot & ", align 1");
                              Pir_Emit.Emit_Inst (Ctx.E, Ok_R & " = cmp_le_u.i8 " & Val_R & ", 1");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & Ok_R & ", " & L_Rst & ", " & L_Skp);
                              Pir_Emit.Emit_Label (Ctx.E, L_Rst);
                              Pir_Emit.Emit_Inst (Ctx.E, Addr_R & " = addr " & Flag_Sym);
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Val_R & ", " & Addr_R & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Skp);
                              Pir_Emit.Emit_Label (Ctx.E, L_Skp);
                           end;
                        end if;
                     end;
                  else
                     -- RM 7.6.1(14)-(16): Run all remaining cleanups even if Finalize raises,
                     -- ignoring exceptions during task completion and propagating Program_Error otherwise.
                     declare
                        L_Ok  : constant String := Pir_Emit.Next_Label (Ctx.E, "flok");
                        L_Exc : constant String := Pir_Emit.Next_Label (Ctx.E, "flex");
                        E_Reg : constant String := Pir_Emit.Next_Reg (Ctx.E, "fexc");
                     begin
                        Pir_Emit.Emit_Term
                          (Ctx.E,
                           "invoke @__ada_fin_leave(" & R & ") then " & L_Ok & " unwind " & L_Exc & "(exn)");
                        Pir_Emit.Emit_Label (Ctx.E, L_Exc, E_Reg & ": ptr");
                        if not In_Task_Done and then Length (Fin_Exc_Slot) > 0 then
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & To_String (Fin_Exc_Slot) & ", align 1");
                        end if;
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Ok);
                        Pir_Emit.Emit_Label (Ctx.E, L_Ok);
                     end;
                  end if;
               when CK_SS_Mark =>
                  if not Skip_SS then
                     Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_ss_release(" & R & ")");
                  end if;
               when CK_SP_Mark =>
                  Pir_Emit.Emit_Inst (Ctx.E, "stackrestore " & R);
               when CK_Prot_Lock =>
                  Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_prot_unlock_service(" & R & ")");
               when CK_Prot_Read_Lock =>
                  Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_prot_unlock(" & R & ")");
            end case;
         end;
      end loop;

      if Has_Real_Fin and then not In_Task_Done and then Length (Fin_Exc_Slot) > 0 then
         declare
            FV     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxv");
            FB     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxb");
            L_Rse  : constant String := Pir_Emit.Next_Label (Ctx.E, "flr");
            L_Done : constant String := Pir_Emit.Next_Label (Ctx.E, "fld");
            Tag_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftag");
            Tgt_H  : constant String := Find_Target_Handler;
         begin
            Pir_Emit.Emit_Inst (Ctx.E, FV & " = load.i8 " & To_String (Fin_Exc_Slot) & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, FB & " = cmp_ne.i8 " & FV & ", 0");
            Pir_Emit.Emit_Term (Ctx.E, "br " & FB & ", " & L_Rse & ", " & L_Done);
            Pir_Emit.Emit_Label (Ctx.E, L_Rse);
            Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = addr " & Program_Error_Tag (Ctx));
            if Tgt_H'Length > 0 then
               declare
                  L_Unr : constant String := Pir_Emit.Next_Label (Ctx.E, "flunr");
               begin
                  Pir_Emit.Emit_Term
                    (Ctx.E,
                     "invoke @__ada_raise(" & Tag_R & ") then " & L_Unr & " unwind " & Tgt_H & "(exn)");
                  Pir_Emit.Emit_Label (Ctx.E, L_Unr);
                  Pir_Emit.Emit_Term (Ctx.E, "unreachable");
               end;
            else
               Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_raise(" & Tag_R & ")");
               Pir_Emit.Emit_Term (Ctx.E, "unreachable");
            end if;
            Pir_Emit.Emit_Label (Ctx.E, L_Done);
         end;
      end if;
   end Emit_Unwind_To;

end A95_CG_State;
