-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 statements (Chapter 5, 9, 11), exception handlers, and
-- Chapter 13 representation clauses parser.

with A95_Ids; use A95_Ids;
with Asis.Store;

package A95_Parser.Stmts is

   -- Parse a sequence_of_statements up to a block terminator (end, else, elsif, when, or, then, exception, etc.)
   procedure Parse_Statements
     (P     : in out Parse_State;
      Stmts : out Asis.Store.Node_Vecs.Vector);

   -- Parse a single statement (including optional <<label>> list)
   function Parse_Statement (P : in out Parse_State) return Node_Id;

   -- Parse exception handler list after `exception` keyword
   procedure Parse_Exception_Handlers
     (P        : in out Parse_State;
      Handlers : out Asis.Store.Node_Vecs.Vector);

   -- Parse Chapter 13 representation clause starting at `for` keyword
   function Parse_Rep_Clause (P : in out Parse_State) return Node_Id;

end A95_Parser.Stmts;
