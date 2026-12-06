-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Stmt; use Cg_Stmt;

package Cg_Stmt_Decls is

   procedure Pre_Register_Subp
     (Ctx            : Context;
      Subp_Id        : TREE;
      Spec_Node      : TREE;
      Parent_Subp    : Unsigned_32;
      Is_Subunit     : Boolean := False;
      Force_Remangle : Boolean := False);

   procedure Pre_Reg_Nested_Items
     (Ctx                  : Context;
      DS                   : TREE;
      Force_Subunit_Extern : Boolean := False;
      Use_Zero_Parent      : Boolean := False);

   procedure Emit_Decl_Items
     (Ctx        : Context;
      Item_S     : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : out Boolean;
      Only_Item  : TREE := CONST_VOID);

end Cg_Stmt_Decls;
