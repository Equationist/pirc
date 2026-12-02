-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 5, 9, and 11 statement and exception handler legality checking.

with A95_Ids; use A95_Ids;
with Asis.Store; use Asis.Store;

package A95_Sem.Stmts is

   procedure Analyze_Stmt_List (S : in out Sem_Context; Stmts : List_Slice);
   procedure Analyze_Stmt (S : in out Sem_Context; Stmt : Node_Id);
   procedure Analyze_Handlers (S : in out Sem_Context; Handlers : List_Slice);

end A95_Sem.Stmts;
