-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 ASIS 2.0 Asis.Definitions implementation backed by
-- Asis.Store.

with A95_Ids; use A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store; use Asis.Store;

package body Asis.Definitions is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   procedure Raise_Inappropriate_Element (Query_Name : Wide_String)
     with No_Return;

   procedure Raise_Inappropriate_Element (Query_Name : Wide_String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Asis.Errors.Value_Error,
         Diagnosis =>
           "Asis.Definitions." & Query_Name & ": inappropriate element");
      raise Asis.Exceptions.ASIS_Inappropriate_Element;
   end Raise_Inappropriate_Element;

   function Get_Def_Node
     (Def        : Asis.Element;
      Query_Name : Wide_String) return Node_Id
   is
      N : constant Node_Id := Elem_Node (Def);
   begin
      if not Node_Valid (N) or else Get_Node (N).Elem_Kind /= A_Definition then
         Raise_Inappropriate_Element (Query_Name);
      end if;
      return N;
   end Get_Def_Node;

   function Filter_Pragmas
     (Slice           : List_Slice;
      Include_Pragmas : Boolean) return Element_List
   is
      Len : constant Natural := List_Length (Slice);
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;
      if Include_Pragmas then
         return List_To_Elems (Slice);
      end if;
      declare
         V : Node_Vecs.Vector;
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (Slice, I);
            begin
               if Node_Valid (Item)
                 and then Get_Node (Item).Elem_Kind /= A_Pragma
               then
                  V.Append (Item);
               end if;
            end;
         end loop;
         return Vec_To_Elems (V);
      end;
   end Filter_Pragmas;

   function Same_Name (A, B : Name_Id) return Boolean is
   begin
      if A = Nil_Name_Id or else B = Nil_Name_Id then
         return False;
      end if;
      if A = B then
         return True;
      end if;
      return To_Lower (Name_Text (A)) = To_Lower (Name_Text (B));
   end Same_Name;

   function Defining_Simple_Name (Def_Node : Node_Id) return Name_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Def_Node) then
         return Nil_Name_Id;
      end if;
      Rec := Get_Node (Def_Node);
      if Rec.Elem_Kind = A_Defining_Name
        and then Rec.Def_Name_Kind = A_Defining_Expanded_Name
        and then Node_Valid (Rec.C2)
      then
         return Get_Node (Rec.C2).Name;
      end if;
      return Rec.Name;
   end Defining_Simple_Name;

   function Decl_Has_Name (Decl_Node : Node_Id; Target : Name_Id) return Boolean is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Decl_Node) or else Target = Nil_Name_Id then
         return False;
      end if;
      Rec := Get_Node (Decl_Node);
      for I in 1 .. List_Length (Rec.L1) loop
         if Same_Name (Defining_Simple_Name (List_Item (Rec.L1, I)), Target) then
            return True;
         end if;
      end loop;
      return False;
   end Decl_Has_Name;

   function Resolve_Name_To_Decl (Expr_Node : Node_Id) return Node_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Expr_Node) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Expr_Node);
      if Node_Valid (Rec.Sem_Decl) then
         return Rec.Sem_Decl;
      end if;
      if Node_Valid (Rec.Sem_Def) then
         declare
            Def_Par : constant Node_Id := Get_Node (Rec.Sem_Def).Parent;
         begin
            if Node_Valid (Def_Par)
              and then Get_Node (Def_Par).Elem_Kind = A_Declaration
            then
               return Def_Par;
            end if;
         end;
      end if;
      if Rec.Elem_Kind = An_Expression then
         if Rec.Expr_Kind = A_Selected_Component and then Node_Valid (Rec.C2) then
            return Resolve_Name_To_Decl (Rec.C2);
         elsif Rec.Expr_Kind = An_Attribute_Reference
           and then Node_Valid (Rec.C1)
         then
            if Node_Valid (Rec.Sem_Type) then
               return Rec.Sem_Type;
            end if;
            return Resolve_Name_To_Decl (Rec.C1);
         end if;
      end if;
      if Node_Valid (Rec.Sem_Type)
        and then Get_Node (Rec.Sem_Type).Elem_Kind = A_Declaration
      then
         return Rec.Sem_Type;
      end if;
      return Nil_Node_Id;
   end Resolve_Name_To_Decl;

   function Unwind_One_Subtype (Sub_Node : Node_Id) return Node_Id is
      Rec  : constant Node_Rec := Get_Node (Sub_Node);
      View : Node_Id;
      Res  : Node_Id := Nil_Node_Id;
   begin
      if Rec.Decl_Kind /= A_Subtype_Declaration then
         return Sub_Node;
      end if;
      View := Rec.C2;
      if Node_Valid (View) then
         if Get_Node (View).Def_Kind = A_Subtype_Indication then
            Res := Resolve_Name_To_Decl (Get_Node (View).C1);
         end if;
         if not Node_Valid (Res)
           and then Node_Valid (Get_Node (View).Sem_Type)
           and then Get_Node (Get_Node (View).Sem_Type).Elem_Kind = A_Declaration
         then
            Res := Get_Node (View).Sem_Type;
         end if;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Type)
        and then Rec.Sem_Type /= Sub_Node
        and then Get_Node (Rec.Sem_Type).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Type;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Base_Type)
        and then Rec.Sem_Base_Type /= Sub_Node
        and then Get_Node (Rec.Sem_Base_Type).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Base_Type;
      end if;
      return Res;
   end Unwind_One_Subtype;

   function Resolve_Parent_Subtype (Type_Def_Node : Node_Id) return Node_Id is
      Rec       : constant Node_Rec := Get_Node (Type_Def_Node);
      Parent_SI : constant Node_Id  := Rec.C1;
      Res       : Node_Id := Nil_Node_Id;
   begin
      if Node_Valid (Parent_SI) then
         if Get_Node (Parent_SI).Def_Kind = A_Subtype_Indication then
            Res := Resolve_Name_To_Decl (Get_Node (Parent_SI).C1);
         end if;
         if not Node_Valid (Res)
           and then Node_Valid (Get_Node (Parent_SI).Sem_Type)
           and then Get_Node (Get_Node (Parent_SI).Sem_Type).Elem_Kind =
             A_Declaration
         then
            Res := Get_Node (Parent_SI).Sem_Type;
         end if;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Type)
        and then Get_Node (Rec.Sem_Type).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Type;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Decl)
        and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Decl;
      end if;
      if not Node_Valid (Res)
        and then Node_Valid (Rec.Sem_Base_Type)
        and then Get_Node (Rec.Sem_Base_Type).Elem_Kind = A_Declaration
      then
         Res := Rec.Sem_Base_Type;
      end if;
      return Res;
   end Resolve_Parent_Subtype;

   function Slice_Has_Rep_Clause_For
     (Slice     : List_Slice;
      Decl_Node : Node_Id) return Boolean
   is
   begin
      for I in 1 .. List_Length (Slice) loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Clause
                    and then IR.Clause_Kind = A_Representation_Clause
                    and then Node_Valid (IR.C1)
                  then
                     declare
                        Target : Node_Id  := IR.C1;
                        TR     : Node_Rec := Get_Node (Target);
                     begin
                        if TR.Elem_Kind = An_Expression
                          and then TR.Expr_Kind = An_Attribute_Reference
                          and then Node_Valid (TR.C1)
                        then
                           Target := TR.C1;
                           TR     := Get_Node (Target);
                        end if;
                        if TR.Sem_Decl = Decl_Node
                          or else (Node_Valid (TR.Sem_Def)
                                   and then Get_Node (TR.Sem_Def).Parent =
                                     Decl_Node)
                          or else (TR.Sem_Decl = Nil_Node_Id
                                   and then TR.Sem_Def = Nil_Node_Id
                                   and then Decl_Has_Name (Decl_Node, TR.Name))
                        then
                           return True;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
      return False;
   end Slice_Has_Rep_Clause_For;

   function Decl_Has_Explicit_Rep_Clause (Decl_Node : Node_Id) return Boolean is
      Par : constant Node_Id := Get_Node (Decl_Node).Parent;
      PR  : Node_Rec;
   begin
      if not Node_Valid (Par) then
         return False;
      end if;
      PR := Get_Node (Par);
      if PR.Elem_Kind = A_Declaration then
         case PR.Decl_Kind is
            when A_Package_Declaration | A_Generic_Package_Declaration =>
               return Slice_Has_Rep_Clause_For (PR.L2, Decl_Node)
                 or else Slice_Has_Rep_Clause_For (PR.L3, Decl_Node);
            when A_Package_Body_Declaration | A_Task_Body_Declaration |
                 A_Protected_Body_Declaration =>
               return Slice_Has_Rep_Clause_For (PR.L2, Decl_Node);
            when A_Procedure_Body_Declaration | A_Function_Body_Declaration |
                 An_Entry_Body_Declaration =>
               return Slice_Has_Rep_Clause_For (PR.L3, Decl_Node);
            when others =>
               return False;
         end case;
      elsif PR.Elem_Kind = A_Statement
        and then PR.Stmt_Kind = A_Block_Statement
      then
         return Slice_Has_Rep_Clause_For (PR.L1, Decl_Node);
      end if;
      return False;
   end Decl_Has_Explicit_Rep_Clause;

   function Vector_Contains (V : Node_Vecs.Vector; Target : Node_Id) return Boolean is
   begin
      for Item of V loop
         if Item = Target then
            return True;
         end if;
      end loop;
      return False;
   end Vector_Contains;

   function Mark_Refers_To_Type
     (Mark_Node : Node_Id;
      Type_Decl : Node_Id) return Boolean
   is
      Resolved : Node_Id;
   begin
      if not Node_Valid (Mark_Node) or else not Node_Valid (Type_Decl) then
         return False;
      end if;
      Resolved := Resolve_Name_To_Decl (Mark_Node);
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Resolved);
         if Resolved = Type_Decl then
            return True;
         end if;
         if Get_Node (Resolved).Decl_Kind = A_Subtype_Declaration then
            declare
               Next : constant Node_Id := Unwind_One_Subtype (Resolved);
            begin
               exit when not Node_Valid (Next) or else Next = Resolved;
               Resolved := Next;
            end;
         else
            exit;
         end if;
      end loop;
      return False;
   end Mark_Refers_To_Type;

   procedure Collect_User_Operators_In_Slice
     (Slice     : List_Slice;
      Type_Decl : Node_Id;
      Result    : in out Node_Vecs.Vector)
   is
   begin
      for I in 1 .. List_Length (Slice) loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Declaration
                    and then IR.Decl_Kind in
                      A_Function_Declaration |
                      A_Function_Body_Declaration |
                      A_Function_Body_Stub |
                      A_Function_Renaming_Declaration |
                      A_Function_Instantiation |
                      A_Formal_Function_Declaration
                    and then List_Length (IR.L1) > 0
                    and then Get_Node (List_Item (IR.L1, 1)).Def_Name_Kind =
                      A_Defining_Operator_Symbol
                  then
                     declare
                        Matches : Boolean := False;
                     begin
                        if IR.Decl_Kind /= A_Function_Instantiation then
                           if Mark_Refers_To_Type (IR.C1, Type_Decl) then
                              Matches := True;
                           else
                              for J in 1 .. List_Length (IR.L2) loop
                                 declare
                                    P : constant Node_Id := List_Item (IR.L2, J);
                                 begin
                                    if Node_Valid (P)
                                      and then Mark_Refers_To_Type
                                        (Get_Node (P).C1, Type_Decl)
                                    then
                                       Matches := True;
                                       exit;
                                    end if;
                                 end;
                              end loop;
                           end if;
                        end if;
                        if Matches and then not Vector_Contains (Result, Item) then
                           Result.Append (Item);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Collect_User_Operators_In_Slice;

   function Is_Derived_Type_Def (N : Node_Id) return Boolean is
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      Rec := Get_Node (N);
      return Rec.Elem_Kind = A_Definition
        and then Rec.Def_Kind = A_Type_Definition
        and then Rec.Type_Kind in
          A_Derived_Type_Definition | A_Derived_Record_Extension_Definition;
   end Is_Derived_Type_Def;

   function Is_Access_Def_Node (Rec : Node_Rec) return Boolean is
   begin
      return (Rec.Def_Kind = A_Type_Definition
              and then Rec.Type_Kind = An_Access_Type_Definition)
        or else (Rec.Def_Kind = A_Formal_Type_Definition
                 and then Rec.Formal_Type_Kind =
                   A_Formal_Access_Type_Definition);
   end Is_Access_Def_Node;

   -- =========================================================================
   -- 16.1  function Corresponding_Type_Operators
   -- =========================================================================

   function Corresponding_Type_Operators
     (Type_Definition : in Asis.Type_Definition) return Asis.Declaration_List
   is
      N      : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Corresponding_Type_Operators");
      Rec    : constant Node_Rec := Get_Node (N);
      Result : Node_Vecs.Vector;
   begin
      if Rec.Def_Kind not in A_Type_Definition | A_Formal_Type_Definition then
         Raise_Inappropriate_Element ("Corresponding_Type_Operators");
      end if;

      --  Include any implicit/predefined operators recorded in L5
      for I in 1 .. List_Length (Rec.L5) loop
         declare
            Op : constant Node_Id := List_Item (Rec.L5, I);
         begin
            if Node_Valid (Op) and then not Vector_Contains (Result, Op) then
               Result.Append (Op);
            end if;
         end;
      end loop;

      --  Collect explicit user-defined operators in the enclosing region
      if Node_Valid (Rec.Parent)
        and then Get_Node (Rec.Parent).Elem_Kind = A_Declaration
      then
         declare
            Type_Decl : constant Node_Id := Rec.Parent;
            Region    : constant Node_Id := Get_Node (Type_Decl).Parent;
         begin
            if Node_Valid (Region) then
               declare
                  RR : constant Node_Rec := Get_Node (Region);
               begin
                  if RR.Elem_Kind = A_Declaration then
                     case RR.Decl_Kind is
                        when A_Package_Declaration |
                             A_Generic_Package_Declaration =>
                           Collect_User_Operators_In_Slice
                             (RR.L2, Type_Decl, Result);
                           Collect_User_Operators_In_Slice
                             (RR.L3, Type_Decl, Result);
                        when A_Package_Body_Declaration |
                             A_Task_Body_Declaration =>
                           Collect_User_Operators_In_Slice
                             (RR.L2, Type_Decl, Result);
                        when A_Procedure_Body_Declaration |
                             A_Function_Body_Declaration |
                             An_Entry_Body_Declaration =>
                           Collect_User_Operators_In_Slice
                             (RR.L3, Type_Decl, Result);
                        when A_Generic_Procedure_Declaration |
                             A_Generic_Function_Declaration =>
                           Collect_User_Operators_In_Slice
                             (RR.L5, Type_Decl, Result);
                        when others =>
                           null;
                     end case;
                  elsif RR.Elem_Kind = A_Statement
                    and then RR.Stmt_Kind = A_Block_Statement
                  then
                     Collect_User_Operators_In_Slice
                       (RR.L1, Type_Decl, Result);
                  end if;
               end;
            end if;
         end;
      end if;

      return Vec_To_Elems (Result);
   end Corresponding_Type_Operators;

   -- =========================================================================
   -- 16.2  function Parent_Subtype_Indication
   -- =========================================================================

   function Parent_Subtype_Indication
     (Type_Definition : in Asis.Type_Definition)
     return Asis.Subtype_Indication
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Parent_Subtype_Indication");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind not in
          A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
      then
         Raise_Inappropriate_Element ("Parent_Subtype_Indication");
      end if;
      return Make_Elem (Rec.C1);
   end Parent_Subtype_Indication;

   -- =========================================================================
   -- 16.3  function Record_Definition
   -- =========================================================================

   function Record_Definition (Type_Definition : in Asis.Type_Definition)
                              return Asis.Definition
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Record_Definition");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Type_Definition then
         Raise_Inappropriate_Element ("Record_Definition");
      end if;
      case Rec.Type_Kind is
         when A_Record_Type_Definition |
              A_Tagged_Record_Type_Definition =>
            return Make_Elem (Rec.C1);
         when A_Derived_Record_Extension_Definition =>
            return Make_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate_Element ("Record_Definition");
      end case;
   end Record_Definition;

   -- =========================================================================
   -- 16.4  function Implicit_Inherited_Declarations
   -- =========================================================================

   function Implicit_Inherited_Declarations
     (Definition : in Asis.Definition) return Asis.Declaration_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Implicit_Inherited_Declarations");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if not ((Rec.Def_Kind = A_Type_Definition
               and then Rec.Type_Kind in
                 A_Derived_Type_Definition |
                 A_Derived_Record_Extension_Definition)
              or else Rec.Def_Kind = A_Private_Extension_Definition
              or else (Rec.Def_Kind = A_Formal_Type_Definition
                       and then Rec.Formal_Type_Kind =
                         A_Formal_Derived_Type_Definition))
      then
         Raise_Inappropriate_Element ("Implicit_Inherited_Declarations");
      end if;
      return List_To_Elems (Rec.L3);
   end Implicit_Inherited_Declarations;

   -- =========================================================================
   -- 16.5  function Implicit_Inherited_Subprograms
   -- =========================================================================

   function Implicit_Inherited_Subprograms
     (Definition : in Asis.Definition) return Asis.Declaration_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Implicit_Inherited_Subprograms");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if not ((Rec.Def_Kind = A_Type_Definition
               and then Rec.Type_Kind in
                 A_Derived_Type_Definition |
                 A_Derived_Record_Extension_Definition)
              or else Rec.Def_Kind = A_Private_Extension_Definition
              or else (Rec.Def_Kind = A_Formal_Type_Definition
                       and then Rec.Formal_Type_Kind =
                         A_Formal_Derived_Type_Definition))
      then
         Raise_Inappropriate_Element ("Implicit_Inherited_Subprograms");
      end if;
      return List_To_Elems (Rec.L4);
   end Implicit_Inherited_Subprograms;

   -- =========================================================================
   -- 16.6  function Corresponding_Parent_Subtype
   -- =========================================================================

   function Corresponding_Parent_Subtype
     (Type_Definition : in Asis.Type_Definition) return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Corresponding_Parent_Subtype");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind not in
          A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
      then
         Raise_Inappropriate_Element ("Corresponding_Parent_Subtype");
      end if;
      return Make_Elem (Resolve_Parent_Subtype (N));
   end Corresponding_Parent_Subtype;

   -- =========================================================================
   -- 16.7  function Corresponding_Root_Type
   -- =========================================================================

   function Corresponding_Root_Type
     (Type_Definition : in Asis.Type_Definition) return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Corresponding_Root_Type");
      Rec : constant Node_Rec := Get_Node (N);
      Cur : Node_Id;
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind not in
          A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
      then
         Raise_Inappropriate_Element ("Corresponding_Root_Type");
      end if;

      if Node_Valid (Rec.Sem_Root_Type)
        and then Get_Node (Rec.Sem_Root_Type).Elem_Kind = A_Declaration
      then
         declare
            RR   : constant Node_Rec := Get_Node (Rec.Sem_Root_Type);
            View : constant Node_Id  := RR.C2;
         begin
            if not (RR.Decl_Kind = An_Ordinary_Type_Declaration
                    and then Node_Valid (View)
                    and then Get_Node (View).Def_Kind = A_Type_Definition
                    and then Get_Node (View).Type_Kind = A_Root_Type_Definition)
            then
               return Make_Elem (Rec.Sem_Root_Type);
            end if;
         end;
      end if;

      Cur := Resolve_Parent_Subtype (N);
      for Step in 1 .. 1024 loop
         exit when not Node_Valid (Cur);
         declare
            CR   : constant Node_Rec := Get_Node (Cur);
            Next : Node_Id := Nil_Node_Id;
         begin
            if CR.Decl_Kind = A_Subtype_Declaration then
               Next := Unwind_One_Subtype (Cur);
            elsif CR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Is_Derived_Type_Def (CR.C2)
            then
               Next := Resolve_Parent_Subtype (CR.C2);
            else
               exit;
            end if;
            exit when not Node_Valid (Next) or else Next = Cur;
            Cur := Next;
         end;
      end loop;

      return Make_Elem (Cur);
   end Corresponding_Root_Type;

   -- =========================================================================
   -- 16.8  function Corresponding_Type_Structure
   -- =========================================================================

   function Corresponding_Type_Structure
     (Type_Definition : in Asis.Type_Definition) return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Corresponding_Type_Structure");
      Rec : constant Node_Rec := Get_Node (N);
      Cur : Node_Id;
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind not in
          A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
      then
         Raise_Inappropriate_Element ("Corresponding_Type_Structure");
      end if;

      Cur := Resolve_Parent_Subtype (N);
      for Step in 1 .. 1024 loop
         exit when not Node_Valid (Cur);
         declare
            CR   : constant Node_Rec := Get_Node (Cur);
            Next : Node_Id := Nil_Node_Id;
         begin
            if CR.Decl_Kind = A_Subtype_Declaration then
               Next := Unwind_One_Subtype (Cur);
            elsif CR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Is_Derived_Type_Def (CR.C2)
            then
               --  Stop if this derived type introduces a change of representation
               if Decl_Has_Explicit_Rep_Clause (Cur) then
                  exit;
               end if;
               Next := Resolve_Parent_Subtype (CR.C2);
            else
               exit;
            end if;
            exit when not Node_Valid (Next) or else Next = Cur;
            Cur := Next;
         end;
      end loop;

      return Make_Elem (Cur);
   end Corresponding_Type_Structure;

   -- =========================================================================
   -- 16.9  function Enumeration_Literal_Declarations
   -- =========================================================================

   function Enumeration_Literal_Declarations
     (Type_Definition : in Asis.Type_Definition) return Asis.Declaration_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Enumeration_Literal_Declarations");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind /= An_Enumeration_Type_Definition
      then
         Raise_Inappropriate_Element ("Enumeration_Literal_Declarations");
      end if;
      return List_To_Elems (Rec.L1);
   end Enumeration_Literal_Declarations;

   -- =========================================================================
   -- 16.10  function Integer_Constraint
   -- =========================================================================

   function Integer_Constraint
     (Type_Definition : in Asis.Type_Definition) return Asis.Range_Constraint
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Integer_Constraint");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind /= A_Signed_Integer_Type_Definition
      then
         Raise_Inappropriate_Element ("Integer_Constraint");
      end if;
      if Node_Valid (Rec.C1) then
         return Make_Elem (Rec.C1);
      end if;
      return Make_Elem (Rec.C2);
   end Integer_Constraint;

   -- =========================================================================
   -- 16.11  function Mod_Static_Expression
   -- =========================================================================

   function Mod_Static_Expression
     (Type_Definition : in Asis.Type_Definition) return Asis.Expression
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Mod_Static_Expression");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Type_Definition
        or else Rec.Type_Kind /= A_Modular_Type_Definition
      then
         Raise_Inappropriate_Element ("Mod_Static_Expression");
      end if;
      return Make_Elem (Rec.C1);
   end Mod_Static_Expression;

   -- =========================================================================
   -- 16.12  function Digits_Expression
   -- =========================================================================

   function Digits_Expression (Definition : in Asis.Definition)
                              return Asis.Expression
   is
      N   : constant Node_Id  := Get_Def_Node (Definition, "Digits_Expression");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind = A_Type_Definition then
         if Rec.Type_Kind = A_Floating_Point_Definition then
            return Make_Elem (Rec.C1);
         elsif Rec.Type_Kind = A_Decimal_Fixed_Point_Definition then
            if Node_Valid (Rec.C3)
              and then Get_Node (Rec.C3).Elem_Kind = An_Expression
            then
               return Make_Elem (Rec.C3);
            elsif Node_Valid (Rec.C2)
              and then Get_Node (Rec.C2).Elem_Kind = An_Expression
            then
               return Make_Elem (Rec.C2);
            end if;
            return Nil_Element;
         end if;
      elsif Rec.Def_Kind = A_Constraint
        and then Rec.Constraint_Kind = A_Digits_Constraint
      then
         return Make_Elem (Rec.C1);
      end if;
      Raise_Inappropriate_Element ("Digits_Expression");
   end Digits_Expression;

   -- =========================================================================
   -- 16.13  function Delta_Expression
   -- =========================================================================

   function Delta_Expression (Definition : in Asis.Definition)
                             return Asis.Expression
   is
      N   : constant Node_Id  := Get_Def_Node (Definition, "Delta_Expression");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Type_Definition
          and then Rec.Type_Kind in
            An_Ordinary_Fixed_Point_Definition |
            A_Decimal_Fixed_Point_Definition)
        or else (Rec.Def_Kind = A_Constraint
                 and then Rec.Constraint_Kind = A_Delta_Constraint)
      then
         return Make_Elem (Rec.C1);
      end if;
      Raise_Inappropriate_Element ("Delta_Expression");
   end Delta_Expression;

   -- =========================================================================
   -- 16.14  function Real_Range_Constraint
   -- =========================================================================

   function Real_Range_Constraint
     (Definition : in Asis.Definition) return Asis.Range_Constraint
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Real_Range_Constraint");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind = A_Type_Definition then
         if Rec.Type_Kind in
           A_Floating_Point_Definition | An_Ordinary_Fixed_Point_Definition
         then
            return Make_Elem (Rec.C2);
         elsif Rec.Type_Kind = A_Decimal_Fixed_Point_Definition then
            if Node_Valid (Rec.C2)
              and then Get_Node (Rec.C2).Elem_Kind = A_Definition
            then
               return Make_Elem (Rec.C2);
            elsif Node_Valid (Rec.C3)
              and then Get_Node (Rec.C3).Elem_Kind = A_Definition
            then
               return Make_Elem (Rec.C3);
            end if;
            return Nil_Element;
         end if;
      elsif Rec.Def_Kind = A_Constraint
        and then Rec.Constraint_Kind in A_Digits_Constraint | A_Delta_Constraint
      then
         return Make_Elem (Rec.C2);
      end if;
      Raise_Inappropriate_Element ("Real_Range_Constraint");
   end Real_Range_Constraint;

   -- =========================================================================
   -- 16.15  function Index_Subtype_Definitions
   -- =========================================================================

   function Index_Subtype_Definitions
     (Type_Definition : in Asis.Type_Definition) return Asis.Expression_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Index_Subtype_Definitions");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Type_Definition
          and then Rec.Type_Kind = An_Unconstrained_Array_Definition)
        or else (Rec.Def_Kind = A_Formal_Type_Definition
                 and then Rec.Formal_Type_Kind =
                   A_Formal_Unconstrained_Array_Definition)
      then
         return List_To_Elems (Rec.L1);
      end if;
      Raise_Inappropriate_Element ("Index_Subtype_Definitions");
   end Index_Subtype_Definitions;

   -- =========================================================================
   -- 16.16  function Discrete_Subtype_Definitions
   -- =========================================================================

   function Discrete_Subtype_Definitions
     (Type_Definition : in Asis.Type_Definition) return Asis.Definition_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Discrete_Subtype_Definitions");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Type_Definition
          and then Rec.Type_Kind = A_Constrained_Array_Definition)
        or else (Rec.Def_Kind = A_Formal_Type_Definition
                 and then Rec.Formal_Type_Kind =
                   A_Formal_Constrained_Array_Definition)
      then
         return List_To_Elems (Rec.L1);
      end if;
      Raise_Inappropriate_Element ("Discrete_Subtype_Definitions");
   end Discrete_Subtype_Definitions;

   -- =========================================================================
   -- 16.17  function Array_Component_Definition
   -- =========================================================================

   function Array_Component_Definition
     (Type_Definition : in Asis.Type_Definition)
     return Asis.Component_Definition
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Array_Component_Definition");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Type_Definition
          and then Rec.Type_Kind in
            An_Unconstrained_Array_Definition | A_Constrained_Array_Definition)
        or else (Rec.Def_Kind = A_Formal_Type_Definition
                 and then Rec.Formal_Type_Kind in
                   A_Formal_Unconstrained_Array_Definition |
                   A_Formal_Constrained_Array_Definition)
      then
         return Make_Elem (Rec.C1);
      end if;
      Raise_Inappropriate_Element ("Array_Component_Definition");
   end Array_Component_Definition;

   -- =========================================================================
   -- 16.18  function Access_To_Object_Definition
   -- =========================================================================

   function Access_To_Object_Definition
     (Type_Definition : in Asis.Type_Definition)
     return Asis.Subtype_Indication
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Access_To_Object_Definition");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if not Is_Access_Def_Node (Rec)
        or else Rec.Access_Type_Kind not in
          A_Pool_Specific_Access_To_Variable |
          An_Access_To_Variable |
          An_Access_To_Constant
      then
         Raise_Inappropriate_Element ("Access_To_Object_Definition");
      end if;
      return Make_Elem (Rec.C1);
   end Access_To_Object_Definition;

   -- =========================================================================
   -- 16.19  function Access_To_Subprogram_Parameter_Profile
   -- =========================================================================

   function Access_To_Subprogram_Parameter_Profile
     (Type_Definition : in Asis.Type_Definition)
     return Asis.Parameter_Specification_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Access_To_Subprogram_Parameter_Profile");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if not Is_Access_Def_Node (Rec)
        or else Rec.Access_Type_Kind not in
          An_Access_To_Procedure |
          An_Access_To_Protected_Procedure |
          An_Access_To_Function |
          An_Access_To_Protected_Function
      then
         Raise_Inappropriate_Element ("Access_To_Subprogram_Parameter_Profile");
      end if;
      return List_To_Elems (Rec.L1);
   end Access_To_Subprogram_Parameter_Profile;

   -- =========================================================================
   -- 16.20  function Access_To_Function_Result_Profile
   -- =========================================================================

   function Access_To_Function_Result_Profile
     (Type_Definition : in Asis.Type_Definition) return Asis.Expression
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Type_Definition, "Access_To_Function_Result_Profile");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if not Is_Access_Def_Node (Rec)
        or else Rec.Access_Type_Kind not in
          An_Access_To_Function | An_Access_To_Protected_Function
      then
         Raise_Inappropriate_Element ("Access_To_Function_Result_Profile");
      end if;
      return Make_Elem (Rec.C3);
   end Access_To_Function_Result_Profile;

   -- =========================================================================
   -- 16.21  function Subtype_Mark
   -- =========================================================================

   function Subtype_Mark (Definition : in Asis.Definition)
                         return Asis.Expression
   is
      N   : constant Node_Id  := Get_Def_Node (Definition, "Subtype_Mark");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind = A_Subtype_Indication
        or else (Rec.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                 and then Rec.Disc_Range_Kind = A_Discrete_Subtype_Indication)
      then
         return Make_Elem (Rec.C1);
      elsif Rec.Def_Kind = A_Formal_Type_Definition
        and then Rec.Formal_Type_Kind = A_Formal_Derived_Type_Definition
      then
         if Node_Valid (Rec.C1)
           and then Get_Node (Rec.C1).Elem_Kind = A_Definition
           and then Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication
         then
            return Make_Elem (Get_Node (Rec.C1).C1);
         end if;
         return Make_Elem (Rec.C1);
      end if;
      Raise_Inappropriate_Element ("Subtype_Mark");
   end Subtype_Mark;

   -- =========================================================================
   -- 16.22  function Subtype_Constraint
   -- =========================================================================

   function Subtype_Constraint (Definition : in Asis.Definition)
                               return Asis.Constraint
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Subtype_Constraint");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind = A_Subtype_Indication
        or else (Rec.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                 and then Rec.Disc_Range_Kind = A_Discrete_Subtype_Indication)
      then
         return Make_Elem (Rec.C2);
      end if;
      Raise_Inappropriate_Element ("Subtype_Constraint");
   end Subtype_Constraint;

   -- =========================================================================
   -- 16.23  function Lower_Bound
   -- =========================================================================

   function Lower_Bound (Constraint : in Asis.Range_Constraint)
                        return Asis.Expression
   is
      N   : constant Node_Id  := Get_Def_Node (Constraint, "Lower_Bound");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Constraint
          and then Rec.Constraint_Kind = A_Simple_Expression_Range)
        or else (Rec.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                 and then Rec.Disc_Range_Kind =
                   A_Discrete_Simple_Expression_Range)
      then
         return Make_Elem (Rec.C1);
      end if;
      Raise_Inappropriate_Element ("Lower_Bound");
   end Lower_Bound;

   -- =========================================================================
   -- 16.24  function Upper_Bound
   -- =========================================================================

   function Upper_Bound (Constraint : in Asis.Range_Constraint)
                        return Asis.Expression
   is
      N   : constant Node_Id  := Get_Def_Node (Constraint, "Upper_Bound");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Constraint
          and then Rec.Constraint_Kind = A_Simple_Expression_Range)
        or else (Rec.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                 and then Rec.Disc_Range_Kind =
                   A_Discrete_Simple_Expression_Range)
      then
         return Make_Elem (Rec.C2);
      end if;
      Raise_Inappropriate_Element ("Upper_Bound");
   end Upper_Bound;

   -- =========================================================================
   -- 16.25  function Range_Attribute
   -- =========================================================================

   function Range_Attribute (Constraint : in Asis.Range_Constraint)
                            return Asis.Expression
   is
      N   : constant Node_Id  := Get_Def_Node (Constraint, "Range_Attribute");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if (Rec.Def_Kind = A_Constraint
          and then Rec.Constraint_Kind = A_Range_Attribute_Reference)
        or else (Rec.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                 and then Rec.Disc_Range_Kind =
                   A_Discrete_Range_Attribute_Reference)
      then
         return Make_Elem (Rec.C3);
      end if;
      Raise_Inappropriate_Element ("Range_Attribute");
   end Range_Attribute;

   -- =========================================================================
   -- 16.26  function Discrete_Ranges
   -- =========================================================================

   function Discrete_Ranges (Constraint : in Asis.Constraint)
                            return Asis.Discrete_Range_List
   is
      N   : constant Node_Id  := Get_Def_Node (Constraint, "Discrete_Ranges");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Constraint
        or else Rec.Constraint_Kind /= An_Index_Constraint
      then
         Raise_Inappropriate_Element ("Discrete_Ranges");
      end if;
      return List_To_Elems (Rec.L1);
   end Discrete_Ranges;

   -- =========================================================================
   -- 16.27  function Discriminant_Associations
   -- =========================================================================

   function Discriminant_Associations
     (Constraint : in Asis.Constraint;
      Normalized : in Boolean := False)
     return Asis.Discriminant_Association_List
   is
      N   : constant Node_Id :=
        Get_Def_Node (Constraint, "Discriminant_Associations");
      Rec : Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Constraint
        or else Rec.Constraint_Kind /= A_Discriminant_Constraint
      then
         Raise_Inappropriate_Element ("Discriminant_Associations");
      end if;

      if not Normalized then
         return List_To_Elems (Rec.L1);
      end if;

      --  Return cached normalized discriminant associations if already built
      if List_Length (Rec.L2) > 0 then
         declare
            First_A : constant Node_Id := List_Item (Rec.L2, 1);
         begin
            if Node_Valid (First_A)
              and then Get_Node (First_A).Assoc_Kind = A_Discriminant_Association
              and then Get_Node (First_A).Is_Normalized
            then
               return List_To_Elems (Rec.L2);
            end if;
         end;
      end if;

      if List_Length (Rec.L1) = 0 then
         return Nil_Element_List;
      end if;

      --  Locate the known discriminant part of the constrained type
      declare
         Par_SI    : constant Node_Id := Rec.Parent;
         Type_Decl : Node_Id := Nil_Node_Id;
         Disc_Part : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (Par_SI)
           and then Get_Node (Par_SI).Elem_Kind = A_Definition
           and then Get_Node (Par_SI).Def_Kind = A_Subtype_Indication
         then
            Type_Decl := Resolve_Name_To_Decl (Get_Node (Par_SI).C1);
            for Step in 1 .. 64 loop
               exit when not Node_Valid (Type_Decl);
               if Get_Node (Type_Decl).Decl_Kind = A_Subtype_Declaration then
                  declare
                     Next : constant Node_Id := Unwind_One_Subtype (Type_Decl);
                  begin
                     exit when not Node_Valid (Next) or else Next = Type_Decl;
                     Type_Decl := Next;
                  end;
               else
                  exit;
               end if;
            end loop;
         end if;

         if Node_Valid (Type_Decl) then
            declare
               TR : constant Node_Rec := Get_Node (Type_Decl);
            begin
               if Node_Valid (TR.C1)
                 and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part
               then
                  Disc_Part := TR.C1;
               end if;
            end;
         end if;

         if not Node_Valid (Disc_Part) then
            return List_To_Elems (Rec.L1);
         end if;

         --  Collect discriminant defining names in declaration order
         declare
            Specs      : constant List_Slice := Get_Node (Disc_Part).L1;
            Disc_Names : Node_Vecs.Vector;
         begin
            for I in 1 .. List_Length (Specs) loop
               declare
                  Sp : constant Node_Id := List_Item (Specs, I);
               begin
                  if Node_Valid (Sp) then
                     declare
                        SR : constant Node_Rec := Get_Node (Sp);
                     begin
                        for J in 1 .. List_Length (SR.L1) loop
                           Disc_Names.Append (List_Item (SR.L1, J));
                        end loop;
                     end;
                  end if;
               end;
            end loop;

            if Disc_Names.Is_Empty then
               return List_To_Elems (Rec.L1);
            end if;

            declare
               Num_Discs : constant Natural := Natural (Disc_Names.Length);
               Exprs     : array (1 .. Num_Discs) of Node_Id :=
                 (others => Nil_Node_Id);
               Pos_Idx   : Natural := 0;
               Norm_Vec  : Node_Vecs.Vector;
            begin
               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     AN : constant Node_Id  := List_Item (Rec.L1, I);
                     AR : constant Node_Rec := Get_Node (AN);
                  begin
                     if List_Length (AR.L1) = 0 then
                        Pos_Idx := Pos_Idx + 1;
                        if Pos_Idx <= Num_Discs then
                           Exprs (Pos_Idx) := AR.C2;
                        end if;
                     else
                        for J in 1 .. List_Length (AR.L1) loop
                           declare
                              Sel    : constant Node_Id := List_Item (AR.L1, J);
                              Sel_Nm : constant Name_Id := Get_Node (Sel).Name;
                           begin
                              for K in 1 .. Num_Discs loop
                                 if Same_Name
                                   (Defining_Simple_Name (Disc_Names (K)), Sel_Nm)
                                 then
                                    Exprs (K) := AR.C2;
                                    exit;
                                 end if;
                              end loop;
                           end;
                        end loop;
                     end if;
                  end;
               end loop;

               for K in 1 .. Num_Discs loop
                  declare
                     D_Name   : constant Node_Id := Disc_Names (K);
                     Orig_Par : constant Node_Id := Get_Node (D_Name).Parent;
                     Sel_List : constant List_Slice :=
                       Make_List_1 (D_Name, Parent => Nil_Node_Id);
                     Assoc    : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, Rec.Span);
                     AR       : Node_Rec := Get_Node (Assoc);
                  begin
                     --  Ensure defining name keeps its original AST parent
                     Set_Parent (D_Name, Orig_Par);

                     AR.Assoc_Kind          := A_Discriminant_Association;
                     AR.Parent              := N;
                     AR.L1                  := Sel_List;
                     AR.C2                  := Exprs (K);
                     AR.Is_Normalized       := True;
                     AR.Is_Part_Of_Implicit := True;
                     AR.Is_Defaulted_Assoc  := False;
                     Set_Node (Assoc, AR);
                     Norm_Vec.Append (Assoc);
                  end;
               end loop;

               Rec.L2 := Make_List (Norm_Vec, Parent => N);
               Set_Node (N, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end;
      end;
   end Discriminant_Associations;

   -- =========================================================================
   -- 16.28  function Component_Subtype_Indication
   -- =========================================================================

   function Component_Subtype_Indication
     (Component_Definition : in Asis.Component_Definition)
     return Asis.Subtype_Indication
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Component_Definition, "Component_Subtype_Indication");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Component_Definition then
         Raise_Inappropriate_Element ("Component_Subtype_Indication");
      end if;
      return Make_Elem (Rec.C1);
   end Component_Subtype_Indication;

   -- =========================================================================
   -- 16.29  function Discriminants
   -- =========================================================================

   function Discriminants (Definition : in Asis.Definition)
                          return Asis.Discriminant_Specification_List
   is
      N   : constant Node_Id  := Get_Def_Node (Definition, "Discriminants");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Known_Discriminant_Part then
         Raise_Inappropriate_Element ("Discriminants");
      end if;
      return List_To_Elems (Rec.L1);
   end Discriminants;

   -- =========================================================================
   -- 16.30  function Record_Components
   -- =========================================================================

   function Record_Components
     (Definition      : in Asis.Definition;
      Include_Pragmas : in Boolean := False) return Asis.Record_Component_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Record_Components");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind = A_Record_Definition then
         return Filter_Pragmas (Rec.L1, Include_Pragmas);
      elsif Rec.Def_Kind = A_Variant then
         return Filter_Pragmas (Rec.L2, Include_Pragmas);
      end if;
      Raise_Inappropriate_Element ("Record_Components");
   end Record_Components;

   -- =========================================================================
   -- 16.31  function Implicit_Components
   -- =========================================================================

   function Implicit_Components
     (Definition : in Asis.Definition) return Asis.Record_Component_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Implicit_Components");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind not in A_Record_Definition | A_Variant then
         Raise_Inappropriate_Element ("Implicit_Components");
      end if;
      return List_To_Elems (Rec.L3);
   end Implicit_Components;

   -- =========================================================================
   -- 16.32  function Discriminant_Direct_Name
   -- =========================================================================

   function Discriminant_Direct_Name
     (Variant_Part : in Asis.Record_Component) return Asis.Name
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Variant_Part, "Discriminant_Direct_Name");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Variant_Part then
         Raise_Inappropriate_Element ("Discriminant_Direct_Name");
      end if;
      return Make_Elem (Rec.C1);
   end Discriminant_Direct_Name;

   -- =========================================================================
   -- 16.33  function Variants
   -- =========================================================================

   function Variants
     (Variant_Part    : in Asis.Record_Component;
      Include_Pragmas : in Boolean := False) return Asis.Variant_List
   is
      N   : constant Node_Id  := Get_Def_Node (Variant_Part, "Variants");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Variant_Part then
         Raise_Inappropriate_Element ("Variants");
      end if;
      return Filter_Pragmas (Rec.L1, Include_Pragmas);
   end Variants;

   -- =========================================================================
   -- 16.34  function Variant_Choices
   -- =========================================================================

   function Variant_Choices (Variant : in Asis.Variant)
                            return Asis.Element_List
   is
      N   : constant Node_Id  := Get_Def_Node (Variant, "Variant_Choices");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Variant then
         Raise_Inappropriate_Element ("Variant_Choices");
      end if;
      return List_To_Elems (Rec.L1);
   end Variant_Choices;

   -- =========================================================================
   -- 16.35  function Ancestor_Subtype_Indication
   -- =========================================================================

   function Ancestor_Subtype_Indication
     (Definition : in Asis.Definition) return Asis.Subtype_Indication
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Ancestor_Subtype_Indication");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind /= A_Private_Extension_Definition then
         Raise_Inappropriate_Element ("Ancestor_Subtype_Indication");
      end if;
      return Make_Elem (Rec.C1);
   end Ancestor_Subtype_Indication;

   -- =========================================================================
   -- 16.36  function Visible_Part_Items
   -- =========================================================================

   function Visible_Part_Items
     (Definition      : in Asis.Definition;
      Include_Pragmas : in Boolean := False) return Asis.Declarative_Item_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Visible_Part_Items");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind not in A_Task_Definition | A_Protected_Definition then
         Raise_Inappropriate_Element ("Visible_Part_Items");
      end if;
      return Filter_Pragmas (Rec.L1, Include_Pragmas);
   end Visible_Part_Items;

   -- =========================================================================
   -- 16.37  function Private_Part_Items
   -- =========================================================================

   function Private_Part_Items
     (Definition      : in Asis.Definition;
      Include_Pragmas : in Boolean := False) return Asis.Declarative_Item_List
   is
      N   : constant Node_Id  :=
        Get_Def_Node (Definition, "Private_Part_Items");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Def_Kind not in A_Task_Definition | A_Protected_Definition then
         Raise_Inappropriate_Element ("Private_Part_Items");
      end if;
      return Filter_Pragmas (Rec.L2, Include_Pragmas);
   end Private_Part_Items;

   -- =========================================================================
   -- 16.38  function Is_Private_Present
   -- =========================================================================

   function Is_Private_Present
     (Definition : in Asis.Definition) return Boolean
   is
      N   : constant Node_Id := Elem_Node (Definition);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Definition
        or else Rec.Def_Kind not in A_Task_Definition | A_Protected_Definition
      then
         return False;
      end if;
      return Rec.Is_Private or else List_Length (Rec.L2) > 0;
   end Is_Private_Present;

end Asis.Definitions;
