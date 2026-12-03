-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 12 generics: generic template contract checking, formal
-- parameter matching (including formal derived/modular/decimal/access types
-- and Ada 95 formal packages), and ASIS-conformant deep AST instantiation.

package A95_Sem.Generics is

   procedure Analyze_Generic_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Generic_Instantiation (S : in out Sem_Context; Inst_Decl : Node_Id);

   -- Complete any generic instantiations whose generic body was not yet analyzed
   -- when the instantiation appeared (RM 12.3 / RM 10.1.3).
   procedure Complete_Pending_Instantiations
     (S        : in out Sem_Context;
      Gen_Spec : Node_Id;
      Gen_Body : Node_Id);

   -- Clear semantic decoration fields on a freshly cloned AST subtree before re-analysis.
   procedure Reset_Cloned_Semantics (Root : Node_Id);

end A95_Sem.Generics;
