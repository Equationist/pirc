-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 declarations, types, subtypes, packages, subprograms, tasks,
-- protected units, and generic declarations parser.

with A95_Ids; use A95_Ids;
with Asis.Store;

package A95_Parser.Decls is

   -- Parse a declarative_part up to a terminator (begin, end, private, is, etc.)
   procedure Parse_Declarative_Part
     (P            : in out Parse_State;
      Items        : out Asis.Store.Node_Vecs.Vector;
      Allow_Bodies : Boolean := True);

   -- Parse a single basic_declarative_item or body
   function Parse_Decl_Item
     (P            : in out Parse_State;
      Allow_Bodies : Boolean := True) return Node_Id;

   -- Parse a library_unit_declaration / library_unit_body / library_unit_renaming / subunit
   function Parse_Library_Item
     (P          : in out Parse_State;
      Is_Private : Boolean := False) return Node_Id;

   function Parse_Subunit (P : in out Parse_State; Parent_Name : out Unbounded_String) return Node_Id;

   -- Type & subtype definitions
   function Parse_Type_Decl (P : in out Parse_State) return Node_Id;
   function Parse_Subtype_Decl (P : in out Parse_State) return Node_Id;
   function Parse_Subtype_Indication (P : in out Parse_State) return Node_Id;
   function Parse_Constraint (P : in out Parse_State) return Node_Id;
   function Parse_Discriminant_Part (P : in out Parse_State) return Node_Id;
   function Parse_Record_Definition (P : in out Parse_State) return Node_Id;

   -- Subprograms, packages, tasks, protected, generics
   function Parse_Parameter_Profile (P : in out Parse_State) return Asis.Store.Node_Vecs.Vector;
   function Parse_Subprogram_Decl_Or_Body
     (P            : in out Parse_State;
      Allow_Bodies : Boolean := True;
      Is_Generic   : Boolean := False;
      Gen_Formals  : List_Slice := Empty_Slice) return Node_Id;
   function Parse_Package_Decl_Or_Body
     (P            : in out Parse_State;
      Allow_Bodies : Boolean := True;
      Is_Generic   : Boolean := False;
      Gen_Formals  : List_Slice := Empty_Slice) return Node_Id;
   function Parse_Task_Decl_Or_Body
     (P            : in out Parse_State;
      Allow_Bodies : Boolean := True) return Node_Id;
   function Parse_Protected_Decl_Or_Body
     (P            : in out Parse_State;
      Allow_Bodies : Boolean := True) return Node_Id;
   function Parse_Entry_Decl_Or_Body
     (P            : in out Parse_State;
      Is_Protected : Boolean := False;
      Is_Body      : Boolean := False) return Node_Id;
   function Parse_Generic_Decl (P : in out Parse_State) return Node_Id;

end A95_Parser.Decls;
