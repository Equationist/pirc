-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 ASIS 2.0 implementation: Asis.Expressions.

with Ada.Containers.Vectors;
with A95_Ids;             use A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;          use Asis.Store;

package body Asis.Expressions is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   procedure Raise_Inappropriate (Query : Wide_String) with No_Return;

   procedure Raise_Inappropriate (Query : Wide_String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Asis.Errors.Value_Error,
         Diagnosis => Query & ": inappropriate element");
      raise Asis.Exceptions.ASIS_Inappropriate_Element;
   end Raise_Inappropriate;

   function Fetch_Expression (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Expression
           or else Rec.Expr_Kind = Not_An_Expression
         then
            Raise_Inappropriate (Query);
         end if;
         return Rec;
      end;
   end Fetch_Expression;

   function Fetch_Association (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Association
           or else Rec.Assoc_Kind = Not_An_Association
         then
            Raise_Inappropriate (Query);
         end if;
         return Rec;
      end;
   end Fetch_Association;

   function Safe_Elem (N : Node_Id) return Element is
   begin
      if not Node_Valid (N) then
         return Nil_Element;
      end if;
      return Make_Elem (N);
   end Safe_Elem;

   function Safe_List (S : List_Slice) return Element_List is
   begin
      if List_Length (S) = 0 then
         return Nil_Element_List;
      end if;
      return List_To_Elems (S);
   end Safe_List;

   function Make_Unowned_List_1 (N : Node_Id) return List_Slice is
      Orig_Parent : constant Node_Id :=
        (if Node_Valid (N) then Get_Node (N).Parent else Nil_Node_Id);
      S : constant List_Slice := Make_List_1 (N, Nil_Node_Id);
   begin
      if Node_Valid (N) then
         Set_Parent (N, Orig_Parent);
      end if;
      return S;
   end Make_Unowned_List_1;

   function Is_Attribute_Designator (N : Node_Id; Rec : Node_Rec) return Boolean is
   begin
      if not Node_Valid (Rec.Parent) then
         return False;
      end if;
      declare
         PR : constant Node_Rec := Get_Node (Rec.Parent);
      begin
         return PR.Elem_Kind = An_Expression
           and then PR.Expr_Kind = An_Attribute_Reference
           and then PR.C2 = N;
      end;
   end Is_Attribute_Designator;

   function Is_Pragma_Formal_Name (N : Node_Id; Rec : Node_Rec) return Boolean is
   begin
      if not Node_Valid (Rec.Parent) then
         return False;
      end if;
      declare
         PR : constant Node_Rec := Get_Node (Rec.Parent);
      begin
         return PR.Elem_Kind = An_Association
           and then PR.Assoc_Kind = A_Pragma_Argument_Association
           and then PR.C1 = N;
      end;
   end Is_Pragma_Formal_Name;

   function Is_Pragma_Actual_Name (N : Node_Id; Rec : Node_Rec) return Boolean is
   begin
      if not Node_Valid (Rec.Parent) then
         return False;
      end if;
      declare
         PR : constant Node_Rec := Get_Node (Rec.Parent);
      begin
         return PR.Elem_Kind = An_Association
           and then PR.Assoc_Kind = A_Pragma_Argument_Association
           and then PR.C2 = N;
      end;
   end Is_Pragma_Actual_Name;

   function Is_Dispatching_Call_Name (N : Node_Id; Rec : Node_Rec) return Boolean is
      Cur    : Node_Id := N;
      Parent : Node_Id := Rec.Parent;
   begin
      --  Unwrap enclosing Selected_Component if this name is its Selector (C2)
      if Node_Valid (Parent) then
         declare
            PR : constant Node_Rec := Get_Node (Parent);
         begin
            if PR.Elem_Kind = An_Expression
              and then PR.Expr_Kind = A_Selected_Component
              and then PR.C2 = Cur
            then
               Cur    := Parent;
               Parent := PR.Parent;
            end if;
         end;
      end if;

      if not Node_Valid (Parent) then
         return False;
      end if;

      declare
         PR : constant Node_Rec := Get_Node (Parent);
      begin
         return PR.Is_Dispatching_Call
           and then PR.C1 = Cur
           and then ((PR.Elem_Kind = An_Expression and then PR.Expr_Kind = A_Function_Call)
                     or else (PR.Elem_Kind = A_Statement
                              and then PR.Stmt_Kind = A_Procedure_Call_Statement));
      end;
   end Is_Dispatching_Call_Name;

   function Is_Function_Decl (N : Node_Id) return Boolean is
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (N);
      begin
         if R.Elem_Kind /= A_Declaration then
            return False;
         end if;
         return R.Decl_Kind in
             A_Function_Declaration
           | A_Function_Body_Declaration
           | A_Function_Body_Stub
           | A_Function_Renaming_Declaration
           | A_Function_Instantiation
           | A_Formal_Function_Declaration
           | A_Generic_Function_Declaration;
      end;
   end Is_Function_Decl;

   function Resolve_Decl_From_Def (Def : Node_Id) return Node_Id is
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Def);
      begin
         if R.Elem_Kind = A_Declaration then
            return Def;
         elsif R.Elem_Kind = A_Defining_Name then
            declare
               Par : Node_Id := R.Parent;
            begin
               if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Defining_Name then
                  Par := Get_Node (Par).Parent;
               end if;
               if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Declaration then
                  return Par;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Decl_From_Def;

   function Rightmost_Selector (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
   begin
      while Node_Valid (Cur) loop
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = An_Expression
              and then R.Expr_Kind = A_Selected_Component
            then
               Cur := R.C2;
            else
               return Cur;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Rightmost_Selector;

   function Resolve_Called_Function_Node (Expr_Rec : Node_Rec) return Node_Id is
   begin
      if Expr_Rec.Is_Dispatching_Call then
         return Nil_Node_Id;
      end if;

      if Node_Valid (Expr_Rec.C1) then
         declare
            C1_Rec : constant Node_Rec := Get_Node (Expr_Rec.C1);
         begin
            if C1_Rec.Elem_Kind = An_Expression
              and then C1_Rec.Expr_Kind = An_Explicit_Dereference
            then
               return Nil_Node_Id;
            end if;
         end;
      end if;

      if Is_Function_Decl (Expr_Rec.Sem_Decl) then
         return Expr_Rec.Sem_Decl;
      end if;

      declare
         D : constant Node_Id := Resolve_Decl_From_Def (Expr_Rec.Sem_Def);
      begin
         if Is_Function_Decl (D) then
            return D;
         end if;
      end;

      if Node_Valid (Expr_Rec.C1) then
         declare
            C1_Rec : constant Node_Rec := Get_Node (Expr_Rec.C1);
         begin
            if C1_Rec.Elem_Kind = An_Expression
              and then C1_Rec.Expr_Kind = An_Attribute_Reference
            then
               if Is_Function_Decl (C1_Rec.Sem_Decl) then
                  return C1_Rec.Sem_Decl;
               end if;
               declare
                  D : constant Node_Id := Resolve_Decl_From_Def (C1_Rec.Sem_Def);
               begin
                  if Is_Function_Decl (D) then
                     return D;
                  end if;
               end;
               return Nil_Node_Id;
            end if;
         end;

         declare
            Name_N : constant Node_Id := Rightmost_Selector (Expr_Rec.C1);
         begin
            if Node_Valid (Name_N) then
               declare
                  NR : constant Node_Rec := Get_Node (Name_N);
               begin
                  if Is_Function_Decl (NR.Sem_Decl) then
                     return NR.Sem_Decl;
                  end if;
                  declare
                     D : constant Node_Id := Resolve_Decl_From_Def (NR.Sem_Def);
                  begin
                     if Is_Function_Decl (D) then
                        return D;
                     end if;
                  end;
               end;
            end if;
         end;
      end if;

      return Nil_Node_Id;
   end Resolve_Called_Function_Node;

   --  Recursive syntactic walker for References / Is_Referenced
   procedure Collect_Refs
     (Cur        : Node_Id;
      Target_Def : Node_Id;
      Implicitly : Boolean;
      Stop_First : Boolean;
      Found_Any  : in out Boolean;
      Result     : in out Node_Vecs.Vector)
   is
      procedure Visit_Child (C : Node_Id) is
      begin
         if (not Stop_First or else not Found_Any) and then Node_Valid (C) then
            Collect_Refs (C, Target_Def, Implicitly, Stop_First, Found_Any, Result);
         end if;
      end Visit_Child;

      procedure Visit_List (S : List_Slice) is
         Len : constant Natural := List_Length (S);
      begin
         for I in 1 .. Len loop
            exit when Stop_First and then Found_Any;
            Visit_Child (List_Item (S, I));
         end loop;
      end Visit_List;
   begin
      if not Node_Valid (Cur) or else (Stop_First and then Found_Any) then
         return;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Cur);
      begin
         if not Implicitly and then R.Is_Part_Of_Implicit then
            return;
         end if;

         --  Check if this node is a reference to Target_Def
         if R.Elem_Kind = An_Expression
           and then R.Expr_Kind in
               An_Identifier
             | An_Operator_Symbol
             | A_Character_Literal
             | An_Enumeration_Literal
         then
            if not Is_Attribute_Designator (Cur, R)
              and then not Is_Pragma_Formal_Name (Cur, R)
            then
               if R.Sem_Def = Target_Def then
                  Found_Any := True;
                  if not Stop_First then
                     Result.Append (Cur);
                  end if;
                  return;
               elsif List_Length (R.L1) > 0 then
                  for I in 1 .. List_Length (R.L1) loop
                     if List_Item (R.L1, I) = Target_Def then
                        Found_Any := True;
                        if not Stop_First then
                           Result.Append (Cur);
                        end if;
                        return;
                     end if;
                  end loop;
               end if;
            end if;
            return;
         end if;

         --  Recurse into syntactic children in order of appearance
         case R.Elem_Kind is
            when Not_An_Element =>
               null;

            when A_Pragma =>
               Visit_List (R.L1);

            when A_Defining_Name =>
               Visit_Child (R.C1);
               Visit_Child (R.C2);

            when A_Declaration =>
               case R.Decl_Kind is
                  when A_Generic_Procedure_Declaration
                     | A_Generic_Function_Declaration
                     | A_Generic_Package_Declaration
                  =>
                     Visit_List (R.L5);
                     Visit_List (R.L1);
                     Visit_List (R.L2);
                     Visit_Child (R.C1);
                     Visit_List (R.L3);
                  when A_Package_Declaration =>
                     Visit_List (R.L1);
                     Visit_List (R.L2);
                     Visit_List (R.L3);
                  when A_Package_Body_Declaration
                     | A_Task_Body_Declaration
                     | A_Protected_Body_Declaration
                  =>
                     Visit_List (R.L1);
                     Visit_List (R.L2);
                     Visit_List (R.L3);
                     Visit_List (R.L4);
                  when others =>
                     Visit_List (R.L1);
                     Visit_Child (R.C1);
                     Visit_List (R.L2);
                     Visit_Child (R.C2);
                     Visit_Child (R.C3);
                     Visit_List (R.L3);
                     Visit_List (R.L4);
                     Visit_List (R.L5);
               end case;

            when A_Definition =>
               if R.Def_Kind = A_Type_Definition
                 and then R.Type_Kind in
                     An_Unconstrained_Array_Definition
                   | A_Constrained_Array_Definition
               then
                  Visit_List (R.L1);
                  Visit_Child (R.C1);
               elsif R.Def_Kind = A_Formal_Type_Definition
                 and then R.Formal_Type_Kind in
                     A_Formal_Unconstrained_Array_Definition
                   | A_Formal_Constrained_Array_Definition
               then
                  Visit_List (R.L1);
                  Visit_Child (R.C1);
               elsif (R.Def_Kind = A_Type_Definition
                      and then R.Type_Kind = An_Access_Type_Definition
                      and then R.Access_Type_Kind in Access_To_Subprogram_Definition)
                 or else (R.Def_Kind = A_Formal_Type_Definition
                          and then R.Formal_Type_Kind = A_Formal_Access_Type_Definition
                          and then R.Access_Type_Kind in Access_To_Subprogram_Definition)
               then
                  Visit_List (R.L1);
                  Visit_Child (R.C3);
               else
                  Visit_Child (R.C1);
                  Visit_Child (R.C2);
                  Visit_Child (R.C3);
                  Visit_List (R.L1);
                  Visit_List (R.L2);
               end if;

            when An_Expression =>
               if R.Expr_Kind = A_Function_Call
                 and then not R.Is_Prefix_Call
                 and then List_Length (R.L1) = 2
               then
                  --  Infix binary operator: Left Op Right
                  Visit_Child (List_Item (R.L1, 1));
                  Visit_Child (R.C1);
                  Visit_Child (List_Item (R.L1, 2));
               else
                  Visit_Child (R.C1);
                  Visit_Child (R.C2);
                  --  Note: only visit L1 (unnormalized children), never cached normalized L2
                  Visit_List (R.L1);
               end if;

            when An_Association =>
               case R.Assoc_Kind is
                  when A_Discriminant_Association
                     | A_Record_Component_Association
                     | An_Array_Component_Association
                  =>
                     Visit_List (R.L1);
                     Visit_Child (R.C2);
                  when others =>
                     Visit_Child (R.C1);
                     Visit_Child (R.C2);
               end case;

            when A_Statement =>
               Visit_List (R.Labels);
               Visit_Child (R.C1);
               Visit_Child (R.C2);
               case R.Stmt_Kind is
                  when A_Procedure_Call_Statement | An_Entry_Call_Statement =>
                     --  Only visit L1 (unnormalized params), never cached normalized L2
                     Visit_List (R.L1);
                  when others =>
                     Visit_List (R.L1);
                     Visit_List (R.L2);
                     Visit_List (R.L3);
               end case;

            when A_Path =>
               Visit_Child (R.C1);
               Visit_List (R.L1);
               Visit_List (R.L2);

            when A_Clause =>
               Visit_Child (R.C1);
               Visit_Child (R.C2);
               Visit_Child (R.C3);
               Visit_List (R.L1);

            when An_Exception_Handler =>
               Visit_Child (R.C1);
               Visit_List (R.L1);
               Visit_List (R.L2);
         end case;
      end;
   end Collect_Refs;

   --  Helpers for normalized function call parameters
   type Formal_Entry is record
      Def_Name     : Node_Id := Nil_Node_Id;
      Default_Expr : Node_Id := Nil_Node_Id;
   end record;

   package Formal_Vecs is new Ada.Containers.Vectors (Positive, Formal_Entry);

   function Get_Func_Formal_Profile (Expr_Rec : Node_Rec) return List_Slice is
      Decl_N : constant Node_Id := Resolve_Called_Function_Node (Expr_Rec);
   begin
      if Node_Valid (Decl_N) then
         declare
            DR : constant Node_Rec := Get_Node (Decl_N);
         begin
            if DR.Decl_Kind = A_Function_Instantiation
              and then Node_Valid (DR.Sem_Extra)
            then
               return Get_Node (DR.Sem_Extra).L2;
            end if;
            return DR.L2;
         end;
      end if;

      --  Access-to-function implicit or explicit dereference
      if Node_Valid (Expr_Rec.C1) then
         declare
            Pref_N : Node_Id := Expr_Rec.C1;
         begin
            if Get_Node (Pref_N).Elem_Kind = An_Expression
              and then Get_Node (Pref_N).Expr_Kind = An_Explicit_Dereference
            then
               Pref_N := Get_Node (Pref_N).C1;
            end if;
            if Node_Valid (Pref_N) then
               declare
                  Type_N : Node_Id := Get_Node (Pref_N).Sem_Type;
               begin
                  if Node_Valid (Type_N)
                    and then Get_Node (Type_N).Elem_Kind = A_Declaration
                  then
                     if Get_Node (Type_N).Decl_Kind = A_Subtype_Declaration
                       and then Node_Valid (Get_Node (Type_N).Sem_Base_Type)
                     then
                        Type_N := Get_Node (Type_N).Sem_Base_Type;
                     end if;
                     declare
                        View_N : constant Node_Id := Get_Node (Type_N).C2;
                     begin
                        if Node_Valid (View_N) then
                           declare
                              VR : constant Node_Rec := Get_Node (View_N);
                           begin
                              if VR.Elem_Kind = A_Definition
                                and then VR.Def_Kind = A_Type_Definition
                                and then VR.Type_Kind = An_Access_Type_Definition
                                and then VR.Access_Type_Kind in Access_To_Subprogram_Definition
                              then
                                 return VR.L1;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      return Empty_Slice;
   end Get_Func_Formal_Profile;

   function Build_Normalized_Func_Params (Call_Id : Node_Id) return Element_List is
      Rec : Node_Rec := Get_Node (Call_Id);
   begin
      if List_Length (Rec.L2) > 0 then
         return List_To_Elems (Rec.L2);
      end if;

      declare
         Profile : constant List_Slice := Get_Func_Formal_Profile (Rec);
         Formals : Formal_Vecs.Vector;
      begin
         for I in 1 .. List_Length (Profile) loop
            declare
               P_Node : constant Node_Id := List_Item (Profile, I);
            begin
               if Node_Valid (P_Node) then
                  declare
                     PR : constant Node_Rec := Get_Node (P_Node);
                  begin
                     for J in 1 .. List_Length (PR.L1) loop
                        Formals.Append
                          ((Def_Name     => List_Item (PR.L1, J),
                            Default_Expr => PR.C2));
                     end loop;
                  end;
               end if;
            end;
         end loop;

         if Formals.Is_Empty then
            if List_Length (Rec.L1) = 0 then
               return Nil_Element_List;
            end if;

            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     Orig_A : constant Node_Id := List_Item (Rec.L1, I);
                     ORec   : constant Node_Rec := Get_Node (Orig_A);
                     N_Id   : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, ORec.Span);
                     N_Rec  : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent              := Call_Id;
                     N_Rec.Assoc_Kind          := A_Parameter_Association;
                     N_Rec.Is_Normalized       := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.Is_Defaulted_Assoc  := False;
                     N_Rec.C1                  := ORec.C1;
                     N_Rec.C2                  := ORec.C2;
                     Set_Node (N_Id, N_Rec);
                     Norm_Nodes.Append (N_Id);
                  end;
               end loop;
               Rec.L2 := Make_List (Norm_Nodes, Call_Id);
               Set_Node (Call_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end if;

         declare
            Num_F   : constant Natural := Natural (Formals.Length);
            Matched : array (1 .. Num_F) of Node_Id := (others => Nil_Node_Id);
            Pos_Idx : Natural := 0;
         begin
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  A_Id : constant Node_Id := List_Item (Rec.L1, I);
                  ARec : constant Node_Rec := Get_Node (A_Id);
               begin
                  if not Node_Valid (ARec.C1) then
                     Pos_Idx := Pos_Idx + 1;
                     if Pos_Idx <= Num_F then
                        Matched (Pos_Idx) := ARec.C2;
                     end if;
                  else
                     declare
                        F_Rec   : constant Node_Rec := Get_Node (ARec.C1);
                        F_Lower : constant String := To_Lower (Name_Text (F_Rec.Name));
                     begin
                        for K in 1 .. Num_F loop
                           declare
                              FD : constant Node_Id := Formals.Element (K).Def_Name;
                           begin
                              if (Node_Valid (F_Rec.Sem_Def) and then F_Rec.Sem_Def = FD)
                                or else
                                (Node_Valid (FD)
                                 and then To_Lower (Name_Text (Get_Node (FD).Name)) = F_Lower)
                              then
                                 Matched (K) := ARec.C2;
                                 exit;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end loop;

            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for K in 1 .. Num_F loop
                  declare
                     FE    : constant Formal_Entry := Formals.Element (K);
                     N_Id  : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, Rec.Span);
                     N_Rec : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent              := Call_Id;
                     N_Rec.Assoc_Kind          := A_Parameter_Association;
                     N_Rec.Is_Normalized       := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.C1                  := FE.Def_Name;
                     if Node_Valid (Matched (K)) then
                        N_Rec.C2                 := Matched (K);
                        N_Rec.Is_Defaulted_Assoc := False;
                     else
                        N_Rec.C2                 := FE.Default_Expr;
                        N_Rec.Is_Defaulted_Assoc := True;
                     end if;
                     Set_Node (N_Id, N_Rec);
                     Norm_Nodes.Append (N_Id);
                  end;
               end loop;

               Rec.L2 := Make_List (Norm_Nodes, Call_Id);
               Set_Node (Call_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end;
      end;
   end Build_Normalized_Func_Params;

   --  Helpers for normalized record component associations
   procedure Collect_Record_Def_Components
     (Rec_Def_Id : Node_Id;
      Comps      : in out Node_Vecs.Vector)
   is
   begin
      if not Node_Valid (Rec_Def_Id) then
         return;
      end if;

      declare
         RDR : constant Node_Rec := Get_Node (Rec_Def_Id);
      begin
         if RDR.Elem_Kind /= A_Definition or else RDR.Def_Kind /= A_Record_Definition then
            return;
         end if;

         for I in 1 .. List_Length (RDR.L1) loop
            declare
               Item : constant Node_Id := List_Item (RDR.L1, I);
            begin
               if Node_Valid (Item) then
                  declare
                     IR : constant Node_Rec := Get_Node (Item);
                  begin
                     if IR.Elem_Kind = A_Declaration
                       and then IR.Decl_Kind = A_Component_Declaration
                     then
                        for J in 1 .. List_Length (IR.L1) loop
                           Comps.Append (List_Item (IR.L1, J));
                        end loop;
                     elsif IR.Elem_Kind = A_Definition
                       and then IR.Def_Kind = A_Variant_Part
                     then
                        for V_Idx in 1 .. List_Length (IR.L1) loop
                           declare
                              V_Node : constant Node_Id := List_Item (IR.L1, V_Idx);
                           begin
                              if Node_Valid (V_Node) then
                                 declare
                                    VR : constant Node_Rec := Get_Node (V_Node);
                                 begin
                                    for C_Idx in 1 .. List_Length (VR.L2) loop
                                       declare
                                          C_Node : constant Node_Id := List_Item (VR.L2, C_Idx);
                                       begin
                                          if Node_Valid (C_Node)
                                            and then Get_Node (C_Node).Elem_Kind = A_Declaration
                                            and then Get_Node (C_Node).Decl_Kind = A_Component_Declaration
                                          then
                                             for J in 1 .. List_Length (Get_Node (C_Node).L1) loop
                                                Comps.Append (List_Item (Get_Node (C_Node).L1, J));
                                             end loop;
                                          end if;
                                       end;
                                    end loop;
                                 end;
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end;
   end Collect_Record_Def_Components;

   procedure Collect_Record_Type_Components
     (Type_Decl_Id   : Node_Id;
      Extension_Only : Boolean;
      Comps          : in out Node_Vecs.Vector)
   is
      T_Id : Node_Id := Type_Decl_Id;
   begin
      if not Node_Valid (T_Id) then
         return;
      end if;

      --  Unwind subtype / private view to full type declaration
      for Depth in 1 .. 16 loop
         exit when not Node_Valid (T_Id);
         declare
            TR : constant Node_Rec := Get_Node (T_Id);
         begin
            if TR.Elem_Kind /= A_Declaration then
               return;
            end if;

            if TR.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (TR.Sem_Base_Type) and then TR.Sem_Base_Type /= T_Id then
                  T_Id := TR.Sem_Base_Type;
               else
                  return;
               end if;
            elsif TR.Decl_Kind in A_Private_Type_Declaration
                                | A_Private_Extension_Declaration
                                | An_Incomplete_Type_Declaration
            then
               if Node_Valid (TR.Sem_Decl) and then TR.Sem_Decl /= T_Id then
                  T_Id := TR.Sem_Decl;
               elsif Node_Valid (TR.Sem_Extra) and then TR.Sem_Extra /= T_Id then
                  T_Id := TR.Sem_Extra;
               else
                  return;
               end if;
            else
               exit;
            end if;
         end;
      end loop;

      if not Node_Valid (T_Id) then
         return;
      end if;

      declare
         TR : constant Node_Rec := Get_Node (T_Id);
      begin
         if TR.Elem_Kind /= A_Declaration
           or else TR.Decl_Kind /= An_Ordinary_Type_Declaration
         then
            return;
         end if;

         --  Discriminants (unless extension aggregate whose ancestor supplies them)
         if not Extension_Only and then Node_Valid (TR.C1) then
            declare
               DR : constant Node_Rec := Get_Node (TR.C1);
            begin
               if DR.Elem_Kind = A_Definition
                 and then DR.Def_Kind = A_Known_Discriminant_Part
               then
                  for I in 1 .. List_Length (DR.L1) loop
                     declare
                        Disc : constant Node_Id := List_Item (DR.L1, I);
                     begin
                        if Node_Valid (Disc) then
                           for J in 1 .. List_Length (Get_Node (Disc).L1) loop
                              Comps.Append (List_Item (Get_Node (Disc).L1, J));
                           end loop;
                        end if;
                     end;
                  end loop;
               end if;
            end;
         end if;

         if not Node_Valid (TR.C2) then
            return;
         end if;

         declare
            VR : constant Node_Rec := Get_Node (TR.C2);
         begin
            if VR.Elem_Kind = A_Definition and then VR.Def_Kind = A_Type_Definition then
               case VR.Type_Kind is
                  when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                     Collect_Record_Def_Components (VR.C1, Comps);
                  when A_Derived_Record_Extension_Definition =>
                     if not Extension_Only and then Node_Valid (VR.C1) then
                        --  Parent subtype indication -> subtype mark -> parent type
                        declare
                           Parent_Ind : constant Node_Rec := Get_Node (VR.C1);
                           Mark_N     : constant Node_Id :=
                             (if Parent_Ind.Elem_Kind = A_Definition
                                 and then Parent_Ind.Def_Kind = A_Subtype_Indication
                              then Rightmost_Selector (Parent_Ind.C1)
                              else Nil_Node_Id);
                        begin
                           if Node_Valid (Mark_N) then
                              declare
                                 P_Decl : constant Node_Id :=
                                   Resolve_Decl_From_Def (Get_Node (Mark_N).Sem_Def);
                              begin
                                 if Node_Valid (P_Decl) and then P_Decl /= T_Id then
                                    Collect_Record_Type_Components
                                      (P_Decl, Extension_Only => False, Comps => Comps);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                     Collect_Record_Def_Components (VR.C2, Comps);
                  when others =>
                     null;
               end case;
            end if;
         end;
      end;
   end Collect_Record_Type_Components;

   function Build_Normalized_Record_Assocs (Aggr_Id : Node_Id) return Element_List is
      Rec : Node_Rec := Get_Node (Aggr_Id);
   begin
      if List_Length (Rec.L1) = 0 then
         return Nil_Element_List;
      end if;

      if List_Length (Rec.L2) > 0 then
         return List_To_Elems (Rec.L2);
      end if;

      declare
         Comps : Node_Vecs.Vector;
      begin
         if Node_Valid (Rec.Sem_Type) then
            Collect_Record_Type_Components
              (Type_Decl_Id   => Rec.Sem_Type,
               Extension_Only => (Rec.Expr_Kind = An_Extension_Aggregate),
               Comps          => Comps);
         end if;

         if Comps.Is_Empty then
            --  Fallback: wrap each explicit association as normalized
            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     Orig_A : constant Node_Id := List_Item (Rec.L1, I);
                     ORec   : constant Node_Rec := Get_Node (Orig_A);
                     N_Id   : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, ORec.Span);
                     N_Rec  : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent              := Aggr_Id;
                     N_Rec.Assoc_Kind          := A_Record_Component_Association;
                     N_Rec.Is_Normalized       := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.Is_Defaulted_Assoc  := False;
                     N_Rec.L1                  := ORec.L1;
                     N_Rec.C2                  := ORec.C2;
                     Set_Node (N_Id, N_Rec);
                     Norm_Nodes.Append (N_Id);
                  end;
               end loop;
               Rec.L2 := Make_List (Norm_Nodes, Aggr_Id);
               Set_Node (Aggr_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end if;

         declare
            Num_C       : constant Natural := Natural (Comps.Length);
            Matched     : array (1 .. Num_C) of Node_Id := (others => Nil_Node_Id);
            Others_Expr : Node_Id := Nil_Node_Id;
            Pos_Idx     : Natural := 0;
         begin
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  A_Id : constant Node_Id := List_Item (Rec.L1, I);
                  ARec : constant Node_Rec := Get_Node (A_Id);
               begin
                  if List_Length (ARec.L1) = 0 then
                     Pos_Idx := Pos_Idx + 1;
                     if Pos_Idx <= Num_C then
                        Matched (Pos_Idx) := ARec.C2;
                     end if;
                  else
                     for J in 1 .. List_Length (ARec.L1) loop
                        declare
                           Ch_Id : constant Node_Id := List_Item (ARec.L1, J);
                           Ch_R  : constant Node_Rec := Get_Node (Ch_Id);
                        begin
                           if Ch_R.Elem_Kind = A_Definition
                             and then Ch_R.Def_Kind = An_Others_Choice
                           then
                              Others_Expr := ARec.C2;
                           else
                              declare
                                 Ch_Lower : constant String := To_Lower (Name_Text (Ch_R.Name));
                              begin
                                 for K in 1 .. Num_C loop
                                    declare
                                       CD : constant Node_Id := Comps.Element (K);
                                    begin
                                       if (Node_Valid (Ch_R.Sem_Def) and then Ch_R.Sem_Def = CD)
                                         or else
                                         (Node_Valid (CD)
                                          and then To_Lower (Name_Text (Get_Node (CD).Name))
                                                   = Ch_Lower)
                                       then
                                          Matched (K) := ARec.C2;
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end loop;

            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for K in 1 .. Num_C loop
                  declare
                     Expr_Id : constant Node_Id :=
                       (if Node_Valid (Matched (K)) then Matched (K) else Others_Expr);
                  begin
                     if Node_Valid (Expr_Id) then
                        declare
                           N_Id  : constant Node_Id :=
                             New_Node (Rec.Unit, An_Association, Rec.Span);
                           N_Rec : Node_Rec := Get_Node (N_Id);
                        begin
                           N_Rec.Parent              := Aggr_Id;
                           N_Rec.Assoc_Kind          := A_Record_Component_Association;
                           N_Rec.Is_Normalized       := True;
                           N_Rec.Is_Part_Of_Implicit := True;
                           N_Rec.Is_Defaulted_Assoc  := False;
                           N_Rec.L1                  := Make_Unowned_List_1 (Comps.Element (K));
                           N_Rec.C2                  := Expr_Id;
                           Set_Node (N_Id, N_Rec);
                           Norm_Nodes.Append (N_Id);
                        end;
                     end if;
                  end;
               end loop;

               Rec.L2 := Make_List (Norm_Nodes, Aggr_Id);
               Set_Node (Aggr_Id, Rec);
               return Safe_List (Rec.L2);
            end;
         end;
      end;
   end Build_Normalized_Record_Assocs;

   -- =========================================================================
   -- 17.1 function Corresponding_Expression_Type
   -- =========================================================================

   function Corresponding_Expression_Type (Expression : in Asis.Expression)
                                           return Asis.Declaration
   is
      N   : constant Node_Id := Elem_Node (Expression);
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Corresponding_Expression_Type");
   begin
      if Rec.Is_Class_Wide or else Is_Attribute_Designator (N, Rec) then
         return Nil_Element;
      end if;

      if not Node_Valid (Rec.Sem_Type) then
         return Nil_Element;
      end if;

      declare
         T_Id : Node_Id := Rec.Sem_Type;
         TR   : Node_Rec := Get_Node (T_Id);
      begin
         if TR.Is_Class_Wide then
            return Nil_Element;
         end if;

         if TR.Elem_Kind = A_Defining_Name then
            T_Id := Resolve_Decl_From_Def (T_Id);
            if not Node_Valid (T_Id) then
               return Nil_Element;
            end if;
            TR := Get_Node (T_Id);
         end if;

         if TR.Elem_Kind = A_Declaration
           and then TR.Decl_Kind in
               A_Type_Declaration
             | A_Subtype_Declaration
             | A_Formal_Type_Declaration
         then
            return Make_Elem (T_Id);
         end if;

         return Nil_Element;
      end;
   end Corresponding_Expression_Type;

   -- =========================================================================
   -- 17.2 function Value_Image
   -- =========================================================================

   function Value_Image (Expression : in Asis.Expression) return Wide_String is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Value_Image");
   begin
      case Rec.Expr_Kind is
         when An_Integer_Literal | A_Real_Literal | A_String_Literal =>
            return Name_Wide (Rec.Name);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Value_Image");
      end case;
   end Value_Image;

   -- =========================================================================
   -- 17.3 function Name_Image
   -- =========================================================================

   function Name_Image (Expression : in Asis.Expression) return Program_Text is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Name_Image");
   begin
      case Rec.Expr_Kind is
         when An_Identifier
            | An_Operator_Symbol
            | A_Character_Literal
            | An_Enumeration_Literal
         =>
            return Name_Wide (Rec.Name);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Name_Image");
      end case;
   end Name_Image;

   -- =========================================================================
   -- 17.4 function References
   -- =========================================================================

   function References (Name           : in Asis.Element;
                        Within_Element : in Asis.Element;
                        Implicitly     : in Boolean := False)
                        return Asis.Name_List
   is
      Name_N   : constant Node_Id := Elem_Node (Name);
      Within_N : constant Node_Id := Elem_Node (Within_Element);
   begin
      if not Node_Valid (Name_N)
        or else Get_Node (Name_N).Elem_Kind /= A_Defining_Name
        or else Get_Node (Name_N).Def_Name_Kind = Not_A_Defining_Name
      then
         Raise_Inappropriate ("Asis.Expressions.References");
      end if;

      if not Node_Valid (Within_N) then
         Raise_Inappropriate ("Asis.Expressions.References");
      end if;

      declare
         Result    : Node_Vecs.Vector;
         Found_Any : Boolean := False;
      begin
         Collect_Refs
           (Cur        => Within_N,
            Target_Def => Name_N,
            Implicitly => Implicitly,
            Stop_First => False,
            Found_Any  => Found_Any,
            Result     => Result);
         if Result.Is_Empty then
            return Nil_Element_List;
         end if;
         return Vec_To_Elems (Result);
      end;
   end References;

   -- =========================================================================
   -- 17.5 function Is_Referenced
   -- =========================================================================

   function Is_Referenced (Name           : in Asis.Element;
                           Within_Element : in Asis.Element;
                           Implicitly     : in Boolean := False)
                           return Boolean
   is
      Name_N   : constant Node_Id := Elem_Node (Name);
      Within_N : constant Node_Id := Elem_Node (Within_Element);
   begin
      if not Node_Valid (Name_N)
        or else Get_Node (Name_N).Elem_Kind /= A_Defining_Name
        or else Get_Node (Name_N).Def_Name_Kind = Not_A_Defining_Name
        or else not Node_Valid (Within_N)
      then
         return False;
      end if;

      declare
         Dummy     : Node_Vecs.Vector;
         Found_Any : Boolean := False;
      begin
         Collect_Refs
           (Cur        => Within_N,
            Target_Def => Name_N,
            Implicitly => Implicitly,
            Stop_First => True,
            Found_Any  => Found_Any,
            Result     => Dummy);
         return Found_Any;
      end;
   end Is_Referenced;

   -- =========================================================================
   -- 17.6 function Corresponding_Name_Definition
   -- =========================================================================

   function Corresponding_Name_Definition (Reference : in Asis.Expression)
                                           return Asis.Defining_Name
   is
      N   : constant Node_Id := Elem_Node (Reference);
      Rec : constant Node_Rec :=
        Fetch_Expression (Reference, "Asis.Expressions.Corresponding_Name_Definition");
   begin
      case Rec.Expr_Kind is
         when An_Identifier
            | An_Operator_Symbol
            | A_Character_Literal
            | An_Enumeration_Literal
         =>
            null;
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition");
      end case;

      if Is_Attribute_Designator (N, Rec) or else Is_Pragma_Formal_Name (N, Rec) then
         Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition");
      end if;

      --  Ambiguous pragma reference (more than one entity)
      if List_Length (Rec.L1) > 1 then
         Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition");
      end if;

      --  Unresolved pragma-specific or ignored pragma identifier
      if Is_Pragma_Actual_Name (N, Rec)
        and then not Node_Valid (Rec.Sem_Def)
        and then List_Length (Rec.L1) = 0
      then
         Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition");
      end if;

      if Is_Dispatching_Call_Name (N, Rec) then
         return Nil_Element;
      end if;

      if Node_Valid (Rec.Sem_Def)
        and then Get_Node (Rec.Sem_Def).Elem_Kind = A_Defining_Name
      then
         return Make_Elem (Rec.Sem_Def);
      end if;

      if List_Length (Rec.L1) = 1 then
         return Safe_Elem (List_Item (Rec.L1, 1));
      end if;

      return Nil_Element;
   end Corresponding_Name_Definition;

   -- =========================================================================
   -- 17.7 function Corresponding_Name_Definition_List
   -- =========================================================================

   function Corresponding_Name_Definition_List (Reference : in Asis.Element)
                                                return Asis.Defining_Name_List
   is
      N   : constant Node_Id := Elem_Node (Reference);
      Rec : constant Node_Rec :=
        Fetch_Expression (Reference, "Asis.Expressions.Corresponding_Name_Definition_List");
   begin
      case Rec.Expr_Kind is
         when An_Identifier
            | An_Operator_Symbol
            | A_Character_Literal
            | An_Enumeration_Literal
         =>
            null;
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition_List");
      end case;

      if Is_Attribute_Designator (N, Rec) or else Is_Pragma_Formal_Name (N, Rec) then
         Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition_List");
      end if;

      if List_Length (Rec.L1) > 0 then
         return List_To_Elems (Rec.L1);
      end if;

      if Is_Pragma_Actual_Name (N, Rec) and then not Node_Valid (Rec.Sem_Def) then
         Raise_Inappropriate ("Asis.Expressions.Corresponding_Name_Definition_List");
      end if;

      if Is_Dispatching_Call_Name (N, Rec) then
         return Nil_Element_List;
      end if;

      if Node_Valid (Rec.Sem_Def)
        and then Get_Node (Rec.Sem_Def).Elem_Kind = A_Defining_Name
      then
         return (1 => Make_Elem (Rec.Sem_Def));
      end if;

      return Nil_Element_List;
   end Corresponding_Name_Definition_List;

   -- =========================================================================
   -- 17.8 function Corresponding_Name_Declaration
   -- =========================================================================

   function Corresponding_Name_Declaration (Reference : in Asis.Expression)
                                            return Asis.Element
   is
      Def   : constant Asis.Defining_Name := Corresponding_Name_Definition (Reference);
      Def_N : constant Node_Id := Elem_Node (Def);
   begin
      if not Node_Valid (Def_N) then
         return Nil_Element;
      end if;

      declare
         Par : Node_Id := Get_Node (Def_N).Parent;
      begin
         if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Defining_Name then
            Par := Get_Node (Par).Parent;
         end if;
         return Safe_Elem (Par);
      end;
   end Corresponding_Name_Declaration;

   -- =========================================================================
   -- 17.9 function Prefix
   -- =========================================================================

   function Prefix (Expression : in Asis.Expression) return Asis.Expression is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Prefix");
   begin
      case Rec.Expr_Kind is
         when An_Explicit_Dereference
            | An_Attribute_Reference
            | A_Function_Call
            | An_Indexed_Component
            | A_Selected_Component
            | A_Slice
         =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Prefix");
      end case;
   end Prefix;

   -- =========================================================================
   -- 17.10 function Index_Expressions
   -- =========================================================================

   function Index_Expressions (Expression : in Asis.Expression)
                               return Asis.Expression_List
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Index_Expressions");
   begin
      if Rec.Expr_Kind /= An_Indexed_Component then
         Raise_Inappropriate ("Asis.Expressions.Index_Expressions");
      end if;
      return Safe_List (Rec.L1);
   end Index_Expressions;

   -- =========================================================================
   -- 17.11 function Slice_Range
   -- =========================================================================

   function Slice_Range (Expression : in Asis.Expression)
                         return Asis.Discrete_Range
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Slice_Range");
   begin
      if Rec.Expr_Kind /= A_Slice then
         Raise_Inappropriate ("Asis.Expressions.Slice_Range");
      end if;
      return Safe_Elem (Rec.C2);
   end Slice_Range;

   -- =========================================================================
   -- 17.12 function Selector
   -- =========================================================================

   function Selector (Expression : in Asis.Expression)
                      return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Selector");
   begin
      if Rec.Expr_Kind /= A_Selected_Component then
         Raise_Inappropriate ("Asis.Expressions.Selector");
      end if;
      return Safe_Elem (Rec.C2);
   end Selector;

   -- =========================================================================
   -- 17.13 function Attribute_Designator_Identifier
   -- =========================================================================

   function Attribute_Designator_Identifier
           (Expression : in Asis.Expression)
            return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Attribute_Designator_Identifier");
   begin
      if Rec.Expr_Kind /= An_Attribute_Reference then
         Raise_Inappropriate ("Asis.Expressions.Attribute_Designator_Identifier");
      end if;
      return Safe_Elem (Rec.C2);
   end Attribute_Designator_Identifier;

   -- =========================================================================
   -- 17.14 function Attribute_Designator_Expressions
   -- =========================================================================

   function Attribute_Designator_Expressions
           (Expression : in Asis.Expression)
            return Asis.Expression_List
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Attribute_Designator_Expressions");
   begin
      if Rec.Expr_Kind /= An_Attribute_Reference then
         Raise_Inappropriate ("Asis.Expressions.Attribute_Designator_Expressions");
      end if;

      case Rec.Attr_Kind is
         when A_First_Attribute
            | A_Last_Attribute
            | A_Length_Attribute
            | A_Range_Attribute
            | An_Implementation_Defined_Attribute
            | An_Unknown_Attribute
         =>
            return Safe_List (Rec.L1);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Attribute_Designator_Expressions");
      end case;
   end Attribute_Designator_Expressions;

   -- =========================================================================
   -- 17.15 function Record_Component_Associations
   -- =========================================================================

   function Record_Component_Associations
                 (Expression : in Asis.Expression;
                  Normalized : in Boolean := False)
                  return Asis.Association_List
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Record_Component_Associations");
   begin
      case Rec.Expr_Kind is
         when A_Record_Aggregate | An_Extension_Aggregate =>
            if not Normalized then
               return Safe_List (Rec.L1);
            end if;
            return Build_Normalized_Record_Assocs (Elem_Node (Expression));
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Record_Component_Associations");
      end case;
   end Record_Component_Associations;

   -- =========================================================================
   -- 17.16 function Extension_Aggregate_Expression
   -- =========================================================================

   function Extension_Aggregate_Expression
                             (Expression : in Asis.Expression)
                              return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Extension_Aggregate_Expression");
   begin
      if Rec.Expr_Kind /= An_Extension_Aggregate then
         Raise_Inappropriate ("Asis.Expressions.Extension_Aggregate_Expression");
      end if;
      return Safe_Elem (Rec.C1);
   end Extension_Aggregate_Expression;

   -- =========================================================================
   -- 17.17 function Array_Component_Associations
   -- =========================================================================

   function Array_Component_Associations
                 (Expression : in Asis.Expression)
                  return Asis.Association_List
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Array_Component_Associations");
   begin
      case Rec.Expr_Kind is
         when A_Positional_Array_Aggregate | A_Named_Array_Aggregate =>
            return Safe_List (Rec.L1);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Array_Component_Associations");
      end case;
   end Array_Component_Associations;

   -- =========================================================================
   -- 17.18 function Array_Component_Choices
   -- =========================================================================

   function Array_Component_Choices
           (Association : in Asis.Association)
            return Asis.Expression_List
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Array_Component_Choices");
   begin
      if Rec.Assoc_Kind /= An_Array_Component_Association then
         Raise_Inappropriate ("Asis.Expressions.Array_Component_Choices");
      end if;
      return Safe_List (Rec.L1);
   end Array_Component_Choices;

   -- =========================================================================
   -- 17.19 function Record_Component_Choices
   -- =========================================================================

   function Record_Component_Choices
           (Association : in Asis.Association)
            return Asis.Expression_List
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Record_Component_Choices");
   begin
      if Rec.Assoc_Kind /= A_Record_Component_Association then
         Raise_Inappropriate ("Asis.Expressions.Record_Component_Choices");
      end if;
      return Safe_List (Rec.L1);
   end Record_Component_Choices;

   -- =========================================================================
   -- 17.20 function Component_Expression
   -- =========================================================================

   function Component_Expression (Association : in Asis.Association)
                                  return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Component_Expression");
   begin
      case Rec.Assoc_Kind is
         when A_Record_Component_Association | An_Array_Component_Association =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Component_Expression");
      end case;
   end Component_Expression;

   -- =========================================================================
   -- 17.21 function Formal_Parameter
   -- =========================================================================

   function Formal_Parameter (Association : in Asis.Association)
                              return Asis.Element
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Formal_Parameter");
   begin
      case Rec.Assoc_Kind is
         when A_Parameter_Association
            | A_Generic_Association
            | A_Pragma_Argument_Association
         =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Formal_Parameter");
      end case;
   end Formal_Parameter;

   -- =========================================================================
   -- 17.22 function Actual_Parameter
   -- =========================================================================

   function Actual_Parameter (Association : in Asis.Association)
                              return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Actual_Parameter");
   begin
      case Rec.Assoc_Kind is
         when A_Parameter_Association
            | A_Generic_Association
            | A_Pragma_Argument_Association
         =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Actual_Parameter");
      end case;
   end Actual_Parameter;

   -- =========================================================================
   -- 17.23 function Discriminant_Selector_Names
   -- =========================================================================

   function Discriminant_Selector_Names
               (Association : in Asis.Discriminant_Association)
               return Asis.Expression_List
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Discriminant_Selector_Names");
   begin
      if Rec.Assoc_Kind /= A_Discriminant_Association then
         Raise_Inappropriate ("Asis.Expressions.Discriminant_Selector_Names");
      end if;
      return Safe_List (Rec.L1);
   end Discriminant_Selector_Names;

   -- =========================================================================
   -- 17.24 function Discriminant_Expression
   -- =========================================================================

   function Discriminant_Expression
               (Association : in Asis.Discriminant_Association)
               return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Association (Association, "Asis.Expressions.Discriminant_Expression");
   begin
      if Rec.Assoc_Kind /= A_Discriminant_Association then
         Raise_Inappropriate ("Asis.Expressions.Discriminant_Expression");
      end if;
      return Safe_Elem (Rec.C2);
   end Discriminant_Expression;

   -- =========================================================================
   -- 17.25 function Is_Normalized
   -- =========================================================================

   function Is_Normalized (Association : in Asis.Association) return Boolean is
      N : constant Node_Id := Elem_Node (Association);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Association then
            return False;
         end if;
         case Rec.Assoc_Kind is
            when A_Discriminant_Association
               | A_Record_Component_Association
               | A_Parameter_Association
               | A_Generic_Association
            =>
               return Rec.Is_Normalized;
            when others =>
               return False;
         end case;
      end;
   end Is_Normalized;

   -- =========================================================================
   -- 17.26 function Is_Defaulted_Association
   -- =========================================================================

   function Is_Defaulted_Association
       (Association : in Asis.Association) return Boolean
   is
      N : constant Node_Id := Elem_Node (Association);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Association then
            return False;
         end if;
         case Rec.Assoc_Kind is
            when A_Parameter_Association | A_Generic_Association =>
               return Rec.Is_Defaulted_Assoc;
            when others =>
               return False;
         end case;
      end;
   end Is_Defaulted_Association;

   -- =========================================================================
   -- 17.27 function Expression_Parenthesized
   -- =========================================================================

   function Expression_Parenthesized (Expression : in Asis.Expression)
                                      return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Expression_Parenthesized");
   begin
      if Rec.Expr_Kind /= A_Parenthesized_Expression then
         Raise_Inappropriate ("Asis.Expressions.Expression_Parenthesized");
      end if;
      return Safe_Elem (Rec.C1);
   end Expression_Parenthesized;

   -- =========================================================================
   -- 17.28 function Is_Prefix_Call
   -- =========================================================================

   function Is_Prefix_Call (Expression : in Asis.Expression) return Boolean is
      N : constant Node_Id := Elem_Node (Expression);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind = An_Expression and then Rec.Expr_Kind = A_Function_Call then
            return Rec.Is_Prefix_Call;
         end if;
         return False;
      end;
   end Is_Prefix_Call;

   -- =========================================================================
   -- 17.29 function Corresponding_Called_Function
   -- =========================================================================

   function Corresponding_Called_Function
           (Expression : in Asis.Expression)
            return Asis.Declaration
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Corresponding_Called_Function");
   begin
      if Rec.Expr_Kind /= A_Function_Call then
         Raise_Inappropriate ("Asis.Expressions.Corresponding_Called_Function");
      end if;
      return Safe_Elem (Resolve_Called_Function_Node (Rec));
   end Corresponding_Called_Function;

   -- =========================================================================
   -- 17.30 function Function_Call_Parameters
   -- =========================================================================

   function Function_Call_Parameters (Expression : in Asis.Expression;
                                      Normalized : in Boolean := False)
                                      return Asis.Association_List
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Function_Call_Parameters");
   begin
      if Rec.Expr_Kind /= A_Function_Call then
         Raise_Inappropriate ("Asis.Expressions.Function_Call_Parameters");
      end if;

      if not Normalized then
         return Safe_List (Rec.L1);
      end if;

      if Node_Valid (Rec.C1)
        and then Get_Node (Rec.C1).Elem_Kind = An_Expression
        and then Get_Node (Rec.C1).Expr_Kind = An_Attribute_Reference
      then
         Raise_Inappropriate ("Asis.Expressions.Function_Call_Parameters");
      end if;

      if Rec.Is_Dispatching_Call then
         return Nil_Element_List;
      end if;

      return Build_Normalized_Func_Params (Elem_Node (Expression));
   end Function_Call_Parameters;

   -- =========================================================================
   -- 17.31 function Short_Circuit_Operation_Left_Expression
   -- =========================================================================

   function Short_Circuit_Operation_Left_Expression
               (Expression : in Asis.Expression)
               return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression
          (Expression, "Asis.Expressions.Short_Circuit_Operation_Left_Expression");
   begin
      case Rec.Expr_Kind is
         when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate
              ("Asis.Expressions.Short_Circuit_Operation_Left_Expression");
      end case;
   end Short_Circuit_Operation_Left_Expression;

   -- =========================================================================
   -- 17.32 function Short_Circuit_Operation_Right_Expression
   -- =========================================================================

   function Short_Circuit_Operation_Right_Expression
               (Expression : in Asis.Expression)
               return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression
          (Expression, "Asis.Expressions.Short_Circuit_Operation_Right_Expression");
   begin
      case Rec.Expr_Kind is
         when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate
              ("Asis.Expressions.Short_Circuit_Operation_Right_Expression");
      end case;
   end Short_Circuit_Operation_Right_Expression;

   -- =========================================================================
   -- 17.33 function Membership_Test_Expression
   -- =========================================================================

   function Membership_Test_Expression (Expression : in Asis.Expression)
                                        return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Membership_Test_Expression");
   begin
      case Rec.Expr_Kind is
         when An_In_Range_Membership_Test
            | A_Not_In_Range_Membership_Test
            | An_In_Type_Membership_Test
            | A_Not_In_Type_Membership_Test
         =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Membership_Test_Expression");
      end case;
   end Membership_Test_Expression;

   -- =========================================================================
   -- 17.34 function Membership_Test_Range
   -- =========================================================================

   function Membership_Test_Range
               (Expression : in Asis.Expression)
               return Asis.Range_Constraint
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Membership_Test_Range");
   begin
      case Rec.Expr_Kind is
         when An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Membership_Test_Range");
      end case;
   end Membership_Test_Range;

   -- =========================================================================
   -- 17.35 function Membership_Test_Subtype_Mark
   -- =========================================================================

   function Membership_Test_Subtype_Mark
               (Expression : in Asis.Expression)
               return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Membership_Test_Subtype_Mark");
   begin
      case Rec.Expr_Kind is
         when An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate ("Asis.Expressions.Membership_Test_Subtype_Mark");
      end case;
   end Membership_Test_Subtype_Mark;

   -- =========================================================================
   -- 17.36 function Converted_Or_Qualified_Subtype_Mark
   -- =========================================================================

   function Converted_Or_Qualified_Subtype_Mark
                  (Expression : in Asis.Expression)
                   return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression
          (Expression, "Asis.Expressions.Converted_Or_Qualified_Subtype_Mark");
   begin
      case Rec.Expr_Kind is
         when A_Type_Conversion | A_Qualified_Expression =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate
              ("Asis.Expressions.Converted_Or_Qualified_Subtype_Mark");
      end case;
   end Converted_Or_Qualified_Subtype_Mark;

   -- =========================================================================
   -- 17.37 function Converted_Or_Qualified_Expression
   -- =========================================================================

   function Converted_Or_Qualified_Expression
                  (Expression : in Asis.Expression)
                   return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression
          (Expression, "Asis.Expressions.Converted_Or_Qualified_Expression");
   begin
      case Rec.Expr_Kind is
         when A_Type_Conversion | A_Qualified_Expression =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate
              ("Asis.Expressions.Converted_Or_Qualified_Expression");
      end case;
   end Converted_Or_Qualified_Expression;

   -- =========================================================================
   -- 17.38 function Allocator_Subtype_Indication
   -- =========================================================================

   function Allocator_Subtype_Indication (Expression : in Asis.Expression)
                                          return Asis.Subtype_Indication
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Allocator_Subtype_Indication");
   begin
      if Rec.Expr_Kind /= An_Allocation_From_Subtype then
         Raise_Inappropriate ("Asis.Expressions.Allocator_Subtype_Indication");
      end if;
      return Safe_Elem (Rec.C1);
   end Allocator_Subtype_Indication;

   -- =========================================================================
   -- 17.39 function Allocator_Qualified_Expression
   -- =========================================================================

   function Allocator_Qualified_Expression (Expression : in Asis.Expression)
                                            return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Expression (Expression, "Asis.Expressions.Allocator_Qualified_Expression");
   begin
      if Rec.Expr_Kind /= An_Allocation_From_Qualified_Expression then
         Raise_Inappropriate ("Asis.Expressions.Allocator_Qualified_Expression");
      end if;
      return Safe_Elem (Rec.C1);
   end Allocator_Qualified_Expression;

end Asis.Expressions;
