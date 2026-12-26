-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Stmt; use Cg_Stmt;

package Cg_Stmt_Generics is

   function Find_Gen_Subunit_Body (Ctx : Context; Item : TREE) return TREE;
   function Is_Gen_Subunit_Stub (Ctx : Context; Item : TREE) return Boolean;
   function Is_RTL_Generic (Gen_Id : TREE) return Boolean;
   function Tree_Uses_SS
     (Ctx               : Context;
      Node              : TREE;
      Skip_Self_Managed : Boolean := False) return Boolean;
   procedure Map_Decl_List_Ids (Ctx : Context; Gen_DS : TREE; Inst_DS : TREE);

   procedure Scan_Tree_For_Captures
     (Ctx           : Context;
      Node          : TREE;
      Current_Subp  : Unsigned_32;
      Owner_Map     : Var_Maps.Map;
      Parent_Map    : in out Subp_Maps.Map;
      Captured_Vars : in out Cap_Vecs.Vector;
      Nested_Subps  : in out U32_Vecs.Vector;
      Target_Owner  : Unsigned_32);

   procedure Emit_Generic_Instantiation
     (Ctx        : Context;
      Inst_Decl  : TREE;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean;
      Body_Only  : Boolean := False);

end Cg_Stmt_Generics;
