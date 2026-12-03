-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Unified arena-allocated AST, semantic model, source text, and compilation
-- unit store backing the ISO/IEC 15291:1999 ASIS 2.0 implementation and the
-- ada95-pir parser, semantic checker, PIR generator, and binder.
--
-- Canonical child-slot conventions (C1..C6, L1..L5, Labels) per ASIS kind:
--
--   A_Pragma:
--     Name = pragma identifier; L1 = Pragma_Argument_Associations
--
--   A_Defining_Name:
--     Name = defining image (or defining selector for A_Defining_Expanded_Name)
--     C1   = Defining_Prefix (for A_Defining_Expanded_Name)
--     C2   = Defining_Selector (for A_Defining_Expanded_Name)
--
--   A_Declaration:
--     L1   = Names (Defining_Name_List)
--     -- Types & Subtypes (Ordinary/Task/Protected/Incomplete/Private/Subtype/Formal_Type):
--     C1   = Discriminant_Part (A_Known_Discriminant_Part / An_Unknown_Discriminant_Part)
--     C2   = Type_Declaration_View (Definition / Subtype_Indication)
--     -- Objects / Constants / Components / Parameters / Discriminants / Numbers:
--     C1   = Object_Declaration_View (Definition / Subtype_Indication / Subtype_Mark)
--     C2   = Initialization_Expression
--     -- Subprogram Decl / Body / Body_Stub / Renaming / Generic_Subp / Formal_Subp:
--     L2   = Parameter_Profile
--     C1   = Result_Profile (for functions)
--     L3   = Body_Declarative_Items (for bodies)
--     L4   = Body_Statements (for bodies)
--     L5   = Body_Exception_Handlers (for bodies) OR Generic_Formal_Part (for generic decls)
--     C2   = Renamed_Entity (for renamings) OR Formal_Subprogram_Default (for formal subps)
--     -- Package Decl / Generic_Package_Decl:
--     L2   = Visible_Part_Declarative_Items
--     L3   = Private_Part_Declarative_Items
--     L5   = Generic_Formal_Part (for A_Generic_Package_Declaration)
--     -- Package_Body_Declaration / Task_Body_Declaration / Protected_Body_Declaration:
--     L2   = Body_Declarative_Items (or Protected_Operation_Items for Protected_Body)
--     L3   = Body_Statements (Package_Body, Task_Body)
--     L4   = Body_Exception_Handlers (Package_Body, Task_Body)
--     -- Entry_Declaration / Entry_Body_Declaration / Entry_Index_Specification:
--     C1   = Entry_Family_Definition (Entry_Decl) / Entry_Index_Spec (Entry_Body) / Specification_Subtype_Def
--     C2   = Entry_Barrier (Entry_Body)
--     L2   = Parameter_Profile
--     L3   = Body_Declarative_Items
--     L4   = Body_Statements
--     L5   = Body_Exception_Handlers
--     -- Generic Instantiations & Formal_Package_Declaration:
--     C1   = Generic_Unit_Name
--     L2   = Generic_Actual_Part
--     -- Renamings (Object/Exception/Package/Subp/Generic):
--     C1   = Object_Declaration_View (for Object_Renaming)
--     C2   = Renamed_Entity
--     -- Loop_Parameter_Specification:
--     C1   = Specification_Subtype_Definition
--     -- Choice_Parameter_Specification: L1 = Names
--
--   A_Definition:
--     -- Type_Definition:
--     C1   = Integer/Mod/Digits/Delta/Parent_Subtype/Access_Subtype/Array_Component_Def/Record_Def
--     C2   = Range_Constraint / Real_Range_Specification / Record_Extension_Def
--     L1   = Enumeration_Literal_Declarations / Index_Subtype_Definitions / Discrete_Subtype_Definitions
--            / Access_To_Subprogram_Parameter_Profile
--     C3   = Access_To_Function_Result_Profile
--     -- Subtype_Indication:
--     C1   = Subtype_Mark; C2 = Subtype_Constraint
--     -- Constraints:
--     C1   = Lower_Bound (Range) / Digits_Expression / Delta_Expression
--     C2   = Upper_Bound (Range) / Real_Range_Constraint
--     C3   = Range_Attribute (for A_Range_Attribute_Reference)
--     L1   = Discrete_Ranges (Index_Constraint) / Discriminant_Associations (Discriminant_Constraint)
--     -- Discrete_Range / Discrete_Subtype_Definition:
--     C1   = Subtype_Mark (or Lower_Bound); C2 = Subtype_Constraint (or Upper_Bound)
--     C3   = Range_Attribute
--     -- Component_Definition:
--     C1   = Component_Subtype_Indication
--     -- Record_Definition:
--     L1   = Record_Components (including A_Variant_Part if present)
--     -- Variant_Part:
--     C1   = Discriminant_Direct_Name; L1 = Variants
--     -- Variant:
--     L1   = Variant_Choices; L2 = Record_Components
--     -- Known_Discriminant_Part: L1 = Discriminants
--     -- Task_Definition / Protected_Definition:
--     L1   = Visible_Part_Items; L2 = Private_Part_Items
--     -- Private_Type_Definition / Tagged_Private / Private_Extension:
--     C1   = Ancestor_Subtype_Indication (for Private_Extension)
--     -- Formal_Type_Definition: same layout as corresponding Type_Definition!
--
--   An_Expression:
--     -- Identifier / Operator_Symbol / Character_Literal / Enumeration_Literal /
--        Integer_Literal / Real_Literal / String_Literal:
--        Name = image / literal value
--     -- Explicit_Dereference: C1 = Prefix
--     -- Function_Call: C1 = Prefix; L1 = Function_Call_Parameters
--     -- Indexed_Component: C1 = Prefix; L1 = Index_Expressions
--     -- Slice: C1 = Prefix; C2 = Slice_Range
--     -- Selected_Component: C1 = Prefix; C2 = Selector
--     -- Attribute_Reference: C1 = Prefix; C2 = Attribute_Designator_Identifier; L1 = Attribute_Designator_Expressions
--     -- Record_Aggregate / Array_Aggregate / Extension_Aggregate:
--        C1 = Extension_Aggregate_Expression (for Extension_Aggregate)
--        L1 = Component_Associations
--     -- And_Then / Or_Else: C1 = Short_Circuit_Operation_Left_Expression; C2 = Right_Expression
--     -- In_Range / Not_In_Range / In_Type / Not_In_Type:
--        C1 = Membership_Test_Expression; C2 = Membership_Test_Range / Membership_Test_Subtype_Mark
--     -- Parenthesized_Expression: C1 = Expression_Parenthesized
--     -- Type_Conversion / Qualified_Expression:
--        C1 = Converted_Or_Qualified_Subtype_Mark; C2 = Converted_Or_Qualified_Expression
--     -- Allocation_From_Subtype: C1 = Allocator_Subtype_Indication
--     -- Allocation_From_Qualified_Expression: C1 = Allocator_Qualified_Expression
--
--   An_Association:
--     -- Pragma_Argument_Association: C1 = Formal_Parameter (Identifier or Nil); C2 = Actual_Parameter
--     -- Parameter_Association / Generic_Association: C1 = Formal_Parameter; C2 = Actual_Parameter
--     -- Discriminant_Association: L1 = Discriminant_Selector_Names; C2 = Discriminant_Expression
--     -- Record_Component_Association: L1 = Record_Component_Choices; C2 = Component_Expression
--     -- Array_Component_Association: L1 = Array_Component_Choices; C2 = Component_Expression
--
--   A_Statement:
--     Labels = Label_Names (defining labels <<L>> on any statement)
--     -- Assignment: C1 = Assignment_Variable_Name; C2 = Assignment_Expression
--     -- If / Case / Selective_Accept / Timed_Entry_Call / Conditional_Entry_Call / Async_Select:
--        C1 = Case_Expression (for Case); L1 = Statement_Paths
--     -- Loop / While_Loop / For_Loop:
--        C1 = Statement_Identifier; C2 = While_Condition or For_Loop_Parameter_Specification
--        L1 = Loop_Statements
--     -- Block:
--        C1 = Statement_Identifier; L1 = Block_Declarative_Items; L2 = Block_Statements; L3 = Block_Exception_Handlers
--     -- Exit: C1 = Exit_Loop_Name; C2 = Exit_Condition
--     -- Goto: C1 = Goto_Label
--     -- Procedure_Call / Entry_Call: C1 = Called_Name; L1 = Call_Statement_Parameters
--     -- Return: C1 = Return_Expression
--     -- Accept: C1 = Accept_Entry_Direct_Name; C2 = Accept_Entry_Index;
--        L1 = Accept_Parameters; L2 = Accept_Body_Statements; L3 = Accept_Body_Exception_Handlers
--     -- Requeue (with/without abort): C1 = Requeue_Entry_Name
--     -- Delay_Until / Delay_Relative: C1 = Delay_Expression
--     -- Abort: L1 = Aborted_Tasks
--     -- Raise: C1 = Raised_Exception
--     -- Code: C1 = Qualified_Expression
--
--   A_Path:
--     -- If / Elsif: C1 = Condition_Expression; L1 = Sequence_Of_Statements
--     -- Else: L1 = Sequence_Of_Statements
--     -- Case_Path: L1 = Case_Path_Alternative_Choices; L2 = Sequence_Of_Statements
--     -- Select_Path / Or_Path: C1 = Guard; L1 = Sequence_Of_Statements
--     -- Then_Abort_Path: L1 = Sequence_Of_Statements
--
--   A_Clause:
--     -- Use_Package / Use_Type / With: L1 = Clause_Names
--     -- Attribute_Definition_Clause: C1 = Representation_Clause_Name; C2 = Representation_Clause_Expression
--     -- Enumeration_Representation_Clause: C1 = Representation_Clause_Name; C2 = Representation_Clause_Expression
--     -- Record_Representation_Clause: C1 = Representation_Clause_Name; C2 = Mod_Clause_Expression; L1 = Component_Clauses
--     -- Component_Clause: C1 = Representation_Clause_Name; C2 = Component_Clause_Position; C3 = Component_Clause_Range
--     -- At_Clause: C1 = Representation_Clause_Name; C2 = Representation_Clause_Expression
--
--   An_Exception_Handler:
--     C1 = Choice_Parameter_Specification (or Nil)
--     L1 = Exception_Choices
--     L2 = Handler_Statements

