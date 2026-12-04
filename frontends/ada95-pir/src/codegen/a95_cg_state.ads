-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Code generation state, type layouts, tagged vtable/Tag descriptors,
-- variable/subprogram/task/protected bindings, static links, and unified
-- scope cleanup (masters, finalization, secondary stack, dynamic stack).

with A95_Containers.Hashed_Maps;
with A95_Containers.Hashed_Sets;
with A95_Containers.String_Maps;
with A95_Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with A95_Ids; use A95_Ids;
with A95_Sem;
with A95_Univ;
with Asis.Store;
with Pir_Emit;

package A95_CG_State is

   Max_Array_Dims : constant Natural := 16;
   Arr_Desc_Size  : constant Natural := 8 + 2 * Max_Array_Dims * 8; -- ptr + 16*(lo, hi) = 264 bytes

   type Type_Kind is
     (TK_Scalar,
      TK_Record,
      TK_Constrained_Array,
      TK_Unconstrained_Array,
      TK_Fat_Subp,
      TK_Class_Wide,
      TK_Protected,
      TK_Task,
      TK_Void);

   type Dim_Bound is record
      Is_Static : Boolean    := False;
      First     : Integer_64 := 0;
      Last      : Integer_64 := 0;
      Idx_Type  : Node_Id    := Nil_Node_Id;
   end record;

   type Dim_Array is array (1 .. Max_Array_Dims) of Dim_Bound;
   type Str_Array is array (1 .. Max_Array_Dims) of Unbounded_String;

   type Type_Info is record
      Kind          : Type_Kind := TK_Void;
      Pir_Type      : Unbounded_String;
      Byte_Size     : Natural := 0;
      Align         : Natural := 1;
      NDims         : Natural := 0;
      Dims          : Dim_Array;
      Elem_Type     : Node_Id := Nil_Node_Id;
      Is_Dynamic    : Boolean := False;
      Is_Bit_Packed : Boolean := False;
      Comp_Stride   : Natural := 0;
      Has_Enum_Rep  : Boolean := False;
      Is_Unsigned   : Boolean := False;
      Is_Modular    : Boolean := False;
      Modulus_U64   : Unsigned_64 := 0;
      Is_Float      : Boolean := False;
      Is_Fixed      : Boolean := False;
      Is_Tagged     : Boolean := False;
      Is_Controlled : Boolean := False;
      Tag_Sym       : Unbounded_String;
      Vtable_Sym    : Unbounded_String;
      Num_Prims     : Natural := 0;
   end record;

   package Type_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Type_Info,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   type Field_Entry is record
      Field_Idx           : Natural := 0;
      Byte_Offset         : Natural := 0;
      Field_Size          : Natural := 0;
      Has_Explicit_Offset : Boolean := False;
      Bit_Offset          : Natural := 0;
      Bit_Size            : Natural := 0;
      In_Variant          : Boolean := False;
   end record;

   -- True when a record component of an unconstrained/dynamic array subtype is
   -- laid out inline as flat element bytes by a record representation clause
   -- (RM 13.5.1), rather than as an inline @AdaArrDesc heap descriptor.
   function Field_Is_Inline_Array (FE : Field_Entry; CTI : Type_Info) return Boolean;

   -- Key = (Rec_Type_Node << 32) | Comp_Def_Node
   function Pair_Hash (K : Unsigned_64) return A95_Containers.Hash_Type;
   function Make_Pair_Key (A, B : Node_Id) return Unsigned_64;

   package Field_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Unsigned_64,
      Element_Type    => Field_Entry,
      Hash            => Pair_Hash,
      Equivalent_Keys => "=");

   type Var_Kind is
     (VK_Global,
      VK_Global_Ptr,
      VK_Local_Alloca,
      VK_Local_Ptr,
      VK_Param_Val,
      VK_Param_Ptr,
      VK_Uncon_Array_Param,
      VK_Dyn_Array,
      VK_Const_Int,
      VK_Const_Float);

   type Var_Info is record
      Kind            : Var_Kind := VK_Local_Alloca;
      Pir_Name        : Unbounded_String;
      Pir_Type        : Unbounded_String;
      Ada_Type        : Node_Id := Nil_Node_Id;
      Align           : Natural := 4;
      Owner_Subp      : Node_Id := Nil_Node_Id;
      Captured_Slot   : Integer := -1;
      NDims           : Natural := 0;
      First_Regs      : Str_Array;
      Last_Regs       : Str_Array;
      Has_Desc        : Boolean := False;
      Desc_Global     : Unbounded_String;
      Const_I64       : Integer_64 := 0;
      Const_F64       : IEEE_Float_64 := 0.0;
      Constrained_Reg : Unbounded_String;
      Is_Constrained  : Boolean := False;
      Acc_Level_Reg   : Unbounded_String;
      Is_Volatile     : Boolean := False;
      Is_Atomic       : Boolean := False;
   end record;

   package Var_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Var_Info,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   type Subp_Info is record
      Pir_Name      : Unbounded_String;
      Decl_Node     : Node_Id := Nil_Node_Id;
      Needs_SL      : Boolean := False;
      Has_Frame     : Boolean := False;
      Frame_Type    : Unbounded_String;
      Parent_Subp   : Node_Id := Nil_Node_Id;
      Is_Function   : Boolean := False;
      Ret_Composite : Boolean := False;
      Ret_Uncon_Arr : Boolean := False;
      Ret_ClassWide : Boolean := False;
      Ret_By_Ref    : Boolean := False;
      Ret_Type      : Node_Id := Nil_Node_Id;
      Is_C_Import   : Boolean := False;
      Is_C_Export   : Boolean := False;
      Elab_Flag     : Unbounded_String;
      Thunk_Sym     : Unbounded_String; -- wrapper taking (%__sl, args...) for 'Access
   end record;

   package Subp_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Subp_Info,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   -- Task & Protected object codegen metadata
   type Entry_CG_Info is record
      Owner_Node    : Node_Id := Nil_Node_Id; -- task or protected decl
      Is_Protected  : Boolean := False;
      Base_Idx      : Natural := 0;
      Is_Family     : Boolean := False;
      Fam_Lo        : Integer_64 := 0;
      Fam_Hi        : Integer_64 := 0;
      Pkt_Type      : Unbounded_String;
      Has_Params    : Boolean := False;
      Barrier_Fn    : Unbounded_String;
      Body_Fn       : Unbounded_String;
   end record;

   package Entry_CG_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Entry_CG_Info,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   type Task_CG_Info is record
      Body_Fn     : Unbounded_String;
      Num_Entries : Natural := 0;
      Parent_Subp : Node_Id := Nil_Node_Id;
      Needs_SL    : Boolean := False;
      Priority    : Integer := 0;
      Stack_Bytes : Integer_64 := 0;
   end record;

   package Task_CG_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Task_CG_Info,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   type Prot_CG_Info is record
      Num_Entries : Natural := 0;
      Barrier_Tbl : Unbounded_String; -- global array of barrier fn ptrs
      Body_Tbl    : Unbounded_String; -- global array of entry body fn ptrs
      Data_Size   : Natural := 0;
      Ceiling_Prio : Integer := 0;
   end record;

   package Prot_CG_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Prot_CG_Info,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   -- Control-flow, exception, and unified LIFO cleanup stacks
   type Loop_Entry is record
      Loop_Node     : Node_Id := Nil_Node_Id;
      Exit_Label    : Unbounded_String;
      Cleanup_Depth : Natural := 0;
   end record;
   package Loop_Vecs is new A95_Containers.Vectors (Natural, Loop_Entry);

   type Cleanup_Kind is (CK_Master, CK_Fin_List, CK_SS_Mark, CK_SP_Mark, CK_Prot_Lock, CK_Prot_Read_Lock);
   type Cleanup_Entry is record
      Kind : Cleanup_Kind := CK_Master;
      Reg  : Unbounded_String;
   end record;
   package Cleanup_Vecs is new A95_Containers.Vectors (Natural, Cleanup_Entry);

   type Handler_Entry is record
      Handler_Label : Unbounded_String;
      Current_Exn   : Unbounded_String;
      In_Handler    : Boolean := False;
      Cleanup_Depth : Natural := 0;
   end record;
   package Handler_Vecs is new A95_Containers.Vectors (Natural, Handler_Entry);

   type Copy_Out_Entry is record
      Ptr_Reg   : Unbounded_String;
      Loc_Reg   : Unbounded_String;
      Pir_Type  : Unbounded_String;
      Align     : Natural := 4;
      Ada_Type  : Node_Id := Nil_Node_Id;
      Byte_Size : Natural := 0;
   end record;
   package Copy_Out_Vecs is new A95_Containers.Vectors (Natural, Copy_Out_Entry);

   package Node_Str_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Unbounded_String,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   package Node_Int_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Integer,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   package Node_Sets is new A95_Containers.Hashed_Sets
     (Element_Type        => Node_Id,
      Hash                => A95_Ids.Hash,
      Equivalent_Elements => "=");

   package Str_Str_Maps is new A95_Containers.String_Maps
     (Element_Type    => Unbounded_String);

   type Context_Rec is limited record
      E             : Pir_Emit.Emitter;
      Sem           : A95_Sem.Sem_Context := null;
      Enable_Checks : Boolean := True;
      Emit_Main     : Boolean := True;
      Target_Triple : Unbounded_String;
      Ptr_Bytes     : Positive := 8;
      Cur_Unit      : Unit_Id := Nil_Unit_Id;

      Types         : Type_Maps.Map;
      In_Prog_Recs  : Node_Sets.Set;
      Fields        : Field_Maps.Map;
      Vars          : Var_Maps.Map;
      Subps         : Subp_Maps.Map;
      Tasks         : Task_CG_Maps.Map;
      Prots         : Prot_CG_Maps.Map;
      Entries       : Entry_CG_Maps.Map;
      Exc_Tags      : Node_Str_Maps.Map;
      Tag_Syms      : Node_Str_Maps.Map;
      C_Extern_Sigs : Str_Str_Maps.Map;
      Str_Literals  : Str_Str_Maps.Map;
      Label_Cleanups : Node_Int_Maps.Map;
      Dyn_Sub_Lo    : Node_Str_Maps.Map;
      Dyn_Sub_Hi    : Node_Str_Maps.Map;
      Acc_Collections : Node_Str_Maps.Map;
      Pending_Stream_Thunks : Asis.Store.Node_Vecs.Vector;
      Emitted_Stream_Thunks : Node_Sets.Set;
      Pending_Ctrl_Thunks   : Asis.Store.Node_Vecs.Vector;
      Emitted_Ctrl_Thunks   : Node_Sets.Set;

      -- Current subprogram / task / protected state
      Cur_Subp_Node  : Node_Id := Nil_Node_Id;
      Cur_Ret_Type   : Node_Id := Nil_Node_Id;
      Cur_Ret_Comp   : Boolean := False;
      Cur_Ret_Uncon  : Boolean := False;
      Cur_Ret_By_Ref : Boolean := False;
      Cur_Ret_Ptr    : Unbounded_String;
      Cur_Frame_Reg  : Unbounded_String;
      Cur_Frame_Type : Unbounded_String;
      Cur_Frame_Slots : Node_Int_Maps.Map;
      Cur_SL_Reg     : Unbounded_String;
      Cur_Master_Reg : Unbounded_String;
      Cur_Fin_Reg    : Unbounded_String;
      Cur_Task_Reg   : Unbounded_String;
      Cur_Prot_Reg   : Unbounded_String;
      Cur_Is_Func    : Boolean := False;

      Loops          : Loop_Vecs.Vector;
      Handlers       : Handler_Vecs.Vector;
      Cleanups       : Cleanup_Vecs.Vector;
      Copy_Outs      : Copy_Out_Vecs.Vector;
   end record;

   type Context is access Context_Rec;

   type Subp_State_Snapshot is record
      Cur_Subp_Node  : Node_Id := Nil_Node_Id;
      Cur_Ret_Type   : Node_Id := Nil_Node_Id;
      Cur_Ret_Comp   : Boolean := False;
      Cur_Ret_Uncon  : Boolean := False;
      Cur_Ret_By_Ref : Boolean := False;
      Cur_Ret_Ptr    : Unbounded_String;
      Cur_Frame_Reg  : Unbounded_String;
      Cur_Frame_Type : Unbounded_String;
      Cur_Frame_Slots : Node_Int_Maps.Map;
      Cur_SL_Reg     : Unbounded_String;
      Cur_Master_Reg : Unbounded_String;
      Cur_Fin_Reg    : Unbounded_String;
      Cur_Task_Reg   : Unbounded_String;
      Cur_Prot_Reg   : Unbounded_String;
      Cur_Is_Func    : Boolean := False;
      Loops          : Loop_Vecs.Vector;
      Handlers       : Handler_Vecs.Vector;
      Cleanups       : Cleanup_Vecs.Vector;
      Copy_Outs      : Copy_Out_Vecs.Vector;
   end record;

   procedure Init_Context
     (Ctx           : in out Context;
      Sem           : A95_Sem.Sem_Context;
      Target_Triple : String;
      Enable_Checks : Boolean;
      Emit_Main     : Boolean;
      Ptr_Bytes     : Positive := 8);

   function Save_Subp_State (Ctx : Context) return Subp_State_Snapshot;
   procedure Reset_Subp_State (Ctx : Context);
   procedure Restore_Subp_State (Ctx : Context; Snap : Subp_State_Snapshot);

   -- Type layout & PIR type emission
   function Get_Type_Info (Ctx : Context; T : Node_Id) return Type_Info;
   function Type_Needs_Deep_Copy (Ctx : Context; T : Node_Id) return Boolean;
   function Get_Arr_Desc_Type (Ctx : Context; NDims : Natural) return String;
   function Elem_Storage_Size (TI : Type_Info) return Natural;
   function Elem_Storage_Align (TI : Type_Info) return Natural;
   function Elem_Storage_Pir_Type (Ctx : Context; TI : Type_Info) return String;

   -- Shared AST, type, discriminant & storage-pool helpers
   function Strip_At (S : String) return String;
   function Sanitize_Ident (S : String) return String;
   function Sanitize_Unit_Name (S : String) return String;
   function Safe_Align (A : Natural) return Positive;
   function Sel_Node (Cond : Boolean; T, F : Node_Id) return Node_Id;
   function Sel_Slice (Cond : Boolean; T, F : List_Slice) return List_Slice;
   function Safe_C1 (N : Node_Id) return Node_Id;
   function Safe_C2 (N : Node_Id) return Node_Id;
   function Safe_Decl_Of_Def (Def : Node_Id) return Node_Id;
   function Safe_Full_Base (T : Node_Id) return Node_Id;
   function Opt_Pir_Type (U : Unbounded_String; Fallback : String) return String;
   procedure Find_Registered_Var
     (Ctx   : Context;
      Def   : Node_Id;
      Decl  : Node_Id;
      V     : out Var_Info;
      Found : out Boolean);
   function Resolve_Type_Mark (Mark : Node_Id) return Node_Id;
   function Has_Defaulted_Discriminants (T : Node_Id) return Boolean;
   function Is_Unconstrained_With_Derived (T : Node_Id) return Boolean;
   function Type_Has_Tasks (Ctx : Context; T : Node_Id) return Boolean;
   function Type_Has_Controlled_Parts
     (Ctx   : Context;
      T     : Node_Id;
      Depth : Natural := 0) return Boolean;
   function Is_Return_By_Ref_Type
     (Ctx   : Context;
      T     : Node_Id;
      Depth : Natural := 0) return Boolean;
   function Get_Fixed_Small_UR (Ctx : Context; T : Node_Id) return A95_Univ.Univ_Real;
   function Get_Fixed_Small_F64 (Ctx : Context; T : Node_Id) return IEEE_Float_64;
   function Get_Fixed_Inv_Small_F64 (Ctx : Context; T : Node_Id) return IEEE_Float_64;
   procedure Is_Unbounded_String_Type
     (T       : Node_Id;
      Found   : out Boolean;
      Is_Wide : out Boolean);
   function Find_Storage_Pool_Expr (Acc_T : Node_Id) return Node_Id;
   function Find_Pool_Subp
     (Ctx           : Context;
      Pool_T        : Node_Id;
      Subp_Name_Low : String) return Node_Id;
   procedure Collect_Record_Discs
     (Rec_Type   : Node_Id;
      Disc_Defs  : out Asis.Store.Node_Vecs.Vector;
      Disc_Types : out Asis.Store.Node_Vecs.Vector);
   function Resolve_Disc_Assoc_Index
     (Disc_Defs : Asis.Store.Node_Vecs.Vector;
      Sel_Node  : Node_Id;
      Pos_Idx   : Positive) return Natural;

   -- Tagged type descriptors & vtables
   function Tag_Stream_Thunk_Sym (Ctx : Context; Spec_T : Node_Id; Kind : String) return String;
   function Tag_Ctrl_Thunk_Sym (Ctx : Context; Spec_T : Node_Id; Kind : String) return String;
   function Ensure_Tag_Descriptor (Ctx : Context; Type_Decl : Node_Id) return String;
   function Ensure_Latin1_To_Basic_Table (Ctx : Context) return String;

   -- Symbol mangling & externs
   function Mangle_Name (Ctx : Context; Def_Or_Decl : Node_Id; Prefix : String := "ada") return String;
   function Global_Var_Sym (Ctx : Context; Def_Or_Decl : Node_Id) return String;
   function Get_Exc_Tag (Ctx : Context; Exc_Decl : Node_Id) return String;
   function Constraint_Error_Tag (Ctx : Context) return String;
   function Program_Error_Tag (Ctx : Context) return String;
   function Storage_Error_Tag (Ctx : Context) return String;
   function Tasking_Error_Tag (Ctx : Context) return String;
   function Intern_C_String (Ctx : Context; S : String) return String;

   procedure Ensure_Runtime_Externs (Ctx : Context);
   function Resolve_Or_Register_Subp (Ctx : Context; Subp_Decl : Node_Id) return Subp_Info;
   procedure Ensure_Extern_Subp (Ctx : Context; Info : Subp_Info);
   function Build_Param_Sig
     (Ctx        : Context;
      Decl_Node  : Node_Id;
      Needs_SL   : Boolean;
      Ret_Comp   : Boolean;
      Ret_Type   : Node_Id;
      With_Names : Boolean;
      Is_C_ABI   : Boolean := False) return String;

   -- Calls, exceptions, and static links
   procedure Emit_Raise_Tag (Ctx : Context; Tag_Sym : String; Msg_Ptr : String := "0"; Msg_Len : String := "0");
   procedure Emit_Raise_Occurrence (Ctx : Context; Occ_Reg : String);
   procedure Emit_Call_Or_Invoke
     (Ctx      : Context;
      Func_Sym : String;
      Args_Str : String;
      Ret_Type : String;
      Res_Reg  : out Unbounded_String;
      Nounwind : Boolean := False);
   procedure Emit_Call_Or_Invoke
     (Ctx      : Context;
      Func_Sym : String;
      Args_Str : String;
      Nounwind : Boolean := False);
   procedure Emit_Indirect_Call_Or_Invoke
     (Ctx      : Context;
      Sig_Sym  : String;
      Fn_Ptr   : String;
      Args_Str : String;
      Ret_Type : String;
      Res_Reg  : out Unbounded_String);

   function Emit_Static_Link_To (Ctx : Context; Target_Subp : Node_Id) return String;
   procedure Emit_Guarded_Memset_Zero
     (Ctx      : Context;
      Dst_Ptr  : String;
      Byte_Len : String;
      Align    : Positive := 1);
   procedure Emit_Guarded_Memcpy
     (Ctx      : Context;
      Dst_Ptr  : String;
      Src_Ptr  : String;
      Byte_Len : String;
      Align    : Positive := 1);

   function Emit_Var_Addr (Ctx : Context; V : Var_Info) return String;
   function Emit_Elem_Ptr (Ctx : Context; ETI : Type_Info; Base_Ptr : String; Idx_64 : String) return String;
   procedure Store_In_Capture_Frame
     (Ctx       : Context;
      Def_Node  : Node_Id;
      Decl_Node : Node_Id;
      VI        : in out Var_Info);

   -- Unified LIFO cleanup stack
   function Cleanup_Depth (Ctx : Context) return Natural;
   procedure Push_Cleanup (Ctx : Context; Kind : Cleanup_Kind; Reg : String);
   procedure Pop_Cleanup (Ctx : Context; Expected : Cleanup_Kind);
   procedure Emit_Unwind_To
     (Ctx          : Context;
      Target_Depth : Natural;
      Skip_SS      : Boolean := False);

end A95_CG_State;
