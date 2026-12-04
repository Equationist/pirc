-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Array expressions, slices, indexing, concatenation, aggregates,
-- length/bounds checks, and sliding copies.

package A95_CG_Expr.Arrays is

   type Bool_Array is array (1 .. Max_Array_Dims) of Boolean;

   function Is_Unsigned_64_Idx (Ctx : Context; Idx_T : Node_Id) return Boolean;
   function Is_Dim_Unsigned_64 (Ctx : Context; Arr_Type : Node_Id; Dim : Positive) return Boolean;
   function Arr_Dim_Unsigned_Flags (Ctx : Context; Arr_Type : Node_Id) return Bool_Array;

   procedure Get_Array_Dim_Bounds
     (Ctx       : Context;
      Arr       : Expr_Val;
      Dim       : Positive;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String);

   function Emit_Dim_Len_I64
     (Ctx            : Context;
      First_64       : String;
      Last_64        : String;
      Is_Unsigned_64 : Boolean := False) return String;

   function Emit_Dim_Len_Checked_I64
     (Ctx            : Context;
      First_64       : String;
      Last_64        : String;
      Exc_Tag        : String := "";
      Is_Unsigned_64 : Boolean := False) return String;

   function Emit_Packed_Byte_Size (Ctx : Context; Total_Bits_I64 : String) return String;

   procedure Emit_Array_Byte_Size
     (Ctx            : Context;
      Firsts         : Str_Array;
      Lasts          : Str_Array;
      NDims          : Natural;
      Elem_Sz        : Natural;
      Tot_Elems      : out Unbounded_String;
      Tot_Bytes      : out Unbounded_String;
      Is_Unsigned_64 : Bool_Array := (others => False);
      Is_Bit_Packed  : Boolean := False);

   function Emit_Indexed_Component (Ctx : Context; Node : Node_Id; As_LValue : Boolean := False) return Expr_Val;
   function Emit_Slice (Ctx : Context; Node : Node_Id) return Expr_Val;
   function Emit_String_Literal (Ctx : Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;
   function Emit_Array_Aggregate (Ctx : Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;
   function Emit_Array_Concat (Ctx : Context; Left, Right : Node_Id; Res_Type : Node_Id) return Expr_Val;
   function Emit_Array_Compare (Ctx : Context; Op : String; Left, Right : Node_Id) return Expr_Val;
   function Emit_Array_Logical (Ctx : Context; Op : String; Left, Right : Node_Id; Res_Type : Node_Id) return Expr_Val;

   procedure Emit_Array_Length_Check (Ctx : Context; LHS, RHS : Expr_Val; NDims : Natural);
   procedure Emit_Store_Arr_Desc (Ctx : Context; Desc_Ptr, Data_Ptr : String; Firsts, Lasts : Str_Array; ND : Natural);
   procedure Emit_Unpack_Arr_Desc (Ctx : Context; Desc_Ptr : String; Des_T : Node_Id; Out_Val : out Expr_Val);

end A95_CG_Expr.Arrays;
