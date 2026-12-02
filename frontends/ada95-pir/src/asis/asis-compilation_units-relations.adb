-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Compilation_Units.Relations body.

with Ada.Containers.Hashed_Maps;
with Ada.Containers.Hashed_Sets;
with Ada.Containers.Vectors;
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

   package Unit_Sets is new Ada.Containers.Hashed_Sets
     (Element_Type        => Unit_Id,
      Hash                => A95_Ids.Hash,
      Equivalent_Elements => "=");

   package Unit_Pair_Vecs is new Ada.Containers.Vectors (Positive, Unit_Id);

   package Adj_Maps is new Ada.Containers.Hashed_Maps
     (Key_Type        => Unit_Id,
      Element_Type    => Asis.Store.Unit_Vecs.Vector,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=",
      "="             => Asis.Store.Unit_Vecs."=");

   package Deg_Maps is new Ada.Containers.Hashed_Maps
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
      begin
         for Cand_Id of Asis.Store.Context_Units (Ctx_Id) loop
            declare
               Cand : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (Cand_Id);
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
      if U = Nil_Unit_Id then
         return;
      end if;
      for Existing of Vec loop
         if Existing = U then
            return;
         end if;
      end loop;
      Vec.Append (U);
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
      while Idx + 1 <= Natural (Pairs.Length) loop
         if Pairs.Element (Idx) = U and then Pairs.Element (Idx + 1) = Miss then
            return;
         end if;
         Idx := Idx + 2;
      end loop;
      Pairs.Append (U);
      Pairs.Append (Miss);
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
      for S of Rec.Supporters loop
         if Asis.Store.Unit_Valid (S) and then S /= U then
            declare
               S_Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (S);
            begin
               if S_Rec.Exists then
                  Append_Unique_Unit (Supporters, S);
               elsif S_Rec.Kind in A_Nonexistent_Declaration | A_Nonexistent_Body then
                  Append_Missing_Pair (Missing, U, S);
               end if;
            end;
         end if;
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
      for U of Seeds loop
         if Asis.Store.Unit_Valid (U) and then not Needed.Contains (U) then
            Needed.Insert (U);
            Queue.Append (U);
         end if;
      end loop;

      while Head <= Natural (Queue.Length) loop
         declare
            U     : constant Unit_Id := Queue.Element (Head);
            Rec   : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
            CU    : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
            Sups  : Asis.Store.Unit_Vecs.Vector;
         begin
            Head := Head + 1;

            Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Missing);
            for S of Sups loop
               if not Needed.Contains (S) then
                  Needed.Insert (S);
                  Queue.Append (S);
               end if;
            end loop;

            -- If U is a library unit declaration, its body (if present or required) is needed
            if Rec.Kind in A_Procedure | A_Function | A_Package
                         | A_Generic_Procedure | A_Generic_Function | A_Generic_Package
            then
               declare
                  Body_CU : constant Asis.Compilation_Unit :=
                    Corresponding_Body (CU, The_Context);
                  Body_Id : constant Unit_Id := Asis.Store.CU_Id (Body_CU);
               begin
                  if Body_Id /= Nil_Unit_Id and then Body_Id /= U then
                     if Exists (Body_CU) then
                        if not Needed.Contains (Body_Id) then
                           Needed.Insert (Body_Id);
                           Queue.Append (Body_Id);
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
                  for Sub_CU of Subs loop
                     declare
                        Sub_Id : constant Unit_Id := Asis.Store.CU_Id (Sub_CU);
                     begin
                        if Exists (Sub_CU) then
                           if not Needed.Contains (Sub_Id) then
                              Needed.Insert (Sub_Id);
                              Queue.Append (Sub_Id);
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
      for U of Asis.Store.Context_Units (Ctx_Id) loop
         if Selected.Contains (U) and then Is_Standard_Unit (U) then
            Append_Unique_Unit (Nodes, U);
         end if;
      end loop;
      for U of Asis.Store.Context_Units (Ctx_Id) loop
         if Selected.Contains (U) then
            Append_Unique_Unit (Nodes, U);
         end if;
      end loop;
      for U of Selected loop
         Append_Unique_Unit (Nodes, U);
      end loop;

      for U of Nodes loop
         In_Deg.Insert (U, 0);
      end loop;

      for U of Nodes loop
         if Adj.Contains (U) then
            for V of Adj.Element (U) loop
               if Selected.Contains (V) and then V /= U then
                  In_Deg.Replace (V, In_Deg.Element (V) + 1);
               end if;
            end loop;
         end if;
      end loop;

      -- Kahn's algorithm preserving deterministic order (Standard first)
      loop
         declare
            Picked : Unit_Id := Nil_Unit_Id;
         begin
            for U of Nodes loop
               if not Placed.Contains (U) and then In_Deg.Element (U) = 0 then
                  Picked := U;
                  exit;
               end if;
            end loop;

            exit when Picked = Nil_Unit_Id;

            Placed.Insert (Picked);
            Consistent.Append (Picked);

            if Adj.Contains (Picked) then
               for V of Adj.Element (Picked) loop
                  if Selected.Contains (V) and then V /= Picked then
                     declare
                        Cur : constant Natural := In_Deg.Element (V);
                     begin
                        if Cur > 0 then
                           In_Deg.Replace (V, Cur - 1);
                        end if;
                     end;
                  end if;
               end loop;
            end if;
         end;
      end loop;

      -- Extract circular dependencies among remaining unplaced nodes
      if Natural (Placed.Length) < Natural (Nodes.Length) then
         declare
            Visited_All : Unit_Sets.Set;
            On_Stack    : Unit_Sets.Set;
            Stack       : Asis.Store.Unit_Vecs.Vector;
            Reported    : Unit_Sets.Set;

            procedure DFS (U : Unit_Id) is
            begin
               Visited_All.Insert (U);
               On_Stack.Insert (U);
               Stack.Append (U);

               if Adj.Contains (U) then
                  for V of Adj.Element (U) loop
                     if Selected.Contains (V) and then not Placed.Contains (V) and then V /= U then
                        if On_Stack.Contains (V) then
                           -- Found cycle starting at V on Stack
                           declare
                              Start_Idx : Natural := 0;
                              Already   : Boolean := True;
                           begin
                              for I in 1 .. Natural (Stack.Length) loop
                                 if Stack.Element (I) = V then
                                    Start_Idx := I;
                                    exit;
                                 end if;
                              end loop;

                              if Start_Idx > 0 then
                                 for I in Start_Idx .. Natural (Stack.Length) loop
                                    if not Reported.Contains (Stack.Element (I)) then
                                       Already := False;
                                       exit;
                                    end if;
                                 end loop;

                                 if not Already then
                                    for I in Start_Idx .. Natural (Stack.Length) loop
                                       declare
                                          A : constant Unit_Id := Stack.Element (I);
                                          B : constant Unit_Id :=
                                            (if I < Natural (Stack.Length)
                                             then Stack.Element (I + 1)
                                             else V);
                                       begin
                                          Circular.Append (A);
                                          Circular.Append (B);
                                          Reported.Include (A);
                                       end;
                                    end loop;
                                 end if;
                              end if;
                           end;
                        elsif not Visited_All.Contains (V) then
                           DFS (V);
                        end if;
                     end if;
                  end loop;
               end if;

               Stack.Delete_Last;
               On_Stack.Delete (U);
            end DFS;
         begin
            for U of Nodes loop
               if not Placed.Contains (U) and then not Visited_All.Contains (U) then
                  DFS (U);
               end if;
            end loop;
         end;
      end if;

      declare
         Cons_Len : constant ASIS_Natural := ASIS_Natural (Consistent.Length);
         Miss_Len : constant ASIS_Natural := ASIS_Natural (Missing.Length);
         Circ_Len : constant ASIS_Natural := ASIS_Natural (Circular.Length);
         Result   : Relationship
           (Consistent_Length   => Cons_Len,
            Inconsistent_Length => 0,
            Missing_Length      => Miss_Len,
            Circular_Length     => Circ_Len);
      begin
         for I in 1 .. Natural (Consistent.Length) loop
            Result.Consistent (List_Index (I)) :=
              Asis.Store.Make_CU (Ctx_Id, Consistent.Element (I));
         end loop;
         for I in 1 .. Natural (Missing.Length) loop
            Result.Missing (List_Index (I)) :=
              Asis.Store.Make_CU (Ctx_Id, Missing.Element (I));
         end loop;
         for I in 1 .. Natural (Circular.Length) loop
            Result.Circular (List_Index (I)) :=
              Asis.Store.Make_CU (Ctx_Id, Circular.Element (I));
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
      if Adj.Contains (Src) then
         declare
            Vec : Asis.Store.Unit_Vecs.Vector := Adj.Element (Src);
         begin
            Append_Unique_Unit (Vec, Dst);
            Adj.Replace (Src, Vec);
         end;
      else
         declare
            Vec : Asis.Store.Unit_Vecs.Vector;
         begin
            Vec.Append (Dst);
            Adj.Insert (Src, Vec);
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

      for CU of Compilation_Units loop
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
      end loop;

      if Relation in Descendants | Dependents then
         for CU of Dependent_Units loop
            if not Is_Appropriate_Unit (CU) then
               Asis.Implementation.Set_Status
                 (Status    => Asis.Errors.Value_Error,
                  Diagnosis => "Asis.Compilation_Units.Relations.Semantic_Dependence_Order: Inappropriate Dependent_Unit");
               raise Asis.Exceptions.ASIS_Inappropriate_Compilation_Unit;
            end if;
         end loop;
      end if;

      if Seeds.Is_Empty then
         return Nil_Relationship;
      end if;

      case Relation is
         when Ancestors =>
            declare
               Queue : Asis.Store.Unit_Vecs.Vector := Seeds;
               Head  : Positive := 1;
            begin
               for U of Seeds loop
                  Selected.Include (U);
               end loop;

               while Head <= Natural (Queue.Length) loop
                  declare
                     U   : constant Unit_Id := Queue.Element (Head);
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
                             and then not Selected.Contains (Decl_Id)
                           then
                              Selected.Insert (Decl_Id);
                              Queue.Append (Decl_Id);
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
                                 if not Selected.Contains (Par_Id) then
                                    Selected.Insert (Par_Id);
                                    Queue.Append (Par_Id);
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
                                 if not Selected.Contains (Par_Id) then
                                    Selected.Insert (Par_Id);
                                    Queue.Append (Par_Id);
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
               Queue : Asis.Store.Unit_Vecs.Vector := Seeds;
               Head  : Positive := 1;
            begin
               for U of Seeds loop
                  Selected.Include (U);
               end loop;

               while Head <= Natural (Queue.Length) loop
                  declare
                     U   : constant Unit_Id := Queue.Element (Head);
                     Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
                     CU  : constant Asis.Compilation_Unit := Asis.Store.Make_CU (Ctx_Id, U);
                  begin
                     Head := Head + 1;

                     if Rec.Kind in A_Package | A_Generic_Package | A_Package_Instance then
                        declare
                           Kids : constant Asis.Compilation_Unit_List :=
                             Corresponding_Children (CU, The_Context);
                        begin
                           for Kid_CU of Kids loop
                              declare
                                 Kid_Id : constant Unit_Id := Asis.Store.CU_Id (Kid_CU);
                              begin
                                 if Exists (Kid_CU) and then not Selected.Contains (Kid_Id) then
                                    Selected.Insert (Kid_Id);
                                    Queue.Append (Kid_Id);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;

                     if Rec.Kind in A_Procedure | A_Function | A_Package
                                  | A_Generic_Procedure | A_Generic_Function | A_Generic_Package
                     then
                        declare
                           B_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Body (CU, The_Context);
                           B_Id : constant Unit_Id := Asis.Store.CU_Id (B_CU);
                        begin
                           if Exists (B_CU) and then B_Id /= Nil_Unit_Id
                             and then not Selected.Contains (B_Id)
                           then
                              Selected.Insert (B_Id);
                              Queue.Append (B_Id);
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
               for U of Seeds loop
                  Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Missing);
                  for S of Sups loop
                     if not Selected.Contains (S) then
                        Selected.Insert (S);
                        Queue.Append (S);
                     end if;
                  end loop;
               end loop;

               while Head <= Natural (Queue.Length) loop
                  declare
                     U : constant Unit_Id := Queue.Element (Head);
                  begin
                     Head := Head + 1;
                     Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Missing);
                     for S of Sups loop
                        if not Selected.Contains (S) then
                           Selected.Insert (S);
                           Queue.Append (S);
                        end if;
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
            begin
               for U of Asis.Store.Context_Units (Ctx_Id) loop
                  declare
                     Rec  : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
                     Sups : Asis.Store.Unit_Vecs.Vector;
                  begin
                     if Rec.Exists and then Rec.Kind /= A_Configuration_Compilation then
                        Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Tmp_Miss);
                        for S of Sups loop
                           Add_Edge (Rev_Adj, S, U);
                        end loop;
                     end if;
                  end;
               end loop;

               for U of Seeds loop
                  if Rev_Adj.Contains (U) then
                     for D of Rev_Adj.Element (U) loop
                        if not Selected.Contains (D) then
                           Selected.Insert (D);
                           Queue.Append (D);
                        end if;
                     end loop;
                  end if;
               end loop;

               while Head <= Natural (Queue.Length) loop
                  declare
                     U : constant Unit_Id := Queue.Element (Head);
                  begin
                     Head := Head + 1;
                     if Rev_Adj.Contains (U) then
                        for D of Rev_Adj.Element (U) loop
                           if not Selected.Contains (D) then
                              Selected.Insert (D);
                              Queue.Append (D);
                           end if;
                        end loop;
                     end if;
                  end;
               end loop;
            end;

         when Family =>
            declare
               Queue : Asis.Store.Unit_Vecs.Vector := Seeds;
               Head  : Positive := 1;
            begin
               for U of Seeds loop
                  Selected.Include (U);
               end loop;

               while Head <= Natural (Queue.Length) loop
                  declare
                     U   : constant Unit_Id := Queue.Element (Head);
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
                             and then not Selected.Contains (Decl_Id)
                           then
                              Selected.Insert (Decl_Id);
                              Queue.Append (Decl_Id);
                           end if;
                        end;
                     end if;

                     if Rec.Kind in A_Procedure | A_Function | A_Package
                                  | A_Generic_Procedure | A_Generic_Function | A_Generic_Package
                     then
                        declare
                           Body_CU : constant Asis.Compilation_Unit :=
                             Corresponding_Body (CU, The_Context);
                           Body_Id : constant Unit_Id := Asis.Store.CU_Id (Body_CU);
                        begin
                           if Body_Id /= Nil_Unit_Id and then Body_Id /= U then
                              if Exists (Body_CU) then
                                 if not Selected.Contains (Body_Id) then
                                    Selected.Insert (Body_Id);
                                    Queue.Append (Body_Id);
                                 end if;
                              else
                                 Append_Missing_Pair (Missing, U, Body_Id);
                              end if;
                           end if;
                        end;
                     end if;

                     if Rec.Kind in A_Package | A_Generic_Package | A_Package_Instance then
                        declare
                           Kids : constant Asis.Compilation_Unit_List :=
                             Corresponding_Children (CU, The_Context);
                        begin
                           for Kid_CU of Kids loop
                              declare
                                 Kid_Id : constant Unit_Id := Asis.Store.CU_Id (Kid_CU);
                              begin
                                 if Exists (Kid_CU) and then not Selected.Contains (Kid_Id) then
                                    Selected.Insert (Kid_Id);
                                    Queue.Append (Kid_Id);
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
                           for Sub_CU of Subs loop
                              declare
                                 Sub_Id : constant Unit_Id := Asis.Store.CU_Id (Sub_CU);
                              begin
                                 if Exists (Sub_CU) then
                                    if not Selected.Contains (Sub_Id) then
                                       Selected.Insert (Sub_Id);
                                       Queue.Append (Sub_Id);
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
      if Relation in Descendants | Dependents and then Dependent_Units'Length > 0 then
         declare
            Dep_Seeds : Asis.Store.Unit_Vecs.Vector;
            Limit_Set : Unit_Sets.Set;
            Tmp_Miss  : Unit_Pair_Vecs.Vector;
            Filtered  : Unit_Sets.Set;
         begin
            for CU of Dependent_Units loop
               declare
                  Mapped : constant Unit_Id := Map_Unit_To_Context (CU, Ctx_Id);
               begin
                  if Mapped /= Nil_Unit_Id then
                     Append_Unique_Unit (Dep_Seeds, Mapped);
                  end if;
               end;
            end loop;

            Compute_Needed_Set (Dep_Seeds, The_Context, Ctx_Id, Limit_Set, Tmp_Miss);
            for U of Selected loop
               if Limit_Set.Contains (U) then
                  Filtered.Insert (U);
               end if;
            end loop;
            Selected := Filtered;
         end;
      end if;

      -- Build induced semantic dependence graph (Supporter -> Dependent)
      for U of Selected loop
         declare
            Sups     : Asis.Store.Unit_Vecs.Vector;
            Tmp_Miss : Unit_Pair_Vecs.Vector;
         begin
            Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Tmp_Miss);
            for S of Sups loop
               if Selected.Contains (S) then
                  Add_Edge (Adj, S, U);
               end if;
            end loop;
         end;
      end loop;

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

      for CU of Compilation_Units loop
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
      end loop;

      if Seeds.Is_Empty then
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
      for U of Selected loop
         declare
            Rec      : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
            Sups     : Asis.Store.Unit_Vecs.Vector;
            Tmp_Miss : Unit_Pair_Vecs.Vector;
         begin
            Collect_Direct_Supporters (U, The_Context, Ctx_Id, Sups, Tmp_Miss);
            for S of Sups loop
               if Selected.Contains (S) then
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
                             and then Selected.Contains (B_Id)
                             and then B_Id /= U
                             and then Rec.Kind not in A_Subunit
                           then
                              Add_Edge (Adj, B_Id, U);
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end loop;

            -- Inspect context clauses for pragma Elaborate / Elaborate_All
            for I in 1 .. Asis.Store.List_Length (Rec.Context_Clauses) loop
               declare
                  Clause_Id : constant Node_Id := Asis.Store.List_Item (Rec.Context_Clauses, I);
                  CRec      : constant Asis.Store.Node_Rec := Asis.Store.Get_Node (Clause_Id);
               begin
                  if CRec.Elem_Kind = A_Pragma
                    and then CRec.Pragma_Kind in An_Elaborate_Pragma | An_Elaborate_All_Pragma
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
                                    if T_Body /= Nil_Unit_Id and then Selected.Contains (T_Body) then
                                       Add_Edge (Adj, T_Body, U);
                                    elsif T_Spec /= Nil_Unit_Id and then Selected.Contains (T_Spec) then
                                       Add_Edge (Adj, T_Spec, U);
                                    end if;
                                 else
                                    -- Elaborate_All: U depends on all needed units of target
                                    declare
                                       Elab_Seeds : Asis.Store.Unit_Vecs.Vector;
                                       Elab_Set   : Unit_Sets.Set;
                                       Elab_Miss  : Unit_Pair_Vecs.Vector;
                                    begin
                                       if T_Spec /= Nil_Unit_Id then
                                          Elab_Seeds.Append (T_Spec);
                                       end if;
                                       if T_Body /= Nil_Unit_Id then
                                          Elab_Seeds.Append (T_Body);
                                       end if;
                                       Compute_Needed_Set
                                         (Elab_Seeds, The_Context, Ctx_Id, Elab_Set, Elab_Miss);
                                       for E_U of Elab_Set loop
                                          if Selected.Contains (E_U) and then E_U /= U then
                                             Add_Edge (Adj, E_U, U);
                                          end if;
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
      end loop;

      return Build_Relationship (Ctx_Id, Selected, Adj, Missing);
   end Elaboration_Order;

end Asis.Compilation_Units.Relations;
