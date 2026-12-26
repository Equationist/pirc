-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Composite is

   procedure Emit_Copy_Composite
     (Ctx         : Context;
      Dst_Ptr     : String;
      Src         : Expr_Val;
      Dst_Type    : TREE;
      Max_Align   : Natural := 8;
      Dst_Bit_Off : String := "";
      No_Alias    : Boolean := False);

   procedure Emit_Init_Composite
     (Ctx          : Context;
      Dst_Ptr      : String;
      Dst_Type     : TREE;
      Init_Node    : TREE;
      Dst_Firsts   : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts    : Str_Array_4 := (others => Null_Unbounded_String);
      Exact_Bounds : Boolean := False;
      Max_Align    : Natural := 8;
      No_Alias     : Boolean := False);

   procedure Emit_Default_Init
     (Ctx                 : Context;
      Dst_Ptr             : String;
      Dst_Type            : TREE;
      Activate_Tasks      : Boolean := False;
      Max_Align           : Natural := 8;
      Allow_Stack_Dyn_Arr : Boolean := False);

   -- Single-block heap allocation for `new Disc_Rec(Discs)` with top-level dynamic constrained array fields
   procedure Try_Emit_Single_Block_Rec_Alloc
     (Ctx     : Context;
      Alloc_T : TREE;
      Out_Ptr : out Unbounded_String;
      Handled : out Boolean);

   function Find_Enum_Rep_Type (Ctx : Context; T : TREE) return TREE;
   function Enum_Rep_Has_Negative (BT : TREE) return Boolean;
   function Emit_Enum_Pos_To_Rep_I64
     (Ctx    : Context;
      BT     : TREE;
      Val_R  : String;
      Pir_Ty : String) return String;
   function Emit_Enum_Rep_I64_To_Pos
     (Ctx     : Context;
      BT      : TREE;
      Rep_I64 : String) return String;

   procedure Emit_Variant_Check_For_Field
     (Ctx       : Context;
      Rec_Ptr   : String;
      Rec_T     : TREE;
      Field_Def : TREE;
      Use_CK    : Unsigned_32);

   function Emit_Bitfield_Load
     (Ctx       : Context;
      Rec_Ptr   : String;
      FE        : Field_Entry;
      Comp_Type : TREE) return String;

   procedure Emit_Bitfield_Store
     (Ctx          : Context;
      Rec_Ptr      : String;
      FE           : Field_Entry;
      Val_Reg      : String;
      Val_Pir_Type : String;
      Comp_Type    : TREE);

   function Emit_Field_Addr
     (Ctx     : Context;
      Rec_Ptr : String;
      Rec_Pir : String;
      FE      : Field_Entry;
      Prefix  : String := "fp") return String;

   function Emit_Load_Field_Scalar
     (Ctx       : Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Prefix    : String := "fv";
      Max_Align : Natural := 8) return String;

   function Emit_Load_Field_I64
     (Ctx       : Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Max_Align : Natural := 8) return String;

   function Type_Has_Dyn_Arr
     (Ctx   : Context;
      T     : TREE;
      Depth : Natural := 0) return Boolean;

   procedure Emit_Deep_Copy_Elem_At
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8);

   -- Deep value serialization/deserialization for Sequential_IO & Direct_IO on records/arrays
   -- containing discriminant-dependent dynamic array components (LRM 14.2.2, 14.2.4).
   procedure Emit_Bio_Seq_Deep_Dyn_Arrays
     (Ctx       : Context;
      File_Ptr  : String;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Is_Write  : Boolean;
      Max_Align : Natural := 8);

   procedure Compute_Bio_Flat_Max_Extra
     (Ctx           : Context;
      Elem_Type     : TREE;
      Max_Extra     : out Integer_64;
      Is_Static_Max : out Boolean;
      Is_Unbounded  : out Boolean);

   procedure Emit_Bio_Flat_Dyn_Size
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Acc_Ptr   : String;
      Max_Align : Natural := 8);

   procedure Emit_Bio_Flat_Dyn_Transfer
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Flat_Buf  : String;
      Off_Ptr   : String;
      Is_Pack   : Boolean;
      Max_Align : Natural := 8);

   procedure Emit_Variant_Choice_Match
     (Ctx       : Context;
      DV64      : String;
      Disc_Type : TREE;
      Choice_S  : TREE;
      Is_Others : out Boolean;
      Cond_Reg  : out Unbounded_String);

   procedure Emit_Record_Rep_Copy_Into
     (Ctx        : Context;
      Dst_Ptr    : String;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Max_Align  : Natural := 8);

end Cg_Expr_Composite;
