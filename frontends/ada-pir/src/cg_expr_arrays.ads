-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;
with Cg_Expr; use Cg_Expr;

package Cg_Expr_Arrays is

   function Is_Named_No_Others_Agg (AN : TREE; Rem_D : Natural) return Boolean;

   procedure Scan_Agg_Dim_Others
     (Agg_Node        : TREE;
      ND              : Natural;
      Dim_Has_Others  : out Bool_Array_4;
      All_Dims_Others : out Boolean);

   procedure Try_Static_Agg_Size
     (Ctx           : Context;
      Agg_Node      : TREE;
      Tgt_TI        : Type_Info;
      ND            : Natural;
      Elem_Sz       : Natural;
      Is_Bit_Packed : Boolean;
      Others_Dims   : Bool_Array_4;
      Tot_Elems     : out Integer_64;
      Byte_Size     : out Natural;
      Is_Static     : out Boolean);

   function Is_Access_To_Uncon_Array (Ctx : Context; T : TREE) return Boolean;

   function Is_Slice_Renaming_Expr
     (Ctx   : Context;
      Ren_E : TREE;
      ATy   : TREE) return Boolean;

   procedure Get_Array_Dim_Bounds
     (Ctx       : Context;
      Arr       : Expr_Val;
      Dim       : Natural;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String);

   function Resolve_Array_View (Ctx : Context; V : Expr_Val) return Array_View;

   procedure Emit_Discrete_Range
     (Ctx      : Context;
      Rng_Node : TREE;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String);

   procedure Emit_Index_Bounds
     (Ctx      : Context;
      Idx_Type : TREE;
      First_R  : out Unbounded_String;
      Last_R   : out Unbounded_String);

   function Emit_Dim_Len_I64
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String) return String;

   function Emit_Dim_Len_Iptr
     (Ctx            : Context;
      First_64       : String;
      Last_64        : String;
      Bounds_Fit_I32 : Boolean := False) return String;

   function Emit_Dim_Len_Checked_I64
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String;
      Exc_Tag  : String := "";
      No_Ovf   : Boolean := False) return String;

   function Emit_Range_End_Checked_I64
     (Ctx        : Context;
      Lo_64      : String;
      Count      : Integer_64;
      Hi_64      : String;
      Base_Idx_T : TREE) return String;

   procedure Emit_Agg_Pass1_Bounds
     (Ctx         : Context;
      Agg_Node    : TREE;
      Tgt_TI      : Type_Info;
      Base_TI     : Type_Info;
      ND          : Natural;
      Firsts      : out Str_Array_4;
      Lasts       : out Str_Array_4;
      Rng_Keys    : in out U32_Vecs.Vector;
      Exp_Keys    : in out U32_Vecs.Vector;
      Others_Dims : Bool_Array_4 := (others => False));

   procedure Release_Agg_Pass1_Cache
     (Ctx      : Context;
      Rng_Keys : U32_Vecs.Vector;
      Exp_Keys : U32_Vecs.Vector);

   procedure Emit_Array_Byte_Size_I64
     (Ctx           : Context;
      Firsts        : Str_Array_4;
      Lasts         : Str_Array_4;
      NDims         : Natural;
      Elem_Sz       : Natural;
      Tot_Elems     : out Unbounded_String;
      Tot_Bytes     : out Unbounded_String;
      Is_Bit_Packed : Boolean := False;
      Idx_Fits_I32  : Boolean := False);

   procedure Static_Array_Total_Elems
     (TI        : Type_Info;
      Total     : out Integer_64;
      Valid     : out Boolean;
      Start_Dim : Positive := 1);

   function Emit_Bit_Load
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1) return String;

   function Emit_Bit_Load_Typed
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Dst_Pir       : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1) return String;

   procedure Emit_Bit_Store
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Val_I8        : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1);

   procedure Emit_Bit_Store_Typed
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Val_Reg       : String;
      Val_Pir       : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1);

   function Emit_Bit_Load_At
     (Ctx     : Context;
      Val     : Expr_Val;
      Idx_I64 : String;
      Dst_Pir : String := "i8") return String;

   function Emit_Packed_Byte_Size
     (Ctx            : Context;
      Total_Bits_I64 : String) return String;

   procedure Emit_Packed_Tail_Mask
     (Ctx            : Context;
      Base_Ptr       : String;
      Total_Bits_I64 : String);

   procedure Emit_Packed_Bit_Copy
     (Ctx         : Context;
      Dst_Ptr     : String;
      Dst_Bit_Off : String;
      Src_Ptr     : String;
      Src_Bit_Off : String;
      Count_I64   : String;
      May_Alias   : Boolean := True);

   function Emit_Materialize_Bit_Slice
     (Ctx : Context;
      Src : Expr_Val) return Expr_Val;

   procedure Emit_Array_Length_Check
     (Ctx   : Context;
      LHS   : Expr_Val;
      RHS   : Expr_Val;
      NDims : Natural);

   procedure Emit_Constrained_Array_Check
     (Ctx          : Context;
      Tgt_Type     : TREE;
      Tgt_TI       : Type_Info;
      Src_Val      : Expr_Val;
      Exact_Bounds : Boolean := False;
      Dst_Firsts   : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts    : Str_Array_4 := (others => Null_Unbounded_String));

   procedure Emit_Store_Arr_Desc
     (Ctx      : Context;
      Desc_Ptr : String;
      Data_Ptr : String;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      ND       : Natural;
      Desc_Ty  : String := "@__ada_arr_desc";
      Align    : Natural := 8;
      Bit_Off  : String := "");

   procedure Emit_Unpack_Arr_Desc
     (Ctx          : Context;
      Desc_Ptr     : String;
      Des_T        : TREE;
      Out_Val      : out Expr_Val;
      Desc_Ty      : String := "@__ada_arr_desc";
      Align        : Natural := 8;
      Load_Bit_Off : Boolean := False);

   function Is_Bit_Elem_Renaming_Expr
     (Ctx   : Context;
      Ren_E : TREE;
      ATy   : TREE) return Boolean;

end Cg_Expr_Arrays;
