-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 declarations (Chapters 3, 6, 7, 8, 9, 10, 11, 13):
-- types, subtypes, objects, numbers, subprograms, packages, tasks,
-- protected types/objects, entries, renamings, rep clauses, and pragmas.

with Ada.Containers.Vectors;
with Asis; use Asis;
with A95_Univ; use A95_Univ;
with A95_Sem.Exprs; use A95_Sem.Exprs;
with A95_Sem.Generics;
with A95_Sem.Scopes; use A95_Sem.Scopes;
with A95_Sem.Stmts;
with A95_Sem.Types; use A95_Sem.Types;

package body A95_Sem.Decls is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   -- Resolve a simple or dotted name node to its target defining name(s)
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
                          A_Character_Literal | An_Enumeration_Literal
      then
         return Lookup_Direct (S, Rec.Name);
      elsif Rec.Expr_Kind = A_Selected_Component
        and then Node_Valid (Rec.C1)
        and then Node_Valid (Rec.C2)
      then
         declare
            Pref_Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C1);
            Owner      : Node_Id := Nil_Node_Id;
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
                           Owner := PD;
                           exit;
                        elsif PR.Decl_Kind in
                          A_Package_Renaming_Declaration | A_Package_Instantiation |
                          A_Formal_Package_Declaration |
                          A_Formal_Package_Declaration_With_Box
                        then
                           Owner := Resolve_Owner (S, PD);
                           exit;
                        elsif PR.Decl_Kind in
                          A_Task_Type_Declaration | A_Single_Task_Declaration |
                          A_Protected_Type_Declaration | A_Single_Protected_Declaration
                        then
                           Owner := PD;
                           exit;
                        elsif Node_Valid (PR.Sem_Type) then
                           Owner := Full_Type_Decl (PR.Sem_Type);
                           if Is_Access (Owner) then
                              Owner := Full_Type_Decl (Designated_Type (Owner));
                           end if;
                           exit;
                        end if;
                     end;
                  end if;
               end;
            end loop;

            if Node_Valid (Owner) then
               declare
                  Inc_Priv : constant Boolean := Can_See_Private_Part (S, Owner);
               begin
                  return Lookup_Selected
                    (S, Owner, Get_Node (Rec.C2).Name, Include_Priv => Inc_Priv);
               end;
            end if;

            -- RM 4.1.3(13): Expanded name whose prefix denotes an enclosing construct
            -- (block statement, subprogram body, task body, loop, accept statement).
            declare
               Sel_Key : constant Name_Id := Intern_Lower (Name_Text (Get_Node (Rec.C2).Name));
               Pfx_Low : constant Name_Id :=
                 (if Get_Node (Rec.C1).Expr_Kind = An_Identifier
                  then Intern_Lower (Name_Text (Get_Node (Rec.C1).Name))
                  else Nil_Name_Id);
            begin
               if Sel_Key /= Nil_Name_Id then
                  for PC of Pref_Cands loop
                     declare
                        P_Own : constant Node_Id := Get_Node (PC).Parent;
                     begin
                        for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                           declare
                              Sc : constant Scope_Rec := S.Scopes.Element (I);
                           begin
                              if Node_Valid (Sc.Owner_Node)
                                and then (Sc.Owner_Node = P_Own
                                          or else Get_Node (Sc.Owner_Node).Sem_Decl = P_Own)
                              then
                                 declare
                                    Pos : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Sel_Key);
                                 begin
                                    if Name_Nodes_Maps.Has_Element (Pos) then
                                       return Name_Nodes_Maps.Element (Pos);
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end loop;
                  -- Also match enclosing named block/loop/subprogram directly by name
                  if Pfx_Low /= Nil_Name_Id then
                     for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                        declare
                           Sc : constant Scope_Rec := S.Scopes.Element (I);
                        begin
                           if Node_Valid (Sc.Owner_Node) then
                              declare
                                 ORec : constant Node_Rec := Get_Node (Sc.Owner_Node);
                                 ONm  : Name_Id := Nil_Name_Id;
                              begin
                                 if ORec.Elem_Kind = A_Statement and then Node_Valid (ORec.C1)
                                   and then Get_Node (ORec.C1).Elem_Kind = A_Defining_Name
                                 then
                                    ONm := Intern_Lower (Name_Text (Get_Node (ORec.C1).Name));
                                 elsif ORec.Elem_Kind = A_Declaration then
                                    declare
                                       FD : constant Node_Id := First_Def_Name (Sc.Owner_Node);
                                    begin
                                       if Node_Valid (FD) then
                                          ONm := Intern_Lower (Name_Text (Simple_Name (FD)));
                                       end if;
                                    end;
                                 end if;
                                 if ONm = Pfx_Low then
                                    declare
                                       Pos : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Sel_Key);
                                    begin
                                       if Name_Nodes_Maps.Has_Element (Pos) then
                                          return Name_Nodes_Maps.Element (Pos);
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                  end if;
               end if;
            end;
         end;
      end if;

      return Empty;
   end Resolve_Name_Candidates;

   function Current_Scope_Kind (S : Sem_Context) return Scope_Kind is
   begin
      if S.Scopes.Is_Empty then
         return SK_Standard;
      end if;
      return S.Scopes.Last_Element.Kind;
   end Current_Scope_Kind;

   function Enclosing_Protected_Owner (S : Sem_Context) return Node_Id is
   begin
      for I in reverse 1 .. Natural (S.Scopes.Length) loop
         case S.Scopes (I).Kind is
            when SK_Protected =>
               return S.Scopes (I).Owner_Node;
            when SK_Package_Vis | SK_Package_Priv | SK_Package_Body |
                 SK_Subprogram | SK_Task | SK_Entry =>
               return Nil_Node_Id;
            when others =>
               null;
         end case;
      end loop;
      return Nil_Node_Id;
   end Enclosing_Protected_Owner;

   -- Compute power of 10 scale for decimal fixed point delta (RM 3.5.9(7))
   -- Delta must equal 10 ** (-Scale) for some integer Scale.
   procedure Check_Decimal_Delta
     (Delta_R : Univ_Real;
      Scale   : out Integer;
      Ok      : out Boolean)
   is
      Ten : constant Big_Int := From_I64 (10);
      Cur : Big_Int;
   begin
      Scale := 0;
      Ok    := False;
      if Delta_R <= Real_Zero then
         return;
      end if;

      if Delta_R.Num = One then
         -- Delta = 1 / Den; check Den is power of 10
         Cur := Delta_R.Den;
         while Cur > One loop
            if not Is_Zero (Cur rem Ten) then
               return;
            end if;
            Cur   := Cur / Ten;
            Scale := Scale + 1;
         end loop;
         Ok := (Cur = One);
      elsif Delta_R.Den = One then
         -- Delta = Num / 1; check Num is power of 10
         Cur := Delta_R.Num;
         while Cur > One loop
            if not Is_Zero (Cur rem Ten) then
               return;
            end if;
            Cur   := Cur / Ten;
            Scale := Scale - 1;
         end loop;
         Ok := (Cur = One);
      end if;
   end Check_Decimal_Delta;

   -- Analyze a parameter profile list (for subprograms, entries, access-to-subp)
   procedure Analyze_Param_Profile
     (S              : in out Sem_Context;
      Params         : List_Slice;
      Is_Function    : Boolean;
      Enter_In_Scope : Boolean)
   is
      Pushed_Tmp : Boolean := False;
   begin
      -- RM 8.3(12,15,17): Earlier formal parameters in the same formal_part hide
      -- outer homographs from subsequent parameter specifications (e.g. default
      -- expressions and subtype marks).
      if not Enter_In_Scope and then List_Length (Params) > 1 then
         Push_Scope (S, SK_Subprogram, Owner => Nil_Node_Id, Bump_Acc => False);
         Pushed_Tmp := True;
      end if;

      for I in 1 .. List_Length (Params) loop
         declare
            P : constant Node_Id := List_Item (Params, I);
         begin
            if Node_Valid (P) then
               declare
                  PR : Node_Rec := Get_Node (P);
                  PT : Node_Id  := Nil_Node_Id;
               begin
                  if PR.Trait_Kind = An_Access_Definition_Trait then
                     declare
                        Desig_T : constant Node_Id := Resolve_Subtype_Mark (S, PR.C1);
                     begin
                        PT := Make_Anon_Access_Type
                          (S, PR.Unit, PR.Span, Desig_T, PR.C1, S.Cur_Acc_Level);
                     end;
                  elsif Node_Valid (PR.C1) then
                     PT := Resolve_Subtype_Mark (S, PR.C1);
                     -- RM 3.10.1(8): Incomplete type cannot be used as non-access formal parameter
                     if Node_Valid (PT) and then Is_Incomplete (PT) then
                        Sem_Error
                          (S, PR.C1,
                           "incomplete type cannot be used as a non-access parameter subtype (RM 3.10.1(8))");
                     end if;
                  end if;

                  -- RM 6.1(18): Ada 95 functions may only have 'in' (or access) parameters
                  if Is_Function and then PR.Mode_Kind in An_Out_Mode | An_In_Out_Mode then
                     Sem_Error
                       (S, P,
                        "Ada 95 function parameters must have mode 'in' or be access parameters (RM 6.1(18))");
                  end if;

                  if Node_Valid (PR.C2) then
                     if PR.Mode_Kind in An_Out_Mode | An_In_Out_Mode then
                        Sem_Error
                          (S, PR.C2,
                           "default expression is only allowed for 'in' parameters (RM 6.1(17))");
                     else
                        declare
                           Def_T : constant Node_Id :=
                             Resolve_Expr (S, PR.C2, Expected_T => PT);

                           function Expr_Refs_Same_Formal_Part (N : Node_Id; Depth : Natural) return Boolean is
                              NR : Node_Rec;
                           begin
                              if not Node_Valid (N) or else Depth > 32 then
                                 return False;
                              end if;
                              NR := Get_Node (N);
                              if Node_Valid (NR.Sem_Decl) then
                                 for K in 1 .. I loop
                                    if List_Item (Params, K) = NR.Sem_Decl then
                                       return True;
                                    end if;
                                 end loop;
                              end if;
                              if Expr_Refs_Same_Formal_Part (NR.C1, Depth + 1)
                                or else Expr_Refs_Same_Formal_Part (NR.C2, Depth + 1)
                                or else Expr_Refs_Same_Formal_Part (NR.C3, Depth + 1)
                              then
                                 return True;
                              end if;
                              for LI in 1 .. List_Length (NR.L1) loop
                                 if Expr_Refs_Same_Formal_Part (List_Item (NR.L1, LI), Depth + 1) then
                                    return True;
                                 end if;
                              end loop;
                              for LI in 1 .. List_Length (NR.L2) loop
                                 if Expr_Refs_Same_Formal_Part (List_Item (NR.L2, LI), Depth + 1) then
                                    return True;
                                 end if;
                              end loop;
                              return False;
                           end Expr_Refs_Same_Formal_Part;
                        begin
                           if Expr_Refs_Same_Formal_Part (PR.C2, 0) then
                              Sem_Error
                                (S, PR.C2,
                                 "default expression cannot reference another formal parameter of the same formal part (RM 6.1(21), 8.3(17))");
                           elsif Node_Valid (PT) and then Node_Valid (Def_T)
                             and then not Types_Match (S, Def_T, PT)
                           then
                              Sem_Error
                                (S, PR.C2,
                                 "default parameter expression type mismatch (RM 6.1)");
                           end if;
                        end;
                     end if;
                  end if;

                  PR.Sem_Type      := PT;
                  PR.Sem_Acc_Level := S.Cur_Acc_Level;
                  PR.Is_Constant   := (PR.Mode_Kind in A_Default_In_Mode | An_In_Mode);
                  Set_Node (P, PR);

                  for J in 1 .. List_Length (PR.L1) loop
                     declare
                        DN : constant Node_Id := List_Item (PR.L1, J);
                        DR : Node_Rec := Get_Node (DN);
                     begin
                        DR.Sem_Type      := PT;
                        DR.Sem_Decl      := P;
                        DR.Sem_Acc_Level := S.Cur_Acc_Level;
                        DR.Is_Constant   := PR.Is_Constant;
                        Set_Node (DN, DR);
                        if Enter_In_Scope or else Pushed_Tmp then
                           Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;

      if Pushed_Tmp then
         Pop_Scope (S);
      end if;
   end Analyze_Param_Profile;

   function Count_Params (Params : List_Slice) return Natural is
      Total : Natural := 0;
   begin
      for I in 1 .. List_Length (Params) loop
         declare
            P : constant Node_Id := List_Item (Params, I);
         begin
            if Node_Valid (P) then
               Total := Total + List_Length (Get_Node (P).L1);
            end if;
         end;
      end loop;
      return Total;
   end Count_Params;

   -- True when the current scope is a package or generic package specification
   -- (visible or private part), where primitive operations are declared (RM 3.2.3).
   function In_Package_Spec_Scope (S : Sem_Context) return Boolean is
      K : constant Scope_Kind := Current_Scope_Kind (S);
   begin
      if K in SK_Package_Vis | SK_Package_Priv then
         return True;
      elsif K = SK_Generic
        and then not S.Scopes.Is_Empty
        and then Node_Valid (S.Scopes.Last_Element.Owner_Node)
        and then Get_Node (S.Scopes.Last_Element.Owner_Node).Decl_Kind =
          A_Generic_Package_Declaration
      then
         return True;
      end if;
      return False;
   end In_Package_Spec_Scope;

   -- Saturating 64-bit integer arithmetic & alignment/size helpers (RM 13.3)
   function Sat_Add (A, B : Integer_64) return Integer_64 is
   begin
      if A <= 0 then
         return B;
      elsif B <= 0 then
         return A;
      elsif A > Integer_64'Last - B then
         return Integer_64'Last;
      else
         return A + B;
      end if;
   end Sat_Add;

   function Sat_Mul (A, B : Integer_64) return Integer_64 is
   begin
      if A <= 0 or else B <= 0 then
         return 0;
      elsif A > Integer_64'Last / B then
         return Integer_64'Last;
      else
         return A * B;
      end if;
   end Sat_Mul;

   function Is_Power_Of_Two (V : Integer_64) return Boolean is
   begin
      return V > 0 and then (Unsigned_64 (V) and (Unsigned_64 (V) - 1)) = 0;
   end Is_Power_Of_Two;

   -- True when the user directly specified a 'Size clause on T (tracked on T's defining name)
   function Has_Explicit_Size (S : Sem_Context; T : Node_Id) return Boolean is
      Def : constant Node_Id := First_Def_Name (T);
   begin
      if Node_Valid (Def) and then Has_Sem (Def) and then Get_Sem (S, Def).Has_Size then
         return True;
      end if;
      if Node_Valid (T) and then Get_Node (T).Decl_Kind = A_Subtype_Declaration then
         declare
            BT  : constant Node_Id := Base_Type_Decl (T);
            BDef : constant Node_Id := First_Def_Name (BT);
         begin
            if Node_Valid (BDef) and then Has_Sem (BDef) and then Get_Sem (S, BDef).Has_Size then
               return True;
            end if;
         end;
      end if;
      return False;
   end Has_Explicit_Size;

   function Explicit_Size_Bits (S : Sem_Context; T : Node_Id) return Integer_64 is
      Def : constant Node_Id := First_Def_Name (T);
   begin
      if Node_Valid (Def) and then Has_Sem (Def) and then Get_Sem (S, Def).Has_Size then
         return Get_Sem (S, Def).Size_Bits;
      end if;
      if Node_Valid (T) and then Get_Node (T).Decl_Kind = A_Subtype_Declaration then
         declare
            BT   : constant Node_Id := Base_Type_Decl (T);
            BDef : constant Node_Id := First_Def_Name (BT);
         begin
            if Node_Valid (BDef) and then Has_Sem (BDef) and then Get_Sem (S, BDef).Has_Size then
               return Get_Sem (S, BDef).Size_Bits;
            end if;
         end;
      end if;
      return 0;
   end Explicit_Size_Bits;

   function Cached_Static_Val (S : Sem_Context; N : Node_Id) return Static_Val is
      Empty : Static_Val;
   begin
      if not Node_Valid (N) then
         return Empty;
      end if;
      if Has_Sem (N) and then Get_Sem (S, N).Has_Static_Val then
         return Get_Sem (S, N).Static_Val;
      end if;
      declare
         NR : constant Node_Rec := Get_Node (N);
      begin
         if Node_Valid (NR.Sem_Def) and then Has_Sem (NR.Sem_Def)
           and then Get_Sem (S, NR.Sem_Def).Has_Static_Val
         then
            return Get_Sem (S, NR.Sem_Def).Static_Val;
         end if;
         if Node_Valid (NR.Sem_Decl) and then Has_Sem (NR.Sem_Decl)
           and then Get_Sem (S, NR.Sem_Decl).Has_Static_Val
         then
            return Get_Sem (S, NR.Sem_Decl).Static_Val;
         end if;
      end;
      return Empty;
   end Cached_Static_Val;

   -- Compute minimum number of bits required to represent all values of a type/subtype
   -- (RM 13.3(55), 13.5.1(13)) using saturating 64-bit arithmetic. Returns 0 if unknown.
   function Min_Type_Size_Bits
     (S                : Sem_Context;
      T                : Node_Id;
      Respect_Own_Size : Boolean := False;
      Depth            : Natural := 0) return Integer_64
   is
      Cur : Node_Id := T;

      function Unsigned_Bits (V : Big_Int) return Integer_64 is
         Bits : Integer_64 := 0;
         Lim  : Big_Int := One;
      begin
         if Is_Neg (V) then
            return 0;
         end if;
         while Lim <= V and then Bits < 64 loop
            Lim  := Lim * From_I64 (2);
            Bits := Bits + 1;
         end loop;
         return Bits;
      end Unsigned_Bits;

      function Signed_Bits (Lo, Hi : Big_Int) return Integer_64 is
         Bits  : Integer_64 := 1;
         Two   : constant Big_Int := From_I64 (2);
         Half  : Big_Int := One; -- 2**(Bits - 1)
         Min_V : Big_Int;
         Max_V : Big_Int;
      begin
         while Bits < 64 loop
            Min_V := -Half;
            Max_V := Half - One;
            if Lo >= Min_V and then Hi <= Max_V then
               return Bits;
            end if;
            Half := Half * Two;
            Bits := Bits + 1;
         end loop;
         return 64;
      end Signed_Bits;

      procedure Extract_Static_Discrete_Range
        (Rng   : Node_Id;
         Ok    : out Boolean;
         Lo_V  : out Big_Int;
         Hi_V  : out Big_Int)
      is
         procedure From_SV (SV_Lo, SV_Hi : Static_Val) is
            Ok1, Ok2 : Boolean;
         begin
            Lo_V := Static_Val_To_Big (SV_Lo, Ok1);
            Hi_V := Static_Val_To_Big (SV_Hi, Ok2);
            Ok   := Ok1 and then Ok2;
         end From_SV;
      begin
         Ok   := False;
         Lo_V := Zero;
         Hi_V := Zero;
         if not Node_Valid (Rng) then
            return;
         end if;
         if Has_Sem (Rng) then
            declare
               RI : constant Sem_Info_Rec := Get_Sem (S, Rng);
            begin
               if RI.Has_Static_Lo and then RI.Has_Static_Hi then
                  From_SV (RI.Static_Lo, RI.Static_Hi);
                  if Ok then
                     return;
                  end if;
               end if;
            end;
         end if;
         declare
            RR : constant Node_Rec := Get_Node (Rng);
         begin
            if RR.Elem_Kind = A_Definition then
               if RR.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                 and then RR.Disc_Range_Kind = A_Discrete_Subtype_Indication
               then
                  if Node_Valid (RR.C2) then
                     Extract_Static_Discrete_Range (RR.C2, Ok, Lo_V, Hi_V);
                     return;
                  elsif Node_Valid (RR.Sem_Type) then
                     Get_Discrete_Type_Bounds (S, RR.Sem_Type, Lo_V, Hi_V, Ok);
                     return;
                  end if;
               elsif Node_Valid (RR.C1) and then Node_Valid (RR.C2) then
                  From_SV (Cached_Static_Val (S, RR.C1), Cached_Static_Val (S, RR.C2));
                  return;
               end if;
            end if;
            if Node_Valid (RR.Sem_Type) then
               Get_Discrete_Type_Bounds (S, RR.Sem_Type, Lo_V, Hi_V, Ok);
            end if;
         end;
      end Extract_Static_Discrete_Range;

      procedure Walk_Record_Components
        (Top_Rec    : Node_Id;
         Comp_List  : List_Slice;
         Sum_Bits   : in out Integer_64;
         Max_Clause : in out Integer_64)
      is
      begin
         for I in 1 .. List_Length (Comp_List) loop
            declare
               Item : constant Node_Id := List_Item (Comp_List, I);
            begin
               if Node_Valid (Item) then
                  declare
                     IR : constant Node_Rec := Get_Node (Item);
                  begin
                     if IR.Elem_Kind = A_Declaration
                       and then IR.Decl_Kind = A_Component_Declaration
                     then
                        declare
                           CT : constant Node_Id := IR.Sem_Type;
                           CB : constant Integer_64 :=
                             Min_Type_Size_Bits
                               (S, CT, Respect_Own_Size => True, Depth => Depth + 1);
                        begin
                           for J in 1 .. List_Length (IR.L1) loop
                              declare
                                 DN     : constant Node_Id := List_Item (IR.L1, J);
                                 Has_CC : Boolean := False;
                                 CC     : Comp_Clause_Rec;
                              begin
                                 Sum_Bits := Sat_Add (Sum_Bits, CB);
                                 Find_Comp_Clause (S, Top_Rec, DN, Has_CC, CC);
                                 if Has_CC then
                                    declare
                                       End_Bit : constant Integer_64 :=
                                         Sat_Add (Sat_Mul (CC.Pos_Bytes, 8),
                                                  Sat_Add (CC.Last_Bit, 1));
                                    begin
                                       if End_Bit > Max_Clause then
                                          Max_Clause := End_Bit;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end loop;
                        end;
                     elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                        declare
                           Best_Var : Integer_64 := 0;
                        begin
                           for V_Idx in 1 .. List_Length (IR.L1) loop
                              declare
                                 Var : constant Node_Id := List_Item (IR.L1, V_Idx);
                              begin
                                 if Node_Valid (Var) and then Get_Node (Var).Def_Kind = A_Variant then
                                    declare
                                       Var_Sum : Integer_64 := 0;
                                    begin
                                       Walk_Record_Components
                                         (Top_Rec, Get_Node (Var).L2, Var_Sum, Max_Clause);
                                       if Var_Sum > Best_Var then
                                          Best_Var := Var_Sum;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end loop;
                           Sum_Bits := Sat_Add (Sum_Bits, Best_Var);
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Walk_Record_Components;

      procedure Walk_Record_Type
        (Top_Rec    : Node_Id;
         Rec_Decl   : Node_Id;
         Sum_Bits   : in out Integer_64;
         Max_Clause : in out Integer_64;
         Walk_Depth : Natural := 0)
      is
         FT : Node_Id;
      begin
         if not Node_Valid (Rec_Decl) or else Walk_Depth > 16 then
            return;
         end if;
         FT := Full_Type_Decl (Rec_Decl);
         if not Node_Valid (FT) then
            return;
         end if;
         declare
            FRec : constant Node_Rec := Get_Node (FT);
            View : constant Node_Id  := FRec.C2;
         begin
            -- Account for discriminants stored in the record
            if Node_Valid (FRec.C1)
              and then Get_Node (FRec.C1).Def_Kind = A_Known_Discriminant_Part
            then
               declare
                  DList : constant List_Slice := Get_Node (FRec.C1).L1;
               begin
                  for I in 1 .. List_Length (DList) loop
                     declare
                        DS : constant Node_Id := List_Item (DList, I);
                     begin
                        if Node_Valid (DS) then
                           declare
                              DSR : constant Node_Rec := Get_Node (DS);
                              DB  : constant Integer_64 :=
                                Min_Type_Size_Bits
                                  (S, DSR.Sem_Type,
                                   Respect_Own_Size => True, Depth => Depth + 1);
                           begin
                              for J in 1 .. List_Length (DSR.L1) loop
                                 declare
                                    DN     : constant Node_Id := List_Item (DSR.L1, J);
                                    Has_CC : Boolean := False;
                                    CC     : Comp_Clause_Rec;
                                 begin
                                    Sum_Bits := Sat_Add (Sum_Bits, DB);
                                    Find_Comp_Clause (S, Top_Rec, DN, Has_CC, CC);
                                    if Has_CC then
                                       declare
                                          End_Bit : constant Integer_64 :=
                                            Sat_Add (Sat_Mul (CC.Pos_Bytes, 8),
                                                     Sat_Add (CC.Last_Bit, 1));
                                       begin
                                          if End_Bit > Max_Clause then
                                             Max_Clause := End_Bit;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end loop;
               end;
            end if;

            if not Node_Valid (View) then
               return;
            end if;
            declare
               VR : constant Node_Rec := Get_Node (View);
            begin
               case VR.Type_Kind is
                  when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                     if Node_Valid (VR.C1)
                       and then Get_Node (VR.C1).Def_Kind = A_Record_Definition
                     then
                        Walk_Record_Components
                          (Top_Rec, Get_Node (VR.C1).L1, Sum_Bits, Max_Clause);
                     end if;
                  when A_Derived_Type_Definition =>
                     if Node_Valid (VR.Sem_Type) then
                        Walk_Record_Type
                          (Top_Rec, VR.Sem_Type, Sum_Bits, Max_Clause, Walk_Depth + 1);
                     end if;
                  when A_Derived_Record_Extension_Definition =>
                     if Node_Valid (VR.Sem_Type) then
                        Walk_Record_Type
                          (Top_Rec, VR.Sem_Type, Sum_Bits, Max_Clause, Walk_Depth + 1);
                     end if;
                     if Node_Valid (VR.C2)
                       and then Get_Node (VR.C2).Def_Kind = A_Record_Definition
                     then
                        Walk_Record_Components
                          (Top_Rec, Get_Node (VR.C2).L1, Sum_Bits, Max_Clause);
                     end if;
                  when others =>
                     null;
               end case;
            end;
         end;
      end Walk_Record_Type;
   begin
      if not Node_Valid (Cur) or else Depth > 16 then
         return 0;
      end if;

      -- RM 13.3(55), 13.5.1(13): Handle constrained component subtype indication
      -- (e.g. `I : Integer range 0 .. 127`) using its static range bounds.
      if Get_Node (Cur).Elem_Kind = A_Definition
        and then Get_Node (Cur).Def_Kind = A_Subtype_Indication
      then
         declare
            SR : constant Node_Rec := Get_Node (Cur);
         begin
            if Node_Valid (SR.C2) then
               declare
                  Ok        : Boolean;
                  Lo_V, Hi_V : Big_Int;
               begin
                  Extract_Static_Discrete_Range (SR.C2, Ok, Lo_V, Hi_V);
                  if Ok then
                     if Lo_V > Hi_V then
                        return 0;
                     elsif Is_Neg (Lo_V) then
                        return Signed_Bits (Lo_V, Hi_V);
                     else
                        return Unsigned_Bits (Hi_V);
                     end if;
                  end if;
               end;
            end if;
            Cur := SR.Sem_Type;
            if not Node_Valid (Cur) then
               return 0;
            end if;
         end;
      end if;

      -- When queried as a component of an enclosing composite, respect an explicit user 'Size
      if Respect_Own_Size and then Has_Explicit_Size (S, Cur) then
         declare
            Exp_Sz : constant Integer_64 := Explicit_Size_Bits (S, Cur);
         begin
            if Exp_Sz > 0 then
               return Exp_Sz;
            end if;
         end;
      end if;

      if Is_Modular_Integer (Cur) then
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            if Has_Sem (Cur) and then Get_Sem (S, Cur).Has_Modulus then
               declare
                  M : constant Big_Int := Get_Sem (S, Cur).Modulus;
               begin
                  if M > One then
                     return Unsigned_Bits (M - One);
                  else
                     return 0;
                  end if;
               end;
            end if;
            exit when Base_Type_Decl (Cur) = Cur;
            Cur := Base_Type_Decl (Cur);
         end loop;
         return 0;
      end if;

      if Is_Signed_Integer (Cur) then
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            if Has_Sem (Cur) then
               declare
                  Info : constant Sem_Info_Rec := Get_Sem (S, Cur);
               begin
                  if Info.Has_Static_Lo and then Info.Has_Static_Hi
                    and then Info.Static_Lo.Kind = SV_Int
                    and then Info.Static_Hi.Kind = SV_Int
                  then
                     declare
                        Lo : constant Big_Int := Info.Static_Lo.Int_Val;
                        Hi : constant Big_Int := Info.Static_Hi.Int_Val;
                     begin
                        if Lo > Hi then
                           return 0;
                        elsif not Is_Neg (Lo) then
                           return Unsigned_Bits (Hi);
                        else
                           return Signed_Bits (Lo, Hi);
                        end if;
                     end;
                  end if;
               end;
            end if;
            exit when Base_Type_Decl (Cur) = Cur;
            Cur := Base_Type_Decl (Cur);
         end loop;
         return 0;
      end if;

      if Is_Enumeration (Cur) then
         declare
            Root_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Cur));
            View   : constant Node_Id :=
              (if Node_Valid (Root_T) then Get_Node (Root_T).C2 else Nil_Node_Id);
            Max_C  : Big_Int := Zero;
            Min_C  : Big_Int := Zero;
            First  : Boolean := True;
         begin
            if Node_Valid (View)
              and then Get_Node (View).Type_Kind = An_Enumeration_Type_Definition
            then
               declare
                  Lits  : constant List_Slice := Get_Node (View).L1;
                  Count : constant Natural := List_Length (Lits);
               begin
                  if Count = 0 then
                     return 0;
                  end if;
                  for K in 1 .. Count loop
                     declare
                        Pos   : constant Natural := K - 1;
                        Rep_V : Integer_64 := 0;
                        V     : Big_Int := From_I64 (Integer_64 (Pos));
                     begin
                        if Has_Enum_Rep_Val (S, Cur, Pos, Rep_V) then
                           V := From_I64 (Rep_V);
                        else
                           declare
                              LD : constant Node_Id := First_Def_Name (List_Item (Lits, K));
                           begin
                              if Node_Valid (LD) and then Has_Sem (LD)
                                and then Get_Sem (S, LD).Has_Enum_Rep
                              then
                                 V := From_I64 (Get_Sem (S, LD).Enum_Rep_Val);
                              end if;
                           end;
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
                  if Count = 1 and then Is_Zero (Min_C) then
                     return 0;
                  elsif not Is_Neg (Min_C) then
                     return Unsigned_Bits (Max_C);
                  else
                     return Signed_Bits (Min_C, Max_C);
                  end if;
               end;
            end if;
         end;
         return 0;
      end if;

      if Is_Fixed_Point (Cur) then
         declare
            Has_Sm : Boolean := False;
            Sm_Val : Univ_Real := Real_One;
            Has_Rg : Boolean := False;
            Lo_R   : Univ_Real := Real_Zero;
            Hi_R   : Univ_Real := Real_Zero;
            W      : Node_Id := Cur;
         begin
            for Step in 1 .. 16 loop
               exit when not Node_Valid (W);
               if Has_Sem (W) then
                  declare
                     WI : constant Sem_Info_Rec := Get_Sem (S, W);
                  begin
                     if not Has_Sm and then WI.Has_Small and then WI.Small_Val > Real_Zero then
                        Has_Sm := True;
                        Sm_Val := WI.Small_Val;
                     end if;
                     if not Has_Rg and then WI.Has_Static_Lo and then WI.Has_Static_Hi
                       and then WI.Static_Lo.Kind = SV_Real
                       and then WI.Static_Hi.Kind = SV_Real
                     then
                        Has_Rg := True;
                        Lo_R   := WI.Static_Lo.Real_Val;
                        Hi_R   := WI.Static_Hi.Real_Val;
                     end if;
                  end;
               end if;
               exit when Base_Type_Decl (W) = W;
               W := Base_Type_Decl (W);
            end loop;

            if Has_Sm and then Has_Rg then
               if Lo_R > Hi_R then
                  return 0;
               end if;
               declare
                  Lo_M  : constant Big_Int := Ceil_To_Int (Lo_R / Sm_Val);
                  Hi_M  : constant Big_Int := Floor_To_Int (Hi_R / Sm_Val);
                  Hi_Q  : constant Univ_Real := Hi_R / Sm_Val;
               begin
                  if Lo_M > Hi_M then
                     return 0;
                  elsif not Is_Neg (Lo_M) then
                     if not Is_Decimal_Fixed (S, Cur)
                       and then Hi_M > Zero
                       and then Hi_Q.Den = One
                       and then Unsigned_Bits (Hi_M - One) < Unsigned_Bits (Hi_M)
                     then
                        -- RM 3.5.9(13): ordinary fixed-point high bound 2**N * small
                        -- may be excluded, so 0 .. (2**N - 1) * small fits in N bits.
                        return Unsigned_Bits (Hi_M - One);
                     else
                        return Unsigned_Bits (Hi_M);
                     end if;
                  elsif Hi_M > Zero and then Hi_M = -Lo_M
                    and then Signed_Bits (Lo_M, Hi_M - One) < Signed_Bits (Lo_M, Hi_M)
                  then
                     -- RM 3.5.9(13): symmetric range +/- 2**(N-1)*small fits in N bits
                     return Signed_Bits (Lo_M, Hi_M - One);
                  else
                     return Signed_Bits (Lo_M, Hi_M);
                  end if;
               end;
            end if;
         end;
         return 0;
      end if;

      if Is_Floating_Point (Cur) then
         declare
            W : Node_Id := Cur;
         begin
            for Step in 1 .. 16 loop
               exit when not Node_Valid (W);
               if Has_Sem (W) and then Get_Sem (S, W).Digits_Val > 0 then
                  return (if Get_Sem (S, W).Digits_Val <= 6 then 32 else 64);
               end if;
               exit when Base_Type_Decl (W) = W;
               W := Base_Type_Decl (W);
            end loop;
         end;
         return 0;
      end if;

      if Is_Access (Cur) then
         -- RM 13.3(55): Access types require at least pointer width (64 bits on 64-bit targets)
         return 64;
      end if;

      if Is_Array (Cur) then
         declare
            Idx_List  : List_Slice := Empty_Slice;
            Has_Idxs  : Boolean := False;
            Cur_R     : constant Node_Rec := Get_Node (Cur);
            FT        : constant Node_Id  := Full_Type_Decl (Cur);
            Tot_Elems : Integer_64 := 1;
            Elem_Bits : Integer_64 := 0;
         begin
            if Cur_R.Decl_Kind = A_Subtype_Declaration
              and then Node_Valid (Cur_R.C2)
              and then Get_Node (Cur_R.C2).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Cur_R.C2).C2)
              and then Get_Node (Get_Node (Cur_R.C2).C2).Constraint_Kind = An_Index_Constraint
            then
               Idx_List := Get_Node (Get_Node (Cur_R.C2).C2).L1;
               Has_Idxs := True;
            elsif Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2)
              and then Get_Node (Get_Node (FT).C2).Type_Kind = A_Constrained_Array_Definition
            then
               Idx_List := Get_Node (Get_Node (FT).C2).L1;
               Has_Idxs := True;
            end if;

            if Has_Idxs and then List_Length (Idx_List) > 0 then
               for D in 1 .. List_Length (Idx_List) loop
                  declare
                     Ok_R   : Boolean := False;
                     Lo_I   : Big_Int := Zero;
                     Hi_I   : Big_Int := Zero;
                     Dim_B  : Big_Int;
                     Dim_64 : Integer_64;
                  begin
                     Extract_Static_Discrete_Range (List_Item (Idx_List, D), Ok_R, Lo_I, Hi_I);
                     if not Ok_R then
                        return 0;
                     end if;
                     if Lo_I > Hi_I then
                        return 0;
                     end if;
                     Dim_B  := Hi_I - Lo_I + One;
                     Dim_64 := (if Fits_I64 (Dim_B) then To_I64 (Dim_B) else Integer_64'Last);
                     Tot_Elems := Sat_Mul (Tot_Elems, Dim_64);
                  end;
               end loop;

               if Has_Sem (Cur) and then Get_Sem (S, Cur).Has_Comp_Size
                 and then Get_Sem (S, Cur).Comp_Size_Bits > 0
               then
                  Elem_Bits := Get_Sem (S, Cur).Comp_Size_Bits;
               elsif Node_Valid (FT) and then Has_Sem (FT)
                 and then Get_Sem (S, FT).Has_Comp_Size
                 and then Get_Sem (S, FT).Comp_Size_Bits > 0
               then
                  Elem_Bits := Get_Sem (S, FT).Comp_Size_Bits;
               else
                  Elem_Bits :=
                    Min_Type_Size_Bits
                      (S, Array_Component_Type (Cur),
                       Respect_Own_Size => True, Depth => Depth + 1);
               end if;

               return Sat_Mul (Tot_Elems, Elem_Bits);
            end if;
         end;
         return 0;
      end if;

      if Is_Record (Cur) then
         declare
            Sum_Bits   : Integer_64 := 0;
            Max_Clause : Integer_64 := 0;
         begin
            Walk_Record_Type (Cur, Cur, Sum_Bits, Max_Clause);
            -- Also check any component clauses attached directly to Cur / Full_T
            declare
               FT : constant Node_Id := Full_Type_Decl (Cur);
               procedure Scan_Clauses (N : Node_Id) is
               begin
                  if Node_Valid (N) and then Has_Sem (N) then
                     for CC of Get_Sem (S, N).Comp_Clauses loop
                        declare
                           End_Bit : constant Integer_64 :=
                             Sat_Add (Sat_Mul (CC.Pos_Bytes, 8), Sat_Add (CC.Last_Bit, 1));
                        begin
                           if End_Bit > Max_Clause then
                              Max_Clause := End_Bit;
                           end if;
                        end;
                     end loop;
                  end if;
               end Scan_Clauses;
            begin
               Scan_Clauses (Cur);
               if Node_Valid (FT) and then FT /= Cur then
                  Scan_Clauses (FT);
               end if;
            end;
            return Integer_64'Max (Sum_Bits, Max_Clause);
         end;
      end if;

      return 0;
   end Min_Type_Size_Bits;

   -- RM 6.6(6): Synthesize an implicit "/=" function declaration whenever an
   -- explicit "=" returning Boolean is declared, entering it into the current
   -- scope (replacing any predefined "/=" homograph).
   procedure Synthesize_Implicit_Neq
     (S              : in out Sem_Context;
      Eq_Decl        : Node_Id;
      Neq_Def_Out    : out Node_Id;
      Allow_Implicit : Boolean := False)
   is
      Eq_Rec : Node_Rec;
      Def    : Node_Id;
   begin
      Neq_Def_Out := Nil_Node_Id;
      if not Node_Valid (Eq_Decl) or else S.Scopes.Is_Empty then
         return;
      end if;
      Eq_Rec := Get_Node (Eq_Decl);
      if not Allow_Implicit
        and then (Eq_Rec.Is_Part_Of_Implicit or else Eq_Rec.Is_Predefined)
      then
         return;
      end if;
      Def := First_Def_Name (Eq_Decl);
      if not Node_Valid (Def)
        or else Get_Node (Def).Def_Name_Kind /= A_Defining_Operator_Symbol
        or else To_Lower (Name_Text (Get_Node (Def).Name)) /= """="""
      then
         return;
      end if;
      if not Node_Valid (Eq_Rec.Sem_Type)
        or else not Is_Boolean_Type (S, Eq_Rec.Sem_Type)
        or else Count_Params (Eq_Rec.L2) /= 2
      then
         return;
      end if;

      declare
         Neq_Decl : constant Node_Id := New_Node (Eq_Rec.Unit, A_Declaration, Eq_Rec.Span);
         Neq_Def  : constant Node_Id := New_Node (Eq_Rec.Unit, A_Defining_Name, Eq_Rec.Span);
         NDR      : Node_Rec := Get_Node (Neq_Decl);
         NFR      : Node_Rec := Get_Node (Neq_Def);
         Key_Id   : constant Name_Id := Intern ("""/=""");
         Last_Idx : constant Positive := S.Scopes.Last_Index;
         Sc       : Scope_Rec := S.Scopes.Element (Last_Idx);
         Pos      : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Key_Id);
      begin
         NFR.Def_Name_Kind       := A_Defining_Operator_Symbol;
         NFR.Op_Kind             := A_Not_Equal_Operator;
         NFR.Name                := Key_Id;
         NFR.Parent              := Neq_Decl;
         NFR.Sem_Decl            := Neq_Decl;
         NFR.Sem_Type            := Eq_Rec.Sem_Type;
         NFR.Sem_Acc_Level       := Eq_Rec.Sem_Acc_Level;
         NFR.Is_Part_Of_Implicit := True;
         NFR.Is_Part_Of_Instance := Eq_Rec.Is_Part_Of_Instance;
         NFR.Is_Implicit_Neq     := True;
         Set_Node (Neq_Def, NFR);

         NDR.Decl_Kind           := A_Function_Declaration;
         NDR.Decl_Origin         := An_Implicit_Predefined_Declaration;
         NDR.Parent              := Eq_Rec.Parent;
         NDR.L1                  := Make_List_1 (Neq_Def, Parent => Neq_Decl);
         NDR.L2                  := Eq_Rec.L2;
         NDR.C1                  := Eq_Rec.C1;
         NDR.Sem_Type            := Eq_Rec.Sem_Type;
         NDR.Sem_Decl            := Eq_Decl;
         NDR.Sem_Extra           := Eq_Decl;
         NDR.Sem_Acc_Level       := Eq_Rec.Sem_Acc_Level;
         NDR.Is_Abstract         := Eq_Rec.Is_Abstract;
         NDR.Is_Part_Of_Implicit := True;
         NDR.Is_Part_Of_Instance := Eq_Rec.Is_Part_Of_Instance;
         NDR.Is_Implicit_Neq     := True;
         Set_Node (Neq_Decl, NDR);

         if Eq_Rec.Decl_Kind /= A_Function_Renaming_Declaration then
            Eq_Rec.Sem_Extra := Neq_Decl;
            Set_Node (Eq_Decl, Eq_Rec);
         end if;

         -- Enter Neq_Def in current scope, replacing any predefined/implicit "/=" homograph
         if not Name_Nodes_Maps.Has_Element (Pos) then
            declare
               Vec : Node_Vecs.Vector;
            begin
               Vec.Append (Neq_Def);
               Sc.Decls.Insert (Key_Id, Vec);
               S.Scopes.Replace_Element (Last_Idx, Sc);
            end;
         else
            declare
               Vec      : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
               Replaced : Boolean := False;
            begin
               for I in Vec.First_Index .. Vec.Last_Index loop
                  declare
                     Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Vec.Element (I));
                  begin
                     if Node_Valid (Prev_Decl)
                       and then Profiles_Conform (S, Prev_Decl, Neq_Decl, Conf_Type)
                     then
                        if Get_Node (Prev_Decl).Is_Predefined
                          or else Get_Node (Prev_Decl).Is_Part_Of_Implicit
                        then
                           Vec.Replace_Element (I, Neq_Def);
                           Replaced := True;
                        else
                           -- Explicit non-Boolean "/=" or existing decl: do not overwrite
                           Replaced := True;
                        end if;
                        exit;
                     end if;
                  end;
               end loop;
               if not Replaced then
                  Vec.Append (Neq_Def);
               end if;
               Sc.Decls.Replace_Element (Pos, Vec);
               S.Scopes.Replace_Element (Last_Idx, Sc);
            end;
         end if;

         if In_Package_Spec_Scope (S) then
            Register_Primitive_Op (S, Neq_Decl);
         end if;
         Neq_Def_Out := Neq_Def;
      end;
   end Synthesize_Implicit_Neq;

   procedure Synthesize_Implicit_Neq (S : in out Sem_Context; Eq_Decl : Node_Id) is
      Ignored : Node_Id;
      pragma Unreferenced (Ignored);
   begin
      Synthesize_Implicit_Neq (S, Eq_Decl, Ignored, Allow_Implicit => False);
   end Synthesize_Implicit_Neq;

   -- Check RM 6.6 operator parameter counts, defaults, and "/=" rules
   procedure Check_Operator_Profile (S : in out Sem_Context; Subp_Decl : Node_Id) is
      Rec   : constant Node_Rec := Get_Node (Subp_Decl);
      Def   : constant Node_Id  := First_Def_Name (Subp_Decl);
      Count : constant Natural  := Count_Params (Rec.L2);
   begin
      if not Node_Valid (Def)
        or else Get_Node (Def).Def_Name_Kind /= A_Defining_Operator_Symbol
      then
         return;
      end if;

      if Rec.Decl_Kind not in
        A_Function_Declaration | A_Function_Body_Declaration |
        A_Function_Renaming_Declaration | A_Generic_Function_Declaration
      then
         Sem_Error (S, Subp_Decl, "operator symbol can only name a function (RM 6.6)");
         return;
      end if;

      -- RM 6.6(4): Operator functions cannot have default expressions on parameters
      for I in 1 .. List_Length (Rec.L2) loop
         declare
            P : constant Node_Id := List_Item (Rec.L2, I);
         begin
            if Node_Valid (P) and then Node_Valid (Get_Node (P).C2) then
               Sem_Error
                 (S, Get_Node (P).C2,
                  "default expression is not allowed for an operator parameter (RM 6.6(4))");
            end if;
         end;
      end loop;

      declare
         Img : constant String := To_Lower (Name_Text (Get_Node (Def).Name));
      begin
         if Img = """not""" or else Img = """abs""" then
            if Count /= 1 then
               Sem_Error
                 (S, Subp_Decl,
                  "unary operator " & Img & " must have exactly 1 parameter (RM 6.6)");
            end if;
         elsif Img = """+""" or else Img = """-""" then
            if Count not in 1 .. 2 then
               Sem_Error
                 (S, Subp_Decl,
                  "operator " & Img & " must have 1 or 2 parameters (RM 6.6)");
            end if;
         elsif Img = """/=""" then
            if Count /= 2 then
               Sem_Error
                 (S, Subp_Decl,
                  "binary operator " & Img & " must have exactly 2 parameters (RM 6.6)");
            elsif Rec.Decl_Kind /= A_Function_Renaming_Declaration
              and then Node_Valid (Rec.Sem_Type)
              and then Is_Boolean_Type (S, Rec.Sem_Type)
            then
               Sem_Error
                 (S, Subp_Decl,
                  "cannot explicitly declare ""/="" returning Boolean; redefine ""="" instead (RM 6.6(6))");
            end if;
         else
            if Count /= 2 then
               Sem_Error
                 (S, Subp_Decl,
                  "binary operator " & Img & " must have exactly 2 parameters (RM 6.6)");
            end if;
         end if;
      end;
   end Check_Operator_Profile;

   -- Analyze a Known_Discriminant_Part
   procedure Analyze_Discriminants
     (S               : in out Sem_Context;
      Disc_Part       : Node_Id;
      Is_Tagged_Type  : Boolean;
      Is_Limited_Type : Boolean;
      Enter_In_Scope  : Boolean)
   is
      DPR         : Node_Rec;
      Has_Default : Boolean := False;
      Has_No_Def  : Boolean := False;
      Pushed_Tmp  : Boolean := False;
   begin
      if not Node_Valid (Disc_Part) then
         return;
      end if;
      DPR := Get_Node (Disc_Part);
      if DPR.Def_Kind /= A_Known_Discriminant_Part then
         return;
      end if;

      -- RM 8.3(12,15,17): Earlier discriminants in the same known_discriminant_part
      -- hide outer homographs from subsequent discriminant specifications.
      if not Enter_In_Scope and then List_Length (DPR.L1) > 1 then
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
                  declare
                     Desig_T : constant Node_Id := Resolve_Subtype_Mark (S, DSR.C1);
                  begin
                     DT := Make_Anon_Access_Type
                       (S, DSR.Unit, DSR.Span, Desig_T, DSR.C1, S.Cur_Acc_Level);
                  end;
               elsif Node_Valid (DSR.C1) then
                  DT := Resolve_Subtype_Mark (S, DSR.C1);
                  if Node_Valid (DT)
                    and then not Is_Discrete (DT)
                    and then not Is_Access (DT)
                  then
                     Sem_Error
                       (S, DSR.C1,
                        "discriminant type must be discrete or an access type (RM 3.7(9))");
                  end if;
               end if;

               if Node_Valid (DSR.C2) then
                  Has_Default := True;
                  if Is_Tagged_Type then
                     Sem_Error
                       (S, DSR.C2,
                        "discriminant of a tagged type cannot have a default expression (RM 3.7(9.1))");
                  end if;
                  declare
                     Def_T : constant Node_Id := Resolve_Expr (S, DSR.C2, Expected_T => DT);
                  begin
                     if Node_Valid (DT) and then Node_Valid (Def_T)
                       and then not Types_Match (S, Def_T, DT)
                     then
                        Sem_Error
                          (S, DSR.C2,
                           "discriminant default expression type mismatch (RM 3.7)");
                     end if;
                  end;
               else
                  Has_No_Def := True;
               end if;

               DSR.Sem_Type    := DT;
               DSR.Is_Constant := True;
               Set_Node (DS, DSR);

               for J in 1 .. List_Length (DSR.L1) loop
                  declare
                     DN : constant Node_Id := List_Item (DSR.L1, J);
                     DR : Node_Rec := Get_Node (DN);
                  begin
                     DR.Sem_Type    := DT;
                     DR.Sem_Decl    := DS;
                     DR.Is_Constant := True;
                     Set_Node (DN, DR);
                     if Enter_In_Scope or else Pushed_Tmp then
                        Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
                     end if;
                  end;
               end loop;
            end if;
         end;
      end loop;

      if Pushed_Tmp then
         Pop_Scope (S);
      end if;

      if Has_Default and then Has_No_Def then
         Sem_Error
           (S, Disc_Part,
            "either all discriminants must have default expressions or none may (RM 3.7(6))");
      end if;
   end Analyze_Discriminants;

   procedure Enter_Discriminants_In_Scope (S : in out Sem_Context; Disc_Part : Node_Id) is
   begin
      if not Node_Valid (Disc_Part)
        or else Get_Node (Disc_Part).Def_Kind /= A_Known_Discriminant_Part
      then
         return;
      end if;
      declare
         Specs : constant List_Slice := Get_Node (Disc_Part).L1;
      begin
         for I in 1 .. List_Length (Specs) loop
            declare
               DS : constant Node_Id := List_Item (Specs, I);
            begin
               if Node_Valid (DS) then
                  declare
                     L1 : constant List_Slice := Get_Node (DS).L1;
                  begin
                     for J in 1 .. List_Length (L1) loop
                        Enter_Decl (S, List_Item (L1, J), Allow_Over => False, Check_Homo => True);
                     end loop;
                  end;
               end if;
            end;
         end loop;
      end;
   end Enter_Discriminants_In_Scope;

   -- Analyze record components and nested variant parts inside an active SK_Record scope
   procedure Analyze_Record_Components
     (S                : in out Sem_Context;
      Comp_List        : List_Slice;
      Allow_Limited    : Boolean;
      Has_Limited_Comp : in out Boolean);

   procedure Analyze_Variant_Part
     (S                : in out Sem_Context;
      VP_Node          : Node_Id;
      Allow_Limited    : Boolean;
      Has_Limited_Comp : in out Boolean)
   is
      VPR          : constant Node_Rec := Get_Node (VP_Node);
      Disc_T       : Node_Id := Nil_Node_Id;
      Seen_Others  : Boolean := False;
      Choices      : Discrete_Interval_Set;
      Has_Req_Rng  : Boolean := False;
      Is_Stat_Sub  : Boolean := False;
      Req_Lo       : Big_Int := Zero;
      Req_Hi       : Big_Int := Zero;
      Choice_Valid : Boolean := True;

      procedure Record_Span (Ch_Node : Node_Id; Lo, Hi : Big_Int) is
         Overlaps : Boolean;
      begin
         if Lo > Hi then
            return; -- Null range
         end if;
         if Is_Stat_Sub and then Has_Req_Rng
           and then (Lo < Req_Lo or else Hi > Req_Hi)
         then
            Sem_Error
              (S, Ch_Node,
               "variant choice outside range of static discriminant subtype (RM 3.8.1(15))");
         end if;
         Add_Interval (Choices, Lo, Hi, Overlaps, Node => Ch_Node);
         if Overlaps then
            Sem_Error
              (S, Ch_Node,
               "duplicate or overlapping choice in variant part (RM 3.8.1(15))");
         end if;
      end Record_Span;

      procedure Extract_Type_Ord_Bounds
        (T      : Node_Id;
         Lo, Hi : out Big_Int;
         Ok     : out Boolean)
      is
      begin
         if Node_Valid (T)
           and then (not Has_Sem (T) or else not Get_Sem (S, T).Has_Static_Lo)
         then
            Compute_Static_Bounds (S, T);
         end if;
         Get_Discrete_Type_Bounds (S, T, Lo, Hi, Ok);
      end Extract_Type_Ord_Bounds;
   begin
      -- Resolve discriminant direct name in the enclosing SK_Record scope
      if Node_Valid (VPR.C1) then
         declare
            Cands : constant Node_Vecs.Vector :=
              Lookup_Current_Scope (S, Get_Node (VPR.C1).Name);
         begin
            if Cands.Is_Empty then
               Sem_Error
                 (S, VPR.C1,
                  "variant part must name a discriminant of the enclosing record (RM 3.8.1)");
            else
               declare
                  DDef  : constant Node_Id := Cands.First_Element;
                  DDecl : constant Node_Id := Decl_Of_Def_Name (DDef);
                  CR    : Node_Rec := Get_Node (VPR.C1);
               begin
                  if not Node_Valid (DDecl)
                    or else Get_Node (DDecl).Decl_Kind /= A_Discriminant_Specification
                  then
                     Sem_Error (S, VPR.C1, "variant selector must be a discriminant (RM 3.8.1)");
                  else
                     Disc_T := Get_Node (DDef).Sem_Type;
                     if Node_Valid (Disc_T) and then not Is_Discrete (Disc_T) then
                        Sem_Error
                          (S, VPR.C1,
                           "variant discriminant must be of a discrete type (RM 3.8.1)");
                     end if;
                     CR.Sem_Def  := DDef;
                     CR.Sem_Decl := DDecl;
                     CR.Sem_Type := Disc_T;
                     Set_Node (VPR.C1, CR);
                  end if;
               end;
            end if;
         end;
      end if;

      -- Determine required coverage range per RM 3.8.1(15-16):
      -- static discriminant subtype -> subtype's own range;
      -- non-static discriminant subtype -> base subtype's range (if known static).
      if Node_Valid (Disc_T) and then Is_Discrete (Disc_T) then
         if not Has_Sem (Disc_T) or else not Get_Sem (S, Disc_T).Has_Static_Lo then
            Compute_Static_Bounds (S, Disc_T);
         end if;
         Is_Stat_Sub := Get_Node (Disc_T).Is_Static_Subtype;
         if Is_Stat_Sub then
            Extract_Type_Ord_Bounds (Disc_T, Req_Lo, Req_Hi, Has_Req_Rng);
         else
            declare
               BT : constant Node_Id := Base_Type_Decl (Disc_T);
               RT : constant Node_Id := Root_Type_Decl (Disc_T);
            begin
               if Node_Valid (BT) and then Get_Node (BT).Decl_Kind /= A_Formal_Type_Declaration then
                  if Is_Enumeration (Disc_T) and then Node_Valid (RT) then
                     Extract_Type_Ord_Bounds (RT, Req_Lo, Req_Hi, Has_Req_Rng);
                  else
                     Extract_Type_Ord_Bounds (BT, Req_Lo, Req_Hi, Has_Req_Rng);
                  end if;
               end if;
            end;
         end if;
      end if;

      -- Analyze each variant
      for I in 1 .. List_Length (VPR.L1) loop
         declare
            V : constant Node_Id := List_Item (VPR.L1, I);
         begin
            if Node_Valid (V) then
               declare
                  VR : constant Node_Rec := Get_Node (V);
               begin
                  if VR.Elem_Kind = A_Pragma then
                     Analyze_Pragma (S, V);
                  elsif VR.Def_Kind = A_Variant then
                     if Seen_Others then
                        Sem_Error
                          (S, V,
                           "'others' variant must be the last variant (RM 3.8.1)");
                     end if;

                     for J in 1 .. List_Length (VR.L1) loop
                        declare
                           Ch : constant Node_Id := List_Item (VR.L1, J);
                        begin
                           if Node_Valid (Ch) then
                              if Get_Node (Ch).Elem_Kind = A_Definition
                                and then Get_Node (Ch).Def_Kind = An_Others_Choice
                              then
                                 if List_Length (VR.L1) > 1 then
                                    Sem_Error
                                      (S, Ch,
                                       "'others' must appear alone in variant choices (RM 3.8.1)");
                                 end if;
                                 Seen_Others := True;
                              elsif Get_Node (Ch).Elem_Kind = A_Definition
                                and then Get_Node (Ch).Def_Kind in
                                  A_Discrete_Range | A_Discrete_Subtype_Definition | A_Constraint
                              then
                                 declare
                                    Ignored : constant Node_Id :=
                                      Resolve_Range (S, Ch, Expected_T => Disc_T);
                                    pragma Unreferenced (Ignored);
                                    RLo, RHi : Big_Int;
                                    ROk      : Boolean;
                                 begin
                                    Get_Static_Discrete_Range (S, Ch, RLo, RHi, ROk);
                                    if not ROk
                                      and then Get_Node (Ch).Disc_Range_Kind =
                                        A_Discrete_Range_Attribute_Reference
                                      and then Node_Valid (Get_Node (Ch).Sem_Type)
                                    then
                                       Extract_Type_Ord_Bounds
                                         (Get_Node (Ch).Sem_Type, RLo, RHi, ROk);
                                    end if;
                                    if ROk then
                                       Record_Span (Ch, RLo, RHi);
                                    else
                                       Choice_Valid := False;
                                    end if;
                                 end;
                              else
                                 -- RM 3.8.1(5): A discrete_choice may be a discrete subtype_mark (e.g. `when SN =>`).
                                 declare
                                    Sub_Mark_T : Node_Id := Nil_Node_Id;
                                 begin
                                    if Get_Node (Ch).Elem_Kind = An_Expression
                                      and then Get_Node (Ch).Expr_Kind in
                                        An_Identifier | A_Selected_Component
                                    then
                                       declare
                                          Cands : constant Node_Vecs.Vector :=
                                            Resolve_Name_Candidates (S, Ch);
                                       begin
                                          for C of Cands loop
                                             declare
                                                CD : constant Node_Id := Decl_Of_Def_Name (C);
                                             begin
                                                if Node_Valid (CD)
                                                  and then Get_Node (CD).Decl_Kind in
                                                    An_Ordinary_Type_Declaration
                                                    | A_Subtype_Declaration
                                                    | A_Private_Type_Declaration
                                                    | A_Formal_Type_Declaration
                                                then
                                                   Sub_Mark_T := CD;
                                                   exit;
                                                end if;
                                             end;
                                          end loop;
                                       end;
                                    end if;

                                    if Node_Valid (Sub_Mark_T) then
                                       declare
                                          ST : constant Node_Id := Resolve_Subtype_Mark (S, Ch);
                                       begin
                                          if Node_Valid (Disc_T) and then Node_Valid (ST)
                                            and then not Types_Match (S, ST, Disc_T)
                                          then
                                             Sem_Error
                                               (S, Ch,
                                                "variant choice subtype does not match discriminant (RM 3.8.1)");
                                          elsif Node_Valid (ST)
                                            and then not Get_Node (ST).Is_Static_Subtype
                                            and then not Get_Node (Full_Type_Decl (ST)).Is_Static_Subtype
                                          then
                                             Sem_Error
                                               (S, Ch,
                                                "variant choice subtype must be static (RM 3.8.1(8))");
                                             Choice_Valid := False;
                                          elsif Node_Valid (ST) then
                                             declare
                                                SLo, SHi : Big_Int;
                                                SOk      : Boolean;
                                             begin
                                                Extract_Type_Ord_Bounds (ST, SLo, SHi, SOk);
                                                if SOk then
                                                   Record_Span (Ch, SLo, SHi);
                                                else
                                                   Choice_Valid := False;
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    else
                                       declare
                                          Ch_T : constant Node_Id :=
                                            Resolve_Expr (S, Ch, Expected_T => Disc_T);
                                          SV   : constant Static_Val := Eval_Static (S, Ch);
                                          VOrd : Big_Int;
                                          VOk  : Boolean;
                                       begin
                                          if Node_Valid (Disc_T) and then Node_Valid (Ch_T)
                                            and then not Types_Match (S, Ch_T, Disc_T)
                                          then
                                             Sem_Error
                                               (S, Ch,
                                                "variant choice type does not match discriminant (RM 3.8.1)");
                                             Choice_Valid := False;
                                          elsif SV.Kind not in SV_Int | SV_Enum then
                                             Sem_Error
                                               (S, Ch,
                                                "variant choice must be static (RM 3.8.1)");
                                             Choice_Valid := False;
                                          else
                                             VOrd := Static_Val_To_Big (SV, VOk);
                                             if VOk then
                                                Record_Span (Ch, VOrd, VOrd);
                                             else
                                                Choice_Valid := False;
                                             end if;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end;
                     end loop;

                     Analyze_Record_Components (S, VR.L2, Allow_Limited, Has_Limited_Comp);
                  end if;
               end;
            end if;
         end;
      end loop;

      -- RM 3.8.1(15-16): Verify complete coverage when 'others' is omitted
      if not Seen_Others and then Choice_Valid and then Node_Valid (Disc_T)
        and then Is_Discrete (Disc_T)
      then
         if Has_Req_Rng then
            if Req_Lo <= Req_Hi and then not Covers_Range (Choices, Req_Lo, Req_Hi) then
               Sem_Error
                 (S, VP_Node,
                  "variant part does not cover all values of discriminant; 'others' required (RM 3.8.1(15-16))");
            end if;
         elsif Get_Node (Base_Type_Decl (Disc_T)).Decl_Kind = A_Formal_Type_Declaration then
            Sem_Error
              (S, VP_Node,
               "variant part on generic formal discrete discriminant requires 'others' (RM 3.8.1(16))");
         end if;
      end if;
   end Analyze_Variant_Part;

   function Is_Current_Scope_Decl
     (S    : Sem_Context;
      Name : Name_Id;
      Decl : Node_Id) return Boolean
   is
      Cands : constant Node_Vecs.Vector := Lookup_Current_Scope (S, Name);
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      for C of Cands loop
         if Decl_Of_Def_Name (C) = Decl then
            return True;
         end if;
      end loop;
      return False;
   end Is_Current_Scope_Decl;

   -- True if Expr is a bare direct_name denoting a discriminant of the current record/protected type
   function Is_Current_Record_Discrim (S : Sem_Context; Expr : Node_Id) return Boolean is
      ER : Node_Rec;
      D  : Node_Id := Nil_Node_Id;
   begin
      if not Node_Valid (Expr) then
         return False;
      end if;
      ER := Get_Node (Expr);
      if ER.Elem_Kind /= An_Expression or else ER.Expr_Kind /= An_Identifier then
         return False;
      end if;
      D := (if Node_Valid (ER.Sem_Decl) then ER.Sem_Decl
            elsif Node_Valid (ER.Sem_Def) then Decl_Of_Def_Name (ER.Sem_Def)
            else Nil_Node_Id);
      return Node_Valid (D)
        and then Get_Node (D).Decl_Kind = A_Discriminant_Specification
        and then Is_Current_Scope_Decl (S, Simple_Name (Expr), D);
   end Is_Current_Record_Discrim;

   -- True if AST subtree N contains any reference to a discriminant of the current record/protected type
   function Contains_Current_Record_Discrim
     (S     : Sem_Context;
      N     : Node_Id;
      Depth : Natural := 0) return Boolean
   is
      NR : Node_Rec;
   begin
      if not Node_Valid (N) or else Depth > 64 then
         return False;
      end if;
      if Is_Current_Record_Discrim (S, N) then
         return True;
      end if;
      NR := Get_Node (N);
      if NR.Elem_Kind = An_Association then
         return Contains_Current_Record_Discrim (S, NR.C2, Depth + 1);
      end if;
      if NR.Elem_Kind = An_Expression and then NR.Expr_Kind = A_Selected_Component then
         return Contains_Current_Record_Discrim (S, NR.C1, Depth + 1);
      end if;
      if Contains_Current_Record_Discrim (S, NR.C1, Depth + 1)
        or else Contains_Current_Record_Discrim (S, NR.C2, Depth + 1)
        or else Contains_Current_Record_Discrim (S, NR.C3, Depth + 1)
      then
         return True;
      end if;
      for I in 1 .. List_Length (NR.L1) loop
         if Contains_Current_Record_Discrim (S, List_Item (NR.L1, I), Depth + 1) then
            return True;
         end if;
      end loop;
      for I in 1 .. List_Length (NR.L2) loop
         if Contains_Current_Record_Discrim (S, List_Item (NR.L2, I), Depth + 1) then
            return True;
         end if;
      end loop;
      return False;
   end Contains_Current_Record_Discrim;

   -- RM 3.8(12): In a component's constraint, any discriminant of the enclosing composite type
   -- must appear alone as a bare direct_name bound of an index constraint or as a discriminant
   -- constraint expression (never in a larger/parenthesized expression, never in a scalar range).
   procedure Check_Component_Constraint_Discrims
     (S      : in out Sem_Context;
      Constr : Node_Id)
   is
      procedure Check_Bound (B : Node_Id) is
      begin
         if Node_Valid (B)
           and then not Is_Current_Record_Discrim (S, B)
           and then Contains_Current_Record_Discrim (S, B)
         then
            Sem_Error
              (S, B,
               "discriminant in component constraint must appear alone as a direct name (RM 3.8(12))");
         end if;
      end Check_Bound;

      procedure Check_Discrete_Range (DR : Node_Id) is
         DRR : Node_Rec;
      begin
         if not Node_Valid (DR) then
            return;
         end if;
         DRR := Get_Node (DR);
         if DRR.Elem_Kind = A_Definition
           and then ((DRR.Def_Kind = A_Constraint
                      and then DRR.Constraint_Kind = A_Simple_Expression_Range)
                     or else (DRR.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                              and then DRR.Disc_Range_Kind = A_Discrete_Simple_Expression_Range))
         then
            Check_Bound (DRR.C1);
            Check_Bound (DRR.C2);
         elsif DRR.Elem_Kind = A_Definition
           and then DRR.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
           and then DRR.Disc_Range_Kind = A_Discrete_Subtype_Indication
         then
            if Node_Valid (DRR.C2) then
               Check_Discrete_Range (DRR.C2);
            end if;
         elsif Contains_Current_Record_Discrim (S, DR) then
            Sem_Error
              (S, DR,
               "discriminant in component constraint must appear alone as a direct name (RM 3.8(12))");
         end if;
      end Check_Discrete_Range;

      KR : Node_Rec;
   begin
      if not Node_Valid (Constr) then
         return;
      end if;
      KR := Get_Node (Constr);
      if KR.Elem_Kind /= A_Definition or else KR.Def_Kind /= A_Constraint then
         return;
      end if;

      case KR.Constraint_Kind is
         when An_Index_Constraint =>
            for I in 1 .. List_Length (KR.L1) loop
               Check_Discrete_Range (List_Item (KR.L1, I));
            end loop;

         when A_Discriminant_Constraint =>
            for I in 1 .. List_Length (KR.L1) loop
               declare
                  A   : constant Node_Id := List_Item (KR.L1, I);
                  Val : constant Node_Id :=
                    (if Node_Valid (A) and then Get_Node (A).Elem_Kind = An_Association
                     then Get_Node (A).C2
                     else A);
               begin
                  Check_Bound (Val);
               end;
            end loop;

         when others =>
            -- Scalar range / digits / delta constraint: discriminants are forbidden (RM 3.8(12))
            if Contains_Current_Record_Discrim (S, Constr) then
               Sem_Error
                 (S, Constr,
                  "discriminant cannot be used in a scalar constraint of a component (RM 3.8(12))");
            end if;
      end case;
   end Check_Component_Constraint_Discrims;

   -- RM 3.8(10): Within a record type definition (outside SK_Protected), a component
   -- declaration cannot directly reference another A_Component_Declaration of the same record.
   procedure Check_No_Direct_Record_Comp_Ref
     (S     : in out Sem_Context;
      N     : Node_Id;
      Depth : Natural := 0)
   is
      NR : Node_Rec;
   begin
      if not Node_Valid (N) or else Depth > 64 then
         return;
      end if;
      NR := Get_Node (N);
      if NR.Elem_Kind = An_Association then
         Check_No_Direct_Record_Comp_Ref (S, NR.C2, Depth + 1);
         return;
      end if;
      if NR.Elem_Kind = An_Expression then
         if NR.Expr_Kind = An_Identifier then
            declare
               D : constant Node_Id :=
                 (if Node_Valid (NR.Sem_Decl) then NR.Sem_Decl
                  elsif Node_Valid (NR.Sem_Def) then Decl_Of_Def_Name (NR.Sem_Def)
                  else Nil_Node_Id);
            begin
               if Node_Valid (D)
                 and then Get_Node (D).Decl_Kind = A_Component_Declaration
                 and then Is_Current_Scope_Decl (S, Simple_Name (N), D)
               then
                  Sem_Error
                    (S, N,
                     "component '" & Name_Text (NR.Name)
                     & "' cannot be directly referenced in a record component declaration (RM 3.8(10))");
               end if;
            end;
            return;
         elsif NR.Expr_Kind = A_Selected_Component then
            Check_No_Direct_Record_Comp_Ref (S, NR.C1, Depth + 1);
            return;
         elsif NR.Expr_Kind = A_Function_Call then
            Check_No_Direct_Record_Comp_Ref (S, NR.C1, Depth + 1);
            for I in 1 .. List_Length (NR.L1) loop
               Check_No_Direct_Record_Comp_Ref (S, List_Item (NR.L1, I), Depth + 1);
            end loop;
            return;
         elsif NR.Expr_Kind in A_Record_Aggregate | An_Extension_Aggregate then
            if NR.Expr_Kind = An_Extension_Aggregate then
               Check_No_Direct_Record_Comp_Ref (S, NR.C1, Depth + 1);
            end if;
            for I in 1 .. List_Length (NR.L1) loop
               Check_No_Direct_Record_Comp_Ref (S, List_Item (NR.L1, I), Depth + 1);
            end loop;
            return;
         end if;
      end if;
      Check_No_Direct_Record_Comp_Ref (S, NR.C1, Depth + 1);
      Check_No_Direct_Record_Comp_Ref (S, NR.C2, Depth + 1);
      Check_No_Direct_Record_Comp_Ref (S, NR.C3, Depth + 1);
      for I in 1 .. List_Length (NR.L1) loop
         Check_No_Direct_Record_Comp_Ref (S, List_Item (NR.L1, I), Depth + 1);
      end loop;
      for I in 1 .. List_Length (NR.L2) loop
         Check_No_Direct_Record_Comp_Ref (S, List_Item (NR.L2, I), Depth + 1);
      end loop;
   end Check_No_Direct_Record_Comp_Ref;

   procedure Analyze_Component_Decl
     (S                : in out Sem_Context;
      Comp_Decl        : Node_Id;
      Allow_Limited    : Boolean;
      Has_Limited_Comp : in out Boolean)
   is
      CR                : Node_Rec := Get_Node (Comp_Decl);
      Comp_T            : Node_Id  := Nil_Node_Id;
      Has_Inline_Constr : Boolean  := False;
      SI_Node           : Node_Id  := Nil_Node_Id;
   begin
      if Node_Valid (CR.C1) then
         declare
            CDR : Node_Rec := Get_Node (CR.C1);
         begin
            if CDR.Def_Kind = A_Component_Definition and then Node_Valid (CDR.C1) then
               SI_Node := CDR.C1;
               Comp_T := Resolve_Subtype_Indication (S, CDR.C1);
               Has_Inline_Constr :=
                 Get_Node (CDR.C1).Elem_Kind = A_Definition
                 and then Get_Node (CDR.C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (CDR.C1).C2);
               CDR.Sem_Type := Comp_T;
               Set_Node (CR.C1, CDR);
            else
               SI_Node := CR.C1;
               Comp_T := Resolve_Subtype_Indication (S, CR.C1);
               Has_Inline_Constr :=
                 CDR.Elem_Kind = A_Definition
                 and then CDR.Def_Kind = A_Subtype_Indication
                 and then Node_Valid (CDR.C2);
            end if;
         end;

         -- RM 3.8(12): Validate discriminant usage in component subtype constraint
         if Has_Inline_Constr and then Node_Valid (SI_Node) then
            Check_Component_Constraint_Discrims (S, Get_Node (SI_Node).C2);
         end if;
         -- RM 3.8(10): Disallow direct reference to sibling record component in subtype indication
         if Current_Scope_Kind (S) = SK_Record and then Node_Valid (SI_Node) then
            Check_No_Direct_Record_Comp_Ref (S, SI_Node);
         end if;
      end if;

      if Node_Valid (Comp_T) then
         if Is_Abstract_Type (Comp_T) and then not Is_Class_Wide (Comp_T) then
            Sem_Error
              (S, Comp_Decl,
               "component cannot be of an abstract type (RM 3.9.3(8))");
         elsif Is_Indefinite (Comp_T) and then not Has_Inline_Constr then
            Sem_Error
              (S, Comp_Decl,
               "component subtype must be definite (RM 3.8)");
         elsif Is_Incomplete (Comp_T) then
            Sem_Error
              (S, Comp_Decl,
               "component cannot be of an incomplete type (RM 3.10.1)");
         elsif Is_Limited_In_View (S, Comp_T) then
            Has_Limited_Comp := True;
            if not Allow_Limited then
               Sem_Error
                 (S, Comp_Decl,
                  "component of limited type is only allowed in a limited or untagged record or protected type (RM 7.5)");
            end if;
         elsif not Allow_Limited
           and then Node_Valid (CR.C1)
           and then (Get_Node (CR.C1).Is_Aliased
                     or else Get_Node (CR.C1).Trait_Kind = An_Aliased_Trait)
           and then Is_Unconstrained (Comp_T)
           and then not Has_Inline_Constr
         then
            -- RM 3.8(12), 3.6(11): Aliased component of nonlimited composite must be constrained
            Sem_Error
              (S, Comp_Decl,
               "aliased component of nonlimited record type must have a constrained subtype (RM 3.8(12))");
         end if;
      end if;

      if Node_Valid (CR.C2) then
         if Node_Valid (Comp_T) and then Is_Limited_In_View (S, Comp_T) then
            Sem_Error
              (S, CR.C2,
               "limited component cannot have a default initialization expression in Ada 95 (RM 7.5(2))");
         end if;
         declare
            Init_T : constant Node_Id := Resolve_Expr (S, CR.C2, Expected_T => Comp_T);
         begin
            if Node_Valid (Comp_T) and then Node_Valid (Init_T)
              and then not Types_Match (S, Init_T, Comp_T)
            then
               Sem_Error
                 (S, CR.C2,
                  "component default expression type does not match component subtype");
            end if;
            -- RM 3.8(10): Disallow direct reference to sibling record component in default expression
            if Current_Scope_Kind (S) = SK_Record then
               Check_No_Direct_Record_Comp_Ref (S, CR.C2);
            end if;
         end;
      end if;

      CR.Sem_Type          := Comp_T;
      CR.Is_Constrained_Obj := Has_Inline_Constr;
      Set_Node (Comp_Decl, CR);

      for J in 1 .. List_Length (CR.L1) loop
         declare
            DN : constant Node_Id := List_Item (CR.L1, J);
            DR : Node_Rec := Get_Node (DN);
         begin
            DR.Sem_Type           := Comp_T;
            DR.Sem_Decl           := Comp_Decl;
            DR.Is_Constrained_Obj := Has_Inline_Constr;
            Set_Node (DN, DR);
            Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
         end;
      end loop;
   end Analyze_Component_Decl;

   procedure Analyze_Record_Components
     (S                : in out Sem_Context;
      Comp_List        : List_Slice;
      Allow_Limited    : Boolean;
      Has_Limited_Comp : in out Boolean)
   is
   begin
      for I in 1 .. List_Length (Comp_List) loop
         declare
            Item : constant Node_Id := List_Item (Comp_List, I);
         begin
            if Node_Valid (Item) then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Pragma then
                     Analyze_Pragma (S, Item);
                  elsif IR.Elem_Kind = A_Declaration
                    and then IR.Decl_Kind = A_Component_Declaration
                  then
                     Analyze_Component_Decl (S, Item, Allow_Limited, Has_Limited_Comp);
                  elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                     Analyze_Variant_Part (S, Item, Allow_Limited, Has_Limited_Comp);
                  end if;
               end;
            end if;
         end;
      end loop;
   end Analyze_Record_Components;

   -- RM 3.6(11), 3.8(12): Post-check aliased unconstrained components on untagged
   -- records once Has_Limited_Comp is finalized.
   procedure Check_Aliased_Unconstrained_Comps
     (S         : in out Sem_Context;
      Comp_List : List_Slice)
   is
   begin
      for I in 1 .. List_Length (Comp_List) loop
         declare
            Item : constant Node_Id := List_Item (Comp_List, I);
         begin
            if Node_Valid (Item) then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
               begin
                  if IR.Elem_Kind = A_Declaration
                    and then IR.Decl_Kind = A_Component_Declaration
                  then
                     if Node_Valid (IR.C1)
                       and then (Get_Node (IR.C1).Is_Aliased
                                 or else Get_Node (IR.C1).Trait_Kind = An_Aliased_Trait)
                       and then Node_Valid (IR.Sem_Type)
                       and then Is_Unconstrained (IR.Sem_Type)
                       and then not IR.Is_Constrained_Obj
                     then
                        Sem_Error
                          (S, Item,
                           "aliased component of nonlimited record type must have a constrained subtype (RM 3.8(12))");
                     end if;
                  elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                     for V in 1 .. List_Length (IR.L1) loop
                        declare
                           Var : constant Node_Id := List_Item (IR.L1, V);
                        begin
                           if Node_Valid (Var) and then Get_Node (Var).Def_Kind = A_Variant then
                              Check_Aliased_Unconstrained_Comps (S, Get_Node (Var).L2);
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Check_Aliased_Unconstrained_Comps;

   -- Analyze an array definition (both named array type and anonymous array object)
   procedure Analyze_Array_Def
     (S             : in out Sem_Context;
      Arr_Def       : Node_Id;
      Is_Limited_Out : out Boolean)
   is
      VRec              : Node_Rec := Get_Node (Arr_Def);
      Comp_T            : Node_Id  := Nil_Node_Id;
      Has_Inline_Constr : Boolean  := False;
   begin
      Is_Limited_Out := False;

      -- Component definition
      if Node_Valid (VRec.C1) then
         declare
            CDR : Node_Rec := Get_Node (VRec.C1);
         begin
            if CDR.Def_Kind = A_Component_Definition and then Node_Valid (CDR.C1) then
               Comp_T := Resolve_Subtype_Indication (S, CDR.C1);
               Has_Inline_Constr :=
                 Get_Node (CDR.C1).Elem_Kind = A_Definition
                 and then Get_Node (CDR.C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (CDR.C1).C2);
               CDR.Sem_Type := Comp_T;
               Set_Node (VRec.C1, CDR);
            else
               Comp_T := Resolve_Subtype_Indication (S, VRec.C1);
               Has_Inline_Constr :=
                 CDR.Elem_Kind = A_Definition
                 and then CDR.Def_Kind = A_Subtype_Indication
                 and then Node_Valid (CDR.C2);
            end if;
         end;
      end if;

      if Node_Valid (Comp_T) then
         if Is_Abstract_Type (Comp_T) and then not Is_Class_Wide (Comp_T) then
            Sem_Error
              (S, VRec.C1,
               "array component cannot be of an abstract type (RM 3.9.3(8))");
         elsif Is_Indefinite (Comp_T) and then not Has_Inline_Constr then
            Sem_Error
              (S, VRec.C1,
               "array component subtype must be definite (RM 3.6(11))");
         elsif Is_Incomplete (Comp_T) then
            Sem_Error
              (S, VRec.C1,
               "array component cannot be of an incomplete type (RM 3.10.1)");
         elsif not Is_Limited_In_View (S, Comp_T)
           and then Node_Valid (VRec.C1)
           and then (Get_Node (VRec.C1).Is_Aliased
                     or else Get_Node (VRec.C1).Trait_Kind = An_Aliased_Trait)
           and then Is_Unconstrained (Comp_T)
           and then not Has_Inline_Constr
         then
            -- RM 3.6(11): Aliased array component of nonlimited type must be constrained
            Sem_Error
              (S, VRec.C1,
               "aliased array component of nonlimited type must have a constrained subtype (RM 3.6(11))");
         end if;
         if Is_Limited_In_View (S, Comp_T) then
            Is_Limited_Out := True;
         end if;
      end if;

      -- Index definitions
      if VRec.Type_Kind = An_Unconstrained_Array_Definition then
         for I in 1 .. List_Length (VRec.L1) loop
            declare
               Idx_N : constant Node_Id := List_Item (VRec.L1, I);
               Idx_T : Node_Id;
            begin
               if Node_Valid (Idx_N) then
                  Idx_T := Resolve_Subtype_Mark (S, Idx_N);
                  if Node_Valid (Idx_T) and then not Is_Discrete (Idx_T) then
                     Sem_Error
                       (S, Idx_N,
                        "array index subtype must be discrete (RM 3.6)");
                  end if;
               end if;
            end;
         end loop;
      else
         -- A_Constrained_Array_Definition
         for I in 1 .. List_Length (VRec.L1) loop
            declare
               Idx_N : constant Node_Id := List_Item (VRec.L1, I);
               Idx_T : Node_Id;
            begin
               if Node_Valid (Idx_N) then
                  Idx_T := Resolve_Range (S, Idx_N);
                  if Node_Valid (Idx_T) and then Is_Universal_Int (S, Idx_T) then
                     -- RM 3.6(17): universal_integer bounds default to Standard.Integer
                     declare
                        IR : Node_Rec := Get_Node (Idx_N);
                     begin
                        IR.Sem_Type := S.Std.Integer_Decl;
                        Set_Node (Idx_N, IR);
                     end;
                     Idx_T := S.Std.Integer_Decl;
                  end if;
                  if Node_Valid (Idx_T) and then not Is_Discrete (Idx_T) then
                     Sem_Error
                       (S, Idx_N,
                        "array index range must be of a discrete type (RM 3.6)");
                  end if;
               end if;
            end;
         end loop;
      end if;

      VRec.Sem_Type := Comp_T;
      Set_Node (Arr_Def, VRec);
   end Analyze_Array_Def;

   -- Check completion conformance when Full_Decl completes Prev_Decl (RM 7.3, 3.10.1)
   procedure Check_And_Link_Type_Completion
     (S         : in out Sem_Context;
      Prev_Decl : Node_Id;
      Full_Decl : Node_Id)
   is
      PR : Node_Rec := Get_Node (Prev_Decl);
      FR : Node_Rec := Get_Node (Full_Decl);

      -- RM 7.3(10): Walk unconstrained derived type chain to detect indefinite full view
      function Is_Indefinite_Full_View (T : Node_Id) return Boolean is
         Cur : Node_Id := T;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            if Is_Indefinite (Cur) then
               return True;
            end if;
            declare
               CR : constant Node_Rec := Get_Node (Cur);
               V  : constant Node_Id  := CR.C2;
            begin
               if CR.Decl_Kind = An_Ordinary_Type_Declaration
                 and then Node_Valid (V)
                 and then Get_Node (V).Def_Kind = A_Type_Definition
                 and then Get_Node (V).Type_Kind = A_Derived_Type_Definition
               then
                  declare
                     VR  : constant Node_Rec := Get_Node (V);
                     Has_Constr : constant Boolean :=
                       Node_Valid (VR.C1)
                       and then Get_Node (VR.C1).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (VR.C1).C2);
                  begin
                     if Has_Constr or else not Node_Valid (VR.Sem_Type)
                       or else VR.Sem_Type = Cur
                     then
                        exit;
                     end if;
                     Cur := VR.Sem_Type;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;
         return False;
      end Is_Indefinite_Full_View;
      -- RM 6.3.1(19-24): Full conformance check for discriminant default expressions
      function Discr_Defaults_Conform
        (E1, E2 : Node_Id;
         Depth  : Natural := 0) return Boolean
      is
         R1, R2 : Node_Rec;

         function Resolved_Entity (R : Node_Rec) return Node_Id is
            Def : constant Node_Id := R.Sem_Def;
            D   : constant Node_Id := R.Sem_Decl;
         begin
            if Node_Valid (Def) then
               declare
                  Def_Decl : constant Node_Id := Decl_Of_Def_Name (Def);
               begin
                  if Node_Valid (Def_Decl)
                    and then Get_Node (Def_Decl).Decl_Kind = A_Constant_Declaration
                    and then Node_Valid (Get_Node (Def).Sem_Extra)
                    and then Get_Node (Decl_Of_Def_Name (Get_Node (Def).Sem_Extra)).Decl_Kind =
                      A_Deferred_Constant_Declaration
                  then
                     return Get_Node (Def).Sem_Extra;
                  end if;
               end;
               return Def;
            elsif Node_Valid (D) then
               return D;
            end if;
            return Nil_Node_Id;
         end Resolved_Entity;

         function Is_Direct_Or_Expanded (R : Node_Rec) return Boolean is
         begin
            if R.Elem_Kind /= An_Expression then
               return False;
            end if;
            if R.Expr_Kind in
              An_Identifier | An_Enumeration_Literal | An_Operator_Symbol | A_Character_Literal
            then
               return True;
            end if;
            if R.Expr_Kind = A_Selected_Component and then Node_Valid (R.C1) then
               declare
                  PR : constant Node_Rec := Get_Node (R.C1);
                  PD : Node_Id := PR.Sem_Decl;
               begin
                  if not Node_Valid (PD) and then Node_Valid (PR.Sem_Def) then
                     PD := Decl_Of_Def_Name (PR.Sem_Def);
                  end if;
                  if Node_Valid (PD) and then Get_Node (PD).Elem_Kind = A_Declaration then
                     return Get_Node (PD).Decl_Kind in
                       A_Package_Declaration | A_Package_Body_Declaration |
                       A_Package_Renaming_Declaration | A_Package_Instantiation |
                       A_Formal_Package_Declaration | A_Formal_Package_Declaration_With_Box |
                       A_Generic_Package_Declaration | A_Generic_Package_Renaming_Declaration |
                       A_Procedure_Declaration | A_Function_Declaration |
                       A_Procedure_Body_Declaration | A_Function_Body_Declaration |
                       A_Generic_Procedure_Declaration | A_Generic_Function_Declaration |
                       A_Task_Type_Declaration | A_Task_Body_Declaration |
                       A_Protected_Type_Declaration | A_Protected_Body_Declaration;
                  end if;
               end;
            end if;
            return False;
         end Is_Direct_Or_Expanded;
      begin
         if Depth > 64 then
            return False;
         end if;
         if not Node_Valid (E1) and then not Node_Valid (E2) then
            return True;
         end if;
         if not Node_Valid (E1) or else not Node_Valid (E2) then
            return False;
         end if;
         if E1 = E2 then
            return True;
         end if;
         R1 := Get_Node (E1);
         R2 := Get_Node (E2);
         if Is_Direct_Or_Expanded (R1) and then Is_Direct_Or_Expanded (R2) then
            declare
               D1 : constant Node_Id := Resolved_Entity (R1);
               D2 : constant Node_Id := Resolved_Entity (R2);
            begin
               if Node_Valid (D1) and then Node_Valid (D2) then
                  return D1 = D2;
               end if;
            end;
         end if;
         if R1.Elem_Kind /= R2.Elem_Kind then
            return False;
         end if;
         if R1.Elem_Kind = An_Expression then
            if R1.Expr_Kind /= R2.Expr_Kind then
               return False;
            end if;
            case R1.Expr_Kind is
               when An_Integer_Literal =>
                  declare
                     V1, V2   : Big_Int;
                     Ok1, Ok2 : Boolean;
                  begin
                     Parse_Ada_Int (Name_Text (R1.Name), V1, Ok1);
                     Parse_Ada_Int (Name_Text (R2.Name), V2, Ok2);
                     if Ok1 and then Ok2 then
                        return V1 = V2;
                     end if;
                     return Name_Text (R1.Name) = Name_Text (R2.Name);
                  end;
               when A_Real_Literal =>
                  declare
                     V1, V2   : Univ_Real;
                     Ok1, Ok2 : Boolean;
                  begin
                     Parse_Ada_Real (Name_Text (R1.Name), V1, Ok1);
                     Parse_Ada_Real (Name_Text (R2.Name), V2, Ok2);
                     if Ok1 and then Ok2 then
                        return V1 = V2;
                     end if;
                     return Name_Text (R1.Name) = Name_Text (R2.Name);
                  end;
               when A_String_Literal | A_Character_Literal =>
                  return Name_Text (R1.Name) = Name_Text (R2.Name);
               when A_Null_Literal =>
                  return True;
               when An_Identifier | An_Enumeration_Literal | An_Operator_Symbol =>
                  return Same_Name (R1.Name, R2.Name);
               when A_Parenthesized_Expression | An_Explicit_Dereference |
                    An_Allocation_From_Subtype | An_Allocation_From_Qualified_Expression =>
                  return Discr_Defaults_Conform (R1.C1, R2.C1, Depth + 1);
               when A_Selected_Component | A_Slice |
                    An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit |
                    An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test |
                    An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test |
                    A_Type_Conversion | A_Qualified_Expression =>
                  return Discr_Defaults_Conform (R1.C1, R2.C1, Depth + 1)
                    and then Discr_Defaults_Conform (R1.C2, R2.C2, Depth + 1);
               when A_Function_Call | An_Indexed_Component |
                    A_Record_Aggregate | An_Extension_Aggregate |
                    A_Positional_Array_Aggregate | A_Named_Array_Aggregate =>
                  if not Discr_Defaults_Conform (R1.C1, R2.C1, Depth + 1)
                    or else List_Length (R1.L1) /= List_Length (R2.L1)
                  then
                     return False;
                  end if;
                  for I in 1 .. List_Length (R1.L1) loop
                     if not Discr_Defaults_Conform
                       (List_Item (R1.L1, I), List_Item (R2.L1, I), Depth + 1)
                     then
                        return False;
                     end if;
                  end loop;
                  return True;
               when An_Attribute_Reference =>
                  if R1.Attr_Kind /= R2.Attr_Kind
                    or else not Discr_Defaults_Conform (R1.C1, R2.C1, Depth + 1)
                    or else List_Length (R1.L1) /= List_Length (R2.L1)
                  then
                     return False;
                  end if;
                  for I in 1 .. List_Length (R1.L1) loop
                     if not Discr_Defaults_Conform
                       (List_Item (R1.L1, I), List_Item (R2.L1, I), Depth + 1)
                     then
                        return False;
                     end if;
                  end loop;
                  return True;
               when Not_An_Expression =>
                  return False;
            end case;
         elsif R1.Elem_Kind = An_Association then
            if R1.Assoc_Kind /= R2.Assoc_Kind
              or else not Discr_Defaults_Conform (R1.C1, R2.C1, Depth + 1)
              or else not Discr_Defaults_Conform (R1.C2, R2.C2, Depth + 1)
              or else List_Length (R1.L1) /= List_Length (R2.L1)
            then
               return False;
            end if;
            for I in 1 .. List_Length (R1.L1) loop
               if not Discr_Defaults_Conform
                 (List_Item (R1.L1, I), List_Item (R2.L1, I), Depth + 1)
               then
                  return False;
               end if;
            end loop;
            return True;
         elsif R1.Elem_Kind = A_Definition then
            if R1.Def_Kind /= R2.Def_Kind then
               return False;
            end if;
            if R1.Def_Kind = An_Others_Choice then
               return True;
            end if;
            return Discr_Defaults_Conform (R1.C1, R2.C1, Depth + 1)
              and then Discr_Defaults_Conform (R1.C2, R2.C2, Depth + 1)
              and then Discr_Defaults_Conform (R1.C3, R2.C3, Depth + 1);
         end if;
         return False;
      end Discr_Defaults_Conform;
   begin
      -- Link both directions
      PR.Sem_Body := Full_Decl;
      FR.Sem_Decl := Prev_Decl;

      if PR.Decl_Kind = A_Private_Type_Declaration then
         if PR.Is_Tagged and then not FR.Is_Tagged then
            Sem_Error
              (S, Full_Decl,
               "full view of a tagged private type must be tagged (RM 7.3(7))");
         end if;
         if not PR.Is_Limited and then (FR.Is_Limited or else Is_Limited_In_View (S, Full_Decl)) then
            Sem_Error
              (S, Full_Decl,
               "full view of a non-limited private type cannot be limited (RM 7.3(7))");
         end if;
         if FR.Is_Abstract and then not PR.Is_Abstract then
            Sem_Error
              (S, Full_Decl,
               "full view cannot be abstract when partial view is not abstract (RM 3.9.3(2))");
         end if;
         -- RM 7.3(10): Partial view without discriminant part requires a definite full view
         if not Node_Valid (PR.C1) and then Is_Indefinite_Full_View (Full_Decl) then
            Sem_Error
              (S, Full_Decl,
               "full view of private type without discriminants must be a definite subtype (RM 7.3(10))");
         end if;
      elsif PR.Decl_Kind = A_Private_Extension_Declaration then
         if not FR.Is_Tagged then
            Sem_Error
              (S, Full_Decl,
               "full view of a private extension must be a tagged type (RM 7.3(8))");
         end if;
         if not PR.Is_Limited and then (FR.Is_Limited or else Is_Limited_In_View (S, Full_Decl)) then
            Sem_Error
              (S, Full_Decl,
               "full view of a non-limited private extension cannot be limited (RM 7.3)");
         end if;
         if FR.Is_Abstract and then not PR.Is_Abstract then
            Sem_Error
              (S, Full_Decl,
               "full view cannot be abstract when private extension is not abstract (RM 3.9.3(2))");
         end if;
         -- Verify full view is a descendant of the private extension's ancestor
         if Node_Valid (PR.C2) and then Node_Valid (Get_Node (PR.C2).C1) then
            declare
               Anc_T : constant Node_Id := Get_Node (Get_Node (PR.C2).C1).Sem_Type;
            begin
               if Node_Valid (Anc_T) and then not Is_Ancestor_Of (Anc_T, Full_Decl) then
                  Sem_Error
                    (S, Full_Decl,
                     "full view of private extension must be a descendant of the ancestor type (RM 7.3(8))");
               end if;
            end;
         end if;
      end if;

      -- Verify known discriminant conformance if partial view had a known discriminant part
      -- (RM 7.3(12), 3.10.1(4), 6.3.1(18))
      if Node_Valid (PR.C1)
        and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part
      then
         if not Node_Valid (FR.C1)
           or else Get_Node (FR.C1).Def_Kind /= A_Known_Discriminant_Part
         then
            Sem_Error
              (S, Full_Decl,
               "full type declaration must repeat the known discriminant part of the partial view (RM 7.3(7))");
         elsif Count_Params (Get_Node (PR.C1).L1) /= Count_Params (Get_Node (FR.C1).L1) then
            Sem_Error
              (S, Full_Decl,
               "discriminant count of full view does not match partial view (RM 7.3(7))");
         else
            declare
               P_Names : Node_Vecs.Vector;
               P_Specs : Node_Vecs.Vector;
               F_Names : Node_Vecs.Vector;
               F_Specs : Node_Vecs.Vector;
            begin
               for I in 1 .. List_Length (Get_Node (PR.C1).L1) loop
                  declare
                     DS : constant Node_Id := List_Item (Get_Node (PR.C1).L1, I);
                  begin
                     if Node_Valid (DS) then
                        for J in 1 .. List_Length (Get_Node (DS).L1) loop
                           P_Names.Append (List_Item (Get_Node (DS).L1, J));
                           P_Specs.Append (DS);
                        end loop;
                     end if;
                  end;
               end loop;
               for I in 1 .. List_Length (Get_Node (FR.C1).L1) loop
                  declare
                     DS : constant Node_Id := List_Item (Get_Node (FR.C1).L1, I);
                  begin
                     if Node_Valid (DS) then
                        for J in 1 .. List_Length (Get_Node (DS).L1) loop
                           F_Names.Append (List_Item (Get_Node (DS).L1, J));
                           F_Specs.Append (DS);
                        end loop;
                     end if;
                  end;
               end loop;
               for K in P_Names.First_Index .. P_Names.Last_Index loop
                  exit when K > F_Names.Last_Index;
                  declare
                     PN : constant Node_Id  := P_Names.Element (K);
                     FN : constant Node_Id  := F_Names.Element (K);
                     PS : constant Node_Rec := Get_Node (P_Specs.Element (K));
                     FS : constant Node_Rec := Get_Node (F_Specs.Element (K));
                  begin
                     if not Same_Name (Simple_Name (PN), Simple_Name (FN)) then
                        Sem_Error
                          (S, FN,
                           "discriminant name does not conform to partial view (RM 7.3(12), 6.3.1(18))");
                     elsif PS.Trait_Kind /= FS.Trait_Kind then
                        Sem_Error
                          (S, FN,
                           "discriminant access definition does not conform to partial view (RM 7.3(12))");
                     elsif PS.Trait_Kind = An_Access_Definition_Trait then
                        if Node_Valid (PS.Sem_Type) and then Node_Valid (FS.Sem_Type)
                          and then not Subtypes_Statically_Match
                            (S, Designated_Type (PS.Sem_Type), Designated_Type (FS.Sem_Type))
                        then
                           Sem_Error
                             (S, FN,
                              "access discriminant designated subtype does not statically match partial view (RM 7.3(12))");
                        end if;
                     elsif Node_Valid (PS.Sem_Type) and then Node_Valid (FS.Sem_Type)
                       and then not Subtypes_Statically_Match (S, PS.Sem_Type, FS.Sem_Type)
                     then
                        Sem_Error
                          (S, FN,
                           "discriminant subtype does not statically match partial view (RM 7.3(12))");
                     end if;
                     if Node_Valid (PS.C2) /= Node_Valid (FS.C2) then
                        Sem_Error
                          (S, FN,
                           "discriminant default expression presence does not conform to partial view (RM 7.3(12))");
                     elsif Node_Valid (PS.C2) and then Node_Valid (FS.C2)
                       and then not Discr_Defaults_Conform (PS.C2, FS.C2)
                     then
                        Sem_Error
                          (S, FN,
                           "discriminant default expression does not fully conform to partial view (RM 7.3(12), 6.3.1(18))");
                     end if;
                  end;
               end loop;
            end;
         end if;
      end if;

      Set_Node (Prev_Decl, PR);
      Set_Node (Full_Decl, FR);

      -- Propagate tagged primitives and metadata between partial view and full view
      declare
         P_Info : Sem_Info_Rec := Get_Sem (S, Prev_Decl);
         F_Info : Sem_Info_Rec := Get_Sem (S, Full_Decl);
      begin
         -- For private extensions, Inherit_Primitives already merged & synced visible-part
         -- overrides and new primitives against the full view's parent; do not re-append.
         if not (PR.Decl_Kind = A_Private_Extension_Declaration
                 and then not F_Info.Primitives.Is_Empty)
         then
            -- Merge any primitives already registered on Prev_Decl (from visible part) into Full_Decl
            for Prim of P_Info.Primitives loop
               declare
                  Found : Boolean := False;
               begin
                  for FP of F_Info.Primitives loop
                     if FP = Prim then
                        Found := True;
                        exit;
                     end if;
                  end loop;
                  if not Found then
                     F_Info.Primitives.Append (Prim);
                  end if;
               end;
            end loop;
         end if;

         -- Mirror merged primitive list & tagged metadata back onto Prev_Decl
         P_Info.Primitives    := F_Info.Primitives;
         P_Info.Parent_Tagged := F_Info.Parent_Tagged;
         P_Info.Tag_Depth     := F_Info.Tag_Depth;
         P_Info.Is_Controlled := P_Info.Is_Controlled or else F_Info.Is_Controlled;
         P_Info.Is_Lim_Ctrl   := P_Info.Is_Lim_Ctrl or else F_Info.Is_Lim_Ctrl;
         F_Info.Is_Controlled := P_Info.Is_Controlled;
         F_Info.Is_Lim_Ctrl   := P_Info.Is_Lim_Ctrl;

         -- Propagate operational and representation clauses specified on the partial view
         -- before its completion (RM 13.1(10), 13.13.2, 13.3(55)).
         if Node_Valid (P_Info.Stream_Read) and then not Node_Valid (F_Info.Stream_Read) then
            F_Info.Stream_Read := P_Info.Stream_Read;
         elsif Node_Valid (F_Info.Stream_Read) and then not Node_Valid (P_Info.Stream_Read) then
            P_Info.Stream_Read := F_Info.Stream_Read;
         end if;
         if Node_Valid (P_Info.Stream_Write) and then not Node_Valid (F_Info.Stream_Write) then
            F_Info.Stream_Write := P_Info.Stream_Write;
         elsif Node_Valid (F_Info.Stream_Write) and then not Node_Valid (P_Info.Stream_Write) then
            P_Info.Stream_Write := F_Info.Stream_Write;
         end if;
         if Node_Valid (P_Info.Stream_Input) and then not Node_Valid (F_Info.Stream_Input) then
            F_Info.Stream_Input := P_Info.Stream_Input;
         elsif Node_Valid (F_Info.Stream_Input) and then not Node_Valid (P_Info.Stream_Input) then
            P_Info.Stream_Input := F_Info.Stream_Input;
         end if;
         if Node_Valid (P_Info.Stream_Output) and then not Node_Valid (F_Info.Stream_Output) then
            F_Info.Stream_Output := P_Info.Stream_Output;
         elsif Node_Valid (F_Info.Stream_Output) and then not Node_Valid (P_Info.Stream_Output) then
            P_Info.Stream_Output := F_Info.Stream_Output;
         end if;
         if Node_Valid (P_Info.CW_Stream_Read) and then not Node_Valid (F_Info.CW_Stream_Read) then
            F_Info.CW_Stream_Read := P_Info.CW_Stream_Read;
         elsif Node_Valid (F_Info.CW_Stream_Read) and then not Node_Valid (P_Info.CW_Stream_Read) then
            P_Info.CW_Stream_Read := F_Info.CW_Stream_Read;
         end if;
         if Node_Valid (P_Info.CW_Stream_Write) and then not Node_Valid (F_Info.CW_Stream_Write) then
            F_Info.CW_Stream_Write := P_Info.CW_Stream_Write;
         elsif Node_Valid (F_Info.CW_Stream_Write) and then not Node_Valid (P_Info.CW_Stream_Write) then
            P_Info.CW_Stream_Write := F_Info.CW_Stream_Write;
         end if;
         if Node_Valid (P_Info.CW_Stream_Input) and then not Node_Valid (F_Info.CW_Stream_Input) then
            F_Info.CW_Stream_Input := P_Info.CW_Stream_Input;
         elsif Node_Valid (F_Info.CW_Stream_Input) and then not Node_Valid (P_Info.CW_Stream_Input) then
            P_Info.CW_Stream_Input := F_Info.CW_Stream_Input;
         end if;
         if Node_Valid (P_Info.CW_Stream_Output) and then not Node_Valid (F_Info.CW_Stream_Output) then
            F_Info.CW_Stream_Output := P_Info.CW_Stream_Output;
         elsif Node_Valid (F_Info.CW_Stream_Output) and then not Node_Valid (P_Info.CW_Stream_Output) then
            P_Info.CW_Stream_Output := F_Info.CW_Stream_Output;
         end if;
         if P_Info.Has_Bit_Order and then not F_Info.Has_Bit_Order then
            F_Info.Has_Bit_Order := True;
            F_Info.Bit_Order_Val := P_Info.Bit_Order_Val;
         end if;
         if P_Info.Has_Storage_Pool and then not F_Info.Has_Storage_Pool then
            F_Info.Has_Storage_Pool := True;
         end if;
         if P_Info.Has_Ext_Tag and then not F_Info.Has_Ext_Tag then
            F_Info.Has_Ext_Tag := True;
            F_Info.Ext_Tag_Str := P_Info.Ext_Tag_Str;
         elsif F_Info.Has_Ext_Tag and then not P_Info.Has_Ext_Tag then
            P_Info.Has_Ext_Tag := True;
            P_Info.Ext_Tag_Str := F_Info.Ext_Tag_Str;
         end if;
         if P_Info.Has_Align and then not F_Info.Has_Align then
            F_Info.Has_Align   := True;
            F_Info.Align_Bytes := P_Info.Align_Bytes;
         end if;
         if P_Info.Has_Comp_Size and then not F_Info.Has_Comp_Size then
            F_Info.Has_Comp_Size  := True;
            F_Info.Comp_Size_Bits := P_Info.Comp_Size_Bits;
         end if;
         if P_Info.Has_Storage_Sz and then not F_Info.Has_Storage_Sz then
            F_Info.Has_Storage_Sz  := True;
            F_Info.Storage_Sz_Expr := P_Info.Storage_Sz_Expr;
         end if;

         -- If partial view had a 'Size clause, propagate & verify full type fits (RM 13.3(55))
         if P_Info.Has_Size then
            if not F_Info.Has_Size then
               F_Info.Has_Size  := True;
               F_Info.Size_Bits := P_Info.Size_Bits;
            end if;
            declare
               Min_B : constant Integer_64 := Min_Type_Size_Bits (S, Full_Decl);
            begin
               if Min_B > 0 and then P_Info.Size_Bits < Min_B then
                  Sem_Error
                    (S, Full_Decl,
                     "full type requires more bits than 'Size specified on partial view (RM 13.3(55))");
               end if;
            end;
         end if;

         Put_Sem (S, Prev_Decl, P_Info);
         Put_Sem (S, Full_Decl, F_Info);
      end;
   end Check_And_Link_Type_Completion;

   function Is_Constant_Object_Name (Expr : Node_Id) return Boolean;

   -- Check if an expression refers to a variant subcomponent of an unconstrained variable (RM 8.5.1(5))
   function Depends_On_Mutable_Discriminant (Expr : Node_Id) return Boolean is
      -- True if AST subtree N (e.g. a component's subtype constraint) references any discriminant
      function Subtree_Has_Discrim (N : Node_Id; Depth : Natural := 0) return Boolean is
         NR : Node_Rec;
      begin
         if not Node_Valid (N) or else Depth > 32 then
            return False;
         end if;
         NR := Get_Node (N);
         if NR.Elem_Kind = An_Expression and then NR.Expr_Kind = An_Identifier then
            declare
               D : constant Node_Id :=
                 (if Node_Valid (NR.Sem_Decl) then NR.Sem_Decl
                  elsif Node_Valid (NR.Sem_Def) then Decl_Of_Def_Name (NR.Sem_Def)
                  else Nil_Node_Id);
            begin
               if Node_Valid (D) and then Get_Node (D).Decl_Kind = A_Discriminant_Specification then
                  return True;
               end if;
            end;
         end if;
         if Subtree_Has_Discrim (NR.C1, Depth + 1)
           or else Subtree_Has_Discrim (NR.C2, Depth + 1)
           or else Subtree_Has_Discrim (NR.C3, Depth + 1)
         then
            return True;
         end if;
         for I in 1 .. List_Length (NR.L1) loop
            if Subtree_Has_Discrim (List_Item (NR.L1, I), Depth + 1) then
               return True;
            end if;
         end loop;
         for I in 1 .. List_Length (NR.L2) loop
            if Subtree_Has_Discrim (List_Item (NR.L2, I), Depth + 1) then
               return True;
            end if;
         end loop;
         return False;
      end Subtree_Has_Discrim;

      function Comp_Depends_On_Discrim (CDecl : Node_Id) return Boolean is
         CDR : Node_Rec;
      begin
         if not Node_Valid (CDecl)
           or else Get_Node (CDecl).Decl_Kind /= A_Component_Declaration
         then
            return False;
         end if;
         CDR := Get_Node (CDecl);
         -- 1. Component is declared inside a variant (RM 3.7(21))
         if Node_Valid (CDR.Parent) and then Get_Node (CDR.Parent).Def_Kind = A_Variant then
            return True;
         end if;
         -- 2. Component's subtype indication has a constraint depending on a discriminant
         --    (e.g. `F2 : R0 (D);` or `F3 : A0 (1 .. D);` — RM 3.7(19-20)).
         if Node_Valid (CDR.C1) then
            declare
               CD : constant Node_Rec := Get_Node (CDR.C1);
               SI : Node_Id := CDR.C1;
            begin
               if CD.Def_Kind = A_Component_Definition and then Node_Valid (CD.C1) then
                  SI := CD.C1;
               end if;
               if Node_Valid (SI) and then Get_Node (SI).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (SI).C2)
               then
                  if Subtree_Has_Discrim (Get_Node (SI).C2) then
                     return True;
                  end if;
               elsif Node_Valid (SI) and then Get_Node (SI).Def_Kind = A_Type_Definition
                 and then Get_Node (SI).Type_Kind = A_Constrained_Array_Definition
               then
                  for I in 1 .. List_Length (Get_Node (SI).L1) loop
                     if Subtree_Has_Discrim (List_Item (Get_Node (SI).L1, I)) then
                        return True;
                     end if;
                  end loop;
               end if;
            end;
         end if;
         return False;
      end Comp_Depends_On_Discrim;

      Cur : Node_Id := Expr;
   begin
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            exit when CR.Elem_Kind /= An_Expression;
            if CR.Expr_Kind = A_Selected_Component then
               if Node_Valid (CR.C2) and then Node_Valid (Get_Node (CR.C2).Sem_Def) then
                  declare
                     CDecl : constant Node_Id := Decl_Of_Def_Name (Get_Node (CR.C2).Sem_Def);
                  begin
                     if Comp_Depends_On_Discrim (CDecl) then
                        -- Discriminant-dependent component! Check if prefix record object is
                        -- unconstrained & non-constant (or a generic formal `in out` object
                        -- whose base type has defaulted discriminants, RM 8.5.1(5), 12.4(9)).
                        if Node_Valid (CR.C1) then
                           declare
                              Pref_T : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                              Pref_R : constant Node_Rec := Get_Node (CR.C1);
                              Pref_D : constant Node_Id :=
                                (if Node_Valid (Pref_R.Sem_Decl) then Pref_R.Sem_Decl
                                 elsif Node_Valid (Pref_R.Sem_Def)
                                 then Decl_Of_Def_Name (Pref_R.Sem_Def)
                                 else Nil_Node_Id);
                              Is_Formal_In_Out : constant Boolean :=
                                Node_Valid (Pref_D)
                                and then Get_Node (Pref_D).Decl_Kind = A_Formal_Object_Declaration
                                and then Get_Node (Pref_D).Mode_Kind = An_In_Out_Mode;
                              Is_Constrained_Or_Const : Boolean :=
                                (not Is_Formal_In_Out)
                                and then (Pref_R.Is_Constrained_Obj
                                          or else Pref_R.Is_Constant
                                          or else Pref_R.Is_Aliased
                                          or else Is_Constant_Object_Name (CR.C1));
                           begin
                              if not Is_Formal_In_Out and then not Is_Constrained_Or_Const then
                                 if Node_Valid (Pref_R.Sem_Def)
                                   and then (Get_Node (Pref_R.Sem_Def).Is_Constrained_Obj
                                             or else Get_Node (Pref_R.Sem_Def).Is_Constant
                                             or else Get_Node (Pref_R.Sem_Def).Is_Aliased)
                                 then
                                    Is_Constrained_Or_Const := True;
                                 elsif Node_Valid (Pref_R.Sem_Decl)
                                   and then (Get_Node (Pref_R.Sem_Decl).Is_Constrained_Obj
                                             or else Get_Node (Pref_R.Sem_Decl).Is_Constant
                                             or else Get_Node (Pref_R.Sem_Decl).Is_Aliased)
                                 then
                                    Is_Constrained_Or_Const := True;
                                 elsif Pref_R.Expr_Kind = A_Selected_Component
                                   and then Node_Valid (Pref_R.C2)
                                 then
                                    declare
                                       SR2 : constant Node_Rec := Get_Node (Pref_R.C2);
                                    begin
                                       if (Node_Valid (SR2.Sem_Def)
                                           and then (Get_Node (SR2.Sem_Def).Is_Constrained_Obj
                                                     or else Get_Node (SR2.Sem_Def).Is_Constant
                                                     or else Get_Node (SR2.Sem_Def).Is_Aliased))
                                         or else (Node_Valid (SR2.Sem_Decl)
                                                  and then (Get_Node (SR2.Sem_Decl).Is_Constrained_Obj
                                                            or else Get_Node (SR2.Sem_Decl).Is_Constant
                                                            or else Get_Node (SR2.Sem_Decl).Is_Aliased))
                                       then
                                          Is_Constrained_Or_Const := True;
                                       end if;
                                    end;
                                 end if;
                              end if;
                              if Is_Formal_In_Out
                                and then Node_Valid (Pref_T)
                                and then Is_Unconstrained (Base_Type_Decl (Pref_T))
                                and then not Is_Indefinite (Base_Type_Decl (Pref_T))
                              then
                                 return True;
                              elsif Node_Valid (Pref_T)
                                and then Is_Unconstrained (Pref_T)
                                and then not Is_Indefinite (Pref_T)
                                and then not Is_Constrained_Or_Const
                              then
                                 return True;
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;
               Cur := CR.C1;
            elsif CR.Expr_Kind in An_Indexed_Component | A_Slice then
               Cur := CR.C1;
            else
               exit;
            end if;
         end;
      end loop;
      return False;
   end Depends_On_Mutable_Discriminant;

   -- Determine whether a resolved object name expression denotes a constant view
   function Is_Constant_Object_Name (Expr : Node_Id) return Boolean is
      Cur : Node_Id := Expr;
   begin
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            exit when CR.Elem_Kind /= An_Expression;
            case CR.Expr_Kind is
               when An_Explicit_Dereference =>
                  if Node_Valid (CR.C1) and then Node_Valid (Get_Node (CR.C1).Sem_Type) then
                     return Is_Access_Constant (Get_Node (CR.C1).Sem_Type);
                  end if;
                  return False;
               when A_Function_Call =>
                  return True; -- function result is a constant view
               when A_Type_Conversion =>
                  Cur := CR.C2;
               when An_Indexed_Component | A_Slice =>
                  if Node_Valid (CR.C1) and then Node_Valid (Get_Node (CR.C1).Sem_Type)
                    and then Is_Access (Get_Node (CR.C1).Sem_Type)
                  then
                     return Is_Access_Constant (Get_Node (CR.C1).Sem_Type);
                  end if;
                  Cur := CR.C1;
               when A_Selected_Component =>
                  if Node_Valid (CR.C1) and then Node_Valid (Get_Node (CR.C1).Sem_Type)
                    and then Is_Access (Get_Node (CR.C1).Sem_Type)
                  then
                     return Is_Access_Constant (Get_Node (CR.C1).Sem_Type);
                  end if;
                  if Node_Valid (CR.C1) and then Node_Valid (Get_Node (CR.C1).Sem_Decl)
                    and then Get_Node (Get_Node (CR.C1).Sem_Decl).Decl_Kind in
                      A_Package_Declaration | A_Package_Body_Declaration |
                      A_Package_Renaming_Declaration | A_Package_Instantiation
                  then
                     Cur := CR.C2;
                  else
                     Cur := CR.C1;
                  end if;
               when others =>
                  declare
                     Decl : Node_Id := CR.Sem_Decl;
                  begin
                     if not Node_Valid (Decl) and then Node_Valid (CR.Sem_Def) then
                        Decl := Decl_Of_Def_Name (CR.Sem_Def);
                     end if;
                     if Node_Valid (Decl) then
                        declare
                           DR : constant Node_Rec := Get_Node (Decl);
                        begin
                           if DR.Is_Constant
                             or else DR.Decl_Kind in
                               A_Constant_Declaration | A_Deferred_Constant_Declaration |
                               A_Loop_Parameter_Specification | An_Entry_Index_Specification |
                               A_Discriminant_Specification | A_Choice_Parameter_Specification
                             or else (DR.Decl_Kind in
                                        A_Parameter_Specification | A_Formal_Object_Declaration
                                      and then DR.Mode_Kind in A_Default_In_Mode | An_In_Mode)
                           then
                              return True;
                           end if;
                        end;
                     end if;
                  end;
                  return False;
            end case;
         end;
      end loop;
      return False;
   end Is_Constant_Object_Name;

   -- Find completing partial view (incomplete / private / private extension) in current scope
   function Find_Partial_Type_In_Scope (S : Sem_Context; Name : Name_Id) return Node_Id is
      Cands : constant Node_Vecs.Vector := Lookup_Current_Scope (S, Name);
   begin
      for C of Cands loop
         declare
            D : constant Node_Id := Decl_Of_Def_Name (C);
         begin
            if Node_Valid (D)
              and then Get_Node (D).Decl_Kind in
                An_Incomplete_Type_Declaration | A_Private_Type_Declaration |
                A_Private_Extension_Declaration
            then
               return D;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Partial_Type_In_Scope;

   -- Check if Subp_Decl has a controlling parameter/result of an abstract tagged type (RM 3.9.3(3))
   function Has_Controlling_Abstract_Tagged (Subp_Decl : Node_Id) return Boolean is
      Rec   : constant Node_Rec := Get_Node (Subp_Decl);
      Pkg   : constant Node_Id  := Rec.Parent;

      function Check_Mark (Mark : Node_Id) return Boolean is
         MT : Node_Id := Nil_Node_Id;
      begin
         if not Node_Valid (Mark) then
            return False;
         end if;
         MT := Get_Node (Mark).Sem_Type;
         if not Node_Valid (MT) then
            MT := Get_Node (Mark).Sem_Decl;
         end if;
         if not Node_Valid (MT) or else Is_Class_Wide (MT) then
            return False;
         end if;
         declare
            FT : constant Node_Id := First_Subtype_Decl (MT);
         begin
            if Node_Valid (FT) and then Is_Tagged (FT) and then Is_Abstract_Type (FT) then
               if not Node_Valid (Pkg) or else Get_Node (FT).Parent = Pkg then
                  return True;
               end if;
            end if;
         end;
      return False;
      end Check_Mark;
   begin
      -- RM 3.2.3(6), 3.9.3(3): Primitive operations of a tagged type can only be
      -- declared immediately within a package or generic package specification.
      if not Node_Valid (Pkg)
        or else Get_Node (Pkg).Elem_Kind /= A_Declaration
        or else Get_Node (Pkg).Decl_Kind not in
          A_Package_Declaration | A_Generic_Package_Declaration
      then
         return False;
      end if;

      for I in 1 .. List_Length (Rec.L2) loop
         declare
            P  : constant Node_Id := List_Item (Rec.L2, I);
            PT : Node_Id;
         begin
            if Node_Valid (P) then
               PT := Get_Node (P).Sem_Type;
               if Node_Valid (PT) and then Is_Access (PT)
                 and then Get_Node (P).Trait_Kind = An_Access_Definition_Trait
               then
                  PT := Designated_Type (PT);
               end if;
               if Node_Valid (PT) and then not Is_Class_Wide (PT) then
                  declare
                     FT : constant Node_Id := First_Subtype_Decl (PT);
                  begin
                     if Node_Valid (FT) and then Is_Tagged (FT) and then Is_Abstract_Type (FT)
                       and then (not Node_Valid (Pkg) or else Get_Node (FT).Parent = Pkg)
                     then
                        return True;
                     end if;
                  end;
               end if;
               if Check_Mark (Get_Node (P).C1) then
                  return True;
               end if;
            end if;
         end;
      end loop;

      if Rec.Decl_Kind = A_Function_Declaration then
         if Node_Valid (Rec.Sem_Type) and then not Is_Class_Wide (Rec.Sem_Type) then
            declare
               FT : constant Node_Id := First_Subtype_Decl (Rec.Sem_Type);
            begin
               if Node_Valid (FT) and then Is_Tagged (FT) and then Is_Abstract_Type (FT)
                 and then (not Node_Valid (Pkg) or else Get_Node (FT).Parent = Pkg)
               then
                  return True;
               end if;
            end;
         end if;
         if Check_Mark (Rec.C1) then
            return True;
         end if;
      end if;

      return False;
   end Has_Controlling_Abstract_Tagged;

   -- Analyze an entry declaration (inside task or protected spec)
   procedure Analyze_Entry_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec : Node_Rec := Get_Node (Decl);
      Def : constant Node_Id := First_Def_Name (Decl);
   begin
      if Node_Valid (Rec.C1) then
         declare
            Fam_T : Node_Id := Resolve_Range (S, Rec.C1);
         begin
            if Node_Valid (Fam_T) and then Is_Universal_Int (S, Fam_T) then
               Fam_T := S.Std.Integer_Decl;
               declare
                  CR : Node_Rec := Get_Node (Rec.C1);
               begin
                  CR.Sem_Type := Fam_T;
                  Set_Node (Rec.C1, CR);
               end;
            end if;
            if Node_Valid (Fam_T) and then not Is_Discrete (Fam_T) then
               Sem_Error (S, Rec.C1, "entry family index must be a discrete subtype (RM 9.5.2)");
            end if;
         end;
      end if;

      Analyze_Param_Profile (S, Rec.L2, Is_Function => False, Enter_In_Scope => False);
      -- RM 8.3(26): Check for duplicate formal parameter names in entry declaration
      declare
         Seen_P : Node_Vecs.Vector;
      begin
         for I in 1 .. List_Length (Rec.L2) loop
            declare
               P : constant Node_Id := List_Item (Rec.L2, I);
            begin
               if Node_Valid (P) then
                  for J in 1 .. List_Length (Get_Node (P).L1) loop
                     declare
                        DN  : constant Node_Id := List_Item (Get_Node (P).L1, J);
                        Dup : Boolean := False;
                     begin
                        for Prev of Seen_P loop
                           if Same_Name (Simple_Name (Prev), Simple_Name (DN)) then
                              Dup := True;
                              exit;
                           end if;
                        end loop;
                        if Dup then
                           Sem_Error
                             (S, DN,
                              "duplicate formal parameter '" & Name_Text (Simple_Name (DN))
                              & "' in entry declaration (RM 8.3(26))");
                        else
                           Seen_P.Append (DN);
                        end if;
                     end;
                  end loop;
               end if;
            end;
         end loop;
      end;
      Rec.Sem_Acc_Level := S.Cur_Acc_Level;
      Set_Node (Decl, Rec);

      if Node_Valid (Def) then
         Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
      end if;
   end Analyze_Entry_Decl;

   -- Analyze an entry body declaration (inside protected body)
   procedure Analyze_Entry_Body (S : in out Sem_Context; Decl : Node_Id) is
      Rec             : Node_Rec := Get_Node (Decl);
      Def             : constant Node_Id := First_Def_Name (Decl);
      Prot_Node       : constant Node_Id := Enclosing_Protected_Owner (S);
      Entry_Spec      : Node_Id := Nil_Node_Id;
      Saved_Loops     : Loop_Ctx_Vecs.Vector;
      Prev_In_Handler : constant Boolean := S.In_Handler;
   begin
      Analyze_Param_Profile (S, Rec.L2, Is_Function => False, Enter_In_Scope => False);

      -- Match against entry declaration in enclosing protected spec
      if Node_Valid (Prot_Node) and then Node_Valid (Def) then
         declare
            Cands : constant Node_Vecs.Vector :=
              Lookup_Selected (S, Prot_Node, Simple_Name (Def), Include_Priv => True);
         begin
            for C of Cands loop
               declare
                  CD : constant Node_Id := Decl_Of_Def_Name (C);
               begin
                  if Node_Valid (CD) and then Get_Node (CD).Decl_Kind = An_Entry_Declaration then
                     if Profiles_Conform (S, CD, Decl, Conf_Type) then
                        Entry_Spec := CD;
                        exit;
                     elsif not Node_Valid (Entry_Spec) then
                        Entry_Spec := CD;
                     end if;
                  end if;
               end;
            end loop;
         end;
      end if;

      if Node_Valid (Entry_Spec) then
         if not Profiles_Conform (S, Entry_Spec, Decl, Conf_Full) then
            Sem_Error
              (S, Decl,
               "entry body does not fully conform to entry declaration (RM 9.5.2)");
         end if;
         declare
            SR : Node_Rec := Get_Node (Entry_Spec);
         begin
            SR.Sem_Body := Decl;
            Set_Node (Entry_Spec, SR);
         end;
         Rec.Sem_Decl := Entry_Spec;
         Set_Node (Decl, Rec);
      else
         Sem_Error (S, Decl, "entry body has no matching entry declaration in protected spec");
      end if;

      Saved_Loops := S.Loop_Stack;
      S.Loop_Stack.Clear;
      Push_Scope (S, SK_Entry, Owner => Decl, Bump_Acc => True);

      -- Entry index specification (for entry families)
      if Node_Valid (Rec.C1) then
         declare
            ISR    : Node_Rec := Get_Node (Rec.C1);
            Idx_T  : Node_Id  := Nil_Node_Id;
            Idx_Def : constant Node_Id := First_Def_Name (Rec.C1);
         begin
            if Node_Valid (ISR.C1) then
               Idx_T := Resolve_Range (S, ISR.C1);
               if Node_Valid (Idx_T) and then Is_Universal_Int (S, Idx_T) then
                  Idx_T := S.Std.Integer_Decl;
               end if;
            end if;
            ISR.Sem_Type    := Idx_T;
            ISR.Is_Constant := True;
            Set_Node (Rec.C1, ISR);
            if Node_Valid (Idx_Def) then
               declare
                  DR : Node_Rec := Get_Node (Idx_Def);
               begin
                  DR.Sem_Type    := Idx_T;
                  DR.Sem_Decl    := Rec.C1;
                  DR.Is_Constant := True;
                  Set_Node (Idx_Def, DR);
               end;
               Enter_Decl (S, Idx_Def, Allow_Over => False, Check_Homo => True);
            end if;
         end;
      end if;

      -- Resolve barrier condition (RM 9.5.2(7): barrier can see protected components & entry index)
      if Node_Valid (Rec.C2) then
         Resolve_Condition (S, Rec.C2);
      end if;

      -- Enter formal parameters into entry body scope
      for I in 1 .. List_Length (Rec.L2) loop
         declare
            P : constant Node_Id := List_Item (Rec.L2, I);
         begin
            if Node_Valid (P) then
               for J in 1 .. List_Length (Get_Node (P).L1) loop
                  Enter_Decl
                    (S, List_Item (Get_Node (P).L1, J),
                     Allow_Over => False, Check_Homo => True);
               end loop;
            end if;
         end;
      end loop;

      S.Subp_Stack.Append
        ((Subp_Node      => Decl,
          Is_Function    => False,
          Ret_Type       => Nil_Node_Id,
          Is_Prot_Func   => False,
          Is_Entry_Body  => True,
          Is_Accept_Body => False,
          Has_Return     => False,
          Parent_Prot    => Prot_Node,
          Parent_Task    => Nil_Node_Id));

      S.In_Handler := False;

      Analyze_Decl_List (S, Rec.L3, Is_Private => False);
      Check_Completions (S, Rec.L3);
      A95_Sem.Stmts.Analyze_Stmt_List (S, Rec.L4);
      A95_Sem.Stmts.Analyze_Handlers (S, Rec.L5);

      S.Subp_Stack.Delete_Last;
      Pop_Scope (S);
      S.In_Handler := Prev_In_Handler;
      S.Loop_Stack := Saved_Loops;
   end Analyze_Entry_Body;

   -- RM 8.6(17): If Owner is an enclosing scope on S.Scopes (or a generic package
   -- whose current instance is being analyzed on S.Scopes), return the active
   -- enclosing package/generic specification node; otherwise return Nil_Node_Id.
   function Find_Enclosing_Scope_Owner (S : Sem_Context; Owner : Node_Id) return Node_Id is
   begin
      if not Node_Valid (Owner) then
         return Nil_Node_Id;
      end if;
      for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
         declare
            Sc_Own : constant Node_Id := S.Scopes.Element (I).Owner_Node;
            Spec   : Node_Id := Sc_Own;
         begin
            if Node_Valid (Sc_Own) then
               if Get_Node (Sc_Own).Elem_Kind = A_Declaration
                 and then Get_Node (Sc_Own).Decl_Kind = A_Package_Body_Declaration
                 and then Node_Valid (Get_Node (Sc_Own).Sem_Decl)
               then
                  Spec := Get_Node (Sc_Own).Sem_Decl;
               end if;

               if Sc_Own = Owner or else Spec = Owner then
                  return Spec;
               end if;

               -- Current-instance match during generic instantiation:
               -- Cloned_Spec has Sem_Inst_From => Gen_Spec.
               declare
                  Cur : Node_Id := Spec;
               begin
                  for Step in 1 .. 8 loop
                     exit when not Node_Valid (Cur);
                     declare
                        Orig : constant Node_Id := Get_Node (Cur).Sem_Inst_From;
                     begin
                        exit when not Node_Valid (Orig) or else Orig = Cur;
                        if Orig = Owner then
                           return Spec;
                        end if;
                        Cur := Orig;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Enclosing_Scope_Owner;

   -- RM 8.4(5): Re-apply use and use type clauses from a package/generic specification
   procedure Replay_Use_Clauses (S : in out Sem_Context; Items : List_Slice) is
   begin
      for I in 1 .. List_Length (Items) loop
         declare
            It : constant Node_Id := List_Item (Items, I);
         begin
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
                                 Add_Use_Package (S, Pkg);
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
   end Replay_Use_Clauses;

   -- Shared helper for Analyze_Subp_Body and Analyze_Body_Stub (RM 12.2):
   -- Locate a matching generic subprogram specification in the current scope (or
   -- unwrap a body stub linked to a generic spec) and open its generic formal symbols
   -- BEFORE analyzing the body/stub parameter profile and return subtype mark.
   procedure Open_Generic_Subp_Spec_If_Present
     (S       : in out Sem_Context;
      Owner   : Node_Id;
      Def     : Node_Id;
      Is_Func : Boolean;
      Spec    : in out Node_Id;
      Pushed  : out Boolean)
   is
   begin
      Pushed := False;
      if not Node_Valid (Spec) and then Node_Valid (Def) then
         declare
            Cands : constant Node_Vecs.Vector :=
              Lookup_Current_Scope (S, Simple_Name (Def));
         begin
            for C of Cands loop
               declare
                  CD : constant Node_Id := Decl_Of_Def_Name (C);
               begin
                  if Node_Valid (CD) and then CD /= Owner then
                     declare
                        CK : constant Declaration_Kinds := Get_Node (CD).Decl_Kind;
                     begin
                        if (not Is_Func and then CK = A_Generic_Procedure_Declaration)
                          or else (Is_Func and then CK = A_Generic_Function_Declaration)
                        then
                           Spec := CD;
                           exit;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;

      if Node_Valid (Spec)
        and then Get_Node (Spec).Decl_Kind in A_Procedure_Body_Stub | A_Function_Body_Stub
        and then Node_Valid (Get_Node (Spec).Sem_Decl)
        and then Get_Node (Get_Node (Spec).Sem_Decl).Decl_Kind in
          A_Generic_Procedure_Declaration | A_Generic_Function_Declaration
      then
         Spec := Get_Node (Spec).Sem_Decl;
      end if;

      if Node_Valid (Spec)
        and then Get_Node (Spec).Decl_Kind in
          A_Generic_Procedure_Declaration | A_Generic_Function_Declaration
      then
         Push_Scope (S, SK_Subprogram, Owner => Owner, Bump_Acc => True);
         Open_Owner_Symbols (S, Spec, Include_Priv => True);
         -- RM 8.4(5), 12.7: Re-apply use / use type clauses from the generic formal part
         Replay_Use_Clauses (S, Get_Node (Spec).L5);
         Pushed := True;
      end if;
   end Open_Generic_Subp_Spec_If_Present;

   procedure Analyze_Body_Stub (S : in out Sem_Context; Decl : Node_Id) is
      Rec : Node_Rec := Get_Node (Decl);
      Def : constant Node_Id := First_Def_Name (Decl);
   begin
      -- RM 10.1.3(3): Subprogram body stub cannot have an operator symbol as its designator
      if Rec.Decl_Kind in A_Procedure_Body_Stub | A_Function_Body_Stub
        and then Node_Valid (Def)
        and then Get_Node (Def).Def_Name_Kind = A_Defining_Operator_Symbol
      then
         Sem_Error
           (S, Def,
            "subprogram body stub cannot have an operator symbol as its designator (RM 10.1.3(3))");
      end if;

      -- RM 10.1.3(3): A body_stub shall appear immediately within the
      -- declarative_part of a compilation unit body (library body or subunit).
      if not Rec.Is_Part_Of_Instance and then not S.Scopes.Is_Empty then
         declare
            Cur_Sc     : constant Scope_Rec := S.Scopes.Last_Element;
            Owner      : constant Node_Id   := Cur_Sc.Owner_Node;
            In_CU_Body : Boolean := False;
         begin
            if Cur_Sc.Kind in SK_Package_Body | SK_Subprogram | SK_Task | SK_Protected
              and then Node_Valid (Owner)
            then
               declare
                  OU : constant Unit_Id := Get_Node (Owner).Unit;
               begin
                  if Unit_Valid (OU) and then Get_Unit (OU).Unit_Decl = Owner then
                     In_CU_Body := True;
                  elsif Cur_Sc.Kind in SK_Task | SK_Protected
                    and then Node_Valid (Get_Node (Owner).Sem_Body)
                  then
                     declare
                        Body_N : constant Node_Id := Get_Node (Owner).Sem_Body;
                        BU     : constant Unit_Id := Get_Node (Body_N).Unit;
                     begin
                        if Unit_Valid (BU) and then Get_Unit (BU).Unit_Decl = Body_N then
                           In_CU_Body := True;
                        end if;
                     end;
                  end if;
               end;
            end if;
            if not In_CU_Body then
               Sem_Error
                 (S, Decl,
                  "body stub must appear immediately in the outermost declarative part of a compilation unit body (RM 10.1.3(3))");
            end if;
         end;
      end if;

      case Rec.Decl_Kind is
         when A_Procedure_Body_Stub | A_Function_Body_Stub =>
            declare
               Is_Func      : constant Boolean := (Rec.Decl_Kind = A_Function_Body_Stub);
               Spec         : Node_Id := Nil_Node_Id;
               Pushed_Early : Boolean := False;
            begin
               Open_Generic_Subp_Spec_If_Present (S, Decl, Def, Is_Func, Spec, Pushed_Early);

               Analyze_Param_Profile
                 (S, Rec.L2,
                  Is_Function    => Is_Func,
                  Enter_In_Scope => False);
               if Is_Func and then Node_Valid (Rec.C1) then
                  Rec.Sem_Type := Resolve_Subtype_Mark (S, Rec.C1);
                  Set_Node (Decl, Rec);
               end if;

               if Pushed_Early then
                  Pop_Scope (S);
               end if;

               -- Link to prior spec if present, else enter as declaration
               if Node_Valid (Def) then
                  declare
                     Cands : constant Node_Vecs.Vector :=
                       Lookup_Current_Scope (S, Simple_Name (Def));
                  begin
                     if not Node_Valid (Spec) then
                        for C of Cands loop
                           declare
                              CD : constant Node_Id := Decl_Of_Def_Name (C);
                           begin
                              if Node_Valid (CD)
                                and then not Get_Node (CD).Is_Part_Of_Implicit
                                and then ((not Is_Func
                                           and then Get_Node (CD).Decl_Kind in
                                             A_Procedure_Declaration |
                                             A_Generic_Procedure_Declaration)
                                          or else (Is_Func
                                                   and then Get_Node (CD).Decl_Kind in
                                                     A_Function_Declaration |
                                                     A_Generic_Function_Declaration))
                                and then Profiles_Conform (S, CD, Decl, Conf_Type)
                              then
                                 Spec := CD;
                                 exit;
                              end if;
                           end;
                        end loop;
                     end if;

                     -- RM 10.1.3(14): Overloaded subprogram body stubs are illegal in the same declarative part
                     for C of Cands loop
                        declare
                           CD : constant Node_Id := Decl_Of_Def_Name (C);
                        begin
                           if Node_Valid (CD) and then CD /= Decl and then CD /= Spec then
                              if Get_Node (CD).Decl_Kind in A_Procedure_Body_Stub | A_Function_Body_Stub
                                or else (Node_Valid (Get_Node (CD).Sem_Body)
                                         and then Get_Node (Get_Node (CD).Sem_Body).Decl_Kind in
                                           A_Procedure_Body_Stub | A_Function_Body_Stub)
                              then
                                 Sem_Error
                                   (S, Decl,
                                    "overloaded subprogram body stubs are not allowed in the same declarative part (RM 10.1.3(14))");
                                 exit;
                              end if;
                           end if;
                        end;
                     end loop;

                     if Node_Valid (Spec) then
                        if not Profiles_Conform (S, Spec, Decl, Conf_Full) then
                           Sem_Error
                             (S, Decl,
                              "subprogram body stub does not fully conform to spec (RM 10.1.3)");
                        end if;
                        declare
                           SR : Node_Rec := Get_Node (Spec);
                        begin
                           if Node_Valid (SR.Sem_Body) and then SR.Sem_Body /= Decl then
                              Sem_Error (S, Decl, "duplicate body stub for subprogram (RM 10.1.3)");
                           end if;
                           SR.Sem_Body := Decl;
                           Set_Node (Spec, SR);
                        end;
                        Rec.Sem_Decl := Spec;
                        Set_Node (Decl, Rec);
                     else
                        Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
                     end if;
                  end;
               end if;
            end;

         when A_Package_Body_Stub | A_Task_Body_Stub | A_Protected_Body_Stub =>
            if Node_Valid (Def) then
               declare
                  Cands : constant Node_Vecs.Vector :=
                    Lookup_Current_Scope (S, Simple_Name (Def));
               begin
                  for C of Cands loop
                     declare
                        CD : Node_Id := Decl_Of_Def_Name (C);
                     begin
                        if Node_Valid (CD)
                          and then Rec.Decl_Kind in A_Task_Body_Stub | A_Protected_Body_Stub
                          and then Get_Node (CD).Decl_Kind in
                            A_Private_Type_Declaration | An_Incomplete_Type_Declaration
                        then
                           CD := Full_Type_Decl (CD);
                        end if;
                        if Node_Valid (CD)
                          and then ((Rec.Decl_Kind = A_Package_Body_Stub
                                     and then Get_Node (CD).Decl_Kind in
                                       A_Package_Declaration | A_Generic_Package_Declaration)
                                    or else (Rec.Decl_Kind = A_Task_Body_Stub
                                             and then Get_Node (CD).Decl_Kind in
                                               A_Task_Type_Declaration | A_Single_Task_Declaration)
                                    or else (Rec.Decl_Kind = A_Protected_Body_Stub
                                             and then Get_Node (CD).Decl_Kind in
                                               A_Protected_Type_Declaration
                                               | A_Single_Protected_Declaration))
                        then
                           declare
                              SR : Node_Rec := Get_Node (CD);
                           begin
                              SR.Sem_Body := Decl;
                              Set_Node (CD, SR);
                           end;
                           Rec.Sem_Decl := CD;
                           Set_Node (Decl, Rec);
                           exit;
                        end if;
                     end;
                  end loop;
               end;
            end if;
            if not Node_Valid (Rec.Sem_Decl) then
               Sem_Error
                 (S, Decl,
                  "body stub has no matching specification (RM 10.1.3(3))");
            end if;

         when others =>
            null;
      end case;

      -- RM 10.1.3(10): Save snapshot of declarations visible at the body stub so
      -- the subunit does not see declarations appearing later in the parent body.
      Save_Owner_Syms (S, Decl, Is_All => True);

      -- If a subunit was already registered in Subunit_Map, analyze it now in this scope.
      -- For a cloned body stub inside a generic instantiation, locate the template stub's
      -- subunit (loading it on demand if needed), clone it into this instance, link it,
      -- and analyze the cloned subunit in the current instantiated scope (RM 10.1.3 / 12.3).
      Rec := Get_Node (Decl);
      declare
         Pos : constant Node_Node_Maps.Cursor := S.Subunit_Map.Find (Decl);

         procedure Reset_Cloned_Subunit_Semantics (Root : Node_Id) is
            procedure Clear_Slice (Slice : List_Slice) is
            begin
               for I in 1 .. List_Length (Slice) loop
                  Reset_Cloned_Subunit_Semantics (List_Item (Slice, I));
               end loop;
            end Clear_Slice;

            NR : Node_Rec;
         begin
            if not Node_Valid (Root) then
               return;
            end if;
            NR := Get_Node (Root);
            NR.Sem_Def       := Nil_Node_Id;
            NR.Sem_Type      := Nil_Node_Id;
            NR.Sem_Decl      := Nil_Node_Id;
            NR.Sem_Body      := Nil_Node_Id;
            NR.Sem_Base_Type := Nil_Node_Id;
            NR.Sem_Root_Type := Nil_Node_Id;
            NR.Sem_Extra     := Nil_Node_Id;
            NR.Sem_Tag_Slot  := -1;
            NR.Sem_Acc_Level := 0;
            NR.Sem_Info      := Nil_Sem_Id;
            NR.Is_Frozen     := False;
            if NR.Elem_Kind = A_Definition then
               NR.L5 := Empty_Slice;
            end if;
            Set_Node (Root, NR);

            Reset_Cloned_Subunit_Semantics (NR.C1);
            Reset_Cloned_Subunit_Semantics (NR.C2);
            Reset_Cloned_Subunit_Semantics (NR.C3);
            Reset_Cloned_Subunit_Semantics (NR.C4);
            Reset_Cloned_Subunit_Semantics (NR.C5);
            Reset_Cloned_Subunit_Semantics (NR.C6);
            Clear_Slice (NR.L1);
            Clear_Slice (NR.L2);
            Clear_Slice (NR.L3);
            Clear_Slice (NR.L4);
            Clear_Slice (NR.L5);
            Clear_Slice (NR.Labels);
         end Reset_Cloned_Subunit_Semantics;

         function Subunit_Full_Name_For_Stub (Stub : Node_Id) return String is
            SR    : constant Node_Rec := Get_Node (Stub);
            OU    : constant Unit_Id  := SR.Unit;
            Def_N : constant Node_Id  := First_Def_Name (Stub);
            Chain : Node_Vecs.Vector;
            Cur   : Node_Id := SR.Parent;
            Res   : Unbounded_String;
         begin
            if not Unit_Valid (OU) or else not Node_Valid (Def_N) then
               return "";
            end if;
            declare
               UR : constant Unit_Rec := Get_Unit (OU);
            begin
               Res := UR.Full_Name;
               while Node_Valid (Cur) and then Cur /= UR.Unit_Decl loop
                  if Get_Node (Cur).Elem_Kind = A_Declaration then
                     Chain.Append (Cur);
                  end if;
                  Cur := Get_Node (Cur).Parent;
               end loop;
            end;
            for Idx in reverse Chain.First_Index .. Chain.Last_Index loop
               declare
                  DN : constant Node_Id := First_Def_Name (Chain.Element (Idx));
               begin
                  if Node_Valid (DN) and then Simple_Name (DN) /= Nil_Name_Id then
                     if Length (Res) > 0 then
                        Append (Res, ".");
                     end if;
                     Append (Res, Name_Text (Simple_Name (DN)));
                  end if;
               end;
            end loop;
            if Simple_Name (Def_N) /= Nil_Name_Id then
               if Length (Res) > 0 then
                  Append (Res, ".");
               end if;
               Append (Res, Name_Text (Simple_Name (Def_N)));
            end if;
            return To_String (Res);
         end Subunit_Full_Name_For_Stub;
      begin
         if Node_Node_Maps.Has_Element (Pos) then
            declare
               Sub_Decl : constant Node_Id := Node_Node_Maps.Element (Pos);
            begin
               if Node_Valid (Sub_Decl) then
                  Analyze_Decl (S, Sub_Decl, Is_Private => False);
               end if;
            end;
         elsif Rec.Is_Part_Of_Instance and then Node_Valid (Rec.Sem_Inst_From) then
            declare
               Orig_Stub    : Node_Id := Decl;
               Sub_Template : Node_Id := Nil_Node_Id;
            begin
               for Step in 1 .. 16 loop
                  exit when not Node_Valid (Orig_Stub);
                  declare
                     ORec : constant Node_Rec := Get_Node (Orig_Stub);
                  begin
                     exit when not ORec.Is_Part_Of_Instance
                       or else not Node_Valid (ORec.Sem_Inst_From)
                       or else ORec.Sem_Inst_From = Orig_Stub;
                     Orig_Stub := ORec.Sem_Inst_From;
                     if S.Subunit_Map.Contains (Orig_Stub) then
                        Sub_Template := S.Subunit_Map.Element (Orig_Stub);
                        exit;
                     elsif Node_Valid (Get_Node (Orig_Stub).Sem_Body) then
                        Sub_Template := Get_Node (Orig_Stub).Sem_Body;
                        exit;
                     end if;
                  end;
               end loop;

               if not Node_Valid (Sub_Template)
                 and then Node_Valid (Orig_Stub)
                 and then Orig_Stub /= Decl
               then
                  declare
                     Sub_Full : constant String  := Subunit_Full_Name_For_Stub (Orig_Stub);
                     OU       : constant Unit_Id := Get_Node (Orig_Stub).Unit;
                     OU_Decl  : constant Node_Id :=
                       (if Unit_Valid (OU) then Get_Unit (OU).Unit_Decl else Nil_Node_Id);
                     Sub_U    : Unit_Id := Nil_Unit_Id;
                  begin
                     if Sub_Full'Length > 0 then
                        if not Node_Valid (OU_Decl)
                          or else not S.Loading_Units.Contains (OU_Decl)
                        then
                           Sub_U := Ensure_Library_Unit (S, Sub_Full, Want_Body => True);
                           if S.Subunit_Map.Contains (Orig_Stub) then
                              Sub_Template := S.Subunit_Map.Element (Orig_Stub);
                           elsif Node_Valid (Get_Node (Orig_Stub).Sem_Body) then
                              Sub_Template := Get_Node (Orig_Stub).Sem_Body;
                           elsif Unit_Valid (Sub_U)
                             and then Get_Unit (Sub_U).Kind in A_Subunit
                           then
                              Sub_Template := Get_Unit (Sub_U).Unit_Decl;
                           end if;
                        else
                           Sub_U := Find_Unit (S.Ctx, Sub_Full, Want_Body => True);
                           if Unit_Valid (Sub_U)
                             and then Get_Unit (Sub_U).Kind in A_Subunit
                           then
                              Sub_Template := Get_Unit (Sub_U).Unit_Decl;
                           end if;
                        end if;
                     end if;
                  end;
               end if;

               if Node_Valid (Sub_Template) then
                  declare
                     Node_Map   : Node_Node_Maps.Map;
                     Cloned_Sub : constant Node_Id :=
                       Clone_Subtree
                         (Root      => Sub_Template,
                          Dest_Unit => Rec.Unit,
                          New_Par   => Rec.Parent,
                          Node_Map  => Node_Map,
                          Mark_Inst => True);
                  begin
                     if Node_Valid (Cloned_Sub) then
                        Reset_Cloned_Subunit_Semantics (Cloned_Sub);
                        declare
                           CSR : Node_Rec := Get_Node (Cloned_Sub);
                        begin
                           CSR.Sem_Decl            :=
                             (if Node_Valid (Rec.Sem_Decl) then Rec.Sem_Decl else Decl);
                           CSR.Is_Part_Of_Instance := True;
                           CSR.Sem_Inst_From       := Sub_Template;
                           Set_Node (Cloned_Sub, CSR);
                        end;
                        Rec.Sem_Body := Cloned_Sub;
                        Set_Node (Decl, Rec);
                        S.Subunit_Map.Include (Decl, Cloned_Sub);
                        Analyze_Decl (S, Cloned_Sub, Is_Private => False);
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
   end Analyze_Body_Stub;

   -- =========================================================================
   -- Public Entry Points
   -- =========================================================================

   procedure Analyze_Decl_List
     (S          : in out Sem_Context;
      Items      : List_Slice;
      Is_Private : Boolean := False)
   is
      Prev_Priv : constant Boolean := S.In_Private_Part;
   begin
      if Is_Private then
         S.In_Private_Part := True;
      end if;

      for I in 1 .. List_Length (Items) loop
         declare
            Item : constant Node_Id := List_Item (Items, I);
         begin
            Analyze_Decl (S, Item, Is_Private => Is_Private);

            -- RM 13.14(3): A noninstance proper_body (or body stub) freezes all
            -- entities declared before it in the same declarative_part.
            if Node_Valid (Item)
              and then not S.In_Generic_Decl
              and then not S.In_Generic_Body
              and then not S.Scopes.Is_Empty
              and then S.Scopes.Last_Element.Kind not in SK_Package_Vis | SK_Package_Priv
            then
               declare
                  IR : constant Node_Rec := Get_Node (Item);
                  Is_Proper_Body : constant Boolean :=
                    IR.Elem_Kind = A_Declaration
                    and then not IR.Is_Part_Of_Instance
                    and then IR.Decl_Kind in
                      A_Procedure_Body_Declaration
                      | A_Function_Body_Declaration
                      | A_Package_Body_Declaration
                      | A_Task_Body_Declaration
                      | A_Protected_Body_Declaration
                      | A_Body_Stub
                    and then not (Node_Valid (IR.Sem_Decl)
                                  and then Get_Node (IR.Sem_Decl).Decl_Kind in
                                    A_Generic_Declaration);
               begin
                  if Is_Proper_Body then
                     declare
                        Decls_Copy : constant Name_Nodes_Maps.Map :=
                          S.Scopes.Last_Element.Decls;
                        Pos : Name_Nodes_Maps.Cursor := Decls_Copy.First;
                     begin
                        while Name_Nodes_Maps.Has_Element (Pos) loop
                           for D of Name_Nodes_Maps.Element (Pos) loop
                              declare
                                 DD : constant Node_Id := Decl_Of_Def_Name (D);
                              begin
                                 if Node_Valid (DD) and then DD /= Item then
                                    if Get_Node (DD).Decl_Kind in
                                      An_Ordinary_Type_Declaration
                                      | A_Subtype_Declaration
                                      | A_Private_Type_Declaration
                                      | A_Private_Extension_Declaration
                                      | A_Task_Type_Declaration
                                      | A_Protected_Type_Declaration
                                    then
                                       Freeze_Type (S, DD, Item);
                                    elsif Get_Node (DD).Decl_Kind in
                                      A_Variable_Declaration | A_Constant_Declaration
                                    then
                                       declare
                                          DR : Node_Rec := Get_Node (DD);
                                          FR : Node_Rec := Get_Node (D);
                                       begin
                                          DR.Is_Frozen := True;
                                          Set_Node (DD, DR);
                                          FR.Is_Frozen := True;
                                          Set_Node (D, FR);
                                       end;
                                    end if;
                                 end if;
                              end;
                           end loop;
                           Name_Nodes_Maps.Next (Pos);
                        end loop;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      S.In_Private_Part := Prev_Priv;
   end Analyze_Decl_List;

   procedure Analyze_Decl
     (S          : in out Sem_Context;
      Decl       : Node_Id;
      Is_Private : Boolean := False)
   is
      pragma Unreferenced (Is_Private);
      Rec : Node_Rec;
   begin
      if not Node_Valid (Decl) then
         return;
      end if;

      Rec := Get_Node (Decl);
      case Rec.Elem_Kind is
         when A_Pragma =>
            Analyze_Pragma (S, Decl);
            return;

         when A_Clause =>
            case Rec.Clause_Kind is
               when A_Use_Package_Clause =>
                  for I in 1 .. List_Length (Rec.L1) loop
                     declare
                        Nm    : constant Node_Id := List_Item (Rec.L1, I);
                        Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Nm);
                        Pkg   : Node_Id := Nil_Node_Id;
                     begin
                        for C of Cands loop
                           declare
                              CD : constant Node_Id := Decl_Of_Def_Name (C);
                           begin
                              if Node_Valid (CD) then
                                 if Get_Node (CD).Decl_Kind in
                                      A_Package_Declaration | A_Package_Renaming_Declaration |
                                      A_Package_Instantiation | A_Formal_Package_Declaration |
                                      A_Formal_Package_Declaration_With_Box
                                 then
                                    Pkg := CD;
                                    exit;
                                 elsif Get_Node (CD).Decl_Kind = A_Generic_Package_Declaration then
                                    Pkg := Find_Enclosing_Scope_Owner (S, CD);
                                    if Node_Valid (Pkg) then
                                       exit;
                                    end if;
                                 end if;
                              end if;
                           end;
                        end loop;
                        if Node_Valid (Pkg) then
                           declare
                              NR : Node_Rec := Get_Node (Nm);
                           begin
                              NR.Sem_Decl := Pkg;
                              Set_Node (Nm, NR);
                           end;
                           Add_Use_Package (S, Pkg);
                        else
                           Sem_Error (S, Nm, "use clause name must denote a package (RM 8.4)");
                        end if;
                     end;
                  end loop;

               when A_Use_Type_Clause =>
                  for I in 1 .. List_Length (Rec.L1) loop
                     declare
                        Mark : constant Node_Id := List_Item (Rec.L1, I);
                        TD   : constant Node_Id := Resolve_Subtype_Mark (S, Mark);
                     begin
                        if Node_Valid (TD) then
                           Add_Use_Type (S, TD);
                        end if;
                     end;
                  end loop;

               when A_Representation_Clause =>
                  Analyze_Rep_Clause (S, Decl);

               when others =>
                  null;
            end case;
            return;

         when A_Declaration =>
            null;

         when others =>
            return;
      end case;

      case Rec.Decl_Kind is
         when An_Ordinary_Type_Declaration | An_Incomplete_Type_Declaration |
              A_Private_Type_Declaration | A_Private_Extension_Declaration =>
            Analyze_Type_Decl (S, Decl);

         when A_Subtype_Declaration =>
            Analyze_Subtype_Decl (S, Decl);

         when A_Variable_Declaration | A_Constant_Declaration |
              A_Deferred_Constant_Declaration | An_Integer_Number_Declaration |
              A_Real_Number_Declaration =>
            Analyze_Object_Decl (S, Decl);

         when A_Component_Declaration =>
            -- Private component inside a protected type definition
            declare
               Ignored_Lim : Boolean := False;
            begin
               Analyze_Component_Decl
                 (S, Decl, Allow_Limited => True, Has_Limited_Comp => Ignored_Lim);
            end;

         when An_Exception_Declaration =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  DN : constant Node_Id := List_Item (Rec.L1, I);
                  DR : Node_Rec := Get_Node (DN);
               begin
                  DR.Sem_Decl := Decl;
                  Set_Node (DN, DR);
                  Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
               end;
            end loop;

         when A_Procedure_Declaration | A_Function_Declaration =>
            Analyze_Subp_Decl (S, Decl);

         when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
            Analyze_Subp_Body (S, Decl);

         when A_Package_Declaration =>
            Analyze_Package_Decl (S, Decl);

         when A_Package_Body_Declaration =>
            Analyze_Package_Body (S, Decl);

         when A_Task_Type_Declaration | A_Single_Task_Declaration =>
            Analyze_Task_Decl (S, Decl);

         when A_Task_Body_Declaration =>
            Analyze_Task_Body (S, Decl);

         when A_Protected_Type_Declaration | A_Single_Protected_Declaration =>
            Analyze_Protected_Decl (S, Decl);

         when A_Protected_Body_Declaration =>
            Analyze_Protected_Body (S, Decl);

         when An_Entry_Declaration =>
            Analyze_Entry_Decl (S, Decl);

         when An_Entry_Body_Declaration =>
            Analyze_Entry_Body (S, Decl);

         when A_Renaming_Declaration =>
            Analyze_Renaming_Decl (S, Decl);

         when A_Body_Stub =>
            Analyze_Body_Stub (S, Decl);

         when A_Generic_Declaration =>
            A95_Sem.Generics.Analyze_Generic_Decl (S, Decl);

         when A_Generic_Instantiation =>
            A95_Sem.Generics.Analyze_Generic_Instantiation (S, Decl);

         when others =>
            null;
      end case;
   end Analyze_Decl;

   -- RM 10.1.1(12): Merge an ancestor package's private declarations into its
   -- already-opened ancestor scope on S.Scopes when entering a public child's private part.
   procedure Merge_Ancestor_Priv_Into_Scope
     (S         : in out Sem_Context;
      Scope_Idx : Positive;
      Anc_Decl  : Node_Id)
   is
      OPos : constant Owner_Sym_Maps.Cursor := S.Priv_Syms.Find (Anc_Decl);
      Sc   : Scope_Rec := S.Scopes.Element (Scope_Idx);
   begin
      if Owner_Sym_Maps.Has_Element (OPos) then
         declare
            Priv_Map : constant Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (OPos);
            Cur      : Name_Nodes_Maps.Cursor := Priv_Map.First;
         begin
            while Name_Nodes_Maps.Has_Element (Cur) loop
               declare
                  Key  : constant Name_Id := Name_Nodes_Maps.Key (Cur);
                  Defs : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Cur);
                  SPos : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Key);
               begin
                  if not Name_Nodes_Maps.Has_Element (SPos) then
                     Sc.Decls.Insert (Key, Defs);
                  else
                     declare
                        Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (SPos);
                     begin
                        for D of Defs loop
                           declare
                              D_Decl   : constant Node_Id := Decl_Of_Def_Name (D);
                              Present  : Boolean := False;
                              Replaced : Boolean := False;
                           begin
                              for I in Vec.First_Index .. Vec.Last_Index loop
                                 if Vec.Element (I) = D then
                                    Present := True;
                                    exit;
                                 end if;
                                 declare
                                    P_Decl : constant Node_Id := Decl_Of_Def_Name (Vec.Element (I));
                                 begin
                                    if Node_Valid (P_Decl) and then Node_Valid (D_Decl)
                                      and then ((Get_Node (P_Decl).Decl_Kind in
                                                   An_Incomplete_Type_Declaration |
                                                   A_Private_Type_Declaration |
                                                   A_Private_Extension_Declaration
                                                 and then Get_Node (D_Decl).Decl_Kind in A_Type_Declaration)
                                                or else (Get_Node (P_Decl).Decl_Kind =
                                                           A_Deferred_Constant_Declaration
                                                         and then Get_Node (D_Decl).Decl_Kind =
                                                           A_Constant_Declaration))
                                    then
                                       Vec.Replace_Element (I, D);
                                       Replaced := True;
                                       exit;
                                    end if;
                                 end;
                              end loop;
                              if not Present and then not Replaced then
                                 Vec.Append (D);
                              end if;
                           end;
                        end loop;
                        Sc.Decls.Replace_Element (SPos, Vec);
                     end;
                  end if;
               end;
               Name_Nodes_Maps.Next (Cur);
            end loop;
         end;
      end if;
      Sc.Kind         := SK_Package_Priv;
      Sc.Visible_Only := False;
      S.Scopes.Replace_Element (Scope_Idx, Sc);
   end Merge_Ancestor_Priv_Into_Scope;

   -- RM 7.2(4): Return True if a package specification requires a package body
   function Package_Requires_Body (S : Sem_Context; Pkg_Decl : Node_Id) return Boolean is
      function List_Requires_Body (Items : List_Slice) return Boolean is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               Item : constant Node_Id := List_Item (Items, I);
            begin
               if Node_Valid (Item) then
                  declare
                     IR : constant Node_Rec := Get_Node (Item);
                  begin
                     if IR.Elem_Kind = A_Pragma then
                        if IR.Name /= Nil_Name_Id
                          and then To_Lower (Name_Text (IR.Name)) = "elaborate_body"
                        then
                           return True;
                        end if;
                     elsif IR.Elem_Kind = A_Declaration then
                        case IR.Decl_Kind is
                           when A_Procedure_Declaration | A_Function_Declaration =>
                              if not IR.Is_Abstract
                                and then not IR.Is_Part_Of_Implicit
                                and then not Node_Valid (IR.Sem_Body)
                                and then not (Has_Sem (Item) and then Get_Sem (S, Item).Is_Imported)
                              then
                                 return True;
                              end if;
                           when A_Task_Type_Declaration | A_Single_Task_Declaration |
                                A_Protected_Type_Declaration | A_Single_Protected_Declaration =>
                              if not Node_Valid (IR.Sem_Body) then
                                 return True;
                              end if;
                           when A_Generic_Procedure_Declaration | A_Generic_Function_Declaration =>
                              if not Node_Valid (IR.Sem_Body) then
                                 return True;
                              end if;
                           when A_Package_Declaration | A_Generic_Package_Declaration =>
                              if not Node_Valid (IR.Sem_Body)
                                and then Package_Requires_Body (S, Item)
                              then
                                 return True;
                              end if;
                           when An_Incomplete_Type_Declaration =>
                              -- RM 3.10.1(4): Taft Amendment incomplete type in private part requires body
                              if not Node_Valid (IR.Sem_Body)
                                and then S.Taft_Incomplete.Contains (Item)
                              then
                                 return True;
                              end if;
                           when others =>
                              null;
                        end case;
                     end if;
                  end;
               end if;
            end;
         end loop;
         return False;
      end List_Requires_Body;

      Rec : constant Node_Rec := Get_Node (Pkg_Decl);
   begin
      if not Node_Valid (Pkg_Decl)
        or else Rec.Decl_Kind not in A_Package_Declaration | A_Generic_Package_Declaration
      then
         return False;
      end if;
      return List_Requires_Body (Rec.L2) or else List_Requires_Body (Rec.L3);
   end Package_Requires_Body;

   -- RM 7.3.1(3-5): When an ancestor package's private part becomes visible (at
   -- the beginning of a public child package's private part or a package body),
   -- implicitly declare any inherited primitives of tagged types from Decl_List
   -- whose parent primitive is now visible and not yet declared in this region.
   procedure Reveal_Hidden_Inherited_Primitives
     (S         : in out Sem_Context;
      Decl_List : List_Slice)
   is
   begin
      if S.Scopes.Is_Empty then
         return;
      end if;
      for I in 1 .. List_Length (Decl_List) loop
         declare
            It : constant Node_Id := List_Item (Decl_List, I);
         begin
            if Node_Valid (It)
              and then Get_Node (It).Elem_Kind = A_Declaration
              and then Get_Node (It).Decl_Kind in
                An_Ordinary_Type_Declaration | A_Private_Extension_Declaration
              and then Is_Tagged (It)
              and then Has_Sem (It)
            then
               declare
                  Prims : constant Node_Vecs.Vector := Get_Sem (S, It).Primitives;
               begin
                  for Prim of Prims loop
                     if Node_Valid (Prim) and then Get_Node (Prim).Is_Part_Of_Inherited then
                        declare
                           PDef  : constant Node_Id := First_Def_Name (Prim);
                           ParOp : constant Node_Id :=
                             (if Node_Valid (Get_Node (Prim).Sem_Extra)
                              then Get_Node (Prim).Sem_Extra
                              else Get_Node (Prim).Sem_Decl);
                        begin
                           if Node_Valid (PDef)
                             and then Node_Valid (ParOp)
                             and then Op_Visible_Now (S, ParOp)
                             and then not Already_In_Current_Scope (S, PDef)
                           then
                              Enter_Decl (S, PDef, Allow_Over => True, Check_Homo => False);
                           end if;
                        end;
                     end if;
                  end loop;
               end;
            end if;
         end;
      end loop;
   end Reveal_Hidden_Inherited_Primitives;

   procedure Analyze_Package_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec       : constant Node_Rec := Get_Node (Decl);
      Def       : constant Node_Id  := First_Def_Name (Decl);
      Prev_Priv : constant Boolean  := S.In_Private_Part;
   begin
      -- RM 12.3(13): For an instantiated package spec, the instance name is entered
      -- in the enclosing scope (outside the formal scope) so it does not shadow a
      -- generic formal parameter with the same name as the instance.
      if Node_Valid (Def)
        and then not Already_In_Current_Scope (S, Def)
        and then not (Rec.Is_Part_Of_Instance
                      and then Node_Valid (Rec.Parent)
                      and then Get_Node (Rec.Parent).Decl_Kind = A_Package_Instantiation)
      then
         Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
      end if;

      Push_Scope (S, SK_Package_Vis, Owner => Decl, Bump_Acc => False);

      S.In_Private_Part := False;
      Analyze_Decl_List (S, Rec.L2, Is_Private => False);
      Save_Owner_Syms (S, Decl, Is_Private => False);

      if Rec.Is_Private or else List_Length (Rec.L3) > 0 then
         -- Switch current scope to private part while retaining visible declarations
         declare
            Idx : constant Positive := S.Scopes.Last_Index;
            Sc  : Scope_Rec := S.Scopes (Idx);
         begin
            Sc.Kind         := SK_Package_Priv;
            Sc.Visible_Only := False;
            S.Scopes.Replace_Element (Idx, Sc);
         end;

         -- RM 10.1.1(12): In the private part of a public child package,
         -- private declarations of all ancestor packages become directly visible.
         if Unit_Valid (Rec.Unit) then
            declare
               URec : constant Unit_Rec := Get_Unit (Rec.Unit);
            begin
               if URec.Unit_Decl = Decl
                 and then not URec.Is_Private_Unit
                 and then Unit_Valid (URec.Parent_Unit)
               then
                  declare
                     Anc_U : Unit_Id := URec.Parent_Unit;
                  begin
                     for Step in 1 .. 64 loop
                        exit when not Unit_Valid (Anc_U);
                        declare
                           ARec     : constant Unit_Rec := Get_Unit (Anc_U);
                           Anc_Decl : constant Node_Id  := ARec.Unit_Decl;
                        begin
                           if Node_Valid (Anc_Decl) then
                              for K in S.Scopes.First_Index .. S.Scopes.Last_Index - 1 loop
                                 if S.Scopes.Element (K).Owner_Node = Anc_Decl then
                                    Merge_Ancestor_Priv_Into_Scope (S, K, Anc_Decl);
                                 end if;
                              end loop;
                           end if;
                           exit when ARec.Parent_Unit = Anc_U;
                           Anc_U := ARec.Parent_Unit;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end if;

         S.In_Private_Part := True;
         Reveal_Hidden_Inherited_Primitives (S, Rec.L2);
         Analyze_Decl_List (S, Rec.L3, Is_Private => True);
      end if;

      S.In_Private_Part := Prev_Priv;
      Check_Completions (S, Rec.L2);
      -- RM 3.10.1(4): Incomplete types declared in a package's private part may be
      -- completed in the corresponding package body (Taft Amendment).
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
      Check_Completions (S, Rec.L3);
      -- RM 13.14(3): The end of a library package declaration freezes entities
      -- declared within it (skipping incomplete Taft-amendment types and generics).
      if not S.In_Generic_Decl
        and then Unit_Valid (Rec.Unit)
        and then Get_Unit (Rec.Unit).Unit_Decl = Decl
      then
         declare
            Decls_Copy : constant Name_Nodes_Maps.Map :=
              S.Scopes.Last_Element.Decls;
            Pos        : Name_Nodes_Maps.Cursor := Decls_Copy.First;
         begin
            while Name_Nodes_Maps.Has_Element (Pos) loop
               for D of Name_Nodes_Maps.Element (Pos) loop
                  declare
                     DD : constant Node_Id := Decl_Of_Def_Name (D);
                  begin
                     if Node_Valid (DD) then
                        declare
                           DR : constant Node_Rec := Get_Node (DD);
                        begin
                           if DR.Decl_Kind in
                                An_Ordinary_Type_Declaration
                                | A_Subtype_Declaration
                                | A_Task_Type_Declaration
                                | A_Protected_Type_Declaration
                             or else (DR.Decl_Kind in
                                        A_Private_Type_Declaration
                                        | A_Private_Extension_Declaration
                                      and then Node_Valid (DR.Sem_Body))
                           then
                              Freeze_Type (S, DD, Decl);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
               Name_Nodes_Maps.Next (Pos);
            end loop;
         end;
      end if;
      Save_Owner_Syms (S, Decl, Is_Private => True);
      Save_Owner_Syms (S, Decl, Is_All => True);

      Pop_Scope (S);
   end Analyze_Package_Decl;

   procedure Analyze_Package_Body (S : in out Sem_Context; Decl : Node_Id) is
      Rec             : Node_Rec := Get_Node (Decl);
      Def             : constant Node_Id := First_Def_Name (Decl);
      Spec            : Node_Id := Rec.Sem_Decl;
      Is_Gen_Pkg_Body : Boolean := False;
      Prev_In_Gen_B   : constant Boolean := S.In_Generic_Body;
      Prev_In_Handler : constant Boolean := S.In_Handler;
      Saved_Loops     : Loop_Ctx_Vecs.Vector;
      Saved_Subps     : Subp_Ctx_Vecs.Vector;
   begin
      if not Node_Valid (Spec) and then Node_Valid (Def) then
         declare
            Cands : constant Node_Vecs.Vector :=
              Lookup_Current_Scope (S, Simple_Name (Def));
         begin
            for C of Cands loop
               declare
                  CD : constant Node_Id := Decl_Of_Def_Name (C);
               begin
                  if Node_Valid (CD)
                    and then Get_Node (CD).Decl_Kind in
                      A_Package_Declaration | A_Generic_Package_Declaration
                  then
                     Spec := CD;
                     exit;
                  end if;
               end;
            end loop;
         end;
      end if;

      if Node_Valid (Spec) then
         -- RM 7.2(4): A library package body is allowed only if the specification requires a body
         -- (or pragma Elaborate_Body applies to it). Subunits of local packages are allowed.
         if not Node_Valid (Rec.Parent)
           and then not Node_Valid (Get_Node (Spec).Parent)
           and then (not Unit_Valid (Rec.Unit) or else Get_Unit (Rec.Unit).Kind not in A_Subunit)
           and then not Rec.Is_Part_Of_Instance
           and then Get_Node (Spec).Decl_Kind in
             A_Package_Declaration | A_Generic_Package_Declaration
           and then not Package_Requires_Body (S, Spec)
           and then not (Unit_Valid (Get_Node (Spec).Unit)
                         and then (Get_Unit (Get_Node (Spec).Unit).Has_Elab_Body
                                   or else Get_Unit (Get_Node (Spec).Unit).Is_Body_Req))
         then
            Sem_Error
              (S, Decl,
               "library package body is not allowed when specification does not require a body (RM 7.2(4))");
         end if;
         declare
            SR : Node_Rec := Get_Node (Spec);
         begin
            SR.Sem_Body := Decl;
            Set_Node (Spec, SR);
            if SR.Decl_Kind = A_Generic_Package_Declaration then
               S.Generic_Bodies.Include (Spec, Decl);
               S.In_Generic_Body := True;
               Is_Gen_Pkg_Body   := True;
            else
               S.Pkg_Bodies.Include (Spec, Decl);
            end if;
         end;
         Rec.Sem_Decl := Spec;
         Set_Node (Decl, Rec);
      elsif not Rec.Is_Part_Of_Instance then
         Sem_Error
           (S, Decl,
            "package body has no matching package specification (RM 7.2(4))");
      end if;

      Saved_Loops  := S.Loop_Stack;
      S.Loop_Stack.Clear;
      Saved_Subps  := S.Subp_Stack;
      S.Subp_Stack.Clear;
      S.In_Handler := False;
      Push_Scope (S, SK_Package_Body, Owner => Decl, Bump_Acc => False);

      if Node_Valid (Spec) then
         Open_Owner_Symbols (S, Spec, Include_Priv => True);
         declare
            SR : constant Node_Rec := Get_Node (Spec);
         begin
            if SR.Decl_Kind = A_Generic_Package_Declaration then
               Replay_Use_Clauses (S, SR.L5);
            end if;
            Replay_Use_Clauses (S, SR.L2);
            Replay_Use_Clauses (S, SR.L3);
            Reveal_Hidden_Inherited_Primitives (S, SR.L2);
            Reveal_Hidden_Inherited_Primitives (S, SR.L3);
         end;
      end if;

      Analyze_Decl_List (S, Rec.L2, Is_Private => False);
      Check_Completions (S, Rec.L2);
      -- RM 3.10.1(4): Verify every Taft Amendment incomplete type declared in Spec's
      -- private part has been completed in this package body.
      if Node_Valid (Spec) then
         declare
            Cur : Node_Node_Maps.Cursor := S.Taft_Incomplete.First;
         begin
            while Node_Node_Maps.Has_Element (Cur) loop
               if Node_Node_Maps.Element (Cur) = Spec then
                  declare
                     Inc_D : constant Node_Id := Node_Node_Maps.Key (Cur);
                  begin
                     if not Node_Valid (Get_Node (Inc_D).Sem_Body) then
                        Sem_Error
                          (S, Inc_D,
                           "incomplete type declared in private part has no completing full declaration in package body (RM 3.10.1(4))");
                     end if;
                  end;
               end if;
               Node_Node_Maps.Next (Cur);
            end loop;
         end;
      end if;
      -- Also verify nested packages declared in Spec.L2 / Spec.L3 got bodies (RM 7.2(4))
      if Node_Valid (Spec) then
         declare
            SR : constant Node_Rec := Get_Node (Spec);
            procedure Check_Nested_Pkgs (Items : List_Slice) is
            begin
               for I in 1 .. List_Length (Items) loop
                  declare
                     It : constant Node_Id := List_Item (Items, I);
                  begin
                     if Node_Valid (It)
                       and then Get_Node (It).Elem_Kind = A_Declaration
                     then
                        declare
                           IR : constant Node_Rec := Get_Node (It);
                        begin
                           if ((IR.Decl_Kind = A_Package_Declaration
                                and then not S.Pkg_Bodies.Contains (It))
                               or else (IR.Decl_Kind = A_Generic_Package_Declaration
                                        and then not S.Generic_Bodies.Contains (It)))
                             and then not Node_Valid (IR.Sem_Body)
                             and then Package_Requires_Body (S, It)
                           then
                              Sem_Error (S, It, "package requires a body (RM 7.2(4))");
                           elsif IR.Decl_Kind in
                               A_Procedure_Declaration
                             | A_Function_Declaration
                             | A_Generic_Procedure_Declaration
                             | A_Generic_Function_Declaration
                             and then not IR.Is_Abstract
                             and then not IR.Is_Part_Of_Implicit
                             and then not Get_Sem (S, It).Is_Imported
                             and then not Node_Valid (IR.Sem_Body)
                             and then not S.Subp_Bodies.Contains (It)
                             and then not S.Generic_Bodies.Contains (It)
                           then
                              -- RM 3.11.1(6): Subprogram / generic subprogram declared in package spec requires body
                              Sem_Error
                                (S, It,
                                 "subprogram declaration requires a completing body (RM 3.11.1(6))");
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end Check_Nested_Pkgs;
         begin
            Check_Nested_Pkgs (SR.L2);
            Check_Nested_Pkgs (SR.L3);
         end;
      end if;
      A95_Sem.Stmts.Analyze_Stmt_List (S, Rec.L3);
      A95_Sem.Stmts.Analyze_Handlers (S, Rec.L4);
      Save_Owner_Syms (S, Decl, Is_All => True);

      Pop_Scope (S);
      S.In_Handler      := Prev_In_Handler;
      S.Subp_Stack      := Saved_Subps;
      S.Loop_Stack      := Saved_Loops;
      S.In_Generic_Body := Prev_In_Gen_B;

      if Is_Gen_Pkg_Body then
         A95_Sem.Generics.Complete_Pending_Instantiations (S, Spec, Decl);
      end if;
   end Analyze_Package_Body;

   procedure Analyze_Subp_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec         : Node_Rec := Get_Node (Decl);
      Is_Func     : constant Boolean := (Rec.Decl_Kind = A_Function_Declaration);
      Def         : constant Node_Id := First_Def_Name (Decl);
      Ret_T       : Node_Id := Nil_Node_Id;
      Is_Abs      : Boolean;
   begin
      Analyze_Param_Profile (S, Rec.L2, Is_Function => Is_Func, Enter_In_Scope => False);

      if Is_Func and then Node_Valid (Rec.C1) then
         Ret_T := Resolve_Subtype_Mark (S, Rec.C1);
         if Node_Valid (Ret_T) and then Is_Incomplete (Ret_T) then
            Sem_Error (S, Rec.C1, "function result subtype cannot be an incomplete type");
         end if;
      end if;

      Is_Abs := Rec.Is_Abstract or else Trait_Is_Abstract (Rec.Trait_Kind);

      -- RM 3.9.3(3): A function with an abstract specific result type must be abstract
      if Is_Func and then not Is_Abs and then Node_Valid (Ret_T)
        and then Is_Abstract_Type (Ret_T) and then not Is_Class_Wide (Ret_T)
      then
         Sem_Error
           (S, Rec.C1,
            "non-abstract function cannot return an abstract type (RM 3.9.3(3))");
      end if;

      Rec.Is_Abstract   := Is_Abs;
      Rec.Sem_Type      := Ret_T;
      Rec.Sem_Acc_Level := S.Cur_Acc_Level;
      Set_Node (Decl, Rec);

      Check_Operator_Profile (S, Decl);

      if Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
         -- RM 8.3(26), 12.3(18): Homographs created by generic instantiation of distinct
         -- formal types with the same actual type are legal inside the instance.
         Enter_Decl
           (S, Def,
            Allow_Over => Rec.Is_Part_Of_Instance,
            Check_Homo => not Rec.Is_Part_Of_Instance);
      end if;

      -- Register as primitive operation if declared in a package spec with a tagged type
      if In_Package_Spec_Scope (S) then
         Register_Primitive_Op (S, Decl);
         -- RM 3.9.2(5): A default_expression for a controlling formal parameter
         -- of a dispatching operation must be tag-indeterminate, and a controlling
         -- access parameter shall not have a default_expression.
         declare
            function Same_Reg_Decl (T_Decl, Sub_D : Node_Id) return Boolean is
               TP : constant Node_Id := Get_Node (T_Decl).Parent;
               SP : constant Node_Id := Get_Node (Sub_D).Parent;
            begin
               return (not Node_Valid (TP) and then not Node_Valid (SP))
                 or else (Node_Valid (TP) and then TP = SP);
            end Same_Reg_Decl;

            function Is_Ctrl_Subp_Of (Sub_D : Node_Id; Tag_F : Node_Id) return Boolean is
               SR : constant Node_Rec := Get_Node (Sub_D);
               RT : constant Node_Id := SR.Sem_Type;
            begin
               if Node_Valid (RT) and then not Is_Class_Wide (RT)
                 and then Full_Type_Decl (Base_Type_Decl (RT)) = Tag_F
                 and then Same_Reg_Decl (Base_Type_Decl (RT), Sub_D)
               then
                  return True;
               end if;
               for PI in 1 .. List_Length (SR.L2) loop
                  declare
                     PN : constant Node_Id := List_Item (SR.L2, PI);
                     PT : Node_Id := (if Node_Valid (PN) then Get_Node (PN).Sem_Type else Nil_Node_Id);
                  begin
                     if Node_Valid (PN) and then Get_Node (PN).Trait_Kind = An_Access_Definition_Trait
                       and then Node_Valid (PT) and then Is_Access (PT)
                     then
                        PT := Designated_Type (PT);
                     end if;
                     if Node_Valid (PT) and then not Is_Class_Wide (PT)
                       and then Full_Type_Decl (Base_Type_Decl (PT)) = Tag_F
                       and then Same_Reg_Decl (Base_Type_Decl (PT), Sub_D)
                     then
                        return True;
                     end if;
                  end;
               end loop;
               return False;
            end Is_Ctrl_Subp_Of;

            function Is_Tag_Indeterminate (E : Node_Id; Tag_F : Node_Id; Depth : Natural := 0) return Boolean is
               ER : Node_Rec;
            begin
               if not Node_Valid (E) or else Depth > 32 then
                  return False;
               end if;
               ER := Get_Node (E);
               if ER.Elem_Kind /= An_Expression then
                  return False;
               end if;
               if ER.Expr_Kind = A_Parenthesized_Expression then
                  return Is_Tag_Indeterminate (ER.C1, Tag_F, Depth + 1);
               elsif ER.Expr_Kind = A_Function_Call then
                  declare
                     FD : constant Node_Id := ER.Sem_Decl;
                  begin
                     if not Node_Valid (FD) then
                        return False;
                     end if;
                     -- Must be a function with a controlling result of Tag_F
                     declare
                        FRet : constant Node_Id := Get_Node (FD).Sem_Type;
                     begin
                        if not Node_Valid (FRet) or else Is_Class_Wide (FRet)
                          or else Full_Type_Decl (Base_Type_Decl (FRet)) /= Tag_F
                          or else not Same_Reg_Decl (Base_Type_Decl (FRet), FD)
                        then
                           return False;
                        end if;
                     end;
                     -- Every controlling actual operand must also be tag-indeterminate
                     declare
                        FR    : constant Node_Rec := Get_Node (FD);
                        F_Idx : Natural := 0;
                        Flat_Ctrl : array (1 .. 64) of Boolean := (others => False);
                        Flat_Name : array (1 .. 64) of Name_Id := (others => Nil_Name_Id);
                     begin
                        for PI in 1 .. List_Length (FR.L2) loop
                           declare
                              PN : constant Node_Id := List_Item (FR.L2, PI);
                              PT : Node_Id := (if Node_Valid (PN) then Get_Node (PN).Sem_Type else Nil_Node_Id);
                              Is_C : Boolean := False;
                           begin
                              if Node_Valid (PN) then
                                 if Get_Node (PN).Trait_Kind = An_Access_Definition_Trait
                                   and then Node_Valid (PT) and then Is_Access (PT)
                                 then
                                    PT := Designated_Type (PT);
                                 end if;
                                 Is_C := Node_Valid (PT) and then not Is_Class_Wide (PT)
                                   and then Full_Type_Decl (Base_Type_Decl (PT)) = Tag_F
                                   and then Same_Reg_Decl (Base_Type_Decl (PT), FD);
                                 for PJ in 1 .. List_Length (Get_Node (PN).L1) loop
                                    if F_Idx < 64 then
                                       F_Idx := F_Idx + 1;
                                       Flat_Ctrl (F_Idx) := Is_C;
                                       Flat_Name (F_Idx) := Get_Node (List_Item (Get_Node (PN).L1, PJ)).Name;
                                    end if;
                                 end loop;
                              end if;
                           end;
                        end loop;
                        for AI in 1 .. List_Length (ER.L1) loop
                           declare
                              Assoc : constant Node_Id := List_Item (ER.L1, AI);
                              AR    : constant Node_Rec := Get_Node (Assoc);
                              Pos   : Natural := AI;
                           begin
                              if Node_Valid (AR.C1) then
                                 Pos := 0;
                                 declare
                                    AL : constant String := To_Lower (Name_Text (Get_Node (AR.C1).Name));
                                 begin
                                    for K in 1 .. F_Idx loop
                                       if Flat_Name (K) /= Nil_Name_Id
                                         and then To_Lower (Name_Text (Flat_Name (K))) = AL
                                       then
                                          Pos := K;
                                          exit;
                                       end if;
                                    end loop;
                                 end;
                              end if;
                              if Pos in 1 .. F_Idx and then Flat_Ctrl (Pos) then
                                 if not Is_Tag_Indeterminate (AR.C2, Tag_F, Depth + 1) then
                                    return False;
                                 end if;
                              end if;
                           end;
                        end loop;
                        return True;
                     end;
                  end;
               elsif ER.Expr_Kind = An_Identifier then
                  -- Parameterless function call written as an identifier (e.g. No_Parm)
                  declare
                     FD : constant Node_Id := ER.Sem_Decl;
                  begin
                     if Node_Valid (FD)
                       and then Get_Node (FD).Decl_Kind in
                         A_Function_Declaration | A_Function_Body_Declaration | A_Function_Renaming_Declaration
                       and then Is_Ctrl_Subp_Of (FD, Tag_F)
                     then
                        return True;
                     end if;
                  end;
               end if;
               return False;
            end Is_Tag_Indeterminate;
         begin
            for PI in 1 .. List_Length (Rec.L2) loop
               declare
                  PN : constant Node_Id := List_Item (Rec.L2, PI);
               begin
                  if Node_Valid (PN) and then Node_Valid (Get_Node (PN).C2) then
                     declare
                        PR     : constant Node_Rec := Get_Node (PN);
                        Is_Acc : constant Boolean := (PR.Trait_Kind = An_Access_Definition_Trait);
                        PT     : Node_Id := PR.Sem_Type;
                     begin
                        if Is_Acc and then Node_Valid (PT) and then Is_Access (PT) then
                           PT := Designated_Type (PT);
                        end if;
                        if Node_Valid (PT) and then not Is_Class_Wide (PT) then
                           declare
                              BT : constant Node_Id := Base_Type_Decl (PT);
                              FT : constant Node_Id := Full_Type_Decl (BT);
                           begin
                              if Node_Valid (BT) and then Is_Tagged (BT)
                                and then Get_Node (BT).Decl_Kind /= A_Formal_Type_Declaration
                                and then Same_Reg_Decl (BT, Decl)
                              then
                                 if Is_Acc then
                                    Sem_Error
                                      (S, PR.C2,
                                       "controlling access parameter cannot have a default expression (RM 3.9.2(5))");
                                 elsif not Is_Tag_Indeterminate (PR.C2, FT) then
                                    Sem_Error
                                      (S, PR.C2,
                                       "default expression for controlling formal parameter must be tag-indeterminate (RM 3.9.2(5))");
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;

      -- RM 6.6(6): Explicit "=" returning Boolean implicitly declares "/="
      if Is_Func then
         Synthesize_Implicit_Neq (S, Decl);
      end if;

      -- RM 3.9.3(3): Abstract subprogram is only legal as a primitive of an abstract tagged type
      if Is_Abs and then not Has_Controlling_Abstract_Tagged (Decl) then
         Sem_Error
           (S, Decl,
            "abstract subprogram must be a primitive operation of an abstract tagged type (RM 3.9.3(3))");
      end if;
   end Analyze_Subp_Decl;

   procedure Analyze_Subp_Body (S : in out Sem_Context; Decl : Node_Id) is
      Rec             : Node_Rec := Get_Node (Decl);
      Is_Func         : constant Boolean := (Rec.Decl_Kind = A_Function_Body_Declaration);
      Def             : constant Node_Id := First_Def_Name (Decl);
      Ret_T           : Node_Id := Nil_Node_Id;
      Spec            : Node_Id := Rec.Sem_Decl;
      Is_Gen_Subp_B   : Boolean := False;
      Prot_Owner      : constant Node_Id := Enclosing_Protected_Owner (S);
      Saved_Loops     : Loop_Ctx_Vecs.Vector;
      Prev_Gen_B      : constant Boolean := S.In_Generic_Body;
      Prev_In_Handler : constant Boolean := S.In_Handler;
      Pushed_Early    : Boolean := False;
   begin
      -- If completing a generic subprogram declaration (RM 12.2), locate the generic
      -- spec and open its generic formal parameters BEFORE analyzing the body's
      -- parameter profile and return subtype mark (which may reference formal types!).
      Open_Generic_Subp_Spec_If_Present (S, Decl, Def, Is_Func, Spec, Pushed_Early);
      if Pushed_Early then
         Saved_Loops := S.Loop_Stack;
         S.Loop_Stack.Clear;
      end if;

      Analyze_Param_Profile (S, Rec.L2, Is_Function => Is_Func, Enter_In_Scope => False);

      if Is_Func and then Node_Valid (Rec.C1) then
         Ret_T := Resolve_Subtype_Mark (S, Rec.C1);
         if Node_Valid (Ret_T)
           and then Is_Abstract_Type (Ret_T)
           and then not Is_Class_Wide (Ret_T)
         then
            Sem_Error
              (S, Rec.C1,
               "function body cannot return an abstract type (RM 3.9.3(3))");
         end if;
      end if;

      Rec.Sem_Type      := Ret_T;
      Rec.Sem_Acc_Level := S.Cur_Acc_Level;
      Set_Node (Decl, Rec);

      Check_Operator_Profile (S, Decl);

      -- Match prior specification in current scope (or generic subprogram spec)
      if not Node_Valid (Spec)
        and then Node_Valid (Rec.Sem_Decl)
        and then not Node_Valid (Rec.Parent)
      then
         Spec := Rec.Sem_Decl;
      end if;

      if not Node_Valid (Spec) and then Node_Valid (Def) then
         declare
            Tmpl_Has_Origin : constant Boolean :=
              Rec.Is_Part_Of_Instance and then Node_Valid (Rec.Sem_Inst_From);
            Tmpl_Spec       : constant Node_Id :=
              (if Tmpl_Has_Origin then Get_Node (Rec.Sem_Inst_From).Sem_Decl else Nil_Node_Id);
            Cands     : constant Node_Vecs.Vector :=
              Lookup_Current_Scope (S, Simple_Name (Def));
            Best_Open : Node_Id := Nil_Node_Id;
            Best_Any  : Node_Id := Nil_Node_Id;
         begin
            -- RM 12.3(18): A standalone subprogram body inside a generic body remains
            -- standalone in an instantiation even if its substituted profile becomes a
            -- homograph of a subprogram specification in the instantiated package spec.
            if not (Tmpl_Has_Origin and then not Node_Valid (Tmpl_Spec)) then
               for C of Cands loop
                  declare
                     CD : constant Node_Id := Decl_Of_Def_Name (C);
                  begin
                     if Node_Valid (CD) and then CD /= Decl
                       and then not Get_Node (CD).Is_Part_Of_Implicit
                     then
                        declare
                           CK       : constant Declaration_Kinds := Get_Node (CD).Decl_Kind;
                           Cur_Body : constant Node_Id := Get_Node (CD).Sem_Body;
                           Is_Open  : constant Boolean :=
                             not Node_Valid (Cur_Body)
                             or else Get_Node (Cur_Body).Decl_Kind in A_Body_Stub;
                        begin
                           if (not Is_Func
                               and then CK in A_Procedure_Declaration | A_Generic_Procedure_Declaration)
                             or else (Is_Func
                                      and then CK in A_Function_Declaration |
                                                     A_Generic_Function_Declaration)
                           then
                              if Tmpl_Has_Origin and then Node_Valid (Tmpl_Spec)
                                and then Get_Node (CD).Sem_Inst_From = Tmpl_Spec
                              then
                                 Spec := CD;
                                 exit;
                              elsif Profiles_Conform (S, CD, Decl, Conf_Type) then
                                 if Is_Open and then Profiles_Conform (S, CD, Decl, Conf_Full) then
                                    Spec := CD;
                                    exit;
                                 elsif Is_Open and then not Node_Valid (Best_Open) then
                                    Best_Open := CD;
                                 elsif not Node_Valid (Best_Any) then
                                    Best_Any := CD;
                                 end if;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
               if not Node_Valid (Spec) then
                  Spec := (if Node_Valid (Best_Open) then Best_Open else Best_Any);
               end if;
            end if;
         end;
      end if;

      if Node_Valid (Spec) then
         declare
            SR : Node_Rec := Get_Node (Spec);
         begin
            if SR.Is_Abstract then
               Sem_Error (S, Decl, "cannot provide a body for an abstract subprogram (RM 3.9.3)");
            end if;
            if not Profiles_Conform (S, Spec, Decl, Conf_Full) then
               Sem_Error
                 (S, Decl,
                  "subprogram body does not fully conform to its specification (RM 6.3.1)");
            end if;
            if Node_Valid (SR.Sem_Body)
              and then SR.Sem_Body /= Decl
              and then Get_Node (SR.Sem_Body).Decl_Kind not in A_Body_Stub
            then
               Sem_Error (S, Decl, "duplicate body for subprogram");
            end if;
            SR.Sem_Body := Decl;
            Set_Node (Spec, SR);

            if SR.Decl_Kind in A_Generic_Procedure_Declaration | A_Generic_Function_Declaration then
               S.Generic_Bodies.Include (Spec, Decl);
               S.In_Generic_Body := True;
               Is_Gen_Subp_B     := True;
            else
               S.Subp_Bodies.Include (Spec, Decl);
            end if;
         end;
         Rec.Sem_Decl := Spec;
         Set_Node (Decl, Rec);
      else
         -- Standalone body acts as its own declaration
         -- RM 13.14(16), 3.9.2(12): Cannot override an inherited primitive operation
         -- of a tagged type after that tagged type has been frozen.
         if Node_Valid (Def) and then not Rec.Is_Part_Of_Instance then
            for Prev_Def of Lookup_Current_Scope (S, Simple_Name (Def)) loop
               declare
                  Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
               begin
                  if Node_Valid (Prev_Decl)
                    and then Get_Node (Prev_Decl).Is_Part_Of_Inherited
                    and then Profiles_Conform (S, Prev_Decl, Decl, Conf_Type)
                  then
                     for PI in 1 .. List_Length (Rec.L2) loop
                        declare
                           PN : constant Node_Id := List_Item (Rec.L2, PI);
                           PT : Node_Id := (if Node_Valid (PN) then Get_Node (PN).Sem_Type else Nil_Node_Id);
                        begin
                           if Node_Valid (PN) and then Get_Node (PN).Trait_Kind = An_Access_Definition_Trait
                             and then Node_Valid (PT) and then Is_Access (PT)
                           then
                              PT := Designated_Type (PT);
                           end if;
                           if Node_Valid (PT) and then not Is_Class_Wide (PT) then
                              declare
                                 BT : constant Node_Id := Base_Type_Decl (PT);
                              begin
                                 if Node_Valid (BT) and then Is_Tagged (BT)
                                   and then Get_Node (BT).Parent = Rec.Parent
                                   and then (Get_Node (BT).Is_Frozen
                                             or else Get_Node (Full_Type_Decl (BT)).Is_Frozen)
                                 then
                                    Sem_Error
                                      (S, Decl,
                                       "primitive operation cannot be declared after tagged type is frozen (RM 13.14(16))");
                                    exit;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                     if Is_Func and then Node_Valid (Ret_T) and then not Is_Class_Wide (Ret_T) then
                        declare
                           BT : constant Node_Id := Base_Type_Decl (Ret_T);
                        begin
                           if Node_Valid (BT) and then Is_Tagged (BT)
                             and then Get_Node (BT).Parent = Rec.Parent
                             and then (Get_Node (BT).Is_Frozen
                                       or else Get_Node (Full_Type_Decl (BT)).Is_Frozen)
                           then
                              Sem_Error
                                (S, Decl,
                                 "primitive operation cannot be declared after tagged type is frozen (RM 13.14(16))");
                           end if;
                        end;
                     end if;
                     exit;
                  end if;
               end;
            end loop;
         end if;
         if Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
            -- RM 8.3(26), 12.3(18): Inside a generic instance body, two distinct
            -- local subprograms over different formal types may become homographs
            -- when instantiated with the same actual type. Enter the standalone
            -- body without rejecting it as a homograph so template-bound calls
            -- (Resolve_Call_Stmt / Filter_And_Prefer_Interps) can resolve to it.
            Enter_Decl
              (S, Def,
               Allow_Over => Rec.Is_Part_Of_Instance,
               Check_Homo => not Rec.Is_Part_Of_Instance);
         end if;
         if Is_Func then
            Synthesize_Implicit_Neq (S, Decl);
         end if;
      end if;

      -- RM 8.6(17), 12.3: Within an instantiated generic subprogram body whose
      -- instance name differs from the generic template name, make the template
      -- name denote the instantiated body (current instance) in the enclosing
      -- SK_Generic scope so recursive calls bind to the substituted profile.
      if Rec.Is_Part_Of_Instance
        and then Node_Valid (Def)
        and then Node_Valid (Spec)
        and then Node_Valid (First_Def_Name (Spec))
        and then not Same_Name (Simple_Name (Def), Simple_Name (First_Def_Name (Spec)))
      then
         Enter_Decl (S, Def, Allow_Over => True, Check_Homo => False);
      end if;

      if not Pushed_Early then
         Saved_Loops := S.Loop_Stack;
         S.Loop_Stack.Clear;
         Push_Scope (S, SK_Subprogram, Owner => Decl, Bump_Acc => True);

         -- If completing a generic subprogram, open its generic formal symbols
         if Node_Valid (Spec)
           and then Get_Node (Spec).Decl_Kind in
             A_Generic_Procedure_Declaration | A_Generic_Function_Declaration
         then
            Open_Owner_Symbols (S, Spec, Include_Priv => True);
         end if;
      end if;

      -- Enter formal parameter names into subprogram body scope
      for I in 1 .. List_Length (Rec.L2) loop
         declare
            P : constant Node_Id := List_Item (Rec.L2, I);
         begin
            if Node_Valid (P) then
               for J in 1 .. List_Length (Get_Node (P).L1) loop
                  Enter_Decl
                    (S, List_Item (Get_Node (P).L1, J),
                     Allow_Over => False, Check_Homo => True);
               end loop;
            end if;
         end;
      end loop;

      S.Subp_Stack.Append
        ((Subp_Node      => Decl,
          Is_Function    => Is_Func,
          Ret_Type       => Ret_T,
          Is_Prot_Func   => (Is_Func and then Node_Valid (Prot_Owner)),
          Is_Entry_Body  => False,
          Is_Accept_Body => False,
          Has_Return     => False,
          Parent_Prot    => Prot_Owner,
          Parent_Task    => Nil_Node_Id));

      S.In_Handler := False;

      Analyze_Decl_List (S, Rec.L3, Is_Private => False);
      Check_Completions (S, Rec.L3);
      A95_Sem.Stmts.Analyze_Stmt_List (S, Rec.L4);
      A95_Sem.Stmts.Analyze_Handlers (S, Rec.L5);
      Save_Owner_Syms (S, Decl, Is_All => True);

      -- RM 6.5(5): In Ada 95, a function body shall contain at least one return statement
      if Is_Func and then not S.Subp_Stack.Is_Empty
        and then not S.Subp_Stack.Last_Element.Has_Return
      then
         Sem_Error
           (S, Decl,
            "function body must contain at least one return statement (RM 6.5(5))");
      end if;

      S.Subp_Stack.Delete_Last;
      Pop_Scope (S);
      S.In_Handler      := Prev_In_Handler;
      S.Loop_Stack      := Saved_Loops;
      S.In_Generic_Body := Prev_Gen_B;

      if Is_Gen_Subp_B then
         A95_Sem.Generics.Complete_Pending_Instantiations (S, Spec, Decl);
      end if;
   end Analyze_Subp_Body;

   procedure Analyze_Type_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec             : Node_Rec := Get_Node (Decl);
      Def             : constant Node_Id := First_Def_Name (Decl);
      Prev_Decl       : Node_Id := Nil_Node_Id;
      Need_Predef_Ops : Boolean := False;
   begin
      if Node_Valid (Def) then
         Prev_Decl := Find_Partial_Type_In_Scope (S, Simple_Name (Def));
         if Node_Valid (Prev_Decl) and then Prev_Decl = Decl then
            Prev_Decl := Nil_Node_Id;
         end if;
      end if;

      -- Check illegal duplicate completion or premature completion
      if Node_Valid (Prev_Decl) then
         if Node_Valid (Get_Node (Prev_Decl).Sem_Body) then
            Sem_Error (S, Decl, "duplicate completion of type declaration");
            Prev_Decl := Nil_Node_Id;
         elsif Get_Node (Prev_Decl).Decl_Kind in
           A_Private_Type_Declaration | A_Private_Extension_Declaration
           and then not S.In_Private_Part
         then
            Sem_Error
              (S, Decl,
               "full declaration completing a private type must appear in the private part (RM 7.3)");
         end if;
      elsif Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
         Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
      end if;

      Rec.Sem_Type      := Decl;
      Rec.Sem_Base_Type := Decl;
      Rec.Sem_Root_Type := Decl;
      Rec.Sem_Acc_Level := S.Cur_Acc_Level;
      Set_Node (Decl, Rec);

      if Node_Valid (Def) then
         declare
            DR : Node_Rec := Get_Node (Def);
         begin
            DR.Sem_Type := Decl;
            DR.Sem_Decl := Decl;
            Set_Node (Def, DR);
         end;
      end if;

      -- Dispatch by type declaration kind
      case Rec.Decl_Kind is
         when An_Incomplete_Type_Declaration =>
            Analyze_Discriminants
              (S, Rec.C1,
               Is_Tagged_Type  => False,
               Is_Limited_Type => True,
               Enter_In_Scope  => False);

         when A_Private_Type_Declaration =>
            -- RM 7.3(4): Private type declarations are only allowed in the visible part
            -- of a package or generic package specification.
            declare
               In_Pkg_Vis : Boolean := (Current_Scope_Kind (S) = SK_Package_Vis);
            begin
               if not In_Pkg_Vis
                 and then Current_Scope_Kind (S) = SK_Generic
                 and then not S.In_Private_Part
                 and then not S.Scopes.Is_Empty
                 and then Node_Valid (S.Scopes.Last_Element.Owner_Node)
                 and then Get_Node (S.Scopes.Last_Element.Owner_Node).Decl_Kind =
                   A_Generic_Package_Declaration
               then
                  In_Pkg_Vis := True;
               end if;
               if not In_Pkg_Vis then
                  Sem_Error
                    (S, Decl,
                     "private type declaration is only allowed in the visible part of a package specification (RM 7.3(4))");
               end if;
            end;
            if Node_Valid (Rec.C2) then
               declare
                  VR : constant Node_Rec := Get_Node (Rec.C2);
               begin
                  Rec.Is_Private  := True;
                  Rec.Is_Tagged   :=
                    (VR.Def_Kind = A_Tagged_Private_Type_Definition) or else VR.Is_Tagged;
                  Rec.Is_Limited  := VR.Is_Limited or else Trait_Is_Limited (VR.Trait_Kind)
                    or else Trait_Is_Limited (Rec.Trait_Kind);
                  Rec.Is_Abstract := VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind)
                    or else Trait_Is_Abstract (Rec.Trait_Kind);
                  if Rec.Is_Abstract and then not Rec.Is_Tagged then
                     Sem_Error
                       (S, Decl,
                        "'abstract' private type must also be 'tagged' (RM 3.9.3(2))");
                  end if;
                  Set_Node (Decl, Rec);
               end;
            end if;
            Analyze_Discriminants
              (S, Rec.C1,
               Is_Tagged_Type  => Rec.Is_Tagged,
               Is_Limited_Type => Rec.Is_Limited,
               Enter_In_Scope  => False);
            Need_Predef_Ops := True;

         when A_Private_Extension_Declaration =>
            -- RM 7.3(4): Private extension declarations are only allowed in the visible part
            -- of a package or generic package specification.
            declare
               In_Pkg_Vis : Boolean := (Current_Scope_Kind (S) = SK_Package_Vis);
            begin
               if not In_Pkg_Vis
                 and then Current_Scope_Kind (S) = SK_Generic
                 and then not S.In_Private_Part
                 and then not S.Scopes.Is_Empty
                 and then Node_Valid (S.Scopes.Last_Element.Owner_Node)
                 and then Get_Node (S.Scopes.Last_Element.Owner_Node).Decl_Kind =
                   A_Generic_Package_Declaration
               then
                  In_Pkg_Vis := True;
               end if;
               if not In_Pkg_Vis then
                  Sem_Error
                    (S, Decl,
                     "private extension declaration is only allowed in the visible part of a package specification (RM 7.3(4))");
               end if;
            end;
            if Node_Valid (Rec.C2) then
               declare
                  VR       : Node_Rec := Get_Node (Rec.C2);
                  Parent_T : Node_Id  := Nil_Node_Id;
               begin
                  if Node_Valid (VR.C1) then
                     Parent_T := Resolve_Subtype_Indication (S, VR.C1);
                  end if;
                  if Node_Valid (Parent_T) and then not Is_Tagged (Parent_T) then
                     Sem_Error
                       (S, VR.C1,
                        "ancestor of a private extension must be a tagged type (RM 7.3(8))");
                  end if;
                  Rec.Is_Private    := True;
                  Rec.Is_Tagged     := True;
                  Rec.Is_Abstract   := VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind)
                    or else Trait_Is_Abstract (Rec.Trait_Kind);
                  Rec.Is_Limited    := VR.Is_Limited or else Trait_Is_Limited (VR.Trait_Kind)
                    or else Trait_Is_Limited (Rec.Trait_Kind)
                    or else (Node_Valid (Parent_T) and then Is_Limited (Parent_T));
                  if Node_Valid (Parent_T) then
                     Rec.Sem_Root_Type := Root_Type_Decl (Parent_T);
                  end if;
                  Set_Node (Decl, Rec);

                  VR.Sem_Type      := Parent_T;
                  VR.Sem_Root_Type := Rec.Sem_Root_Type;
                  Set_Node (Rec.C2, VR);

                  Analyze_Discriminants
                    (S, Rec.C1,
                     Is_Tagged_Type  => True,
                     Is_Limited_Type => Rec.Is_Limited,
                     Enter_In_Scope  => False);

                  if Node_Valid (Parent_T) then
                     Inherit_Primitives (S, Decl, Parent_T);
                  end if;
               end;
            end if;
            Need_Predef_Ops := True;

         when An_Ordinary_Type_Declaration =>
            if not Node_Valid (Rec.C2) then
               return;
            end if;
            declare
               View : constant Node_Id := Rec.C2;
               VR   : Node_Rec := Get_Node (View);
            begin
               -- RM 3.7(2-3): Unknown discriminant part '(<>)' is only allowed on
               -- private, incomplete, or generic formal types; discriminant parts are
               -- only permitted on composite non-array types.
               if Node_Valid (Rec.C1)
                 and then Get_Node (Rec.C1).Def_Kind = An_Unknown_Discriminant_Part
               then
                  Sem_Error
                    (S, Rec.C1,
                     "unknown discriminant part '(<>)' is only allowed on private, incomplete, or generic formal types (RM 3.7(3))");
               elsif Node_Valid (Rec.C1)
                 and then VR.Type_Kind not in
                   A_Record_Type_Definition | A_Tagged_Record_Type_Definition |
                   A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
               then
                  Sem_Error
                    (S, Rec.C1,
                     "discriminant part is not allowed for scalar, array, or access type declarations (RM 3.7(2))");
               end if;

               case VR.Type_Kind is
                  when An_Enumeration_Type_Definition =>
                     declare
                        Count : constant Natural := List_Length (VR.L1);
                        Seen  : Name_Nodes_Maps.Map;
                        Info  : Sem_Info_Rec := Get_Sem (S, Decl);
                     begin
                        for I in 1 .. Count loop
                           declare
                              LSpec : constant Node_Id := List_Item (VR.L1, I);
                              LDef  : constant Node_Id := First_Def_Name (LSpec);
                              Pos   : constant Natural := I - 1;
                           begin
                              if Node_Valid (LDef) then
                                 declare
                                    -- RM 3.5.1(4), 2.5(3): Character literals are case-sensitive
                                    -- ('A' /= 'a'), whereas enumeration identifiers are case-insensitive.
                                    LNm  : constant Name_Id :=
                                      (if Get_Node (LDef).Def_Name_Kind =
                                         A_Defining_Character_Literal
                                       then Get_Node (LDef).Name
                                       else Intern_Lower (Name_Text (Get_Node (LDef).Name)));
                                    LDR  : Node_Rec := Get_Node (LDef);
                                    LSR  : Node_Rec := Get_Node (LSpec);
                                    LInf : Sem_Info_Rec;
                                 begin
                                    if Seen.Contains (LNm) then
                                       Sem_Error
                                         (S, LDef,
                                          "duplicate enumeration literal '"
                                          & Name_Text (Get_Node (LDef).Name) & "' (RM 3.5.1)");
                                    else
                                       declare
                                          V : Node_Vecs.Vector;
                                       begin
                                          V.Append (LDef);
                                          Seen.Include (LNm, V);
                                       end;
                                    end if;

                                    LSR.Sem_Type     := Decl;
                                    LSR.Sem_Tag_Slot := Pos;
                                    Set_Node (LSpec, LSR);

                                    LDR.Sem_Type       := Decl;
                                    LDR.Sem_Decl       := LSpec;
                                    LDR.Sem_Tag_Slot   := Pos;
                                    LDR.Is_Static_Expr := True;
                                    Set_Node (LDef, LDR);

                                    LInf.Has_Static_Val := True;
                                    LInf.Static_Val     := Make_SV_Enum (Integer_64 (Pos));
                                    Put_Sem (S, LDef, LInf);

                                    Enter_Decl (S, LDef, Allow_Over => True, Check_Homo => False);
                                 end;
                              end if;
                           end;
                        end loop;

                        if Count > 0 then
                           Info.Has_Static_Lo := True;
                           Info.Has_Static_Hi := True;
                           Info.Static_Lo     := Make_SV_Enum (0);
                           Info.Static_Hi     := Make_SV_Enum (Integer_64 (Count - 1));
                           Put_Sem (S, Decl, Info);
                        end if;
                        Rec.Is_Static_Subtype := True;
                        Set_Node (Decl, Rec);
                        Compute_Static_Bounds (S, Decl);
                        Need_Predef_Ops := True;
                     end;

                  when A_Signed_Integer_Type_Definition =>
                     declare
                        Rng : constant Node_Id :=
                          (if Node_Valid (VR.C1) then VR.C1 else VR.C2);
                        Info : Sem_Info_Rec := Get_Sem (S, Decl);
                     begin
                        if Node_Valid (Rng) then
                           declare
                              RR : constant Node_Rec := Get_Node (Rng);
                           begin
                              -- RM 3.5.4(3): signed_integer_type_definition requires
                              -- `range static_simple_expression .. static_simple_expression`,
                              -- never a range_attribute_reference like `A'Range`.
                              if RR.Constraint_Kind = A_Range_Attribute_Reference
                                or else not Node_Valid (RR.C1)
                                or else not Node_Valid (RR.C2)
                              then
                                 Sem_Error
                                   (S, Rng,
                                    "signed integer type definition requires an explicit 'lo .. hi' range, not a range attribute (RM 3.5.4(3))");
                              else
                                 declare
                                    Lo : constant Big_Int :=
                                      Require_Static_Int (S, RR.C1, "signed integer lower bound");
                                    Hi : constant Big_Int :=
                                      Require_Static_Int (S, RR.C2, "signed integer upper bound");
                                 begin
                                    if not Fits_I64 (Lo) or else not Fits_I64 (Hi) then
                                       Sem_Error
                                         (S, Rng,
                                          "signed integer range exceeds 64-bit bounds (RM 3.5.4)");
                                    end if;
                                    Info.Has_Static_Lo := True;
                                    Info.Has_Static_Hi := True;
                                    Info.Static_Lo     := Make_SV_Int (Lo);
                                    Info.Static_Hi     := Make_SV_Int (Hi);
                                 end;
                              end if;
                           end;
                        end if;
                        Rec.Is_Static_Subtype := True;
                        Set_Node (Decl, Rec);
                        Put_Sem (S, Decl, Info);
                        Compute_Static_Bounds (S, Decl);
                        Need_Predef_Ops := True;
                     end;

                  when A_Modular_Type_Definition =>
                     declare
                        Max_Mod : constant Big_Int := From_I64 (2) ** 64;
                        M_Val   : constant Big_Int :=
                          Require_Static_Int (S, VR.C1, "modular type modulus");
                        Info    : Sem_Info_Rec := Get_Sem (S, Decl);
                     begin
                        if M_Val <= Zero then
                           Sem_Error
                             (S, VR.C1,
                              "modular type modulus must be positive (RM 3.5.4(10))");
                        elsif M_Val > Max_Mod then
                           Sem_Error
                             (S, VR.C1,
                              "modular type modulus exceeds System.Max_Binary_Modulus (2**64)");
                        else
                           Info.Has_Modulus   := True;
                           Info.Modulus       := M_Val;
                           Info.Has_Static_Lo := True;
                           Info.Has_Static_Hi := True;
                           Info.Static_Lo     := Make_SV_Int (Zero);
                           Info.Static_Hi     := Make_SV_Int (M_Val - One);
                           Put_Sem (S, Decl, Info);
                        end if;
                        Rec.Is_Static_Subtype := True;
                        Set_Node (Decl, Rec);
                        Compute_Static_Bounds (S, Decl);
                        Need_Predef_Ops := True;
                     end;

                  when A_Floating_Point_Definition =>
                     declare
                        Digs : constant Big_Int :=
                          Require_Static_Int (S, VR.C1, "floating-point digits");
                        Info : Sem_Info_Rec := Get_Sem (S, Decl);
                     begin
                        if Digs <= Zero or else Digs > From_I64 (18) then
                           Sem_Error
                             (S, VR.C1,
                              "floating-point digits must be in 1 .. 18 (RM 3.5.7)");
                        else
                           Info.Digits_Val := Natural (To_I64 (Digs));
                        end if;

                        if Node_Valid (VR.C2) then
                           declare
                              RR : constant Node_Rec := Get_Node (VR.C2);
                           begin
                              if RR.Constraint_Kind = A_Range_Attribute_Reference
                                or else not Node_Valid (RR.C1)
                                or else not Node_Valid (RR.C2)
                              then
                                 Sem_Error
                                   (S, VR.C2,
                                    "floating-point range specification requires 'lo .. hi' bounds (RM 3.5.7(3))");
                              else
                                 declare
                                    Lo : constant Univ_Real :=
                                      Require_Static_Real (S, RR.C1, "floating-point lower bound");
                                    Hi : constant Univ_Real :=
                                      Require_Static_Real (S, RR.C2, "floating-point upper bound");
                                 begin
                                    Info.Has_Static_Lo := True;
                                    Info.Has_Static_Hi := True;
                                    Info.Static_Lo     := Make_SV_Real (Lo);
                                    Info.Static_Hi     := Make_SV_Real (Hi);
                                 end;
                              end if;
                           end;
                        end if;
                        Rec.Is_Static_Subtype := True;
                        Set_Node (Decl, Rec);
                        Put_Sem (S, Decl, Info);
                        Compute_Static_Bounds (S, Decl);
                        Need_Predef_Ops := True;
                     end;

                  when An_Ordinary_Fixed_Point_Definition =>
                     declare
                        Delta_R : constant Univ_Real :=
                          Require_Static_Real (S, VR.C1, "fixed-point delta");
                        Info    : Sem_Info_Rec := Get_Sem (S, Decl);
                     begin
                        if Delta_R <= Real_Zero then
                           Sem_Error
                             (S, VR.C1,
                              "ordinary fixed-point delta must be positive (RM 3.5.9(6))");
                        else
                           Info.Has_Delta  := True;
                           Info.Delta_Val  := Delta_R;
                           Info.Has_Small  := True;
                           Info.Small_Val  := Default_Binary_Small (Delta_R);
                           Info.Is_Decimal := False;
                        end if;

                        if not Node_Valid (VR.C2) then
                           Sem_Error
                             (S, View,
                              "ordinary fixed-point type requires a range specification (RM 3.5.9)");
                        else
                           declare
                              RR : constant Node_Rec := Get_Node (VR.C2);
                           begin
                              if RR.Constraint_Kind = A_Range_Attribute_Reference
                                or else not Node_Valid (RR.C1)
                                or else not Node_Valid (RR.C2)
                              then
                                 Sem_Error
                                   (S, VR.C2,
                                    "ordinary fixed-point range specification requires 'lo .. hi' bounds (RM 3.5.9(4))");
                              else
                                 declare
                                    Lo : constant Univ_Real :=
                                      Require_Static_Real (S, RR.C1, "fixed-point lower bound");
                                    Hi : constant Univ_Real :=
                                      Require_Static_Real (S, RR.C2, "fixed-point upper bound");
                                 begin
                                    Info.Has_Static_Lo := True;
                                    Info.Has_Static_Hi := True;
                                    Info.Static_Lo     := Make_SV_Real (Lo);
                                    Info.Static_Hi     := Make_SV_Real (Hi);
                                    -- RM 3.5.9(8,13), 13.7(12): Range must fit within
                                    -- System.Max_Mantissa (63) bits at the type's default small.
                                    if Info.Has_Small and then Lo <= Hi then
                                       declare
                                          Limit : constant Univ_Real :=
                                            From_Big_Int (From_I64 (2) ** 63) * Info.Small_Val;
                                       begin
                                          if Lo < (-Limit) or else Hi > Limit then
                                             Sem_Error
                                               (S, VR.C2,
                                                "ordinary fixed-point type requires more than System.Max_Mantissa (63) bits (RM 3.5.9(8))");
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                        Rec.Is_Static_Subtype := True;
                        Set_Node (Decl, Rec);
                        Put_Sem (S, Decl, Info);
                        Compute_Static_Bounds (S, Decl);
                        Need_Predef_Ops := True;
                     end;

                  when A_Decimal_Fixed_Point_Definition =>
                     declare
                        Delta_R    : constant Univ_Real :=
                          Require_Static_Real (S, VR.C1, "decimal fixed-point delta");
                        Digits_Exp : Node_Id := Nil_Node_Id;
                        Range_Node : Node_Id := Nil_Node_Id;
                        Scale      : Integer := 0;
                        Delta_Ok   : Boolean := False;
                        Info       : Sem_Info_Rec := Get_Sem (S, Decl);
                     begin
                        -- Locate digits expression & optional range (C2/C3 per ASIS convention)
                        if Node_Valid (VR.C3)
                          and then Get_Node (VR.C3).Elem_Kind = An_Expression
                        then
                           Digits_Exp := VR.C3;
                           Range_Node := VR.C2;
                        elsif Node_Valid (VR.C2)
                          and then Get_Node (VR.C2).Elem_Kind = An_Expression
                        then
                           Digits_Exp := VR.C2;
                           Range_Node := VR.C3;
                        end if;

                        Check_Decimal_Delta (Delta_R, Scale, Delta_Ok);
                        if not Delta_Ok then
                           Sem_Error
                             (S, VR.C1,
                              "decimal fixed-point delta must be a power of 10 (10**(-scale), RM 3.5.9(7))");
                        else
                           Info.Has_Delta  := True;
                           Info.Delta_Val  := Delta_R;
                           Info.Has_Small  := True;
                           Info.Small_Val  := Delta_R;
                           Info.Is_Decimal := True;
                           Info.Scale_Val  := Scale;
                        end if;

                        if Node_Valid (Digits_Exp) then
                           declare
                              Digs : constant Big_Int :=
                                Require_Static_Int (S, Digits_Exp, "decimal fixed-point digits");
                           begin
                              if Digs <= Zero or else Digs > From_I64 (18) then
                                 Sem_Error
                                   (S, Digits_Exp,
                                    "decimal fixed-point digits must be in 1 .. 18 (RM 3.5.9)");
                              else
                                 Info.Digits_Val := Natural (To_I64 (Digs));
                              end if;
                           end;
                        end if;

                        if Node_Valid (Range_Node)
                          and then Get_Node (Range_Node).Elem_Kind = A_Definition
                        then
                           declare
                              RR : constant Node_Rec := Get_Node (Range_Node);
                              Lo : constant Univ_Real :=
                                Require_Static_Real (S, RR.C1, "decimal lower bound");
                              Hi : constant Univ_Real :=
                                Require_Static_Real (S, RR.C2, "decimal upper bound");
                           begin
                              Info.Has_Static_Lo := True;
                              Info.Has_Static_Hi := True;
                              Info.Static_Lo     := Make_SV_Real (Lo);
                              Info.Static_Hi     := Make_SV_Real (Hi);
                           end;
                        end if;

                        Put_Sem (S, Decl, Info);
                        Rec.Is_Static_Subtype := True;
                        Set_Node (Decl, Rec);
                        Compute_Static_Bounds (S, Decl);
                        Need_Predef_Ops := True;
                     end;

                  when An_Unconstrained_Array_Definition | A_Constrained_Array_Definition =>
                     declare
                        Lim : Boolean;
                     begin
                        Analyze_Array_Def (S, View, Is_Limited_Out => Lim);
                        if Lim then
                           Rec.Is_Limited := True;
                           Set_Node (Decl, Rec);
                        end if;
                        Need_Predef_Ops := True;
                     end;

                  when A_Record_Type_Definition | A_Tagged_Record_Type_Definition =>
                     declare
                        Has_Lim_Comp : Boolean := False;
                     begin
                        Rec.Is_Tagged :=
                          (VR.Type_Kind = A_Tagged_Record_Type_Definition) or else VR.Is_Tagged;
                        Rec.Is_Abstract :=
                          VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind);
                        Rec.Is_Limited :=
                          VR.Is_Limited or else Trait_Is_Limited (VR.Trait_Kind);
                        if Rec.Is_Abstract and then not Rec.Is_Tagged then
                           Sem_Error
                             (S, Decl,
                              "'abstract' record type must be 'tagged' (RM 3.9.3(2))");
                        end if;
                        Set_Node (Decl, Rec);

                        Analyze_Discriminants
                          (S, Rec.C1,
                           Is_Tagged_Type  => Rec.Is_Tagged,
                           Is_Limited_Type => Rec.Is_Limited,
                           Enter_In_Scope  => False);

                        Push_Scope (S, SK_Record, Owner => Decl, Bump_Acc => False);
                        Enter_Discriminants_In_Scope (S, Rec.C1);
                        if Node_Valid (VR.C1)
                          and then Get_Node (VR.C1).Def_Kind = A_Record_Definition
                        then
                           Analyze_Record_Components
                             (S, Get_Node (VR.C1).L1,
                              Allow_Limited    => (Rec.Is_Limited or else not Rec.Is_Tagged),
                              Has_Limited_Comp => Has_Lim_Comp);
                        end if;
                        Save_Owner_Syms (S, Decl, Is_Private => False);
                        Save_Owner_Syms (S, Decl, Is_All => True);
                        Pop_Scope (S);

                        -- RM 7.5(4): An untagged record containing a limited component becomes limited
                        if Has_Lim_Comp and then not Rec.Is_Limited then
                           Rec.Is_Limited := True;
                           Set_Node (Decl, Rec);
                           VR.Is_Limited := True;
                           Set_Node (View, VR);
                        end if;

                        -- RM 3.6(11), 3.8(12): Untapped aliased unconstrained components on
                        -- untagged nonlimited records (checked once Has_Lim_Comp is known).
                        if not Rec.Is_Tagged and then not Rec.Is_Limited
                          and then Node_Valid (VR.C1)
                          and then Get_Node (VR.C1).Def_Kind = A_Record_Definition
                        then
                           Check_Aliased_Unconstrained_Comps (S, Get_Node (VR.C1).L1);
                        end if;

                        Need_Predef_Ops := True;
                     end;

                  when A_Derived_Type_Definition | A_Derived_Record_Extension_Definition =>
                     declare
                        Parent_T        : Node_Id := Nil_Node_Id;
                        Is_Ext          : constant Boolean :=
                          (VR.Type_Kind = A_Derived_Record_Extension_Definition);
                        Has_Lim_Comp    : Boolean := False;
                        Discs_Analyzed  : Boolean := False;
                        Has_Known_Discs : constant Boolean :=
                          Node_Valid (Rec.C1)
                          and then Get_Node (Rec.C1).Def_Kind = A_Known_Discriminant_Part;
                     begin
                        -- RM 3.7(9), 3.4(7): Known discriminants of a derived type are in scope
                        -- within its parent_subtype_indication (e.g. `type T (D : M) is new P (D)`).
                        if Has_Known_Discs then
                           Analyze_Discriminants
                             (S, Rec.C1,
                              Is_Tagged_Type  => Is_Ext,
                              Is_Limited_Type => True,
                              Enter_In_Scope  => False);
                           Discs_Analyzed := True;
                           Push_Scope (S, SK_Record, Owner => Decl, Bump_Acc => False);
                           Enter_Discriminants_In_Scope (S, Rec.C1);
                        end if;

                        if Node_Valid (VR.C1) then
                           Parent_T := Resolve_Subtype_Indication (S, VR.C1);
                        end if;

                        if Has_Known_Discs then
                           Pop_Scope (S);
                        end if;

                        if Node_Valid (Parent_T) then
                           if Is_Class_Wide (Parent_T) then
                              Sem_Error
                                (S, VR.C1,
                                 "cannot derive from a class-wide type (RM 3.4(4))");
                           elsif Is_Incomplete (Parent_T) then
                              Sem_Error
                                (S, VR.C1,
                                 "cannot derive from an incomplete type (RM 3.10.1)");
                           else
                              -- RM 13.14(15): Declaring a derived type does NOT freeze
                              -- its parent subtype; freezing the derived type later freezes
                              -- its parent (handled inside Freeze_Type).
                              -- RM 7.3(5), 13.14(17): An untagged derived type cannot be
                              -- derived from an uncompleted private type (or composite type
                              -- containing one) before the private type's full declaration.
                              if not Is_Ext then
                                 declare
                                    function Has_Uncompleted_Priv
                                      (T : Node_Id; Depth : Natural) return Boolean
                                    is
                                       BT, FT : Node_Id;
                                    begin
                                       if not Node_Valid (T) or else Depth > 24 then
                                          return False;
                                       end if;
                                       BT := Base_Type_Decl (T);
                                       if not Node_Valid (BT) then
                                          return False;
                                       end if;
                                       if Get_Node (BT).Decl_Kind in
                                         A_Private_Type_Declaration | A_Private_Extension_Declaration
                                         and then not Node_Valid (Get_Node (BT).Sem_Body)
                                       then
                                          return True;
                                       end if;
                                       FT := Full_Type_Decl (BT);
                                       if not Node_Valid (FT) then
                                          return False;
                                       end if;
                                       if Get_Node (FT).Decl_Kind in
                                         A_Private_Type_Declaration | A_Private_Extension_Declaration
                                         and then not Node_Valid (Get_Node (FT).Sem_Body)
                                       then
                                          return True;
                                       end if;
                                       if Is_Array (FT) then
                                          return Has_Uncompleted_Priv (Array_Component_Type (FT), Depth + 1);
                                       elsif Is_Record (FT) then
                                          declare
                                             function Slice_Has_Uncompleted
                                               (Items : List_Slice) return Boolean
                                             is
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
                                                               declare
                                                                  CT : Node_Id := IR.Sem_Type;
                                                               begin
                                                                  if not Node_Valid (CT) and then Node_Valid (IR.C1) then
                                                                     CT := Get_Node (IR.C1).Sem_Type;
                                                                  end if;
                                                                  if Has_Uncompleted_Priv (CT, Depth + 1) then
                                                                     return True;
                                                                  end if;
                                                               end;
                                                            elsif IR.Elem_Kind = A_Definition
                                                              and then IR.Def_Kind = A_Variant_Part
                                                            then
                                                               for V in 1 .. List_Length (IR.L1) loop
                                                                  declare
                                                                     Var : constant Node_Id := List_Item (IR.L1, V);
                                                                  begin
                                                                     if Node_Valid (Var)
                                                                       and then Slice_Has_Uncompleted (Get_Node (Var).L2)
                                                                     then
                                                                        return True;
                                                                     end if;
                                                                  end;
                                                               end loop;
                                                            end if;
                                                         end;
                                                      end if;
                                                   end;
                                                end loop;
                                                return False;
                                             end Slice_Has_Uncompleted;

                                             Def_N : constant Node_Id := Get_Node (FT).C2;
                                             Rec_N : Node_Id := Nil_Node_Id;
                                          begin
                                             if Node_Valid (Def_N) then
                                                declare
                                                   DR : constant Node_Rec := Get_Node (Def_N);
                                                begin
                                                   if DR.Type_Kind = A_Record_Type_Definition then
                                                      Rec_N := DR.C1;
                                                   elsif DR.Type_Kind = A_Derived_Record_Extension_Definition then
                                                      if Node_Valid (DR.Sem_Type)
                                                        and then Has_Uncompleted_Priv (DR.Sem_Type, Depth + 1)
                                                      then
                                                         return True;
                                                      end if;
                                                      Rec_N := DR.C2;
                                                   elsif DR.Type_Kind = A_Derived_Type_Definition then
                                                      if Node_Valid (DR.Sem_Type)
                                                        and then Has_Uncompleted_Priv (DR.Sem_Type, Depth + 1)
                                                      then
                                                         return True;
                                                      end if;
                                                   end if;
                                                end;
                                             end if;
                                             if Node_Valid (Rec_N)
                                               and then Get_Node (Rec_N).Def_Kind = A_Record_Definition
                                               and then Slice_Has_Uncompleted (Get_Node (Rec_N).L1)
                                             then
                                                return True;
                                             end if;
                                          end;
                                       end if;
                                       return False;
                                    end Has_Uncompleted_Priv;
                                 begin
                                    if Has_Uncompleted_Priv (Parent_T, 0) then
                                       Sem_Error
                                         (S, VR.C1,
                                          "cannot derive untagged type from uncompleted private type (RM 7.3(5), 13.14(17))");
                                    end if;
                                 end;
                              end if;
                              if (Is_Ext or else Is_Tagged (Parent_T))
                                and then S.Cur_Acc_Level > Get_Node (Base_Type_Decl (Parent_T)).Sem_Acc_Level
                              then
                                 Sem_Error
                                   (S, Decl,
                                    "type extension cannot be declared at a deeper accessibility level than its parent type (RM 3.9.1(3))");
                              end if;
                           end if;
                           Rec.Sem_Root_Type := Root_Type_Decl (Parent_T);
                           VR.Sem_Type       := Parent_T;
                           VR.Sem_Root_Type  := Rec.Sem_Root_Type;
                           Set_Node (View, VR);

                           -- RM 3.7(14-16): Derived type with known_discriminant_part
                           if Has_Known_Discs
                             and then not Is_Scalar (Parent_T)
                             and then not Is_Array (Parent_T)
                             and then not Is_Access (Parent_T)
                           then
                              declare
                                 Constr : constant Node_Id :=
                                   (if Node_Valid (VR.C1)
                                      and then Get_Node (VR.C1).Def_Kind = A_Subtype_Indication
                                    then Get_Node (VR.C1).C2
                                    else Nil_Node_Id);
                                 New_Disc_Defs  : Node_Vecs.Vector;
                                 New_Disc_Types : Node_Vecs.Vector;
                                 Par_Disc_Defs  : Node_Vecs.Vector;
                                 Par_Disc_Types : Node_Vecs.Vector;

                                 function Scalar_Statically_Compatible
                                   (Sub1, Sub2 : Node_Id) return Boolean
                                 is
                                    S1_Static, S2_Static : Boolean;
                                 begin
                                    if not Node_Valid (Sub1) or else not Node_Valid (Sub2) then
                                       return True;
                                    end if;
                                    if Subtypes_Statically_Match (S, Sub1, Sub2) then
                                       return True;
                                    end if;
                                    if not Is_Scalar (Sub1) or else not Is_Scalar (Sub2) then
                                       return True;
                                    end if;
                                    if not Has_Sem (Sub1) or else not Get_Sem (S, Sub1).Has_Static_Lo then
                                       Compute_Static_Bounds (S, Sub1);
                                    end if;
                                    if not Has_Sem (Sub2) or else not Get_Sem (S, Sub2).Has_Static_Lo then
                                       Compute_Static_Bounds (S, Sub2);
                                    end if;
                                    S1_Static := Get_Node (Sub1).Is_Static_Subtype;
                                    S2_Static := Get_Node (Sub2).Is_Static_Subtype;
                                    if not S1_Static or else not S2_Static then
                                       return False;
                                    end if;
                                    declare
                                       I1 : constant Sem_Info_Rec := Get_Sem (S, Sub1);
                                       I2 : constant Sem_Info_Rec := Get_Sem (S, Sub2);
                                    begin
                                       if not (I1.Has_Static_Lo and then I1.Has_Static_Hi
                                               and then I2.Has_Static_Lo and then I2.Has_Static_Hi)
                                       then
                                          return False;
                                       end if;
                                       if I1.Static_Lo.Kind = SV_Int
                                         and then I2.Static_Lo.Kind = SV_Int
                                       then
                                          if I1.Static_Lo.Int_Val > I1.Static_Hi.Int_Val then
                                             return True; -- null range
                                          end if;
                                          return I1.Static_Lo.Int_Val >= I2.Static_Lo.Int_Val
                                            and then I1.Static_Hi.Int_Val <= I2.Static_Hi.Int_Val;
                                       elsif I1.Static_Lo.Kind = SV_Enum
                                         and then I2.Static_Lo.Kind = SV_Enum
                                       then
                                          if I1.Static_Lo.Enum_Pos > I1.Static_Hi.Enum_Pos then
                                             return True; -- null range
                                          end if;
                                          return I1.Static_Lo.Enum_Pos >= I2.Static_Lo.Enum_Pos
                                            and then I1.Static_Hi.Enum_Pos <= I2.Static_Hi.Enum_Pos;
                                       end if;
                                       return True;
                                    end;
                                 end Scalar_Statically_Compatible;

                                 -- Collect parent type's known discriminants
                                 procedure Collect_Par_Discs (T_N : Node_Id) is
                                    Cur : Node_Id := Full_Type_Decl (T_N);
                                 begin
                                    for Step in 1 .. 16 loop
                                       exit when not Node_Valid (Cur);
                                       declare
                                          CR : constant Node_Rec := Get_Node (Cur);
                                       begin
                                          if Node_Valid (CR.C1)
                                            and then Get_Node (CR.C1).Def_Kind = A_Known_Discriminant_Part
                                          then
                                             declare
                                                DL : constant List_Slice := Get_Node (CR.C1).L1;
                                             begin
                                                for I in 1 .. List_Length (DL) loop
                                                   declare
                                                      DS : constant Node_Id := List_Item (DL, I);
                                                      DT : constant Node_Id := Get_Node (DS).Sem_Type;
                                                   begin
                                                      for J in 1 .. List_Length (Get_Node (DS).L1) loop
                                                         Par_Disc_Defs.Append (List_Item (Get_Node (DS).L1, J));
                                                         Par_Disc_Types.Append (DT);
                                                      end loop;
                                                   end;
                                                end loop;
                                             end;
                                             return;
                                          end if;
                                          if CR.Decl_Kind = An_Ordinary_Type_Declaration
                                            and then Node_Valid (CR.C2)
                                            and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
                                            and then Get_Node (CR.C2).Type_Kind in
                                              A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                                            and then Node_Valid (Get_Node (CR.C2).Sem_Type)
                                          then
                                             Cur := Full_Type_Decl (Get_Node (CR.C2).Sem_Type);
                                          else
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end Collect_Par_Discs;
                              begin
                                 -- Collect new type's known discriminants
                                 declare
                                    DL : constant List_Slice := Get_Node (Rec.C1).L1;
                                 begin
                                    for I in 1 .. List_Length (DL) loop
                                       declare
                                          DS : constant Node_Id := List_Item (DL, I);
                                          DT : constant Node_Id := Get_Node (DS).Sem_Type;
                                       begin
                                          for J in 1 .. List_Length (Get_Node (DS).L1) loop
                                             New_Disc_Defs.Append (List_Item (Get_Node (DS).L1, J));
                                             New_Disc_Types.Append (DT);
                                          end loop;
                                       end;
                                    end loop;
                                 end;
                                 Collect_Par_Discs (Parent_T);

                                 -- RM 3.7(15): If parent subtype is unconstrained, must supply constraint
                                 if not Node_Valid (Constr) and then Is_Unconstrained (Parent_T) then
                                    Sem_Error
                                      (S, Decl,
                                       "parent subtype must be constrained for derived type with known discriminant part (RM 3.7(15))");
                                 end if;

                                 -- Check constraint usage & static compatibility (RM 3.7(14, 16))
                                 declare
                                    Num_ND : constant Natural := Natural (New_Disc_Defs.Length);
                                    Used   : array (1 .. Num_ND) of Boolean := (others => False);
                                    Pos_I  : Natural := 0;
                                 begin
                                    if Node_Valid (Constr)
                                      and then Get_Node (Constr).Constraint_Kind = A_Discriminant_Constraint
                                    then
                                       declare
                                          AL : constant List_Slice := Get_Node (Constr).L1;
                                       begin
                                          for I in 1 .. List_Length (AL) loop
                                             declare
                                                A_N  : constant Node_Id := List_Item (AL, I);
                                                AR   : constant Node_Rec := Get_Node (A_N);
                                                Val  : constant Node_Id := AR.C2;
                                                New_Idx : Natural := 0;
                                             begin
                                                if Node_Valid (Val)
                                                  and then Get_Node (Val).Elem_Kind = An_Expression
                                                  and then Get_Node (Val).Expr_Kind = An_Identifier
                                                  and then Node_Valid (Get_Node (Val).Sem_Def)
                                                then
                                                   for K in 1 .. Num_ND loop
                                                      if New_Disc_Defs.Element (K) = Get_Node (Val).Sem_Def then
                                                         New_Idx := K;
                                                         Used (K) := True;
                                                         exit;
                                                      end if;
                                                   end loop;
                                                end if;

                                                if List_Length (AR.L1) = 0 then
                                                   Pos_I := Pos_I + 1;
                                                   if New_Idx > 0
                                                     and then Pos_I <= Natural (Par_Disc_Types.Length)
                                                   then
                                                      if not Scalar_Statically_Compatible
                                                        (New_Disc_Types.Element (New_Idx),
                                                         Par_Disc_Types.Element (Pos_I))
                                                      then
                                                         Sem_Error
                                                           (S, Val,
                                                            "discriminant subtype is not statically compatible with parent discriminant subtype (RM 3.7(14))");
                                                      end if;
                                                   end if;
                                                elsif New_Idx > 0 then
                                                   for J in 1 .. List_Length (AR.L1) loop
                                                      declare
                                                         Sel_L : constant Name_Id :=
                                                           Intern_Lower (Name_Text (Simple_Name (List_Item (AR.L1, J))));
                                                      begin
                                                         for P in 1 .. Natural (Par_Disc_Defs.Length) loop
                                                            if Intern_Lower (Name_Text (Simple_Name (Par_Disc_Defs.Element (P)))) = Sel_L then
                                                               if not Scalar_Statically_Compatible
                                                                 (New_Disc_Types.Element (New_Idx),
                                                                  Par_Disc_Types.Element (P))
                                                               then
                                                                  Sem_Error
                                                                    (S, Val,
                                                                     "discriminant subtype is not statically compatible with parent discriminant subtype (RM 3.7(14))");
                                                               end if;
                                                               exit;
                                                            end if;
                                                         end loop;
                                                      end;
                                                   end loop;
                                                end if;
                                             end;
                                          end loop;
                                       end;
                                    end if;

                                    if not Is_Ext and then not Is_Tagged (Parent_T) then
                                       for K in 1 .. Num_ND loop
                                          if not Used (K) then
                                             Sem_Error
                                               (S, New_Disc_Defs.Element (K),
                                                "discriminant of untagged derived type must be used to constrain a parent discriminant (RM 3.7(16))");
                                          end if;
                                       end loop;
                                    end if;
                                 end;
                              end;
                           end if;
                        end if;

                        if Is_Ext then
                           if Node_Valid (Parent_T) and then not Is_Tagged (Parent_T) then
                              Sem_Error
                                (S, VR.C1,
                                 "record extension requires a tagged parent type (RM 3.4(5))");
                           end if;
                           -- RM 3.9.1(3): Type extension in a generic body cannot extend
                           -- a parent type declared outside that generic body.
                           if S.In_Generic_Body and then Node_Valid (Parent_T) then
                              declare
                                 Par_B      : constant Node_Id := Base_Type_Decl (Parent_T);
                                 Par_Owner  : constant Node_Id :=
                                   (if Node_Valid (Par_B) then Get_Node (Par_B).Parent
                                    else Nil_Node_Id);
                                 Inside_Gen : Boolean := False;
                              begin
                                 for SI in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                                    declare
                                       Sc : constant Scope_Rec := S.Scopes.Element (SI);
                                    begin
                                       if Node_Valid (Sc.Owner_Node)
                                         and then Sc.Owner_Node = Par_Owner
                                       then
                                          Inside_Gen := True;
                                          exit;
                                       end if;
                                       -- Stop at the enclosing generic body boundary
                                       if Node_Valid (Sc.Owner_Node)
                                         and then Get_Node (Sc.Owner_Node).Elem_Kind = A_Declaration
                                         and then Node_Valid (Get_Node (Sc.Owner_Node).Sem_Decl)
                                         and then Get_Node (Get_Node (Sc.Owner_Node).Sem_Decl).Decl_Kind in
                                           A_Generic_Declaration
                                       then
                                          exit;
                                       end if;
                                    end;
                                 end loop;
                                 if not Inside_Gen then
                                    Sem_Error
                                      (S, Decl,
                                       "type extension in a generic body cannot extend a parent type declared outside that body (RM 3.9.1(3))");
                                 end if;
                              end;
                           end if;
                           Rec.Is_Tagged   := True;
                           Rec.Is_Abstract :=
                             VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind);
                           Rec.Is_Limited  :=
                             VR.Is_Limited or else Trait_Is_Limited (VR.Trait_Kind)
                             or else (Node_Valid (Parent_T) and then Is_Limited_In_View (S, Parent_T));
                           Set_Node (Decl, Rec);

                           if not Discs_Analyzed then
                              Analyze_Discriminants
                                (S, Rec.C1,
                                 Is_Tagged_Type  => True,
                                 Is_Limited_Type => Rec.Is_Limited,
                                 Enter_In_Scope  => False);
                           elsif not Rec.Is_Limited and then Has_Known_Discs then
                              for DI in 1 .. List_Length (Get_Node (Rec.C1).L1) loop
                                 declare
                                    DS : constant Node_Id := List_Item (Get_Node (Rec.C1).L1, DI);
                                 begin
                                    if Node_Valid (DS)
                                      and then Get_Node (DS).Trait_Kind = An_Access_Definition_Trait
                                    then
                                       Sem_Error
                                         (S, DS,
                                          "access discriminant is only allowed for a limited type (RM 3.7(9))");
                                    end if;
                                 end;
                              end loop;
                           end if;

                           Push_Scope (S, SK_Record, Owner => Decl, Bump_Acc => False);
                           if Node_Valid (Parent_T) then
                              -- RM 7.3(10): Only inherit components of Parent_T that are visible
                              -- here (do NOT expose non-visible private extension components of
                              -- another package, allowing the extension to declare components
                              -- with the same name).
                              -- RM 3.4(10), 3.7(18): If this record extension declares a new
                              -- known discriminant part, parent discriminants are constrained
                              -- and replaced rather than inherited.
                              declare
                                 Has_New_Discs : constant Boolean :=
                                   Node_Valid (Rec.C1)
                                   and then Get_Node (Rec.C1).Def_Kind = A_Known_Discriminant_Part;
                                 Vis_Par : Node_Id := Parent_T;
                              begin
                                 -- Walk up if Parent_T is a private view whose private part is NOT visible here
                                 if Is_Private_View (Parent_T) then
                                    declare
                                       PT_Pkg : constant Node_Id := Get_Node (Parent_T).Parent;
                                    begin
                                       if Can_See_Private_Part (S, PT_Pkg) then
                                          Vis_Par := Full_Type_Decl (Parent_T);
                                       else
                                          Vis_Par := Parent_T;
                                       end if;
                                    end;
                                 else
                                    Vis_Par := Full_Type_Decl (Parent_T);
                                 end if;
                                 if Node_Valid (Vis_Par) then
                                    Open_Owner_Symbols (S, Vis_Par, Include_Priv => False);
                                    if Has_New_Discs then
                                       -- Remove inherited discriminants replaced by new discriminant part
                                       declare
                                          Cur_Sc : Scope_Rec := S.Scopes.Last_Element;
                                          New_Map : Name_Nodes_Maps.Map;
                                          Pos     : Name_Nodes_Maps.Cursor := Cur_Sc.Decls.First;
                                       begin
                                          while Name_Nodes_Maps.Has_Element (Pos) loop
                                             declare
                                                K   : constant Name_Id := Name_Nodes_Maps.Key (Pos);
                                                Vec : constant Node_Vecs.Vector :=
                                                  Name_Nodes_Maps.Element (Pos);
                                                Filtered_V : Node_Vecs.Vector;
                                             begin
                                                for D of Vec loop
                                                   if Get_Node (Decl_Of_Def_Name (D)).Decl_Kind /=
                                                     A_Discriminant_Specification
                                                   then
                                                      Filtered_V.Append (D);
                                                   end if;
                                                end loop;
                                                if not Filtered_V.Is_Empty then
                                                   New_Map.Insert (K, Filtered_V);
                                                end if;
                                             end;
                                             Name_Nodes_Maps.Next (Pos);
                                          end loop;
                                          Cur_Sc.Decls := New_Map;
                                          S.Scopes.Replace_Element (S.Scopes.Last_Index, Cur_Sc);
                                       end;
                                    end if;
                                 end if;
                              end;
                           end if;
                           Enter_Discriminants_In_Scope (S, Rec.C1);
                           if Node_Valid (VR.C2)
                             and then Get_Node (VR.C2).Def_Kind = A_Record_Definition
                           then
                              Analyze_Record_Components
                                (S, Get_Node (VR.C2).L1,
                                 Allow_Limited    => Rec.Is_Limited,
                                 Has_Limited_Comp => Has_Lim_Comp);
                           end if;
                           Save_Owner_Syms (S, Decl, Is_Private => False);
                           Save_Owner_Syms (S, Decl, Is_All => True);
                           Pop_Scope (S);
                        else
                           -- Untouched (non-extension) derived type
                           if VR.Is_Abstract or else Trait_Is_Abstract (VR.Trait_Kind) then
                              Sem_Error
                                (S, Decl,
                                 "'abstract' derived type must be a tagged record extension (RM 3.9.3(2))");
                           end if;
                           if Node_Valid (Parent_T) and then Is_Tagged (Parent_T)
                             and then not S.In_Inst_Body
                           then
                              Sem_Error
                                (S, Decl,
                                 "derivation from a tagged type requires a record extension (RM 3.4(5))");
                           end if;
                           if Node_Valid (Rec.C1) and then Node_Valid (Parent_T)
                             and then (Is_Scalar (Parent_T)
                                       or else Is_Array (Parent_T)
                                       or else Is_Access (Parent_T))
                           then
                              Sem_Error
                                (S, Rec.C1,
                                 "discriminant part is not allowed on derived scalar, array, or access type (RM 3.7(2))");
                           end if;
                           if Node_Valid (Parent_T) then
                              Rec.Is_Limited := Is_Limited_In_View (S, Parent_T);
                              -- Copy numeric / range metadata from parent, clearing per-type rep
                              -- clause containers so derived types can override rep clauses (RM 13.6)
                              -- while inheriting parent rep via Find_Comp_Clause / Has_Enum_Rep_Val.
                              if Has_Sem (Parent_T) then
                                 declare
                                    DInf : Sem_Info_Rec := Get_Sem (S, Parent_T);
                                 begin
                                    DInf.Has_Comp_Clause := False;
                                    DInf.Comp_Clauses.Clear;
                                    DInf.Has_Enum_Rep := False;
                                    DInf.Enum_Rep_Vals.Clear;
                                    DInf.Primitives.Clear;
                                    Put_Sem (S, Decl, DInf);
                                 end;
                              end if;
                              -- Copy record/task/protected component symbols for non-tagged derivation
                              Copy_Owner_Syms
                                (S, Full_Type_Decl (Parent_T), Decl, Copy_Priv => True);
                           end if;
                           Set_Node (Decl, Rec);
                           if not Discs_Analyzed then
                              Analyze_Discriminants
                                (S, Rec.C1,
                                 Is_Tagged_Type  => False,
                                 Is_Limited_Type => Rec.Is_Limited,
                                 Enter_In_Scope  => False);
                           elsif not Rec.Is_Limited and then Has_Known_Discs then
                              for DI in 1 .. List_Length (Get_Node (Rec.C1).L1) loop
                                 declare
                                    DS : constant Node_Id := List_Item (Get_Node (Rec.C1).L1, DI);
                                 begin
                                    if Node_Valid (DS)
                                      and then Get_Node (DS).Trait_Kind = An_Access_Definition_Trait
                                    then
                                       Sem_Error
                                         (S, DS,
                                          "access discriminant is only allowed for a limited type (RM 3.7(9))");
                                    end if;
                                 end;
                              end loop;
                           end if;
                           Compute_Static_Bounds (S, Decl);
                        end if;

                        if Node_Valid (Parent_T) then
                           -- If completing a private extension, pre-link partial <-> full view
                           -- before Inherit_Primitives so it merges visible-part overrides cleanly.
                           if Node_Valid (Prev_Decl)
                             and then Get_Node (Prev_Decl).Decl_Kind =
                               A_Private_Extension_Declaration
                           then
                              declare
                                 PR_Link : Node_Rec := Get_Node (Prev_Decl);
                              begin
                                 PR_Link.Sem_Body := Decl;
                                 Set_Node (Prev_Decl, PR_Link);
                                 Rec := Get_Node (Decl);
                                 Rec.Sem_Decl := Prev_Decl;
                                 Set_Node (Decl, Rec);
                              end;
                           end if;

                           Inherit_Primitives (S, Decl, Parent_T);
                           -- Propagate Controlled / Limited_Controlled marker
                           if Is_Controlled_Type (S, Parent_T) then
                              declare
                                 PInf : constant Sem_Info_Rec := Get_Sem (S, Full_Type_Decl (Parent_T));
                                 DInf : Sem_Info_Rec := Get_Sem (S, Decl);
                              begin
                                 DInf.Is_Controlled := PInf.Is_Controlled
                                   or else (Full_Type_Decl (Parent_T) = S.Std.Ada_Controlled);
                                 DInf.Is_Lim_Ctrl   := PInf.Is_Lim_Ctrl
                                   or else (Full_Type_Decl (Parent_T) = S.Std.Ada_Lim_Ctrl);
                                 Put_Sem (S, Decl, DInf);
                              end;
                           end if;
                        end if;

                        Need_Predef_Ops := True;
                     end;

                  when An_Access_Type_Definition =>
                     case VR.Access_Type_Kind is
                        when A_Pool_Specific_Access_To_Variable |
                             An_Access_To_Variable |
                             An_Access_To_Constant =>
                           if Node_Valid (VR.C1) then
                              declare
                                 Desig_T : constant Node_Id :=
                                   Resolve_Subtype_Indication (S, VR.C1);
                              begin
                                 VR.Sem_Type := Desig_T;
                                 Set_Node (View, VR);
                              end;
                           end if;
                           Rec.Is_All      := (VR.Access_Type_Kind = An_Access_To_Variable);
                           Rec.Is_Constant := (VR.Access_Type_Kind = An_Access_To_Constant);
                           Set_Node (Decl, Rec);

                        when An_Access_To_Procedure | An_Access_To_Protected_Procedure |
                             An_Access_To_Function | An_Access_To_Protected_Function =>
                           declare
                              Is_F : constant Boolean :=
                                VR.Access_Type_Kind in
                                  An_Access_To_Function | An_Access_To_Protected_Function;
                           begin
                              Analyze_Param_Profile
                                (S, VR.L1, Is_Function => Is_F, Enter_In_Scope => False);
                              if Is_F and then Node_Valid (VR.C3) then
                                 VR.Sem_Type := Resolve_Subtype_Mark (S, VR.C3);
                                 Set_Node (View, VR);
                              end if;
                           end;

                        when Not_An_Access_Type_Definition =>
                           null;
                     end case;
                     Need_Predef_Ops := True;

                  when A_Root_Type_Definition | Not_A_Type_Definition =>
                     null;
               end case;
            end;

         when others =>
            null;
      end case;

      -- If completing a prior incomplete/private declaration, validate & link now!
      if Node_Valid (Prev_Decl) then
         Check_And_Link_Type_Completion (S, Prev_Decl, Decl);
      end if;

      -- Create predefined ops & check circular type definitions AFTER linking completion
      -- so private-view cycles (RM 3.2.1) and partial-view "=" deduplication see the full link.
      if Need_Predef_Ops then
         Create_Predefined_Ops (S, Decl);
      end if;
   end Analyze_Type_Decl;

   procedure Analyze_Subtype_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec    : Node_Rec := Get_Node (Decl);
      Def    : constant Node_Id := First_Def_Name (Decl);
      Base_T : Node_Id := Nil_Node_Id;
   begin
      if Node_Valid (Rec.C2) then
         Base_T := Resolve_Subtype_Indication (S, Rec.C2);
      end if;

      -- RM 3.10.1(8): Cannot declare a subtype of an incomplete type
      if Node_Valid (Base_T) and then Is_Incomplete (Base_T) then
         Sem_Error
           (S, Rec.C2,
            "cannot declare a subtype of an incomplete type (RM 3.10.1(8))");
      end if;

      if Node_Valid (Base_T) then
         Rec.Sem_Type      := Base_T;
         Rec.Sem_Base_Type := Base_Type_Decl (Base_T);
         Rec.Sem_Root_Type := Root_Type_Decl (Base_T);
         Rec.Is_Tagged     := Is_Tagged (Base_T);
         Rec.Is_Limited    := Is_Limited_In_View (S, Base_T);
         Rec.Is_Abstract   := Is_Abstract_Type (Base_T);
         Rec.Is_Class_Wide := Is_Class_Wide (Base_T);
         Rec.Is_Private    := Is_Private_View (Base_T);
         Rec.Sem_Acc_Level := S.Cur_Acc_Level;

         if Has_Sem (Base_T) then
            Put_Sem (S, Decl, Get_Sem (S, Base_T));
         end if;
         -- Copy record/task/protected visible symbols for selected component lookup
         Copy_Owner_Syms (S, Full_Type_Decl (Base_T), Decl, Copy_Priv => True);
      end if;

      Set_Node (Decl, Rec);

      if Node_Valid (Def) then
         declare
            DR : Node_Rec := Get_Node (Def);
         begin
            DR.Sem_Type := Decl;
            DR.Sem_Decl := Decl;
            Set_Node (Def, DR);
         end;
         if not Already_In_Current_Scope (S, Def) then
            Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
         end if;
      end if;

      Compute_Static_Bounds (S, Decl);
   end Analyze_Subtype_Decl;

   -- RM 7.4(6): Check subtype conformance between a deferred constant and its full completion.
   -- If the deferred constant's subtype is unconstrained (no inline constraint), the full
   -- declaration may impose a constraint of the same base type; otherwise they must statically match.
   function Deferred_Constant_Subtypes_Match
     (S         : Sem_Context;
      Def_Decl  : Node_Id;
      Full_Decl : Node_Id) return Boolean
   is
      Def_R       : constant Node_Rec := Get_Node (Def_Decl);
      Full_R      : constant Node_Rec := Get_Node (Full_Decl);
      Def_T       : constant Node_Id  := Def_R.Sem_Type;
      Full_T      : constant Node_Id  := Full_R.Sem_Type;
      Def_Constr  : constant Node_Id  :=
        (if Node_Valid (Def_R.C1) and then Get_Node (Def_R.C1).Def_Kind = A_Subtype_Indication
         then Get_Node (Def_R.C1).C2 else Nil_Node_Id);
      Full_Constr : constant Node_Id  :=
        (if Node_Valid (Full_R.C1) and then Get_Node (Full_R.C1).Def_Kind = A_Subtype_Indication
         then Get_Node (Full_R.C1).C2 else Nil_Node_Id);

      procedure Extract_Scalar_Bounds
        (Sub_T  : Node_Id;
         Constr : Node_Id;
         Ok     : out Boolean;
         Lo, Hi : out Static_Val)
      is
         W : Node_Id;
      begin
         Ok := False;
         if Node_Valid (Constr) then
            if Has_Sem (Constr) then
               declare
                  CI : constant Sem_Info_Rec := Get_Sem (S, Constr);
               begin
                  if CI.Has_Static_Lo and then CI.Has_Static_Hi then
                     Lo := CI.Static_Lo;
                     Hi := CI.Static_Hi;
                     Ok := True;
                     return;
                  end if;
               end;
            end if;
            declare
               CR : constant Node_Rec := Get_Node (Constr);
            begin
               if CR.Elem_Kind = A_Definition and then Node_Valid (CR.C1)
                 and then Node_Valid (CR.C2)
               then
                  Lo := Cached_Static_Val (S, CR.C1);
                  Hi := Cached_Static_Val (S, CR.C2);
                  Ok := (Lo.Kind /= SV_None and then Hi.Kind /= SV_None);
                  return;
               end if;
            end;
            return;
         end if;

         if Is_Discrete (Sub_T) then
            declare
               D_Lo, D_Hi : Big_Int;
            begin
               Get_Discrete_Type_Bounds (S, Sub_T, D_Lo, D_Hi, Ok);
               if Ok then
                  if Is_Enumeration (Sub_T) and then Fits_I64 (D_Lo) and then Fits_I64 (D_Hi) then
                     Lo := Make_SV_Enum (To_I64 (D_Lo));
                     Hi := Make_SV_Enum (To_I64 (D_Hi));
                  else
                     Lo := Make_SV_Int (D_Lo);
                     Hi := Make_SV_Int (D_Hi);
                  end if;
                  return;
               end if;
            end;
         end if;

         W := Sub_T;
         for Step in 1 .. 16 loop
            exit when not Node_Valid (W);
            if Has_Sem (W) then
               declare
                  WI : constant Sem_Info_Rec := Get_Sem (S, W);
               begin
                  if WI.Has_Static_Lo and then WI.Has_Static_Hi then
                     Lo := WI.Static_Lo;
                     Hi := WI.Static_Hi;
                     Ok := True;
                     return;
                  end if;
               end;
            end if;
            declare
               Next_W : constant Node_Id := Full_Type_Decl (W);
            begin
               if Node_Valid (Next_W) and then Next_W /= W then
                  W := Next_W;
               else
                  exit;
               end if;
            end;
         end loop;
      end Extract_Scalar_Bounds;
   begin
      if not Node_Valid (Def_T) or else not Node_Valid (Full_T) then
         return True;
      end if;
      if Is_Class_Wide (Def_T) /= Is_Class_Wide (Full_T) then
         return False;
      end if;
      if Full_Type_Decl (Specific_Type_Of (Def_T)) /= Full_Type_Decl (Specific_Type_Of (Full_T))
      then
         return False;
      end if;

      -- RM 7.4(6): Unconstrained deferred constant may be constrained in its completion
      if Is_Unconstrained (Def_T) and then not Node_Valid (Def_Constr) then
         return True;
      end if;

      if not Node_Valid (Def_Constr) and then not Node_Valid (Full_Constr) then
         return Subtypes_Statically_Match (S, Def_T, Full_T);
      end if;

      -- One or both have an inline constraint on a constrained subtype
      if Is_Scalar (Def_T) then
         declare
            Ok1, Ok2 : Boolean := False;
            Lo1, Hi1 : Static_Val;
            Lo2, Hi2 : Static_Val;
         begin
            Extract_Scalar_Bounds (Def_T, Def_Constr, Ok1, Lo1, Hi1);
            Extract_Scalar_Bounds (Full_T, Full_Constr, Ok2, Lo2, Hi2);
            if not Ok1 or else not Ok2 then
               return False;
            end if;
            if Is_Null_Static_Range (Lo1, Hi1) and then Is_Null_Static_Range (Lo2, Hi2) then
               return True;
            end if;
            return Static_Vals_Equal (Lo1, Lo2) and then Static_Vals_Equal (Hi1, Hi2);
         end;
      end if;

      return False;
   end Deferred_Constant_Subtypes_Match;

   procedure Analyze_Object_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec : Node_Rec := Get_Node (Decl);
   begin
      -- Named numbers (RM 3.3.2)
      -- RM 3.3.2(3-6): The static_expression is expected to be of ANY numeric type;
      -- the named number denotes universal_integer if the expression has an integer
      -- type, and universal_real if the expression has a real type.
      if Rec.Decl_Kind in An_Integer_Number_Declaration | A_Real_Number_Declaration then
         declare
            Expr_T     : Node_Id := Nil_Node_Id;
            Is_Int_Num : Boolean := (Rec.Decl_Kind = An_Integer_Number_Declaration);
            Num_T      : Node_Id := Nil_Node_Id;
            SV         : Static_Val;
            Info       : Sem_Info_Rec;
         begin
            if not Node_Valid (Rec.C2) then
               Sem_Error (S, Decl, "number declaration requires an initialization expression (RM 3.3.2)");
               return;
            end if;

            Expr_T := Resolve_Expr (S, Rec.C2, Expected_T => Nil_Node_Id);
            SV     := Eval_Static (S, Rec.C2);

            if Node_Valid (Expr_T)
              and then (Is_Integer (Expr_T) or else Is_Universal_Int (S, Expr_T))
            then
               Is_Int_Num    := True;
               Rec.Decl_Kind := An_Integer_Number_Declaration;
               Num_T         := S.Std.Univ_Int_Decl;
               if SV.Kind /= SV_Int then
                  Sem_Error
                    (S, Rec.C2,
                     "integer number declaration requires a static integer expression (RM 3.3.2)");
               end if;
            elsif Node_Valid (Expr_T)
              and then (Is_Real (Expr_T) or else Is_Universal_Real (S, Expr_T))
            then
               Is_Int_Num    := False;
               Rec.Decl_Kind := A_Real_Number_Declaration;
               Num_T         := S.Std.Univ_Real_Decl;
               if SV.Kind /= SV_Real then
                  Sem_Error
                    (S, Rec.C2,
                     "real number declaration requires a static real expression (RM 3.3.2)");
               end if;
            else
               Num_T := (if Is_Int_Num then S.Std.Univ_Int_Decl else S.Std.Univ_Real_Decl);
               Sem_Error
                 (S, Rec.C2,
                  "number declaration requires a static numeric expression (RM 3.3.2)");
            end if;

            Rec.Sem_Type       := Num_T;
            Rec.Is_Constant    := True;
            Rec.Is_Static_Expr := (SV.Kind in SV_Int | SV_Real);
            Set_Node (Decl, Rec);

            Info.Has_Static_Val := Rec.Is_Static_Expr;
            Info.Static_Val     := SV;
            Put_Sem (S, Decl, Info);

            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  DN : constant Node_Id := List_Item (Rec.L1, I);
                  DR : Node_Rec := Get_Node (DN);
               begin
                  DR.Sem_Type       := Num_T;
                  DR.Sem_Decl       := Decl;
                  DR.Is_Constant    := True;
                  DR.Is_Static_Expr := Rec.Is_Static_Expr;
                  Set_Node (DN, DR);
                  Put_Sem (S, DN, Info);
                  Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
               end;
            end loop;
            return;
         end;
      end if;

      -- Variables, Constants, and Deferred Constants (RM 3.3.1, 7.4)
      declare
         Obj_T    : Node_Id := Nil_Node_Id;
         Is_Const : constant Boolean :=
           Rec.Decl_Kind in A_Constant_Declaration | A_Deferred_Constant_Declaration;
         Is_Def_C : constant Boolean := (Rec.Decl_Kind = A_Deferred_Constant_Declaration);
         Has_Inline_Constr : constant Boolean :=
           Node_Valid (Rec.C1)
           and then Get_Node (Rec.C1).Elem_Kind = A_Definition
           and then Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (Rec.C1).C2);
         Stat_V   : Static_Val;
         Has_Stat : Boolean := False;
      begin
         if Node_Valid (Rec.C1) then
            if Get_Node (Rec.C1).Def_Kind = A_Type_Definition then
               -- Anonymous constrained array object: `A : array (1 .. 10) of Integer;`
               declare
                  Anon_T  : constant Node_Id := New_Node (Rec.Unit, A_Declaration, Rec.Span);
                  ATR     : Node_Rec := Get_Node (Anon_T);
                  Lim_Arr : Boolean;
               begin
                  Analyze_Array_Def (S, Rec.C1, Is_Limited_Out => Lim_Arr);
                  ATR.Decl_Kind           := An_Ordinary_Type_Declaration;
                  ATR.C2                  := Rec.C1;
                  ATR.Sem_Type            := Anon_T;
                  ATR.Sem_Base_Type       := Anon_T;
                  ATR.Sem_Root_Type       := Anon_T;
                  ATR.Is_Limited          := Lim_Arr;
                  ATR.Is_Part_Of_Implicit := True;
                  Set_Node (Anon_T, ATR);
                  -- RM 3.3.1(9), 4.5.3(3): Anonymous array object types have predefined array ops
                  Create_Predefined_Ops (S, Anon_T);
                  Obj_T := Anon_T;
               end;
            else
               Obj_T := Resolve_Subtype_Indication (S, Rec.C1);
            end if;
         end if;

         -- RM 3.9.3(8): Cannot declare object of an abstract type
         if Node_Valid (Obj_T)
           and then Is_Abstract_Type (Obj_T)
           and then not Is_Class_Wide (Obj_T)
         then
            Sem_Error
              (S, Decl,
               "cannot declare an object of an abstract type (RM 3.9.3(8))");
         end if;

         -- RM 3.10.1: Cannot declare object of an incomplete type
         if Node_Valid (Obj_T) and then Is_Incomplete (Obj_T) then
            Sem_Error
              (S, Decl,
               "cannot declare an object of an incomplete type (RM 3.10.1)");
         end if;

         -- RM 7.4(5), B.1(24): Deferred constant declarations are allowed in package
         -- visible parts (completed by a full constant in the private part or pragma Import)
         -- and in private parts / declarative parts (completed only by pragma Import).
         if Is_Def_C then
            declare
               In_Pkg_Vis : Boolean := (Current_Scope_Kind (S) = SK_Package_Vis);
            begin
               if not In_Pkg_Vis
                 and then Current_Scope_Kind (S) = SK_Generic
                 and then not S.In_Private_Part
                 and then not S.Scopes.Is_Empty
                 and then Node_Valid (S.Scopes.Last_Element.Owner_Node)
                 and then Get_Node (S.Scopes.Last_Element.Owner_Node).Decl_Kind =
                   A_Generic_Package_Declaration
               then
                  In_Pkg_Vis := True;
               end if;
               Rec.Is_Private := not In_Pkg_Vis;
            end;
         end if;

         -- Constant requires initializer (unless deferred)
         if Rec.Decl_Kind = A_Constant_Declaration and then not Node_Valid (Rec.C2) then
            Sem_Error
              (S, Decl,
               "constant declaration requires an initialization expression (RM 3.3.1(6))");
         end if;

         -- RM 3.3.1(9): Object of indefinite subtype requires a constraint or initializer
         if not Is_Def_C
           and then Node_Valid (Obj_T)
           and then Is_Indefinite_In_View (S, Obj_T)
           and then not Has_Inline_Constr
           and then not Node_Valid (Rec.C2)
         then
            Sem_Error
              (S, Decl,
               "object of indefinite subtype requires a constraint or initialization expression (RM 3.3.1(9))");
         end if;

         -- Check initialization expression
         if Node_Valid (Rec.C2) then
            -- RM 7.5(2), 4.3(3): In Ada 95, limited types cannot be initialized (even by aggregate)
            if Node_Valid (Obj_T) and then Is_Limited_In_View (S, Obj_T) then
               Sem_Error
                 (S, Rec.C2,
                  "cannot initialize an object of a limited type in Ada 95 (RM 7.5(2))");
            end if;

            declare
               Init_T : constant Node_Id := Resolve_Expr (S, Rec.C2, Expected_T => Obj_T);
            begin
               if Node_Valid (Obj_T) and then Node_Valid (Init_T)
                 and then not Types_Match (S, Init_T, Obj_T)
               then
                  Sem_Error
                    (S, Rec.C2,
                     "initialization expression type does not match object subtype (RM 3.3.1)");
               end if;
               if Expr_Has_Uncompleted_Deferred_Const (S, Rec.C2) then
                  Sem_Error
                    (S, Rec.C2,
                     "cannot use deferred constant before its full declaration (RM 7.4, 13.14(16))");
               end if;
            end;

            -- Evaluate static constant value (RM 4.9)
            if Rec.Decl_Kind = A_Constant_Declaration
              and then Node_Valid (Obj_T)
              and then (Is_Scalar (Obj_T) or else Is_String_Type (S, Obj_T))
            then
               Stat_V   := Eval_Static (S, Rec.C2);
               Has_Stat := (Stat_V.Kind /= SV_None);
            end if;
         end if;

         if not Is_Def_C and then Node_Valid (Obj_T) then
            Freeze_Type (S, Obj_T, Decl);
         end if;

         Rec.Sem_Type           := Obj_T;
         Rec.Sem_Acc_Level      := S.Cur_Acc_Level;
         Rec.Is_Constant        := Is_Const;
         Rec.Is_Constrained_Obj := Has_Inline_Constr;
         Rec.Is_Static_Expr     := Has_Stat;
         Set_Node (Decl, Rec);

         if Has_Stat then
            declare
               Info : Sem_Info_Rec := Get_Sem (S, Decl);
            begin
               Info.Has_Static_Val := True;
               Info.Static_Val     := Stat_V;
               Put_Sem (S, Decl, Info);
            end;
         end if;

         -- Enter defining names (or link deferred constant completion in private part)
         for I in 1 .. List_Length (Rec.L1) loop
            declare
               DN : constant Node_Id := List_Item (Rec.L1, I);
               DR : Node_Rec := Get_Node (DN);
            begin
               DR.Sem_Type           := Obj_T;
               DR.Sem_Decl           := Decl;
               DR.Sem_Acc_Level      := S.Cur_Acc_Level;
               DR.Is_Constant        := Is_Const;
               DR.Is_Constrained_Obj := Has_Inline_Constr;
               DR.Is_Static_Expr     := Has_Stat;

               if Rec.Decl_Kind = A_Constant_Declaration and then S.In_Private_Part then
                  declare
                     Cands : constant Node_Vecs.Vector :=
                       Lookup_Current_Scope (S, Simple_Name (DN));
                  begin
                     for C of Cands loop
                        declare
                           PD : constant Node_Id := Decl_Of_Def_Name (C);
                        begin
                           if Node_Valid (PD)
                             and then Get_Node (PD).Decl_Kind = A_Deferred_Constant_Declaration
                           then
                              declare
                                 PDR : Node_Rec := Get_Node (PD);
                                 CR  : Node_Rec := Get_Node (C);
                              begin
                                 if PDR.Is_Private then
                                    Sem_Error
                                      (S, Decl,
                                       "deferred constant declared in private part cannot be completed by a full constant declaration (RM 7.4(5))");
                                 elsif Node_Valid (CR.Sem_Body) and then CR.Sem_Body /= Decl then
                                    Sem_Error
                                      (S, DN,
                                       "duplicate completion of deferred constant (RM 7.4)");
                                 elsif not Deferred_Constant_Subtypes_Match (S, PD, Decl) then
                                    Sem_Error
                                      (S, Decl,
                                       "full constant subtype does not statically match deferred constant subtype (RM 7.4(6))");
                                 elsif (PDR.Is_Aliased or else PDR.Trait_Kind = An_Aliased_Trait)
                                   and then not (Rec.Is_Aliased
                                                 or else Rec.Trait_Kind = An_Aliased_Trait)
                                 then
                                    Sem_Error
                                      (S, Decl,
                                       "full constant completing an aliased deferred constant must also be aliased (RM 7.4(7))");
                                 end if;
                                 PDR.Sem_Body := Decl;
                                 Set_Node (PD, PDR);
                                 CR.Sem_Body  := Decl;
                                 CR.Sem_Extra := DN;
                                 if Has_Stat then
                                    CR.Is_Static_Expr := True;
                                 end if;
                                 Set_Node (C, CR);
                                 if Has_Stat then
                                    declare
                                       CInfo : Sem_Info_Rec := Get_Sem (S, C);
                                    begin
                                       CInfo.Has_Static_Val := True;
                                       CInfo.Static_Val     := Stat_V;
                                       Put_Sem (S, C, CInfo);
                                    end;
                                 end if;
                              end;
                              DR.Sem_Decl  := PD;
                              DR.Sem_Extra := C;
                              Rec.Sem_Decl := PD;
                              Set_Node (Decl, Rec);
                              exit;
                           end if;
                        end;
                     end loop;
                  end;
               end if;

               Set_Node (DN, DR);

               if Has_Stat then
                  declare
                     Info : Sem_Info_Rec := Get_Sem (S, DN);
                  begin
                     Info.Has_Static_Val := True;
                     Info.Static_Val     := Stat_V;
                     Put_Sem (S, DN, Info);
                  end;
               end if;

               -- Enter DN in scope (for deferred completion, Enter_Decl replaces the deferred
               -- view via Is_View_Replacement while preserving the deferred view in Vis_Syms).
               Enter_Decl (S, DN, Allow_Over => False, Check_Homo => True);
            end;
         end loop;
      end;
   end Analyze_Object_Decl;

   procedure Analyze_Task_Or_Protected_Decl
     (S       : in out Sem_Context;
      Decl    : Node_Id;
      Is_Task : Boolean)
   is
      Rec       : Node_Rec := Get_Node (Decl);
      Def       : constant Node_Id := First_Def_Name (Decl);
      Is_Type   : constant Boolean :=
        (if Is_Task then Rec.Decl_Kind = A_Task_Type_Declaration
         else Rec.Decl_Kind = A_Protected_Type_Declaration);
      Unit_Def  : constant Node_Id := (if Is_Type then Rec.C2 else Rec.C1);
      Exp_Def_K : constant Definition_Kinds :=
        (if Is_Task then A_Task_Definition else A_Protected_Definition);
      Exp_Sc_K  : constant Scope_Kind :=
        (if Is_Task then SK_Task else SK_Protected);
      Prev_Decl : Node_Id := Nil_Node_Id;
   begin
      if Is_Type and then Node_Valid (Def) then
         Prev_Decl := Find_Partial_Type_In_Scope (S, Simple_Name (Def));
         if Prev_Decl = Decl then
            Prev_Decl := Nil_Node_Id;
         end if;
      end if;

      if not Node_Valid (Prev_Decl) and then Node_Valid (Def)
        and then not Already_In_Current_Scope (S, Def)
      then
         Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
      end if;

      Rec.Is_Limited    := True;
      Rec.Sem_Type      := Decl;
      Rec.Sem_Base_Type := Decl;
      Rec.Sem_Root_Type := Decl;
      Rec.Sem_Acc_Level := S.Cur_Acc_Level;
      Set_Node (Decl, Rec);

      if Node_Valid (Def) then
         declare
            DR : Node_Rec := Get_Node (Def);
         begin
            DR.Sem_Type := Decl;
            DR.Sem_Decl := Decl;
            Set_Node (Def, DR);
         end;
      end if;

      if Is_Type then
         if Node_Valid (Rec.C1)
           and then Get_Node (Rec.C1).Def_Kind = An_Unknown_Discriminant_Part
         then
            Sem_Error
              (S, Rec.C1,
               "unknown discriminant part '(<>)' is not allowed on task or protected types (RM 3.7(3))");
         end if;
         Analyze_Discriminants
           (S, Rec.C1,
            Is_Tagged_Type  => False,
            Is_Limited_Type => True,
            Enter_In_Scope  => False);
      end if;

      Push_Scope (S, Exp_Sc_K, Owner => Decl, Bump_Acc => False);
      if Is_Type then
         Enter_Discriminants_In_Scope (S, Rec.C1);
      end if;

      if Node_Valid (Unit_Def) and then Get_Node (Unit_Def).Def_Kind = Exp_Def_K then
         declare
            UDR : constant Node_Rec := Get_Node (Unit_Def);
         begin
            Analyze_Decl_List (S, UDR.L1, Is_Private => False);
            Save_Owner_Syms (S, Decl, Is_Private => False);
            Analyze_Decl_List (S, UDR.L2, Is_Private => True);
            Save_Owner_Syms (S, Decl, Is_Private => True);
            Save_Owner_Syms (S, Decl, Is_All => True);
         end;
      else
         Save_Owner_Syms (S, Decl, Is_Private => False);
         Save_Owner_Syms (S, Decl, Is_All => True);
      end if;

      Pop_Scope (S);

      if Node_Valid (Prev_Decl) then
         Check_And_Link_Type_Completion (S, Prev_Decl, Decl);
      end if;
   end Analyze_Task_Or_Protected_Decl;

   procedure Analyze_Task_Decl (S : in out Sem_Context; Decl : Node_Id) is
   begin
      Analyze_Task_Or_Protected_Decl (S, Decl, Is_Task => True);
   end Analyze_Task_Decl;

   procedure Analyze_Task_Body (S : in out Sem_Context; Decl : Node_Id) is
      Rec             : Node_Rec := Get_Node (Decl);
      Def             : constant Node_Id := First_Def_Name (Decl);
      Spec            : Node_Id := Rec.Sem_Decl;
      Saved_Loops     : Loop_Ctx_Vecs.Vector;
      Prev_In_Handler : constant Boolean := S.In_Handler;
   begin
      if not Node_Valid (Spec) and then Node_Valid (Def) then
         declare
            Cands : constant Node_Vecs.Vector :=
              Lookup_Current_Scope (S, Simple_Name (Def));
         begin
            for C of Cands loop
               declare
                  CD : Node_Id := Decl_Of_Def_Name (C);
               begin
                  if Node_Valid (CD)
                    and then Get_Node (CD).Decl_Kind in
                      A_Private_Type_Declaration | An_Incomplete_Type_Declaration
                  then
                     CD := Full_Type_Decl (CD);
                  end if;
                  if Node_Valid (CD)
                    and then Get_Node (CD).Decl_Kind in
                      A_Task_Type_Declaration | A_Single_Task_Declaration
                  then
                     Spec := CD;
                     exit;
                  end if;
               end;
            end loop;
         end;
      end if;

      if Node_Valid (Spec) then
         declare
            SR : Node_Rec := Get_Node (Spec);
         begin
            SR.Sem_Body := Decl;
            Set_Node (Spec, SR);
         end;
         Rec.Sem_Decl := Spec;
         Set_Node (Decl, Rec);
      else
         Sem_Error (S, Decl, "task body has no matching task declaration (RM 9.1)");
      end if;

      Saved_Loops  := S.Loop_Stack;
      S.Loop_Stack.Clear;
      S.In_Handler := False;
      Push_Scope
        (S, SK_Task,
         Owner    => (if Node_Valid (Spec) then Spec else Decl),
         Bump_Acc => True);

      if Node_Valid (Spec) then
         Open_Owner_Symbols (S, Spec, Include_Priv => True);

         -- RM 8.6(17): Within a task body, the name of the task unit denotes
         -- the current instance (an object of the task type).
         declare
            Spec_Def : constant Node_Id := First_Def_Name (Spec);
         begin
            if Node_Valid (Spec_Def) then
               if Get_Node (Spec).Decl_Kind = A_Task_Type_Declaration then
                  declare
                     CI_Decl : constant Node_Id := New_Node (Rec.Unit, A_Declaration, Rec.Span);
                     CI_Def  : constant Node_Id := New_Node (Rec.Unit, A_Defining_Name, Rec.Span);
                     CDR     : Node_Rec := Get_Node (CI_Decl);
                     CFR     : Node_Rec := Get_Node (CI_Def);
                  begin
                     CFR.Def_Name_Kind       := A_Defining_Identifier;
                     CFR.Name                := Simple_Name (Spec_Def);
                     CFR.Parent              := CI_Decl;
                     CFR.Sem_Type            := Spec;
                     CFR.Sem_Decl            := CI_Decl;
                     CFR.Is_Constant         := True;
                     CFR.Is_Part_Of_Implicit := True;
                     Set_Node (CI_Def, CFR);

                     CDR.Decl_Kind           := A_Constant_Declaration;
                     CDR.L1                  := Make_List_1 (CI_Def, Parent => CI_Decl);
                     CDR.Sem_Type            := Spec;
                     CDR.Sem_Decl            := Spec;
                     CDR.Is_Constant         := True;
                     CDR.Is_Part_Of_Implicit := True;
                     Set_Node (CI_Decl, CDR);

                     Enter_Decl (S, CI_Def, Allow_Over => True, Check_Homo => False);
                  end;
               end if;
            end if;
         end;
      end if;

      S.Subp_Stack.Append
        ((Subp_Node      => Decl,
          Is_Function    => False,
          Ret_Type       => Nil_Node_Id,
          Is_Prot_Func   => False,
          Is_Entry_Body  => False,
          Is_Accept_Body => False,
          Has_Return     => False,
          Parent_Prot    => Nil_Node_Id,
          Parent_Task    => (if Node_Valid (Spec) then Spec else Decl)));

      Analyze_Decl_List (S, Rec.L2, Is_Private => False);
      Check_Completions (S, Rec.L2);
      A95_Sem.Stmts.Analyze_Stmt_List (S, Rec.L3);
      A95_Sem.Stmts.Analyze_Handlers (S, Rec.L4);
      Save_Owner_Syms (S, Decl, Is_All => True);

      S.Subp_Stack.Delete_Last;
      Pop_Scope (S);
      S.In_Handler := Prev_In_Handler;
      S.Loop_Stack := Saved_Loops;
   end Analyze_Task_Body;

   procedure Analyze_Protected_Decl (S : in out Sem_Context; Decl : Node_Id) is
   begin
      Analyze_Task_Or_Protected_Decl (S, Decl, Is_Task => False);
   end Analyze_Protected_Decl;

   procedure Analyze_Protected_Body (S : in out Sem_Context; Decl : Node_Id) is
      Rec         : Node_Rec := Get_Node (Decl);
      Def         : constant Node_Id := First_Def_Name (Decl);
      Spec        : Node_Id := Rec.Sem_Decl;
      Saved_Loops : Loop_Ctx_Vecs.Vector;
   begin
      if not Node_Valid (Spec) and then Node_Valid (Def) then
         declare
            Cands : constant Node_Vecs.Vector :=
              Lookup_Current_Scope (S, Simple_Name (Def));
         begin
            for C of Cands loop
               declare
                  CD : Node_Id := Decl_Of_Def_Name (C);
               begin
                  if Node_Valid (CD)
                    and then Get_Node (CD).Decl_Kind in
                      A_Private_Type_Declaration | An_Incomplete_Type_Declaration
                  then
                     CD := Full_Type_Decl (CD);
                  end if;
                  if Node_Valid (CD)
                    and then Get_Node (CD).Decl_Kind in
                      A_Protected_Type_Declaration | A_Single_Protected_Declaration
                  then
                     Spec := CD;
                     exit;
                  end if;
               end;
            end loop;
         end;
      end if;

      if Node_Valid (Spec) then
         declare
            SR : Node_Rec := Get_Node (Spec);
         begin
            SR.Sem_Body := Decl;
            Set_Node (Spec, SR);
         end;
         Rec.Sem_Decl := Spec;
         Set_Node (Decl, Rec);
      else
         Sem_Error (S, Decl, "protected body has no matching protected declaration (RM 9.4)");
      end if;

      Saved_Loops := S.Loop_Stack;
      S.Loop_Stack.Clear;
      Push_Scope
        (S, SK_Protected,
         Owner    => (if Node_Valid (Spec) then Spec else Decl),
         Bump_Acc => True);

      if Node_Valid (Spec) then
         Open_Owner_Symbols (S, Spec, Include_Priv => True);
      end if;

      -- Analyze protected operation items (subprogram bodies, entry bodies, pragmas)
      Analyze_Decl_List (S, Rec.L2, Is_Private => False);
      Save_Owner_Syms (S, Decl, Is_All => True);

      Pop_Scope (S);
      S.Loop_Stack := Saved_Loops;
   end Analyze_Protected_Body;

   -- RM 8.5.1(5), 4.6(5): Verify that a resolved object renaming target denotes an object
   -- (rejecting untagged value conversions, qualified expressions, literals, and named numbers,
   -- while allowing tagged view conversions of objects and constant function results).
   function Is_Valid_Renamed_Object (Expr : Node_Id) return Boolean is
      ER : Node_Rec;
   begin
      if not Node_Valid (Expr) then
         return False;
      end if;
      ER := Get_Node (Expr);
      if ER.Elem_Kind /= An_Expression then
         return False;
      end if;
      case ER.Expr_Kind is
         when A_Type_Conversion =>
            declare
               To_T   : constant Node_Id := ER.Sem_Type;
               From_T : constant Node_Id :=
                 (if Node_Valid (ER.C2) then Get_Node (ER.C2).Sem_Type else Nil_Node_Id);
            begin
               return Node_Valid (To_T) and then Node_Valid (From_T)
                 and then Is_Tagged (To_T) and then Is_Tagged (From_T)
                 and then Is_Valid_Renamed_Object (ER.C2);
            end;

         when A_Qualified_Expression |
              An_Integer_Literal | A_Real_Literal | A_Character_Literal |
              A_Null_Literal | An_Enumeration_Literal |
              A_Record_Aggregate | An_Extension_Aggregate |
              A_Positional_Array_Aggregate | A_Named_Array_Aggregate |
              An_Allocation_From_Subtype | An_Allocation_From_Qualified_Expression |
              An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit |
              An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test |
              An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test |
              A_Parenthesized_Expression | An_Attribute_Reference =>
            return False;

         when An_Explicit_Dereference =>
            return True;

         when A_Selected_Component =>
            if Node_Valid (ER.C1) and then Node_Valid (Get_Node (ER.C1).Sem_Decl)
              and then (Get_Node (Get_Node (ER.C1).Sem_Decl).Elem_Kind = A_Statement
                        or else Get_Node (Get_Node (ER.C1).Sem_Decl).Decl_Kind in
                          A_Package_Declaration | A_Package_Body_Declaration |
                          A_Package_Renaming_Declaration | A_Package_Instantiation |
                          A_Formal_Package_Declaration | A_Formal_Package_Declaration_With_Box |
                          A_Generic_Package_Declaration |
                          A_Procedure_Body_Declaration | A_Function_Body_Declaration |
                          A_Task_Body_Declaration | A_Protected_Body_Declaration)
            then
               return Is_Valid_Renamed_Object (ER.C2);
            end if;
            if Node_Valid (ER.C1)
              and then Node_Valid (Get_Node (ER.C1).Sem_Type)
              and then Is_Access (Get_Node (ER.C1).Sem_Type)
            then
               return True;
            end if;
            return Is_Valid_Renamed_Object (ER.C1);

         when An_Indexed_Component | A_Slice =>
            if Node_Valid (ER.C1)
              and then Node_Valid (Get_Node (ER.C1).Sem_Type)
              and then Is_Access (Get_Node (ER.C1).Sem_Type)
            then
               return True;
            end if;
            return Is_Valid_Renamed_Object (ER.C1);

         when An_Identifier =>
            declare
               D : Node_Id := ER.Sem_Decl;
            begin
               if not Node_Valid (D) and then Node_Valid (ER.Sem_Def) then
                  D := Decl_Of_Def_Name (ER.Sem_Def);
               end if;
               if Node_Valid (D)
                 and then Get_Node (D).Decl_Kind in
                   An_Integer_Number_Declaration | A_Real_Number_Declaration |
                   An_Enumeration_Literal_Specification
               then
                  return False;
               end if;
               return True;
            end;

         when others =>
            return True;
      end case;
   end Is_Valid_Renamed_Object;

   -- RM 8.5.4(5), 6.3.1(16): Validate that a subprogram renaming's profile conforms to
   -- the expected parameter/result profile of a language-defined subprogram attribute.
   function Check_Attr_Renaming_Profile
     (S        : in out Sem_Context;
      Ren_Decl : Node_Id;
      Attr_Ref : Node_Id;
      Is_Func  : Boolean;
      Ret_T    : Node_Id;
      Req_Conf : Conformance_Level;
      Pfx_Out  : out Node_Id) return Boolean
   is
      type Ren_Param is record
         Mode      : Mode_Kinds := An_In_Mode;
         Is_Access : Boolean    := False;
         PType     : Node_Id    := Nil_Node_Id;
      end record;
      package Ren_Param_Vecs is new Ada.Containers.Vectors (Positive, Ren_Param);

      AR     : constant Node_Rec := Get_Node (Attr_Ref);
      Rec    : constant Node_Rec := Get_Node (Ren_Decl);
      Params : Ren_Param_Vecs.Vector;
      Pfx_T  : Node_Id := Nil_Node_Id;
      Base_T : Node_Id := Nil_Node_Id;
      AK     : constant Attribute_Kinds := AR.Attr_Kind;

      function Type_Conforms (Act_T, Exp_T : Node_Id) return Boolean is
      begin
         if not Node_Valid (Act_T) or else not Node_Valid (Exp_T) then
            return False;
         end if;
         if Is_Class_Wide (Act_T) /= Is_Class_Wide (Exp_T) then
            return False;
         end if;
         if Full_Type_Decl (Specific_Type_Of (Act_T)) /=
            Full_Type_Decl (Specific_Type_Of (Exp_T))
         then
            return False;
         end if;
         if Req_Conf >= Conf_Subtype then
            return Subtypes_Statically_Match (S, Act_T, Exp_T);
         end if;
         return True;
      end Type_Conforms;

      function Is_In_Mode (M : Mode_Kinds) return Boolean is
      begin
         return M in A_Default_In_Mode | An_In_Mode | Not_A_Mode;
      end Is_In_Mode;
   begin
      Pfx_Out := Nil_Node_Id;
      if not Node_Valid (AR.C1) or else List_Length (AR.L1) > 0 then
         return False;
      end if;

      Pfx_T := Resolve_Subtype_Mark (S, AR.C1);
      if not Node_Valid (Pfx_T) then
         return False;
      end if;
      Pfx_Out := Pfx_T;
      Base_T  := Base_Type_Decl (Pfx_T);

      -- Flatten renaming's parameter profile
      for I in 1 .. List_Length (Rec.L2) loop
         declare
            P  : constant Node_Id  := List_Item (Rec.L2, I);
            PR : constant Node_Rec := Get_Node (P);
            N  : constant Natural  := Natural'Max (1, List_Length (PR.L1));
         begin
            for J in 1 .. N loop
               Params.Append
                 ((Mode      => PR.Mode_Kind,
                   Is_Access => (PR.Trait_Kind = An_Access_Definition_Trait),
                   PType     => PR.Sem_Type));
            end loop;
         end;
      end loop;

      case AK is
         when A_Succ_Attribute | A_Pred_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Floor_Attribute | A_Ceiling_Attribute | A_Rounding_Attribute |
              A_Truncation_Attribute | An_Unbiased_Rounding_Attribute |
              A_Machine_Attribute | A_Model_Attribute | A_Fraction_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Min_Attribute | A_Max_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Params.Length) = 2
              and then not Params (1).Is_Access and then not Params (2).Is_Access
              and then Is_In_Mode (Params (1).Mode) and then Is_In_Mode (Params (2).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Type_Conforms (Params (2).PType, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when An_Adjacent_Attribute | A_Copy_Sign_Attribute | A_Remainder_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Params.Length) = 2
              and then not Params (1).Is_Access and then not Params (2).Is_Access
              and then Is_In_Mode (Params (1).Mode) and then Is_In_Mode (Params (2).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Type_Conforms (Params (2).PType, Base_T)
              and then Type_Conforms (Ret_T, Base_T);

         when An_Exponent_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Node_Valid (Ret_T) and then Is_Integer (Ret_T);

         when A_Compose_Attribute | A_Scaling_Attribute | A_Leading_Part_Attribute =>
            return Is_Func and then Is_Floating_Point (Pfx_T)
              and then Natural (Params.Length) = 2
              and then not Params (1).Is_Access and then not Params (2).Is_Access
              and then Is_In_Mode (Params (1).Mode) and then Is_In_Mode (Params (2).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Node_Valid (Params (2).PType) and then Is_Integer (Params (2).PType)
              and then Type_Conforms (Ret_T, Base_T);

         when An_Image_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Type_Conforms (Ret_T, S.Std.String_Decl);

         when A_Wide_Image_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Type_Conforms (Ret_T, S.Std.Wide_String_Decl);

         when A_Value_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, S.Std.String_Decl)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Wide_Value_Attribute =>
            return Is_Func and then Is_Scalar (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, S.Std.Wide_String_Decl)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Pos_Attribute =>
            return Is_Func and then Is_Discrete (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Type_Conforms (Params (1).PType, Base_T)
              and then Node_Valid (Ret_T) and then Is_Integer (Ret_T);

         when A_Val_Attribute =>
            return Is_Func and then Is_Discrete (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Node_Valid (Params (1).PType) and then Is_Integer (Params (1).PType)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Round_Attribute =>
            return Is_Func and then Is_Fixed_Point (Pfx_T)
              and then Natural (Params.Length) = 1
              and then not Params (1).Is_Access
              and then Is_In_Mode (Params (1).Mode)
              and then Node_Valid (Params (1).PType) and then Is_Real (Params (1).PType)
              and then Type_Conforms (Ret_T, Base_T);

         when A_Read_Attribute =>
            return not Is_Func
              and then Natural (Params.Length) = 2
              and then Params (1).Is_Access
              and then not Params (2).Is_Access
              and then Params (2).Mode = An_Out_Mode
              and then Type_Conforms (Params (2).PType, Pfx_T);

         when A_Write_Attribute | An_Output_Attribute =>
            return not Is_Func
              and then Natural (Params.Length) = 2
              and then Params (1).Is_Access
              and then not Params (2).Is_Access
              and then Is_In_Mode (Params (2).Mode)
              and then Type_Conforms (Params (2).PType, Pfx_T);

         when An_Input_Attribute =>
            return Is_Func
              and then Natural (Params.Length) = 1
              and then Params (1).Is_Access
              and then Type_Conforms (Ret_T, Pfx_T);

         when others =>
            return False;
      end case;
   end Check_Attr_Renaming_Profile;

   procedure Analyze_Renaming_Decl (S : in out Sem_Context; Decl : Node_Id) is
      Rec : Node_Rec := Get_Node (Decl);
      Def : constant Node_Id := First_Def_Name (Decl);
   begin
      case Rec.Decl_Kind is
         when An_Object_Renaming_Declaration =>
            declare
               Sub_T  : Node_Id := Nil_Node_Id;
               Targ_T : Node_Id := Nil_Node_Id;
               Is_C   : Boolean := False;
            begin
               if Node_Valid (Rec.C1) then
                  if Get_Node (Rec.C1).Def_Kind = A_Subtype_Indication then
                     Sub_T := Resolve_Subtype_Indication (S, Rec.C1);
                  else
                     Sub_T := Resolve_Subtype_Mark (S, Rec.C1);
                  end if;
                  if Node_Valid (Sub_T) then
                     Freeze_Type (S, Sub_T, Decl);
                  end if;
               end if;

               if Node_Valid (Rec.C2) then
                  declare
                     CK : constant Expression_Kinds := Get_Node (Rec.C2).Expr_Kind;
                  begin
                     if CK in An_Integer_Literal | A_Real_Literal |
                              A_Character_Literal | A_Null_Literal |
                              An_Enumeration_Literal
                     then
                        Sem_Error
                          (S, Rec.C2,
                           "object renaming requires an object name, not a literal (RM 8.5.1)");
                     else
                        Targ_T := Resolve_Name (S, Rec.C2, Expected_T => Sub_T);
                        if Node_Valid (Targ_T) and then not Is_Valid_Renamed_Object (Rec.C2) then
                           Sem_Error
                             (S, Rec.C2,
                              "object renaming requires an object name, not a value conversion or value expression (RM 8.5.1(5), 4.6(5))");
                        elsif Node_Valid (Sub_T) and then Node_Valid (Targ_T)
                          and then not Types_Match (S, Targ_T, Sub_T)
                        then
                           Sem_Error
                             (S, Rec.C2,
                              "renamed object type does not match renaming subtype (RM 8.5.1)");
                        end if;

                        -- RM 8.5.1(5): cannot rename subcomponent depending on mutable discriminant
                        if Depends_On_Mutable_Discriminant (Rec.C2) then
                           Sem_Error
                             (S, Rec.C2,
                              "cannot rename subcomponent that depends on a mutable discriminant (RM 8.5.1(5))");
                        end if;

                        Is_C := Is_Constant_Object_Name (Rec.C2);
                     end if;
                  end;
               end if;

               Rec.Sem_Type    := Sub_T;
               Rec.Is_Constant := Is_C;
               if Node_Valid (Rec.C2) then
                  Rec.Sem_Decl := Get_Node (Rec.C2).Sem_Decl;
               end if;
               Set_Node (Decl, Rec);

               if Node_Valid (Def) then
                  declare
                     DR : Node_Rec := Get_Node (Def);
                  begin
                     DR.Sem_Type    := Sub_T;
                     DR.Sem_Decl    := Decl;
                     DR.Is_Constant := Is_C;
                     Set_Node (Def, DR);
                  end;
                  Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
               end if;
            end;

         when An_Exception_Renaming_Declaration =>
            if Node_Valid (Rec.C2) then
               declare
                  Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C2);
                  Targ  : Node_Id := Nil_Node_Id;
                  T_Def : Node_Id := Nil_Node_Id;
               begin
                  for C of Cands loop
                     declare
                        CD : constant Node_Id := Decl_Of_Def_Name (C);
                     begin
                        if Node_Valid (CD)
                          and then Get_Node (CD).Decl_Kind in
                            An_Exception_Declaration | An_Exception_Renaming_Declaration
                        then
                           Targ  := CD;
                           T_Def := C;
                           declare
                              CR : Node_Rec := Get_Node (Rec.C2);
                           begin
                              CR.Sem_Def  := C;
                              CR.Sem_Decl := CD;
                              Set_Node (Rec.C2, CR);
                           end;
                           exit;
                        end if;
                     end;
                  end loop;

                  if not Node_Valid (Targ) then
                     Sem_Error
                       (S, Rec.C2,
                        "exception renaming must denote an exception (RM 8.5.2)");
                  else
                     Rec.Sem_Def  := T_Def;
                     Rec.Sem_Decl := Targ;
                     Set_Node (Decl, Rec);
                  end if;
               end;
            end if;

            if Node_Valid (Def) then
               Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
            end if;

         when A_Package_Renaming_Declaration =>
            if Node_Valid (Rec.C2) then
               declare
                  Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C2);
                  Targ  : Node_Id := Nil_Node_Id;
               begin
                  for C of Cands loop
                     declare
                        CD : constant Node_Id := Decl_Of_Def_Name (C);
                     begin
                        if Node_Valid (CD) then
                           if Get_Node (CD).Decl_Kind in
                                A_Package_Declaration | A_Package_Renaming_Declaration |
                                A_Package_Instantiation | A_Formal_Package_Declaration |
                                A_Formal_Package_Declaration_With_Box
                           then
                              Targ := CD;
                           elsif Get_Node (CD).Decl_Kind = A_Generic_Package_Declaration then
                              Targ := Find_Enclosing_Scope_Owner (S, CD);
                           end if;
                        end if;
                        if Node_Valid (Targ) then
                           declare
                              CR : Node_Rec := Get_Node (Rec.C2);
                           begin
                              CR.Sem_Def  := C;
                              CR.Sem_Decl := Targ;
                              Set_Node (Rec.C2, CR);
                           end;
                           exit;
                        end if;
                     end;
                  end loop;

                  if not Node_Valid (Targ) then
                     Sem_Error (S, Rec.C2, "package renaming must denote a package (RM 8.5.3)");
                  else
                     -- Unwind to underlying package decl for symbol lookup
                     declare
                        Base_Pkg : Node_Id := Targ;
                     begin
                        for Step in 1 .. 32 loop
                           exit when not Node_Valid (Base_Pkg);
                           if Get_Node (Base_Pkg).Decl_Kind in
                             A_Package_Renaming_Declaration | A_Package_Instantiation
                             and then Node_Valid (Get_Node (Base_Pkg).Sem_Decl)
                           then
                              Base_Pkg := Get_Node (Base_Pkg).Sem_Decl;
                           else
                              exit;
                           end if;
                        end loop;
                        Rec.Sem_Decl := Base_Pkg;
                        Set_Node (Decl, Rec);
                        Copy_Owner_Syms (S, Base_Pkg, Decl, Copy_Priv => True);
                     end;
                  end if;
               end;
            end if;

            if Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
               Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
            end if;

         when A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration =>
            declare
               Is_Func     : constant Boolean := (Rec.Decl_Kind = A_Function_Renaming_Declaration);
               Ret_T       : Node_Id := Nil_Node_Id;
               Spec        : Node_Id := Nil_Node_Id;
               Spec_Frozen : Boolean := False;
            begin
               Analyze_Param_Profile
                 (S, Rec.L2, Is_Function => Is_Func, Enter_In_Scope => False);
               if Is_Func and then Node_Valid (Rec.C1) then
                  Ret_T := Resolve_Subtype_Mark (S, Rec.C1);
               end if;
               Rec.Sem_Type := Ret_T;
               Set_Node (Decl, Rec);

               Check_Operator_Profile (S, Decl);

               -- RM 8.5.4(1,5): Detect renaming-as-body completing an earlier spec in a declarative part
               if Node_Valid (Def)
                 and then Current_Scope_Kind (S) not in SK_Package_Vis | SK_Package_Priv
               then
                  declare
                     Cands : constant Node_Vecs.Vector :=
                       Lookup_Current_Scope (S, Simple_Name (Def));
                  begin
                     for C of Cands loop
                        declare
                           CD : constant Node_Id := Decl_Of_Def_Name (C);
                        begin
                           if Node_Valid (CD)
                             and then CD /= Decl
                             and then not Get_Node (CD).Is_Part_Of_Implicit
                             and then ((not Is_Func
                                        and then Get_Node (CD).Decl_Kind = A_Procedure_Declaration)
                                       or else (Is_Func
                                                and then Get_Node (CD).Decl_Kind =
                                                  A_Function_Declaration))
                             and then Profiles_Conform (S, CD, Decl, Conf_Type)
                           then
                              Spec := CD;
                              exit;
                           end if;
                        end;
                     end loop;
                  end;
               end if;

               if Node_Valid (Spec) then
                  declare
                     SR : Node_Rec := Get_Node (Spec);
                  begin
                     Spec_Frozen := SR.Is_Frozen;
                     if SR.Is_Abstract then
                        Sem_Error
                          (S, Decl,
                           "cannot complete an abstract subprogram with a renaming-as-body (RM 3.9.3)");
                     end if;
                     if not Profiles_Conform (S, Spec, Decl, Conf_Full) then
                        Sem_Error
                          (S, Decl,
                           "subprogram renaming-as-body does not fully conform to its specification (RM 8.5.4(5))");
                     end if;
                     if Node_Valid (SR.Sem_Body) and then SR.Sem_Body /= Decl then
                        Sem_Error (S, Decl, "duplicate body for subprogram");
                     end if;
                     SR.Sem_Body := Decl;
                     Set_Node (Spec, SR);
                     S.Subp_Bodies.Include (Spec, Decl);
                  end;
               end if;

               if Node_Valid (Rec.C2) then
                  declare
                     -- RM 8.5.4(5): Subtype conformance is required only if the spec is frozen;
                     -- before freeze, mode conformance suffices.
                     Req_Conf : constant Conformance_Level :=
                       (if Node_Valid (Spec) and then Spec_Frozen then Conf_Subtype else Conf_Mode);
                     Cands    : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C2);
                     Target   : Node_Id := Nil_Node_Id;
                     T_Def    : Node_Id := Nil_Node_Id;
                  begin
                     for C of Cands loop
                        declare
                           CD : constant Node_Id := Decl_Of_Def_Name (C);
                        begin
                           if Node_Valid (CD) and then CD /= Decl then
                              declare
                                 CK : constant Declaration_Kinds := Get_Node (CD).Decl_Kind;
                              begin
                                 if not Is_Func
                                   and then CK in A_Procedure_Declaration |
                                                  A_Procedure_Body_Declaration |
                                                  A_Procedure_Renaming_Declaration |
                                                  A_Procedure_Instantiation |
                                                  A_Formal_Procedure_Declaration |
                                                  An_Entry_Declaration
                                   and then (CK /= An_Entry_Declaration
                                             or else not Node_Valid (Get_Node (CD).C1))
                                   and then Profiles_Conform (S, Decl, CD, Req_Conf)
                                 then
                                    Target := CD;
                                    T_Def  := C;
                                    exit;
                                 elsif Is_Func
                                   and then CK in A_Function_Declaration |
                                                  A_Function_Body_Declaration |
                                                  A_Function_Renaming_Declaration |
                                                  A_Function_Instantiation |
                                                  A_Formal_Function_Declaration
                                   and then Profiles_Conform (S, Decl, CD, Req_Conf)
                                 then
                                    Target := CD;
                                    T_Def  := C;
                                    exit;
                                 elsif Is_Func
                                   and then CK = An_Enumeration_Literal_Specification
                                   and then List_Length (Rec.L2) = 0
                                   and then Node_Valid (Ret_T)
                                   and then Types_Match (S, Get_Node (CD).Sem_Type, Ret_T)
                                 then
                                    Target := CD;
                                    T_Def  := C;
                                    exit;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;

                     if not Node_Valid (Target) then
                        -- Fallback for attribute-as-subprogram, entry family member, or selected entry
                        declare
                           EK : constant Expression_Kinds := Get_Node (Rec.C2).Expr_Kind;
                        begin
                           if EK = An_Attribute_Reference then
                              declare
                                 Pfx_T : Node_Id := Nil_Node_Id;
                              begin
                                 if Check_Attr_Renaming_Profile
                                   (S, Decl, Rec.C2, Is_Func, Ret_T, Req_Conf, Pfx_T)
                                 then
                                    Target := Pfx_T;
                                    T_Def  := First_Def_Name (Pfx_T);
                                 end if;
                              end;
                           elsif not Is_Func
                             and then EK in A_Function_Call | An_Indexed_Component
                             and then List_Length (Get_Node (Rec.C2).L1) = 1
                           then
                              -- RM 8.5.4(3): Procedure renaming an entry family member, e.g. Worker.Fam (2)
                              declare
                                 FC        : Node_Rec := Get_Node (Rec.C2);
                                 Fam_Cands : constant Node_Vecs.Vector :=
                                   Resolve_Name_Candidates (S, FC.C1);
                              begin
                                 for C of Fam_Cands loop
                                    declare
                                       CD : constant Node_Id := Decl_Of_Def_Name (C);
                                    begin
                                       if Node_Valid (CD)
                                         and then Get_Node (CD).Decl_Kind = An_Entry_Declaration
                                         and then Node_Valid (Get_Node (CD).C1)
                                         and then Profiles_Conform (S, Decl, CD, Req_Conf)
                                       then
                                          declare
                                             Idx_Item  : constant Node_Id := List_Item (FC.L1, 1);
                                             Idx_Expr  : constant Node_Id :=
                                               (if Node_Valid (Idx_Item)
                                                  and then Get_Node (Idx_Item).Elem_Kind =
                                                    An_Association
                                                then Get_Node (Idx_Item).C2
                                                else Idx_Item);
                                             Fam_Idx_T : constant Node_Id :=
                                               Get_Node (Get_Node (CD).C1).Sem_Type;
                                             Act_Idx_T : constant Node_Id :=
                                               Resolve_Expr (S, Idx_Expr, Expected_T => Fam_Idx_T);
                                          begin
                                             if Node_Valid (Fam_Idx_T) and then Node_Valid (Act_Idx_T)
                                               and then not Types_Match (S, Act_Idx_T, Fam_Idx_T)
                                             then
                                                Sem_Error
                                                  (S, Idx_Expr,
                                                   "entry family index type mismatch in renaming (RM 8.5.4/9.5.2)");
                                             end if;
                                             -- Stamp prefix & selector of Worker.Fam
                                             if Node_Valid (FC.C1) then
                                                declare
                                                   FC1R : Node_Rec := Get_Node (FC.C1);
                                                begin
                                                   if FC1R.Expr_Kind = A_Selected_Component
                                                     and then Node_Valid (FC1R.C1)
                                                   then
                                                      declare
                                                         PCands : constant Node_Vecs.Vector :=
                                                           Resolve_Name_Candidates (S, FC1R.C1);
                                                      begin
                                                         if not PCands.Is_Empty then
                                                            declare
                                                               PDef  : constant Node_Id :=
                                                                 PCands.First_Element;
                                                               PDecl : constant Node_Id :=
                                                                 Decl_Of_Def_Name (PDef);
                                                               PR    : Node_Rec :=
                                                                 Get_Node (FC1R.C1);
                                                            begin
                                                               PR.Sem_Def  := PDef;
                                                               PR.Sem_Decl := PDecl;
                                                               PR.Sem_Type :=
                                                                 Get_Node (PDecl).Sem_Type;
                                                               Set_Node (FC1R.C1, PR);
                                                            end;
                                                         end if;
                                                      end;
                                                      if Node_Valid (FC1R.C2) then
                                                         declare
                                                            S2R : Node_Rec := Get_Node (FC1R.C2);
                                                         begin
                                                            S2R.Sem_Def  := C;
                                                            S2R.Sem_Decl := CD;
                                                            Set_Node (FC1R.C2, S2R);
                                                         end;
                                                      end if;
                                                   end if;
                                                   FC1R.Sem_Def  := C;
                                                   FC1R.Sem_Decl := CD;
                                                   Set_Node (FC.C1, FC1R);
                                                end;
                                             end if;
                                             FC.Expr_Kind := An_Indexed_Component;
                                             FC.L1 := Make_List_1 (Idx_Expr, Parent => Rec.C2);
                                             Set_Node (Rec.C2, FC);
                                             Target := CD;
                                             T_Def  := C;
                                             exit;
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           elsif EK = An_Explicit_Dereference then
                              -- RM 8.5.4(3): Subprogram renaming an explicit dereference of an
                              -- access-to-subprogram value (e.g. `renames G_Pointer.all;`).
                              declare
                                 DR    : Node_Rec := Get_Node (Rec.C2);
                                 Pfx_T : constant Node_Id := Resolve_Expr (S, DR.C1);
                              begin
                                 if Node_Valid (Pfx_T) and then Is_Access_To_Subprogram (Pfx_T)
                                   and then Profiles_Conform (S, Decl, Pfx_T, Req_Conf)
                                 then
                                    DR.Sem_Type := Pfx_T;
                                    DR.Sem_Decl := Pfx_T;
                                    Set_Node (Rec.C2, DR);
                                    Target := Pfx_T;
                                    T_Def  := First_Def_Name (Pfx_T);
                                 end if;
                              end;
                           elsif EK in A_Selected_Component | An_Indexed_Component then
                              -- RM 8.5.4(3), 8.6(20): If prefix of `P.E` is an overloaded
                              -- parameterless function returning task/protected types, search
                              -- all overloads of P for a conforming entry/subprogram E first.
                              if EK = A_Selected_Component
                                and then Node_Valid (Get_Node (Rec.C2).C1)
                                and then Node_Valid (Get_Node (Rec.C2).C2)
                              then
                                 declare
                                    SR      : constant Node_Rec := Get_Node (Rec.C2);
                                    Sel_Key : constant Name_Id :=
                                      Intern_Lower (Name_Text (Get_Node (SR.C2).Name));
                                    P_Cands : constant Node_Vecs.Vector :=
                                      Resolve_Name_Candidates (S, SR.C1);
                                 begin
                                    if Sel_Key /= Nil_Name_Id and then Natural (P_Cands.Length) > 1 then
                                       for PC of P_Cands loop
                                          declare
                                             PD : constant Node_Id := Decl_Of_Def_Name (PC);
                                             RT : Node_Id := Nil_Node_Id;
                                          begin
                                             if Node_Valid (PD)
                                               and then Get_Node (PD).Decl_Kind in
                                                   A_Function_Declaration
                                                 | A_Function_Body_Declaration
                                                 | A_Function_Renaming_Declaration
                                                 | A_Function_Instantiation
                                                 | A_Formal_Function_Declaration
                                               and then List_Length (Get_Node (PD).L2) = 0
                                             then
                                                RT := Get_Node (PD).Sem_Type;
                                                if Node_Valid (RT) and then Is_Access_To_Object (RT) then
                                                   RT := Designated_Type (RT);
                                                end if;
                                                if Node_Valid (RT) then
                                                   declare
                                                      FT : constant Node_Id := Full_Type_Decl (RT);
                                                      Ms : constant Node_Vecs.Vector :=
                                                        Lookup_Selected (S, FT, Sel_Key, Include_Priv => False);
                                                   begin
                                                      for M of Ms loop
                                                         declare
                                                            MD : constant Node_Id := Decl_Of_Def_Name (M);
                                                            MK : constant Declaration_Kinds :=
                                                              (if Node_Valid (MD) then Get_Node (MD).Decl_Kind
                                                               else Not_A_Declaration);
                                                         begin
                                                            if Node_Valid (MD)
                                                              and then ((not Is_Func
                                                                         and then MK in A_Procedure_Declaration |
                                                                                        A_Procedure_Body_Declaration |
                                                                                        A_Procedure_Renaming_Declaration |
                                                                                        An_Entry_Declaration
                                                                         and then (MK /= An_Entry_Declaration
                                                                                   or else not Node_Valid (Get_Node (MD).C1)))
                                                                        or else (Is_Func
                                                                                 and then MK in A_Function_Declaration |
                                                                                                A_Function_Body_Declaration |
                                                                                                A_Function_Renaming_Declaration))
                                                              and then Profiles_Conform (S, Decl, MD, Req_Conf)
                                                            then
                                                               declare
                                                                  PR  : Node_Rec := Get_Node (SR.C1);
                                                                  S2R : Node_Rec := Get_Node (SR.C2);
                                                               begin
                                                                  PR.Sem_Def  := PC;
                                                                  PR.Sem_Decl := PD;
                                                                  PR.Sem_Type := Get_Node (PD).Sem_Type;
                                                                  Set_Node (SR.C1, PR);
                                                                  S2R.Sem_Def  := M;
                                                                  S2R.Sem_Decl := MD;
                                                                  Set_Node (SR.C2, S2R);
                                                               end;
                                                               Target := MD;
                                                               T_Def  := M;
                                                               exit;
                                                            end if;
                                                         end;
                                                      end loop;
                                                   end;
                                                end if;
                                             end if;
                                             exit when Node_Valid (Target);
                                          end;
                                       end loop;
                                    end if;
                                 end;
                              end if;

                              if not Node_Valid (Target) then
                                 declare
                                    Ignored : constant Node_Id :=
                                      Resolve_Name (S, Rec.C2, Allow_Subp => True);
                                    pragma Unreferenced (Ignored);
                                    Cand_T  : constant Node_Id := Get_Node (Rec.C2).Sem_Decl;
                                 begin
                                    if Node_Valid (Cand_T) then
                                       declare
                                          CK : constant Declaration_Kinds := Get_Node (Cand_T).Decl_Kind;
                                       begin
                                          if ((not Is_Func
                                               and then CK in A_Procedure_Declaration |
                                                              A_Procedure_Body_Declaration |
                                                              A_Procedure_Renaming_Declaration |
                                                              A_Procedure_Instantiation |
                                                              A_Formal_Procedure_Declaration |
                                                              An_Entry_Declaration
                                               and then (CK /= An_Entry_Declaration
                                                         or else not Node_Valid (Get_Node (Cand_T).C1)))
                                              or else (Is_Func
                                                       and then CK in A_Function_Declaration |
                                                                      A_Function_Body_Declaration |
                                                                      A_Function_Renaming_Declaration |
                                                                      A_Function_Instantiation |
                                                                      A_Formal_Function_Declaration))
                                            and then Profiles_Conform (S, Decl, Cand_T, Req_Conf)
                                          then
                                             Target := Cand_T;
                                             T_Def  := Get_Node (Rec.C2).Sem_Def;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end;
                     end if;

                     if not Node_Valid (Target) then
                        if Node_Valid (Spec) and then Spec_Frozen then
                           Sem_Error
                             (S, Rec.C2,
                              "no subtype-conformant callable entity matches subprogram renaming-as-body after freeze (RM 8.5.4(5))");
                        else
                           Sem_Error
                             (S, Rec.C2,
                              "no mode-conformant callable entity matches subprogram renaming (RM 8.5.4)");
                        end if;
                     else
                        declare
                           CR : Node_Rec := Get_Node (Rec.C2);
                        begin
                           CR.Sem_Def  := T_Def;
                           CR.Sem_Decl := Target;
                           Set_Node (Rec.C2, CR);
                           if CR.Expr_Kind = A_Selected_Component and then Node_Valid (CR.C2) then
                              declare
                                 SR : Node_Rec := Get_Node (CR.C2);
                              begin
                                 SR.Sem_Def  := T_Def;
                                 SR.Sem_Decl := Target;
                                 Set_Node (CR.C2, SR);
                              end;
                           end if;
                        end;
                        Rec.Sem_Extra := Target;
                        Rec.Sem_Decl  := (if Node_Valid (Spec) then Spec else Nil_Node_Id);
                        Set_Node (Decl, Rec);

                        -- RM 8.5.4(5, 8): Renaming-as-body target checks & convention propagation
                        if Node_Valid (Spec) then
                           if Get_Node (Rec.C2).Expr_Kind /= An_Attribute_Reference
                             and then Get_Node (Target).Is_Abstract
                           then
                              Sem_Error
                                (S, Rec.C2,
                                 "renamed subprogram in renaming-as-body cannot be abstract (RM 8.5.4(8))");
                           end if;
                           declare
                              T_Conv : constant Convention_Kind :=
                                (if Get_Node (Rec.C2).Expr_Kind = An_Attribute_Reference then
                                   (if Get_Node (Rec.C2).Attr_Kind in
                                      A_Read_Attribute | A_Write_Attribute
                                      | An_Input_Attribute | An_Output_Attribute
                                    then Conv_Ada
                                    else Conv_Intrinsic)
                                 else Entity_Convention (S, Target));
                           begin
                              if Spec_Frozen then
                                 if T_Conv = Conv_Intrinsic then
                                    Sem_Error
                                      (S, Rec.C2,
                                       "renaming-as-body after specification is frozen cannot rename an intrinsic subprogram (RM 8.5.4(5), 6.3.1(16))");
                                 end if;
                              else
                                 declare
                                    S_Info : Sem_Info_Rec := Get_Sem (S, Spec);
                                 begin
                                    S_Info.Convention := T_Conv;
                                    Put_Sem (S, Spec, S_Info);
                                 end;
                              end if;
                           end;
                        end if;

                        -- RM 4.3.3(11), 8.5.4(7): For a default expression of a parameter in a
                        -- subprogram renaming, the applicable index constraint of an array
                        -- aggregate with 'others' comes from the RENAMED subprogram's formal
                        -- parameter subtype (not the renaming's own nominal subtype mark).
                        declare
                           function Agg_Has_Others (E : Node_Id) return Boolean is
                              ER : Node_Rec;
                           begin
                              if not Node_Valid (E) then
                                 return False;
                              end if;
                              ER := Get_Node (E);
                              if ER.Elem_Kind /= An_Expression then
                                 return False;
                              end if;
                              if ER.Expr_Kind = A_Parenthesized_Expression then
                                 return Agg_Has_Others (ER.C1);
                              end if;
                              if ER.Expr_Kind in
                                A_Positional_Array_Aggregate | A_Named_Array_Aggregate
                              then
                                 for AI in 1 .. List_Length (ER.L1) loop
                                    declare
                                       Assoc : constant Node_Id := List_Item (ER.L1, AI);
                                    begin
                                       if Node_Valid (Assoc) then
                                          for CI in 1 .. List_Length (Get_Node (Assoc).L1) loop
                                             declare
                                                Ch : constant Node_Id :=
                                                  List_Item (Get_Node (Assoc).L1, CI);
                                             begin
                                                if Node_Valid (Ch)
                                                  and then Get_Node (Ch).Def_Kind = An_Others_Choice
                                                then
                                                   return True;
                                                end if;
                                             end;
                                          end loop;
                                       end if;
                                    end;
                                 end loop;
                              end if;
                              return False;
                           end Agg_Has_Others;

                           T_Subp   : Node_Id := Target;
                           T_Params : Node_Vecs.Vector;
                           R_Idx    : Natural := 0;
                        begin
                           if Node_Valid (T_Subp)
                             and then Get_Node (T_Subp).Decl_Kind in
                               A_Procedure_Instantiation | A_Function_Instantiation
                             and then Node_Valid (Get_Node (T_Subp).Sem_Decl)
                           then
                              T_Subp := Get_Node (T_Subp).Sem_Decl;
                           end if;
                           if Node_Valid (T_Subp) and then Get_Node (T_Subp).Elem_Kind = A_Declaration then
                              declare
                                 TL : constant List_Slice := Get_Node (T_Subp).L2;
                              begin
                                 for TI in 1 .. List_Length (TL) loop
                                    declare
                                       TP  : constant Node_Id := List_Item (TL, TI);
                                       CNT : constant Natural :=
                                         (if Node_Valid (TP) then Natural'Max (1, List_Length (Get_Node (TP).L1))
                                          else 0);
                                    begin
                                       for K in 1 .. CNT loop
                                          T_Params.Append (Get_Node (TP).Sem_Type);
                                       end loop;
                                    end;
                                 end loop;
                              end;
                           end if;

                           for RI in 1 .. List_Length (Rec.L2) loop
                              declare
                                 RP  : constant Node_Id := List_Item (Rec.L2, RI);
                                 RPR : Node_Rec;
                                 CNT : Natural;
                              begin
                                 if Node_Valid (RP) then
                                    RPR := Get_Node (RP);
                                    CNT := Natural'Max (1, List_Length (RPR.L1));
                                    for K in 1 .. CNT loop
                                       R_Idx := R_Idx + 1;
                                       if Node_Valid (RPR.C2)
                                         and then Agg_Has_Others (RPR.C2)
                                         and then R_Idx <= Natural (T_Params.Length)
                                         and then Node_Valid (T_Params.Element (R_Idx))
                                         and then Is_Array (T_Params.Element (R_Idx))
                                         and then Is_Unconstrained (T_Params.Element (R_Idx))
                                       then
                                          Sem_Error
                                            (S, RPR.C2,
                                             "'others' choice in parameter default of subprogram renaming requires constrained target parameter subtype (RM 4.3.3(11), 8.5.4(7))");
                                          exit;
                                       end if;
                                    end loop;
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               elsif Node_Valid (Spec) then
                  Rec.Sem_Decl := Spec;
                  Set_Node (Decl, Rec);
               end if;

               if not Node_Valid (Spec) then
                  -- Reject explicit homograph subprogram spec in the same region
                  -- (Enter_Decl treats Spec -> Renaming as Is_Legal_Completion, which
                  -- is only valid for renaming-as-body in a declarative part, not in a package spec).
                  if Node_Valid (Def) then
                     declare
                        Existing : constant Node_Vecs.Vector :=
                          Lookup_Current_Scope (S, Simple_Name (Def));
                     begin
                        for E of Existing loop
                           declare
                              ED : constant Node_Id := Decl_Of_Def_Name (E);
                           begin
                              if Node_Valid (ED) and then ED /= Decl
                                and then not Get_Node (ED).Is_Part_Of_Implicit
                                and then Get_Node (ED).Decl_Kind in
                                  A_Procedure_Declaration | A_Function_Declaration
                                and then Profiles_Conform (S, ED, Decl, Conf_Type)
                              then
                                 Sem_Error
                                   (S, Def,
                                    "homograph subprogram renaming conflicts with earlier declaration (RM 8.3/8.5.4)");
                                 exit;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
                  if Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
                     Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
                  end if;
                  if In_Package_Spec_Scope (S) then
                     Register_Primitive_Op (S, Decl);
                  end if;
                  if Is_Func then
                     Synthesize_Implicit_Neq (S, Decl);
                  end if;
               end if;
            end;

         when A_Generic_Package_Renaming_Declaration |
              A_Generic_Procedure_Renaming_Declaration |
              A_Generic_Function_Renaming_Declaration =>
            if Node_Valid (Rec.C2) then
               declare
                  Cands : constant Node_Vecs.Vector := Resolve_Name_Candidates (S, Rec.C2);
                  Targ  : Node_Id := Nil_Node_Id;
               begin
                  for C of Cands loop
                     declare
                        CD : constant Node_Id := Decl_Of_Def_Name (C);
                     begin
                        if Node_Valid (CD) then
                           declare
                              CK : constant Declaration_Kinds := Get_Node (CD).Decl_Kind;
                           begin
                              if (Rec.Decl_Kind = A_Generic_Package_Renaming_Declaration
                                  and then CK in A_Generic_Package_Declaration |
                                                 A_Generic_Package_Renaming_Declaration)
                                or else (Rec.Decl_Kind = A_Generic_Procedure_Renaming_Declaration
                                         and then CK in A_Generic_Procedure_Declaration |
                                                        A_Generic_Procedure_Renaming_Declaration)
                                or else (Rec.Decl_Kind = A_Generic_Function_Renaming_Declaration
                                         and then CK in A_Generic_Function_Declaration |
                                                        A_Generic_Function_Renaming_Declaration)
                              then
                                 Targ := CD;
                                 declare
                                    CR : Node_Rec := Get_Node (Rec.C2);
                                 begin
                                    CR.Sem_Def  := C;
                                    CR.Sem_Decl := CD;
                                    Set_Node (Rec.C2, CR);
                                 end;
                                 exit;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;

                  -- RM 10.1.1(18-19), 8.5.5(4): A generic child of a generic package may
                  -- only be renamed within the declarative region of its parent generic
                  -- (or via an instance / formal package of that parent).
                  if Node_Valid (Targ) then
                     declare
                        Real_T : Node_Id := Targ;
                     begin
                        for Step in 1 .. 16 loop
                           exit when not Node_Valid (Real_T);
                           if Get_Node (Real_T).Decl_Kind in
                             A_Generic_Package_Renaming_Declaration
                             | A_Generic_Procedure_Renaming_Declaration
                             | A_Generic_Function_Renaming_Declaration
                             and then Node_Valid (Get_Node (Real_T).Sem_Decl)
                           then
                              Real_T := Get_Node (Real_T).Sem_Decl;
                           else
                              exit;
                           end if;
                        end loop;
                        if Node_Valid (Real_T) and then Unit_Valid (Get_Node (Real_T).Unit) then
                           declare
                              Par_U : constant Unit_Id := Get_Unit (Get_Node (Real_T).Unit).Parent_Unit;
                              Par_D : constant Node_Id :=
                                (if Unit_Valid (Par_U) then Get_Unit (Par_U).Unit_Decl else Nil_Node_Id);
                           begin
                              if Node_Valid (Par_D)
                                and then Get_Node (Par_D).Decl_Kind = A_Generic_Package_Declaration
                              then
                                 declare
                                    In_Par_Or_Inst : Boolean := False;
                                 begin
                                    -- Check if prefix in Rec.C2 is an instance or formal package
                                    if Get_Node (Rec.C2).Expr_Kind = A_Selected_Component
                                      and then Node_Valid (Get_Node (Rec.C2).C1)
                                    then
                                       for PC of Resolve_Name_Candidates (S, Get_Node (Rec.C2).C1) loop
                                          declare
                                             PD : constant Node_Id := Decl_Of_Def_Name (PC);
                                          begin
                                             if Node_Valid (PD)
                                               and then Get_Node (PD).Decl_Kind in
                                                 A_Package_Instantiation
                                                 | A_Formal_Package_Declaration
                                                 | A_Formal_Package_Declaration_With_Box
                                                 | A_Package_Renaming_Declaration
                                             then
                                                In_Par_Or_Inst := True;
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                    end if;
                                    if not In_Par_Or_Inst then
                                       for SI in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                                          declare
                                             Own : constant Node_Id := S.Scopes.Element (SI).Owner_Node;
                                          begin
                                             if Node_Valid (Own)
                                               and then (Own = Par_D
                                                         or else Get_Node (Own).Sem_Decl = Par_D)
                                             then
                                                In_Par_Or_Inst := True;
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                    end if;
                                    if not In_Par_Or_Inst then
                                       Sem_Error
                                         (S, Rec.C2,
                                          "generic child of generic package can only be renamed within its parent generic or via an instance of it (RM 10.1.1(18))");
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end if;

                  if not Node_Valid (Targ) then
                     Sem_Error
                       (S, Rec.C2,
                        "generic renaming must denote a generic unit of matching kind (RM 8.5.5)");
                  else
                     Rec.Sem_Decl := Targ;
                     Set_Node (Decl, Rec);
                  end if;
               end;
            end if;

            if Node_Valid (Def) and then not Already_In_Current_Scope (S, Def) then
               Enter_Decl (S, Def, Allow_Over => False, Check_Homo => True);
            end if;

         when others =>
            null;
      end case;
   end Analyze_Renaming_Decl;

   procedure Analyze_Rep_Clause (S : in out Sem_Context; Clause : Node_Id) is
      Rec : constant Node_Rec := Get_Node (Clause);

      function Resolve_Local_Entity
        (Name_Node : Node_Id;
         Ent_Def   : out Node_Id) return Node_Id
      is
         Cands     : Node_Vecs.Vector;
         Lookup_N  : Node_Id := Name_Node;
         Cur_Scope : Scope_Rec;
      begin
         Ent_Def := Nil_Node_Id;
         if not Node_Valid (Name_Node) or else S.Scopes.Is_Empty then
            return Nil_Node_Id;
         end if;

         -- RM 13.1(2): local_name in a representation clause must be a direct_name
         -- (or direct_name'Class for stream attributes), never an expanded name P.X.
         if Get_Node (Name_Node).Elem_Kind = An_Expression
           and then Get_Node (Name_Node).Expr_Kind = A_Selected_Component
         then
            Sem_Error
              (S, Name_Node,
               "representation clause requires a direct local name, not an expanded name (RM 13.1(2))");
            return Nil_Node_Id;
         end if;

         if Get_Node (Name_Node).Elem_Kind = An_Expression
           and then Get_Node (Name_Node).Expr_Kind = An_Attribute_Reference
           and then Get_Node (Name_Node).Attr_Kind = A_Class_Attribute
           and then Node_Valid (Get_Node (Name_Node).C1)
         then
            Lookup_N := Get_Node (Name_Node).C1;
            if Get_Node (Lookup_N).Expr_Kind = A_Selected_Component then
               Sem_Error
                 (S, Name_Node,
                  "representation clause requires a direct local name, not an expanded name (RM 13.1(2))");
               return Nil_Node_Id;
            end if;
         end if;

         -- RM 13.1(6): Entity must be declared in the immediately enclosing
         -- declarative_part, package_specification, task_definition, or protected_definition.
         Cur_Scope := S.Scopes.Last_Element;
         Cands := Lookup_Current_Scope (S, Simple_Name (Lookup_N));

         -- Package visible and private parts are the same package_specification (RM 13.1(6))
         if Cands.Is_Empty
           and then Cur_Scope.Kind = SK_Package_Priv
           and then S.Scopes.Last_Index > S.Scopes.First_Index
         then
            declare
               Vis_Sc : constant Scope_Rec := S.Scopes.Element (S.Scopes.Last_Index - 1);
               VPos   : Name_Nodes_Maps.Cursor;
            begin
               if Vis_Sc.Kind = SK_Package_Vis
                 and then Vis_Sc.Owner_Node = Cur_Scope.Owner_Node
               then
                  VPos := Vis_Sc.Decls.Find (Intern_Lower (Name_Text (Simple_Name (Lookup_N))));
                  if Name_Nodes_Maps.Has_Element (VPos) then
                     Cands := Name_Nodes_Maps.Element (VPos);
                  end if;
               end if;
            end;
         end if;

         if Cands.Is_Empty then
            Sem_Error
              (S, Name_Node,
               "entity '" & Name_Text (Simple_Name (Lookup_N))
               & "' must be declared in the same declarative part or specification for representation clause (RM 13.1(6))");
            return Nil_Node_Id;
         end if;
         declare
            Def  : constant Node_Id := Cands.First_Element;
            Decl : constant Node_Id := Decl_Of_Def_Name (Def);
            NR   : Node_Rec := Get_Node (Name_Node);
         begin
            -- RM 13.1(6), J.7.1(2): Inside a task body (or package body), a rep clause
            -- cannot apply to an entry/entity declared in the corresponding specification.
            if Node_Valid (Decl) then
               if Cur_Scope.Kind = SK_Task
                 and then Get_Node (Decl).Decl_Kind = An_Entry_Declaration
                 and then Node_Valid (Rec.Parent)
                 and then Get_Node (Rec.Parent).Elem_Kind = A_Declaration
                 and then Get_Node (Rec.Parent).Decl_Kind = A_Task_Body_Declaration
               then
                  Sem_Error
                    (S, Clause,
                     "address clause for an entry cannot appear in a task body (RM 13.1(6), J.7.1(2))");
                  return Nil_Node_Id;
               elsif Cur_Scope.Kind = SK_Package_Body
                 and then Node_Valid (Cur_Scope.Owner_Node)
                 and then Get_Node (Decl).Parent /= Cur_Scope.Owner_Node
                 and then not (Get_Node (Decl).Decl_Kind = An_Incomplete_Type_Declaration
                               and then Node_Valid (Get_Node (Decl).Sem_Body)
                               and then Get_Node (Get_Node (Decl).Sem_Body).Parent = Cur_Scope.Owner_Node)
               then
                  Sem_Error
                    (S, Clause,
                     "representation clause for entity declared in package specification cannot appear in package body (RM 13.1(6))");
                  return Nil_Node_Id;
               end if;
            end if;

            NR.Sem_Def  := Def;
            NR.Sem_Decl := Decl;
            Set_Node (Name_Node, NR);
            Ent_Def := Def;

            if Node_Valid (Decl) then
               case Get_Node (Decl).Decl_Kind is
                  when A_Formal_Type_Declaration | A_Formal_Object_Declaration |
                       A_Formal_Procedure_Declaration | A_Formal_Function_Declaration |
                       A_Formal_Package_Declaration | A_Formal_Package_Declaration_With_Box =>
                     Sem_Error
                       (S, Clause,
                        "representation clause is not allowed for a generic formal entity (RM 13.1(6))");
                     return Nil_Node_Id;

                  when A_Renaming_Declaration =>
                     Sem_Error
                       (S, Clause,
                        "representation clause is not allowed for a renaming declaration (RM 13.1(9.1))");
                     return Nil_Node_Id;

                  when An_Integer_Number_Declaration | A_Real_Number_Declaration =>
                     Sem_Error
                       (S, Clause,
                        "representation clause is not allowed for a named number (RM 13.3(11), J.7(1))");
                     return Nil_Node_Id;

                  when others =>
                     null;
               end case;
            end if;
            return Decl;
         end;
      end Resolve_Local_Entity;

      function Is_Entity_Frozen (Ent_Decl, Ent_Def : Node_Id) return Boolean is
      begin
         if not Node_Valid (Ent_Decl) then
            return False;
         end if;
         if Get_Node (Ent_Decl).Is_Frozen then
            return True;
         end if;
         if Node_Valid (Ent_Def) and then Get_Node (Ent_Def).Is_Frozen then
            return True;
         end if;
         if Get_Node (Ent_Decl).Decl_Kind in
           An_Ordinary_Type_Declaration | A_Subtype_Declaration |
           A_Private_Type_Declaration | A_Private_Extension_Declaration |
           A_Task_Type_Declaration | A_Protected_Type_Declaration
         then
            declare
               Full : constant Node_Id := Full_Type_Decl (Ent_Decl);
            begin
               return Node_Valid (Full) and then Get_Node (Full).Is_Frozen;
            end;
         end if;
         return False;
      end Is_Entity_Frozen;

      function Is_Uncompleted_Partial_Type (Ent_Decl : Node_Id) return Boolean is
      begin
         return Node_Valid (Ent_Decl)
           and then Get_Node (Ent_Decl).Decl_Kind in
             An_Incomplete_Type_Declaration | A_Private_Type_Declaration |
             A_Private_Extension_Declaration
           and then not Node_Valid (Get_Node (Ent_Decl).Sem_Body);
      end Is_Uncompleted_Partial_Type;

      function Is_Untagged_Derived_With_Primitives (Ent_Decl : Node_Id) return Boolean is
         FT : constant Node_Id := Full_Type_Decl (Ent_Decl);
      begin
         if not Node_Valid (FT)
           or else Get_Node (FT).Decl_Kind /= An_Ordinary_Type_Declaration
           or else Is_Tagged (FT)
           or else not Node_Valid (Get_Node (FT).C2)
           or else Get_Node (Get_Node (FT).C2).Type_Kind /= A_Derived_Type_Definition
         then
            return False;
         end if;
         declare
            VR : constant Node_Rec := Get_Node (Get_Node (FT).C2);
         begin
            for I in 1 .. List_Length (VR.L4) loop
               declare
                  Op : constant Node_Id := List_Item (VR.L4, I);
               begin
                  if Node_Valid (Op) and then not Get_Node (Op).Is_Predefined then
                     return True;
                  end if;
               end;
            end loop;
            if Node_Valid (VR.Sem_Type) and then Is_By_Reference (S, VR.Sem_Type) then
               return True;
            end if;
         end;
         return False;
      end Is_Untagged_Derived_With_Primitives;

      function Check_Type_Rep_Legality
        (Ent_Decl        : Node_Id;
         Is_Type_Related : Boolean) return Boolean
      is
      begin
         if Get_Node (Ent_Decl).Decl_Kind = A_Subtype_Declaration then
            Sem_Error
              (S, Clause,
               "representation clause applies only to a first subtype, not a non-first subtype (RM 13.1(9), 13.3)");
            return False;
         end if;
         if Is_Uncompleted_Partial_Type (Ent_Decl) then
            Sem_Error
              (S, Clause,
               "representation clause cannot appear before type is completely defined (RM 13.1(6))");
            return False;
         end if;
         if Is_Type_Related and then Is_Untagged_Derived_With_Primitives (Ent_Decl) then
            Sem_Error
              (S, Clause,
               "type-related representation clause is not allowed for untagged derived type with user-defined primitive subprograms or by-reference parent (RM 13.1(10))");
            return False;
         end if;
         return True;
      end Check_Type_Rep_Legality;

      procedure Recheck_Explicit_Size (Ent_Decl : Node_Id; Msg : String) is
      begin
         if Has_Explicit_Size (S, Ent_Decl) then
            declare
               Spec_Bits : constant Integer_64 := Explicit_Size_Bits (S, Ent_Decl);
               Min_B     : constant Integer_64 := Min_Type_Size_Bits (S, Ent_Decl);
            begin
               if Min_B > 0 and then Min_B > Spec_Bits then
                  Sem_Error (S, Clause, Msg);
               end if;
            end;
         end if;
      end Recheck_Explicit_Size;

      procedure Put_Entity_And_Full_Sem (Ent_Decl : Node_Id; Info : Sem_Info_Rec) is
         FT : constant Node_Id := Full_Type_Decl (Ent_Decl);
      begin
         Put_Sem (S, Ent_Decl, Info);
         if Node_Valid (FT) and then FT /= Ent_Decl then
            Put_Sem (S, FT, Info);
         end if;
      end Put_Entity_And_Full_Sem;
   begin
      if Rec.Elem_Kind /= A_Clause or else Rec.Clause_Kind /= A_Representation_Clause then
         return;
      end if;

      case Rec.Rep_Clause_Kind is
         when An_Attribute_Definition_Clause =>
            if not Node_Valid (Rec.C1)
              or else Get_Node (Rec.C1).Expr_Kind /= An_Attribute_Reference
            then
               return;
            end if;
            declare
               Attr_Node      : constant Node_Id  := Rec.C1;
               AR             : constant Node_Rec := Get_Node (Attr_Node);
               Is_Class_Attr  : constant Boolean  :=
                 Node_Valid (AR.C1)
                 and then Get_Node (AR.C1).Elem_Kind = An_Expression
                 and then Get_Node (AR.C1).Expr_Kind = An_Attribute_Reference
                 and then Get_Node (AR.C1).Attr_Kind = A_Class_Attribute;
               Ent_Def        : Node_Id := Nil_Node_Id;
               Ent_Decl       : constant Node_Id  := Resolve_Local_Entity (AR.C1, Ent_Def);
               Attr_Name      : constant String   :=
                 (if Node_Valid (AR.C2)
                  then To_Lower (Name_Text (Get_Node (AR.C2).Name))
                  else "");
               Already_Frozen : Boolean;
               Info           : Sem_Info_Rec;
               Def_Info       : Sem_Info_Rec;
               Is_Obj         : Boolean;
            begin
               if not Node_Valid (Ent_Decl) then
                  return;
               end if;
               Already_Frozen := Is_Entity_Frozen (Ent_Decl, Ent_Def);
               if Already_Frozen then
                  Sem_Error
                    (S, Clause,
                     "representation clause cannot appear after entity is frozen (RM 13.1(9))");
               end if;
               if Is_Class_Attr
                 and then Attr_Name /= "read" and then Attr_Name /= "write"
                 and then Attr_Name /= "input" and then Attr_Name /= "output"
               then
                  Sem_Error
                    (S, AR.C1,
                     "'Class prefix in attribute definition clause is only allowed for stream attributes (RM 13.1(2), 13.13.2)");
                  return;
               end if;
               Is_Obj   := Get_Node (Ent_Decl).Decl_Kind in
                 A_Variable_Declaration | A_Constant_Declaration;
               Info     := Get_Sem (S, Ent_Decl);
               Def_Info := (if Node_Valid (Ent_Def) then Get_Sem (S, Ent_Def) else Info);

               if Attr_Name = "size" then
                  if not Is_Obj and then not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => False) then
                     return;
                  end if;
                  if Def_Info.Has_Size then
                     Sem_Error (S, Clause, "duplicate 'Size representation clause (RM 13.1(10))");
                  end if;
                  declare
                     V : constant Big_Int := Require_Static_Int (S, Rec.C2, "'Size");
                  begin
                     if Is_Neg (V) or else not Fits_I64 (V) then
                        Sem_Error
                          (S, Rec.C2,
                           "'Size value must be a non-negative 64-bit integer (RM 13.3)");
                     else
                        declare
                           Bits     : constant Integer_64 := To_I64 (V);
                           Size_T   : constant Node_Id :=
                             (if Is_Obj then Get_Node (Ent_Decl).Sem_Type else Ent_Decl);
                           Min_Bits : constant Integer_64 :=
                             Min_Type_Size_Bits (S, Size_T, Respect_Own_Size => Is_Obj);
                        begin
                           if Min_Bits > 0 and then Bits < Min_Bits then
                              Sem_Error
                                (S, Rec.C2,
                                 "'Size value is smaller than minimum bits required for type (RM 13.3(55))");
                           else
                              Info.Has_Size      := True;
                              Info.Size_Bits     := Bits;
                              Def_Info.Has_Size  := True;
                              Def_Info.Size_Bits := Bits;
                           end if;
                        end;
                     end if;
                  end;

               elsif Attr_Name = "alignment" then
                  if not Is_Obj and then not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => False) then
                     return;
                  end if;
                  if Def_Info.Has_Align then
                     Sem_Error (S, Clause, "duplicate 'Alignment representation clause (RM 13.1(10))");
                  end if;
                  declare
                     V : constant Big_Int := Require_Static_Int (S, Rec.C2, "'Alignment");
                  begin
                     if Is_Neg (V) or else not Fits_I64 (V) then
                        Sem_Error
                          (S, Rec.C2,
                           "'Alignment value must be a non-negative 64-bit integer (RM 13.3)");
                     else
                        declare
                           A64 : constant Integer_64 := To_I64 (V);
                        begin
                           if A64 > 0 and then not Is_Power_Of_Two (A64) then
                              Sem_Error
                                (S, Rec.C2,
                                 "'Alignment value must be a power of 2 (RM 13.3(26))");
                           else
                              Info.Has_Align       := True;
                              Info.Align_Bytes     := A64;
                              Def_Info.Has_Align   := True;
                              Def_Info.Align_Bytes := A64;
                           end if;
                        end;
                     end if;
                  end;

               elsif Attr_Name = "component_size" then
                  if not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                     return;
                  end if;
                  if Def_Info.Has_Comp_Size then
                     Sem_Error
                       (S, Clause,
                        "duplicate 'Component_Size representation clause (RM 13.1(10))");
                  end if;
                  if not Is_Array (Ent_Decl) then
                     Sem_Error (S, AR.C1, "'Component_Size applies only to array types (RM 13.3)");
                  else
                     declare
                        V : constant Big_Int :=
                          Require_Static_Int (S, Rec.C2, "'Component_Size");
                     begin
                        if Is_Neg (V) or else not Fits_I64 (V) then
                           Sem_Error
                             (S, Rec.C2,
                              "'Component_Size must be a non-negative 64-bit integer (RM 13.3)");
                        else
                           declare
                              Bits     : constant Integer_64 := To_I64 (V);
                              Min_Bits : constant Integer_64 :=
                                Min_Type_Size_Bits
                                  (S, Array_Component_Type (Ent_Decl), Respect_Own_Size => True);
                           begin
                              if Min_Bits > 0 and then Bits < Min_Bits then
                                 Sem_Error
                                   (S, Rec.C2,
                                    "'Component_Size is smaller than minimum bits required for component type (RM 13.3)");
                              else
                                 Info.Has_Comp_Size      := True;
                                 Info.Comp_Size_Bits     := Bits;
                                 Def_Info.Has_Comp_Size  := True;
                                 Def_Info.Comp_Size_Bits := Bits;
                                 Put_Entity_And_Full_Sem (Ent_Decl, Info);
                                 Recheck_Explicit_Size
                                   (Ent_Decl,
                                    "array 'Component_Size exceeds previously specified 'Size (RM 13.3(55))");
                              end if;
                           end;
                        end if;
                     end;
                  end if;

               elsif Attr_Name = "small" then
                  if not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                     return;
                  end if;
                  if Def_Info.Has_Small then
                     Sem_Error
                       (S, Clause,
                        "duplicate 'Small representation clause (RM 13.1(10))");
                  end if;
                  if not Is_Fixed_Point (Ent_Decl) then
                     Sem_Error (S, AR.C1, "'Small applies only to fixed-point types (RM 13.3)");
                  elsif Is_Decimal_Fixed (S, Ent_Decl) then
                     Sem_Error
                       (S, AR.C1,
                        "'Small cannot be specified for a decimal fixed-point type (RM 13.3(50))");
                  else
                     declare
                        R : constant Univ_Real := Require_Static_Real (S, Rec.C2, "'Small");
                     begin
                        if R <= Real_Zero then
                           Sem_Error (S, Rec.C2, "'Small must be positive (RM 13.3)");
                        elsif Info.Has_Delta and then R > Info.Delta_Val then
                           Sem_Error (S, Rec.C2, "'Small cannot exceed type's delta (RM 13.3(51))");
                        else
                           Info.Has_Small     := True;
                           Info.Small_Val     := R;
                           Def_Info.Has_Small := True;
                           Def_Info.Small_Val := R;
                           Put_Entity_And_Full_Sem (Ent_Decl, Info);
                           Recheck_Explicit_Size
                             (Ent_Decl,
                              "fixed-point type with specified 'Small does not fit in specified 'Size (RM 13.3(55))");
                        end if;
                     end;
                  end if;

               elsif Attr_Name = "storage_size" then
                  if not Is_Obj and then not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                     return;
                  end if;
                  if Def_Info.Has_Storage_Sz then
                     Sem_Error
                       (S, Clause,
                        "duplicate 'Storage_Size representation clause (RM 13.1(10))");
                  end if;
                  if Def_Info.Has_Storage_Pool or else Info.Has_Storage_Pool then
                     Sem_Error
                       (S, Clause,
                        "'Storage_Size and 'Storage_Pool cannot both be specified for the same access type (RM 13.11(15))");
                  end if;
                  -- RM 13.3(61): 'Storage_Size cannot be specified for a derived access type
                  if Is_Access (Ent_Decl) then
                     declare
                        FT : constant Node_Id := Full_Type_Decl (Ent_Decl);
                     begin
                        if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2)
                          and then Get_Node (Get_Node (FT).C2).Type_Kind = A_Derived_Type_Definition
                        then
                           Sem_Error
                             (S, Clause,
                              "'Storage_Size cannot be specified for a derived access type (RM 13.3(61))");
                        end if;
                     end;
                  end if;
                  declare
                     T : constant Node_Id :=
                       Resolve_Expr
                         (S, Rec.C2,
                          Expected_T => S.Std.Root_Int_Decl,
                          Any_Class  => True);
                  begin
                     if Node_Valid (T)
                       and then not Is_Integer (T)
                       and then not Is_Universal_Int (S, T)
                     then
                        Sem_Error (S, Rec.C2, "'Storage_Size expression must be an integer type");
                     end if;
                     Info.Has_Storage_Sz      := True;
                     Info.Storage_Sz_Expr     := Rec.C2;
                     Def_Info.Has_Storage_Sz  := True;
                     Def_Info.Storage_Sz_Expr := Rec.C2;
                  end;

               elsif Attr_Name = "address" then
                  if Def_Info.Has_Address then
                     Sem_Error (S, Clause, "duplicate 'Address representation clause (RM 13.1(10))");
                  end if;
                  declare
                     Ignored : constant Node_Id :=
                       Resolve_Expr (S, Rec.C2, Expected_T => S.Std.System_Address);
                     pragma Unreferenced (Ignored);
                  begin
                     Info.Has_Address      := True;
                     Info.Address_Expr     := Rec.C2;
                     Def_Info.Has_Address  := True;
                     Def_Info.Address_Expr := Rec.C2;
                  end;

               elsif Attr_Name = "external_tag" then
                  if Get_Node (Ent_Decl).Decl_Kind = A_Subtype_Declaration then
                     Sem_Error
                       (S, Clause,
                        "'External_Tag applies only to a first subtype (RM 13.3(75))");
                     return;
                  end if;
                  if not Is_Tagged (Ent_Decl) then
                     Sem_Error
                       (S, AR.C1,
                        "'External_Tag applies only to a tagged first subtype (RM 13.3(75))");
                  end if;
                  if Def_Info.Has_Ext_Tag then
                     Sem_Error
                       (S, Clause,
                        "duplicate 'External_Tag representation clause (RM 13.1(10))");
                  end if;
                  declare
                     Expr_T : constant Node_Id :=
                       Resolve_Expr (S, Rec.C2, Expected_T => S.Std.String_Decl);
                     SV     : constant Static_Val := Eval_Static (S, Rec.C2);
                  begin
                     Info.Has_Ext_Tag     := True;
                     Def_Info.Has_Ext_Tag := True;
                     if Node_Valid (Expr_T)
                       and then not Types_Match (S, Expr_T, S.Std.String_Decl)
                     then
                        Sem_Error
                          (S, Rec.C2,
                           "'External_Tag expression must be of type Standard.String (RM 13.3(75))");
                     elsif SV.Kind /= SV_String then
                        Sem_Error
                          (S, Rec.C2,
                           "'External_Tag expression must be a static string expression (RM 13.3(75))");
                     else
                        Info.Ext_Tag_Str     := SV.Str_Val;
                        Def_Info.Ext_Tag_Str := SV.Str_Val;
                     end if;
                  end;

               elsif Attr_Name = "read" or else Attr_Name = "write"
                 or else Attr_Name = "input" or else Attr_Name = "output"
               then
                  if Is_Class_Attr and then not Is_Tagged (Ent_Decl) then
                     Sem_Error
                       (S, AR.C1,
                        "'Class stream attribute requires a tagged type (RM 13.13.2)");
                  end if;
                  -- RM 13.13.2(36): Disambiguate overloaded stream subprograms by profile
                  -- (for Read/Write/Output: 2nd param matches Ent_Decl/T'Class; for Input: return type matches).
                  declare
                     Cands     : constant Node_Vecs.Vector :=
                       Resolve_Name_Candidates (S, Rec.C2);
                     Win_Def   : Node_Id := Nil_Node_Id;
                     Subp      : Node_Id := Nil_Node_Id;
                     Want_Func : constant Boolean := (Attr_Name = "input");
                     Target_B  : constant Node_Id := Base_Type_Decl (Ent_Decl);
                  begin
                     for C of Cands loop
                        declare
                           CD : constant Node_Id := Decl_Of_Def_Name (C);
                        begin
                           if Node_Valid (CD) then
                              declare
                                 CDR : constant Node_Rec := Get_Node (CD);
                              begin
                                 if Want_Func
                                   and then CDR.Decl_Kind in
                                     A_Function_Declaration | A_Function_Body_Declaration
                                     | A_Function_Renaming_Declaration | A_Function_Instantiation
                                 then
                                    declare
                                       RT : constant Node_Id :=
                                         (if CDR.Decl_Kind = A_Function_Instantiation
                                            and then Node_Valid (CDR.Sem_Decl)
                                          then Get_Node (CDR.Sem_Decl).Sem_Type
                                          else CDR.Sem_Type);
                                    begin
                                       if Node_Valid (RT)
                                         and then Is_Class_Wide (RT) = Is_Class_Attr
                                         and then Base_Type_Decl (Specific_Type_Of (RT)) = Target_B
                                       then
                                          Win_Def := C;
                                          Subp    := CD;
                                          exit;
                                       end if;
                                    end;
                                 elsif not Want_Func
                                   and then CDR.Decl_Kind in
                                     A_Procedure_Declaration | A_Procedure_Body_Declaration
                                     | A_Procedure_Renaming_Declaration | A_Procedure_Instantiation
                                 then
                                    declare
                                       PL : constant List_Slice :=
                                         (if CDR.Decl_Kind = A_Procedure_Instantiation
                                            and then Node_Valid (CDR.Sem_Decl)
                                          then Get_Node (CDR.Sem_Decl).L2
                                          else CDR.L2);
                                       P_Cnt : Natural := 0;
                                       P2_T  : Node_Id := Nil_Node_Id;
                                    begin
                                       for PI in 1 .. List_Length (PL) loop
                                          declare
                                             PN : constant Node_Id := List_Item (PL, PI);
                                             N_Cnt : constant Natural :=
                                               Natural'Max (1, List_Length (Get_Node (PN).L1));
                                          begin
                                             for PJ in 1 .. N_Cnt loop
                                                P_Cnt := P_Cnt + 1;
                                                if P_Cnt = 2 then
                                                   P2_T := Get_Node (PN).Sem_Type;
                                                end if;
                                             end loop;
                                          end;
                                       end loop;
                                       if P_Cnt = 2 and then Node_Valid (P2_T)
                                         and then Is_Class_Wide (P2_T) = Is_Class_Attr
                                         and then Base_Type_Decl (Specific_Type_Of (P2_T)) = Target_B
                                       then
                                          Win_Def := C;
                                          Subp    := CD;
                                          exit;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;

                     if Node_Valid (Subp) then
                        declare
                           CR2 : Node_Rec := Get_Node (Rec.C2);
                        begin
                           CR2.Sem_Def  := Win_Def;
                           CR2.Sem_Decl := Subp;
                           Set_Node (Rec.C2, CR2);
                        end;
                     else
                        declare
                           Ignored : constant Node_Id :=
                             Resolve_Name (S, Rec.C2, Allow_Subp => True);
                           pragma Unreferenced (Ignored);
                        begin
                           Subp := Get_Node (Rec.C2).Sem_Decl;
                           if not Node_Valid (Subp)
                             and then Node_Valid (Get_Node (Rec.C2).Sem_Def)
                           then
                              Subp := Decl_Of_Def_Name (Get_Node (Rec.C2).Sem_Def);
                           end if;
                        end;
                     end if;
                     if Is_Class_Attr then
                        if Attr_Name = "read" then
                           if Node_Valid (Info.CW_Stream_Read) then
                              Sem_Error (S, Clause, "duplicate 'Class'Read attribute clause (RM 13.1(10))");
                           end if;
                           Info.CW_Stream_Read := Subp;
                        elsif Attr_Name = "write" then
                           if Node_Valid (Info.CW_Stream_Write) then
                              Sem_Error (S, Clause, "duplicate 'Class'Write attribute clause (RM 13.1(10))");
                           end if;
                           Info.CW_Stream_Write := Subp;
                        elsif Attr_Name = "input" then
                           if Node_Valid (Info.CW_Stream_Input) then
                              Sem_Error (S, Clause, "duplicate 'Class'Input attribute clause (RM 13.1(10))");
                           end if;
                           Info.CW_Stream_Input := Subp;
                        else
                           if Node_Valid (Info.CW_Stream_Output) then
                              Sem_Error (S, Clause, "duplicate 'Class'Output attribute clause (RM 13.1(10))");
                           end if;
                           Info.CW_Stream_Output := Subp;
                        end if;
                     else
                        if Attr_Name = "read" then
                           if Node_Valid (Info.Stream_Read) then
                              Sem_Error (S, Clause, "duplicate 'Read attribute clause (RM 13.1(10))");
                           end if;
                           Info.Stream_Read := Subp;
                        elsif Attr_Name = "write" then
                           if Node_Valid (Info.Stream_Write) then
                              Sem_Error (S, Clause, "duplicate 'Write attribute clause (RM 13.1(10))");
                           end if;
                           Info.Stream_Write := Subp;
                        elsif Attr_Name = "input" then
                           if Node_Valid (Info.Stream_Input) then
                              Sem_Error (S, Clause, "duplicate 'Input attribute clause (RM 13.1(10))");
                           end if;
                           Info.Stream_Input := Subp;
                        else
                           if Node_Valid (Info.Stream_Output) then
                              Sem_Error (S, Clause, "duplicate 'Output attribute clause (RM 13.1(10))");
                           end if;
                           Info.Stream_Output := Subp;
                        end if;
                     end if;
                  end;

               elsif Attr_Name = "storage_pool" then
                  if not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                     return;
                  end if;
                  if Def_Info.Has_Storage_Pool or else Info.Has_Storage_Pool then
                     Sem_Error
                       (S, Clause,
                        "duplicate 'Storage_Pool representation clause (RM 13.1(10))");
                  end if;
                  if Def_Info.Has_Storage_Sz or else Info.Has_Storage_Sz then
                     Sem_Error
                       (S, Clause,
                        "'Storage_Pool and 'Storage_Size cannot both be specified for the same access type (RM 13.11(15))");
                  end if;
                  declare
                     FT : constant Node_Id := Full_Type_Decl (Ent_Decl);
                  begin
                     if not Is_Access_To_Object (Ent_Decl)
                       or else Is_General_Access (Ent_Decl)
                       or else Is_Access_Constant (Ent_Decl)
                     then
                        Sem_Error
                          (S, AR.C1,
                           "'Storage_Pool applies only to a pool-specific access-to-object type (RM 13.11(15))");
                     elsif Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2)
                       and then Get_Node (Get_Node (FT).C2).Type_Kind = A_Derived_Type_Definition
                     then
                        Sem_Error
                          (S, Clause,
                           "'Storage_Pool cannot be specified for a derived access type (RM 13.11(15))");
                     end if;
                  end;
                  if Node_Valid (Rec.C2) then
                     declare
                        SP_U   : Unit_Id :=
                          Find_Unit (S.Ctx, "System.Storage_Pools", Want_Body => False);
                        RSP    : Node_Id := Nil_Node_Id;
                        RSP_CW : Node_Id := Nil_Node_Id;
                        Pool_T : Node_Id := Nil_Node_Id;
                     begin
                        if not Unit_Valid (SP_U) then
                           SP_U := Ensure_Library_Unit (S, "System.Storage_Pools", Want_Body => False);
                        end if;
                        if Unit_Valid (SP_U) and then Node_Valid (Get_Unit (SP_U).Unit_Decl) then
                           for C of Lookup_Selected
                             (S, Get_Unit (SP_U).Unit_Decl, Intern_Lower ("root_storage_pool"))
                           loop
                              declare
                                 CD : constant Node_Id := Decl_Of_Def_Name (C);
                              begin
                                 if Node_Valid (CD) and then Is_Tagged (CD) then
                                    RSP := CD;
                                    exit;
                                 end if;
                              end;
                           end loop;
                        end if;
                        if Node_Valid (RSP) then
                           RSP_CW := Make_Class_Wide_Type (S, RSP);
                        end if;
                        Pool_T := Resolve_Expr (S, Rec.C2, Expected_T => RSP_CW);
                        if Node_Valid (RSP_CW) and then Node_Valid (Pool_T)
                          and then not Types_Match (S, Pool_T, RSP_CW)
                        then
                           Sem_Error
                             (S, Rec.C2,
                              "'Storage_Pool expression must be of type System.Storage_Pools.Root_Storage_Pool'Class (RM 13.11(15))");
                        end if;
                     end;
                  end if;
                  Info.Has_Storage_Pool     := True;
                  Def_Info.Has_Storage_Pool := True;

               elsif Attr_Name = "bit_order" then
                  if not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                     return;
                  end if;
                  if not Is_Record (Ent_Decl) then
                     Sem_Error
                       (S, AR.C1,
                        "'Bit_Order applies only to a record first subtype (RM 13.5.3(4))");
                  end if;
                  if Def_Info.Has_Bit_Order or else Info.Has_Bit_Order then
                     Sem_Error
                       (S, Clause,
                        "duplicate 'Bit_Order representation clause (RM 13.1(10))");
                  end if;
                  if Node_Valid (Rec.C2) then
                     declare
                        Sys_U  : Unit_Id := Find_Unit (S.Ctx, "System", Want_Body => False);
                        BO_T   : Node_Id := Nil_Node_Id;
                        Expr_T : Node_Id := Nil_Node_Id;
                        SV     : Static_Val;
                     begin
                        if not Unit_Valid (Sys_U) then
                           Sys_U := Ensure_Library_Unit (S, "System", Want_Body => False);
                        end if;
                        if Unit_Valid (Sys_U) and then Node_Valid (Get_Unit (Sys_U).Unit_Decl) then
                           for C of Lookup_Selected
                             (S, Get_Unit (Sys_U).Unit_Decl, Intern_Lower ("bit_order"))
                           loop
                              declare
                                 CD : constant Node_Id := Decl_Of_Def_Name (C);
                              begin
                                 if Node_Valid (CD) and then Is_Enumeration (CD) then
                                    BO_T := CD;
                                    exit;
                                 end if;
                              end;
                           end loop;
                        end if;
                        Expr_T := Resolve_Expr (S, Rec.C2, Expected_T => BO_T);
                        SV     := Eval_Static (S, Rec.C2);
                        if Node_Valid (BO_T) and then Node_Valid (Expr_T)
                          and then not Types_Match (S, Expr_T, BO_T)
                        then
                           Sem_Error
                             (S, Rec.C2,
                              "'Bit_Order expression must be of type System.Bit_Order (RM 13.5.3(4))");
                        elsif SV.Kind /= SV_Enum then
                           Sem_Error
                             (S, Rec.C2,
                              "'Bit_Order expression must be static (RM 13.5.3(4))");
                        else
                           Info.Has_Bit_Order     := True;
                           Info.Bit_Order_Val     := SV.Enum_Pos;
                           Def_Info.Has_Bit_Order := True;
                           Def_Info.Bit_Order_Val := SV.Enum_Pos;
                        end if;
                     end;
                  end if;

               else
                  Sem_Error
                    (S, Attr_Node,
                     "attribute '" & Attr_Name
                     & "' cannot be specified in an attribute definition clause (RM 13.3(5))");
               end if;

               -- RM 13.14(4): A representation clause expression freezes entities it references
               -- before the clause itself; reject if evaluating Rec.C2 froze the target entity.
               if not Already_Frozen
                 and then (Attr_Name = "size" or else Attr_Name = "alignment"
                           or else Attr_Name = "component_size" or else Attr_Name = "small"
                           or else Attr_Name = "storage_size" or else Attr_Name = "address"
                           or else Attr_Name = "storage_pool" or else Attr_Name = "bit_order")
                 and then Is_Entity_Frozen (Ent_Decl, Ent_Def)
               then
                  Sem_Error
                    (S, Clause,
                     "representation clause expression freezes the entity it specifies (RM 13.14(4))");
               end if;

               Put_Entity_And_Full_Sem (Ent_Decl, Info);
               if Node_Valid (Ent_Def) then
                  Put_Sem (S, Ent_Def, Def_Info);
               end if;
            end;

         when An_Enumeration_Representation_Clause =>
            declare
               Ent_Def  : Node_Id := Nil_Node_Id;
               Ent_Decl : constant Node_Id := Resolve_Local_Entity (Rec.C1, Ent_Def);
            begin
               if not Node_Valid (Ent_Decl) then
                  return;
               end if;
               if Is_Entity_Frozen (Ent_Decl, Ent_Def) then
                  Sem_Error
                    (S, Clause,
                     "enumeration representation clause cannot appear after type is frozen (RM 13.1(9))");
               end if;
               if not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                  return;
               end if;
               if not Is_Enumeration (Ent_Decl) then
                  Sem_Error
                    (S, Rec.C1,
                     "enumeration representation clause applies only to an enumeration type (RM 13.4)");
                  return;
               end if;

               declare
                  Full_T       : constant Node_Id := Full_Type_Decl (Ent_Decl);
                  Root_T       : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Ent_Decl));
                  Is_Root_Enum : constant Boolean := (Full_T = Root_T);
                  View         : constant Node_Id :=
                    (if Node_Valid (Root_T) then Get_Node (Root_T).C2 else Nil_Node_Id);
                  Lits         : constant List_Slice :=
                    (if Node_Valid (View) then Get_Node (View).L1 else Empty_Slice);
                  Count        : constant Natural := List_Length (Lits);
                  Agg          : constant Node_Id := Rec.C2;
               begin
                  if Count = 0 or else not Node_Valid (Agg) then
                     return;
                  end if;

                  -- Check for duplicate enumeration representation clause on Ent_Decl itself (RM 13.1(10))
                  if Has_Sem (Ent_Decl) and then Get_Sem (S, Ent_Decl).Has_Enum_Rep then
                     Sem_Error
                       (S, Clause,
                        "duplicate enumeration representation clause (RM 13.1(10))");
                  end if;

                  declare
                     Codes    : array (1 .. Count) of Big_Int := (others => Zero);
                     Has_Code : array (1 .. Count) of Boolean := (others => False);
                     Exprs    : array (1 .. Count) of Node_Id := (others => Nil_Node_Id);
                     Assocs   : constant List_Slice := Get_Node (Agg).L1;
                     Pos_Idx  : Natural := 0;

                     function Find_Lit_Index (Lit_Expr : Node_Id) return Natural is
                        CNm : constant Name_Id := Simple_Name (Lit_Expr);
                     begin
                        if not Node_Valid (Lit_Expr) then
                           return 0;
                        end if;
                        for K in 1 .. Count loop
                           declare
                              LD : constant Node_Id := First_Def_Name (List_Item (Lits, K));
                           begin
                              if Node_Valid (LD) and then Same_Name (Get_Node (LD).Name, CNm) then
                                 declare
                                    LR : Node_Rec := Get_Node (Lit_Expr);
                                 begin
                                    LR.Sem_Def  := LD;
                                    LR.Sem_Decl := List_Item (Lits, K);
                                    LR.Sem_Type := Ent_Decl;
                                    if LR.Expr_Kind = An_Identifier then
                                       LR.Expr_Kind := An_Enumeration_Literal;
                                    end if;
                                    Set_Node (Lit_Expr, LR);
                                 end;
                                 return K;
                              end if;
                           end;
                        end loop;
                        return 0;
                     end Find_Lit_Index;

                     procedure Assign_Lit_Range (Lo_N, Hi_N, Err_N, Val_N : Node_Id; Val : Big_Int) is
                        Lo_K : constant Natural := Find_Lit_Index (Lo_N);
                        Hi_K : constant Natural := Find_Lit_Index (Hi_N);
                     begin
                        if Lo_K = 0 or else Hi_K = 0 then
                           Sem_Error
                             (S, Err_N,
                              "choice range bound does not match any enumeration literal (RM 13.4)");
                        elsif Lo_K <= Hi_K then
                           for K in Lo_K .. Hi_K loop
                              if Has_Code (K) then
                                 Sem_Error
                                   (S, Err_N,
                                    "duplicate choice in enumeration representation clause (RM 13.4)");
                              else
                                 Codes (K)    := Val;
                                 Has_Code (K) := True;
                                 Exprs (K)    := Val_N;
                              end if;
                           end loop;
                        end if;
                     end Assign_Lit_Range;
                  begin
                     for I in 1 .. List_Length (Assocs) loop
                        declare
                           AN  : constant Node_Id  := List_Item (Assocs, I);
                           AR  : constant Node_Rec := Get_Node (AN);
                           Val : constant Big_Int  :=
                             Require_Static_Int (S, AR.C2, "enumeration representation code");
                        begin
                           if List_Length (AR.L1) = 0 then
                              Pos_Idx := Pos_Idx + 1;
                              if Pos_Idx <= Count then
                                 Codes (Pos_Idx)    := Val;
                                 Has_Code (Pos_Idx) := True;
                                 Exprs (Pos_Idx)    := AR.C2;
                              else
                                 Sem_Error
                                   (S, AN,
                                    "too many values in enumeration representation clause (RM 13.4)");
                              end if;
                           else
                              for J in 1 .. List_Length (AR.L1) loop
                                 declare
                                    Ch  : constant Node_Id  := List_Item (AR.L1, J);
                                    ChR : constant Node_Rec := Get_Node (Ch);
                                 begin
                                    if ChR.Elem_Kind = A_Definition
                                      and then ChR.Def_Kind = An_Others_Choice
                                    then
                                       for K in 1 .. Count loop
                                          if not Has_Code (K) then
                                             Codes (K)    := Val;
                                             Has_Code (K) := True;
                                             Exprs (K)    := AR.C2;
                                          end if;
                                       end loop;
                                    elsif ChR.Elem_Kind = A_Definition
                                      and then ((ChR.Def_Kind = A_Constraint
                                                 and then ChR.Constraint_Kind =
                                                   A_Simple_Expression_Range)
                                                or else (ChR.Def_Kind in
                                                           A_Discrete_Range |
                                                           A_Discrete_Subtype_Definition
                                                         and then ChR.Disc_Range_Kind =
                                                           A_Discrete_Simple_Expression_Range))
                                    then
                                       Assign_Lit_Range (ChR.C1, ChR.C2, Ch, AR.C2, Val);
                                    elsif ChR.Elem_Kind = A_Definition
                                      and then ChR.Def_Kind in
                                        A_Discrete_Range | A_Discrete_Subtype_Definition
                                      and then ChR.Disc_Range_Kind = A_Discrete_Subtype_Indication
                                      and then Node_Valid (ChR.C2)
                                    then
                                       Assign_Lit_Range
                                         (Get_Node (ChR.C2).C1, Get_Node (ChR.C2).C2,
                                          Ch, AR.C2, Val);
                                    else
                                       declare
                                          K : constant Natural := Find_Lit_Index (Ch);
                                       begin
                                          if K = 0 then
                                             Sem_Error
                                               (S, Ch,
                                                "choice does not match any enumeration literal (RM 13.4)");
                                          elsif Has_Code (K) then
                                             Sem_Error
                                               (S, Ch,
                                                "duplicate choice in enumeration representation clause (RM 13.4)");
                                          else
                                             Codes (K)    := Val;
                                             Has_Code (K) := True;
                                             Exprs (K)    := AR.C2;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end loop;
                           end if;
                        end;
                     end loop;

                     -- Verify every literal has a code and codes are strictly increasing (RM 13.4(6))
                     declare
                        EInf : Sem_Info_Rec := Get_Sem (S, Ent_Decl);
                     begin
                        EInf.Has_Enum_Rep := True;
                        EInf.Enum_Rep_Vals.Clear;

                        for K in 1 .. Count loop
                           if not Has_Code (K) then
                              Sem_Error
                                (S, Agg,
                                 "enumeration representation clause must specify a code for every literal (RM 13.4)");
                              EInf.Enum_Rep_Vals.Append (Integer_64 (K - 1));
                           else
                              if K > 1 and then Has_Code (K - 1) and then Codes (K) <= Codes (K - 1) then
                                 Sem_Error
                                   (S, Exprs (K),
                                    "enumeration representation codes must be strictly increasing (RM 13.4(6))");
                              end if;
                              if not Fits_I64 (Codes (K)) then
                                 Sem_Error
                                   (S, Exprs (K),
                                    "enumeration representation code exceeds 64-bit integer range (RM 13.4)");
                                 EInf.Enum_Rep_Vals.Append (Integer_64 (K - 1));
                              else
                                 declare
                                    Code_64 : constant Integer_64 := To_I64 (Codes (K));
                                 begin
                                    EInf.Enum_Rep_Vals.Append (Code_64);
                                    -- Only stamp literal defining names for the root enum type
                                    -- so derived enums never clobber their parent's codes.
                                    if Is_Root_Enum then
                                       declare
                                          LD   : constant Node_Id :=
                                            First_Def_Name (List_Item (Lits, K));
                                          LInf : Sem_Info_Rec := Get_Sem (S, LD);
                                          LDR  : Node_Rec := Get_Node (LD);
                                       begin
                                          LInf.Has_Enum_Rep := True;
                                          LInf.Enum_Rep_Val := Code_64;
                                          Put_Sem (S, LD, LInf);
                                          LDR.Sem_Extra := Exprs (K);
                                          Set_Node (LD, LDR);
                                       end;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end loop;

                        Put_Entity_And_Full_Sem (Ent_Decl, EInf);
                     end;

                     -- If an explicit 'Size was already given for this enum type, verify codes fit (RM 13.4(6))
                     Recheck_Explicit_Size
                       (Ent_Decl,
                        "enumeration representation codes do not fit in specified 'Size (RM 13.4(6))");
                  end;
               end;
            end;

         when A_Record_Representation_Clause =>
            declare
               Ent_Def  : Node_Id := Nil_Node_Id;
               Ent_Decl : constant Node_Id := Resolve_Local_Entity (Rec.C1, Ent_Def);
            begin
               if not Node_Valid (Ent_Decl) then
                  return;
               end if;
               if Is_Entity_Frozen (Ent_Decl, Ent_Def) then
                  Sem_Error
                    (S, Clause,
                     "record representation clause cannot appear after type is frozen (RM 13.1(9))");
               end if;
               if not Check_Type_Rep_Legality (Ent_Decl, Is_Type_Related => True) then
                  return;
               end if;
               if not Is_Record (Ent_Decl) then
                  Sem_Error
                    (S, Rec.C1,
                     "record representation clause applies only to a record type (RM 13.5.1)");
                  return;
               end if;

               if Node_Valid (Rec.C2) then
                  declare
                     Mod_V : constant Big_Int := Require_Static_Int (S, Rec.C2, "mod clause");
                     Info  : Sem_Info_Rec := Get_Sem (S, Ent_Decl);
                  begin
                     if Mod_V <= Zero or else not Fits_I64 (Mod_V) then
                        Sem_Error (S, Rec.C2, "record 'at mod' value must be positive (RM J.8)");
                     elsif not Is_Power_Of_Two (To_I64 (Mod_V)) then
                        Sem_Error
                          (S, Rec.C2,
                           "record 'at mod' alignment must be a power of 2 (RM 13.3(26), J.8)");
                     else
                        Info.Has_Align   := True;
                        Info.Align_Bytes := To_I64 (Mod_V);
                        Put_Entity_And_Full_Sem (Ent_Decl, Info);
                     end if;
                  end;
               end if;

               declare
                  type Placed_Comp is record
                     Start_Bit   : Integer_64 := 0;
                     End_Bit     : Integer_64 := 0;
                     Variant_Par : Node_Id    := Nil_Node_Id;
                  end record;
                  package Placed_Vecs is new Ada.Containers.Vectors (Positive, Placed_Comp);

                  function Enclosing_Variant (Comp_Decl : Node_Id) return Node_Id is
                     P : Node_Id :=
                       (if Node_Valid (Comp_Decl) then Get_Node (Comp_Decl).Parent else Nil_Node_Id);
                  begin
                     for Step in 1 .. 8 loop
                        exit when not Node_Valid (P);
                        if Get_Node (P).Elem_Kind = A_Definition
                          and then Get_Node (P).Def_Kind = A_Variant
                        then
                           return P;
                        end if;
                        P := Get_Node (P).Parent;
                     end loop;
                     return Nil_Node_Id;
                  end Enclosing_Variant;

                  function Owning_Type_Of_Comp (Comp_Decl : Node_Id) return Node_Id is
                     P : Node_Id :=
                       (if Node_Valid (Comp_Decl) then Get_Node (Comp_Decl).Parent else Nil_Node_Id);
                  begin
                     for Step in 1 .. 16 loop
                        exit when not Node_Valid (P);
                        if Get_Node (P).Elem_Kind = A_Declaration
                          and then Get_Node (P).Decl_Kind in A_Type_Declaration
                        then
                           return P;
                        end if;
                        P := Get_Node (P).Parent;
                     end loop;
                     return Nil_Node_Id;
                  end Owning_Type_Of_Comp;

                  Full_T     : constant Node_Id := Full_Type_Decl (Ent_Decl);
                  Is_Tag_Ext : constant Boolean :=
                    Node_Valid (Full_T) and then Is_Tagged (Full_T)
                    and then Node_Valid (Get_Node (Full_T).C2)
                    and then Get_Node (Get_Node (Full_T).C2).Type_Kind =
                      A_Derived_Record_Extension_Definition;
                  Placed     : Placed_Vecs.Vector;
                  Seen_Comps : Node_Sets.Set;
                  RInf       : Sem_Info_Rec := Get_Sem (S, Full_T);
               begin
                  -- RM 13.1(10): Reject duplicate record representation clause for the same type
                  if RInf.Has_Comp_Clause then
                     Sem_Error
                       (S, Clause,
                        "duplicate record representation clause for type (RM 13.1(10))");
                  else
                     RInf.Has_Comp_Clause := True;
                  end if;

                  for I in 1 .. List_Length (Rec.L1) loop
                     declare
                        CC : constant Node_Id := List_Item (Rec.L1, I);
                     begin
                        if Node_Valid (CC) then
                           if Get_Node (CC).Elem_Kind = A_Pragma then
                              Analyze_Pragma (S, CC);
                           elsif Get_Node (CC).Clause_Kind = A_Component_Clause then
                              declare
                                 CCR   : constant Node_Rec := Get_Node (CC);
                                 Cands : constant Node_Vecs.Vector :=
                                   Lookup_Selected
                                     (S, Full_T, Simple_Name (CCR.C1), Include_Priv => True);
                                 Pos_V : constant Big_Int :=
                                   Require_Static_Int (S, CCR.C2, "component position");
                                 RR    : constant Node_Rec := Get_Node (CCR.C3);
                                 Lo_V  : constant Big_Int :=
                                   Require_Static_Int (S, RR.C1, "component first bit");
                                 Hi_V  : constant Big_Int :=
                                   Require_Static_Int (S, RR.C2, "component last bit");
                              begin
                                 if Is_Neg (Pos_V) or else Is_Neg (Lo_V) or else Hi_V < Lo_V then
                                    Sem_Error
                                      (S, CC,
                                       "invalid position or bit range in component clause (RM 13.5.1)");
                                 elsif not Fits_I64 (Pos_V)
                                   or else not Fits_I64 (Lo_V)
                                   or else not Fits_I64 (Hi_V)
                                 then
                                    Sem_Error
                                      (S, CC,
                                       "component clause position or bit range exceeds 64-bit bounds (RM 13.5.1)");
                                 elsif Cands.Is_Empty then
                                    Sem_Error
                                      (S, CCR.C1,
                                       "unknown record component '"
                                       & Name_Text (Simple_Name (CCR.C1))
                                       & "' in record representation clause (RM 13.5.1)");
                                 else
                                    declare
                                       CDef  : constant Node_Id := Cands.First_Element;
                                       CDecl : constant Node_Id := Decl_Of_Def_Name (CDef);
                                       CNR   : Node_Rec := Get_Node (CCR.C1);
                                       Pos64 : constant Integer_64 := To_I64 (Pos_V);
                                       Lo64  : constant Integer_64 := To_I64 (Lo_V);
                                       Hi64  : constant Integer_64 := To_I64 (Hi_V);
                                    begin
                                       CNR.Sem_Def  := CDef;
                                       CNR.Sem_Decl := CDecl;
                                       Set_Node (CCR.C1, CNR);

                                       -- RM 13.5.1(14): Tagged record extension cannot specify
                                       -- component clauses for inherited components.
                                       if Is_Tag_Ext and then Owning_Type_Of_Comp (CDecl) /= Full_T then
                                          Sem_Error
                                            (S, CC,
                                             "component clause cannot specify layout of inherited component of a tagged type (RM 13.5.1(14))");
                                       end if;

                                       if Seen_Comps.Contains (CDef) then
                                          Sem_Error
                                            (S, CC,
                                             "duplicate component clause for component (RM 13.1(10))");
                                       else
                                          Seen_Comps.Insert (CDef);
                                       end if;

                                       declare
                                          Abs_Lo    : constant Integer_64 :=
                                            Sat_Add (Sat_Mul (Pos64, 8), Lo64);
                                          Abs_Hi    : constant Integer_64 :=
                                            Sat_Add (Sat_Mul (Pos64, 8), Hi64);
                                          Bit_Width : constant Integer_64 :=
                                            (if Hi64 - Lo64 = Integer_64'Last then Integer_64'Last
                                             else Hi64 - Lo64 + 1);
                                          VPar      : constant Node_Id :=
                                            Enclosing_Variant (CDecl);
                                          Comp_Sub  : constant Node_Id :=
                                            (if Node_Valid (CDecl)
                                               and then Get_Node (CDecl).Decl_Kind = A_Component_Declaration
                                               and then Node_Valid (Get_Node (CDecl).C1)
                                               and then Node_Valid (Get_Node (Get_Node (CDecl).C1).C1)
                                               and then Get_Node (Get_Node (Get_Node (CDecl).C1).C1).Def_Kind =
                                                 A_Subtype_Indication
                                               and then Node_Valid (Get_Node (Get_Node (Get_Node (CDecl).C1).C1).C2)
                                             then Get_Node (Get_Node (CDecl).C1).C1
                                             else Get_Node (CDef).Sem_Type);
                                          Min_Bits  : constant Integer_64 :=
                                            Min_Type_Size_Bits
                                              (S, Comp_Sub,
                                               Respect_Own_Size => True);
                                       begin
                                          if Min_Bits > 0 and then Bit_Width < Min_Bits then
                                             Sem_Error
                                               (S, CC,
                                                "component clause bit range is too small for component subtype (RM 13.5.1(13))");
                                          end if;
                                          for Prev of Placed loop
                                             if (not Node_Valid (VPar)
                                                 or else not Node_Valid (Prev.Variant_Par)
                                                 or else VPar = Prev.Variant_Par)
                                               and then not (Abs_Hi < Prev.Start_Bit
                                                             or else Abs_Lo > Prev.End_Bit)
                                             then
                                                Sem_Error
                                                  (S, CC,
                                                   "overlapping component clauses in record representation clause (RM 13.5.1(13))");
                                                exit;
                                             end if;
                                          end loop;
                                          Placed.Append
                                            ((Start_Bit   => Abs_Lo,
                                              End_Bit     => Abs_Hi,
                                              Variant_Par => VPar));
                                       end;

                                       -- Store component clause per-type on Full_T (never mutating CDef)
                                       RInf.Comp_Clauses.Append
                                         ((Comp_Def  => CDef,
                                           Pos_Bytes => Pos64,
                                           First_Bit => Lo64,
                                           Last_Bit  => Hi64));
                                    end;
                                 end if;
                              end;
                           end if;
                        end if;
                     end;
                  end loop;

                  Put_Entity_And_Full_Sem (Ent_Decl, RInf);

                  -- If an explicit 'Size was already given for this record type, verify layout fits
                  Recheck_Explicit_Size
                    (Ent_Decl,
                     "record representation clause exceeds previously specified 'Size (RM 13.3(55))");
               end;
            end;

         when An_At_Clause =>
            declare
               Ent_Def  : Node_Id := Nil_Node_Id;
               Ent_Decl : constant Node_Id := Resolve_Local_Entity (Rec.C1, Ent_Def);
               Ignored  : constant Node_Id :=
                 Resolve_Expr (S, Rec.C2, Expected_T => S.Std.System_Address);
               pragma Unreferenced (Ignored);
            begin
               if Node_Valid (Ent_Decl) then
                  -- RM J.7.1(2): Address clause cannot be specified for an entry family
                  if Get_Node (Ent_Decl).Decl_Kind = An_Entry_Declaration
                    and then Node_Valid (Get_Node (Ent_Decl).C1)
                  then
                     Sem_Error
                       (S, Clause,
                        "address clause cannot be specified for an entry family (RM J.7.1(2))");
                  end if;
                  if Is_Entity_Frozen (Ent_Decl, Ent_Def) then
                     Sem_Error
                       (S, Clause,
                        "representation clause cannot appear after entity is frozen (RM 13.1(9))");
                  end if;
                  declare
                     Info     : Sem_Info_Rec := Get_Sem (S, Ent_Decl);
                     Def_Info : Sem_Info_Rec :=
                       (if Node_Valid (Ent_Def) then Get_Sem (S, Ent_Def) else Info);
                  begin
                     if Def_Info.Has_Address then
                        Sem_Error (S, Clause, "duplicate address clause (RM 13.1(10))");
                     end if;
                     Info.Has_Address      := True;
                     Info.Address_Expr     := Rec.C2;
                     Def_Info.Has_Address  := True;
                     Def_Info.Address_Expr := Rec.C2;
                     Put_Sem (S, Ent_Decl, Info);
                     if Node_Valid (Ent_Def) then
                        Put_Sem (S, Ent_Def, Def_Info);
                     end if;
                  end;
               end if;
            end;

         when Not_A_Representation_Clause =>
            null;
      end case;
   end Analyze_Rep_Clause;

   procedure Analyze_Pragma (S : in out Sem_Context; Prag : Node_Id) is
      Rec   : constant Node_Rec := Get_Node (Prag);
      PName : constant String :=
        (if Rec.Name /= Nil_Name_Id then To_Lower (Name_Text (Rec.Name)) else "");

      function Get_Arg (Pos : Positive; Formal : String := "") return Node_Id is
      begin
         if Formal'Length > 0 then
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  A  : constant Node_Id  := List_Item (Rec.L1, I);
                  AR : constant Node_Rec := Get_Node (A);
               begin
                  if Node_Valid (AR.C1)
                    and then To_Lower (Name_Text (Get_Node (AR.C1).Name)) = Formal
                  then
                     return AR.C2;
                  end if;
               end;
            end loop;
         end if;
         if Pos <= List_Length (Rec.L1) then
            declare
               A  : constant Node_Id  := List_Item (Rec.L1, Pos);
               AR : constant Node_Rec := Get_Node (A);
            begin
               if not Node_Valid (AR.C1) then
                  return AR.C2;
               end if;
            end;
         end if;
         return Nil_Node_Id;
      end Get_Arg;

      function Parse_Convention (Arg : Node_Id) return Convention_Kind is
      begin
         if not Node_Valid (Arg) then
            return Conv_Ada;
         end if;
         declare
            Img : constant String := To_Lower (Name_Text (Simple_Name (Arg)));
         begin
            if Img = "c" then
               return Conv_C;
            elsif Img = "intrinsic" then
               return Conv_Intrinsic;
            else
               return Conv_Ada;
            end if;
         end;
      end Parse_Convention;

      function Extract_String_Arg (Arg : Node_Id) return Unbounded_String is
      begin
         if not Node_Valid (Arg) then
            return Null_Unbounded_String;
         end if;
         declare
            Ignored : constant Node_Id :=
              Resolve_Expr (S, Arg, Expected_T => S.Std.String_Decl);
            pragma Unreferenced (Ignored);
            SV : constant Static_Val := Eval_Static (S, Arg);
         begin
            if SV.Kind = SV_String then
               return SV.Str_Val;
            end if;
            -- Fallback: strip quotes from string literal image
            if Get_Node (Arg).Expr_Kind = A_String_Literal then
               declare
                  Img : constant String := Name_Text (Get_Node (Arg).Name);
               begin
                  if Img'Length >= 2 then
                     return To_Unbounded_String (Img (Img'First + 1 .. Img'Last - 1));
                  end if;
               end;
            end if;
         end;
         return Null_Unbounded_String;
      end Extract_String_Arg;
      function Resolve_Pragma_Entity_Cands (Ent_Arg : Node_Id) return Node_Vecs.Vector is
         Empty : Node_Vecs.Vector;
         Cands : Node_Vecs.Vector;
      begin
         if not Node_Valid (Ent_Arg) then
            return Empty;
         end if;
         if Get_Node (Ent_Arg).Elem_Kind = An_Expression
           and then Get_Node (Ent_Arg).Expr_Kind = A_Selected_Component
         then
            -- Selected name (e.g. Pkg.Subp): resolve qualified name first, don't shadow with local
            Cands := Resolve_Name_Candidates (S, Ent_Arg);
            if Cands.Is_Empty then
               Cands := Lookup_Current_Scope (S, Simple_Name (Ent_Arg));
            end if;
            return Cands;
         end if;
         Cands := Lookup_Current_Scope (S, Simple_Name (Ent_Arg));
         if Cands.Is_Empty then
            Cands := Resolve_Name_Candidates (S, Ent_Arg);
         end if;
         return Cands;
      end Resolve_Pragma_Entity_Cands;

      procedure Record_Pragma_Entity_Ref (Arg : Node_Id; Cands : Node_Vecs.Vector) is
         procedure Stamp (N : Node_Id) is
            NR : Node_Rec;
         begin
            if not Node_Valid (N) or else Cands.Is_Empty then
               return;
            end if;
            NR := Get_Node (N);
            if NR.Expr_Kind = A_String_Literal then
               NR.Expr_Kind := An_Operator_Symbol;
            end if;
            if Natural (Cands.Length) = 1 then
               NR.Sem_Def  := Cands.First_Element;
               NR.Sem_Decl := Decl_Of_Def_Name (Cands.First_Element);
            else
               NR.Sem_Def  := Nil_Node_Id;
               NR.Sem_Decl := Nil_Node_Id;
               NR.L1       := Make_List (Cands, Parent => Nil_Node_Id);
            end if;
            Set_Node (N, NR);
         end Stamp;
      begin
         if not Node_Valid (Arg) or else Cands.Is_Empty then
            return;
         end if;
         Stamp (Arg);
         if Get_Node (Arg).Elem_Kind = An_Expression
           and then Get_Node (Arg).Expr_Kind = A_Selected_Component
         then
            if Node_Valid (Get_Node (Arg).C1) then
               declare
                  Pref_Cands : constant Node_Vecs.Vector :=
                    Resolve_Name_Candidates (S, Get_Node (Arg).C1);
               begin
                  if not Pref_Cands.Is_Empty then
                     Record_Pragma_Entity_Ref (Get_Node (Arg).C1, Pref_Cands);
                  end if;
               end;
            end if;
            if Node_Valid (Get_Node (Arg).C2) then
               Stamp (Get_Node (Arg).C2);
            end if;
         end if;
      end Record_Pragma_Entity_Ref;
   begin
      if not Node_Valid (Prag) or else Rec.Elem_Kind /= A_Pragma then
         return;
      end if;

      if PName = "import" or else PName = "export" or else PName = "convention" then
         declare
            Conv_Arg : constant Node_Id := Get_Arg (1, "convention");
            Ent_Arg  : constant Node_Id := Get_Arg (2, "entity");
            Ext_Arg  : constant Node_Id := Get_Arg (3, "external_name");
            Lnk_Arg  : constant Node_Id := Get_Arg (4, "link_name");
            Conv     : constant Convention_Kind := Parse_Convention (Conv_Arg);
            Link_Str : Unbounded_String := Null_Unbounded_String;
            Cands    : Node_Vecs.Vector;
         begin
            if Node_Valid (Lnk_Arg) then
               Link_Str := Extract_String_Arg (Lnk_Arg);
            elsif Node_Valid (Ext_Arg) then
               Link_Str := Extract_String_Arg (Ext_Arg);
            end if;

            if Node_Valid (Ent_Arg) then
               Cands := Resolve_Pragma_Entity_Cands (Ent_Arg);
               Record_Pragma_Entity_Ref (Ent_Arg, Cands);
               for C of Cands loop
                  declare
                     D    : constant Node_Id := Decl_Of_Def_Name (C);
                     Info : Sem_Info_Rec;
                  begin
                     if Node_Valid (D) then
                        if Get_Node (D).Is_Frozen
                          or else Get_Node (C).Is_Frozen
                        then
                           Sem_Error
                             (S, Prag,
                              "representation pragma '" & PName
                              & "' cannot be applied after entity is frozen (RM 13.1(9), B.1(38))");
                        end if;
                        Info := Get_Sem (S, D);
                        Info.Convention := Conv;
                        if PName = "import" then
                           Info.Is_Imported := True;
                        elsif PName = "export" then
                           Info.Is_Exported := True;
                        end if;
                        if Length (Link_Str) > 0 then
                           Info.Link_Name := Link_Str;
                        elsif Length (Info.Link_Name) = 0 then
                           Info.Link_Name :=
                             To_Unbounded_String (To_Lower (Name_Text (Simple_Name (Ent_Arg))));
                        end if;
                        Put_Sem (S, D, Info);

                        -- RM B.1(24): pragma Import completes a deferred constant
                        if PName = "import"
                          and then Get_Node (D).Decl_Kind = A_Deferred_Constant_Declaration
                        then
                           declare
                              DR : Node_Rec := Get_Node (D);
                              CR : Node_Rec := Get_Node (C);
                           begin
                              DR.Sem_Body := Prag;
                              Set_Node (D, DR);
                              CR.Sem_Body := Prag;
                              Set_Node (C, CR);
                           end;
                        end if;
                     end if;
                  end;
               end loop;
            end if;
         end;

      elsif PName = "pack" then
         -- RM 13.2(3, 5), 13.1(6, 9): pragma Pack requires an unfrozen local
         -- composite first subtype.
         declare
            Ent_Arg : constant Node_Id := Get_Arg (1);
            Cands   : Node_Vecs.Vector;
         begin
            if Node_Valid (Ent_Arg) then
               if Get_Node (Ent_Arg).Elem_Kind = An_Expression
                 and then Get_Node (Ent_Arg).Expr_Kind = A_Selected_Component
               then
                  Sem_Error
                    (S, Ent_Arg,
                     "pragma Pack requires a direct local subtype name, not an expanded name (RM 13.2(3), 13.1(2))");
               elsif not S.Scopes.Is_Empty then
                  declare
                     Cur_Sc : constant Scope_Rec := S.Scopes.Last_Element;
                  begin
                     Cands := Lookup_Current_Scope (S, Simple_Name (Ent_Arg));
                     if Cands.Is_Empty
                       and then Cur_Sc.Kind = SK_Package_Priv
                       and then S.Scopes.Last_Index > S.Scopes.First_Index
                     then
                        declare
                           Vis_Sc : constant Scope_Rec :=
                             S.Scopes.Element (S.Scopes.Last_Index - 1);
                           VPos   : Name_Nodes_Maps.Cursor;
                        begin
                           if Vis_Sc.Kind = SK_Package_Vis
                             and then Vis_Sc.Owner_Node = Cur_Sc.Owner_Node
                           then
                              VPos := Vis_Sc.Decls.Find
                                (Intern_Lower (Name_Text (Simple_Name (Ent_Arg))));
                              if Name_Nodes_Maps.Has_Element (VPos) then
                                 Cands := Name_Nodes_Maps.Element (VPos);
                              end if;
                           end if;
                        end;
                     end if;
                     if Cands.Is_Empty then
                        Sem_Error
                          (S, Ent_Arg,
                           "pragma Pack entity must be declared in the immediately enclosing declarative part or package specification (RM 13.2(3), 13.1(6))");
                     else
                        Record_Pragma_Entity_Ref (Ent_Arg, Cands);
                        declare
                           C  : constant Node_Id := Cands.First_Element;
                           D  : constant Node_Id := Decl_Of_Def_Name (C);
                           FT : constant Node_Id :=
                             (if Node_Valid (D) then Full_Type_Decl (D) else Nil_Node_Id);
                        begin
                           if not Node_Valid (D) then
                              Sem_Error (S, Ent_Arg, "invalid entity for pragma Pack (RM 13.2(3))");
                           elsif Cur_Sc.Kind = SK_Package_Body
                             and then Node_Valid (Cur_Sc.Owner_Node)
                             and then Get_Node (D).Parent /= Cur_Sc.Owner_Node
                             and then not (Get_Node (D).Decl_Kind = An_Incomplete_Type_Declaration
                                           and then Node_Valid (Get_Node (D).Sem_Body)
                                           and then Get_Node (Get_Node (D).Sem_Body).Parent =
                                             Cur_Sc.Owner_Node)
                           then
                              Sem_Error
                                (S, Prag,
                                 "pragma Pack for entity declared in package specification cannot appear in package body (RM 13.1(6))");
                           elsif Get_Node (D).Decl_Kind not in
                             An_Ordinary_Type_Declaration | A_Task_Type_Declaration |
                             A_Protected_Type_Declaration | A_Private_Type_Declaration |
                             A_Private_Extension_Declaration
                           then
                              Sem_Error
                                (S, Ent_Arg,
                                 "pragma Pack requires a composite first subtype (RM 13.2(3))");
                           elsif Get_Node (D).Decl_Kind in
                             A_Private_Type_Declaration | A_Private_Extension_Declaration
                             and then not Node_Valid (Get_Node (D).Sem_Body)
                           then
                              Sem_Error
                                (S, Prag,
                                 "pragma Pack cannot appear before type is completely defined (RM 13.1(6))");
                           elsif not Is_Composite (D) then
                              Sem_Error
                                (S, Ent_Arg,
                                 "pragma Pack applies only to a composite first subtype (RM 13.2(3))");
                           elsif Get_Node (D).Is_Frozen
                             or else Get_Node (C).Is_Frozen
                             or else (Node_Valid (FT) and then Get_Node (FT).Is_Frozen)
                           then
                              Sem_Error
                                (S, Prag,
                                 "pragma Pack cannot be applied after type is frozen (RM 13.2(5), 13.1(9))");
                           else
                              declare
                                 DR : Node_Rec := Get_Node (D);
                              begin
                                 DR.Is_Packed := True;
                                 Set_Node (D, DR);
                              end;
                              if Node_Valid (FT) and then FT /= D then
                                 declare
                                    FR : Node_Rec := Get_Node (FT);
                                 begin
                                    FR.Is_Packed := True;
                                    Set_Node (FT, FR);
                                 end;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end if;
         end;

      elsif PName = "atomic" or else PName = "atomic_components"
        or else PName = "volatile" or else PName = "volatile_components"
      then
         declare
            Ent_Arg : constant Node_Id := Get_Arg (1);
            Cands   : Node_Vecs.Vector;
         begin
            if Node_Valid (Ent_Arg) then
               Cands := Resolve_Pragma_Entity_Cands (Ent_Arg);
               Record_Pragma_Entity_Ref (Ent_Arg, Cands);
               for C of Cands loop
                  declare
                     D : constant Node_Id := Decl_Of_Def_Name (C);
                  begin
                     if Node_Valid (D) then
                        declare
                           DR : Node_Rec := Get_Node (D);
                        begin
                           if PName = "atomic" or else PName = "atomic_components" then
                              DR.Is_Atomic   := True;
                              DR.Is_Volatile := True;
                           elsif PName = "volatile" or else PName = "volatile_components" then
                              DR.Is_Volatile := True;
                           end if;
                           Set_Node (D, DR);
                        end;
                     end if;
                  end;
               end loop;
            end if;
         end;

      elsif PName = "pure" or else PName = "preelaborate" or else PName = "elaborate_body" then
         declare
            Unit_Arg : constant Node_Id := Get_Arg (1);
            Cands    : Node_Vecs.Vector;
            Cur_SK   : constant Scope_Kind := Current_Scope_Kind (S);
         begin
            if Node_Valid (Unit_Arg) then
               Cands := Resolve_Pragma_Entity_Cands (Unit_Arg);
               Record_Pragma_Entity_Ref (Unit_Arg, Cands);
            end if;

            -- RM 10.1.5(7), 10.2.1(4,15,24): Library unit pragmas are only allowed
            -- immediately within the visible part of a library package/generic spec
            -- (before any non-pragma declarations) or as a compilation pragma after
            -- a library unit declaration — never in a private part or package body.
            if not Rec.Is_Part_Of_Instance then
               if S.In_Private_Part or else Cur_SK = SK_Package_Body then
                  Sem_Error
                    (S, Prag,
                     "library unit pragma '" & PName
                     & "' is not allowed in a private part or package body (RM 10.1.5(7))");
               elsif Cur_SK = SK_Package_Vis and then Node_Valid (Rec.Parent) then
                  declare
                     Par_R : constant Node_Rec := Get_Node (Rec.Parent);
                  begin
                     if Par_R.Elem_Kind = A_Declaration
                       and then Par_R.Decl_Kind in
                         A_Package_Declaration | A_Generic_Package_Declaration
                     then
                        -- Must appear before any non-pragma declaration in visible part
                        for K in 1 .. List_Length (Par_R.L2) loop
                           declare
                              It : constant Node_Id := List_Item (Par_R.L2, K);
                           begin
                              exit when It = Prag;
                              if Node_Valid (It) and then Get_Node (It).Elem_Kind /= A_Pragma then
                                 Sem_Error
                                   (S, Prag,
                                    "library unit pragma '" & PName
                                    & "' must appear at the start of the visible part (RM 10.1.5(7))");
                                 exit;
                              end if;
                           end;
                        end loop;
                        -- If an argument is given, it must denote the enclosing library unit
                        if Node_Valid (Unit_Arg) and then Unit_Valid (S.Cur_Unit) then
                           declare
                              UR_Decl  : constant Node_Id := Get_Unit (S.Cur_Unit).Unit_Decl;
                              Matches  : Boolean := False;
                           begin
                              for C of Cands loop
                                 if Decl_Of_Def_Name (C) = UR_Decl then
                                    Matches := True;
                                    exit;
                                 end if;
                              end loop;
                              if not Matches then
                                 Sem_Error
                                   (S, Unit_Arg,
                                    "argument of library unit pragma '" & PName
                                    & "' must denote the enclosing library unit (RM 10.1.5(7))");
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;
            end if;
         end;
         if Unit_Valid (S.Cur_Unit) and then not Rec.Is_Part_Of_Instance then
            declare
               UR : Unit_Rec := Get_Unit (S.Cur_Unit);
            begin
               if not Node_Valid (Rec.Parent) or else Rec.Parent = UR.Unit_Decl then
                  if PName = "pure" then
                     UR.Is_Pure := True;
                  elsif PName = "preelaborate" then
                     UR.Is_Preelaborate := True;
                  elsif PName = "elaborate_body" then
                     UR.Has_Elab_Body := True;
                     UR.Is_Body_Req   := True;
                  end if;
                  Set_Unit (S.Cur_Unit, UR);
               end if;
            end;
         end if;

      elsif PName = "priority" or else PName = "interrupt_priority" then
         declare
            Prio_Arg : constant Node_Id := Get_Arg (1);
         begin
            if Node_Valid (Prio_Arg) then
               declare
                  T : constant Node_Id := Resolve_Expr (S, Prio_Arg);
               begin
                  if Node_Valid (T) and then not Is_Integer (T) then
                     Sem_Error (S, Prio_Arg, "pragma Priority argument must be an integer");
                  end if;
               end;
            end if;
         end;

      elsif PName = "inline" or else PName = "elaborate" or else PName = "elaborate_all"
        or else PName = "controlled"
      then
         for I in 1 .. List_Length (Rec.L1) loop
            declare
               A       : constant Node_Id := List_Item (Rec.L1, I);
               Ent_Arg : constant Node_Id := (if Node_Valid (A) then Get_Node (A).C2 else Nil_Node_Id);
               Cands   : Node_Vecs.Vector;
            begin
               if Node_Valid (Ent_Arg) then
                  Cands := Resolve_Pragma_Entity_Cands (Ent_Arg);
                  Record_Pragma_Entity_Ref (Ent_Arg, Cands);
               end if;
            end;
         end loop;

      elsif PName = "suppress" or else PName = "unsuppress" then
         declare
            On_Arg : constant Node_Id := Get_Arg (2, "on");
         begin
            if Node_Valid (On_Arg) then
               Record_Pragma_Entity_Ref (On_Arg, Resolve_Pragma_Entity_Cands (On_Arg));
            end if;
         end;

      elsif PName = "restrictions" or else PName = "linker_options"
        or else PName = "storage_size" or else PName = "warnings"
        or else PName = "unreferenced" or else PName = "list" or else PName = "page"
        or else PName = "optimize"
      then
         null;
      end if;
   end Analyze_Pragma;

   procedure Check_Completions (S : in out Sem_Context; Items : List_Slice) is
      In_Decl_Part : constant Boolean :=
        Current_Scope_Kind (S) in
          SK_Subprogram | SK_Block | SK_Task | SK_Entry | SK_Package_Body;
   begin
      for I in 1 .. List_Length (Items) loop
         declare
            Item : constant Node_Id := List_Item (Items, I);
         begin
            if Node_Valid (Item) and then Get_Node (Item).Elem_Kind = A_Declaration then
               declare
                  Rec : constant Node_Rec := Get_Node (Item);
               begin
                  case Rec.Decl_Kind is
                     when An_Incomplete_Type_Declaration =>
                        if not Node_Valid (Rec.Sem_Body)
                          and then not S.Taft_Incomplete.Contains (Item)
                        then
                           Sem_Error
                             (S, Item,
                              "incomplete type declaration has no completing full declaration (RM 3.10.1)");
                        end if;

                     when A_Private_Type_Declaration | A_Private_Extension_Declaration =>
                        if not Node_Valid (Rec.Sem_Body) then
                           Sem_Error
                             (S, Item,
                              "private type declaration has no completing full type declaration in private part (RM 7.3)");
                        end if;

                     when A_Deferred_Constant_Declaration =>
                        if List_Length (Rec.L1) = 0 then
                           if not Node_Valid (Rec.Sem_Body) then
                              Sem_Error
                                (S, Item,
                                 "deferred constant declaration has no completion (RM 7.4)");
                           end if;
                        else
                           for J in 1 .. List_Length (Rec.L1) loop
                              declare
                                 DN : constant Node_Id := List_Item (Rec.L1, J);
                              begin
                                 if Node_Valid (DN)
                                   and then not Node_Valid (Get_Node (DN).Sem_Body)
                                   and then not (List_Length (Rec.L1) = 1
                                                 and then Node_Valid (Rec.Sem_Body))
                                 then
                                    Sem_Error
                                      (S, DN,
                                       "deferred constant declaration has no completion (RM 7.4)");
                                 end if;
                              end;
                           end loop;
                        end if;

                     when An_Ordinary_Type_Declaration =>
                        if Rec.Is_Tagged and then not Rec.Is_Abstract then
                           Check_Abstract_Completeness (S, Item);
                        end if;

                     when A_Package_Declaration | A_Generic_Package_Declaration =>
                        if In_Decl_Part
                          and then not Node_Valid (Rec.Sem_Body)
                          and then not S.Pkg_Bodies.Contains (Item)
                          and then not S.Generic_Bodies.Contains (Item)
                          and then Package_Requires_Body (S, Item)
                        then
                           Sem_Error (S, Item, "package requires a body (RM 7.2(4))");
                        end if;

                     when others =>
                        null;
                  end case;
               end;
            end if;
         end;
      end loop;
   end Check_Completions;

end A95_Sem.Decls;
