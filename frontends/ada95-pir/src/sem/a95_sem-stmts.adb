-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 5, 9, and 11 statement and exception handler legality checking.

with Ada.Containers.Vectors;
with Asis; use Asis;
with A95_Univ; use A95_Univ;
with A95_Sem.Decls;
with A95_Sem.Exprs; use A95_Sem.Exprs;
with A95_Sem.Scopes; use A95_Sem.Scopes;
with A95_Sem.Types; use A95_Sem.Types;

package body A95_Sem.Stmts is

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Simple_Ident_Name (N : Node_Id) return Name_Id is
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
      end if;
      return Rec.Name;
   end Simple_Ident_Name;

   function First_Real_Stmt (Slice : List_Slice) return Node_Id is
   begin
      for I in 1 .. List_Length (Slice) loop
         declare
            Item : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (Item) and then Get_Node (Item).Elem_Kind = A_Statement then
               return Item;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end First_Real_Stmt;

   -- RM 9.5.2(14), 9.7.1(10): Return enclosing task declaration if directly inside
   -- a task body (not separated by a nested subprogram/package/protected/entry body).
   function Enclosing_Task_Body (S : Sem_Context) return Node_Id is
   begin
      for I in reverse 1 .. Natural (S.Scopes.Length) loop
         case S.Scopes (I).Kind is
            when SK_Task =>
               return S.Scopes (I).Owner_Node;
            when SK_Subprogram | SK_Package_Vis | SK_Package_Priv |
                 SK_Package_Body | SK_Protected | SK_Entry =>
               return Nil_Node_Id;
            when others =>
               null;
         end case;
      end loop;
      return Nil_Node_Id;
   end Enclosing_Task_Body;

   procedure Analyze_Stmt_Seq
     (S                 : in out Sem_Context;
      Stmts             : List_Slice;
      Err_Node          : Node_Id;
      Require_Non_Empty : Boolean := True);

   -- Resolve a dotted or simple name node to its target defining name
   function Resolve_Entity_Def (S : Sem_Context; Name_Node : Node_Id) return Node_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Name_Node) then
         return Nil_Node_Id;
      end if;
      Rec := Get_Node (Name_Node);
      if Node_Valid (Rec.Sem_Def) then
         return Rec.Sem_Def;
      end if;
      if Rec.Elem_Kind = An_Expression then
         if Rec.Expr_Kind = An_Identifier then
            declare
               Cands : constant Node_Vecs.Vector := Lookup_Direct (S, Rec.Name);
            begin
               if not Cands.Is_Empty then
                  return Cands.First_Element;
               end if;
            end;
         elsif Rec.Expr_Kind = A_Selected_Component
           and then Node_Valid (Rec.C1)
           and then Node_Valid (Rec.C2)
         then
            declare
               Pref_Def  : constant Node_Id := Resolve_Entity_Def (S, Rec.C1);
               Pref_Decl : Node_Id := Nil_Node_Id;
               Owner     : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Pref_Def) then
                  Pref_Decl := Decl_Of_Def_Name (Pref_Def);
               end if;
               if Node_Valid (Pref_Decl) then
                  declare
                     PR : constant Node_Rec := Get_Node (Pref_Decl);
                  begin
                     if PR.Decl_Kind in
                       A_Package_Declaration | A_Package_Body_Declaration |
                       A_Generic_Package_Declaration
                     then
                        Owner := Pref_Decl;
                     elsif PR.Decl_Kind in
                       A_Package_Renaming_Declaration | A_Package_Instantiation |
                       A_Formal_Package_Declaration |
                       A_Formal_Package_Declaration_With_Box
                     then
                        Owner := (if Node_Valid (PR.Sem_Decl) then PR.Sem_Decl else Pref_Decl);
                     elsif Node_Valid (PR.Sem_Type) then
                        Owner := Full_Type_Decl (PR.Sem_Type);
                     else
                        Owner := Pref_Decl;
                     end if;
                  end;
                  declare
                     Inc_Priv : constant Boolean := Can_See_Private_Part (S, Owner);
                     Cands    : constant Node_Vecs.Vector :=
                       Lookup_Selected (S, Owner, Get_Node (Rec.C2).Name, Include_Priv => Inc_Priv);
                  begin
                     if not Cands.Is_Empty then
                        return Cands.First_Element;
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;
      return Nil_Node_Id;
   end Resolve_Entity_Def;

   -- View-aware limitedness check (RM 7.5(2-7)): inside a package's private part
   -- or body (or child private/body, or generic package private part), a private
   -- type (or composite type containing it) whose full view is visible takes its
   -- limitedness from the full view.
   function Is_Limited_In_View_Impl
     (S     : Sem_Context;
      T     : Node_Id;
      Depth : Natural) return Boolean
   is
      Cur  : Node_Id := T;
      Base : Node_Id;
      Full : Node_Id;

      function Trait_Has_Lim (Tr : Trait_Kinds) return Boolean is
        (Tr in A_Limited_Trait | A_Limited_Private_Trait |
               An_Abstract_Limited_Trait | An_Abstract_Limited_Private_Trait);

      function Rec_Slice_Limited_In_View (Items : List_Slice) return Boolean is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               It : constant Node_Id := List_Item (Items, I);
            begin
               if Node_Valid (It) then
                  declare
                     IR : constant Node_Rec := Get_Node (It);
                  begin
                     if IR.Elem_Kind = A_Declaration
                       and then IR.Decl_Kind = A_Component_Declaration
                       and then Node_Valid (IR.Sem_Type)
                       and then Is_Limited_In_View_Impl (S, IR.Sem_Type, Depth + 1)
                     then
                        return True;
                     elsif IR.Elem_Kind = A_Definition
                       and then IR.Def_Kind = A_Variant_Part
                     then
                        for V in 1 .. List_Length (IR.L1) loop
                           declare
                              Var : constant Node_Id := List_Item (IR.L1, V);
                           begin
                              if Node_Valid (Var)
                                and then Rec_Slice_Limited_In_View (Get_Node (Var).L2)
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
      end Rec_Slice_Limited_In_View;
   begin
      if Depth > 16 then
         return False;
      end if;
      for Step in 1 .. 16 loop
         if not Node_Valid (Cur) then
            return False;
         end if;
         Base := Base_Type_Decl (Cur);
         if Node_Valid (Base) and then Is_Class_Wide (Base) then
            Base := Specific_Type_Of (Base);
         end if;
         if Node_Valid (Base)
           and then Get_Node (Base).Decl_Kind in
             A_Private_Type_Declaration | A_Private_Extension_Declaration
         then
            declare
               Owner_Pkg : constant Node_Id := Get_Node (Base).Parent;
               Can_See   : Boolean := False;
            begin
               if Node_Valid (Owner_Pkg) then
                  Can_See := Can_See_Private_Part (S, Owner_Pkg);
                  if not Can_See then
                     for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                        declare
                           Sc     : constant Scope_Rec := S.Scopes.Element (I);
                           Sc_Own : Node_Id := Sc.Owner_Node;
                        begin
                           if Sc.Kind = SK_Package_Body
                             and then Node_Valid (Sc_Own)
                             and then Get_Node (Sc_Own).Decl_Kind = A_Package_Body_Declaration
                             and then Node_Valid (Get_Node (Sc_Own).Sem_Decl)
                           then
                              Sc_Own := Get_Node (Sc_Own).Sem_Decl;
                           end if;
                           if Sc_Own = Owner_Pkg
                             and then (Sc.Kind = SK_Package_Body
                                       or else (S.In_Private_Part and then Sc.Kind = SK_Generic))
                           then
                              Can_See := True;
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
               end if;
               if Can_See then
                  Full := Full_Type_Decl (Base);
                  if Node_Valid (Full) and then Full /= Base then
                     Cur := Full;
                  else
                     return Is_Limited (Cur);
                  end if;
               else
                  return Is_Limited (Cur);
               end if;
            end;
         elsif Node_Valid (Base)
           and then Get_Node (Base).Decl_Kind = An_Ordinary_Type_Declaration
           and then Node_Valid (Get_Node (Base).C2)
           and then Get_Node (Get_Node (Base).C2).Def_Kind = A_Type_Definition
         then
            declare
               VR : constant Node_Rec := Get_Node (Get_Node (Base).C2);
            begin
               if VR.Type_Kind in
                 An_Unconstrained_Array_Definition | A_Constrained_Array_Definition
               then
                  -- RM 7.3.1(3): An array type that was limited at its declaration site
                  -- only becomes nonlimited within its own immediate declarative region.
                  if Get_Node (Base).Is_Limited then
                     declare
                        Own    : constant Node_Id := Get_Node (Base).Parent;
                        In_Reg : Boolean := False;
                     begin
                        if Node_Valid (Own) then
                           for Sc of S.Scopes loop
                              if Sc.Owner_Node = Own
                                or else (Node_Valid (Sc.Owner_Node)
                                         and then (Get_Node (Sc.Owner_Node).Sem_Decl = Own
                                                   or else Get_Node (Sc.Owner_Node).Sem_Body = Own))
                              then
                                 In_Reg := True;
                                 exit;
                              end if;
                           end loop;
                        end if;
                        if not In_Reg then
                           return True;
                        end if;
                     end;
                  end if;
                  return Is_Limited_In_View_Impl (S, Array_Component_Type (Base), Depth + 1);
               elsif VR.Type_Kind in
                 A_Record_Type_Definition | A_Tagged_Record_Type_Definition
                 and then not Trait_Has_Lim (VR.Trait_Kind)
                 and then Node_Valid (VR.C1)
                 and then Get_Node (VR.C1).Def_Kind = A_Record_Definition
               then
                  return Rec_Slice_Limited_In_View (Get_Node (VR.C1).L1);
               elsif VR.Type_Kind = A_Derived_Record_Extension_Definition
                 and then not Trait_Has_Lim (VR.Trait_Kind)
               then
                  if Node_Valid (VR.Sem_Type)
                    and then Is_Limited_In_View_Impl (S, VR.Sem_Type, Depth + 1)
                  then
                     return True;
                  end if;
                  if Node_Valid (VR.C2)
                    and then Get_Node (VR.C2).Def_Kind = A_Record_Definition
                  then
                     return Rec_Slice_Limited_In_View (Get_Node (VR.C2).L1);
                  end if;
                  return False;
               elsif VR.Type_Kind = A_Derived_Type_Definition
                 and then not Trait_Has_Lim (VR.Trait_Kind)
                 and then Node_Valid (VR.Sem_Type)
               then
                  return Is_Limited_In_View_Impl (S, VR.Sem_Type, Depth + 1);
               else
                  return Is_Limited (Cur);
               end if;
            end;
         else
            return Is_Limited (Cur);
         end if;
      end loop;
      return Is_Limited (Cur);
   end Is_Limited_In_View_Impl;

   function Is_Limited_In_View (S : Sem_Context; T : Node_Id) return Boolean is
     (Is_Limited_In_View_Impl (S, T, 0));

   -- Resolve an exception name and unwind renamings to both the base exception
   -- declaration and the base defining identifier (distinguishing E1, E2 : exception)
   function Resolve_Exception_Name
     (S         : in out Sem_Context;
      Name_Node : Node_Id;
      Base_Exc  : out Node_Id;
      Base_Def  : out Node_Id) return Boolean
   is
      Def      : Node_Id;
      Decl     : Node_Id := Nil_Node_Id;
      Cur_Decl : Node_Id;
      Cur_Def  : Node_Id;
   begin
      Base_Exc := Nil_Node_Id;
      Base_Def := Nil_Node_Id;
      if not Node_Valid (Name_Node) then
         return False;
      end if;

      -- RM 12.3(11, 18): Inside a generic instantiation, an exception name that
      -- resolved in the generic template to an exception declared outside the
      -- generic template keeps denoting that outer exception, even if a local
      -- homograph exception exists at the instantiation site (cc3007a).
      declare
         NR : constant Node_Rec := Get_Node (Name_Node);
      begin
         if NR.Is_Part_Of_Instance and then Node_Valid (NR.Sem_Inst_From) then
            declare
               Orig_R   : constant Node_Rec := Get_Node (NR.Sem_Inst_From);
               Orig_Def : constant Node_Id  := Orig_R.Sem_Def;
               Orig_D   : constant Node_Id  :=
                 (if Node_Valid (Orig_R.Sem_Decl) then Orig_R.Sem_Decl
                  elsif Node_Valid (Orig_Def) then Decl_Of_Def_Name (Orig_Def)
                  else Nil_Node_Id);
               In_Tmpl  : Boolean := False;
            begin
               if Node_Valid (Orig_D)
                 and then Get_Node (Orig_D).Elem_Kind = A_Declaration
                 and then Get_Node (Orig_D).Decl_Kind in
                   An_Exception_Declaration | An_Exception_Renaming_Declaration
               then
                  declare
                     Cur_P : Node_Id := Orig_D;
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
                              In_Tmpl := True;
                              exit;
                           end if;
                        end;
                        for Sc of S.Scopes loop
                           if Node_Valid (Sc.Owner_Node) then
                              declare
                                 ORec : constant Node_Rec := Get_Node (Sc.Owner_Node);
                                 Tmpl : Node_Id := Nil_Node_Id;
                              begin
                                 if ORec.Is_Part_Of_Instance and then Node_Valid (ORec.Sem_Inst_From) then
                                    Tmpl := ORec.Sem_Inst_From;
                                 elsif ORec.Decl_Kind in
                                   A_Package_Instantiation
                                   | A_Procedure_Instantiation
                                   | A_Function_Instantiation
                                   and then Node_Valid (ORec.Sem_Extra)
                                 then
                                    Tmpl := Get_Node (ORec.Sem_Extra).Sem_Inst_From;
                                 end if;
                                 if Node_Valid (Tmpl)
                                   and then (Cur_P = Tmpl
                                             or else Cur_P = Get_Node (Tmpl).Sem_Body
                                             or else Cur_P = Get_Node (Tmpl).Sem_Decl)
                                 then
                                    In_Tmpl := True;
                                    exit;
                                 end if;
                              end;
                           end if;
                        end loop;
                        exit when In_Tmpl;
                        Cur_P := Get_Node (Cur_P).Parent;
                     end loop;
                  end;
                  if not In_Tmpl then
                     Decl := Orig_D;
                     Def  := (if Node_Valid (Orig_Def) then Orig_Def else First_Def_Name (Orig_D));
                  end if;
               end if;
            end;
         end if;
      end;

      if not Node_Valid (Decl) then
         Def := Resolve_Entity_Def (S, Name_Node);
         if Node_Valid (Def) then
            Decl := Decl_Of_Def_Name (Def);
         end if;
      end if;

      if not Node_Valid (Decl) then
         declare
            Ignored : constant Node_Id := Resolve_Name (S, Name_Node);
            pragma Unreferenced (Ignored);
            NRec    : constant Node_Rec := Get_Node (Name_Node);
         begin
            if Node_Valid (NRec.Sem_Decl) then
               Decl := NRec.Sem_Decl;
               Def  := NRec.Sem_Def;
            elsif Node_Valid (NRec.Sem_Def) then
               Def  := NRec.Sem_Def;
               Decl := Decl_Of_Def_Name (Def);
            end if;
         end;
      end if;

      if not Node_Valid (Decl)
        or else Get_Node (Decl).Elem_Kind /= A_Declaration
        or else Get_Node (Decl).Decl_Kind not in
          An_Exception_Declaration | An_Exception_Renaming_Declaration
      then
         Sem_Error (S, Name_Node, "expected an exception name (RM 11.2/11.3)");
         return False;
      end if;

      -- Decorate the name node with semantic links
      declare
         NRec : Node_Rec := Get_Node (Name_Node);
      begin
         NRec.Sem_Def  := Def;
         NRec.Sem_Decl := Decl;
         Set_Node (Name_Node, NRec);
      end;

      -- Unwind exception renamings to detect duplicate exception choices (RM 11.2(8))
      -- tracking the ultimate defining identifier so multi-identifier declarations
      -- (E1, E2 : exception) remain distinct.
      Cur_Decl := Decl;
      Cur_Def  := Def;
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur_Decl);
         declare
            CR : constant Node_Rec := Get_Node (Cur_Decl);
         begin
            if CR.Decl_Kind = An_Exception_Renaming_Declaration then
               declare
                  Next_Def  : Node_Id := Nil_Node_Id;
                  Next_Decl : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (CR.C2) and then Node_Valid (Get_Node (CR.C2).Sem_Def) then
                     Next_Def := Get_Node (CR.C2).Sem_Def;
                     Next_Decl := Decl_Of_Def_Name (Next_Def);
                  elsif Node_Valid (CR.Sem_Def) and then CR.Sem_Def /= Cur_Def then
                     Next_Def := CR.Sem_Def;
                     Next_Decl := Decl_Of_Def_Name (Next_Def);
                  elsif Node_Valid (CR.Sem_Decl) and then CR.Sem_Decl /= Cur_Decl then
                     Next_Decl := CR.Sem_Decl;
                     Next_Def  := First_Def_Name (Next_Decl);
                  end if;
                  exit when not Node_Valid (Next_Decl) or else Next_Decl = Cur_Decl;
                  Cur_Decl := Next_Decl;
                  if Node_Valid (Next_Def) then
                     Cur_Def := Next_Def;
                  end if;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      Base_Exc := Cur_Decl;
      Base_Def := (if Node_Valid (Cur_Def) then Cur_Def else Cur_Decl);
      return True;
   end Resolve_Exception_Name;

   -- Check whether LHS target of an assignment is a writable variable
   -- and not a protected component inside a protected function (RM 5.2, 9.5.1(2))
   procedure Check_Assignment_Target
     (S      : in out Sem_Context;
      Target : Node_Id)
   is
      Cur        : Node_Id := Target;
      Thru_Deref : Boolean := False;
      Deref_Const : Boolean := False;
   begin
      if not Node_Valid (Target) then
         return;
      end if;

      -- Walk down to the root name while checking dereferences
      for Step in 1 .. 64 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            exit when CR.Elem_Kind /= An_Expression;
            case CR.Expr_Kind is
               when An_Explicit_Dereference =>
                  if Node_Valid (CR.C1) then
                     declare
                        PT : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                     begin
                        if Node_Valid (PT) and then Is_Access_Constant (PT) then
                           Deref_Const := True;
                        end if;
                     end;
                  end if;
                  Thru_Deref := True;
                  exit;

               when An_Indexed_Component | A_Slice =>
                  if Node_Valid (CR.C1) then
                     declare
                        PT : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                     begin
                        if Node_Valid (PT) and then Is_Access (PT) then
                           if Is_Access_Constant (PT) then
                              Deref_Const := True;
                           end if;
                           Thru_Deref := True;
                           exit;
                        end if;
                     end;
                  end if;
                  Cur := CR.C1;

               when A_Selected_Component =>
                  -- Check if selector is a discriminant (never writable directly, RM 3.7)
                  if Node_Valid (CR.C2) and then Node_Valid (Get_Node (CR.C2).Sem_Def) then
                     declare
                        Sel_Decl : constant Node_Id :=
                          Decl_Of_Def_Name (Get_Node (CR.C2).Sem_Def);
                     begin
                        if Node_Valid (Sel_Decl)
                          and then Get_Node (Sel_Decl).Decl_Kind =
                            A_Discriminant_Specification
                        then
                           Sem_Error
                             (S, Cur, "cannot assign directly to a discriminant (RM 5.2)");
                           return;
                        end if;
                     end;
                  end if;

                  -- Check implicit dereference through access prefix
                  if Node_Valid (CR.C1) then
                     declare
                        PT : constant Node_Id := Get_Node (CR.C1).Sem_Type;
                     begin
                        if Node_Valid (PT) and then Is_Access (PT) then
                           if Is_Access_Constant (PT) then
                              Deref_Const := True;
                           end if;
                           Thru_Deref := True;
                           exit;
                        end if;
                     end;
                  end if;

                  -- If prefix is a package/unit/block, stop at selector
                  if Node_Valid (CR.C1) and then Node_Valid (Get_Node (CR.C1).Sem_Decl) then
                     declare
                        PK : constant Declaration_Kinds :=
                          Get_Node (Get_Node (CR.C1).Sem_Decl).Decl_Kind;
                     begin
                        if PK in A_Package_Declaration | A_Package_Body_Declaration |
                                 A_Package_Renaming_Declaration | A_Package_Instantiation |
                                 A_Formal_Package_Declaration |
                                 A_Formal_Package_Declaration_With_Box
                        then
                           Cur := CR.C2;
                           exit;
                        end if;
                     end;
                  end if;
                  Cur := CR.C1;

               when A_Type_Conversion =>
                  Cur := CR.C2;

               when A_Parenthesized_Expression =>
                  Sem_Error (S, Cur, "parenthesized expression is not a variable (RM 5.2)");
                  return;

               when A_Function_Call =>
                  Sem_Error (S, Cur, "function call result is not a writable variable (RM 5.2)");
                  return;

               when others =>
                  exit;
            end case;
         end;
      end loop;

      if Deref_Const then
         Sem_Error (S, Target, "cannot assign through access-to-constant value (RM 3.10)");
         return;
      end if;

      if Thru_Deref or else not Node_Valid (Cur) then
         return;
      end if;

      declare
         CR   : constant Node_Rec := Get_Node (Cur);
         Def  : constant Node_Id  := CR.Sem_Def;
         Decl : Node_Id := CR.Sem_Decl;
      begin
         if not Node_Valid (Decl) and then Node_Valid (Def) then
            Decl := Decl_Of_Def_Name (Def);
         end if;
         if not Node_Valid (Decl) then
            return;
         end if;

         declare
            DR : constant Node_Rec := Get_Node (Decl);
         begin
            -- RM 9.5.1(2): Inside a protected function, private components of the
            -- protected object are constant views and cannot be modified.
            if not S.Subp_Stack.Is_Empty
              and then S.Subp_Stack.Last_Element.Is_Prot_Func
              and then DR.Decl_Kind = A_Component_Declaration
            then
               declare
                  Prot_Node : constant Node_Id := S.Subp_Stack.Last_Element.Parent_Prot;
                  Par       : Node_Id := DR.Parent;
               begin
                  -- Walk up component's parent to see if it belongs to Parent_Prot
                  for Step in 1 .. 8 loop
                     exit when not Node_Valid (Par);
                     if Par = Prot_Node then
                        Sem_Error
                          (S, Target,
                           "cannot modify protected component inside a protected function (RM 9.5.1(2))");
                        return;
                     end if;
                     Par := Get_Node (Par).Parent;
                  end loop;
               end;
            end if;

            case DR.Decl_Kind is
               when A_Constant_Declaration | A_Deferred_Constant_Declaration |
                    An_Integer_Number_Declaration | A_Real_Number_Declaration =>
                  Sem_Error (S, Target, "cannot assign to a constant (RM 5.2)");
               when A_Loop_Parameter_Specification =>
                  Sem_Error (S, Target, "cannot assign to a loop parameter (RM 5.5)");
               when An_Entry_Index_Specification =>
                  Sem_Error (S, Target, "cannot assign to an entry index (RM 9.5.2)");
               when A_Discriminant_Specification =>
                  Sem_Error (S, Target, "cannot assign to a discriminant (RM 3.7)");
               when A_Choice_Parameter_Specification =>
                  Sem_Error (S, Target, "cannot assign to an exception choice parameter (RM 11.2)");
               when A_Parameter_Specification =>
                  if DR.Mode_Kind in A_Default_In_Mode | An_In_Mode then
                     Sem_Error (S, Target, "cannot assign to an 'in' parameter (RM 6.2)");
                  end if;
               when A_Formal_Object_Declaration =>
                  if DR.Mode_Kind in A_Default_In_Mode | An_In_Mode then
                     Sem_Error (S, Target, "cannot assign to an 'in' generic formal object (RM 12.4)");
                  end if;
               when An_Object_Renaming_Declaration =>
                  if DR.Is_Constant or else (Node_Valid (Def) and then Get_Node (Def).Is_Constant) then
                     Sem_Error (S, Target, "cannot assign to a constant renaming (RM 8.5.1)");
                  end if;
               when others =>
                  if DR.Is_Constant or else (Node_Valid (Def) and then Get_Node (Def).Is_Constant) then
                     Sem_Error (S, Target, "assignment target is not a writable variable (RM 5.2)");
                  end if;
            end case;
         end;
      end;
   end Check_Assignment_Target;

   -- =========================================================================
   -- Discrete Choice Interval Checking for Case Statements (RM 5.4)
   -- =========================================================================

   type Disc_Interval is record
      Lo   : Big_Int;
      Hi   : Big_Int;
      Node : Node_Id := Nil_Node_Id;
   end record;

   package Interval_Vecs is new Ada.Containers.Vectors (Positive, Disc_Interval);

   function Static_Val_To_Big (SV : Static_Val; Ok : out Boolean) return Big_Int is
   begin
      case SV.Kind is
         when SV_Int =>
            Ok := True;
            return SV.Int_Val;
         when SV_Enum =>
            Ok := True;
            return From_I64 (SV.Enum_Pos);
         when others =>
            Ok := False;
            return Zero;
      end case;
   end Static_Val_To_Big;

   -- Extract static [Lo .. Hi] of a discrete type/subtype declaration
   procedure Get_Discrete_Bounds
     (S      : Sem_Context;
      T_Decl : Node_Id;
      Lo     : out Big_Int;
      Hi     : out Big_Int;
      Ok     : out Boolean)
   is
      Cur : Node_Id := T_Decl;
   begin
      Lo := Zero;
      Hi := Zero;
      Ok := False;
      for Step in 1 .. 32 loop
         exit when not Node_Valid (Cur);
         if Has_Sem (Cur) then
            declare
               Info : constant Sem_Info_Rec := Get_Sem (S, Cur);
               Ok1, Ok2 : Boolean;
            begin
               if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                  Lo := Static_Val_To_Big (Info.Static_Lo, Ok1);
                  Hi := Static_Val_To_Big (Info.Static_Hi, Ok2);
                  if Ok1 and then Ok2 then
                     Ok := True;
                     return;
                  end if;
               elsif Info.Has_Modulus then
                  Lo := Zero;
                  Hi := Info.Modulus - One;
                  Ok := True;
                  return;
               end if;
            end;
         end if;

         -- Check enum literal list directly as fallback
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (CR.C2)
              and then Get_Node (CR.C2).Type_Kind = An_Enumeration_Type_Definition
            then
               declare
                  Cnt : constant Natural := List_Length (Get_Node (CR.C2).L1);
               begin
                  if Cnt > 0 then
                     Lo := Zero;
                     Hi := From_I64 (Integer_64 (Cnt - 1));
                     Ok := True;
                     return;
                  end if;
               end;
            end if;
            if CR.Decl_Kind = A_Subtype_Declaration
              and then Node_Valid (CR.Sem_Type)
              and then CR.Sem_Type /= Cur
            then
               Cur := CR.Sem_Type;
            else
               exit;
            end if;
         end;
      end loop;
   end Get_Discrete_Bounds;

   procedure Add_Case_Interval
     (S         : in out Sem_Context;
      Intervals : in out Interval_Vecs.Vector;
      Lo, Hi    : Big_Int;
      Choice_N  : Node_Id)
   is
   begin
      -- Null range (Lo > Hi) covers no values and cannot conflict
      if Lo > Hi then
         return;
      end if;

      for Existing of Intervals loop
         if not (Hi < Existing.Lo or else Lo > Existing.Hi) then
            Sem_Error
              (S, Choice_N,
               "duplicate or overlapping choice in case statement (RM 5.4)");
            return;
         end if;
      end loop;

      Intervals.Append ((Lo => Lo, Hi => Hi, Node => Choice_N));
   end Add_Case_Interval;

   procedure Check_Case_Coverage
     (S         : in out Sem_Context;
      Stmt      : Node_Id;
      Intervals : Interval_Vecs.Vector;
      Exp_Lo    : Big_Int;
      Exp_Hi    : Big_Int)
   is
      Sorted : Interval_Vecs.Vector := Intervals;
      Cur_Lo : Big_Int;
      Cur_Hi : Big_Int;
   begin
      if Exp_Lo > Exp_Hi then
         -- Empty subtype range: trivially covered
         return;
      end if;

      if Sorted.Is_Empty then
         Sem_Error
           (S, Stmt,
            "case statement choices do not cover all values of selector subtype (RM 5.4)");
         return;
      end if;

      -- Insertion sort by Lo
      for I in 2 .. Natural (Sorted.Length) loop
         declare
            Key : constant Disc_Interval := Sorted (I);
            J   : Integer := I - 1;
         begin
            while J >= 1 and then Sorted (J).Lo > Key.Lo loop
               Sorted.Replace_Element (J + 1, Sorted (J));
               J := J - 1;
            end loop;
            Sorted.Replace_Element (J + 1, Key);
         end;
      end loop;

      -- Merge contiguous/overlapping intervals and check coverage of [Exp_Lo .. Exp_Hi]
      Cur_Lo := Sorted (1).Lo;
      Cur_Hi := Sorted (1).Hi;
      for I in 2 .. Natural (Sorted.Length) loop
         if Sorted (I).Lo <= Cur_Hi + One then
            if Sorted (I).Hi > Cur_Hi then
               Cur_Hi := Sorted (I).Hi;
            end if;
         else
            if Cur_Lo <= Exp_Lo and then Cur_Hi >= Exp_Hi then
               return;
            end if;
            Cur_Lo := Sorted (I).Lo;
            Cur_Hi := Sorted (I).Hi;
         end if;
      end loop;

      if not (Cur_Lo <= Exp_Lo and then Cur_Hi >= Exp_Hi) then
         Sem_Error
           (S, Stmt,
            "case statement choices do not cover all values of selector subtype (RM 5.4)");
      end if;
   end Check_Case_Coverage;

   -- Evaluate a discrete range node into static [Lo .. Hi]
   procedure Eval_Discrete_Range_Bounds
     (S          : in out Sem_Context;
      Rng        : Node_Id;
      Expected_T : Node_Id;
      Lo         : out Big_Int;
      Hi         : out Big_Int;
      Is_Static  : out Boolean)
   is
      RRec : constant Node_Rec := Get_Node (Rng);
      RT   : constant Node_Id  := Resolve_Range (S, Rng, Expected_T => Expected_T);
      Ok1, Ok2 : Boolean := False;
   begin
      Lo := Zero;
      Hi := Zero;
      Is_Static := False;

      if RRec.Elem_Kind = A_Definition
        and then RRec.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition | A_Constraint
      then
         if RRec.Disc_Range_Kind = A_Discrete_Simple_Expression_Range
           or else RRec.Constraint_Kind = A_Simple_Expression_Range
         then
            declare
               SV_Lo : constant Static_Val := Eval_Static (S, RRec.C1);
               SV_Hi : constant Static_Val := Eval_Static (S, RRec.C2);
            begin
               Lo := Static_Val_To_Big (SV_Lo, Ok1);
               Hi := Static_Val_To_Big (SV_Hi, Ok2);
               Is_Static := Ok1 and then Ok2;
               return;
            end;
         elsif RRec.Disc_Range_Kind = A_Discrete_Subtype_Indication then
            if Node_Valid (Expected_T) and then Node_Valid (RT)
              and then not Types_Match (S, RT, Expected_T)
            then
               Sem_Error
                 (S, Rng,
                  "case choice subtype does not match selector type (RM 5.4)");
            end if;
            if Node_Valid (RRec.C2) then
               Eval_Discrete_Range_Bounds (S, RRec.C2, Expected_T, Lo, Hi, Is_Static);
               -- RM 3.5(4), 4.9(26, 34-35), 5.4(5): static subtype_indication choice
               -- must have a static subtype mark and a non-null range must lie within its bounds.
               if Is_Static and then Node_Valid (RT) then
                  declare
                     Full_RT : constant Node_Id := Full_Type_Decl (RT);
                     Mark_St : constant Boolean :=
                       Get_Node (RT).Is_Static_Subtype
                       or else (Node_Valid (Full_RT)
                                and then Get_Node (Full_RT).Is_Static_Subtype);
                  begin
                     if Mark_St then
                        declare
                           Sub_Lo, Sub_Hi : Big_Int;
                           Sub_Ok         : Boolean;
                        begin
                           Get_Discrete_Bounds (S, RT, Sub_Lo, Sub_Hi, Sub_Ok);
                           if Sub_Ok and then Lo <= Hi
                             and then (Lo < Sub_Lo or else Hi > Sub_Hi)
                           then
                              Sem_Error
                                (S, Rng,
                                 "static range constraint is incompatible with subtype bounds (RM 3.5(4), 4.9(35))");
                           end if;
                        end;
                     else
                        Is_Static := False;
                     end if;
                  end;
               end if;
               return;
            elsif Node_Valid (RT) then
               Get_Discrete_Bounds (S, RT, Lo, Hi, Is_Static);
               declare
                  Full_RT : constant Node_Id := Full_Type_Decl (RT);
               begin
                  if not Get_Node (RT).Is_Static_Subtype
                    and then not (Node_Valid (Full_RT)
                                  and then Get_Node (Full_RT).Is_Static_Subtype)
                  then
                     Is_Static := False;
                  end if;
               end;
               return;
            end if;
         elsif RRec.Disc_Range_Kind = A_Discrete_Range_Attribute_Reference
           or else RRec.Constraint_Kind = A_Range_Attribute_Reference
         then
            if Node_Valid (RRec.C3) and then Has_Sem (RRec.C3) then
               declare
                  Info : constant Sem_Info_Rec := Get_Sem (S, RRec.C3);
               begin
                  if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                     Lo := Static_Val_To_Big (Info.Static_Lo, Ok1);
                     Hi := Static_Val_To_Big (Info.Static_Hi, Ok2);
                     Is_Static := Ok1 and then Ok2;
                     return;
                  end if;
               end;
            end if;
            if Node_Valid (RT) then
               Get_Discrete_Bounds (S, RT, Lo, Hi, Is_Static);
               return;
            end if;
         end if;
      end if;

      if Has_Sem (Rng) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Rng);
         begin
            if Info.Has_Static_Lo and then Info.Has_Static_Hi then
               Lo := Static_Val_To_Big (Info.Static_Lo, Ok1);
               Hi := Static_Val_To_Big (Info.Static_Hi, Ok2);
               Is_Static := Ok1 and then Ok2;
            end if;
         end;
      end if;
   end Eval_Discrete_Range_Bounds;

   -- RM 4.9(26): Generic formal types and types derived from them are non-static
   function Is_Formal_Discrete_Type (T : Node_Id) return Boolean is
      FT : constant Node_Id := Full_Type_Decl (T);
      RT : constant Node_Id := Root_Type_Decl (T);
   begin
      if not Node_Valid (FT) then
         return False;
      end if;
      if Get_Node (FT).Decl_Kind = A_Formal_Type_Declaration then
         return True;
      end if;
      if Node_Valid (RT) and then Get_Node (RT).Decl_Kind = A_Formal_Type_Declaration then
         return True;
      end if;
      return False;
   end Is_Formal_Discrete_Type;

   -- Extract static [Lo .. Hi] from an already-resolved discrete range or range
   -- constraint node (without re-resolving or emitting errors).
   procedure Try_Extract_Static_Range_Node
     (S         : in out Sem_Context;
      Rng       : Node_Id;
      Lo        : out Big_Int;
      Hi        : out Big_Int;
      Is_Static : out Boolean)
   is
      RRec     : Node_Rec;
      Ok1, Ok2 : Boolean := False;
   begin
      Lo        := Zero;
      Hi        := Zero;
      Is_Static := False;
      if not Node_Valid (Rng) then
         return;
      end if;

      RRec := Get_Node (Rng);
      if RRec.Elem_Kind = A_Definition
        and then RRec.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition | A_Constraint
      then
         if RRec.Disc_Range_Kind = A_Discrete_Simple_Expression_Range
           or else RRec.Constraint_Kind = A_Simple_Expression_Range
         then
            declare
               SV_Lo : constant Static_Val := Eval_Static (S, RRec.C1);
               SV_Hi : constant Static_Val := Eval_Static (S, RRec.C2);
            begin
               Lo := Static_Val_To_Big (SV_Lo, Ok1);
               Hi := Static_Val_To_Big (SV_Hi, Ok2);
               Is_Static := Ok1 and then Ok2;
               return;
            end;

         elsif RRec.Disc_Range_Kind = A_Discrete_Subtype_Indication then
            declare
               Mark_T : Node_Id := RRec.Sem_Type;
               Full_M : Node_Id;
               Mark_St : Boolean := False;
            begin
               if not Node_Valid (Mark_T) and then Node_Valid (RRec.C1) then
                  Mark_T := Get_Node (RRec.C1).Sem_Type;
               end if;
               if not Node_Valid (Mark_T) or else Is_Formal_Discrete_Type (Mark_T) then
                  return;
               end if;
               Full_M := Full_Type_Decl (Mark_T);
               Mark_St :=
                 Get_Node (Mark_T).Is_Static_Subtype
                 or else (Node_Valid (Full_M) and then Get_Node (Full_M).Is_Static_Subtype);
               if not Mark_St then
                  return;
               end if;
               if Node_Valid (RRec.C2) then
                  Try_Extract_Static_Range_Node (S, RRec.C2, Lo, Hi, Is_Static);
               else
                  Get_Discrete_Bounds (S, Mark_T, Lo, Hi, Is_Static);
               end if;
               return;
            end;

         elsif RRec.Disc_Range_Kind = A_Discrete_Range_Attribute_Reference
           or else RRec.Constraint_Kind = A_Range_Attribute_Reference
         then
            if Has_Sem (Rng) then
               declare
                  Info : constant Sem_Info_Rec := Get_Sem (S, Rng);
               begin
                  if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                     Lo := Static_Val_To_Big (Info.Static_Lo, Ok1);
                     Hi := Static_Val_To_Big (Info.Static_Hi, Ok2);
                     Is_Static := Ok1 and then Ok2;
                     return;
                  end if;
               end;
            end if;
            if Node_Valid (RRec.C3) and then Has_Sem (RRec.C3) then
               declare
                  Info : constant Sem_Info_Rec := Get_Sem (S, RRec.C3);
               begin
                  if Info.Has_Static_Lo and then Info.Has_Static_Hi then
                     Lo := Static_Val_To_Big (Info.Static_Lo, Ok1);
                     Hi := Static_Val_To_Big (Info.Static_Hi, Ok2);
                     Is_Static := Ok1 and then Ok2;
                     return;
                  end if;
               end;
            end if;
            return;
         end if;
      end if;

      if Has_Sem (Rng) then
         declare
            Info : constant Sem_Info_Rec := Get_Sem (S, Rng);
         begin
            if Info.Has_Static_Lo and then Info.Has_Static_Hi then
               Lo := Static_Val_To_Big (Info.Static_Lo, Ok1);
               Hi := Static_Val_To_Big (Info.Static_Hi, Ok2);
               Is_Static := Ok1 and then Ok2;
            end if;
         end;
      end if;
   end Try_Extract_Static_Range_Node;

   -- RM 5.4(7) + 4.9(26): Extract static nominal subtype bounds for a case
   -- selecting expression, handling inline constrained object/constant/component
   -- declarations (`I : Integer range 1 .. 5;`) and `for` loop parameters
   -- (`for K in 1 .. 5 loop`, `for K in Sub range L .. R loop`, `for K in Arr'Range`).
   procedure Extract_Nominal_Static_Bounds
     (S           : in out Sem_Context;
      Sel_Expr    : Node_Id;
      Sel_T       : Node_Id;
      Sub_Static  : out Boolean;
      Exp_Lo      : out Big_Int;
      Exp_Hi      : out Big_Int;
      Has_Exp_Rng : out Boolean)
   is
      C1_Rec : constant Node_Rec := Get_Node (Sel_Expr);
      Decl   : Node_Id := Nil_Node_Id;
   begin
      Sub_Static  := False;
      Exp_Lo      := Zero;
      Exp_Hi      := Zero;
      Has_Exp_Rng := False;

      if Is_Formal_Discrete_Type (Sel_T) then
         return;
      end if;

      -- Locate denoted declaration for identifier / selected component names
      if C1_Rec.Elem_Kind = An_Expression then
         if C1_Rec.Expr_Kind = An_Identifier then
            Decl := C1_Rec.Sem_Decl;
            if not Node_Valid (Decl) and then Node_Valid (C1_Rec.Sem_Def) then
               Decl := Decl_Of_Def_Name (C1_Rec.Sem_Def);
            end if;
         elsif C1_Rec.Expr_Kind = A_Selected_Component and then Node_Valid (C1_Rec.C2) then
            declare
               S2 : constant Node_Rec := Get_Node (C1_Rec.C2);
            begin
               Decl := S2.Sem_Decl;
               if not Node_Valid (Decl) and then Node_Valid (S2.Sem_Def) then
                  Decl := Decl_Of_Def_Name (S2.Sem_Def);
               end if;
            end;
         end if;
      end if;

      if Node_Valid (Decl) and then Get_Node (Decl).Elem_Kind = A_Declaration then
         declare
            DR : constant Node_Rec := Get_Node (Decl);
         begin
            -- Case 1: `for` loop parameter (RM 5.5(4))
            if DR.Decl_Kind = A_Loop_Parameter_Specification then
               if Node_Valid (DR.C1) then
                  Try_Extract_Static_Range_Node (S, DR.C1, Exp_Lo, Exp_Hi, Sub_Static);
                  Has_Exp_Rng := Sub_Static;
               end if;
               return;
            end if;

            -- Case 2: Variable / constant / component with inline subtype constraint
            if DR.Decl_Kind in
                 A_Variable_Declaration | A_Constant_Declaration | A_Component_Declaration
              and then Node_Valid (DR.C1)
              and then Get_Node (DR.C1).Elem_Kind = A_Definition
              and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (DR.C1).C2)
            then
               declare
                  Full_Sel : constant Node_Id := Full_Type_Decl (Sel_T);
                  Mark_St  : constant Boolean :=
                    Get_Node (Sel_T).Is_Static_Subtype
                    or else (Node_Valid (Full_Sel)
                             and then Get_Node (Full_Sel).Is_Static_Subtype);
               begin
                  if Mark_St then
                     Try_Extract_Static_Range_Node
                       (S, Get_Node (DR.C1).C2, Exp_Lo, Exp_Hi, Sub_Static);
                     Has_Exp_Rng := Sub_Static;
                  end if;
               end;
               return;
            end if;
         end;
      end if;

      -- Case 3: Standard named/qualified/converted static subtype
      declare
         Eff_T : Node_Id := Sel_T;
      begin
         -- RM 7.3(5), 5.4: Unwrap a private type whose full view is visible here
         if Node_Valid (Eff_T)
           and then Get_Node (Eff_T).Decl_Kind in
             A_Private_Type_Declaration | A_Private_Extension_Declaration
           and then Can_See_Private_Part (S, Get_Node (Eff_T).Parent)
         then
            Eff_T := Full_Type_Decl (Eff_T);
         end if;
         Sub_Static := Get_Node (Eff_T).Is_Static_Subtype;
         if not Sub_Static and then Has_Sem (Eff_T) then
            declare
               Info : constant Sem_Info_Rec := Get_Sem (S, Eff_T);
            begin
               Sub_Static := (Info.Has_Static_Lo and then Info.Has_Static_Hi)
                 or else Info.Has_Modulus;
            end;
         end if;
         if Sub_Static then
            Get_Discrete_Bounds (S, Eff_T, Exp_Lo, Exp_Hi, Has_Exp_Rng);
         end if;
      end;
   end Extract_Nominal_Static_Bounds;

   -- =========================================================================
   -- Specific Statement Analyzers
   -- =========================================================================

   procedure Analyze_Assignment (S : in out Sem_Context; Stmt : Node_Id) is
      Rec   : constant Node_Rec := Get_Node (Stmt);
      LHS_T : Node_Id;
      RHS_T : Node_Id;
   begin
      if not Node_Valid (Rec.C1) or else not Node_Valid (Rec.C2) then
         return;
      end if;

      LHS_T := Resolve_Name (S, Rec.C1, Require_Var => True);
      Check_Assignment_Target (S, Rec.C1);

      if Node_Valid (LHS_T) and then Is_Limited_In_View (S, LHS_T) then
         Sem_Error (S, Stmt, "assignment is not allowed for a limited type (RM 5.2)");
      end if;

      RHS_T := Resolve_Expr (S, Rec.C2, Expected_T => LHS_T);
      if Node_Valid (LHS_T) and then Node_Valid (RHS_T)
        and then not Types_Match (S, RHS_T, LHS_T)
      then
         Sem_Error
           (S, Rec.C2,
            "expression type does not match assignment target type (RM 5.2)");
      end if;
   end Analyze_Assignment;

   procedure Analyze_If (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : constant Node_Rec := Get_Node (Stmt);
   begin
      for I in 1 .. List_Length (Rec.L1) loop
         declare
            P : constant Node_Id := List_Item (Rec.L1, I);
         begin
            if Node_Valid (P) then
               declare
                  PR : constant Node_Rec := Get_Node (P);
               begin
                  case PR.Path_Kind is
                     when An_If_Path | An_Elsif_Path =>
                        Resolve_Condition (S, PR.C1);
                        Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                     when An_Else_Path =>
                        Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                     when others =>
                        null;
                  end case;
               end;
            end if;
         end;
      end loop;
   end Analyze_If;

   procedure Analyze_Case (S : in out Sem_Context; Stmt : Node_Id) is
      Rec         : constant Node_Rec := Get_Node (Stmt);
      Sel_T       : Node_Id := Nil_Node_Id;
      Seen_Others : Boolean := False;
      Intervals   : Interval_Vecs.Vector;
      Has_Exp_Rng : Boolean := False;
      Exp_Lo      : Big_Int := Zero;
      Exp_Hi      : Big_Int := Zero;
      Sub_Static  : Boolean := False;
   begin
      if Node_Valid (Rec.C1) then
         Sel_T := Resolve_Expr (S, Rec.C1);
         if Node_Valid (Sel_T) and then not Is_Discrete (Sel_T) then
            Sem_Error (S, Rec.C1, "case expression must be of a discrete type (RM 5.4)");
            Sel_T := Nil_Node_Id;
         end if;
      end if;

      -- Determine expected coverage range (RM 5.4(7))
      if Node_Valid (Sel_T) then
         declare
            C1_Rec      : constant Node_Rec := Get_Node (Rec.C1);
            Use_Sub_Rng : Boolean := False;
         begin
            -- RM 5.4(7): only use static nominal subtype when selecting expression
            -- is a name (excluding parenthesized expressions), qualified expression,
            -- or type conversion.
            if C1_Rec.Elem_Kind = An_Expression then
               case C1_Rec.Expr_Kind is
                  when An_Identifier | An_Indexed_Component | A_Selected_Component |
                       An_Explicit_Dereference | A_Slice | An_Attribute_Reference |
                       A_Qualified_Expression | A_Type_Conversion =>
                     Use_Sub_Rng := True;
                  when A_Function_Call =>
                     Use_Sub_Rng := C1_Rec.Is_Prefix_Call;
                  when others =>
                     Use_Sub_Rng := False;
               end case;
            end if;

            if Use_Sub_Rng and then not Is_Universal_Int (S, Sel_T) then
               Extract_Nominal_Static_Bounds
                 (S, Rec.C1, Sel_T, Sub_Static, Exp_Lo, Exp_Hi, Has_Exp_Rng);
            else
               Sub_Static := False;
            end if;

            if not Sub_Static and then not Is_Universal_Int (S, Sel_T) then
               -- Non-static nominal subtype or non-name expression (e.g. parenthesized (X)):
               -- must cover the base subtype range (RM 5.4(7)) or have an 'others' choice.
               declare
                  Base_T : constant Node_Id := Base_Type_Decl (Sel_T);
               begin
                  if Node_Valid (Base_T) then
                     if Is_Enumeration (Base_T) or else Is_Modular_Integer (Base_T) then
                        Get_Discrete_Bounds
                          (S, Root_Type_Decl (Base_T), Exp_Lo, Exp_Hi, Has_Exp_Rng);
                     else
                        Get_Discrete_Bounds (S, Base_T, Exp_Lo, Exp_Hi, Has_Exp_Rng);
                        -- For user-defined signed integer types (`type T is range 1 .. 10;`),
                        -- T'Base is wider than the constrained first subtype range.
                        if Is_Signed_Integer (Base_T)
                          and then Base_T /= S.Std.Short_Short_Int
                          and then Base_T /= S.Std.Short_Int
                          and then Base_T /= S.Std.Integer_Decl
                          and then Base_T /= S.Std.Long_Int
                          and then Base_T /= S.Std.Long_Long_Int
                          and then Node_Valid (S.Std.Integer_Decl)
                        then
                           declare
                              Int_Lo, Int_Hi : Big_Int;
                              Int_Ok         : Boolean;
                           begin
                              Get_Discrete_Bounds
                                (S, S.Std.Integer_Decl, Int_Lo, Int_Hi, Int_Ok);
                              if Int_Ok then
                                 if not Has_Exp_Rng then
                                    Exp_Lo      := Int_Lo;
                                    Exp_Hi      := Int_Hi;
                                    Has_Exp_Rng := True;
                                 else
                                    if Int_Lo < Exp_Lo then
                                       Exp_Lo := Int_Lo;
                                    end if;
                                    if Int_Hi > Exp_Hi then
                                       Exp_Hi := Int_Hi;
                                    end if;
                                 end if;
                              end if;
                           end;
                        end if;
                     end if;
                  end if;
               end;
            end if;
         end;
      end if;

      for I in 1 .. List_Length (Rec.L1) loop
         declare
            P : constant Node_Id := List_Item (Rec.L1, I);
         begin
            if Node_Valid (P) then
               declare
                  PR : constant Node_Rec := Get_Node (P);
               begin
                  if PR.Elem_Kind = A_Pragma then
                     A95_Sem.Decls.Analyze_Pragma (S, P);
                  elsif PR.Elem_Kind = A_Path and then PR.Path_Kind = A_Case_Path then
                     if Seen_Others then
                        Sem_Error
                          (S, P,
                           "'others' alternative must be the last alternative in case statement (RM 5.4)");
                     end if;

                     declare
                        Choice_Count : constant Natural := List_Length (PR.L1);
                     begin
                        for J in 1 .. Choice_Count loop
                           declare
                              Ch   : constant Node_Id  := List_Item (PR.L1, J);
                              ChR  : Node_Rec;
                           begin
                              if Node_Valid (Ch) then
                                 ChR := Get_Node (Ch);
                                 if ChR.Elem_Kind = A_Definition
                                   and then ChR.Def_Kind = An_Others_Choice
                                 then
                                    if Choice_Count > 1 then
                                       Sem_Error
                                         (S, Ch,
                                          "'others' must appear alone in a case choice list (RM 5.4)");
                                    end if;
                                    Seen_Others := True;

                                 elsif ChR.Elem_Kind = A_Definition
                                   and then ChR.Def_Kind in
                                     A_Discrete_Range | A_Discrete_Subtype_Definition |
                                     A_Constraint
                                 then
                                    declare
                                       Lo, Hi : Big_Int;
                                       Is_St  : Boolean;
                                    begin
                                       Eval_Discrete_Range_Bounds (S, Ch, Sel_T, Lo, Hi, Is_St);
                                       if not Is_St then
                                          Sem_Error
                                            (S, Ch,
                                             "case statement range choice must be static (RM 5.4)");
                                       else
                                          if Has_Exp_Rng and then Sub_Static
                                            and then Lo <= Hi
                                            and then (Lo < Exp_Lo or else Hi > Exp_Hi)
                                          then
                                             Sem_Error
                                               (S, Ch,
                                                "case choice is outside the range of the static selector subtype (RM 5.4(9))");
                                          end if;
                                          Add_Case_Interval (S, Intervals, Lo, Hi, Ch);
                                       end if;
                                    end;

                                 else
                                    -- Could be a discrete subtype mark (e.g. `when Positive =>`)
                                    -- or a static discrete expression
                                    declare
                                       Handled_As_Subtype : Boolean := False;
                                    begin
                                       if ChR.Elem_Kind = An_Expression
                                         and then ChR.Expr_Kind in
                                           An_Identifier | A_Selected_Component
                                       then
                                          declare
                                             Def : constant Node_Id :=
                                               Resolve_Entity_Def (S, Ch);
                                             TD  : constant Node_Id :=
                                               (if Node_Valid (Def)
                                                then Decl_Of_Def_Name (Def)
                                                else Nil_Node_Id);
                                          begin
                                             if Node_Valid (TD)
                                               and then Get_Node (TD).Decl_Kind in
                                                 A_Type_Declaration | A_Subtype_Declaration |
                                                 A_Formal_Type_Declaration
                                             then
                                                Handled_As_Subtype := True;
                                                declare
                                                   Mark_T : constant Node_Id :=
                                                     Resolve_Subtype_Mark (S, Ch);
                                                   Lo, Hi : Big_Int;
                                                   Ok_B   : Boolean;
                                                begin
                                                   if Node_Valid (Sel_T) and then Node_Valid (Mark_T)
                                                     and then not Types_Match (S, Mark_T, Sel_T)
                                                   then
                                                      Sem_Error
                                                        (S, Ch,
                                                         "case subtype choice does not match selector type (RM 5.4)");
                                                   else
                                                      Get_Discrete_Bounds (S, Mark_T, Lo, Hi, Ok_B);
                                                      if not Ok_B then
                                                         Sem_Error
                                                           (S, Ch,
                                                            "case subtype choice must be static (RM 5.4)");
                                                      else
                                                         if Has_Exp_Rng and then Sub_Static
                                                           and then Lo <= Hi
                                                           and then (Lo < Exp_Lo or else Hi > Exp_Hi)
                                                         then
                                                            Sem_Error
                                                              (S, Ch,
                                                               "case subtype choice is outside the range of the static selector subtype (RM 5.4(9))");
                                                         end if;
                                                         Add_Case_Interval (S, Intervals, Lo, Hi, Ch);
                                                      end if;
                                                   end if;
                                                end;
                                             end if;
                                          end;
                                       end if;

                                       if not Handled_As_Subtype then
                                          declare
                                             Ch_T : constant Node_Id :=
                                               Resolve_Expr (S, Ch, Expected_T => Sel_T);
                                             SV   : constant Static_Val := Eval_Static (S, Ch);
                                             Val  : Big_Int;
                                             Ok_V : Boolean;
                                          begin
                                             if Node_Valid (Sel_T) and then Node_Valid (Ch_T)
                                               and then not Types_Match (S, Ch_T, Sel_T)
                                             then
                                                Sem_Error
                                                  (S, Ch,
                                                   "case choice type does not match selector type (RM 5.4)");
                                             else
                                                Val := Static_Val_To_Big (SV, Ok_V);
                                                if not Ok_V then
                                                   Sem_Error
                                                     (S, Ch,
                                                      "case choice expression must be static (RM 5.4)");
                                                else
                                                   if Has_Exp_Rng and then Sub_Static
                                                     and then (Val < Exp_Lo or else Val > Exp_Hi)
                                                   then
                                                      Sem_Error
                                                        (S, Ch,
                                                         "case choice is outside the range of the static selector subtype (RM 5.4(9))");
                                                   end if;
                                                   Add_Case_Interval (S, Intervals, Val, Val, Ch);
                                                end if;
                                             end if;
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end if;
                           end;
                        end loop;
                     end;

                     Analyze_Stmt_Seq (S, PR.L2, Err_Node => P, Require_Non_Empty => True);
                  end if;
               end;
            end if;
         end;
      end loop;

      if not Seen_Others and then Node_Valid (Sel_T) then
         if Has_Exp_Rng then
            Check_Case_Coverage (S, Stmt, Intervals, Exp_Lo, Exp_Hi);
         else
            Sem_Error
              (S, Stmt,
               "case statement with non-static selector subtype requires 'others' choice (RM 5.4)");
         end if;
      end if;
   end Analyze_Case;

   procedure Enter_Stmt_Label (S : in out Sem_Context; Lbl : Node_Id);

   procedure Analyze_Loop (S : in out Sem_Context; Stmt : Node_Id) is
      Rec     : constant Node_Rec := Get_Node (Stmt);
      L_Name  : Name_Id := Nil_Name_Id;
   begin
      if Node_Valid (Rec.C1) then
         L_Name := Simple_Ident_Name (Rec.C1);
         declare
            LRec : Node_Rec := Get_Node (Rec.C1);
         begin
            LRec.Sem_Decl := Stmt;
            Set_Node (Rec.C1, LRec);
         end;
         -- RM 5.1(12): Loop statement name is implicitly declared in innermost enclosing body/accept
         Enter_Stmt_Label (S, Rec.C1);
      end if;

      if Rec.Stmt_Kind = A_While_Loop_Statement and then Node_Valid (Rec.C2) then
         Resolve_Condition (S, Rec.C2);
      end if;

      Push_Scope (S, SK_Loop, Owner => Stmt, Bump_Acc => False);

      if Rec.Stmt_Kind = A_For_Loop_Statement and then Node_Valid (Rec.C2) then
         declare
            Spec_Rec : Node_Rec := Get_Node (Rec.C2);
            Iter_T   : Node_Id  := Nil_Node_Id;
            Loop_Def : constant Node_Id := First_Def_Name (Rec.C2);
         begin
            if Node_Valid (Spec_Rec.C1) then
               Iter_T := Resolve_Range (S, Spec_Rec.C1);
               -- RM 5.5(9): universal_integer discrete range defaults to Standard.Integer
               if Node_Valid (Iter_T) and then Is_Universal_Int (S, Iter_T) then
                  Iter_T := S.Std.Integer_Decl;
               end if;
               if Node_Valid (Iter_T) and then not Is_Discrete (Iter_T) then
                  Sem_Error
                    (S, Spec_Rec.C1,
                     "for loop discrete subtype definition must be discrete (RM 5.5)");
                  Iter_T := S.Std.Integer_Decl;
               end if;
            end if;

            Spec_Rec.Sem_Type    := Iter_T;
            Spec_Rec.Is_Constant := True;
            Set_Node (Rec.C2, Spec_Rec);

            if Node_Valid (Loop_Def) then
               declare
                  DRec : Node_Rec := Get_Node (Loop_Def);
               begin
                  DRec.Sem_Type    := Iter_T;
                  DRec.Sem_Decl    := Rec.C2;
                  DRec.Is_Constant := True;
                  Set_Node (Loop_Def, DRec);
               end;
               Enter_Decl (S, Loop_Def, Allow_Over => False, Check_Homo => True);
            end if;
         end;
      end if;

      S.Loop_Stack.Append ((Loop_Node => Stmt, Name_Id => L_Name));
      Analyze_Stmt_Seq (S, Rec.L1, Err_Node => Stmt, Require_Non_Empty => True);
      S.Loop_Stack.Delete_Last;

      Pop_Scope (S);
   end Analyze_Loop;

   procedure Analyze_Block (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : constant Node_Rec := Get_Node (Stmt);
   begin
      if Node_Valid (Rec.C1) then
         declare
            LRec : Node_Rec := Get_Node (Rec.C1);
         begin
            LRec.Sem_Decl := Stmt;
            Set_Node (Rec.C1, LRec);
         end;
         -- RM 5.1(12): Block statement name is implicitly declared in innermost enclosing body/accept
         Enter_Stmt_Label (S, Rec.C1);
      end if;

      Push_Scope (S, SK_Block, Owner => Stmt, Bump_Acc => True);

      A95_Sem.Decls.Analyze_Decl_List (S, Rec.L1, Is_Private => False);
      A95_Sem.Decls.Check_Completions (S, Rec.L1);
      Analyze_Stmt_Seq (S, Rec.L2, Err_Node => Stmt, Require_Non_Empty => True);
      Analyze_Handlers (S, Rec.L3);

      Pop_Scope (S);
   end Analyze_Block;

   procedure Analyze_Exit (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : Node_Rec := Get_Node (Stmt);
   begin
      if S.Loop_Stack.Is_Empty then
         Sem_Error (S, Stmt, "'exit' statement must appear inside a loop (RM 5.7)");
      elsif Node_Valid (Rec.C1) then
         declare
            Def   : constant Node_Id := Resolve_Entity_Def (S, Rec.C1);
            Decl  : constant Node_Id :=
              (if Node_Valid (Def) then Get_Node (Def).Sem_Decl else Nil_Node_Id);
            Found : Node_Id := Nil_Node_Id;
         begin
            -- RM 5.7(4): loop_name must lexically resolve to an enclosing loop_statement
            if Node_Valid (Decl)
              and then Get_Node (Decl).Elem_Kind = A_Statement
              and then Get_Node (Decl).Stmt_Kind in
                A_Loop_Statement | A_While_Loop_Statement | A_For_Loop_Statement
            then
               for I in reverse 1 .. Natural (S.Loop_Stack.Length) loop
                  if S.Loop_Stack (I).Loop_Node = Decl then
                     Found := Decl;
                     exit;
                  end if;
               end loop;
            end if;

            if not Node_Valid (Found) then
               Sem_Error (S, Rec.C1, "exit statement does not name an enclosing loop (RM 5.7)");
            else
               declare
                  CR : Node_Rec := Get_Node (Rec.C1);
               begin
                  CR.Sem_Def  := Get_Node (Found).C1;
                  CR.Sem_Decl := Found;
                  Set_Node (Rec.C1, CR);
               end;
               Rec.Sem_Decl := Found;
               Set_Node (Stmt, Rec);
            end if;
         end;
      else
         Rec.Sem_Decl := S.Loop_Stack.Last_Element.Loop_Node;
         Set_Node (Stmt, Rec);
      end if;

      if Node_Valid (Rec.C2) then
         Resolve_Condition (S, Rec.C2);
      end if;
   end Analyze_Exit;

   procedure Analyze_Goto (S : in out Sem_Context; Stmt : Node_Id) is
      Rec        : Node_Rec := Get_Node (Stmt);
      Label_Def  : Node_Id;
      Target_St  : Node_Id;
      Target_Par : Node_Id;
      Cur        : Node_Id;
      Reachable  : Boolean := False;
   begin
      if not Node_Valid (Rec.C1) then
         return;
      end if;

      Label_Def := Resolve_Entity_Def (S, Rec.C1);
      if not Node_Valid (Label_Def) then
         Sem_Error
           (S, Rec.C1,
            "undefined label '" & Name_Text (Simple_Ident_Name (Rec.C1))
            & "' in goto statement (RM 5.8)");
         return;
      end if;

      Target_St := Get_Node (Label_Def).Parent;
      if not Node_Valid (Target_St)
        or else Get_Node (Target_St).Elem_Kind /= A_Statement
        or else (Get_Node (Target_St).Stmt_Kind in
                   A_Loop_Statement | A_While_Loop_Statement |
                   A_For_Loop_Statement | A_Block_Statement
                 and then Get_Node (Target_St).C1 = Label_Def)
      then
         Sem_Error (S, Rec.C1, "goto target is not a statement label (RM 5.8)");
         return;
      end if;

      -- RM 5.8(5): Target statement must be in the same sequence of statements or
      -- an enclosing sequence of statements within the same innermost body/accept/handler
      -- (cannot transfer into a compound statement or out of a frame/handler into its handled body).
      Target_Par := Get_Node (Target_St).Parent;
      Cur := Get_Node (Stmt).Parent;
      for Step in 1 .. 128 loop
         exit when not Node_Valid (Cur);
         if Cur = Target_Par then
            Reachable := True;
            exit;
         end if;
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            -- Cannot jump out of a subprogram/package/task/entry body, accept body,
            -- or from an exception handler into its own handled sequence of statements
            if CR.Elem_Kind = A_Declaration then
               exit;
            elsif CR.Elem_Kind = A_Statement
              and then CR.Stmt_Kind = An_Accept_Statement
            then
               exit;
            elsif CR.Elem_Kind = An_Exception_Handler then
               -- Cannot jump from handler into the handled sequence of the same frame
               if CR.Parent = Target_Par then
                  exit;
               end if;
               -- Can jump out of a nested block's exception handler to an enclosing block
               if Node_Valid (CR.Parent)
                 and then Get_Node (CR.Parent).Elem_Kind /= A_Statement
               then
                  exit;
               end if;
            end if;
            Cur := CR.Parent;
         end;
      end loop;

      if not Reachable then
         Sem_Error
           (S, Rec.C1,
            "illegal goto target: cannot transfer into a compound statement or across frame/handler boundary (RM 5.8(5))");
         return;
      end if;

      declare
         CR : Node_Rec := Get_Node (Rec.C1);
      begin
         CR.Sem_Def  := Label_Def;
         CR.Sem_Decl := Target_St;
         Set_Node (Rec.C1, CR);
      end;
      Rec.Sem_Decl := Target_St;
      Set_Node (Stmt, Rec);
   end Analyze_Goto;

   procedure Analyze_Return (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : constant Node_Rec := Get_Node (Stmt);
   begin
      if S.Subp_Stack.Is_Empty then
         Sem_Error
           (S, Stmt,
            "'return' statement must appear inside a subprogram, entry, or accept body (RM 6.5)");
         return;
      end if;

      declare
         Idx : constant Positive := S.Subp_Stack.Last_Index;
         Ctx : Subp_Ctx := S.Subp_Stack (Idx);
      begin
         Ctx.Has_Return := True;
         S.Subp_Stack.Replace_Element (Idx, Ctx);

         if Ctx.Is_Function then
            if not Node_Valid (Rec.C1) then
               Sem_Error
                 (S, Stmt,
                  "return statement in a function must specify a return expression (RM 6.5)");
            else
               declare
                  Expr_T : constant Node_Id :=
                    Resolve_Expr (S, Rec.C1, Expected_T => Ctx.Ret_Type);
               begin
                  if Node_Valid (Expr_T) and then Node_Valid (Ctx.Ret_Type)
                    and then not Types_Match (S, Expr_T, Ctx.Ret_Type)
                  then
                     Sem_Error
                       (S, Rec.C1,
                        "return expression type does not match function result subtype (RM 6.5)");
                  end if;
               end;
            end if;
         else
            if Node_Valid (Rec.C1) then
               Sem_Error
                 (S, Rec.C1,
                  "return statement in a procedure or entry cannot have an expression (RM 6.5)");
            end if;
         end if;
      end;
   end Analyze_Return;

   -- RM 9.5.2(15): Check subtype conformance between an entry declaration and
   -- an accept statement. Delegates to Profiles_Conform when it supports
   -- An_Accept_Statement, and otherwise performs flattened RM 6.3.1(16)
   -- subtype conformance directly on Entry_Decl.L2 vs Stmt.L1.
   function Accept_Profiles_Conform
     (S          : Sem_Context;
      Entry_Decl : Node_Id;
      Stmt       : Node_Id) return Boolean
   is
      type Flat_Param is record
         Mode       : Mode_Kinds := An_In_Mode;
         Is_Access  : Boolean    := False;
         Param_Type : Node_Id    := Nil_Node_Id;
      end record;
      package FP_Vecs is new Ada.Containers.Vectors (Positive, Flat_Param);

      function Norm_Mode (M : Mode_Kinds) return Mode_Kinds is
      begin
         if M in Not_A_Mode | A_Default_In_Mode then
            return An_In_Mode;
         end if;
         return M;
      end Norm_Mode;

      procedure Flatten (Params : List_Slice; Out_P : out FP_Vecs.Vector) is
      begin
         Out_P.Clear;
         for I in 1 .. List_Length (Params) loop
            declare
               P : constant Node_Id := List_Item (Params, I);
            begin
               if Node_Valid (P) then
                  declare
                     PR     : constant Node_Rec := Get_Node (P);
                     Is_Acc : constant Boolean := (PR.Trait_Kind = An_Access_Definition_Trait);
                     PT     : Node_Id := PR.Sem_Type;
                     N_Cnt  : constant Natural := List_Length (PR.L1);
                  begin
                     if Is_Acc and then Node_Valid (PT)
                       and then Get_Node (PT).Is_Part_Of_Implicit
                       and then Is_Access_To_Object (PT)
                     then
                        PT := Designated_Type (PT);
                     end if;
                     if N_Cnt = 0 then
                        Out_P.Append
                          ((Mode       => Norm_Mode (PR.Mode_Kind),
                            Is_Access  => Is_Acc,
                            Param_Type => PT));
                     else
                        for J in 1 .. N_Cnt loop
                           Out_P.Append
                             ((Mode       => Norm_Mode (PR.Mode_Kind),
                               Is_Access  => Is_Acc,
                               Param_Type => PT));
                        end loop;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Flatten;

      P1, P2 : FP_Vecs.Vector;
   begin
      if Profiles_Conform (S, Stmt, Stmt, Conf_Type) then
         return Profiles_Conform (S, Entry_Decl, Stmt, Conf_Subtype);
      end if;

      if not Node_Valid (Entry_Decl) or else not Node_Valid (Stmt) then
         return False;
      end if;

      Flatten (Get_Node (Entry_Decl).L2, P1);
      Flatten (Get_Node (Stmt).L1, P2);

      if Natural (P1.Length) /= Natural (P2.Length) then
         return False;
      end if;

      for I in 1 .. Natural (P1.Length) loop
         declare
            A : constant Flat_Param := P1 (I);
            B : constant Flat_Param := P2 (I);
         begin
            if A.Is_Access /= B.Is_Access or else A.Mode /= B.Mode then
               return False;
            end if;
            if not Node_Valid (A.Param_Type) or else not Node_Valid (B.Param_Type) then
               return False;
            end if;
            if Is_Class_Wide (A.Param_Type) /= Is_Class_Wide (B.Param_Type) then
               return False;
            end if;
            if Full_Type_Decl (Specific_Type_Of (A.Param_Type)) /=
               Full_Type_Decl (Specific_Type_Of (B.Param_Type))
            then
               return False;
            end if;
            if not Subtypes_Statically_Match (S, A.Param_Type, B.Param_Type) then
               return False;
            end if;
         end;
      end loop;

      return True;
   end Accept_Profiles_Conform;

   procedure Analyze_Accept (S : in out Sem_Context; Stmt : Node_Id) is
      Rec        : Node_Rec := Get_Node (Stmt);
      Task_Node  : Node_Id  := Nil_Node_Id;
      Entry_Decl : Node_Id  := Nil_Node_Id;
      Entry_Def  : Node_Id  := Nil_Node_Id;
      Saved_Loops : Loop_Ctx_Vecs.Vector;
   begin
      -- Verify directly inside a task body (not inside a nested subprogram/package)
      Task_Node := Enclosing_Task_Body (S);

      if not Node_Valid (Task_Node) then
         Sem_Error
           (S, Stmt,
            "'accept' statement is only allowed directly inside a task body (RM 9.5.2)");
      end if;

      -- Analyze accept formal parameter types (for matching overloaded entries & conformance)
      for I in 1 .. List_Length (Rec.L1) loop
         declare
            P  : constant Node_Id := List_Item (Rec.L1, I);
            PR : Node_Rec;
            PT : Node_Id;
         begin
            if Node_Valid (P) then
               PR := Get_Node (P);
               PT := Resolve_Subtype_Mark (S, PR.C1);
               PR.Sem_Type      := PT;
               PR.Sem_Acc_Level := S.Cur_Acc_Level + 1;
               PR.Is_Constant   := (PR.Mode_Kind in A_Default_In_Mode | An_In_Mode);
               Set_Node (P, PR);
               for J in 1 .. List_Length (PR.L1) loop
                  declare
                     DN : constant Node_Id := List_Item (PR.L1, J);
                     DR : Node_Rec := Get_Node (DN);
                  begin
                     DR.Sem_Type      := PT;
                     DR.Sem_Decl      := P;
                     DR.Sem_Acc_Level := S.Cur_Acc_Level + 1;
                     DR.Is_Constant   := PR.Is_Constant;
                     Set_Node (DN, DR);
                  end;
               end loop;
            end if;
         end;
      end loop;

      -- Lookup matching entry declaration on the enclosing task
      if Node_Valid (Task_Node) and then Node_Valid (Rec.C1) then
         declare
            E_Name : constant Name_Id := Get_Node (Rec.C1).Name;
            Cands  : constant Node_Vecs.Vector :=
              Lookup_Selected (S, Task_Node, E_Name, Include_Priv => True);
         begin
            for Cand of Cands loop
               declare
                  CDecl : constant Node_Id := Decl_Of_Def_Name (Cand);
               begin
                  if Node_Valid (CDecl)
                    and then Get_Node (CDecl).Decl_Kind = An_Entry_Declaration
                  then
                     -- Prefer subtype-conformant candidate when overloaded
                     if Accept_Profiles_Conform (S, CDecl, Stmt) then
                        Entry_Decl := CDecl;
                        Entry_Def  := Cand;
                        exit;
                     elsif not Node_Valid (Entry_Decl) then
                        Entry_Decl := CDecl;
                        Entry_Def  := Cand;
                     end if;
                  end if;
               end;
            end loop;

            if not Node_Valid (Entry_Decl) then
               Sem_Error
                 (S, Rec.C1,
                  "no matching entry '" & Name_Text (E_Name) & "' in enclosing task (RM 9.5.2)");
            else
               declare
                  ER : Node_Rec := Get_Node (Rec.C1);
               begin
                  ER.Sem_Def  := Entry_Def;
                  ER.Sem_Decl := Entry_Decl;
                  Set_Node (Rec.C1, ER);
               end;
               Rec.Sem_Decl := Entry_Decl;
               Set_Node (Stmt, Rec);

               -- RM 9.5.2(15): An accept_statement shall not appear within another
               -- accept_statement that corresponds to the same entry (or entry family).
               for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                  declare
                     Sc : constant Scope_Rec := S.Scopes.Element (I);
                  begin
                     if Sc.Kind = SK_Accept
                       and then Node_Valid (Sc.Owner_Node)
                       and then Get_Node (Sc.Owner_Node).Sem_Decl = Entry_Decl
                     then
                        Sem_Error
                          (S, Stmt,
                           "nested accept statement for the same entry is not allowed (RM 9.5.2(15))");
                        exit;
                     elsif Sc.Kind = SK_Task then
                        exit;
                     end if;
                  end;
               end loop;

               -- Check entry family index presence/type
               declare
                  ED_Rec : constant Node_Rec := Get_Node (Entry_Decl);
               begin
                  if Node_Valid (ED_Rec.C1) then
                     if not Node_Valid (Rec.C2) then
                        Sem_Error
                          (S, Stmt,
                           "accept statement for entry family requires an entry index (RM 9.5.2)");
                     else
                        declare
                           Fam_T : constant Node_Id := Get_Node (ED_Rec.C1).Sem_Type;
                           Idx_T : constant Node_Id :=
                             Resolve_Expr (S, Rec.C2, Expected_T => Fam_T);
                        begin
                           if Node_Valid (Fam_T) and then Node_Valid (Idx_T)
                             and then not Types_Match (S, Idx_T, Fam_T)
                           then
                              Sem_Error
                                (S, Rec.C2,
                                 "accept entry index type does not match entry family subtype (RM 9.5.2)");
                           end if;
                        end;
                     end if;
                  elsif Node_Valid (Rec.C2) then
                     Sem_Error
                       (S, Rec.C2,
                        "entry index is not allowed for a single (non-family) entry (RM 9.5.2)");
                  end if;

                  -- RM 9.5.2(15): accept parameter profile must subtype-conform to entry declaration
                  if not Accept_Profiles_Conform (S, Entry_Decl, Stmt) then
                     Sem_Error
                       (S, Stmt,
                        "accept parameter profile does not subtype-conform to entry declaration (RM 9.5.2(15))");
                  end if;
               end;
            end if;
         end;
      end if;

      -- Analyze accept body in its own scope with parameters visible
      -- RM 11.3(3): accept_statement is a compound statement, not a body, so
      -- preserve S.In_Handler (bare 'raise;' inside accept in a handler is legal).
      declare
         Prev_In_Handler : constant Boolean := S.In_Handler;
      begin
         Saved_Loops := S.Loop_Stack;
         S.Loop_Stack.Clear;
         Push_Scope (S, SK_Accept, Owner => Stmt, Bump_Acc => True);

         for I in 1 .. List_Length (Rec.L1) loop
            declare
               P  : constant Node_Id := List_Item (Rec.L1, I);
               PR : Node_Rec;
            begin
               if Node_Valid (P) then
                  PR := Get_Node (P);
                  for J in 1 .. List_Length (PR.L1) loop
                     Enter_Decl (S, List_Item (PR.L1, J), Allow_Over => False, Check_Homo => True);
                  end loop;
               end if;
            end;
         end loop;

         S.Subp_Stack.Append
           ((Subp_Node      => Stmt,
             Is_Function    => False,
             Ret_Type       => Nil_Node_Id,
             Is_Prot_Func   => False,
             Is_Entry_Body  => False,
             Is_Accept_Body => True,
             Has_Return     => False,
             Parent_Prot    => Nil_Node_Id,
             Parent_Task    => Task_Node));

         Analyze_Stmt_Seq
           (S, Rec.L2, Err_Node => Stmt, Require_Non_Empty => List_Length (Rec.L3) > 0);
         Analyze_Handlers (S, Rec.L3);

         S.Subp_Stack.Delete_Last;
         Pop_Scope (S);
         S.In_Handler := Prev_In_Handler;
         S.Loop_Stack := Saved_Loops;
      end;
   end Analyze_Accept;

   procedure Analyze_Requeue (S : in out Sem_Context; Stmt : Node_Id) is
      Rec        : Node_Rec := Get_Node (Stmt);
      Encl_Entry : Node_Id  := Nil_Node_Id;
      Target_N   : Node_Id  := Rec.C1;
      Idx_Expr   : Node_Id  := Nil_Node_Id;
      Target_Def : Node_Id  := Nil_Node_Id;
      Target_Ent : Node_Id  := Nil_Node_Id;
   begin
      if S.Subp_Stack.Is_Empty
        or else (not S.Subp_Stack.Last_Element.Is_Entry_Body
                 and then not S.Subp_Stack.Last_Element.Is_Accept_Body)
      then
         Sem_Error
           (S, Stmt,
            "'requeue' statement is only allowed inside an accept statement or entry body (RM 9.5.4)");
         return;
      end if;

      declare
         Subp_N : constant Node_Id := S.Subp_Stack.Last_Element.Subp_Node;
      begin
         if Node_Valid (Subp_N) then
            if Node_Valid (Get_Node (Subp_N).Sem_Decl) then
               Encl_Entry := Get_Node (Subp_N).Sem_Decl;
            else
               Encl_Entry := Subp_N;
            end if;
         end if;
      end;

      if not Node_Valid (Target_N) then
         return;
      end if;

      -- Unwrap entry family index if parsed as Indexed_Component or Function_Call
      declare
         TR : constant Node_Rec := Get_Node (Target_N);
      begin
         if TR.Elem_Kind = An_Expression
           and then TR.Expr_Kind in An_Indexed_Component | A_Function_Call
           and then List_Length (TR.L1) = 1
         then
            Idx_Expr := List_Item (TR.L1, 1);
            if Node_Valid (Idx_Expr)
              and then Get_Node (Idx_Expr).Elem_Kind = An_Association
            then
               Idx_Expr := Get_Node (Idx_Expr).C2;
            end if;
            Target_N := TR.C1;
         end if;
      end;

      -- Resolve target entry (local or selected Obj.Entry)
      if Node_Valid (Target_N) then
         declare
            TR : constant Node_Rec := Get_Node (Target_N);
         begin
            if TR.Elem_Kind = An_Expression and then TR.Expr_Kind = A_Selected_Component then
               declare
                  Pref_T : constant Node_Id := Resolve_Expr (S, TR.C1);
                  Owner  : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Pref_T) then
                     Owner := Full_Type_Decl (Pref_T);
                     if Is_Access (Owner) then
                        Owner := Full_Type_Decl (Designated_Type (Owner));
                     end if;
                  end if;
                  if Node_Valid (Owner) then
                     declare
                        Cands : constant Node_Vecs.Vector :=
                          Lookup_Selected (S, Owner, Get_Node (TR.C2).Name, Include_Priv => True);
                     begin
                        for C of Cands loop
                           declare
                              CD : constant Node_Id := Decl_Of_Def_Name (C);
                           begin
                              if Node_Valid (CD)
                                and then Get_Node (CD).Decl_Kind = An_Entry_Declaration
                              then
                                 Target_Def := C;
                                 Target_Ent := CD;
                                 if List_Length (Get_Node (CD).L2) = 0
                                   or else (Node_Valid (Encl_Entry)
                                            and then Profiles_Conform
                                              (S, Encl_Entry, CD, Conf_Subtype))
                                 then
                                    exit;
                                 end if;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            elsif TR.Elem_Kind = An_Expression and then TR.Expr_Kind = An_Identifier then
               declare
                  Cands : constant Node_Vecs.Vector := Lookup_Direct (S, TR.Name);
               begin
                  for C of Cands loop
                     declare
                        CD : constant Node_Id := Decl_Of_Def_Name (C);
                     begin
                        if Node_Valid (CD)
                          and then Get_Node (CD).Decl_Kind = An_Entry_Declaration
                        then
                           Target_Def := C;
                           Target_Ent := CD;
                           if List_Length (Get_Node (CD).L2) = 0
                             or else (Node_Valid (Encl_Entry)
                                      and then Profiles_Conform
                                        (S, Encl_Entry, CD, Conf_Subtype))
                           then
                              exit;
                           end if;
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end if;

      if not Node_Valid (Target_Ent) then
         Sem_Error (S, Rec.C1, "requeue target must denote an entry (RM 9.5.4)");
         return;
      end if;

      -- RM 9.5.4(6): If the requeue target is an entry of an object (Obj.Entry),
      -- the accessibility level of the target object shall not be statically deeper
      -- than the innermost enclosing task body or protected body, unless the target
      -- is a formal parameter of the innermost enclosing accept statement or entry body.
      if Node_Valid (Target_N)
        and then Get_Node (Target_N).Elem_Kind = An_Expression
        and then Get_Node (Target_N).Expr_Kind = A_Selected_Component
        and then Node_Valid (Get_Node (Target_N).C1)
      then
         declare
            Obj_Expr  : constant Node_Id  := Get_Node (Target_N).C1;
            Obj_R     : constant Node_Rec := Get_Node (Obj_Expr);
            Obj_Decl  : constant Node_Id  :=
              (if Node_Valid (Obj_R.Sem_Decl) then Obj_R.Sem_Decl
               elsif Node_Valid (Obj_R.Sem_Def) then Decl_Of_Def_Name (Obj_R.Sem_Def)
               else Nil_Node_Id);
            Inner_Sub : constant Node_Id  := S.Subp_Stack.Last_Element.Subp_Node;
            Is_Inner_Param : Boolean := False;
            Encl_Body_Lvl  : Natural := 0;
            Found_Body     : Boolean := False;
         begin
            -- Check if Obj_Expr is a formal parameter of the innermost accept/entry body
            if Node_Valid (Obj_Decl) and then Node_Valid (Inner_Sub)
              and then Get_Node (Obj_Decl).Decl_Kind = A_Parameter_Specification
            then
               declare
                  IR   : constant Node_Rec := Get_Node (Inner_Sub);
                  P_Ls : constant List_Slice :=
                    (if IR.Elem_Kind = A_Statement and then IR.Stmt_Kind = An_Accept_Statement
                     then IR.L1
                     else IR.L2);
               begin
                  for PI in 1 .. List_Length (P_Ls) loop
                     if List_Item (P_Ls, PI) = Obj_Decl then
                        Is_Inner_Param := True;
                        exit;
                     end if;
                  end loop;
               end;
            end if;

            if not Is_Inner_Param and then Node_Valid (Obj_Decl) then
               for SI in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                  declare
                     Sc : constant Scope_Rec := S.Scopes.Element (SI);
                  begin
                     if Sc.Kind in SK_Task | SK_Protected then
                        Encl_Body_Lvl := Sc.Acc_Level;
                        Found_Body    := True;
                        exit;
                     end if;
                  end;
               end loop;

               if Found_Body then
                  declare
                     Obj_T : constant Node_Id := Obj_R.Sem_Type;
                  begin
                     -- Pointer dereference has dynamic accessibility check; check direct objects
                     if not (Node_Valid (Obj_T) and then Is_Access (Obj_T))
                       and then Accessibility_Level (Obj_Decl) > Encl_Body_Lvl
                     then
                        Sem_Error
                          (S, Obj_Expr,
                           "requeue target object is statically deeper than enclosing entry or accept (RM 9.5.4(6))");
                     end if;
                  end;
               end if;
            end if;
         end;
      end if;

      -- Check entry family index if applicable
      declare
         ER : constant Node_Rec := Get_Node (Target_Ent);
      begin
         if Node_Valid (ER.C1) then
            if not Node_Valid (Idx_Expr) then
               Sem_Error (S, Rec.C1, "requeue to entry family requires an index expression (RM 9.5.4)");
            else
               declare
                  Fam_T : constant Node_Id := Get_Node (ER.C1).Sem_Type;
                  Idx_T : constant Node_Id := Resolve_Expr (S, Idx_Expr, Expected_T => Fam_T);
               begin
                  if Node_Valid (Fam_T) and then Node_Valid (Idx_T)
                    and then not Types_Match (S, Idx_T, Fam_T)
                  then
                     Sem_Error (S, Idx_Expr, "requeue entry index type mismatch (RM 9.5.4)");
                  end if;
               end;
            end if;
         elsif Node_Valid (Idx_Expr) then
            Sem_Error (S, Idx_Expr, "requeue target is not an entry family (RM 9.5.4)");
         end if;

         -- RM 9.5.4(5): target entry must either be parameterless or subtype-conformant
         if List_Length (ER.L2) > 0 and then Node_Valid (Encl_Entry) then
            if not Profiles_Conform (S, Encl_Entry, Target_Ent, Conf_Subtype) then
               Sem_Error
                 (S, Stmt,
                  "requeue target entry must be parameterless or subtype-conformant with enclosing entry (RM 9.5.4(5))");
            end if;
         end if;
      end;

      declare
         TNR : Node_Rec := Get_Node (Target_N);
      begin
         TNR.Sem_Def  := Target_Def;
         TNR.Sem_Decl := Target_Ent;
         Set_Node (Target_N, TNR);
      end;
      Rec.Sem_Decl := Target_Ent;
      Set_Node (Stmt, Rec);
   end Analyze_Requeue;

   procedure Analyze_Delay (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : constant Node_Rec := Get_Node (Stmt);
      T   : Node_Id;
   begin
      if not Node_Valid (Rec.C1) then
         return;
      end if;

      if Rec.Stmt_Kind = A_Delay_Relative_Statement then
         T := Resolve_Expr (S, Rec.C1, Expected_T => S.Std.Duration_Decl);
         if Node_Valid (T) and then Node_Valid (S.Std.Duration_Decl)
           and then not Types_Match (S, T, S.Std.Duration_Decl)
           and then not Is_Fixed_Point (T)
         then
            Sem_Error (S, Rec.C1, "relative delay expression must be of type Duration (RM 9.6)");
         end if;
      else
         -- A_Delay_Until_Statement: expects Ada.Calendar.Time or Ada.Real_Time.Time
         T := Resolve_Expr (S, Rec.C1);
         if Node_Valid (T) then
            declare
               Def_N : constant Node_Id := First_Def_Name (Base_Type_Decl (T));
               T_Nm  : constant String :=
                 (if Node_Valid (Def_N) then To_Lower (Name_Text (Get_Node (Def_N).Name)) else "");
            begin
               if T_Nm /= "time"
                 and then (Is_Scalar (T) or else Is_Array (T) or else Is_Access (T))
               then
                  Sem_Error
                    (S, Rec.C1,
                     "'delay until' expression must be of a Time type (Ada.Calendar.Time or Ada.Real_Time.Time, RM 9.6)");
               end if;
            end;
         end if;
      end if;
   end Analyze_Delay;

   procedure Analyze_Select (S : in out Sem_Context; Stmt : Node_Id) is
      Rec           : constant Node_Rec := Get_Node (Stmt);
      Has_Accept    : Boolean := False;
      Has_Delay     : Boolean := False;
      Has_Terminate : Boolean := False;
      Has_Else      : Boolean := False;
   begin
      case Rec.Stmt_Kind is
         when A_Selective_Accept_Statement =>
            if not Node_Valid (Enclosing_Task_Body (S)) then
               Sem_Error
                 (S, Stmt,
                  "selective accept statement is only allowed directly inside a task body (RM 9.7.1(10))");
            end if;

            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  P : constant Node_Id := List_Item (Rec.L1, I);
               begin
                  if Node_Valid (P) then
                     declare
                        PR  : constant Node_Rec := Get_Node (P);
                        Fst : constant Node_Id  := First_Real_Stmt (PR.L1);
                        Is_Term_Branch : Boolean := False;
                     begin
                        if PR.Path_Kind in A_Select_Path | An_Or_Path then
                           if Node_Valid (PR.C1) then
                              Resolve_Condition (S, PR.C1);
                           end if;
                           if Node_Valid (Fst) then
                              case Get_Node (Fst).Stmt_Kind is
                                 when An_Accept_Statement =>
                                    Has_Accept := True;
                                 when A_Delay_Relative_Statement | A_Delay_Until_Statement =>
                                    Has_Delay := True;
                                 when A_Terminate_Alternative_Statement =>
                                    if Has_Terminate then
                                       Sem_Error
                                         (S, Fst,
                                          "selective accept can have at most one terminate alternative (RM 9.7.1)");
                                    end if;
                                    Has_Terminate  := True;
                                    Is_Term_Branch := True;
                                 when others =>
                                    Sem_Error
                                      (S, Fst,
                                       "selective accept alternative must start with accept, delay, or terminate (RM 9.7.1)");
                              end case;
                           end if;

                           if Is_Term_Branch then
                              -- RM 9.7.1(3): terminate_alternative cannot have trailing statements
                              for J in 1 .. List_Length (PR.L1) loop
                                 declare
                                    Item : constant Node_Id := List_Item (PR.L1, J);
                                 begin
                                    if Node_Valid (Item) then
                                       if Get_Node (Item).Elem_Kind = A_Pragma then
                                          A95_Sem.Decls.Analyze_Pragma (S, Item);
                                       elsif Item /= Fst
                                         and then Get_Node (Item).Elem_Kind = A_Statement
                                       then
                                          Sem_Error
                                            (S, Item,
                                             "terminate alternative cannot be followed by other statements (RM 9.7.1(3))");
                                          Analyze_Stmt (S, Item);
                                       end if;
                                    end if;
                                 end;
                              end loop;
                           else
                              Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                           end if;
                        elsif PR.Path_Kind = An_Else_Path then
                           Has_Else := True;
                           Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                        end if;
                     end;
                  end if;
               end;
            end loop;

            if not Has_Accept then
               Sem_Error
                 (S, Stmt,
                  "selective accept must contain at least one accept alternative (RM 9.7.1)");
            end if;
            if Has_Terminate and then (Has_Delay or else Has_Else) then
               Sem_Error
                 (S, Stmt,
                  "selective accept cannot combine terminate with delay or else (RM 9.7.1)");
            end if;
            if Has_Delay and then Has_Else then
               Sem_Error
                 (S, Stmt,
                  "selective accept cannot combine delay alternative with else part (RM 9.7.1)");
            end if;

         when A_Timed_Entry_Call_Statement =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  P : constant Node_Id := List_Item (Rec.L1, I);
               begin
                  if Node_Valid (P) then
                     declare
                        PR  : constant Node_Rec := Get_Node (P);
                        Fst : constant Node_Id  := First_Real_Stmt (PR.L1);
                     begin
                        if Node_Valid (PR.C1) then
                           Sem_Error
                             (S, PR.C1,
                              "guard is not allowed in timed entry call (RM 9.7.3)");
                        end if;
                        Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                        if PR.Path_Kind = A_Select_Path and then Node_Valid (Fst)
                          and then Get_Node (Fst).Stmt_Kind /= An_Entry_Call_Statement
                        then
                           Sem_Error
                             (S, Fst,
                              "timed entry call 'select' branch must begin with an entry call statement (RM 9.7.3)");
                        elsif PR.Path_Kind = An_Or_Path and then Node_Valid (Fst)
                          and then Get_Node (Fst).Stmt_Kind not in
                            A_Delay_Relative_Statement | A_Delay_Until_Statement
                        then
                           Sem_Error
                             (S, Fst,
                              "timed entry call 'or' branch must begin with a delay statement (RM 9.7.3)");
                        end if;
                     end;
                  end if;
               end;
            end loop;

         when A_Conditional_Entry_Call_Statement =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  P : constant Node_Id := List_Item (Rec.L1, I);
               begin
                  if Node_Valid (P) then
                     declare
                        PR  : constant Node_Rec := Get_Node (P);
                        Fst : constant Node_Id  := First_Real_Stmt (PR.L1);
                     begin
                        if Node_Valid (PR.C1) then
                           Sem_Error
                             (S, PR.C1,
                              "guard is not allowed in conditional entry call (RM 9.7.2)");
                        end if;
                        Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                        if PR.Path_Kind = A_Select_Path and then Node_Valid (Fst)
                          and then Get_Node (Fst).Stmt_Kind /= An_Entry_Call_Statement
                        then
                           Sem_Error
                             (S, Fst,
                              "conditional entry call 'select' branch must begin with an entry call statement (RM 9.7.2)");
                        end if;
                     end;
                  end if;
               end;
            end loop;

         when An_Asynchronous_Select_Statement =>
            for I in 1 .. List_Length (Rec.L1) loop
               declare
                  P : constant Node_Id := List_Item (Rec.L1, I);
               begin
                  if Node_Valid (P) then
                     declare
                        PR  : constant Node_Rec := Get_Node (P);
                        Fst : constant Node_Id  := First_Real_Stmt (PR.L1);
                     begin
                        if Node_Valid (PR.C1) then
                           Sem_Error
                             (S, PR.C1,
                              "guard is not allowed in asynchronous select (RM 9.7.4)");
                        end if;
                        Analyze_Stmt_Seq (S, PR.L1, Err_Node => P, Require_Non_Empty => True);
                        if PR.Path_Kind = A_Select_Path and then Node_Valid (Fst)
                          and then Get_Node (Fst).Stmt_Kind not in
                            An_Entry_Call_Statement |
                            A_Delay_Relative_Statement | A_Delay_Until_Statement
                        then
                           Sem_Error
                             (S, Fst,
                              "asynchronous select triggering statement must be an entry call or delay (RM 9.7.4)");
                        end if;
                     end;
                  end if;
               end;
            end loop;

         when others =>
            null;
      end case;
   end Analyze_Select;

   procedure Analyze_Abort (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : constant Node_Rec := Get_Node (Stmt);
   begin
      for I in 1 .. List_Length (Rec.L1) loop
         declare
            TN : constant Node_Id := List_Item (Rec.L1, I);
            TT : Node_Id;
         begin
            if Node_Valid (TN) then
               TT := Resolve_Expr (S, TN);
               if Node_Valid (TT) and then not Is_Task_Type (TT) then
                  Sem_Error (S, TN, "abort target must be of a task type (RM 9.8)");
               end if;
            end if;
         end;
      end loop;
   end Analyze_Abort;

   procedure Analyze_Raise (S : in out Sem_Context; Stmt : Node_Id) is
      Rec      : Node_Rec := Get_Node (Stmt);
      Base_Exc : Node_Id;
   begin
      if not Node_Valid (Rec.C1) then
         if not S.In_Handler then
            Sem_Error
              (S, Stmt,
               "bare 'raise;' statement is only allowed inside an exception handler (RM 11.3)");
         end if;
      else
         declare
            Base_Def : Node_Id;
            pragma Unreferenced (Base_Def);
         begin
            if Resolve_Exception_Name (S, Rec.C1, Base_Exc, Base_Def) then
               Rec.Sem_Decl := Base_Exc;
               Set_Node (Stmt, Rec);
            end if;
         end;
      end if;
   end Analyze_Raise;

   -- RM 5.1(12): Implicit declarations of statement labels belong to the
   -- innermost enclosing body or accept statement (not block/loop scopes).
   procedure Enter_Stmt_Label (S : in out Sem_Context; Lbl : Node_Id) is
      Key_Id   : Name_Id;
      Body_Idx : Positive;
   begin
      if S.Scopes.Is_Empty or else not Node_Valid (Lbl) then
         return;
      end if;

      Key_Id := Intern_Lower (Name_Text (Get_Node (Lbl).Name));
      if Key_Id = Nil_Name_Id then
         return;
      end if;

      -- RM 5.1(12), 5.6(4): Implicit declarations of statement labels belong to
      -- the innermost enclosing body or block_statement (NOT loops, exception handlers,
      -- or accept statements).
      -- RM 8.3(18): A label cannot be hidden by an enclosing loop parameter in the
      -- same enclosing block/body.
      Body_Idx := S.Scopes.Last_Index;
      for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
         declare
            Sc : constant Scope_Rec := S.Scopes.Element (I);
         begin
            if Sc.Kind in SK_Subprogram | SK_Package_Body | SK_Task | SK_Entry
              or else (Sc.Kind = SK_Block
                       and then Node_Valid (Sc.Owner_Node)
                       and then Get_Node (Sc.Owner_Node).Elem_Kind = A_Statement
                       and then Get_Node (Sc.Owner_Node).Stmt_Kind = A_Block_Statement)
            then
               Body_Idx := I;
               exit;
            elsif Sc.Kind = SK_Loop
              and then Sc.Decls.Contains (Key_Id)
            then
               Sem_Error
                 (S, Lbl,
                  "statement label '"
                  & Name_Text (Get_Node (Lbl).Name)
                  & "' cannot have the same identifier as an enclosing loop parameter (RM 5.1(12), 8.3(18))");
               return;
            end if;
         end;
      end loop;

      declare
         Sc  : Scope_Rec := S.Scopes.Element (Body_Idx);
         Pos : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Key_Id);
      begin
         if not Name_Nodes_Maps.Has_Element (Pos) then
            declare
               Vec : Node_Vecs.Vector;
            begin
               Vec.Append (Lbl);
               Sc.Decls.Insert (Key_Id, Vec);
               S.Scopes.Replace_Element (Body_Idx, Sc);
            end;
         else
            declare
               Vec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
            begin
               for Existing of Vec loop
                  if Existing = Lbl then
                     return;
                  end if;
               end loop;
               Sem_Error
                 (S, Lbl,
                  "duplicate declaration of label '"
                  & Name_Text (Get_Node (Lbl).Name)
                  & "' in the same declarative region (RM 5.1(12)/8.3)");
            end;
         end if;
      end;
   end Enter_Stmt_Label;

   -- RM 9.5.1(2): Check that a protected function does not call a protected
   -- procedure or entry of the same protected object.
   procedure Check_Prot_Func_Call (S : in out Sem_Context; Stmt : Node_Id) is
      Prot_Node : Node_Id;
      SRec      : Node_Rec;
      Callee    : Node_Id := Nil_Node_Id;
      C1_Node   : Node_Id;
      Same_Obj  : Boolean := False;
   begin
      if S.Subp_Stack.Is_Empty
        or else not S.Subp_Stack.Last_Element.Is_Prot_Func
      then
         return;
      end if;

      Prot_Node := S.Subp_Stack.Last_Element.Parent_Prot;
      if not Node_Valid (Prot_Node) then
         return;
      end if;

      SRec := Get_Node (Stmt);
      C1_Node := SRec.C1;
      Callee := SRec.Sem_Decl;
      if not Node_Valid (Callee) and then Node_Valid (C1_Node) then
         Callee := Get_Node (C1_Node).Sem_Decl;
         if not Node_Valid (Callee) and then Node_Valid (Get_Node (C1_Node).Sem_Def) then
            Callee := Decl_Of_Def_Name (Get_Node (C1_Node).Sem_Def);
         end if;
      end if;
      if not Node_Valid (Callee) then
         return;
      end if;

      -- Unwind body to spec if needed
      if Get_Node (Callee).Decl_Kind in A_Procedure_Body_Declaration | An_Entry_Body_Declaration
        and then Node_Valid (Get_Node (Callee).Sem_Decl)
      then
         Callee := Get_Node (Callee).Sem_Decl;
      end if;

      if Get_Node (Callee).Decl_Kind not in
        A_Procedure_Declaration | An_Entry_Declaration
      then
         return;
      end if;

      -- Check if Callee is a protected operation of Prot_Node
      declare
         Par     : Node_Id := Get_Node (Callee).Parent;
         In_Prot : Boolean := False;
      begin
         for Step in 1 .. 6 loop
            exit when not Node_Valid (Par);
            if Par = Prot_Node then
               In_Prot := True;
               exit;
            end if;
            Par := Get_Node (Par).Parent;
         end loop;
         if not In_Prot then
            return;
         end if;
      end;

      -- Determine whether the call targets the current instance of Prot_Node
      if not Node_Valid (C1_Node) then
         return;
      end if;
      declare
         Target_Name : Node_Id := C1_Node;
         TR          : Node_Rec := Get_Node (Target_Name);
      begin
         if TR.Elem_Kind = An_Expression
           and then TR.Expr_Kind = An_Indexed_Component
           and then Node_Valid (TR.C1)
         then
            Target_Name := TR.C1;
            TR := Get_Node (Target_Name);
         end if;

         if TR.Elem_Kind = An_Expression and then TR.Expr_Kind = A_Selected_Component then
            if Node_Valid (TR.C1) then
               declare
                  PR    : constant Node_Rec := Get_Node (TR.C1);
                  PDecl : Node_Id := PR.Sem_Decl;
               begin
                  if not Node_Valid (PDecl) and then Node_Valid (PR.Sem_Def) then
                     PDecl := Decl_Of_Def_Name (PR.Sem_Def);
                  end if;
                  if PDecl = Prot_Node then
                     Same_Obj := True;
                  end if;
               end;
            end if;
         else
            -- Unqualified call inside the protected body targets the current instance
            Same_Obj := True;
         end if;
      end;

      if Same_Obj then
         Sem_Error
           (S, Stmt,
            "protected function cannot call a protected procedure or entry of the same protected object (RM 9.5.1(2))");
      end if;
   end Check_Prot_Func_Call;

   -- =========================================================================
   -- Public Entry Points
   -- =========================================================================

   procedure Analyze_Stmt_Seq
     (S                 : in out Sem_Context;
      Stmts             : List_Slice;
      Err_Node          : Node_Id;
      Require_Non_Empty : Boolean := True)
   is
   begin
      if Require_Non_Empty and then not Node_Valid (First_Real_Stmt (Stmts)) then
         if Node_Valid (Err_Node) then
            Sem_Error
              (S, Err_Node,
               "sequence of statements cannot be empty; use 'null;' (RM 5.1(2))");
         end if;
      end if;

      -- Pass 1: Pre-register all statement labels in this sequence so forward gotos resolve
      for I in 1 .. List_Length (Stmts) loop
         declare
            St : constant Node_Id := List_Item (Stmts, I);
         begin
            if Node_Valid (St) and then Get_Node (St).Elem_Kind = A_Statement then
               declare
                  Lbls : constant List_Slice := Get_Node (St).Labels;
               begin
                  for J in 1 .. List_Length (Lbls) loop
                     declare
                        Lbl  : constant Node_Id := List_Item (Lbls, J);
                        LRec : Node_Rec;
                     begin
                        if Node_Valid (Lbl) then
                           LRec := Get_Node (Lbl);
                           LRec.Sem_Decl := St;
                           Set_Node (Lbl, LRec);
                           Enter_Stmt_Label (S, Lbl);
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end loop;

      -- Pass 2: Analyze each statement / pragma
      for I in 1 .. List_Length (Stmts) loop
         Analyze_Stmt (S, List_Item (Stmts, I));
      end loop;
   end Analyze_Stmt_Seq;

   procedure Analyze_Stmt_List (S : in out Sem_Context; Stmts : List_Slice) is
      Err_N   : Node_Id := Nil_Node_Id;
      Req_Non : Boolean := False;
   begin
      if not S.Scopes.Is_Empty then
         declare
            Sc : constant Scope_Rec := S.Scopes.Last_Element;
         begin
            if Node_Valid (Sc.Owner_Node) and then not Get_Node (Sc.Owner_Node).Is_Part_Of_Implicit then
               if Sc.Kind in SK_Subprogram | SK_Task | SK_Entry then
                  Err_N   := Sc.Owner_Node;
                  Req_Non := True;
               elsif Sc.Kind = SK_Package_Body
                 and then List_Length (Get_Node (Sc.Owner_Node).L4) > 0
               then
                  Err_N   := Sc.Owner_Node;
                  Req_Non := True;
               end if;
            end if;
         end;
      end if;
      Analyze_Stmt_Seq (S, Stmts, Err_Node => Err_N, Require_Non_Empty => Req_Non);
   end Analyze_Stmt_List;

   procedure Analyze_Stmt (S : in out Sem_Context; Stmt : Node_Id) is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Stmt) then
         return;
      end if;

      Rec := Get_Node (Stmt);
      if Rec.Elem_Kind = A_Pragma then
         A95_Sem.Decls.Analyze_Pragma (S, Stmt);
         return;
      end if;

      if Rec.Elem_Kind /= A_Statement then
         return;
      end if;

      case Rec.Stmt_Kind is
         when Not_A_Statement | A_Null_Statement =>
            null;

         when A_Terminate_Alternative_Statement =>
            Sem_Error
              (S, Stmt,
               "'terminate' alternative is only allowed directly inside a selective accept statement (RM 9.7.1)");

         when An_Assignment_Statement =>
            Analyze_Assignment (S, Stmt);

         when An_If_Statement =>
            Analyze_If (S, Stmt);

         when A_Case_Statement =>
            Analyze_Case (S, Stmt);

         when A_Loop_Statement | A_While_Loop_Statement | A_For_Loop_Statement =>
            Analyze_Loop (S, Stmt);

         when A_Block_Statement =>
            Analyze_Block (S, Stmt);

         when An_Exit_Statement =>
            Analyze_Exit (S, Stmt);

         when A_Goto_Statement =>
            Analyze_Goto (S, Stmt);

         when A_Procedure_Call_Statement | An_Entry_Call_Statement =>
            Resolve_Call_Stmt (S, Stmt);
            Check_Prot_Func_Call (S, Stmt);

         when A_Return_Statement =>
            Analyze_Return (S, Stmt);

         when An_Accept_Statement =>
            Analyze_Accept (S, Stmt);

         when A_Requeue_Statement | A_Requeue_Statement_With_Abort =>
            Analyze_Requeue (S, Stmt);

         when A_Delay_Relative_Statement | A_Delay_Until_Statement =>
            Analyze_Delay (S, Stmt);

         when A_Selective_Accept_Statement | A_Timed_Entry_Call_Statement |
              A_Conditional_Entry_Call_Statement | An_Asynchronous_Select_Statement =>
            Analyze_Select (S, Stmt);

         when An_Abort_Statement =>
            Analyze_Abort (S, Stmt);

         when A_Raise_Statement =>
            Analyze_Raise (S, Stmt);

         when A_Code_Statement =>
            if Node_Valid (Rec.C1) then
               declare
                  Ignored : constant Node_Id := Resolve_Expr (S, Rec.C1);
                  pragma Unreferenced (Ignored);
               begin
                  null;
               end;
            end if;
      end case;
   end Analyze_Stmt;

   procedure Analyze_Handlers (S : in out Sem_Context; Handlers : List_Slice) is
      Prev_In_Handler : constant Boolean := S.In_Handler;
      Seen_Others     : Boolean := False;
      Seen_Excs       : Node_Sets.Set;
   begin
      if List_Length (Handlers) = 0 then
         return;
      end if;

      for I in 1 .. List_Length (Handlers) loop
         declare
            H : constant Node_Id := List_Item (Handlers, I);
         begin
            if Node_Valid (H) then
               declare
                  HRec : constant Node_Rec := Get_Node (H);
               begin
                  if HRec.Elem_Kind = A_Pragma then
                     A95_Sem.Decls.Analyze_Pragma (S, H);
                  elsif HRec.Elem_Kind = An_Exception_Handler then
                     if Seen_Others then
                        Sem_Error
                          (S, H,
                           "'others' exception handler must be the last handler (RM 11.2)");
                     end if;

                     -- Check exception choices
                     declare
                        Num_Choices : constant Natural := List_Length (HRec.L1);
                     begin
                        for J in 1 .. Num_Choices loop
                           declare
                              Ch : constant Node_Id := List_Item (HRec.L1, J);
                           begin
                              if Node_Valid (Ch) then
                                 if Get_Node (Ch).Elem_Kind = A_Definition
                                   and then Get_Node (Ch).Def_Kind = An_Others_Choice
                                 then
                                    if Num_Choices > 1 then
                                       Sem_Error
                                         (S, Ch,
                                          "'others' must appear alone in exception choices (RM 11.2)");
                                    end if;
                                    Seen_Others := True;
                                 else
                                    declare
                                       Base_Exc : Node_Id;
                                       Base_Def : Node_Id;
                                    begin
                                       if Resolve_Exception_Name (S, Ch, Base_Exc, Base_Def)
                                         and then Node_Valid (Base_Def)
                                       then
                                          if Seen_Excs.Contains (Base_Def) then
                                             Sem_Error
                                               (S, Ch,
                                                "duplicate exception choice in handler list (RM 11.2(8))");
                                          else
                                             Seen_Excs.Include (Base_Def);
                                          end if;
                                          -- RM 11.2(8): Exception choice cannot denote an exception
                                          -- declared in a generic formal package.
                                          declare
                                             Cur_P   : Node_Id := Base_Exc;
                                             Is_Inst : constant Boolean :=
                                               Node_Valid (Base_Exc)
                                               and then Get_Node (Base_Exc).Is_Part_Of_Instance;
                                          begin
                                             for Step in 1 .. 64 loop
                                                exit when not Node_Valid (Cur_P);
                                                declare
                                                   CPR : constant Node_Rec := Get_Node (Cur_P);
                                                begin
                                                   if CPR.Elem_Kind = A_Declaration
                                                     and then CPR.Decl_Kind in
                                                       A_Formal_Package_Declaration
                                                       | A_Formal_Package_Declaration_With_Box
                                                   then
                                                      Sem_Error
                                                        (S, Ch,
                                                         "exception choice cannot denote an exception declared in a generic formal package (RM 11.2(8))");
                                                      exit;
                                                   elsif CPR.Elem_Kind = A_Declaration
                                                     and then CPR.Decl_Kind = A_Generic_Package_Declaration
                                                     and then not Is_Inst
                                                   then
                                                      -- Uninstantiated generic package declaration: legal only
                                                      -- if it is an enclosing scope of this handler (current unit).
                                                      declare
                                                         In_Scope : Boolean := False;
                                                      begin
                                                         for SI in S.Scopes.First_Index .. S.Scopes.Last_Index loop
                                                            declare
                                                               Own : constant Node_Id :=
                                                                 S.Scopes.Constant_Reference (SI).Owner_Node;
                                                            begin
                                                               if Node_Valid (Own)
                                                                 and then (Own = Cur_P
                                                                           or else Get_Node (Own).Sem_Decl = Cur_P)
                                                               then
                                                                  In_Scope := True;
                                                                  exit;
                                                               end if;
                                                            end;
                                                         end loop;
                                                         if not In_Scope then
                                                            Sem_Error
                                                              (S, Ch,
                                                               "exception choice cannot denote an exception declared in a generic formal package (RM 11.2(8))");
                                                            exit;
                                                         end if;
                                                      end;
                                                   end if;
                                                   exit when not Node_Valid (CPR.Parent)
                                                     or else CPR.Parent = Cur_P;
                                                   Cur_P := CPR.Parent;
                                                end;
                                             end loop;
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end if;
                           end;
                        end loop;
                     end;

                     -- Push handler scope and enter optional choice parameter
                     Push_Scope (S, SK_Block, Owner => H, Bump_Acc => False);

                     if Node_Valid (HRec.C1) then
                        declare
                           CP_Decl  : constant Node_Id := HRec.C1;
                           CP_Def   : constant Node_Id := First_Def_Name (CP_Decl);
                           Exc_Occ  : Node_Id := S.Std.Ada_Exc_Occ;
                           CPRec    : Node_Rec := Get_Node (CP_Decl);
                        begin
                           -- Ensure Ada.Exceptions.Exception_Occurrence is available if possible
                           if not Node_Valid (Exc_Occ) then
                              declare
                                 Exc_U : constant Unit_Id :=
                                   Ensure_Library_Unit (S, "Ada.Exceptions", Want_Body => False);
                                 pragma Unreferenced (Exc_U);
                              begin
                                 Exc_Occ := S.Std.Ada_Exc_Occ;
                              end;
                           end if;

                           CPRec.Sem_Type    := Exc_Occ;
                           CPRec.Is_Constant := True;
                           Set_Node (CP_Decl, CPRec);

                           if Node_Valid (CP_Def) then
                              declare
                                 DRec : Node_Rec := Get_Node (CP_Def);
                              begin
                                 DRec.Sem_Type    := Exc_Occ;
                                 DRec.Sem_Decl    := CP_Decl;
                                 DRec.Is_Constant := True;
                                 Set_Node (CP_Def, DRec);
                              end;
                              Enter_Decl (S, CP_Def, Allow_Over => False, Check_Homo => True);
                           end if;
                        end;
                     end if;

                     S.In_Handler := True;
                     Analyze_Stmt_Seq (S, HRec.L2, Err_Node => H, Require_Non_Empty => True);
                     S.In_Handler := Prev_In_Handler;

                     Pop_Scope (S);
                  end if;
               end;
            end if;
         end;
      end loop;
   end Analyze_Handlers;

end A95_Sem.Stmts;
