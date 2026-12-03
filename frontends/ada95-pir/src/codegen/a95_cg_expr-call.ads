-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Subprogram calls: direct, nested static-link, dispatching (tagged vtable),
-- indirect (access-to-subprogram), protected subprogram/entry calls,
-- task entry calls, C-ABI Import/Export, and predefined RTL intrinsics.

with Asis.Store;

package A95_CG_Expr.Call is

   function Emit_Subp_Call
     (Ctx       : in out Context;
      Call_Node : Node_Id;
      Is_Func   : Boolean) return Expr_Val;

   -- Generate or retrieve a uniform fat-pointer wrapper thunk for P'Access
   function Ensure_Subp_Thunk (Ctx : in out Context; Subp_Decl : Node_Id) return String;

   -- Peel outer parentheses and A_Type_Conversion nodes from an out / in out actual,
   -- recording each intermediate conversion target type from outermost to innermost.
   procedure Peel_View_Conversions
     (Act_E      : Node_Id;
      Inner_E    : out Node_Id;
      Conv_Types : out Asis.Store.Node_Vecs.Vector);

   function Emit_Load_Scalar_From_LValue
     (Ctx : in out Context;
      LV  : Expr_Val;
      LTI : Type_Info) return String;

   procedure Emit_Store_Scalar_To_LValue
     (Ctx           : in out Context;
      Dst_Addr      : String;
      Dst_Pir       : String;
      Dst_Aln       : Natural;
      Val_Reg       : String;
      Is_Bitfield   : Boolean;
      Bit_Off       : Natural;
      Bit_Size      : Natural;
      Span_Bytes    : Natural;
      Is_Bit_Packed : Boolean;
      Bit_Idx_Reg   : String);

end A95_CG_Expr.Call;
