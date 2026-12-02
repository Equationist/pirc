-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 ASIS 2.0 implementation: Asis.Clauses.

with A95_Ids;             use A95_Ids;
with Asis.Store;          use Asis.Store;

package body Asis.Clauses is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Fetch_Clause (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate_Element (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Clause then
            Raise_Inappropriate_Element (Query);
         end if;
         return Rec;
      end;
   end Fetch_Clause;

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
            return List_To_Elems (Rec.L1);
         when others =>
            Raise_Inappropriate_Element ("Asis.Clauses.Clause_Names");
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
            return Make_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate_Element ("Asis.Clauses.Representation_Clause_Name");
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
         Raise_Inappropriate_Element ("Asis.Clauses.Representation_Clause_Expression");
      end if;

      case Rec.Rep_Clause_Kind is
         when An_Attribute_Definition_Clause
            | An_Enumeration_Representation_Clause
            | An_At_Clause
         =>
            return Make_Elem (Rec.C2);
         when others =>
            Raise_Inappropriate_Element ("Asis.Clauses.Representation_Clause_Expression");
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
         Raise_Inappropriate_Element ("Asis.Clauses.Mod_Clause_Expression");
      end if;
      return Make_Elem (Rec.C2);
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
         Raise_Inappropriate_Element ("Asis.Clauses.Component_Clauses");
      end if;
      return Filter_List_Elems (Rec.L1, Include_Pragmas);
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
         Raise_Inappropriate_Element ("Asis.Clauses.Component_Clause_Position");
      end if;
      return Make_Elem (Rec.C2);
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
         Raise_Inappropriate_Element ("Asis.Clauses.Component_Clause_Range");
      end if;
      return Make_Elem (Rec.C3);
   end Component_Clause_Range;

end Asis.Clauses;
