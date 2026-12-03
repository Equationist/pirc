-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Array expressions, slices, indexing, concatenation, aggregates,
-- length/bounds checks, and sliding copies.

package A95_CG_Expr.Arrays is

   type Bool_Array is array (1 .. Max_Array_Dims) of Boolean;

   function Is_Unsigned_64_Idx (Ctx : in out Context; Idx_T : Node_Id) return Boolean;
   function Is_Dim_Unsigned_64 (Ctx : in out Context; Arr_Type : Node_Id; Dim : Positive) return Boolean;
   function Arr_Dim_Unsigned_Flags (Ctx : in out Context; Arr_Type : Node_Id) return Bool_Array;

   procedure Get_Array_Dim_Bounds
     (Ctx       : in out Context;
      Arr       : Expr_Val;
      Dim       : Positive;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String);

   function Emit_Dim_Len_I64
     (Ctx            : in out Context;
      First_64       : String;
      Last_64        : String;
      Is_Unsigned_64 : Boolean := False) return String;

   function Emit_Dim_Len_Checked_I64
     (Ctx            : in out Context;
      First_64       : String;
      Last_64        : String;
      Exc_Tag        : String := "";
      Is_Unsigned_64 : Boolean := False) return String;

   function Emit_Packed_Byte_Size (Ctx : in out Context; Total_Bits_I64 : String) return String;

   procedure Emit_Array_Byte_Size
     (Ctx            : in out Context;
      Firsts         : Str_Array;
      Lasts          : Str_Array;
      NDims          : Natural;
      Elem_Sz        : Natural;
      Tot_Elems      : out Unbounded_String;
      Tot_Bytes      : out Unbounded_String;
      Is_Unsigned_64 : Bool_Array := (others => False);
      Is_Bit_Packed  : Boolean := False);

   function Emit_Indexed_Component (Ctx : in out Context; Node : Node_Id; As_LValue : Boolean := False) return Expr_Val;
   function Emit_Slice (Ctx : in out Context; Node : Node_Id) return Expr_Val;
   function Emit_String_Literal (Ctx : in out Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;
   function Emit_Array_Aggregate (Ctx : in out Context; Node : Node_Id; Target_Type : Node_Id) return Expr_Val;
   function Emit_Array_Concat (Ctx : in out Context; Left, Right : Node_Id; Res_Type : Node_Id) return Expr_Val;
   function Emit_Array_Compare (Ctx : in out Context; Op : String; Left, Right : Node_Id) return Expr_Val;
   function Emit_Array_Logical (Ctx : in out Context; Op : String; Left, Right : Node_Id; Res_Type : Node_Id) return Expr_Val;

   procedure Emit_Array_Length_Check (Ctx : in out Context; LHS, RHS : Expr_Val; NDims : Natural);
   procedure Emit_Store_Arr_Desc (Ctx : in out Context; Desc_Ptr, Data_Ptr : String; Firsts, Lasts : Str_Array; ND : Natural);
   procedure Emit_Unpack_Arr_Desc (Ctx : in out Context; Desc_Ptr : String; Des_T : Node_Id; Out_Val : out Expr_Val);

end A95_CG_Expr.Arrays;
