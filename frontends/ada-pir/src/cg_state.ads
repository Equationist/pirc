-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Hash_Maps;
with A83_Hash_Sets;
with A83_Vectors;
with A83_Strings; use A83_Strings;
with A83_Bits; use A83_Bits;
with USERPK; use USERPK;
with DIANA; use DIANA;
with Pir_Emit;

package Cg_State is

   function Hash_U32 (K : Unsigned_32) return Natural;
   function Hash_U64 (K : Unsigned_64) return Natural;
   function Inst_Tagged_Key (Key : Unsigned_32; Tag : String) return Unsigned_32;

   -- Type descriptor cached per DIANA type spec
   type Type_Kind is
     (TK_Scalar,
      TK_Record,
      TK_Constrained_Array,
      TK_Unconstrained_Array,
      TK_Void);

   type Dim_Bound is record
      Is_Static : Boolean := False;
      First     : Integer_64 := 0;
      Last      : Integer_64 := 0;
      Idx_Type  : TREE := (0, 0, 0);
   end record;

   Max_Array_Dims : constant Natural := 16;

   type Dim_Array is array (1 .. Max_Array_Dims) of Dim_Bound;

   type Type_Info is record
      Kind          : Type_Kind := TK_Void;
      Pir_Type      : Unbounded_String;
      Byte_Size     : Natural := 0;
      Align         : Natural := 1;
      NDims         : Natural := 0;
      Dims          : Dim_Array;
      Elem_Type     : TREE := (0, 0, 0);
      Is_Dynamic    : Boolean := False;
      Is_Bit_Packed : Boolean := False;
   end record;

   package Type_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Type_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   -- Field index map: (Record_Type_Key, Comp_Id_Key) -> Field_Index (0-based)
   type Field_Entry is record
      Field_Idx           : Natural := 0;
      In_Union            : Boolean := False;
      Byte_Offset         : Natural := 0;
      Field_Size          : Natural := 0;
      Has_Explicit_Offset : Boolean := False;
      Bit_Offset          : Natural := 0;
      Bit_Size            : Natural := 0;
   end record;

   package Field_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Field_Entry,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   -- Variable / object binding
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

   type Str_Array_4 is array (1 .. Max_Array_Dims) of Unbounded_String;

   type Var_Info is record
      Kind           : Var_Kind := VK_Local_Alloca;
      Pir_Name       : Unbounded_String;
      Pir_Type       : Unbounded_String;
      Ada_Type       : TREE := (0, 0, 0);
      Align          : Natural := 4;
      Owner_Subp     : Unsigned_32 := 0;
      Captured_Slot  : Integer := -1; -- >= 1 if stored in Owner_Subp's static-link frame
      -- For unconstrained / dynamic arrays:
      NDims          : Natural := 0;
      First_Regs     : Str_Array_4;
      Last_Regs      : Str_Array_4;
      Has_Desc       : Boolean := False;
      Desc_Global    : Unbounded_String;
      -- For compile-time scalar constants:
      Const_I64      : Integer_64 := 0;
      Const_F64      : IEEE_Float_64 := 0.0;
      -- For read-only loop parameters with statically known bounds:
      Has_Static_Rng  : Boolean := False;
      Rng_Lo          : Integer_64 := 0;
      Rng_Hi          : Integer_64 := 0;
      -- For read-only loop parameters bounded by an immutable array object's First/Last(Dim):
      Lo_Arr_Key      : Unsigned_32 := 0;
      Lo_Arr_Dim      : Natural := 0;
      Hi_Arr_Key      : Unsigned_32 := 0;
      Hi_Arr_Dim      : Natural := 0;
      -- For OUT / IN OUT unconstrained record parameters with default discriminants (LRM 3.7.2/3.7.4):
      Constrained_Reg : Unbounded_String;
      Con_Captured_Slot : Integer := -1;
      Con_Global      : Unbounded_String;
      -- For pragma SHARED propagation through renamings (LRM 9.11):
      Is_Shared       : Boolean := False;
      -- For bitfield component object renamings (LRM 8.5, 13.4):
      Is_Bitfield     : Boolean := False;
      BF_FE           : Field_Entry;
      BF_Rec_Type     : TREE := (0, 0, 0);
      -- For packed Boolean array element & slice renamings (pragma Pack):
      Is_Bit_Elem     : Boolean := False;
      Has_Bit_Off     : Boolean := False;
      Bit_Idx_Reg     : Unbounded_String;
      Bit_Idx_Global  : Unbounded_String;
      -- For 64-bit widened `for` loop IVs: SSA i64 register valid in loop body (avoids trunc+sxtw on A(I))
      Loop_I64_Reg    : Unbounded_String;
      -- True when Pir_Name / Desc_Global / Con_Global / Bit_Idx_Global is a subunit display key
      Is_Display_Sym  : Boolean := False;
      -- True when a local dynamic array was allocated directly on Secondary Stack for NRVO return
      Is_NRVO_SS      : Boolean := False;
      -- True when a local fixed-size composite was placed directly in %__ret for NRVO return
      Is_NRVO_Comp    : Boolean := False;
      -- True when VK_Global points to immutable .rodata storage
      Is_RO_Global    : Boolean := False;
   end record;

   package Var_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Var_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   -- Subprogram binding
   type Subp_Info is record
      Pir_Name      : Unbounded_String;
      Spec_Node     : TREE := (0, 0, 0);
      Needs_SL      : Boolean := False;
      Has_Frame     : Boolean := False;
      Frame_Type    : Unbounded_String;
      Parent_Subp   : Unsigned_32 := 0;
      Is_Function   : Boolean := False;
      Ret_Composite : Boolean := False;
      Ret_Uncon_Arr : Boolean := False;
      Ret_Type      : TREE := (0, 0, 0);
      Is_C_Interface : Boolean := False;
      Is_C_Export    : Boolean := False;
      Elab_Flag      : Unbounded_String;
      Elab_Is_Local  : Boolean := False;
      Elab_Is_Display : Boolean := False;
      Elab_Owner     : Unsigned_32 := 0;
      Elab_Cap_Slot  : Natural := 0;
      Elab_Local_Ptr : Unbounded_String;
      SL_Display_Global : Unbounded_String;
      Frame_Display_Sym : Unbounded_String;
   end record;

   package Subp_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Subp_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   -- Generic body / decl registration and active substitution map
   package Tree_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => TREE,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   -- Loop exit label stack
   type Loop_Entry is record
      Label_Key     : Unsigned_32 := 0; -- 0 if unnamed
      Exit_Label    : Unbounded_String;
      Cleanup_Depth : Natural := 0;
   end record;

   package Loop_Vecs is new A83_Vectors (Natural, Loop_Entry);

   -- Unified LIFO scope cleanup stack (masters, secondary-stack marks, dynamic stack saves)
   type Cleanup_Kind is (CK_Master, CK_SS_Mark, CK_SP_Mark);

   type Cleanup_Entry is record
      Kind : Cleanup_Kind := CK_Master;
      Reg  : Unbounded_String;
   end record;

   package Cleanup_Vecs is new A83_Vectors (Natural, Cleanup_Entry);

   -- Exception handler stack
   type Handler_Entry is record
      Handler_Label : Unbounded_String;
      Current_Exn   : Unbounded_String; -- active caught exn reg inside handler body
      In_Handler    : Boolean := False;
      SS_Mark       : Unbounded_String; -- optional SS mark to release upon entering handler
      SP_Mark       : Unbounded_String; -- optional SP mark to restore upon entering handler
      Is_Cleanup    : Boolean := False; -- True for internal subp SS/display cleanup landing pads
   end record;

   package Handler_Vecs is new A83_Vectors (Natural, Handler_Entry);

   -- Active secondary-stack marks in the current subprogram
   package Str_Vecs is new A83_Vectors (Natural, Unbounded_String);
   package Nat_Vecs is new A83_Vectors (Natural, Natural);
   package Tree_Vecs is new A83_Vectors (Natural, TREE);

   -- Captured variable list per subprogram
   package U32_Vecs is new A83_Vectors (Natural, Unsigned_32);

   package U32_Sets is new A83_Hash_Sets
     (Element_Type        => Unsigned_32,
      Hash                => Hash_U32,
      Equivalent_Elements => "=");

   package U32_Str_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Unbounded_String,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   package Str_Str_Maps is new A83_Hash_Maps
     (Key_Type        => Unbounded_String,
      Element_Type    => Unbounded_String,
      Hash            => A83_Strings.Hash_UString,
      Equivalent_Keys => A83_Strings.Eq);

   package U64_Str_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_64,
      Element_Type    => Unbounded_String,
      Hash            => Hash_U64,
      Equivalent_Keys => "=");

   type Access_Master_Info is record
      Local_Ptr  : Unbounded_String;
      Global_Sym : Unbounded_String;
      Owner_Subp : Unsigned_32 := 0;
      Cap_Slot   : Integer := 0;
      Is_Display : Boolean := False;
   end record;

   package Access_Master_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Access_Master_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   -- Scalar out / in-out copy-out entries (Ada 83 LRM 6.2(7) by-copy semantics)
   -- Also used for subunit Dijkstra-display save/restore entries (Stub_Restores)
   type Copy_Out_Entry is record
      Ptr_Reg   : Unbounded_String;
      Loc_Reg   : Unbounded_String;
      Pir_Type  : Unbounded_String;
      Align     : Natural := 4;
      Ada_Type  : TREE := (0, 0, 0);
      Byte_Size : Natural := 0;
      Flag_Reg  : Unbounded_String := Null_Unbounded_String;
   end record;

   package Copy_Out_Vecs is new A83_Vectors (Natural, Copy_Out_Entry);

   -- Task type & entry descriptors (Ada 83 Chapter 9)
   type Entry_Info is record
      Task_Key      : Unsigned_32 := 0;
      Base_Idx      : Natural := 0;
      Is_Family     : Boolean := False;
      Fam_Is_Static : Boolean := True;
      Fam_Lo        : Integer_64 := 0;
      Fam_Hi        : Integer_64 := 0;
      Fam_DR        : TREE := (0, 0, 0);
      Fam_Base_Sym  : Unbounded_String;
      Fam_Lo_Sym    : Unbounded_String;
      Fam_Hi_Sym    : Unbounded_String;
      Fam_Exported  : Boolean := False;
      Fam_Is_Local  : Boolean := False;
      Fam_Owner     : Unsigned_32 := 0;
      Fam_Cap_Slot  : Natural := 0;
      Fam_Local_Reg : Unbounded_String;
      Entry_Header  : TREE := (0, 0, 0);
      Pkt_Type      : Unbounded_String;
      Has_Params    : Boolean := False;
      Has_Address   : Boolean := False;
      Addr_Exp      : TREE := (0, 0, 0);
   end record;

   type Renamed_Entry_Info is record
      Task_Sym      : Unbounded_String;
      Idx_Sym       : Unbounded_String;
      Entry_Id      : TREE := (0, 0, 0);
      Is_Local      : Boolean := False;
      Owner_Subp    : Unsigned_32 := 0;
      Fallback_TSym : Unbounded_String := Null_Unbounded_String;
      Fallback_ISym : Unbounded_String := Null_Unbounded_String;
   end record;

   package Renamed_Entry_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Renamed_Entry_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   package I64_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Integer_64,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   package Entry_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Entry_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   type Task_Info is record
      Body_Fn          : Unbounded_String;
      Num_Entries      : Natural := 1;
      Has_Dyn_Entries  : Boolean := False;
      Dyn_Entries_Sym  : Unbounded_String;
      Dyn_Entries_Exp  : Boolean := False;
      Dyn_Is_Local     : Boolean := False;
      Dyn_Owner        : Unsigned_32 := 0;
      Dyn_Cap_Slot     : Natural := 0;
      Dyn_Local_Reg    : Unbounded_String;
      Parent_Subp      : Unsigned_32 := 0;
      Needs_SL         : Boolean := False;
      Elab_Flag        : Unbounded_String;
      Elab_Is_Local    : Boolean := False;
      Elab_Is_Display  : Boolean := False;
      Elab_Owner       : Unsigned_32 := 0;
      Elab_Cap_Slot    : Natural := 0;
      Elab_Fallback    : Unbounded_String;
      Inst_Tag         : Unbounded_String;
      Has_Priority     : Boolean := False;
      Priority         : Integer := 0;
      Storage_Size     : Integer_64 := 0;
      Storage_Size_Exp : TREE := (0, 0, 0);
   end record;

   package Task_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Task_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   type Gen_Env_Snapshot is record
      Subst : Tree_Maps.Map;
      Exc   : U32_Str_Maps.Map;
      Vars  : Var_Maps.Map;
      Subps : Subp_Maps.Map;
      Tasks : Task_Maps.Map;
   end record;

   package Gen_Env_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_64,
      Element_Type    => Gen_Env_Snapshot,
      Hash            => Hash_U64,
      Equivalent_Keys => "=");

   type Gen_Elab_Info is record
      Flag_Sym   : Unbounded_String;
      Local_Ptr  : Unbounded_String;
      Owner_Subp : Unsigned_32 := 0;
   end record;

   package Gen_Elab_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Gen_Elab_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   type Cap_Slot_Pair is record
      Cap_Slot     : Natural := 0;
      Con_Cap_Slot : Natural := 0;
      Var_Key      : Unsigned_32 := 0;
      Path_Hash    : Unsigned_64 := U64_Zero;
   end record;

   type Nested_Gen_Entry is record
      Gen_Key : Unsigned_32 := 0;
      Is_Spec : Boolean := False;
   end record;

   package Nested_Gen_Vecs is new A83_Vectors (Natural, Nested_Gen_Entry);

   package U64_Cap_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_64,
      Element_Type    => Cap_Slot_Pair,
      Hash            => Hash_U64,
      Equivalent_Keys => "=");

   -- Pre-evaluated subtype bounds / discriminants / component constraint expressions (LRM 3.2.1, 3.7.2)
   type Saved_Range_Info is record
      Lo_Ptr       : Unbounded_String;
      Hi_Ptr       : Unbounded_String;
      Ext_Pair_Sym : Unbounded_String; -- exported/imported array(2, Pir_Type) global symbol (cross-CU)
      Pir_Type     : Unbounded_String;
      Align        : Natural := 4;
      Is_Global    : Boolean := False;
      Owner_Subp   : Unsigned_32 := 0;
      Cap_Slot     : Natural := 0;
   end record;

   package Saved_Range_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Saved_Range_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   type Saved_Disc_Info is record
      Count       : Natural := 0;
      Ptrs        : Str_Vecs.Vector;
      Ext_Arr_Sym : Unbounded_String; -- exported/imported array(N, i64) global symbol (cross-CU)
      Pir_Types   : Str_Vecs.Vector;
      Aligns      : Nat_Vecs.Vector;
      Is_Global   : Boolean := False;
      Owner_Subp  : Unsigned_32 := 0;
      Cap_Slot    : Natural := 0;
   end record;

   package Saved_Disc_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Saved_Disc_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   type Saved_Expr_Info is record
      Ptr_Reg    : Unbounded_String;
      Pir_Type   : Unbounded_String;
      Ada_Type   : TREE := (0, 0, 0);
      Align      : Natural := 4;
      Is_Global  : Boolean := False;
      Owner_Subp : Unsigned_32 := 0;
      Cap_Slot   : Natural := 0;
   end record;

   package Saved_Expr_Maps is new A83_Hash_Maps
     (Key_Type        => Unsigned_32,
      Element_Type    => Saved_Expr_Info,
      Hash            => Hash_U32,
      Equivalent_Keys => "=");

   type Accept_Frame is record
      End_Label     : Unbounded_String;
      Cleanup_Depth : Natural := 0;
   end record;

   package Accept_Vecs is new A83_Vectors (Natural, Accept_Frame);

   type Context_Rec is record
      E                : Pir_Emit.Emitter;
      Ptr_Bytes        : Natural := 8;
      Ptr_Align        : Natural := 8;
      Max_Scalar_Align : Natural := 8;
      Is_Big_Endian    : Boolean := False;
      Has_Hw_Fma       : Boolean := False;
      Enable_Checks    : Boolean := True;
      Emit_Main     : Boolean := True;
      Emit_Debug    : Boolean := False;
      Dbg_Counter   : Natural := 0;
      Cur_Dbg_Scope : Unbounded_String;
      Lib_Dir       : Unbounded_String := To_Unbounded_String ("ADA__LIB");

      Types            : Type_Maps.Map;
      In_Progress_Recs : U32_Sets.Set; -- cycle guard for recursive access-to-record types
      Fields           : Field_Maps.Map;
      Vars             : Var_Maps.Map;
      Subps            : Subp_Maps.Map;
      Tasks            : Task_Maps.Map;
      Entries          : Entry_Maps.Map;
      Generic_Decls    : Tree_Maps.Map;
      Generic_Body     : Tree_Maps.Map;
      Gen_Subunits     : Tree_Maps.Map; -- separate subunit bodies belonging to generic templates (c94008d, ca3011a)
      Gen_Envs         : Gen_Env_Maps.Map; -- captured outer generic snapshots (Subst/Exc/Vars/Subps/Tasks)
      Gen_Cap_Slots    : U64_Cap_Maps.Map;  -- Gen_Env_Key(Path_Tag, Var_Key) -> parent frame slots for multi-inst local generics
      Gen_Body_Nested_Gens : Nested_Gen_Vecs.Vector; -- nested generics registered during active outer generic body
      Gen_Elabs        : Gen_Elab_Maps.Map; -- generic key -> global/local elab flag & owning subp
      Generic_Subst    : Tree_Maps.Map; -- active formal -> actual during generic emission
      Param_Alias      : Tree_Maps.Map; -- separate-spec body-param -> spec-param alias (keeps Generic_Subst empty!)
      Subp_Renames     : Tree_Maps.Map; -- SID -> DN_RENAMES_UNIT (when instant.a leaves SM_UNIT_DESC void)
      Gen_Inst_Tag     : Unbounded_String; -- per-instantiation disambiguator for local subps
      Gen_Export_Pfx   : Unbounded_String; -- cross-unit export prefix for library generic inst body items
      In_Gen_Body      : Boolean := False; -- True while emitting a generic body (incl. nested packages inside it)
      In_Subunit       : Boolean := False; -- True when emitting a DN_SUBUNIT compilation unit
      In_Lib_Pkg_Body  : Boolean := False; -- True when emitting a non-support library package body
      Has_Stubs        : Boolean := False; -- True when emitting a unit that contains DN_STUB declarations
      Exc_Tags         : U32_Str_Maps.Map; -- exception key -> @__ada_exc_... symbol name
      C_Export_Names   : U32_Str_Maps.Map; -- subp key -> external C symbol from pragma Export
      C_Export_Scanned : U32_Sets.Set;     -- package/list keys already scanned for pragma Export

      -- Current subprogram / task state
      Cur_Subp_Key      : Unsigned_32 := 0;
      Cur_Subp_Node     : TREE := (0, 0, 0);
      Cur_Ret_Type      : TREE := (0, 0, 0);
      Cur_Ret_Comp      : Boolean := False;
      Cur_Ret_Uncon     : Boolean := False;
      Cur_Ret_Ptr       : Unbounded_String;
      Cur_NRVO_Var_Key  : Unsigned_32 := 0;
      Cur_Frame_Reg     : Unbounded_String;
      Cur_SL_Reg        : Unbounded_String;
      Cur_Master_Reg    : Unbounded_String;
      Cur_Task_Reg                : Unbounded_String;
      Cur_Task_Exit_Lbl           : Unbounded_String;
      Cur_Task_Base_Cleanup_Depth : Natural := 0;
      Cur_Is_Func                 : Boolean := False;
      Uplevel_Cache     : U64_Str_Maps.Map; -- (Owner_Subp << 32 | Slot) -> entry-block uplevel var addr reg
      Pkg_Task_Groups   : I64_Maps.Map;  -- local package task group IDs (PID key -> group_id)
      Pkgs_With_Bodies  : U32_Sets.Set;  -- package ID keys known to have a package body in this CU
      No_Elab_Check_Subps : U32_Sets.Set; -- local subp keys proven elaborated before any possible call
      Readonly_Vars       : U32_Sets.Set; -- local/body variable keys proven never mutated or aliased
      In_Local_Subu_Pkg : Boolean := False; -- True while elaborating a non-library separate package body
      Cur_Task_Group_Id : Integer_64 := 0;
      Next_Task_Group_Id : Integer_64 := 1;
      Renamed_Entries   : Renamed_Entry_Maps.Map; -- SID key -> pre-evaluated task/idx globals
      Access_Masters    : Access_Master_Maps.Map; -- access base type key -> declaring master binding
      Saved_Type_Ranges    : Saved_Range_Maps.Map; -- scalar subtype key -> pre-evaluated Lo/Hi allocas/globals
      Saved_Var_Ranges     : Saved_Range_Maps.Map; -- object ID key -> per-object frozen Lo/Hi (multi-object decls)
      Saved_Var_Acc_Ranges : Saved_Range_Maps.Map; -- Inst_Tagged_Key(Obj_Key, "dN") -> per-object access-to-array dim ranges
      Saved_Type_Discs     : Saved_Disc_Maps.Map;  -- constrained record key -> pre-evaluated disc allocas/globals
      Saved_Var_Discs      : Saved_Disc_Maps.Map;  -- object ID key -> per-object frozen discs (record / access-to-record)
      Ext_Type_Range_Syms  : U32_Str_Maps.Map;     -- external library array index subtype key -> @ada_sr__...__dN
      Elab_Active_Types    : U32_Sets.Set;         -- types currently being elaborated (suppress self-import)
      Explicit_Size_Types  : U32_Sets.Set;         -- scalar types/subtypes with an explicit `for T'Size use N;` clause
      Saved_Expr_Vals      : Saved_Expr_Maps.Map;  -- record comp constraint expr key -> pre-evaluated alloca/global
      Cur_Comp_Key         : Unsigned_32 := 0;     -- active record component key for per-component Saved_Expr_Vals lookup
      Gen_Local_Exc_Tags : U32_Str_Maps.Map;    -- generic-local exception key -> tagged @__ada_exc_... sym
      Pool_Used_Syms     : U32_Str_Maps.Map;    -- access base type key -> declaring @ada_pool_used... sym
      Pool_Used_Locals   : Saved_Expr_Maps.Map; -- local access base type key -> stack alloca / cap slot
      C_Extern_Sigs      : Str_Str_Maps.Map;    -- C extern @sym -> first declared signature
      C_Sig_Counter      : Natural := 0;

      Loops                : Loop_Vecs.Vector;
      Handlers             : Handler_Vecs.Vector;
      Copy_Outs            : Copy_Out_Vecs.Vector;
      Saved_Display_Reg    : Unbounded_String;
      Cleanups             : Cleanup_Vecs.Vector;
      Accept_Frames        : Accept_Vecs.Vector;
      Label_Cleanup_Depths : I64_Maps.Map;
   end record;

   type Context is access Context_Rec;

   procedure Init_Context
     (Ctx           : in out Context;
      Target_Triple : String;
      Enable_Checks : Boolean;
      Emit_Main     : Boolean;
      Emit_Debug    : Boolean := False;
      Source_File   : String := "";
      Ptr_Bytes     : Natural := 0;
      Ptr_Align     : Natural := 0);

   -- Target layout & alignment helpers (matching pirc target ABI rules)
   function Target_Ptr_Bytes (Ctx : Context) return Natural;
   function Target_Ptr_Align (Ctx : Context) return Natural;
   function Target_Is_Big_Endian (Ctx : Context) return Boolean;
   function Array_Stack_Buf_Limit (Ctx : Context) return Natural;
   function Small_Packed_Word_Bytes (Ctx : Context; TI : Type_Info) return Natural;
   function Has_Inline_Attr (ID : TREE) return Boolean;
   function Target_Scalar_Align (Ctx : Context; Nat_Bytes : Natural) return Natural;
   function Target_Align_For_Type (Ctx : Context; Pir_Type : String) return Natural;
   function Target_Arr_Desc_Size (Ctx : Context) return Natural;
   function Target_Arr_Desc_Size_ND (Ctx : Context; NDims : Natural) return Natural;
   function Target_Arr_Desc_Align (Ctx : Context) return Natural;

   -- Parse a signed decimal integer literal string (no leading '%') into Integer_64
   procedure Try_Parse_I64_Lit
     (S   : String;
      Val : out Integer_64;
      Ok  : out Boolean);

   -- True when T has a pre-evaluated dynamic scalar range saved in Saved_Type_Ranges
   function Has_Saved_Type_Range (Ctx : Context; T : TREE) return Boolean;
   function Al_Ptr (Ctx : Context) return String;
   function Al_I64 (Ctx : Context) return String;
   function Al_I32 (Ctx : Context) return String;
   function Al_Arr_Desc (Ctx : Context) return String;

   -- Scoped temporary Var_Maps binding guard (restores shadowed outer bindings in LIFO order)
   type Saved_Var_Entry is record
      Key      : Unsigned_32 := 0;
      Had_Prev : Boolean := False;
      Prev_Var : Var_Info;
   end record;

   package Temp_Var_Vecs is new A83_Vectors (Natural, Saved_Var_Entry);
   subtype Temp_Var_Scope is Temp_Var_Vecs.Vector;

   -- Snapshot of all per-subprogram / per-task emission state on Context
   type Subp_State_Snapshot is record
      Cur_Subp_Key                : Unsigned_32 := 0;
      Cur_Subp_Node               : TREE := (0, 0, 0);
      Cur_Dbg_Scope               : Unbounded_String;
      Cur_Ret_Type                : TREE := (0, 0, 0);
      Cur_Ret_Comp                : Boolean := False;
      Cur_Ret_Uncon               : Boolean := False;
      Cur_Ret_Ptr                 : Unbounded_String;
      Cur_NRVO_Var_Key            : Unsigned_32 := 0;
      Cur_Frame_Reg               : Unbounded_String;
      Cur_SL_Reg                  : Unbounded_String;
      Cur_Master_Reg              : Unbounded_String;
      Cur_Task_Reg                : Unbounded_String;
      Cur_Task_Exit_Lbl           : Unbounded_String;
      Cur_Task_Base_Cleanup_Depth : Natural := 0;
      Cur_Is_Func                 : Boolean := False;
      Has_Stubs                   : Boolean := False;
      In_Lib_Pkg_Body             : Boolean := False;
      In_Local_Subu_Pkg           : Boolean := False;
      Cur_Task_Group_Id           : Integer_64 := 0;
      Loops                       : Loop_Vecs.Vector;
      Handlers                    : Handler_Vecs.Vector;
      Copy_Outs                   : Copy_Out_Vecs.Vector;
      Saved_Display_Reg           : Unbounded_String;
      Cleanups                    : Cleanup_Vecs.Vector;
      Accept_Frames               : Accept_Vecs.Vector;
      Label_Cleanup_Depths        : I64_Maps.Map;
      Uplevel_Cache               : U64_Str_Maps.Map;
   end record;

   -- Snapshot of pre-evaluated dynamic subtype / object / expression constraint maps
   type Saved_Eval_Snapshot is record
      Type_Ranges    : Saved_Range_Maps.Map;
      Var_Ranges     : Saved_Range_Maps.Map;
      Var_Acc_Ranges : Saved_Range_Maps.Map;
      Type_Discs     : Saved_Disc_Maps.Map;
      Var_Discs      : Saved_Disc_Maps.Map;
      Expr_Vals      : Saved_Expr_Maps.Map;
   end record;

   -- Apply active generic substitution (if any) to a DIANA type or definition node.
   -- Type resolution hierarchy:
   --   Subst_Resolve_Type : apply generic map + private/incomplete views (keeps subtype constraints)
   --   Base_Of_Type       : strip subtype constraints (SM_BASE_TYPE) ONLY; stops at derived types!
   --   Subst_Base_Type    : strip subtypes AND follow SM_DERIVED on enums/privates to root
   function Subst_Tree (Ctx : Context; T : TREE) return TREE;
   function Subst_Resolve_Type (Ctx : Context; T : TREE) return TREE;
   function Base_Of_Type (Ctx : Context; T : TREE) return TREE;
   function Subst_Base_Type (Ctx : Context; T : TREE) return TREE;

   -- Context-aware compile-time integer constant folding, discrete bounds, and static range inference
   procedure Eval_Static_Int_Ctx
     (Ctx          : Context;
      Node         : TREE;
      Val          : out Integer_64;
      Valid        : out Boolean;
      Depth        : Natural := 0;
      Ignore_Discs : Boolean := False);

   procedure Get_Discrete_Bounds_Ctx
     (Ctx          : Context;
      T            : TREE;
      Static       : out Boolean;
      First        : out Integer_64;
      Last         : out Integer_64;
      Ignore_Discs : Boolean := False);

   procedure Infer_Static_Int_Range
     (Ctx     : Context;
      E       : TREE;
      Has_Rng : out Boolean;
      Lo      : out Integer_64;
      Hi      : out Integer_64;
      Depth   : Natural := 0);

   -- Elaboration-check elision helpers (returns True if elaborating Node can invoke user Ada code)
   function Tree_Can_Exec_User_Code (Ctx : Context; Node : TREE) return Boolean;
   procedure Mark_Spec_Subps_No_Elab_Check (Ctx : Context; Spec_Node : TREE);

   -- Scoped temporary variable/discriminant binding helpers
   procedure Bind_Temp_Var
     (Ctx   : Context;
      Scope : in out Temp_Var_Scope;
      Key   : Unsigned_32;
      Val   : Var_Info);
   procedure Restore_Temp_Vars
     (Ctx   : Context;
      Scope : in out Temp_Var_Scope);

   -- Save / reset / restore per-subprogram & per-task Context state cleanly
   function Save_Subp_State (Ctx : Context) return Subp_State_Snapshot;
   procedure Reset_Subp_State (Ctx : Context);
   procedure Restore_Subp_State (Ctx : Context; Snap : Subp_State_Snapshot);

   -- Save / restore pre-evaluated constraint/discriminant/expr maps across generic body emission
   function Save_Eval_State (Ctx : Context) return Saved_Eval_Snapshot;
   procedure Restore_Eval_State (Ctx : Context; Snap : Saved_Eval_Snapshot);

   -- Restore subunit lexical display on exit/unwind of stub-bearing scopes (A83-08-01)
   procedure Emit_Stub_Restores (Ctx : Context);

   -- Resolve address of a global symbol or subunit display key
   function Emit_Sym_Addr
     (Ctx        : Context;
      Sym        : String;
      Is_Display : Boolean;
      Pfx        : String := "ga") return String;

   -- Export 1-byte display key Sym and push stack slot Val_Ptr onto current task's display
   procedure Emit_Display_Push_Slot
     (Ctx     : Context;
      Sym     : String;
      Val_Ptr : String;
      Pfx     : String := "dp");

   -- Export 1-byte display key Sym, allocate zeroed Byte_Size bytes on heap, push onto display, return storage ptr
   function Emit_Display_Alloc_Push
     (Ctx       : Context;
      Sym       : String;
      Byte_Size : Natural;
      Pfx       : String := "da") return String;

   -- True if S is a decimal non-negative integer literal fitting in signed i32
   function Is_Static_Nonneg_I32 (S : String) return Boolean;

   -- Emit element pointer for array of ETI (handles array-of-arrays via ptr_add byte stride!)
   function Emit_Elem_Ptr
     (Ctx      : Context;
      ETI      : Type_Info;
      Base_Ptr : String;
      Idx_64   : String;
      Idx_Ty   : String := "i64") return String;

   -- Resolve and materialize PIR type info for any DIANA type spec
   function Get_Type_Info (Ctx : Context; Raw_Type : TREE) return Type_Info;

   -- Safely read SM_EXP_TYPE of an expression node with generic substitution
   function Safe_Exp_Type
     (Ctx             : Context;
      N               : TREE;
      Exclude_Name_Op : Boolean := False) return TREE;

   -- Check whether a record/private type has discriminants with defaults, or whether a param needs a hidden 'CONSTRAINED i8 arg
   function Record_Has_Default_Discs (Ctx : Context; Raw_T : TREE) return Boolean;
   function Needs_Constrained_Param (Ctx : Context; Raw_T : TREE; Mode : NODE_NAME) return Boolean;

   -- Get exception global tag symbol name (e.g. "@__ada_exc_constraint_error")
   function Get_Exc_Tag (Ctx : Context; Exc_Id : TREE) return String;
   function Constraint_Error_Tag (Ctx : Context) return String;
   function Program_Error_Tag (Ctx : Context) return String;
   function Storage_Error_Tag (Ctx : Context) return String;

   -- Register a task specification and its entries / entry param packet types
   procedure Register_Task_Spec
     (Ctx          : Context;
      Task_Spec    : TREE;
      Parent_Subp  : Unsigned_32;
      Force_Rebind : Boolean := False);

   -- Load enclosing task's %__self via static-link chain (for nested subprograms/tasks)
   function Emit_Enclosing_Task_Self_By_Key
     (Ctx       : Context;
      Target_TK : Unsigned_32) return String;

   -- Emit runtime externs are declared
   procedure Ensure_Runtime_Externs (Ctx : Context);

   -- Check whether a subprogram has `pragma INTERFACE/IMPORT (C, ...)` or `pragma EXPORT (C, ...)`
   function Is_C_Interfaced (Subp_Id : TREE) return Boolean;
   procedure Scan_C_Export_Pragmas (Ctx : Context; Decl_List : TREE);
   function Get_C_Export_Name (Ctx : Context; Subp_Id : TREE) return String;
   function C_Param_Ext_Attr (Ctx : Context; Param_Type : TREE) return String;
   function C_Ret_Ext_Attr (Ctx : Context; Ret_Type : TREE) return String;

   -- Debug info emission helpers (active when Ctx.Emit_Debug is True)
   function Get_Dbg_Type_Id (Ctx : Context; Ada_Type : TREE) return String;
   function Begin_Dbg_Proc
     (Ctx       : Context;
      Ada_Name  : String;
      Link_Sym  : String;
      Node      : TREE;
      Spec_Node : TREE;
      Is_Func   : Boolean;
      Ret_Comp  : Boolean;
      Ret_Type  : TREE) return String;
   procedure Emit_Dbg_Loc (Ctx : Context; Node : TREE);
   procedure Emit_Dbg_Var
     (Ctx         : Context;
      Var_Id      : TREE;
      Ada_Type    : TREE;
      Slot_Or_Val : String;
      Is_Addr     : Boolean;
      Arg_Idx     : Natural := 0);

   -- Compute deterministic mangled PIR symbol name for a subprogram
   function Mangle_Subp_Name
     (Ctx        : Context;
      Subp_Id    : TREE;
      Spec_Node  : TREE;
      Is_Subunit : Boolean := False) return String;

   -- Emit a raise of an exception tag (jumps to local handler if inside one, else resume)
   procedure Emit_Raise_Tag (Ctx : Context; Tag_Sym : String);
   procedure Emit_Raise_Reg (Ctx : Context; Exn_Reg : String);

   -- True when an enclosing user exception handler (not merely internal SS cleanup) is active
   function Has_User_Handler (Ctx : Context) return Boolean;

   -- Emit a call (or invoke if inside a handler)
   procedure Emit_Call_Or_Invoke
     (Ctx       : Context;
      Func_Sym  : String;
      Args_Str  : String;
      Ret_Type  : String;  -- "" for void
      Res_Reg   : out Unbounded_String;
      Nounwind  : Boolean := False);

   -- Ensure an external subprogram declaration is emitted
   procedure Ensure_Extern_Subp (Ctx : Context; Subp_Id : TREE; Info : Subp_Info);

   -- Build PIR parameter signature string for a subprogram
   function Build_Param_Sig
     (Ctx            : Context;
      Spec_Node      : TREE;
      Needs_SL       : Boolean;
      Ret_Comp       : Boolean;
      Ret_Type       : TREE;
      With_Names     : Boolean;
      Is_C_Interface : Boolean := False) return String;

   -- Safe alignment for a record component (align 1 when placed via record rep clause, P3-6.4)
   function Explicit_Field_Align (FE : Field_Entry; Nat_Align : Natural) return Natural;

   -- Helper to get uplevel variable address via static link chain
   function Emit_Var_Addr (Ctx : Context; V : Var_Info) return String;
   function Emit_Captured_Slot_Ptr (Ctx : Context; Owner_Subp : Unsigned_32; Slot : Integer) return String;
   function Emit_Parent_Frame_Ptr (Ctx : Context; Target_Owner : Unsigned_32) return String;

   -- Unwrap derived/renamed subprogram chains (if a renaming targets an attribute, Attr_Rename is set)
   procedure Unwrap_Subp_Def
     (Ctx         : Context;
      Def         : in out TREE;
      Attr_Rename : out TREE);

   -- Look up or lazily register an external subprogram (handling pragma INTERFACE(C, ...))
   function Resolve_Or_Register_Subp (Ctx : Context; Def : TREE) return Subp_Info;

   -- Get (and register) PIR descriptor struct type for N-dim returned unconstrained array
   function Get_Arr_Desc_Type (Ctx : Context; NDims : Natural) return String;

   -- Unified scope cleanup stack operations (masters, secondary stack, stacksave)
   function Cleanup_Depth (Ctx : Context) return Natural;
   procedure Push_Cleanup (Ctx : Context; Kind : Cleanup_Kind; Reg : String);
   procedure Pop_Cleanup (Ctx : Context; Expected : Cleanup_Kind);
   function Latest_Cleanup_Reg (Ctx : Context; Kind : Cleanup_Kind) return Unbounded_String;
   function Needs_Unwind_To
     (Ctx           : Context;
      Target_Depth  : Natural;
      Leave_Masters : Boolean := True;
      Release_SS    : Boolean := True;
      Restore_SP    : Boolean := True) return Boolean;
   procedure Emit_Unwind_To
     (Ctx           : Context;
      Target_Depth  : Natural;
      Leave_Masters : Boolean := True;
      Release_SS    : Boolean := True;
      Restore_SP    : Boolean := True);

   -- Scan a package body block for private variable declarations that are never mutated/aliased
   procedure Scan_Readonly_Body_Vars (Ctx : Context; Block_Node : TREE);

   -- Storage byte size / alignment / PIR type of an element stored inside an array or record
   -- (dynamic constrained arrays are stored inline as compact @__ada_arr_desc_<ND> structs).
   function Elem_Storage_Size (Ctx : Context; ETI : Type_Info) return Natural;
   function Elem_Storage_Align (Ctx : Context; ETI : Type_Info) return Natural;
   function Elem_Storage_Pir_Type
     (Ctx        : Context;
      TI         : Type_Info;
      Exact_Dims : Boolean := False) return String;

   -- P6-W7.1/W7.2: Collision-free 64-bit key combining active instantiation path tag and AST Tree_Key
   function Gen_Env_Key (Tag : String; Key : Unsigned_32) return Unsigned_64;

   -- Return Canonical_Def Tree_Key if Node is a plain non-access array object reference
   -- whose bounds are immutable throughout its lifetime; 0 otherwise.
   function Extract_Immut_Arr_Key (Ctx : Context; Node : TREE) return Unsigned_32;

end Cg_State;
