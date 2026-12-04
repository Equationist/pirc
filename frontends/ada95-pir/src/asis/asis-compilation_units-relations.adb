-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Compilation_Units.Relations body.

with A95_Containers.Hashed_Maps;
with A95_Containers.Hashed_Sets;
with A95_Containers.Vectors;
with Ada.Strings.Unbounded;
with A95_Ids;
with Asis.Ada_Environments;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Compilation_Units.Relations is

   use A95_Ids;
   use Ada.Strings.Unbounded;

   package Unit_Sets is new A95_Containers.Hashed_Sets
     (Element_Type        => Unit_Id,
      Hash                => A95_Ids.Hash,
      Equivalent_Elements => "=");

   package Unit_Pair_Vecs is new A95_Containers.Vectors (Positive, Unit_Id);

   package Adj_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Unit_Id,
      Element_Type    => Asis.Store.Unit_Vecs.Vector,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=",
      "="             => Asis.Store.Unit_Vecs."=");

   package Deg_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Unit_Id,
      Element_Type    => Natural,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");

   -- =========================================================================
   -- Validation & Context Mapping Helpers
   -- =========================================================================

   function Is_Appropriate_Unit (CU : Asis.Compilation_Unit) return Boolean is
      K : constant Unit_Kinds := Unit_Kind (CU);
   begin
      return K in A_Procedure .. A_Protected_Body_Subunit or else K = An_Unknown_Unit;
   end Is_Appropriate_Unit;

   function Map_Unit_To_Context
     (CU     : Asis.Compilation_Unit;
      Ctx_Id : Context_Id) return Unit_Id
   is
      U : constant Unit_Id := Asis.Store.CU_Id (CU);
   begin
      if not Asis.Store.Unit_Valid (U) then
         return Nil_Unit_Id;
      end if;
      if Asis.Store.CU_Ctx (CU) = Ctx_Id then
         return U;
      end if;

      declare
         Rec    : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
         Target : constant String := Asis.Store.To_Lower (To_String (Rec.Full_Name));
         All_U  : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
            declare
               Cand_Id : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
               Cand    : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (Cand_Id);
            begin
               if Cand.Kind = Rec.Kind
                 and then Asis.Store.To_Lower (To_String (Cand.Full_Name)) = Target
               then
                  return Cand_Id;
               end if;
            end;
         end loop;
      end;

      return Nil_Unit_Id;
   end Map_Unit_To_Context;

   function Is_Standard_Unit (U : Unit_Id) return Boolean is
   begin
      if not Asis.Store.Unit_Valid (U) then
         return False;
      end if;
      return Asis.Store.To_Lower (To_String (Asis.Store.Get_Unit (U).Full_Name)) = "standard"
        and then Asis.Store.Get_Unit (U).Kind = A_Package;
   end Is_Standard_Unit;

   procedure Append_Unique_Unit
     (Vec : in out Asis.Store.Unit_Vecs.Vector;
      U   : Unit_Id)
   is
   begin
      if U /= Nil_Unit_Id then
         Asis.Store.Unit_Vecs.Append_Unique (Vec, U);
      end if;
   end Append_Unique_Unit;

   procedure Append_Missing_Pair
     (Pairs : in out Unit_Pair_Vecs.Vector;
      U     : Unit_Id;
      Miss  : Unit_Id)
   is
      Idx : Positive := 1;
   begin
      if U = Nil_Unit_Id or else Miss = Nil_Unit_Id then
         return;
      end if;
      while Idx + 1 <= Natural (Unit_Pair_Vecs.Length (Pairs)) loop
         if Unit_Pair_Vecs.Element (Pairs, Idx) = U and then Unit_Pair_Vecs.Element (Pairs, Idx + 1) = Miss then
            return;
         end if;
         Idx := Idx + 2;
      end loop;
      Unit_Pair_Vecs.Append (Pairs, U);
      Unit_Pair_Vecs.Append (Pairs, Miss);
   end Append_Missing_Pair;

   -- =========================================================================
   -- Direct Semantic Supporters & Missing Unit Discovery
   -- =========================================================================

   procedure Collect_Direct_Supporters
     (U           : Unit_Id;
      The_Context : Asis.Context;
      Ctx_Id      : Context_Id;
      Supporters  : out Asis.Store.Unit_Vecs.Vector;
      Missing     : in out Unit_Pair_Vecs.Vector)
   is
      Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
      CU  : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
   begin
      Supporters := Asis.Store.Unit_Vecs.Empty_Vector;
      if not Rec.Exists then
         return;
      end if;

      -- Explicit supporters recorded in store (withed units, etc.)
      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Rec.Supporters)) loop
         declare
            S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Rec.Supporters, I);
         begin
            if Asis.Store.Unit_Valid (S) and then S /= U then
               declare
                  S_Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (S);
               begin
                  if S_Rec.Exists then
                     Append_Unique_Unit (Supporters, S);
                  elsif (S_Rec.Kind = A_Nonexistent_Declaration or else S_Rec.Kind = A_Nonexistent_Body) then
                     Append_Missing_Pair (Missing, U, S);
                  end if;
               end;
            end if;
         end;
      end loop;

      -- Library unit body depends on its corresponding declaration (if any)
      if Rec.Kind in A_Library_Unit_Body then
         declare
            Decl_CU : constant Asis.Compilation_Unit :=
              Corresponding_Declaration (CU, The_Context);
            Decl_Id : constant Unit_Id := Asis.Store.CU_Id (Decl_CU);
         begin
            if Decl_Id /= Nil_Unit_Id and then Decl_Id /= U then
               if Exists (Decl_CU) then
                  Append_Unique_Unit (Supporters, Decl_Id);
               else
                  Append_Missing_Pair (Missing, U, Decl_Id);
               end if;
            end if;
         end;
      end if;

      -- Subunit depends on its parent body
      if Rec.Kind in A_Subunit then
         declare
            Par_CU : constant Asis.Compilation_Unit :=
              Corresponding_Subunit_Parent_Body (CU, The_Context);
            Par_Id : constant Unit_Id := Asis.Store.CU_Id (Par_CU);
         begin
            if Par_Id /= Nil_Unit_Id and then Par_Id /= U then
               if Exists (Par_CU) then
                  Append_Unique_Unit (Supporters, Par_Id);
               else
                  Append_Missing_Pair (Missing, U, Par_Id);
               end if;
            end if;
         end;
      end if;

      -- Library unit depends on its parent declaration (including Standard for root units)
      if Rec.Kind in A_Procedure .. A_Package_Body and then not Is_Standard_Unit (U) then
         declare
            Par_CU : constant Asis.Compilation_Unit :=
              Corresponding_Parent_Declaration (CU, The_Context);
            Par_Id : constant Unit_Id := Asis.Store.CU_Id (Par_CU);
         begin
            if Par_Id /= Nil_Unit_Id and then Par_Id /= U then
               if Exists (Par_CU) then
                  Append_Unique_Unit (Supporters, Par_Id);
               else
                  Append_Missing_Pair (Missing, U, Par_Id);
               end if;
            end if;
         end;
      end if;
   end Collect_Direct_Supporters;

   -- =========================================================================
   -- Needed_Units Closure Helper (used by Needed_Units, Elaboration_Order, and
   -- Dependent_Units limiting)
   -- =========================================================================

   procedure Compute_Needed_Set
     (Seeds       : Asis.Store.Unit_Vecs.Vector;
      The_Context : Asis.Context;
      Ctx_Id      : Context_Id;
      Needed      : out Unit_Sets.Set;
      Missing     : in out Unit_Pair_Vecs.Vector)
   is
      Queue : Asis.Store.Unit_Vecs.Vector;
      Head  : Positive := 1;
   begin
      Needed := Unit_Sets.Empty_Set;
      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Seeds)) loop
         declare
            U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Seeds, I);
         begin
            if Asis.Store.Unit_Valid (U) and then not Unit_Sets.Contains (Needed, U) then
               Unit_Sets.Insert (Needed, U);
               Asis.Store.Unit_Vecs.Append (Queue, U);
            end if;
         end;
      end loop;

      while Head <= Natural (Asis.Store.Unit_Vecs.Length (Queue)) loop
         declare
            U     : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Queue, Head);
            Rec   : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
            CU    : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
            Sups  : Asis.Store.Unit_Vecs.Vector;
         begin
            Head := Head + 1;

            Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Missing);
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Sups)) loop
               declare
                  S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Sups, I);
               begin
                  if not Unit_Sets.Contains (Needed, S) then
                     Unit_Sets.Insert (Needed, S);
                     Asis.Store.Unit_Vecs.Append (Queue, S);
                  end if;
               end;
            end loop;

            -- If U is a library unit declaration, its body (if present or required) is needed
            if (Rec.Kind = A_Procedure or else Rec.Kind = A_Function or else Rec.Kind = A_Package or else Rec.Kind = A_Generic_Procedure or else Rec.Kind = A_Generic_Function or else Rec.Kind = A_Generic_Package)
            then
               declare
                  Body_CU : constant Asis.Compilation_Unit :=
                    Corresponding_Body (CU, The_Context);
                  Body_Id : constant Unit_Id := Asis.Store.CU_Id (Body_CU);
               begin
                  if Body_Id /= Nil_Unit_Id and then Body_Id /= U then
                     if Exists (Body_CU) then
                        if not Unit_Sets.Contains (Needed, Body_Id) then
                           Unit_Sets.Insert (Needed, Body_Id);
                           Asis.Store.Unit_Vecs.Append (Queue, Body_Id);
                        end if;
                     else
                        Append_Missing_Pair (Missing, U, Body_Id);
                     end if;
                  end if;
               end;
            end if;

            -- If U is a body or subunit, all its subunits are needed
            if Rec.Kind in A_Procedure_Body .. A_Protected_Body_Subunit then
               declare
                  Subs : constant Asis.Compilation_Unit_List := Subunits (CU, The_Context);
               begin
                  for I in Subs'Range loop
                     declare
                        Sub_CU : constant Asis.Compilation_Unit := Subs (I);
                        Sub_Id : constant Unit_Id := Asis.Store.CU_Id (Sub_CU);
                     begin
                        if Exists (Sub_CU) then
                           if not Unit_Sets.Contains (Needed, Sub_Id) then
                              Unit_Sets.Insert (Needed, Sub_Id);
                              Asis.Store.Unit_Vecs.Append (Queue, Sub_Id);
                           end if;
                        elsif Sub_Id /= Nil_Unit_Id then
                           Append_Missing_Pair (Missing, U, Sub_Id);
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;
   end Compute_Needed_Set;

   -- =========================================================================
   -- Helper: Extract Dotted Unit Name from Expression Node (for pragma Elaborate)
   -- =========================================================================

   function Expr_Unit_Name (N : Node_Id) return String is
      Rec : Asis.Store.Node_Rec;
   begin
      if not Asis.Store.Node_Valid (N) then
         return "";
      end if;
      Rec := Asis.Store.Get_Node (N);
      if Rec.Elem_Kind = An_Expression then
         if Rec.Expr_Kind = An_Identifier then
            return Asis.Store.Name_Text (Rec.Name);
         elsif Rec.Expr_Kind = A_Selected_Component then
            declare
               Pfx : constant String := Expr_Unit_Name (Rec.C1);
               Sel : constant String := Expr_Unit_Name (Rec.C2);
            begin
               if Pfx'Length > 0 and then Sel'Length > 0 then
                  return Pfx & "." & Sel;
               end if;
            end;
         end if;
      end if;
      return "";
   end Expr_Unit_Name;

   -- =========================================================================
   -- Topological Sort & Elementary Cycle Extraction
   -- =========================================================================

   -- Edges are directed Supporter -> Dependent (i.e. Dependent depends on Supporter).
   function Build_Relationship
     (Ctx_Id   : Context_Id;
      Selected : Unit_Sets.Set;
      Adj      : Adj_Maps.Map;
      Missing  : Unit_Pair_Vecs.Vector) return Relationship
   is
      -- Deterministic list of selected units (Standard first if present)
      Nodes      : Asis.Store.Unit_Vecs.Vector;
      In_Deg     : Deg_Maps.Map;
      Consistent : Asis.Store.Unit_Vecs.Vector;
      Circular   : Unit_Pair_Vecs.Vector;
      Placed     : Unit_Sets.Set;
   begin
      -- Place Standard first if present, then remaining context units in context order
      declare
         All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
         Cur   : Unit_Sets.Cursor;
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
            declare
               U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            begin
               if Unit_Sets.Contains (Selected, U) and then Is_Standard_Unit (U) then
                  Append_Unique_Unit (Nodes, U);
               end if;
            end;
         end loop;
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
            declare
               U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            begin
               if Unit_Sets.Contains (Selected, U) then
                  Append_Unique_Unit (Nodes, U);
               end if;
            end;
         end loop;
         Cur := Unit_Sets.First (Selected);
         while Unit_Sets.Has_Element (Cur) loop
            Append_Unique_Unit (Nodes, Unit_Sets.Element (Cur));
            Unit_Sets.Next (Cur);
         end loop;
      end;

      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nodes)) loop
         Deg_Maps.Insert (In_Deg, Asis.Store.Unit_Vecs.Element (Nodes, I), 0);
      end loop;

      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nodes)) loop
         declare
            U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Nodes, I);
         begin
            if Adj_Maps.Contains (Adj, U) then
               declare
                  Nb : constant Asis.Store.Unit_Vecs.Vector := Adj_Maps.Element (Adj, U);
               begin
                  for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nb)) loop
                     declare
                        V : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Nb, J);
                     begin
                        if Unit_Sets.Contains (Selected, V) and then V /= U then
                           Deg_Maps.Replace (In_Deg, V, Deg_Maps.Element (In_Deg, V) + 1);
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;

      -- Kahn's algorithm preserving deterministic order (Standard first)
      loop
         declare
            Picked : Unit_Id := Nil_Unit_Id;
         begin
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nodes)) loop
               declare
                  U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Nodes, I);
               begin
                  if not Unit_Sets.Contains (Placed, U) and then Deg_Maps.Element (In_Deg, U) = 0 then
                     Picked := U;
                     exit;
                  end if;
               end;
            end loop;

            exit when Picked = Nil_Unit_Id;

            Unit_Sets.Insert (Placed, Picked);
            Asis.Store.Unit_Vecs.Append (Consistent, Picked);

            if Adj_Maps.Contains (Adj, Picked) then
               declare
                  Nb : constant Asis.Store.Unit_Vecs.Vector := Adj_Maps.Element (Adj, Picked);
               begin
                  for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nb)) loop
                     declare
                        V : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Nb, J);
                     begin
                        if Unit_Sets.Contains (Selected, V) and then V /= Picked then
                           declare
                              Cur : constant Natural := Deg_Maps.Element (In_Deg, V);
                           begin
                              if Cur > 0 then
                                 Deg_Maps.Replace (In_Deg, V, Cur - 1);
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;

      -- Extract circular dependencies among remaining unplaced nodes
      if Natural (Unit_Sets.Length (Placed)) < Natural (Asis.Store.Unit_Vecs.Length (Nodes)) then
         declare
            Visited_All : Unit_Sets.Set;
            On_Stack    : Unit_Sets.Set;
            Stack       : Asis.Store.Unit_Vecs.Vector;
            Reported    : Unit_Sets.Set;

            procedure DFS (U : Unit_Id) is
            begin
               Unit_Sets.Insert (Visited_All, U);
               Unit_Sets.Insert (On_Stack, U);
               Asis.Store.Unit_Vecs.Append (Stack, U);

               if Adj_Maps.Contains (Adj, U) then
                  declare
                     Nb : constant Asis.Store.Unit_Vecs.Vector := Adj_Maps.Element (Adj, U);
                  begin
                     for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nb)) loop
                        declare
                           V : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Nb, J);
                        begin
                           if Unit_Sets.Contains (Selected, V) and then not Unit_Sets.Contains (Placed, V) and then V /= U then
                              if Unit_Sets.Contains (On_Stack, V) then
                                 -- Found cycle starting at V on Stack
                                 declare
                                    Start_Idx : Natural := 0;
                                    Already   : Boolean := True;
                                 begin
                                    for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Stack)) loop
                                       if Asis.Store.Unit_Vecs.Element (Stack, I) = V then
                                          Start_Idx := I;
                                          exit;
                                       end if;
                                    end loop;

                                    if Start_Idx > 0 then
                                       for I in Start_Idx .. Natural (Asis.Store.Unit_Vecs.Length (Stack)) loop
                                          if not Unit_Sets.Contains (Reported, Asis.Store.Unit_Vecs.Element (Stack, I)) then
                                             Already := False;
                                             exit;
                                          end if;
                                       end loop;

                                       if not Already then
                                          for I in Start_Idx .. Natural (Asis.Store.Unit_Vecs.Length (Stack)) loop
                                             declare
                                                A : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Stack, I);
                                                B : Unit_Id := V;
                                             begin
                                                if I < Natural (Asis.Store.Unit_Vecs.Length (Stack)) then
                                                   B := Asis.Store.Unit_Vecs.Element (Stack, I + 1);
                                                end if;
                                                Unit_Pair_Vecs.Append (Circular, A);
                                                Unit_Pair_Vecs.Append (Circular, B);
                                                Unit_Sets.Include (Reported, A);
                                             end;
                                          end loop;
                                       end if;
                                    end if;
                                 end;
                              elsif not Unit_Sets.Contains (Visited_All, V) then
                                 DFS (V);
                              end if;
                           end if;
                        end;
                     end loop;
                  end;
               end if;

               Asis.Store.Unit_Vecs.Delete_Last (Stack);
               Unit_Sets.Delete (On_Stack, U);
            end DFS;
         begin
            for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Nodes)) loop
               declare
                  U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Nodes, I);
               begin
                  if not Unit_Sets.Contains (Placed, U) and then not Unit_Sets.Contains (Visited_All, U) then
                     DFS (U);
                  end if;
               end;
            end loop;
         end;
      end if;

      declare
         Cons_Len : constant ASIS_Natural := ASIS_Natural (Asis.Store.Unit_Vecs.Length (Consistent));
         Miss_Len : constant ASIS_Natural := ASIS_Natural (Unit_Pair_Vecs.Length (Missing));
         Circ_Len : constant ASIS_Natural := ASIS_Natural (Unit_Pair_Vecs.Length (Circular));
         Result   : Relationship
           (Consistent_Length   => Cons_Len,
            Inconsistent_Length => 0,
            Missing_Length      => Miss_Len,
            Circular_Length     => Circ_Len);
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Consistent)) loop
            Result.Consistent (List_Index (I)) :=
              Asis.Store.Make_CU (Ctx_Id, Asis.Store.Unit_Vecs.Element (Consistent, I));
         end loop;
         for I in 1 .. Natural (Unit_Pair_Vecs.Length (Missing)) loop
            Result.Missing (List_Index (I)) :=
              Asis.Store.Make_CU (Ctx_Id, Unit_Pair_Vecs.Element (Missing, I));
         end loop;
         for I in 1 .. Natural (Unit_Pair_Vecs.Length (Circular)) loop
            Result.Circular (List_Index (I)) :=
              Asis.Store.Make_CU (Ctx_Id, Unit_Pair_Vecs.Element (Circular, I));
         end loop;
         return Result;
      end;
   end Build_Relationship;

   procedure Add_Edge
     (Adj : in out Adj_Maps.Map;
      Src : Unit_Id;
      Dst : Unit_Id)
   is
   begin
      if Src = Nil_Unit_Id or else Dst = Nil_Unit_Id or else Src = Dst then
         return;
      end if;
      if Adj_Maps.Contains (Adj, Src) then
         declare
            Vec : Asis.Store.Unit_Vecs.Vector := Adj_Maps.Element (Adj, Src);
         begin
            Append_Unique_Unit (Vec, Dst);
            Adj_Maps.Replace (Adj, Src, Vec);
         end;
      else
         declare
            Vec : Asis.Store.Unit_Vecs.Vector;
         begin
            Asis.Store.Unit_Vecs.Append (Vec, Dst);
            Adj_Maps.Insert (Adj, Src, Vec);
         end;
      end if;
   end Add_Edge;

   -- =========================================================================
   -- 12.3 Semantic_Dependence_Order
   -- =========================================================================

   function Semantic_Dependence_Order
     (Compilation_Units : in Asis.Compilation_Unit_List;
      Dependent_Units   : in Asis.Compilation_Unit_List;
      The_Context       : in Asis.Context;
      Relation          : in Asis.Relation_Kinds) return Relationship
   is
      Ctx_Id   : Context_Id;
      Seeds    : Asis.Store.Unit_Vecs.Vector;
      Selected : Unit_Sets.Set;
      Missing  : Unit_Pair_Vecs.Vector;
      Adj      : Adj_Maps.Map;
   begin
      if not Asis.Ada_Environments.Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Compilation_Units.Relations.Semantic_Dependence_Order: Context is not open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);

      for I in Compilation_Units'Range loop
         declare
            CU : constant Asis.Compilation_Unit := Compilation_Units (I);
         begin
            if not Is_Appropriate_Unit (CU) then
               Asis.Implementation.Set_Status
                 (Status    => Asis.Errors.Value_Error,
                  Diagnosis => "Asis.Compilation_Units.Relations.Semantic_Dependence_Order: Inappropriate Compilation_Unit");
               raise Asis.Exceptions.ASIS_Inappropriate_Compilation_Unit;
            end if;
            declare
               Mapped : constant Unit_Id := Map_Unit_To_Context (CU, Ctx_Id);
            begin
               if Mapped /= Nil_Unit_Id then
                  Append_Unique_Unit (Seeds, Mapped);
               end if;
            end;
         end;
      end loop;

      if (Relation = Descendants or else Relation = Dependents) then
         for I in Dependent_Units'Range loop
            if not Is_Appropriate_Unit (Dependent_Units (I)) then
               Asis.Implementation.Set_Status
                 (Status    => Asis.Errors.Value_Error,
                  Diagnosis => "Asis.Compilation_Units.Relations.Semantic_Dependence_Order: Inappropriate Dependent_Unit");
               raise Asis.Exceptions.ASIS_Inappropriate_Compilation_Unit;
            end if;
         end loop;
      end if;

      if Asis.Store.Unit_Vecs.Is_Empty (Seeds) then
         return Nil_Relationship;
      end if;

      case Relation is
         when Ancestors =>
            declare
               Queue : Asis.Store.Unit_Vecs.Vector;
               Head  : Positive := 1;
            begin
               Asis.Store.Unit_Vecs.Copy_Vector (Queue, Seeds);
               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Seeds)) loop
                  Unit_Sets.Include (Selected, Asis.Store.Unit_Vecs.Element (Seeds, I));
               end loop;

               while Head <= Natural (Asis.Store.Unit_Vecs.Length (Queue)) loop
                  declare
                     U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Queue, Head);
                     Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
                     CU  : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
                  begin
                     Head := Head + 1;

                     if Rec.Kind in A_Library_Unit_Body then
                        declare
                           Decl_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Declaration (CU, The_Context);
                           Decl_Id : constant Unit_Id := Asis.Store.CU_Id (Decl_CU);
                        begin
                           if Decl_Id /= Nil_Unit_Id and then Exists (Decl_CU)
                             and then not Unit_Sets.Contains (Selected, Decl_Id)
                           then
                              Unit_Sets.Insert (Selected, Decl_Id);
                              Asis.Store.Unit_Vecs.Append (Queue, Decl_Id);
                           end if;
                        end;
                     end if;

                     if Rec.Kind in A_Procedure .. A_Package_Body and then not Is_Standard_Unit (U) then
                        declare
                           Par_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Parent_Declaration (CU, The_Context);
                           Par_Id : constant Unit_Id := Asis.Store.CU_Id (Par_CU);
                        begin
                           if Par_Id /= Nil_Unit_Id then
                              if Exists (Par_CU) then
                                 if not Unit_Sets.Contains (Selected, Par_Id) then
                                    Unit_Sets.Insert (Selected, Par_Id);
                                    Asis.Store.Unit_Vecs.Append (Queue, Par_Id);
                                 end if;
                              else
                                 Append_Missing_Pair (Missing, U, Par_Id);
                              end if;
                           end if;
                        end;
                     elsif Rec.Kind in A_Subunit then
                        declare
                           Par_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Subunit_Parent_Body (CU, The_Context);
                           Par_Id : constant Unit_Id := Asis.Store.CU_Id (Par_CU);
                        begin
                           if Par_Id /= Nil_Unit_Id then
                              if Exists (Par_CU) then
                                 if not Unit_Sets.Contains (Selected, Par_Id) then
                                    Unit_Sets.Insert (Selected, Par_Id);
                                    Asis.Store.Unit_Vecs.Append (Queue, Par_Id);
                                 end if;
                              else
                                 Append_Missing_Pair (Missing, U, Par_Id);
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;

         when Descendants =>
            declare
               Queue : Asis.Store.Unit_Vecs.Vector;
               Head  : Positive := 1;
            begin
               Asis.Store.Unit_Vecs.Copy_Vector (Queue, Seeds);
               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Seeds)) loop
                  Unit_Sets.Include (Selected, Asis.Store.Unit_Vecs.Element (Seeds, I));
               end loop;

               while Head <= Natural (Asis.Store.Unit_Vecs.Length (Queue)) loop
                  declare
                     U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Queue, Head);
                     Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
                     CU  : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
                  begin
                     Head := Head + 1;

                     if (Rec.Kind = A_Package or else Rec.Kind = A_Generic_Package or else Rec.Kind = A_Package_Instance) then
                        declare
                           Kids : constant Asis.Compilation_Unit_List :=
                             Corresponding_Children (CU, The_Context);
                        begin
                           for I in Kids'Range loop
                              declare
                                 Kid_CU : constant Asis.Compilation_Unit := Kids (I);
                                 Kid_Id : constant Unit_Id := Asis.Store.CU_Id (Kid_CU);
                              begin
                                 if Exists (Kid_CU) and then not Unit_Sets.Contains (Selected, Kid_Id) then
                                    Unit_Sets.Insert (Selected, Kid_Id);
                                    Asis.Store.Unit_Vecs.Append (Queue, Kid_Id);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;

                     if (Rec.Kind = A_Procedure or else Rec.Kind = A_Function or else Rec.Kind = A_Package or else Rec.Kind = A_Generic_Procedure or else Rec.Kind = A_Generic_Function or else Rec.Kind = A_Generic_Package)
                     then
                        declare
                           B_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Body (CU, The_Context);
                           B_Id : constant Unit_Id := Asis.Store.CU_Id (B_CU);
                        begin
                           if Exists (B_CU) and then B_Id /= Nil_Unit_Id
                             and then not Unit_Sets.Contains (Selected, B_Id)
                           then
                              Unit_Sets.Insert (Selected, B_Id);
                              Asis.Store.Unit_Vecs.Append (Queue, B_Id);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;

         when Supporters =>
            declare
               Queue : Asis.Store.Unit_Vecs.Vector;
               Head  : Positive := 1;
               Sups  : Asis.Store.Unit_Vecs.Vector;
            begin
               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Seeds)) loop
                  Collect_Direct_Supporters
                    (Asis.Store.Unit_Vecs.Element (Seeds, I), The_Context, Ctx_Id, Sups, Missing);
                  for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Sups)) loop
                     declare
                        S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Sups, J);
                     begin
                        if not Unit_Sets.Contains (Selected, S) then
                           Unit_Sets.Insert (Selected, S);
                           Asis.Store.Unit_Vecs.Append (Queue, S);
                        end if;
                     end;
                  end loop;
               end loop;

               while Head <= Natural (Asis.Store.Unit_Vecs.Length (Queue)) loop
                  declare
                     U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Queue, Head);
                  begin
                     Head := Head + 1;
                     Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Missing);
                     for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Sups)) loop
                        declare
                           S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Sups, J);
                        begin
                           if not Unit_Sets.Contains (Selected, S) then
                              Unit_Sets.Insert (Selected, S);
                              Asis.Store.Unit_Vecs.Append (Queue, S);
                           end if;
                        end;
                     end loop;
                  end;
               end loop;
            end;

         when Dependents =>
            declare
               -- Build reverse direct-dependency map over the entire Context
               Rev_Adj   : Adj_Maps.Map;
               Tmp_Miss  : Unit_Pair_Vecs.Vector;
               Queue     : Asis.Store.Unit_Vecs.Vector;
               Head      : Positive := 1;
               All_U     : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
            begin
               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
                  declare
                     U    : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
                     Rec  : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
                     Sups : Asis.Store.Unit_Vecs.Vector;
                  begin
                     if Rec.Exists and then Rec.Kind /= A_Configuration_Compilation then
                        Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Tmp_Miss);
                        for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Sups)) loop
                           Add_Edge (Rev_Adj, Asis.Store.Unit_Vecs.Element (Sups, J), U);
                        end loop;
                     end if;
                  end;
               end loop;

               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Seeds)) loop
                  declare
                     U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Seeds, I);
                  begin
                     if Adj_Maps.Contains (Rev_Adj, U) then
                        declare
                           Deps : constant Asis.Store.Unit_Vecs.Vector := Adj_Maps.Element (Rev_Adj, U);
                        begin
                           for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Deps)) loop
                              declare
                                 D : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Deps, J);
                              begin
                                 if not Unit_Sets.Contains (Selected, D) then
                                    Unit_Sets.Insert (Selected, D);
                                    Asis.Store.Unit_Vecs.Append (Queue, D);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               end loop;

               while Head <= Natural (Asis.Store.Unit_Vecs.Length (Queue)) loop
                  declare
                     U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Queue, Head);
                  begin
                     Head := Head + 1;
                     if Adj_Maps.Contains (Rev_Adj, U) then
                        declare
                           Deps : constant Asis.Store.Unit_Vecs.Vector := Adj_Maps.Element (Rev_Adj, U);
                        begin
                           for J in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Deps)) loop
                              declare
                                 D : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Deps, J);
                              begin
                                 if not Unit_Sets.Contains (Selected, D) then
                                    Unit_Sets.Insert (Selected, D);
                                    Asis.Store.Unit_Vecs.Append (Queue, D);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               end loop;
            end;

         when Family =>
            declare
               Queue : Asis.Store.Unit_Vecs.Vector;
               Head  : Positive := 1;
            begin
               Asis.Store.Unit_Vecs.Copy_Vector (Queue, Seeds);
               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Seeds)) loop
                  Unit_Sets.Include (Selected, Asis.Store.Unit_Vecs.Element (Seeds, I));
               end loop;

               while Head <= Natural (Asis.Store.Unit_Vecs.Length (Queue)) loop
                  declare
                     U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Queue, Head);
                     Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
                     CU  : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
                  begin
                     Head := Head + 1;

                     if Rec.Kind in A_Library_Unit_Body then
                        declare
                           Decl_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Declaration (CU, The_Context);
                           Decl_Id : constant Unit_Id := Asis.Store.CU_Id (Decl_CU);
                        begin
                           if Exists (Decl_CU) and then Decl_Id /= Nil_Unit_Id
                             and then not Unit_Sets.Contains (Selected, Decl_Id)
                           then
                              Unit_Sets.Insert (Selected, Decl_Id);
                              Asis.Store.Unit_Vecs.Append (Queue, Decl_Id);
                           end if;
                        end;
                     end if;

                     if (Rec.Kind = A_Procedure or else Rec.Kind = A_Function or else Rec.Kind = A_Package or else Rec.Kind = A_Generic_Procedure or else Rec.Kind = A_Generic_Function or else Rec.Kind = A_Generic_Package)
                     then
                        declare
                           Body_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Body (CU, The_Context);
                           Body_Id : constant Unit_Id := Asis.Store.CU_Id (Body_CU);
                        begin
                           if Body_Id /= Nil_Unit_Id and then Body_Id /= U then
                              if Exists (Body_CU) then
                                 if not Unit_Sets.Contains (Selected, Body_Id) then
                                    Unit_Sets.Insert (Selected, Body_Id);
                                    Asis.Store.Unit_Vecs.Append (Queue, Body_Id);
                                 end if;
                              else
                                 Append_Missing_Pair (Missing, U, Body_Id);
                              end if;
                           end if;
                        end;
                     end if;

                     if (Rec.Kind = A_Package or else Rec.Kind = A_Generic_Package or else Rec.Kind = A_Package_Instance) then
                        declare
                           Kids : constant Asis.Compilation_Unit_List :=
                             Corresponding_Children (CU, The_Context);
                        begin
                           for I in Kids'Range loop
                              declare
                                 Kid_CU : constant Asis.Compilation_Unit := Kids (I);
                                 Kid_Id : constant Unit_Id := Asis.Store.CU_Id (Kid_CU);
                              begin
                                 if Exists (Kid_CU) and then not Unit_Sets.Contains (Selected, Kid_Id) then
                                    Unit_Sets.Insert (Selected, Kid_Id);
                                    Asis.Store.Unit_Vecs.Append (Queue, Kid_Id);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;

                     if Rec.Kind in A_Procedure_Body .. A_Protected_Body_Subunit then
                        declare
                           Subs : constant Asis.Compilation_Unit_List :=
                             Subunits (CU, The_Context);
                        begin
                           for I in Subs'Range loop
                              declare
                                 Sub_CU : constant Asis.Compilation_Unit := Subs (I);
                                 Sub_Id : constant Unit_Id := Asis.Store.CU_Id (Sub_CU);
                              begin
                                 if Exists (Sub_CU) then
                                    if not Unit_Sets.Contains (Selected, Sub_Id) then
                                       Unit_Sets.Insert (Selected, Sub_Id);
                                       Asis.Store.Unit_Vecs.Append (Queue, Sub_Id);
                                    end if;
                                 elsif Sub_Id /= Nil_Unit_Id then
                                    Append_Missing_Pair (Missing, U, Sub_Id);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               end loop;
            end;

         when Needed_Units =>
            Compute_Needed_Set (Seeds, The_Context, Ctx_Id, Selected, Missing);
      end case;

      -- Limit Descendants / Dependents by Needed_Units (Dependent_Units) when non-empty
      if (Relation = Descendants or else Relation = Dependents) and then Dependent_Units'Length > 0 then
         declare
            Dep_Seeds : Asis.Store.Unit_Vecs.Vector;
            Limit_Set : Unit_Sets.Set;
            Tmp_Miss  : Unit_Pair_Vecs.Vector;
            Filtered  : Unit_Sets.Set;
         begin
            for I in Dependent_Units'Range loop
               declare
                  Mapped : constant Unit_Id := Map_Unit_To_Context (Dependent_Units (I), Ctx_Id);
               begin
                  if Mapped /= Nil_Unit_Id then
                     Append_Unique_Unit (Dep_Seeds, Mapped);
                  end if;
               end;
            end loop;

            Compute_Needed_Set (Dep_Seeds, The_Context, Ctx_Id, Limit_Set, Tmp_Miss);
            declare
               Cur : Unit_Sets.Cursor := Unit_Sets.First (Selected);
            begin
               while Unit_Sets.Has_Element (Cur) loop
                  declare
                     U : constant Unit_Id := Unit_Sets.Element (Cur);
                  begin
                     if Unit_Sets.Contains (Limit_Set, U) then
                        Unit_Sets.Insert (Filtered, U);
                     end if;
                  end;
                  Unit_Sets.Next (Cur);
               end loop;
            end;
            Selected := Filtered;
         end;
      end if;

      -- Build induced semantic dependence graph (Supporter -> Dependent)
      declare
         Cur : Unit_Sets.Cursor := Unit_Sets.First (Selected);
      begin
         while Unit_Sets.Has_Element (Cur) loop
            declare
               U        : constant Unit_Id := Unit_Sets.Element (Cur);
               Sups     : Asis.Store.Unit_Vecs.Vector;
               Tmp_Miss : Unit_Pair_Vecs.Vector;
            begin
               Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Tmp_Miss);
               for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Sups)) loop
                  declare
                     S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Sups, I);
                  begin
                     if Unit_Sets.Contains (Selected, S) then
                        Add_Edge (Adj, S, U);
                     end if;
                  end;
               end loop;
            end;
            Unit_Sets.Next (Cur);
         end loop;
      end;

      return Build_Relationship (Ctx_Id, Selected, Adj, Missing);
   end Semantic_Dependence_Order;

   -- =========================================================================
   -- 12.4 Elaboration_Order
   -- =========================================================================

   function Elaboration_Order
     (Compilation_Units : in Asis.Compilation_Unit_List;
      The_Context       : in Asis.Context) return Relationship
   is
      Ctx_Id   : Context_Id;
      Seeds    : Asis.Store.Unit_Vecs.Vector;
      Selected : Unit_Sets.Set;
      Missing  : Unit_Pair_Vecs.Vector;
      Adj      : Adj_Maps.Map;
   begin
      if not Asis.Ada_Environments.Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Compilation_Units.Relations.Elaboration_Order: Context is not open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      Ctx_Id := Asis.Store.Get_Context_Id (The_Context);

      for I in Compilation_Units'Range loop
         declare
            CU : constant Asis.Compilation_Unit := Compilation_Units (I);
         begin
            if not Is_Appropriate_Unit (CU) then
               Asis.Implementation.Set_Status
                 (Status    => Asis.Errors.Value_Error,
                  Diagnosis => "Asis.Compilation_Units.Relations.Elaboration_Order: Inappropriate Compilation_Unit");
               raise Asis.Exceptions.ASIS_Inappropriate_Compilation_Unit;
            end if;
            declare
               Mapped : constant Unit_Id := Map_Unit_To_Context (CU, Ctx_Id);
            begin
               if Mapped /= Nil_Unit_Id then
                  Append_Unique_Unit (Seeds, Mapped);
               end if;
            end;
         end;
      end loop;

      if Asis.Store.Unit_Vecs.Is_Empty (Seeds) then
         return Nil_Relationship;
      end if;

      -- Ensure Standard is included first if present in The_Context
      declare
         Std_Id : constant Unit_Id :=
           Asis.Store.Find_Unit (Ctx_Id, "Standard", Want_Body => False);
      begin
         if Std_Id /= Nil_Unit_Id then
            Append_Unique_Unit (Seeds, Std_Id);
         end if;
      end;

      Compute_Needed_Set (Seeds, The_Context, Ctx_Id, Selected, Missing);

      -- Build elaboration dependency graph:
      -- 1. All semantic dependencies
      -- 2. pragma Elaborate_Body: body must precede dependents of its spec
      -- 3. pragma Elaborate / Elaborate_All in context clauses
      declare
         Sel_Cur : Unit_Sets.Cursor := Unit_Sets.First (Selected);
      begin
         while Unit_Sets.Has_Element (Sel_Cur) loop
            declare
               U        : constant Unit_Id := Unit_Sets.Element (Sel_Cur);
               Rec      : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
               Sups     : Asis.Store.Unit_Vecs.Vector;
               Tmp_Miss : Unit_Pair_Vecs.Vector;
            begin
               Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Tmp_Miss);
               for SI in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Sups)) loop
                  declare
                     S : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Sups, SI);
                  begin
                     if Unit_Sets.Contains (Selected, S) then
                        Add_Edge (Adj, S, U);

                        -- If S has pragma Elaborate_Body and its body B is in Selected,
                        -- then B must be elaborated before U (unless U is B or a subunit of B).
                        declare
                           S_Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (S);
                        begin
                           if S_Rec.Has_Elab_Body then
                              declare
                                 B_CU : constant Asis.Compilation_Unit :=
                                   Corresponding_Body (Asis.Store.Make_CU (Ctx_Id, S), The_Context);
                                 B_Id : constant Unit_Id := Asis.Store.CU_Id (B_CU);
                              begin
                                 if Exists (B_CU)
                                   and then Unit_Sets.Contains (Selected, B_Id)
                                   and then B_Id /= U
                                   and then Rec.Kind not in A_Subunit
                                 then
                                    Add_Edge (Adj, B_Id, U);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;

               -- Inspect context clauses for pragma Elaborate / Elaborate_All
               for I in 1 .. Asis.Store.List_Length (Rec.Context_Clauses) loop
                  declare
                     Clause_Id : constant Node_Id := Asis.Store.List_Item (Rec.Context_Clauses, I);
                     CRec      : constant Asis.Store.Node_Rec := Asis.Store.Get_Node (Clause_Id);
                  begin
                     if CRec.Elem_Kind = A_Pragma
                       and then (CRec.Pragma_Kind = An_Elaborate_Pragma or else CRec.Pragma_Kind = An_Elaborate_All_Pragma)
                     then
                        for J in 1 .. Asis.Store.List_Length (CRec.L1) loop
                           declare
                              Arg_Assoc : constant Node_Id := Asis.Store.List_Item (CRec.L1, J);
                              Arg_Expr  : constant Node_Id := Asis.Store.Get_Node (Arg_Assoc).C2;
                              U_Name    : constant String := Expr_Unit_Name (Arg_Expr);
                           begin
                              if U_Name'Length > 0 then
                                 declare
                                    T_Spec : constant Unit_Id :=
                                      Asis.Store.Find_Unit (Ctx_Id, U_Name, Want_Body => False);
                                    T_Body : constant Unit_Id :=
                                      Asis.Store.Find_Unit (Ctx_Id, U_Name, Want_Body => True);
                                 begin
                                    if CRec.Pragma_Kind = An_Elaborate_Pragma then
                                       if T_Body /= Nil_Unit_Id and then Unit_Sets.Contains (Selected, T_Body) then
                                          Add_Edge (Adj, T_Body, U);
                                       elsif T_Spec /= Nil_Unit_Id and then Unit_Sets.Contains (Selected, T_Spec) then
                                          Add_Edge (Adj, T_Spec, U);
                                       end if;
                                    else
                                       -- Elaborate_All: U depends on all needed units of target
                                       declare
                                          Elab_Seeds : Asis.Store.Unit_Vecs.Vector;
                                          Elab_Set   : Unit_Sets.Set;
                                          Elab_Miss  : Unit_Pair_Vecs.Vector;
                                          EC         : Unit_Sets.Cursor;
                                       begin
                                          if T_Spec /= Nil_Unit_Id then
                                             Asis.Store.Unit_Vecs.Append (Elab_Seeds, T_Spec);
                                          end if;
                                          if T_Body /= Nil_Unit_Id then
                                             Asis.Store.Unit_Vecs.Append (Elab_Seeds, T_Body);
                                          end if;
                                          Compute_Needed_Set
                                            (Elab_Seeds, The_Context, Ctx_Id, Elab_Set, Elab_Miss);
                                          EC := Unit_Sets.First (Elab_Set);
                                          while Unit_Sets.Has_Element (EC) loop
                                             declare
                                                E_U : constant Unit_Id := Unit_Sets.Element (EC);
                                             begin
                                                if Unit_Sets.Contains (Selected, E_U) and then E_U /= U then
                                                   Add_Edge (Adj, E_U, U);
                                                end if;
                                             end;
                                             Unit_Sets.Next (EC);
                                          end loop;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end loop;
            end;
            Unit_Sets.Next (Sel_Cur);
         end loop;
      end;

      return Build_Relationship (Ctx_Id, Selected, Adj, Missing);
   end Elaboration_Order;

end Asis.Compilation_Units.Relations;
