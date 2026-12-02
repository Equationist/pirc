-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 ASIS 2.0 implementation: Asis.Clauses.

with A95_Ids;             use A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;          use Asis.Store;

package body Asis.Clauses is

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

   function Fetch_Clause (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Clause then
            Raise_Inappropriate (Query);
         end if;
         return Rec;
      end;
   end Fetch_Clause;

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

   function Filter_List
     (S               : List_Slice;
      Include_Pragmas : Boolean) return Element_List
   is
      Len : constant Natural := List_Length (S);
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;

      if Include_Pragmas then
         return List_To_Elems (S);
      end if;

      declare
         V : Node_Vecs.Vector;
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (S, I);
            begin
               if Node_Valid (Item)
                 and then Get_Node (Item).Elem_Kind /= A_Pragma
               then
                  V.Append (Item);
               end if;
            end;
         end loop;
         if V.Is_Empty then
            return Nil_Element_List;
         end if;
         return Vec_To_Elems (V);
      end;
   end Filter_List;

   -- =========================================================================
   -- 19.1 function Clause_Names
   -- =========================================================================

   function Clause_Names (Clause : in Asis.Element)
                          return Asis.Name_List
   is
      Rec : constant Node_Rec := Fetch_Clause (Clause, "Asis.Clauses.Clause_Names");
   begin
      case Rec.Clause_Kind is
         when A_Use_Package_Clause | A_Use_Type_Clause | A_With_Clause =>
            return Safe_List (Rec.L1);
         when others =>
            Raise_Inappropriate ("Asis.Clauses.Clause_Names");
      end case;
   end Clause_Names;

   -- =========================================================================
   -- 19.2 function Representation_Clause_Name
   -- =========================================================================

   function Representation_Clause_Name (Clause : in Asis.Clause)
                                        return Asis.Name
   is
      Rec : constant Node_Rec :=
        Fetch_Clause (Clause, "Asis.Clauses.Representation_Clause_Name");
   begin
      case Rec.Clause_Kind is
         when A_Representation_Clause | A_Component_Clause =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Clauses.Representation_Clause_Name");
      end case;
   end Representation_Clause_Name;

   -- =========================================================================
   -- 19.3 function Representation_Clause_Expression
   -- =========================================================================

   function Representation_Clause_Expression
               (Clause : in Asis.Representation_Clause)
                return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Clause (Clause, "Asis.Clauses.Representation_Clause_Expression");
   begin
      if Rec.Clause_Kind /= A_Representation_Clause then
         Raise_Inappropriate ("Asis.Clauses.Representation_Clause_Expression");
      end if;

      case Rec.Rep_Clause_Kind is
         when An_Attribute_Definition_Clause
            | An_Enumeration_Representation_Clause
            | An_At_Clause
         =>
            return Safe_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate ("Asis.Clauses.Representation_Clause_Expression");
      end case;
   end Representation_Clause_Expression;

   -- =========================================================================
   -- 19.4 function Mod_Clause_Expression
   -- =========================================================================

   function Mod_Clause_Expression (Clause : in Asis.Representation_Clause)
                                   return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Clause (Clause, "Asis.Clauses.Mod_Clause_Expression");
   begin
      if Rec.Clause_Kind /= A_Representation_Clause
        or else Rec.Rep_Clause_Kind /= A_Record_Representation_Clause
      then
         Raise_Inappropriate ("Asis.Clauses.Mod_Clause_Expression");
      end if;
      return Safe_Elem (Rec.C2);
   end Mod_Clause_Expression;

   -- =========================================================================
   -- 19.5 function Component_Clauses
   -- =========================================================================

   function Component_Clauses (Clause          : in Asis.Representation_Clause;
                               Include_Pragmas : in Boolean := False)
                               return Asis.Component_Clause_List
   is
      Rec : constant Node_Rec :=
        Fetch_Clause (Clause, "Asis.Clauses.Component_Clauses");
   begin
      if Rec.Clause_Kind /= A_Representation_Clause
        or else Rec.Rep_Clause_Kind /= A_Record_Representation_Clause
      then
         Raise_Inappropriate ("Asis.Clauses.Component_Clauses");
      end if;
      return Filter_List (Rec.L1, Include_Pragmas);
   end Component_Clauses;

   -- =========================================================================
   -- 19.6 function Component_Clause_Position
   -- =========================================================================

   function Component_Clause_Position (Clause : in Asis.Component_Clause)
                                       return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Clause (Clause, "Asis.Clauses.Component_Clause_Position");
   begin
      if Rec.Clause_Kind /= A_Component_Clause then
         Raise_Inappropriate ("Asis.Clauses.Component_Clause_Position");
      end if;
      return Safe_Elem (Rec.C2);
   end Component_Clause_Position;

   -- =========================================================================
   -- 19.7 function Component_Clause_Range
   -- =========================================================================

   function Component_Clause_Range (Clause : in Asis.Component_Clause)
                                    return Asis.Discrete_Range
   is
      Rec : constant Node_Rec :=
        Fetch_Clause (Clause, "Asis.Clauses.Component_Clause_Range");
   begin
      if Rec.Clause_Kind /= A_Component_Clause then
         Raise_Inappropriate ("Asis.Clauses.Component_Clause_Range");
      end if;
      return Safe_Elem (Rec.C3);
   end Component_Clause_Range;

end Asis.Clauses;
