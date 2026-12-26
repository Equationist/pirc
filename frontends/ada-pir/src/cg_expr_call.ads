-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with A83_Vectors;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Call is

   -- Unified post-call check & copy-back representation shared by subprogram and task entry calls
   type Copy_Back_Kind is
     (CBK_Post_Disc_Check,
      CBK_Rec_Rep_Conv,
      CBK_Scalar_Out,
      CBK_Bit_Slice_Out,
      CBK_Packed_Arr_Conv);

   type Copy_Back_Item is record
      Kind           : Copy_Back_Kind := CBK_Scalar_Out;
      Tmp_Ptr        : Unbounded_String;
      Dst_Ptr        : Unbounded_String;
      Dst_Bit_Off    : Unbounded_String;
      Src_T          : TREE := (0, 0, 0);
      Dst_T          : TREE := (0, 0, 0);
      Check_Dst_Disc : Boolean := False;
      Count_I64      : Unbounded_String;
      Tgt            : Scalar_Target;
      Src_Pir        : Unbounded_String;
      Src_Align      : Natural := 4;
      Was_In_Out     : Boolean := False;
      Tmp_Val        : Expr_Val;
   end record;

   package CB_Vecs is new A83_Vectors (Natural, Copy_Back_Item);

   type Call_Marshal_State is record
      Args_Buf   : Unbounded_String;
      First_Arg  : Boolean := True;
      Ret_Buf    : Unbounded_String;
      Pkt_Reg    : Unbounded_String;
      Pkt_Type   : Unbounded_String;
      Pkt_FIdx   : Natural := 0;
      Copy_Backs : CB_Vecs.Vector;
   end record;

   procedure Marshal_Entry_Params
     (Ctx          : Context;
      Entry_Header : TREE;
      Param_L      : SEQ_TYPE;
      Pkt_Reg      : String;
      Pkt_Type     : String;
      MS           : in out Call_Marshal_State);

   procedure Emit_Call_Copy_Backs
     (Ctx : Context;
      MS  : Call_Marshal_State);

   function Emit_Subp_Call
     (Ctx          : Context;
      Call_Node    : TREE;
      Is_Func      : Boolean;
      Target_Type  : TREE := (0, 0, 0);
      Dest_Ret_Buf : String := "";
      Dest_Align   : Natural := 0) return Expr_Val;

end Cg_Expr_Call;
