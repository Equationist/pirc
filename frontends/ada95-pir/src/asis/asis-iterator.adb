-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Iterator implementation.
-- Table-driven depth-first traversal visiting all syntactic children of every
-- ASIS element kind in exact ISO/IEC 15291:1999 textual order.

with A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Iterator is

   use A95_Ids;
   use Asis.Errors;
   use Asis.Exceptions;
   use Asis.Store;

   -- =========================================================================
   -- Table-Driven Child Slot Descriptors (Shared Across All Instantiations)
   -- =========================================================================

   type Slot_Kind is
     (Slot_None,
      Slot_C1, Slot_C2, Slot_C3, Slot_C4, Slot_C5, Slot_C6,
      Slot_L1, Slot_L2, Slot_L3, Slot_L4, Slot_L5,
      Slot_Labels);

   Max_Slots : constant := 8;
   subtype Slot_Index is Positive range 1 .. Max_Slots;
   type Slot_Seq is array (Slot_Index) of Slot_Kind;

   No_Slots : constant Slot_Seq := (others => Slot_None);

   function S1 (A : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, others => Slot_None);
   end S1;

   function S2 (A, B : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, 2 => B, others => Slot_None);
   end S2;

   function S3 (A, B, C : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, 2 => B, 3 => C, others => Slot_None);
   end S3;

   function S4 (A, B, C, D : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, 2 => B, 3 => C, 4 => D, others => Slot_None);
   end S4;

   function S5 (A, B, C, D, E : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, 2 => B, 3 => C, 4 => D, 5 => E, others => Slot_None);
   end S5;

   function S6 (A, B, C, D, E, F : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, 2 => B, 3 => C, 4 => D, 5 => E, 6 => F, others => Slot_None);
   end S6;

   function S7 (A, B, C, D, E, F, G : Slot_Kind) return Slot_Seq is
   begin
      return (1 => A, 2 => B, 3 => C, 4 => D, 5 => E, 6 => F, 7 => G,
              others => Slot_None);
   end S7;

   --  Defining_Name_Kinds child order
   Def_Name_Slots : constant array (Defining_Name_Kinds) of Slot_Seq :=
     (Not_A_Defining_Name            => No_Slots,
      A_Defining_Identifier          => No_Slots,
      A_Defining_Character_Literal   => No_Slots,
      A_Defining_Enumeration_Literal => No_Slots,
      A_Defining_Operator_Symbol     => No_Slots,
      A_Defining_Expanded_Name       => S2 (Slot_C1, Slot_C2));

   --  Declaration_Kinds child order (ISO/IEC 15291:1999 textual order)
   Decl_Slots : constant array (Declaration_Kinds) of Slot_Seq :=
     (Not_A_Declaration => No_Slots,

      --  Type & subtype declarations
      An_Ordinary_Type_Declaration    => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Task_Type_Declaration         => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Protected_Type_Declaration    => S3 (Slot_L1, Slot_C1, Slot_C2),
      An_Incomplete_Type_Declaration  => S2 (Slot_L1, Slot_C1),
      A_Private_Type_Declaration      => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Private_Extension_Declaration => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Subtype_Declaration           => S3 (Slot_L1, Slot_C1, Slot_C2),

      --  Object & number declarations
      A_Variable_Declaration          => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Constant_Declaration          => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Deferred_Constant_Declaration => S2 (Slot_L1, Slot_C1),
      A_Single_Task_Declaration       => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Single_Protected_Declaration  => S3 (Slot_L1, Slot_C1, Slot_C2),
      An_Integer_Number_Declaration   => S2 (Slot_L1, Slot_C2),
      A_Real_Number_Declaration       => S2 (Slot_L1, Slot_C2),

      --  Enumeration literals, discriminants, components, loop parameter
      An_Enumeration_Literal_Specification => S1 (Slot_L1),
      A_Discriminant_Specification         => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Component_Declaration              => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Loop_Parameter_Specification       => S2 (Slot_L1, Slot_C1),

      --  Subprograms, parameters, and bodies
      A_Procedure_Declaration      => S2 (Slot_L1, Slot_L2),
      A_Function_Declaration       => S3 (Slot_L1, Slot_L2, Slot_C1),
      A_Parameter_Specification    => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Procedure_Body_Declaration => S5 (Slot_L1, Slot_L2, Slot_L3, Slot_L4, Slot_L5),
      A_Function_Body_Declaration  => S6 (Slot_L1, Slot_L2, Slot_C1, Slot_L3, Slot_L4, Slot_L5),

      --  Packages
      A_Package_Declaration      => S3 (Slot_L1, Slot_L2, Slot_L3),
      A_Package_Body_Declaration => S4 (Slot_L1, Slot_L2, Slot_L3, Slot_L4),

      --  Renamings
      An_Object_Renaming_Declaration           => S3 (Slot_L1, Slot_C1, Slot_C2),
      An_Exception_Renaming_Declaration        => S2 (Slot_L1, Slot_C2),
      A_Package_Renaming_Declaration           => S2 (Slot_L1, Slot_C2),
      A_Procedure_Renaming_Declaration         => S3 (Slot_L1, Slot_L2, Slot_C2),
      A_Function_Renaming_Declaration          => S4 (Slot_L1, Slot_L2, Slot_C1, Slot_C2),
      A_Generic_Package_Renaming_Declaration   => S2 (Slot_L1, Slot_C2),
      A_Generic_Procedure_Renaming_Declaration => S2 (Slot_L1, Slot_C2),
      A_Generic_Function_Renaming_Declaration  => S2 (Slot_L1, Slot_C2),

      --  Task, protected, and entry bodies/specs
      A_Task_Body_Declaration      => S4 (Slot_L1, Slot_L2, Slot_L3, Slot_L4),
      A_Protected_Body_Declaration => S2 (Slot_L1, Slot_L2),
      An_Entry_Declaration         => S3 (Slot_L1, Slot_C1, Slot_L2),
      An_Entry_Body_Declaration    => S7 (Slot_L1, Slot_C1, Slot_L2, Slot_C2, Slot_L3, Slot_L4, Slot_L5),
      An_Entry_Index_Specification => S2 (Slot_L1, Slot_C1),

      --  Body stubs
      A_Procedure_Body_Stub => S2 (Slot_L1, Slot_L2),
      A_Function_Body_Stub  => S3 (Slot_L1, Slot_L2, Slot_C1),
      A_Package_Body_Stub   => S1 (Slot_L1),
      A_Task_Body_Stub      => S1 (Slot_L1),
      A_Protected_Body_Stub => S1 (Slot_L1),

      --  Exceptions
      An_Exception_Declaration         => S1 (Slot_L1),
      A_Choice_Parameter_Specification => S1 (Slot_L1),

      --  Generics (Generic_Formal_Part L5 appears textually first!)
      A_Generic_Procedure_Declaration => S3 (Slot_L5, Slot_L1, Slot_L2),
      A_Generic_Function_Declaration  => S4 (Slot_L5, Slot_L1, Slot_L2, Slot_C1),
      A_Generic_Package_Declaration   => S4 (Slot_L5, Slot_L1, Slot_L2, Slot_L3),

      --  Generic instantiations
      A_Package_Instantiation   => S3 (Slot_L1, Slot_C1, Slot_L2),
      A_Procedure_Instantiation => S3 (Slot_L1, Slot_C1, Slot_L2),
      A_Function_Instantiation  => S3 (Slot_L1, Slot_C1, Slot_L2),

      --  Generic formal declarations
      A_Formal_Object_Declaration           => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Formal_Type_Declaration             => S3 (Slot_L1, Slot_C1, Slot_C2),
      A_Formal_Procedure_Declaration        => S3 (Slot_L1, Slot_L2, Slot_C2),
      A_Formal_Function_Declaration         => S4 (Slot_L1, Slot_L2, Slot_C1, Slot_C2),
      A_Formal_Package_Declaration          => S3 (Slot_L1, Slot_C1, Slot_L2),
      A_Formal_Package_Declaration_With_Box => S2 (Slot_L1, Slot_C1));

   --  Access_Type_Kinds child order
   Access_Type_Slots : constant array (Access_Type_Kinds) of Slot_Seq :=
     (Not_An_Access_Type_Definition      => No_Slots,
      A_Pool_Specific_Access_To_Variable => S1 (Slot_C1),
      An_Access_To_Variable              => S1 (Slot_C1),
      An_Access_To_Constant              => S1 (Slot_C1),
      An_Access_To_Procedure             => S1 (Slot_L1),
      An_Access_To_Protected_Procedure   => S1 (Slot_L1),
      An_Access_To_Function              => S3 (Slot_L1, Slot_C3, Slot_C1),
      An_Access_To_Protected_Function    => S3 (Slot_L1, Slot_C3, Slot_C1));

   --  Type_Kinds child order
   Type_Slots : constant array (Type_Kinds) of Slot_Seq :=
     (Not_A_Type_Definition                 => No_Slots,
      A_Derived_Type_Definition             => S1 (Slot_C1),
      A_Derived_Record_Extension_Definition => S2 (Slot_C1, Slot_C2),
      An_Enumeration_Type_Definition        => S1 (Slot_L1),
      A_Signed_Integer_Type_Definition      => S1 (Slot_C1),
      A_Modular_Type_Definition             => S1 (Slot_C1),
      A_Root_Type_Definition                => No_Slots,
      A_Floating_Point_Definition           => S2 (Slot_C1, Slot_C2),
      An_Ordinary_Fixed_Point_Definition    => S2 (Slot_C1, Slot_C2),
      A_Decimal_Fixed_Point_Definition      => S3 (Slot_C1, Slot_C2, Slot_C3),
      An_Unconstrained_Array_Definition     => S2 (Slot_L1, Slot_C1),
      A_Constrained_Array_Definition        => S2 (Slot_L1, Slot_C1),
      A_Record_Type_Definition              => S1 (Slot_C1),
      A_Tagged_Record_Type_Definition       => S1 (Slot_C1),
      An_Access_Type_Definition             => No_Slots); -- dispatched via Access_Type_Slots

   --  Formal_Type_Kinds child order
   Formal_Type_Slots : constant array (Formal_Type_Kinds) of Slot_Seq :=
     (Not_A_Formal_Type_Definition             => No_Slots,
      A_Formal_Private_Type_Definition         => No_Slots,
      A_Formal_Tagged_Private_Type_Definition  => No_Slots,
      A_Formal_Derived_Type_Definition         => S1 (Slot_C1),
      A_Formal_Discrete_Type_Definition        => No_Slots,
      A_Formal_Signed_Integer_Type_Definition  => No_Slots,
      A_Formal_Modular_Type_Definition         => No_Slots,
      A_Formal_Floating_Point_Definition       => No_Slots,
      A_Formal_Ordinary_Fixed_Point_Definition => No_Slots,
      A_Formal_Decimal_Fixed_Point_Definition  => No_Slots,
      A_Formal_Unconstrained_Array_Definition  => S2 (Slot_L1, Slot_C1),
      A_Formal_Constrained_Array_Definition    => S2 (Slot_L1, Slot_C1),
      A_Formal_Access_Type_Definition          => No_Slots); -- dispatched via Access_Type_Slots

   --  Constraint_Kinds child order
   Constraint_Slots : constant array (Constraint_Kinds) of Slot_Seq :=
     (Not_A_Constraint            => No_Slots,
      A_Range_Attribute_Reference => S2 (Slot_C3, Slot_C1),
      A_Simple_Expression_Range   => S2 (Slot_C1, Slot_C2),
      A_Digits_Constraint         => S2 (Slot_C1, Slot_C2),
      A_Delta_Constraint          => S2 (Slot_C1, Slot_C2),
      An_Index_Constraint         => S1 (Slot_L1),
      A_Discriminant_Constraint   => S1 (Slot_L1));

   --  Discrete_Range_Kinds child order
   Disc_Range_Slots : constant array (Discrete_Range_Kinds) of Slot_Seq :=
     (Not_A_Discrete_Range                 => No_Slots,
      A_Discrete_Subtype_Indication        => S2 (Slot_C1, Slot_C2),
      A_Discrete_Range_Attribute_Reference => S2 (Slot_C3, Slot_C1),
      A_Discrete_Simple_Expression_Range   => S2 (Slot_C1, Slot_C2));

   --  Definition_Kinds child order (non-dispatched kinds)
   Def_Slots : constant array (Definition_Kinds) of Slot_Seq :=
     (Not_A_Definition                 => No_Slots,
      A_Type_Definition                => No_Slots, -- dispatched via Type_Slots
      A_Subtype_Indication             => S2 (Slot_C1, Slot_C2),
      A_Constraint                     => No_Slots, -- dispatched via Constraint_Slots
      A_Component_Definition           => S1 (Slot_C1),
      A_Discrete_Subtype_Definition    => No_Slots, -- dispatched via Disc_Range_Slots
      A_Discrete_Range                 => No_Slots, -- dispatched via Disc_Range_Slots
      An_Unknown_Discriminant_Part     => No_Slots,
      A_Known_Discriminant_Part        => S1 (Slot_L1),
      A_Record_Definition              => S1 (Slot_L1),
      A_Null_Record_Definition         => No_Slots,
      A_Null_Component                 => No_Slots,
      A_Variant_Part                   => S2 (Slot_C1, Slot_L1),
      A_Variant                        => S2 (Slot_L1, Slot_L2),
      An_Others_Choice                 => No_Slots,
      A_Private_Type_Definition        => No_Slots,
      A_Tagged_Private_Type_Definition => No_Slots,
      A_Private_Extension_Definition   => S1 (Slot_C1),
      A_Task_Definition                => S2 (Slot_L1, Slot_L2),
      A_Protected_Definition           => S2 (Slot_L1, Slot_L2),
      A_Formal_Type_Definition         => No_Slots); -- dispatched via Formal_Type_Slots

   --  Expression_Kinds child order
   Expr_Slots : constant array (Expression_Kinds) of Slot_Seq :=
     (Not_An_Expression                       => No_Slots,
      An_Integer_Literal                      => No_Slots,
      A_Real_Literal                          => No_Slots,
      A_String_Literal                        => No_Slots,
      An_Identifier                           => No_Slots,
      An_Operator_Symbol                      => No_Slots,
      A_Character_Literal                     => No_Slots,
      An_Enumeration_Literal                  => No_Slots,
      An_Explicit_Dereference                 => S1 (Slot_C1),
      A_Function_Call                         => S2 (Slot_C1, Slot_L1), -- infix binary handled specially
      An_Indexed_Component                    => S2 (Slot_C1, Slot_L1),
      A_Slice                                 => S2 (Slot_C1, Slot_C2),
      A_Selected_Component                    => S2 (Slot_C1, Slot_C2),
      An_Attribute_Reference                  => S3 (Slot_C1, Slot_C2, Slot_L1),
      A_Record_Aggregate                      => S1 (Slot_L1),
      An_Extension_Aggregate                  => S2 (Slot_C1, Slot_L1),
      A_Positional_Array_Aggregate            => S1 (Slot_L1),
      A_Named_Array_Aggregate                 => S1 (Slot_L1),
      An_And_Then_Short_Circuit               => S2 (Slot_C1, Slot_C2),
      An_Or_Else_Short_Circuit                => S2 (Slot_C1, Slot_C2),
      An_In_Range_Membership_Test             => S2 (Slot_C1, Slot_C2),
      A_Not_In_Range_Membership_Test          => S2 (Slot_C1, Slot_C2),
      An_In_Type_Membership_Test              => S2 (Slot_C1, Slot_C2),
      A_Not_In_Type_Membership_Test           => S2 (Slot_C1, Slot_C2),
      A_Null_Literal                          => No_Slots,
      A_Parenthesized_Expression              => S1 (Slot_C1),
      A_Type_Conversion                       => S2 (Slot_C1, Slot_C2),
      A_Qualified_Expression                  => S2 (Slot_C1, Slot_C2),
      An_Allocation_From_Subtype              => S1 (Slot_C1),
      An_Allocation_From_Qualified_Expression => S1 (Slot_C1));

   --  Association_Kinds child order
   Assoc_Slots : constant array (Association_Kinds) of Slot_Seq :=
     (Not_An_Association             => No_Slots,
      A_Pragma_Argument_Association  => S2 (Slot_C1, Slot_C2),
      A_Discriminant_Association     => S2 (Slot_L1, Slot_C2),
      A_Record_Component_Association => S2 (Slot_L1, Slot_C2),
      An_Array_Component_Association => S2 (Slot_L1, Slot_C2),
      A_Parameter_Association        => S2 (Slot_C1, Slot_C2),
      A_Generic_Association          => S2 (Slot_C1, Slot_C2));

   --  Statement_Kinds child order (always prefixed by statement Labels)
   Stmt_Slots : constant array (Statement_Kinds) of Slot_Seq :=
     (Not_A_Statement                    => No_Slots,
      A_Null_Statement                   => S1 (Slot_Labels),
      An_Assignment_Statement            => S3 (Slot_Labels, Slot_C1, Slot_C2),
      An_If_Statement                    => S2 (Slot_Labels, Slot_L1),
      A_Case_Statement                   => S3 (Slot_Labels, Slot_C1, Slot_L1),
      A_Loop_Statement                   => S3 (Slot_Labels, Slot_C1, Slot_L1),
      A_While_Loop_Statement             => S4 (Slot_Labels, Slot_C1, Slot_C2, Slot_L1),
      A_For_Loop_Statement               => S4 (Slot_Labels, Slot_C1, Slot_C2, Slot_L1),
      A_Block_Statement                  => S5 (Slot_Labels, Slot_C1, Slot_L1, Slot_L2, Slot_L3),
      An_Exit_Statement                  => S3 (Slot_Labels, Slot_C1, Slot_C2),
      A_Goto_Statement                   => S2 (Slot_Labels, Slot_C1),
      A_Procedure_Call_Statement         => S3 (Slot_Labels, Slot_C1, Slot_L1),
      A_Return_Statement                 => S2 (Slot_Labels, Slot_C1),
      An_Accept_Statement                => S6 (Slot_Labels, Slot_C1, Slot_C2, Slot_L1, Slot_L2, Slot_L3),
      An_Entry_Call_Statement            => S3 (Slot_Labels, Slot_C1, Slot_L1),
      A_Requeue_Statement                => S2 (Slot_Labels, Slot_C1),
      A_Requeue_Statement_With_Abort     => S2 (Slot_Labels, Slot_C1),
      A_Delay_Until_Statement            => S2 (Slot_Labels, Slot_C1),
      A_Delay_Relative_Statement         => S2 (Slot_Labels, Slot_C1),
      A_Terminate_Alternative_Statement  => S1 (Slot_Labels),
      A_Selective_Accept_Statement       => S2 (Slot_Labels, Slot_L1),
      A_Timed_Entry_Call_Statement       => S2 (Slot_Labels, Slot_L1),
      A_Conditional_Entry_Call_Statement => S2 (Slot_Labels, Slot_L1),
      An_Asynchronous_Select_Statement   => S2 (Slot_Labels, Slot_L1),
      An_Abort_Statement                 => S2 (Slot_Labels, Slot_L1),
      A_Raise_Statement                  => S2 (Slot_Labels, Slot_C1),
      A_Code_Statement                   => S2 (Slot_Labels, Slot_C1));

   --  Path_Kinds child order
   Path_Slots : constant array (Path_Kinds) of Slot_Seq :=
     (Not_A_Path        => No_Slots,
      An_If_Path        => S2 (Slot_C1, Slot_L1),
      An_Elsif_Path     => S2 (Slot_C1, Slot_L1),
      An_Else_Path      => S1 (Slot_L1),
      A_Case_Path       => S2 (Slot_L1, Slot_L2),
      A_Select_Path     => S2 (Slot_C1, Slot_L1),
      An_Or_Path        => S2 (Slot_C1, Slot_L1),
      A_Then_Abort_Path => S1 (Slot_L1));

   --  Representation_Clause_Kinds child order
   Rep_Clause_Slots : constant array (Representation_Clause_Kinds) of Slot_Seq :=
     (Not_A_Representation_Clause          => No_Slots,
      An_Attribute_Definition_Clause       => S2 (Slot_C1, Slot_C2),
      An_Enumeration_Representation_Clause => S2 (Slot_C1, Slot_C2),
      A_Record_Representation_Clause       => S3 (Slot_C1, Slot_C2, Slot_L1),
      An_At_Clause                         => S2 (Slot_C1, Slot_C2));

   --  Clause_Kinds child order
   Clause_Slots : constant array (Clause_Kinds) of Slot_Seq :=
     (Not_A_Clause            => No_Slots,
      A_Use_Package_Clause    => S1 (Slot_L1),
      A_Use_Type_Clause       => S1 (Slot_L1),
      A_With_Clause           => S1 (Slot_L1),
      A_Representation_Clause => No_Slots, -- dispatched via Rep_Clause_Slots
      A_Component_Clause      => S3 (Slot_C1, Slot_C2, Slot_C3));

   function Get_Slot_Sequence (Rec : Node_Rec) return Slot_Seq is
   begin
      case Rec.Elem_Kind is
         when Not_An_Element =>
            return No_Slots;

         when A_Pragma =>
            return S1 (Slot_L1);

         when A_Defining_Name =>
            return Def_Name_Slots (Rec.Def_Name_Kind);

         when A_Declaration =>
            return Decl_Slots (Rec.Decl_Kind);

         when A_Definition =>
            case Rec.Def_Kind is
               when A_Type_Definition =>
                  if Rec.Type_Kind = An_Access_Type_Definition then
                     return Access_Type_Slots (Rec.Access_Type_Kind);
                  elsif Rec.Type_Kind = A_Decimal_Fixed_Point_Definition then
                     --  Ensure delta (C1), digits (expr), range (constraint)
                     if Node_Valid (Rec.C3)
                       and then Get_Node (Rec.C3).Elem_Kind = An_Expression
                       and then Node_Valid (Rec.C2)
                       and then Get_Node (Rec.C2).Elem_Kind = A_Definition
                     then
                        return S3 (Slot_C1, Slot_C3, Slot_C2);
                     else
                        return S3 (Slot_C1, Slot_C2, Slot_C3);
                     end if;
                  else
                     return Type_Slots (Rec.Type_Kind);
                  end if;

               when A_Formal_Type_Definition =>
                  if Rec.Formal_Type_Kind = A_Formal_Access_Type_Definition then
                     return Access_Type_Slots (Rec.Access_Type_Kind);
                  else
                     return Formal_Type_Slots (Rec.Formal_Type_Kind);
                  end if;

               when A_Constraint =>
                  return Constraint_Slots (Rec.Constraint_Kind);

               when A_Discrete_Subtype_Definition | A_Discrete_Range =>
                  return Disc_Range_Slots (Rec.Disc_Range_Kind);

               when others =>
                  return Def_Slots (Rec.Def_Kind);
            end case;

         when An_Expression =>
            return Expr_Slots (Rec.Expr_Kind);

         when An_Association =>
            return Assoc_Slots (Rec.Assoc_Kind);

         when A_Statement =>
            return Stmt_Slots (Rec.Stmt_Kind);

         when A_Path =>
            return Path_Slots (Rec.Path_Kind);

         when A_Clause =>
            if Rec.Clause_Kind = A_Representation_Clause then
               return Rep_Clause_Slots (Rec.Rep_Clause_Kind);
            else
               return Clause_Slots (Rec.Clause_Kind);
            end if;

         when An_Exception_Handler =>
            return S3 (Slot_C1, Slot_L1, Slot_L2);
      end case;
   end Get_Slot_Sequence;

   -- =========================================================================
   -- 14.1 Traverse_Element
   -- =========================================================================

   procedure Traverse_Element
     (Element : in     Asis.Element;
      Control : in out Traverse_Control;
      State   : in out State_Information)
   is
      Root_Node : constant Node_Id := Elem_Node (Element);
      Ctx       : constant Context_Id := Elem_Ctx (Element);
      U         : constant Unit_Id := Elem_Unit (Element);
      Allow_Imp : Boolean;

      procedure Visit_Node (N : Node_Id);

      procedure Visit_Child (Child : Node_Id) is
      begin
         if Control /= Continue then
            return;
         end if;
         if Child = Nil_Node_Id or else not Node_Valid (Child) then
            return;
         end if;
         if not Allow_Imp and then Get_Node (Child).Is_Part_Of_Implicit then
            return;
         end if;

         Visit_Node (Child);
      end Visit_Child;

      procedure Visit_Slice (Slice : List_Slice) is
         Len : constant Natural := List_Length (Slice);
      begin
         for I in 1 .. Len loop
            exit when Control /= Continue;
            Visit_Child (List_Item (Slice, I));
         end loop;
      end Visit_Slice;

      procedure Visit_Node (N : Node_Id) is
         Elem : constant Asis.Element := Make_Elem (Ctx, U, N);
         Rec  : constant Node_Rec := Get_Node (N);
      begin
         Pre_Operation (Elem, Control, State);

         case Control is
            when Continue =>
               --  Special case: infix binary operator call `Left Op Right`
               if Rec.Elem_Kind = An_Expression
                 and then Rec.Expr_Kind = A_Function_Call
                 and then not Rec.Is_Prefix_Call
                 and then List_Length (Rec.L1) = 2
               then
                  Visit_Child (List_Item (Rec.L1, 1));
                  if Control = Continue then
                     Visit_Child (Rec.C1);
                  end if;
                  if Control = Continue then
                     Visit_Child (List_Item (Rec.L1, 2));
                  end if;
               else
                  declare
                     Seq : constant Slot_Seq := Get_Slot_Sequence (Rec);
                  begin
                     for I in Seq'Range loop
                        exit when Seq (I) = Slot_None
                          or else Control /= Continue;

                        case Seq (I) is
                           when Slot_None   => null;
                           when Slot_C1     => Visit_Child (Rec.C1);
                           when Slot_C2     => Visit_Child (Rec.C2);
                           when Slot_C3     => Visit_Child (Rec.C3);
                           when Slot_C4     => Visit_Child (Rec.C4);
                           when Slot_C5     => Visit_Child (Rec.C5);
                           when Slot_C6     => Visit_Child (Rec.C6);
                           when Slot_L1     => Visit_Slice (Rec.L1);
                           when Slot_L2     => Visit_Slice (Rec.L2);
                           when Slot_L3     => Visit_Slice (Rec.L3);
                           when Slot_L4     => Visit_Slice (Rec.L4);
                           when Slot_L5     => Visit_Slice (Rec.L5);
                           when Slot_Labels => Visit_Slice (Rec.Labels);
                        end case;
                     end loop;
                  end;
               end if;

               if Control = Terminate_Immediately then
                  return;
               elsif Control = Abandon_Siblings then
                  --  A child requested Abandon_Siblings: stop remaining
                  --  children and resume with this element's Post_Operation.
                  Control := Continue;
               end if;

               Post_Operation (Elem, Control, State);

               if Control = Abandon_Children then
                  Control := Continue;
               end if;

            when Abandon_Children =>
               --  Skip children and Post_Operation; resume with next sibling.
               Control := Continue;

            when Abandon_Siblings =>
               --  Skip children and Post_Operation; parent will abandon
               --  remaining siblings and resume with its own Post_Operation.
               null;

            when Terminate_Immediately =>
               null;
         end case;
      end Visit_Node;

   begin
      if Root_Node = Nil_Node_Id or else not Node_Valid (Root_Node) then
         Asis.Implementation.Set_Status
           (Status    => Value_Error,
            Diagnosis => To_Wide ("Traverse_Element: Nil_Element"));
         raise ASIS_Inappropriate_Element;
      end if;

      if Control /= Continue then
         return;
      end if;

      Allow_Imp := Get_Node (Root_Node).Is_Part_Of_Implicit;
      Visit_Node (Root_Node);
   end Traverse_Element;

end Asis.Iterator;
