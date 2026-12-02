-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 8 scopes, visibility, use/use type, child unit visibility,
-- homograph detection, and overloading symbol tables.

with A95_Parser;
with A95_Sem.Types;
with Asis; use Asis;

package body A95_Sem.Scopes is

   -- =========================================================================
   -- Internal Key Normalization & Owner / Completion Helpers
   -- =========================================================================

   function Is_Char_Lit_Text (S : String) return Boolean is
   begin
      return S'Length = 3
        and then S (S'First) = '''
        and then S (S'Last) = ''';
   end Is_Char_Lit_Text;

   function Is_Quoted_Op_Text (S : String) return Boolean is
   begin
      return S'Length >= 3
        and then S (S'First) = '"'
        and then S (S'Last) = '"'
        and then A95_Parser.Classify_Operator (S) /= Not_An_Operator;
   end Is_Quoted_Op_Text;

   -- Normalize a symbol lookup key:
   --   - Character literals ('a' vs 'A') preserve exact case.
   --   - Operator symbols (quoted "+" or unquoted +) normalize to lowercase quoted """+""".
   --   - Identifiers normalize to lowercase.
   function Norm_Key_Id (Name : Name_Id) return Name_Id is
      Txt : constant String := Name_Text (Name);
   begin
      if Name = Nil_Name_Id or else Txt'Length = 0 then
         return Nil_Name_Id;
      end if;

      if Is_Char_Lit_Text (Txt) then
         return Name;
      end if;

      if Txt'Length >= 2 and then Txt (Txt'First) = '"' and then Txt (Txt'Last) = '"' then
         return Intern_Lower (Txt);
      end if;

      if A95_Parser.Classify_Operator (Txt) /= Not_An_Operator then
         return Intern ("""" & To_Lower (Txt) & """");
      end if;

      return Intern_Lower (Txt);
   end Norm_Key_Id;

   function Is_Operator_Key (Key : Name_Id) return Boolean is
   begin
      if Key = Nil_Name_Id then
         return False;
      end if;
      return Is_Quoted_Op_Text (Name_Text (Key));
   end Is_Operator_Key;

   function Def_Simple_Key (Def_Name : Node_Id) return Name_Id is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Def_Name) then
         return Nil_Name_Id;
      end if;
      Rec := Get_Node (Def_Name);
      if Rec.Elem_Kind = A_Defining_Name then
         if Rec.Name /= Nil_Name_Id then
            return Norm_Key_Id (Rec.Name);
         elsif Rec.Def_Name_Kind = A_Defining_Expanded_Name and then Node_Valid (Rec.C2) then
            return Norm_Key_Id (Get_Node (Rec.C2).Name);
         end if;
      elsif Rec.Elem_Kind = A_Declaration then
         declare
            F : constant Node_Id := First_Def_Name (Def_Name);
         begin
            if Node_Valid (F) then
               return Def_Simple_Key (F);
            end if;
         end;
      end if;
      return Norm_Key_Id (Rec.Name);
   end Def_Simple_Key;

   function Is_Implicit_Decl (Decl : Node_Id) return Boolean is
      Rec : Node_Rec;
   begin
      if not Node_Valid (Decl) then
         return False;
      end if;
      Rec := Get_Node (Decl);
      return Rec.Is_Part_Of_Implicit
        or else Rec.Is_Part_Of_Inherited
        or else Rec.Decl_Origin /= An_Explicit_Declaration;
   end Is_Implicit_Decl;

   function Contains_Node (V : Node_Vecs.Vector; N : Node_Id) return Boolean is
   begin
      for Item of V loop
         if Item = N then
            return True;
         end if;
      end loop;
      return False;
   end Contains_Node;

   -- Follow package renamings and generic package instantiations to the symbol-owning decl
   function Resolve_Owner (S : Sem_Context; Owner : Node_Id) return Node_Id is
      Cur : Node_Id := Owner;
   begin
      for Step in 1 .. 32 loop
         exit when not Node_Valid (Cur);
         declare
            Rec : constant Node_Rec := Get_Node (Cur);
         begin
            if Rec.Elem_Kind = A_Defining_Name then
               Cur := Decl_Of_Def_Name (Cur);
            elsif Rec.Elem_Kind = A_Declaration then
               case Rec.Decl_Kind is
                  when A_Package_Renaming_Declaration
                     | A_Generic_Package_Renaming_Declaration =>
                     if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                        Cur := Rec.Sem_Decl;
                     elsif Node_Valid (Rec.C2)
                       and then Node_Valid (Get_Node (Rec.C2).Sem_Decl)
                       and then Get_Node (Rec.C2).Sem_Decl /= Cur
                     then
                        Cur := Get_Node (Rec.C2).Sem_Decl;
                     else
                        exit;
                     end if;

                  when A_Package_Instantiation =>
                     if S.Vis_Syms.Contains (Cur)
                       or else S.Priv_Syms.Contains (Cur)
                       or else S.All_Syms.Contains (Cur)
                     then
                        exit;
                     elsif Node_Valid (Rec.Sem_Extra) and then Rec.Sem_Extra /= Cur then
                        Cur := Rec.Sem_Extra;
                     elsif Node_Valid (Rec.Sem_Body) and then Rec.Sem_Body /= Cur then
                        Cur := Rec.Sem_Body;
                     else
                        exit;
                     end if;

                  when A_Package_Body_Declaration =>
                     if Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                        Cur := Rec.Sem_Decl;
                     else
                        exit;
                     end if;

                  when others =>
                     exit;
               end case;
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Resolve_Owner;

   -- True when New_Decl legally completes Prev_Decl (non-overloadable or spec->body)
   function Is_Legal_Completion
     (Prev_Decl : Node_Id;
      New_Decl  : Node_Id) return Boolean
   is
      PK, NK : Declaration_Kinds;
   begin
      if not Node_Valid (Prev_Decl) or else not Node_Valid (New_Decl) then
         return False;
      end if;
      if Prev_Decl = New_Decl then
         return True;
      end if;
      PK := Get_Node (Prev_Decl).Decl_Kind;
      NK := Get_Node (New_Decl).Decl_Kind;

      case PK is
         when An_Incomplete_Type_Declaration =>
            return NK in A_Type_Declaration;

         when A_Private_Type_Declaration | A_Private_Extension_Declaration =>
            return NK in A_Full_Type_Declaration;

         when A_Deferred_Constant_Declaration =>
            return NK = A_Constant_Declaration;

         when A_Package_Declaration | A_Generic_Package_Declaration =>
            return NK in A_Package_Body_Declaration | A_Package_Body_Stub;

         when A_Task_Type_Declaration | A_Single_Task_Declaration =>
            return NK in A_Task_Body_Declaration | A_Task_Body_Stub;

         when A_Protected_Type_Declaration | A_Single_Protected_Declaration =>
            return NK in A_Protected_Body_Declaration | A_Protected_Body_Stub;

         when A_Procedure_Declaration | A_Generic_Procedure_Declaration =>
            return NK in A_Procedure_Body_Declaration
                       | A_Procedure_Body_Stub
                       | A_Procedure_Renaming_Declaration;

         when A_Function_Declaration | A_Generic_Function_Declaration =>
            return NK in A_Function_Body_Declaration
                       | A_Function_Body_Stub
                       | A_Function_Renaming_Declaration;

         when An_Entry_Declaration =>
            return NK = An_Entry_Body_Declaration;

         when A_Procedure_Body_Stub =>
            return NK = A_Procedure_Body_Declaration;

         when A_Function_Body_Stub =>
            return NK = A_Function_Body_Declaration;

         when A_Package_Body_Stub =>
            return NK = A_Package_Body_Declaration;

         when A_Task_Body_Stub =>
            return NK = A_Task_Body_Declaration;

         when A_Protected_Body_Stub =>
            return NK = A_Protected_Body_Declaration;

         when others =>
            return False;
      end case;
   end Is_Legal_Completion;

   -- True when New_Decl replaces Prev_Decl in the visible view of the same scope
   -- (full type replacing private/incomplete view, or full constant replacing deferred constant).
   function Is_View_Replacement
     (Prev_Decl : Node_Id;
      New_Decl  : Node_Id) return Boolean
   is
      PK, NK : Declaration_Kinds;
   begin
      if not Node_Valid (Prev_Decl) or else not Node_Valid (New_Decl) then
         return False;
      end if;
      PK := Get_Node (Prev_Decl).Decl_Kind;
      NK := Get_Node (New_Decl).Decl_Kind;
      return (PK = An_Incomplete_Type_Declaration and then NK in A_Type_Declaration)
        or else (PK in A_Private_Type_Declaration | A_Private_Extension_Declaration
                 and then NK in A_Full_Type_Declaration)
        or else (PK = A_Deferred_Constant_Declaration
                 and then NK = A_Constant_Declaration);
   end Is_View_Replacement;

   function Is_Enum_Lit_Decl (Decl : Node_Id) return Boolean is
   begin
      return Node_Valid (Decl)
        and then Get_Node (Decl).Decl_Kind = An_Enumeration_Literal_Specification;
   end Is_Enum_Lit_Decl;

   function Is_Function_Like (Decl : Node_Id) return Boolean is
   begin
      return Node_Valid (Decl)
        and then Get_Node (Decl).Decl_Kind in
          A_Function_Declaration
          | A_Function_Body_Declaration
          | A_Function_Renaming_Declaration
          | A_Function_Instantiation
          | A_Function_Body_Stub
          | A_Formal_Function_Declaration;
   end Is_Function_Like;

   -- RM 8.3(8): Two overloadable declarations are homographs if they have
   -- the same identifier/operator and type-conformant parameter and result profiles.
   function Are_Homographs
     (S      : Sem_Context;
      Def_A  : Node_Id;
      Def_B  : Node_Id) return Boolean
   is
      DA : constant Node_Id := Decl_Of_Def_Name (Def_A);
      DB : constant Node_Id := Decl_Of_Def_Name (Def_B);
   begin
      if not Node_Valid (DA) or else not Node_Valid (DB) then
         return False;
      end if;
      if DA = DB then
         return True;
      end if;

      if Is_Enum_Lit_Decl (DA) and then Is_Enum_Lit_Decl (DB) then
         declare
            TA : constant Node_Id :=
              A95_Sem.Types.Base_Type_Decl (Get_Node (DA).Sem_Type);
            TB : constant Node_Id :=
              A95_Sem.Types.Base_Type_Decl (Get_Node (DB).Sem_Type);
         begin
            return Node_Valid (TA) and then TA = TB;
         end;
      elsif Is_Enum_Lit_Decl (DA) and then Is_Function_Like (DB) then
         if List_Length (Get_Node (DB).L2) /= 0 then
            return False;
         end if;
         declare
            TA : constant Node_Id :=
              A95_Sem.Types.Base_Type_Decl (Get_Node (DA).Sem_Type);
            TB : constant Node_Id :=
              A95_Sem.Types.Base_Type_Decl (Get_Node (DB).Sem_Type);
         begin
            return Node_Valid (TA) and then TA = TB;
         end;
      elsif Is_Function_Like (DA) and then Is_Enum_Lit_Decl (DB) then
         if List_Length (Get_Node (DA).L2) /= 0 then
            return False;
         end if;
         declare
            TA : constant Node_Id :=
              A95_Sem.Types.Base_Type_Decl (Get_Node (DA).Sem_Type);
            TB : constant Node_Id :=
              A95_Sem.Types.Base_Type_Decl (Get_Node (DB).Sem_Type);
         begin
            return Node_Valid (TA) and then TA = TB;
         end;
      elsif Is_Enum_Lit_Decl (DA) or else Is_Enum_Lit_Decl (DB) then
         return False;
      end if;

      return A95_Sem.Types.Profiles_Conform (S, DA, DB, A95_Sem.Types.Conf_Type);
   end Are_Homographs;

   -- Merge a single defining name into a symbol map (deduplicating and applying view replacements)
   procedure Merge_Sym_Into_Map
     (M        : in out Name_Nodes_Maps.Map;
      Key      : Name_Id;
      Def_Name : Node_Id;
      Replace_Views : Boolean := True)
   is
      Pos      : constant Name_Nodes_Maps.Cursor := M.Find (Key);
      New_Decl : constant Node_Id := Decl_Of_Def_Name (Def_Name);
   begin
      if Key = Nil_Name_Id or else not Node_Valid (Def_Name) then
         return;
      end if;

      if not Name_Nodes_Maps.Has_Element (Pos) then
         declare
            Vec : Node_Vecs.Vector;
         begin
            Vec.Append (Def_Name);
            M.Insert (Key, Vec);
         end;
         return;
      end if;

      declare
         Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
      begin
         if Contains_Node (Vec, Def_Name) then
            return;
         end if;

         if Replace_Views then
            for I in Vec.First_Index .. Vec.Last_Index loop
               declare
                  Prev_Def  : constant Node_Id := Vec.Element (I);
                  Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
               begin
                  if Is_View_Replacement (Prev_Decl, New_Decl) then
                     Vec.Replace_Element (I, Def_Name);
                     M.Replace_Element (Pos, Vec);
                     return;
                  elsif Is_Legal_Completion (Prev_Decl, New_Decl) then
                     -- Body completing spec: keep spec in symbol table
                     return;
                  end if;
               end;
            end loop;
         end if;

         Vec.Append (Def_Name);
         M.Replace_Element (Pos, Vec);
      end;
   end Merge_Sym_Into_Map;

   procedure Merge_Map_Into_Map
     (Dest          : in out Name_Nodes_Maps.Map;
      Src           : Name_Nodes_Maps.Map;
      Replace_Views : Boolean := True)
   is
      Cur : Name_Nodes_Maps.Cursor := Src.First;
   begin
      while Name_Nodes_Maps.Has_Element (Cur) loop
         declare
            Key : constant Name_Id := Name_Nodes_Maps.Key (Cur);
            Vec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Cur);
         begin
            for Def of Vec loop
               Merge_Sym_Into_Map (Dest, Key, Def, Replace_Views => Replace_Views);
            end loop;
         end;
         Name_Nodes_Maps.Next (Cur);
      end loop;
   end Merge_Map_Into_Map;

   procedure Merge_Owner_Map
     (Table         : in out Owner_Sym_Maps.Map;
      Owner         : Node_Id;
      Src           : Name_Nodes_Maps.Map;
      Replace_Views : Boolean := True)
   is
      Pos : constant Owner_Sym_Maps.Cursor := Table.Find (Owner);
   begin
      if not Owner_Sym_Maps.Has_Element (Pos) then
         Table.Insert (Owner, Src);
      else
         declare
            Existing : Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (Pos);
         begin
            Merge_Map_Into_Map (Existing, Src, Replace_Views => Replace_Views);
            Table.Replace_Element (Pos, Existing);
         end;
      end if;
   end Merge_Owner_Map;

   -- Check if Unit_U is a descendant compilation unit of Anc_U (following Parent_Unit)
   function Is_Descendant_Unit (Unit_U : Unit_Id; Anc_U : Unit_Id) return Boolean is
      Cur : Unit_Id := Unit_U;
   begin
      if not Unit_Valid (Unit_U) or else not Unit_Valid (Anc_U) then
         return False;
      end if;
      for Step in 1 .. 64 loop
         exit when not Unit_Valid (Cur);
         declare
            Par : constant Unit_Id := Get_Unit (Cur).Parent_Unit;
         begin
            if Par = Anc_U then
               return True;
            end if;
            exit when Par = Cur;
            Cur := Par;
         end;
      end loop;
      return False;
   end Is_Descendant_Unit;

   -- True if Op_Decl is a primitive operator of Base_T (RM 8.4(8))
   function Is_Primitive_Op_Of
     (Op_Decl : Node_Id;
      Base_T  : Node_Id) return Boolean
   is
      Rec  : Node_Rec;
      Norm : constant Node_Id := A95_Sem.Types.Full_Type_Decl (Base_T);
      function Matches_Type (T : Node_Id) return Boolean is
         BT : Node_Id;
         FT : Node_Id;
      begin
         if not Node_Valid (T) or else A95_Sem.Types.Is_Class_Wide (T) then
            return False;
         end if;
         BT := A95_Sem.Types.Base_Type_Decl (T);
         if A95_Sem.Types.Is_Class_Wide (BT) then
            return False;
         end if;
         if BT = Base_T then
            return True;
         end if;
         FT := A95_Sem.Types.Full_Type_Decl (BT);
         return Node_Valid (FT) and then (FT = Base_T or else FT = Norm);
      end Matches_Type;
   begin
      if not Node_Valid (Op_Decl) or else not Node_Valid (Base_T) then
         return False;
      end if;
      Rec := Get_Node (Op_Decl);
      if Rec.Elem_Kind /= A_Declaration
        or else Rec.Decl_Kind not in
          A_Function_Declaration
          | A_Function_Body_Declaration
          | A_Function_Renaming_Declaration
          | A_Function_Instantiation
          | A_Formal_Function_Declaration
      then
         return False;
      end if;

      -- Check return type
      if Matches_Type (Rec.Sem_Type) then
         return True;
      end if;

      -- Check each parameter type
      for I in 1 .. List_Length (Rec.L2) loop
         declare
            P_Node : constant Node_Id := List_Item (Rec.L2, I);
         begin
            if Node_Valid (P_Node) then
               declare
                  PR : constant Node_Rec := Get_Node (P_Node);
               begin
                  if Matches_Type (PR.Sem_Type) then
                     return True;
                  elsif Node_Valid (PR.C1)
                    and then Matches_Type (Get_Node (PR.C1).Sem_Type)
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end loop;

      return False;
   end Is_Primitive_Op_Of;

   -- Append Def_Name to Result if not already present, applying view replacement if requested
   procedure Append_Candidate
     (Result        : in out Node_Vecs.Vector;
      Def_Name      : Node_Id;
      Replace_Views : Boolean := False)
   is
      New_Decl : constant Node_Id := Decl_Of_Def_Name (Def_Name);
   begin
      if not Node_Valid (Def_Name) then
         return;
      end if;
      for I in Result.First_Index .. Result.Last_Index loop
         declare
            Prev_Def  : constant Node_Id := Result.Element (I);
            Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
         begin
            if Prev_Def = Def_Name then
               return;
            end if;
            if Replace_Views and then Is_View_Replacement (Prev_Decl, New_Decl) then
               Result.Replace_Element (I, Def_Name);
               return;
            end if;
            if Replace_Views
              and then Is_View_Replacement (Prev_Decl => New_Decl, New_Decl => Prev_Decl)
            then
               -- Full view already in Result; do not re-add private/incomplete view
               return;
            end if;
         end;
      end loop;
      Result.Append (Def_Name);
   end Append_Candidate;

   -- =========================================================================
   -- Public Subprograms
   -- =========================================================================

   procedure Push_Scope
     (S         : in out Sem_Context;
      Kind      : Scope_Kind;
      Owner     : Node_Id := Nil_Node_Id;
      Bump_Acc  : Boolean := False)
   is
      Sc : Scope_Rec;
   begin
      -- Entering the body declarative/statement region of a body-only public child
      -- subprogram: parent/ancestor private parts now become visible (RM 10.1.1(12)),
      -- after having been hidden during the context clause and parameter/result profile.
      if Kind = SK_Subprogram
        and then Node_Valid (Owner)
        and then Unit_Valid (S.Cur_Unit)
        and then Get_Unit (S.Cur_Unit).Unit_Decl = Owner
      then
         declare
            URec              : constant Unit_Rec := Get_Unit (S.Cur_Unit);
            Has_Separate_Spec : constant Boolean :=
              Unit_Valid (URec.Corresp_Decl) and then URec.Corresp_Decl /= S.Cur_Unit;
         begin
            if URec.Kind in A_Subprogram_Body
              and then Unit_Valid (URec.Parent_Unit)
              and then not URec.Is_Private_Unit
              and then not Has_Separate_Spec
            then
               for I in S.Scopes.First_Index .. S.Scopes.Last_Index loop
                  declare
                     Anc_Sc : Scope_Rec := S.Scopes.Element (I);
                  begin
                     if Anc_Sc.Kind = SK_Package_Vis and then Node_Valid (Anc_Sc.Owner_Node) then
                        declare
                           Real_Anc : constant Node_Id := Resolve_Owner (S, Anc_Sc.Owner_Node);
                           Pos      : Owner_Sym_Maps.Cursor;
                        begin
                           Anc_Sc.Kind         := SK_Package_Priv;
                           Anc_Sc.Visible_Only := False;
                           Pos := S.Priv_Syms.Find (Real_Anc);
                           if Owner_Sym_Maps.Has_Element (Pos) then
                              Merge_Map_Into_Map
                                (Anc_Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
                           end if;
                           Pos := S.All_Syms.Find (Real_Anc);
                           if Owner_Sym_Maps.Has_Element (Pos) then
                              Merge_Map_Into_Map
                                (Anc_Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
                           end if;
                           S.Scopes.Replace_Element (I, Anc_Sc);
                        end;
                     end if;
                  end;
               end loop;
            end if;
         end;
      end if;

      if Bump_Acc then
         S.Cur_Acc_Level := S.Cur_Acc_Level + 1;
      end if;
      Sc.Kind         := Kind;
      Sc.Owner_Node   := Owner;
      Sc.Acc_Level    := S.Cur_Acc_Level;
      Sc.Visible_Only := (Kind = SK_Package_Vis);
      S.Scopes.Append (Sc);
   end Push_Scope;

   procedure Pop_Scope (S : in out Sem_Context) is
   begin
      if not S.Scopes.Is_Empty then
         S.Scopes.Delete_Last;
      end if;
      if not S.Scopes.Is_Empty then
         S.Cur_Acc_Level := S.Scopes.Last_Element.Acc_Level;
      else
         S.Cur_Acc_Level := 0;
      end if;
   end Pop_Scope;

   function Is_Overloadable (Def_Name : Node_Id) return Boolean is
      Rec  : Node_Rec;
      Decl : Node_Id;
   begin
      if not Node_Valid (Def_Name) then
         return False;
      end if;

      Rec := Get_Node (Def_Name);
      if Rec.Elem_Kind = A_Defining_Name then
         case Rec.Def_Name_Kind is
            when A_Defining_Character_Literal
               | A_Defining_Enumeration_Literal
               | A_Defining_Operator_Symbol =>
               return True;
            when others =>
               null;
         end case;
      end if;

      Decl := Decl_Of_Def_Name (Def_Name);
      if not Node_Valid (Decl) then
         return False;
      end if;

      case Get_Node (Decl).Decl_Kind is
         when An_Enumeration_Literal_Specification
            | A_Procedure_Declaration
            | A_Function_Declaration
            | A_Procedure_Body_Declaration
            | A_Function_Body_Declaration
            | A_Procedure_Renaming_Declaration
            | A_Function_Renaming_Declaration
            | A_Procedure_Instantiation
            | A_Function_Instantiation
            | A_Procedure_Body_Stub
            | A_Function_Body_Stub
            | A_Formal_Procedure_Declaration
            | A_Formal_Function_Declaration
            | An_Entry_Declaration
            | An_Entry_Body_Declaration =>
            return True;

         when others =>
            return False;
      end case;
   end Is_Overloadable;

   procedure Enter_Decl
     (S            : in out Sem_Context;
      Def_Name     : Node_Id;
      Allow_Over   : Boolean := False;
      Check_Homo   : Boolean := True)
   is
      Key      : Node_Id;
      Key_Id   : Name_Id;
      Last_Idx : Positive;
      New_Decl : Node_Id;
      New_Over : Boolean;
      New_Impl : Boolean;
      pragma Unreferenced (Allow_Over);
   begin
      if S.Scopes.Is_Empty or else not Node_Valid (Def_Name) then
         return;
      end if;

      -- Ensure Def_Name is the defining name node
      Key := Def_Name;
      if Get_Node (Key).Elem_Kind = A_Declaration then
         Key := First_Def_Name (Key);
         if not Node_Valid (Key) then
            return;
         end if;
      end if;

      Key_Id := Def_Simple_Key (Key);
      if Key_Id = Nil_Name_Id then
         return;
      end if;

      New_Decl := Decl_Of_Def_Name (Key);
      New_Over := Is_Overloadable (Key);
      New_Impl := Is_Implicit_Decl (New_Decl);

      -- Stamp current accessibility level on defining name and owning decl
      declare
         DRec : Node_Rec := Get_Node (Key);
      begin
         if DRec.Sem_Acc_Level = 0 and then S.Cur_Acc_Level > 0 then
            DRec.Sem_Acc_Level := S.Cur_Acc_Level;
            Set_Node (Key, DRec);
         end if;
      end;
      if Node_Valid (New_Decl) then
         declare
            NRec : Node_Rec := Get_Node (New_Decl);
         begin
            if NRec.Sem_Acc_Level = 0 and then S.Cur_Acc_Level > 0 then
               NRec.Sem_Acc_Level := S.Cur_Acc_Level;
               Set_Node (New_Decl, NRec);
            end if;
         end;
      end if;

      Last_Idx := S.Scopes.Last_Index;

      declare
         Sc  : Scope_Rec := S.Scopes.Element (Last_Idx);
         Pos : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Key_Id);
      begin
         if not Name_Nodes_Maps.Has_Element (Pos) then
            declare
               Vec : Node_Vecs.Vector;
            begin
               Vec.Append (Key);
               Sc.Decls.Insert (Key_Id, Vec);
               S.Scopes.Replace_Element (Last_Idx, Sc);
            end;
            return;
         end if;

         declare
            Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
         begin
            if Contains_Node (Vec, Key) then
               return;
            end if;

            if Check_Homo then
               for I in Vec.First_Index .. Vec.Last_Index loop
                  declare
                     Prev_Def  : constant Node_Id := Vec.Element (I);
                     Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
                     Prev_Over : constant Boolean := Is_Overloadable (Prev_Def);
                     Prev_Impl : constant Boolean := Is_Implicit_Decl (Prev_Decl);
                  begin
                     if not New_Over or else not Prev_Over then
                        -- Non-overloadable conflict check (RM 8.3(26))
                        if Is_View_Replacement (Prev_Decl, New_Decl) then
                           Vec.Replace_Element (I, Key);
                           Sc.Decls.Replace_Element (Pos, Vec);
                           S.Scopes.Replace_Element (Last_Idx, Sc);
                           return;
                        elsif Is_Legal_Completion (Prev_Decl, New_Decl) then
                           -- Body completing spec or stub: keep spec in scope table
                           return;
                        elsif Prev_Impl and then not New_Impl then
                           Vec.Replace_Element (I, Key);
                           Sc.Decls.Replace_Element (Pos, Vec);
                           S.Scopes.Replace_Element (Last_Idx, Sc);
                           return;
                        elsif New_Impl and then not Prev_Impl then
                           return;
                        else
                           Sem_Error
                             (S, Key,
                              "duplicate declaration of '"
                              & Name_Text (Get_Node (Key).Name)
                              & "' in the same declarative region (RM 8.3)");
                           return;
                        end if;
                     else
                        -- Both are overloadable: check homograph (type-conformant profile)
                        if Are_Homographs (S, Prev_Def, Key) then
                           if not Prev_Impl and then Is_Legal_Completion (Prev_Decl, New_Decl) then
                              -- Body/stub/renaming-as-body completing explicit spec: keep spec
                              return;
                           elsif Prev_Impl and then not New_Impl then
                              -- RM 8.3(10): explicit declaration overrides implicit/inherited homograph
                              Vec.Replace_Element (I, Key);
                              Sc.Decls.Replace_Element (Pos, Vec);
                              S.Scopes.Replace_Element (Last_Idx, Sc);
                              return;
                           elsif New_Impl and then not Prev_Impl then
                              -- Explicit already overrides implicit/inherited
                              return;
                           elsif Prev_Impl and then New_Impl then
                              -- Duplicate implicit/inherited declaration: ignore
                              return;
                           else
                              Sem_Error
                                (S, Key,
                                 "homograph declaration conflicts with earlier declaration of '"
                                 & Name_Text (Get_Node (Key).Name)
                                 & "' (RM 8.3)");
                              return;
                           end if;
                        end if;
                     end if;
                  end;
               end loop;
            end if;

            Vec.Append (Key);
            Sc.Decls.Replace_Element (Pos, Vec);
            S.Scopes.Replace_Element (Last_Idx, Sc);
         end;
      end;
   end Enter_Decl;

   procedure Save_Owner_Syms
     (S          : in out Sem_Context;
      Owner      : Node_Id;
      Is_Private : Boolean := False;
      Is_All     : Boolean := False)
   is
      Cur_Decls : Name_Nodes_Maps.Map;
   begin
      if S.Scopes.Is_Empty or else not Node_Valid (Owner) then
         return;
      end if;

      Cur_Decls := S.Scopes.Last_Element.Decls;

      if Is_All then
         Merge_Owner_Map (S.All_Syms, Owner, Cur_Decls, Replace_Views => True);
      elsif Is_Private then
         Merge_Owner_Map (S.Priv_Syms, Owner, Cur_Decls, Replace_Views => True);
         Merge_Owner_Map (S.All_Syms, Owner, Cur_Decls, Replace_Views => True);
      else
         Merge_Owner_Map (S.Vis_Syms, Owner, Cur_Decls, Replace_Views => True);
         Merge_Owner_Map (S.All_Syms, Owner, Cur_Decls, Replace_Views => True);
      end if;
   end Save_Owner_Syms;

   procedure Add_Owner_Sym
     (S          : in out Sem_Context;
      Owner      : Node_Id;
      Def_Name   : Node_Id;
      Is_Private : Boolean := False)
   is
      Key : constant Name_Id := Def_Simple_Key (Def_Name);
      Tmp : Name_Nodes_Maps.Map;
   begin
      if not Node_Valid (Owner) or else not Node_Valid (Def_Name) or else Key = Nil_Name_Id then
         return;
      end if;

      Merge_Sym_Into_Map (Tmp, Key, Def_Name, Replace_Views => True);

      if Is_Private then
         Merge_Owner_Map (S.Priv_Syms, Owner, Tmp, Replace_Views => True);
      else
         Merge_Owner_Map (S.Vis_Syms, Owner, Tmp, Replace_Views => True);
      end if;
      Merge_Owner_Map (S.All_Syms, Owner, Tmp, Replace_Views => True);
   end Add_Owner_Sym;

   procedure Open_Owner_Symbols
     (S            : in out Sem_Context;
      Owner        : Node_Id;
      Include_Priv : Boolean := False)
   is
      Real_Owner : Node_Id;
      Last_Idx   : Positive;
   begin
      if S.Scopes.Is_Empty or else not Node_Valid (Owner) then
         return;
      end if;

      Real_Owner := Resolve_Owner (S, Owner);
      if not Node_Valid (Real_Owner) then
         return;
      end if;

      Last_Idx := S.Scopes.Last_Index;

      declare
         Sc  : Scope_Rec := S.Scopes.Element (Last_Idx);
         Pos : Owner_Sym_Maps.Cursor;
      begin
         Pos := S.Vis_Syms.Find (Real_Owner);
         if Owner_Sym_Maps.Has_Element (Pos) then
            Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
         end if;

         if Include_Priv then
            Pos := S.Priv_Syms.Find (Real_Owner);
            if Owner_Sym_Maps.Has_Element (Pos) then
               Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
            end if;

            Pos := S.All_Syms.Find (Real_Owner);
            if Owner_Sym_Maps.Has_Element (Pos) then
               Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
            end if;
         end if;

         -- If Owner was distinct from Real_Owner (e.g. a package body with All_Syms)
         if Owner /= Real_Owner and then Include_Priv then
            Pos := S.All_Syms.Find (Owner);
            if Owner_Sym_Maps.Has_Element (Pos) then
               Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
            end if;
         end if;

         S.Scopes.Replace_Element (Last_Idx, Sc);
      end;
   end Open_Owner_Symbols;

   procedure Add_Use_Package (S : in out Sem_Context; Pkg_Decl : Node_Id) is
      Real_Pkg : Node_Id;
      Last_Idx : Positive;
   begin
      if S.Scopes.Is_Empty or else not Node_Valid (Pkg_Decl) then
         return;
      end if;

      Real_Pkg := Resolve_Owner (S, Pkg_Decl);
      if not Node_Valid (Real_Pkg) then
         return;
      end if;

      Last_Idx := S.Scopes.Last_Index;
      declare
         Sc : Scope_Rec := S.Scopes.Element (Last_Idx);
      begin
         if not Contains_Node (Sc.Used_Pkgs, Real_Pkg) then
            Sc.Used_Pkgs.Append (Real_Pkg);
            S.Scopes.Replace_Element (Last_Idx, Sc);
         end if;
      end;
   end Add_Use_Package;

   procedure Add_Use_Type (S : in out Sem_Context; Type_Decl : Node_Id) is
      Base_T   : Node_Id;
      Last_Idx : Positive;
   begin
      if S.Scopes.Is_Empty or else not Node_Valid (Type_Decl) then
         return;
      end if;

      Base_T := A95_Sem.Types.Base_Type_Decl (Type_Decl);
      if not Node_Valid (Base_T) then
         Base_T := Type_Decl;
      end if;

      Last_Idx := S.Scopes.Last_Index;
      declare
         Sc : Scope_Rec := S.Scopes.Element (Last_Idx);
      begin
         if not Contains_Node (Sc.Used_Types, Base_T) then
            Sc.Used_Types.Append (Base_T);
            S.Scopes.Replace_Element (Last_Idx, Sc);
         end if;
      end;
   end Add_Use_Type;

   function Can_See_Private_Part (S : Sem_Context; Pkg_Decl : Node_Id) return Boolean is
      Target   : Node_Id;
      Target_U : Unit_Id;
   begin
      if not Node_Valid (Pkg_Decl) then
         return False;
      end if;

      Target := Resolve_Owner (S, Pkg_Decl);
      if not Node_Valid (Target) then
         return False;
      end if;

      -- Direct check on active scope stack: inside private part or body of Target
      for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
         declare
            Sc : constant Scope_Rec := S.Scopes.Element (I);
         begin
            if (Sc.Owner_Node = Target
                or else (Node_Valid (Sc.Owner_Node)
                         and then Resolve_Owner (S, Sc.Owner_Node) = Target))
              and then Sc.Kind in SK_Package_Priv | SK_Package_Body | SK_Protected | SK_Task
            then
               return True;
            end if;
         end;
      end loop;

      -- Child unit / subunit rule (RM 7.3, 8.2, 10.1.1(12)):
      -- Private part of ancestor package is visible in:
      --   * a private descendant (visible part, private part, or body)
      --   * the body or subunit of any descendant
      --   * the private part of a public descendant
      Target_U := Get_Node (Target).Unit;
      if Unit_Valid (Target_U)
        and then Unit_Valid (S.Cur_Unit)
        and then S.Cur_Unit /= Target_U
        and then Is_Descendant_Unit (S.Cur_Unit, Target_U)
      then
         declare
            Cur_URec          : constant Unit_Rec := Get_Unit (S.Cur_Unit);
            Has_Separate_Spec : constant Boolean :=
              Unit_Valid (Cur_URec.Corresp_Decl)
              and then Cur_URec.Corresp_Decl /= S.Cur_Unit;
         begin
            if Cur_URec.Is_Private_Unit
              or else Cur_URec.Kind in A_Subunit
              or else (Cur_URec.Kind in A_Library_Unit_Body and then Has_Separate_Spec)
            then
               return True;
            end if;

            -- Body-only public child subprogram: parent private part is visible ONLY
            -- inside the subprogram body scope (not in its parameter/result profile)
            if Cur_URec.Kind in A_Library_Unit_Body and then not Has_Separate_Spec then
               for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                  if S.Scopes.Element (I).Owner_Node = Cur_URec.Unit_Decl
                    and then S.Scopes.Element (I).Kind = SK_Subprogram
                  then
                     return True;
                  end if;
               end loop;
            end if;

            -- Public child specification: private part of parent visible only in child's private part
            if S.In_Private_Part then
               for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
                  if S.Scopes.Element (I).Owner_Node = Cur_URec.Unit_Decl
                    and then S.Scopes.Element (I).Kind = SK_Package_Priv
                  then
                     return True;
                  end if;
               end loop;
            end if;
         end;
      end if;

      return False;
   end Can_See_Private_Part;

   function Lookup_Current_Scope
     (S    : Sem_Context;
      Name : Name_Id) return Node_Vecs.Vector
   is
      Key : Name_Id;
   begin
      if S.Scopes.Is_Empty or else Name = Nil_Name_Id then
         return Node_Vecs.Empty_Vector;
      end if;

      Key := Norm_Key_Id (Name);
      if Key = Nil_Name_Id then
         return Node_Vecs.Empty_Vector;
      end if;

      declare
         Sc_Ref : constant Scope_Vecs.Constant_Reference_Type :=
           S.Scopes.Constant_Reference (S.Scopes.Last_Index);
         Pos    : constant Name_Nodes_Maps.Cursor := Sc_Ref.Decls.Find (Key);
      begin
         if Name_Nodes_Maps.Has_Element (Pos) then
            return Name_Nodes_Maps.Element (Pos);
         end if;
      end;

      return Node_Vecs.Empty_Vector;
   end Lookup_Current_Scope;

   function Lookup_Selected
     (S            : Sem_Context;
      Owner        : Node_Id;
      Selector     : Name_Id;
      Include_Priv : Boolean := False) return Node_Vecs.Vector
   is
      Result     : Node_Vecs.Vector;
      Real_Owner : Node_Id;
      Key        : Name_Id;
      Eff_Priv   : Boolean;

      procedure Collect_From_Owner_Map
        (Table         : Owner_Sym_Maps.Map;
         Own           : Node_Id;
         Replace_Views : Boolean)
      is
         OPos : constant Owner_Sym_Maps.Cursor := Table.Find (Own);
      begin
         if Owner_Sym_Maps.Has_Element (OPos) then
            declare
               M_Ref : constant Owner_Sym_Maps.Constant_Reference_Type :=
                 Table.Constant_Reference (OPos);
               MPos  : constant Name_Nodes_Maps.Cursor := M_Ref.Find (Key);
            begin
               if Name_Nodes_Maps.Has_Element (MPos) then
                  for Def of Name_Nodes_Maps.Element (MPos) loop
                     Append_Candidate (Result, Def, Replace_Views => Replace_Views);
                  end loop;
               end if;
            end;
         end if;
      end Collect_From_Owner_Map;

      function Same_Enclosing_Region (Sc_Owner : Node_Id) return Boolean is
         Sc_Res : Node_Id;
      begin
         if not Node_Valid (Sc_Owner) then
            return False;
         end if;
         if Sc_Owner = Real_Owner or else Sc_Owner = Owner then
            return True;
         end if;
         Sc_Res := Resolve_Owner (S, Sc_Owner);
         if Node_Valid (Sc_Res)
           and then (Sc_Res = Real_Owner or else Sc_Res = Owner)
         then
            return True;
         end if;
         declare
            SR : constant Node_Rec := Get_Node (Sc_Owner);
         begin
            if SR.Elem_Kind = A_Declaration then
               if Node_Valid (SR.Sem_Decl)
                 and then (SR.Sem_Decl = Real_Owner or else SR.Sem_Decl = Owner)
               then
                  return True;
               end if;
               if Node_Valid (SR.Sem_Body)
                 and then (SR.Sem_Body = Real_Owner or else SR.Sem_Body = Owner)
               then
                  return True;
               end if;
            end if;
         end;
         return False;
      end Same_Enclosing_Region;

   begin
      if not Node_Valid (Owner) or else Selector = Nil_Name_Id then
         return Result;
      end if;

      Key := Norm_Key_Id (Selector);
      if Key = Nil_Name_Id then
         return Result;
      end if;

      Real_Owner := Resolve_Owner (S, Owner);
      if not Node_Valid (Real_Owner) then
         return Result;
      end if;

      Eff_Priv := Include_Priv or else Can_See_Private_Part (S, Real_Owner);

      -- 1. Check active scopes matching Real_Owner (expanded names inside current region, RM 4.1.3(13))
      for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
         declare
            Sc : constant Scope_Rec := S.Scopes.Element (I);
         begin
            if Same_Enclosing_Region (Sc.Owner_Node) then
               if Eff_Priv or else Sc.Kind not in SK_Package_Priv | SK_Package_Body then
                  declare
                     Pos : constant Name_Nodes_Maps.Cursor := Sc.Decls.Find (Key);
                  begin
                     if Name_Nodes_Maps.Has_Element (Pos) then
                        for Def of Name_Nodes_Maps.Element (Pos) loop
                           Append_Candidate (Result, Def, Replace_Views => Eff_Priv);
                        end loop;
                     end if;
                  end;
               end if;
            end if;
         end;
      end loop;

      -- 2. Check saved owner symbol tables
      declare
         ORec : constant Node_Rec := Get_Node (Real_Owner);
         Is_Encapsulated : constant Boolean :=
           ORec.Elem_Kind = A_Declaration
           and then ORec.Decl_Kind in
             A_Package_Declaration
             | A_Generic_Package_Declaration
             | A_Package_Instantiation
             | A_Package_Body_Declaration
             | A_Task_Type_Declaration
             | A_Single_Task_Declaration
             | A_Protected_Type_Declaration
             | A_Single_Protected_Declaration;
      begin
         Collect_From_Owner_Map (S.Vis_Syms, Real_Owner, Replace_Views => Eff_Priv);

         if Eff_Priv then
            Collect_From_Owner_Map (S.Priv_Syms, Real_Owner, Replace_Views => True);
         end if;

         if not Is_Encapsulated or else Eff_Priv then
            Collect_From_Owner_Map (S.All_Syms, Real_Owner, Replace_Views => Eff_Priv);
            if Owner /= Real_Owner then
               Collect_From_Owner_Map (S.All_Syms, Owner, Replace_Views => Eff_Priv);
            end if;
            if Eff_Priv
              and then ORec.Elem_Kind = A_Declaration
              and then Node_Valid (ORec.Sem_Body)
              and then ORec.Sem_Body /= Real_Owner
            then
               Collect_From_Owner_Map (S.All_Syms, ORec.Sem_Body, Replace_Views => True);
            end if;
         end if;

         -- For subtypes / private views of records, tasks, or protected types,
         -- also check the base/full type declaration if nothing was found directly.
         if Result.Is_Empty
           and then ORec.Elem_Kind = A_Declaration
           and then ORec.Decl_Kind in A_Subtype_Declaration | A_Type_Declaration
         then
            declare
               Base_T : constant Node_Id := A95_Sem.Types.Base_Type_Decl (Real_Owner);
               Full_T : constant Node_Id := A95_Sem.Types.Full_Type_Decl (Real_Owner);
            begin
               if Node_Valid (Base_T) and then Base_T /= Real_Owner then
                  Collect_From_Owner_Map (S.Vis_Syms, Base_T, Replace_Views => Eff_Priv);
                  if Eff_Priv or else Get_Node (Base_T).Decl_Kind = An_Ordinary_Type_Declaration then
                     Collect_From_Owner_Map (S.All_Syms, Base_T, Replace_Views => Eff_Priv);
                  end if;
               end if;
               if Result.Is_Empty
                 and then Node_Valid (Full_T)
                 and then Full_T /= Real_Owner
                 and then Full_T /= Base_T
               then
                  declare
                     Full_Pkg : constant Node_Id := Get_Node (Full_T).Parent;
                     Full_Vis : constant Boolean :=
                       Eff_Priv
                       or else (not A95_Sem.Types.Is_Private_View (Real_Owner))
                       or else Can_See_Private_Part (S, Full_Pkg);
                  begin
                     if Full_Vis then
                        Collect_From_Owner_Map (S.Vis_Syms, Full_T, Replace_Views => True);
                        Collect_From_Owner_Map (S.All_Syms, Full_T, Replace_Views => True);
                     end if;
                  end;
               end if;
            end;
         end if;
      end;

      return Result;
   end Lookup_Selected;

   function Lookup_Direct
     (S          : Sem_Context;
      Name       : Name_Id;
      Allow_Ops  : Boolean := True) return Node_Vecs.Vector
   is
      Result       : Node_Vecs.Vector;
      Key          : Name_Id;
      Is_Op_Name   : Boolean;
      Has_Direct   : Boolean := False;
      Direct_Count : Natural := 0;

      -- True if Cand is already in Result, or is hidden by a directly visible
      -- homograph from Pass 1 (RM 8.3(12), RM 8.4(10)).
      -- Note: two homographs from different use-clauses do NOT hide each other;
      -- both must be returned so overload resolution detects the ambiguity!
      function Hidden_By_Direct
        (Cand      : Node_Id;
         Limit_Cnt : Natural) return Boolean
      is
      begin
         for I in Result.First_Index .. Result.Last_Index loop
            declare
               Existing : constant Node_Id := Result.Element (I);
            begin
               if Existing = Cand then
                  return True;
               end if;
               if I <= Limit_Cnt then
                  if not Is_Overloadable (Existing) then
                     return True;
                  end if;
                  if Is_Overloadable (Cand) and then Are_Homographs (S, Existing, Cand) then
                     return True;
                  end if;
               end if;
            end;
         end loop;
         return False;
      end Hidden_By_Direct;

   begin
      if S.Scopes.Is_Empty or else Name = Nil_Name_Id then
         return Result;
      end if;

      Key := Norm_Key_Id (Name);
      if Key = Nil_Name_Id then
         return Result;
      end if;

      Is_Op_Name := Is_Operator_Key (Key);
      if Is_Op_Name and then not Allow_Ops then
         return Result;
      end if;

      -- ======================================================================
      -- Pass 1: Direct visibility through enclosing scopes (RM 8.3)
      -- ======================================================================
      for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
         declare
            Sc_Ref : constant Scope_Vecs.Constant_Reference_Type :=
              S.Scopes.Constant_Reference (I);
            Pos    : constant Name_Nodes_Maps.Cursor := Sc_Ref.Decls.Find (Key);
         begin
            if Name_Nodes_Maps.Has_Element (Pos) then
               declare
                  Found : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
               begin
                  if not Found.Is_Empty then
                     declare
                        First_Over : constant Boolean := Is_Overloadable (Found.First_Element);
                     begin
                        if not First_Over then
                           if not Has_Direct then
                              -- Innermost directly visible non-overloadable declaration
                              -- hides ALL outer and use-visible declarations (RM 8.3, 8.4(10)).
                              Result.Append (Found.First_Element);
                              return Result;
                           else
                              -- Inner overloadable hides outer non-overloadable (RM 8.3(12))
                              exit;
                           end if;
                        else
                           Has_Direct := True;
                           for Cand of Found loop
                              if Is_Overloadable (Cand)
                                and then not Hidden_By_Direct (Cand, Natural (Result.Length))
                              then
                                 Result.Append (Cand);
                              end if;
                           end loop;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      Direct_Count := Natural (Result.Length);

      -- ======================================================================
      -- Pass 2: Use-package clauses (RM 8.4(8-11))
      -- ======================================================================
      declare
         Use_Cands    : Node_Vecs.Vector;
         Has_Non_Over : Boolean := False;
      begin
         for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
            declare
               UPkgs : constant Node_Vecs.Vector := S.Scopes.Element (I).Used_Pkgs;
            begin
               for Pkg of UPkgs loop
                  declare
                     Matches : constant Node_Vecs.Vector :=
                       Lookup_Selected (S, Pkg, Key, Include_Priv => False);
                  begin
                     for Cand of Matches loop
                        if not Contains_Node (Use_Cands, Cand) then
                           Use_Cands.Append (Cand);
                           if not Is_Overloadable (Cand) then
                              Has_Non_Over := True;
                           end if;
                        end if;
                     end loop;
                  end;
               end loop;
            end;
         end loop;

         if not Use_Cands.Is_Empty then
            if Has_Non_Over then
               -- RM 8.4(10-11):
               -- If any directly visible declaration exists, or if 2+ distinct potentially
               -- use-visible declarations exist with at least one non-overloadable,
               -- none of them is made use-visible.
               if not Has_Direct and then Natural (Use_Cands.Length) = 1 then
                  Result.Append (Use_Cands.First_Element);
               end if;
            else
               -- All potentially use-visible declarations are overloadable:
               -- include each one not hidden by a directly visible homograph (RM 8.4(10)).
               for Cand of Use_Cands loop
                  if not Hidden_By_Direct (Cand, Direct_Count) then
                     Result.Append (Cand);
                  end if;
               end loop;
            end if;
         end if;
      end;

      -- ======================================================================
      -- Pass 3: Use-type clauses for primitive operators (RM 8.4(8-9))
      -- ======================================================================
      if Is_Op_Name then
         for I in reverse S.Scopes.First_Index .. S.Scopes.Last_Index loop
            declare
               UTypes : constant Node_Vecs.Vector := S.Scopes.Element (I).Used_Types;
            begin
               for Base_T of UTypes loop
                  if Node_Valid (Base_T) then
                     declare
                        Decl_Pkg : constant Node_Id := Get_Node (Base_T).Parent;
                     begin
                        if Node_Valid (Decl_Pkg) then
                           declare
                              See_Priv : constant Boolean :=
                                Can_See_Private_Part (S, Decl_Pkg);
                              Ops : constant Node_Vecs.Vector :=
                                Lookup_Selected (S, Decl_Pkg, Key, Include_Priv => See_Priv);
                           begin
                              for Op_Def of Ops loop
                                 if Is_Primitive_Op_Of (Decl_Of_Def_Name (Op_Def), Base_T)
                                   and then not Hidden_By_Direct (Op_Def, Direct_Count)
                                 then
                                    Result.Append (Op_Def);
                                 end if;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
               end loop;
            end;
         end loop;
      end if;

      return Result;
   end Lookup_Direct;

end A95_Sem.Scopes;
