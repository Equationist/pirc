-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 4 expression analysis, 2-pass overload resolution (RM 8.6),
-- syntactic ASIS node reclassification (Call vs Index vs Slice vs Conversion),
-- aggregates (RM 4.3), attributes (Annex K, RM 3.10.2), dispatching calls
-- (RM 3.9.2), procedure/entry call statements, and static evaluation (RM 4.9).

with A95_Containers.Hashed_Maps;
with A95_Containers.Vectors;
with Asis;           use Asis;
with A95_Sem.Scopes; use A95_Sem.Scopes;
with A95_Sem.Types;  use A95_Sem.Types;

package body A95_Sem.Exprs is

   use A95_Univ;

   -- =========================================================================
   -- Internal Data Structures
   -- =========================================================================

   type Interp_Kind is
     (IK_Entity,
      IK_Call,
      IK_Attr_Call,
      IK_Index,
      IK_Slice,
      IK_Conversion,
      IK_Literal,
      IK_Attr,
      IK_Short_Circuit,
      IK_Membership,
      IK_Paren,
      IK_Qualified,
      IK_Allocator,
      IK_Aggregate,
      IK_Deref);

   type Interp is record
      Kind          : Interp_Kind     := IK_Entity;
      Def_Node      : Node_Id         := Nil_Node_Id;
      Decl_Node     : Node_Id         := Nil_Node_Id;
      Result_Type   : Node_Id         := Nil_Node_Id;
      Prefix_Def    : Node_Id         := Nil_Node_Id;
      Prefix_Type   : Node_Id         := Nil_Node_Id;
      Op_Arg1_Type  : Node_Id         := Nil_Node_Id;
      Op_Arg2_Type  : Node_Id         := Nil_Node_Id;
      Is_Paramless  : Boolean         := False;
      Is_Predefined : Boolean         := False;
      Is_Univ_Op    : Boolean         := False;
      Is_Impl_Deref : Boolean         := False;
      Is_Class_Wide : Boolean         := False;
      Is_Synth_Op   : Boolean         := False;
      Attr_Kind     : Attribute_Kinds := Not_An_Attribute;
   end record;

   package Interp_Vecs is new A95_Containers.Vectors (Positive, Interp);

   function Make_Interp
     (Kind          : Interp_Kind     := IK_Entity;
      Def_Node      : Node_Id         := Nil_Node_Id;
      Decl_Node     : Node_Id         := Nil_Node_Id;
      Result_Type   : Node_Id         := Nil_Node_Id;
      Prefix_Def    : Node_Id         := Nil_Node_Id;
      Prefix_Type   : Node_Id         := Nil_Node_Id;
      Op_Arg1_Type  : Node_Id         := Nil_Node_Id;
      Op_Arg2_Type  : Node_Id         := Nil_Node_Id;
      Is_Paramless  : Boolean         := False;
      Is_Predefined : Boolean         := False;
      Is_Univ_Op    : Boolean         := False;
      Is_Impl_Deref : Boolean         := False;
      Is_Class_Wide : Boolean         := False;
      Is_Synth_Op   : Boolean         := False;
      Attr_Kind     : Attribute_Kinds := Not_An_Attribute) return Interp is
   begin
      return
        (Kind          => Kind,
         Def_Node      => Def_Node,
         Decl_Node     => Decl_Node,
         Result_Type   => Result_Type,
         Prefix_Def    => Prefix_Def,
         Prefix_Type   => Prefix_Type,
         Op_Arg1_Type  => Op_Arg1_Type,
         Op_Arg2_Type  => Op_Arg2_Type,
         Is_Paramless  => Is_Paramless,
         Is_Predefined => Is_Predefined,
         Is_Univ_Op    => Is_Univ_Op,
         Is_Impl_Deref => Is_Impl_Deref,
         Is_Class_Wide => Is_Class_Wide,
         Is_Synth_Op   => Is_Synth_Op,
         Attr_Kind     => Attr_Kind);
   end Make_Interp;

   function Make_SV_None return Static_Val is
      V : Static_Val;
   begin
      V.Kind := SV_None;
      return V;
   end Make_SV_None;

   function Make_SV_Null return Static_Val is
      V : Static_Val;
   begin
      V.Kind := SV_Null;
      return V;
   end Make_SV_Null;

   -- Scoped Pass-1 memoization table keyed by Expr Node_Id.
   -- Enabled strictly during read-only Pass-1 Collect_Interps traversals and
   -- cleared before any AST mutation (Commit_Interp) or scope transition.
   package Interp_Memo_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Interp_Vecs.Vector,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=",
      "="             => Interp_Vecs."=");

   Interp_Memo                  : Interp_Memo_Maps.Map;
   Interp_Memo_Active           : Boolean := False;
   In_Unevaluated_Short_Circuit : Natural := 0;

   procedure Begin_Interp_Memo (Was_Active : out Boolean) is
   begin
      Was_Active := Interp_Memo_Active;
      if not Was_Active then
         Interp_Memo_Maps.Clear (Interp_Memo);
         Interp_Memo_Active := True;
      end if;
   end Begin_Interp_Memo;

   procedure End_Interp_Memo (Was_Active : Boolean) is
   begin
      if not Was_Active then
         Interp_Memo_Maps.Clear (Interp_Memo);
         Interp_Memo_Active := False;
      end if;
   end End_Interp_Memo;

   type Formal_Param is record
      Spec_Node    : Node_Id    := Nil_Node_Id;
      Def_Name     : Node_Id    := Nil_Node_Id;
      Name_Lower   : Name_Id    := Nil_Name_Id;
      Param_Type   : Node_Id    := Nil_Node_Id;
      Mode         : Mode_Kinds := A_Default_In_Mode;
      Is_Access    : Boolean    := False;
      Default_Expr : Node_Id    := Nil_Node_Id;
   end record;

   package Formal_Vecs is new A95_Containers.Vectors (Positive, Formal_Param);

   type Record_Comp is record
      Def_Name   : Node_Id := Nil_Node_Id;
      Decl_Node  : Node_Id := Nil_Node_Id;
      Name_Lower : Name_Id := Nil_Name_Id;
      Comp_Type  : Node_Id := Nil_Node_Id;
      Is_Discrim : Boolean := False;
      Is_Aliased : Boolean := False;
   end record;

   package Comp_Vecs is new A95_Containers.Vectors (Positive, Record_Comp);

   -- Forward declarations for mutually recursive helpers
   procedure Collect_Interps
     (S    : Sem_Context;
      Expr : Node_Id;
      Out_I : out Interp_Vecs.Vector);

   function Commit_Interp
     (S          : Sem_Context;
      Expr       : Node_Id;
      Chosen     : Interp;
      Expected_T : Node_Id;
      Any_Class  : Boolean := False) return Node_Id;

   function Try_Lookup_Subtype_Mark
     (S    : Sem_Context;
      Mark : Node_Id) return Node_Id;

   function Eval_Static_Inner
     (S     : Sem_Context;
      Expr  : Node_Id;
      Depth : Natural) return A95_Univ.Static_Val;

   -- =========================================================================
   -- Classification & AST Helpers
   -- =========================================================================

   function Lower_Name (N : Node_Id) return Name_Id is
   begin
      if not Node_Valid (N) then
         return Nil_Name_Id;
      end if;
      declare
         Nm : constant Name_Id := Get_Node (N).Name;
      begin
         if Nm = Nil_Name_Id then
            return Nil_Name_Id;
         end if;
         return Intern_Lower (Name_Text (Nm));
      end;
   end Lower_Name;

   -- True when T is a synthetic anonymous access type (access T parameter/discriminant/stream)
   function Is_Synthetic_Anon_Access (S : Sem_Context; T : Node_Id) return Boolean is
      B : constant Node_Id := Base_Type_Decl (T);
   begin
      if not Node_Valid (B) or else Is_Universal_Access (S, B) then
         return False;
      end if;
      return Is_Access_To_Object (B)
        and then Get_Node (B).Is_Part_Of_Implicit
        and then List_Length (Get_Node (B).L1) = 0;
   end Is_Synthetic_Anon_Access;

   -- RM 12.5.1(23), AI-00398: Given a node inside a generic instance whose
   -- template counterpart resolved to a formal discriminant, return that
   -- discriminant's 1-based position in its discriminant part (0 if none).
   function Template_Discriminant_Position (Inst_Node : Node_Id) return Natural is
      NR : constant Node_Rec := Get_Node (Inst_Node);
   begin
      if not NR.Is_Part_Of_Instance or else not Node_Valid (NR.Sem_Inst_From) then
         return 0;
      end if;
      declare
         Orig_R    : constant Node_Rec := Get_Node (NR.Sem_Inst_From);
         Orig_Def  : constant Node_Id  := Orig_R.Sem_Def;
         Orig_Decl : constant Node_Id  := Orig_R.Sem_Decl;
      begin
         if not Node_Valid (Orig_Def) or else not Node_Valid (Orig_Decl)
           or else Get_Node (Orig_Decl).Decl_Kind /= A_Discriminant_Specification
           or else not Node_Valid (Get_Node (Orig_Decl).Parent)
         then
            return 0;
         end if;
         declare
            DP  : constant Node_Rec := Get_Node (Get_Node (Orig_Decl).Parent);
            Idx : Natural := 0;
         begin
            for DI in 1 .. List_Length (DP.L1) loop
               declare
                  DS : constant Node_Id := List_Item (DP.L1, DI);
               begin
                  if Node_Valid (DS) then
                     for DJ in 1 .. List_Length (Get_Node (DS).L1) loop
                        Idx := Idx + 1;
                        if List_Item (Get_Node (DS).L1, DJ) = Orig_Def then
                           return Idx;
                        end if;
                     end loop;
                  end if;
               end;
            end loop;
         end;
      end;
      return 0;
   end Template_Discriminant_Position;

   -- Construct anonymous `access Ada.Streams.Root_Stream_Type'Class` for stream attributes
   function Make_Stream_Access_Type
     (S         : Sem_Context;
      Host_Unit : Unit_Id;
      Span      : Source_Span) return Node_Id
   is
   begin
      if not Node_Valid (S.Std.Ada_Root_Stream) then
         return Nil_Node_Id;
      end if;
      declare
         CW : constant Node_Id := Make_Class_Wide_Type (S, S.Std.Ada_Root_Stream);
      begin
         if not Node_Valid (CW) then
            return Nil_Node_Id;
         end if;
         return Make_Anon_Access_Type (S, Host_Unit, Span, CW);
      end;
   end Make_Stream_Access_Type;

   function Is_Root_Int_Type (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_Universal_Int (S, T)
        or else (Node_Valid (S.Std.Root_Int_Decl)
                 and then Base_Type_Decl (T) = S.Std.Root_Int_Decl);
   end Is_Root_Int_Type;

   function Is_Root_Real_Type (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_Universal_Real (S, T)
        or else (Node_Valid (S.Std.Root_Real_Decl)
                 and then Base_Type_Decl (T) = S.Std.Root_Real_Decl);
   end Is_Root_Real_Type;

   -- RM 8.6(29): preference applies to root_integer / root_real (and universal_access),
   -- NOT universal_fixed.
   function Is_Root_Pref_Type (S : Sem_Context; T : Node_Id) return Boolean is
   begin
      return Is_Root_Int_Type (S, T)
        or else Is_Root_Real_Type (S, T)
        or else Is_Universal_Access (S, T);
   end Is_Root_Pref_Type;

   -- Compare two type nodes accounting for completed incomplete types and partial/full views
   function Same_Type_Decl (T1, T2 : Node_Id) return Boolean is
   begin
      if not Node_Valid (T1) or else not Node_Valid (T2) then
         return T1 = T2;
      end if;
      if Base_Type_Decl (T1) = Base_Type_Decl (T2) then
         return True;
      end if;
      if Is_Class_Wide (T1) /= Is_Class_Wide (T2) then
         return False;
      end if;
      if Is_Class_Wide (T1) then
         return Full_Type_Decl (Specific_Type_Of (T1)) =
                Full_Type_Decl (Specific_Type_Of (T2));
      end if;
      return Full_Type_Decl (T1) = Full_Type_Decl (T2);
   end Same_Type_Decl;

   -- True when Own1 and Own2 belong to the same declarative region (spec/body pairs)
   function Same_Decl_Region (Own1, Own2 : Node_Id) return Boolean is
      function Canonical_Region (N : Node_Id) return Node_Id is
         R : constant Node_Rec := Get_Node (N);
      begin
         if R.Elem_Kind = A_Declaration
           and then R.Decl_Kind = A_Package_Body_Declaration
           and then Node_Valid (R.Sem_Decl)
         then
            return R.Sem_Decl;
         end if;
         return N;
      end Canonical_Region;
   begin
      if not Node_Valid (Own1) or else not Node_Valid (Own2) then
         return False;
      end if;
      declare
         C1 : constant Node_Id  := Canonical_Region (Own1);
         C2 : constant Node_Id  := Canonical_Region (Own2);
         R1 : constant Node_Rec := Get_Node (C1);
         R2 : constant Node_Rec := Get_Node (C2);
      begin
         return C1 = C2
           or else (Node_Valid (R1.Sem_Decl) and then R1.Sem_Decl = C2)
           or else (Node_Valid (R2.Sem_Decl) and then R2.Sem_Decl = C1)
           or else (Node_Valid (R1.Sem_Body) and then R1.Sem_Body = C2)
           or else (Node_Valid (R2.Sem_Body) and then R2.Sem_Body = C1);
      end;
   end Same_Decl_Region;

   -- Search enumeration type T (unwrapping subtypes & derivations) for defining character literal
   function Find_Char_Literal_In_Type
     (T         : Node_Id;
      Exact_Img : String) return Node_Id
   is
      RT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (T));
   begin
      if not Node_Valid (RT) then
         return Nil_Node_Id;
      end if;
      declare
         TR : constant Node_Rec := Get_Node (RT);
      begin
         if TR.Elem_Kind = A_Declaration and then Node_Valid (TR.C2) then
            declare
               VR : constant Node_Rec := Get_Node (TR.C2);
            begin
               if VR.Elem_Kind = A_Definition
                 and then VR.Def_Kind = A_Type_Definition
                 and then VR.Type_Kind = An_Enumeration_Type_Definition
               then
                  for I in 1 .. List_Length (VR.L1) loop
                     declare
                        LSpec : constant Node_Id := List_Item (VR.L1, I);
                        DN    : constant Node_Id := First_Def_Name (LSpec);
                     begin
                        if Node_Valid (DN)
                          and then Get_Node (DN).Def_Name_Kind = A_Defining_Character_Literal
                          and then Name_Text (Get_Node (DN).Name) = Exact_Img
                        then
                           return DN;
                        end if;
                     end;
                  end loop;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Find_Char_Literal_In_Type;

   -- RM 4.9(26): True when T is a static string subtype
   function Is_Static_String_Subtype
     (S : Sem_Context;
      T : Node_Id) return Boolean
   is
      FT : Node_Id;
      RT : Node_Id;
   begin
      if not Node_Valid (T) or else not Is_String_Type (S, T) then
         return False;
      end if;
      FT := Full_Type_Decl (T);
      RT := Root_Type_Decl (T);
      if (Node_Valid (FT) and then Get_Node (FT).Decl_Kind = A_Formal_Type_Declaration)
        or else (Node_Valid (RT) and then Get_Node (RT).Decl_Kind = A_Formal_Type_Declaration)
      then
         return False;
      end if;
      if Get_Node (T).Decl_Kind = A_Subtype_Declaration
        and then Node_Valid (Get_Node (T).C2)
      then
         declare
            SI : constant Node_Rec := Get_Node (Get_Node (T).C2);
         begin
            if SI.Def_Kind = A_Subtype_Indication and then Node_Valid (SI.C2) then
               declare
                  CR : constant Node_Rec := Get_Node (SI.C2);
               begin
                  if CR.Constraint_Kind = An_Index_Constraint
                    and then List_Length (CR.L1) >= 1
                  then
                     declare
                        Rng : constant Node_Id := List_Item (CR.L1, 1);
                     begin
                        if not Has_Sem (Rng)
                          or else not (Get_Sem (S, Rng).Has_Static_Lo
                                       and then Get_Sem (S, Rng).Has_Static_Hi)
                        then
                           return False;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
      return True;
   end Is_Static_String_Subtype;

   -- RM 4.9(5), 4.9(26): A constant declaration is static only if its nominal subtype is static
   function Has_Static_Constant_Subtype
     (S    : Sem_Context;
      Decl : Node_Id) return Boolean
   is
      DR      : constant Node_Rec := Get_Node (Decl);
      Const_T : constant Node_Id  := DR.Sem_Type;
   begin
      if not Node_Valid (Const_T) then
         return False;
      end if;

      if Is_Scalar (Const_T) then
         if not Is_Static_Subtype_In_View (S, Const_T) then
            return False;
         end if;
         if Node_Valid (DR.C1)
           and then Get_Node (DR.C1).Elem_Kind = A_Definition
           and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (DR.C1).C2)
         then
            if not Has_Sem (DR.C1)
              or else not (Get_Sem (S, DR.C1).Has_Static_Lo
                           and then Get_Sem (S, DR.C1).Has_Static_Hi)
            then
               return False;
            end if;
         end if;
         return True;

      elsif Is_String_Type (S, Const_T) then
         if Node_Valid (DR.C1)
           and then Get_Node (DR.C1).Elem_Kind = A_Definition
           and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (DR.C1).C2)
         then
            declare
               CR : constant Node_Rec := Get_Node (Get_Node (DR.C1).C2);
            begin
               if CR.Constraint_Kind = An_Index_Constraint
                 and then List_Length (CR.L1) >= 1
               then
                  declare
                     Rng : constant Node_Id := List_Item (CR.L1, 1);
                  begin
                     if not Has_Sem (Rng)
                       or else not (Get_Sem (S, Rng).Has_Static_Lo
                                    and then Get_Sem (S, Rng).Has_Static_Hi)
                     then
                        return False;
                     end if;
                  end;
               end if;
            end;
         end if;

         return Is_Static_String_Subtype (S, Const_T);
      end if;

      return False;
   end Has_Static_Constant_Subtype;

   function Is_Type_Decl_Node (Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Decl);
      begin
         return R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind in A_Type_Declaration or else R.Decl_Kind = A_Subtype_Declaration or else R.Decl_Kind = A_Formal_Type_Declaration);
      end;
   end Is_Type_Decl_Node;

   function Is_Callable_Function_Decl (Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Decl);
      begin
         return R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind = A_Function_Declaration or else R.Decl_Kind = A_Function_Body_Declaration or else R.Decl_Kind = A_Function_Body_Stub or else R.Decl_Kind = A_Function_Renaming_Declaration or else R.Decl_Kind = A_Function_Instantiation or else R.Decl_Kind = A_Formal_Function_Declaration);
      end;
   end Is_Callable_Function_Decl;

   function Is_Callable_Procedure_Decl (Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Decl);
      begin
         return R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind = A_Procedure_Declaration or else R.Decl_Kind = A_Procedure_Body_Declaration or else R.Decl_Kind = A_Procedure_Body_Stub or else R.Decl_Kind = A_Procedure_Renaming_Declaration or else R.Decl_Kind = A_Procedure_Instantiation or else R.Decl_Kind = A_Formal_Procedure_Declaration);
      end;
   end Is_Callable_Procedure_Decl;

   function Is_Entry_Decl (Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Decl);
      begin
         return R.Elem_Kind = A_Declaration
           and then R.Decl_Kind = An_Entry_Declaration;
      end;
   end Is_Entry_Decl;

   -- RM 8.6(17): Within a generic subprogram body (including a separate subunit),
   -- the name of the generic subprogram denotes its current instance (a callable subprogram).
   function Is_Current_Gen_Instance (S : Sem_Context; Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      for It_1 in 1 .. Natural (Subp_Ctx_Vecs.Length (S.Subp_Stack)) loop
         declare
            SC : constant Subp_Ctx := Subp_Ctx_Vecs.Element (S.Subp_Stack, It_1);
         begin
            if SC.Subp_Node = Decl then
               return True;
            end if;
            if Node_Valid (SC.Subp_Node) then
               declare
                  Cur : Node_Id := Get_Node (SC.Subp_Node).Sem_Decl;
               begin
                  for Hop in 1 .. 4 loop
                     exit when not Node_Valid (Cur);
                     if Cur = Decl then
                        return True;
                     end if;
                     Cur := Get_Node (Cur).Sem_Decl;
                  end loop;
               end;
               -- Also match inside an instantiation of generic subprogram Decl
               declare
                  Inst_F : constant Node_Id := Get_Node (SC.Subp_Node).Sem_Inst_From;
               begin
                  if Node_Valid (Inst_F)
                    and then (Inst_F = Decl or else Get_Node (Inst_F).Sem_Decl = Decl)
                  then
                     return True;
                  end if;
               end;
            end if;
            if Node_Valid (Get_Node (Decl).Sem_Body) then
               declare
                  B : constant Node_Id := Get_Node (Decl).Sem_Body;
               begin
                  if B = SC.Subp_Node
                    or else (Node_Valid (Get_Node (B).Sem_Body)
                             and then Get_Node (B).Sem_Body = SC.Subp_Node)
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end loop;
      return False;
   end Is_Current_Gen_Instance;

   function Is_Callable_Function_In_Ctx (S : Sem_Context; Decl : Node_Id) return Boolean is
   begin
      return Is_Callable_Function_Decl (Decl)
        or else (Node_Valid (Decl)
                 and then Get_Node (Decl).Decl_Kind = A_Generic_Function_Declaration
                 and then Is_Current_Gen_Instance (S, Decl));
   end Is_Callable_Function_In_Ctx;

   function Is_Callable_Procedure_In_Ctx (S : Sem_Context; Decl : Node_Id) return Boolean is
   begin
      return Is_Callable_Procedure_Decl (Decl)
        or else (Node_Valid (Decl)
                 and then Get_Node (Decl).Decl_Kind = A_Generic_Procedure_Declaration
                 and then Is_Current_Gen_Instance (S, Decl));
   end Is_Callable_Procedure_In_Ctx;

   function Is_Subprogram_Decl (Decl : Node_Id) return Boolean is
   begin
      return Is_Callable_Function_Decl (Decl) or else Is_Callable_Procedure_Decl (Decl);
   end Is_Subprogram_Decl;

   function Is_Package_Decl (Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Decl);
      begin
         return R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind = A_Package_Declaration or else R.Decl_Kind = A_Package_Renaming_Declaration or else R.Decl_Kind = A_Package_Instantiation or else R.Decl_Kind = A_Formal_Package_Declaration or else R.Decl_Kind = A_Formal_Package_Declaration_With_Box);
      end;
   end Is_Package_Decl;

   function Is_Object_Decl (Decl : Node_Id) return Boolean is
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Decl);
      begin
         return R.Elem_Kind = A_Declaration
           and then (R.Decl_Kind = A_Variable_Declaration or else R.Decl_Kind = A_Constant_Declaration or else R.Decl_Kind = A_Deferred_Constant_Declaration or else R.Decl_Kind = A_Single_Task_Declaration or else R.Decl_Kind = A_Single_Protected_Declaration or else R.Decl_Kind = An_Object_Renaming_Declaration or else R.Decl_Kind = A_Component_Declaration or else R.Decl_Kind = A_Discriminant_Specification or else R.Decl_Kind = A_Parameter_Specification or else R.Decl_Kind = A_Loop_Parameter_Specification or else R.Decl_Kind = An_Entry_Index_Specification or else R.Decl_Kind = A_Formal_Object_Declaration or else R.Decl_Kind = A_Choice_Parameter_Specification);
      end;
   end Is_Object_Decl;

   function Unwrap_Subp_Target (Decl : Node_Id) return Node_Id is
      Cur : Node_Id := Decl;
   begin
      for Depth in 1 .. 8 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind /= A_Declaration then
               exit;
            end if;
            if (R.Decl_Kind = A_Function_Instantiation or else R.Decl_Kind = A_Procedure_Instantiation) then
               if Node_Valid (R.Sem_Decl) and then R.Sem_Decl /= Cur then
                  Cur := R.Sem_Decl;
               elsif Node_Valid (R.Sem_Extra) and then R.Sem_Extra /= Cur then
                  Cur := R.Sem_Extra;
               else
                  exit;
               end if;
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Unwrap_Subp_Target;

   function Rightmost_Name (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
   begin
      while Node_Valid (Cur) loop
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = An_Expression
              and then R.Expr_Kind = A_Selected_Component
            then
               Cur := R.C2;
            else
               return Cur;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Rightmost_Name;

   procedure Set_Name_Sem
     (N        : Node_Id;
      Def_Node : Node_Id;
      Decl_Id  : Node_Id;
      Typ      : Node_Id := Nil_Node_Id)
   is
      Target : Node_Id := N;
   begin
      if not Node_Valid (N) then
         return;
      end if;

      declare
         R : Node_Rec := Get_Node (N);
      begin
         if Node_Valid (Def_Node) then
            R.Sem_Def := Def_Node;
         end if;
         if Node_Valid (Decl_Id) then
            R.Sem_Decl := Decl_Id;
         end if;
         if Node_Valid (Typ) then
            R.Sem_Type := Typ;
            R.Is_Class_Wide := Is_Class_Wide (Typ);
         end if;
         Set_Node (N, R);
      end;

      Target := Rightmost_Name (N);
      if Node_Valid (Target) and then Target /= N then
         declare
            TR : Node_Rec := Get_Node (Target);
         begin
            if Node_Valid (Def_Node) then
               TR.Sem_Def := Def_Node;
            end if;
            if Node_Valid (Decl_Id) then
               TR.Sem_Decl := Decl_Id;
            end if;
            if Node_Valid (Typ) then
               TR.Sem_Type := Typ;
               TR.Is_Class_Wide := Is_Class_Wide (Typ);
            end if;
            Set_Node (Target, TR);
         end;
      end if;
   end Set_Name_Sem;

   function Mark_To_Type_Direct (S : Sem_Context; Mark : Node_Id) return Node_Id is
   begin
      if not Node_Valid (Mark) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Mark);
      begin
         if Node_Valid (R.Sem_Type) then
            return R.Sem_Type;
         end if;
         if Node_Valid (R.Sem_Decl) and then Is_Type_Decl_Node (R.Sem_Decl) then
            return R.Sem_Decl;
         end if;
         if Node_Valid (R.Sem_Def) then
            declare
               D : constant Node_Id := Decl_Of_Def_Name (R.Sem_Def);
            begin
               if Is_Type_Decl_Node (D) then
                  return D;
               end if;
            end;
         end if;
      end;
      return Try_Lookup_Subtype_Mark (S, Mark);
   end Mark_To_Type_Direct;

   function Subp_Return_Type (S : Sem_Context; Decl : Node_Id) return Node_Id is
      D : constant Node_Id := Unwrap_Subp_Target (Decl);
   begin
      if not Node_Valid (D) then
         return Nil_Node_Id;
      end if;

      declare
         R : constant Node_Rec := Get_Node (D);
      begin
         if R.Elem_Kind = A_Declaration then
            if Is_Access_To_Subprogram (D) then
               declare
                  FT : constant Node_Id := Full_Type_Decl (D);
               begin
                  if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2) then
                     declare
                        VR : constant Node_Rec := Get_Node (Get_Node (FT).C2);
                     begin
                        if (VR.Access_Type_Kind = An_Access_To_Function or else VR.Access_Type_Kind = An_Access_To_Protected_Function)
                        then
                           return Mark_To_Type_Direct (S, VR.C3);
                        end if;
                     end;
                  end if;
               end;
               return Nil_Node_Id;
            end if;

            if Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            end if;
            if Is_Callable_Function_Decl (D) and then Node_Valid (R.C1) then
               return Mark_To_Type_Direct (S, R.C1);
            end if;
         end if;
      end;
      return Nil_Node_Id;
   end Subp_Return_Type;

   function Subp_Params (Decl : Node_Id) return List_Slice is
      D : constant Node_Id := Unwrap_Subp_Target (Decl);
   begin
      if not Node_Valid (D) then
         return Empty_Slice;
      end if;

      declare
         R : constant Node_Rec := Get_Node (D);
      begin
         if R.Elem_Kind /= A_Declaration then
            return Empty_Slice;
         end if;

         if Is_Access_To_Subprogram (D) then
            declare
               FT : constant Node_Id := Full_Type_Decl (D);
            begin
               if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2) then
                  return Get_Node (Get_Node (FT).C2).L1;
               end if;
            end;
            return Empty_Slice;
         end if;

         return R.L2;
      end;
   end Subp_Params;

   function Decl_Type (S : Sem_Context; Decl_Or_Def : Node_Id) return Node_Id is
      D : Node_Id := Decl_Or_Def;
   begin
      if not Node_Valid (D) then
         return Nil_Node_Id;
      end if;

      if Get_Node (D).Elem_Kind = A_Defining_Name then
         if Node_Valid (Get_Node (D).Sem_Type) then
            return Get_Node (D).Sem_Type;
         end if;
         D := Decl_Of_Def_Name (D);
      end if;

      if not Node_Valid (D) then
         return Nil_Node_Id;
      end if;

      declare
         R : constant Node_Rec := Get_Node (D);
      begin
         if R.Elem_Kind /= A_Declaration then
            return R.Sem_Type;
         end if;

         if Is_Type_Decl_Node (D) then
            return D;
         end if;

         if Node_Valid (R.Sem_Type) then
            return R.Sem_Type;
         end if;

         case R.Decl_Kind is
            when An_Integer_Number_Declaration =>
               return S.Std.Univ_Int_Decl;

            when A_Real_Number_Declaration =>
               return S.Std.Univ_Real_Decl;

            when An_Enumeration_Literal_Specification =>
               declare
                  P1 : constant Node_Id := R.Parent;
                  P2 : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (P1) then
                     P2 := Get_Node (P1).Parent;
                  end if;
                  if Node_Valid (P2) and then Is_Type_Decl_Node (P2) then
                     return P2;
                  end if;
               end;

            when A_Single_Task_Declaration | A_Single_Protected_Declaration =>
               return D;

            when A_Choice_Parameter_Specification =>
               return S.Std.Ada_Exc_Occ;

            when A_Function_Declaration
               | A_Function_Body_Declaration
               | A_Function_Body_Stub
               | A_Function_Renaming_Declaration
               | A_Function_Instantiation
               | A_Formal_Function_Declaration
            =>
               return Subp_Return_Type (S, D);

            when A_Variable_Declaration
               | A_Constant_Declaration
               | A_Deferred_Constant_Declaration
               | An_Object_Renaming_Declaration
               | A_Parameter_Specification
               | A_Discriminant_Specification
               | A_Formal_Object_Declaration
            =>
               if Node_Valid (R.C1) then
                  declare
                     V : constant Node_Rec := Get_Node (R.C1);
                  begin
                     if Node_Valid (V.Sem_Type) then
                        return V.Sem_Type;
                     end if;
                     if V.Elem_Kind = A_Definition and then V.Def_Kind = A_Subtype_Indication then
                        return Mark_To_Type_Direct (S, V.C1);
                     elsif V.Elem_Kind = An_Expression then
                        return Mark_To_Type_Direct (S, R.C1);
                     end if;
                  end;
               end if;

            when A_Component_Declaration =>
               if Node_Valid (R.C1) then
                  declare
                     CD : constant Node_Rec := Get_Node (R.C1);
                  begin
                     if Node_Valid (CD.Sem_Type) then
                        return CD.Sem_Type;
                     end if;
                     if CD.Elem_Kind = A_Definition
                       and then CD.Def_Kind = A_Component_Definition
                       and then Node_Valid (CD.C1)
                     then
                        declare
                           SI : constant Node_Rec := Get_Node (CD.C1);
                        begin
                           if Node_Valid (SI.Sem_Type) then
                              return SI.Sem_Type;
                           end if;
                           if SI.Elem_Kind = A_Definition
                             and then SI.Def_Kind = A_Subtype_Indication
                           then
                              return Mark_To_Type_Direct (S, SI.C1);
                           end if;
                        end;
                     end if;
                  end;
               end if;

            when others =>
               null;
         end case;
      end;

      return Nil_Node_Id;
   end Decl_Type;

   procedure Flatten_Formals
     (S       : Sem_Context;
      Profile : List_Slice;
      Result  : out Formal_Vecs.Vector)
   is
   begin
      Formal_Vecs.Clear (Result);
      for I in 1 .. List_Length (Profile) loop
         declare
            P_Node : constant Node_Id := List_Item (Profile, I);
         begin
            if Node_Valid (P_Node) then
               declare
                  PR     : constant Node_Rec := Get_Node (P_Node);
                  P_Type : Node_Id := Decl_Type (S, P_Node);
                  Is_Acc : constant Boolean :=
                    (PR.Trait_Kind = An_Access_Definition_Trait);
               begin
                  if not Node_Valid (P_Type) and then Node_Valid (PR.C1) then
                     P_Type := Mark_To_Type_Direct (S, PR.C1);
                  end if;
                  for J in 1 .. List_Length (PR.L1) loop
                     declare
                        DN : constant Node_Id := List_Item (PR.L1, J);
                     begin
                        Formal_Vecs.Append (Result, (Spec_Node    => P_Node,
                            Def_Name     => DN,
                            Name_Lower   => Lower_Name (DN),
                            Param_Type   => P_Type,
                            Mode         => PR.Mode_Kind,
                            Is_Access    => Is_Acc,
                            Default_Expr => PR.C2));
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;
   end Flatten_Formals;

   function All_Params_Defaulted (S : Sem_Context; Decl : Node_Id) return Boolean is
      Formals : Formal_Vecs.Vector;
   begin
      Flatten_Formals (S, Subp_Params (Decl), Formals);
      for It_2 in 1 .. Natural (Formal_Vecs.Length (Formals)) loop
         declare
            F : constant Formal_Param := Formal_Vecs.Element (Formals, It_2);
         begin
            if not Node_Valid (F.Default_Expr) then
               return False;
            end if;
         end;
      end loop;
      return True;
   end All_Params_Defaulted;

   function Unescape_String_Literal (Raw : String) return String is
      Buf : Unbounded_String;
      I   : Positive;
   begin
      if Raw'Length < 2 then
         return Raw;
      end if;
      I := Raw'First + 1;
      while I <= Raw'Last - 1 loop
         if Raw (I) = '"' and then I + 1 <= Raw'Last - 1 and then Raw (I + 1) = '"' then
            Append (Buf, '"');
            I := I + 2;
         else
            Append (Buf, Raw (I));
            I := I + 1;
         end if;
      end loop;
      return To_String (Buf);
   end Unescape_String_Literal;

   function Char_Literal_Code (Raw : String) return Integer_64 is
   begin
      if Raw'Length >= 3 and then Raw (Raw'First) = ''' and then Raw (Raw'Last) = ''' then
         return Integer_64 (Character'Pos (Raw (Raw'First + 1)));
      elsif Raw'Length = 1 then
         return Integer_64 (Character'Pos (Raw (Raw'First)));
      end if;
      return 0;
   end Char_Literal_Code;

   function Enum_Lit_Position (S : Sem_Context; Lit_Decl : Node_Id) return Integer_64 is
   begin
      if not Node_Valid (Lit_Decl) then
         return 0;
      end if;
      if Has_Sem (Lit_Decl) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Lit_Decl);
         begin
            if Info.Has_Static_Val and then Info.Static_Val.Kind = SV_Enum then
               return Info.Static_Val.Enum_Pos;
            end if;
         end;
      end if;

      declare
         R   : constant Node_Rec := Get_Node (Lit_Decl);
         Par : constant Node_Id := R.Parent;
      begin
         if Node_Valid (Par) then
            declare
               PR : constant Node_Rec := Get_Node (Par);
            begin
               if PR.Elem_Kind = A_Definition
                 and then PR.Def_Kind = A_Type_Definition
                 and then PR.Type_Kind = An_Enumeration_Type_Definition
               then
                  for I in 1 .. List_Length (PR.L1) loop
                     if List_Item (PR.L1, I) = Lit_Decl then
                        return Integer_64 (I - 1);
                     end if;
                  end loop;
               end if;
            end;
         end if;
      end;
      return 0;
   end Enum_Lit_Position;

   procedure Get_Modulus_If_Modular
     (S      : Sem_Context;
      T      : Node_Id;
      Has_M  : out Boolean;
      Mod_V  : out Big_Int)
   is
      BT : constant Node_Id := Base_Type_Decl (T);
      FT : constant Node_Id := Full_Type_Decl (T);
   begin
      Has_M := False;
      Mod_V := Zero;
      if not Is_Modular_Integer (T) then
         return;
      end if;
      if Node_Valid (FT) and then Has_Sem (FT) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, FT);
         begin
            if Info.Has_Modulus and then not Is_Zero (Info.Modulus) then
               Has_M := True;
               Mod_V := Info.Modulus;
               return;
            end if;
         end;
      end if;
      if Node_Valid (BT) and then Has_Sem (BT) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, BT);
         begin
            if Info.Has_Modulus and then not Is_Zero (Info.Modulus) then
               Has_M := True;
               Mod_V := Info.Modulus;
               return;
            end if;
         end;
      end if;
   end Get_Modulus_If_Modular;

   function Default_Type_Size_Bits (S : Sem_Context; T : Node_Id) return Integer_64 is
      BT : constant Node_Id := Base_Type_Decl (T);
      FT : constant Node_Id := Full_Type_Decl (T);
      RT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (T));
   begin
      if Node_Valid (T) and then Has_Sem (T) and then Get_Sem (S, T).Has_Size then
         return Get_Sem (S, T).Size_Bits;
      end if;
      if Node_Valid (FT) and then Has_Sem (FT) and then Get_Sem (S, FT).Has_Size then
         return Get_Sem (S, FT).Size_Bits;
      end if;
      if Node_Valid (BT) and then Has_Sem (BT) and then Get_Sem (S, BT).Has_Size then
         return Get_Sem (S, BT).Size_Bits;
      end if;
      if Node_Valid (RT) and then Has_Sem (RT) and then Get_Sem (S, RT).Has_Size then
         return Get_Sem (S, RT).Size_Bits;
      end if;
      if BT = S.Std.Boolean_Decl or else RT = S.Std.Boolean_Decl then
         return 8;
      elsif BT = S.Std.Character_Decl or else BT = S.Std.Short_Short_Int
        or else RT = S.Std.Character_Decl or else RT = S.Std.Short_Short_Int
      then
         return 8;
      elsif BT = S.Std.Wide_Char_Decl or else BT = S.Std.Short_Int
        or else RT = S.Std.Wide_Char_Decl or else RT = S.Std.Short_Int
      then
         return 16;
      elsif BT = S.Std.Integer_Decl or else BT = S.Std.Float_Decl
        or else RT = S.Std.Integer_Decl or else RT = S.Std.Float_Decl
      then
         return 32;
      elsif BT = S.Std.Long_Int or else BT = S.Std.Long_Long_Int
        or else BT = S.Std.Long_Float_Decl or else BT = S.Std.Duration_Decl
        or else RT = S.Std.Long_Int or else RT = S.Std.Long_Long_Int
        or else RT = S.Std.Long_Float_Decl or else RT = S.Std.Duration_Decl
      then
         return 64;
      elsif Is_Access (T) then
         return 64;
      elsif Is_Modular_Integer (T) then
         declare
            Has_M : Boolean := False;
            M     : Big_Int := Zero;
         begin
            Get_Modulus_If_Modular (S, T, Has_M, M);
            if Has_M then
               if not Fits_U64 (M) then
                  return 64;
               else
                  declare
                     MU : constant Unsigned_64 := To_U64 (M);
                  begin
                     if MU = 0 or else MU > 16#1_0000_0000# then
                        return 64;
                     elsif MU <= 256 then
                        return 8;
                     elsif MU <= 65536 then
                        return 16;
                     else
                        return 32;
                     end if;
                  end;
               end if;
            end if;
            return 32;
         end;
      elsif Is_Signed_Integer (T) then
         declare
            Check_T : Node_Id := BT;
         begin
            if Node_Valid (RT) then
               Check_T := RT;
            elsif Node_Valid (FT) then
               Check_T := FT;
            end if;
            if Node_Valid (Check_T) and then Has_Sem (Check_T) then
               declare
                  CI : constant Sem_Info_Rec := Get_Sem (S, Check_T);
               begin
                  if CI.Has_Static_Lo and then CI.Has_Static_Hi
                    and then CI.Static_Lo.Kind = SV_Int
                    and then CI.Static_Hi.Kind = SV_Int
                  then
                     if Fits_I64 (CI.Static_Lo.Int_Val) and then Fits_I64 (CI.Static_Hi.Int_Val) then
                        declare
                           Lo : constant Integer_64 := To_I64 (CI.Static_Lo.Int_Val);
                           Hi : constant Integer_64 := To_I64 (CI.Static_Hi.Int_Val);
                        begin
                           if Lo >= -128 and then Hi <= 127 then
                              return 8;
                           elsif Lo >= -32768 and then Hi <= 32767 then
                              return 16;
                           elsif Lo >= -2_147_483_648 and then Hi <= 2_147_483_647 then
                              return 32;
                           else
                              return 64;
                           end if;
                        end;
                     else
                        return 64;
                     end if;
                  end if;
               end;
            end if;
            return 32;
         end;
      elsif Is_Floating_Point (T) then
         if Node_Valid (RT) and then Has_Sem (RT)
           and then Get_Sem (S, RT).Digits_Val > 0
           and then Get_Sem (S, RT).Digits_Val <= 6
         then
            return 32;
         end if;
         return 64;
      elsif Is_Fixed_Point (T) then
         return 64;
      elsif Is_Enumeration (T) then
         declare
            Enum_FT : constant Node_Id := Full_Type_Decl (BT);
            Root_FT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (BT));
         begin
            if Node_Valid (Root_FT) and then Node_Valid (Get_Node (Root_FT).C2)
              and then Get_Node (Get_Node (Root_FT).C2).Def_Kind = A_Type_Definition
              and then Get_Node (Get_Node (Root_FT).C2).Type_Kind = An_Enumeration_Type_Definition
            then
               declare
                  Lits   : constant List_Slice := Get_Node (Get_Node (Root_FT).C2).L1;
                  Count  : constant Natural := List_Length (Lits);
                  Min_C  : Integer_64 := 0;
                  Max_C  : Integer_64 := 0;
                  First  : Boolean := True;
                  Has_Rp : Boolean := False;
               begin
                  for K in 1 .. Count loop
                     declare
                        LD      : constant Node_Id := First_Def_Name (List_Item (Lits, K));
                        Rep_V   : Integer_64 := 0;
                        Rep_Fnd : Boolean := False;
                        V       : Integer_64 := Integer_64 (K - 1);
                     begin
                        Has_Enum_Rep_Val (S, Enum_FT, K - 1, Rep_V, Rep_Fnd);
                        if Rep_Fnd then
                           V := Rep_V;
                           Has_Rp := True;
                        elsif Node_Valid (LD) and then Has_Sem (LD)
                          and then Get_Sem (S, LD).Has_Enum_Rep
                        then
                           V := Get_Sem (S, LD).Enum_Rep_Val;
                           Has_Rp := True;
                        end if;
                        if First then
                           Min_C := V;
                           Max_C := V;
                           First := False;
                        else
                           if V < Min_C then
                              Min_C := V;
                           end if;
                           if V > Max_C then
                              Max_C := V;
                           end if;
                        end if;
                     end;
                  end loop;
                  if Has_Rp or else Count > 256 then
                     declare
                        Bits : Integer_64 := 1;
                     begin
                        if Min_C >= 0 then
                           while Bits < 63 and then (Integer_64 (2) ** Natural (Bits)) <= Max_C loop
                              Bits := Bits + 1;
                           end loop;
                           return Bits;
                        else
                           while Bits < 63 loop
                              declare
                                 Half : constant Integer_64 := Integer_64 (2) ** Natural (Bits - 1);
                              begin
                                 exit when Min_C >= -Half and then Max_C < Half;
                              end;
                              Bits := Bits + 1;
                           end loop;
                           return Bits;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
         return 8;
      end if;
      return 0;
   end Default_Type_Size_Bits;

   function Predefined_Ops_Visible (S : Sem_Context; T : Node_Id) return Boolean is
      BT : Node_Id;
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if Is_Universal (S, T) then
         return True;
      end if;
      BT := Base_Type_Decl (T);
      if not Node_Valid (BT) then
         return True;
      end if;

      declare
         BR : constant Node_Rec := Get_Node (BT);
      begin
         if BR.Unit = S.Std.Std_Unit or else BR.Is_Predefined then
            return True;
         end if;

         if S.In_Generic_Decl or else S.In_Generic_Body then
            return True;
         end if;

         -- Check if type is in an enclosing scope, a used package, or a used type
         declare
            Owner : constant Node_Id := BR.Parent;
         begin
            for It_3 in 1 .. Natural (Scope_Vecs.Length (S.Scopes)) loop
               declare
                  Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, It_3);
               begin
                  if Sc.Owner_Node = Owner
                    or else (Node_Valid (Sc.Owner_Node)
                             and then (Get_Node (Sc.Owner_Node).Sem_Decl = Owner
                                       or else Get_Node (Sc.Owner_Node).Sem_Body = Owner))
                  then
                     return True;
                  end if;
                  for It_4 in 1 .. Natural (Node_Vecs.Length (Sc.Used_Pkgs)) loop
                     declare
                        UP : constant Node_Id := Node_Vecs.Element (Sc.Used_Pkgs, It_4);
                     begin
                        if Resolve_Owner (S, UP) = Owner or else UP = Owner then
                           return True;
                        end if;
                     end;
                  end loop;
                  for It_5 in 1 .. Natural (Node_Vecs.Length (Sc.Used_Types)) loop
                     declare
                        UT : constant Node_Id := Node_Vecs.Element (Sc.Used_Types, It_5);
                     begin
                        if Base_Type_Decl (UT) = BT or else Full_Type_Decl (UT) = Full_Type_Decl (BT) then
                           return True;
                        end if;
                     end;
                  end loop;
               end;
            end loop;

            -- RM 10.1.1(12): Ancestor library package declarations are directly visible
            -- in all descendant child units.
            if Node_Valid (Owner) and then Unit_Valid (Get_Node (Owner).Unit)
              and then Unit_Valid (S.Cur_Unit)
              and then Get_Node (Owner).Unit /= S.Cur_Unit
            then
               declare
                  C_Name : constant String := To_Lower (To_String (Get_Unit (S.Cur_Unit).Full_Name));
                  P_Name : constant String :=
                    To_Lower (To_String (Get_Unit (Get_Node (Owner).Unit).Full_Name));
               begin
                  if C_Name'Length > P_Name'Length + 1
                    and then C_Name (C_Name'First .. C_Name'First + P_Name'Length) = P_Name & "."
                  then
                     return True;
                  end if;
               end;
            end if;
         end;

         -- Anonymous / implicit types (e.g. from standard or task/protected)
         if BR.Is_Part_Of_Implicit then
            return True;
         end if;
      end;

      return False;
   end Predefined_Ops_Visible;

   -- =========================================================================
   -- Record Component & Member Lookup Helpers
   -- =========================================================================

   procedure Append_Comp_Decl
     (S     : Sem_Context;
      Item  : Node_Id;
      Comps : in out Comp_Vecs.Vector)
   is
      IR        : constant Node_Rec := Get_Node (Item);
      CT        : constant Node_Id  := Decl_Type (S, Item);
      Aliased_F : Boolean := IR.Is_Aliased;
   begin
      if not Aliased_F and then Node_Valid (IR.C1) then
         declare
            CDR : constant Node_Rec := Get_Node (IR.C1);
         begin
            Aliased_F := CDR.Is_Aliased
              or else CDR.Trait_Kind = An_Aliased_Trait;
         end;
      end if;
      for J in 1 .. List_Length (IR.L1) loop
         declare
            DN : constant Node_Id := List_Item (IR.L1, J);
         begin
            Comp_Vecs.Append (Comps, (Def_Name   => DN,
                Decl_Node  => Item,
                Name_Lower => Lower_Name (DN),
                Comp_Type  => CT,
                Is_Discrim => False,
                Is_Aliased => Aliased_F));
         end;
      end loop;
   end Append_Comp_Decl;

   procedure Collect_Record_Def_Comps
     (S                : Sem_Context;
      Rec_Def          : Node_Id;
      Include_Variants : Boolean;
      Comps            : in out Comp_Vecs.Vector)
   is
      procedure Collect_Items (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               Item : constant Node_Id := List_Item (Items, I);
            begin
               if Node_Valid (Item) then
                  declare
                     IR : constant Node_Rec := Get_Node (Item);
                  begin
                     if IR.Elem_Kind = A_Declaration
                       and then IR.Decl_Kind = A_Component_Declaration
                     then
                        Append_Comp_Decl (S, Item, Comps);
                     elsif Include_Variants
                       and then IR.Elem_Kind = A_Definition
                       and then IR.Def_Kind = A_Variant_Part
                     then
                        for V_Idx in 1 .. List_Length (IR.L1) loop
                           declare
                              V_Node : constant Node_Id := List_Item (IR.L1, V_Idx);
                           begin
                              if Node_Valid (V_Node) then
                                 Collect_Items (Get_Node (V_Node).L2);
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Collect_Items;
   begin
      if not Node_Valid (Rec_Def) then
         return;
      end if;
      declare
         RDR : constant Node_Rec := Get_Node (Rec_Def);
      begin
         if RDR.Elem_Kind = A_Definition and then RDR.Def_Kind = A_Record_Definition then
            Collect_Items (RDR.L1);
         end if;
      end;
   end Collect_Record_Def_Comps;

   function Parent_Type_Of_Derived (S : Sem_Context; Type_Decl : Node_Id) return Node_Id is
      FT : constant Node_Id := Full_Type_Decl (Type_Decl);
   begin
      if not Node_Valid (FT) then
         return Nil_Node_Id;
      end if;
      if Has_Sem (FT) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, FT);
         begin
            if Node_Valid (Info.Parent_Tagged) and then Info.Parent_Tagged /= FT then
               return Info.Parent_Tagged;
            end if;
         end;
      end if;

      declare
         TR : constant Node_Rec := Get_Node (FT);
      begin
         if Node_Valid (TR.C2) then
            declare
               VR : constant Node_Rec := Get_Node (TR.C2);
            begin
               if VR.Elem_Kind = A_Definition
                 and then VR.Def_Kind = A_Type_Definition
                 and then (VR.Type_Kind = A_Derived_Type_Definition or else VR.Type_Kind = A_Derived_Record_Extension_Definition)
                 and then Node_Valid (VR.C1)
               then
                  declare
                     PI : constant Node_Rec := Get_Node (VR.C1);
                  begin
                     if Node_Valid (PI.Sem_Type) then
                        return PI.Sem_Type;
                     elsif PI.Elem_Kind = A_Definition
                       and then PI.Def_Kind = A_Subtype_Indication
                     then
                        return Mark_To_Type_Direct (S, PI.C1);
                     elsif PI.Elem_Kind = An_Expression then
                        return Mark_To_Type_Direct (S, VR.C1);
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Parent_Type_Of_Derived;

   procedure Collect_Record_Components
     (S                : Sem_Context;
      Type_Decl        : Node_Id;
      Stop_At_Ancestor : Node_Id := Nil_Node_Id;
      Include_Variants : Boolean := True;
      Comps            : in out Comp_Vecs.Vector;
      Include_Discs    : Boolean := True;
      Visible_Only     : Boolean := False)
   is
      FT     : Node_Id := Full_Type_Decl (Type_Decl);
      Stop_F : Node_Id := Nil_Node_Id;

      function Next_Parent_View (Child_D, Raw_Par : Node_Id) return Node_Id is
         PB : constant Node_Id := Base_Type_Decl (Raw_Par);
      begin
         if not Node_Valid (PB) then
            return Nil_Node_Id;
         end if;
         if not Visible_Only then
            return Full_Type_Decl (PB);
         end if;
         if (Get_Node (PB).Decl_Kind = A_Private_Type_Declaration or else Get_Node (PB).Decl_Kind = A_Private_Extension_Declaration)
         then
            if Decl_Can_See_Private_Of (Child_D, PB) then
               return Full_Type_Decl (PB);
            elsif Can_See_Private_Part (S, Get_Node (PB).Parent) then
               -- RM 7.3.1(4): A derived/formal-derived type declared in the visible part
               -- of a public child unit gains visibility of inherited private components
               -- within the private part and body of that child (and its instances).
               declare
                  Child_U : Unit_Id := Get_Node (Child_D).Unit;
                  Par_U   : Unit_Id := Get_Node (PB).Unit;
               begin
                  if Get_Node (Child_D).Is_Part_Of_Instance
                    and then Node_Valid (Get_Node (Child_D).Sem_Inst_From)
                  then
                     Child_U := Get_Node (Get_Node (Child_D).Sem_Inst_From).Unit;
                  end if;
                  if Get_Node (PB).Is_Part_Of_Instance
                    and then Node_Valid (Get_Node (PB).Sem_Inst_From)
                  then
                     Par_U := Get_Node (Get_Node (PB).Sem_Inst_From).Unit;
                  end if;
                  if Unit_Valid (Child_U) and then Unit_Valid (Par_U) then
                     declare
                        C_Name : constant String := To_Lower (To_String (Get_Unit (Child_U).Full_Name));
                        P_Name : constant String := To_Lower (To_String (Get_Unit (Par_U).Full_Name));
                     begin
                        if C_Name'Length > P_Name'Length + 1
                          and then C_Name (C_Name'First .. C_Name'First + P_Name'Length) = P_Name & "."
                        then
                           return Full_Type_Decl (PB);
                        end if;
                     end;
                  end if;
               end;
               return PB;
            else
               return PB;
            end if;
         end if;
         return Full_Type_Decl (PB);
      end Next_Parent_View;

      function Declared_Parent_Type (D : Node_Id) return Node_Id is
         DR : constant Node_Rec := Get_Node (D);
      begin
         if Node_Valid (DR.C2) then
            declare
               VR : constant Node_Rec := Get_Node (DR.C2);
            begin
               if Node_Valid (VR.C1) then
                  declare
                     PI : constant Node_Rec := Get_Node (VR.C1);
                  begin
                     if Node_Valid (PI.Sem_Type) then
                        return PI.Sem_Type;
                     elsif PI.Elem_Kind = A_Definition
                       and then PI.Def_Kind = A_Subtype_Indication
                     then
                        return Mark_To_Type_Direct (S, PI.C1);
                     elsif PI.Elem_Kind = An_Expression then
                        return Mark_To_Type_Direct (S, VR.C1);
                     end if;
                  end;
               end if;
               if Node_Valid (VR.Sem_Type) then
                  return VR.Sem_Type;
               end if;
            end;
         end if;
         return Parent_Type_Of_Derived (S, D);
      end Declared_Parent_Type;
   begin
      if Visible_Only then
         FT := Base_Type_Decl (Type_Decl);
      end if;
      if Node_Valid (Stop_At_Ancestor) then
         Stop_F := Full_Type_Decl (Stop_At_Ancestor);
      end if;
      if not Node_Valid (FT) or else (Node_Valid (Stop_F) and then Full_Type_Decl (FT) = Stop_F) then
         return;
      end if;

      declare
         TR           : constant Node_Rec := Get_Node (FT);
         Has_Own_Disc : constant Boolean  :=
           Node_Valid (TR.C1)
           and then Get_Node (TR.C1).Elem_Kind = A_Definition
           and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part;
      begin
         if TR.Elem_Kind /= A_Declaration then
            return;
         end if;

         -- Discriminants (RM 4.3.1, 4.3.2: an extension type's own discriminants are
         -- required in both record aggregates and extension aggregates whose ancestor
         -- part is a proper ancestor Stop_F /= FT).
         if Include_Discs and then Has_Own_Disc then
            declare
               DP : constant Node_Rec := Get_Node (TR.C1);
            begin
               for I in 1 .. List_Length (DP.L1) loop
                  declare
                     Disc : constant Node_Id := List_Item (DP.L1, I);
                  begin
                     if Node_Valid (Disc) then
                        declare
                           DR : constant Node_Rec := Get_Node (Disc);
                           DT : constant Node_Id  := Decl_Type (S, Disc);
                        begin
                           for J in 1 .. List_Length (DR.L1) loop
                              declare
                                 DN : constant Node_Id := List_Item (DR.L1, J);
                              begin
                                 Comp_Vecs.Append (Comps, (Def_Name   => DN,
                                     Decl_Node  => Disc,
                                     Name_Lower => Lower_Name (DN),
                                     Comp_Type  => DT,
                                     Is_Discrim => True,
                                     Is_Aliased => False));
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               end loop;
            end;
         end if;

         -- RM 7.3(10): Opaque private type exposes only its own visible discriminants.
         if Visible_Only and then TR.Decl_Kind = A_Private_Type_Declaration then
            return;
         end if;

         -- RM 7.3(10): Opaque private extension exposes only components inherited from
         -- its visible parent view (NOT its private completion).
         if Visible_Only and then TR.Decl_Kind = A_Private_Extension_Declaration then
            declare
               Raw_P : constant Node_Id := Declared_Parent_Type (FT);
               Par_V : constant Node_Id := Next_Parent_View (FT, Raw_P);
            begin
               if Node_Valid (Par_V) and then Par_V /= FT then
                  Collect_Record_Components
                    (S, Par_V, Stop_At_Ancestor, Include_Variants, Comps,
                     Include_Discs => Include_Discs and then not Has_Own_Disc,
                     Visible_Only  => True);
               end if;
            end;
            return;
         end if;

         if not Node_Valid (TR.C2) then
            return;
         end if;

         declare
            VR : constant Node_Rec := Get_Node (TR.C2);
         begin
            if VR.Elem_Kind = A_Definition and then VR.Def_Kind = A_Type_Definition then
               case VR.Type_Kind is
                  when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                     Collect_Record_Def_Comps (S, VR.C1, Include_Variants, Comps);

                  when A_Derived_Record_Extension_Definition =>
                     declare
                        Raw_P : Node_Id := Nil_Node_Id;
                        Par_V : Node_Id := Nil_Node_Id;
                     begin
                        if Visible_Only then
                           Raw_P := Declared_Parent_Type (FT);
                        else
                           Raw_P := Parent_Type_Of_Derived (S, FT);
                        end if;
                        Par_V := Next_Parent_View (FT, Raw_P);
                        if Node_Valid (Par_V) and then Par_V /= FT
                          and then Full_Type_Decl (Par_V) /= FT
                        then
                           -- RM 3.7(18), 4.3.1(8): If this derived type declares its own
                           -- known discriminant part, the parent's discriminants are not
                           -- components of this type; otherwise it inherits them (even if
                           -- constrained by the parent subtype indication).
                           Collect_Record_Components
                             (S, Par_V, Stop_At_Ancestor, Include_Variants, Comps,
                              Include_Discs => Include_Discs and then not Has_Own_Disc,
                              Visible_Only  => Visible_Only);
                        end if;
                     end;
                     Collect_Record_Def_Comps (S, VR.C2, Include_Variants, Comps);

                  when A_Derived_Type_Definition =>
                     declare
                        Raw_P : Node_Id := Nil_Node_Id;
                        Par_V : Node_Id := Nil_Node_Id;
                     begin
                        if Visible_Only then
                           Raw_P := Declared_Parent_Type (FT);
                        else
                           Raw_P := Parent_Type_Of_Derived (S, FT);
                        end if;
                        Par_V := Next_Parent_View (FT, Raw_P);
                        if Node_Valid (Par_V) and then Par_V /= FT
                          and then Full_Type_Decl (Par_V) /= FT
                        then
                           Collect_Record_Components
                             (S, Par_V, Stop_At_Ancestor, Include_Variants, Comps,
                              Include_Discs => Include_Discs and then not Has_Own_Disc,
                              Visible_Only  => Visible_Only);
                        end if;
                     end;

                  when others =>
                     null;
               end case;
            elsif VR.Elem_Kind = A_Definition
              and then VR.Def_Kind = A_Formal_Type_Definition
              and then VR.Formal_Type_Kind = A_Formal_Derived_Type_Definition
            then
               -- RM 12.5.1(20): A formal derived type inherits components and
               -- discriminants from its ancestor type (respecting private-part visibility).
               declare
                  Raw_P : Node_Id := Nil_Node_Id;
                  Par_V : Node_Id := Nil_Node_Id;
               begin
                  if Visible_Only then
                     Raw_P := Declared_Parent_Type (FT);
                  elsif Node_Valid (VR.Sem_Type) then
                     Raw_P := VR.Sem_Type;
                  else
                     Raw_P := Parent_Type_Of_Derived (S, FT);
                  end if;
                  Par_V := Next_Parent_View (FT, Raw_P);
                  if Node_Valid (Par_V) and then Par_V /= FT
                    and then Full_Type_Decl (Par_V) /= FT
                  then
                     Collect_Record_Components
                       (S, Par_V, Stop_At_Ancestor, Include_Variants, Comps,
                        Include_Discs => Include_Discs and then not Has_Own_Disc,
                        Visible_Only  => Visible_Only);
                  end if;
               end;
            end if;
         end;
      end;
   end Collect_Record_Components;

   function Lookup_Member_In_Type
     (S        : Sem_Context;
      Type_Id  : Node_Id;
      Selector : Name_Id) return Node_Vecs.Vector
   is
      Result    : Node_Vecs.Vector;
      Spec_T    : constant Node_Id := Specific_Type_Of (Type_Id);
      Is_Opaque : constant Boolean := Is_Opaque_Private_In_View (S, Spec_T);
      FT        : Node_Id := Nil_Node_Id;
   begin
      if Is_Opaque then
         FT := Base_Type_Decl (Spec_T);
      else
         FT := Full_Type_Decl (Spec_T);
      end if;
      if not Node_Valid (FT) then
         return Result;
      end if;

      -- 1. Check scope symbol table attached to FT (records, tasks, protected types/objects)
      if not Is_Opaque then
         declare
            Inc_Priv : constant Boolean := Can_See_Private_Part (S, FT);
            Found    : constant Node_Vecs.Vector :=
              Lookup_Selected (S, FT, Selector, Include_Priv => Inc_Priv);
         begin
            if not Node_Vecs.Is_Empty (Found) then
               return Found;
            end if;
         end;
      end if;

      -- 2. For records (and derived record extensions / private extensions),
      -- scan ONLY visible components per RM 7.3(10) & AI-00157.
      if Is_Record (Full_Type_Decl (Spec_T))
        or else (Get_Node (FT).Decl_Kind = A_Private_Type_Declaration or else Get_Node (FT).Decl_Kind = A_Private_Extension_Declaration)
      then
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components
              (S, FT, Nil_Node_Id, True, Comps, Visible_Only => True);
            for It_6 in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               declare
                  C : constant Record_Comp := Comp_Vecs.Element (Comps, It_6);
               begin
                  if C.Name_Lower = Selector then
                     Node_Vecs.Append (Result, C.Def_Name);
                     return Result;
                  end if;
               end;
            end loop;
         end;
      end if;

      -- 3. For task / protected types/single objects, check AST visible items directly
      declare
         TR : constant Node_Rec := Get_Node (FT);
      begin
         if TR.Elem_Kind = A_Declaration
           and then (TR.Decl_Kind = A_Task_Type_Declaration or else TR.Decl_Kind = A_Single_Task_Declaration or else TR.Decl_Kind = A_Protected_Type_Declaration or else TR.Decl_Kind = A_Single_Protected_Declaration)
           and then Node_Valid (TR.C2)
         then
            declare
               Def_Rec : constant Node_Rec := Get_Node (TR.C2);
            begin
               for I in 1 .. List_Length (Def_Rec.L1) loop
                  declare
                     Item : constant Node_Id := List_Item (Def_Rec.L1, I);
                  begin
                     if Node_Valid (Item) and then Get_Node (Item).Elem_Kind = A_Declaration then
                        for J in 1 .. List_Length (Get_Node (Item).L1) loop
                           declare
                              DN : constant Node_Id := List_Item (Get_Node (Item).L1, J);
                           begin
                              if Lower_Name (DN) = Selector then
                                 Node_Vecs.Append (Result, DN);
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end loop;
            end;
         end if;
      end;

      return Result;
   end Lookup_Member_In_Type;

   -- =========================================================================
   -- Variable, Aliased, and Accessibility Helpers (RM 3.3, 3.10.2)
   -- =========================================================================

   function In_Protected_Function (S : Sem_Context) return Boolean is
   begin
      if not Subp_Ctx_Vecs.Is_Empty (S.Subp_Stack) then
         return Subp_Ctx_Vecs.Last_Element (S.Subp_Stack).Is_Prot_Func;
      end if;
      return False;
   end In_Protected_Function;

   -- RM 8.6(17): If Decl denotes an enclosing record/task/protected type (or its
   -- incomplete/private partial view) currently being defined, return the active
   -- enclosing type declaration (its current instance).
   function Enclosing_Current_Instance_Type
     (S    : Sem_Context;
      Decl : Node_Id) return Node_Id
   is
      D_Name : Name_Id := Nil_Name_Id;
   begin
      if not Node_Valid (Decl) or else not Is_Type_Decl_Node (Decl) then
         return Nil_Node_Id;
      end if;
      if Node_Valid (First_Def_Name (Decl)) then
         D_Name := Lower_Name (First_Def_Name (Decl));
      end if;
      for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
         declare
            Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
         begin
            if (Sc.Kind = SK_Record or else Sc.Kind = SK_Task or else Sc.Kind = SK_Protected)
              and then Node_Valid (Sc.Owner_Node)
            then
               if Sc.Owner_Node = Decl then
                  return Sc.Owner_Node;
               elsif (Get_Node (Decl).Decl_Kind = An_Incomplete_Type_Declaration or else Get_Node (Decl).Decl_Kind = A_Private_Type_Declaration or else Get_Node (Decl).Decl_Kind = A_Private_Extension_Declaration)
                 and then D_Name /= Nil_Name_Id
                 and then Node_Valid (First_Def_Name (Sc.Owner_Node))
                 and then Lower_Name (First_Def_Name (Sc.Owner_Node)) = D_Name
               then
                  return Sc.Owner_Node;
               end if;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Enclosing_Current_Instance_Type;

   function Is_Variable_Expr
     (S                   : Sem_Context;
      Expr                : Node_Id;
      Allow_Top_View_Conv : Boolean := False) return Boolean
   is
   begin
      if not Node_Valid (Expr) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind /= An_Expression then
            return False;
         end if;

         case R.Expr_Kind is
            when An_Identifier =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if not Node_Valid (Decl) then
                     return False;
                  end if;
                  declare
                     DR : constant Node_Rec := Get_Node (Decl);
                  begin
                     case DR.Decl_Kind is
                        when A_Variable_Declaration =>
                           return not DR.Is_Constant;
                        when A_Parameter_Specification =>
                           return (DR.Mode_Kind = An_Out_Mode or else DR.Mode_Kind = An_In_Out_Mode);
                        when A_Formal_Object_Declaration =>
                           return DR.Mode_Kind = An_In_Out_Mode;
                        when An_Object_Renaming_Declaration =>
                           if DR.Is_Constant then
                              return False;
                           end if;
                           if Node_Valid (DR.C2) then
                              return Is_Variable_Expr (S, DR.C2);
                           end if;
                           return True;
                        when A_Component_Declaration =>
                           -- Direct reference to protected component inside protected body
                           return not In_Protected_Function (S);
                        when others =>
                           -- RM 8.6(17), 3.3(13): Current instance of a limited type is a variable
                           declare
                              Cur_T : constant Node_Id :=
                                Enclosing_Current_Instance_Type (S, Decl);
                           begin
                              if Node_Valid (Cur_T) and then Is_Limited (Cur_T) then
                                 return not In_Protected_Function (S);
                              end if;
                           end;
                           return False;
                     end case;
                  end;
               end;

            when An_Explicit_Dereference =>
               if Node_Valid (R.C1) then
                  declare
                     PT : constant Node_Id := Get_Node (R.C1).Sem_Type;
                  begin
                     return Is_Access_To_Object (PT) and then not Is_Access_Constant (PT);
                  end;
               end if;
               return False;

            when A_Selected_Component =>
               declare
                  Sel_Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Sel_Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Sel_Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if not Node_Valid (Sel_Decl) then
                     return False;
                  end if;
                  declare
                     DR : constant Node_Rec := Get_Node (Sel_Decl);
                  begin
                     if DR.Decl_Kind = A_Component_Declaration then
                        if Node_Valid (R.C1) then
                           declare
                              PT : constant Node_Id := Get_Node (R.C1).Sem_Type;
                           begin
                              if Is_Access_To_Object (PT) then
                                 return not Is_Access_Constant (PT);
                              end if;
                           end;
                        end if;
                        return Is_Variable_Expr (S, R.C1);
                     elsif DR.Decl_Kind = A_Discriminant_Specification then
                        return False;
                     elsif DR.Decl_Kind = A_Variable_Declaration then
                        return not DR.Is_Constant;
                     elsif DR.Decl_Kind = A_Parameter_Specification then
                        return (DR.Mode_Kind = An_Out_Mode or else DR.Mode_Kind = An_In_Out_Mode);
                     elsif DR.Decl_Kind = An_Object_Renaming_Declaration then
                        return not DR.Is_Constant;
                     end if;
                  end;
               end;
               return False;

            when An_Indexed_Component | A_Slice =>
               if Node_Valid (R.C1) then
                  declare
                     PT : constant Node_Id := Get_Node (R.C1).Sem_Type;
                  begin
                     if Is_Access_To_Object (PT) then
                        return not Is_Access_Constant (PT);
                     end if;
                  end;
               end if;
               return Is_Variable_Expr (S, R.C1);

            when A_Type_Conversion =>
               -- RM 4.6(5), 5.2(5): view conversion of a variable is a variable ONLY
               -- for tagged conversions or top-level out/in-out call actuals.
               if Node_Valid (R.C2)
                 and then (Allow_Top_View_Conv
                           or else (Is_Tagged (R.Sem_Type)
                                    and then Is_Tagged (Get_Node (R.C2).Sem_Type)))
               then
                  return Is_Variable_Expr (S, R.C2, Allow_Top_View_Conv => False);
               end if;
               return False;

            when others =>
               return False;
         end case;
      end;
   end Is_Variable_Expr;

   function Is_Aliased_Object (S : Sem_Context; Expr : Node_Id) return Boolean is
   begin
      if not Node_Valid (Expr) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind /= An_Expression then
            return False;
         end if;

         case R.Expr_Kind is
            when An_Explicit_Dereference =>
               -- RM 3.10(9): dereference of an access-to-object is always aliased
               return True;

            when An_Identifier =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if not Node_Valid (Decl) then
                     return False;
                  end if;
                  declare
                     DR : constant Node_Rec := Get_Node (Decl);
                  begin
                     if DR.Is_Aliased or else DR.Trait_Kind = An_Aliased_Trait then
                        return True;
                     end if;
                     -- RM 3.10(9): formal parameter or generic formal object of a tagged
                     -- type is implicitly aliased.
                     if (DR.Decl_Kind = A_Parameter_Specification or else DR.Decl_Kind = A_Formal_Object_Declaration)
                       and then Is_Tagged (Decl_Type (S, Decl))
                     then
                        return True;
                     end if;
                     -- RM 3.10(9), 8.6(17): current instance of a limited type is aliased
                     declare
                        Cur_T : constant Node_Id :=
                          Enclosing_Current_Instance_Type (S, Decl);
                     begin
                        if Node_Valid (Cur_T) and then Is_Limited (Cur_T) then
                           return True;
                        end if;
                     end;
                     if DR.Decl_Kind = An_Object_Renaming_Declaration and then Node_Valid (DR.C2) then
                        return Is_Aliased_Object (S, DR.C2);
                     end if;
                     if DR.Decl_Kind = A_Component_Declaration and then Node_Valid (DR.C1) then
                        declare
                           CDR : constant Node_Rec := Get_Node (DR.C1);
                        begin
                           return CDR.Is_Aliased or else CDR.Trait_Kind = An_Aliased_Trait;
                        end;
                     end if;
                  end;
               end;
               return False;

            when A_Selected_Component =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if not Node_Valid (Decl) then
                     return False;
                  end if;
                  declare
                     DR : constant Node_Rec := Get_Node (Decl);
                  begin
                     if DR.Is_Aliased or else DR.Trait_Kind = An_Aliased_Trait then
                        return True;
                     end if;
                     if DR.Decl_Kind = A_Component_Declaration and then Node_Valid (DR.C1) then
                        declare
                           CDR : constant Node_Rec := Get_Node (DR.C1);
                        begin
                           return CDR.Is_Aliased or else CDR.Trait_Kind = An_Aliased_Trait;
                        end;
                     end if;
                     if (DR.Decl_Kind = A_Parameter_Specification or else DR.Decl_Kind = A_Formal_Object_Declaration)
                       and then Is_Tagged (Decl_Type (S, Decl))
                     then
                        return True;
                     end if;
                     if DR.Decl_Kind = An_Object_Renaming_Declaration and then Node_Valid (DR.C2) then
                        return Is_Aliased_Object (S, DR.C2);
                     end if;
                  end;
               end;
               return False;

            when An_Indexed_Component =>
               if Node_Valid (R.C1) then
                  declare
                     PT : Node_Id := Get_Node (R.C1).Sem_Type;
                  begin
                     if Is_Access_To_Object (PT) then
                        PT := Designated_Type (PT);
                     end if;
                     declare
                        Arr_Def : constant Node_Id := Find_Array_Def (PT);
                     begin
                        if Node_Valid (Arr_Def) and then Node_Valid (Get_Node (Arr_Def).C1) then
                           declare
                              CDR : constant Node_Rec := Get_Node (Get_Node (Arr_Def).C1);
                           begin
                              return CDR.Is_Aliased
                                or else CDR.Trait_Kind = An_Aliased_Trait;
                           end;
                        end if;
                     end;
                  end;
               end if;
               return False;

            when A_Slice =>
               -- RM 3.10(9): slices are never aliased in Ada 95
               return False;

            when A_Type_Conversion =>
               -- RM 3.10(9), 4.6(5): only tagged view conversions are aliased
               if Node_Valid (R.C2)
                 and then Is_Tagged (R.Sem_Type)
                 and then Is_Tagged (Get_Node (R.C2).Sem_Type)
               then
                  return Is_Aliased_Object (S, R.C2);
               end if;
               return False;

            when others =>
               return False;
         end case;
      end;
   end Is_Aliased_Object;

   function Expr_Accessibility_Level (S : Sem_Context; Expr : Node_Id) return Natural is
   begin
      if not Node_Valid (Expr) then
         return S.Cur_Acc_Level;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind /= An_Expression then
            return Accessibility_Level (Expr);
         end if;

         case R.Expr_Kind is
            when An_Explicit_Dereference =>
               if Node_Valid (R.C1) and then Node_Valid (Get_Node (R.C1).Sem_Type) then
                  return Accessibility_Level (Get_Node (R.C1).Sem_Type);
               end if;
               return 0;

            when An_Identifier =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if Node_Valid (Decl) then
                     return Accessibility_Level (Decl);
                  end if;
               end;

            when A_Selected_Component =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if Node_Valid (Decl)
                    and then Get_Node (Decl).Decl_Kind = A_Component_Declaration
                  then
                     if Node_Valid (R.C1) then
                        declare
                           PT : constant Node_Id := Get_Node (R.C1).Sem_Type;
                        begin
                           if Is_Access_To_Object (PT) then
                              return Accessibility_Level (PT);
                           end if;
                        end;
                        return Expr_Accessibility_Level (S, R.C1);
                     end if;
                  elsif Node_Valid (Decl) then
                     return Accessibility_Level (Decl);
                  end if;
               end;

            when An_Indexed_Component | A_Slice =>
               if Node_Valid (R.C1) then
                  declare
                     PT : constant Node_Id := Get_Node (R.C1).Sem_Type;
                  begin
                     if Is_Access_To_Object (PT) then
                        return Accessibility_Level (PT);
                     end if;
                  end;
                  return Expr_Accessibility_Level (S, R.C1);
               end if;

            when A_Type_Conversion =>
               return Expr_Accessibility_Level (S, R.C2);

            when others =>
               null;
         end case;
      end;
      return S.Cur_Acc_Level;
   end Expr_Accessibility_Level;

   -- =========================================================================
   -- Read-Only Speculative Lookups (Safe for Pass 1)
   -- =========================================================================

   -- Check whether Decl was declared inside any generic unit/body (including an
   -- enclosing generic parent) or any active generic template being instantiated.
   function Is_Declared_In_Generic_Template
     (S    : Sem_Context;
      Decl : Node_Id) return Boolean
   is
      Cur_P : Node_Id := Decl;
   begin
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur_P);
         declare
            CPR : constant Node_Rec := Get_Node (Cur_P);
         begin
            if CPR.Elem_Kind = A_Declaration
              and then (CPR.Decl_Kind in A_Generic_Declaration
                        or else (Node_Valid (CPR.Sem_Decl)
                                 and then Get_Node (CPR.Sem_Decl).Decl_Kind in
                                   A_Generic_Declaration))
            then
               return True;
            end if;
         end;
         for It_7 in 1 .. Natural (Scope_Vecs.Length (S.Scopes)) loop
            declare
               Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, It_7);
            begin
               if Node_Valid (Sc.Owner_Node) then
                  declare
                     ORec : constant Node_Rec := Get_Node (Sc.Owner_Node);
                     Tmpl : Node_Id := Nil_Node_Id;
                  begin
                     if ORec.Is_Part_Of_Instance and then Node_Valid (ORec.Sem_Inst_From) then
                        Tmpl := ORec.Sem_Inst_From;
                     elsif (ORec.Decl_Kind = A_Package_Instantiation or else ORec.Decl_Kind = A_Procedure_Instantiation or else ORec.Decl_Kind = A_Function_Instantiation)
                       and then Node_Valid (ORec.Sem_Extra)
                     then
                        Tmpl := Get_Node (ORec.Sem_Extra).Sem_Inst_From;
                     end if;
                     if Node_Valid (Tmpl)
                       and then (Cur_P = Tmpl
                                 or else Cur_P = Get_Node (Tmpl).Sem_Body
                                 or else Cur_P = Get_Node (Tmpl).Sem_Decl)
                     then
                        return True;
                     end if;
                  end;
               end if;
            end;
         end loop;
         Cur_P := Get_Node (Cur_P).Parent;
      end loop;
      return False;
   end Is_Declared_In_Generic_Template;

   -- RM 4.1.3(9),(13), RM 8.6(17): Resolve all candidate package or enclosing
   -- declarative-region scope owners denoted by Prefix (handling overloaded
   -- enclosing subprograms/operators, current-instance task/protected types,
   -- and nested expanded prefixes such as Op_Pkg."*").
   function Try_Resolve_Scope_Prefixes
     (S      : Sem_Context;
      Prefix : Node_Id) return Node_Vecs.Vector
   is
      Result : Node_Vecs.Vector;

      procedure Append_Unique (N : Node_Id) is
      begin
         if not Node_Valid (N) then
            return;
         end if;
         for It_8 in 1 .. Natural (Node_Vecs.Length (Result)) loop
            declare
               Existing : constant Node_Id := Node_Vecs.Element (Result, It_8);
            begin
               if Existing = N then
                  return;
               end if;
            end;
         end loop;
         Node_Vecs.Append (Result, N);
      end Append_Unique;

      function Def_Lower_Name (Decl : Node_Id) return Name_Id is
         DN : constant Node_Id := First_Def_Name (Decl);
      begin
         if not Node_Valid (DN) then
            return Nil_Name_Id;
         end if;
         if Get_Node (DN).Def_Name_Kind = A_Defining_Expanded_Name
           and then Node_Valid (Get_Node (DN).C2)
         then
            return Lower_Name (Get_Node (DN).C2);
         end if;
         return Lower_Name (DN);
      end Def_Lower_Name;

      function Scope_Matches_Decl (Sc_Owner : Node_Id; D : Node_Id) return Boolean is
         Spec : Node_Id := Sc_Owner;
      begin
         if not Node_Valid (Sc_Owner) or else not Node_Valid (D) then
            return False;
         end if;
         if Sc_Owner = D then
            return True;
         end if;
         declare
            SR : constant Node_Rec := Get_Node (Sc_Owner);
            DR : constant Node_Rec := Get_Node (D);
         begin
            if (SR.Elem_Kind = A_Declaration or else SR.Elem_Kind = A_Statement) then
               if SR.Sem_Decl = D or else SR.Sem_Body = D then
                  return True;
               end if;
               if Node_Valid (SR.Sem_Decl)
                 and then (Get_Node (SR.Sem_Decl).Sem_Decl = D
                           or else Get_Node (SR.Sem_Decl).Sem_Body = D)
               then
                  return True;
               end if;
               if SR.Elem_Kind = A_Declaration
                 and then SR.Decl_Kind = A_Package_Body_Declaration
                 and then Node_Valid (SR.Sem_Decl)
               then
                  Spec := SR.Sem_Decl;
               end if;
            end if;
            if DR.Elem_Kind = A_Declaration then
               if DR.Sem_Decl = Sc_Owner or else DR.Sem_Body = Sc_Owner then
                  return True;
               end if;
               if Node_Valid (DR.Sem_Body)
                 and then Get_Node (DR.Sem_Body).Sem_Body = Sc_Owner
               then
                  return True;
               end if;
            end if;

            -- RM 4.1.3(13), RM 8.3(10): A standalone subprogram/operator body
            -- overriding an implicit/inherited homograph in the same declarative
            -- region matches that implicit/inherited entry when looking up the
            -- enclosing region's prefix (e.g., "+".X inside overriding "+").
            if SR.Elem_Kind = A_Declaration
              and then DR.Elem_Kind = A_Declaration
              and then (SR.Decl_Kind = A_Procedure_Body_Declaration or else SR.Decl_Kind = A_Function_Body_Declaration)
              and then not Node_Valid (SR.Sem_Decl)
              and then (DR.Is_Part_Of_Implicit
                        or else DR.Is_Part_Of_Inherited
                        or else DR.Decl_Origin /= An_Explicit_Declaration)
              and then ((SR.Decl_Kind = A_Function_Body_Declaration
                         and then DR.Decl_Kind = A_Function_Declaration)
                        or else (SR.Decl_Kind = A_Procedure_Body_Declaration
                                 and then DR.Decl_Kind = A_Procedure_Declaration))
              and then Same_Decl_Region (SR.Parent, DR.Parent)
              and then Def_Lower_Name (Sc_Owner) /= Nil_Name_Id
              and then Def_Lower_Name (Sc_Owner) = Def_Lower_Name (D)
              and then Profiles_Conform (S, D, Sc_Owner, Conf_Type)
            then
               return True;
            end if;
         end;

         -- Current-instance match during generic instantiation (RM 8.6(17))
         declare
            Cur : Node_Id := Spec;
         begin
            for Step in 1 .. 8 loop
               exit when not Node_Valid (Cur);
               declare
                  Orig : constant Node_Id := Get_Node (Cur).Sem_Inst_From;
               begin
                  exit when not Node_Valid (Orig) or else Orig = Cur;
                  if Orig = D
                    or else (Node_Valid (Get_Node (Orig).Sem_Decl)
                             and then Get_Node (Orig).Sem_Decl = D)
                  then
                     return True;
                  end if;
                  Cur := Orig;
               end;
            end loop;
         end;

         return False;
      end Scope_Matches_Decl;

      procedure Match_Decl_As_Scope (Def : Node_Id) is
         D : Node_Id := Decl_Of_Def_Name (Def);
      begin
         if not Node_Valid (D) then
            return;
         end if;

         -- RM 8.6(17): Current-instance implicit constant inside a task/protected
         -- type body denotes the enclosing task/protected unit as a scope prefix.
         if Get_Node (D).Decl_Kind = A_Constant_Declaration
           and then Get_Node (D).Is_Part_Of_Implicit
           and then Node_Valid (Get_Node (D).Sem_Decl)
           and then (Get_Node (Get_Node (D).Sem_Decl).Decl_Kind = A_Task_Type_Declaration or else Get_Node (Get_Node (D).Sem_Decl).Decl_Kind = A_Protected_Type_Declaration)
         then
            D := Get_Node (D).Sem_Decl;
         end if;

         if Is_Package_Decl (D) then
            Append_Unique (Resolve_Owner (S, D));
         elsif Get_Node (D).Elem_Kind = A_Statement
           and then (Get_Node (D).Stmt_Kind = A_Block_Statement or else Get_Node (D).Stmt_Kind = A_Loop_Statement or else Get_Node (D).Stmt_Kind = A_While_Loop_Statement or else Get_Node (D).Stmt_Kind = A_For_Loop_Statement)
         then
            -- RM 4.1.3(13): Expanded name selecting an enclosing named block or loop
            -- (e.g. T.BLK.B or C83033A.B1.RED).
            for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
               if Scope_Vecs.Element (S.Scopes, I).Owner_Node = D then
                  Append_Unique (D);
                  exit;
               end if;
            end loop;
         elsif (Get_Node (D).Decl_Kind = A_Procedure_Declaration or else Get_Node (D).Decl_Kind = A_Function_Declaration or else Get_Node (D).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (D).Decl_Kind = A_Function_Body_Declaration or else Get_Node (D).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (D).Decl_Kind = A_Function_Body_Stub or else Get_Node (D).Decl_Kind = A_Package_Body_Stub or else Get_Node (D).Decl_Kind = A_Generic_Package_Declaration or else Get_Node (D).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (D).Decl_Kind = A_Generic_Function_Declaration or else Get_Node (D).Decl_Kind = A_Task_Type_Declaration or else Get_Node (D).Decl_Kind = A_Single_Task_Declaration or else Get_Node (D).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (D).Decl_Kind = A_Single_Protected_Declaration or else Get_Node (D).Decl_Kind = A_Task_Body_Declaration or else Get_Node (D).Decl_Kind = A_Protected_Body_Declaration or else Get_Node (D).Decl_Kind = A_Task_Body_Stub or else Get_Node (D).Decl_Kind = A_Protected_Body_Stub or else Get_Node (D).Decl_Kind = An_Entry_Declaration or else Get_Node (D).Decl_Kind = An_Entry_Body_Declaration)
         then
            -- Enclosing declarative region expanded name (RM 4.1.3(9),(13))
            for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
               declare
                  Sc_Own : constant Node_Id := Scope_Vecs.Element (S.Scopes, I).Owner_Node;
               begin
                  if Scope_Matches_Decl (Sc_Own, D) then
                     if Get_Node (Sc_Own).Elem_Kind = A_Declaration
                       and then Get_Node (Sc_Own).Decl_Kind = A_Package_Body_Declaration
                       and then Node_Valid (Get_Node (Sc_Own).Sem_Decl)
                     then
                        Append_Unique (Get_Node (Sc_Own).Sem_Decl);
                     else
                        Append_Unique (Sc_Own);
                        -- For generic subprogram bodies, also include the generic spec
                        -- (Owner_Node of SK_Generic holding the generic formals, RM 4.1.3(13)),
                        -- but NOT inside an instantiation where Sc_Own already holds the
                        -- instantiated formal aliases.
                        if (Get_Node (D).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (D).Decl_Kind = A_Generic_Function_Declaration)
                          and then not Get_Node (Sc_Own).Is_Part_Of_Instance
                          and then (Get_Node (Sc_Own).Decl_Kind /= A_Procedure_Instantiation and then Get_Node (Sc_Own).Decl_Kind /= A_Function_Instantiation)
                        then
                           Append_Unique (D);
                        end if;
                     end if;
                  end if;
               end;
            end loop;
         end if;
      end Match_Decl_As_Scope;
   begin
      if not Node_Valid (Prefix) then
         return Result;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Prefix);
      begin
         if R.Elem_Kind /= An_Expression then
            return Result;
         end if;

         case R.Expr_Kind is
            when An_Identifier | An_Operator_Symbol =>
               -- RM 12.3(11): Inside a generic instance, a free package prefix that
               -- resolved in the generic template to a package declared outside the
               -- generic template retains that static binding (not hijacked by a
               -- same-named local package at the instantiation site, e.g. cc3007a).
               if R.Expr_Kind = An_Identifier
                 and then R.Is_Part_Of_Instance
                 and then Node_Valid (R.Sem_Inst_From)
               then
                  declare
                     Orig_R : constant Node_Rec := Get_Node (R.Sem_Inst_From);
                     Orig_D : constant Node_Id  := Orig_R.Sem_Decl;
                  begin
                     if Node_Valid (Orig_D)
                       and then Get_Node (Orig_D).Elem_Kind = A_Declaration
                       and then (Get_Node (Orig_D).Decl_Kind = A_Package_Declaration or else Get_Node (Orig_D).Decl_Kind = A_Package_Renaming_Declaration or else Get_Node (Orig_D).Decl_Kind = A_Package_Instantiation)
                       and then not Is_Declared_In_Generic_Template (S, Orig_D)
                     then
                        Append_Unique (Resolve_Owner (S, Orig_D));
                        return Result;
                     end if;
                  end;
               end if;
               declare
                  LName : constant Name_Id := Lower_Name (Prefix);
                  Found : constant Node_Vecs.Vector :=
                    Lookup_Direct
                      (S, LName, Allow_Ops => (R.Expr_Kind = An_Operator_Symbol));
               begin
                  for It_9 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                     declare
                        Def : constant Node_Id := Node_Vecs.Element (Found, It_9);
                     begin
                        Match_Decl_As_Scope (Def);
                     end;
                  end loop;
               end;

               -- Enclosing named block / loop statement expanded name
               if R.Expr_Kind = An_Identifier then
                  for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                     declare
                        Sc_Own : constant Node_Id := Scope_Vecs.Element (S.Scopes, I).Owner_Node;
                     begin
                        if Node_Valid (Sc_Own) then
                           declare
                              ORec : constant Node_Rec := Get_Node (Sc_Own);
                           begin
                              if ORec.Elem_Kind = A_Statement
                                and then (ORec.Stmt_Kind = A_Block_Statement or else ORec.Stmt_Kind = A_Loop_Statement or else ORec.Stmt_Kind = A_While_Loop_Statement or else ORec.Stmt_Kind = A_For_Loop_Statement)
                                and then Node_Valid (ORec.C1)
                                and then Lower_Name (ORec.C1) = Lower_Name (Prefix)
                              then
                                 Append_Unique (Sc_Own);
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end if;

            when A_Selected_Component =>
               declare
                  Par_Scopes : constant Node_Vecs.Vector :=
                    Try_Resolve_Scope_Prefixes (S, R.C1);
               begin
                  if Node_Valid (R.C2) then
                     for It_10 in 1 .. Natural (Node_Vecs.Length (Par_Scopes)) loop
                        declare
                           Par_Scope : constant Node_Id := Node_Vecs.Element (Par_Scopes, It_10);
                        begin
                           declare
                              Found : constant Node_Vecs.Vector :=
                                Lookup_Selected
                                  (S, Par_Scope, Lower_Name (R.C2),
                                   Include_Priv => Can_See_Private_Part (S, Par_Scope));
                           begin
                              for It_11 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                                 declare
                                    Def : constant Node_Id := Node_Vecs.Element (Found, It_11);
                                 begin
                                    Match_Decl_As_Scope (Def);
                                 end;
                              end loop;
                           end;
                        end;
                     end loop;
                  end if;
               end;

            when others =>
               null;
         end case;
      end;

      return Result;
   end Try_Resolve_Scope_Prefixes;

   function Try_Resolve_Scope_Prefix
     (S      : Sem_Context;
      Prefix : Node_Id) return Node_Id
   is
      Scopes : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, Prefix);
   begin
      if not Node_Vecs.Is_Empty (Scopes) then
         return Node_Vecs.First_Element (Scopes);
      end if;
      return Nil_Node_Id;
   end Try_Resolve_Scope_Prefix;

   type Subtype_Mark_Status is
     (SM_Ok,
      SM_Not_Type,
      SM_Bad_Prefix,
      SM_Bad_Selector,
      SM_Bad_Base_Attr,
      SM_Bad_Class_Attr,
      SM_Bad_Attr,
      SM_Expected_Mark);

   -- Unified subtype mark resolution shared by Try_Lookup_Subtype_Mark (Commit => False)
   -- and Resolve_Subtype_Mark (Commit => True).
   procedure Resolve_Subtype_Mark_Impl
     (S        : Sem_Context;
      Mark     : Node_Id;
      Commit   : Boolean;
      Res_T    : out Node_Id;
      Err_Node : out Node_Id;
      Err_Kind : out Subtype_Mark_Status;
      Need_CW  : out Boolean)
   is
   begin
      Res_T    := Nil_Node_Id;
      Err_Node := Mark;
      Err_Kind := SM_Ok;
      Need_CW  := False;

      if not Node_Valid (Mark) then
         return;
      end if;

      declare
         R : Node_Rec := Get_Node (Mark);
      begin
         if R.Elem_Kind /= An_Expression then
            return;
         end if;

         case R.Expr_Kind is
            when An_Identifier =>
               -- RM 12.3(11): Inside a generic instantiation, a free type name resolved
               -- in the template to a type declared outside the generic's own unit retains
               -- that lexical binding (is not hijacked by a homograph at the instantiation site).
               if R.Is_Part_Of_Instance and then Node_Valid (R.Sem_Inst_From) then
                  declare
                     Tmpl : constant Node_Rec := Get_Node (R.Sem_Inst_From);
                     TT   : Node_Id  := Nil_Node_Id;
                  begin
                     if Node_Valid (Tmpl.Sem_Decl) and then Is_Type_Decl_Node (Tmpl.Sem_Decl) then
                        TT := Tmpl.Sem_Decl;
                     end if;
                     if Node_Valid (TT)
                       and then Get_Node (TT).Decl_Kind /= A_Formal_Type_Declaration
                       and then not Get_Node (TT).Is_Part_Of_Instance
                       and then Unit_Valid (Get_Node (TT).Unit)
                       and then Unit_Valid (Tmpl.Unit)
                       and then Get_Node (TT).Unit /= Tmpl.Unit
                       and then Get_Node (TT).Unit /= Get_Unit (Tmpl.Unit).Corresp_Decl
                       and then (not Node_Valid (Get_Unit (Get_Node (TT).Unit).Unit_Decl)
                                 or else Get_Node (Get_Unit (Get_Node (TT).Unit).Unit_Decl).Decl_Kind
                                   /= A_Generic_Package_Declaration)
                     then
                        if Commit then
                           Set_Name_Sem (Mark, First_Def_Name (TT), TT, TT);
                        end if;
                        Res_T := TT;
                        return;
                     end if;
                  end;
               end if;
               declare
                  Found : constant Node_Vecs.Vector :=
                    Lookup_Direct (S, Lower_Name (Mark), Allow_Ops => False);
               begin
                  for It_12 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                     declare
                        Def : constant Node_Id := Node_Vecs.Element (Found, It_12);
                     begin
                        declare
                           D : constant Node_Id := Decl_Of_Def_Name (Def);
                        begin
                           if Is_Type_Decl_Node (D) then
                              if Commit then
                                 Set_Name_Sem (Mark, Def, D, D);
                              end if;
                              Res_T := D;
                              return;
                           end if;
                        end;
                     end;
                  end loop;
               end;
               Err_Kind := SM_Not_Type;

            when A_Selected_Component =>
               declare
                  Owners : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, R.C1);
               begin
                  if Node_Vecs.Is_Empty (Owners) then
                     Err_Node := R.C1;
                     Err_Kind := SM_Bad_Prefix;
                     return;
                  end if;
                  if Node_Valid (R.C2) then
                     for It_13 in 1 .. Natural (Node_Vecs.Length (Owners)) loop
                        declare
                           Owner : constant Node_Id := Node_Vecs.Element (Owners, It_13);
                        begin
                           declare
                              Found : constant Node_Vecs.Vector :=
                                Lookup_Selected
                                  (S, Owner, Lower_Name (R.C2),
                                   Include_Priv => Can_See_Private_Part (S, Owner));
                           begin
                              for It_14 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                                 declare
                                    Def : constant Node_Id := Node_Vecs.Element (Found, It_14);
                                 begin
                                    declare
                                       D : constant Node_Id := Decl_Of_Def_Name (Def);
                                    begin
                                       if Is_Type_Decl_Node (D) then
                                          if Commit then
                                             Set_Name_Sem (R.C1, First_Def_Name (Owner), Owner);
                                             Set_Name_Sem (Mark, Def, D, D);
                                          end if;
                                          Res_T := D;
                                          return;
                                       end if;
                                    end;
                                 end;
                              end loop;
                           end;
                        end;
                     end loop;
                  end if;
                  Err_Node := R.C2;
                  Err_Kind := SM_Bad_Selector;
               end;

            when An_Attribute_Reference =>
               if R.Attr_Kind = A_Base_Attribute then
                  declare
                     T     : Node_Id;
                     E_N   : Node_Id;
                     E_K   : Subtype_Mark_Status;
                     Ign_W : Boolean;
                  begin
                     Resolve_Subtype_Mark_Impl (S, R.C1, Commit, T, E_N, E_K, Ign_W);
                     if not Node_Valid (T) then
                        Err_Node := E_N;
                        Err_Kind := E_K;
                        return;
                     end if;
                     if not Is_Scalar (T) then
                        if not Commit then
                           return;
                        end if;
                        Err_Node := Mark;
                        Err_Kind := SM_Bad_Base_Attr;
                     end if;
                     declare
                        BT : constant Node_Id := Base_Type_Decl (T);
                     begin
                        if Commit then
                           R.Sem_Type := BT;
                           Set_Node (Mark, R);
                        end if;
                        Res_T := BT;
                     end;
                  end;
               elsif R.Attr_Kind = A_Class_Attribute then
                  declare
                     T     : Node_Id;
                     E_N   : Node_Id;
                     E_K   : Subtype_Mark_Status;
                     Ign_W : Boolean;
                     BT    : Node_Id;
                  begin
                     Resolve_Subtype_Mark_Impl (S, R.C1, Commit, T, E_N, E_K, Ign_W);
                     if not Node_Valid (T) then
                        Err_Node := E_N;
                        Err_Kind := E_K;
                        return;
                     end if;
                     if not Is_Tagged (T) then
                        if not Commit then
                           return;
                        end if;
                        Err_Node := Mark;
                        Err_Kind := SM_Bad_Class_Attr;
                     end if;
                     if Commit then
                        Res_T   := T;
                        Need_CW := True;
                        return;
                     end if;
                     if Node_Valid (R.Sem_Type) then
                        Res_T := R.Sem_Type;
                        return;
                     end if;
                     BT := Base_Type_Decl (T);
                     if Node_Valid (BT)
                       and then Node_Valid (Get_Node (BT).Sem_Extra)
                       and then Get_Node (Get_Node (BT).Sem_Extra).Is_Class_Wide
                     then
                        Res_T := Get_Node (BT).Sem_Extra;
                        return;
                     end if;
                     declare
                        FT : constant Node_Id := Full_Type_Decl (BT);
                     begin
                        if Node_Valid (FT)
                          and then Node_Valid (Get_Node (FT).Sem_Extra)
                          and then Get_Node (Get_Node (FT).Sem_Extra).Is_Class_Wide
                        then
                           Res_T := Get_Node (FT).Sem_Extra;
                           return;
                        end if;
                     end;
                     Res_T := T;
                  end;
               else
                  Err_Kind := SM_Bad_Attr;
               end if;

            when others =>
               Err_Kind := SM_Expected_Mark;
         end case;
      end;
   end Resolve_Subtype_Mark_Impl;

   function Try_Lookup_Subtype_Mark
     (S    : Sem_Context;
      Mark : Node_Id) return Node_Id
   is
      Res_T   : Node_Id;
      Err_N   : Node_Id;
      Err_K   : Subtype_Mark_Status;
      Need_CW : Boolean;
   begin
      Resolve_Subtype_Mark_Impl (S, Mark, False, Res_T, Err_N, Err_K, Need_CW);
      return Res_T;
   end Try_Lookup_Subtype_Mark;

   -- =========================================================================
   -- Interpretation Matching & RM 8.6 Filtering / Preference Rules
   -- =========================================================================

   function Aggregate_Can_Match_Type
     (S          : Sem_Context;
      Agg        : Node_Id;
      Expected_T : Node_Id) return Boolean
   is
      R : constant Node_Rec := Get_Node (Agg);
   begin
      -- RM 4.3(3): Expected type for an aggregate shall be nonlimited and non-private
      if not Node_Valid (Expected_T)
        or else Is_Limited_In_View (S, Expected_T)
        or else Is_Opaque_Private_In_View (S, Expected_T)
      then
         return False;
      end if;

      if R.Expr_Kind = An_Extension_Aggregate then
         return Is_Tagged (Expected_T) and then Is_Record (Expected_T);
      end if;

      -- Null record aggregate: (null record)
      if List_Length (R.L1) = 0 then
         return Is_Record (Expected_T);
      end if;

      -- Inspect associations for syntactic constraints
      declare
         Has_Range_Or_Lit : Boolean := False;
      begin
         for I in 1 .. List_Length (R.L1) loop
            declare
               AR : constant Node_Rec := Get_Node (List_Item (R.L1, I));
            begin
               if List_Length (AR.L1) > 0 then
                  for J in 1 .. List_Length (AR.L1) loop
                     declare
                        Ch  : constant Node_Id  := List_Item (AR.L1, J);
                        ChR : constant Node_Rec := Get_Node (Ch);
                     begin
                        if ChR.Elem_Kind = A_Definition
                          and then ChR.Def_Kind = An_Others_Choice
                        then
                           null;
                        elsif ChR.Elem_Kind = A_Definition
                          and then ChR.Def_Kind = A_Discrete_Range
                        then
                           Has_Range_Or_Lit := True;
                        elsif ChR.Elem_Kind = An_Expression
                          and then ChR.Expr_Kind /= An_Identifier
                        then
                           Has_Range_Or_Lit := True;
                        end if;
                     end;
                  end loop;
               end if;
            end;
         end loop;

         if Is_Record (Expected_T) then
            return not Has_Range_Or_Lit;
         elsif Is_Array (Expected_T) then
            -- RM 4.3(3), 4.3.3(3): Mixing positional and named associations is a
            -- legality rule, not a name resolution rule, so do not use it to
            -- disambiguate between array and record aggregate types.
            return True;
         end if;
      end;

      return False;
   end Aggregate_Can_Match_Type;

   -- RM 13.13.2(9, 19, 28, 36): Stream attributes are available for all
   -- nonlimited types, and for limited types only if explicitly specified
   -- by an attribute_definition_clause (or inherited for untagged derived types).
   function Is_Stream_Attr_Available
     (S     : Sem_Context;
      Sub_T : Node_Id;
      AK    : Attribute_Kinds) return Boolean
   is
      function Has_On (N : Node_Id) return Boolean is
      begin
         if not Node_Valid (N) or else not Has_Sem (N) then
            return False;
         end if;
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, N);
         begin
            case AK is
               when A_Read_Attribute    => return Node_Valid (Info.Stream_Read);
               when A_Write_Attribute   => return Node_Valid (Info.Stream_Write);
               when An_Input_Attribute  => return Node_Valid (Info.Stream_Input);
               when An_Output_Attribute =>
                  return Node_Valid (Info.Stream_Output) or else Node_Valid (Info.Stream_Write);
               when others => return True;
            end case;
         end;
      end Has_On;

      Spec_T : Node_Id;
      Cur    : Node_Id;
   begin
      if not Node_Valid (Sub_T) then
         return True;
      end if;
      Spec_T := Specific_Type_Of (Sub_T);
      if not Is_Limited_In_View (S, Spec_T) then
         return True;
      end if;
      -- Check Sub_T directly (e.g., T'Class attribute definition clause)
      if Has_On (Sub_T) then
         return True;
      end if;
      -- Walk Base_Type_Decl / full view and untagged derivation chain
      Cur := Base_Type_Decl (Spec_T);
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         if Has_On (Cur) then
            return True;
         end if;
         declare
            Full : constant Node_Id := Full_Type_Decl (Cur);
         begin
            if Node_Valid (Full) and then Full /= Cur and then Has_On (Full) then
               return True;
            end if;
            if Get_Node (Full).Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (Get_Node (Full).C2)
              and then Get_Node (Get_Node (Full).C2).Def_Kind = A_Type_Definition
              and then Node_Valid (Get_Node (Get_Node (Full).C2).Sem_Type)
              and then (Get_Node (Get_Node (Full).C2).Type_Kind = A_Derived_Type_Definition
                        or else (Get_Node (Get_Node (Full).C2).Type_Kind =
                                   A_Derived_Record_Extension_Definition
                                 and then (AK = A_Read_Attribute or else AK = A_Write_Attribute or else AK = An_Output_Attribute)))
            then
               -- RM 13.13.2(9/1, 36/1): Untagged derived types inherit stream attributes;
               -- limited tagged extensions inherit/compose 'Read, 'Write (and 'Output via 'Write)
               -- from their parent type when available for the parent and extension components.
               Cur := Base_Type_Decl (Get_Node (Get_Node (Full).C2).Sem_Type);
            elsif Get_Node (Cur).Decl_Kind = A_Private_Extension_Declaration
              and then (AK = A_Read_Attribute or else AK = A_Write_Attribute or else AK = An_Output_Attribute)
              and then Node_Valid (Get_Node (Cur).C2)
              and then Node_Valid (Get_Node (Get_Node (Cur).C2).Sem_Type)
            then
               Cur := Base_Type_Decl (Get_Node (Get_Node (Cur).C2).Sem_Type);
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Is_Stream_Attr_Available;

   -- RM 13.14(3, 4, 8, 10): Expressions in generic templates, default expressions,
   -- and subprogram/entry specs do not cause freezing where they appear.
   function In_Non_Freezing_Context (S : Sem_Context; N : Node_Id) return Boolean is
      Cur : Node_Id := N;
   begin
      if S.In_Generic_Decl or else S.In_Generic_Body then
         return True;
      end if;
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         Cur := Get_Node (Cur).Parent;
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind = A_Statement then
               return False;
            elsif CR.Elem_Kind = A_Declaration then
               if (CR.Decl_Kind = A_Parameter_Specification or else CR.Decl_Kind = A_Discriminant_Specification or else CR.Decl_Kind = A_Component_Declaration or else CR.Decl_Kind = A_Formal_Object_Declaration or else CR.Decl_Kind = A_Procedure_Declaration or else CR.Decl_Kind = A_Function_Declaration or else CR.Decl_Kind = A_Generic_Procedure_Declaration or else CR.Decl_Kind = A_Generic_Function_Declaration or else CR.Decl_Kind = An_Entry_Declaration)
               then
                  return True;
               elsif (CR.Decl_Kind = A_Variable_Declaration or else CR.Decl_Kind = A_Constant_Declaration or else CR.Decl_Kind = An_Integer_Number_Declaration or else CR.Decl_Kind = A_Real_Number_Declaration or else CR.Decl_Kind = A_Procedure_Body_Declaration or else CR.Decl_Kind = A_Function_Body_Declaration or else CR.Decl_Kind = A_Package_Body_Declaration or else CR.Decl_Kind = A_Task_Body_Declaration or else CR.Decl_Kind = A_Protected_Body_Declaration or else CR.Decl_Kind = An_Entry_Body_Declaration)
               then
                  return False;
               end if;
            end if;
         end;
      end loop;
      return False;
   end In_Non_Freezing_Context;

   function Interp_Matches_Expected
     (S          : Sem_Context;
      Expr       : Node_Id;
      Cand       : Interp;
      Expected_T : Node_Id;
      Any_Class  : Boolean := False) return Boolean
   is
      Eff_Expr : Node_Id  := Expr;
      Eff_ER   : Node_Rec := Get_Node (Expr);
   begin
      if not Node_Valid (Expected_T) then
         return True;
      end if;

      -- RM 4.4(7): Unwrap parenthesized expressions so (X) matches Expected_T identically to X
      if Cand.Kind = IK_Paren then
         while Eff_ER.Elem_Kind = An_Expression
           and then Eff_ER.Expr_Kind = A_Parenthesized_Expression
           and then Node_Valid (Eff_ER.C1)
         loop
            Eff_Expr := Eff_ER.C1;
            Eff_ER   := Get_Node (Eff_Expr);
         end loop;
      end if;

      if Cand.Kind = IK_Aggregate
        or else (Cand.Kind = IK_Paren
                 and then Eff_ER.Elem_Kind = An_Expression
                 and then (Eff_ER.Expr_Kind = A_Record_Aggregate or else Eff_ER.Expr_Kind = A_Positional_Array_Aggregate or else Eff_ER.Expr_Kind = A_Named_Array_Aggregate or else Eff_ER.Expr_Kind = An_Extension_Aggregate))
      then
         return Aggregate_Can_Match_Type (S, Eff_Expr, Expected_T);
      end if;

      if Cand.Kind = IK_Allocator
        or else (Cand.Kind = IK_Paren
                 and then Eff_ER.Elem_Kind = An_Expression
                 and then (Eff_ER.Expr_Kind = An_Allocation_From_Subtype or else Eff_ER.Expr_Kind = An_Allocation_From_Qualified_Expression))
      then
         if not Is_Access_To_Object (Expected_T) then
            return False;
         end if;
         declare
            Desig : constant Node_Id := Designated_Type (Expected_T);
         begin
            if not Node_Valid (Cand.Decl_Node) or else not Node_Valid (Desig) then
               return True;
            end if;
            if Is_Class_Wide (Desig) then
               return Is_Ancestor_Of (Specific_Type_Of (Desig), Specific_Type_Of (Cand.Decl_Node));
            end if;
            if Any_Class
              and then Is_Synthetic_Anon_Access (S, Expected_T)
              and then Is_Tagged (Desig)
              and then Is_Class_Wide (Cand.Decl_Node)
            then
               return Full_Type_Decl (Specific_Type_Of (Cand.Decl_Node))
                 = Full_Type_Decl (Specific_Type_Of (Desig));
            end if;
            return Types_Match (S, Cand.Decl_Node, Desig);
         end;
      end if;

      if (Cand.Kind = IK_Attr
          or else (Cand.Kind = IK_Paren
                   and then Eff_ER.Elem_Kind = An_Expression
                   and then Eff_ER.Expr_Kind = An_Attribute_Reference))
        and then (Cand.Attr_Kind = An_Access_Attribute or else Cand.Attr_Kind = An_Unchecked_Access_Attribute)
      then
         return Is_Access (Expected_T);
      end if;

      if Eff_ER.Expr_Kind = A_String_Literal then
         return Is_String_Type (S, Expected_T);
      end if;

      if not Node_Valid (Cand.Result_Type) then
         return False;
      end if;

      -- RM 7.3 / 8.6: Universal types cannot implicitly convert to an opaque private type
      -- whose numeric/access full view is hidden in the current scope (e.g. Ada.Real_Time.Time).
      if (Is_Universal (S, Cand.Result_Type) and then Is_Opaque_Private_In_View (S, Expected_T))
        or else (Is_Universal (S, Expected_T) and then Is_Opaque_Private_In_View (S, Cand.Result_Type))
      then
         return False;
      end if;

      if Types_Match (S, Cand.Result_Type, Expected_T) then
         return True;
      end if;

      -- Any_Class with Root_Int_Decl / Univ_Int_Decl: "expected type is any integer type"
      -- (RM 13.3(63) 'Storage_Size, etc.)
      if Any_Class
        and then (Expected_T = S.Std.Root_Int_Decl or else Expected_T = S.Std.Univ_Int_Decl)
        and then (Is_Integer (Cand.Result_Type) or else Is_Universal_Int (S, Cand.Result_Type))
      then
         return True;
      end if;

      -- Any_Class: dispatching call allows T'Class (exact specific type T) for specific
      -- controlling parameter T (RM 3.9.2(9))
      if Any_Class
        and then Is_Tagged (Expected_T)
        and then not Is_Class_Wide (Expected_T)
        and then Is_Class_Wide (Cand.Result_Type)
      then
         if Full_Type_Decl (Specific_Type_Of (Cand.Result_Type))
            = Full_Type_Decl (Specific_Type_Of (Expected_T))
         then
            return True;
         end if;
      end if;

      -- Anonymous access expected type (RM 3.10(13), 8.6(25), 3.9.2(9)):
      -- accepts named access-to-object types whose designated type is covered by
      -- Exp_Desig, or T'Class for a controlling access T parameter.
      if Is_Synthetic_Anon_Access (S, Expected_T)
        and then Is_Access_To_Object (Cand.Result_Type)
        and then (not Is_Access_Constant (Cand.Result_Type)
                  or else Is_Access_Constant (Expected_T))
      then
         declare
            Exp_Desig : constant Node_Id := Designated_Type (Expected_T);
            Act_Desig : constant Node_Id := Designated_Type (Cand.Result_Type);
         begin
            if not Node_Valid (Exp_Desig)
              or else Types_Match (S, Act_Desig, Exp_Desig)
              or else (Is_Class_Wide (Exp_Desig)
                       and then Is_Tagged (Act_Desig)
                       and then Is_Ancestor_Of
                         (Specific_Type_Of (Exp_Desig), Specific_Type_Of (Act_Desig)))
              or else (Any_Class
                       and then Is_Tagged (Exp_Desig)
                       and then Is_Class_Wide (Act_Desig)
                       and then Full_Type_Decl (Specific_Type_Of (Act_Desig))
                         = Full_Type_Decl (Specific_Type_Of (Exp_Desig)))
            then
               return True;
            end if;
         end;
      end if;

      -- Also universal_fixed matches any fixed-point type (RM 3.4.1 / 4.5.5)
      if Is_Universal_Fixed (S, Cand.Result_Type) and then Is_Fixed_Point (Expected_T) then
         return True;
      end if;

      -- Class-wide Expected_T accepts any specific descendant tagged type
      if Is_Class_Wide (Expected_T) and then Is_Tagged (Cand.Result_Type) then
         if Is_Ancestor_Of
              (Specific_Type_Of (Expected_T), Specific_Type_Of (Cand.Result_Type))
         then
            return True;
         end if;
      end if;

      return False;
   end Interp_Matches_Expected;

   function Expr_Has_Matching_Interp
     (S          : Sem_Context;
      Expr       : Node_Id;
      Expected_T : Node_Id;
      Any_Class  : Boolean := False;
      Anon_Acc   : Boolean := False) return Boolean
   is
      Cands        : Interp_Vecs.Vector;
      Target_Desig : Node_Id := Expected_T;
   begin
      if Anon_Acc and then Node_Valid (Expected_T) and then Is_Access (Expected_T) then
         Target_Desig := Designated_Type (Expected_T);
      end if;
      if not Node_Valid (Expr) then
         return False;
      end if;

      -- RM 4.2(3)-(6): A character literal matches any expected character type
      -- declaring that defining character literal, even without a use clause.
      if not Anon_Acc
        and then Get_Node (Expr).Expr_Kind = A_Character_Literal
        and then Node_Valid (Expected_T)
        and then Is_Enumeration (Expected_T)
        and then Node_Valid
          (Find_Char_Literal_In_Type (Expected_T, Name_Text (Get_Node (Expr).Name)))
      then
         return True;
      end if;

      Collect_Interps (S, Expr, Cands);
      for It_15 in 1 .. Natural (Interp_Vecs.Length (Cands)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Cands, It_15);
         begin
            if Anon_Acc then
               if Is_Universal_Access (S, C.Result_Type) then
                  return True;
               elsif Is_Access_To_Object (C.Result_Type) then
                  declare
                     Desig : constant Node_Id := Designated_Type (C.Result_Type);
                  begin
                     if not Node_Valid (Target_Desig)
                       or else Types_Match (S, Desig, Target_Desig)
                       or else (Is_Class_Wide (Target_Desig)
                                and then Is_Tagged (Desig)
                                and then Is_Ancestor_Of
                                  (Specific_Type_Of (Target_Desig), Specific_Type_Of (Desig)))
                       or else (Any_Class
                                and then Is_Tagged (Target_Desig)
                                and then Is_Class_Wide (Desig)
                                and then Full_Type_Decl (Specific_Type_Of (Desig))
                                  = Full_Type_Decl (Specific_Type_Of (Target_Desig)))
                     then
                        return True;
                     end if;
                  end;
               elsif C.Kind = IK_Attr
                 and then (C.Attr_Kind = An_Access_Attribute or else C.Attr_Kind = An_Unchecked_Access_Attribute)
               then
                  return True;
               elsif C.Kind = IK_Allocator then
                  if not Node_Valid (Target_Desig)
                    or else not Node_Valid (C.Decl_Node)
                    or else Types_Match (S, C.Decl_Node, Target_Desig)
                    or else (Is_Class_Wide (Target_Desig)
                             and then Is_Tagged (C.Decl_Node)
                             and then Is_Ancestor_Of
                               (Specific_Type_Of (Target_Desig), Specific_Type_Of (C.Decl_Node)))
                    or else (Any_Class
                             and then Is_Tagged (Target_Desig)
                             and then Is_Class_Wide (C.Decl_Node)
                             and then Full_Type_Decl (Specific_Type_Of (C.Decl_Node))
                               = Full_Type_Decl (Specific_Type_Of (Target_Desig)))
                  then
                     return True;
                  end if;
               end if;
            elsif Interp_Matches_Expected (S, Expr, C, Expected_T, Any_Class) then
               return True;
            end if;
         end;
      end loop;
      return False;
   end Expr_Has_Matching_Interp;

   function Try_Match_Args_To_Formals
     (S             : Sem_Context;
      Args          : List_Slice;
      Formals       : Formal_Vecs.Vector;
      Allow_Class_W : Boolean := False) return Boolean
   is
      Num_F : constant Natural := Natural (Formal_Vecs.Length (Formals));
      Num_A : constant Natural := List_Length (Args);
   begin
      if Num_A > Num_F then
         return False;
      end if;

      declare
         Matched   : array (1 .. Num_F) of Node_Id := (others => Nil_Node_Id);
         Pos_Idx   : Natural := 0;
         Seen_Name : Boolean := False;
      begin
         for I in 1 .. Num_A loop
            declare
               A_Node : constant Node_Id  := List_Item (Args, I);
               AR     : constant Node_Rec := Get_Node (A_Node);
               Actual : Node_Id := A_Node;
               Formal : Node_Id := Nil_Node_Id;
            begin
               if AR.Elem_Kind = An_Association then
                  Actual := AR.C2;
                  Formal := AR.C1;
               end if;
               if not Node_Valid (Formal) then
                  if Seen_Name then
                     return False;
                  end if;
                  Pos_Idx := Pos_Idx + 1;
                  if Pos_Idx > Num_F then
                     return False;
                  end if;
                  Matched (Pos_Idx) := Actual;
               else
                  Seen_Name := True;
                  declare
                     F_Low : constant Name_Id := Lower_Name (Formal);
                     Idx   : Natural := 0;
                  begin
                     for K in 1 .. Num_F loop
                        if Formal_Vecs.Element (Formals, K).Name_Lower = F_Low then
                           Idx := K;
                           exit;
                        end if;
                     end loop;
                     if Idx = 0 or else Node_Valid (Matched (Idx)) then
                        return False;
                     end if;
                     Matched (Idx) := Actual;
                  end;
               end if;
            end;
         end loop;

         -- Every formal must either be matched or have a default expression
         for K in 1 .. Num_F loop
            declare
               FE : constant Formal_Param := Formal_Vecs.Element (Formals, K);
            begin
               if not Node_Valid (Matched (K)) then
                  if not Node_Valid (FE.Default_Expr) then
                     return False;
                  end if;
               else
                  if not Expr_Has_Matching_Interp
                       (S, Matched (K), FE.Param_Type,
                        Any_Class => Allow_Class_W
                          and then (Is_Tagged (FE.Param_Type)
                                    or else (FE.Is_Access
                                             and then Is_Access_To_Object (FE.Param_Type)
                                             and then Is_Tagged (Designated_Type (FE.Param_Type)))),
                        Anon_Acc  => FE.Is_Access)
                  then
                     return False;
                  end if;
               end if;
            end;
         end loop;

         return True;
      end;
   end Try_Match_Args_To_Formals;

   function Same_Interp (A, B : Interp) return Boolean is
   begin
      if A.Kind /= B.Kind then
         return False;
      end if;
      if A.Decl_Node /= B.Decl_Node then
         -- If one is synthesized predefined op and the other is an explicit/implicit decl
         -- with identical result type & operand types, consider them equal only in preference step.
         return False;
      end if;
      return Same_Type_Decl (A.Result_Type, B.Result_Type)
        and then Same_Type_Decl (A.Op_Arg1_Type, B.Op_Arg1_Type)
        and then Same_Type_Decl (A.Op_Arg2_Type, B.Op_Arg2_Type)
        and then (A.Kind /= IK_Attr
                  or else Same_Type_Decl (A.Prefix_Type, B.Prefix_Type));
   end Same_Interp;

   -- RM 8.6(29): Preference for primitive operators of root_integer / root_real
   -- (and universal_access) over specific numeric types. Deduplicates equivalent
   -- Standard root_* vs synthesized universal_* representations of the same
   -- root numeric operator so they never compete with each other.
   procedure Prefer_Root_Numeric
     (S          : Sem_Context;
      Expected_T : Node_Id;
      Cands      : in out Interp_Vecs.Vector)
   is
      function Root_Family (T : Node_Id) return Natural is
      begin
         if not Node_Valid (T) then
            return 0;
         elsif Is_Root_Int_Type (S, T) then
            return 1;
         elsif Is_Root_Real_Type (S, T) then
            return 2;
         elsif Is_Universal_Access (S, T) then
            return 3;
         else
            return 4;
         end if;
      end Root_Family;

      function Same_Root_Slot (T1, T2 : Node_Id) return Boolean is
         F1 : constant Natural := Root_Family (T1);
         F2 : constant Natural := Root_Family (T2);
      begin
         if F1 /= F2 then
            return False;
         elsif F1 = 4 then
            return Same_Type_Decl (T1, T2);
         else
            return True;
         end if;
      end Same_Root_Slot;

      function Same_Root_Op (A, B : Interp) return Boolean is
      begin
         return A.Kind = B.Kind
           and then Same_Root_Slot (A.Result_Type, B.Result_Type)
           and then Same_Root_Slot (A.Op_Arg1_Type, B.Op_Arg1_Type)
           and then Same_Root_Slot (A.Op_Arg2_Type, B.Op_Arg2_Type);
      end Same_Root_Op;

      Want_Root_Decl : constant Boolean :=
        Node_Valid (Expected_T)
        and then ((Node_Valid (S.Std.Root_Int_Decl)
                   and then Base_Type_Decl (Expected_T) = S.Std.Root_Int_Decl)
                  or else (Node_Valid (S.Std.Root_Real_Decl)
                           and then Base_Type_Decl (Expected_T) = S.Std.Root_Real_Decl));

      Dedup_Univ : Interp_Vecs.Vector;
   begin
      if Natural (Interp_Vecs.Length (Cands)) <= 1 then
         return;
      end if;

      for It_16 in 1 .. Natural (Interp_Vecs.Length (Cands)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Cands, It_16);
         begin
            if C.Is_Predefined and then C.Is_Univ_Op then
               declare
                  Found_Idx : Natural := 0;
               begin
                  for I in Interp_Vecs.First_Index (Dedup_Univ) .. Interp_Vecs.Last_Index (Dedup_Univ) loop
                     if Same_Root_Op (Interp_Vecs.Element (Dedup_Univ, I), C) then
                        Found_Idx := I;
                        exit;
                     end if;
                  end loop;

                  if Found_Idx = 0 then
                     Interp_Vecs.Append (Dedup_Univ, C);
                  else
                     declare
                        Prev : constant Interp := Interp_Vecs.Element (Dedup_Univ, Found_Idx);
                        C_Is_Univ : constant Boolean :=
                          Is_Universal (S, C.Result_Type)
                          or else Is_Universal (S, C.Op_Arg1_Type);
                        P_Is_Univ : constant Boolean :=
                          Is_Universal (S, Prev.Result_Type)
                          or else Is_Universal (S, Prev.Op_Arg1_Type);
                     begin
                        if (Want_Root_Decl and then P_Is_Univ and then not C_Is_Univ)
                          or else (not Want_Root_Decl and then C_Is_Univ and then not P_Is_Univ)
                        then
                           Interp_Vecs.Replace_Element (Dedup_Univ, Found_Idx, C);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      if Natural (Interp_Vecs.Length (Dedup_Univ)) = 1 then
         Cands := Dedup_Univ;
      end if;
   end Prefer_Root_Numeric;

   procedure Filter_And_Prefer_Interps
     (S          : Sem_Context;
      Expr       : Node_Id;
      Raw        : Interp_Vecs.Vector;
      Expected_T : Node_Id;
      Any_Class  : Boolean;
      Result     : out Interp_Vecs.Vector)
   is
      Filtered : Interp_Vecs.Vector;
   begin
      Interp_Vecs.Clear (Result);

      -- Step 1: Filter by Expected_T & deduplicate
      for It_17 in 1 .. Natural (Interp_Vecs.Length (Raw)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Raw, It_17);
         begin
            if Interp_Matches_Expected (S, Expr, C, Expected_T, Any_Class) then
               declare
                  Dup : Boolean := False;
               begin
                  for It_18 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
                     declare
                        Existing : constant Interp := Interp_Vecs.Element (Filtered, It_18);
                     begin
                        if Same_Interp (Existing, C) then
                           Dup := True;
                           exit;
                        end if;
                     end;
                  end loop;
                  if not Dup then
                     Interp_Vecs.Append (Filtered, C);
                  end if;
               end;
            end if;
         end;
      end loop;

      -- RM 4.2(3)-(6): Character literal resolves to expected character type
      -- even when its defining character literal is not directly visible.
      if Interp_Vecs.Is_Empty (Filtered)
        and then Get_Node (Expr).Expr_Kind = A_Character_Literal
        and then Node_Valid (Expected_T)
        and then Is_Enumeration (Expected_T)
      then
         declare
            Lit_Def : constant Node_Id :=
              Find_Char_Literal_In_Type (Expected_T, Name_Text (Get_Node (Expr).Name));
         begin
            if Node_Valid (Lit_Def) then
               Interp_Vecs.Append (Filtered, Make_Interp (Kind        => IK_Literal,
                   Def_Node    => Lit_Def,
                   Decl_Node   => Decl_Of_Def_Name (Lit_Def),
                   Result_Type => Base_Type_Decl (Expected_T)));
            end if;
         end;
      end if;

      if Natural (Interp_Vecs.Length (Filtered)) <= 1 then
         Result := Filtered;
         return;
      end if;

      -- Step 2: Remove synthesized predefined ops shadowed by explicit/scope ops of same signature
      -- (including primitive dispatching ops covering class-wide T'Class operands per RM 3.9.2/4.5.2)
      declare
         No_Shadow : Interp_Vecs.Vector;

         function Arg_Shadow_Match (Other_T, Synth_T : Node_Id) return Boolean is
         begin
            if not Node_Valid (Synth_T) or else not Node_Valid (Other_T) then
               return True;
            end if;
            if Same_Type_Decl (Other_T, Synth_T) then
               return True;
            end if;
            if Is_Class_Wide (Synth_T) and then Is_Tagged (Other_T) then
               return Is_Ancestor_Of (Specific_Type_Of (Other_T), Specific_Type_Of (Synth_T));
            end if;
            return False;
         end Arg_Shadow_Match;
      begin
         for It_19 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
            declare
               C : constant Interp := Interp_Vecs.Element (Filtered, It_19);
            begin
               declare
                  Shadowed : Boolean := False;
               begin
                  if C.Is_Synth_Op then
                     for It_20 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
                        declare
                           Other : constant Interp := Interp_Vecs.Element (Filtered, It_20);
                        begin
                           if not Other.Is_Synth_Op
                             and then Same_Type_Decl (Other.Result_Type, C.Result_Type)
                             and then Arg_Shadow_Match (Other.Op_Arg1_Type, C.Op_Arg1_Type)
                             and then Arg_Shadow_Match (Other.Op_Arg2_Type, C.Op_Arg2_Type)
                           then
                              Shadowed := True;
                              exit;
                           end if;
                        end;
                     end loop;
                  elsif Node_Valid (C.Decl_Node)
                    and then (Get_Node (C.Decl_Node).Is_Part_Of_Implicit
                              or else Get_Node (C.Decl_Node).Is_Part_Of_Inherited)
                    and then not (Get_Node (C.Decl_Node).Is_Part_Of_Instance
                                  and then Node_Valid (Get_Node (C.Decl_Node).Sem_Inst_From)
                                  and then (Get_Node (Get_Node (C.Decl_Node).Sem_Inst_From).Decl_Kind = A_Formal_Procedure_Declaration or else Get_Node (Get_Node (C.Decl_Node).Sem_Inst_From).Decl_Kind = A_Formal_Function_Declaration))
                  then
                     -- RM 8.3(10): Explicit homograph in same declarative region hides implicit/inherited op
                     for It_21 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
                        declare
                           Other : constant Interp := Interp_Vecs.Element (Filtered, It_21);
                        begin
                           if Node_Valid (Other.Decl_Node)
                             and then Other.Decl_Node /= C.Decl_Node
                             and then not Other.Is_Synth_Op
                             and then not Get_Node (Other.Decl_Node).Is_Part_Of_Implicit
                             and then not Get_Node (Other.Decl_Node).Is_Part_Of_Inherited
                             and then Get_Node (Other.Decl_Node).Parent = Get_Node (C.Decl_Node).Parent
                             and then Same_Type_Decl (Other.Result_Type, C.Result_Type)
                             and then Arg_Shadow_Match (Other.Op_Arg1_Type, C.Op_Arg1_Type)
                             and then Arg_Shadow_Match (Other.Op_Arg2_Type, C.Op_Arg2_Type)
                           then
                              Shadowed := True;
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
                  if not Shadowed then
                     Interp_Vecs.Append (No_Shadow, C);
                  end if;
               end;
            end;
         end loop;
         if not Interp_Vecs.Is_Empty (No_Shadow) then
            Filtered := No_Shadow;
         end if;
      end;

      -- Step 2b (RM 4.5.5): Deduplicate multiple predefined universal_fixed * / / candidates
      -- (Standard."*"(Univ_Fixed, Univ_Fixed), Create_Predefined_Ops Fix."*"(Fix, Fix), and synth)
      if Natural (Interp_Vecs.Length (Filtered)) > 1 then
         declare
            Dedup_Fix  : Interp_Vecs.Vector;
            Has_Fix_Op : Boolean := False;
            Best_Fix_I : Positive := 1;
         begin
            for It_22 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
               declare
                  C : constant Interp := Interp_Vecs.Element (Filtered, It_22);
               begin
                  if C.Kind = IK_Call and then C.Is_Predefined
                    and then Is_Universal_Fixed (S, C.Result_Type)
                  then
                     if not Has_Fix_Op then
                        Has_Fix_Op := True;
                        Interp_Vecs.Append (Dedup_Fix, C);
                        Best_Fix_I := Interp_Vecs.Last_Index (Dedup_Fix);
                     else
                        declare
                           Prev   : constant Interp := Interp_Vecs.Element (Dedup_Fix, Best_Fix_I);
                           Better : constant Boolean :=
                             (Prev.Is_Synth_Op and then not C.Is_Synth_Op)
                             or else (not C.Is_Synth_Op and then not Prev.Is_Synth_Op
                                      and then Is_Universal (S, Prev.Op_Arg1_Type)
                                      and then Node_Valid (C.Op_Arg1_Type)
                                      and then not Is_Universal (S, C.Op_Arg1_Type));
                        begin
                           if Better then
                              Interp_Vecs.Replace_Element (Dedup_Fix, Best_Fix_I, C);
                           end if;
                        end;
                     end if;
                  else
                     Interp_Vecs.Append (Dedup_Fix, C);
                  end if;
               end;
            end loop;
            Filtered := Dedup_Fix;
         end;
      end if;

      if Natural (Interp_Vecs.Length (Filtered)) <= 1 then
         Result := Filtered;
         return;
      end if;

      -- Step 3 (RM 8.6(28)): Prefer non-predefined over predefined with same result type
      declare
         Non_Predef : Interp_Vecs.Vector;
      begin
         for It_23 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
            declare
               C : constant Interp := Interp_Vecs.Element (Filtered, It_23);
            begin
               if not C.Is_Predefined then
                  Interp_Vecs.Append (Non_Predef, C);
               end if;
            end;
         end loop;
         if not Interp_Vecs.Is_Empty (Non_Predef) and then Natural (Interp_Vecs.Length (Non_Predef)) < Natural (Interp_Vecs.Length (Filtered)) then
            -- Only drop a predefined candidate if a non-predefined candidate has the same base type
            declare
               Pruned : Interp_Vecs.Vector;
            begin
               for It_24 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
                  declare
                     C : constant Interp := Interp_Vecs.Element (Filtered, It_24);
                  begin
                     if not C.Is_Predefined then
                        Interp_Vecs.Append (Pruned, C);
                     else
                        declare
                           Covered : Boolean := False;
                        begin
                           for It_25 in 1 .. Natural (Interp_Vecs.Length (Non_Predef)) loop
                              declare
                                 NP : constant Interp := Interp_Vecs.Element (Non_Predef, It_25);
                              begin
                                 if Same_Type_Decl (NP.Result_Type, C.Result_Type) then
                                    Covered := True;
                                    exit;
                                 end if;
                              end;
                           end loop;
                           if not Covered then
                              Interp_Vecs.Append (Pruned, C);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
               Filtered := Pruned;
            end;
         end if;
      end;

      if Natural (Interp_Vecs.Length (Filtered)) <= 1 then
         Result := Filtered;
         return;
      end if;

      -- Step 4: If Expected_T is specific (non-universal / non-root-numeric), prefer
      -- non-universal / non-root-numeric result candidates over universal/root ones
      -- (RM 8.6(29): root_integer/root_real results do not implicitly convert to a
      -- specific numeric type when an explicit/predefined op of that type exists, c83031a).
      if Node_Valid (Expected_T)
        and then not Is_Universal (S, Expected_T)
        and then not Is_Root_Pref_Type (S, Expected_T)
      then
         declare
            Spec_List : Interp_Vecs.Vector;
         begin
            for It_26 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
               declare
                  C : constant Interp := Interp_Vecs.Element (Filtered, It_26);
               begin
                  if not Is_Universal (S, C.Result_Type)
                    and then not Is_Root_Pref_Type (S, C.Result_Type)
                  then
                     Interp_Vecs.Append (Spec_List, C);
                  end if;
               end;
            end loop;
            if not Interp_Vecs.Is_Empty (Spec_List) and then Natural (Interp_Vecs.Length (Spec_List)) < Natural (Interp_Vecs.Length (Filtered)) then
               Filtered := Spec_List;
            end if;
         end;
      end if;

      if Natural (Interp_Vecs.Length (Filtered)) <= 1 then
         Result := Filtered;
         return;
      end if;

      -- Step 5 (RM 8.6(29)): Preference for root_integer / root_real universal operators
      Prefer_Root_Numeric (S, Expected_T, Filtered);

      if Natural (Interp_Vecs.Length (Filtered)) <= 1 then
         Result := Filtered;
         return;
      end if;

      -- Step 6: Standalone character literal defaults to Standard.Character over Wide_Character
      if not Node_Valid (Expected_T) and then Get_Node (Expr).Expr_Kind = A_Character_Literal then
         declare
            Has_Char : Boolean := False;
            Has_Wide : Boolean := False;
            Char_C   : Interp;
         begin
            if Natural (Interp_Vecs.Length (Filtered)) = 2 then
               for It_27 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
                  declare
                     C : constant Interp := Interp_Vecs.Element (Filtered, It_27);
                  begin
                     if Base_Type_Decl (C.Result_Type) = S.Std.Character_Decl then
                        Has_Char := True;
                        Char_C   := C;
                     elsif Base_Type_Decl (C.Result_Type) = S.Std.Wide_Char_Decl then
                        Has_Wide := True;
                     end if;
                  end;
               end loop;
               if Has_Char and then Has_Wide then
                  Interp_Vecs.Append (Result, Char_C);
                  return;
               end if;
            end if;
         end;
      end if;

      -- Step 7 (RM 12.3(18)): In a generic instance, disambiguate function calls that became
      -- homographs after formal type substitution using the generic template's resolution.
      if Natural (Interp_Vecs.Length (Filtered)) > 1
        and then Node_Valid (Expr)
        and then Get_Node (Expr).Is_Part_Of_Instance
        and then Node_Valid (Get_Node (Expr).Sem_Inst_From)
      then
         declare
            Tmpl_D : constant Node_Id := Get_Node (Get_Node (Expr).Sem_Inst_From).Sem_Decl;
         begin
            if Node_Valid (Tmpl_D) then
               for It_28 in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
                  declare
                     C : constant Interp := Interp_Vecs.Element (Filtered, It_28);
                  begin
                     if Node_Valid (C.Decl_Node)
                       and then (Get_Node (C.Decl_Node).Sem_Inst_From = Tmpl_D
                                 or else (Node_Valid (Get_Node (C.Decl_Node).Sem_Decl)
                                          and then Get_Node (Get_Node (C.Decl_Node).Sem_Decl).Sem_Inst_From = Tmpl_D))
                     then
                        Interp_Vecs.Append (Result, C);
                        return;
                     end if;
                  end;
               end loop;
            end if;
         end;
      end if;

      -- Step 7b (RM 12.3(18) / RM 8.4(10)): Inside a generic instance, a directly
      -- visible formal subprogram of the instance hides homographs leaked from
      -- use-clauses at the instantiation site (e.g. formal "=" vs use-visible "=").
      if Natural (Interp_Vecs.Length (Filtered)) > 1
        and then Node_Valid (Expr)
        and then Get_Node (Expr).Is_Part_Of_Instance
      then
         declare
            Formal_Cands : Interp_Vecs.Vector;
         begin
            for It_28b in 1 .. Natural (Interp_Vecs.Length (Filtered)) loop
               declare
                  C : constant Interp := Interp_Vecs.Element (Filtered, It_28b);
               begin
                  if Node_Valid (C.Decl_Node)
                    and then Get_Node (C.Decl_Node).Is_Part_Of_Instance
                    and then Node_Valid (Get_Node (C.Decl_Node).Sem_Inst_From)
                    and then (Get_Node (Get_Node (C.Decl_Node).Sem_Inst_From).Decl_Kind = A_Formal_Function_Declaration
                              or else Get_Node (Get_Node (C.Decl_Node).Sem_Inst_From).Decl_Kind = A_Formal_Procedure_Declaration)
                  then
                     Interp_Vecs.Append (Formal_Cands, C);
                  end if;
               end;
            end loop;
            if Natural (Interp_Vecs.Length (Formal_Cands)) = 1 then
               Result := Formal_Cands;
               return;
            end if;
         end;
      end if;

      Result := Filtered;
   end Filter_And_Prefer_Interps;

   -- =========================================================================
   -- Predefined Operator Synthesis (RM 4.5)
   -- =========================================================================

   function Op_Kind_From_Node (N : Node_Id) return Operator_Kinds is
      Target : constant Node_Id := Rightmost_Name (N);
   begin
      if not Node_Valid (Target) then
         return Not_An_Operator;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Target);
      begin
         if R.Op_Kind /= Not_An_Operator then
            return R.Op_Kind;
         end if;
         if R.Name /= Nil_Name_Id then
            declare
               S : constant String := To_Lower (Name_Text (R.Name));
            begin
               if S = """and""" then return An_And_Operator;
               elsif S = """or""" then return An_Or_Operator;
               elsif S = """xor""" then return An_Xor_Operator;
               elsif S = """=""" then return An_Equal_Operator;
               elsif S = """/=""" then return A_Not_Equal_Operator;
               elsif S = """<""" then return A_Less_Than_Operator;
               elsif S = """<=""" then return A_Less_Than_Or_Equal_Operator;
               elsif S = """>""" then return A_Greater_Than_Operator;
               elsif S = """>=""" then return A_Greater_Than_Or_Equal_Operator;
               elsif S = """+""" then return A_Plus_Operator;
               elsif S = """-""" then return A_Minus_Operator;
               elsif S = """&""" then return A_Concatenate_Operator;
               elsif S = """*""" then return A_Multiply_Operator;
               elsif S = """/""" then return A_Divide_Operator;
               elsif S = """mod""" then return A_Mod_Operator;
               elsif S = """rem""" then return A_Rem_Operator;
               elsif S = """**""" then return An_Exponentiate_Operator;
               elsif S = """abs""" then return An_Abs_Operator;
               elsif S = """not""" then return A_Not_Operator;
               end if;
            end;
         end if;
      end;
      return Not_An_Operator;
   end Op_Kind_From_Node;

   procedure Add_Synth_Op
     (Out_I     : in out Interp_Vecs.Vector;
      Res_T     : Node_Id;
      Arg1_T    : Node_Id;
      Arg2_T    : Node_Id := Nil_Node_Id;
      Is_Univ   : Boolean := False)
   is
      Cand : constant Interp :=
        Make_Interp (Kind          => IK_Call,
         Result_Type   => Res_T,
         Op_Arg1_Type  => Arg1_T,
         Op_Arg2_Type  => Arg2_T,
         Is_Predefined => True,
         Is_Univ_Op    => Is_Univ,
         Is_Synth_Op   => True);
   begin
      if not Node_Valid (Res_T) then
         return;
      end if;
      for I in Interp_Vecs.First_Index (Out_I) .. Interp_Vecs.Last_Index (Out_I) loop
         declare
            Existing : Interp := Interp_Vecs.Element (Out_I, I);
         begin
            if Existing.Kind = IK_Call
              and then (Existing.Is_Synth_Op or else Existing.Is_Predefined)
              and then Same_Type_Decl (Existing.Result_Type, Res_T)
              and then Same_Type_Decl (Existing.Op_Arg1_Type, Arg1_T)
              and then Same_Type_Decl (Existing.Op_Arg2_Type, Arg2_T)
            then
               if Is_Univ and then not Existing.Is_Univ_Op then
                  Existing.Is_Univ_Op := True;
                  Interp_Vecs.Replace_Element (Out_I, I, Existing);
               end if;
               return;
            end if;
         end;
      end loop;
      Interp_Vecs.Append (Out_I, Cand);
   end Add_Synth_Op;

   function Common_Predef_Type
     (S       : Sem_Context;
      T1, T2  : Node_Id;
      Arg1_N  : Node_Id;
      Arg2_N  : Node_Id) return Node_Id
   is
      E1 : constant Node_Rec := Get_Node (Arg1_N);
      E2 : constant Node_Rec := Get_Node (Arg2_N);
   begin
      -- String literal paired with a string type
      if E1.Expr_Kind = A_String_Literal and then Is_String_Type (S, T2) then
         return Base_Type_Decl (T2);
      elsif E2.Expr_Kind = A_String_Literal and then Is_String_Type (S, T1) then
         return Base_Type_Decl (T1);
      end if;

      if not Node_Valid (T1) or else not Node_Valid (T2) then
         return Nil_Node_Id;
      end if;

      -- RM 4.5.3-4.5.5, 3.4.1(8): Predefined operators on universal_integer / universal_real
      -- operands are the operators of root_integer / root_real (returning root_integer /
      -- root_real, NOT universal_integer / universal_real).
      if Is_Universal_Int (S, T1) and then Is_Universal_Int (S, T2) then
         return S.Std.Root_Int_Decl;
      elsif Is_Universal_Real (S, T1) and then Is_Universal_Real (S, T2) then
         return S.Std.Root_Real_Decl;
      elsif Is_Universal_Int (S, T1) and then Is_Integer (T2)
        and then not Is_Opaque_Private_In_View (S, T2)
      then
         return Base_Type_Decl (T2);
      elsif Is_Integer (T1) and then Is_Universal_Int (S, T2)
        and then not Is_Opaque_Private_In_View (S, T1)
      then
         return Base_Type_Decl (T1);
      elsif Is_Universal_Real (S, T1) and then Is_Real (T2)
        and then not Is_Opaque_Private_In_View (S, T2)
      then
         return Base_Type_Decl (T2);
      elsif Is_Real (T1) and then Is_Universal_Real (S, T2)
        and then not Is_Opaque_Private_In_View (S, T1)
      then
         return Base_Type_Decl (T1);
      elsif Is_Universal_Access (S, T1) and then Is_Access (T2)
        and then not Is_Opaque_Private_In_View (S, T2)
      then
         return Base_Type_Decl (T2);
      elsif Is_Access (T1) and then Is_Universal_Access (S, T2)
        and then not Is_Opaque_Private_In_View (S, T1)
      then
         return Base_Type_Decl (T1);
      elsif Is_Universal_Access (S, T1) and then Is_Universal_Access (S, T2) then
         return S.Std.Univ_Access_Decl;
      elsif Same_Type_Decl (T1, T2) then
         if Is_Class_Wide (T1) or else Is_Opaque_Private_In_View (S, T1) then
            return Base_Type_Decl (T1);
         else
            return Full_Type_Decl (T1);
         end if;
      elsif Is_Tagged (T1) and then Is_Tagged (T2) then
         if Is_Class_Wide (T1) and then Is_Ancestor_Of (Specific_Type_Of (T1), Specific_Type_Of (T2)) then
            return T1;
         elsif Is_Class_Wide (T2) and then Is_Ancestor_Of (Specific_Type_Of (T2), Specific_Type_Of (T1)) then
            return T2;
         end if;
      end if;
      return Nil_Node_Id;
   end Common_Predef_Type;

   procedure Synthesize_Predefined_Ops
     (S              : Sem_Context;
      Op_K           : Operator_Kinds;
      Args           : List_Slice;
      Explicit_Cands : Node_Vecs.Vector;
      Out_I          : in out Interp_Vecs.Vector;
      Ignore_Hiding  : Boolean := False)
   is
      Num_A : constant Natural := List_Length (Args);

      -- RM 8.3(12, 15), 3.4(23): A predefined operator is hidden by any visible
      -- explicit or derived homograph declared in the same declarative region
      -- as one of its operand/result types.
      function Is_Hidden_Predef
        (Res_T  : Node_Id;
         Arg1_T : Node_Id;
         Arg2_T : Node_Id := Nil_Node_Id) return Boolean
      is
         B1 : Node_Id := Nil_Node_Id;
         B2 : Node_Id := Nil_Node_Id;
         BR : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (Arg1_T) then
            B1 := Base_Type_Decl (Arg1_T);
         end if;
         if Node_Valid (Arg2_T) then
            B2 := Base_Type_Decl (Arg2_T);
         end if;
         if Node_Valid (Res_T) then
            BR := Base_Type_Decl (Res_T);
         end if;
         if Node_Vecs.Is_Empty (Explicit_Cands) then
            return False;
         end if;
         -- RM 12.3(18), AI-00398: Inside a generic instance, an operator bound
         -- to a predefined operator in the template remains predefined (except
         -- tagged "=" / "/=" re-emergence per RM 12.5(11), 12.5.1(21)).
         if Ignore_Hiding
           and then not ((Op_K = An_Equal_Operator or else Op_K = A_Not_Equal_Operator)
                         and then Node_Valid (Arg1_T)
                         and then Is_Tagged (Arg1_T))
         then
            return False;
         end if;
         for It_29 in 1 .. Natural (Node_Vecs.Length (Explicit_Cands)) loop
            declare
               F_Def : constant Node_Id := Node_Vecs.Element (Explicit_Cands, It_29);
            begin
               declare
                  F_Decl : constant Node_Id := Decl_Of_Def_Name (F_Def);
               begin
                  if Node_Valid (F_Decl) and then not Get_Node (F_Decl).Is_Predefined then
                     declare
                        Formals : Formal_Vecs.Vector;
                        Ret_T   : constant Node_Id := Subp_Return_Type (S, F_Decl);
                     begin
                        Flatten_Formals (S, Subp_Params (F_Decl), Formals);
                        if Natural (Formal_Vecs.Length (Formals)) = Num_A
                          and then Node_Valid (Ret_T)
                          and then Same_Type_Decl (Ret_T, Res_T)
                          and then Same_Type_Decl (Formal_Vecs.Element (Formals, 1).Param_Type, Arg1_T)
                          and then (Num_A = 1
                                    or else Same_Type_Decl (Formal_Vecs.Element (Formals, 2).Param_Type, Arg2_T))
                        then
                           declare
                              F_Own : constant Node_Id := Get_Node (F_Decl).Parent;
                           begin
                              if Get_Node (F_Decl).Is_Part_Of_Implicit
                                or else (Get_Node (F_Decl).Decl_Kind = A_Function_Renaming_Declaration
                                         and then Get_Node (F_Decl).Is_Part_Of_Instance)
                                or else (Node_Valid (B1) and then Same_Decl_Region (F_Own, Get_Node (B1).Parent))
                                or else (Node_Valid (B2) and then Same_Decl_Region (F_Own, Get_Node (B2).Parent))
                                or else (Node_Valid (BR) and then Same_Decl_Region (F_Own, Get_Node (BR).Parent))
                              then
                                 return True;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end;
         end loop;
         return False;
      end Is_Hidden_Predef;

      procedure Emit_Synth_Op
        (Res_T   : Node_Id;
         Arg1_T  : Node_Id;
         Arg2_T  : Node_Id := Nil_Node_Id;
         Is_Univ : Boolean := False)
      is
      begin
         if Is_Hidden_Predef (Res_T, Arg1_T, Arg2_T) then
            return;
         end if;
         Add_Synth_Op (Out_I, Res_T, Arg1_T, Arg2_T, Is_Univ);
      end Emit_Synth_Op;

      -- RM 4.5.5(18): Universal-fixed "*" and "/" between any fixed-point and/or universal_real
      procedure Maybe_Emit_Univ_Fixed_Mul_Div (T1, T2 : Node_Id) is
         Has_Predef_UFix : Boolean := False;
      begin
         if ((Is_Fixed_Point (T1) and then not Is_Universal_Fixed (S, T1))
             or else Is_Universal_Real (S, T1))
           and then ((Is_Fixed_Point (T2) and then not Is_Universal_Fixed (S, T2))
                     or else Is_Universal_Real (S, T2))
           and then ((Is_Fixed_Point (T1) and then not Is_Universal_Fixed (S, T1))
                     or else (Is_Fixed_Point (T2) and then not Is_Universal_Fixed (S, T2)))
         then
            for It_30 in 1 .. Natural (Interp_Vecs.Length (Out_I)) loop
               declare
                  Ex : constant Interp := Interp_Vecs.Element (Out_I, It_30);
               begin
                  if Ex.Kind = IK_Call and then Ex.Is_Predefined
                    and then Is_Universal_Fixed (S, Ex.Result_Type)
                  then
                     Has_Predef_UFix := True;
                     exit;
                  end if;
               end;
            end loop;
            if not Has_Predef_UFix then
               Emit_Synth_Op
                 (S.Std.Univ_Fixed_Decl,
                  Base_Type_Decl (T1), Base_Type_Decl (T2),
                  Is_Univ => False);
            end if;
         end if;
      end Maybe_Emit_Univ_Fixed_Mul_Div;
   begin
      if Num_A = 1 then
         declare
            AR1     : constant Node_Rec := Get_Node (List_Item (Args, 1));
            A1_Node : constant Node_Id := AR1.C2;
            C1      : Interp_Vecs.Vector;
         begin
            -- RM 4.5(8): Predefined unary operator formal parameter name is RIGHT.
            if Node_Valid (AR1.C1)
              and then To_Lower (Name_Text (Get_Node (AR1.C1).Name)) /= "right"
            then
               return;
            end if;
            Collect_Interps (S, A1_Node, C1);
            for It_31 in 1 .. Natural (Interp_Vecs.Length (C1)) loop
               declare
                  I1 : constant Interp := Interp_Vecs.Element (C1, It_31);
               begin
                  declare
                     T : constant Node_Id := I1.Result_Type;
                  begin
                     if Node_Valid (T) and then Predefined_Ops_Visible (S, T) then
                        case Op_K is
                           when A_Plus_Operator | A_Unary_Plus_Operator
                              | A_Minus_Operator | A_Unary_Minus_Operator
                              | An_Abs_Operator
                           =>
                              if (Is_Numeric (T) and then not Is_Universal_Fixed (S, T))
                                or else Is_Universal_Int (S, T)
                                or else Is_Universal_Real (S, T)
                              then
                                 declare
                                    Op_T : Node_Id := Nil_Node_Id;
                                 begin
                                    if Is_Universal_Int (S, T) then
                                       Op_T := S.Std.Root_Int_Decl;
                                    elsif Is_Universal_Real (S, T) then
                                       Op_T := S.Std.Root_Real_Decl;
                                    else
                                       Op_T := Base_Type_Decl (T);
                                    end if;
                                    Emit_Synth_Op
                                      (Res_T   => Op_T,
                                       Arg1_T  => Op_T,
                                       Is_Univ => Is_Root_Pref_Type (S, Op_T));
                                 end;
                              end if;

                           when A_Not_Operator =>
                              if Is_Boolean_Type (S, T) or else Is_Modular_Integer (T)
                                or else (Is_Array (T) and then Array_Dimensions (T) = 1
                                         and then Comp_Full_View_Visible_For_Composite
                                                    (S, Full_Type_Decl (T), Array_Component_Type (T))
                                         and then Is_Boolean_Type (S, Array_Component_Type (T)))
                              then
                                 Emit_Synth_Op (Base_Type_Decl (T), Base_Type_Decl (T));
                              end if;

                           when others =>
                              null;
                        end case;
                     end if;
                  end;
               end;
            end loop;
         end;

      elsif Num_A = 2 then
         declare
            AR1     : constant Node_Rec := Get_Node (List_Item (Args, 1));
            AR2     : constant Node_Rec := Get_Node (List_Item (Args, 2));
            A1_Node : Node_Id := AR1.C2;
            A2_Node : Node_Id := AR2.C2;
            C1, C2  : Interp_Vecs.Vector;
         begin
            -- RM 4.5(8): Predefined binary operator formal parameter names are LEFT and RIGHT.
            if Node_Valid (AR1.C1) and then not Node_Valid (AR2.C1) then
               return; -- positional after named
            elsif not Node_Valid (AR1.C1) and then Node_Valid (AR2.C1) then
               if To_Lower (Name_Text (Get_Node (AR2.C1).Name)) /= "right" then
                  return;
               end if;
            elsif Node_Valid (AR1.C1) and then Node_Valid (AR2.C1) then
               declare
                  N1 : constant String := To_Lower (Name_Text (Get_Node (AR1.C1).Name));
                  N2 : constant String := To_Lower (Name_Text (Get_Node (AR2.C1).Name));
               begin
                  if N1 = "left" and then N2 = "right" then
                     A1_Node := AR1.C2;
                     A2_Node := AR2.C2;
                  elsif N1 = "right" and then N2 = "left" then
                     A1_Node := AR2.C2;
                     A2_Node := AR1.C2;
                  else
                     return;
                  end if;
               end;
            end if;

            Collect_Interps (S, A1_Node, C1);
            Collect_Interps (S, A2_Node, C2);

            for It_32 in 1 .. Natural (Interp_Vecs.Length (C1)) loop
               declare
                  I1 : constant Interp := Interp_Vecs.Element (C1, It_32);
               begin
                  for It_33 in 1 .. Natural (Interp_Vecs.Length (C2)) loop
                     declare
                        I2 : constant Interp := Interp_Vecs.Element (C2, It_33);
                     begin
                        declare
                           T1 : constant Node_Id := I1.Result_Type;
                           T2 : constant Node_Id := I2.Result_Type;
                           CT : constant Node_Id := Common_Predef_Type (S, T1, T2, A1_Node, A2_Node);
                        begin
                           case Op_K is
                              when An_Equal_Operator | A_Not_Equal_Operator =>
                                 if Node_Valid (CT) and then not Is_Limited_In_View (S, CT)
                                   and then Predefined_Ops_Visible (S, CT)
                                   and then (not Is_Universal_Access (S, CT)
                                             or else Is_Synthetic_Anon_Access (S, T1)
                                             or else Is_Synthetic_Anon_Access (S, T2))
                                 then
                                    Emit_Synth_Op
                                      (S.Std.Boolean_Decl, CT, CT,
                                       Is_Univ => Is_Root_Pref_Type (S, CT));
                                 elsif I1.Kind = IK_Aggregate and then Node_Valid (T2)
                                   and then not Is_Limited_In_View (S, T2)
                                   and then Aggregate_Can_Match_Type (S, A1_Node, T2)
                                   and then Predefined_Ops_Visible (S, T2)
                                 then
                                    Emit_Synth_Op (S.Std.Boolean_Decl, T2, T2);
                                 elsif I2.Kind = IK_Aggregate and then Node_Valid (T1)
                                   and then not Is_Limited_In_View (S, T1)
                                   and then Aggregate_Can_Match_Type (S, A2_Node, T1)
                                   and then Predefined_Ops_Visible (S, T1)
                                 then
                                    Emit_Synth_Op (S.Std.Boolean_Decl, T1, T1);
                                 end if;

                              when A_Less_Than_Operator | A_Less_Than_Or_Equal_Operator
                                 | A_Greater_Than_Operator | A_Greater_Than_Or_Equal_Operator
                              =>
                                 if Node_Valid (CT) and then not Is_Opaque_Private_In_View (S, CT)
                                   and then Predefined_Ops_Visible (S, CT)
                                 then
                                    if Is_Scalar (CT) or else Is_Universal_Int (S, CT)
                                      or else Is_Universal_Real (S, CT)
                                      or else (Is_Array (CT) and then Array_Dimensions (CT) = 1
                                               and then Comp_Full_View_Visible_For_Composite
                                                          (S, Full_Type_Decl (CT), Array_Component_Type (CT))
                                               and then Is_Discrete (Array_Component_Type (CT)))
                                    then
                                       Emit_Synth_Op
                                         (S.Std.Boolean_Decl, CT, CT,
                                          Is_Univ => Is_Root_Pref_Type (S, CT));
                                    end if;
                                 end if;

                              when A_Plus_Operator | A_Minus_Operator =>
                                 if Node_Valid (CT) and then Predefined_Ops_Visible (S, CT) then
                                    if (Is_Numeric (CT) and then not Is_Universal_Fixed (S, CT))
                                      or else Is_Universal_Int (S, CT)
                                      or else Is_Universal_Real (S, CT)
                                    then
                                       Emit_Synth_Op
                                         (CT, CT, CT,
                                          Is_Univ => Is_Root_Pref_Type (S, CT));
                                    end if;
                                 end if;

                              when A_Multiply_Operator =>
                                 if Node_Valid (CT) and then Predefined_Ops_Visible (S, CT) then
                                    if Is_Integer (CT) or else Is_Floating_Point (CT)
                                      or else Is_Universal_Int (S, CT)
                                      or else Is_Root_Real_Type (S, CT)
                                    then
                                       Emit_Synth_Op
                                         (CT, CT, CT,
                                          Is_Univ => Is_Root_Pref_Type (S, CT));
                                    end if;
                                 end if;
                                 -- Mixed root_real/root_integer & fixed-point multiplication (RM 4.5.5(14-19))
                                 if Node_Valid (T1) and then Node_Valid (T2) then
                                    if Is_Root_Int_Type (S, T1) and then Is_Root_Real_Type (S, T2) then
                                       Emit_Synth_Op
                                         (S.Std.Root_Real_Decl,
                                          S.Std.Root_Int_Decl, S.Std.Root_Real_Decl,
                                          Is_Univ => True);
                                    elsif Is_Root_Real_Type (S, T1) and then Is_Root_Int_Type (S, T2) then
                                       Emit_Synth_Op
                                         (S.Std.Root_Real_Decl,
                                          S.Std.Root_Real_Decl, S.Std.Root_Int_Decl,
                                          Is_Univ => True);
                                    elsif Is_Fixed_Point (T1)
                                      and then (Base_Type_Decl (T2) = S.Std.Integer_Decl
                                                or else Is_Universal_Int (S, T2))
                                      and then Predefined_Ops_Visible (S, T1)
                                    then
                                       Emit_Synth_Op
                                         (Base_Type_Decl (T1), Base_Type_Decl (T1),
                                          S.Std.Integer_Decl);
                                    elsif Is_Fixed_Point (T2)
                                      and then (Base_Type_Decl (T1) = S.Std.Integer_Decl
                                                or else Is_Universal_Int (S, T1))
                                      and then Predefined_Ops_Visible (S, T2)
                                    then
                                       Emit_Synth_Op
                                         (Base_Type_Decl (T2), S.Std.Integer_Decl,
                                          Base_Type_Decl (T2));
                                    else
                                       Maybe_Emit_Univ_Fixed_Mul_Div (T1, T2);
                                    end if;
                                 end if;

                              when A_Divide_Operator =>
                                 if Node_Valid (CT) and then Predefined_Ops_Visible (S, CT) then
                                    if Is_Integer (CT) or else Is_Floating_Point (CT)
                                      or else Is_Universal_Int (S, CT)
                                      or else Is_Root_Real_Type (S, CT)
                                    then
                                       Emit_Synth_Op
                                         (CT, CT, CT,
                                          Is_Univ => Is_Root_Pref_Type (S, CT));
                                    end if;
                                 end if;
                                 if Node_Valid (T1) and then Node_Valid (T2) then
                                    if Is_Root_Real_Type (S, T1) and then Is_Root_Int_Type (S, T2) then
                                       Emit_Synth_Op
                                         (S.Std.Root_Real_Decl,
                                          S.Std.Root_Real_Decl, S.Std.Root_Int_Decl,
                                          Is_Univ => True);
                                    elsif Is_Fixed_Point (T1)
                                      and then (Base_Type_Decl (T2) = S.Std.Integer_Decl
                                                or else Is_Universal_Int (S, T2))
                                      and then Predefined_Ops_Visible (S, T1)
                                    then
                                       Emit_Synth_Op
                                         (Base_Type_Decl (T1), Base_Type_Decl (T1),
                                          S.Std.Integer_Decl);
                                    else
                                       Maybe_Emit_Univ_Fixed_Mul_Div (T1, T2);
                                    end if;
                                 end if;

                              when A_Mod_Operator | A_Rem_Operator =>
                                 if Node_Valid (CT) and then Predefined_Ops_Visible (S, CT)
                                   and then (Is_Integer (CT) or else Is_Universal_Int (S, CT))
                                 then
                                    Emit_Synth_Op
                                      (CT, CT, CT,
                                       Is_Univ => Is_Root_Pref_Type (S, CT));
                                 end if;

                              when An_Exponentiate_Operator =>
                                 if Node_Valid (T1) and then Node_Valid (T2)
                                   and then (Base_Type_Decl (T2) = S.Std.Integer_Decl
                                             or else Is_Universal_Int (S, T2))
                                   and then Predefined_Ops_Visible (S, T1)
                                 then
                                    if Is_Integer (T1) or else Is_Universal_Int (S, T1) then
                                       Emit_Synth_Op
                                         (Base_Type_Decl (T1), Base_Type_Decl (T1),
                                          S.Std.Natural_Decl,
                                          Is_Univ => Is_Root_Pref_Type (S, T1));
                                    elsif Is_Floating_Point (T1) then
                                       Emit_Synth_Op
                                         (Base_Type_Decl (T1), Base_Type_Decl (T1),
                                          S.Std.Integer_Decl,
                                          Is_Univ => False);
                                    elsif Is_Root_Real_Type (S, T1) then
                                       -- RM 4.5.6(10): root_real ** Integer'Base returns root_real
                                       -- (non-universal, does NOT implicitly convert to fixed-point)
                                       Emit_Synth_Op
                                         (S.Std.Root_Real_Decl, S.Std.Root_Real_Decl,
                                          S.Std.Integer_Decl,
                                          Is_Univ => True);
                                    end if;
                                 end if;

                              when An_And_Operator | An_Or_Operator | An_Xor_Operator =>
                                 if Node_Valid (CT) and then Predefined_Ops_Visible (S, CT) then
                                    if Is_Boolean_Type (S, CT) or else Is_Modular_Integer (CT)
                                      or else (Is_Array (CT) and then Array_Dimensions (CT) = 1
                                               and then Comp_Full_View_Visible_For_Composite
                                                          (S, Full_Type_Decl (CT), Array_Component_Type (CT))
                                               and then Is_Boolean_Type (S, Array_Component_Type (CT)))
                                    then
                                       Emit_Synth_Op (CT, CT, CT);
                                    end if;
                                 end if;

                              when A_Concatenate_Operator =>
                                 -- RM 4.5.3(3): A & A, A & C, C & A, C & C for nonlimited 1D array type A
                                 if Node_Valid (T1) and then Is_Array (T1)
                                   and then Array_Dimensions (T1) = 1
                                   and then not Is_Limited_In_View (S, T1)
                                   and then Predefined_Ops_Visible (S, T1)
                                 then
                                    declare
                                       BT : constant Node_Id := Base_Type_Decl (T1);
                                       CT_Comp : constant Node_Id := Array_Component_Type (BT);
                                    begin
                                       if Node_Valid (T2)
                                         and then (Base_Type_Decl (T2) = BT
                                                   or else (Get_Node (A2_Node).Expr_Kind = A_String_Literal
                                                            and then Is_String_Type (S, BT)))
                                       then
                                          Emit_Synth_Op (BT, BT, BT);
                                       elsif Node_Valid (T2) and then Types_Match (S, T2, CT_Comp) then
                                          Emit_Synth_Op (BT, BT, CT_Comp);
                                       elsif I2.Kind = IK_Aggregate
                                         and then Aggregate_Can_Match_Type (S, A2_Node, BT)
                                       then
                                          Emit_Synth_Op (BT, BT, BT);
                                       end if;
                                    end;
                                 end if;

                                 if Node_Valid (T2) and then Is_Array (T2)
                                   and then Array_Dimensions (T2) = 1
                                   and then not Is_Limited_In_View (S, T2)
                                   and then Predefined_Ops_Visible (S, T2)
                                 then
                                    declare
                                       BT : constant Node_Id := Base_Type_Decl (T2);
                                       CT_Comp : constant Node_Id := Array_Component_Type (BT);
                                    begin
                                       if Node_Valid (T1) and then Types_Match (S, T1, CT_Comp) then
                                          Emit_Synth_Op (BT, CT_Comp, BT);
                                       elsif Get_Node (A1_Node).Expr_Kind = A_String_Literal
                                         and then Is_String_Type (S, BT)
                                       then
                                          Emit_Synth_Op (BT, BT, BT);
                                       elsif I1.Kind = IK_Aggregate
                                         and then Aggregate_Can_Match_Type (S, A1_Node, BT)
                                       then
                                          Emit_Synth_Op (BT, BT, BT);
                                       end if;
                                    end;
                                 end if;

                                 -- Character & Character -> String / Wide_String
                                 if Node_Valid (T1) and then Node_Valid (T2) then
                                    if Base_Type_Decl (T1) = S.Std.Character_Decl
                                      and then Base_Type_Decl (T2) = S.Std.Character_Decl
                                    then
                                       Emit_Synth_Op
                                         (S.Std.String_Decl,
                                          S.Std.Character_Decl, S.Std.Character_Decl);
                                    elsif Base_Type_Decl (T1) = S.Std.Wide_Char_Decl
                                      and then Base_Type_Decl (T2) = S.Std.Wide_Char_Decl
                                    then
                                       Emit_Synth_Op
                                         (S.Std.Wide_String_Decl,
                                          S.Std.Wide_Char_Decl, S.Std.Wide_Char_Decl);
                                    end if;
                                 end if;

                              when others =>
                                 null;
                           end case;
                        end;
                     end;
                  end loop;
               end;
            end loop;
         end;
      end if;
   end Synthesize_Predefined_Ops;

   -- =========================================================================
   -- Attribute Interpretation Helpers (Annex K)
   -- =========================================================================

   function Static_Dim_From_Designator (S : Sem_Context; Attr_Rec : Node_Rec) return Positive is
   begin
      if List_Length (Attr_Rec.L1) = 0 then
         return 1;
      end if;
      declare
         D_Node : constant Node_Id := List_Item (Attr_Rec.L1, 1);
         V      : Big_Int;
         Ok     : Boolean;
      begin
         if Node_Valid (D_Node) and then Get_Node (D_Node).Expr_Kind = An_Integer_Literal then
            Parse_Ada_Int (Name_Text (Get_Node (D_Node).Name), V, Ok);
            if Ok and then Fits_I64 (V) and then To_I64 (V) >= 1 then
               return Positive (To_I64 (V));
            end if;
         elsif Node_Valid (D_Node) and then Has_Sem (D_Node) then
            declare
               Info : constant Sem_Info_Rec := Get_Sem (S, D_Node);
            begin
               if Info.Has_Static_Val and then Info.Static_Val.Kind = SV_Int
                 and then Fits_I64 (Info.Static_Val.Int_Val)
                 and then To_I64 (Info.Static_Val.Int_Val) >= 1
               then
                  return Positive (To_I64 (Info.Static_Val.Int_Val));
               end if;
            end;
         end if;
      end;
      return 1;
   end Static_Dim_From_Designator;

   -- RM 3.7.2(3): Check whether type T supports the 'Constrained attribute
   -- (discriminated record/private/task/protected type, or generic formal private/derived type).
   function Type_Supports_Constrained (T : Node_Id) return Boolean is
      Cur : Node_Id := T;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind /= A_Declaration then
               exit;
            end if;
            if R.Decl_Kind = A_Formal_Type_Declaration
              and then Node_Valid (R.C2)
              and then (Get_Node (R.C2).Formal_Type_Kind = A_Formal_Private_Type_Definition or else Get_Node (R.C2).Formal_Type_Kind = A_Formal_Tagged_Private_Type_Definition or else Get_Node (R.C2).Formal_Type_Kind = A_Formal_Derived_Type_Definition)
            then
               return True;
            end if;
            if Node_Valid (R.C1)
              and then Get_Node (R.C1).Elem_Kind = A_Definition
              and then (Get_Node (R.C1).Def_Kind = A_Known_Discriminant_Part or else Get_Node (R.C1).Def_Kind = An_Unknown_Discriminant_Part)
            then
               return True;
            end if;
            if R.Decl_Kind = A_Subtype_Declaration then
               declare
                  Next : constant Node_Id := Base_Type_Decl (Cur);
               begin
                  exit when not Node_Valid (Next) or else Next = Cur;
                  Cur := Next;
               end;
            elsif (R.Decl_Kind = A_Private_Type_Declaration or else R.Decl_Kind = A_Private_Extension_Declaration) then
               -- RM 3.7.2(3), J.4(2): 'Constrained is defined for any private subtype/object
               return True;
            elsif Node_Valid (R.C2)
              and then Get_Node (R.C2).Elem_Kind = A_Definition
              and then Get_Node (R.C2).Def_Kind = A_Type_Definition
              and then (Get_Node (R.C2).Type_Kind = A_Derived_Type_Definition or else Get_Node (R.C2).Type_Kind = A_Derived_Record_Extension_Definition)
            then
               declare
                  Par_Ind : constant Node_Id := Get_Node (R.C2).C1;
                  Par_T   : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Par_Ind) then
                     Par_T := Get_Node (Par_Ind).Sem_Type;
                  end if;
                  exit when not Node_Valid (Par_T) or else Par_T = Cur;
                  Cur := Par_T;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Type_Supports_Constrained;

   procedure Collect_Attr_Interps
     (S     : Sem_Context;
      Expr  : Node_Id;
      Out_I : out Interp_Vecs.Vector)
   is
      R   : constant Node_Rec        := Get_Node (Expr);
      AK  : constant Attribute_Kinds := R.Attr_Kind;
      Dim : constant Positive        := Static_Dim_From_Designator (S, R);
   begin
      Interp_Vecs.Clear (Out_I);

      case AK is
         when A_First_Attribute | A_Last_Attribute | A_Range_Attribute =>
            -- Prefix can be a scalar subtype, array subtype, array expr, or access-to-array expr
            declare
               Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
            begin
               if Node_Valid (Sub_T) then
                  if Is_Scalar (Sub_T) and then List_Length (R.L1) = 0 then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                         Decl_Node   => Sub_T,
                         Result_Type => Base_Type_Decl (Sub_T),
                         Attr_Kind   => AK));
                  elsif Is_Array (Sub_T) then
                     declare
                        Idx_T : constant Node_Id := Array_Index_Type (Sub_T, Dim);
                     begin
                        if Node_Valid (Idx_T) then
                           Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                               Decl_Node   => Sub_T,
                               Result_Type => Base_Type_Decl (Idx_T),
                               Attr_Kind   => AK));
                        end if;
                     end;
                  end if;
               end if;
            end;

            -- Also try prefix as an array object / access-to-array expression
            declare
               P_Interps : Interp_Vecs.Vector;
            begin
               Collect_Interps (S, R.C1, P_Interps);
               for It_34 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                  declare
                     PI : constant Interp := Interp_Vecs.Element (P_Interps, It_34);
                  begin
                     declare
                        AT_Id : Node_Id := PI.Result_Type;
                        Deref : Boolean := False;
                     begin
                        if Is_Access_To_Object (AT_Id) then
                           AT_Id := Designated_Type (AT_Id);
                           Deref := True;
                        end if;
                        if Is_Array (AT_Id) and then Dim <= Array_Dimensions (AT_Id) then
                           declare
                              Idx_T : constant Node_Id := Array_Index_Type (AT_Id, Dim);
                           begin
                              if Node_Valid (Idx_T) then
                                 Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Attr,
                                     Prefix_Type   => PI.Result_Type,
                                     Result_Type   => Base_Type_Decl (Idx_T),
                                     Is_Impl_Deref => Deref,
                                     Attr_Kind     => AK));
                              end if;
                           end;
                        end if;
                     end;
                  end;
               end loop;
            end;

         when A_Length_Attribute =>
            -- RM 4.1.4(4), 3.6.2(9): Disambiguate prefix to array subtype or array / access-to-array expr
            declare
               Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
            begin
               if Node_Valid (Sub_T) and then Is_Array (Sub_T)
                 and then Dim <= Array_Dimensions (Sub_T)
               then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                      Decl_Node   => Sub_T,
                      Result_Type => S.Std.Univ_Int_Decl,
                      Attr_Kind   => AK));
               end if;
            end;

            declare
               P_Interps : Interp_Vecs.Vector;
            begin
               Collect_Interps (S, R.C1, P_Interps);
               for It_35 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                  declare
                     PI : constant Interp := Interp_Vecs.Element (P_Interps, It_35);
                  begin
                     declare
                        AT_Id : Node_Id := PI.Result_Type;
                        Deref : Boolean := False;
                     begin
                        if Is_Access_To_Object (AT_Id) then
                           AT_Id := Designated_Type (AT_Id);
                           Deref := True;
                        end if;
                        if Is_Array (AT_Id) and then Dim <= Array_Dimensions (AT_Id) then
                           Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Attr,
                               Prefix_Type   => PI.Result_Type,
                               Result_Type   => S.Std.Univ_Int_Decl,
                               Is_Impl_Deref => Deref,
                               Attr_Kind     => AK));
                        end if;
                     end;
                  end;
               end loop;
            end;

         when A_Width_Attribute | A_Wide_Width_Attribute
            | A_Modulus_Attribute
            | A_Size_Attribute | An_Alignment_Attribute
            | A_Component_Size_Attribute | A_Storage_Size_Attribute
            | A_Max_Size_In_Storage_Elements_Attribute
            | A_Digits_Attribute | A_Scale_Attribute
            | A_Fore_Attribute | An_Aft_Attribute
            | A_Position_Attribute | A_First_Bit_Attribute | A_Last_Bit_Attribute
            | A_Count_Attribute
            | A_Machine_Radix_Attribute | A_Machine_Mantissa_Attribute
            | A_Machine_Emax_Attribute | A_Machine_Emin_Attribute
            | A_Model_Mantissa_Attribute | A_Model_Emin_Attribute
            | A_Partition_ID_Attribute
         =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Univ_Int_Decl,
                Attr_Kind   => AK));

         when A_Delta_Attribute | A_Small_Attribute
            | A_Model_Epsilon_Attribute | A_Model_Small_Attribute
            | A_Safe_First_Attribute | A_Safe_Last_Attribute
         =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Univ_Real_Decl,
                Attr_Kind   => AK));

         when A_Constrained_Attribute =>
            -- RM 4.1.4(4), 3.7.2(3): Disambiguate prefix to discriminated/private/formal object
            declare
               P_Interps : Interp_Vecs.Vector;
            begin
               Collect_Interps (S, R.C1, P_Interps);
               for It_36 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                  declare
                     PI : constant Interp := Interp_Vecs.Element (P_Interps, It_36);
                  begin
                     declare
                        OT    : Node_Id := PI.Result_Type;
                        Deref : Boolean := False;
                     begin
                        if Is_Access_To_Object (OT) then
                           OT    := Designated_Type (OT);
                           Deref := True;
                        end if;
                        if Node_Valid (OT) and then Type_Supports_Constrained (OT) then
                           Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Attr,
                               Prefix_Type   => PI.Result_Type,
                               Result_Type   => S.Std.Boolean_Decl,
                               Is_Impl_Deref => Deref,
                               Attr_Kind     => AK));
                        end if;
                     end;
                  end;
               end loop;
            end;

            if Interp_Vecs.Is_Empty (Out_I) then
               -- Preserve subtype-mark / fallback handling so Commit_Attr_Ref can report cleanly
               declare
                  Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
               begin
                  if Node_Valid (Sub_T) and then Type_Supports_Constrained (Sub_T) then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                         Decl_Node   => Sub_T,
                         Result_Type => S.Std.Boolean_Decl,
                         Attr_Kind   => AK));
                  end if;
               end;
            end if;

         when A_Callable_Attribute | A_Terminated_Attribute
            | A_Definite_Attribute
            | A_Valid_Attribute
            | A_Denorm_Attribute | A_Machine_Overflows_Attribute
            | A_Machine_Rounds_Attribute | A_Signed_Zeros_Attribute
         =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Boolean_Decl,
                Attr_Kind   => AK));

         when An_External_Tag_Attribute | A_Version_Attribute | A_Body_Version_Attribute =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.String_Decl,
                Attr_Kind   => AK));

         when A_Tag_Attribute =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Ada_Tag,
                Attr_Kind   => AK));

         when An_Address_Attribute =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.System_Address,
                Attr_Kind   => AK));

         when An_Identity_Attribute =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Ada_Exc_Id,
                Attr_Kind   => AK));

         when An_Access_Attribute | An_Unchecked_Access_Attribute =>
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Univ_Access_Decl,
                Attr_Kind   => AK));

         when A_Base_Attribute =>
            declare
               T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
            begin
               if Node_Valid (T) and then Is_Scalar (T) then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                      Decl_Node   => T,
                      Result_Type => Base_Type_Decl (T),
                      Attr_Kind   => AK));
               end if;
            end;

         when A_Class_Attribute =>
            declare
               T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
            begin
               if Node_Valid (T) and then Is_Tagged (T) then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Attr,
                      Decl_Node     => T,
                      Result_Type   => T,
                      Is_Class_Wide => True,
                      Attr_Kind     => AK));
               end if;
            end;

         when A_Bit_Order_Attribute =>
            -- RM 13.5.3(3-4): S'Bit_Order yields a value of type System.Bit_Order
            declare
               Sys_U : constant Unit_Id := Find_Unit (S.Ctx, "System", Want_Body => False);
               BO_T  : Node_Id := Nil_Node_Id;
            begin
               if Unit_Valid (Sys_U) and then Node_Valid (Get_Unit (Sys_U).Unit_Decl) then
                  declare
                     Vec_37 : constant Node_Vecs.Vector := Lookup_Selected (S, Get_Unit (Sys_U).Unit_Decl, Intern_Lower ("bit_order"));
                  begin
                     for It_37 in 1 .. Natural (Node_Vecs.Length (Vec_37)) loop
                        declare
                           C : constant Node_Id := Node_Vecs.Element (Vec_37, It_37);
                        begin
                           declare
                              CD : constant Node_Id := Decl_Of_Def_Name (C);
                           begin
                              if Is_Type_Decl_Node (CD) then
                                 BO_T := CD;
                                 exit;
                              end if;
                           end;
                        end;
                     end loop;
                  end;
               end if;
               if Node_Valid (BO_T) then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                      Result_Type => BO_T,
                      Attr_Kind   => AK));
               end if;
            end;

         when A_Storage_Pool_Attribute =>
            -- RM 13.11(13): T'Storage_Pool denotes the storage pool object of access type T,
            -- of type System.Storage_Pools.Root_Storage_Pool'Class.
            declare
               T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
            begin
               if Node_Valid (T) and then Is_Access_To_Object (T) then
                  declare
                     SP_U : constant Unit_Id :=
                       Find_Unit (S.Ctx, "System.Storage_Pools", Want_Body => False);
                     RSP  : Node_Id := Nil_Node_Id;
                  begin
                     if Unit_Valid (SP_U) and then Node_Valid (Get_Unit (SP_U).Unit_Decl) then
                        declare
                           Vec_38 : constant Node_Vecs.Vector := Lookup_Selected (S, Get_Unit (SP_U).Unit_Decl, Intern_Lower ("root_storage_pool"));
                        begin
                           for It_38 in 1 .. Natural (Node_Vecs.Length (Vec_38)) loop
                              declare
                                 C : constant Node_Id := Node_Vecs.Element (Vec_38, It_38);
                              begin
                                 declare
                                    CD : constant Node_Id := Decl_Of_Def_Name (C);
                                 begin
                                    if Node_Valid (CD) and then Is_Tagged (CD) then
                                       RSP := CD;
                                       exit;
                                    end if;
                                 end;
                              end;
                           end loop;
                        end;
                     end if;
                     if Node_Valid (RSP) then
                        Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Attr,
                            Decl_Node     => T,
                            Result_Type   => RSP,
                            Is_Class_Wide => True,
                            Attr_Kind     => AK));
                     end if;
                  end;
               end if;
            end;

         when An_Unknown_Attribute =>
            declare
               Attr_Low_U : Unbounded_String;
            begin
               if Node_Valid (R.C2) then
                  Attr_Low_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (R.C2).Name)));
               end if;
               declare
                  Attr_Low : constant String := To_String (Attr_Low_U);
               begin
                  if Attr_Low = "small"
                    or else Attr_Low = "epsilon"
                    or else Attr_Low = "large"
                    or else Attr_Low = "safe_large"
                 or else Attr_Low = "safe_small"
               then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                      Result_Type => S.Std.Univ_Real_Decl,
                      Attr_Kind   => AK));
               elsif Attr_Low = "mantissa"
                 or else Attr_Low = "emax"
                 or else Attr_Low = "safe_emax"
               then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                      Result_Type => S.Std.Univ_Int_Decl,
                      Attr_Kind   => AK));
               elsif Attr_Low = "mod" then
                  declare
                     Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
                  begin
                     if Node_Valid (Sub_T) and then Is_Modular_Integer (Sub_T) then
                        Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                            Decl_Node   => Sub_T,
                            Result_Type => Base_Type_Decl (Sub_T),
                            Attr_Kind   => AK));
                     end if;
                  end;
               end if;
               -- Unrecognized attributes intentionally produce no interpretations (RM 4.1.4)
               end;
            end;

         when others =>
            -- Fallback for implementation-defined / other known ASIS attributes
            Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr,
                Result_Type => S.Std.Univ_Int_Decl,
                Attr_Kind   => AK));
      end case;
   end Collect_Attr_Interps;

   procedure Collect_Attr_Call_Interps
     (S         : Sem_Context;
      Attr_Node : Node_Id;
      Args      : List_Slice;
      Out_I     : in out Interp_Vecs.Vector)
   is
      AR    : constant Node_Rec        := Get_Node (Attr_Node);
      AK    : constant Attribute_Kinds := AR.Attr_Kind;
      Sub_T : constant Node_Id         := Try_Lookup_Subtype_Mark (S, AR.C1);
      Num_A : constant Natural         := List_Length (Args);
   begin
      if not Node_Valid (Sub_T) then
         return;
      end if;

      case AK is
         when A_Pos_Attribute =>
            if Is_Discrete (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => S.Std.Univ_Int_Decl,
                   Attr_Kind   => AK));
            end if;

         when A_Val_Attribute =>
            if Is_Discrete (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when An_Image_Attribute =>
            if Is_Scalar (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => S.Std.String_Decl,
                   Attr_Kind   => AK));
            end if;

         when A_Wide_Image_Attribute =>
            if Is_Scalar (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => S.Std.Wide_String_Decl,
                   Attr_Kind   => AK));
            end if;

         when A_Value_Attribute | A_Wide_Value_Attribute =>
            if Is_Scalar (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when A_Pred_Attribute | A_Succ_Attribute =>
            if Is_Scalar (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when A_Min_Attribute | A_Max_Attribute =>
            if Is_Scalar (Sub_T) and then Num_A = 2 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when A_Modulus_Attribute =>
            -- T'Mod(X) (parser may classify 'Mod as A_Modulus_Attribute or A_Mod_Attribute)
            if Is_Modular_Integer (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when A_Floor_Attribute | A_Ceiling_Attribute
            | A_Truncation_Attribute | A_Rounding_Attribute
            | An_Unbiased_Rounding_Attribute
            | A_Machine_Attribute | A_Model_Attribute | A_Fraction_Attribute
         =>
            if Is_Floating_Point (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when A_Remainder_Attribute | An_Adjacent_Attribute | A_Copy_Sign_Attribute
            | A_Compose_Attribute | A_Scaling_Attribute | A_Leading_Part_Attribute
         =>
            if Is_Floating_Point (Sub_T) and then Num_A = 2 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when An_Exponent_Attribute =>
            if Is_Floating_Point (Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => S.Std.Univ_Int_Decl,
                   Attr_Kind   => AK));
            end if;

         when A_Round_Attribute =>
            if Is_Decimal_Fixed (S, Sub_T) and then Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => AK));
            end if;

         when An_Input_Attribute =>
            if Num_A = 1 then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Sub_T,
                   Attr_Kind   => AK));
            end if;

         when others =>
            -- Check for 'Mod written as An_Unknown_Attribute / An_Implementation_Defined_Attribute
            if Node_Valid (AR.C2) and then To_Lower (Name_Text (Get_Node (AR.C2).Name)) = "mod"
              and then Is_Modular_Integer (Sub_T) and then Num_A = 1
            then
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Attr_Call,
                   Decl_Node   => Sub_T,
                   Result_Type => Base_Type_Decl (Sub_T),
                   Attr_Kind   => A_Modulus_Attribute));
            end if;
      end case;
   end Collect_Attr_Call_Interps;

   -- =========================================================================
   -- Pass 1: Bottom-Up Candidate Collection (RM 8.6)
   -- =========================================================================

   procedure Add_Decl_Value_Interps
     (S            : Sem_Context;
      Def          : Node_Id;
      Prefix_Def   : Node_Id := Nil_Node_Id;
      Prefix_Type  : Node_Id := Nil_Node_Id;
      Impl_Deref   : Boolean := False;
      Out_I        : in out Interp_Vecs.Vector)
   is
      Decl : constant Node_Id := Decl_Of_Def_Name (Def);
   begin
      if not Node_Valid (Decl) then
         return;
      end if;

      declare
         DR : constant Node_Rec := Get_Node (Decl);
      begin
         if DR.Elem_Kind /= A_Declaration then
            return;
         end if;

         if DR.Decl_Kind = An_Enumeration_Literal_Specification
           or else Is_Object_Decl (Decl)
           or else (DR.Decl_Kind = An_Integer_Number_Declaration or else DR.Decl_Kind = A_Real_Number_Declaration)
         then
            declare
               T : constant Node_Id := Decl_Type (S, Decl);
            begin
               if Node_Valid (T) then
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Entity,
                      Def_Node      => Def,
                      Decl_Node     => Decl,
                      Result_Type   => T,
                      Prefix_Def    => Prefix_Def,
                      Prefix_Type   => Prefix_Type,
                      Is_Impl_Deref => Impl_Deref,
                      Is_Class_Wide => Is_Class_Wide (T)));
               end if;
            end;

         elsif Is_Callable_Function_In_Ctx (S, Decl) then
            if All_Params_Defaulted (S, Decl) then
               declare
                  Ret_T : constant Node_Id := Subp_Return_Type (S, Decl);
               begin
                  if Node_Valid (Ret_T) then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Entity,
                         Def_Node      => Def,
                         Decl_Node     => Decl,
                         Result_Type   => Ret_T,
                         Prefix_Def    => Prefix_Def,
                         Prefix_Type   => Prefix_Type,
                         Is_Paramless  => True,
                         Is_Predefined => DR.Is_Predefined,
                         Is_Impl_Deref => Impl_Deref,
                         Is_Class_Wide => Is_Class_Wide (Ret_T)));
                  end if;
               end;
            end if;

         elsif Is_Type_Decl_Node (Decl)
           and then Node_Valid (Enclosing_Current_Instance_Type (S, Decl))
         then
            -- RM 8.6(17): Within a record/task/protected type declaration, the type
            -- name denotes the current instance of the type.
            Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Entity,
                Def_Node      => Def,
                Decl_Node     => Decl,
                Result_Type   => Decl,
                Prefix_Def    => Prefix_Def,
                Prefix_Type   => Prefix_Type,
                Is_Impl_Deref => Impl_Deref,
                Is_Class_Wide => False));
         end if;
      end;
   end Add_Decl_Value_Interps;

   procedure Collect_Call_Target_Funcs
     (S      : Sem_Context;
      Prefix : Node_Id;
      Defs   : out Node_Vecs.Vector)
   is
      PR : constant Node_Rec := Get_Node (Prefix);
   begin
      Node_Vecs.Clear (Defs);
      if PR.Elem_Kind /= An_Expression then
         return;
      end if;

      case PR.Expr_Kind is
         when An_Identifier =>
            -- RM 12.3(11): Inside a generic instance, a free function call name
            -- that resolved in the generic template to a non-predefined, non-inherited,
            -- non-formal function declared outside the generic template retains that
            -- static binding (not hijacked by a homograph at the instantiation site).
            if PR.Is_Part_Of_Instance and then Node_Valid (PR.Sem_Inst_From) then
               declare
                  Orig_R   : constant Node_Rec := Get_Node (PR.Sem_Inst_From);
                  Orig_Def : constant Node_Id  := Orig_R.Sem_Def;
                  Orig_D   : constant Node_Id  := Orig_R.Sem_Decl;
               begin
                  if Node_Valid (Orig_Def) and then Node_Valid (Orig_D)
                    and then Is_Callable_Function_In_Ctx (S, Orig_D)
                    and then not Get_Node (Orig_D).Is_Predefined
                    and then not Get_Node (Orig_D).Is_Part_Of_Inherited
                    and then Get_Node (Orig_D).Decl_Kind /= A_Formal_Function_Declaration
                    and then not Is_Declared_In_Generic_Template (S, Orig_D)
                  then
                     Node_Vecs.Append (Defs, Orig_Def);
                     return;
                  end if;
               end;
            end if;
            declare
               Found : constant Node_Vecs.Vector :=
                 Lookup_Direct (S, Lower_Name (Prefix), Allow_Ops => False);
            begin
               for It_39 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                  declare
                     D : constant Node_Id := Node_Vecs.Element (Found, It_39);
                  begin
                     if Is_Callable_Function_In_Ctx (S, Decl_Of_Def_Name (D)) then
                        Node_Vecs.Append (Defs, D);
                     end if;
                  end;
               end loop;
            end;

         when An_Operator_Symbol =>
            declare
               Found : constant Node_Vecs.Vector :=
                 Lookup_Direct (S, Lower_Name (Prefix), Allow_Ops => True);
            begin
               for It_40 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                  declare
                     D : constant Node_Id := Node_Vecs.Element (Found, It_40);
                  begin
                     if Is_Callable_Function_Decl (Decl_Of_Def_Name (D)) then
                        Node_Vecs.Append (Defs, D);
                     end if;
                  end;
               end loop;

               -- RM 6.6(6): user-defined "=" returning Boolean implicitly defines "/="
               if Op_Kind_From_Node (Prefix) = A_Not_Equal_Operator then
                  declare
                     Eq_Found : constant Node_Vecs.Vector :=
                       Lookup_Direct (S, Intern_Lower ("""="""), Allow_Ops => True);
                  begin
                     for It_41 in 1 .. Natural (Node_Vecs.Length (Eq_Found)) loop
                        declare
                           D : constant Node_Id := Node_Vecs.Element (Eq_Found, It_41);
                        begin
                           declare
                              Decl    : constant Node_Id := Decl_Of_Def_Name (D);
                              Covered : Boolean := False;
                           begin
                              if Is_Callable_Function_Decl (Decl)
                                and then not Get_Node (Decl).Is_Predefined
                                and then Is_Boolean_Type (S, Subp_Return_Type (S, Decl))
                              then
                                 for It_42 in 1 .. Natural (Node_Vecs.Length (Defs)) loop
                                    declare
                                       Ex_D : constant Node_Id := Node_Vecs.Element (Defs, It_42);
                                    begin
                                       declare
                                          Ex_Decl : constant Node_Id := Decl_Of_Def_Name (Ex_D);
                                       begin
                                          if Node_Valid (Ex_Decl)
                                            and then ((Get_Node (Ex_Decl).Is_Implicit_Neq
                                                       and then Get_Node (Ex_Decl).Sem_Extra = Decl)
                                                      or else (not Get_Node (Ex_Decl).Is_Predefined
                                                               and then Profiles_Conform
                                                                 (S, Ex_Decl, Decl, Conf_Type)))
                                          then
                                             Covered := True;
                                             exit;
                                          end if;
                                       end;
                                    end;
                                 end loop;
                                 if not Covered then
                                    Node_Vecs.Append (Defs, D);
                                 end if;
                              end if;
                           end;
                        end;
                     end loop;
                  end;
               end if;
            end;

         when A_Selected_Component =>
            -- 1. Expanded name from package / enclosing scope (RM 4.1.3(13))
            declare
               Scope_Owners : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, PR.C1);
            begin
               if not Node_Vecs.Is_Empty (Scope_Owners) and then Node_Valid (PR.C2) then
                  for It_43 in 1 .. Natural (Node_Vecs.Length (Scope_Owners)) loop
                     declare
                        Scope_Owner : constant Node_Id := Node_Vecs.Element (Scope_Owners, It_43);
                     begin
                        declare
                           Found : constant Node_Vecs.Vector :=
                             Lookup_Selected
                               (S, Scope_Owner, Lower_Name (PR.C2),
                                Include_Priv => Can_See_Private_Part (S, Scope_Owner));
                        begin
                           for It_44 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                              declare
                                 D : constant Node_Id := Node_Vecs.Element (Found, It_44);
                              begin
                                 if Is_Callable_Function_Decl (Decl_Of_Def_Name (D)) then
                                    Node_Vecs.Append (Defs, D);
                                 end if;
                              end;
                           end loop;
                        end;
                     end;
                  end loop;
                  if not Node_Vecs.Is_Empty (Defs) then
                     return;
                  end if;
               end if;
            end;

            -- 2. Protected function selected on a protected object (or access-to-protected)
            declare
               P_Interps : Interp_Vecs.Vector;
            begin
               Collect_Interps (S, PR.C1, P_Interps);
               for It_45 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                  declare
                     PI : constant Interp := Interp_Vecs.Element (P_Interps, It_45);
                  begin
                     declare
                        OT : Node_Id := PI.Result_Type;
                     begin
                        if Is_Access_To_Object (OT) then
                           OT := Designated_Type (OT);
                        end if;
                        if Is_Protected_Type (OT) then
                           declare
                              Members : constant Node_Vecs.Vector :=
                                Lookup_Member_In_Type (S, OT, Lower_Name (PR.C2));
                           begin
                              for It_46 in 1 .. Natural (Node_Vecs.Length (Members)) loop
                                 declare
                                    D : constant Node_Id := Node_Vecs.Element (Members, It_46);
                                 begin
                                    if Is_Callable_Function_Decl (Decl_Of_Def_Name (D)) then
                                       Node_Vecs.Append (Defs, D);
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end;
               end loop;
            end;

         when others =>
            null;
      end case;
   end Collect_Call_Target_Funcs;

   procedure Collect_Interps_Uncached
     (S     : Sem_Context;
      Expr  : Node_Id;
      Out_I : out Interp_Vecs.Vector)
   is
   begin
      Interp_Vecs.Clear (Out_I);
      if not Node_Valid (Expr) then
         return;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind /= An_Expression then
            return;
         end if;

         case R.Expr_Kind is
            when An_Integer_Literal =>
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                   Result_Type => S.Std.Univ_Int_Decl));

            when A_Real_Literal =>
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                   Result_Type => S.Std.Univ_Real_Decl));

            when A_Null_Literal =>
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                   Result_Type => S.Std.Univ_Access_Decl));

            when A_String_Literal =>
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                   Result_Type => S.Std.String_Decl));

            when A_Character_Literal =>
               declare
                  Exact_Img : constant String := Name_Text (R.Name);
                  Found     : constant Node_Vecs.Vector :=
                    Lookup_Direct (S, R.Name, Allow_Ops => False);
                  Has_Char  : Boolean := False;
                  Has_Wide  : Boolean := False;

                  procedure Try_Enum_Type (T : Node_Id) is
                     BT      : Node_Id;
                     Lit_Def : Node_Id;
                  begin
                     if not Node_Valid (T) or else not Is_Enumeration (T) then
                        return;
                     end if;
                     BT := Base_Type_Decl (T);
                     if not Node_Valid (BT) then
                        return;
                     end if;
                     for It_47 in 1 .. Natural (Interp_Vecs.Length (Out_I)) loop
                        declare
                           Ex : constant Interp := Interp_Vecs.Element (Out_I, It_47);
                        begin
                           if Ex.Kind = IK_Literal
                             and then Same_Type_Decl (Ex.Result_Type, BT)
                           then
                              return;
                           end if;
                        end;
                     end loop;
                     Lit_Def := Find_Char_Literal_In_Type (BT, Exact_Img);
                     if Node_Valid (Lit_Def) then
                        if BT = S.Std.Character_Decl then
                           Has_Char := True;
                        elsif BT = S.Std.Wide_Char_Decl then
                           Has_Wide := True;
                        end if;
                        Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                            Def_Node    => Lit_Def,
                            Decl_Node   => Decl_Of_Def_Name (Lit_Def),
                            Result_Type => BT));
                     end if;
                  end Try_Enum_Type;

                  procedure Scan_Decl_Map (M : Name_Nodes_Maps.Map) is
                     Pos : Name_Nodes_Maps.Cursor := Name_Nodes_Maps.First (M);
                  begin
                     while Name_Nodes_Maps.Has_Element (Pos) loop
                        declare
                           Vec_48 : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
                        begin
                           for It_48 in 1 .. Natural (Node_Vecs.Length (Vec_48)) loop
                              declare
                                 Def : constant Node_Id := Node_Vecs.Element (Vec_48, It_48);
                              begin
                                 declare
                                    D : constant Node_Id := Decl_Of_Def_Name (Def);
                                 begin
                                    if Is_Type_Decl_Node (D) and then Is_Enumeration (D) then
                                       Try_Enum_Type (D);
                                    end if;
                                 end;
                              end;
                           end loop;
                        end;
                        Name_Nodes_Maps.Next (Pos);
                     end loop;
                  end Scan_Decl_Map;
               begin
                  for It_49 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                     declare
                        Def : constant Node_Id := Node_Vecs.Element (Found, It_49);
                     begin
                        if Name_Text (Get_Node (Def).Name) = Exact_Img then
                           declare
                              D : constant Node_Id := Decl_Of_Def_Name (Def);
                              T : constant Node_Id := Decl_Type (S, D);
                           begin
                              if Node_Valid (T) then
                                 if Base_Type_Decl (T) = S.Std.Character_Decl then
                                    Has_Char := True;
                                 elsif Base_Type_Decl (T) = S.Std.Wide_Char_Decl then
                                    Has_Wide := True;
                                 end if;
                                 Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                                     Def_Node    => Def,
                                     Decl_Node   => D,
                                     Result_Type => T));
                              end if;
                           end;
                        end if;
                     end;
                  end loop;

                  -- Also scan visible scopes, used packages, and used types for
                  -- enumeration types declaring a matching defining character literal (RM 3.5.1)
                  for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                     declare
                        Sc_Ref : constant Scope_Rec :=
                          Scope_Vecs.Element (S.Scopes, I);
                     begin
                        Scan_Decl_Map (Sc_Ref.Decls);
                        for It_50 in 1 .. Natural (Node_Vecs.Length (Sc_Ref.Used_Pkgs)) loop
                           declare
                              UP : constant Node_Id := Node_Vecs.Element (Sc_Ref.Used_Pkgs, It_50);
                           begin
                              declare
                                 Real_P : constant Node_Id := Resolve_Owner (S, UP);
                                 OPos   : constant Owner_Sym_Maps.Cursor :=
                                   Owner_Sym_Maps.Find (S.Vis_Syms, Real_P);
                              begin
                                 if Owner_Sym_Maps.Has_Element (OPos) then
                                    Scan_Decl_Map (Owner_Sym_Maps.Element (OPos));
                                 end if;
                              end;
                           end;
                        end loop;
                        for It_51 in 1 .. Natural (Node_Vecs.Length (Sc_Ref.Used_Types)) loop
                           declare
                              UT : constant Node_Id := Node_Vecs.Element (Sc_Ref.Used_Types, It_51);
                           begin
                              if Is_Enumeration (UT) then
                                 Try_Enum_Type (UT);
                              end if;
                           end;
                        end loop;
                     end;
                  end loop;

                  if not Has_Char and then Node_Valid (S.Std.Character_Decl) then
                     declare
                        CD : constant Node_Id :=
                          Find_Char_Literal_In_Type (S.Std.Character_Decl, Exact_Img);
                        CD_Decl : Node_Id := Nil_Node_Id;
                     begin
                        if Node_Valid (CD) then
                           CD_Decl := Decl_Of_Def_Name (CD);
                        end if;
                        Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                            Def_Node    => CD,
                            Decl_Node   => CD_Decl,
                            Result_Type => S.Std.Character_Decl));
                     end;
                  end if;
                  if not Has_Wide and then Node_Valid (S.Std.Wide_Char_Decl) then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                         Result_Type => S.Std.Wide_Char_Decl));
                  end if;
               end;

            when An_Identifier | An_Enumeration_Literal =>
               -- RM 12.3(11): A free identifier in a generic unit that resolved to an
               -- outer non-overloadable object/number declaration outside the generic
               -- template must keep denoting that same outer entity in instantiations,
               -- even if a same-named declaration exists at the instantiation site.
               if R.Is_Part_Of_Instance and then Node_Valid (R.Sem_Inst_From) then
                  declare
                     Orig_R   : constant Node_Rec := Get_Node (R.Sem_Inst_From);
                     Orig_Def : constant Node_Id  := Orig_R.Sem_Def;
                     Orig_D   : constant Node_Id  := Orig_R.Sem_Decl;
                  begin
                     if Node_Valid (Orig_Def) and then Node_Valid (Orig_D)
                       and then Get_Node (Orig_D).Elem_Kind = A_Declaration
                       and then (Get_Node (Orig_D).Decl_Kind = A_Variable_Declaration or else Get_Node (Orig_D).Decl_Kind = A_Constant_Declaration or else Get_Node (Orig_D).Decl_Kind = A_Deferred_Constant_Declaration or else Get_Node (Orig_D).Decl_Kind = An_Integer_Number_Declaration or else Get_Node (Orig_D).Decl_Kind = A_Real_Number_Declaration)
                       and then not Is_Declared_In_Generic_Template (S, Orig_D)
                     then
                        Add_Decl_Value_Interps (S, Orig_Def, Out_I => Out_I);
                        if not Interp_Vecs.Is_Empty (Out_I) then
                           return;
                        end if;
                     end if;
                  end;
               end if;
               declare
                  Found : constant Node_Vecs.Vector :=
                    Lookup_Direct (S, Lower_Name (Expr), Allow_Ops => False);
               begin
                  for It_52 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                     declare
                        Def : constant Node_Id := Node_Vecs.Element (Found, It_52);
                     begin
                        Add_Decl_Value_Interps (S, Def, Out_I => Out_I);
                     end;
                  end loop;
               end;

            when An_Operator_Symbol =>
               null; -- Only valid as prefix of call, renaming, or 'Access

            when An_Explicit_Dereference =>
               declare
                  P_Interps : Interp_Vecs.Vector;
               begin
                  Collect_Interps (S, R.C1, P_Interps);
                  for It_53 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                     declare
                        PI : constant Interp := Interp_Vecs.Element (P_Interps, It_53);
                     begin
                        if Is_Access_To_Object (PI.Result_Type) then
                           declare
                              DT : constant Node_Id := Designated_Type (PI.Result_Type);
                           begin
                              if Node_Valid (DT) then
                                 Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Deref,
                                     Prefix_Type   => PI.Result_Type,
                                     Result_Type   => DT,
                                     Is_Class_Wide => Is_Class_Wide (DT)));
                              end if;
                           end;
                        elsif Is_Access_To_Subprogram (PI.Result_Type)
                          and then All_Params_Defaulted (S, PI.Result_Type)
                        then
                           declare
                              Ret_T : constant Node_Id := Subp_Return_Type (S, PI.Result_Type);
                           begin
                              if Node_Valid (Ret_T) then
                                 Interp_Vecs.Append (Out_I, Make_Interp (Kind         => IK_Deref,
                                     Prefix_Type  => PI.Result_Type,
                                     Result_Type  => Ret_T,
                                     Is_Paramless => True));
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end;

            when A_Selected_Component =>
               -- Case A: Expanded name (Pkg.Item or Enclosing_Scope.Item, RM 4.1.3(13))
               declare
                  Scope_Owners : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, R.C1);
               begin
                  if not Node_Vecs.Is_Empty (Scope_Owners) and then Node_Valid (R.C2) then
                     declare
                        Sel_R   : constant Node_Rec := Get_Node (R.C2);
                        Sel_Key : Name_Id := Nil_Name_Id;
                     begin
                        if Sel_R.Expr_Kind = A_Character_Literal then
                           Sel_Key := Sel_R.Name;
                        else
                           Sel_Key := Lower_Name (R.C2);
                        end if;
                        for It_54 in 1 .. Natural (Node_Vecs.Length (Scope_Owners)) loop
                           declare
                              Scope_Owner : constant Node_Id := Node_Vecs.Element (Scope_Owners, It_54);
                           begin
                              declare
                                 Found : constant Node_Vecs.Vector :=
                                   Lookup_Selected
                                     (S, Scope_Owner, Sel_Key,
                                      Include_Priv => Can_See_Private_Part (S, Scope_Owner));
                              begin
                                 for It_55 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                                    declare
                                       Def : constant Node_Id := Node_Vecs.Element (Found, It_55);
                                    begin
                                       if Sel_R.Expr_Kind /= A_Character_Literal
                                         or else Name_Text (Get_Node (Def).Name) = Name_Text (Sel_R.Name)
                                       then
                                          Add_Decl_Value_Interps
                                            (S, Def, Prefix_Def => Scope_Owner, Out_I => Out_I);
                                       end if;
                                    end;
                                 end loop;
                              end;

                              -- Standard.'A' character literal
                              if Interp_Vecs.Is_Empty (Out_I) and then Scope_Owner = S.Std.Std_Pkg
                                and then Sel_R.Expr_Kind = A_Character_Literal
                              then
                                 if Node_Valid (S.Std.Character_Decl) then
                                    Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Literal,
                                      Result_Type => S.Std.Character_Decl));
                                 end if;
                              end if;
                           end;
                        end loop;
                     end;
                     if not Interp_Vecs.Is_Empty (Out_I) then
                        return;
                     end if;
                  end if;
               end;

               -- Case B: Component / discriminant / protected function of object (with implicit deref)
               declare
                  P_Interps : Interp_Vecs.Vector;
               begin
                  Collect_Interps (S, R.C1, P_Interps);
                  for It_56 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                     declare
                        PI : constant Interp := Interp_Vecs.Element (P_Interps, It_56);
                     begin
                        declare
                           OT    : Node_Id := PI.Result_Type;
                           Deref : Boolean := False;
                        begin
                           if Is_Access_To_Object (OT) then
                              OT    := Designated_Type (OT);
                              Deref := True;
                           end if;
                           if Node_Valid (OT) and then Node_Valid (R.C2) then
                              declare
                                 Handled_Inst_Disc : Boolean := False;
                              begin
                                 -- RM 12.5.1(23), AI-00398: Inside a generic instance, `X.D` where
                                 -- the template selected the k-th formal discriminant denotes the
                                 -- k-th discriminant of the actual/derived type.
                                 declare
                                    Orig_Pos : constant Natural := Template_Discriminant_Position (Expr);
                                 begin
                                    if Orig_Pos > 0 then
                                       declare
                                          All_C : Comp_Vecs.Vector;
                                          D_Idx : Natural := 0;
                                       begin
                                          Collect_Record_Components
                                            (S, OT, Include_Variants => False,
                                             Comps => All_C, Include_Discs => True,
                                             Visible_Only => True);
                                          for It_57 in 1 .. Natural (Comp_Vecs.Length (All_C)) loop
                                             declare
                                                C : constant Record_Comp := Comp_Vecs.Element (All_C, It_57);
                                             begin
                                                if C.Is_Discrim then
                                                   D_Idx := D_Idx + 1;
                                                   if D_Idx = Orig_Pos then
                                                      Add_Decl_Value_Interps
                                                        (S, C.Def_Name,
                                                         Prefix_Type => PI.Result_Type,
                                                         Impl_Deref  => Deref,
                                                         Out_I       => Out_I);
                                                      Handled_Inst_Disc := True;
                                                      exit;
                                                   end if;
                                                end if;
                                             end;
                                          end loop;
                                       end;
                                    end if;
                                 end;

                                 if not Handled_Inst_Disc then
                                    declare
                                       Members : constant Node_Vecs.Vector :=
                                         Lookup_Member_In_Type (S, OT, Lower_Name (R.C2));
                                    begin
                                       for It_58 in 1 .. Natural (Node_Vecs.Length (Members)) loop
                                          declare
                                             Def : constant Node_Id := Node_Vecs.Element (Members, It_58);
                                          begin
                                             Add_Decl_Value_Interps
                                               (S, Def,
                                                Prefix_Type => PI.Result_Type,
                                                Impl_Deref  => Deref,
                                                Out_I       => Out_I);
                                          end;
                                       end loop;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end loop;
               end;

            when A_Function_Call =>
               if not Node_Valid (R.C1) then
                  return;
               end if;

               declare
                  PR        : constant Node_Rec := Get_Node (R.C1);
                  Num_A     : constant Natural  := List_Length (R.L1);
                  All_Pos   : Boolean := True;

                  procedure Try_Add_Access_Func_Call
                    (Pfx_T      : Node_Id;
                     Impl_Deref : Boolean)
                  is
                  begin
                     if Is_Access_To_Subprogram (Pfx_T) then
                        declare
                           Ret_T   : constant Node_Id := Subp_Return_Type (S, Pfx_T);
                           Formals : Formal_Vecs.Vector;
                        begin
                           if Node_Valid (Ret_T) then
                              Flatten_Formals (S, Subp_Params (Pfx_T), Formals);
                              if Try_Match_Args_To_Formals (S, R.L1, Formals) then
                                 Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Call,
                                     Decl_Node     => Pfx_T,
                                     Prefix_Type   => Pfx_T,
                                     Result_Type   => Ret_T,
                                     Is_Impl_Deref => Impl_Deref,
                                     Is_Class_Wide => Is_Class_Wide (Ret_T)));
                              end if;
                           end if;
                        end;
                     end if;
                  end Try_Add_Access_Func_Call;
               begin
                  for I in 1 .. Num_A loop
                     declare
                        AR : constant Node_Rec := Get_Node (List_Item (R.L1, I));
                     begin
                        if AR.Elem_Kind = An_Association and then Node_Valid (AR.C1) then
                           All_Pos := False;
                           exit;
                        end if;
                     end;
                  end loop;

                  -- 10a: Attribute function call (T'Pos(X), T'Max(A,B), etc.)
                  -- Note: T'Class(X) and T'Base(X) are type conversions (10c), not attribute calls!
                  if PR.Elem_Kind = An_Expression
                    and then PR.Expr_Kind = An_Attribute_Reference
                    and then (PR.Attr_Kind /= A_Class_Attribute and then PR.Attr_Kind /= A_Base_Attribute)
                  then
                     Collect_Attr_Call_Interps (S, R.C1, R.L1, Out_I);
                     return;
                  end if;

                  -- 10b: Infix/unary or prefix operator call
                  if not R.Is_Prefix_Call
                    or else PR.Expr_Kind = An_Operator_Symbol
                    or else (PR.Expr_Kind = A_Selected_Component
                             and then Node_Valid (PR.C2)
                             and then Get_Node (PR.C2).Expr_Kind = An_Operator_Symbol)
                  then
                     declare
                        Func_Defs         : Node_Vecs.Vector;
                        Op_K              : constant Operator_Kinds := Op_Kind_From_Node (R.C1);
                        Tmpl_Bound_Predef : Boolean := False;
                     begin
                        -- RM 12.3(18), AI-00398: If an operator call inside a generic
                        -- template resolved to a predefined operator, in instantiations
                        -- it must continue to denote the predefined operator rather than
                        -- an actual type's user-defined operator (e.g. cc3016f), except
                        -- for tagged "=" / "/=" re-emergence (RM 12.5(11), 12.5.1(21)).
                        if R.Is_Part_Of_Instance
                          and then Node_Valid (R.Sem_Inst_From)
                          and then PR.Expr_Kind = An_Operator_Symbol
                          and then Op_K /= Not_An_Operator
                        then
                           declare
                              TR : constant Node_Rec := Get_Node (R.Sem_Inst_From);
                           begin
                              if TR.Elem_Kind = An_Expression
                                and then TR.Expr_Kind = A_Function_Call
                                and then (TR.Is_Predefined
                                          or else (Node_Valid (TR.Sem_Decl)
                                                   and then Get_Node (TR.Sem_Decl).Is_Predefined))
                              then
                                 Tmpl_Bound_Predef := True;
                              end if;
                           end;
                        end if;
                        Collect_Call_Target_Funcs (S, R.C1, Func_Defs);
                        for It_59 in 1 .. Natural (Node_Vecs.Length (Func_Defs)) loop
                           declare
                              F_Def : constant Node_Id := Node_Vecs.Element (Func_Defs, It_59);
                           begin
                              declare
                                 F_Decl  : constant Node_Id := Decl_Of_Def_Name (F_Def);
                                 Formals : Formal_Vecs.Vector;
                              begin
                                 Flatten_Formals (S, Subp_Params (F_Decl), Formals);
                                 -- RM 4.5.2(7.1, 9.1): Predefined universal_access "=" and "/="
                                 -- are available only when at least one operand has an anonymous
                                 -- access type (never for named access types or 'Access/'Unchecked_Access
                                 -- paired with a named access type).
                                 declare
                                    UA_Allowed : Boolean := True;
                                 begin
                                    if Natural (Formal_Vecs.Length (Formals)) = Num_A
                                      and then Get_Node (F_Decl).Is_Predefined
                                      and then Num_A = 2
                                      and then Is_Universal_Access (S, Formal_Vecs.Element (Formals, 1).Param_Type)
                                      and then Is_Universal_Access (S, Formal_Vecs.Element (Formals, 2).Param_Type)
                                    then
                                       declare
                                          Has_Anon : Boolean := False;
                                          A1_I     : Interp_Vecs.Vector;
                                          A2_I     : Interp_Vecs.Vector;
                                       begin
                                          Collect_Interps (S, Get_Node (List_Item (R.L1, 1)).C2, A1_I);
                                          Collect_Interps (S, Get_Node (List_Item (R.L1, 2)).C2, A2_I);
                                          for It_60 in 1 .. Natural (Interp_Vecs.Length (A1_I)) loop
                                             declare
                                                I1 : constant Interp := Interp_Vecs.Element (A1_I, It_60);
                                             begin
                                                if Is_Synthetic_Anon_Access (S, I1.Result_Type) then
                                                   Has_Anon := True;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                          if not Has_Anon then
                                             for It_61 in 1 .. Natural (Interp_Vecs.Length (A2_I)) loop
                                                declare
                                                   I2 : constant Interp := Interp_Vecs.Element (A2_I, It_61);
                                                begin
                                                   if Is_Synthetic_Anon_Access (S, I2.Result_Type) then
                                                      Has_Anon := True;
                                                      exit;
                                                   end if;
                                                end;
                                             end loop;
                                          end if;
                                          UA_Allowed := Has_Anon;
                                       end;
                                    elsif Natural (Formal_Vecs.Length (Formals)) = Num_A
                                      and then Get_Node (F_Decl).Is_Predefined
                                      and then Num_A = 2
                                      and then Is_Universal_Fixed (S, Formal_Vecs.Element (Formals, 1).Param_Type)
                                      and then Is_Universal_Fixed (S, Formal_Vecs.Element (Formals, 2).Param_Type)
                                    then
                                       -- RM 4.5.5(19-20): universal_fixed "*" / "/" operands cannot be
                                       -- universal_fixed itself, and must be fixed-point or universal_real.
                                       declare
                                          A1_Ok : Boolean := False;
                                          A2_Ok : Boolean := False;
                                          A1_I, A2_I : Interp_Vecs.Vector;
                                       begin
                                          Collect_Interps (S, Get_Node (List_Item (R.L1, 1)).C2, A1_I);
                                          Collect_Interps (S, Get_Node (List_Item (R.L1, 2)).C2, A2_I);
                                          for It_62 in 1 .. Natural (Interp_Vecs.Length (A1_I)) loop
                                             declare
                                                I1 : constant Interp := Interp_Vecs.Element (A1_I, It_62);
                                             begin
                                                if (Is_Fixed_Point (I1.Result_Type)
                                                    and then not Is_Universal_Fixed (S, I1.Result_Type))
                                                  or else Is_Universal_Real (S, I1.Result_Type)
                                                then
                                                   A1_Ok := True;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                          for It_63 in 1 .. Natural (Interp_Vecs.Length (A2_I)) loop
                                             declare
                                                I2 : constant Interp := Interp_Vecs.Element (A2_I, It_63);
                                             begin
                                                if (Is_Fixed_Point (I2.Result_Type)
                                                    and then not Is_Universal_Fixed (S, I2.Result_Type))
                                                  or else Is_Universal_Real (S, I2.Result_Type)
                                                then
                                                   A2_Ok := True;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                          UA_Allowed := A1_Ok and then A2_Ok;
                                       end;
                                    end if;

                                    if UA_Allowed
                                      and then Natural (Formal_Vecs.Length (Formals)) = Num_A
                                      and then Try_Match_Args_To_Formals
                                        (S, R.L1, Formals, Allow_Class_W => True)
                                    then
                                       declare
                                          Ret_T      : constant Node_Id := Subp_Return_Type (S, F_Decl);
                                          DR         : constant Node_Rec := Get_Node (F_Decl);
                                          A1_T       : Node_Id := Nil_Node_Id;
                                          A2_T       : Node_Id := Nil_Node_Id;
                                          Predef_Hid : Boolean := False;
                                       begin
                                          if Num_A >= 1 then
                                             A1_T := Formal_Vecs.Element (Formals, 1).Param_Type;
                                          end if;
                                          if Num_A >= 2 then
                                             A2_T := Formal_Vecs.Element (Formals, 2).Param_Type;
                                          end if;
                                          -- RM 8.3(12,15), 3.4(23): A predefined operator created by
                                          -- Create_Predefined_Ops is hidden by an explicit, inherited,
                                          -- generic formal, or instantiated homograph in the same
                                          -- declarative region.
                                          if DR.Is_Predefined and then Node_Valid (Ret_T)
                                            and then Num_A in 1 .. 2
                                            and then not (Tmpl_Bound_Predef
                                                          and then not ((Op_K = An_Equal_Operator or else Op_K = A_Not_Equal_Operator)
                                                                        and then Node_Valid (A1_T)
                                                                        and then Is_Tagged (A1_T)))
                                          then
                                             declare
                                                B1 : constant Node_Id := Base_Type_Decl (A1_T);
                                                B2 : Node_Id := Nil_Node_Id;
                                                BR : constant Node_Id := Base_Type_Decl (Ret_T);
                                             begin
                                                if Num_A = 2 then
                                                   B2 := Base_Type_Decl (A2_T);
                                                end if;
                                                for It_64 in 1 .. Natural (Node_Vecs.Length (Func_Defs)) loop
                                                   declare
                                                      H_Def : constant Node_Id := Node_Vecs.Element (Func_Defs, It_64);
                                                   begin
                                                      declare
                                                         H_Decl : constant Node_Id := Decl_Of_Def_Name (H_Def);
                                                      begin
                                                         if Node_Valid (H_Decl) and then H_Decl /= F_Decl
                                                           and then not Get_Node (H_Decl).Is_Predefined
                                                         then
                                                            declare
                                                               H_Fs  : Formal_Vecs.Vector;
                                                               H_Ret : constant Node_Id := Subp_Return_Type (S, H_Decl);
                                                               H_Own : constant Node_Id := Get_Node (H_Decl).Parent;
                                                            begin
                                                               Flatten_Formals (S, Subp_Params (H_Decl), H_Fs);
                                                               if Natural (Formal_Vecs.Length (H_Fs)) = Num_A
                                                                 and then Node_Valid (H_Ret)
                                                                 and then Same_Type_Decl (H_Ret, Ret_T)
                                                                 and then Same_Type_Decl (Formal_Vecs.Element (H_Fs, 1).Param_Type, A1_T)
                                                                 and then (Num_A = 1
                                                                           or else Same_Type_Decl (Formal_Vecs.Element (H_Fs, 2).Param_Type, A2_T))
                                                                 and then (Get_Node (H_Decl).Is_Part_Of_Implicit
                                                                           or else (Get_Node (H_Decl).Decl_Kind = A_Formal_Function_Declaration or else Get_Node (H_Decl).Decl_Kind = A_Function_Instantiation)
                                                                           or else (Get_Node (H_Decl).Decl_Kind =
                                                                                      A_Function_Renaming_Declaration
                                                                                    and then Get_Node (H_Decl).Is_Part_Of_Instance)
                                                                           or else (Node_Valid (B1) and then Same_Decl_Region (H_Own, Get_Node (B1).Parent))
                                                                           or else (Node_Valid (B2) and then Same_Decl_Region (H_Own, Get_Node (B2).Parent))
                                                                           or else (Node_Valid (BR) and then Same_Decl_Region (H_Own, Get_Node (BR).Parent)))
                                                               then
                                                                  Predef_Hid := True;
                                                                  exit;
                                                               end if;
                                                            end;
                                                         end if;
                                                      end;
                                                   end;
                                                end loop;
                                             end;
                                          end if;

                                          if Node_Valid (Ret_T) and then not Predef_Hid
                                            and then not (Tmpl_Bound_Predef
                                                          and then not DR.Is_Predefined
                                                          and then not ((Op_K = An_Equal_Operator
                                                                         or else Op_K = A_Not_Equal_Operator)
                                                                        and then Node_Valid (A1_T)
                                                                        and then Is_Tagged (A1_T)))
                                          then
                                             Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Call,
                                                 Def_Node      => F_Def,
                                                 Decl_Node     => F_Decl,
                                                 Result_Type   => Ret_T,
                                                 Op_Arg1_Type  => A1_T,
                                                 Op_Arg2_Type  => A2_T,
                                                 Is_Predefined => DR.Is_Predefined,
                                                 Is_Univ_Op    =>
                                                   DR.Is_Predefined
                                                   and then (Is_Root_Pref_Type (S, Ret_T)
                                                             or else Is_Root_Pref_Type (S, A1_T))));
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end;
                           end;
                        end loop;

                        -- Synthesize predefined RM 4.5 operators for unexpanded operator symbols
                        if PR.Expr_Kind = An_Operator_Symbol and then Op_K /= Not_An_Operator then
                           Synthesize_Predefined_Ops
                             (S, Op_K, R.L1, Func_Defs, Out_I,
                              Ignore_Hiding => Tmpl_Bound_Predef);
                        end if;
                     end;
                     return;
                  end if;

                  -- 10c: Type conversion T(X) (1 positional arg, prefix is subtype mark)
                  if All_Pos and then Num_A = 1 then
                     declare
                        Target_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
                     begin
                        if Node_Valid (Target_T) then
                           declare
                              Arg_N   : constant Node_Id := Get_Node (List_Item (R.L1, 1)).C2;
                              Eff_Arg : Node_Id := Arg_N;
                              Eff_K   : Expression_Kinds := Not_An_Expression;
                              AC      : Interp_Vecs.Vector;
                           begin
                              while Node_Valid (Eff_Arg)
                                and then Get_Node (Eff_Arg).Elem_Kind = An_Expression
                                and then Get_Node (Eff_Arg).Expr_Kind = A_Parenthesized_Expression
                              loop
                                 Eff_Arg := Get_Node (Eff_Arg).C1;
                              end loop;
                              if Node_Valid (Eff_Arg) then
                                 Eff_K := Get_Node (Eff_Arg).Expr_Kind;
                              end if;
                              -- RM 4.6(6), 4.2(3-4), 4.3(3): Aggregates, string literals, and
                              -- null literals require a single expected type and cannot be
                              -- direct operands of a type conversion.
                              if (Eff_K /= A_String_Literal and then Eff_K /= A_Null_Literal) then
                                 Collect_Interps (S, Arg_N, AC);
                                 for It_65 in 1 .. Natural (Interp_Vecs.Length (AC)) loop
                                    declare
                                       AI : constant Interp := Interp_Vecs.Element (AC, It_65);
                                    begin
                                       if AI.Kind /= IK_Aggregate
                                         and then Node_Valid (AI.Result_Type)
                                         and then Is_Convertible (S, AI.Result_Type, Target_T)
                                       then
                                          Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Conversion,
                                              Decl_Node     => Target_T,
                                              Result_Type   => Target_T,
                                              Is_Class_Wide =>
                                                Is_Class_Wide (Target_T)
                                                or else (PR.Elem_Kind = An_Expression
                                                         and then PR.Expr_Kind = An_Attribute_Reference
                                                         and then PR.Attr_Kind = A_Class_Attribute)));
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                              end if;
                           end;
                        end if;
                     end;
                  end if;

                  -- 10d: Array indexing or slice (with implicit dereference of access-to-array)
                  if All_Pos and then Num_A >= 1 then
                     declare
                        P_Interps : Interp_Vecs.Vector;
                     begin
                        Collect_Interps (S, R.C1, P_Interps);
                        for It_66 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                           declare
                              PI : constant Interp := Interp_Vecs.Element (P_Interps, It_66);
                           begin
                              declare
                                 AT_Id : Node_Id := PI.Result_Type;
                                 Deref : Boolean := False;
                              begin
                                 if Is_Access_To_Object (AT_Id) then
                                    AT_Id := Designated_Type (AT_Id);
                                    Deref := True;
                                 end if;

                                 if Is_Array (AT_Id) then
                                    -- Slice via discrete subtype mark: A(Sub)
                                    if Num_A = 1 and then Array_Dimensions (AT_Id) = 1 then
                                       declare
                                          Arg_N : constant Node_Id :=
                                            Get_Node (List_Item (R.L1, 1)).C2;
                                          Sub_T : constant Node_Id :=
                                            Try_Lookup_Subtype_Mark (S, Arg_N);
                                       begin
                                          if Node_Valid (Sub_T) and then Is_Discrete (Sub_T)
                                            and then Types_Match
                                              (S, Sub_T, Array_Index_Type (AT_Id, 1))
                                          then
                                             Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Slice,
                                                 Decl_Node     => Sub_T,
                                                 Prefix_Type   => PI.Result_Type,
                                                 Result_Type   => Base_Type_Decl (AT_Id),
                                                 Is_Impl_Deref => Deref));
                                          end if;
                                       end;
                                    end if;

                                    -- Indexing: A(I1, ..., In)
                                    if Num_A = Array_Dimensions (AT_Id) then
                                       declare
                                          All_Idx_Ok : Boolean := True;
                                       begin
                                          for D in 1 .. Num_A loop
                                             declare
                                                Arg_N : constant Node_Id :=
                                                  Get_Node (List_Item (R.L1, D)).C2;
                                                Idx_T : constant Node_Id :=
                                                  Array_Index_Type (AT_Id, D);
                                             begin
                                                if not Expr_Has_Matching_Interp (S, Arg_N, Idx_T) then
                                                   All_Idx_Ok := False;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;

                                          if All_Idx_Ok then
                                             declare
                                                Comp_T : constant Node_Id :=
                                                  Array_Component_Type (AT_Id);
                                             begin
                                                if Node_Valid (Comp_T) then
                                                   Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Index,
                                                       Prefix_Type   => PI.Result_Type,
                                                       Result_Type   => Comp_T,
                                                       Is_Impl_Deref => Deref,
                                                       Is_Class_Wide => Is_Class_Wide (Comp_T)));
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    end if;
                                 end if;

                                 -- Also access-to-function call via implicit dereference!
                                 Try_Add_Access_Func_Call (PI.Result_Type, Impl_Deref => True);
                              end;
                           end;
                        end loop;
                     end;
                  else
                     -- Named args with access-to-function prefix
                     declare
                        P_Interps : Interp_Vecs.Vector;
                     begin
                        Collect_Interps (S, R.C1, P_Interps);
                        for It_67 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                           declare
                              PI : constant Interp := Interp_Vecs.Element (P_Interps, It_67);
                           begin
                              Try_Add_Access_Func_Call (PI.Result_Type, Impl_Deref => True);
                           end;
                        end loop;
                     end;
                  end if;

                  -- 10d2: Access-to-function call via explicit dereference: F_Ptr.all (Args)
                  if PR.Elem_Kind = An_Expression
                    and then PR.Expr_Kind = An_Explicit_Dereference
                    and then Node_Valid (PR.C1)
                  then
                     declare
                        P_Interps : Interp_Vecs.Vector;
                     begin
                        Collect_Interps (S, PR.C1, P_Interps);
                        for It_68 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                           declare
                              PI : constant Interp := Interp_Vecs.Element (P_Interps, It_68);
                           begin
                              Try_Add_Access_Func_Call (PI.Result_Type, Impl_Deref => False);
                           end;
                        end loop;
                     end;
                  end if;

                  -- 10e: Direct / expanded / protected function call
                  declare
                     Func_Defs : Node_Vecs.Vector;
                  begin
                     Collect_Call_Target_Funcs (S, R.C1, Func_Defs);
                     for It_69 in 1 .. Natural (Node_Vecs.Length (Func_Defs)) loop
                        declare
                           F_Def : constant Node_Id := Node_Vecs.Element (Func_Defs, It_69);
                        begin
                           declare
                              F_Decl  : constant Node_Id := Decl_Of_Def_Name (F_Def);
                              Formals : Formal_Vecs.Vector;
                           begin
                              Flatten_Formals (S, Subp_Params (F_Decl), Formals);
                              if Try_Match_Args_To_Formals
                                   (S, R.L1, Formals, Allow_Class_W => True)
                              then
                                 declare
                                    Ret_T : constant Node_Id := Subp_Return_Type (S, F_Decl);
                                 begin
                                    if Node_Valid (Ret_T) then
                                       Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Call,
                                           Def_Node      => F_Def,
                                           Decl_Node     => F_Decl,
                                           Result_Type   => Ret_T,
                                           Is_Predefined => Get_Node (F_Decl).Is_Predefined,
                                           Is_Class_Wide => Is_Class_Wide (Ret_T)));
                                    end if;
                                 end;
                              end if;
                           end;
                        end;
                     end loop;
                  end;
               end;

            when An_Indexed_Component =>
               declare
                  P_Interps : Interp_Vecs.Vector;
                  Num_I     : constant Natural := List_Length (R.L1);
               begin
                  Collect_Interps (S, R.C1, P_Interps);
                  for It_70 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                     declare
                        PI : constant Interp := Interp_Vecs.Element (P_Interps, It_70);
                     begin
                        declare
                           AT_Id : Node_Id := PI.Result_Type;
                           Deref : Boolean := False;
                        begin
                           if Is_Access_To_Object (AT_Id) then
                              AT_Id := Designated_Type (AT_Id);
                              Deref := True;
                           end if;
                           if Is_Array (AT_Id) and then Array_Dimensions (AT_Id) = Num_I then
                              declare
                                 Comp_T : constant Node_Id := Array_Component_Type (AT_Id);
                              begin
                                 if Node_Valid (Comp_T) then
                                    Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Index,
                                        Prefix_Type   => PI.Result_Type,
                                        Result_Type   => Comp_T,
                                        Is_Impl_Deref => Deref));
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end loop;
               end;

            when A_Slice =>
               declare
                  P_Interps : Interp_Vecs.Vector;
               begin
                  Collect_Interps (S, R.C1, P_Interps);
                  for It_71 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                     declare
                        PI : constant Interp := Interp_Vecs.Element (P_Interps, It_71);
                     begin
                        declare
                           AT_Id : Node_Id := PI.Result_Type;
                           Deref : Boolean := False;
                        begin
                           if Is_Access_To_Object (AT_Id) then
                              AT_Id := Designated_Type (AT_Id);
                              Deref := True;
                           end if;
                           if Is_Array (AT_Id) and then Array_Dimensions (AT_Id) = 1 then
                              declare
                                 Idx_T  : constant Node_Id := Array_Index_Type (AT_Id, 1);
                                 Rng_Ok : Boolean := True;
                              begin
                                 -- RM 4.1.2(5): Slice discrete_range must match the 1D array's index type
                                 if Node_Valid (R.C2) and then Node_Valid (Idx_T) then
                                    declare
                                       SR : constant Node_Rec := Get_Node (R.C2);
                                    begin
                                       if SR.Elem_Kind = A_Definition
                                         and then (SR.Def_Kind = A_Discrete_Range or else SR.Def_Kind = A_Discrete_Subtype_Definition)
                                       then
                                          if SR.Disc_Range_Kind = A_Discrete_Simple_Expression_Range
                                            and then Node_Valid (SR.C1) and then Node_Valid (SR.C2)
                                          then
                                             Rng_Ok := Expr_Has_Matching_Interp (S, SR.C1, Idx_T)
                                               and then Expr_Has_Matching_Interp (S, SR.C2, Idx_T);
                                          elsif SR.Disc_Range_Kind = A_Discrete_Subtype_Indication
                                            and then Node_Valid (SR.C1)
                                          then
                                             declare
                                                ST : constant Node_Id := Try_Lookup_Subtype_Mark (S, SR.C1);
                                             begin
                                                if Node_Valid (ST) then
                                                   Rng_Ok := Types_Match (S, ST, Idx_T);
                                                end if;
                                             end;
                                          end if;
                                       end if;
                                    end;
                                 end if;
                                 if Rng_Ok then
                                    Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Slice,
                                        Prefix_Type   => PI.Result_Type,
                                        Result_Type   => Base_Type_Decl (AT_Id),
                                        Is_Impl_Deref => Deref));
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end loop;
               end;

            when An_Attribute_Reference =>
               Collect_Attr_Interps (S, Expr, Out_I);

            when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit =>
               declare
                  C1, C2 : Interp_Vecs.Vector;
               begin
                  Collect_Interps (S, R.C1, C1);
                  Collect_Interps (S, R.C2, C2);
                  for It_72 in 1 .. Natural (Interp_Vecs.Length (C1)) loop
                     declare
                        I1 : constant Interp := Interp_Vecs.Element (C1, It_72);
                     begin
                        if Is_Boolean_Type (S, I1.Result_Type) then
                           for It_73 in 1 .. Natural (Interp_Vecs.Length (C2)) loop
                              declare
                                 I2 : constant Interp := Interp_Vecs.Element (C2, It_73);
                              begin
                                 if Base_Type_Decl (I1.Result_Type) = Base_Type_Decl (I2.Result_Type) then
                                    Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Short_Circuit,
                                        Result_Type => Base_Type_Decl (I1.Result_Type)));
                                 end if;
                              end;
                           end loop;
                        end if;
                     end;
                  end loop;
                  if Interp_Vecs.Is_Empty (Out_I) and then Node_Valid (S.Std.Boolean_Decl) then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Short_Circuit,
                         Result_Type => S.Std.Boolean_Decl));
                  end if;
               end;

            when An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test
               | An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test
            =>
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Membership,
                   Result_Type => S.Std.Boolean_Decl));

            when A_Parenthesized_Expression =>
               declare
                  Inner : Interp_Vecs.Vector;
               begin
                  Collect_Interps (S, R.C1, Inner);
                  for It_74 in 1 .. Natural (Interp_Vecs.Length (Inner)) loop
                     declare
                        C : constant Interp := Interp_Vecs.Element (Inner, It_74);
                     begin
                        declare
                           Wrapped : Interp := C;
                        begin
                           Wrapped.Kind := IK_Paren;
                           Interp_Vecs.Append (Out_I, Wrapped);
                        end;
                     end;
                  end loop;
               end;

            when A_Type_Conversion =>
               declare
                  T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
               begin
                  if Node_Valid (T) then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Conversion,
                         Decl_Node     => T,
                         Result_Type   => T,
                         Is_Class_Wide => Is_Class_Wide (T)));
                  end if;
               end;

            when A_Qualified_Expression =>
               declare
                  T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
               begin
                  if Node_Valid (T) then
                     Interp_Vecs.Append (Out_I, Make_Interp (Kind          => IK_Qualified,
                         Decl_Node     => T,
                         Result_Type   => T,
                         Is_Class_Wide => Is_Class_Wide (T)));
                  end if;
               end;

            when An_Allocation_From_Subtype =>
               declare
                  Desig_T : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.C1) then
                     declare
                        Sub_R : constant Node_Rec := Get_Node (R.C1);
                     begin
                        if Sub_R.Elem_Kind = A_Definition
                          and then Sub_R.Def_Kind = A_Subtype_Indication
                        then
                           Desig_T := Try_Lookup_Subtype_Mark (S, Sub_R.C1);
                        else
                           Desig_T := Try_Lookup_Subtype_Mark (S, R.C1);
                        end if;
                     end;
                  end if;
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Allocator,
                      Decl_Node   => Desig_T,
                      Result_Type => S.Std.Univ_Access_Decl));
               end;

            when An_Allocation_From_Qualified_Expression =>
               declare
                  Desig_T : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.C1) then
                     Desig_T := Try_Lookup_Subtype_Mark (S, Get_Node (R.C1).C1);
                  end if;
                  Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Allocator,
                      Decl_Node   => Desig_T,
                      Result_Type => S.Std.Univ_Access_Decl));
               end;

            when A_Record_Aggregate | An_Extension_Aggregate
               | A_Positional_Array_Aggregate | A_Named_Array_Aggregate
            =>
               Interp_Vecs.Append (Out_I, Make_Interp (Kind        => IK_Aggregate,
                   Result_Type => Nil_Node_Id));

            when Not_An_Expression =>
               null;
         end case;
      end;
   end Collect_Interps_Uncached;

   procedure Collect_Interps
     (S     : Sem_Context;
      Expr  : Node_Id;
      Out_I : out Interp_Vecs.Vector)
   is
      Raw : Interp_Vecs.Vector;
   begin
      Interp_Vecs.Clear (Out_I);
      if not Node_Valid (Expr) then
         return;
      end if;

      if Interp_Memo_Active then
         declare
            Pos : constant Interp_Memo_Maps.Cursor := Interp_Memo_Maps.Find (Interp_Memo, Expr);
         begin
            if Interp_Memo_Maps.Has_Element (Pos) then
               Interp_Vecs.Copy_Vector (Out_I, Interp_Memo_Maps.Element (Pos));
               return;
            end if;
         end;
      end if;

      Collect_Interps_Uncached (S, Expr, Raw);

      -- Deduplicate candidate interpretations to prevent exponential blowup
      -- in nested operator/concatenation chains.
      for It_75 in 1 .. Natural (Interp_Vecs.Length (Raw)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Raw, It_75);
         begin
            declare
               Dup : Boolean := False;
            begin
               for It_76 in 1 .. Natural (Interp_Vecs.Length (Out_I)) loop
                  declare
                     Ex : constant Interp := Interp_Vecs.Element (Out_I, It_76);
                  begin
                     if Ex.Kind = C.Kind
                       and then Ex.Decl_Node = C.Decl_Node
                       and then Ex.Def_Node = C.Def_Node
                       and then Same_Type_Decl (Ex.Result_Type, C.Result_Type)
                       and then Ex.Is_Univ_Op = C.Is_Univ_Op
                       and then Ex.Is_Synth_Op = C.Is_Synth_Op
                       and then Ex.Attr_Kind = C.Attr_Kind
                       and then Same_Type_Decl (Ex.Prefix_Type, C.Prefix_Type)
                       and then Same_Type_Decl (Ex.Op_Arg1_Type, C.Op_Arg1_Type)
                       and then Same_Type_Decl (Ex.Op_Arg2_Type, C.Op_Arg2_Type)
                     then
                        Dup := True;
                        exit;
                     end if;
                  end;
               end loop;
               if not Dup then
                  Interp_Vecs.Append (Out_I, C);
               end if;
            end;
         end;
      end loop;

      if Interp_Memo_Active then
         declare
            Saved : Interp_Vecs.Vector;
         begin
            Interp_Vecs.Copy_Vector (Saved, Out_I);
            Interp_Memo_Maps.Include (Interp_Memo, Expr, Saved);
         end;
      end if;
   end Collect_Interps;

   -- =========================================================================
   -- Controlling Operands & Dispatching Calls (RM 3.9.2, 3.9.3)
   -- =========================================================================

   function Find_Controlling_Type
     (S         : Sem_Context;
      Subp_Decl : Node_Id) return Node_Id
   is
      D : constant Node_Id := Unwrap_Subp_Target (Subp_Decl);
   begin
      if not Node_Valid (D) or else not Is_Subprogram_Decl (D) then
         return Nil_Node_Id;
      end if;

      -- Check formal parameters for a specific tagged type whose primitives contain D
      declare
         Formals : Formal_Vecs.Vector;
      begin
         Flatten_Formals (S, Subp_Params (D), Formals);
         for It_77 in 1 .. Natural (Formal_Vecs.Length (Formals)) loop
            declare
               F : constant Formal_Param := Formal_Vecs.Element (Formals, It_77);
            begin
               declare
                  Eff_PT : Node_Id := F.Param_Type;
               begin
                  if F.Is_Access and then Node_Valid (F.Param_Type)
                    and then Is_Access_To_Object (F.Param_Type)
                  then
                     Eff_PT := Designated_Type (F.Param_Type);
                  end if;
                  if Node_Valid (Eff_PT)
                    and then Is_Tagged (Eff_PT)
                    and then not Is_Class_Wide (Eff_PT)
                  then
                     declare
                        FT : constant Node_Id := Full_Type_Decl (Eff_PT);
                     begin
                        if Get_Node (D).Sem_Tag_Slot >= 0 or else Get_Node (D).Is_Predefined then
                           return FT;
                        end if;
                        if Has_Sem (FT) then
                           declare
                              Vec_78 : constant Node_Vecs.Vector := Get_Sem (S, FT).Primitives;
                           begin
                              for It_78 in 1 .. Natural (Node_Vecs.Length (Vec_78)) loop
                                 declare
                                    P : constant Node_Id := Node_Vecs.Element (Vec_78, It_78);
                                 begin
                                    if P = D or else P = Subp_Decl then
                                       return FT;
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end;
         end loop;
      end;

      -- Check function return type for controlling result
      if Is_Callable_Function_Decl (D) then
         declare
            Ret_T : constant Node_Id := Subp_Return_Type (S, D);
         begin
            if Node_Valid (Ret_T)
              and then Is_Tagged (Ret_T)
              and then not Is_Class_Wide (Ret_T)
            then
               declare
                  FT : constant Node_Id := Full_Type_Decl (Ret_T);
               begin
                  if Get_Node (D).Sem_Tag_Slot >= 0 then
                     return FT;
                  end if;
                  if Has_Sem (FT) then
                     declare
                        Vec_79 : constant Node_Vecs.Vector := Get_Sem (S, FT).Primitives;
                     begin
                        for It_79 in 1 .. Natural (Node_Vecs.Length (Vec_79)) loop
                           declare
                              P : constant Node_Id := Node_Vecs.Element (Vec_79, It_79);
                           begin
                              if P = D or else P = Subp_Decl then
                                 return FT;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      return Nil_Node_Id;
   end Find_Controlling_Type;

   -- RM 3.9.2(18): True when a tag-indeterminate call is the RHS of an assignment
   -- statement whose target has a class-wide (dynamically tagged) type.
   function Is_Dyn_Tagged_Assignment_RHS
     (Call_Node  : Node_Id;
      Expected_T : Node_Id) return Boolean
   is
      Cur : Node_Id := Call_Node;
      Par : Node_Id;
   begin
      if not Node_Valid (Expected_T) or else not Is_Class_Wide (Expected_T) then
         return False;
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         Par := Get_Node (Cur).Parent;
         exit when not Node_Valid (Par) or else Par = Cur;
         declare
            PR : constant Node_Rec := Get_Node (Par);
         begin
            if PR.Elem_Kind = An_Expression
              and then PR.Expr_Kind = A_Parenthesized_Expression
            then
               Cur := Par;
            elsif PR.Elem_Kind = A_Statement
              and then PR.Stmt_Kind = An_Assignment_Statement
              and then PR.C2 = Cur
            then
               return True;
            else
               return False;
            end if;
         end;
      end loop;
      return False;
   end Is_Dyn_Tagged_Assignment_RHS;

   -- RM 3.9.2(18): True when Call_Node is a controlling actual parameter of an
   -- enclosing primitive call on the same tagged type Ctrl_T (so its dispatching
   -- status will be determined by the enclosing call's Check_Dispatching_Call).
   function Is_Parent_Controlling_Call_Actual
     (S          : Sem_Context;
      Call_Node  : Node_Id;
      Ctrl_T     : Node_Id;
      Expected_T : Node_Id) return Boolean
   is
      Cur : Node_Id := Call_Node;
      Par : Node_Id;
   begin
      if not Node_Valid (Ctrl_T) or else not Node_Valid (Expected_T)
        or else Is_Class_Wide (Expected_T)
        or else Full_Type_Decl (Specific_Type_Of (Expected_T)) /= Ctrl_T
      then
         return False;
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         Par := Get_Node (Cur).Parent;
         exit when not Node_Valid (Par) or else Par = Cur;
         declare
            PR : constant Node_Rec := Get_Node (Par);
         begin
            if PR.Elem_Kind = An_Expression
              and then PR.Expr_Kind = A_Parenthesized_Expression
            then
               Cur := Par;
            elsif PR.Elem_Kind = An_Association
              and then PR.C2 = Cur
              and then Node_Valid (PR.Parent)
            then
               declare
                  Call_P : constant Node_Id  := PR.Parent;
                  CPR    : constant Node_Rec := Get_Node (Call_P);
               begin
                  if ((CPR.Elem_Kind = An_Expression and then CPR.Expr_Kind = A_Function_Call)
                      or else (CPR.Elem_Kind = A_Statement
                               and then CPR.Stmt_Kind = A_Procedure_Call_Statement))
                    and then Node_Valid (CPR.Sem_Decl)
                    and then Find_Controlling_Type (S, CPR.Sem_Decl) = Ctrl_T
                  then
                     return True;
                  end if;
               end;
               return False;
            else
               return False;
            end if;
         end;
      end loop;
      return False;
   end Is_Parent_Controlling_Call_Actual;

   procedure Check_Dispatching_Call
     (S               : Sem_Context;
      Call_Node       : Node_Id;
      Subp_Decl       : Node_Id;
      Formals         : Formal_Vecs.Vector;
      Matched_Actuals : Node_Vecs.Vector;
      Expected_T      : Node_Id)
   is
      Ctrl_T       : constant Node_Id := Find_Controlling_Type (S, Subp_Decl);
      Has_Dyn      : Boolean := False;
      Has_Stat     : Boolean := False;
      D_Rec        : constant Node_Rec := Get_Node (Subp_Decl);
      Tag_Indet_A  : Node_Vecs.Vector;

      procedure Propagate_Tag_Indeterminate
        (N      : Node_Id;
         Is_Dyn : Boolean;
         Depth  : Natural := 0)
      is
         NR : Node_Rec;
         FD : Node_Id;
      begin
         if not Node_Valid (N) or else Depth > 12 then
            return;
         end if;
         NR := Get_Node (N);
         if NR.Elem_Kind /= An_Expression then
            return;
         end if;
         if NR.Expr_Kind = A_Parenthesized_Expression then
            Propagate_Tag_Indeterminate (NR.C1, Is_Dyn, Depth + 1);
         elsif (NR.Expr_Kind = A_Function_Call or else NR.Expr_Kind = An_Identifier or else NR.Expr_Kind = A_Selected_Component) then
            FD := NR.Sem_Decl;
            if not Node_Valid (FD) and then Node_Valid (NR.Sem_Def) then
               FD := Decl_Of_Def_Name (NR.Sem_Def);
            end if;
            if Node_Valid (FD) and then Is_Callable_Function_Decl (FD) then
               if Is_Dyn then
                  NR.Is_Dispatching_Call := True;
                  Set_Node (N, NR);
               elsif Get_Node (FD).Is_Abstract then
                  Sem_Error
                    (S, N,
                     "cannot make a non-dispatching call to abstract subprogram '"
                     & Name_Text (Get_Node (First_Def_Name (FD)).Name) & "'");
               end if;
               if NR.Expr_Kind = A_Function_Call then
                  for J in 1 .. List_Length (NR.L1) loop
                     Propagate_Tag_Indeterminate
                       (Get_Node (List_Item (NR.L1, J)).C2, Is_Dyn, Depth + 1);
                  end loop;
               end if;
            end if;
         end if;
      end Propagate_Tag_Indeterminate;
   begin
      if Node_Valid (Ctrl_T) then
         for K in 1 .. Natural (Formal_Vecs.Length (Formals)) loop
            declare
               FE     : constant Formal_Param := Formal_Vecs.Element (Formals, K);
               Eff_PT : Node_Id := FE.Param_Type;
            begin
               if FE.Is_Access and then Node_Valid (FE.Param_Type)
                 and then Is_Access_To_Object (FE.Param_Type)
               then
                  Eff_PT := Designated_Type (FE.Param_Type);
               end if;
               if Node_Valid (Eff_PT)
                 and then Full_Type_Decl (Specific_Type_Of (Eff_PT)) = Ctrl_T
                 and then not Is_Class_Wide (Eff_PT)
               then
                  declare
                     Act : constant Node_Id := Node_Vecs.Element (Matched_Actuals, K);
                  begin
                     if Node_Valid (Act) then
                        declare
                           Act_R : constant Node_Rec := Get_Node (Act);
                           Act_T : constant Node_Id  := Act_R.Sem_Type;
                        begin
                           if Act_R.Expr_Kind = A_Null_Literal then
                              null; -- tag-indeterminate
                           elsif (Act_R.Expr_Kind = A_Function_Call or else Act_R.Expr_Kind = An_Identifier or else Act_R.Expr_Kind = A_Selected_Component or else Act_R.Expr_Kind = A_Parenthesized_Expression)
                           then
                              declare
                                 function Is_Tag_Indeterminate
                                   (N : Node_Id; Depth : Natural := 0) return Boolean
                                 is
                                    NR : Node_Rec;
                                    FD : Node_Id;
                                 begin
                                    if not Node_Valid (N) or else Depth > 12 then
                                       return False;
                                    end if;
                                    NR := Get_Node (N);
                                    if NR.Elem_Kind /= An_Expression then
                                       return False;
                                    end if;
                                    if NR.Expr_Kind = A_Null_Literal then
                                       return True;
                                    elsif NR.Expr_Kind = A_Parenthesized_Expression then
                                       return Is_Tag_Indeterminate (NR.C1, Depth + 1);
                                    elsif (NR.Expr_Kind = A_Function_Call or else NR.Expr_Kind = An_Identifier or else NR.Expr_Kind = A_Selected_Component)
                                    then
                                       FD := NR.Sem_Decl;
                                       if not Node_Valid (FD) and then Node_Valid (NR.Sem_Def) then
                                          FD := Decl_Of_Def_Name (NR.Sem_Def);
                                       end if;
                                       if Node_Valid (FD)
                                         and then Is_Callable_Function_Decl (FD)
                                         and then Node_Valid (NR.Sem_Type)
                                         and then Is_Tagged (NR.Sem_Type)
                                         and then not Is_Class_Wide (NR.Sem_Type)
                                       then
                                          declare
                                             RT_B : constant Node_Id := Base_Type_Decl (NR.Sem_Type);
                                             F_P  : Formal_Vecs.Vector;
                                          begin
                                             if Get_Node (FD).Parent = Get_Node (RT_B).Parent
                                               or else Get_Node (FD).Is_Part_Of_Inherited
                                             then
                                                Flatten_Formals (S, Subp_Params (FD), F_P);
                                                for J in 1 .. Natural (Formal_Vecs.Length (F_P)) loop
                                                   declare
                                                      PT : Node_Id := Formal_Vecs.Element (F_P, J).Param_Type;
                                                   begin
                                                      if Formal_Vecs.Element (F_P, J).Is_Access
                                                        and then Is_Access_To_Object (PT)
                                                      then
                                                         PT := Designated_Type (PT);
                                                      end if;
                                                      if Node_Valid (PT)
                                                        and then not Is_Class_Wide (PT)
                                                        and then Base_Type_Decl (PT) = RT_B
                                                      then
                                                         if NR.Expr_Kind = A_Function_Call
                                                           and then J <= List_Length (NR.L1)
                                                         then
                                                            declare
                                                               ArgJ : constant Node_Id :=
                                                                 Get_Node (List_Item (NR.L1, J)).C2;
                                                            begin
                                                               if not Is_Tag_Indeterminate (ArgJ, Depth + 1) then
                                                                  return False;
                                                               end if;
                                                            end;
                                                         else
                                                            return False;
                                                         end if;
                                                      end if;
                                                   end;
                                                end loop;
                                                return True;
                                             end if;
                                          end;
                                       end if;
                                    end if;
                                    return False;
                                 end Is_Tag_Indeterminate;
                              begin
                                 if Is_Tag_Indeterminate (Act) then
                                    Node_Vecs.Append (Tag_Indet_A, Act);
                                 elsif Node_Valid (Act_T) then
                                    if Is_Class_Wide (Act_T)
                                      or else (FE.Is_Access and then Is_Access_To_Object (Act_T)
                                               and then Is_Class_Wide (Designated_Type (Act_T)))
                                    then
                                       Has_Dyn := True;
                                    else
                                       Has_Stat := True;
                                    end if;
                                 end if;
                              end;
                           elsif FE.Is_Access
                             and then Act_R.Expr_Kind = An_Attribute_Reference
                             and then (Act_R.Attr_Kind = An_Access_Attribute or else Act_R.Attr_Kind = An_Unchecked_Access_Attribute)
                             and then Node_Valid (Act_R.C1)
                             and then Node_Valid (Get_Node (Act_R.C1).Sem_Type)
                             and then Is_Class_Wide (Get_Node (Act_R.C1).Sem_Type)
                           then
                              -- DR 8652/0010, RM 3.9.2(9): X'Access where X is class-wide
                              Has_Dyn := True;
                           elsif FE.Is_Access
                             and then (Act_R.Expr_Kind = An_Allocation_From_Subtype or else Act_R.Expr_Kind = An_Allocation_From_Qualified_Expression)
                             and then Node_Valid (Act_R.C1)
                             and then Node_Valid (Get_Node (Act_R.C1).Sem_Type)
                             and then Is_Class_Wide (Get_Node (Act_R.C1).Sem_Type)
                           then
                              -- DR 8652/0010, RM 3.9.2(9): new T'Class'(...)
                              Has_Dyn := True;
                           elsif Node_Valid (Act_T) then
                              if Is_Class_Wide (Act_T)
                                or else (FE.Is_Access and then Is_Access_To_Object (Act_T)
                                         and then Is_Class_Wide (Designated_Type (Act_T)))
                              then
                                 Has_Dyn := True;
                              else
                                 Has_Stat := True;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;

         -- RM 3.9.2(8): illegal to mix dynamically tagged and statically tagged controlling operands
         if Has_Dyn and then Has_Stat then
            Sem_Error
              (S, Call_Node,
               "cannot mix dynamically tagged and statically tagged controlling operands in call");
         end if;

         -- RM 3.9.2(18-19): A tag-indeterminate call is dynamically tagged ONLY when
         -- it is the RHS of an assignment to a dynamically tagged target (or a
         -- controlling actual of an enclosing dispatching call, propagated below).
         if not Has_Dyn and then not Has_Stat
           and then Is_Dyn_Tagged_Assignment_RHS (Call_Node, Expected_T)
         then
            Has_Dyn := True;
         end if;

         if Has_Dyn then
            declare
               CR : Node_Rec := Get_Node (Call_Node);
            begin
               CR.Is_Dispatching_Call := True;
               Set_Node (Call_Node, CR);
            end;
         end if;

         -- Propagate dispatching tag (or reject deferred abstract calls) on
         -- tag-indeterminate controlling actuals unless this call itself is
         -- tag-indeterminate and nested inside an enclosing controlling call.
         if not Node_Vecs.Is_Empty (Tag_Indet_A) then
            if Has_Dyn then
               for It_80 in 1 .. Natural (Node_Vecs.Length (Tag_Indet_A)) loop
                  declare
                     Act : constant Node_Id := Node_Vecs.Element (Tag_Indet_A, It_80);
                  begin
                     Propagate_Tag_Indeterminate (Act, Is_Dyn => True);
                  end;
               end loop;
            elsif Has_Stat
              or else not Is_Parent_Controlling_Call_Actual (S, Call_Node, Ctrl_T, Expected_T)
            then
               for It_81 in 1 .. Natural (Node_Vecs.Length (Tag_Indet_A)) loop
                  declare
                     Act : constant Node_Id := Node_Vecs.Element (Tag_Indet_A, It_81);
                  begin
                     Propagate_Tag_Indeterminate (Act, Is_Dyn => False);
                  end;
               end loop;
            end if;
         end if;
      end if;

      -- RM 3.9.3(7): non-dispatching call to abstract subprogram is illegal
      -- (unless tag-indeterminate controlling actual deferred to enclosing call)
      if D_Rec.Is_Abstract and then not Has_Dyn then
         if Has_Stat
           or else not Is_Parent_Controlling_Call_Actual (S, Call_Node, Ctrl_T, Expected_T)
         then
            Sem_Error
              (S, Call_Node,
               "cannot make a non-dispatching call to abstract subprogram '"
               & Name_Text (Get_Node (First_Def_Name (Subp_Decl)).Name) & "'");
         end if;
      end if;
   end Check_Dispatching_Call;

   -- Shared argument binding, out/in-out variable checking, and dispatching
   -- verification for function calls, procedure/entry calls, and access calls.
   procedure Bind_And_Check_Call_Args
     (S           : Sem_Context;
      Call_Node   : Node_Id;
      Target_Decl : Node_Id;
      Formals     : Formal_Vecs.Vector;
      Arg_List    : List_Slice;
      Check_Disp  : Boolean;
      Expected_T  : Node_Id := Nil_Node_Id)
   is
      CR          : constant Node_Rec := Get_Node (Call_Node);
      Num_F       : constant Natural := Natural (Formal_Vecs.Length (Formals));
      Matched     : array (1 .. Num_F) of Node_Id := (others => Nil_Node_Id);
      Matched_Vec : Node_Vecs.Vector;
      Pos_Idx     : Natural := 0;
      Ctrl_T      : Node_Id := Nil_Node_Id;
   begin
      if Check_Disp then
         Ctrl_T := Find_Controlling_Type (S, Target_Decl);
      end if;
      for I in 1 .. List_Length (Arg_List) loop
         declare
            A_Id : constant Node_Id  := List_Item (Arg_List, I);
            AR   : constant Node_Rec := Get_Node (A_Id);
         begin
            if not Node_Valid (AR.C1) then
               Pos_Idx := Pos_Idx + 1;
               if Pos_Idx <= Num_F then
                  Matched (Pos_Idx) := AR.C2;
               end if;
            else
               declare
                  FL : constant Name_Id := Lower_Name (AR.C1);
               begin
                  for K in 1 .. Num_F loop
                     if Formal_Vecs.Element (Formals, K).Name_Lower = FL then
                        Matched (K) := AR.C2;
                        Set_Name_Sem
                          (AR.C1, Formal_Vecs.Element (Formals, K).Def_Name,
                           Formal_Vecs.Element (Formals, K).Spec_Node,
                           Formal_Vecs.Element (Formals, K).Param_Type);
                        exit;
                     end if;
                  end loop;
               end;
            end if;
         end;
      end loop;

      for K in 1 .. Num_F loop
         Node_Vecs.Append (Matched_Vec, Matched (K));
         if Node_Valid (Matched (K)) then
            declare
               FE        : constant Formal_Param := Formal_Vecs.Element (Formals, K);
               Ctrl_PT   : Node_Id := FE.Param_Type;
               Is_Ctrl_F : Boolean := False;
               Exp_T     : Node_Id := FE.Param_Type;
            begin
               if FE.Is_Access and then Node_Valid (FE.Param_Type)
                 and then Is_Access_To_Object (FE.Param_Type)
               then
                  Ctrl_PT := Designated_Type (FE.Param_Type);
               end if;
               Is_Ctrl_F :=
                 Node_Valid (Ctrl_T) and then Node_Valid (Ctrl_PT)
                 and then Full_Type_Decl (Specific_Type_Of (Ctrl_PT)) = Ctrl_T;
               if FE.Is_Access and then Node_Valid (FE.Param_Type)
                 and then not Is_Access (FE.Param_Type)
               then
                  Exp_T := Make_Anon_Access_Type (S, CR.Unit, CR.Span, FE.Param_Type);
               end if;
               Resolve_Expr (S, Matched (K), Exp_T, Any_Class => Is_Ctrl_F);
               -- RM 6.4.1(5), 4.6(5): actual for out / in out parameter must be a writable variable
               if (FE.Mode = An_Out_Mode or else FE.Mode = An_In_Out_Mode)
                 and then not Is_Variable_Expr (S, Matched (K), Allow_Top_View_Conv => True)
               then
                  Sem_Error
                    (S, Matched (K),
                     "actual parameter for '"
                     & A95_Containers.Sel_Str (FE.Mode = An_Out_Mode, "out", "in out")
                     & "' mode must be a variable");
               end if;
            end;
         end if;
      end loop;

      if Check_Disp then
         Check_Dispatching_Call (S, Call_Node, Target_Decl, Formals, Matched_Vec, Expected_T);
      end if;
   end Bind_And_Check_Call_Args;

   -- =========================================================================
   -- Aggregate Resolution & Reclassification (RM 4.3)
   -- =========================================================================

   function Static_Choice_Matches_Val
     (S      : Sem_Context;
      Choice : Node_Id;
      Val    : A95_Univ.Static_Val;
      Disc_T : Node_Id) return Boolean
   is
      CR : constant Node_Rec := Get_Node (Choice);
   begin
      if CR.Elem_Kind = A_Definition and then CR.Def_Kind = An_Others_Choice then
         return True;
      elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Discrete_Range then
         Resolve_Range (S, Choice, Disc_T);
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Choice);
         begin
            if Info.Has_Static_Lo and then Info.Has_Static_Hi then
               if Val.Kind = SV_Int and then Info.Static_Lo.Kind = SV_Int
                 and then Info.Static_Hi.Kind = SV_Int
               then
                  return Val.Int_Val >= Info.Static_Lo.Int_Val
                    and then Val.Int_Val <= Info.Static_Hi.Int_Val;
               elsif Val.Kind = SV_Enum and then Info.Static_Lo.Kind = SV_Enum
                 and then Info.Static_Hi.Kind = SV_Enum
               then
                  return Val.Enum_Pos >= Info.Static_Lo.Enum_Pos
                    and then Val.Enum_Pos <= Info.Static_Hi.Enum_Pos;
               end if;
            end if;
         end;
      elsif CR.Elem_Kind = An_Expression then
         if not Node_Valid (CR.Sem_Type) then
            Resolve_Expr (S, Choice, Disc_T);
         end if;
         declare
            CV : constant Static_Val := Eval_Static (S, Choice);
         begin
            if Val.Kind = SV_Int and then CV.Kind = SV_Int then
               return Val.Int_Val = CV.Int_Val;
            elsif Val.Kind = SV_Enum and then CV.Kind = SV_Enum then
               return Val.Enum_Pos = CV.Enum_Pos;
            end if;
         end;
      end if;
      return False;
   end Static_Choice_Matches_Val;

   function Record_Type_Has_Variant_Part
     (S                : Sem_Context;
      Type_Decl        : Node_Id;
      Stop_At_Ancestor : Node_Id := Nil_Node_Id) return Boolean
   is
      FT     : constant Node_Id := Full_Type_Decl (Type_Decl);
      Stop_F : Node_Id := Nil_Node_Id;

      function Rec_Def_Has_Variant (Rec_Def : Node_Id) return Boolean is
      begin
         if not Node_Valid (Rec_Def)
           or else Get_Node (Rec_Def).Elem_Kind /= A_Definition
           or else Get_Node (Rec_Def).Def_Kind /= A_Record_Definition
         then
            return False;
         end if;
         for I in 1 .. List_Length (Get_Node (Rec_Def).L1) loop
            declare
               Item : constant Node_Id := List_Item (Get_Node (Rec_Def).L1, I);
            begin
               if Node_Valid (Item)
                 and then Get_Node (Item).Elem_Kind = A_Definition
                 and then Get_Node (Item).Def_Kind = A_Variant_Part
               then
                  return True;
               end if;
            end;
         end loop;
         return False;
      end Rec_Def_Has_Variant;
   begin
      if Node_Valid (Stop_At_Ancestor) then
         Stop_F := Full_Type_Decl (Stop_At_Ancestor);
      end if;
      if not Node_Valid (FT) or else FT = Stop_F then
         return False;
      end if;
      declare
         TR : constant Node_Rec := Get_Node (FT);
      begin
         if TR.Elem_Kind /= A_Declaration or else not Node_Valid (TR.C2) then
            return False;
         end if;
         declare
            VR : constant Node_Rec := Get_Node (TR.C2);
         begin
            if VR.Elem_Kind = A_Definition and then VR.Def_Kind = A_Type_Definition then
               case VR.Type_Kind is
                  when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                     return Rec_Def_Has_Variant (VR.C1);
                  when A_Derived_Record_Extension_Definition =>
                     declare
                        Par_T : constant Node_Id := Parent_Type_Of_Derived (S, FT);
                     begin
                        if Node_Valid (Par_T) and then Full_Type_Decl (Par_T) /= FT
                          and then Record_Type_Has_Variant_Part (S, Par_T, Stop_At_Ancestor)
                        then
                           return True;
                        end if;
                     end;
                     return Rec_Def_Has_Variant (VR.C2);
                  when A_Derived_Type_Definition =>
                     declare
                        Par_T : constant Node_Id := Parent_Type_Of_Derived (S, FT);
                     begin
                        if Node_Valid (Par_T) and then Full_Type_Decl (Par_T) /= FT then
                           return Record_Type_Has_Variant_Part (S, Par_T, Stop_At_Ancestor);
                        end if;
                     end;
                  when others =>
                     null;
               end case;
            end if;
         end;
      end;
      return False;
   end Record_Type_Has_Variant_Part;

   procedure Resolve_Record_Or_Extension_Aggregate
     (S          : Sem_Context;
      Agg        : Node_Id;
      Expected_T : Node_Id)
   is
      Rec         : Node_Rec := Get_Node (Agg);
      Is_Ext      : constant Boolean := (Rec.Expr_Kind = An_Extension_Aggregate);
      Anc_T       : Node_Id := Nil_Node_Id;
      All_Comps   : Comp_Vecs.Vector;
      Fixed_Comps : Comp_Vecs.Vector;
      Active_Comps : Comp_Vecs.Vector;
      Stop_Anc    : Node_Id := Nil_Node_Id;
      Has_VP      : Boolean := False;
      Non_Static_Variant : Boolean := False;
   begin
      if Is_Abstract_Type (Expected_T) then
         Sem_Error (S, Agg, "aggregate cannot have an abstract type");
      end if;

      if Is_Ext then
         -- RM 4.3.2: Ancestor part is a subtype mark or expression of a proper specific ancestor
         declare
            Anc_Mark : constant Node_Id := Try_Lookup_Subtype_Mark (S, Rec.C1);
         begin
            if Node_Valid (Anc_Mark) then
               Anc_T := Resolve_Subtype_Mark (S, Rec.C1);
            else
               Anc_T := Resolve_Expr (S, Rec.C1, Nil_Node_Id);
            end if;
         end;

         if not Node_Valid (Anc_T) or else not Is_Tagged (Anc_T)
           or else Is_Class_Wide (Anc_T)
           or else not Is_Ancestor_Of (Specific_Type_Of (Anc_T), Specific_Type_Of (Expected_T))
           or else Full_Type_Decl (Anc_T) = Full_Type_Decl (Expected_T)
         then
            if Node_Valid (Anc_T) and then Is_Class_Wide (Anc_T) then
               Sem_Error
                 (S, Rec.C1,
                  "ancestor part of extension aggregate cannot be class-wide (RM 4.3.2(5))");
            elsif Node_Valid (Anc_T)
              and then Full_Type_Decl (Anc_T) = Full_Type_Decl (Expected_T)
            then
               Sem_Error
                 (S, Rec.C1,
                  "ancestor part of extension aggregate must be a proper ancestor type (RM 4.3.2(5))");
            else
               Sem_Error
                 (S, Rec.C1,
                  "ancestor part of extension aggregate must be an ancestor tagged type of target");
            end if;
         end if;
         Stop_Anc := Anc_T;
      else
         -- Reclassify to A_Record_Aggregate
         Rec.Expr_Kind := A_Record_Aggregate;
      end if;

      -- Reclassify all component associations to A_Record_Component_Association
      for I in 1 .. List_Length (Rec.L1) loop
         declare
            A_Id : constant Node_Id := List_Item (Rec.L1, I);
            AR   : Node_Rec := Get_Node (A_Id);
         begin
            AR.Assoc_Kind := A_Record_Component_Association;
            Set_Node (A_Id, AR);
         end;
      end loop;

      -- Collect fixed components + discriminants (excluding variant components first)
      Collect_Record_Components
        (S, Expected_T,
         Stop_At_Ancestor => Stop_Anc,
         Include_Variants => False,
         Comps            => Fixed_Comps);

      -- Also collect all components (including all variants) for inactive-variant detection
      Collect_Record_Components
        (S, Expected_T,
         Stop_At_Ancestor => Stop_Anc,
         Include_Variants => True,
         Comps            => All_Comps);

      Has_VP := Record_Type_Has_Variant_Part (S, Expected_T, Stop_Anc);

      -- Null record aggregate / null extension
      if List_Length (Rec.L1) = 0 then
         if not Comp_Vecs.Is_Empty (Fixed_Comps) then
            Sem_Error (S, Agg, "null record aggregate used for non-empty record type");
         end if;
         Rec.Sem_Type := Expected_T;
         Set_Node (Agg, Rec);
         return;
      end if;

      declare
         Num_Assocs       : constant Natural := List_Length (Rec.L1);
         Assoc_Resolved   : array (1 .. Num_Assocs) of Boolean := (others => False);
         Num_Discs        : Natural := 0;
         Others_Assoc_Idx : Natural := 0;
      begin
         for It_82 in 1 .. Natural (Comp_Vecs.Length (Fixed_Comps)) loop
            declare
               FC : constant Record_Comp := Comp_Vecs.Element (Fixed_Comps, It_82);
            begin
               if FC.Is_Discrim then
                  Num_Discs := Num_Discs + 1;
               end if;
            end;
         end loop;

         -- Locate any 'others' association index
         for I in 1 .. Num_Assocs loop
            declare
               AR : constant Node_Rec := Get_Node (List_Item (Rec.L1, I));
            begin
               if List_Length (AR.L1) >= 1 then
                  declare
                     Ch0 : constant Node_Rec := Get_Node (List_Item (AR.L1, 1));
                  begin
                     if Ch0.Elem_Kind = A_Definition
                       and then Ch0.Def_Kind = An_Others_Choice
                     then
                        Others_Assoc_Idx := I;
                     end if;
                  end;
               end if;
            end;
         end loop;

         -- Determine active component list (RM 4.3.1(17))
         if not Has_VP then
            Comp_Vecs.Copy_Vector (Active_Comps, Fixed_Comps);
         else
            declare
               Disc_Vals  : array (1 .. Natural'Max (1, Num_Discs)) of Static_Val;
               Disc_Exprs : array (1 .. Natural'Max (1, Num_Discs)) of Node_Id :=
                 (others => Nil_Node_Id);

               procedure Collect_Active_Items (Items : List_Slice) is
               begin
                  for I in 1 .. List_Length (Items) loop
                     declare
                        Item : constant Node_Id := List_Item (Items, I);
                     begin
                        if Node_Valid (Item) then
                           declare
                              IR : constant Node_Rec := Get_Node (Item);
                           begin
                              if IR.Elem_Kind = A_Declaration
                                and then IR.Decl_Kind = A_Component_Declaration
                              then
                                 Append_Comp_Decl (S, Item, Active_Comps);
                              elsif IR.Elem_Kind = A_Definition
                                and then IR.Def_Kind = A_Variant_Part
                              then
                                 declare
                                    D_Low      : constant Name_Id := Lower_Name (IR.C1);
                                    Disc_K     : Natural := 0;
                                    Gov_Val    : Static_Val := Make_SV_None;
                                    Gov_Type   : Node_Id := Nil_Node_Id;
                                 begin
                                    for K in 1 .. Num_Discs loop
                                       if Comp_Vecs.Element (Fixed_Comps, K).Name_Lower = D_Low then
                                          Disc_K := K;
                                          exit;
                                       end if;
                                    end loop;

                                    if Disc_K > 0 then
                                       Gov_Val  := Disc_Vals (Disc_K);
                                       Gov_Type := Comp_Vecs.Element (Fixed_Comps, Disc_K).Comp_Type;
                                    else
                                       -- RM 4.3.1(17): Governing discriminant may belong to an
                                       -- ancestor type and be constrained by a derived type's
                                       -- parent subtype indication (e.g. `new Parent (B => False)`).
                                       declare
                                          Cur_D : Node_Id := Full_Type_Decl (Expected_T);
                                       begin
                                          for Step in 1 .. 16 loop
                                             exit when not Node_Valid (Cur_D);
                                             declare
                                                DR  : constant Node_Rec := Get_Node (Cur_D);
                                                Par : constant Node_Id := Parent_Type_Of_Derived (S, Cur_D);
                                             begin
                                                exit when not Node_Valid (DR.C2)
                                                  or else Get_Node (DR.C2).Def_Kind /= A_Type_Definition
                                                  or else (Get_Node (DR.C2).Type_Kind /= A_Derived_Type_Definition and then Get_Node (DR.C2).Type_Kind /= A_Derived_Record_Extension_Definition);
                                                declare
                                                   SI : constant Node_Id := Get_Node (DR.C2).C1;
                                                begin
                                                   if Node_Valid (SI)
                                                     and then Get_Node (SI).Def_Kind = A_Subtype_Indication
                                                     and then Node_Valid (Get_Node (SI).C2)
                                                     and then Get_Node (Get_Node (SI).C2).Constraint_Kind =
                                                       A_Discriminant_Constraint
                                                   then
                                                      declare
                                                         P_Comps : Comp_Vecs.Vector;
                                                         P_Discs : Comp_Vecs.Vector;
                                                         CL      : constant List_Slice :=
                                                           Get_Node (Get_Node (SI).C2).L1;
                                                         Pos_I   : Natural := 0;
                                                         Found_E : Node_Id := Nil_Node_Id;
                                                      begin
                                                         if Node_Valid (Par) then
                                                            Collect_Record_Components
                                                              (S, Par, Nil_Node_Id, False, P_Comps);
                                                            for It_83 in 1 .. Natural (Comp_Vecs.Length (P_Comps)) loop
                                                               declare
                                                                  C : constant Record_Comp := Comp_Vecs.Element (P_Comps, It_83);
                                                               begin
                                                                  if C.Is_Discrim then
                                                                     Comp_Vecs.Append (P_Discs, C);
                                                                  end if;
                                                               end;
                                                            end loop;
                                                         end if;
                                                         for AI in 1 .. List_Length (CL) loop
                                                            declare
                                                               AN : constant Node_Id := List_Item (CL, AI);
                                                               AR : constant Node_Rec := Get_Node (AN);
                                                            begin
                                                               if List_Length (AR.L1) = 0 then
                                                                  Pos_I := Pos_I + 1;
                                                                  if Pos_I <= Natural (Comp_Vecs.Length (P_Discs))
                                                                    and then Comp_Vecs.Element (P_Discs, Pos_I).Name_Lower = D_Low
                                                                  then
                                                                     Found_E  := AR.C2;
                                                                     Gov_Type := Comp_Vecs.Element (P_Discs, Pos_I).Comp_Type;
                                                                     exit;
                                                                  end if;
                                                               else
                                                                  for SJ in 1 .. List_Length (AR.L1) loop
                                                                     if Lower_Name (List_Item (AR.L1, SJ)) = D_Low then
                                                                        Found_E := AR.C2;
                                                                        for It_84 in 1 .. Natural (Comp_Vecs.Length (P_Discs)) loop
                                                                           declare
                                                                              PD : constant Record_Comp := Comp_Vecs.Element (P_Discs, It_84);
                                                                           begin
                                                                              if PD.Name_Lower = D_Low then
                                                                                 Gov_Type := PD.Comp_Type;
                                                                                 exit;
                                                                              end if;
                                                                           end;
                                                                        end loop;
                                                                        exit;
                                                                     end if;
                                                                  end loop;
                                                                  exit when Node_Valid (Found_E);
                                                               end if;
                                                            end;
                                                         end loop;
                                                         if Node_Valid (Found_E) then
                                                            -- Check if constrained by a new discriminant of Expected_T
                                                            if Get_Node (Found_E).Elem_Kind = An_Expression
                                                              and then Get_Node (Found_E).Expr_Kind = An_Identifier
                                                            then
                                                               declare
                                                                  FL : constant Name_Id := Lower_Name (Found_E);
                                                               begin
                                                                  for K in 1 .. Num_Discs loop
                                                                     if Comp_Vecs.Element (Fixed_Comps, K).Name_Lower = FL then
                                                                        Gov_Val := Disc_Vals (K);
                                                                        if not Node_Valid (Gov_Type) then
                                                                           Gov_Type := Comp_Vecs.Element (Fixed_Comps, K).Comp_Type;
                                                                        end if;
                                                                        exit;
                                                                     end if;
                                                                  end loop;
                                                               end;
                                                            end if;
                                                            if Gov_Val.Kind = SV_None then
                                                               Gov_Val := Eval_Static (S, Found_E);
                                                            end if;
                                                            exit;
                                                         end if;
                                                      end;
                                                   end if;
                                                end;
                                                exit when not Node_Valid (Par) or else Full_Type_Decl (Par) = Cur_D;
                                                Cur_D := Full_Type_Decl (Par);
                                             end;
                                          end loop;
                                       end;
                                    end if;

                                    if Gov_Val.Kind /= SV_None then
                                       for V_Idx in 1 .. List_Length (IR.L1) loop
                                          declare
                                             VN        : constant Node_Id  := List_Item (IR.L1, V_Idx);
                                             VR2       : constant Node_Rec := Get_Node (VN);
                                             Matched_V : Boolean := False;
                                          begin
                                             for Ch_Idx in 1 .. List_Length (VR2.L1) loop
                                                if Static_Choice_Matches_Val
                                                     (S, List_Item (VR2.L1, Ch_Idx),
                                                      Gov_Val,
                                                      Gov_Type)
                                                then
                                                   Matched_V := True;
                                                   exit;
                                                end if;
                                             end loop;

                                             if Matched_V then
                                                Collect_Active_Items (VR2.L2);
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                    else
                                       Non_Static_Variant := True;
                                       declare
                                          Err_N : Node_Id := Agg;
                                       begin
                                          if Disc_K > 0 and then Node_Valid (Disc_Exprs (Disc_K)) then
                                             Err_N := Disc_Exprs (Disc_K);
                                          end if;
                                          Sem_Error
                                            (S,
                                             Err_N,
                                             "discriminant governing a variant part in record aggregate must be static (RM 4.3.1(17))");
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end Collect_Active_Items;

               procedure Collect_Active_For_Type
                 (Type_Decl : Node_Id;
                  Stop_At   : Node_Id)
               is
                  FT     : constant Node_Id := Full_Type_Decl (Type_Decl);
                  Stop_F : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Stop_At) then
                     Stop_F := Full_Type_Decl (Stop_At);
                  end if;
                  if not Node_Valid (FT) or else FT = Stop_F then
                     return;
                  end if;
                  declare
                     TR : constant Node_Rec := Get_Node (FT);
                  begin
                     if TR.Elem_Kind /= A_Declaration or else not Node_Valid (TR.C2) then
                        return;
                     end if;
                     declare
                        VR : constant Node_Rec := Get_Node (TR.C2);
                     begin
                        if VR.Elem_Kind = A_Definition
                          and then VR.Def_Kind = A_Type_Definition
                        then
                           case VR.Type_Kind is
                              when A_Record_Type_Definition
                                 | A_Tagged_Record_Type_Definition
                              =>
                                 if Node_Valid (VR.C1)
                                   and then Get_Node (VR.C1).Def_Kind = A_Record_Definition
                                 then
                                    Collect_Active_Items (Get_Node (VR.C1).L1);
                                 end if;

                              when A_Derived_Record_Extension_Definition =>
                                 declare
                                    Par_T : constant Node_Id := Parent_Type_Of_Derived (S, FT);
                                 begin
                                    if Node_Valid (Par_T) and then Full_Type_Decl (Par_T) /= FT then
                                       Collect_Active_For_Type (Par_T, Stop_At);
                                    end if;
                                 end;
                                 if Node_Valid (VR.C2)
                                   and then Get_Node (VR.C2).Def_Kind = A_Record_Definition
                                 then
                                    Collect_Active_Items (Get_Node (VR.C2).L1);
                                 end if;

                              when A_Derived_Type_Definition =>
                                 declare
                                    Par_T : constant Node_Id := Parent_Type_Of_Derived (S, FT);
                                 begin
                                    if Node_Valid (Par_T) and then Full_Type_Decl (Par_T) /= FT then
                                       Collect_Active_For_Type (Par_T, Stop_At);
                                    end if;
                                 end;

                              when others =>
                                 null;
                           end case;
                        end if;
                     end;
                  end;
               end Collect_Active_For_Type;
            begin
               -- Pre-resolve discriminant expressions so active variants are known
               for D_Idx in 1 .. Num_Discs loop
                  declare
                     D_Low     : constant Name_Id := Comp_Vecs.Element (Fixed_Comps, D_Idx).Name_Lower;
                     D_Type    : constant Node_Id := Comp_Vecs.Element (Fixed_Comps, D_Idx).Comp_Type;
                     Src_Assoc : Natural := 0;
                     All_Pos_To_D : Boolean := (D_Idx <= Num_Assocs);
                  begin
                     if All_Pos_To_D then
                        for P in 1 .. D_Idx loop
                           if List_Length (Get_Node (List_Item (Rec.L1, P)).L1) > 0 then
                              All_Pos_To_D := False;
                              exit;
                           end if;
                        end loop;
                     end if;

                     if All_Pos_To_D then
                        Src_Assoc := D_Idx;
                     else
                        for I in 1 .. Num_Assocs loop
                           declare
                              AR : constant Node_Rec := Get_Node (List_Item (Rec.L1, I));
                           begin
                              for J in 1 .. List_Length (AR.L1) loop
                                 declare
                                    Ch_Id : constant Node_Id  := List_Item (AR.L1, J);
                                    Ch_R  : constant Node_Rec := Get_Node (Ch_Id);
                                 begin
                                    if not (Ch_R.Elem_Kind = A_Definition
                                            and then Ch_R.Def_Kind = An_Others_Choice)
                                      and then Lower_Name (Ch_Id) = D_Low
                                    then
                                       Src_Assoc := I;
                                       exit;
                                    end if;
                                 end;
                              end loop;
                           end;
                           exit when Src_Assoc > 0;
                        end loop;
                        if Src_Assoc = 0 and then Others_Assoc_Idx > 0 then
                           Src_Assoc := Others_Assoc_Idx;
                        end if;
                     end if;

                     if Src_Assoc > 0 then
                        declare
                           DE : constant Node_Id :=
                             Get_Node (List_Item (Rec.L1, Src_Assoc)).C2;
                        begin
                           Disc_Exprs (D_Idx) := DE;
                           if not Assoc_Resolved (Src_Assoc) then
                              Resolve_Expr (S, DE, D_Type);
                              Assoc_Resolved (Src_Assoc) := True;
                           end if;
                           Disc_Vals (D_Idx) := Eval_Static (S, DE);
                        end;
                     end if;
                  end;
               end loop;

               for K in 1 .. Num_Discs loop
                  Comp_Vecs.Append (Active_Comps, Comp_Vecs.Element (Fixed_Comps, K));
               end loop;
               Collect_Active_For_Type (Expected_T, Stop_Anc);
            end;
         end if;

         -- Match aggregate associations against Active_Comps ONLY
         declare
            Num_Active  : constant Natural := Natural (Comp_Vecs.Length (Active_Comps));
            Covered     : array (1 .. Natural'Max (1, Num_Active)) of Boolean :=
              (others => False);
            Has_Named   : Boolean := False;
            Has_Others  : Boolean := False;
            Others_Expr : Node_Id := Nil_Node_Id;
            Pos_Idx     : Natural := 0;
         begin
            for I in 1 .. Num_Assocs loop
               declare
                  A_Id   : constant Node_Id  := List_Item (Rec.L1, I);
                  AR     : constant Node_Rec := Get_Node (A_Id);
                  Num_Ch : constant Natural  := List_Length (AR.L1);
               begin
                  if Has_Others then
                     Sem_Error (S, A_Id, "'others' choice must be the last association in aggregate");
                  end if;

                  if Num_Ch = 0 then
                     -- Positional component association (matched ONLY against active components)
                     if Has_Named then
                        Sem_Error
                          (S, A_Id,
                           "positional component association cannot follow named association");
                     end if;
                     Pos_Idx := Pos_Idx + 1;
                     if Pos_Idx > Num_Active then
                        if not Non_Static_Variant then
                           Sem_Error (S, A_Id, "too many positional components in record aggregate");
                        end if;
                     else
                        Covered (Pos_Idx) := True;
                        if not Assoc_Resolved (I) then
                           Resolve_Expr (S, AR.C2, Comp_Vecs.Element (Active_Comps, Pos_Idx).Comp_Type);
                           Assoc_Resolved (I) := True;
                        end if;
                     end if;
                  else
                     Has_Named := True;
                     declare
                        Expected_Comp_T : Node_Id := Nil_Node_Id;
                        Is_Others_Assoc : Boolean := False;
                     begin
                        for J in 1 .. Num_Ch loop
                           declare
                              Ch_Id : constant Node_Id  := List_Item (AR.L1, J);
                              Ch_R  : constant Node_Rec := Get_Node (Ch_Id);
                           begin
                              if Ch_R.Elem_Kind = A_Definition
                                and then Ch_R.Def_Kind = An_Others_Choice
                              then
                                 if Num_Ch > 1 then
                                    Sem_Error (S, Ch_Id, "'others' must appear alone in choice list");
                                 end if;
                                 Has_Others      := True;
                                 Is_Others_Assoc := True;
                                 Others_Expr     := AR.C2;
                              else
                                 declare
                                    Ch_Low  : constant Name_Id := Lower_Name (Ch_Id);
                                    Found_K : Natural := 0;
                                 begin
                                    for K in 1 .. Num_Active loop
                                       if Comp_Vecs.Element (Active_Comps, K).Name_Lower = Ch_Low then
                                          Found_K := K;
                                          exit;
                                       end if;
                                    end loop;

                                    if Found_K = 0 then
                                       -- Check if it names a component from an inactive variant
                                       declare
                                          Inact_K : Natural := 0;
                                       begin
                                          for K in 1 .. Natural (Comp_Vecs.Length (All_Comps)) loop
                                             if Comp_Vecs.Element (All_Comps, K).Name_Lower = Ch_Low then
                                                Inact_K := K;
                                                exit;
                                             end if;
                                          end loop;

                                          if Inact_K > 0 then
                                             if not Non_Static_Variant then
                                                Sem_Error
                                                  (S, Ch_Id,
                                                   "component '"
                                                   & Name_Text (Ch_R.Name)
                                                   & "' is not present in the active variant (RM 4.3.1)");
                                             end if;
                                             if not Node_Valid (Expected_Comp_T) then
                                                Expected_Comp_T :=
                                                  Comp_Vecs.Element (All_Comps, Inact_K).Comp_Type;
                                             end if;
                                          else
                                             Sem_Error
                                               (S, Ch_Id,
                                                "no component named '"
                                                & Name_Text (Ch_R.Name) & "' in record type");
                                          end if;
                                       end;
                                    else
                                       if Covered (Found_K) then
                                          Sem_Error
                                            (S, Ch_Id,
                                             "duplicate component '"
                                             & Name_Text (Ch_R.Name) & "' in record aggregate");
                                       end if;
                                       Covered (Found_K) := True;
                                       Set_Name_Sem
                                         (Ch_Id,
                                          Comp_Vecs.Element (Active_Comps, Found_K).Def_Name,
                                          Comp_Vecs.Element (Active_Comps, Found_K).Decl_Node,
                                          Comp_Vecs.Element (Active_Comps, Found_K).Comp_Type);
                                       if not Node_Valid (Expected_Comp_T) then
                                          Expected_Comp_T :=
                                            Comp_Vecs.Element (Active_Comps, Found_K).Comp_Type;
                                       elsif Base_Type_Decl (Expected_Comp_T) /=
                                             Base_Type_Decl
                                               (Comp_Vecs.Element (Active_Comps, Found_K).Comp_Type)
                                       then
                                          Sem_Error
                                            (S, Ch_Id,
                                             "components in same choice list must have the same type");
                                       end if;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;

                        if not Is_Others_Assoc and then not Assoc_Resolved (I) then
                           Resolve_Expr (S, AR.C2, Expected_Comp_T);
                           Assoc_Resolved (I) := True;
                        end if;
                     end;
                  end if;
               end;
            end loop;

            -- Resolve others => Expr against uncovered active components
            if Has_Others and then Node_Valid (Others_Expr) then
               declare
                  Others_T : Node_Id := Nil_Node_Id;
               begin
                  for K in 1 .. Num_Active loop
                     if not Covered (K) then
                        if not Node_Valid (Others_T) then
                           Others_T := Comp_Vecs.Element (Active_Comps, K).Comp_Type;
                        elsif Base_Type_Decl (Others_T) /=
                              Base_Type_Decl (Comp_Vecs.Element (Active_Comps, K).Comp_Type)
                        then
                           Sem_Error
                             (S, Others_Expr,
                              "components covered by 'others' must have the same type");
                           exit;
                        end if;
                        Covered (K) := True;
                     end if;
                  end loop;
                  if Others_Assoc_Idx = 0 or else not Assoc_Resolved (Others_Assoc_Idx) then
                     Resolve_Expr (S, Others_Expr, Others_T);
                  end if;
               end;
            end if;

            -- Verify all active components are covered
            if not Non_Static_Variant then
               for K in 1 .. Num_Active loop
                  if not Covered (K) then
                     Sem_Error
                       (S, Agg,
                        "missing value for component '"
                        & Name_Text (Get_Node (Comp_Vecs.Element (Active_Comps, K).Def_Name).Name)
                        & "' in record aggregate");
                  end if;
               end loop;
            end if;
         end;
      end;

      Rec.Sem_Type := Expected_T;
      Set_Node (Agg, Rec);
   end Resolve_Record_Or_Extension_Aggregate;

   type Arr_Choice_Info is record
      Choice_Node : Node_Id := Nil_Node_Id;
      Is_Static   : Boolean := False;
      Is_Empty    : Boolean := False;
      Lo          : Big_Int;
      Hi          : Big_Int;
   end record;

   package Arr_Choice_Vecs is new A95_Containers.Vectors (Positive, Arr_Choice_Info);

   -- RM 4.3.3(10-15): Determine whether an array aggregate has an applicable index constraint
   function Has_Applicable_Index_Constraint
     (Agg   : Node_Id;
      Arr_T : Node_Id) return Boolean
   is
      Cur : Node_Id := Agg;
   begin
      if not Is_Unconstrained (Arr_T) then
         return True;
      end if;

      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            Par : constant Node_Id := Get_Node (Cur).Parent;
         begin
            exit when not Node_Valid (Par);
            declare
               PR : constant Node_Rec := Get_Node (Par);
            begin
               if PR.Elem_Kind = An_Association
                 and then (PR.Assoc_Kind = An_Array_Component_Association or else PR.Assoc_Kind = A_Record_Component_Association)
               then
                  if PR.Assoc_Kind = A_Record_Component_Association then
                     return True;
                  end if;
                  -- RM 4.3.3(10), 3.6(11): An array aggregate that is a component of an
                  -- enclosing array-of-arrays (distinct base array type from Arr_T) has
                  -- an applicable index constraint from the outer array's component subtype.
                  if Node_Valid (PR.Parent)
                    and then Get_Node (PR.Parent).Elem_Kind = An_Expression
                    and then (Get_Node (PR.Parent).Expr_Kind = A_Positional_Array_Aggregate or else Get_Node (PR.Parent).Expr_Kind = A_Named_Array_Aggregate)
                    and then Node_Valid (Get_Node (PR.Parent).Sem_Type)
                    and then Base_Type_Decl (Get_Node (PR.Parent).Sem_Type) /=
                      Base_Type_Decl (Arr_T)
                  then
                     return True;
                  end if;
                  Cur := Par;
               elsif PR.Elem_Kind = An_Expression
                 and then (PR.Expr_Kind = A_Record_Aggregate or else PR.Expr_Kind = A_Positional_Array_Aggregate or else PR.Expr_Kind = A_Named_Array_Aggregate)
               then
                  Cur := Par;
               elsif PR.Elem_Kind = A_Statement
                 and then PR.Stmt_Kind = An_Assignment_Statement
                 and then PR.C2 = Cur
               then
                  return True;
               elsif PR.Elem_Kind = A_Declaration
                 and then (PR.Decl_Kind = A_Variable_Declaration or else PR.Decl_Kind = A_Constant_Declaration)
                 and then PR.C2 = Cur
               then
                  if Node_Valid (PR.C1)
                    and then Get_Node (PR.C1).Elem_Kind = A_Definition
                    and then Get_Node (PR.C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (PR.C1).C2)
                  then
                     return True;
                  end if;
                  return False;
               elsif PR.Elem_Kind = A_Declaration
                 and then PR.Decl_Kind = A_Component_Declaration
                 and then PR.C2 = Cur
               then
                  return True;
               elsif PR.Elem_Kind = A_Definition
                 and then PR.Def_Kind = A_Subtype_Indication
               then
                  return Node_Valid (PR.C2);
               else
                  return False;
               end if;
            end;
         end;
      end loop;

      return False;
   end Has_Applicable_Index_Constraint;

   procedure Resolve_Array_Aggregate_Dim
     (S     : Sem_Context;
      Agg   : Node_Id;
      Arr_T : Node_Id;
      Dim   : Positive)
   is
      NDims           : constant Natural := Array_Dimensions (Arr_T);
      Idx_T           : constant Node_Id := Array_Index_Type (Arr_T, Dim);
      Comp_T          : constant Node_Id := Array_Component_Type (Arr_T);
      Rec             : Node_Rec := Get_Node (Agg);
      Num_A           : constant Natural := List_Length (Rec.L1);
      Has_Pos         : Boolean := False;
      Has_Nam         : Boolean := False;
      Has_Oth         : Boolean := False;
      Has_Dyn_Choice  : Boolean := False;
      Dyn_Choice_Node : Node_Id := Nil_Node_Id;
      Choices         : Arr_Choice_Vecs.Vector;
   begin
      if Rec.Expr_Kind = An_Extension_Aggregate then
         Sem_Error (S, Agg, "extension aggregate cannot be used for array type");
         return;
      end if;

      -- Stamp Sem_Type before resolving component subaggregates so inner
      -- array-of-arrays aggregates see the outer aggregate's type for RM 4.3.3(10).
      if not Node_Valid (Rec.Sem_Type) then
         Rec.Sem_Type := Arr_T;
         Set_Node (Agg, Rec);
      end if;

      for I in 1 .. Num_A loop
         declare
            A_Id   : constant Node_Id := List_Item (Rec.L1, I);
            AR     : Node_Rec := Get_Node (A_Id);
            Num_Ch : constant Natural := List_Length (AR.L1);
         begin
            AR.Assoc_Kind := An_Array_Component_Association;
            Set_Node (A_Id, AR);

            if Has_Oth then
               Sem_Error (S, A_Id, "'others' choice must be last in array aggregate");
            end if;

            if Num_Ch = 0 then
               if Has_Nam then
                  Sem_Error (S, A_Id, "cannot mix positional and named choices in array aggregate");
               end if;
               Has_Pos := True;
            else
               for J in 1 .. Num_Ch loop
                  declare
                     Ch_Id : constant Node_Id  := List_Item (AR.L1, J);
                     Ch_R  : constant Node_Rec := Get_Node (Ch_Id);
                  begin
                     if Ch_R.Elem_Kind = A_Definition and then Ch_R.Def_Kind = An_Others_Choice then
                        if Num_Ch > 1 then
                           Sem_Error (S, Ch_Id, "'others' must appear alone in choice list");
                        end if;
                        Has_Oth := True;
                     else
                        if Has_Pos then
                           Sem_Error
                             (S, Ch_Id,
                              "cannot mix positional and named choices in array aggregate");
                        end if;
                        Has_Nam := True;

                        declare
                           CI    : Arr_Choice_Info;
                           Lo_Ok : Boolean := False;
                           Hi_Ok : Boolean := False;
                        begin
                           CI.Choice_Node := Ch_Id;

                           if Ch_R.Elem_Kind = A_Definition
                             and then Ch_R.Def_Kind = A_Discrete_Range
                           then
                              Resolve_Range (S, Ch_Id, Idx_T);
                              declare
                                 Info     : constant Sem_Info_Rec := Get_Sem (S, Ch_Id);
                                 Sub_Stat : Boolean := True;
                              begin
                                 if Ch_R.Disc_Range_Kind = A_Discrete_Subtype_Indication
                                   and then not Node_Valid (Ch_R.C2)
                                   and then Node_Valid (Get_Node (Ch_Id).Sem_Type)
                                   and then not Is_Static_Subtype_In_View
                                                  (S, Get_Node (Ch_Id).Sem_Type)
                                 then
                                    Sub_Stat := False;
                                 end if;
                                 if Sub_Stat and then Info.Has_Static_Lo
                                   and then Info.Has_Static_Hi
                                 then
                                    Static_Val_To_Big (Info.Static_Lo, Lo_Ok, CI.Lo);
                                    Static_Val_To_Big (Info.Static_Hi, Hi_Ok, CI.Hi);
                                    if Lo_Ok and then Hi_Ok then
                                       CI.Is_Static := True;
                                       CI.Is_Empty  := (CI.Hi < CI.Lo);
                                    end if;
                                 end if;
                              end;
                           else
                              -- Could be discrete subtype mark or discrete expression
                              declare
                                 Sub_M : constant Node_Id := Try_Lookup_Subtype_Mark (S, Ch_Id);
                              begin
                                 if Node_Valid (Sub_M) and then Is_Discrete (Sub_M)
                                   and then Types_Match (S, Sub_M, Idx_T)
                                 then
                                    declare
                                       ST : constant Node_Id := Resolve_Subtype_Mark (S, Ch_Id);
                                    begin
                                       if Node_Valid (ST) then
                                          if not Has_Sem (ST)
                                            or else not Get_Sem (S, ST).Has_Static_Lo
                                          then
                                             Compute_Static_Bounds (S, ST);
                                          end if;
                                          if Is_Static_Subtype_In_View (S, ST)
                                            and then Has_Sem (ST)
                                            and then Get_Sem (S, ST).Has_Static_Lo
                                            and then Get_Sem (S, ST).Has_Static_Hi
                                          then
                                             Static_Val_To_Big
                                               (Get_Sem (S, ST).Static_Lo, Lo_Ok, CI.Lo);
                                             Static_Val_To_Big
                                               (Get_Sem (S, ST).Static_Hi, Hi_Ok, CI.Hi);
                                             if Lo_Ok and then Hi_Ok then
                                                CI.Is_Static := True;
                                                CI.Is_Empty  := (CI.Hi < CI.Lo);
                                             end if;
                                          end if;
                                       end if;
                                    end;
                                 else
                                    Resolve_Expr (S, Ch_Id, Idx_T);
                                    declare
                                       CV : constant Static_Val := Eval_Static (S, Ch_Id);
                                    begin
                                       Static_Val_To_Big (CV, Lo_Ok, CI.Lo);
                                       if Lo_Ok then
                                          CI.Hi        := CI.Lo;
                                          CI.Is_Static := True;
                                          CI.Is_Empty  := False;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;

                           if not CI.Is_Static or else CI.Is_Empty then
                              Has_Dyn_Choice := True;
                              if not Node_Valid (Dyn_Choice_Node) then
                                 Dyn_Choice_Node := Ch_Id;
                              end if;
                           end if;
                           Arr_Choice_Vecs.Append (Choices, CI);
                        end;
                     end if;
                  end;
               end loop;
            end if;

            -- Resolve component value (or sub-aggregate for multi-dimensional arrays)
            if Dim < NDims then
               if Node_Valid (AR.C2)
                 and then (Get_Node (AR.C2).Expr_Kind = A_Record_Aggregate or else Get_Node (AR.C2).Expr_Kind = A_Positional_Array_Aggregate or else Get_Node (AR.C2).Expr_Kind = A_Named_Array_Aggregate)
               then
                  Resolve_Array_Aggregate_Dim (S, AR.C2, Arr_T, Dim + 1);
               elsif Dim + 1 = NDims
                 and then Node_Valid (AR.C2)
                 and then Get_Node (AR.C2).Expr_Kind = A_String_Literal
                 and then Is_Character_Type (S, Comp_T)
               then
                  -- RM 4.3.3(6): string literal allowed as sub-aggregate of 1D character dimension
                  declare
                     SR : Node_Rec := Get_Node (AR.C2);
                  begin
                     if Base_Type_Decl (Comp_T) = S.Std.Wide_Char_Decl then
                        SR.Sem_Type := S.Std.Wide_String_Decl;
                     else
                        SR.Sem_Type := S.Std.String_Decl;
                     end if;
                     Set_Node (AR.C2, SR);
                     declare
                        Dummy_SV : constant Static_Val := Eval_Static (S, AR.C2);
                        pragma Unreferenced (Dummy_SV);
                     begin
                        null;
                     end;
                  end;
               else
                  Sem_Error (S, AR.C2, "expected sub-aggregate for multi-dimensional array");
               end if;
            else
               Resolve_Expr (S, AR.C2, Comp_T);
            end if;
         end;
      end loop;

      -- RM 4.3.3(10): 'others' choice requires an applicable index constraint
      if Has_Oth and then not Has_Applicable_Index_Constraint (Agg, Arr_T) then
         Sem_Error
           (S, Agg,
            "'others' choice in array aggregate requires an applicable index constraint (RM 4.3.3(10))");
      end if;

      -- RM 4.3.3(17): non-static or null discrete choice cannot be combined with other choices or 'others'
      if Has_Dyn_Choice and then (Natural (Arr_Choice_Vecs.Length (Choices)) > 1 or else Has_Oth) then
         Sem_Error
           (S, Dyn_Choice_Node,
            "non-static or null range choice in array aggregate cannot be combined with other choices or 'others' (RM 4.3.3(17))");
      end if;

      -- RM 4.3.3(16-17): check duplicate/overlapping choices and non-contiguous gaps
      if Has_Nam and then not Arr_Choice_Vecs.Is_Empty (Choices) then
         declare
            Has_Overlap    : Boolean := False;
            Non_Empty_Cnt  : Natural := 0;
            Min_Lo         : Big_Int := Zero;
            Max_Hi         : Big_Int := Zero;
            Total_Covered  : Big_Int := Zero;
            N_Ch           : constant Natural := Natural (Arr_Choice_Vecs.Length (Choices));
         begin
            for I in 1 .. N_Ch loop
               declare
                  CI : constant Arr_Choice_Info := Arr_Choice_Vecs.Element (Choices, I);
               begin
                  if CI.Is_Static and then not CI.Is_Empty then
                     for J in I + 1 .. N_Ch loop
                        declare
                           CJ : constant Arr_Choice_Info := Arr_Choice_Vecs.Element (Choices, J);
                        begin
                           if CJ.Is_Static and then not CJ.Is_Empty
                             and then CI.Lo <= CJ.Hi and then CJ.Lo <= CI.Hi
                           then
                              Has_Overlap := True;
                              Sem_Error
                                (S, CJ.Choice_Node,
                                 "duplicate or overlapping index choice in array aggregate (RM 4.3.3(16))");
                           end if;
                        end;
                     end loop;

                     if Non_Empty_Cnt = 0 then
                        Min_Lo := CI.Lo;
                        Max_Hi := CI.Hi;
                     else
                        if CI.Lo < Min_Lo then
                           Min_Lo := CI.Lo;
                        end if;
                        if CI.Hi > Max_Hi then
                           Max_Hi := CI.Hi;
                        end if;
                     end if;
                     Non_Empty_Cnt := Non_Empty_Cnt + 1;
                     Total_Covered := Total_Covered + ((CI.Hi - CI.Lo) + One);
                  end if;
               end;
            end loop;

            if not Has_Oth and then not Has_Dyn_Choice and then not Has_Overlap
              and then Non_Empty_Cnt >= 2
              and then Total_Covered /= (Max_Hi - Min_Lo) + One
            then
               Sem_Error
                 (S, Agg,
                  "named array aggregate choices without 'others' must cover a contiguous range (RM 4.3.3(17))");
            end if;
         end;
      end if;

      if Has_Pos and then not Has_Nam then
         Rec.Expr_Kind := A_Positional_Array_Aggregate;
      else
         Rec.Expr_Kind := A_Named_Array_Aggregate;
      end if;
      Rec.Sem_Type := Arr_T;
      Set_Node (Agg, Rec);
   end Resolve_Array_Aggregate_Dim;

   -- =========================================================================
   -- Attribute Commit & 'Access / 'Unchecked_Access (Annex K & RM 3.10.2)
   -- =========================================================================

   function Resolve_Access_Attribute
     (S          : Sem_Context;
      Expr       : Node_Id;
      Expected_T : Node_Id;
      Any_Class  : Boolean := False) return Node_Id
   is
      Rec         : Node_Rec := Get_Node (Expr);
      Is_Unchk    : constant Boolean := (Rec.Attr_Kind = An_Unchecked_Access_Attribute);
      Acc_T       : constant Node_Id := Expected_T;
   begin
      if not Node_Valid (Acc_T) or else not Is_Access (Acc_T) then
         Sem_Error (S, Expr, "'Access requires an expected access type from context");
         return Nil_Node_Id;
      end if;

      if Is_Access_To_Object (Acc_T) then
         declare
            FT    : constant Node_Id := Full_Type_Decl (Acc_T);
            Desig : constant Node_Id := Designated_Type (Acc_T);
            PT    : Node_Id;
         begin
            -- RM 3.10.2(24): must be general access type (not pool-specific)
            if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2) then
               declare
                  VR : constant Node_Rec := Get_Node (Get_Node (FT).C2);
               begin
                  if VR.Access_Type_Kind = A_Pool_Specific_Access_To_Variable then
                     Sem_Error
                       (S, Expr,
                        "'" & A95_Containers.Sel_Str (Is_Unchk, "Unchecked_Access", "Access")
                        & " cannot yield a pool-specific access type; use 'access all' or 'access constant'");
                  end if;
               end;
            end if;

            -- Resolve prefix object (controlling anonymous access parameter allows
            -- class-wide X'Access per DR 8652/0010, RM 3.9.2(9)).
            PT := Resolve_Expr
              (S, Rec.C1, Desig,
               Any_Class => Is_Class_Wide (Desig)
                 or else (Any_Class
                          and then Is_Synthetic_Anon_Access (S, Acc_T)
                          and then Is_Tagged (Desig)));

            -- Prefix must be aliased (for BOTH 'Access and 'Unchecked_Access!)
            if not Is_Aliased_Object (S, Rec.C1) then
               Sem_Error
                 (S, Rec.C1,
                  "prefix of '" & A95_Containers.Sel_Str (Is_Unchk, "Unchecked_Access", "Access")
                  & " must be aliased");
            end if;

            -- Constant object cannot yield access-to-variable (RM 3.10.2(26))
            if not Is_Access_Constant (Acc_T) and then not Is_Variable_Expr (S, Rec.C1) then
               Sem_Error
                 (S, Rec.C1,
                  "cannot apply '" & A95_Containers.Sel_Str (Is_Unchk, "Unchecked_Access", "Access")
                  & " to a constant for an access-to-variable type");
            end if;

            -- Type compatibility check
            if Node_Valid (PT) and then Node_Valid (Desig) then
               if Is_Class_Wide (Desig) then
                  if not Is_Tagged (PT)
                    or else not Is_Ancestor_Of (Specific_Type_Of (Desig), Specific_Type_Of (PT))
                  then
                     Sem_Error (S, Rec.C1, "prefix type does not match designated class-wide type");
                  end if;
               elsif Any_Class
                 and then Is_Synthetic_Anon_Access (S, Acc_T)
                 and then Is_Tagged (Desig)
                 and then Is_Class_Wide (PT)
                 and then Is_Ancestor_Of (Specific_Type_Of (Desig), Specific_Type_Of (PT))
               then
                  null; -- Controlling access parameter with dynamically tagged X'Access
               elsif not Types_Match (S, PT, Desig) then
                  Sem_Error (S, Rec.C1, "prefix type does not match designated type");
               else
                  -- RM 3.10.2(27), 4.9.1(2): Nominal subtype of prefix must statically match
                  -- designated subtype (unless designated subtype is discriminated & unconstrained).
                  declare
                     function Extract_Constraint (Sub_N : Node_Id) return Node_Id is
                        Cur : Node_Id := Sub_N;
                     begin
                        for Step in 1 .. 16 loop
                           exit when not Node_Valid (Cur);
                           declare
                              CR : constant Node_Rec := Get_Node (Cur);
                           begin
                              if CR.Elem_Kind = A_Definition
                                and then CR.Def_Kind = A_Subtype_Indication
                              then
                                 if Node_Valid (CR.C2) then
                                    return CR.C2;
                                 end if;
                                 Cur := CR.Sem_Type;
                              elsif CR.Elem_Kind = A_Declaration
                                and then CR.Decl_Kind = A_Subtype_Declaration
                              then
                                 if Node_Valid (CR.C2)
                                   and then Node_Valid (Get_Node (CR.C2).C2)
                                 then
                                    return Get_Node (CR.C2).C2;
                                 end if;
                                 exit when not Node_Valid (CR.Sem_Type) or else CR.Sem_Type = Cur;
                                 Cur := CR.Sem_Type;
                              else
                                 exit;
                              end if;
                           end;
                        end loop;
                        return Nil_Node_Id;
                     end Extract_Constraint;

                     Pref_R     : constant Node_Rec := Get_Node (Rec.C1);
                     Pref_D     : Node_Id := Nil_Node_Id;
                     Obj_Src_SI : Node_Id := Nil_Node_Id;
                     Des_Src_SI : Node_Id := Nil_Node_Id;
                     Obj_C      : Node_Id := Nil_Node_Id;
                     Desig_C    : Node_Id := Extract_Constraint (Desig);
                  begin
                     if Node_Valid (Pref_R.Sem_Decl) then
                        Pref_D := Pref_R.Sem_Decl;
                     elsif Node_Valid (Pref_R.Sem_Def) then
                        Pref_D := Decl_Of_Def_Name (Pref_R.Sem_Def);
                     end if;
                     if (Pref_R.Expr_Kind = An_Identifier or else Pref_R.Expr_Kind = A_Selected_Component)
                       and then Node_Valid (Pref_D)
                       and then (Get_Node (Pref_D).Decl_Kind = A_Variable_Declaration or else Get_Node (Pref_D).Decl_Kind = A_Constant_Declaration or else Get_Node (Pref_D).Decl_Kind = A_Component_Declaration)
                       and then Node_Valid (Get_Node (Pref_D).C1)
                     then
                        declare
                           C1 : Node_Id := Get_Node (Pref_D).C1;
                        begin
                           if Get_Node (C1).Def_Kind = A_Component_Definition
                             and then Node_Valid (Get_Node (C1).C1)
                           then
                              C1 := Get_Node (C1).C1;
                           end if;
                           if Get_Node (C1).Elem_Kind = A_Definition
                             and then Get_Node (C1).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (C1).C2)
                           then
                              Obj_Src_SI := C1;
                           end if;
                           Obj_C := Extract_Constraint (C1);
                        end;
                     elsif Pref_R.Expr_Kind = An_Indexed_Component
                       and then Node_Valid (Pref_R.C1)
                     then
                        declare
                           Arr_T   : Node_Id := Get_Node (Pref_R.C1).Sem_Type;
                           Arr_Def : Node_Id;
                        begin
                           if Is_Access_To_Object (Arr_T) then
                              Arr_T := Designated_Type (Arr_T);
                           end if;
                           Arr_Def := Find_Array_Def (Arr_T);
                           if Node_Valid (Arr_Def)
                             and then Node_Valid (Get_Node (Arr_Def).C1)
                             and then Node_Valid (Get_Node (Get_Node (Arr_Def).C1).C1)
                           then
                              declare
                                 CSI : constant Node_Id := Get_Node (Get_Node (Arr_Def).C1).C1;
                              begin
                                 if Get_Node (CSI).Elem_Kind = A_Definition
                                   and then Get_Node (CSI).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (CSI).C2)
                                 then
                                    Obj_Src_SI := CSI;
                                 end if;
                                 Obj_C := Extract_Constraint (CSI);
                              end;
                           end if;
                        end;
                     elsif Pref_R.Expr_Kind = An_Explicit_Dereference
                       and then Node_Valid (Pref_R.C1)
                     then
                        declare
                           P_Acc : constant Node_Id := Full_Type_Decl (Get_Node (Pref_R.C1).Sem_Type);
                        begin
                           if Node_Valid (P_Acc) and then Node_Valid (Get_Node (P_Acc).C2)
                             and then Node_Valid (Get_Node (Get_Node (P_Acc).C2).C1)
                           then
                              declare
                                 DSI : constant Node_Id := Get_Node (Get_Node (P_Acc).C2).C1;
                              begin
                                 if Get_Node (DSI).Elem_Kind = A_Definition
                                   and then Get_Node (DSI).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (DSI).C2)
                                 then
                                    Obj_Src_SI := DSI;
                                 end if;
                                 Obj_C := Extract_Constraint (DSI);
                              end;
                           end if;
                        end;
                     end if;
                     if not Node_Valid (Obj_C) then
                        Obj_C := Extract_Constraint (PT);
                     end if;

                     if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2)
                       and then Node_Valid (Get_Node (Get_Node (FT).C2).C1)
                     then
                        declare
                           FSI : constant Node_Id := Get_Node (Get_Node (FT).C2).C1;
                        begin
                           if Get_Node (FSI).Elem_Kind = A_Definition
                             and then Get_Node (FSI).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (FSI).C2)
                           then
                              Des_Src_SI := FSI;
                           end if;
                           if not Node_Valid (Desig_C) then
                              Desig_C := Extract_Constraint (FSI);
                           end if;
                        end;
                     end if;

                     if Is_Array (Desig) then
                        if Is_Unconstrained (Base_Type_Decl (Desig)) then
                           if Node_Valid (Obj_C) /= Node_Valid (Desig_C) then
                              Sem_Error
                                (S, Rec.C1,
                                 "prefix nominal subtype does not statically match designated subtype (RM 3.10.2(27))");
                           elsif Node_Valid (Obj_C) and then Node_Valid (Desig_C)
                             and then Get_Node (Obj_C).Constraint_Kind = An_Index_Constraint
                             and then Get_Node (Desig_C).Constraint_Kind = An_Index_Constraint
                           then
                              declare
                                 L1    : constant List_Slice := Get_Node (Obj_C).L1;
                                 L2    : constant List_Slice := Get_Node (Desig_C).L1;
                                 Match : Boolean := (List_Length (L1) = List_Length (L2));
                              begin
                                 if Match then
                                    for D in 1 .. List_Length (L1) loop
                                       declare
                                          D1 : constant Node_Id := List_Item (L1, D);
                                          D2 : constant Node_Id := List_Item (L2, D);
                                       begin
                                          if Has_Sem (D1) and then Has_Sem (D2) then
                                             declare
                                                I1 : constant Sem_Info_Rec := Get_Sem (S, D1);
                                                I2 : constant Sem_Info_Rec := Get_Sem (S, D2);
                                             begin
                                                if not (I1.Has_Static_Lo and then I1.Has_Static_Hi
                                                        and then I2.Has_Static_Lo
                                                        and then I2.Has_Static_Hi)
                                                then
                                                   Match := False;
                                                   exit;
                                                end if;
                                                if Is_Null_Static_Range (I1.Static_Lo, I1.Static_Hi)
                                                  and then Is_Null_Static_Range (I2.Static_Lo, I2.Static_Hi)
                                                then
                                                   null;
                                                elsif not (Static_Vals_Equal (I1.Static_Lo, I2.Static_Lo)
                                                           and then Static_Vals_Equal
                                                             (I1.Static_Hi, I2.Static_Hi))
                                                then
                                                   Match := False;
                                                   exit;
                                                end if;
                                             end;
                                          else
                                             Match := False;
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                                 if not Match then
                                    Sem_Error
                                      (S, Rec.C1,
                                       "prefix index constraint does not statically match designated subtype (RM 3.10.2(27))");
                                 end if;
                              end;
                           end if;
                        end if;

                     elsif Is_Scalar (Desig) then
                        if not Node_Valid (Obj_Src_SI) and then not Node_Valid (Des_Src_SI) then
                           if not Subtypes_Statically_Match (S, PT, Desig) then
                              Sem_Error
                                (S, Rec.C1,
                                 "prefix nominal subtype does not statically match designated subtype (RM 3.10.2(27))");
                           end if;
                        else
                           declare
                              N1    : Node_Id := PT;
                              N2    : Node_Id := Desig;
                              Match : Boolean := False;
                           begin
                              if Node_Valid (Obj_Src_SI) then
                                 N1 := Obj_Src_SI;
                              end if;
                              if Node_Valid (Des_Src_SI) then
                                 N2 := Des_Src_SI;
                              end if;
                              Match := (N1 = N2);
                              if not Match and then Has_Sem (N1) and then Has_Sem (N2) then
                                 declare
                                    I1 : Sem_Info_Rec := Get_Sem (S, N1);
                                    I2 : Sem_Info_Rec := Get_Sem (S, N2);
                                 begin
                                    if Node_Valid (Obj_Src_SI) and then Has_Sem (PT) then
                                       if I1.Digits_Val = 0 then
                                          I1.Digits_Val := Get_Sem (S, PT).Digits_Val;
                                       end if;
                                       if not I1.Has_Delta and then Get_Sem (S, PT).Has_Delta then
                                          I1.Has_Delta := True;
                                          I1.Delta_Val := Get_Sem (S, PT).Delta_Val;
                                       end if;
                                    end if;
                                    if Node_Valid (Des_Src_SI) and then Has_Sem (Desig) then
                                       if I2.Digits_Val = 0 then
                                          I2.Digits_Val := Get_Sem (S, Desig).Digits_Val;
                                       end if;
                                       if not I2.Has_Delta and then Get_Sem (S, Desig).Has_Delta then
                                          I2.Has_Delta := True;
                                          I2.Delta_Val := Get_Sem (S, Desig).Delta_Val;
                                       end if;
                                    end if;
                                    if I1.Has_Static_Lo and then I1.Has_Static_Hi
                                      and then I2.Has_Static_Lo and then I2.Has_Static_Hi
                                      and then I1.Digits_Val = I2.Digits_Val
                                      and then I1.Has_Delta = I2.Has_Delta
                                      and then (not I1.Has_Delta or else I1.Delta_Val = I2.Delta_Val)
                                    then
                                       if Is_Null_Static_Range (I1.Static_Lo, I1.Static_Hi)
                                         and then Is_Null_Static_Range (I2.Static_Lo, I2.Static_Hi)
                                       then
                                          Match := True;
                                       elsif Static_Vals_Equal (I1.Static_Lo, I2.Static_Lo)
                                         and then Static_Vals_Equal (I1.Static_Hi, I2.Static_Hi)
                                       then
                                          Match := True;
                                       end if;
                                    end if;
                                 end;
                              end if;
                              if not Match then
                                 Sem_Error
                                   (S, Rec.C1,
                                    "prefix nominal subtype does not statically match designated subtype (RM 3.10.2(27))");
                              end if;
                           end;
                        end if;

                     else
                        -- Non-scalar, non-array (records, private, task, protected, access):
                        -- RM 3.10.2(27): allowed without static match if designated subtype is
                        -- discriminated and unconstrained.
                        if not Node_Valid (Desig_C) and then Is_Unconstrained (Desig) then
                           null;
                        elsif not Node_Valid (Obj_C) and then not Node_Valid (Desig_C) then
                           if not Subtypes_Statically_Match (S, PT, Desig) then
                              Sem_Error
                                (S, Rec.C1,
                                 "prefix nominal subtype does not statically match designated subtype (RM 3.10.2(27))");
                           end if;
                        elsif Node_Valid (Obj_C) /= Node_Valid (Desig_C) then
                           Sem_Error
                             (S, Rec.C1,
                              "prefix nominal subtype does not statically match designated subtype (RM 3.10.2(27))");
                        elsif Obj_C /= Desig_C
                          and then Get_Node (Obj_C).Constraint_Kind = A_Discriminant_Constraint
                          and then Get_Node (Desig_C).Constraint_Kind = A_Discriminant_Constraint
                        then
                           if not Discriminant_Constraints_Statically_Match_Eval
                             (S, Desig, Obj_C, Desig_C)
                           then
                              Sem_Error
                                (S, Rec.C1,
                                 "prefix discriminant constraint does not statically match designated subtype (RM 3.10.2(27))");
                           end if;
                        end if;
                     end if;
                  end;
               end if;
            end if;

            -- Static accessibility check RM 3.10.2(28) (skipped for 'Unchecked_Access,
            -- anonymous access parameters, dereferences of access parameters [RM 3.10.2(29)],
            -- and generic/instance bodies where accessibility is checked dynamically [RM 12.3(11)]).
            declare
               Skip_Static_Acc : Boolean :=
                 Is_Unchk
                 or else Is_Synthetic_Anon_Access (S, Acc_T)
                 or else S.In_Generic_Body
                 or else S.In_Inst_Body;
            begin
               if not Skip_Static_Acc and then Rec.Is_Part_Of_Instance then
                  -- Inside an instance body, accessibility checks are dynamic (RM 12.3(11), 3.10.2(29))
                  for SI in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                     declare
                        Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
                     begin
                        if (Sc.Kind = SK_Package_Body or else Sc.Kind = SK_Subprogram or else Sc.Kind = SK_Task or else Sc.Kind = SK_Protected)
                          and then Node_Valid (Sc.Owner_Node)
                          and then Get_Node (Sc.Owner_Node).Is_Part_Of_Instance
                        then
                           Skip_Static_Acc := True;
                           exit;
                        end if;
                     end;
                  end loop;
               end if;

               if not Skip_Static_Acc and then Node_Valid (Rec.C1) then
                  -- RM 3.10.2(11, 29): Dereference of an access parameter has dynamic accessibility
                  declare
                     function Is_Access_Param_View (N : Node_Id; Depth : Natural := 0) return Boolean is
                        NR : Node_Rec;
                     begin
                        if not Node_Valid (N) or else Depth > 16 then
                           return False;
                        end if;
                        NR := Get_Node (N);
                        if NR.Elem_Kind /= An_Expression then
                           return False;
                        end if;
                        if NR.Expr_Kind = An_Explicit_Dereference and then Node_Valid (NR.C1) then
                           declare
                              Acc_Ref : constant Node_Rec := Get_Node (NR.C1);
                              Acc_D   : Node_Id := Nil_Node_Id;
                           begin
                              if Node_Valid (Acc_Ref.Sem_Decl) then
                                 Acc_D := Acc_Ref.Sem_Decl;
                              elsif Node_Valid (Acc_Ref.Sem_Def) then
                                 Acc_D := Decl_Of_Def_Name (Acc_Ref.Sem_Def);
                              end if;
                              if Node_Valid (Acc_D)
                                and then Get_Node (Acc_D).Decl_Kind = A_Parameter_Specification
                                and then Get_Node (Acc_D).Trait_Kind = An_Access_Definition_Trait
                              then
                                 return True;
                              end if;
                           end;
                        elsif (NR.Expr_Kind = A_Selected_Component or else NR.Expr_Kind = An_Indexed_Component or else NR.Expr_Kind = A_Slice)
                          and then Node_Valid (NR.C1)
                        then
                           if Is_Access_Param_View (NR.C1, Depth + 1) then
                              return True;
                           end if;
                           -- Implicit dereference of an access parameter (e.g. P.Comp)
                           declare
                              P_Ref : constant Node_Rec := Get_Node (NR.C1);
                              P_D   : Node_Id := Nil_Node_Id;
                           begin
                              if Node_Valid (P_Ref.Sem_Decl) then
                                 P_D := P_Ref.Sem_Decl;
                              elsif Node_Valid (P_Ref.Sem_Def) then
                                 P_D := Decl_Of_Def_Name (P_Ref.Sem_Def);
                              end if;
                              if Node_Valid (P_D)
                                and then Get_Node (P_D).Decl_Kind = A_Parameter_Specification
                                and then Get_Node (P_D).Trait_Kind = An_Access_Definition_Trait
                              then
                                 return True;
                              end if;
                           end;
                        elsif NR.Expr_Kind = A_Type_Conversion and then Node_Valid (NR.C2) then
                           return Is_Access_Param_View (NR.C2, Depth + 1);
                        elsif NR.Expr_Kind = An_Identifier then
                           -- RM 3.10.2(13): Object renaming of a dereference of an access parameter
                           declare
                              Obj_D : Node_Id := Nil_Node_Id;
                           begin
                              if Node_Valid (NR.Sem_Decl) then
                                 Obj_D := NR.Sem_Decl;
                              elsif Node_Valid (NR.Sem_Def) then
                                 Obj_D := Decl_Of_Def_Name (NR.Sem_Def);
                              end if;
                              if Node_Valid (Obj_D)
                                and then Get_Node (Obj_D).Decl_Kind = An_Object_Renaming_Declaration
                                and then Node_Valid (Get_Node (Obj_D).C2)
                              then
                                 return Is_Access_Param_View (Get_Node (Obj_D).C2, Depth + 1);
                              end if;
                           end;
                        end if;
                        return False;
                     end Is_Access_Param_View;
                  begin
                     if Is_Access_Param_View (Rec.C1) then
                        Skip_Static_Acc := True;
                     end if;
                  end;
               end if;

               if not Skip_Static_Acc then
                  declare
                     Obj_Lvl : constant Natural := Expr_Accessibility_Level (S, Rec.C1);
                     Acc_Lvl : constant Natural := Accessibility_Level (Acc_T);
                  begin
                     if Obj_Lvl > Acc_Lvl then
                        Sem_Error
                          (S, Expr,
                           "accessibility check failed: prefix of 'Access is more deeply nested than access type");
                     end if;
                  end;
               end if;
            end;
         end;

      elsif Is_Access_To_Subprogram (Acc_T) then
         if Is_Unchk then
            Sem_Error (S, Expr, "'Unchecked_Access is not permitted for access-to-subprogram");
         end if;

         -- Resolve overloaded subprogram prefix matching Acc_T's profile (subtype conformance)
         declare
            FT              : constant Node_Id := Full_Type_Decl (Acc_T);
            Want_Fn         : Boolean := False;
            Want_Prot       : Boolean := False;
            Is_Prot_Obj_Sel : Boolean := False;
            Cands           : Node_Vecs.Vector;
            Matched         : Node_Vecs.Vector;
            PR              : constant Node_Rec := Get_Node (Rec.C1);

            function Is_Protected_Subp (Decl : Node_Id) return Boolean is
               Cur : Node_Id := Decl;
            begin
               for Hop in 1 .. 16 loop
                  exit when not Node_Valid (Cur);
                  declare
                     Par : constant Node_Id := Get_Node (Cur).Parent;
                  begin
                     if Node_Valid (Par)
                       and then Get_Node (Par).Elem_Kind = A_Definition
                       and then Get_Node (Par).Def_Kind = A_Protected_Definition
                     then
                        return True;
                     end if;
                  end;
                  if (Get_Node (Cur).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Cur).Decl_Kind = A_Function_Renaming_Declaration)
                    and then Node_Valid (Get_Node (Cur).Sem_Extra)
                    and then Get_Node (Cur).Sem_Extra /= Cur
                  then
                     Cur := Get_Node (Cur).Sem_Extra;
                  else
                     exit;
                  end if;
               end loop;
               return False;
            end Is_Protected_Subp;
         begin
            if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2) then
               declare
                  ATK : constant Access_Type_Kinds := Get_Node (Get_Node (FT).C2).Access_Type_Kind;
               begin
                  Want_Fn := (ATK = An_Access_To_Function or else ATK = An_Access_To_Protected_Function);
                  Want_Prot := (ATK = An_Access_To_Protected_Procedure or else ATK = An_Access_To_Protected_Function);
               end;
            end if;

            if (PR.Expr_Kind = An_Identifier or else PR.Expr_Kind = An_Operator_Symbol) then
               Cands := Lookup_Direct (S, Lower_Name (Rec.C1), Allow_Ops => True);
            elsif PR.Expr_Kind = A_Selected_Component then
               declare
                  Owners : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, PR.C1);
               begin
                  if not Node_Vecs.Is_Empty (Owners) then
                     for It_85 in 1 .. Natural (Node_Vecs.Length (Owners)) loop
                        declare
                           Owner : constant Node_Id := Node_Vecs.Element (Owners, It_85);
                        begin
                           declare
                              Sub_Cands : constant Node_Vecs.Vector :=
                                Lookup_Selected
                                  (S, Owner, Lower_Name (PR.C2),
                                   Include_Priv => Can_See_Private_Part (S, Owner));
                           begin
                              for It_86 in 1 .. Natural (Node_Vecs.Length (Sub_Cands)) loop
                                 declare
                                    D : constant Node_Id := Node_Vecs.Element (Sub_Cands, It_86);
                                 begin
                                    Node_Vecs.Append (Cands, D);
                                 end;
                              end loop;
                           end;
                        end;
                     end loop;
                  else
                     -- Protected subprogram: Prot_Obj.Op'Access
                     declare
                        Obj_T : Node_Id := Resolve_Expr (S, PR.C1, Nil_Node_Id);
                     begin
                        if Is_Access_To_Object (Obj_T) then
                           Obj_T := Designated_Type (Obj_T);
                        end if;
                        if Is_Protected_Type (Obj_T) then
                           Is_Prot_Obj_Sel := True;
                           Cands := Lookup_Member_In_Type (S, Obj_T, Lower_Name (PR.C2));
                        end if;
                     end;
                  end if;
               end;
            end if;

            for It_87 in 1 .. Natural (Node_Vecs.Length (Cands)) loop
               declare
                  Def : constant Node_Id := Node_Vecs.Element (Cands, It_87);
               begin
                  declare
                     D : constant Node_Id := Decl_Of_Def_Name (Def);
                  begin
                     if (Want_Fn and then Is_Callable_Function_Decl (D))
                       or else (not Want_Fn and then Is_Callable_Procedure_Decl (D))
                     then
                        if Profiles_Conform (S, D, Acc_T, Conf_Subtype) then
                           Node_Vecs.Append (Matched, Def);
                        end if;
                     end if;
                  end;
               end;
            end loop;

            if Node_Vecs.Is_Empty (Matched) then
               Sem_Error
                 (S, Rec.C1,
                  "no subprogram matching access-to-subprogram profile for 'Access");
            elsif Natural (Node_Vecs.Length (Matched)) > 1 then
               Sem_Error (S, Rec.C1, "ambiguous subprogram prefix for 'Access");
            else
               declare
                  Win_Def   : constant Node_Id := Node_Vecs.First_Element (Matched);
                  Win_Decl  : constant Node_Id := Decl_Of_Def_Name (Win_Def);
                  Eff_Subp  : Node_Id := Win_Decl;
                  Hop       : Natural := 0;
                  Is_Prot   : constant Boolean :=
                    Is_Prot_Obj_Sel or else Is_Protected_Subp (Win_Decl);
                  Subp_Conv : constant Convention_Kind := Entity_Convention (S, Win_Decl);
                  Acc_Conv  : constant Convention_Kind := Entity_Convention (S, Acc_T);
               begin
                  Set_Name_Sem (Rec.C1, Win_Def, Win_Decl);

                  while Node_Valid (Eff_Subp)
                    and then Hop < 16
                    and then (Get_Node (Eff_Subp).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Eff_Subp).Decl_Kind = A_Function_Renaming_Declaration)
                    and then Node_Valid (Get_Node (Eff_Subp).Sem_Extra)
                    and then Get_Node (Eff_Subp).Sem_Extra /= Eff_Subp
                  loop
                     Eff_Subp := Get_Node (Eff_Subp).Sem_Extra;
                     Hop      := Hop + 1;
                  end loop;

                  -- RM 3.10.2(32): Protected vs non-protected subprogram parity
                  if Want_Prot and then not Is_Prot then
                     Sem_Error
                       (S, Rec.C1,
                        "prefix of 'Access must denote a protected subprogram (RM 3.10.2(32))");
                  elsif not Want_Prot and then Is_Prot then
                     Sem_Error
                       (S, Rec.C1,
                        "protected subprogram cannot be used with non-protected access-to-subprogram type (RM 3.10.2(32))");
                  end if;

                  -- RM 13.14(4): Evaluating P'Access freezes the denoted subprogram P
                  if Node_Valid (Win_Decl) and then not Get_Node (Win_Decl).Is_Frozen then
                     declare
                        WR : Node_Rec := Get_Node (Win_Decl);
                     begin
                        WR.Is_Frozen := True;
                        Set_Node (Win_Decl, WR);
                     end;
                  end if;

                  -- RM 3.9.3(11): Abstract subprogram cannot be prefix of 'Access
                  if Get_Node (Win_Decl).Is_Abstract
                    or else (Node_Valid (Eff_Subp) and then Get_Node (Eff_Subp).Is_Abstract)
                  then
                     Sem_Error
                       (S, Rec.C1,
                        "prefix of 'Access cannot denote an abstract subprogram (RM 3.9.3(11))");
                  end if;

                  -- RM 3.10.2(32), 6.3.1(10-12), B.1(29), 12.3(11): Intrinsic & calling
                  -- convention match (not rechecked inside generic instance bodies).
                  if not S.In_Inst_Body then
                     if Subp_Conv = Conv_Intrinsic then
                        Sem_Error
                          (S, Rec.C1,
                           "prefix of 'Access cannot denote an intrinsic subprogram (RM 3.10.2(32))");
                     elsif Subp_Conv /= Acc_Conv then
                        Sem_Error
                          (S, Rec.C1,
                           "calling convention of subprogram does not match access-to-subprogram type (RM 3.10.2(32), B.1(29))");
                     end if;
                  end if;

                  -- Static accessibility check RM 3.10.2(14, 32), 8.5.4(9), 12.3(11):
                  -- Checked in generic bodies (RM 3.10.2(32)), suppressed in instance bodies (RM 12.3(11)).
                  if not Is_Unchk and then not S.In_Inst_Body then
                     declare
                        Subp_Lvl : Natural;
                        Acc_Lvl  : constant Natural := Accessibility_Level (Acc_T);
                     begin
                        if Is_Prot_Obj_Sel then
                           -- RM 3.10.2(14): Prot_Obj.Op has the accessibility level of Prot_Obj
                           if Node_Valid (Get_Node (PR.C1).Sem_Type)
                             and then Is_Access_To_Object (Get_Node (PR.C1).Sem_Type)
                           then
                              Subp_Lvl := Accessibility_Level (Get_Node (PR.C1).Sem_Type);
                           else
                              Subp_Lvl := Expr_Accessibility_Level (S, PR.C1);
                           end if;
                        else
                           Subp_Lvl := Accessibility_Level (Eff_Subp);
                        end if;
                        if Subp_Lvl > Acc_Lvl then
                           Sem_Error
                             (S, Expr,
                              "accessibility check failed: subprogram is more deeply nested than access type");
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      Rec.Sem_Type := Acc_T;
      Set_Node (Expr, Rec);
      return Acc_T;
   end Resolve_Access_Attribute;

   function Commit_Attr_Ref
     (S          : Sem_Context;
      Expr       : Node_Id;
      Chosen     : Interp;
      Expected_T : Node_Id;
      Any_Class  : Boolean := False) return Node_Id
   is
      Rec : Node_Rec := Get_Node (Expr);
      AK  : constant Attribute_Kinds := Rec.Attr_Kind;
      Res : Node_Id := Chosen.Result_Type;
   begin
      if (AK = An_Access_Attribute or else AK = An_Unchecked_Access_Attribute) then
         return Resolve_Access_Attribute (S, Expr, Expected_T, Any_Class => Any_Class);
      end if;

      -- Resolve any designator expressions (e.g. A'First(2), A'Length(1))
      for I in 1 .. List_Length (Rec.L1) loop
         declare
            Dim_N : constant Node_Id := List_Item (Rec.L1, I);
            V     : constant Big_Int := Require_Static_Int (S, Dim_N, "attribute dimension");
         begin
            if Fits_I64 (V) and then To_I64 (V) < 1 then
               Sem_Error (S, Dim_N, "attribute dimension must be positive");
            end if;
         end;
      end loop;

      -- Resolve prefix appropriately
      case AK is
         when A_Base_Attribute =>
            declare
               T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
            begin
               if Node_Valid (T) and then not Is_Scalar (T) then
                  Sem_Error (S, Expr, "'Base prefix must be a scalar subtype");
               end if;
               Res := Base_Type_Decl (T);
            end;

         when A_Class_Attribute =>
            declare
               T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
            begin
               if Node_Valid (T) and then not Is_Tagged (T) then
                  Sem_Error (S, Expr, "'Class prefix must be a tagged subtype");
               end if;
               Res := Make_Class_Wide_Type (S, T);
               Rec.Is_Class_Wide := True;
            end;

         when A_Bit_Order_Attribute =>
            -- RM 13.5.3(3-4): Prefix must denote a record subtype; freezes the subtype
            declare
               T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
            begin
               if Node_Valid (T) then
                  if not Is_Record (T) then
                     Sem_Error
                       (S, Expr,
                        "'Bit_Order prefix must be a record subtype (RM 13.5.3(3))");
                  elsif not In_Non_Freezing_Context (S, Expr) then
                     Freeze_Type (S, T, Expr);
                  end if;
               end if;
            end;

         when A_Storage_Pool_Attribute =>
            declare
               T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
            begin
               if Node_Valid (T) and then not Is_Access_To_Object (T) then
                  Sem_Error
                    (S, Expr,
                     "'Storage_Pool prefix must be an access-to-object subtype (RM 13.11(13))");
               end if;
               if Node_Valid (Chosen.Result_Type) then
                  Res := Make_Class_Wide_Type (S, Chosen.Result_Type);
                  Rec.Is_Class_Wide := True;
               end if;
            end;

         when A_First_Attribute | A_Last_Attribute | A_Range_Attribute | A_Length_Attribute =>
            if Node_Valid (Chosen.Decl_Node) then
               declare
                  Sub_T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
               begin
                  -- RM 3.6.2(2-10): Array attributes on a subtype prefix require a constrained array subtype
                  if Node_Valid (Sub_T) and then Is_Array (Sub_T)
                    and then Is_Unconstrained (Sub_T)
                  then
                     Sem_Error
                       (S, Expr,
                        "array attribute prefix must be a constrained array subtype or an array object (RM 3.6.2)");
                  end if;
               end;
            elsif Node_Valid (Chosen.Prefix_Type) then
               Resolve_Expr (S, Rec.C1, Chosen.Prefix_Type);
            else
               declare
                  Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, Rec.C1);
               begin
                  if Node_Valid (Sub_T) then
                     declare
                        RT : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
                     begin
                        if Node_Valid (RT) and then Is_Array (RT)
                          and then Is_Unconstrained (RT)
                        then
                           Sem_Error
                             (S, Expr,
                              "array attribute prefix must be a constrained array subtype or an array object (RM 3.6.2)");
                        end if;
                     end;
                  else
                     Resolve_Expr (S, Rec.C1, Nil_Node_Id);
                  end if;
               end;
            end if;

         when A_Modulus_Attribute | A_Digits_Attribute | A_Delta_Attribute
            | A_Small_Attribute | A_Scale_Attribute | A_Fore_Attribute | An_Aft_Attribute
            | A_Width_Attribute | A_Wide_Width_Attribute | A_Definite_Attribute
            | An_External_Tag_Attribute
            | A_Machine_Radix_Attribute | A_Machine_Mantissa_Attribute
            | A_Machine_Emax_Attribute | A_Machine_Emin_Attribute
            | A_Model_Mantissa_Attribute | A_Model_Emin_Attribute
            | A_Model_Epsilon_Attribute | A_Model_Small_Attribute
            | A_Safe_First_Attribute | A_Safe_Last_Attribute
            | A_Denorm_Attribute | A_Machine_Overflows_Attribute
            | A_Machine_Rounds_Attribute | A_Signed_Zeros_Attribute
         =>
            declare
               T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
            begin
               if AK = A_Modulus_Attribute and then Node_Valid (T)
                 and then not Is_Modular_Integer (T)
               then
                  Sem_Error (S, Expr, "'Modulus prefix must be a modular subtype");
               elsif AK = A_Digits_Attribute and then Node_Valid (T)
                 and then not Is_Floating_Point (T) and then not Is_Decimal_Fixed (S, T)
               then
                  Sem_Error (S, Expr, "'Digits prefix must be a floating or decimal fixed subtype");
               elsif (AK = A_Delta_Attribute or else AK = A_Fore_Attribute or else AK = An_Aft_Attribute)
                 and then Node_Valid (T) and then not Is_Fixed_Point (T)
               then
                  Sem_Error (S, Expr, "attribute prefix must be a fixed-point subtype");
               elsif AK = A_Small_Attribute
                 and then Node_Valid (T)
                 and then not Is_Fixed_Point (T)
                 and then not Is_Floating_Point (T)
               then
                  Sem_Error
                    (S, Expr, "'Small prefix must be a fixed-point or floating-point subtype");
               elsif AK = A_Scale_Attribute and then Node_Valid (T)
                 and then not Is_Decimal_Fixed (S, T)
               then
                  Sem_Error (S, Expr, "'Scale prefix must be a decimal fixed-point subtype");
               elsif (AK = A_Machine_Rounds_Attribute or else AK = A_Machine_Overflows_Attribute)
                 and then Node_Valid (T) and then not Is_Real (T)
               then
                  -- RM A.5.3(42, 45), A.5.4: Real subtypes only (not integer types)
                  Sem_Error
                    (S, Expr,
                     "attribute prefix must be a real (floating-point or fixed-point) subtype (RM A.5.3)");
               elsif AK = A_Machine_Radix_Attribute
                 and then Node_Valid (T)
                 and then not Is_Floating_Point (T)
                 and then not Is_Decimal_Fixed (S, T)
               then
                  -- RM A.5.3(2), A.5.4(2): Floating-point or decimal fixed-point only
                  Sem_Error
                    (S, Expr,
                     "'Machine_Radix prefix must be a floating-point or decimal fixed-point subtype (RM A.5.3)");
               elsif (AK = A_Machine_Mantissa_Attribute or else AK = A_Machine_Emax_Attribute or else AK = A_Machine_Emin_Attribute or else AK = A_Model_Mantissa_Attribute or else AK = A_Model_Emin_Attribute or else AK = A_Model_Epsilon_Attribute or else AK = A_Model_Small_Attribute or else AK = A_Safe_First_Attribute or else AK = A_Safe_Last_Attribute or else AK = A_Denorm_Attribute or else AK = A_Signed_Zeros_Attribute)
                 and then Node_Valid (T)
                 and then not Is_Floating_Point (T)
               then
                  Sem_Error
                    (S, Expr,
                     "attribute prefix must be a floating-point subtype (RM A.5.3)");
               elsif AK = An_External_Tag_Attribute and then Node_Valid (T) then
                  if not Is_Tagged (T) then
                     Sem_Error (S, Expr, "'External_Tag prefix must be a tagged subtype");
                  elsif not In_Non_Freezing_Context (S, Expr) then
                     Freeze_Type (S, T, Expr);
                  end if;
               elsif AK = A_Delta_Attribute and then Node_Valid (T) then
                  if not In_Non_Freezing_Context (S, Expr) then
                     Freeze_Type (S, T, Expr);
                  end if;
               end if;
            end;

         when A_Size_Attribute | An_Alignment_Attribute | A_Component_Size_Attribute
            | A_Storage_Size_Attribute | A_Max_Size_In_Storage_Elements_Attribute
            | A_Tag_Attribute
         =>
            declare
               Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, Rec.C1);
            begin
               if Node_Valid (Sub_T) then
                  declare
                     T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
                  begin
                     if AK = A_Tag_Attribute and then Node_Valid (T) and then not Is_Tagged (T) then
                        Sem_Error (S, Expr, "'Tag prefix must be a tagged subtype or object");
                     end if;
                     -- RM 13.14(8, 14): Representation/operational attributes freeze their prefix
                     if Node_Valid (T) and then not In_Non_Freezing_Context (S, Expr) then
                        Freeze_Type (S, T, Expr);
                     end if;
                  end;
               else
                  declare
                     OT : constant Node_Id := Resolve_Expr (S, Rec.C1, Nil_Node_Id);
                  begin
                     if AK = A_Tag_Attribute and then Node_Valid (OT)
                       and then not Is_Class_Wide (OT)
                     then
                        Sem_Error
                          (S, Expr,
                           "'Tag object prefix must have a class-wide type (RM 3.9(16))");
                     end if;
                     if Node_Valid (OT) and then not In_Non_Freezing_Context (S, Expr) then
                        Freeze_Type (S, OT, Expr);
                     end if;
                  end;
               end if;
            end;

         when A_Callable_Attribute | A_Terminated_Attribute =>
            declare
               OT : Node_Id := Resolve_Expr (S, Rec.C1, Nil_Node_Id);
            begin
               -- RM 9.9(1), 4.1(9): implicit dereference of access-to-task prefix
               if Node_Valid (OT) and then Is_Access_To_Object (OT) then
                  OT := Designated_Type (OT);
               end if;
               if Node_Valid (OT) and then not Is_Task_Type (OT) then
                  Sem_Error (S, Expr, "prefix of task attribute must be a task object");
               end if;
            end;

         when A_Constrained_Attribute =>
            if Node_Valid (Chosen.Decl_Node) then
               Resolve_Subtype_Mark (S, Rec.C1);
            else
               declare
                  Exp_P : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Chosen.Prefix_Type) then
                     Exp_P := Chosen.Prefix_Type;
                  end if;
                  Resolve_Expr (S, Rec.C1, Exp_P);
               end;
            end if;

         when A_Valid_Attribute =>
            Resolve_Expr (S, Rec.C1, Nil_Node_Id);

         when A_Position_Attribute | A_First_Bit_Attribute | A_Last_Bit_Attribute =>
            -- RM 13.5.2(2): Prefix must denote a component of a record object
            Resolve_Expr (S, Rec.C1, Nil_Node_Id);
            declare
               PR     : constant Node_Rec := Get_Node (Rec.C1);
               Comp_D : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (PR.Sem_Decl) then
                  Comp_D := PR.Sem_Decl;
               elsif Node_Valid (PR.Sem_Def) then
                  Comp_D := Decl_Of_Def_Name (PR.Sem_Def);
               end if;
               if PR.Expr_Kind /= A_Selected_Component
                 or else not Node_Valid (Comp_D)
                 or else (Get_Node (Comp_D).Decl_Kind /= A_Component_Declaration and then Get_Node (Comp_D).Decl_Kind /= A_Discriminant_Specification)
               then
                  Sem_Error
                    (S, Expr,
                     "prefix of 'Position/'First_Bit/'Last_Bit must denote a record component (RM 13.5.2(2))");
               end if;
            end;

         when A_Count_Attribute =>
            -- RM 9.9(5): Prefix must denote an entry (or indexed entry family) of an
            -- immediately enclosing task or protected body (including expanded name
            -- Enclosing_Task.E), and not across an intervening nested program unit.
            declare
               PR           : constant Node_Rec := Get_Node (Rec.C1);
               Entry_Name_N : Node_Id := Rec.C1;
               Is_Family    : Boolean := False;
               Found_Entry  : Boolean := False;
               Scope_Owner  : Node_Id := Nil_Node_Id;
               Found        : Node_Vecs.Vector;

               function Entry_Owned_By_Enclosing_Body (E_Decl : Node_Id) return Boolean is
                  Def_Par       : constant Node_Id := Get_Node (E_Decl).Parent;
                  Unit_Par      : Node_Id := Nil_Node_Id;
                  Is_Prot_Entry : Boolean := False;
               begin
                  if Node_Valid (Def_Par) then
                     Unit_Par := Get_Node (Def_Par).Parent;
                  end if;
                  Is_Prot_Entry :=
                    Node_Valid (Unit_Par)
                    and then (Get_Node (Unit_Par).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (Unit_Par).Decl_Kind = A_Single_Protected_Declaration);
                  if not Node_Valid (Unit_Par) then
                     return False;
                  end if;
                  for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                     declare
                        Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
                     begin
                        if (Sc.Kind = SK_Task or else Sc.Kind = SK_Protected) then
                           return Sc.Owner_Node = Unit_Par
                             and then Node_Valid (Get_Node (Unit_Par).Sem_Body);
                        elsif Sc.Kind = SK_Entry then
                           if not Is_Prot_Entry then
                              return False;
                           end if;
                        elsif Sc.Kind = SK_Subprogram then
                           -- Allowed ONLY if this subprogram is an immediate protected
                           -- operation of Unit_Par; never inside a nested subprogram of a task.
                           if not Is_Prot_Entry
                             or else I = Scope_Vecs.First_Index (S.Scopes)
                             or else Scope_Vecs.Element (S.Scopes, I - 1).Kind /= SK_Protected
                             or else Scope_Vecs.Element (S.Scopes, I - 1).Owner_Node /= Unit_Par
                           then
                              return False;
                           end if;
                        elsif (Sc.Kind = SK_Package_Vis or else Sc.Kind = SK_Package_Priv or else Sc.Kind = SK_Package_Body or else Sc.Kind = SK_Generic)
                        then
                           return False;
                        end if;
                     end;
                  end loop;
                  return False;
               end Entry_Owned_By_Enclosing_Body;
            begin
               if PR.Elem_Kind = An_Expression
                 and then (PR.Expr_Kind = A_Function_Call or else PR.Expr_Kind = An_Indexed_Component)
                 and then Node_Valid (PR.C1)
               then
                  Entry_Name_N := PR.C1;
                  Is_Family    := True;
               end if;

               if Get_Node (Entry_Name_N).Expr_Kind = A_Selected_Component then
                  declare
                     EN_Rec : constant Node_Rec := Get_Node (Entry_Name_N);
                     Owners : constant Node_Vecs.Vector :=
                       Try_Resolve_Scope_Prefixes (S, EN_Rec.C1);
                  begin
                     if Node_Valid (EN_Rec.C2) then
                        for It_88 in 1 .. Natural (Node_Vecs.Length (Owners)) loop
                           declare
                              Owner : constant Node_Id := Node_Vecs.Element (Owners, It_88);
                           begin
                              declare
                                 Sub_Found : constant Node_Vecs.Vector :=
                                   Lookup_Selected
                                     (S, Owner, Lower_Name (EN_Rec.C2), Include_Priv => True);
                              begin
                                 if not Node_Vecs.Is_Empty (Sub_Found) then
                                    for It_89 in 1 .. Natural (Node_Vecs.Length (Sub_Found)) loop
                                       declare
                                          D : constant Node_Id := Node_Vecs.Element (Sub_Found, It_89);
                                       begin
                                          if Is_Entry_Decl (Decl_Of_Def_Name (D))
                                            and then Entry_Owned_By_Enclosing_Body (Decl_Of_Def_Name (D))
                                          then
                                             Scope_Owner := Owner;
                                             Node_Vecs.Append (Found, D);
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end;
                        end loop;
                     end if;
                  end;
               else
                  Found := Lookup_Direct (S, Lower_Name (Entry_Name_N), Allow_Ops => False);
               end if;

               for It_90 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                  declare
                     D : constant Node_Id := Node_Vecs.Element (Found, It_90);
                  begin
                     declare
                        Decl : constant Node_Id := Decl_Of_Def_Name (D);
                     begin
                        if Is_Entry_Decl (Decl)
                          and then Entry_Owned_By_Enclosing_Body (Decl)
                        then
                           if Node_Valid (Scope_Owner)
                             and then Get_Node (Entry_Name_N).Expr_Kind = A_Selected_Component
                           then
                              declare
                                 EN_Rec : constant Node_Rec := Get_Node (Entry_Name_N);
                              begin
                                 Set_Name_Sem (EN_Rec.C1, First_Def_Name (Scope_Owner), Scope_Owner);
                                 Set_Name_Sem (EN_Rec.C2, D, Decl);
                              end;
                           end if;
                           Set_Name_Sem (Entry_Name_N, D, Decl);

                           if Node_Valid (Get_Node (Decl).C1) and then not Is_Family then
                              Sem_Error
                                (S, Expr,
                                 "'Count on an entry family requires an entry family index (RM 9.9(5))");
                              Found_Entry := True;
                              exit;
                           elsif not Node_Valid (Get_Node (Decl).C1) and then Is_Family then
                              Sem_Error
                                (S, Expr,
                                 "entry index is not allowed for a non-family entry in 'Count (RM 9.9(5))");
                              Found_Entry := True;
                              exit;
                           elsif Is_Family and then Node_Valid (Get_Node (Decl).C1)
                             and then List_Length (PR.L1) >= 1
                           then
                              declare
                                 Fam_Idx_T : constant Node_Id :=
                                   Get_Node (Get_Node (Decl).C1).Sem_Type;
                                 Idx_E : Node_Id := Nil_Node_Id;
                              begin
                                 if PR.Expr_Kind = A_Function_Call then
                                    Idx_E := Get_Node (List_Item (PR.L1, 1)).C2;
                                 else
                                    Idx_E := List_Item (PR.L1, 1);
                                 end if;
                                 Resolve_Expr (S, Idx_E, Fam_Idx_T);
                              end;
                           end if;
                           Found_Entry := True;
                           exit;
                        end if;
                     end;
                  end;
               end loop;

               if not Found_Entry then
                  Sem_Error
                    (S, Expr,
                     "'Count is only allowed for an entry of an enclosing task or protected body (RM 9.9(5))");
               end if;
            end;

         when An_Identity_Attribute =>
            -- Exception'Identity (direct or expanded Pkg.Exc'Identity, RM 11.4.1(4)) or Task'Identity
            declare
               PR     : constant Node_Rec := Get_Node (Rec.C1);
               Found  : Node_Vecs.Vector;
               Is_Exc : Boolean := False;
            begin
               if PR.Elem_Kind = An_Expression
                 and then PR.Expr_Kind = A_Selected_Component
               then
                  declare
                     Owner : constant Node_Id := Try_Resolve_Scope_Prefix (S, PR.C1);
                  begin
                     if Node_Valid (Owner) and then Node_Valid (PR.C2) then
                        Found := Lookup_Selected
                          (S, Owner, Lower_Name (PR.C2),
                           Include_Priv => Can_See_Private_Part (S, Owner));
                        for It_91 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                           declare
                              D : constant Node_Id := Node_Vecs.Element (Found, It_91);
                           begin
                              declare
                                 Decl : constant Node_Id := Decl_Of_Def_Name (D);
                              begin
                                 if Node_Valid (Decl)
                                   and then (Get_Node (Decl).Decl_Kind = An_Exception_Declaration or else Get_Node (Decl).Decl_Kind = An_Exception_Renaming_Declaration)
                                 then
                                    Set_Name_Sem (PR.C1, First_Def_Name (Owner), Owner);
                                    Set_Name_Sem (Rec.C1, D, Decl);
                                    Is_Exc := True;
                                    exit;
                                 end if;
                              end;
                           end;
                        end loop;
                     end if;
                  end;
               else
                  Found := Lookup_Direct (S, Lower_Name (Rec.C1), Allow_Ops => False);
                  for It_92 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                     declare
                        D : constant Node_Id := Node_Vecs.Element (Found, It_92);
                     begin
                        declare
                           Decl : constant Node_Id := Decl_Of_Def_Name (D);
                        begin
                           if Node_Valid (Decl)
                             and then (Get_Node (Decl).Decl_Kind = An_Exception_Declaration or else Get_Node (Decl).Decl_Kind = An_Exception_Renaming_Declaration)
                           then
                              Set_Name_Sem (Rec.C1, D, Decl);
                              Is_Exc := True;
                              exit;
                           end if;
                        end;
                     end;
                  end loop;
               end if;

               if not Is_Exc then
                  Resolve_Expr (S, Rec.C1, Nil_Node_Id);
               end if;
            end;

         when An_Address_Attribute =>
            -- RM 13.3(11), 10.1(1): X'Address prefix must denote an object, program unit
            -- (package, subprogram, task unit, protected unit, generic unit), or label
            -- (not an ordinary type/subtype, derived task/protected type, named number,
            -- exception, literal, or attribute value).
            declare
               Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, Rec.C1);
            begin
               if Node_Valid (Sub_T)
                 and then (Get_Node (Sub_T).Decl_Kind = A_Task_Type_Declaration or else Get_Node (Sub_T).Decl_Kind = A_Protected_Type_Declaration)
               then
                  Set_Name_Sem (Rec.C1, First_Def_Name (Sub_T), Sub_T);
               elsif Node_Valid (Sub_T) then
                  Sem_Error
                    (S, Rec.C1,
                     "'Address cannot be applied to a type or subtype (RM 13.3(11))");
               else
                  declare
                     Cands      : Interp_Vecs.Vector;
                     Was_Active : Boolean;
                  begin
                     Begin_Interp_Memo (Was_Active);
                     Collect_Interps (S, Rec.C1, Cands);
                     End_Interp_Memo (Was_Active);
                     if not Interp_Vecs.Is_Empty (Cands) then
                        Resolve_Expr (S, Rec.C1, Nil_Node_Id);
                        declare
                           PR : constant Node_Rec := Get_Node (Rec.C1);
                        begin
                           if (PR.Expr_Kind = An_Integer_Literal or else PR.Expr_Kind = A_Real_Literal or else PR.Expr_Kind = A_Character_Literal or else PR.Expr_Kind = A_String_Literal or else PR.Expr_Kind = A_Null_Literal or else PR.Expr_Kind = An_Attribute_Reference)
                           then
                              Sem_Error
                                (S, Rec.C1,
                                 "'Address prefix must denote an object, program unit, or label (RM 13.3(11))");
                           elsif Node_Valid (PR.Sem_Decl)
                             and then (Get_Node (PR.Sem_Decl).Decl_Kind = An_Integer_Number_Declaration or else Get_Node (PR.Sem_Decl).Decl_Kind = A_Real_Number_Declaration or else Get_Node (PR.Sem_Decl).Decl_Kind = An_Enumeration_Literal_Specification)
                           then
                              Sem_Error
                                (S, Rec.C1,
                                 "'Address cannot be applied to a named number or literal (RM 13.3(11))");
                           end if;
                        end;
                     else
                        -- Subprogram, package, task, protected, entry, or label name
                        declare
                           PR    : constant Node_Rec := Get_Node (Rec.C1);
                           Found : Node_Vecs.Vector;
                        begin
                           if PR.Expr_Kind = An_Identifier then
                              Found := Lookup_Direct (S, Lower_Name (Rec.C1), Allow_Ops => True);
                           elsif PR.Expr_Kind = A_Selected_Component then
                              declare
                                 Owner : constant Node_Id := Try_Resolve_Scope_Prefix (S, PR.C1);
                              begin
                                 if Node_Valid (Owner) and then Node_Valid (PR.C2) then
                                    Found := Lookup_Selected
                                      (S, Owner, Lower_Name (PR.C2),
                                       Include_Priv => Can_See_Private_Part (S, Owner));
                                 end if;
                              end;
                           end if;
                           if not Node_Vecs.Is_Empty (Found) then
                              declare
                                 FDef  : constant Node_Id := Node_Vecs.First_Element (Found);
                                 FDecl : constant Node_Id := Decl_Of_Def_Name (FDef);
                              begin
                                 Set_Name_Sem (Rec.C1, FDef, FDecl);
                                 if Node_Valid (FDecl)
                                   and then (Get_Node (FDecl).Decl_Kind = An_Exception_Declaration or else Get_Node (FDecl).Decl_Kind = An_Exception_Renaming_Declaration)
                                 then
                                    Sem_Error
                                      (S, Rec.C1,
                                       "'Address cannot be applied to an exception (RM 13.3(11))");
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;

         when An_Unknown_Attribute =>
            declare
               Attr_Img_U : Unbounded_String := To_Unbounded_String ("?");
            begin
               if Node_Valid (Rec.C2) then
                  Attr_Img_U := To_Unbounded_String (Name_Text (Get_Node (Rec.C2).Name));
               end if;
               declare
                  Attr_Img : constant String := To_String (Attr_Img_U);
                  Attr_Low : constant String := To_Lower (Attr_Img);
               begin
                  if Attr_Low = "epsilon"
                    or else Attr_Low = "emax"
                    or else Attr_Low = "safe_emax"
                  then
                     -- RM 4.1.4(12) implementation-defined (Ada 83) floating-point attributes
                     declare
                        T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
                     begin
                        if Node_Valid (T) and then not Is_Floating_Point (T) then
                           Sem_Error
                             (S, Expr,
                              "'" & Attr_Img & " prefix must be a floating-point subtype");
                        end if;
                     end;
                  elsif Attr_Low = "small"
                    or else Attr_Low = "mantissa"
                    or else Attr_Low = "large"
                    or else Attr_Low = "safe_large"
                    or else Attr_Low = "safe_small"
                  then
                     -- RM 4.1.4(12) implementation-defined (Ada 83) floating/fixed-point attributes
                     declare
                        T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
                     begin
                        if Node_Valid (T)
                          and then not Is_Floating_Point (T)
                          and then not Is_Fixed_Point (T)
                        then
                           Sem_Error
                             (S, Expr,
                              "'" & Attr_Img & " prefix must be a floating-point or fixed-point subtype");
                        end if;
                     end;
                  elsif Attr_Low = "mod" then
                     declare
                        T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
                     begin
                        if Node_Valid (T) and then not Is_Modular_Integer (T) then
                           Sem_Error (S, Expr, "'Mod prefix must be a modular subtype");
                        end if;
                     end;
                  else
                     Sem_Error (S, Expr, "unrecognized attribute '" & Attr_Img & "'");
                  end if;
               end;
            end;

         when others =>
            null;
      end case;

      Rec.Sem_Type := Res;
      Set_Node (Expr, Rec);
      return Res;
   end Commit_Attr_Ref;

   function Commit_Attr_Call
     (S      : Sem_Context;
      Expr   : Node_Id;
      Chosen : Interp) return Node_Id
   is
      Rec       : Node_Rec := Get_Node (Expr);
      Attr_Node : constant Node_Id := Rec.C1;
      Attr_Rec  : Node_Rec := Get_Node (Attr_Node);
      AK        : constant Attribute_Kinds := Chosen.Attr_Kind;
      Sub_T     : constant Node_Id := Resolve_Subtype_Mark (S, Attr_Rec.C1);
      Num_A     : constant Natural := List_Length (Rec.L1);
      Arg1      : Node_Id := Nil_Node_Id;
      Arg2      : Node_Id := Nil_Node_Id;
      Res_T     : constant Node_Id := Chosen.Result_Type;
   begin
      if Num_A >= 1 then
         Arg1 := Get_Node (List_Item (Rec.L1, 1)).C2;
      end if;
      if Num_A >= 2 then
         Arg2 := Get_Node (List_Item (Rec.L1, 2)).C2;
      end if;
      case AK is
         when A_Pos_Attribute | An_Image_Attribute | A_Wide_Image_Attribute
            | A_Pred_Attribute | A_Succ_Attribute
            | A_Floor_Attribute | A_Ceiling_Attribute
            | A_Truncation_Attribute | A_Rounding_Attribute
            | An_Unbiased_Rounding_Attribute
            | A_Machine_Attribute | A_Model_Attribute | A_Fraction_Attribute
            | An_Exponent_Attribute
         =>
            Resolve_Expr (S, Arg1, Sub_T);

         when A_Val_Attribute | A_Modulus_Attribute =>
            declare
               Raw_A      : Interp_Vecs.Vector;
               Ints_A     : Interp_Vecs.Vector;
               Fin_A      : Interp_Vecs.Vector;
               Was_Active : Boolean;
               T1         : Node_Id := Nil_Node_Id;
            begin
               -- RM 3.5.5(6): S'Val / S'Mod argument expected type is any integer type.
               Begin_Interp_Memo (Was_Active);
               Collect_Interps (S, Arg1, Raw_A);
               for It_93 in 1 .. Natural (Interp_Vecs.Length (Raw_A)) loop
                  declare
                     C : constant Interp := Interp_Vecs.Element (Raw_A, It_93);
                  begin
                     if Node_Valid (C.Result_Type)
                       and then (Is_Integer (C.Result_Type)
                                 or else Is_Universal_Int (S, C.Result_Type))
                     then
                        Interp_Vecs.Append (Ints_A, C);
                     end if;
                  end;
               end loop;
               if not Interp_Vecs.Is_Empty (Ints_A) then
                  Filter_And_Prefer_Interps (S, Arg1, Ints_A, Nil_Node_Id, False, Fin_A);
                  End_Interp_Memo (Was_Active);
                  if Natural (Interp_Vecs.Length (Fin_A)) > 1 then
                     Sem_Error (S, Arg1, "ambiguous expression: multiple valid interpretations");
                  end if;
                  if not Interp_Vecs.Is_Empty (Fin_A) then
                     T1 := Commit_Interp
                       (S, Arg1, Interp_Vecs.First_Element (Fin_A), Interp_Vecs.First_Element (Fin_A).Result_Type);
                  end if;
               else
                  End_Interp_Memo (Was_Active);
                  T1 := Resolve_Expr (S, Arg1, Nil_Node_Id);
               end if;
               if Node_Valid (T1) and then not Is_Integer (T1)
                 and then not Is_Universal_Int (S, T1)
               then
                  Sem_Error (S, Arg1, "attribute argument must be an integer");
               end if;
            end;

         when A_Value_Attribute =>
            Resolve_Expr (S, Arg1, S.Std.String_Decl);

         when A_Wide_Value_Attribute =>
            Resolve_Expr (S, Arg1, S.Std.Wide_String_Decl);

         when A_Min_Attribute | A_Max_Attribute
            | A_Remainder_Attribute | An_Adjacent_Attribute | A_Copy_Sign_Attribute
         =>
            Resolve_Expr (S, Arg1, Sub_T);
            Resolve_Expr (S, Arg2, Sub_T);

         when A_Compose_Attribute | A_Scaling_Attribute | A_Leading_Part_Attribute =>
            Resolve_Expr (S, Arg1, Sub_T);
            declare
               D2 : constant Node_Id := Resolve_Expr (S, Arg2, Nil_Node_Id);
            begin
               if Node_Valid (D2) and then not Is_Integer (D2)
                 and then not Is_Universal_Int (S, D2)
               then
                  Sem_Error (S, Arg2, "second argument must be an integer");
               end if;
            end;

         when A_Round_Attribute =>
            declare
               D1 : constant Node_Id := Resolve_Expr (S, Arg1, Nil_Node_Id);
            begin
               if Node_Valid (D1) and then not Is_Real (D1)
                 and then not Is_Universal_Real (S, D1)
               then
                  Sem_Error (S, Arg1, "'Round argument must be a real value");
               end if;
            end;

         when An_Input_Attribute =>
            if Node_Valid (Sub_T)
              and then not Is_Stream_Attr_Available (S, Sub_T, An_Input_Attribute)
            then
               Sem_Error
                 (S, Attr_Node,
                  "'Input attribute is not available for limited type (RM 13.13.2(36))");
            end if;
            declare
               S_Exp_T : constant Node_Id :=
                 Make_Stream_Access_Type (S, Rec.Unit, Rec.Span);
            begin
               Resolve_Expr (S, Arg1, S_Exp_T);
            end;

         when others =>
            null;
      end case;

      Attr_Rec.Sem_Type := Res_T;
      Set_Node (Attr_Node, Attr_Rec);

      Rec.Sem_Type      := Res_T;
      Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
      Set_Node (Expr, Rec);
      return Res_T;
   end Commit_Attr_Call;

   -- =========================================================================
   -- Pass 2: Commit Interpretation & Reclassify ASIS Nodes
   -- =========================================================================

   function Commit_Interp
     (S          : Sem_Context;
      Expr       : Node_Id;
      Chosen     : Interp;
      Expected_T : Node_Id;
      Any_Class  : Boolean := False) return Node_Id
   is
      Rec   : Node_Rec := Get_Node (Expr);
      Res_T : Node_Id  := Chosen.Result_Type;
   begin
      case Chosen.Kind is
         when IK_Literal =>
            if Rec.Expr_Kind = A_String_Literal then
               if Node_Valid (Expected_T) and then Is_String_Type (S, Expected_T) then
                  Res_T := Expected_T;
               else
                  Res_T := S.Std.String_Decl;
               end if;
            elsif Rec.Expr_Kind = A_Character_Literal then
               if Node_Valid (Chosen.Def_Node) then
                  Rec.Sem_Def  := Chosen.Def_Node;
                  Rec.Sem_Decl := Chosen.Decl_Node;
               elsif Node_Valid (Res_T) then
                  declare
                     LD : constant Node_Id :=
                       Find_Char_Literal_In_Type (Res_T, Name_Text (Rec.Name));
                  begin
                     if Node_Valid (LD) then
                        Rec.Sem_Def  := LD;
                        Rec.Sem_Decl := Decl_Of_Def_Name (LD);
                     end if;
                  end;
               end if;
            elsif Rec.Expr_Kind = A_Null_Literal then
               if Node_Valid (Expected_T) and then Is_Access (Expected_T) then
                  Res_T := Expected_T;
               end if;
            end if;
            Rec.Sem_Type := Res_T;
            Set_Node (Expr, Rec);

         when IK_Entity =>
            if Rec.Expr_Kind = A_Selected_Component then
               if Node_Valid (Chosen.Prefix_Def) then
                  Set_Name_Sem (Rec.C1, First_Def_Name (Chosen.Prefix_Def), Chosen.Prefix_Def);
               elsif Node_Valid (Chosen.Prefix_Type) then
                  Resolve_Expr (S, Rec.C1, Chosen.Prefix_Type);
               end if;
               Set_Name_Sem (Rec.C2, Chosen.Def_Node, Chosen.Decl_Node, Res_T);
            end if;

            -- Reclassify identifier to An_Enumeration_Literal when it denotes an enum literal
            if Rec.Expr_Kind = An_Identifier
              and then Node_Valid (Chosen.Decl_Node)
              and then Get_Node (Chosen.Decl_Node).Decl_Kind = An_Enumeration_Literal_Specification
            then
               Rec.Expr_Kind := An_Enumeration_Literal;
            end if;

            -- Parameterless call to abstract function check (RM 3.9.2(18-19), 3.9.3(7))
            if Chosen.Is_Paramless and then Node_Valid (Chosen.Decl_Node)
              and then Get_Node (Chosen.Decl_Node).Is_Abstract
            then
               declare
                  Ctrl_T : constant Node_Id := Find_Controlling_Type (S, Chosen.Decl_Node);
               begin
                  if Is_Dyn_Tagged_Assignment_RHS (Expr, Expected_T) then
                     Rec.Is_Dispatching_Call := True;
                  elsif not Is_Parent_Controlling_Call_Actual (S, Expr, Ctrl_T, Expected_T) then
                     Sem_Error
                       (S, Expr,
                        "cannot make a non-dispatching call to abstract function");
                  end if;
               end;
            end if;

            -- RM 13.14(8, 14): referencing an object in a freezing expression freezes the object
            if Node_Valid (Chosen.Decl_Node)
              and then not In_Non_Freezing_Context (S, Expr)
              and then Get_Node (Chosen.Decl_Node).Elem_Kind = A_Declaration
              and then (Get_Node (Chosen.Decl_Node).Decl_Kind = A_Variable_Declaration or else Get_Node (Chosen.Decl_Node).Decl_Kind = A_Constant_Declaration or else Get_Node (Chosen.Decl_Node).Decl_Kind = A_Deferred_Constant_Declaration or else Get_Node (Chosen.Decl_Node).Decl_Kind = A_Single_Task_Declaration or else Get_Node (Chosen.Decl_Node).Decl_Kind = A_Single_Protected_Declaration)
            then
               declare
                  Obj_R : Node_Rec := Get_Node (Chosen.Decl_Node);
               begin
                  if not Obj_R.Is_Frozen then
                     Obj_R.Is_Frozen := True;
                     Set_Node (Chosen.Decl_Node, Obj_R);
                  end if;
               end;
            end if;

            Rec.Sem_Def       := Chosen.Def_Node;
            Rec.Sem_Decl      := Chosen.Decl_Node;
            Rec.Sem_Type      := Res_T;
            Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
            Set_Node (Expr, Rec);

         when IK_Deref =>
            Resolve_Expr (S, Rec.C1, Chosen.Prefix_Type);
            -- RM 3.10.1(10): dereference of an incomplete type is illegal before completion
            if not Chosen.Is_Paramless and then Node_Valid (Res_T)
              and then Is_Incomplete (Res_T)
            then
               Sem_Error
                 (S, Expr,
                  "cannot dereference access to uncompleted incomplete type (RM 3.10.1(10))");
            end if;
            Rec.Sem_Type      := Res_T;
            Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
            Set_Node (Expr, Rec);

         when IK_Conversion =>
            declare
               Target_T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
               Arg_Expr : Node_Id;
               Src_T    : Node_Id := Nil_Node_Id;
            begin
               if Rec.Expr_Kind = A_Function_Call then
                  -- Reclassify syntactic A_Function_Call -> A_Type_Conversion!
                  Arg_Expr := Get_Node (List_Item (Rec.L1, 1)).C2;
                  Rec.Expr_Kind := A_Type_Conversion;
                  Rec.C2        := Arg_Expr;
                  Rec.L1        := Empty_Slice;
                  Set_Node (Expr, Rec);
                  Set_Parent (Arg_Expr, Expr);
               else
                  Arg_Expr := Rec.C2;
               end if;

               -- Resolve operand, preferring an interpretation convertible to Target_T
               declare
                  Eff_Arg       : Node_Id := Arg_Expr;
                  Eff_K         : Expression_Kinds := Not_An_Expression;
                  AC            : Interp_Vecs.Vector;
                  Conv          : Interp_Vecs.Vector;
                  Filtered_Conv : Interp_Vecs.Vector;
                  Was_Active    : Boolean;
               begin
                  while Node_Valid (Eff_Arg)
                    and then Get_Node (Eff_Arg).Elem_Kind = An_Expression
                    and then Get_Node (Eff_Arg).Expr_Kind = A_Parenthesized_Expression
                  loop
                     Eff_Arg := Get_Node (Eff_Arg).C1;
                  end loop;
                  if Node_Valid (Eff_Arg) then
                     Eff_K := Get_Node (Eff_Arg).Expr_Kind;
                  end if;

                  -- RM 4.6(6), 4.2(3-4), 4.3(3): Aggregates, string literals, and null
                  -- literals cannot be direct operands of a type conversion.
                  if (Eff_K = A_String_Literal or else Eff_K = A_Null_Literal or else Eff_K = A_Record_Aggregate or else Eff_K = An_Extension_Aggregate or else Eff_K = A_Positional_Array_Aggregate or else Eff_K = A_Named_Array_Aggregate)
                  then
                     Sem_Error
                       (S, Arg_Expr,
                        "aggregate, string literal, or null literal cannot be the operand of a type conversion (RM 4.6(6))");
                  else
                     Begin_Interp_Memo (Was_Active);
                     Collect_Interps (S, Arg_Expr, AC);
                     for It_94 in 1 .. Natural (Interp_Vecs.Length (AC)) loop
                        declare
                           AI : constant Interp := Interp_Vecs.Element (AC, It_94);
                        begin
                           if AI.Kind /= IK_Aggregate
                             and then Node_Valid (AI.Result_Type)
                             and then Is_Convertible (S, AI.Result_Type, Target_T)
                           then
                              Interp_Vecs.Append (Conv, AI);
                           end if;
                        end;
                     end loop;

                     Filter_And_Prefer_Interps
                       (S, Arg_Expr, Conv, Nil_Node_Id, False, Filtered_Conv);
                     End_Interp_Memo (Was_Active);

                     if Natural (Interp_Vecs.Length (Filtered_Conv)) = 1 then
                        Src_T := Commit_Interp (S, Arg_Expr, Interp_Vecs.First_Element (Filtered_Conv), Target_T);
                     elsif Natural (Interp_Vecs.Length (Filtered_Conv)) > 1 then
                        Sem_Error (S, Arg_Expr, "ambiguous operand in type conversion");
                        Src_T := Commit_Interp (S, Arg_Expr, Interp_Vecs.First_Element (Filtered_Conv), Target_T);
                     else
                        Src_T := Resolve_Expr (S, Arg_Expr, Nil_Node_Id);
                     end if;
                  end if;
               end;

               if Node_Valid (Src_T) and then Node_Valid (Target_T) then
                  if not Is_Convertible (S, Src_T, Target_T) then
                     Sem_Error (S, Expr, "illegal type conversion between incompatible types");
                  elsif Is_Access (Src_T) and then Is_Access (Target_T)
                    and then not Is_Universal_Access (S, Src_T)
                    and then not Is_Universal_Access (S, Target_T)
                    and then not Is_Synthetic_Anon_Access (S, Src_T)
                    and then not Is_Synthetic_Anon_Access (S, Target_T)
                  then
                     -- RM 4.6(17), 4.6(48), 12.3(11): static accessibility check on access conversion
                     -- applies outside generic bodies (in a generic body or instance body it is a
                     -- dynamic Program_Error check, not a compile-time legality error).
                     declare
                        In_Inst_Body : Boolean := S.In_Generic_Body;
                     begin
                        if not In_Inst_Body and then Get_Node (Expr).Is_Part_Of_Instance then
                           for SI in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                              declare
                                 Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, SI);
                              begin
                                 if (Sc.Kind = SK_Package_Body or else Sc.Kind = SK_Subprogram or else Sc.Kind = SK_Task or else Sc.Kind = SK_Protected or else Sc.Kind = SK_Entry)
                                   and then Node_Valid (Sc.Owner_Node)
                                   and then Get_Node (Sc.Owner_Node).Is_Part_Of_Instance
                                 then
                                    In_Inst_Body := True;
                                    exit;
                                 end if;
                              end;
                           end loop;
                        end if;
                        if not In_Inst_Body
                          and then Accessibility_Level (Base_Type_Decl (Src_T)) >
                                   Accessibility_Level (Base_Type_Decl (Target_T))
                        then
                           Sem_Error
                             (S, Expr,
                              "accessibility check failed: source access type is more deeply nested than target access type (RM 4.6(17))");
                        end if;
                     end;
                  end if;
               end if;

               Res_T := Target_T;
               Rec := Get_Node (Expr);
               Rec.Sem_Type      := Res_T;
               Rec.Sem_Def       := Nil_Node_Id;
               Rec.Sem_Decl      := Nil_Node_Id;
               Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
               Set_Node (Expr, Rec);
            end;

         when IK_Slice =>
            declare
               PT : constant Node_Id := Resolve_Expr (S, Rec.C1, Chosen.Prefix_Type);
               AT_Id : Node_Id := PT;
            begin
               if Is_Access_To_Object (AT_Id) then
                  AT_Id := Designated_Type (AT_Id);
               end if;

               if Rec.Expr_Kind = A_Function_Call then
                  -- Reclassify syntactic A_Function_Call A(Sub) -> A_Slice!
                  declare
                     Sub_Mark : constant Node_Id := Get_Node (List_Item (Rec.L1, 1)).C2;
                     Sub_T    : constant Node_Id := Resolve_Subtype_Mark (S, Sub_Mark);
                     DR_Id    : constant Node_Id :=
                       New_Node (Rec.Unit, A_Definition, Get_Node (Sub_Mark).Span);
                     DR_Rec   : Node_Rec := Get_Node (DR_Id);
                  begin
                     DR_Rec.Def_Kind        := A_Discrete_Range;
                     DR_Rec.Disc_Range_Kind := A_Discrete_Subtype_Indication;
                     DR_Rec.C1              := Sub_Mark;
                     DR_Rec.C2              := Nil_Node_Id;
                     DR_Rec.Sem_Type        := Sub_T;
                     Set_Node (DR_Id, DR_Rec);
                     Set_Parent (Sub_Mark, DR_Id);

                     Rec.Expr_Kind := A_Slice;
                     Rec.C2        := DR_Id;
                     Rec.L1        := Empty_Slice;
                     Set_Node (Expr, Rec);
                     Set_Parent (DR_Id, Expr);
                  end;
               else
                  Resolve_Range (S, Rec.C2, Array_Index_Type (AT_Id, 1));
               end if;

               Res_T := Base_Type_Decl (AT_Id);
               Rec := Get_Node (Expr);
               Rec.Sem_Type := Res_T;
               Set_Node (Expr, Rec);
            end;

         when IK_Index =>
            declare
               PT    : constant Node_Id := Resolve_Expr (S, Rec.C1, Chosen.Prefix_Type);
               AT_Id : Node_Id := PT;
               Num_I : constant Natural := List_Length (Rec.L1);
            begin
               if Is_Access_To_Object (AT_Id) then
                  AT_Id := Designated_Type (AT_Id);
               end if;

               if Rec.Expr_Kind = A_Function_Call then
                  -- Reclassify syntactic A_Function_Call -> An_Indexed_Component!
                  declare
                     Idx_Vec : Node_Vecs.Vector;
                  begin
                     for D in 1 .. Num_I loop
                        declare
                           Idx_E : constant Node_Id := Get_Node (List_Item (Rec.L1, D)).C2;
                           Idx_T : constant Node_Id := Array_Index_Type (AT_Id, D);
                        begin
                           Resolve_Expr (S, Idx_E, Idx_T);
                           Node_Vecs.Append (Idx_Vec, Idx_E);
                        end;
                     end loop;

                     Rec.Expr_Kind := An_Indexed_Component;
                     Rec.L1        := Make_List (Idx_Vec, Parent => Expr);
                     Rec.Sem_Def   := Nil_Node_Id;
                     Rec.Sem_Decl  := Nil_Node_Id;
                  end;
               else
                  for D in 1 .. Num_I loop
                     Resolve_Expr (S, List_Item (Rec.L1, D), Array_Index_Type (AT_Id, D));
                  end loop;
               end if;

               Res_T := Array_Component_Type (AT_Id);
               Rec.Sem_Type      := Res_T;
               Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
               Set_Node (Expr, Rec);
            end;

         when IK_Attr_Call =>
            Res_T := Commit_Attr_Call (S, Expr, Chosen);

         when IK_Call =>
            if Chosen.Is_Synth_Op then
               -- Synthesized RM 4.5 predefined operator
               declare
                  Num_A : constant Natural := List_Length (Rec.L1);
               begin
                  if Num_A >= 1 then
                     declare
                        A1 : constant Node_Id := Get_Node (List_Item (Rec.L1, 1)).C2;
                        T1 : constant Node_Id := Resolve_Expr (S, A1, Chosen.Op_Arg1_Type);
                        pragma Unreferenced (T1);
                     begin
                        null;
                     end;
                  end if;
                  if Num_A >= 2 then
                     declare
                        A2 : constant Node_Id := Get_Node (List_Item (Rec.L1, 2)).C2;
                        T2 : constant Node_Id := Resolve_Expr (S, A2, Chosen.Op_Arg2_Type);
                        pragma Unreferenced (T2);
                     begin
                        null;
                     end;
                  end if;
               end;

               -- Resolve universal_fixed result to Expected_T if Expected_T is fixed-point
               if Is_Universal_Fixed (S, Res_T)
                 and then Node_Valid (Expected_T) and then Is_Fixed_Point (Expected_T)
               then
                  Res_T := Expected_T;
               end if;

               -- Link synthesized predefined operator prefix to its Standard / visible predefined op
               if Node_Valid (Rec.C1) then
                  declare
                     Op_Defs    : Node_Vecs.Vector;
                     Num_A      : constant Natural := List_Length (Rec.L1);
                     Want_A1    : Node_Id := Base_Type_Decl (Chosen.Op_Arg1_Type);
                     Want_A2    : Node_Id := Base_Type_Decl (Chosen.Op_Arg2_Type);
                     Best_D     : Node_Id := Nil_Node_Id;
                     Fallback_D : Node_Id := Nil_Node_Id;
                  begin
                     if Is_Universal_Int (S, Want_A1) then
                        Want_A1 := S.Std.Root_Int_Decl;
                     elsif Is_Universal_Real (S, Want_A1) then
                        Want_A1 := S.Std.Root_Real_Decl;
                     end if;
                     if Is_Universal_Int (S, Want_A2) then
                        Want_A2 := S.Std.Root_Int_Decl;
                     elsif Is_Universal_Real (S, Want_A2) then
                        Want_A2 := S.Std.Root_Real_Decl;
                     end if;

                     Collect_Call_Target_Funcs (S, Rec.C1, Op_Defs);
                     if Node_Vecs.Is_Empty (Op_Defs) and then Node_Valid (S.Std.Std_Pkg) then
                        Op_Defs := Lookup_Selected (S, S.Std.Std_Pkg, Lower_Name (Rec.C1));
                     end if;

                     for It_95 in 1 .. Natural (Node_Vecs.Length (Op_Defs)) loop
                        declare
                           Def : constant Node_Id := Node_Vecs.Element (Op_Defs, It_95);
                        begin
                           declare
                              Decl    : constant Node_Id := Decl_Of_Def_Name (Def);
                              Formals : Formal_Vecs.Vector;
                           begin
                              if Node_Valid (Decl) and then Get_Node (Decl).Is_Predefined then
                                 Flatten_Formals (S, Subp_Params (Decl), Formals);
                                 if Natural (Formal_Vecs.Length (Formals)) = Num_A then
                                    declare
                                       P1 : Node_Id := Nil_Node_Id;
                                       P2 : Node_Id := Nil_Node_Id;
                                    begin
                                       if Num_A >= 1 then
                                          P1 := Base_Type_Decl (Formal_Vecs.Element (Formals, 1).Param_Type);
                                       end if;
                                       if Num_A >= 2 then
                                          P2 := Base_Type_Decl (Formal_Vecs.Element (Formals, 2).Param_Type);
                                       end if;
                                       if P1 = Want_A1 and then (Num_A < 2 or else P2 = Want_A2) then
                                          Best_D := Def;
                                          exit;
                                       elsif not Node_Valid (Fallback_D)
                                         and then ((Is_Universal_Int (S, Chosen.Op_Arg1_Type)
                                                    and then P1 = S.Std.Integer_Decl)
                                                   or else (Is_Universal_Real (S, Chosen.Op_Arg1_Type)
                                                            and then P1 = S.Std.Float_Decl))
                                       then
                                          Fallback_D := Def;
                                       end if;
                                    end;
                                 end if;
                              end if;
                           end;
                        end;
                     end loop;

                     if not Node_Valid (Best_D) then
                        Best_D := Fallback_D;
                     end if;
                     if Node_Valid (Best_D) then
                        declare
                           Best_Decl : constant Node_Id := Decl_Of_Def_Name (Best_D);
                        begin
                           Set_Name_Sem (Rec.C1, Best_D, Best_Decl, Res_T);
                           Rec.Sem_Def  := Best_D;
                           Rec.Sem_Decl := Best_Decl;
                        end;
                     end if;
                  end;
               end if;

               Rec.Is_Predefined := True;
               Rec.Sem_Type      := Res_T;
               Set_Node (Expr, Rec);

            elsif (Chosen.Is_Impl_Deref
                   or else (Node_Valid (Rec.C1)
                            and then Get_Node (Rec.C1).Expr_Kind = An_Explicit_Dereference))
              and then Is_Access_To_Subprogram (Chosen.Decl_Node)
            then
               -- Access-to-function call via implicit or explicit dereference
               declare
                  Formals : Formal_Vecs.Vector;
               begin
                  if Chosen.Is_Impl_Deref then
                     Resolve_Expr (S, Rec.C1, Chosen.Prefix_Type);
                  else
                     declare
                        DR : Node_Rec := Get_Node (Rec.C1);
                     begin
                        Resolve_Expr (S, DR.C1, Chosen.Prefix_Type);
                        DR.Sem_Type := Chosen.Prefix_Type;
                        Set_Node (Rec.C1, DR);
                     end;
                  end if;
                  Rec.Sem_Type      := Res_T;
                  Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
                  Set_Node (Expr, Rec);
                  Flatten_Formals (S, Subp_Params (Chosen.Decl_Node), Formals);
                  Bind_And_Check_Call_Args
                    (S, Expr, Chosen.Decl_Node, Formals, Rec.L1, Check_Disp => False);
               end;

            else
               -- Regular / expanded / protected / operator function call
               declare
                  F_Decl  : constant Node_Id := Chosen.Decl_Node;
                  F_Def   : constant Node_Id := Chosen.Def_Node;
                  Formals : Formal_Vecs.Vector;
                  PR      : constant Node_Rec := Get_Node (Rec.C1);
               begin
                  -- Resolve prefix if it's a selected component on a protected object
                  if PR.Expr_Kind = A_Selected_Component then
                     declare
                        Scope_O : constant Node_Id := Try_Resolve_Scope_Prefix (S, PR.C1);
                     begin
                        if Node_Valid (Scope_O) then
                           Set_Name_Sem (PR.C1, First_Def_Name (Scope_O), Scope_O);
                        else
                           Resolve_Expr (S, PR.C1, Nil_Node_Id);
                        end if;
                     end;
                  end if;

                  if Is_Universal_Fixed (S, Res_T)
                    and then Node_Valid (Expected_T) and then Is_Fixed_Point (Expected_T)
                  then
                     Res_T := Expected_T;
                  end if;

                  Set_Name_Sem (Rec.C1, F_Def, F_Decl, Res_T);

                  Rec.Sem_Def       := F_Def;
                  Rec.Sem_Decl      := F_Decl;
                  Rec.Sem_Type      := Res_T;
                  Rec.Is_Predefined := Get_Node (F_Decl).Is_Predefined;
                  Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
                  Set_Node (Expr, Rec);

                  Flatten_Formals (S, Subp_Params (F_Decl), Formals);
                  Bind_And_Check_Call_Args
                    (S, Expr, F_Decl, Formals, Rec.L1,
                     Check_Disp => True, Expected_T => Expected_T);
               end;
            end if;

         when IK_Attr =>
            Res_T := Commit_Attr_Ref (S, Expr, Chosen, Expected_T, Any_Class => Any_Class);

         when IK_Short_Circuit =>
            Resolve_Expr (S, Rec.C1, Res_T);
            declare
               LV : constant Static_Val := Eval_Static (S, Rec.C1);
               Short_Circuited : constant Boolean :=
                 LV.Kind = SV_Enum
                 and then ((Rec.Expr_Kind = An_And_Then_Short_Circuit and then LV.Enum_Pos = 0)
                           or else (Rec.Expr_Kind = An_Or_Else_Short_Circuit
                                    and then LV.Enum_Pos /= 0));
            begin
               if Short_Circuited then
                  In_Unevaluated_Short_Circuit := In_Unevaluated_Short_Circuit + 1;
                  Resolve_Expr (S, Rec.C2, Res_T);
                  In_Unevaluated_Short_Circuit := In_Unevaluated_Short_Circuit - 1;
               else
                  Resolve_Expr (S, Rec.C2, Res_T);
               end if;
               Rec.Sem_Type := Res_T;
               Set_Node (Expr, Rec);
            end;

         when IK_Membership =>
            case Rec.Expr_Kind is
               when An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test =>
                  declare
                     Hint_T : Node_Id := Nil_Node_Id;
                  begin
                     -- RM 4.5.2(3): X in L .. R — resolve X, L, R jointly to common type
                     if Node_Valid (Rec.C2)
                       and then Get_Node (Rec.C2).Constraint_Kind = A_Simple_Expression_Range
                       and then Node_Valid (Get_Node (Rec.C2).C1)
                       and then Node_Valid (Get_Node (Rec.C2).C2)
                     then
                        declare
                           RR         : constant Node_Rec := Get_Node (Rec.C2);
                           XC, LC, RC : Interp_Vecs.Vector;
                           Common     : Node_Vecs.Vector;
                           Was_Active : Boolean;
                        begin
                           Begin_Interp_Memo (Was_Active);
                           Collect_Interps (S, Rec.C1, XC);
                           if Natural (Interp_Vecs.Length (XC)) > 1 then
                              Collect_Interps (S, RR.C1, LC);
                              Collect_Interps (S, RR.C2, RC);
                              for It_96 in 1 .. Natural (Interp_Vecs.Length (XC)) loop
                                 declare
                                    XI : constant Interp := Interp_Vecs.Element (XC, It_96);
                                 begin
                                    declare
                                       XT   : constant Node_Id := XI.Result_Type;
                                       L_Ok : Boolean := False;
                                       R_Ok : Boolean := False;
                                       Dup  : Boolean := False;
                                    begin
                                       if Node_Valid (XT) and then Is_Scalar (XT) then
                                          for It_97 in 1 .. Natural (Interp_Vecs.Length (LC)) loop
                                             declare
                                                LI : constant Interp := Interp_Vecs.Element (LC, It_97);
                                             begin
                                                if Interp_Matches_Expected (S, RR.C1, LI, XT, False) then
                                                   L_Ok := True;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                          if L_Ok then
                                             for It_98 in 1 .. Natural (Interp_Vecs.Length (RC)) loop
                                                declare
                                                   RI : constant Interp := Interp_Vecs.Element (RC, It_98);
                                                begin
                                                   if Interp_Matches_Expected (S, RR.C2, RI, XT, False) then
                                                      R_Ok := True;
                                                      exit;
                                                   end if;
                                                end;
                                             end loop;
                                          end if;
                                          if L_Ok and then R_Ok then
                                             for It_99 in 1 .. Natural (Node_Vecs.Length (Common)) loop
                                                declare
                                                   CT : constant Node_Id := Node_Vecs.Element (Common, It_99);
                                                begin
                                                   if Same_Type_Decl (CT, XT) then
                                                      Dup := True;
                                                      exit;
                                                   end if;
                                                end;
                                             end loop;
                                             if not Dup then
                                                Node_Vecs.Append (Common, Base_Type_Decl (XT));
                                             end if;
                                          end if;
                                       end if;
                                    end;
                                 end;
                              end loop;
                              if Natural (Node_Vecs.Length (Common)) = 1 then
                                 Hint_T := Node_Vecs.First_Element (Common);
                              end if;
                           end if;
                           End_Interp_Memo (Was_Active);
                        end;
                     elsif Node_Valid (Rec.C2)
                       and then Get_Node (Rec.C2).Constraint_Kind = A_Range_Attribute_Reference
                       and then Node_Valid (Get_Node (Rec.C2).C3)
                     then
                        -- RM 4.5.2(3): X in A'Range — use range attribute type as hint for X
                        declare
                           Attr_N     : constant Node_Id := Get_Node (Rec.C2).C3;
                           XC, RC     : Interp_Vecs.Vector;
                           Common     : Node_Vecs.Vector;
                           Was_Active : Boolean;
                        begin
                           Begin_Interp_Memo (Was_Active);
                           Collect_Interps (S, Attr_N, RC);
                           if Natural (Interp_Vecs.Length (RC)) = 1 then
                              Hint_T := Interp_Vecs.First_Element (RC).Result_Type;
                           elsif not Interp_Vecs.Is_Empty (RC) then
                              Collect_Interps (S, Rec.C1, XC);
                              for It_100 in 1 .. Natural (Interp_Vecs.Length (RC)) loop
                                 declare
                                    RI : constant Interp := Interp_Vecs.Element (RC, It_100);
                                 begin
                                    declare
                                       RT  : constant Node_Id := RI.Result_Type;
                                       Dup : Boolean := False;
                                    begin
                                       if Node_Valid (RT) and then Is_Scalar (RT) then
                                          for It_101 in 1 .. Natural (Interp_Vecs.Length (XC)) loop
                                             declare
                                                XI : constant Interp := Interp_Vecs.Element (XC, It_101);
                                             begin
                                                if Interp_Matches_Expected (S, Rec.C1, XI, RT, False) then
                                                   for It_102 in 1 .. Natural (Node_Vecs.Length (Common)) loop
                                                      declare
                                                         CT : constant Node_Id := Node_Vecs.Element (Common, It_102);
                                                      begin
                                                         if Same_Type_Decl (CT, RT) then
                                                            Dup := True;
                                                            exit;
                                                         end if;
                                                      end;
                                                   end loop;
                                                   if not Dup then
                                                      Node_Vecs.Append (Common, Base_Type_Decl (RT));
                                                   end if;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                       end if;
                                    end;
                                 end;
                              end loop;
                              if Natural (Node_Vecs.Length (Common)) = 1 then
                                 Hint_T := Node_Vecs.First_Element (Common);
                              end if;
                           end if;
                           End_Interp_Memo (Was_Active);
                        end;
                     end if;
                     declare
                        X_T : constant Node_Id := Resolve_Expr (S, Rec.C1, Hint_T);
                        R_T : constant Node_Id := Resolve_Range (S, Rec.C2, X_T);
                     begin
                        if Node_Valid (X_T) and then Node_Valid (R_T)
                          and then not Types_Match (S, X_T, R_T)
                        then
                           Sem_Error (S, Expr, "membership test operand and range types do not match");
                        end if;
                     end;
                  end;

               when An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test =>
                  declare
                     Target_T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C2);
                     Exp_C1   : Node_Id := Target_T;
                     X_T      : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (Target_T) and then Is_Tagged (Target_T) then
                        Exp_C1 := Nil_Node_Id;
                     end if;
                     X_T := Resolve_Expr (S, Rec.C1, Exp_C1, Any_Class => True);
                     if Node_Valid (X_T) and then Node_Valid (Target_T) then
                        if Is_Tagged (X_T) and then Is_Tagged (Target_T) then
                           -- RM 4.5.2(2), 3.4.1(9): operand type must cover or be covered by tested type
                           if not Types_Match (S, X_T, Target_T)
                             and then not Types_Match (S, Target_T, X_T)
                           then
                              Sem_Error (S, Expr, "incompatible tagged types in membership test");
                           end if;
                        elsif not Types_Match (S, X_T, Target_T) then
                           Sem_Error (S, Expr, "membership test operand and subtype do not match");
                        end if;
                     end if;
                  end;

               when others =>
                  null;
            end case;

            Res_T := S.Std.Boolean_Decl;
            Rec.Sem_Type := Res_T;
            Set_Node (Expr, Rec);

         when IK_Paren =>
            Res_T := Resolve_Expr (S, Rec.C1, Expected_T);
            Rec.Sem_Type      := Res_T;
            Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
            Set_Node (Expr, Rec);

         when IK_Qualified =>
            declare
               Target_T : constant Node_Id := Resolve_Subtype_Mark (S, Rec.C1);
            begin
               Resolve_Expr (S, Rec.C2, Target_T);
               if Node_Valid (Target_T) and then not In_Non_Freezing_Context (S, Expr) then
                  Freeze_Type (S, Target_T, Expr);
               end if;
               Res_T := Target_T;
               Rec.Sem_Type      := Res_T;
               Rec.Is_Class_Wide := Is_Class_Wide (Res_T);
               Set_Node (Expr, Rec);
            end;

         when IK_Allocator =>
            if not Node_Valid (Expected_T) or else not Is_Access_To_Object (Expected_T) then
               Sem_Error (S, Expr, "allocator requires an access-to-object type from context");
               return Nil_Node_Id;
            end if;
            if Is_Access_Constant (Expected_T) then
               -- RM 4.8(5): allocator for access-to-constant must be initialized (qualified)
               if Rec.Expr_Kind = An_Allocation_From_Subtype then
                  Sem_Error
                    (S, Expr,
                     "allocator for access-to-constant type must be initialized (RM 4.8(5))");
               end if;
            end if;
            declare
               Desig_T : constant Node_Id := Designated_Type (Expected_T);
               Alloc_T : Node_Id;
            begin
               if Rec.Expr_Kind = An_Allocation_From_Subtype then
                  Alloc_T := Resolve_Subtype_Indication (S, Rec.C1);
                  -- RM 3.10.2(14, 28): For an access discriminant initialized by X'Access
                  -- in an allocator, X's accessibility level must not be statically deeper
                  -- than that of the allocator's access type Expected_T.
                  if Node_Valid (Rec.C1)
                    and then Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Rec.C1).C2)
                    and then Get_Node (Get_Node (Rec.C1).C2).Constraint_Kind =
                      A_Discriminant_Constraint
                    and then not S.In_Generic_Body
                    and then not S.In_Inst_Body
                  then
                     declare
                        DC_List  : constant List_Slice := Get_Node (Get_Node (Rec.C1).C2).L1;
                        Acc_Lvl  : constant Natural := Accessibility_Level (Expected_T);
                     begin
                        for DI in 1 .. List_Length (DC_List) loop
                           declare
                              Assoc : constant Node_Id := List_Item (DC_List, DI);
                              Val   : Node_Id := Nil_Node_Id;
                           begin
                              if Node_Valid (Assoc) then
                                 Val := Get_Node (Assoc).C2;
                              end if;
                              if Node_Valid (Val)
                                and then Get_Node (Val).Elem_Kind = An_Expression
                                and then Get_Node (Val).Expr_Kind = An_Attribute_Reference
                                and then Get_Node (Val).Attr_Kind = An_Access_Attribute
                                and then Node_Valid (Get_Node (Val).C1)
                              then
                                 declare
                                    Obj_Lvl : constant Natural :=
                                      Expr_Accessibility_Level (S, Get_Node (Val).C1);
                                 begin
                                    if Obj_Lvl > Acc_Lvl then
                                       Sem_Error
                                         (S, Val,
                                          "accessibility check failed: access discriminant in allocator is more deeply nested than allocator access type (RM 3.10.2(14,28))");
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
                  -- RM 4.8(4): Uninitialized allocator subtype_indication cannot constrain an access type
                  if Node_Valid (Alloc_T) and then Is_Access (Alloc_T)
                    and then Node_Valid (Rec.C1)
                    and then Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Rec.C1).C2)
                  then
                     Sem_Error
                       (S, Expr,
                        "explicit constraint is not allowed on an access type in an allocator (RM 4.8(4))");
                  end if;
                  if Node_Valid (Alloc_T) and then Is_Incomplete (Alloc_T) then
                     Sem_Error
                       (S, Expr,
                        "cannot allocate object of an uncompleted incomplete type (RM 3.10.1(6))");
                  end if;
                  if Node_Valid (Alloc_T) and then Is_Abstract_Type (Alloc_T) then
                     Sem_Error (S, Expr, "cannot allocate object of an abstract type");
                  end if;
                  if Node_Valid (Alloc_T) and then Is_Indefinite (Alloc_T)
                    and then not (Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication
                                  and then Node_Valid (Get_Node (Rec.C1).C2))
                  then
                     Sem_Error (S, Expr, "uninitialized allocator requires a definite subtype");
                  end if;
                  if Node_Valid (Alloc_T) and then not In_Non_Freezing_Context (S, Expr) then
                     Freeze_Type (S, Alloc_T, Expr);
                  end if;
               else
                  Alloc_T := Resolve_Expr (S, Rec.C1, Nil_Node_Id);
                  if Node_Valid (Alloc_T) and then Is_Incomplete (Alloc_T) then
                     Sem_Error
                       (S, Expr,
                        "cannot allocate object of an uncompleted incomplete type (RM 3.10.1(6))");
                  end if;
                  if Node_Valid (Alloc_T) and then Is_Abstract_Type (Alloc_T) then
                     Sem_Error (S, Expr, "cannot allocate object of an abstract type");
                  end if;
                  if Node_Valid (Alloc_T) and then Is_Limited_In_View (S, Alloc_T) then
                     Sem_Error
                       (S, Expr,
                        "initialized allocator is not allowed for a limited type (RM 4.8(5.1), 7.5(2))");
                  end if;
                  if Node_Valid (Alloc_T) and then not In_Non_Freezing_Context (S, Expr) then
                     Freeze_Type (S, Alloc_T, Expr);
                  end if;
               end if;

               if Node_Valid (Alloc_T) and then Node_Valid (Desig_T) then
                  if Is_Class_Wide (Desig_T) then
                     if not Is_Tagged (Alloc_T)
                       or else not Is_Ancestor_Of
                         (Specific_Type_Of (Desig_T), Specific_Type_Of (Alloc_T))
                     then
                        Sem_Error (S, Expr, "allocated type is not in designated class");
                     end if;
                  elsif Is_Synthetic_Anon_Access (S, Expected_T)
                    and then Is_Tagged (Desig_T)
                    and then Is_Class_Wide (Alloc_T)
                    and then Is_Ancestor_Of
                      (Specific_Type_Of (Desig_T), Specific_Type_Of (Alloc_T))
                  then
                     null; -- DR 8652/0010, RM 3.9.2(9): new T'Class'(...) for controlling access T
                  elsif not Types_Match (S, Alloc_T, Desig_T) then
                     Sem_Error (S, Expr, "allocated type does not match access designated type");
                  end if;
               end if;
            end;

            Res_T := Expected_T;
            Rec.Sem_Type := Res_T;
            Set_Node (Expr, Rec);

         when IK_Aggregate =>
            if not Node_Valid (Expected_T) then
               Sem_Error (S, Expr, "aggregate requires a composite type from context");
               return Nil_Node_Id;
            end if;
            if Is_Limited_In_View (S, Expected_T) then
               Sem_Error (S, Expr, "aggregate is not allowed for a limited type (RM 4.3(3))");
               return Expected_T;
            end if;

            if Is_Record (Expected_T) then
               Resolve_Record_Or_Extension_Aggregate (S, Expr, Expected_T);
            elsif Is_Array (Expected_T) then
               Resolve_Array_Aggregate_Dim (S, Expr, Expected_T, 1);
            else
               Sem_Error (S, Expr, "aggregate type must be a record or array type");
            end if;
            Res_T := Expected_T;
      end case;

      -- Attempt RM 4.9 static evaluation & cache if static
      -- (skipped inside unevaluated short-circuit RHS per RM 4.9(34))
      if In_Unevaluated_Short_Circuit = 0 then
         declare
            SV : constant Static_Val := Eval_Static (S, Expr);
         begin
            -- RM 4.2(10), 4.9(35): Check static string expression bounds against
            -- the index subtype (or applicable constrained subtype).
            -- RM 12.3(11): Skip rechecking legality inside generic instance bodies.
            declare
               In_Inst_Body : Boolean := False;
            begin
               if Get_Node (Expr).Is_Part_Of_Instance then
                  for Sc_Idx in reverse 1 .. Natural (Scope_Vecs.Length (S.Scopes)) loop
                     declare
                        Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, Sc_Idx);
                     begin
                        if (Sc.Kind = SK_Package_Body or else Sc.Kind = SK_Subprogram)
                          and then Node_Valid (Sc.Owner_Node)
                          and then Get_Node (Sc.Owner_Node).Is_Part_Of_Instance
                        then
                           In_Inst_Body := True;
                           exit;
                        end if;
                     end;
                  end loop;
               end if;
               if SV.Kind = SV_String
                 and then Node_Valid (Expected_T)
                 and then Is_String_Type (S, Expected_T)
                 and then Array_Dimensions (Expected_T) = 1
                 and then not S.In_Generic_Decl
                 and then not S.In_Generic_Body
                 and then not In_Inst_Body
               then
                  declare
                     Idx_T : constant Node_Id := Array_Index_Type (Expected_T, 1);
                     Len   : constant Big_Int := From_I64 (Integer_64 (Length (SV.Str_Val)));
                  begin
                     if Node_Valid (Idx_T)
                       and then Get_Node (Full_Type_Decl (Idx_T)).Decl_Kind /= A_Formal_Type_Declaration
                       and then (not Node_Valid (Root_Type_Decl (Idx_T))
                                 or else Get_Node (Root_Type_Decl (Idx_T)).Decl_Kind /= A_Formal_Type_Declaration)
                     then
                        declare
                           Has_Lo, Has_Hi : Boolean := False;
                           Lo_V, Hi_V     : Static_Val;
                           Has_Base_Lo    : Boolean := False;
                           Base_Lo_V      : Static_Val;
                           Exp_R          : constant Node_Rec := Get_Node (Expected_T);
                           Is_Null_Sub    : Boolean := False;

                           procedure Get_Type_Bounds
                             (T      : Node_Id;
                              H_Lo   : out Boolean;
                              V_Lo   : out Static_Val;
                              H_Hi   : out Boolean;
                              V_Hi   : out Static_Val)
                           is
                           begin
                              H_Lo := False;
                              H_Hi := False;
                              if not Node_Valid (T) then
                                 return;
                              end if;
                              if not Has_Sem (T) or else not Get_Sem (S, T).Has_Static_Lo then
                                 Compute_Static_Bounds (S, T);
                              end if;
                              if Has_Sem (T) then
                                 declare
                                    TI : constant Sem_Info_Rec := Get_Sem (S, T);
                                 begin
                                    H_Lo := TI.Has_Static_Lo;
                                    V_Lo := TI.Static_Lo;
                                    H_Hi := TI.Has_Static_Hi;
                                    V_Hi := TI.Static_Hi;
                                 end;
                              end if;
                           end Get_Type_Bounds;

                           procedure Read_Range_Node (DRng : Node_Id) is
                           begin
                              if Node_Valid (DRng) and then Has_Sem (DRng) then
                                 declare
                                    DI : constant Sem_Info_Rec := Get_Sem (S, DRng);
                                 begin
                                    if DI.Has_Static_Lo and then DI.Has_Static_Hi then
                                       if DI.Static_Lo.Kind = SV_Int
                                         and then DI.Static_Hi.Kind = SV_Int
                                       then
                                          Has_Lo := True;
                                          Has_Hi := True;
                                          Lo_V   := DI.Static_Lo;
                                          Hi_V   := DI.Static_Hi;
                                          if Lo_V.Int_Val > Hi_V.Int_Val then
                                             Is_Null_Sub := True;
                                          end if;
                                       elsif DI.Static_Lo.Kind = SV_Enum
                                         and then DI.Static_Hi.Kind = SV_Enum
                                       then
                                          Has_Lo := True;
                                          Has_Hi := True;
                                          Lo_V   := Make_SV_Int (From_I64 (DI.Static_Lo.Enum_Pos));
                                          Hi_V   := Make_SV_Int (From_I64 (DI.Static_Hi.Enum_Pos));
                                          if DI.Static_Lo.Enum_Pos > DI.Static_Hi.Enum_Pos then
                                             Is_Null_Sub := True;
                                          end if;
                                       end if;
                                    end if;
                                 end;
                              end if;
                           end Read_Range_Node;
                        begin
                           -- RM 4.2(10), 4.3.2(5), 4.9(35): Lower bound comes from the
                           -- applicable index constraint if any (NOT from an assignment
                           -- target/slice, which has no applicable index constraint),
                           -- otherwise from the index subtype of the array type.
                           -- Upper bound is checked against the index subtype (or its
                           -- base range if null), NOT against a constrained subtype's
                           -- upper bound (length mismatch is a runtime Constraint_Error).
                           declare
                              Has_Explicit_Constr : Boolean := False;
                              Par_N               : constant Node_Id := Get_Node (Expr).Parent;
                              In_Assignment_RHS   : constant Boolean :=
                                Node_Valid (Par_N)
                                and then Get_Node (Par_N).Elem_Kind = A_Statement
                                and then Get_Node (Par_N).Stmt_Kind = An_Assignment_Statement
                                and then Get_Node (Par_N).C2 = Expr;
                              Has_Idx_Lo, Has_Idx_Hi : Boolean := False;
                              Idx_Lo_V, Idx_Hi_V     : Static_Val;
                           begin
                              Get_Type_Bounds (Idx_T, Has_Idx_Lo, Idx_Lo_V, Has_Idx_Hi, Idx_Hi_V);
                              if Has_Idx_Lo and then Has_Idx_Hi
                                and then Idx_Lo_V.Kind = SV_Enum
                                and then Idx_Hi_V.Kind = SV_Enum
                              then
                                 Idx_Lo_V := Make_SV_Int (From_I64 (Idx_Lo_V.Enum_Pos));
                                 Idx_Hi_V := Make_SV_Int (From_I64 (Idx_Hi_V.Enum_Pos));
                              end if;

                              -- RM 4.2(9-10), 4.3.3(10-13): An assignment target that is a
                              -- slice or constrained array object/subtype DOES provide an
                              -- applicable index constraint for a string literal RHS!
                              if In_Assignment_RHS and then Node_Valid (Get_Node (Par_N).C1) then
                                 declare
                                    LHS  : constant Node_Id  := Get_Node (Par_N).C1;
                                    LHSR : constant Node_Rec := Get_Node (LHS);
                                 begin
                                    if LHSR.Elem_Kind = An_Expression
                                      and then LHSR.Expr_Kind = A_Slice
                                      and then Node_Valid (LHSR.C2)
                                    then
                                       Has_Explicit_Constr := True;
                                       Read_Range_Node (LHSR.C2);
                                    else
                                       declare
                                          LDecl : Node_Id := Nil_Node_Id;
                                       begin
                                          if Node_Valid (LHSR.Sem_Decl) then
                                             LDecl := LHSR.Sem_Decl;
                                          elsif Node_Valid (LHSR.Sem_Def) then
                                             LDecl := Decl_Of_Def_Name (LHSR.Sem_Def);
                                          end if;
                                          if Node_Valid (LDecl)
                                            and then Node_Valid (Get_Node (LDecl).C1)
                                          then
                                             declare
                                                LView : constant Node_Rec := Get_Node (Get_Node (LDecl).C1);
                                             begin
                                                if LView.Elem_Kind = A_Definition
                                                  and then LView.Def_Kind = A_Subtype_Indication
                                                  and then Node_Valid (LView.C2)
                                                  and then Get_Node (LView.C2).Constraint_Kind = An_Index_Constraint
                                                  and then List_Length (Get_Node (LView.C2).L1) = 1
                                                then
                                                   Has_Explicit_Constr := True;
                                                   Read_Range_Node (List_Item (Get_Node (LView.C2).L1, 1));
                                                elsif LView.Elem_Kind = A_Definition
                                                  and then LView.Def_Kind = A_Type_Definition
                                                  and then LView.Type_Kind = A_Constrained_Array_Definition
                                                  and then List_Length (LView.L1) = 1
                                                then
                                                   Has_Explicit_Constr := True;
                                                   Read_Range_Node (List_Item (LView.L1, 1));
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;

                              if not Has_Explicit_Constr then
                                 if Exp_R.Decl_Kind = A_Subtype_Declaration
                                   and then Node_Valid (Exp_R.C2)
                                   and then Node_Valid (Get_Node (Exp_R.C2).C2)
                                   and then Get_Node (Get_Node (Exp_R.C2).C2).Constraint_Kind = An_Index_Constraint
                                   and then List_Length (Get_Node (Get_Node (Exp_R.C2).C2).L1) = 1
                                 then
                                    Has_Explicit_Constr := True;
                                    Read_Range_Node (List_Item (Get_Node (Get_Node (Exp_R.C2).C2).L1, 1));
                                 else
                                    declare
                                       BT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Expected_T));
                                       AD : Node_Id := Nil_Node_Id;
                                    begin
                                       if Node_Valid (BT) then
                                          AD := Get_Node (BT).C2;
                                       end if;
                                       if Node_Valid (AD)
                                         and then Get_Node (AD).Elem_Kind = A_Definition
                                         and then Get_Node (AD).Def_Kind = A_Type_Definition
                                         and then Get_Node (AD).Type_Kind = A_Constrained_Array_Definition
                                         and then List_Length (Get_Node (AD).L1) = 1
                                       then
                                          Has_Explicit_Constr := True;
                                          Read_Range_Node (List_Item (Get_Node (AD).L1, 1));
                                       end if;
                                    end;
                                 end if;
                              end if;

                              if not Has_Explicit_Constr and then not (Has_Lo and then Has_Hi) then
                                 Has_Lo := Has_Idx_Lo;
                                 Has_Hi := Has_Idx_Hi;
                                 Lo_V   := Idx_Lo_V;
                                 Hi_V   := Idx_Hi_V;
                                 if Has_Lo and then Has_Hi
                                   and then Lo_V.Kind = SV_Int and then Hi_V.Kind = SV_Int
                                   and then Lo_V.Int_Val > Hi_V.Int_Val
                                 then
                                    Is_Null_Sub := True;
                                 end if;
                              end if;

                              declare
                                 Base_I : constant Node_Id := Base_Type_Decl (Idx_T);
                                 Ign_H  : Boolean := False;
                                 Ign_HV : Static_Val;
                              begin
                                 if Node_Valid (Base_I) then
                                    Get_Type_Bounds (Base_I, Has_Base_Lo, Base_Lo_V, Ign_H, Ign_HV);
                                    if Has_Base_Lo and then Base_Lo_V.Kind = SV_Enum then
                                       Base_Lo_V := Make_SV_Int (From_I64 (Base_Lo_V.Enum_Pos));
                                    end if;
                                 end if;
                              end;

                              if Has_Lo and then Lo_V.Kind = SV_Int then
                                 if Len = Zero then
                                    -- Null string literal / expression: upper bound is Lo - 1 unless
                                    -- constrained to a valid null subtype (RM 4.2(10), 4.9(35)).
                                    if not Is_Null_Sub
                                      and then Has_Base_Lo and then Base_Lo_V.Kind = SV_Int
                                      and then (Lo_V.Int_Val - One) < Base_Lo_V.Int_Val
                                    then
                                       Sem_Error
                                         (S, Expr,
                                          "null string upper bound is outside index base range (RM 4.2(10), 4.9(35))");
                                    end if;
                                 elsif Has_Idx_Hi and then Idx_Hi_V.Kind = SV_Int then
                                    -- Non-null static string: upper bound Lo + Len - 1 must belong
                                    -- to the index subtype of the array type (RM 4.2(10), 4.9(35)).
                                    if (Lo_V.Int_Val + Len - One) > Idx_Hi_V.Int_Val then
                                       Sem_Error
                                         (S, Expr,
                                          "static string expression exceeds index subtype range (RM 4.9(35))");
                                    end if;
                                 end if;
                              end if;
                           end;
                        end;
                     end if;
                  end;
               end if;
            end;
         end;
      end if;

      return Res_T;
   end Commit_Interp;

   -- =========================================================================
   -- Static Evaluation (RM 4.9)
   -- =========================================================================

   function Apply_Mod (V : Big_Int; M : Big_Int; Has_M : Boolean) return Big_Int is
   begin
      if Has_M then
         return V mod M;
      end if;
      return V;
   end Apply_Mod;

   -- RM 4.9(26): Generic formal types and types derived from them are non-static
   function Is_Formal_Or_Formal_Derived (T : Node_Id) return Boolean is
      FT : constant Node_Id := Full_Type_Decl (T);
      RT : constant Node_Id := Root_Type_Decl (T);
   begin
      if not Node_Valid (FT) then
         return True;
      end if;
      if Get_Node (FT).Decl_Kind = A_Formal_Type_Declaration then
         return True;
      end if;
      if Node_Valid (RT) and then Get_Node (RT).Decl_Kind = A_Formal_Type_Declaration then
         return True;
      end if;
      return False;
   end Is_Formal_Or_Formal_Derived;

   -- Walk subtype / derived-type chain collecting real type metadata, matching
   -- A95_CG_Expr.Attrs.Find_Real_Sem.
   function Find_Real_Sem_Info (S : Sem_Context; T : Node_Id) return Sem_Info_Rec is
      Cur    : Node_Id := T;
      Out_SI : Sem_Info_Rec;
      Has_D  : Boolean := False;
      Has_S  : Boolean := False;
      Has_Dg : Boolean := False;
      Has_Sc : Boolean := False;
      Has_Sz : Boolean := False;

      procedure Merge (N : Node_Id) is
      begin
         if Node_Valid (N) and then Has_Sem (N) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (S, N);
            begin
               if not Has_S and then SI.Has_Small then
                  Out_SI.Has_Small := True;
                  Out_SI.Small_Val := SI.Small_Val;
                  Has_S := True;
               end if;
               if not Has_D and then SI.Has_Delta then
                  Out_SI.Has_Delta := True;
                  Out_SI.Delta_Val := SI.Delta_Val;
                  Has_D := True;
               end if;
               if not Has_Dg and then SI.Digits_Val > 0 then
                  Out_SI.Digits_Val := SI.Digits_Val;
                  Has_Dg := True;
               end if;
               if not Has_Sc and then (SI.Is_Decimal or else SI.Scale_Val /= 0) then
                  Out_SI.Is_Decimal := SI.Is_Decimal;
                  Out_SI.Scale_Val  := SI.Scale_Val;
                  Has_Sc := True;
               end if;
               if not Has_Sz and then SI.Has_Size then
                  Out_SI.Has_Size  := True;
                  Out_SI.Size_Bits := SI.Size_Bits;
                  Has_Sz := True;
               end if;
            end;
         end if;
      end Merge;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         Merge (Cur);
         declare
            FT : constant Node_Id := Full_Type_Decl (Cur);
         begin
            if Node_Valid (FT) and then FT /= Cur then
               Merge (FT);
            end if;
            declare
               CR  : constant Node_Rec := Get_Node (Cur);
               FR  : Node_Rec := CR;
               Nxt : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (FT) then
                  FR := Get_Node (FT);
               end if;
               if CR.Elem_Kind = A_Declaration
                 and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.Sem_Type)
                 and then CR.Sem_Type /= Cur
               then
                  Nxt := CR.Sem_Type;
               elsif Node_Valid (FR.C2)
                 and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (FR.C2).C1)
               then
                  Nxt := Get_Node (Get_Node (FR.C2).C1).Sem_Type;
                  if not Node_Valid (Nxt) and then Node_Valid (Get_Node (Get_Node (FR.C2).C1).C1) then
                     Nxt := Get_Node (Get_Node (Get_Node (FR.C2).C1).C1).Sem_Type;
                  end if;
               elsif Node_Valid (FT) and then Base_Type_Decl (FT) /= Cur and then Base_Type_Decl (FT) /= FT then
                  Nxt := Base_Type_Decl (FT);
               end if;
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return Out_SI;
   end Find_Real_Sem_Info;

   -- Determine whether floating-point subtype Sub_T maps to IEEE-754 f32 (vs f64),
   -- matching A95_CG_State and A95_CG_Expr.Attrs 100%.
   function Is_Float_32 (S : Sem_Context; Sub_T : Node_Id) return Boolean is
      RT : constant Node_Id := Root_Type_Decl (Sub_T);
      SI : Sem_Info_Rec;
   begin
      if Node_Valid (RT) then
         if RT = S.Std.Float_Decl then
            return True;
         elsif RT = S.Std.Long_Float_Decl then
            return False;
         end if;
      end if;
      SI := Find_Real_Sem_Info (S, Sub_T);
      return (SI.Has_Size and then SI.Size_Bits = 32)
        or else (not SI.Has_Size and then SI.Digits_Val > 0 and then SI.Digits_Val <= 6);
   end Is_Float_32;

   -- RM 3.5.10(5): Smallest positive N such that (10 ** N) * Delta >= 1.0,
   -- matching A95_CG_Expr.Attrs.Attr_Fixed_Aft 100%.
   function Fixed_Aft_Static (S : Sem_Context; Sub_T : Node_Id) return Natural is
      SI    : Sem_Info_Rec;
      Ten   : constant Big_Int := From_I64 (10);
      Pow10 : Big_Int := Ten;
      N     : Natural := 1;
   begin
      if Base_Type_Decl (Sub_T) = S.Std.Duration_Decl then
         return 9;
      end if;
      SI := Find_Real_Sem_Info (S, Sub_T);
      if SI.Is_Decimal and then SI.Scale_Val > 0 then
         return Natural (SI.Scale_Val);
      elsif SI.Has_Delta and then SI.Delta_Val > Real_Zero then
         while N < 30 and then (From_Big_Int (Pow10) * SI.Delta_Val) < Real_One loop
            N     := N + 1;
            Pow10 := Pow10 * Ten;
         end loop;
         return N;
      end if;
      return 1;
   end Fixed_Aft_Static;

   -- RM 4.9(7-8): Static evaluation of Ada 95 real / machine / model attributes,
   -- matching A95_CG_Expr.Attrs 100% and skipping generic formal types.
   function Eval_Real_Static_Attr
     (S       : Sem_Context;
      Sub_T   : Node_Id;
      AK      : Attribute_Kinds;
      Is_Base : Boolean := False) return Static_Val
   is
      None_Val : constant Static_Val := Make_SV_None;
      Eff_T    : Node_Id := Sub_T;
      SI       : Sem_Info_Rec;
      Is_F32   : Boolean;
      M        : Natural;
      Emin     : Integer;
      Emax     : Natural;
   begin
      if Is_Base and then Node_Valid (Sub_T)
        and then Node_Valid (Full_Type_Decl (Root_Type_Decl (Sub_T)))
      then
         Eff_T := Full_Type_Decl (Root_Type_Decl (Sub_T));
      end if;
      if not Node_Valid (Sub_T) or else Is_Formal_Or_Formal_Derived (Sub_T) then
         return None_Val;
      end if;

      SI     := Find_Real_Sem_Info (S, Eff_T);
      Is_F32 := Is_Floating_Point (Eff_T) and then Is_Float_32 (S, Eff_T);
      if Is_F32 then
         M := 24;
      else
         M := 53;
      end if;
      if Is_F32 then
         Emin := -125;
      else
         Emin := -1021;
      end if;
      if Is_F32 then
         Emax := 128;
      else
         Emax := 1024;
      end if;

      case AK is
         when A_Machine_Radix_Attribute =>
            if Is_Real (Eff_T) then
               return Make_SV_Int (2);
            end if;

         when A_Machine_Mantissa_Attribute | A_Model_Mantissa_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Int (Integer_64 (M));
            end if;

         when A_Machine_Emin_Attribute | A_Model_Emin_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Int (Integer_64 (Emin));
            end if;

         when A_Machine_Emax_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Int (Integer_64 (Emax));
            end if;

         when A_Model_Epsilon_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Real (Make_Real (One, From_I64 (2) ** (M - 1)));
            end if;

         when A_Model_Small_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Real (Make_Real (One, From_I64 (2) ** Natural (1 - Emin)));
            end if;

         when A_Safe_First_Attribute | A_Safe_Last_Attribute =>
            if Is_Floating_Point (Eff_T) then
               declare
                  Safe_Max : constant Univ_Real :=
                    From_Big_Int (((From_I64 (2) ** M) - One) * (From_I64 (2) ** (Emax - M)));
               begin
                  if AK = A_Safe_Last_Attribute then
                     return Make_SV_Real (Safe_Max);
                  else
                     return Make_SV_Real (-Safe_Max);
                  end if;
               end;
            end if;

         when A_Digits_Attribute =>
            if SI.Digits_Val > 0 then
               return Make_SV_Int (Integer_64 (SI.Digits_Val));
            elsif Is_Floating_Point (Eff_T) then
               if Is_F32 then
                  return Make_SV_Int (Integer_64 (6));
               else
                  return Make_SV_Int (Integer_64 (15));
               end if;
            end if;

         when A_Delta_Attribute =>
            if Base_Type_Decl (Eff_T) = S.Std.Duration_Decl then
               return Make_SV_Real (Make_Real (One, From_I64 (1_000_000_000)));
            elsif SI.Has_Delta then
               return Make_SV_Real (SI.Delta_Val);
            end if;

         when A_Small_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Real (Make_Real (One, From_I64 (2) ** Natural (1 - Emin)));
            elsif Base_Type_Decl (Eff_T) = S.Std.Duration_Decl then
               return Make_SV_Real (Make_Real (One, From_I64 (1_000_000_000)));
            elsif SI.Has_Small then
               return Make_SV_Real (SI.Small_Val);
            elsif SI.Has_Delta then
               return Make_SV_Real (SI.Delta_Val);
            end if;

         when A_Scale_Attribute =>
            if SI.Is_Decimal then
               return Make_SV_Int (Integer_64 (SI.Scale_Val));
            end if;

         when An_Aft_Attribute =>
            if Is_Fixed_Point (Eff_T) then
               return Make_SV_Int (Integer_64 (Fixed_Aft_Static (S, Eff_T)));
            end if;

         when A_Fore_Attribute =>
            if Is_Fixed_Point (Eff_T)
              and then Is_Static_Subtype_In_View (S, Eff_T)
              and then Has_Sem (Eff_T)
            then
               declare
                  BI : constant Sem_Info_Rec := Get_Sem (S, Eff_T);
               begin
                  if BI.Has_Static_Lo and then BI.Has_Static_Hi
                    and then BI.Static_Lo.Kind = SV_Real
                    and then BI.Static_Hi.Kind = SV_Real
                  then
                     if BI.Static_Lo.Real_Val > BI.Static_Hi.Real_Val then
                        return Make_SV_Int (2);
                     else
                        declare
                           ALo : constant Univ_Real := abs BI.Static_Lo.Real_Val;
                           AHi : constant Univ_Real := abs BI.Static_Hi.Real_Val;
                           Mag : Univ_Real := AHi;
                           Ten : constant Univ_Real := From_Big_Int (From_I64 (10));
                           Thr : Univ_Real := Ten;
                           F   : Integer_64 := 2;
                        begin
                           if ALo >= AHi then
                              Mag := ALo;
                           end if;
                           while F < 30 and then Mag >= Thr loop
                              F   := F + 1;
                              Thr := Thr * Ten;
                           end loop;
                           return Make_SV_Int (F);
                        end;
                     end if;
                  end if;
               end;
            end if;

         when A_Machine_Overflows_Attribute =>
            if Is_Real (Eff_T) then
               return Make_SV_Enum (0);
            end if;

         when A_Machine_Rounds_Attribute =>
            if Is_Fixed_Point (Eff_T) then
               return Make_SV_Enum (0);
            elsif Is_Floating_Point (Eff_T) then
               return Make_SV_Enum (1);
            end if;

         when A_Denorm_Attribute | A_Signed_Zeros_Attribute =>
            if Is_Floating_Point (Eff_T) then
               return Make_SV_Enum (1);
            end if;

         when others =>
            null;
      end case;

      return None_Val;
   end Eval_Real_Static_Attr;

   -- RM 4.1.4(12): Static evaluation of Ada 83 IEEE-754 / fixed-point implementation-defined
   -- real attributes ('Mantissa, 'Emax, 'Epsilon, 'Small, 'Large, 'Safe_Emax, 'Safe_Large,
   -- 'Safe_Small), consistent with codegen parameters.
   function Eval_Obsolescent_Real_Attr
     (S        : Sem_Context;
      Sub_T    : Node_Id;
      Attr_Low : String) return Static_Val
   is
      None_Val : constant Static_Val := Make_SV_None;
      BT       : Node_Id;
      FT       : Node_Id;
   begin
      if not Node_Valid (Sub_T) or else Is_Formal_Or_Formal_Derived (Sub_T) then
         return None_Val;
      end if;
      BT := Base_Type_Decl (Sub_T);
      FT := Full_Type_Decl (Sub_T);

      if Is_Floating_Point (Sub_T) then
         declare
            Is_F32 : constant Boolean := Is_Float_32 (S, Sub_T);
            M      : Natural := 53;
            Emax   : Natural := 1024;
            S_Exp  : Natural := 1022;
         begin
            if Is_F32 then
               M     := 24;
               Emax  := 128;
               S_Exp := 126;
            end if;
            if Attr_Low = "mantissa" then
               return Make_SV_Int (Integer_64 (M));
            elsif Attr_Low = "emax" or else Attr_Low = "safe_emax" then
               return Make_SV_Int (Integer_64 (Emax));
            elsif Attr_Low = "epsilon" then
               return Make_SV_Real (Make_Real (One, From_I64 (2) ** (M - 1)));
            elsif Attr_Low = "small" or else Attr_Low = "safe_small" then
               return Make_SV_Real (Make_Real (One, From_I64 (2) ** S_Exp));
            elsif Attr_Low = "large" or else Attr_Low = "safe_large" then
               return Make_SV_Real
                 (From_Big_Int
                    (((From_I64 (2) ** M) - One) * (From_I64 (2) ** (Emax - M))));
            end if;
         end;

      elsif Is_Fixed_Point (Sub_T) then
         declare
            Sub_Info     : Sem_Info_Rec;
            FT_Info      : Sem_Info_Rec;
            Has_Base_Sm  : Boolean := False;
            Base_Small_V : Univ_Real := Real_Zero;
            Has_Sub_Sm   : Boolean := False;
            Sub_Small_V  : Univ_Real := Real_Zero;
         begin
            if Has_Sem (Sub_T) then
               Sub_Info := Get_Sem (S, Sub_T);
            end if;
            if Has_Sem (FT) then
               FT_Info := Get_Sem (S, FT);
            end if;
            Has_Base_Sm := FT_Info.Has_Small or else FT_Info.Has_Delta;
            if FT_Info.Has_Small then
               Base_Small_V := FT_Info.Small_Val;
            elsif FT_Info.Has_Delta then
               Base_Small_V := FT_Info.Delta_Val;
            end if;
            Has_Sub_Sm :=
              Sub_Info.Has_Small or else Sub_Info.Has_Delta or else Has_Base_Sm;
            if Sub_Info.Has_Small then
               Sub_Small_V := Sub_Info.Small_Val;
            elsif Sub_Info.Has_Delta then
               Sub_Small_V := Sub_Info.Delta_Val;
            else
               Sub_Small_V := Base_Small_V;
            end if;
            if Attr_Low = "small" and then Has_Sub_Sm then
               return Make_SV_Real (Sub_Small_V);
            elsif Attr_Low = "safe_small" and then Has_Base_Sm then
               return Make_SV_Real (Base_Small_V);
            elsif Attr_Low = "safe_large" and then Has_Base_Sm then
               declare
                  Sz     : Integer_64 := Default_Type_Size_Bits (S, BT);
                  Safe_M : Natural;
               begin
                  if Sz <= 0 or else Sz > 64 then
                     Sz := 64;
                  end if;
                  Safe_M := Natural (Sz - 1);
                  return Make_SV_Real
                    (From_Big_Int ((From_I64 (2) ** Safe_M) - One) * Base_Small_V);
               end;
            elsif (Attr_Low = "mantissa" or else Attr_Low = "large")
              and then Has_Sub_Sm and then Sub_Small_V > Real_Zero
            then
               if not Sub_Info.Has_Static_Lo or else not Sub_Info.Has_Static_Hi then
                  Compute_Static_Bounds (S, Sub_T);
                  if Has_Sem (Sub_T) then
                     Sub_Info := Get_Sem (S, Sub_T);
                  end if;
               end if;
               declare
                  B_Info : Sem_Info_Rec := FT_Info;
               begin
                  if Sub_Info.Has_Static_Lo and then Sub_Info.Has_Static_Hi then
                     B_Info := Sub_Info;
                  end if;
                  if B_Info.Has_Static_Lo and then B_Info.Has_Static_Hi
                    and then B_Info.Static_Lo.Kind = SV_Real
                    and then B_Info.Static_Hi.Kind = SV_Real
                  then
                     declare
                        Abs_Lo : constant Univ_Real := abs B_Info.Static_Lo.Real_Val;
                        Abs_Hi : constant Univ_Real := abs B_Info.Static_Hi.Real_Val;
                        Max_B  : Univ_Real := Abs_Hi;
                        M      : Natural := 63;
                        Large  : Univ_Real := Real_Zero;
                     begin
                        if Abs_Lo >= Abs_Hi then
                           Max_B := Abs_Lo;
                        end if;
                        for K in 1 .. 63 loop
                           Large := From_Big_Int ((From_I64 (2) ** K) - One) * Sub_Small_V;
                           if Large >= Max_B then
                              M := K;
                              exit;
                           end if;
                        end loop;
                        if Attr_Low = "mantissa" then
                           return Make_SV_Int (Integer_64 (M));
                        else
                           return Make_SV_Real (Large);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      return None_Val;
   end Eval_Obsolescent_Real_Attr;

   -- Fetch static [Lo .. Hi] bounds for dimension D of an array subtype or object prefix.
   -- Shared by Eval_Static_Inner ('First/'Last/'Length) and Resolve_Range ('Range).
   procedure Fetch_Array_Dim_Bounds
     (S        : Sem_Context;
      Prefix_N : Node_Id;
      Arr_Sub  : Node_Id;
      D        : Positive;
      Depth    : Natural;
      Has_Lo   : out Boolean;
      Lo_Val   : out Static_Val;
      Has_Hi   : out Boolean;
      Hi_Val   : out Static_Val)
   is
      None_Val : constant Static_Val := Make_SV_None;

      procedure Read_From_Range_Node (RN : Node_Id) is
      begin
         if Node_Valid (RN) and then Has_Sem (RN) then
            declare
               RI : constant Sem_Info_Rec := Get_Sem (S, RN);
            begin
               if RI.Has_Static_Lo then
                  Has_Lo := True;
                  Lo_Val := RI.Static_Lo;
               end if;
               if RI.Has_Static_Hi then
                  Has_Hi := True;
                  Hi_Val := RI.Static_Hi;
               end if;
            end;
         end if;
      end Read_From_Range_Node;

      Arr_T : Node_Id := Arr_Sub;
   begin
      Has_Lo := False;
      Has_Hi := False;
      Lo_Val := None_Val;
      Hi_Val := None_Val;

      -- Check if prefix is an object decl with explicit index constraint or static string
      if not Node_Valid (Arr_T) and then Node_Valid (Prefix_N) then
         declare
            PR   : constant Node_Rec := Get_Node (Prefix_N);
            Decl : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (PR.Sem_Decl) then
               Decl := PR.Sem_Decl;
            elsif Node_Valid (PR.Sem_Def) then
               Decl := Decl_Of_Def_Name (PR.Sem_Def);
            end if;
            -- RM 4.1.4(10): Prefix of an access-to-array object must be implicitly
            -- dereferenced at runtime (raising Constraint_Error if null); never fold!
            if Node_Valid (PR.Sem_Type) and then Is_Access_To_Object (PR.Sem_Type) then
               return;
            end if;

            if Node_Valid (Decl) then
               declare
                  DR : constant Node_Rec := Get_Node (Decl);
               begin
                  if Node_Valid (DR.C1) then
                     declare
                        View : constant Node_Rec := Get_Node (DR.C1);
                     begin
                        if View.Elem_Kind = A_Definition
                          and then View.Def_Kind = A_Subtype_Indication
                          and then Node_Valid (View.C2)
                          and then Get_Node (View.C2).Constraint_Kind = An_Index_Constraint
                          and then D <= List_Length (Get_Node (View.C2).L1)
                        then
                           Read_From_Range_Node (List_Item (Get_Node (View.C2).L1, D));
                           return;
                        elsif View.Elem_Kind = A_Definition
                          and then View.Def_Kind = A_Type_Definition
                          and then View.Type_Kind = A_Constrained_Array_Definition
                          and then D <= List_Length (View.L1)
                        then
                           Read_From_Range_Node (List_Item (View.L1, D));
                           return;
                        end if;
                     end;
                  end if;

                  -- Static string constant: Lo = 1, Hi = Length
                  if D = 1 and then DR.Decl_Kind = A_Constant_Declaration
                    and then Node_Valid (DR.C2)
                  then
                     declare
                        SV : constant Static_Val :=
                          Eval_Static_Inner (S, DR.C2, Depth + 1);
                     begin
                        if SV.Kind = SV_String then
                           Has_Lo := True;
                           Has_Hi := True;
                           Lo_Val := Make_SV_Int (1);
                           Hi_Val := Make_SV_Int (Integer_64 (Length (SV.Str_Val)));
                           return;
                        end if;
                     end;
                  end if;
               end;
            end if;
            Arr_T := PR.Sem_Type;
         end;
      end if;

      if Is_Access_To_Object (Arr_T) then
         Arr_T := Designated_Type (Arr_T);
      end if;
      if not Node_Valid (Arr_T) or else not Is_Array (Arr_T) then
         return;
      end if;

      -- Walk subtype / derived-type chain to find the nearest index constraint
      -- or constrained array definition (never falling back to index base bounds
      -- when a dynamic index constraint is present!).
      declare
         Cur : Node_Id := Arr_T;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Elem_Kind = A_Declaration
                 and then CR.Decl_Kind = A_Subtype_Declaration
               then
                  if Node_Valid (CR.C2) then
                     declare
                        SI : constant Node_Rec := Get_Node (CR.C2);
                     begin
                        if SI.Def_Kind = A_Subtype_Indication
                          and then Node_Valid (SI.C2)
                          and then Get_Node (SI.C2).Constraint_Kind = An_Index_Constraint
                          and then D <= List_Length (Get_Node (SI.C2).L1)
                        then
                           Read_From_Range_Node (List_Item (Get_Node (SI.C2).L1, D));
                           return;
                        end if;
                     end;
                  end if;
                  declare
                     Nxt : Node_Id := CR.Sem_Type;
                  begin
                     if (not Node_Valid (Nxt) or else Nxt = Cur) and then Node_Valid (CR.C2) then
                        Nxt := Get_Node (CR.C2).Sem_Type;
                     end if;
                     exit when not Node_Valid (Nxt) or else Nxt = Cur;
                     Cur := Nxt;
                  end;
               else
                  declare
                     FT : constant Node_Id := Full_Type_Decl (Cur);
                  begin
                     exit when not Node_Valid (FT) or else not Node_Valid (Get_Node (FT).C2);
                     declare
                        TD : constant Node_Rec := Get_Node (Get_Node (FT).C2);
                     begin
                        if TD.Elem_Kind = A_Definition
                          and then TD.Def_Kind = A_Type_Definition
                          and then TD.Type_Kind = A_Constrained_Array_Definition
                          and then D <= List_Length (TD.L1)
                        then
                           Read_From_Range_Node (List_Item (TD.L1, D));
                           return;
                        elsif TD.Elem_Kind = A_Definition
                          and then TD.Def_Kind = A_Type_Definition
                          and then TD.Type_Kind = A_Derived_Type_Definition
                        then
                           if Node_Valid (TD.C1)
                             and then Get_Node (TD.C1).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (TD.C1).C2)
                             and then Get_Node (Get_Node (TD.C1).C2).Constraint_Kind = An_Index_Constraint
                             and then D <= List_Length (Get_Node (Get_Node (TD.C1).C2).L1)
                           then
                              Read_From_Range_Node
                                (List_Item (Get_Node (Get_Node (TD.C1).C2).L1, D));
                              return;
                           end if;
                           declare
                              Par : Node_Id := TD.Sem_Type;
                           begin
                              if (not Node_Valid (Par) or else Par = Cur or else Par = FT)
                                and then Node_Valid (TD.C1)
                              then
                                 Par := Get_Node (TD.C1).Sem_Type;
                              end if;
                              exit when not Node_Valid (Par) or else Par = Cur or else Par = FT;
                              Cur := Par;
                           end;
                        else
                           exit;
                        end if;
                     end;
                  end;
               end if;
            end;
         end loop;
      end;
   end Fetch_Array_Dim_Bounds;

   -- Compute the unconstrained base range [Lo_Out .. Hi_Out] of a signed integer type
   -- matching A95_CG_State.Choose_Signed_Scalar / Emit_Unconstrained_Base_Bounds 100%.
   procedure Signed_Int_Base_Bounds
     (S      : Sem_Context;
      Sub_T  : Node_Id;
      Lo_Out : out Big_Int;
      Hi_Out : out Big_Int)
   is
      RT      : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Sub_T));
      Check_T : Node_Id := RT;
      Sz      : Integer_64 := 0;
      Has_B   : Boolean := False;
      R_Lo    : Integer_64 := -2_147_483_648;
      R_Hi    : Integer_64 :=  2_147_483_647;
      Bits    : Natural := 32;
      Is_Uns  : Boolean := False;
   begin
      if not Node_Valid (Check_T) then
         Check_T := Full_Type_Decl (Sub_T);
      end if;
      if Node_Valid (Check_T) then
         if not Has_Sem (Check_T) or else not Get_Sem (S, Check_T).Has_Static_Lo then
            Compute_Static_Bounds (S, Check_T);
         end if;
         if Has_Sem (Check_T) then
            declare
               CI : constant Sem_Info_Rec := Get_Sem (S, Check_T);
            begin
               if CI.Has_Size and then CI.Size_Bits > 0 then
                  Sz := CI.Size_Bits;
               end if;
               if CI.Has_Static_Lo and then CI.Has_Static_Hi
                 and then CI.Static_Lo.Kind = SV_Int and then CI.Static_Hi.Kind = SV_Int
                 and then Fits_I64 (CI.Static_Lo.Int_Val) and then Fits_I64 (CI.Static_Hi.Int_Val)
               then
                  R_Lo  := To_I64 (CI.Static_Lo.Int_Val);
                  R_Hi  := To_I64 (CI.Static_Hi.Int_Val);
                  Has_B := True;
               end if;
            end;
         end if;
      end if;

      if Check_T = S.Std.Short_Short_Int then
         Bits := 8;
      elsif Check_T = S.Std.Short_Int then
         Bits := 16;
      elsif Check_T = S.Std.Integer_Decl then
         Bits := 32;
      elsif Check_T = S.Std.Long_Int or else Check_T = S.Std.Long_Long_Int then
         Bits := 64;
      elsif Sz > 0 then
         if Sz <= 8 then
            Bits := 8;
            if Has_B and then R_Lo >= 0 and then R_Hi > 127 then
               Is_Uns := True;
            end if;
         elsif Sz <= 16 then
            Bits := 16;
            if Has_B and then R_Lo >= 0 and then R_Hi > 32767 then
               Is_Uns := True;
            end if;
         elsif Sz <= 32 then
            Bits := 32;
            if Has_B and then R_Lo >= 0 and then R_Hi > 2_147_483_647 then
               Is_Uns := True;
            end if;
         else
            Bits := 64;
         end if;
      elsif Has_B then
         if R_Lo >= -128 and then R_Hi <= 127 then
            Bits := 8;
         elsif R_Lo >= -32768 and then R_Hi <= 32767 then
            Bits := 16;
         elsif R_Lo >= -2_147_483_648 and then R_Hi <= 2_147_483_647 then
            Bits := 32;
         else
            Bits := 64;
         end if;
      else
         Bits := 32;
      end if;

      if Is_Uns then
         Lo_Out := Zero;
         Hi_Out := (From_I64 (2) ** Bits) - One;
      else
         case Bits is
            when 8  =>
               Lo_Out := From_I64 (-128);
               Hi_Out := From_I64 (127);
            when 16 =>
               Lo_Out := From_I64 (-32_768);
               Hi_Out := From_I64 (32_767);
            when 32 =>
               Lo_Out := From_I64 (-2_147_483_648);
               Hi_Out := From_I64 (2_147_483_647);
            when others =>
               Lo_Out := From_I64 (Integer_64'First);
               Hi_Out := From_I64 (Integer_64'Last);
         end case;
      end if;
   end Signed_Int_Base_Bounds;

   -- RM 4.9(3-12): Lightweight, side-effect-free structural check that Expr has
   -- the form of a static expression (used on the unevaluated RHS of a
   -- short-circuit operation so division-by-zero is not triggered while non-static
   -- entities like variables or user functions are still rejected as non-static).
   function Is_Static_Expr_Form
     (S     : Sem_Context;
      Expr  : Node_Id;
      Depth : Natural := 0) return Boolean
   is
   begin
      if not Node_Valid (Expr) or else Depth > 64 then
         return False;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind /= An_Expression then
            return False;
         end if;

         case R.Expr_Kind is
            when An_Integer_Literal | A_Real_Literal
               | A_Character_Literal | A_String_Literal
               | An_Enumeration_Literal
            =>
               return True;

            when An_Identifier | A_Selected_Component =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if not Node_Valid (Decl) then
                     return False;
                  end if;
                  declare
                     DR : constant Node_Rec := Get_Node (Decl);
                  begin
                     case DR.Decl_Kind is
                        when An_Enumeration_Literal_Specification
                           | An_Integer_Number_Declaration
                           | A_Real_Number_Declaration
                        =>
                           return True;

                        when A_Constant_Declaration =>
                           return (Is_Scalar (R.Sem_Type) or else Is_String_Type (S, R.Sem_Type))
                             and then Has_Static_Constant_Subtype (S, Decl)
                             and then Node_Valid (DR.C2)
                             and then Is_Static_Expr_Form (S, DR.C2, Depth + 1);

                        when A_Deferred_Constant_Declaration =>
                           if not Is_Opaque_Private_In_View (S, DR.Sem_Type)
                             and then Node_Valid (DR.Sem_Body)
                           then
                              declare
                                 FR : constant Node_Rec := Get_Node (DR.Sem_Body);
                              begin
                                 return (Is_Scalar (R.Sem_Type)
                                         or else Is_String_Type (S, R.Sem_Type))
                                   and then Has_Static_Constant_Subtype (S, DR.Sem_Body)
                                   and then Node_Valid (FR.C2)
                                   and then Is_Static_Expr_Form (S, FR.C2, Depth + 1);
                              end;
                           end if;
                           return False;

                        when others =>
                           return False;
                     end case;
                  end;
               end;

            when A_Parenthesized_Expression =>
               return Is_Static_Expr_Form (S, R.C1, Depth + 1);

            when A_Qualified_Expression =>
               return ((Is_Scalar (R.Sem_Type)
                        and then Is_Static_Subtype_In_View (S, R.Sem_Type))
                       or else Is_Static_String_Subtype (S, R.Sem_Type))
                 and then Is_Static_Expr_Form (S, R.C2, Depth + 1);

            when A_Type_Conversion =>
               return Is_Scalar (R.Sem_Type)
                 and then Is_Static_Subtype_In_View (S, R.Sem_Type)
                 and then Is_Static_Expr_Form (S, R.C2, Depth + 1);

            when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit =>
               return Is_Static_Expr_Form (S, R.C1, Depth + 1)
                 and then Is_Static_Expr_Form (S, R.C2, Depth + 1);

            when An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test =>
               return Is_Static_Expr_Form (S, R.C1, Depth + 1)
                 and then Node_Valid (R.C2)
                 and then Has_Sem (R.C2)
                 and then Get_Sem (S, R.C2).Has_Static_Lo
                 and then Get_Sem (S, R.C2).Has_Static_Hi;

            when An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test =>
               declare
                  T : constant Node_Id := Mark_To_Type_Direct (S, R.C2);
               begin
                  return Is_Static_Expr_Form (S, R.C1, Depth + 1)
                    and then Node_Valid (T)
                    and then Is_Scalar (T)
                    and then Is_Static_Subtype_In_View (S, T);
               end;

            when An_Attribute_Reference =>
               if Has_Sem (Expr) and then Get_Sem (S, Expr).Has_Static_Val then
                  return True;
               end if;
               declare
                  AK    : constant Attribute_Kinds := R.Attr_Kind;
                  Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
               begin
                  case AK is
                     when A_First_Attribute | A_Last_Attribute | A_Length_Attribute =>
                        if Node_Valid (Sub_T) and then Is_Scalar (Sub_T) then
                           if Node_Valid (R.C1)
                             and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
                             and then Get_Node (R.C1).Attr_Kind = A_Base_Attribute
                           then
                              return not Is_Formal_Or_Formal_Derived (Sub_T);
                           end if;
                           return Is_Static_Subtype_In_View (S, Sub_T);
                        elsif Node_Valid (Sub_T) and then Is_Array (Sub_T) then
                           return not Is_Unconstrained (Sub_T);
                        end if;
                        return False;

                     when A_Width_Attribute | A_Wide_Width_Attribute =>
                        return Node_Valid (Sub_T) and then Is_Discrete (Sub_T)
                          and then Is_Static_Subtype_In_View (S, Sub_T);

                     when A_Modulus_Attribute | A_Digits_Attribute | A_Delta_Attribute
                        | A_Small_Attribute | A_Scale_Attribute | An_Aft_Attribute
                        | A_Fore_Attribute
                        | A_Machine_Radix_Attribute | A_Machine_Mantissa_Attribute
                        | A_Machine_Emin_Attribute | A_Machine_Emax_Attribute
                        | A_Model_Mantissa_Attribute | A_Model_Emin_Attribute
                        | A_Model_Epsilon_Attribute | A_Model_Small_Attribute
                        | A_Safe_First_Attribute | A_Safe_Last_Attribute
                        | A_Machine_Overflows_Attribute | A_Machine_Rounds_Attribute
                        | A_Denorm_Attribute | A_Signed_Zeros_Attribute
                     =>
                        if not Node_Valid (Sub_T) then
                           return False;
                        end if;
                        if AK = A_Fore_Attribute then
                           return Is_Static_Subtype_In_View (S, Sub_T);
                        end if;
                        return not Is_Formal_Or_Formal_Derived (Sub_T);

                     when others =>
                        return False;
                  end case;
               end;

            when A_Function_Call =>
               if not Node_Valid (R.C1) then
                  return False;
               end if;
               declare
                  PR : constant Node_Rec := Get_Node (R.C1);
               begin
                  if PR.Expr_Kind = An_Attribute_Reference then
                     declare
                        Sub_T  : constant Node_Id := Try_Lookup_Subtype_Mark (S, PR.C1);
                        Is_Mod : constant Boolean :=
                          PR.Attr_Kind = A_Modulus_Attribute
                          or else (PR.Attr_Kind = An_Unknown_Attribute
                                   and then Node_Valid (PR.C2)
                                   and then To_Lower (Name_Text (Get_Node (PR.C2).Name)) = "mod");
                     begin
                        if not Node_Valid (Sub_T)
                          or else not Is_Static_Subtype_In_View (S, Sub_T)
                          or else (not Is_Mod
                                   and then (PR.Attr_Kind /= A_Pos_Attribute and then PR.Attr_Kind /= A_Val_Attribute and then PR.Attr_Kind /= A_Succ_Attribute and then PR.Attr_Kind /= A_Pred_Attribute and then PR.Attr_Kind /= A_Min_Attribute and then PR.Attr_Kind /= A_Max_Attribute and then PR.Attr_Kind /= A_Floor_Attribute and then PR.Attr_Kind /= A_Ceiling_Attribute and then PR.Attr_Kind /= A_Rounding_Attribute and then PR.Attr_Kind /= A_Truncation_Attribute and then PR.Attr_Kind /= An_Unbiased_Rounding_Attribute and then PR.Attr_Kind /= A_Machine_Attribute and then PR.Attr_Kind /= A_Model_Attribute and then PR.Attr_Kind /= A_Remainder_Attribute and then PR.Attr_Kind /= An_Adjacent_Attribute and then PR.Attr_Kind /= A_Copy_Sign_Attribute and then PR.Attr_Kind /= A_Leading_Part_Attribute and then PR.Attr_Kind /= A_Scaling_Attribute and then PR.Attr_Kind /= A_Compose_Attribute and then PR.Attr_Kind /= An_Exponent_Attribute and then PR.Attr_Kind /= A_Fraction_Attribute))
                        then
                           return False;
                        end if;
                     end;
                  elsif not (R.Is_Predefined
                             or else (PR.Expr_Kind = An_Operator_Symbol
                                      and then (not Node_Valid (R.Sem_Decl)
                                                or else Get_Node (R.Sem_Decl).Is_Predefined)))
                  then
                     return False;
                  else
                     if not Node_Valid (R.Sem_Type)
                       or else Is_Formal_Or_Formal_Derived (R.Sem_Type)
                       or else not (Is_Scalar (R.Sem_Type)
                                    or else Is_String_Type (S, R.Sem_Type)
                                    or else Is_Universal_Int (S, R.Sem_Type)
                                    or else Is_Universal_Real (S, R.Sem_Type)
                                    or else Is_Universal_Fixed (S, R.Sem_Type))
                     then
                        return False;
                     end if;
                  end if;

                  for I in 1 .. List_Length (R.L1) loop
                     if not Is_Static_Expr_Form (S, Get_Node (List_Item (R.L1, I)).C2, Depth + 1) then
                        return False;
                     end if;
                  end loop;
                  return True;
               end;

            when others =>
               return False;
         end case;
      end;
   end Is_Static_Expr_Form;

   function Eval_Static_Inner
     (S     : Sem_Context;
      Expr  : Node_Id;
      Depth : Natural) return A95_Univ.Static_Val
   is
      None_Val : constant Static_Val := Make_SV_None;
      Val      : Static_Val := None_Val;
   begin
      if not Node_Valid (Expr) or else Depth > 64 then
         return None_Val;
      end if;

      -- Fast path: return cached static value
      if Has_Sem (Expr) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Expr);
         begin
            if Info.Has_Static_Val then
               return Info.Static_Val;
            end if;
         end;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Expr);
      begin
         if R.Elem_Kind /= An_Expression then
            return None_Val;
         end if;

         case R.Expr_Kind is
            when An_Integer_Literal =>
               declare
                  V  : Big_Int;
                  Ok : Boolean;
               begin
                  Parse_Ada_Int (Name_Text (R.Name), V, Ok);
                  if Ok then
                     Val := Make_SV_Int (V);
                  end if;
               end;

            when A_Real_Literal =>
               declare
                  V  : Univ_Real;
                  Ok : Boolean;
               begin
                  Parse_Ada_Real (Name_Text (R.Name), V, Ok);
                  if Ok then
                     Val := Make_SV_Real (V);
                  end if;
               end;

            when A_String_Literal =>
               Val := Make_SV_String (Unescape_String_Literal (Name_Text (R.Name)));

            when A_Character_Literal =>
               if Node_Valid (R.Sem_Decl)
                 and then Get_Node (R.Sem_Decl).Decl_Kind = An_Enumeration_Literal_Specification
               then
                  Val := Make_SV_Enum (Enum_Lit_Position (S, R.Sem_Decl));
               else
                  Val := Make_SV_Enum (Char_Literal_Code (Name_Text (R.Name)));
               end if;

            when A_Null_Literal =>
               Val := Make_SV_Null;

            when An_Identifier | An_Enumeration_Literal | A_Selected_Component =>
               declare
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (R.Sem_Decl) then
                     Decl := R.Sem_Decl;
                  elsif Node_Valid (R.Sem_Def) then
                     Decl := Decl_Of_Def_Name (R.Sem_Def);
                  end if;
                  if Node_Valid (Decl) then
                     declare
                        DR : constant Node_Rec := Get_Node (Decl);
                     begin
                        case DR.Decl_Kind is
                           when An_Enumeration_Literal_Specification =>
                              Val := Make_SV_Enum (Enum_Lit_Position (S, Decl));

                           when An_Integer_Number_Declaration | A_Real_Number_Declaration =>
                              if Has_Sem (Decl) and then Get_Sem (S, Decl).Has_Static_Val then
                                 Val := Get_Sem (S, Decl).Static_Val;
                              elsif Node_Valid (DR.C2) then
                                 Val := Eval_Static_Inner (S, DR.C2, Depth + 1);
                              end if;

                           when A_Constant_Declaration =>
                              -- RM 4.9(5, 24), 12.4(9), AI-00505: A full constant declaration
                              -- (including an instantiated generic formal 'in' object, which
                              -- declares a stand-alone constant in the instance) is static when
                              -- its nominal subtype is static and its initializer is static.
                              if Has_Static_Constant_Subtype (S, Decl) then
                                 if Has_Sem (Decl) and then Get_Sem (S, Decl).Has_Static_Val then
                                    Val := Get_Sem (S, Decl).Static_Val;
                                 elsif Node_Valid (DR.C2)
                                   and then (Is_Scalar (R.Sem_Type)
                                             or else Is_String_Type (S, R.Sem_Type))
                                 then
                                    Val := Eval_Static_Inner (S, DR.C2, Depth + 1);
                                 end if;
                                 -- RM 4.9(38): A static constant of a fixed-point type holds a value
                                 -- quantized to an integral multiple of T'Small (matching codegen).
                                 if Val.Kind = SV_Real
                                   and then Node_Valid (R.Sem_Type)
                                   and then Is_Fixed_Point (R.Sem_Type)
                                   and then not Is_Universal_Real (S, R.Sem_Type)
                                   and then not Is_Formal_Or_Formal_Derived (R.Sem_Type)
                                 then
                                    declare
                                       FSI : constant Sem_Info_Rec :=
                                         Find_Real_Sem_Info (S, R.Sem_Type);
                                       Sm  : Univ_Real := Real_Zero;
                                    begin
                                       if Base_Type_Decl (R.Sem_Type) = S.Std.Duration_Decl then
                                          Sm := Make_Real (One, From_I64 (1_000_000_000));
                                       elsif FSI.Has_Small and then FSI.Small_Val > Real_Zero then
                                          Sm := FSI.Small_Val;
                                       elsif FSI.Has_Delta and then FSI.Delta_Val > Real_Zero then
                                          Sm := FSI.Delta_Val;
                                       end if;
                                       if Sm > Real_Zero then
                                          -- RM 4.9(38): S'Machine_Rounds is False for fixed-point -> truncate
                                          Val := Make_SV_Real
                                            (From_Big_Int (Trunc_To_Int (Val.Real_Val / Sm)) * Sm);
                                       end if;
                                    end;
                                 end if;
                              end if;

                           when A_Deferred_Constant_Declaration =>
                              -- RM 4.9(5), 7.4: A completed deferred constant whose full view
                              -- is visible and has a static subtype and static expression is static.
                              declare
                                 Full_C : Node_Id := DR.Sem_Body;
                              begin
                                 if Node_Valid (R.Sem_Def)
                                   and then Node_Valid (Get_Node (R.Sem_Def).Sem_Body)
                                 then
                                    Full_C := Get_Node (R.Sem_Def).Sem_Body;
                                 end if;
                                 if Node_Valid (Full_C)
                                   and then not Is_Opaque_Private_In_View (S, DR.Sem_Type)
                                   and then Has_Static_Constant_Subtype (S, Full_C)
                                 then
                                    if Has_Sem (Full_C)
                                      and then Get_Sem (S, Full_C).Has_Static_Val
                                    then
                                       Val := Get_Sem (S, Full_C).Static_Val;
                                    elsif Node_Valid (Get_Node (Full_C).C2)
                                      and then (Is_Scalar (Get_Node (Full_C).Sem_Type)
                                                or else Is_String_Type
                                                  (S, Get_Node (Full_C).Sem_Type))
                                    then
                                       Val := Eval_Static_Inner
                                         (S, Get_Node (Full_C).C2, Depth + 1);
                                    end if;
                                    if Val.Kind = SV_Real
                                      and then Node_Valid (Get_Node (Full_C).Sem_Type)
                                      and then Is_Fixed_Point (Get_Node (Full_C).Sem_Type)
                                      and then not Is_Universal_Real (S, Get_Node (Full_C).Sem_Type)
                                      and then not Is_Formal_Or_Formal_Derived (Get_Node (Full_C).Sem_Type)
                                    then
                                       declare
                                          FT_C : constant Node_Id := Get_Node (Full_C).Sem_Type;
                                          FSI  : constant Sem_Info_Rec := Find_Real_Sem_Info (S, FT_C);
                                          Sm   : Univ_Real := Real_Zero;
                                       begin
                                          if Base_Type_Decl (FT_C) = S.Std.Duration_Decl then
                                             Sm := Make_Real (One, From_I64 (1_000_000_000));
                                          elsif FSI.Has_Small and then FSI.Small_Val > Real_Zero then
                                             Sm := FSI.Small_Val;
                                          elsif FSI.Has_Delta and then FSI.Delta_Val > Real_Zero then
                                             Sm := FSI.Delta_Val;
                                          end if;
                                          if Sm > Real_Zero then
                                             -- RM 4.9(38): S'Machine_Rounds is False for fixed-point -> truncate
                                             Val := Make_SV_Real
                                               (From_Big_Int (Trunc_To_Int (Val.Real_Val / Sm)) * Sm);
                                          end if;
                                       end;
                                    end if;
                                 end if;
                              end;

                           when An_Object_Renaming_Declaration =>
                              -- RM 4.9(5): A renaming of a static constant is static
                              if Node_Valid (DR.C2)
                                and then (Is_Scalar (R.Sem_Type)
                                          or else Is_String_Type (S, R.Sem_Type))
                                and then Has_Static_Constant_Subtype (S, Decl)
                              then
                                 Val := Eval_Static_Inner (S, DR.C2, Depth + 1);
                              end if;

                           when others =>
                              null;
                        end case;
                     end;
                  end if;
               end;

            when A_Parenthesized_Expression =>
               Val := Eval_Static_Inner (S, R.C1, Depth + 1);

            when A_Qualified_Expression =>
               -- RM 4.9(11, 26): Qualified expression is static only if its subtype
               -- is a static scalar or static string subtype.
               if (Is_Scalar (R.Sem_Type)
                   and then Is_Static_Subtype_In_View (S, R.Sem_Type))
                 or else Is_Static_String_Subtype (S, R.Sem_Type)
               then
                  Val := Eval_Static_Inner (S, R.C2, Depth + 1);
               end if;

            when A_Type_Conversion =>
               -- RM 4.9(10, 26): Type conversion is static only if target subtype is static.
               declare
                  T : constant Node_Id := R.Sem_Type;
               begin
                  if Is_Scalar (T) and then Is_Static_Subtype_In_View (S, T) then
                     declare
                        Op_V : constant Static_Val := Eval_Static_Inner (S, R.C2, Depth + 1);
                     begin
                        if Op_V.Kind = SV_Int then
                           if Is_Integer (T) or else Is_Universal_Int (S, T) then
                              Val := Op_V;
                           elsif Is_Real (T) or else Is_Universal_Real (S, T) then
                              Val := Make_SV_Real (From_Big_Int (Op_V.Int_Val));
                           end if;
                        elsif Op_V.Kind = SV_Real then
                           if Is_Real (T) or else Is_Universal_Real (S, T) then
                              Val := Op_V;
                           elsif Is_Integer (T) or else Is_Universal_Int (S, T) then
                              Val := Make_SV_Int (Round_To_Int (Op_V.Real_Val));
                           end if;
                        elsif Op_V.Kind = SV_Enum and then Is_Enumeration (T) then
                           Val := Op_V;
                        end if;
                     end;
                  end if;
               end;

            when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit =>
               -- RM 4.9(12, 34): Both operands must be static expressions; evaluate left
               -- first and check right structurally when short-circuited without evaluating it.
               declare
                  LV : constant Static_Val := Eval_Static_Inner (S, R.C1, Depth + 1);
               begin
                  if LV.Kind = SV_Enum then
                     if R.Expr_Kind = An_And_Then_Short_Circuit and then LV.Enum_Pos = 0 then
                        if Is_Static_Expr_Form (S, R.C2) then
                           Val := Make_SV_Enum (0);
                        end if;
                     elsif R.Expr_Kind = An_Or_Else_Short_Circuit and then LV.Enum_Pos /= 0 then
                        if Is_Static_Expr_Form (S, R.C2) then
                           Val := Make_SV_Enum (1);
                        end if;
                     else
                        declare
                           RV : constant Static_Val := Eval_Static_Inner (S, R.C2, Depth + 1);
                        begin
                           if RV.Kind = SV_Enum then
                              if RV.Enum_Pos /= 0 then
                                 Val := Make_SV_Enum (1);
                              else
                                 Val := Make_SV_Enum (0);
                              end if;
                           end if;
                        end;
                     end if;
                  end if;
               end;

            when An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test
               | An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test
            =>
               declare
                  XV     : constant Static_Val := Eval_Static_Inner (S, R.C1, Depth + 1);
                  Is_Not : constant Boolean :=
                    (R.Expr_Kind = A_Not_In_Range_Membership_Test or else R.Expr_Kind = A_Not_In_Type_Membership_Test);
                  Info   : Sem_Info_Rec;
                  In_R   : Boolean;
               begin
                  if (R.Expr_Kind = An_In_Range_Membership_Test or else R.Expr_Kind = A_Not_In_Range_Membership_Test) then
                     Info := Get_Sem (S, R.C2);
                  else
                     declare
                        T : constant Node_Id := Mark_To_Type_Direct (S, R.C2);
                     begin
                        if Node_Valid (T) and then Is_Scalar (T) then
                           if not Has_Sem (T) or else not Get_Sem (S, T).Has_Static_Lo then
                              Compute_Static_Bounds (S, T);
                           end if;
                           Info := Get_Sem (S, T);
                        end if;
                     end;
                  end if;

                  if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                     if XV.Kind = SV_Int and then Info.Static_Lo.Kind = SV_Int
                       and then Info.Static_Hi.Kind = SV_Int
                     then
                        In_R := XV.Int_Val >= Info.Static_Lo.Int_Val
                          and then XV.Int_Val <= Info.Static_Hi.Int_Val;
                        if Is_Not then
                           In_R := not In_R;
                        end if;
                        if In_R then
                           Val := Make_SV_Enum (1);
                        else
                           Val := Make_SV_Enum (0);
                        end if;
                     elsif XV.Kind = SV_Real and then Info.Static_Lo.Kind = SV_Real
                       and then Info.Static_Hi.Kind = SV_Real
                     then
                        In_R := XV.Real_Val >= Info.Static_Lo.Real_Val
                          and then XV.Real_Val <= Info.Static_Hi.Real_Val;
                        if Is_Not then
                           In_R := not In_R;
                        end if;
                        if In_R then
                           Val := Make_SV_Enum (1);
                        else
                           Val := Make_SV_Enum (0);
                        end if;
                     elsif XV.Kind = SV_Enum and then Info.Static_Lo.Kind = SV_Enum
                       and then Info.Static_Hi.Kind = SV_Enum
                     then
                        In_R := XV.Enum_Pos >= Info.Static_Lo.Enum_Pos
                          and then XV.Enum_Pos <= Info.Static_Hi.Enum_Pos;
                        if Is_Not then
                           In_R := not In_R;
                        end if;
                        if In_R then
                           Val := Make_SV_Enum (1);
                        else
                           Val := Make_SV_Enum (0);
                        end if;
                     end if;
                  end if;
               end;

            when An_Attribute_Reference =>
               declare
                  AK          : constant Attribute_Kinds := R.Attr_Kind;
                  Sub_T       : constant Node_Id := Try_Lookup_Subtype_Mark (S, R.C1);
                  Dim         : constant Positive := Static_Dim_From_Designator (S, R);
                  Is_Base_Pfx : constant Boolean :=
                    Node_Valid (R.C1)
                    and then Get_Node (R.C1).Elem_Kind = An_Expression
                    and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
                    and then Get_Node (R.C1).Attr_Kind = A_Base_Attribute;
               begin
                  case AK is
                     when A_First_Attribute | A_Last_Attribute =>
                        if Node_Valid (Sub_T) and then Is_Scalar (Sub_T) then
                           if Is_Base_Pfx then
                              -- RM 3.5: T'Base'First / T'Base'Last denote the bounds of
                              -- the unconstrained base type (matching codegen 100%).
                              if Is_Enumeration (Sub_T) then
                                 declare
                                    RT : constant Node_Id := Root_Type_Decl (Sub_T);
                                    BT : Node_Id := Sub_T;
                                 begin
                                    if Node_Valid (RT) then
                                       BT := RT;
                                    end if;
                                    if not Has_Sem (BT) or else not Get_Sem (S, BT).Has_Static_Lo then
                                       Compute_Static_Bounds (S, BT);
                                    end if;
                                    declare
                                       Info : constant Sem_Info_Rec := Get_Sem (S, BT);
                                    begin
                                       if AK = A_First_Attribute and then Info.Has_Static_Lo then
                                          Val := Info.Static_Lo;
                                       elsif AK = A_Last_Attribute and then Info.Has_Static_Hi then
                                          Val := Info.Static_Hi;
                                       end if;
                                    end;
                                 end;
                              elsif Is_Modular_Integer (Sub_T) then
                                 declare
                                    Has_M : Boolean := False;
                                    M     : Big_Int := Zero;
                                 begin
                                    Get_Modulus_If_Modular (S, Sub_T, Has_M, M);
                                    if Has_M and then M > Zero then
                                       if AK = A_First_Attribute then
                                          Val := Make_SV_Int (Zero);
                                       else
                                          Val := Make_SV_Int (M - One);
                                       end if;
                                    end if;
                                 end;
                              elsif Is_Signed_Integer (Sub_T) then
                                 declare
                                    BLo, BHi : Big_Int;
                                 begin
                                    Signed_Int_Base_Bounds (S, Sub_T, BLo, BHi);
                                    if AK = A_First_Attribute then
                                       Val := Make_SV_Int (BLo);
                                    else
                                       Val := Make_SV_Int (BHi);
                                    end if;
                                 end;
                              elsif Is_Floating_Point (Sub_T) then
                                 declare
                                    RT     : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Sub_T));
                                    Eff_FT : Node_Id := Sub_T;
                                    Max_F  : IEEE_Float_64 := 1.7976931348623157E+308;
                                    Max_R  : Univ_Real := Real_Zero;
                                 begin
                                    if Node_Valid (RT) then
                                       Eff_FT := RT;
                                    end if;
                                    if Is_Float_32 (S, Eff_FT) then
                                       Max_F := 3.4028234663852886E+38;
                                    end if;
                                    Max_R := From_F64 (Max_F);
                                    if AK = A_First_Attribute then
                                       Val := Make_SV_Real (-Max_R);
                                    else
                                       Val := Make_SV_Real (Max_R);
                                    end if;
                                 end;
                              elsif Is_Fixed_Point (Sub_T) then
                                 declare
                                    RT  : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Sub_T));
                                    ET  : Node_Id := Sub_T;
                                    FSI : Sem_Info_Rec;
                                    Sm  : Univ_Real := Real_Zero;
                                 begin
                                    if Node_Valid (RT) then
                                       ET := RT;
                                    end if;
                                    FSI := Find_Real_Sem_Info (S, ET);
                                    if Base_Type_Decl (ET) = S.Std.Duration_Decl then
                                       Sm := Make_Real (One, From_I64 (1_000_000_000));
                                    elsif FSI.Has_Small and then FSI.Small_Val > Real_Zero then
                                       Sm := FSI.Small_Val;
                                    elsif FSI.Has_Delta and then FSI.Delta_Val > Real_Zero then
                                       Sm := FSI.Delta_Val;
                                    end if;
                                    if Sm > Real_Zero then
                                       if AK = A_First_Attribute then
                                          Val := Make_SV_Real (From_Big_Int (From_I64 (Integer_64'First)) * Sm);
                                       else
                                          Val := Make_SV_Real (From_Big_Int (From_I64 (Integer_64'Last)) * Sm);
                                       end if;
                                    end if;
                                 end;
                              end if;
                           else
                              if not Has_Sem (Sub_T)
                                or else not Get_Sem (S, Sub_T).Has_Static_Lo
                              then
                                 Compute_Static_Bounds (S, Sub_T);
                              end if;
                              declare
                                 Info : constant Sem_Info_Rec := Get_Sem (S, Sub_T);
                              begin
                                 if AK = A_First_Attribute and then Info.Has_Static_Lo then
                                    Val := Info.Static_Lo;
                                 elsif AK = A_Last_Attribute and then Info.Has_Static_Hi then
                                    Val := Info.Static_Hi;
                                 end if;
                              end;
                           end if;
                        else
                           declare
                              H_Lo, H_Hi : Boolean;
                              Lo_V, Hi_V : Static_Val;
                           begin
                              Fetch_Array_Dim_Bounds
                                (S, R.C1, Sub_T, Dim, Depth, H_Lo, Lo_V, H_Hi, Hi_V);
                              if AK = A_First_Attribute and then H_Lo then
                                 Val := Lo_V;
                              elsif AK = A_Last_Attribute and then H_Hi then
                                 Val := Hi_V;
                              end if;
                           end;
                        end if;

                     when A_Length_Attribute =>
                        declare
                           H_Lo, H_Hi : Boolean;
                           Lo_V, Hi_V : Static_Val;
                        begin
                           Fetch_Array_Dim_Bounds
                             (S, R.C1, Sub_T, Dim, Depth, H_Lo, Lo_V, H_Hi, Hi_V);
                           if H_Lo and then H_Hi then
                              if Lo_V.Kind = SV_Int and then Hi_V.Kind = SV_Int then
                                 if Hi_V.Int_Val < Lo_V.Int_Val then
                                    Val := Make_SV_Int (Zero);
                                 else
                                    Val := Make_SV_Int ((Hi_V.Int_Val - Lo_V.Int_Val) + One);
                                 end if;
                              elsif Lo_V.Kind = SV_Enum and then Hi_V.Kind = SV_Enum then
                                 if Hi_V.Enum_Pos < Lo_V.Enum_Pos then
                                    Val := Make_SV_Int (Zero);
                                 else
                                    Val := Make_SV_Int (Hi_V.Enum_Pos - Lo_V.Enum_Pos + 1);
                                 end if;
                              end if;
                           end if;
                        end;

                     when A_Modulus_Attribute =>
                        if Node_Valid (Sub_T) then
                           declare
                              Has_M : Boolean := False;
                              M     : Big_Int := Zero;
                           begin
                              Get_Modulus_If_Modular (S, Sub_T, Has_M, M);
                              if Has_M then
                                 Val := Make_SV_Int (M);
                              end if;
                           end;
                        end if;

                     when A_Machine_Radix_Attribute
                        | A_Machine_Mantissa_Attribute
                        | A_Machine_Emin_Attribute
                        | A_Machine_Emax_Attribute
                        | A_Model_Mantissa_Attribute
                        | A_Model_Emin_Attribute
                        | A_Model_Epsilon_Attribute
                        | A_Model_Small_Attribute
                        | A_Safe_First_Attribute
                        | A_Safe_Last_Attribute
                        | A_Digits_Attribute
                        | A_Delta_Attribute
                        | A_Small_Attribute
                        | A_Scale_Attribute
                        | An_Aft_Attribute
                        | A_Fore_Attribute
                        | A_Machine_Overflows_Attribute
                        | A_Machine_Rounds_Attribute
                        | A_Denorm_Attribute
                        | A_Signed_Zeros_Attribute
                     =>
                        if Node_Valid (Sub_T) then
                           if AK = A_Fore_Attribute then
                              declare
                                 Fore_T : Node_Id := Sub_T;
                              begin
                                 if Is_Base_Pfx
                                   and then Node_Valid (Full_Type_Decl (Root_Type_Decl (Sub_T)))
                                 then
                                    Fore_T := Full_Type_Decl (Root_Type_Decl (Sub_T));
                                 end if;
                                 if not Has_Sem (Fore_T)
                                   or else not Get_Sem (S, Fore_T).Has_Static_Lo
                                 then
                                    Compute_Static_Bounds (S, Fore_T);
                                 end if;
                              end;
                           end if;
                           Val := Eval_Real_Static_Attr (S, Sub_T, AK, Is_Base => Is_Base_Pfx);
                        end if;

                     when A_Width_Attribute | A_Wide_Width_Attribute =>
                        -- RM 3.5(39), 4.9(7): S'Width is static for any static discrete subtype S
                        if Node_Valid (Sub_T) and then Is_Discrete (Sub_T)
                          and then Is_Static_Subtype_In_View (S, Sub_T)
                        then
                           if not Has_Sem (Sub_T) or else not Get_Sem (S, Sub_T).Has_Static_Lo then
                              Compute_Static_Bounds (S, Sub_T);
                           end if;
                           declare
                              Info : constant Sem_Info_Rec := Get_Sem (S, Sub_T);
                           begin
                              if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                                 if Info.Static_Lo.Kind = SV_Int
                                   and then Info.Static_Hi.Kind = SV_Int
                                 then
                                    if Info.Static_Hi.Int_Val < Info.Static_Lo.Int_Val then
                                       Val := Make_SV_Int (Zero);
                                    else
                                       declare
                                          function Int_Img_Len (V : Big_Int) return Integer_64 is
                                             Img : constant String := A95_Univ.Image (V);
                                          begin
                                             if Is_Neg (V) then
                                                return Integer_64 (Img'Length);
                                             else
                                                -- Leading space for non-negative integers
                                                return Integer_64 (Img'Length + 1);
                                             end if;
                                          end Int_Img_Len;
                                          L1 : constant Integer_64 :=
                                            Int_Img_Len (Info.Static_Lo.Int_Val);
                                          L2 : constant Integer_64 :=
                                            Int_Img_Len (Info.Static_Hi.Int_Val);
                                       begin
                                          if L1 >= L2 then
                                             Val := Make_SV_Int (L1);
                                          else
                                             Val := Make_SV_Int (L2);
                                          end if;
                                       end;
                                    end if;
                                 elsif Info.Static_Lo.Kind = SV_Enum
                                   and then Info.Static_Hi.Kind = SV_Enum
                                 then
                                    if Info.Static_Hi.Enum_Pos < Info.Static_Lo.Enum_Pos then
                                       Val := Make_SV_Int (Zero);
                                    else
                                       declare
                                          RT    : constant Node_Id := Root_Type_Decl (Sub_T);
                                          RTD   : Node_Id := Nil_Node_Id;
                                          Max_W : Integer_64 := 0;
                                       begin
                                          if Node_Valid (RT) then
                                             RTD := Get_Node (RT).C2;
                                          end if;
                                          if RT = S.Std.Character_Decl
                                            or else RT = S.Std.Wide_Char_Decl
                                          then
                                             -- Exact RM 3.5(39), A.1(35) image lengths matching
                                             -- A95_CG_Expr.Attrs & Ada95_RT_Core.Img_Char.
                                             declare
                                                Lo_P : constant Integer_64 := Info.Static_Lo.Enum_Pos;
                                                Hi_P : constant Integer_64 := Info.Static_Hi.Enum_Pos;
                                                function Char_Img_Width (P : Integer_64) return Integer_64 is
                                                begin
                                                   case P is
                                                      when 128 | 129 | 132 | 153 =>
                                                         return 12; -- RESERVED_128/129/132/153
                                                      when 8 .. 15 | 25 | 28 .. 31 | 141 | 149 | 156 | 158 =>
                                                         return 2; -- BS..SI, EM, FS..US, RI, MW, ST, PM
                                                      when others =>
                                                         return 3; -- 3-char control or graphic 'c'
                                                   end case;
                                                end Char_Img_Width;
                                             begin
                                                for P in Integer_64'Max (0, Lo_P) .. Integer_64'Min (255, Hi_P) loop
                                                   Max_W := Integer_64'Max (Max_W, Char_Img_Width (P));
                                                end loop;
                                                if Hi_P >= 256 and then Lo_P <= 65533 then
                                                   Max_W := Integer_64'Max (Max_W, 3);
                                                end if;
                                                if Hi_P >= 65534 then
                                                   Max_W := Integer_64'Max (Max_W, 4); -- FFFE, FFFF
                                                end if;
                                             end;
                                          elsif Node_Valid (RTD)
                                            and then Get_Node (RTD).Type_Kind =
                                              An_Enumeration_Type_Definition
                                          then
                                             declare
                                                Lits : constant List_Slice := Get_Node (RTD).L1;
                                                Lo_I : constant Integer_64 :=
                                                  Info.Static_Lo.Enum_Pos + 1;
                                                Hi_I : constant Integer_64 :=
                                                  Info.Static_Hi.Enum_Pos + 1;
                                             begin
                                                for I in 1 .. List_Length (Lits) loop
                                                   if Integer_64 (I) >= Lo_I
                                                     and then Integer_64 (I) <= Hi_I
                                                   then
                                                      declare
                                                         LN  : constant Node_Id :=
                                                           First_Def_Name (List_Item (Lits, I));
                                                         Len : Integer_64 := 0;
                                                      begin
                                                         if Node_Valid (LN) then
                                                            Len := Integer_64 (Name_Text (Get_Node (LN).Name)'Length);
                                                         end if;
                                                         if Len > Max_W then
                                                            Max_W := Len;
                                                         end if;
                                                      end;
                                                   end if;
                                                end loop;
                                             end;
                                          end if;
                                          if Max_W > 0 then
                                             Val := Make_SV_Int (Max_W);
                                          end if;
                                       end;
                                    end if;
                                 end if;
                              end if;
                           end;
                        end if;

                     when A_Size_Attribute =>
                        if Node_Valid (Sub_T)
                          and then not Is_Formal_Or_Formal_Derived (Sub_T)
                        then
                           if Is_Signed_Integer (Sub_T) then
                              declare
                                 RT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Sub_T));
                              begin
                                 if Node_Valid (RT)
                                   and then (not Has_Sem (RT) or else not Get_Sem (S, RT).Has_Static_Lo)
                                 then
                                    Compute_Static_Bounds (S, RT);
                                 end if;
                              end;
                           end if;
                           declare
                              Sz : constant Integer_64 := Default_Type_Size_Bits (S, Sub_T);
                           begin
                              if Sz > 0 then
                                 Val := Make_SV_Int (Sz);
                              end if;
                           end;
                        end if;

                     when An_Unknown_Attribute =>
                        if Node_Valid (Sub_T) and then Node_Valid (R.C2) then
                           Val := Eval_Obsolescent_Real_Attr
                             (S, Sub_T, To_Lower (Name_Text (Get_Node (R.C2).Name)));
                        end if;

                     when others =>
                        null;
                  end case;
               end;

            when A_Function_Call =>
               if not Node_Valid (R.C1) then
                  return None_Val;
               end if;

               declare
                  PR    : constant Node_Rec := Get_Node (R.C1);
                  Num_A : constant Natural  := List_Length (R.L1);
               begin
                  -- Static attribute function calls ('Pos, 'Val, 'Succ, 'Pred, 'Min, 'Max, 'Mod, ...)
                  if PR.Elem_Kind = An_Expression and then PR.Expr_Kind = An_Attribute_Reference then
                     declare
                        AK    : constant Attribute_Kinds := PR.Attr_Kind;
                        Sub_T : constant Node_Id := Try_Lookup_Subtype_Mark (S, PR.C1);
                        A1    : Static_Val := None_Val;
                        A2    : Static_Val := None_Val;
                        Has_M : Boolean := False;
                        M     : Big_Int := Zero;

                        procedure Report_Static_Base_Range_Err (Msg : String) is
                        begin
                           if In_Unevaluated_Short_Circuit = 0
                             and then not S.In_Inst_Body
                             and then Node_Valid (Sub_T)
                             and then Is_Static_Subtype_In_View (S, Sub_T)
                             and then not (Get_Node (Sub_T).Is_Part_Of_Instance
                                           and then Node_Valid (Get_Node (Sub_T).Sem_Inst_From)
                                           and then Get_Node (Get_Node (Sub_T).Sem_Inst_From).Decl_Kind =
                                             A_Formal_Type_Declaration)
                           then
                              Sem_Error (S, Expr, Msg);
                           end if;
                        end Report_Static_Base_Range_Err;
                     begin
                        if Num_A >= 1 then
                           A1 := Eval_Static_Inner (S, Get_Node (List_Item (R.L1, 1)).C2, Depth + 1);
                        end if;
                        if Num_A >= 2 then
                           A2 := Eval_Static_Inner (S, Get_Node (List_Item (R.L1, 2)).C2, Depth + 1);
                        end if;
                        if Node_Valid (Sub_T) then
                           Get_Modulus_If_Modular (S, Sub_T, Has_M, M);
                        end if;
                        if AK = A_Pos_Attribute then
                           if A1.Kind = SV_Enum then
                              Val := Make_SV_Int (From_I64 (A1.Enum_Pos));
                           elsif A1.Kind = SV_Int then
                              Val := A1;
                           end if;
                        elsif AK = A_Val_Attribute and then A1.Kind = SV_Int then
                           if Node_Valid (Sub_T) and then Is_Enumeration (Sub_T) then
                              if not Fits_I64 (A1.Int_Val) then
                                 Report_Static_Base_Range_Err
                                   ("static 'Val argument outside enumeration base range (RM 4.9(35))");
                              else
                                 declare
                                    Pos : constant Integer_64 := To_I64 (A1.Int_Val);
                                    RT  : constant Node_Id := Root_Type_Decl (Sub_T);
                                    BT  : Node_Id := Sub_T;
                                 begin
                                    if Node_Valid (RT) then
                                       BT := RT;
                                    end if;
                                    if not Has_Sem (BT) or else not Get_Sem (S, BT).Has_Static_Lo then
                                       Compute_Static_Bounds (S, BT);
                                    end if;
                                    declare
                                       BI : constant Sem_Info_Rec := Get_Sem (S, BT);
                                    begin
                                       if BI.Has_Static_Lo and then BI.Has_Static_Hi
                                         and then BI.Static_Lo.Kind = SV_Enum
                                         and then BI.Static_Hi.Kind = SV_Enum
                                       then
                                          if Pos >= BI.Static_Lo.Enum_Pos
                                            and then Pos <= BI.Static_Hi.Enum_Pos
                                          then
                                             Val := Make_SV_Enum (Pos);
                                          else
                                             Report_Static_Base_Range_Err
                                               ("static 'Val argument outside enumeration base range (RM 4.9(35))");
                                          end if;
                                       end if;
                                    end;
                                 end;
                              end if;
                           elsif Node_Valid (Sub_T) and then Has_M then
                              if A1.Int_Val >= Zero and then A1.Int_Val < M then
                                 Val := A1;
                              else
                                 Report_Static_Base_Range_Err
                                   ("static 'Val argument outside modular base range (RM 4.9(35))");
                              end if;
                           elsif Node_Valid (Sub_T) and then Is_Signed_Integer (Sub_T) then
                              declare
                                 BLo, BHi : Big_Int;
                              begin
                                 Signed_Int_Base_Bounds (S, Sub_T, BLo, BHi);
                                 if A1.Int_Val >= BLo and then A1.Int_Val <= BHi then
                                    Val := A1;
                                 else
                                    Report_Static_Base_Range_Err
                                      ("static 'Val argument outside integer base range (RM 4.9(35))");
                                 end if;
                              end;
                           end if;
                        elsif (AK = A_Succ_Attribute or else AK = A_Pred_Attribute) then
                           declare
                              Step_I : Integer_64 := -1;
                              Step_B : Big_Int := -One;
                           begin
                              if AK = A_Succ_Attribute then
                                 Step_I := 1;
                                 Step_B := One;
                              end if;
                              if A1.Kind = SV_Int then
                                 if Has_M then
                                    Val := Make_SV_Int (Apply_Mod (A1.Int_Val + Step_B, M, True));
                                 elsif Node_Valid (Sub_T) and then Is_Signed_Integer (Sub_T) then
                                    declare
                                       BLo, BHi : Big_Int;
                                       NV       : constant Big_Int := A1.Int_Val + Step_B;
                                    begin
                                       Signed_Int_Base_Bounds (S, Sub_T, BLo, BHi);
                                       if NV >= BLo and then NV <= BHi then
                                          Val := Make_SV_Int (NV);
                                       else
                                          Report_Static_Base_Range_Err
                                            ("static 'Succ/'Pred result outside integer base range (RM 4.9(35))");
                                       end if;
                                    end;
                                 else
                                    Val := Make_SV_Int (A1.Int_Val + Step_B);
                                 end if;
                              elsif A1.Kind = SV_Enum and then Node_Valid (Sub_T) then
                                 declare
                                    NPos : constant Integer_64 := A1.Enum_Pos + Step_I;
                                    RT   : constant Node_Id := Root_Type_Decl (Sub_T);
                                    BT   : Node_Id := Sub_T;
                                 begin
                                    if Node_Valid (RT) then
                                       BT := RT;
                                    end if;
                                    if not Has_Sem (BT) or else not Get_Sem (S, BT).Has_Static_Lo then
                                       Compute_Static_Bounds (S, BT);
                                    end if;
                                    declare
                                       BI : constant Sem_Info_Rec := Get_Sem (S, BT);
                                    begin
                                       if BI.Has_Static_Lo and then BI.Has_Static_Hi
                                         and then BI.Static_Lo.Kind = SV_Enum
                                         and then BI.Static_Hi.Kind = SV_Enum
                                       then
                                          if NPos >= BI.Static_Lo.Enum_Pos
                                            and then NPos <= BI.Static_Hi.Enum_Pos
                                          then
                                             Val := Make_SV_Enum (NPos);
                                          else
                                             Report_Static_Base_Range_Err
                                               ("static 'Succ/'Pred result outside enumeration base range (RM 4.9(35))");
                                          end if;
                                       end if;
                                    end;
                                 end;
                              end if;
                           end;
                        elsif (AK = A_Min_Attribute or else AK = A_Max_Attribute) then
                           declare
                              Want_Min : constant Boolean := (AK = A_Min_Attribute);
                           begin
                              if A1.Kind = SV_Int and then A2.Kind = SV_Int then
                                 if (Want_Min and then A1.Int_Val <= A2.Int_Val)
                                   or else (not Want_Min and then A1.Int_Val >= A2.Int_Val)
                                 then
                                    Val := A1;
                                 else
                                    Val := A2;
                                 end if;
                              elsif A1.Kind = SV_Real and then A2.Kind = SV_Real then
                                 if (Want_Min and then A1.Real_Val <= A2.Real_Val)
                                   or else (not Want_Min and then A1.Real_Val >= A2.Real_Val)
                                 then
                                    Val := A1;
                                 else
                                    Val := A2;
                                 end if;
                              elsif A1.Kind = SV_Enum and then A2.Kind = SV_Enum then
                                 if (Want_Min and then A1.Enum_Pos <= A2.Enum_Pos)
                                   or else (not Want_Min and then A1.Enum_Pos >= A2.Enum_Pos)
                                 then
                                    Val := A1;
                                 else
                                    Val := A2;
                                 end if;
                              end if;
                           end;
                        elsif (AK = A_Modulus_Attribute
                               or else (Node_Valid (PR.C2)
                                        and then To_Lower (Name_Text (Get_Node (PR.C2).Name)) = "mod"))
                          and then A1.Kind = SV_Int and then Has_M
                        then
                           Val := Make_SV_Int (A1.Int_Val mod M);
                        elsif AK = A_Floor_Attribute and then A1.Kind = SV_Real then
                           Val := Make_SV_Real (From_Big_Int (Floor_To_Int (A1.Real_Val)));
                        elsif AK = A_Ceiling_Attribute and then A1.Kind = SV_Real then
                           Val := Make_SV_Real (From_Big_Int (Ceil_To_Int (A1.Real_Val)));
                        elsif AK = A_Truncation_Attribute and then A1.Kind = SV_Real then
                           Val := Make_SV_Real (From_Big_Int (Trunc_To_Int (A1.Real_Val)));
                        elsif AK = A_Rounding_Attribute and then A1.Kind = SV_Real then
                           Val := Make_SV_Real (From_Big_Int (Round_To_Int (A1.Real_Val)));
                        end if;
                     end;

                  -- Predefined static operators (RM 4.9(18)), including calls through
                  -- chains of function renamings whose ultimate target is a predefined op.
                  else
                     declare
                        Eff_Decl    : Node_Id := R.Sem_Decl;
                        Is_Predef   : Boolean :=
                          R.Is_Predefined
                          or else (not R.Is_Prefix_Call and then not Node_Valid (R.Sem_Decl));
                        Op_K        : Operator_Kinds := Op_Kind_From_Node (R.C1);
                        Hop         : Natural := 0;
                     begin
                        while not Is_Predef
                          and then Node_Valid (Eff_Decl)
                          and then Hop < 16
                        loop
                           declare
                              EDR : constant Node_Rec := Get_Node (Eff_Decl);
                           begin
                              if EDR.Is_Predefined then
                                 Is_Predef := True;
                                 Op_K      := Op_Kind_From_Node (First_Def_Name (Eff_Decl));
                                 exit;
                              elsif EDR.Decl_Kind = A_Function_Renaming_Declaration
                                and then Node_Valid (EDR.Sem_Extra)
                                and then EDR.Sem_Extra /= Eff_Decl
                              then
                                 Eff_Decl := EDR.Sem_Extra;
                                 Hop      := Hop + 1;
                              else
                                 exit;
                              end if;
                           end;
                        end loop;

                        if Is_Predef then
                           declare
                              Has_M : Boolean := False;
                              M     : Big_Int := Zero;
                           begin
                              Get_Modulus_If_Modular (S, R.Sem_Type, Has_M, M);
                        if Num_A = 1 then
                           declare
                              V1 : constant Static_Val :=
                                Eval_Static_Inner
                                  (S, Get_Node (List_Item (R.L1, 1)).C2, Depth + 1);
                           begin
                              case Op_K is
                                 when A_Plus_Operator | A_Unary_Plus_Operator =>
                                    Val := V1;
                                 when A_Minus_Operator | A_Unary_Minus_Operator =>
                                    if V1.Kind = SV_Int then
                                       Val := Make_SV_Int (Apply_Mod (-V1.Int_Val, M, Has_M));
                                    elsif V1.Kind = SV_Real then
                                       Val := Make_SV_Real (-V1.Real_Val);
                                    end if;
                                 when An_Abs_Operator =>
                                    if V1.Kind = SV_Int then
                                       Val := Make_SV_Int (abs V1.Int_Val);
                                    elsif V1.Kind = SV_Real then
                                       Val := Make_SV_Real (abs V1.Real_Val);
                                    end if;
                                 when A_Not_Operator =>
                                    if V1.Kind = SV_Enum then
                                       if V1.Enum_Pos = 0 then
                                          Val := Make_SV_Enum (1);
                                       else
                                          Val := Make_SV_Enum (0);
                                       end if;
                                    elsif V1.Kind = SV_Int and then Has_M then
                                       Val := Make_SV_Int ((M - One) - (V1.Int_Val mod M));
                                    end if;
                                 when others =>
                                    null;
                              end case;
                           end;

                        elsif Num_A = 2 then
                           declare
                              A1_E : constant Node_Id := Get_Node (List_Item (R.L1, 1)).C2;
                              A2_E : constant Node_Id := Get_Node (List_Item (R.L1, 2)).C2;
                              V1   : constant Static_Val :=
                                Eval_Static_Inner (S, A1_E, Depth + 1);
                              V2   : constant Static_Val :=
                                Eval_Static_Inner (S, A2_E, Depth + 1);

                              function Is_Std_Char_Array (T : Node_Id) return Boolean is
                                 Comp_T : Node_Id;
                              begin
                                 if not Node_Valid (T) or else not Is_Array (T) then
                                    return False;
                                 end if;
                                 Comp_T := Array_Component_Type (T);
                                 return Node_Valid (Comp_T)
                                   and then Root_Type_Decl (Base_Type_Decl (Comp_T)) =
                                     S.Std.Character_Decl;
                              end Is_Std_Char_Array;
                           begin
                              case Op_K is
                                 when A_Plus_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       Val := Make_SV_Int
                                         (Apply_Mod (V1.Int_Val + V2.Int_Val, M, Has_M));
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Real then
                                       Val := Make_SV_Real (V1.Real_Val + V2.Real_Val);
                                    end if;

                                 when A_Minus_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       Val := Make_SV_Int
                                         (Apply_Mod (V1.Int_Val - V2.Int_Val, M, Has_M));
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Real then
                                       Val := Make_SV_Real (V1.Real_Val - V2.Real_Val);
                                    end if;

                                 when A_Multiply_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       Val := Make_SV_Int
                                         (Apply_Mod (V1.Int_Val * V2.Int_Val, M, Has_M));
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Real then
                                       Val := Make_SV_Real (V1.Real_Val * V2.Real_Val);
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Int then
                                       Val := Make_SV_Real
                                         (V1.Real_Val * From_Big_Int (V2.Int_Val));
                                    elsif V1.Kind = SV_Int and then V2.Kind = SV_Real then
                                       Val := Make_SV_Real
                                         (From_Big_Int (V1.Int_Val) * V2.Real_Val);
                                    end if;

                                 when A_Divide_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       if Is_Zero (V2.Int_Val) then
                                          if In_Unevaluated_Short_Circuit = 0 then
                                             Sem_Error (S, Expr, "static division by zero");
                                          end if;
                                       else
                                          Val := Make_SV_Int
                                            (Apply_Mod (V1.Int_Val / V2.Int_Val, M, Has_M));
                                       end if;
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Real then
                                       if Is_Zero (V2.Real_Val) then
                                          if In_Unevaluated_Short_Circuit = 0 then
                                             Sem_Error (S, Expr, "static division by zero");
                                          end if;
                                       else
                                          Val := Make_SV_Real (V1.Real_Val / V2.Real_Val);
                                       end if;
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Int then
                                       if Is_Zero (V2.Int_Val) then
                                          if In_Unevaluated_Short_Circuit = 0 then
                                             Sem_Error (S, Expr, "static division by zero");
                                          end if;
                                       else
                                          Val := Make_SV_Real
                                            (V1.Real_Val / From_Big_Int (V2.Int_Val));
                                       end if;
                                    end if;

                                 when A_Rem_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       if Is_Zero (V2.Int_Val) then
                                          if In_Unevaluated_Short_Circuit = 0 then
                                             Sem_Error (S, Expr, "static rem by zero");
                                          end if;
                                       else
                                          Val := Make_SV_Int (V1.Int_Val rem V2.Int_Val);
                                       end if;
                                    end if;

                                 when A_Mod_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       if Is_Zero (V2.Int_Val) then
                                          if In_Unevaluated_Short_Circuit = 0 then
                                             Sem_Error (S, Expr, "static mod by zero");
                                          end if;
                                       else
                                          Val := Make_SV_Int (V1.Int_Val mod V2.Int_Val);
                                       end if;
                                    end if;

                                 when An_Exponentiate_Operator =>
                                    if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                       if Is_Neg (V2.Int_Val) then
                                          if In_Unevaluated_Short_Circuit = 0 then
                                             Sem_Error
                                               (S, Expr,
                                                "negative exponent in static integer exponentiation");
                                          end if;
                                       elsif V1.Int_Val = One then
                                          -- RM 4.5.6(11): 1 ** E = 1 for any E >= 0 (O(1))
                                          Val := Make_SV_Int (Apply_Mod (One, M, Has_M));
                                       elsif Is_Zero (V1.Int_Val) then
                                          -- 0 ** 0 = 1, 0 ** E = 0 for E > 0 (O(1))
                                          if Is_Zero (V2.Int_Val) then
                                             Val := Make_SV_Int (Apply_Mod (One, M, Has_M));
                                          else
                                             Val := Make_SV_Int (Zero);
                                          end if;
                                       elsif V1.Int_Val = -One then
                                          -- (-1) ** E = +1 (even) or -1 (odd) for any E >= 0 (O(1))
                                          if Is_Zero (V2.Int_Val rem From_I64 (2)) then
                                             Val := Make_SV_Int (Apply_Mod (One, M, Has_M));
                                          else
                                             Val := Make_SV_Int (Apply_Mod (-One, M, Has_M));
                                          end if;
                                       elsif Fits_I64 (V2.Int_Val) then
                                          declare
                                             Exp : constant Integer_64 := To_I64 (V2.Int_Val);
                                          begin
                                             if Exp <= 4096 then
                                                Val := Make_SV_Int
                                                  (Apply_Mod (V1.Int_Val ** Natural (Exp), M, Has_M));
                                             end if;
                                          end;
                                       end if;
                                    elsif V1.Kind = SV_Real and then V2.Kind = SV_Int then
                                       if Is_Zero (V1.Real_Val) then
                                          if Is_Neg (V2.Int_Val) then
                                             if In_Unevaluated_Short_Circuit = 0 then
                                                Sem_Error (S, Expr, "zero to negative power");
                                             end if;
                                          elsif Is_Zero (V2.Int_Val) then
                                             Val := Make_SV_Real (Real_One);
                                          else
                                             Val := Make_SV_Real (Real_Zero);
                                          end if;
                                       elsif V1.Real_Val = Real_One then
                                          Val := Make_SV_Real (Real_One);
                                       elsif V1.Real_Val = -Real_One then
                                          if Is_Zero (V2.Int_Val rem From_I64 (2)) then
                                             Val := Make_SV_Real (Real_One);
                                          else
                                             Val := Make_SV_Real (-Real_One);
                                          end if;
                                       elsif Fits_I64 (V2.Int_Val) then
                                          declare
                                             Exp : constant Integer_64 := To_I64 (V2.Int_Val);
                                          begin
                                             if abs Exp <= 4096 then
                                                Val := Make_SV_Real
                                                  (V1.Real_Val ** Integer (Exp));
                                             end if;
                                          end;
                                       end if;
                                    end if;

                                 when An_And_Operator | An_Or_Operator | An_Xor_Operator =>
                                    if V1.Kind = SV_Enum and then V2.Kind = SV_Enum then
                                       declare
                                          B1 : constant Boolean := V1.Enum_Pos /= 0;
                                          B2 : constant Boolean := V2.Enum_Pos /= 0;
                                          BR : Boolean;
                                       begin
                                          if Op_K = An_And_Operator then
                                             BR := B1 and B2;
                                          elsif Op_K = An_Or_Operator then
                                             BR := B1 or B2;
                                          else
                                             BR := B1 xor B2;
                                          end if;
                                          if BR then
                                             Val := Make_SV_Enum (1);
                                          else
                                             Val := Make_SV_Enum (0);
                                          end if;
                                       end;
                                    elsif V1.Kind = SV_Int and then V2.Kind = SV_Int
                                      and then Fits_U64 (V1.Int_Val) and then Fits_U64 (V2.Int_Val)
                                    then
                                       declare
                                          U1 : constant Unsigned_64 := To_U64 (V1.Int_Val);
                                          U2 : constant Unsigned_64 := To_U64 (V2.Int_Val);
                                          UR : Unsigned_64;
                                       begin
                                          if Op_K = An_And_Operator then
                                             UR := U1 and U2;
                                          elsif Op_K = An_Or_Operator then
                                             UR := U1 or U2;
                                          else
                                             UR := U1 xor U2;
                                          end if;
                                          Val := Make_SV_Int (Apply_Mod (From_U64 (UR), M, Has_M));
                                       end;
                                    end if;

                                 when An_Equal_Operator | A_Not_Equal_Operator
                                    | A_Less_Than_Operator | A_Less_Than_Or_Equal_Operator
                                    | A_Greater_Than_Operator | A_Greater_Than_Or_Equal_Operator
                                 =>
                                    declare
                                       Known : Boolean := False;
                                       Cmp   : Integer := 0;
                                       Res   : Boolean := False;
                                    begin
                                       if V1.Kind = SV_Int and then V2.Kind = SV_Int then
                                          Known := True;
                                          if V1.Int_Val < V2.Int_Val then
                                             Cmp := -1;
                                          elsif V1.Int_Val > V2.Int_Val then
                                             Cmp := 1;
                                          else
                                             Cmp := 0;
                                          end if;
                                       elsif V1.Kind = SV_Real and then V2.Kind = SV_Real then
                                          -- RM 4.9(38), 12.3(11): Static real comparisons are exact,
                                          -- except inside a generic instance where comparisons on a
                                          -- formal fixed-point type (e.g. T'Delta /= D) are dynamic in
                                          -- the template and must convert universal_real to T'Small at
                                          -- run time.
                                          declare
                                             Inst_Fix : constant Boolean :=
                                               (S.In_Inst_Body or else R.Is_Part_Of_Instance)
                                               and then ((Node_Valid (A1_E)
                                                          and then Node_Valid (Get_Node (A1_E).Sem_Type)
                                                          and then Is_Fixed_Point (Get_Node (A1_E).Sem_Type)
                                                          and then not Is_Universal_Real (S, Get_Node (A1_E).Sem_Type))
                                                         or else (Node_Valid (A2_E)
                                                                  and then Node_Valid (Get_Node (A2_E).Sem_Type)
                                                                  and then Is_Fixed_Point (Get_Node (A2_E).Sem_Type)
                                                                  and then not Is_Universal_Real (S, Get_Node (A2_E).Sem_Type)));
                                          begin
                                             if not Inst_Fix then
                                                Known := True;
                                                if V1.Real_Val < V2.Real_Val then
                                                   Cmp := -1;
                                                elsif V1.Real_Val > V2.Real_Val then
                                                   Cmp := 1;
                                                else
                                                   Cmp := 0;
                                                end if;
                                             end if;
                                          end;
                                       elsif V1.Kind = SV_Enum and then V2.Kind = SV_Enum then
                                          Known := True;
                                          if V1.Enum_Pos < V2.Enum_Pos then
                                             Cmp := -1;
                                          elsif V1.Enum_Pos > V2.Enum_Pos then
                                             Cmp := 1;
                                          else
                                             Cmp := 0;
                                          end if;
                                       elsif V1.Kind = SV_String and then V2.Kind = SV_String then
                                          declare
                                             Op_T : Node_Id := Nil_Node_Id;
                                             S1   : constant String := To_String (V1.Str_Val);
                                             S2   : constant String := To_String (V2.Str_Val);
                                          begin
                                             if Node_Valid (A1_E) then
                                                Op_T := Get_Node (A1_E).Sem_Type;
                                             end if;
                                             if not Node_Valid (Op_T) and then Node_Valid (A2_E) then
                                                Op_T := Get_Node (A2_E).Sem_Type;
                                             end if;
                                             -- RM 4.5.2(26): Raw-byte ordering is only valid for
                                             -- Standard.Character arrays (not custom char enums or Wide_String).
                                             if (Op_K = An_Equal_Operator or else Op_K = A_Not_Equal_Operator)
                                               or else Is_Std_Char_Array (Op_T)
                                             then
                                                Known := True;
                                                if S1 < S2 then
                                                   Cmp := -1;
                                                elsif S1 > S2 then
                                                   Cmp := 1;
                                                else
                                                   Cmp := 0;
                                                end if;
                                             end if;
                                          end;
                                       end if;
                                       if Known then
                                          case Op_K is
                                             when An_Equal_Operator =>
                                                Res := Cmp = 0;
                                             when A_Not_Equal_Operator =>
                                                Res := Cmp /= 0;
                                             when A_Less_Than_Operator =>
                                                Res := Cmp < 0;
                                             when A_Less_Than_Or_Equal_Operator =>
                                                Res := Cmp <= 0;
                                             when A_Greater_Than_Operator =>
                                                Res := Cmp > 0;
                                             when A_Greater_Than_Or_Equal_Operator =>
                                                Res := Cmp >= 0;
                                             when others =>
                                                Known := False;
                                          end case;
                                          if Known then
                                             if Res then
                                                Val := Make_SV_Enum (1);
                                             else
                                                Val := Make_SV_Enum (0);
                                             end if;
                                          end if;
                                       end if;
                                    end;

                                 when A_Concatenate_Operator =>
                                    -- RM 4.9(18): Raw-byte SV_String folding is only valid for
                                    -- Standard.Character arrays (not custom char enums or Wide_String).
                                    if Is_Std_Char_Array (R.Sem_Type) then
                                       declare
                                          S1, S2 : Unbounded_String;
                                          Ok_C   : Boolean := True;
                                       begin
                                          if V1.Kind = SV_String then
                                             S1 := V1.Str_Val;
                                          elsif V1.Kind = SV_Enum and then V1.Enum_Pos in 0 .. 255 then
                                             S1 := To_Unbounded_String
                                               ((1 => Character'Val (V1.Enum_Pos)));
                                          else
                                             Ok_C := False;
                                          end if;
                                          if V2.Kind = SV_String then
                                             S2 := V2.Str_Val;
                                          elsif V2.Kind = SV_Enum and then V2.Enum_Pos in 0 .. 255 then
                                             S2 := To_Unbounded_String
                                               ((1 => Character'Val (V2.Enum_Pos)));
                                          else
                                             Ok_C := False;
                                          end if;
                                          if Ok_C then
                                             Val := Make_SV_String (To_String (S1) & To_String (S2));
                                          end if;
                                       end;
                                    end if;

                                 when others =>
                                    null;
                              end case;
                           end;
                        end if;
                           end;
                        end if;
                     end;
                  end if;
               end;

            when others =>
               null;
         end case;
      end;

      -- Cache static result on Expr node
      if Val.Kind /= SV_None then
         declare
            Info : Sem_Info_Rec := Get_Sem (S, Expr);
            Rec  : Node_Rec;
         begin
            Info.Has_Static_Val := True;
            Info.Static_Val     := Val;
            Put_Sem (S, Expr, Info);
            Rec                := Get_Node (Expr);
            Rec.Is_Static_Expr := True;
            Set_Node (Expr, Rec);
         end;
      end if;

      return Val;
   end Eval_Static_Inner;

   function Eval_Static
     (S    : Sem_Context;
      Expr : Node_Id) return A95_Univ.Static_Val
   is
   begin
      return Eval_Static_Inner (S, Expr, 0);
   end Eval_Static;

   function Require_Static_Int
     (S    : Sem_Context;
      Expr : Node_Id;
      What : String) return A95_Univ.Big_Int
   is
      Raw        : Interp_Vecs.Vector;
      Ints       : Interp_Vecs.Vector;
      Final_I    : Interp_Vecs.Vector;
      Was_Active : Boolean;
      T          : Node_Id := Nil_Node_Id;
      V          : Static_Val;
   begin
      if not Node_Valid (Expr) then
         return Zero;
      end if;

      -- RM 3.5.4(5), 13.3(63): Expected type is any integer type.
      Begin_Interp_Memo (Was_Active);
      Collect_Interps (S, Expr, Raw);
      for It_103 in 1 .. Natural (Interp_Vecs.Length (Raw)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Raw, It_103);
         begin
            if Node_Valid (C.Result_Type)
              and then (Is_Integer (C.Result_Type) or else Is_Universal_Int (S, C.Result_Type))
            then
               Interp_Vecs.Append (Ints, C);
            end if;
         end;
      end loop;

      if not Interp_Vecs.Is_Empty (Ints) then
         Filter_And_Prefer_Interps (S, Expr, Ints, Nil_Node_Id, False, Final_I);
         End_Interp_Memo (Was_Active);
         if Natural (Interp_Vecs.Length (Final_I)) > 1 then
            Sem_Error (S, Expr, "ambiguous expression: multiple valid interpretations");
         end if;
         if not Interp_Vecs.Is_Empty (Final_I) then
            T := Commit_Interp (S, Expr, Interp_Vecs.First_Element (Final_I), Interp_Vecs.First_Element (Final_I).Result_Type);
         end if;
      else
         End_Interp_Memo (Was_Active);
         T := Resolve_Expr (S, Expr, Nil_Node_Id);
      end if;

      if Node_Valid (T) and then not Is_Integer (T) and then not Is_Universal_Int (S, T) then
         Sem_Error (S, Expr, What & " must have an integer type");
         return Zero;
      end if;
      V := Eval_Static (S, Expr);
      if V.Kind /= SV_Int then
         Sem_Error (S, Expr, What & " must be a static integer expression");
         return Zero;
      end if;
      return V.Int_Val;
   end Require_Static_Int;

   function Require_Static_Real
     (S    : Sem_Context;
      Expr : Node_Id;
      What : String) return A95_Univ.Univ_Real
   is
      Raw        : Interp_Vecs.Vector;
      Reals      : Interp_Vecs.Vector;
      Final_I    : Interp_Vecs.Vector;
      Was_Active : Boolean;
      T          : Node_Id := Nil_Node_Id;
      V          : Static_Val;
   begin
      if not Node_Valid (Expr) then
         return Real_Zero;
      end if;

      -- RM 3.5.7(4), 3.5.9(6): Expected type is any real type.
      Begin_Interp_Memo (Was_Active);
      Collect_Interps (S, Expr, Raw);
      for It_104 in 1 .. Natural (Interp_Vecs.Length (Raw)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Raw, It_104);
         begin
            if Node_Valid (C.Result_Type)
              and then (Is_Real (C.Result_Type) or else Is_Universal_Real (S, C.Result_Type))
            then
               Interp_Vecs.Append (Reals, C);
            end if;
         end;
      end loop;

      if not Interp_Vecs.Is_Empty (Reals) then
         Filter_And_Prefer_Interps (S, Expr, Reals, Nil_Node_Id, False, Final_I);
         End_Interp_Memo (Was_Active);
         if Natural (Interp_Vecs.Length (Final_I)) > 1 then
            Sem_Error (S, Expr, "ambiguous expression: multiple valid interpretations");
         end if;
         if not Interp_Vecs.Is_Empty (Final_I) then
            T := Commit_Interp (S, Expr, Interp_Vecs.First_Element (Final_I), Interp_Vecs.First_Element (Final_I).Result_Type);
         end if;
      else
         End_Interp_Memo (Was_Active);
         T := Resolve_Expr (S, Expr, Nil_Node_Id);
      end if;

      if Node_Valid (T) and then not Is_Real (T) and then not Is_Universal_Real (S, T) then
         Sem_Error (S, Expr, What & " must have a real type");
         return Real_Zero;
      end if;
      V := Eval_Static (S, Expr);
      if V.Kind /= SV_Real then
         Sem_Error (S, Expr, What & " must be a static real expression");
         return Real_Zero;
      end if;
      return V.Real_Val;
   end Require_Static_Real;

   -- =========================================================================
   -- Public Entry Points
   -- =========================================================================

   function Resolve_Expr
     (S          : Sem_Context;
      Expr       : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id;
      Any_Class  : Boolean := False) return Node_Id
   is
      Raw        : Interp_Vecs.Vector;
      Filtered   : Interp_Vecs.Vector;
      Was_Active : Boolean;
   begin
      if not Node_Valid (Expr) then
         return Nil_Node_Id;
      end if;

      -- Pass 1: Bottom-up candidate collection (memoized per top-level pass)
      Begin_Interp_Memo (Was_Active);
      Collect_Interps (S, Expr, Raw);

      -- Pass 2: Top-down filtering & RM 8.6 preference rules
      Filter_And_Prefer_Interps (S, Expr, Raw, Expected_T, Any_Class, Filtered);
      End_Interp_Memo (Was_Active);

      if Interp_Vecs.Is_Empty (Filtered) then
         declare
            R : constant Node_Rec := Get_Node (Expr);
         begin
            if Interp_Vecs.Is_Empty (Raw) then
               if R.Expr_Kind = An_Identifier and then R.Name /= Nil_Name_Id then
                  Sem_Error (S, Expr, "undeclared identifier '" & Name_Text (R.Name) & "'");
               elsif R.Expr_Kind = A_Selected_Component and then Node_Valid (R.C2) then
                  Sem_Error
                    (S, Expr,
                     "no visible entity or component named '"
                     & Name_Text (Get_Node (R.C2).Name) & "'");
               elsif R.Expr_Kind = An_Attribute_Reference
                 and then R.Attr_Kind = An_Unknown_Attribute
               then
                  declare
                     Attr_Img_U : Unbounded_String := To_Unbounded_String ("?");
                  begin
                     if Node_Valid (R.C2) then
                        Attr_Img_U := To_Unbounded_String (Name_Text (Get_Node (R.C2).Name));
                     end if;
                     Sem_Error (S, Expr, "unrecognized attribute '" & To_String (Attr_Img_U) & "'");
                  end;
               elsif R.Expr_Kind = A_Function_Call and then Node_Valid (R.C1) then
                  if Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
                    and then Get_Node (R.C1).Attr_Kind = An_Unknown_Attribute
                  then
                     declare
                        AR         : constant Node_Rec := Get_Node (R.C1);
                        Attr_Img_U : Unbounded_String := To_Unbounded_String ("?");
                     begin
                        if Node_Valid (AR.C2) then
                           Attr_Img_U := To_Unbounded_String (Name_Text (Get_Node (AR.C2).Name));
                        end if;
                        declare
                           Attr_Img : constant String := To_String (Attr_Img_U);
                        begin
                           if To_Lower (Attr_Img) /= "mod" then
                              Sem_Error (S, Expr, "unrecognized attribute '" & Attr_Img & "'");
                           else
                              Sem_Error (S, Expr, "no matching interpretation for call to 'Mod'");
                           end if;
                        end;
                     end;
                  else
                     declare
                        RN : constant Node_Id := Rightmost_Name (R.C1);
                     begin
                        if Node_Valid (RN) and then Get_Node (RN).Name /= Nil_Name_Id then
                           Sem_Error
                             (S, Expr,
                              "no matching interpretation for call to '"
                              & Name_Text (Get_Node (RN).Name) & "'");
                        else
                           Sem_Error (S, Expr, "no matching interpretation for call");
                        end if;
                     end;
                  end if;
               else
                  Sem_Error (S, Expr, "cannot resolve expression");
               end if;
            else
               Sem_Error (S, Expr, "type mismatch: expression does not match expected type");
            end if;
         end;
         return Expected_T;
      end if;

      if Natural (Interp_Vecs.Length (Filtered)) > 1 then
         Sem_Error (S, Expr, "ambiguous expression: multiple valid interpretations");
      end if;

      declare
         Commit_T : Node_Id := Expected_T;
      begin
         if Any_Class
           and then (Expected_T = S.Std.Root_Int_Decl
                     or else Expected_T = S.Std.Univ_Int_Decl)
         then
            Commit_T := Interp_Vecs.First_Element (Filtered).Result_Type;
         end if;
         return Commit_Interp (S, Expr, Interp_Vecs.First_Element (Filtered), Commit_T, Any_Class => Any_Class);
      end;
   end Resolve_Expr;

   procedure Resolve_Expr
     (S          : Sem_Context;
      Expr       : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id;
      Any_Class  : Boolean := False)
   is
      Dummy : constant Node_Id := Resolve_Expr (S, Expr, Expected_T, Any_Class);
      pragma Unreferenced (Dummy);
   begin
      null;
   end Resolve_Expr;

   procedure Resolve_Condition (S : Sem_Context; Cond : Node_Id) is
      Raw        : Interp_Vecs.Vector;
      Bools      : Interp_Vecs.Vector;
      Was_Active : Boolean;
   begin
      if not Node_Valid (Cond) then
         return;
      end if;

      Begin_Interp_Memo (Was_Active);
      Collect_Interps (S, Cond, Raw);
      for It_105 in 1 .. Natural (Interp_Vecs.Length (Raw)) loop
         declare
            C : constant Interp := Interp_Vecs.Element (Raw, It_105);
         begin
            if Node_Valid (C.Result_Type) and then Is_Boolean_Type (S, C.Result_Type) then
               Interp_Vecs.Append (Bools, C);
            end if;
         end;
      end loop;

      if Interp_Vecs.Is_Empty (Bools) then
         End_Interp_Memo (Was_Active);
         -- Fallback to Standard.Boolean for clear error reporting
         Resolve_Expr (S, Cond, S.Std.Boolean_Decl);
         return;
      end if;

      declare
         Final_I : Interp_Vecs.Vector;
      begin
         Filter_And_Prefer_Interps (S, Cond, Bools, Nil_Node_Id, False, Final_I);
         End_Interp_Memo (Was_Active);
         if Natural (Interp_Vecs.Length (Final_I)) > 1 then
            Sem_Error (S, Cond, "ambiguous boolean condition");
         end if;
         if not Interp_Vecs.Is_Empty (Final_I) then
            declare
               Dummy : constant Node_Id :=
                 Commit_Interp (S, Cond, Interp_Vecs.First_Element (Final_I), Interp_Vecs.First_Element (Final_I).Result_Type);
               pragma Unreferenced (Dummy);
            begin
               null;
            end;
         end if;
      end;
   end Resolve_Condition;

   function Resolve_Subtype_Mark (S : Sem_Context; Mark : Node_Id) return Node_Id is
      Res_T   : Node_Id;
      Err_N   : Node_Id;
      Err_K   : Subtype_Mark_Status;
      Need_CW : Boolean;
   begin
      Resolve_Subtype_Mark_Impl (S, Mark, True, Res_T, Err_N, Err_K, Need_CW);

      case Err_K is
         when SM_Ok =>
            null;
         when SM_Not_Type =>
            Sem_Error
              (S, Err_N,
               "'" & Name_Text (Get_Node (Err_N).Name) & "' does not denote a type or subtype");
         when SM_Bad_Prefix =>
            Sem_Error (S, Err_N, "invalid prefix in subtype mark");
         when SM_Bad_Selector =>
            Sem_Error
              (S, Err_N,
               "'" & Name_Text (Get_Node (Err_N).Name)
               & "' does not denote a type or subtype");
         when SM_Bad_Base_Attr =>
            Sem_Error (S, Err_N, "'Base requires a scalar subtype");
         when SM_Bad_Class_Attr =>
            Sem_Error (S, Err_N, "'Class requires a tagged subtype");
         when SM_Bad_Attr =>
            Sem_Error (S, Err_N, "invalid attribute in subtype mark");
         when SM_Expected_Mark =>
            Sem_Error (S, Err_N, "expected subtype mark");
      end case;

      if Need_CW and then Node_Valid (Res_T) then
         declare
            CW : constant Node_Id := Make_Class_Wide_Type (S, Res_T);
            R  : Node_Rec := Get_Node (Mark);
         begin
            R.Sem_Type      := CW;
            R.Is_Class_Wide := True;
            Set_Node (Mark, R);
            return CW;
         end;
      end if;

      return Res_T;
   end Resolve_Subtype_Mark;

   procedure Resolve_Subtype_Mark (S : Sem_Context; Mark : Node_Id) is
      Dummy : constant Node_Id := Resolve_Subtype_Mark (S, Mark);
      pragma Unreferenced (Dummy);
   begin
      null;
   end Resolve_Subtype_Mark;

   -- RM 3.6.1(5), 3.7.1(5), 3.10(14): Check whether an access subtype's designated
   -- subtype is already constrained (via a constrained designated subtype, an inline
   -- constraint on the access type definition, or a prior constraint on the access subtype).
   function Access_Designated_Already_Constrained (Acc_T : Node_Id) return Boolean is
      Cur : Node_Id := Acc_T;
      Des : constant Node_Id := Designated_Type (Acc_T);
   begin
      if Node_Valid (Des) and then not Is_Unconstrained (Des) then
         return True;
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind /= A_Declaration then
               exit;
            end if;
            if R.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (R.C2)
                 and then Get_Node (R.C2).Elem_Kind = A_Definition
                 and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (R.C2).C2)
               then
                  return True;
               end if;
               if Node_Valid (R.Sem_Type) and then R.Sem_Type /= Cur then
                  Cur := R.Sem_Type;
               else
                  exit;
               end if;
            elsif Node_Valid (R.C2)
              and then Get_Node (R.C2).Elem_Kind = A_Definition
              and then Get_Node (R.C2).Def_Kind = A_Type_Definition
              and then Get_Node (R.C2).Type_Kind = An_Access_Type_Definition
            then
               declare
                  Sub_Ind : constant Node_Id := Get_Node (R.C2).C1;
               begin
                  if Node_Valid (Sub_Ind)
                    and then Get_Node (Sub_Ind).Elem_Kind = A_Definition
                    and then Get_Node (Sub_Ind).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Sub_Ind).C2)
                  then
                     return True;
                  end if;
               end;
               exit;
            elsif Node_Valid (R.Sem_Body) and then R.Sem_Body /= Cur then
               Cur := R.Sem_Body;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Access_Designated_Already_Constrained;

   function Resolve_Subtype_Indication (S : Sem_Context; Ind : Node_Id) return Node_Id is
   begin
      if not Node_Valid (Ind) then
         return Nil_Node_Id;
      end if;

      declare
         R : Node_Rec := Get_Node (Ind);
      begin
         if R.Elem_Kind = An_Expression then
            return Resolve_Subtype_Mark (S, Ind);
         end if;

         if R.Elem_Kind /= A_Definition or else R.Def_Kind /= A_Subtype_Indication then
            return Nil_Node_Id;
         end if;

         declare
            Base_T : constant Node_Id := Resolve_Subtype_Mark (S, R.C1);
         begin
            if Node_Valid (R.C2) and then Node_Valid (Base_T) then
               declare
                  CR : constant Node_Rec := Get_Node (R.C2);
               begin
                  case CR.Constraint_Kind is
                     when A_Simple_Expression_Range | A_Range_Attribute_Reference =>
                        Resolve_Range (S, R.C2, Base_T);
                        declare
                           C_Info : constant Sem_Info_Rec := Get_Sem (S, R.C2);
                           I_Info : Sem_Info_Rec := Get_Sem (S, Ind);
                        begin
                           I_Info.Has_Static_Lo := C_Info.Has_Static_Lo;
                           I_Info.Has_Static_Hi := C_Info.Has_Static_Hi;
                           I_Info.Static_Lo     := C_Info.Static_Lo;
                           I_Info.Static_Hi     := C_Info.Static_Hi;
                           Put_Sem (S, Ind, I_Info);
                        end;

                     when A_Digits_Constraint =>
                        -- RM 3.5.9(17-18), J.3(5): digits constraint requires float or decimal
                        -- fixed-point subtype with 1 <= D <= Base'Digits.
                        if not Is_Floating_Point (Base_T)
                          and then not Is_Decimal_Fixed (S, Base_T)
                        then
                           Sem_Error
                             (S, R.C2,
                              "digits constraint requires a floating-point or decimal fixed-point subtype (RM 3.5.9(17), J.3)");
                        else
                           declare
                              D_Val  : constant Big_Int :=
                                Require_Static_Int (S, CR.C1, "digits constraint");
                              Base_D : constant Static_Val :=
                                Eval_Real_Static_Attr (S, Base_T, A_Digits_Attribute);
                              I_Info : Sem_Info_Rec := Get_Sem (S, Ind);
                           begin
                              if Has_Sem (CR.C1) and then Get_Sem (S, CR.C1).Has_Static_Val then
                                 if D_Val < One then
                                    Sem_Error
                                      (S, CR.C1,
                                       "digits constraint must be positive (RM 3.5.9(18), J.3)");
                                 elsif not Is_Formal_Or_Formal_Derived (Base_T)
                                   and then Base_D.Kind = SV_Int
                                   and then D_Val > Base_D.Int_Val
                                 then
                                    Sem_Error
                                      (S, CR.C1,
                                       "digits constraint exceeds digits of subtype mark (RM 3.5.9(18), J.3)");
                                 elsif Fits_I64 (D_Val) and then To_I64 (D_Val) > 0 then
                                    I_Info.Digits_Val := Natural (To_I64 (D_Val));
                                 end if;
                              end if;
                              if Node_Valid (CR.C2) then
                                 Resolve_Range (S, CR.C2, Base_T);
                                 declare
                                    C_Info : constant Sem_Info_Rec := Get_Sem (S, CR.C2);
                                 begin
                                    I_Info.Has_Static_Lo := C_Info.Has_Static_Lo;
                                    I_Info.Has_Static_Hi := C_Info.Has_Static_Hi;
                                    I_Info.Static_Lo     := C_Info.Static_Lo;
                                    I_Info.Static_Hi     := C_Info.Static_Hi;
                                 end;
                              end if;
                              Put_Sem (S, Ind, I_Info);
                           end;
                        end if;

                     when A_Delta_Constraint =>
                        -- RM J.3(5): delta constraint requires ordinary fixed-point subtype
                        -- with Delta > 0 and Delta >= Base'Delta.
                        if not Is_Fixed_Point (Base_T)
                          or else Is_Decimal_Fixed (S, Base_T)
                        then
                           Sem_Error
                             (S, R.C2,
                              "delta constraint requires an ordinary fixed-point subtype (RM J.3(5))");
                        else
                           declare
                              D_Val  : constant Univ_Real :=
                                Require_Static_Real (S, CR.C1, "delta constraint");
                              I_Info : Sem_Info_Rec := Get_Sem (S, Ind);
                           begin
                              if Has_Sem (CR.C1) and then Get_Sem (S, CR.C1).Has_Static_Val then
                                 if D_Val <= Real_Zero then
                                    Sem_Error
                                      (S, CR.C1,
                                       "delta constraint must be positive (RM J.3(5))");
                                 end if;
                              end if;
                              I_Info.Has_Delta := True;
                              I_Info.Delta_Val := D_Val;
                              if Node_Valid (CR.C2) then
                                 Resolve_Range (S, CR.C2, Base_T);
                                 declare
                                    C_Info : constant Sem_Info_Rec := Get_Sem (S, CR.C2);
                                 begin
                                    I_Info.Has_Static_Lo := C_Info.Has_Static_Lo;
                                    I_Info.Has_Static_Hi := C_Info.Has_Static_Hi;
                                    I_Info.Static_Lo     := C_Info.Static_Lo;
                                    I_Info.Static_Hi     := C_Info.Static_Hi;
                                 end;
                              end if;
                              Put_Sem (S, Ind, I_Info);
                           end;
                        end if;

                     when An_Index_Constraint =>
                        declare
                           Arr_T      : Node_Id := Base_T;
                           Is_Acc_Sub : constant Boolean := Is_Access_To_Object (Base_T);
                           FT         : Node_Id;
                        begin
                           if Is_Acc_Sub then
                              if Access_Designated_Already_Constrained (Arr_T) then
                                 Sem_Error
                                   (S, R.C2,
                                    "cannot constrain an access subtype whose designated subtype is already constrained (RM 3.10(14))");
                              end if;
                              Arr_T := Designated_Type (Arr_T);
                           end if;
                           FT := Full_Type_Decl (Arr_T);
                           declare
                              Comps : Comp_Vecs.Vector;
                              Discs : Comp_Vecs.Vector;
                           begin
                              if not Is_Array (Arr_T) and then Node_Valid (FT) then
                                 Collect_Record_Components
                                   (S, Arr_T, Nil_Node_Id, False, Comps);
                                 for It_106 in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                                    declare
                                       C : constant Record_Comp := Comp_Vecs.Element (Comps, It_106);
                                    begin
                                       if C.Is_Discrim then
                                          Comp_Vecs.Append (Discs, C);
                                       end if;
                                    end;
                                 end loop;
                              end if;
                              if not Is_Array (Arr_T) and then not Comp_Vecs.Is_Empty (Discs) then
                                 -- Syntactic T(E1, E2) on a discriminated record/task/protected/private
                                 -- type (including inherited discriminants) is a discriminant constraint!
                                 if not Is_Acc_Sub and then not Is_Unconstrained (Base_T) then
                                    Sem_Error
                                      (S, R.C2,
                                       "cannot apply discriminant constraint to an already constrained subtype (RM 3.7.1(5))");
                                 end if;
                                 declare
                                    Num_D  : constant Natural := Natural (Comp_Vecs.Length (Discs));
                                    Num_G  : constant Natural := List_Length (CR.L1);
                                    Assocs : Node_Vecs.Vector;
                                    CRW    : Node_Rec := CR;
                                 begin
                                    if Num_G < Num_D then
                                       Sem_Error
                                         (S, R.C2,
                                          "too few discriminant values in discriminant constraint (RM 3.7.1(7))");
                                    elsif Num_G > Num_D then
                                       Sem_Error
                                         (S, R.C2,
                                          "too many discriminant constraints (RM 3.7.1(7))");
                                    end if;
                                    for D in 1 .. Num_G loop
                                       declare
                                          DR   : constant Node_Id := List_Item (CR.L1, D);
                                          DRR  : constant Node_Rec := Get_Node (DR);
                                          Expr : Node_Id := DR;
                                          ExpT : Node_Id := Nil_Node_Id;
                                          DA   : constant Node_Id :=
                                            New_Node (DRR.Unit, An_Association, DRR.Span);
                                          DAR  : Node_Rec := Get_Node (DA);
                                       begin
                                          if DRR.Elem_Kind = A_Definition and then Node_Valid (DRR.C1) then
                                             Expr := DRR.C1;
                                          end if;
                                          if D <= Num_D then
                                             ExpT := Comp_Vecs.Element (Discs, D).Comp_Type;
                                          end if;
                                          Resolve_Expr (S, Expr, ExpT);
                                          DAR.Assoc_Kind := A_Discriminant_Association;
                                          DAR.C2         := Expr;
                                          DAR.Parent     := R.C2;
                                          Set_Node (DA, DAR);
                                          Set_Parent (Expr, DA);
                                          Node_Vecs.Append (Assocs, DA);
                                       end;
                                    end loop;

                                    CRW.Constraint_Kind := A_Discriminant_Constraint;
                                    CRW.L1 := Make_List (Assocs, R.C2);
                                    Set_Node (R.C2, CRW);
                                 end;
                              elsif not Is_Array (Arr_T) then
                                 Sem_Error
                                   (S, R.C2,
                                    "index constraint requires an array or access-to-array subtype");
                              else
                                 if not Is_Acc_Sub and then not Is_Unconstrained (Base_T) then
                                    Sem_Error
                                      (S, R.C2,
                                       "cannot apply index constraint to an already constrained array subtype (RM 3.6.1(5))");
                                 end if;
                                 declare
                                    NDims : constant Natural := Array_Dimensions (Arr_T);
                                    Num_R : constant Natural := List_Length (CR.L1);
                                 begin
                                    if Num_R /= NDims then
                                       Sem_Error
                                         (S, R.C2,
                                          "wrong number of dimensions in index constraint");
                                    else
                                       for D in 1 .. Num_R loop
                                          Resolve_Range
                                            (S, List_Item (CR.L1, D), Array_Index_Type (Arr_T, D));
                                       end loop;
                                    end if;
                                 end;
                              end if;
                           end;
                        end;

                     when A_Discriminant_Constraint =>
                        declare
                           Rec_T      : Node_Id := Base_T;
                           Is_Acc_Sub : constant Boolean := Is_Access_To_Object (Base_T);
                           Comps      : Comp_Vecs.Vector;
                           Discs      : Comp_Vecs.Vector;
                        begin
                           if Is_Acc_Sub then
                              if Access_Designated_Already_Constrained (Rec_T) then
                                 Sem_Error
                                   (S, R.C2,
                                    "cannot constrain an access subtype whose designated subtype is already constrained (RM 3.10(14))");
                              end if;
                              Rec_T := Designated_Type (Rec_T);
                           end if;
                           Collect_Record_Components (S, Rec_T, Nil_Node_Id, False, Comps);
                           for It_107 in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                              declare
                                 C : constant Record_Comp := Comp_Vecs.Element (Comps, It_107);
                              begin
                                 if C.Is_Discrim then
                                    Comp_Vecs.Append (Discs, C);
                                 end if;
                              end;
                           end loop;

                           declare
                              Num_D     : constant Natural := Natural (Comp_Vecs.Length (Discs));
                              Pos_Idx   : Natural := 0;
                              Seen_Name : Boolean := False;
                              Covered   : array (1 .. Num_D) of Boolean := (others => False);
                           begin
                              if Num_D = 0 and then List_Length (CR.L1) > 0 then
                                 Sem_Error
                                   (S, R.C2,
                                    "discriminant constraint applied to type without discriminants (RM 3.7.1(7))");
                              elsif Num_D > 0 and then not Is_Acc_Sub
                                and then not Is_Unconstrained (Base_T)
                              then
                                 Sem_Error
                                   (S, R.C2,
                                    "cannot apply discriminant constraint to an already constrained subtype (RM 3.7.1(5))");
                              end if;
                              for I in 1 .. List_Length (CR.L1) loop
                                 declare
                                    A_Id : constant Node_Id  := List_Item (CR.L1, I);
                                    AR   : constant Node_Rec := Get_Node (A_Id);
                                 begin
                                    if List_Length (AR.L1) = 0 then
                                       if Seen_Name then
                                          Sem_Error
                                            (S, A_Id,
                                             "positional discriminant association cannot follow named association (RM 3.7.1(4))");
                                       end if;
                                       Pos_Idx := Pos_Idx + 1;
                                       if Pos_Idx <= Num_D then
                                          Covered (Pos_Idx) := True;
                                          Resolve_Expr
                                            (S, AR.C2, Comp_Vecs.Element (Discs, Pos_Idx).Comp_Type);
                                       else
                                          Sem_Error
                                            (S, A_Id, "too many discriminant constraints");
                                       end if;
                                    else
                                       Seen_Name := True;
                                       declare
                                          DT : Node_Id := Nil_Node_Id;
                                       begin
                                          for J in 1 .. List_Length (AR.L1) loop
                                             declare
                                                Sel   : constant Node_Id := List_Item (AR.L1, J);
                                                S_Low : constant Name_Id := Lower_Name (Sel);
                                                Found : Boolean := False;
                                             begin
                                                for K in 1 .. Num_D loop
                                                   declare
                                                      D : constant Record_Comp := Comp_Vecs.Element (Discs, K);
                                                   begin
                                                      if D.Name_Lower = S_Low then
                                                         if Covered (K) then
                                                            Sem_Error
                                                              (S, Sel,
                                                               "duplicate discriminant constraint for '"
                                                               & Name_Text (Get_Node (Sel).Name)
                                                               & "' (RM 3.7.1(7))");
                                                         end if;
                                                         Covered (K) := True;
                                                         Set_Name_Sem
                                                           (Sel, D.Def_Name, D.Decl_Node, D.Comp_Type);
                                                         if Node_Valid (DT)
                                                           and then Node_Valid (D.Comp_Type)
                                                           and then Base_Type_Decl (DT)
                                                             /= Base_Type_Decl (D.Comp_Type)
                                                         then
                                                            Sem_Error
                                                              (S, Sel,
                                                               "discriminants in same association must have same type (RM 3.7.1(8))");
                                                         end if;
                                                         DT    := D.Comp_Type;
                                                         Found := True;
                                                         exit;
                                                      end if;
                                                   end;
                                                end loop;
                                                if not Found then
                                                   -- RM 12.5.1(23), AI-00398: Inside a generic instance,
                                                   -- a formal discriminant name denotes the corresponding
                                                   -- positional discriminant of the actual type.
                                                   declare
                                                      Orig_Pos : constant Natural :=
                                                        Template_Discriminant_Position (Sel);
                                                   begin
                                                      if Orig_Pos >= 1 and then Orig_Pos <= Num_D then
                                                         declare
                                                            D : constant Record_Comp :=
                                                              Comp_Vecs.Element (Discs, Orig_Pos);
                                                         begin
                                                            if Covered (Orig_Pos) then
                                                               Sem_Error
                                                                 (S, Sel,
                                                                  "duplicate discriminant constraint for '"
                                                                  & Name_Text (Get_Node (Sel).Name)
                                                                  & "' (RM 3.7.1(7))");
                                                            end if;
                                                            Covered (Orig_Pos) := True;
                                                            Set_Name_Sem
                                                              (Sel, D.Def_Name, D.Decl_Node, D.Comp_Type);
                                                            DT    := D.Comp_Type;
                                                            Found := True;
                                                         end;
                                                      end if;
                                                   end;
                                                end if;
                                                if not Found then
                                                   Sem_Error
                                                     (S, Sel,
                                                      "no discriminant named '"
                                                      & Name_Text (Get_Node (Sel).Name) & "'");
                                                end if;
                                             end;
                                          end loop;
                                          Resolve_Expr (S, AR.C2, DT);
                                       end;
                                    end if;
                                 end;
                              end loop;

                              for K in 1 .. Num_D loop
                                 if not Covered (K) then
                                    Sem_Error
                                      (S, R.C2,
                                       "missing discriminant constraint for '"
                                       & Name_Text (Get_Node (Comp_Vecs.Element (Discs, K).Def_Name).Name)
                                       & "' (RM 3.7.1(7))");
                                 end if;
                              end loop;
                           end;
                        end;

                     when Not_A_Constraint =>
                        null;
                  end case;
               end;
            end if;

            R.Sem_Type := Base_T;
            Set_Node (Ind, R);
            return Base_T;
         end;
      end;
   end Resolve_Subtype_Indication;

   function Resolve_Range
     (S          : Sem_Context;
      Rng        : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id) return Node_Id
   is
      procedure Copy_Bounds (From_N, To_N : Node_Id) is
      begin
         if Node_Valid (From_N) and then Has_Sem (From_N) then
            declare
               F_Info : constant Sem_Info_Rec := Get_Sem (S, From_N);
               T_Info : Sem_Info_Rec := Get_Sem (S, To_N);
            begin
               if F_Info.Has_Static_Lo then
                  T_Info.Has_Static_Lo := True;
                  T_Info.Static_Lo     := F_Info.Static_Lo;
               end if;
               if F_Info.Has_Static_Hi then
                  T_Info.Has_Static_Hi := True;
                  T_Info.Static_Hi     := F_Info.Static_Hi;
               end if;
               Put_Sem (S, To_N, T_Info);
            end;
         end if;
      end Copy_Bounds;

      procedure Resolve_Simple_Lo_Hi
        (Lo, Hi  : Node_Id;
         Exp_T   : Node_Id;
         Out_T   : out Node_Id)
      is
         T : Node_Id := Exp_T;
      begin
         if not Node_Valid (T) then
            declare
               C1, C2     : Interp_Vecs.Vector;
               Was_Active : Boolean;
            begin
               Begin_Interp_Memo (Was_Active);
               Collect_Interps (S, Lo, C1);
               Collect_Interps (S, Hi, C2);
               End_Interp_Memo (Was_Active);

               -- RM 3.6(17) / 5.5(9) / 8.6(29): root_integer / root_real ranges
               -- take preference over specific numeric types when both bounds are universal/root.
               for It_108 in 1 .. Natural (Interp_Vecs.Length (C1)) loop
                  declare
                     I1 : constant Interp := Interp_Vecs.Element (C1, It_108);
                  begin
                     for It_109 in 1 .. Natural (Interp_Vecs.Length (C2)) loop
                        declare
                           I2 : constant Interp := Interp_Vecs.Element (C2, It_109);
                        begin
                           if Is_Root_Int_Type (S, I1.Result_Type)
                             and then Is_Root_Int_Type (S, I2.Result_Type)
                           then
                              T := S.Std.Integer_Decl;
                              exit;
                           elsif Is_Root_Real_Type (S, I1.Result_Type)
                             and then Is_Root_Real_Type (S, I2.Result_Type)
                           then
                              T := S.Std.Univ_Real_Decl;
                              exit;
                           end if;
                        end;
                     end loop;
                     exit when Node_Valid (T);
                  end;
               end loop;

               -- Otherwise look for a common specific scalar type
               if not Node_Valid (T) then
                  for It_110 in 1 .. Natural (Interp_Vecs.Length (C1)) loop
                     declare
                        I1 : constant Interp := Interp_Vecs.Element (C1, It_110);
                     begin
                        for It_111 in 1 .. Natural (Interp_Vecs.Length (C2)) loop
                           declare
                              I2 : constant Interp := Interp_Vecs.Element (C2, It_111);
                           begin
                              declare
                                 CT : constant Node_Id :=
                                   Common_Predef_Type (S, I1.Result_Type, I2.Result_Type, Lo, Hi);
                              begin
                                 if Node_Valid (CT) and then not Is_Universal (S, CT)
                                   and then not Is_Root_Pref_Type (S, CT)
                                   and then Is_Scalar (CT)
                                 then
                                    T := CT;
                                    exit;
                                 end if;
                              end;
                           end;
                        end loop;
                        exit when Node_Valid (T);
                     end;
                  end loop;
               end if;
            end;
         end if;

         declare
            LT     : constant Node_Id := Resolve_Expr (S, Lo, T);
            Hi_Exp : Node_Id := LT;
            HT     : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (T) then
               Hi_Exp := T;
            end if;
            HT := Resolve_Expr (S, Hi, Hi_Exp);
            if Node_Valid (T) then
               Out_T := T;
            elsif Node_Valid (LT) then
               Out_T := LT;
            else
               Out_T := HT;
            end if;
         end;

         declare
            LV   : constant Static_Val := Eval_Static (S, Lo);
            HV   : constant Static_Val := Eval_Static (S, Hi);
            Info : Sem_Info_Rec := Get_Sem (S, Rng);
         begin
            if LV.Kind /= SV_None then
               Info.Has_Static_Lo := True;
               Info.Static_Lo     := LV;
            end if;
            if HV.Kind /= SV_None then
               Info.Has_Static_Hi := True;
               Info.Static_Hi     := HV;
            end if;
            Put_Sem (S, Rng, Info);
         end;
      end Resolve_Simple_Lo_Hi;

      procedure Populate_Range_Attr_Bounds (Attr_N : Node_Id; To_N : Node_Id) is
      begin
         if not Node_Valid (Attr_N) then
            return;
         end if;
         declare
            AR    : constant Node_Rec := Get_Node (Attr_N);
            Sub_T : Node_Id;
            Dim   : Positive;
            H_Lo  : Boolean := False;
            H_Hi  : Boolean := False;
            Lo_V  : Static_Val := Make_SV_None;
            Hi_V  : Static_Val := Make_SV_None;
         begin
            if AR.Elem_Kind /= An_Expression
              or else AR.Expr_Kind /= An_Attribute_Reference
              or else AR.Attr_Kind /= A_Range_Attribute
            then
               return;
            end if;
            Sub_T := Try_Lookup_Subtype_Mark (S, AR.C1);
            if Node_Valid (Sub_T) and then Is_Scalar (Sub_T) then
               if Is_Static_Subtype_In_View (S, Sub_T) then
                  if not Has_Sem (Sub_T) or else not Get_Sem (S, Sub_T).Has_Static_Lo then
                     Compute_Static_Bounds (S, Sub_T);
                  end if;
                  Copy_Bounds (Sub_T, Attr_N);
                  Copy_Bounds (Sub_T, To_N);
               end if;
            else
               Dim := Static_Dim_From_Designator (S, AR);
               Fetch_Array_Dim_Bounds (S, AR.C1, Sub_T, Dim, 0, H_Lo, Lo_V, H_Hi, Hi_V);
               if H_Lo and then H_Hi then
                  declare
                     A_Info : Sem_Info_Rec := Get_Sem (S, Attr_N);
                     T_Info : Sem_Info_Rec := Get_Sem (S, To_N);
                  begin
                     A_Info.Has_Static_Lo := True;
                     A_Info.Static_Lo     := Lo_V;
                     A_Info.Has_Static_Hi := True;
                     A_Info.Static_Hi     := Hi_V;
                     Put_Sem (S, Attr_N, A_Info);
                     T_Info.Has_Static_Lo := True;
                     T_Info.Static_Lo     := Lo_V;
                     T_Info.Has_Static_Hi := True;
                     T_Info.Static_Hi     := Hi_V;
                     Put_Sem (S, To_N, T_Info);
                  end;
               end if;
            end if;
         end;
      end Populate_Range_Attr_Bounds;

   begin
      if not Node_Valid (Rng) then
         return Nil_Node_Id;
      end if;

      declare
         R   : Node_Rec := Get_Node (Rng);
         Res : Node_Id  := Nil_Node_Id;
      begin
         if R.Elem_Kind = An_Expression and then R.Expr_Kind = An_Attribute_Reference then
            Res := Resolve_Expr (S, Rng, Expected_T);
            return Res;
         end if;

         if R.Elem_Kind /= A_Definition then
            return Nil_Node_Id;
         end if;

         if R.Def_Kind = A_Constraint then
            case R.Constraint_Kind is
               when A_Simple_Expression_Range =>
                  Resolve_Simple_Lo_Hi (R.C1, R.C2, Expected_T, Res);

               when A_Range_Attribute_Reference =>
                  Res := Resolve_Expr (S, R.C3, Expected_T);
                  if Node_Valid (Res) then
                     Populate_Range_Attr_Bounds (R.C3, Rng);
                  end if;

               when others =>
                  null;
            end case;

         elsif (R.Def_Kind = A_Discrete_Range or else R.Def_Kind = A_Discrete_Subtype_Definition) then
            case R.Disc_Range_Kind is
               when A_Discrete_Simple_Expression_Range =>
                  Resolve_Simple_Lo_Hi (R.C1, R.C2, Expected_T, Res);

               when A_Discrete_Range_Attribute_Reference =>
                  Res := Resolve_Expr (S, R.C3, Expected_T);
                  if Node_Valid (Res) then
                     Populate_Range_Attr_Bounds (R.C3, Rng);
                  end if;

               when A_Discrete_Subtype_Indication =>
                  Res := Resolve_Subtype_Mark (S, R.C1);
                  if Node_Valid (Res) and then not Is_Discrete (Res) then
                     Sem_Error (S, R.C1, "discrete range subtype mark must be a discrete type");
                  end if;
                  if Node_Valid (R.C2) then
                     Resolve_Range (S, R.C2, Res);
                     Copy_Bounds (R.C2, Rng);
                  elsif Node_Valid (Res) then
                     if not Has_Sem (Res) or else not Get_Sem (S, Res).Has_Static_Lo then
                        Compute_Static_Bounds (S, Res);
                     end if;
                     Copy_Bounds (Res, Rng);
                  end if;

               when Not_A_Discrete_Range =>
                  null;
            end case;
         end if;

         R := Get_Node (Rng);
         R.Sem_Type := Res;
         Set_Node (Rng, R);
         return Res;
      end;
   end Resolve_Range;

   procedure Resolve_Range
     (S          : Sem_Context;
      Rng        : Node_Id;
      Expected_T : Node_Id := Nil_Node_Id)
   is
      Dummy : constant Node_Id := Resolve_Range (S, Rng, Expected_T);
      pragma Unreferenced (Dummy);
   begin
      null;
   end Resolve_Range;

   function Resolve_Name
     (S           : Sem_Context;
      Name_Node   : Node_Id;
      Expected_T  : Node_Id := Nil_Node_Id;
      Require_Var : Boolean := False;
      Allow_Subp  : Boolean := False) return Node_Id
   is
   begin
      if not Node_Valid (Name_Node) then
         return Nil_Node_Id;
      end if;

      if Allow_Subp then
         declare
            R     : constant Node_Rec := Get_Node (Name_Node);
            Found : Node_Vecs.Vector;
         begin
            if (R.Expr_Kind = An_Identifier or else R.Expr_Kind = An_Operator_Symbol) then
               Found := Lookup_Direct (S, Lower_Name (Name_Node), Allow_Ops => True);
            elsif R.Expr_Kind = A_Selected_Component then
               declare
                  Owners : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, R.C1);
               begin
                  for It_112 in 1 .. Natural (Node_Vecs.Length (Owners)) loop
                     declare
                        Owner : constant Node_Id := Node_Vecs.Element (Owners, It_112);
                     begin
                        declare
                           Sub_Found : constant Node_Vecs.Vector :=
                             Lookup_Selected
                               (S, Owner, Lower_Name (R.C2),
                                Include_Priv => Can_See_Private_Part (S, Owner));
                        begin
                           for It_113 in 1 .. Natural (Node_Vecs.Length (Sub_Found)) loop
                              declare
                                 D : constant Node_Id := Node_Vecs.Element (Sub_Found, It_113);
                              begin
                                 Node_Vecs.Append (Found, D);
                              end;
                           end loop;
                        end;
                     end;
                  end loop;
               end;
            end if;

            declare
               Subps : Node_Vecs.Vector;
            begin
               for It_114 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                  declare
                     Def : constant Node_Id := Node_Vecs.Element (Found, It_114);
                  begin
                     declare
                        D : constant Node_Id := Decl_Of_Def_Name (Def);
                     begin
                        if Is_Subprogram_Decl (D) then
                           if not Node_Valid (Expected_T)
                             or else not Is_Access_To_Subprogram (Expected_T)
                             or else Profiles_Conform (S, D, Expected_T, Conf_Subtype)
                           then
                              Node_Vecs.Append (Subps, Def);
                           end if;
                        end if;
                     end;
                  end;
               end loop;

               if Natural (Node_Vecs.Length (Subps)) = 1 then
                  declare
                     Def  : constant Node_Id := Node_Vecs.First_Element (Subps);
                     Decl : constant Node_Id := Decl_Of_Def_Name (Def);
                  begin
                     Set_Name_Sem (Name_Node, Def, Decl);
                     return Decl;
                  end;
               end if;
            end;
         end;
      end if;

      declare
         Eff_Exp : Node_Id := Expected_T;
      begin
         -- RM 5.2(4-5): For assignment LHS `Var := Expr;`, jointly disambiguate
         -- overloaded LHS against non-limited types compatible with RHS.
         if Require_Var and then not Node_Valid (Eff_Exp) then
            declare
               Par : constant Node_Id := Get_Node (Name_Node).Parent;
            begin
               if Node_Valid (Par)
                 and then Get_Node (Par).Elem_Kind = A_Statement
                 and then Get_Node (Par).Stmt_Kind = An_Assignment_Statement
                 and then Get_Node (Par).C1 = Name_Node
                 and then Node_Valid (Get_Node (Par).C2)
               then
                  declare
                     RHS        : constant Node_Id := Get_Node (Par).C2;
                     LHS_Raw    : Interp_Vecs.Vector;
                     LHS_Filt   : Interp_Vecs.Vector;
                     RHS_Raw    : Interp_Vecs.Vector;
                     Matched_Ts : Node_Vecs.Vector;
                     Was_Active : Boolean;
                  begin
                     Begin_Interp_Memo (Was_Active);
                     Collect_Interps (S, Name_Node, LHS_Raw);
                     Filter_And_Prefer_Interps (S, Name_Node, LHS_Raw, Nil_Node_Id, False, LHS_Filt);
                     if Natural (Interp_Vecs.Length (LHS_Filt)) > 1 then
                        Collect_Interps (S, RHS, RHS_Raw);
                        for It_115 in 1 .. Natural (Interp_Vecs.Length (LHS_Filt)) loop
                           declare
                              LI : constant Interp := Interp_Vecs.Element (LHS_Filt, It_115);
                           begin
                              declare
                                 LT  : constant Node_Id := LI.Result_Type;
                                 Dup : Boolean := False;
                              begin
                                 if Node_Valid (LT) and then not Is_Limited_In_View (S, LT) then
                                    for It_116 in 1 .. Natural (Interp_Vecs.Length (RHS_Raw)) loop
                                       declare
                                          RI : constant Interp := Interp_Vecs.Element (RHS_Raw, It_116);
                                       begin
                                          if Interp_Matches_Expected (S, RHS, RI, LT, False) then
                                             for It_117 in 1 .. Natural (Node_Vecs.Length (Matched_Ts)) loop
                                                declare
                                                   MT : constant Node_Id := Node_Vecs.Element (Matched_Ts, It_117);
                                                begin
                                                   if Same_Type_Decl (MT, LT) then
                                                      Dup := True;
                                                      exit;
                                                   end if;
                                                end;
                                             end loop;
                                             if not Dup then
                                                Node_Vecs.Append (Matched_Ts, LT);
                                             end if;
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end;
                        end loop;
                        if Natural (Node_Vecs.Length (Matched_Ts)) = 1 then
                           Eff_Exp := Node_Vecs.First_Element (Matched_Ts);
                        end if;
                     end if;
                     End_Interp_Memo (Was_Active);
                  end;
               end if;
            end;
         end if;

         declare
            Res_T : constant Node_Id := Resolve_Expr (S, Name_Node, Eff_Exp);
         begin
            if Require_Var and then Node_Valid (Res_T)
              and then not Is_Variable_Expr (S, Name_Node)
            then
               Sem_Error (S, Name_Node, "target must be a writable variable");
            end if;
            return Res_T;
         end;
      end;
   end Resolve_Name;

   procedure Resolve_Name
     (S              : Sem_Context;
      Name_Node      : Node_Id;
      Expected_T     : Node_Id := Nil_Node_Id;
      Require_Var    : Boolean := False;
      Allow_Subp     : Boolean := False)
   is
      Dummy : constant Node_Id :=
        Resolve_Name (S, Name_Node, Expected_T, Require_Var, Allow_Subp);
      pragma Unreferenced (Dummy);
   begin
      null;
   end Resolve_Name;

   -- =========================================================================
   -- Procedure / Entry / Attribute Procedure Call Statement Resolution
   -- =========================================================================

   procedure Resolve_Call_Stmt (S : Sem_Context; Stmt : Node_Id) is
      SRec   : Node_Rec := Get_Node (Stmt);
      Called : constant Node_Id    := SRec.C1;
      Params : constant List_Slice := SRec.L1;

      procedure Collect_Call_Stmt_Targets
        (Target_Name : Node_Id;
         Defs        : out Node_Vecs.Vector)
      is
         NR : constant Node_Rec := Get_Node (Target_Name);
      begin
         Node_Vecs.Clear (Defs);
         if NR.Elem_Kind /= An_Expression then
            return;
         end if;

         case NR.Expr_Kind is
            when An_Identifier =>
               declare
                  Found : constant Node_Vecs.Vector :=
                    Lookup_Direct (S, Lower_Name (Target_Name), Allow_Ops => False);
               begin
                  for It_118 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                     declare
                        D : constant Node_Id := Node_Vecs.Element (Found, It_118);
                     begin
                        declare
                           Decl : constant Node_Id := Decl_Of_Def_Name (D);
                        begin
                           if Is_Callable_Procedure_In_Ctx (S, Decl) or else Is_Entry_Decl (Decl) then
                              Node_Vecs.Append (Defs, D);
                           end if;
                        end;
                     end;
                  end loop;
               end;

            when A_Selected_Component =>
               -- Expanded package/enclosing procedure name (RM 4.1.3(13))
               declare
                  Owners : constant Node_Vecs.Vector := Try_Resolve_Scope_Prefixes (S, NR.C1);
               begin
                  if not Node_Vecs.Is_Empty (Owners) then
                     for It_119 in 1 .. Natural (Node_Vecs.Length (Owners)) loop
                        declare
                           Owner : constant Node_Id := Node_Vecs.Element (Owners, It_119);
                        begin
                           declare
                              Found : constant Node_Vecs.Vector :=
                                Lookup_Selected
                                  (S, Owner, Lower_Name (NR.C2),
                                   Include_Priv => Can_See_Private_Part (S, Owner));
                           begin
                              for It_120 in 1 .. Natural (Node_Vecs.Length (Found)) loop
                                 declare
                                    D : constant Node_Id := Node_Vecs.Element (Found, It_120);
                                 begin
                                    declare
                                       Decl : constant Node_Id := Decl_Of_Def_Name (D);
                                    begin
                                       if Is_Callable_Procedure_In_Ctx (S, Decl) or else Is_Entry_Decl (Decl) then
                                          Node_Vecs.Append (Defs, D);
                                       end if;
                                    end;
                                 end;
                              end loop;
                           end;
                        end;
                     end loop;
                     if not Node_Vecs.Is_Empty (Defs) then
                        return;
                     end if;
                  end if;
               end;

               -- Task entry / Protected procedure / Protected entry on object or access-to-object
               declare
                  P_Interps : Interp_Vecs.Vector;
               begin
                  Collect_Interps (S, NR.C1, P_Interps);
                  for It_121 in 1 .. Natural (Interp_Vecs.Length (P_Interps)) loop
                     declare
                        PI : constant Interp := Interp_Vecs.Element (P_Interps, It_121);
                     begin
                        declare
                           OT : Node_Id := PI.Result_Type;
                        begin
                           if Is_Access_To_Object (OT) then
                              OT := Designated_Type (OT);
                           end if;
                           if Is_Task_Type (OT) or else Is_Protected_Type (OT) then
                              declare
                                 Members : constant Node_Vecs.Vector :=
                                   Lookup_Member_In_Type (S, OT, Lower_Name (NR.C2));
                              begin
                                 for It_122 in 1 .. Natural (Node_Vecs.Length (Members)) loop
                                    declare
                                       D : constant Node_Id := Node_Vecs.Element (Members, It_122);
                                    begin
                                       declare
                                          Decl : constant Node_Id := Decl_Of_Def_Name (D);
                                       begin
                                          if Is_Callable_Procedure_Decl (Decl)
                                            or else Is_Entry_Decl (Decl)
                                          then
                                             Node_Vecs.Append (Defs, D);
                                          end if;
                                       end;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end;
                     end;
                  end loop;
               end;

            when others =>
               null;
         end case;
      end Collect_Call_Stmt_Targets;

   begin
      if not Node_Valid (Stmt) or else not Node_Valid (Called) then
         return;
      end if;

      declare
         CR : constant Node_Rec := Get_Node (Called);
      begin
         -- Case 1: Attribute procedure call (T'Write(S, X), T'Read(S, X), T'Output(S, X))
         if CR.Elem_Kind = An_Expression and then CR.Expr_Kind = An_Attribute_Reference then
            declare
               AK    : constant Attribute_Kinds := CR.Attr_Kind;
               Sub_T : constant Node_Id := Resolve_Subtype_Mark (S, CR.C1);
               Num_A : constant Natural := List_Length (Params);
            begin
               if (AK /= A_Read_Attribute and then AK /= A_Write_Attribute and then AK /= An_Output_Attribute) then
                  Sem_Error (S, Called, "attribute cannot be called as a procedure");
                  return;
               end if;
               if Node_Valid (Sub_T) and then not Is_Stream_Attr_Available (S, Sub_T, AK) then
                  Sem_Error
                    (S, Called,
                     "stream attribute is not available for limited type (RM 13.13.2(36))");
                  return;
               end if;
               if Num_A /= 2 then
                  Sem_Error (S, Stmt, "stream attribute procedure requires 2 arguments");
                  return;
               end if;
               declare
                  S_Arg   : constant Node_Id := Get_Node (List_Item (Params, 1)).C2;
                  V_Arg   : constant Node_Id := Get_Node (List_Item (Params, 2)).C2;
                  S_Exp_T : constant Node_Id :=
                    Make_Stream_Access_Type (S, SRec.Unit, SRec.Span);
               begin
                  Resolve_Expr (S, S_Arg, S_Exp_T);
                  Resolve_Expr (S, V_Arg, Sub_T, Any_Class => Is_Class_Wide (Sub_T));
                  if AK = A_Read_Attribute
                    and then not Is_Variable_Expr (S, V_Arg, Allow_Top_View_Conv => True)
                  then
                     Sem_Error (S, V_Arg, "second argument of 'Read must be a writable variable");
                  end if;
               end;
            end;
            return;
         end if;

         -- Case 2: Entry family call with parameters: T.E(Idx)(A, B);
         -- Parser stripped outer (A, B) into Params, leaving Called = A_Function_Call(T.E, [Idx])
         if CR.Elem_Kind = An_Expression
           and then (CR.Expr_Kind = A_Function_Call or else CR.Expr_Kind = An_Indexed_Component)
         then
            declare
               Inner_Targets : Node_Vecs.Vector;
            begin
               Collect_Call_Stmt_Targets (CR.C1, Inner_Targets);
               for It_123 in 1 .. Natural (Node_Vecs.Length (Inner_Targets)) loop
                  declare
                     Def : constant Node_Id := Node_Vecs.Element (Inner_Targets, It_123);
                  begin
                     declare
                        Decl : constant Node_Id := Decl_Of_Def_Name (Def);
                     begin
                        if Is_Entry_Decl (Decl) and then Node_Valid (Get_Node (Decl).C1) then
                           -- Found entry family! Reclassify Called -> An_Indexed_Component
                           declare
                              Fam_Idx_T : constant Node_Id :=
                                Get_Node (Get_Node (Decl).C1).Sem_Type;
                              Idx_Expr  : Node_Id := Nil_Node_Id;
                              Formals   : Formal_Vecs.Vector;
                           begin
                              if CR.Expr_Kind = A_Function_Call and then List_Length (CR.L1) >= 1 then
                                 Idx_Expr := Get_Node (List_Item (CR.L1, 1)).C2;
                              elsif List_Length (CR.L1) >= 1 then
                                 Idx_Expr := List_Item (CR.L1, 1);
                              end if;
                              -- Resolve prefix object if selected component
                              if Get_Node (CR.C1).Expr_Kind = A_Selected_Component then
                                 Resolve_Expr (S, Get_Node (CR.C1).C1, Nil_Node_Id);
                              end if;
                              Set_Name_Sem (CR.C1, Def, Decl);

                              if Node_Valid (Idx_Expr) then
                                 Resolve_Expr (S, Idx_Expr, Fam_Idx_T);
                                 declare
                                    C_Mut : Node_Rec := Get_Node (Called);
                                 begin
                                    C_Mut.Expr_Kind := An_Indexed_Component;
                                    C_Mut.L1        := Make_List_1 (Idx_Expr, Parent => Called);
                                    C_Mut.Sem_Def   := Def;
                                    C_Mut.Sem_Decl  := Decl;
                                    Set_Node (Called, C_Mut);
                                 end;
                              end if;

                              Flatten_Formals (S, Subp_Params (Decl), Formals);
                              Bind_And_Check_Call_Args
                                (S, Stmt, Decl, Formals, Params, Check_Disp => False);

                              SRec.Stmt_Kind := An_Entry_Call_Statement;
                              SRec.Sem_Def   := Def;
                              SRec.Sem_Decl  := Decl;
                              Set_Node (Stmt, SRec);
                              return;
                           end;
                        end if;
                     end;
                  end;
               end loop;
            end;
         end if;

         -- Case 3: Direct / expanded / task / protected procedure or entry call
         declare
            Targets : Node_Vecs.Vector;
            Matched : Node_Vecs.Vector;
         begin
            Collect_Call_Stmt_Targets (Called, Targets);

            -- Special subcase: Entry family call with 0 entry params: T.E(Idx);
            -- Parser put [Idx] in Stmt.L1 and T.E in Stmt.C1!
            if List_Length (Params) = 1 then
               for It_124 in 1 .. Natural (Node_Vecs.Length (Targets)) loop
                  declare
                     Def : constant Node_Id := Node_Vecs.Element (Targets, It_124);
                  begin
                     declare
                        Decl : constant Node_Id := Decl_Of_Def_Name (Def);
                     begin
                        if Is_Entry_Decl (Decl) and then Node_Valid (Get_Node (Decl).C1)
                          and then All_Params_Defaulted (S, Decl)
                          and then not Node_Valid (Get_Node (List_Item (Params, 1)).C1)
                        then
                           declare
                              Fam_Idx_T : constant Node_Id := Get_Node (Get_Node (Decl).C1).Sem_Type;
                              Idx_Expr  : constant Node_Id := Get_Node (List_Item (Params, 1)).C2;
                              Idx_Comp  : constant Node_Id :=
                                New_Node (SRec.Unit, An_Expression, Get_Node (Stmt).Span);
                              IC_Rec    : Node_Rec := Get_Node (Idx_Comp);
                           begin
                              if CR.Expr_Kind = A_Selected_Component then
                                 Resolve_Expr (S, CR.C1, Nil_Node_Id);
                              end if;
                              Set_Name_Sem (Called, Def, Decl);

                              Resolve_Expr (S, Idx_Expr, Fam_Idx_T);

                              IC_Rec.Expr_Kind := An_Indexed_Component;
                              IC_Rec.C1        := Called;
                              IC_Rec.L1        := Make_List_1 (Idx_Expr, Parent => Idx_Comp);
                              IC_Rec.Sem_Def   := Def;
                              IC_Rec.Sem_Decl  := Decl;
                              Set_Node (Idx_Comp, IC_Rec);
                              Set_Parent (Called, Idx_Comp);
                              Set_Parent (Idx_Comp, Stmt);

                              SRec.Stmt_Kind := An_Entry_Call_Statement;
                              SRec.C1        := Idx_Comp;
                              SRec.L1        := Empty_Slice;
                              SRec.Sem_Def   := Def;
                              SRec.Sem_Decl  := Decl;
                              Set_Node (Stmt, SRec);
                              return;
                           end;
                        end if;
                     end;
                  end;
               end loop;
            end if;

            -- Standard overload filtering over procedure / entry targets
            declare
               Was_Active : Boolean;
            begin
               Begin_Interp_Memo (Was_Active);
               for It_125 in 1 .. Natural (Node_Vecs.Length (Targets)) loop
                  declare
                     Def : constant Node_Id := Node_Vecs.Element (Targets, It_125);
                  begin
                     declare
                        Decl    : constant Node_Id := Decl_Of_Def_Name (Def);
                        Formals : Formal_Vecs.Vector;
                     begin
                        Flatten_Formals (S, Subp_Params (Decl), Formals);
                        if Try_Match_Args_To_Formals (S, Params, Formals, Allow_Class_W => True) then
                           Node_Vecs.Append (Matched, Def);
                        end if;
                     end;
                  end;
               end loop;
               End_Interp_Memo (Was_Active);
            end;

            if not Node_Vecs.Is_Empty (Matched) then
               -- RM 12.3(18): In a generic instance, calls to subprograms that became
               -- homographs after formal type substitution resolve to the clone of the
               -- subprogram resolved in the generic template (cc3011a, cc3011d).
               if Natural (Node_Vecs.Length (Matched)) > 1
                 and then SRec.Is_Part_Of_Instance
                 and then Node_Valid (SRec.Sem_Inst_From)
               then
                  declare
                     Tmpl_D : constant Node_Id := Get_Node (SRec.Sem_Inst_From).Sem_Decl;
                     Win_M  : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (Tmpl_D) then
                        for It_126 in 1 .. Natural (Node_Vecs.Length (Matched)) loop
                           declare
                              M : constant Node_Id := Node_Vecs.Element (Matched, It_126);
                           begin
                              declare
                                 MD : constant Node_Id := Decl_Of_Def_Name (M);
                              begin
                                 if Node_Valid (MD)
                                   and then (Get_Node (MD).Sem_Inst_From = Tmpl_D
                                             or else (Node_Valid (Get_Node (MD).Sem_Decl)
                                                      and then Get_Node (Get_Node (MD).Sem_Decl).Sem_Inst_From = Tmpl_D))
                                 then
                                    Win_M := M;
                                    exit;
                                 end if;
                              end;
                           end;
                        end loop;
                        if Node_Valid (Win_M) then
                           Node_Vecs.Clear (Matched);
                           Node_Vecs.Append (Matched, Win_M);
                        end if;
                     end if;
                  end;
               end if;
               if Natural (Node_Vecs.Length (Matched)) > 1 then
                  Sem_Error (S, Stmt, "ambiguous call statement");
               end if;
               declare
                  Win_Def  : Node_Id := Node_Vecs.First_Element (Matched);
                  Win_Decl : Node_Id := Decl_Of_Def_Name (Win_Def);
                  Formals  : Formal_Vecs.Vector;
                  Anc_Mode_Override : Node_Id := Nil_Node_Id;
               begin
                  -- RM 12.5.1(21): For an untagged formal derived type, a call to an
                  -- inherited primitive in a generic body binds to the ancestor's
                  -- primitive operation (not any overriding operation of the actual type).
                  if SRec.Is_Part_Of_Instance and then Node_Valid (SRec.Sem_Inst_From) then
                     declare
                        Tmpl_Decl : constant Node_Id :=
                          Get_Node (SRec.Sem_Inst_From).Sem_Decl;
                     begin
                        if Node_Valid (Tmpl_Decl)
                          and then Get_Node (Tmpl_Decl).Is_Part_Of_Inherited
                          and then Node_Valid (Get_Node (Tmpl_Decl).Sem_Decl)
                        then
                           declare
                              Has_Untagged_Formal : Boolean := False;
                              TFs                 : Formal_Vecs.Vector;
                           begin
                              Flatten_Formals (S, Subp_Params (Tmpl_Decl), TFs);
                              for It_127 in 1 .. Natural (Formal_Vecs.Length (TFs)) loop
                                 declare
                                    FE : constant Formal_Param := Formal_Vecs.Element (TFs, It_127);
                                 begin
                                    if Node_Valid (FE.Param_Type) then
                                       declare
                                          BT : constant Node_Id := Base_Type_Decl (FE.Param_Type);
                                       begin
                                          if Node_Valid (BT)
                                            and then Get_Node (BT).Decl_Kind = A_Formal_Type_Declaration
                                            and then not Is_Tagged (BT)
                                          then
                                             Has_Untagged_Formal := True;
                                             exit;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end loop;
                              if Has_Untagged_Formal then
                                 declare
                                    Anc : Node_Id := Tmpl_Decl;
                                 begin
                                    for Step in 1 .. 16 loop
                                       exit when not Node_Valid (Anc);
                                       if Get_Node (Anc).Is_Part_Of_Inherited
                                         and then Node_Valid (Get_Node (Anc).Sem_Decl)
                                       then
                                          Anc := Get_Node (Anc).Sem_Decl;
                                       else
                                          exit;
                                       end if;
                                    end loop;
                                    if Node_Valid (Anc) and then Node_Valid (First_Def_Name (Anc)) then
                                       Anc_Mode_Override := Anc;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
                  -- Resolve prefix if selected component
                  if CR.Expr_Kind = A_Selected_Component then
                     declare
                        Owner : constant Node_Id := Try_Resolve_Scope_Prefix (S, CR.C1);
                     begin
                        if Node_Valid (Owner) then
                           Set_Name_Sem (CR.C1, First_Def_Name (Owner), Owner);
                        else
                           Resolve_Expr (S, CR.C1, Nil_Node_Id);
                        end if;
                     end;
                  end if;

                  Set_Name_Sem (Called, Win_Def, Win_Decl);

                  if Is_Entry_Decl (Win_Decl) then
                     SRec.Stmt_Kind := An_Entry_Call_Statement;
                  else
                     SRec.Stmt_Kind := A_Procedure_Call_Statement;
                  end if;
                  SRec.Sem_Def  := Win_Def;
                  SRec.Sem_Decl := Win_Decl;
                  Set_Node (Stmt, SRec);

                  Flatten_Formals (S, Subp_Params (Win_Decl), Formals);
                  if Node_Valid (Anc_Mode_Override) then
                     declare
                        Anc_Fs : Formal_Vecs.Vector;
                     begin
                        Flatten_Formals (S, Subp_Params (Anc_Mode_Override), Anc_Fs);
                        for FI in 1 .. Natural'Min (Natural (Formal_Vecs.Length (Formals)), Natural (Formal_Vecs.Length (Anc_Fs))) loop
                           declare
                              FE : Formal_Param := Formal_Vecs.Element (Formals, FI);
                           begin
                              FE.Mode := Formal_Vecs.Element (Anc_Fs, FI).Mode;
                              Formal_Vecs.Replace_Element (Formals, FI, FE);
                           end;
                        end loop;
                     end;
                     Win_Decl := Anc_Mode_Override;
                     Win_Def  := First_Def_Name (Anc_Mode_Override);
                     Set_Name_Sem (Called, Win_Def, Win_Decl);
                     SRec.Sem_Def  := Win_Def;
                     SRec.Sem_Decl := Win_Decl;
                     Set_Node (Stmt, SRec);
                  end if;
                  Bind_And_Check_Call_Args
                    (S, Stmt, Win_Decl, Formals, Params,
                     Check_Disp => Is_Callable_Procedure_Decl (Win_Decl));
                  return;
               end;
            end if;
         end;

         -- Case 4: Access-to-procedure call (e.g. Proc_Ptr(X); or Proc_Ptr.all(X); or Arr(I)(X);)
         declare
            P_T : Node_Id;
         begin
            if CR.Expr_Kind = An_Explicit_Dereference then
               P_T := Resolve_Expr (S, CR.C1, Nil_Node_Id);
            else
               P_T := Resolve_Expr (S, Called, Nil_Node_Id);
            end if;

            if Node_Valid (P_T) and then Is_Access_To_Subprogram (P_T) then
               declare
                  FT : constant Node_Id := Full_Type_Decl (P_T);
                  Is_Proc_Acc : Boolean := False;
               begin
                  if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2) then
                     Is_Proc_Acc := (Get_Node (Get_Node (FT).C2).Access_Type_Kind = An_Access_To_Procedure or else Get_Node (Get_Node (FT).C2).Access_Type_Kind = An_Access_To_Protected_Procedure);
                  end if;
                  if Is_Proc_Acc then
                     declare
                        Formals : Formal_Vecs.Vector;
                     begin
                        Flatten_Formals (S, Subp_Params (P_T), Formals);
                        if not Try_Match_Args_To_Formals (S, Params, Formals) then
                           Sem_Error (S, Stmt, "arguments do not match access-to-procedure profile");
                        else
                           Bind_And_Check_Call_Args
                             (S, Stmt, P_T, Formals, Params, Check_Disp => False);
                        end if;
                        return;
                     end;
                  end if;
               end;
            end if;
         end;

         Sem_Error (S, Stmt, "no matching procedure or entry for call statement");
      end;
   end Resolve_Call_Stmt;

end A95_Sem.Exprs;
