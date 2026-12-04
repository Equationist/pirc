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
         if Rec.Def_Name_Kind = A_Defining_Expanded_Name and then Node_Valid (Rec.C2) then
            return Norm_Key_Id (Get_Node (Rec.C2).Name);
         elsif Rec.Name /= Nil_Name_Id then
            return Norm_Key_Id (Rec.Name);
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
      -- Synthesized generic formal subprogram aliases represent explicit generic
      -- formal declarations (RM 12.6, 8.3(10)), not implicit/inherited operations.
      if Rec.Is_Part_Of_Instance
        and then Node_Valid (Rec.Sem_Inst_From)
        and then (Get_Node (Rec.Sem_Inst_From).Decl_Kind = A_Formal_Procedure_Declaration or else Get_Node (Rec.Sem_Inst_From).Decl_Kind = A_Formal_Function_Declaration)
      then
         return False;
      end if;
      return Rec.Is_Part_Of_Implicit
        or else Rec.Is_Part_Of_Inherited
        or else Rec.Decl_Origin /= An_Explicit_Declaration;
   end Is_Implicit_Decl;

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
                     if Rec.Is_Part_Of_Instance
                       and then not Node_Valid (Rec.C2)
                       and then (Owner_Sym_Maps.Contains (S.Vis_Syms, Cur)
                                 or else Owner_Sym_Maps.Contains (S.Priv_Syms, Cur)
                                 or else Owner_Sym_Maps.Contains (S.All_Syms, Cur))
                     then
                        exit;
                     elsif Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                        Cur := Rec.Sem_Decl;
                     elsif Node_Valid (Rec.C2)
                       and then Node_Valid (Get_Node (Rec.C2).Sem_Decl)
                       and then Get_Node (Rec.C2).Sem_Decl /= Cur
                     then
                        Cur := Get_Node (Rec.C2).Sem_Decl;
                     else
                        exit;
                     end if;

                  when A_Package_Instantiation
                     | A_Formal_Package_Declaration
                     | A_Formal_Package_Declaration_With_Box =>
                     if Owner_Sym_Maps.Contains (S.Vis_Syms, Cur)
                       or else Owner_Sym_Maps.Contains (S.Priv_Syms, Cur)
                       or else Owner_Sym_Maps.Contains (S.All_Syms, Cur)
                     then
                        exit;
                     elsif Node_Valid (Rec.Sem_Extra) and then Rec.Sem_Extra /= Cur then
                        Cur := Rec.Sem_Extra;
                     elsif Node_Valid (Rec.Sem_Decl) and then Rec.Sem_Decl /= Cur then
                        Cur := Rec.Sem_Decl;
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
            return (NK = A_Package_Body_Declaration or else NK = A_Package_Body_Stub);

         when A_Task_Type_Declaration | A_Single_Task_Declaration =>
            return (NK = A_Task_Body_Declaration or else NK = A_Task_Body_Stub);

         when A_Protected_Type_Declaration | A_Single_Protected_Declaration =>
            return (NK = A_Protected_Body_Declaration or else NK = A_Protected_Body_Stub);

         when A_Procedure_Declaration | A_Generic_Procedure_Declaration =>
            return (NK = A_Procedure_Body_Declaration or else NK = A_Procedure_Body_Stub or else NK = A_Procedure_Renaming_Declaration);

         when A_Function_Declaration | A_Generic_Function_Declaration =>
            return (NK = A_Function_Body_Declaration or else NK = A_Function_Body_Stub or else NK = A_Function_Renaming_Declaration);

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
        or else ((PK = A_Private_Type_Declaration or else PK = A_Private_Extension_Declaration)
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
        and then (Get_Node (Decl).Decl_Kind = A_Function_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Body_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Renaming_Declaration or else Get_Node (Decl).Decl_Kind = A_Function_Instantiation or else Get_Node (Decl).Decl_Kind = A_Function_Body_Stub or else Get_Node (Decl).Decl_Kind = A_Formal_Function_Declaration);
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
              A95_Sem.Types.Full_Type_Decl (A95_Sem.Types.Base_Type_Decl (Get_Node (DA).Sem_Type));
            TB : constant Node_Id :=
              A95_Sem.Types.Full_Type_Decl (A95_Sem.Types.Base_Type_Decl (Get_Node (DB).Sem_Type));
         begin
            return Node_Valid (TA) and then TA = TB;
         end;
      elsif Is_Enum_Lit_Decl (DA) and then Is_Function_Like (DB) then
         declare
            FB : Node_Id := DB;
         begin
            if Get_Node (DB).Decl_Kind = A_Function_Instantiation
              and then Node_Valid (Get_Node (DB).Sem_Decl)
            then
               FB := Get_Node (DB).Sem_Decl;
            end if;
            if List_Length (Get_Node (FB).L2) /= 0 then
               return False;
            end if;
            declare
               TA : constant Node_Id :=
                 A95_Sem.Types.Full_Type_Decl (A95_Sem.Types.Base_Type_Decl (Get_Node (DA).Sem_Type));
               TB : constant Node_Id :=
                 A95_Sem.Types.Full_Type_Decl (A95_Sem.Types.Base_Type_Decl (Get_Node (FB).Sem_Type));
            begin
               return Node_Valid (TA) and then TA = TB;
            end;
         end;
      elsif Is_Function_Like (DA) and then Is_Enum_Lit_Decl (DB) then
         declare
            FA : Node_Id := DA;
         begin
            if Get_Node (DA).Decl_Kind = A_Function_Instantiation
              and then Node_Valid (Get_Node (DA).Sem_Decl)
            then
               FA := Get_Node (DA).Sem_Decl;
            end if;
            if List_Length (Get_Node (FA).L2) /= 0 then
               return False;
            end if;
            declare
               TA : constant Node_Id :=
                 A95_Sem.Types.Full_Type_Decl (A95_Sem.Types.Base_Type_Decl (Get_Node (FA).Sem_Type));
               TB : constant Node_Id :=
                 A95_Sem.Types.Full_Type_Decl (A95_Sem.Types.Base_Type_Decl (Get_Node (DB).Sem_Type));
            begin
               return Node_Valid (TA) and then TA = TB;
            end;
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
      Pos      : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (M, Key);
      New_Decl : constant Node_Id := Decl_Of_Def_Name (Def_Name);
   begin
      if Key = Nil_Name_Id or else not Node_Valid (Def_Name) then
         return;
      end if;

      if not Name_Nodes_Maps.Has_Element (Pos) then
         declare
            Vec : Node_Vecs.Vector;
         begin
            Node_Vecs.Append (Vec, Def_Name);
            Name_Nodes_Maps.Insert (M, Key, Vec);
         end;
         return;
      end if;

      declare
         Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
      begin
         if Node_Vecs.Contains (Vec, Def_Name) then
            return;
         end if;

         if Replace_Views then
            for I in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
               declare
                  Prev_Def  : constant Node_Id := Node_Vecs.Element (Vec, I);
                  Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
               begin
                  if Is_View_Replacement (Prev_Decl, New_Decl) then
                     Node_Vecs.Replace_Element (Vec, I, Def_Name);
                     Name_Nodes_Maps.Include (M, Key, Vec);
                     return;
                  elsif Is_Legal_Completion (Prev_Decl, New_Decl) then
                     declare
                        Prev_Over_Subp : constant Boolean :=
                          Node_Valid (Prev_Decl)
                          and then (Get_Node (Prev_Decl).Decl_Kind = A_Procedure_Declaration or else Get_Node (Prev_Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Prev_Decl).Decl_Kind = A_Function_Declaration or else Get_Node (Prev_Decl).Decl_Kind = A_Generic_Function_Declaration or else Get_Node (Prev_Decl).Decl_Kind = An_Entry_Declaration or else Get_Node (Prev_Decl).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (Prev_Decl).Decl_Kind = A_Function_Body_Stub);
                     begin
                        -- RM 8.3(10), 8.5.4: For overloadable subprogram/entry specs, only
                        -- suppress New_Decl when Prev_Decl is explicit and New_Decl actually
                        -- completes Prev_Decl (never drop an explicit renaming-as-declaration
                        -- or distinct overload, e.g. c83031a).
                        if not Prev_Over_Subp
                          or else (not Is_Implicit_Decl (Prev_Decl)
                                   and then Node_Valid (New_Decl)
                                   and then (Get_Node (New_Decl).Sem_Decl = Prev_Decl
                                             or else Get_Node (Prev_Decl).Sem_Body = New_Decl))
                        then
                           -- Body completing spec: keep spec in symbol table
                           return;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end if;

         Node_Vecs.Append (Vec, Def_Name);
         Name_Nodes_Maps.Include (M, Key, Vec);
      end;
   end Merge_Sym_Into_Map;

   procedure Merge_Map_Into_Map
     (Dest          : in out Name_Nodes_Maps.Map;
      Src           : Name_Nodes_Maps.Map;
      Replace_Views : Boolean := True)
   is
      Cur : Name_Nodes_Maps.Cursor := Name_Nodes_Maps.First (Src);
   begin
      while Name_Nodes_Maps.Has_Element (Cur) loop
         declare
            Key : constant Name_Id := Name_Nodes_Maps.Key (Cur);
            Vec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Cur);
         begin
            for V_Idx in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
               Merge_Sym_Into_Map (Dest, Key, Node_Vecs.Element (Vec, V_Idx), Replace_Views => Replace_Views);
            end loop;
         end;
         Name_Nodes_Maps.Next (Cur);
      end loop;
   end Merge_Map_Into_Map;

   function Deep_Copy_Sym_Map (Src : Name_Nodes_Maps.Map) return Name_Nodes_Maps.Map is
      Res : Name_Nodes_Maps.Map;
      Cur : Name_Nodes_Maps.Cursor := Name_Nodes_Maps.First (Src);
   begin
      while Name_Nodes_Maps.Has_Element (Cur) loop
         declare
            V_Copy : Node_Vecs.Vector;
         begin
            Node_Vecs.Copy_Vector (V_Copy, Name_Nodes_Maps.Element (Cur));
            Name_Nodes_Maps.Insert (Res, Name_Nodes_Maps.Key (Cur), V_Copy);
         end;
         Name_Nodes_Maps.Next (Cur);
      end loop;
      return Res;
   end Deep_Copy_Sym_Map;

   procedure Merge_Owner_Map
     (Table         : in out Owner_Sym_Maps.Map;
      Owner         : Node_Id;
      Src           : Name_Nodes_Maps.Map;
      Replace_Views : Boolean := True)
   is
      Pos : constant Owner_Sym_Maps.Cursor := Owner_Sym_Maps.Find (Table, Owner);
   begin
      if not Owner_Sym_Maps.Has_Element (Pos) then
         declare
            Fresh : Name_Nodes_Maps.Map;
         begin
            Merge_Map_Into_Map (Fresh, Src, Replace_Views => Replace_Views);
            Owner_Sym_Maps.Insert (Table, Owner, Fresh);
         end;
      else
         declare
            Existing : Name_Nodes_Maps.Map := Owner_Sym_Maps.Element (Pos);
         begin
            Merge_Map_Into_Map (Existing, Src, Replace_Views => Replace_Views);
            Owner_Sym_Maps.Include (Table, Owner, Existing);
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
        or else (Rec.Decl_Kind /= A_Function_Declaration and then Rec.Decl_Kind /= A_Function_Body_Declaration and then Rec.Decl_Kind /= A_Function_Renaming_Declaration and then Rec.Decl_Kind /= A_Function_Instantiation and then Rec.Decl_Kind /= A_Formal_Function_Declaration)
      then
         return False;
      end if;

      -- RM 8.4(8), 3.2.3(6): Unwind generic function instantiation to its cloned spec
      if Rec.Decl_Kind = A_Function_Instantiation
        and then Node_Valid (Rec.Sem_Decl)
      then
         Rec := Get_Node (Rec.Sem_Decl);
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
      for I in Node_Vecs.First_Index (Result) .. Node_Vecs.Last_Index (Result) loop
         declare
            Prev_Def  : constant Node_Id := Node_Vecs.Element (Result, I);
            Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
         begin
            if Prev_Def = Def_Name then
               return;
            end if;
            if Replace_Views and then Is_View_Replacement (Prev_Decl, New_Decl) then
               Node_Vecs.Replace_Element (Result, I, Def_Name);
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
      Node_Vecs.Append (Result, Def_Name);
   end Append_Candidate;

   -- =========================================================================
   -- Public Subprograms
   -- =========================================================================

   procedure Push_Scope
     (S         : Sem_Context;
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
               for I in Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                  declare
                     Anc_Sc : Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
                  begin
                     if Anc_Sc.Kind = SK_Package_Vis and then Node_Valid (Anc_Sc.Owner_Node) then
                        declare
                           Real_Anc : constant Node_Id := Resolve_Owner (S, Anc_Sc.Owner_Node);
                           Pos      : Owner_Sym_Maps.Cursor;
                        begin
                           Anc_Sc.Kind         := SK_Package_Priv;
                           Anc_Sc.Visible_Only := False;
                           Pos := Owner_Sym_Maps.Find (S.Priv_Syms, Real_Anc);
                           if Owner_Sym_Maps.Has_Element (Pos) then
                              Merge_Map_Into_Map
                                (Anc_Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
                           end if;
                           Pos := Owner_Sym_Maps.Find (S.All_Syms, Real_Anc);
                           if Owner_Sym_Maps.Has_Element (Pos) then
                              Merge_Map_Into_Map
                                (Anc_Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
                           end if;
                           Scope_Vecs.Replace_Element (S.Scopes, I, Anc_Sc);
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
      Scope_Vecs.Append (S.Scopes, Sc);
   end Push_Scope;

   procedure Pop_Scope (S : Sem_Context) is
   begin
      if not Scope_Vecs.Is_Empty (S.Scopes) then
         Scope_Vecs.Delete_Last (S.Scopes);
      end if;
      if not Scope_Vecs.Is_Empty (S.Scopes) then
         S.Cur_Acc_Level := Scope_Vecs.Last_Element (S.Scopes).Acc_Level;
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
            | An_Entry_Body_Declaration =>
            return True;

         when An_Entry_Declaration =>
            -- RM 8.3(7), 9.5.2: Single entries are overloadable; entry families are NOT.
            return not Node_Valid (Get_Node (Decl).C1);

         when others =>
            return False;
      end case;
   end Is_Overloadable;

   procedure Enter_Decl
     (S            : Sem_Context;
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
      if Scope_Vecs.Is_Empty (S.Scopes) or else not Node_Valid (Def_Name) then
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

      Last_Idx := Scope_Vecs.Last_Index (S.Scopes);

      -- RM 8.1(10), 8.3(10): Package visible part and private part belong to the
      -- same declarative region. An implicit declaration (e.g. derived enum literal
      -- or inherited op) in the private part is overridden (not declared) if an
      -- explicit homograph was already declared in the visible part of the same package.
      if New_Over and then New_Impl
        and then Scope_Vecs.Element (S.Scopes, Last_Idx).Kind = SK_Package_Priv
        and then Last_Idx > Scope_Vecs.First_Index (S.Scopes)
      then
         declare
            Vis_Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, Last_Idx - 1);
            VPos   : Name_Nodes_Maps.Cursor;
         begin
            if Vis_Sc.Kind = SK_Package_Vis
              and then Vis_Sc.Owner_Node = Scope_Vecs.Element (S.Scopes, Last_Idx).Owner_Node
            then
               VPos := Name_Nodes_Maps.Find (Vis_Sc.Decls, Key_Id);
               if Name_Nodes_Maps.Has_Element (VPos) then
                  declare
                     VVec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (VPos);
                  begin
                     for VI in Node_Vecs.First_Index (VVec) .. Node_Vecs.Last_Index (VVec) loop
                        declare
                           Prev_Def : constant Node_Id := Node_Vecs.Element (VVec, VI);
                        begin
                           if Is_Overloadable (Prev_Def)
                             and then not Is_Implicit_Decl (Decl_Of_Def_Name (Prev_Def))
                             and then Are_Homographs (S, Prev_Def, Key)
                           then
                              return;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end if;
         end;
      end if;

      declare
         Sc  : Scope_Rec := Scope_Vecs.Element (S.Scopes, Last_Idx);
         Pos : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc.Decls, Key_Id);
      begin
         if not Name_Nodes_Maps.Has_Element (Pos) then
            declare
               Vec : Node_Vecs.Vector;
            begin
               Node_Vecs.Append (Vec, Key);
               Name_Nodes_Maps.Insert (Sc.Decls, Key_Id, Vec);
               Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
            end;
            return;
         end if;

         declare
            Vec : Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
         begin
            if Node_Vecs.Contains (Vec, Key) then
               return;
            end if;

            if not Check_Homo and then New_Over then
               if not New_Impl then
                  -- Even inside a generic instance (where explicit homographs from
                  -- distinct formal types are allowed per RM 12.3(18)), an explicit
                  -- subprogram declaration still overrides an implicit/inherited
                  -- homograph in the same declarative region (RM 8.3(10)).
                  for I in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
                     declare
                        Prev_Def  : constant Node_Id := Node_Vecs.Element (Vec, I);
                        Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
                     begin
                        if Is_Overloadable (Prev_Def)
                          and then Is_Implicit_Decl (Prev_Decl)
                          and then Are_Homographs (S, Prev_Def, Key)
                        then
                           Node_Vecs.Replace_Element (Vec, I, Key);
                           Name_Nodes_Maps.Include (Sc.Decls, Key_Id, Vec);
                           Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
                           return;
                        end if;
                     end;
                  end loop;
               else
                  -- Implicit declaration (e.g. derived enum literal) is not declared
                  -- if an explicit homograph already exists in the same scope (RM 8.3(10)).
                  for VI in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
                     declare
                        Prev_Def : constant Node_Id := Node_Vecs.Element (Vec, VI);
                     begin
                        if Is_Overloadable (Prev_Def)
                          and then not Is_Implicit_Decl (Decl_Of_Def_Name (Prev_Def))
                          and then Are_Homographs (S, Prev_Def, Key)
                        then
                           return;
                        end if;
                     end;
                  end loop;
               end if;
            end if;

            if Check_Homo then
               for I in Node_Vecs.First_Index (Vec) .. Node_Vecs.Last_Index (Vec) loop
                  declare
                     Prev_Def  : constant Node_Id := Node_Vecs.Element (Vec, I);
                     Prev_Decl : constant Node_Id := Decl_Of_Def_Name (Prev_Def);
                     Prev_Over : constant Boolean := Is_Overloadable (Prev_Def);
                     Prev_Impl : constant Boolean := Is_Implicit_Decl (Prev_Decl);
                  begin
                     if not New_Over or else not Prev_Over then
                        -- Non-overloadable conflict check (RM 8.3(26))
                        if Is_View_Replacement (Prev_Decl, New_Decl) then
                           Node_Vecs.Replace_Element (Vec, I, Key);
                           Name_Nodes_Maps.Include (Sc.Decls, Key_Id, Vec);
                           Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
                           return;
                        elsif Is_Legal_Completion (Prev_Decl, New_Decl) then
                           -- Body completing spec or stub: keep spec in scope table
                           return;
                        elsif Prev_Impl and then not New_Impl then
                           Node_Vecs.Replace_Element (Vec, I, Key);
                           Name_Nodes_Maps.Include (Sc.Decls, Key_Id, Vec);
                           Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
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
                              Node_Vecs.Replace_Element (Vec, I, Key);
                              Name_Nodes_Maps.Include (Sc.Decls, Key_Id, Vec);
                              Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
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

            Node_Vecs.Append (Vec, Key);
            Name_Nodes_Maps.Include (Sc.Decls, Key_Id, Vec);
            Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
         end;
      end;
   end Enter_Decl;

   procedure Save_Owner_Syms
     (S          : Sem_Context;
      Owner      : Node_Id;
      Is_Private : Boolean := False;
      Is_All     : Boolean := False)
   is
      Cur_Decls : Name_Nodes_Maps.Map;
   begin
      if Scope_Vecs.Is_Empty (S.Scopes) or else not Node_Valid (Owner) then
         return;
      end if;

      Cur_Decls := Scope_Vecs.Last_Element (S.Scopes).Decls;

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
     (S          : Sem_Context;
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

      -- If Owner is a package instantiation (e.g. library-level parent instance `P_Inst`
      -- having a child instantiation `P_Inst.Child_Inst`), also register the child symbol
      -- on the instance's cloned package spec (`Sem_Decl`) so selected lookups via either
      -- the instantiation node or its cloned spec find it (RM 10.1.1(9)).
      if Get_Node (Owner).Elem_Kind = A_Declaration
        and then Get_Node (Owner).Decl_Kind = A_Package_Instantiation
        and then Node_Valid (Get_Node (Owner).Sem_Decl)
        and then Get_Node (Owner).Sem_Decl /= Owner
      then
         declare
            Spec_Own : constant Node_Id := Get_Node (Owner).Sem_Decl;
         begin
            if Is_Private then
               Merge_Owner_Map (S.Priv_Syms, Spec_Own, Tmp, Replace_Views => True);
            else
               Merge_Owner_Map (S.Vis_Syms, Spec_Own, Tmp, Replace_Views => True);
            end if;
            Merge_Owner_Map (S.All_Syms, Spec_Own, Tmp, Replace_Views => True);
         end;
      end if;
   end Add_Owner_Sym;

   procedure Copy_Owner_Syms
     (S         : Sem_Context;
      Src_Owner : Node_Id;
      Dst_Owner : Node_Id;
      Copy_Priv : Boolean := False)
   is
      Pos : Owner_Sym_Maps.Cursor;
   begin
      if not Node_Valid (Src_Owner) or else not Node_Valid (Dst_Owner)
        or else Src_Owner = Dst_Owner
      then
         return;
      end if;

      Pos := Owner_Sym_Maps.Find (S.Vis_Syms, Src_Owner);
      if Owner_Sym_Maps.Has_Element (Pos) then
         Owner_Sym_Maps.Include (S.Vis_Syms, Dst_Owner, Deep_Copy_Sym_Map (Owner_Sym_Maps.Element (Pos)));
      end if;

      if Copy_Priv then
         Pos := Owner_Sym_Maps.Find (S.Priv_Syms, Src_Owner);
         if Owner_Sym_Maps.Has_Element (Pos) then
            Owner_Sym_Maps.Include (S.Priv_Syms, Dst_Owner, Deep_Copy_Sym_Map (Owner_Sym_Maps.Element (Pos)));
         end if;
         Pos := Owner_Sym_Maps.Find (S.All_Syms, Src_Owner);
         if Owner_Sym_Maps.Has_Element (Pos) then
            Owner_Sym_Maps.Include (S.All_Syms, Dst_Owner, Deep_Copy_Sym_Map (Owner_Sym_Maps.Element (Pos)));
         end if;
      end if;
   end Copy_Owner_Syms;

   function Already_In_Current_Scope
     (S        : Sem_Context;
      Def_Name : Node_Id) return Boolean
   is
      Existing : constant Node_Vecs.Vector :=
        Lookup_Current_Scope (S, Def_Simple_Key (Def_Name));
   begin
      for I in Node_Vecs.First_Index (Existing) .. Node_Vecs.Last_Index (Existing) loop
         if Node_Vecs.Element (Existing, I) = Def_Name then
            return True;
         end if;
      end loop;
      return False;
   end Already_In_Current_Scope;

   procedure Open_Owner_Symbols
     (S            : Sem_Context;
      Owner        : Node_Id;
      Include_Priv : Boolean := False)
   is
      Real_Owner : Node_Id;
      Last_Idx   : Positive;
   begin
      if Scope_Vecs.Is_Empty (S.Scopes) or else not Node_Valid (Owner) then
         return;
      end if;

      Real_Owner := Resolve_Owner (S, Owner);
      if not Node_Valid (Real_Owner) then
         return;
      end if;

      Last_Idx := Scope_Vecs.Last_Index (S.Scopes);

      declare
         Sc  : Scope_Rec := Scope_Vecs.Element (S.Scopes, Last_Idx);
         Pos : Owner_Sym_Maps.Cursor;
      begin
         Pos := Owner_Sym_Maps.Find (S.Vis_Syms, Real_Owner);
         if Owner_Sym_Maps.Has_Element (Pos) then
            Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
         end if;

         if Include_Priv then
            Pos := Owner_Sym_Maps.Find (S.Priv_Syms, Real_Owner);
            if Owner_Sym_Maps.Has_Element (Pos) then
               Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
            end if;

            Pos := Owner_Sym_Maps.Find (S.All_Syms, Real_Owner);
            if Owner_Sym_Maps.Has_Element (Pos) then
               Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
            end if;
         end if;

         -- If Owner was distinct from Real_Owner (e.g. a package body with All_Syms)
         if Owner /= Real_Owner and then Include_Priv then
            Pos := Owner_Sym_Maps.Find (S.All_Syms, Owner);
            if Owner_Sym_Maps.Has_Element (Pos) then
               Merge_Map_Into_Map (Sc.Decls, Owner_Sym_Maps.Element (Pos), Replace_Views => True);
            end if;
         end if;

         Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
      end;
   end Open_Owner_Symbols;

   procedure Add_Use_Package (S : Sem_Context; Pkg_Decl : Node_Id) is
      Real_Pkg : Node_Id;
      Last_Idx : Positive;
   begin
      if Scope_Vecs.Is_Empty (S.Scopes) or else not Node_Valid (Pkg_Decl) then
         return;
      end if;

      Real_Pkg := Resolve_Owner (S, Pkg_Decl);
      if not Node_Valid (Real_Pkg) then
         return;
      end if;

      Last_Idx := Scope_Vecs.Last_Index (S.Scopes);
      declare
         Sc : Scope_Rec := Scope_Vecs.Element (S.Scopes, Last_Idx);
      begin
         if not Node_Vecs.Contains (Sc.Used_Pkgs, Real_Pkg) then
            Node_Vecs.Append (Sc.Used_Pkgs, Real_Pkg);
            Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
         end if;
      end;
   end Add_Use_Package;

   procedure Add_Use_Type (S : Sem_Context; Type_Decl : Node_Id) is
      Base_T   : Node_Id;
      Last_Idx : Positive;
   begin
      if Scope_Vecs.Is_Empty (S.Scopes) or else not Node_Valid (Type_Decl) then
         return;
      end if;

      Base_T := A95_Sem.Types.Base_Type_Decl (Type_Decl);
      if not Node_Valid (Base_T) then
         Base_T := Type_Decl;
      end if;

      Last_Idx := Scope_Vecs.Last_Index (S.Scopes);
      declare
         Sc : Scope_Rec := Scope_Vecs.Element (S.Scopes, Last_Idx);
      begin
         if not Node_Vecs.Contains (Sc.Used_Types, Base_T) then
            Node_Vecs.Append (Sc.Used_Types, Base_T);
            Scope_Vecs.Replace_Element (S.Scopes, Last_Idx, Sc);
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
      for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
         declare
            Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
         begin
            if (Sc.Owner_Node = Target
                or else (Node_Valid (Sc.Owner_Node)
                         and then Resolve_Owner (S, Sc.Owner_Node) = Target))
              and then ((Sc.Kind = SK_Package_Priv or else Sc.Kind = SK_Package_Body or else Sc.Kind = SK_Protected or else Sc.Kind = SK_Task)
                        or else (S.In_Private_Part and then Sc.Kind = SK_Generic))
            then
               return True;
            end if;

            -- RM 12.3(11), 7.3: Inside a generic instance body (or private part),
            -- private views visible where the generic template body was declared
            -- remain visible in the instance.
            if Node_Valid (Sc.Owner_Node)
              and then Get_Node (Sc.Owner_Node).Is_Part_Of_Instance
              and then Node_Valid (Get_Node (Sc.Owner_Node).Sem_Inst_From)
            then
               declare
                  Tmpl : Node_Id := Get_Node (Sc.Owner_Node).Sem_Inst_From;
                  TU   : constant Unit_Id := Get_Node (Tmpl).Unit;
               begin
                  for Step in 1 .. 32 loop
                     exit when not Node_Valid (Tmpl);
                     declare
                        TR : constant Node_Rec := Get_Node (Tmpl);
                     begin
                        if TR.Elem_Kind = A_Declaration
                          and then TR.Decl_Kind = A_Package_Body_Declaration
                          and then Resolve_Owner (S, Tmpl) = Target
                        then
                           return True;
                        end if;
                        exit when not Node_Valid (TR.Parent) or else TR.Parent = Tmpl;
                        Tmpl := TR.Parent;
                     end;
                  end loop;

                  Target_U := Get_Node (Target).Unit;
                  if Unit_Valid (Target_U)
                    and then Unit_Valid (TU)
                    and then TU /= Target_U
                    and then Is_Descendant_Unit (TU, Target_U)
                  then
                     declare
                        TURec : constant Unit_Rec := Get_Unit (TU);
                     begin
                        if TURec.Is_Private_Unit
                          or else TURec.Kind in A_Library_Unit_Body
                          or else TURec.Kind in A_Subunit
                        then
                           return True;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      -- Child unit / subunit rule (RM 7.3, 8.2, 10.1.1(12)):
      -- Private part of an ancestor library package is visible in:
      --   * a private descendant (visible part, private part, or body)
      --   * the body or subunit of any descendant
      --   * the private part of a public descendant
      -- Only applies when Target IS the library unit declaration of Target_U,
      -- NOT to unrelated nested packages declared inside Target_U!
      Target_U := Get_Node (Target).Unit;
      if Unit_Valid (Target_U)
        and then Resolve_Owner (S, Get_Unit (Target_U).Unit_Decl) = Target
        and then Unit_Valid (S.Cur_Unit)
        and then S.Cur_Unit /= Target_U
        and then Is_Descendant_Unit (S.Cur_Unit, Target_U)
      then
         declare
            Cur_URec          : constant Unit_Rec := Get_Unit (S.Cur_Unit);
            Has_Separate_Spec : constant Boolean :=
              Unit_Valid (Cur_URec.Corresp_Decl)
              and then Cur_URec.Corresp_Decl /= S.Cur_Unit;
            Is_Priv_Desc      : Boolean := Cur_URec.Is_Private_Unit;
            Walk_U            : Unit_Id := S.Cur_Unit;
         begin
            -- RM 10.1.1(12): Any descendant of a private child of Target_U is
            -- itself a private descendant of Target_U (even if public itself).
            if not Is_Priv_Desc then
               for Step in 1 .. 64 loop
                  exit when not Unit_Valid (Walk_U) or else Walk_U = Target_U;
                  if Get_Unit (Walk_U).Is_Private_Unit then
                     Is_Priv_Desc := True;
                     exit;
                  end if;
                  declare
                     P : constant Unit_Id := Get_Unit (Walk_U).Parent_Unit;
                  begin
                     exit when P = Walk_U;
                     Walk_U := P;
                  end;
               end loop;
            end if;
            if Is_Priv_Desc
              or else Cur_URec.Kind in A_Subunit
              or else (Cur_URec.Kind in A_Library_Unit_Body and then Has_Separate_Spec)
            then
               return True;
            end if;

            -- Body-only public child subprogram: parent private part is visible ONLY
            -- inside the subprogram body scope (not in its parameter/result profile)
            if Cur_URec.Kind in A_Library_Unit_Body and then not Has_Separate_Spec then
               for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                  if Scope_Vecs.Element (S.Scopes, I).Owner_Node = Cur_URec.Unit_Decl
                    and then Scope_Vecs.Element (S.Scopes, I).Kind = SK_Subprogram
                  then
                     return True;
                  end if;
               end loop;
            end if;

            -- Public child specification: private part of parent visible only in child's private part
            if S.In_Private_Part then
               for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                  if Scope_Vecs.Element (S.Scopes, I).Owner_Node = Cur_URec.Unit_Decl
                    and then (Scope_Vecs.Element (S.Scopes, I).Kind = SK_Package_Priv or else Scope_Vecs.Element (S.Scopes, I).Kind = SK_Generic)
                  then
                     return True;
                  end if;
               end loop;
            end if;
         end;
      end if;

      -- RM 7.3(5), 10.1.1(12), 12.3(11): Inside the private part or body of an
      -- instantiated generic child unit, the private part of the parent instance
      -- (and parent generic template) is visible.
      declare
         Target_Tmpl_U : Unit_Id := Nil_Unit_Id;
      begin
         if Get_Node (Target).Is_Part_Of_Instance
           and then Node_Valid (Get_Node (Target).Sem_Inst_From)
         then
            Target_Tmpl_U := Get_Node (Get_Node (Target).Sem_Inst_From).Unit;
         end if;

         for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
            declare
               Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
            begin
               if (Sc.Kind = SK_Package_Body or else Sc.Kind = SK_Package_Priv or else Sc.Kind = SK_Subprogram)
                 and then Node_Valid (Sc.Owner_Node)
                 and then Get_Node (Sc.Owner_Node).Is_Part_Of_Instance
               then
                  declare
                     Inst_U : constant Unit_Id := Get_Node (Sc.Owner_Node).Unit;
                     Tmpl_N : constant Node_Id := Get_Node (Sc.Owner_Node).Sem_Inst_From;
                     Tmpl_U : Unit_Id := Nil_Unit_Id;
                  begin
                     if Node_Valid (Tmpl_N) then
                        Tmpl_U := Get_Node (Tmpl_N).Unit;
                     end if;
                     if (Unit_Valid (Target_U) and then Unit_Valid (Inst_U)
                         and then Is_Descendant_Unit (Inst_U, Target_U))
                       or else (Unit_Valid (Target_Tmpl_U) and then Unit_Valid (Tmpl_U)
                                and then Is_Descendant_Unit (Tmpl_U, Target_Tmpl_U))
                       or else (Unit_Valid (Target_U) and then Unit_Valid (Tmpl_U)
                                and then Is_Descendant_Unit (Tmpl_U, Target_U))
                     then
                        return True;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end;

      return False;
   end Can_See_Private_Part;

   function Lookup_Current_Scope
     (S    : Sem_Context;
      Name : Name_Id) return Node_Vecs.Vector
   is
      Key : Name_Id;
   begin
      if Scope_Vecs.Is_Empty (S.Scopes) or else Name = Nil_Name_Id then
         return Node_Vecs.Empty_Vector;
      end if;

      Key := Norm_Key_Id (Name);
      if Key = Nil_Name_Id then
         return Node_Vecs.Empty_Vector;
      end if;

      declare
         Sc_Ref : constant Scope_Rec :=
           Scope_Vecs.Element (S.Scopes, Scope_Vecs.Last_Index (S.Scopes));
         Pos    : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc_Ref.Decls, Key);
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
         OPos : constant Owner_Sym_Maps.Cursor := Owner_Sym_Maps.Find (Table, Own);
      begin
         if Owner_Sym_Maps.Has_Element (OPos) then
            declare
               M_Ref : constant Name_Nodes_Maps.Map :=
                 Owner_Sym_Maps.Element (OPos);
               MPos  : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (M_Ref, Key);
            begin
               if Name_Nodes_Maps.Has_Element (MPos) then
                  declare
                     MVec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (MPos);
                  begin
                     for MI in Node_Vecs.First_Index (MVec) .. Node_Vecs.Last_Index (MVec) loop
                        Append_Candidate (Result, Node_Vecs.Element (MVec, MI), Replace_Views => Replace_Views);
                     end loop;
                  end;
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
            if (SR.Elem_Kind = A_Declaration or else SR.Elem_Kind = A_Statement) then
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
               if Node_Valid (SR.Sem_Inst_From)
                 and then (SR.Sem_Inst_From = Real_Owner or else SR.Sem_Inst_From = Owner
                           or else (Node_Valid (Get_Node (SR.Sem_Inst_From).Sem_Decl)
                                    and then (Get_Node (SR.Sem_Inst_From).Sem_Decl = Real_Owner
                                              or else Get_Node (SR.Sem_Inst_From).Sem_Decl = Owner)))
               then
                  return True;
               end if;
               if Node_Valid (SR.Sem_Decl)
                 and then Node_Valid (Get_Node (SR.Sem_Decl).Sem_Inst_From)
                 and then (Get_Node (SR.Sem_Decl).Sem_Inst_From = Real_Owner
                           or else Get_Node (SR.Sem_Decl).Sem_Inst_From = Owner)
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
      for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
         declare
            Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
         begin
            -- RM 10.1.1(12): Library units are declared in the declarative region of Standard,
            -- so `Standard.Lib_Unit` resolves to withed/current library units in SK_Unit_Env.
            -- Never match SK_Unit_Env via Same_Enclosing_Region (its Owner_Node is the unit's
            -- root decl, which must not shadow nested declarations with the same name).
            if (Same_Enclosing_Region (Sc.Owner_Node) and then Sc.Kind /= SK_Unit_Env)
              or else (Real_Owner = S.Std.Std_Pkg and then Sc.Kind = SK_Unit_Env)
            then
               if Eff_Priv or else (Sc.Kind /= SK_Package_Priv and then Sc.Kind /= SK_Package_Body) then
                  declare
                     Pos : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc.Decls, Key);
                  begin
                     if Name_Nodes_Maps.Has_Element (Pos) then
                        declare
                           PVec : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
                        begin
                           for PI in Node_Vecs.First_Index (PVec) .. Node_Vecs.Last_Index (PVec) loop
                              Append_Candidate (Result, Node_Vecs.Element (PVec, PI), Replace_Views => Eff_Priv);
                           end loop;
                        end;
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
           and then (ORec.Decl_Kind = A_Package_Declaration or else ORec.Decl_Kind = A_Package_Renaming_Declaration or else ORec.Decl_Kind = A_Generic_Package_Declaration or else ORec.Decl_Kind = A_Package_Instantiation or else ORec.Decl_Kind = A_Formal_Package_Declaration or else ORec.Decl_Kind = A_Formal_Package_Declaration_With_Box or else ORec.Decl_Kind = A_Package_Body_Declaration or else ORec.Decl_Kind = A_Task_Type_Declaration or else ORec.Decl_Kind = A_Single_Task_Declaration or else ORec.Decl_Kind = A_Protected_Type_Declaration or else ORec.Decl_Kind = A_Single_Protected_Declaration);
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
         if Node_Vecs.Is_Empty (Result)
           and then ORec.Elem_Kind = A_Declaration
           and then (ORec.Decl_Kind = A_Subtype_Declaration or else ORec.Decl_Kind in A_Type_Declaration)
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
               if Node_Vecs.Is_Empty (Result)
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
      Has_Direct             : Boolean := False;
      Has_Enclosing_Non_Over : Boolean := False;
      Direct_Count           : Natural := 0;

      -- RM 8.6(17): Within a generic subprogram body (or its instantiation), its
      -- own name denotes the current instance (an overloadable subprogram).
      function Is_Overloadable_In_Ctx (Def : Node_Id) return Boolean is
         Decl : Node_Id;
      begin
         if Is_Overloadable (Def) then
            return True;
         end if;
         Decl := Decl_Of_Def_Name (Def);
         if Node_Valid (Decl)
           and then (Get_Node (Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Decl).Decl_Kind = A_Generic_Function_Declaration)
         then
            for SC_Idx in Subp_Ctx_Vecs.First_Index (S.Subp_Stack) .. Subp_Ctx_Vecs.Last_Index (S.Subp_Stack) loop
               declare
                  SC : constant Subp_Ctx := Subp_Ctx_Vecs.Element (S.Subp_Stack, SC_Idx);
               begin
               if Node_Valid (SC.Subp_Node) then
                  if SC.Subp_Node = Decl then
                     return True;
                  end if;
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
               end;
            end loop;
         end if;
         return False;
      end Is_Overloadable_In_Ctx;

      -- True if Cand is already in Result, or is hidden by a directly visible
      -- homograph from Pass 1 (RM 8.3(12), RM 8.4(10)).
      -- Note: two homographs from different use-clauses do NOT hide each other;
      -- both must be returned so overload resolution detects the ambiguity!
      function Hidden_By_Direct
        (Cand      : Node_Id;
         Limit_Cnt : Natural) return Boolean
      is
      begin
         for I in Node_Vecs.First_Index (Result) .. Node_Vecs.Last_Index (Result) loop
            declare
               Existing : constant Node_Id := Node_Vecs.Element (Result, I);
            begin
               if Existing = Cand then
                  return True;
               end if;
               if I <= Limit_Cnt then
                  if not Is_Overloadable_In_Ctx (Existing) then
                     return True;
                  end if;
                  if Is_Overloadable_In_Ctx (Cand) then
                     if Are_Homographs (S, Existing, Cand) then
                        return True;
                     end if;
                     -- RM 8.6(17): Within an instantiated generic subprogram body, the
                     -- current-instance entry hides the enclosing generic template decl
                     -- while leaving outer non-homographs visible (c83030a, c83030c).
                     declare
                        Ex_Decl : constant Node_Id := Decl_Of_Def_Name (Existing);
                        C_Decl  : constant Node_Id := Decl_Of_Def_Name (Cand);
                     begin
                        if Node_Valid (Ex_Decl) and then Node_Valid (C_Decl)
                          and then (Get_Node (C_Decl).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (C_Decl).Decl_Kind = A_Generic_Function_Declaration)
                          and then (Get_Node (Ex_Decl).Sem_Inst_From = C_Decl
                                    or else (Node_Valid (Get_Node (Ex_Decl).Sem_Decl)
                                             and then Get_Node (Get_Node (Ex_Decl).Sem_Decl).Sem_Inst_From = C_Decl))
                        then
                           return True;
                        end if;
                     end;
                  end if;
               end if;
            end;
         end loop;
         return False;
      end Hidden_By_Direct;

   begin
      if Scope_Vecs.Is_Empty (S.Scopes) or else Name = Nil_Name_Id then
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
      for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
         declare
            Sc_Ref : constant Scope_Rec :=
              Scope_Vecs.Element (S.Scopes, I);
            Pos    : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc_Ref.Decls, Key);
         begin
            if Name_Nodes_Maps.Has_Element (Pos) then
               declare
                  Found : constant Node_Vecs.Vector := Name_Nodes_Maps.Element (Pos);
               begin
                  if not Node_Vecs.Is_Empty (Found) then
                     declare
                        First_Over : constant Boolean := Is_Overloadable_In_Ctx (Node_Vecs.First_Element (Found));
                     begin
                        if not First_Over then
                           if not Has_Direct then
                              -- Innermost directly visible non-overloadable declaration
                              -- hides ALL outer and use-visible declarations (RM 8.3, 8.4(10)).
                              Node_Vecs.Append (Result, Node_Vecs.First_Element (Found));
                              return Result;
                           else
                              -- Inner overloadable hides outer non-overloadable (RM 8.3(12)),
                              -- and enclosing non-overloadable homograph suppresses use-visible
                              -- declarations (RM 8.4(10)).
                              Has_Enclosing_Non_Over := True;
                              exit;
                           end if;
                        else
                           Has_Direct := True;
                           declare
                              Prev_Len : constant Natural := Natural (Node_Vecs.Length (Result));
                           begin
                              for Cand_Idx in Node_Vecs.First_Index (Found) .. Node_Vecs.Last_Index (Found) loop
                                 declare
                                    Cand : constant Node_Id := Node_Vecs.Element (Found, Cand_Idx);
                                 begin
                                 if Is_Overloadable_In_Ctx (Cand)
                                   and then not Hidden_By_Direct (Cand, Prev_Len)
                                 then
                                    declare
                                       C_Decl  : constant Node_Id := Decl_Of_Def_Name (Cand);
                                       C_Impl  : constant Boolean :=
                                         Node_Valid (C_Decl)
                                         and then (Get_Node (C_Decl).Is_Predefined
                                                   or else Is_Implicit_Decl (C_Decl));
                                       Handled : Boolean := False;
                                    begin
                                       for K in Node_Vecs.First_Index (Result) + Prev_Len .. Node_Vecs.Last_Index (Result) loop
                                          declare
                                             Ex      : constant Node_Id := Node_Vecs.Element (Result, K);
                                             Ex_Decl : constant Node_Id := Decl_Of_Def_Name (Ex);
                                             Ex_Impl : constant Boolean :=
                                               Node_Valid (Ex_Decl)
                                               and then (Get_Node (Ex_Decl).Is_Predefined
                                                         or else Is_Implicit_Decl (Ex_Decl));
                                          begin
                                             if Ex = Cand then
                                                Handled := True;
                                                exit;
                                             elsif Are_Homographs (S, Ex, Cand) then
                                                -- RM 8.3(12): Within the same declarative region, an explicit
                                                -- homograph hides an implicit/predefined/inherited one, and a
                                                -- derived subprogram hides an inherited enumeration literal.
                                                if Ex_Impl and then not C_Impl then
                                                   Node_Vecs.Replace_Element (Result, K, Cand);
                                                   Handled := True;
                                                   exit;
                                                elsif not Ex_Impl and then C_Impl then
                                                   Handled := True;
                                                   exit;
                                                elsif Ex_Impl and then C_Impl then
                                                   if Is_Enum_Lit_Decl (Ex_Decl)
                                                     and then Is_Function_Like (C_Decl)
                                                   then
                                                      Node_Vecs.Replace_Element (Result, K, Cand);
                                                   elsif Get_Node (Ex_Decl).Is_Predefined
                                                     and then not Get_Node (C_Decl).Is_Predefined
                                                   then
                                                      Node_Vecs.Replace_Element (Result, K, Cand);
                                                   end if;
                                                   Handled := True;
                                                   exit;
                                                end if;
                                             end if;
                                          end;
                                       end loop;
                                       if not Handled then
                                          Node_Vecs.Append (Result, Cand);
                                       end if;
                                    end;
                                 end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      Direct_Count := Natural (Node_Vecs.Length (Result));

      -- ======================================================================
      -- Pass 2: Use-package clauses (RM 8.4(8-11))
      -- ======================================================================
      if not Has_Enclosing_Non_Over then
         declare
            Use_Cands    : Node_Vecs.Vector;
            Has_Non_Over : Boolean := False;
         begin
            for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
               declare
                  UPkgs : constant Node_Vecs.Vector := Scope_Vecs.Element (S.Scopes, I).Used_Pkgs;
               begin
                  for P_Idx in Node_Vecs.First_Index (UPkgs) .. Node_Vecs.Last_Index (UPkgs) loop
                     declare
                        Pkg     : constant Node_Id := Node_Vecs.Element (UPkgs, P_Idx);
                        Matches : constant Node_Vecs.Vector :=
                          Lookup_Selected (S, Pkg, Key, Include_Priv => False);
                     begin
                        for M_Idx in Node_Vecs.First_Index (Matches) .. Node_Vecs.Last_Index (Matches) loop
                           declare
                              Cand : constant Node_Id := Node_Vecs.Element (Matches, M_Idx);
                           begin
                              if not Node_Vecs.Contains (Use_Cands, Cand) then
                                 Node_Vecs.Append (Use_Cands, Cand);
                                 if not Is_Overloadable_In_Ctx (Cand) then
                                    Has_Non_Over := True;
                                 end if;
                              end if;
                           end;
                        end loop;
                     end;
                  end loop;
               end;
            end loop;

            if not Node_Vecs.Is_Empty (Use_Cands) then
               if Has_Non_Over then
                  -- RM 8.4(10-11):
                  -- If any directly visible declaration exists, or if 2+ distinct potentially
                  -- use-visible declarations exist with at least one non-overloadable,
                  -- none of them is made use-visible.
                  if not Has_Direct and then Natural (Node_Vecs.Length (Use_Cands)) = 1 then
                     Node_Vecs.Append (Result, Node_Vecs.First_Element (Use_Cands));
                  end if;
               else
                  -- All potentially use-visible declarations are overloadable:
                  -- include each one not hidden by a directly visible homograph (RM 8.4(10)).
                  for U_Idx in Node_Vecs.First_Index (Use_Cands) .. Node_Vecs.Last_Index (Use_Cands) loop
                     declare
                        Cand : constant Node_Id := Node_Vecs.Element (Use_Cands, U_Idx);
                     begin
                        if not Hidden_By_Direct (Cand, Direct_Count) then
                           Node_Vecs.Append (Result, Cand);
                        end if;
                     end;
                  end loop;
               end if;
            end if;
         end;
      end if;

      -- ======================================================================
      -- Pass 3: Use-type clauses for primitive operators (RM 8.4(8-9))
      -- ======================================================================
      if Is_Op_Name then
         for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
            declare
               UTypes : constant Node_Vecs.Vector := Scope_Vecs.Element (S.Scopes, I).Used_Types;
            begin
               for UT_Idx in Node_Vecs.First_Index (UTypes) .. Node_Vecs.Last_Index (UTypes) loop
                  declare
                     Base_T : constant Node_Id := Node_Vecs.Element (UTypes, UT_Idx);
                  begin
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
                              for Op_Idx in Node_Vecs.First_Index (Ops) .. Node_Vecs.Last_Index (Ops) loop
                                 declare
                                    Op_Def : constant Node_Id := Node_Vecs.Element (Ops, Op_Idx);
                                 begin
                                    if Is_Primitive_Op_Of (Decl_Of_Def_Name (Op_Def), Base_T)
                                      and then not Hidden_By_Direct (Op_Def, Direct_Count)
                                    then
                                       Node_Vecs.Append (Result, Op_Def);
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
                  end;
               end loop;
            end;
         end loop;
      end if;

      return Result;
   end Lookup_Direct;

   function Resolve_Name_Candidates
     (S                     : Sem_Context;
      Name_Node             : Node_Id;
      Allow_String_Op       : Boolean;
      Allow_Enclosing_Scope : Boolean := True) return Node_Vecs.Vector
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

      if (Rec.Expr_Kind = An_Identifier or else Rec.Expr_Kind = An_Operator_Symbol or else Rec.Expr_Kind = A_Character_Literal or else Rec.Expr_Kind = An_Enumeration_Literal)
        or else (Allow_String_Op and then Rec.Expr_Kind = A_String_Literal)
      then
         return Lookup_Direct (S, Rec.Name);
      elsif Rec.Expr_Kind = A_Selected_Component
        and then Node_Valid (Rec.C1)
        and then Node_Valid (Rec.C2)
      then
         declare
            Pref_Cands : constant Node_Vecs.Vector :=
              Resolve_Name_Candidates
                (S, Rec.C1,
                 Allow_String_Op       => Allow_String_Op,
                 Allow_Enclosing_Scope => Allow_Enclosing_Scope);
            Owner   : Node_Id := Nil_Node_Id;
            Raw_Pkg : Node_Id := Nil_Node_Id;
         begin
            for PC_Idx in Node_Vecs.First_Index (Pref_Cands) .. Node_Vecs.Last_Index (Pref_Cands) loop
               declare
                  PC : constant Node_Id := Node_Vecs.Element (Pref_Cands, PC_Idx);
                  PD : constant Node_Id := Decl_Of_Def_Name (PC);
               begin
                  if Node_Valid (PD) then
                     declare
                        PR : constant Node_Rec := Get_Node (PD);
                     begin
                        if (PR.Decl_Kind = A_Package_Declaration or else PR.Decl_Kind = A_Package_Body_Declaration or else PR.Decl_Kind = A_Generic_Package_Declaration)
                        then
                           Owner   := PD;
                           Raw_Pkg := PD;
                           exit;
                        elsif (PR.Decl_Kind = A_Package_Renaming_Declaration or else PR.Decl_Kind = A_Package_Instantiation or else PR.Decl_Kind = A_Formal_Package_Declaration or else PR.Decl_Kind = A_Formal_Package_Declaration_With_Box)
                        then
                           Raw_Pkg := PD;
                           Owner   := Resolve_Owner (S, PD);
                           exit;
                        elsif (PR.Decl_Kind = A_Task_Type_Declaration or else PR.Decl_Kind = A_Single_Task_Declaration or else PR.Decl_Kind = A_Protected_Type_Declaration or else PR.Decl_Kind = A_Single_Protected_Declaration)
                        then
                           Owner := PD;
                           exit;
                        elsif Node_Valid (PR.Sem_Type) then
                           Owner := A95_Sem.Types.Full_Type_Decl (PR.Sem_Type);
                           if A95_Sem.Types.Is_Access (Owner) then
                              Owner :=
                                A95_Sem.Types.Full_Type_Decl
                                  (A95_Sem.Types.Designated_Type (Owner));
                           end if;
                           exit;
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
                  if Node_Vecs.Is_Empty (Found) and then Node_Valid (Raw_Pkg) then
                     declare
                        Unw : Node_Id := Raw_Pkg;
                     begin
                        for Step in 1 .. 64 loop
                           exit when not Node_Valid (Unw);
                           declare
                              UR  : constant Node_Rec := Get_Node (Unw);
                              Nxt : Node_Id := Nil_Node_Id;
                           begin
                              if UR.Decl_Kind = A_Package_Renaming_Declaration then
                                 if Node_Valid (UR.C2)
                                   and then Node_Valid (Get_Node (UR.C2).Sem_Decl)
                                 then
                                    Nxt := Get_Node (UR.C2).Sem_Decl;
                                 elsif Node_Valid (UR.Sem_Decl) then
                                    Nxt := UR.Sem_Decl;
                                 end if;
                                 exit when not Node_Valid (Nxt) or else Nxt = Unw;
                                 Unw := Nxt;
                              elsif UR.Decl_Kind = A_Package_Declaration
                                and then UR.Is_Part_Of_Instance
                                and then Node_Valid (UR.Parent)
                                and then Get_Node (UR.Parent).Decl_Kind = A_Package_Instantiation
                              then
                                 Unw := UR.Parent;
                                 exit;
                              else
                                 exit;
                              end if;
                           end;
                        end loop;

                        if Node_Valid (Unw)
                          and then Get_Node (Unw).Decl_Kind = A_Package_Instantiation
                          and then Node_Valid (Get_Node (Unw).C1)
                        then
                           declare
                              Gen_Tmpl : Node_Id := Get_Node (Get_Node (Unw).C1).Sem_Decl;
                           begin
                              for Step in 1 .. 64 loop
                                 exit when not Node_Valid (Gen_Tmpl);
                                 if (Get_Node (Gen_Tmpl).Decl_Kind = A_Generic_Package_Renaming_Declaration or else Get_Node (Gen_Tmpl).Decl_Kind = A_Generic_Procedure_Renaming_Declaration or else Get_Node (Gen_Tmpl).Decl_Kind = A_Generic_Function_Renaming_Declaration)
                                   and then Node_Valid (Get_Node (Gen_Tmpl).Sem_Decl)
                                   and then Get_Node (Gen_Tmpl).Sem_Decl /= Gen_Tmpl
                                 then
                                    Gen_Tmpl := Get_Node (Gen_Tmpl).Sem_Decl;
                                 else
                                    exit;
                                 end if;
                              end loop;
                              if Node_Valid (Gen_Tmpl) then
                                 Found := Lookup_Selected
                                   (S, Gen_Tmpl, Sel_Nm,
                                    Include_Priv => Can_See_Private_Part (S, Gen_Tmpl));
                              end if;
                           end;
                        end if;
                     end;
                  end if;
                  if not Node_Vecs.Is_Empty (Found) or else not Allow_Enclosing_Scope then
                     return Found;
                  end if;
               end;
            end if;

            -- RM 4.1.3(13): Expanded name whose prefix denotes an enclosing construct
            -- (block statement, subprogram body, task body, loop, accept statement).
            if Allow_Enclosing_Scope then
               declare
                  Sel_Key : constant Name_Id := Intern_Lower (Name_Text (Get_Node (Rec.C2).Name));
                  Pfx_Low : Name_Id := Nil_Name_Id;
               begin
                  if Get_Node (Rec.C1).Expr_Kind = An_Identifier then
                     Pfx_Low := Intern_Lower (Name_Text (Get_Node (Rec.C1).Name));
                  end if;
                  if Sel_Key /= Nil_Name_Id then
                     for PC_Idx in Node_Vecs.First_Index (Pref_Cands) .. Node_Vecs.Last_Index (Pref_Cands) loop
                        declare
                           PC    : constant Node_Id := Node_Vecs.Element (Pref_Cands, PC_Idx);
                           P_Own : constant Node_Id := Get_Node (PC).Parent;
                        begin
                           for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                              declare
                                 Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
                              begin
                                 if Node_Valid (Sc.Owner_Node)
                                   and then (Sc.Owner_Node = P_Own
                                             or else Get_Node (Sc.Owner_Node).Sem_Decl = P_Own)
                                 then
                                    declare
                                       Pos : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc.Decls, Sel_Key);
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
                     if not Node_Valid (Owner) and then Pfx_Low /= Nil_Name_Id then
                        for I in reverse Scope_Vecs.First_Index (S.Scopes) .. Scope_Vecs.Last_Index (S.Scopes) loop
                           declare
                              Sc : constant Scope_Rec := Scope_Vecs.Element (S.Scopes, I);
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
                                          Pos : constant Name_Nodes_Maps.Cursor := Name_Nodes_Maps.Find (Sc.Decls, Sel_Key);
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
            end if;
         end;
      end if;

      return Empty;
   end Resolve_Name_Candidates;

   function Resolve_Name_Candidates
     (S         : Sem_Context;
      Name_Node : Node_Id) return Node_Vecs.Vector
   is
   begin
      return Resolve_Name_Candidates
        (S, Name_Node, Allow_String_Op => False, Allow_Enclosing_Scope => True);
   end Resolve_Name_Candidates;

end A95_Sem.Scopes;
