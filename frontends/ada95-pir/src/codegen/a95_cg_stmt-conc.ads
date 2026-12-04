-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 9 concurrency code generation: tasks, task bodies,
-- protected types/objects, protected operations, barriers, entries,
-- accept, select (selective accept, timed, conditional, async then-abort),
-- requeue (with/without abort), delay/delay until, and abort.

package A95_CG_Stmt.Conc is

   procedure Register_Task_Spec (Ctx : Context; Decl : Node_Id; Parent_Sub : Node_Id);
   procedure Emit_Task_Body (Ctx : Context; Body_Node : Node_Id);
   function Emit_Create_Task (Ctx : Context; Task_Type : Node_Id; Activate_Now : Boolean := False) return String;

   procedure Register_Protected_Spec (Ctx : Context; Decl : Node_Id);
   procedure Emit_Protected_Body (Ctx : Context; Body_Node : Node_Id);
   procedure Emit_Init_Protected (Ctx : Context; Obj_Ptr : String; Prot_Type : Node_Id);

   procedure Emit_Accept_Stmt (Ctx : Context; Stmt : Node_Id);
   procedure Emit_Select_Stmt (Ctx : Context; Stmt : Node_Id);
   procedure Emit_Requeue_Stmt (Ctx : Context; Stmt : Node_Id);
   procedure Emit_Delay_Stmt (Ctx : Context; Stmt : Node_Id);
   procedure Emit_Abort_Stmt (Ctx : Context; Stmt : Node_Id);
   procedure Emit_Entry_Call_Stmt (Ctx : Context; Stmt : Node_Id);

end A95_CG_Stmt.Conc;
