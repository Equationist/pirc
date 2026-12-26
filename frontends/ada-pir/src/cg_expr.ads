-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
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
      Is_Bit_Packed   : Boolean := False;
      Bit_Idx_Reg     : Unbounded_String;
      Packed_Word_B   : Natural := 0;
      Has_Static_Len1 : Boolean := False;
      Static_Len1     : Integer_64 := 0;
      Is_Fresh_Tmp    : Boolean := False;
      Is_Fresh_SS     : Boolean := False;
      Rec_Ptr         : Unbounded_String;
      Rec_Type        : TREE := (0, 0, 0);
   end record;

   -- Evaluate an expression (produces a scalar value, composite pointer, or slice descriptor)
   function Emit_Expr (Ctx : Context; Node : TREE; Target_Type : TREE := (0, 0, 0)) return Expr_Val;

   -- Evaluate an expression, optionally writing composite call result directly into Dest_Ret_Buf
   function Emit_Expr_Into
     (Ctx          : Context;
      Node         : TREE;
      Target_Type  : TREE;
      Dest_Ret_Buf : String;
      Dest_Align   : Natural := 0) return Expr_Val;

   -- Evaluate a string literal with optional applicable index bounds (e.g. slice assignment target)
   function Emit_String_Literal_Expr
     (Ctx               : Context;
      Node              : TREE;
      Target_Type       : TREE;
      Has_Target_Bounds : Boolean := False;
      Tgt_Lo            : String := "";
      Tgt_Hi            : String := "") return Expr_Val;

   -- Evaluate an lvalue (returns address pointer or slice descriptor for assignment/out param)
   function Emit_LValue (Ctx : Context; Node : TREE) return Expr_Val;

   -- Convert a composite value (packed<->unpacked Boolean array, array sliding/checks, record rep change)
   function Emit_Composite_Conversion
     (Ctx : Context;
      Src : Expr_Val;
      ET  : TREE) return Expr_Val;

   -- Resolve a bound Var_Info as either an lvalue (Load_Scalar=False) or rvalue (Load_Scalar=True)
   function Emit_Var_Ref
     (Ctx         : Context;
      V           : Var_Info;
      Def         : TREE;
      Load_Scalar : Boolean) return Expr_Val;

   -- Emit scalar cast/widening/narrowing between PIR types (int, float, ptr)
   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural;

   -- Emit a verifier-safe integer constant register for Pir_Ty (i8/i16/i32/i64)
   function Emit_Int_Const
     (Ctx    : Context;
      Val    : Integer_64;
      Pir_Ty : String;
      Prefix : String := "c") return String;

   -- Emit a float constant safely without overflowing f32 PIR immediates
   function Emit_Float_Const_Safe
     (Ctx               : Context;
      FV                : IEEE_Float_64;
      Pir_Ty            : String;
      Reg_Pfx           : String;
      Raise_On_Overflow : Boolean := True) return String;

   function Emit_Load_Field_Scalar
     (Ctx       : Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Prefix    : String := "fv";
      Max_Align : Natural := 8) return String;

   -- Widen any discrete scalar register to canonical signed i64 using its own Ada_Type signedness
   function Emit_Widen_To_I64
     (Ctx      : Context;
      Val_Reg  : String;
      Pir_Ty   : String;
      Ada_Type : TREE) return String;

   function Emit_Int_Convert
     (Ctx         : Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String;

   function Emit_Scalar_Coerce
     (Ctx         : Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String;

   -- Emit runtime checks (Constraint_Error by default, or explicit exception tag)
   procedure Emit_Check_Fail_If (Ctx : Context; Cond_Reg : String; Tag : String := "");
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
   procedure Emit_Null_Check (Ctx : Context; Ptr_Reg : String);
   procedure Emit_Discriminant_Check
     (Ctx        : Context;
      Rec_Ptr    : String;
      Target_Rec : TREE;
      Is_Access  : Boolean := False;
      Tag        : String := "");
   procedure Emit_Subtypes_Match_Check
     (Ctx         : Context;
      Src_T       : TREE;
      Dst_T       : TREE;
      Depth       : Natural := 0;
      For_Generic : Boolean := False);

   -- Emit runtime subtype range check on a scalar register against Ada_Type's bounds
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

   -- Emit initialization of a composite aggregate or expression into Dst_Ptr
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

   -- Elaborate subtype/type constraints & pre-evaluate record component non-discriminant constraints (LRM 3.2.1/3.7.2)
   procedure Emit_Type_Elab_Checks
     (Ctx                 : Context;
      T                   : TREE;
      Depth               : Natural := 0;
      Save_Allowed        : Boolean := True;
      Mark_Type           : TREE := CONST_VOID;
      Has_Real_Constraint : Boolean := False);

   -- Unified scalar conversion (float/fixed/discrete, signedness, narrowing & optional range check)
   function Emit_Typed_Scalar_Convert
     (Ctx         : Context;
      Val_Reg     : String;
      Src_Type    : TREE;
      Src_Pir     : String;
      Dst_Type    : TREE;
      Dst_Pir     : String;
      Check_Range : Boolean := False;
      Src_Exp     : TREE := CONST_VOID) return String;

   -- Compute runtime 'CONSTRAINED i8 value (0 or 1) for an actual record expression
   function Emit_Actual_Constrained (Ctx : Context; Act : TREE) return String;

   -- Save/load a scalar value into/from a stack/global slot for reuse without re-evaluation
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

   -- Load saved scalar subtype bounds (current subprogram, global, or static-link captured enclosing frame)
   procedure Try_Load_Saved_Range
     (Ctx    : Context;
      T      : TREE;
      Pir_Ty : out Unbounded_String;
      Lo_Reg : out Unbounded_String;
      Hi_Reg : out Unbounded_String;
      Found  : out Boolean);

   -- Load a saved constrained-record discriminant value (widened to i64) if available in current or enclosing scope
   procedure Try_Load_Saved_Disc_I64
     (Ctx       : Context;
      Rec_Type  : TREE;
      Disc_Idx  : Positive;
      Disc_Type : TREE;
      Out_Reg   : out Unbounded_String;
      Found     : out Boolean);

   -- Emit default initialization (discriminants, default record components, null access, tasks) into Dst_Ptr
   procedure Emit_Default_Init
     (Ctx                 : Context;
      Dst_Ptr             : String;
      Dst_Type            : TREE;
      Activate_Tasks      : Boolean := False;
      Max_Align           : Natural := 8;
      Allow_Stack_Dyn_Arr : Boolean := False);

   -- Create an Ada 83 task handle (ptr) for Task_Spec in current master
   function Emit_Create_Task_Handle
     (Ctx          : Context;
      Task_Spec    : TREE;
      Activate_Now : Boolean := False) return String;

   -- Evaluate a Duration expression into signed 64-bit nanoseconds (i64)
   function Emit_Duration_Ns
     (Ctx     : Context;
      Dur_Exp : TREE) return String;

   -- True if Node denotes a pragma SHARED variable (walking SM_RENAMES_OBJ and Var_Info.Is_Shared)
   function Is_Shared_Object (Ctx : Context; Node : TREE) return Boolean;

   -- Compute i32 entry index for EI (and optional family index Fam_Exp), honoring saved dynamic bounds (P3-4.10)
   function Emit_Entry_Index_Reg
     (Ctx     : Context;
      EI      : Entry_Info;
      Fam_Exp : TREE) return String;

   -- Emit composite copy from Src to Dst
   procedure Emit_Copy_Composite
     (Ctx         : Context;
      Dst_Ptr     : String;
      Src         : Expr_Val;
      Dst_Type    : TREE;
      Max_Align   : Natural := 8;
      Dst_Bit_Off : String := "";
      No_Alias    : Boolean := False);

   -- Canonical bit-packed pragma Pack Boolean array helpers (LSB-first, 1 bit per element)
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

   -- True if Src_T and Dst_T are distinct derived record base types with differing representation
   function Needs_Record_Rep_Conv
     (Ctx   : Context;
      Src_T : TREE;
      Dst_T : TREE) return Boolean;

   procedure Emit_Record_Rep_Copy_Into
     (Ctx        : Context;
      Dst_Ptr    : String;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Max_Align  : Natural := 8);

   function Emit_Alloc_Record_Rep_Copy
     (Ctx        : Context;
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
     (Ctx          : Context;
      Node         : TREE;
      Found        : out Boolean;
      Rec_Ptr      : out Unbounded_String;
      FE           : out Field_Entry;
      Comp_T       : out TREE;
      Base_Var_Def : out TREE;
      Rec_Type     : out TREE);

   -- Unified scalar writable target (DN_CONVERSION chains, bitfields, SM_REP enums, variant checks, pragma Shared)
   type Tree_Arr_8 is array (1 .. 8) of TREE;
   type Scalar_Target is record
      Is_BF         : Boolean := False;
      Is_Bit_Elem   : Boolean := False;
      Packed_Word_B : Natural := 0;
      Is_Shared     : Boolean := False;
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
     (Ctx   : Context;
      Act_N : TREE) return Scalar_Target;

   function Emit_Load_Scalar_Target
     (Ctx     : Context;
      Tgt     : Scalar_Target;
      Dst_T   : TREE := CONST_VOID;
      Dst_Pir : String := "";
      Src_Exp : TREE := CONST_VOID) return String;

   procedure Emit_Store_Scalar_Target
     (Ctx             : Context;
      Tgt             : Scalar_Target;
      Val_Reg         : String;
      Val_Pir         : String;
      Val_T           : TREE;
      Val_Exp         : TREE := CONST_VOID;
      Trust_Src_Range : Boolean := False);

   -- LRM 13.3: Encode/decode custom enumeration SM_REP codes at memory load/store boundaries
   function Emit_Mem_Encode_Scalar
     (Ctx     : Context;
      Val_Reg : String;
      Val_Pir : String;
      Ada_T   : TREE) return String;

   function Emit_Mem_Decode_Scalar
     (Ctx     : Context;
      Raw_Reg : String;
      Raw_Pir : String;
      Ada_T   : TREE) return String;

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

   -- Emit a subprogram call (shared by function calls and procedure calls)
   function Emit_Subp_Call
     (Ctx         : Context;
      Call_Node   : TREE;
      Is_Func     : Boolean;
      Target_Type : TREE := (0, 0, 0)) return Expr_Val;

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

   function Resolve_Array_View (Ctx : Context; V : Expr_Val) return Array_View;

   -- Populate / unpack a @__ada_arr_desc (or @__ada_arr_desc_<ND>) struct with ptr + i64 bounds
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

   -- Check exact i64 First/Last bounds equality across dims 1..NDims (raises Constraint_Error on mismatch)
   procedure Emit_Exact_Bounds_Check
     (Ctx    : Context;
      F1, L1 : Str_Array_4;
      F2, L2 : Str_Array_4;
      NDims  : Natural);

   -- Check that non-null i64 bounds [First_64 .. Last_64] belong to discrete subtype Idx_Type
   procedure Emit_Non_Null_Index_Check
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String;
      Idx_Type : TREE);

   -- Compute array bounds (First_Reg, Last_Reg as i64) for a given array Expr_Val & dimension (1-based)
   procedure Get_Array_Dim_Bounds
     (Ctx       : Context;
      Arr       : Expr_Val;
      Dim       : Natural;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String);

   -- Emit discrete index subtype bounds (First_R, Last_R as i64) for static or dynamic discrete type
   procedure Emit_Index_Bounds
     (Ctx      : Context;
      Idx_Type : TREE;
      First_R  : out Unbounded_String;
      Last_R   : out Unbounded_String);

   -- Compute 64-bit overflow-free dimension length: (Last >= First ? (Last - First + 1) : 0)
   function Emit_Dim_Len_I64
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String) return String;

   -- Compute exact 64-bit dimension length; raises Exc_Tag (Constraint_Error by default) if >= 2**63
   function Emit_Dim_Len_Checked_I64
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String;
      Exc_Tag  : String := "";
      No_Ovf   : Boolean := False) return String;

   type Bool_Array_4 is array (1 .. Max_Array_Dims) of Boolean;

   -- Unified Pass-1 array aggregate bounds resolver & choice validator (shared by DN_AGGREGATE and DN_RETURN)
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

   -- Compute super-null-safe, overflow-checked total element count & byte size (raises STORAGE_ERROR on overflow)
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

   -- Emit Ada 83 LRM 5.2.1(2) array length check across dims 1..NDims (with null-to-null allowance)
   procedure Emit_Array_Length_Check
     (Ctx   : Context;
      LHS   : Expr_Val;
      RHS   : Expr_Val;
      NDims : Natural);

   -- Emit discrete range endpoints (Low, High) in Pir_Ty for a DN_RANGE / DN_DISCRETE_SUBTYPE / DN_RANGE_ATTRIBUTE
   procedure Emit_Discrete_Range
     (Ctx      : Context;
      Rng_Node : TREE;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String);

   -- True if AN (up to Rem_D dims) has NO `others` at any dimension AND at least one
   -- dimension uses named associations (including mixed named/positional/string multi-D aggregates).
   function Is_Named_No_Others_Agg (AN : TREE; Rem_D : Natural) return Boolean;

   -- Look up pre-evaluated dynamic subtype bounds in Saved_Type_Ranges (checking both raw T
   -- and Subst_Resolve_Type (Ctx, T) and verifying scope ownership).
   procedure Try_Lookup_Saved_Range
     (Ctx   : Context;
      T     : TREE;
      SR    : out Saved_Range_Info;
      Found : out Boolean);

   -- RAII overlay restoring per-object (multi-id, nested, or cross-CU) frozen bounds/discriminants
   type Saved_Rng_Backup is record
      Key      : Unsigned_32 := 0;
      Had_Orig : Boolean := False;
      Orig     : Saved_Range_Info;
   end record;
   type Saved_Rng_Backup_Arr is array (1 .. Max_Array_Dims) of Saved_Rng_Backup;

   type Var_Saved_Overlay is record
      Rng_Count     : Natural := 0;
      Rngs          : Saved_Rng_Backup_Arr;
      Disc_Key      : Unsigned_32 := 0;
      Had_Disc      : Boolean := False;
      Orig_Disc     : Saved_Disc_Info;
      Has_Comp_Key  : Boolean := False;
      Prev_Comp_Key : Unsigned_32 := 0;
   end record;

   procedure Push_Var_Saved_Overlay
     (Ctx       : Context;
      Obj_Node  : TREE;
      Obj_Type  : TREE;
      Ov        : out Var_Saved_Overlay);

   procedure Pop_Var_Saved_Overlay
     (Ctx : Context;
      Ov  : Var_Saved_Overlay);

   -- Persist per-object frozen range/discriminant constraints (local capture + cross-CU export)
   procedure Save_Obj_Per_Var_Constraints
     (Ctx        : Context;
      Obj_Id     : TREE;
      Obj_Type   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean);

   -- Export a library-level named subtype's inherited frozen range/discriminants across CUs
   procedure Export_Inherited_Type_Constraints
     (Ctx    : Context;
      Dst_Id : TREE;
      Dst_T  : TREE);

   -- Bind enclosing record's discriminants around a discriminant-dependent component check
   procedure Bind_Record_Discs_For_Component
     (Ctx      : Context;
      Rec_Ptr  : String;
      Rec_Type : TREE;
      Scope    : in out Temp_Var_Scope);

   function Expr_Has_Unbound_Discr (Ctx : Context; Node : TREE; Depth : Natural := 0) return Boolean;

   function Emit_Clamp_Alloc_Size_I64
     (Ctx       : Context;
      Bytes_Reg : String;
      Min_Align : Natural := 1;
      Prefix    : String := "al") return String;

   procedure Emit_Deref_Access_Val
     (Ctx              : Context;
      Val              : in out Expr_Val;
      Pfx_Node         : TREE;
      Unpack_Uncon_Arr : Boolean := True);

   function Elem_Needs_Default_Init
     (Ctx    : Context;
      Elem_T : TREE;
      ETI    : Type_Info) return Boolean;

   procedure Emit_Default_Init_Array_Loop
     (Ctx            : Context;
      Base_Ptr       : String;
      Count_I64      : String;
      Elem_T         : TREE;
      ETI            : Type_Info;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8);

-- Internal shared declarations (flattened for Ada 83)
   -- Internal constants and generic dispatchers shared with Cg_Expr child packages
   F32_Max_Val : constant IEEE_Float_64 := 3.4028234663852886E+38;
   F64_Max_Val : constant IEEE_Float_64 := 1.7976931348623157E+308;

   generic
      with procedure On_Iter (Ctx : Context; Idx_I64 : String);
   procedure Emit_Counted_I64_Loop
     (Ctx       : Context;
      Count_I64 : String;
      Prefix    : String);

   -- Generic variant-part dispatcher (eliminates duplicated loops & dead blocks after `others`)
   generic
      with procedure On_Variant (Ctx : Context; Comp_List : TREE);
   procedure Emit_Dispatch_Variant_Part
     (Ctx       : Context;
      VP        : TREE;
      DV64      : String;
      Disc_Type : TREE;
      Prefix    : String);

end Cg_Expr;
