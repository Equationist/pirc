-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

private package Cg_Expr.Attr is

   function Resolve_Attr_Prefix_Type (Ctx : in out Context; Pfx : TREE) return TREE;

   function Emit_Discrete_Attr_Op
     (Ctx      : in out Context;
      AName    : String;
      Pfx_T    : TREE;
      Res_Type : TREE;
      Arg_N    : TREE) return Expr_Val;

   procedure Ensure_Enum_Tables_Pkg
     (Ctx       : in out Context;
      Base_Enum : TREE;
      Ptrs_Sym  : out Unbounded_String;
      Count     : out Natural);

   function Emit_Attribute
     (Ctx         : in out Context;
      Node        : TREE;
      Target_Type : TREE) return Expr_Val;

end Cg_Expr.Attr;
