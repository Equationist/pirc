-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Attr is

   function Resolve_Attr_Prefix_Type (Ctx : Context; Pfx : TREE) return TREE;

   function Emit_Discrete_Attr_Op
     (Ctx      : Context;
      AName    : String;
      Pfx_T    : TREE;
      Res_Type : TREE;
      Arg_N    : TREE) return Expr_Val;

   procedure Ensure_Enum_Tables_Pkg
     (Ctx       : Context;
      Base_Enum : TREE;
      Ptrs_Sym  : out Unbounded_String;
      Count     : out Natural);

   function Emit_Attribute
     (Ctx         : Context;
      Node        : TREE;
      Target_Type : TREE) return Expr_Val;

end Cg_Expr_Attr;
