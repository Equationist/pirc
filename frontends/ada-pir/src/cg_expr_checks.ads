-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Checks is

   procedure Emit_Check_Fail_If (Ctx : Context; Cond_Reg : String; Tag : String := "");

   function Format_U64_Imm_For_Pir (Val : Unsigned_64) return String;

   procedure Parse_Static_I64 (S : String; Ok : out Boolean; Val : out Integer_64);

   procedure Emit_Always_Raise
     (Ctx    : Context;
      Tag    : String := "";
      Prefix : String := "unr");

   procedure Emit_I64_Bounds_Check
     (Ctx   : Context;
      V64   : String;
      Lo_64 : String;
      Hi_64 : String;
      Tag   : String := "");

   procedure Emit_Float_Bounds_Check
     (Ctx    : Context;
      Val_R  : String;
      Pir_Ty : String;
      Lo_R   : String;
      Hi_R   : String;
      Tag    : String := "");

   procedure Emit_Check_F64_Fits_F32
     (Ctx     : Context;
      F64_Reg : String);

   function Emit_Local_Or_Captured_Ptr
     (Ctx        : Context;
      Owner_Subp : Unsigned_32;
      Local_Reg  : Unbounded_String;
      Cap_Slot   : Natural;
      Prefix     : String := "lcp") return String;

   procedure Try_Load_Saved_Expr
     (Ctx   : Context;
      Node  : TREE;
      Res   : out Expr_Val;
      Found : out Boolean);

   function Load_Saved_Slot
     (Ctx     : Context;
      Ptr_Str : String;
      Pir_Ty  : String;
      Align   : Natural;
      Is_Glob : Boolean) return String;

   procedure Save_Scalar_Slot
     (Ctx         : Context;
      Val_Reg     : String;
      Pir_Ty      : String;
      Align       : Natural;
      Ptr_Out     : out Unbounded_String;
      Is_Glob_Out : out Boolean);

   procedure Try_Lookup_Saved_Range
     (Ctx   : Context;
      T     : TREE;
      SR    : out Saved_Range_Info;
      Found : out Boolean);

   procedure Try_Load_Saved_Range
     (Ctx    : Context;
      T      : TREE;
      Pir_Ty : out Unbounded_String;
      Lo_Reg : out Unbounded_String;
      Hi_Reg : out Unbounded_String;
      Found  : out Boolean);

   procedure Try_Load_Saved_Disc_I64
     (Ctx       : Context;
      Rec_Type  : TREE;
      Disc_Idx  : Positive;
      Disc_Type : TREE;
      Out_Reg   : out Unbounded_String;
      Found     : out Boolean);

   procedure Bind_Record_Discs_For_Component
     (Ctx      : Context;
      Rec_Ptr  : String;
      Rec_Type : TREE;
      Scope    : in out Temp_Var_Scope);

   procedure Save_Obj_Per_Var_Constraints
     (Ctx        : Context;
      Obj_Id     : TREE;
      Obj_Type   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean);

   function Is_Named_Subtype_Node (Ctx : Context; TS : TREE) return Boolean;

   procedure Exclude_Type_Constraints
     (Ctx       : Context;
      T         : TREE;
      Anon_Only : Boolean := False);

   procedure Propagate_Saved_Constraints
     (Ctx      : Context;
      Dst_T    : TREE;
      Src_T    : TREE;
      Did_Copy : in out Boolean);

   procedure Export_Inherited_Type_Constraints
     (Ctx    : Context;
      Dst_Id : TREE;
      Dst_T  : TREE);

   procedure Push_Var_Saved_Overlay
     (Ctx      : Context;
      Obj_Node : TREE;
      Obj_Type : TREE;
      Ov       : out Var_Saved_Overlay);

   procedure Pop_Var_Saved_Overlay
     (Ctx : Context;
      Ov  : Var_Saved_Overlay);

   procedure Emit_Range_Check
     (Ctx         : Context;
      Val_Reg     : String;
      Val_Pir_Ty  : String;
      Sub_Type    : TREE;
      Tag         : String := "";
      Force_Check : Boolean := False;
      Has_Known   : Boolean := False;
      Known_Lo    : Integer_64 := 0;
      Known_Hi    : Integer_64 := 0);

   procedure Emit_Exact_Bounds_Check
     (Ctx    : Context;
      F1, L1 : Str_Array_4;
      F2, L2 : Str_Array_4;
      NDims  : Natural);

   procedure Emit_Non_Null_Index_Check
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String;
      Idx_Type : TREE);

   procedure Emit_Null_Check (Ctx : Context; Ptr_Reg : String);

   function Expr_Has_Unbound_Discr (Ctx : Context; Node : TREE; Depth : Natural := 0) return Boolean;

   procedure Emit_Discriminant_Check
     (Ctx        : Context;
      Rec_Ptr    : String;
      Target_Rec : TREE;
      Is_Access  : Boolean := False;
      Tag        : String := "");

   function Emit_Record_Disc_Matches
     (Ctx       : Context;
      Rec_Ptr   : String;
      Con_Rec_T : TREE) return Unbounded_String;

   procedure Emit_Subtypes_Match_Check
     (Ctx         : Context;
      Src_T       : TREE;
      Dst_T       : TREE;
      Depth       : Natural := 0;
      For_Generic : Boolean := False);

   procedure Emit_Type_Elab_Checks
     (Ctx                 : Context;
      T                   : TREE;
      Depth               : Natural := 0;
      Save_Allowed        : Boolean := True;
      Mark_Type           : TREE := CONST_VOID;
      Has_Real_Constraint : Boolean := False);

   function Emit_Actual_Constrained (Ctx : Context; Act : TREE) return String;

end Cg_Expr_Checks;
