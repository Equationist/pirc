-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 declarations (Chapters 3, 6, 7, 8, 9, 10, 11, 13):
-- types, subtypes, objects, numbers, subprograms, packages, tasks,
-- protected types/objects, entries, renamings, rep clauses, and pragmas.

package A95_Sem.Decls is

   procedure Analyze_Decl_List
     (S          : in out Sem_Context;
      Items      : List_Slice;
      Is_Private : Boolean := False);

   procedure Analyze_Decl
     (S          : in out Sem_Context;
      Decl       : Node_Id;
      Is_Private : Boolean := False);

   procedure Analyze_Package_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Package_Body (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Subp_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Subp_Body (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Type_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Subtype_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Object_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Task_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Task_Body (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Protected_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Protected_Body (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Renaming_Decl (S : in out Sem_Context; Decl : Node_Id);
   procedure Analyze_Rep_Clause (S : in out Sem_Context; Clause : Node_Id);
   procedure Analyze_Pragma (S : in out Sem_Context; Prag : Node_Id);

   -- Check that all incomplete types, private types, and deferred constants in scope are completed
   procedure Check_Completions (S : in out Sem_Context; Items : List_Slice);

   -- RM 6.6(6): Synthesize an implicit "/=" function declaration for an explicit "=" returning Boolean
   procedure Synthesize_Implicit_Neq
     (S              : in out Sem_Context;
      Eq_Decl        : Node_Id;
      Neq_Def_Out    : out Node_Id;
      Allow_Implicit : Boolean := False);
   procedure Synthesize_Implicit_Neq (S : in out Sem_Context; Eq_Decl : Node_Id);

end A95_Sem.Decls;
