-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 12 generics: generic template contract checking, formal
-- parameter matching (including formal derived/modular/decimal/access types
-- and Ada 95 formal packages), and ASIS-conformant deep AST instantiation.

with Ada.Containers.Vectors;
with Asis; use Asis;
with A95_Parser;
with A95_Univ; use A95_Univ;
with A95_Sem.Decls;
with A95_Sem.Exprs; use A95_Sem.Exprs;
with A95_Sem.Scopes; use A95_Sem.Scopes;
with A95_Sem.Types; use A95_Sem.Types;

package body A95_Sem.Generics is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Unwind_Generic_Renaming (Decl : Node_Id) return Node_Id is
      Cur : Node_Id := Decl;
   begin
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         if Get_Node (Cur).Decl_Kind in
           A_Generic_Package_Renaming_Declaration |
           A_Generic_Procedure_Renaming_Declaration |
           A_Generic_Function_Renaming_Declaration
           and then Node_Valid (Get_Node (Cur).Sem_Decl)
           and then Get_Node (Cur).Sem_Decl /= Cur
         then
            Cur := Get_Node (Cur).Sem_Decl;
         else
            exit;
         end if;
      end loop;
      return Cur;
   end Unwind_Generic_Renaming;

   function Unwind_Package_Renaming (Decl : Node_Id) return Node_Id is
      Cur : Node_Id := Decl;
   begin
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         if Get_Node (Cur).Decl_Kind = A_Package_Renaming_Declaration then
            declare
               CR  : constant Node_Rec := Get_Node (Cur);
               Nxt : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (CR.C2) and then Node_Valid (Get_Node (CR.C2).Sem_Decl) then
                  Nxt := Get_Node (CR.C2).Sem_Decl;
               elsif Node_Valid (CR.Sem_Decl) then
                  Nxt := CR.Sem_Decl;
               end if;
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         elsif Get_Node (Cur).Decl_Kind = A_Package_Declaration
           and then Get_Node (Cur).Is_Part_Of_Instance
           and then Node_Valid (Get_Node (Cur).Parent)
           and then Get_Node (Get_Node (Cur).Parent).Decl_Kind = A_Package_Instantiation
         then
            return Get_Node (Cur).Parent;
         else
            exit;
         end if;
      end loop;
      return Cur;
   end Unwind_Package_Renaming;

   -- RM 12.3(19): True if Gen_Spec is currently being instantiated or we are
   -- inside Gen_Spec's own generic declaration, body, or active instantiation.
   function Is_Enclosing_Generic
     (S        : Sem_Context;
      Gen_Spec : Node_Id) return Boolean
   is
      function Matches_Gen (Candidate : Node_Id) return Boolean is
         Cur : Node_Id := Candidate;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            if Cur = Gen_Spec then
               return True;
            end if;
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Is_Part_Of_Instance
                 and then Node_Valid (CR.Sem_Inst_From)
                 and then CR.Sem_Inst_From /= Cur
               then
                  Cur := CR.Sem_Inst_From;
               else
                  exit;
               end if;
            end;
         end loop;
         return False;
      end Matches_Gen;
   begin
      if not Node_Valid (Gen_Spec) then
         return False;
      end if;

      -- 1. Check active generic instantiation cycle set (walking Sem_Inst_From too)
      declare
         Cur : Node_Id := Gen_Spec;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            if S.Active_Gen_Insts.Contains (Cur) then
               return True;
            end if;
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Is_Part_Of_Instance
                 and then Node_Valid (CR.Sem_Inst_From)
                 and then CR.Sem_Inst_From /= Cur
               then
                  Cur := CR.Sem_Inst_From;
               else
                  exit;
               end if;
            end;
         end loop;
      end;

      -- 2. Check enclosing scopes for Gen_Spec itself, its body, or an active instance of it
      --    (skip SK_Standard / SK_Unit_Env so completing pending instantiations right after a
      --    generic body or generic subunit body pops its declarative region is not a false cycle).
      for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
         if S.Scopes.Element (I).Kind not in SK_Standard | SK_Unit_Env then
            declare
               Own : constant Node_Id := S.Scopes.Element (I).Owner_Node;
            begin
               if Node_Valid (Own) then
                  if Matches_Gen (Own) then
                     return True;
                  end if;
                  declare
                     ORec : constant Node_Rec := Get_Node (Own);
                     Spec : Node_Id := ORec.Sem_Decl;
                  begin
                     if Node_Valid (Spec)
                       and then Get_Node (Spec).Decl_Kind in A_Body_Stub
                       and then Node_Valid (Get_Node (Spec).Sem_Decl)
                     then
                        Spec := Get_Node (Spec).Sem_Decl;
                     end if;
                     if Node_Valid (Spec) and then Matches_Gen (Spec) then
                        return True;
                     end if;
                  end;
               end if;
            end;
         end if;
      end loop;

      return False;
   end Is_Enclosing_Generic;

   function Resolve_Name_Candidates
     (S         : Sem_Context;
      Name_Node : Node_Id) return Node_Vecs.Vector
   is
      Empty : Node_Vecs.Vector;
      Rec   : Node_Rec;
   begin
      if not Node_Valid (Name_Node) then
         return Empty;
      end if;
      Rec := Get_Node (Name_Node);
      if Rec.Elem_Kind /= An_Expression then
         return Empty;
      end if;

      if Rec.Expr_Kind in An_Identifier | An_Operator_Symbol |
                          A_Character_Literal | An_Enumeration_Literal |
                          A_String_Literal
      then
         return Lookup_Direct (S, Rec.Name);
      elsif Rec.Expr_Kind = A_Selected_Component
        and then Node_Valid (Rec.C1)
        and then Node_Valid (Rec.C2)
      then
         declare
            Pref_Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C1);
            Owner      : Node_Id := Nil_Node_Id;
            Raw_Pkg    : Node_Id := Nil_Node_Id;
         begin
            for PC of Pref_Cands loop
               declare
                  PD : constant Node_Id := Decl_Of_Def_Name (PC);
               begin
                  if Node_Valid (PD) then
                     declare
                        PR : constant Node_Rec := Get_Node (PD);
                     begin
                        if PR.Decl_Kind in
                          A_Package_Declaration | A_Package_Body_Declaration |
                          A_Generic_Package_Declaration
                        then
                           Owner   := PD;
                           Raw_Pkg := PD;
                           exit;
                        elsif PR.Decl_Kind in
                          A_Package_Renaming_Declaration | A_Package_Instantiation |
                          A_Formal_Package_Declaration |
                          A_Formal_Package_Declaration_With_Box
                        then
                           Raw_Pkg := PD;
                           if Node_Valid (PR.Sem_Extra) then
                              Owner := PR.Sem_Extra;
                           elsif Node_Valid (PR.Sem_Decl) then
                              Owner := PR.Sem_Decl;
                           else
                              Owner := PD;
                           end if;
                           exit;
                        elsif PR.Decl_Kind in
                          A_Single_Task_Declaration | A_Single_Protected_Declaration
                        then
                           -- RM 12.6(5): single task / protected object prefix for entry actual
                           Owner := PD;
                           exit;
                        elsif PR.Decl_Kind in
                          A_Variable_Declaration | A_Constant_Declaration |
                          A_Parameter_Specification | An_Object_Renaming_Declaration |
                          A_Formal_Object_Declaration | A_Component_Declaration
                        then
                           -- RM 12.6(5): task / protected object (or access to one) prefix
                           declare
                              Obj_T : Node_Id := PR.Sem_Type;
                           begin
                              if Node_Valid (Obj_T) and then Is_Access_To_Object (Obj_T) then
                                 Obj_T := Designated_Type (Obj_T);
                              end if;
                              if Node_Valid (Obj_T)
                                and then (Is_Task_Type (Obj_T) or else Is_Protected_Type (Obj_T))
                              then
                                 Owner := Full_Type_Decl (Obj_T);
                                 exit;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;

            if Node_Valid (Owner) then
               declare
                  Sel_Nm   : constant Name_Id := Get_Node (Rec.C2).Name;
                  Inc_Priv : constant Boolean := Can_See_Private_Part (S, Owner);
                  Found    : Node_Vecs.Vector :=
                    Lookup_Selected (S, Owner, Sel_Nm, Include_Priv => Inc_Priv);
               begin
                  -- Generic child of a generic parent: I_GP.Child looks up Child in GP
                  if Found.Is_Empty and then Node_Valid (Raw_Pkg) then
                     declare
                        Unw : constant Node_Id := Unwind_Package_Renaming (Raw_Pkg);
                     begin
                        if Node_Valid (Unw)
                          and then Get_Node (Unw).Decl_Kind = A_Package_Instantiation
                          and then Node_Valid (Get_Node (Unw).C1)
                        then
                           declare
                              Gen_Tmpl : constant Node_Id :=
                                Unwind_Generic_Renaming
                                  (Get_Node (Get_Node (Unw).C1).Sem_Decl);
                           begin
                              if Node_Valid (Gen_Tmpl) then
                                 Found := Lookup_Selected
                                   (S, Gen_Tmpl, Sel_Nm,
                                    Include_Priv => Can_See_Private_Part (S, Gen_Tmpl));
                              end if;
                           end;
                        end if;
                     end;
                  end if;
                  return Found;
               end;
            end if;
         end;
      end if;
      return Empty;
   end Resolve_Name_Candidates;

   -- Substitute a type Node_Id through Formal_To_Actual map if it refers to an earlier formal type
   function Subst_Type
     (T          : Node_Id;
      Actual_Map : Node_Node_Maps.Map) return Node_Id
   is
      Pos : Node_Node_Maps.Cursor;
   begin
      if not Node_Valid (T) then
         return Nil_Node_Id;
      end if;
      Pos := Actual_Map.Find (T);
      if Node_Node_Maps.Has_Element (Pos) then
         return Node_Node_Maps.Element (Pos);
      end if;
      declare
         TR : constant Node_Rec := Get_Node (T);
      begin
         if TR.Is_Part_Of_Instance and then Node_Valid (TR.Sem_Inst_From) then
            Pos := Actual_Map.Find (TR.Sem_Inst_From);
            if Node_Node_Maps.Has_Element (Pos) then
               return Node_Node_Maps.Element (Pos);
            end if;
         end if;
         if TR.Decl_Kind = A_Subtype_Declaration
           and then TR.Is_Part_Of_Instance
           and then Node_Valid (TR.Sem_Type)
           and then TR.Sem_Type /= T
         then
            return Subst_Type (TR.Sem_Type, Actual_Map);
         end if;
      end;
      return T;
   end Subst_Type;

   -- Normalize parameter mode (A_Default_In_Mode == An_In_Mode)
   function Norm_Param_Mode (M : Mode_Kinds) return Mode_Kinds is
     (if M = A_Default_In_Mode then An_In_Mode else M);

   type Param_Info is record
      P_Type : Node_Id    := Nil_Node_Id;
      Mode   : Mode_Kinds := An_In_Mode;
      Is_Acc : Boolean    := False;
   end record;

   package Param_Info_Vecs is new Ada.Containers.Vectors (Positive, Param_Info);

   function Param_Infos_Of_Slice
     (Params     : List_Slice;
      Actual_Map : Node_Node_Maps.Map;
      Apply_Sub  : Boolean) return Param_Info_Vecs.Vector
   is
      Res : Param_Info_Vecs.Vector;
   begin
      for I in 1 .. List_Length (Params) loop
         declare
            P  : constant Node_Id  := List_Item (Params, I);
            PR : constant Node_Rec := Get_Node (P);
            PT : Node_Id := PR.Sem_Type;
            PI : Param_Info;
         begin
            if Apply_Sub then
               PT := Subst_Type (PT, Actual_Map);
            end if;
            PI := (P_Type => PT,
                   Mode   => Norm_Param_Mode (PR.Mode_Kind),
                   Is_Acc => (PR.Trait_Kind = An_Access_Definition_Trait));
            for J in 1 .. List_Length (PR.L1) loop
               Res.Append (PI);
            end loop;
         end;
      end loop;
      return Res;
   end Param_Infos_Of_Slice;

   -- Shared helpers for generic formal collection, actual-map merging, and
   -- positional/named association matching (used by both formal packages and instantiations).
   type Node_Id_Array is array (Positive range <>) of Node_Id;
   type Boolean_Array is array (Positive range <>) of Boolean;

   procedure Collect_Formal_Params
     (Formals      : List_Slice;
      Formal_Names : out Node_Vecs.Vector;
      Formal_Decls : out Node_Vecs.Vector)
   is
   begin
      Formal_Names.Clear;
      Formal_Decls.Clear;
      for I in 1 .. List_Length (Formals) loop
         declare
            F : constant Node_Id := List_Item (Formals, I);
         begin
            if Node_Valid (F) and then Get_Node (F).Elem_Kind = A_Declaration then
               declare
                  FR : constant Node_Rec := Get_Node (F);
               begin
                  for J in 1 .. List_Length (FR.L1) loop
                     Formal_Names.Append (List_Item (FR.L1, J));
                     Formal_Decls.Append (F);
                  end loop;
               end;
            end if;
         end;
      end loop;
   end Collect_Formal_Params;

   procedure Merge_Actual_Map
     (Dst : in out Node_Node_Maps.Map;
      Src : Node_Node_Maps.Map)
   is
      Cur : Node_Node_Maps.Cursor := Src.First;
   begin
      while Node_Node_Maps.Has_Element (Cur) loop
         Dst.Include (Node_Node_Maps.Key (Cur), Node_Node_Maps.Element (Cur));
         Node_Node_Maps.Next (Cur);
      end loop;
   end Merge_Actual_Map;

   procedure Match_Generic_Associations
     (S             : in out Sem_Context;
      Assoc_List    : List_Slice;
      Formal_Names  : Node_Vecs.Vector;
      Formal_Decls  : Node_Vecs.Vector;
      Matched       : in out Node_Id_Array;
      Has_Actual    : in out Boolean_Array;
      In_Formal_Pkg : Boolean)
   is
      Num_Formals : constant Natural := Natural (Formal_Names.Length);
      Pos_Idx     : Natural := 0;
      Seen_Named  : Boolean := False;
      Ctx_Suffix  : constant String :=
        (if In_Formal_Pkg then " in formal package (RM 12.7)" else " (RM 12.3)");
   begin
      for I in 1 .. List_Length (Assoc_List) loop
         declare
            AN : constant Node_Id  := List_Item (Assoc_List, I);
            AR : constant Node_Rec := Get_Node (AN);
         begin
            if not Node_Valid (AR.C1) then
               if Seen_Named then
                  Sem_Error
                    (S, AN,
                     "positional generic actual cannot follow named actual (RM 12.3(9))");
               else
                  Pos_Idx := Pos_Idx + 1;
                  if Pos_Idx > Num_Formals then
                     Sem_Error (S, AN, "too many generic actual parameters" & Ctx_Suffix);
                  else
                     Matched (Pos_Idx)    := AR.C2;
                     Has_Actual (Pos_Idx) := True;
                  end if;
               end if;
            else
               Seen_Named := True;
               declare
                  Sel_Nm : constant Name_Id := Simple_Name (AR.C1);
                  Found  : Boolean := False;
               begin
                  for K in 1 .. Num_Formals loop
                     if Same_Name (Simple_Name (Formal_Names (K)), Sel_Nm) then
                        if Has_Actual (K) then
                           Sem_Error
                             (S, AN,
                              "duplicate actual for generic formal '"
                              & Name_Text (Sel_Nm) & "'"
                              & (if In_Formal_Pkg then " (RM 12.7)" else " (RM 12.3)"));
                        else
                           Matched (K)    := AR.C2;
                           Has_Actual (K) := True;
                           declare
                              FPR : Node_Rec := Get_Node (AR.C1);
                           begin
                              FPR.Sem_Def  := Formal_Names (K);
                              FPR.Sem_Decl := Formal_Decls (K);
                              Set_Node (AR.C1, FPR);
                           end;
                        end if;
                        Found := True;
                        exit;
                     end if;
                  end loop;
                  if not Found then
                     Sem_Error
                       (S, AR.C1,
                        "unknown generic formal parameter '"
                        & Name_Text (Sel_Nm) & "'" & Ctx_Suffix);
                  end if;
               end;
            end if;
         end;
      end loop;
   end Match_Generic_Associations;

   -- Replay with/use/use-type context clauses from a template compilation unit
   -- (and its spec/parent units) into the current SK_Unit_Env scope (RM 12.3(11)).
   procedure Replay_Unit_Context_Clauses
     (S : in out Sem_Context;
      U : Unit_Id)
   is
      Chain : Unit_Vecs.Vector;
      Cur   : Unit_Id := U;

      function Unit_In_Chain (Target : Unit_Id) return Boolean is
      begin
         for Item of Chain loop
            if Item = Target then
               return True;
            end if;
         end loop;
         return False;
      end Unit_In_Chain;

      procedure Replay_Clauses (Clauses : List_Slice) is
      begin
         for I in 1 .. List_Length (Clauses) loop
            declare
               Cl : constant Node_Id := List_Item (Clauses, I);
            begin
               if Node_Valid (Cl) and then Get_Node (Cl).Elem_Kind = A_Clause then
                  declare
                     CRec : constant Node_Rec := Get_Node (Cl);
                  begin
                     case CRec.Clause_Kind is
                        when A_With_Clause =>
                           for J in 1 .. List_Length (CRec.L1) loop
                              declare
                                 WN        : constant Node_Id := List_Item (CRec.L1, J);
                                 W_Full    : constant String  := A95_Parser.Dotted_Name_Of (WN);
                                 Prev_Decl : Node_Id := Nil_Node_Id;
                                 Start_Idx : constant Positive := W_Full'First;
                                 Pos       : Positive := W_Full'First;
                                 Is_First  : Boolean := True;
                              begin
                                 if W_Full'Length > 0 and then To_Lower (W_Full) /= "standard" then
                                    while Pos <= W_Full'Last + 1 loop
                                       if Pos = W_Full'Last + 1 or else W_Full (Pos) = '.' then
                                          declare
                                             Anc_Str  : constant String :=
                                               W_Full (Start_Idx .. Pos - 1);
                                             Anc_U    : constant Unit_Id :=
                                               Ensure_Library_Unit (S, Anc_Str, Want_Body => False);
                                             Anc_Decl : Node_Id := Nil_Node_Id;
                                          begin
                                             exit when not Unit_Valid (Anc_U);
                                             Anc_Decl := Get_Unit (Anc_U).Unit_Decl;
                                             if Node_Valid (Anc_Decl)
                                               and then Node_Valid (First_Def_Name (Anc_Decl))
                                             then
                                                if Is_First then
                                                   Enter_Decl
                                                     (S,
                                                      First_Def_Name (Anc_Decl),
                                                      Allow_Over => True,
                                                      Check_Homo => False);
                                                elsif Node_Valid (Prev_Decl) then
                                                   Add_Owner_Sym
                                                     (S,
                                                      Prev_Decl,
                                                      First_Def_Name (Anc_Decl),
                                                      Is_Private => Get_Unit (Anc_U).Is_Private_Unit);
                                                end if;
                                             end if;
                                             Prev_Decl := Anc_Decl;
                                             Is_First  := False;
                                          end;
                                       end if;
                                       Pos := Pos + 1;
                                    end loop;
                                 end if;
                              end;
                           end loop;

                        when A_Use_Package_Clause =>
                           for J in 1 .. List_Length (CRec.L1) loop
                              declare
                                 UN    : constant Node_Id := List_Item (CRec.L1, J);
                                 Cands : constant Node_Vecs.Vector :=
                                   Resolve_Name_Candidates (S, UN);
                              begin
                                 for C of Cands loop
                                    declare
                                       Pkg : constant Node_Id := Decl_Of_Def_Name (C);
                                    begin
                                       if Node_Valid (Pkg)
                                         and then Get_Node (Pkg).Decl_Kind in
                                           A_Package_Declaration
                                           | A_Package_Renaming_Declaration
                                           | A_Package_Instantiation
                                           | A_Formal_Package_Declaration
                                           | A_Formal_Package_Declaration_With_Box
                                       then
                                          Add_Use_Package (S, Pkg);
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end loop;

                        when A_Use_Type_Clause =>
                           for J in 1 .. List_Length (CRec.L1) loop
                              declare
                                 TN    : constant Node_Id := List_Item (CRec.L1, J);
                                 Cands : constant Node_Vecs.Vector :=
                                   Resolve_Name_Candidates (S, TN);
                              begin
                                 for C of Cands loop
                                    declare
                                       T : constant Node_Id := Decl_Of_Def_Name (C);
                                    begin
                                       if Node_Valid (T)
                                         and then Get_Node (T).Decl_Kind in
                                           A_Type_Declaration | A_Subtype_Declaration
                                       then
                                          Add_Use_Type (S, T);
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end loop;

                        when others =>
                           null;
                     end case;
                  end;
               end if;
            end;
         end loop;
      end Replay_Clauses;
   begin
      if not Unit_Valid (U) or else U = S.Std.Std_Unit then
         return;
      end if;

      -- Collect U and its enclosing parent/spec units outermost-last
      for Step in 1 .. 32 loop
         exit when not Unit_Valid (Cur) or else Cur = S.Std.Std_Unit or else Unit_In_Chain (Cur);
         Chain.Append (Cur);
         declare
            CR : constant Unit_Rec := Get_Unit (Cur);
         begin
            if Unit_Valid (CR.Parent_Unit) and then CR.Parent_Unit /= Cur then
               Cur := CR.Parent_Unit;
            else
               exit;
            end if;
         end;
      end loop;

      for Idx in reverse Chain.First_Index .. Chain.Last_Index loop
         declare
            CU     : constant Unit_Id  := Chain.Element (Idx);
            CR     : constant Unit_Rec := Get_Unit (CU);
            Spec_U : constant Unit_Id  := CR.Corresp_Decl;
         begin
            if Unit_Valid (Spec_U) and then Spec_U /= CU then
               Replay_Clauses (Get_Unit (Spec_U).Context_Clauses);
            end if;
            Replay_Clauses (CR.Context_Clauses);
         end;
      end loop;
   end Replay_Unit_Context_Clauses;

   -- Replay context clauses of a template node's unit (and original template units
   -- along Sem_Inst_From when instantiating a nested generic from an outer instance).
   procedure Replay_Template_Units (S : in out Sem_Context; N : Node_Id) is
      Cur : Node_Id := N;
   begin
      for Step in 1 .. 32 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if Unit_Valid (CR.Unit) then
               Replay_Unit_Context_Clauses (S, CR.Unit);
            end if;
            if CR.Is_Part_Of_Instance
              and then Node_Valid (CR.Sem_Inst_From)
              and then CR.Sem_Inst_From /= Cur
            then
               Cur := CR.Sem_Inst_From;
            else
               exit;
            end if;
         end;
      end loop;
   end Replay_Template_Units;

   -- Open template's context clauses, library-unit parent chain, enclosing packages,
   -- and (if a nested generic or child of a generic parent like I_GP.Child / I2.G3)
   -- the full parent-instance chain's specs and bodies.
   procedure Open_Template_Ancestors
     (S               : in out Sem_Context;
      Gen_Spec        : Node_Id;
      Inst_Parent_Pkg : Node_Id;
      Gen_Body        : Node_Id := Nil_Node_Id;
      Include_Body    : Boolean := False)
   is
      Inst_Chain   : Node_Vecs.Vector;
      Inst_Visited : Node_Sets.Set;
      Skip_Owners  : Node_Sets.Set;
      Unit_Ancs    : Node_Vecs.Vector;
      Enc_Chain    : Node_Vecs.Vector;
      Gen_U        : constant Unit_Id := Get_Node (Gen_Spec).Unit;

      procedure Collect_Enc_Packages (Start_Node : Node_Id) is
         Par : Node_Id := (if Node_Valid (Start_Node) then Get_Node (Start_Node).Parent else Nil_Node_Id);
         Local_Chain : Node_Vecs.Vector;
      begin
         while Node_Valid (Par) loop
            declare
               PR : constant Node_Rec := Get_Node (Par);
            begin
               if PR.Elem_Kind = A_Declaration
                 and then PR.Decl_Kind in
                   A_Package_Declaration | A_Package_Body_Declaration |
                   A_Generic_Package_Declaration
               then
                  Local_Chain.Append (Par);
               end if;
               Par := PR.Parent;
            end;
         end loop;
         for I in reverse Local_Chain.First_Index .. Local_Chain.Last_Index loop
            declare
               ED  : constant Node_Id := Local_Chain.Element (I);
               Dup : Boolean := False;
            begin
               for Existing of Enc_Chain loop
                  if Existing = ED then
                     Dup := True;
                     exit;
                  end if;
               end loop;
               if not Dup then
                  Enc_Chain.Append (ED);
               end if;
            end;
         end loop;
      end Collect_Enc_Packages;
   begin
      -- 0. Replay template unit context clauses (with / use / use type)
      Replay_Template_Units (S, Gen_Spec);
      if Include_Body and then Node_Valid (Gen_Body) then
         Replay_Template_Units (S, Gen_Body);
      end if;

      -- Collect the entire enclosing parent-instance chain (I3 -> I2 -> I1)
      declare
         Cur_Inst : Node_Id := Inst_Parent_Pkg;
      begin
         for Step in 1 .. 64 loop
            exit when not Node_Valid (Cur_Inst) or else Inst_Visited.Contains (Cur_Inst);
            Inst_Visited.Include (Cur_Inst);
            Inst_Chain.Append (Cur_Inst);

            declare
               IR : constant Node_Rec := Get_Node (Cur_Inst);
            begin
               Skip_Owners.Include (Cur_Inst);
               if Node_Valid (IR.Sem_Decl) then
                  Skip_Owners.Include (IR.Sem_Decl);
               end if;
               if Node_Valid (IR.Sem_Body) then
                  Skip_Owners.Include (IR.Sem_Body);
               end if;
               if IR.Decl_Kind = A_Package_Instantiation and then Node_Valid (IR.C1) then
                  declare
                     Tmpl : constant Node_Id :=
                       Unwind_Generic_Renaming (Get_Node (IR.C1).Sem_Decl);
                  begin
                     if Node_Valid (Tmpl) then
                        Skip_Owners.Include (Tmpl);
                        if Node_Valid (Get_Node (Tmpl).Sem_Body) then
                           Skip_Owners.Include (Get_Node (Tmpl).Sem_Body);
                        end if;
                     end if;
                  end;
               end if;
            end;

            if Has_Sem (Cur_Inst) then
               Cur_Inst := Get_Sem (S, Cur_Inst).Inst_Parent_Pkg;
            else
               exit;
            end if;
         end loop;
      end;

      -- 1. Library child unit parent chain (e.g. System.Address_To_Access_Conversions, P.Child)
      if Unit_Valid (Gen_U) then
         declare
            Cur_U : Unit_Id := Get_Unit (Gen_U).Parent_Unit;
         begin
            for Step in 1 .. 64 loop
               exit when not Unit_Valid (Cur_U);
               declare
                  AD : constant Node_Id := Get_Unit (Cur_U).Unit_Decl;
               begin
                  if Node_Valid (AD) then
                     Unit_Ancs.Append (AD);
                  end if;
               end;
               exit when Get_Unit (Cur_U).Parent_Unit = Cur_U;
               Cur_U := Get_Unit (Cur_U).Parent_Unit;
            end loop;
         end;
         for I in reverse 1 .. Natural (Unit_Ancs.Length) loop
            declare
               AD : constant Node_Id := Unit_Ancs.Element (I);
            begin
               if not Skip_Owners.Contains (AD) then
                  Open_Owner_Symbols (S, AD, Include_Priv => True);
               end if;
            end;
         end loop;
      end if;

      -- 2. Syntactically enclosing packages (e.g. Ada.Text_IO.Integer_IO, package bodies)
      Collect_Enc_Packages (Gen_Spec);
      if Include_Body and then Node_Valid (Gen_Body) then
         Collect_Enc_Packages (Gen_Body);
      end if;
      for ED of Enc_Chain loop
         if not Skip_Owners.Contains (ED) then
            Open_Owner_Symbols (S, ED, Include_Priv => True);
         end if;
      end loop;

      -- 3. Parent generic instance chain (outermost -> innermost: I1, I2, ...)
      declare
         Spec_In_Body : constant Boolean :=
           Node_Valid (Get_Node (Gen_Spec).Parent)
           and then Get_Node (Get_Node (Gen_Spec).Parent).Decl_Kind = A_Package_Body_Declaration;
      begin
         for I in reverse Inst_Chain.First_Index .. Inst_Chain.Last_Index loop
            declare
               PI : constant Node_Id  := Inst_Chain.Element (I);
               PR : constant Node_Rec := Get_Node (PI);
            begin
               if PR.Decl_Kind in
                 A_Formal_Package_Declaration | A_Formal_Package_Declaration_With_Box
                 and then Node_Valid (PR.Sem_Extra)
               then
                  Open_Owner_Symbols (S, PR.Sem_Extra, Include_Priv => True);
               elsif Node_Valid (PR.Sem_Decl) then
                  Open_Owner_Symbols (S, PR.Sem_Decl, Include_Priv => True);
               else
                  Open_Owner_Symbols (S, PI, Include_Priv => True);
               end if;
               if Has_Sem (PI) then
                  for FDef of Get_Sem (S, PI).Formal_Alias_Defs loop
                     declare
                        AD : constant Node_Id := Decl_Of_Def_Name (FDef);
                     begin
                        if Node_Valid (AD) then
                           declare
                              AR      : constant Node_Rec := Get_Node (AD);
                              Allow_O : constant Boolean :=
                                AR.Decl_Kind in
                                  A_Procedure_Renaming_Declaration
                                  | A_Function_Renaming_Declaration
                                  | A_Function_Declaration
                                  | A_Procedure_Declaration;
                           begin
                              Enter_Decl (S, FDef, Allow_Over => Allow_O, Check_Homo => False);
                           end;
                        end if;
                     end;
                  end loop;
               end if;
               if (Include_Body or else Spec_In_Body) and then Node_Valid (PR.Sem_Body) then
                  Open_Owner_Symbols (S, PR.Sem_Body, Include_Priv => True);
               end if;
            end;
         end loop;
      end;
   end Open_Template_Ancestors;

   -- RM 8.4(5), 12.7: Re-apply use and use type clauses from a generic template's
   -- formal part (Gen_Spec.L5) inside an instantiation scope, resolving names against
   -- the instance's formal aliases (e.g. `use Formal_Pkg;`).
   procedure Replay_Formal_Use_Clauses
     (S        : in out Sem_Context;
      Gen_Spec : Node_Id)
   is
      L5 : List_Slice;
   begin
      if not Node_Valid (Gen_Spec) then
         return;
      end if;
      L5 := Get_Node (Gen_Spec).L5;
      for I in 1 .. List_Length (L5) loop
         declare
            It : constant Node_Id := List_Item (L5, I);
         begin
            if Node_Valid (It) and then Get_Node (It).Elem_Kind = A_Clause then
               declare
                  CR : constant Node_Rec := Get_Node (It);
               begin
                  if CR.Clause_Kind = A_Use_Package_Clause then
                     for J in 1 .. List_Length (CR.L1) loop
                        declare
                           Nm    : constant Node_Id := List_Item (CR.L1, J);
                           Cands : Node_Vecs.Vector;
                           Pkg   : Node_Id := Nil_Node_Id;
                        begin
                           if Node_Valid (Nm) then
                              Cands := Resolve_Name_Candidates (S, Nm);
                              for C of Cands loop
                                 declare
                                    CD : constant Node_Id :=
                                      Resolve_Owner (S, Decl_Of_Def_Name (C));
                                 begin
                                    if Node_Valid (CD)
                                      and then Get_Node (CD).Decl_Kind in
                                        A_Package_Declaration | A_Package_Instantiation
                                        | A_Formal_Package_Declaration
                                        | A_Formal_Package_Declaration_With_Box
                                        | A_Package_Renaming_Declaration
                                    then
                                       Pkg := CD;
                                       exit;
                                    end if;
                                 end;
                              end loop;
                              if not Node_Valid (Pkg) then
                                 Pkg := Get_Node (Nm).Sem_Decl;
                              end if;
                              if Node_Valid (Pkg) then
                                 Add_Use_Package (S, Pkg);
                              end if;
                           end if;
                        end;
                     end loop;
                  elsif CR.Clause_Kind = A_Use_Type_Clause then
                     for J in 1 .. List_Length (CR.L1) loop
                        declare
                           Mark  : constant Node_Id := List_Item (CR.L1, J);
                           Cands : Node_Vecs.Vector;
                           TD    : Node_Id := Nil_Node_Id;
                        begin
                           if Node_Valid (Mark) then
                              Cands := Resolve_Name_Candidates (S, Mark);
                              for C of Cands loop
                                 declare
                                    CD : constant Node_Id := Decl_Of_Def_Name (C);
                                 begin
                                    if Node_Valid (CD)
                                      and then Get_Node (CD).Decl_Kind in
                                        An_Ordinary_Type_Declaration | A_Subtype_Declaration
                                        | A_Private_Type_Declaration
                                        | A_Private_Extension_Declaration
                                        | A_Formal_Type_Declaration
                                    then
                                       TD := CD;
                                       exit;
                                    end if;
                                 end;
                              end loop;
                              if not Node_Valid (TD) then
                                 TD := Get_Node (Mark).Sem_Type;
                                 if not Node_Valid (TD) then
                                    TD := Get_Node (Mark).Sem_Decl;
                                 end if;
                              end if;
                              if Node_Valid (TD) then
                                 Add_Use_Type (S, TD);
                              end if;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Replay_Formal_Use_Clauses;

   -- Enter Act_D's primitive operations (and enum literals) into the instantiation scope
   -- for a formal derived type (RM 12.5.1(21)).
   procedure Enter_Actual_Derived_Primitives
     (S          : in out Sem_Context;
      Act_D      : Node_Id;
      Formal_D   : Node_Id := Nil_Node_Id;
      Actual_Map : Node_Node_Maps.Map := Node_Node_Maps.Empty_Map)
   is
      Spec_Act  : constant Node_Id := Specific_Type_Of (Act_D);
      Base_Act  : constant Node_Id := Base_Type_Decl (Spec_Act);
      Full_Act  : constant Node_Id := Full_Type_Decl (Spec_Act);
      Param_Act : constant Node_Id :=
        (if Is_Class_Wide (Act_D) then Spec_Act else Act_D);

      procedure Enter_Prims_Of (T : Node_Id) is
      begin
         if not Node_Valid (T) or else not Has_Sem (T) then
            return;
         end if;
         for Op of Get_Sem (S, T).Primitives loop
            if Node_Valid (Op) and then Node_Valid (First_Def_Name (Op)) then
               Enter_Decl (S, First_Def_Name (Op), Allow_Over => True, Check_Homo => False);
            end if;
         end loop;
      end Enter_Prims_Of;

      function Op_Uses_Type (Op : Node_Id) return Boolean is
         ORec : constant Node_Rec := Get_Node (Op);
         function Match (T : Node_Id) return Boolean is
         begin
            if not Node_Valid (T) or else Is_Class_Wide (T) then
               return False;
            end if;
            return Base_Type_Decl (T) = Base_Act
              or else Full_Type_Decl (T) = Full_Act;
         end Match;
      begin
         if ORec.Decl_Kind in A_Function_Declaration | A_Function_Renaming_Declaration then
            if Match (ORec.Sem_Type) then
               return True;
            end if;
         end if;
         for J in 1 .. List_Length (ORec.L2) loop
            declare
               P : constant Node_Id := List_Item (ORec.L2, J);
            begin
               if Node_Valid (P) and then Match (Get_Node (P).Sem_Type) then
                  return True;
               end if;
            end;
         end loop;
         return False;
      end Op_Uses_Type;

      procedure Enter_Pkg_Prims (Pkg : Node_Id) is
         Pos : Owner_Sym_Maps.Cursor;
      begin
         if not Node_Valid (Pkg) or else Pkg = S.Std.Std_Pkg then
            return;
         end if;
         Pos := S.Vis_Syms.Find (Pkg);
         if Owner_Sym_Maps.Has_Element (Pos) then
            declare
               M   : constant Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (Pos);
               Cur : Name_Nodes_Maps.Cursor := M.First;
            begin
               while Name_Nodes_Maps.Has_Element (Cur) loop
                  for Def of Name_Nodes_Maps.Element (Cur) loop
                     declare
                        Op : constant Node_Id := Decl_Of_Def_Name (Def);
                     begin
                        if Node_Valid (Op)
                          and then Get_Node (Op).Decl_Kind in
                            A_Procedure_Declaration | A_Function_Declaration |
                            A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
                          and then Op_Uses_Type (Op)
                        then
                           Enter_Decl (S, Def, Allow_Over => True, Check_Homo => False);
                        end if;
                     end;
                  end loop;
                  Name_Nodes_Maps.Next (Cur);
               end loop;
            end;
         end if;
      end Enter_Pkg_Prims;

      procedure Expose_Enum_Literals is
      begin
         if Node_Valid (Full_Act) and then Node_Valid (Get_Node (Full_Act).C2)
           and then Is_Enumeration (Full_Act)
         then
            declare
               DR   : constant Node_Rec := Get_Node (Get_Node (Full_Act).C2);
               Lits : constant List_Slice :=
                 (if DR.Def_Kind = A_Type_Definition
                    and then DR.Type_Kind = An_Enumeration_Type_Definition
                  then DR.L1
                  elsif DR.Def_Kind = A_Type_Definition
                    and then DR.Type_Kind = A_Derived_Type_Definition
                  then DR.L3
                  else Empty_Slice);
            begin
               for I in 1 .. List_Length (Lits) loop
                  declare
                     LS : constant Node_Id := List_Item (Lits, I);
                     LD : constant Node_Id := First_Def_Name (LS);
                  begin
                     if Node_Valid (LD) then
                        Enter_Decl (S, LD, Allow_Over => True, Check_Homo => False);
                     end if;
                  end;
               end loop;
            end;
         end if;
      end Expose_Enum_Literals;
   begin
      if not Node_Valid (Act_D) then
         return;
      end if;

      -- RM 12.5.1(21): For a formal derived type, primitive operations visible
      -- in the instance are those inherited from the ancestor (keeping ancestor's
      -- parameter names and default expressions). For an untagged formal derived
      -- type, the body executed is that of the ancestor; for a tagged formal
      -- derived type, the body executed is that of the actual type (dispatching
      -- when the actual is class-wide).
      if Node_Valid (Formal_D) and then Node_Valid (Get_Node (Formal_D).C2) then
         declare
            FDR           : constant Node_Rec := Get_Node (Formal_D);
            FDef          : constant Node_Rec := Get_Node (FDR.C2);
            Anc_T         : constant Node_Id  := FDef.Sem_Type;
            Is_Tag_Formal : constant Boolean  :=
              Is_Tagged (Formal_D)
              or else (Node_Valid (Anc_T) and then Is_Tagged (Anc_T));
            Form_Ops      : Node_Vecs.Vector;
            Act_Prims     : Node_Vecs.Vector;

            function Subst_Formal_Param_T (T : Node_Id) return Node_Id is
            begin
               if not Node_Valid (T) then
                  return Nil_Node_Id;
               end if;
               if not Is_Class_Wide (T)
                 and then (Base_Type_Decl (T) = Formal_D
                           or else Full_Type_Decl (T) = Formal_D)
               then
                  return Param_Act;
               elsif not Actual_Map.Is_Empty then
                  return Subst_Type (T, Actual_Map);
               else
                  return T;
               end if;
            end Subst_Formal_Param_T;

            function Find_Matching_Act_Op (Form_Op : Node_Id) return Node_Id is
               FR   : constant Node_Rec := Get_Node (Form_Op);
               FNm  : constant Name_Id  := Simple_Name (First_Def_Name (Form_Op));
               Slot : constant Integer  := FR.Sem_Tag_Slot;
               F_Fn : constant Boolean  :=
                 FR.Decl_Kind in A_Function_Declaration | A_Function_Renaming_Declaration;
            begin
               if Slot >= 0 and then Slot + 1 <= Natural (Act_Prims.Length) then
                  declare
                     Cand : constant Node_Id := Act_Prims.Element (Slot + 1);
                  begin
                     if Node_Valid (Cand)
                       and then Same_Name (Simple_Name (First_Def_Name (Cand)), FNm)
                     then
                        return Cand;
                     end if;
                  end;
               end if;
               for Cand of Act_Prims loop
                  if Node_Valid (Cand)
                    and then Same_Name (Simple_Name (First_Def_Name (Cand)), FNm)
                  then
                     declare
                        CR   : constant Node_Rec := Get_Node (Cand);
                        C_Fn : constant Boolean  :=
                          CR.Decl_Kind in A_Function_Declaration | A_Function_Renaming_Declaration;
                     begin
                        if C_Fn = F_Fn
                          and then List_Length (CR.L2) = List_Length (FR.L2)
                        then
                           return Cand;
                        end if;
                     end;
                  end if;
               end loop;
               if Node_Valid (FR.Sem_Extra) then
                  return FR.Sem_Extra;
               end if;
               return FR.Sem_Decl;
            end Find_Matching_Act_Op;
         begin
            for I in 1 .. List_Length (FDef.L4) loop
               declare
                  Op : constant Node_Id := List_Item (FDef.L4, I);
               begin
                  if Node_Valid (Op) then
                     Form_Ops.Append (Op);
                  end if;
               end;
            end loop;
            if Form_Ops.Is_Empty and then Has_Sem (Formal_D) then
               for Op of Get_Sem (S, Formal_D).Primitives loop
                  if Node_Valid (Op) then
                     Form_Ops.Append (Op);
                  end if;
               end loop;
            end if;

            if Is_Tag_Formal then
               if Node_Valid (Full_Act) and then Has_Sem (Full_Act)
                 and then not Get_Sem (S, Full_Act).Primitives.Is_Empty
               then
                  Act_Prims := Get_Sem (S, Full_Act).Primitives;
               elsif Node_Valid (Base_Act) and then Has_Sem (Base_Act) then
                  Act_Prims := Get_Sem (S, Base_Act).Primitives;
               end if;
            end if;

            if not Form_Ops.Is_Empty then
               for Form_Op of Form_Ops loop
                  declare
                     FR        : constant Node_Rec := Get_Node (Form_Op);
                     Orig_Def  : constant Node_Id  := First_Def_Name (Form_Op);
                     Is_Fn     : constant Boolean  :=
                       FR.Decl_Kind in A_Function_Declaration | A_Function_Renaming_Declaration;
                     Target_Op : constant Node_Id  :=
                       (if Is_Tag_Formal then Find_Matching_Act_Op (Form_Op)
                        elsif Node_Valid (FR.Sem_Extra) then FR.Sem_Extra
                        else FR.Sem_Decl);
                     Al_Op     : constant Node_Id  := New_Node (FR.Unit, A_Declaration, FR.Span);
                     Al_Def    : constant Node_Id  := New_Node (FR.Unit, A_Defining_Name, FR.Span);
                     AR        : Node_Rec := Get_Node (Al_Op);
                     ADR       : Node_Rec := Get_Node (Al_Def);
                     New_Ps    : Node_Vecs.Vector;
                  begin
                     if Node_Valid (Orig_Def) and then Node_Valid (Target_Op) then
                        ADR.Def_Name_Kind       := Get_Node (Orig_Def).Def_Name_Kind;
                        ADR.Name                := Get_Node (Orig_Def).Name;
                        ADR.Op_Kind             := Get_Node (Orig_Def).Op_Kind;
                        ADR.Parent              := Al_Op;
                        ADR.Sem_Decl            := Al_Op;
                        ADR.Sem_Extra           := Target_Op;
                        ADR.Sem_Tag_Slot        :=
                          (if Is_Tag_Formal then Get_Node (Target_Op).Sem_Tag_Slot else -1);
                        ADR.Is_Part_Of_Implicit := True;
                        ADR.Is_Part_Of_Instance := True;
                        ADR.Is_Implicit_Neq     := FR.Is_Implicit_Neq;

                        AR.Decl_Kind            :=
                          (if Is_Fn then A_Function_Renaming_Declaration
                           else A_Procedure_Renaming_Declaration);
                        AR.Parent               := FR.Parent;
                        AR.L1                   := Make_List_1 (Al_Def, Parent => Al_Op);
                        AR.Sem_Decl             := Target_Op;
                        AR.Sem_Extra            := Target_Op;
                        AR.Sem_Tag_Slot         := ADR.Sem_Tag_Slot;
                        AR.Is_Part_Of_Implicit  := True;
                        AR.Is_Part_Of_Instance  := True;
                        AR.Is_Implicit_Neq      := FR.Is_Implicit_Neq;

                        for J in 1 .. List_Length (FR.L2) loop
                           declare
                              OP      : constant Node_Id  := List_Item (FR.L2, J);
                              OPR     : constant Node_Rec := Get_Node (OP);
                              NP      : constant Node_Id  := New_Node (FR.Unit, A_Declaration, FR.Span);
                              NPR     : Node_Rec := Get_Node (NP);
                              P_Names : Node_Vecs.Vector;
                              Is_Acc  : constant Boolean :=
                                OPR.Trait_Kind = An_Access_Definition_Trait;
                              PT      : Node_Id := OPR.Sem_Type;
                           begin
                              if Is_Acc and then Node_Valid (PT) and then Is_Access_To_Object (PT) then
                                 declare
                                    Desig : constant Node_Id :=
                                      Subst_Formal_Param_T (Designated_Type (PT));
                                 begin
                                    if Node_Valid (Desig) then
                                       declare
                                          Anon_T : constant Node_Id :=
                                            New_Node (FR.Unit, A_Declaration, FR.Span);
                                          ATR    : Node_Rec := Get_Node (Anon_T);
                                          ATD    : constant Node_Id :=
                                            New_Node (FR.Unit, A_Definition, FR.Span);
                                          ATDR   : Node_Rec := Get_Node (ATD);
                                          SI     : constant Node_Id :=
                                            New_Node (FR.Unit, A_Definition, FR.Span);
                                          SIR    : Node_Rec := Get_Node (SI);
                                       begin
                                          SIR.Def_Kind             := A_Subtype_Indication;
                                          SIR.Sem_Type             := Desig;
                                          SIR.Parent               := ATD;
                                          SIR.Is_Part_Of_Implicit  := True;
                                          Set_Node (SI, SIR);

                                          ATDR.Def_Kind            := A_Type_Definition;
                                          ATDR.Type_Kind           := An_Access_Type_Definition;
                                          ATDR.Access_Type_Kind    := An_Access_To_Variable;
                                          ATDR.C1                  := SI;
                                          ATDR.Parent              := Anon_T;
                                          ATDR.Sem_Type            := Desig;
                                          ATDR.Is_Part_Of_Implicit := True;
                                          Set_Node (ATD, ATDR);

                                          ATR.Decl_Kind            := An_Ordinary_Type_Declaration;
                                          ATR.Parent               := NP;
                                          ATR.C2                   := ATD;
                                          ATR.Sem_Type             := Anon_T;
                                          ATR.Sem_Base_Type        := Anon_T;
                                          ATR.Sem_Root_Type        := Anon_T;
                                          ATR.Is_All               := True;
                                          ATR.Is_Part_Of_Implicit  := True;
                                          Set_Node (Anon_T, ATR);
                                          PT := Anon_T;
                                       end;
                                    end if;
                                 end;
                              else
                                 PT := Subst_Formal_Param_T (PT);
                              end if;

                              for K in 1 .. List_Length (OPR.L1) loop
                                 declare
                                    ON  : constant Node_Id := List_Item (OPR.L1, K);
                                    NN  : constant Node_Id := New_Node (FR.Unit, A_Defining_Name, FR.Span);
                                    NNR : Node_Rec := Get_Node (NN);
                                 begin
                                    NNR.Def_Name_Kind       := A_Defining_Identifier;
                                    NNR.Name                := Get_Node (ON).Name;
                                    NNR.Parent              := NP;
                                    NNR.Sem_Decl            := NP;
                                    NNR.Sem_Type            := PT;
                                    NNR.Is_Part_Of_Implicit := True;
                                    NNR.Is_Part_Of_Instance := True;
                                    Set_Node (NN, NNR);
                                    P_Names.Append (NN);
                                 end;
                              end loop;

                              NPR.Decl_Kind           := A_Parameter_Specification;
                              NPR.Mode_Kind           := OPR.Mode_Kind;
                              NPR.Trait_Kind          := OPR.Trait_Kind;
                              NPR.Parent              := Al_Op;
                              NPR.L1                  := Make_List (P_Names, Parent => NP);
                              NPR.C1                  := OPR.C1;
                              NPR.C2                  := OPR.C2;
                              NPR.Sem_Type            := PT;
                              NPR.Is_Part_Of_Implicit := True;
                              NPR.Is_Part_Of_Instance := True;
                              Set_Node (NP, NPR);
                              New_Ps.Append (NP);
                           end;
                        end loop;
                        AR.L2 := Make_List (New_Ps, Parent => Al_Op);

                        if Is_Fn then
                           AR.Sem_Type  := Subst_Formal_Param_T (FR.Sem_Type);
                           ADR.Sem_Type := AR.Sem_Type;
                        end if;

                        Set_Node (Al_Op, AR);
                        Set_Node (Al_Def, ADR);
                        Enter_Decl (S, Al_Def, Allow_Over => True, Check_Homo => False);
                     end if;
                  end;
               end loop;

               Expose_Enum_Literals;
               return;
            end if;
         end;
      end if;

      Enter_Prims_Of (Full_Act);
      if Node_Valid (Base_Act) and then Base_Act /= Full_Act then
         Enter_Prims_Of (Base_Act);
      end if;

      -- Enter inherited subprograms attached to derived type definition L4
      if Node_Valid (Full_Act) and then Node_Valid (Get_Node (Full_Act).C2) then
         declare
            DR : constant Node_Rec := Get_Node (Get_Node (Full_Act).C2);
         begin
            for I in 1 .. List_Length (DR.L4) loop
               declare
                  Op : constant Node_Id := List_Item (DR.L4, I);
               begin
                  if Node_Valid (Op) and then Node_Valid (First_Def_Name (Op)) then
                     Enter_Decl (S, First_Def_Name (Op), Allow_Over => True, Check_Homo => False);
                  end if;
               end;
            end loop;
         end;
      end if;

      Expose_Enum_Literals;

      -- Enter visible primitives from Act_D's declaring package
      if Node_Valid (Base_Act) then
         Enter_Pkg_Prims (Get_Node (Base_Act).Parent);
      end if;
      if Node_Valid (Full_Act)
        and then Get_Node (Full_Act).Parent /= Get_Node (Base_Act).Parent
      then
         Enter_Pkg_Prims (Get_Node (Full_Act).Parent);
      end if;
   end Enter_Actual_Derived_Primitives;

   -- RM 12.5.1(21): Inside a generic instance, "=" and "/=" on a non-limited formal
   -- private type bind to the actual type's PRIMITIVE "=" / "/=" (predefined or user-defined
   -- primitive in the actual type's declaring package), NEVER to a non-primitive "=" declared
   -- in an enclosing scope of the generic (e.g. c74409b).
   procedure Enter_Actual_Primitive_Eq
     (S      : in out Sem_Context;
      Act_D  : Node_Id)
   is
      Base_Act : constant Node_Id := Base_Type_Decl (Act_D);
      Full_Act : constant Node_Id := Full_Type_Decl (Base_Act);
      Bool_T   : constant Node_Id := S.Std.Boolean_Decl;
      Eq_Key   : constant Name_Id := Intern_Lower ("""=""");
      Neq_Key  : constant Name_Id := Intern_Lower ("""/=""");
      Prim_Eq  : Node_Id := Nil_Node_Id;
      Prim_Neq : Node_Id := Nil_Node_Id;

      function Matches_Act_Bin_Bool (Op : Node_Id) return Boolean is
         ORec : constant Node_Rec := Get_Node (Op);
         P1_T : Node_Id := Nil_Node_Id;
         P2_T : Node_Id := Nil_Node_Id;
         Cnt  : Natural := 0;
      begin
         if ORec.Decl_Kind not in
           A_Function_Declaration | A_Function_Renaming_Declaration | A_Function_Instantiation
         then
            return False;
         end if;
         if not Node_Valid (ORec.Sem_Type) or else not Is_Boolean_Type (S, ORec.Sem_Type) then
            return False;
         end if;
         for I in 1 .. List_Length (ORec.L2) loop
            declare
               P : constant Node_Id := List_Item (ORec.L2, I);
               N : constant Natural := Natural'Max (1, List_Length (Get_Node (P).L1));
            begin
               for K in 1 .. N loop
                  Cnt := Cnt + 1;
                  if Cnt = 1 then
                     P1_T := Get_Node (P).Sem_Type;
                  elsif Cnt = 2 then
                     P2_T := Get_Node (P).Sem_Type;
                  end if;
               end loop;
            end;
         end loop;
         if Cnt /= 2 or else not Node_Valid (P1_T) or else not Node_Valid (P2_T) then
            return False;
         end if;
         return (Full_Type_Decl (Base_Type_Decl (P1_T)) = Full_Act
                 or else Base_Type_Decl (P1_T) = Base_Act)
           and then (Full_Type_Decl (Base_Type_Decl (P2_T)) = Full_Act
                     or else Base_Type_Decl (P2_T) = Base_Act);
      end Matches_Act_Bin_Bool;

      procedure Search_Map (M : Name_Nodes_Maps.Map; Key : Name_Id; Target : in out Node_Id) is
         Pos : constant Name_Nodes_Maps.Cursor := M.Find (Key);
      begin
         if not Name_Nodes_Maps.Has_Element (Pos) then
            return;
         end if;
         for Def of Name_Nodes_Maps.Element (Pos) loop
            declare
               Op : constant Node_Id := Decl_Of_Def_Name (Def);
            begin
               if Node_Valid (Op) and then Matches_Act_Bin_Bool (Op) then
                  if not Node_Valid (Target)
                    or else (Get_Node (Target).Is_Predefined and then not Get_Node (Op).Is_Predefined)
                  then
                     Target := Op;
                  end if;
               end if;
            end;
         end loop;
      end Search_Map;

      procedure Search_Pkg (Pkg : Node_Id) is
      begin
         if not Node_Valid (Pkg) then
            return;
         end if;
         if S.Vis_Syms.Contains (Pkg) then
            Search_Map (S.Vis_Syms.Element (Pkg), Eq_Key, Prim_Eq);
            Search_Map (S.Vis_Syms.Element (Pkg), Neq_Key, Prim_Neq);
         end if;
         if S.Priv_Syms.Contains (Pkg) and then Can_See_Private_Part (S, Pkg) then
            Search_Map (S.Priv_Syms.Element (Pkg), Eq_Key, Prim_Eq);
            Search_Map (S.Priv_Syms.Element (Pkg), Neq_Key, Prim_Neq);
         end if;
         for SI in S.Scopes.First_Index .. S.Scopes.Last_Index loop
            declare
               Sc : constant Scope_Rec := S.Scopes.Element (SI);
            begin
               if Sc.Owner_Node = Pkg
                 and then Sc.Kind in SK_Package_Vis | SK_Package_Priv | SK_Generic
               then
                  Search_Map (Sc.Decls, Eq_Key, Prim_Eq);
                  Search_Map (Sc.Decls, Neq_Key, Prim_Neq);
               end if;
            end;
         end loop;
      end Search_Pkg;

      procedure Make_Synth_Predef_Op (Op_Img : String; Op_K : Operator_Kinds) is
         U     : constant Unit_Id := Get_Node (Base_Act).Unit;
         Sp    : constant Source_Span := Get_Node (Base_Act).Span;
         Op_D  : constant Node_Id := New_Node (U, A_Declaration, Sp);
         Op_N  : constant Node_Id := New_Node (U, A_Defining_Name, Sp);
         P1    : constant Node_Id := New_Node (U, A_Declaration, Sp);
         P1_N  : constant Node_Id := New_Node (U, A_Defining_Name, Sp);
         P2    : constant Node_Id := New_Node (U, A_Declaration, Sp);
         P2_N  : constant Node_Id := New_Node (U, A_Defining_Name, Sp);
         PList : Node_Vecs.Vector;
         ODR   : Node_Rec := Get_Node (Op_D);
         ONR   : Node_Rec := Get_Node (Op_N);
         P1R   : Node_Rec := Get_Node (P1);
         P1NR  : Node_Rec := Get_Node (P1_N);
         P2R   : Node_Rec := Get_Node (P2);
         P2NR  : Node_Rec := Get_Node (P2_N);
      begin
         P1NR.Def_Name_Kind       := A_Defining_Identifier;
         P1NR.Name                := Intern ("Left");
         P1NR.Parent              := P1;
         P1NR.Sem_Decl            := P1;
         P1NR.Sem_Type            := Base_Act;
         P1NR.Is_Part_Of_Implicit := True;
         Set_Node (P1_N, P1NR);

         P1R.Decl_Kind           := A_Parameter_Specification;
         P1R.Mode_Kind           := A_Default_In_Mode;
         P1R.Parent              := Op_D;
         P1R.L1                  := Make_List_1 (P1_N, Parent => P1);
         P1R.Sem_Type            := Base_Act;
         P1R.Is_Part_Of_Implicit := True;
         Set_Node (P1, P1R);

         P2NR.Def_Name_Kind       := A_Defining_Identifier;
         P2NR.Name                := Intern ("Right");
         P2NR.Parent              := P2;
         P2NR.Sem_Decl            := P2;
         P2NR.Sem_Type            := Base_Act;
         P2NR.Is_Part_Of_Implicit := True;
         Set_Node (P2_N, P2NR);

         P2R.Decl_Kind           := A_Parameter_Specification;
         P2R.Mode_Kind           := A_Default_In_Mode;
         P2R.Parent              := Op_D;
         P2R.L1                  := Make_List_1 (P2_N, Parent => P2);
         P2R.Sem_Type            := Base_Act;
         P2R.Is_Part_Of_Implicit := True;
         Set_Node (P2, P2R);

         PList.Append (P1);
         PList.Append (P2);

         ONR.Def_Name_Kind        := A_Defining_Operator_Symbol;
         ONR.Op_Kind              := Op_K;
         ONR.Name                 := Intern (Op_Img);
         ONR.Parent               := Op_D;
         ONR.Sem_Decl             := Op_D;
         ONR.Sem_Type             := Bool_T;
         ONR.Is_Predefined        := True;
         ONR.Is_Part_Of_Implicit  := True;
         ONR.Is_Part_Of_Instance  := True;
         Set_Node (Op_N, ONR);

         ODR.Decl_Kind            := A_Function_Declaration;
         ODR.Decl_Origin          := An_Implicit_Predefined_Declaration;
         ODR.Op_Kind              := Op_K;
         ODR.Name                 := Intern (Op_Img);
         ODR.L1                   := Make_List_1 (Op_N, Parent => Op_D);
         ODR.L2                   := Make_List (PList, Parent => Op_D);
         ODR.Sem_Type             := Bool_T;
         ODR.Is_Predefined        := True;
         ODR.Is_Part_Of_Implicit  := True;
         ODR.Is_Part_Of_Instance  := True;
         Set_Node (Op_D, ODR);

         Enter_Decl (S, Op_N, Allow_Over => True, Check_Homo => False);
      end Make_Synth_Predef_Op;
   begin
      if not Node_Valid (Base_Act) or else not Node_Valid (Bool_T) then
         return;
      end if;
      -- Note: Caller already verified the formal type is non-limited and Act_D is
      -- non-limited in the instantiation's view (e.g., array of completed limited
      -- private type in c74409b where the raw AST Is_Limited flag is still True).
      if Is_Class_Wide (Act_D) then
         return;
      end if;
      -- RM 12.5(11), 4.5.2(32): For a formal private type, "=" uses the actual's
      -- primitive "=" only when the actual is tagged; for untagged actuals, predefined
      -- "=" always re-emerges (never calling a user-defined "=" in an enclosing scope).
      if Is_Tagged (Base_Act) then
         Search_Pkg (Get_Node (Base_Act).Parent);
         if Node_Valid (Full_Act)
           and then Get_Node (Full_Act).Parent /= Get_Node (Base_Act).Parent
         then
            Search_Pkg (Get_Node (Full_Act).Parent);
         end if;
      end if;
      if Node_Valid (Prim_Eq) and then Node_Valid (First_Def_Name (Prim_Eq)) then
         Enter_Decl (S, First_Def_Name (Prim_Eq), Allow_Over => True, Check_Homo => False);
      else
         Make_Synth_Predef_Op ("""=""", An_Equal_Operator);
      end if;
      if Node_Valid (Prim_Neq) and then Node_Valid (First_Def_Name (Prim_Neq)) then
         Enter_Decl (S, First_Def_Name (Prim_Neq), Allow_Over => True, Check_Homo => False);
      elsif not Node_Valid (Prim_Eq) or else Get_Node (Prim_Eq).Is_Predefined then
         Make_Synth_Predef_Op ("""/=""", A_Not_Equal_Operator);
      end if;
   end Enter_Actual_Primitive_Eq;

   -- Analyze parameter profile of a formal or generic subprogram
   procedure Analyze_Generic_Params
     (S           : in out Sem_Context;
      Params      : List_Slice;
      Is_Function : Boolean)
   is
   begin
      for I in 1 .. List_Length (Params) loop
         declare
            P : constant Node_Id := List_Item (Params, I);
         begin
            if Node_Valid (P) then
               declare
                  PR : Node_Rec := Get_Node (P);
                  PT : Node_Id  := Nil_Node_Id;
               begin
                  if Node_Valid (PR.C1) then
                     PT := Resolve_Subtype_Mark (S, PR.C1);
                  end if;
                  if Is_Function and then PR.Mode_Kind in An_Out_Mode | An_In_Out_Mode then
                     Sem_Error
                       (S, P,
                        "Ada 95 function parameters must have mode 'in' or be access parameters (RM 6.1)");
                  end if;
                  if Node_Valid (PR.C2) then
                     declare
                        Ignored : constant Node_Id :=
                          Resolve_Expr (S, PR.C2, Expected_T => PT);
                        pragma Unreferenced (Ignored);
                     begin
                        null;
                     end;
                  end if;
                  PR.Sem_Type    := PT;
                  PR.Is_Constant := (PR.Mode_Kind in A_Default_In_Mode | An_In_Mode);
                  Set_Node (P, PR);
                  for J in 1 .. List_Length (PR.L1) loop
                     declare
                        DN : constant Node_Id := List_Item (PR.L1, J);
                        DR : Node_Rec := Get_Node (DN);
                     begin
                        DR.Sem_Type    := PT;
                        DR.Sem_Decl    := P;
                        DR.Is_Constant := PR.Is_Constant;
                        Set_Node (DN, DR);
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;
   end Analyze_Generic_Params;

   -- Clear stale semantic links on a cloned generic subtree prior to re-analysis
   -- (preserves Is_Part_Of_Instance and Sem_Inst_From for ASIS queries!)
   procedure Reset_Cloned_Semantics (Root : Node_Id) is
      procedure Clear_Slice (Slice : List_Slice) is
      begin
         for I in 1 .. List_Length (Slice) loop
            Reset_Cloned_Semantics (List_Item (Slice, I));
         end loop;
      end Clear_Slice;

      Rec : Node_Rec;
   begin
      if not Node_Valid (Root) then
         return;
      end if;

      Rec := Get_Node (Root);
      Rec.Sem_Def       := Nil_Node_Id;
      Rec.Sem_Type      := Nil_Node_Id;
      Rec.Sem_Decl      := Nil_Node_Id;
      Rec.Sem_Body      := Nil_Node_Id;
      Rec.Sem_Base_Type := Nil_Node_Id;
      Rec.Sem_Root_Type := Nil_Node_Id;
      Rec.Sem_Extra     := Nil_Node_Id;
      Rec.Sem_Tag_Slot  := -1;
      Rec.Sem_Acc_Level := 0;
      Rec.Sem_Info      := Nil_Sem_Id;
      Rec.Is_Frozen     := False;
      if Rec.Elem_Kind = A_Definition then
         Rec.L5 := Empty_Slice;
         if Rec.Def_Kind = A_Type_Definition
           and then Rec.Type_Kind = A_Derived_Type_Definition
         then
            Rec.L3 := Empty_Slice;
         end if;
      end if;
      Set_Node (Root, Rec);

      Reset_Cloned_Semantics (Rec.C1);
      Reset_Cloned_Semantics (Rec.C2);
      Reset_Cloned_Semantics (Rec.C3);
      Reset_Cloned_Semantics (Rec.C4);
      Reset_Cloned_Semantics (Rec.C5);
      Reset_Cloned_Semantics (Rec.C6);
      Clear_Slice (Rec.L1);
      Clear_Slice (Rec.L2);
      Clear_Slice (Rec.L3);
      Clear_Slice (Rec.L4);
      Clear_Slice (Rec.L5);
      Clear_Slice (Rec.Labels);
   end Reset_Cloned_Semantics;

   -- Check whether a candidate subprogram matches a formal subprogram after formal substitution
   -- Checks kind, parameter count, parameter modes (RM 12.6(6)), and parameter/result types.
   function Subp_Matches_Formal
     (S           : Sem_Context;
      Formal_Decl : Node_Id;
      Cand_Decl   : Node_Id;
      Actual_Map  : Node_Node_Maps.Map;
      Check_Mode  : Boolean := True) return Boolean
   is
      FR       : constant Node_Rec := Get_Node (Formal_Decl);
      CR       : constant Node_Rec := Get_Node (Cand_Decl);
      Is_Func  : constant Boolean  := (FR.Decl_Kind = A_Formal_Function_Declaration);
      F_Params : constant Param_Info_Vecs.Vector :=
        Param_Infos_Of_Slice (FR.L2, Actual_Map, Apply_Sub => True);
      C_Params : Param_Info_Vecs.Vector;

      -- RM 12.6(6), 6.3.1(14): Type conformance for formal subprogram matching
      -- rejects specific vs class-wide mismatches and requires identical specific
      -- root types when both are class-wide.
      function Types_Conform_For_Formal (Act_T, Exp_T : Node_Id) return Boolean is
      begin
         if not Node_Valid (Act_T) or else not Node_Valid (Exp_T) then
            return True;
         end if;
         if Is_Class_Wide (Act_T) /= Is_Class_Wide (Exp_T) then
            return False;
         end if;
         if Is_Class_Wide (Exp_T) then
            return Full_Type_Decl (Specific_Type_Of (Act_T)) =
              Full_Type_Decl (Specific_Type_Of (Exp_T));
         end if;
         return Base_Type_Decl (Act_T) = Base_Type_Decl (Exp_T)
           or else Types_Match (S, Act_T, Exp_T);
      end Types_Conform_For_Formal;
   begin
      -- RM 8.6(17): Within a generic subprogram, its own name denotes the current
      -- instance (a non-generic subprogram with the same profile).
      declare
         function Is_Current_Generic_Instance (G_Decl : Node_Id) return Boolean is
         begin
            for Sc of S.Scopes loop
               if Node_Valid (Sc.Owner_Node)
                 and then (Sc.Owner_Node = G_Decl
                           or else Get_Node (Sc.Owner_Node).Sem_Decl = G_Decl)
               then
                  return True;
               end if;
            end loop;
            return False;
         end Is_Current_Generic_Instance;
      begin
         if not Is_Func then
            if CR.Decl_Kind = A_Generic_Procedure_Declaration then
               if not Is_Current_Generic_Instance (Cand_Decl) then
                  return False;
               end if;
            elsif CR.Decl_Kind not in A_Procedure_Declaration | A_Procedure_Body_Declaration |
                                   A_Procedure_Body_Stub | A_Procedure_Renaming_Declaration |
                                   A_Procedure_Instantiation | A_Formal_Procedure_Declaration |
                                   An_Entry_Declaration
            then
               return False;
            end if;
         else
            if CR.Decl_Kind = An_Enumeration_Literal_Specification then
               -- Parameterless function can match an enumeration literal
               if not F_Params.Is_Empty then
                  return False;
               end if;
               declare
                  F_Ret : constant Node_Id := Subst_Type (FR.Sem_Type, Actual_Map);
               begin
                  return Types_Conform_For_Formal (CR.Sem_Type, F_Ret);
               end;
            elsif CR.Decl_Kind = A_Generic_Function_Declaration then
               if not Is_Current_Generic_Instance (Cand_Decl) then
                  return False;
               end if;
            elsif CR.Decl_Kind not in A_Function_Declaration | A_Function_Body_Declaration |
                                      A_Function_Renaming_Declaration | A_Function_Instantiation |
                                      A_Formal_Function_Declaration
            then
               return False;
            end if;
         end if;
      end;

      -- Unwind subprogram instantiation to its cloned spec for parameter inspection
      declare
         Check_Decl : Node_Id := Cand_Decl;
      begin
         if CR.Decl_Kind in A_Procedure_Instantiation | A_Function_Instantiation
           and then Node_Valid (CR.Sem_Decl)
         then
            Check_Decl := CR.Sem_Decl;
         end if;
         C_Params := Param_Infos_Of_Slice
           (Get_Node (Check_Decl).L2, Actual_Map, Apply_Sub => False);
         if Natural (F_Params.Length) /= Natural (C_Params.Length) then
            return False;
         end if;
         for I in 1 .. Natural (F_Params.Length) loop
            if (Check_Mode and then F_Params (I).Mode /= C_Params (I).Mode)
              or else F_Params (I).Is_Acc /= C_Params (I).Is_Acc
            then
               return False;
            end if;
            if Node_Valid (F_Params (I).P_Type) and then Node_Valid (C_Params (I).P_Type) then
               if F_Params (I).Is_Acc then
                  if not Types_Conform_For_Formal
                    (Designated_Type (C_Params (I).P_Type),
                     Designated_Type (F_Params (I).P_Type))
                  then
                     return False;
                  end if;
               elsif not Types_Conform_For_Formal (C_Params (I).P_Type, F_Params (I).P_Type) then
                  return False;
               end if;
            end if;
         end loop;

         if Is_Func then
            declare
               F_Ret : constant Node_Id := Subst_Type (FR.Sem_Type, Actual_Map);
               C_Ret : constant Node_Id := Get_Node (Check_Decl).Sem_Type;
            begin
               if not Types_Conform_For_Formal (C_Ret, F_Ret) then
                  return False;
               end if;
            end;
         end if;
      end;

      return True;
   end Subp_Matches_Formal;

   -- RM 12.6(4,10): Validate an attribute reference (e.g. T'Succ, T'Image, T'Read)
   -- as a formal subprogram actual or explicit name default.
   function Attr_Subp_Matches_Formal
     (S          : in out Sem_Context;
      Formal_D   : Node_Id;
      Attr_Node  : Node_Id;
      Actual_Map : Node_Node_Maps.Map;
      Apply_Sub  : Boolean;
      Out_Pfx_T  : out Node_Id) return Boolean
   is
      FR    : constant Node_Rec := Get_Node (Formal_D);
      AR    : constant Node_Rec := Get_Node (Attr_Node);
      AK    : constant Attribute_Kinds := AR.Attr_Kind;
      Is_Fn : constant Boolean := (FR.Decl_Kind = A_Formal_Function_Declaration);
      F_Ps  : constant Param_Info_Vecs.Vector :=
        Param_Infos_Of_Slice (FR.L2, Actual_Map, Apply_Sub => Apply_Sub);
      F_Ret : constant Node_Id :=
        (if Is_Fn then
           (if Apply_Sub then Subst_Type (FR.Sem_Type, Actual_Map) else FR.Sem_Type)
         else Nil_Node_Id);
      Pfx_T : Node_Id := Nil_Node_Id;
   begin
      Out_Pfx_T := Nil_Node_Id;
      if AR.Elem_Kind /= An_Expression or else AR.Expr_Kind /= An_Attribute_Reference then
         return False;
      end if;

      if Apply_Sub and then Node_Valid (AR.Sem_Decl) then
         Pfx_T := Subst_Type (AR.Sem_Decl, Actual_Map);
      else
         Pfx_T := Resolve_Subtype_Mark (S, AR.C1);
         if Apply_Sub and then Node_Valid (Pfx_T) then
            Pfx_T := Subst_Type (Pfx_T, Actual_Map);
         end if;
      end if;
      if not Node_Valid (Pfx_T) then
         return False;
      end if;
      Out_Pfx_T := Pfx_T;

      if Is_Fn then
         case AK is
            when A_Succ_Attribute | A_Pred_Attribute
               | A_Floor_Attribute | A_Ceiling_Attribute
               | A_Rounding_Attribute | A_Truncation_Attribute
               | A_Machine_Attribute | A_Model_Attribute
            =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (1).P_Type)
                 and then Types_Match (S, Pfx_T, F_Ret);
            when A_Min_Attribute | A_Max_Attribute
               | A_Remainder_Attribute | An_Adjacent_Attribute
               | A_Copy_Sign_Attribute
            =>
               return Natural (F_Ps.Length) = 2
                 and then F_Ps (1).Mode = An_In_Mode
                 and then F_Ps (2).Mode = An_In_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (1).P_Type)
                 and then Types_Match (S, Pfx_T, F_Ps (2).P_Type)
                 and then Types_Match (S, Pfx_T, F_Ret);
            when An_Image_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (1).P_Type)
                 and then Base_Type_Decl (F_Ret) = S.Std.String_Decl;
            when A_Wide_Image_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (1).P_Type)
                 and then Base_Type_Decl (F_Ret) = S.Std.Wide_String_Decl;
            when A_Value_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then Base_Type_Decl (F_Ps (1).P_Type) = S.Std.String_Decl
                 and then Types_Match (S, Pfx_T, F_Ret);
            when A_Wide_Value_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then Base_Type_Decl (F_Ps (1).P_Type) = S.Std.Wide_String_Decl
                 and then Types_Match (S, Pfx_T, F_Ret);
            when A_Pos_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (1).P_Type)
                 and then (Is_Integer (F_Ret) or else Is_Universal_Int (S, F_Ret));
            when A_Val_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Mode = An_In_Mode
                 and then (Is_Integer (F_Ps (1).P_Type)
                           or else Is_Universal_Int (S, F_Ps (1).P_Type))
                 and then Types_Match (S, Pfx_T, F_Ret);
            when An_Input_Attribute =>
               return Natural (F_Ps.Length) = 1
                 and then F_Ps (1).Is_Acc
                 and then Types_Match (S, Pfx_T, F_Ret);
            when others =>
               return False;
         end case;
      else
         case AK is
            when A_Read_Attribute =>
               return Natural (F_Ps.Length) = 2
                 and then F_Ps (1).Is_Acc
                 and then F_Ps (2).Mode = An_Out_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (2).P_Type);
            when A_Write_Attribute | An_Output_Attribute =>
               return Natural (F_Ps.Length) = 2
                 and then F_Ps (1).Is_Acc
                 and then F_Ps (2).Mode = An_In_Mode
                 and then Types_Match (S, Pfx_T, F_Ps (2).P_Type);
            when others =>
               return False;
         end case;
      end if;
   end Attr_Subp_Matches_Formal;

   -- Forward declaration so formal package spec instantiation can validate actuals
   procedure Validate_Formal_Type_Actual
     (S          : in out Sem_Context;
      Formal_D   : Node_Id;
      Act_Node   : Node_Id;
      Act_T      : Node_Id;
      Actual_Map : Node_Node_Maps.Map);

   -- Instantiate a spec-only clone of Gen_P for `with package H is new Gen_P (actuals);`
   -- (or a formal child package `with package H is new Formal_Parent.Child (<>);`)
   -- so H.X inside the enclosing generic sees substituted types (RM 12.7(6-10)).
   procedure Instantiate_Formal_Package_Spec
     (S            : in out Sem_Context;
      Item         : Node_Id;
      Gen_P        : Node_Id;
      Inst_Par_Pkg : Node_Id := Nil_Node_Id)
   is
      Rec          : Node_Rec := Get_Node (Item);
      Formals      : constant List_Slice := Get_Node (Gen_P).L5;
      Formal_Names : Node_Vecs.Vector;
      Formal_Decls : Node_Vecs.Vector;
   begin
      if Is_Enclosing_Generic (S, Gen_P) then
         Sem_Error (S, Item, "circular generic instantiation (RM 12.3(19))");
         return;
      end if;

      Collect_Formal_Params (Formals, Formal_Names, Formal_Decls);

      declare
         Num_Formals  : constant Natural := Natural (Formal_Names.Length);
         Matched      : Node_Id_Array (1 .. Num_Formals) := (others => Nil_Node_Id);
         Has_Actual   : Boolean_Array (1 .. Num_Formals) := (others => False);
         Resolved_Act : Node_Id_Array (1 .. Num_Formals) := (others => Nil_Node_Id);
         Act_Expr_N   : Node_Id_Array (1 .. Num_Formals) := (others => Nil_Node_Id);
         Actual_Map   : Node_Node_Maps.Map;
      begin
         if Node_Valid (Inst_Par_Pkg) and then Has_Sem (Inst_Par_Pkg) then
            Merge_Actual_Map (Actual_Map, Get_Sem (S, Inst_Par_Pkg).Inst_Actuals);
         end if;

         Match_Generic_Associations
           (S, Rec.L2, Formal_Names, Formal_Decls, Matched, Has_Actual,
            In_Formal_Pkg => True);

         for K in 1 .. Num_Formals loop
            declare
               FD  : constant Node_Id  := Formal_Decls (K);
               FN  : constant Node_Id  := Formal_Names (K);
               FR  : constant Node_Rec := Get_Node (FD);
               Act : Node_Id := Matched (K);
            begin
               case FR.Decl_Kind is
                  when A_Formal_Type_Declaration =>
                     if Has_Actual (K) and then Node_Valid (Act) then
                        Act_Expr_N (K) := Act;
                        declare
                           Act_T : constant Node_Id := Resolve_Subtype_Mark (S, Act);
                        begin
                           Validate_Formal_Type_Actual (S, FD, Act, Act_T, Actual_Map);
                           Resolved_Act (K) := Act_T;
                           if Node_Valid (Act_T) then
                              Actual_Map.Include (FD, Act_T);
                              Actual_Map.Include (FN, Act_T);
                           end if;
                        end;
                     elsif Rec.Decl_Kind = A_Formal_Package_Declaration_With_Box then
                        Resolved_Act (K) := FD;
                     else
                        Sem_Error
                          (S, Item,
                           "missing actual for formal type '"
                           & Name_Text (Simple_Name (FN)) & "' in formal package (RM 12.7)");
                     end if;

                  when A_Formal_Object_Declaration =>
                     declare
                        Exp_T : constant Node_Id := Subst_Type (FR.Sem_Type, Actual_Map);
                     begin
                        if not Has_Actual (K) and then Node_Valid (FR.C2) then
                           Act := FR.C2;
                        end if;
                        Act_Expr_N (K) := Act;
                        if Node_Valid (Act) then
                           if FR.Mode_Kind = An_In_Out_Mode then
                              declare
                                 Ignored : constant Node_Id :=
                                   Resolve_Name (S, Act, Expected_T => Exp_T, Require_Var => True);
                                 pragma Unreferenced (Ignored);
                              begin
                                 Resolved_Act (K) :=
                                   (if Node_Valid (Get_Node (Act).Sem_Decl)
                                    then Get_Node (Act).Sem_Decl else Act);
                              end;
                           else
                              declare
                                 Ignored : constant Node_Id :=
                                   Resolve_Expr (S, Act, Expected_T => Exp_T);
                                 pragma Unreferenced (Ignored);
                              begin
                                 Resolved_Act (K) := Act;
                              end;
                           end if;
                           Actual_Map.Include (FD, Resolved_Act (K));
                           Actual_Map.Include (FN, Resolved_Act (K));
                        end if;
                     end;

                  when A_Formal_Procedure_Declaration | A_Formal_Function_Declaration =>
                     declare
                        Target_Subp : Node_Id := Nil_Node_Id;
                        Target_Def  : Node_Id := Nil_Node_Id;
                     begin
                        if Has_Actual (K) and then Node_Valid (Act) then
                           Act_Expr_N (K) := Act;
                           for C of Resolve_Name_Candidates (S, Act) loop
                              declare
                                 CD : constant Node_Id := Decl_Of_Def_Name (C);
                              begin
                                 if Node_Valid (CD)
                                   and then Subp_Matches_Formal (S, FD, CD, Actual_Map)
                                 then
                                    Target_Subp := CD;
                                    Target_Def  := C;
                                    exit;
                                 end if;
                              end;
                           end loop;
                           if Node_Valid (Target_Subp) then
                              declare
                                 AR : Node_Rec := Get_Node (Act);
                              begin
                                 AR.Sem_Def  := Target_Def;
                                 AR.Sem_Decl := Target_Subp;
                                 Set_Node (Act, AR);
                              end;
                           end if;
                        elsif FR.Default_Kind = A_Name_Default and then Node_Valid (FR.C2) then
                           Act_Expr_N (K) := FR.C2;
                           Target_Subp    := Get_Node (FR.C2).Sem_Decl;
                        elsif FR.Default_Kind = A_Box_Default then
                           for C of Lookup_Direct (S, Simple_Name (FN)) loop
                              declare
                                 CD : constant Node_Id := Decl_Of_Def_Name (C);
                              begin
                                 if Node_Valid (CD)
                                   and then Subp_Matches_Formal (S, FD, CD, Actual_Map)
                                 then
                                    Target_Subp := CD;
                                    exit;
                                 end if;
                              end;
                           end loop;
                        end if;
                        Resolved_Act (K) := Target_Subp;
                        if Node_Valid (Target_Subp) then
                           Actual_Map.Include (FD, Target_Subp);
                           Actual_Map.Include (FN, Target_Subp);
                        end if;
                     end;

                  when A_Formal_Package_Declaration |
                       A_Formal_Package_Declaration_With_Box =>
                     if Has_Actual (K) and then Node_Valid (Act) then
                        Act_Expr_N (K) := Act;
                        for C of Resolve_Name_Candidates (S, Act) loop
                           declare
                              CD : constant Node_Id :=
                                Unwind_Package_Renaming (Decl_Of_Def_Name (C));
                           begin
                              if Node_Valid (CD)
                                and then Get_Node (CD).Decl_Kind in
                                  A_Package_Instantiation |
                                  A_Formal_Package_Declaration |
                                  A_Formal_Package_Declaration_With_Box
                              then
                                 Resolved_Act (K) := CD;
                                 declare
                                    AR : Node_Rec := Get_Node (Act);
                                 begin
                                    AR.Sem_Def  := C;
                                    AR.Sem_Decl := CD;
                                    Set_Node (Act, AR);
                                 end;
                                 Actual_Map.Include (FD, CD);
                                 Actual_Map.Include (FN, CD);
                                 exit;
                              end if;
                           end;
                        end loop;
                     end if;

                  when others =>
                     null;
               end case;
            end;
         end loop;

         -- Clone Gen_P spec only and analyze with bound explicit actuals
         declare
            Node_Map          : Node_Node_Maps.Map;
            Cloned_Spec       : constant Node_Id :=
              Clone_Subtree
                (Root      => Gen_P,
                 Dest_Unit => Rec.Unit,
                 New_Par   => Item,
                 Node_Map  => Node_Map,
                 Mark_Inst => True);
            Formal_Alias_Defs : Node_Vecs.Vector;
            Prev_In_Gen       : constant Boolean := S.In_Generic_Decl;
            Prev_Priv         : constant Boolean := S.In_Private_Part;
         begin
            Reset_Cloned_Semantics (Cloned_Spec);
            declare
               CSR : Node_Rec := Get_Node (Cloned_Spec);
            begin
               CSR.Decl_Kind           := A_Package_Declaration;
               CSR.L5                  := Empty_Slice;
               CSR.Is_Part_Of_Instance := True;
               CSR.Sem_Inst_From       := Gen_P;
               Set_Node (Cloned_Spec, CSR);
            end;

            Push_Scope (S, SK_Unit_Env, Owner => Nil_Node_Id, Bump_Acc => False);
            S.Active_Gen_Insts.Include (Gen_P);
            begin
               Open_Template_Ancestors (S, Gen_P, Inst_Par_Pkg);
               Push_Scope (S, SK_Generic, Owner => Item, Bump_Acc => False);

            for K in 1 .. Num_Formals loop
               declare
                  FD    : constant Node_Id  := Formal_Decls (K);
                  FN    : constant Node_Id  := Formal_Names (K);
                  FR    : constant Node_Rec := Get_Node (FD);
                  Act_D : constant Node_Id  := Resolved_Act (K);
                  Alias : constant Node_Id  := New_Node (Rec.Unit, A_Declaration, Rec.Span);
                  ADef  : constant Node_Id  := New_Node (Rec.Unit, A_Defining_Name, Rec.Span);
                  AR    : Node_Rec := Get_Node (Alias);
                  ADR   : Node_Rec := Get_Node (ADef);
               begin
                  ADR.Def_Name_Kind       := Get_Node (FN).Def_Name_Kind;
                  ADR.Op_Kind             := Get_Node (FN).Op_Kind;
                  ADR.Name                := Simple_Name (FN);
                  ADR.Parent              := Alias;
                  ADR.Sem_Decl            := Alias;
                  ADR.Is_Part_Of_Implicit := True;
                  ADR.Is_Part_Of_Instance := True;
                  ADR.Sem_Inst_From       := FN;

                  AR.Parent               := Item;
                  AR.L1                   := Make_List_1 (ADef, Parent => Alias);
                  AR.Is_Part_Of_Implicit  := True;
                  AR.Is_Part_Of_Instance  := True;
                  AR.Sem_Inst_From        := FD;

                  case FR.Decl_Kind is
                     when A_Formal_Type_Declaration =>
                        AR.Decl_Kind := A_Subtype_Declaration;
                        if Node_Valid (Act_D) then
                           declare
                              SI  : constant Node_Id := New_Node (Rec.Unit, A_Definition, Rec.Span);
                              SIR : Node_Rec := Get_Node (SI);
                           begin
                              SIR.Def_Kind            := A_Subtype_Indication;
                              SIR.C1                  := Act_Expr_N (K);
                              SIR.Sem_Type            := Act_D;
                              SIR.Parent              := Alias;
                              SIR.Is_Part_Of_Implicit := True;
                              SIR.Is_Part_Of_Instance := True;
                              Set_Node (SI, SIR);
                              AR.C2 := SI;
                           end;
                           AR.Sem_Type      := Act_D;
                           AR.Sem_Base_Type := Base_Type_Decl (Act_D);
                           AR.Sem_Root_Type := Root_Type_Decl (Act_D);
                           AR.Is_Tagged     := Is_Tagged (Act_D);
                           AR.Is_Limited    := Is_Limited (Act_D);
                           AR.Is_Abstract   := Is_Abstract_Type (Act_D);
                           AR.Is_Class_Wide := Is_Class_Wide (Act_D);
                           ADR.Sem_Type     := Alias;
                           if Has_Sem (Act_D) then
                              Put_Sem (S, Alias, Get_Sem (S, Act_D));
                           end if;
                           Copy_Owner_Syms (S, Full_Type_Decl (Act_D), Alias, Copy_Priv => True);
                           Add_Use_Type (S, Act_D);
                           if Node_Valid (FR.C2)
                             and then Get_Node (FR.C2).Formal_Type_Kind =
                               A_Formal_Derived_Type_Definition
                           then
                              Enter_Actual_Derived_Primitives (S, Act_D, FD, Actual_Map);
                           end if;
                        end if;
                        Set_Node (Alias, AR);
                        Set_Node (ADef, ADR);
                        Enter_Decl (S, ADef, Allow_Over => False, Check_Homo => False);
                        Formal_Alias_Defs.Append (ADef);

                     when A_Formal_Object_Declaration =>
                        declare
                           Exp_T : constant Node_Id := Subst_Type (FR.Sem_Type, Actual_Map);
                           Is_C  : constant Boolean :=
                             (FR.Mode_Kind in A_Default_In_Mode | An_In_Mode);
                        begin
                           AR.Decl_Kind    :=
                             (if Is_C then A_Constant_Declaration
                              else An_Object_Renaming_Declaration);
                           AR.C2           := Act_Expr_N (K);
                           AR.Sem_Type     := Exp_T;
                           AR.Sem_Decl     := Act_D;
                           AR.Is_Constant  := Is_C;
                           ADR.Sem_Type    := Exp_T;
                           ADR.Is_Constant := Is_C;
                           Set_Node (Alias, AR);
                           Set_Node (ADef, ADR);
                           Enter_Decl (S, ADef, Allow_Over => False, Check_Homo => False);
                           Formal_Alias_Defs.Append (ADef);
                        end;

                     when A_Formal_Procedure_Declaration | A_Formal_Function_Declaration =>
                        if FR.Decl_Kind = A_Formal_Function_Declaration then
                           AR.Decl_Kind := A_Function_Renaming_Declaration;
                           AR.Sem_Type  := Subst_Type (FR.Sem_Type, Actual_Map);
                        else
                           AR.Decl_Kind := A_Procedure_Renaming_Declaration;
                        end if;
                        AR.Sem_Decl := Act_D;
                        if Node_Valid (Act_D) then
                           AR.L2 := Get_Node (Act_D).L2;
                           AR.C1 := Get_Node (Act_D).C1;
                           if not Node_Valid (AR.Sem_Type) then
                              AR.Sem_Type := Get_Node (Act_D).Sem_Type;
                           end if;
                        end if;
                        ADR.Sem_Type := AR.Sem_Type;
                        Set_Node (Alias, AR);
                        Set_Node (ADef, ADR);
                        Enter_Decl (S, ADef, Allow_Over => True, Check_Homo => False);
                        Formal_Alias_Defs.Append (ADef);

                     when A_Formal_Package_Declaration |
                          A_Formal_Package_Declaration_With_Box =>
                        AR.Decl_Kind := A_Package_Renaming_Declaration;
                        AR.Sem_Decl  := Act_D;
                        Set_Node (Alias, AR);
                        Set_Node (ADef, ADR);
                        if Node_Valid (Act_D)
                          and then FR.Decl_Kind = A_Formal_Package_Declaration_With_Box
                          and then Has_Sem (Act_D)
                          and then not Get_Sem (S, Act_D).Formal_Alias_Defs.Is_Empty
                        then
                           Copy_Owner_Syms (S, Act_D, Alias, Copy_Priv => True);
                           for FDef of Get_Sem (S, Act_D).Formal_Alias_Defs loop
                              Add_Owner_Sym (S, Alias, FDef, Is_Private => False);
                           end loop;
                        end if;
                        Enter_Decl (S, ADef, Allow_Over => False, Check_Homo => False);
                        Formal_Alias_Defs.Append (ADef);

                     when others =>
                        null;
                  end case;
               end;
            end loop;

            Replay_Formal_Use_Clauses (S, Gen_P);
            A95_Sem.Decls.Analyze_Package_Decl (S, Cloned_Spec);
            -- RM 12.7(10): Expose template formals only for formal packages with (<>).
            if Rec.Decl_Kind = A_Formal_Package_Declaration_With_Box then
               for FDef of Formal_Alias_Defs loop
                  Add_Owner_Sym (S, Cloned_Spec, FDef, Is_Private => False);
               end loop;
            end if;

            S.Active_Gen_Insts.Exclude (Gen_P);
            Pop_Scope (S);
            Pop_Scope (S);
            S.In_Generic_Decl := Prev_In_Gen;
            S.In_Private_Part := Prev_Priv;
            exception
               when others =>
                  S.Active_Gen_Insts.Exclude (Gen_P);
                  Pop_Scope (S);
                  Pop_Scope (S);
                  S.In_Generic_Decl := Prev_In_Gen;
                  S.In_Private_Part := Prev_Priv;
                  raise;
            end;

            Rec.Sem_Decl  := Gen_P;
            Rec.Sem_Extra := Cloned_Spec;
            Set_Node (Item, Rec);
            Copy_Owner_Syms (S, Cloned_Spec, Item, Copy_Priv => False);
            -- Expose public child library units of Gen_P via Formal_Pkg.Child (RM 12.7)
            declare
               GPos : constant Owner_Sym_Maps.Cursor := S.Vis_Syms.Find (Gen_P);
            begin
               if Owner_Sym_Maps.Has_Element (GPos) then
                  declare
                     GM  : constant Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (GPos);
                     Cur : Name_Nodes_Maps.Cursor := GM.First;
                  begin
                     while Name_Nodes_Maps.Has_Element (Cur) loop
                        for Def_N of Name_Nodes_Maps.Element (Cur) loop
                           declare
                              CD : constant Node_Id := Decl_Of_Def_Name (Def_N);
                           begin
                              if Node_Valid (CD)
                                and then Get_Node (CD).Decl_Kind in
                                  A_Generic_Package_Declaration
                                  | A_Generic_Procedure_Declaration
                                  | A_Generic_Function_Declaration
                                and then not Node_Valid (Get_Node (CD).Parent)
                              then
                                 Add_Owner_Sym (S, Item, Def_N, Is_Private => False);
                                 Add_Owner_Sym (S, Cloned_Spec, Def_N, Is_Private => False);
                              end if;
                           end;
                        end loop;
                        Name_Nodes_Maps.Next (Cur);
                     end loop;
                  end;
               end if;
            end;

            declare
               Info : Sem_Info_Rec := Get_Sem (S, Item);
            begin
               Info.Inst_Actuals      := Actual_Map;
               Info.Inst_Parent_Pkg   := Inst_Par_Pkg;
               Info.Formal_Alias_Defs := Formal_Alias_Defs;
               Put_Sem (S, Item, Info);
            end;
         end;
      end;
   end Instantiate_Formal_Package_Spec;

   -- RM 12.1(7): The only form of subtype_indication allowed within a
   -- generic_formal_part is a subtype_mark (no explicit constraint).
   procedure Reject_Formal_Constraint (S : in out Sem_Context; SI : Node_Id) is
   begin
      if Node_Valid (SI)
        and then Get_Node (SI).Elem_Kind = A_Definition
        and then Get_Node (SI).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (SI).C2)
      then
         Sem_Error
           (S, Get_Node (SI).C2,
            "explicit constraint not allowed in generic formal part (RM 12.1(7))");
      end if;
   end Reject_Formal_Constraint;

   -- RM 3.7(9), 12.5(2): Analyze known discriminant part on a formal private,
   -- formal tagged private, or formal derived type and register discriminant names.
   procedure Analyze_Formal_Discriminants
     (S               : in out Sem_Context;
      Formal_Type     : Node_Id;
      Disc_Part       : Node_Id;
      Is_Limited_Type : Boolean)
   is
      DPR        : Node_Rec;
      Seen_Disc  : Node_Vecs.Vector;
      Pushed_Tmp : Boolean := False;
   begin
      if not Node_Valid (Disc_Part) then
         return;
      end if;
      DPR := Get_Node (Disc_Part);
      if DPR.Def_Kind /= A_Known_Discriminant_Part then
         return;
      end if;

      -- RM 8.3(12,15,17): Earlier discriminants in a generic formal type's
      -- known_discriminant_part hide outer homographs from subsequent ones.
      if List_Length (DPR.L1) > 1 then
         Push_Scope (S, SK_Record, Owner => Nil_Node_Id, Bump_Acc => False);
         Pushed_Tmp := True;
      end if;

      for I in 1 .. List_Length (DPR.L1) loop
         declare
            DS  : constant Node_Id := List_Item (DPR.L1, I);
            DSR : Node_Rec;
            DT  : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (DS) then
               DSR := Get_Node (DS);
               if DSR.Trait_Kind = An_Access_Definition_Trait then
                  if not Is_Limited_Type then
                     Sem_Error
                       (S, DS,
                        "access discriminant is only allowed for a limited type (RM 3.7(9))");
                  end if;
                  if Node_Valid (DSR.C1) then
                     Reject_Formal_Constraint (S, DSR.C1);
                     declare
                        Desig_T : constant Node_Id := Resolve_Subtype_Mark (S, DSR.C1);
                     begin
                        DT := Desig_T;
                     end;
                  end if;
               elsif Node_Valid (DSR.C1) then
                  Reject_Formal_Constraint (S, DSR.C1);
                  DT := Resolve_Subtype_Mark (S, DSR.C1);
                  if Node_Valid (DT)
                    and then not Is_Discrete (DT)
                    and then not Is_Access (DT)
                  then
                     Sem_Error
                       (S, DSR.C1,
                        "discriminant subtype must be a discrete or access type (RM 3.7(9))");
                  end if;
               end if;

               if Node_Valid (DSR.C2) then
                  -- RM 3.7(9), 12.5(3): Generic formal type discriminants cannot have defaults
                  Sem_Error
                    (S, DSR.C2,
                     "discriminant of a generic formal type cannot have a default expression (RM 3.7(9), 12.5)");
               end if;

               DSR.Sem_Type    := DT;
               DSR.Is_Constant := True;
               Set_Node (DS, DSR);

               for J in 1 .. List_Length (DSR.L1) loop
                  declare
                     DN  : constant Node_Id := List_Item (DSR.L1, J);
                     DR  : Node_Rec := Get_Node (DN);
                     Dup : Boolean := False;
                  begin
                     for Prev of Seen_Disc loop
                        if Same_Name (Simple_Name (Prev), Simple_Name (DN)) then
                           Dup := True;
                           exit;
                        end if;
                     end loop;
                     if Dup then
                        Sem_Error
                          (S, DN,
                           "duplicate discriminant '" & Name_Text (Simple_Name (DN))
                           & "' in generic formal type (RM 8.3(26))");
                     else
                        Seen_Disc.Append (DN);
                     end if;
                     DR.Sem_Type    := DT;
                     DR.Sem_Decl    := DS;
                     DR.Is_Constant := True;
                     Set_Node (DN, DR);
                     Add_Owner_Sym (S, Formal_Type, DN, Is_Private => False);
                     if Pushed_Tmp then
                        Enter_Decl (S, DN, Allow_Over => False, Check_Homo => False);
                     end if;
                  end;
               end loop;
            end if;
         end;
      end loop;
      if Pushed_Tmp then
         Pop_Scope (S);
      end if;
   end Analyze_Formal_Discriminants;

   -- Analyze a single generic formal parameter inside SK_Generic
   procedure Analyze_Formal_Item (S : in out Sem_Context; Item : Node_Id) is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Item) then
         return;
      end if;
      Rec := Get_Node (Item);

      if Rec.Elem_Kind = A_Pragma then
         declare
            PName : constant String :=
              (if Rec.Name /= Nil_Name_Id then To_Lower (Name_Text (Rec.Name)) else "");
         begin
            -- RM 10.1.5(7), 6.3.2(2): Library unit pragmas and pragma Inline are
            -- not allowed inside a generic formal part.
            if PName = "inline" or else PName = "pure"
              or else PName = "preelaborate" or else PName = "elaborate_body"
            then
               Sem_Error
                 (S, Item,
                  "pragma '" & PName
                  & "' is not allowed in a generic formal part (RM 10.1.5(7), 6.3.2(2))");
            else
               A95_Sem.Decls.Analyze_Pragma (S, Item);
            end if;
         end;
         return;
      elsif Rec.Elem_Kind = A_Clause then
         A95_Sem.Decls.Analyze_Decl (S, Item, Is_Private => False);
         return;
      elsif Rec.Elem_Kind /= A_Declaration then
         return;
      end if;

      case Rec.Decl_Kind is
         when A_Formal_Object_Declaration =>
            declare
               FT : Node_Id := Nil_Node_Id;
            begin
               if Rec.Mode_Kind = An_Out_Mode then
                  Sem_Error
                    (S, Item,
                     "generic formal object cannot have mode 'out' (RM 12.4(2))");
               end if;
               if Node_Valid (Rec.C1) then
                  Reject_Formal_Constraint (S, Rec.C1);
                  FT := Resolve_Subtype_Mark (S, Rec.C1);
               end if;
               -- RM 12.4(5): Generic formal object of mode 'in' cannot have a limited type
               if Rec.Mode_Kind in A_Default_In_Mode | An_In_Mode
                 and then Node_Valid (FT)
                 and then Is_Limited (FT)
               then
                  Sem_Error
                    (S, Item,
                     "type of generic formal object of mode 'in' must not be limited (RM 12.4(5))");
               end if;
               if Rec.Mode_Kind = An_In_Out_Mode and then Node_Valid (Rec.C2) then
                  Sem_Error
                    (S, Rec.C2,
                     "'in out' generic formal object cannot have a default expression (RM 12.4)");
               elsif Node_Valid (Rec.C2) then
                  declare
                     Def_T : constant Node_Id := Resolve_Expr (S, Rec.C2, Expected_T => FT);
                  begin
                     if Node_Valid (FT) and then Node_Valid (Def_T)
                       and then not Types_Match (S, Def_T, FT)
                     then
                        Sem_Error
                          (S, Rec.C2,
                           "generic formal object default expression type mismatch (RM 12.4)");
                     end if;
                  end;
               end if;

               Rec.Sem_Type    := FT;
               Rec.Is_Constant := (Rec.Mode_Kind in A_Default_In_Mode | An_In_Mode);
               Set_Node (Item, Rec);

               for I in 1 .. List_Length (Rec.L1) loop
                  declare
                     DN : constant Node_Id := List_Item (Rec.L1, I);
                     DR : Node_Rec := Get_Node (DN);
                  begin
                     DR.Sem_Type    := FT;
                     DR.Sem_Decl    := Item;
                     DR.Is_Constant := Rec.Is_Constant;
                     Set_Node (DN, DR);
                     Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
                  end;
               end loop;
            end;

         when A_Formal_Type_Declaration =>
            declare
               Def : constant Node_Id := First_Def_Name (Item);
            begin
               Rec.Sem_Type      := Item;
               Rec.Sem_Base_Type := Item;
               Rec.Sem_Root_Type := Item;
               Rec.Sem_Acc_Level := S.Cur_Acc_Level;
               Set_Node (Item, Rec);

               -- RM 8.2(2), 8.3(16-17): Enter the formal type's defining name before
               -- analyzing its definition so outer homographs are hidden from direct
               -- visibility and illegal self-references can be detected.
               if Node_Valid (Def) then
                  declare
                     DR : Node_Rec := Get_Node (Def);
                  begin
                     DR.Sem_Type := Item;
                     DR.Sem_Decl := Item;
                     Set_Node (Def, DR);
                  end;
                  Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
               end if;

               if Node_Valid (Rec.C2) then
                  declare
                     VR : Node_Rec := Get_Node (Rec.C2);
                  begin
                     case VR.Formal_Type_Kind is
                        when A_Formal_Private_Type_Definition =>
                           Rec.Is_Private  := True;
                           Rec.Is_Limited  := VR.Is_Limited or else Trait_Is_Limited (VR.Trait_Kind);
                           Rec.Is_Abstract := VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind);
                           Analyze_Formal_Discriminants (S, Item, Rec.C1, Rec.Is_Limited);

                        when A_Formal_Tagged_Private_Type_Definition =>
                           Rec.Is_Private  := True;
                           Rec.Is_Tagged   := True;
                           Rec.Is_Limited  := VR.Is_Limited or else Trait_Is_Limited (VR.Trait_Kind);
                           Rec.Is_Abstract := VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind);
                           Analyze_Formal_Discriminants (S, Item, Rec.C1, Rec.Is_Limited);

                        when A_Formal_Derived_Type_Definition =>
                           declare
                              Anc_T            : Node_Id := Nil_Node_Id;
                              Has_With_Private : constant Boolean :=
                                VR.Is_Private or else VR.Trait_Kind in
                                  A_Private_Trait | A_Limited_Private_Trait |
                                  An_Abstract_Private_Trait | An_Abstract_Limited_Private_Trait;
                           begin
                              Rec.Is_Abstract :=
                                VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind);
                              Rec.Is_Private  := Has_With_Private;
                              if Node_Valid (VR.C1) then
                                 Reject_Formal_Constraint (S, VR.C1);
                                 if Get_Node (VR.C1).Def_Kind = A_Subtype_Indication then
                                    Anc_T := Resolve_Subtype_Indication (S, VR.C1);
                                 else
                                    Anc_T := Resolve_Subtype_Mark (S, VR.C1);
                                 end if;
                              end if;
                              if Node_Valid (Anc_T) then
                                 if Base_Type_Decl (Anc_T) = Item then
                                    Sem_Error
                                      (S, VR.C1,
                                       "formal derived type cannot denote itself (RM 8.3(17))");
                                 else
                                    -- RM 12.5.1(5): Ancestor cannot be class-wide; 'with private'
                                    -- iff ancestor is tagged; 'abstract' requires tagged ancestor.
                                    if Is_Class_Wide (Anc_T) then
                                       Sem_Error
                                         (S, VR.C1,
                                          "ancestor of a formal derived type cannot be a class-wide type (RM 12.5.1(5))");
                                    else
                                       if Has_With_Private and then not Is_Tagged (Anc_T) then
                                          Sem_Error
                                            (S, Item,
                                             "'with private' in formal derived type requires a tagged ancestor type (RM 12.5.1(5))");
                                       elsif not Has_With_Private and then Is_Tagged (Anc_T) then
                                          Sem_Error
                                            (S, Item,
                                             "formal derived type with a tagged ancestor requires 'with private' (RM 12.5.1(5))");
                                       end if;
                                       if Rec.Is_Abstract and then not Is_Tagged (Anc_T) then
                                          Sem_Error
                                            (S, Item,
                                             "'abstract' formal derived type requires a tagged ancestor type (RM 12.5.1(5))");
                                       end if;
                                    end if;
                                    Rec.Sem_Root_Type := Root_Type_Decl (Anc_T);
                                    Rec.Is_Tagged     := Is_Tagged (Anc_T);
                                    Rec.Is_Limited    := Is_Limited (Anc_T) or else VR.Is_Limited;
                                    VR.Sem_Type       := Anc_T;
                                    VR.Sem_Root_Type  := Rec.Sem_Root_Type;
                                    Set_Node (Rec.C2, VR);
                                    -- RM 12.5.1(20), 7.3(16): Visible components/discriminants of
                                    -- ancestor (walking past opaque private extensions to their
                                    -- visible ancestor) are inherited by a formal derived type.
                                    declare
                                       Vis_Anc : Node_Id := Anc_T;
                                    begin
                                       for Step in 1 .. 32 loop
                                          exit when not Node_Valid (Vis_Anc);
                                          declare
                                             VB : constant Node_Id := Base_Type_Decl (Vis_Anc);
                                          begin
                                             if not Is_Private_View (Vis_Anc)
                                               or else (Node_Valid (VB)
                                                        and then Can_See_Private_Part
                                                          (S, Get_Node (VB).Parent))
                                             then
                                                Copy_Owner_Syms
                                                  (S, Full_Type_Decl (Vis_Anc), Item, Copy_Priv => True);
                                                exit;
                                             elsif Node_Valid (VB)
                                               and then Get_Node (VB).Decl_Kind =
                                                 A_Private_Extension_Declaration
                                             then
                                                -- Walk up to the private extension's visible ancestor
                                                declare
                                                   Next_Anc : Node_Id := Nil_Node_Id;
                                                   VDef     : constant Node_Id := Get_Node (VB).C2;
                                                begin
                                                   if Node_Valid (VDef) then
                                                      Next_Anc := Get_Node (VDef).Sem_Type;
                                                   end if;
                                                   exit when not Node_Valid (Next_Anc)
                                                     or else Next_Anc = Vis_Anc;
                                                   Vis_Anc := Next_Anc;
                                                end;
                                             else
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                    end;
                                 end if;
                              end if;
                              Analyze_Formal_Discriminants (S, Item, Rec.C1, Rec.Is_Limited);
                           end;

                        when A_Formal_Discrete_Type_Definition |
                             A_Formal_Signed_Integer_Type_Definition |
                             A_Formal_Modular_Type_Definition |
                             A_Formal_Floating_Point_Definition |
                             A_Formal_Ordinary_Fixed_Point_Definition =>
                           if Node_Valid (Rec.C1) then
                              Sem_Error
                                (S, Rec.C1,
                                 "discriminant part not allowed on formal scalar type (RM 12.5(2))");
                           end if;

                        when A_Formal_Decimal_Fixed_Point_Definition =>
                           if Node_Valid (Rec.C1) then
                              Sem_Error
                                (S, Rec.C1,
                                 "discriminant part not allowed on formal scalar type (RM 12.5(2))");
                           end if;
                           declare
                              Info : Sem_Info_Rec := Get_Sem (S, Item);
                           begin
                              Info.Is_Decimal := True;
                              Put_Sem (S, Item, Info);
                           end;

                        when A_Formal_Unconstrained_Array_Definition |
                             A_Formal_Constrained_Array_Definition =>
                           if Node_Valid (Rec.C1) then
                              Sem_Error
                                (S, Rec.C1,
                                 "discriminant part not allowed on formal array type (RM 12.5(2))");
                           end if;
                           if Node_Valid (VR.C1) then
                              declare
                                 CDR    : Node_Rec := Get_Node (VR.C1);
                                 Comp_T : Node_Id  := Nil_Node_Id;
                              begin
                                 if CDR.Def_Kind = A_Component_Definition
                                   and then Node_Valid (CDR.C1)
                                 then
                                    Reject_Formal_Constraint (S, CDR.C1);
                                    Comp_T := Resolve_Subtype_Indication (S, CDR.C1);
                                    CDR.Sem_Type := Comp_T;
                                    Set_Node (VR.C1, CDR);
                                 else
                                    Reject_Formal_Constraint (S, VR.C1);
                                    Comp_T := Resolve_Subtype_Indication (S, VR.C1);
                                 end if;
                                 if Node_Valid (Comp_T) then
                                    if Base_Type_Decl (Comp_T) = Item then
                                       Sem_Error
                                         (S, VR.C1,
                                          "formal array type cannot have itself as component subtype (RM 8.3(17))");
                                    elsif Is_Indefinite (Comp_T) then
                                       Sem_Error
                                         (S, VR.C1,
                                          "formal array component subtype must be definite (RM 3.6(11), 12.5.3)");
                                    end if;
                                 end if;
                                 VR.Sem_Type := Comp_T;
                                 Set_Node (Rec.C2, VR);
                              end;
                           end if;
                           for I in 1 .. List_Length (VR.L1) loop
                              declare
                                 Idx_N : constant Node_Id := List_Item (VR.L1, I);
                                 Idx_T : Node_Id := Nil_Node_Id;
                              begin
                                 if Node_Valid (Idx_N) then
                                    if VR.Formal_Type_Kind =
                                      A_Formal_Unconstrained_Array_Definition
                                    then
                                       Idx_T := Resolve_Subtype_Mark (S, Idx_N);
                                    else
                                       -- RM 12.5.3(3): formal constrained array index must be a subtype_mark
                                       declare
                                          INR : constant Node_Rec := Get_Node (Idx_N);
                                       begin
                                          if INR.Elem_Kind = A_Definition
                                            and then INR.Def_Kind in
                                              A_Discrete_Subtype_Definition | A_Discrete_Range
                                            and then (INR.Disc_Range_Kind in
                                                        A_Discrete_Simple_Expression_Range |
                                                        A_Discrete_Range_Attribute_Reference
                                                      or else (INR.Disc_Range_Kind =
                                                                 A_Discrete_Subtype_Indication
                                                               and then Node_Valid (INR.C2)))
                                          then
                                             Sem_Error
                                               (S, Idx_N,
                                                "formal constrained array index must be a subtype mark without explicit range constraint (RM 12.5.3(3))");
                                          end if;
                                       end;
                                       Idx_T := Resolve_Range (S, Idx_N);
                                    end if;
                                    if Node_Valid (Idx_T) then
                                       declare
                                          INR : Node_Rec := Get_Node (Idx_N);
                                       begin
                                          INR.Sem_Type := Idx_T;
                                          Set_Node (Idx_N, INR);
                                       end;
                                       if Base_Type_Decl (Idx_T) = Item then
                                          Sem_Error
                                            (S, Idx_N,
                                             "formal array type cannot use itself as index subtype (RM 8.3(17))");
                                       elsif not Is_Discrete (Idx_T) then
                                          Sem_Error
                                            (S, Idx_N,
                                             "formal array index subtype must be discrete (RM 12.5.3)");
                                       end if;
                                    end if;
                                 end if;
                              end;
                           end loop;

                        when A_Formal_Access_Type_Definition =>
                           if Node_Valid (Rec.C1) then
                              Sem_Error
                                (S, Rec.C1,
                                 "discriminant part not allowed on formal access type (RM 12.5(2))");
                           end if;
                           if VR.Access_Type_Kind in Access_To_Object_Definition then
                              if Node_Valid (VR.C1) then
                                 Reject_Formal_Constraint (S, VR.C1);
                                 VR.Sem_Type := Resolve_Subtype_Indication (S, VR.C1);
                                 Set_Node (Rec.C2, VR);
                                 if Node_Valid (VR.Sem_Type) then
                                    if Base_Type_Decl (VR.Sem_Type) = Item then
                                       Sem_Error
                                         (S, VR.C1,
                                          "formal access type cannot designate itself (RM 8.3(17))");
                                    else
                                       declare
                                          DF : constant Node_Id := Full_Type_Decl (VR.Sem_Type);
                                       begin
                                          if Node_Valid (DF)
                                            and then Get_Node (DF).Decl_Kind in
                                              An_Incomplete_Type_Declaration
                                              | A_Private_Type_Declaration
                                              | A_Private_Extension_Declaration
                                            and then not Node_Valid (Get_Node (DF).Sem_Body)
                                          then
                                             Sem_Error
                                               (S, VR.C1,
                                                "designated subtype of formal access type cannot be an uncompleted private or incomplete type (RM 3.10.1, 12.5.4)");
                                          end if;
                                       end;
                                    end if;
                                 end if;
                              end if;
                              Rec.Is_All      := (VR.Access_Type_Kind = An_Access_To_Variable);
                              Rec.Is_Constant := (VR.Access_Type_Kind = An_Access_To_Constant);
                           elsif VR.Access_Type_Kind in Access_To_Subprogram_Definition then
                              declare
                                 Is_F : constant Boolean :=
                                   VR.Access_Type_Kind in
                                     An_Access_To_Function | An_Access_To_Protected_Function;
                              begin
                                 Analyze_Generic_Params (S, VR.L1, Is_Function => Is_F);
                                 if Is_F and then Node_Valid (VR.C3) then
                                    VR.Sem_Type := Resolve_Subtype_Mark (S, VR.C3);
                                    Set_Node (Rec.C2, VR);
                                 end if;
                              end;
                           end if;

                        when Not_A_Formal_Type_Definition =>
                           null;
                     end case;
                  end;
               end if;

               Set_Node (Item, Rec);

               -- Inherit primitives for formal derived types
               if Node_Valid (Rec.C2)
                 and then Get_Node (Rec.C2).Formal_Type_Kind = A_Formal_Derived_Type_Definition
                 and then Node_Valid (Get_Node (Rec.C2).Sem_Type)
               then
                  Inherit_Primitives (S, Item, Get_Node (Rec.C2).Sem_Type);
               end if;

               Create_Predefined_Ops (S, Item);
            end;

         when A_Formal_Procedure_Declaration | A_Formal_Function_Declaration =>
            declare
               Is_Func : constant Boolean := (Rec.Decl_Kind = A_Formal_Function_Declaration);
               Def     : constant Node_Id := First_Def_Name (Item);
               Ret_T   : Node_Id := Nil_Node_Id;
            begin
               Analyze_Generic_Params (S, Rec.L2, Is_Function => Is_Func);
               if Is_Func and then Node_Valid (Rec.C1) then
                  Ret_T := Resolve_Subtype_Mark (S, Rec.C1);
               end if;
               Rec.Sem_Type := Ret_T;
               Set_Node (Item, Rec);

               -- RM 6.6(6): explicit declaration of "/=" returning Standard.Boolean is illegal
               if Is_Func
                 and then Node_Valid (Def)
                 and then Get_Node (Def).Def_Name_Kind = A_Defining_Operator_Symbol
                 and then To_Lower (Name_Text (Get_Node (Def).Name)) = """/="""
                 and then Node_Valid (Ret_T)
                 and then Node_Valid (S.Std.Boolean_Decl)
                 and then Base_Type_Decl (Ret_T) = Base_Type_Decl (S.Std.Boolean_Decl)
               then
                  Sem_Error
                    (S, Item,
                     "explicit formal declaration of ""/="" returning Boolean is illegal (RM 6.6(6))");
               end if;

               if Rec.Default_Kind = A_Name_Default and then Node_Valid (Rec.C2) then
                  declare
                     Empty_Map : Node_Node_Maps.Map;
                     Pfx_T     : Node_Id := Nil_Node_Id;
                  begin
                     if Get_Node (Rec.C2).Elem_Kind = An_Expression
                       and then Get_Node (Rec.C2).Expr_Kind = An_Attribute_Reference
                     then
                        if Attr_Subp_Matches_Formal
                             (S, Item, Rec.C2, Empty_Map, Apply_Sub => False, Out_Pfx_T => Pfx_T)
                        then
                           declare
                              DR : Node_Rec := Get_Node (Rec.C2);
                           begin
                              DR.Sem_Decl := Pfx_T;
                              DR.Sem_Type := Pfx_T;
                              Set_Node (Rec.C2, DR);
                           end;
                        else
                           Sem_Error
                             (S, Rec.C2,
                              "no matching subprogram for formal subprogram default (RM 12.6(10))");
                        end if;
                     else
                        declare
                           Cands     : constant Node_Vecs.Vector :=
                             Resolve_Name_Candidates (S, Rec.C2);
                           Matched_C : Node_Id := Nil_Node_Id;
                           Matched_D : Node_Id := Nil_Node_Id;
                           Match_Cnt : Natural := 0;
                           Type_Cnt  : Natural := 0;
                           First_TC  : Node_Id := Nil_Node_Id;
                        begin
                           for C of Cands loop
                              declare
                                 CD : constant Node_Id := Decl_Of_Def_Name (C);
                              begin
                                 if Node_Valid (CD)
                                   and then Subp_Matches_Formal
                                     (S, Item, CD, Empty_Map, Check_Mode => False)
                                 then
                                    if CD /= First_TC
                                      and then (not Node_Valid (First_TC)
                                                or else (Get_Node (CD).Sem_Decl /= First_TC
                                                         and then Get_Node (First_TC).Sem_Decl /= CD))
                                    then
                                       Type_Cnt := Type_Cnt + 1;
                                       if Type_Cnt = 1 then
                                          First_TC := CD;
                                       end if;
                                    end if;
                                 end if;
                                 if Node_Valid (CD)
                                   and then Subp_Matches_Formal (S, Item, CD, Empty_Map)
                                 then
                                    if CD /= Matched_D
                                      and then (not Node_Valid (Matched_D)
                                                or else (Get_Node (CD).Sem_Decl /= Matched_D
                                                         and then Get_Node (Matched_D).Sem_Decl /= CD))
                                    then
                                       Match_Cnt := Match_Cnt + 1;
                                       if Match_Cnt = 1 then
                                          Matched_C := C;
                                          Matched_D := CD;
                                       end if;
                                    end if;
                                 end if;
                              end;
                           end loop;
                           if Type_Cnt > 1 then
                              Match_Cnt := Type_Cnt;
                           end if;

                           if Match_Cnt > 1 then
                              Sem_Error
                                (S, Rec.C2,
                                 "ambiguous default subprogram for formal subprogram (RM 12.6(10))");
                           elsif Node_Valid (Matched_D) then
                              declare
                                 DR : Node_Rec := Get_Node (Rec.C2);
                              begin
                                 DR.Sem_Def  := Matched_C;
                                 DR.Sem_Decl := Matched_D;
                                 Set_Node (Rec.C2, DR);
                                 if DR.Expr_Kind = A_Selected_Component and then Node_Valid (DR.C2) then
                                    declare
                                       SR : Node_Rec := Get_Node (DR.C2);
                                    begin
                                       SR.Sem_Def  := Matched_C;
                                       SR.Sem_Decl := Matched_D;
                                       Set_Node (DR.C2, SR);
                                    end;
                                 end if;
                              end;
                           else
                              Sem_Error
                                (S, Rec.C2,
                                 "no matching subprogram for formal subprogram default (RM 12.6(10))");
                           end if;
                        end;
                     end if;
                  end;
               end if;

               if Node_Valid (Def) then
                  Enter_Decl (S, Def, Allow_Over => True, Check_Homo => True);
               end if;
               if Is_Func then
                  declare
                     Neq_Def : Node_Id;
                  begin
                     A95_Sem.Decls.Synthesize_Implicit_Neq
                       (S, Item, Neq_Def, Allow_Implicit => True);
                     pragma Unreferenced (Neq_Def);
                  end;
               end if;
            end;

         when A_Formal_Package_Declaration | A_Formal_Package_Declaration_With_Box =>
            declare
               Def          : constant Node_Id := First_Def_Name (Item);
               Cands        : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C1);
               Gen_P        : Node_Id := Nil_Node_Id;
               Inst_Par_Pkg : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Rec.C1) and then Get_Node (Rec.C1).Expr_Kind = A_Selected_Component
                 and then Node_Valid (Get_Node (Rec.C1).C1)
               then
                  for PC of Resolve_Name_Candidates (S, Get_Node (Rec.C1).C1) loop
                     declare
                        PD : constant Node_Id := Unwind_Package_Renaming (Decl_Of_Def_Name (PC));
                     begin
                        if Node_Valid (PD)
                          and then Get_Node (PD).Decl_Kind in
                            A_Package_Instantiation
                            | A_Formal_Package_Declaration
                            | A_Formal_Package_Declaration_With_Box
                        then
                           Inst_Par_Pkg := PD;
                           exit;
                        end if;
                     end;
                  end loop;
               end if;

               for C of Cands loop
                  declare
                     CD : constant Node_Id := Unwind_Generic_Renaming (Decl_Of_Def_Name (C));
                  begin
                     if Node_Valid (CD)
                       and then Get_Node (CD).Decl_Kind = A_Generic_Package_Declaration
                     then
                        Gen_P := CD;
                        declare
                           CR : Node_Rec := Get_Node (Rec.C1);
                        begin
                           CR.Sem_Def  := C;
                           CR.Sem_Decl := CD;
                           Set_Node (Rec.C1, CR);
                        end;
                        exit;
                     end if;
                  end;
               end loop;

               if not Node_Valid (Gen_P) then
                  Sem_Error
                    (S, Rec.C1,
                     "formal package must name a generic package (RM 12.7)");
               elsif Rec.Decl_Kind = A_Formal_Package_Declaration
                 or else Node_Valid (Inst_Par_Pkg)
               then
                  Instantiate_Formal_Package_Spec (S, Item, Gen_P, Inst_Par_Pkg);
               else
                  Rec.Sem_Decl := Gen_P;
                  Set_Node (Item, Rec);
                  -- Expose template's visible symbols for Formal_Pkg.X references inside generic
                  Copy_Owner_Syms (S, Gen_P, Item, Copy_Priv => False);
                  -- RM 12.7(10): A formal package with (<>) also exposes the template's
                  -- generic formal parameters as visible declarations of the formal package.
                  for FI in 1 .. List_Length (Get_Node (Gen_P).L5) loop
                     declare
                        FD : constant Node_Id := List_Item (Get_Node (Gen_P).L5, FI);
                     begin
                        if Node_Valid (FD) then
                           if List_Length (Get_Node (FD).L1) > 0 then
                              for DI in 1 .. List_Length (Get_Node (FD).L1) loop
                                 Add_Owner_Sym
                                   (S, Item, List_Item (Get_Node (FD).L1, DI), Is_Private => False);
                              end loop;
                           else
                              declare
                                 FN : constant Node_Id := First_Def_Name (FD);
                              begin
                                 if Node_Valid (FN) then
                                    Add_Owner_Sym (S, Item, FN, Is_Private => False);
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end loop;
               end if;

               if Node_Valid (Def) then
                  Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
               end if;
            end;

         when others =>
            null;
      end case;
   end Analyze_Formal_Item;

   -- Validate actual type against formal type declaration (RM 12.5)
   procedure Validate_Formal_Type_Actual
     (S          : in out Sem_Context;
      Formal_D   : Node_Id;
      Act_Node   : Node_Id;
      Act_T      : Node_Id;
      Actual_Map : Node_Node_Maps.Map)
   is
      FR : constant Node_Rec := Get_Node (Formal_D);
      VR : Node_Rec;

      -- RM 12.5.3(5, 7): Shared formal array component subtype & aliased check
      procedure Check_Formal_Array_Component is
         Exp_Comp    : constant Node_Id := Subst_Type (VR.Sem_Type, Actual_Map);
         Act_Comp    : constant Node_Id := Array_Component_Type (Act_T);
         Act_Arr_Def : constant Node_Id := Find_Array_Def (Act_T);
         F_Aliased   : constant Boolean :=
           Node_Valid (VR.C1)
           and then (Get_Node (VR.C1).Is_Aliased
                     or else Get_Node (VR.C1).Trait_Kind = An_Aliased_Trait);
         A_Aliased   : constant Boolean :=
           Node_Valid (Act_Arr_Def)
           and then Node_Valid (Get_Node (Act_Arr_Def).C1)
           and then (Get_Node (Get_Node (Act_Arr_Def).C1).Is_Aliased
                     or else Get_Node (Get_Node (Act_Arr_Def).C1).Trait_Kind =
                       An_Aliased_Trait);
      begin
         if F_Aliased and then not A_Aliased then
            Sem_Error
              (S, Act_Node,
               "actual array type must have aliased components to match formal array type (RM 12.5.3(5))");
         end if;
         if Node_Valid (Exp_Comp) and then Node_Valid (Act_Comp)
           and then not Subtypes_Statically_Match (S, Act_Comp, Exp_Comp)
         then
            Sem_Error
              (S, Act_Node,
               "actual array component subtype does not statically match formal component subtype (RM 12.5.3(7))");
         end if;
      end Check_Formal_Array_Component;
   begin
      if not Node_Valid (Act_T) then
         Sem_Error (S, Act_Node, "generic actual for formal type must be a valid subtype mark");
         return;
      end if;

      -- RM 3.10.1(5-10), 12.5(8): An uncompleted incomplete type cannot be
      -- passed as a generic actual parameter.
      if Is_Incomplete (Act_T) then
         Sem_Error
           (S, Act_Node,
            "uncompleted incomplete type cannot be used as generic actual type (RM 3.10.1)");
         return;
      end if;

      -- RM 13.14(10,16): Instantiation freezes actual subtype mark (and its
      -- component subtypes), rejecting uncompleted private types before completion.
      Freeze_Type (S, Act_T, Act_Node);

      if not Node_Valid (FR.C2) then
         return;
      end if;
      VR := Get_Node (FR.C2);

      case VR.Formal_Type_Kind is
         when A_Formal_Private_Type_Definition | A_Formal_Tagged_Private_Type_Definition =>
            if VR.Formal_Type_Kind = A_Formal_Tagged_Private_Type_Definition
              and then (not Is_Tagged (Act_T) or else Is_Class_Wide (Act_T))
            then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal tagged private type must be a specific tagged type (RM 12.5.1)");
            end if;
            if not FR.Is_Limited and then Is_Limited_In_View (S, Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "limited actual type cannot match non-limited formal private type (RM 12.5.1(6))");
            end if;
            if not FR.Is_Abstract and then Is_Abstract_Type (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "abstract actual type cannot match non-abstract formal type (RM 12.5.1(5))");
            end if;
            -- Definite check when formal has no discriminant part (RM 12.5.1(6))
            if not Node_Valid (FR.C1) and then Is_Indefinite (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "indefinite actual subtype requires formal type with discriminant part (RM 12.5.1(6))");
            end if;
            -- RM 12.5.1(7): Known discriminant part on formal private type requires
            -- unconstrained actual with matching number and statically matching discriminant subtypes
            if Node_Valid (FR.C1)
              and then Get_Node (FR.C1).Def_Kind = A_Known_Discriminant_Part
            then
               declare
                  function Collect_Disc_Types
                    (DP       : Node_Id;
                     Do_Subst : Boolean) return Node_Vecs.Vector
                  is
                     Res : Node_Vecs.Vector;
                  begin
                     if not Node_Valid (DP)
                       or else Get_Node (DP).Def_Kind /= A_Known_Discriminant_Part
                     then
                        return Res;
                     end if;
                     for I in 1 .. List_Length (Get_Node (DP).L1) loop
                        declare
                           DS  : constant Node_Id  := List_Item (Get_Node (DP).L1, I);
                           DSR : constant Node_Rec := Get_Node (DS);
                           DT  : Node_Id := DSR.Sem_Type;
                        begin
                           if Do_Subst then
                              DT := Subst_Type (DT, Actual_Map);
                           end if;
                           for J in 1 .. List_Length (DSR.L1) loop
                              Res.Append (DT);
                           end loop;
                        end;
                     end loop;
                     return Res;
                  end Collect_Disc_Types;

                  function Find_Actual_Disc_Part (T : Node_Id) return Node_Id is
                     Cur : Node_Id := T;
                  begin
                     for Step in 1 .. 32 loop
                        exit when not Node_Valid (Cur);
                        declare
                           CR : constant Node_Rec := Get_Node (Cur);
                        begin
                           if Node_Valid (CR.C1)
                             and then Get_Node (CR.C1).Def_Kind = A_Known_Discriminant_Part
                           then
                              return CR.C1;
                           end if;
                           if CR.Decl_Kind = A_Subtype_Declaration then
                              if Node_Valid (CR.C2)
                                and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (CR.C2).C2)
                              then
                                 -- Constrained subtype hides discriminants
                                 return Nil_Node_Id;
                              end if;
                              declare
                                 Next : constant Node_Id := Base_Type_Decl (Cur);
                              begin
                                 exit when not Node_Valid (Next) or else Next = Cur;
                                 Cur := Next;
                              end;
                           elsif CR.Decl_Kind = An_Ordinary_Type_Declaration
                             and then Node_Valid (CR.C2)
                             and then Get_Node (CR.C2).Type_Kind in
                               A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                           then
                              if Node_Valid (Get_Node (CR.C2).C1)
                                and then Get_Node (Get_Node (CR.C2).C1).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (Get_Node (CR.C2).C1).C2)
                              then
                                 -- Derived type constrained its parent's discriminants
                                 return Nil_Node_Id;
                              end if;
                              declare
                                 Par : constant Node_Id := Get_Node (CR.C2).Sem_Type;
                              begin
                                 exit when not Node_Valid (Par) or else Par = Cur;
                                 Cur := Par;
                              end;
                           elsif CR.Decl_Kind in
                             A_Private_Type_Declaration | A_Private_Extension_Declaration
                           then
                              declare
                                 Full : constant Node_Id := Full_Type_Decl (Cur);
                              begin
                                 exit when not Node_Valid (Full) or else Full = Cur;
                                 Cur := Full;
                              end;
                           else
                              exit;
                           end if;
                        end;
                     end loop;
                     return Nil_Node_Id;
                  end Find_Actual_Disc_Part;

                  F_Discs : constant Node_Vecs.Vector :=
                    Collect_Disc_Types (FR.C1, Do_Subst => True);
                  Act_DP  : constant Node_Id := Find_Actual_Disc_Part (Act_T);
                  A_Discs : constant Node_Vecs.Vector :=
                    Collect_Disc_Types (Act_DP, Do_Subst => False);
               begin
                  if not Is_Unconstrained (Act_T) then
                     Sem_Error
                       (S, Act_Node,
                        "actual for formal type with known discriminant part must be unconstrained (RM 12.5.1(7))");
                  elsif Natural (F_Discs.Length) /= Natural (A_Discs.Length) then
                     Sem_Error
                       (S, Act_Node,
                        "actual type discriminant count does not match formal type (RM 12.5.1(7))");
                  else
                     for DI in 1 .. Natural (F_Discs.Length) loop
                        if Node_Valid (F_Discs.Element (DI))
                          and then Node_Valid (A_Discs.Element (DI))
                          and then not Subtypes_Statically_Match
                            (S, A_Discs.Element (DI), F_Discs.Element (DI))
                        then
                           Sem_Error
                             (S, Act_Node,
                              "actual discriminant subtype does not statically match formal discriminant subtype (RM 12.5.1(7))");
                           exit;
                        end if;
                     end loop;
                  end if;
               end;
            end if;

         when A_Formal_Derived_Type_Definition =>
            declare
               Anc_T : constant Node_Id := Subst_Type (VR.Sem_Type, Actual_Map);
            begin
               if Is_Tagged (Formal_D)
                 and then not Is_Indefinite (Formal_D)
                 and then Is_Class_Wide (Act_T)
               then
                  Sem_Error
                    (S, Act_Node,
                     "actual for definite formal tagged derived type cannot be a class-wide type (RM 12.5.1(5))");
               elsif Node_Valid (Anc_T)
                 and then not Is_Ancestor_Of (Anc_T, Act_T)
                 and then Base_Type_Decl (Act_T) /= Base_Type_Decl (Anc_T)
               then
                  Sem_Error
                    (S, Act_Node,
                     "actual type must be a descendant of formal derived ancestor type (RM 12.5.1)");
               end if;
               if not FR.Is_Abstract and then Is_Abstract_Type (Act_T) then
                  Sem_Error
                    (S, Act_Node,
                     "abstract actual type cannot match non-abstract formal derived type (RM 12.5.1)");
               end if;
               -- RM 12.5.1(6): Definite formal derived subtype requires definite actual
               -- (if the formal derived type has an indefinite ancestor subtype, it is
               -- itself indefinite and accepts indefinite actuals).
               if not Node_Valid (FR.C1)
                 and then not (Node_Valid (Anc_T) and then Is_Indefinite (Anc_T))
                 and then Is_Indefinite (Act_T)
               then
                  Sem_Error
                    (S, Act_Node,
                     "indefinite actual subtype cannot match definite formal derived type (RM 12.5.1(6))");
               end if;
               -- RM 12.5.1(7): Formal derived type with no discriminant part:
               -- unconstrained ancestor -> actual must be unconstrained;
               -- constrained composite ancestor -> actual must be constrained;
               -- constrained scalar ancestor -> actual bounds must be statically compatible.
               if not Node_Valid (FR.C1) and then Node_Valid (Anc_T) then
                  if Is_Unconstrained (Anc_T) and then not Is_Unconstrained (Act_T) then
                     Sem_Error
                       (S, Act_Node,
                        "actual for formal derived type with unconstrained ancestor must be unconstrained (RM 12.5.1(7))");
                  elsif Is_Composite (Anc_T)
                    and then not Is_Unconstrained (Anc_T)
                    and then Is_Unconstrained (Act_T)
                  then
                     Sem_Error
                       (S, Act_Node,
                        "actual for formal derived type with constrained composite ancestor must be constrained (RM 12.5.1(7))");
                  elsif Is_Scalar (Anc_T) and then Is_Scalar (Act_T)
                    and then Has_Sem (Anc_T) and then Has_Sem (Act_T)
                  then
                     declare
                        AI : constant Sem_Info_Rec := Get_Sem (S, Anc_T);
                        TI : constant Sem_Info_Rec := Get_Sem (S, Act_T);
                     begin
                        if AI.Has_Static_Lo and then AI.Has_Static_Hi
                          and then TI.Has_Static_Lo and then TI.Has_Static_Hi
                        then
                           if AI.Static_Lo.Kind = SV_Int and then TI.Static_Lo.Kind = SV_Int
                             and then TI.Static_Lo.Int_Val <= TI.Static_Hi.Int_Val
                             and then (TI.Static_Lo.Int_Val < AI.Static_Lo.Int_Val
                                       or else TI.Static_Hi.Int_Val > AI.Static_Hi.Int_Val)
                           then
                              Sem_Error
                                (S, Act_Node,
                                 "actual scalar subtype is not statically compatible with formal derived ancestor (RM 12.5.1(7), 4.9.1(4))");
                           elsif AI.Static_Lo.Kind = SV_Real and then TI.Static_Lo.Kind = SV_Real
                             and then TI.Static_Lo.Real_Val <= TI.Static_Hi.Real_Val
                             and then (TI.Static_Lo.Real_Val < AI.Static_Lo.Real_Val
                                       or else TI.Static_Hi.Real_Val > AI.Static_Hi.Real_Val)
                           then
                              Sem_Error
                                (S, Act_Node,
                                 "actual scalar subtype is not statically compatible with formal derived ancestor (RM 12.5.1(7), 4.9.1(4))");
                           elsif AI.Static_Lo.Kind = SV_Enum and then TI.Static_Lo.Kind = SV_Enum
                             and then TI.Static_Lo.Enum_Pos <= TI.Static_Hi.Enum_Pos
                             and then (TI.Static_Lo.Enum_Pos < AI.Static_Lo.Enum_Pos
                                       or else TI.Static_Hi.Enum_Pos > AI.Static_Hi.Enum_Pos)
                           then
                              Sem_Error
                                (S, Act_Node,
                                 "actual scalar subtype is not statically compatible with formal derived ancestor (RM 12.5.1(7), 4.9.1(4))");
                           end if;
                        end if;
                     end;
                  end if;
               end if;
            end;

         when A_Formal_Discrete_Type_Definition =>
            if not Is_Discrete (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal discrete type (<>) must be a discrete type (RM 12.5.2)");
            end if;

         when A_Formal_Signed_Integer_Type_Definition =>
            if not Is_Signed_Integer (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal signed integer type (range <>) must be a signed integer type (RM 12.5.2)");
            end if;

         when A_Formal_Modular_Type_Definition =>
            if not Is_Modular_Integer (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal modular type (mod <>) must be a modular integer type (RM 12.5.2)");
            end if;

         when A_Formal_Floating_Point_Definition =>
            if not Is_Floating_Point (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal floating-point type (digits <>) must be a floating-point type (RM 12.5.2)");
            end if;

         when A_Formal_Ordinary_Fixed_Point_Definition =>
            if not Is_Fixed_Point (Act_T) or else Is_Decimal_Fixed (S, Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal ordinary fixed-point type (delta <>) must be an ordinary fixed-point type (RM 12.5.2)");
            end if;

         when A_Formal_Decimal_Fixed_Point_Definition =>
            if not Is_Decimal_Fixed (S, Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal decimal fixed-point type (delta <> digits <>) must be a decimal fixed-point type (RM 12.5.2)");
            end if;

         when A_Formal_Unconstrained_Array_Definition =>
            if not Is_Array (Act_T) or else not Is_Unconstrained (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal unconstrained array type must be an unconstrained array type (RM 12.5.3)");
            elsif Array_Dimensions (Act_T) /= List_Length (VR.L1) then
               Sem_Error
                 (S, Act_Node,
                  "actual array type dimensionality does not match formal array type (RM 12.5.3)");
            else
               -- RM 12.5.3(5): unconstrained array index subtypes must have the same base type
               for D in 1 .. List_Length (VR.L1) loop
                  declare
                     F_Idx_N : constant Node_Id := List_Item (VR.L1, D);
                     F_Idx_T : Node_Id := Nil_Node_Id;
                     Exp_Idx : Node_Id;
                     Act_Idx : constant Node_Id := Array_Index_Type (Act_T, D);
                  begin
                     if Node_Valid (F_Idx_N) then
                        F_Idx_T := Get_Node (F_Idx_N).Sem_Type;
                        if not Node_Valid (F_Idx_T) then
                           F_Idx_T := Get_Node (F_Idx_N).Sem_Decl;
                        end if;
                        if not Node_Valid (F_Idx_T) and then Node_Valid (Get_Node (F_Idx_N).C1) then
                           F_Idx_T := Get_Node (Get_Node (F_Idx_N).C1).Sem_Type;
                        end if;
                     end if;
                     Exp_Idx := Subst_Type (F_Idx_T, Actual_Map);
                     if Node_Valid (Exp_Idx) and then Node_Valid (Act_Idx)
                       and then Base_Type_Decl (Exp_Idx) /= Base_Type_Decl (Act_Idx)
                     then
                        Sem_Error
                          (S, Act_Node,
                           "actual array index type does not match formal array index type (RM 12.5.3(5))");
                     end if;
                  end;
               end loop;

               Check_Formal_Array_Component;
            end if;

         when A_Formal_Constrained_Array_Definition =>
            if not Is_Array (Act_T) or else Is_Unconstrained (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal constrained array type must be a constrained array type (RM 12.5.3)");
            elsif Array_Dimensions (Act_T) /= List_Length (VR.L1) then
               Sem_Error
                 (S, Act_Node,
                  "actual array type dimensionality does not match formal array type (RM 12.5.3)");
            else
               -- RM 12.5.3(5): constrained array index subtypes must statically match
               declare
                  Act_Constr : Node_Id := Nil_Node_Id;
                  Act_Arr_D  : constant Node_Id := Find_Array_Def (Act_T);
               begin
                  if Get_Node (Act_T).Decl_Kind = A_Subtype_Declaration
                    and then Node_Valid (Get_Node (Act_T).C2)
                    and then Get_Node (Get_Node (Act_T).C2).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Get_Node (Act_T).C2).C2)
                    and then Get_Node (Get_Node (Get_Node (Act_T).C2).C2).Constraint_Kind =
                      An_Index_Constraint
                  then
                     Act_Constr := Get_Node (Get_Node (Act_T).C2).C2;
                  end if;

                  for D in 1 .. List_Length (VR.L1) loop
                     declare
                        F_Idx_N : constant Node_Id := List_Item (VR.L1, D);
                        F_Idx_T : Node_Id := Nil_Node_Id;
                        Exp_Idx : Node_Id;
                        Act_Idx : constant Node_Id := Array_Index_Type (Act_T, D);
                        Act_Rng : Node_Id := Nil_Node_Id;
                     begin
                        if Node_Valid (F_Idx_N) then
                           F_Idx_T := Get_Node (F_Idx_N).Sem_Type;
                           if not Node_Valid (F_Idx_T) and then Node_Valid (Get_Node (F_Idx_N).C1) then
                              F_Idx_T := Get_Node (Get_Node (F_Idx_N).C1).Sem_Type;
                              if not Node_Valid (F_Idx_T) then
                                 F_Idx_T := Get_Node (Get_Node (F_Idx_N).C1).Sem_Decl;
                              end if;
                           end if;
                        end if;
                        Exp_Idx := Subst_Type (F_Idx_T, Actual_Map);

                        if Node_Valid (Act_Constr)
                          and then D <= List_Length (Get_Node (Act_Constr).L1)
                        then
                           Act_Rng := List_Item (Get_Node (Act_Constr).L1, D);
                        elsif Node_Valid (Act_Arr_D)
                          and then D <= List_Length (Get_Node (Act_Arr_D).L1)
                        then
                           Act_Rng := List_Item (Get_Node (Act_Arr_D).L1, D);
                        end if;

                        if Node_Valid (Exp_Idx) and then Node_Valid (Act_Idx) then
                           if Base_Type_Decl (Exp_Idx) /= Base_Type_Decl (Act_Idx) then
                              Sem_Error
                                (S, Act_Node,
                                 "actual array index type does not match formal array index type (RM 12.5.3(5))");
                           elsif Has_Sem (Exp_Idx)
                             and then Get_Sem (S, Exp_Idx).Has_Static_Lo
                             and then Get_Sem (S, Exp_Idx).Has_Static_Hi
                           then
                              declare
                                 Exp_Info : constant Sem_Info_Rec := Get_Sem (S, Exp_Idx);
                                 Matched_Idx : Boolean := True;
                              begin
                                 if Node_Valid (Act_Rng) then
                                    declare
                                       ARR : constant Node_Rec := Get_Node (Act_Rng);
                                    begin
                                       if ARR.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                                         and then ARR.Disc_Range_Kind =
                                           A_Discrete_Simple_Expression_Range
                                       then
                                          declare
                                             Lo_V : constant Static_Val := Eval_Static (S, ARR.C1);
                                             Hi_V : constant Static_Val := Eval_Static (S, ARR.C2);
                                          begin
                                             if Lo_V.Kind /= SV_None and then Hi_V.Kind /= SV_None then
                                                Matched_Idx :=
                                                  Static_Vals_Equal (Lo_V, Exp_Info.Static_Lo)
                                                  and then Static_Vals_Equal (Hi_V, Exp_Info.Static_Hi);
                                             end if;
                                          end;
                                       elsif ARR.Def_Kind in A_Discrete_Subtype_Definition | A_Discrete_Range
                                         and then ARR.Disc_Range_Kind =
                                           A_Discrete_Subtype_Indication
                                         and then Node_Valid (ARR.C2)
                                         and then Get_Node (ARR.C2).Constraint_Kind =
                                           A_Simple_Expression_Range
                                       then
                                          declare
                                             CR   : constant Node_Rec := Get_Node (ARR.C2);
                                             Lo_V : constant Static_Val := Eval_Static (S, CR.C1);
                                             Hi_V : constant Static_Val := Eval_Static (S, CR.C2);
                                          begin
                                             if Lo_V.Kind /= SV_None and then Hi_V.Kind /= SV_None then
                                                Matched_Idx :=
                                                  Static_Vals_Equal (Lo_V, Exp_Info.Static_Lo)
                                                  and then Static_Vals_Equal (Hi_V, Exp_Info.Static_Hi);
                                             end if;
                                          end;
                                       else
                                          Matched_Idx :=
                                            Subtypes_Statically_Match (S, Act_Idx, Exp_Idx);
                                       end if;
                                    end;
                                 else
                                    Matched_Idx :=
                                      Subtypes_Statically_Match (S, Act_Idx, Exp_Idx);
                                 end if;

                                 if not Matched_Idx then
                                    Sem_Error
                                      (S, Act_Node,
                                       "actual constrained array index subtype does not statically match formal index subtype (RM 12.5.3(5))");
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end loop;
               end;

               Check_Formal_Array_Component;
            end if;

         when A_Formal_Access_Type_Definition =>
            if not Is_Access (Act_T) then
               Sem_Error
                 (S, Act_Node,
                  "actual for formal access type must be an access type (RM 12.5.4)");
            elsif VR.Access_Type_Kind in Access_To_Object_Definition then
               if not Is_Access_To_Object (Act_T) then
                  Sem_Error
                    (S, Act_Node,
                     "actual for formal access-to-object type must be an access-to-object type (RM 12.5.4)");
               elsif VR.Access_Type_Kind = An_Access_To_Constant
                 and then not Is_Access_Constant (Act_T)
               then
                  Sem_Error
                    (S, Act_Node,
                     "actual for formal access-to-constant type must be access-to-constant (RM 12.5.4)");
               elsif VR.Access_Type_Kind = An_Access_To_Variable
                 and then (not Is_General_Access (Act_T) or else Is_Access_Constant (Act_T))
               then
                  Sem_Error
                    (S, Act_Node,
                     "actual for formal general access-to-variable type must be general access-to-variable (RM 12.5.4(4))");
               elsif VR.Access_Type_Kind = A_Pool_Specific_Access_To_Variable
                 and then Is_Access_Constant (Act_T)
               then
                  Sem_Error
                    (S, Act_Node,
                     "access-to-constant actual cannot match formal access-to-variable type (RM 12.5.4(4))");
               end if;
               declare
                  Exp_Des : constant Node_Id :=
                    (if Node_Valid (VR.Sem_Type) and then Is_Class_Wide (VR.Sem_Type)
                     then Make_Class_Wide_Type
                       (S, Subst_Type (Specific_Type_Of (VR.Sem_Type), Actual_Map))
                     else Subst_Type (VR.Sem_Type, Actual_Map));
                  Act_Des : constant Node_Id := Designated_Type (Act_T);

                  function Access_Has_Inline_Desig_Constr (T : Node_Id) return Boolean is
                     Cur : Node_Id := T;
                  begin
                     for Step in 1 .. 32 loop
                        exit when not Node_Valid (Cur);
                        declare
                           CR : constant Node_Rec := Get_Node (Cur);
                        begin
                           if CR.Decl_Kind = A_Subtype_Declaration
                             and then Node_Valid (CR.C2)
                             and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (CR.C2).C2)
                           then
                              return True;
                           end if;
                           exit when CR.Decl_Kind /= A_Subtype_Declaration;
                           declare
                              Next : constant Node_Id := Base_Type_Decl (Cur);
                           begin
                              exit when not Node_Valid (Next) or else Next = Cur;
                              Cur := Next;
                           end;
                        end;
                     end loop;
                     declare
                        ADef : constant Node_Id := Find_Access_Def (T);
                     begin
                        if Node_Valid (ADef) and then Node_Valid (Get_Node (ADef).C1)
                          and then Get_Node (Get_Node (ADef).C1).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (Get_Node (ADef).C1).C2)
                        then
                           return True;
                        end if;
                     end;
                     return False;
                  end Access_Has_Inline_Desig_Constr;

                  F_Des_Constr : constant Boolean :=
                    Node_Valid (Exp_Des) and then not Is_Unconstrained (Exp_Des);
                  A_Des_Constr : constant Boolean :=
                    Access_Has_Inline_Desig_Constr (Act_T)
                    or else (Node_Valid (Act_Des) and then not Is_Unconstrained (Act_Des));
               begin
                  if Node_Valid (Exp_Des) and then Node_Valid (Act_Des) then
                     if Base_Type_Decl (Exp_Des) /= Base_Type_Decl (Act_Des)
                       and then not Types_Match (S, Act_Des, Exp_Des)
                     then
                        Sem_Error
                          (S, Act_Node,
                           "actual access designated type does not match formal access designated type (RM 12.5.4)");
                     elsif (Is_Array (Exp_Des) or else Is_Record (Exp_Des) or else Is_Access (Exp_Des))
                       and then F_Des_Constr /= A_Des_Constr
                     then
                        Sem_Error
                          (S, Act_Node,
                           "actual access designated subtype constraint does not match formal (RM 12.5.4(4))");
                     elsif not Access_Has_Inline_Desig_Constr (Act_T)
                       and then not Subtypes_Statically_Match (S, Act_Des, Exp_Des)
                     then
                        Sem_Error
                          (S, Act_Node,
                           "actual access designated subtype does not statically match formal designated subtype (RM 12.5.4(4))");
                     end if;
                  end if;
               end;
            elsif VR.Access_Type_Kind in Access_To_Subprogram_Definition then
               if not Is_Access_To_Subprogram (Act_T) then
                  Sem_Error
                    (S, Act_Node,
                     "actual for formal access-to-subprogram type must be access-to-subprogram (RM 12.5.4)");
               else
                  -- RM 12.5.4(5): kind and designated profile must be subtype-conformant
                  declare
                     Act_Def : constant Node_Id := Find_Access_Def (Act_T);
                  begin
                     if Node_Valid (Act_Def) then
                        declare
                           ADR : constant Node_Rec := Get_Node (Act_Def);
                        begin
                           if ADR.Access_Type_Kind /= VR.Access_Type_Kind then
                              Sem_Error
                                (S, Act_Node,
                                 "actual access-to-subprogram kind does not match formal (RM 12.5.4(5))");
                           else
                              declare
                                 F_Params : constant Param_Info_Vecs.Vector :=
                                   Param_Infos_Of_Slice (VR.L1, Actual_Map, Apply_Sub => True);
                                 A_Params : constant Param_Info_Vecs.Vector :=
                                   Param_Infos_Of_Slice (ADR.L1, Actual_Map, Apply_Sub => False);
                                 Profile_OK : Boolean :=
                                   Natural (F_Params.Length) = Natural (A_Params.Length);
                              begin
                                 if Profile_OK then
                                    for PI in 1 .. Natural (F_Params.Length) loop
                                       if F_Params (PI).Mode /= A_Params (PI).Mode
                                         or else F_Params (PI).Is_Acc /= A_Params (PI).Is_Acc
                                       then
                                          Profile_OK := False;
                                          exit;
                                       end if;
                                       if Node_Valid (F_Params (PI).P_Type)
                                         and then Node_Valid (A_Params (PI).P_Type)
                                         and then not Subtypes_Statically_Match
                                           (S, A_Params (PI).P_Type, F_Params (PI).P_Type)
                                       then
                                          Profile_OK := False;
                                          exit;
                                       end if;
                                    end loop;
                                 end if;

                                 if Profile_OK
                                   and then VR.Access_Type_Kind in
                                     An_Access_To_Function | An_Access_To_Protected_Function
                                 then
                                    declare
                                       Exp_Ret : constant Node_Id :=
                                         Subst_Type (VR.Sem_Type, Actual_Map);
                                       Act_Ret : Node_Id := ADR.Sem_Type;
                                    begin
                                       if not Node_Valid (Act_Ret) and then Node_Valid (ADR.C3) then
                                          Act_Ret := Get_Node (ADR.C3).Sem_Type;
                                       end if;
                                       if Node_Valid (Exp_Ret) and then Node_Valid (Act_Ret)
                                         and then not Subtypes_Statically_Match (S, Act_Ret, Exp_Ret)
                                       then
                                          Profile_OK := False;
                                       end if;
                                    end;
                                 end if;

                                 if not Profile_OK then
                                    Sem_Error
                                      (S, Act_Node,
                                       "actual access-to-subprogram profile does not conform to formal (RM 12.5.4(5))");
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end if;

         when Not_A_Formal_Type_Definition =>
            null;
      end case;
   end Validate_Formal_Type_Actual;

   -- =========================================================================
   -- Public Entry Points
   -- =========================================================================

   procedure Analyze_Generic_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec         : Node_Rec := Get_Node (Decl);
      Def         : constant Node_Id := First_Def_Name (Decl);
      Prev_In_Gen : constant Boolean := S.In_Generic_Decl;
      Prev_Priv   : constant Boolean := S.In_Private_Part;
   begin
      if Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
         Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
      end if;

      -- RM 12.1(4): Generic subprogram designator cannot be an operator symbol
      if Rec.Decl_Kind in A_Generic_Procedure_Declaration | A_Generic_Function_Declaration
        and then Node_Valid (Def)
        and then Get_Node (Def).Def_Name_Kind = A_Defining_Operator_Symbol
      then
         Sem_Error
           (S, Def,
            "generic subprogram cannot have an operator symbol as its designator (RM 12.1(4))");
      end if;

      S.In_Generic_Decl := True;
      Push_Scope (S, SK_Generic, Owner => Decl, Bump_Acc => False);

      -- Analyze generic formal parameter part (L5)
      for I in 1 .. List_Length (Rec.L5) loop
         Analyze_Formal_Item (S, List_Item (Rec.L5, I));
      end loop;

      -- Analyze template specification contract
      case Rec.Decl_Kind is
         when A_Generic_Package_Declaration =>
            S.In_Private_Part := False;
            A95_Sem.Decls.Analyze_Decl_List (S, Rec.L2, Is_Private => False);
            Save_Owner_Syms (S, Decl, Is_Private => False);

            if Rec.Is_Private or else List_Length (Rec.L3) > 0 then
               S.In_Private_Part := True;
               A95_Sem.Decls.Analyze_Decl_List (S, Rec.L3, Is_Private => True);
            end if;

            S.In_Private_Part := Prev_Priv;
            A95_Sem.Decls.Check_Completions (S, Rec.L2);
            -- RM 3.10.1(4): Incomplete types in private part may be completed in body
            for I in 1 .. List_Length (Rec.L3) loop
               declare
                  It : constant Node_Id := List_Item (Rec.L3, I);
               begin
                  if Node_Valid (It)
                    and then Get_Node (It).Elem_Kind = A_Declaration
                    and then Get_Node (It).Decl_Kind = An_Incomplete_Type_Declaration
                    and then not Node_Valid (Get_Node (It).Sem_Body)
                  then
                     S.Taft_Incomplete.Include (It, Decl);
                  end if;
               end;
            end loop;
            A95_Sem.Decls.Check_Completions (S, Rec.L3);
            Save_Owner_Syms (S, Decl, Is_Private => True);
            Save_Owner_Syms (S, Decl, Is_All => True);

         when A_Generic_Procedure_Declaration | A_Generic_Function_Declaration =>
            declare
               Is_Func : constant Boolean :=
                 (Rec.Decl_Kind = A_Generic_Function_Declaration);
            begin
               Analyze_Generic_Params (S, Rec.L2, Is_Function => Is_Func);
               if Is_Func and then Node_Valid (Rec.C1) then
                  Rec.Sem_Type := Resolve_Subtype_Mark (S, Rec.C1);
                  Set_Node (Decl, Rec);
               end if;
               Save_Owner_Syms (S, Decl, Is_All => True);
            end;

         when others =>
            null;
      end case;

      Pop_Scope (S);
      S.In_Generic_Decl := Prev_In_Gen;
      S.In_Private_Part := Prev_Priv;
   end Analyze_Generic_Decl;

   -- Shared helper to deep-clone and semantically analyze the body of a generic
   -- instantiation (used both eagerly in Analyze_Generic_Instantiation and lazily
   -- in Complete_Pending_Instantiations when the generic body arrives later).
   procedure Clone_And_Analyze_Inst_Body
     (S               : in out Sem_Context;
      Inst_Decl       : Node_Id;
      Gen_Spec        : Node_Id;
      Gen_Body        : Node_Id;
      Already_Guarded : Boolean := False)
   is
      Rec         : Node_Rec;
      Inst_Def    : Node_Id;
      Cloned_Spec : Node_Id;
      Info        : Sem_Info_Rec;
      Node_Map    : Node_Node_Maps.Map;
      Cloned_Body : Node_Id;
   begin
      if not Node_Valid (Inst_Decl)
        or else not Node_Valid (Gen_Spec)
        or else not Node_Valid (Gen_Body)
      then
         return;
      end if;

      Rec         := Get_Node (Inst_Decl);
      Inst_Def    := First_Def_Name (Inst_Decl);
      Cloned_Spec := Rec.Sem_Decl;

      if not Node_Valid (Cloned_Spec) or else Node_Valid (Rec.Sem_Body) then
         return;
      end if;

      if not Already_Guarded and then Is_Enclosing_Generic (S, Gen_Spec) then
         Sem_Error (S, Inst_Decl, "circular generic instantiation (RM 12.3(19))");
         return;
      end if;

      if not Already_Guarded then
         S.Active_Gen_Insts.Include (Gen_Spec);
      end if;

      begin
         Cloned_Body := Clone_Subtree
           (Root      => Gen_Body,
            Dest_Unit => Rec.Unit,
            New_Par   => Inst_Decl,
            Node_Map  => Node_Map,
            Mark_Inst => True);
         Reset_Cloned_Semantics (Cloned_Body);

         declare
            CBR      : Node_Rec := Get_Node (Cloned_Body);
            Body_Def : constant Node_Id := First_Def_Name (Cloned_Body);
         begin
            CBR.Sem_Decl            := Cloned_Spec;
            CBR.Is_Part_Of_Instance := True;
            CBR.Sem_Inst_From       := Gen_Body;
            Set_Node (Cloned_Body, CBR);
            if Node_Valid (Body_Def) and then Node_Valid (Inst_Def) then
               declare
                  BDR : Node_Rec := Get_Node (Body_Def);
               begin
                  BDR.Name := Simple_Name (Inst_Def);
                  Set_Node (Body_Def, BDR);
               end;
            end if;
         end;

         Rec.Sem_Body := Cloned_Body;
         Set_Node (Inst_Decl, Rec);

         Info := Get_Sem (S, Inst_Decl);

         Push_Scope (S, SK_Unit_Env, Owner => Nil_Node_Id, Bump_Acc => False);
         Open_Template_Ancestors
           (S,
            Gen_Spec        => Gen_Spec,
            Inst_Parent_Pkg => Info.Inst_Parent_Pkg,
            Gen_Body        => Gen_Body,
            Include_Body    => True);

         Push_Scope (S, SK_Generic, Owner => Inst_Decl, Bump_Acc => False);

         -- Re-enter formal aliases, use-type clauses, and derived primitives
         for FDef of Info.Formal_Alias_Defs loop
            declare
               AD : constant Node_Id := Decl_Of_Def_Name (FDef);
            begin
               if Node_Valid (AD) then
                  declare
                     AR      : constant Node_Rec := Get_Node (AD);
                     Allow_O : constant Boolean  :=
                       AR.Decl_Kind in
                         A_Procedure_Renaming_Declaration
                         | A_Function_Renaming_Declaration
                         | A_Function_Declaration
                         | A_Procedure_Declaration;
                  begin
                     Enter_Decl (S, FDef, Allow_Over => Allow_O, Check_Homo => False);
                     if AR.Decl_Kind = A_Subtype_Declaration and then Node_Valid (AR.Sem_Type) then
                        Add_Use_Type (S, AR.Sem_Type);
                        if Node_Valid (AR.Sem_Inst_From)
                          and then Node_Valid (Get_Node (AR.Sem_Inst_From).C2)
                        then
                           if Get_Node (Get_Node (AR.Sem_Inst_From).C2).Formal_Type_Kind =
                             A_Formal_Derived_Type_Definition
                           then
                              Enter_Actual_Derived_Primitives
                                (S, AR.Sem_Type, AR.Sem_Inst_From, Info.Inst_Actuals);
                           elsif Get_Node (Get_Node (AR.Sem_Inst_From).C2).Formal_Type_Kind in
                             A_Formal_Private_Type_Definition
                             | A_Formal_Tagged_Private_Type_Definition
                             and then not Is_Limited (AR.Sem_Inst_From)
                           then
                              Enter_Actual_Primitive_Eq (S, AR.Sem_Type);
                           end if;
                        end if;
                     end if;
                  end;
               end if;
            end;
         end loop;

         -- Re-apply use / use type clauses from the generic formal part (RM 8.4(5), 12.7)
         Replay_Formal_Use_Clauses (S, Gen_Spec);

         -- RM 8.6(17), 12.3(11): Within an instantiated generic body, the generic
         -- template's own name denotes the current instance (with substituted
         -- parameter/result types), never the instantiation's name when they differ
         -- (so e.g. `function F is new F1` cannot shadow an outer `F` inside `F1`'s body).
         if Node_Valid (First_Def_Name (Cloned_Spec)) then
            declare
               Spec_Def : constant Node_Id := First_Def_Name (Cloned_Spec);
               Gen_Def  : constant Node_Id :=
                 (if Node_Valid (Gen_Spec) then First_Def_Name (Gen_Spec) else Nil_Node_Id);
               Spec_Nm  : constant Name_Id := Simple_Name (Spec_Def);
               Gen_Nm   : constant Name_Id :=
                 (if Node_Valid (Gen_Def) then Simple_Name (Gen_Def) else Nil_Name_Id);
            begin
               if Gen_Nm = Nil_Name_Id
                 or else (Spec_Nm /= Nil_Name_Id
                          and then To_Lower (Name_Text (Gen_Nm)) =
                                   To_Lower (Name_Text (Spec_Nm)))
               then
                  Enter_Decl (S, Spec_Def, Allow_Over => True, Check_Homo => False);
               elsif Rec.Decl_Kind in A_Procedure_Instantiation | A_Function_Instantiation then
                  declare
                     Self_Def : constant Node_Id :=
                       New_Node (Rec.Unit, A_Defining_Name, Rec.Span);
                     SDR      : Node_Rec := Get_Node (Self_Def);
                  begin
                     SDR.Def_Name_Kind       := Get_Node (Gen_Def).Def_Name_Kind;
                     SDR.Op_Kind             := Get_Node (Gen_Def).Op_Kind;
                     SDR.Name                := Gen_Nm;
                     SDR.Parent              := Cloned_Spec;
                     SDR.Sem_Decl            := Cloned_Spec;
                     SDR.Sem_Type            := Get_Node (Cloned_Spec).Sem_Type;
                     SDR.Is_Part_Of_Implicit := False;
                     SDR.Is_Part_Of_Instance := True;
                     SDR.Sem_Inst_From       := Gen_Def;
                     Set_Node (Self_Def, SDR);
                     Enter_Decl (S, Self_Def, Allow_Over => True, Check_Homo => False);
                  end;
               end if;
            end;
         end if;

         -- RM 10.1.1(10): Expose child units of Gen_Spec (withed by Gen_Body) inside
         -- the instantiated generic package body so `new Child` resolves directly.
         if Rec.Decl_Kind = A_Package_Instantiation and then Node_Valid (Gen_Spec) then
            declare
               Gen_U : constant Unit_Id := Get_Node (Gen_Spec).Unit;
               procedure Enter_Child_Syms (Tab : Owner_Sym_Maps.Map) is
                  Pos : constant Owner_Sym_Maps.Cursor := Tab.Find (Gen_Spec);
               begin
                  if Owner_Sym_Maps.Has_Element (Pos) then
                     declare
                        M   : constant Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (Pos);
                        Cur : Name_Nodes_Maps.Cursor := M.First;
                     begin
                        while Name_Nodes_Maps.Has_Element (Cur) loop
                           for D_Name of Name_Nodes_Maps.Element (Cur) loop
                              declare
                                 DD : constant Node_Id := Decl_Of_Def_Name (D_Name);
                              begin
                                 if Node_Valid (DD) and then Get_Node (DD).Unit /= Gen_U then
                                    Enter_Decl (S, D_Name, Allow_Over => True, Check_Homo => False);
                                 end if;
                              end;
                           end loop;
                           Name_Nodes_Maps.Next (Cur);
                        end loop;
                     end;
                  end if;
               end Enter_Child_Syms;
            begin
               Enter_Child_Syms (S.Vis_Syms);
               Enter_Child_Syms (S.Priv_Syms);
            end;
         end if;

         declare
            Prev_In_Gen_D  : constant Boolean := S.In_Generic_Decl;
            Prev_In_Gen_B  : constant Boolean := S.In_Generic_Body;
            Prev_In_Inst_B : constant Boolean := S.In_Inst_Body;
            Prev_In_Priv   : constant Boolean := S.In_Private_Part;
         begin
            S.In_Generic_Decl := False;
            S.In_Generic_Body := False;
            S.In_Inst_Body    := True;
            S.In_Private_Part := False;

            case Rec.Decl_Kind is
               when A_Package_Instantiation =>
                  A95_Sem.Decls.Analyze_Package_Body (S, Cloned_Body);

               when A_Procedure_Instantiation | A_Function_Instantiation =>
                  A95_Sem.Decls.Analyze_Subp_Body (S, Cloned_Body);

               when others =>
                  null;
            end case;

            S.In_Generic_Decl := Prev_In_Gen_D;
            S.In_Generic_Body := Prev_In_Gen_B;
            S.In_Inst_Body    := Prev_In_Inst_B;
            S.In_Private_Part := Prev_In_Priv;
         exception
            when others =>
               S.In_Generic_Decl := Prev_In_Gen_D;
               S.In_Generic_Body := Prev_In_Gen_B;
               S.In_Inst_Body    := Prev_In_Inst_B;
               S.In_Private_Part := Prev_In_Priv;
               raise;
         end;

         Pop_Scope (S);
         Pop_Scope (S);

         if not Already_Guarded then
            S.Active_Gen_Insts.Exclude (Gen_Spec);
         end if;
      exception
         when others =>
            if not Already_Guarded then
               S.Active_Gen_Insts.Exclude (Gen_Spec);
            end if;
            raise;
      end;
   end Clone_And_Analyze_Inst_Body;

   procedure Analyze_Generic_Instantiation (S : in out Sem_Context; Inst_Decl : Node_Id) is
      Rec             : Node_Rec := Get_Node (Inst_Decl);
      Inst_Def        : constant Node_Id := First_Def_Name (Inst_Decl);
      Gen_Spec        : Node_Id := Nil_Node_Id;
      Gen_Body        : Node_Id := Nil_Node_Id;
      Inst_Parent_Pkg : Node_Id := Nil_Node_Id;
   begin
      -- =====================================================================
      -- Step 1: Resolve generic unit name & locate generic body
      -- =====================================================================
      if Node_Valid (Rec.C1) then
         -- If instantiating a generic child of a generic parent instance (I_GP.Child),
         -- record the parent package instantiation so its symbols and actuals are visible.
         if Get_Node (Rec.C1).Elem_Kind = An_Expression
           and then Get_Node (Rec.C1).Expr_Kind = A_Selected_Component
           and then Node_Valid (Get_Node (Rec.C1).C1)
         then
            for PC of Resolve_Name_Candidates (S, Get_Node (Rec.C1).C1) loop
               declare
                  PD : constant Node_Id := Unwind_Package_Renaming (Decl_Of_Def_Name (PC));
               begin
                  if Node_Valid (PD)
                    and then Get_Node (PD).Decl_Kind = A_Package_Instantiation
                  then
                     Inst_Parent_Pkg := PD;
                     exit;
                  end if;
               end;
            end loop;
         end if;

         declare
            Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C1);
         begin
            for C of Cands loop
               declare
                  CD : constant Node_Id := Unwind_Generic_Renaming (Decl_Of_Def_Name (C));
               begin
                  if Node_Valid (CD)
                    and then Get_Node (CD).Decl_Kind in A_Generic_Declaration
                  then
                     Gen_Spec := CD;
                     declare
                        CR : Node_Rec := Get_Node (Rec.C1);
                     begin
                        CR.Sem_Def  := C;
                        CR.Sem_Decl := CD;
                        Set_Node (Rec.C1, CR);
                     end;
                     exit;
                  end if;
               end;
            end loop;
         end;
      end if;

      if not Node_Valid (Gen_Spec) then
         Sem_Error
           (S, Rec.C1,
            "generic unit '" & Name_Text (Simple_Name (Rec.C1))
            & "' not found in instantiation (RM 12.3)");
         return;
      end if;

      -- RM 10.1.1(10), 12.3: When instantiating a generic child by direct name inside
      -- an instantiation of its generic parent (e.g. `package MS is new Child;`), bind
      -- Inst_Parent_Pkg to the enclosing generic parent package instantiation.
      if not Node_Valid (Inst_Parent_Pkg) and then Unit_Valid (Get_Node (Gen_Spec).Unit) then
         declare
            Par_U : constant Unit_Id := Get_Unit (Get_Node (Gen_Spec).Unit).Parent_Unit;
            Par_D : constant Node_Id :=
              (if Unit_Valid (Par_U) then Get_Unit (Par_U).Unit_Decl else Nil_Node_Id);
         begin
            if Node_Valid (Par_D) then
               for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                  declare
                     Own : constant Node_Id := S.Scopes.Element (I).Owner_Node;
                  begin
                     if Node_Valid (Own)
                       and then Get_Node (Own).Decl_Kind = A_Package_Instantiation
                     then
                        declare
                           Spec_N : constant Node_Id :=
                             (if Node_Valid (Get_Node (Own).Sem_Decl)
                              then Get_Node (Own).Sem_Decl
                              else Get_Node (Own).Sem_Extra);
                        begin
                           if Node_Valid (Spec_N)
                             and then Get_Node (Spec_N).Sem_Inst_From = Par_D
                           then
                              Inst_Parent_Pkg := Own;
                              exit;
                           end if;
                        end;
                     end if;
                  end;
               end loop;

               -- RM 10.1.1(18-19): A generic child of a generic package may only be
               -- instantiated within the declarative region of its generic parent (or
               -- via an instance / formal package of that parent).
               if not Node_Valid (Inst_Parent_Pkg)
                 and then Get_Node (Par_D).Decl_Kind = A_Generic_Package_Declaration
               then
                  declare
                     In_Par_Gen : Boolean := False;
                  begin
                     for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                        declare
                           Own : constant Node_Id := S.Scopes.Element (I).Owner_Node;
                        begin
                           if Node_Valid (Own)
                             and then (Own = Par_D or else Get_Node (Own).Sem_Decl = Par_D)
                           then
                              In_Par_Gen := True;
                              exit;
                           end if;
                        end;
                     end loop;
                     if not In_Par_Gen then
                        Sem_Error
                          (S, Rec.C1,
                           "child of generic package can only be instantiated within its parent generic or via an instance of it (RM 10.1.1(18))");
                        return;
                     end if;
                  end;
               end if;
            end if;
         end;
      end if;

      -- Verify instantiation kind matches generic unit kind
      declare
         GK : constant Declaration_Kinds := Get_Node (Gen_Spec).Decl_Kind;
      begin
         if (Rec.Decl_Kind = A_Package_Instantiation
             and then GK /= A_Generic_Package_Declaration)
           or else (Rec.Decl_Kind = A_Procedure_Instantiation
                    and then GK /= A_Generic_Procedure_Declaration)
           or else (Rec.Decl_Kind = A_Function_Instantiation
                    and then GK /= A_Generic_Function_Declaration)
         then
            Sem_Error
              (S, Inst_Decl,
               "generic instantiation kind does not match generic unit declaration (RM 12.3)");
            return;
         end if;
      end;

      -- RM 12.3(19): Reject self-instantiation or circular generic instantiation
      if Is_Enclosing_Generic (S, Gen_Spec) then
         Sem_Error (S, Inst_Decl, "circular generic instantiation (RM 12.3(19))");
         return;
      end if;

      S.Active_Gen_Insts.Include (Gen_Spec);
      begin
         -- Find generic body (via Generic_Bodies map, Sem_Body, or library unit loader)
      declare
         Pos : constant Node_Node_Maps.Cursor := S.Generic_Bodies.Find (Gen_Spec);
      begin
         if Node_Node_Maps.Has_Element (Pos) then
            Gen_Body := Node_Node_Maps.Element (Pos);
         elsif Node_Valid (Get_Node (Gen_Spec).Sem_Body) then
            Gen_Body := Get_Node (Gen_Spec).Sem_Body;
         elsif Unit_Valid (Get_Node (Gen_Spec).Unit) then
            declare
               Gen_U   : constant Unit_Id := Get_Node (Gen_Spec).Unit;
               Full_Nm : constant String  := To_String (Get_Unit (Gen_U).Full_Name);
               U_Decl  : constant Node_Id := Get_Unit (Gen_U).Unit_Decl;
            begin
               if not Node_Valid (Get_Node (Gen_Spec).Parent) then
                  declare
                     Body_U : constant Unit_Id :=
                       Ensure_Library_Unit (S, Full_Nm, Want_Body => True);
                  begin
                     if Unit_Valid (Body_U) then
                        Gen_Body := Get_Unit (Body_U).Unit_Decl;
                     end if;
                  end;
               elsif Node_Valid (U_Decl)
                 and then not S.Loading_Units.Contains (U_Decl)
                 and then Get_Node (U_Decl).Decl_Kind = A_Package_Declaration
               then
                  -- Generic nested inside an already-analyzed library package spec:
                  -- load the enclosing library package body so its generic body / stub is registered.
                  declare
                     Body_U : constant Unit_Id :=
                       Ensure_Library_Unit (S, Full_Nm, Want_Body => True);
                     pragma Unreferenced (Body_U);
                     Pos2   : constant Node_Node_Maps.Cursor := S.Generic_Bodies.Find (Gen_Spec);
                  begin
                     if Node_Node_Maps.Has_Element (Pos2) then
                        Gen_Body := Node_Node_Maps.Element (Pos2);
                     elsif Node_Valid (Get_Node (Gen_Spec).Sem_Body) then
                        Gen_Body := Get_Node (Gen_Spec).Sem_Body;
                     end if;
                  end;
               end if;
            end;
         end if;

         -- If Gen_Body is a body stub (`is separate;`), resolve to its subunit body
         if Node_Valid (Gen_Body)
           and then Get_Node (Gen_Body).Decl_Kind in A_Body_Stub
         then
            if S.Subunit_Map.Contains (Gen_Body) then
               Gen_Body := S.Subunit_Map.Element (Gen_Body);
            elsif Node_Valid (Get_Node (Gen_Body).Sem_Body) then
               Gen_Body := Get_Node (Gen_Body).Sem_Body;
            else
               declare
                  Stub_U : constant Unit_Id := Get_Node (Gen_Body).Unit;
               begin
                  -- Do not recursively analyze a subunit while its parent unit is still
                  -- mid-analysis; defer via S.Pending_Insts until the subunit is analyzed.
                  if Unit_Valid (Stub_U)
                    and then not S.Loading_Units.Contains (Get_Unit (Stub_U).Unit_Decl)
                  then
                     declare
                        Sub_Name : constant String :=
                          To_String (Get_Unit (Stub_U).Full_Name)
                          & "." & Name_Text (Simple_Name (First_Def_Name (Gen_Body)));
                        Sub_U    : constant Unit_Id :=
                          Ensure_Library_Unit (S, Sub_Name, Want_Body => True);
                     begin
                        if Unit_Valid (Sub_U)
                          and then not S.Loading_Units.Contains (Get_Unit (Sub_U).Unit_Decl)
                        then
                           Gen_Body := Get_Unit (Sub_U).Unit_Decl;
                        end if;
                     end;
                  end if;
               end;
            end if;
            if Node_Valid (Gen_Body)
              and then Get_Node (Gen_Body).Decl_Kind in A_Body_Stub
            then
               Gen_Body := Nil_Node_Id;
            end if;
         end if;
      end;

      -- =====================================================================
      -- Step 2: Match positional & named actuals and validate every actual
      -- =====================================================================
      declare
         Formals      : constant List_Slice := Get_Node (Gen_Spec).L5;
         Formal_Names : Node_Vecs.Vector;
         Formal_Decls : Node_Vecs.Vector;
      begin
         Collect_Formal_Params (Formals, Formal_Names, Formal_Decls);

         declare
            Num_Formals  : constant Natural := Natural (Formal_Names.Length);
            Matched      : Node_Id_Array (1 .. Num_Formals) := (others => Nil_Node_Id);
            Has_Actual   : Boolean_Array (1 .. Num_Formals) := (others => False);
            Resolved_Act : Node_Id_Array (1 .. Num_Formals) := (others => Nil_Node_Id);
            Act_Expr_N   : Node_Id_Array (1 .. Num_Formals) := (others => Nil_Node_Id);
            Actual_Map   : Node_Node_Maps.Map; -- formal decl/def -> resolved actual decl/type
         begin
            -- Inherit parent generic instance's actual bindings for generic children (I_GP.Child)
            if Node_Valid (Inst_Parent_Pkg) and then Has_Sem (Inst_Parent_Pkg) then
               Merge_Actual_Map (Actual_Map, Get_Sem (S, Inst_Parent_Pkg).Inst_Actuals);
            end if;

            -- Match explicit associations in Rec.L2
            Match_Generic_Associations
              (S, Rec.L2, Formal_Names, Formal_Decls, Matched, Has_Actual,
               In_Formal_Pkg => False);

            -- Validate each formal parameter (explicit or defaulted) in declaration order
            for K in 1 .. Num_Formals loop
               declare
                  FD  : constant Node_Id  := Formal_Decls (K);
                  FN  : constant Node_Id  := Formal_Names (K);
                  FR  : constant Node_Rec := Get_Node (FD);
                  Act : Node_Id := Matched (K);
               begin
                  case FR.Decl_Kind is
                     when A_Formal_Object_Declaration =>
                        declare
                           Exp_T : constant Node_Id := Subst_Type (FR.Sem_Type, Actual_Map);
                        begin
                           if not Has_Actual (K) then
                              if Node_Valid (FR.C2) then
                                 Act := FR.C2;
                              else
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "missing actual for generic formal object '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.4)");
                              end if;
                           end if;

                           Act_Expr_N (K) := Act;
                           if Node_Valid (Act) then
                              if FR.Mode_Kind = An_In_Out_Mode then
                                 declare
                                    Act_T : constant Node_Id :=
                                      Resolve_Name
                                        (S, Act, Expected_T => Exp_T, Require_Var => True);

                                    function Actual_Depends_On_Mutable_Disc
                                      (E : Node_Id) return Boolean
                                    is
                                       function Comp_Is_Disc_Dep (CD : Node_Id) return Boolean is
                                          CDR : Node_Rec;
                                       begin
                                          if not Node_Valid (CD)
                                            or else Get_Node (CD).Decl_Kind /= A_Component_Declaration
                                          then
                                             return False;
                                          end if;
                                          CDR := Get_Node (CD);
                                          if Node_Valid (CDR.Parent)
                                            and then Get_Node (CDR.Parent).Def_Kind = A_Variant
                                          then
                                             return True;
                                          end if;
                                          return False;
                                       end Comp_Is_Disc_Dep;

                                       Cur : Node_Id := E;
                                    begin
                                       for Step in 1 .. 64 loop
                                          exit when not Node_Valid (Cur);
                                          declare
                                             CR : constant Node_Rec := Get_Node (Cur);
                                          begin
                                             exit when CR.Elem_Kind /= An_Expression;
                                             if CR.Expr_Kind = A_Selected_Component then
                                                declare
                                                   Sel_Decl : constant Node_Id :=
                                                     (if Node_Valid (CR.Sem_Decl) then CR.Sem_Decl
                                                      elsif Node_Valid (CR.C2) then
                                                        (if Node_Valid (Get_Node (CR.C2).Sem_Decl)
                                                         then Get_Node (CR.C2).Sem_Decl
                                                         elsif Node_Valid (Get_Node (CR.C2).Sem_Def)
                                                         then Decl_Of_Def_Name (Get_Node (CR.C2).Sem_Def)
                                                         else Nil_Node_Id)
                                                      else Nil_Node_Id);
                                                   Pref_T : constant Node_Id :=
                                                     (if Node_Valid (CR.C1)
                                                      then Get_Node (CR.C1).Sem_Type
                                                      else Nil_Node_Id);
                                                   Pref_R : constant Node_Rec :=
                                                     (if Node_Valid (CR.C1)
                                                      then Get_Node (CR.C1)
                                                      else Get_Node (Cur));
                                                   Pref_D : constant Node_Id :=
                                                     (if Node_Valid (Pref_R.Sem_Decl) then Pref_R.Sem_Decl
                                                      elsif Node_Valid (Pref_R.Sem_Def)
                                                      then Decl_Of_Def_Name (Pref_R.Sem_Def)
                                                      else Nil_Node_Id);
                                                   Is_Constrained_Or_Const : constant Boolean :=
                                                     Pref_R.Is_Constrained_Obj
                                                     or else Pref_R.Is_Constant
                                                     or else Pref_R.Is_Aliased
                                                     or else (Node_Valid (Pref_D)
                                                              and then (Get_Node (Pref_D).Is_Constrained_Obj
                                                                        or else Get_Node (Pref_D).Is_Constant
                                                                        or else Get_Node (Pref_D).Is_Aliased));
                                                begin
                                                   if Comp_Is_Disc_Dep (Sel_Decl)
                                                     and then Node_Valid (Pref_T)
                                                     and then not Is_Access (Pref_T)
                                                     and then Is_Unconstrained (Pref_T)
                                                     and then not Is_Indefinite (Pref_T)
                                                     and then not Is_Constrained_Or_Const
                                                   then
                                                      return True;
                                                   end if;
                                                end;
                                                Cur := CR.C1;
                                             elsif CR.Expr_Kind in
                                               An_Indexed_Component | A_Slice | A_Type_Conversion
                                             then
                                                Cur := CR.C1;
                                             else
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                       return False;
                                    end Actual_Depends_On_Mutable_Disc;
                                 begin
                                    if Node_Valid (Exp_T) and then Node_Valid (Act_T)
                                      and then not Types_Match (S, Act_T, Exp_T)
                                    then
                                       Sem_Error
                                         (S, Act,
                                          "actual for 'in out' formal object type mismatch (RM 12.4)");
                                    elsif Actual_Depends_On_Mutable_Disc (Act) then
                                       Sem_Error
                                         (S, Act,
                                          "actual for 'in out' formal object cannot depend on a mutable discriminant (RM 12.4(9), 8.5.1(5))");
                                    end if;
                                    Resolved_Act (K) :=
                                      (if Node_Valid (Get_Node (Act).Sem_Decl)
                                       then Get_Node (Act).Sem_Decl
                                       else Act);
                                 end;
                              else
                                 if Has_Actual (K) then
                                    declare
                                       Act_T : constant Node_Id :=
                                         Resolve_Expr (S, Act, Expected_T => Exp_T);
                                    begin
                                       if Node_Valid (Exp_T) and then Node_Valid (Act_T)
                                         and then not Types_Match (S, Act_T, Exp_T)
                                       then
                                          Sem_Error
                                            (S, Act,
                                             "actual for 'in' formal object type mismatch (RM 12.4)");
                                       end if;
                                       if Expr_Has_Uncompleted_Deferred_Const (Act) then
                                          Sem_Error
                                            (S, Act,
                                             "cannot use deferred constant before its full declaration (RM 7.4, 13.14(16))");
                                       end if;
                                    end;
                                 end if;
                                 Resolved_Act (K) := Act;
                              end if;
                              Actual_Map.Include (FD, Resolved_Act (K));
                              Actual_Map.Include (FN, Resolved_Act (K));
                           end if;
                        end;

                     when A_Formal_Type_Declaration =>
                        if not Has_Actual (K) then
                           Sem_Error
                             (S, Inst_Decl,
                              "missing actual for generic formal type '"
                              & Name_Text (Simple_Name (FN)) & "' (RM 12.5)");
                        else
                           Act_Expr_N (K) := Act;
                           declare
                              Act_T : constant Node_Id := Resolve_Subtype_Mark (S, Act);
                           begin
                              Validate_Formal_Type_Actual (S, FD, Act, Act_T, Actual_Map);
                              Resolved_Act (K) := Act_T;
                              if Node_Valid (Act_T) then
                                 Actual_Map.Include (FD, Act_T);
                                 Actual_Map.Include (FN, Act_T);
                              end if;
                           end;
                        end if;

                     when A_Formal_Procedure_Declaration | A_Formal_Function_Declaration =>
                        declare
                           Target_Subp : Node_Id := Nil_Node_Id;
                           Match_Cnt   : Natural := 0;
                           Win_Cand    : Node_Id := Nil_Node_Id;
                        begin
                           if Has_Actual (K) then
                              Act_Expr_N (K) := Act;
                              -- RM 12.6(4): Attribute-as-subprogram actual (e.g. T'Image, T'Succ, T'Read)
                              if Get_Node (Act).Elem_Kind = An_Expression
                                and then Get_Node (Act).Expr_Kind = An_Attribute_Reference
                              then
                                 declare
                                    AR    : Node_Rec := Get_Node (Act);
                                    Pfx_T : Node_Id := Nil_Node_Id;
                                 begin
                                    if Attr_Subp_Matches_Formal
                                         (S, FD, Act, Actual_Map, Apply_Sub => True, Out_Pfx_T => Pfx_T)
                                    then
                                       Target_Subp := Pfx_T;
                                       Match_Cnt   := 1;
                                       AR.Sem_Decl := Pfx_T;
                                       AR.Sem_Type := Pfx_T;
                                       Set_Node (Act, AR);
                                    end if;
                                 end;
                              else
                                 declare
                                    Cands    : constant Node_Vecs.Vector :=
                                      Resolve_Name_Candidates (S, Act);
                                    Type_Cnt : Natural := 0;
                                    First_TC : Node_Id := Nil_Node_Id;
                                 begin
                                    -- RM 12.6(6), 8.6(25): Overload resolution of the actual
                                    -- subprogram uses type conformance (ignoring parameter modes);
                                    -- mode conformance is a legality rule checked after resolution.
                                    for C of Cands loop
                                       declare
                                          CD : constant Node_Id := Decl_Of_Def_Name (C);
                                       begin
                                          if Node_Valid (CD)
                                            and then Subp_Matches_Formal
                                              (S, FD, CD, Actual_Map, Check_Mode => False)
                                          then
                                             if CD /= First_TC
                                               and then (not Node_Valid (First_TC)
                                                         or else (Get_Node (CD).Sem_Decl /= First_TC
                                                                  and then Get_Node (First_TC).Sem_Decl /= CD))
                                             then
                                                Type_Cnt := Type_Cnt + 1;
                                                if Type_Cnt = 1 then
                                                   First_TC := CD;
                                                end if;
                                             end if;
                                          end if;
                                          if Node_Valid (CD)
                                            and then Subp_Matches_Formal (S, FD, CD, Actual_Map)
                                          then
                                             if CD /= Target_Subp
                                               and then (not Node_Valid (Target_Subp)
                                                         or else (Get_Node (CD).Sem_Decl /= Target_Subp
                                                                  and then Get_Node (Target_Subp).Sem_Decl /= CD))
                                             then
                                                Match_Cnt := Match_Cnt + 1;
                                                if Match_Cnt = 1 then
                                                   Target_Subp := CD;
                                                   Win_Cand    := C;
                                                end if;
                                             end if;
                                          end if;
                                       end;
                                    end loop;
                                    if Type_Cnt > 1 then
                                       Match_Cnt := Type_Cnt;
                                    end if;
                                 end;

                                 if Match_Cnt = 1 and then Node_Valid (Target_Subp) then
                                    declare
                                       AR : Node_Rec := Get_Node (Act);
                                    begin
                                       AR.Sem_Def  := Win_Cand;
                                       AR.Sem_Decl := Target_Subp;
                                       Set_Node (Act, AR);
                                       -- Decorate prefix/selector for selected entry/subp names (RM 12.6(5))
                                       if AR.Expr_Kind = A_Selected_Component then
                                          if Node_Valid (AR.C2) then
                                             declare
                                                SR : Node_Rec := Get_Node (AR.C2);
                                             begin
                                                SR.Sem_Def  := Win_Cand;
                                                SR.Sem_Decl := Target_Subp;
                                                Set_Node (AR.C2, SR);
                                             end;
                                          end if;
                                          if Node_Valid (AR.C1)
                                            and then not Node_Valid (Get_Node (AR.C1).Sem_Decl)
                                          then
                                             declare
                                                PCands : constant Node_Vecs.Vector :=
                                                  Resolve_Name_Candidates (S, AR.C1);
                                             begin
                                                if not PCands.Is_Empty then
                                                   declare
                                                      PDef  : constant Node_Id := PCands.First_Element;
                                                      PDecl : constant Node_Id := Decl_Of_Def_Name (PDef);
                                                      PR    : Node_Rec := Get_Node (AR.C1);
                                                   begin
                                                      PR.Sem_Def  := PDef;
                                                      PR.Sem_Decl := PDecl;
                                                      if Node_Valid (PDecl) then
                                                         if Get_Node (PDecl).Decl_Kind in
                                                           A_Single_Task_Declaration
                                                           | A_Single_Protected_Declaration
                                                         then
                                                            PR.Sem_Type := PDecl;
                                                         else
                                                            PR.Sem_Type := Get_Node (PDecl).Sem_Type;
                                                         end if;
                                                      end if;
                                                      Set_Node (AR.C1, PR);
                                                   end;
                                                end if;
                                             end;
                                          end if;
                                       end if;
                                    end;
                                 end if;
                              end if;

                              if Match_Cnt > 1 then
                                 Sem_Error
                                   (S, Act,
                                    "ambiguous actual subprogram for generic formal '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.6)");
                              elsif not Node_Valid (Target_Subp) then
                                 Sem_Error
                                   (S, Act,
                                    "no matching subprogram for generic formal '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.6)");
                              elsif Get_Node (Target_Subp).Is_Abstract then
                                 -- RM 12.6(8.1), 3.9.3(11): Actual subprogram cannot be abstract
                                 Sem_Error
                                   (S, Act,
                                    "actual subprogram for generic formal '"
                                    & Name_Text (Simple_Name (FN))
                                    & "' cannot be abstract (RM 12.6, 3.9.3(11))");
                              end if;

                           elsif FR.Default_Kind = A_Name_Default and then Node_Valid (FR.C2) then
                              Act_Expr_N (K) := FR.C2;
                              if Get_Node (FR.C2).Elem_Kind = An_Expression
                                and then Get_Node (FR.C2).Expr_Kind = An_Attribute_Reference
                              then
                                 declare
                                    Pfx_T : Node_Id := Nil_Node_Id;
                                 begin
                                    if Attr_Subp_Matches_Formal
                                         (S, FD, FR.C2, Actual_Map, Apply_Sub => True, Out_Pfx_T => Pfx_T)
                                    then
                                       Target_Subp := Pfx_T;
                                       Match_Cnt   := 1;
                                    end if;
                                 end;
                              else
                                 declare
                                    Cached          : constant Node_Id := Get_Node (FR.C2).Sem_Decl;
                                    Cached_Is_FormT : Boolean := False;

                                    function Op_Belongs_To_Formal_Type (Op_D : Node_Id) return Boolean is
                                       P : Node_Id;
                                    begin
                                       if not Node_Valid (Op_D) then
                                          return False;
                                       end if;
                                       P := Get_Node (Op_D).Parent;
                                       if Node_Valid (P) and then Get_Node (P).Elem_Kind = A_Definition then
                                          P := Get_Node (P).Parent;
                                       end if;
                                       if Node_Valid (P)
                                         and then Get_Node (P).Decl_Kind = A_Formal_Type_Declaration
                                       then
                                          return True;
                                       end if;
                                       -- Also detect ops whose profile directly references a formal type
                                       declare
                                          ORec : constant Node_Rec := Get_Node (Op_D);
                                       begin
                                          if Node_Valid (ORec.Sem_Type)
                                            and then Actual_Map.Contains (Base_Type_Decl (ORec.Sem_Type))
                                          then
                                             return True;
                                          end if;
                                          for PI in 1 .. List_Length (ORec.L2) loop
                                             declare
                                                PN : constant Node_Id := List_Item (ORec.L2, PI);
                                                PT : constant Node_Id :=
                                                  (if Node_Valid (PN) then Get_Node (PN).Sem_Type
                                                   else Nil_Node_Id);
                                             begin
                                                if Node_Valid (PT)
                                                  and then Actual_Map.Contains (Base_Type_Decl (PT))
                                                then
                                                   return True;
                                                end if;
                                             end;
                                          end loop;
                                       end;
                                       return False;
                                    end Op_Belongs_To_Formal_Type;
                                 begin
                                    if Node_Valid (Cached) then
                                       if Actual_Map.Contains (Cached) then
                                          Target_Subp := Actual_Map.Element (Cached);
                                          Match_Cnt   := 1;
                                       elsif Op_Belongs_To_Formal_Type (Cached) then
                                          Cached_Is_FormT := True;
                                       elsif Subp_Matches_Formal (S, FD, Cached, Actual_Map) then
                                          Target_Subp := Cached;
                                          Match_Cnt   := 1;
                                       end if;
                                    end if;

                                    -- Only re-resolve FR.C2 in instantiation scope when it did NOT
                                    -- resolve to an operation of a formal type (RM 12.6(10)).
                                    if not Node_Valid (Target_Subp) and then not Cached_Is_FormT then
                                       declare
                                          Cands    : constant Node_Vecs.Vector :=
                                            Resolve_Name_Candidates (S, FR.C2);
                                          Type_Cnt : Natural := 0;
                                          First_TC : Node_Id := Nil_Node_Id;
                                       begin
                                          for C of Cands loop
                                             declare
                                                CD : constant Node_Id := Decl_Of_Def_Name (C);
                                             begin
                                                if Node_Valid (CD)
                                                  and then Subp_Matches_Formal
                                                    (S, FD, CD, Actual_Map, Check_Mode => False)
                                                then
                                                   if CD /= First_TC
                                                     and then (not Node_Valid (First_TC)
                                                               or else (Get_Node (CD).Sem_Decl /= First_TC
                                                                        and then Get_Node (First_TC).Sem_Decl /= CD))
                                                   then
                                                      Type_Cnt := Type_Cnt + 1;
                                                      if Type_Cnt = 1 then
                                                         First_TC := CD;
                                                      end if;
                                                   end if;
                                                end if;
                                                if Node_Valid (CD)
                                                  and then Subp_Matches_Formal (S, FD, CD, Actual_Map)
                                                then
                                                   if CD /= Target_Subp
                                                     and then (not Node_Valid (Target_Subp)
                                                               or else (Get_Node (CD).Sem_Decl /= Target_Subp
                                                                        and then Get_Node (Target_Subp).Sem_Decl /= CD))
                                                   then
                                                      Match_Cnt := Match_Cnt + 1;
                                                      if Match_Cnt = 1 then
                                                         Target_Subp := CD;
                                                      end if;
                                                   end if;
                                                end if;
                                             end;
                                          end loop;
                                          if Type_Cnt > 1 then
                                             Match_Cnt := Type_Cnt;
                                          end if;
                                       end;
                                    end if;

                                    -- If default resolved in generic to a predefined/primitive op of a
                                    -- formal type (e.g. `is "-"`), locate the matching op on the actual type.
                                    if not Node_Valid (Target_Subp) then
                                       declare
                                          Def_Op_Nm : constant Name_Id := Simple_Name (FR.C2);
                                          F_Params  : constant Param_Info_Vecs.Vector :=
                                            Param_Infos_Of_Slice (FR.L2, Actual_Map, Apply_Sub => True);
                                          Check_Ts  : Node_Vecs.Vector;
                                          F_Ret     : constant Node_Id :=
                                            Subst_Type (FR.Sem_Type, Actual_Map);

                                          procedure Search_Ops_Of_Type (AT_Node : Node_Id) is
                                             BT  : constant Node_Id := Base_Type_Decl (AT_Node);
                                             FT  : constant Node_Id := Full_Type_Decl (AT_Node);
                                             Pkg : Node_Id;
                                          begin
                                             if Node_Valid (Target_Subp) or else not Node_Valid (BT) then
                                                return;
                                             end if;
                                             -- Check explicit package primitives first (catches overrides & abstract)
                                             Pkg := Get_Node (BT).Parent;
                                             if Node_Valid (Pkg) then
                                                for C of Lookup_Selected
                                                  (S, Pkg, Def_Op_Nm,
                                                   Include_Priv => Can_See_Private_Part (S, Pkg))
                                                loop
                                                   declare
                                                      CD : constant Node_Id := Decl_Of_Def_Name (C);
                                                   begin
                                                      if Node_Valid (CD)
                                                        and then Subp_Matches_Formal (S, FD, CD, Actual_Map)
                                                      then
                                                         Target_Subp := CD;
                                                         Match_Cnt   := 1;
                                                         return;
                                                      end if;
                                                   end;
                                                end loop;
                                             end if;
                                             -- Check tagged primitives and inherited derived ops
                                             if Node_Valid (FT) and then Has_Sem (FT) then
                                                for Prim of Get_Sem (S, FT).Primitives loop
                                                   if Node_Valid (Prim)
                                                     and then Same_Name
                                                       (Simple_Name (First_Def_Name (Prim)), Def_Op_Nm)
                                                     and then Subp_Matches_Formal (S, FD, Prim, Actual_Map)
                                                   then
                                                      Target_Subp := Prim;
                                                      Match_Cnt   := 1;
                                                      return;
                                                   end if;
                                                end loop;
                                             end if;
                                             -- Check predefined ops (L5) and derived inherited ops (L4)
                                             for Cand_T in 1 .. 2 loop
                                                declare
                                                   CT : constant Node_Id :=
                                                     (if Cand_T = 1 then BT else FT);
                                                begin
                                                   if Node_Valid (CT) and then Node_Valid (Get_Node (CT).C2) then
                                                      declare
                                                         Ops4 : constant List_Slice :=
                                                           Get_Node (Get_Node (CT).C2).L4;
                                                         Ops5 : constant List_Slice :=
                                                           Get_Node (Get_Node (CT).C2).L5;
                                                      begin
                                                         for OI in 1 .. List_Length (Ops4) loop
                                                            declare
                                                               Op : constant Node_Id := List_Item (Ops4, OI);
                                                            begin
                                                               if Node_Valid (Op)
                                                                 and then Same_Name
                                                                   (Simple_Name (First_Def_Name (Op)), Def_Op_Nm)
                                                                 and then Subp_Matches_Formal (S, FD, Op, Actual_Map)
                                                               then
                                                                  Target_Subp := Op;
                                                                  Match_Cnt   := 1;
                                                                  return;
                                                               end if;
                                                            end;
                                                         end loop;
                                                         for OI in 1 .. List_Length (Ops5) loop
                                                            declare
                                                               Op : constant Node_Id := List_Item (Ops5, OI);
                                                            begin
                                                               if Node_Valid (Op)
                                                                 and then Same_Name
                                                                   (Simple_Name (First_Def_Name (Op)), Def_Op_Nm)
                                                                 and then Subp_Matches_Formal (S, FD, Op, Actual_Map)
                                                               then
                                                                  Target_Subp := Op;
                                                                  Match_Cnt   := 1;
                                                                  return;
                                                               end if;
                                                            end;
                                                         end loop;
                                                      end;
                                                   end if;
                                                end;
                                             end loop;
                                          end Search_Ops_Of_Type;
                                       begin
                                          for PI of F_Params loop
                                             if Node_Valid (PI.P_Type) then
                                                Check_Ts.Append (PI.P_Type);
                                             end if;
                                          end loop;
                                          if Node_Valid (F_Ret) then
                                             Check_Ts.Append (F_Ret);
                                          end if;
                                          for CT of Check_Ts loop
                                             Search_Ops_Of_Type (CT);
                                             exit when Node_Valid (Target_Subp);
                                          end loop;
                                       end;
                                    end if;
                                 end;
                              end if;

                              if Match_Cnt > 1 then
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "ambiguous default subprogram for generic formal '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.6(10))");
                              elsif not Node_Valid (Target_Subp) then
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "no matching subprogram for default of generic formal '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.6(10))");
                              elsif Get_Node (FR.C2).Expr_Kind /= An_Attribute_Reference
                                and then Get_Node (Target_Subp).Is_Abstract
                              then
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "default subprogram for generic formal '"
                                    & Name_Text (Simple_Name (FN))
                                    & "' cannot be abstract (RM 12.6, 3.9.3(11))");
                              end if;

                           elsif FR.Default_Kind = A_Box_Default then
                              -- RM 12.6(10): box default resolves visible subp with same name at instantiation
                              declare
                                 Cands    : constant Node_Vecs.Vector :=
                                   Lookup_Direct (S, Simple_Name (FN));
                                 Type_Cnt : Natural := 0;
                                 First_TC : Node_Id := Nil_Node_Id;
                              begin
                                 for C of Cands loop
                                    declare
                                       CD : constant Node_Id := Decl_Of_Def_Name (C);
                                    begin
                                       if Node_Valid (CD)
                                         and then Subp_Matches_Formal
                                           (S, FD, CD, Actual_Map, Check_Mode => False)
                                       then
                                          if CD /= First_TC
                                            and then (not Node_Valid (First_TC)
                                                      or else (Get_Node (CD).Sem_Decl /= First_TC
                                                               and then Get_Node (First_TC).Sem_Decl /= CD))
                                          then
                                             Type_Cnt := Type_Cnt + 1;
                                             if Type_Cnt = 1 then
                                                First_TC := CD;
                                             end if;
                                          end if;
                                       end if;
                                       if Node_Valid (CD)
                                         and then Subp_Matches_Formal (S, FD, CD, Actual_Map)
                                       then
                                          if CD /= Target_Subp
                                            and then (not Node_Valid (Target_Subp)
                                                      or else (Get_Node (CD).Sem_Decl /= Target_Subp
                                                               and then Get_Node (Target_Subp).Sem_Decl /= CD))
                                          then
                                             Match_Cnt := Match_Cnt + 1;
                                             if Match_Cnt = 1 then
                                                Target_Subp := CD;
                                             end if;
                                          end if;
                                       end if;
                                    end;
                                 end loop;
                                 if Type_Cnt > 1 then
                                    Match_Cnt := Type_Cnt;
                                 end if;
                              end;
                              if Match_Cnt > 1 then
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "ambiguous box default for generic formal '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.6(10))");
                              elsif not Node_Valid (Target_Subp) then
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "no visible subprogram matches box default for '"
                                    & Name_Text (Simple_Name (FN)) & "' (RM 12.6)");
                              elsif Get_Node (Target_Subp).Is_Abstract then
                                 Sem_Error
                                   (S, Inst_Decl,
                                    "box default subprogram for generic formal '"
                                    & Name_Text (Simple_Name (FN))
                                    & "' cannot be abstract (RM 12.6, 3.9.3(11))");
                              end if;

                           else
                              Sem_Error
                                (S, Inst_Decl,
                                 "missing actual for generic formal subprogram '"
                                 & Name_Text (Simple_Name (FN)) & "' (RM 12.6)");
                           end if;

                           Resolved_Act (K) := Target_Subp;
                           if Node_Valid (Target_Subp) then
                              Actual_Map.Include (FD, Target_Subp);
                              Actual_Map.Include (FN, Target_Subp);
                           end if;
                        end;

                     when A_Formal_Package_Declaration |
                          A_Formal_Package_Declaration_With_Box =>
                        if not Has_Actual (K) then
                           Sem_Error
                             (S, Inst_Decl,
                              "missing actual for generic formal package '"
                              & Name_Text (Simple_Name (FN)) & "' (RM 12.7)");
                        else
                           Act_Expr_N (K) := Act;
                           declare
                              Cands   : constant Node_Vecs.Vector :=
                                Resolve_Name_Candidates (S, Act);
                              Act_Pkg : Node_Id := Nil_Node_Id;
                           begin
                              for C of Cands loop
                                 declare
                                    CD : constant Node_Id :=
                                      Unwind_Package_Renaming (Decl_Of_Def_Name (C));
                                 begin
                                    if Node_Valid (CD)
                                      and then Get_Node (CD).Decl_Kind in
                                        A_Package_Instantiation |
                                        A_Formal_Package_Declaration |
                                        A_Formal_Package_Declaration_With_Box
                                    then
                                       Act_Pkg := CD;
                                       declare
                                          AR : Node_Rec := Get_Node (Act);
                                       begin
                                          AR.Sem_Def  := C;
                                          AR.Sem_Decl := CD;
                                          Set_Node (Act, AR);
                                       end;
                                       exit;
                                    end if;
                                 end;
                              end loop;

                              if not Node_Valid (Act_Pkg) then
                                 Sem_Error
                                   (S, Act,
                                    "actual for formal package must be an instance of the expected generic package (RM 12.7)");
                              else
                                 -- Verify actual is an instance of the same generic template
                                 declare
                                    Want_Gen : constant Node_Id := FR.Sem_Decl;
                                    Act_Gen  : Node_Id := Nil_Node_Id;
                                 begin
                                    if Node_Valid (Get_Node (Act_Pkg).C1) then
                                       Act_Gen := Unwind_Generic_Renaming
                                         (Get_Node (Get_Node (Act_Pkg).C1).Sem_Decl);
                                    end if;
                                    if Node_Valid (Want_Gen) and then Node_Valid (Act_Gen)
                                      and then Act_Gen /= Want_Gen
                                    then
                                       Sem_Error
                                         (S, Act,
                                          "actual package is not an instance of the required generic package (RM 12.7(5))");
                                    elsif FR.Decl_Kind = A_Formal_Package_Declaration
                                      and then Node_Valid (Want_Gen)
                                      and then Has_Sem (Act_Pkg)
                                    then
                                       -- RM 12.7(6-8): Verify all formal package actuals (explicit AND
                                       -- defaulted!) match Act_Pkg's Inst_Actuals.
                                       declare
                                          AP_Info  : constant Sem_Info_Rec := Get_Sem (S, Act_Pkg);
                                          FP_Info  : constant Sem_Info_Rec := Get_Sem (S, FD);
                                          GP_Names : Node_Vecs.Vector;
                                          GP_Decls : Node_Vecs.Vector;

                                          function Unwind_Obj_Decl (N : Node_Id) return Node_Id is
                                             Cur : Node_Id := N;
                                          begin
                                             for Step in 1 .. 16 loop
                                                exit when not Node_Valid (Cur);
                                                declare
                                                   CR : constant Node_Rec := Get_Node (Cur);
                                                begin
                                                   if CR.Elem_Kind = An_Expression then
                                                      if Node_Valid (CR.Sem_Decl) then
                                                         Cur := CR.Sem_Decl;
                                                      elsif Node_Valid (CR.Sem_Def) then
                                                         Cur := Decl_Of_Def_Name (CR.Sem_Def);
                                                      else
                                                         return Nil_Node_Id;
                                                      end if;
                                                   elsif CR.Elem_Kind = A_Declaration
                                                     and then CR.Decl_Kind = An_Object_Renaming_Declaration
                                                     and then Node_Valid (CR.C2)
                                                   then
                                                      Cur := CR.C2;
                                                   else
                                                      return Cur;
                                                   end if;
                                                end;
                                             end loop;
                                             return Cur;
                                          end Unwind_Obj_Decl;

                                          function Unwind_Subp_Decl (N : Node_Id) return Node_Id is
                                             Cur : Node_Id := N;
                                          begin
                                             for Step in 1 .. 16 loop
                                                exit when not Node_Valid (Cur);
                                                declare
                                                   CR : constant Node_Rec := Get_Node (Cur);
                                                begin
                                                   if CR.Elem_Kind = An_Expression then
                                                      if Node_Valid (CR.Sem_Decl) then
                                                         Cur := CR.Sem_Decl;
                                                      elsif Node_Valid (CR.Sem_Def) then
                                                         Cur := Decl_Of_Def_Name (CR.Sem_Def);
                                                      else
                                                         return Nil_Node_Id;
                                                      end if;
                                                   elsif CR.Elem_Kind = A_Declaration
                                                     and then CR.Decl_Kind in
                                                       A_Procedure_Renaming_Declaration
                                                       | A_Function_Renaming_Declaration
                                                     and then Node_Valid (CR.C2)
                                                   then
                                                      Cur := CR.C2;
                                                   else
                                                      return Cur;
                                                   end if;
                                                end;
                                             end loop;
                                             return Cur;
                                          end Unwind_Subp_Decl;

                                          function Unwind_Pkg_Decl (N : Node_Id) return Node_Id is
                                             Cur : Node_Id := N;
                                          begin
                                             for Step in 1 .. 16 loop
                                                exit when not Node_Valid (Cur);
                                                declare
                                                   CR : constant Node_Rec := Get_Node (Cur);
                                                begin
                                                   if CR.Elem_Kind = An_Expression then
                                                      if Node_Valid (CR.Sem_Decl) then
                                                         Cur := CR.Sem_Decl;
                                                      elsif Node_Valid (CR.Sem_Def) then
                                                         Cur := Decl_Of_Def_Name (CR.Sem_Def);
                                                      else
                                                         return Nil_Node_Id;
                                                      end if;
                                                   elsif CR.Elem_Kind = A_Declaration
                                                     and then CR.Decl_Kind = A_Package_Renaming_Declaration
                                                     and then Node_Valid (CR.C2)
                                                   then
                                                      Cur := CR.C2;
                                                   else
                                                      return Cur;
                                                   end if;
                                                end;
                                             end loop;
                                             return Cur;
                                          end Unwind_Pkg_Decl;

                                          function Same_Entity_Or_Inst (A, B : Node_Id) return Boolean is
                                          begin
                                             return Node_Valid (A) and then Node_Valid (B)
                                               and then (A = B
                                                         or else (Get_Node (B).Is_Part_Of_Instance
                                                                  and then Get_Node (B).Sem_Inst_From = A)
                                                         or else (Get_Node (A).Is_Part_Of_Instance
                                                                  and then Get_Node (A).Sem_Inst_From = B));
                                          end Same_Entity_Or_Inst;
                                       begin
                                          Collect_Formal_Params
                                            (Get_Node (Want_Gen).L5, GP_Names, GP_Decls);
                                          declare
                                             Num_GP   : constant Natural := Natural (GP_Names.Length);
                                             Expl_Act : Node_Id_Array (1 .. Num_GP) :=
                                               (others => Nil_Node_Id);
                                             Has_Expl : Boolean_Array (1 .. Num_GP) :=
                                               (others => False);
                                             Pos_AI   : Natural := 0;
                                          begin
                                             for AI in 1 .. List_Length (FR.L2) loop
                                                declare
                                                   FA  : constant Node_Id  := List_Item (FR.L2, AI);
                                                   FAR : constant Node_Rec := Get_Node (FA);
                                                begin
                                                   if not Node_Valid (FAR.C1) then
                                                      Pos_AI := Pos_AI + 1;
                                                      if Pos_AI <= Num_GP then
                                                         Expl_Act (Pos_AI) := FAR.C2;
                                                         Has_Expl (Pos_AI) := True;
                                                      end if;
                                                   else
                                                      for GI in 1 .. Num_GP loop
                                                         if Same_Name
                                                           (Simple_Name (GP_Names (GI)),
                                                            Simple_Name (FAR.C1))
                                                         then
                                                            Expl_Act (GI) := FAR.C2;
                                                            Has_Expl (GI) := True;
                                                            exit;
                                                         end if;
                                                      end loop;
                                                   end if;
                                                end;
                                             end loop;

                                             for GI in 1 .. Num_GP loop
                                                declare
                                                   GP_N    : constant Node_Id := GP_Names (GI);
                                                   FP_F    : constant Node_Id := GP_Decls (GI);
                                                   FP_FK   : constant Declaration_Kinds :=
                                                     Get_Node (FP_F).Decl_Kind;
                                                   Act_Key : constant Node_Id :=
                                                     (if AP_Info.Inst_Actuals.Contains (GP_N) then GP_N
                                                      elsif AP_Info.Inst_Actuals.Contains (FP_F) then FP_F
                                                      else Nil_Node_Id);
                                                   FP_Act_N : Node_Id :=
                                                     (if Has_Expl (GI) then Expl_Act (GI)
                                                      elsif FP_Info.Inst_Actuals.Contains (GP_N)
                                                      then FP_Info.Inst_Actuals.Element (GP_N)
                                                      elsif FP_Info.Inst_Actuals.Contains (FP_F)
                                                      then FP_Info.Inst_Actuals.Element (FP_F)
                                                      else Nil_Node_Id);
                                                begin
                                                   if Node_Valid (Act_Key) then
                                                      if FP_FK = A_Formal_Type_Declaration
                                                        and then Node_Valid (FP_Act_N)
                                                      then
                                                         declare
                                                            Raw_Exp : constant Node_Id :=
                                                              (if Get_Node (FP_Act_N).Elem_Kind = A_Declaration
                                                               then FP_Act_N
                                                               elsif Node_Valid (Get_Node (FP_Act_N).Sem_Type)
                                                               then Get_Node (FP_Act_N).Sem_Type
                                                               elsif Node_Valid (Get_Node (FP_Act_N).Sem_Decl)
                                                               then Get_Node (FP_Act_N).Sem_Decl
                                                               else Resolve_Subtype_Mark (S, FP_Act_N));
                                                            Exp_T : constant Node_Id :=
                                                              Subst_Type (Raw_Exp, Actual_Map);
                                                            Got_T : constant Node_Id :=
                                                              AP_Info.Inst_Actuals.Element (Act_Key);
                                                         begin
                                                            if Node_Valid (Exp_T)
                                                              and then Node_Valid (Got_T)
                                                              and then not Subtypes_Statically_Match
                                                                (S, Exp_T, Got_T)
                                                            then
                                                               Sem_Error
                                                                 (S, Act,
                                                                  "formal package actual type does not statically match instance actual (RM 12.7(6))");
                                                            end if;
                                                         end;
                                                      elsif FP_FK = A_Formal_Object_Declaration then
                                                         if not Node_Valid (FP_Act_N)
                                                           and then Node_Valid (Get_Node (FP_F).C2)
                                                         then
                                                            FP_Act_N := Get_Node (FP_F).C2;
                                                         end if;
                                                         if Node_Valid (FP_Act_N) then
                                                            declare
                                                               FP_Act   : Node_Id := FP_Act_N;
                                                               Inst_Act : constant Node_Id :=
                                                                 AP_Info.Inst_Actuals.Element (Act_Key);
                                                               Raw_D    : constant Node_Id :=
                                                                 Unwind_Obj_Decl (FP_Act);
                                                            begin
                                                               if Node_Valid (Raw_D)
                                                                 and then Actual_Map.Contains (Raw_D)
                                                               then
                                                                  FP_Act := Actual_Map.Element (Raw_D);
                                                               end if;
                                                               if Get_Node (FP_F).Mode_Kind = An_In_Out_Mode then
                                                                  declare
                                                                     D1 : constant Node_Id :=
                                                                       Unwind_Obj_Decl (FP_Act);
                                                                     D2 : constant Node_Id :=
                                                                       Unwind_Obj_Decl (Inst_Act);
                                                                  begin
                                                                     if not Same_Entity_Or_Inst (D1, D2) then
                                                                        Sem_Error
                                                                          (S, Act,
                                                                           "formal package 'in out' actual object does not match instance actual (RM 12.7(6))");
                                                                     end if;
                                                                  end;
                                                               else
                                                                  declare
                                                                     V1      : constant Static_Val :=
                                                                       Eval_Static (S, FP_Act);
                                                                     V2      : constant Static_Val :=
                                                                       Eval_Static (S, Inst_Act);
                                                                     Matched : Boolean := False;
                                                                  begin
                                                                     if V1.Kind = SV_Null
                                                                       or else V2.Kind = SV_Null
                                                                     then
                                                                        Matched :=
                                                                          (V1.Kind = SV_Null
                                                                           and then V2.Kind = SV_Null);
                                                                     elsif V1.Kind /= SV_None
                                                                       or else V2.Kind /= SV_None
                                                                     then
                                                                        Matched := Static_Vals_Equal (V1, V2);
                                                                     else
                                                                        Matched := Same_Entity_Or_Inst
                                                                          (Unwind_Obj_Decl (FP_Act),
                                                                           Unwind_Obj_Decl (Inst_Act));
                                                                     end if;
                                                                     if not Matched then
                                                                        Sem_Error
                                                                          (S, Act,
                                                                           "formal package 'in' actual expression does not match instance actual (RM 12.7(6-8))");
                                                                     end if;
                                                                  end;
                                                               end if;
                                                            end;
                                                         end if;
                                                      elsif FP_FK in
                                                        A_Formal_Procedure_Declaration
                                                        | A_Formal_Function_Declaration
                                                      then
                                                         if Node_Valid (FP_Act_N) then
                                                            declare
                                                               FP_S   : Node_Id := Unwind_Subp_Decl (FP_Act_N);
                                                               Inst_S : constant Node_Id :=
                                                                 Unwind_Subp_Decl
                                                                   (AP_Info.Inst_Actuals.Element (Act_Key));
                                                               FP_S_Par : Node_Id := Nil_Node_Id;
                                                            begin
                                                               if Node_Valid (FP_S)
                                                                 and then Actual_Map.Contains (FP_S)
                                                               then
                                                                  FP_S := Unwind_Subp_Decl
                                                                    (Actual_Map.Element (FP_S));
                                                               end if;
                                                               -- Skip rejecting if defaulted FP_S is an
                                                               -- unsubstituted op of Want_Gen's own formal type.
                                                               if Node_Valid (FP_S) then
                                                                  FP_S_Par := Get_Node (FP_S).Parent;
                                                                  if Node_Valid (FP_S_Par)
                                                                    and then Get_Node (FP_S_Par).Elem_Kind =
                                                                      A_Definition
                                                                  then
                                                                     FP_S_Par := Get_Node (FP_S_Par).Parent;
                                                                  end if;
                                                               end if;
                                                               if Node_Valid (FP_S) and then Node_Valid (Inst_S)
                                                                 and then not (not Has_Expl (GI)
                                                                               and then Node_Valid (FP_S_Par)
                                                                               and then Get_Node (FP_S_Par).Decl_Kind =
                                                                                 A_Formal_Type_Declaration)
                                                                 and then not Same_Entity_Or_Inst (FP_S, Inst_S)
                                                               then
                                                                  Sem_Error
                                                                    (S, Act,
                                                                     "formal package actual subprogram does not match instance actual (RM 12.7(6))");
                                                               end if;
                                                            end;
                                                         end if;
                                                      elsif FP_FK in
                                                        A_Formal_Package_Declaration
                                                        | A_Formal_Package_Declaration_With_Box
                                                      then
                                                         if Node_Valid (FP_Act_N) then
                                                            declare
                                                               FP_P   : Node_Id := Unwind_Pkg_Decl (FP_Act_N);
                                                               Inst_P : constant Node_Id :=
                                                                 Unwind_Pkg_Decl
                                                                   (AP_Info.Inst_Actuals.Element (Act_Key));
                                                            begin
                                                               if Node_Valid (FP_P)
                                                                 and then Actual_Map.Contains (FP_P)
                                                               then
                                                                  FP_P := Unwind_Pkg_Decl
                                                                    (Actual_Map.Element (FP_P));
                                                               end if;
                                                               if Node_Valid (FP_P) and then Node_Valid (Inst_P)
                                                                 and then not Same_Entity_Or_Inst (FP_P, Inst_P)
                                                               then
                                                                  Sem_Error
                                                                    (S, Act,
                                                                     "formal package actual package does not match instance actual (RM 12.7(6))");
                                                               end if;
                                                            end;
                                                         end if;
                                                      end if;
                                                   end if;
                                                end;
                                             end loop;
                                          end;
                                       end;
                                    end if;
                                 end;
                                 Resolved_Act (K) := Act_Pkg;
                                 Actual_Map.Include (FD, Act_Pkg);
                                 Actual_Map.Include (FN, Act_Pkg);
                                 -- Merge formal package instance actuals so subsequent formals
                                 -- referencing H.Elem substitute to Act_Elem (RM 12.7(10)).
                                 if Has_Sem (Act_Pkg) then
                                    Merge_Actual_Map (Actual_Map, Get_Sem (S, Act_Pkg).Inst_Actuals);
                                 end if;
                              end if;
                           end;
                        end if;

                     when others =>
                        null;
                  end case;
               end;
            end loop;

            -- =================================================================
            -- Step 3: Deep-clone generic spec (body is cloned in Step 6 / later)
            -- =================================================================
            declare
               Node_Map    : Node_Node_Maps.Map;
               Cloned_Spec : Node_Id;
            begin
               Cloned_Spec := Clone_Subtree
                 (Root      => Gen_Spec,
                  Dest_Unit => Rec.Unit,
                  New_Par   => Inst_Decl,
                  Node_Map  => Node_Map,
                  Mark_Inst => True);

               Reset_Cloned_Semantics (Cloned_Spec);

               -- Transform cloned generic spec into a concrete instance spec
               declare
                  CSR      : Node_Rec := Get_Node (Cloned_Spec);
                  Spec_Def : constant Node_Id := First_Def_Name (Cloned_Spec);
               begin
                  case Rec.Decl_Kind is
                     when A_Package_Instantiation =>
                        CSR.Decl_Kind := A_Package_Declaration;
                     when A_Procedure_Instantiation =>
                        CSR.Decl_Kind := A_Procedure_Declaration;
                     when A_Function_Instantiation =>
                        CSR.Decl_Kind := A_Function_Declaration;
                     when others =>
                        null;
                  end case;
                  CSR.L5                  := Empty_Slice;
                  CSR.Is_Part_Of_Instance := True;
                  CSR.Sem_Inst_From       := Gen_Spec;
                  Set_Node (Cloned_Spec, CSR);

                  if Node_Valid (Spec_Def) and then Node_Valid (Inst_Def) then
                     declare
                        SDR : Node_Rec := Get_Node (Spec_Def);
                     begin
                        SDR.Name := Simple_Name (Inst_Def);
                        Set_Node (Spec_Def, SDR);
                     end;
                  end if;
               end;

               -- Link instantiation node <-> cloned spec + record Inst_Actuals & Inst_Parent_Pkg
               Rec.Sem_Decl := Cloned_Spec;
               Rec.Sem_Body := Nil_Node_Id;
               Set_Node (Inst_Decl, Rec);

               declare
                  Info : Sem_Info_Rec := Get_Sem (S, Inst_Decl);
               begin
                  Info.Inst_Actuals    := Actual_Map;
                  Info.Inst_Parent_Pkg := Inst_Parent_Pkg;
                  Put_Sem (S, Inst_Decl, Info);
               end;

               -- ===============================================================
               -- Step 4: Bind formals to actuals in instance scope & analyze spec
               -- ===============================================================
               -- RM 12.3(11): Make the template's enclosing/ancestor package declarations
               -- visible in an outer scope so the instance name and formals can legally
               -- hide sibling entities in the template's parent package.
               Push_Scope (S, SK_Unit_Env, Owner => Nil_Node_Id, Bump_Acc => False);
               Open_Template_Ancestors (S, Gen_Spec, Inst_Parent_Pkg, Include_Body => False);

               Push_Scope (S, SK_Generic, Owner => Inst_Decl, Bump_Acc => False);

               declare
                  Formal_Alias_Defs : Node_Vecs.Vector;
                  Formal_Objs       : Node_Vecs.Vector;
               begin
                  for K in 1 .. Num_Formals loop
                     declare
                        FD    : constant Node_Id  := Formal_Decls (K);
                        FN    : constant Node_Id  := Formal_Names (K);
                        FR    : constant Node_Rec := Get_Node (FD);
                        Act_D : constant Node_Id  := Resolved_Act (K);
                        Alias : constant Node_Id  := New_Node (Rec.Unit, A_Declaration, Rec.Span);
                        ADef  : constant Node_Id  := New_Node (Rec.Unit, A_Defining_Name, Rec.Span);
                        AR    : Node_Rec := Get_Node (Alias);
                        ADR   : Node_Rec := Get_Node (ADef);
                     begin
                        ADR.Def_Name_Kind       := Get_Node (FN).Def_Name_Kind;
                        ADR.Op_Kind             := Get_Node (FN).Op_Kind;
                        ADR.Name                := Simple_Name (FN);
                        ADR.Parent              := Alias;
                        ADR.Sem_Decl            := Alias;
                        ADR.Is_Part_Of_Implicit := True;
                        ADR.Is_Part_Of_Instance := True;
                        ADR.Sem_Inst_From       := FN;

                        AR.Parent               := Inst_Decl;
                        AR.L1                   := Make_List_1 (ADef, Parent => Alias);
                        AR.Is_Part_Of_Implicit  := True;
                        AR.Is_Part_Of_Instance  := True;
                        AR.Sem_Inst_From        := FD;

                        case FR.Decl_Kind is
                           when A_Formal_Type_Declaration =>
                              AR.Decl_Kind := A_Subtype_Declaration;
                              if Node_Valid (Act_D) then
                                 -- Build synthetic subtype indication so Unwind_One_Subtype works
                                 declare
                                    SI  : constant Node_Id :=
                                      New_Node (Rec.Unit, A_Definition, Rec.Span);
                                    SIR : Node_Rec := Get_Node (SI);
                                 begin
                                    SIR.Def_Kind            := A_Subtype_Indication;
                                    SIR.C1                  := Act_Expr_N (K);
                                    SIR.Sem_Type            := Act_D;
                                    SIR.Parent              := Alias;
                                    SIR.Is_Part_Of_Implicit := True;
                                    SIR.Is_Part_Of_Instance := True;
                                    Set_Node (SI, SIR);
                                    AR.C2 := SI;
                                 end;
                                 AR.Sem_Type          := Act_D;
                                 AR.Sem_Base_Type     := Base_Type_Decl (Act_D);
                                 AR.Sem_Root_Type     := Root_Type_Decl (Act_D);
                                 AR.Is_Tagged         := Is_Tagged (Act_D);
                                 AR.Is_Limited        := Is_Limited (Act_D);
                                 AR.Is_Abstract       := Is_Abstract_Type (Act_D);
                                 AR.Is_Class_Wide     := Is_Class_Wide (Act_D);
                                 -- RM 4.9(26): Formal scalar type instantiated with a static
                                 -- actual subtype becomes a static subtype in the instance.
                                 if Is_Scalar (Act_D) and then not Has_Sem (Act_D) then
                                    Compute_Static_Bounds (S, Act_D);
                                 end if;
                                 AR.Is_Static_Subtype := Get_Node (Act_D).Is_Static_Subtype;
                                 ADR.Sem_Type         := Alias;
                                 Set_Node (Alias, AR);
                                 Set_Node (ADef, ADR);
                                 if Has_Sem (Act_D) then
                                    Put_Sem (S, Alias, Get_Sem (S, Act_D));
                                 end if;
                                 Copy_Owner_Syms (S, Full_Type_Decl (Act_D), Alias, Copy_Priv => True);
                                 Add_Use_Type (S, Act_D);
                                 -- RM 12.5.1(21): For formal derived types, expose Act_D's
                                 -- primitive operations in the instantiation scope.
                                 if Node_Valid (FR.C2) then
                                    if Get_Node (FR.C2).Formal_Type_Kind =
                                      A_Formal_Derived_Type_Definition
                                    then
                                       Enter_Actual_Derived_Primitives (S, Act_D, FD, Actual_Map);
                                    elsif Get_Node (FR.C2).Formal_Type_Kind in
                                      A_Formal_Private_Type_Definition
                                      | A_Formal_Tagged_Private_Type_Definition
                                      and then not Is_Limited (FD)
                                    then
                                       Enter_Actual_Primitive_Eq (S, Act_D);
                                    end if;
                                 end if;
                              else
                                 Set_Node (Alias, AR);
                                 Set_Node (ADef, ADR);
                              end if;
                              Enter_Decl (S, ADef, Allow_Over => False, Check_Homo => False);
                              Formal_Alias_Defs.Append (ADef);

                           when A_Formal_Object_Declaration =>
                              declare
                                 Exp_T    : constant Node_Id := Subst_Type (FR.Sem_Type, Actual_Map);
                                 Is_C     : constant Boolean :=
                                   (FR.Mode_Kind in A_Default_In_Mode | An_In_Mode);
                                 Init_N   : Node_Id := Act_Expr_N (K);
                              begin
                                 -- If using default expression from generic template, clone and
                                 -- re-resolve in SK_Generic so earlier formals bind to aliases.
                                 if Is_C and then not Has_Actual (K) and then Node_Valid (FR.C2) then
                                    declare
                                       Def_Map : Node_Node_Maps.Map;
                                       Cloned_Def : constant Node_Id :=
                                         Clone_Subtree
                                           (Root      => FR.C2,
                                            Dest_Unit => Rec.Unit,
                                            New_Par   => Alias,
                                            Node_Map  => Def_Map,
                                            Mark_Inst => True);
                                       Ignored : Node_Id;
                                    begin
                                       Reset_Cloned_Semantics (Cloned_Def);
                                       Ignored := Resolve_Expr (S, Cloned_Def, Expected_T => Exp_T);
                                       pragma Unreferenced (Ignored);
                                       Init_N := Cloned_Def;
                                    end;
                                 end if;

                                 if Is_C then
                                    AR.Decl_Kind := A_Constant_Declaration;
                                 else
                                    AR.Decl_Kind := An_Object_Renaming_Declaration;
                                 end if;
                                 AR.C2           := Init_N;
                                 AR.Sem_Type     := Exp_T;
                                 AR.Sem_Decl     := Act_D;
                                 AR.Is_Constant  := Is_C;
                                 -- RM 3.10(9), 12.4(9): generic formal object of a tagged type is aliased
                                 if Node_Valid (Exp_T) and then Is_Tagged (Exp_T) then
                                    AR.Is_Aliased  := True;
                                    ADR.Is_Aliased := True;
                                 end if;
                                 ADR.Sem_Type    := Exp_T;
                                 ADR.Is_Constant := Is_C;
                                 if Is_C and then Node_Valid (Init_N) then
                                    if not Has_Sem (Init_N) then
                                       declare
                                          Ign_SV : constant Static_Val := Eval_Static (S, Init_N);
                                          pragma Unreferenced (Ign_SV);
                                       begin
                                          null;
                                       end;
                                    end if;
                                    if Has_Sem (Init_N) then
                                       Put_Sem (S, Alias, Get_Sem (S, Init_N));
                                       Put_Sem (S, ADef, Get_Sem (S, Init_N));
                                       AR.Is_Static_Expr  := Get_Node (Init_N).Is_Static_Expr;
                                       ADR.Is_Static_Expr := AR.Is_Static_Expr;
                                    end if;
                                 end if;
                                 Set_Node (Alias, AR);
                                 Set_Node (ADef, ADR);
                                 Enter_Decl (S, ADef, Allow_Over => False, Check_Homo => False);
                                 Formal_Alias_Defs.Append (ADef);
                                 Formal_Objs.Append (Alias);
                              end;

                           when A_Formal_Procedure_Declaration | A_Formal_Function_Declaration =>
                              if FR.Decl_Kind = A_Formal_Function_Declaration then
                                 AR.Decl_Kind := A_Function_Renaming_Declaration;
                                 AR.Sem_Type  := Subst_Type (FR.Sem_Type, Actual_Map);
                              else
                                 AR.Decl_Kind := A_Procedure_Renaming_Declaration;
                              end if;
                              AR.Is_Part_Of_Instance := True;
                              AR.Sem_Decl := Act_D;
                              -- RM 12.6(8), 12.3(13): Formal subprogram alias keeps the formal's
                              -- own parameter names and defaults, with formal types substituted.
                              declare
                                 P_Map  : Node_Node_Maps.Map;
                                 New_Ps : Node_Vecs.Vector;
                              begin
                                 for PI in 1 .. List_Length (FR.L2) loop
                                    declare
                                       OP : constant Node_Id := List_Item (FR.L2, PI);
                                       NP : constant Node_Id :=
                                         Clone_Subtree (OP, Rec.Unit, Alias, P_Map);
                                       PR : Node_Rec := Get_Node (NP);
                                       ST : constant Node_Id := Subst_Type (PR.Sem_Type, Actual_Map);
                                    begin
                                       PR.Sem_Type := ST;
                                       Set_Node (NP, PR);
                                       if Node_Valid (PR.C1) and then Node_Valid (ST) then
                                          declare
                                             C1R : Node_Rec := Get_Node (PR.C1);
                                          begin
                                             C1R.Sem_Type := ST;
                                             C1R.Sem_Decl := ST;
                                             Set_Node (PR.C1, C1R);
                                          end;
                                       end if;
                                       if Node_Valid (PR.C2) then
                                          declare
                                             Dummy_DT : constant Node_Id :=
                                               Resolve_Expr (S, PR.C2, Expected_T => ST);
                                             pragma Unreferenced (Dummy_DT);
                                          begin
                                             null;
                                          end;
                                       end if;
                                       for PJ in 1 .. List_Length (PR.L1) loop
                                          declare
                                             PN  : constant Node_Id := List_Item (PR.L1, PJ);
                                             PNR : Node_Rec := Get_Node (PN);
                                          begin
                                             PNR.Sem_Type := ST;
                                             PNR.Sem_Decl := NP;
                                             Set_Node (PN, PNR);
                                          end;
                                       end loop;
                                       New_Ps.Append (NP);
                                    end;
                                 end loop;
                                 AR.L2 := Make_List (New_Ps, Parent => Alias);
                              end;
                              AR.C1 := FR.C1;
                              if Node_Valid (Act_Expr_N (K))
                                and then Get_Node (Act_Expr_N (K)).Elem_Kind = An_Expression
                                and then Get_Node (Act_Expr_N (K)).Expr_Kind = An_Attribute_Reference
                              then
                                 AR.C2 := Act_Expr_N (K);
                              elsif Node_Valid (Act_D) then
                                 declare
                                    Src_Subp : Node_Id := Act_D;
                                 begin
                                    if Get_Node (Act_D).Decl_Kind in
                                      A_Procedure_Instantiation | A_Function_Instantiation
                                      and then Node_Valid (Get_Node (Act_D).Sem_Decl)
                                    then
                                       Src_Subp := Get_Node (Act_D).Sem_Decl;
                                    end if;
                                    if Get_Node (Act_D).Decl_Kind = An_Entry_Declaration
                                      and then Node_Valid (Act_Expr_N (K))
                                    then
                                       AR.C2 := Act_Expr_N (K);
                                    end if;
                                    if not Node_Valid (AR.Sem_Type) then
                                       AR.Sem_Type := Get_Node (Src_Subp).Sem_Type;
                                    end if;
                                 end;
                              end if;
                              ADR.Sem_Type := AR.Sem_Type;
                              Set_Node (Alias, AR);
                              Set_Node (ADef, ADR);
                              Enter_Decl (S, ADef, Allow_Over => True, Check_Homo => False);
                              Formal_Alias_Defs.Append (ADef);
                              if FR.Decl_Kind = A_Formal_Function_Declaration then
                                 declare
                                    Neq_Def : Node_Id;
                                 begin
                                    A95_Sem.Decls.Synthesize_Implicit_Neq
                                      (S, Alias, Neq_Def, Allow_Implicit => True);
                                    if Node_Valid (Neq_Def) then
                                       Formal_Alias_Defs.Append (Neq_Def);
                                    end if;
                                 end;
                              end if;

                           when A_Formal_Package_Declaration |
                                A_Formal_Package_Declaration_With_Box =>
                              AR.Decl_Kind := A_Package_Renaming_Declaration;
                              AR.Sem_Decl  := Act_D;
                              Set_Node (Alias, AR);
                              Set_Node (ADef, ADR);
                              -- RM 12.7(10): Only a formal package with (<>) exposes the
                              -- template's formal parameters as visible declarations.
                              if Node_Valid (Act_D)
                                and then FR.Decl_Kind = A_Formal_Package_Declaration_With_Box
                                and then Has_Sem (Act_D)
                                and then not Get_Sem (S, Act_D).Formal_Alias_Defs.Is_Empty
                              then
                                 Copy_Owner_Syms (S, Act_D, Alias, Copy_Priv => True);
                                 for FDef of Get_Sem (S, Act_D).Formal_Alias_Defs loop
                                    Add_Owner_Sym (S, Alias, FDef, Is_Private => False);
                                 end loop;
                              end if;
                              Enter_Decl (S, ADef, Allow_Over => False, Check_Homo => False);
                              Formal_Alias_Defs.Append (ADef);

                           when others =>
                              null;
                        end case;
                     end;
                  end loop;

                  -- Save formal alias & object metadata on Inst_Decl (for codegen & deferred bodies)
                  declare
                     Inst_Info : Sem_Info_Rec := Get_Sem (S, Inst_Decl);
                  begin
                     Inst_Info.Formal_Obj_Decls  := Formal_Objs;
                     Inst_Info.Formal_Alias_Defs := Formal_Alias_Defs;
                     Inst_Info.Inst_Parent_Pkg   := Inst_Parent_Pkg;
                     Put_Sem (S, Inst_Decl, Inst_Info);
                  end;

                  -- Run semantic analysis on the cloned spec
                  declare
                     Prev_In_Gen_D : constant Boolean := S.In_Generic_Decl;
                     Prev_In_Gen_B : constant Boolean := S.In_Generic_Body;
                  begin
                     S.In_Generic_Decl := False;
                     S.In_Generic_Body := False;

                     Replay_Formal_Use_Clauses (S, Gen_Spec);

                     case Rec.Decl_Kind is
                        when A_Package_Instantiation =>
                           -- RM 7.1(6), 12.3(13): Generic formal parameters of an ordinary
                           -- package instantiation are NOT exported in its public Vis_Syms.
                           A95_Sem.Decls.Analyze_Package_Decl (S, Cloned_Spec);

                        when A_Procedure_Instantiation | A_Function_Instantiation =>
                           A95_Sem.Decls.Analyze_Subp_Decl (S, Cloned_Spec);

                        when others =>
                           null;
                     end case;

                     S.In_Generic_Decl := Prev_In_Gen_D;
                     S.In_Generic_Body := Prev_In_Gen_B;
                  end;
               end;

               Pop_Scope (S);
               Pop_Scope (S);

               -- ===============================================================
               -- Step 5: Register instantiated entity in enclosing scope
               -- ===============================================================
               case Rec.Decl_Kind is
                  when A_Package_Instantiation =>
                     Copy_Owner_Syms (S, Cloned_Spec, Inst_Decl, Copy_Priv => True);
                     Rec := Get_Node (Inst_Decl);
                     Rec.Sem_Type := Cloned_Spec;
                     Set_Node (Inst_Decl, Rec);
                     if Node_Valid (Inst_Def) and then not Already_In_Current_Scope (S, Inst_Def) then
                        Enter_Decl (S, Inst_Def, Allow_Over => False, Check_Homo => True);
                     end if;

                  when A_Procedure_Instantiation | A_Function_Instantiation =>
                     Rec := Get_Node (Inst_Decl);
                     Rec.Sem_Type := Get_Node (Cloned_Spec).Sem_Type;
                     Set_Node (Inst_Decl, Rec);
                     if Node_Valid (Inst_Def) and then not Already_In_Current_Scope (S, Inst_Def) then
                        Enter_Decl (S, Inst_Def, Allow_Over => True, Check_Homo => True);
                     end if;
                     if not S.Scopes.Is_Empty
                       and then (S.Scopes.Last_Element.Kind in SK_Package_Vis | SK_Package_Priv
                                 or else (S.Scopes.Last_Element.Kind = SK_Generic
                                          and then Node_Valid (S.Scopes.Last_Element.Owner_Node)
                                          and then Get_Node (S.Scopes.Last_Element.Owner_Node).Decl_Kind =
                                            A_Generic_Package_Declaration))
                     then
                        Register_Primitive_Op (S, Inst_Decl);
                     end if;

                  when others =>
                     null;
               end case;

               -- ===============================================================
               -- Step 6: Clone & analyze generic body now, or defer until body arrives
               -- ===============================================================
               if Node_Valid (Gen_Body) then
                  Clone_And_Analyze_Inst_Body
                    (S, Inst_Decl, Gen_Spec, Gen_Body, Already_Guarded => True);
               else
                  S.Pending_Insts.Append (Inst_Decl);
               end if;
            end;
         end;
      end;

         S.Active_Gen_Insts.Exclude (Gen_Spec);
      exception
         when others =>
            S.Active_Gen_Insts.Exclude (Gen_Spec);
            raise;
      end;
   end Analyze_Generic_Instantiation;

   procedure Complete_Pending_Instantiations
     (S        : in out Sem_Context;
      Gen_Spec : Node_Id;
      Gen_Body : Node_Id)
   is
      Idx : Positive := 1;
   begin
      if not Node_Valid (Gen_Spec) or else not Node_Valid (Gen_Body) then
         return;
      end if;

      while Idx <= Natural (S.Pending_Insts.Length) loop
         declare
            Inst : constant Node_Id := S.Pending_Insts.Element (Idx);
         begin
            if Node_Valid (Inst) then
               declare
                  IR         : constant Node_Rec := Get_Node (Inst);
                  Target_Gen : Node_Id := Nil_Node_Id;
               begin
                  if not Node_Valid (IR.Sem_Body) and then Node_Valid (IR.Sem_Decl) then
                     Target_Gen := Get_Node (IR.Sem_Decl).Sem_Inst_From;
                  end if;
                  if Node_Valid (Target_Gen) and then Target_Gen = Gen_Spec then
                     Clone_And_Analyze_Inst_Body (S, Inst, Gen_Spec, Gen_Body);
                  end if;
               end;
            end if;
         end;
         Idx := Idx + 1;
      end loop;
   end Complete_Pending_Instantiations;

end A95_Sem.Generics;
