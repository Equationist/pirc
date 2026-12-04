-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Call is

   function Emit_Subp_Call
     (Ctx       : Context;
      Call_Node : TREE;
      Is_Func   : Boolean) return Expr_Val;

end Cg_Expr_Call;