with Ada.Calendar;
with Ada.Containers.Hashed_Maps;
with Ada.Containers.Vectors;
with Ada.Strings.Unbounded;
with A95_Ids; use A95_Ids;

package Asis.Store is

   use Ada.Strings.Unbounded;

   -- =========================================================================
   -- Node Record (Compact Arena Entry)
   -- =========================================================================

   type Node_Rec is record
      Id     : Node_Id := Nil_Node_Id;
      Parent : Node_Id := Nil_Node_Id;
      Unit   : Unit_Id := Nil_Unit_Id;
      Span   : Source_Span := Nil_Source_Span;

      -- Primary and subordinate ASIS 2.0 classification kinds
      Elem_Kind        : Element_Kinds               := Not_An_Element;
      Pragma_Kind      : Pragma_Kinds                := Not_A_Pragma;
      Def_Name_Kind    : Defining_Name_Kinds         := Not_A_Defining_Name;
      Decl_Kind        : Declaration_Kinds           := Not_A_Declaration;
      Trait_Kind       : Trait_Kinds                 := Not_A_Trait;
      Decl_Origin      : Declaration_Origins         := An_Explicit_Declaration;
      Mode_Kind        : Mode_Kinds                  := Not_A_Mode;
      Default_Kind     : Subprogram_Default_Kinds    := Not_A_Default;
      Def_Kind         : Definition_Kinds            := Not_A_Definition;
      Type_Kind        : Type_Kinds                  := Not_A_Type_Definition;
      Formal_Type_Kind : Formal_Type_Kinds           := Not_A_Formal_Type_Definition;
      Access_Type_Kind : Access_Type_Kinds           := Not_An_Access_Type_Definition;
      Root_Type_Kind   : Root_Type_Kinds             := Not_A_Root_Type_Definition;
      Constraint_Kind  : Constraint_Kinds            := Not_A_Constraint;
      Disc_Range_Kind  : Discrete_Range_Kinds        := Not_A_Discrete_Range;
      Expr_Kind        : Expression_Kinds            := Not_An_Expression;
      Op_Kind          : Operator_Kinds              := Not_An_Operator;
      Attr_Kind        : Attribute_Kinds             := Not_An_Attribute;
      Assoc_Kind       : Association_Kinds           := Not_An_Association;
      Stmt_Kind        : Statement_Kinds             := Not_A_Statement;
      Path_Kind        : Path_Kinds                  := Not_A_Path;
      Clause_Kind      : Clause_Kinds                := Not_A_Clause;
      Rep_Clause_Kind  : Representation_Clause_Kinds := Not_A_Representation_Clause;

      -- Interned text / identifier / literal image
      Name : Name_Id := Nil_Name_Id;

      -- Syntactic children & lists (see header contract above)
      C1     : Node_Id    := Nil_Node_Id;
      C2     : Node_Id    := Nil_Node_Id;
      C3     : Node_Id    := Nil_Node_Id;
      C4     : Node_Id    := Nil_Node_Id;
      C5     : Node_Id    := Nil_Node_Id;
      C6     : Node_Id    := Nil_Node_Id;
      L1     : List_Slice := Empty_Slice;
      L2     : List_Slice := Empty_Slice;
      L3     : List_Slice := Empty_Slice;
      L4     : List_Slice := Empty_Slice;
      L5     : List_Slice := Empty_Slice;
      Labels : List_Slice := Empty_Slice;

      -- Semantic links populated by A95_Sem (and queried by ASIS & Codegen)
      Sem_Def       : Node_Id := Nil_Node_Id;
      Sem_Type      : Node_Id := Nil_Node_Id;
      Sem_Decl      : Node_Id := Nil_Node_Id;
      Sem_Body      : Node_Id := Nil_Node_Id;
      Sem_Base_Type : Node_Id := Nil_Node_Id;
      Sem_Root_Type : Node_Id := Nil_Node_Id;
      Sem_Inst_From : Node_Id := Nil_Node_Id;
      Sem_Extra     : Node_Id := Nil_Node_Id;
      Sem_Tag_Slot  : Integer := -1;
      Sem_Acc_Level : Natural := 0;
      Sem_Info      : Sem_Id  := Nil_Sem_Id;

      -- Flags
      Is_Part_Of_Implicit  : Boolean := False;
      Is_Part_Of_Inherited : Boolean := False;
      Is_Part_Of_Instance  : Boolean := False;
      Is_Normalized        : Boolean := False;
      Is_Defaulted_Assoc   : Boolean := False;
      Is_Prefix_Call       : Boolean := True;
      Is_Dispatching_Call  : Boolean := False;
      Is_Aliased           : Boolean := False;
      Is_Abstract          : Boolean := False;
      Is_Limited           : Boolean := False;
      Is_Tagged            : Boolean := False;
      Is_Constant          : Boolean := False;
      Is_Reverse           : Boolean := False;
      Is_Private           : Boolean := False;
      Is_With_Abort        : Boolean := False;
      Is_All               : Boolean := False;
      Is_Class_Wide        : Boolean := False;
      Is_Static_Expr       : Boolean := False;
      Is_Static_Subtype    : Boolean := False;
      Is_Frozen            : Boolean := False;
      Is_Volatile          : Boolean := False;
      Is_Atomic            : Boolean := False;
      Is_Packed            : Boolean := False;
      Is_Predefined        : Boolean := False;
      Is_Constrained_Obj   : Boolean := False;
      Is_Implicit_Neq      : Boolean := False;
   end record;

   -- =========================================================================
   -- Compilation Unit Record & Context Record
   -- =========================================================================

   package Str_Vecs is new Ada.Containers.Vectors (Positive, Unbounded_String);
   package Node_Vecs is new Ada.Containers.Vectors (Positive, Node_Id);
   package Unit_Vecs is new Ada.Containers.Vectors (Positive, Unit_Id);

   type Unit_Rec is record
      Id              : Unit_Id         := Nil_Unit_Id;
      Ctx             : Context_Id      := Nil_Context_Id;
      Kind            : Unit_Kinds      := Not_A_Unit;
      Class           : Unit_Classes    := Not_A_Class;
      Origin          : Unit_Origins    := Not_An_Origin;
      Full_Name       : Unbounded_String;
      Unique_Name     : Unbounded_String;
      Source_File     : Unbounded_String;
      Object_File     : Unbounded_String;
      Text_Form       : Unbounded_String;
      Time_Of_Update  : Ada.Calendar.Time := Ada.Calendar.Time_Of (1970, 1, 1, 0.0);
      Exists          : Boolean         := True;
      Can_Be_Main     : Boolean         := False;
      Is_Body_Req     : Boolean         := False;
      Is_Private_Unit : Boolean         := False;
      Is_Pure         : Boolean         := False;
      Is_Preelaborate : Boolean         := False;
      Has_Elab_Body   : Boolean         := False;

      -- Root ASIS elements for this compilation unit
      Context_Clauses : List_Slice      := Empty_Slice;
      Unit_Decl       : Node_Id         := Nil_Node_Id;
      Comp_Pragmas    : List_Slice      := Empty_Slice;
      Separate_Parent : Unbounded_String;

      -- Related units (semantic unit links)
      Corresp_Decl    : Unit_Id         := Nil_Unit_Id;
      Corresp_Body    : Unit_Id         := Nil_Unit_Id;
      Parent_Unit     : Unit_Id         := Nil_Unit_Id;
      Supporters      : Unit_Vecs.Vector; -- withed & parent units
      Subunits        : Unit_Vecs.Vector;
      Children        : Unit_Vecs.Vector;
      Elab_Units      : Str_Vecs.Vector;  -- pragma Elaborate targets (lowercase)
      Elab_All_Units  : Str_Vecs.Vector;  -- pragma Elaborate_All targets (lowercase)

      -- Source text lines (1-based) for Asis.Text queries
      Source_Lines    : Str_Vecs.Vector;

      -- Node range belonging to this unit (for fast unit persistence)
      First_Node      : Node_Id         := Nil_Node_Id;
      Last_Node       : Node_Id         := Nil_Node_Id;
   end record;

   type Context_Rec is record
      Id         : Context_Id := Nil_Context_Id;
      Name       : Unbounded_String;
      Parameters : Unbounded_String;
      Lib_Dir    : Unbounded_String;
      Is_Assoc   : Boolean := False;
      Is_Open    : Boolean := False;
      Units      : Unit_Vecs.Vector;
   end record;

   -- =========================================================================
   -- Global Implementation Lifecycle & Status
   -- =========================================================================

   procedure Initialize (Parameters : Wide_String := "");
   procedure Finalize   (Parameters : Wide_String := "");
   function Is_Initialized return Boolean;

   -- =========================================================================
   -- Context Management
   -- =========================================================================

   function Alloc_Context
     (Name       : String;
      Parameters : String := "";
      Lib_Dir    : String := "") return Context_Id;

   procedure Associate_Context
     (Ctx        : in out Context;
      Name       : String;
      Parameters : String := "");

   procedure Open_Context  (Ctx : in out Context);
   procedure Close_Context (Ctx : in out Context);
   procedure Dissociate_Context (Ctx : in out Context);

   function Get_Context_Id (Ctx : Context) return Context_Id;
   function Context_Exists (Id : Context_Id) return Boolean;
   function Context_Is_Open (Id : Context_Id) return Boolean;
   function Context_Name (Id : Context_Id) return String;
   function Context_Parameters (Id : Context_Id) return String;
   function Context_Lib_Dir (Id : Context_Id) return String;
   procedure Set_Context_Lib_Dir (Id : Context_Id; Dir : String);
   function Context_Units (Id : Context_Id) return Unit_Vecs.Vector;

   -- =========================================================================
   -- String / Identifier Interning (UTF-8 / Latin-1 & Wide_String)
   -- =========================================================================

   function Intern (S : String) return Name_Id;
   function Intern_Lower (S : String) return Name_Id;
   function Name_Text (Id : Name_Id) return String;
   function Name_Wide (Id : Name_Id) return Wide_String;
   function To_Wide (S : String) return Wide_String;
   function From_Wide (W : Wide_String) return String;
   function To_Lower (S : String) return String;
   function To_Upper (S : String) return String;

   -- =========================================================================
   -- Compilation Unit Management
   -- =========================================================================

   function New_Unit
     (Ctx         : Context_Id;
      Full_Name   : String;
      Kind        : Unit_Kinds;
      Class       : Unit_Classes;
      Origin      : Unit_Origins;
      Source_File : String := "") return Unit_Id;

   function Make_CU (Ctx : Context_Id; U : Unit_Id) return Compilation_Unit;
   function CU_Ctx (U : Compilation_Unit) return Context_Id;
   function CU_Id  (U : Compilation_Unit) return Unit_Id;
   function Unit_Valid (U : Unit_Id) return Boolean;

   function Get_Unit (U : Unit_Id) return Unit_Rec;
   procedure Set_Unit (U : Unit_Id; Rec : Unit_Rec);
   procedure Set_Unit_Lines (U : Unit_Id; Lines : Str_Vecs.Vector);
   function Get_Unit_Line (U : Unit_Id; Line_No : Positive) return String;
   function Unit_Line_Count (U : Unit_Id) return Natural;

   function Find_Unit
     (Ctx       : Context_Id;
      Full_Name : String;
      Want_Body : Boolean := False) return Unit_Id;

   procedure Add_Unit_Supporter (U : Unit_Id; Sup : Unit_Id);
   procedure Add_Unit_Child (Parent : Unit_Id; Child : Unit_Id);
   procedure Add_Unit_Subunit (Parent : Unit_Id; Sub : Unit_Id);

   -- =========================================================================
   -- AST Node Allocation, Access, Mutation & List Operations
   -- =========================================================================

   function New_Node
     (Unit      : Unit_Id;
      Elem_Kind : Element_Kinds;
      Span      : Source_Span := Nil_Source_Span) return Node_Id;

   function Node_Valid (N : Node_Id) return Boolean;
   function Node_Count return Natural;

   -- Fast read/write accessors (avoid copying Node_Rec where hot)
   function Get_Node (N : Node_Id) return Node_Rec;
   procedure Set_Node (N : Node_Id; Rec : Node_Rec);

   -- Parent linkage helper (also recursively updates Parent on list items)
   procedure Set_Parent (Child : Node_Id; Parent : Node_Id);
   procedure Set_List_Parents (Slice : List_Slice; Parent : Node_Id);

   -- List arena allocation
   function Make_List (Items : Node_Vecs.Vector; Parent : Node_Id := Nil_Node_Id) return List_Slice;
   function Make_List_1 (N1 : Node_Id; Parent : Node_Id := Nil_Node_Id) return List_Slice;
   function Make_List_2 (N1, N2 : Node_Id; Parent : Node_Id := Nil_Node_Id) return List_Slice;
   function List_Length (S : List_Slice) return Natural;
   function List_Item (S : List_Slice; Idx : Positive) return Node_Id;
   procedure Set_List_Item (S : List_Slice; Idx : Positive; Val : Node_Id);
   function List_To_Vec (S : List_Slice) return Node_Vecs.Vector;

   -- Element <-> Node_Id bridge
   function Make_Elem (Ctx : Context_Id; U : Unit_Id; N : Node_Id) return Element;
   function Make_Elem (N : Node_Id) return Element;
   function Elem_Node (E : Element) return Node_Id;
   function Elem_Unit (E : Element) return Unit_Id;
   function Elem_Ctx  (E : Element) return Context_Id;
   function List_To_Elems (S : List_Slice) return Element_List;
   function Vec_To_Elems (V : Node_Vecs.Vector) return Element_List;

   -- =========================================================================
   -- Shared ASIS Query Helpers
   -- =========================================================================

   procedure Raise_Inappropriate_Element
     (Query  : Wide_String;
      Detail : Wide_String := ": inappropriate element")
     with No_Return;

   function Fetch_Node
     (E        : Element;
      Expected : Element_Kinds;
      Query    : Wide_String) return Node_Rec;

   function Trim_Img (S : String) return String;

   function Filter_List_Elems
     (S               : List_Slice;
      Include_Pragmas : Boolean) return Element_List;

   function Same_Name (A, B : Name_Id) return Boolean;
   function Defining_Simple_Name (Def_Node : Node_Id) return Name_Id;
   function Decl_Has_Name (Decl_Node : Node_Id; Target : Name_Id) return Boolean;
   function Resolve_Name_To_Decl (Expr_Node : Node_Id) return Node_Id;
   function Resolve_Decl_From_Def (Def : Node_Id) return Node_Id;
   function Unwind_One_Subtype (Sub_Node : Node_Id) return Node_Id;
   function Strip_Line_Comment (S : String) return String;
   function Is_Ident_Char (C : Character) return Boolean;

   function Get_Call_Formal_Profile
     (Call_Rec    : Node_Rec;
      Called_Decl : Node_Id) return List_Slice;

   function Build_Normalized_Call_Params
     (Call_Id     : Node_Id;
      Called_Decl : Node_Id) return Element_List;

   -- Deep AST subtree clone (for generic instantiation!)
   -- Sets Is_Part_Of_Instance := True and Sem_Inst_From := Orig_Node on all cloned nodes,
   -- and records Orig -> Clone mapping in Node_Map.
   package Node_Node_Maps is new Ada.Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Node_Id,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   function Clone_Subtree
     (Root      : Node_Id;
      Dest_Unit : Unit_Id;
      New_Par   : Node_Id;
      Node_Map  : in out Node_Node_Maps.Map;
      Mark_Inst : Boolean := True) return Node_Id;

   -- Reset entire store (useful for unit tests)
   procedure Reset_Store;

   -- Debug dump of an ASIS Element tree (for --dump-asis and testing)
   procedure Dump_Tree (Root : Node_Id; Indent : Natural := 0);

end Asis.Store;
