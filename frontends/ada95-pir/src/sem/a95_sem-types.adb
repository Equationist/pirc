-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 (ISO/IEC 8652:1995) type system: classification, subtypes,
-- derived/tagged types, class-wide T'Class, primitive dispatch tables,
-- abstract rules, controlled types, freezing (RM 13.14), conformance
-- (RM 6.3.1), accessibility levels (RM 3.10.2), predefined operators
-- (RM 4.5), and static scalar bounds (RM 4.9).

with A95_Containers.Vectors;
with Asis;
with A95_Univ;
with A95_Sem.Scopes;
with A95_Sem.Exprs;

package body A95_Sem.Types is

   use Asis;
   use A95_Univ;

   Max_Walk : constant Positive := 64;

   -- =========================================================================
   -- Internal Helpers: Name, AST Resolution & Unwinding
   -- =========================================================================

   function Decl_Name_Str (Decl : Node_Id) return String is
      Nm : constant Name_Id := Simple_Name (Decl);
   begin
      if Nm = Nil_Name_Id then
         return "<anonymous>";
      end if;
      return Name_Text (Nm);
   end Decl_Name_Str;

   -- Normalize a defining name, expression, or subtype indication to a type/subtype decl
   function Resolve_Type_Node (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
      Rec : Node_Rec;
   begin
      for Step in 1 .. 16 loop
         if not Node_Valid (Cur) then
            return Nil_Node_Id;
         end if;
         Rec := Get_Node (Cur);
         case Rec.Elem_Kind is
            when A_Declaration =>
               return Cur;

            when A_Defining_Name =>
               declare
                  D : constant Node_Id := Decl_Of_Def_Name (Cur);
               begin
                  if Node_Valid (D) and then D /= Cur then
                     Cur := D;
                  else
                     return Nil_Node_Id;
                  end if;
               end;

            when A_Definition =>
               if Node_Valid (Rec.Sem_Type) and then Rec.Sem_Type /= Cur then
                  Cur := Rec.Sem_Type;
               elsif Rec.Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Rec.C1)
               then
                  Cur := Rec.C1;
               elsif Rec.Def_Kind = A_Component_Definition
                 and then Node_Valid (Rec.C1)
               then
                  Cur := Rec.C1;
               elsif (Rec.Def_Kind = A_Discrete_Subtype_Definition or else Rec.Def_Kind = A_Discrete_Range)
                 and then Rec.Disc_Range_Kind = A_Discrete_Subtype_Indication
                 and then Node_Valid (Rec.C1)
               then
                  Cur := Rec.C1;
               elsif Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                  Cur := Rec.Sem_Decl;
               else
                  return Nil_Node_Id;
               end if;

            when An_Expression =>
               if Node_Valid (Rec.Sem_Type)
                 and then Rec.Sem_Type /= Cur
                 and then Get_Node (Rec.Sem_Type).Elem_Kind = A_Declaration
               then
                  return Rec.Sem_Type;
               elsif Node_Valid (Rec.Sem_Decl)
                 and then Rec.Sem_Decl /= Cur
                 and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Declaration
               then
                  return Rec.Sem_Decl;
               elsif Node_Valid (Rec.Sem_Def) then
                  Cur := Decl_Of_Def_Name (Rec.Sem_Def);
               elsif Rec.Expr_Kind = A_Selected_Component
                 and then Node_Valid (Rec.C2)
               then
                  Cur := Rec.C2;
               elsif Rec.Expr_Kind = An_Attribute_Reference
                 and then Node_Valid (Rec.C1)
               then
                  Cur := Rec.C1;
               else
                  return Nil_Node_Id;
               end if;

            when others =>
               return Nil_Node_Id;
         end case;
      end loop;
      return Nil_Node_Id;
   end Resolve_Type_Node;

   -- Follow one subtype declaration step to its parent subtype/type decl
   function Unwind_One_Subtype (Sub_Decl : Node_Id) return Node_Id is
      Rec  : Node_Rec;
      View : Node_Id;
      Res  : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (Sub_Decl) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Sub_Decl);
      if Rec.Elem_Kind /= A_Declaration
        or else Rec.Decl_Kind /= A_Subtype_Declaration
      then
         return Sub_Decl;
      end if;

      View := Rec.C2;
      if Node_Valid (View) then
         declare
            VR : constant Node_Rec := Get_Node (View);
         begin
            if VR.Def_Kind = A_Subtype_Indication and then Node_Valid (VR.C1) then
               Res := Resolve_Type_Node (VR.C1);
            end if;
            if not Node_Valid (Res) and then Node_Valid (VR.Sem_Type) then
               Res := Resolve_Type_Node (VR.Sem_Type);
            end if;
         end;
      end if;

      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Type)
        and then Rec.Sem_Type /= Sub_Decl
      then
         Res := Resolve_Type_Node (Rec.Sem_Type);
      end if;

      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Base_Type)
        and then Rec.Sem_Base_Type /= Sub_Decl
      then
         Res := Resolve_Type_Node (Rec.Sem_Base_Type);
      end if;

      if Node_Valid (Res) and then Res /= Sub_Decl then
         return Res;
      end if;
      return Nil_Node_Id;
   end Unwind_One_Subtype;

   -- Follow one partial view (incomplete/private/private-extension) to its completion
   function Unwind_One_Completion (T_Decl : Node_Id) return Node_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (T_Decl) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (T_Decl);
      if Rec.Elem_Kind = A_Declaration
        and then (Rec.Decl_Kind = An_Incomplete_Type_Declaration or else Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration)
      then
         if Node_Valid (Rec.Sem_Body) and then Rec.Sem_Body /= T_Decl then
            return Resolve_Type_Node (Rec.Sem_Body);
         end if;
         if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= T_Decl then
            return Resolve_Type_Node (Rec.Sem_Decl);
         end if;
      end if;
      return Nil_Node_Id;
   end Unwind_One_Completion;

   -- Resolve immediate parent subtype/type of a derived / private-ext / formal-derived decl
   function Immediate_Parent_Type (T_Decl : Node_Id) return Node_Id is
      Rec : Node_Rec;
      Def : Node_Id;
      DR  : Node_Rec;
      Res : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (T_Decl) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (T_Decl);
      if Rec.Elem_Kind /= A_Declaration then
         return Nil_Node_Id;
      end if;

      Def := Rec.C2;
      if Node_Valid (Def) then
         DR := Get_Node (Def);
         if (DR.Def_Kind = A_Type_Definition
             and then (DR.Type_Kind = A_Derived_Type_Definition or else DR.Type_Kind = A_Derived_Record_Extension_Definition))
           or else DR.Def_Kind = A_Private_Extension_Definition
           or else (DR.Def_Kind = A_Formal_Type_Definition
                    and then DR.Formal_Type_Kind = A_Formal_Derived_Type_Definition)
         then
            if Node_Valid (DR.C1) then
               Res := Resolve_Type_Node (DR.C1);
            end if;
            if not Node_Valid (Res) and then Node_Valid (DR.Sem_Type) then
               Res := Resolve_Type_Node (DR.Sem_Type);
            end if;
            if not Node_Valid (Res) and then Node_Valid (DR.Sem_Base_Type) then
               Res := Resolve_Type_Node (DR.Sem_Base_Type);
            end if;
            if not Node_Valid (Res) and then Node_Valid (DR.Sem_Decl) then
               Res := Resolve_Type_Node (DR.Sem_Decl);
            end if;
         end if;
      end if;

      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Base_Type)
        and then Rec.Sem_Base_Type /= T_Decl
        and then Rec.Decl_Kind /= A_Subtype_Declaration
        and then not Rec.Is_Class_Wide
      then
         Res := Resolve_Type_Node (Rec.Sem_Base_Type);
      end if;

      if Node_Valid (Res) and then Res /= T_Decl then
         return Res;
      end if;
      return Nil_Node_Id;
   end Immediate_Parent_Type;

   function Is_Derived_Decl (T_Decl : Node_Id) return Boolean is
      Rec : Node_Rec;
      Def : Node_Id;
      DR  : Node_Rec;
   begin
      if not Node_Valid (T_Decl) then
         return False;
      end if;
      Rec := Get_Node (T_Decl);
      if Rec.Elem_Kind /= A_Declaration then
         return False;
      end if;
      if Rec.Decl_Kind = A_Private_Extension_Declaration then
         return True;
      end if;
      Def := Rec.C2;
      if not Node_Valid (Def) then
         return False;
      end if;
      DR := Get_Node (Def);
      return (DR.Def_Kind = A_Type_Definition
              and then (DR.Type_Kind = A_Derived_Type_Definition or else DR.Type_Kind = A_Derived_Record_Extension_Definition))
        or else DR.Def_Kind = A_Private_Extension_Definition
        or else (DR.Def_Kind = A_Formal_Type_Definition
                 and then DR.Formal_Type_Kind = A_Formal_Derived_Type_Definition);
   end Is_Derived_Decl;

   -- Find underlying array definition node (walking full view & derived chains)
   function Find_Array_Def (T : Node_Id) return Node_Id is
      Cur : Node_Id := Full_Type_Decl (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
            Def : constant Node_Id  := Rec.C2;
         begin
            if Node_Valid (Def) then
               declare
                  DR : constant Node_Rec := Get_Node (Def);
               begin
                  if (DR.Def_Kind = A_Type_Definition
                      and then (DR.Type_Kind = An_Unconstrained_Array_Definition or else DR.Type_Kind = A_Constrained_Array_Definition))
                    or else (DR.Def_Kind = A_Formal_Type_Definition
                             and then (DR.Formal_Type_Kind = A_Formal_Unconstrained_Array_Definition or else DR.Formal_Type_Kind = A_Formal_Constrained_Array_Definition))
                  then
                     return Def;
                  end if;
               end;
            end if;
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
               Nxt : Node_Id;
            begin
               exit when not Node_Valid (Par);
               Nxt := Full_Type_Decl (Par);
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Array_Def;

   -- Find underlying access type definition node
   function Find_Access_Def (T : Node_Id) return Node_Id is
      Cur : Node_Id := Full_Type_Decl (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
            Def : constant Node_Id  := Rec.C2;
         begin
            if Node_Valid (Def) then
               declare
                  DR : constant Node_Rec := Get_Node (Def);
               begin
                  if (DR.Def_Kind = A_Type_Definition
                      and then DR.Type_Kind = An_Access_Type_Definition)
                    or else (DR.Def_Kind = A_Formal_Type_Definition
                             and then DR.Formal_Type_Kind =
                               A_Formal_Access_Type_Definition)
                  then
                     return Def;
                  end if;
               end;
            end if;
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
               Nxt : Node_Id;
            begin
               exit when not Node_Valid (Par);
               Nxt := Full_Type_Decl (Par);
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Access_Def;

   -- Find the private partner of a full type decl, or full partner of a private decl
   function Partner_View (T_Decl : Node_Id) return Node_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (T_Decl) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (T_Decl);
      if (Rec.Decl_Kind = An_Incomplete_Type_Declaration or else Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration)
      then
         if Node_Valid (Rec.Sem_Body) and then Rec.Sem_Body /= T_Decl then
            return Rec.Sem_Body;
         end if;
      elsif Rec.Decl_Kind in A_Full_Type_Declaration then
         if Node_Valid (Rec.Sem_Decl)
           and then Rec.Sem_Decl /= T_Decl
           and then (Get_Node (Rec.Sem_Decl).Decl_Kind = An_Incomplete_Type_Declaration or else Get_Node (Rec.Sem_Decl).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Rec.Sem_Decl).Decl_Kind = A_Private_Extension_Declaration)
         then
            return Rec.Sem_Decl;
         end if;
      end if;
      return Nil_Node_Id;
   end Partner_View;

   -- Collect all component subtype/type declarations of a record definition
   -- (including nested variant parts) into Out_Types.
   procedure Collect_Record_Component_Types
     (Rec_Def   : Node_Id;
      Out_Types : in out Node_Vecs.Vector)
   is
      procedure Walk_Slice (Items : List_Slice; Depth : Natural) is
      begin
         if Depth > 32 then
            return;
         end if;
         for I in 1 .. List_Length (Items) loop
            declare
               Item : constant Node_Id := List_Item (Items, I);
            begin
               if Node_Valid (Item) then
                  declare
                     IR : constant Node_Rec := Get_Node (Item);
                  begin
                     if IR.Elem_Kind = A_Declaration
                       and then IR.Decl_Kind = A_Component_Declaration
                     then
                        declare
                           CT : Node_Id := IR.Sem_Type;
                        begin
                           if not Node_Valid (CT) then
                              CT := Resolve_Type_Node (IR.C1);
                           end if;
                           if Node_Valid (CT) then
                              Node_Vecs.Append (Out_Types, CT);
                           end if;
                        end;
                     elsif IR.Elem_Kind = A_Definition
                       and then IR.Def_Kind = A_Variant_Part
                     then
                        for V in 1 .. List_Length (IR.L1) loop
                           declare
                              Var : constant Node_Id := List_Item (IR.L1, V);
                           begin
                              if Node_Valid (Var) then
                                 Walk_Slice (Get_Node (Var).L2, Depth + 1);
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Walk_Slice;
   begin
      if not Node_Valid (Rec_Def) then
         return;
      end if;
      if Get_Node (Rec_Def).Def_Kind = A_Record_Definition then
         Walk_Slice (Get_Node (Rec_Def).L1, 0);
      end if;
   end Collect_Record_Component_Types;

   -- =========================================================================
   -- Type Unwrapping Functions
   -- =========================================================================

   function Full_Type_Decl (T : Node_Id) return Node_Id is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec  : constant Node_Rec := Get_Node (Cur);
            Next : Node_Id := Nil_Node_Id;
         begin
            if Rec.Elem_Kind /= A_Declaration then
               exit;
            end if;
            if Rec.Decl_Kind = A_Subtype_Declaration then
               Next := Unwind_One_Subtype (Cur);
            elsif (Rec.Decl_Kind = An_Incomplete_Type_Declaration or else Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration)
            then
               Next := Unwind_One_Completion (Cur);
            else
               exit;
            end if;
            exit when not Node_Valid (Next) or else Next = Cur;
            Cur := Next;
         end;
      end loop;
      return Cur;
   end Full_Type_Decl;

   function Base_Type_Decl (T : Node_Id) return Node_Id is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec  : constant Node_Rec := Get_Node (Cur);
            Next : Node_Id := Nil_Node_Id;
         begin
            if Rec.Elem_Kind /= A_Declaration then
               exit;
            end if;
            --  Stop at class-wide subtype nodes: T'Class is its own base type
            if Rec.Is_Class_Wide then
               exit;
            end if;
            if Rec.Decl_Kind = A_Subtype_Declaration then
               Next := Unwind_One_Subtype (Cur);
               exit when not Node_Valid (Next) or else Next = Cur;
               Cur := Next;
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Base_Type_Decl;

   function Root_Type_Decl (T : Node_Id) return Node_Id is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;

      --  For class-wide types, root starts from the specific type
      if Is_Class_Wide (Cur) then
         Cur := Specific_Type_Of (Cur);
      end if;

      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         Cur := Full_Type_Decl (Cur);
         exit when not Node_Valid (Cur);
         declare
            Rec  : constant Node_Rec := Get_Node (Cur);
            Next : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (Rec.Sem_Root_Type)
              and then Rec.Sem_Root_Type /= Cur
            then
               Next := Resolve_Type_Node (Rec.Sem_Root_Type);
            end if;

            if not Node_Valid (Next) or else Next = Cur then
               if Is_Derived_Decl (Cur) then
                  Next := Immediate_Parent_Type (Cur);
               end if;
            end if;

            exit when not Node_Valid (Next) or else Next = Cur;
            Cur := Next;
         end;
      end loop;
      return Cur;
   end Root_Type_Decl;

   function First_Subtype_Decl (T : Node_Id) return Node_Id is
   begin
      return Base_Type_Decl (T);
   end First_Subtype_Decl;

   -- =========================================================================
   -- Type Category Predicates (RM 3.2)
   -- =========================================================================

   function Is_Class_Wide (T : Node_Id) return Boolean is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec  : constant Node_Rec := Get_Node (Cur);
            Next : Node_Id;
         begin
            if Rec.Is_Class_Wide then
               return True;
            end if;
            if Rec.Elem_Kind = A_Declaration
              and then Rec.Decl_Kind = A_Subtype_Declaration
            then
               Next := Unwind_One_Subtype (Cur);
               exit when not Node_Valid (Next) or else Next = Cur;
               Cur := Next;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Is_Class_Wide;

   procedure Root_Type_Def (T : Node_Id; DR : out Node_Rec; Found : out Boolean) is
      R     : constant Node_Id := Root_Type_Decl (T);
      Def   : Node_Id;
      Empty : Node_Rec;
   begin
      DR    := Empty;
      Found := False;
      if not Node_Valid (R) then
         return;
      end if;
      Def := Get_Node (R).C2;
      if not Node_Valid (Def) then
         return;
      end if;
      DR    := Get_Node (Def);
      Found := True;
   end Root_Type_Def;

   function Is_Enumeration (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      Root_Type_Def (T, DR, Ok);
      return Ok
        and then DR.Def_Kind = A_Type_Definition
        and then DR.Type_Kind = An_Enumeration_Type_Definition;
   end Is_Enumeration;

   function Is_Character_Type (S : Sem_Context; T : Node_Id) return Boolean is
      R  : constant Node_Id := Root_Type_Decl (T);
      DR : Node_Rec;
      Ok : Boolean;
   begin
      if not Node_Valid (R) then
         return False;
      end if;
      if (Node_Valid (S.Std.Character_Decl)
          and then R = Full_Type_Decl (S.Std.Character_Decl))
        or else (Node_Valid (S.Std.Wide_Char_Decl)
                 and then R = Full_Type_Decl (S.Std.Wide_Char_Decl))
      then
         return True;
      end if;
      Root_Type_Def (T, DR, Ok);
      if Ok
        and then DR.Def_Kind = A_Type_Definition
        and then DR.Type_Kind = An_Enumeration_Type_Definition
      then
         for I in 1 .. List_Length (DR.L1) loop
            declare
               Def_N : constant Node_Id := First_Def_Name (List_Item (DR.L1, I));
            begin
               if Node_Valid (Def_N)
                 and then Get_Node (Def_N).Def_Name_Kind =
                   A_Defining_Character_Literal
               then
                  return True;
               end if;
            end;
         end loop;
      end if;
      return False;
   end Is_Character_Type;

   function Is_Boolean_Type (S : Sem_Context; T : Node_Id) return Boolean is
      R : constant Node_Id := Root_Type_Decl (T);
   begin
      if not Node_Valid (R) or else not Node_Valid (S.Std.Boolean_Decl) then
         return False;
      end if;
      return R = Full_Type_Decl (S.Std.Boolean_Decl);
   end Is_Boolean_Type;

   function Is_Signed_Integer (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      Root_Type_Def (T, DR, Ok);
      if not Ok then
         return False;
      end if;
      if DR.Def_Kind = A_Type_Definition then
         if DR.Type_Kind = A_Signed_Integer_Type_Definition then
            return True;
         elsif DR.Type_Kind = A_Root_Type_Definition then
            return (DR.Root_Type_Kind = A_Root_Integer_Definition or else DR.Root_Type_Kind = A_Universal_Integer_Definition);
         end if;
      elsif DR.Def_Kind = A_Formal_Type_Definition then
         return DR.Formal_Type_Kind = A_Formal_Signed_Integer_Type_Definition;
      end if;
      return False;
   end Is_Signed_Integer;

   function Is_Modular_Integer (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      Root_Type_Def (T, DR, Ok);
      if not Ok then
         return False;
      end if;
      if DR.Def_Kind = A_Type_Definition then
         return DR.Type_Kind = A_Modular_Type_Definition;
      elsif DR.Def_Kind = A_Formal_Type_Definition then
         return DR.Formal_Type_Kind = A_Formal_Modular_Type_Definition;
      end if;
      return False;
   end Is_Modular_Integer;

   function Is_Integer (T : Node_Id) return Boolean is
   begin
      return Is_Signed_Integer (T) or else Is_Modular_Integer (T);
   end Is_Integer;

   function Is_Discrete (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      if Is_Enumeration (T) or else Is_Integer (T) then
         return True;
      end if;
      Root_Type_Def (T, DR, Ok);
      return Ok
        and then DR.Def_Kind = A_Formal_Type_Definition
        and then DR.Formal_Type_Kind = A_Formal_Discrete_Type_Definition;
   end Is_Discrete;

   function Is_Floating_Point (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      Root_Type_Def (T, DR, Ok);
      if not Ok then
         return False;
      end if;
      if DR.Def_Kind = A_Type_Definition then
         return DR.Type_Kind = A_Floating_Point_Definition;
      elsif DR.Def_Kind = A_Formal_Type_Definition then
         return DR.Formal_Type_Kind = A_Formal_Floating_Point_Definition;
      end if;
      return False;
   end Is_Floating_Point;

   function Is_Fixed_Point (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      Root_Type_Def (T, DR, Ok);
      if not Ok then
         return False;
      end if;
      if DR.Def_Kind = A_Type_Definition then
         if (DR.Type_Kind = An_Ordinary_Fixed_Point_Definition or else DR.Type_Kind = A_Decimal_Fixed_Point_Definition)
         then
            return True;
         elsif DR.Type_Kind = A_Root_Type_Definition then
            return DR.Root_Type_Kind = A_Universal_Fixed_Definition;
         end if;
      elsif DR.Def_Kind = A_Formal_Type_Definition then
         return (DR.Formal_Type_Kind = A_Formal_Ordinary_Fixed_Point_Definition or else DR.Formal_Type_Kind = A_Formal_Decimal_Fixed_Point_Definition);
      end if;
      return False;
   end Is_Fixed_Point;

   function Is_Decimal_Fixed (S : Sem_Context; T : Node_Id) return Boolean is
      R  : constant Node_Id := Root_Type_Decl (T);
      DR : Node_Rec;
      Ok : Boolean;
   begin
      if not Node_Valid (R) then
         return False;
      end if;
      if Has_Sem (R) and then Get_Sem (S, R).Is_Decimal then
         return True;
      end if;
      Root_Type_Def (T, DR, Ok);
      if not Ok then
         return False;
      end if;
      if DR.Def_Kind = A_Type_Definition then
         return DR.Type_Kind = A_Decimal_Fixed_Point_Definition;
      elsif DR.Def_Kind = A_Formal_Type_Definition then
         return DR.Formal_Type_Kind = A_Formal_Decimal_Fixed_Point_Definition;
      end if;
      return False;
   end Is_Decimal_Fixed;

   function Is_Real (T : Node_Id) return Boolean is
      DR : Node_Rec;
      Ok : Boolean;
   begin
      if Is_Floating_Point (T) or else Is_Fixed_Point (T) then
         return True;
      end if;
      Root_Type_Def (T, DR, Ok);
      return Ok
        and then DR.Def_Kind = A_Type_Definition
        and then DR.Type_Kind = A_Root_Type_Definition
        and then (DR.Root_Type_Kind = A_Root_Real_Definition or else DR.Root_Type_Kind = A_Universal_Real_Definition or else DR.Root_Type_Kind = A_Universal_Fixed_Definition);
   end Is_Real;

   function Is_Universal_Int (S : Sem_Context; T : Node_Id) return Boolean is
      F : constant Node_Id := Full_Type_Decl (T);
   begin
      if not Node_Valid (F) then
         return False;
      end if;
      if Node_Valid (S.Std.Univ_Int_Decl) and then F = S.Std.Univ_Int_Decl then
         return True;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (F);
      begin
         return Node_Valid (Rec.C2)
           and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
           and then Get_Node (Rec.C2).Type_Kind = A_Root_Type_Definition
           and then Get_Node (Rec.C2).Root_Type_Kind =
             A_Universal_Integer_Definition;
      end;
   end Is_Universal_Int;

   function Is_Universal_Real (S : Sem_Context; T : Node_Id) return Boolean is
      F : constant Node_Id := Full_Type_Decl (T);
   begin
      if not Node_Valid (F) then
         return False;
      end if;
      if Node_Valid (S.Std.Univ_Real_Decl) and then F = S.Std.Univ_Real_Decl then
         return True;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (F);
      begin
         return Node_Valid (Rec.C2)
           and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
           and then Get_Node (Rec.C2).Type_Kind = A_Root_Type_Definition
           and then Get_Node (Rec.C2).Root_Type_Kind =
             A_Universal_Real_Definition;
      end;
   end Is_Universal_Real;

   function Is_Universal_Fixed (S : Sem_Context; T : Node_Id) return Boolean is
      F : constant Node_Id := Full_Type_Decl (T);
   begin
      if not Node_Valid (F) then
         return False;
      end if;
      if Node_Valid (S.Std.Univ_Fixed_Decl) and then F = S.Std.Univ_Fixed_Decl then
         return True;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (F);
      begin
         return Node_Valid (Rec.C2)
           and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
           and then Get_Node (Rec.C2).Type_Kind = A_Root_Type_Definition
           and then Get_Node (Rec.C2).Root_Type_Kind =
             A_Universal_Fixed_Definition;
      end;
   end Is_Universal_Fixed;

   function Is_Universal_Access (S : Sem_Context; T : Node_Id) return Boolean is
      F : constant Node_Id := Full_Type_Decl (T);
   begin
      if not Node_Valid (F) then
         return False;
      end if;
      if Node_Valid (S.Std.Univ_Access_Decl)
        and then F = S.Std.Univ_Access_Decl
      then
         return True;
      end if;
      return To_Lower (Decl_Name_Str (F)) = "universal_access";
   end Is_Universal_Access;

   function Is_Universal (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_Universal_Int (S, T)
        or else Is_Universal_Real (S, T)
        or else Is_Universal_Fixed (S, T)
        or else Is_Universal_Access (S, T);
   end Is_Universal;

   function Is_Numeric (T : Node_Id) return Boolean is
   begin
      return Is_Integer (T) or else Is_Real (T);
   end Is_Numeric;

   function Is_Scalar (T : Node_Id) return Boolean is
   begin
      return Is_Discrete (T) or else Is_Real (T);
   end Is_Scalar;

   function Is_Access (T : Node_Id) return Boolean is
      F : Node_Id;
   begin
      if Node_Valid (Find_Access_Def (T)) then
         return True;
      end if;
      F := Full_Type_Decl (T);
      if Node_Valid (F)
        and then To_Lower (Decl_Name_Str (F)) = "universal_access"
      then
         return True;
      end if;
      return False;
   end Is_Access;

   function Is_Access_To_Object (T : Node_Id) return Boolean is
      Def : constant Node_Id := Find_Access_Def (T);
   begin
      if Node_Valid (Def) then
         return Get_Node (Def).Access_Type_Kind in Access_To_Object_Definition;
      end if;
      return False;
   end Is_Access_To_Object;

   function Is_General_Access (T : Node_Id) return Boolean is
      Def : constant Node_Id := Find_Access_Def (T);
   begin
      if Node_Valid (Def) then
         return (Get_Node (Def).Access_Type_Kind = An_Access_To_Variable or else Get_Node (Def).Access_Type_Kind = An_Access_To_Constant);
      end if;
      return False;
   end Is_General_Access;

   function Is_Access_Constant (T : Node_Id) return Boolean is
      Def : constant Node_Id := Find_Access_Def (T);
   begin
      if Node_Valid (Def) then
         return Get_Node (Def).Access_Type_Kind = An_Access_To_Constant;
      end if;
      return False;
   end Is_Access_Constant;

   function Is_Access_To_Subprogram (T : Node_Id) return Boolean is
      Def : constant Node_Id := Find_Access_Def (T);
   begin
      if Node_Valid (Def) then
         return Get_Node (Def).Access_Type_Kind in Access_To_Subprogram_Definition;
      end if;
      return False;
   end Is_Access_To_Subprogram;

   function Is_Elementary (T : Node_Id) return Boolean is
   begin
      return Is_Scalar (T) or else Is_Access (T);
   end Is_Elementary;

   function Is_Array (T : Node_Id) return Boolean is
   begin
      return Node_Valid (Find_Array_Def (T));
   end Is_Array;

   function Is_String_Type (S : Sem_Context; T : Node_Id) return Boolean is
      Comp_T : Node_Id;
      EB     : Node_Id;
      AT_D   : Node_Id;
   begin
      if not Is_Array (T) or else Array_Dimensions (T) /= 1 then
         return False;
      end if;
      Comp_T := Array_Component_Type (T);
      if not Is_Character_Type (S, Comp_T) then
         return False;
      end if;
      -- RM 7.3.1(3): If component type is a private type whose full view is a character type,
      -- the array type is a string type only if the private full view is visible AND either
      -- was already visible where the array type was declared or we are inside the array type's
      -- immediate declarative region.
      EB := Base_Type_Decl (Comp_T);
      if Node_Valid (EB)
        and then (Get_Node (EB).Decl_Kind = A_Private_Type_Declaration or else Get_Node (EB).Decl_Kind = A_Private_Extension_Declaration)
      then
         declare
            Priv_Pkg : constant Node_Id := Get_Node (EB).Parent;
         begin
            if not A95_Sem.Scopes.Can_See_Private_Part (S, Priv_Pkg) then
               return False;
            end if;
            AT_D := Full_Type_Decl (T);
            if Node_Valid (AT_D) then
               declare
                  Own    : constant Node_Id := Get_Node (AT_D).Parent;
                  In_Reg : Boolean := False;
               begin
                  if Own = Priv_Pkg then
                     -- Declared in same package as private type: check if in private part (L3)
                     -- or if we are inside Priv_Pkg
                     In_Reg := True;
                  elsif Node_Valid (Own) then
                     for SI in Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                        declare
                           Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
                        begin
                           if Sc.Owner_Node = Own
                             or else (Node_Valid (Sc.Owner_Node)
                                      and then (Get_Node (Sc.Owner_Node).Sem_Decl = Own
                                                or else Get_Node (Sc.Owner_Node).Sem_Body = Own))
                           then
                              In_Reg := True;
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
                  if not In_Reg then
                     return False;
                  end if;
               end;
            end if;
         end;
      end if;
      return True;
   end Is_String_Type;

   function Is_Record (T : Node_Id) return Boolean is
      Cur : Node_Id := Full_Type_Decl (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
            Def : constant Node_Id  := Rec.C2;
         begin
            if Node_Valid (Def) then
               declare
                  DR : constant Node_Rec := Get_Node (Def);
               begin
                  if DR.Def_Kind = A_Type_Definition
                    and then (DR.Type_Kind = A_Record_Type_Definition or else DR.Type_Kind = A_Tagged_Record_Type_Definition or else DR.Type_Kind = A_Derived_Record_Extension_Definition)
                  then
                     return True;
                  end if;
               end;
            end if;
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
               Nxt : Node_Id;
            begin
               exit when not Node_Valid (Par);
               Nxt := Full_Type_Decl (Par);
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return False;
   end Is_Record;

   function Is_Tagged (T : Node_Id) return Boolean is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      if not Node_Valid (Cur) then
         return False;
      end if;
      if Is_Class_Wide (Cur) then
         return True;
      end if;

      Cur := Base_Type_Decl (Cur);
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
            Def : constant Node_Id  := Rec.C2;
         begin
            if Rec.Is_Tagged or else Rec.Is_Class_Wide then
               return True;
            end if;
            if Rec.Decl_Kind = A_Private_Extension_Declaration then
               return True;
            end if;
            if Node_Valid (Def) then
               declare
                  DR : constant Node_Rec := Get_Node (Def);
               begin
                  if DR.Is_Tagged then
                     return True;
                  end if;
                  if (DR.Def_Kind = A_Tagged_Private_Type_Definition or else DR.Def_Kind = A_Private_Extension_Definition)
                  then
                     return True;
                  end if;
                  if DR.Def_Kind = A_Type_Definition
                    and then (DR.Type_Kind = A_Tagged_Record_Type_Definition or else DR.Type_Kind = A_Derived_Record_Extension_Definition)
                  then
                     return True;
                  end if;
                  if DR.Def_Kind = A_Formal_Type_Definition
                    and then DR.Formal_Type_Kind =
                      A_Formal_Tagged_Private_Type_Definition
                  then
                     return True;
                  end if;
               end;
            end if;

            --  Check completion if partial view
            declare
               Comp : constant Node_Id := Unwind_One_Completion (Cur);
               Par  : Node_Id;
            begin
               if Node_Valid (Comp) and then Comp /= Cur then
                  Cur := Comp;
               else
                  Par := Immediate_Parent_Type (Cur);
                  exit when not Node_Valid (Par);
                  Cur := Base_Type_Decl (Par);
               end if;
            end;
         end;
      end loop;
      return False;
   end Is_Tagged;

   function Is_Abstract_Type (T : Node_Id) return Boolean is
      Base : Node_Id;
      Full : Node_Id;

      function Node_Marked_Abstract (N : Node_Id) return Boolean is
         Rec : Node_Rec;
         Def : Node_Id;
      begin
         if not Node_Valid (N) then
            return False;
         end if;
         Rec := Get_Node (N);
         if Rec.Is_Abstract or else Trait_Is_Abstract (Rec.Trait_Kind) then
            return True;
         end if;
         Def := Rec.C2;
         if Node_Valid (Def) then
            declare
               DR : constant Node_Rec := Get_Node (Def);
            begin
               if DR.Is_Abstract or else Trait_Is_Abstract (DR.Trait_Kind) then
                  return True;
               end if;
            end;
         end if;
         return False;
      end Node_Marked_Abstract;
   begin
      if not Node_Valid (T) or else Is_Class_Wide (T) then
         return False;
      end if;
      Base := Base_Type_Decl (T);
      if Node_Marked_Abstract (Base) then
         return True;
      end if;
      --  If Base is an incomplete type view, check its full view
      if Node_Valid (Base)
        and then Get_Node (Base).Decl_Kind = An_Incomplete_Type_Declaration
      then
         Full := Full_Type_Decl (Base);
         if Node_Valid (Full) and then Full /= Base then
            return Node_Marked_Abstract (Full);
         end if;
      end if;
      return False;
   end Is_Abstract_Type;

   function Is_Task_Type (T : Node_Id) return Boolean is
      R : constant Node_Id := Root_Type_Decl (T);
   begin
      if not Node_Valid (R) then
         return False;
      end if;
      return (Get_Node (R).Decl_Kind = A_Task_Type_Declaration or else Get_Node (R).Decl_Kind = A_Single_Task_Declaration);
   end Is_Task_Type;

   function Is_Protected_Type (T : Node_Id) return Boolean is
      R : constant Node_Id := Root_Type_Decl (T);
   begin
      if not Node_Valid (R) then
         return False;
      end if;
      return (Get_Node (R).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (R).Decl_Kind = A_Single_Protected_Declaration);
   end Is_Protected_Type;

   function Is_Private_View (T : Node_Id) return Boolean is
      Base : constant Node_Id := Base_Type_Decl (T);
      Rec  : Node_Rec;
   begin
      if not Node_Valid (Base) then
         return False;
      end if;
      Rec := Get_Node (Base);
      if (Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration)
      then
         return True;
      end if;
      if Rec.Decl_Kind = A_Formal_Type_Declaration
        and then Node_Valid (Rec.C2)
        and then Get_Node (Rec.C2).Def_Kind = A_Formal_Type_Definition
        and then (Get_Node (Rec.C2).Formal_Type_Kind = A_Formal_Private_Type_Definition or else Get_Node (Rec.C2).Formal_Type_Kind = A_Formal_Tagged_Private_Type_Definition)
      then
         return True;
      end if;
      return False;
   end Is_Private_View;

   function Is_Incomplete (T : Node_Id) return Boolean is
      Base : constant Node_Id := Base_Type_Decl (T);
   begin
      if not Node_Valid (Base) then
         return False;
      end if;
      if Get_Node (Base).Decl_Kind /= An_Incomplete_Type_Declaration then
         return False;
      end if;
      if Node_Valid (Get_Node (Base).Sem_Body) then
         return False;
      end if;
      declare
         Full : constant Node_Id := Full_Type_Decl (Base);
      begin
         if Node_Valid (Full) and then Full /= Base then
            return False;
         end if;
      end;
      return True;
   end Is_Incomplete;

   function Is_Composite (T : Node_Id) return Boolean is
   begin
      return Is_Array (T)
        or else Is_Record (T)
        or else Is_Task_Type (T)
        or else Is_Protected_Type (T)
        or else Is_Tagged (T);
   end Is_Composite;

   function Record_Def_Of_Type (Cur : Node_Id) return Node_Id is
      Def : Node_Id;
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      Def := Get_Node (Cur).C2;
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      declare
         DR : constant Node_Rec := Get_Node (Def);
      begin
         if DR.Def_Kind = A_Type_Definition then
            if (DR.Type_Kind = A_Record_Type_Definition or else DR.Type_Kind = A_Tagged_Record_Type_Definition)
            then
               return DR.C1;
            elsif DR.Type_Kind = A_Derived_Record_Extension_Definition then
               return DR.C2;
            end if;
         end if;
      end;
      return Nil_Node_Id;
   end Record_Def_Of_Type;

   -- Helper to check record components recursively with a predicate
   function Record_Def_Has_Limited (Rec_Def : Node_Id; Depth : Natural) return Boolean;

   function Is_Limited_Impl (T : Node_Id; Depth : Natural) return Boolean is
      Base : Node_Id;
      Cur  : Node_Id;

      function Node_Marked_Limited (N : Node_Id) return Boolean is
         Rec : Node_Rec;
         Def : Node_Id;
      begin
         if not Node_Valid (N) then
            return False;
         end if;
         Rec := Get_Node (N);
         if Rec.Is_Limited or else Trait_Is_Limited (Rec.Trait_Kind) then
            return True;
         end if;
         Def := Rec.C2;
         if Node_Valid (Def) then
            declare
               DR : constant Node_Rec := Get_Node (Def);
            begin
               if DR.Is_Limited or else Trait_Is_Limited (DR.Trait_Kind) then
                  return True;
               end if;
            end;
         end if;
         return False;
      end Node_Marked_Limited;
   begin
      if not Node_Valid (T) or else Depth > 32 then
         return False;
      end if;

      Base := Base_Type_Decl (T);
      if Is_Class_Wide (Base) then
         Base := Specific_Type_Of (Base);
      end if;
      if not Node_Valid (Base) then
         return False;
      end if;

      --  Check view itself (handles limited private even if full view is non-limited)
      if Node_Marked_Limited (Base) then
         return True;
      end if;

      --  Task and protected types are always limited (RM 7.5(3))
      if Is_Task_Type (Base) or else Is_Protected_Type (Base) then
         return True;
      end if;

      --  Walk full view and derived ancestors
      Cur := Full_Type_Decl (Base);
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         if Node_Marked_Limited (Cur) then
            return True;
         end if;
         declare
            Rec_Def : constant Node_Id := Record_Def_Of_Type (Cur);
            Def     : constant Node_Id := Get_Node (Cur).C2;
         begin
            if Node_Valid (Rec_Def) then
               if Record_Def_Has_Limited (Rec_Def, Depth + 1) then
                  return True;
               end if;
            elsif Node_Valid (Def) then
               declare
                  DR : constant Node_Rec := Get_Node (Def);
               begin
                  if (DR.Def_Kind = A_Type_Definition
                      and then (DR.Type_Kind = An_Unconstrained_Array_Definition or else DR.Type_Kind = A_Constrained_Array_Definition))
                    or else (DR.Def_Kind = A_Formal_Type_Definition
                             and then (DR.Formal_Type_Kind = A_Formal_Unconstrained_Array_Definition or else DR.Formal_Type_Kind = A_Formal_Constrained_Array_Definition))
                  then
                     return Is_Limited_Impl
                       (Array_Component_Type (Cur), Depth + 1);
                  end if;
               end;
            end if;

            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
               Nxt : Node_Id;
            begin
               exit when not Node_Valid (Par);
               if Node_Marked_Limited (Base_Type_Decl (Par)) then
                  return True;
               end if;
               Nxt := Full_Type_Decl (Par);
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return False;
   end Is_Limited_Impl;

   function Record_Def_Has_Limited (Rec_Def : Node_Id; Depth : Natural) return Boolean is
      Comps : Node_Vecs.Vector;
   begin
      if not Node_Valid (Rec_Def) or else Depth > 32 then
         return False;
      end if;
      Collect_Record_Component_Types (Rec_Def, Comps);
      for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
         if Is_Limited_Impl (Node_Vecs.Element (Comps, CI), Depth + 1) then
            return True;
         end if;
      end loop;
      return False;
   end Record_Def_Has_Limited;

   function Is_Limited (T : Node_Id) return Boolean is
   begin
      return Is_Limited_Impl (T, 0);
   end Is_Limited;

   -- Helper: does subtype chain from T up to Base carry an index/discriminant constraint?
   function Has_Composite_Constraint_In_Chain (T : Node_Id) return Boolean is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
         begin
            if Rec.Is_Class_Wide then
               return False;
            end if;
            if Rec.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (Rec.C2)
                 and then Get_Node (Rec.C2).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Rec.C2).C2)
               then
                  declare
                     CK : constant Constraint_Kinds :=
                       Get_Node (Get_Node (Rec.C2).C2).Constraint_Kind;
                  begin
                     if (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                        return True;
                     end if;
                  end;
               end if;
               declare
                  Next : constant Node_Id := Unwind_One_Subtype (Cur);
               begin
                  exit when not Node_Valid (Next) or else Next = Cur;
                  Cur := Next;
               end;
            elsif Is_Derived_Decl (Cur) then
               --  RM 3.7(18): A derived type with its own known_discriminant_part is
               --  unconstrained (the parent constraint constrains the parent using the
               --  new discriminants, not the derived type itself).
               if Node_Valid (Rec.C1)
                 and then Get_Node (Rec.C1).Def_Kind = A_Known_Discriminant_Part
               then
                  return False;
               end if;
               --  Check if derived parent subtype indication constrains the type
               if Node_Valid (Rec.C2)
                 and then Node_Valid (Get_Node (Rec.C2).C1)
                 and then Get_Node (Get_Node (Rec.C2).C1).Def_Kind =
                   A_Subtype_Indication
                 and then Node_Valid (Get_Node (Get_Node (Rec.C2).C1).C2)
               then
                  declare
                     CK : constant Constraint_Kinds :=
                       Get_Node (Get_Node (Get_Node (Rec.C2).C1).C2).Constraint_Kind;
                  begin
                     if (CK = An_Index_Constraint or else CK = A_Discriminant_Constraint) then
                        return True;
                     end if;
                  end;
               end if;
               declare
                  Par : constant Node_Id := Immediate_Parent_Type (Cur);
               begin
                  exit when not Node_Valid (Par) or else Par = Cur;
                  Cur := Par;
               end;
            elsif (Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration or else Rec.Decl_Kind = An_Incomplete_Type_Declaration)
            then
               declare
                  Comp : constant Node_Id := Unwind_One_Completion (Cur);
               begin
                  exit when not Node_Valid (Comp) or else Comp = Cur;
                  Cur := Comp;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Has_Composite_Constraint_In_Chain;

   function Discriminant_Part_Of_Impl (T : Node_Id; Depth : Natural) return Node_Id is
      Base : constant Node_Id := Base_Type_Decl (T);
      Full : constant Node_Id := Full_Type_Decl (T);
   begin
      if Depth > Max_Walk then
         return Nil_Node_Id;
      end if;
      -- RM 3.10.1(4): If an incomplete type has been completed, use the full view's
      -- discriminant part (which carries default expressions if any).
      if Node_Valid (Base)
        and then Get_Node (Base).Decl_Kind = An_Incomplete_Type_Declaration
        and then Node_Valid (Full) and then Full /= Base
        and then Node_Valid (Get_Node (Full).C1)
        and then (Get_Node (Get_Node (Full).C1).Def_Kind = A_Known_Discriminant_Part or else Get_Node (Get_Node (Full).C1).Def_Kind = An_Unknown_Discriminant_Part)
      then
         return Get_Node (Full).C1;
      end if;
      if Node_Valid (Base) and then Node_Valid (Get_Node (Base).C1) then
         if (Get_Node (Get_Node (Base).C1).Def_Kind = A_Known_Discriminant_Part or else Get_Node (Get_Node (Base).C1).Def_Kind = An_Unknown_Discriminant_Part)
         then
            return Get_Node (Base).C1;
         end if;
      end if;
      if Node_Valid (Full) and then Node_Valid (Get_Node (Full).C1) then
         if (Get_Node (Get_Node (Full).C1).Def_Kind = A_Known_Discriminant_Part or else Get_Node (Get_Node (Full).C1).Def_Kind = An_Unknown_Discriminant_Part)
         then
            return Get_Node (Full).C1;
         end if;
      end if;
      -- RM 3.4(7), 3.7(18): An unconstrained derived type, derived record extension,
      -- or private extension inherits its parent's discriminant part when it does not
      -- declare its own discriminant part and does not constrain its parent.
      declare
         Der : Node_Id := Base;
      begin
         if Node_Valid (Full) then
            Der := Full;
         end if;
         if Node_Valid (Der)
           and then not Node_Valid (Get_Node (Der).C1)
           and then Node_Valid (Get_Node (Der).C2)
         then
            declare
               DR          : constant Node_Rec := Get_Node (Der);
               VR          : constant Node_Rec := Get_Node (DR.C2);
               Is_Der_Like : constant Boolean :=
                 (DR.Decl_Kind = An_Ordinary_Type_Declaration
                  and then VR.Def_Kind = A_Type_Definition
                  and then (VR.Type_Kind = A_Derived_Type_Definition or else VR.Type_Kind = A_Derived_Record_Extension_Definition))
                 or else (DR.Decl_Kind = A_Private_Extension_Declaration
                          and then VR.Def_Kind = A_Private_Extension_Definition);
            begin
               if Is_Der_Like then
                  declare
                     Par : Node_Id := VR.Sem_Type;
                     Con : constant Boolean :=
                       Node_Valid (VR.C1)
                       and then Get_Node (VR.C1).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (VR.C1).C2);
                  begin
                     if not Node_Valid (Par) then
                        Par := Immediate_Parent_Type (Der);
                     end if;
                     if not Con and then Node_Valid (Par)
                       and then Full_Type_Decl (Par) /= Der
                       and then Base_Type_Decl (Par) /= Der
                     then
                        return Discriminant_Part_Of_Impl (Par, Depth + 1);
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Discriminant_Part_Of_Impl;

   function Discriminant_Part_Of (T : Node_Id) return Node_Id is
   begin
      return Discriminant_Part_Of_Impl (T, 0);
   end Discriminant_Part_Of;

   function Is_Unconstrained_Or_Indefinite
     (T              : Node_Id;
      Check_Defaults : Boolean) return Boolean
   is
      Arr_Def : Node_Id;
      Disc    : Node_Id;
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if Is_Class_Wide (T) then
         return True;
      end if;
      if Has_Composite_Constraint_In_Chain (T) then
         return False;
      end if;

      Arr_Def := Find_Array_Def (T);
      if Node_Valid (Arr_Def) then
         declare
            DR : constant Node_Rec := Get_Node (Arr_Def);
         begin
            return (DR.Def_Kind = A_Type_Definition
                    and then DR.Type_Kind = An_Unconstrained_Array_Definition)
              or else (DR.Def_Kind = A_Formal_Type_Definition
                       and then DR.Formal_Type_Kind =
                         A_Formal_Unconstrained_Array_Definition);
         end;
      end if;

      Disc := Discriminant_Part_Of (T);
      if Node_Valid (Disc) then
         declare
            DR : constant Node_Rec := Get_Node (Disc);
         begin
            if DR.Def_Kind = An_Unknown_Discriminant_Part then
               return True;
            elsif DR.Def_Kind = A_Known_Discriminant_Part then
               if not Check_Defaults then
                  return True;
               end if;
               --  RM 3.3(23): indefinite iff discriminants have no defaults
               for I in 1 .. List_Length (DR.L1) loop
                  declare
                     Spec : constant Node_Id := List_Item (DR.L1, I);
                  begin
                     if Node_Valid (Spec)
                       and then not Node_Valid (Get_Node (Spec).C2)
                     then
                        return True;
                     end if;
                  end;
               end loop;
               return False;
            end if;
         end;
      end if;

      return False;
   end Is_Unconstrained_Or_Indefinite;

   function Is_Unconstrained (T : Node_Id) return Boolean is
   begin
      return Is_Unconstrained_Or_Indefinite (T, Check_Defaults => False);
   end Is_Unconstrained;

   function Is_Indefinite (T : Node_Id) return Boolean is
   begin
      return Is_Unconstrained_Or_Indefinite (T, Check_Defaults => True);
   end Is_Indefinite;

   function Record_Def_Has_Controlled
     (S       : Sem_Context;
      Rec_Def : Node_Id;
      Depth   : Natural) return Boolean;

   function Is_Controlled_Impl
     (S     : Sem_Context;
      T     : Node_Id;
      Depth : Natural) return Boolean
   is
      Full : Node_Id;
      Cur  : Node_Id;
   begin
      if not Node_Valid (T) or else Depth > 32 then
         return False;
      end if;
      Full := Full_Type_Decl (Specific_Type_Of (T));
      if not Node_Valid (Full) then
         return False;
      end if;

      if Has_Sem (Full) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Full);
         begin
            if Info.Is_Controlled or else Info.Is_Lim_Ctrl then
               return True;
            end if;
         end;
      end if;

      if (Node_Valid (S.Std.Ada_Controlled)
          and then Is_Ancestor_Of (S.Std.Ada_Controlled, Full))
        or else (Node_Valid (S.Std.Ada_Lim_Ctrl)
                 and then Is_Ancestor_Of (S.Std.Ada_Lim_Ctrl, Full))
      then
         return True;
      end if;

      if Is_Array (Full) then
         return Is_Controlled_Impl (S, Array_Component_Type (Full), Depth + 1);
      end if;

      Cur := Full;
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec_Def : constant Node_Id := Record_Def_Of_Type (Cur);
         begin
            if Node_Valid (Rec_Def)
              and then Record_Def_Has_Controlled (S, Rec_Def, Depth + 1)
            then
               return True;
            end if;
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
               Nxt : Node_Id;
            begin
               exit when not Node_Valid (Par);
               Nxt := Full_Type_Decl (Par);
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return False;
   end Is_Controlled_Impl;

   function Record_Def_Has_Controlled
     (S       : Sem_Context;
      Rec_Def : Node_Id;
      Depth   : Natural) return Boolean
   is
      Comps : Node_Vecs.Vector;
   begin
      if not Node_Valid (Rec_Def) or else Depth > 32 then
         return False;
      end if;
      Collect_Record_Component_Types (Rec_Def, Comps);
      for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
         if Is_Controlled_Impl (S, Node_Vecs.Element (Comps, CI), Depth + 1) then
            return True;
         end if;
      end loop;
      return False;
   end Record_Def_Has_Controlled;

   function Is_Controlled_Type (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_Controlled_Impl (S, T, 0);
   end Is_Controlled_Type;

   function Record_Def_Has_By_Ref
     (S       : Sem_Context;
      Rec_Def : Node_Id;
      Depth   : Natural) return Boolean;

   function Is_By_Reference_Impl
     (S     : Sem_Context;
      T     : Node_Id;
      Depth : Natural) return Boolean
   is
      Full : Node_Id;
      Cur  : Node_Id;
   begin
      if not Node_Valid (T) or else Depth > 32 then
         return False;
      end if;
      if Is_Tagged (T)
        or else Is_Task_Type (T)
        or else Is_Protected_Type (T)
        or else Is_Limited (T)
        or else Is_Controlled_Impl (S, T, Depth + 1)
      then
         return True;
      end if;

      Full := Full_Type_Decl (T);
      if not Node_Valid (Full) then
         return False;
      end if;

      if Get_Node (Full).Is_Volatile or else Get_Node (Full).Is_Atomic then
         return True;
      end if;

      if Is_Array (Full) then
         return Is_By_Reference_Impl (S, Array_Component_Type (Full), Depth + 1);
      end if;

      Cur := Full;
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec_Def : constant Node_Id := Record_Def_Of_Type (Cur);
         begin
            if Node_Valid (Rec_Def)
              and then Record_Def_Has_By_Ref (S, Rec_Def, Depth + 1)
            then
               return True;
            end if;
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
               Nxt : Node_Id;
            begin
               exit when not Node_Valid (Par);
               Nxt := Full_Type_Decl (Par);
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return False;
   end Is_By_Reference_Impl;

   function Record_Def_Has_By_Ref
     (S       : Sem_Context;
      Rec_Def : Node_Id;
      Depth   : Natural) return Boolean
   is
      Comps : Node_Vecs.Vector;
   begin
      if not Node_Valid (Rec_Def) or else Depth > 32 then
         return False;
      end if;
      Collect_Record_Component_Types (Rec_Def, Comps);
      for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
         if Is_By_Reference_Impl (S, Node_Vecs.Element (Comps, CI), Depth + 1) then
            return True;
         end if;
      end loop;
      return False;
   end Record_Def_Has_By_Ref;

   function Is_By_Reference (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_By_Reference_Impl (S, T, 0);
   end Is_By_Reference;

   -- =========================================================================
   -- View-Aware Type Predicates (RM 7.3, 7.3.1, 7.5, 4.9)
   -- =========================================================================

   function Decl_Can_See_Private_Of
     (Decl_Node : Node_Id;
      Priv_Type : Node_Id) return Boolean
   is
      function Node_In_Slice (Target : Node_Id; Items : List_Slice) return Boolean is
      begin
         for I in 1 .. List_Length (Items) loop
            if List_Item (Items, I) = Target then
               return True;
            end if;
         end loop;
         return False;
      end Node_In_Slice;

      Par_Pkg : Node_Id;
      Cur     : Node_Id := Decl_Node;
   begin
      if not Node_Valid (Decl_Node) or else not Node_Valid (Priv_Type) then
         return False;
      end if;
      if (Get_Node (Priv_Type).Decl_Kind /= A_Private_Type_Declaration and then Get_Node (Priv_Type).Decl_Kind /= A_Private_Extension_Declaration)
      then
         return True;
      end if;
      Par_Pkg := Get_Node (Priv_Type).Parent;
      if not Node_Valid (Par_Pkg) then
         return False;
      end if;

      -- 1. Check lexical ancestry (private part or body of Par_Pkg)
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Parent = Par_Pkg then
               return Node_In_Slice (Cur, Get_Node (Par_Pkg).L3);
            end if;
            if CR.Elem_Kind = A_Declaration
              and then CR.Decl_Kind = A_Package_Body_Declaration
              and then (CR.Sem_Decl = Par_Pkg or else CR.Sem_Body = Par_Pkg)
            then
               return True;
            end if;
            exit when not Node_Valid (CR.Parent) or else CR.Parent = Cur;
            Cur := CR.Parent;
         end;
      end loop;

      -- 2. Check library child unit hierarchy (RM 10.1.1(12))
      declare
         Child_U : constant Unit_Id := Get_Node (Decl_Node).Unit;
         Par_U   : constant Unit_Id := Get_Node (Par_Pkg).Unit;
      begin
         if Unit_Valid (Child_U) and then Unit_Valid (Par_U) and then Child_U /= Par_U then
            declare
               C_Name : constant String := To_Lower (To_String (Get_Unit (Child_U).Full_Name));
               P_Name : constant String := To_Lower (To_String (Get_Unit (Par_U).Full_Name));
            begin
               if C_Name'Length > P_Name'Length + 1
                 and then C_Name (C_Name'First .. C_Name'First + P_Name'Length) = P_Name & "."
               then
                  declare
                     CU : constant Unit_Rec := Get_Unit (Child_U);
                  begin
                     if CU.Is_Private_Unit or else CU.Kind in A_Library_Unit_Body or else CU.Kind in A_Subunit then
                        return True;
                     end if;
                     if Node_Valid (CU.Unit_Decl) then
                        Cur := Decl_Node;
                        for Step in 1 .. 64 loop
                           exit when not Node_Valid (Cur);
                           if Get_Node (Cur).Parent = CU.Unit_Decl then
                              return Node_In_Slice (Cur, Get_Node (CU.Unit_Decl).L3);
                           end if;
                           exit when not Node_Valid (Get_Node (Cur).Parent)
                             or else Get_Node (Cur).Parent = Cur;
                           Cur := Get_Node (Cur).Parent;
                        end loop;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;

      return False;
   end Decl_Can_See_Private_Of;

   function Is_Opaque_Private_In_View (S : Sem_Context; T : Node_Id) return Boolean is
      Cur  : Node_Id := T;
      Base : Node_Id;
      Full : Node_Id;
   begin
      for Step in 1 .. 16 loop
         if not Node_Valid (Cur) then
            return False;
         end if;
         Base := Base_Type_Decl (Cur);
         if Node_Valid (Base) and then Is_Class_Wide (Base) then
            Base := Specific_Type_Of (Base);
         end if;
         if not Node_Valid (Base) then
            return False;
         end if;
         if (Get_Node (Base).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Base).Decl_Kind = A_Private_Extension_Declaration)
         then
            if not A95_Sem.Scopes.Can_See_Private_Part (S, Get_Node (Base).Parent) then
               return True;
            end if;
            Full := Full_Type_Decl (Base);
            if Node_Valid (Full) and then Full /= Base then
               Cur := Full;
            else
               return False;
            end if;
         elsif Get_Node (Base).Decl_Kind = An_Ordinary_Type_Declaration
           and then Node_Valid (Get_Node (Base).C2)
           and then Get_Node (Get_Node (Base).C2).Def_Kind = A_Type_Definition
           and then Get_Node (Get_Node (Base).C2).Type_Kind = A_Derived_Type_Definition
         then
            -- RM 7.3.1(3): A type derived from an opaque private type outside the
            -- parent's package does not acquire full-view operations of the parent.
            declare
               Par_T : constant Node_Id := Immediate_Parent_Type (Base);
               PB    : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Par_T) then
                  PB := Base_Type_Decl (Par_T);
               end if;
               if Node_Valid (PB) and then PB /= Base then
                  if (Get_Node (PB).Decl_Kind = A_Private_Type_Declaration or else Get_Node (PB).Decl_Kind = A_Private_Extension_Declaration)
                    and then not Decl_Can_See_Private_Of (Base, PB)
                  then
                     if Get_Node (Base).Parent /= Get_Node (PB).Parent
                       or else Is_Opaque_Private_In_View (S, PB)
                     then
                        return True;
                     end if;
                  end if;
                  Cur := PB;
               else
                  return False;
               end if;
            end;
         else
            return False;
         end if;
      end loop;
      return False;
   end Is_Opaque_Private_In_View;

   function Comp_Full_View_Visible_For_Composite
     (S         : Sem_Context;
      Comp_Decl : Node_Id;
      Elem_T    : Node_Id) return Boolean
   is
      EB    : Node_Id;
      Owner : Node_Id;
   begin
      if not Node_Valid (Comp_Decl) or else not Node_Valid (Elem_T) then
         return True;
      end if;
      EB := Base_Type_Decl (Elem_T);
      if not Node_Valid (EB)
        or else (Get_Node (EB).Decl_Kind /= A_Private_Type_Declaration and then Get_Node (EB).Decl_Kind /= A_Private_Extension_Declaration)
      then
         return True;
      end if;
      if Is_Opaque_Private_In_View (S, EB) then
         return False;
      end if;
      if Decl_Can_See_Private_Of (Comp_Decl, EB) then
         return True;
      end if;
      declare
         EB_Pkg  : constant Node_Id := Get_Node (EB).Parent;
         In_Pkg  : Boolean := False;
         Cur_Par : Node_Id := Get_Node (Comp_Decl).Parent;
      begin
         if not Node_Valid (EB_Pkg) then
            return False;
         end if;
         for Step in 1 .. 64 loop
            exit when not Node_Valid (Cur_Par);
            if Cur_Par = EB_Pkg then
               In_Pkg := True;
               exit;
            end if;
            exit when not Node_Valid (Get_Node (Cur_Par).Parent)
              or else Get_Node (Cur_Par).Parent = Cur_Par;
            Cur_Par := Get_Node (Cur_Par).Parent;
         end loop;
         if not In_Pkg then
            return False;
         end if;
         Owner := Get_Node (Comp_Decl).Parent;
         for SI in Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
            declare
               Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
            begin
               if Sc.Owner_Node = Owner
                 or else (Node_Valid (Sc.Owner_Node)
                          and then (Get_Node (Sc.Owner_Node).Sem_Decl = Owner
                                    or else Get_Node (Sc.Owner_Node).Sem_Body = Owner))
               then
                  return True;
               end if;
            end;
         end loop;
         return False;
      end;
   end Comp_Full_View_Visible_For_Composite;

   function Is_Limited_In_View_Impl
     (S     : Sem_Context;
      T     : Node_Id;
      Depth : Natural) return Boolean
   is
      Base : Node_Id;
      Full : Node_Id;

      function Rec_Def_Limited_In_View (Rec_Decl, Rec_Def : Node_Id) return Boolean is
         Comps : Node_Vecs.Vector;
      begin
         Collect_Record_Component_Types (Rec_Def, Comps);
         for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
            declare
               CT : constant Node_Id := Node_Vecs.Element (Comps, CI);
            begin
               if not Comp_Full_View_Visible_For_Composite (S, Rec_Decl, CT) then
                  if Is_Limited (Base_Type_Decl (CT)) then
                     return True;
                  end if;
               elsif Is_Limited_In_View_Impl (S, CT, Depth + 1) then
                  return True;
               end if;
            end;
         end loop;
         return False;
      end Rec_Def_Limited_In_View;
   begin
      if not Node_Valid (T) or else Depth > 16 then
         return False;
      end if;
      Base := Base_Type_Decl (Specific_Type_Of (T));
      if Node_Valid (Base)
        and then (Get_Node (Base).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Base).Decl_Kind = A_Private_Extension_Declaration)
      then
         Full := Full_Type_Decl (Base);
         if not Node_Valid (Full)
           or else Full = Base
           or else not A95_Sem.Scopes.Can_See_Private_Part (S, Get_Node (Base).Parent)
         then
            return Is_Limited (Base);
         end if;
      end if;
      Full := Full_Type_Decl (Specific_Type_Of (T));
      if not Node_Valid (Full) then
         return Is_Limited (T);
      end if;
      Base := Full;
      if Get_Node (Base).Decl_Kind = An_Ordinary_Type_Declaration
        and then Node_Valid (Get_Node (Base).C2)
        and then Get_Node (Get_Node (Base).C2).Def_Kind = A_Type_Definition
      then
         declare
            VR : constant Node_Rec := Get_Node (Get_Node (Base).C2);
         begin
            if (VR.Type_Kind = An_Unconstrained_Array_Definition or else VR.Type_Kind = A_Constrained_Array_Definition)
            then
               declare
                  Comp_T : constant Node_Id := Array_Component_Type (Base);
               begin
                  if not Comp_Full_View_Visible_For_Composite (S, Base, Comp_T) then
                     return Is_Limited (Base_Type_Decl (Comp_T));
                  end if;
                  return Is_Limited_In_View_Impl (S, Comp_T, Depth + 1);
               end;
            elsif (VR.Type_Kind = A_Record_Type_Definition or else VR.Type_Kind = A_Tagged_Record_Type_Definition)
              and then not Trait_Is_Limited (VR.Trait_Kind)
            then
               return Rec_Def_Limited_In_View (Base, VR.C1);
            elsif VR.Type_Kind = A_Derived_Record_Extension_Definition
              and then not Trait_Is_Limited (VR.Trait_Kind)
            then
               declare
                  Par : Node_Id;
               begin
                  if Node_Valid (VR.Sem_Type) then
                     Par := VR.Sem_Type;
                  else
                     Par := Immediate_Parent_Type (Base);
                  end if;
                  if Node_Valid (Par)
                    and then Is_Limited_In_View_Impl (S, Par, Depth + 1)
                  then
                     return True;
                  end if;
               end;
               return Rec_Def_Limited_In_View (Base, VR.C2);
            elsif VR.Type_Kind = A_Derived_Type_Definition
              and then not Trait_Is_Limited (VR.Trait_Kind)
            then
               declare
                  Par : Node_Id;
               begin
                  if Node_Valid (VR.Sem_Type) then
                     Par := VR.Sem_Type;
                  else
                     Par := Immediate_Parent_Type (Base);
                  end if;
                  if Node_Valid (Par) then
                     return Is_Limited_In_View_Impl (S, Par, Depth + 1);
                  end if;
               end;
            end if;
         end;
      end if;
      return Is_Limited (Full);
   end Is_Limited_In_View_Impl;

   function Is_Limited_In_View (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_Limited_In_View_Impl (S, T, 0);
   end Is_Limited_In_View;

   function Is_Indefinite_In_View (S : Sem_Context; T : Node_Id) return Boolean is
      Base : Node_Id;
      Full : Node_Id;
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if Is_Class_Wide (T) then
         return True;
      end if;
      Base := Base_Type_Decl (T);
      if Node_Valid (Base)
        and then (Get_Node (Base).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Base).Decl_Kind = A_Private_Extension_Declaration)
        and then A95_Sem.Scopes.Can_See_Private_Part (S, Get_Node (Base).Parent)
      then
         Full := Full_Type_Decl (Base);
         if Node_Valid (Full) and then Full /= Base then
            return Is_Indefinite (Full);
         end if;
      end if;
      return Is_Indefinite (T);
   end Is_Indefinite_In_View;

   -- RM 4.9(26): Static subtype check in the current view.
   -- ONLY unwraps private types to their visible Sem_Body (never constrained subtypes).
   function Is_Static_Subtype_In_View (S : Sem_Context; T : Node_Id) return Boolean is
      Cur : Node_Id := Resolve_Type_Node (T);
      FT  : Node_Id;
      RT  : Node_Id;
   begin
      if not Node_Valid (Cur) then
         return False;
      end if;
      -- RM 4.9(26): Generic formal types and types derived from them are never static.
      FT := Full_Type_Decl (Cur);
      RT := Root_Type_Decl (Cur);
      if (Node_Valid (FT) and then Get_Node (FT).Decl_Kind = A_Formal_Type_Declaration)
        or else (Node_Valid (RT) and then Get_Node (RT).Decl_Kind = A_Formal_Type_Declaration)
      then
         return False;
      end if;

      -- Unwrap private type/extension ONLY when its full view is visible here;
      -- NEVER unwrap A_Subtype_Declaration (except an unconstrained subtype of a
      -- private type whose full view has since become visible).
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind /= A_Declaration then
               return False;
            end if;
            if (CR.Decl_Kind = A_Private_Type_Declaration or else CR.Decl_Kind = A_Private_Extension_Declaration)
            then
               if A95_Sem.Scopes.Can_See_Private_Part (S, CR.Parent)
                 and then Node_Valid (CR.Sem_Body)
                 and then CR.Sem_Body /= Cur
               then
                  Cur := CR.Sem_Body;
               else
                  return False;
               end if;
            elsif CR.Decl_Kind = A_Subtype_Declaration then
               if CR.Is_Static_Subtype then
                  return True;
               end if;
               -- If this subtype has NO constraint of its own and its parent is a
               -- private type whose full view is now visible, check that parent.
               if Node_Valid (CR.C2)
                 and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                 and then not Node_Valid (Get_Node (CR.C2).C2)
               then
                  declare
                     Par : constant Node_Id := Unwind_One_Subtype (Cur);
                  begin
                     if Node_Valid (Par) and then Par /= Cur
                       and then (Get_Node (Par).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Par).Decl_Kind = A_Private_Extension_Declaration)
                     then
                        Cur := Par;
                     else
                        return False;
                     end if;
                  end;
               else
                  return False;
               end if;
            else
               exit;
            end if;
         end;
      end loop;

      if not Node_Valid (Cur) then
         return False;
      end if;
      if Get_Node (Cur).Is_Static_Subtype then
         return True;
      end if;
      if Get_Node (Cur).Decl_Kind = An_Ordinary_Type_Declaration
        and then Has_Sem (Cur)
      then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Cur);
         begin
            if (Info.Has_Static_Lo and then Info.Has_Static_Hi)
              or else Info.Has_Modulus
            then
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_Static_Subtype_In_View;

   -- =========================================================================
   -- Array & Access Component/Designated Type Extraction
   -- =========================================================================

   function Array_Dimensions (T : Node_Id) return Natural is
      Def : constant Node_Id := Find_Array_Def (T);
   begin
      if not Node_Valid (Def) then
         return 0;
      end if;
      return List_Length (Get_Node (Def).L1);
   end Array_Dimensions;

   function Array_Component_Type (T : Node_Id) return Node_Id is
      Def  : constant Node_Id := Find_Array_Def (T);
      Comp : Node_Id;
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      Comp := Get_Node (Def).C1;
      if not Node_Valid (Comp) then
         return Nil_Node_Id;
      end if;
      if Node_Valid (Get_Node (Comp).Sem_Type) then
         return Resolve_Type_Node (Get_Node (Comp).Sem_Type);
      end if;
      return Resolve_Type_Node (Comp);
   end Array_Component_Type;

   function Array_Index_Type (T : Node_Id; Dim : Positive) return Node_Id is
      Def  : constant Node_Id := Find_Array_Def (T);
      Idx  : Node_Id;
      IR   : Node_Rec;
      Res  : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      if Dim > List_Length (Get_Node (Def).L1) then
         return Nil_Node_Id;
      end if;
      Idx := List_Item (Get_Node (Def).L1, Dim);
      if not Node_Valid (Idx) then
         return Nil_Node_Id;
      end if;
      IR := Get_Node (Idx);
      if Node_Valid (IR.Sem_Type) then
         return Resolve_Type_Node (IR.Sem_Type);
      end if;
      if IR.Elem_Kind = A_Definition
        and then (IR.Def_Kind = A_Discrete_Subtype_Definition or else IR.Def_Kind = A_Discrete_Range)
      then
         case IR.Disc_Range_Kind is
            when A_Discrete_Subtype_Indication =>
               Res := Resolve_Type_Node (IR.C1);
            when A_Discrete_Simple_Expression_Range =>
               if Node_Valid (IR.C1) and then Node_Valid (Get_Node (IR.C1).Sem_Type) then
                  Res := Resolve_Type_Node (Get_Node (IR.C1).Sem_Type);
               elsif Node_Valid (IR.C2) and then Node_Valid (Get_Node (IR.C2).Sem_Type) then
                  Res := Resolve_Type_Node (Get_Node (IR.C2).Sem_Type);
               end if;
            when A_Discrete_Range_Attribute_Reference =>
               if Node_Valid (IR.C3) then
                  Res := Resolve_Type_Node (IR.C3);
               end if;
            when Not_A_Discrete_Range =>
               Res := Resolve_Type_Node (Idx);
         end case;
         return Res;
      end if;
      return Resolve_Type_Node (Idx);
   end Array_Index_Type;

   function Designated_Type (T : Node_Id) return Node_Id is
      Def : constant Node_Id := Find_Access_Def (T);
      DR  : Node_Rec;
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      DR := Get_Node (Def);
      if DR.Access_Type_Kind not in Access_To_Object_Definition then
         return Nil_Node_Id;
      end if;
      if Node_Valid (DR.C1) then
         declare
            Sub_Ind : constant Node_Id := DR.C1;
            SR      : constant Node_Rec := Get_Node (Sub_Ind);
         begin
            if Node_Valid (SR.Sem_Type) then
               return Resolve_Type_Node (SR.Sem_Type);
            end if;
            return Resolve_Type_Node (Sub_Ind);
         end;
      end if;
      if Node_Valid (DR.Sem_Type) then
         return Resolve_Type_Node (DR.Sem_Type);
      end if;
      return Nil_Node_Id;
   end Designated_Type;

   function Make_Anon_Access_Type
     (S           : Sem_Context;
      Host_Unit   : Unit_Id;
      Span        : Source_Span;
      Desig_T     : Node_Id;
      Target_Mark : Node_Id;
      Acc_Level   : Natural) return Node_Id
   is
      pragma Unreferenced (S);
      TD   : constant Node_Id := New_Node (Host_Unit, A_Declaration, Span);
      Def  : constant Node_Id := New_Node (Host_Unit, A_Definition, Span);
      SI   : constant Node_Id := New_Node (Host_Unit, A_Definition, Span);
      TDR  : Node_Rec := Get_Node (TD);
      DefR : Node_Rec := Get_Node (Def);
      SIR  : Node_Rec := Get_Node (SI);
   begin
      SIR.Def_Kind            := A_Subtype_Indication;
      SIR.C1                  := Target_Mark;
      SIR.Sem_Type            := Desig_T;
      SIR.Is_Part_Of_Implicit := True;
      SIR.Parent              := Def;
      Set_Node (SI, SIR);

      DefR.Def_Kind            := A_Type_Definition;
      DefR.Type_Kind           := An_Access_Type_Definition;
      DefR.Access_Type_Kind    := An_Access_To_Variable;
      DefR.C1                  := SI;
      DefR.Sem_Type            := Desig_T;
      DefR.Is_Part_Of_Implicit := True;
      DefR.Parent              := TD;
      Set_Node (Def, DefR);

      TDR.Decl_Kind           := An_Ordinary_Type_Declaration;
      TDR.Decl_Origin         := An_Implicit_Predefined_Declaration;
      TDR.C2                  := Def;
      TDR.Sem_Type            := TD;
      TDR.Sem_Base_Type       := TD;
      TDR.Sem_Root_Type       := TD;
      TDR.Sem_Acc_Level       := Acc_Level;
      TDR.Is_All              := True;
      TDR.Is_Part_Of_Implicit := True;
      Set_Node (TD, TDR);

      return TD;
   end Make_Anon_Access_Type;

   function Make_Anon_Access_Type
     (S         : Sem_Context;
      Host_Unit : Unit_Id;
      Span      : Source_Span;
      Desig_T   : Node_Id) return Node_Id
   is
   begin
      return Make_Anon_Access_Type
        (S, Host_Unit, Span, Desig_T, Nil_Node_Id, S.Cur_Acc_Level);
   end Make_Anon_Access_Type;

   -- =========================================================================
   -- Tagged & Class-Wide Relationships (RM 3.4.1, 3.9)
   -- =========================================================================

   function Make_Class_Wide_Type
     (S          : Sem_Context;
      Specific_T : Node_Id) return Node_Id
   is
      pragma Unreferenced (S);
      Norm : constant Node_Id := Resolve_Type_Node (Specific_T);
      Base : Node_Id;
      Full : Node_Id;
      CW   : Node_Id;
      DefN : Node_Id;
      BR   : Node_Rec;
      FR   : Node_Rec;
      CR   : Node_Rec;
      DR   : Node_Rec;
   begin
      if not Node_Valid (Norm) then
         return Nil_Node_Id;
      end if;
      if Is_Class_Wide (Norm) then
         return Base_Type_Decl (Norm);
      end if;

      Base := Base_Type_Decl (Norm);
      Full := Full_Type_Decl (Base);
      if not Node_Valid (Base) then
         return Nil_Node_Id;
      end if;

      --  Check cached class-wide node on Base or Full
      BR := Get_Node (Base);
      if Node_Valid (BR.Sem_Extra)
        and then Get_Node (BR.Sem_Extra).Is_Class_Wide
      then
         return BR.Sem_Extra;
      end if;

      if Node_Valid (Full) and then Full /= Base then
         FR := Get_Node (Full);
         if Node_Valid (FR.Sem_Extra)
           and then Get_Node (FR.Sem_Extra).Is_Class_Wide
         then
            if not Node_Valid (BR.Sem_Extra) then
               BR.Sem_Extra := FR.Sem_Extra;
               Set_Node (Base, BR);
            end if;
            return FR.Sem_Extra;
         end if;
      end if;

      --  Create new implicit class-wide subtype declaration node
      CW   := New_Node (BR.Unit, A_Declaration, BR.Span);
      DefN := New_Node (BR.Unit, A_Defining_Name, BR.Span);

      DR := Get_Node (DefN);
      DR.Def_Name_Kind      := A_Defining_Identifier;
      DR.Name               := Intern (Decl_Name_Str (Base) & "'Class");
      DR.Parent             := CW;
      DR.Sem_Decl           := CW;
      DR.Sem_Type           := CW;
      DR.Is_Part_Of_Implicit := True;
      Set_Node (DefN, DR);

      CR := Get_Node (CW);
      CR.Decl_Kind           := A_Subtype_Declaration;
      CR.Decl_Origin         := An_Implicit_Predefined_Declaration;
      CR.Parent              := BR.Parent;
      CR.L1                  := Make_List_1 (DefN, Parent => CW);
      CR.Sem_Base_Type       := Base;
      CR.Sem_Type            := Base;
      CR.Sem_Root_Type       := Root_Type_Decl (Base);
      CR.Sem_Acc_Level       := BR.Sem_Acc_Level;
      CR.Is_Part_Of_Implicit := True;
      CR.Is_Class_Wide       := True;
      CR.Is_Tagged           := True;
      CR.Is_Limited          := Is_Limited (Base);
      CR.Is_Abstract         := False;
      CR.Is_Frozen           := BR.Is_Frozen;
      Set_Node (CW, CR);

      --  Cache on Base and Full (if not already occupied)
      if not Node_Valid (BR.Sem_Extra) then
         BR.Sem_Extra := CW;
         Set_Node (Base, BR);
      end if;
      if Node_Valid (Full) and then Full /= Base then
         FR := Get_Node (Full);
         if not Node_Valid (FR.Sem_Extra) then
            FR.Sem_Extra := CW;
            Set_Node (Full, FR);
         end if;
      end if;

      return CW;
   end Make_Class_Wide_Type;

   function Specific_Type_Of (T : Node_Id) return Node_Id is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;

      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
         begin
            if Rec.Is_Class_Wide then
               if Node_Valid (Rec.Sem_Base_Type)
                 and then Rec.Sem_Base_Type /= Cur
               then
                  return Base_Type_Decl (Rec.Sem_Base_Type);
               elsif Node_Valid (Rec.Sem_Type) and then Rec.Sem_Type /= Cur then
                  return Base_Type_Decl (Rec.Sem_Type);
               end if;
               return Cur;
            end if;
            if Rec.Decl_Kind = A_Subtype_Declaration then
               declare
                  Next : constant Node_Id := Unwind_One_Subtype (Cur);
               begin
                  exit when not Node_Valid (Next) or else Next = Cur;
                  Cur := Next;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return Base_Type_Decl (Cur);
   end Specific_Type_Of;

   function Is_Ancestor_Of
     (Ancestor   : Node_Id;
      Descendant : Node_Id) return Boolean
   is
      A_Spec : constant Node_Id := Specific_Type_Of (Ancestor);
      A_Base : constant Node_Id := Base_Type_Decl (A_Spec);
      A_Full : constant Node_Id := Full_Type_Decl (A_Spec);
      Cur    : Node_Id := Specific_Type_Of (Descendant);
   begin
      if not Node_Valid (A_Spec) or else not Node_Valid (Cur) then
         return False;
      end if;

      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            C_Base : constant Node_Id := Base_Type_Decl (Cur);
            C_Full : constant Node_Id := Full_Type_Decl (C_Base);
            Next   : Node_Id := Nil_Node_Id;
         begin
            if Cur = Ancestor
              or else C_Base = A_Base
              or else C_Base = A_Full
              or else (Node_Valid (C_Full)
                       and then (C_Full = A_Base or else C_Full = A_Full))
            then
               return True;
            end if;

            --  Walk derived / private-extension parent chain
            Next := Immediate_Parent_Type (C_Full);
            if not Node_Valid (Next) and then C_Base /= C_Full then
               Next := Immediate_Parent_Type (C_Base);
            end if;
            exit when not Node_Valid (Next)
              or else Next = Cur
              or else Next = C_Base
              or else Next = C_Full;
            Cur := Specific_Type_Of (Next);
         end;
      end loop;
      return False;
   end Is_Ancestor_Of;

   function Is_Anon_Access_Type (S : Sem_Context; T : Node_Id) return Boolean is
      B : constant Node_Id := Base_Type_Decl (T);
   begin
      if not Node_Valid (B) or else Is_Universal_Access (S, B) then
         return False;
      end if;
      return Is_Access_To_Object (B)
        and then Get_Node (B).Is_Part_Of_Implicit
        and then Get_Node (B).Decl_Origin = An_Implicit_Predefined_Declaration;
   end Is_Anon_Access_Type;

   function Types_Match
     (S          : Sem_Context;
      Actual_T   : Node_Id;
      Expected_T : Node_Id) return Boolean
   is
      A : constant Node_Id := Resolve_Type_Node (Actual_T);
      E : constant Node_Id := Resolve_Type_Node (Expected_T);
   begin
      if not Node_Valid (A) or else not Node_Valid (E) then
         return False;
      end if;
      if A = E then
         return True;
      end if;

      --  Universal types (RM 8.6(25-29))
      if Is_Universal_Int (S, A) and then Is_Integer (E) then
         return True;
      end if;
      if Is_Universal_Int (S, E) and then Is_Integer (A) then
         return True;
      end if;
      if Is_Universal_Real (S, A) and then Is_Real (E) then
         return True;
      end if;
      if Is_Universal_Real (S, E) and then Is_Real (A) then
         return True;
      end if;
      if Is_Universal_Fixed (S, A) and then Is_Fixed_Point (E) then
         return True;
      end if;
      if Is_Universal_Fixed (S, E) and then Is_Fixed_Point (A) then
         return True;
      end if;
      if Is_Universal_Access (S, A) and then Is_Access (E) then
         return True;
      end if;
      if Is_Universal_Access (S, E) and then Is_Access (A) then
         return True;
      end if;

      --  Class-wide matching (RM 3.4.1(10), 8.6(23))
      if Is_Class_Wide (E) then
         if Is_Tagged (A) then
            return Is_Ancestor_Of (Specific_Type_Of (E), Specific_Type_Of (A));
         end if;
         return False;
      end if;
      if Is_Class_Wide (A) then
         return False;
      end if;

      --  Same base type / subtype / private-full view matching
      declare
         AB : constant Node_Id := Base_Type_Decl (A);
         EB : constant Node_Id := Base_Type_Decl (E);
         AF : constant Node_Id := Full_Type_Decl (AB);
         EF : constant Node_Id := Full_Type_Decl (EB);
      begin
         if AB = EB then
            return True;
         end if;
         if Node_Valid (AF) and then AF = EF then
            return True;
         end if;
      end;

      --  Implicit conversion from named general/pool access to anonymous access parameter
      if Is_Anon_Access_Type (S, E) and then Is_Access_To_Object (A) then
         if Is_Access_Constant (A) and then not Is_Access_Constant (E) then
            return False;
         end if;
         return Types_Match (S, Designated_Type (A), Designated_Type (E));
      end if;

      return False;
   end Types_Match;

   function Is_Convertible
     (S      : Sem_Context;
      From_T : Node_Id;
      To_T   : Node_Id) return Boolean
   is
      F : constant Node_Id := Resolve_Type_Node (From_T);
      T : constant Node_Id := Resolve_Type_Node (To_T);
   begin
      if not Node_Valid (F) or else not Node_Valid (T) then
         return False;
      end if;

      --  Same type or directly matching types (subtypes, views, universals)
      if Types_Match (S, F, T) or else Types_Match (S, T, F) then
         return True;
      end if;

      --  Numeric-to-numeric (RM 4.6(9))
      if Is_Numeric (F) and then Is_Numeric (T) then
         return True;
      end if;

      --  Array-to-array (RM 4.6(10-12))
      if Is_Array (F) and then Is_Array (T) then
         declare
            D_F : constant Natural := Array_Dimensions (F);
            D_T : constant Natural := Array_Dimensions (T);
         begin
            if D_F > 0 and then D_F = D_T then
               declare
                  Idx_Ok : Boolean := True;
               begin
                  for D in 1 .. D_F loop
                     if not Is_Convertible
                       (S, Array_Index_Type (F, D), Array_Index_Type (T, D))
                     then
                        Idx_Ok := False;
                        exit;
                     end if;
                  end loop;
                  if Idx_Ok
                    and then Subtypes_Statically_Match
                      (S, Array_Component_Type (F), Array_Component_Type (T))
                  then
                     -- RM 4.6(12): Component subtypes must statically match, including
                     -- inline discriminant/index constraints on the array's component_definition.
                     declare
                        function Comp_Has_Constraint (Arr_T : Node_Id) return Boolean is
                           AD : constant Node_Id := Find_Array_Def (Arr_T);
                           CT : constant Node_Id := Array_Component_Type (Arr_T);
                        begin
                           if Node_Valid (AD) and then Node_Valid (Get_Node (AD).C1) then
                              declare
                                 CD : Node_Id := Get_Node (AD).C1;
                              begin
                                 if Get_Node (CD).Def_Kind = A_Component_Definition
                                   and then Node_Valid (Get_Node (CD).C1)
                                 then
                                    CD := Get_Node (CD).C1;
                                 end if;
                                 if Get_Node (CD).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (CD).C2)
                                 then
                                    return True;
                                 end if;
                              end;
                           end if;
                           if Node_Valid (CT) then
                              declare
                                 Cur : Node_Id := CT;
                              begin
                                 for Step in 1 .. 16 loop
                                    exit when not Node_Valid (Cur);
                                    declare
                                       CR : constant Node_Rec := Get_Node (Cur);
                                    begin
                                       if CR.Decl_Kind = A_Subtype_Declaration
                                         and then Node_Valid (CR.C2)
                                       then
                                          if Node_Valid (Get_Node (CR.C2).C2) then
                                             return True;
                                          end if;
                                          exit when not Node_Valid (CR.Sem_Type) or else CR.Sem_Type = Cur;
                                          Cur := CR.Sem_Type;
                                       else
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;
                           return False;
                        end Comp_Has_Constraint;
                     begin
                        if Comp_Has_Constraint (F) = Comp_Has_Constraint (T) then
                           return True;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
         --  Same-root derived array types also convert (RM 4.6(21))
         declare
            RF : constant Node_Id := Root_Type_Decl (F);
            RT : constant Node_Id := Root_Type_Decl (T);
         begin
            if Node_Valid (RF) and then RF = RT then
               return True;
            end if;
         end;
         return False;
      end if;

      --  Access-to-object conversion (RM 4.6(13-17))
      if Is_Access_To_Object (F) and then Is_Access_To_Object (T) then
         if Is_Universal_Access (S, F) or else Is_Universal_Access (S, T) then
            return True;
         end if;
         --  Same-root derived access types (RM 4.6(21))
         declare
            RF : constant Node_Id := Root_Type_Decl (F);
            RT : constant Node_Id := Root_Type_Decl (T);
         begin
            if Node_Valid (RF) and then RF = RT then
               return True;
            end if;
         end;
         --  Cannot convert access-to-constant to access-to-variable (RM 4.6(15))
         if Is_Access_Constant (F) and then not Is_Access_Constant (T) then
            return False;
         end if;
         --  Target must be a general access type (or anonymous access) (RM 4.6(14))
         if not Is_General_Access (T) and then not Is_Anon_Access_Type (S, T) then
            return False;
         end if;
         declare
            DF : constant Node_Id := Designated_Type (F);
            DT : constant Node_Id := Designated_Type (T);
         begin
            if not Node_Valid (DF) or else not Node_Valid (DT) then
               return False;
            end if;
            --  RM 4.6(13): Tagged designated types must be convertible (rejects
            --  specific-to-descendant downcasts).
            if Is_Tagged (DF) and then Is_Tagged (DT) then
               return Is_Convertible (S, DF, DT);
            end if;
            --  RM 4.6(16): Untagged same designated type: subtypes must statically
            --  match, or the designated type is discriminated and at least one
            --  designated subtype is unconstrained.
            if Full_Type_Decl (DF) = Full_Type_Decl (DT) then
               if Subtypes_Statically_Match (S, DF, DT) then
                  return True;
               end if;
               if Node_Valid (Discriminant_Part_Of (DF))
                 and then (Is_Unconstrained (DF) or else Is_Unconstrained (DT))
               then
                  return True;
               end if;
               return False;
            end if;
            if Is_Array (DF) and then Is_Array (DT) then
               return Is_Convertible (S, DF, DT);
            end if;
            return False;
         end;
      end if;

      --  Access-to-subprogram conversion (RM 4.6(18-20))
      if Is_Access_To_Subprogram (F) and then Is_Access_To_Subprogram (T) then
         if Is_Universal_Access (S, F) or else Is_Universal_Access (S, T) then
            return True;
         end if;
         declare
            RF : constant Node_Id := Root_Type_Decl (F);
            RT : constant Node_Id := Root_Type_Decl (T);
         begin
            if Node_Valid (RF) and then RF = RT then
               return True;
            end if;
         end;
         declare
            DF : constant Node_Id := Find_Access_Def (F);
            DT : constant Node_Id := Find_Access_Def (T);
         begin
            if Node_Valid (DF) and then Node_Valid (DT) then
               --  Protected vs non-protected must match
               if Get_Node (DF).Access_Type_Kind /= Get_Node (DT).Access_Type_Kind then
                  return False;
               end if;
               return Profiles_Conform (S, DF, DT, Conf_Subtype);
            end if;
         end;
         return False;
      end if;

      --  Tagged types (RM 4.6(21-24))
      if Is_Tagged (F) and then Is_Tagged (T) then
         declare
            SF : constant Node_Id := Specific_Type_Of (F);
            ST : constant Node_Id := Specific_Type_Of (T);
         begin
            --  Upward conversion (descendant -> ancestor, specific or class-wide)
            if Is_Ancestor_Of (ST, SF) then
               return True;
            end if;
            --  Downward conversion from class-wide (Ancestor'Class -> Descendant['Class])
            if Is_Class_Wide (F) and then Is_Ancestor_Of (SF, ST) then
               return True;
            end if;
            return False;
         end;
      end if;

      --  Non-tagged same-root derived types (RM 4.6(21))
      if not Is_Tagged (F) and then not Is_Tagged (T) then
         declare
            RF : constant Node_Id := Root_Type_Decl (F);
            RT : constant Node_Id := Root_Type_Decl (T);
         begin
            if Node_Valid (RF) and then RF = RT then
               return True;
            end if;
         end;
      end if;

      return False;
   end Is_Convertible;

   -- =========================================================================
   -- Subtype Static Matching (RM 4.9.1) & Subprogram Conformance (RM 6.3.1)
   -- =========================================================================

   function Static_Vals_Equal (A, B : Static_Val) return Boolean is
   begin
      if A.Kind /= B.Kind or else A.Kind = SV_None then
         return False;
      end if;
      case A.Kind is
         when SV_Int =>
            return A.Int_Val = B.Int_Val;
         when SV_Real =>
            return A.Real_Val = B.Real_Val;
         when SV_Enum =>
            return A.Enum_Pos = B.Enum_Pos;
         when SV_String =>
            return A.Str_Val = B.Str_Val;
         when SV_Null =>
            return True;
         when SV_None =>
            return False;
      end case;
   end Static_Vals_Equal;

   function Is_Null_Static_Range (Lo, Hi : Static_Val) return Boolean is
   begin
      if Lo.Kind /= Hi.Kind or else Lo.Kind = SV_None then
         return False;
      end if;
      case Lo.Kind is
         when SV_Int =>
            return Lo.Int_Val > Hi.Int_Val;
         when SV_Real =>
            return Lo.Real_Val > Hi.Real_Val;
         when SV_Enum =>
            return Lo.Enum_Pos > Hi.Enum_Pos;
         when others =>
            return False;
      end case;
   end Is_Null_Static_Range;

   -- Unwind unconstrained subtype declarations (subtype S is T;)
   function Unwind_Unconstrained_Subtypes (T : Node_Id) return Node_Id is
      Cur : Node_Id := Resolve_Type_Node (T);
   begin
      for Step in 1 .. Max_Walk loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
         begin
            if Rec.Is_Class_Wide or else Rec.Decl_Kind /= A_Subtype_Declaration then
               exit;
            end if;
            --  Stop if this subtype declaration introduces a constraint
            if Node_Valid (Rec.C2)
              and then Get_Node (Rec.C2).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Rec.C2).C2)
            then
               exit;
            end if;
            declare
               Next : constant Node_Id := Unwind_One_Subtype (Cur);
            begin
               exit when not Node_Valid (Next) or else Next = Cur;
               Cur := Next;
            end;
         end;
      end loop;
      return Cur;
   end Unwind_Unconstrained_Subtypes;

   function Discriminant_Constraints_Statically_Match
     (S        : Sem_Context;
      Rec_Type : Node_Id;
      C1, C2   : Node_Id) return Boolean
   is
      Host_T    : Node_Id;
      Disc_Part : Node_Id;
      D_Names   : Node_Vecs.Vector;
   begin
      if not Node_Valid (C1) or else not Node_Valid (C2) then
         return False;
      end if;
      if Get_Node (C1).Constraint_Kind /= A_Discriminant_Constraint
        or else Get_Node (C2).Constraint_Kind /= A_Discriminant_Constraint
      then
         return False;
      end if;

      if Node_Valid (Rec_Type) and then Is_Access_To_Object (Rec_Type) then
         Host_T := Designated_Type (Rec_Type);
      else
         Host_T := Rec_Type;
      end if;
      Disc_Part := Discriminant_Part_Of (Host_T);
      if Node_Valid (Disc_Part)
        and then Get_Node (Disc_Part).Def_Kind = An_Unknown_Discriminant_Part
      then
         declare
            Full : constant Node_Id := Full_Type_Decl (Host_T);
         begin
            if Node_Valid (Full)
              and then Node_Valid (Get_Node (Full).C1)
              and then Get_Node (Get_Node (Full).C1).Def_Kind = A_Known_Discriminant_Part
            then
               Disc_Part := Get_Node (Full).C1;
            end if;
         end;
      end if;

      if Node_Valid (Disc_Part)
        and then Get_Node (Disc_Part).Def_Kind = A_Known_Discriminant_Part
      then
         declare
            Specs : constant List_Slice := Get_Node (Disc_Part).L1;
         begin
            for SI in 1 .. List_Length (Specs) loop
               declare
                  Sp : constant Node_Id := List_Item (Specs, SI);
               begin
                  if Node_Valid (Sp) then
                     for NI in 1 .. List_Length (Get_Node (Sp).L1) loop
                        Node_Vecs.Append (D_Names, List_Item (Get_Node (Sp).L1, NI));
                     end loop;
                  end if;
               end;
            end loop;
         end;
      end if;

      if not Node_Vecs.Is_Empty (D_Names) then
         declare
            Num_D : constant Positive := Positive (Node_Vecs.Length (D_Names));
            type SV_Arr is array (1 .. Num_D) of Static_Val;
            type Bool_Arr is array (1 .. Num_D) of Boolean;

            procedure Extract_Disc_Vals
              (Constr : Node_Id;
               Vals   : out SV_Arr;
               Set_F  : out Bool_Arr;
               All_Ok : out Boolean)
            is
               Empty_SV : Static_Val;
               CL       : constant List_Slice := Get_Node (Constr).L1;
               Pos_Idx  : Natural := 0;
            begin
               Vals   := (others => Empty_SV);
               Set_F  := (others => False);
               All_Ok := True;
               for I in 1 .. List_Length (CL) loop
                  declare
                     A_Id  : constant Node_Id  := List_Item (CL, I);
                     AR    : constant Node_Rec := Get_Node (A_Id);
                     Val_N : Node_Id := A_Id;
                  begin
                     if AR.Elem_Kind = An_Association then
                        Val_N := AR.C2;
                     end if;
                     if not Node_Valid (Val_N)
                       or else not Has_Sem (Val_N)
                       or else not Get_Sem (S, Val_N).Has_Static_Val
                     then
                        All_Ok := False;
                        return;
                     end if;
                     declare
                        SV : constant Static_Val := Get_Sem (S, Val_N).Static_Val;
                     begin
                        if AR.Elem_Kind /= An_Association
                          or else List_Length (AR.L1) = 0
                        then
                           Pos_Idx := Pos_Idx + 1;
                           if Pos_Idx > Num_D then
                              All_Ok := False;
                              return;
                           end if;
                           Vals (Pos_Idx)  := SV;
                           Set_F (Pos_Idx) := True;
                        else
                           for J in 1 .. List_Length (AR.L1) loop
                              declare
                                 Sel   : constant Node_Id := List_Item (AR.L1, J);
                                 Sel_N : Name_Id := Nil_Name_Id;
                                 Found : Boolean := False;
                              begin
                                 if Node_Valid (Sel) then
                                    Sel_N := Get_Node (Sel).Name;
                                 end if;
                                 for K in 1 .. Num_D loop
                                    if Same_Name
                                      (Get_Node (Node_Vecs.Element (D_Names, K)).Name, Sel_N)
                                    then
                                       Vals (K)  := SV;
                                       Set_F (K) := True;
                                       Found     := True;
                                       exit;
                                    end if;
                                 end loop;
                                 if not Found then
                                    All_Ok := False;
                                    return;
                                 end if;
                              end;
                           end loop;
                        end if;
                     end;
                  end;
               end loop;
            end Extract_Disc_Vals;

            V1, V2   : SV_Arr;
            F1, F2   : Bool_Arr;
            Ok1, Ok2 : Boolean;
         begin
            Extract_Disc_Vals (C1, V1, F1, Ok1);
            Extract_Disc_Vals (C2, V2, F2, Ok2);
            if not (Ok1 and then Ok2) then
               return False;
            end if;
            for K in 1 .. Num_D loop
               if not (F1 (K) and then F2 (K))
                 or else not Static_Vals_Equal (V1 (K), V2 (K))
               then
                  return False;
               end if;
            end loop;
            return True;
         end;
      else
         -- Fallback positional comparison if discriminant names unavailable
         declare
            L1 : constant List_Slice := Get_Node (C1).L1;
            L2 : constant List_Slice := Get_Node (C2).L1;
         begin
            if List_Length (L1) = 0 or else List_Length (L1) /= List_Length (L2) then
               return False;
            end if;
            for I in 1 .. List_Length (L1) loop
               declare
                  A1 : constant Node_Id := List_Item (L1, I);
                  A2 : constant Node_Id := List_Item (L2, I);
                  E1 : Node_Id := A1;
                  E2 : Node_Id := A2;
               begin
                  if Get_Node (A1).Elem_Kind = An_Association then
                     E1 := Get_Node (A1).C2;
                  end if;
                  if Get_Node (A2).Elem_Kind = An_Association then
                     E2 := Get_Node (A2).C2;
                  end if;
                  if not (Node_Valid (E1) and then Node_Valid (E2)
                          and then Has_Sem (E1) and then Has_Sem (E2))
                  then
                     return False;
                  end if;
                  declare
                     I1 : constant Sem_Info_Rec := Get_Sem (S, E1);
                     I2 : constant Sem_Info_Rec := Get_Sem (S, E2);
                  begin
                     if not (I1.Has_Static_Val and then I2.Has_Static_Val)
                       or else not Static_Vals_Equal (I1.Static_Val, I2.Static_Val)
                     then
                        return False;
                     end if;
                  end;
               end;
            end loop;
            return True;
         end;
      end if;
   end Discriminant_Constraints_Statically_Match;

   function Discriminant_Constraints_Statically_Match_Eval
     (S        : Sem_Context;
      Rec_Type : Node_Id;
      C1, C2   : Node_Id) return Boolean
   is
      procedure Ensure_Constraint_Evaluated (Constr : Node_Id) is
         CL : List_Slice;
      begin
         if not Node_Valid (Constr) then
            return;
         end if;
         CL := Get_Node (Constr).L1;
         for I in 1 .. List_Length (CL) loop
            declare
               A_Id  : constant Node_Id  := List_Item (CL, I);
               AR    : constant Node_Rec := Get_Node (A_Id);
               Val_N : Node_Id := A_Id;
            begin
               if AR.Elem_Kind = An_Association then
                  Val_N := AR.C2;
               end if;
               if Node_Valid (Val_N)
                 and then not (Has_Sem (Val_N) and then Get_Sem (S, Val_N).Has_Static_Val)
               then
                  declare
                     Ign : constant Static_Val := A95_Sem.Exprs.Eval_Static (S, Val_N);
                     pragma Unreferenced (Ign);
                  begin
                     null;
                  end;
               end if;
            end;
         end loop;
      end Ensure_Constraint_Evaluated;
   begin
      if not Node_Valid (C1) or else not Node_Valid (C2) then
         return False;
      end if;
      if Get_Node (C1).Constraint_Kind /= A_Discriminant_Constraint
        or else Get_Node (C2).Constraint_Kind /= A_Discriminant_Constraint
      then
         return False;
      end if;
      Ensure_Constraint_Evaluated (C1);
      Ensure_Constraint_Evaluated (C2);
      return Discriminant_Constraints_Statically_Match (S, Rec_Type, C1, C2);
   end Discriminant_Constraints_Statically_Match_Eval;

   function Subtypes_Statically_Match
     (S      : Sem_Context;
      T1, T2 : Node_Id) return Boolean
   is
      S1 : constant Node_Id := Unwind_Unconstrained_Subtypes (T1);
      S2 : constant Node_Id := Unwind_Unconstrained_Subtypes (T2);
   begin
      if not Node_Valid (S1) or else not Node_Valid (S2) then
         return False;
      end if;
      if S1 = S2 then
         return True;
      end if;

      --  Class-wide status must agree
      if Is_Class_Wide (S1) /= Is_Class_Wide (S2) then
         return False;
      end if;
      if Is_Class_Wide (S1) then
         return Full_Type_Decl (Specific_Type_Of (S1)) =
           Full_Type_Decl (Specific_Type_Of (S2));
      end if;

      --  Underlying type must be identical
      declare
         F1 : constant Node_Id := Full_Type_Decl (S1);
         F2 : constant Node_Id := Full_Type_Decl (S2);
      begin
         if not Node_Valid (F1) or else F1 /= F2 then
            return False;
         end if;
      end;

      --  Private view and its own full view statically match
      if Base_Type_Decl (S1) = S1 and then Base_Type_Decl (S2) = S2 then
         return True;
      end if;

      --  Static scalar subtypes (RM 4.9.1(1-2))
      if Is_Scalar (S1) then
         if Has_Sem (S1) and then Has_Sem (S2) then
            declare
               I1 : constant Sem_Info_Rec := Get_Sem (S, S1);
               I2 : constant Sem_Info_Rec := Get_Sem (S, S2);
            begin
               if I1.Has_Static_Lo and then I1.Has_Static_Hi
                 and then I2.Has_Static_Lo and then I2.Has_Static_Hi
               then
                  --  Check digits/delta accuracy if real
                  if I1.Digits_Val /= I2.Digits_Val then
                     return False;
                  end if;
                  if I1.Has_Delta /= I2.Has_Delta
                    or else (I1.Has_Delta and then I1.Delta_Val /= I2.Delta_Val)
                  then
                     return False;
                  end if;
                  if Is_Null_Static_Range (I1.Static_Lo, I1.Static_Hi)
                    and then Is_Null_Static_Range (I2.Static_Lo, I2.Static_Hi)
                  then
                     return True;
                  end if;
                  return Static_Vals_Equal (I1.Static_Lo, I2.Static_Lo)
                    and then Static_Vals_Equal (I1.Static_Hi, I2.Static_Hi);
               end if;
            end;
         end if;
         return False;
      end if;

      --  Non-scalar constrained subtypes: check index constraints if both static
      if Is_Array (S1) then
         declare
            R1 : constant Node_Rec := Get_Node (S1);
            R2 : constant Node_Rec := Get_Node (S2);
            C1 : Node_Id := Nil_Node_Id;
            C2 : Node_Id := Nil_Node_Id;
         begin
            if R1.Decl_Kind = A_Subtype_Declaration and then Node_Valid (R1.C2) then
               C1 := Get_Node (R1.C2).C2;
            end if;
            if R2.Decl_Kind = A_Subtype_Declaration and then Node_Valid (R2.C2) then
               C2 := Get_Node (R2.C2).C2;
            end if;
            if not Node_Valid (C1) and then not Node_Valid (C2) then
               return True;
            end if;
            if Node_Valid (C1) and then Node_Valid (C2)
              and then Get_Node (C1).Constraint_Kind = An_Index_Constraint
              and then Get_Node (C2).Constraint_Kind = An_Index_Constraint
            then
               declare
                  L1 : constant List_Slice := Get_Node (C1).L1;
                  L2 : constant List_Slice := Get_Node (C2).L1;
               begin
                  if List_Length (L1) /= List_Length (L2) then
                     return False;
                  end if;
                  for D in 1 .. List_Length (L1) loop
                     declare
                        D1 : constant Node_Id := List_Item (L1, D);
                        D2 : constant Node_Id := List_Item (L2, D);
                     begin
                        if not (Has_Sem (D1) and then Has_Sem (D2)) then
                           return False;
                        end if;
                        declare
                           I1 : constant Sem_Info_Rec := Get_Sem (S, D1);
                           I2 : constant Sem_Info_Rec := Get_Sem (S, D2);
                        begin
                           if not (I1.Has_Static_Lo and then I1.Has_Static_Hi
                                   and then I2.Has_Static_Lo
                                   and then I2.Has_Static_Hi)
                           then
                              return False;
                           end if;
                           if Is_Null_Static_Range (I1.Static_Lo, I1.Static_Hi)
                             and then Is_Null_Static_Range (I2.Static_Lo, I2.Static_Hi)
                           then
                              null;
                           elsif not (Static_Vals_Equal (I1.Static_Lo, I2.Static_Lo)
                                      and then Static_Vals_Equal
                                        (I1.Static_Hi, I2.Static_Hi))
                           then
                              return False;
                           end if;
                        end;
                     end;
                  end loop;
                  return True;
               end;
            end if;
         end;
      end if;

      --  RM 4.9.1(2): Non-scalar constrained subtypes with static discriminant constraints
      declare
         R1 : constant Node_Rec := Get_Node (S1);
         R2 : constant Node_Rec := Get_Node (S2);
         C1 : Node_Id := Nil_Node_Id;
         C2 : Node_Id := Nil_Node_Id;
      begin
         if R1.Decl_Kind = A_Subtype_Declaration
           and then Node_Valid (R1.C2)
           and then Get_Node (R1.C2).Def_Kind = A_Subtype_Indication
         then
            C1 := Get_Node (R1.C2).C2;
         end if;
         if R2.Decl_Kind = A_Subtype_Declaration
           and then Node_Valid (R2.C2)
           and then Get_Node (R2.C2).Def_Kind = A_Subtype_Indication
         then
            C2 := Get_Node (R2.C2).C2;
         end if;

         if Node_Valid (C1) and then Node_Valid (C2)
           and then Get_Node (C1).Constraint_Kind = A_Discriminant_Constraint
           and then Get_Node (C2).Constraint_Kind = A_Discriminant_Constraint
         then
            return Discriminant_Constraints_Statically_Match (S, S1, C1, C2);
         end if;
      end;

      --  Both unconstrained of the same base type
      if not Has_Composite_Constraint_In_Chain (S1)
        and then not Has_Composite_Constraint_In_Chain (S2)
      then
         return True;
      end if;

      return False;
   end Subtypes_Statically_Match;

   -- Parameter profile extraction for Profiles_Conform (RM 6.3.1)
   type Flat_Param is record
      Name         : Name_Id    := Nil_Name_Id;
      Mode         : Mode_Kinds := An_In_Mode;
      Is_Access    : Boolean    := False;
      Param_Type   : Node_Id    := Nil_Node_Id;
      Has_Default  : Boolean    := False;
      Default_Expr : Node_Id    := Nil_Node_Id;
   end record;

   package Flat_Param_Vecs is new A95_Containers.Vectors (Positive, Flat_Param);

   function Normalize_Mode (M : Mode_Kinds) return Mode_Kinds is
   begin
      if M = A_Default_In_Mode or else M = Not_A_Mode then
         return An_In_Mode;
      end if;
      return M;
   end Normalize_Mode;

   procedure Extract_Profile
     (Node       : Node_Id;
      Valid      : out Boolean;
      Is_Func    : out Boolean;
      Params     : out Flat_Param_Vecs.Vector;
      Ret_Type   : out Node_Id)
   is
      Rec        : Node_Rec;
      Param_List : List_Slice := Empty_Slice;
      Ret_Mark   : Node_Id := Nil_Node_Id;
   begin
      Valid    := False;
      Is_Func  := False;
      Ret_Type := Nil_Node_Id;
      Flat_Param_Vecs.Clear (Params);

      if not Node_Valid (Node) then
         return;
      end if;
      Rec := Get_Node (Node);

      if Rec.Elem_Kind = A_Declaration then
         case Rec.Decl_Kind is
            when A_Procedure_Declaration |
                 A_Procedure_Body_Declaration |
                 A_Procedure_Body_Stub |
                 A_Procedure_Renaming_Declaration |
                 A_Generic_Procedure_Declaration |
                 A_Formal_Procedure_Declaration |
                 An_Entry_Declaration |
                 An_Entry_Body_Declaration =>
               Valid      := True;
               Is_Func    := False;
               Param_List := Rec.L2;

            when A_Function_Declaration |
                 A_Function_Body_Declaration |
                 A_Function_Body_Stub |
                 A_Function_Renaming_Declaration |
                 A_Generic_Function_Declaration |
                 A_Formal_Function_Declaration =>
               Valid      := True;
               Is_Func    := True;
               Param_List := Rec.L2;
               Ret_Mark   := Rec.C1;

            when A_Procedure_Instantiation | A_Function_Instantiation =>
               if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Node then
                  Extract_Profile (Rec.Sem_Decl, Valid, Is_Func, Params, Ret_Type);
               elsif Node_Valid (Rec.Sem_Extra) and then Rec.Sem_Extra /= Node then
                  Extract_Profile (Rec.Sem_Extra, Valid, Is_Func, Params, Ret_Type);
               end if;
               return;

            when An_Ordinary_Type_Declaration |
                 A_Formal_Type_Declaration |
                 A_Subtype_Declaration =>
               declare
                  FT : constant Node_Id := Full_Type_Decl (Node);
                  VD : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (FT) then
                     VD := Get_Node (FT).C2;
                  end if;
                  if Node_Valid (VD) and then Get_Node (VD).Elem_Kind = A_Definition then
                     Extract_Profile (VD, Valid, Is_Func, Params, Ret_Type);
                  end if;
                  return;
               end;

            when others =>
               return;
         end case;
      elsif Rec.Elem_Kind = A_Definition
        and then ((Rec.Def_Kind = A_Type_Definition
                   and then Rec.Type_Kind = An_Access_Type_Definition)
                  or else (Rec.Def_Kind = A_Formal_Type_Definition
                           and then Rec.Formal_Type_Kind =
                             A_Formal_Access_Type_Definition))
        and then Rec.Access_Type_Kind in Access_To_Subprogram_Definition
      then
         Valid      := True;
         Is_Func    := (Rec.Access_Type_Kind = An_Access_To_Function or else Rec.Access_Type_Kind = An_Access_To_Protected_Function);
         Param_List := Rec.L1;
         Ret_Mark   := Rec.C3;
      elsif Rec.Elem_Kind = A_Statement
        and then Rec.Stmt_Kind = An_Accept_Statement
      then
         Valid      := True;
         Is_Func    := False;
         Param_List := Rec.L1;
      else
         return;
      end if;

      --  Flatten parameter specifications (A, B : T -> two entries)
      for I in 1 .. List_Length (Param_List) loop
         declare
            P_Node : constant Node_Id := List_Item (Param_List, I);
         begin
            if Node_Valid (P_Node) then
               declare
                  PR     : constant Node_Rec := Get_Node (P_Node);
                  Is_Acc : constant Boolean :=
                    PR.Trait_Kind = An_Access_Definition_Trait;
                  PT     : Node_Id := Nil_Node_Id;
                  N_Cnt  : constant Natural := List_Length (PR.L1);
               begin
                  if Is_Acc then
                     if Node_Valid (PR.C1) then
                        PT := Resolve_Type_Node (PR.C1);
                     end if;
                     if not Node_Valid (PT) and then Node_Valid (PR.Sem_Type) then
                        if Is_Access_To_Object (PR.Sem_Type) then
                           PT := Designated_Type (PR.Sem_Type);
                        else
                           PT := Resolve_Type_Node (PR.Sem_Type);
                        end if;
                     end if;
                  else
                     if Node_Valid (PR.Sem_Type) then
                        PT := Resolve_Type_Node (PR.Sem_Type);
                     end if;
                     if not Node_Valid (PT) and then Node_Valid (PR.C1) then
                        PT := Resolve_Type_Node (PR.C1);
                     end if;
                  end if;

                  if N_Cnt = 0 then
                     Flat_Param_Vecs.Append (Params, (Name         => PR.Name,
                         Mode         => Normalize_Mode (PR.Mode_Kind),
                         Is_Access    => Is_Acc,
                         Param_Type   => PT,
                         Has_Default  => Node_Valid (PR.C2),
                         Default_Expr => PR.C2));
                  else
                     for J in 1 .. N_Cnt loop
                        declare
                           DN : constant Node_Id := List_Item (PR.L1, J);
                        begin
                           Flat_Param_Vecs.Append (Params, (Name         => Get_Node (DN).Name,
                               Mode         => Normalize_Mode (PR.Mode_Kind),
                               Is_Access    => Is_Acc,
                               Param_Type   => PT,
                               Has_Default  => Node_Valid (PR.C2),
                               Default_Expr => PR.C2));
                        end;
                     end loop;
                  end if;
               end;
            end if;
         end;
      end loop;

      if Is_Func then
         if Node_Valid (Rec.Sem_Type) then
            Ret_Type := Resolve_Type_Node (Rec.Sem_Type);
         end if;
         if not Node_Valid (Ret_Type) and then Node_Valid (Ret_Mark) then
            Ret_Type := Resolve_Type_Node (Ret_Mark);
         end if;
      end if;
   end Extract_Profile;

   function Same_Type_For_Conf (T1, T2 : Node_Id) return Boolean is
   begin
      if not Node_Valid (T1) or else not Node_Valid (T2) then
         return False;
      end if;
      if Is_Class_Wide (T1) /= Is_Class_Wide (T2) then
         return False;
      end if;
      return Full_Type_Decl (Specific_Type_Of (T1)) =
        Full_Type_Decl (Specific_Type_Of (T2));
   end Same_Type_For_Conf;

   -- RM 6.3.1(19-24): Full conformance of default expressions
   function Exprs_Fully_Conform
     (E1, E2 : Node_Id;
      Depth  : Natural := 0) return Boolean
   is
      R1, R2 : Node_Rec;

      function Lists_Conform (L1, L2 : List_Slice) return Boolean is
      begin
         if List_Length (L1) /= List_Length (L2) then
            return False;
         end if;
         for I in 1 .. List_Length (L1) loop
            if not Exprs_Fully_Conform
              (List_Item (L1, I), List_Item (L2, I), Depth + 1)
            then
               return False;
            end if;
         end loop;
         return True;
      end Lists_Conform;

      function Resolved_Entity (R : Node_Rec) return Node_Id is
         Def : constant Node_Id := R.Sem_Def;
         D   : constant Node_Id := R.Sem_Decl;
      begin
         if Node_Valid (Def) then
            -- Normalize completed deferred constant full view -> deferred defining name (RM 6.3.1, 7.4)
            declare
               Def_Decl : constant Node_Id := Decl_Of_Def_Name (Def);
            begin
               if Node_Valid (Def_Decl)
                 and then Get_Node (Def_Decl).Decl_Kind = A_Constant_Declaration
                 and then Node_Valid (Get_Node (Def).Sem_Extra)
                 and then Get_Node (Decl_Of_Def_Name (Get_Node (Def).Sem_Extra)).Decl_Kind =
                   A_Deferred_Constant_Declaration
               then
                  return Get_Node (Def).Sem_Extra;
               end if;
            end;
            return Def;
         elsif Node_Valid (D) then
            return D;
         end if;
         return Nil_Node_Id;
      end Resolved_Entity;

      -- True for direct names and expanded names (prefix denotes a scope/package/enclosing
      -- declarative region, NOT an object — RM 6.3.1(21-22)).
      function Is_Direct_Or_Expanded_Name (R : Node_Rec) return Boolean is
      begin
         if R.Elem_Kind /= An_Expression then
            return False;
         end if;
         if (R.Expr_Kind = An_Identifier or else R.Expr_Kind = An_Enumeration_Literal or else R.Expr_Kind = An_Operator_Symbol or else R.Expr_Kind = A_Character_Literal)
         then
            return True;
         end if;
         if R.Expr_Kind = A_Selected_Component and then Node_Valid (R.C1) then
            declare
               PR : constant Node_Rec := Get_Node (R.C1);
               PD : Node_Id := PR.Sem_Decl;
            begin
               if not Node_Valid (PD) and then Node_Valid (PR.Sem_Def) then
                  PD := Decl_Of_Def_Name (PR.Sem_Def);
                  if not Node_Valid (PD) then
                     PD := Get_Node (PR.Sem_Def).Parent;
                  end if;
               end if;
               if Node_Valid (PD) then
                  declare
                     PDR : constant Node_Rec := Get_Node (PD);
                  begin
                     if PDR.Elem_Kind = A_Statement then
                        return True;
                     elsif PDR.Elem_Kind = A_Declaration then
                        return (PDR.Decl_Kind = A_Package_Declaration or else PDR.Decl_Kind = A_Package_Body_Declaration or else PDR.Decl_Kind = A_Package_Renaming_Declaration or else PDR.Decl_Kind = A_Package_Instantiation or else PDR.Decl_Kind = A_Formal_Package_Declaration or else PDR.Decl_Kind = A_Formal_Package_Declaration_With_Box or else PDR.Decl_Kind = A_Generic_Package_Declaration or else PDR.Decl_Kind = A_Generic_Package_Renaming_Declaration or else PDR.Decl_Kind = A_Procedure_Declaration or else PDR.Decl_Kind = A_Function_Declaration or else PDR.Decl_Kind = A_Procedure_Body_Declaration or else PDR.Decl_Kind = A_Function_Body_Declaration or else PDR.Decl_Kind = A_Generic_Procedure_Declaration or else PDR.Decl_Kind = A_Generic_Function_Declaration or else PDR.Decl_Kind = A_Task_Type_Declaration or else PDR.Decl_Kind = A_Task_Body_Declaration or else PDR.Decl_Kind = A_Protected_Type_Declaration or else PDR.Decl_Kind = A_Protected_Body_Declaration);
                     end if;
                  end;
               elsif not Node_Valid (PR.Sem_Type)
                 and then (not Node_Valid (R.Sem_Decl)
                           or else (Get_Node (R.Sem_Decl).Decl_Kind /= A_Component_Declaration and then Get_Node (R.Sem_Decl).Decl_Kind /= A_Discriminant_Specification))
               then
                  -- Expanded name whose prefix denotes an enclosing block/loop/subprogram
                  -- without a value type (RM 4.1.3(13), 6.3.1(21)).
                  return True;
               end if;
            end;
         end if;
         return False;
      end Is_Direct_Or_Expanded_Name;
   begin
      if Depth > 64 then
         return False;
      end if;
      if not Node_Valid (E1) and then not Node_Valid (E2) then
         return True;
      end if;
      if not Node_Valid (E1) or else not Node_Valid (E2) then
         return False;
      end if;
      if E1 = E2 then
         return True;
      end if;

      R1 := Get_Node (E1);
      R2 := Get_Node (E2);

      --  Direct name vs expanded name denoting the same declaration (RM 6.3.1(21))
      if Is_Direct_Or_Expanded_Name (R1)
        and then Is_Direct_Or_Expanded_Name (R2)
      then
         declare
            D1 : constant Node_Id := Resolved_Entity (R1);
            D2 : constant Node_Id := Resolved_Entity (R2);
         begin
            if Node_Valid (D1) and then Node_Valid (D2) then
               return D1 = D2;
            end if;
         end;
      end if;

      if R1.Elem_Kind /= R2.Elem_Kind then
         return False;
      end if;

      if R1.Elem_Kind = An_Expression then
         if R1.Expr_Kind /= R2.Expr_Kind then
            return False;
         end if;
         case R1.Expr_Kind is
            when An_Integer_Literal =>
               declare
                  V1, V2 : Big_Int;
                  Ok1, Ok2 : Boolean;
               begin
                  Parse_Ada_Int (Name_Text (R1.Name), V1, Ok1);
                  Parse_Ada_Int (Name_Text (R2.Name), V2, Ok2);
                  if Ok1 and then Ok2 then
                     return V1 = V2;
                  end if;
                  return Name_Text (R1.Name) = Name_Text (R2.Name);
               end;

            when A_Real_Literal =>
               declare
                  V1, V2 : Univ_Real;
                  Ok1, Ok2 : Boolean;
               begin
                  Parse_Ada_Real (Name_Text (R1.Name), V1, Ok1);
                  Parse_Ada_Real (Name_Text (R2.Name), V2, Ok2);
                  if Ok1 and then Ok2 then
                     return V1 = V2;
                  end if;
                  return Name_Text (R1.Name) = Name_Text (R2.Name);
               end;

            when A_String_Literal | A_Character_Literal =>
               return Name_Text (R1.Name) = Name_Text (R2.Name);

            when A_Null_Literal =>
               return True;

            when An_Identifier | An_Enumeration_Literal | An_Operator_Symbol =>
               return Same_Name (R1.Name, R2.Name);

            when A_Parenthesized_Expression |
                 An_Explicit_Dereference |
                 An_Allocation_From_Subtype |
                 An_Allocation_From_Qualified_Expression =>
               return Exprs_Fully_Conform (R1.C1, R2.C1, Depth + 1);

            when A_Selected_Component |
                 A_Slice |
                 An_And_Then_Short_Circuit |
                 An_Or_Else_Short_Circuit |
                 An_In_Range_Membership_Test |
                 A_Not_In_Range_Membership_Test |
                 An_In_Type_Membership_Test |
                 A_Not_In_Type_Membership_Test |
                 A_Type_Conversion |
                 A_Qualified_Expression =>
               return Exprs_Fully_Conform (R1.C1, R2.C1, Depth + 1)
                 and then Exprs_Fully_Conform (R1.C2, R2.C2, Depth + 1);

            when A_Function_Call |
                 An_Indexed_Component |
                 An_Attribute_Reference |
                 A_Record_Aggregate |
                 An_Extension_Aggregate |
                 A_Positional_Array_Aggregate |
                 A_Named_Array_Aggregate =>
               if R1.Expr_Kind = An_Attribute_Reference
                 and then R1.Attr_Kind /= R2.Attr_Kind
               then
                  return False;
               end if;
               return Exprs_Fully_Conform (R1.C1, R2.C1, Depth + 1)
                 and then Lists_Conform (R1.L1, R2.L1);

            when Not_An_Expression =>
               return False;
         end case;
      elsif R1.Elem_Kind = An_Association then
         if R1.Assoc_Kind /= R2.Assoc_Kind then
            return False;
         end if;
         return Exprs_Fully_Conform (R1.C1, R2.C1, Depth + 1)
           and then Exprs_Fully_Conform (R1.C2, R2.C2, Depth + 1)
           and then Lists_Conform (R1.L1, R2.L1);
      elsif R1.Elem_Kind = A_Definition then
         if R1.Def_Kind /= R2.Def_Kind then
            return False;
         end if;
         if R1.Def_Kind = An_Others_Choice then
            return True;
         end if;
         return Exprs_Fully_Conform (R1.C1, R2.C1, Depth + 1)
           and then Exprs_Fully_Conform (R1.C2, R2.C2, Depth + 1)
           and then Exprs_Fully_Conform (R1.C3, R2.C3, Depth + 1);
      end if;

      return False;
   end Exprs_Fully_Conform;

   function Profiles_Conform
     (S     : Sem_Context;
      Sub1  : Node_Id;
      Sub2  : Node_Id;
      Level : Conformance_Level) return Boolean
   is
      V1, V2     : Boolean;
      F1, F2     : Boolean;
      P1, P2     : Flat_Param_Vecs.Vector;
      Ret1, Ret2 : Node_Id;
   begin
      Extract_Profile (Sub1, V1, F1, P1, Ret1);
      Extract_Profile (Sub2, V2, F2, P2, Ret2);

      if not V1 or else not V2 then
         return False;
      end if;
      if F1 /= F2 then
         return False;
      end if;
      if Natural (Flat_Param_Vecs.Length (P1)) /= Natural (Flat_Param_Vecs.Length (P2)) then
         return False;
      end if;

      --  Check each formal parameter
      for I in 1 .. Natural (Flat_Param_Vecs.Length (P1)) loop
         declare
            A : constant Flat_Param := Flat_Param_Vecs.Element (P1, I);
            B : constant Flat_Param := Flat_Param_Vecs.Element (P2, I);
         begin
            --  Conf_Type: accessness and base type match
            if A.Is_Access /= B.Is_Access then
               return False;
            end if;
            if not Same_Type_For_Conf (A.Param_Type, B.Param_Type) then
               return False;
            end if;

            --  Conf_Mode: modes must match
            if Level >= Conf_Mode then
               if A.Mode /= B.Mode then
                  return False;
               end if;
            end if;

            --  Conf_Subtype: subtypes must statically match
            if Level >= Conf_Subtype then
               if not Subtypes_Statically_Match (S, A.Param_Type, B.Param_Type) then
                  return False;
               end if;
            end if;

            --  Conf_Full: parameter names and default expressions must conform
            if Level = Conf_Full then
               if not Same_Name (A.Name, B.Name) then
                  return False;
               end if;
               if A.Has_Default /= B.Has_Default then
                  return False;
               end if;
               if A.Has_Default
                 and then not Exprs_Fully_Conform (A.Default_Expr, B.Default_Expr)
               then
                  return False;
               end if;
            end if;
         end;
      end loop;

      --  Check function return profile
      if F1 then
         if not Same_Type_For_Conf (Ret1, Ret2) then
            return False;
         end if;
         if Level >= Conf_Subtype then
            if not Subtypes_Statically_Match (S, Ret1, Ret2) then
               return False;
            end if;
         end if;
      end if;

      --  RM 6.3.1(16): Subtype conformance (and full conformance) requires
      --  matching calling conventions. Skip when checking a body / stub /
      --  renaming-as-body header against its spec at Conf_Full (bodies inherit
      --  the spec's convention rather than declaring an independent one).
      if Level >= Conf_Subtype then
         declare
            Is_Body_Completion : constant Boolean :=
              Level = Conf_Full
              and then Node_Valid (Sub2)
              and then Get_Node (Sub2).Elem_Kind = A_Declaration
              and then (Get_Node (Sub2).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (Sub2).Decl_Kind = A_Function_Body_Declaration or else Get_Node (Sub2).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (Sub2).Decl_Kind = A_Function_Body_Stub or else Get_Node (Sub2).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Sub2).Decl_Kind = A_Function_Renaming_Declaration or else Get_Node (Sub2).Decl_Kind = An_Entry_Body_Declaration);
         begin
            if not Is_Body_Completion
              and then Entity_Convention (S, Sub1) /= Entity_Convention (S, Sub2)
            then
               return False;
            end if;
         end;
      end if;

      return True;
   end Profiles_Conform;

   function Attr_Profile_Conforms
     (S        : Sem_Context;
      Attr_K   : Asis.Attribute_Kinds;
      Pfx_T    : Node_Id;
      Is_Func  : Boolean;
      Params   : Profile_Param_Vecs.Vector;
      Ret_T    : Node_Id;
      Req_Conf : Conformance_Level := Conf_Subtype) return Boolean
   is
      Base_T : Node_Id;

      function Type_Conforms (Act_T, Exp_T : Node_Id) return Boolean is
      begin
         if not Node_Valid (Act_T) or else not Node_Valid (Exp_T) then
            return False;
         end if;
         if not Same_Type_For_Conf (Act_T, Exp_T) then
            return False;
         end if;
         if Req_Conf >= Conf_Subtype then
            return Subtypes_Statically_Match (S, Act_T, Exp_T);
         end if;
         return True;
      end Type_Conforms;

      function Is_In_Mode (M : Mode_Kinds) return Boolean is
      begin
         return M = A_Default_In_Mode or else M = An_In_Mode or else M = Not_A_Mode;
      end Is_In_Mode;
   begin
      if not Node_Valid (Pfx_T) then
         return False;
      end if;
      Base_T := Base_Type_Decl (Pfx_T);

      case Attr_K is
         when A_Succ_Attribute | A_Pred_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Floor_Attribute | A_Ceiling_Attribute | A_Rounding_Attribute |
              A_Truncation_Attribute | An_Unbiased_Rounding_Attribute |
              A_Machine_Attribute | A_Model_Attribute | A_Fraction_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Min_Attribute | A_Max_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 2
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access and then not Profile_Param_Vecs.Element (Params, 2).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode) and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 2).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 2).Param_Type, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when An_Adjacent_Attribute | A_Copy_Sign_Attribute | A_Remainder_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 2
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access and then not Profile_Param_Vecs.Element (Params, 2).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode) and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 2).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 2).Param_Type, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when An_Exponent_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Node_Valid (Ret_T) and then Is_Integer (Ret_T);

         when A_Compose_Attribute | A_Scaling_Attribute | A_Leading_Part_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 2
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access and then not Profile_Param_Vecs.Element (Params, 2).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode) and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 2).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Node_Valid (Profile_Param_Vecs.Element (Params, 2).Param_Type)
              and then Is_Integer (Profile_Param_Vecs.Element (Params, 2).Param_Type)
              and then Type_Conforms (Ret_T, Base_T);

         when An_Image_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Type_Conforms (Ret_T, S.Std.String_Decl);

         when A_Wide_Image_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Type_Conforms (Ret_T, S.Std.Wide_String_Decl);

         when A_Value_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, S.Std.String_Decl)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Wide_Value_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, S.Std.Wide_String_Decl)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Pos_Attribute =>
            return Is_Func and then Is_Discrete (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 1).Param_Type, Base_T)
              and then Node_Valid (Ret_T) and then Is_Integer (Ret_T);

         when A_Val_Attribute =>
            return Is_Func and then Is_Discrete (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Node_Valid (Profile_Param_Vecs.Element (Params, 1).Param_Type)
              and then Is_Integer (Profile_Param_Vecs.Element (Params, 1).Param_Type)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Round_Attribute =>
            return Is_Func and then Is_Fixed_Point (Pfx_T)
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then not Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 1).Mode)
              and then Node_Valid (Profile_Param_Vecs.Element (Params, 1).Param_Type)
              and then Is_Real (Profile_Param_Vecs.Element (Params, 1).Param_Type)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Read_Attribute =>
            return not Is_Func
              and then Natural (Profile_Param_Vecs.Length (Params)) = 2
              and then Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then not Profile_Param_Vecs.Element (Params, 2).Is_Access
              and then Profile_Param_Vecs.Element (Params, 2).Mode = An_Out_Mode
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 2).Param_Type, Pfx_T);

         when A_Write_Attribute | An_Output_Attribute =>
            return not Is_Func
              and then Natural (Profile_Param_Vecs.Length (Params)) = 2
              and then Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then not Profile_Param_Vecs.Element (Params, 2).Is_Access
              and then Is_In_Mode (Profile_Param_Vecs.Element (Params, 2).Mode)
              and then Type_Conforms (Profile_Param_Vecs.Element (Params, 2).Param_Type, Pfx_T);

         when An_Input_Attribute =>
            return Is_Func
              and then Natural (Profile_Param_Vecs.Length (Params)) = 1
              and then Profile_Param_Vecs.Element (Params, 1).Is_Access
              and then Type_Conforms (Ret_T, Pfx_T);

         when others =>
            return False;
      end case;
   end Attr_Profile_Conforms;

   -- =========================================================================
   -- Tagged Primitive Operations (RM 3.9.2 - 3.9.3)
   -- =========================================================================

   function Make_Type_Ref_Expr
     (Unit     : Unit_Id;
      Span     : Source_Span;
      Type_D   : Node_Id;
      Par_Node : Node_Id) return Node_Id
   is
      N   : constant Node_Id := New_Node (Unit, An_Expression, Span);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Expr_Kind           := An_Identifier;
      Rec.Name                := Simple_Name (Type_D);
      Rec.Parent              := Par_Node;
      Rec.Sem_Decl            := Type_D;
      Rec.Sem_Def             := First_Def_Name (Type_D);
      Rec.Sem_Type            := Type_D;
      Rec.Is_Part_Of_Implicit := True;
      Set_Node (N, Rec);
      return N;
   end Make_Type_Ref_Expr;

   function Is_Non_Null_Extension (Derived_T : Node_Id) return Boolean is
      Full : constant Node_Id := Full_Type_Decl (Derived_T);
      Def  : Node_Id;
      DR   : Node_Rec;
   begin
      if not Node_Valid (Full) then
         return False;
      end if;
      --  An uncompleted private extension is treated conservatively
      if Get_Node (Full).Decl_Kind = A_Private_Extension_Declaration then
         return True;
      end if;
      Def := Get_Node (Full).C2;
      if not Node_Valid (Def) then
         return False;
      end if;
      DR := Get_Node (Def);
      if DR.Def_Kind = A_Type_Definition
        and then DR.Type_Kind = A_Derived_Record_Extension_Definition
      then
         declare
            Rec_Part : constant Node_Id := DR.C2;
         begin
            if not Node_Valid (Rec_Part) then
               return False;
            end if;
            declare
               RR : constant Node_Rec := Get_Node (Rec_Part);
            begin
               if RR.Def_Kind = A_Null_Record_Definition then
                  return False;
               elsif RR.Def_Kind = A_Record_Definition then
                  for I in 1 .. List_Length (RR.L1) loop
                     declare
                        Item : constant Node_Id := List_Item (RR.L1, I);
                     begin
                        if Node_Valid (Item)
                          and then Get_Node (Item).Elem_Kind /= A_Pragma
                          and then not (Get_Node (Item).Elem_Kind = A_Definition
                                        and then Get_Node (Item).Def_Kind =
                                          A_Null_Component)
                        then
                           return True;
                        end if;
                     end;
                  end loop;
                  return False;
               end if;
            end;
         end;
      end if;
      return False;
   end Is_Non_Null_Extension;

   procedure Sync_Tagged_Sem_Info
     (S    : Sem_Context;
      T    : Node_Id;
      Info : Sem_Info_Rec)
   is
      Partner : constant Node_Id := Partner_View (T);
   begin
      Put_Sem (S, T, Info);
      if Node_Valid (Partner) and then Partner /= T then
         declare
            P_Info : Sem_Info_Rec := Get_Sem (S, Partner);
         begin
            P_Info.Parent_Tagged := Info.Parent_Tagged;
            P_Info.Tag_Depth     := Info.Tag_Depth;
            Node_Vecs.Copy_Vector (P_Info.Primitives, Info.Primitives);
            P_Info.Is_Controlled := Info.Is_Controlled;
            P_Info.Is_Lim_Ctrl   := Info.Is_Lim_Ctrl;
            Put_Sem (S, Partner, P_Info);
         end;
      end if;
   end Sync_Tagged_Sem_Info;

   -- RM 7.3.1(3-5), 10.1.1(12): Visibility helpers for inherited primitive operations
   function Unit_Is_Descendant_Of (Child_U, Anc_U : Unit_Id) return Boolean is
   begin
      if not Unit_Valid (Child_U) or else not Unit_Valid (Anc_U) then
         return False;
      end if;
      return Child_U = Anc_U
        or else A95_Sem.Scopes.Is_Descendant_Unit (Child_U, Anc_U);
   end Unit_Is_Descendant_Of;

   function Map_Contains_Def (M : Name_Nodes_Maps.Map; Def : Node_Id) return Boolean is
      Key : Name_Id;
      Pos : Name_Nodes_Maps.Cursor;
   begin
      if not Node_Valid (Def) then
         return False;
      end if;
      declare
         Nm : constant Name_Id := Get_Node (Def).Name;
      begin
         if Nm = Nil_Name_Id then
            return False;
         end if;
         Key := Intern_Lower (Name_Text (Nm));
      end;
      Pos := Name_Nodes_Maps.Find (M, Key);
      if not Name_Nodes_Maps.Has_Element (Pos) then
         return False;
      end if;
      declare
         PVec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
      begin
         for I in Node_Vecs.First_Index (PVec) .. Node_Vecs.Last_Index (PVec) loop
            if Node_Vecs.Element (PVec, I) = Def then
               return True;
            end if;
         end loop;
      end;
      return False;
   end Map_Contains_Def;

   procedure Op_Visibility_In_Owner
     (S              : Sem_Context;
      Op             : Node_Id;
      Is_Vis_Public  : out Boolean;
      Is_Vis_Private : out Boolean;
      Owner_Pkg      : out Node_Id)
   is
      Op_Def : Node_Id;
   begin
      Is_Vis_Public  := True;
      Is_Vis_Private := False;
      Owner_Pkg      := Nil_Node_Id;
      if not Node_Valid (Op) then
         return;
      end if;
      declare
         ORec : constant Node_Rec := Get_Node (Op);
         Pkg  : Node_Id := ORec.Parent;
      begin
         --  Inherited ops stored in Def_Rec.L4 have Parent = Type_Def -> Type_Decl -> Pkg;
         --  unwrap to the enclosing package declaration (RM 7.3.1(3-5), c392d01, c392d02).
         if Node_Valid (Pkg) and then Get_Node (Pkg).Elem_Kind = A_Definition then
            Pkg := Get_Node (Pkg).Parent;
         end if;
         if Node_Valid (Pkg)
           and then Get_Node (Pkg).Elem_Kind = A_Declaration
           and then (Get_Node (Pkg).Decl_Kind = An_Ordinary_Type_Declaration or else Get_Node (Pkg).Decl_Kind = A_Private_Extension_Declaration or else Get_Node (Pkg).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Pkg).Decl_Kind = A_Formal_Type_Declaration)
         then
            Pkg := Get_Node (Pkg).Parent;
         end if;
         if ORec.Is_Predefined
           or else not Node_Valid (Pkg)
           or else Pkg = S.Std.Std_Pkg
           or else (Get_Node (Pkg).Decl_Kind /= A_Package_Declaration and then Get_Node (Pkg).Decl_Kind /= A_Generic_Package_Declaration and then Get_Node (Pkg).Decl_Kind /= A_Package_Instantiation)
         then
            return;
         end if;
         Owner_Pkg      := Pkg;
         Op_Def         := First_Def_Name (Op);
         Is_Vis_Public  := False;
         Is_Vis_Private := False;

         if Owner_Sym_Maps.Contains (S.Vis_Syms, Pkg)
           and then Map_Contains_Def (Owner_Sym_Maps.Element (S.Vis_Syms, Pkg), Op_Def)
         then
            Is_Vis_Public := True;
         end if;
         if Owner_Sym_Maps.Contains (S.Priv_Syms, Pkg)
           and then Map_Contains_Def (Owner_Sym_Maps.Element (S.Priv_Syms, Pkg), Op_Def)
         then
            Is_Vis_Private := True;
         end if;
         for SI in Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
            declare
               Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
            begin
               if Sc.Owner_Node = Pkg then
                  if (Sc.Kind = SK_Package_Vis or else Sc.Kind = SK_Generic)
                    and then Map_Contains_Def (Sc.Decls, Op_Def)
                  then
                     Is_Vis_Public := True;
                  elsif Sc.Kind = SK_Package_Priv
                    and then Map_Contains_Def (Sc.Decls, Op_Def)
                  then
                     Is_Vis_Private := True;
                  end if;
               end if;
            end;
         end loop;
      end;
   end Op_Visibility_In_Owner;

   function Op_Visible_Now (S : Sem_Context; Op : Node_Id) return Boolean is
      Is_Pub  : Boolean;
      Is_Priv : Boolean;
      Pkg     : Node_Id;
   begin
      Op_Visibility_In_Owner (S, Op, Is_Pub, Is_Priv, Pkg);
      if Is_Pub then
         return True;
      end if;
      if Is_Priv and then Node_Valid (Pkg) then
         return A95_Sem.Scopes.Can_See_Private_Part (S, Pkg);
      end if;
      return False;
   end Op_Visible_Now;

   -- True if Op is visible now OR will become visible in D_Base's enclosing package private part
   function Op_Visible_In_Region (S : Sem_Context; Op, D_Base : Node_Id) return Boolean is
      Is_Pub  : Boolean;
      Is_Priv : Boolean;
      Op_Pkg  : Node_Id;
   begin
      Op_Visibility_In_Owner (S, Op, Is_Pub, Is_Priv, Op_Pkg);
      if Is_Pub then
         return True;
      end if;
      if Is_Priv and then Node_Valid (Op_Pkg) then
         if A95_Sem.Scopes.Can_See_Private_Part (S, Op_Pkg) then
            return True;
         end if;
         if Node_Valid (D_Base) then
            declare
               D_Pkg : constant Node_Id := Get_Node (D_Base).Parent;
            begin
               if Node_Valid (D_Pkg) then
                  if D_Pkg = Op_Pkg then
                     return True;
                  end if;
                  if Unit_Valid (Get_Node (D_Pkg).Unit)
                    and then Unit_Valid (Get_Node (Op_Pkg).Unit)
                    and then Unit_Is_Descendant_Of (Get_Node (D_Pkg).Unit, Get_Node (Op_Pkg).Unit)
                  then
                     return True;
                  end if;
               end if;
            end;
         end if;
      end if;
      return False;
   end Op_Visible_In_Region;

   procedure Inherit_Primitives
     (S         : Sem_Context;
      Derived_T : Node_Id;
      Parent_T  : Node_Id)
   is
      D_Base : constant Node_Id := Base_Type_Decl (Derived_T);
      P_Base : constant Node_Id := Base_Type_Decl (Parent_T);
      P_Full : constant Node_Id := Full_Type_Decl (P_Base);
      P_Info : Sem_Info_Rec;
      D_Info : Sem_Info_Rec;
      DR     : Node_Rec;
      Parent_Ops   : Node_Vecs.Vector;
      Inh_V        : Node_Vecs.Vector;
      Inh_Lits     : Node_Vecs.Vector;
      Non_Null_Ext : Boolean;
      Is_Tag_Der   : Boolean;

      function Op_Has_Type (Op_Decl : Node_Id; Target_B, Target_F : Node_Id) return Boolean is
         Eff_Op : Node_Id := Op_Decl;
         ORec   : Node_Rec;
         function Match_T (T : Node_Id) return Boolean is
            RT : Node_Id;
         begin
            if not Node_Valid (T) or else Is_Class_Wide (T) then
               return False;
            end if;
            RT := Resolve_Type_Node (T);
            if not Node_Valid (RT) or else Is_Class_Wide (RT) then
               return False;
            end if;
            return Base_Type_Decl (RT) = Target_B
              or else Full_Type_Decl (RT) = Target_F;
         end Match_T;
      begin
         if (Get_Node (Eff_Op).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Eff_Op).Decl_Kind = A_Function_Instantiation)
           and then Node_Valid (Get_Node (Eff_Op).Sem_Decl)
         then
            Eff_Op := Get_Node (Eff_Op).Sem_Decl;
         end if;
         ORec := Get_Node (Eff_Op);
         if (ORec.Decl_Kind = A_Function_Declaration or else ORec.Decl_Kind = A_Function_Renaming_Declaration)
         then
            if Match_T (ORec.Sem_Type) or else Match_T (ORec.C1) then
               return True;
            end if;
         end if;
         for J in 1 .. List_Length (ORec.L2) loop
            declare
               P : constant Node_Id := List_Item (ORec.L2, J);
            begin
               if Node_Valid (P) then
                  if Match_T (Get_Node (P).Sem_Type)
                    or else Match_T (Get_Node (P).C1)
                  then
                     return True;
                  end if;
               end if;
            end;
         end loop;
         return False;
      end Op_Has_Type;

      procedure Collect_Map_Ops (M : Name_Nodes_Maps.Map) is
         Cur : Name_Nodes_Maps.Cursor := Name_Nodes_Maps.First (M);
      begin
         while Name_Nodes_Maps.Has_Element (Cur) loop
            declare
               CVec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Cur);
            begin
            for CI in Node_Vecs.First_Index (CVec) .. Node_Vecs.Last_Index (CVec) loop
               declare
                  Def : constant Node_Id := Node_Vecs.Element (CVec, CI);
                  Op  : constant Node_Id := Decl_Of_Def_Name (Def);
               begin
                  if Node_Valid (Op)
                    and then not Get_Node (Op).Is_Predefined
                    and then (Get_Node (Op).Decl_Kind = A_Procedure_Declaration or else Get_Node (Op).Decl_Kind = A_Function_Declaration or else Get_Node (Op).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (Op).Decl_Kind = A_Function_Body_Declaration or else Get_Node (Op).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Op).Decl_Kind = A_Function_Renaming_Declaration or else Get_Node (Op).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Op).Decl_Kind = A_Function_Instantiation)
                    and then Op_Has_Type (Op, P_Base, P_Full)
                    and then not Node_Vecs.Contains (Parent_Ops, Op)
                  then
                     declare
                        Op_Nm   : constant Name_Id := Simple_Name (Op);
                        Op_Impl : constant Boolean :=
                          Get_Node (Op).Is_Part_Of_Implicit
                          or else Get_Node (Op).Is_Part_Of_Inherited;
                        Handled : Boolean := False;
                     begin
                        for K in Node_Vecs.First_Index (Parent_Ops) .. Node_Vecs.Last_Index (Parent_Ops) loop
                           declare
                              Prev      : constant Node_Id := Node_Vecs.Element (Parent_Ops, K);
                              Prev_Impl : constant Boolean :=
                                Node_Valid (Prev)
                                and then (Get_Node (Prev).Is_Part_Of_Implicit
                                          or else Get_Node (Prev).Is_Part_Of_Inherited);
                           begin
                              if Node_Valid (Prev)
                                and then Same_Name (Simple_Name (Prev), Op_Nm)
                                and then Profiles_Conform (S, Prev, Op, Conf_Type)
                              then
                                 -- RM 8.3(12), 3.4(17): Explicit homograph overrides implicit/inherited
                                 -- operation where visible (e.g., private-part override in c34014c/e/p/r).
                                 if Prev_Impl and then not Op_Impl then
                                    Node_Vecs.Replace_Element (Parent_Ops, K, Op);
                                 end if;
                                 Handled := True;
                                 exit;
                              end if;
                           end;
                        end loop;
                        if not Handled then
                           Node_Vecs.Append (Parent_Ops, Op);
                        end if;
                     end;
                  end if;
               end;
            end loop;
            end;
            Name_Nodes_Maps.Next (Cur);
         end loop;
      end Collect_Map_Ops;
   begin
      if not Node_Valid (D_Base) or else not Node_Valid (P_Base) then
         return;
      end if;

      DR := Get_Node (D_Base);
      if not Node_Valid (DR.Sem_Base_Type) then
         DR.Sem_Base_Type := P_Base;
         Set_Node (D_Base, DR);
      end if;

      Is_Tag_Der := Is_Tagged (D_Base) or else Is_Tagged (P_Base);

      --  Fetch parent's Sem_Info (prefer whichever view holds primitives)
      P_Info := Get_Sem (S, P_Base);
      if Node_Vecs.Is_Empty (P_Info.Primitives)
        and then Node_Valid (P_Full)
        and then P_Full /= P_Base
      then
         P_Info := Get_Sem (S, P_Full);
      end if;

      Node_Vecs.Copy_Vector (Parent_Ops, P_Info.Primitives);

      --  For untagged derived types declared outside Standard, also inherit
      --  explicit primitive subprograms from the parent type's declaring package (RM 3.4(17)).
      if not Is_Tag_Der and then Node_Vecs.Is_Empty (Parent_Ops) then
         declare
            P_Pkg : constant Node_Id := Get_Node (P_Base).Parent;
         begin
            if Node_Valid (P_Pkg)
              and then P_Pkg /= S.Std.Std_Pkg
              and then (Get_Node (P_Pkg).Decl_Kind = A_Package_Declaration or else Get_Node (P_Pkg).Decl_Kind = A_Generic_Package_Declaration or else Get_Node (P_Pkg).Decl_Kind = A_Package_Instantiation)
            then
               if Owner_Sym_Maps.Contains (S.Vis_Syms, P_Pkg) then
                  Collect_Map_Ops (Owner_Sym_Maps.Element (S.Vis_Syms, P_Pkg));
               end if;
               if A95_Sem.Scopes.Can_See_Private_Part (S, P_Pkg)
                 and then Owner_Sym_Maps.Contains (S.Priv_Syms, P_Pkg)
               then
                  Collect_Map_Ops (Owner_Sym_Maps.Element (S.Priv_Syms, P_Pkg));
               end if;
               --  If P_Pkg (or its body) is currently open on the scope stack, check its active decls
               for SI in Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                  declare
                     Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
                  begin
                     if (Sc.Owner_Node = P_Pkg
                         and then (Sc.Kind = SK_Package_Vis or else Sc.Kind = SK_Package_Priv or else Sc.Kind = SK_Generic))
                       or else (Sc.Kind = SK_Package_Body
                                and then Node_Valid (Sc.Owner_Node)
                                and then Get_Node (Sc.Owner_Node).Sem_Decl = P_Pkg)
                     then
                        Collect_Map_Ops (Sc.Decls);
                     end if;
                  end;
               end loop;
            end if;
         end;
      end if;

      --  If completing a private extension (RM 7.3(16)), preserve visible-part
      --  overriding and new primitives from the partial view instead of clobbering them.
      declare
         Partner   : constant Node_Id := Partner_View (D_Base);
         Old_Prims : Node_Vecs.Vector;
         Has_Old   : Boolean := False;
      begin
         D_Info := Get_Sem (S, D_Base);
         if Is_Tag_Der then
            if Node_Valid (Partner)
              and then Partner /= D_Base
              and then Get_Node (Partner).Decl_Kind = A_Private_Extension_Declaration
            then
               Node_Vecs.Copy_Vector (Old_Prims, Get_Sem (S, Partner).Primitives);
               Has_Old   := not Node_Vecs.Is_Empty (Old_Prims);
            end if;
            D_Info.Parent_Tagged := P_Base;
            D_Info.Tag_Depth     := P_Info.Tag_Depth + 1;
            Node_Vecs.Clear (D_Info.Primitives);
         end if;
         if P_Info.Is_Controlled
           or else (Node_Valid (S.Std.Ada_Controlled)
                    and then Is_Ancestor_Of (S.Std.Ada_Controlled, P_Base))
         then
            D_Info.Is_Controlled := True;
         end if;
         if P_Info.Is_Lim_Ctrl
           or else (Node_Valid (S.Std.Ada_Lim_Ctrl)
                    and then Is_Ancestor_Of (S.Std.Ada_Lim_Ctrl, P_Base))
         then
            D_Info.Is_Lim_Ctrl := True;
         end if;

         -- RM 3.9.1(4.1), 3.9.3(4): A record extension whose parent is a generic
         -- formal derived type is never a null extension (even with `null record`),
         -- so inherited controlling-result functions become abstract.
         Non_Null_Ext := Is_Non_Null_Extension (D_Base)
           or else (Is_Tag_Der
                    and then DR.Decl_Kind = An_Ordinary_Type_Declaration
                    and then Node_Valid (P_Base)
                    and then Get_Node (P_Base).Decl_Kind = A_Formal_Type_Declaration);

         --  RM 3.4(16): Derived enumeration types inherit all enumeration literals
         --  (both identifiers and character literals) of the parent enumeration type.
         if Node_Valid (P_Full)
           and then Is_Enumeration (P_Full)
           and then Node_Valid (DR.C2)
           and then List_Length (Get_Node (DR.C2).L3) = 0
         then
            declare
               Root_E      : constant Node_Id := Root_Type_Decl (P_Full);
               Src_Lits    : List_Slice := Empty_Slice;
               Is_Std_Char : constant Boolean :=
                 Node_Valid (S.Std.Character_Decl)
                 and then Node_Valid (Root_E)
                 and then Root_E = Full_Type_Decl (S.Std.Character_Decl);
            begin
               if Node_Valid (Get_Node (P_Full).C2) then
                  declare
                     PDR : constant Node_Rec := Get_Node (Get_Node (P_Full).C2);
                  begin
                     if PDR.Def_Kind = A_Type_Definition then
                        if PDR.Type_Kind = An_Enumeration_Type_Definition then
                           Src_Lits := PDR.L1;
                        elsif PDR.Type_Kind = A_Derived_Type_Definition
                          and then List_Length (PDR.L3) > 0
                        then
                           Src_Lits := PDR.L3;
                        end if;
                     end if;
                  end;
               end if;
               if List_Length (Src_Lits) = 0
                 and then Node_Valid (Root_E)
                 and then Node_Valid (Get_Node (Root_E).C2)
                 and then Get_Node (Get_Node (Root_E).C2).Type_Kind =
                   An_Enumeration_Type_Definition
               then
                  Src_Lits := Get_Node (Get_Node (Root_E).C2).L1;
               end if;

               for LI in 1 .. List_Length (Src_Lits) loop
                  declare
                     Orig_Spec : constant Node_Id := List_Item (Src_Lits, LI);
                     Orig_Def  : constant Node_Id := First_Def_Name (Orig_Spec);
                  begin
                     if Node_Valid (Orig_Spec)
                       and then Node_Valid (Orig_Def)
                       and then Get_Node (Orig_Spec).Decl_Kind =
                         An_Enumeration_Literal_Specification
                     then
                        declare
                           OSR      : constant Node_Rec := Get_Node (Orig_Spec);
                           ODR      : constant Node_Rec := Get_Node (Orig_Def);
                           New_Spec : constant Node_Id  :=
                             New_Node (DR.Unit, A_Declaration, DR.Span);
                           New_Def  : constant Node_Id  :=
                             New_Node (DR.Unit, A_Defining_Name, DR.Span);
                           NSR      : Node_Rec := Get_Node (New_Spec);
                           NDR      : Node_Rec := Get_Node (New_Def);
                           Pos_V    : Integer := LI - 1;
                           LInfo    : Sem_Info_Rec;
                        begin
                           if OSR.Sem_Tag_Slot >= 0 then
                              Pos_V := OSR.Sem_Tag_Slot;
                           end if;
                           NDR.Def_Name_Kind        := ODR.Def_Name_Kind;
                           NDR.Name                 := ODR.Name;
                           NDR.Parent               := New_Spec;
                           NDR.Sem_Decl             := New_Spec;
                           NDR.Sem_Type             := D_Base;
                           NDR.Sem_Tag_Slot         := Pos_V;
                           NDR.Is_Static_Expr       := True;
                           NDR.Is_Part_Of_Implicit  := True;
                           NDR.Is_Part_Of_Inherited := True;
                           Set_Node (New_Def, NDR);

                           NSR.Decl_Kind            := An_Enumeration_Literal_Specification;
                           NSR.Decl_Origin          := An_Implicit_Inherited_Declaration;
                           NSR.Name                 := ODR.Name;
                           NSR.Parent               := DR.C2;
                           NSR.L1                   := Make_List_1 (New_Def, Parent => New_Spec);
                           NSR.Sem_Type             := D_Base;
                           NSR.Sem_Decl             := Orig_Spec;
                           NSR.Sem_Extra            := Orig_Spec;
                           NSR.Sem_Tag_Slot         := Pos_V;
                           NSR.Is_Static_Expr       := True;
                           NSR.Is_Part_Of_Implicit  := True;
                           NSR.Is_Part_Of_Inherited := True;
                           Set_Node (New_Spec, NSR);

                           if Has_Sem (Orig_Def) then
                              LInfo := Get_Sem (S, Orig_Def);
                           elsif Has_Sem (Orig_Spec) then
                              LInfo := Get_Sem (S, Orig_Spec);
                           else
                              LInfo.Has_Static_Val := True;
                              LInfo.Static_Val     := Make_SV_Enum (Integer_64 (Pos_V));
                           end if;
                           Put_Sem (S, New_Spec, LInfo);
                           Put_Sem (S, New_Def, LInfo);

                           Node_Vecs.Append (Inh_Lits, New_Spec);

                           if not Scope_Vecs.Is_Empty (S.Scopes)
                             and then (not Is_Std_Char
                                       or else ODR.Def_Name_Kind =
                                         A_Defining_Character_Literal)
                           then
                              -- RM 8.3(12), 3.4(17): Do not enter an inherited enum literal
                              -- if a derived parameterless function homograph hides it (c83032a).
                              declare
                                 Lit_Hidden : Boolean := False;
                              begin
                                 for Pop_Idx in Node_Vecs.First_Index (Parent_Ops) .. Node_Vecs.Last_Index (Parent_Ops) loop
                                    declare
                                       Pop : constant Node_Id := Node_Vecs.Element (Parent_Ops, Pop_Idx);
                                    begin
                                       if Node_Valid (Pop)
                                         and then (Get_Node (Pop).Decl_Kind = A_Function_Declaration or else Get_Node (Pop).Decl_Kind = A_Function_Renaming_Declaration)
                                         and then List_Length (Get_Node (Pop).L2) = 0
                                         and then Same_Name (Simple_Name (Pop), ODR.Name)
                                       then
                                          Lit_Hidden := True;
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                                 if not Lit_Hidden then
                                    A95_Sem.Scopes.Enter_Decl
                                      (S, New_Def, Allow_Over => True, Check_Homo => False);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;
         end if;

         declare
            Used_Old : array (1 .. Natural (Node_Vecs.Length (Old_Prims))) of Boolean := (others => False);
         begin
            for Idx in 1 .. Natural (Node_Vecs.Length (Parent_Ops)) loop
               declare
                  Parent_Op    : constant Node_Id := Node_Vecs.Element (Parent_Ops, Idx);
                  Eff_Parent   : Node_Id := Parent_Op;
                  PR           : Node_Rec;
                  Inh_Op       : Node_Id;
                  IR           : Node_Rec;
                  Is_Fn        : Boolean;
                  Has_Ctrl_Res : Boolean := False;
                  Orig_Def     : Node_Id;
                  New_Def      : Node_Id;
                  NDR          : Node_Rec;
                  New_Params   : Node_Vecs.Vector;
               begin
                  if Node_Valid (Parent_Op) then
                     if (Get_Node (Parent_Op).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Parent_Op).Decl_Kind = A_Function_Instantiation)
                       and then Node_Valid (Get_Node (Parent_Op).Sem_Decl)
                     then
                        Eff_Parent := Get_Node (Parent_Op).Sem_Decl;
                     end if;
                     PR := Get_Node (Eff_Parent);
                     Is_Fn := (PR.Decl_Kind = A_Function_Declaration or else PR.Decl_Kind = A_Function_Body_Declaration or else PR.Decl_Kind = A_Function_Body_Stub or else PR.Decl_Kind = A_Function_Renaming_Declaration or else PR.Decl_Kind = A_Formal_Function_Declaration or else PR.Decl_Kind = A_Function_Instantiation);

                     Inh_Op := New_Node (DR.Unit, A_Declaration, DR.Span);
                     IR     := Get_Node (Inh_Op);
                     if Is_Fn then
                        IR.Decl_Kind := A_Function_Declaration;
                     else
                        IR.Decl_Kind := A_Procedure_Declaration;
                     end if;
                     IR.Decl_Origin          := An_Implicit_Inherited_Declaration;
                     IR.Parent               := DR.Parent;
                     IR.Sem_Decl             := Parent_Op;
                     IR.Sem_Extra            := Parent_Op;
                     if Is_Tag_Der then
                        IR.Sem_Tag_Slot := Natural (Node_Vecs.Length (D_Info.Primitives));
                     else
                        IR.Sem_Tag_Slot := -1;
                     end if;
                     IR.Sem_Acc_Level        := DR.Sem_Acc_Level;
                     IR.Is_Part_Of_Implicit  := True;
                     IR.Is_Part_Of_Inherited := True;
                     IR.Is_Implicit_Neq      := PR.Is_Implicit_Neq;

                     --  Clone defining name
                     Orig_Def := First_Def_Name (Parent_Op);
                     New_Def  := New_Node (DR.Unit, A_Defining_Name, DR.Span);
                     NDR      := Get_Node (New_Def);
                     if Node_Valid (Orig_Def) then
                        NDR.Def_Name_Kind := Get_Node (Orig_Def).Def_Name_Kind;
                        NDR.Name          := Get_Node (Orig_Def).Name;
                        NDR.Op_Kind       := Get_Node (Orig_Def).Op_Kind;
                     else
                        NDR.Def_Name_Kind := A_Defining_Identifier;
                        NDR.Name          := PR.Name;
                     end if;
                     NDR.Parent               := Inh_Op;
                     NDR.Sem_Decl             := Inh_Op;
                     NDR.Sem_Extra            := Parent_Op;
                     NDR.Sem_Tag_Slot         := IR.Sem_Tag_Slot;
                     NDR.Is_Part_Of_Implicit  := True;
                     NDR.Is_Part_Of_Inherited := True;
                     NDR.Is_Implicit_Neq      := PR.Is_Implicit_Neq;
                     Set_Node (New_Def, NDR);
                     IR.L1 := Make_List_1 (New_Def, Parent => Inh_Op);

                     --  Clone parameter profile, substituting controlling Parent_T -> Derived_T
                     for J in 1 .. List_Length (PR.L2) loop
                        declare
                           Orig_P    : constant Node_Id  := List_Item (PR.L2, J);
                           OPR       : constant Node_Rec := Get_Node (Orig_P);
                           New_P     : constant Node_Id  :=
                             New_Node (DR.Unit, A_Declaration, DR.Span);
                           NPR       : Node_Rec := Get_Node (New_P);
                           P_Names   : Node_Vecs.Vector;
                           Is_Acc    : constant Boolean :=
                             OPR.Trait_Kind = An_Access_Definition_Trait;
                           Orig_T    : Node_Id := Nil_Node_Id;
                           Subst_T   : Node_Id;
                           Param_ST  : Node_Id;
                           Mark_Expr : Node_Id := Nil_Node_Id;
                        begin
                           if Is_Acc then
                              if Node_Valid (OPR.C1) then
                                 Orig_T := Resolve_Type_Node (OPR.C1);
                              end if;
                              if not Node_Valid (Orig_T) and then Node_Valid (OPR.Sem_Type) then
                                 if Is_Access_To_Object (OPR.Sem_Type) then
                                    Orig_T := Designated_Type (OPR.Sem_Type);
                                 else
                                    Orig_T := Resolve_Type_Node (OPR.Sem_Type);
                                 end if;
                              end if;
                           else
                              if Node_Valid (OPR.Sem_Type) then
                                 Orig_T := Resolve_Type_Node (OPR.Sem_Type);
                              end if;
                              if not Node_Valid (Orig_T) and then Node_Valid (OPR.C1) then
                                 Orig_T := Resolve_Type_Node (OPR.C1);
                              end if;
                           end if;

                           if Node_Valid (Orig_T)
                             and then not Is_Class_Wide (Orig_T)
                             and then Full_Type_Decl (Orig_T) = P_Full
                           then
                              Subst_T := D_Base;
                           else
                              Subst_T := Orig_T;
                           end if;

                           if Node_Valid (Subst_T) then
                              Mark_Expr := Make_Type_Ref_Expr (DR.Unit, DR.Span, Subst_T, New_P);
                           end if;

                           if Is_Acc and then Node_Valid (Subst_T) then
                              --  Synthesize anonymous access type designating Subst_T (RM 3.9.2)
                              Param_ST := Make_Anon_Access_Type
                                (S, DR.Unit, DR.Span, Subst_T, Mark_Expr, DR.Sem_Acc_Level);
                           else
                              Param_ST := Subst_T;
                           end if;

                           for K in 1 .. List_Length (OPR.L1) loop
                              declare
                                 ON : constant Node_Id := List_Item (OPR.L1, K);
                                 NN : constant Node_Id :=
                                   New_Node (DR.Unit, A_Defining_Name, DR.Span);
                                 NR : Node_Rec := Get_Node (NN);
                              begin
                                 NR.Def_Name_Kind        := A_Defining_Identifier;
                                 NR.Name                 := Get_Node (ON).Name;
                                 NR.Parent               := New_P;
                                 NR.Sem_Decl             := New_P;
                                 NR.Sem_Type             := Param_ST;
                                 NR.Is_Part_Of_Implicit  := True;
                                 NR.Is_Part_Of_Inherited := True;
                                 Set_Node (NN, NR);
                                 Node_Vecs.Append (P_Names, NN);
                              end;
                           end loop;

                           NPR.Decl_Kind            := A_Parameter_Specification;
                           NPR.Decl_Origin          := An_Implicit_Inherited_Declaration;
                           NPR.Mode_Kind            := OPR.Mode_Kind;
                           NPR.Trait_Kind           := OPR.Trait_Kind;
                           NPR.Parent               := Inh_Op;
                           NPR.L1                   := Make_List (P_Names, Parent => New_P);
                           NPR.C1                   := Mark_Expr;
                           NPR.C2                   := OPR.C2;
                           NPR.Sem_Type             := Param_ST;
                           NPR.Is_Part_Of_Implicit  := True;
                           NPR.Is_Part_Of_Inherited := True;
                           Set_Node (New_P, NPR);
                           Node_Vecs.Append (New_Params, New_P);
                        end;
                     end loop;
                     IR.L2 := Make_List (New_Params, Parent => Inh_Op);

                     --  Clone function return profile, substituting controlling result
                     if Is_Fn then
                        declare
                           Orig_Ret : Node_Id := Nil_Node_Id;
                           Subst_R  : Node_Id;
                        begin
                           if Node_Valid (PR.C1) then
                              Orig_Ret := Resolve_Type_Node (PR.C1);
                           end if;
                           if not Node_Valid (Orig_Ret) and then Node_Valid (PR.Sem_Type) then
                              Orig_Ret := Resolve_Type_Node (PR.Sem_Type);
                           end if;

                           if Node_Valid (Orig_Ret)
                             and then not Is_Class_Wide (Orig_Ret)
                             and then Full_Type_Decl (Orig_Ret) = P_Full
                           then
                              Has_Ctrl_Res := True;
                              Subst_R      := D_Base;
                           else
                              Subst_R := Orig_Ret;
                           end if;

                           if Node_Valid (Subst_R) then
                              IR.C1       := Make_Type_Ref_Expr
                                (DR.Unit, DR.Span, Subst_R, Inh_Op);
                              IR.Sem_Type := Subst_R;
                           end if;
                        end;
                     end if;

                     --  RM 3.9.3(4), 12.5.1(21): abstract if parent op was abstract, or if function
                     --  with controlling result is inherited by a non-null record extension;
                     --  however, a non-abstract formal derived type inherits concrete operations.
                     declare
                        Will_Be_Abstract : constant Boolean :=
                          (not (DR.Decl_Kind = A_Formal_Type_Declaration
                                and then not DR.Is_Abstract))
                          and then (PR.Is_Abstract
                                    or else Trait_Is_Abstract (PR.Trait_Kind)
                                    or else (Has_Ctrl_Res and then Non_Null_Ext));
                     begin
                        if Will_Be_Abstract then
                           IR.Is_Abstract := True;
                           IR.Trait_Kind  := An_Abstract_Trait;
                        end if;
                        Set_Node (Inh_Op, IR);

                        --  If completing a private extension, merge against existing visible-part
                        --  primitives instead of creating duplicates or clobbering overrides.
                        if Is_Tag_Der and then Has_Old then
                           declare
                              Matched_K : Natural := 0;
                           begin
                              for K in 1 .. Natural (Node_Vecs.Length (Old_Prims)) loop
                                 if not Used_Old (K)
                                   and then Node_Valid (Node_Vecs.Element (Old_Prims, K))
                                   and then Same_Name (Node_Vecs.Element (Old_Prims, K), Inh_Op)
                                   and then Profiles_Conform (S, Node_Vecs.Element (Old_Prims, K), Inh_Op, Conf_Type)
                                 then
                                    Matched_K := K;
                                    exit;
                                 end if;
                              end loop;

                              if Matched_K > 0 then
                                 Used_Old (Matched_K) := True;
                                 declare
                                    Old_Op   : constant Node_Id := Node_Vecs.Element (Old_Prims, Matched_K);
                                    ORec     : Node_Rec := Get_Node (Old_Op);
                                    Old_Def  : constant Node_Id := First_Def_Name (Old_Op);
                                    New_Slot : constant Natural :=
                                      Natural (Node_Vecs.Length (D_Info.Primitives));
                                 begin
                                    ORec.Sem_Tag_Slot := New_Slot;
                                    if ORec.Is_Part_Of_Inherited then
                                       --  RM 7.3(16), 7.3.1: keep visible ancestor's profile,
                                       --  but bind body & abstractness to full-view Parent_Op.
                                       ORec.Sem_Decl    := Parent_Op;
                                       ORec.Sem_Extra   := Parent_Op;
                                       ORec.Is_Abstract := Will_Be_Abstract;
                                       if Will_Be_Abstract then
                                          ORec.Trait_Kind := An_Abstract_Trait;
                                       else
                                          ORec.Trait_Kind := An_Ordinary_Trait;
                                       end if;
                                    end if;
                                    Set_Node (Old_Op, ORec);
                                    if Node_Valid (Old_Def) then
                                       declare
                                          ODR : Node_Rec := Get_Node (Old_Def);
                                       begin
                                          ODR.Sem_Tag_Slot := New_Slot;
                                          if ORec.Is_Part_Of_Inherited then
                                             ODR.Sem_Extra := Parent_Op;
                                          end if;
                                          Set_Node (Old_Def, ODR);
                                       end;
                                       -- RM 7.3.1(3-5): If this inherited op was hidden in the visible
                                       -- part of a private extension and becomes visible at the full
                                       -- view (e.g. child unit private part, c392d01), declare it now.
                                       if ORec.Is_Part_Of_Inherited
                                         and then not Scope_Vecs.Is_Empty (S.Scopes)
                                         and then Op_Visible_Now (S, Parent_Op)
                                       then
                                          A95_Sem.Scopes.Enter_Decl
                                            (S, Old_Def, Allow_Over => True, Check_Homo => False);
                                       end if;
                                    end if;
                                    Node_Vecs.Append (D_Info.Primitives, Old_Op);
                                    goto Next_Parent_Op;
                                 end;
                              end if;
                           end;
                        end if;
                     end;

                     if Is_Tag_Der then
                        Node_Vecs.Append (D_Info.Primitives, Inh_Op);
                     end if;
                     Node_Vecs.Append (Inh_V, Inh_Op);

                     --  Enter inherited subprogram into current scope if parent op is visible here
                     --  (RM 7.3.1(3-5): private parent primitives not visible here are NOT declared).
                     if not Scope_Vecs.Is_Empty (S.Scopes)
                       and then (not Is_Tag_Der or else Op_Visible_Now (S, Parent_Op))
                     then
                        A95_Sem.Scopes.Enter_Decl
                          (S, New_Def, Allow_Over => True, Check_Homo => True);
                     end if;
                  end if;
                  <<Next_Parent_Op>>
                  null;
               end;
            end loop;

            --  Preserve any new explicit primitives declared on the partial view in the
            --  visible part that did not correspond to a parent primitive.
            if Is_Tag_Der and then Has_Old then
               for K in 1 .. Natural (Node_Vecs.Length (Old_Prims)) loop
                  if not Used_Old (K) and then Node_Valid (Node_Vecs.Element (Old_Prims, K)) then
                     declare
                        Old_Op   : constant Node_Id := Node_Vecs.Element (Old_Prims, K);
                        ORec     : Node_Rec := Get_Node (Old_Op);
                        Old_Def  : constant Node_Id := First_Def_Name (Old_Op);
                        New_Slot : constant Natural := Natural (Node_Vecs.Length (D_Info.Primitives));
                     begin
                        ORec.Sem_Tag_Slot := New_Slot;
                        Set_Node (Old_Op, ORec);
                        if Node_Valid (Old_Def) then
                           declare
                              ODR : Node_Rec := Get_Node (Old_Def);
                           begin
                              ODR.Sem_Tag_Slot := New_Slot;
                              Set_Node (Old_Def, ODR);
                           end;
                        end if;
                        Node_Vecs.Append (D_Info.Primitives, Old_Op);
                     end;
                  end if;
               end loop;
            end if;
         end;
      end;

      if Is_Tag_Der then
         Sync_Tagged_Sem_Info (S, D_Base, D_Info);
      else
         Put_Sem (S, D_Base, D_Info);
      end if;

      --  Record inherited literals in L3 and inherited subprograms in L4 for ASIS queries
      if Node_Valid (DR.C2)
        and then (not Node_Vecs.Is_Empty (Inh_Lits) or else not Node_Vecs.Is_Empty (Inh_V))
      then
         declare
            Def_Rec : Node_Rec := Get_Node (DR.C2);
         begin
            if not Node_Vecs.Is_Empty (Inh_Lits) then
               Def_Rec.L3 := Make_List (Inh_Lits, Parent => DR.C2);
            end if;
            if not Node_Vecs.Is_Empty (Inh_V) then
               Def_Rec.L4 := Make_List (Inh_V, Parent => DR.C2);
            end if;
            Set_Node (DR.C2, Def_Rec);
         end;
      end if;
   end Inherit_Primitives;

   function Same_Decl_Region (Type_Decl, Subp_Decl : Node_Id) return Boolean is
      T_Par : constant Node_Id := Get_Node (Type_Decl).Parent;
      S_Par : constant Node_Id := Get_Node (Subp_Decl).Parent;
      Part  : Node_Id;
   begin
      if Node_Valid (T_Par) and then Node_Valid (S_Par) then
         if T_Par = S_Par then
            return True;
         end if;
         Part := Partner_View (Type_Decl);
         if Node_Valid (Part) and then Get_Node (Part).Parent = S_Par then
            return True;
         end if;
         return False;
      end if;
      if not Node_Valid (T_Par) and then not Node_Valid (S_Par) then
         return Get_Node (Type_Decl).Unit = Get_Node (Subp_Decl).Unit;
      end if;
      return False;
   end Same_Decl_Region;

   procedure Register_Primitive_Op
     (S              : Sem_Context;
      Subp_Decl      : Node_Id;
      Overrides_Only : Boolean := False)
   is
      SR       : Node_Rec;
      Ctrl_T   : Node_Id := Nil_Node_Id;
      Ctrl_Ful : Node_Id := Nil_Node_Id;

      procedure Check_Controlling (Cand_T : Node_Id; Conflict : out Boolean) is
         Base_C : Node_Id;
         Full_C : Node_Id;
      begin
         Conflict := False;
         if not Node_Valid (Cand_T) then
            return;
         end if;
         --  Class-wide types are NOT controlling (RM 3.9.2(2))
         if Is_Class_Wide (Cand_T) then
            return;
         end if;
         Base_C := Base_Type_Decl (Cand_T);
         if not Node_Valid (Base_C) or else not Is_Tagged (Base_C) then
            return;
         end if;
         -- RM 3.2.3(6), 12.5(8): Subprograms declared in a generic package are NOT
         -- primitive operations of a generic formal type.
         if Get_Node (Base_C).Decl_Kind = A_Formal_Type_Declaration then
            return;
         end if;
         if not Same_Decl_Region (Base_C, Subp_Decl) then
            return;
         end if;
         Full_C := Full_Type_Decl (Base_C);
         if not Node_Valid (Ctrl_T) then
            Ctrl_T   := Base_C;
            Ctrl_Ful := Full_C;
         elsif Full_C /= Ctrl_Ful then
            Conflict := True;
         end if;
      end Check_Controlling;

      Conflict        : Boolean := False;
      Has_Ctrl_Result : Boolean := False;
   begin
      if not Node_Valid (Subp_Decl) then
         return;
      end if;
      SR := Get_Node (Subp_Decl);
      if SR.Elem_Kind /= A_Declaration then
         return;
      end if;

      --  Only subprogram specs, renamings, instantiations, or bodies acting as specs
      --  can be primitives (RM 3.2.3)
      declare
         Prof_R : Node_Rec := SR;
      begin
         case SR.Decl_Kind is
            when A_Procedure_Declaration |
                 A_Function_Declaration |
                 A_Procedure_Renaming_Declaration |
                 A_Function_Renaming_Declaration =>
               null;

            when A_Procedure_Instantiation | A_Function_Instantiation =>
               if Node_Valid (SR.Sem_Decl) and then SR.Sem_Decl /= Subp_Decl then
                  Prof_R := Get_Node (SR.Sem_Decl);
               end if;

            when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
               --  Body completing an explicit spec: inherit its slot and return
               if Node_Valid (SR.Sem_Decl) and then SR.Sem_Decl /= Subp_Decl then
                  SR.Sem_Tag_Slot := Get_Node (SR.Sem_Decl).Sem_Tag_Slot;
                  Set_Node (Subp_Decl, SR);
                  return;
               end if;

            when others =>
               return;
         end case;

         --  Ignore implicit inherited wrappers (already placed in vtable by Inherit_Primitives)
         if SR.Is_Part_Of_Inherited then
            return;
         end if;

         --  Scan formal parameters for controlling tagged types
         for I in 1 .. List_Length (Prof_R.L2) loop
            declare
               P_Node : constant Node_Id := List_Item (Prof_R.L2, I);
            begin
               if Node_Valid (P_Node) then
                  declare
                     PR     : constant Node_Rec := Get_Node (P_Node);
                     Is_Acc : constant Boolean  :=
                       PR.Trait_Kind = An_Access_Definition_Trait;
                     PT     : Node_Id := Nil_Node_Id;
                  begin
                     if Is_Acc then
                        if Node_Valid (PR.C1) then
                           PT := Resolve_Type_Node (PR.C1);
                        end if;
                        if not Node_Valid (PT) and then Node_Valid (PR.Sem_Type) then
                           if Is_Access_To_Object (PR.Sem_Type) then
                              PT := Designated_Type (PR.Sem_Type);
                           else
                              PT := Resolve_Type_Node (PR.Sem_Type);
                           end if;
                        end if;
                     else
                        if Node_Valid (PR.Sem_Type) then
                           PT := Resolve_Type_Node (PR.Sem_Type);
                        end if;
                        if not Node_Valid (PT) and then Node_Valid (PR.C1) then
                           PT := Resolve_Type_Node (PR.C1);
                        end if;
                     end if;
                     Check_Controlling (PT, Conflict);
                     if Conflict then
                        Sem_Error
                          (S, Subp_Decl,
                           "subprogram cannot be a dispatching operation of two "
                           & "distinct tagged types (RM 3.9.2(12))");
                        return;
                     end if;
                  end;
               end if;
            end;
         end loop;

         --  Scan function return profile for controlling result
         if (Prof_R.Decl_Kind = A_Function_Declaration or else Prof_R.Decl_Kind = A_Function_Body_Declaration or else Prof_R.Decl_Kind = A_Function_Renaming_Declaration)
         then
            declare
               Ret_T : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Prof_R.C1) then
                  Ret_T := Resolve_Type_Node (Prof_R.C1);
               end if;
               if not Node_Valid (Ret_T) and then Node_Valid (Prof_R.Sem_Type) then
                  Ret_T := Resolve_Type_Node (Prof_R.Sem_Type);
               end if;
               Check_Controlling (Ret_T, Conflict);
               if Conflict then
                  Sem_Error
                    (S, Subp_Decl,
                     "subprogram cannot be a dispatching operation of two "
                     & "distinct tagged types (RM 3.9.2(12))");
                  return;
               end if;
               if Node_Valid (Ret_T) and then not Is_Class_Wide (Ret_T)
                 and then Node_Valid (Ctrl_Ful)
                 and then Full_Type_Decl (Base_Type_Decl (Ret_T)) = Ctrl_Ful
                 and then Same_Decl_Region (Base_Type_Decl (Ret_T), Subp_Decl)
               then
                  Has_Ctrl_Result := True;
               end if;
            end;
         end if;
      end;

      if not Node_Valid (Ctrl_T) then
         return;
      end if;

      --  RM 13.14(16): cannot declare primitive operation after type is frozen.
      --  When Overrides_Only is True (e.g. inside a package body / declarative part),
      --  a non-overriding subprogram is simply not a primitive operation (RM 3.2.3(6)),
      --  so defer the freeze/abstract checks until we know it overrides an inherited op.
      if not Overrides_Only then
         if Get_Node (Ctrl_T).Is_Frozen
           or else (Node_Valid (Ctrl_Ful) and then Get_Node (Ctrl_Ful).Is_Frozen)
         then
            Sem_Error
              (S, Subp_Decl,
               "cannot declare primitive operation after tagged type '"
               & Decl_Name_Str (Ctrl_T) & "' is frozen (RM 13.14)");
            return;
         end if;

         --  RM 3.9.3(3): abstract primitive requires an abstract tagged type
         if (SR.Is_Abstract or else Trait_Is_Abstract (SR.Trait_Kind))
           and then not Is_Abstract_Type (Ctrl_T)
         then
            Sem_Error
              (S, Subp_Decl,
               "abstract primitive operation '" & Decl_Name_Str (Subp_Decl)
               & "' requires an abstract tagged type (RM 3.9.3(3))");
         end if;
      end if;

      declare
         Info    : Sem_Info_Rec := Get_Sem (S, Ctrl_T);
         Subp_Nm : constant Name_Id := Simple_Name (Subp_Decl);
         Def_N   : constant Node_Id := First_Def_Name (Subp_Decl);
         In_Priv : constant Boolean :=
           not Scope_Vecs.Is_Empty (S.Scopes)
           and then (Scope_Vecs.Last_Element (S.Scopes).Kind = SK_Package_Priv
                     or else (S.In_Private_Part
                              and then Scope_Vecs.Last_Element (S.Scopes).Kind = SK_Generic));

         -- RM 3.9.2(20), 8.5.4(8): If a tagged primitive declared in the private part
         -- overrides a predefined operator in the visible part (e.g. "=" in c854001),
         -- update the visible symbol table so outside clients invoke the override while
         -- earlier visible renamings (e.g. Predefined_Equal) keep the original predefined op.
         procedure Redirect_Vis_Predef_Override is
            Pkg : constant Node_Id := SR.Parent;
            Key : Name_Id;
         begin
            if not In_Priv or else not Node_Valid (Def_N) or else not Node_Valid (Pkg) then
               return;
            end if;
            if Get_Node (Def_N).Def_Name_Kind /= A_Defining_Operator_Symbol then
               return;
            end if;
            Key := Intern_Lower (Name_Text (Get_Node (Def_N).Name));
            for SI in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
               declare
                  Sc : Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
               begin
                  if Sc.Owner_Node = Pkg and then Sc.Kind = SK_Package_Vis then
                     declare
                        Pos : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc.Decls, Key);
                     begin
                        if Name_Nodes_Maps.Has_Element (Pos) then
                           declare
                              Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
                              Chg : Boolean := False;
                           begin
                              for VI in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
                                 declare
                                    VD : constant Node_Id := Decl_Of_Def_Name (Node_Vecs.Element (Vec, VI));
                                 begin
                                    if Node_Valid (VD) and then VD /= Subp_Decl
                                      and then Get_Node (VD).Is_Predefined
                                      and then Profiles_Conform (S, Subp_Decl, VD, Conf_Type)
                                    then
                                       Node_Vecs.Replace_Element (Vec, VI, Def_N);
                                       Chg := True;
                                       exit;
                                    end if;
                                 end;
                              end loop;
                              if Chg then
                                 Name_Nodes_Maps.Include (Sc.Decls, Key, Vec);
                                 Scope_Vecs.Replace_Element (S.Scopes, SI, Sc);
                              end if;
                           end;
                        end if;
                     end;
                     exit;
                  end if;
               end;
            end loop;
            if Owner_Sym_Maps.Contains (S.Vis_Syms, Pkg) then
               declare
                  VMap : Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (S.Vis_Syms, Pkg);
                  Pos  : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (VMap, Key);
               begin
                  if Name_Nodes_Maps.Has_Element (Pos) then
                     declare
                        Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
                        Chg : Boolean := False;
                     begin
                        for VI in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
                           declare
                              VD : constant Node_Id := Decl_Of_Def_Name (Node_Vecs.Element (Vec, VI));
                           begin
                              if Node_Valid (VD) and then VD /= Subp_Decl
                                and then Get_Node (VD).Is_Predefined
                                and then Profiles_Conform (S, Subp_Decl, VD, Conf_Type)
                              then
                                 Node_Vecs.Replace_Element (Vec, VI, Def_N);
                                 Chg := True;
                                 exit;
                              end if;
                           end;
                        end loop;
                        if Chg then
                           Name_Nodes_Maps.Include (VMap, Key, Vec);
                           Owner_Sym_Maps.Replace (S.Vis_Syms, Pkg, VMap);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end Redirect_Vis_Predef_Override;
      begin
         if Node_Vecs.Is_Empty (Info.Primitives)
           and then Node_Valid (Ctrl_Ful)
           and then Ctrl_Ful /= Ctrl_T
         then
            Info := Get_Sem (S, Ctrl_Ful);
         end if;

         --  Check if Subp_Decl overrides an inherited (or predefined) primitive slot
         for Idx in 1 .. Natural (Node_Vecs.Length (Info.Primitives)) loop
            declare
               Existing : constant Node_Id := Node_Vecs.Element (Info.Primitives, Idx);
            begin
               if Node_Valid (Existing)
                 and then Existing /= Subp_Decl
                 and then (Get_Node (Existing).Is_Part_Of_Inherited
                           or else Get_Node (Existing).Is_Predefined)
                 and then Same_Name (Simple_Name (Existing), Subp_Nm)
                 and then Profiles_Conform (S, Subp_Decl, Existing, Conf_Type)
               then
                  declare
                     Can_Override : Boolean := True;
                  begin
                     -- RM 7.3.1(3-5): An inherited operation whose parent op is never visible
                     -- in Ctrl_T's declarative region is not implicitly declared and cannot be
                     -- overridden (c392d01, c392d02).
                     if Get_Node (Existing).Is_Part_Of_Inherited then
                        if not Op_Visible_In_Region (S, Existing, Ctrl_T)
                          and then (not Node_Valid (Get_Node (Existing).Sem_Extra)
                                    or else not Op_Visible_In_Region
                                                  (S, Get_Node (Existing).Sem_Extra, Ctrl_T))
                        then
                           Can_Override := False;
                        end if;

                        -- RM 12.3(18): An explicit declaration in the private part of a generic
                        -- instance overrides an inherited op only if its template counterpart
                        -- overrode an inherited op in the generic (cc30002).
                        if Can_Override
                          and then In_Priv
                          and then SR.Is_Part_Of_Instance
                          and then Node_Valid (SR.Sem_Inst_From)
                        then
                           declare
                              Tmpl_Op   : constant Node_Id := SR.Sem_Inst_From;
                              Tmpl_Ctrl : Node_Id;
                           begin
                              if Node_Valid (Ctrl_Ful) then
                                 Tmpl_Ctrl := Get_Node (Ctrl_Ful).Sem_Inst_From;
                              else
                                 Tmpl_Ctrl := Get_Node (Ctrl_T).Sem_Inst_From;
                              end if;
                              if Node_Valid (Tmpl_Ctrl) then
                                 declare
                                    Tmpl_Par     : constant Node_Id :=
                                      Get_Sem (S, Tmpl_Ctrl).Parent_Tagged;
                                    Tmpl_Par_Len : Natural := 0;
                                 begin
                                    if Node_Valid (Tmpl_Par) then
                                       Tmpl_Par_Len := Natural (Node_Vecs.Length (Get_Sem (S, Tmpl_Par).Primitives));
                                    end if;
                                    if Get_Node (Tmpl_Op).Sem_Tag_Slot < 0
                                      or else Get_Node (Tmpl_Op).Sem_Tag_Slot >= Tmpl_Par_Len
                                    then
                                       Can_Override := False;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end if;

                     if Can_Override then
                        if Overrides_Only
                          and then (Get_Node (Ctrl_T).Is_Frozen
                                    or else (Node_Valid (Ctrl_Ful)
                                             and then Get_Node (Ctrl_Ful).Is_Frozen))
                        then
                           Sem_Error
                             (S, Subp_Decl,
                              "cannot declare overriding primitive operation after tagged type '"
                              & Decl_Name_Str (Ctrl_T) & "' is frozen (RM 13.14)");
                           return;
                        end if;
                        --  RM 6.3.1 / 3.9.2(10): overriding must be subtype-conformant
                        if not Profiles_Conform (S, Subp_Decl, Existing, Conf_Subtype) then
                           Sem_Error
                             (S, Subp_Decl,
                              "overriding primitive operation '"
                              & Decl_Name_Str (Subp_Decl)
                              & "' must be subtype-conformant with inherited "
                              & "operation (RM 6.3.1)");
                        end if;

                        Node_Vecs.Replace_Element (Info.Primitives, Idx, Subp_Decl);
                        SR.Sem_Tag_Slot := Idx - 1;
                        Set_Node (Subp_Decl, SR);
                        if Node_Valid (Def_N) then
                           declare
                              DR : Node_Rec := Get_Node (Def_N);
                           begin
                              DR.Sem_Tag_Slot := Idx - 1;
                              Set_Node (Def_N, DR);
                           end;
                        end if;

                        -- RM 3.9.2(20): Redirect the overridden inherited declaration to
                        -- Subp_Decl so non-dispatching calls and 'Access to the visible
                        -- inherited op execute the overriding body (even if private: c392005,
                        -- c392d03, cc30002).
                        if Get_Node (Existing).Is_Part_Of_Inherited then
                           declare
                              ER    : Node_Rec := Get_Node (Existing);
                              ExDef : constant Node_Id := First_Def_Name (Existing);
                           begin
                              ER.Sem_Decl    := Subp_Decl;
                              ER.Sem_Extra   := Subp_Decl;
                              ER.Is_Abstract := SR.Is_Abstract;
                              Set_Node (Existing, ER);
                              if Node_Valid (ExDef) then
                                 declare
                                    ExDR : Node_Rec := Get_Node (ExDef);
                                 begin
                                    ExDR.Sem_Extra := Subp_Decl;
                                    Set_Node (ExDef, ExDR);
                                 end;
                              end if;
                           end;
                        end if;

                        Redirect_Vis_Predef_Override;
                        Sync_Tagged_Sem_Info (S, Ctrl_T, Info);
                        return;
                     end if;
                  end;
               end if;
            end;
         end loop;

         --  RM 3.2.3(6): Outside a package specification, subprograms in the same declarative
         --  part may override inherited primitives (handled above) but do not declare new ones.
         if Overrides_Only then
            return;
         end if;

         --  New dispatching slot
         --  RM 3.9.3(5, 10): For a visibly tagged type declared in the visible part
         --  of a package, a new (non-overriding) abstract primitive or primitive
         --  function with a controlling result cannot be declared in the private part.
         if In_Priv and then not SR.Is_Predefined then
            declare
               function Is_Visibly_Tagged_In_Vis_Part (TD : Node_Id) return Boolean is
                  Pkg : Node_Id;
                  TDR : Node_Rec;
               begin
                  if not Node_Valid (TD) then
                     return False;
                  end if;
                  TDR := Get_Node (TD);
                  Pkg := TDR.Parent;
                  if not Node_Valid (Pkg)
                    or else Get_Node (Pkg).Elem_Kind /= A_Declaration
                    or else (Get_Node (Pkg).Decl_Kind /= A_Package_Declaration and then Get_Node (Pkg).Decl_Kind /= A_Generic_Package_Declaration)
                  then
                     return False;
                  end if;
                  -- An untagged `type T is private;` in the visible part (completed
                  -- by a tagged type in the private part) is NOT visibly tagged.
                  if TDR.Decl_Kind = A_Private_Type_Declaration then
                     if not TDR.Is_Tagged
                       and then (not Node_Valid (TDR.C2)
                                 or else (not Get_Node (TDR.C2).Is_Tagged
                                          and then Get_Node (TDR.C2).Def_Kind /=
                                            A_Tagged_Private_Type_Definition))
                     then
                        return False;
                     end if;
                  end if;
                  declare
                     Vis : constant List_Slice := Get_Node (Pkg).L2;
                  begin
                     for VI in 1 .. List_Length (Vis) loop
                        if List_Item (Vis, VI) = TD then
                           return True;
                        end if;
                     end loop;
                  end;
                  return False;
               end Is_Visibly_Tagged_In_Vis_Part;

               Ctrl_In_Vis : constant Boolean :=
                 Is_Visibly_Tagged_In_Vis_Part (Ctrl_T)
                 or else Is_Visibly_Tagged_In_Vis_Part (Partner_View (Ctrl_T))
                 or else (Node_Valid (Ctrl_Ful)
                          and then (Is_Visibly_Tagged_In_Vis_Part (Ctrl_Ful)
                                    or else Is_Visibly_Tagged_In_Vis_Part
                                              (Partner_View (Ctrl_Ful))));
            begin
               if Ctrl_In_Vis then
                  if SR.Is_Abstract or else Trait_Is_Abstract (SR.Trait_Kind) then
                     Sem_Error
                       (S, Subp_Decl,
                        "cannot declare new abstract primitive operation '"
                        & Decl_Name_Str (Subp_Decl)
                        & "' in private part for visibly tagged type (RM 3.9.3(5))");
                  elsif Has_Ctrl_Result then
                     Sem_Error
                       (S, Subp_Decl,
                        "cannot declare new primitive function '"
                        & Decl_Name_Str (Subp_Decl)
                        & "' with controlling result in private part for visibly tagged type (RM 3.9.3(5))");
                  end if;
               end if;
            end;
         end if;

         declare
            Slot : constant Natural := Natural (Node_Vecs.Length (Info.Primitives));
         begin
            Node_Vecs.Append (Info.Primitives, Subp_Decl);
            SR.Sem_Tag_Slot := Slot;
            Set_Node (Subp_Decl, SR);
            if Node_Valid (Def_N) then
               declare
                  DR : Node_Rec := Get_Node (Def_N);
               begin
                  DR.Sem_Tag_Slot := Slot;
                  Set_Node (Def_N, DR);
               end;
            end if;
            Redirect_Vis_Predef_Override;
            Sync_Tagged_Sem_Info (S, Ctrl_T, Info);
         end;
      end;
   end Register_Primitive_Op;

   procedure Check_Abstract_Completeness
     (S         : Sem_Context;
      Type_Decl : Node_Id)
   is
      Base : Node_Id;
      Full : Node_Id;
      Info : Sem_Info_Rec;
   begin
      if not Node_Valid (Type_Decl) then
         return;
      end if;
      Base := Base_Type_Decl (Type_Decl);
      if not Node_Valid (Base)
        or else Is_Class_Wide (Base)
        or else not Is_Tagged (Base)
      then
         return;
      end if;
      if Is_Abstract_Type (Base) then
         return;
      end if;

      --  Uncompleted private type/extension: wait until full view freezes
      if (Get_Node (Base).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Base).Decl_Kind = A_Private_Extension_Declaration)
        and then not Node_Valid (Unwind_One_Completion (Base))
      then
         return;
      end if;

      -- RM 3.9.3(4), 12.5.1(10): A generic formal derived type does not need to
      -- override abstract primitives (the actual type at instantiation must).
      if Get_Node (Base).Decl_Kind = A_Formal_Type_Declaration then
         return;
      end if;

      Full := Full_Type_Decl (Base);
      if not Node_Valid (Full) or else Is_Abstract_Type (Full) then
         return;
      end if;

      Info := Get_Sem (S, Full);
      if Node_Vecs.Is_Empty (Info.Primitives) and then Base /= Full then
         Info := Get_Sem (S, Base);
      end if;

      for Idx in 1 .. Natural (Node_Vecs.Length (Info.Primitives)) loop
         declare
            Op : constant Node_Id := Node_Vecs.Element (Info.Primitives, Idx);
         begin
            if Node_Valid (Op) then
               declare
                  ORec : constant Node_Rec := Get_Node (Op);
               begin
                  if ORec.Is_Abstract
                    or else Trait_Is_Abstract (ORec.Trait_Kind)
                  then
                     Sem_Error
                       (S, Type_Decl,
                        "non-abstract tagged type '" & Decl_Name_Str (Full)
                        & "' must override abstract primitive operation '"
                        & Decl_Name_Str (Op) & "' (RM 3.9.3(4))");
                  end if;
               end;
            end if;
         end;
      end loop;
   end Check_Abstract_Completeness;

   -- =========================================================================
   -- Freezing (RM 13.14)
   -- =========================================================================

   procedure Freeze_Record_Components
     (S       : Sem_Context;
      Rec_Def : Node_Id;
      Cause   : Node_Id)
   is
      Comps : Node_Vecs.Vector;
   begin
      if not Node_Valid (Rec_Def) then
         return;
      end if;
      Collect_Record_Component_Types (Rec_Def, Comps);
      for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
         Freeze_Type (S, Node_Vecs.Element (Comps, CI), Cause);
      end loop;
   end Freeze_Record_Components;

   procedure Freeze_Type
     (S     : Sem_Context;
      T     : Node_Id;
      Cause : Node_Id)
   is
      Norm : constant Node_Id := Resolve_Type_Node (T);
      Base : Node_Id;
      Full : Node_Id;

      procedure Mark_Frozen (N : Node_Id) is
         Rec : Node_Rec;
      begin
         if Node_Valid (N) then
            Rec := Get_Node (N);
            if not Rec.Is_Frozen then
               Rec.Is_Frozen := True;
               Set_Node (N, Rec);
            end if;
         end if;
      end Mark_Frozen;
   begin
      if not Node_Valid (Norm) then
         return;
      end if;

      if Is_Class_Wide (Norm) then
         Mark_Frozen (Norm);
         Freeze_Type (S, Specific_Type_Of (Norm), Cause);
         return;
      end if;

      Base := Base_Type_Decl (Norm);
      Full := Full_Type_Decl (Base);

      if not Node_Valid (Base) then
         return;
      end if;

      --  RM 13.14(17): A type shall be completely defined before it is frozen.
      if not Node_Valid (Full)
        or else ((Get_Node (Full).Decl_Kind = An_Incomplete_Type_Declaration or else Get_Node (Full).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Full).Decl_Kind = A_Private_Extension_Declaration)
                 and then not Node_Valid (Get_Node (Full).Sem_Body))
      then
         declare
            Err_N : Node_Id := Norm;
         begin
            if Node_Valid (Cause) then
               Err_N := Cause;
            end if;
            Sem_Error
              (S,
               Err_N,
               "type '" & Decl_Name_Str (Base)
               & "' cannot be frozen before its full declaration (RM 13.14(17))");
         end;
         return;
      end if;

      --  Already frozen (cycle guard for recursive types)
      if Get_Node (Base).Is_Frozen
        and then (not Node_Valid (Full) or else Get_Node (Full).Is_Frozen)
      then
         Mark_Frozen (Norm);
         return;
      end if;

      Mark_Frozen (Norm);
      Mark_Frozen (Base);
      if Node_Valid (Full) then
         Mark_Frozen (Full);
      end if;

      --  RM 13.14(14-15): Freezing a type freezes any subprograms specified
      --  for its stream attributes ('Read, 'Write, 'Input, 'Output).
      declare
         procedure Freeze_Stream_Subps (T : Node_Id) is
         begin
            if Node_Valid (T) and then Has_Sem (T) then
               declare
                  TI : constant Sem_Info_Rec := Get_Sem (S, T);
               begin
                  if Node_Valid (TI.Stream_Read) then
                     Mark_Frozen (TI.Stream_Read);
                  end if;
                  if Node_Valid (TI.Stream_Write) then
                     Mark_Frozen (TI.Stream_Write);
                  end if;
                  if Node_Valid (TI.Stream_Input) then
                     Mark_Frozen (TI.Stream_Input);
                  end if;
                  if Node_Valid (TI.Stream_Output) then
                     Mark_Frozen (TI.Stream_Output);
                  end if;
                  if Node_Valid (TI.CW_Stream_Read) then
                     Mark_Frozen (TI.CW_Stream_Read);
                  end if;
                  if Node_Valid (TI.CW_Stream_Write) then
                     Mark_Frozen (TI.CW_Stream_Write);
                  end if;
                  if Node_Valid (TI.CW_Stream_Input) then
                     Mark_Frozen (TI.CW_Stream_Input);
                  end if;
                  if Node_Valid (TI.CW_Stream_Output) then
                     Mark_Frozen (TI.CW_Stream_Output);
                  end if;
               end;
            end if;
         end Freeze_Stream_Subps;
      begin
         Freeze_Stream_Subps (Base);
         if Node_Valid (Full) and then Full /= Base then
            Freeze_Stream_Subps (Full);
         end if;
      end;

      --  Mark cached class-wide type frozen if present
      declare
         Extra : constant Node_Id := Get_Node (Base).Sem_Extra;
      begin
         if Node_Valid (Extra) and then Get_Node (Extra).Is_Class_Wide then
            Mark_Frozen (Extra);
         end if;
      end;

      --  RM 13.14(15): freezing a derived type freezes its parent type;
      --  freezing a composite type freezes its component and index types.
      --  (Note: freezing an access type does NOT freeze its designated type!)
      if Node_Valid (Full) then
         if Is_Derived_Decl (Full) then
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Full);
            begin
               if Node_Valid (Par) then
                  Freeze_Type (S, Par, Cause);
               end if;
            end;
         end if;

         if Is_Array (Full) then
            declare
               CT : constant Node_Id := Array_Component_Type (Full);
            begin
               if Node_Valid (CT) then
                  Freeze_Type (S, CT, Cause);
               end if;
            end;
            for D in 1 .. Array_Dimensions (Full) loop
               declare
                  IT : constant Node_Id := Array_Index_Type (Full, D);
               begin
                  if Node_Valid (IT) then
                     Freeze_Type (S, IT, Cause);
                  end if;
               end;
            end loop;
         elsif Is_Record (Full) then
            declare
               Def : constant Node_Id := Get_Node (Full).C2;
            begin
               if Node_Valid (Def) then
                  declare
                     DR : constant Node_Rec := Get_Node (Def);
                  begin
                     if DR.Def_Kind = A_Type_Definition then
                        if (DR.Type_Kind = A_Record_Type_Definition or else DR.Type_Kind = A_Tagged_Record_Type_Definition)
                        then
                           Freeze_Record_Components (S, DR.C1, Cause);
                        elsif DR.Type_Kind =
                          A_Derived_Record_Extension_Definition
                        then
                           Freeze_Record_Components (S, DR.C2, Cause);
                        end if;
                     end if;
                  end;
               end if;
            end;
         end if;

         --  Check abstract completeness at freeze point (RM 3.9.3(4))
         if Is_Tagged (Full) then
            Check_Abstract_Completeness (S, Full);
         end if;

         --  RM 13.13.2(9) / AI95-00195: For a non-abstract limited record extension,
         --  if 'Read (or 'Write) is available for the parent type and not explicitly
         --  specified for the extension, it must be available for every extension component.
         if Is_Limited (Full) and then not Is_Abstract_Type (Full)
           and then Node_Valid (Get_Node (Full).C2)
           and then Get_Node (Get_Node (Full).C2).Def_Kind = A_Type_Definition
           and then Get_Node (Get_Node (Full).C2).Type_Kind = A_Derived_Record_Extension_Definition
         then
            declare
               function Has_Stream_Op
                 (T       : Node_Id;
                  Is_Read : Boolean;
                  Depth   : Natural) return Boolean
               is
                  BT, FT : Node_Id;
               begin
                  if not Node_Valid (T) or else Depth > 24 then
                     return True;
                  end if;
                  if not Is_Limited (T) then
                     return True;
                  end if;
                  BT := Base_Type_Decl (T);
                  FT := Full_Type_Decl (BT);
                  if Node_Valid (BT) and then Has_Sem (BT) then
                     declare
                        BI : constant Sem_Info_Rec := Get_Sem (S, BT);
                     begin
                        if (Is_Read and then Node_Valid (BI.Stream_Read))
                          or else (not Is_Read and then Node_Valid (BI.Stream_Write))
                        then
                           return True;
                        end if;
                     end;
                  end if;
                  if Node_Valid (FT) and then Has_Sem (FT) then
                     declare
                        FI : constant Sem_Info_Rec := Get_Sem (S, FT);
                     begin
                        if (Is_Read and then Node_Valid (FI.Stream_Read))
                          or else (not Is_Read and then Node_Valid (FI.Stream_Write))
                        then
                           return True;
                        end if;
                     end;
                  end if;
                  if Node_Valid (FT) and then Is_Derived_Decl (FT) then
                     declare
                        Par : constant Node_Id := Immediate_Parent_Type (FT);
                     begin
                        if Node_Valid (Par) and then Par /= FT then
                           return Has_Stream_Op (Par, Is_Read, Depth + 1);
                        end if;
                     end;
                  end if;
                  return False;
               end Has_Stream_Op;

               Par      : constant Node_Id := Immediate_Parent_Type (Full);
               Own_Info : constant Sem_Info_Rec := Get_Sem (S, Full);
               Base_Inf : constant Sem_Info_Rec := Get_Sem (S, Base);
               Need_Rd  : constant Boolean :=
                 Node_Valid (Par) and then Has_Stream_Op (Par, True, 0)
                 and then not Node_Valid (Own_Info.Stream_Read)
                 and then not Node_Valid (Base_Inf.Stream_Read);
               Need_Wr  : constant Boolean :=
                 Node_Valid (Par) and then Has_Stream_Op (Par, False, 0)
                 and then not Node_Valid (Own_Info.Stream_Write)
                 and then not Node_Valid (Base_Inf.Stream_Write);
            begin
               if Need_Rd or else Need_Wr then
                  declare
                     Ext_Rec : constant Node_Id := Get_Node (Get_Node (Full).C2).C2;
                     Comps   : Node_Vecs.Vector;
                  begin
                     Collect_Record_Component_Types (Ext_Rec, Comps);
                     for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
                        declare
                           CT : constant Node_Id := Node_Vecs.Element (Comps, CI);
                        begin
                           if Need_Rd and then not Has_Stream_Op (CT, True, 0) then
                              Sem_Error
                                (S, Full,
                                 "limited type extension inherits 'Read but extension component lacks 'Read (RM 13.13.2(9))");
                              exit;
                           elsif Need_Wr and then not Has_Stream_Op (CT, False, 0) then
                              Sem_Error
                                (S, Full,
                                 "limited type extension inherits 'Write but extension component lacks 'Write (RM 13.13.2(9))");
                              exit;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end if;
      end if;
   end Freeze_Type;

   -- =========================================================================
   -- Accessibility Level (RM 3.10.2)
   -- =========================================================================

   function Accessibility_Level (N : Node_Id) return Natural is
      function Acc_Lvl_Impl (Cur_N : Node_Id; Depth : Natural) return Natural is
         Rec   : Node_Rec;
         Cur   : Node_Id;
         Level : Natural := 0;
      begin
         if not Node_Valid (Cur_N) or else Depth > 32 then
            return 0;
         end if;
         Rec := Get_Node (Cur_N);

         if Rec.Elem_Kind = An_Expression then
            case Rec.Expr_Kind is
               when An_Explicit_Dereference =>
                  --  RM 3.10.2(11): level of P.all is level of P's access type
                  if Node_Valid (Rec.C1)
                    and then Node_Valid (Get_Node (Rec.C1).Sem_Type)
                  then
                     return Acc_Lvl_Impl
                       (Base_Type_Decl (Get_Node (Rec.C1).Sem_Type), Depth + 1);
                  end if;

               when A_Selected_Component =>
                  --  Expanded name Pkg.X vs component selection Rec.Field
                  if Node_Valid (Rec.C1) then
                     declare
                        Pref_D : constant Node_Id := Get_Node (Rec.C1).Sem_Decl;
                        Pref_T : constant Node_Id := Get_Node (Rec.C1).Sem_Type;
                     begin
                        if Node_Valid (Pref_D)
                          and then (Get_Node (Pref_D).Decl_Kind = A_Package_Declaration or else Get_Node (Pref_D).Decl_Kind = A_Package_Renaming_Declaration or else Get_Node (Pref_D).Decl_Kind = A_Package_Instantiation)
                        then
                           if Node_Valid (Rec.Sem_Decl) then
                              return Acc_Lvl_Impl (Rec.Sem_Decl, Depth + 1);
                           elsif Node_Valid (Rec.Sem_Def) then
                              return Acc_Lvl_Impl (Decl_Of_Def_Name (Rec.Sem_Def), Depth + 1);
                           end if;
                        elsif Node_Valid (Pref_T) and then Is_Access (Pref_T) then
                           --  Implicit dereference Ptr.Field
                           return Acc_Lvl_Impl (Base_Type_Decl (Pref_T), Depth + 1);
                        else
                           return Acc_Lvl_Impl (Rec.C1, Depth + 1);
                        end if;
                     end;
                  end if;

               when An_Indexed_Component | A_Slice =>
                  if Node_Valid (Rec.C1) then
                     declare
                        Pref_T : constant Node_Id := Get_Node (Rec.C1).Sem_Type;
                     begin
                        if Node_Valid (Pref_T) and then Is_Access (Pref_T) then
                           return Acc_Lvl_Impl (Base_Type_Decl (Pref_T), Depth + 1);
                        end if;
                        return Acc_Lvl_Impl (Rec.C1, Depth + 1);
                     end;
                  end if;

               when A_Parenthesized_Expression =>
                  if Node_Valid (Rec.C1) then
                     return Acc_Lvl_Impl (Rec.C1, Depth + 1);
                  end if;

               when A_Type_Conversion =>
                  if Node_Valid (Rec.C2) then
                     return Acc_Lvl_Impl (Rec.C2, Depth + 1);
                  end if;

               when others =>
                  if Node_Valid (Rec.Sem_Decl) then
                     return Acc_Lvl_Impl (Rec.Sem_Decl, Depth + 1);
                  elsif Node_Valid (Rec.Sem_Def) then
                     return Acc_Lvl_Impl (Decl_Of_Def_Name (Rec.Sem_Def), Depth + 1);
                  end if;
            end case;
         elsif Rec.Elem_Kind = A_Defining_Name then
            declare
               D : constant Node_Id := Decl_Of_Def_Name (Cur_N);
            begin
               if Node_Valid (D) and then D /= Cur_N then
                  return Acc_Lvl_Impl (D, Depth + 1);
               end if;
            end;
         elsif Rec.Elem_Kind = A_Declaration then
            --  RM 3.10.2(16): Accessibility level of a subtype (including generic
            --  formal type aliases) is that of its base type.
            if Rec.Decl_Kind = A_Subtype_Declaration then
               declare
                  BT : constant Node_Id := Base_Type_Decl (Cur_N);
               begin
                  if Node_Valid (BT) and then BT /= Cur_N then
                     return Acc_Lvl_Impl (BT, Depth + 1);
                  end if;
               end;
            --  RM 3.10.2(13): Accessibility level of an object renaming (including
            --  generic formal `in out` objects) is that of the renamed view.
            elsif Rec.Decl_Kind = An_Object_Renaming_Declaration
              and then Node_Valid (Rec.C2)
            then
               return Acc_Lvl_Impl (Rec.C2, Depth + 1);
            end if;
         end if;

         --  Use recorded Sem_Acc_Level when explicitly populated
         if Rec.Sem_Acc_Level > 0 then
            return Rec.Sem_Acc_Level;
         end if;

         --  Otherwise compute static nesting depth of enclosing dynamic masters
         Cur := Rec.Parent;
         for Step in 1 .. 128 loop
            exit when not Node_Valid (Cur);
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Elem_Kind = A_Declaration
                 and then (CR.Decl_Kind = A_Procedure_Body_Declaration or else CR.Decl_Kind = A_Function_Body_Declaration or else CR.Decl_Kind = A_Task_Body_Declaration or else CR.Decl_Kind = An_Entry_Body_Declaration)
               then
                  Level := Level + 1;
               elsif CR.Elem_Kind = A_Statement
                 and then (CR.Stmt_Kind = A_Block_Statement or else CR.Stmt_Kind = An_Accept_Statement)
               then
                  Level := Level + 1;
               end if;
               Cur := CR.Parent;
            end;
         end loop;

         --  Access parameters have deeper dynamic accessibility level (RM 3.10.2(13))
         if Rec.Elem_Kind = A_Declaration
           and then Rec.Decl_Kind = A_Parameter_Specification
           and then Rec.Trait_Kind = An_Access_Definition_Trait
         then
            Level := Level + 1;
         end if;

         return Level;
      end Acc_Lvl_Impl;
   begin
      return Acc_Lvl_Impl (N, 0);
   end Accessibility_Level;

   -- =========================================================================
   -- Predefined Operators (RM 4.5)
   -- =========================================================================

   -- Detect circular non-access composite/derived type definitions (RM 3.2.1 / 3.11.1)
   procedure Check_Circular_Type_Def
     (S         : Sem_Context;
      Type_Decl : Node_Id)
   is
      Start_Full : constant Node_Id := Full_Type_Decl (Type_Decl);
      Visited    : Node_Sets.Set;
      Cycle      : Boolean := False;

      procedure Walk_Dep (Dep : Node_Id);
      procedure Walk_Type (Cur_In : Node_Id);

      procedure Walk_Record_Def (Rec_Def : Node_Id) is
         Comps : Node_Vecs.Vector;
      begin
         Collect_Record_Component_Types (Rec_Def, Comps);
         for CI in Node_Vecs.First_Index (Comps) .. Node_Vecs.Last_Index (Comps) loop
            exit when Cycle;
            Walk_Dep (Node_Vecs.Element (Comps, CI));
         end loop;
      end Walk_Record_Def;

      procedure Walk_Dep (Dep : Node_Id) is
         Dep_Full : constant Node_Id := Full_Type_Decl (Dep);
      begin
         if Cycle or else not Node_Valid (Dep_Full) then
            return;
         end if;
         if Is_Access (Dep_Full) or else Is_Incomplete (Dep_Full) then
            return;
         end if;
         if Dep_Full = Start_Full then
            Cycle := True;
            return;
         end if;
         if not Node_Sets.Contains (Visited, Dep_Full) then
            Node_Sets.Include (Visited, Dep_Full);
            Walk_Type (Dep_Full);
         end if;
      end Walk_Dep;

      procedure Walk_Type (Cur_In : Node_Id) is
         Cur : constant Node_Id := Full_Type_Decl (Cur_In);
      begin
         if Cycle or else not Node_Valid (Cur) then
            return;
         end if;
         if Is_Access (Cur) or else Is_Incomplete (Cur) or else Is_Private_View (Cur) then
            return;
         end if;

         if Is_Derived_Decl (Cur) then
            declare
               Par : constant Node_Id := Immediate_Parent_Type (Cur);
            begin
               if Node_Valid (Par) then
                  Walk_Dep (Par);
                  if Cycle then
                     return;
                  end if;
               end if;
            end;
         end if;

         if Is_Array (Cur) then
            declare
               CT : constant Node_Id := Array_Component_Type (Cur);
            begin
               if Node_Valid (CT) then
                  Walk_Dep (CT);
                  if Cycle then
                     return;
                  end if;
               end if;
            end;
         elsif Is_Record (Cur) then
            declare
               Def : constant Node_Id := Get_Node (Cur).C2;
            begin
               if Node_Valid (Def) then
                  declare
                     DR : constant Node_Rec := Get_Node (Def);
                  begin
                     if DR.Def_Kind = A_Type_Definition then
                        if (DR.Type_Kind = A_Record_Type_Definition or else DR.Type_Kind = A_Tagged_Record_Type_Definition)
                        then
                           Walk_Record_Def (DR.C1);
                        elsif DR.Type_Kind = A_Derived_Record_Extension_Definition then
                           Walk_Record_Def (DR.C2);
                        end if;
                     end if;
                  end;
               end if;
            end;
         end if;
      end Walk_Type;
   begin
      if not Node_Valid (Start_Full)
        or else Get_Node (Start_Full).Decl_Kind /= An_Ordinary_Type_Declaration
        or else Is_Access (Start_Full)
      then
         return;
      end if;

      if not (Is_Array (Start_Full)
              or else Is_Record (Start_Full)
              or else Is_Derived_Decl (Start_Full))
      then
         return;
      end if;

      Walk_Type (Start_Full);
      if Cycle then
         Sem_Error
           (S, Start_Full,
            "circular type definition involving '"
            & Decl_Name_Str (Start_Full) & "' (RM 3.2.1)");
      end if;
   end Check_Circular_Type_Def;

   procedure Create_Predefined_Ops
     (S         : Sem_Context;
      Type_Decl : Node_Id)
   is
      T      : Node_Id;
      TR     : Node_Rec;
      Def_N  : Node_Id;
      Bool_T : Node_Id;
      Int_T  : Node_Id;
      Ops    : Node_Vecs.Vector;

      procedure Add_Op
        (Op_Img : String;
         Op_K   : Operator_Kinds;
         P1_T   : Node_Id;
         P2_T   : Node_Id; -- Nil_Node_Id for unary
         Ret_T  : Node_Id)
      is
         Fn     : Node_Id;
         FR     : Node_Rec;
         Def_Op : Node_Id;
         DR     : Node_Rec;
         Params : Node_Vecs.Vector;

         function Make_Param (Nm : String; PT : Node_Id) return Node_Id is
            P   : constant Node_Id := New_Node (TR.Unit, A_Declaration, TR.Span);
            PR  : Node_Rec := Get_Node (P);
            DN  : constant Node_Id := New_Node (TR.Unit, A_Defining_Name, TR.Span);
            DNR : Node_Rec := Get_Node (DN);
         begin
            DNR.Def_Name_Kind       := A_Defining_Identifier;
            DNR.Name                := Intern (Nm);
            DNR.Parent              := P;
            DNR.Sem_Decl            := P;
            DNR.Sem_Type            := PT;
            DNR.Is_Part_Of_Implicit := True;
            DNR.Is_Predefined       := True;
            Set_Node (DN, DNR);

            PR.Decl_Kind           := A_Parameter_Specification;
            PR.Decl_Origin         := An_Implicit_Predefined_Declaration;
            PR.Mode_Kind           := An_In_Mode;
            PR.Parent              := Fn;
            PR.L1                  := Make_List_1 (DN, Parent => P);
            PR.C1                  := Make_Type_Ref_Expr (TR.Unit, TR.Span, PT, P);
            PR.Sem_Type            := PT;
            PR.Is_Part_Of_Implicit := True;
            PR.Is_Predefined       := True;
            Set_Node (P, PR);
            return P;
         end Make_Param;
      begin
         if not Node_Valid (P1_T) or else not Node_Valid (Ret_T) then
            return;
         end if;

         Fn     := New_Node (TR.Unit, A_Declaration, TR.Span);
         Def_Op := New_Node (TR.Unit, A_Defining_Name, TR.Span);

         DR := Get_Node (Def_Op);
         DR.Def_Name_Kind       := A_Defining_Operator_Symbol;
         DR.Op_Kind             := Op_K;
         DR.Name                := Intern ("""" & Op_Img & """");
         DR.Parent              := Fn;
         DR.Sem_Decl            := Fn;
         DR.Sem_Type            := Ret_T;
         DR.Is_Part_Of_Implicit := True;
         DR.Is_Predefined       := True;
         Set_Node (Def_Op, DR);

         if Node_Valid (P2_T) then
            Node_Vecs.Append (Params, Make_Param ("Left", P1_T));
            Node_Vecs.Append (Params, Make_Param ("Right", P2_T));
         else
            Node_Vecs.Append (Params, Make_Param ("Right", P1_T));
         end if;

         FR := Get_Node (Fn);
         FR.Decl_Kind           := A_Function_Declaration;
         FR.Decl_Origin         := An_Implicit_Predefined_Declaration;
         FR.Parent              := TR.Parent;
         FR.L1                  := Make_List_1 (Def_Op, Parent => Fn);
         FR.L2                  := Make_List (Params, Parent => Fn);
         FR.C1                  := Make_Type_Ref_Expr (TR.Unit, TR.Span, Ret_T, Fn);
         FR.Sem_Type            := Ret_T;
         FR.Sem_Acc_Level       := TR.Sem_Acc_Level;
         FR.Is_Part_Of_Implicit := True;
         FR.Is_Predefined       := True;
         Set_Node (Fn, FR);

         Node_Vecs.Append (Ops, Fn);

         if not Scope_Vecs.Is_Empty (S.Scopes) then
            A95_Sem.Scopes.Enter_Decl
              (S, Def_Op, Allow_Over => True, Check_Homo => True);
         end if;
      end Add_Op;
   begin
      if not Node_Valid (Type_Decl) then
         return;
      end if;

      Check_Circular_Type_Def (S, Type_Decl);

      T  := Base_Type_Decl (Type_Decl);
      TR := Get_Node (T);

      --  Predefined ops are declared only for type declarations, not subtypes or incomplete views
      if TR.Elem_Kind /= A_Declaration
        or else (TR.Decl_Kind = A_Subtype_Declaration or else TR.Decl_Kind = An_Incomplete_Type_Declaration)
      then
         return;
      end if;

      --  Avoid recreating operators if already attached to type definition L5
      Def_N := TR.C2;
      if Node_Valid (Def_N) and then List_Length (Get_Node (Def_N).L5) > 0 then
         return;
      end if;

      Bool_T := S.Std.Boolean_Decl;
      if not Node_Valid (Bool_T) and then To_Lower (Decl_Name_Str (T)) = "boolean" then
         Bool_T := T;
      end if;
      Int_T := S.Std.Integer_Decl;
      if not Node_Valid (Int_T) and then To_Lower (Decl_Name_Str (T)) = "integer" then
         Int_T := T;
      end if;

      --  1. Equality operators "=" and "/=" for all non-limited types (RM 4.5.2)
      --     (Skip if a non-limited partial view already declared "=" and "/=" in scope)
      declare
         Part : constant Node_Id := Partner_View (T);
         Has_Part_Eq : constant Boolean :=
           Node_Valid (Part)
           and then (Get_Node (Part).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Part).Decl_Kind = A_Private_Extension_Declaration)
           and then not Is_Limited (Part)
           and then Node_Valid (Get_Node (Part).C2)
           and then List_Length (Get_Node (Get_Node (Part).C2).L5) > 0;
      begin
         if not Is_Limited (T)
           and then Node_Valid (Bool_T)
           and then not Has_Part_Eq
         then
            Add_Op ("=",  An_Equal_Operator,    T, T, Bool_T);
            Add_Op ("/=", A_Not_Equal_Operator, T, T, Bool_T);
         end if;
      end;

      --  2. Ordering relational operators for scalar & 1D discrete array types (RM 4.5.2)
      --     RM 7.3.1(3): Do not expose full-view scalar/discrete/boolean/numeric ops when
      --     T (or its derived parent or array component type) is an opaque private view here.
      declare
         T_Opaque    : constant Boolean := Is_Opaque_Private_In_View (S, T);
         Comp_Opaque : constant Boolean :=
           Is_Array (T) and then Is_Opaque_Private_In_View (S, Array_Component_Type (T));
      begin
         if not T_Opaque and then Node_Valid (Bool_T)
           and then (Is_Scalar (T)
                     or else (Is_Array (T)
                              and then not Comp_Opaque
                              and then Array_Dimensions (T) = 1
                              and then Is_Discrete (Array_Component_Type (T))))
         then
            Add_Op ("<",  A_Less_Than_Operator,             T, T, Bool_T);
            Add_Op ("<=", A_Less_Than_Or_Equal_Operator,    T, T, Bool_T);
            Add_Op (">",  A_Greater_Than_Operator,          T, T, Bool_T);
            Add_Op (">=", A_Greater_Than_Or_Equal_Operator, T, T, Bool_T);
         end if;

         --  3. Logical / bitwise operators for Boolean, modular, & 1D Boolean arrays (RM 4.5.1, 4.5.6)
         if not T_Opaque
           and then (Is_Boolean_Type (S, T)
                     or else Is_Modular_Integer (T)
                     or else (Is_Array (T)
                              and then not Comp_Opaque
                              and then Array_Dimensions (T) = 1
                              and then Is_Boolean_Type (S, Array_Component_Type (T))))
         then
            Add_Op ("and", An_And_Operator, T, T, T);
            Add_Op ("or",  An_Or_Operator,  T, T, T);
            Add_Op ("xor", An_Xor_Operator, T, T, T);
            Add_Op ("not", A_Not_Operator,  T, Nil_Node_Id, T);
         end if;

         --  4. Arithmetic operators for numeric types (RM 4.5.3 - 4.5.6)
         if not T_Opaque and then Is_Numeric (T) then
            Add_Op ("+",   A_Plus_Operator,        T, T, T);
            Add_Op ("-",   A_Minus_Operator,       T, T, T);
            Add_Op ("+",   A_Unary_Plus_Operator,  T, Nil_Node_Id, T);
            Add_Op ("-",   A_Unary_Minus_Operator, T, Nil_Node_Id, T);
            Add_Op ("abs", An_Abs_Operator,        T, Nil_Node_Id, T);

            if Is_Integer (T) then
               Add_Op ("*",   A_Multiply_Operator, T, T, T);
               Add_Op ("/",   A_Divide_Operator,   T, T, T);
               Add_Op ("rem", A_Rem_Operator,      T, T, T);
               Add_Op ("mod", A_Mod_Operator,      T, T, T);
               if Node_Valid (Int_T) then
                  Add_Op ("**", An_Exponentiate_Operator, T, Int_T, T);
               end if;
            elsif Is_Floating_Point (T)
              or else Is_Universal_Real (S, T)
              or else (Node_Valid (S.Std.Root_Real_Decl)
                       and then T = S.Std.Root_Real_Decl)
            then
               Add_Op ("*", A_Multiply_Operator, T, T, T);
               Add_Op ("/", A_Divide_Operator,   T, T, T);
               if Node_Valid (Int_T) then
                  Add_Op ("**", An_Exponentiate_Operator, T, Int_T, T);
               end if;
            elsif Is_Fixed_Point (T) and then not Is_Universal_Fixed (S, T) then
               if Node_Valid (Int_T) then
                  Add_Op ("*", A_Multiply_Operator, T, Int_T, T);
                  Add_Op ("*", A_Multiply_Operator, Int_T, T, T);
                  Add_Op ("/", A_Divide_Operator,   T, Int_T, T);
               end if;
               -- RM 4.5.5(18-19): Fixed-point "*" and "/" returning universal_fixed are
               -- declared once in Standard on universal_fixed (not duplicated per type T).
            end if;
         end if;
      end;

      --  5. Concatenation "&" for 1D array types (RM 4.5.3(4))
      if Is_Array (T) and then Array_Dimensions (T) = 1 then
         declare
            Comp_T : constant Node_Id := Array_Component_Type (T);
         begin
            Add_Op ("&", A_Concatenate_Operator, T, T, T);
            if Node_Valid (Comp_T) then
               Add_Op ("&", A_Concatenate_Operator, T, Comp_T, T);
               Add_Op ("&", A_Concatenate_Operator, Comp_T, T, T);
               Add_Op ("&", A_Concatenate_Operator, Comp_T, Comp_T, T);
            end if;
         end;
      end if;

      --  Attach predefined operator list to type definition L5 for ASIS queries
      if Node_Valid (Def_N) and then not Node_Vecs.Is_Empty (Ops) then
         declare
            Def_Rec : Node_Rec := Get_Node (Def_N);
         begin
            Def_Rec.L5 := Make_List (Ops, Parent => Def_N);
            Set_Node (Def_N, Def_Rec);
         end;
      end if;
   end Create_Predefined_Ops;

   -- =========================================================================
   -- Static Scalar Bounds Computation (RM 4.9)
   -- =========================================================================

   function Coerce_Real_SV (V : Static_Val) return Static_Val is
   begin
      if V.Kind = SV_Int then
         return Make_SV_Real (From_Big_Int (V.Int_Val));
      end if;
      return V;
   end Coerce_Real_SV;

   -- Compute power-of-2 Small <= Delta (RM 3.5.9(8))
   function Default_Binary_Small (Delta_V : Univ_Real) return Univ_Real is
      Two   : constant Univ_Real := From_I64_Real (2);
      Half  : constant Univ_Real := Make_Real (One, From_I64 (2));
      Small : Univ_Real := Real_One;
   begin
      if Is_Zero (Delta_V) or else Is_Neg (Delta_V) then
         return Real_One;
      end if;
      if Delta_V >= Real_One then
         for I in 1 .. 256 loop
            exit when Small * Two > Delta_V;
            Small := Small * Two;
         end loop;
      else
         for I in 1 .. 256 loop
            exit when Small <= Delta_V;
            Small := Small * Half;
         end loop;
      end if;
      return Small;
   end Default_Binary_Small;

   -- Compute decimal scale such that Delta = 10**(-Scale)
   function Compute_Decimal_Scale (Delta_V : Univ_Real) return Integer is
      Ten   : constant Univ_Real := From_I64_Real (10);
      Tenth : constant Univ_Real := Make_Real (One, From_I64 (10));
      Cur   : Univ_Real := Real_One;
      Scale : Integer := 0;
   begin
      if Is_Zero (Delta_V) or else Is_Neg (Delta_V) then
         return 0;
      end if;
      if Delta_V < Real_One then
         for I in 1 .. 64 loop
            exit when Cur <= Delta_V;
            Cur   := Cur * Tenth;
            Scale := Scale + 1;
         end loop;
      elsif Delta_V > Real_One then
         for I in 1 .. 64 loop
            exit when Cur >= Delta_V;
            Cur   := Cur * Ten;
            Scale := Scale - 1;
         end loop;
      end if;
      return Scale;
   end Compute_Decimal_Scale;

   procedure Eval_Range_Into
     (S         : Sem_Context;
      Rng_Node  : Node_Id;
      As_Real   : Boolean;
      Info      : in out Sem_Info_Rec;
      Is_Static : out Boolean)
   is
      RR : Node_Rec;
   begin
      Is_Static := False;
      Info.Has_Static_Lo := False;
      Info.Has_Static_Hi := False;
      if not Node_Valid (Rng_Node) then
         return;
      end if;
      RR := Get_Node (Rng_Node);

      if (RR.Def_Kind = A_Constraint
          and then RR.Constraint_Kind = A_Simple_Expression_Range)
        or else ((RR.Def_Kind = A_Discrete_Subtype_Definition or else RR.Def_Kind = A_Discrete_Range)
                 and then RR.Disc_Range_Kind = A_Discrete_Simple_Expression_Range)
      then
         declare
            Lo_V : Static_Val := A95_Sem.Exprs.Eval_Static (S, RR.C1);
            Hi_V : Static_Val := A95_Sem.Exprs.Eval_Static (S, RR.C2);
         begin
            if As_Real then
               Lo_V := Coerce_Real_SV (Lo_V);
               Hi_V := Coerce_Real_SV (Hi_V);
            end if;
            if Lo_V.Kind /= SV_None and then Hi_V.Kind /= SV_None then
               Info.Has_Static_Lo := True;
               Info.Static_Lo     := Lo_V;
               Info.Has_Static_Hi := True;
               Info.Static_Hi     := Hi_V;
               Is_Static          := True;
            else
               Info.Has_Static_Lo := False;
               Info.Has_Static_Hi := False;
               Is_Static          := False;
            end if;
         end;
      elsif (RR.Def_Kind = A_Constraint
             and then RR.Constraint_Kind = A_Range_Attribute_Reference)
        or else ((RR.Def_Kind = A_Discrete_Subtype_Definition or else RR.Def_Kind = A_Discrete_Range)
                 and then RR.Disc_Range_Kind =
                   A_Discrete_Range_Attribute_Reference)
      then
         declare
            Attr : constant Node_Id := RR.C3;
            Pref : Node_Id;
            PT   : Node_Id;
         begin
            if Node_Valid (Attr) then
               Pref := Get_Node (Attr).C1;
               PT   := Resolve_Type_Node (Pref);
               if Node_Valid (PT) and then Has_Sem (PT) then
                  declare
                     PI : constant Sem_Info_Rec := Get_Sem (S, PT);
                  begin
                     if PI.Has_Static_Lo and then PI.Has_Static_Hi then
                        Info.Has_Static_Lo := True;
                        Info.Has_Static_Hi := True;
                        Info.Static_Lo     := PI.Static_Lo;
                        Info.Static_Hi     := PI.Static_Hi;
                        Is_Static          := True;
                     end if;
                  end;
               end if;
            end if;
         end;
      end if;
   end Eval_Range_Into;

   procedure Copy_Scalar_Sem (From_Info : Sem_Info_Rec; To_Info : in out Sem_Info_Rec) is
   begin
      if From_Info.Has_Static_Lo then
         To_Info.Has_Static_Lo := True;
         To_Info.Static_Lo     := From_Info.Static_Lo;
      end if;
      if From_Info.Has_Static_Hi then
         To_Info.Has_Static_Hi := True;
         To_Info.Static_Hi     := From_Info.Static_Hi;
      end if;
      if From_Info.Has_Modulus then
         To_Info.Has_Modulus := True;
         To_Info.Modulus     := From_Info.Modulus;
      end if;
      if From_Info.Digits_Val > 0 then
         To_Info.Digits_Val := From_Info.Digits_Val;
      end if;
      if From_Info.Has_Delta then
         To_Info.Has_Delta := True;
         To_Info.Delta_Val := From_Info.Delta_Val;
      end if;
      if From_Info.Has_Small then
         To_Info.Has_Small := True;
         To_Info.Small_Val := From_Info.Small_Val;
      end if;
      if From_Info.Is_Decimal then
         To_Info.Is_Decimal := True;
         To_Info.Scale_Val  := From_Info.Scale_Val;
      end if;
   end Copy_Scalar_Sem;

   procedure Compute_Static_Bounds
     (S         : Sem_Context;
      Type_Decl : Node_Id)
   is
      Rec       : Node_Rec;
      Info      : Sem_Info_Rec;
      Is_Static : Boolean := False;
   begin
      if not Node_Valid (Type_Decl) then
         return;
      end if;
      Rec := Get_Node (Type_Decl);
      if Rec.Elem_Kind /= A_Declaration or else Rec.Is_Class_Wide then
         return;
      end if;

      Info := Get_Sem (S, Type_Decl);

      if Rec.Decl_Kind = An_Ordinary_Type_Declaration and then Node_Valid (Rec.C2) then
         declare
            DR : constant Node_Rec := Get_Node (Rec.C2);
         begin
            if DR.Def_Kind = A_Type_Definition then
               case DR.Type_Kind is
                  when An_Enumeration_Type_Definition =>
                     declare
                        Cnt : constant Natural := List_Length (DR.L1);
                     begin
                        if Cnt > 0 then
                           Info.Has_Static_Lo := True;
                           Info.Has_Static_Hi := True;
                           Info.Static_Lo     := Make_SV_Enum (0);
                           Info.Static_Hi     := Make_SV_Enum (Integer_64 (Cnt - 1));
                           Rec.Is_Static_Subtype := True;
                        elsif Node_Valid (S.Std.Character_Decl)
                          and then Type_Decl = S.Std.Character_Decl
                        then
                           Info.Has_Static_Lo := True;
                           Info.Has_Static_Hi := True;
                           Info.Static_Lo     := Make_SV_Enum (0);
                           Info.Static_Hi     := Make_SV_Enum (255);
                           Rec.Is_Static_Subtype := True;
                        elsif Node_Valid (S.Std.Wide_Char_Decl)
                          and then Type_Decl = S.Std.Wide_Char_Decl
                        then
                           Info.Has_Static_Lo := True;
                           Info.Has_Static_Hi := True;
                           Info.Static_Lo     := Make_SV_Enum (0);
                           Info.Static_Hi     := Make_SV_Enum (65535);
                           Rec.Is_Static_Subtype := True;
                        end if;
                     end;

                  when A_Signed_Integer_Type_Definition =>
                     declare
                        Rng : Node_Id := DR.C2;
                     begin
                        if Node_Valid (DR.C1) then
                           Rng := DR.C1;
                        end if;
                        if Node_Valid (Rng) then
                           Eval_Range_Into
                             (S, Rng, As_Real => False, Info => Info,
                              Is_Static => Is_Static);
                           Rec.Is_Static_Subtype := Is_Static;
                        end if;
                     end;

                  when A_Modular_Type_Definition =>
                     declare
                        Mod_V : Static_Val;
                     begin
                        if not Info.Has_Modulus and then Node_Valid (DR.C1) then
                           Mod_V := A95_Sem.Exprs.Eval_Static (S, DR.C1);
                           if Mod_V.Kind = SV_Int and then Mod_V.Int_Val > Zero then
                              Info.Has_Modulus := True;
                              Info.Modulus     := Mod_V.Int_Val;
                           end if;
                        end if;
                        if Info.Has_Modulus and then Info.Modulus > Zero then
                           Info.Has_Static_Lo := True;
                           Info.Has_Static_Hi := True;
                           Info.Static_Lo     := Make_SV_Int (Zero);
                           Info.Static_Hi     := Make_SV_Int (Info.Modulus - One);
                           Rec.Is_Static_Subtype := True;
                        end if;
                     end;

                  when A_Floating_Point_Definition =>
                     if Info.Digits_Val = 0 and then Node_Valid (DR.C1) then
                        declare
                           DV : constant Static_Val :=
                             A95_Sem.Exprs.Eval_Static (S, DR.C1);
                        begin
                           if DV.Kind = SV_Int
                             and then Fits_I64 (DV.Int_Val)
                             and then To_I64 (DV.Int_Val) > 0
                           then
                              Info.Digits_Val := Natural (To_I64 (DV.Int_Val));
                           end if;
                        end;
                     end if;
                     if Node_Valid (DR.C2) then
                        Eval_Range_Into
                          (S, DR.C2, As_Real => True, Info => Info,
                           Is_Static => Is_Static);
                        Rec.Is_Static_Subtype := Is_Static;
                     else
                        if not (Info.Has_Static_Lo and then Info.Has_Static_Hi) then
                           declare
                              Max_F : IEEE_Float_64 := 1.7976931348623157E+308;
                              Max_R : Univ_Real;
                           begin
                              if Info.Digits_Val > 0 and then Info.Digits_Val <= 6 then
                                 Max_F := 3.4028234663852886E+38;
                              end if;
                              Max_R := From_F64 (Max_F);
                              Info.Has_Static_Lo := True;
                              Info.Has_Static_Hi := True;
                              Info.Static_Lo     := Make_SV_Real (-Max_R);
                              Info.Static_Hi     := Make_SV_Real (Max_R);
                           end;
                        end if;
                        Rec.Is_Static_Subtype := True;
                     end if;

                  when An_Ordinary_Fixed_Point_Definition =>
                     if not Info.Has_Delta and then Node_Valid (DR.C1) then
                        declare
                           DV : constant Static_Val :=
                             Coerce_Real_SV (A95_Sem.Exprs.Eval_Static (S, DR.C1));
                        begin
                           if DV.Kind = SV_Real and then DV.Real_Val > Real_Zero then
                              Info.Has_Delta := True;
                              Info.Delta_Val := DV.Real_Val;
                           end if;
                        end;
                     end if;
                     if Info.Has_Delta and then not Info.Has_Small then
                        Info.Has_Small := True;
                        Info.Small_Val := Default_Binary_Small (Info.Delta_Val);
                     end if;
                     if Node_Valid (DR.C2) then
                        Eval_Range_Into
                          (S, DR.C2, As_Real => True, Info => Info,
                           Is_Static => Is_Static);
                        Rec.Is_Static_Subtype := Is_Static;
                     end if;

                  when A_Decimal_Fixed_Point_Definition =>
                     Info.Is_Decimal := True;
                     if not Info.Has_Delta and then Node_Valid (DR.C1) then
                        declare
                           DV : constant Static_Val :=
                             Coerce_Real_SV (A95_Sem.Exprs.Eval_Static (S, DR.C1));
                        begin
                           if DV.Kind = SV_Real and then DV.Real_Val > Real_Zero then
                              Info.Has_Delta := True;
                              Info.Delta_Val := DV.Real_Val;
                           end if;
                        end;
                     end if;
                     if Info.Has_Delta then
                        if not Info.Has_Small then
                           Info.Has_Small := True;
                           Info.Small_Val := Info.Delta_Val;
                        end if;
                        Info.Scale_Val := Compute_Decimal_Scale (Info.Delta_Val);
                     end if;

                     --  Digits expression may be in C3 or C2 (when An_Expression)
                     declare
                        Dig_N : Node_Id := Nil_Node_Id;
                        Rng_N : Node_Id := Nil_Node_Id;
                     begin
                        if Node_Valid (DR.C3)
                          and then Get_Node (DR.C3).Elem_Kind = An_Expression
                        then
                           Dig_N := DR.C3;
                           if Node_Valid (DR.C2)
                             and then Get_Node (DR.C2).Elem_Kind = A_Definition
                           then
                              Rng_N := DR.C2;
                           end if;
                        elsif Node_Valid (DR.C2)
                          and then Get_Node (DR.C2).Elem_Kind = An_Expression
                        then
                           Dig_N := DR.C2;
                           if Node_Valid (DR.C3)
                             and then Get_Node (DR.C3).Elem_Kind = A_Definition
                           then
                              Rng_N := DR.C3;
                           end if;
                        end if;

                        if Info.Digits_Val = 0 and then Node_Valid (Dig_N) then
                           declare
                              DV : constant Static_Val :=
                                A95_Sem.Exprs.Eval_Static (S, Dig_N);
                           begin
                              if DV.Kind = SV_Int
                                and then Fits_I64 (DV.Int_Val)
                                and then To_I64 (DV.Int_Val) > 0
                              then
                                 Info.Digits_Val := Natural (To_I64 (DV.Int_Val));
                              end if;
                           end;
                        end if;

                        if Node_Valid (Rng_N) then
                           Eval_Range_Into
                             (S, Rng_N, As_Real => True, Info => Info,
                              Is_Static => Is_Static);
                           Rec.Is_Static_Subtype := Is_Static;
                        elsif Info.Has_Delta and then Info.Digits_Val > 0 then
                           --  RM 3.5.9(10): default range +/-(10**Digits - 1) * Delta
                           declare
                              Max_Mant : constant Big_Int :=
                                (From_I64 (10) ** Info.Digits_Val) - One;
                              Max_R    : constant Univ_Real :=
                                From_Big_Int (Max_Mant) * Info.Delta_Val;
                           begin
                              Info.Has_Static_Lo := True;
                              Info.Has_Static_Hi := True;
                              Info.Static_Lo     := Make_SV_Real (-Max_R);
                              Info.Static_Hi     := Make_SV_Real (Max_R);
                              Rec.Is_Static_Subtype := True;
                           end;
                        end if;
                     end;

                  when A_Derived_Type_Definition =>
                     declare
                        Par_T : constant Node_Id := Immediate_Parent_Type (Type_Decl);
                        SI    : constant Node_Id := DR.C1;
                     begin
                        if Node_Valid (Par_T) then
                           if Has_Sem (Par_T) then
                              Copy_Scalar_Sem (Get_Sem (S, Par_T), Info);
                           end if;
                           Rec.Is_Static_Subtype := Get_Node (Par_T).Is_Static_Subtype;
                        end if;
                        if Node_Valid (SI)
                          and then Get_Node (SI).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (SI).C2)
                        then
                           declare
                              Constr : constant Node_Id  := Get_Node (SI).C2;
                              CR     : constant Node_Rec := Get_Node (Constr);
                           begin
                              if (CR.Constraint_Kind = A_Simple_Expression_Range or else CR.Constraint_Kind = A_Range_Attribute_Reference)
                              then
                                 Eval_Range_Into
                                   (S, Constr, As_Real => Is_Real (Type_Decl),
                                    Info => Info, Is_Static => Is_Static);
                                 Rec.Is_Static_Subtype :=
                                   Is_Static
                                   and then (not Node_Valid (Par_T)
                                             or else Get_Node (Par_T).Is_Static_Subtype);
                                 if not Rec.Is_Static_Subtype then
                                    Info.Has_Static_Lo := False;
                                    Info.Has_Static_Hi := False;
                                 end if;
                              elsif CR.Constraint_Kind = A_Digits_Constraint then
                                 declare
                                    DV : constant Static_Val :=
                                      A95_Sem.Exprs.Eval_Static (S, CR.C1);
                                 begin
                                    if DV.Kind = SV_Int
                                      and then Fits_I64 (DV.Int_Val)
                                      and then To_I64 (DV.Int_Val) > 0
                                    then
                                       Info.Digits_Val :=
                                         Natural (To_I64 (DV.Int_Val));
                                    end if;
                                 end;
                                 if Node_Valid (CR.C2) then
                                    Eval_Range_Into
                                      (S, CR.C2, As_Real => True,
                                       Info => Info, Is_Static => Is_Static);
                                    Rec.Is_Static_Subtype := Is_Static;
                                 end if;
                              elsif CR.Constraint_Kind = A_Delta_Constraint then
                                 declare
                                    DV : constant Static_Val :=
                                      Coerce_Real_SV
                                        (A95_Sem.Exprs.Eval_Static (S, CR.C1));
                                 begin
                                    if DV.Kind = SV_Real
                                      and then DV.Real_Val > Real_Zero
                                    then
                                       Info.Has_Delta := True;
                                       Info.Delta_Val := DV.Real_Val;
                                    end if;
                                 end;
                                 if Node_Valid (CR.C2) then
                                    Eval_Range_Into
                                      (S, CR.C2, As_Real => True,
                                       Info => Info, Is_Static => Is_Static);
                                    Rec.Is_Static_Subtype := Is_Static;
                                 end if;
                              end if;
                           end;
                        end if;
                     end;

                  when others =>
                     return;
               end case;
            end if;
         end;

      elsif Rec.Decl_Kind = A_Subtype_Declaration then
         declare
            Par_T : Node_Id := Unwind_One_Subtype (Type_Decl);
            View  : constant Node_Id := Rec.C2;
         begin
            --  RM 4.9(26), 7.3(5): If parent is a private type whose full view
            --  is visible here, unwrap to the full view so subtypes of completed
            --  private scalar types retain staticness and static bounds.
            if Node_Valid (Par_T)
              and then (Get_Node (Par_T).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Par_T).Decl_Kind = A_Private_Extension_Declaration)
            then
               declare
                  Full_P : constant Node_Id := Full_Type_Decl (Par_T);
                  Pkg_P  : constant Node_Id := Get_Node (Par_T).Parent;
               begin
                  if Node_Valid (Full_P)
                    and then Full_P /= Par_T
                    and then (not Node_Valid (Pkg_P)
                              or else A95_Sem.Scopes.Can_See_Private_Part (S, Pkg_P))
                  then
                     Par_T := Full_P;
                  end if;
               end;
            end if;

            if Node_Valid (Par_T) then
               if Has_Sem (Par_T) then
                  Copy_Scalar_Sem (Get_Sem (S, Par_T), Info);
               end if;
               Rec.Is_Static_Subtype := Get_Node (Par_T).Is_Static_Subtype;
            end if;

            if Node_Valid (View)
              and then Get_Node (View).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (View).C2)
            then
               declare
                  Constr : constant Node_Id  := Get_Node (View).C2;
                  CR     : constant Node_Rec := Get_Node (Constr);
               begin
                  case CR.Constraint_Kind is
                     when A_Simple_Expression_Range |
                          A_Range_Attribute_Reference =>
                        Eval_Range_Into
                          (S, Constr, As_Real => Is_Real (Type_Decl),
                           Info => Info, Is_Static => Is_Static);
                        Rec.Is_Static_Subtype :=
                          Is_Static
                          and then (not Node_Valid (Par_T)
                                    or else Get_Node (Par_T).Is_Static_Subtype);
                        if not Rec.Is_Static_Subtype then
                           Info.Has_Static_Lo := False;
                           Info.Has_Static_Hi := False;
                        end if;

                     when A_Digits_Constraint =>
                        declare
                           DV : constant Static_Val :=
                             A95_Sem.Exprs.Eval_Static (S, CR.C1);
                        begin
                           if DV.Kind = SV_Int
                             and then Fits_I64 (DV.Int_Val)
                             and then To_I64 (DV.Int_Val) > 0
                           then
                              Info.Digits_Val := Natural (To_I64 (DV.Int_Val));
                           end if;
                        end;
                        if Node_Valid (CR.C2) then
                           Eval_Range_Into
                             (S, CR.C2, As_Real => True,
                              Info => Info, Is_Static => Is_Static);
                           Rec.Is_Static_Subtype := Is_Static;
                        end if;

                     when A_Delta_Constraint =>
                        declare
                           DV : constant Static_Val :=
                             Coerce_Real_SV (A95_Sem.Exprs.Eval_Static (S, CR.C1));
                        begin
                           if DV.Kind = SV_Real and then DV.Real_Val > Real_Zero then
                              Info.Has_Delta := True;
                              Info.Delta_Val := DV.Real_Val;
                           end if;
                        end;
                        if Node_Valid (CR.C2) then
                           Eval_Range_Into
                             (S, CR.C2, As_Real => True,
                              Info => Info, Is_Static => Is_Static);
                           Rec.Is_Static_Subtype := Is_Static;
                        end if;

                     when others =>
                        Rec.Is_Static_Subtype := False;
                  end case;
               end;
            end if;
         end;
      else
         return;
      end if;

      Set_Node (Type_Decl, Rec);
      Put_Sem (S, Type_Decl, Info);
   end Compute_Static_Bounds;

   procedure Static_Val_To_Big
     (SV     : A95_Univ.Static_Val;
      Ok     : out Boolean;
      Result : out A95_Univ.Big_Int)
   is
   begin
      case SV.Kind is
         when SV_Int =>
            Ok     := True;
            Result := SV.Int_Val;
         when SV_Enum =>
            Ok     := True;
            Result := From_I64 (SV.Enum_Pos);
         when others =>
            Ok     := False;
            Result := Zero;
      end case;
   end Static_Val_To_Big;

   procedure Get_Discrete_Type_Bounds
     (S      : Sem_Context;
      T_Decl : Node_Id;
      Lo     : out A95_Univ.Big_Int;
      Hi     : out A95_Univ.Big_Int;
      Ok     : out Boolean)
   is
      Cur : Node_Id := Resolve_Type_Node (T_Decl);
   begin
      Lo := Zero;
      Hi := Zero;
      Ok := False;
      for Step in 1 .. 32 loop
         exit when not Node_Valid (Cur);
         if Has_Sem (Cur) then
            declare
               Info     : constant Sem_Info_Rec := Get_Sem (S, Cur);
               Ok1, Ok2 : Boolean;
            begin
               if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                  Static_Val_To_Big (Info.Static_Lo, Ok1, Lo);
                  Static_Val_To_Big (Info.Static_Hi, Ok2, Hi);
                  if Ok1 and then Ok2 then
                     Ok := True;
                     return;
                  end if;
               elsif Info.Has_Modulus then
                  Lo := Zero;
                  Hi := Info.Modulus - One;
                  Ok := True;
                  return;
               end if;
            end;
         end if;

         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            -- Unwrap visible private type/extension to its completion
            if CR.Elem_Kind = A_Declaration
              and then (CR.Decl_Kind = A_Private_Type_Declaration or else CR.Decl_Kind = A_Private_Extension_Declaration)
            then
               if A95_Sem.Scopes.Can_See_Private_Part (S, CR.Parent)
                 and then Node_Valid (CR.Sem_Body)
                 and then CR.Sem_Body /= Cur
               then
                  Cur := CR.Sem_Body;
               else
                  exit;
               end if;
            elsif CR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (CR.C2)
              and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
            then
               declare
                  TR : constant Node_Rec := Get_Node (CR.C2);
               begin
                  if TR.Type_Kind = An_Enumeration_Type_Definition then
                     declare
                        Cnt : constant Natural := List_Length (TR.L1);
                     begin
                        if Cnt > 0 then
                           Lo := Zero;
                           Hi := From_I64 (Integer_64 (Cnt - 1));
                           Ok := True;
                           return;
                        elsif Node_Valid (S.Std.Character_Decl)
                          and then Cur = S.Std.Character_Decl
                        then
                           Lo := Zero;
                           Hi := From_I64 (255);
                           Ok := True;
                           return;
                        elsif Node_Valid (S.Std.Wide_Char_Decl)
                          and then Cur = S.Std.Wide_Char_Decl
                        then
                           Lo := Zero;
                           Hi := From_I64 (65535);
                           Ok := True;
                           return;
                        end if;
                     end;
                     exit;
                  elsif TR.Type_Kind = A_Derived_Type_Definition then
                     -- Only inherit parent bounds when unconstrained (no range constraint on C1)
                     if Node_Valid (TR.C1)
                       and then Get_Node (TR.C1).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (TR.C1).C2)
                     then
                        exit;
                     end if;
                     declare
                        Par : constant Node_Id := Immediate_Parent_Type (Cur);
                     begin
                        exit when not Node_Valid (Par) or else Par = Cur;
                        Cur := Par;
                     end;
                  else
                     exit;
                  end if;
               end;
            elsif CR.Decl_Kind = A_Subtype_Declaration then
               -- Never fall back to parent bounds if this subtype has its own constraint
               -- (e.g. a dynamic range constraint whose static bounds are absent).
               if Node_Valid (CR.C2)
                 and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (CR.C2).C2)
               then
                  exit;
               end if;
               declare
                  Par : constant Node_Id := Unwind_One_Subtype (Cur);
               begin
                  exit when not Node_Valid (Par) or else Par = Cur;
                  Cur := Par;
               end;
            else
               exit;
            end if;
         end;
      end loop;
   end Get_Discrete_Type_Bounds;

   procedure Get_Static_Discrete_Range
     (S         : Sem_Context;
      Rng       : Node_Id;
      Lo        : out A95_Univ.Big_Int;
      Hi        : out A95_Univ.Big_Int;
      Is_Static : out Boolean)
   is
      RRec     : Node_Rec;
      Ok1, Ok2 : Boolean := False;
   begin
      Lo        := Zero;
      Hi        := Zero;
      Is_Static := False;
      if not Node_Valid (Rng) then
         return;
      end if;

      RRec := Get_Node (Rng);
      if RRec.Elem_Kind = A_Definition
        and then (RRec.Def_Kind = A_Discrete_Range or else RRec.Def_Kind = A_Discrete_Subtype_Definition or else RRec.Def_Kind = A_Constraint)
      then
         if RRec.Disc_Range_Kind = A_Discrete_Simple_Expression_Range
           or else RRec.Constraint_Kind = A_Simple_Expression_Range
         then
            declare
               SV_Lo : constant Static_Val := A95_Sem.Exprs.Eval_Static (S, RRec.C1);
               SV_Hi : constant Static_Val := A95_Sem.Exprs.Eval_Static (S, RRec.C2);
            begin
               Static_Val_To_Big (SV_Lo, Ok1, Lo);
               Static_Val_To_Big (SV_Hi, Ok2, Hi);
               Is_Static := Ok1 and then Ok2;
               return;
            end;

         elsif RRec.Disc_Range_Kind = A_Discrete_Subtype_Indication then
            declare
               Mark_T : Node_Id := RRec.Sem_Type;
            begin
               if not Node_Valid (Mark_T) and then Node_Valid (RRec.C1) then
                  Mark_T := Get_Node (RRec.C1).Sem_Type;
               end if;
               if not Is_Static_Subtype_In_View (S, Mark_T) then
                  return;
               end if;
               if Node_Valid (RRec.C2) then
                  Get_Static_Discrete_Range (S, RRec.C2, Lo, Hi, Is_Static);
               else
                  Get_Discrete_Type_Bounds (S, Mark_T, Lo, Hi, Is_Static);
               end if;
               return;
            end;

         elsif RRec.Disc_Range_Kind = A_Discrete_Range_Attribute_Reference
           or else RRec.Constraint_Kind = A_Range_Attribute_Reference
         then
            if Has_Sem (Rng) then
               declare
                  Info : constant Sem_Info_Rec := Get_Sem (S, Rng);
               begin
                  if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                     Static_Val_To_Big (Info.Static_Lo, Ok1, Lo);
                     Static_Val_To_Big (Info.Static_Hi, Ok2, Hi);
                     Is_Static := Ok1 and then Ok2;
                     return;
                  end if;
               end;
            end if;
            if Node_Valid (RRec.C3) and then Has_Sem (RRec.C3) then
               declare
                  Info : constant Sem_Info_Rec := Get_Sem (S, RRec.C3);
               begin
                  if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                     Static_Val_To_Big (Info.Static_Lo, Ok1, Lo);
                     Static_Val_To_Big (Info.Static_Hi, Ok2, Hi);
                     Is_Static := Ok1 and then Ok2;
                     return;
                  end if;
               end;
            end if;
            return;
         end if;
      end if;

      if Has_Sem (Rng) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Rng);
         begin
            if Info.Has_Static_Lo and then Info.Has_Static_Hi then
               Static_Val_To_Big (Info.Static_Lo, Ok1, Lo);
               Static_Val_To_Big (Info.Static_Hi, Ok2, Hi);
               Is_Static := Ok1 and then Ok2;
            end if;
         end;
      end if;
   end Get_Static_Discrete_Range;

end A95_Sem.Types;
