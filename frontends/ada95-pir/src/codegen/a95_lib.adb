-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Program Library Index (UNITS.IDX), unit source caching, and
-- LRM Chapter 10 Binder (dependency checking, cycle detection,
-- topological elaboration order, and binder_main.pir emission).

with Ada.Command_Line;
with Ada.Containers.Hashed_Maps;
with Ada.Containers.Hashed_Sets;
with Ada.Containers.Vectors;
with Ada.Directories;
with Ada.Strings;
with Ada.Strings.Fixed;
with Ada.Strings.Maps.Constants;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Strings.Unbounded.Hash;
with Ada.Text_IO;
with GNAT.OS_Lib;
with Asis; use Asis;
with Asis.Store; use Asis.Store;
with A95_Parser;
with Pir_Emit;

package body A95_Lib is

   -- Shared compilation-batch generation counter so all units compiled in a
   -- single ada95c invocation receive the same generation unless a unit is
   -- recompiled/replaced (RM 10.1.4(5)).
   Batch_Seq : Natural := 0;

   -- =========================================================================
   -- String & Formatting Helpers
   -- =========================================================================

   function To_Low (S : String) return String is
     (Ada.Strings.Fixed.Translate (S, Ada.Strings.Maps.Constants.Lower_Case_Map));

   function Has_Prefix (S, Prefix : String) return Boolean is
     (S'Length >= Prefix'Length
      and then S (S'First .. S'First + Prefix'Length - 1) = Prefix);

   function Sanitize_Unit_Name (S : String) return String is
      Res : String := To_Low (S);
   begin
      for I in Res'Range loop
         if not (Res (I) in 'a' .. 'z' | '0' .. '9' | '_') then
            Res (I) := '_';
         end if;
      end loop;
      return Res;
   end Sanitize_Unit_Name;

   function Is_Predefined_Unit (Name_Low : String) return Boolean is
      L : constant String := To_Low (Name_Low);
   begin
      if L = "standard"
        or else L = "ada"
        or else L = "system"
        or else L = "interfaces"
        or else Has_Prefix (L, "ada.")
        or else Has_Prefix (L, "system.")
        or else Has_Prefix (L, "interfaces.")
      then
         return True;
      end if;
      -- Ada 83 compatibility library unit renamings (RM J.1)
      return L = "text_io"
        or else L = "wide_text_io"
        or else L = "io_exceptions"
        or else L = "calendar"
        or else L = "sequential_io"
        or else L = "direct_io"
        or else L = "unchecked_conversion"
        or else L = "unchecked_deallocation"
        or else L = "machine_code"
        or else L = "integer_text_io"
        or else L = "float_text_io";
   end Is_Predefined_Unit;

   -- =========================================================================
   -- UNITS.IDX Record Format (fields 12..15 optional for backwards compatibility):
   --   UNIT|full_name|kind|is_body|source_file|obj_path|supporters_csv|
   --       has_elab_body|elab_csv|elab_all_csv|is_body_req|
   --       req_subunits_csv|gen_seq|inst_units_csv|can_be_main
   -- =========================================================================

   package Str_Vecs is new Ada.Containers.Vectors (Positive, Unbounded_String);

   package Str_Sets is new Ada.Containers.Hashed_Sets
     (Element_Type        => Unbounded_String,
      Hash                => Ada.Strings.Unbounded.Hash,
      Equivalent_Elements => "=");

   type Idx_Record is record
      Full_Name       : Unbounded_String;
      Kind_Str        : Unbounded_String;
      Is_Body         : Boolean := False;
      Source_File     : Unbounded_String;
      Obj_Path        : Unbounded_String;
      Supporters      : Str_Vecs.Vector;
      Has_Elab_Body   : Boolean := False;
      Is_Body_Req     : Boolean := False;
      Elab_Units      : Str_Vecs.Vector;
      Elab_All_Units  : Str_Vecs.Vector;
      Req_Subunits    : Str_Vecs.Vector;
      Gen_Seq         : Natural := 0;
      Recomp_Seq      : Natural := 0;
      Inst_Units      : Str_Vecs.Vector;
      Can_Be_Main     : Boolean := False;
      Has_Can_Be_Main : Boolean := False;
   end record;

   package Idx_Vecs is new Ada.Containers.Vectors (Positive, Idx_Record);

   function Spec_Body_Kinds_Match (Spec_K, Body_K : String) return Boolean is
     ((Spec_K = "a_package" and then Body_K = "a_package_body")
      or else (Spec_K = "a_procedure" and then Body_K = "a_procedure_body")
      or else (Spec_K = "a_function" and then Body_K = "a_function_body")
      or else (Spec_K = "a_generic_package" and then Body_K = "a_generic_package_body")
      or else (Spec_K = "a_generic_procedure" and then Body_K = "a_generic_procedure_body")
      or else (Spec_K = "a_generic_function" and then Body_K = "a_generic_function_body"));

   function Is_Subunit_Kind (K : String) return Boolean is
     (Ada.Strings.Fixed.Index (K, "subunit") > 0);

   function Has_Import_Pragma (Slice : List_Slice) return Boolean is
   begin
      for I in 1 .. List_Length (Slice) loop
         declare
            P : constant Node_Id := List_Item (Slice, I);
         begin
            if Node_Valid (P) and then Get_Node (P).Elem_Kind = A_Pragma then
               declare
                  PR : constant Node_Rec := Get_Node (P);
               begin
                  if PR.Pragma_Kind = An_Import_Pragma
                    or else To_Low (Name_Text (PR.Name)) = "interface"
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end loop;
      return False;
   end Has_Import_Pragma;

   function Join_CSV (V : Str_Vecs.Vector) return String is
      Buf : Unbounded_String;
   begin
      for I in 1 .. Natural (V.Length) loop
         if I > 1 then
            Append (Buf, ",");
         end if;
         Append (Buf, V.Element (I));
      end loop;
      return To_String (Buf);
   end Join_CSV;

   procedure Split_CSV (S : String; Out_Vec : out Str_Vecs.Vector) is
      Pos : Positive := S'First;
   begin
      Out_Vec.Clear;
      if S'Length = 0 then
         return;
      end if;
      while Pos <= S'Last loop
         declare
            Com : constant Natural := Ada.Strings.Fixed.Index (S, ",", From => Pos);
            End_P : constant Natural := (if Com > 0 then Com - 1 else S'Last);
            Item  : constant String := Ada.Strings.Fixed.Trim (S (Pos .. End_P), Ada.Strings.Both);
         begin
            if Item'Length > 0 then
               Out_Vec.Append (To_Unbounded_String (To_Low (Item)));
            end if;
            exit when Com = 0;
            Pos := Com + 1;
         end;
      end loop;
   end Split_CSV;

   procedure Split_Pipe (Line : String; Fields : out Str_Vecs.Vector) is
      Pos : Positive := Line'First;
   begin
      Fields.Clear;
      loop
         declare
            Bar   : constant Natural :=
              (if Pos <= Line'Last then Ada.Strings.Fixed.Index (Line, "|", From => Pos) else 0);
            End_P : constant Natural := (if Bar > 0 then Bar - 1 else Line'Last);
         begin
            if Pos <= Line'Last then
               Fields.Append (To_Unbounded_String (Line (Pos .. End_P)));
            else
               Fields.Append (Null_Unbounded_String);
            end if;
            exit when Bar = 0;
            Pos := Bar + 1;
         end;
      end loop;
   end Split_Pipe;

   function Idx_File_Path (Lib_Dir : String) return String is
     ((if Lib_Dir'Length > 0 then Lib_Dir else ".") & "/UNITS.IDX");

   procedure Load_Index (Lib_Dir : String; Recs : out Idx_Vecs.Vector) is
      Path : constant String := Idx_File_Path (Lib_Dir);
      F    : Ada.Text_IO.File_Type;
   begin
      Recs.Clear;
      if not Ada.Directories.Exists (Path) then
         return;
      end if;
      Ada.Text_IO.Open (F, Ada.Text_IO.In_File, Path);
      while not Ada.Text_IO.End_Of_File (F) loop
         declare
            Line   : constant String := Ada.Text_IO.Get_Line (F);
            Fields : Str_Vecs.Vector;
         begin
            if Has_Prefix (Line, "UNIT|") then
               Split_Pipe (Line, Fields);
               if Natural (Fields.Length) >= 8 then
                  declare
                     R : Idx_Record;
                  begin
                     R.Full_Name     := To_Unbounded_String (To_Low (To_String (Fields.Element (2))));
                     R.Kind_Str      := To_Unbounded_String (To_Low (To_String (Fields.Element (3))));
                     R.Is_Body       := To_String (Fields.Element (4)) = "1";
                     R.Source_File   := Fields.Element (5);
                     R.Obj_Path      := Fields.Element (6);
                     Split_CSV (To_String (Fields.Element (7)), R.Supporters);
                     R.Has_Elab_Body := To_String (Fields.Element (8)) = "1";
                     if Natural (Fields.Length) >= 9 then
                        Split_CSV (To_String (Fields.Element (9)), R.Elab_Units);
                     end if;
                     if Natural (Fields.Length) >= 10 then
                        Split_CSV (To_String (Fields.Element (10)), R.Elab_All_Units);
                     end if;
                     if Natural (Fields.Length) >= 11 then
                        R.Is_Body_Req := To_String (Fields.Element (11)) = "1";
                     end if;
                     if Natural (Fields.Length) >= 12 then
                        Split_CSV (To_String (Fields.Element (12)), R.Req_Subunits);
                     end if;
                     if Natural (Fields.Length) >= 13
                       and then Length (Fields.Element (13)) > 0
                     then
                        begin
                           R.Gen_Seq := Natural'Value (To_String (Fields.Element (13)));
                        exception
                           when Constraint_Error =>
                              R.Gen_Seq := 0;
                        end;
                     end if;
                     if Natural (Fields.Length) >= 14 then
                        Split_CSV (To_String (Fields.Element (14)), R.Inst_Units);
                     end if;
                     if Natural (Fields.Length) >= 15
                       and then Length (Fields.Element (15)) > 0
                     then
                        R.Can_Be_Main     := To_String (Fields.Element (15)) = "1";
                        R.Has_Can_Be_Main := True;
                     end if;
                     if Natural (Fields.Length) >= 16
                       and then Length (Fields.Element (16)) > 0
                     then
                        begin
                           R.Recomp_Seq := Natural'Value (To_String (Fields.Element (16)));
                        exception
                           when Constraint_Error =>
                              R.Recomp_Seq := 0;
                        end;
                     end if;
                     Recs.Append (R);
                  end;
               end if;
            end if;
         end;
      end loop;
      Ada.Text_IO.Close (F);
   exception
      when others =>
         if Ada.Text_IO.Is_Open (F) then
            Ada.Text_IO.Close (F);
         end if;
         raise;
   end Load_Index;

   procedure Save_Index (Lib_Dir : String; Recs : Idx_Vecs.Vector) is
      Path : constant String := Idx_File_Path (Lib_Dir);
      F    : Ada.Text_IO.File_Type;
   begin
      if Lib_Dir'Length > 0 and then not Ada.Directories.Exists (Lib_Dir) then
         Ada.Directories.Create_Path (Lib_Dir);
      end if;
      Ada.Text_IO.Create (F, Ada.Text_IO.Out_File, Path);
      for R of Recs loop
         Ada.Text_IO.Put_Line
           (F,
            "UNIT|" & To_String (R.Full_Name)
            & "|" & To_String (R.Kind_Str)
            & "|" & (if R.Is_Body then "1" else "0")
            & "|" & To_String (R.Source_File)
            & "|" & To_String (R.Obj_Path)
            & "|" & Join_CSV (R.Supporters)
            & "|" & (if R.Has_Elab_Body then "1" else "0")
            & "|" & Join_CSV (R.Elab_Units)
            & "|" & Join_CSV (R.Elab_All_Units)
            & "|" & (if R.Is_Body_Req then "1" else "0")
            & "|" & Join_CSV (R.Req_Subunits)
            & "|" & Pir_Emit.Img (R.Gen_Seq)
            & "|" & Join_CSV (R.Inst_Units)
            & "|" & (if R.Can_Be_Main then "1" else "0")
            & "|" & Pir_Emit.Img (R.Recomp_Seq));
      end loop;
      Ada.Text_IO.Close (F);
   exception
      when others =>
         if Ada.Text_IO.Is_Open (F) then
            Ada.Text_IO.Close (F);
         end if;
         raise;
   end Save_Index;

   -- =========================================================================
   -- Record_Unit & Find_Recorded_Source
   -- =========================================================================

   procedure Record_Unit
     (U        : Unit_Id;
      Obj_Path : String;
      Lib_Dir  : String)
   is
      URec      : Unit_Rec;
      Recs      : Idx_Vecs.Vector;
      New_Rec   : Idx_Record;
      Seen_Sup  : Str_Sets.Set;
      Seen_Sub  : Str_Sets.Set;
      Seen_Inst : Str_Sets.Set;
      Self_Low  : Unbounded_String;
      Replaced  : Boolean := False;

      procedure Add_Sup (Name : String) is
         L   : constant String := To_Low (Ada.Strings.Fixed.Trim (Name, Ada.Strings.Both));
         U_L : Unbounded_String;
      begin
         if L'Length = 0 or else L = To_String (Self_Low) then
            return;
         end if;
         U_L := To_Unbounded_String (L);
         if not Seen_Sup.Contains (U_L) then
            Seen_Sup.Include (U_L);
            New_Rec.Supporters.Append (U_L);
         end if;
      end Add_Sup;

      procedure Add_Req_Subunit (Name : String) is
         L   : constant String := To_Low (Ada.Strings.Fixed.Trim (Name, Ada.Strings.Both));
         U_L : Unbounded_String;
      begin
         if L'Length = 0 then
            return;
         end if;
         U_L := To_Unbounded_String (L);
         if not Seen_Sub.Contains (U_L) then
            Seen_Sub.Include (U_L);
            New_Rec.Req_Subunits.Append (U_L);
         end if;
      end Add_Req_Subunit;

      procedure Add_Inst_Unit (Name : String) is
         L     : constant String := To_Low (Ada.Strings.Fixed.Trim (Name, Ada.Strings.Both));
         SelfS : constant String := To_String (Self_Low);
         U_L   : Unbounded_String;
      begin
         if L'Length = 0 or else Is_Predefined_Unit (L) then
            return;
         end if;
         -- Do not record self-unit (or ancestor of a subunit) to avoid self-obsolescence
         if L = SelfS
           or else (URec.Kind in A_Subunit and then Has_Prefix (SelfS, L & "."))
         then
            return;
         end if;
         U_L := To_Unbounded_String (L);
         if not Seen_Inst.Contains (U_L) then
            Seen_Inst.Include (U_L);
            New_Rec.Inst_Units.Append (U_L);
         end if;
      end Add_Inst_Unit;

      procedure Scan_Decls_For_Stubs
        (Slice  : List_Slice;
         Prefix : String;
         Depth  : Natural := 0)
      is
      begin
         if Depth > 64 then
            return;
         end if;
         for I in 1 .. List_Length (Slice) loop
            declare
               Item : constant Node_Id := List_Item (Slice, I);
            begin
               if Node_Valid (Item) then
                  declare
                     NR : constant Node_Rec := Get_Node (Item);
                  begin
                     if not NR.Is_Part_Of_Instance
                       and then not NR.Is_Part_Of_Implicit
                       and then NR.Elem_Kind = A_Declaration
                     then
                        case NR.Decl_Kind is
                           when A_Body_Stub =>
                              declare
                                 SN : constant String :=
                                   To_Low (A95_Parser.Dotted_Name_Of (Item));
                              begin
                                 if SN'Length > 0 then
                                    Add_Req_Subunit (Prefix & "." & SN);
                                 end if;
                              end;

                           when A_Procedure_Body_Declaration
                              | A_Function_Body_Declaration
                              | An_Entry_Body_Declaration
                           =>
                              declare
                                 SN : constant String :=
                                   To_Low (A95_Parser.Dotted_Name_Of (Item));
                              begin
                                 if SN'Length > 0 then
                                    Scan_Decls_For_Stubs (NR.L3, Prefix & "." & SN, Depth + 1);
                                 end if;
                              end;

                           when A_Package_Body_Declaration
                              | A_Task_Body_Declaration
                              | A_Protected_Body_Declaration
                           =>
                              declare
                                 SN : constant String :=
                                   To_Low (A95_Parser.Dotted_Name_Of (Item));
                              begin
                                 if SN'Length > 0 then
                                    Scan_Decls_For_Stubs (NR.L2, Prefix & "." & SN, Depth + 1);
                                 end if;
                              end;

                           when others =>
                              null;
                        end case;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Scan_Decls_For_Stubs;
   begin
      if not Unit_Valid (U) then
         return;
      end if;

      URec := Get_Unit (U);
      Self_Low := To_Unbounded_String (To_Low (To_String (URec.Full_Name)));
      if Length (Self_Low) = 0 then
         return;
      end if;

      New_Rec.Full_Name := Self_Low;
      declare
         Decl_For_Gen : Node_Id :=
           (if Node_Valid (URec.Unit_Decl)
            then Get_Node (URec.Unit_Decl).Sem_Decl
            else Nil_Node_Id);
      begin
         if Node_Valid (Decl_For_Gen)
           and then Get_Node (Decl_For_Gen).Decl_Kind in
             A_Package_Body_Stub | A_Procedure_Body_Stub | A_Function_Body_Stub
           and then Node_Valid (Get_Node (Decl_For_Gen).Sem_Decl)
         then
            Decl_For_Gen := Get_Node (Decl_For_Gen).Sem_Decl;
         end if;
         declare
            Is_Generic_Unit : constant Boolean :=
              URec.Kind in A_Generic_Package | A_Generic_Procedure | A_Generic_Function
                         | A_Generic_Package_Renaming | A_Generic_Procedure_Renaming
                         | A_Generic_Function_Renaming
              or else (Unit_Valid (URec.Corresp_Decl)
                       and then Get_Unit (URec.Corresp_Decl).Kind in
                         A_Generic_Package | A_Generic_Procedure | A_Generic_Function)
              or else (Node_Valid (Decl_For_Gen)
                       and then Get_Node (Decl_For_Gen).Decl_Kind in
                         A_Generic_Package_Declaration
                         | A_Generic_Procedure_Declaration
                         | A_Generic_Function_Declaration);
         begin
            if Is_Generic_Unit and then URec.Kind = A_Package_Body then
               New_Rec.Kind_Str := To_Unbounded_String ("a_generic_package_body");
            elsif Is_Generic_Unit and then URec.Kind = A_Procedure_Body then
               New_Rec.Kind_Str := To_Unbounded_String ("a_generic_procedure_body");
            elsif Is_Generic_Unit and then URec.Kind = A_Function_Body then
               New_Rec.Kind_Str := To_Unbounded_String ("a_generic_function_body");
            else
               New_Rec.Kind_Str := To_Unbounded_String (To_Low (Unit_Kinds'Image (URec.Kind)));
            end if;
            New_Rec.Is_Body       := URec.Kind in A_Library_Unit_Body | A_Subunit;
            New_Rec.Source_File   := URec.Source_File;
            New_Rec.Obj_Path      := To_Unbounded_String (Obj_Path);
            New_Rec.Has_Elab_Body := URec.Has_Elab_Body;
            -- RM 10.2(6): track required completion for both non-generic and generic specs
            New_Rec.Is_Body_Req :=
              URec.Is_Body_Req
              or else URec.Kind in A_Generic_Procedure | A_Generic_Function
              or else (URec.Kind in A_Procedure | A_Function
                       and then not Has_Import_Pragma (URec.Comp_Pragmas));
            New_Rec.Can_Be_Main     := URec.Can_Be_Main;
            New_Rec.Has_Can_Be_Main := True;
         end;
      end;

      -- Collect required subunits from body stubs in this compilation unit (RM 10.2(6))
      if Node_Valid (URec.Unit_Decl) then
         declare
            Root_R : constant Node_Rec := Get_Node (URec.Unit_Decl);
         begin
            if Root_R.Elem_Kind = A_Declaration then
               case Root_R.Decl_Kind is
                  when A_Procedure_Body_Declaration | A_Function_Body_Declaration =>
                     Scan_Decls_For_Stubs (Root_R.L3, To_String (Self_Low));
                  when A_Package_Body_Declaration
                     | A_Task_Body_Declaration
                     | A_Protected_Body_Declaration
                  =>
                     Scan_Decls_For_Stubs (Root_R.L2, To_String (Self_Low));
                  when others =>
                     null;
               end case;
            end if;
         end;
      end if;

      -- Collect library units whose generics are instantiated in this unit
      if Node_Valid (URec.First_Node) and then Node_Valid (URec.Last_Node)
        and then URec.First_Node <= URec.Last_Node
      then
         for N in URec.First_Node .. URec.Last_Node loop
            declare
               NR : constant Node_Rec := Get_Node (N);
            begin
               if NR.Unit = U
                 and then not NR.Is_Part_Of_Instance
                 and then not NR.Is_Part_Of_Implicit
                 and then NR.Elem_Kind = A_Declaration
                 and then NR.Decl_Kind in A_Generic_Instantiation
               then
                  declare
                     Gen_N : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (NR.Sem_Decl)
                       and then Node_Valid (Get_Node (NR.Sem_Decl).Sem_Inst_From)
                     then
                        Gen_N := Get_Node (NR.Sem_Decl).Sem_Inst_From;
                     elsif Node_Valid (NR.Sem_Inst_From) then
                        Gen_N := NR.Sem_Inst_From;
                     elsif Node_Valid (NR.C1)
                       and then Node_Valid (Get_Node (NR.C1).Sem_Def)
                     then
                        Gen_N := Get_Node (NR.C1).Sem_Def;
                     end if;
                     if Node_Valid (Gen_N) and then Unit_Valid (Get_Node (Gen_N).Unit) then
                        Add_Inst_Unit (To_String (Get_Unit (Get_Node (Gen_N).Unit).Full_Name));
                        -- RM 10.1.4(10), CA2009C: If this unit instantiates a local generic
                        -- package whose body is a separate subunit not yet compiled into -L
                        -- (so Sem_Body is still Nil), record "#<subunit>" in Inst_Units so
                        -- Bind_Library auto-recompiles this unit once the subunit arrives.
                        -- Generic subprogram subunits (procedure/function body stubs) emit
                        -- their deferred instantiations directly in the subunit's own object
                        -- file (Emit_Deferred_Generic_Subunit_Insts), so recompiling the
                        -- parent would produce duplicate symbols (CA2009F).
                        if Get_Node (Gen_N).Unit = U
                          and then not Node_Valid (NR.Sem_Body)
                          and then Node_Valid (Get_Node (Gen_N).Sem_Body)
                          and then Get_Node (Get_Node (Gen_N).Sem_Body).Decl_Kind =
                            A_Package_Body_Stub
                        then
                           declare
                              Stub_N : constant Node_Id := Get_Node (Gen_N).Sem_Body;
                              Stub_S : constant String  := To_Low (A95_Parser.Dotted_Name_Of (Stub_N));
                              Chain  : Str_Vecs.Vector;
                              Cur    : Node_Id := Get_Node (Stub_N).Parent;
                              Sub_M  : Unbounded_String;
                           begin
                              if Stub_S'Length > 0 then
                                 while Node_Valid (Cur) and then Cur /= URec.Unit_Decl loop
                                    if Get_Node (Cur).Elem_Kind = A_Declaration then
                                       declare
                                          CN : constant String := To_Low (A95_Parser.Dotted_Name_Of (Cur));
                                       begin
                                          if CN'Length > 0 then
                                             Chain.Append (To_Unbounded_String (CN));
                                          end if;
                                       end;
                                    end if;
                                    Cur := Get_Node (Cur).Parent;
                                 end loop;
                                 Sub_M := To_Unbounded_String ("#" & To_String (Self_Low));
                                 for CI in reverse Chain.First_Index .. Chain.Last_Index loop
                                    Append (Sub_M, "." & To_String (Chain.Element (CI)));
                                 end loop;
                                 Append (Sub_M, "." & Stub_S);
                                 if not Seen_Inst.Contains (Sub_M) then
                                    Seen_Inst.Include (Sub_M);
                                    New_Rec.Inst_Units.Append (Sub_M);
                                 end if;
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end if;

      for EU of URec.Elab_Units loop
         declare
            L : constant String := To_Low (Ada.Strings.Fixed.Trim (To_String (EU), Ada.Strings.Both));
         begin
            if L'Length > 0 then
               New_Rec.Elab_Units.Append (To_Unbounded_String (L));
            end if;
         end;
      end loop;

      for EU of URec.Elab_All_Units loop
         declare
            L : constant String := To_Low (Ada.Strings.Fixed.Trim (To_String (EU), Ada.Strings.Both));
         begin
            if L'Length > 0 then
               New_Rec.Elab_All_Units.Append (To_Unbounded_String (L));
            end if;
         end;
      end loop;

      -- Collect supporters from Unit_Rec.Supporters, Parent_Unit, Separate_Parent, and With clauses
      for Sup_Id of URec.Supporters loop
         if Unit_Valid (Sup_Id) then
            Add_Sup (To_String (Get_Unit (Sup_Id).Full_Name));
         end if;
      end loop;

      if Unit_Valid (URec.Parent_Unit) then
         Add_Sup (To_String (Get_Unit (URec.Parent_Unit).Full_Name));
      end if;

      if Length (URec.Separate_Parent) > 0 then
         Add_Sup (To_String (URec.Separate_Parent));
      end if;

      -- Also scan syntactic with clauses in case semantic Supporters missed any
      for I in 1 .. List_Length (URec.Context_Clauses) loop
         declare
            C    : constant Node_Id := List_Item (URec.Context_Clauses, I);
            CRec : constant Node_Rec := Get_Node (C);
         begin
            if CRec.Elem_Kind = A_Clause and then CRec.Clause_Kind = A_With_Clause then
               for J in 1 .. List_Length (CRec.L1) loop
                  Add_Sup (A95_Parser.Dotted_Name_Of (List_Item (CRec.L1, J)));
               end loop;
            end if;
         end;
      end loop;

      -- Child unit implicitly depends on its parent unit (A.B depends on A)
      declare
         SN  : constant String := To_String (Self_Low);
         Dot : constant Natural := Ada.Strings.Fixed.Index (SN, ".", Ada.Strings.Backward);
      begin
         if Dot > SN'First then
            Add_Sup (SN (SN'First .. Dot - 1));
         end if;
      end;

      Load_Index (Lib_Dir, Recs);
      declare
         New_Is_Sub : constant Boolean := Is_Subunit_Kind (To_String (New_Rec.Kind_Str));
         Max_Seq    : Natural := 0;
         Replacing  : Boolean := False;
      begin
         for R of Recs loop
            if R.Gen_Seq > Max_Seq then
               Max_Seq := R.Gen_Seq;
            end if;
            if R.Full_Name = New_Rec.Full_Name
              and then R.Is_Body = New_Rec.Is_Body
              and then Is_Subunit_Kind (To_String (R.Kind_Str)) = New_Is_Sub
            then
               Replacing := True;
            end if;
         end loop;
         if Batch_Seq = 0 or else Replacing then
            Batch_Seq := Natural'Max (Batch_Seq, Max_Seq) + 1;
         end if;
         New_Rec.Gen_Seq    := Batch_Seq;
         New_Rec.Recomp_Seq := (if Replacing then Batch_Seq else 0);

         -- Drop incompatible opposite-half records (e.g., package spec replaced by
         -- body-only subprogram) while keeping compatible halves so Bind_Library can
         -- detect obsolete bodies (RM 10.1.4(5)), and keeping library units separate
         -- from subunits with the same expanded name so Bind_Library can enforce
         -- RM 10.2(19) per-partition (allowing CA20002 while rejecting LA20001).
         if not New_Is_Sub then
            declare
               Idx : Positive := 1;
            begin
               while Idx <= Natural (Recs.Length) loop
                  declare
                     Cur_R : constant Idx_Record := Recs.Element (Idx);
                  begin
                     if Cur_R.Full_Name = New_Rec.Full_Name
                       and then Cur_R.Is_Body /= New_Rec.Is_Body
                       and then not Is_Subunit_Kind (To_String (Cur_R.Kind_Str))
                     then
                        declare
                           Compat : constant Boolean :=
                             (if New_Rec.Is_Body
                              then Spec_Body_Kinds_Match
                                     (To_String (Cur_R.Kind_Str), To_String (New_Rec.Kind_Str))
                              else Spec_Body_Kinds_Match
                                     (To_String (New_Rec.Kind_Str), To_String (Cur_R.Kind_Str)));
                        begin
                           if not Compat then
                              Recs.Delete (Idx);
                           else
                              Idx := Idx + 1;
                           end if;
                        end;
                     else
                        Idx := Idx + 1;
                     end if;
                  end;
               end loop;
            end;
         end if;

         for I in 1 .. Natural (Recs.Length) loop
            if Recs.Element (I).Full_Name = New_Rec.Full_Name
              and then Recs.Element (I).Is_Body = New_Rec.Is_Body
              and then Is_Subunit_Kind (To_String (Recs.Element (I).Kind_Str)) = New_Is_Sub
            then
               Recs.Replace_Element (I, New_Rec);
               Replaced := True;
               exit;
            end if;
         end loop;
         if not Replaced then
            Recs.Append (New_Rec);
         end if;
      end;

      Save_Index (Lib_Dir, Recs);
   end Record_Unit;

   function Find_Recorded_Source
     (Lib_Dir   : String;
      Unit_Name : String;
      Want_Body : Boolean := False) return String
   is
      Recs   : Idx_Vecs.Vector;
      Target : constant Unbounded_String := To_Unbounded_String (To_Low (Unit_Name));
   begin
      Load_Index (Lib_Dir, Recs);
      for R of Recs loop
         if R.Full_Name = Target and then R.Is_Body = Want_Body then
            return To_String (R.Source_File);
         end if;
      end loop;
      return "";
   end Find_Recorded_Source;

   -- =========================================================================
   -- Bind_Library: Closure, Validation, Topological Elaboration, Binder PIR
   -- =========================================================================

   function Resolve_Driver_Path return String is
      Cmd : constant String := Ada.Command_Line.Command_Name;
      Exe : Unbounded_String;
   begin
      if Ada.Strings.Fixed.Index (Cmd, "/") > 0 then
         Exe := To_Unbounded_String (Ada.Directories.Full_Name (Cmd));
      else
         declare
            use type GNAT.OS_Lib.String_Access;
            Found : GNAT.OS_Lib.String_Access := GNAT.OS_Lib.Locate_Exec_On_Path (Cmd);
         begin
            if Found /= null then
               Exe := To_Unbounded_String (Found.all);
               GNAT.OS_Lib.Free (Found);
            end if;
         end;
      end if;

      if Length (Exe) > 0 then
         declare
            Bin_Dir  : constant String := Ada.Directories.Containing_Directory (To_String (Exe));
            Root_Dir : constant String := Ada.Directories.Containing_Directory (Bin_Dir);
            Cand     : constant String := Root_Dir & "/ada95-pir";
         begin
            if Ada.Directories.Exists (Cand) then
               return Cand;
            end if;
         exception
            when others =>
               null;
         end;
      end if;
      return "";
   end Resolve_Driver_Path;

   procedure Bind_Library
     (Lib_Dir       : String;
      Main_Unit     : String;
      Target_Triple : String;
      Pir_Out_Path  : String;
      Objs_Out_Path : String;
      Success       : out Boolean)
   is
      procedure Bind_Library_Internal (Allow_Recompile : Boolean) is
         Recs : Idx_Vecs.Vector;

         function Node_Key (Name : String; Is_Body : Boolean) return Unbounded_String is
           (To_Unbounded_String (To_Low (Name) & (if Is_Body then "#B" else "#S")));

         function Subunit_Key (Name : String) return Unbounded_String is
           (To_Unbounded_String (To_Low (Name) & "#U"));

         function Rec_Key (R : Idx_Record) return Unbounded_String is
           (if Is_Subunit_Kind (To_String (R.Kind_Str))
            then Subunit_Key (To_String (R.Full_Name))
            else Node_Key (To_String (R.Full_Name), R.Is_Body));

         package Key_Idx_Maps is new Ada.Containers.Hashed_Maps
           (Key_Type        => Unbounded_String,
            Element_Type    => Positive,
            Hash            => Ada.Strings.Unbounded.Hash,
            Equivalent_Keys => "=");

         package Seq_Maps is new Ada.Containers.Hashed_Maps
           (Key_Type        => Unbounded_String,
            Element_Type    => Natural,
            Hash            => Ada.Strings.Unbounded.Hash,
            Equivalent_Keys => "=");

         Key_To_Idx : Key_Idx_Maps.Map;
         Spec_Time  : Seq_Maps.Map;

         function Is_Pkg_Spec_Kind (K : String) return Boolean is
           (K = "a_package" or else K = "a_package_instance");

         -- RM 10.1.3(10): package body subunits elaborate at the place of their
         -- body_stub inside the parent body (not independently in binder_main),
         -- and generic package body subunits emit no runtime elab function.
         function Is_Pkg_Body_Kind (K : String) return Boolean is
           (K = "a_package_body");

         function Is_Subp_Spec_Kind (K : String) return Boolean is
           (K = "a_procedure" or else K = "a_function");

         function Is_Subp_Body_Kind (K : String) return Boolean is
           (K = "a_procedure_body" or else K = "a_function_body");

         function Is_Generic_Kind (K : String) return Boolean is
           (K = "a_generic_package"
            or else K = "a_generic_procedure"
            or else K = "a_generic_function"
            or else K = "a_generic_package_body"
            or else K = "a_generic_procedure_body"
            or else K = "a_generic_function_body"
            or else K = "a_generic_package_renaming"
            or else K = "a_generic_procedure_renaming"
            or else K = "a_generic_function_renaming");

         function Is_Generic_Rec (R : Idx_Record) return Boolean is
            K : constant String := To_String (R.Kind_Str);
         begin
            if Is_Generic_Kind (K) then
               return True;
            end if;
            if R.Is_Body and then not Is_Subunit_Kind (K) then
               declare
                  SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
               begin
                  if Key_To_Idx.Contains (SK) then
                     return Is_Generic_Kind
                       (To_String (Recs.Element (Key_To_Idx.Element (SK)).Kind_Str));
                  end if;
               end;
            end if;
            return False;
         end Is_Generic_Rec;

         function Is_Main_Candidate (R : Idx_Record) return Boolean is
            K : constant String := To_String (R.Kind_Str);
         begin
            if Is_Generic_Rec (R) then
               return False;
            end if;
            if K = "a_procedure_body" then
               if R.Has_Can_Be_Main then
                  return R.Can_Be_Main;
               end if;
               return True;
            end if;
            return K = "a_procedure_instance";
         end Is_Main_Candidate;

         function Generic_Body_Or_Subunit_Newer
           (GName   : String;
            Ref_Seq : Natural) return Boolean
         is
            BK   : constant Unbounded_String := Node_Key (GName, True);
            Seen : Str_Sets.Set;

            function Subunits_Newer (Idx : Positive) return Boolean is
               R : constant Idx_Record := Recs.Element (Idx);
            begin
               for Sub_U of R.Req_Subunits loop
                  if not Seen.Contains (Sub_U) then
                     Seen.Include (Sub_U);
                     declare
                        SUK : constant Unbounded_String := Subunit_Key (To_String (Sub_U));
                     begin
                        if Key_To_Idx.Contains (SUK) then
                           declare
                              SIdx : constant Positive := Key_To_Idx.Element (SUK);
                           begin
                              if Recs.Element (SIdx).Gen_Seq > Ref_Seq
                                or else Subunits_Newer (SIdx)
                              then
                                 return True;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end loop;
               return False;
            end Subunits_Newer;
         begin
            if Key_To_Idx.Contains (BK) then
               declare
                  BIdx : constant Positive := Key_To_Idx.Element (BK);
               begin
                  if Recs.Element (BIdx).Gen_Seq > Ref_Seq then
                     return True;
                  end if;
                  if Subunits_Newer (BIdx) then
                     return True;
                  end if;
               end;
            end if;
            return False;
         end Generic_Body_Or_Subunit_Newer;

         function Generic_Chain_Newer
           (GName    : String;
            Ref_Seq  : Natural;
            Seen_Gen : in out Str_Sets.Set) return Boolean
         is
            GU : constant Unbounded_String := To_Unbounded_String (To_Low (GName));
            SK : constant Unbounded_String := Node_Key (GName, False);
            BK : constant Unbounded_String := Node_Key (GName, True);
         begin
            if Is_Predefined_Unit (GName) or else Seen_Gen.Contains (GU) then
               return False;
            end if;
            Seen_Gen.Include (GU);
            -- Local generic body stub marker ("#<subunit_full_name>"): stale if the
            -- subunit was compiled into the library after this instantiator unit.
            if GName'Length > 1 and then GName (GName'First) = '#' then
               declare
                  SUK : constant Unbounded_String :=
                    Subunit_Key (GName (GName'First + 1 .. GName'Last));
               begin
                  if Key_To_Idx.Contains (SUK)
                    and then Recs.Element (Key_To_Idx.Element (SUK)).Gen_Seq > Ref_Seq
                  then
                     return True;
                  end if;
               end;
               return False;
            end if;
            if Generic_Body_Or_Subunit_Newer (GName, Ref_Seq) then
               return True;
            end if;
            if Key_To_Idx.Contains (SK) then
               for Sub_G of Recs.Element (Key_To_Idx.Element (SK)).Inst_Units loop
                  if Generic_Chain_Newer (To_String (Sub_G), Ref_Seq, Seen_Gen) then
                     return True;
                  end if;
               end loop;
            end if;
            if Key_To_Idx.Contains (BK) then
               for Sub_G of Recs.Element (Key_To_Idx.Element (BK)).Inst_Units loop
                  if Generic_Chain_Newer (To_String (Sub_G), Ref_Seq, Seen_Gen) then
                     return True;
                  end if;
               end loop;
            end if;
            return False;
         end Generic_Chain_Newer;

         Chosen_Main : Unbounded_String := To_Unbounded_String (To_Low (Main_Unit));
         Main_Idx    : Natural := 0;

         package Nat_Vecs is new Ada.Containers.Vectors (Positive, Positive);
         Needed_Keys : Str_Sets.Set;
         Worklist    : Nat_Vecs.Vector;

         procedure Fail (Msg : String) is
         begin
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95_bind: " & Msg);
            Success := False;
         end Fail;

         procedure Enqueue_Idx (Idx : Positive) is
            R : constant Idx_Record := Recs.Element (Idx);
            K : constant Unbounded_String := Rec_Key (R);
         begin
            if not Needed_Keys.Contains (K) then
               Needed_Keys.Include (K);
               Worklist.Append (Idx);
            end if;
         end Enqueue_Idx;

      begin
         Success := False;
         Load_Index (Lib_Dir, Recs);

         if Recs.Is_Empty then
            Fail ("no compiled units found in " & Idx_File_Path (Lib_Dir));
            return;
         end if;

         for I in 1 .. Natural (Recs.Length) loop
            declare
               R : constant Idx_Record := Recs.Element (I);
            begin
               Key_To_Idx.Include (Rec_Key (R), I);
            end;
         end loop;

         -- Build Spec_Time map (RM 10.1.4(5)): track Recomp_Seq so only genuinely
         -- recompiled supporters (not first-time compilations in any order) mark
         -- earlier-compiled dependents obsolete.
         for I in 1 .. Natural (Recs.Length) loop
            declare
               R : constant Idx_Record := Recs.Element (I);
            begin
               if not R.Is_Body then
                  Spec_Time.Include (R.Full_Name, R.Recomp_Seq);
               elsif Is_Subp_Body_Kind (To_String (R.Kind_Str))
                 and then not Key_To_Idx.Contains (Node_Key (To_String (R.Full_Name), False))
               then
                  Spec_Time.Include (R.Full_Name, R.Recomp_Seq);
               end if;
            end;
         end loop;

         -- Drop obsolete OPTIONAL package bodies (RM 10.1.4(5), ACVC ca3006c/d/e)
         -- so stale optional bodies do not cause false errors or stale elaboration.
         declare
            Dropped : array (1 .. Natural (Recs.Length)) of Boolean := (others => False);
         begin
            for I in 1 .. Natural (Recs.Length) loop
               declare
                  R : constant Idx_Record := Recs.Element (I);
                  K : constant String := To_String (R.Kind_Str);
               begin
                  if R.Is_Body
                    and then R.Gen_Seq > 0
                    and then (K = "a_package_body" or else K = "a_generic_package_body")
                  then
                     declare
                        SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
                     begin
                        if Key_To_Idx.Contains (SK) then
                           declare
                              SP  : constant Idx_Record := Recs.Element (Key_To_Idx.Element (SK));
                              Obs : Boolean := False;
                           begin
                              if not SP.Is_Body_Req and then not SP.Has_Elab_Body then
                                 if SP.Gen_Seq > R.Gen_Seq then
                                    Obs := True;
                                 end if;
                                 if not Obs then
                                    for Sup_U of R.Supporters loop
                                       if not Is_Predefined_Unit (To_String (Sup_U))
                                         and then Spec_Time.Contains (Sup_U)
                                         and then Spec_Time.Element (Sup_U) > R.Gen_Seq
                                       then
                                          Obs := True;
                                          exit;
                                       end if;
                                    end loop;
                                 end if;
                                 if Obs then
                                    Dropped (I) := True;
                                    Key_To_Idx.Exclude (Node_Key (To_String (R.Full_Name), True));
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;

            -- Locate and validate main unit (RM 10.2(29))
            if Length (Chosen_Main) = 0 then
               for I in 1 .. Natural (Recs.Length) loop
                  if not Dropped (I) and then Is_Main_Candidate (Recs.Element (I)) then
                     Main_Idx    := I;
                     Chosen_Main := Recs.Element (I).Full_Name;
                  end if;
               end loop;
               if Main_Idx = 0 then
                  Fail ("no main library procedure found in library");
                  return;
               end if;
            else
               declare
                  BK : constant Unbounded_String := Node_Key (To_String (Chosen_Main), True);
                  SK : constant Unbounded_String := Node_Key (To_String (Chosen_Main), False);
               begin
                  if Key_To_Idx.Contains (BK) then
                     Main_Idx := Key_To_Idx.Element (BK);
                  elsif Key_To_Idx.Contains (SK) then
                     Main_Idx := Key_To_Idx.Element (SK);
                  else
                     Fail ("main unit '" & To_String (Chosen_Main) & "' not found in library");
                     return;
                  end if;
                  if not Is_Main_Candidate (Recs.Element (Main_Idx)) then
                     Fail ("'" & To_String (Chosen_Main) & "' is not a valid main library procedure");
                     return;
                  end if;
               end;
            end if;
         end;

         -- Compute transitive closure of needed units + validate missing/obsolete
         -- bodies, subunits, and supporters (RM 10.1.4, 10.2)
         Enqueue_Idx (Main_Idx);
         declare
            WPos : Positive := 1;
         begin
            while WPos <= Natural (Worklist.Length) loop
               declare
                  Idx      : constant Positive := Worklist.Element (WPos);
                  R        : constant Idx_Record := Recs.Element (Idx);
                  R_Is_Sub : constant Boolean := Is_Subunit_Kind (To_String (R.Kind_Str));
               begin
                  -- Link spec <-> body for library units (never across library unit / subunit boundary)
                  if R_Is_Sub then
                     null;
                  elsif R.Is_Body then
                     declare
                        SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
                     begin
                        if Key_To_Idx.Contains (SK) then
                           declare
                              SIdx : constant Positive := Key_To_Idx.Element (SK);
                           begin
                              if R.Gen_Seq > 0 and then Recs.Element (SIdx).Gen_Seq > R.Gen_Seq then
                                 Fail ("obsolete body for unit '" & To_String (R.Full_Name) & "'");
                                 return;
                              end if;
                              Enqueue_Idx (SIdx);
                           end;
                        end if;
                     end;
                  else
                     -- If spec, pull in corresponding library body if present, or error if body required
                     declare
                        BK          : constant Unbounded_String := Node_Key (To_String (R.Full_Name), True);
                        K           : constant String := To_String (R.Kind_Str);
                        Body_Needed : constant Boolean :=
                          R.Has_Elab_Body
                          or else R.Is_Body_Req
                          or else K = "a_generic_procedure"
                          or else K = "a_generic_function"
                          or else (R.Gen_Seq = 0 and then Is_Subp_Spec_Kind (K));
                     begin
                        if Key_To_Idx.Contains (BK) then
                           declare
                              BIdx : constant Positive := Key_To_Idx.Element (BK);
                           begin
                              if Recs.Element (BIdx).Gen_Seq > 0
                                and then R.Gen_Seq > Recs.Element (BIdx).Gen_Seq
                              then
                                 Fail ("obsolete body for unit '" & To_String (R.Full_Name) & "'");
                                 return;
                              end if;
                              Enqueue_Idx (BIdx);
                           end;
                        elsif Body_Needed then
                           Fail ("missing body for unit '" & To_String (R.Full_Name) & "'");
                           return;
                        end if;
                     end;
                  end if;

                  -- Validate and enqueue every required subunit declared via body_stub (RM 10.2(6))
                  for Sub_U of R.Req_Subunits loop
                     declare
                        Sub_Name : constant String := To_String (Sub_U);
                        Sub_UK   : constant Unbounded_String := Subunit_Key (Sub_Name);
                     begin
                        if not Key_To_Idx.Contains (Sub_UK) then
                           Fail ("missing subunit '" & Sub_Name
                                 & "' required by '" & To_String (R.Full_Name) & "'");
                           return;
                        else
                           declare
                              Sub_Idx : constant Positive := Key_To_Idx.Element (Sub_UK);
                              Sub_R   : constant Idx_Record := Recs.Element (Sub_Idx);
                           begin
                              if Sub_R.Gen_Seq > 0 and then R.Gen_Seq > Sub_R.Gen_Seq then
                                 Fail ("obsolete subunit '" & Sub_Name
                                       & "' required by '" & To_String (R.Full_Name) & "'");
                                 return;
                              end if;
                              Enqueue_Idx (Sub_Idx);
                           end;
                        end if;
                     end;
                  end loop;

                  -- Pull in all non-predefined supporters and check supporter obsolescence (RM 10.1.4(5))
                  for Sup_U of R.Supporters loop
                     declare
                        Sup : constant String := To_String (Sup_U);
                     begin
                        if not Is_Predefined_Unit (Sup) then
                           declare
                              SK : constant Unbounded_String := Node_Key (Sup, False);
                              BK : constant Unbounded_String := Node_Key (Sup, True);
                              UK : constant Unbounded_String := Subunit_Key (Sup);
                              Is_Sub_Anc : constant Boolean :=
                                R_Is_Sub and then Has_Prefix (To_String (R.Full_Name), Sup & ".");
                           begin
                              if Is_Sub_Anc then
                                 if Key_To_Idx.Contains (UK) then
                                    Enqueue_Idx (Key_To_Idx.Element (UK));
                                 elsif Key_To_Idx.Contains (BK) then
                                    Enqueue_Idx (Key_To_Idx.Element (BK));
                                 elsif Key_To_Idx.Contains (SK) then
                                    Enqueue_Idx (Key_To_Idx.Element (SK));
                                 else
                                    Fail ("missing supporter unit '" & Sup & "' required by '" &
                                          To_String (R.Full_Name) & "'");
                                    return;
                                 end if;
                              elsif Key_To_Idx.Contains (SK) then
                                 Enqueue_Idx (Key_To_Idx.Element (SK));
                                 if Key_To_Idx.Contains (BK) then
                                    Enqueue_Idx (Key_To_Idx.Element (BK));
                                 end if;
                              elsif Key_To_Idx.Contains (BK) then
                                 Enqueue_Idx (Key_To_Idx.Element (BK));
                              else
                                 Fail ("missing supporter unit '" & Sup & "' required by '" &
                                       To_String (R.Full_Name) & "'");
                                 return;
                              end if;

                              if R.Gen_Seq > 0 then
                                 if Spec_Time.Contains (Sup_U)
                                   and then Spec_Time.Element (Sup_U) > R.Gen_Seq
                                 then
                                    Fail ("obsolete unit '" & To_String (R.Full_Name)
                                          & "' (supporter '" & Sup & "' was recompiled)");
                                    return;
                                 end if;
                                 if Is_Sub_Anc then
                                    if Key_To_Idx.Contains (UK)
                                      and then Recs.Element (Key_To_Idx.Element (UK)).Gen_Seq > R.Gen_Seq
                                    then
                                       Fail ("obsolete subunit '" & To_String (R.Full_Name)
                                             & "' (parent '" & Sup & "' was recompiled)");
                                       return;
                                    elsif Key_To_Idx.Contains (BK)
                                      and then Recs.Element (Key_To_Idx.Element (BK)).Gen_Seq > R.Gen_Seq
                                    then
                                       Fail ("obsolete subunit '" & To_String (R.Full_Name)
                                             & "' (parent '" & Sup & "' was recompiled)");
                                       return;
                                    end if;
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;

                  -- Legacy UNITS.IDX fallback (Gen_Seq = 0): pull in subunits by name prefix
                  if R.Gen_Seq = 0 then
                     declare
                        Pfx : constant String := To_String (R.Full_Name) & ".";
                     begin
                        for J in 1 .. Natural (Recs.Length) loop
                           declare
                              RJ : constant Idx_Record := Recs.Element (J);
                           begin
                              if Has_Prefix (To_String (RJ.Full_Name), Pfx)
                                and then Is_Subunit_Kind (To_String (RJ.Kind_Str))
                              then
                                 Enqueue_Idx (J);
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
               WPos := WPos + 1;
            end loop;
         end;

         -- RM 10.2(19): A partition shall not contain two different compilation
         -- units with the same expanded name (e.g., a child library unit and a
         -- subunit of its parent with the same expanded name).
         for Idx of Worklist loop
            declare
               R : constant Idx_Record := Recs.Element (Idx);
            begin
               if Is_Subunit_Kind (To_String (R.Kind_Str)) then
                  declare
                     SN : constant String := To_String (R.Full_Name);
                  begin
                     if Needed_Keys.Contains (Node_Key (SN, False))
                       or else Needed_Keys.Contains (Node_Key (SN, True))
                     then
                        Fail ("partition contains two units with the same expanded name '"
                              & SN & "' (RM 10.2(19))");
                        return;
                     end if;
                  end;
               end if;
            end;
         end loop;

         -- RM 10.1.4(10) / AI-00077: Replacing a generic body (without replacing
         -- its spec or invalidating its subunits) is legal and must take effect
         -- in instantiations without requiring manual recompilation. Recompile
         -- any affected instantiator source files cleanly before binding.
         declare
            Stale_Files : Str_Sets.Set;
            File_Min_Seq : Seq_Maps.Map;

            procedure Mark_File (Src : Unbounded_String; Seq : Natural) is
            begin
               if Length (Src) = 0 then
                  return;
               end if;
               if not Stale_Files.Contains (Src) then
                  Stale_Files.Include (Src);
                  File_Min_Seq.Include (Src, Seq);
               elsif Seq < File_Min_Seq.Element (Src) then
                  File_Min_Seq.Replace (Src, Seq);
               end if;
            end Mark_File;
         begin
            for Idx of Worklist loop
               declare
                  R : constant Idx_Record := Recs.Element (Idx);
               begin
                  if R.Gen_Seq > 0 then
                     for Inst_U of R.Inst_Units loop
                        declare
                           Seen_G : Str_Sets.Set;
                        begin
                           if Generic_Chain_Newer (To_String (Inst_U), R.Gen_Seq, Seen_G) then
                              Mark_File (R.Source_File, R.Gen_Seq);
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end loop;

            if not Stale_Files.Is_Empty then
               if not Allow_Recompile then
                  Fail ("stale generic instantiation remained after automatic recompilation");
                  return;
               end if;

               -- Close over Worklist units depending on specs in Stale_Files so
               -- recompiling a multi-unit source file does not orphan dependents.
               declare
                  Changed : Boolean := True;
               begin
                  while Changed loop
                     Changed := False;
                     declare
                        Recomp_Specs : Str_Sets.Set;
                     begin
                        for Idx of Worklist loop
                           declare
                              R : constant Idx_Record := Recs.Element (Idx);
                           begin
                              if Stale_Files.Contains (R.Source_File) then
                                 if not R.Is_Body
                                   or else (Is_Subp_Body_Kind (To_String (R.Kind_Str))
                                            and then not Key_To_Idx.Contains
                                              (Node_Key (To_String (R.Full_Name), False)))
                                 then
                                    Recomp_Specs.Include (R.Full_Name);
                                 end if;
                                 -- Recompiling a parent body/subprogram requires recompiling
                                 -- its subunits afterward so they do not become obsolete.
                                 for Sub_U of R.Req_Subunits loop
                                    declare
                                       SUK : constant Unbounded_String :=
                                         Subunit_Key (To_String (Sub_U));
                                    begin
                                       if Key_To_Idx.Contains (SUK) then
                                          declare
                                             Sub_R : constant Idx_Record :=
                                               Recs.Element (Key_To_Idx.Element (SUK));
                                          begin
                                             if Length (Sub_R.Source_File) > 0
                                               and then not Stale_Files.Contains (Sub_R.Source_File)
                                             then
                                                Mark_File (Sub_R.Source_File, Sub_R.Gen_Seq);
                                                Changed := True;
                                             end if;
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end if;
                           end;
                        end loop;

                        for Idx of Worklist loop
                           declare
                              R : constant Idx_Record := Recs.Element (Idx);
                           begin
                              if Length (R.Source_File) > 0
                                and then not Stale_Files.Contains (R.Source_File)
                              then
                                 for Sup_U of R.Supporters loop
                                    if Recomp_Specs.Contains (Sup_U) then
                                       Mark_File (R.Source_File, R.Gen_Seq);
                                       Changed := True;
                                       exit;
                                    end if;
                                 end loop;
                              end if;
                           end;
                        end loop;
                     end;
                  end loop;
               end;

               declare
                  Driver  : constant String := Resolve_Driver_Path;
                  Ordered : Str_Vecs.Vector;
               begin
                  if Driver'Length = 0 then
                     Fail ("cannot locate ada95-pir driver to recompile stale generic instantiation");
                     return;
                  end if;

                  for SF of Stale_Files loop
                     if Ada.Directories.Exists (To_String (SF)) then
                        Ordered.Append (SF);
                     end if;
                  end loop;

                  -- Insertion-sort stale files by earliest Gen_Seq so dependency order is preserved
                  for I in 2 .. Natural (Ordered.Length) loop
                     declare
                        Key_F : constant Unbounded_String := Ordered.Element (I);
                        Key_S : constant Natural := File_Min_Seq.Element (Key_F);
                        J     : Natural := I - 1;
                     begin
                        while J >= 1 and then File_Min_Seq.Element (Ordered.Element (J)) > Key_S loop
                           Ordered.Replace_Element (J + 1, Ordered.Element (J));
                           J := J - 1;
                        end loop;
                        Ordered.Replace_Element (J + 1, Key_F);
                     end;
                  end loop;

                  for SF of Ordered loop
                     declare
                        A1 : aliased String := "-L";
                        A2 : aliased String := Lib_Dir;
                        A3 : aliased String := "--target=" & Target_Triple;
                        A4 : aliased String := "-c";
                        A5 : aliased String := To_String (SF);
                        Args : constant GNAT.OS_Lib.Argument_List :=
                          (A1'Unchecked_Access,
                           A2'Unchecked_Access,
                           A3'Unchecked_Access,
                           A4'Unchecked_Access,
                           A5'Unchecked_Access);
                        RC : constant Integer := GNAT.OS_Lib.Spawn (Driver, Args);
                     begin
                        if RC /= 0 then
                           Fail ("failed to recompile '" & To_String (SF)
                                 & "' after generic body update");
                           return;
                        end if;
                     end;
                  end loop;
               end;

               Bind_Library_Internal (Allow_Recompile => False);
               return;
            end if;
         end;

      -- Propagate subunit Elaborate/Elaborate_All/non-ancestor Supporters onto their
      -- owning library unit body (RM 10.2(9)): subunits elaborate at the place of
      -- their stub inside the parent body.
      for Idx of Worklist loop
         declare
            R : constant Idx_Record := Recs.Element (Idx);
         begin
            if Is_Subunit_Kind (To_String (R.Kind_Str)) then
               declare
                  Sub_Name : constant String := To_String (R.Full_Name);
                  Cur_Name : Unbounded_String := R.Full_Name;
                  Par_Idx  : Natural := 0;
               begin
                  loop
                     declare
                        S   : constant String := To_String (Cur_Name);
                        Dot : constant Natural := Ada.Strings.Fixed.Index (S, ".", Ada.Strings.Backward);
                     begin
                        exit when Dot <= S'First;
                        Cur_Name := To_Unbounded_String (S (S'First .. Dot - 1));
                        declare
                           BK : constant Unbounded_String := Node_Key (To_String (Cur_Name), True);
                        begin
                           if Key_To_Idx.Contains (BK) then
                              declare
                                 Cand : constant Positive := Key_To_Idx.Element (BK);
                              begin
                                 if not Is_Subunit_Kind (To_String (Recs.Element (Cand).Kind_Str)) then
                                    Par_Idx := Cand;
                                    exit;
                                 end if;
                              end;
                           end if;
                        end;
                     end;
                  end loop;

                  if Par_Idx > 0 then
                     declare
                        PR : Idx_Record := Recs.Element (Par_Idx);

                        function Vec_Contains (V : Str_Vecs.Vector; Item : Unbounded_String) return Boolean is
                        begin
                           for E of V loop
                              if E = Item then
                                 return True;
                              end if;
                           end loop;
                           return False;
                        end Vec_Contains;
                     begin
                        for EU of R.Elab_Units loop
                           if not Vec_Contains (PR.Elab_Units, EU) then
                              PR.Elab_Units.Append (EU);
                           end if;
                        end loop;
                        for EU of R.Elab_All_Units loop
                           if not Vec_Contains (PR.Elab_All_Units, EU) then
                              PR.Elab_All_Units.Append (EU);
                           end if;
                        end loop;
                        for Sup_U of R.Supporters loop
                           declare
                              Sup : constant String := To_String (Sup_U);
                           begin
                              if Sup /= Sub_Name
                                and then not Has_Prefix (Sub_Name, Sup & ".")
                                and then not Vec_Contains (PR.Supporters, Sup_U)
                              then
                                 PR.Supporters.Append (Sup_U);
                              end if;
                           end;
                        end loop;
                        Recs.Replace_Element (Par_Idx, PR);
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      -- Topological elaboration order with 3-color DFS cycle detection
      declare
         type Color_Kind is (White, Gray, Black);
         Colors : array (1 .. Natural (Recs.Length)) of Color_Kind := (others => White);
         Order  : Nat_Vecs.Vector;
         Cycle  : Boolean := False;

         procedure Visit (Idx : Positive) is
            R : constant Idx_Record := Recs.Element (Idx);

            procedure Visit_Elab_All (Target_Name : String; Seen : in out Str_Sets.Set) is
               Low_T : constant String := To_Low (Target_Name);
               U_Key : constant Unbounded_String := To_Unbounded_String (Low_T);
               SK    : constant Unbounded_String := Node_Key (Low_T, False);
               BK    : constant Unbounded_String := Node_Key (Low_T, True);
            begin
               if Cycle or else Is_Predefined_Unit (Low_T) or else Seen.Contains (U_Key) then
                  return;
               end if;
               Seen.Include (U_Key);

               -- RM 10.2.1(26-27): Recursively visit all supporters (spec + body) of
               -- BOTH SIdx and BIdx before calling Visit (SIdx) / Visit (BIdx), so a
               -- target with pragma Elaborate_Body does not elaborate its body before
               -- its body's supporters' bodies have elaborated.
               if Key_To_Idx.Contains (SK) then
                  declare
                     SIdx : constant Positive := Key_To_Idx.Element (SK);
                  begin
                     for Sup of Recs.Element (SIdx).Supporters loop
                        Visit_Elab_All (To_String (Sup), Seen);
                        if Cycle then
                           return;
                        end if;
                     end loop;
                  end;
               end if;

               if Key_To_Idx.Contains (BK) then
                  declare
                     BIdx : constant Positive := Key_To_Idx.Element (BK);
                  begin
                     for Sup of Recs.Element (BIdx).Supporters loop
                        Visit_Elab_All (To_String (Sup), Seen);
                        if Cycle then
                           return;
                        end if;
                     end loop;
                  end;
               end if;

               if Key_To_Idx.Contains (SK) then
                  Visit (Key_To_Idx.Element (SK));
                  if Cycle then
                     return;
                  end if;
               end if;

               if Key_To_Idx.Contains (BK) then
                  Visit (Key_To_Idx.Element (BK));
                  if Cycle then
                     return;
                  end if;
               end if;
            end Visit_Elab_All;
            procedure Visit_Unit_Deps
              (Node_Idx  : Positive;
               Exclude_A : Natural := 0;
               Exclude_B : Natural := 0)
            is
               NR : constant Idx_Record := Recs.Element (Node_Idx);
            begin
               -- Supporters must elaborate before dependents
               for Sup_U of NR.Supporters loop
                  declare
                     Sup : constant String := To_String (Sup_U);
                  begin
                     if not Is_Predefined_Unit (Sup) then
                        declare
                           SK : constant Unbounded_String := Node_Key (Sup, False);
                           BK : constant Unbounded_String := Node_Key (Sup, True);
                        begin
                           if Key_To_Idx.Contains (SK) then
                              declare
                                 SIdx : constant Positive := Key_To_Idx.Element (SK);
                              begin
                                 if SIdx /= Exclude_A and then SIdx /= Exclude_B then
                                    Visit (SIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                                 -- If supporter has Elaborate_Body, elaborate its body before dependent too
                                 if Recs.Element (SIdx).Has_Elab_Body
                                   and then Key_To_Idx.Contains (BK)
                                 then
                                    declare
                                       BIdx : constant Positive := Key_To_Idx.Element (BK);
                                    begin
                                       if BIdx /= Node_Idx
                                         and then BIdx /= Exclude_A
                                         and then BIdx /= Exclude_B
                                       then
                                          Visit (BIdx);
                                          if Cycle then
                                             return;
                                          end if;
                                       end if;
                                    end;
                                 end if;
                              end;
                           elsif Key_To_Idx.Contains (BK) then
                              declare
                                 BIdx : constant Positive := Key_To_Idx.Element (BK);
                              begin
                                 if BIdx /= Node_Idx
                                   and then BIdx /= Exclude_A
                                   and then BIdx /= Exclude_B
                                 then
                                    Visit (BIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;

               -- pragma Elaborate (U): target unit body must elaborate before dependent (RM 10.2.1(25))
               for EU of NR.Elab_Units loop
                  declare
                     Target : constant String := To_Low (To_String (EU));
                  begin
                     if not Is_Predefined_Unit (Target) then
                        declare
                           SK : constant Unbounded_String := Node_Key (Target, False);
                           BK : constant Unbounded_String := Node_Key (Target, True);
                        begin
                           if Key_To_Idx.Contains (SK) then
                              declare
                                 SIdx : constant Positive := Key_To_Idx.Element (SK);
                              begin
                                 if SIdx /= Exclude_A and then SIdx /= Exclude_B then
                                    Visit (SIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                           if Key_To_Idx.Contains (BK) then
                              declare
                                 BIdx : constant Positive := Key_To_Idx.Element (BK);
                              begin
                                 if BIdx /= Exclude_A and then BIdx /= Exclude_B then
                                    Visit (BIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;

               -- pragma Elaborate_All (U): target and transitive supporters must elaborate before dependent (RM 10.2.1(27))
               for EU of NR.Elab_All_Units loop
                  declare
                     Seen : Str_Sets.Set;
                  begin
                     Visit_Elab_All (To_String (EU), Seen);
                     if Cycle then
                        return;
                     end if;
                  end;
               end loop;

               -- RM 10.2(18): Soft elaboration preference for bodies of library generics
               -- instantiated by this unit whenever doing so introduces no circularity.
               for IU of NR.Inst_Units loop
                  declare
                     Target : constant String := To_Low (To_String (IU));
                  begin
                     if Target'Length > 0
                       and then Target (Target'First) /= '#'
                       and then not Is_Predefined_Unit (Target)
                     then
                        declare
                           BK : constant Unbounded_String := Node_Key (Target, True);
                        begin
                           if Key_To_Idx.Contains (BK) then
                              declare
                                 type Bool_Arr is array (Positive range <>) of Boolean;
                                 BIdx : constant Positive := Key_To_Idx.Element (BK);
                                 function Reaches_Gray
                                   (Start : Positive;
                                    Seen  : in out Bool_Arr) return Boolean
                                 is
                                    BR : constant Idx_Record := Recs.Element (Start);
                                 begin
                                    if Colors (Start) = Gray then
                                       return True;
                                    end if;
                                    if Colors (Start) = Black or else Seen (Start) then
                                       return False;
                                    end if;
                                    Seen (Start) := True;
                                    if BR.Is_Body and then not Is_Subunit_Kind (To_String (BR.Kind_Str)) then
                                       declare
                                          SK : constant Unbounded_String := Node_Key (To_String (BR.Full_Name), False);
                                       begin
                                          if Key_To_Idx.Contains (SK)
                                            and then Reaches_Gray (Key_To_Idx.Element (SK), Seen)
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end if;
                                    for Sup of BR.Supporters loop
                                       declare
                                          S_Low : constant String := To_Low (To_String (Sup));
                                          SK    : constant Unbounded_String := Node_Key (S_Low, False);
                                          BK2   : constant Unbounded_String := Node_Key (S_Low, True);
                                       begin
                                          if Key_To_Idx.Contains (SK) then
                                             if Reaches_Gray (Key_To_Idx.Element (SK), Seen) then
                                                return True;
                                             end if;
                                             if Recs.Element (Key_To_Idx.Element (SK)).Has_Elab_Body
                                               and then Key_To_Idx.Contains (BK2)
                                               and then Reaches_Gray (Key_To_Idx.Element (BK2), Seen)
                                             then
                                                return True;
                                             end if;
                                          elsif Key_To_Idx.Contains (BK2)
                                            and then Reaches_Gray (Key_To_Idx.Element (BK2), Seen)
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end loop;
                                    for EU2 of BR.Elab_Units loop
                                       declare
                                          BK2 : constant Unbounded_String := Node_Key (To_Low (To_String (EU2)), True);
                                       begin
                                          if Key_To_Idx.Contains (BK2)
                                            and then Reaches_Gray (Key_To_Idx.Element (BK2), Seen)
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end loop;
                                    return False;
                                 end Reaches_Gray;
                                 Seen_G : Bool_Arr (1 .. Natural (Recs.Length)) := (others => False);
                              begin
                                 if BIdx /= Node_Idx
                                   and then BIdx /= Exclude_A
                                   and then BIdx /= Exclude_B
                                   and then Colors (BIdx) = White
                                   and then not Reaches_Gray (BIdx, Seen_G)
                                 then
                                    Visit (BIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end Visit_Unit_Deps;
         begin
            if Cycle or else Colors (Idx) = Black then
               return;
            end if;
            if Colors (Idx) = Gray then
               Fail ("elaboration circularity detected involving unit '" & To_String (R.Full_Name) & "'");
               Cycle := True;
               return;
            end if;

            -- RM 10.2.1(26): If this is the library body of a unit whose spec has
            -- pragma Elaborate_Body, delegate to the spec so the (spec, body) pair
            -- elaborates contiguously with all body supporters before the spec.
            if R.Is_Body and then not Is_Subunit_Kind (To_String (R.Kind_Str)) then
               declare
                  SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
               begin
                  if Key_To_Idx.Contains (SK) then
                     declare
                        SIdx : constant Positive := Key_To_Idx.Element (SK);
                     begin
                        if Recs.Element (SIdx).Has_Elab_Body then
                           Visit (SIdx);
                           return;
                        end if;
                     end;
                  end if;
               end;
            end if;

            -- RM 10.2.1(26): For a spec with pragma Elaborate_Body and an accompanying
            -- library body, visit all supporters/pragmas of both spec and body (excluding
            -- each other) before appending spec immediately followed by body so no
            -- unrelated unit can elaborate between them.
            if not R.Is_Body and then R.Has_Elab_Body then
               declare
                  BK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), True);
               begin
                  if Key_To_Idx.Contains (BK) then
                     declare
                        BIdx : constant Positive := Key_To_Idx.Element (BK);
                     begin
                        if BIdx /= Idx and then Colors (BIdx) = White then
                           Colors (Idx)  := Gray;
                           Colors (BIdx) := Gray;

                           Visit_Unit_Deps (Idx, Exclude_A => Idx, Exclude_B => BIdx);
                           if Cycle then
                              return;
                           end if;

                           Visit_Unit_Deps (BIdx, Exclude_A => Idx, Exclude_B => BIdx);
                           if Cycle then
                              return;
                           end if;

                           Colors (Idx) := Black;
                           Order.Append (Idx);
                           Colors (BIdx) := Black;
                           Order.Append (BIdx);
                           return;
                        end if;
                     end;
                  end if;
               end;
            end if;

            Colors (Idx) := Gray;

            -- Spec must elaborate before its own body (library units only)
            if R.Is_Body and then not Is_Subunit_Kind (To_String (R.Kind_Str)) then
               declare
                  SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
               begin
                  if Key_To_Idx.Contains (SK) then
                     Visit (Key_To_Idx.Element (SK));
                     if Cycle then
                        return;
                     end if;
                  end if;
               end;
            end if;

            -- Subunit belongs to its parent body: visit parent body first
            if Is_Subunit_Kind (To_String (R.Kind_Str)) then
               declare
                  SN  : constant String := To_String (R.Full_Name);
                  Dot : constant Natural := Ada.Strings.Fixed.Index (SN, ".", Ada.Strings.Backward);
               begin
                  if Dot > SN'First then
                     declare
                        PName : constant String := SN (SN'First .. Dot - 1);
                        PUK   : constant Unbounded_String := Subunit_Key (PName);
                        PBK   : constant Unbounded_String := Node_Key (PName, True);
                     begin
                        if Key_To_Idx.Contains (PUK) and then Key_To_Idx.Element (PUK) /= Idx then
                           Visit (Key_To_Idx.Element (PUK));
                           if Cycle then
                              return;
                           end if;
                        elsif Key_To_Idx.Contains (PBK) and then Key_To_Idx.Element (PBK) /= Idx then
                           Visit (Key_To_Idx.Element (PBK));
                           if Cycle then
                              return;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;

            Visit_Unit_Deps (Idx);
            if Cycle then
               return;
            end if;

            Colors (Idx) := Black;
            Order.Append (Idx);
         end Visit;
      begin
         for Idx of Worklist loop
            Visit (Idx);
            if Cycle then
               return;
            end if;
         end loop;

         -- Write live .o paths to Objs_Out_Path
         if Objs_Out_Path'Length > 0 then
            declare
               OF_File  : Ada.Text_IO.File_Type;
               Seen_Obj : Str_Sets.Set;
            begin
               Ada.Text_IO.Create (OF_File, Ada.Text_IO.Out_File, Objs_Out_Path);
               for Idx of Order loop
                  declare
                     Obj : constant Unbounded_String := Recs.Element (Idx).Obj_Path;
                  begin
                     if Length (Obj) > 0 and then not Seen_Obj.Contains (Obj) then
                        Seen_Obj.Include (Obj);
                        Ada.Text_IO.Put_Line (OF_File, To_String (Obj));
                     end if;
                  end;
               end loop;
               Ada.Text_IO.Close (OF_File);
            exception
               when others =>
                  if Ada.Text_IO.Is_Open (OF_File) then
                     Ada.Text_IO.Close (OF_File);
                  end if;
                  Fail ("failed to write objects file: " & Objs_Out_Path);
                  return;
            end;
         end if;

         -- Emit binder_main.pir
         if Pir_Out_Path'Length > 0 then
            declare
               E        : Pir_Emit.Emitter;
               Saved    : Pir_Emit.Func_Buffer;
               Main_Sym : constant String := "@__ada_main_" & Sanitize_Unit_Name (To_String (Chosen_Main));
               Step_No  : Natural := 0;
            begin
               Pir_Emit.Init (E, Target_Triple);
               Pir_Emit.Add_Extern_Func (E, "@__pir_rt_early_init",
                 "extern func @__pir_rt_early_init() -> void cc ""c""");
               Pir_Emit.Add_Extern_Func (E, "@__ada_set_cmd_args",
                 "extern func @__ada_set_cmd_args(%argc: i32, %argv: ptr) -> void cc ""c""");
               Pir_Emit.Add_Extern_Func (E, "@__ada_cmd_get_exit_status",
                 "extern func @__ada_cmd_get_exit_status() -> i32 cc ""c""");
               Pir_Emit.Add_Extern_Func (E, "@__ada_unhandled_exception",
                 "extern func @__ada_unhandled_exception(%exn: ptr) -> void cc ""c"" noreturn");
               Pir_Emit.Add_Extern_Func (E, Main_Sym,
                 "extern func " & Main_Sym & "() -> void cc ""c""");

               Pir_Emit.Begin_Func (E, Saved, "export func @main(%argc: i32, %argv: ptr) -> i32 cc ""c""");
               Pir_Emit.Emit_Inst (E, "call @__pir_rt_early_init()");
               Pir_Emit.Emit_Inst (E, "call @__ada_set_cmd_args(%argc, %argv)");

               for Idx of Order loop
                  declare
                     R   : constant Idx_Record := Recs.Element (Idx);
                     K   : constant String := To_String (R.Kind_Str);
                     San : constant String := Sanitize_Unit_Name (To_String (R.Full_Name));
                  begin
                     if not Is_Generic_Rec (R) then
                        if Is_Pkg_Spec_Kind (K)
                          or else K = "a_procedure_instance"
                          or else K = "a_function_instance"
                        then
                           Step_No := Step_No + 1;
                           declare
                              Sym  : constant String := "@__ada_elab_spec_" & San;
                              NxtL : constant String := ".el_" & Pir_Emit.Img (Step_No);
                           begin
                              Pir_Emit.Add_Extern_Func (E, Sym, "extern func " & Sym & "() -> void cc ""c""");
                              Pir_Emit.Emit_Term (E, "invoke " & Sym & "() then " & NxtL & " unwind .unhandled(exn)");
                              Pir_Emit.Emit_Label (E, NxtL);
                           end;
                        elsif Is_Pkg_Body_Kind (K)
                          or else (Is_Subp_Body_Kind (K)
                                   and then Key_To_Idx.Contains (Node_Key (To_String (R.Full_Name), False)))
                        then
                           Step_No := Step_No + 1;
                           declare
                              Sym  : constant String := "@__ada_elab_body_" & San;
                              NxtL : constant String := ".el_" & Pir_Emit.Img (Step_No);
                           begin
                              Pir_Emit.Add_Extern_Func (E, Sym, "extern func " & Sym & "() -> void cc ""c""");
                              Pir_Emit.Emit_Term (E, "invoke " & Sym & "() then " & NxtL & " unwind .unhandled(exn)");
                              Pir_Emit.Emit_Label (E, NxtL);
                           end;
                        end if;
                     elsif R.Is_Body
                       and then not Is_Subunit_Kind (K)
                       and then (K = "a_generic_package_body"
                                 or else K = "a_generic_procedure_body"
                                 or else K = "a_generic_function_body"
                                 or else Is_Pkg_Body_Kind (K)
                                 or else Is_Subp_Body_Kind (K))
                       and then Key_To_Idx.Contains (Node_Key (To_String (R.Full_Name), False))
                     then
                        -- RM 3.11(14): Elaborate library-level generic package/subprogram bodies
                        -- in dependency order to set their ABE elaborated flag via the strong
                        -- export func @__ada_elab_body_<unit> emitted by the unit object file.
                        Step_No := Step_No + 1;
                        declare
                           Sym  : constant String := "@__ada_elab_body_" & San;
                           NxtL : constant String := ".el_" & Pir_Emit.Img (Step_No);
                        begin
                           Pir_Emit.Add_Extern_Func (E, Sym, "extern func " & Sym & "() -> void cc ""c""");
                           Pir_Emit.Emit_Term (E, "invoke " & Sym & "() then " & NxtL & " unwind .unhandled(exn)");
                           Pir_Emit.Emit_Label (E, NxtL);
                        end;
                     end if;
                  end;
               end loop;

               Pir_Emit.Emit_Term (E, "invoke " & Main_Sym & "() then .done unwind .unhandled(exn)");
               Pir_Emit.Emit_Label (E, ".done");
               Pir_Emit.Emit_Inst (E, "%rc = call @__ada_cmd_get_exit_status()");
               Pir_Emit.Emit_Term (E, "ret %rc");
               Pir_Emit.Emit_Label (E, ".unhandled", "%exn: ptr");
               Pir_Emit.Emit_Inst (E, "call @__ada_unhandled_exception(%exn)");
               Pir_Emit.Emit_Term (E, "unreachable");
               Pir_Emit.End_Func (E, Saved);

               Pir_Emit.Write_Module (E, Pir_Out_Path);
            exception
               when others =>
                  Fail ("failed to write binder PIR: " & Pir_Out_Path);
                  return;
            end;
         end if;
      end;

         Success := True;
      end Bind_Library_Internal;
   begin
      Bind_Library_Internal (Allow_Recompile => True);
   end Bind_Library;

end A95_Lib;
