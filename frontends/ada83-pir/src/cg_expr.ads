-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with USERPK; use USERPK;
with DIANAMAN; use DIANAMAN;
with Cg_State; use Cg_State;

package Cg_Expr is

   type Expr_Kind is
     (EK_Scalar,
      EK_Addr,           -- Pointer to composite (record / constrained array)
      EK_Slice,          -- Unconstrained array / slice / string: (Ptr, First(1..4), Last(1..4))
      EK_Void);

   type Expr_Val is record
      Kind          : Expr_Kind := EK_Void;
      Reg           : Unbounded_String;
      Pir_Type      : Unbounded_String;
      Ada_Type      : TREE := (0, 0, 0);
      Align         : Natural := 4;
      NDims         : Natural := 0;
      First_Regs    : Str_Array_4;
      Last_Regs     : Str_Array_4;
      Is_Bit_Packed : Boolean := False;
      Bit_Idx_Reg   : Unbounded_String;
      Rec_Ptr       : Unbounded_String;
      Rec_Type      : TREE := (0, 0, 0);
   end record;

   -- Evaluate an expression (produces a scalar value, composite pointer, or slice descriptor)
   function Emit_Expr (Ctx : in out Context; Node : TREE; Target_Type : TREE := (0, 0, 0)) return Expr_Val;

   -- Evaluate an lvalue (returns address pointer or slice descriptor for assignment/out param)
   function Emit_LValue (Ctx : in out Context; Node : TREE) return Expr_Val;

   -- Emit scalar cast/widening/narrowing between PIR types (int, float, ptr)
   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural;

   -- Emit a verifier-safe integer constant register for Pir_Ty (i8/i16/i32/i64)
   function Emit_Int_Const
     (Ctx    : in out Context;
      Val    : Integer_64;
      Pir_Ty : String;
      Prefix : String := "c") return String;

   -- Emit a float constant safely without overflowing f32 PIR immediates
   function Emit_Float_Const_Safe
     (Ctx               : in out Context;
      FV                : IEEE_Float_64;
      Pir_Ty            : String;
      Reg_Pfx           : String;
      Raise_On_Overflow : Boolean := True) return String;

   function Emit_Load_Field_Scalar
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Prefix    : String := "fv";
      Max_Align : Natural := 8) return String;

   -- Widen any discrete scalar register to canonical signed i64 using its own Ada_Type signedness
   function Emit_Widen_To_I64
     (Ctx      : in out Context;
      Val_Reg  : String;
      Pir_Ty   : String;
      Ada_Type : TREE) return String;

   function Emit_Int_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String;

   function Emit_Scalar_Coerce
     (Ctx         : in out Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String;

   -- Emit runtime checks (Constraint_Error by default, or explicit exception tag)
   procedure Emit_Check_Fail_If (Ctx : in out Context; Cond_Reg : String; Tag : String := "");
   procedure Emit_Always_Raise
     (Ctx    : in out Context;
      Tag    : String := "";
      Prefix : String := "unr");
   procedure Emit_I64_Bounds_Check
     (Ctx   : in out Context;
      V64   : String;
      Lo_64 : String;
      Hi_64 : String;
      Tag   : String := "");
   procedure Emit_Float_Bounds_Check
     (Ctx    : in out Context;
      Val_R  : String;
      Pir_Ty : String;
      Lo_R   : String;
      Hi_R   : String;
      Tag    : String := "");
   procedure Emit_Null_Check (Ctx : in out Context; Ptr_Reg : String);
   procedure Emit_Discriminant_Check
     (Ctx        : in out Context;
      Rec_Ptr    : String;
      Target_Rec : TREE;
      Is_Access  : Boolean := False;
      Tag        : String := "");
   procedure Emit_Subtypes_Match_Check
     (Ctx         : in out Context;
      Src_T       : TREE;
      Dst_T       : TREE;
      Depth       : Natural := 0;
      For_Generic : Boolean := False);

   -- Emit runtime subtype range check on a scalar register against Ada_Type's bounds
   procedure Emit_Range_Check
     (Ctx        : in out Context;
      Val_Reg    : String;
      Val_Pir_Ty : String;
      Sub_Type   : TREE;
      Tag        : String := "");

   -- Emit initialization of a composite aggregate or expression into Dst_Ptr
   procedure Emit_Init_Composite
     (Ctx          : in out Context;
      Dst_Ptr      : String;
      Dst_Type     : TREE;
      Init_Node    : TREE;
      Dst_Firsts   : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts    : Str_Array_4 := (others => Null_Unbounded_String);
      Exact_Bounds : Boolean := False;
      Max_Align    : Natural := 8);

   -- Elaborate subtype/type constraints & pre-evaluate record component non-discriminant constraints (LRM 3.2.1/3.7.2)
   procedure Emit_Type_Elab_Checks
     (Ctx                 : in out Context;
      T                   : TREE;
      Depth               : Natural := 0;
      Save_Allowed        : Boolean := True;
      Mark_Type           : TREE := CONST_VOID;
      Has_Real_Constraint : Boolean := False);

   -- Unified scalar conversion (float/fixed/discrete, signedness, narrowing & optional range check)
   function Emit_Typed_Scalar_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      Src_Type    : TREE;
      Src_Pir     : String;
      Dst_Type    : TREE;
      Dst_Pir     : String;
      Check_Range : Boolean := False) return String;

   -- Compute runtime 'CONSTRAINED i8 value (0 or 1) for an actual record expression
   function Emit_Actual_Constrained (Ctx : in out Context; Act : TREE) return String;

   -- Save/load a scalar value into/from a stack/global slot for reuse without re-evaluation
   function Load_Saved_Slot
     (Ctx     : in out Context;
      Ptr_Str : String;
      Pir_Ty  : String;
      Align   : Natural;
      Is_Glob : Boolean) return String;

   procedure Save_Scalar_Slot
     (Ctx         : in out Context;
      Val_Reg     : String;
      Pir_Ty      : String;
      Align       : Natural;
      Ptr_Out     : out Unbounded_String;
      Is_Glob_Out : out Boolean);

   -- Load saved scalar subtype bounds (current subprogram, global, or static-link captured enclosing frame)
   function Try_Load_Saved_Range
     (Ctx    : in out Context;
      T      : TREE;
      Pir_Ty : out Unbounded_String;
      Lo_Reg : out Unbounded_String;
      Hi_Reg : out Unbounded_String) return Boolean;

   -- Load a saved constrained-record discriminant value (widened to i64) if available in current or enclosing scope
   function Try_Load_Saved_Disc_I64
     (Ctx       : in out Context;
      Rec_Type  : TREE;
      Disc_Idx  : Positive;
      Disc_Type : TREE;
      Out_Reg   : out Unbounded_String) return Boolean;

   -- True if an object renaming expression evaluates to an EK_Slice descriptor (@ada_rnd__ vs @ada_rnp__)
   function Is_Slice_Renaming_Expr
     (Ctx   : in out Context;
      Ren_E : TREE;
      ATy   : TREE) return Boolean;

   -- Emit default initialization (discriminants, default record components, null access, tasks) into Dst_Ptr
   procedure Emit_Default_Init
     (Ctx            : in out Context;
      Dst_Ptr        : String;
      Dst_Type       : TREE;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8);

   -- Create an Ada 83 task handle (ptr) for Task_Spec in current master
   function Emit_Create_Task_Handle
     (Ctx          : in out Context;
      Task_Spec    : TREE;
      Activate_Now : Boolean := False) return String;

   -- Evaluate a Duration expression into signed 64-bit nanoseconds (i64)
   function Emit_Duration_Ns
     (Ctx     : in out Context;
      Dur_Exp : TREE) return String;

   -- True if Node denotes a pragma SHARED variable (walking SM_RENAMES_OBJ and Var_Info.Is_Shared)
   function Is_Shared_Object (Ctx : Context; Node : TREE) return Boolean;

   -- Compute i32 entry index for EI (and optional family index Fam_Exp), honoring saved dynamic bounds (P3-4.10)
   function Emit_Entry_Index_Reg
     (Ctx     : in out Context;
      EI      : Entry_Info;
      Fam_Exp : TREE) return String;

   -- Emit composite copy from Src to Dst
   procedure Emit_Copy_Composite
     (Ctx         : in out Context;
      Dst_Ptr     : String;
      Src         : Expr_Val;
      Dst_Type    : TREE;
      Max_Align   : Natural := 8;
      Dst_Bit_Off : String := "");

   -- Canonical bit-packed pragma Pack Boolean array helpers (LSB-first, 1 bit per element)
   function Emit_Bit_Load
     (Ctx         : in out Context;
      Base_Ptr    : String;
      Bit_Idx_I64 : String) return String;

   procedure Emit_Bit_Store
     (Ctx         : in out Context;
      Base_Ptr    : String;
      Bit_Idx_I64 : String;
      Val_I8      : String);

   function Emit_Packed_Byte_Size
     (Ctx            : in out Context;
      Total_Bits_I64 : String) return String;

   procedure Emit_Packed_Tail_Mask
     (Ctx            : in out Context;
      Base_Ptr       : String;
      Total_Bits_I64 : String);

   procedure Emit_Packed_Bit_Copy
     (Ctx         : in out Context;
      Dst_Ptr     : String;
      Dst_Bit_Off : String;
      Src_Ptr     : String;
      Src_Bit_Off : String;
      Count_I64   : String;
      May_Alias   : Boolean := True);

   function Emit_Materialize_Bit_Slice
     (Ctx : in out Context;
      Src : Expr_Val) return Expr_Val;

   -- True if Src_T and Dst_T are distinct derived record base types with differing representation
   function Needs_Record_Rep_Conv
     (Ctx   : in out Context;
      Src_T : TREE;
      Dst_T : TREE) return Boolean;

   procedure Emit_Record_Rep_Copy_Into
     (Ctx        : in out Context;
      Dst_Ptr    : String;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Max_Align  : Natural := 8);

   function Emit_Alloc_Record_Rep_Copy
     (Ctx        : in out Context;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Reg_Pfx    : String := "rc") return String;

   -- Bitfield helpers for record representation clauses (LRM 13.4)
   function Is_Bitfield (FE : Field_Entry) return Boolean;
   function Uses_Bitfield_Access
     (Ctx       : Context;
      FE        : Field_Entry;
      Comp_Type : TREE) return Boolean;
   function Lookup_Record_Field_Key
     (Ctx   : Context;
      Rec_T : TREE;
      Def   : TREE) return Unsigned_32;

   -- True if Node names a non-component object (simple name or Pkg.Obj, not Rec.Comp)
   function Is_Non_Component_Object_Name (Ctx : Context; Node : TREE) return Boolean;

   -- Resolve a bitfield target (simple/selected bitfield renaming OR selected bitfield record component)
   -- Evaluates prefix LValue ONCE, derefs access prefix, and emits variant check when FE.In_Union.
   procedure Try_Resolve_Bitfield_Target
     (Ctx          : in out Context;
      Node         : TREE;
      Found        : out Boolean;
      Rec_Ptr      : out Unbounded_String;
      FE           : out Field_Entry;
      Comp_T       : out TREE;
      Base_Var_Def : out TREE);

   -- Unified scalar writable target (DN_CONVERSION chains, bitfields, SM_REP enums, variant checks, pragma Shared)
   type Tree_Arr_8 is array (1 .. 8) of TREE;
   type Scalar_Target is record
      Is_BF       : Boolean := False;
      Is_Bit_Elem : Boolean := False;
      Is_Shared   : Boolean := False;
      Dst_Ptr     : Unbounded_String;
      Bit_Idx_Reg : Unbounded_String;
      BF_FE       : Field_Entry;
      Inner_T    : TREE := CONST_VOID;
      Inner_Pir  : Unbounded_String;
      Inner_Al   : Natural := 4;
      N_Convs    : Natural := 0;
      Conv_Ts    : Tree_Arr_8 := (others => CONST_VOID);
      Outer_T    : TREE := CONST_VOID;
      Obj_Node   : TREE := CONST_VOID;
      Rec_Ptr    : Unbounded_String;
      Rec_Type   : TREE := CONST_VOID;
   end record;

   function Resolve_Scalar_Target
     (Ctx   : in out Context;
      Act_N : TREE) return Scalar_Target;

   function Emit_Load_Scalar_Target
     (Ctx     : in out Context;
      Tgt     : Scalar_Target;
      Dst_T   : TREE := CONST_VOID;
      Dst_Pir : String := "") return String;

   procedure Emit_Store_Scalar_Target
     (Ctx     : in out Context;
      Tgt     : Scalar_Target;
      Val_Reg : String;
      Val_Pir : String;
      Val_T   : TREE);

   -- LRM 13.3: Encode/decode custom enumeration SM_REP codes at memory load/store boundaries
   function Emit_Mem_Encode_Scalar
     (Ctx     : in out Context;
      Val_Reg : String;
      Val_Pir : String;
      Ada_T   : TREE) return String;

   function Emit_Mem_Decode_Scalar
     (Ctx     : in out Context;
      Raw_Reg : String;
      Raw_Pir : String;
      Ada_T   : TREE) return String;

   procedure Emit_Variant_Check_For_Field
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_T     : TREE;
      Field_Def : TREE;
      Use_CK    : Unsigned_32);

   function Emit_Bitfield_Load
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      FE        : Field_Entry;
      Comp_Type : TREE) return String;

   procedure Emit_Bitfield_Store
     (Ctx          : in out Context;
      Rec_Ptr      : String;
      FE           : Field_Entry;
      Val_Reg      : String;
      Val_Pir_Type : String;
      Comp_Type    : TREE);

   -- Emit a subprogram call (shared by function calls and procedure calls)
   function Emit_Subp_Call
     (Ctx      : in out Context;
      Call_Node : TREE;
      Is_Func  : Boolean) return Expr_Val;

   -- Normalized view of any array value (EK_Slice or constrained EK_Addr), with 64-bit bounds
   type Array_View is record
      Data_Ptr   : Unbounded_String;
      Ada_Type   : TREE := (0, 0, 0);
      Elem_Type  : TREE := (0, 0, 0);
      Elem_Size  : Natural := 1;
      Elem_Align : Natural := 1;
      NDims      : Natural := 1;
      Firsts     : Str_Array_4; -- i64 bound registers
      Lasts      : Str_Array_4; -- i64 bound registers
   end record;

   function Resolve_Array_View (Ctx : in out Context; V : Expr_Val) return Array_View;

   -- Populate / unpack a @__ada_arr_desc (or @__ada_arr_desc_<ND>) struct with ptr + i64 bounds
   procedure Emit_Store_Arr_Desc
     (Ctx      : in out Context;
      Desc_Ptr : String;
      Data_Ptr : String;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      ND       : Natural;
      Desc_Ty  : String := "@__ada_arr_desc";
      Align    : Natural := 8);

   procedure Emit_Unpack_Arr_Desc
     (Ctx      : in out Context;
      Desc_Ptr : String;
      Des_T    : TREE;
      Out_Val  : out Expr_Val;
      Desc_Ty  : String := "@__ada_arr_desc";
      Align    : Natural := 8);

   -- Check exact i64 First/Last bounds equality across dims 1..NDims (raises Constraint_Error on mismatch)
   procedure Emit_Exact_Bounds_Check
     (Ctx    : in out Context;
      F1, L1 : Str_Array_4;
      F2, L2 : Str_Array_4;
      NDims  : Natural);

   -- Check that non-null i64 bounds [First_64 .. Last_64] belong to discrete subtype Idx_Type
   procedure Emit_Non_Null_Index_Check
     (Ctx      : in out Context;
      First_64 : String;
      Last_64  : String;
      Idx_Type : TREE);

   -- Compute array bounds (First_Reg, Last_Reg as i64) for a given array Expr_Val & dimension (1-based)
   procedure Get_Array_Dim_Bounds
     (Ctx       : in out Context;
      Arr       : Expr_Val;
      Dim       : Natural;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String);

   -- Emit discrete index subtype bounds (First_R, Last_R as i64) for static or dynamic discrete type
   procedure Emit_Index_Bounds
     (Ctx      : in out Context;
      Idx_Type : TREE;
      First_R  : out Unbounded_String;
      Last_R   : out Unbounded_String);

   -- Compute 64-bit overflow-free dimension length: (Last >= First ? (Last - First + 1) : 0)
   function Emit_Dim_Len_I64
     (Ctx      : in out Context;
      First_64 : String;
      Last_64  : String) return String;

   -- Compute exact 64-bit dimension length; raises Exc_Tag (Constraint_Error by default) if >= 2**63
   function Emit_Dim_Len_Checked_I64
     (Ctx      : in out Context;
      First_64 : String;
      Last_64  : String;
      Exc_Tag  : String := "") return String;

   -- Compute positional/string upper bound Lo_64 + Count - 1 with 64-bit overflow & LRM 4.2(4) underflow checks
   function Emit_Range_End_Checked_I64
     (Ctx        : in out Context;
      Lo_64      : String;
      Count      : Integer_64;
      Hi_64      : String;
      Base_Idx_T : TREE) return String;

   type Bool_Array_4 is array (1 .. Max_Array_Dims) of Boolean;

   -- Unified Pass-1 array aggregate bounds resolver & choice validator (shared by DN_AGGREGATE and DN_RETURN)
   procedure Emit_Agg_Pass1_Bounds
     (Ctx         : in out Context;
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
     (Ctx      : in out Context;
      Rng_Keys : U32_Vecs.Vector;
      Exp_Keys : U32_Vecs.Vector);

   -- Compute super-null-safe, overflow-checked total element count & byte size (raises STORAGE_ERROR on overflow)
   procedure Emit_Array_Byte_Size_I64
     (Ctx           : in out Context;
      Firsts        : Str_Array_4;
      Lasts         : Str_Array_4;
      NDims         : Natural;
      Elem_Sz       : Natural;
      Tot_Elems     : out Unbounded_String;
      Tot_Bytes     : out Unbounded_String;
      Is_Bit_Packed : Boolean := False);

   -- Emit Ada 83 LRM 5.2.1(2) array length check across dims 1..NDims (with null-to-null allowance)
   procedure Emit_Array_Length_Check
     (Ctx   : in out Context;
      LHS   : Expr_Val;
      RHS   : Expr_Val;
      NDims : Natural);

   -- Emit discrete range endpoints (Low, High) in Pir_Ty for a DN_RANGE / DN_DISCRETE_SUBTYPE / DN_RANGE_ATTRIBUTE
   procedure Emit_Discrete_Range
     (Ctx      : in out Context;
      Rng_Node : TREE;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String);

   -- True if AN (up to Rem_D dims) has NO `others` at any dimension AND at least one
   -- dimension uses named associations (including mixed named/positional/string multi-D aggregates).
   function Is_Named_No_Others_Agg (AN : TREE; Rem_D : Natural) return Boolean;

   -- Look up pre-evaluated dynamic subtype bounds in Saved_Type_Ranges (checking both raw T
   -- and Subst_Resolve_Type (Ctx, T) and verifying scope ownership).
   function Try_Lookup_Saved_Range
     (Ctx : Context;
      T   : TREE;
      SR  : out Saved_Range_Info) return Boolean;

   -- RAII overlay restoring per-object (multi-id, nested, or cross-CU) frozen bounds/discriminants
   type Saved_Rng_Backup is record
      Key      : Unsigned_32 := 0;
      Had_Orig : Boolean := False;
      Orig     : Saved_Range_Info;
   end record;
   type Saved_Rng_Backup_Arr is array (1 .. Max_Array_Dims) of Saved_Rng_Backup;

   type Var_Saved_Overlay is record
      Rng_Count : Natural := 0;
      Rngs      : Saved_Rng_Backup_Arr;
      Disc_Key  : Unsigned_32 := 0;
      Had_Disc  : Boolean := False;
      Orig_Disc : Saved_Disc_Info;
   end record;

   procedure Push_Var_Saved_Overlay
     (Ctx       : in out Context;
      Obj_Node  : TREE;
      Obj_Type  : TREE;
      Ov        : out Var_Saved_Overlay);

   procedure Pop_Var_Saved_Overlay
     (Ctx : in out Context;
      Ov  : Var_Saved_Overlay);

   -- Persist per-object frozen range/discriminant constraints (local capture + cross-CU export)
   procedure Save_Obj_Per_Var_Constraints
     (Ctx        : in out Context;
      Obj_Id     : TREE;
      Obj_Type   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean);

   -- Export a library-level named subtype's inherited frozen range/discriminants across CUs
   procedure Export_Inherited_Type_Constraints
     (Ctx    : in out Context;
      Dst_Id : TREE;
      Dst_T  : TREE);

   -- Bind enclosing record's discriminants around a discriminant-dependent component check
   procedure Bind_Record_Discs_For_Component
     (Ctx      : in out Context;
      Rec_Ptr  : String;
      Rec_Type : TREE;
      Scope    : in out Temp_Var_Scope);

   function Expr_Has_Unbound_Discr (Ctx : Context; Node : TREE; Depth : Natural := 0) return Boolean;

   function Emit_Clamp_Alloc_Size_I64
     (Ctx       : in out Context;
      Bytes_Reg : String;
      Min_Align : Natural := 1;
      Prefix    : String := "al") return String;

   procedure Emit_Deref_Access_Val
     (Ctx              : in out Context;
      Val              : in out Expr_Val;
      Pfx_Node         : TREE;
      Unpack_Uncon_Arr : Boolean := True);

   function Elem_Needs_Default_Init
     (Ctx    : Context;
      Elem_T : TREE;
      ETI    : Type_Info) return Boolean;

   procedure Emit_Default_Init_Array_Loop
     (Ctx            : in out Context;
      Base_Ptr       : String;
      Count_I64      : String;
      Elem_T         : TREE;
      ETI            : Type_Info;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8);

private

   -- Internal helpers shared with Cg_Expr child packages
   function Format_Int_Imm_For_Pir (Val : Integer_64; Pir_Ty : String) return String;
   function Min_Signed_For_Pir (Pir_Ty : String) return Long_Long_Integer;
   procedure Get_Pir_Int_Bounds
     (Pir_Ty      : String;
      Is_Unsigned : Boolean;
      Min_Val     : out Long_Long_Integer;
      Max_Val     : out Long_Long_Integer);

   function Emit_Fixed_Ticks_To_F64
     (Ctx     : in out Context;
      Val_Reg : String;
      Fixed_T : TREE;
      Prefix  : String := "fx") return String;

   function Emit_F64_To_Fixed_Ticks
     (Ctx     : in out Context;
      F_Reg   : String;
      F_Pir   : String;
      Fixed_T : TREE;
      Dst_Pir : String;
      Tag     : String := "") return String;

   function Is_Access_To_Uncon_Array (Ctx : Context; T : TREE) return Boolean;

   -- Generic variant-part dispatcher (eliminates duplicated loops & dead blocks after `others`)
   generic
      with procedure On_Variant (Ctx : in out Context; Comp_List : TREE);
   procedure Emit_Dispatch_Variant_Part
     (Ctx       : in out Context;
      VP        : TREE;
      DV64      : String;
      Disc_Type : TREE;
      Prefix    : String);

   -- Emit a static scalar value (numeric literal, named number, or static constant)
   function Emit_Static_Scalar_Value
     (Ctx         : in out Context;
      SV          : TREE;
      Raw_ET      : TREE;
      Target_Type : TREE;
      Reg_Pfx     : String) return Expr_Val;

   -- Unified storage pool ('STORAGE_SIZE) lookup & global symbol emission (shared by allocators, Unchecked_Deallocation, 'STORAGE_SIZE)
   type Storage_Pool_Info is record
      Found       : Boolean := False;
      Owner_Type  : TREE := CONST_VOID;
      SS_Expr     : TREE := CONST_VOID;
      Is_Lib_Pool : Boolean := False;
      Used_Sym    : Unbounded_String;
      SS_Sym      : Unbounded_String;
   end record;

   function Resolve_Storage_Pool_Info
     (Ctx          : Context;
      Raw_Type     : TREE;
      Include_Task : Boolean := False) return Storage_Pool_Info;

   function Emit_Pool_Used_Ptr
     (Ctx : in out Context;
      PI  : Storage_Pool_Info) return String;

   function Emit_Load_Storage_Size_I64
     (Ctx         : in out Context;
      PI          : Storage_Pool_Info;
      Target_Type : TREE := CONST_VOID) return String;

   -- Canonical discrete attribute function emitter ('POS, 'VAL, 'SUCC, 'PRED, 'IMAGE, 'VALUE)
   -- shared by Cg_Expr.Attr and Cg_Expr.Call (both direct and renamed attribute functions)
   function Emit_Discrete_Attr_Op
     (Ctx      : in out Context;
      AName    : String;
      Pfx_T    : TREE;
      Res_Type : TREE;
      Arg_N    : TREE) return Expr_Val;

   procedure Ensure_Enum_Tables_Pkg
     (Ctx       : in out Context;
      Base_Enum : TREE;
      Ptrs_Sym  : out Unbounded_String;
      Count     : out Natural);

   function Find_Enum_Rep_Type (Ctx : Context; T : TREE) return TREE;
   function Enum_Rep_Has_Negative (BT : TREE) return Boolean;
   function Emit_Enum_Rep_Table (Ctx : in out Context; BT : TREE; Count : out Natural) return String;
   function Emit_Enum_Pos_To_Rep_I64
     (Ctx    : in out Context;
      BT     : TREE;
      Val_R  : String;
      Pir_Ty : String) return String;
   function Emit_Enum_Rep_I64_To_Pos
     (Ctx     : in out Context;
      BT      : TREE;
      Rep_I64 : String) return String;

   function Emit_Field_Addr
     (Ctx     : in out Context;
      Rec_Ptr : String;
      Rec_Pir : String;
      FE      : Field_Entry;
      Prefix  : String := "fp") return String;

   procedure Emit_Store_Field_Scalar
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Val_Reg   : String;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Max_Align : Natural := 8);

   function Emit_Load_Field_I64
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Max_Align : Natural := 8) return String;

   function Type_Has_Dyn_Arr
     (Ctx   : in out Context;
      T     : TREE;
      Depth : Natural := 0) return Boolean;

   procedure Emit_Deep_Copy_Elem_At
     (Ctx       : in out Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8);

   function Emit_Variant_Choice_Match
     (Ctx       : in out Context;
      DV64      : String;
      Disc_Type : TREE;
      Choice_S  : TREE;
      Is_Others : out Boolean) return String;

end Cg_Expr;
