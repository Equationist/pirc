-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Conformant Ada 95 (ISO/IEC 8652:1995) semantic analyzer & legality checker.
-- Decorates Asis.Store nodes in-place with resolved names, types, static
-- universal values, tagged dispatch tables, accessibility levels, and
-- representation metadata.

with A95_Containers.Hashed_Maps;
with A95_Containers.Hashed_Sets;
with A95_Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with A95_Ids; use A95_Ids;
with A95_Diag;
with A95_Univ;
with Asis;
with Asis.Store; use Asis.Store;

package A95_Sem is

   type Convention_Kind is (Conv_Ada, Conv_C, Conv_Intrinsic);

   -- Per-type record component clause (RM 13.5.1), stored on the record type
   -- so untagged derived records can specify their own representation (RM 13.1(10))
   -- without mutating parent component definitions.
   type Comp_Clause_Rec is record
      Comp_Def  : Node_Id    := Nil_Node_Id;
      Pos_Bytes : Integer_64 := 0;
      First_Bit : Integer_64 := 0;
      Last_Bit  : Integer_64 := 0;
   end record;

   package Comp_Clause_Vecs is new A95_Containers.Vectors (Positive, Comp_Clause_Rec);
   package I64_Vecs is new A95_Containers.Vectors (Positive, Integer_64);

   -- Extended semantic metadata attached to ASIS nodes via Node_Rec.Sem_Info
   type Sem_Info_Rec is record
      -- Static expression / subtype bounds (RM 4.9)
      Has_Static_Val : Boolean := False;
      Static_Val     : A95_Univ.Static_Val;
      Has_Static_Lo  : Boolean := False;
      Has_Static_Hi  : Boolean := False;
      Static_Lo      : A95_Univ.Static_Val;
      Static_Hi      : A95_Univ.Static_Val;

      -- Modular, floating-point, ordinary fixed, decimal fixed parameters
      Has_Modulus    : Boolean := False;
      Modulus        : A95_Univ.Big_Int;
      Digits_Val     : Natural := 0;
      Has_Delta      : Boolean := False;
      Delta_Val      : A95_Univ.Univ_Real;
      Has_Small      : Boolean := False;
      Small_Val      : A95_Univ.Univ_Real;
      Is_Decimal     : Boolean := False;
      Scale_Val      : Integer := 0;

      -- Chapter 13 Representation attributes
      Has_Size        : Boolean := False;
      Size_Bits       : Integer_64 := 0;
      Has_Align       : Boolean := False;
      Align_Bytes     : Integer_64 := 0;
      Has_Comp_Size   : Boolean := False;
      Comp_Size_Bits  : Integer_64 := 0;
      Has_Bit_Order   : Boolean := False;
      Bit_Order_Val   : Integer_64 := 0;
      Has_Storage_Pool : Boolean := False;
      Has_Storage_Sz  : Boolean := False;
      Storage_Sz_Expr : Node_Id := Nil_Node_Id;
      Has_Address     : Boolean := False;
      Address_Expr    : Node_Id := Nil_Node_Id;
      Has_Ext_Tag     : Boolean := False;
      Ext_Tag_Str     : Unbounded_String;
      Has_Enum_Rep    : Boolean := False;
      Enum_Rep_Val    : Integer_64 := 0;
      Enum_Rep_Vals   : I64_Vecs.Vector;       -- per-type enum rep codes indexed 1 .. N (Pos + 1)
      Has_Comp_Clause : Boolean := False;
      Comp_Pos_Bytes  : Integer_64 := 0;
      Comp_First_Bit  : Integer_64 := 0;
      Comp_Last_Bit   : Integer_64 := 0;
      Comp_Clauses    : Comp_Clause_Vecs.Vector; -- per-type component clauses on record types

      -- Annex B Interfacing pragmas (Import/Export/Convention)
      Convention      : Convention_Kind := Conv_Ada;
      Is_Imported     : Boolean := False;
      Is_Exported     : Boolean := False;
      Link_Name       : Unbounded_String;

      -- Tagged type dispatch metadata (RM 3.9)
      Parent_Tagged   : Node_Id := Nil_Node_Id;
      Tag_Depth       : Natural := 0;
      Primitives      : Node_Vecs.Vector; -- ordered vtable slot list of defining subp decls
      Is_Controlled   : Boolean := False;
      Is_Lim_Ctrl     : Boolean := False;

      -- Stream attribute subprogram overrides (RM 13.13.2)
      Stream_Read      : Node_Id := Nil_Node_Id;
      Stream_Write     : Node_Id := Nil_Node_Id;
      Stream_Input     : Node_Id := Nil_Node_Id;
      Stream_Output    : Node_Id := Nil_Node_Id;
      CW_Stream_Read   : Node_Id := Nil_Node_Id;
      CW_Stream_Write  : Node_Id := Nil_Node_Id;
      CW_Stream_Input  : Node_Id := Nil_Node_Id;
      CW_Stream_Output : Node_Id := Nil_Node_Id;

      -- Generic instantiation formal->actual bindings (for formal package queries & deferred bodies)
      Inst_Actuals      : Node_Node_Maps.Map;
      Formal_Obj_Decls  : Node_Vecs.Vector;
      Formal_Alias_Defs : Node_Vecs.Vector;
      Inst_Parent_Pkg   : Node_Id := Nil_Node_Id;
   end record;

   package Sem_Info_Vecs is new A95_Containers.Vectors (Positive, Sem_Info_Rec);

   -- Predefined Standard & language-defined runtime type handles
   type Std_Env is record
      Std_Unit          : Unit_Id := Nil_Unit_Id;
      Std_Pkg           : Node_Id := Nil_Node_Id;
      Boolean_Decl      : Node_Id := Nil_Node_Id;
      False_Lit         : Node_Id := Nil_Node_Id;
      True_Lit          : Node_Id := Nil_Node_Id;
      Short_Short_Int   : Node_Id := Nil_Node_Id;
      Short_Int         : Node_Id := Nil_Node_Id;
      Integer_Decl      : Node_Id := Nil_Node_Id;
      Long_Int          : Node_Id := Nil_Node_Id;
      Long_Long_Int     : Node_Id := Nil_Node_Id;
      Natural_Decl      : Node_Id := Nil_Node_Id;
      Positive_Decl     : Node_Id := Nil_Node_Id;
      Float_Decl        : Node_Id := Nil_Node_Id;
      Long_Float_Decl   : Node_Id := Nil_Node_Id;
      Character_Decl    : Node_Id := Nil_Node_Id;
      Wide_Char_Decl    : Node_Id := Nil_Node_Id;
      String_Decl       : Node_Id := Nil_Node_Id;
      Wide_String_Decl  : Node_Id := Nil_Node_Id;
      Duration_Decl     : Node_Id := Nil_Node_Id;
      ASCII_Pkg         : Node_Id := Nil_Node_Id;

      -- Implicit universal / root types (RM 3.4.1, 3.5.4, 3.5.6)
      Root_Int_Decl     : Node_Id := Nil_Node_Id;
      Root_Real_Decl    : Node_Id := Nil_Node_Id;
      Univ_Int_Decl     : Node_Id := Nil_Node_Id;
      Univ_Real_Decl    : Node_Id := Nil_Node_Id;
      Univ_Fixed_Decl   : Node_Id := Nil_Node_Id;
      Univ_Access_Decl  : Node_Id := Nil_Node_Id;

      -- Predefined exceptions
      Constraint_Error  : Node_Id := Nil_Node_Id;
      Program_Error     : Node_Id := Nil_Node_Id;
      Storage_Error     : Node_Id := Nil_Node_Id;
      Tasking_Error     : Node_Id := Nil_Node_Id;
      Numeric_Error     : Node_Id := Nil_Node_Id;

      -- Well-known library types resolved when withed
      System_Address    : Node_Id := Nil_Node_Id;
      Ada_Tag           : Node_Id := Nil_Node_Id;
      Ada_Exc_Id        : Node_Id := Nil_Node_Id;
      Ada_Exc_Occ       : Node_Id := Nil_Node_Id;
      Ada_Controlled    : Node_Id := Nil_Node_Id;
      Ada_Lim_Ctrl      : Node_Id := Nil_Node_Id;
      Ada_Root_Stream   : Node_Id := Nil_Node_Id;
   end record;

   -- Symbol table entry per scope: Name_Id (lowercase) -> list of defining name Node_Ids
   package Name_Nodes_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Name_Id,
      Element_Type    => Node_Vecs.Vector,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=",
      "="             => Node_Vecs."=");

   package Node_Sets is new A95_Containers.Hashed_Sets
     (Element_Type        => Node_Id,
      Hash                => A95_Ids.Hash,
      Equivalent_Elements => "=");

   type Scope_Kind is
     (SK_Standard,
      SK_Unit_Env,
      SK_Package_Vis,
      SK_Package_Priv,
      SK_Package_Body,
      SK_Subprogram,
      SK_Block,
      SK_Loop,
      SK_Record,
      SK_Task,
      SK_Protected,
      SK_Entry,
      SK_Accept,
      SK_Generic);

   type Scope_Rec is record
      Kind         : Scope_Kind := SK_Block;
      Owner_Node   : Node_Id    := Nil_Node_Id;
      Acc_Level    : Natural    := 0;
      Decls        : Name_Nodes_Maps.Map;
      Used_Pkgs    : Node_Vecs.Vector;
      Used_Types   : Node_Vecs.Vector;
      Visible_Only : Boolean    := False;
   end record;

   package Scope_Vecs is new A95_Containers.Vectors (Positive, Scope_Rec);

   -- Map from declarative region owner Node_Id (package/record/task/protected/subp) -> its visible & full symbol maps
   package Owner_Sym_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Name_Nodes_Maps.Map,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=",
      "="             => Name_Nodes_Maps."=");

   -- Active loop / subprogram / accept / handler context stacks
   type Loop_Ctx is record
      Loop_Node : Node_Id := Nil_Node_Id;
      Name_Id   : A95_Ids.Name_Id := Nil_Name_Id;
   end record;

   package Loop_Ctx_Vecs is new A95_Containers.Vectors (Positive, Loop_Ctx);

   type Subp_Ctx is record
      Subp_Node       : Node_Id := Nil_Node_Id;
      Is_Function     : Boolean := False;
      Ret_Type        : Node_Id := Nil_Node_Id;
      Is_Prot_Func    : Boolean := False;
      Is_Entry_Body   : Boolean := False;
      Is_Accept_Body  : Boolean := False;
      Has_Return      : Boolean := False;
      Parent_Prot     : Node_Id := Nil_Node_Id;
      Parent_Task     : Node_Id := Nil_Node_Id;
   end record;

   package Subp_Ctx_Vecs is new A95_Containers.Vectors (Positive, Subp_Ctx);

   type Sem_Context_Rec is limited record
      Ctx             : Context_Id := Nil_Context_Id;
      Diags           : A95_Diag.Diag_Bag_Access := null;
      Lib_Dir         : Unbounded_String;
      Rtl_Dir         : Unbounded_String;
      Std             : Std_Env;
      Sem_Table       : Sem_Info_Vecs.Vector;
      Scopes          : Scope_Vecs.Vector;
      Vis_Syms        : Owner_Sym_Maps.Map; -- package/task/protected visible symbols
      Priv_Syms       : Owner_Sym_Maps.Map; -- package/task/protected private symbols
      All_Syms        : Owner_Sym_Maps.Map; -- full symbols (records, bodies, etc.)
      Analyzed_Units  : Node_Sets.Set;      -- unit root decls already analyzed
      Loading_Units   : Node_Sets.Set;      -- cycle guard for unit loading
      Cur_Unit        : Unit_Id := Nil_Unit_Id;
      Cur_File        : Unbounded_String;
      Cur_Acc_Level   : Natural := 0;
      In_Generic_Decl : Boolean := False;
      In_Generic_Body : Boolean := False;
      In_Inst_Body    : Boolean := False;
      In_Handler      : Boolean := False;
      In_Private_Part : Boolean := False;
      Loop_Stack      : Loop_Ctx_Vecs.Vector;
      Subp_Stack      : Subp_Ctx_Vecs.Vector;
      Generic_Bodies  : Node_Node_Maps.Map; -- generic spec decl -> generic body decl
      Pkg_Bodies      : Node_Node_Maps.Map; -- pkg spec decl -> pkg body decl
      Subp_Bodies     : Node_Node_Maps.Map; -- subp spec decl -> subp body decl
      Subunit_Map      : Node_Node_Maps.Map; -- body stub -> subunit decl
      Pending_Insts    : Node_Vecs.Vector;   -- generic instantiations awaiting generic body
      Active_Gen_Insts : Node_Sets.Set;      -- cycle guard for circular generic instantiations (RM 12.3(19))
      Taft_Incomplete  : Node_Node_Maps.Map; -- private-part incomplete type -> enclosing package spec (RM 3.10.1(4))
      Next_Anon_Id     : Natural := 1;
   end record;

   type Sem_Context is access Sem_Context_Rec;

   -- Lifecycle & top-level entry points
   procedure Init_Sem
     (S       : in out Sem_Context;
      Ctx     : Context_Id;
      Lib_Dir : String;
      Rtl_Dir : String;
      Diags   : A95_Diag.Diag_Bag_Access);

   procedure Analyze_Unit (S : Sem_Context; U : Unit_Id);
   procedure Analyze_Units (S : Sem_Context; Units : Unit_Vecs.Vector);

   -- Load a referenced library unit (from already-parsed Ctx, Lib_Dir, or Rtl_Dir)
   function Ensure_Library_Unit
     (S         : Sem_Context;
      Full_Name : String;
      Want_Body : Boolean := False) return Unit_Id;

   -- Sem_Info side-table accessors
   function Has_Sem (N : Node_Id) return Boolean;
   function Get_Sem (S : Sem_Context; N : Node_Id) return Sem_Info_Rec;
   function Ensure_Sem (S : Sem_Context; N : Node_Id) return Sem_Id;
   procedure Set_Sem (S : Sem_Context; Id : Sem_Id; Info : Sem_Info_Rec);
   procedure Put_Sem (S : Sem_Context; N : Node_Id; Info : Sem_Info_Rec);

   -- Diagnostic helpers bound to S.Cur_File
   procedure Sem_Error (S : Sem_Context; N : Node_Id; Msg : String);
   procedure Sem_Error (S : Sem_Context; Sp : Source_Span; Msg : String);
   procedure Sem_Warn  (S : Sem_Context; N : Node_Id; Msg : String);

   -- Utility: get defining name Node_Id of a single-name declaration
   function First_Def_Name (Decl : Node_Id) return Node_Id;
   function Decl_Of_Def_Name (Def : Node_Id) return Node_Id;

   -- Shared AST name, trait, deferred-constant, and calling-convention helpers
   function Simple_Name (N : Node_Id) return Name_Id;
   function Simple_Name (N : Node_Id) return String;
   function Same_Name (A, B : Name_Id) return Boolean;
   function Same_Name (A, B : Node_Id) return Boolean;
   function Trait_Is_Abstract (TK : Asis.Trait_Kinds) return Boolean;
   function Trait_Is_Limited (TK : Asis.Trait_Kinds) return Boolean;
   function Expr_Has_Uncompleted_Deferred_Const
     (S : Sem_Context;
      E : Node_Id) return Boolean;
   function Expr_Has_Uncompleted_Deferred_Const
     (E     : Node_Id;
      Depth : Natural := 0) return Boolean;
   function Entity_Convention
     (S    : Sem_Context;
      Decl : Node_Id) return Convention_Kind;

   -- Shared discrete choice interval set (RM 5.4 case statements & RM 3.8.1 variant parts)
   type Discrete_Interval is record
      Lo   : A95_Univ.Big_Int;
      Hi   : A95_Univ.Big_Int;
      Node : Node_Id := Nil_Node_Id;
   end record;

   package Discrete_Interval_Vecs is new A95_Containers.Vectors (Positive, Discrete_Interval);

   type Discrete_Interval_Set is record
      Items : Discrete_Interval_Vecs.Vector;
   end record;

   procedure Add_Interval
     (Set      : in out Discrete_Interval_Set;
      Lo       : A95_Univ.Big_Int;
      Hi       : A95_Univ.Big_Int;
      Overlaps : out Boolean;
      Node     : Node_Id := Nil_Node_Id);

   function Covers_Range
     (Set    : Discrete_Interval_Set;
      Exp_Lo : A95_Univ.Big_Int;
      Exp_Hi : A95_Univ.Big_Int) return Boolean;

   -- Per-type representation clause lookup helpers (walk derived type chain cleanly)
   procedure Find_Comp_Clause
     (S        : Sem_Context;
      Rec_Type : Node_Id;
      Comp_Def : Node_Id;
      Found    : out Boolean;
      Clause   : out Comp_Clause_Rec);

   procedure Has_Enum_Rep_Val
     (S         : Sem_Context;
      Enum_Type : Node_Id;
      Pos       : Natural;
      Val       : out Integer_64;
      Found     : out Boolean);

end A95_Sem;
