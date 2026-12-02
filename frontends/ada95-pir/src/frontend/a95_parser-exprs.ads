-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 expressions, names, aggregates, attributes, qualified expressions,
-- allocators, and discrete ranges parser.

with A95_Ids; use A95_Ids;
with Asis;
with Asis.Store;

package A95_Parser.Exprs is

   -- Full Ada 95 expression hierarchy (RM 4.4)
   function Parse_Expression (P : in out Parse_State) return Node_Id;
   function Parse_Relation (P : in out Parse_State) return Node_Id;
   function Parse_Simple_Expression (P : in out Parse_State) return Node_Id;
   function Parse_Term (P : in out Parse_State) return Node_Id;
   function Parse_Factor (P : in out Parse_State) return Node_Id;
   function Parse_Primary (P : in out Parse_State) return Node_Id;

   -- Names (identifiers, operator symbols, selected components, calls/indexes/slices,
   -- explicit dereferences .all, attribute references 'Attr)
   function Parse_Name (P : in out Parse_State) return Node_Id;

   -- Subtype mark (identifier or dotted selected name, optionally 'Base or 'Class)
   function Parse_Subtype_Mark (P : in out Parse_State) return Node_Id;

   -- Ranges & discrete ranges (RM 3.5, 3.6.1)
   function Parse_Range (P : in out Parse_State) return Node_Id;
   function Parse_Discrete_Range
     (P            : in out Parse_State;
      For_Subtype  : Boolean := False) return Node_Id;

   -- Parenthesized expression or record/array/extension aggregate (RM 4.3, 4.4)
   function Parse_Paren_Or_Aggregate (P : in out Parse_State) return Node_Id;

   -- Parameter / generic / pragma association list inside (...)
   function Parse_Association_List
     (P          : in out Parse_State;
      Assoc_Kind : Asis.Association_Kinds) return Asis.Store.Node_Vecs.Vector;

   -- Discrete choice list (for case alternatives, variants, aggregates)
   function Parse_Discrete_Choice_List (P : in out Parse_State) return Asis.Store.Node_Vecs.Vector;

end A95_Parser.Exprs;
