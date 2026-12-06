-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Ops is

   function Emit_Builtin_Op
     (Ctx        : Context;
      Op_Id      : TREE;
      Param_List : SEQ_TYPE;
      Res_Type   : TREE) return Expr_Val;

end Cg_Expr_Ops;
