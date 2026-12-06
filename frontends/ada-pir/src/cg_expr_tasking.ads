-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Tasking is

   function Emit_Create_Task_Handle
     (Ctx          : Context;
      Task_Spec    : TREE;
      Activate_Now : Boolean := False) return String;

   function Emit_Entry_Index_Reg
     (Ctx     : Context;
      EI      : Entry_Info;
      Fam_Exp : TREE) return String;

   function Emit_Duration_Ns
     (Ctx     : Context;
      Dur_Exp : TREE) return String;

end Cg_Expr_Tasking;
