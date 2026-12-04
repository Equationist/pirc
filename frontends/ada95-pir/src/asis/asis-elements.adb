-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Elements implementation.

with Ada.Strings.Wide_Unbounded;
with Interfaces;
with A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Elements is

   use A95_Ids;
   use Asis.Errors;
   use Asis.Exceptions;
   use Asis.Store;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   procedure Raise_Inappropriate_CU (Msg : String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Value_Error,
         Diagnosis => To_Wide (Msg));
      raise ASIS_Inappropriate_Compilation_Unit;
   end Raise_Inappropriate_CU;

   procedure Raise_Inappropriate_Context (Msg : String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Value_Error,
         Diagnosis => To_Wide (Msg));
      raise ASIS_Inappropriate_Context;
   end Raise_Inappropriate_Context;

   function Slice_To_Elems
     (Ctx             : Context_Id;
      U               : Unit_Id;
      Slice           : List_Slice;
      Include_Pragmas : Boolean := True;
      Only_Pragmas    : Boolean := False) return Element_List
   is
      Len   : constant Natural := List_Length (Slice);
      Count : Natural := 0;
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;

      for I in 1 .. Len loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) then
               declare
                  Is_P : constant Boolean :=
                    Get_Node (Item).Elem_Kind = A_Pragma;
               begin
                  if (Only_Pragmas and then Is_P)
                    or else (not Only_Pragmas
                             and then (Include_Pragmas or else not Is_P))
                  then
                     Count := Count + 1;
                  end if;
               end;
            end if;
         end;
      end loop;

      if Count = 0 then
         return Nil_Element_List;
      end if;

      declare
         Res : Element_List (1 .. List_Index (Count));
         Idx : List_Index := 1;
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (Slice, I);
            begin
               if Node_Valid (Item) then
                  declare
                     Is_P : constant Boolean :=
                       Get_Node (Item).Elem_Kind = A_Pragma;
                  begin
                     if (Only_Pragmas and then Is_P)
                       or else (not Only_Pragmas
                                and then (Include_Pragmas or else not Is_P))
                     then
                        Res (Idx) := Make_Elem (Ctx, U, Item);
                        Idx := Idx + 1;
                     end if;
                  end;
               end if;
            end;
         end loop;
         return Res;
      end;
   end Slice_To_Elems;

   procedure Append_Pragmas_From_Slice
     (Slice : List_Slice;
      Vec   : in out Node_Vecs.Vector)
   is
      Len : constant Natural := List_Length (Slice);
   begin
      for I in 1 .. Len loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item)
              and then Get_Node (Item).Elem_Kind = A_Pragma
            then
               Node_Vecs.Append (Vec, Item);
            end if;
         end;
      end loop;
   end Append_Pragmas_From_Slice;

   function Vec_To_Unit_Elems
     (Ctx : Context_Id;
      U   : Unit_Id;
      Vec : Node_Vecs.Vector) return Element_List
   is
      Len : constant Natural := Natural (Node_Vecs.Length (Vec));
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;

      declare
         Res : Element_List (1 .. List_Index (Len));
      begin
         for I in 1 .. Len loop
            Res (List_Index (I)) := Make_Elem (Ctx, U, Node_Vecs.Element (Vec, I));
         end loop;
         return Res;
      end;
   end Vec_To_Unit_Elems;

   function Is_Trait_Expected (Rec : Node_Rec) return Boolean is
   begin
      case Rec.Elem_Kind is
         when A_Declaration =>
            return (Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration or else Rec.Decl_Kind = A_Variable_Declaration or else Rec.Decl_Kind = A_Constant_Declaration or else Rec.Decl_Kind = A_Deferred_Constant_Declaration or else Rec.Decl_Kind = A_Discriminant_Specification or else Rec.Decl_Kind = A_Loop_Parameter_Specification or else Rec.Decl_Kind = A_Procedure_Declaration or else Rec.Decl_Kind = A_Function_Declaration or else Rec.Decl_Kind = A_Parameter_Specification);

         when A_Definition =>
            case Rec.Def_Kind is
               when A_Component_Definition
                  | A_Private_Type_Definition
                  | A_Tagged_Private_Type_Definition
                  | A_Private_Extension_Definition =>
                  return True;

               when A_Type_Definition =>
                  return (Rec.Type_Kind = A_Derived_Type_Definition or else Rec.Type_Kind = A_Derived_Record_Extension_Definition or else Rec.Type_Kind = A_Record_Type_Definition or else Rec.Type_Kind = A_Tagged_Record_Type_Definition);

               when A_Formal_Type_Definition =>
                  return (Rec.Formal_Type_Kind = A_Formal_Private_Type_Definition or else Rec.Formal_Type_Kind = A_Formal_Tagged_Private_Type_Definition or else Rec.Formal_Type_Kind = A_Formal_Derived_Type_Definition);

               when others =>
                  return False;
            end case;

         when others =>
            return False;
      end case;
   end Is_Trait_Expected;

   function Is_Zero_Arg_Unit_Pragma (K : Pragma_Kinds) return Boolean is
   begin
      return (K = A_Pure_Pragma or else K = A_Preelaborate_Pragma or else K = An_Elaborate_Body_Pragma or else K = A_Shared_Passive_Pragma or else K = A_Remote_Types_Pragma or else K = A_Remote_Call_Interface_Pragma or else K = An_All_Calls_Remote_Pragma);
   end Is_Zero_Arg_Unit_Pragma;

   function Decl_Has_Name (Decl_Rec : Node_Rec; Target : Node_Id) return Boolean
   is
      Len : constant Natural := List_Length (Decl_Rec.L1);
   begin
      for I in 1 .. Len loop
         if List_Item (Decl_Rec.L1, I) = Target then
            return True;
         end if;
      end loop;
      return False;
   end Decl_Has_Name;

   function Decl_Matches_Ident_Name
     (Decl_Rec : Node_Rec;
      Name_Val : Name_Id) return Boolean
   is
      Len : constant Natural := List_Length (Decl_Rec.L1);
   begin
      if Name_Val = Nil_Name_Id then
         return False;
      end if;
      declare
         Key : constant String := To_Lower (Name_Text (Name_Val));
      begin
         if Key'Length = 0 then
            return False;
         end if;
         for I in 1 .. Len loop
            declare
               DN : constant Node_Id := List_Item (Decl_Rec.L1, I);
            begin
               if Node_Valid (DN) then
                  declare
                     DRec : constant Node_Rec := Get_Node (DN);
                  begin
                     if DRec.Name /= Nil_Name_Id
                       and then To_Lower (Name_Text (DRec.Name)) = Key
                     then
                        return True;
                     end if;
                  end;
               end if;
            end;
         end loop;
         return False;
      end;
   end Decl_Matches_Ident_Name;

   function Pragma_Applies_To_Decl
     (P_Id     : Node_Id;
      Decl_Id  : Node_Id;
      Decl_Rec : Node_Rec) return Boolean
   is
      PRec : constant Node_Rec := Get_Node (P_Id);
      ALen : constant Natural := List_Length (PRec.L1);
   begin
      for I in 1 .. ALen loop
         declare
            Assoc : constant Node_Id := List_Item (PRec.L1, I);
         begin
            if Node_Valid (Assoc) then
               declare
                  Actual : constant Node_Id := Get_Node (Assoc).C2;
               begin
                  if Node_Valid (Actual) then
                     declare
                        ARec : constant Node_Rec := Get_Node (Actual);
                     begin
                        if ARec.Sem_Decl = Decl_Id then
                           return True;
                        end if;
                        if ARec.Sem_Def /= Nil_Node_Id
                          and then Decl_Has_Name (Decl_Rec, ARec.Sem_Def)
                        then
                           return True;
                        end if;
                        if ARec.Sem_Def = Nil_Node_Id
                          and then ARec.Sem_Decl = Nil_Node_Id
                          and then ARec.Elem_Kind = An_Expression
                          and then ARec.Expr_Kind = An_Identifier
                          and then Decl_Matches_Ident_Name (Decl_Rec, ARec.Name)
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
   end Pragma_Applies_To_Decl;

   -- =========================================================================
   -- 13.1 Unit_Declaration
   -- =========================================================================

   function Unit_Declaration (Compilation_Unit : in Asis.Compilation_Unit)
                              return Asis.Declaration
   is
      U : constant Unit_Id := CU_Id (Compilation_Unit);
   begin
      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         Raise_Inappropriate_CU ("Unit_Declaration: Nil_Compilation_Unit");
      end if;

      declare
         URec : constant Unit_Rec := Get_Unit (U);
      begin
         if URec.Kind = Not_A_Unit then
            Raise_Inappropriate_CU ("Unit_Declaration: Not_A_Unit");
         end if;

         if (URec.Kind = A_Nonexistent_Declaration or else URec.Kind = A_Nonexistent_Body or else URec.Kind = A_Configuration_Compilation or else URec.Kind = An_Unknown_Unit)
         then
            return Nil_Element;
         end if;

         if URec.Unit_Decl = Nil_Node_Id
           or else not Node_Valid (URec.Unit_Decl)
         then
            return Nil_Element;
         end if;

         return Make_Elem (CU_Ctx (Compilation_Unit), U, URec.Unit_Decl);
      end;
   end Unit_Declaration;

   -- =========================================================================
   -- 13.2 Enclosing_Compilation_Unit
   -- =========================================================================

   function Enclosing_Compilation_Unit (Element : in Asis.Element)
                                        return Asis.Compilation_Unit
   is
      N : constant Node_Id := Elem_Node (Element);
      U : Unit_Id;
      C : Context_Id;
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         Raise_Inappropriate_Element
           ("Enclosing_Compilation_Unit: Nil_Element", Detail => "");
      end if;

      U := Elem_Unit (Element);
      if U = Nil_Unit_Id then
         U := Get_Node (N).Unit;
      end if;

      C := Elem_Ctx (Element);
      if C = Nil_Context_Id and then Unit_Valid (U) then
         C := Get_Unit (U).Ctx;
      end if;

      return Make_CU (C, U);
   end Enclosing_Compilation_Unit;

   -- =========================================================================
   -- 13.3 Context_Clause_Elements
   -- =========================================================================

   function Context_Clause_Elements
     (Compilation_Unit : in Asis.Compilation_Unit;
      Include_Pragmas  : in Boolean := False)
      return Asis.Context_Clause_List
   is
      U : constant Unit_Id := CU_Id (Compilation_Unit);
   begin
      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         Raise_Inappropriate_CU
           ("Context_Clause_Elements: Nil_Compilation_Unit");
      end if;

      declare
         URec : constant Unit_Rec := Get_Unit (U);
      begin
         if URec.Kind = Not_A_Unit then
            Raise_Inappropriate_CU ("Context_Clause_Elements: Not_A_Unit");
         end if;

         if (URec.Kind = A_Nonexistent_Declaration or else URec.Kind = A_Nonexistent_Body or else URec.Kind = An_Unknown_Unit)
         then
            return Nil_Element_List;
         end if;

         return Slice_To_Elems
           (Ctx             => CU_Ctx (Compilation_Unit),
            U               => U,
            Slice           => URec.Context_Clauses,
            Include_Pragmas => Include_Pragmas,
            Only_Pragmas    => False);
      end;
   end Context_Clause_Elements;

   -- =========================================================================
   -- 13.4 Configuration_Pragmas
   -- =========================================================================

   function Configuration_Pragmas (The_Context : in Asis.Context)
                                   return Asis.Pragma_Element_List
   is
      Ctx : constant Context_Id := Get_Context_Id (The_Context);
   begin
      if Ctx = Nil_Context_Id
        or else not Context_Exists (Ctx)
        or else not Context_Is_Open (Ctx)
      then
         Raise_Inappropriate_Context
           ("Configuration_Pragmas: Context is not open");
      end if;

      declare
         Units : constant Unit_Vecs.Vector := Context_Units (Ctx);
         Nodes : Node_Vecs.Vector;
         UIds  : Unit_Vecs.Vector;
      begin
         for UI in 1 .. Natural (Unit_Vecs.Length (Units)) loop
            declare
               U : constant Unit_Id := Unit_Vecs.Element (Units, UI);
            begin
               if Unit_Valid (U) then
               declare
                  URec : constant Unit_Rec := Get_Unit (U);
               begin
                  if URec.Kind = A_Configuration_Compilation then
                     for I in 1 .. List_Length (URec.Comp_Pragmas) loop
                        declare
                           Item : constant Node_Id :=
                             List_Item (URec.Comp_Pragmas, I);
                        begin
                           if Node_Valid (Item)
                             and then Get_Node (Item).Elem_Kind = A_Pragma
                           then
                              Node_Vecs.Append (Nodes, Item);
                              Unit_Vecs.Append (UIds, U);
                           end if;
                        end;
                     end loop;

                     for I in 1 .. List_Length (URec.Context_Clauses) loop
                        declare
                           Item : constant Node_Id :=
                             List_Item (URec.Context_Clauses, I);
                        begin
                           if Node_Valid (Item)
                             and then Get_Node (Item).Elem_Kind = A_Pragma
                           then
                              Node_Vecs.Append (Nodes, Item);
                              Unit_Vecs.Append (UIds, U);
                           end if;
                        end;
                     end loop;
                  end if;
               end;
               end if;
            end;
         end loop;

         if Node_Vecs.Is_Empty (Nodes) then
            return Nil_Element_List;
         end if;

         declare
            Len : constant Natural := Natural (Node_Vecs.Length (Nodes));
            Res : Pragma_Element_List (1 .. List_Index (Len));
         begin
            for I in 1 .. Len loop
               Res (List_Index (I)) :=
                 Make_Elem (Ctx, Unit_Vecs.Element (UIds, I), Node_Vecs.Element (Nodes, I));
            end loop;
            return Res;
         end;
      end;
   end Configuration_Pragmas;

   -- =========================================================================
   -- 13.5 Compilation_Pragmas
   -- =========================================================================

   function Compilation_Pragmas (Compilation_Unit : in Asis.Compilation_Unit)
                                 return Asis.Pragma_Element_List
   is
      U : constant Unit_Id := CU_Id (Compilation_Unit);
   begin
      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         Raise_Inappropriate_CU
           ("Compilation_Pragmas: Nil_Compilation_Unit");
      end if;

      declare
         URec : constant Unit_Rec := Get_Unit (U);
      begin
         if URec.Kind = Not_A_Unit then
            Raise_Inappropriate_CU ("Compilation_Pragmas: Not_A_Unit");
         end if;

         if (URec.Kind = A_Nonexistent_Declaration or else URec.Kind = A_Nonexistent_Body or else URec.Kind = An_Unknown_Unit)
         then
            return Nil_Element_List;
         end if;

         return Slice_To_Elems
           (Ctx          => CU_Ctx (Compilation_Unit),
            U            => U,
            Slice        => URec.Comp_Pragmas,
            Only_Pragmas => True);
      end;
   end Compilation_Pragmas;

   -- =========================================================================
   -- 13.6 - 13.28 Classification Queries
   -- =========================================================================

   function Element_Kind (Element : in Asis.Element)
                          return Asis.Element_Kinds
   is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_An_Element;
      end if;
      return Get_Node (N).Elem_Kind;
   end Element_Kind;

   function Pragma_Kind (Pragma_Element : in Asis.Pragma_Element)
                         return Asis.Pragma_Kinds
   is
      N : constant Node_Id := Elem_Node (Pragma_Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Pragma;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Pragma then
            return Not_A_Pragma;
         end if;
         return Rec.Pragma_Kind;
      end;
   end Pragma_Kind;

   function Defining_Name_Kind (Defining_Name : in Asis.Defining_Name)
                                return Asis.Defining_Name_Kinds
   is
      N : constant Node_Id := Elem_Node (Defining_Name);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Defining_Name;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Defining_Name then
            return Not_A_Defining_Name;
         end if;
         return Rec.Def_Name_Kind;
      end;
   end Defining_Name_Kind;

   function Declaration_Kind (Declaration : in Asis.Declaration)
                              return Asis.Declaration_Kinds
   is
      N : constant Node_Id := Elem_Node (Declaration);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Declaration;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Declaration then
            return Not_A_Declaration;
         end if;
         return Rec.Decl_Kind;
      end;
   end Declaration_Kind;

   function Trait_Kind (Element : in Asis.Element)
                        return Asis.Trait_Kinds
   is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Trait;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if not Is_Trait_Expected (Rec) then
            return Not_A_Trait;
         end if;

         if Rec.Trait_Kind /= Not_A_Trait then
            return Rec.Trait_Kind;
         end if;

         if Rec.Is_Abstract and then Rec.Is_Limited and then Rec.Is_Private
         then
            return An_Abstract_Limited_Private_Trait;
         elsif Rec.Is_Abstract and then Rec.Is_Limited then
            return An_Abstract_Limited_Trait;
         elsif Rec.Is_Abstract and then Rec.Is_Private then
            return An_Abstract_Private_Trait;
         elsif Rec.Is_Abstract then
            return An_Abstract_Trait;
         elsif Rec.Is_Limited and then Rec.Is_Private then
            return A_Limited_Private_Trait;
         elsif Rec.Is_Limited then
            return A_Limited_Trait;
         elsif Rec.Is_Private then
            return A_Private_Trait;
         elsif Rec.Is_Aliased then
            return An_Aliased_Trait;
         elsif Rec.Is_Reverse then
            return A_Reverse_Trait;
         else
            return An_Ordinary_Trait;
         end if;
      end;
   end Trait_Kind;

   function Declaration_Origin (Declaration : in Asis.Declaration)
                                return Asis.Declaration_Origins
   is
      N : constant Node_Id := Elem_Node (Declaration);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Declaration_Origin;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Declaration then
            return Not_A_Declaration_Origin;
         end if;
         if Rec.Decl_Origin /= An_Explicit_Declaration then
            return Rec.Decl_Origin;
         elsif Rec.Is_Part_Of_Inherited then
            return An_Implicit_Inherited_Declaration;
         elsif Rec.Is_Part_Of_Implicit and then Rec.Is_Predefined then
            return An_Implicit_Predefined_Declaration;
         else
            return An_Explicit_Declaration;
         end if;
      end;
   end Declaration_Origin;

   function Mode_Kind (Declaration : in Asis.Declaration)
                       return Asis.Mode_Kinds
   is
      N : constant Node_Id := Elem_Node (Declaration);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Mode;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Declaration
           or else (Rec.Decl_Kind /= A_Parameter_Specification and then Rec.Decl_Kind /= A_Formal_Object_Declaration)
         then
            return Not_A_Mode;
         end if;
         if Rec.Mode_Kind = Not_A_Mode then
            return A_Default_In_Mode;
         end if;
         return Rec.Mode_Kind;
      end;
   end Mode_Kind;

   function Default_Kind (Declaration : in Asis.Generic_Formal_Parameter)
                          return Asis.Subprogram_Default_Kinds
   is
      N : constant Node_Id := Elem_Node (Declaration);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Default;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Declaration
           or else (Rec.Decl_Kind /= A_Formal_Procedure_Declaration and then Rec.Decl_Kind /= A_Formal_Function_Declaration)
         then
            return Not_A_Default;
         end if;
         if Rec.Default_Kind = Not_A_Default then
            return A_Nil_Default;
         end if;
         return Rec.Default_Kind;
      end;
   end Default_Kind;

   function Definition_Kind (Definition : in Asis.Definition)
                             return Asis.Definition_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Definition;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition then
            return Not_A_Definition;
         end if;
         return Rec.Def_Kind;
      end;
   end Definition_Kind;

   function Type_Kind (Definition : in Asis.Type_Definition)
                       return Asis.Type_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Type_Definition;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition
           or else Rec.Def_Kind /= A_Type_Definition
         then
            return Not_A_Type_Definition;
         end if;
         return Rec.Type_Kind;
      end;
   end Type_Kind;

   function Formal_Type_Kind (Definition : in Asis.Formal_Type_Definition)
                              return Asis.Formal_Type_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Formal_Type_Definition;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition
           or else Rec.Def_Kind /= A_Formal_Type_Definition
         then
            return Not_A_Formal_Type_Definition;
         end if;
         return Rec.Formal_Type_Kind;
      end;
   end Formal_Type_Kind;

   function Access_Type_Kind (Definition : in Asis.Access_Type_Definition)
                              return Asis.Access_Type_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_An_Access_Type_Definition;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition then
            return Not_An_Access_Type_Definition;
         end if;
         if (Rec.Def_Kind = A_Type_Definition
             and then Rec.Type_Kind = An_Access_Type_Definition)
           or else (Rec.Def_Kind = A_Formal_Type_Definition
                    and then Rec.Formal_Type_Kind =
                      A_Formal_Access_Type_Definition)
         then
            return Rec.Access_Type_Kind;
         end if;
         return Not_An_Access_Type_Definition;
      end;
   end Access_Type_Kind;

   function Root_Type_Kind (Definition : in Asis.Root_Type_Definition)
                            return Asis.Root_Type_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Root_Type_Definition;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition
           or else Rec.Def_Kind /= A_Type_Definition
           or else Rec.Type_Kind /= A_Root_Type_Definition
         then
            return Not_A_Root_Type_Definition;
         end if;
         return Rec.Root_Type_Kind;
      end;
   end Root_Type_Kind;

   function Constraint_Kind (Definition : in Asis.Constraint)
                             return Asis.Constraint_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Constraint;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition
           or else Rec.Def_Kind /= A_Constraint
         then
            return Not_A_Constraint;
         end if;
         return Rec.Constraint_Kind;
      end;
   end Constraint_Kind;

   function Discrete_Range_Kind (Definition : in Asis.Discrete_Range)
                                 return Asis.Discrete_Range_Kinds
   is
      N : constant Node_Id := Elem_Node (Definition);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Discrete_Range;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Definition
           or else (Rec.Def_Kind /= A_Discrete_Subtype_Definition and then Rec.Def_Kind /= A_Discrete_Range)
         then
            return Not_A_Discrete_Range;
         end if;
         return Rec.Disc_Range_Kind;
      end;
   end Discrete_Range_Kind;

   function Expression_Kind (Expression : in Asis.Expression)
                             return Asis.Expression_Kinds
   is
      N : constant Node_Id := Elem_Node (Expression);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_An_Expression;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Expression then
            return Not_An_Expression;
         end if;
         return Rec.Expr_Kind;
      end;
   end Expression_Kind;

   function Operator_Kind (Element : in Asis.Element)
                           return Asis.Operator_Kinds
   is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_An_Operator;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if (Rec.Elem_Kind = A_Defining_Name
             and then Rec.Def_Name_Kind = A_Defining_Operator_Symbol)
           or else (Rec.Elem_Kind = An_Expression
                    and then Rec.Expr_Kind = An_Operator_Symbol)
         then
            return Rec.Op_Kind;
         end if;
         return Not_An_Operator;
      end;
   end Operator_Kind;

   function Attribute_Kind (Expression : in Asis.Expression)
                            return Asis.Attribute_Kinds
   is
      N : constant Node_Id := Elem_Node (Expression);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_An_Attribute;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Expression
           or else Rec.Expr_Kind /= An_Attribute_Reference
         then
            return Not_An_Attribute;
         end if;
         return Rec.Attr_Kind;
      end;
   end Attribute_Kind;

   function Association_Kind (Association : in Asis.Association)
                              return Asis.Association_Kinds
   is
      N : constant Node_Id := Elem_Node (Association);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_An_Association;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Association then
            return Not_An_Association;
         end if;
         return Rec.Assoc_Kind;
      end;
   end Association_Kind;

   function Statement_Kind (Statement : in Asis.Statement)
                            return Asis.Statement_Kinds
   is
      N : constant Node_Id := Elem_Node (Statement);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Statement;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Statement then
            return Not_A_Statement;
         end if;
         return Rec.Stmt_Kind;
      end;
   end Statement_Kind;

   function Path_Kind (Path : in Asis.Path) return Asis.Path_Kinds is
      N : constant Node_Id := Elem_Node (Path);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Path;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Path then
            return Not_A_Path;
         end if;
         return Rec.Path_Kind;
      end;
   end Path_Kind;

   function Clause_Kind (Clause : in Asis.Clause)
                         return Asis.Clause_Kinds
   is
      N : constant Node_Id := Elem_Node (Clause);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Clause;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Clause then
            return Not_A_Clause;
         end if;
         return Rec.Clause_Kind;
      end;
   end Clause_Kind;

   function Representation_Clause_Kind
     (Clause : in Asis.Representation_Clause)
      return Asis.Representation_Clause_Kinds
   is
      N : constant Node_Id := Elem_Node (Clause);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return Not_A_Representation_Clause;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Clause
           or else Rec.Clause_Kind /= A_Representation_Clause
         then
            return Not_A_Representation_Clause;
         end if;
         return Rec.Rep_Clause_Kind;
      end;
   end Representation_Clause_Kind;

   -- =========================================================================
   -- 13.29 - 13.35 Nil, Equality, Origin Predicates
   -- =========================================================================

   function Is_Nil (Right : in Asis.Element) return Boolean is
   begin
      return Elem_Node (Right) = Nil_Node_Id;
   end Is_Nil;

   function Is_Nil (Right : in Asis.Element_List) return Boolean is
   begin
      return Right'Length = 0;
   end Is_Nil;

   function Is_Equal
     (Left  : in Asis.Element;
      Right : in Asis.Element) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      elsif Is_Nil (Left) or else Is_Nil (Right) then
         return False;
      end if;
      return Elem_Node (Left) = Elem_Node (Right)
        and then Elem_Unit (Left) = Elem_Unit (Right);
   end Is_Equal;

   function Is_Identical
     (Left  : in Asis.Element;
      Right : in Asis.Element) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      end if;
      return Is_Equal (Left, Right)
        and then Elem_Ctx (Left) = Elem_Ctx (Right);
   end Is_Identical;

   function Is_Part_Of_Implicit (Element : in Asis.Element) return Boolean is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return False;
      end if;
      return Get_Node (N).Is_Part_Of_Implicit;
   end Is_Part_Of_Implicit;

   function Is_Part_Of_Inherited (Element : in Asis.Element) return Boolean is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return False;
      end if;
      return Get_Node (N).Is_Part_Of_Inherited;
   end Is_Part_Of_Inherited;

   function Is_Part_Of_Instance (Element : in Asis.Element) return Boolean is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return False;
      end if;
      return Get_Node (N).Is_Part_Of_Instance;
   end Is_Part_Of_Instance;

   -- =========================================================================
   -- 13.36 Enclosing_Element
   -- =========================================================================

   function Enclosing_Element (Element : in Asis.Element)
                               return Asis.Element
   is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         Raise_Inappropriate_Element ("Enclosing_Element: Nil_Element", Detail => "");
      end if;

      declare
         Par : constant Node_Id := Get_Node (N).Parent;
      begin
         if Par = Nil_Node_Id or else not Node_Valid (Par) then
            return Nil_Element;
         end if;
         return Make_Elem (Elem_Ctx (Element), Elem_Unit (Element), Par);
      end;
   end Enclosing_Element;

   function Enclosing_Element
     (Element                    : in Asis.Element;
      Expected_Enclosing_Element : in Asis.Element) return Asis.Element
   is
      pragma Unreferenced (Expected_Enclosing_Element);
   begin
      return Enclosing_Element (Element);
   end Enclosing_Element;

   -- =========================================================================
   -- 13.37 Pragmas
   -- =========================================================================

   function Pragmas (The_Element : in Asis.Element)
                     return Asis.Pragma_Element_List
   is
      N : constant Node_Id := Elem_Node (The_Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         Raise_Inappropriate_Element ("Pragmas: Nil_Element", Detail => "");
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
         Vec : Node_Vecs.Vector;
      begin
         case Rec.Elem_Kind is
            when A_Path =>
               if Rec.Path_Kind = A_Case_Path then
                  Append_Pragmas_From_Slice (Rec.L1, Vec);
                  Append_Pragmas_From_Slice (Rec.L2, Vec);
               else
                  Append_Pragmas_From_Slice (Rec.L1, Vec);
               end if;

            when An_Exception_Handler =>
               Append_Pragmas_From_Slice (Rec.L1, Vec);
               Append_Pragmas_From_Slice (Rec.L2, Vec);

            when A_Declaration =>
               case Rec.Decl_Kind is
                  when A_Procedure_Body_Declaration
                     | A_Function_Body_Declaration
                     | An_Entry_Body_Declaration =>
                     Append_Pragmas_From_Slice (Rec.L3, Vec);
                     Append_Pragmas_From_Slice (Rec.L4, Vec);
                     Append_Pragmas_From_Slice (Rec.L5, Vec);

                  when A_Package_Declaration =>
                     Append_Pragmas_From_Slice (Rec.L2, Vec);
                     Append_Pragmas_From_Slice (Rec.L3, Vec);

                  when A_Package_Body_Declaration
                     | A_Task_Body_Declaration =>
                     Append_Pragmas_From_Slice (Rec.L2, Vec);
                     Append_Pragmas_From_Slice (Rec.L3, Vec);
                     Append_Pragmas_From_Slice (Rec.L4, Vec);

                  when A_Protected_Body_Declaration =>
                     Append_Pragmas_From_Slice (Rec.L2, Vec);

                  when A_Generic_Procedure_Declaration
                     | A_Generic_Function_Declaration =>
                     Append_Pragmas_From_Slice (Rec.L5, Vec);

                  when A_Generic_Package_Declaration =>
                     Append_Pragmas_From_Slice (Rec.L5, Vec);
                     Append_Pragmas_From_Slice (Rec.L2, Vec);
                     Append_Pragmas_From_Slice (Rec.L3, Vec);

                  when others =>
                     Raise_Inappropriate_Element
                       ("Pragmas: inappropriate declaration kind", Detail => "");
               end case;

            when A_Definition =>
               case Rec.Def_Kind is
                  when A_Record_Definition | A_Variant_Part =>
                     Append_Pragmas_From_Slice (Rec.L1, Vec);

                  when A_Variant =>
                     Append_Pragmas_From_Slice (Rec.L2, Vec);

                  when A_Task_Definition | A_Protected_Definition =>
                     Append_Pragmas_From_Slice (Rec.L1, Vec);
                     Append_Pragmas_From_Slice (Rec.L2, Vec);

                  when others =>
                     Raise_Inappropriate_Element
                       ("Pragmas: inappropriate definition kind", Detail => "");
               end case;

            when A_Statement =>
               case Rec.Stmt_Kind is
                  when A_Loop_Statement
                     | A_While_Loop_Statement
                     | A_For_Loop_Statement =>
                     Append_Pragmas_From_Slice (Rec.L1, Vec);

                  when A_Block_Statement =>
                     Append_Pragmas_From_Slice (Rec.L1, Vec);
                     Append_Pragmas_From_Slice (Rec.L2, Vec);
                     Append_Pragmas_From_Slice (Rec.L3, Vec);

                  when An_Accept_Statement =>
                     Append_Pragmas_From_Slice (Rec.L2, Vec);
                     Append_Pragmas_From_Slice (Rec.L3, Vec);

                  when others =>
                     Raise_Inappropriate_Element
                       ("Pragmas: inappropriate statement kind", Detail => "");
               end case;

            when A_Clause =>
               if Rec.Clause_Kind = A_Representation_Clause
                 and then Rec.Rep_Clause_Kind = A_Record_Representation_Clause
               then
                  Append_Pragmas_From_Slice (Rec.L1, Vec);
               else
                  Raise_Inappropriate_Element
                    ("Pragmas: inappropriate clause kind", Detail => "");
               end if;

            when others =>
               Raise_Inappropriate_Element
                 ("Pragmas: inappropriate element kind", Detail => "");
         end case;

         return Vec_To_Unit_Elems
           (Elem_Ctx (The_Element), Elem_Unit (The_Element), Vec);
      end;
   end Pragmas;

   -- =========================================================================
   -- 13.38 Corresponding_Pragmas
   -- =========================================================================

   function Corresponding_Pragmas (Element : in Asis.Element)
                                   return Asis.Pragma_Element_List
   is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         Raise_Inappropriate_Element ("Corresponding_Pragmas: Nil_Element", Detail => "");
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
         U   : Unit_Id := Elem_Unit (Element);
         Ctx : constant Context_Id := Elem_Ctx (Element);
         Vec : Node_Vecs.Vector;

         procedure Scan_Slice (S : List_Slice; Allow_Zero_Arg : Boolean) is
            Len : constant Natural := List_Length (S);
         begin
            for I in 1 .. Len loop
               declare
                  Item : constant Node_Id := List_Item (S, I);
               begin
                  if Node_Valid (Item) then
                     declare
                        PRec : constant Node_Rec := Get_Node (Item);
                     begin
                        if PRec.Elem_Kind = A_Pragma then
                           if Allow_Zero_Arg
                             and then List_Length (PRec.L1) = 0
                             and then Is_Zero_Arg_Unit_Pragma (PRec.Pragma_Kind)
                           then
                              Node_Vecs.Append_Unique (Vec, Item);
                           elsif Pragma_Applies_To_Decl (Item, N, Rec) then
                              Node_Vecs.Append_Unique (Vec, Item);
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end Scan_Slice;
      begin
         if U = Nil_Unit_Id then
            U := Rec.Unit;
         end if;
         if (Rec.Elem_Kind /= A_Declaration and then Rec.Elem_Kind /= A_Statement) then
            Raise_Inappropriate_Element
              ("Corresponding_Pragmas: expected Declaration or Statement", Detail => "");
         end if;

         if Rec.Elem_Kind = A_Statement then
            return Nil_Element_List;
         end if;

         --  Check sibling pragmas in the enclosing element (if any).
         if Rec.Parent /= Nil_Node_Id and then Node_Valid (Rec.Parent) then
            declare
               Par : constant Node_Rec := Get_Node (Rec.Parent);
            begin
               Scan_Slice (Par.L1, Allow_Zero_Arg => False);
               Scan_Slice (Par.L2, Allow_Zero_Arg => False);
               Scan_Slice (Par.L3, Allow_Zero_Arg => False);
               Scan_Slice (Par.L4, Allow_Zero_Arg => False);
               Scan_Slice (Par.L5, Allow_Zero_Arg => False);
            end;
         elsif Unit_Valid (U) then
            --  Library-level unit declaration: check compilation/context pragmas
            --  and zero-argument program-unit pragmas in the unit itself.
            declare
               URec : constant Unit_Rec := Get_Unit (U);
            begin
               Scan_Slice (URec.Comp_Pragmas, Allow_Zero_Arg => True);
               Scan_Slice (URec.Context_Clauses, Allow_Zero_Arg => True);
            end;
         end if;

         --  Program-unit pragmas inside a package/generic package spec
         if (Rec.Decl_Kind = A_Package_Declaration or else Rec.Decl_Kind = A_Generic_Package_Declaration)
         then
            Scan_Slice (Rec.L2, Allow_Zero_Arg => True);
         end if;

         return Vec_To_Unit_Elems (Ctx, U, Vec);
      end;
   end Corresponding_Pragmas;

   -- =========================================================================
   -- 13.39 Pragma_Name_Image
   -- =========================================================================

   function Pragma_Name_Image (Pragma_Element : in Asis.Pragma_Element)
                               return Program_Text
   is
      N : constant Node_Id := Elem_Node (Pragma_Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         Raise_Inappropriate_Element ("Pragma_Name_Image: Nil_Element", Detail => "");
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Pragma then
            Raise_Inappropriate_Element
              ("Pragma_Name_Image: Element is not A_Pragma", Detail => "");
         end if;
         return Name_Wide (Rec.Name);
      end;
   end Pragma_Name_Image;

   -- =========================================================================
   -- 13.40 Pragma_Argument_Associations
   -- =========================================================================

   function Pragma_Argument_Associations
     (Pragma_Element : in Asis.Pragma_Element) return Asis.Association_List
   is
      N : constant Node_Id := Elem_Node (Pragma_Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         Raise_Inappropriate_Element
           ("Pragma_Argument_Associations: Nil_Element", Detail => "");
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Pragma then
            Raise_Inappropriate_Element
              ("Pragma_Argument_Associations: Element is not A_Pragma", Detail => "");
         end if;

         return Slice_To_Elems
           (Ctx             => Elem_Ctx (Pragma_Element),
            U               => Elem_Unit (Pragma_Element),
            Slice           => Rec.L1,
            Include_Pragmas => True,
            Only_Pragmas    => False);
      end;
   end Pragma_Argument_Associations;

   -- =========================================================================
   -- 13.41 Debug_Image
   -- =========================================================================

   function Debug_Image (Element : in Asis.Element) return Wide_String is
      use Ada.Strings.Wide_Unbounded;
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return "Nil_Element";
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
         Buf : Unbounded_Wide_String;
      begin
         Append (Buf, To_Wide (Element_Kinds'Image (Rec.Elem_Kind)));

         case Rec.Elem_Kind is
            when Not_An_Element =>
               null;
            when A_Pragma =>
               Append (Buf, To_Wide ("/" & Pragma_Kinds'Image (Rec.Pragma_Kind)));
            when A_Defining_Name =>
               Append
                 (Buf,
                  To_Wide ("/" & Defining_Name_Kinds'Image (Rec.Def_Name_Kind)));
            when A_Declaration =>
               Append
                 (Buf,
                  To_Wide ("/" & Declaration_Kinds'Image (Rec.Decl_Kind)));
            when A_Definition =>
               Append
                 (Buf,
                  To_Wide ("/" & Definition_Kinds'Image (Rec.Def_Kind)));
               if Rec.Def_Kind = A_Type_Definition then
                  Append
                    (Buf, To_Wide ("/" & Type_Kinds'Image (Rec.Type_Kind)));
               elsif Rec.Def_Kind = A_Formal_Type_Definition then
                  Append
                    (Buf,
                     To_Wide
                       ("/" & Formal_Type_Kinds'Image (Rec.Formal_Type_Kind)));
               elsif Rec.Def_Kind = A_Constraint then
                  Append
                    (Buf,
                     To_Wide
                       ("/" & Constraint_Kinds'Image (Rec.Constraint_Kind)));
               elsif (Rec.Def_Kind = A_Discrete_Subtype_Definition or else Rec.Def_Kind = A_Discrete_Range)
               then
                  Append
                    (Buf,
                     To_Wide
                       ("/" & Discrete_Range_Kinds'Image (Rec.Disc_Range_Kind)));
               end if;
            when An_Expression =>
               Append
                 (Buf,
                  To_Wide ("/" & Expression_Kinds'Image (Rec.Expr_Kind)));
            when An_Association =>
               Append
                 (Buf,
                  To_Wide ("/" & Association_Kinds'Image (Rec.Assoc_Kind)));
            when A_Statement =>
               Append
                 (Buf,
                  To_Wide ("/" & Statement_Kinds'Image (Rec.Stmt_Kind)));
            when A_Path =>
               Append (Buf, To_Wide ("/" & Path_Kinds'Image (Rec.Path_Kind)));
            when A_Clause =>
               Append
                 (Buf, To_Wide ("/" & Clause_Kinds'Image (Rec.Clause_Kind)));
               if Rec.Clause_Kind = A_Representation_Clause then
                  Append
                    (Buf,
                     To_Wide
                       ("/" &
                        Representation_Clause_Kinds'Image
                          (Rec.Rep_Clause_Kind)));
               end if;
            when An_Exception_Handler =>
               null;
         end case;

         if Rec.Name /= Nil_Name_Id then
            Append (Buf, To_Wide (" """ & Name_Text (Rec.Name) & """"));
         end if;

         Append
           (Buf,
            To_Wide
              (" [node=" & Trim_Img (Node_Id'Image (N)) &
               " unit=" & Trim_Img (Unit_Id'Image (Elem_Unit (Element)))));

         if Rec.Span.First_Line > 0 then
            Append
              (Buf,
               To_Wide
                 (" " &
                  Trim_Img (Natural'Image (Rec.Span.First_Line)) & ":" &
                  Trim_Img (Natural'Image (Rec.Span.First_Col)) & ".." &
                  Trim_Img (Natural'Image (Rec.Span.Last_Line)) & ":" &
                  Trim_Img (Natural'Image (Rec.Span.Last_Col))));
         end if;

         Append (Buf, "]");
         return To_Wide_String (Buf);
      end;
   end Debug_Image;

   -- =========================================================================
   -- 13.42 Hash
   -- =========================================================================

   function Hash (Element : in Asis.Element) return Asis.ASIS_Integer is
      use Interfaces;
      N : constant Node_Id := Elem_Node (Element);
      U : constant Unit_Id := Elem_Unit (Element);
      H : Unsigned_32;
   begin
      if N = Nil_Node_Id then
         return 0;
      end if;
      H := Unsigned_32 (N) * 2654435761 xor (Unsigned_32 (U) * 40503);
      H := H xor Shift_Right (H, 16);
      return Asis.ASIS_Integer (H and 16#7FFF_FFFF#);
   end Hash;

end Asis.Elements;
