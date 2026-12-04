-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Records, discriminants, variants, tagged types, extension aggregates,
-- class-wide objects, controlled Initialize/Adjust/Finalize hooks, and allocators.

package A95_CG_Expr.Composite is

   function Emit_Selected_Component (Ctx : Context; Node : Node_Id; As_LValue : Boolean := False) return Expr_Val;
   function Emit_Record_Aggregate (Ctx : Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;
   function Emit_Extension_Aggregate (Ctx : Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;
   function Emit_Allocator (Ctx : Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;

   procedure Emit_Default_Init
     (Ctx            : Context;
      Dst_Ptr        : String;
      Dst_Type       : Node_Id;
      Activate_Tasks : Boolean := False;
      Skip_Fin_Reg   : Boolean := False);

   procedure Emit_Copy_Composite
     (Ctx             : Context;
      Dst_Ptr         : String;
      Src             : Expr_Val;
      Dst_Type        : Node_Id;
      Is_Assign       : Boolean := False;
      Register_Fin    : Boolean := True;
      Dst_Constrained : Boolean := False);

   -- Controlled type lifecycle hooks (RM 7.6)
   procedure Emit_Controlled_Init
     (Ctx           : Context;
      Obj_Ptr       : String;
      Obj_Type      : Node_Id;
      Register_Fin  : Boolean := False;
      Register_Deep : Boolean := False);
   procedure Emit_Controlled_Adjust (Ctx : Context; Obj_Ptr : String; Obj_Type : Node_Id);
   procedure Emit_Deep_Adjust
     (Ctx          : Context;
      Obj_Ptr      : String;
      Obj_Type     : Node_Id;
      Register_Fin : Boolean := False);
   procedure Emit_Register_Finalizer (Ctx : Context; Obj_Ptr : String; Obj_Type : Node_Id);
   procedure Emit_Deep_Finalize (Ctx : Context; Obj_Ptr : String; Obj_Type : Node_Id);
   procedure Emit_Pending_Ctrl_Thunks (Ctx : Context);

   -- Bitfield load/store helpers (RM 13.5.1)
   function Emit_Load_Bitfield
     (Ctx       : Context;
      F_Ptr     : String;
      FE        : Field_Entry;
      Comp_TI   : Type_Info;
      Comp_Type : Node_Id := Nil_Node_Id) return String;

   procedure Emit_Store_Bitfield
     (Ctx        : Context;
      Base_Ptr   : String;
      Val_Reg    : String;
      Val_Pir    : String;
      Span_Bytes : Natural;
      Bit_Off    : Natural;
      Bit_Size   : Natural);

   -- Record equality (structural or user-defined)
   function Emit_Record_Equal (Ctx : Context; P1, P2 : String; Rec_Type : Node_Id) return String;

   -- RM 7.6(17.1) / AI-83: True when Expr is a pure aggregate whose controlled parts are aggregates
   function Is_Pure_Aggregate_Expr (Ctx : Context; Expr : Node_Id) return Boolean;

end A95_CG_Expr.Composite;
