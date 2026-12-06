-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Stmt; use Cg_Stmt;

package Cg_Stmt_Subps is

   procedure Emit_Subprogram_Body
     (Ctx              : Context;
      Body_Node        : TREE;
      Override_Id      : TREE := CONST_VOID;
      Override_Spec    : TREE := CONST_VOID;
      Is_Exported      : Boolean := False;
      Is_Subunit       : Boolean := False;
      Extern_Elab_Flag : String := "");

   procedure Emit_Task_Body
     (Ctx       : Context;
      Body_Node : TREE);

   procedure Emit_Compilation
     (Ctx       : Context;
      Comp_Node : TREE;
      Only_CU   : Natural := 0);

end Cg_Stmt_Subps;
