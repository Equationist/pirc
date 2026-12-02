-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Top-level compilation unit, subprogram, package, block, control flow,
-- and exception handler PIR code generation.

with Asis;
with A95_Ids; use A95_Ids;
with A95_CG_State; use A95_CG_State;

package A95_CG_Stmt is

   procedure Emit_Unit (Ctx : in out Context; U : Unit_Id);
   procedure Emit_Stmt_List (Ctx : in out Context; Stmts : List_Slice);
   procedure Emit_Stmt (Ctx : in out Context; Stmt : Node_Id);
   procedure Emit_Exception_Handlers
     (Ctx       : in out Context;
      Handlers  : List_Slice;
      Hdl_Label : String;
      After_Lbl : String);

   procedure Emit_Subprogram_Body
     (Ctx         : in out Context;
      Body_Node   : Node_Id;
      Is_Exported : Boolean := False);

   procedure Emit_Block_Body
     (Ctx       : in out Context;
      Decls     : List_Slice;
      Stmts     : List_Slice;
      Handlers  : List_Slice;
      Is_Subp   : Boolean := False);

   procedure Emit_Copy_Outs (Ctx : in out Context);

private

   function Is_Out_Or_InOut (M : Asis.Mode_Kinds) return Boolean;
   function Param_Ada_Type (Param_Spec : Node_Id; Def_Name : Node_Id) return Node_Id;
   function Decl_List_Has_Nested_Capturers (Decls : List_Slice) return Boolean;
   function Stmts_Have_Nested_Capturers (Stmts : List_Slice) return Boolean;
   function Handlers_Have_Nested_Capturers (Handlers : List_Slice) return Boolean;

end A95_CG_Stmt;
