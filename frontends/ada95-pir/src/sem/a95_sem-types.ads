-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 type system: classification, subtypes, derived/tagged types,
-- class-wide T'Class, primitive dispatch tables, abstract rules,
-- controlled types, freezing (RM 13.14), conformance (RM 6.3.1),
-- and accessibility levels (RM 3.10.2).

package A95_Sem.Types is

   -- Unwrap subtypes, private/incomplete views, and generic formal views
   function Full_Type_Decl (T : Node_Id) return Node_Id;
   function Base_Type_Decl (T : Node_Id) return Node_Id;
   function Root_Type_Decl (T : Node_Id) return Node_Id;
   function First_Subtype_Decl (T : Node_Id) return Node_Id;

   -- Type category predicates (RM 3.2)
   function Is_Elementary (T : Node_Id) return Boolean;
   function Is_Scalar (T : Node_Id) return Boolean;
   function Is_Discrete (T : Node_Id) return Boolean;
   function Is_Enumeration (T : Node_Id) return Boolean;
   function Is_Character_Type (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Boolean_Type (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Integer (T : Node_Id) return Boolean;
   function Is_Signed_Integer (T : Node_Id) return Boolean;
   function Is_Modular_Integer (T : Node_Id) return Boolean;
   function Is_Real (T : Node_Id) return Boolean;
   function Is_Floating_Point (T : Node_Id) return Boolean;
   function Is_Fixed_Point (T : Node_Id) return Boolean;
   function Is_Decimal_Fixed (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Universal_Int (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Universal_Real (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Universal_Fixed (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Universal_Access (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Universal (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Numeric (T : Node_Id) return Boolean;

   function Is_Composite (T : Node_Id) return Boolean;
   function Is_Array (T : Node_Id) return Boolean;
   function Is_String_Type (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Record (T : Node_Id) return Boolean;
   function Is_Tagged (T : Node_Id) return Boolean;
   function Is_Class_Wide (T : Node_Id) return Boolean;
   function Is_Abstract_Type (T : Node_Id) return Boolean;
   function Is_Limited (T : Node_Id) return Boolean;
   function Is_Private_View (T : Node_Id) return Boolean;
   function Is_Incomplete (T : Node_Id) return Boolean;
   function Is_Task_Type (T : Node_Id) return Boolean;
   function Is_Protected_Type (T : Node_Id) return Boolean;
   function Is_Access (T : Node_Id) return Boolean;
   function Is_Access_To_Object (T : Node_Id) return Boolean;
   function Is_General_Access (T : Node_Id) return Boolean;
   function Is_Access_Constant (T : Node_Id) return Boolean;
   function Is_Access_To_Subprogram (T : Node_Id) return Boolean;
   function Is_Unconstrained (T : Node_Id) return Boolean;
   function Is_Indefinite (T : Node_Id) return Boolean;
   function Is_Controlled_Type (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_By_Reference (S : Sem_Context; T : Node_Id) return Boolean;

   -- View-aware type predicates (RM 7.3, 7.3.1, 7.5, 4.9)
   function Decl_Can_See_Private_Of
     (Decl_Node : Node_Id;
      Priv_Type : Node_Id) return Boolean;
   function Comp_Full_View_Visible_For_Composite
     (S         : Sem_Context;
      Comp_Decl : Node_Id;
      Elem_T    : Node_Id) return Boolean;
   function Is_Opaque_Private_In_View (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Limited_In_View (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Indefinite_In_View (S : Sem_Context; T : Node_Id) return Boolean;
   function Is_Static_Subtype_In_View (S : Sem_Context; T : Node_Id) return Boolean;

   -- Array & Access component/designated type extraction & synthetic access construction
   function Find_Array_Def (T : Node_Id) return Node_Id;
   function Find_Access_Def (T : Node_Id) return Node_Id;
   function Array_Dimensions (T : Node_Id) return Natural;
   function Array_Component_Type (T : Node_Id) return Node_Id;
   function Array_Index_Type (T : Node_Id; Dim : Positive) return Node_Id;
   function Designated_Type (T : Node_Id) return Node_Id;

   function Make_Anon_Access_Type
     (S         : Sem_Context;
      Host_Unit : Unit_Id;
      Span      : Source_Span;
      Desig_T   : Node_Id) return Node_Id;

   function Make_Anon_Access_Type
     (S           : Sem_Context;
      Host_Unit   : Unit_Id;
      Span        : Source_Span;
      Desig_T     : Node_Id;
      Target_Mark : Node_Id;
      Acc_Level   : Natural) return Node_Id;

   -- Tagged & Class-Wide relationships (RM 3.4.1, 3.9)
   function Make_Class_Wide_Type (S : in out Sem_Context; Specific_T : Node_Id) return Node_Id;
   function Specific_Type_Of (T : Node_Id) return Node_Id;
   function Is_Ancestor_Of (Ancestor : Node_Id; Descendant : Node_Id) return Boolean;
   function Types_Match (S : Sem_Context; Actual_T : Node_Id; Expected_T : Node_Id) return Boolean;
   function Is_Convertible (S : Sem_Context; From_T : Node_Id; To_T : Node_Id) return Boolean;

   -- Subtype static matching (RM 4.9.1) & subprogram conformance (RM 6.3.1)
   function Discriminant_Constraints_Statically_Match
     (S        : Sem_Context;
      Rec_Type : Node_Id;
      C1, C2   : Node_Id) return Boolean;

   function Discriminant_Constraints_Statically_Match_Eval
     (S        : in out Sem_Context;
      Rec_Type : Node_Id;
      C1, C2   : Node_Id) return Boolean;

   function Subtypes_Statically_Match (S : Sem_Context; T1, T2 : Node_Id) return Boolean;

   type Conformance_Level is
     (Conf_Type,
      Conf_Mode,
      Conf_Subtype,
      Conf_Full);

   function Exprs_Fully_Conform
     (E1, E2 : Node_Id;
      Depth  : Natural := 0) return Boolean;

   function Profiles_Conform
     (S     : Sem_Context;
      Sub1  : Node_Id;
      Sub2  : Node_Id;
      Level : Conformance_Level) return Boolean;

   -- Attribute subprogram profile conformance (RM 8.5.4, 12.6, 6.3.1)
   type Profile_Param_Info is record
      Param_Type : Node_Id         := Nil_Node_Id;
      Mode       : Asis.Mode_Kinds := Asis.An_In_Mode;
      Is_Access  : Boolean         := False;
   end record;

   package Profile_Param_Vecs is new Ada.Containers.Vectors
     (Positive, Profile_Param_Info);

   function Attr_Profile_Conforms
     (S        : Sem_Context;
      Attr_K   : Asis.Attribute_Kinds;
      Pfx_T    : Node_Id;
      Is_Func  : Boolean;
      Params   : Profile_Param_Vecs.Vector;
      Ret_T    : Node_Id;
      Req_Conf : Conformance_Level := Conf_Subtype) return Boolean;

   -- Tagged primitive operation registration & inheritance (RM 3.9.2, 3.9.3)
   procedure Inherit_Primitives
     (S          : in out Sem_Context;
      Derived_T  : Node_Id;
      Parent_T   : Node_Id);

   procedure Register_Primitive_Op
     (S              : in out Sem_Context;
      Subp_Decl      : Node_Id;
      Overrides_Only : Boolean := False);

   procedure Check_Abstract_Completeness
     (S         : in out Sem_Context;
      Type_Decl : Node_Id);

   function Op_Visible_Now (S : Sem_Context; Op : Node_Id) return Boolean;

   -- Freezing (RM 13.14)
   procedure Freeze_Type (S : in out Sem_Context; T : Node_Id; Cause : Node_Id);

   -- Accessibility level (RM 3.10.2)
   function Accessibility_Level (N : Node_Id) return Natural;

   -- Create/ensure implicit predefined operators for a newly declared type (RM 4.5)
   procedure Create_Predefined_Ops (S : in out Sem_Context; Type_Decl : Node_Id);

   -- Static scalar/discrete bounds & fixed-point utilities (RM 3.5.9, 4.9)
   procedure Compute_Static_Bounds (S : in out Sem_Context; Type_Decl : Node_Id);
   function Default_Binary_Small (Delta_V : A95_Univ.Univ_Real) return A95_Univ.Univ_Real;
   function Static_Val_To_Big
     (SV : A95_Univ.Static_Val;
      Ok : out Boolean) return A95_Univ.Big_Int;
   function Static_Vals_Equal (A, B : A95_Univ.Static_Val) return Boolean;
   function Is_Null_Static_Range (Lo, Hi : A95_Univ.Static_Val) return Boolean;
   procedure Get_Discrete_Type_Bounds
     (S      : Sem_Context;
      T_Decl : Node_Id;
      Lo     : out A95_Univ.Big_Int;
      Hi     : out A95_Univ.Big_Int;
      Ok     : out Boolean);
   procedure Get_Static_Discrete_Range
     (S         : in out Sem_Context;
      Rng       : Node_Id;
      Lo        : out A95_Univ.Big_Int;
      Hi        : out A95_Univ.Big_Int;
      Is_Static : out Boolean);

end A95_Sem.Types;
