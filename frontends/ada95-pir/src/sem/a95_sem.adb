-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Conformant Ada 95 (ISO/IEC 8652:1995) semantic analyzer & legality checker.
-- Top-level lifecycle, predefined package Standard (RM Annex A.1), library
-- unit loader (Ensure_Library_Unit), and compilation unit driver (Analyze_Unit).

with A95_OS;
with A95_Lib;
with A95_Parser;
with A95_Sem.Decls;
with A95_Sem.Exprs;
with A95_Sem.Generics;
with A95_Sem.Scopes;
with A95_Sem.Types;
with Asis; use Asis;

with A95_Containers;

package body A95_Sem is

   use type A95_Diag.Diag_Bag_Access;

   -- =========================================================================
   -- Sem_Info Side-Table Accessors
   -- =========================================================================

   function Has_Sem (N : Node_Id) return Boolean is
   begin
      return Node_Valid (N) and then Get_Node (N).Sem_Info /= Nil_Sem_Id;
   end Has_Sem;

   function Get_Sem (S : Sem_Context; N : Node_Id) return Sem_Info_Rec is
      Empty : Sem_Info_Rec;
   begin
      if not Node_Valid (N) then
         return Empty;
      end if;
      declare
         Id : constant Sem_Id := Get_Node (N).Sem_Info;
      begin
         if Id = Nil_Sem_Id or else Natural (Id) > Natural (Sem_Info_Vecs.Length (S.Sem_Table)) then
            return Empty;
         end if;
         return Sem_Info_Vecs.Element (S.Sem_Table, Positive (Id));
      end;
   end Get_Sem;

   function Ensure_Sem (S : Sem_Context; N : Node_Id) return Sem_Id is
   begin
      if not Node_Valid (N) then
         return Nil_Sem_Id;
      end if;
      declare
         Rec : Node_Rec := Get_Node (N);
      begin
         if Rec.Sem_Info /= Nil_Sem_Id
           and then Natural (Rec.Sem_Info) <= Natural (Sem_Info_Vecs.Length (S.Sem_Table))
         then
            return Rec.Sem_Info;
         end if;
         declare
            Empty  : Sem_Info_Rec;
            New_Id : Sem_Id;
         begin
            Sem_Info_Vecs.Append (S.Sem_Table, Empty);
            New_Id := Sem_Id (Natural (Sem_Info_Vecs.Length (S.Sem_Table)));
            Rec.Sem_Info := New_Id;
            Set_Node (N, Rec);
            return New_Id;
         end;
      end;
   end Ensure_Sem;

   procedure Set_Sem (S : Sem_Context; Id : Sem_Id; Info : Sem_Info_Rec) is
   begin
      if Id /= Nil_Sem_Id and then Natural (Id) <= Natural (Sem_Info_Vecs.Length (S.Sem_Table)) then
         Sem_Info_Vecs.Replace_Element (S.Sem_Table, Positive (Id), Info);
      end if;
   end Set_Sem;

   procedure Put_Sem (S : Sem_Context; N : Node_Id; Info : Sem_Info_Rec) is
      Id : constant Sem_Id := Ensure_Sem (S, N);
   begin
      Set_Sem (S, Id, Info);
   end Put_Sem;

   -- =========================================================================
   -- Diagnostic Helpers
   -- =========================================================================

   procedure Sem_Error (S : Sem_Context; Sp : Source_Span; Msg : String) is
   begin
      if S.Diags /= null then
         A95_Diag.Error (S.Diags.all, To_String (S.Cur_File), Sp, Msg);
      end if;
   end Sem_Error;

   procedure Sem_Error (S : Sem_Context; N : Node_Id; Msg : String) is
      Sp : Source_Span := Nil_Source_Span;
   begin
      if Node_Valid (N) then
         Sp := Get_Node (N).Span;
      end if;
      Sem_Error (S, Sp, Msg);
   end Sem_Error;

   procedure Sem_Warn (S : Sem_Context; N : Node_Id; Msg : String) is
      Sp : Source_Span := Nil_Source_Span;
   begin
      if Node_Valid (N) then
         Sp := Get_Node (N).Span;
      end if;
      if S.Diags /= null then
         A95_Diag.Warning (S.Diags.all, To_String (S.Cur_File), Sp, Msg);
      end if;
   end Sem_Warn;

   -- =========================================================================
   -- Declaration / Defining Name Utilities
   -- =========================================================================

   function First_Def_Name (Decl : Node_Id) return Node_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Decl) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Decl);
      if Rec.Elem_Kind = A_Defining_Name then
         return Decl;
      end if;
      if List_Length (Rec.L1) >= 1 then
         return List_Item (Rec.L1, 1);
      end if;
      return Nil_Node_Id;
   end First_Def_Name;

   function Decl_Of_Def_Name (Def : Node_Id) return Node_Id is
      Rec : Node_Rec;
      Cur : Node_Id;
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Def);
      if Rec.Elem_Kind = A_Declaration then
         return Def;
      end if;
      if Rec.Elem_Kind = A_Defining_Name then
         Cur := Rec.Parent;
         while Node_Valid (Cur) and then Get_Node (Cur).Elem_Kind = A_Defining_Name loop
            Cur := Get_Node (Cur).Parent;
         end loop;
         if Node_Valid (Cur) and then Get_Node (Cur).Elem_Kind = A_Declaration then
            return Cur;
         end if;
         if Node_Valid (Rec.Sem_Decl) then
            return Rec.Sem_Decl;
         end if;
      end if;
      return Nil_Node_Id;
   end Decl_Of_Def_Name;

   function Simple_Name (N : Node_Id) return Name_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (N) then
         return Nil_Name_Id;
      end if;
      Rec := Get_Node (N);
      if Rec.Elem_Kind = A_Defining_Name
        and then Rec.Def_Name_Kind = A_Defining_Expanded_Name
        and then Node_Valid (Rec.C2)
      then
         return Get_Node (Rec.C2).Name;
      elsif Rec.Elem_Kind = An_Expression
        and then Rec.Expr_Kind = A_Selected_Component
        and then Node_Valid (Rec.C2)
      then
         return Get_Node (Rec.C2).Name;
      elsif Rec.Elem_Kind = A_Declaration then
         declare
            F : constant Node_Id := First_Def_Name (N);
         begin
            if Node_Valid (F) then
               return Simple_Name (F);
            end if;
         end;
      end if;
      return Rec.Name;
   end Simple_Name;

   function Simple_Name (N : Node_Id) return String is
      Id : constant Name_Id := Simple_Name (N);
   begin
      return Name_Text (Id);
   end Simple_Name;

   function Same_Name (A, B : Name_Id) return Boolean is
   begin
      if A = Nil_Name_Id or else B = Nil_Name_Id then
         return False;
      end if;
      if A = B then
         return True;
      end if;
      return To_Lower (Name_Text (A)) = To_Lower (Name_Text (B));
   end Same_Name;

   function Same_Name (A, B : Node_Id) return Boolean is
   begin
      return Same_Name (Simple_Name (A), Simple_Name (B));
   end Same_Name;

   function Trait_Is_Abstract (TK : Asis.Trait_Kinds) return Boolean is
   begin
      return (TK = An_Abstract_Trait or else TK = An_Abstract_Private_Trait or else TK = An_Abstract_Limited_Trait or else TK = An_Abstract_Limited_Private_Trait);
   end Trait_Is_Abstract;

   function Trait_Is_Limited (TK : Asis.Trait_Kinds) return Boolean is
   begin
      return (TK = A_Limited_Trait or else TK = A_Limited_Private_Trait or else TK = An_Abstract_Limited_Trait or else TK = An_Abstract_Limited_Private_Trait);
   end Trait_Is_Limited;

   function Expr_Has_Uncompleted_Deferred_Const
     (E     : Node_Id;
      Depth : Natural := 0) return Boolean
   is
      NR : Node_Rec;
   begin
      if not Node_Valid (E) or else Depth > 64 then
         return False;
      end if;
      NR := Get_Node (E);
      if NR.Elem_Kind = An_Expression then
         declare
            DC_Decl : Node_Id := Nil_Node_Id;
            DC_Def  : constant Node_Id := NR.Sem_Def;
         begin
            if Node_Valid (NR.Sem_Decl) then
               DC_Decl := NR.Sem_Decl;
            elsif Node_Valid (NR.Sem_Def) then
               DC_Decl := Decl_Of_Def_Name (NR.Sem_Def);
            end if;
            if Node_Valid (DC_Decl)
              and then Get_Node (DC_Decl).Decl_Kind = A_Deferred_Constant_Declaration
            then
               if Node_Valid (DC_Def) and then Node_Valid (Get_Node (DC_Def).Sem_Body) then
                  null;
               elsif List_Length (Get_Node (DC_Decl).L1) <= 1
                 and then Node_Valid (Get_Node (DC_Decl).Sem_Body)
               then
                  null;
               else
                  return True;
               end if;
            end if;
         end;
      end if;

      if Expr_Has_Uncompleted_Deferred_Const (NR.C1, Depth + 1)
        or else Expr_Has_Uncompleted_Deferred_Const (NR.C2, Depth + 1)
        or else Expr_Has_Uncompleted_Deferred_Const (NR.C3, Depth + 1)
      then
         return True;
      end if;

      for I in 1 .. List_Length (NR.L1) loop
         if Expr_Has_Uncompleted_Deferred_Const (List_Item (NR.L1, I), Depth + 1) then
            return True;
         end if;
      end loop;
      for I in 1 .. List_Length (NR.L2) loop
         if Expr_Has_Uncompleted_Deferred_Const (List_Item (NR.L2, I), Depth + 1) then
            return True;
         end if;
      end loop;
      return False;
   end Expr_Has_Uncompleted_Deferred_Const;

   function Expr_Has_Uncompleted_Deferred_Const
     (S : Sem_Context;
      E : Node_Id) return Boolean
   is
      pragma Unreferenced (S);
   begin
      return Expr_Has_Uncompleted_Deferred_Const (E, 0);
   end Expr_Has_Uncompleted_Deferred_Const;

   function Entity_Convention
     (S    : Sem_Context;
      Decl : Node_Id) return Convention_Kind
   is
      Cur : Node_Id := Decl;

      function Is_Unchecked_Intrinsic_Unit (N : Node_Id) return Boolean is
         U : Unit_Id;
      begin
         if not Node_Valid (N) then
            return False;
         end if;
         U := Get_Node (N).Unit;
         if Unit_Valid (U) then
            declare
               FN : constant String := To_Lower (To_String (Get_Unit (U).Full_Name));
            begin
               if FN = "ada.unchecked_conversion"
                 or else FN = "unchecked_conversion"
                 or else FN = "ada.unchecked_deallocation"
                 or else FN = "unchecked_deallocation"
               then
                  return True;
               end if;
            end;
         end if;
         return False;
      end Is_Unchecked_Intrinsic_Unit;

      function Is_Tagged_Predef_Eq (N : Node_Id) return Boolean is
         R   : constant Node_Rec := Get_Node (N);
         Def : constant Node_Id  := First_Def_Name (N);
      begin
         if R.Decl_Kind /= A_Function_Declaration
           or else List_Length (R.L2) /= 2
           or else not Node_Valid (Def)
         then
            return False;
         end if;
         if Get_Node (Def).Op_Kind /= An_Equal_Operator
           and then Name_Text (Get_Node (Def).Name) /= """="""
         then
            return False;
         end if;
         declare
            P1 : constant Node_Id := List_Item (R.L2, 1);
            PT : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (P1) then
               PT := Get_Node (P1).Sem_Type;
            end if;
            return Node_Valid (PT) and then A95_Sem.Types.Is_Tagged (PT);
         end;
      end Is_Tagged_Predef_Eq;
   begin
      if not Node_Valid (Cur) then
         return Conv_Ada;
      end if;

      -- Normalize defining name or access-to-subprogram type definition to owning declaration
      if Get_Node (Cur).Elem_Kind = A_Defining_Name then
         Cur := Decl_Of_Def_Name (Cur);
      elsif Get_Node (Cur).Elem_Kind = A_Definition
        and then Node_Valid (Get_Node (Cur).Parent)
      then
         Cur := Get_Node (Cur).Parent;
      end if;

      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         if Has_Sem (Cur) then
            declare
               C : constant Convention_Kind := Get_Sem (S, Cur).Convention;
            begin
               if C /= Conv_Ada then
                  return C;
               end if;
            end;
         end if;

         declare
            Rec : constant Node_Rec := Get_Node (Cur);
         begin
            if Rec.Is_Predefined then
               -- RM 6.3.1(10): Predefined "=" on a tagged type is a dispatching
               -- operation and therefore has convention Ada; all other predefined
               -- operators have convention Intrinsic.
               if Is_Tagged_Predef_Eq (Cur) then
                  return Conv_Ada;
               end if;
               return Conv_Intrinsic;
            end if;

            exit when Rec.Elem_Kind /= A_Declaration;

            -- Synthesized generic formal subprogram alias retains the formal's convention
            if Rec.Is_Part_Of_Instance
              and then Node_Valid (Rec.Sem_Inst_From)
              and then (Get_Node (Rec.Sem_Inst_From).Decl_Kind = A_Formal_Procedure_Declaration or else Get_Node (Rec.Sem_Inst_From).Decl_Kind = A_Formal_Function_Declaration)
            then
               Cur := Rec.Sem_Inst_From;
            elsif (Rec.Decl_Kind = A_Procedure_Instantiation or else Rec.Decl_Kind = A_Function_Instantiation)
            then
               -- Check the instantiated generic template (and Unchecked_Conversion/Deallocation)
               declare
                  Tmpl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Rec.Sem_Decl) then
                     if Has_Sem (Rec.Sem_Decl)
                       and then Get_Sem (S, Rec.Sem_Decl).Convention /= Conv_Ada
                     then
                        return Get_Sem (S, Rec.Sem_Decl).Convention;
                     end if;
                     Tmpl := Get_Node (Rec.Sem_Decl).Sem_Inst_From;
                  end if;
                  if not Node_Valid (Tmpl) and then Node_Valid (Rec.Sem_Inst_From) then
                     Tmpl := Rec.Sem_Inst_From;
                  end if;
                  if not Node_Valid (Tmpl) and then Node_Valid (Rec.Sem_Extra) then
                     Tmpl := Rec.Sem_Extra;
                  end if;
                  if Node_Valid (Tmpl) then
                     if Is_Unchecked_Intrinsic_Unit (Tmpl) then
                        return Conv_Intrinsic;
                     end if;
                     if Tmpl /= Cur then
                        Cur := Tmpl;
                     else
                        exit;
                     end if;
                  else
                     exit;
                  end if;
               end;
            elsif (Rec.Decl_Kind = A_Generic_Procedure_Declaration or else Rec.Decl_Kind = A_Generic_Function_Declaration)
            then
               if Is_Unchecked_Intrinsic_Unit (Cur) then
                  return Conv_Intrinsic;
               end if;
               exit;
            elsif (Rec.Decl_Kind = A_Generic_Procedure_Renaming_Declaration or else Rec.Decl_Kind = A_Generic_Function_Renaming_Declaration)
            then
               if Is_Unchecked_Intrinsic_Unit (Cur) then
                  return Conv_Intrinsic;
               end if;
               if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                  Cur := Rec.Sem_Decl;
               else
                  exit;
               end if;
            elsif (Rec.Decl_Kind = A_Procedure_Renaming_Declaration or else Rec.Decl_Kind = A_Function_Renaming_Declaration)
            then
               -- Renaming-as-body keeps the spec's convention; renaming-as-declaration
               -- inherits the convention of the renamed view (RM 6.3.1(10)).
               if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                  Cur := Rec.Sem_Decl;
               elsif Node_Valid (Rec.Sem_Extra) and then Rec.Sem_Extra /= Cur then
                  if Node_Valid (Rec.C2)
                    and then Get_Node (Rec.C2).Expr_Kind = An_Attribute_Reference
                  then
                     return Conv_Intrinsic;
                  end if;
                  Cur := Rec.Sem_Extra;
               else
                  -- Check if this is an in-progress renaming-as-body registered in Subp_Bodies
                  declare
                     Pos   : Node_Node_Maps.Cursor := Node_Node_Maps.First (S.Subp_Bodies);
                     Found : Node_Id := Nil_Node_Id;
                  begin
                     while Node_Node_Maps.Has_Element (Pos) loop
                        if Node_Node_Maps.Element (Pos) = Cur then
                           Found := Node_Node_Maps.Key (Pos);
                           exit;
                        end if;
                        Node_Node_Maps.Next (Pos);
                     end loop;
                     if Node_Valid (Found) and then Found /= Cur then
                        Cur := Found;
                     else
                        exit;
                     end if;
                  end;
               end if;
            elsif (Rec.Decl_Kind = A_Procedure_Body_Declaration or else Rec.Decl_Kind = A_Function_Body_Declaration or else Rec.Decl_Kind = A_Procedure_Body_Stub or else Rec.Decl_Kind = A_Function_Body_Stub)
            then
               if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                  Cur := Rec.Sem_Decl;
               else
                  exit;
               end if;
            elsif Rec.Is_Part_Of_Inherited
              and then Node_Valid (Rec.Sem_Decl)
              and then Rec.Sem_Decl /= Cur
            then
               Cur := Rec.Sem_Decl;
            elsif (Rec.Decl_Kind = A_Procedure_Declaration or else Rec.Decl_Kind = A_Function_Declaration)
              and then Rec.Is_Part_Of_Instance
              and then Node_Valid (Rec.Sem_Inst_From)
              and then Rec.Sem_Inst_From /= Cur
            then
               if Is_Unchecked_Intrinsic_Unit (Rec.Sem_Inst_From) then
                  return Conv_Intrinsic;
               end if;
               Cur := Rec.Sem_Inst_From;
            else
               exit;
            end if;
         end;
      end loop;

      return Conv_Ada;
   end Entity_Convention;

   procedure Add_Interval
     (Set      : in out Discrete_Interval_Set;
      Lo       : A95_Univ.Big_Int;
      Hi       : A95_Univ.Big_Int;
      Overlaps : out Boolean;
      Node     : Node_Id := Nil_Node_Id)
   is
      use type A95_Univ.Big_Int;
   begin
      Overlaps := False;
      -- Null range (Lo > Hi) covers no values and cannot conflict
      if Lo > Hi then
         return;
      end if;

      for I in Discrete_Interval_Vecs.First_Index (Set.Items) .. Discrete_Interval_Vecs.Last_Index (Set.Items) loop
         declare
            Existing : constant Discrete_Interval := Discrete_Interval_Vecs.Element (Set.Items, I);
         begin
            if not (Hi < Existing.Lo or else Lo > Existing.Hi) then
               Overlaps := True;
               return;
            end if;
         end;
      end loop;

      Discrete_Interval_Vecs.Append (Set.Items, (Lo => Lo, Hi => Hi, Node => Node));
   end Add_Interval;

   function Covers_Range
     (Set    : Discrete_Interval_Set;
      Exp_Lo : A95_Univ.Big_Int;
      Exp_Hi : A95_Univ.Big_Int) return Boolean
   is
      use type A95_Univ.Big_Int;
      Sorted : Discrete_Interval_Vecs.Vector;
      Cur_Lo : A95_Univ.Big_Int;
      Cur_Hi : A95_Univ.Big_Int;
   begin
      if Exp_Lo > Exp_Hi then
         return True;
      end if;
      Discrete_Interval_Vecs.Copy_Vector (Sorted, Set.Items);
      if Discrete_Interval_Vecs.Is_Empty (Sorted) then
         return False;
      end if;

      -- Insertion sort by Lo
      for I in 2 .. Natural (Discrete_Interval_Vecs.Length (Sorted)) loop
         declare
            Key : constant Discrete_Interval := Discrete_Interval_Vecs.Element (Sorted, I);
            J   : Integer := I - 1;
         begin
            while J >= 1 and then Discrete_Interval_Vecs.Element (Sorted, J).Lo > Key.Lo loop
               Discrete_Interval_Vecs.Replace_Element (Sorted, J + 1, Discrete_Interval_Vecs.Element (Sorted, J));
               J := J - 1;
            end loop;
            Discrete_Interval_Vecs.Replace_Element (Sorted, J + 1, Key);
         end;
      end loop;

      -- Merge contiguous/overlapping intervals and check coverage of [Exp_Lo .. Exp_Hi]
      Cur_Lo := Discrete_Interval_Vecs.Element (Sorted, 1).Lo;
      Cur_Hi := Discrete_Interval_Vecs.Element (Sorted, 1).Hi;
      for I in 2 .. Natural (Discrete_Interval_Vecs.Length (Sorted)) loop
         declare
            Item : constant Discrete_Interval := Discrete_Interval_Vecs.Element (Sorted, I);
         begin
            if Item.Lo <= Cur_Hi + A95_Univ.One then
               if Item.Hi > Cur_Hi then
                  Cur_Hi := Item.Hi;
               end if;
            else
               if Cur_Lo <= Exp_Lo and then Cur_Hi >= Exp_Hi then
                  return True;
               end if;
               Cur_Lo := Item.Lo;
               Cur_Hi := Item.Hi;
            end if;
         end;
      end loop;

      return Cur_Lo <= Exp_Lo and then Cur_Hi >= Exp_Hi;
   end Covers_Range;

   -- =========================================================================
   -- Per-Type Representation Clause Lookups (RM 13.4, 13.5.1, 13.6)
   -- =========================================================================

   function Next_Type_Ancestor (Cur : Node_Id) return Node_Id is
      Rec : Node_Rec;
      Def : Node_Id;
      Nxt : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Cur);
      if Rec.Elem_Kind /= A_Declaration then
         return Nil_Node_Id;
      end if;

      -- 1. Unwind partial view (incomplete / private / private-extension) to completion
      if (Rec.Decl_Kind = An_Incomplete_Type_Declaration or else Rec.Decl_Kind = A_Private_Type_Declaration or else Rec.Decl_Kind = A_Private_Extension_Declaration)
      then
         if Node_Valid (Rec.Sem_Body) and then Rec.Sem_Body /= Cur then
            return Rec.Sem_Body;
         elsif Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
            return Rec.Sem_Decl;
         end if;
      end if;

      -- 2. Unwind subtype to its parent subtype/type
      if Rec.Decl_Kind = A_Subtype_Declaration then
         if Node_Valid (Rec.C2) then
            declare
               VR : constant Node_Rec := Get_Node (Rec.C2);
            begin
               if VR.Def_Kind = A_Subtype_Indication and then Node_Valid (VR.C1) then
                  Nxt := Get_Node (VR.C1).Sem_Decl;
                  if not Node_Valid (Nxt) then
                     Nxt := Get_Node (VR.C1).Sem_Type;
                  end if;
               end if;
               if not Node_Valid (Nxt) and then Node_Valid (VR.Sem_Type) then
                  Nxt := VR.Sem_Type;
               end if;
            end;
         end if;
         if not Node_Valid (Nxt)
           and then Node_Valid (Rec.Sem_Type)
           and then Rec.Sem_Type /= Cur
         then
            Nxt := Rec.Sem_Type;
         end if;
         if not Node_Valid (Nxt)
           and then Node_Valid (Rec.Sem_Base_Type)
           and then Rec.Sem_Base_Type /= Cur
         then
            Nxt := Rec.Sem_Base_Type;
         end if;
         if Node_Valid (Nxt) and then Nxt /= Cur then
            return Nxt;
         end if;
         return Nil_Node_Id;
      end if;

      -- 3. Walk derived type parent
      Def := Rec.C2;
      if Node_Valid (Def) then
         declare
            DR : constant Node_Rec := Get_Node (Def);
         begin
            if (DR.Def_Kind = A_Type_Definition
                and then (DR.Type_Kind = A_Derived_Type_Definition or else DR.Type_Kind = A_Derived_Record_Extension_Definition))
              or else DR.Def_Kind = A_Private_Extension_Definition
              or else (DR.Def_Kind = A_Formal_Type_Definition
                       and then DR.Formal_Type_Kind = A_Formal_Derived_Type_Definition)
            then
               if Node_Valid (DR.C1) then
                  declare
                     C1R : constant Node_Rec := Get_Node (DR.C1);
                  begin
                     if C1R.Elem_Kind = A_Definition
                       and then C1R.Def_Kind = A_Subtype_Indication
                     then
                        if Node_Valid (C1R.C1) then
                           Nxt := Get_Node (C1R.C1).Sem_Decl;
                           if not Node_Valid (Nxt) then
                              Nxt := Get_Node (C1R.C1).Sem_Type;
                           end if;
                        end if;
                        if not Node_Valid (Nxt) then
                           Nxt := C1R.Sem_Type;
                        end if;
                     else
                        Nxt := C1R.Sem_Decl;
                        if not Node_Valid (Nxt) then
                           Nxt := C1R.Sem_Type;
                        end if;
                     end if;
                  end;
               end if;
               if not Node_Valid (Nxt) then
                  Nxt := DR.Sem_Type;
               end if;
               if not Node_Valid (Nxt) then
                  Nxt := DR.Sem_Base_Type;
               end if;
               if Node_Valid (Nxt) and then Nxt /= Cur then
                  return Nxt;
               end if;
            end if;
         end;
      end if;

      if Node_Valid (Rec.Sem_Base_Type) and then Rec.Sem_Base_Type /= Cur then
         return Rec.Sem_Base_Type;
      end if;

      return Nil_Node_Id;
   end Next_Type_Ancestor;

   procedure Find_Comp_Clause
     (S        : Sem_Context;
      Rec_Type : Node_Id;
      Comp_Def : Node_Id;
      Found    : out Boolean;
      Clause   : out Comp_Clause_Rec)
   is
      Cur     : Node_Id := Rec_Type;
      Visited : Node_Sets.Set;
   begin
      Found  := False;
      Clause := (Comp_Def  => Nil_Node_Id,
                 Pos_Bytes => 0,
                 First_Bit => 0,
                 Last_Bit  => 0);

      if not Node_Valid (Rec_Type) or else not Node_Valid (Comp_Def) then
         return;
      end if;

      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur) or else Node_Sets.Contains (Visited, Cur);
         Node_Sets.Include (Visited, Cur);

         if Has_Sem (Cur) then
            declare
               Info : constant Sem_Info_Rec := Get_Sem (S, Cur);
            begin
               for CI in Comp_Clause_Vecs.First_Index (Info.Comp_Clauses) .. Comp_Clause_Vecs.Last_Index (Info.Comp_Clauses) loop
                  declare
                     C : constant Comp_Clause_Rec := Comp_Clause_Vecs.Element (Info.Comp_Clauses, CI);
                  begin
                     if C.Comp_Def = Comp_Def then
                        Found  := True;
                        Clause := C;
                        return;
                     end if;
                  end;
               end loop;
            end;
         end if;

         Cur := Next_Type_Ancestor (Cur);
      end loop;

      -- Fallback: legacy component-level clause if no type-level override exists
      if Has_Sem (Comp_Def) then
         declare
            CInf : constant Sem_Info_Rec := Get_Sem (S, Comp_Def);
         begin
            if CInf.Has_Comp_Clause then
               Found  := True;
               Clause := (Comp_Def  => Comp_Def,
                          Pos_Bytes => CInf.Comp_Pos_Bytes,
                          First_Bit => CInf.Comp_First_Bit,
                          Last_Bit  => CInf.Comp_Last_Bit);
            end if;
         end;
      end if;
   end Find_Comp_Clause;

   procedure Has_Enum_Rep_Val
     (S         : Sem_Context;
      Enum_Type : Node_Id;
      Pos       : Natural;
      Val       : out Integer_64;
      Found     : out Boolean)
   is
      Cur       : Node_Id := Enum_Type;
      Base_Enum : Node_Id := Nil_Node_Id;
      Visited   : Node_Sets.Set;
   begin
      Val   := 0;
      Found := False;
      if not Node_Valid (Enum_Type) then
         return;
      end if;

      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur) or else Node_Sets.Contains (Visited, Cur);
         Node_Sets.Include (Visited, Cur);

         if Has_Sem (Cur) then
            declare
               Info : constant Sem_Info_Rec := Get_Sem (S, Cur);
            begin
               if not I64_Vecs.Is_Empty (Info.Enum_Rep_Vals)
                 and then Pos + 1 <= Natural (I64_Vecs.Length (Info.Enum_Rep_Vals))
               then
                  Val   := I64_Vecs.Element (Info.Enum_Rep_Vals, Pos + 1);
                  Found := True;
                  return;
               end if;
            end;
         end if;

         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind = A_Declaration
              and then CR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (CR.C2)
              and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
              and then Get_Node (CR.C2).Type_Kind = An_Enumeration_Type_Definition
            then
               Base_Enum := Cur;
            end if;
         end;

         Cur := Next_Type_Ancestor (Cur);
      end loop;

      -- Fallback to literal's Has_Enum_Rep on base enumeration type
      if Node_Valid (Base_Enum) then
         declare
            TDef : constant Node_Id := Get_Node (Base_Enum).C2;
            Lits : List_Slice := Empty_Slice;
         begin
            if Node_Valid (TDef) then
               Lits := Get_Node (TDef).L1;
            end if;
            if Pos + 1 <= List_Length (Lits) then
               declare
                  Lit_Spec : constant Node_Id := List_Item (Lits, Pos + 1);
                  Lit_Def  : constant Node_Id := First_Def_Name (Lit_Spec);
               begin
                  if Has_Sem (Lit_Def) and then Get_Sem (S, Lit_Def).Has_Enum_Rep then
                     Val   := Get_Sem (S, Lit_Def).Enum_Rep_Val;
                     Found := True;
                     return;
                  elsif Has_Sem (Lit_Spec) and then Get_Sem (S, Lit_Spec).Has_Enum_Rep then
                     Val   := Get_Sem (S, Lit_Spec).Enum_Rep_Val;
                     Found := True;
                     return;
                  end if;
               end;
            end if;
         end;
      end if;
   end Has_Enum_Rep_Val;

   -- =========================================================================
   -- Predefined Standard Construction Helpers (RM Annex A.1)
   -- =========================================================================

   function Make_Std_Def_Id
     (U        : Unit_Id;
      Img      : String;
      Par_Decl : Node_Id) return Node_Id
   is
      N   : constant Node_Id := New_Node (U, A_Defining_Name);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Def_Name_Kind      := A_Defining_Identifier;
      Rec.Name               := Intern (Img);
      Rec.Parent             := Par_Decl;
      Rec.Sem_Decl           := Par_Decl;
      Rec.Is_Predefined      := True;
      Rec.Is_Part_Of_Implicit := True;
      Set_Node (N, Rec);
      return N;
   end Make_Std_Def_Id;

   function Make_Std_Type_Ref
     (U         : Unit_Id;
      Type_Decl : Node_Id;
      Par       : Node_Id) return Node_Id
   is
      Def : constant Node_Id := First_Def_Name (Type_Decl);
      N   : constant Node_Id := New_Node (U, An_Expression);
      Rec : Node_Rec := Get_Node (N);
   begin
      Rec.Expr_Kind          := An_Identifier;
      if Node_Valid (Def) then
         Rec.Name := Get_Node (Def).Name;
      else
         Rec.Name := Nil_Name_Id;
      end if;
      Rec.Parent             := Par;
      Rec.Sem_Def            := Def;
      Rec.Sem_Decl           := Type_Decl;
      Rec.Sem_Type           := Type_Decl;
      Rec.Is_Predefined      := True;
      Rec.Is_Part_Of_Implicit := True;
      Set_Node (N, Rec);
      return N;
   end Make_Std_Type_Ref;

   function Make_Std_Int_Lit
     (S   : Sem_Context;
      U   : Unit_Id;
      Val : A95_Univ.Big_Int;
      Par : Node_Id) return Node_Id
   is
      N    : constant Node_Id := New_Node (U, An_Expression);
      Rec  : Node_Rec := Get_Node (N);
      Info : Sem_Info_Rec;
   begin
      Rec.Expr_Kind          := An_Integer_Literal;
      Rec.Name               := Intern (A95_Univ.Image (Val));
      Rec.Parent             := Par;
      Rec.Sem_Type           := S.Std.Univ_Int_Decl;
      Rec.Is_Static_Expr     := True;
      Rec.Is_Predefined      := True;
      Rec.Is_Part_Of_Implicit := True;
      Set_Node (N, Rec);

      Info.Has_Static_Val := True;
      Info.Static_Val     := A95_Univ.Make_SV_Int (Val);
      Put_Sem (S, N, Info);
      return N;
   end Make_Std_Int_Lit;

   function Make_Std_Real_Lit
     (S   : Sem_Context;
      U   : Unit_Id;
      Img : String;
      Val : A95_Univ.Univ_Real;
      Par : Node_Id) return Node_Id
   is
      N    : constant Node_Id := New_Node (U, An_Expression);
      Rec  : Node_Rec := Get_Node (N);
      Info : Sem_Info_Rec;
   begin
      Rec.Expr_Kind          := A_Real_Literal;
      Rec.Name               := Intern (Img);
      Rec.Parent             := Par;
      Rec.Sem_Type           := S.Std.Univ_Real_Decl;
      Rec.Is_Static_Expr     := True;
      Rec.Is_Predefined      := True;
      Rec.Is_Part_Of_Implicit := True;
      Set_Node (N, Rec);

      Info.Has_Static_Val := True;
      Info.Static_Val     := A95_Univ.Make_SV_Real (Val);
      Put_Sem (S, N, Info);
      return N;
   end Make_Std_Real_Lit;

   function Empty_Sem_Info return Sem_Info_Rec is
      Info : Sem_Info_Rec;
   begin
      return Info;
   end Empty_Sem_Info;

   procedure Finish_Std_Type_Decl
     (S          : Sem_Context;
      Std_Pkg    : Node_Id;
      Decl       : Node_Id;
      Def        : Node_Id;
      TDef       : Node_Id;
      Name_Img   : String;
      Decl_Kind  : Declaration_Kinds := An_Ordinary_Type_Declaration;
      Base_Decl  : Node_Id := Nil_Node_Id;
      Is_Static  : Boolean := True;
      Size_Bits  : Natural := 0;
      Align_B    : Natural := 0;
      Extra_Info : Sem_Info_Rec := Empty_Sem_Info;
      Put_Info   : Boolean := True;
      Enter_Name : Boolean := True)
   is
      BType : Node_Id := Decl;
      FRec  : Node_Rec := Get_Node (Def);
      DRec  : Node_Rec := Get_Node (Decl);
      Info  : Sem_Info_Rec := Extra_Info;
   begin
      if Node_Valid (Base_Decl) then
         BType := Base_Decl;
      end if;
      FRec.Sem_Type := Decl;
      FRec.Sem_Decl := Decl;
      Set_Node (Def, FRec);

      DRec.Parent              := Std_Pkg;
      DRec.Decl_Kind           := Decl_Kind;
      DRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
      DRec.Trait_Kind          := An_Ordinary_Trait;
      DRec.Name                := Intern (Name_Img);
      DRec.L1                  := Make_List_1 (Def, Decl);
      DRec.C2                  := TDef;
      DRec.Sem_Type            := BType;
      DRec.Sem_Base_Type       := BType;
      DRec.Sem_Root_Type       := BType;
      DRec.Is_Static_Subtype   := Is_Static;
      DRec.Is_Predefined       := True;
      DRec.Is_Part_Of_Implicit := True;
      Set_Node (Decl, DRec);

      if Put_Info then
         if Size_Bits > 0 then
            Info.Has_Size  := True;
            Info.Size_Bits := Integer_64 (Size_Bits);
         end if;
         if Align_B > 0 then
            Info.Has_Align   := True;
            Info.Align_Bytes := Integer_64 (Align_B);
         end if;
         Put_Sem (S, Decl, Info);
      end if;

      if Enter_Name then
         Scopes.Enter_Decl (S, Def, Check_Homo => False);
      end if;
   end Finish_Std_Type_Decl;

   function Make_Std_Root_Type
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Name_Img  : String;
      RK        : Root_Type_Kinds;
      Size_Bits : Natural;
      Align_B   : Natural) return Node_Id
   is
      Decl : constant Node_Id := New_Node (U, A_Declaration);
      Def  : constant Node_Id := Make_Std_Def_Id (U, Name_Img, Decl);
      TDef : constant Node_Id := New_Node (U, A_Definition);
      TRec : Node_Rec := Get_Node (TDef);
      Info : Sem_Info_Rec;
   begin
      TRec.Parent              := Decl;
      TRec.Def_Kind            := A_Type_Definition;
      TRec.Type_Kind           := A_Root_Type_Definition;
      TRec.Root_Type_Kind      := RK;
      TRec.Sem_Type            := Decl;
      TRec.Is_Predefined       := True;
      TRec.Is_Part_Of_Implicit := True;
      Set_Node (TDef, TRec);

      if RK = A_Root_Integer_Definition then
         Info.Has_Static_Lo := True;
         Info.Has_Static_Hi := True;
         Info.Static_Lo     := A95_Univ.Make_SV_Int (Integer_64'First);
         Info.Static_Hi     := A95_Univ.Make_SV_Int (Integer_64'Last);
      elsif RK = A_Root_Real_Definition then
         Info.Digits_Val    := 15;
         Info.Has_Static_Lo := True;
         Info.Has_Static_Hi := True;
         Info.Static_Lo     := A95_Univ.Make_SV_Real (A95_Univ.From_F64 (-1.7976931348623157E+308));
         Info.Static_Hi     := A95_Univ.Make_SV_Real (A95_Univ.From_F64 (1.7976931348623157E+308));
      end if;

      Finish_Std_Type_Decl
        (S          => S,
         Std_Pkg    => Std_Pkg,
         Decl       => Decl,
         Def        => Def,
         TDef       => TDef,
         Name_Img   => Name_Img,
         Size_Bits  => Size_Bits,
         Align_B    => Align_B,
         Extra_Info => Info,
         Enter_Name => False);
      return Decl;
   end Make_Std_Root_Type;

   function Make_Std_Signed_Int
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Name_Img  : String;
      Lo_Val    : Integer_64;
      Hi_Val    : Integer_64;
      Size_Bits : Natural;
      Align_B   : Natural) return Node_Id
   is
      Decl : constant Node_Id := New_Node (U, A_Declaration);
      Def  : constant Node_Id := Make_Std_Def_Id (U, Name_Img, Decl);
      TDef : constant Node_Id := New_Node (U, A_Definition);
      Rng  : constant Node_Id := New_Node (U, A_Definition);
      Lo_N : constant Node_Id := Make_Std_Int_Lit (S, U, A95_Univ.From_I64 (Lo_Val), Rng);
      Hi_N : constant Node_Id := Make_Std_Int_Lit (S, U, A95_Univ.From_I64 (Hi_Val), Rng);
      TRec : Node_Rec := Get_Node (TDef);
      RRec : Node_Rec := Get_Node (Rng);
      Info : Sem_Info_Rec;
   begin
      RRec.Parent              := TDef;
      RRec.Def_Kind            := A_Constraint;
      RRec.Constraint_Kind     := A_Simple_Expression_Range;
      RRec.C1                  := Lo_N;
      RRec.C2                  := Hi_N;
      RRec.Sem_Type            := Decl;
      RRec.Is_Predefined       := True;
      RRec.Is_Part_Of_Implicit := True;
      Set_Node (Rng, RRec);

      TRec.Parent              := Decl;
      TRec.Def_Kind            := A_Type_Definition;
      TRec.Type_Kind           := A_Signed_Integer_Type_Definition;
      TRec.C1                  := Rng;
      TRec.Sem_Type            := Decl;
      TRec.Is_Predefined       := True;
      TRec.Is_Part_Of_Implicit := True;
      Set_Node (TDef, TRec);

      Info.Has_Static_Lo := True;
      Info.Has_Static_Hi := True;
      Info.Static_Lo     := A95_Univ.Make_SV_Int (Lo_Val);
      Info.Static_Hi     := A95_Univ.Make_SV_Int (Hi_Val);

      Finish_Std_Type_Decl
        (S          => S,
         Std_Pkg    => Std_Pkg,
         Decl       => Decl,
         Def        => Def,
         TDef       => TDef,
         Name_Img   => Name_Img,
         Size_Bits  => Size_Bits,
         Align_B    => Align_B,
         Extra_Info => Info);
      return Decl;
   end Make_Std_Signed_Int;

   function Make_Std_Int_Subtype
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Name_Img  : String;
      Base_Decl : Node_Id;
      Lo_Val    : Integer_64;
      Hi_Val    : Integer_64;
      Size_Bits : Natural;
      Align_B   : Natural) return Node_Id
   is
      Decl : constant Node_Id := New_Node (U, A_Declaration);
      Def  : constant Node_Id := Make_Std_Def_Id (U, Name_Img, Decl);
      Ind  : constant Node_Id := New_Node (U, A_Definition);
      Mark : constant Node_Id := Make_Std_Type_Ref (U, Base_Decl, Ind);
      Rng  : constant Node_Id := New_Node (U, A_Definition);
      Lo_N : constant Node_Id := Make_Std_Int_Lit (S, U, A95_Univ.From_I64 (Lo_Val), Rng);
      Hi_N : constant Node_Id := Make_Std_Int_Lit (S, U, A95_Univ.From_I64 (Hi_Val), Rng);
      IRec : Node_Rec := Get_Node (Ind);
      RRec : Node_Rec := Get_Node (Rng);
      Info : Sem_Info_Rec;
   begin
      RRec.Parent              := Ind;
      RRec.Def_Kind            := A_Constraint;
      RRec.Constraint_Kind     := A_Simple_Expression_Range;
      RRec.C1                  := Lo_N;
      RRec.C2                  := Hi_N;
      RRec.Sem_Type            := Base_Decl;
      RRec.Is_Predefined       := True;
      RRec.Is_Part_Of_Implicit := True;
      Set_Node (Rng, RRec);

      IRec.Parent              := Decl;
      IRec.Def_Kind            := A_Subtype_Indication;
      IRec.C1                  := Mark;
      IRec.C2                  := Rng;
      IRec.Sem_Type            := Base_Decl;
      IRec.Is_Predefined       := True;
      IRec.Is_Part_Of_Implicit := True;
      Set_Node (Ind, IRec);

      Info.Has_Static_Lo := True;
      Info.Has_Static_Hi := True;
      Info.Static_Lo     := A95_Univ.Make_SV_Int (Lo_Val);
      Info.Static_Hi     := A95_Univ.Make_SV_Int (Hi_Val);

      Finish_Std_Type_Decl
        (S          => S,
         Std_Pkg    => Std_Pkg,
         Decl       => Decl,
         Def        => Def,
         TDef       => Ind,
         Name_Img   => Name_Img,
         Decl_Kind  => A_Subtype_Declaration,
         Base_Decl  => Base_Decl,
         Size_Bits  => Size_Bits,
         Align_B    => Align_B,
         Extra_Info => Info);
      return Decl;
   end Make_Std_Int_Subtype;

   function Make_Std_Float
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Name_Img  : String;
      Digits_V  : Positive;
      Max_Val   : IEEE_Float_64;
      Size_Bits : Natural;
      Align_B   : Natural) return Node_Id
   is
      Decl : constant Node_Id := New_Node (U, A_Declaration);
      Def  : constant Node_Id := Make_Std_Def_Id (U, Name_Img, Decl);
      TDef : constant Node_Id := New_Node (U, A_Definition);
      DigN : constant Node_Id :=
        Make_Std_Int_Lit (S, U, A95_Univ.From_I64 (Integer_64 (Digits_V)), TDef);
      TRec : Node_Rec := Get_Node (TDef);
      Info : Sem_Info_Rec;
   begin
      TRec.Parent              := Decl;
      TRec.Def_Kind            := A_Type_Definition;
      TRec.Type_Kind           := A_Floating_Point_Definition;
      TRec.C1                  := DigN;
      TRec.Sem_Type            := Decl;
      TRec.Is_Predefined       := True;
      TRec.Is_Part_Of_Implicit := True;
      Set_Node (TDef, TRec);

      Info.Digits_Val    := Digits_V;
      Info.Has_Static_Lo := True;
      Info.Has_Static_Hi := True;
      Info.Static_Lo     := A95_Univ.Make_SV_Real (A95_Univ.From_F64 (-Max_Val));
      Info.Static_Hi     := A95_Univ.Make_SV_Real (A95_Univ.From_F64 (Max_Val));

      Finish_Std_Type_Decl
        (S          => S,
         Std_Pkg    => Std_Pkg,
         Decl       => Decl,
         Def        => Def,
         TDef       => TDef,
         Name_Img   => Name_Img,
         Size_Bits  => Size_Bits,
         Align_B    => Align_B,
         Extra_Info => Info);
      return Decl;
   end Make_Std_Float;

   function Make_Std_String_Array
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Name_Img  : String;
      Idx_Type  : Node_Id;
      Comp_Type : Node_Id) return Node_Id
   is
      Decl  : constant Node_Id := New_Node (U, A_Declaration);
      Def   : constant Node_Id := Make_Std_Def_Id (U, Name_Img, Decl);
      TDef  : constant Node_Id := New_Node (U, A_Definition);
      Idx_R : constant Node_Id := Make_Std_Type_Ref (U, Idx_Type, TDef);
      CDef  : constant Node_Id := New_Node (U, A_Definition);
      CInd  : constant Node_Id := New_Node (U, A_Definition);
      CMark : constant Node_Id := Make_Std_Type_Ref (U, Comp_Type, CInd);
      TRec  : Node_Rec := Get_Node (TDef);
      CDRec : Node_Rec := Get_Node (CDef);
      CIRec : Node_Rec := Get_Node (CInd);
   begin
      CIRec.Parent              := CDef;
      CIRec.Def_Kind            := A_Subtype_Indication;
      CIRec.C1                  := CMark;
      CIRec.Sem_Type            := Comp_Type;
      CIRec.Is_Predefined       := True;
      CIRec.Is_Part_Of_Implicit := True;
      Set_Node (CInd, CIRec);

      CDRec.Parent              := TDef;
      CDRec.Def_Kind            := A_Component_Definition;
      CDRec.Trait_Kind          := An_Ordinary_Trait;
      CDRec.C1                  := CInd;
      CDRec.Sem_Type            := Comp_Type;
      CDRec.Is_Predefined       := True;
      CDRec.Is_Part_Of_Implicit := True;
      Set_Node (CDef, CDRec);

      TRec.Parent              := Decl;
      TRec.Def_Kind            := A_Type_Definition;
      TRec.Type_Kind           := An_Unconstrained_Array_Definition;
      TRec.L1                  := Make_List_1 (Idx_R, TDef);
      TRec.C1                  := CDef;
      TRec.Sem_Type            := Decl;
      TRec.Is_Predefined       := True;
      TRec.Is_Part_Of_Implicit := True;
      Set_Node (TDef, TRec);

      Finish_Std_Type_Decl
        (S          => S,
         Std_Pkg    => Std_Pkg,
         Decl       => Decl,
         Def        => Def,
         TDef       => TDef,
         Name_Img   => Name_Img,
         Is_Static  => False,
         Put_Info   => False);
      return Decl;
   end Make_Std_String_Array;

   function Make_Std_Param
     (U          : Unit_Id;
      Param_Name : String;
      Param_Type : Node_Id;
      Par_Subp   : Node_Id) return Node_Id
   is
      PDecl : constant Node_Id := New_Node (U, A_Declaration);
      PDef  : constant Node_Id := Make_Std_Def_Id (U, Param_Name, PDecl);
      Mark  : constant Node_Id := Make_Std_Type_Ref (U, Param_Type, PDecl);
      PRec  : Node_Rec := Get_Node (PDecl);
      FRec  : Node_Rec := Get_Node (PDef);
   begin
      FRec.Sem_Type := Param_Type;
      FRec.Sem_Decl := PDecl;
      Set_Node (PDef, FRec);

      PRec.Parent              := Par_Subp;
      PRec.Decl_Kind           := A_Parameter_Specification;
      PRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
      PRec.Trait_Kind          := An_Ordinary_Trait;
      PRec.Mode_Kind           := A_Default_In_Mode;
      PRec.Name                := Intern (Param_Name);
      PRec.L1                  := Make_List_1 (PDef, PDecl);
      PRec.C1                  := Mark;
      PRec.Sem_Type            := Param_Type;
      PRec.Is_Predefined       := True;
      PRec.Is_Part_Of_Implicit := True;
      Set_Node (PDecl, PRec);
      return PDecl;
   end Make_Std_Param;

   procedure Add_Std_Op
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Std_Decls : in out Node_Vecs.Vector;
      Op_Quoted : String;
      Op_K      : Operator_Kinds;
      Left_T    : Node_Id;
      Right_T   : Node_Id;
      Ret_T     : Node_Id)
   is
      FDecl : constant Node_Id := New_Node (U, A_Declaration);
      DefOp : constant Node_Id := New_Node (U, A_Defining_Name);
      PRgt  : constant Node_Id := Make_Std_Param (U, "Right", Right_T, FDecl);
      RetM  : constant Node_Id := Make_Std_Type_Ref (U, Ret_T, FDecl);
      ORec  : Node_Rec := Get_Node (DefOp);
      FRec  : Node_Rec := Get_Node (FDecl);
   begin
      ORec.Parent              := FDecl;
      ORec.Def_Name_Kind       := A_Defining_Operator_Symbol;
      ORec.Op_Kind             := Op_K;
      ORec.Name                := Intern (Op_Quoted);
      ORec.Sem_Decl            := FDecl;
      ORec.Sem_Type            := Ret_T;
      ORec.Is_Predefined       := True;
      ORec.Is_Part_Of_Implicit := True;
      Set_Node (DefOp, ORec);

      FRec.Parent              := Std_Pkg;
      FRec.Decl_Kind           := A_Function_Declaration;
      FRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
      FRec.Trait_Kind          := An_Ordinary_Trait;
      FRec.Op_Kind             := Op_K;
      FRec.Name                := Intern (Op_Quoted);
      FRec.L1                  := Make_List_1 (DefOp, FDecl);
      if Node_Valid (Left_T) then
         FRec.L2 := Make_List_2 (Make_Std_Param (U, "Left", Left_T, FDecl), PRgt, FDecl);
      else
         FRec.L2 := Make_List_1 (PRgt, FDecl);
      end if;
      FRec.C1                  := RetM;
      FRec.Sem_Type            := Ret_T;
      FRec.Is_Predefined       := True;
      FRec.Is_Part_Of_Implicit := True;
      Set_Node (FDecl, FRec);

      Node_Vecs.Append (Std_Decls, FDecl);
      Scopes.Enter_Decl (S, DefOp, Check_Homo => False);
   end Add_Std_Op;

   procedure Add_Relational_Ops
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Std_Decls : in out Node_Vecs.Vector;
      T         : Node_Id;
      Bool_T    : Node_Id)
   is
   begin
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """=""",  An_Equal_Operator,                T, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """/=""", A_Not_Equal_Operator,             T, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """<""",  A_Less_Than_Operator,             T, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """<=""", A_Less_Than_Or_Equal_Operator,    T, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """>""",  A_Greater_Than_Operator,          T, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """>=""", A_Greater_Than_Or_Equal_Operator, T, T, Bool_T);
   end Add_Relational_Ops;

   procedure Add_Int_Ops
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Std_Decls : in out Node_Vecs.Vector;
      T         : Node_Id;
      Exp_T     : Node_Id;
      Bool_T    : Node_Id)
   is
   begin
      Add_Relational_Ops (S, U, Std_Pkg, Std_Decls, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """+""",   A_Plus_Operator,          T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """-""",   A_Minus_Operator,         T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """*""",   A_Multiply_Operator,      T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """/""",   A_Divide_Operator,        T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """mod""", A_Mod_Operator,           T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """rem""", A_Rem_Operator,           T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """**""",  An_Exponentiate_Operator, T,           Exp_T, T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """+""",   A_Unary_Plus_Operator,    Nil_Node_Id, T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """-""",   A_Unary_Minus_Operator,   Nil_Node_Id, T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """abs""", An_Abs_Operator,          Nil_Node_Id, T,     T);
   end Add_Int_Ops;

   procedure Add_Float_Ops
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Std_Decls : in out Node_Vecs.Vector;
      T         : Node_Id;
      Exp_T     : Node_Id;
      Bool_T    : Node_Id)
   is
   begin
      Add_Relational_Ops (S, U, Std_Pkg, Std_Decls, T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """+""",   A_Plus_Operator,          T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """-""",   A_Minus_Operator,         T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """*""",   A_Multiply_Operator,      T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """/""",   A_Divide_Operator,        T,           T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """**""",  An_Exponentiate_Operator, T,           Exp_T, T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """+""",   A_Unary_Plus_Operator,    Nil_Node_Id, T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """-""",   A_Unary_Minus_Operator,   Nil_Node_Id, T,     T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """abs""", An_Abs_Operator,          Nil_Node_Id, T,     T);
   end Add_Float_Ops;

   procedure Add_String_Ops
     (S         : Sem_Context;
      U         : Unit_Id;
      Std_Pkg   : Node_Id;
      Std_Decls : in out Node_Vecs.Vector;
      Str_T     : Node_Id;
      Char_T    : Node_Id;
      Bool_T    : Node_Id)
   is
   begin
      Add_Relational_Ops (S, U, Std_Pkg, Std_Decls, Str_T, Bool_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """&""", A_Concatenate_Operator, Str_T,  Str_T,  Str_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """&""", A_Concatenate_Operator, Str_T,  Char_T, Str_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """&""", A_Concatenate_Operator, Char_T, Str_T,  Str_T);
      Add_Std_Op (S, U, Std_Pkg, Std_Decls, """&""", A_Concatenate_Operator, Char_T, Char_T, Str_T);
   end Add_String_Ops;

   function Make_Std_Exception
     (S       : Sem_Context;
      U       : Unit_Id;
      Std_Pkg : Node_Id;
      Img     : String) return Node_Id
   is
      Decl : constant Node_Id := New_Node (U, A_Declaration);
      Def  : constant Node_Id := Make_Std_Def_Id (U, Img, Decl);
      DRec : Node_Rec := Get_Node (Decl);
   begin
      DRec.Parent              := Std_Pkg;
      DRec.Decl_Kind           := An_Exception_Declaration;
      DRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
      DRec.Name                := Intern (Img);
      DRec.L1                  := Make_List_1 (Def, Decl);
      DRec.Sem_Decl            := Decl;
      DRec.Is_Predefined       := True;
      DRec.Is_Part_Of_Implicit := True;
      Set_Node (Decl, DRec);

      Scopes.Enter_Decl (S, Def, Check_Homo => False);
      return Decl;
   end Make_Std_Exception;

   -- Control character names 0..31 for Character enum definition
   function Ctrl_Char_Name (Code : Natural) return String is
   begin
      case Code is
         when 0   => return "nul";
         when 1   => return "soh";
         when 2   => return "stx";
         when 3   => return "etx";
         when 4   => return "eot";
         when 5   => return "enq";
         when 6   => return "ack";
         when 7   => return "bel";
         when 8   => return "bs";
         when 9   => return "ht";
         when 10  => return "lf";
         when 11  => return "vt";
         when 12  => return "ff";
         when 13  => return "cr";
         when 14  => return "so";
         when 15  => return "si";
         when 16  => return "dle";
         when 17  => return "dc1";
         when 18  => return "dc2";
         when 19  => return "dc3";
         when 20  => return "dc4";
         when 21  => return "nak";
         when 22  => return "syn";
         when 23  => return "etb";
         when 24  => return "can";
         when 25  => return "em";
         when 26  => return "sub";
         when 27  => return "esc";
         when 28  => return "fs";
         when 29  => return "gs";
         when 30  => return "rs";
         when 31  => return "us";
         when 127 => return "del";
         when others =>
            declare
               Img : constant String := Natural'Image (Code);
            begin
               return "reserved_" & Img (Img'First + 1 .. Img'Last);
            end;
      end case;
   end Ctrl_Char_Name;

   function Build_ASCII_Package
     (S          : Sem_Context;
      U          : Unit_Id;
      Std_Pkg    : Node_Id;
      Char_Decl  : Node_Id;
      Char_Defs  : Node_Vecs.Vector) return Node_Id
   is
      Pkg_Decl : constant Node_Id := New_Node (U, A_Declaration);
      Pkg_Def  : constant Node_Id := Make_Std_Def_Id (U, "ASCII", Pkg_Decl);
      Items    : Node_Vecs.Vector;
      PRec     : Node_Rec := Get_Node (Pkg_Decl);

      procedure Add_ASCII_Const (Name_Str : String; Code : Natural) is
         CDecl : constant Node_Id := New_Node (U, A_Declaration);
         CDef  : constant Node_Id := Make_Std_Def_Id (U, Name_Str, CDecl);
         Ind   : constant Node_Id := New_Node (U, A_Definition);
         Mark  : constant Node_Id := Make_Std_Type_Ref (U, Char_Decl, Ind);
         InitE : constant Node_Id := New_Node (U, An_Expression);
         CRec  : Node_Rec := Get_Node (CDecl);
         FRec  : Node_Rec := Get_Node (CDef);
         IRec  : Node_Rec := Get_Node (Ind);
         ERec  : Node_Rec := Get_Node (InitE);
         Info  : Sem_Info_Rec;
         Lit_D : Node_Id := Nil_Node_Id;
      begin
         if Code + 1 <= Natural (Node_Vecs.Length (Char_Defs)) then
            Lit_D := Node_Vecs.Element (Char_Defs, Code + 1);
         end if;
         IRec.Parent              := CDecl;
         IRec.Def_Kind            := A_Subtype_Indication;
         IRec.C1                  := Mark;
         IRec.Sem_Type            := Char_Decl;
         IRec.Is_Predefined       := True;
         IRec.Is_Part_Of_Implicit := True;
         Set_Node (Ind, IRec);

         ERec.Parent              := CDecl;
         if (Code >= 32 and then Code <= 126) then
            ERec.Expr_Kind := A_Character_Literal;
         else
            ERec.Expr_Kind := An_Enumeration_Literal;
         end if;
         if Node_Valid (Lit_D) then
            ERec.Name := Get_Node (Lit_D).Name;
         else
            ERec.Name := Intern (Name_Str);
         end if;
         ERec.Sem_Def             := Lit_D;
         if Node_Valid (Lit_D) then
            ERec.Sem_Decl := Decl_Of_Def_Name (Lit_D);
         else
            ERec.Sem_Decl := Nil_Node_Id;
         end if;
         ERec.Sem_Type            := Char_Decl;
         ERec.Is_Static_Expr      := True;
         ERec.Is_Predefined       := True;
         ERec.Is_Part_Of_Implicit := True;
         Set_Node (InitE, ERec);

         FRec.Sem_Type := Char_Decl;
         FRec.Sem_Decl := CDecl;
         FRec.Is_Constant := True;
         Set_Node (CDef, FRec);

         CRec.Parent              := Pkg_Decl;
         CRec.Decl_Kind           := A_Constant_Declaration;
         CRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
         CRec.Trait_Kind          := An_Ordinary_Trait;
         CRec.Name                := Intern (Name_Str);
         CRec.L1                  := Make_List_1 (CDef, CDecl);
         CRec.C1                  := Ind;
         CRec.C2                  := InitE;
         CRec.Sem_Type            := Char_Decl;
         CRec.Is_Constant         := True;
         CRec.Is_Static_Expr      := True;
         CRec.Is_Predefined       := True;
         CRec.Is_Part_Of_Implicit := True;
         Set_Node (CDecl, CRec);

         Info.Has_Static_Val := True;
         Info.Static_Val     := A95_Univ.Make_SV_Enum (Integer_64 (Code));
         Put_Sem (S, InitE, Info);
         Put_Sem (S, CDecl, Info);
         Put_Sem (S, CDef, Info);

         Node_Vecs.Append (Items, CDecl);
         Scopes.Enter_Decl (S, CDef, Check_Homo => False);
      end Add_ASCII_Const;

   begin
      Scopes.Push_Scope (S, SK_Package_Vis, Owner => Pkg_Decl);

      -- Control characters (RM J.5)
      Add_ASCII_Const ("NUL", 0);
      Add_ASCII_Const ("SOH", 1);
      Add_ASCII_Const ("STX", 2);
      Add_ASCII_Const ("ETX", 3);
      Add_ASCII_Const ("EOT", 4);
      Add_ASCII_Const ("ENQ", 5);
      Add_ASCII_Const ("ACK", 6);
      Add_ASCII_Const ("BEL", 7);
      Add_ASCII_Const ("BS",  8);
      Add_ASCII_Const ("HT",  9);
      Add_ASCII_Const ("LF",  10);
      Add_ASCII_Const ("VT",  11);
      Add_ASCII_Const ("FF",  12);
      Add_ASCII_Const ("CR",  13);
      Add_ASCII_Const ("SO",  14);
      Add_ASCII_Const ("SI",  15);
      Add_ASCII_Const ("DLE", 16);
      Add_ASCII_Const ("DC1", 17);
      Add_ASCII_Const ("DC2", 18);
      Add_ASCII_Const ("DC3", 19);
      Add_ASCII_Const ("DC4", 20);
      Add_ASCII_Const ("NAK", 21);
      Add_ASCII_Const ("SYN", 22);
      Add_ASCII_Const ("ETB", 23);
      Add_ASCII_Const ("CAN", 24);
      Add_ASCII_Const ("EM",  25);
      Add_ASCII_Const ("SUB", 26);
      Add_ASCII_Const ("ESC", 27);
      Add_ASCII_Const ("FS",  28);
      Add_ASCII_Const ("GS",  29);
      Add_ASCII_Const ("RS",  30);
      Add_ASCII_Const ("US",  31);
      Add_ASCII_Const ("DEL", 127);

      -- Punctuation & lowercase constants (RM J.5)
      Add_ASCII_Const ("Exclam",     33);
      Add_ASCII_Const ("Quotation",  34);
      Add_ASCII_Const ("Sharp",      35);
      Add_ASCII_Const ("Dollar",     36);
      Add_ASCII_Const ("Percent",    37);
      Add_ASCII_Const ("Ampersand",  38);
      Add_ASCII_Const ("Colon",      58);
      Add_ASCII_Const ("Semicolon",  59);
      Add_ASCII_Const ("Query",      63);
      Add_ASCII_Const ("At_Sign",    64);
      Add_ASCII_Const ("L_Bracket",  91);
      Add_ASCII_Const ("Back_Slash", 92);
      Add_ASCII_Const ("R_Bracket",  93);
      Add_ASCII_Const ("Circumflex", 94);
      Add_ASCII_Const ("Underline",  95);
      Add_ASCII_Const ("Grave",      96);

      for C in Character range 'A' .. 'Z' loop
         Add_ASCII_Const
           ("LC_" & C,
            97 + (Character'Pos (C) - Character'Pos ('A')));
      end loop;

      Add_ASCII_Const ("L_Brace", 123);
      Add_ASCII_Const ("Bar",     124);
      Add_ASCII_Const ("R_Brace", 125);
      Add_ASCII_Const ("Tilde",   126);

      PRec.Parent              := Std_Pkg;
      PRec.Decl_Kind           := A_Package_Declaration;
      PRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
      PRec.Name                := Intern ("ASCII");
      PRec.L1                  := Make_List_1 (Pkg_Def, Pkg_Decl);
      PRec.L2                  := Make_List (Items, Pkg_Decl);
      PRec.Sem_Decl            := Pkg_Decl;
      PRec.Is_Predefined       := True;
      PRec.Is_Part_Of_Implicit := True;
      Set_Node (Pkg_Decl, PRec);

      Scopes.Save_Owner_Syms (S, Pkg_Decl, Is_Private => False);
      Scopes.Pop_Scope (S);

      Scopes.Enter_Decl (S, Pkg_Def, Check_Homo => False);
      return Pkg_Decl;
   end Build_ASCII_Package;

   -- =========================================================================
   -- Init_Sem
   -- =========================================================================

   procedure Init_Sem
     (S       : in out Sem_Context;
      Ctx     : Context_Id;
      Lib_Dir : String;
      Rtl_Dir : String;
      Diags   : A95_Diag.Diag_Bag_Access)
   is
      Std_U      : Unit_Id;
      First_N    : Node_Id;
      Std_Pkg    : Node_Id;
      Std_Def    : Node_Id;
      Std_Decls  : Node_Vecs.Vector;
      Char_Defs  : Node_Vecs.Vector;
   begin
      if not Is_Initialized then
         Initialize;
      end if;

      if S = null then
         S := new Sem_Context_Rec;
      end if;

      S.Ctx             := Ctx;
      S.Diags           := Diags;
      S.Lib_Dir         := To_Unbounded_String (Lib_Dir);
      S.Rtl_Dir         := To_Unbounded_String (Rtl_Dir);
      Sem_Info_Vecs.Clear (S.Sem_Table);
      Scope_Vecs.Clear (S.Scopes);
      Owner_Sym_Maps.Clear (S.Vis_Syms);
      Owner_Sym_Maps.Clear (S.Priv_Syms);
      Owner_Sym_Maps.Clear (S.All_Syms);
      Node_Sets.Clear (S.Analyzed_Units);
      Node_Sets.Clear (S.Loading_Units);
      S.Cur_Unit        := Nil_Unit_Id;
      S.Cur_File        := To_Unbounded_String ("<standard>");
      S.Cur_Acc_Level   := 0;
      S.In_Generic_Decl := False;
      S.In_Generic_Body := False;
      S.In_Handler      := False;
      S.In_Private_Part := False;
      Loop_Ctx_Vecs.Clear (S.Loop_Stack);
      Subp_Ctx_Vecs.Clear (S.Subp_Stack);
      Node_Node_Maps.Clear (S.Generic_Bodies);
      Node_Node_Maps.Clear (S.Pkg_Bodies);
      Node_Node_Maps.Clear (S.Subp_Bodies);
      Node_Node_Maps.Clear (S.Subunit_Map);
      Node_Vecs.Clear (S.Pending_Insts);
      Node_Sets.Clear (S.Active_Gen_Insts);
      Node_Node_Maps.Clear (S.Taft_Incomplete);
      S.Next_Anon_Id    := 1;

      -- 1. Create Standard compilation unit and package declaration
      Std_U := New_Unit
        (Ctx         => Ctx,
         Full_Name   => "Standard",
         Kind        => A_Package,
         Class       => A_Public_Declaration,
         Origin      => A_Predefined_Unit,
         Source_File => "<standard>");

      First_N := Node_Id (Node_Count + 1);
      Std_Pkg := New_Node (Std_U, A_Declaration);
      Std_Def := Make_Std_Def_Id (Std_U, "Standard", Std_Pkg);

      S.Std.Std_Unit := Std_U;
      S.Std.Std_Pkg  := Std_Pkg;

      Scopes.Push_Scope (S, SK_Standard, Owner => Std_Pkg);

      -- 2. Implicit universal / root types (RM 3.4.1) — NOT entered by name in SK_Standard
      S.Std.Univ_Int_Decl   := Make_Std_Root_Type
        (S, Std_U, Std_Pkg, "universal_integer", A_Universal_Integer_Definition, 64, 8);
      S.Std.Univ_Real_Decl  := Make_Std_Root_Type
        (S, Std_U, Std_Pkg, "universal_real", A_Universal_Real_Definition, 64, 8);
      S.Std.Univ_Fixed_Decl := Make_Std_Root_Type
        (S, Std_U, Std_Pkg, "universal_fixed", A_Universal_Fixed_Definition, 64, 8);
      S.Std.Root_Int_Decl   := Make_Std_Root_Type
        (S, Std_U, Std_Pkg, "root_integer", A_Root_Integer_Definition, 64, 8);
      S.Std.Root_Real_Decl  := Make_Std_Root_Type
        (S, Std_U, Std_Pkg, "root_real", A_Root_Real_Definition, 64, 8);

      -- Universal_Access (for `null` literal)
      declare
         UA_Decl : constant Node_Id := New_Node (Std_U, A_Declaration);
         UA_Def  : constant Node_Id := Make_Std_Def_Id (Std_U, "universal_access", UA_Decl);
         UA_TDef : constant Node_Id := New_Node (Std_U, A_Definition);
         TRec    : Node_Rec := Get_Node (UA_TDef);
      begin
         TRec.Parent              := UA_Decl;
         TRec.Def_Kind            := A_Type_Definition;
         TRec.Type_Kind           := An_Access_Type_Definition;
         TRec.Access_Type_Kind    := An_Access_To_Variable;
         TRec.Sem_Type            := UA_Decl;
         TRec.Is_Predefined       := True;
         TRec.Is_Part_Of_Implicit := True;
         Set_Node (UA_TDef, TRec);

         Finish_Std_Type_Decl
           (S          => S,
            Std_Pkg    => Std_Pkg,
            Decl       => UA_Decl,
            Def        => UA_Def,
            TDef       => UA_TDef,
            Name_Img   => "universal_access",
            Is_Static  => False,
            Size_Bits  => 64,
            Align_B    => 8,
            Enter_Name => False);
         S.Std.Univ_Access_Decl := UA_Decl;
      end;

      -- 3. Boolean (False, True)
      declare
         BDecl : constant Node_Id := New_Node (Std_U, A_Declaration);
         BDef  : constant Node_Id := Make_Std_Def_Id (Std_U, "Boolean", BDecl);
         BTDef : constant Node_Id := New_Node (Std_U, A_Definition);
         FSpec : constant Node_Id := New_Node (Std_U, A_Declaration);
         FDef  : constant Node_Id := New_Node (Std_U, A_Defining_Name);
         TSpec : constant Node_Id := New_Node (Std_U, A_Declaration);
         TDef  : constant Node_Id := New_Node (Std_U, A_Defining_Name);
         TRec  : Node_Rec := Get_Node (BTDef);
         BInfo : Sem_Info_Rec;
         LInfo : Sem_Info_Rec;

         procedure Init_Bool_Lit
           (Spec_N : Node_Id;
            Lit_N  : Node_Id;
            Img    : String;
            Pos_V  : Integer_64)
         is
            SRec : Node_Rec := Get_Node (Spec_N);
            NRec : Node_Rec := Get_Node (Lit_N);
         begin
            NRec.Parent              := Spec_N;
            NRec.Def_Name_Kind       := A_Defining_Enumeration_Literal;
            NRec.Name                := Intern (Img);
            NRec.Sem_Decl            := Spec_N;
            NRec.Sem_Type            := BDecl;
            NRec.Sem_Tag_Slot        := Integer (Pos_V);
            NRec.Is_Predefined       := True;
            NRec.Is_Part_Of_Implicit := True;
            Set_Node (Lit_N, NRec);

            SRec.Parent              := BTDef;
            SRec.Decl_Kind           := An_Enumeration_Literal_Specification;
            SRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
            SRec.Name                := Intern (Img);
            SRec.L1                  := Make_List_1 (Lit_N, Spec_N);
            SRec.Sem_Type            := BDecl;
            SRec.Sem_Tag_Slot        := Integer (Pos_V);
            SRec.Is_Static_Expr      := True;
            SRec.Is_Predefined       := True;
            SRec.Is_Part_Of_Implicit := True;
            Set_Node (Spec_N, SRec);

            LInfo.Has_Static_Val := True;
            LInfo.Static_Val     := A95_Univ.Make_SV_Enum (Pos_V);
            LInfo.Has_Enum_Rep   := True;
            LInfo.Enum_Rep_Val   := Pos_V;
            Put_Sem (S, Spec_N, LInfo);
            Put_Sem (S, Lit_N, LInfo);

            Scopes.Enter_Decl (S, Lit_N, Check_Homo => False);
         end Init_Bool_Lit;
      begin
         Init_Bool_Lit (FSpec, FDef, "False", 0);
         Init_Bool_Lit (TSpec, TDef, "True", 1);

         TRec.Parent              := BDecl;
         TRec.Def_Kind            := A_Type_Definition;
         TRec.Type_Kind           := An_Enumeration_Type_Definition;
         TRec.L1                  := Make_List_2 (FSpec, TSpec, BTDef);
         TRec.Sem_Type            := BDecl;
         TRec.Is_Predefined       := True;
         TRec.Is_Part_Of_Implicit := True;
         Set_Node (BTDef, TRec);

         BInfo.Has_Static_Lo := True;
         BInfo.Has_Static_Hi := True;
         BInfo.Static_Lo     := A95_Univ.Make_SV_Enum (0);
         BInfo.Static_Hi     := A95_Univ.Make_SV_Enum (1);

         Finish_Std_Type_Decl
           (S          => S,
            Std_Pkg    => Std_Pkg,
            Decl       => BDecl,
            Def        => BDef,
            TDef       => BTDef,
            Name_Img   => "Boolean",
            Size_Bits  => 8,
            Align_B    => 1,
            Extra_Info => BInfo);
         Node_Vecs.Append (Std_Decls, BDecl);

         S.Std.Boolean_Decl := BDecl;
         S.Std.False_Lit    := FDef;
         S.Std.True_Lit     := TDef;
      end;

      -- 4. Signed Integer Types & Natural / Positive Subtypes
      S.Std.Short_Short_Int := Make_Std_Signed_Int
        (S, Std_U, Std_Pkg, "Short_Short_Integer", -128, 127, 8, 1);
      Node_Vecs.Append (Std_Decls, S.Std.Short_Short_Int);

      S.Std.Short_Int := Make_Std_Signed_Int
        (S, Std_U, Std_Pkg, "Short_Integer", -32768, 32767, 16, 2);
      Node_Vecs.Append (Std_Decls, S.Std.Short_Int);

      S.Std.Integer_Decl := Make_Std_Signed_Int
        (S, Std_U, Std_Pkg, "Integer", -2147483648, 2147483647, 32, 4);
      Node_Vecs.Append (Std_Decls, S.Std.Integer_Decl);

      S.Std.Long_Int := Make_Std_Signed_Int
        (S, Std_U, Std_Pkg, "Long_Integer", Integer_64'First, Integer_64'Last, 64, 8);
      Node_Vecs.Append (Std_Decls, S.Std.Long_Int);

      S.Std.Long_Long_Int := Make_Std_Signed_Int
        (S, Std_U, Std_Pkg, "Long_Long_Integer", Integer_64'First, Integer_64'Last, 64, 8);
      Node_Vecs.Append (Std_Decls, S.Std.Long_Long_Int);

      S.Std.Natural_Decl := Make_Std_Int_Subtype
        (S, Std_U, Std_Pkg, "Natural", S.Std.Integer_Decl, 0, 2147483647, 32, 4);
      Node_Vecs.Append (Std_Decls, S.Std.Natural_Decl);

      S.Std.Positive_Decl := Make_Std_Int_Subtype
        (S, Std_U, Std_Pkg, "Positive", S.Std.Integer_Decl, 1, 2147483647, 32, 4);
      Node_Vecs.Append (Std_Decls, S.Std.Positive_Decl);

      -- 5. Floating-Point Types (Float digits 6, Long_Float digits 15)
      S.Std.Float_Decl := Make_Std_Float
        (S, Std_U, Std_Pkg, "Float", 6, 3.4028234663852886E+38, 32, 4);
      Node_Vecs.Append (Std_Decls, S.Std.Float_Decl);

      S.Std.Long_Float_Decl := Make_Std_Float
        (S, Std_U, Std_Pkg, "Long_Float", 15, 1.7976931348623157E+308, 64, 8);
      Node_Vecs.Append (Std_Decls, S.Std.Long_Float_Decl);

      -- 6. Character (256 ISO 8859-1 Latin-1 enumeration literals)
      declare
         CDecl     : constant Node_Id := New_Node (Std_U, A_Declaration);
         CDef      : constant Node_Id := Make_Std_Def_Id (Std_U, "Character", CDecl);
         CTDef     : constant Node_Id := New_Node (Std_U, A_Definition);
         Lit_Specs : Node_Vecs.Vector;
         TRec      : Node_Rec := Get_Node (CTDef);
         CInfo     : Sem_Info_Rec;
      begin
         for Code in 0 .. 255 loop
            declare
               Is_Graphic : constant Boolean :=
                 (Code >= 32 and then Code <= 126) or else (Code >= 160);
               LSpec : constant Node_Id := New_Node (Std_U, A_Declaration);
               LDef  : constant Node_Id := New_Node (Std_U, A_Defining_Name);
               SRec  : Node_Rec := Get_Node (LSpec);
               NRec  : Node_Rec := Get_Node (LDef);
               LInfo : Sem_Info_Rec;
               Img_U : Unbounded_String;
            begin
               if Is_Graphic then
                  Img_U := To_Unbounded_String ("'" & Character'Val (Code) & "'");
               else
                  Img_U := To_Unbounded_String (Ctrl_Char_Name (Code));
               end if;
               NRec.Parent              := LSpec;
               if Is_Graphic then
                  NRec.Def_Name_Kind := A_Defining_Character_Literal;
               else
                  NRec.Def_Name_Kind := A_Defining_Enumeration_Literal;
               end if;
               NRec.Name                := Intern (To_String (Img_U));
               NRec.Sem_Decl            := LSpec;
               NRec.Sem_Type            := CDecl;
               NRec.Sem_Tag_Slot        := Code;
               NRec.Is_Predefined       := True;
               NRec.Is_Part_Of_Implicit := True;
               Set_Node (LDef, NRec);

               SRec.Parent              := CTDef;
               SRec.Decl_Kind           := An_Enumeration_Literal_Specification;
               SRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
               SRec.Name                := Intern (To_String (Img_U));
               SRec.L1                  := Make_List_1 (LDef, LSpec);
               SRec.Sem_Type            := CDecl;
               SRec.Sem_Tag_Slot        := Code;
               SRec.Is_Static_Expr      := True;
               SRec.Is_Predefined       := True;
               SRec.Is_Part_Of_Implicit := True;
               Set_Node (LSpec, SRec);

               LInfo.Has_Static_Val := True;
               LInfo.Static_Val     := A95_Univ.Make_SV_Enum (Integer_64 (Code));
               LInfo.Has_Enum_Rep   := True;
               LInfo.Enum_Rep_Val   := Integer_64 (Code);
               Put_Sem (S, LSpec, LInfo);
               Put_Sem (S, LDef, LInfo);

               Node_Vecs.Append (Lit_Specs, LSpec);
               Node_Vecs.Append (Char_Defs, LDef);

               -- Graphic character literals are directly visible in Standard;
               -- control characters are accessed via Standard.ASCII (RM A.1(35)).
               if Is_Graphic then
                  Scopes.Enter_Decl (S, LDef, Check_Homo => False);
               end if;
            end;
         end loop;

         TRec.Parent              := CDecl;
         TRec.Def_Kind            := A_Type_Definition;
         TRec.Type_Kind           := An_Enumeration_Type_Definition;
         TRec.L1                  := Make_List (Lit_Specs, CTDef);
         TRec.Sem_Type            := CDecl;
         TRec.Is_Predefined       := True;
         TRec.Is_Part_Of_Implicit := True;
         Set_Node (CTDef, TRec);

         CInfo.Has_Static_Lo := True;
         CInfo.Has_Static_Hi := True;
         CInfo.Static_Lo     := A95_Univ.Make_SV_Enum (0);
         CInfo.Static_Hi     := A95_Univ.Make_SV_Enum (255);

         Finish_Std_Type_Decl
           (S          => S,
            Std_Pkg    => Std_Pkg,
            Decl       => CDecl,
            Def        => CDef,
            TDef       => CTDef,
            Name_Img   => "Character",
            Size_Bits  => 8,
            Align_B    => 1,
            Extra_Info => CInfo);
         Node_Vecs.Append (Std_Decls, CDecl);
         S.Std.Character_Decl := CDecl;
      end;

      -- 7. Wide_Character (16-bit ISO 10646 BMP, 0..65535)
      declare
         WDecl : constant Node_Id := New_Node (Std_U, A_Declaration);
         WDef  : constant Node_Id := Make_Std_Def_Id (Std_U, "Wide_Character", WDecl);
         WTDef : constant Node_Id := New_Node (Std_U, A_Definition);
         TRec  : Node_Rec := Get_Node (WTDef);
         WInfo : Sem_Info_Rec;
      begin
         TRec.Parent              := WDecl;
         TRec.Def_Kind            := A_Type_Definition;
         TRec.Type_Kind           := An_Enumeration_Type_Definition;
         TRec.Sem_Type            := WDecl;
         TRec.Is_Predefined       := True;
         TRec.Is_Part_Of_Implicit := True;
         Set_Node (WTDef, TRec);

         WInfo.Has_Static_Lo := True;
         WInfo.Has_Static_Hi := True;
         WInfo.Static_Lo     := A95_Univ.Make_SV_Enum (0);
         WInfo.Static_Hi     := A95_Univ.Make_SV_Enum (65535);

         Finish_Std_Type_Decl
           (S          => S,
            Std_Pkg    => Std_Pkg,
            Decl       => WDecl,
            Def        => WDef,
            TDef       => WTDef,
            Name_Img   => "Wide_Character",
            Size_Bits  => 16,
            Align_B    => 2,
            Extra_Info => WInfo);
         Node_Vecs.Append (Std_Decls, WDecl);
         S.Std.Wide_Char_Decl := WDecl;
      end;

      -- 8. String & Wide_String
      S.Std.String_Decl := Make_Std_String_Array
        (S, Std_U, Std_Pkg, "String", S.Std.Positive_Decl, S.Std.Character_Decl);
      Node_Vecs.Append (Std_Decls, S.Std.String_Decl);

      S.Std.Wide_String_Decl := Make_Std_String_Array
        (S, Std_U, Std_Pkg, "Wide_String", S.Std.Positive_Decl, S.Std.Wide_Char_Decl);
      Node_Vecs.Append (Std_Decls, S.Std.Wide_String_Decl);

      -- 9. Duration (delta 1.0E-9 range -86400.0 .. 86400.0)
      declare
         DDecl   : constant Node_Id := New_Node (Std_U, A_Declaration);
         DDef    : constant Node_Id := Make_Std_Def_Id (Std_U, "Duration", DDecl);
         DTDef   : constant Node_Id := New_Node (Std_U, A_Definition);
         Delta_V : constant A95_Univ.Univ_Real :=
           A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
         Lo_V    : constant A95_Univ.Univ_Real := A95_Univ.From_I64_Real (-86400);
         Hi_V    : constant A95_Univ.Univ_Real := A95_Univ.From_I64_Real (86400);
         Delta_N : constant Node_Id := Make_Std_Real_Lit (S, Std_U, "1.0E-9", Delta_V, DTDef);
         Rng     : constant Node_Id := New_Node (Std_U, A_Definition);
         Lo_N    : constant Node_Id := Make_Std_Real_Lit (S, Std_U, "-86400.0", Lo_V, Rng);
         Hi_N    : constant Node_Id := Make_Std_Real_Lit (S, Std_U, "86400.0", Hi_V, Rng);
         TRec    : Node_Rec := Get_Node (DTDef);
         RRec    : Node_Rec := Get_Node (Rng);
         DInfo   : Sem_Info_Rec;
      begin
         RRec.Parent              := DTDef;
         RRec.Def_Kind            := A_Constraint;
         RRec.Constraint_Kind     := A_Simple_Expression_Range;
         RRec.C1                  := Lo_N;
         RRec.C2                  := Hi_N;
         RRec.Sem_Type            := DDecl;
         RRec.Is_Predefined       := True;
         RRec.Is_Part_Of_Implicit := True;
         Set_Node (Rng, RRec);

         TRec.Parent              := DDecl;
         TRec.Def_Kind            := A_Type_Definition;
         TRec.Type_Kind           := An_Ordinary_Fixed_Point_Definition;
         TRec.C1                  := Delta_N;
         TRec.C2                  := Rng;
         TRec.Sem_Type            := DDecl;
         TRec.Is_Predefined       := True;
         TRec.Is_Part_Of_Implicit := True;
         Set_Node (DTDef, TRec);

         DInfo.Has_Delta     := True;
         DInfo.Delta_Val     := Delta_V;
         DInfo.Has_Small     := True;
         DInfo.Small_Val     := Delta_V;
         DInfo.Has_Static_Lo := True;
         DInfo.Has_Static_Hi := True;
         DInfo.Static_Lo     := A95_Univ.Make_SV_Real (Lo_V);
         DInfo.Static_Hi     := A95_Univ.Make_SV_Real (Hi_V);

         Finish_Std_Type_Decl
           (S          => S,
            Std_Pkg    => Std_Pkg,
            Decl       => DDecl,
            Def        => DDef,
            TDef       => DTDef,
            Name_Img   => "Duration",
            Size_Bits  => 64,
            Align_B    => 8,
            Extra_Info => DInfo);
         Node_Vecs.Append (Std_Decls, DDecl);
         S.Std.Duration_Decl := DDecl;
      end;

      -- 10. Package ASCII (RM J.5)
      S.Std.ASCII_Pkg := Build_ASCII_Package
        (S, Std_U, Std_Pkg, S.Std.Character_Decl, Char_Defs);
      Node_Vecs.Append (Std_Decls, S.Std.ASCII_Pkg);

      -- 11. Predefined Exceptions (RM A.1(44), J.6)
      S.Std.Constraint_Error := Make_Std_Exception (S, Std_U, Std_Pkg, "Constraint_Error");
      Node_Vecs.Append (Std_Decls, S.Std.Constraint_Error);

      S.Std.Program_Error := Make_Std_Exception (S, Std_U, Std_Pkg, "Program_Error");
      Node_Vecs.Append (Std_Decls, S.Std.Program_Error);

      S.Std.Storage_Error := Make_Std_Exception (S, Std_U, Std_Pkg, "Storage_Error");
      Node_Vecs.Append (Std_Decls, S.Std.Storage_Error);

      S.Std.Tasking_Error := Make_Std_Exception (S, Std_U, Std_Pkg, "Tasking_Error");
      Node_Vecs.Append (Std_Decls, S.Std.Tasking_Error);

      -- Numeric_Error : exception renames Constraint_Error; (RM J.6)
      declare
         NDecl : constant Node_Id := New_Node (Std_U, A_Declaration);
         NDef  : constant Node_Id := Make_Std_Def_Id (Std_U, "Numeric_Error", NDecl);
         CRef  : constant Node_Id := New_Node (Std_U, An_Expression);
         DRec  : Node_Rec := Get_Node (NDecl);
         RRec  : Node_Rec := Get_Node (CRef);
      begin
         RRec.Parent              := NDecl;
         RRec.Expr_Kind           := An_Identifier;
         RRec.Name                := Intern ("Constraint_Error");
         RRec.Sem_Def             := First_Def_Name (S.Std.Constraint_Error);
         RRec.Sem_Decl            := S.Std.Constraint_Error;
         RRec.Is_Predefined       := True;
         RRec.Is_Part_Of_Implicit := True;
         Set_Node (CRef, RRec);

         DRec.Parent              := Std_Pkg;
         DRec.Decl_Kind           := An_Exception_Renaming_Declaration;
         DRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
         DRec.Name                := Intern ("Numeric_Error");
         DRec.L1                  := Make_List_1 (NDef, NDecl);
         DRec.C2                  := CRef;
         DRec.Sem_Decl            := S.Std.Constraint_Error;
         DRec.Is_Predefined       := True;
         DRec.Is_Part_Of_Implicit := True;
         Set_Node (NDecl, DRec);

         Scopes.Enter_Decl (S, NDef, Check_Homo => False);
         Node_Vecs.Append (Std_Decls, NDecl);
         S.Std.Numeric_Error := NDecl;
      end;

      -- 12. Predefined Operators in Standard (RM 4.5, Annex A.1)
      -- Boolean
      Add_Relational_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Boolean_Decl, S.Std.Boolean_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """and""", An_And_Operator, S.Std.Boolean_Decl, S.Std.Boolean_Decl, S.Std.Boolean_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """or""",  An_Or_Operator,  S.Std.Boolean_Decl, S.Std.Boolean_Decl, S.Std.Boolean_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """xor""", An_Xor_Operator, S.Std.Boolean_Decl, S.Std.Boolean_Decl, S.Std.Boolean_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """not""", A_Not_Operator,  Nil_Node_Id,        S.Std.Boolean_Decl, S.Std.Boolean_Decl);

      -- Signed integer types + Root_Integer
      Add_Int_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Short_Short_Int, S.Std.Natural_Decl, S.Std.Boolean_Decl);
      Add_Int_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Short_Int,       S.Std.Natural_Decl, S.Std.Boolean_Decl);
      Add_Int_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Integer_Decl,    S.Std.Natural_Decl, S.Std.Boolean_Decl);
      Add_Int_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Long_Int,        S.Std.Natural_Decl, S.Std.Boolean_Decl);
      Add_Int_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Long_Long_Int,   S.Std.Natural_Decl, S.Std.Boolean_Decl);
      Add_Int_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Root_Int_Decl,   S.Std.Natural_Decl, S.Std.Boolean_Decl);

      -- Floating-point types + Root_Real
      Add_Float_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Float_Decl,      S.Std.Integer_Decl, S.Std.Boolean_Decl);
      Add_Float_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Long_Float_Decl, S.Std.Integer_Decl, S.Std.Boolean_Decl);
      Add_Float_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Root_Real_Decl,  S.Std.Integer_Decl, S.Std.Boolean_Decl);

      -- RM 4.5.5(17) mixed root_real * root_integer / root_real / root_integer
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """*""", A_Multiply_Operator, S.Std.Root_Real_Decl, S.Std.Root_Int_Decl,  S.Std.Root_Real_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """*""", A_Multiply_Operator, S.Std.Root_Int_Decl,  S.Std.Root_Real_Decl, S.Std.Root_Real_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """/""", A_Divide_Operator,   S.Std.Root_Real_Decl, S.Std.Root_Int_Decl,  S.Std.Root_Real_Decl);

      -- Duration (ordinary fixed-point) + Universal_Fixed (RM 4.5.5(18-19))
      Add_Relational_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Duration_Decl, S.Std.Boolean_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """+""",   A_Plus_Operator,        S.Std.Duration_Decl,   S.Std.Duration_Decl,   S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """-""",   A_Minus_Operator,       S.Std.Duration_Decl,   S.Std.Duration_Decl,   S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """+""",   A_Unary_Plus_Operator,  Nil_Node_Id,           S.Std.Duration_Decl,   S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """-""",   A_Unary_Minus_Operator, Nil_Node_Id,           S.Std.Duration_Decl,   S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """abs""", An_Abs_Operator,        Nil_Node_Id,           S.Std.Duration_Decl,   S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """*""",   A_Multiply_Operator,    S.Std.Duration_Decl,   S.Std.Integer_Decl,    S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """*""",   A_Multiply_Operator,    S.Std.Integer_Decl,    S.Std.Duration_Decl,   S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """/""",   A_Divide_Operator,      S.Std.Duration_Decl,   S.Std.Integer_Decl,    S.Std.Duration_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """*""",   A_Multiply_Operator,    S.Std.Univ_Fixed_Decl, S.Std.Univ_Fixed_Decl, S.Std.Univ_Fixed_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """/""",   A_Divide_Operator,      S.Std.Univ_Fixed_Decl, S.Std.Univ_Fixed_Decl, S.Std.Univ_Fixed_Decl);

      -- Character & Wide_Character
      Add_Relational_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Character_Decl, S.Std.Boolean_Decl);
      Add_Relational_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Wide_Char_Decl, S.Std.Boolean_Decl);

      -- String & Wide_String
      Add_String_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.String_Decl,      S.Std.Character_Decl, S.Std.Boolean_Decl);
      Add_String_Ops (S, Std_U, Std_Pkg, Std_Decls, S.Std.Wide_String_Decl, S.Std.Wide_Char_Decl, S.Std.Boolean_Decl);

      -- Universal_Access equality
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """=""",  An_Equal_Operator,    S.Std.Univ_Access_Decl, S.Std.Univ_Access_Decl, S.Std.Boolean_Decl);
      Add_Std_Op (S, Std_U, Std_Pkg, Std_Decls, """/=""", A_Not_Equal_Operator, S.Std.Univ_Access_Decl, S.Std.Univ_Access_Decl, S.Std.Boolean_Decl);

      -- 13. Finalize Standard package & compilation unit
      declare
         PRec : Node_Rec := Get_Node (Std_Pkg);
         URec : Unit_Rec := Get_Unit (Std_U);
      begin
         PRec.Decl_Kind           := A_Package_Declaration;
         PRec.Decl_Origin         := An_Implicit_Predefined_Declaration;
         PRec.Name                := Intern ("Standard");
         PRec.L1                  := Make_List_1 (Std_Def, Std_Pkg);
         PRec.L2                  := Make_List (Std_Decls, Std_Pkg);
         PRec.Sem_Decl            := Std_Pkg;
         PRec.Is_Predefined       := True;
         PRec.Is_Part_Of_Implicit := True;
         Set_Node (Std_Pkg, PRec);

         URec.Unit_Decl  := Std_Pkg;
         URec.Is_Pure    := True;
         URec.First_Node := First_N;
         URec.Last_Node  := Node_Id (Node_Count);
         Set_Unit (Std_U, URec);
      end;

      -- Save Standard's visible symbols BEFORE entering Standard itself into SK_Standard
      Scopes.Save_Owner_Syms (S, Std_Pkg, Is_Private => False);

      -- Make `Standard` itself directly visible (RM 10.1.4(1))
      Scopes.Enter_Decl (S, Std_Def, Check_Homo => False);

      Node_Sets.Include (S.Analyzed_Units, Std_Pkg);
   end Init_Sem;

   -- =========================================================================
   -- Library Unit Loading & Well-Known Handle Caching
   -- =========================================================================

   function Gnat_Unit_Filename
     (Full_Name : String;
      Want_Body : Boolean) return String
   is
      Low : String := To_Lower (Full_Name);
   begin
      for I in Low'Range loop
         if Low (I) = '.' then
            Low (I) := '-';
         end if;
      end loop;
      if Want_Body then
         return Low & ".adb";
      else
         return Low & ".ads";
      end if;
   end Gnat_Unit_Filename;

   function Dir_Of_Path (Path : String) return String is
   begin
      for I in reverse Path'Range loop
         if Path (I) = '/' or else Path (I) = '\' then
            if I = Path'First then
               return "/";
            end if;
            return Path (Path'First .. I - 1);
         end if;
      end loop;
      return "";
   end Dir_Of_Path;

   function Join_Path (Dir : String; File : String) return String is
   begin
      if Dir'Length = 0 then
         return File;
      elsif Dir (Dir'Last) = '/' or else Dir (Dir'Last) = '\' then
         return Dir & File;
      else
         return Dir & "/" & File;
      end if;
   end Join_Path;

   function Safe_File_Exists (Path : String) return Boolean is
   begin
      if Path'Length = 0 then
         return False;
      end if;
      return A95_OS.Exists (Path);
   exception
      when others =>
         return False;
   end Safe_File_Exists;

   function Find_Unit_Source_File
     (S         : Sem_Context;
      Full_Name : String;
      Want_Body : Boolean) return String
   is
      Lib_S : constant String := To_String (S.Lib_Dir);
      Rtl_S : constant String := To_String (S.Rtl_Dir);
      Cur_D : constant String := Dir_Of_Path (To_String (S.Cur_File));
      FName : constant String := Gnat_Unit_Filename (Full_Name, Want_Body);
   begin
      -- 1. Check UNITS.IDX recorded source in Lib_Dir
      if Lib_S'Length > 0 then
         declare
            Rec_Path : constant String :=
              A95_Lib.Find_Recorded_Source (Lib_S, Full_Name, Want_Body);
         begin
            if Safe_File_Exists (Rec_Path) then
               return Rec_Path;
            end if;
         end;
      end if;

      -- 2. Check Rtl_Dir (GNAT hyphenated convention: Ada.Text_IO -> ada-text_io.ads)
      if Rtl_S'Length > 0 then
         declare
            P : constant String := Join_Path (Rtl_S, FName);
         begin
            if Safe_File_Exists (P) then
               return P;
            end if;
         end;
      end if;

      -- 3. Check directory of currently compiled file
      if Cur_D'Length > 0 then
         declare
            P : constant String := Join_Path (Cur_D, FName);
         begin
            if Safe_File_Exists (P) then
               return P;
            end if;
         end;
      end if;

      -- 4. Check current working directory
      if Safe_File_Exists (FName) then
         return FName;
      end if;

      -- 5. Check Lib_Dir directly
      if Lib_S'Length > 0 then
         declare
            P : constant String := Join_Path (Lib_S, FName);
         begin
            if Safe_File_Exists (P) then
               return P;
            end if;
         end;
      end if;

      return "";
   end Find_Unit_Source_File;

   procedure Cache_Well_Known_Std_Handles (S : Sem_Context; U : Unit_Id) is
      URec : Unit_Rec;
      Low  : Unbounded_String;
      Pkg  : Node_Id;

      function Lookup_Type_In_Pkg (Name_Str : String) return Node_Id is
         Found : constant Node_Vecs.Vector :=
           Scopes.Lookup_Selected (S, Pkg, Intern_Lower (Name_Str), Include_Priv => False);
      begin
         if not Node_Vecs.Is_Empty (Found) then
            return Decl_Of_Def_Name (Node_Vecs.First_Element (Found));
         end if;
         return Nil_Node_Id;
      end Lookup_Type_In_Pkg;
   begin
      if not Unit_Valid (U) then
         return;
      end if;
      URec := Get_Unit (U);
      Pkg  := URec.Unit_Decl;
      if not Node_Valid (Pkg) then
         return;
      end if;

      Low := To_Unbounded_String (To_Lower (To_String (URec.Full_Name)));
      if Low = "system" then
         if not Node_Valid (S.Std.System_Address) then
            S.Std.System_Address := Lookup_Type_In_Pkg ("address");
         end if;
      elsif Low = "ada.tags" then
         if not Node_Valid (S.Std.Ada_Tag) then
            S.Std.Ada_Tag := Lookup_Type_In_Pkg ("tag");
         end if;
      elsif Low = "ada.exceptions" then
         if not Node_Valid (S.Std.Ada_Exc_Id) then
            S.Std.Ada_Exc_Id := Lookup_Type_In_Pkg ("exception_id");
         end if;
         if not Node_Valid (S.Std.Ada_Exc_Occ) then
            S.Std.Ada_Exc_Occ := Lookup_Type_In_Pkg ("exception_occurrence");
         end if;
      elsif Low = "ada.finalization" then
         if not Node_Valid (S.Std.Ada_Controlled) then
            S.Std.Ada_Controlled := Lookup_Type_In_Pkg ("controlled");
         end if;
         if not Node_Valid (S.Std.Ada_Lim_Ctrl) then
            S.Std.Ada_Lim_Ctrl := Lookup_Type_In_Pkg ("limited_controlled");
         end if;
      elsif Low = "ada.streams" then
         if not Node_Valid (S.Std.Ada_Root_Stream) then
            S.Std.Ada_Root_Stream := Lookup_Type_In_Pkg ("root_stream_type");
         end if;
      end if;
   end Cache_Well_Known_Std_Handles;

   function Ensure_Library_Unit
     (S         : Sem_Context;
      Full_Name : String;
      Want_Body : Boolean := False) return Unit_Id
   is
      Low : constant String := To_Lower (Full_Name);
      U   : Unit_Id;
   begin
      if Low'Length = 0 then
         return Nil_Unit_Id;
      end if;

      if Low = "standard" then
         return S.Std.Std_Unit;
      end if;

      -- 1. Check already loaded compilation units in S.Ctx
      U := Find_Unit (S.Ctx, Full_Name, Want_Body => Want_Body);

      -- 2. If not loaded yet, locate source file and parse
      if not Unit_Valid (U) then
         declare
            Src_Path : constant String := Find_Unit_Source_File (S, Full_Name, Want_Body);
         begin
            if Src_Path'Length > 0 then
               declare
                  Origin : Unit_Origins := An_Application_Unit;
                  Parsed : Unit_Vecs.Vector;
                  Local_Diags : A95_Diag.Diag_Bag;
               begin
                  if A95_Lib.Is_Predefined_Unit (Low) then
                     Origin := A_Predefined_Unit;
                  end if;
                  if S.Diags /= null then
                     A95_Parser.Parse_File (S.Ctx, Src_Path, Origin, Parsed, S.Diags.all);
                  else
                     A95_Parser.Parse_File (S.Ctx, Src_Path, Origin, Parsed, Local_Diags);
                  end if;

                  U := Find_Unit (S.Ctx, Full_Name, Want_Body => Want_Body);
                  if not Unit_Valid (U) and then not Unit_Vecs.Is_Empty (Parsed) then
                     for PI in Unit_Vecs.First_Index (Parsed) .. Unit_Vecs.Last_Index (Parsed) loop
                        declare
                           PU   : constant Unit_Id  := Unit_Vecs.Element (Parsed, PI);
                           PRec : constant Unit_Rec := Get_Unit (PU);
                           Is_B : constant Boolean :=
                             PRec.Kind in A_Library_Unit_Body or else PRec.Kind in A_Subunit;
                        begin
                           if To_Lower (To_String (PRec.Full_Name)) = Low
                             and then Is_B = Want_Body
                           then
                              U := PU;
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end if;
         end;
      end if;

      -- 3. Fallback when looking for a spec: handle body-only library subprograms (RM 10.1.4(4))
      if not Unit_Valid (U) and then not Want_Body then
         declare
            Body_U : constant Unit_Id := Find_Unit (S.Ctx, Full_Name, Want_Body => True);
         begin
            if Unit_Valid (Body_U)
              and then Get_Unit (Body_U).Kind in A_Subprogram_Body
            then
               U := Body_U;
            else
               declare
                  Body_Src : constant String := Find_Unit_Source_File (S, Full_Name, Want_Body => True);
               begin
                  if Body_Src'Length > 0 then
                     declare
                        Origin : Unit_Origins := An_Application_Unit;
                        Parsed : Unit_Vecs.Vector;
                        Local_Diags : A95_Diag.Diag_Bag;
                     begin
                        if A95_Lib.Is_Predefined_Unit (Low) then
                           Origin := A_Predefined_Unit;
                        end if;
                        if S.Diags /= null then
                           A95_Parser.Parse_File (S.Ctx, Body_Src, Origin, Parsed, S.Diags.all);
                        else
                           A95_Parser.Parse_File (S.Ctx, Body_Src, Origin, Parsed, Local_Diags);
                        end if;
                        declare
                           BU : constant Unit_Id := Find_Unit (S.Ctx, Full_Name, Want_Body => True);
                        begin
                           if Unit_Valid (BU) and then Get_Unit (BU).Kind in A_Subprogram_Body then
                              U := BU;
                           end if;
                        end;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- 4. Ensure loaded unit is semantically analyzed (with cycle detection)
      if Unit_Valid (U) then
         declare
            Decl : constant Node_Id := Get_Unit (U).Unit_Decl;
         begin
            if Node_Valid (Decl) and then not Node_Sets.Contains (S.Analyzed_Units, Decl) then
               if Node_Sets.Contains (S.Loading_Units, Decl) then
                  if not Want_Body then
                     Sem_Error
                       (S, Decl,
                        "circular unit dependency involving '"
                        & To_String (Get_Unit (U).Full_Name) & "' (RM 10.1.4(3))");
                  end if;
               else
                  Analyze_Unit (S, U);
               end if;
            end if;
         end;
         Cache_Well_Known_Std_Handles (S, U);
      end if;

      return U;
   end Ensure_Library_Unit;

   -- =========================================================================
   -- Compilation Unit Analysis Helpers (Dotted Names, Context Clauses, Stubs)
   -- =========================================================================

   -- Split "A.B.C" into ["A", "A.B", "A.B.C"]
   function Split_Prefix_Chain (Full_Name : String) return Str_Vecs.Vector is
      Res : Str_Vecs.Vector;
   begin
      if Full_Name'Length = 0 then
         return Res;
      end if;
      for I in Full_Name'Range loop
         if Full_Name (I) = '.' and then I > Full_Name'First then
            Str_Vecs.Append (Res, To_Unbounded_String (Full_Name (Full_Name'First .. I - 1)));
         end if;
      end loop;
      Str_Vecs.Append (Res, To_Unbounded_String (Full_Name));
      return Res;
   end Split_Prefix_Chain;

   -- Decorate a dotted unit name expression (Ident or nested Selected_Components)
   -- with Sem_Def / Sem_Decl for each prefix corresponding to Units_Chain.
   procedure Decorate_Dotted_Unit_Expr
     (Expr        : Node_Id;
      Units_Chain : Unit_Vecs.Vector)
   is
      procedure Walk (N : Node_Id; Depth : Natural) is
         Rec : Node_Rec;
      begin
         if not Node_Valid (N) or else Depth = 0 or else Depth > Natural (Unit_Vecs.Length (Units_Chain)) then
            return;
         end if;
         Rec := Get_Node (N);
         declare
            U    : constant Unit_Id := Unit_Vecs.Element (Units_Chain, Depth);
            Decl : Node_Id := Nil_Node_Id;
            Def  : Node_Id;
         begin
            if Unit_Valid (U) then
               Decl := Get_Unit (U).Unit_Decl;
            end if;
            Def := First_Def_Name (Decl);
            if Node_Valid (Decl) then
               Rec.Sem_Def  := Def;
               Rec.Sem_Decl := Decl;
               Set_Node (N, Rec);
               if Rec.Elem_Kind = An_Expression
                 and then Rec.Expr_Kind = A_Selected_Component
               then
                  if Node_Valid (Rec.C2) then
                     declare
                        SRec : Node_Rec := Get_Node (Rec.C2);
                     begin
                        SRec.Sem_Def  := Def;
                        SRec.Sem_Decl := Decl;
                        Set_Node (Rec.C2, SRec);
                     end;
                  end if;
                  if Depth > 1 then
                     Walk (Rec.C1, Depth - 1);
                  end if;
               end if;
            end if;
         end;
      end Walk;
   begin
      Walk (Expr, Natural (Unit_Vecs.Length (Units_Chain)));
   end Decorate_Dotted_Unit_Expr;

   -- Resolve a dotted package/unit name expression in current scopes (for use / elaborate clauses)
   function Resolve_Dotted_Unit_Name
     (S          : Sem_Context;
      Expr       : Node_Id;
      Decorate   : Boolean := True) return Node_Id
   is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Expr) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Expr);

      if Rec.Elem_Kind = An_Expression and then Rec.Expr_Kind = An_Identifier then
         declare
            Found : constant Node_Vecs.Vector := Scopes.Lookup_Direct (S, Rec.Name, Allow_Ops => False);
         begin
            if not Node_Vecs.Is_Empty (Found) then
               declare
                  Def  : constant Node_Id := Node_Vecs.First_Element (Found);
                  Decl : constant Node_Id := Decl_Of_Def_Name (Def);
               begin
                  if Decorate then
                     Rec.Sem_Def  := Def;
                     Rec.Sem_Decl := Decl;
                     Set_Node (Expr, Rec);
                  end if;
                  return Decl;
               end;
            end if;
         end;
         return Nil_Node_Id;

      elsif Rec.Elem_Kind = An_Expression and then Rec.Expr_Kind = A_Selected_Component then
         declare
            Pref_Decl : constant Node_Id := Resolve_Dotted_Unit_Name (S, Rec.C1, Decorate);
            Sel_Name  : Name_Id := Rec.Name;
         begin
            if Node_Valid (Rec.C2) then
               Sel_Name := Get_Node (Rec.C2).Name;
            end if;
            if not Node_Valid (Pref_Decl) then
               return Nil_Node_Id;
            end if;
            declare
               Found : Node_Vecs.Vector :=
                 Scopes.Lookup_Selected (S, Pref_Decl, Sel_Name, Include_Priv => False);
            begin
               -- Also allow resolving private library child units in context clauses
               -- (e.g. `pragma Elaborate (Parent.Private_Child);` per RM 10.2.1(20)).
               if Node_Vecs.Is_Empty (Found) then
                  declare
                     Priv_Found : constant Node_Vecs.Vector :=
                       Scopes.Lookup_Selected (S, Pref_Decl, Sel_Name, Include_Priv => True);
                  begin
                     for PFI in Node_Vecs.First_Index (Priv_Found) .. Node_Vecs.Last_Index (Priv_Found) loop
                        declare
                           Cand : constant Node_Id := Node_Vecs.Element (Priv_Found, PFI);
                           CD   : constant Node_Id := Decl_Of_Def_Name (Cand);
                        begin
                           if Node_Valid (CD) and then Unit_Valid (Get_Node (CD).Unit)
                             and then Get_Unit (Get_Node (CD).Unit).Unit_Decl = CD
                           then
                              Node_Vecs.Append (Found, Cand);
                           end if;
                        end;
                     end loop;
                  end;
               end if;
               if not Node_Vecs.Is_Empty (Found) then
                  declare
                     Def  : constant Node_Id := Node_Vecs.First_Element (Found);
                     Decl : constant Node_Id := Decl_Of_Def_Name (Def);
                  begin
                     if Decorate then
                        Rec.Sem_Def  := Def;
                        Rec.Sem_Decl := Decl;
                        Set_Node (Expr, Rec);
                        if Node_Valid (Rec.C2) then
                           declare
                              SRec : Node_Rec := Get_Node (Rec.C2);
                           begin
                              SRec.Sem_Def  := Def;
                              SRec.Sem_Decl := Decl;
                              Set_Node (Rec.C2, SRec);
                           end;
                        end if;
                     end if;
                     return Decl;
                  end;
               end if;
            end;
         end;
         return Nil_Node_Id;
      end if;

      return Nil_Node_Id;
   end Resolve_Dotted_Unit_Name;

   -- Check RM 10.1.2(8): a private child unit may only be withed by a private
   -- descendant of its parent or by a body/subunit of a descendant of its parent.
   function Is_Private_With_Allowed
     (S          : Sem_Context;
      Client_U   : Unit_Id;
      Private_U  : Unit_Id) return Boolean
   is
      Client_Rec : constant Unit_Rec := Get_Unit (Client_U);
      Priv_Name  : constant String := To_Lower (To_String (Get_Unit (Private_U).Full_Name));
      Client_Str : constant String := To_Lower (To_String (Client_Rec.Full_Name));
      Last_Dot   : Natural := 0;
   begin
      for I in reverse Priv_Name'Range loop
         if Priv_Name (I) = '.' then
            Last_Dot := I;
            exit;
         end if;
      end loop;
      if Last_Dot = 0 then
         -- Root unit cannot be private; allow gracefully
         return True;
      end if;

      declare
         Parent_Prefix : constant String := Priv_Name (Priv_Name'First .. Last_Dot - 1);
         Is_In_Family  : constant Boolean :=
           Client_Str = Parent_Prefix
           or else (Client_Str'Length > Parent_Prefix'Length
                    and then Client_Str (Client_Str'First .. Client_Str'First + Parent_Prefix'Length - 1) = Parent_Prefix
                    and then Client_Str (Client_Str'First + Parent_Prefix'Length) = '.');
      begin
         if not Is_In_Family then
            return False;
         end if;
         declare
            Has_Separate_Spec : constant Boolean :=
              Unit_Valid (Client_Rec.Corresp_Decl)
              and then Client_Rec.Corresp_Decl /= Client_U;
         begin
            if Client_Rec.Is_Private_Unit
              or else Client_Rec.Kind in A_Subunit
              or else (Client_Rec.Kind in A_Library_Unit_Body and then Has_Separate_Spec)
            then
               return True;
            end if;
         end;

         -- RM 10.1.2(8), 10.1.1(12): A public descendant of a private child of
         -- Parent_Prefix is itself a private descendant of Parent_Prefix.
         -- Walk intermediate ancestor units strictly below Parent_Prefix.
         declare
            Chain : constant Str_Vecs.Vector := Split_Prefix_Chain (To_String (Client_Rec.Full_Name));
         begin
            for K in Str_Vecs.First_Index (Chain) .. Str_Vecs.Last_Index (Chain) - 1 loop
               declare
                  Anc_Str : constant String := To_String (Str_Vecs.Element (Chain, K));
               begin
                  if Anc_Str'Length > Parent_Prefix'Length then
                     declare
                        Anc_U : Unit_Id := Find_Unit (S.Ctx, Anc_Str, Want_Body => False);
                     begin
                        if not Unit_Valid (Anc_U) then
                           Anc_U := Ensure_Library_Unit (S, Anc_Str, Want_Body => False);
                        end if;
                        if Unit_Valid (Anc_U) and then Get_Unit (Anc_U).Is_Private_Unit then
                           return True;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;

         -- Also walk already-linked Parent_Unit chain strictly below Parent_Prefix
         declare
            Walk_U : Unit_Id := Client_Rec.Parent_Unit;
         begin
            for Step in 1 .. 64 loop
               exit when not Unit_Valid (Walk_U);
               declare
                  WRec : constant Unit_Rec := Get_Unit (Walk_U);
                  WStr : constant String   := To_Lower (To_String (WRec.Full_Name));
               begin
                  exit when WStr = Parent_Prefix or else WStr'Length <= Parent_Prefix'Length;
                  if WRec.Is_Private_Unit then
                     return True;
                  end if;
                  exit when WRec.Parent_Unit = Walk_U;
                  Walk_U := WRec.Parent_Unit;
               end;
            end loop;
         end;

         return False;
      end;
   end Is_Private_With_Allowed;

   procedure Process_Context_Clauses
     (S          : Sem_Context;
      Target_U   : Unit_Id;
      Clauses    : List_Slice;
      Is_Replay  : Boolean := False)
   is
      Withed_Low        : Str_Vecs.Vector;
      Pending_Use_Pkgs  : Node_Vecs.Vector;
      Pending_Use_Types : Node_Vecs.Vector;
   begin
      for I in 1 .. List_Length (Clauses) loop
         declare
            Cl : constant Node_Id := List_Item (Clauses, I);
         begin
            if Node_Valid (Cl) then
               declare
                  CRec : constant Node_Rec := Get_Node (Cl);
               begin
                  if CRec.Elem_Kind = A_Clause then
                     case CRec.Clause_Kind is
                        when A_With_Clause =>
                           for J in 1 .. List_Length (CRec.L1) loop
                              declare
                                 WN          : constant Node_Id := List_Item (CRec.L1, J);
                                 W_Full      : constant String := A95_Parser.Dotted_Name_Of (WN);
                                 Chain_Names : constant Str_Vecs.Vector := Split_Prefix_Chain (W_Full);
                                 Chain_Units : Unit_Vecs.Vector;
                                 Prev_Decl   : Node_Id := Nil_Node_Id;
                                 All_Found   : Boolean := True;
                              begin
                                 if not Is_Replay
                                   and then (To_Lower (W_Full) = "standard"
                                             or else (not Str_Vecs.Is_Empty (Chain_Names)
                                                      and then To_Lower (To_String (Str_Vecs.First_Element (Chain_Names))) = "standard"))
                                 then
                                    Sem_Error
                                      (S, WN,
                                       "cannot mention Standard in a with clause (RM 10.1.2(4))");
                                    All_Found := False;
                                 else
                                    for K in Str_Vecs.First_Index (Chain_Names) .. Str_Vecs.Last_Index (Chain_Names) loop
                                       declare
                                          Anc_Str  : constant String := To_String (Str_Vecs.Element (Chain_Names, K));
                                          Anc_U    : constant Unit_Id :=
                                            Ensure_Library_Unit (S, Anc_Str, Want_Body => False);
                                          Anc_Decl : Node_Id := Nil_Node_Id;
                                       begin
                                          Unit_Vecs.Append (Chain_Units, Anc_U);
                                          if Unit_Valid (Anc_U) then
                                             Anc_Decl := Get_Unit (Anc_U).Unit_Decl;
                                             if not Is_Replay then
                                                declare
                                                   Anc_Low : constant Unbounded_String :=
                                                     To_Unbounded_String (To_Lower (Anc_Str));
                                                begin
                                                   Str_Vecs.Append_Unique (Withed_Low, Anc_Low);
                                                end;
                                                Add_Unit_Supporter (Target_U, Anc_U);
                                                if Get_Unit (Anc_U).Is_Private_Unit
                                                  and then not Is_Private_With_Allowed (S, Target_U, Anc_U)
                                                then
                                                   Sem_Error
                                                     (S, WN,
                                                      "cannot with private library unit '"
                                                      & Anc_Str & "' here (RM 10.1.2)");
                                                end if;
                                             end if;

                                             if Node_Valid (Anc_Decl) then
                                                if K = Str_Vecs.First_Index (Chain_Names) then
                                                   -- Root library unit becomes directly visible in unit env
                                                   Scopes.Enter_Decl
                                                     (S,
                                                      First_Def_Name (Anc_Decl),
                                                      Allow_Over => True,
                                                      Check_Homo => False);
                                                elsif Node_Valid (Prev_Decl) then
                                                   -- Ensure child unit is registered in parent's symbol table
                                                   Scopes.Add_Owner_Sym
                                                     (S,
                                                      Prev_Decl,
                                                      First_Def_Name (Anc_Decl),
                                                      Is_Private => Get_Unit (Anc_U).Is_Private_Unit);
                                                end if;
                                             end if;
                                             Prev_Decl := Anc_Decl;
                                          else
                                             All_Found := False;
                                             if not Is_Replay then
                                                Sem_Error
                                                  (S, WN,
                                                   "library unit '" & Anc_Str & "' not found");
                                             end if;
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end if;

                                 if All_Found and then not Is_Replay then
                                    Decorate_Dotted_Unit_Expr (WN, Chain_Units);
                                 end if;
                              end;
                           end loop;

                        when A_Use_Package_Clause =>
                           for J in 1 .. List_Length (CRec.L1) loop
                              declare
                                 UN   : constant Node_Id := List_Item (CRec.L1, J);
                                 Pkg  : constant Node_Id :=
                                   Resolve_Dotted_Unit_Name (S, UN, Decorate => not Is_Replay);
                              begin
                                 if Node_Valid (Pkg) then
                                    if (Get_Node (Pkg).Decl_Kind = A_Package_Declaration or else Get_Node (Pkg).Decl_Kind = A_Package_Renaming_Declaration or else Get_Node (Pkg).Decl_Kind = A_Package_Instantiation or else Get_Node (Pkg).Decl_Kind = A_Formal_Package_Declaration or else Get_Node (Pkg).Decl_Kind = A_Formal_Package_Declaration_With_Box)
                                    then
                                       -- RM 8.4(7), 10.1.2(6): A use_clause in a context_clause
                                       -- does not make names visible within the same context_clause.
                                       Node_Vecs.Append (Pending_Use_Pkgs, Pkg);
                                    elsif not Is_Replay then
                                       Sem_Error
                                         (S, UN,
                                          "'" & A95_Parser.Dotted_Name_Of (UN)
                                          & "' is not a package in use clause");
                                    end if;
                                 elsif not Is_Replay then
                                    Sem_Error
                                      (S, UN,
                                       "undefined package '"
                                       & A95_Parser.Dotted_Name_Of (UN)
                                       & "' in use clause");
                                 end if;
                              end;
                           end loop;

                        when A_Use_Type_Clause =>
                           for J in 1 .. List_Length (CRec.L1) loop
                              declare
                                 TN : constant Node_Id := List_Item (CRec.L1, J);
                                 T  : Node_Id;
                              begin
                                 if Is_Replay then
                                    T := Resolve_Dotted_Unit_Name (S, TN, Decorate => False);
                                 else
                                    T := A95_Sem.Exprs.Resolve_Subtype_Mark (S, TN);
                                 end if;
                                 if Node_Valid (T) then
                                    Node_Vecs.Append (Pending_Use_Types, T);
                                 elsif not Is_Replay then
                                    Sem_Error
                                      (S, TN,
                                       "undefined type '"
                                       & A95_Parser.Dotted_Name_Of (TN)
                                       & "' in use type clause");
                                 end if;
                              end;
                           end loop;

                        when others =>
                           null;
                     end case;

                  elsif CRec.Elem_Kind = A_Pragma and then not Is_Replay then
                     -- RM 10.1.5(8): Configuration pragmas must appear before the first
                     -- compilation unit of a compilation.
                     declare
                        PN_U   : Unbounded_String := Null_Unbounded_String;
                        Is_Cfg : Boolean;
                     begin
                        if CRec.Name /= Nil_Name_Id then
                           PN_U := To_Unbounded_String (To_Lower (Name_Text (CRec.Name)));
                        end if;
                        declare
                           PN : constant String := To_String (PN_U);
                        begin
                        Is_Cfg :=
                          (PN = "suppress" and then List_Length (CRec.L1) = 1)
                          or else PN = "restrictions"
                          or else PN = "normalize_scalars"
                          or else PN = "locking_policy"
                          or else PN = "queuing_policy"
                          or else PN = "task_dispatching_policy"
                          or else PN = "reviewable";
                        if Is_Cfg and then Unit_Valid (Target_U) then
                           declare
                              Cur_File : constant Unbounded_String :=
                                Get_Unit (Target_U).Source_File;
                           begin
                              if Length (Cur_File) > 0 then
                                 for PU in Unit_Id (1) .. Target_U - 1 loop
                                    if Unit_Valid (PU)
                                      and then Get_Unit (PU).Source_File = Cur_File
                                      and then Node_Valid (Get_Unit (PU).Unit_Decl)
                                    then
                                       Sem_Error
                                         (S, Cl,
                                          "configuration pragma '" & PN
                                          & "' must appear before the first compilation unit (RM 10.1.5(8))");
                                       exit;
                                    end if;
                                 end loop;
                              end if;
                           end;
                        end if;
                        end;
                     end;
                     if (CRec.Pragma_Kind = An_Elaborate_Pragma or else CRec.Pragma_Kind = An_Elaborate_All_Pragma) then
                        for J in 1 .. List_Length (CRec.L1) loop
                           declare
                              Assoc : constant Node_Id := List_Item (CRec.L1, J);
                           begin
                              if Node_Valid (Assoc) and then Node_Valid (Get_Node (Assoc).C2) then
                                 declare
                                    Arg_N     : constant Node_Id := Get_Node (Assoc).C2;
                                    Arg_Name  : constant String  := A95_Parser.Dotted_Name_Of (Arg_N);
                                    Arg_Low   : constant Unbounded_String :=
                                      To_Unbounded_String (To_Lower (Arg_Name));
                                    Ref_D     : constant Node_Id :=
                                      Resolve_Dotted_Unit_Name (S, Arg_N, Decorate => True);
                                    Ref_U     : Unit_Id := Nil_Unit_Id;
                                    Canon_Low : Unbounded_String := Null_Unbounded_String;
                                    Is_Withed : Boolean;
                                 begin
                                    if Node_Valid (Ref_D) then
                                       Ref_U := Get_Node (Ref_D).Unit;
                                    end if;
                                    if Unit_Valid (Ref_U) and then Get_Unit (Ref_U).Unit_Decl = Ref_D then
                                       Canon_Low :=
                                         To_Unbounded_String (To_Lower (To_String (Get_Unit (Ref_U).Full_Name)));
                                    end if;
                                    Is_Withed :=
                                      Length (Canon_Low) > 0
                                      and then (Str_Vecs.Contains (Withed_Low, Canon_Low)
                                                or else Str_Vecs.Contains (Withed_Low, Arg_Low));
                                    if not Node_Valid (Ref_D) or else not Is_Withed then
                                       Sem_Error
                                         (S, Arg_N,
                                          "pragma Elaborate argument '"
                                          & Arg_Name
                                          & "' is not mentioned in a with clause (RM 10.2.1(20))");
                                    else
                                       declare
                                          TU_Rec : Unit_Rec := Get_Unit (Target_U);
                                       begin
                                          if CRec.Pragma_Kind = An_Elaborate_Pragma then
                                             Str_Vecs.Append_Unique (TU_Rec.Elab_Units, Canon_Low);
                                          else
                                             Str_Vecs.Append_Unique (TU_Rec.Elab_All_Units, Canon_Low);
                                          end if;
                                          Set_Unit (Target_U, TU_Rec);
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                     end if;
                     A95_Sem.Decls.Analyze_Pragma (S, Cl);
                  end if;
               end;
            end if;
         end;
      end loop;

      for I in Node_Vecs.First_Index (Pending_Use_Pkgs) .. Node_Vecs.Last_Index (Pending_Use_Pkgs) loop
         Scopes.Add_Use_Package (S, Node_Vecs.Element (Pending_Use_Pkgs, I));
      end loop;
      for I in Node_Vecs.First_Index (Pending_Use_Types) .. Node_Vecs.Last_Index (Pending_Use_Types) loop
         Scopes.Add_Use_Type (S, Node_Vecs.Element (Pending_Use_Types, I));
      end loop;
   end Process_Context_Clauses;

   -- Find a matching body stub in a parent declarative list for a subunit
   function Find_Matching_Stub
     (Par_Decl   : Node_Id;
      Sub_Kind   : Unit_Kinds;
      Sub_Name   : Name_Id) return Node_Id
   is
      Target_Key : constant String := To_Lower (Name_Text (Sub_Name));
      Expected_K : Declaration_Kinds := Not_A_Declaration;

      function Search_Slice (Sl : List_Slice) return Node_Id is
      begin
         for I in 1 .. List_Length (Sl) loop
            declare
               Item : constant Node_Id := List_Item (Sl, I);
            begin
               if Node_Valid (Item) then
                  declare
                     IR : constant Node_Rec := Get_Node (Item);
                  begin
                     if IR.Elem_Kind = A_Declaration
                       and then IR.Decl_Kind = Expected_K
                     then
                        declare
                           Def : constant Node_Id := First_Def_Name (Item);
                        begin
                           if Node_Valid (Def)
                             and then To_Lower (Name_Text (Get_Node (Def).Name)) = Target_Key
                           then
                              return Item;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
         return Nil_Node_Id;
      end Search_Slice;

   begin
      if not Node_Valid (Par_Decl) or else Target_Key'Length = 0 then
         return Nil_Node_Id;
      end if;

      case Sub_Kind is
         when A_Procedure_Body_Subunit => Expected_K := A_Procedure_Body_Stub;
         when A_Function_Body_Subunit  => Expected_K := A_Function_Body_Stub;
         when A_Package_Body_Subunit   => Expected_K := A_Package_Body_Stub;
         when A_Task_Body_Subunit      => Expected_K := A_Task_Body_Stub;
         when A_Protected_Body_Subunit => Expected_K := A_Protected_Body_Stub;
         when others                   => return Nil_Node_Id;
      end case;

      declare
         PRec : constant Node_Rec := Get_Node (Par_Decl);
         Res  : Node_Id := Nil_Node_Id;
      begin
         case PRec.Decl_Kind is
            when A_Package_Body_Declaration
               | A_Task_Body_Declaration
               | A_Protected_Body_Declaration =>
               Res := Search_Slice (PRec.L2);
            when A_Procedure_Body_Declaration
               | A_Function_Body_Declaration =>
               Res := Search_Slice (PRec.L3);
            when others =>
               Res := Search_Slice (PRec.L2);
               if not Node_Valid (Res) then
                  Res := Search_Slice (PRec.L3);
               end if;
         end case;
         return Res;
      end;
   end Find_Matching_Stub;

   -- =========================================================================
   -- Analyze_Unit & Analyze_Units
   -- =========================================================================

   procedure Analyze_Unit (S : Sem_Context; U : Unit_Id) is
      URec : Unit_Rec;
      Decl : Node_Id;
   begin
      if not Unit_Valid (U) then
         return;
      end if;

      URec := Get_Unit (U);

      if URec.Kind = A_Configuration_Compilation then
         for I in 1 .. List_Length (URec.Comp_Pragmas) loop
            A95_Sem.Decls.Analyze_Pragma (S, List_Item (URec.Comp_Pragmas, I));
         end loop;
         return;
      end if;

      if (URec.Kind = Not_A_Unit or else URec.Kind = A_Nonexistent_Declaration or else URec.Kind = A_Nonexistent_Body or else URec.Kind = An_Unknown_Unit) then
         return;
      end if;

      Decl := URec.Unit_Decl;
      if not Node_Valid (Decl) then
         return;
      end if;

      -- RM 10.1.1(4-5), 10.1.3(3): Library subprogram or subunit cannot have an
      -- operator symbol as its defining program unit name.
      declare
         DR   : constant Node_Rec := Get_Node (Decl);
         UDef : constant Node_Id  := First_Def_Name (Decl);
      begin
         if DR.Elem_Kind = A_Declaration
           and then (DR.Decl_Kind = A_Procedure_Declaration or else DR.Decl_Kind = A_Function_Declaration or else DR.Decl_Kind = A_Procedure_Body_Declaration or else DR.Decl_Kind = A_Function_Body_Declaration or else DR.Decl_Kind = A_Procedure_Renaming_Declaration or else DR.Decl_Kind = A_Function_Renaming_Declaration)
           and then Node_Valid (UDef)
         then
            declare
               UDR : constant Node_Rec := Get_Node (UDef);
               Is_Op_Name : constant Boolean :=
                 UDR.Def_Name_Kind = A_Defining_Operator_Symbol
                 or else (UDR.Def_Name_Kind = A_Defining_Expanded_Name
                          and then Node_Valid (UDR.C2)
                          and then Get_Node (UDR.C2).Def_Name_Kind = A_Defining_Operator_Symbol);
            begin
               if Is_Op_Name then
                  Sem_Error
                    (S, UDef,
                     "library unit or subunit cannot have an operator symbol as its designator (RM 10.1.1(5), 10.1.3(3))");
               end if;
            end;
         end if;
      end;

      if Node_Sets.Contains (S.Analyzed_Units, Decl) then
         Cache_Well_Known_Std_Handles (S, U);
         return;
      end if;

      if Node_Sets.Contains (S.Loading_Units, Decl) then
         Sem_Error
           (S, Decl,
            "circular unit dependency involving '" & To_String (URec.Full_Name) & "'");
         return;
      end if;

      Node_Sets.Include (S.Loading_Units, Decl);

      -- Save caller compilation-unit context so recursive Ensure_Library_Unit
      -- calls analyze each unit in a clean, isolated environment.
      declare
         Saved_Unit        : constant Unit_Id          := S.Cur_Unit;
         Saved_File        : constant Unbounded_String := S.Cur_File;
         Saved_Acc_Level   : constant Natural          := S.Cur_Acc_Level;
         Saved_In_Gen_Decl : constant Boolean          := S.In_Generic_Decl;
         Saved_In_Gen_Body : constant Boolean          := S.In_Generic_Body;
         Saved_In_Inst_B   : constant Boolean          := S.In_Inst_Body;
         Saved_In_Handler  : constant Boolean          := S.In_Handler;
         Saved_In_Priv     : constant Boolean          := S.In_Private_Part;
         Saved_Scopes      : constant Scope_Vecs.Vector := S.Scopes;
         Saved_Loops       : constant Loop_Ctx_Vecs.Vector := S.Loop_Stack;
         Saved_Subps       : constant Subp_Ctx_Vecs.Vector := S.Subp_Stack;

         Full_Str    : constant String  := To_String (URec.Full_Name);
         Is_Subunit  : constant Boolean := URec.Kind in A_Subunit;
         Is_Lib_Body : constant Boolean := URec.Kind in A_Library_Unit_Body;
         Has_Dot     : Boolean := False;
         Spec_U      : Unit_Id := Nil_Unit_Id;
         Env_Scope_Idx : Positive;

         procedure Restore_State is
         begin
            S.Cur_Unit        := Saved_Unit;
            S.Cur_File        := Saved_File;
            S.Cur_Acc_Level   := Saved_Acc_Level;
            S.In_Generic_Decl := Saved_In_Gen_Decl;
            S.In_Generic_Body := Saved_In_Gen_Body;
            S.In_Inst_Body    := Saved_In_Inst_B;
            S.In_Handler      := Saved_In_Handler;
            S.In_Private_Part := Saved_In_Priv;
            S.Scopes          := Saved_Scopes;
            S.Loop_Stack      := Saved_Loops;
            S.Subp_Stack      := Saved_Subps;
            Node_Sets.Exclude (S.Loading_Units, Decl);
         end Restore_State;

      begin
         -- Reset to just SK_Standard (scope #1)
         Scope_Vecs.Clear (S.Scopes);
         if not Scope_Vecs.Is_Empty (Saved_Scopes) then
            Scope_Vecs.Append (S.Scopes, Scope_Vecs.First_Element (Saved_Scopes));
         end if;
         S.Cur_Unit        := U;
         S.Cur_File        := URec.Source_File;
         S.Cur_Acc_Level   := 0;
         S.In_Generic_Decl := False;
         S.In_Generic_Body := False;
         S.In_Inst_Body    := False;
         S.In_Handler      := False;
         S.In_Private_Part := False;
         Loop_Ctx_Vecs.Clear (S.Loop_Stack);
         Subp_Ctx_Vecs.Clear (S.Subp_Stack);

         -- Push compilation unit environment scope (holds withed root units & context uses)
         Scopes.Push_Scope (S, SK_Unit_Env, Owner => Decl, Bump_Acc => False);
         Env_Scope_Idx := Scope_Vecs.Last_Index (S.Scopes);

         -- 1. If this is a library unit body, ensure its spec is loaded first so we
         --    know whether it is private and can inherit its context clauses (RM 10.1.2(7)).
         --    Check for an existing spec unit or spec source file first so body-only
         --    subprograms do not recursively re-parse themselves as their own spec.
         if Is_Lib_Body then
            Spec_U := Find_Unit (S.Ctx, Full_Str, Want_Body => False);
            if Unit_Valid (Spec_U)
              or else Find_Unit_Source_File (S, Full_Str, Want_Body => False)'Length > 0
            then
               Spec_U := Ensure_Library_Unit (S, Full_Str, Want_Body => False);
            end if;
            if Unit_Valid (Spec_U) and then Spec_U /= U then
               declare
                  Spec_Rec : Unit_Rec := Get_Unit (Spec_U);
               begin
                  URec := Get_Unit (U);
                  URec.Corresp_Decl := Spec_U;
                  if Spec_Rec.Is_Private_Unit then
                     URec.Is_Private_Unit := True;
                     URec.Class           := A_Private_Body;
                  end if;
                  if Spec_Rec.Is_Pure then
                     URec.Is_Pure := True;
                  end if;
                  if Spec_Rec.Is_Preelaborate then
                     URec.Is_Preelaborate := True;
                  end if;
                  Set_Unit (U, URec);

                  Spec_Rec.Corresp_Body := U;
                  Set_Unit (Spec_U, Spec_Rec);

                  Add_Unit_Supporter (U, Spec_U);

                  -- Inherit context clauses from corresponding spec
                  Process_Context_Clauses (S, U, Spec_Rec.Context_Clauses, Is_Replay => True);
               end;
            elsif URec.Kind = A_Package_Body then
               Sem_Error
                 (S, Decl,
                  "package body '" & Full_Str & "' has no corresponding package specification");
            end if;
         end if;

         -- 2. Process this unit's own context clauses (with / use / use type / pragmas)
         Process_Context_Clauses (S, U, URec.Context_Clauses, Is_Replay => False);

         -- Check if child unit (contains '.' and is not a subunit)
         if not Is_Subunit then
            for CI in Full_Str'Range loop
               if Full_Str (CI) = '.' then
                  Has_Dot := True;
                  exit;
               end if;
            end loop;
         end if;

         -- 3. Handle Child Unit parent chain (RM 10.1.1, 10.1.2, 8.2)
         if Has_Dot then
            declare
               Chain             : constant Str_Vecs.Vector := Split_Prefix_Chain (Full_Str);
               Anc_Units         : Unit_Vecs.Vector;
               Has_Separate_Spec : constant Boolean :=
                 Unit_Valid (URec.Corresp_Decl) and then URec.Corresp_Decl /= U;
               Need_Priv         : constant Boolean :=
                 URec.Is_Private_Unit or else (Is_Lib_Body and then Has_Separate_Spec);
            begin
               -- First ensure all ancestor units exist so we can compute per-ancestor
               -- private visibility (RM 10.1.1(12): a public child of a private child
               -- sees the private parts of ancestors above the private child).
               for K in Str_Vecs.First_Index (Chain) .. Str_Vecs.Last_Index (Chain) - 1 loop
                  declare
                     Anc_Str : constant String  := To_String (Str_Vecs.Element (Chain, K));
                     Anc_U   : constant Unit_Id :=
                       Ensure_Library_Unit (S, Anc_Str, Want_Body => False);
                  begin
                     Unit_Vecs.Append (Anc_Units, Anc_U);
                  end;
               end loop;

               -- Ancestors are Chain (1 .. Last - 1)
               for K in Str_Vecs.First_Index (Chain) .. Str_Vecs.Last_Index (Chain) - 1 loop
                  declare
                     Anc_Str       : constant String  := To_String (Str_Vecs.Element (Chain, K));
                     Anc_U         : constant Unit_Id := Unit_Vecs.Element (Anc_Units, K);
                     Anc_Decl      : Node_Id;
                     Anc_Need_Priv : Boolean := Need_Priv;
                  begin
                     if not Anc_Need_Priv then
                        for M in K + 1 .. Str_Vecs.Last_Index (Chain) - 1 loop
                           if Unit_Valid (Unit_Vecs.Element (Anc_Units, M))
                             and then Get_Unit (Unit_Vecs.Element (Anc_Units, M)).Is_Private_Unit
                           then
                              Anc_Need_Priv := True;
                              exit;
                           end if;
                        end loop;
                     end if;
                     if Unit_Valid (Anc_U) then
                        Anc_Decl := Get_Unit (Anc_U).Unit_Decl;
                        Add_Unit_Supporter (U, Anc_U);

                        -- Replay ancestor's context clauses into SK_Unit_Env
                        declare
                           Cur_Depth : constant Natural := Natural (Scope_Vecs.Length (S.Scopes));
                           Saved_Top : Scope_Vecs.Vector;
                        begin
                           -- Temporarily move back to SK_Unit_Env so ancestor uses/withs land there
                           while Natural (Scope_Vecs.Length (S.Scopes)) > Env_Scope_Idx loop
                              Scope_Vecs.Append (Saved_Top, Scope_Vecs.Last_Element (S.Scopes));
                              Scope_Vecs.Delete_Last (S.Scopes);
                           end loop;
                           Process_Context_Clauses
                             (S, U, Get_Unit (Anc_U).Context_Clauses, Is_Replay => True);
                           if K = Str_Vecs.First_Index (Chain) and then Node_Valid (Anc_Decl) then
                              Scopes.Enter_Decl
                                (S, First_Def_Name (Anc_Decl), Allow_Over => True, Check_Homo => False);
                           end if;
                           while not Scope_Vecs.Is_Empty (Saved_Top) loop
                              Scope_Vecs.Append (S.Scopes, Scope_Vecs.Last_Element (Saved_Top));
                              Scope_Vecs.Delete_Last (Saved_Top);
                           end loop;
                           pragma Unreferenced (Cur_Depth);
                        end;

                        -- Open ancestor declarative region on scope stack
                        if Node_Valid (Anc_Decl) then
                           declare
                              Anc_SK : Scope_Kind := SK_Package_Vis;
                           begin
                              if Anc_Need_Priv then
                                 Anc_SK := SK_Package_Priv;
                              end if;
                              Scopes.Push_Scope
                                (S,
                                 Kind     => Anc_SK,
                                 Owner    => Anc_Decl,
                                 Bump_Acc => False);
                           end;
                           Scopes.Open_Owner_Symbols (S, Anc_Decl, Include_Priv => Anc_Need_Priv);

                           -- Immediate parent link & child registration
                           if K = Str_Vecs.Last_Index (Chain) - 1 then
                              URec := Get_Unit (U);
                              URec.Parent_Unit := Anc_U;
                              Set_Unit (U, URec);
                              Add_Unit_Child (Anc_U, U);

                              if not Is_Lib_Body or else not Has_Separate_Spec then
                                 Scopes.Add_Owner_Sym
                                   (S,
                                    Anc_Decl,
                                    First_Def_Name (Decl),
                                    Is_Private => URec.Is_Private_Unit);
                              end if;
                           end if;
                        end if;
                     else
                        Sem_Error
                          (S, Decl,
                           "parent unit '" & Anc_Str
                           & "' not found for child unit '" & Full_Str & "'");
                     end if;
                  end;
               end loop;

               -- Decorate Defining_Prefix (C1) of A_Defining_Expanded_Name
               declare
                  Def_N : constant Node_Id := First_Def_Name (Decl);
               begin
                  if Node_Valid (Def_N)
                    and then Get_Node (Def_N).Def_Name_Kind = A_Defining_Expanded_Name
                    and then Node_Valid (Get_Node (Def_N).C1)
                  then
                     Decorate_Dotted_Unit_Expr (Get_Node (Def_N).C1, Anc_Units);
                  end if;
               end;
            end;
         end if;

         -- For library unit body with a spec, make sure the spec's defining name is
         -- directly visible in the current scope so Analyze_Package_Body / Analyze_Subp_Body
         -- can locate and check conformance against it.
         if Is_Lib_Body and then Unit_Valid (Spec_U) and then Spec_U /= U then
            declare
               Spec_Decl : constant Node_Id := Get_Unit (Spec_U).Unit_Decl;
            begin
               if Node_Valid (Spec_Decl) then
                  declare
                     BK : constant Declaration_Kinds := Get_Node (URec.Unit_Decl).Decl_Kind;
                     SK : constant Declaration_Kinds := Get_Node (Spec_Decl).Decl_Kind;
                  begin
                     -- RM 10.1.4(3-4): A library subprogram body completes a prior library
                     -- subprogram (or generic subprogram) declaration; if the prior unit was
                     -- an instantiation or body, the new body replaces it as standalone.
                     if (BK = A_Procedure_Body_Declaration or else BK = A_Function_Body_Declaration) then
                        if (SK = A_Procedure_Declaration or else SK = A_Function_Declaration or else SK = A_Generic_Procedure_Declaration or else SK = A_Generic_Function_Declaration)
                        then
                           Scopes.Enter_Decl
                             (S,
                              First_Def_Name (Spec_Decl),
                              Allow_Over => True,
                              Check_Homo => False);
                           if (BK = A_Procedure_Body_Declaration
                               and then (SK /= A_Procedure_Declaration and then SK /= A_Generic_Procedure_Declaration))
                             or else (BK = A_Function_Body_Declaration
                                      and then (SK /= A_Function_Declaration and then SK /= A_Generic_Function_Declaration))
                           then
                              Sem_Error
                                (S, URec.Unit_Decl,
                                 "library subprogram body kind does not match its specification (RM 10.1.4(3))");
                           else
                              declare
                                 UDR : Node_Rec := Get_Node (URec.Unit_Decl);
                              begin
                                 UDR.Sem_Decl := Spec_Decl;
                                 Set_Node (URec.Unit_Decl, UDR);
                              end;
                           end if;
                        end if;
                     else
                        Scopes.Enter_Decl
                          (S,
                           First_Def_Name (Spec_Decl),
                           Allow_Over => True,
                           Check_Homo => False);
                     end if;
                  end;
               end if;
            end;
         end if;

         -- 4. Handle Subunits: `separate (Parent) proper_body` (RM 10.1.3)
         if Is_Subunit then
            declare
               Par_Name : constant String := To_String (URec.Separate_Parent);
               Par_U    : Unit_Id := Ensure_Library_Unit (S, Par_Name, Want_Body => True);

               function Scope_Kind_For_Decl (D : Node_Id) return Scope_Kind is
               begin
                  if not Node_Valid (D) then
                     return SK_Package_Body;
                  end if;
                  case Get_Node (D).Decl_Kind is
                     when A_Package_Declaration | A_Generic_Package_Declaration =>
                        return SK_Package_Priv;
                     when A_Package_Body_Declaration =>
                        return SK_Package_Body;
                     when A_Procedure_Declaration
                        | A_Function_Declaration
                        | A_Generic_Procedure_Declaration
                        | A_Generic_Function_Declaration
                        | A_Procedure_Body_Declaration
                        | A_Function_Body_Declaration =>
                        return SK_Subprogram;
                     when A_Task_Type_Declaration
                        | A_Single_Task_Declaration
                        | A_Task_Body_Declaration =>
                        return SK_Task;
                     when A_Protected_Type_Declaration
                        | A_Single_Protected_Declaration
                        | A_Protected_Body_Declaration =>
                        return SK_Protected;
                     when others =>
                        return SK_Package_Body;
                  end case;
               end Scope_Kind_For_Decl;

               function Unit_In_Vec (V : Unit_Vecs.Vector; Target : Unit_Id) return Boolean is
               begin
                  for VI in Unit_Vecs.First_Index (V) .. Unit_Vecs.Last_Index (V) loop
                     if Unit_Vecs.Element (V, VI) = Target then
                        return True;
                     end if;
                  end loop;
                  return False;
               end Unit_In_Vec;
            begin
               if not Unit_Valid (Par_U) then
                  Par_U := Ensure_Library_Unit (S, Par_Name, Want_Body => False);
               end if;

               if Unit_Valid (Par_U) then
                  declare
                     Anc_Units : Unit_Vecs.Vector; -- innermost (Par_U) -> outermost root
                     Cur_U     : Unit_Id := Par_U;
                     Par_Rec   : constant Unit_Rec := Get_Unit (Par_U);
                     Par_Decl  : constant Node_Id  := Par_Rec.Unit_Decl;
                  begin
                     -- Collect the full ancestor chain up through Separate_Parent / Parent_Unit
                     for Step in 1 .. 64 loop
                        exit when not Unit_Valid (Cur_U) or else Unit_In_Vec (Anc_Units, Cur_U);
                        Unit_Vecs.Append (Anc_Units, Cur_U);
                        declare
                           CR   : constant Unit_Rec := Get_Unit (Cur_U);
                           Next : Unit_Id := Nil_Unit_Id;
                        begin
                           if CR.Kind in A_Subunit and then Length (CR.Separate_Parent) > 0 then
                              if Unit_Valid (CR.Parent_Unit) and then CR.Parent_Unit /= Cur_U then
                                 Next := CR.Parent_Unit;
                              else
                                 Next := Ensure_Library_Unit
                                   (S, To_String (CR.Separate_Parent), Want_Body => True);
                                 if not Unit_Valid (Next) then
                                    Next := Ensure_Library_Unit
                                      (S, To_String (CR.Separate_Parent), Want_Body => False);
                                 end if;
                              end if;
                           elsif Unit_Valid (CR.Parent_Unit) and then CR.Parent_Unit /= Cur_U then
                              Next := CR.Parent_Unit;
                           end if;
                           exit when not Unit_Valid (Next);
                           Cur_U := Next;
                        end;
                     end loop;

                     URec := Get_Unit (U);
                     URec.Parent_Unit := Par_U;
                     Set_Unit (U, URec);
                     Add_Unit_Supporter (U, Par_U);
                     Add_Unit_Subunit (Par_U, U);

                     -- 4a. Replay context clauses of all ancestors into SK_Unit_Env
                     --     in outermost-to-innermost order (RM 10.1.3(10))
                     for Idx in reverse Unit_Vecs.First_Index (Anc_Units) .. Unit_Vecs.Last_Index (Anc_Units) loop
                        declare
                           Anc_U    : constant Unit_Id  := Unit_Vecs.Element (Anc_Units, Idx);
                           Anc_Rec  : constant Unit_Rec := Get_Unit (Anc_U);
                           Anc_Spec : constant Unit_Id  := Anc_Rec.Corresp_Decl;
                        begin
                           if Unit_Valid (Anc_Spec) and then Anc_Spec /= Anc_U then
                              Process_Context_Clauses
                                (S, U, Get_Unit (Anc_Spec).Context_Clauses, Is_Replay => True);
                           end if;
                           Process_Context_Clauses
                             (S, U, Anc_Rec.Context_Clauses, Is_Replay => True);

                           -- Ensure outermost root library unit name is directly visible
                           if Idx = Unit_Vecs.Last_Index (Anc_Units) then
                              declare
                                 Root_D : Node_Id := Anc_Rec.Unit_Decl;
                              begin
                                 if Unit_Valid (Anc_Spec)
                                   and then Node_Valid (Get_Unit (Anc_Spec).Unit_Decl)
                                 then
                                    Root_D := Get_Unit (Anc_Spec).Unit_Decl;
                                 end if;
                                 if Node_Valid (Root_D) and then Node_Valid (First_Def_Name (Root_D)) then
                                    Scopes.Enter_Decl
                                      (S,
                                       First_Def_Name (Root_D),
                                       Allow_Over => True,
                                       Check_Homo => False);
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;

                     -- 4b. Open each ancestor's spec and body declarative regions
                     --     in outermost-to-innermost order (RM 10.1.3(10)), replaying
                     --     declarative-part use / use type clauses up to the stub.
                     declare
                        procedure Replay_Decl_Use_Clauses
                          (Items   : List_Slice;
                           Stop_At : Node_Id := Nil_Node_Id)
                        is
                        begin
                           for UI in 1 .. List_Length (Items) loop
                              declare
                                 It : constant Node_Id := List_Item (Items, UI);
                              begin
                                 exit when Node_Valid (Stop_At) and then It = Stop_At;
                                 if Node_Valid (It) and then Get_Node (It).Elem_Kind = A_Clause then
                                    declare
                                       CR : constant Node_Rec := Get_Node (It);
                                    begin
                                       if CR.Clause_Kind = A_Use_Package_Clause then
                                          for J in 1 .. List_Length (CR.L1) loop
                                             declare
                                                Nm  : constant Node_Id := List_Item (CR.L1, J);
                                                Pkg : Node_Id := Nil_Node_Id;
                                             begin
                                                if Node_Valid (Nm) then
                                                   Pkg := Get_Node (Nm).Sem_Decl;
                                                   if Node_Valid (Pkg) then
                                                      Scopes.Add_Use_Package (S, Pkg);
                                                   end if;
                                                end if;
                                             end;
                                          end loop;
                                       elsif CR.Clause_Kind = A_Use_Type_Clause then
                                          for J in 1 .. List_Length (CR.L1) loop
                                             declare
                                                Mark : constant Node_Id := List_Item (CR.L1, J);
                                                TD   : Node_Id := Nil_Node_Id;
                                             begin
                                                if Node_Valid (Mark) then
                                                   TD := Get_Node (Mark).Sem_Type;
                                                   if not Node_Valid (TD) then
                                                      TD := Get_Node (Mark).Sem_Decl;
                                                   end if;
                                                   if Node_Valid (TD) then
                                                      Scopes.Add_Use_Type (S, TD);
                                                   end if;
                                                end if;
                                             end;
                                          end loop;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end loop;
                        end Replay_Decl_Use_Clauses;
                     begin
                     for Idx in reverse Unit_Vecs.First_Index (Anc_Units) .. Unit_Vecs.Last_Index (Anc_Units) loop
                        declare
                           Anc_U     : constant Unit_Id  := Unit_Vecs.Element (Anc_Units, Idx);
                           Anc_Rec   : constant Unit_Rec := Get_Unit (Anc_U);
                           Anc_Decl  : constant Node_Id  := Anc_Rec.Unit_Decl;
                           Anc_Spec  : constant Unit_Id  := Anc_Rec.Corresp_Decl;
                           Spec_Decl : Node_Id := Nil_Node_Id;
                        begin
                           if Unit_Valid (Anc_Spec)
                             and then Anc_Spec /= Anc_U
                             and then Node_Valid (Get_Unit (Anc_Spec).Unit_Decl)
                           then
                              Spec_Decl := Get_Unit (Anc_Spec).Unit_Decl;
                           elsif Node_Valid (Anc_Decl)
                             and then Node_Valid (Get_Node (Anc_Decl).Sem_Decl)
                             and then Get_Node (Anc_Decl).Sem_Decl /= Anc_Decl
                             and then Get_Node (Get_Node (Anc_Decl).Sem_Decl).Decl_Kind not in A_Body_Stub
                           then
                              Spec_Decl := Get_Node (Anc_Decl).Sem_Decl;
                           end if;

                           if Node_Valid (Spec_Decl) then
                              declare
                                 SK : constant Scope_Kind := Scope_Kind_For_Decl (Spec_Decl);
                                 SR : constant Node_Rec   := Get_Node (Spec_Decl);
                              begin
                                 Scopes.Push_Scope (S, SK, Owner => Spec_Decl, Bump_Acc => False);
                                 Scopes.Open_Owner_Symbols (S, Spec_Decl, Include_Priv => True);
                                 if (SR.Decl_Kind = A_Package_Declaration or else SR.Decl_Kind = A_Generic_Package_Declaration)
                                 then
                                    Replay_Decl_Use_Clauses (SR.L2);
                                    Replay_Decl_Use_Clauses (SR.L3);
                                 end if;
                              end;
                           end if;

                           if Node_Valid (Anc_Decl) and then Anc_Decl /= Spec_Decl then
                              declare
                                 BK        : constant Scope_Kind := Scope_Kind_For_Decl (Anc_Decl);
                                 Sym_Owner : Node_Id := Anc_Decl;
                                 Stub_N    : Node_Id := Nil_Node_Id;
                                 AR        : constant Node_Rec := Get_Node (Anc_Decl);
                              begin
                                 -- RM 10.1.3(10): For the immediate parent body of a subunit,
                                 -- only declarations visible at the body stub are visible in
                                 -- the subunit (not declarations appearing after the stub).
                                 if Idx = Unit_Vecs.First_Index (Anc_Units) and then Node_Valid (Par_Decl) then
                                    declare
                                       Sub_Def : constant Node_Id := First_Def_Name (Decl);
                                    begin
                                       if Node_Valid (Sub_Def) then
                                          Stub_N := Find_Matching_Stub
                                            (Par_Decl, URec.Kind, Get_Node (Sub_Def).Name);
                                       end if;
                                       if Node_Valid (Stub_N) and then Owner_Sym_Maps.Contains (S.All_Syms, Stub_N) then
                                          Sym_Owner := Stub_N;
                                       end if;
                                    end;
                                 end if;
                                 Scopes.Push_Scope
                                   (S,
                                    BK,
                                    Owner    => Anc_Decl,
                                    Bump_Acc => ((BK = SK_Subprogram or else BK = SK_Task)));
                                 Scopes.Open_Owner_Symbols (S, Sym_Owner, Include_Priv => True);
                                 if (AR.Decl_Kind = A_Procedure_Body_Declaration or else AR.Decl_Kind = A_Function_Body_Declaration or else AR.Decl_Kind = A_Package_Body_Declaration or else AR.Decl_Kind = A_Task_Body_Declaration or else AR.Decl_Kind = A_Protected_Body_Declaration)
                                 then
                                    Replay_Decl_Use_Clauses (AR.L3, Stop_At => Stub_N);
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                     end;

                     -- 4c. Locate matching body stub in immediate parent and link stub <-> subunit
                     if Node_Valid (Par_Decl) then
                        declare
                           Sub_Def : constant Node_Id := First_Def_Name (Decl);
                           Stub    : Node_Id := Nil_Node_Id;
                        begin
                           if Node_Valid (Sub_Def) then
                              Stub := Find_Matching_Stub (Par_Decl, URec.Kind, Get_Node (Sub_Def).Name);
                           end if;
                           if Node_Valid (Stub) then
                              declare
                                 SRec : Node_Rec := Get_Node (Stub);
                                 DRec : Node_Rec := Get_Node (Decl);
                              begin
                                 SRec.Sem_Body := Decl;
                                 Set_Node (Stub, SRec);

                                 if Node_Valid (SRec.Sem_Decl) then
                                    DRec.Sem_Decl := SRec.Sem_Decl;
                                 else
                                    DRec.Sem_Decl := Stub;
                                 end if;
                                 Set_Node (Decl, DRec);

                                 Node_Node_Maps.Include (S.Subunit_Map, Stub, Decl);

                                 -- Ensure spec (or stub) is in current scope for body checking
                                 if Node_Valid (SRec.Sem_Decl) then
                                    Scopes.Enter_Decl
                                      (S, First_Def_Name (SRec.Sem_Decl), Allow_Over => True, Check_Homo => False);
                                 else
                                    Scopes.Enter_Decl
                                      (S, First_Def_Name (Stub), Allow_Over => True, Check_Homo => False);
                                 end if;
                              end;
                           else
                              Sem_Error
                                (S, Decl,
                                 "no matching body stub for subunit '"
                                 & Full_Str & "' in '" & Par_Name & "'");
                           end if;
                        end;
                     end if;
                  end;
               else
                  Sem_Error
                    (S, Decl,
                     "parent unit '" & Par_Name
                     & "' not found for subunit '" & Full_Str & "'");
               end if;
            end;
         end if;

         -- 5. Dispatch the unit declaration to Decls or Generics
         case Get_Node (Decl).Decl_Kind is
            when A_Generic_Package_Declaration
               | A_Generic_Procedure_Declaration
               | A_Generic_Function_Declaration =>
               A95_Sem.Generics.Analyze_Generic_Decl (S, Decl);

            when A_Package_Instantiation
               | A_Procedure_Instantiation
               | A_Function_Instantiation =>
               A95_Sem.Generics.Analyze_Generic_Instantiation (S, Decl);

            when others =>
               A95_Sem.Decls.Analyze_Decl (S, Decl, Is_Private => URec.Is_Private_Unit);
         end case;

         -- 5a. RM 10.1.4(4), 8.3(26): Root library units are declared directly in
         --     Standard; reject collisions / homographs with predefined declarations
         --     in Standard (while permitting overloadable subprograms with distinct
         --     profiles, e.g. `procedure False (I : Integer)` per c86001e).
         if U /= S.Std.Std_Unit
           and then not Is_Subunit
           and then not Has_Dot
           and then not (Is_Lib_Body and then Unit_Valid (Spec_U) and then Spec_U /= U)
           and then not Scope_Vecs.Is_Empty (S.Scopes)
         then
            declare
               Std_Decls : constant Name_Nodes_Maps.Map := Scope_Vecs.First_Element (S.Scopes).Decls;
               Key       : constant Name_Id := Intern_Lower (Full_Str);
               Pos       : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Std_Decls, Key);
               New_Over  : constant Boolean :=
                 (Get_Node (Decl).Decl_Kind = A_Procedure_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Body_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Renaming_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Renaming_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Decl).Decl_Kind = A_Function_Instantiation);
               Check_D   : Node_Id := Decl;
               New_Is_Bool_Zero_Func : Boolean;
            begin
               if (Get_Node (Decl).Decl_Kind = A_Procedure_Instantiation or else Get_Node (Decl).Decl_Kind = A_Function_Instantiation)
                 and then Node_Valid (Get_Node (Decl).Sem_Decl)
               then
                  Check_D := Get_Node (Decl).Sem_Decl;
               end if;
               New_Is_Bool_Zero_Func :=
                 (Get_Node (Check_D).Decl_Kind = A_Function_Declaration or else Get_Node (Check_D).Decl_Kind = A_Function_Body_Declaration or else Get_Node (Check_D).Decl_Kind = A_Function_Renaming_Declaration)
                 and then List_Length (Get_Node (Check_D).L2) = 0
                 and then Node_Valid (Get_Node (Check_D).Sem_Type)
                 and then Get_Node (Get_Node (Check_D).Sem_Type).Sem_Base_Type =
                   S.Std.Boolean_Decl;
               if Name_Nodes_Maps.Has_Element (Pos) then
                  declare
                     PVec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
                  begin
                  for PI in Node_Vecs.First_Index (PVec) .. Node_Vecs.Last_Index (PVec) loop
                     declare
                        Existing_Def  : constant Node_Id := Node_Vecs.Element (PVec, PI);
                        Existing_Decl : constant Node_Id := Decl_Of_Def_Name (Existing_Def);
                        Existing_Over : constant Boolean :=
                          Node_Valid (Existing_Decl)
                          and then (Get_Node (Existing_Decl).Decl_Kind = An_Enumeration_Literal_Specification or else Get_Node (Existing_Decl).Decl_Kind = A_Function_Declaration);
                     begin
                        if not New_Over
                          or else not Existing_Over
                          or else (Get_Node (Existing_Decl).Decl_Kind =
                                     An_Enumeration_Literal_Specification
                                   and then New_Is_Bool_Zero_Func)
                        then
                           Sem_Error
                             (S, Decl,
                              "library unit '" & Full_Str
                              & "' conflicts with predefined declaration in Standard (RM 8.3(26), 10.1.4(4))");
                           exit;
                        end if;
                     end;
                  end loop;
                  end;
               end if;
            end;
         end if;

         -- 5a2. RM 10.1.1(15): A child library subprogram shall not override a primitive
         --      subprogram (explicit or inherited) of a type declared in its parent package.
         if not Is_Subunit
           and then not (Is_Lib_Body and then Unit_Valid (Spec_U) and then Spec_U /= U)
           and then (Get_Node (Decl).Decl_Kind = A_Procedure_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Declaration or else Get_Node (Decl).Decl_Kind = A_Procedure_Body_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Body_Declaration)
           and then Unit_Valid (URec.Parent_Unit)
         then
            declare
               Par_D : constant Node_Id := Get_Unit (URec.Parent_Unit).Unit_Decl;
               Def_N : constant Node_Id := First_Def_Name (Decl);
            begin
               if Node_Valid (Par_D) and then Node_Valid (Def_N) then
                  declare
                     Child_Nm : Name_Id := Get_Node (Def_N).Name;
                     Prev_Vec : Node_Vecs.Vector;
                  begin
                     if Get_Node (Def_N).Def_Name_Kind = A_Defining_Expanded_Name
                       and then Node_Valid (Get_Node (Def_N).C2)
                     then
                        Child_Nm := Get_Node (Get_Node (Def_N).C2).Name;
                     end if;
                     Prev_Vec := Scopes.Lookup_Selected
                       (S, Par_D, Child_Nm, Include_Priv => URec.Is_Private_Unit);
                     for PI in Node_Vecs.First_Index (Prev_Vec) .. Node_Vecs.Last_Index (Prev_Vec) loop
                        declare
                           Prev_Def : constant Node_Id := Node_Vecs.Element (Prev_Vec, PI);
                           Prev_D   : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
                        begin
                           if Node_Valid (Prev_D) and then Prev_D /= Decl
                             and then A95_Sem.Types.Profiles_Conform
                               (S, Prev_D, Decl, A95_Sem.Types.Conf_Type)
                           then
                              Sem_Error
                                (S, Decl,
                                 "child subprogram cannot override a primitive subprogram of parent package (RM 10.1.1(15))");
                              exit;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end if;

         -- 5b. If this subunit completes a generic body stub, register it in Generic_Bodies
         --     and complete any deferred instantiations waiting on it (RM 10.1.3, 12.3).
         if Is_Subunit then
            declare
               Gen_Spec : Node_Id := Get_Node (Decl).Sem_Decl;
            begin
               if Node_Valid (Gen_Spec)
                 and then Get_Node (Gen_Spec).Decl_Kind in A_Body_Stub
                 and then Node_Valid (Get_Node (Gen_Spec).Sem_Decl)
               then
                  Gen_Spec := Get_Node (Gen_Spec).Sem_Decl;
               end if;
               if Node_Valid (Gen_Spec)
                 and then Get_Node (Gen_Spec).Elem_Kind = A_Declaration
                 and then (Get_Node (Gen_Spec).Decl_Kind = A_Generic_Package_Declaration or else Get_Node (Gen_Spec).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Gen_Spec).Decl_Kind = A_Generic_Function_Declaration)
               then
                  Node_Node_Maps.Include (S.Generic_Bodies, Gen_Spec, Decl);
                  declare
                     GSR : Node_Rec := Get_Node (Gen_Spec);
                  begin
                     GSR.Sem_Body := Decl;
                     Set_Node (Gen_Spec, GSR);
                  end;
                  A95_Sem.Generics.Complete_Pending_Instantiations (S, Gen_Spec, Decl);
               end if;
            end;
         end if;

         -- 6. Analyze trailing compilation pragmas
         for I in 1 .. List_Length (URec.Comp_Pragmas) loop
            declare
               CP   : constant Node_Id := List_Item (URec.Comp_Pragmas, I);
               PN_U : Unbounded_String := Null_Unbounded_String;
            begin
               if Node_Valid (CP) and then Get_Node (CP).Name /= Nil_Name_Id then
                  PN_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (CP).Name)));
               end if;
               declare
                  PN : constant String := To_String (PN_U);
               begin
               -- RM 10.1.5(8): Configuration pragmas cannot follow a compilation unit
               if (PN = "suppress" and then List_Length (Get_Node (CP).L1) = 1)
                 or else PN = "restrictions"
                 or else PN = "normalize_scalars"
                 or else PN = "locking_policy"
                 or else PN = "queuing_policy"
                 or else PN = "task_dispatching_policy"
                 or else PN = "reviewable"
               then
                  Sem_Error
                    (S, CP,
                     "configuration pragma '" & PN
                     & "' must appear before the first compilation unit (RM 10.1.5(8))");
               else
                  A95_Sem.Decls.Analyze_Pragma (S, CP);
               end if;
               end;
            end;
         end loop;

         -- 6b. Verify pragma Pure / Preelaborate legality rules (RM 10.2.1(5-17))
         URec := Get_Unit (U);
         declare
            Unit_Is_Preelab : constant Boolean :=
              URec.Is_Preelaborate
              or else (Unit_Valid (Spec_U) and then Spec_U /= U
                       and then Get_Unit (Spec_U).Is_Preelaborate);
            Unit_Is_Pure    : constant Boolean :=
              URec.Is_Pure
              or else (Unit_Valid (Spec_U) and then Spec_U /= U
                       and then Get_Unit (Spec_U).Is_Pure);
         begin
         if Unit_Is_Pure or else Unit_Is_Preelab then
            declare
               procedure Check_Pure_Decls (Sl : List_Slice) is
               begin
                  for I in 1 .. List_Length (Sl) loop
                     declare
                        Item : constant Node_Id := List_Item (Sl, I);
                     begin
                        if Node_Valid (Item) then
                           declare
                              IR : constant Node_Rec := Get_Node (Item);
                           begin
                              if IR.Elem_Kind = A_Declaration then
                                 case IR.Decl_Kind is
                                    when A_Variable_Declaration =>
                                       Sem_Error
                                         (S, Item,
                                          "variable declaration not allowed in pure unit (RM 10.2.1(16))");
                                    when A_Single_Task_Declaration =>
                                       Sem_Error
                                         (S, Item,
                                          "task object declaration not allowed in pure unit (RM 10.2.1(16))");
                                    when A_Single_Protected_Declaration =>
                                       Sem_Error
                                         (S, Item,
                                          "protected object declaration not allowed in pure unit (RM 10.2.1(16))");
                                    when An_Ordinary_Type_Declaration =>
                                       if Node_Valid (IR.C2)
                                         and then Get_Node (IR.C2).Def_Kind = A_Type_Definition
                                         and then Get_Node (IR.C2).Type_Kind = An_Access_Type_Definition
                                       then
                                          Sem_Error
                                            (S, Item,
                                             "named access type declaration not allowed in pure unit (RM 10.2.1(16))");
                                       end if;
                                    when A_Package_Declaration | A_Generic_Package_Declaration =>
                                       Check_Pure_Decls (IR.L2);
                                       Check_Pure_Decls (IR.L3);
                                    when A_Package_Body_Declaration =>
                                       Check_Pure_Decls (IR.L2);
                                    when A_Package_Instantiation =>
                                       if Node_Valid (IR.Sem_Decl) then
                                          declare
                                             CS : constant Node_Rec := Get_Node (IR.Sem_Decl);
                                          begin
                                             Check_Pure_Decls (CS.L2);
                                             Check_Pure_Decls (CS.L3);
                                          end;
                                       end if;
                                    when others =>
                                       null;
                                 end case;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end Check_Pure_Decls;

               -- RM 10.2.1(5-10): Preelaborability checks for expressions & declarations
               function Is_Opaque_Priv_Here (T : Node_Id; Unit_Owner : Node_Id) return Boolean is
                  BT : constant Node_Id := A95_Sem.Types.Base_Type_Decl (T);
                  BR : Node_Rec;
               begin
                  if not Node_Valid (BT) then
                     return False;
                  end if;
                  BR := Get_Node (BT);
                  if BR.Decl_Kind = A_Formal_Type_Declaration
                    and then Node_Valid (BR.C2)
                    and then (Get_Node (BR.C2).Formal_Type_Kind = A_Formal_Private_Type_Definition or else Get_Node (BR.C2).Formal_Type_Kind = A_Formal_Tagged_Private_Type_Definition or else Get_Node (BR.C2).Formal_Type_Kind = A_Formal_Derived_Type_Definition)
                  then
                     return BR.Is_Private
                       or else (Get_Node (BR.C2).Formal_Type_Kind = A_Formal_Private_Type_Definition or else Get_Node (BR.C2).Formal_Type_Kind = A_Formal_Tagged_Private_Type_Definition);
                  end if;
                  if (BR.Decl_Kind = A_Private_Type_Declaration or else BR.Decl_Kind = A_Private_Extension_Declaration)
                  then
                     -- Full view is visible only if declared in the same library unit
                     if Node_Valid (Unit_Owner)
                       and then (BR.Parent = Unit_Owner
                                 or else (Node_Valid (Get_Node (Unit_Owner).Sem_Decl)
                                          and then BR.Parent = Get_Node (Unit_Owner).Sem_Decl))
                     then
                        return False;
                     end if;
                     return True;
                  end if;
                  return False;
               end Is_Opaque_Priv_Here;

               procedure Check_Preelab_Expr
                 (E          : Node_Id;
                  Unit_Owner : Node_Id;
                  In_Attr_P  : Boolean := False;
                  Depth      : Natural := 0)
               is
                  use type A95_Univ.Static_Val_Kind;
                  ER : Node_Rec;
               begin
                  if not Node_Valid (E) or else Depth > 40 then
                     return;
                  end if;
                  ER := Get_Node (E);
                  if ER.Elem_Kind = A_Definition then
                     Check_Preelab_Expr (ER.C1, Unit_Owner, False, Depth + 1);
                     Check_Preelab_Expr (ER.C2, Unit_Owner, False, Depth + 1);
                     Check_Preelab_Expr (ER.C3, Unit_Owner, False, Depth + 1);
                     for I in 1 .. List_Length (ER.L1) loop
                        Check_Preelab_Expr (List_Item (ER.L1, I), Unit_Owner, False, Depth + 1);
                     end loop;
                     return;
                  elsif ER.Elem_Kind = An_Association then
                     Check_Preelab_Expr (ER.C2, Unit_Owner, False, Depth + 1);
                     return;
                  elsif ER.Elem_Kind /= An_Expression then
                     return;
                  end if;

                  -- Static expressions are always preelaborable (RM 10.2.1(7))
                  if ER.Is_Static_Expr then
                     return;
                  end if;
                  if (ER.Expr_Kind /= A_Record_Aggregate and then ER.Expr_Kind /= An_Extension_Aggregate and then ER.Expr_Kind /= A_Positional_Array_Aggregate and then ER.Expr_Kind /= A_Named_Array_Aggregate and then ER.Expr_Kind /= An_Allocation_From_Subtype and then ER.Expr_Kind /= An_Allocation_From_Qualified_Expression)
                    and then A95_Sem.Exprs.Eval_Static (S, E).Kind /= A95_Univ.SV_None
                  then
                     return;
                  end if;

                  case ER.Expr_Kind is
                     when A_Function_Call =>
                        if not ER.Is_Predefined then
                           declare
                              FD : Node_Id := ER.Sem_Decl;
                           begin
                              for Step in 1 .. 8 loop
                                 exit when not Node_Valid (FD);
                                 if Get_Node (FD).Decl_Kind = A_Function_Renaming_Declaration
                                   and then Node_Valid (Get_Node (FD).Sem_Decl)
                                 then
                                    FD := Get_Node (FD).Sem_Decl;
                                 else
                                    exit;
                                 end if;
                              end loop;
                              if not Node_Valid (FD)
                                or else not Get_Node (FD).Is_Predefined
                              then
                                 Sem_Error
                                   (S, E,
                                    "non-static function call is not allowed in preelaborated unit (RM 10.2.1(7))");
                                 return;
                              end if;
                           end;
                        end if;
                        for I in 1 .. List_Length (ER.L1) loop
                           Check_Preelab_Expr (List_Item (ER.L1, I), Unit_Owner, False, Depth + 1);
                        end loop;

                     when An_Attribute_Reference =>
                        -- RM 10.2.1(8): Attribute reference on an object (e.g. 'Access, 'Address) is allowed
                        Check_Preelab_Expr (ER.C1, Unit_Owner, In_Attr_P => True, Depth => Depth + 1);
                        for I in 1 .. List_Length (ER.L1) loop
                           Check_Preelab_Expr (List_Item (ER.L1, I), Unit_Owner, False, Depth + 1);
                        end loop;

                     when An_Identifier | A_Selected_Component =>
                        declare
                           D : Node_Id := Nil_Node_Id;
                        begin
                           if Node_Valid (ER.Sem_Decl) then
                              D := ER.Sem_Decl;
                           elsif Node_Valid (ER.Sem_Def) then
                              D := Decl_Of_Def_Name (ER.Sem_Def);
                           end if;
                           if Node_Valid (D) then
                              declare
                                 DR2 : constant Node_Rec := Get_Node (D);
                              begin
                                 if (DR2.Decl_Kind = A_Function_Declaration or else DR2.Decl_Kind = A_Function_Body_Declaration or else DR2.Decl_Kind = A_Function_Renaming_Declaration or else DR2.Decl_Kind = A_Formal_Function_Declaration)
                                 then
                                    if not DR2.Is_Predefined then
                                       Sem_Error
                                         (S, E,
                                          "non-static function call is not allowed in preelaborated unit (RM 10.2.1(7))");
                                       return;
                                    end if;
                                 elsif (DR2.Decl_Kind = A_Variable_Declaration or else DR2.Decl_Kind = A_Constant_Declaration or else DR2.Decl_Kind = A_Deferred_Constant_Declaration or else DR2.Decl_Kind = A_Formal_Object_Declaration or else DR2.Decl_Kind = An_Object_Renaming_Declaration or else DR2.Decl_Kind = A_Parameter_Specification)
                                 then
                                    if not In_Attr_P then
                                       Sem_Error
                                         (S, E,
                                          "non-static object reference is not allowed in preelaborated unit (RM 10.2.1(8))");
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                        end;
                        if ER.Expr_Kind = A_Selected_Component then
                           Check_Preelab_Expr (ER.C1, Unit_Owner, In_Attr_P => In_Attr_P, Depth => Depth + 1);
                        end if;

                     when An_Extension_Aggregate =>
                        -- RM 10.2.1(9): Ancestor subtype mark cannot be controlled or opaque private
                        if Node_Valid (ER.C1) then
                           declare
                              AT_N : constant Node_Id := Get_Node (ER.C1).Sem_Type;
                           begin
                              if Node_Valid (AT_N)
                                and then ((Has_Sem (A95_Sem.Types.Full_Type_Decl (AT_N))
                                           and then (Get_Sem (S, A95_Sem.Types.Full_Type_Decl (AT_N)).Is_Controlled
                                                     or else Get_Sem (S, A95_Sem.Types.Full_Type_Decl (AT_N)).Is_Lim_Ctrl))
                                          or else Is_Opaque_Priv_Here (AT_N, Unit_Owner))
                              then
                                 Sem_Error
                                   (S, ER.C1,
                                    "extension aggregate ancestor subtype is not preelaborable (RM 10.2.1(9))");
                              end if;
                           end;
                        end if;
                        for I in 1 .. List_Length (ER.L1) loop
                           Check_Preelab_Expr (List_Item (ER.L1, I), Unit_Owner, False, Depth + 1);
                        end loop;

                     when others =>
                        Check_Preelab_Expr (ER.C1, Unit_Owner, False, Depth + 1);
                        Check_Preelab_Expr (ER.C2, Unit_Owner, False, Depth + 1);
                        Check_Preelab_Expr (ER.C3, Unit_Owner, False, Depth + 1);
                        for I in 1 .. List_Length (ER.L1) loop
                           Check_Preelab_Expr (List_Item (ER.L1, I), Unit_Owner, False, Depth + 1);
                        end loop;
                  end case;
               end Check_Preelab_Expr;

               function Type_Bad_For_Default_Preelab
                 (T          : Node_Id;
                  Unit_Owner : Node_Id;
                  Err_N      : Node_Id;
                  Depth      : Natural := 0) return Boolean
               is
                  FT : Node_Id;
               begin
                  if not Node_Valid (T) or else Depth > 24 then
                     return False;
                  end if;
                  FT := A95_Sem.Types.Full_Type_Decl (T);
                  if Node_Valid (FT)
                    and then (Get_Node (FT).Decl_Kind = A_Task_Type_Declaration or else Get_Node (FT).Decl_Kind = A_Single_Task_Declaration)
                  then
                     Sem_Error
                       (S, Err_N,
                        "object of task type is not allowed in preelaborated unit (RM 10.2.1(9))");
                     return True;
                  end if;
                  if Is_Opaque_Priv_Here (T, Unit_Owner) then
                     Sem_Error
                       (S, Err_N,
                        "default-initialized object of private type is not allowed in preelaborated unit (RM 10.2.1(9))");
                     return True;
                  end if;
                  if not Node_Valid (FT) then
                     return False;
                  end if;
                  if Has_Sem (FT)
                    and then (Get_Sem (S, FT).Is_Controlled or else Get_Sem (S, FT).Is_Lim_Ctrl)
                  then
                     Sem_Error
                       (S, Err_N,
                        "default-initialized controlled object is not allowed in preelaborated unit (RM 10.2.1(9))");
                     return True;
                  end if;
                  if A95_Sem.Types.Is_Array (FT) then
                     return Type_Bad_For_Default_Preelab
                       (A95_Sem.Types.Array_Component_Type (FT), Unit_Owner, Err_N, Depth + 1);
                  elsif A95_Sem.Types.Is_Record (FT) then
                     declare
                        FR : constant Node_Rec := Get_Node (FT);
                        Def_N : constant Node_Id := FR.C2;
                     begin
                        if Node_Valid (Def_N) then
                           declare
                              DFR : constant Node_Rec := Get_Node (Def_N);
                              -- Check ancestor if record extension
                           begin
                              if DFR.Type_Kind = A_Derived_Record_Extension_Definition
                                and then Node_Valid (DFR.Sem_Type)
                              then
                                 if Type_Bad_For_Default_Preelab
                                   (DFR.Sem_Type, Unit_Owner, Err_N, Depth + 1)
                                 then
                                    return True;
                                 end if;
                              end if;
                              declare
                                 Rec_Def : Node_Id := Nil_Node_Id;
                              begin
                                 if DFR.Type_Kind = A_Derived_Record_Extension_Definition then
                                    Rec_Def := DFR.C2;
                                 elsif (DFR.Type_Kind = A_Record_Type_Definition or else DFR.Type_Kind = A_Tagged_Record_Type_Definition) then
                                    Rec_Def := DFR.C1;
                                 end if;
                                 if Node_Valid (Rec_Def) then
                                    for CI in 1 .. List_Length (Get_Node (Rec_Def).L1) loop
                                       declare
                                          Comp : constant Node_Id :=
                                            List_Item (Get_Node (Rec_Def).L1, CI);
                                       begin
                                          if Node_Valid (Comp)
                                            and then Get_Node (Comp).Decl_Kind = A_Component_Declaration
                                          then
                                             declare
                                                CR : constant Node_Rec := Get_Node (Comp);
                                             begin
                                                if Node_Valid (CR.C2) then
                                                   Check_Preelab_Expr (CR.C2, Unit_Owner);
                                                elsif Type_Bad_For_Default_Preelab
                                                  (CR.Sem_Type, Unit_Owner, Err_N, Depth + 1)
                                                then
                                                   return True;
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end;
                        end if;
                     end;
                  end if;
                  return False;
               end Type_Bad_For_Default_Preelab;

               procedure Check_Preelab_Pkg_Node (Pkg_Node : Node_Id);

               procedure Check_Preelab_Decls
                 (Sl         : List_Slice;
                  Unit_Owner : Node_Id)
               is
                  procedure Check_Sub_Ind_Constraint (Ind : Node_Id) is
                  begin
                     if Node_Valid (Ind) then
                        declare
                           SIR : constant Node_Rec := Get_Node (Ind);
                        begin
                           if SIR.Elem_Kind = A_Definition
                             and then SIR.Def_Kind = A_Subtype_Indication
                             and then Node_Valid (SIR.C2)
                           then
                              Check_Preelab_Expr (SIR.C2, Unit_Owner);
                           end if;
                        end;
                     end if;
                  end Check_Sub_Ind_Constraint;

                  procedure Check_Comp_Sub_Constraint (Comp_Def : Node_Id) is
                  begin
                     if Node_Valid (Comp_Def) then
                        declare
                           CDR : constant Node_Rec := Get_Node (Comp_Def);
                        begin
                           if CDR.Elem_Kind = A_Definition
                             and then CDR.Def_Kind = A_Component_Definition
                           then
                              Check_Sub_Ind_Constraint (CDR.C1);
                           else
                              Check_Sub_Ind_Constraint (Comp_Def);
                           end if;
                        end;
                     end if;
                  end Check_Comp_Sub_Constraint;

                  procedure Check_Rec_Comp_Constraints (Rec_Def : Node_Id) is
                     procedure Walk_Items (Items : List_Slice; D : Natural) is
                     begin
                        if D > 24 then
                           return;
                        end if;
                        for CI in 1 .. List_Length (Items) loop
                           declare
                              C_Node : constant Node_Id := List_Item (Items, CI);
                           begin
                              if Node_Valid (C_Node) then
                                 declare
                                    CR : constant Node_Rec := Get_Node (C_Node);
                                 begin
                                    if CR.Elem_Kind = A_Declaration
                                      and then CR.Decl_Kind = A_Component_Declaration
                                    then
                                       Check_Comp_Sub_Constraint (CR.C1);
                                    elsif CR.Elem_Kind = A_Definition
                                      and then CR.Def_Kind = A_Variant_Part
                                    then
                                       for VI in 1 .. List_Length (CR.L1) loop
                                          declare
                                             VN : constant Node_Id := List_Item (CR.L1, VI);
                                          begin
                                             if Node_Valid (VN) then
                                                Walk_Items (Get_Node (VN).L2, D + 1);
                                             end if;
                                          end;
                                       end loop;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                     end Walk_Items;
                  begin
                     if Node_Valid (Rec_Def)
                       and then Get_Node (Rec_Def).Def_Kind = A_Record_Definition
                     then
                        Walk_Items (Get_Node (Rec_Def).L1, 0);
                     end if;
                  end Check_Rec_Comp_Constraints;
               begin
                  for I in 1 .. List_Length (Sl) loop
                     declare
                        Item : constant Node_Id := List_Item (Sl, I);
                     begin
                        if Node_Valid (Item) then
                           declare
                              IR : constant Node_Rec := Get_Node (Item);
                           begin
                              if IR.Elem_Kind = A_Declaration then
                                 case IR.Decl_Kind is
                                    when A_Variable_Declaration | A_Constant_Declaration =>
                                       -- RM 10.2.1(5-8): Check subtype constraint or anonymous array bounds
                                       if Node_Valid (IR.C1) then
                                          declare
                                             C1R : constant Node_Rec := Get_Node (IR.C1);
                                          begin
                                             if C1R.Elem_Kind = A_Definition
                                               and then C1R.Def_Kind = A_Subtype_Indication
                                             then
                                                Check_Sub_Ind_Constraint (IR.C1);
                                             elsif C1R.Elem_Kind = A_Definition
                                               and then C1R.Def_Kind = A_Type_Definition
                                             then
                                                Check_Preelab_Expr (IR.C1, Unit_Owner);
                                             end if;
                                          end;
                                       end if;
                                       if Node_Valid (IR.C2) then
                                          Check_Preelab_Expr (IR.C2, Unit_Owner);
                                       else
                                          declare
                                             Ign : constant Boolean :=
                                               Type_Bad_For_Default_Preelab
                                                 (IR.Sem_Type, Unit_Owner, Item);
                                             pragma Unreferenced (Ign);
                                          begin
                                             null;
                                          end;
                                       end if;

                                    when An_Ordinary_Type_Declaration =>
                                       -- RM 10.2.1(5-8): Check range/index/discriminant constraints
                                       -- evaluated during type declaration elaboration
                                       if Node_Valid (IR.C2) then
                                          declare
                                             TR : constant Node_Rec := Get_Node (IR.C2);
                                          begin
                                             if TR.Elem_Kind = A_Definition
                                               and then TR.Def_Kind = A_Type_Definition
                                             then
                                                case TR.Type_Kind is
                                                   when A_Constrained_Array_Definition =>
                                                      for AI in 1 .. List_Length (TR.L1) loop
                                                         Check_Preelab_Expr
                                                           (List_Item (TR.L1, AI), Unit_Owner);
                                                      end loop;
                                                      Check_Comp_Sub_Constraint (TR.C1);

                                                   when An_Unconstrained_Array_Definition =>
                                                      Check_Comp_Sub_Constraint (TR.C1);

                                                   when A_Derived_Type_Definition =>
                                                      Check_Sub_Ind_Constraint (TR.C1);

                                                   when A_Derived_Record_Extension_Definition =>
                                                      Check_Sub_Ind_Constraint (TR.C1);
                                                      Check_Rec_Comp_Constraints (TR.C2);

                                                   when A_Record_Type_Definition
                                                      | A_Tagged_Record_Type_Definition =>
                                                      Check_Rec_Comp_Constraints (TR.C1);

                                                   when An_Access_Type_Definition =>
                                                      if TR.Access_Type_Kind in
                                                        Access_To_Object_Definition
                                                      then
                                                         Check_Sub_Ind_Constraint (TR.C1);
                                                      end if;

                                                   when others =>
                                                      null;
                                                end case;
                                             end if;
                                          end;
                                       end if;

                                    when A_Private_Extension_Declaration =>
                                       if Node_Valid (IR.C2)
                                         and then Get_Node (IR.C2).Def_Kind =
                                           A_Private_Extension_Definition
                                       then
                                          Check_Sub_Ind_Constraint (Get_Node (IR.C2).C1);
                                       end if;

                                    when A_Package_Declaration
                                       | A_Package_Body_Declaration
                                       | A_Package_Instantiation =>
                                       Check_Preelab_Pkg_Node (Item);

                                    when A_Subtype_Declaration =>
                                       Check_Sub_Ind_Constraint (IR.C2);

                                    when others =>
                                       null;
                                 end case;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end Check_Preelab_Decls;

               procedure Check_Preelab_Pkg_Node (Pkg_Node : Node_Id) is
                  PR : constant Node_Rec := Get_Node (Pkg_Node);
               begin
                  case PR.Decl_Kind is
                     when A_Package_Declaration =>
                        Check_Preelab_Decls (PR.L2, Pkg_Node);
                        Check_Preelab_Decls (PR.L3, Pkg_Node);

                     when A_Package_Body_Declaration =>
                        Check_Preelab_Decls (PR.L2, Pkg_Node);
                        for SI in 1 .. List_Length (PR.L4) loop
                           declare
                              St : constant Node_Id := List_Item (PR.L4, SI);
                           begin
                              if Node_Valid (St)
                                and then Get_Node (St).Stmt_Kind /= A_Null_Statement
                              then
                                 Sem_Error
                                   (S, St,
                                    "non-null statement not allowed in preelaborated package body (RM 10.2.1(6))");
                              end if;
                           end;
                        end loop;

                     when A_Package_Instantiation =>
                        if Node_Valid (PR.Sem_Decl) then
                           declare
                              CS : constant Node_Rec := Get_Node (PR.Sem_Decl);
                           begin
                              Check_Preelab_Decls (CS.L2, PR.Sem_Decl);
                              Check_Preelab_Decls (CS.L3, PR.Sem_Decl);
                           end;
                        end if;

                     when others =>
                        null;
                  end case;
               end Check_Preelab_Pkg_Node;

               DR : constant Node_Rec := Get_Node (Decl);
            begin
               if Unit_Is_Pure then
                  for SI in Unit_Vecs.First_Index (URec.Supporters) .. Unit_Vecs.Last_Index (URec.Supporters) loop
                     declare
                        Sup_U : constant Unit_Id := Unit_Vecs.Element (URec.Supporters, SI);
                     begin
                        if Unit_Valid (Sup_U)
                          and then Sup_U /= S.Std.Std_Unit
                          and then Sup_U /= U
                          and then Sup_U /= URec.Corresp_Decl
                        then
                           if not Get_Unit (Sup_U).Is_Pure
                             and then To_Lower (To_String (Get_Unit (Sup_U).Full_Name)) /= "system"
                           then
                              Sem_Error
                                (S, Decl,
                                 "pure unit '" & Full_Str
                                 & "' cannot depend on non-pure unit '"
                                 & To_String (Get_Unit (Sup_U).Full_Name)
                                 & "' (RM 10.2.1(17))");
                           end if;
                        end if;
                     end;
                  end loop;

                  case DR.Decl_Kind is
                     when A_Package_Declaration | A_Generic_Package_Declaration =>
                        Check_Pure_Decls (DR.L2);
                        Check_Pure_Decls (DR.L3);
                     when A_Package_Body_Declaration =>
                        Check_Pure_Decls (DR.L2);
                     when A_Package_Instantiation =>
                        if Node_Valid (DR.Sem_Decl) then
                           declare
                              CS : constant Node_Rec := Get_Node (DR.Sem_Decl);
                           begin
                              Check_Pure_Decls (CS.L2);
                              Check_Pure_Decls (CS.L3);
                           end;
                        end if;
                     when others =>
                        null;
                  end case;

               elsif Unit_Is_Preelab then
                  for SI in Unit_Vecs.First_Index (URec.Supporters) .. Unit_Vecs.Last_Index (URec.Supporters) loop
                     declare
                        Sup_U : constant Unit_Id := Unit_Vecs.Element (URec.Supporters, SI);
                     begin
                        if Unit_Valid (Sup_U)
                          and then Sup_U /= S.Std.Std_Unit
                          and then Sup_U /= U
                          and then Sup_U /= URec.Corresp_Decl
                        then
                           if not (Get_Unit (Sup_U).Is_Pure
                                   or else Get_Unit (Sup_U).Is_Preelaborate)
                           then
                              Sem_Error
                                (S, Decl,
                                 "preelaborated unit '" & Full_Str
                                 & "' cannot depend on non-preelaborable unit '"
                                 & To_String (Get_Unit (Sup_U).Full_Name)
                                 & "' (RM 10.2.1(11))");
                           end if;
                        end if;
                     end;
                  end loop;
               end if;

               -- RM 10.2.1(10, 15): Both Pure and Preelaborate units must be
               -- preelaborable. Generic declarations have no elaboration effect, so
               -- only check non-generic package specs, package bodies (including
               -- generic bodies), and package instantiations.
               -- Skip predefined Ada/System/Interfaces RTL units (their internal
               -- implementation may use Controlled types with pragma Preelaborate).
               declare
                  Low_FN : constant String := To_Lower (Full_Str);
                  Is_RTL : constant Boolean :=
                    Low_FN = "ada"
                    or else Low_FN = "system"
                    or else Low_FN = "interfaces"
                    or else (Low_FN'Length >= 4 and then Low_FN (Low_FN'First .. Low_FN'First + 3) = "ada.")
                    or else (Low_FN'Length >= 7 and then Low_FN (Low_FN'First .. Low_FN'First + 6) = "system.")
                    or else (Low_FN'Length >= 11 and then Low_FN (Low_FN'First .. Low_FN'First + 10) = "interfaces.");
               begin
                  if not Is_RTL then
                     Check_Preelab_Pkg_Node (Decl);
                  end if;
               end;
            end;
         end if;
         end;

         -- 7. Record completion and cache well-known runtime handles
         Node_Sets.Include (S.Analyzed_Units, Decl);
         Cache_Well_Known_Std_Handles (S, U);

         Restore_State;

         -- 8. RM 10.1.3, 12.3: If this unit contained a generic body stub (`is separate;`)
         --    and deferred instantiations are waiting for its subunit, load the subunit now
         --    that this unit is no longer in S.Loading_Units (e.g. ca2009c).
         if not Node_Vecs.Is_Empty (S.Pending_Insts) then
            declare
               Idx : Positive := 1;
            begin
               while Idx <= Natural (Node_Vecs.Length (S.Pending_Insts)) loop
                  declare
                     Inst : constant Node_Id := Node_Vecs.Element (S.Pending_Insts, Idx);
                  begin
                     if Node_Valid (Inst) then
                        declare
                           IR       : constant Node_Rec := Get_Node (Inst);
                           Gen_Spec : Node_Id := Nil_Node_Id;
                           Gen_Body : Node_Id := Nil_Node_Id;
                        begin
                           if not Node_Valid (IR.Sem_Body) and then Node_Valid (IR.Sem_Decl) then
                              Gen_Spec := Get_Node (IR.Sem_Decl).Sem_Inst_From;
                           end if;
                           if Node_Valid (Gen_Spec) then
                              if Node_Node_Maps.Contains (S.Generic_Bodies, Gen_Spec) then
                                 Gen_Body := Node_Node_Maps.Element (S.Generic_Bodies, Gen_Spec);
                              elsif Node_Valid (Get_Node (Gen_Spec).Sem_Body) then
                                 Gen_Body := Get_Node (Gen_Spec).Sem_Body;
                              end if;
                              if Node_Valid (Gen_Body)
                                and then Get_Node (Gen_Body).Decl_Kind in A_Body_Stub
                                and then Get_Node (Gen_Body).Unit = U
                              then
                                 declare
                                    Stub_Def : constant Node_Id := First_Def_Name (Gen_Body);
                                 begin
                                    if Node_Valid (Stub_Def)
                                      and then Get_Node (Stub_Def).Name /= Nil_Name_Id
                                    then
                                       declare
                                          Sub_Name : constant String :=
                                            Full_Str & "."
                                            & Name_Text (Get_Node (Stub_Def).Name);
                                          Sub_U    : constant Unit_Id :=
                                            Ensure_Library_Unit (S, Sub_Name, Want_Body => True);
                                          pragma Unreferenced (Sub_U);
                                       begin
                                          null;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
                  Idx := Idx + 1;
               end loop;
            end;
         end if;
      exception
         when others =>
            Restore_State;
            raise;
      end;
   end Analyze_Unit;

   -- =========================================================================
   -- Post-Analysis Elaboration Cycle Detection (RM 10.2(9, 17))
   -- =========================================================================

   procedure Check_Elaboration_Cycles
     (S     : Sem_Context;
      Units : Unit_Vecs.Vector)
   is
      package Pos_Vecs is new A95_Containers.Vectors (Positive, Positive);

      All_Ctx_Units : constant Unit_Vecs.Vector := Context_Units (S.Ctx);
      Lib_Units     : Unit_Vecs.Vector;
      Saved_File    : constant Unbounded_String := S.Cur_File;

      function Find_Unit_Idx (Target : Unit_Id) return Natural is
      begin
         if not Unit_Valid (Target) then
            return 0;
         end if;
         for I in Unit_Vecs.First_Index (Lib_Units) .. Unit_Vecs.Last_Index (Lib_Units) loop
            if Unit_Vecs.Element (Lib_Units, I) = Target then
               return I;
            end if;
         end loop;
         return 0;
      end Find_Unit_Idx;

      function Find_Lib_Idx (Low_Name : String; Want_Body : Boolean) return Natural is
      begin
         for I in Unit_Vecs.First_Index (Lib_Units) .. Unit_Vecs.Last_Index (Lib_Units) loop
            declare
               UR   : constant Unit_Rec := Get_Unit (Unit_Vecs.Element (Lib_Units, I));
               Is_B : constant Boolean  := UR.Kind in A_Library_Unit_Body;
            begin
               if Is_B = Want_Body
                 and then To_Lower (To_String (UR.Full_Name)) = Low_Name
               then
                  return I;
               end if;
            end;
         end loop;
         return 0;
      end Find_Lib_Idx;

      function Is_In_Units (U : Unit_Id) return Boolean is
      begin
         for UI in Unit_Vecs.First_Index (Units) .. Unit_Vecs.Last_Index (Units) loop
            if Unit_Vecs.Element (Units, UI) = U then
               return True;
            end if;
         end loop;
         return False;
      end Is_In_Units;
   begin
      -- 1. Propagate subunit Supporters, Elab_Units, and Elab_All_Units onto
      --    their root library unit body (RM 10.2(9)).
      for UI in Unit_Vecs.First_Index (All_Ctx_Units) .. Unit_Vecs.Last_Index (All_Ctx_Units) loop
         declare
            U : constant Unit_Id := Unit_Vecs.Element (All_Ctx_Units, UI);
         begin
         if Unit_Valid (U) and then Get_Unit (U).Kind in A_Subunit then
            declare
               Sub_Rec : constant Unit_Rec := Get_Unit (U);
               Cur     : Unit_Id := Sub_Rec.Parent_Unit;
               Root_U  : Unit_Id := Nil_Unit_Id;
            begin
               for Step in 1 .. 64 loop
                  exit when not Unit_Valid (Cur);
                  if Get_Unit (Cur).Kind not in A_Subunit then
                     Root_U := Cur;
                     exit;
                  end if;
                  exit when Get_Unit (Cur).Parent_Unit = Cur;
                  Cur := Get_Unit (Cur).Parent_Unit;
               end loop;

               if Unit_Valid (Root_U) then
                  declare
                     Root_Rec : Unit_Rec := Get_Unit (Root_U);
                  begin
                     for EI in Str_Vecs.First_Index (Sub_Rec.Elab_Units) .. Str_Vecs.Last_Index (Sub_Rec.Elab_Units) loop
                        declare
                           E : constant Unbounded_String := Str_Vecs.Element (Sub_Rec.Elab_Units, EI);
                        begin
                           Str_Vecs.Append_Unique (Root_Rec.Elab_Units, E);
                        end;
                     end loop;
                     for EI in Str_Vecs.First_Index (Sub_Rec.Elab_All_Units) .. Str_Vecs.Last_Index (Sub_Rec.Elab_All_Units) loop
                        declare
                           E : constant Unbounded_String := Str_Vecs.Element (Sub_Rec.Elab_All_Units, EI);
                        begin
                           Str_Vecs.Append_Unique (Root_Rec.Elab_All_Units, E);
                        end;
                     end loop;
                     Set_Unit (Root_U, Root_Rec);

                     for SI in Unit_Vecs.First_Index (Sub_Rec.Supporters) .. Unit_Vecs.Last_Index (Sub_Rec.Supporters) loop
                        declare
                           Sup : constant Unit_Id := Unit_Vecs.Element (Sub_Rec.Supporters, SI);
                        begin
                           if Unit_Valid (Sup)
                             and then Get_Unit (Sup).Kind not in A_Subunit
                             and then Sup /= Root_U
                             and then Sup /= Root_Rec.Corresp_Decl
                           then
                              Add_Unit_Supporter (Root_U, Sup);
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end if;
         end;
      end loop;

      -- 2. Collect all non-subunit, non-Standard library units in S.Ctx
      for UI in Unit_Vecs.First_Index (All_Ctx_Units) .. Unit_Vecs.Last_Index (All_Ctx_Units) loop
         declare
            U : constant Unit_Id := Unit_Vecs.Element (All_Ctx_Units, UI);
         begin
         if Unit_Valid (U) and then U /= S.Std.Std_Unit then
            declare
               K : constant Unit_Kinds := Get_Unit (U).Kind;
            begin
               if (K /= Not_A_Unit and then K /= A_Nonexistent_Declaration and then K /= A_Nonexistent_Body and then K /= An_Unknown_Unit and then K /= A_Configuration_Compilation and then K not in A_Subunit)
               then
                  Unit_Vecs.Append (Lib_Units, U);
               end if;
            end;
         end if;
         end;
      end loop;

      if Unit_Vecs.Is_Empty (Lib_Units) then
         return;
      end if;

      -- 3. Build elaboration dependency graph and detect cycles via 3-color DFS
      declare
         N     : constant Positive := Natural (Unit_Vecs.Length (Lib_Units));
         Adj   : array (1 .. N) of Pos_Vecs.Vector;
         Color : array (1 .. N) of Natural := (others => 0); -- 0=unvisited, 1=visiting, 2=done
         Found_Cycle : Boolean := False;

         procedure Add_Edge (From_Idx, To_Idx : Positive) is
         begin
            for EI in Pos_Vecs.First_Index (Adj (From_Idx)) .. Pos_Vecs.Last_Index (Adj (From_Idx)) loop
               if Pos_Vecs.Element (Adj (From_Idx), EI) = To_Idx then
                  return;
               end if;
            end loop;
            Pos_Vecs.Append (Adj (From_Idx), To_Idx);
         end Add_Edge;

         procedure Add_Elab_All_Edges (From_Idx : Positive; Low_Target : String) is
            Visited : array (1 .. N) of Boolean := (others => False);
            Queue   : Pos_Vecs.Vector;
            Head    : Positive := 1;

            procedure Enqueue (Idx : Natural) is
            begin
               if Idx >= 1 and then Idx <= N and then not Visited (Idx) then
                  Visited (Idx) := True;
                  Pos_Vecs.Append (Queue, Idx);
               end if;
            end Enqueue;
         begin
            Enqueue (Find_Lib_Idx (Low_Target, Want_Body => False));
            Enqueue (Find_Lib_Idx (Low_Target, Want_Body => True));

            while Head <= Natural (Pos_Vecs.Length (Queue)) loop
               declare
                  Cur_Idx : constant Positive := Pos_Vecs.Element (Queue, Head);
                  Cur_UR  : constant Unit_Rec := Get_Unit (Unit_Vecs.Element (Lib_Units, Cur_Idx));
               begin
                  Add_Edge (From_Idx, Cur_Idx);
                  if Unit_Valid (Cur_UR.Corresp_Decl) then
                     Enqueue (Find_Unit_Idx (Cur_UR.Corresp_Decl));
                  end if;
                  if Unit_Valid (Cur_UR.Corresp_Body) then
                     Enqueue (Find_Unit_Idx (Cur_UR.Corresp_Body));
                  end if;
                  for SI in Unit_Vecs.First_Index (Cur_UR.Supporters) .. Unit_Vecs.Last_Index (Cur_UR.Supporters) loop
                     Enqueue (Find_Unit_Idx (Unit_Vecs.Element (Cur_UR.Supporters, SI)));
                  end loop;
               end;
               Head := Head + 1;
            end loop;
         end Add_Elab_All_Edges;

         procedure DFS (U_Idx : Positive) is
         begin
            if Found_Cycle then
               return;
            end if;
            Color (U_Idx) := 1;
            for AI in Pos_Vecs.First_Index (Adj (U_Idx)) .. Pos_Vecs.Last_Index (Adj (U_Idx)) loop
               declare
                  V_Idx : constant Positive := Pos_Vecs.Element (Adj (U_Idx), AI);
               begin
               if Color (V_Idx) = 1 then
                  declare
                     Err_U  : constant Unit_Id  := Unit_Vecs.Element (Lib_Units, U_Idx);
                     Err_UR : constant Unit_Rec := Get_Unit (Err_U);
                  begin
                     S.Cur_File := Err_UR.Source_File;
                     Sem_Error
                       (S, Err_UR.Unit_Decl,
                        "elaboration circularity detected involving unit '"
                        & To_String (Err_UR.Full_Name) & "' (RM 10.2(17))");
                     S.Cur_File := Saved_File;
                  end;
                  Found_Cycle := True;
                  return;
               elsif Color (V_Idx) = 0 then
                  DFS (V_Idx);
                  exit when Found_Cycle;
               end if;
               end;
            end loop;
            Color (U_Idx) := 2;
         end DFS;
      begin
         for I in 1 .. N loop
            declare
               U  : constant Unit_Id  := Unit_Vecs.Element (Lib_Units, I);
               UR : constant Unit_Rec := Get_Unit (U);
            begin
               -- Body depends on its corresponding spec
               if UR.Kind in A_Library_Unit_Body
                 and then Unit_Valid (UR.Corresp_Decl)
                 and then UR.Corresp_Decl /= U
               then
                  declare
                     S_Idx : constant Natural := Find_Unit_Idx (UR.Corresp_Decl);
                  begin
                     if S_Idx > 0 then
                        Add_Edge (I, S_Idx);
                     end if;
                  end;
               end if;

               -- Semantic supporters (with clauses & parent units)
               for SI in Unit_Vecs.First_Index (UR.Supporters) .. Unit_Vecs.Last_Index (UR.Supporters) loop
                  declare
                     Sup : constant Unit_Id := Unit_Vecs.Element (UR.Supporters, SI);
                  begin
                  if Unit_Valid (Sup) and then Sup /= U then
                     declare
                        Sup_Idx : constant Natural := Find_Unit_Idx (Sup);
                     begin
                        if Sup_Idx > 0 then
                           Add_Edge (I, Sup_Idx);
                           if Get_Unit (Sup).Has_Elab_Body
                             and then Unit_Valid (Get_Unit (Sup).Corresp_Body)
                           then
                              declare
                                 B_Idx : constant Natural :=
                                   Find_Unit_Idx (Get_Unit (Sup).Corresp_Body);
                              begin
                                 if B_Idx > 0 and then B_Idx /= I then
                                    Add_Edge (I, B_Idx);
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
                  end;
               end loop;

               -- pragma Elaborate targets (RM 10.2.1(20))
               for EI in Str_Vecs.First_Index (UR.Elab_Units) .. Str_Vecs.Last_Index (UR.Elab_Units) loop
                  declare
                     T_Low : constant Unbounded_String := Str_Vecs.Element (UR.Elab_Units, EI);
                     Low_S : constant String  := To_String (T_Low);
                     S_Idx : constant Natural := Find_Lib_Idx (Low_S, Want_Body => False);
                     B_Idx : constant Natural := Find_Lib_Idx (Low_S, Want_Body => True);
                  begin
                     if S_Idx > 0 and then S_Idx /= I then
                        Add_Edge (I, S_Idx);
                     end if;
                     if B_Idx > 0 then
                        Add_Edge (I, B_Idx);
                     elsif S_Idx = I then
                        Add_Edge (I, S_Idx);
                     end if;
                  end;
               end loop;

               -- pragma Elaborate_All targets (RM 10.2.1(23))
               for EI in Str_Vecs.First_Index (UR.Elab_All_Units) .. Str_Vecs.Last_Index (UR.Elab_All_Units) loop
                  Add_Elab_All_Edges (I, To_String (Str_Vecs.Element (UR.Elab_All_Units, EI)));
               end loop;
            end;
         end loop;

         -- Prefer starting DFS from user-supplied Units so diagnostics attach cleanly
         for I in 1 .. N loop
            if Color (I) = 0 and then Is_In_Units (Unit_Vecs.Element (Lib_Units, I)) then
               DFS (I);
               exit when Found_Cycle;
            end if;
         end loop;
         if not Found_Cycle then
            for I in 1 .. N loop
               if Color (I) = 0 then
                  DFS (I);
                  exit when Found_Cycle;
               end if;
            end loop;
         end if;
      end;

      S.Cur_File := Saved_File;
   end Check_Elaboration_Cycles;

   procedure Analyze_Units (S : Sem_Context; Units : Unit_Vecs.Vector) is
   begin
      -- Pass 1: Specifications, generics, renamings, instantiations, configurations
      for UI in Unit_Vecs.First_Index (Units) .. Unit_Vecs.Last_Index (Units) loop
         declare
            U : constant Unit_Id := Unit_Vecs.Element (Units, UI);
         begin
            if Unit_Valid (U) then
               declare
                  K : constant Unit_Kinds := Get_Unit (U).Kind;
               begin
                  if K not in A_Library_Unit_Body and then K not in A_Subunit then
                     Analyze_Unit (S, U);
                  end if;
               end;
            end if;
         end;
      end loop;

      -- Pass 2: Library unit bodies
      for UI in Unit_Vecs.First_Index (Units) .. Unit_Vecs.Last_Index (Units) loop
         declare
            U : constant Unit_Id := Unit_Vecs.Element (Units, UI);
         begin
            if Unit_Valid (U) and then Get_Unit (U).Kind in A_Library_Unit_Body then
               Analyze_Unit (S, U);
            end if;
         end;
      end loop;

      -- Pass 3: Subunits
      for UI in Unit_Vecs.First_Index (Units) .. Unit_Vecs.Last_Index (Units) loop
         declare
            U : constant Unit_Id := Unit_Vecs.Element (Units, UI);
         begin
            if Unit_Valid (U) and then Get_Unit (U).Kind in A_Subunit then
               Analyze_Unit (S, U);
            end if;
         end;
      end loop;

      -- Pass 4: Elaboration circularity check (RM 10.2(9, 17))
      Check_Elaboration_Cycles (S, Units);
   end Analyze_Units;

end A95_Sem;
