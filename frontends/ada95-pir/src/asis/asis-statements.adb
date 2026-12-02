-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 ASIS 2.0 implementation: Asis.Statements.

with Ada.Containers.Vectors;
with A95_Ids;             use A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;          use Asis.Store;

package body Asis.Statements is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   procedure Raise_Inappropriate (Query : Wide_String) with No_Return;

   procedure Raise_Inappropriate (Query : Wide_String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Asis.Errors.Value_Error,
         Diagnosis => Query & ": inappropriate element");
      raise Asis.Exceptions.ASIS_Inappropriate_Element;
   end Raise_Inappropriate;

   function Fetch_Statement (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Statement or else Rec.Stmt_Kind = Not_A_Statement then
            Raise_Inappropriate (Query);
         end if;
         return Rec;
      end;
   end Fetch_Statement;

   function Fetch_Path (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Path or else Rec.Path_Kind = Not_A_Path then
            Raise_Inappropriate (Query);
         end if;
         return Rec;
      end;
   end Fetch_Path;

   function Fetch_Handler (E : Asis.Element; Query : Wide_String) return Node_Rec is
      N : constant Node_Id := Elem_Node (E);
   begin
      if not Node_Valid (N) then
         Raise_Inappropriate (Query);
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= An_Exception_Handler then
            Raise_Inappropriate (Query);
         end if;
         return Rec;
      end;
   end Fetch_Handler;

   function Safe_Elem (N : Node_Id) return Element is
   begin
      if not Node_Valid (N) then
         return Nil_Element;
      end if;
      return Make_Elem (N);
   end Safe_Elem;

   function Safe_List (S : List_Slice) return Element_List is
   begin
      if List_Length (S) = 0 then
         return Nil_Element_List;
      end if;
      return List_To_Elems (S);
   end Safe_List;

   function Filter_List
     (S               : List_Slice;
      Include_Pragmas : Boolean) return Element_List
   is
      Len : constant Natural := List_Length (S);
   begin
      if Len = 0 then
         return Nil_Element_List;
      end if;

      if Include_Pragmas then
         return List_To_Elems (S);
      end if;

      declare
         V : Node_Vecs.Vector;
      begin
         for I in 1 .. Len loop
            declare
               Item : constant Node_Id := List_Item (S, I);
            begin
               if Node_Valid (Item)
                 and then Get_Node (Item).Elem_Kind /= A_Pragma
               then
                  V.Append (Item);
               end if;
            end;
         end loop;
         if V.Is_Empty then
            return Nil_Element_List;
         end if;
         return Vec_To_Elems (V);
      end;
   end Filter_List;

   function Is_Ident_Char (C : Character) return Boolean is
   begin
      return C in 'a' .. 'z' | 'A' .. 'Z' | '0' .. '9' | '_';
   end Is_Ident_Char;

   function Contains_Word (Text : String; Lower_Word : String) return Boolean is
      Low : constant String := To_Lower (Text);
      W   : constant Natural := Lower_Word'Length;
   begin
      if W = 0 or else Low'Length < W then
         return False;
      end if;

      for I in Low'First .. Low'Last - W + 1 loop
         if Low (I .. I + W - 1) = Lower_Word then
            declare
               Before_Ok : constant Boolean :=
                 (I = Low'First) or else not Is_Ident_Char (Low (I - 1));
               After_Ok  : constant Boolean :=
                 (I + W - 1 = Low'Last) or else not Is_Ident_Char (Low (I + W));
            begin
               if Before_Ok and then After_Ok then
                  return True;
               end if;
            end;
         end if;
      end loop;
      return False;
   end Contains_Word;

   function Strip_Line_Comment (S : String) return String is
      In_Str : Boolean := False;
      I      : Positive := S'First;
   begin
      while I <= S'Last loop
         if S (I) = '"' then
            In_Str := not In_Str;
         elsif not In_Str and then S (I) = '-'
           and then I < S'Last and then S (I + 1) = '-'
         then
            return S (S'First .. I - 1);
         end if;
         I := I + 1;
      end loop;
      return S;
   end Strip_Line_Comment;

   function Rightmost_Name_Node (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
   begin
      while Node_Valid (Cur) loop
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = An_Expression then
               case R.Expr_Kind is
                  when A_Selected_Component =>
                     Cur := R.C2;
                  when An_Indexed_Component =>
                     Cur := R.C1;
                  when others =>
                     return Cur;
               end case;
            else
               return Cur;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Rightmost_Name_Node;

   function Is_Callable_Stmt_Decl (N : Node_Id) return Boolean is
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (N);
      begin
         if R.Elem_Kind /= A_Declaration then
            return False;
         end if;
         return R.Decl_Kind in
             A_Procedure_Declaration
           | A_Procedure_Body_Declaration
           | A_Procedure_Body_Stub
           | A_Procedure_Renaming_Declaration
           | A_Procedure_Instantiation
           | A_Formal_Procedure_Declaration
           | An_Entry_Declaration
           | A_Generic_Procedure_Declaration;
      end;
   end Is_Callable_Stmt_Decl;

   function Resolve_Decl_From_Def (Def : Node_Id) return Node_Id is
   begin
      if not Node_Valid (Def) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (Def);
      begin
         if R.Elem_Kind = A_Declaration then
            return Def;
         elsif R.Elem_Kind = A_Defining_Name then
            declare
               Par : Node_Id := R.Parent;
            begin
               if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Defining_Name then
                  Par := Get_Node (Par).Parent;
               end if;
               if Node_Valid (Par) and then Get_Node (Par).Elem_Kind = A_Declaration then
                  return Par;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Decl_From_Def;

   function Resolve_Called_Entity_Node (Stmt_Rec : Node_Rec) return Node_Id is
   begin
      if Stmt_Rec.Is_Dispatching_Call then
         return Nil_Node_Id;
      end if;

      if Node_Valid (Stmt_Rec.C1) then
         declare
            C1_Rec : constant Node_Rec := Get_Node (Stmt_Rec.C1);
         begin
            if C1_Rec.Elem_Kind = An_Expression
              and then C1_Rec.Expr_Kind = An_Explicit_Dereference
            then
               return Nil_Node_Id;
            end if;
         end;
      end if;

      if Is_Callable_Stmt_Decl (Stmt_Rec.Sem_Decl) then
         return Stmt_Rec.Sem_Decl;
      end if;

      declare
         D : constant Node_Id := Resolve_Decl_From_Def (Stmt_Rec.Sem_Def);
      begin
         if Is_Callable_Stmt_Decl (D) then
            return D;
         end if;
      end;

      if Node_Valid (Stmt_Rec.C1) then
         declare
            C1_Rec : constant Node_Rec := Get_Node (Stmt_Rec.C1);
         begin
            if C1_Rec.Elem_Kind = An_Expression
              and then C1_Rec.Expr_Kind = An_Attribute_Reference
            then
               if Is_Callable_Stmt_Decl (C1_Rec.Sem_Decl) then
                  return C1_Rec.Sem_Decl;
               end if;
               declare
                  D : constant Node_Id := Resolve_Decl_From_Def (C1_Rec.Sem_Def);
               begin
                  if Is_Callable_Stmt_Decl (D) then
                     return D;
                  end if;
               end;
               return Nil_Node_Id;
            end if;
         end;

         declare
            Name_N : constant Node_Id := Rightmost_Name_Node (Stmt_Rec.C1);
         begin
            if Node_Valid (Name_N) then
               declare
                  NR : constant Node_Rec := Get_Node (Name_N);
               begin
                  if Is_Callable_Stmt_Decl (NR.Sem_Decl) then
                     return NR.Sem_Decl;
                  end if;
                  declare
                     D : constant Node_Id := Resolve_Decl_From_Def (NR.Sem_Def);
                  begin
                     if Is_Callable_Stmt_Decl (D) then
                        return D;
                     end if;
                  end;
               end;
            end if;
         end;
      end if;

      return Nil_Node_Id;
   end Resolve_Called_Entity_Node;

   function Is_Callable_Any_Decl (N : Node_Id) return Boolean is
   begin
      if not Node_Valid (N) then
         return False;
      end if;
      declare
         R : constant Node_Rec := Get_Node (N);
      begin
         if R.Elem_Kind /= A_Declaration then
            return False;
         end if;
         return R.Decl_Kind in
             A_Procedure_Declaration
           | A_Procedure_Body_Declaration
           | A_Procedure_Body_Stub
           | A_Procedure_Renaming_Declaration
           | A_Procedure_Instantiation
           | A_Formal_Procedure_Declaration
           | A_Generic_Procedure_Declaration
           | A_Function_Declaration
           | A_Function_Body_Declaration
           | A_Function_Body_Stub
           | A_Function_Renaming_Declaration
           | A_Function_Instantiation
           | A_Formal_Function_Declaration
           | A_Generic_Function_Declaration
           | An_Entry_Declaration;
      end;
   end Is_Callable_Any_Decl;

   function Find_Label_In_Subtree
     (Root       : Node_Id;
      Lower_Name : String) return Node_Id
   is
      function Scan_List (S : List_Slice) return Node_Id is
         Len : constant Natural := List_Length (S);
      begin
         for I in 1 .. Len loop
            declare
               Found : constant Node_Id :=
                 Find_Label_In_Subtree (List_Item (S, I), Lower_Name);
            begin
               if Node_Valid (Found) then
                  return Found;
               end if;
            end;
         end loop;
         return Nil_Node_Id;
      end Scan_List;
   begin
      if not Node_Valid (Root) then
         return Nil_Node_Id;
      end if;

      declare
         R : constant Node_Rec := Get_Node (Root);
      begin
         if R.Elem_Kind = A_Statement then
            --  Check labels attached directly to this statement
            for I in 1 .. List_Length (R.Labels) loop
               declare
                  Lbl : constant Node_Id := List_Item (R.Labels, I);
               begin
                  if Node_Valid (Lbl)
                    and then To_Lower (Name_Text (Get_Node (Lbl).Name)) = Lower_Name
                  then
                     return Root;
                  end if;
               end;
            end loop;

            --  Recurse into nested statements/paths/handlers
            case R.Stmt_Kind is
               when An_If_Statement
                  | A_Case_Statement
                  | A_Selective_Accept_Statement
                  | A_Timed_Entry_Call_Statement
                  | A_Conditional_Entry_Call_Statement
                  | An_Asynchronous_Select_Statement
               =>
                  return Scan_List (R.L1);
               when A_Loop_Statement
                  | A_While_Loop_Statement
                  | A_For_Loop_Statement
               =>
                  return Scan_List (R.L1);
               when A_Block_Statement =>
                  declare
                     F : constant Node_Id := Scan_List (R.L2);
                  begin
                     if Node_Valid (F) then
                        return F;
                     end if;
                     return Scan_List (R.L3);
                  end;
               when An_Accept_Statement =>
                  declare
                     F : constant Node_Id := Scan_List (R.L2);
                  begin
                     if Node_Valid (F) then
                        return F;
                     end if;
                     return Scan_List (R.L3);
                  end;
               when others =>
                  return Nil_Node_Id;
            end case;

         elsif R.Elem_Kind = A_Path then
            if R.Path_Kind = A_Case_Path then
               return Scan_List (R.L2);
            else
               return Scan_List (R.L1);
            end if;

         elsif R.Elem_Kind = An_Exception_Handler then
            return Scan_List (R.L2);

         elsif R.Elem_Kind = A_Declaration then
            case R.Decl_Kind is
               when A_Procedure_Body_Declaration
                  | A_Function_Body_Declaration
                  | An_Entry_Body_Declaration
               =>
                  declare
                     F : constant Node_Id := Scan_List (R.L4);
                  begin
                     if Node_Valid (F) then
                        return F;
                     end if;
                     return Scan_List (R.L5);
                  end;
               when A_Package_Body_Declaration
                  | A_Task_Body_Declaration
               =>
                  declare
                     F : constant Node_Id := Scan_List (R.L3);
                  begin
                     if Node_Valid (F) then
                        return F;
                     end if;
                     return Scan_List (R.L4);
                  end;
               when others =>
                  return Nil_Node_Id;
            end case;
         end if;
      end;

      return Nil_Node_Id;
   end Find_Label_In_Subtree;

   type Formal_Entry is record
      Def_Name     : Node_Id := Nil_Node_Id;
      Default_Expr : Node_Id := Nil_Node_Id;
   end record;

   package Formal_Vecs is new Ada.Containers.Vectors (Positive, Formal_Entry);

   function Get_Formal_Profile_Slice (Stmt_Rec : Node_Rec) return List_Slice is
      Decl_N : constant Node_Id := Resolve_Called_Entity_Node (Stmt_Rec);
   begin
      if Node_Valid (Decl_N) then
         declare
            DR : constant Node_Rec := Get_Node (Decl_N);
         begin
            if DR.Decl_Kind = A_Procedure_Instantiation
              and then Node_Valid (DR.Sem_Extra)
            then
               return Get_Node (DR.Sem_Extra).L2;
            end if;
            return DR.L2;
         end;
      end if;

      --  Access-to-procedure implicit or explicit dereference
      if Node_Valid (Stmt_Rec.C1) then
         declare
            Pref_N : Node_Id := Stmt_Rec.C1;
         begin
            if Get_Node (Pref_N).Elem_Kind = An_Expression
              and then Get_Node (Pref_N).Expr_Kind = An_Explicit_Dereference
            then
               Pref_N := Get_Node (Pref_N).C1;
            end if;
            if Node_Valid (Pref_N) then
               declare
                  Type_N : Node_Id := Get_Node (Pref_N).Sem_Type;
               begin
                  if Node_Valid (Type_N)
                    and then Get_Node (Type_N).Elem_Kind = A_Declaration
                  then
                     if Get_Node (Type_N).Decl_Kind = A_Subtype_Declaration
                       and then Node_Valid (Get_Node (Type_N).Sem_Base_Type)
                     then
                        Type_N := Get_Node (Type_N).Sem_Base_Type;
                     end if;
                     declare
                        View_N : constant Node_Id := Get_Node (Type_N).C2;
                     begin
                        if Node_Valid (View_N) then
                           declare
                              VR : constant Node_Rec := Get_Node (View_N);
                           begin
                              if VR.Elem_Kind = A_Definition
                                and then VR.Def_Kind = A_Type_Definition
                                and then VR.Type_Kind = An_Access_Type_Definition
                                and then VR.Access_Type_Kind in Access_To_Subprogram_Definition
                              then
                                 return VR.L1;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      return Empty_Slice;
   end Get_Formal_Profile_Slice;

   function Build_Normalized_Call_Params (Call_Id : Node_Id) return Element_List is
      Rec : Node_Rec := Get_Node (Call_Id);
   begin
      if List_Length (Rec.L2) > 0 then
         return List_To_Elems (Rec.L2);
      end if;

      declare
         Profile : constant List_Slice := Get_Formal_Profile_Slice (Rec);
         Formals : Formal_Vecs.Vector;
      begin
         for I in 1 .. List_Length (Profile) loop
            declare
               P_Node : constant Node_Id := List_Item (Profile, I);
            begin
               if Node_Valid (P_Node) then
                  declare
                     PR : constant Node_Rec := Get_Node (P_Node);
                  begin
                     for J in 1 .. List_Length (PR.L1) loop
                        Formals.Append
                          ((Def_Name     => List_Item (PR.L1, J),
                            Default_Expr => PR.C2));
                     end loop;
                  end;
               end if;
            end;
         end loop;

         if Formals.Is_Empty then
            if List_Length (Rec.L1) = 0 then
               return Nil_Element_List;
            end if;

            --  No formal profile resolved: create normalized wrappers around actuals
            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     Orig_A : constant Node_Id := List_Item (Rec.L1, I);
                     ORec   : constant Node_Rec := Get_Node (Orig_A);
                     N_Id   : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, ORec.Span);
                     N_Rec  : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent             := Call_Id;
                     N_Rec.Assoc_Kind         := A_Parameter_Association;
                     N_Rec.Is_Normalized      := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.Is_Defaulted_Assoc := False;
                     N_Rec.C1                 := ORec.C1;
                     N_Rec.C2                 := ORec.C2;
                     Set_Node (N_Id, N_Rec);
                     Norm_Nodes.Append (N_Id);
                  end;
               end loop;
               Rec.L2 := Make_List (Norm_Nodes, Call_Id);
               Set_Node (Call_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end if;

         --  Match explicit actuals to formals
         declare
            Num_F   : constant Natural := Natural (Formals.Length);
            Matched : array (1 .. Num_F) of Node_Id := (others => Nil_Node_Id);
            Pos_Idx : Natural := 0;
         begin
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  A_Id : constant Node_Id := List_Item (Rec.L1, I);
                  ARec : constant Node_Rec := Get_Node (A_Id);
               begin
                  if not Node_Valid (ARec.C1) then
                     Pos_Idx := Pos_Idx + 1;
                     if Pos_Idx <= Num_F then
                        Matched (Pos_Idx) := ARec.C2;
                     end if;
                  else
                     declare
                        F_Rec   : constant Node_Rec := Get_Node (ARec.C1);
                        F_Lower : constant String := To_Lower (Name_Text (F_Rec.Name));
                     begin
                        for K in 1 .. Num_F loop
                           declare
                              FD : constant Node_Id := Formals.Element (K).Def_Name;
                           begin
                              if (Node_Valid (F_Rec.Sem_Def) and then F_Rec.Sem_Def = FD)
                                or else
                                (Node_Valid (FD)
                                 and then To_Lower (Name_Text (Get_Node (FD).Name)) = F_Lower)
                              then
                                 Matched (K) := ARec.C2;
                                 exit;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end loop;

            declare
               Norm_Nodes : Node_Vecs.Vector;
            begin
               for K in 1 .. Num_F loop
                  declare
                     FE    : constant Formal_Entry := Formals.Element (K);
                     N_Id  : constant Node_Id :=
                       New_Node (Rec.Unit, An_Association, Rec.Span);
                     N_Rec : Node_Rec := Get_Node (N_Id);
                  begin
                     N_Rec.Parent              := Call_Id;
                     N_Rec.Assoc_Kind          := A_Parameter_Association;
                     N_Rec.Is_Normalized       := True;
                     N_Rec.Is_Part_Of_Implicit := True;
                     N_Rec.C1                  := FE.Def_Name;
                     if Node_Valid (Matched (K)) then
                        N_Rec.C2                 := Matched (K);
                        N_Rec.Is_Defaulted_Assoc := False;
                     else
                        N_Rec.C2                 := FE.Default_Expr;
                        N_Rec.Is_Defaulted_Assoc := True;
                     end if;
                     Set_Node (N_Id, N_Rec);
                     Norm_Nodes.Append (N_Id);
                  end;
               end loop;

               Rec.L2 := Make_List (Norm_Nodes, Call_Id);
               Set_Node (Call_Id, Rec);
               return List_To_Elems (Rec.L2);
            end;
         end;
      end;
   end Build_Normalized_Call_Params;

   -- =========================================================================
   -- 18.1 function Label_Names
   -- =========================================================================

   function Label_Names (Statement : in Asis.Statement)
                         return Asis.Defining_Name_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Label_Names");
   begin
      return Safe_List (Rec.Labels);
   end Label_Names;

   -- =========================================================================
   -- 18.2 function Assignment_Variable_Name
   -- =========================================================================

   function Assignment_Variable_Name (Statement : in Asis.Statement)
                                      return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Assignment_Variable_Name");
   begin
      if Rec.Stmt_Kind /= An_Assignment_Statement then
         Raise_Inappropriate ("Asis.Statements.Assignment_Variable_Name");
      end if;
      return Safe_Elem (Rec.C1);
   end Assignment_Variable_Name;

   -- =========================================================================
   -- 18.3 function Assignment_Expression
   -- =========================================================================

   function Assignment_Expression (Statement : in Asis.Statement)
                                   return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Assignment_Expression");
   begin
      if Rec.Stmt_Kind /= An_Assignment_Statement then
         Raise_Inappropriate ("Asis.Statements.Assignment_Expression");
      end if;
      return Safe_Elem (Rec.C2);
   end Assignment_Expression;

   -- =========================================================================
   -- 18.4 function Statement_Paths
   -- =========================================================================

   function Statement_Paths (Statement       : in Asis.Statement;
                             Include_Pragmas : in Boolean := False)
                             return Asis.Path_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Statement_Paths");
   begin
      case Rec.Stmt_Kind is
         when An_If_Statement
            | A_Case_Statement
            | A_Selective_Accept_Statement
            | A_Timed_Entry_Call_Statement
            | A_Conditional_Entry_Call_Statement
            | An_Asynchronous_Select_Statement
         =>
            return Filter_List (Rec.L1, Include_Pragmas);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Statement_Paths");
      end case;
   end Statement_Paths;

   -- =========================================================================
   -- 18.5 function Condition_Expression
   -- =========================================================================

   function Condition_Expression (Path : in Asis.Path)
                                  return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Path (Path, "Asis.Statements.Condition_Expression");
   begin
      case Rec.Path_Kind is
         when An_If_Path | An_Elsif_Path =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Condition_Expression");
      end case;
   end Condition_Expression;

   -- =========================================================================
   -- 18.6 function Sequence_Of_Statements
   -- =========================================================================

   function Sequence_Of_Statements (Path            : in Asis.Path;
                                    Include_Pragmas : in Boolean := False)
                                    return Asis.Statement_List
   is
      Rec : constant Node_Rec :=
        Fetch_Path (Path, "Asis.Statements.Sequence_Of_Statements");
   begin
      if Rec.Path_Kind = A_Case_Path then
         return Filter_List (Rec.L2, Include_Pragmas);
      else
         return Filter_List (Rec.L1, Include_Pragmas);
      end if;
   end Sequence_Of_Statements;

   -- =========================================================================
   -- 18.7 function Case_Expression
   -- =========================================================================

   function Case_Expression (Statement : in Asis.Statement)
                             return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Case_Expression");
   begin
      if Rec.Stmt_Kind /= A_Case_Statement then
         Raise_Inappropriate ("Asis.Statements.Case_Expression");
      end if;
      return Safe_Elem (Rec.C1);
   end Case_Expression;

   -- =========================================================================
   -- 18.8 function Case_Statement_Alternative_Choices
   -- =========================================================================

   function Case_Statement_Alternative_Choices (Path : in Asis.Path)
                                                return Asis.Element_List
   is
      Rec : constant Node_Rec :=
        Fetch_Path (Path, "Asis.Statements.Case_Statement_Alternative_Choices");
   begin
      if Rec.Path_Kind /= A_Case_Path then
         Raise_Inappropriate ("Asis.Statements.Case_Statement_Alternative_Choices");
      end if;
      return Safe_List (Rec.L1);
   end Case_Statement_Alternative_Choices;

   -- =========================================================================
   -- 18.9 function Statement_Identifier
   -- =========================================================================

   function Statement_Identifier (Statement : in Asis.Statement)
                                  return Asis.Defining_Name
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Statement_Identifier");
   begin
      case Rec.Stmt_Kind is
         when A_Loop_Statement
            | A_While_Loop_Statement
            | A_For_Loop_Statement
            | A_Block_Statement
         =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Statement_Identifier");
      end case;
   end Statement_Identifier;

   -- =========================================================================
   -- 18.10 function Is_Name_Repeated
   -- =========================================================================

   function Is_Name_Repeated (Statement : in Asis.Statement) return Boolean is
      N : constant Node_Id := Elem_Node (Statement);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Statement then
            return False;
         end if;

         case Rec.Stmt_Kind is
            when A_Block_Statement
               | A_Loop_Statement
               | A_While_Loop_Statement
               | A_For_Loop_Statement
            =>
               --  In Ada, any named loop or block must repeat its identifier at end
               return Node_Valid (Rec.C1);

            when An_Accept_Statement =>
               if Node_Valid (Rec.C3) then
                  return True;
               end if;
               if List_Length (Rec.L2) = 0 then
                  return False;
               end if;
               if Node_Valid (Rec.C1)
                 and then Unit_Valid (Rec.Unit)
                 and then Rec.Span.Last_Line > 0
                 and then Rec.Span.Last_Line <= Unit_Line_Count (Rec.Unit)
               then
                  declare
                     Entry_Name : constant String :=
                       To_Lower (Name_Text (Get_Node (Rec.C1).Name));
                     Line_Text  : constant String :=
                       Strip_Line_Comment (Get_Unit_Line (Rec.Unit, Rec.Span.Last_Line));
                     Last_Pos   : Natural := Line_Text'Last;
                  begin
                     if Rec.Span.Last_Col > 0 and then Rec.Span.Last_Col < Last_Pos then
                        Last_Pos := Rec.Span.Last_Col;
                     end if;
                     if Last_Pos >= Line_Text'First then
                        return Contains_Word
                          (Line_Text (Line_Text'First .. Last_Pos), Entry_Name);
                     end if;
                  end;
               end if;
               return False;

            when others =>
               return False;
         end case;
      end;
   end Is_Name_Repeated;

   -- =========================================================================
   -- 18.11 function While_Condition
   -- =========================================================================

   function While_Condition (Statement : in Asis.Statement)
                             return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.While_Condition");
   begin
      if Rec.Stmt_Kind /= A_While_Loop_Statement then
         Raise_Inappropriate ("Asis.Statements.While_Condition");
      end if;
      return Safe_Elem (Rec.C2);
   end While_Condition;

   -- =========================================================================
   -- 18.12 function For_Loop_Parameter_Specification
   -- =========================================================================

   function For_Loop_Parameter_Specification (Statement : in Asis.Statement)
                                              return Asis.Declaration
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.For_Loop_Parameter_Specification");
   begin
      if Rec.Stmt_Kind /= A_For_Loop_Statement then
         Raise_Inappropriate ("Asis.Statements.For_Loop_Parameter_Specification");
      end if;
      return Safe_Elem (Rec.C2);
   end For_Loop_Parameter_Specification;

   -- =========================================================================
   -- 18.13 function Loop_Statements
   -- =========================================================================

   function Loop_Statements (Statement       : in Asis.Statement;
                             Include_Pragmas : in Boolean := False)
                             return Asis.Statement_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Loop_Statements");
   begin
      case Rec.Stmt_Kind is
         when A_Loop_Statement
            | A_While_Loop_Statement
            | A_For_Loop_Statement
         =>
            return Filter_List (Rec.L1, Include_Pragmas);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Loop_Statements");
      end case;
   end Loop_Statements;

   -- =========================================================================
   -- 18.14 function Is_Declare_Block
   -- =========================================================================

   function Is_Declare_Block (Statement : in Asis.Statement) return Boolean is
      N : constant Node_Id := Elem_Node (Statement);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if Rec.Elem_Kind /= A_Statement or else Rec.Stmt_Kind /= A_Block_Statement then
            return False;
         end if;

         if List_Length (Rec.L1) > 0 then
            return True;
         end if;

         if Unit_Valid (Rec.Unit)
           and then Rec.Span.First_Line > 0
           and then Rec.Span.First_Line <= Unit_Line_Count (Rec.Unit)
         then
            declare
               Max_Line : constant Natural :=
                 (if Rec.Span.Last_Line > 0
                    and then Rec.Span.Last_Line <= Unit_Line_Count (Rec.Unit)
                  then Rec.Span.Last_Line
                  else Unit_Line_Count (Rec.Unit));
            begin
               for Line_No in Rec.Span.First_Line .. Max_Line loop
                  declare
                     Raw   : constant String :=
                       Strip_Line_Comment (Get_Unit_Line (Rec.Unit, Line_No));
                     Start : Natural := Raw'First;
                  begin
                     if Line_No = Rec.Span.First_Line
                       and then Rec.Span.First_Col > Start
                       and then Rec.Span.First_Col <= Raw'Last
                     then
                        Start := Rec.Span.First_Col;
                     end if;

                     if Start <= Raw'Last then
                        declare
                           Slice : constant String := Raw (Start .. Raw'Last);
                        begin
                           if Contains_Word (Slice, "declare") then
                              return True;
                           elsif Contains_Word (Slice, "begin") then
                              return False;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;
         end if;

         return False;
      end;
   end Is_Declare_Block;

   -- =========================================================================
   -- 18.15 function Block_Declarative_Items
   -- =========================================================================

   function Block_Declarative_Items
           (Statement       : in Asis.Statement;
            Include_Pragmas : in Boolean := False)
            return Asis.Declarative_Item_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Block_Declarative_Items");
   begin
      if Rec.Stmt_Kind /= A_Block_Statement then
         Raise_Inappropriate ("Asis.Statements.Block_Declarative_Items");
      end if;
      return Filter_List (Rec.L1, Include_Pragmas);
   end Block_Declarative_Items;

   -- =========================================================================
   -- 18.16 function Block_Statements
   -- =========================================================================

   function Block_Statements (Statement       : in Asis.Statement;
                              Include_Pragmas : in Boolean := False)
                              return Asis.Statement_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Block_Statements");
   begin
      if Rec.Stmt_Kind /= A_Block_Statement then
         Raise_Inappropriate ("Asis.Statements.Block_Statements");
      end if;
      return Filter_List (Rec.L2, Include_Pragmas);
   end Block_Statements;

   -- =========================================================================
   -- 18.17 function Block_Exception_Handlers
   -- =========================================================================

   function Block_Exception_Handlers (Statement       : in Asis.Statement;
                                      Include_Pragmas : in Boolean := False)
                                      return Asis.Exception_Handler_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Block_Exception_Handlers");
   begin
      if Rec.Stmt_Kind /= A_Block_Statement then
         Raise_Inappropriate ("Asis.Statements.Block_Exception_Handlers");
      end if;
      return Filter_List (Rec.L3, Include_Pragmas);
   end Block_Exception_Handlers;

   -- =========================================================================
   -- 18.18 function Exit_Loop_Name
   -- =========================================================================

   function Exit_Loop_Name (Statement : in Asis.Statement)
                            return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Exit_Loop_Name");
   begin
      if Rec.Stmt_Kind /= An_Exit_Statement then
         Raise_Inappropriate ("Asis.Statements.Exit_Loop_Name");
      end if;
      return Safe_Elem (Rec.C1);
   end Exit_Loop_Name;

   -- =========================================================================
   -- 18.19 function Exit_Condition
   -- =========================================================================

   function Exit_Condition (Statement : in Asis.Statement)
                            return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Exit_Condition");
   begin
      if Rec.Stmt_Kind /= An_Exit_Statement then
         Raise_Inappropriate ("Asis.Statements.Exit_Condition");
      end if;
      return Safe_Elem (Rec.C2);
   end Exit_Condition;

   -- =========================================================================
   -- 18.20 function Corresponding_Loop_Exited
   -- =========================================================================

   function Corresponding_Loop_Exited (Statement : in Asis.Statement)
                                       return Asis.Statement
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Corresponding_Loop_Exited");
   begin
      if Rec.Stmt_Kind /= An_Exit_Statement then
         Raise_Inappropriate ("Asis.Statements.Corresponding_Loop_Exited");
      end if;

      --  1. Check semantic link fields first
      if Node_Valid (Rec.Sem_Extra)
        and then Get_Node (Rec.Sem_Extra).Elem_Kind = A_Statement
      then
         return Make_Elem (Rec.Sem_Extra);
      end if;

      if Node_Valid (Rec.Sem_Decl)
        and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Statement
      then
         return Make_Elem (Rec.Sem_Decl);
      end if;

      if Node_Valid (Rec.Sem_Def) then
         declare
            DR : constant Node_Rec := Get_Node (Rec.Sem_Def);
         begin
            if DR.Elem_Kind = A_Statement then
               return Make_Elem (Rec.Sem_Def);
            elsif DR.Elem_Kind = A_Defining_Name
              and then Node_Valid (DR.Parent)
              and then Get_Node (DR.Parent).Elem_Kind = A_Statement
            then
               return Make_Elem (DR.Parent);
            end if;
         end;
      end if;

      --  2. Check semantic link on explicit Exit_Loop_Name
      if Node_Valid (Rec.C1) then
         declare
            Name_N : constant Node_Id := Rightmost_Name_Node (Rec.C1);
         begin
            if Node_Valid (Name_N) then
               declare
                  Def_N : constant Node_Id := Get_Node (Name_N).Sem_Def;
               begin
                  if Node_Valid (Def_N) then
                     declare
                        DR : constant Node_Rec := Get_Node (Def_N);
                     begin
                        if DR.Elem_Kind = A_Statement then
                           return Make_Elem (Def_N);
                        elsif DR.Elem_Kind = A_Defining_Name
                          and then Node_Valid (DR.Parent)
                          and then Get_Node (DR.Parent).Elem_Kind = A_Statement
                        then
                           return Make_Elem (DR.Parent);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      --  3. Structural fallback: walk enclosing parents
      declare
         Has_Target  : constant Boolean := Node_Valid (Rec.C1);
         Target_Node : constant Node_Id :=
           (if Has_Target then Rightmost_Name_Node (Rec.C1) else Nil_Node_Id);
         Target_Name : constant String :=
           (if Node_Valid (Target_Node)
            then To_Lower (Name_Text (Get_Node (Target_Node).Name))
            else "");
         Cur : Node_Id := Rec.Parent;
      begin
         while Node_Valid (Cur) loop
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Elem_Kind = A_Statement
                 and then CR.Stmt_Kind in
                     A_Loop_Statement
                   | A_While_Loop_Statement
                   | A_For_Loop_Statement
               then
                  if not Has_Target then
                     return Make_Elem (Cur);
                  elsif Node_Valid (CR.C1)
                    and then To_Lower (Name_Text (Get_Node (CR.C1).Name)) = Target_Name
                  then
                     return Make_Elem (Cur);
                  end if;
               end if;
               Cur := CR.Parent;
            end;
         end loop;
      end;

      return Nil_Element;
   end Corresponding_Loop_Exited;

   -- =========================================================================
   -- 18.21 function Return_Expression
   -- =========================================================================

   function Return_Expression (Statement : in Asis.Statement)
                               return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Return_Expression");
   begin
      if Rec.Stmt_Kind /= A_Return_Statement then
         Raise_Inappropriate ("Asis.Statements.Return_Expression");
      end if;
      return Safe_Elem (Rec.C1);
   end Return_Expression;

   -- =========================================================================
   -- 18.22 function Goto_Label
   -- =========================================================================

   function Goto_Label (Statement : in Asis.Statement)
                        return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Goto_Label");
   begin
      if Rec.Stmt_Kind /= A_Goto_Statement then
         Raise_Inappropriate ("Asis.Statements.Goto_Label");
      end if;
      return Safe_Elem (Rec.C1);
   end Goto_Label;

   -- =========================================================================
   -- 18.23 function Corresponding_Destination_Statement
   -- =========================================================================

   function Corresponding_Destination_Statement
      (Statement : in Asis.Statement)
       return Asis.Statement
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Corresponding_Destination_Statement");
   begin
      if Rec.Stmt_Kind /= A_Goto_Statement then
         Raise_Inappropriate ("Asis.Statements.Corresponding_Destination_Statement");
      end if;

      --  1. Direct semantic links on the goto statement
      if Node_Valid (Rec.Sem_Extra)
        and then Get_Node (Rec.Sem_Extra).Elem_Kind = A_Statement
      then
         return Make_Elem (Rec.Sem_Extra);
      end if;

      if Node_Valid (Rec.Sem_Decl)
        and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Statement
      then
         return Make_Elem (Rec.Sem_Decl);
      end if;

      if Node_Valid (Rec.Sem_Def) then
         declare
            DR : constant Node_Rec := Get_Node (Rec.Sem_Def);
         begin
            if DR.Elem_Kind = A_Statement then
               return Make_Elem (Rec.Sem_Def);
            elsif DR.Elem_Kind = A_Defining_Name
              and then Node_Valid (DR.Parent)
              and then Get_Node (DR.Parent).Elem_Kind = A_Statement
            then
               return Make_Elem (DR.Parent);
            end if;
         end;
      end if;

      --  2. Semantic link on the label reference C1
      if Node_Valid (Rec.C1) then
         declare
            LR : constant Node_Rec := Get_Node (Rec.C1);
         begin
            if Node_Valid (LR.Sem_Def) then
               declare
                  DR : constant Node_Rec := Get_Node (LR.Sem_Def);
               begin
                  if DR.Elem_Kind = A_Statement then
                     return Make_Elem (LR.Sem_Def);
                  elsif DR.Elem_Kind = A_Defining_Name
                    and then Node_Valid (DR.Parent)
                    and then Get_Node (DR.Parent).Elem_Kind = A_Statement
                  then
                     return Make_Elem (DR.Parent);
                  end if;
               end;
            end if;
         end;
      end if;

      --  3. Structural fallback: search enclosing declarative/body scope for label
      if Node_Valid (Rec.C1) then
         declare
            Target_Name : constant String :=
              To_Lower (Name_Text (Get_Node (Rec.C1).Name));
            Scope : Node_Id := Rec.Parent;
         begin
            while Node_Valid (Scope) loop
               declare
                  SR : constant Node_Rec := Get_Node (Scope);
               begin
                  if (SR.Elem_Kind = A_Statement
                      and then SR.Stmt_Kind in A_Block_Statement | An_Accept_Statement)
                    or else SR.Elem_Kind = A_Declaration
                  then
                     declare
                        Found : constant Node_Id :=
                          Find_Label_In_Subtree (Scope, Target_Name);
                     begin
                        if Node_Valid (Found) then
                           return Make_Elem (Found);
                        end if;
                     end;
                     if SR.Elem_Kind = A_Declaration then
                        exit;
                     end if;
                  end if;
                  Scope := SR.Parent;
               end;
            end loop;
         end;
      end if;

      return Nil_Element;
   end Corresponding_Destination_Statement;

   -- =========================================================================
   -- 18.24 function Called_Name
   -- =========================================================================

   function Called_Name (Statement : in Asis.Statement)
                         return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Called_Name");
   begin
      case Rec.Stmt_Kind is
         when An_Entry_Call_Statement | A_Procedure_Call_Statement =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Called_Name");
      end case;
   end Called_Name;

   -- =========================================================================
   -- 18.25 function Corresponding_Called_Entity
   -- =========================================================================

   function Corresponding_Called_Entity (Statement : in Asis.Statement)
                                         return Asis.Declaration
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Corresponding_Called_Entity");
   begin
      case Rec.Stmt_Kind is
         when An_Entry_Call_Statement | A_Procedure_Call_Statement =>
            return Safe_Elem (Resolve_Called_Entity_Node (Rec));
         when others =>
            Raise_Inappropriate ("Asis.Statements.Corresponding_Called_Entity");
      end case;
   end Corresponding_Called_Entity;

   -- =========================================================================
   -- 18.26 function Call_Statement_Parameters
   -- =========================================================================

   function Call_Statement_Parameters (Statement  : in Asis.Statement;
                                       Normalized : in Boolean := False)
                                       return Asis.Association_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Call_Statement_Parameters");
   begin
      case Rec.Stmt_Kind is
         when An_Entry_Call_Statement | A_Procedure_Call_Statement =>
            if not Normalized then
               return Safe_List (Rec.L1);
            end if;

            if Node_Valid (Rec.C1)
              and then Get_Node (Rec.C1).Elem_Kind = An_Expression
              and then Get_Node (Rec.C1).Expr_Kind = An_Attribute_Reference
            then
               Raise_Inappropriate ("Asis.Statements.Call_Statement_Parameters");
            end if;

            if Rec.Is_Dispatching_Call then
               return Nil_Element_List;
            end if;

            return Build_Normalized_Call_Params (Elem_Node (Statement));

         when others =>
            Raise_Inappropriate ("Asis.Statements.Call_Statement_Parameters");
      end case;
   end Call_Statement_Parameters;

   -- =========================================================================
   -- 18.27 function Accept_Entry_Index
   -- =========================================================================

   function Accept_Entry_Index (Statement : in Asis.Statement)
                                return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Accept_Entry_Index");
   begin
      if Rec.Stmt_Kind /= An_Accept_Statement then
         Raise_Inappropriate ("Asis.Statements.Accept_Entry_Index");
      end if;
      return Safe_Elem (Rec.C2);
   end Accept_Entry_Index;

   -- =========================================================================
   -- 18.28 function Accept_Entry_Direct_Name
   -- =========================================================================

   function Accept_Entry_Direct_Name (Statement : in Asis.Statement)
                                      return Asis.Name
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Accept_Entry_Direct_Name");
   begin
      if Rec.Stmt_Kind /= An_Accept_Statement then
         Raise_Inappropriate ("Asis.Statements.Accept_Entry_Direct_Name");
      end if;
      return Safe_Elem (Rec.C1);
   end Accept_Entry_Direct_Name;

   -- =========================================================================
   -- 18.29 function Accept_Parameters
   -- =========================================================================

   function Accept_Parameters (Statement : in Asis.Statement)
                               return Asis.Parameter_Specification_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Accept_Parameters");
   begin
      if Rec.Stmt_Kind /= An_Accept_Statement then
         Raise_Inappropriate ("Asis.Statements.Accept_Parameters");
      end if;
      return Safe_List (Rec.L1);
   end Accept_Parameters;

   -- =========================================================================
   -- 18.30 function Accept_Body_Statements
   -- =========================================================================

   function Accept_Body_Statements (Statement       : in Asis.Statement;
                                    Include_Pragmas : in Boolean := False)
                                    return Asis.Statement_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Accept_Body_Statements");
   begin
      if Rec.Stmt_Kind /= An_Accept_Statement then
         Raise_Inappropriate ("Asis.Statements.Accept_Body_Statements");
      end if;
      return Filter_List (Rec.L2, Include_Pragmas);
   end Accept_Body_Statements;

   -- =========================================================================
   -- 18.31 function Accept_Body_Exception_Handlers
   -- =========================================================================

   function Accept_Body_Exception_Handlers
                (Statement       : in Asis.Statement;
                 Include_Pragmas : in Boolean := False)
                 return Asis.Statement_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Accept_Body_Exception_Handlers");
   begin
      if Rec.Stmt_Kind /= An_Accept_Statement then
         Raise_Inappropriate ("Asis.Statements.Accept_Body_Exception_Handlers");
      end if;
      return Filter_List (Rec.L3, Include_Pragmas);
   end Accept_Body_Exception_Handlers;

   -- =========================================================================
   -- 18.32 function Corresponding_Entry
   -- =========================================================================

   function Corresponding_Entry (Statement : in Asis.Statement)
                                 return Asis.Declaration
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Corresponding_Entry");
   begin
      if Rec.Stmt_Kind /= An_Accept_Statement then
         Raise_Inappropriate ("Asis.Statements.Corresponding_Entry");
      end if;

      if Node_Valid (Rec.Sem_Decl)
        and then Get_Node (Rec.Sem_Decl).Elem_Kind = A_Declaration
      then
         return Make_Elem (Rec.Sem_Decl);
      end if;

      declare
         D : constant Node_Id := Resolve_Decl_From_Def (Rec.Sem_Def);
      begin
         if Node_Valid (D) then
            return Make_Elem (D);
         end if;
      end;

      if Node_Valid (Rec.C1) then
         declare
            NR : constant Node_Rec := Get_Node (Rec.C1);
         begin
            if Node_Valid (NR.Sem_Decl)
              and then Get_Node (NR.Sem_Decl).Elem_Kind = A_Declaration
            then
               return Make_Elem (NR.Sem_Decl);
            end if;
            return Safe_Elem (Resolve_Decl_From_Def (NR.Sem_Def));
         end;
      end if;

      return Nil_Element;
   end Corresponding_Entry;

   -- =========================================================================
   -- 18.33 function Requeue_Entry_Name
   -- =========================================================================

   function Requeue_Entry_Name (Statement : in Asis.Statement)
                                return Asis.Name
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Requeue_Entry_Name");
   begin
      case Rec.Stmt_Kind is
         when A_Requeue_Statement | A_Requeue_Statement_With_Abort =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Requeue_Entry_Name");
      end case;
   end Requeue_Entry_Name;

   -- =========================================================================
   -- 18.34 function Delay_Expression
   -- =========================================================================

   function Delay_Expression (Statement : in Asis.Statement)
                              return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Delay_Expression");
   begin
      case Rec.Stmt_Kind is
         when A_Delay_Until_Statement | A_Delay_Relative_Statement =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Delay_Expression");
      end case;
   end Delay_Expression;

   -- =========================================================================
   -- 18.35 function Guard
   -- =========================================================================

   function Guard (Path : in Asis.Path)
                   return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Path (Path, "Asis.Statements.Guard");
   begin
      case Rec.Path_Kind is
         when A_Select_Path | An_Or_Path =>
            return Safe_Elem (Rec.C1);
         when others =>
            Raise_Inappropriate ("Asis.Statements.Guard");
      end case;
   end Guard;

   -- =========================================================================
   -- 18.36 function Aborted_Tasks
   -- =========================================================================

   function Aborted_Tasks (Statement : in Asis.Statement)
                           return Asis.Expression_List
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Aborted_Tasks");
   begin
      if Rec.Stmt_Kind /= An_Abort_Statement then
         Raise_Inappropriate ("Asis.Statements.Aborted_Tasks");
      end if;
      return Safe_List (Rec.L1);
   end Aborted_Tasks;

   -- =========================================================================
   -- 18.37 function Choice_Parameter_Specification
   -- =========================================================================

   function Choice_Parameter_Specification
      (Handler : in Asis.Exception_Handler)
       return Asis.Declaration
   is
      Rec : constant Node_Rec :=
        Fetch_Handler (Handler, "Asis.Statements.Choice_Parameter_Specification");
   begin
      return Safe_Elem (Rec.C1);
   end Choice_Parameter_Specification;

   -- =========================================================================
   -- 18.38 function Exception_Choices
   -- =========================================================================

   function Exception_Choices (Handler : in Asis.Exception_Handler)
                               return Asis.Element_List
   is
      Rec : constant Node_Rec :=
        Fetch_Handler (Handler, "Asis.Statements.Exception_Choices");
   begin
      return Safe_List (Rec.L1);
   end Exception_Choices;

   -- =========================================================================
   -- 18.39 function Handler_Statements
   -- =========================================================================

   function Handler_Statements (Handler         : in Asis.Exception_Handler;
                                Include_Pragmas : in Boolean := False)
                                return Asis.Statement_List
   is
      Rec : constant Node_Rec :=
        Fetch_Handler (Handler, "Asis.Statements.Handler_Statements");
   begin
      return Filter_List (Rec.L2, Include_Pragmas);
   end Handler_Statements;

   -- =========================================================================
   -- 18.40 function Raised_Exception
   -- =========================================================================

   function Raised_Exception (Statement : in Asis.Statement)
                              return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Raised_Exception");
   begin
      if Rec.Stmt_Kind /= A_Raise_Statement then
         Raise_Inappropriate ("Asis.Statements.Raised_Exception");
      end if;
      return Safe_Elem (Rec.C1);
   end Raised_Exception;

   -- =========================================================================
   -- 18.41 function Qualified_Expression
   -- =========================================================================

   function Qualified_Expression (Statement : in Asis.Statement)
                                  return Asis.Expression
   is
      Rec : constant Node_Rec :=
        Fetch_Statement (Statement, "Asis.Statements.Qualified_Expression");
   begin
      if Rec.Stmt_Kind /= A_Code_Statement then
         Raise_Inappropriate ("Asis.Statements.Qualified_Expression");
      end if;
      return Safe_Elem (Rec.C1);
   end Qualified_Expression;

   -- =========================================================================
   -- 18.42 function Is_Dispatching_Call
   -- =========================================================================

   function Is_Dispatching_Call (Call : in Asis.Element) return Boolean is
      N : constant Node_Id := Elem_Node (Call);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if (Rec.Elem_Kind = An_Expression and then Rec.Expr_Kind = A_Function_Call)
           or else (Rec.Elem_Kind = A_Statement and then Rec.Stmt_Kind = A_Procedure_Call_Statement)
         then
            return Rec.Is_Dispatching_Call;
         end if;
         return False;
      end;
   end Is_Dispatching_Call;

   -- =========================================================================
   -- 18.43 function Is_Call_On_Dispatching_Operation
   -- =========================================================================

   function Is_Call_On_Dispatching_Operation (Call : in Asis.Element)
                                             return Boolean
   is
      N : constant Node_Id := Elem_Node (Call);
   begin
      if not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
      begin
         if not ((Rec.Elem_Kind = An_Expression and then Rec.Expr_Kind = A_Function_Call)
                 or else (Rec.Elem_Kind = A_Statement
                          and then Rec.Stmt_Kind = A_Procedure_Call_Statement))
         then
            return False;
         end if;

         if Rec.Is_Dispatching_Call or else Rec.Sem_Tag_Slot >= 0 then
            return True;
         end if;

         --  Check resolved target declaration / defining name for vtable tag slot
         if Is_Callable_Any_Decl (Rec.Sem_Decl)
           and then Get_Node (Rec.Sem_Decl).Sem_Tag_Slot >= 0
         then
            return True;
         end if;

         if Node_Valid (Rec.Sem_Def) then
            if Get_Node (Rec.Sem_Def).Sem_Tag_Slot >= 0 then
               return True;
            end if;
            declare
               D : constant Node_Id := Resolve_Decl_From_Def (Rec.Sem_Def);
            begin
               if Is_Callable_Any_Decl (D) and then Get_Node (D).Sem_Tag_Slot >= 0 then
                  return True;
               end if;
            end;
         end if;

         if Node_Valid (Rec.C1) then
            declare
               Name_N : constant Node_Id := Rightmost_Name_Node (Rec.C1);
            begin
               if Node_Valid (Name_N) then
                  declare
                     NR : constant Node_Rec := Get_Node (Name_N);
                  begin
                     if Is_Callable_Any_Decl (NR.Sem_Decl)
                       and then Get_Node (NR.Sem_Decl).Sem_Tag_Slot >= 0
                     then
                        return True;
                     end if;
                     if Node_Valid (NR.Sem_Def) then
                        if Get_Node (NR.Sem_Def).Sem_Tag_Slot >= 0 then
                           return True;
                        end if;
                        declare
                           D : constant Node_Id := Resolve_Decl_From_Def (NR.Sem_Def);
                        begin
                           if Is_Callable_Any_Decl (D)
                             and then Get_Node (D).Sem_Tag_Slot >= 0
                           then
                              return True;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;

         return False;
      end;
   end Is_Call_On_Dispatching_Operation;

end Asis.Statements;
