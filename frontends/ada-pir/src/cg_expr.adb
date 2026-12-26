-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Alloc;
with Cg_Expr_Arrays;
with Cg_Expr_Attr; use Cg_Expr_Attr;
with Cg_Expr_Call;
with Cg_Expr_Checks;
with Cg_Expr_Composite;
with Cg_Expr_Scalar;
with Cg_Expr_Tasking;

package body Cg_Expr is

   -- Public API delegations to cohesive child packages (Ada 83 wrapper bodies)
   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural is
   begin
      return Cg_Expr_Scalar.Int_Bits_Of_Pir (Pir_Ty);
   end Int_Bits_Of_Pir;

   function Emit_Int_Const (Ctx : Context; Val : Integer_64; Pir_Ty : String; Prefix : String := "c") return String is
   begin
      return Cg_Expr_Scalar.Emit_Int_Const (Ctx, Val, Pir_Ty, Prefix);
   end Emit_Int_Const;

   function Emit_Float_Const_Safe (Ctx : Context; FV : IEEE_Float_64; Pir_Ty : String; Reg_Pfx : String;
      Raise_On_Overflow : Boolean := True) return String is
   begin
      return Cg_Expr_Scalar.Emit_Float_Const_Safe (Ctx, FV, Pir_Ty, Reg_Pfx, Raise_On_Overflow);
   end Emit_Float_Const_Safe;

   function Emit_Widen_To_I64 (Ctx : Context; Val_Reg : String; Pir_Ty : String; Ada_Type : TREE) return String is
   begin
      return Cg_Expr_Scalar.Emit_Widen_To_I64 (Ctx, Val_Reg, Pir_Ty, Ada_Type);
   end Emit_Widen_To_I64;

   function Emit_Int_Convert (Ctx : Context; Val_Reg : String; From_Ty : String; To_Ty : String;
      Is_Unsigned : Boolean := False) return String is
   begin
      return Cg_Expr_Scalar.Emit_Int_Convert (Ctx, Val_Reg, From_Ty, To_Ty, Is_Unsigned);
   end Emit_Int_Convert;

   function Emit_Scalar_Coerce (Ctx : Context; Val_Reg : String; From_Ty : String; To_Ty : String;
      Is_Unsigned : Boolean := False) return String is
   begin
      return Cg_Expr_Scalar.Emit_Scalar_Coerce (Ctx, Val_Reg, From_Ty, To_Ty, Is_Unsigned);
   end Emit_Scalar_Coerce;

   function Is_Bitfield (FE : Field_Entry) return Boolean is
   begin
      return Cg_Expr_Scalar.Is_Bitfield (FE);
   end Is_Bitfield;

   function Uses_Bitfield_Access (Ctx : Context; FE : Field_Entry; Comp_Type : TREE) return Boolean is
   begin
      return Cg_Expr_Scalar.Uses_Bitfield_Access (Ctx, FE, Comp_Type);
   end Uses_Bitfield_Access;

   function Lookup_Record_Field_Key (Ctx : Context; Rec_T : TREE; Def : TREE) return Unsigned_32 is
   begin
      return Cg_Expr_Scalar.Lookup_Record_Field_Key (Ctx, Rec_T, Def);
   end Lookup_Record_Field_Key;

   function Is_Non_Component_Object_Name (Ctx : Context; Node : TREE) return Boolean is
   begin
      return Cg_Expr_Scalar.Is_Non_Component_Object_Name (Ctx, Node);
   end Is_Non_Component_Object_Name;

   procedure Try_Resolve_Bitfield_Target (Ctx : Context; Node : TREE; Found : out Boolean;
      Rec_Ptr : out Unbounded_String; FE : out Field_Entry; Comp_T : out TREE; Base_Var_Def : out TREE;
      Rec_Type : out TREE) is
   begin
      Cg_Expr_Scalar.Try_Resolve_Bitfield_Target (Ctx, Node, Found, Rec_Ptr, FE, Comp_T, Base_Var_Def, Rec_Type);
   end Try_Resolve_Bitfield_Target;

   function Resolve_Scalar_Target (Ctx : Context; Act_N : TREE) return Scalar_Target is
   begin
      return Cg_Expr_Scalar.Resolve_Scalar_Target (Ctx, Act_N);
   end Resolve_Scalar_Target;

   function Emit_Load_Scalar_Target (Ctx : Context; Tgt : Scalar_Target; Dst_T : TREE := CONST_VOID;
      Dst_Pir : String := ""; Src_Exp : TREE := CONST_VOID) return String is
   begin
      return Cg_Expr_Scalar.Emit_Load_Scalar_Target (Ctx, Tgt, Dst_T, Dst_Pir, Src_Exp);
   end Emit_Load_Scalar_Target;

   procedure Emit_Store_Scalar_Target (Ctx : Context; Tgt : Scalar_Target; Val_Reg : String;
      Val_Pir : String; Val_T : TREE; Val_Exp : TREE := CONST_VOID;
      Trust_Src_Range : Boolean := False) is
   begin
      Cg_Expr_Scalar.Emit_Store_Scalar_Target (Ctx, Tgt, Val_Reg, Val_Pir, Val_T, Val_Exp, Trust_Src_Range);
   end Emit_Store_Scalar_Target;

   function Emit_Mem_Encode_Scalar (Ctx : Context; Val_Reg : String; Val_Pir : String; Ada_T : TREE) return String is
   begin
      return Cg_Expr_Scalar.Emit_Mem_Encode_Scalar (Ctx, Val_Reg, Val_Pir, Ada_T);
   end Emit_Mem_Encode_Scalar;

   function Emit_Mem_Decode_Scalar (Ctx : Context; Raw_Reg : String; Raw_Pir : String; Ada_T : TREE) return String is
   begin
      return Cg_Expr_Scalar.Emit_Mem_Decode_Scalar (Ctx, Raw_Reg, Raw_Pir, Ada_T);
   end Emit_Mem_Decode_Scalar;

   function Emit_Typed_Scalar_Convert (Ctx : Context; Val_Reg : String; Src_Type : TREE; Src_Pir : String;
      Dst_Type : TREE; Dst_Pir : String; Check_Range : Boolean := False;
      Src_Exp : TREE := CONST_VOID) return String is
   begin
      return Cg_Expr_Scalar.Emit_Typed_Scalar_Convert
        (Ctx, Val_Reg, Src_Type, Src_Pir, Dst_Type, Dst_Pir, Check_Range, Src_Exp);
   end Emit_Typed_Scalar_Convert;

   function Is_Named_No_Others_Agg (AN : TREE; Rem_D : Natural) return Boolean is
   begin
      return Cg_Expr_Arrays.Is_Named_No_Others_Agg (AN, Rem_D);
   end Is_Named_No_Others_Agg;

   function Resolve_Array_View (Ctx : Context; V : Expr_Val) return Array_View is
   begin
      return Cg_Expr_Arrays.Resolve_Array_View (Ctx, V);
   end Resolve_Array_View;

   procedure Emit_Store_Arr_Desc (Ctx : Context; Desc_Ptr : String; Data_Ptr : String; Firsts : Str_Array_4;
      Lasts : Str_Array_4; ND : Natural; Desc_Ty : String := "@__ada_arr_desc"; Align : Natural := 8;
      Bit_Off : String := "") is
   begin
      Cg_Expr_Arrays.Emit_Store_Arr_Desc (Ctx, Desc_Ptr, Data_Ptr, Firsts, Lasts, ND, Desc_Ty, Align, Bit_Off);
   end Emit_Store_Arr_Desc;

   procedure Emit_Unpack_Arr_Desc (Ctx : Context; Desc_Ptr : String; Des_T : TREE; Out_Val : out Expr_Val;
      Desc_Ty : String := "@__ada_arr_desc"; Align : Natural := 8; Load_Bit_Off : Boolean := False) is
   begin
      Cg_Expr_Arrays.Emit_Unpack_Arr_Desc (Ctx, Desc_Ptr, Des_T, Out_Val, Desc_Ty, Align, Load_Bit_Off);
   end Emit_Unpack_Arr_Desc;

   procedure Get_Array_Dim_Bounds (Ctx : Context; Arr : Expr_Val; Dim : Natural;
      First_Reg : out Unbounded_String; Last_Reg : out Unbounded_String) is
   begin
      Cg_Expr_Arrays.Get_Array_Dim_Bounds (Ctx, Arr, Dim, First_Reg, Last_Reg);
   end Get_Array_Dim_Bounds;

   procedure Emit_Index_Bounds (Ctx : Context; Idx_Type : TREE;
      First_R : out Unbounded_String; Last_R : out Unbounded_String) is
   begin
      Cg_Expr_Arrays.Emit_Index_Bounds (Ctx, Idx_Type, First_R, Last_R);
   end Emit_Index_Bounds;

   function Emit_Dim_Len_I64 (Ctx : Context; First_64 : String; Last_64 : String) return String is
   begin
      return Cg_Expr_Arrays.Emit_Dim_Len_I64 (Ctx, First_64, Last_64);
   end Emit_Dim_Len_I64;

   function Emit_Dim_Len_Checked_I64 (Ctx : Context; First_64 : String; Last_64 : String;
      Exc_Tag : String := ""; No_Ovf : Boolean := False) return String is
   begin
      return Cg_Expr_Arrays.Emit_Dim_Len_Checked_I64 (Ctx, First_64, Last_64, Exc_Tag, No_Ovf);
   end Emit_Dim_Len_Checked_I64;

   procedure Emit_Agg_Pass1_Bounds (Ctx : Context; Agg_Node : TREE; Tgt_TI : Type_Info; Base_TI : Type_Info;
      ND : Natural; Firsts : out Str_Array_4; Lasts : out Str_Array_4; Rng_Keys : in out U32_Vecs.Vector;
      Exp_Keys : in out U32_Vecs.Vector; Others_Dims : Bool_Array_4 := (others => False)) is
   begin
      Cg_Expr_Arrays.Emit_Agg_Pass1_Bounds (Ctx, Agg_Node, Tgt_TI, Base_TI, ND, Firsts, Lasts, Rng_Keys, Exp_Keys, Others_Dims);
   end Emit_Agg_Pass1_Bounds;

   procedure Release_Agg_Pass1_Cache (Ctx : Context; Rng_Keys : U32_Vecs.Vector; Exp_Keys : U32_Vecs.Vector) is
   begin
      Cg_Expr_Arrays.Release_Agg_Pass1_Cache (Ctx, Rng_Keys, Exp_Keys);
   end Release_Agg_Pass1_Cache;

   procedure Emit_Array_Byte_Size_I64 (Ctx : Context; Firsts : Str_Array_4; Lasts : Str_Array_4; NDims : Natural;
      Elem_Sz : Natural; Tot_Elems : out Unbounded_String; Tot_Bytes : out Unbounded_String;
      Is_Bit_Packed : Boolean := False; Idx_Fits_I32 : Boolean := False) is
   begin
      Cg_Expr_Arrays.Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, NDims, Elem_Sz, Tot_Elems, Tot_Bytes, Is_Bit_Packed, Idx_Fits_I32);
   end Emit_Array_Byte_Size_I64;

   procedure Emit_Array_Length_Check (Ctx : Context; LHS : Expr_Val; RHS : Expr_Val; NDims : Natural) is
   begin
      Cg_Expr_Arrays.Emit_Array_Length_Check (Ctx, LHS, RHS, NDims);
   end Emit_Array_Length_Check;

   procedure Emit_Discrete_Range (Ctx : Context; Rng_Node : TREE; Pir_Ty : out Unbounded_String;
      Low_Reg : out Unbounded_String; High_Reg : out Unbounded_String) is
   begin
      Cg_Expr_Arrays.Emit_Discrete_Range (Ctx, Rng_Node, Pir_Ty, Low_Reg, High_Reg);
   end Emit_Discrete_Range;

   function Emit_Bit_Load (Ctx : Context; Base_Ptr : String; Bit_Idx_I64 : String;
      Packed_Word_B : Natural := 0; Align : Natural := 1) return String is
   begin
      return Cg_Expr_Arrays.Emit_Bit_Load (Ctx, Base_Ptr, Bit_Idx_I64, Packed_Word_B, Align);
   end Emit_Bit_Load;

   function Emit_Bit_Load_Typed (Ctx : Context; Base_Ptr : String; Bit_Idx_I64 : String; Dst_Pir : String;
      Packed_Word_B : Natural := 0; Align : Natural := 1) return String is
   begin
      return Cg_Expr_Arrays.Emit_Bit_Load_Typed (Ctx, Base_Ptr, Bit_Idx_I64, Dst_Pir, Packed_Word_B, Align);
   end Emit_Bit_Load_Typed;

   procedure Emit_Bit_Store (Ctx : Context; Base_Ptr : String; Bit_Idx_I64 : String; Val_I8 : String;
      Packed_Word_B : Natural := 0; Align : Natural := 1) is
   begin
      Cg_Expr_Arrays.Emit_Bit_Store (Ctx, Base_Ptr, Bit_Idx_I64, Val_I8, Packed_Word_B, Align);
   end Emit_Bit_Store;

   procedure Emit_Bit_Store_Typed (Ctx : Context; Base_Ptr : String; Bit_Idx_I64 : String; Val_Reg : String; Val_Pir : String;
      Packed_Word_B : Natural := 0; Align : Natural := 1) is
   begin
      Cg_Expr_Arrays.Emit_Bit_Store_Typed (Ctx, Base_Ptr, Bit_Idx_I64, Val_Reg, Val_Pir, Packed_Word_B, Align);
   end Emit_Bit_Store_Typed;

   function Emit_Packed_Byte_Size (Ctx : Context; Total_Bits_I64 : String) return String is
   begin
      return Cg_Expr_Arrays.Emit_Packed_Byte_Size (Ctx, Total_Bits_I64);
   end Emit_Packed_Byte_Size;

   procedure Emit_Packed_Tail_Mask (Ctx : Context; Base_Ptr : String; Total_Bits_I64 : String) is
   begin
      Cg_Expr_Arrays.Emit_Packed_Tail_Mask (Ctx, Base_Ptr, Total_Bits_I64);
   end Emit_Packed_Tail_Mask;

   procedure Emit_Packed_Bit_Copy (Ctx : Context; Dst_Ptr : String; Dst_Bit_Off : String; Src_Ptr : String;
      Src_Bit_Off : String; Count_I64 : String; May_Alias : Boolean := True) is
   begin
      Cg_Expr_Arrays.Emit_Packed_Bit_Copy (Ctx, Dst_Ptr, Dst_Bit_Off, Src_Ptr, Src_Bit_Off, Count_I64, May_Alias);
   end Emit_Packed_Bit_Copy;

   function Emit_Materialize_Bit_Slice (Ctx : Context; Src : Expr_Val) return Expr_Val is
   begin
      return Cg_Expr_Arrays.Emit_Materialize_Bit_Slice (Ctx, Src);
   end Emit_Materialize_Bit_Slice;

   procedure Emit_Check_Fail_If (Ctx : Context; Cond_Reg : String; Tag : String := "") is
   begin
      Cg_Expr_Checks.Emit_Check_Fail_If (Ctx, Cond_Reg, Tag);
   end Emit_Check_Fail_If;

   procedure Emit_Always_Raise (Ctx : Context; Tag : String := ""; Prefix : String := "unr") is
   begin
      Cg_Expr_Checks.Emit_Always_Raise (Ctx, Tag, Prefix);
   end Emit_Always_Raise;

   procedure Emit_I64_Bounds_Check (Ctx : Context; V64 : String; Lo_64 : String; Hi_64 : String;
      Tag : String := "") is
   begin
      Cg_Expr_Checks.Emit_I64_Bounds_Check (Ctx, V64, Lo_64, Hi_64, Tag);
   end Emit_I64_Bounds_Check;

   procedure Emit_Float_Bounds_Check (Ctx : Context; Val_R : String; Pir_Ty : String; Lo_R : String;
      Hi_R : String; Tag : String := "") is
   begin
      Cg_Expr_Checks.Emit_Float_Bounds_Check (Ctx, Val_R, Pir_Ty, Lo_R, Hi_R, Tag);
   end Emit_Float_Bounds_Check;

   procedure Emit_Null_Check (Ctx : Context; Ptr_Reg : String) is
   begin
      Cg_Expr_Checks.Emit_Null_Check (Ctx, Ptr_Reg);
   end Emit_Null_Check;

   procedure Emit_Discriminant_Check (Ctx : Context; Rec_Ptr : String; Target_Rec : TREE;
      Is_Access : Boolean := False; Tag : String := "") is
   begin
      Cg_Expr_Checks.Emit_Discriminant_Check (Ctx, Rec_Ptr, Target_Rec, Is_Access, Tag);
   end Emit_Discriminant_Check;

   procedure Emit_Subtypes_Match_Check (Ctx : Context; Src_T : TREE; Dst_T : TREE; Depth : Natural := 0;
      For_Generic : Boolean := False) is
   begin
      Cg_Expr_Checks.Emit_Subtypes_Match_Check (Ctx, Src_T, Dst_T, Depth, For_Generic);
   end Emit_Subtypes_Match_Check;

   procedure Emit_Range_Check (Ctx : Context; Val_Reg : String; Val_Pir_Ty : String; Sub_Type : TREE;
      Tag : String := ""; Force_Check : Boolean := False;
      Has_Known : Boolean := False; Known_Lo : Integer_64 := 0; Known_Hi : Integer_64 := 0) is
   begin
      Cg_Expr_Checks.Emit_Range_Check
        (Ctx, Val_Reg, Val_Pir_Ty, Sub_Type, Tag, Force_Check, Has_Known, Known_Lo, Known_Hi);
   end Emit_Range_Check;

   procedure Emit_Type_Elab_Checks (Ctx : Context; T : TREE; Depth : Natural := 0; Save_Allowed : Boolean := True;
      Mark_Type : TREE := CONST_VOID; Has_Real_Constraint : Boolean := False) is
   begin
      Cg_Expr_Checks.Emit_Type_Elab_Checks (Ctx, T, Depth, Save_Allowed, Mark_Type, Has_Real_Constraint);
   end Emit_Type_Elab_Checks;

   function Emit_Actual_Constrained (Ctx : Context; Act : TREE) return String is
   begin
      return Cg_Expr_Checks.Emit_Actual_Constrained (Ctx, Act);
   end Emit_Actual_Constrained;

   function Load_Saved_Slot (Ctx : Context; Ptr_Str : String; Pir_Ty : String; Align : Natural;
      Is_Glob : Boolean) return String is
   begin
      return Cg_Expr_Checks.Load_Saved_Slot (Ctx, Ptr_Str, Pir_Ty, Align, Is_Glob);
   end Load_Saved_Slot;

   procedure Save_Scalar_Slot (Ctx : Context; Val_Reg : String; Pir_Ty : String; Align : Natural;
      Ptr_Out : out Unbounded_String; Is_Glob_Out : out Boolean) is
   begin
      Cg_Expr_Checks.Save_Scalar_Slot (Ctx, Val_Reg, Pir_Ty, Align, Ptr_Out, Is_Glob_Out);
   end Save_Scalar_Slot;

   procedure Try_Lookup_Saved_Range (Ctx : Context; T : TREE; SR : out Saved_Range_Info; Found : out Boolean) is
   begin
      Cg_Expr_Checks.Try_Lookup_Saved_Range (Ctx, T, SR, Found);
   end Try_Lookup_Saved_Range;

   procedure Try_Load_Saved_Range (Ctx : Context; T : TREE; Pir_Ty : out Unbounded_String;
      Lo_Reg : out Unbounded_String; Hi_Reg : out Unbounded_String; Found : out Boolean) is
   begin
      Cg_Expr_Checks.Try_Load_Saved_Range (Ctx, T, Pir_Ty, Lo_Reg, Hi_Reg, Found);
   end Try_Load_Saved_Range;

   procedure Try_Load_Saved_Disc_I64 (Ctx : Context; Rec_Type : TREE; Disc_Idx : Positive; Disc_Type : TREE;
      Out_Reg : out Unbounded_String; Found : out Boolean) is
   begin
      Cg_Expr_Checks.Try_Load_Saved_Disc_I64 (Ctx, Rec_Type, Disc_Idx, Disc_Type, Out_Reg, Found);
   end Try_Load_Saved_Disc_I64;

   procedure Push_Var_Saved_Overlay (Ctx : Context; Obj_Node : TREE; Obj_Type : TREE;
      Ov : out Var_Saved_Overlay) is
   begin
      Cg_Expr_Checks.Push_Var_Saved_Overlay (Ctx, Obj_Node, Obj_Type, Ov);
   end Push_Var_Saved_Overlay;

   procedure Pop_Var_Saved_Overlay (Ctx : Context; Ov : Var_Saved_Overlay) is
   begin
      Cg_Expr_Checks.Pop_Var_Saved_Overlay (Ctx, Ov);
   end Pop_Var_Saved_Overlay;

   procedure Save_Obj_Per_Var_Constraints (Ctx : Context; Obj_Id : TREE; Obj_Type : TREE;
      Is_Global : Boolean; Export_All : Boolean) is
   begin
      Cg_Expr_Checks.Save_Obj_Per_Var_Constraints (Ctx, Obj_Id, Obj_Type, Is_Global, Export_All);
   end Save_Obj_Per_Var_Constraints;

   procedure Export_Inherited_Type_Constraints (Ctx : Context; Dst_Id : TREE; Dst_T : TREE) is
   begin
      Cg_Expr_Checks.Export_Inherited_Type_Constraints (Ctx, Dst_Id, Dst_T);
   end Export_Inherited_Type_Constraints;

   procedure Bind_Record_Discs_For_Component (Ctx : Context; Rec_Ptr : String; Rec_Type : TREE;
      Scope : in out Temp_Var_Scope) is
   begin
      Cg_Expr_Checks.Bind_Record_Discs_For_Component (Ctx, Rec_Ptr, Rec_Type, Scope);
   end Bind_Record_Discs_For_Component;

   function Expr_Has_Unbound_Discr (Ctx : Context; Node : TREE; Depth : Natural := 0) return Boolean is
   begin
      return Cg_Expr_Checks.Expr_Has_Unbound_Discr (Ctx, Node, Depth);
   end Expr_Has_Unbound_Discr;

   procedure Emit_Exact_Bounds_Check (Ctx : Context; F1, L1 : Str_Array_4; F2, L2 : Str_Array_4;
      NDims : Natural) is
   begin
      Cg_Expr_Checks.Emit_Exact_Bounds_Check (Ctx, F1, L1, F2, L2, NDims);
   end Emit_Exact_Bounds_Check;

   procedure Emit_Non_Null_Index_Check (Ctx : Context; First_64 : String; Last_64 : String; Idx_Type : TREE) is
   begin
      Cg_Expr_Checks.Emit_Non_Null_Index_Check (Ctx, First_64, Last_64, Idx_Type);
   end Emit_Non_Null_Index_Check;

   function Emit_Clamp_Alloc_Size_I64 (Ctx : Context; Bytes_Reg : String; Min_Align : Natural := 1;
      Prefix : String := "al") return String is
   begin
      return Cg_Expr_Alloc.Emit_Clamp_Alloc_Size_I64 (Ctx, Bytes_Reg, Min_Align, Prefix);
   end Emit_Clamp_Alloc_Size_I64;

   function Emit_Create_Task_Handle (Ctx : Context; Task_Spec : TREE; Activate_Now : Boolean := False) return String is
   begin
      return Cg_Expr_Tasking.Emit_Create_Task_Handle (Ctx, Task_Spec, Activate_Now);
   end Emit_Create_Task_Handle;

   function Emit_Entry_Index_Reg (Ctx : Context; EI : Entry_Info; Fam_Exp : TREE) return String is
   begin
      return Cg_Expr_Tasking.Emit_Entry_Index_Reg (Ctx, EI, Fam_Exp);
   end Emit_Entry_Index_Reg;

   function Emit_Duration_Ns (Ctx : Context; Dur_Exp : TREE) return String is
   begin
      return Cg_Expr_Tasking.Emit_Duration_Ns (Ctx, Dur_Exp);
   end Emit_Duration_Ns;

   procedure Emit_Copy_Composite (Ctx : Context; Dst_Ptr : String; Src : Expr_Val; Dst_Type : TREE;
      Max_Align : Natural := 8; Dst_Bit_Off : String := ""; No_Alias : Boolean := False) is
   begin
      Cg_Expr_Composite.Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align, Dst_Bit_Off, No_Alias);
   end Emit_Copy_Composite;

   procedure Emit_Init_Composite (Ctx : Context; Dst_Ptr : String; Dst_Type : TREE; Init_Node : TREE;
      Dst_Firsts : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts : Str_Array_4 := (others => Null_Unbounded_String); Exact_Bounds : Boolean := False;
      Max_Align : Natural := 8; No_Alias : Boolean := False) is
   begin
      Cg_Expr_Composite.Emit_Init_Composite (Ctx, Dst_Ptr, Dst_Type, Init_Node, Dst_Firsts, Dst_Lasts, Exact_Bounds, Max_Align, No_Alias);
   end Emit_Init_Composite;

   procedure Emit_Default_Init (Ctx : Context; Dst_Ptr : String; Dst_Type : TREE;
      Activate_Tasks : Boolean := False; Max_Align : Natural := 8;
      Allow_Stack_Dyn_Arr : Boolean := False) is
   begin
      Cg_Expr_Composite.Emit_Default_Init (Ctx, Dst_Ptr, Dst_Type, Activate_Tasks, Max_Align, Allow_Stack_Dyn_Arr);
   end Emit_Default_Init;

   function Emit_Bitfield_Load (Ctx : Context; Rec_Ptr : String; FE : Field_Entry; Comp_Type : TREE) return String is
   begin
      return Cg_Expr_Composite.Emit_Bitfield_Load (Ctx, Rec_Ptr, FE, Comp_Type);
   end Emit_Bitfield_Load;

   procedure Emit_Bitfield_Store (Ctx : Context; Rec_Ptr : String; FE : Field_Entry; Val_Reg : String;
      Val_Pir_Type : String; Comp_Type : TREE) is
   begin
      Cg_Expr_Composite.Emit_Bitfield_Store (Ctx, Rec_Ptr, FE, Val_Reg, Val_Pir_Type, Comp_Type);
   end Emit_Bitfield_Store;

   function Emit_Load_Field_Scalar (Ctx : Context; Rec_Ptr : String; Rec_Pir : String; FE : Field_Entry;
      Comp_Type : TREE; Comp_TI : Type_Info; Prefix : String := "fv"; Max_Align : Natural := 8) return String is
   begin
      return Cg_Expr_Composite.Emit_Load_Field_Scalar (Ctx, Rec_Ptr, Rec_Pir, FE, Comp_Type, Comp_TI, Prefix, Max_Align);
   end Emit_Load_Field_Scalar;

   procedure Emit_Record_Rep_Copy_Into (Ctx : Context; Dst_Ptr : String; Dst_T : TREE; Src_Ptr : String;
      Src_T : TREE; Discs_Only : Boolean := False; Max_Align : Natural := 8) is
   begin
      Cg_Expr_Composite.Emit_Record_Rep_Copy_Into (Ctx, Dst_Ptr, Dst_T, Src_Ptr, Src_T, Discs_Only, Max_Align);
   end Emit_Record_Rep_Copy_Into;

   function Emit_Subp_Call
     (Ctx         : Context;
      Call_Node   : TREE;
      Is_Func     : Boolean;
      Target_Type : TREE := (0, 0, 0)) return Expr_Val is
   begin
      return Cg_Expr_Call.Emit_Subp_Call (Ctx, Call_Node, Is_Func, Target_Type);
   end Emit_Subp_Call;

   function Emit_Expr_Into
     (Ctx          : Context;
      Node         : TREE;
      Target_Type  : TREE;
      Dest_Ret_Buf : String;
      Dest_Align   : Natural := 0) return Expr_Val
   is
      Unw : TREE := Node;
   begin
      while not Is_Void_Tree (Unw) and then KIND (Unw) = DN_PARENTHESIZED loop
         Unw := D (AS_EXP, Unw);
      end loop;
      if Dest_Ret_Buf'Length > 0 and then not Is_Void_Tree (Unw)
        and then (KIND (Unw) = DN_FUNCTION_CALL or else KIND (Unw) = DN_NULLARY_CALL)
      then
         return Cg_Expr_Call.Emit_Subp_Call
           (Ctx, Unw, Is_Func => True, Target_Type => Target_Type,
            Dest_Ret_Buf => Dest_Ret_Buf, Dest_Align => Dest_Align);
      end if;
      return Emit_Expr (Ctx, Node, Target_Type);
   end Emit_Expr_Into;

   function Emit_Alloc_Record_Rep_Copy
     (Ctx        : Context;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Reg_Pfx    : String := "rc") return String
   is
      DTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, Dst_T));
      Sz  : constant Natural := Max_Nat (1, DTI.Byte_Size);
      Al  : constant Natural := Max_Nat (1, DTI.Align);
      Buf : constant String := Next_Reg (Ctx.E, Reg_Pfx);
   begin
      Emit_Entry_Alloca (Ctx.E, Buf & " = alloca array(" & Img (Sz) & ", i8), align " & Img (Al));
      Emit_Record_Rep_Copy_Into (Ctx, Buf, Dst_T, Src_Ptr, Src_T, Discs_Only => Discs_Only);
      return Buf;
   end Emit_Alloc_Record_Rep_Copy;

   function Elem_Needs_Default_Init_Rec
     (Ctx    : Context;
      Elem_T : TREE;
      ETI    : Type_Info;
      Depth  : Natural) return Boolean
   is
      RT : constant TREE := Subst_Resolve_Type (Ctx, Elem_T);
   begin
      if Depth >= 8 then
         return True;
      end if;
      if Is_Access_Type (RT) or else Is_Task_Type (RT) then
         return True;
      elsif ETI.Kind = TK_Constrained_Array then
         if ETI.Is_Dynamic then
            return True;
         end if;
         declare
            Sub_TI : constant Type_Info := Get_Type_Info (Ctx, ETI.Elem_Type);
         begin
            return Elem_Needs_Default_Init_Rec (Ctx, ETI.Elem_Type, Sub_TI, Depth + 1);
         end;
      elsif Is_Record_Type (RT) or else ETI.Kind = TK_Record then
         declare
            BT : constant TREE := Subst_Base_Type (Ctx, RT);
         begin
            if Is_Void_Tree (BT) or else KIND (BT) /= DN_RECORD
              or else KIND (RT) = DN_CONSTRAINED_RECORD
            then
               return True;
            end if;
            declare
               DS : constant TREE := D (SM_DISCRIMINANT_S, BT);
            begin
               if not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS)) then
                  return True;
               end if;
            end;
            declare
               CL    : constant TREE := D (SM_COMP_LIST, BT);
               Needs : Boolean := False;

               procedure Check_Comp (CID : TREE; Decl : TREE) is
               begin
                  if Needs then
                     return;
                  end if;
                  if not Is_Void_Tree (D (AS_EXP, Decl))
                    or else not Is_Void_Tree (D (SM_INIT_EXP, CID))
                  then
                     Needs := True;
                     return;
                  end if;
                  declare
                     CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                     CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                  begin
                     if Elem_Needs_Default_Init_Rec (Ctx, CT, CTI, Depth + 1) then
                        Needs := True;
                     end if;
                  end;
               end Check_Comp;
               procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Check_Comp);
            begin
               if not Is_Void_Tree (CL) then
                  if not Is_Void_Tree (D (AS_VARIANT_PART, CL)) then
                     return True;
                  end if;
                  Walk_Comps (CL);
               end if;
               return Needs;
            end;
         end;
      end if;
      return False;
   end Elem_Needs_Default_Init_Rec;

   function Elem_Needs_Default_Init
     (Ctx    : Context;
      Elem_T : TREE;
      ETI    : Type_Info) return Boolean
   is
   begin
      return Elem_Needs_Default_Init_Rec (Ctx, Elem_T, ETI, 0);
   end Elem_Needs_Default_Init;

   procedure Emit_Counted_I64_Loop
     (Ctx       : Context;
      Count_I64 : String;
      Prefix    : String)
   is
      L_H : constant String := Next_Label (Ctx.E, Prefix & "_h");
      L_B : constant String := Next_Label (Ctx.E, Prefix & "_b");
      L_E : constant String := Next_Label (Ctx.E, Prefix & "_e");
      IR  : constant String := Next_Reg (Ctx.E, Prefix & "i");
      Cnd : constant String := Next_Reg (Ctx.E, Prefix & "c");
      Nx  : constant String := Next_Reg (Ctx.E, Prefix & "n");
   begin
      if Target_Ptr_Bytes (Ctx) <= 4 and then Is_Static_Nonneg_I32 (Count_I64) then
         declare
            IR64 : constant String := Next_Reg (Ctx.E, Prefix & "i64");
         begin
            Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
            Emit_Label (Ctx.E, L_H, IR & ": i32");
            Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i32 " & IR & ", " & Count_I64);
            Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
            Emit_Label (Ctx.E, L_B);
            Emit_Inst (Ctx.E, IR64 & " = zext.i64 " & IR);
            On_Iter (Ctx, IR64);
            Emit_Inst (Ctx.E, Nx & " = add.i32 " & IR & ", 1 [unsafe_s]");
            Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
            Emit_Label (Ctx.E, L_E);
         end;
         return;
      end if;
      Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
      Emit_Label (Ctx.E, L_H, IR & ": i64");
      Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Count_I64);
      Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
      Emit_Label (Ctx.E, L_B);
      On_Iter (Ctx, IR);
      Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
      Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
      Emit_Label (Ctx.E, L_E);
   end Emit_Counted_I64_Loop;

   procedure Emit_Default_Init_Array_Loop
     (Ctx            : Context;
      Base_Ptr       : String;
      Count_I64      : String;
      Elem_T         : TREE;
      ETI            : Type_Info;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8)
   is
   begin
      if Target_Ptr_Bytes (Ctx) <= 4 then
         declare
            Cnt32 : Unbounded_String;
            L_H   : constant String := Next_Label (Ctx.E, "adi_h");
            L_B   : constant String := Next_Label (Ctx.E, "adi_b");
            L_E   : constant String := Next_Label (Ctx.E, "adi_e");
            IR    : constant String := Next_Reg (Ctx.E, "adii");
            Cnd   : constant String := Next_Reg (Ctx.E, "adic");
            Nx    : constant String := Next_Reg (Ctx.E, "adin");
            EP2   : Unbounded_String;
         begin
            if Is_Static_Nonneg_I32 (Count_I64) then
               Cnt32 := To_Unbounded_String (Count_I64);
            else
               declare
                  Tr : constant String := Next_Reg (Ctx.E, "adit");
               begin
                  Emit_Inst (Ctx.E, Tr & " = trunc.i32 " & Count_I64);
                  Cnt32 := To_Unbounded_String (Tr);
               end;
            end if;
            Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
            Emit_Label (Ctx.E, L_H, IR & ": i32");
            Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i32 " & IR & ", " & To_String (Cnt32));
            Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
            Emit_Label (Ctx.E, L_B);
            EP2 := To_Unbounded_String (Emit_Elem_Ptr (Ctx, ETI, Base_Ptr, IR, Idx_Ty => "i32"));
            Emit_Default_Init (Ctx, To_String (EP2), Elem_T, Activate_Tasks => Activate_Tasks, Max_Align => Max_Align);
            Emit_Inst (Ctx.E, Nx & " = add.i32 " & IR & ", 1 [unsafe_s]");
            Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
            Emit_Label (Ctx.E, L_E);
         end;
         return;
      end if;
      declare
         procedure On_El (C : Context; IR : String) is
            EP2 : constant String := Emit_Elem_Ptr (C, ETI, Base_Ptr, IR);
         begin
            Emit_Default_Init (C, EP2, Elem_T, Activate_Tasks => Activate_Tasks, Max_Align => Max_Align);
         end On_El;
         procedure Run_Loop is new Emit_Counted_I64_Loop (On_Iter => On_El);
      begin
         Run_Loop (Ctx, Count_I64, "adi");
      end;
   end Emit_Default_Init_Array_Loop;

   procedure Emit_Dispatch_Variant_Part
     (Ctx       : Context;
      VP        : TREE;
      DV64      : String;
      Disc_Type : TREE;
      Prefix    : String)
   is
      VS : TREE := CONST_VOID;
   begin
      if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART then
         VS := D (AS_VARIANT_S, VP);
      end if;
      if Is_Void_Tree (VS) then
         return;
      end if;
      declare
         VL          : SEQ_TYPE := LIST (VS);
         VN          : TREE;
         L_End       : constant String := Next_Label (Ctx.E, Prefix & "_e");
         Saw_Others  : Boolean := False;
      begin
         while not IS_EMPTY (VL) loop
            POP (VL, VN);
            if KIND (VN) = DN_VARIANT then
               declare
                  Is_Ot : Boolean := False;
                  Cond  : Unbounded_String;
               begin
                  Cg_Expr_Composite.Emit_Variant_Choice_Match (Ctx, DV64, Disc_Type, D (AS_CHOICE_S, VN), Is_Ot, Cond);
                  if Is_Ot then
                     On_Variant (Ctx, D (AS_COMP_LIST, VN));
                     Emit_Term (Ctx.E, "jmp " & L_End);
                     Saw_Others := True;
                     exit;
                  elsif Length (Cond) > 0 then
                     declare
                        L_Hit : constant String := Next_Label (Ctx.E, Prefix & "_h");
                        L_Nxt : constant String := Next_Label (Ctx.E, Prefix & "_n");
                     begin
                        Emit_Term (Ctx.E, "br " & To_String (Cond) & ", " & L_Hit & ", " & L_Nxt);
                        Emit_Label (Ctx.E, L_Hit);
                        On_Variant (Ctx, D (AS_COMP_LIST, VN));
                        Emit_Term (Ctx.E, "jmp " & L_End);
                        Emit_Label (Ctx.E, L_Nxt);
                     end;
                  end if;
               end;
            end if;
         end loop;
         if not Saw_Others then
            Emit_Term (Ctx.E, "jmp " & L_End);
         end if;
         Emit_Label (Ctx.E, L_End);
      end;
   end Emit_Dispatch_Variant_Part;

   function Is_Shared_Def (Ctx : Context; Def_In : TREE) return Boolean is
      Def : TREE := Canonical_Def (Subst_Tree (Ctx, Def_In));
   begin
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Def);
         if Var_Maps.Contains (Ctx.Vars, Tree_Key (Def)) and then Var_Maps.Element (Ctx.Vars, Tree_Key (Def)).Is_Shared then
            return True;
         end if;
         if KIND (Def) = DN_VARIABLE_ID and then DB (SM_IS_SHARED, Def) then
            return True;
         end if;
         if (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
           and then DB (SM_RENAMES_OBJ, Def)
           and then not Is_Void_Tree (D (SM_INIT_EXP, Def))
         then
            return Is_Shared_Object (Ctx, D (SM_INIT_EXP, Def));
         end if;
         return False;
      end loop;
      return False;
   end Is_Shared_Def;

   function Is_Shared_Object (Ctx : Context; Node : TREE) return Boolean is
      Cur : TREE := Node;
   begin
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         if KIND (Cur) = DN_PARENTHESIZED or else KIND (Cur) = DN_CONVERSION then
            Cur := D (AS_EXP, Cur);
         elsif KIND (Cur) = DN_SELECTED then
            declare
               Des : TREE := D (AS_DESIGNATOR, Cur);
               Def : TREE;
            begin
               while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
                  Des := D (AS_DESIGNATOR, Des);
               end loop;
               Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
               if not Is_Void_Tree (Def) and then KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID then
                  Cur := Des;
               else
                  return False;
               end if;
            end;
         elsif KIND (Cur) = DN_USED_OBJECT_ID or else KIND (Cur) = DN_USED_NAME_ID then
            return Is_Shared_Def (Ctx, Get_Name_Defn (Cur));
         else
            return False;
         end if;
      end loop;
      return False;
   end Is_Shared_Object;

   procedure Emit_Deref_Access_Val
     (Ctx              : Context;
      Val              : in out Expr_Val;
      Pfx_Node         : TREE;
      Unpack_Uncon_Arr : Boolean := True)
   is
      Pfx_T : constant TREE := Subst_Resolve_Type (Ctx, Val.Ada_Type);
   begin
      if not Is_Access_Type (Pfx_T) then
         return;
      end if;
      if Val.Kind = EK_Addr then
         declare
            LP : constant String := Next_Reg (Ctx.E, "ap");
         begin
            if Is_Shared_Object (Ctx, Pfx_Node) then
               Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (Val.Reg) & ", align " & Al_Ptr (Ctx) & " [volatile]");
               Emit_Inst (Ctx.E, "fence [seq_cst]");
            else
               Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (Val.Reg) & ", align " & Al_Ptr (Ctx));
            end if;
            Val.Reg := To_Unbounded_String (LP);
         end;
      end if;
      Emit_Null_Check (Ctx, To_String (Val.Reg));
      declare
         Des_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T));
      begin
         if Unpack_Uncon_Arr and then Cg_Expr_Arrays.Is_Access_To_Uncon_Array (Ctx, Pfx_T) then
            Emit_Unpack_Arr_Desc (Ctx, To_String (Val.Reg), Des_T, Val);
         else
            Val.Ada_Type := Des_T;
         end if;
      end;
   end Emit_Deref_Access_Val;

   function Emit_Composite_Conversion
     (Ctx : Context;
      Src : Expr_Val;
      ET  : TREE) return Expr_Val
   is
      ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
      Res : Expr_Val;
   begin
      if ETI.Kind = TK_Constrained_Array or else ETI.Kind = TK_Unconstrained_Array then
         declare
            STI_C  : constant Type_Info := Get_Type_Info (Ctx, Src.Ada_Type);
            ND     : constant Natural := Max_Nat (1, Min_Nat (ETI.NDims, Max_Array_Dims));
            SF, SL : Str_Array_4;
         begin
            Emit_Subtypes_Match_Check (Ctx, STI_C.Elem_Type, ETI.Elem_Type);
            for D_I in 1 .. ND loop
               Get_Array_Dim_Bounds (Ctx, Src, D_I, SF (D_I), SL (D_I));
            end loop;
            Res          := Src;
            Res.Kind     := EK_Slice;
            Res.Ada_Type := ET;
            Res.NDims    := ND;
            if ETI.Kind = TK_Constrained_Array then
               for D_I in 1 .. ND loop
                  Emit_Index_Bounds (Ctx, ETI.Dims (D_I).Idx_Type, Res.First_Regs (D_I), Res.Last_Regs (D_I));
               end loop;
               Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, ET, ETI, Src, Exact_Bounds => False,
                 Dst_Firsts => Res.First_Regs, Dst_Lasts => Res.Last_Regs);
            else
               if Ctx.Enable_Checks then
                  -- LRM 4.6(10) / AI-00313 (c46043b, c64103c): check each dimension independently;
                  -- bounds always belong to target index base type, and for every non-null dimension
                  -- (SF <= SL) bounds must belong to target index subtype!
                  for D_I in 1 .. ND loop
                     declare
                        IT  : constant TREE := ETI.Dims (D_I).Idx_Type;
                        BIT : constant TREE := Base_Type_Spec (Subst_Tree (Ctx, IT));
                     begin
                        if not Is_Void_Tree (BIT) then
                           Emit_Range_Check (Ctx, To_String (SF (D_I)), "i64", BIT);
                           Emit_Range_Check (Ctx, To_String (SL (D_I)), "i64", BIT);
                        end if;
                        Emit_Non_Null_Index_Check (Ctx, To_String (SF (D_I)), To_String (SL (D_I)), IT);
                     end;
                  end loop;
               end if;
               Res.First_Regs := SF;
               Res.Last_Regs  := SL;
            end if;
            -- LRM 4.6 / 13.6: convert representation between bit-packed and unpacked Boolean arrays
            if STI_C.Is_Bit_Packed /= ETI.Is_Bit_Packed then
               declare
                  Src_ETI      : constant Type_Info := Get_Type_Info (Ctx, STI_C.Elem_Type);
                  Dst_ETI      : constant Type_Info := Get_Type_Info (Ctx, ETI.Elem_Type);
                  Src_EAl      : constant Natural := Elem_Storage_Align (Ctx, Src_ETI);
                  Dst_ESz      : constant Natural := Elem_Storage_Size (Ctx, Dst_ETI);
                  Dst_EAl      : constant Natural := Elem_Storage_Align (Ctx, Dst_ETI);
                  Buf_Al       : constant Natural := Natural (Sel_Int (ETI.Is_Bit_Packed, 1, Integer (Dst_EAl)));
                  Tot64, Byt64 : Unbounded_String;
                  AlB          : Unbounded_String;
                  Buf_U        : Unbounded_String;

                  procedure On_Elem (C : Context; IR : String) is
                  begin
                     if STI_C.Is_Bit_Packed then
                        -- Packed -> Unpacked (respects target element width & enum representation clause)
                        declare
                           BV : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (C, Src, IR, Dst_Pir => To_String (Dst_ETI.Pir_Type));
                           DP : constant String := Emit_Elem_Ptr (C, Dst_ETI, To_String (Buf_U), IR);
                        begin
                           Cg_Expr_Scalar.Emit_Store_Scalar_Encoded
                             (C, BV, To_String (Dst_ETI.Pir_Type), ETI.Elem_Type, DP, Dst_EAl);
                        end;
                     else
                        -- Unpacked -> Packed (respects source element width & enum representation clause)
                        declare
                           SP : constant String := Emit_Elem_Ptr (C, Src_ETI, To_String (Src.Reg), IR);
                           SV : constant String := Next_Reg (C.E, "pbsv");
                           DV : Unbounded_String;
                        begin
                           Emit_Inst (C.E, SV & " = load." & To_String (Src_ETI.Pir_Type) & " " & SP & ", align " & Img (Src_EAl));
                           DV := To_Unbounded_String (Emit_Mem_Decode_Scalar (C, SV, To_String (Src_ETI.Pir_Type), STI_C.Elem_Type));
                           Emit_Bit_Store_Typed (C, To_String (Buf_U), IR, To_String (DV), To_String (Src_ETI.Pir_Type));
                        end;
                     end if;
                  end On_Elem;
                  procedure Run_Loop is new Emit_Counted_I64_Loop (On_Iter => On_Elem);
               begin
                  Emit_Array_Byte_Size_I64 (Ctx, SF, SL, ND, Dst_ESz, Tot64, Byt64, Is_Bit_Packed => ETI.Is_Bit_Packed);
                  AlB := To_Unbounded_String (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt64), Buf_Al, "pbcv"));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (AlB) & ", " & Img (Buf_Al), "ptr", Buf_U);
                  Emit_Inst (Ctx.E, "memset " & To_String (Buf_U) & ", 0, " & To_String (AlB) & ", align 1");
                  Run_Loop (Ctx, To_String (Tot64), "pbc");
                  Res.Reg           := Buf_U;
                  Res.Align         := Buf_Al;
                  Res.Is_Bit_Packed := ETI.Is_Bit_Packed;
                  Res.Bit_Idx_Reg   := Null_Unbounded_String;
               end;
            else
               Res.Is_Bit_Packed := ETI.Is_Bit_Packed;
            end if;
            return Res;
         end;
      elsif ETI.Kind = TK_Record then
         -- LRM 13.6 / P3-6.7 / P5-R4: derived record change of representation materializes converted buffer!
         if Needs_Record_Rep_Conv (Ctx, Src.Ada_Type, ET) then
            declare
               DTI_R : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, ET));
               Buf   : constant String := Emit_Alloc_Record_Rep_Copy (Ctx, ET, To_String (Src.Reg), Src.Ada_Type, Reg_Pfx => "rconv");
            begin
               Emit_Discriminant_Check (Ctx, Buf, ET, Is_Access => False);
               Res.Kind     := EK_Addr;
               Res.Reg      := To_Unbounded_String (Buf);
               Res.Pir_Type := DTI_R.Pir_Type;
               Res.Ada_Type := ET;
               Res.Align    := Max_Nat (1, DTI_R.Align);
               return Res;
            end;
         end if;
         Emit_Discriminant_Check (Ctx, To_String (Src.Reg), ET, Is_Access => False);
         Res          := Src;
         Res.Ada_Type := ET;
         return Res;
      else
         Res          := Src;
         Res.Ada_Type := ET;
         return Res;
      end if;
   end Emit_Composite_Conversion;

   -- Shared helper: resolve a bound Var_Info as either an lvalue (Load_Scalar=False)
   -- or rvalue (Load_Scalar=True), always preserving the slot's true PIR width & alignment.
   function Emit_Var_Ref
     (Ctx         : Context;
      V           : Var_Info;
      Def         : TREE;
      Load_Scalar : Boolean) return Expr_Val
   is
      Res    : Expr_Val;
      ATy    : constant TREE := Subst_Tree (Ctx, V.Ada_Type);
      TI     : constant Type_Info := Get_Type_Info (Ctx, ATy);
      Eff_PT : Unbounded_String := TI.Pir_Type;
      Eff_Al : Natural := TI.Align;

      procedure Resolve_Addr_And_Bit_Idx
        (Out_Ptr : out Unbounded_String;
         Out_Bit : out Unbounded_String)
      is
      begin
         if V.Is_Bit_Elem and then V.Has_Desc
           and then V.Owner_Subp /= 0 and then V.Owner_Subp /= Ctx.Cur_Subp_Key and then V.Captured_Slot > 0
         then
            declare
               Pair_P : constant String := Emit_Var_Addr (Ctx, V);
               FP0    : constant String := Next_Reg (Ctx.E, "bep0");
               FP1    : constant String := Next_Reg (Ctx.E, "bep1");
               BP     : constant String := Next_Reg (Ctx.E, "bebp");
               BI     : constant String := Next_Reg (Ctx.E, "bebi");
            begin
               Emit_Inst (Ctx.E, FP0 & " = field_ptr @__ada_bit_elem, " & Pair_P & ", 0");
               Emit_Inst (Ctx.E, BP  & " = load.ptr " & FP0 & ", align " & Al_Ptr (Ctx));
               Emit_Inst (Ctx.E, FP1 & " = field_ptr @__ada_bit_elem, " & Pair_P & ", 1");
               Emit_Inst (Ctx.E, BI  & " = load.i64 " & FP1 & ", align " & Al_I64 (Ctx));
               Out_Ptr := To_Unbounded_String (BP);
               Out_Bit := To_Unbounded_String (BI);
            end;
         elsif V.Is_Bit_Elem and then Length (V.Bit_Idx_Global) > 0 then
            declare
               BA : constant String := Emit_Sym_Addr (Ctx, To_String (V.Bit_Idx_Global), V.Is_Display_Sym, "rba");
               BI : constant String := Next_Reg (Ctx.E, "rbi");
            begin
               Out_Ptr := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
               Emit_Inst (Ctx.E, BI & " = load.i64 " & BA & ", align " & Al_I64 (Ctx));
               Out_Bit := To_Unbounded_String (BI);
            end;
         else
            Out_Ptr := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
            Out_Bit := V.Bit_Idx_Reg;
         end if;
      end Resolve_Addr_And_Bit_Idx;
   begin
      if TI.Kind = TK_Scalar and then not V.Is_Bitfield
        and then Length (V.Pir_Type) > 0 and then To_String (V.Pir_Type) /= "void"
      then
         Eff_PT := V.Pir_Type;
      end if;
      if TI.Kind = TK_Scalar and then not V.Is_Bitfield and then V.Align > 0 then
         Eff_Al := V.Align;
      end if;
      Res.Ada_Type := ATy;
      Res.Pir_Type := Eff_PT;
      if V.Align > 0 then
         Res.Align := V.Align;
      else
         Res.Align := TI.Align;
      end if;

      if V.Kind = VK_Uncon_Array_Param or else V.Kind = VK_Dyn_Array then
         Res.Kind          := EK_Slice;
         Res.Pir_Type      := To_Unbounded_String ("ptr");
         Res.NDims         := V.NDims;
         Res.Is_Bit_Packed := TI.Is_Bit_Packed;
         Res.Bit_Idx_Reg   := V.Bit_Idx_Reg;
         if V.Has_Desc and then
           (Length (V.Desc_Global) > 0
            or else (V.Owner_Subp /= 0 and then V.Owner_Subp /= Ctx.Cur_Subp_Key))
         then
            declare
               DP : Unbounded_String;
            begin
               if Length (V.Desc_Global) > 0 then
                  DP := To_Unbounded_String (Emit_Sym_Addr (Ctx, To_String (V.Desc_Global), V.Is_Display_Sym, "dg"));
               else
                  DP := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
               end if;
               Emit_Unpack_Arr_Desc (Ctx, To_String (DP), ATy, Res, Load_Bit_Off => V.Has_Bit_Off);
               Res.Align := V.Align;
               Res.NDims := V.NDims;
            end;
         else
            Res.Reg        := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
            Res.First_Regs := V.First_Regs;
            Res.Last_Regs  := V.Last_Regs;
         end if;
         return Res;
      elsif V.Kind = VK_Param_Val then
         Res.Kind  := EK_Scalar;
         Res.Reg   := V.Pir_Name;
         Res.Align := Eff_Al;
         return Res;
      elsif V.Kind = VK_Const_Int then
         Res.Kind  := EK_Scalar;
         Res.Reg   := To_Unbounded_String (Emit_Int_Const (Ctx, V.Const_I64, To_String (Eff_PT), "ci"));
         Res.Align := Eff_Al;
         return Res;
      elsif V.Kind = VK_Const_Float then
         Res.Kind  := EK_Scalar;
         Res.Reg   := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, V.Const_F64, To_String (Eff_PT), "cf"));
         Res.Align := Eff_Al;
         return Res;
      elsif Load_Scalar and then TI.Kind = TK_Scalar then
         declare
            Tgt    : Scalar_Target;
            Base_P : Unbounded_String;
            Bit_R  : Unbounded_String;
         begin
            Resolve_Addr_And_Bit_Idx (Base_P, Bit_R);
            Tgt.Dst_Ptr     := Base_P;
            Tgt.Inner_T     := ATy;
            Tgt.Outer_T     := ATy;
            Tgt.Is_BF       := V.Is_Bitfield;
            Tgt.BF_FE       := V.BF_FE;
            Tgt.Is_Bit_Elem := V.Is_Bit_Elem;
            Tgt.Bit_Idx_Reg := Bit_R;
            if V.Is_Bitfield or else V.Is_Bit_Elem then
               Tgt.Inner_Pir := TI.Pir_Type;
            else
               Tgt.Inner_Pir := Eff_PT;
            end if;
            if V.Is_Bit_Elem then
               Tgt.Inner_Al := 1;
            elsif V.Is_Bitfield then
               Tgt.Inner_Al := TI.Align;
            else
               Tgt.Inner_Al := Eff_Al;
            end if;
            Tgt.Is_Shared   := V.Is_Shared or else Is_Shared_Def (Ctx, Def);
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Emit_Load_Scalar_Target (Ctx, Tgt));
            Res.Pir_Type := Tgt.Inner_Pir;
            Res.Align    := Tgt.Inner_Al;
            return Res;
         end;
      else
         Res.Kind          := EK_Addr;
         Res.Is_Bit_Packed := V.Is_Bit_Elem or else TI.Is_Bit_Packed;
         Resolve_Addr_And_Bit_Idx (Res.Reg, Res.Bit_Idx_Reg);
         return Res;
      end if;
   end Emit_Var_Ref;

   function Emit_LValue (Ctx : Context; Node : TREE) return Expr_Val is
      Res : Expr_Val;
      K   : constant NODE_NAME := KIND (Node);
   begin
      case K is
         when DN_USED_OBJECT_ID | DN_USED_NAME_ID =>
            declare
               Raw_Def : constant TREE := D (SM_DEFN, Node);
               Def     : constant TREE := Canonical_Def (Subst_Tree (Ctx, Raw_Def));
               Key     : constant Unsigned_32 := Tree_Key (Def);
            begin
               if Var_Maps.Contains (Ctx.Vars, Key) then
                  return Emit_Var_Ref (Ctx, Var_Maps.Element (Ctx.Vars, Key), Def, Load_Scalar => False);
               else
                  -- External package variable from a with'd unit (never treat unbound discriminant as external global!)
                  if (KIND (Def) in CLASS_TYPE_NAME or else KIND (Def) = DN_TASK_BODY_ID) then
                     declare
                        TTS : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def));
                     begin
                        if Is_Task_Type (TTS) then
                           Res.Kind := EK_Scalar;
                           Res.Reg  := To_Unbounded_String (Emit_Enclosing_Task_Self_By_Key (Ctx, Tree_Key (TTS)));
                           Res.Pir_Type := To_Unbounded_String ("ptr");
                           Res.Ada_Type := TTS; Res.Align := Target_Ptr_Align (Ctx);
                           return Res;
                        end if;
                     end;
                  end if;
                  if KIND (Def) not in CLASS_OBJECT_NAME or else KIND (Def) = DN_DISCRIMINANT_ID then
                     declare
                        ATy : TREE := CONST_VOID;
                        TI  : Type_Info;
                        R   : constant String := Next_Reg (Ctx.E, "nobj");
                     begin
                        if KIND (Def) = DN_DISCRIMINANT_ID then
                           ATy := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
                        end if;
                        TI := Get_Type_Info (Ctx, ATy);
                        if KIND (Def) = DN_DISCRIMINANT_ID and then TI.Kind = TK_Scalar then
                           Emit_Entry_Alloca (Ctx.E, R & " = alloca " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
                           Emit_Inst (Ctx.E, "store." & To_String (TI.Pir_Type) & " 0, " & R & ", align " & Img (TI.Align));
                           Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ATy; Res.Align := TI.Align;
                        else
                           Emit_Inst (Ctx.E, R & " = const.ptr 0");
                           Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := To_Unbounded_String ("ptr");
                           Res.Ada_Type := CONST_VOID; Res.Align := Target_Ptr_Align (Ctx);
                        end if;
                        return Res;
                     end;
                  end if;
                  declare
                     ATy      : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
                     TI       : constant Type_Info := Get_Type_Info (Ctx, ATy);
                     QName    : constant String := Qualified_Ada_Name (Def);
                     Is_Ren   : constant Boolean :=
                       (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID) and then DB (SM_RENAMES_OBJ, Def);
                     Is_DynA  : constant Boolean :=
                       TI.Kind = TK_Unconstrained_Array or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic);
                     Is_SubpP : constant Boolean := (KIND (Def) = DN_IN_ID or else KIND (Def) = DN_OUT_ID or else KIND (Def) = DN_IN_OUT_ID);
                     Is_Disp  : constant Boolean := not Is_Library_Level (Def);
                  begin
                     if Is_Ren then
                        declare
                           Ren_E    : constant TREE := D (SM_INIT_EXP, Def);
                           Is_Slice : constant Boolean := Cg_Expr_Arrays.Is_Slice_Renaming_Expr (Ctx, Ren_E, ATy);
                        begin
                           if Is_Slice then
                              declare
                                 GSym : constant String := "@ada_rnd__" & QName;
                                 AR   : Unbounded_String;
                              begin
                                 if Is_Disp then
                                    Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                                 else
                                    Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "@__ada_arr_desc", Target_Arr_Desc_Align (Ctx)));
                                 end if;
                                 AR := To_Unbounded_String (Emit_Sym_Addr (Ctx, GSym, Is_Disp, "erda"));
                                 Emit_Unpack_Arr_Desc (Ctx, To_String (AR), ATy, Res, Load_Bit_Off => TI.Is_Bit_Packed);
                                 Res.Align := TI.Align;
                                 return Res;
                              end;
                           else
                              declare
                                 GSym : constant String := "@ada_rnp__" & QName;
                                 AR   : Unbounded_String;
                                 LP   : constant String := Next_Reg (Ctx.E, "erpp");
                              begin
                                 if Is_Disp then
                                    Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                                 else
                                    Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "ptr", Target_Ptr_Align (Ctx)));
                                 end if;
                                 AR := To_Unbounded_String (Emit_Sym_Addr (Ctx, GSym, Is_Disp, "erpa"));
                                 Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (AR) & ", align " & Al_Ptr (Ctx));
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (LP);
                                 Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ATy; Res.Align := TI.Align;
                                 if Cg_Expr_Arrays.Is_Bit_Elem_Renaming_Expr (Ctx, Ren_E, ATy) then
                                    declare
                                       BSym : constant String := "@ada_rnb__" & QName;
                                       BA   : Unbounded_String;
                                       BI   : constant String := Next_Reg (Ctx.E, "erbi");
                                    begin
                                       if Is_Disp then
                                          Add_Global_Decl (Ctx.E, BSym, Format_Extern_Data (BSym, "i8", 1));
                                       else
                                          Add_Global_Decl (Ctx.E, BSym, Format_Extern_Data (BSym, "i64", Target_Scalar_Align (Ctx, 8)));
                                       end if;
                                       BA := To_Unbounded_String (Emit_Sym_Addr (Ctx, BSym, Is_Disp, "erba"));
                                       Emit_Inst (Ctx.E, BI & " = load.i64 " & To_String (BA) & ", align " & Al_I64 (Ctx));
                                       Res.Is_Bit_Packed := True;
                                       Res.Bit_Idx_Reg   := To_Unbounded_String (BI);
                                       Res.Align         := 1;
                                    end;
                                 end if;
                                 return Res;
                              end;
                           end if;
                        end;
                     elsif Is_DynA then
                        -- External library dynamic/unconstrained array or subunit parent unconstrained-array param
                        declare
                           GSym : constant String := "@ada_g__" & QName;
                           AR   : Unbounded_String;
                        begin
                           if Is_Disp then
                              Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                           else
                              Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "@__ada_arr_desc", Target_Arr_Desc_Align (Ctx)));
                           end if;
                           AR := To_Unbounded_String (Emit_Sym_Addr (Ctx, GSym, Is_Disp, "egda"));
                           Emit_Unpack_Arr_Desc (Ctx, To_String (AR), ATy, Res);
                           Res.Align := TI.Align;
                           return Res;
                        end;
                     elsif Is_SubpP and then (TI.Kind = TK_Record or else TI.Kind = TK_Constrained_Array) then
                        -- Subunit accessing parent subprogram's composite formal parameter (display ptr)
                        declare
                           GSym : constant String := "@ada_g__" & QName;
                           AR   : Unbounded_String;
                           LP   : constant String := Next_Reg (Ctx.E, "egpp");
                        begin
                           Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                           AR := To_Unbounded_String (Emit_Sym_Addr (Ctx, GSym, True, "egpa"));
                           Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (AR) & ", align " & Al_Ptr (Ctx));
                           Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (LP);
                           Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ATy; Res.Align := TI.Align;
                           return Res;
                        end;
                     elsif (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
                       and then not Is_Void_Tree (D (SM_ADDRESS, Def))
                     then
                        -- External library object with explicit `for X use at Addr;` clause
                        declare
                           GSym : constant String := "@ada_aptr__" & QName;
                           AR   : constant String := Next_Reg (Ctx.E, "egaa");
                           LP   : constant String := Next_Reg (Ctx.E, "egap");
                        begin
                           Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "ptr", Target_Ptr_Align (Ctx)));
                           Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                           Emit_Inst (Ctx.E, LP & " = load.ptr " & AR & ", align " & Al_Ptr (Ctx));
                           Res.Kind     := EK_Addr;
                           Res.Reg      := To_Unbounded_String (LP);
                           Res.Pir_Type := TI.Pir_Type;
                           Res.Ada_Type := ATy;
                           Res.Align    := TI.Align;
                           return Res;
                        end;
                     else
                        declare
                           GSym : constant String := "@ada_g__" & QName;
                           AR   : Unbounded_String;
                        begin
                           if Is_Disp then
                              Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                           else
                              Add_Global_Decl (Ctx.E, GSym,
                                Format_Extern_Data (GSym, To_String (TI.Pir_Type), TI.Align));
                           end if;
                           AR := To_Unbounded_String (Emit_Sym_Addr (Ctx, GSym, Is_Disp, "ega"));
                           Res.Kind     := EK_Addr;
                           Res.Reg      := AR;
                           Res.Pir_Type := TI.Pir_Type;
                           Res.Ada_Type := ATy;
                           Res.Align    := TI.Align;
                           return Res;
                        end;
                     end if;
                  end;
               end if;
            end;

         when DN_SELECTED =>
            declare
               Pfx   : constant TREE := D (AS_NAME, Node);
               Des   : TREE := D (AS_DESIGNATOR, Node);
               Def   : TREE;
            begin
               while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
                  Des := D (AS_DESIGNATOR, Des);
               end loop;
               Def := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Des)));
               -- Package.Object?
               if KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID then
                  return Emit_LValue (Ctx, Des);
               end if;
               -- Record component access (with implicit access dereference if Pfx is access type!)
               declare
                  Base_LV : Expr_Val := Emit_LValue (Ctx, Pfx);
                  Rec_Ptr : Unbounded_String;
                  Rec_T   : TREE;
               begin
                  Emit_Deref_Access_Val (Ctx, Base_LV, Pfx, Unpack_Uncon_Arr => False);
                  Rec_Ptr := Base_LV.Reg;
                  Rec_T   := Subst_Resolve_Type (Ctx, Base_LV.Ada_Type);
                  declare
                     RTI : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                     CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
                     CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                     FP  : Unbounded_String;
                  begin
                     declare
                        Use_CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Def);
                     begin
                     if Field_Maps.Contains (Ctx.Fields, Use_CK) then
                        declare
                           FE : constant Field_Entry := Field_Maps.Element (Ctx.Fields, Use_CK);
                        begin
                           -- LRM 4.1.3(16) (c41304b): check active discriminant matches variant containing Def!
                           if FE.In_Union and then Ctx.Enable_Checks then
                              Cg_Expr_Composite.Emit_Variant_Check_For_Field (Ctx, To_String (Rec_Ptr), Rec_T, Def, Use_CK);
                           end if;
                           FP := To_Unbounded_String (Cg_Expr_Composite.Emit_Field_Addr (Ctx, To_String (Rec_Ptr), To_String (RTI.Pir_Type), FE, "fp"));
                        end;
                     else
                        declare
                           FP_R : constant String := Next_Reg (Ctx.E, "fp");
                        begin
                           Emit_Inst (Ctx.E,
                             FP_R & " = field_ptr " & To_String (RTI.Pir_Type) & ", " &
                             To_String (Rec_Ptr) & ", 0");
                           FP := To_Unbounded_String (FP_R);
                        end;
                     end if;
                     if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
                        -- Embedded @__ada_arr_desc inside record: unpack into EK_Slice!
                        declare
                           Field_Al : Natural := 8;
                           Desc_Al  : Natural;
                        begin
                           if Field_Maps.Contains (Ctx.Fields, Use_CK)
                             and then Field_Maps.Element (Ctx.Fields, Use_CK).Has_Explicit_Offset
                           then
                              Field_Al := 1;
                           end if;
                           Desc_Al := Max_Nat (1, Min_Nat (Field_Al, Max_Nat (1, Base_LV.Align)));
                           Emit_Unpack_Arr_Desc (Ctx, To_String (FP), CT, Res,
                             Desc_Ty => Get_Arr_Desc_Type (Ctx, CTI.NDims), Align => Desc_Al);
                        end;
                        return Res;
                     end if;
                     declare
                        Out_Align : Natural := CTI.Align;
                     begin
                        if Field_Maps.Contains (Ctx.Fields, Use_CK) then
                           Out_Align := Explicit_Field_Align (Field_Maps.Element (Ctx.Fields, Use_CK), CTI.Align);
                        end if;
                        Out_Align := Max_Nat (1, Min_Nat (Out_Align, Max_Nat (1, Base_LV.Align)));
                        Res.Kind     := EK_Addr;
                        Res.Reg      := FP;
                        Res.Pir_Type := CTI.Pir_Type;
                        Res.Ada_Type := CT;
                        Res.Align    := Out_Align;
                        Res.Rec_Ptr  := Rec_Ptr;
                        Res.Rec_Type := Rec_T;
                        return Res;
                     end;
                     end;
                  end;
               end;
            end;

         when DN_ALL =>
            declare
               Pfx   : constant Expr_Val := Emit_Expr (Ctx, D (AS_NAME, Node));
               Pfx_T : constant TREE := Subst_Resolve_Type (Ctx, Pfx.Ada_Type);
               Des_T : TREE := CONST_VOID;
               DTI   : Type_Info;
            begin
               if not Is_Void_Tree (Pfx_T) and then (KIND (Pfx_T) = DN_ACCESS or else KIND (Pfx_T) = DN_CONSTRAINED_ACCESS) then
                  Des_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T));
               end if;
               DTI := Get_Type_Info (Ctx, Des_T);
               Emit_Null_Check (Ctx, To_String (Pfx.Reg));
               if Cg_Expr_Arrays.Is_Access_To_Uncon_Array (Ctx, Pfx_T) then
                  Emit_Unpack_Arr_Desc (Ctx, To_String (Pfx.Reg), Des_T, Res);
                  return Res;
               end if;
               Res.Kind     := EK_Addr;
               Res.Reg      := Pfx.Reg;
               Res.Pir_Type := DTI.Pir_Type;
               Res.Ada_Type := Des_T;
               Res.Align    := DTI.Align;
               return Res;
            end;

         when DN_INDEXED =>
            declare
               Pfx_Node : constant TREE := D (AS_NAME, Node);
               Arr_Val  : Expr_Val;
               Arr_Ptr  : Unbounded_String;
               Arr_T    : TREE;
            begin
               if KIND (Pfx_Node) = DN_FUNCTION_CALL
                 or else KIND (Pfx_Node) = DN_NULLARY_CALL
                 or else KIND (Pfx_Node) = DN_SLICE
               then
                  Arr_Val := Emit_Expr (Ctx, Pfx_Node);
               else
                  Arr_Val := Emit_LValue (Ctx, Pfx_Node);
               end if;
               Emit_Deref_Access_Val (Ctx, Arr_Val, Pfx_Node, Unpack_Uncon_Arr => True);
               Arr_Ptr := Arr_Val.Reg;
               Arr_T   := Subst_Resolve_Type (Ctx, Arr_Val.Ada_Type);

               declare
                  ATI            : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
                  ETI            : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
                  Use_Native_Idx : constant Boolean := Target_Ptr_Bytes (Ctx) <= 4 and then not ATI.Is_Bit_Packed;
                  Idx_Ty         : constant String := A83_Strings.Sel_Str (Use_Native_Idx, "iptr", "i64");
                  Exps           : SEQ_TYPE := LIST (D (AS_EXP_S, Node));
                  Exp_N          : TREE;
                  Dim            : Natural := 0;
                  Cur_Ptr        : Unbounded_String := Arr_Ptr;
                  Bit_Acc        : Unbounded_String := Arr_Val.Bit_Idx_Reg;
                  Flat           : Unbounded_String;

                  function Dim_Bounds_Fit_I32 (D_I : Natural) return Boolean is
                     StB      : Boolean := False;
                     BLo, BHi : Integer_64 := 0;
                  begin
                     if D_I > ATI.NDims then
                        return False;
                     end if;
                     if Arr_Val.Kind /= EK_Slice and then ATI.Dims (D_I).Is_Static then
                        return ATI.Dims (D_I).First >= -2147483648 and then ATI.Dims (D_I).Last <= 2147483647;
                     end if;
                     if not Is_Void_Tree (ATI.Dims (D_I).Idx_Type) and then Is_Discrete_Type (ATI.Dims (D_I).Idx_Type) then
                        Get_Discrete_Bounds (Subst_Base_Type (Ctx, ATI.Dims (D_I).Idx_Type), StB, BLo, BHi);
                        return StB and then BLo >= -2147483648 and then BHi <= 2147483647;
                     end if;
                     return False;
                  end Dim_Bounds_Fit_I32;
               begin
                  while not IS_EMPTY (Exps) loop
                     POP (Exps, Exp_N);
                     Dim := Dim + 1;
                     declare
                        Exp_U     : TREE := Exp_N;
                        I64_U     : Unbounded_String := Null_Unbounded_String;
                        IV_Val    : Expr_Val;
                        Has_IV    : Boolean := False;
                        F_Reg     : Unbounded_String;
                        L_Reg     : Unbounded_String;
                        Off_Reg   : Unbounded_String;
                        Skip_Lo   : Boolean := not Ctx.Enable_Checks;
                        Skip_Hi   : Boolean := not Ctx.Enable_Checks;
                        Fits_I32  : Boolean := False;
                     begin
                        while not Is_Void_Tree (Exp_U) and then KIND (Exp_U) = DN_PARENTHESIZED loop
                           Exp_U := D (AS_EXP, Exp_U);
                        end loop;
                        if not Is_Void_Tree (Exp_U) and then KIND (Exp_U) = DN_USED_OBJECT_ID then
                           declare
                              DK : constant Unsigned_32 :=
                                Tree_Key (Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Exp_U))));
                           begin
                              if Var_Maps.Contains (Ctx.Vars, DK) then
                                 declare
                                    IVar : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
                                 begin
                                    if Length (IVar.Loop_I64_Reg) > 0 and then IVar.Owner_Subp = Ctx.Cur_Subp_Key then
                                       I64_U := IVar.Loop_I64_Reg;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                        if Length (I64_U) = 0 then
                           IV_Val := Emit_Expr (Ctx, Exp_N);
                           Has_IV := True;
                        end if;

                        if not (Skip_Lo and then Skip_Hi) then
                           if Arr_Val.Kind /= EK_Slice
                             and then Dim <= ATI.NDims and then ATI.Dims (Dim).Is_Static
                           then
                              declare
                                 Has_R    : Boolean;
                                 ELo, EHi : Integer_64;
                              begin
                                 Infer_Static_Int_Range (Ctx, Exp_N, Has_R, ELo, EHi);
                                 if Has_R then
                                    if ELo >= ATI.Dims (Dim).First then
                                       Skip_Lo := True;
                                    end if;
                                    if EHi <= ATI.Dims (Dim).Last then
                                       Skip_Hi := True;
                                    end if;
                                 end if;
                              end;
                           end if;
                           if (not Skip_Lo or else not Skip_Hi) and then KIND (Exp_N) = DN_USED_OBJECT_ID then
                              declare
                                 Pfx_K : constant Unsigned_32 := Extract_Immut_Arr_Key (Ctx, Pfx_Node);
                                 DK    : constant Unsigned_32 :=
                                   Tree_Key (Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Exp_N))));
                              begin
                                 if Pfx_K /= 0 and then Var_Maps.Contains (Ctx.Vars, DK) then
                                    declare
                                       IVar : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
                                    begin
                                       if IVar.Lo_Arr_Key = Pfx_K and then IVar.Lo_Arr_Dim = Dim then
                                          Skip_Lo := True;
                                       end if;
                                       if IVar.Hi_Arr_Key = Pfx_K and then IVar.Hi_Arr_Dim = Dim then
                                          Skip_Hi := True;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
                        end if;

                        if Target_Ptr_Bytes (Ctx) <= 4 and then Has_IV and then Dim_Bounds_Fit_I32 (Dim) then
                           declare
                              IV_PT : constant String := To_String (IV_Val.Pir_Type);
                              IV_U  : constant Boolean := Is_Unsigned_Scalar (IV_Val.Ada_Type, IV_PT);
                           begin
                              if IV_PT = "i8" or else IV_PT = "i16"
                                or else (IV_PT = "i32" and then not IV_U)
                              then
                                 Fits_I32 := True;
                              end if;
                           end;
                        end if;

                        if Fits_I32 then
                           -- Native 32-bit single-compare unsigned bounds check + reuse 0-based offset (zero i64 ops on 16/32-bit targets!)
                           declare
                              IV_PT     : constant String := To_String (IV_Val.Pir_Type);
                              IV_U      : constant Boolean := Is_Unsigned_Scalar (IV_Val.Ada_Type, IV_PT);
                              I32       : constant String := Emit_Int_Convert (Ctx, To_String (IV_Val.Reg), IV_PT, "i32", Is_Unsigned => IV_U);
                              Is_St_Dim : constant Boolean :=
                                Arr_Val.Kind /= EK_Slice and then Dim <= ATI.NDims and then ATI.Dims (Dim).Is_Static;
                              Off32_U   : Unbounded_String;
                           begin
                              if Is_St_Dim then
                                 declare
                                    First_V : constant Integer_64 := ATI.Dims (Dim).First;
                                    Last_V  : constant Integer_64 := ATI.Dims (Dim).Last;
                                 begin
                                    if First_V = 0 then
                                       Off32_U := To_Unbounded_String (I32);
                                    else
                                       declare
                                          OReg : constant String := Next_Reg (Ctx.E, "ioff32");
                                       begin
                                          Emit_Inst (Ctx.E, OReg & " = sub.i32 " & I32 & ", " & Img (Long_Integer (First_V)));
                                          Off32_U := To_Unbounded_String (OReg);
                                       end;
                                    end if;
                                    if not (Skip_Lo and then Skip_Hi) then
                                       if First_V > Last_V then
                                          declare
                                             AB : constant String := Next_Reg (Ctx.E, "bfail");
                                          begin
                                             Emit_Inst (Ctx.E, AB & " = const.i8 1");
                                             Emit_Check_Fail_If (Ctx, AB);
                                          end;
                                       elsif Skip_Lo then
                                          if Last_V < 2147483647 then
                                             declare
                                                C2 : constant String := Next_Reg (Ctx.E, "bhi");
                                             begin
                                                Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i32 " & I32 & ", " & Img (Long_Integer (Last_V)));
                                                Emit_Check_Fail_If (Ctx, C2);
                                             end;
                                          end if;
                                       elsif Skip_Hi then
                                          if First_V > -2147483648 then
                                             declare
                                                C1 : constant String := Next_Reg (Ctx.E, "blo");
                                             begin
                                                Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i32 " & I32 & ", " & Img (Long_Integer (First_V)));
                                                Emit_Check_Fail_If (Ctx, C1);
                                             end;
                                          end if;
                                       elsif First_V > -2147483648 or else Last_V < 2147483647 then
                                          declare
                                             Span_U : constant Unsigned_64 := U64_Mod (Last_V) - U64_Mod (First_V);
                                             Bad    : constant String := Next_Reg (Ctx.E, "bbad");
                                          begin
                                             Emit_Inst (Ctx.E, Bad & " = cmp_gt_u.i32 " & To_String (Off32_U) & ", " &
                                               Cg_Expr_Checks.Format_U64_Imm_For_Pir (Span_U));
                                             Emit_Check_Fail_If (Ctx, Bad);
                                          end;
                                       end if;
                                    end if;
                                 end;
                              else
                                 declare
                                    F32_U : Unbounded_String;
                                    L32_U : Unbounded_String;
                                    OReg  : constant String := Next_Reg (Ctx.E, "ioff32");
                                 begin
                                    Get_Array_Dim_Bounds (Ctx, Arr_Val, Dim, F_Reg, L_Reg);
                                    F32_U := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F_Reg), "i64", "i32"));
                                    Emit_Inst (Ctx.E, OReg & " = sub.i32 " & I32 & ", " & To_String (F32_U));
                                    Off32_U := To_Unbounded_String (OReg);
                                    if not (Skip_Lo and then Skip_Hi) then
                                       if not Skip_Hi then
                                          L32_U := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L_Reg), "i64", "i32"));
                                       end if;
                                       if Skip_Lo then
                                          declare
                                             C2 : constant String := Next_Reg (Ctx.E, "bhi");
                                          begin
                                             Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i32 " & I32 & ", " & To_String (L32_U));
                                             Emit_Check_Fail_If (Ctx, C2);
                                          end;
                                       elsif Skip_Hi then
                                          declare
                                             C1 : constant String := Next_Reg (Ctx.E, "blo");
                                          begin
                                             Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i32 " & I32 & ", " & To_String (F32_U));
                                             Emit_Check_Fail_If (Ctx, C1);
                                          end;
                                       else
                                          declare
                                             Span  : constant String := Next_Reg (Ctx.E, "bspn");
                                             Empty : constant String := Next_Reg (Ctx.E, "bemp");
                                             Oob   : constant String := Next_Reg (Ctx.E, "boob");
                                             Bad   : constant String := Next_Reg (Ctx.E, "bbad");
                                          begin
                                             Emit_Inst (Ctx.E, Span  & " = sub.i32 " & To_String (L32_U) & ", " & To_String (F32_U));
                                             Emit_Inst (Ctx.E, Empty & " = cmp_gt_s.i32 " & To_String (F32_U) & ", " & To_String (L32_U));
                                             Emit_Inst (Ctx.E, Oob   & " = cmp_gt_u.i32 " & OReg & ", " & Span);
                                             Emit_Inst (Ctx.E, Bad   & " = or.i8 " & Empty & ", " & Oob);
                                             Emit_Check_Fail_If (Ctx, Bad);
                                          end;
                                       end if;
                                    end if;
                                 end;
                              end if;
                              if Use_Native_Idx then
                                 declare
                                    OP : constant String := Next_Reg (Ctx.E, "ioffp");
                                 begin
                                    Emit_Inst (Ctx.E, OP & " = icvt_u.iptr " & To_String (Off32_U));
                                    Off_Reg := To_Unbounded_String (OP);
                                 end;
                              else
                                 declare
                                    O64 : constant String := Next_Reg (Ctx.E, "ioff64");
                                 begin
                                    Emit_Inst (Ctx.E, O64 & " = zext.i64 " & To_String (Off32_U));
                                    Off_Reg := To_Unbounded_String (O64);
                                 end;
                              end if;
                           end;
                        else
                           if Has_IV then
                              declare
                                 IV_U : constant Boolean := Is_Unsigned_Scalar (IV_Val.Ada_Type, To_String (IV_Val.Pir_Type));
                              begin
                                 I64_U := To_Unbounded_String
                                   (Emit_Int_Convert (Ctx, To_String (IV_Val.Reg), To_String (IV_Val.Pir_Type), "i64", Is_Unsigned => IV_U));
                              end;
                           end if;
                           declare
                              I64       : constant String := To_String (I64_U);
                              Is_St_Dim : constant Boolean :=
                                Arr_Val.Kind /= EK_Slice and then Dim <= ATI.NDims and then ATI.Dims (Dim).Is_Static;
                              Off64_U   : Unbounded_String;
                           begin
                              if Is_St_Dim then
                                 declare
                                    First_V : constant Integer_64 := ATI.Dims (Dim).First;
                                    Last_V  : constant Integer_64 := ATI.Dims (Dim).Last;
                                 begin
                                    if First_V = 0 then
                                       Off64_U := To_Unbounded_String (I64);
                                    else
                                       declare
                                          OReg : constant String := Next_Reg (Ctx.E, "ioff64");
                                       begin
                                          Emit_Inst (Ctx.E, OReg & " = sub.i64 " & I64 & ", " & Img (Long_Integer (First_V)));
                                          Off64_U := To_Unbounded_String (OReg);
                                       end;
                                    end if;
                                    if not (Skip_Lo and then Skip_Hi) then
                                       if First_V > Last_V then
                                          declare
                                             AB : constant String := Next_Reg (Ctx.E, "bfail");
                                          begin
                                             Emit_Inst (Ctx.E, AB & " = const.i8 1");
                                             Emit_Check_Fail_If (Ctx, AB);
                                          end;
                                       elsif Skip_Lo then
                                          if Last_V < Integer_64'Last then
                                             declare
                                                C2 : constant String := Next_Reg (Ctx.E, "bhi");
                                             begin
                                                Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & I64 & ", " & Img (Long_Integer (Last_V)));
                                                Emit_Check_Fail_If (Ctx, C2);
                                             end;
                                          end if;
                                       elsif Skip_Hi then
                                          if First_V > Integer_64'First then
                                             declare
                                                C1 : constant String := Next_Reg (Ctx.E, "blo");
                                             begin
                                                Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & I64 & ", " & Img (Long_Integer (First_V)));
                                                Emit_Check_Fail_If (Ctx, C1);
                                             end;
                                          end if;
                                       elsif First_V > Integer_64'First or else Last_V < Integer_64'Last then
                                          declare
                                             Span_U : constant Unsigned_64 := U64_Mod (Last_V) - U64_Mod (First_V);
                                             Bad    : constant String := Next_Reg (Ctx.E, "bbad");
                                          begin
                                             Emit_Inst (Ctx.E, Bad & " = cmp_gt_u.i64 " & To_String (Off64_U) & ", " &
                                               Cg_Expr_Checks.Format_U64_Imm_For_Pir (Span_U));
                                             Emit_Check_Fail_If (Ctx, Bad);
                                          end;
                                       end if;
                                    end if;
                                 end;
                              else
                                 Get_Array_Dim_Bounds (Ctx, Arr_Val, Dim, F_Reg, L_Reg);
                                 declare
                                    OReg : constant String := Next_Reg (Ctx.E, "ioff64");
                                 begin
                                    Emit_Inst (Ctx.E, OReg & " = sub.i64 " & I64 & ", " & To_String (F_Reg));
                                    Off64_U := To_Unbounded_String (OReg);
                                    if not (Skip_Lo and then Skip_Hi) then
                                       if Skip_Lo then
                                          declare
                                             C2 : constant String := Next_Reg (Ctx.E, "bhi");
                                          begin
                                             Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & I64 & ", " & To_String (L_Reg));
                                             Emit_Check_Fail_If (Ctx, C2);
                                          end;
                                       elsif Skip_Hi then
                                          declare
                                             C1 : constant String := Next_Reg (Ctx.E, "blo");
                                          begin
                                             Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & I64 & ", " & To_String (F_Reg));
                                             Emit_Check_Fail_If (Ctx, C1);
                                          end;
                                       else
                                          declare
                                             Span  : constant String := Next_Reg (Ctx.E, "bspn");
                                             Empty : constant String := Next_Reg (Ctx.E, "bemp");
                                             Oob   : constant String := Next_Reg (Ctx.E, "boob");
                                             Bad   : constant String := Next_Reg (Ctx.E, "bbad");
                                          begin
                                             Emit_Inst (Ctx.E, Span  & " = sub.i64 " & To_String (L_Reg) & ", " & To_String (F_Reg));
                                             Emit_Inst (Ctx.E, Empty & " = cmp_gt_s.i64 " & To_String (F_Reg) & ", " & To_String (L_Reg));
                                             Emit_Inst (Ctx.E, Oob   & " = cmp_gt_u.i64 " & OReg & ", " & Span);
                                             Emit_Inst (Ctx.E, Bad   & " = or.i8 " & Empty & ", " & Oob);
                                             Emit_Check_Fail_If (Ctx, Bad);
                                          end;
                                       end if;
                                    end if;
                                 end;
                              end if;
                              if Use_Native_Idx then
                                 -- Post-bounds-check delta (I - First) is non-negative and fits in native iptr!
                                 declare
                                    OP : constant String := Next_Reg (Ctx.E, "ioffp");
                                 begin
                                    Emit_Inst (Ctx.E, OP & " = icvt_u.iptr " & To_String (Off64_U));
                                    Off_Reg := To_Unbounded_String (OP);
                                 end;
                              else
                                 Off_Reg := Off64_U;
                              end if;
                           end;
                        end if;

                        if Dim < ATI.NDims then
                           -- Advance base pointer (or bit offset for bit-packed Boolean arrays) by row stride
                           declare
                              All_St : Boolean;
                              Prod   : Integer_64;
                              Off_S  : constant String := To_String (Off_Reg);
                           begin
                              Cg_Expr_Arrays.Static_Array_Total_Elems (ATI, Prod, All_St, Start_Dim => Dim + 1);
                              if All_St then
                                 declare
                                    R_Off : constant String := Next_Reg (Ctx.E, "roff");
                                 begin
                                    Emit_Inst (Ctx.E, R_Off & " = mul." & Idx_Ty & " " & Off_S & ", " & Img (Long_Integer (Prod)));
                                    if ATI.Is_Bit_Packed then
                                       if Length (Bit_Acc) = 0 then
                                          Bit_Acc := To_Unbounded_String (R_Off);
                                       else
                                          declare
                                             BA2 : constant String := Next_Reg (Ctx.E, "bacc");
                                          begin
                                             Emit_Inst (Ctx.E, BA2 & " = add.i64 " & To_String (Bit_Acc) & ", " & R_Off);
                                             Bit_Acc := To_Unbounded_String (BA2);
                                          end;
                                       end if;
                                    else
                                       Cur_Ptr := To_Unbounded_String (Emit_Elem_Ptr (Ctx, ETI, To_String (Cur_Ptr), R_Off, Idx_Ty => Idx_Ty));
                                    end if;
                                 end;
                              else
                                 declare
                                    S_Acc : Unbounded_String := Off_Reg;
                                 begin
                                    for Sub_D in Dim + 1 .. ATI.NDims loop
                                       declare
                                          SF, SL : Unbounded_String;
                                          L_Str  : Unbounded_String;
                                          Ml     : constant String := Next_Reg (Ctx.E, "fmul");
                                       begin
                                          Get_Array_Dim_Bounds (Ctx, Arr_Val, Sub_D, SF, SL);
                                          if Use_Native_Idx then
                                             L_Str := To_Unbounded_String
                                               (Cg_Expr_Arrays.Emit_Dim_Len_Iptr
                                                 (Ctx, To_String (SF), To_String (SL),
                                                  Bounds_Fit_I32 => Dim_Bounds_Fit_I32 (Sub_D)));
                                          else
                                             L_Str := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
                                          end if;
                                          Emit_Inst (Ctx.E, Ml & " = mul." & Idx_Ty & " " & To_String (S_Acc) & ", " & To_String (L_Str));
                                          S_Acc := To_Unbounded_String (Ml);
                                       end;
                                    end loop;
                                    if ATI.Is_Bit_Packed then
                                       if Length (Bit_Acc) = 0 then
                                          Bit_Acc := S_Acc;
                                       else
                                          declare
                                             BA2 : constant String := Next_Reg (Ctx.E, "bacc");
                                          begin
                                             Emit_Inst (Ctx.E, BA2 & " = add.i64 " & To_String (Bit_Acc) & ", " & To_String (S_Acc));
                                             Bit_Acc := To_Unbounded_String (BA2);
                                          end;
                                       end if;
                                    else
                                       Cur_Ptr := To_Unbounded_String (Emit_Elem_Ptr (Ctx, ETI, To_String (Cur_Ptr), To_String (S_Acc), Idx_Ty => Idx_Ty));
                                    end if;
                                 end;
                              end if;
                           end;
                        else
                           Flat := Off_Reg;
                        end if;
                     end;
                  end loop;

                  if ATI.Is_Bit_Packed then
                     declare
                        Fin_Bit : Unbounded_String := Flat;
                        PW_B    : Natural := 0;
                     begin
                        if Length (Bit_Acc) > 0 then
                           declare
                              BF : constant String := Next_Reg (Ctx.E, "bfin");
                           begin
                              Emit_Inst (Ctx.E, BF & " = add.i64 " & To_String (Bit_Acc) & ", " & To_String (Flat));
                              Fin_Bit := To_Unbounded_String (BF);
                           end;
                        elsif Arr_Val.Kind /= EK_Slice then
                           PW_B := Small_Packed_Word_Bytes (Ctx, ATI);
                        end if;
                        Res.Kind          := EK_Addr;
                        Res.Reg           := Cur_Ptr;
                        Res.Pir_Type      := ETI.Pir_Type;
                        Res.Ada_Type      := ATI.Elem_Type;
                        if PW_B > 0 then
                           Res.Align := Max_Nat (1, Arr_Val.Align);
                        else
                           Res.Align := 1;
                        end if;
                        Res.Is_Bit_Packed := True;
                        Res.Bit_Idx_Reg   := Fin_Bit;
                        Res.Packed_Word_B := PW_B;
                        return Res;
                     end;
                  end if;

                  declare
                     EP : constant String := Emit_Elem_Ptr (Ctx, ETI, To_String (Cur_Ptr), To_String (Flat), Idx_Ty => Idx_Ty);
                  begin
                     if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
                        Emit_Unpack_Arr_Desc (Ctx, EP, ATI.Elem_Type, Res,
                          Desc_Ty => Get_Arr_Desc_Type (Ctx, ETI.NDims),
                          Align   => Max_Nat (1, Min_Nat (Target_Arr_Desc_Align (Ctx), Arr_Val.Align)));
                        return Res;
                     end if;
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (EP);
                     Res.Pir_Type := ETI.Pir_Type;
                     Res.Ada_Type := ATI.Elem_Type;
                     Res.Align    := Max_Nat (1, Min_Nat (ETI.Align, Max_Nat (1, Arr_Val.Align)));
                     return Res;
                  end;
               end;
            end;

         when DN_SLICE =>
            declare
               Pfx_Node : constant TREE := D (AS_NAME, Node);
               Pfx_Val  : Expr_Val;
               Arr_Ptr  : Unbounded_String;
               Arr_T    : TREE;
               Rng_T, Lo_R, Hi_R : Unbounded_String;
               AF_R, AL_R : Unbounded_String;
            begin
               if KIND (Pfx_Node) = DN_FUNCTION_CALL
                 or else KIND (Pfx_Node) = DN_NULLARY_CALL
                 or else KIND (Pfx_Node) = DN_SLICE
               then
                  Pfx_Val := Emit_Expr (Ctx, Pfx_Node);
               else
                  Pfx_Val := Emit_LValue (Ctx, Pfx_Node);
               end if;
               Emit_Deref_Access_Val (Ctx, Pfx_Val, Pfx_Node, Unpack_Uncon_Arr => True);
               Arr_Ptr := Pfx_Val.Reg;
               Arr_T   := Subst_Resolve_Type (Ctx, Pfx_Val.Ada_Type);
               declare
                  ATI : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
                  ETI : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
                  DR_S      : constant TREE := D (AS_DISCRETE_RANGE, Node);
                  Rng_Ada_T : TREE := CONST_VOID;
               begin
               if ATI.NDims >= 1 then
                  Rng_Ada_T := ATI.Dims (1).Idx_Type;
               end if;
               if not Is_Void_Tree (DR_S) then
                  if KIND (DR_S) = DN_RANGE and then not Is_Void_Tree (D (AS_EXP1, DR_S))
                    and then KIND (D (AS_EXP1, DR_S)) in CLASS_EXP
                  then
                     Rng_Ada_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, D (AS_EXP1, DR_S)));
                  elsif KIND (DR_S) = DN_DISCRETE_SUBTYPE then
                     declare
                        SI  : constant TREE := D (AS_SUBTYPE_INDICATION, DR_S);
                        Def : TREE;
                     begin
                        if not Is_Void_Tree (SI) and then KIND (SI) = DN_SUBTYPE_INDICATION then
                           Def := Get_Name_Defn (D (AS_NAME, SI));
                        else
                           Def := Get_Name_Defn (SI);
                        end if;
                        if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME then
                           Rng_Ada_T := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Def));
                        end if;
                     end;
                  end if;
               end if;
               Emit_Discrete_Range (Ctx, DR_S, Rng_T, Lo_R, Hi_R);
               declare
                  Lo64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Rng_T), Rng_Ada_T);
                  Hi64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Rng_T), Rng_Ada_T);
               begin
                  Get_Array_Dim_Bounds (Ctx, Pfx_Val, 1, AF_R, AL_R);

                  if Ctx.Enable_Checks then
                     -- Non-empty slice check in 64-bit signed space
                     declare
                        Non_Empty : constant String := Next_Reg (Ctx.E, "sne");
                        C1        : constant String := Next_Reg (Ctx.E, "slo");
                        C2        : constant String := Next_Reg (Ctx.E, "shi");
                        Oob       : constant String := Next_Reg (Ctx.E, "soob");
                        Bad       : constant String := Next_Reg (Ctx.E, "sbad");
                     begin
                        Emit_Inst (Ctx.E, Non_Empty & " = cmp_le_s.i64 " & Lo64 & ", " & Hi64);
                        Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & Lo64 & ", " & To_String (AF_R));
                        Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & Hi64 & ", " & To_String (AL_R));
                        Emit_Inst (Ctx.E, Oob & " = or.i8 " & C1 & ", " & C2);
                        Emit_Inst (Ctx.E, Bad & " = and.i8 " & Non_Empty & ", " & Oob);
                        Emit_Check_Fail_If (Ctx, Bad);
                     end;
                  end if;

                  declare
                     Off64 : constant String := Next_Reg (Ctx.E, "soff64");
                  begin
                     Emit_Inst (Ctx.E, Off64 & " = sub.i64 " & Lo64 & ", " & To_String (AF_R));
                     if ATI.Is_Bit_Packed then
                        declare
                           Bit_Off : Unbounded_String := To_Unbounded_String (Off64);
                        begin
                           if Length (Pfx_Val.Bit_Idx_Reg) > 0 then
                              declare
                                 BO2 : constant String := Next_Reg (Ctx.E, "sbo2");
                              begin
                                 Emit_Inst (Ctx.E, BO2 & " = add.i64 " & To_String (Pfx_Val.Bit_Idx_Reg) & ", " & Off64);
                                 Bit_Off := To_Unbounded_String (BO2);
                              end;
                           end if;
                           Res.Kind           := EK_Slice;
                           Res.Reg            := Pfx_Val.Reg;
                           Res.Pir_Type       := To_Unbounded_String ("ptr");
                           Res.Ada_Type       := Base_Type_Spec (Arr_T);
                           Res.Align          := 1;
                           Res.NDims          := 1;
                           Res.First_Regs (1) := To_Unbounded_String (Lo64);
                           Res.Last_Regs (1)  := To_Unbounded_String (Hi64);
                           Res.Is_Bit_Packed  := True;
                           Res.Bit_Idx_Reg    := Bit_Off;
                           return Res;
                        end;
                     end if;
                     declare
                        SP2 : constant String := Emit_Elem_Ptr (Ctx, ETI, To_String (Pfx_Val.Reg), Off64);
                     begin
                        Res.Kind           := EK_Slice;
                        Res.Reg            := To_Unbounded_String (SP2);
                        Res.Pir_Type       := To_Unbounded_String ("ptr");
                        Res.Ada_Type       := Base_Type_Spec (Arr_T);
                        Res.Align          := Max_Nat (1, Min_Nat (ETI.Align, Max_Nat (1, Pfx_Val.Align)));
                        Res.NDims          := 1;
                        Res.First_Regs (1) := To_Unbounded_String (Lo64);
                        Res.Last_Regs (1)  := To_Unbounded_String (Hi64);
                        return Res;
                     end;
                  end;
               end;
               end;
            end;

         when DN_PARENTHESIZED =>
            return Emit_LValue (Ctx, D (AS_EXP, Node));

         when DN_CONVERSION =>
            -- View conversion on composite/array lvalue (LRM 4.6 / 6.4.1)
            declare
               ET  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
            begin
               -- Avoid double-evaluating AS_EXP for non-composite conversions!
               if (ETI.Kind /= TK_Constrained_Array and then ETI.Kind /= TK_Unconstrained_Array and then ETI.Kind /= TK_Record) then
                  return Emit_Expr (Ctx, Node);
               end if;
               declare
                  Inner : constant Expr_Val := Emit_LValue (Ctx, D (AS_EXP, Node));
               begin
                  return Emit_Composite_Conversion (Ctx, Inner, ET);
               end;
            end;

         when others =>
            return Emit_Expr (Ctx, Node);
      end case;
   end Emit_LValue;

   function Needs_Record_Rep_Conv
     (Ctx   : Context;
      Src_T : TREE;
      Dst_T : TREE) return Boolean
   is
      Src_BR : constant TREE := Subst_Base_Type (Ctx, Src_T);
      Dst_BR : constant TREE := Subst_Base_Type (Ctx, Dst_T);
   begin
      if Is_Void_Tree (Src_BR) or else Is_Void_Tree (Dst_BR)
        or else KIND (Src_BR) /= DN_RECORD or else KIND (Dst_BR) /= DN_RECORD
        or else Src_BR = Dst_BR
      then
         return False;
      end if;
      return not Is_Void_Tree (D (SM_REPRESENTATION, Src_BR))
        or else not Is_Void_Tree (D (SM_REPRESENTATION, Dst_BR))
        or else Get_Type_Info (Ctx, Src_BR).Byte_Size /= Get_Type_Info (Ctx, Dst_BR).Byte_Size;
   end Needs_Record_Rep_Conv;

   function Emit_String_Literal_Expr
     (Ctx               : Context;
      Node              : TREE;
      Target_Type       : TREE;
      Has_Target_Bounds : Boolean := False;
      Tgt_Lo            : String := "";
      Tgt_Hi            : String := "") return Expr_Val
   is
      Res : Expr_Val;
      Raw  : constant String := Sym_Name (Node);
      Text : constant String := Decode_Ada_String_Lit (Raw);
      Len  : constant Natural := Text'Length;
      Sym  : constant String := "@__ada_str_" & Img (Next_Sym_Id (Ctx.E));
      AR   : constant String := Next_Reg (Ctx.E, "sp");
      ET   : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
   begin
      if not Is_Void_Tree (Target_Type) then
         declare
            TT : constant TREE := Subst_Resolve_Type (Ctx, Target_Type);
         begin
            if Is_Void_Tree (ET)
              or else (not Is_Void_Tree (TT) and then KIND (TT) = DN_CONSTRAINED_ARRAY
                       and then KIND (Resolve_Type_Spec (ET)) /= DN_CONSTRAINED_ARRAY)
            then
               ET := TT;
            end if;
         end;
      end if;
      declare
         ATI        : Type_Info;
         Comp_T     : TREE := CONST_VOID;
         Comp_BT    : TREE := CONST_VOID;
         Comp_TI    : Type_Info;
         Elem_Bytes : Natural := 1;
      begin
         if not Is_Void_Tree (ET) then
            ATI := Get_Type_Info (Ctx, ET);
         end if;
         if ATI.Kind = TK_Constrained_Array or else ATI.Kind = TK_Unconstrained_Array then
            Comp_T := ATI.Elem_Type;
         end if;
         Comp_BT := Resolve_Type_Spec (Base_Type_Spec (Comp_T));
         if not Is_Void_Tree (Comp_T) then
            Comp_TI := Get_Type_Info (Ctx, Comp_T);
            if Comp_TI.Byte_Size = 1 or else Comp_TI.Byte_Size = 2
              or else Comp_TI.Byte_Size = 4 or else Comp_TI.Byte_Size = 8
            then
               Elem_Bytes := Comp_TI.Byte_Size;
            end if;
         end if;
      declare
         type Byte_Arr is array (Positive range <>) of Natural;
         Mapped       : Byte_Arr (1 .. Len * Elem_Bytes) := (others => 0);
         Out_Of_Range : Boolean := False;

         procedure Put_Elem_Bytes (Idx : Positive; Val : Integer_64) is
            U : Unsigned_64 := U64_Mod (Val);
            Base : constant Natural := (Idx - 1) * Elem_Bytes;
         begin
            for B in 1 .. Elem_Bytes loop
               Mapped (Base + B) := Natural (U32_And (U.Lo, 16#FF#));
               U := Shift_Right (U, 8);
            end loop;
         end Put_Elem_Bytes;

         function Escape_Mapped_Bytes return String is
            Hex : constant String := "0123456789abcdef";
            Buf : Unbounded_String;
            Code : Natural;
         begin
            for I in Mapped'Range loop
               Code := Mapped (I);
               if Code = 34 then
                  Append (Buf, "\""");
               elsif Code = 92 then
                  Append (Buf, "\\");
               elsif Code = 10 then
                  Append (Buf, "\n");
               elsif Code = 13 then
                  Append (Buf, "\r");
               elsif Code = 9 then
                  Append (Buf, "\t");
               elsif Code = 0 then
                  Append (Buf, "\0");
               elsif Code >= 32 and then Code <= 126 then
                  Append (Buf, Character'Val (Code));
               else
                  Append (Buf, "\x" & Hex (Code / 16 + 1) & Hex (Code mod 16 + 1));
               end if;
            end loop;
            return To_String (Buf);
         end Escape_Mapped_Bytes;
      begin
         if Elem_Bytes = 1 then
            for I in 1 .. Len loop
               Mapped (I) := Character'Pos (Text (Text'First + I - 1));
            end loop;
         else
            for I in 1 .. Len loop
               Put_Elem_Bytes (I, Integer_64 (Character'Pos (Text (Text'First + I - 1))));
            end loop;
         end if;
         -- Check user-defined character enum mapping & component subtype bounds (c42006a, P3-3.17, P6-W4.8)
         if not Is_Void_Tree (Comp_BT) and then KIND (Comp_BT) = DN_ENUMERATION then
            declare
               Is_Std_Char : constant Boolean := Is_Character_Type (Comp_BT) and then Sym_Name (D (XD_SOURCE_NAME, Comp_BT)) = "CHARACTER";
               C_St : Boolean := False;
               C_Lo, C_Hi : Integer_64 := 0;
            begin
               Get_Discrete_Bounds (Comp_T, C_St, C_Lo, C_Hi);
               for I in 1 .. Len loop
                  declare
                     Ch  : constant Character := Text (Text'First + I - 1);
                     Pos : Integer_64 := Integer_64 (Character'Pos (Ch));
                  begin
                     if not Is_Std_Char then
                        -- Look up character literal in SM_LITERAL_S
                        declare
                           Lits : SEQ_TYPE := LIST (D (SM_LITERAL_S, Comp_BT));
                           Lit  : TREE;
                           Found : Boolean := False;
                           Target_Lit : constant String := "'" & Ch & "'";
                        begin
                           while not IS_EMPTY (Lits) loop
                              POP (Lits, Lit);
                              if KIND (Lit) = DN_CHARACTER_ID and then Sym_Name (Lit) = Target_Lit then
                                 Pos := Integer_64 (DI (SM_POS, Lit));
                                 Found := True;
                                 exit;
                              end if;
                           end loop;
                           if Found then
                              declare
                                 Rep_BT  : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Comp_T);
                                 Store_V : Integer_64 := Pos;
                              begin
                                 if not Is_Void_Tree (Rep_BT) then
                                    declare
                                       RLs : SEQ_TYPE := LIST (D (SM_LITERAL_S, Rep_BT));
                                       RL  : TREE;
                                    begin
                                       while not IS_EMPTY (RLs) loop
                                          POP (RLs, RL);
                                          if Integer_64 (DI (SM_POS, RL)) = Pos and then Has_Static_Val (D (SM_REP, RL)) then
                                             Store_V := Eval_Int64 (D (SM_REP, RL));
                                             exit;
                                          end if;
                                       end loop;
                                    end;
                                 end if;
                                 if Elem_Bytes = 1 and then (Store_V < -128 or else Store_V > 255) then
                                    Out_Of_Range := True;
                                 else
                                    Put_Elem_Bytes (I, Store_V);
                                 end if;
                              end;
                           else
                              Out_Of_Range := True;
                           end if;
                        end;
                     end if;
                     if C_St then
                        if Pos < C_Lo or else Pos > C_Hi then
                           Out_Of_Range := True;
                        end if;
                     elsif Ctx.Enable_Checks and then not Out_Of_Range then
                        -- P3-3.17: Dynamic character component subtype bounds check!
                        declare
                           CPT : constant String := To_String (Comp_TI.Pir_Type);
                           CR  : constant String := Emit_Int_Const (Ctx, Pos, CPT, "slc");
                        begin
                           Emit_Range_Check (Ctx, CR, CPT, Comp_T);
                        end;
                     end if;
                  end;
               end loop;
               if Ctx.Enable_Checks and then Out_Of_Range then
                  Emit_Always_Raise (Ctx, Prefix => "sl_u");
               end if;
            end;
         end if;

         declare
            Pad_Buf : Unbounded_String;
         begin
            for B in 1 .. Elem_Bytes loop
               Append (Pad_Buf, "\0");
            end loop;
            Add_Data_Decl (Ctx.E, Sym,
              Format_Rodata_Bytes ("", Sym,
                """" & Escape_Mapped_Bytes & To_String (Pad_Buf) & """", Elem_Bytes));
         end;
         Emit_Inst (Ctx.E, AR & " = addr " & Sym);

         declare
            Idx_T : TREE := CONST_VOID;
            Idx_Lo, Idx_Hi : Unbounded_String;
            F_R : Unbounded_String;
            L_R : Unbounded_String;
         begin
            if (ATI.Kind = TK_Constrained_Array or else ATI.Kind = TK_Unconstrained_Array) and then ATI.NDims = 1 then
               Idx_T := ATI.Dims (1).Idx_Type;
            end if;
            if not Is_Void_Tree (Idx_T) and then Expr_Has_Unbound_Discr (Ctx, Idx_T) then
               declare
                  BTI : constant Type_Info := Get_Type_Info (Ctx, Base_Type_Spec (ET));
               begin
                  if (BTI.Kind = TK_Constrained_Array or else BTI.Kind = TK_Unconstrained_Array) and then BTI.NDims >= 1 then
                     Idx_T := BTI.Dims (1).Idx_Type;
                  else
                     Idx_T := CONST_VOID;
                  end if;
               end;
            end if;
            if Has_Target_Bounds then
               F_R := To_Unbounded_String (Tgt_Lo);
               L_R := To_Unbounded_String
                 (Cg_Expr_Arrays.Emit_Range_End_Checked_I64 (Ctx, Tgt_Lo, Integer_64 (Len), Tgt_Hi, Idx_T));
            elsif not Is_Void_Tree (Idx_T) then
               Emit_Index_Bounds (Ctx, Idx_T, Idx_Lo, Idx_Hi);
               F_R := Idx_Lo;
               L_R := To_Unbounded_String
                 (Cg_Expr_Arrays.Emit_Range_End_Checked_I64 (Ctx, To_String (Idx_Lo), Integer_64 (Len), To_String (Idx_Hi), Idx_T));
            else
               declare
                  FR0 : constant String := Next_Reg (Ctx.E, "sf");
                  LR0 : constant String := Next_Reg (Ctx.E, "sl");
               begin
                  Emit_Inst (Ctx.E, FR0 & " = const.i64 1");
                  Emit_Inst (Ctx.E, LR0 & " = const.i64 " & Img (Len));
                  F_R := To_Unbounded_String (FR0);
                  L_R := To_Unbounded_String (LR0);
               end;
            end if;
            Res.Kind           := EK_Slice;
            Res.Reg            := To_Unbounded_String (AR);
            Res.Pir_Type       := To_Unbounded_String ("ptr");
            Res.Ada_Type       := ET;
            Res.Align          := Target_Scalar_Align (Ctx, Elem_Bytes);
            Res.NDims          := 1;
            Res.First_Regs (1) := F_R;
            Res.Last_Regs (1)  := L_R;
            return Res;
         end;
      end;
      end;
   end Emit_String_Literal_Expr;

   function Emit_Conversion_Expr
     (Ctx  : Context;
      Node : TREE) return Expr_Val
   is
      Res : Expr_Val;
      ET  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
      ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
      Inner_E : constant TREE := D (AS_EXP, Node);
   begin
      -- Exact static universal_integer/universal_real conversion (e.g. Long_Float(2**100), Long_Integer(2**63))
      if ETI.Kind = TK_Scalar and then not Is_Void_Tree (Inner_E)
        and then KIND (Inner_E) in CLASS_EXP
        and then Has_Static_Val (Safe_SM_Value (Inner_E))
        and then (Is_Float_Type (ET) or else Is_Fixed_Type (ET) or else Is_Discrete_Type (ET))
      then
         declare
            In_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Inner_E));
         begin
            if not Is_Void_Tree (In_T)
              and then (KIND (In_T) = DN_UNIVERSAL_INTEGER or else KIND (In_T) = DN_UNIVERSAL_REAL or else KIND (In_T) = DN_ANY_INTEGER or else KIND (In_T) = DN_ANY_REAL)
            then
               declare
                  R_St : constant Expr_Val :=
                    Cg_Expr_Scalar.Emit_Static_Scalar_Value (Ctx, Safe_SM_Value (Inner_E), ET, ET, "ucv");
               begin
                  Emit_Range_Check (Ctx, To_String (R_St.Reg), To_String (R_St.Pir_Type), ET);
                  return R_St;
               end;
            end if;
         end;
      end if;
      -- P3-2.4: Exact __int128/u256 fixed-point multiplication/division for Fixed/Int(F1 * F2) / (F1 / F2)
      -- avoids 53-bit f64 precision loss on 64-bit fixed-point types!
      if ETI.Kind = TK_Scalar and then (Is_Fixed_Type (ET) or else Is_Discrete_Type (ET))
        and then not Is_Void_Tree (Inner_E)
      then
         declare
            U_E : TREE := Inner_E;
         begin
            while not Is_Void_Tree (U_E) and then KIND (U_E) = DN_PARENTHESIZED loop
               U_E := D (AS_EXP, U_E);
            end loop;
            if not Is_Void_Tree (U_E) and then KIND (U_E) = DN_FUNCTION_CALL then
               declare
                  FN_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, U_E))));
                  NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, U_E);
                  PL     : SEQ_TYPE;
                  A1, A2 : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP)) then
                     PL := LIST (NP);
                  else
                     PL := LIST (D (AS_GENERAL_ASSOC_S, U_E));
                  end if;
                  if not Is_Void_Tree (FN_Def) and then KIND (FN_Def) = DN_BLTN_OPERATOR_ID
                    and then (DI (SM_OPERATOR, FN_Def) = 15 or else DI (SM_OPERATOR, FN_Def) = 16)
                  then
                     if not IS_EMPTY (PL) then POP (PL, A1); end if;
                     if not IS_EMPTY (PL) then POP (PL, A2); end if;
                     if not Is_Void_Tree (A1) and then (KIND (A1) = DN_ASSOC or else KIND (A1) = DN_NAMED) then A1 := D (AS_EXP, A1); end if;
                     if not Is_Void_Tree (A2) and then (KIND (A2) = DN_ASSOC or else KIND (A2) = DN_NAMED) then A2 := D (AS_EXP, A2); end if;
                     if not Is_Void_Tree (A1) and then not Is_Void_Tree (A2)
                       and then KIND (A1) in CLASS_EXP and then KIND (A2) in CLASS_EXP
                     then
                        declare
                           T1 : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, A1));
                           T2 : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, A2));
                           Ok1, Ok2, OkT : Boolean;
                           N1, D1, N2, D2, NT, DT : Unsigned_64;
                        begin
                           if Is_Fixed_Type (T1) and then Is_Fixed_Type (T2) then
                              Fixed_Small_Rational_U64 (T1, Ok1, N1, D1);
                              Fixed_Small_Rational_U64 (T2, Ok2, N2, D2);
                              if Is_Fixed_Type (ET) then
                                 Fixed_Small_Rational_U64 (ET, OkT, NT, DT);
                              else
                                 OkT := True; NT := U64_One; DT := U64_One;
                              end if;
                              if Ok1 and then Ok2 and then OkT then
                                 declare
                                    Is_Mul : constant Boolean := DI (SM_OPERATOR, FN_Def) = 15;
                                    -- Mul: (a*b) * (N1/D1)*(N2/D2)/(NT/DT) = (a*b) * (N1*N2*DT)/(D1*D2*NT)
                                    -- Div: (a/b) * (N1/D1)/(N2/D2)/(NT/DT) = (a/b) * (N1*D2*DT)/(D1*N2*NT)
                                    F1 : Unsigned_64 := N1;
                                    F2 : Unsigned_64;
                                    F3 : Unsigned_64 := DT;
                                    G1 : Unsigned_64 := D1;
                                    G2 : Unsigned_64;
                                    G3 : Unsigned_64 := NT;
                                    Max63 : constant Unsigned_64 := To_U64 (Integer_64'Last);
                                    U64_2 : constant Unsigned_64 := To_U64 (2);
                                    F_Fits1, G_Fits1 : Boolean;
                                    F_Fits2, G_Fits2 : Boolean := False;

                                    procedure Split_Over_Max63 (X, Slot : in out Unsigned_64) is
                                    begin
                                       if X > Max63 and then Slot = U64_One
                                         and then (X mod U64_2) = U64_Zero and then X / U64_2 <= Max63
                                       then
                                          X := X / U64_2;
                                          Slot := U64_2;
                                       end if;
                                    end Split_Over_Max63;

                                    procedure Combine_Two (A, B, C : in out Unsigned_64; Ok_2 : out Boolean) is
                                    begin
                                       Split_Over_Max63 (A, B); Split_Over_Max63 (A, C);
                                       Split_Over_Max63 (B, A); Split_Over_Max63 (B, C);
                                       Split_Over_Max63 (C, A); Split_Over_Max63 (C, B);
                                       if A > Max63 or else B > Max63 or else C > Max63 then
                                          Ok_2 := False;
                                       elsif A <= Max63 / B then
                                          A := A * B; B := C; C := U64_One; Ok_2 := True;
                                       elsif A <= Max63 / C then
                                          A := A * C; C := U64_One; Ok_2 := True;
                                       elsif B <= Max63 / C then
                                          B := B * C; C := U64_One; Ok_2 := True;
                                       else
                                          Ok_2 := False;
                                       end if;
                                    end Combine_Two;

                                    function Emit_Fixed_Op_Call (Fn_S : String; Scale_Args : String) return Expr_Val is
                                       V1   : constant Expr_Val := Emit_Expr (Ctx, A1);
                                       V2   : constant Expr_Val := Emit_Expr (Ctx, A2);
                                       A64  : constant String := Emit_Int_Convert (Ctx, To_String (V1.Reg), To_String (V1.Pir_Type), "i64");
                                       B64  : constant String := Emit_Int_Convert (Ctx, To_String (V2.Reg), To_String (V2.Pir_Type), "i64");
                                       DPT  : constant String := To_String (ETI.Pir_Type);
                                       Chk  : constant String := A83_Strings.Sel_Str (Ctx.Enable_Checks, "1", "0");
                                       MinB, MaxB : Long_Integer;
                                       V64  : Unbounded_String;
                                       R_F  : Unbounded_String;
                                       OutV : Expr_Val;
                                    begin
                                       Cg_Expr_Scalar.Get_Pir_Int_Bounds (DPT, Is_Unsigned => Is_Unsigned_Scalar (ET, DPT), Min_Val => MinB, Max_Val => MaxB);
                                       Emit_Call_Or_Invoke (Ctx, Fn_S,
                                         A64 & ", " & B64 & ", " & Scale_Args & ", " &
                                         Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                                       R_F := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", DPT));
                                       Emit_Range_Check (Ctx, To_String (R_F), DPT, ET);
                                       OutV.Kind     := EK_Scalar;
                                       OutV.Reg      := R_F;
                                       OutV.Pir_Type := ETI.Pir_Type;
                                       OutV.Ada_Type := ET;
                                       OutV.Align    := ETI.Align;
                                       return OutV;
                                    end Emit_Fixed_Op_Call;
                                 begin
                                    if Is_Mul then
                                       F2 := N2;
                                       G2 := D2;
                                    else
                                       F2 := D2;
                                       G2 := N2;
                                    end if;
                                    Cancel_U64 (F1, G1); Cancel_U64 (F1, G2); Cancel_U64 (F1, G3);
                                    Cancel_U64 (F2, G1); Cancel_U64 (F2, G2); Cancel_U64 (F2, G3);
                                    Cancel_U64 (F3, G1); Cancel_U64 (F3, G2); Cancel_U64 (F3, G3);
                                    F_Fits1 := F1 <= Max63 and then F2 <= Max63 and then F3 <= Max63
                                      and then F1 <= Max63 / F2 and then F1 * F2 <= Max63 / F3;
                                    G_Fits1 := G1 <= Max63 and then G2 <= Max63 and then G3 <= Max63
                                      and then G1 <= Max63 / G2 and then G1 * G2 <= Max63 / G3;
                                    if F_Fits1 and then G_Fits1 then
                                       return Emit_Fixed_Op_Call
                                         (A83_Strings.Sel_Str (Is_Mul, "@__ada_fixed_mul_i64", "@__ada_fixed_div_i64"),
                                          Img (To_I64 (F1 * F2 * F3)) & ", " & Img (To_I64 (G1 * G2 * G3)));
                                    else
                                       Combine_Two (F1, F2, F3, F_Fits2);
                                       Combine_Two (G1, G2, G3, G_Fits2);
                                       if F_Fits2 and then G_Fits2 then
                                          return Emit_Fixed_Op_Call
                                            (A83_Strings.Sel_Str (Is_Mul, "@__ada_fixed_mul_rat_i64", "@__ada_fixed_div_rat_i64"),
                                             Img (To_I64 (F1)) & ", " & Img (To_I64 (F2)) & ", " &
                                             Img (To_I64 (G1)) & ", " & Img (To_I64 (G2)));
                                       end if;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end;
                     end if;
                  end if;
               end;
            end if;
         end;
      end if;
      declare
         Pass_Tgt : TREE := CONST_VOID;
         Src      : Expr_Val;
         ST       : TREE;
      begin
      if ETI.Kind = TK_Scalar and then not Is_Void_Tree (Inner_E)
        and then KIND (Inner_E) in CLASS_EXP
        and then not Is_Void_Tree (D (SM_EXP_TYPE, Inner_E))
      then
         declare
            In_RT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Inner_E));
         begin
            if KIND (In_RT) = DN_UNIVERSAL_REAL or else KIND (In_RT) = DN_UNIVERSAL_INTEGER
              or else KIND (In_RT) = DN_ANY_REAL or else KIND (In_RT) = DN_ANY_INTEGER
            then
               Pass_Tgt := ET;
            end if;
         end;
      end if;
      Src := Emit_Expr (Ctx, Inner_E, Pass_Tgt);
      ST  := Subst_Resolve_Type (Ctx, Src.Ada_Type);
      if ETI.Kind /= TK_Scalar then
         return Emit_Composite_Conversion (Ctx, Src, ET);
      end if;
      if Is_Access_Type (ET) then
         Emit_Discriminant_Check (Ctx, To_String (Src.Reg), ET, Is_Access => True);
         Res.Kind     := EK_Scalar;
         Res.Reg      := Src.Reg;
         Res.Ada_Type := ET;
         Res.Pir_Type := ETI.Pir_Type;
         Res.Align    := ETI.Align;
         return Res;
      end if;
      Res.Kind     := EK_Scalar;
      Res.Ada_Type := ET;
      Res.Pir_Type := ETI.Pir_Type;
      Res.Align    := ETI.Align;

      Res.Reg := To_Unbounded_String
        (Emit_Typed_Scalar_Convert
           (Ctx, To_String (Src.Reg), ST, To_String (Src.Pir_Type),
            ET, To_String (ETI.Pir_Type), Check_Range => True, Src_Exp => Inner_E));
      return Res;
      end;
   end Emit_Conversion_Expr;

   function Emit_Type_Membership_Expr
     (Ctx  : Context;
      Node : TREE) return Expr_Val
   is
      Res : Expr_Val;
      Is_Not : constant Boolean := KIND (D (AS_MEMBERSHIP_OP, Node)) = DN_NOT_IN;
      V      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Node));
      TS     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, Node))));
      St     : Boolean;
      Lo, Hi : Integer_64;
      InR    : constant String := Next_Reg (Ctx.E, "tmin");
      SR_PT, LR0, HR0 : Unbounded_String;
      SR_Found : Boolean := False;
   begin
      Get_Discrete_Bounds (TS, St, Lo, Hi);
      if not Is_Void_Tree (TS) and then To_String (V.Pir_Type) /= "ptr"
        and then not Is_Access_Type (TS)
      then
         Try_Load_Saved_Range (Ctx, TS, SR_PT, LR0, HR0, SR_Found);
      end if;
      if SR_Found then
            declare
               PT  : constant String := To_String (V.Pir_Type);
               C1  : constant String := Next_Reg (Ctx.E, "tm1");
               C2  : constant String := Next_Reg (Ctx.E, "tm2");
            begin
               if PT = "f32" or else PT = "f64" then
                  declare
                     L_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (LR0), To_String (SR_PT), PT);
                     H_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (HR0), To_String (SR_PT), PT);
                  begin
                     Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & To_String (V.Reg) & ", " & L_R);
                     Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & To_String (V.Reg) & ", " & H_R);
                  end;
               else
                  declare
                     V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), PT, V.Ada_Type);
                     L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LR0), To_String (SR_PT), TS);
                     H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HR0), To_String (SR_PT), TS);
                  begin
                     Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & L64);
                     Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & H64);
                  end;
               end if;
               Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
            end;
         elsif St then
         declare
            V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
            C1  : constant String := Next_Reg (Ctx.E, "tm1");
            C2  : constant String := Next_Reg (Ctx.E, "tm2");
         begin
            Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & Img (Long_Integer (Lo)));
            Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & Img (Long_Integer (Hi)));
            Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
         end;
      elsif not Is_Void_Tree (TS) and then (KIND (TS) = DN_INTEGER or else KIND (TS) = DN_ENUMERATION or else KIND (TS) = DN_FLOAT or else KIND (TS) = DN_FIXED)
        and then not Is_Void_Tree (D (SM_RANGE, TS))
        and then (KIND (D (SM_RANGE, TS)) = DN_RANGE or else KIND (D (SM_RANGE, TS)) = DN_RANGE_ATTRIBUTE)
      then
         declare
            Rng : constant TREE := D (SM_RANGE, TS);
            PT  : constant String := To_String (V.Pir_Type);
            Is_FP : constant Boolean := PT = "f32" or else PT = "f64";
            L_R, H_R : Unbounded_String;
            C1  : constant String := Next_Reg (Ctx.E, "tm1");
            C2  : constant String := Next_Reg (Ctx.E, "tm2");

            function Bound_Reg (EV : Expr_Val) return String is
               SPT : constant String := To_String (EV.Pir_Type);
            begin
               if Is_FP then
                  return Emit_Scalar_Coerce (Ctx, To_String (EV.Reg), SPT, PT, Is_Unsigned => Is_Unsigned_Scalar (EV.Ada_Type, SPT));
               elsif Is_Fixed_Type (TS) and then (SPT = "f64" or else SPT = "f32") then
                  declare
                     F64 : constant String := Emit_Scalar_Coerce (Ctx, To_String (EV.Reg), SPT, "f64");
                     Dv  : constant String := Next_Reg (Ctx.E, "fmbd");
                  begin
                     Emit_Inst (Ctx.E, Dv & " = fdiv.f64 " & F64 & ", " & Format_Float64 (Fixed_Small (TS)));
                     return Cg_Expr_Scalar.Emit_F64_To_I64_Round
                       (Ctx, Dv, Img (Long_Integer'First), Img (Long_Integer'Last), Do_Check => False);
                  end;
               end if;
               return Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), SPT, EV.Ada_Type);
            end Bound_Reg;
         begin
            if KIND (Rng) = DN_RANGE then
               declare
                  E1 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Rng), TS);
                  E2 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Rng), TS);
               begin
                  L_R := To_Unbounded_String (Bound_Reg (E1));
                  H_R := To_Unbounded_String (Bound_Reg (E2));
               end;
            else
               declare
                  RT2, LoR, HiR : Unbounded_String;
               begin
                  Emit_Discrete_Range (Ctx, Rng, RT2, LoR, HiR);
                  if Is_FP then
                     L_R := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (LoR), To_String (RT2), PT));
                     H_R := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (HiR), To_String (RT2), PT));
                  else
                     L_R := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (RT2), TS));
                     H_R := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HiR), To_String (RT2), TS));
                  end if;
               end;
            end if;
            if Is_FP then
               Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & To_String (V.Reg) & ", " & To_String (L_R));
               Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & To_String (V.Reg) & ", " & To_String (H_R));
            else
               declare
                  V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), PT, V.Ada_Type);
               begin
                  Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & To_String (L_R));
                  Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & To_String (H_R));
               end;
            end if;
            Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
         end;
      elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_ARRAY then
         -- LRM 4.5.2(3): array membership checks exact matching of First and Last on every dimension!
         declare
            ATI : constant Type_Info := Get_Type_Info (Ctx, TS);
            ND  : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
            Acc : Unbounded_String;
         begin
            for D_I in 1 .. ND loop
               declare
                  VF, VL, TF, TL : Unbounded_String;
                  C1 : constant String := Next_Reg (Ctx.E, "am1");
                  C2 : constant String := Next_Reg (Ctx.E, "am2");
                  Both : constant String := Next_Reg (Ctx.E, "amb");
               begin
                  Get_Array_Dim_Bounds (Ctx, V, D_I, VF, VL);
                  Emit_Index_Bounds (Ctx, ATI.Dims (D_I).Idx_Type, TF, TL);
                  Emit_Inst (Ctx.E, C1 & " = cmp_eq.i64 " & To_String (VF) & ", " & To_String (TF));
                  Emit_Inst (Ctx.E, C2 & " = cmp_eq.i64 " & To_String (VL) & ", " & To_String (TL));
                  Emit_Inst (Ctx.E, Both & " = and.i8 " & C1 & ", " & C2);
                  if D_I = 1 then
                     Acc := To_Unbounded_String (Both);
                  else
                     declare
                        A2 : constant String := Next_Reg (Ctx.E, "ama");
                     begin
                        Emit_Inst (Ctx.E, A2 & " = and.i8 " & To_String (Acc) & ", " & Both);
                        Acc := To_Unbounded_String (A2);
                     end;
                  end if;
               end;
            end loop;
            Emit_Inst (Ctx.E, InR & " = and.i8 " & To_String (Acc) & ", 1");
         end;
      elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_RECORD then
         -- LRM 4.5.2(3): record membership compares each discriminant field against TS's constraints
         declare
            Acc : constant Unbounded_String := Cg_Expr_Checks.Emit_Record_Disc_Matches (Ctx, To_String (V.Reg), TS);
         begin
            if Length (Acc) > 0 then
               Emit_Inst (Ctx.E, InR & " = and.i8 " & To_String (Acc) & ", 1");
            else
               Emit_Inst (Ctx.E, InR & " = const.i8 1");
            end if;
         end;
      elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_ACCESS then
         -- LRM 4.5.2(3): null satisfies any access subtype; non-null checks designated bounds/discriminants
         declare
            DesT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, TS));
            IsN  : constant String := Next_Reg (Ctx.E, "amn");
            L_Do : constant String := Next_Label (Ctx.E, "amd");
            L_En : constant String := Next_Label (Ctx.E, "ame");
            Acc  : Unbounded_String;
         begin
            Emit_Inst (Ctx.E, IsN & " = cmp_eq.ptr " & To_String (V.Reg) & ", 0");
            Emit_Term (Ctx.E, "br " & IsN & ", " & L_En & "(1), " & L_Do);
            Emit_Label (Ctx.E, L_Do);
            if not Is_Void_Tree (DesT) and then KIND (DesT) = DN_CONSTRAINED_ARRAY
              and then Cg_Expr_Arrays.Is_Access_To_Uncon_Array (Ctx, TS)
            then
               declare
                  ATI : constant Type_Info := Get_Type_Info (Ctx, DesT);
                  ND  : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
                  Unp : Expr_Val;
               begin
                  Emit_Unpack_Arr_Desc (Ctx, To_String (V.Reg), DesT, Unp);
                  for D_I in 1 .. ND loop
                     declare
                        TF, TL : Unbounded_String;
                        C1 : constant String := Next_Reg (Ctx.E, "aa1");
                        C2 : constant String := Next_Reg (Ctx.E, "aa2");
                        Bo : constant String := Next_Reg (Ctx.E, "aab");
                     begin
                        Emit_Index_Bounds (Ctx, ATI.Dims (D_I).Idx_Type, TF, TL);
                        Emit_Inst (Ctx.E, C1 & " = cmp_eq.i64 " & To_String (Unp.First_Regs (D_I)) & ", " & To_String (TF));
                        Emit_Inst (Ctx.E, C2 & " = cmp_eq.i64 " & To_String (Unp.Last_Regs (D_I)) & ", " & To_String (TL));
                        Emit_Inst (Ctx.E, Bo & " = and.i8 " & C1 & ", " & C2);
                        if D_I = 1 then Acc := To_Unbounded_String (Bo);
                        else
                           declare
                              A2 : constant String := Next_Reg (Ctx.E, "aaa");
                           begin
                              Emit_Inst (Ctx.E, A2 & " = and.i8 " & To_String (Acc) & ", " & Bo);
                              Acc := To_Unbounded_String (A2);
                           end;
                        end if;
                     end;
                  end loop;
               end;
            elsif not Is_Void_Tree (DesT) and then KIND (DesT) = DN_CONSTRAINED_RECORD then
               Acc := Cg_Expr_Checks.Emit_Record_Disc_Matches (Ctx, To_String (V.Reg), DesT);
            end if;
            if Length (Acc) = 0 then
               Acc := To_Unbounded_String ("1");
            end if;
            Emit_Term (Ctx.E, "jmp " & L_En & "(" & To_String (Acc) & ")");
            Emit_Label (Ctx.E, L_En, InR & ": i8");
         end;
      else
         Emit_Inst (Ctx.E, InR & " = const.i8 1");
      end if;
      if Is_Not then
         declare
            N : constant String := Next_Reg (Ctx.E, "tmnot");
         begin
            Emit_Inst (Ctx.E, N & " = xor.i8 " & InR & ", 1");
            Res.Reg := To_Unbounded_String (N);
         end;
      else
         Res.Reg := To_Unbounded_String (InR);
      end if;
      Res.Kind     := EK_Scalar;
      Res.Pir_Type := To_Unbounded_String ("i8");
      Res.Ada_Type := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
      Res.Align    := 1;
      return Res;
   end Emit_Type_Membership_Expr;

   function Emit_Aggregate_Expr
     (Ctx         : Context;
      Node        : TREE;
      Target_Type : TREE) return Expr_Val
   is
      Res : Expr_Val;
      ET  : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
   begin
      if Is_Void_Tree (ET) or else Is_Unconstrained_Array (ET) then
         if not Is_Void_Tree (Target_Type) then
            ET := Subst_Tree (Ctx, Target_Type);
         end if;
      end if;
      if not Is_Void_Tree (ET) and then KIND (Subst_Resolve_Type (Ctx, ET)) = DN_CONSTRAINED_ARRAY
        and then Expr_Has_Unbound_Discr (Ctx, Subst_Resolve_Type (Ctx, ET))
      then
         ET := Subst_Base_Type (Ctx, ET);
      end if;
      declare
         TI  : constant Type_Info := Get_Type_Info (Ctx, ET);
      begin
         if TI.Kind = TK_Unconstrained_Array
           or else TI.Kind = TK_Constrained_Array
         then
            -- Dynamic / unconstrained array aggregate (1D..4D) in expression position:
            -- compute bounds across all dims, allocate on Secondary Stack, initialize, return EK_Slice!
            declare
               ETI    : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
               ND     : constant Natural := Max_Nat (1, Min_Nat (TI.NDims, Max_Array_Dims));
               ESz    : constant Natural := Elem_Storage_Size (Ctx, ETI);
               Firsts : Str_Array_4;
               Lasts  : Str_Array_4;
               Tot64  : Unbounded_String;
               Byt    : constant String := Next_Reg (Ctx.E, "agby");
               Buf_U          : Unbounded_String;
               Has_Others     : Boolean := False;
               Dim_Has_Others : Bool_Array_4 := (others => False);
               Temp_Rng_Keys  : U32_Vecs.Vector;
               Temp_Exp_Keys  : U32_Vecs.Vector;
               Base_TI        : constant Type_Info := Get_Type_Info (Ctx, Resolve_Type_Spec (Base_Type_Spec (ET)));
               St_Tot         : Integer_64 := 0;
               St_Bytes       : Natural := 0;
               Is_St_Agg      : Boolean := False;
            begin
               -- P6-W4.4: Track OTHERS per dimension so outer non-OTHERS dimensions still run Pass-1 bounds!
               Cg_Expr_Arrays.Scan_Agg_Dim_Others (Node, ND, Dim_Has_Others, Has_Others);
               if TI.Kind = TK_Constrained_Array and then Has_Others then
                  for D_I in 1 .. ND loop
                     Emit_Index_Bounds (Ctx, TI.Dims (D_I).Idx_Type, Firsts (D_I), Lasts (D_I));
                  end loop;
               else
                  Emit_Agg_Pass1_Bounds (Ctx, Node, TI, Base_TI, ND, Firsts, Lasts, Temp_Rng_Keys, Temp_Exp_Keys,
                    Others_Dims => Dim_Has_Others);
               end if;
               Cg_Expr_Arrays.Try_Static_Agg_Size
                 (Ctx, Node, TI, ND, ESz, TI.Is_Bit_Packed, Dim_Has_Others, St_Tot, St_Bytes, Is_St_Agg);

               declare
                  Byt_U  : Unbounded_String;
                  EAl    : constant Natural := Elem_Storage_Align (Ctx, ETI);
                  Buf_Al : Natural := EAl;
               begin
                  if Is_St_Agg and then St_Bytes <= Array_Stack_Buf_Limit (Ctx) then
                     declare
                        PW_B : constant Natural :=
                          Natural (Sel_Int (TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic and then Has_Others,
                                            Integer (Small_Packed_Word_Bytes (Ctx, TI)), 0));
                        TmpA : constant String := Next_Reg (Ctx.E, "agbuf");
                     begin
                        Buf_U := To_Unbounded_String (TmpA);
                        if PW_B > 0 then
                           declare
                              WT : constant String :=
                                Sel_Str (PW_B = 1, "i8",
                                  Sel_Str (PW_B = 2, "i16",
                                    Sel_Str (PW_B = 4, "i32", "i64")));
                           begin
                              Buf_Al := Target_Scalar_Align (Ctx, PW_B);
                              Emit_Entry_Alloca (Ctx.E, TmpA & " = alloca " & WT & ", align " & Img (Buf_Al));
                           end;
                        else
                           if TI.Is_Bit_Packed then
                              Buf_Al := 1;
                           end if;
                           Emit_Entry_Alloca
                             (Ctx.E, TmpA & " = alloca array(" & Img (Max_Nat (1, St_Bytes)) & ", i8), align " & Img (Buf_Al));
                        end if;
                        if PW_B > 0 then
                           -- Let Emit_Init_Composite use DTI's static bounds so small packed zero-store fast path triggers!
                           Emit_Init_Composite (Ctx, TmpA, ET, Node, Exact_Bounds => True, Max_Align => Buf_Al, No_Alias => True);
                        else
                           Emit_Init_Composite (Ctx, TmpA, ET, Node, Firsts, Lasts, Exact_Bounds => True, Max_Align => Buf_Al, No_Alias => True);
                        end if;
                     end;
                  else
                     Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt_U, Is_Bit_Packed => TI.Is_Bit_Packed);
                     Emit_Inst (Ctx.E, Byt & " = copy.i64 " & To_String (Byt_U));
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Byt & ", " & Img (EAl), "ptr", Buf_U);
                     Emit_Init_Composite (Ctx, To_String (Buf_U), ET, Node, Firsts, Lasts, Exact_Bounds => True, No_Alias => True);
                  end if;
                  Release_Agg_Pass1_Cache (Ctx, Temp_Rng_Keys, Temp_Exp_Keys);
                  Res.Kind          := EK_Slice;
                  Res.Reg           := Buf_U;
                  Res.Pir_Type      := To_Unbounded_String ("ptr");
                  Res.Ada_Type      := ET;
                  Res.Align         := Buf_Al;
                  Res.NDims         := ND;
                  Res.First_Regs    := Firsts;
                  Res.Last_Regs     := Lasts;
                  Res.Is_Bit_Packed := TI.Is_Bit_Packed;
                  Res.Is_Fresh_Tmp  := True;
                  if ND = 1 and then Is_St_Agg then
                     Res.Has_Static_Len1 := True;
                     Res.Static_Len1     := St_Tot;
                  elsif ND = 1 and then TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic
                    and then Has_Others and then TI.Dims (1).Is_Static
                  then
                     Res.Has_Static_Len1 := True;
                     if TI.Dims (1).Last >= TI.Dims (1).First then
                        Res.Static_Len1 := TI.Dims (1).Last - TI.Dims (1).First + 1;
                     end if;
                  end if;
                  return Res;
               end;
            end;
         elsif TI.Kind = TK_Void then
            declare
               R : constant String := Next_Reg (Ctx.E, "aggv");
            begin
               Emit_Inst (Ctx.E, R & " = const.ptr 0");
               Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := ET; Res.Align := 1;
               return Res;
            end;
         else
            declare
               Tmp : constant String := Next_Reg (Ctx.E, "aggtmp");
            begin
               Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
               Emit_Init_Composite (Ctx, Tmp, ET, Node, No_Alias => True);
               Res.Kind         := EK_Addr;
               Res.Reg          := To_Unbounded_String (Tmp);
               Res.Pir_Type     := TI.Pir_Type;
               Res.Ada_Type     := ET;
               Res.Align        := TI.Align;
               Res.Is_Fresh_Tmp := True;
               return Res;
            end;
         end if;
      end;
   end Emit_Aggregate_Expr;

   function Emit_Expr (Ctx : Context; Node : TREE; Target_Type : TREE := (0, 0, 0)) return Expr_Val is
      Res      : Expr_Val;
      K        : constant NODE_NAME := KIND (Node);
      SE_Found : Boolean;
   begin
      -- Return pre-evaluated expression value (e.g. non-discriminant expr in record comp constraint, or 'STORAGE_SIZE: P3-6.6)
      Cg_Expr_Checks.Try_Load_Saved_Expr (Ctx, Node, Res, SE_Found);
      if SE_Found then
         return Res;
      end if;
      case K is
         when DN_NUMERIC_LITERAL =>
            declare
               Val_N : constant TREE := D (SM_VALUE, Node);
               ET_N  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
            begin
               if Is_Void_Tree (Val_N) then
                  -- LRM 2.4 / 4.9 (LEX-001): DIANA's universal number representation
                  -- (~984 digits) overflowed to CONST_VOID. Distinguish huge positive-
                  -- exponent overflow (raise Constraint_Error/Numeric_Error) from
                  -- tiny negative-exponent underflow (evaluates to 0.0).
                   declare
                      NR       : constant TREE := D (LX_NUMREP, Node);
                      Txt_U    : Unbounded_String := Null_Unbounded_String;
                      Has_Hash : Boolean := False;
                      Has_NZ   : Boolean := False;
                      Neg_Exp  : Boolean := False;
                      Seen_H   : Natural := 0;
                      In_Exp   : Boolean := False;
                   begin
                      if not Is_Void_Tree (NR) then
                         Txt_U := To_Unbounded_String (PRINTNAME (NR));
                      end if;
                      declare
                         Txt : constant String := To_String (Txt_U);
                      begin
                         for I in Txt'Range loop
                            if Txt (I) = '#' or else Txt (I) = ':' then
                               Has_Hash := True;
                               exit;
                            end if;
                         end loop;
                         for I in Txt'Range loop
                            declare
                               C : constant Character := Txt (I);
                            begin
                               if C = '#' or else C = ':' then
                                  Seen_H := Seen_H + 1;
                               elsif (not Has_Hash or else Seen_H >= 2) and then (C = 'E' or else C = 'e') then
                                  In_Exp := True;
                               elsif In_Exp then
                                  if C = '-' then
                                     Neg_Exp := True;
                                  end if;
                                  exit;
                               elsif (not Has_Hash and then Seen_H = 0) or else (Has_Hash and then Seen_H = 1) then
                                  if (C in '1' .. '9') or else (C in 'A' .. 'F') or else (C in 'a' .. 'f') then
                                     Has_NZ := True;
                                  end if;
                               end if;
                            end;
                         end loop;
                      end;
                      if Has_NZ and then not Neg_Exp then
                         declare
                            Use_T : TREE := ET_N;
                            TI    : Type_Info;
                            PT_U  : Unbounded_String := To_Unbounded_String ("i32");
                            R     : constant String := Next_Reg (Ctx.E, "nov");
                         begin
                            if not Is_Void_Tree (Target_Type) then
                               Use_T := Target_Type;
                            end if;
                            TI := Get_Type_Info (Ctx, Use_T);
                            if Length (TI.Pir_Type) > 0 then
                               PT_U := TI.Pir_Type;
                            end if;
                            declare
                               PT : constant String := To_String (PT_U);
                            begin
                               Emit_Always_Raise (Ctx, Prefix => "nov_u");
                               if PT = "f32" or else PT = "f64" then
                                  Emit_Inst (Ctx.E, R & " = const." & PT & " 0.0");
                               else
                                  Emit_Inst (Ctx.E, R & " = const." & PT & " 0");
                               end if;
                               Res.Kind     := EK_Scalar;
                               Res.Reg      := To_Unbounded_String (R);
                               Res.Pir_Type := PT_U;
                               Res.Ada_Type := Use_T;
                               Res.Align    := TI.Align;
                               return Res;
                            end;
                         end;
                      end if;
                   end;
               end if;
               return Cg_Expr_Scalar.Emit_Static_Scalar_Value (Ctx, Val_N, ET_N, Target_Type, "c");
            end;

         when DN_NULL_ACCESS =>
            declare
               ET : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               R  : constant String := Next_Reg (Ctx.E, "nil");
            begin
               Emit_Inst (Ctx.E, R & " = const.ptr 0");
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Ada_Type := ET;
               Res.Align    := Target_Ptr_Align (Ctx);
               return Res;
            end;

         when DN_STRING_LITERAL =>
            return Emit_String_Literal_Expr (Ctx, Node, Target_Type);

         when DN_USED_CHAR | DN_USED_OBJECT_ID =>
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Node)));
               ET  : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
            begin
               -- Enumeration / Character literal
               if KIND (Def) = DN_ENUMERATION_ID or else KIND (Def) = DN_CHARACTER_ID then
                  declare
                     TI  : constant Type_Info := Get_Type_Info (Ctx, ET);
                     Pos : constant Integer := DI (SM_POS, Def);
                     R   : constant String := Next_Reg (Ctx.E, "en");
                  begin
                     Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " " & Img (Pos));
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                     Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ET; Res.Align := TI.Align;
                     return Res;
                  end;
               end if;

               -- Named number (DN_NUMBER_ID) or static constant (e.g. ASCII.LF)
               if KIND (Def) = DN_NUMBER_ID or else Has_Static_Val (Safe_SM_Value (Node)) then
                  declare
                     SV : constant TREE := Safe_SM_Value (Node);
                  begin
                     if Has_Static_Val (SV) then
                        return Cg_Expr_Scalar.Emit_Static_Scalar_Value (Ctx, SV, ET, Target_Type, "nc");
                     elsif KIND (Def) = DN_NUMBER_ID and then not Is_Void_Tree (D (SM_INIT_EXP, Def)) then
                        return Emit_Expr (Ctx, D (SM_INIT_EXP, Def), Target_Type);
                     end if;
                  end;
               end if;

               -- Variable / Parameter / Constant in Var_Maps
               declare
                  Key : constant Unsigned_32 := Tree_Key (Def);
               begin
                  if Var_Maps.Contains (Ctx.Vars, Key) then
                     return Emit_Var_Ref (Ctx, Var_Maps.Element (Ctx.Vars, Key), Def, Load_Scalar => True);
                  end if;
               end;

               -- Fallback: external package global (or cross-unit bitfield renaming) via unified Emit_Load_Scalar_Target
               declare
                  BF_Found : Boolean := False;
                  BF_Ptr   : Unbounded_String;
                  BF_FE    : Field_Entry;
                  BF_CT    : TREE;
                  BF_VDef  : TREE;
                  BF_RecT  : TREE;
               begin
                  Try_Resolve_Bitfield_Target (Ctx, Node, BF_Found, BF_Ptr, BF_FE, BF_CT, BF_VDef, BF_RecT);
                  pragma Unreferenced (BF_VDef, BF_RecT);
                  if BF_Found then
                     declare
                        BTI : constant Type_Info := Get_Type_Info (Ctx, BF_CT);
                        Tgt : Scalar_Target;
                     begin
                        Tgt.Dst_Ptr   := BF_Ptr;
                        Tgt.Inner_T   := BF_CT;
                        Tgt.Outer_T   := BF_CT;
                        Tgt.Is_BF     := True;
                        Tgt.BF_FE     := BF_FE;
                        Tgt.Inner_Pir := BTI.Pir_Type;
                        Tgt.Inner_Al  := BTI.Align;
                        Tgt.Is_Shared := Is_Shared_Object (Ctx, Node);
                        Res.Kind      := EK_Scalar;
                        Res.Reg       := To_Unbounded_String (Emit_Load_Scalar_Target (Ctx, Tgt));
                        Res.Pir_Type  := BTI.Pir_Type;
                        Res.Ada_Type  := BF_CT;
                        Res.Align     := BTI.Align;
                        return Res;
                     end;
                  end if;
               end;
               declare
                  LV : constant Expr_Val := Emit_LValue (Ctx, Node);
                  TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
               begin
                  if TI.Kind = TK_Scalar and then LV.Kind = EK_Addr then
                     declare
                        Tgt : Scalar_Target;
                     begin
                        Tgt.Dst_Ptr     := LV.Reg;
                        Tgt.Inner_T     := LV.Ada_Type;
                        Tgt.Outer_T     := LV.Ada_Type;
                        Tgt.Is_Bit_Elem := LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0;
                        Tgt.Bit_Idx_Reg := LV.Bit_Idx_Reg;
                        Tgt.Inner_Pir   := TI.Pir_Type;
                        Tgt.Inner_Al    := Natural (Sel_Int (Tgt.Is_Bit_Elem, 1, Integer (TI.Align)));
                        Tgt.Is_Shared   := Is_Shared_Object (Ctx, Node);
                        Res.Kind      := EK_Scalar;
                        Res.Reg       := To_Unbounded_String (Emit_Load_Scalar_Target (Ctx, Tgt));
                        Res.Pir_Type  := TI.Pir_Type;
                        Res.Ada_Type  := LV.Ada_Type;
                        Res.Align     := TI.Align;
                        return Res;
                     end;
                  end if;
                  return LV;
               end;
            end;

         when DN_SELECTED =>
            declare
               Des : constant TREE := D (AS_DESIGNATOR, Node);
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
            begin
               -- Package.Constant / Package.Number / Package.Enum_Lit / Package.Object:
               -- Delegate to Emit_Expr so static constants, named numbers, and enum literals work!
               if KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID then
                  return Emit_Expr (Ctx, Des, Target_Type);
               end if;
               -- Constant-fold discrete scalar component selection on compile-time constant records
               -- (e.g. generic formal `default_state.source` -> `fifo_right.source` -> `left_edge`).
               if KIND (Def) = DN_COMPONENT_ID then
                  declare
                     CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
                     CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                  begin
                     if CTI.Kind = TK_Scalar and then Is_Discrete_Type (CT) then
                        declare
                           Cur   : TREE := D (AS_NAME, Node);
                           Agg   : TREE := CONST_VOID;
                           Found : Boolean := False;
                           FVal  : Integer_64 := 0;
                        begin
                           for Step in 1 .. 8 loop
                              exit when Is_Void_Tree (Cur);
                              if KIND (Cur) = DN_PARENTHESIZED or else KIND (Cur) = DN_QUALIFIED then
                                 Cur := D (AS_EXP, Cur);
                              elsif KIND (Cur) = DN_SELECTED then
                                 declare
                                    SD : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, Cur))));
                                 begin
                                    if not Is_Void_Tree (SD) and then KIND (SD) = DN_CONSTANT_ID
                                      and then not DB (SM_RENAMES_OBJ, SD)
                                      and then Is_Void_Tree (D (SM_ADDRESS, SD))
                                    then
                                       Cur := D (SM_INIT_EXP, SD);
                                    else
                                       exit;
                                    end if;
                                 end;
                              elsif KIND (Cur) = DN_USED_OBJECT_ID then
                                 declare
                                    OD : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Cur)));
                                 begin
                                    if not Is_Void_Tree (OD) and then KIND (OD) = DN_CONSTANT_ID
                                      and then not DB (SM_RENAMES_OBJ, OD)
                                      and then Is_Void_Tree (D (SM_ADDRESS, OD))
                                    then
                                       Cur := D (SM_INIT_EXP, OD);
                                    else
                                       exit;
                                    end if;
                                 end;
                              elsif KIND (Cur) = DN_AGGREGATE then
                                 Agg := Cur;
                                 exit;
                              else
                                 exit;
                              end if;
                           end loop;
                           if not Is_Void_Tree (Agg) and then not Is_Void_Tree (D (AS_GENERAL_ASSOC_S, Agg)) then
                              declare
                                 AL      : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Agg));
                                 Item    : TREE;
                                 TargetN : constant String := Sym_Name (Def);
                                 Matched : TREE := CONST_VOID;
                                 Other_E : TREE := CONST_VOID;
                                 Has_Pos : Boolean := False;
                              begin
                                 while not IS_EMPTY (AL) loop
                                    POP (AL, Item);
                                    if KIND (Item) = DN_ASSOC or else KIND (Item) = DN_NAMED then
                                       declare
                                          CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, Item));
                                          Ch : TREE;
                                       begin
                                          while not IS_EMPTY (CS) loop
                                             POP (CS, Ch);
                                             if KIND (Ch) = DN_CHOICE_OTHERS then
                                                Other_E := D (AS_EXP, Item);
                                             elsif KIND (Ch) = DN_CHOICE_EXP then
                                                declare
                                                   CE : constant TREE := D (AS_EXP, Ch);
                                                   CD : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (CE)));
                                                begin
                                                   if not Is_Void_Tree (CD) and then Sym_Name (CD) = TargetN then
                                                      Matched := D (AS_EXP, Item);
                                                   end if;
                                                end;
                                             end if;
                                          end loop;
                                       end;
                                    else
                                       Has_Pos := True;
                                    end if;
                                 end loop;
                                 if not Has_Pos then
                                    if Is_Void_Tree (Matched) then
                                       Matched := Other_E;
                                    end if;
                                    if not Is_Void_Tree (Matched) then
                                       Eval_Static_Int_Ctx (Ctx, Matched, FVal, Found);
                                    end if;
                                 end if;
                              end;
                           end if;
                           if Found then
                              declare
                                 St_B     : Boolean := False;
                                 BLo, BHi : Integer_64 := 0;
                              begin
                                 Get_Discrete_Bounds_Ctx (Ctx, CT, St_B, BLo, BHi);
                                 if St_B and then FVal >= BLo and then FVal <= BHi then
                                    Res.Kind     := EK_Scalar;
                                    Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, FVal, To_String (CTI.Pir_Type), "cr"));
                                    Res.Pir_Type := CTI.Pir_Type;
                                    Res.Ada_Type := CT;
                                    Res.Align    := CTI.Align;
                                    return Res;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               -- Check for packed bitfield component from DN_RECORD_REP (LRM 13.4)
               declare
                  BF_Found : Boolean := False;
                  BF_Ptr   : Unbounded_String;
                  BF_FE    : Field_Entry;
                  BF_CT    : TREE;
                  BF_VDef  : TREE;
                  BF_RecT  : TREE;
               begin
                  Try_Resolve_Bitfield_Target (Ctx, Node, BF_Found, BF_Ptr, BF_FE, BF_CT, BF_VDef, BF_RecT);
                  pragma Unreferenced (BF_VDef, BF_RecT);
                  if BF_Found then
                     declare
                        CTI : constant Type_Info := Get_Type_Info (Ctx, BF_CT);
                        VR  : constant String := Emit_Bitfield_Load (Ctx, To_String (BF_Ptr), BF_FE, BF_CT);
                     begin
                        Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (VR);
                        Res.Pir_Type := CTI.Pir_Type; Res.Ada_Type := BF_CT; Res.Align := CTI.Align;
                        return Res;
                     end;
                  end if;
               end;
               declare
                  LV : constant Expr_Val := Emit_LValue (Ctx, Node);
                  TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
               begin
                  if LV.Kind = EK_Addr and then TI.Kind = TK_Scalar then
                     declare
                        R  : constant String := Next_Reg (Ctx.E, "ld");
                        DR : Unbounded_String;
                     begin
                        Emit_Inst (Ctx.E, R & " = load." & To_String (TI.Pir_Type) & " " & To_String (LV.Reg) & ", align " & Img (Max_Nat (1, LV.Align)));
                        DR := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, R, To_String (TI.Pir_Type), LV.Ada_Type));
                        Res.Kind := EK_Scalar; Res.Reg := DR;
                        Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := LV.Ada_Type; Res.Align := TI.Align;
                        return Res;
                     end;
                  end if;
                  return LV;
               end;
            end;

         when DN_INDEXED | DN_ALL | DN_SLICE =>
            declare
               LV : constant Expr_Val := Emit_LValue (Ctx, Node);
               TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
            begin
               if LV.Kind = EK_Addr and then TI.Kind = TK_Scalar then
                  if LV.Is_Bit_Packed then
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String
                       (Emit_Bit_Load_Typed (Ctx, To_String (LV.Reg), To_String (LV.Bit_Idx_Reg),
                          To_String (TI.Pir_Type), LV.Packed_Word_B, LV.Align));
                     Res.Pir_Type := TI.Pir_Type;
                     Res.Ada_Type := LV.Ada_Type;
                     Res.Align    := TI.Align;
                     return Res;
                  end if;
                  declare
                     R  : constant String := Next_Reg (Ctx.E, "ld");
                     Al : constant Natural := Max_Nat (1, Min_Nat (TI.Align, Max_Nat (1, LV.Align)));
                     DR : Unbounded_String;
                  begin
                     Emit_Inst (Ctx.E, R & " = load." & To_String (TI.Pir_Type) & " " & To_String (LV.Reg) & ", align " & Img (Al));
                     DR := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, R, To_String (TI.Pir_Type), LV.Ada_Type));
                     Res.Kind := EK_Scalar; Res.Reg := DR;
                     Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := LV.Ada_Type; Res.Align := Al;
                     return Res;
                  end;
               end if;
               return LV;
            end;

         when DN_FUNCTION_CALL | DN_NULLARY_CALL =>
            return Emit_Subp_Call (Ctx, Node, Is_Func => True, Target_Type => Target_Type);

         when DN_PARENTHESIZED =>
            declare
               Inner_P : constant TREE := D (AS_EXP, Node);
            begin
               -- P3-3.8 / P6-W4.3: Parenthesized array aggregate or string literal loses applicable index constraint (LRM 4.2(4), 4.3.2(5))
               if not Is_Void_Tree (Inner_P) and then (KIND (Inner_P) = DN_AGGREGATE or else KIND (Inner_P) = DN_STRING_LITERAL)
                 and then not Is_Void_Tree (Target_Type)
                 and then (Get_Type_Info (Ctx, Target_Type).Kind = TK_Constrained_Array or else Get_Type_Info (Ctx, Target_Type).Kind = TK_Unconstrained_Array)
               then
                  return Emit_Expr (Ctx, Inner_P, CONST_VOID);
               end if;
               return Emit_Expr (Ctx, Inner_P, Target_Type);
            end;

         when DN_QUALIFIED =>
            declare
               ET    : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Node));
               Exp_N : constant TREE := D (AS_EXP, Node);
               E     : Expr_Val := Emit_Expr (Ctx, Exp_N, ET);
               ETI   : constant Type_Info := Get_Type_Info (Ctx, ET);
            begin
               if E.Kind = EK_Scalar then
                  if not Is_Access_Type (ET) then
                     E.Reg := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert (Ctx, To_String (E.Reg), E.Ada_Type, To_String (E.Pir_Type),
                          ET, To_String (ETI.Pir_Type), Check_Range => True, Src_Exp => Exp_N));
                     E.Pir_Type := ETI.Pir_Type;
                     E.Ada_Type := ET;
                     E.Align    := ETI.Align;
                  else
                     Emit_Discriminant_Check (Ctx, To_String (E.Reg), ET, Is_Access => True);
                  end if;
               elsif ETI.Kind = TK_Record then
                  Emit_Discriminant_Check (Ctx, To_String (E.Reg), ET, Is_Access => False);
               elsif ETI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                  -- LRM 4.7(3) (c47007a, c48009d/e/f): qualified array checks EXACT bounds (no sliding!),
                  -- except string literals take their lower bound from ET'FIRST (so check length).
                  Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, ET, ETI, E,
                    Exact_Bounds => not (not Is_Void_Tree (Exp_N) and then KIND (Exp_N) = DN_STRING_LITERAL));
               end if;
               return E;
            end;

         when DN_CONVERSION =>
            return Emit_Conversion_Expr (Ctx, Node);

         when DN_SHORT_CIRCUIT =>
            declare
               Is_And : constant Boolean := KIND (D (AS_SHORT_CIRCUIT_OP, Node)) = DN_AND_THEN;
               Res_T  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               Res_TI : constant Type_Info := Get_Type_Info (Ctx, Res_T);
               L      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Node));
               L_I8   : Unbounded_String;
               L_Rhs  : constant String := Next_Label (Ctx.E, "sc_rhs");
               L_End  : constant String := Next_Label (Ctx.E, "sc_end");
               OutR   : constant String := Next_Reg (Ctx.E, "sc");
            begin
               if To_String (L.Pir_Type) = "i8" then
                  L_I8 := L.Reg;
               else
                  L_I8 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L.Reg), To_String (L.Pir_Type), "i8", Is_Unsigned => True));
               end if;
               if Is_And then
                  Emit_Term (Ctx.E, "br " & To_String (L_I8) & ", " & L_Rhs & ", " & L_End & "(0)");
               else
                  Emit_Term (Ctx.E, "br " & To_String (L_I8) & ", " & L_End & "(1), " & L_Rhs);
               end if;
               Emit_Label (Ctx.E, L_Rhs);
               declare
                  R_V  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Node));
                  R_I8 : Unbounded_String;
               begin
                  if To_String (R_V.Pir_Type) = "i8" then
                     R_I8 := R_V.Reg;
                  else
                     R_I8 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R_V.Reg), To_String (R_V.Pir_Type), "i8", Is_Unsigned => True));
                  end if;
                  Emit_Term (Ctx.E, "jmp " & L_End & "(" & To_String (R_I8) & ")");
               end;
               Emit_Label (Ctx.E, L_End, OutR & ": i8");
               Res.Kind     := EK_Scalar;
               if To_String (Res_TI.Pir_Type) /= "i8" and then Res_TI.Kind = TK_Scalar then
                  Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, OutR, "i8", To_String (Res_TI.Pir_Type), Is_Unsigned => True));
                  Res.Pir_Type := Res_TI.Pir_Type;
                  Res.Align    := Res_TI.Align;
               else
                  Res.Reg      := To_Unbounded_String (OutR);
                  Res.Pir_Type := To_Unbounded_String ("i8");
                  Res.Align    := 1;
               end if;
               Res.Ada_Type := Res_T;
               return Res;
            end;

         when DN_RANGE_MEMBERSHIP =>
            declare
               Is_Not : constant Boolean := KIND (D (AS_MEMBERSHIP_OP, Node)) = DN_NOT_IN;
               V      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Node));
               RT, RL, RH : Unbounded_String;
               VC     : Unbounded_String;
               C1     : constant String := Next_Reg (Ctx.E, "m1");
               C2     : constant String := Next_Reg (Ctx.E, "m2");
               InR    : constant String := Next_Reg (Ctx.E, "min");
            begin
               Emit_Discrete_Range (Ctx, D (AS_RANGE, Node), RT, RL, RH);
               declare
                  PTS : constant String := To_String (RT);
               begin
                  if PTS = "f32" or else PTS = "f64" then
                     VC := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (V.Reg), To_String (V.Pir_Type), PTS,
                       Is_Unsigned => Is_Unsigned_Scalar (V.Ada_Type, To_String (V.Pir_Type))));
                     Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PTS & " " & To_String (VC) & ", " & To_String (RL));
                     Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PTS & " " & To_String (VC) & ", " & To_String (RH));
                  else
                     declare
                        Rng_N : constant TREE := D (AS_RANGE, Node);
                        Rng_T : TREE := V.Ada_Type;
                        V64   : Unbounded_String;
                        L64   : Unbounded_String;
                        H64   : Unbounded_String;
                     begin
                        if not Is_Void_Tree (Rng_N) and then KIND (Rng_N) = DN_RANGE
                          and then not Is_Void_Tree (D (AS_EXP1, Rng_N))
                          and then KIND (D (AS_EXP1, Rng_N)) in CLASS_EXP
                        then
                           Rng_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, D (AS_EXP1, Rng_N)));
                        end if;
                        V64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type));
                        L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RL), PTS, Rng_T));
                        H64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RH), PTS, Rng_T));
                        Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & To_String (V64) & ", " & To_String (L64));
                        Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & To_String (V64) & ", " & To_String (H64));
                     end;
                  end if;
               end;
               Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
               if Is_Not then
                  declare
                     N : constant String := Next_Reg (Ctx.E, "mnot");
                  begin
                     Emit_Inst (Ctx.E, N & " = xor.i8 " & InR & ", 1");
                     Res.Reg := To_Unbounded_String (N);
                  end;
               else
                  Res.Reg := To_Unbounded_String (InR);
               end if;
               Res.Kind     := EK_Scalar;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Ada_Type := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               Res.Align    := 1;
               return Res;
            end;

         when DN_TYPE_MEMBERSHIP =>
            return Emit_Type_Membership_Expr (Ctx, Node);

         when DN_ATTRIBUTE =>
            return Emit_Attribute (Ctx, Node, Target_Type);

         when DN_AGGREGATE =>
            return Emit_Aggregate_Expr (Ctx, Node, Target_Type);

         when DN_QUALIFIED_ALLOCATOR | DN_SUBTYPE_ALLOCATOR =>
            return Cg_Expr_Alloc.Emit_Allocator_Expr (Ctx, Node);

         when DN_USED_NAME_ID =>
            -- Inside a task body, the task type name denotes the currently executing task (LRM 9.1(7))
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Node)));
               TS  : TREE := CONST_VOID;
            begin
               if not Is_Void_Tree (Def) then
                  if (KIND (Def) in CLASS_TYPE_NAME or else KIND (Def) = DN_TASK_BODY_ID) then
                     TS := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def));
                  elsif KIND (Def) = DN_VARIABLE_ID then
                     TS := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                  end if;
               end if;
               if Is_Task_Type (TS) then
                  declare
                     Self_R : constant String := Emit_Enclosing_Task_Self_By_Key (Ctx, Tree_Key (TS));
                  begin
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Self_R);
                     Res.Pir_Type := To_Unbounded_String ("ptr");
                     Res.Ada_Type := TS;
                     Res.Align    := Target_Ptr_Align (Ctx);
                     return Res;
                  end;
               end if;
               declare
                  R : constant String := Next_Reg (Ctx.E, "unk");
               begin
                  Emit_Inst (Ctx.E, R & " = const.i32 0");
                  Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                  Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := Target_Scalar_Align (Ctx, 4);
                  return Res;
               end;
            end;

         when others =>
            declare
               R : constant String := Next_Reg (Ctx.E, "unk");
            begin
               Emit_Comment (Ctx.E, "Unhandled expr node: " & NODE_IMAGE (K));
               Emit_Inst (Ctx.E, R & " = const.i32 0");
               Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := Target_Scalar_Align (Ctx, 4);
               return Res;
            end;
      end case;
   end Emit_Expr;


end Cg_Expr;
