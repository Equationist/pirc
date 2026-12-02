-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 ASIS 2.0 Asis.Declarations implementation backed by
-- Asis.Store.

with Ada.Strings.Unbounded;
with A95_Ids; use A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store; use Asis.Store;

package body Asis.Declarations is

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
           "Asis.Declarations." & Query_Name & ": inappropriate element");
      raise Asis.Exceptions.ASIS_Inappropriate_Element;
   end Raise_Inappropriate_Element;

   procedure Raise_Inappropriate_Context (Query_Name : Wide_String)
     with No_Return;

   procedure Raise_Inappropriate_Context (Query_Name : Wide_String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Asis.Errors.Use_Error,
         Diagnosis =>
           "Asis.Declarations." & Query_Name & ": inappropriate context");
      raise Asis.Exceptions.ASIS_Inappropriate_Context;
   end Raise_Inappropriate_Context;

   function Get_Decl_Node
     (Decl       : Asis.Element;
      Query_Name : Wide_String) return Node_Id
   is
      N : constant Node_Id := Elem_Node (Decl);
   begin
      if not Node_Valid (N) or else Get_Node (N).Elem_Kind /= A_Declaration then
         Raise_Inappropriate_Element (Query_Name);
      end if;
      return N;
   end Get_Decl_Node;

   function Validate_Context
     (The_Context : Asis.Context;
      Query_Name  : Wide_String) return Context_Id
   is
      Ctx_Id : constant Context_Id := Get_Context_Id (The_Context);
   begin
      if Ctx_Id = Nil_Context_Id
        or else not Context_Exists (Ctx_Id)
        or else not Context_Is_Open (Ctx_Id)
      then
         Raise_Inappropriate_Context (Query_Name);
      end if;
      return Ctx_Id;
   end Validate_Context;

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

   function First_Decl_Name (Decl_Node : Node_Id) return Name_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Decl_Node) then
         return Nil_Name_Id;
      end if;
      Rec := Get_Node (Decl_Node);
      if List_Length (Rec.L1) > 0 then
         return Defining_Simple_Name (List_Item (Rec.L1, 1));
      end if;
      return Rec.Name;
   end First_Decl_Name;

   function Expr_Name_Image (N : Node_Id) return Program_Text is
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return "";
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind = An_Expression
        and then Rec.Expr_Kind = A_Selected_Component
      then
         return Expr_Name_Image (Rec.C1) & "." & Expr_Name_Image (Rec.C2);
      end if;
      return Name_Wide (Rec.Name);
   end Expr_Name_Image;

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
      Mark : Node_Id;
      Res  : Node_Id := Nil_Node_Id;
   begin
      if Rec.Decl_Kind /= A_Subtype_Declaration then
         return Sub_Node;
      end if;
      View := Rec.C2;
      if Node_Valid (View) then
         if Get_Node (View).Def_Kind = A_Subtype_Indication then
            Mark := Get_Node (View).C1;
            Res  := Resolve_Name_To_Decl (Mark);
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

   function Node_In_Context (N : Node_Id; Ctx_Id : Context_Id) return Element is
   begin
      if not Node_Valid (N) then
         return Nil_Element;
      end if;
      if Ctx_Id /= Nil_Context_Id then
         declare
            U : constant Unit_Id := Get_Node (N).Unit;
         begin
            if Unit_Valid (U) and then Get_Unit (U).Ctx /= Ctx_Id then
               return Nil_Element;
            end if;
         end;
      end if;
      return Make_Elem (N);
   end Node_In_Context;

   function Eval_Simple_Int (Expr : Node_Id; Ok : out Boolean) return Integer is
      Rec : Node_Rec;
   begin
      Ok := False;
      if not Node_Valid (Expr) then
         return 0;
      end if;
      Rec := Get_Node (Expr);
      if Rec.Elem_Kind /= An_Expression then
         return 0;
      end if;
      if Rec.Expr_Kind = An_Integer_Literal then
         declare
            Img : constant String := Name_Text (Rec.Name);
            Clean : String (1 .. Img'Length);
            Last  : Natural := 0;
         begin
            for C of Img loop
               if C /= '_' then
                  Last := Last + 1;
                  Clean (Last) := C;
               end if;
            end loop;
            if Last > 0 then
               Ok := True;
               return Integer'Value (Clean (1 .. Last));
            end if;
         exception
            when others =>
               Ok := False;
               return 0;
         end;
      elsif Rec.Expr_Kind = A_Parenthesized_Expression then
         return Eval_Simple_Int (Rec.C1, Ok);
      elsif Rec.Expr_Kind = A_Function_Call
        and then List_Length (Rec.L1) = 1
        and then Node_Valid (Rec.C1)
      then
         declare
            Op_Rec : constant Node_Rec := Get_Node (Rec.C1);
            Arg_Assoc : constant Node_Id := List_Item (Rec.L1, 1);
            Val : Integer;
         begin
            if Op_Rec.Op_Kind = A_Unary_Minus_Operator
              and then Node_Valid (Arg_Assoc)
            then
               Val := Eval_Simple_Int (Get_Node (Arg_Assoc).C2, Ok);
               if Ok then
                  return -Val;
               end if;
            elsif Op_Rec.Op_Kind = A_Unary_Plus_Operator
              and then Node_Valid (Arg_Assoc)
            then
               return Eval_Simple_Int (Get_Node (Arg_Assoc).C2, Ok);
            end if;
         end;
      end if;
      return 0;
   end Eval_Simple_Int;

   function Enum_Literal_Position
     (Def_Node : Node_Id;
      Found    : out Boolean) return Integer
   is
      Rec       : constant Node_Rec := Get_Node (Def_Node);
      Lit_Spec  : constant Node_Id  := Rec.Parent;
      Enum_Def  : Node_Id;
   begin
      Found := False;
      if Node_Valid (Lit_Spec)
        and then Get_Node (Lit_Spec).Decl_Kind =
          An_Enumeration_Literal_Specification
      then
         Enum_Def := Get_Node (Lit_Spec).Parent;
         if Node_Valid (Enum_Def)
           and then Get_Node (Enum_Def).Def_Kind = A_Type_Definition
           and then Get_Node (Enum_Def).Type_Kind = An_Enumeration_Type_Definition
         then
            declare
               Lits : constant List_Slice := Get_Node (Enum_Def).L1;
            begin
               for I in 1 .. List_Length (Lits) loop
                  if List_Item (Lits, I) = Lit_Spec then
                     Found := True;
                     return I - 1;
                  end if;
               end loop;
            end;
         end if;
      end if;
      if Rec.Sem_Tag_Slot >= 0 then
         Found := True;
         return Rec.Sem_Tag_Slot;
      end if;
      if Rec.Def_Name_Kind = A_Defining_Character_Literal then
         declare
            Img : constant Wide_String := Name_Wide (Rec.Name);
         begin
            if Img'Length = 3
              and then Img (Img'First) = '''
              and then Img (Img'Last) = '''
            then
               Found := True;
               return Wide_Character'Pos (Img (Img'First + 1));
            end if;
         end;
      end if;
      return 0;
   end Enum_Literal_Position;

   procedure Collect_Rep_Clauses_In_Slice
     (Slice     : List_Slice;
      Decl_Node : Node_Id;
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
                  if IR.Elem_Kind = A_Clause
                    and then IR.Clause_Kind = A_Representation_Clause
                    and then Node_Valid (IR.C1)
                  then
                     declare
                        Target : Node_Id := IR.C1;
                        TR     : Node_Rec := Get_Node (Target);
                        Match  : Boolean := False;
                     begin
                        if TR.Elem_Kind = An_Expression
                          and then TR.Expr_Kind = An_Attribute_Reference
                          and then Node_Valid (TR.C1)
                        then
                           Target := TR.C1;
                           TR     := Get_Node (Target);
                        end if;
                        if TR.Sem_Decl = Decl_Node then
                           Match := True;
                        elsif Node_Valid (TR.Sem_Def)
                          and then Get_Node (TR.Sem_Def).Parent = Decl_Node
                        then
                           Match := True;
                        elsif TR.Sem_Decl = Nil_Node_Id
                          and then TR.Sem_Def = Nil_Node_Id
                          and then TR.Name /= Nil_Name_Id
                          and then Decl_Has_Name (Decl_Node, TR.Name)
                        then
                           Match := True;
                        end if;
                        if Match then
                           Result.Append (Item);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Collect_Rep_Clauses_In_Slice;

   procedure Collect_Rep_Clauses_For_Parent
     (Parent_Node : Node_Id;
      Decl_Node   : Node_Id;
      Result      : in out Node_Vecs.Vector)
   is
      PR : Node_Rec;
   begin
      if not Node_Valid (Parent_Node) then
         return;
      end if;
      PR := Get_Node (Parent_Node);
      if PR.Elem_Kind = A_Declaration then
         case PR.Decl_Kind is
            when A_Package_Declaration | A_Generic_Package_Declaration =>
               Collect_Rep_Clauses_In_Slice (PR.L2, Decl_Node, Result);
               Collect_Rep_Clauses_In_Slice (PR.L3, Decl_Node, Result);
            when A_Package_Body_Declaration | A_Task_Body_Declaration |
                 A_Protected_Body_Declaration =>
               Collect_Rep_Clauses_In_Slice (PR.L2, Decl_Node, Result);
            when A_Procedure_Body_Declaration | A_Function_Body_Declaration |
                 An_Entry_Body_Declaration =>
               Collect_Rep_Clauses_In_Slice (PR.L3, Decl_Node, Result);
            when others =>
               null;
         end case;
      elsif PR.Elem_Kind = A_Statement
        and then PR.Stmt_Kind = A_Block_Statement
      then
         Collect_Rep_Clauses_In_Slice (PR.L1, Decl_Node, Result);
      elsif PR.Elem_Kind = A_Definition then
         case PR.Def_Kind is
            when A_Task_Definition | A_Protected_Definition =>
               Collect_Rep_Clauses_In_Slice (PR.L1, Decl_Node, Result);
               Collect_Rep_Clauses_In_Slice (PR.L2, Decl_Node, Result);
            when A_Record_Definition =>
               Collect_Rep_Clauses_In_Slice (PR.L1, Decl_Node, Result);
            when A_Variant =>
               Collect_Rep_Clauses_In_Slice (PR.L2, Decl_Node, Result);
            when others =>
               null;
         end case;
      end if;
   end Collect_Rep_Clauses_For_Parent;

   function Search_Slice_For_Decl
     (Slice       : List_Slice;
      Target_Name : Name_Id;
      Kind1       : Declaration_Kinds;
      Kind2       : Declaration_Kinds := Not_A_Declaration;
      Kind3       : Declaration_Kinds := Not_A_Declaration;
      Exclude     : Node_Id           := Nil_Node_Id) return Node_Id
   is
   begin
      for I in 1 .. List_Length (Slice) loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) and then Item /= Exclude then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Declaration
                    and then (IR.Decl_Kind = Kind1
                              or else (Kind2 /= Not_A_Declaration
                                       and then IR.Decl_Kind = Kind2)
                              or else (Kind3 /= Not_A_Declaration
                                       and then IR.Decl_Kind = Kind3))
                    and then Decl_Has_Name (Item, Target_Name)
                  then
                     return Item;
                  end if;
               end;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Search_Slice_For_Decl;

   function Search_Slice_For_Import_Pragma
     (Slice       : List_Slice;
      Target_Name : Name_Id) return Node_Id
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
                  if IR.Elem_Kind = A_Pragma
                    and then IR.Pragma_Kind = An_Import_Pragma
                    and then List_Length (IR.L1) >= 2
                  then
                     declare
                        Entity_Arg : Node_Id := Nil_Node_Id;
                        Expr       : Node_Id := Nil_Node_Id;
                        Expr_Name  : Name_Id := Nil_Name_Id;
                     begin
                        for J in 1 .. List_Length (IR.L1) loop
                           declare
                              A : constant Node_Id := List_Item (IR.L1, J);
                           begin
                              if Node_Valid (A)
                                and then Node_Valid (Get_Node (A).C1)
                                and then To_Lower
                                  (Name_Text (Get_Node (Get_Node (A).C1).Name)) =
                                  "entity"
                              then
                                 Entity_Arg := A;
                                 exit;
                              end if;
                           end;
                        end loop;
                        if not Node_Valid (Entity_Arg) then
                           Entity_Arg := List_Item (IR.L1, 2);
                        end if;
                        if Node_Valid (Entity_Arg) then
                           Expr := Get_Node (Entity_Arg).C2;
                           if Node_Valid (Expr) then
                              if Get_Node (Expr).Elem_Kind = An_Expression
                                and then Get_Node (Expr).Expr_Kind =
                                  A_Selected_Component
                                and then Node_Valid (Get_Node (Expr).C2)
                              then
                                 Expr_Name := Get_Node (Get_Node (Expr).C2).Name;
                              else
                                 Expr_Name := Get_Node (Expr).Name;
                              end if;
                              if Same_Name (Expr_Name, Target_Name) then
                                 return Item;
                              end if;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Search_Slice_For_Import_Pragma;

   function Build_Enclosing_Full_Name (Decl_Node : Node_Id) return String is
      Rec : constant Node_Rec := Get_Node (Decl_Node);
      Par : constant Node_Id  := Rec.Parent;
   begin
      if not Node_Valid (Par) then
         if Unit_Valid (Rec.Unit) then
            return Ada.Strings.Unbounded.To_String (Get_Unit (Rec.Unit).Full_Name);
         end if;
         return Name_Text (First_Decl_Name (Decl_Node));
      end if;
      declare
         Prefix : constant String := Build_Enclosing_Full_Name (Par);
         Own    : constant String := Name_Text (First_Decl_Name (Decl_Node));
      begin
         if Prefix'Length = 0 then
            return Own;
         elsif Own'Length = 0 then
            return Prefix;
         else
            return Prefix & "." & Own;
         end if;
      end;
   end Build_Enclosing_Full_Name;

   function Find_Subunit_Body_Decl
     (Stub_Node : Node_Id;
      Ctx_Id    : Context_Id) return Element
   is
      Rec : constant Node_Rec := Get_Node (Stub_Node);
   begin
      if Node_Valid (Rec.Sem_Body) then
         declare
            E : constant Element := Node_In_Context (Rec.Sem_Body, Ctx_Id);
         begin
            if Elem_Node (E) /= Nil_Node_Id then
               return E;
            end if;
         end;
      end if;

      if Ctx_Id = Nil_Context_Id or else not Context_Exists (Ctx_Id) then
         return Nil_Element;
      end if;

      declare
         Sub_Name : constant String := Build_Enclosing_Full_Name (Stub_Node);
         Sub_U    : Unit_Id;
      begin
         if Sub_Name'Length > 0 then
            Sub_U := Find_Unit (Ctx_Id, Sub_Name, Want_Body => True);
            if Unit_Valid (Sub_U)
              and then Get_Unit (Sub_U).Kind in A_Subunit
              and then Node_Valid (Get_Unit (Sub_U).Unit_Decl)
            then
               return Make_Elem (Get_Unit (Sub_U).Unit_Decl);
            end if;
         end if;

         --  Fallback: scan subunits in Ctx_Id matching separate parent & name
         declare
            Units     : constant Unit_Vecs.Vector := Context_Units (Ctx_Id);
            Stub_Nm   : constant Name_Id := First_Decl_Name (Stub_Node);
            Want_Kind : Declaration_Kinds;
         begin
            case Rec.Decl_Kind is
               when A_Procedure_Body_Stub =>
                  Want_Kind := A_Procedure_Body_Declaration;
               when A_Function_Body_Stub =>
                  Want_Kind := A_Function_Body_Declaration;
               when A_Package_Body_Stub =>
                  Want_Kind := A_Package_Body_Declaration;
               when A_Task_Body_Stub =>
                  Want_Kind := A_Task_Body_Declaration;
               when A_Protected_Body_Stub =>
                  Want_Kind := A_Protected_Body_Declaration;
               when others =>
                  return Nil_Element;
            end case;

            for U of Units loop
               declare
                  UR : constant Unit_Rec := Get_Unit (U);
               begin
                  if UR.Kind in A_Subunit
                    and then Node_Valid (UR.Unit_Decl)
                    and then Get_Node (UR.Unit_Decl).Decl_Kind = Want_Kind
                    and then Decl_Has_Name (UR.Unit_Decl, Stub_Nm)
                  then
                     if Sub_Name'Length = 0
                       or else To_Lower
                         (Ada.Strings.Unbounded.To_String (UR.Full_Name)) =
                         To_Lower (Sub_Name)
                     then
                        return Make_Elem (UR.Unit_Decl);
                     end if;
                  end if;
               end;
            end loop;
         end;
      end;
      return Nil_Element;
   end Find_Subunit_Body_Decl;

   function Find_Body_Stub_For_Subunit
     (Sub_Node : Node_Id;
      Ctx_Id   : Context_Id) return Element
   is
      Rec : constant Node_Rec := Get_Node (Sub_Node);
      UR  : Unit_Rec;
      Parent_U  : Unit_Id := Nil_Unit_Id;
      Want_Stub : Declaration_Kinds;
      Sub_Nm    : constant Name_Id := First_Decl_Name (Sub_Node);
   begin
      if Node_Valid (Rec.Sem_Decl)
        and then Get_Node (Rec.Sem_Decl).Decl_Kind in A_Body_Stub
      then
         declare
            E : constant Element := Node_In_Context (Rec.Sem_Decl, Ctx_Id);
         begin
            if Elem_Node (E) /= Nil_Node_Id then
               return E;
            end if;
         end;
      end if;

      if not Unit_Valid (Rec.Unit) then
         return Nil_Element;
      end if;
      UR := Get_Unit (Rec.Unit);

      case Rec.Decl_Kind is
         when A_Procedure_Body_Declaration =>
            Want_Stub := A_Procedure_Body_Stub;
         when A_Function_Body_Declaration =>
            Want_Stub := A_Function_Body_Stub;
         when A_Package_Body_Declaration =>
            Want_Stub := A_Package_Body_Stub;
         when A_Task_Body_Declaration =>
            Want_Stub := A_Task_Body_Stub;
         when A_Protected_Body_Declaration =>
            Want_Stub := A_Protected_Body_Stub;
         when others =>
            return Nil_Element;
      end case;

      if Ctx_Id /= Nil_Context_Id and then Context_Exists (Ctx_Id) then
         declare
            Sep_Par : constant String :=
              Ada.Strings.Unbounded.To_String (UR.Separate_Parent);
         begin
            if Sep_Par'Length > 0 then
               Parent_U := Find_Unit (Ctx_Id, Sep_Par, Want_Body => True);
               if not Unit_Valid (Parent_U) then
                  Parent_U := Find_Unit (Ctx_Id, Sep_Par, Want_Body => False);
               end if;
            end if;
         end;
      end if;

      if not Unit_Valid (Parent_U) and then Unit_Valid (UR.Parent_Unit) then
         if Ctx_Id = Nil_Context_Id
           or else Get_Unit (UR.Parent_Unit).Ctx = Ctx_Id
         then
            Parent_U := UR.Parent_Unit;
         end if;
      end if;

      if not Unit_Valid (Parent_U) then
         return Nil_Element;
      end if;

      declare
         PR : constant Unit_Rec := Get_Unit (Parent_U);
      begin
         if PR.First_Node /= Nil_Node_Id and then PR.Last_Node >= PR.First_Node then
            for N in PR.First_Node .. PR.Last_Node loop
               if Node_Valid (N) then
                  declare
                     NR : constant Node_Rec := Get_Node (N);
                  begin
                     if NR.Elem_Kind = A_Declaration
                       and then NR.Decl_Kind = Want_Stub
                       and then Decl_Has_Name (N, Sub_Nm)
                     then
                        return Make_Elem (N);
                     end if;
                  end;
               end if;
            end loop;
         end if;
      end;

      return Nil_Element;
   end Find_Body_Stub_For_Subunit;

   function Corresponding_Decl_Impl
     (Decl_Node : Node_Id;
      Ctx_Id    : Context_Id) return Asis.Declaration;

   function Corresponding_Body_Impl
     (Decl_Node : Node_Id;
      Ctx_Id    : Context_Id) return Asis.Declaration;

   function Corresponding_Type_Decl_Impl
     (Decl_Node : Node_Id;
      Ctx_Id    : Context_Id) return Asis.Declaration
   is
      Rec : constant Node_Rec := Get_Node (Decl_Node);
      Nm  : constant Name_Id  := First_Decl_Name (Decl_Node);
      Par : constant Node_Id  := Rec.Parent;
   begin
      case Rec.Decl_Kind is
         when An_Incomplete_Type_Declaration |
              A_Private_Type_Declaration |
              A_Private_Extension_Declaration =>
            if Node_Valid (Rec.Sem_Body) and then Rec.Sem_Body /= Decl_Node then
               declare
                  E : constant Element := Node_In_Context (Rec.Sem_Body, Ctx_Id);
               begin
                  if Elem_Node (E) /= Nil_Node_Id then
                     return E;
                  end if;
               end;
            end if;
            if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Decl_Node then
               declare
                  E : constant Element := Node_In_Context (Rec.Sem_Decl, Ctx_Id);
               begin
                  if Elem_Node (E) /= Nil_Node_Id then
                     return E;
                  end if;
               end;
            end if;

            --  Fallback AST search in enclosing declarative region
            if Node_Valid (Par) then
               declare
                  PR  : constant Node_Rec := Get_Node (Par);
                  Res : Node_Id := Nil_Node_Id;
               begin
                  if PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind in
                      A_Package_Declaration | A_Generic_Package_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L2, Nm,
                        An_Ordinary_Type_Declaration,
                        A_Task_Type_Declaration,
                        A_Protected_Type_Declaration,
                        Exclude => Decl_Node);
                     if not Node_Valid (Res) then
                        Res := Search_Slice_For_Decl
                          (PR.L3, Nm,
                           An_Ordinary_Type_Declaration,
                           A_Task_Type_Declaration,
                           A_Protected_Type_Declaration,
                           Exclude => Decl_Node);
                     end if;
                     --  Incomplete type completed in package body (RM 3.10.1(3))
                     if not Node_Valid (Res)
                       and then Rec.Decl_Kind = An_Incomplete_Type_Declaration
                     then
                        declare
                           Body_E : constant Element :=
                             Corresponding_Body_Impl (Par, Ctx_Id);
                           Body_N : constant Node_Id := Elem_Node (Body_E);
                        begin
                           if Node_Valid (Body_N)
                             and then Get_Node (Body_N).Decl_Kind =
                               A_Package_Body_Declaration
                           then
                              Res := Search_Slice_For_Decl
                                (Get_Node (Body_N).L2, Nm,
                                 An_Ordinary_Type_Declaration,
                                 A_Task_Type_Declaration,
                                 A_Protected_Type_Declaration,
                                 Exclude => Decl_Node);
                           end if;
                        end;
                     end if;
                  elsif PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind in
                      A_Package_Body_Declaration | A_Task_Body_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L2, Nm,
                        An_Ordinary_Type_Declaration,
                        A_Task_Type_Declaration,
                        A_Protected_Type_Declaration,
                        Exclude => Decl_Node);
                  elsif PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind in
                      A_Procedure_Body_Declaration |
                      A_Function_Body_Declaration |
                      An_Entry_Body_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L3, Nm,
                        An_Ordinary_Type_Declaration,
                        A_Task_Type_Declaration,
                        A_Protected_Type_Declaration,
                        Exclude => Decl_Node);
                  elsif PR.Elem_Kind = A_Statement
                    and then PR.Stmt_Kind = A_Block_Statement
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L1, Nm,
                        An_Ordinary_Type_Declaration,
                        A_Task_Type_Declaration,
                        A_Protected_Type_Declaration,
                        Exclude => Decl_Node);
                  end if;
                  if Node_Valid (Res) then
                     return Node_In_Context (Res, Ctx_Id);
                  end if;
               end;
            end if;
            return Nil_Element;

         when An_Ordinary_Type_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration =>
            if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Decl_Node then
               declare
                  E : constant Element := Node_In_Context (Rec.Sem_Decl, Ctx_Id);
               begin
                  if Elem_Node (E) /= Nil_Node_Id then
                     return E;
                  end if;
               end;
            end if;

            if Node_Valid (Par) then
               declare
                  PR  : constant Node_Rec := Get_Node (Par);
                  Res : Node_Id := Nil_Node_Id;
               begin
                  if PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind in
                      A_Package_Declaration | A_Generic_Package_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L2, Nm,
                        A_Private_Type_Declaration,
                        A_Private_Extension_Declaration,
                        An_Incomplete_Type_Declaration,
                        Exclude => Decl_Node);
                     if not Node_Valid (Res) then
                        Res := Search_Slice_For_Decl
                          (PR.L3, Nm,
                           An_Incomplete_Type_Declaration,
                           Exclude => Decl_Node);
                     end if;
                  elsif PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind = A_Package_Body_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L2, Nm,
                        An_Incomplete_Type_Declaration,
                        Exclude => Decl_Node);
                     if not Node_Valid (Res) then
                        declare
                           Spec_E : constant Element :=
                             Corresponding_Decl_Impl (Par, Ctx_Id);
                           Spec_N : constant Node_Id := Elem_Node (Spec_E);
                        begin
                           if Node_Valid (Spec_N)
                             and then Get_Node (Spec_N).Decl_Kind in
                               A_Package_Declaration |
                               A_Generic_Package_Declaration
                           then
                              Res := Search_Slice_For_Decl
                                (Get_Node (Spec_N).L3, Nm,
                                 An_Incomplete_Type_Declaration,
                                 Exclude => Decl_Node);
                              if not Node_Valid (Res) then
                                 Res := Search_Slice_For_Decl
                                   (Get_Node (Spec_N).L2, Nm,
                                    An_Incomplete_Type_Declaration,
                                    Exclude => Decl_Node);
                              end if;
                           end if;
                        end;
                     end if;
                  elsif PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind = A_Task_Body_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L2, Nm,
                        An_Incomplete_Type_Declaration,
                        Exclude => Decl_Node);
                  elsif PR.Elem_Kind = A_Declaration
                    and then PR.Decl_Kind in
                      A_Procedure_Body_Declaration |
                      A_Function_Body_Declaration |
                      An_Entry_Body_Declaration
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L3, Nm,
                        An_Incomplete_Type_Declaration,
                        Exclude => Decl_Node);
                  elsif PR.Elem_Kind = A_Statement
                    and then PR.Stmt_Kind = A_Block_Statement
                  then
                     Res := Search_Slice_For_Decl
                       (PR.L1, Nm,
                        An_Incomplete_Type_Declaration,
                        Exclude => Decl_Node);
                  end if;
                  if Node_Valid (Res) then
                     return Node_In_Context (Res, Ctx_Id);
                  end if;
               end;
            end if;
            return Nil_Element;

         when others =>
            Raise_Inappropriate_Element ("Corresponding_Type_Declaration");
      end case;
   end Corresponding_Type_Decl_Impl;

   function Find_Local_Spec
     (Body_Node : Node_Id;
      Kind1     : Declaration_Kinds;
      Kind2     : Declaration_Kinds := Not_A_Declaration) return Node_Id
   is
      Rec : constant Node_Rec := Get_Node (Body_Node);
      Par : constant Node_Id  := Rec.Parent;
      Nm  : constant Name_Id  := First_Decl_Name (Body_Node);
   begin
      if not Node_Valid (Par) then
         return Nil_Node_Id;
      end if;
      declare
         PR : constant Node_Rec := Get_Node (Par);
      begin
         if PR.Elem_Kind = A_Declaration then
            case PR.Decl_Kind is
               when A_Package_Declaration | A_Generic_Package_Declaration =>
                  declare
                     R : constant Node_Id :=
                       Search_Slice_For_Decl (PR.L2, Nm, Kind1, Kind2, Exclude => Body_Node);
                  begin
                     if Node_Valid (R) then
                        return R;
                     end if;
                     return Search_Slice_For_Decl (PR.L3, Nm, Kind1, Kind2, Exclude => Body_Node);
                  end;
               when A_Package_Body_Declaration =>
                  declare
                     R : Node_Id :=
                       Search_Slice_For_Decl (PR.L2, Nm, Kind1, Kind2, Exclude => Body_Node);
                  begin
                     if Node_Valid (R) then
                        return R;
                     end if;
                     --  Check corresponding package spec visible and private parts
                     declare
                        Spec_E : constant Element :=
                          Corresponding_Declaration (Make_Elem (Par));
                        Spec_N : constant Node_Id := Elem_Node (Spec_E);
                     begin
                        if Node_Valid (Spec_N)
                          and then Get_Node (Spec_N).Decl_Kind in
                            A_Package_Declaration | A_Generic_Package_Declaration
                        then
                           R := Search_Slice_For_Decl
                             (Get_Node (Spec_N).L2, Nm, Kind1, Kind2, Exclude => Body_Node);
                           if Node_Valid (R) then
                              return R;
                           end if;
                           return Search_Slice_For_Decl
                             (Get_Node (Spec_N).L3, Nm, Kind1, Kind2, Exclude => Body_Node);
                        end if;
                     end;
                  end;
               when A_Protected_Body_Declaration =>
                  declare
                     Spec_E : constant Element :=
                       Corresponding_Declaration (Make_Elem (Par));
                     Spec_N : constant Node_Id := Elem_Node (Spec_E);
                  begin
                     if Node_Valid (Spec_N) then
                        declare
                           Def_N : Node_Id := Nil_Node_Id;
                           SR    : constant Node_Rec := Get_Node (Spec_N);
                        begin
                           if SR.Decl_Kind = A_Protected_Type_Declaration then
                              Def_N := SR.C2;
                           elsif SR.Decl_Kind = A_Single_Protected_Declaration then
                              Def_N := SR.C1;
                           end if;
                           if Node_Valid (Def_N)
                             and then Get_Node (Def_N).Def_Kind = A_Protected_Definition
                           then
                              declare
                                 DR : constant Node_Rec := Get_Node (Def_N);
                                 R  : constant Node_Id :=
                                   Search_Slice_For_Decl (DR.L1, Nm, Kind1, Kind2, Exclude => Body_Node);
                              begin
                                 if Node_Valid (R) then
                                    return R;
                                 end if;
                                 return Search_Slice_For_Decl (DR.L2, Nm, Kind1, Kind2, Exclude => Body_Node);
                              end;
                           end if;
                        end;
                     end if;
                  end;
               when A_Task_Body_Declaration =>
                  return Search_Slice_For_Decl (PR.L2, Nm, Kind1, Kind2, Exclude => Body_Node);
               when A_Procedure_Body_Declaration |
                    A_Function_Body_Declaration |
                    An_Entry_Body_Declaration =>
                  return Search_Slice_For_Decl (PR.L3, Nm, Kind1, Kind2, Exclude => Body_Node);
               when others =>
                  null;
            end case;
         elsif PR.Elem_Kind = A_Statement
           and then PR.Stmt_Kind = A_Block_Statement
         then
            return Search_Slice_For_Decl (PR.L1, Nm, Kind1, Kind2, Exclude => Body_Node);
         end if;
      end;
      return Nil_Node_Id;
   end Find_Local_Spec;

   function Inherited_Parent_Subp (N : Node_Id) return Node_Id is
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Node_Valid (Rec.Sem_Decl)
        and then Rec.Sem_Decl /= N
        and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Declaration
      then
         return Rec.Sem_Decl;
      elsif Node_Valid (Rec.Sem_Inst_From)
        and then Rec.Sem_Inst_From /= N
        and then Get_Node (Rec.Sem_Inst_From).Elem_Kind = A_Declaration
      then
         return Rec.Sem_Inst_From;
      elsif Node_Valid (Rec.Sem_Extra)
        and then Rec.Sem_Extra /= N
        and then Get_Node (Rec.Sem_Extra).Elem_Kind = A_Declaration
      then
         return Rec.Sem_Extra;
      end if;
      return Nil_Node_Id;
   end Inherited_Parent_Subp;

   function Simple_Mark_Name (Expr : Node_Id) return Name_Id is
      ER : Node_Rec;
   begin
      if not Node_Valid (Expr) then
         return Nil_Name_Id;
      end if;
      ER := Get_Node (Expr);
      if ER.Elem_Kind = An_Expression
        and then ER.Expr_Kind = A_Selected_Component
        and then Node_Valid (ER.C2)
      then
         return Get_Node (ER.C2).Name;
      end if;
      return ER.Name;
   end Simple_Mark_Name;

   function Profiles_Compatible
     (Spec_Node : Node_Id;
      Cand_Node : Node_Id) return Boolean
   is
      SR : constant Node_Rec := Get_Node (Spec_Node);
      CR : constant Node_Rec := Get_Node (Cand_Node);
      SP : Node_Vecs.Vector;
      CP : Node_Vecs.Vector;

      procedure Collect_Param_Marks
        (Slice : List_Slice;
         Marks : in out Node_Vecs.Vector)
      is
      begin
         for I in 1 .. List_Length (Slice) loop
            declare
               P : constant Node_Id := List_Item (Slice, I);
            begin
               if Node_Valid (P) then
                  declare
                     PR  : constant Node_Rec := Get_Node (P);
                     Cnt : constant Natural  :=
                       Natural'Max (1, List_Length (PR.L1));
                  begin
                     for K in 1 .. Cnt loop
                        Marks.Append (PR.C1);
                     end loop;
                  end;
               end if;
            end;
         end loop;
      end Collect_Param_Marks;

      function Marks_Match (M1, M2 : Node_Id) return Boolean is
      begin
         if not Node_Valid (M1) or else not Node_Valid (M2) then
            return True;
         end if;
         declare
            T1 : constant Node_Id := Resolve_Name_To_Decl (M1);
            T2 : constant Node_Id := Resolve_Name_To_Decl (M2);
         begin
            if Node_Valid (T1) and then Node_Valid (T2) then
               return T1 = T2;
            end if;
         end;
         return Same_Name (Simple_Mark_Name (M1), Simple_Mark_Name (M2));
      end Marks_Match;
   begin
      Collect_Param_Marks (SR.L2, SP);
      Collect_Param_Marks (CR.L2, CP);
      if Natural (SP.Length) /= Natural (CP.Length) then
         return False;
      end if;
      for I in 1 .. Natural (SP.Length) loop
         if not Marks_Match (SP.Element (I), CP.Element (I)) then
            return False;
         end if;
      end loop;
      if SR.Decl_Kind = A_Function_Declaration then
         if not Marks_Match (SR.C1, CR.C1) then
            return False;
         end if;
      end if;
      return True;
   end Profiles_Compatible;

   function Search_Slice_For_Body
     (Slice       : List_Slice;
      Spec_Node   : Node_Id;
      Target_Name : Name_Id;
      Kind1       : Declaration_Kinds;
      Kind2       : Declaration_Kinds := Not_A_Declaration;
      Ren_Kind    : Declaration_Kinds := Not_A_Declaration) return Node_Id
   is
      Body_Fallback : Node_Id := Nil_Node_Id;
      Ren_Fallback  : Node_Id := Nil_Node_Id;
      Is_Subp_Spec  : constant Boolean :=
        Get_Node (Spec_Node).Decl_Kind in
          A_Procedure_Declaration | A_Function_Declaration;
   begin
      --  Pass 1: exact semantic link (Sem_Decl = Spec_Node)
      for I in 1 .. List_Length (Slice) loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) and then Item /= Spec_Node then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Declaration
                    and then (IR.Decl_Kind = Kind1
                              or else (Kind2 /= Not_A_Declaration
                                       and then IR.Decl_Kind = Kind2)
                              or else (Ren_Kind /= Not_A_Declaration
                                       and then IR.Decl_Kind = Ren_Kind))
                    and then IR.Sem_Decl = Spec_Node
                  then
                     return Item;
                  end if;
               end;
            end if;
         end;
      end loop;

      --  Pass 2: name/profile match fallback
      for I in 1 .. List_Length (Slice) loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) and then Item /= Spec_Node then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Declaration
                    and then Decl_Has_Name (Item, Target_Name)
                  then
                     if IR.Decl_Kind = Kind1
                       or else (Kind2 /= Not_A_Declaration
                                and then IR.Decl_Kind = Kind2)
                     then
                        if not Is_Subp_Spec
                          or else Profiles_Compatible (Spec_Node, Item)
                        then
                           return Item;
                        elsif not Node_Valid (Body_Fallback) then
                           Body_Fallback := Item;
                        end if;
                     elsif Ren_Kind /= Not_A_Declaration
                       and then IR.Decl_Kind = Ren_Kind
                       and then not Node_Valid (Ren_Fallback)
                       and then not Node_Valid (IR.Sem_Decl)
                       and then Profiles_Compatible (Spec_Node, Item)
                     then
                        Ren_Fallback := Item;
                     end if;
                  end if;
               end;
            end if;
         end;
      end loop;

      if Node_Valid (Body_Fallback) then
         return Body_Fallback;
      end if;
      return Ren_Fallback;
   end Search_Slice_For_Body;

   function Find_Import_Pragma_For_Decl
     (Decl_Node : Node_Id;
      Ctx_Id    : Context_Id) return Node_Id
   is
      Rec : constant Node_Rec := Get_Node (Decl_Node);
      Par : constant Node_Id  := Rec.Parent;
      Nm  : constant Name_Id  := First_Decl_Name (Decl_Node);
      Res : Node_Id := Nil_Node_Id;
   begin
      if Nm = Nil_Name_Id then
         return Nil_Node_Id;
      end if;

      if Node_Valid (Par) then
         declare
            PR : constant Node_Rec := Get_Node (Par);
         begin
            if PR.Elem_Kind = A_Declaration then
               case PR.Decl_Kind is
                  when A_Package_Declaration | A_Generic_Package_Declaration =>
                     Res := Search_Slice_For_Import_Pragma (PR.L2, Nm);
                     if not Node_Valid (Res) then
                        Res := Search_Slice_For_Import_Pragma (PR.L3, Nm);
                     end if;
                     if not Node_Valid (Res) then
                        declare
                           Body_E : constant Element :=
                             Corresponding_Body_Impl (Par, Ctx_Id);
                           Body_N : constant Node_Id := Elem_Node (Body_E);
                        begin
                           if Node_Valid (Body_N)
                             and then Get_Node (Body_N).Decl_Kind =
                               A_Package_Body_Declaration
                           then
                              Res := Search_Slice_For_Import_Pragma
                                (Get_Node (Body_N).L2, Nm);
                           end if;
                        end;
                     end if;
                  when A_Package_Body_Declaration |
                       A_Task_Body_Declaration |
                       A_Protected_Body_Declaration =>
                     Res := Search_Slice_For_Import_Pragma (PR.L2, Nm);
                  when A_Procedure_Body_Declaration |
                       A_Function_Body_Declaration |
                       An_Entry_Body_Declaration =>
                     Res := Search_Slice_For_Import_Pragma (PR.L3, Nm);
                  when others =>
                     null;
               end case;
            elsif PR.Elem_Kind = A_Statement
              and then PR.Stmt_Kind = A_Block_Statement
            then
               Res := Search_Slice_For_Import_Pragma (PR.L1, Nm);
            elsif PR.Elem_Kind = A_Definition
              and then PR.Def_Kind = A_Protected_Definition
            then
               Res := Search_Slice_For_Import_Pragma (PR.L1, Nm);
               if not Node_Valid (Res) then
                  Res := Search_Slice_For_Import_Pragma (PR.L2, Nm);
               end if;
            end if;
         end;
      elsif Unit_Valid (Rec.Unit) then
         Res := Search_Slice_For_Import_Pragma
           (Get_Unit (Rec.Unit).Comp_Pragmas, Nm);
      end if;

      return Res;
   end Find_Import_Pragma_For_Decl;

   function Find_Local_Body
     (Spec_Node : Node_Id;
      Kind1     : Declaration_Kinds;
      Kind2     : Declaration_Kinds := Not_A_Declaration;
      Ren_Kind  : Declaration_Kinds := Not_A_Declaration;
      Ctx_Id    : Context_Id        := Nil_Context_Id) return Node_Id
   is
      Rec : constant Node_Rec := Get_Node (Spec_Node);
      Par : constant Node_Id  := Rec.Parent;
      Nm  : constant Name_Id  := First_Decl_Name (Spec_Node);
   begin
      if not Node_Valid (Par) then
         return Nil_Node_Id;
      end if;
      declare
         PR : constant Node_Rec := Get_Node (Par);
      begin
         if PR.Elem_Kind = A_Declaration then
            case PR.Decl_Kind is
               when A_Package_Declaration | A_Generic_Package_Declaration =>
                  declare
                     Body_E : constant Element :=
                       Corresponding_Body_Impl (Par, Ctx_Id);
                     Body_N : constant Node_Id := Elem_Node (Body_E);
                  begin
                     if Node_Valid (Body_N)
                       and then Get_Node (Body_N).Decl_Kind =
                         A_Package_Body_Declaration
                     then
                        return Search_Slice_For_Body
                          (Get_Node (Body_N).L2, Spec_Node, Nm,
                           Kind1, Kind2, Ren_Kind);
                     end if;
                  end;
               when A_Package_Body_Declaration | A_Task_Body_Declaration =>
                  return Search_Slice_For_Body
                    (PR.L2, Spec_Node, Nm, Kind1, Kind2, Ren_Kind);
               when A_Procedure_Body_Declaration |
                    A_Function_Body_Declaration |
                    An_Entry_Body_Declaration =>
                  return Search_Slice_For_Body
                    (PR.L3, Spec_Node, Nm, Kind1, Kind2, Ren_Kind);
               when others =>
                  null;
            end case;
         elsif PR.Elem_Kind = A_Statement
           and then PR.Stmt_Kind = A_Block_Statement
         then
            return Search_Slice_For_Body
              (PR.L1, Spec_Node, Nm, Kind1, Kind2, Ren_Kind);
         elsif PR.Elem_Kind = A_Definition
           and then PR.Def_Kind = A_Protected_Definition
         then
            declare
               Prot_Decl : constant Node_Id := PR.Parent;
            begin
               if Node_Valid (Prot_Decl) then
                  declare
                     PB_E : constant Element :=
                       Corresponding_Body_Impl (Prot_Decl, Ctx_Id);
                     PB_N : constant Node_Id := Elem_Node (PB_E);
                  begin
                     if Node_Valid (PB_N)
                       and then Get_Node (PB_N).Decl_Kind =
                         A_Protected_Body_Declaration
                     then
                        return Search_Slice_For_Body
                          (Get_Node (PB_N).L2, Spec_Node, Nm,
                           Kind1, Kind2, Ren_Kind);
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Find_Local_Body;

   function Corresponding_Decl_Impl
     (Decl_Node : Node_Id;
      Ctx_Id    : Context_Id) return Asis.Declaration
   is
      Rec : constant Node_Rec := Get_Node (Decl_Node);
   begin
      case Rec.Decl_Kind is
         when A_Function_Declaration |
              A_Procedure_Declaration =>
            if Rec.Is_Part_Of_Inherited then
               declare
                  Cur  : Node_Id := Decl_Node;
                  Next : Node_Id;
               begin
                  for Step in 1 .. 1024 loop
                     exit when not Node_Valid (Cur)
                       or else not Get_Node (Cur).Is_Part_Of_Inherited;
                     Next := Inherited_Parent_Subp (Cur);
                     exit when not Node_Valid (Next);
                     Cur := Next;
                  end loop;
                  return Node_In_Context (Cur, Ctx_Id);
               end;
            end if;
            if Rec.Is_Part_Of_Implicit
              and then Node_Valid (Rec.Sem_Decl)
              and then Rec.Sem_Decl /= Decl_Node
            then
               return Node_In_Context (Rec.Sem_Decl, Ctx_Id);
            end if;
            return Node_In_Context (Decl_Node, Ctx_Id);

         when A_Generic_Function_Declaration |
              A_Generic_Package_Declaration |
              A_Generic_Procedure_Declaration |
              A_Package_Declaration |
              A_Package_Renaming_Declaration |
              A_Single_Task_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              A_Single_Protected_Declaration |
              An_Entry_Declaration =>
            if Rec.Is_Part_Of_Implicit
              and then Node_Valid (Rec.Sem_Decl)
              and then Rec.Sem_Decl /= Decl_Node
            then
               return Node_In_Context (Rec.Sem_Decl, Ctx_Id);
            end if;
            return Node_In_Context (Decl_Node, Ctx_Id);

         when A_Generic_Package_Renaming_Declaration |
              A_Generic_Procedure_Renaming_Declaration |
              A_Generic_Function_Renaming_Declaration =>
            return Node_In_Context (Decl_Node, Ctx_Id);

         when A_Function_Renaming_Declaration |
              A_Procedure_Renaming_Declaration =>
            --  Renaming-as-body has Sem_Decl pointing to the completed spec.
            if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Decl_Node then
               declare
                  SR        : constant Node_Rec := Get_Node (Rec.Sem_Decl);
                  Want_Spec : constant Declaration_Kinds :=
                    (if Rec.Decl_Kind = A_Function_Renaming_Declaration
                     then A_Function_Declaration
                     else A_Procedure_Declaration);
               begin
                  if SR.Elem_Kind = A_Declaration
                    and then SR.Decl_Kind = Want_Spec
                    and then (SR.Sem_Body = Decl_Node
                              or else not Rec.Is_Part_Of_Implicit)
                  then
                     return Node_In_Context (Rec.Sem_Decl, Ctx_Id);
                  end if;
               end;
            end if;
            return Node_In_Context (Decl_Node, Ctx_Id);

         when A_Function_Instantiation |
              A_Package_Instantiation |
              A_Procedure_Instantiation |
              A_Formal_Package_Declaration |
              A_Formal_Package_Declaration_With_Box =>
            return Node_In_Context (Rec.Sem_Decl, Ctx_Id);

         when A_Function_Body_Declaration |
              A_Function_Body_Stub |
              A_Package_Body_Declaration |
              A_Package_Body_Stub |
              A_Procedure_Body_Declaration |
              A_Procedure_Body_Stub |
              A_Task_Body_Declaration |
              A_Task_Body_Stub |
              A_Protected_Body_Declaration |
              A_Protected_Body_Stub |
              An_Entry_Body_Declaration =>
            if Is_Subunit (Make_Elem (Decl_Node)) then
               return Nil_Element;
            end if;
            if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Decl_Node then
               declare
                  E : constant Element := Node_In_Context (Rec.Sem_Decl, Ctx_Id);
               begin
                  if Elem_Node (E) /= Nil_Node_Id then
                     return E;
                  end if;
               end;
            end if;

            --  Library-unit body -> look up corresponding declaration unit
            if Unit_Valid (Rec.Unit)
              and then Get_Unit (Rec.Unit).Unit_Decl = Decl_Node
            then
               declare
                  UR : constant Unit_Rec := Get_Unit (Rec.Unit);
                  Spec_U : Unit_Id := Nil_Unit_Id;
               begin
                  if Ctx_Id /= Nil_Context_Id
                    and then Ctx_Id /= UR.Ctx
                    and then Context_Exists (Ctx_Id)
                  then
                     Spec_U := Find_Unit
                       (Ctx_Id,
                        Ada.Strings.Unbounded.To_String (UR.Full_Name),
                        Want_Body => False);
                  elsif Unit_Valid (UR.Corresp_Decl) then
                     Spec_U := UR.Corresp_Decl;
                  elsif Ctx_Id /= Nil_Context_Id and then Context_Exists (Ctx_Id) then
                     Spec_U := Find_Unit
                       (Ctx_Id,
                        Ada.Strings.Unbounded.To_String (UR.Full_Name),
                        Want_Body => False);
                  end if;
                  if Unit_Valid (Spec_U)
                    and then Spec_U /= Rec.Unit
                    and then Node_Valid (Get_Unit (Spec_U).Unit_Decl)
                  then
                     return Make_Elem (Get_Unit (Spec_U).Unit_Decl);
                  end if;
               end;
            end if;

            --  Local body / stub fallback search
            declare
               Found : Node_Id := Nil_Node_Id;
            begin
               case Rec.Decl_Kind is
                  when A_Function_Body_Declaration | A_Function_Body_Stub =>
                     Found := Find_Local_Spec
                       (Decl_Node, A_Function_Declaration,
                        A_Generic_Function_Declaration);
                  when A_Procedure_Body_Declaration | A_Procedure_Body_Stub =>
                     Found := Find_Local_Spec
                       (Decl_Node, A_Procedure_Declaration,
                        A_Generic_Procedure_Declaration);
                  when A_Package_Body_Declaration | A_Package_Body_Stub =>
                     Found := Find_Local_Spec
                       (Decl_Node, A_Package_Declaration,
                        A_Generic_Package_Declaration);
                  when A_Task_Body_Declaration | A_Task_Body_Stub =>
                     Found := Find_Local_Spec
                       (Decl_Node, A_Task_Type_Declaration,
                        A_Single_Task_Declaration);
                  when A_Protected_Body_Declaration | A_Protected_Body_Stub =>
                     Found := Find_Local_Spec
                       (Decl_Node, A_Protected_Type_Declaration,
                        A_Single_Protected_Declaration);
                  when An_Entry_Body_Declaration =>
                     Found := Find_Local_Spec (Decl_Node, An_Entry_Declaration);
                  when others =>
                     null;
               end case;
               if Node_Valid (Found) then
                  return Node_In_Context (Found, Ctx_Id);
               end if;
            end;
            return Nil_Element;

         when others =>
            Raise_Inappropriate_Element ("Corresponding_Declaration");
      end case;
   end Corresponding_Decl_Impl;

   function Corresponding_Body_Impl
     (Decl_Node : Node_Id;
      Ctx_Id    : Context_Id) return Asis.Declaration
   is
      Rec : constant Node_Rec := Get_Node (Decl_Node);
   begin
      case Rec.Decl_Kind is
         when A_Function_Body_Declaration |
              A_Function_Body_Stub |
              A_Function_Renaming_Declaration |
              A_Package_Body_Declaration |
              A_Package_Body_Stub |
              A_Package_Renaming_Declaration |
              A_Procedure_Body_Declaration |
              A_Procedure_Renaming_Declaration |
              A_Procedure_Body_Stub |
              A_Task_Body_Declaration |
              A_Task_Body_Stub |
              A_Protected_Body_Declaration |
              A_Protected_Body_Stub |
              A_Generic_Package_Renaming_Declaration |
              A_Generic_Procedure_Renaming_Declaration |
              A_Generic_Function_Renaming_Declaration |
              An_Entry_Body_Declaration =>
            return Node_In_Context (Decl_Node, Ctx_Id);

         when A_Function_Declaration |
              A_Procedure_Declaration |
              A_Generic_Package_Declaration |
              A_Generic_Procedure_Declaration |
              A_Generic_Function_Declaration |
              A_Package_Declaration |
              A_Single_Task_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              A_Single_Protected_Declaration |
              A_Function_Instantiation |
              A_Package_Instantiation |
              A_Procedure_Instantiation |
              A_Formal_Package_Declaration |
              A_Formal_Package_Declaration_With_Box |
              An_Entry_Declaration =>
            if Rec.Is_Part_Of_Inherited
              and then Rec.Decl_Kind in
                A_Function_Declaration | A_Procedure_Declaration
            then
               declare
                  Orig   : constant Asis.Declaration :=
                    Corresponding_Decl_Impl (Decl_Node, Ctx_Id);
                  Orig_N : constant Node_Id := Elem_Node (Orig);
               begin
                  if Node_Valid (Orig_N)
                    and then Orig_N /= Decl_Node
                    and then not Get_Node (Orig_N).Is_Part_Of_Inherited
                  then
                     return Corresponding_Body_Impl (Orig_N, Ctx_Id);
                  end if;
               end;
            end if;

            if Node_Valid (Rec.Sem_Body) then
               declare
                  E : constant Element := Node_In_Context (Rec.Sem_Body, Ctx_Id);
               begin
                  if Elem_Node (E) /= Nil_Node_Id then
                     return E;
                  end if;
               end;
            end if;

            --  Deferred generic instantiation body lookup: if Sem_Body was not
            --  available at instantiation time, check whether the template now
            --  has a body in Ctx_Id and clone/cache it on demand.
            if Rec.Decl_Kind in
              A_Package_Instantiation |
              A_Procedure_Instantiation |
              A_Function_Instantiation
            then
               declare
                  Gen_Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Rec.Sem_Decl)
                    and then Node_Valid (Get_Node (Rec.Sem_Decl).Sem_Inst_From)
                  then
                     Gen_Decl := Get_Node (Rec.Sem_Decl).Sem_Inst_From;
                  elsif Node_Valid (Rec.C1) then
                     Gen_Decl := Resolve_Name_To_Decl (Rec.C1);
                  end if;

                  for Step in 1 .. 64 loop
                     exit when not Node_Valid (Gen_Decl);
                     if Get_Node (Gen_Decl).Decl_Kind in
                       A_Generic_Package_Renaming_Declaration |
                       A_Generic_Procedure_Renaming_Declaration |
                       A_Generic_Function_Renaming_Declaration
                     then
                        declare
                           Next : Node_Id :=
                             Resolve_Name_To_Decl (Get_Node (Gen_Decl).C2);
                        begin
                           if not Node_Valid (Next)
                             and then Node_Valid (Get_Node (Gen_Decl).Sem_Decl)
                           then
                              Next := Get_Node (Gen_Decl).Sem_Decl;
                           end if;
                           exit when not Node_Valid (Next) or else Next = Gen_Decl;
                           Gen_Decl := Next;
                        end;
                     else
                        exit;
                     end if;
                  end loop;

                  if Node_Valid (Gen_Decl)
                    and then Get_Node (Gen_Decl).Decl_Kind in A_Generic_Declaration
                  then
                     declare
                        Gen_Body_E : constant Asis.Declaration :=
                          Corresponding_Body_Impl (Gen_Decl, Ctx_Id);
                        Gen_Body_N : Node_Id := Elem_Node (Gen_Body_E);
                     begin
                        if not Node_Valid (Gen_Body_N)
                          and then Node_Valid (Get_Node (Gen_Decl).Sem_Body)
                        then
                           Gen_Body_N :=
                             Elem_Node
                               (Node_In_Context
                                  (Get_Node (Gen_Decl).Sem_Body, Ctx_Id));
                        end if;

                        if Node_Valid (Gen_Body_N) then
                           if Get_Node (Gen_Body_N).Elem_Kind = A_Pragma then
                              return Node_In_Context (Gen_Body_N, Ctx_Id);
                           end if;

                           if Ctx_Id = Nil_Context_Id
                             or else not Unit_Valid (Rec.Unit)
                             or else Get_Unit (Rec.Unit).Ctx = Ctx_Id
                           then
                              declare
                                 Node_Map    : Node_Node_Maps.Map;
                                 Cloned_Body : Node_Id;
                                 Inst_Name   : constant Name_Id :=
                                   First_Decl_Name (Decl_Node);
                              begin
                                 if Node_Valid (Rec.Sem_Decl) then
                                    Node_Map.Include (Gen_Decl, Rec.Sem_Decl);
                                 end if;
                                 Cloned_Body := Clone_Subtree
                                   (Root      => Gen_Body_N,
                                    Dest_Unit => Rec.Unit,
                                    New_Par   => Decl_Node,
                                    Node_Map  => Node_Map,
                                    Mark_Inst => True);
                                 if Node_Valid (Cloned_Body) then
                                    declare
                                       CBR      : Node_Rec := Get_Node (Cloned_Body);
                                       Inst_Rec : Node_Rec := Get_Node (Decl_Node);
                                    begin
                                       if Node_Valid (Rec.Sem_Decl) then
                                          CBR.Sem_Decl := Rec.Sem_Decl;
                                       end if;
                                       CBR.Is_Part_Of_Instance := True;
                                       CBR.Sem_Inst_From       := Gen_Body_N;
                                       Set_Node (Cloned_Body, CBR);

                                       if Inst_Name /= Nil_Name_Id
                                         and then List_Length (CBR.L1) > 0
                                       then
                                          declare
                                             BD  : constant Node_Id :=
                                               List_Item (CBR.L1, 1);
                                             BDR : Node_Rec;
                                          begin
                                             if Node_Valid (BD) then
                                                BDR      := Get_Node (BD);
                                                BDR.Name := Inst_Name;
                                                Set_Node (BD, BDR);
                                             end if;
                                          end;
                                       end if;

                                       Inst_Rec.Sem_Body := Cloned_Body;
                                       Set_Node (Decl_Node, Inst_Rec);
                                    end;
                                    return Node_In_Context (Cloned_Body, Ctx_Id);
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
               end;
               return Nil_Element;
            end if;

            --  Library-unit spec -> look up corresponding body unit
            if Unit_Valid (Rec.Unit)
              and then Get_Unit (Rec.Unit).Unit_Decl = Decl_Node
              and then Rec.Decl_Kind not in
                A_Function_Instantiation |
                A_Package_Instantiation |
                A_Procedure_Instantiation |
                A_Formal_Package_Declaration |
                A_Formal_Package_Declaration_With_Box
            then
               declare
                  UR     : constant Unit_Rec := Get_Unit (Rec.Unit);
                  Body_U : Unit_Id := Nil_Unit_Id;
               begin
                  if Ctx_Id /= Nil_Context_Id
                    and then Ctx_Id /= UR.Ctx
                    and then Context_Exists (Ctx_Id)
                  then
                     Body_U := Find_Unit
                       (Ctx_Id,
                        Ada.Strings.Unbounded.To_String (UR.Full_Name),
                        Want_Body => True);
                  elsif Unit_Valid (UR.Corresp_Body) then
                     Body_U := UR.Corresp_Body;
                  elsif Ctx_Id /= Nil_Context_Id and then Context_Exists (Ctx_Id) then
                     Body_U := Find_Unit
                       (Ctx_Id,
                        Ada.Strings.Unbounded.To_String (UR.Full_Name),
                        Want_Body => True);
                  end if;
                  if Unit_Valid (Body_U)
                    and then Body_U /= Rec.Unit
                    and then Node_Valid (Get_Unit (Body_U).Unit_Decl)
                  then
                     return Make_Elem (Get_Unit (Body_U).Unit_Decl);
                  end if;
               end;
            end if;

            --  Local spec fallback search
            declare
               Found : Node_Id := Nil_Node_Id;
            begin
               case Rec.Decl_Kind is
                  when A_Function_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Function_Body_Declaration,
                        A_Function_Body_Stub,
                        Ren_Kind => A_Function_Renaming_Declaration,
                        Ctx_Id   => Ctx_Id);
                  when A_Generic_Function_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Function_Body_Declaration,
                        A_Function_Body_Stub,
                        Ctx_Id => Ctx_Id);
                  when A_Procedure_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Procedure_Body_Declaration,
                        A_Procedure_Body_Stub,
                        Ren_Kind => A_Procedure_Renaming_Declaration,
                        Ctx_Id   => Ctx_Id);
                  when A_Generic_Procedure_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Procedure_Body_Declaration,
                        A_Procedure_Body_Stub,
                        Ctx_Id => Ctx_Id);
                  when A_Package_Declaration | A_Generic_Package_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Package_Body_Declaration,
                        A_Package_Body_Stub,
                        Ctx_Id => Ctx_Id);
                  when A_Task_Type_Declaration | A_Single_Task_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Task_Body_Declaration,
                        A_Task_Body_Stub,
                        Ctx_Id => Ctx_Id);
                  when A_Protected_Type_Declaration | A_Single_Protected_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, A_Protected_Body_Declaration,
                        A_Protected_Body_Stub,
                        Ctx_Id => Ctx_Id);
                  when An_Entry_Declaration =>
                     Found := Find_Local_Body
                       (Decl_Node, An_Entry_Body_Declaration,
                        Ctx_Id => Ctx_Id);
                  when others =>
                     null;
               end case;
               if not Node_Valid (Found)
                 and then Rec.Decl_Kind in
                   A_Function_Declaration | A_Procedure_Declaration
               then
                  Found := Find_Import_Pragma_For_Decl (Decl_Node, Ctx_Id);
               end if;
               if Node_Valid (Found) then
                  return Node_In_Context (Found, Ctx_Id);
               end if;
            end;
            return Nil_Element;

         when others =>
            Raise_Inappropriate_Element ("Corresponding_Body");
      end case;
   end Corresponding_Body_Impl;

   function Is_Tagged_Type_Decl (Decl_Node : Node_Id) return Boolean is
      Cur : Node_Id := Decl_Node;
   begin
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind /= A_Declaration then
               return False;
            end if;
            if CR.Is_Tagged then
               return True;
            end if;
            case CR.Decl_Kind is
               when A_Subtype_Declaration =>
                  declare
                     Next : constant Node_Id := Unwind_One_Subtype (Cur);
                  begin
                     exit when not Node_Valid (Next) or else Next = Cur;
                     Cur := Next;
                  end;
               when An_Ordinary_Type_Declaration |
                    A_Private_Type_Declaration |
                    A_Private_Extension_Declaration |
                    A_Formal_Type_Declaration =>
                  if Node_Valid (CR.C2) then
                     declare
                        VR : constant Node_Rec := Get_Node (CR.C2);
                     begin
                        if VR.Is_Tagged then
                           return True;
                        end if;
                        if VR.Def_Kind in
                          A_Tagged_Private_Type_Definition |
                          A_Private_Extension_Definition
                        then
                           return True;
                        end if;
                        if VR.Def_Kind = A_Type_Definition
                          and then VR.Type_Kind in
                            A_Tagged_Record_Type_Definition |
                            A_Derived_Record_Extension_Definition
                        then
                           return True;
                        end if;
                        if VR.Def_Kind = A_Formal_Type_Definition
                          and then VR.Formal_Type_Kind =
                            A_Formal_Tagged_Private_Type_Definition
                        then
                           return True;
                        end if;
                     end;
                  end if;
                  return False;
               when others =>
                  return False;
            end case;
         end;
      end loop;
      return False;
   end Is_Tagged_Type_Decl;

   function Strip_Line_Comment (S : String) return String is
      In_Str : Boolean := False;
   begin
      for I in S'Range loop
         if S (I) = '"' then
            In_Str := not In_Str;
         elsif not In_Str
           and then S (I) = '-'
           and then I < S'Last
           and then S (I + 1) = '-'
         then
            return S (S'First .. I - 1);
         end if;
      end loop;
      return S;
   end Strip_Line_Comment;

   function Is_Ident_Char (C : Character) return Boolean is
   begin
      return C in 'a' .. 'z'
        or else C in 'A' .. 'Z'
        or else C in '0' .. '9'
        or else C = '_';
   end Is_Ident_Char;

   -- =========================================================================
   -- 15.1  function Names
   -- =========================================================================

   function Names (Declaration : in Asis.Declaration)
                  return Asis.Defining_Name_List
   is
      N   : constant Node_Id  := Get_Decl_Node (Declaration, "Names");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind = An_Ordinary_Type_Declaration
        and then Node_Valid (Rec.C2)
        and then Get_Node (Rec.C2).Def_Kind = A_Type_Definition
        and then Get_Node (Rec.C2).Type_Kind = A_Root_Type_Definition
      then
         return Nil_Element_List;
      end if;
      return List_To_Elems (Rec.L1);
   end Names;

   -- =========================================================================
   -- 15.2  function Defining_Name_Image
   -- =========================================================================

   function Defining_Name_Image
     (Defining_Name : in Asis.Defining_Name) return Program_Text
   is
      N   : constant Node_Id := Elem_Node (Defining_Name);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N)
        or else Get_Node (N).Elem_Kind /= A_Defining_Name
      then
         Raise_Inappropriate_Element ("Defining_Name_Image");
      end if;
      Rec := Get_Node (N);
      if Rec.Def_Name_Kind = A_Defining_Expanded_Name
        and then Node_Valid (Rec.C1)
        and then Node_Valid (Rec.C2)
      then
         return Expr_Name_Image (Rec.C1)
           & "."
           & Defining_Name_Image (Make_Elem (Rec.C2));
      end if;
      return Name_Wide (Rec.Name);
   end Defining_Name_Image;

   -- =========================================================================
   -- 15.3  function Position_Number_Image
   -- =========================================================================

   function Position_Number_Image
     (Defining_Name : in Asis.Defining_Name) return Wide_String
   is
      N     : constant Node_Id := Elem_Node (Defining_Name);
      Rec   : Node_Rec;
      Found : Boolean;
      Pos   : Integer;
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element ("Position_Number_Image");
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Defining_Name
        or else Rec.Def_Name_Kind not in
          A_Defining_Character_Literal | A_Defining_Enumeration_Literal
      then
         Raise_Inappropriate_Element ("Position_Number_Image");
      end if;
      Pos := Enum_Literal_Position (N, Found);
      return Integer'Wide_Image (Pos);
   end Position_Number_Image;

   -- =========================================================================
   -- 15.4  function Representation_Value_Image
   -- =========================================================================

   function Representation_Value_Image
     (Defining_Name : in Asis.Defining_Name) return Wide_String
   is
      N        : constant Node_Id := Elem_Node (Defining_Name);
      Rec      : Node_Rec;
      Found    : Boolean;
      Pos      : Integer;
      Lit_Spec : Node_Id;
      Enum_Def : Node_Id;
      Type_Dcl : Node_Id;
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element ("Representation_Value_Image");
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Defining_Name
        or else Rec.Def_Name_Kind not in
          A_Defining_Character_Literal | A_Defining_Enumeration_Literal
      then
         Raise_Inappropriate_Element ("Representation_Value_Image");
      end if;

      Pos := Enum_Literal_Position (N, Found);

      --  Check for an explicit enumeration representation clause on the type
      Lit_Spec := Rec.Parent;
      if Node_Valid (Lit_Spec) then
         Enum_Def := Get_Node (Lit_Spec).Parent;
         if Node_Valid (Enum_Def) then
            Type_Dcl := Get_Node (Enum_Def).Parent;
            if Node_Valid (Type_Dcl)
              and then Get_Node (Type_Dcl).Elem_Kind = A_Declaration
            then
               declare
                  Clauses : constant Representation_Clause_List :=
                    Corresponding_Representation_Clauses (Make_Elem (Type_Dcl));
               begin
                  for C of Clauses loop
                     declare
                        CN : constant Node_Id  := Elem_Node (C);
                        CR : constant Node_Rec := Get_Node (CN);
                     begin
                        if CR.Rep_Clause_Kind =
                          An_Enumeration_Representation_Clause
                          and then Node_Valid (CR.C2)
                        then
                           declare
                              Agg  : constant Node_Rec := Get_Node (CR.C2);
                              Assocs : constant List_Slice := Agg.L1;
                              Val_Expr : Node_Id := Nil_Node_Id;
                           begin
                              for I in 1 .. List_Length (Assocs) loop
                                 declare
                                    AN : constant Node_Id  := List_Item (Assocs, I);
                                    AR : constant Node_Rec := Get_Node (AN);
                                 begin
                                    if List_Length (AR.L1) = 0 then
                                       if Found and then I - 1 = Pos then
                                          Val_Expr := AR.C2;
                                          exit;
                                       end if;
                                    else
                                       for J in 1 .. List_Length (AR.L1) loop
                                          declare
                                             Ch : constant Node_Id :=
                                               List_Item (AR.L1, J);
                                          begin
                                             if Node_Valid (Ch)
                                               and then Same_Name
                                                 (Get_Node (Ch).Name, Rec.Name)
                                             then
                                                Val_Expr := AR.C2;
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                       exit when Node_Valid (Val_Expr);
                                    end if;
                                 end;
                              end loop;
                              if Node_Valid (Val_Expr) then
                                 declare
                                    Ok  : Boolean;
                                    Val : constant Integer :=
                                      Eval_Simple_Int (Val_Expr, Ok);
                                 begin
                                    if Ok then
                                       return Integer'Wide_Image (Val);
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end if;
      end if;

      if Node_Valid (Rec.Sem_Extra) then
         declare
            Ok  : Boolean;
            Val : constant Integer := Eval_Simple_Int (Rec.Sem_Extra, Ok);
         begin
            if Ok then
               return Integer'Wide_Image (Val);
            end if;
         end;
      end if;

      return Integer'Wide_Image (Pos);
   end Representation_Value_Image;

   -- =========================================================================
   -- 15.5  function Defining_Prefix
   -- =========================================================================

   function Defining_Prefix (Defining_Name : in Asis.Defining_Name)
                            return Asis.Name
   is
      N   : constant Node_Id := Elem_Node (Defining_Name);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element ("Defining_Prefix");
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Defining_Name
        or else Rec.Def_Name_Kind /= A_Defining_Expanded_Name
      then
         Raise_Inappropriate_Element ("Defining_Prefix");
      end if;
      return Make_Elem (Rec.C1);
   end Defining_Prefix;

   -- =========================================================================
   -- 15.6  function Defining_Selector
   -- =========================================================================

   function Defining_Selector (Defining_Name : in Asis.Defining_Name)
                              return Asis.Defining_Name
   is
      N   : constant Node_Id := Elem_Node (Defining_Name);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element ("Defining_Selector");
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Defining_Name
        or else Rec.Def_Name_Kind /= A_Defining_Expanded_Name
      then
         Raise_Inappropriate_Element ("Defining_Selector");
      end if;
      return Make_Elem (Rec.C2);
   end Defining_Selector;

   -- =========================================================================
   -- 15.7  function Discriminant_Part
   -- =========================================================================

   function Discriminant_Part (Declaration : in Asis.Declaration)
                              return Asis.Definition
   is
      N   : constant Node_Id  := Get_Decl_Node (Declaration, "Discriminant_Part");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when An_Ordinary_Type_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              An_Incomplete_Type_Declaration |
              A_Private_Type_Declaration |
              A_Private_Extension_Declaration |
              A_Formal_Type_Declaration =>
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Discriminant_Part");
      end case;
   end Discriminant_Part;

   -- =========================================================================
   -- 15.8  function Type_Declaration_View
   -- =========================================================================

   function Type_Declaration_View (Declaration : in Asis.Declaration)
                                  return Asis.Definition
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Type_Declaration_View");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when An_Ordinary_Type_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              A_Private_Type_Declaration |
              A_Private_Extension_Declaration |
              A_Subtype_Declaration |
              A_Formal_Type_Declaration =>
            return Make_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate_Element ("Type_Declaration_View");
      end case;
   end Type_Declaration_View;

   -- =========================================================================
   -- 15.9  function Object_Declaration_View
   -- =========================================================================

   function Object_Declaration_View (Declaration : in Asis.Declaration)
                                    return Asis.Definition
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Object_Declaration_View");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Variable_Declaration |
              A_Constant_Declaration |
              A_Deferred_Constant_Declaration |
              A_Single_Protected_Declaration |
              A_Single_Task_Declaration |
              A_Component_Declaration =>
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Object_Declaration_View");
      end case;
   end Object_Declaration_View;

   -- =========================================================================
   -- 15.10  function Initialization_Expression
   -- =========================================================================

   function Initialization_Expression (Declaration : in Asis.Declaration)
                                      return Asis.Expression
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Initialization_Expression");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Variable_Declaration |
              A_Constant_Declaration |
              An_Integer_Number_Declaration |
              A_Real_Number_Declaration |
              A_Discriminant_Specification |
              A_Component_Declaration |
              A_Parameter_Specification |
              A_Formal_Object_Declaration =>
            return Make_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate_Element ("Initialization_Expression");
      end case;
   end Initialization_Expression;

   -- =========================================================================
   -- 15.11  function Corresponding_Constant_Declaration
   -- =========================================================================

   function Corresponding_Constant_Declaration
     (Name : in Asis.Defining_Name) return Asis.Declaration
   is
      N       : constant Node_Id := Elem_Node (Name);
      Rec     : Node_Rec;
      Par     : Node_Id;
      Par_Rec : Node_Rec;
      Pkg     : Node_Id;
      Pkg_Rec : Node_Rec;
      Found   : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (N) or else Get_Node (N).Elem_Kind /= A_Defining_Name then
         Raise_Inappropriate_Element ("Corresponding_Constant_Declaration");
      end if;
      Rec := Get_Node (N);
      Par := Rec.Parent;
      if not Node_Valid (Par) then
         Raise_Inappropriate_Element ("Corresponding_Constant_Declaration");
      end if;
      Par_Rec := Get_Node (Par);
      if Par_Rec.Elem_Kind /= A_Declaration
        or else Par_Rec.Decl_Kind not in
          A_Constant_Declaration | A_Deferred_Constant_Declaration
      then
         Raise_Inappropriate_Element ("Corresponding_Constant_Declaration");
      end if;

      --  Check semantic links on the defining name first
      if Par_Rec.Decl_Kind = A_Deferred_Constant_Declaration then
         if Node_Valid (Rec.Sem_Body) and then Rec.Sem_Body /= Par then
            return Make_Elem (Rec.Sem_Body);
         end if;
         if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Par then
            return Make_Elem (Rec.Sem_Decl);
         end if;
         if Node_Valid (Par_Rec.Sem_Body) and then Par_Rec.Sem_Body /= Par then
            return Make_Elem (Par_Rec.Sem_Body);
         end if;
         if Node_Valid (Par_Rec.Sem_Decl) and then Par_Rec.Sem_Decl /= Par then
            return Make_Elem (Par_Rec.Sem_Decl);
         end if;
      else
         if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Par then
            return Make_Elem (Rec.Sem_Decl);
         end if;
         if Node_Valid (Par_Rec.Sem_Decl) and then Par_Rec.Sem_Decl /= Par then
            return Make_Elem (Par_Rec.Sem_Decl);
         end if;
      end if;

      --  Fallback: search enclosing package visible / private parts
      Pkg := Par_Rec.Parent;
      if Node_Valid (Pkg) then
         Pkg_Rec := Get_Node (Pkg);
         if Pkg_Rec.Elem_Kind = A_Declaration
           and then Pkg_Rec.Decl_Kind in
             A_Package_Declaration | A_Generic_Package_Declaration
         then
            if Par_Rec.Decl_Kind = A_Deferred_Constant_Declaration then
               Found := Search_Slice_For_Decl
                 (Pkg_Rec.L3, Rec.Name, A_Constant_Declaration, Exclude => Par);
               if not Node_Valid (Found) then
                  Found := Search_Slice_For_Import_Pragma (Pkg_Rec.L3, Rec.Name);
               end if;
               if not Node_Valid (Found) then
                  Found := Search_Slice_For_Import_Pragma (Pkg_Rec.L2, Rec.Name);
               end if;
            else
               Found := Search_Slice_For_Decl
                 (Pkg_Rec.L2, Rec.Name, A_Deferred_Constant_Declaration,
                  Exclude => Par);
            end if;
            if Node_Valid (Found) then
               return Make_Elem (Found);
            end if;
         end if;
      end if;

      return Nil_Element;
   end Corresponding_Constant_Declaration;

   -- =========================================================================
   -- 15.12  function Declaration_Subtype_Mark
   -- =========================================================================

   function Declaration_Subtype_Mark (Declaration : in Asis.Declaration)
                                     return Asis.Expression
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Declaration_Subtype_Mark");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Discriminant_Specification |
              A_Parameter_Specification |
              A_Formal_Object_Declaration |
              An_Object_Renaming_Declaration =>
            if Node_Valid (Rec.C1)
              and then Get_Node (Rec.C1).Elem_Kind = A_Definition
              and then Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication
            then
               return Make_Elem (Get_Node (Rec.C1).C1);
            end if;
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Declaration_Subtype_Mark");
      end case;
   end Declaration_Subtype_Mark;

   -- =========================================================================
   -- 15.13  function Corresponding_Type_Declaration
   -- =========================================================================

   function Corresponding_Type_Declaration
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N : constant Node_Id :=
        Get_Decl_Node (Declaration, "Corresponding_Type_Declaration");
   begin
      return Corresponding_Type_Decl_Impl (N, Elem_Ctx (Declaration));
   end Corresponding_Type_Declaration;

   function Corresponding_Type_Declaration
     (Declaration : in Asis.Declaration;
      The_Context : in Asis.Context) return Asis.Declaration
   is
      N      : constant Node_Id    :=
        Get_Decl_Node (Declaration, "Corresponding_Type_Declaration");
      Ctx_Id : constant Context_Id :=
        Validate_Context (The_Context, "Corresponding_Type_Declaration");
   begin
      return Corresponding_Type_Decl_Impl (N, Ctx_Id);
   end Corresponding_Type_Declaration;

   -- =========================================================================
   -- 15.14  function Corresponding_First_Subtype
   -- =========================================================================

   function Corresponding_First_Subtype
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_First_Subtype");
      Rec : constant Node_Rec := Get_Node (N);
      Cur : Node_Id := N;
   begin
      case Rec.Decl_Kind is
         when An_Ordinary_Type_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              A_Private_Type_Declaration |
              A_Private_Extension_Declaration |
              A_Formal_Type_Declaration =>
            return Declaration;
         when A_Subtype_Declaration =>
            for Step in 1 .. 1024 loop
               exit when not Node_Valid (Cur)
                 or else Get_Node (Cur).Decl_Kind /= A_Subtype_Declaration;
               declare
                  Next : constant Node_Id := Unwind_One_Subtype (Cur);
               begin
                  if not Node_Valid (Next) or else Next = Cur then
                     exit;
                  end if;
                  Cur := Next;
               end;
            end loop;
            return Make_Elem (Cur);
         when others =>
            Raise_Inappropriate_Element ("Corresponding_First_Subtype");
      end case;
   end Corresponding_First_Subtype;

   -- =========================================================================
   -- 15.15  function Corresponding_Last_Constraint
   -- =========================================================================

   function Corresponding_Last_Constraint
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Last_Constraint");
      Rec : constant Node_Rec := Get_Node (N);
      Cur : Node_Id;
   begin
      case Rec.Decl_Kind is
         when An_Ordinary_Type_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              A_Private_Type_Declaration |
              A_Private_Extension_Declaration |
              A_Formal_Type_Declaration =>
            return Declaration;
         when A_Subtype_Declaration =>
            --  Unwind at least one level even if Declaration itself is constrained
            Cur := Unwind_One_Subtype (N);
            if not Node_Valid (Cur) then
               return Declaration;
            end if;
            for Step in 1 .. 1024 loop
               declare
                  CR : constant Node_Rec := Get_Node (Cur);
               begin
                  if CR.Decl_Kind /= A_Subtype_Declaration then
                     return Make_Elem (Cur);
                  end if;
                  if Node_Valid (CR.C2)
                    and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (CR.C2).C2)
                  then
                     return Make_Elem (Cur);
                  end if;
                  declare
                     Next : constant Node_Id := Unwind_One_Subtype (Cur);
                  begin
                     if not Node_Valid (Next) or else Next = Cur then
                        return Make_Elem (Cur);
                     end if;
                     Cur := Next;
                  end;
               end;
            end loop;
            return Make_Elem (Cur);
         when others =>
            Raise_Inappropriate_Element ("Corresponding_Last_Constraint");
      end case;
   end Corresponding_Last_Constraint;

   -- =========================================================================
   -- 15.16  function Corresponding_Last_Subtype
   -- =========================================================================

   function Corresponding_Last_Subtype
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N    : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Last_Subtype");
      Rec  : constant Node_Rec := Get_Node (N);
      Next : Node_Id;
   begin
      case Rec.Decl_Kind is
         when An_Ordinary_Type_Declaration |
              A_Task_Type_Declaration |
              A_Protected_Type_Declaration |
              A_Private_Type_Declaration |
              A_Private_Extension_Declaration |
              A_Formal_Type_Declaration =>
            return Declaration;
         when A_Subtype_Declaration =>
            Next := Unwind_One_Subtype (N);
            if Node_Valid (Next) then
               return Make_Elem (Next);
            end if;
            return Declaration;
         when others =>
            Raise_Inappropriate_Element ("Corresponding_Last_Subtype");
      end case;
   end Corresponding_Last_Subtype;

   -- =========================================================================
   -- 15.17  function Corresponding_Representation_Clauses
   -- =========================================================================

   function Corresponding_Representation_Clauses
     (Declaration : in Asis.Declaration) return Asis.Representation_Clause_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Representation_Clauses");
      Rec : constant Node_Rec := Get_Node (N);
      Res : Node_Vecs.Vector;
   begin
      if Rec.Decl_Kind = Not_A_Declaration then
         Raise_Inappropriate_Element ("Corresponding_Representation_Clauses");
      end if;

      Collect_Rep_Clauses_For_Parent (Rec.Parent, N, Res);

      --  Inherited representation clauses for derived types without explicit reps
      if Res.Is_Empty
        and then Rec.Decl_Kind = An_Ordinary_Type_Declaration
        and then Node_Valid (Rec.C2)
      then
         declare
            VR : constant Node_Rec := Get_Node (Rec.C2);
         begin
            if VR.Def_Kind = A_Type_Definition
              and then VR.Type_Kind in
                A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
              and then Node_Valid (VR.C1)
            then
               declare
                  Parent_Mark : constant Node_Id := Get_Node (VR.C1).C1;
                  Parent_Decl : constant Node_Id :=
                    Resolve_Name_To_Decl (Parent_Mark);
               begin
                  if Node_Valid (Parent_Decl) and then Parent_Decl /= N then
                     return Corresponding_Representation_Clauses
                       (Make_Elem (Parent_Decl));
                  end if;
               end;
            end if;
         end;
      end if;

      return Vec_To_Elems (Res);
   end Corresponding_Representation_Clauses;

   -- =========================================================================
   -- 15.18  function Specification_Subtype_Definition
   -- =========================================================================

   function Specification_Subtype_Definition
     (Specification : in Asis.Declaration)
     return Asis.Discrete_Subtype_Definition
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Specification, "Specification_Subtype_Definition");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Loop_Parameter_Specification |
              An_Entry_Index_Specification =>
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Specification_Subtype_Definition");
      end case;
   end Specification_Subtype_Definition;

   -- =========================================================================
   -- 15.19  function Parameter_Profile
   -- =========================================================================

   function Parameter_Profile (Declaration : in Asis.Declaration)
                              return Asis.Parameter_Specification_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Parameter_Profile");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Procedure_Declaration |
              A_Function_Declaration |
              A_Procedure_Body_Declaration |
              A_Function_Body_Declaration |
              A_Procedure_Renaming_Declaration |
              A_Function_Renaming_Declaration |
              An_Entry_Declaration |
              An_Entry_Body_Declaration |
              A_Procedure_Body_Stub |
              A_Function_Body_Stub |
              A_Generic_Function_Declaration |
              A_Generic_Procedure_Declaration |
              A_Formal_Function_Declaration |
              A_Formal_Procedure_Declaration =>
            return List_To_Elems (Rec.L2);
         when others =>
            Raise_Inappropriate_Element ("Parameter_Profile");
      end case;
   end Parameter_Profile;

   -- =========================================================================
   -- 15.20  function Result_Profile
   -- =========================================================================

   function Result_Profile (Declaration : in Asis.Declaration)
                           return Asis.Expression
   is
      N   : constant Node_Id  := Get_Decl_Node (Declaration, "Result_Profile");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Function_Declaration |
              A_Function_Body_Declaration |
              A_Function_Body_Stub |
              A_Function_Renaming_Declaration |
              A_Generic_Function_Declaration |
              A_Formal_Function_Declaration =>
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Result_Profile");
      end case;
   end Result_Profile;

   -- =========================================================================
   -- 15.21  function Body_Declarative_Items
   -- =========================================================================

   function Body_Declarative_Items
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False) return Asis.Element_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Body_Declarative_Items");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Function_Body_Declaration |
              A_Procedure_Body_Declaration |
              An_Entry_Body_Declaration =>
            return Filter_Pragmas (Rec.L3, Include_Pragmas);
         when A_Package_Body_Declaration |
              A_Task_Body_Declaration =>
            return Filter_Pragmas (Rec.L2, Include_Pragmas);
         when others =>
            Raise_Inappropriate_Element ("Body_Declarative_Items");
      end case;
   end Body_Declarative_Items;

   -- =========================================================================
   -- 15.22  function Body_Statements
   -- =========================================================================

   function Body_Statements
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False) return Asis.Statement_List
   is
      N   : constant Node_Id  := Get_Decl_Node (Declaration, "Body_Statements");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Function_Body_Declaration |
              A_Procedure_Body_Declaration |
              An_Entry_Body_Declaration =>
            return Filter_Pragmas (Rec.L4, Include_Pragmas);
         when A_Package_Body_Declaration |
              A_Task_Body_Declaration =>
            return Filter_Pragmas (Rec.L3, Include_Pragmas);
         when others =>
            Raise_Inappropriate_Element ("Body_Statements");
      end case;
   end Body_Statements;

   -- =========================================================================
   -- 15.23  function Body_Exception_Handlers
   -- =========================================================================

   function Body_Exception_Handlers
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False)
     return Asis.Exception_Handler_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Body_Exception_Handlers");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Function_Body_Declaration |
              A_Procedure_Body_Declaration |
              An_Entry_Body_Declaration =>
            return Filter_Pragmas (Rec.L5, Include_Pragmas);
         when A_Package_Body_Declaration |
              A_Task_Body_Declaration =>
            return Filter_Pragmas (Rec.L4, Include_Pragmas);
         when others =>
            Raise_Inappropriate_Element ("Body_Exception_Handlers");
      end case;
   end Body_Exception_Handlers;

   -- =========================================================================
   -- 15.24  function Body_Block_Statement
   -- =========================================================================

   function Body_Block_Statement (Declaration : in Asis.Declaration)
                                 return Asis.Statement
   is
      N   : constant Node_Id :=
        Get_Decl_Node (Declaration, "Body_Block_Statement");
      Rec : Node_Rec := Get_Node (N);
      Decls    : List_Slice;
      Stmts    : List_Slice;
      Handlers : List_Slice;
   begin
      case Rec.Decl_Kind is
         when A_Function_Body_Declaration |
              A_Procedure_Body_Declaration |
              An_Entry_Body_Declaration =>
            Decls    := Rec.L3;
            Stmts    := Rec.L4;
            Handlers := Rec.L5;
         when A_Package_Body_Declaration |
              A_Task_Body_Declaration =>
            Decls    := Rec.L2;
            Stmts    := Rec.L3;
            Handlers := Rec.L4;
         when others =>
            Raise_Inappropriate_Element ("Body_Block_Statement");
      end case;

      --  Return cached block statement if already constructed
      if Node_Valid (Rec.C6)
        and then Get_Node (Rec.C6).Elem_Kind = A_Statement
        and then Get_Node (Rec.C6).Stmt_Kind = A_Block_Statement
      then
         return Make_Elem (Rec.C6);
      end if;

      declare
         Blk_Id  : constant Node_Id :=
           New_Node (Rec.Unit, A_Statement, Rec.Span);
         Blk_Rec : Node_Rec := Get_Node (Blk_Id);
      begin
         Blk_Rec.Stmt_Kind          := A_Block_Statement;
         Blk_Rec.Parent             := N;
         Blk_Rec.L1                 := Decls;
         Blk_Rec.L2                 := Stmts;
         Blk_Rec.L3                 := Handlers;
         Blk_Rec.Is_Part_Of_Implicit := False;
         Set_Node (Blk_Id, Blk_Rec);

         Rec.C6 := Blk_Id;
         Set_Node (N, Rec);
         return Make_Elem (Blk_Id);
      end;
   end Body_Block_Statement;

   -- =========================================================================
   -- 15.25  function Is_Name_Repeated
   -- =========================================================================

   function Is_Name_Repeated
     (Declaration : in Asis.Declaration) return Boolean
   is
      N   : constant Node_Id := Elem_Node (Declaration);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Declaration then
         return False;
      end if;
      case Rec.Decl_Kind is
         when A_Package_Declaration |
              A_Package_Body_Declaration |
              A_Procedure_Body_Declaration |
              A_Function_Body_Declaration |
              A_Generic_Package_Declaration |
              A_Task_Type_Declaration |
              A_Single_Task_Declaration |
              A_Task_Body_Declaration |
              A_Protected_Type_Declaration |
              A_Single_Protected_Declaration |
              A_Protected_Body_Declaration |
              An_Entry_Body_Declaration =>
            null;
         when others =>
            return False;
      end case;

      if not Unit_Valid (Rec.Unit)
        or else Rec.Span.Last_Line = 0
        or else Rec.Span.Last_Line > Unit_Line_Count (Rec.Unit)
      then
         return False;
      end if;

      --  Scan backwards from the end of the declaration for the token before ';'
      declare
         Found_Semi : Boolean := False;
         Start_Line : constant Positive :=
           (if Rec.Span.First_Line > 0 then Rec.Span.First_Line else 1);
      begin
         for Line_No in reverse Start_Line .. Rec.Span.Last_Line loop
            declare
               Raw   : constant String := Get_Unit_Line (Rec.Unit, Line_No);
               Clean : constant String := Strip_Line_Comment (Raw);
               Idx   : Integer := Clean'Last;
            begin
               if Line_No = Rec.Span.Last_Line
                 and then Rec.Span.Last_Col > 0
                 and then Rec.Span.Last_Col < Idx
               then
                  Idx := Rec.Span.Last_Col;
               end if;

               while Idx >= Clean'First loop
                  while Idx >= Clean'First
                    and then Clean (Idx) in ' ' | ASCII.HT | ASCII.CR
                  loop
                     Idx := Idx - 1;
                  end loop;
                  exit when Idx < Clean'First;

                  if not Found_Semi then
                     if Clean (Idx) = ';' then
                        Found_Semi := True;
                        Idx := Idx - 1;
                     else
                        --  Span ended before ';': treat current token as last token
                        Found_Semi := True;
                     end if;
                  else
                     if Clean (Idx) = '"' then
                        --  Operator symbol designator after "end"
                        return True;
                     elsif Is_Ident_Char (Clean (Idx)) then
                        declare
                           Tok_Last  : constant Integer := Idx;
                           Tok_First : Integer := Idx;
                        begin
                           while Tok_First > Clean'First
                             and then Is_Ident_Char (Clean (Tok_First - 1))
                           loop
                              Tok_First := Tok_First - 1;
                           end loop;
                           return To_Lower (Clean (Tok_First .. Tok_Last)) /= "end";
                        end;
                     else
                        return False;
                     end if;
                  end if;
               end loop;
            end;
         end loop;
      end;

      return False;
   end Is_Name_Repeated;

   -- =========================================================================
   -- 15.26  function Corresponding_Declaration
   -- =========================================================================

   function Corresponding_Declaration
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N : constant Node_Id :=
        Get_Decl_Node (Declaration, "Corresponding_Declaration");
   begin
      return Corresponding_Decl_Impl (N, Elem_Ctx (Declaration));
   end Corresponding_Declaration;

   function Corresponding_Declaration
     (Declaration : in Asis.Declaration;
      The_Context : in Asis.Context) return Asis.Declaration
   is
      N      : constant Node_Id    :=
        Get_Decl_Node (Declaration, "Corresponding_Declaration");
      Ctx_Id : constant Context_Id :=
        Validate_Context (The_Context, "Corresponding_Declaration");
   begin
      return Corresponding_Decl_Impl (N, Ctx_Id);
   end Corresponding_Declaration;

   -- =========================================================================
   -- 15.27  function Corresponding_Body
   -- =========================================================================

   function Corresponding_Body (Declaration : in Asis.Declaration)
                               return Asis.Declaration
   is
      N : constant Node_Id :=
        Get_Decl_Node (Declaration, "Corresponding_Body");
   begin
      return Corresponding_Body_Impl (N, Elem_Ctx (Declaration));
   end Corresponding_Body;

   function Corresponding_Body
     (Declaration : in Asis.Declaration;
      The_Context : in Asis.Context) return Asis.Declaration
   is
      N      : constant Node_Id    :=
        Get_Decl_Node (Declaration, "Corresponding_Body");
      Ctx_Id : constant Context_Id :=
        Validate_Context (The_Context, "Corresponding_Body");
   begin
      return Corresponding_Body_Impl (N, Ctx_Id);
   end Corresponding_Body;

   -- =========================================================================
   -- 15.28  function Corresponding_Subprogram_Derivation
   -- =========================================================================

   function Corresponding_Subprogram_Derivation
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Subprogram_Derivation");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in A_Function_Declaration | A_Procedure_Declaration
        or else not Rec.Is_Part_Of_Inherited
      then
         Raise_Inappropriate_Element ("Corresponding_Subprogram_Derivation");
      end if;
      return Make_Elem (Inherited_Parent_Subp (N));
   end Corresponding_Subprogram_Derivation;

   -- =========================================================================
   -- 15.29  function Corresponding_Type
   -- =========================================================================

   function Corresponding_Type (Declaration : in Asis.Declaration)
                               return Asis.Type_Definition
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Type");
      Rec : constant Node_Rec := Get_Node (N);

      function Extract_Type_Def (Target : Node_Id) return Node_Id is
         TR : Node_Rec;
      begin
         if not Node_Valid (Target) then
            return Nil_Node_Id;
         end if;
         TR := Get_Node (Target);
         if TR.Elem_Kind = A_Definition
           and then TR.Def_Kind in A_Type_Definition | A_Formal_Type_Definition
         then
            return Target;
         end if;
         if TR.Elem_Kind = A_Declaration
           and then TR.Decl_Kind in
             An_Ordinary_Type_Declaration | A_Formal_Type_Declaration
           and then Node_Valid (TR.C2)
           and then Get_Node (TR.C2).Def_Kind in
             A_Type_Definition | A_Formal_Type_Definition
         then
            return TR.C2;
         end if;
         return Nil_Node_Id;
      end Extract_Type_Def;

      Res : Node_Id;
   begin
      if Rec.Decl_Kind not in A_Function_Declaration | A_Procedure_Declaration
        or else not Rec.Is_Part_Of_Implicit
      then
         Raise_Inappropriate_Element ("Corresponding_Type");
      end if;

      Res := Extract_Type_Def (Rec.Parent);
      if not Node_Valid (Res) then
         Res := Extract_Type_Def (Rec.Sem_Def);
      end if;
      if not Node_Valid (Res) then
         Raise_Inappropriate_Element ("Corresponding_Type");
      end if;
      return Make_Elem (Res);
   end Corresponding_Type;

   -- =========================================================================
   -- 15.30  function Corresponding_Equality_Operator
   -- =========================================================================

   function Corresponding_Equality_Operator
     (Declaration : in Asis.Declaration) return Asis.Declaration
   is
      N               : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Equality_Operator");
      Rec             : constant Node_Rec := Get_Node (N);
      Is_Explicit_Eq  : Boolean := False;
      Is_Implicit_Neq : Boolean := Rec.Is_Implicit_Neq;
   begin
      if Rec.Decl_Kind /= A_Function_Declaration then
         Raise_Inappropriate_Element ("Corresponding_Equality_Operator");
      end if;

      if List_Length (Rec.L1) > 0 then
         declare
            Def_N : constant Node_Id := List_Item (Rec.L1, 1);
         begin
            if Node_Valid (Def_N) then
               declare
                  DR  : constant Node_Rec := Get_Node (Def_N);
                  Img : constant String   := Name_Text (DR.Name);
               begin
                  if not Rec.Is_Part_Of_Implicit
                    and then (DR.Op_Kind = An_Equal_Operator
                              or else Img = """=""")
                  then
                     Is_Explicit_Eq := True;
                  elsif Rec.Is_Part_Of_Implicit
                    and then not Rec.Is_Part_Of_Inherited
                    and then (DR.Op_Kind = A_Not_Equal_Operator
                              or else Img = """/=""")
                  then
                     Is_Implicit_Neq := True;
                  end if;
               end;
            end if;
         end;
      end if;

      if Is_Explicit_Eq or else Is_Implicit_Neq then
         if Node_Valid (Rec.Sem_Extra)
           and then Get_Node (Rec.Sem_Extra).Elem_Kind = A_Declaration
           and then Get_Node (Rec.Sem_Extra).Decl_Kind = A_Function_Declaration
         then
            return Make_Elem (Rec.Sem_Extra);
         end if;

         if Is_Implicit_Neq
           and then Node_Valid (Rec.Sem_Decl)
           and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Declaration
           and then Get_Node (Rec.Sem_Decl).Decl_Kind = A_Function_Declaration
         then
            return Make_Elem (Rec.Sem_Decl);
         end if;
      end if;

      return Nil_Element;
   end Corresponding_Equality_Operator;

   -- =========================================================================
   -- 15.31  function Visible_Part_Declarative_Items
   -- =========================================================================

   function Visible_Part_Declarative_Items
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False) return Asis.Declarative_Item_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Visible_Part_Declarative_Items");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in
        A_Package_Declaration | A_Generic_Package_Declaration
      then
         Raise_Inappropriate_Element ("Visible_Part_Declarative_Items");
      end if;
      return Filter_Pragmas (Rec.L2, Include_Pragmas);
   end Visible_Part_Declarative_Items;

   -- =========================================================================
   -- 15.32  function Is_Private_Present
   -- =========================================================================

   function Is_Private_Present
     (Declaration : in Asis.Declaration) return Boolean
   is
      N   : constant Node_Id := Elem_Node (Declaration);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Declaration
        or else Rec.Decl_Kind not in
          A_Package_Declaration | A_Generic_Package_Declaration
      then
         return False;
      end if;
      return Rec.Is_Private or else List_Length (Rec.L3) > 0;
   end Is_Private_Present;

   -- =========================================================================
   -- 15.33  function Private_Part_Declarative_Items
   -- =========================================================================

   function Private_Part_Declarative_Items
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False) return Asis.Declarative_Item_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Private_Part_Declarative_Items");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in
        A_Package_Declaration | A_Generic_Package_Declaration
      then
         Raise_Inappropriate_Element ("Private_Part_Declarative_Items");
      end if;
      return Filter_Pragmas (Rec.L3, Include_Pragmas);
   end Private_Part_Declarative_Items;

   -- =========================================================================
   -- 15.34  function Renamed_Entity
   -- =========================================================================

   function Renamed_Entity (Declaration : in Asis.Declaration)
                           return Asis.Expression
   is
      N   : constant Node_Id  := Get_Decl_Node (Declaration, "Renamed_Entity");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in A_Renaming_Declaration then
         Raise_Inappropriate_Element ("Renamed_Entity");
      end if;
      return Make_Elem (Rec.C2);
   end Renamed_Entity;

   -- =========================================================================
   -- 15.35  function Corresponding_Base_Entity
   -- =========================================================================

   function Corresponding_Base_Entity (Declaration : in Asis.Declaration)
                                      return Asis.Expression
   is
      N        : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Corresponding_Base_Entity");
      Rec      : constant Node_Rec := Get_Node (N);
      Cur_Decl : Node_Id := N;
      Cur_Expr : Node_Id := Rec.C2;
   begin
      if Rec.Decl_Kind not in A_Renaming_Declaration then
         Raise_Inappropriate_Element ("Corresponding_Base_Entity");
      end if;

      for Step in 1 .. 1024 loop
         exit when not Node_Valid (Cur_Expr);
         declare
            Target : constant Node_Id := Resolve_Name_To_Decl (Cur_Expr);
         begin
            if Node_Valid (Target)
              and then Target /= Cur_Decl
              and then Get_Node (Target).Elem_Kind = A_Declaration
              and then Get_Node (Target).Decl_Kind in A_Renaming_Declaration
            then
               Cur_Decl := Target;
               Cur_Expr := Get_Node (Target).C2;
            else
               exit;
            end if;
         end;
      end loop;

      return Make_Elem (Cur_Expr);
   end Corresponding_Base_Entity;

   -- =========================================================================
   -- 15.36  function Protected_Operation_Items
   -- =========================================================================

   function Protected_Operation_Items
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False) return Asis.Declaration_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Protected_Operation_Items");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind /= A_Protected_Body_Declaration then
         Raise_Inappropriate_Element ("Protected_Operation_Items");
      end if;
      return Filter_Pragmas (Rec.L2, Include_Pragmas);
   end Protected_Operation_Items;

   -- =========================================================================
   -- 15.37  function Entry_Family_Definition
   -- =========================================================================

   function Entry_Family_Definition (Declaration : in Asis.Declaration)
                                    return Asis.Discrete_Subtype_Definition
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Entry_Family_Definition");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind /= An_Entry_Declaration then
         Raise_Inappropriate_Element ("Entry_Family_Definition");
      end if;
      return Make_Elem (Rec.C1);
   end Entry_Family_Definition;

   -- =========================================================================
   -- 15.38  function Entry_Index_Specification
   -- =========================================================================

   function Entry_Index_Specification (Declaration : in Asis.Declaration)
                                      return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Entry_Index_Specification");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind /= An_Entry_Body_Declaration then
         Raise_Inappropriate_Element ("Entry_Index_Specification");
      end if;
      return Make_Elem (Rec.C1);
   end Entry_Index_Specification;

   -- =========================================================================
   -- 15.39  function Entry_Barrier
   -- =========================================================================

   function Entry_Barrier (Declaration : in Asis.Declaration)
                          return Asis.Expression
   is
      N   : constant Node_Id  := Get_Decl_Node (Declaration, "Entry_Barrier");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind /= An_Entry_Body_Declaration then
         Raise_Inappropriate_Element ("Entry_Barrier");
      end if;
      return Make_Elem (Rec.C2);
   end Entry_Barrier;

   -- =========================================================================
   -- 15.40  function Corresponding_Subunit
   -- =========================================================================

   function Corresponding_Subunit (Body_Stub : in Asis.Declaration)
                                  return Asis.Declaration
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Body_Stub, "Corresponding_Subunit");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in A_Body_Stub then
         Raise_Inappropriate_Element ("Corresponding_Subunit");
      end if;
      return Find_Subunit_Body_Decl (N, Elem_Ctx (Body_Stub));
   end Corresponding_Subunit;

   function Corresponding_Subunit
     (Body_Stub   : in Asis.Declaration;
      The_Context : in Asis.Context) return Asis.Declaration
   is
      N      : constant Node_Id    :=
        Get_Decl_Node (Body_Stub, "Corresponding_Subunit");
      Rec    : constant Node_Rec   := Get_Node (N);
      Ctx_Id : constant Context_Id :=
        Validate_Context (The_Context, "Corresponding_Subunit");
   begin
      if Rec.Decl_Kind not in A_Body_Stub then
         Raise_Inappropriate_Element ("Corresponding_Subunit");
      end if;
      return Find_Subunit_Body_Decl (N, Ctx_Id);
   end Corresponding_Subunit;

   -- =========================================================================
   -- 15.41  function Is_Subunit
   -- =========================================================================

   function Is_Subunit (Declaration : in Asis.Declaration) return Boolean is
      N   : constant Node_Id := Elem_Node (Declaration);
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Declaration then
         return False;
      end if;
      case Rec.Decl_Kind is
         when A_Procedure_Body_Declaration |
              A_Function_Body_Declaration |
              A_Package_Body_Declaration |
              A_Task_Body_Declaration |
              A_Protected_Body_Declaration =>
            if not Unit_Valid (Rec.Unit) then
               return False;
            end if;
            declare
               UR : constant Unit_Rec := Get_Unit (Rec.Unit);
            begin
               return UR.Unit_Decl = N and then UR.Kind in A_Subunit;
            end;
         when others =>
            return False;
      end case;
   end Is_Subunit;

   -- =========================================================================
   -- 15.42  function Corresponding_Body_Stub
   -- =========================================================================

   function Corresponding_Body_Stub (Subunit : in Asis.Declaration)
                                    return Asis.Declaration
   is
      N : constant Node_Id :=
        Get_Decl_Node (Subunit, "Corresponding_Body_Stub");
   begin
      if not Is_Subunit (Subunit) then
         Raise_Inappropriate_Element ("Corresponding_Body_Stub");
      end if;
      return Find_Body_Stub_For_Subunit (N, Elem_Ctx (Subunit));
   end Corresponding_Body_Stub;

   function Corresponding_Body_Stub
     (Subunit     : in Asis.Declaration;
      The_Context : in Asis.Context) return Asis.Declaration
   is
      N      : constant Node_Id    :=
        Get_Decl_Node (Subunit, "Corresponding_Body_Stub");
      Ctx_Id : constant Context_Id :=
        Validate_Context (The_Context, "Corresponding_Body_Stub");
   begin
      if not Is_Subunit (Subunit) then
         Raise_Inappropriate_Element ("Corresponding_Body_Stub");
      end if;
      return Find_Body_Stub_For_Subunit (N, Ctx_Id);
   end Corresponding_Body_Stub;

   -- =========================================================================
   -- 15.43  function Generic_Formal_Part
   -- =========================================================================

   function Generic_Formal_Part
     (Declaration     : in Asis.Declaration;
      Include_Pragmas : in Boolean := False) return Asis.Element_List
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Generic_Formal_Part");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in A_Generic_Declaration then
         Raise_Inappropriate_Element ("Generic_Formal_Part");
      end if;
      return Filter_Pragmas (Rec.L5, Include_Pragmas);
   end Generic_Formal_Part;

   -- =========================================================================
   -- 15.44  function Generic_Unit_Name
   -- =========================================================================

   function Generic_Unit_Name (Declaration : in Asis.Declaration)
                              return Asis.Expression
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Generic_Unit_Name");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Function_Instantiation |
              A_Package_Instantiation |
              A_Procedure_Instantiation |
              A_Formal_Package_Declaration |
              A_Formal_Package_Declaration_With_Box =>
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Generic_Unit_Name");
      end case;
   end Generic_Unit_Name;

   -- =========================================================================
   -- 15.45  function Generic_Actual_Part
   -- =========================================================================

   function Generic_Actual_Part
     (Declaration : in Asis.Declaration;
      Normalized  : in Boolean := False) return Asis.Association_List
   is
      N   : constant Node_Id :=
        Get_Decl_Node (Declaration, "Generic_Actual_Part");
      Rec : Node_Rec := Get_Node (N);
   begin
      case Rec.Decl_Kind is
         when A_Function_Instantiation |
              A_Package_Instantiation |
              A_Procedure_Instantiation |
              A_Formal_Package_Declaration =>
            null;
         when others =>
            Raise_Inappropriate_Element ("Generic_Actual_Part");
      end case;

      if not Normalized then
         return List_To_Elems (Rec.L2);
      end if;

      --  Return cached normalized associations if already built
      if List_Length (Rec.L3) > 0 then
         declare
            First_A : constant Node_Id := List_Item (Rec.L3, 1);
         begin
            if Node_Valid (First_A)
              and then Get_Node (First_A).Assoc_Kind = A_Generic_Association
              and then Get_Node (First_A).Is_Normalized
            then
               return List_To_Elems (Rec.L3);
            end if;
         end;
      end if;

      --  Locate the generic declaration template (unwinding generic renamings)
      declare
         Gen_Decl : Node_Id := Resolve_Name_To_Decl (Rec.C1);
      begin
         for Step in 1 .. 64 loop
            exit when not Node_Valid (Gen_Decl);
            if Get_Node (Gen_Decl).Decl_Kind in
              A_Generic_Package_Renaming_Declaration |
              A_Generic_Procedure_Renaming_Declaration |
              A_Generic_Function_Renaming_Declaration
            then
               declare
                  Next : constant Node_Id :=
                    Resolve_Name_To_Decl (Get_Node (Gen_Decl).C2);
               begin
                  exit when not Node_Valid (Next) or else Next = Gen_Decl;
                  Gen_Decl := Next;
               end;
            else
               exit;
            end if;
         end loop;

         if not Node_Valid (Gen_Decl)
           or else Get_Node (Gen_Decl).Decl_Kind not in A_Generic_Declaration
         then
            return List_To_Elems (Rec.L2);
         end if;

         --  Expand formal parameter declarations into individual formal names
         declare
            Formals      : constant List_Slice := Get_Node (Gen_Decl).L5;
            Formal_Names : Node_Vecs.Vector;
            Formal_Decls : Node_Vecs.Vector;
         begin
            for I in 1 .. List_Length (Formals) loop
               declare
                  F : constant Node_Id := List_Item (Formals, I);
               begin
                  if Node_Valid (F)
                    and then Get_Node (F).Elem_Kind = A_Declaration
                  then
                     declare
                        FR : constant Node_Rec := Get_Node (F);
                     begin
                        for J in 1 .. List_Length (FR.L1) loop
                           Formal_Names.Append (List_Item (FR.L1, J));
                           Formal_Decls.Append (F);
                        end loop;
                     end;
                  end if;
               end;
            end loop;

            if Formal_Names.Is_Empty then
               return Nil_Element_List;
            end if;

            declare
               Num_Formals : constant Natural := Natural (Formal_Names.Length);
               Matched     : array (1 .. Num_Formals) of Node_Id :=
                 (others => Nil_Node_Id);
               Is_Default  : array (1 .. Num_Formals) of Boolean :=
                 (others => True);
               Pos_Idx     : Natural := 0;
               Norm_Vec    : Node_Vecs.Vector;
            begin
               --  Map explicit actual associations
               for I in 1 .. List_Length (Rec.L2) loop
                  declare
                     AN : constant Node_Id  := List_Item (Rec.L2, I);
                     AR : constant Node_Rec := Get_Node (AN);
                  begin
                     if not Node_Valid (AR.C1) then
                        Pos_Idx := Pos_Idx + 1;
                        if Pos_Idx <= Num_Formals then
                           Matched (Pos_Idx)    := AR.C2;
                           Is_Default (Pos_Idx) := False;
                        end if;
                     else
                        declare
                           Sel_Nm : constant Name_Id := Get_Node (AR.C1).Name;
                        begin
                           for K in 1 .. Num_Formals loop
                              if Same_Name
                                (Defining_Simple_Name (Formal_Names (K)), Sel_Nm)
                              then
                                 Matched (K)    := AR.C2;
                                 Is_Default (K) := False;
                                 exit;
                              end if;
                           end loop;
                        end;
                     end if;
                  end;
               end loop;

               --  Create normalized associations (preserving existing node parents)
               for K in 1 .. Num_Formals loop
                  declare
                     F_Decl : constant Node_Rec := Get_Node (Formal_Decls (K));
                     Act_N  : Node_Id := Matched (K);
                     Assoc  : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, Rec.Span);
                     AR     : Node_Rec := Get_Node (Assoc);
                  begin
                     if Is_Default (K) then
                        case F_Decl.Decl_Kind is
                           when A_Formal_Object_Declaration =>
                              Act_N := F_Decl.C2;
                           when A_Formal_Procedure_Declaration |
                                A_Formal_Function_Declaration =>
                              if F_Decl.Default_Kind = A_Name_Default then
                                 Act_N := F_Decl.C2;
                              else
                                 Act_N := F_Decl.Sem_Extra;
                              end if;
                           when others =>
                              Act_N := Nil_Node_Id;
                        end case;
                     end if;

                     AR.Assoc_Kind          := A_Generic_Association;
                     AR.Parent              := N;
                     AR.C1                  := Formal_Names (K);
                     AR.C2                  := Act_N;
                     AR.Is_Normalized       := True;
                     AR.Is_Part_Of_Implicit := True;
                     AR.Is_Defaulted_Assoc  := Is_Default (K);
                     Set_Node (Assoc, AR);
                     Norm_Vec.Append (Assoc);
                  end;
               end loop;

               Rec.L3 := Make_List (Norm_Vec, Parent => N);
               Set_Node (N, Rec);
               return List_To_Elems (Rec.L3);
            end;
         end;
      end;
   end Generic_Actual_Part;

   -- =========================================================================
   -- 15.46  function Formal_Subprogram_Default
   -- =========================================================================

   function Formal_Subprogram_Default
     (Declaration : in Asis.Generic_Formal_Parameter) return Asis.Expression
   is
      N   : constant Node_Id  :=
        Get_Decl_Node (Declaration, "Formal_Subprogram_Default");
      Rec : constant Node_Rec := Get_Node (N);
   begin
      if Rec.Decl_Kind not in
        A_Formal_Function_Declaration | A_Formal_Procedure_Declaration
        or else Rec.Default_Kind /= A_Name_Default
      then
         Raise_Inappropriate_Element ("Formal_Subprogram_Default");
      end if;
      return Make_Elem (Rec.C2);
   end Formal_Subprogram_Default;

   -- =========================================================================
   -- 15.47  function Corresponding_Generic_Element
   -- =========================================================================

   function Corresponding_Generic_Element
     (Reference : in Asis.Element) return Asis.Defining_Name
   is
      N       : constant Node_Id := Elem_Node (Reference);
      Rec     : Node_Rec;
      Ref_Def : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element ("Corresponding_Generic_Element");
      end if;
      Rec := Get_Node (N);

      if Rec.Elem_Kind = A_Defining_Name then
         Ref_Def := N;
      elsif Rec.Elem_Kind = An_Expression
        and then Rec.Expr_Kind in
          An_Identifier |
          An_Operator_Symbol |
          A_Character_Literal |
          An_Enumeration_Literal
      then
         if Node_Valid (Rec.Sem_Def) then
            Ref_Def := Rec.Sem_Def;
         elsif Node_Valid (Rec.Sem_Decl)
           and then List_Length (Get_Node (Rec.Sem_Decl).L1) > 0
         then
            Ref_Def := List_Item (Get_Node (Rec.Sem_Decl).L1, 1);
         end if;
      else
         Raise_Inappropriate_Element ("Corresponding_Generic_Element");
      end if;

      if not Node_Valid (Ref_Def) then
         return Nil_Element;
      end if;

      declare
         DR   : constant Node_Rec := Get_Node (Ref_Def);
         Orig : Node_Id;
      begin
         if not DR.Is_Part_Of_Instance then
            return Nil_Element;
         end if;
         Orig := DR.Sem_Inst_From;
         if not Node_Valid (Orig) then
            return Nil_Element;
         end if;
         if Get_Node (Orig).Elem_Kind = A_Defining_Name then
            return Make_Elem (Orig);
         elsif Get_Node (Orig).Elem_Kind = A_Declaration
           and then List_Length (Get_Node (Orig).L1) > 0
         then
            return Make_Elem (List_Item (Get_Node (Orig).L1, 1));
         end if;
      end;

      return Nil_Element;
   end Corresponding_Generic_Element;

   -- =========================================================================
   -- 15.48  function Is_Dispatching_Operation
   -- =========================================================================

   function Is_Dispatching_Operation
     (Declaration : in Asis.Element) return Boolean
   is
      N   : constant Node_Id := Elem_Node (Declaration);
      Rec : Node_Rec;

      function Subtype_Mark_Is_Controlling
        (Mark_Node : Node_Id;
         Region    : Node_Id) return Boolean
      is
         MR   : Node_Rec;
         Decl : Node_Id;
      begin
         if not Node_Valid (Mark_Node) then
            return False;
         end if;
         MR := Get_Node (Mark_Node);
         --  Class-wide types (T'Class) are not controlling
         if MR.Is_Class_Wide
           or else (MR.Elem_Kind = An_Expression
                    and then MR.Expr_Kind = An_Attribute_Reference
                    and then MR.Attr_Kind = A_Class_Attribute)
         then
            return False;
         end if;
         Decl := Resolve_Name_To_Decl (Mark_Node);
         if not Node_Valid (Decl) then
            return False;
         end if;
         if not Is_Tagged_Type_Decl (Decl) then
            return False;
         end if;
         return Get_Node (Decl).Parent = Region;
      end Subtype_Mark_Is_Controlling;
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind /= A_Declaration then
         return False;
      end if;
      case Rec.Decl_Kind is
         when A_Procedure_Declaration |
              A_Function_Declaration |
              A_Procedure_Renaming_Declaration |
              A_Function_Renaming_Declaration =>
            null;
         when others =>
            return False;
      end case;

      if Rec.Sem_Tag_Slot >= 0 or else Rec.Is_Dispatching_Call then
         return True;
      end if;

      --  Structural check: declared in the same package/region as a tagged type
      if Node_Valid (Rec.Parent) then
         for I in 1 .. List_Length (Rec.L2) loop
            declare
               Param : constant Node_Id := List_Item (Rec.L2, I);
            begin
               if Node_Valid (Param)
                 and then Subtype_Mark_Is_Controlling
                   (Get_Node (Param).C1, Rec.Parent)
               then
                  return True;
               end if;
            end;
         end loop;
         if Rec.Decl_Kind in
           A_Function_Declaration | A_Function_Renaming_Declaration
           and then Subtype_Mark_Is_Controlling (Rec.C1, Rec.Parent)
         then
            return True;
         end if;
      end if;

      return False;
   end Is_Dispatching_Operation;

end Asis.Declarations;
