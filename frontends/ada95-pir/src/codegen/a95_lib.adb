-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Program Library Index (UNITS.IDX), unit source caching, and
-- LRM Chapter 10 Binder (dependency checking, cycle detection,
-- topological elaboration order, and binder_main.pir emission).

with Ada.Command_Line;
with A95_Containers.Hashed_Maps;
with A95_Containers.Vectors;
with A95_OS;
with Ada.Strings;
with Ada.Strings.Fixed;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Text_IO;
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

   function Has_Prefix (S, Prefix : String) return Boolean is
   begin
      return S'Length >= Prefix'Length
        and then S (S'First .. S'First + Prefix'Length - 1) = Prefix;
   end Has_Prefix;

   function Read_Line (F : Ada.Text_IO.File_Type) return String is
      Buf  : String (1 .. 1024);
      Last : Natural;
      Acc  : Unbounded_String;
   begin
      loop
         Ada.Text_IO.Get_Line (F, Buf, Last);
         Append (Acc, Buf (1 .. Last));
         exit when Last < Buf'Last;
         if Ada.Text_IO.End_Of_File (F) then
            exit;
         end if;
         if Ada.Text_IO.End_Of_Line (F) then
            Ada.Text_IO.Skip_Line (F);
            exit;
         end if;
      end loop;
      return To_String (Acc);
   end Read_Line;

   function Sanitize_Unit_Name (S : String) return String is
      Res : String := To_Lower (S);
   begin
      for I in Res'Range loop
         if not ((Res (I) in 'a' .. 'z' or else Res (I) in '0' .. '9' or else Res (I) = '_')) then
            Res (I) := '_';
         end if;
      end loop;
      return Res;
   end Sanitize_Unit_Name;

   function Is_Predefined_Unit (Name_Low : String) return Boolean is
      L : constant String := To_Lower (Name_Low);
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

   package Str_Sets renames Pir_Emit.Str_Sets;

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

   package Idx_Vecs is new A95_Containers.Vectors (Positive, Idx_Record);

   function Spec_Body_Kinds_Match (Spec_K, Body_K : String) return Boolean is
   begin
      return (Spec_K = "a_package" and then Body_K = "a_package_body")
        or else (Spec_K = "a_procedure" and then Body_K = "a_procedure_body")
        or else (Spec_K = "a_function" and then Body_K = "a_function_body")
        or else (Spec_K = "a_generic_package" and then Body_K = "a_generic_package_body")
        or else (Spec_K = "a_generic_procedure" and then Body_K = "a_generic_procedure_body")
        or else (Spec_K = "a_generic_function" and then Body_K = "a_generic_function_body");
   end Spec_Body_Kinds_Match;

   function Is_Subunit_Kind (K : String) return Boolean is
   begin
      return Ada.Strings.Fixed.Index (K, "subunit") > 0;
   end Is_Subunit_Kind;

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
                    or else To_Lower (Name_Text (PR.Name)) = "interface"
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
      for I in 1 .. Natural (Str_Vecs.Length (V)) loop
         if I > 1 then
            Append (Buf, ",");
         end if;
         Append (Buf, Str_Vecs.Element (V, I));
      end loop;
      return To_String (Buf);
   end Join_CSV;

   procedure Split_CSV (S : String; Out_Vec : out Str_Vecs.Vector) is
      Pos : Positive := S'First;
   begin
      Str_Vecs.Clear (Out_Vec);
      if S'Length = 0 then
         return;
      end if;
      while Pos <= S'Last loop
         declare
            Com   : constant Natural := Ada.Strings.Fixed.Index (S (Pos .. S'Last), ",");
            End_P : Natural;
         begin
            if Com > 0 then
               End_P := Com - 1;
            else
               End_P := S'Last;
            end if;
            declare
               Item : constant String := Ada.Strings.Fixed.Trim (S (Pos .. End_P), Ada.Strings.Both);
            begin
               if Item'Length > 0 then
                  Str_Vecs.Append (Out_Vec, To_Unbounded_String (To_Lower (Item)));
               end if;
               exit when Com = 0;
               Pos := Com + 1;
            end;
         end;
      end loop;
   end Split_CSV;

   procedure Split_Pipe (Line : String; Fields : out Str_Vecs.Vector) is
      Pos : Positive := Line'First;
   begin
      Str_Vecs.Clear (Fields);
      loop
         declare
            Bar   : Natural := 0;
            End_P : Natural;
         begin
            if Pos <= Line'Last then
               Bar := Ada.Strings.Fixed.Index (Line (Pos .. Line'Last), "|");
            end if;
            if Bar > 0 then
               End_P := Bar - 1;
            else
               End_P := Line'Last;
            end if;
            if Pos <= Line'Last then
               Str_Vecs.Append (Fields, To_Unbounded_String (Line (Pos .. End_P)));
            else
               Str_Vecs.Append (Fields, Null_Unbounded_String);
            end if;
            exit when Bar = 0;
            Pos := Bar + 1;
         end;
      end loop;
   end Split_Pipe;

   function Idx_File_Path (Lib_Dir : String) return String is
   begin
      if Lib_Dir'Length > 0 then
         return Lib_Dir & "/UNITS.IDX";
      else
         return "./UNITS.IDX";
      end if;
   end Idx_File_Path;

   procedure Load_Index (Lib_Dir : String; Recs : out Idx_Vecs.Vector) is
      Path : constant String := Idx_File_Path (Lib_Dir);
      F    : Ada.Text_IO.File_Type;
   begin
      Idx_Vecs.Clear (Recs);
      if not A95_OS.Exists (Path) then
         return;
      end if;
      Ada.Text_IO.Open (F, Ada.Text_IO.In_File, Path);
      while not Ada.Text_IO.End_Of_File (F) loop
         declare
            Line   : constant String := Read_Line (F);
            Fields : Str_Vecs.Vector;
         begin
            if Has_Prefix (Line, "UNIT|") then
               Split_Pipe (Line, Fields);
               if Natural (Str_Vecs.Length (Fields)) >= 8 then
                  declare
                     R : Idx_Record;
                  begin
                     R.Full_Name     := To_Unbounded_String (To_Lower (To_String (Str_Vecs.Element (Fields, 2))));
                     R.Kind_Str      := To_Unbounded_String (To_Lower (To_String (Str_Vecs.Element (Fields, 3))));
                     R.Is_Body       := To_String (Str_Vecs.Element (Fields, 4)) = "1";
                     R.Source_File   := Str_Vecs.Element (Fields, 5);
                     R.Obj_Path      := Str_Vecs.Element (Fields, 6);
                     Split_CSV (To_String (Str_Vecs.Element (Fields, 7)), R.Supporters);
                     R.Has_Elab_Body := To_String (Str_Vecs.Element (Fields, 8)) = "1";
                     if Natural (Str_Vecs.Length (Fields)) >= 9 then
                        Split_CSV (To_String (Str_Vecs.Element (Fields, 9)), R.Elab_Units);
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 10 then
                        Split_CSV (To_String (Str_Vecs.Element (Fields, 10)), R.Elab_All_Units);
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 11 then
                        R.Is_Body_Req := To_String (Str_Vecs.Element (Fields, 11)) = "1";
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 12 then
                        Split_CSV (To_String (Str_Vecs.Element (Fields, 12)), R.Req_Subunits);
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 13
                       and then Length (Str_Vecs.Element (Fields, 13)) > 0
                     then
                        begin
                           R.Gen_Seq := Natural'Value (To_String (Str_Vecs.Element (Fields, 13)));
                        exception
                           when Constraint_Error =>
                              R.Gen_Seq := 0;
                        end;
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 14 then
                        Split_CSV (To_String (Str_Vecs.Element (Fields, 14)), R.Inst_Units);
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 15
                       and then Length (Str_Vecs.Element (Fields, 15)) > 0
                     then
                        R.Can_Be_Main     := To_String (Str_Vecs.Element (Fields, 15)) = "1";
                        R.Has_Can_Be_Main := True;
                     end if;
                     if Natural (Str_Vecs.Length (Fields)) >= 16
                       and then Length (Str_Vecs.Element (Fields, 16)) > 0
                     then
                        begin
                           R.Recomp_Seq := Natural'Value (To_String (Str_Vecs.Element (Fields, 16)));
                        exception
                           when Constraint_Error =>
                              R.Recomp_Seq := 0;
                        end;
                     end if;
                     Idx_Vecs.Append (Recs, R);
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
      if Lib_Dir'Length > 0 and then not A95_OS.Exists (Lib_Dir) then
         A95_OS.Create_Path (Lib_Dir);
      end if;
      Ada.Text_IO.Create (F, Ada.Text_IO.Out_File, Path);
      for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
         declare
            R : constant Idx_Record := Idx_Vecs.Element (Recs, I);
         begin
            Ada.Text_IO.Put_Line
              (F,
               "UNIT|" & To_String (R.Full_Name)
               & "|" & To_String (R.Kind_Str)
               & "|" & A95_Containers.Sel_Str (R.Is_Body, "1", "0")
               & "|" & To_String (R.Source_File)
               & "|" & To_String (R.Obj_Path)
               & "|" & Join_CSV (R.Supporters)
               & "|" & A95_Containers.Sel_Str (R.Has_Elab_Body, "1", "0")
               & "|" & Join_CSV (R.Elab_Units)
               & "|" & Join_CSV (R.Elab_All_Units)
               & "|" & A95_Containers.Sel_Str (R.Is_Body_Req, "1", "0")
               & "|" & Join_CSV (R.Req_Subunits)
               & "|" & Pir_Emit.Img (R.Gen_Seq)
               & "|" & Join_CSV (R.Inst_Units)
               & "|" & A95_Containers.Sel_Str (R.Can_Be_Main, "1", "0")
               & "|" & Pir_Emit.Img (R.Recomp_Seq));
         end;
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
         L   : constant String := To_Lower (Ada.Strings.Fixed.Trim (Name, Ada.Strings.Both));
         U_L : Unbounded_String;
      begin
         if L'Length = 0 or else L = To_String (Self_Low) then
            return;
         end if;
         U_L := To_Unbounded_String (L);
         if not Str_Sets.Contains (Seen_Sup, U_L) then
            Str_Sets.Include (Seen_Sup, U_L);
            Str_Vecs.Append (New_Rec.Supporters, U_L);
         end if;
      end Add_Sup;

      procedure Add_Req_Subunit (Name : String) is
         L   : constant String := To_Lower (Ada.Strings.Fixed.Trim (Name, Ada.Strings.Both));
         U_L : Unbounded_String;
      begin
         if L'Length = 0 then
            return;
         end if;
         U_L := To_Unbounded_String (L);
         if not Str_Sets.Contains (Seen_Sub, U_L) then
            Str_Sets.Include (Seen_Sub, U_L);
            Str_Vecs.Append (New_Rec.Req_Subunits, U_L);
         end if;
      end Add_Req_Subunit;

      procedure Add_Inst_Unit (Name : String) is
         L     : constant String := To_Lower (Ada.Strings.Fixed.Trim (Name, Ada.Strings.Both));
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
         if not Str_Sets.Contains (Seen_Inst, U_L) then
            Str_Sets.Include (Seen_Inst, U_L);
            Str_Vecs.Append (New_Rec.Inst_Units, U_L);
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
                                   To_Lower (A95_Parser.Dotted_Name_Of (Item));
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
                                   To_Lower (A95_Parser.Dotted_Name_Of (Item));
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
                                   To_Lower (A95_Parser.Dotted_Name_Of (Item));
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
      Self_Low := To_Unbounded_String (To_Lower (To_String (URec.Full_Name)));
      if Length (Self_Low) = 0 then
         return;
      end if;

      New_Rec.Full_Name := Self_Low;
      declare
         Decl_For_Gen : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (URec.Unit_Decl) then
            Decl_For_Gen := Get_Node (URec.Unit_Decl).Sem_Decl;
         end if;
         if Node_Valid (Decl_For_Gen)
           and then (Get_Node (Decl_For_Gen).Decl_Kind = A_Package_Body_Stub or else Get_Node (Decl_For_Gen).Decl_Kind = A_Procedure_Body_Stub or else Get_Node (Decl_For_Gen).Decl_Kind = A_Function_Body_Stub)
           and then Node_Valid (Get_Node (Decl_For_Gen).Sem_Decl)
         then
            Decl_For_Gen := Get_Node (Decl_For_Gen).Sem_Decl;
         end if;
         declare
            Is_Generic_Unit : constant Boolean :=
              (URec.Kind = A_Generic_Package or else URec.Kind = A_Generic_Procedure or else URec.Kind = A_Generic_Function or else URec.Kind = A_Generic_Package_Renaming or else URec.Kind = A_Generic_Procedure_Renaming or else URec.Kind = A_Generic_Function_Renaming)
              or else (Unit_Valid (URec.Corresp_Decl)
                       and then (Get_Unit (URec.Corresp_Decl).Kind = A_Generic_Package or else Get_Unit (URec.Corresp_Decl).Kind = A_Generic_Procedure or else Get_Unit (URec.Corresp_Decl).Kind = A_Generic_Function))
              or else (Node_Valid (Decl_For_Gen)
                       and then (Get_Node (Decl_For_Gen).Decl_Kind = A_Generic_Package_Declaration or else Get_Node (Decl_For_Gen).Decl_Kind = A_Generic_Procedure_Declaration or else Get_Node (Decl_For_Gen).Decl_Kind = A_Generic_Function_Declaration));
         begin
            if Is_Generic_Unit and then URec.Kind = A_Package_Body then
               New_Rec.Kind_Str := To_Unbounded_String ("a_generic_package_body");
            elsif Is_Generic_Unit and then URec.Kind = A_Procedure_Body then
               New_Rec.Kind_Str := To_Unbounded_String ("a_generic_procedure_body");
            elsif Is_Generic_Unit and then URec.Kind = A_Function_Body then
               New_Rec.Kind_Str := To_Unbounded_String ("a_generic_function_body");
            else
               New_Rec.Kind_Str := To_Unbounded_String (To_Lower (Unit_Kinds'Image (URec.Kind)));
            end if;
            New_Rec.Is_Body       := (URec.Kind in A_Library_Unit_Body or else URec.Kind in A_Subunit);
            New_Rec.Source_File   := URec.Source_File;
            New_Rec.Obj_Path      := To_Unbounded_String (Obj_Path);
            New_Rec.Has_Elab_Body := URec.Has_Elab_Body;
            -- RM 10.2(6): track required completion for both non-generic and generic specs
            New_Rec.Is_Body_Req :=
              URec.Is_Body_Req
              or else (URec.Kind = A_Generic_Procedure or else URec.Kind = A_Generic_Function)
              or else ((URec.Kind = A_Procedure or else URec.Kind = A_Function)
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
                              Stub_S : constant String  := To_Lower (A95_Parser.Dotted_Name_Of (Stub_N));
                              Chain  : Str_Vecs.Vector;
                              Cur    : Node_Id := Get_Node (Stub_N).Parent;
                              Sub_M  : Unbounded_String;
                           begin
                              if Stub_S'Length > 0 then
                                 while Node_Valid (Cur) and then Cur /= URec.Unit_Decl loop
                                    if Get_Node (Cur).Elem_Kind = A_Declaration then
                                       declare
                                          CN : constant String := To_Lower (A95_Parser.Dotted_Name_Of (Cur));
                                       begin
                                          if CN'Length > 0 then
                                             Str_Vecs.Append (Chain, To_Unbounded_String (CN));
                                          end if;
                                       end;
                                    end if;
                                    Cur := Get_Node (Cur).Parent;
                                 end loop;
                                 Sub_M := To_Unbounded_String ("#" & To_String (Self_Low));
                                 for CI in reverse Str_Vecs.First_Index (Chain) .. Str_Vecs.Last_Index (Chain) loop
                                    Append (Sub_M, "." & To_String (Str_Vecs.Element (Chain, CI)));
                                 end loop;
                                 Append (Sub_M, "." & Stub_S);
                                 if not Str_Sets.Contains (Seen_Inst, Sub_M) then
                                    Str_Sets.Include (Seen_Inst, Sub_M);
                                    Str_Vecs.Append (New_Rec.Inst_Units, Sub_M);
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

      for I in 1 .. Natural (Asis.Store.Str_Vecs.Length (URec.Elab_Units)) loop
         declare
            EU : constant Unbounded_String := Asis.Store.Str_Vecs.Element (URec.Elab_Units, I);
            L  : constant String := To_Lower (Ada.Strings.Fixed.Trim (To_String (EU), Ada.Strings.Both));
         begin
            if L'Length > 0 then
               Str_Vecs.Append (New_Rec.Elab_Units, To_Unbounded_String (L));
            end if;
         end;
      end loop;

      for I in 1 .. Natural (Asis.Store.Str_Vecs.Length (URec.Elab_All_Units)) loop
         declare
            EU : constant Unbounded_String := Asis.Store.Str_Vecs.Element (URec.Elab_All_Units, I);
            L  : constant String := To_Lower (Ada.Strings.Fixed.Trim (To_String (EU), Ada.Strings.Both));
         begin
            if L'Length > 0 then
               Str_Vecs.Append (New_Rec.Elab_All_Units, To_Unbounded_String (L));
            end if;
         end;
      end loop;

      -- Collect supporters from Unit_Rec.Supporters, Parent_Unit, Separate_Parent, and With clauses
      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (URec.Supporters)) loop
         declare
            Sup_Id : constant Unit_Id := Asis.Store.Unit_Vecs.Element (URec.Supporters, I);
         begin
            if Unit_Valid (Sup_Id) then
               Add_Sup (To_String (Get_Unit (Sup_Id).Full_Name));
            end if;
         end;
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
         for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
            declare
               R : constant Idx_Record := Idx_Vecs.Element (Recs, I);
            begin
               if R.Gen_Seq > Max_Seq then
                  Max_Seq := R.Gen_Seq;
               end if;
               if R.Full_Name = New_Rec.Full_Name
                 and then R.Is_Body = New_Rec.Is_Body
                 and then Is_Subunit_Kind (To_String (R.Kind_Str)) = New_Is_Sub
               then
                  Replacing := True;
               end if;
            end;
         end loop;
         if Batch_Seq = 0 or else Replacing then
            Batch_Seq := Natural'Max (Batch_Seq, Max_Seq) + 1;
         end if;
         New_Rec.Gen_Seq    := Batch_Seq;
         if Replacing then
            New_Rec.Recomp_Seq := Batch_Seq;
         else
            New_Rec.Recomp_Seq := 0;
         end if;

         -- Drop incompatible opposite-half records (e.g., package spec replaced by
         -- body-only subprogram) while keeping compatible halves so Bind_Library can
         -- detect obsolete bodies (RM 10.1.4(5)), and keeping library units separate
         -- from subunits with the same expanded name so Bind_Library can enforce
         -- RM 10.2(19) per-partition (allowing CA20002 while rejecting LA20001).
         if not New_Is_Sub then
            declare
               Idx : Positive := 1;
            begin
               while Idx <= Natural (Idx_Vecs.Length (Recs)) loop
                  declare
                     Cur_R : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
                  begin
                     if Cur_R.Full_Name = New_Rec.Full_Name
                       and then Cur_R.Is_Body /= New_Rec.Is_Body
                       and then not Is_Subunit_Kind (To_String (Cur_R.Kind_Str))
                     then
                        declare
                           Compat : Boolean;
                        begin
                           if New_Rec.Is_Body then
                              Compat := Spec_Body_Kinds_Match
                                (To_String (Cur_R.Kind_Str), To_String (New_Rec.Kind_Str));
                           else
                              Compat := Spec_Body_Kinds_Match
                                (To_String (New_Rec.Kind_Str), To_String (Cur_R.Kind_Str));
                           end if;
                           if not Compat then
                              Idx_Vecs.Delete (Recs, Idx);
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

         for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
            if Idx_Vecs.Element (Recs, I).Full_Name = New_Rec.Full_Name
              and then Idx_Vecs.Element (Recs, I).Is_Body = New_Rec.Is_Body
              and then Is_Subunit_Kind (To_String (Idx_Vecs.Element (Recs, I).Kind_Str)) = New_Is_Sub
            then
               Idx_Vecs.Replace_Element (Recs, I, New_Rec);
               Replaced := True;
               exit;
            end if;
         end loop;
         if not Replaced then
            Idx_Vecs.Append (Recs, New_Rec);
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
      Target : constant Unbounded_String := To_Unbounded_String (To_Lower (Unit_Name));
   begin
      Load_Index (Lib_Dir, Recs);
      for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
         declare
            R : constant Idx_Record := Idx_Vecs.Element (Recs, I);
         begin
            if R.Full_Name = Target and then R.Is_Body = Want_Body then
               return To_String (R.Source_File);
            end if;
         end;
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
         Exe := To_Unbounded_String (A95_OS.Full_Name (Cmd));
      else
         declare
            Found : constant String := A95_OS.Locate_Exec_On_Path (Cmd);
         begin
            if Found'Length > 0 then
               Exe := To_Unbounded_String (A95_OS.Full_Name (Found));
            end if;
         end;
      end if;

      if Length (Exe) > 0 then
         declare
            Bin_Dir  : constant String := A95_OS.Containing_Directory (To_String (Exe));
            Root_Dir : constant String := A95_OS.Containing_Directory (Bin_Dir);
            Cand     : constant String := Root_Dir & "/ada95-pir";
         begin
            if A95_OS.Exists (Cand) then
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
         begin
            return To_Unbounded_String (To_Lower (Name) & A95_Containers.Sel_Str (Is_Body, "#B", "#S"));
         end Node_Key;

         function Subunit_Key (Name : String) return Unbounded_String is
         begin
            return To_Unbounded_String (To_Lower (Name) & "#U");
         end Subunit_Key;

         function Rec_Key (R : Idx_Record) return Unbounded_String is
         begin
            if Is_Subunit_Kind (To_String (R.Kind_Str)) then
               return Subunit_Key (To_String (R.Full_Name));
            else
               return Node_Key (To_String (R.Full_Name), R.Is_Body);
            end if;
         end Rec_Key;

         package Key_Idx_Maps is new A95_Containers.Hashed_Maps
           (Key_Type        => Unbounded_String,
            Element_Type    => Positive,
            Hash            => A95_Containers.Hash_Unbounded_String,
            Equivalent_Keys => "=");

         package Seq_Maps is new A95_Containers.Hashed_Maps
           (Key_Type        => Unbounded_String,
            Element_Type    => Natural,
            Hash            => A95_Containers.Hash_Unbounded_String,
            Equivalent_Keys => "=");

         Key_To_Idx : Key_Idx_Maps.Map;
         Spec_Time  : Seq_Maps.Map;

         function Is_Pkg_Spec_Kind (K : String) return Boolean is
         begin
            return K = "a_package" or else K = "a_package_instance";
         end Is_Pkg_Spec_Kind;

         -- RM 10.1.3(10): package body subunits elaborate at the place of their
         -- body_stub inside the parent body (not independently in binder_main),
         -- and generic package body subunits emit no runtime elab function.
         function Is_Pkg_Body_Kind (K : String) return Boolean is
         begin
            return K = "a_package_body";
         end Is_Pkg_Body_Kind;

         function Is_Subp_Spec_Kind (K : String) return Boolean is
         begin
            return K = "a_procedure" or else K = "a_function";
         end Is_Subp_Spec_Kind;

         function Is_Subp_Body_Kind (K : String) return Boolean is
         begin
            return K = "a_procedure_body" or else K = "a_function_body";
         end Is_Subp_Body_Kind;

         function Is_Generic_Kind (K : String) return Boolean is
         begin
            return K = "a_generic_package"
              or else K = "a_generic_procedure"
              or else K = "a_generic_function"
              or else K = "a_generic_package_body"
              or else K = "a_generic_procedure_body"
              or else K = "a_generic_function_body"
              or else K = "a_generic_package_renaming"
              or else K = "a_generic_procedure_renaming"
              or else K = "a_generic_function_renaming";
         end Is_Generic_Kind;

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
                  if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                     return Is_Generic_Kind
                       (To_String (Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, SK)).Kind_Str));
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
               R : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
            begin
               for SI in 1 .. Natural (Str_Vecs.Length (R.Req_Subunits)) loop
                  declare
                     Sub_U : constant Unbounded_String := Str_Vecs.Element (R.Req_Subunits, SI);
                  begin
                     if not Str_Sets.Contains (Seen, Sub_U) then
                        Str_Sets.Include (Seen, Sub_U);
                        declare
                           SUK : constant Unbounded_String := Subunit_Key (To_String (Sub_U));
                        begin
                           if Key_Idx_Maps.Contains (Key_To_Idx, SUK) then
                              declare
                                 SIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, SUK);
                              begin
                                 if Idx_Vecs.Element (Recs, SIdx).Gen_Seq > Ref_Seq
                                   or else Subunits_Newer (SIdx)
                                 then
                                    return True;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
               return False;
            end Subunits_Newer;
         begin
            if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
               declare
                  BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
               begin
                  if Idx_Vecs.Element (Recs, BIdx).Gen_Seq > Ref_Seq then
                     return True;
                  end if;
                  if Subunits_Newer (BIdx) then
                     return True;
                  end if;
               end;
            end if;
            return False;
         end Generic_Body_Or_Subunit_Newer;

         procedure Generic_Chain_Newer
           (GName    : String;
            Ref_Seq  : Natural;
            Seen_Gen : in out Str_Sets.Set;
            Result   : out Boolean)
         is
            GU    : constant Unbounded_String := To_Unbounded_String (To_Lower (GName));
            SK    : constant Unbounded_String := Node_Key (GName, False);
            BK    : constant Unbounded_String := Node_Key (GName, True);
            Found : Boolean := False;
         begin
            Result := False;
            if Is_Predefined_Unit (GName) or else Str_Sets.Contains (Seen_Gen, GU) then
               return;
            end if;
            Str_Sets.Include (Seen_Gen, GU);
            -- Local generic body stub marker ("#<subunit_full_name>"): stale if the
            -- subunit was compiled into the library after this instantiator unit.
            if GName'Length > 1 and then GName (GName'First) = '#' then
               declare
                  SUK : constant Unbounded_String :=
                    Subunit_Key (GName (GName'First + 1 .. GName'Last));
               begin
                  if Key_Idx_Maps.Contains (Key_To_Idx, SUK)
                    and then Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, SUK)).Gen_Seq > Ref_Seq
                  then
                     Result := True;
                  end if;
               end;
               return;
            end if;
            if Generic_Body_Or_Subunit_Newer (GName, Ref_Seq) then
               Result := True;
               return;
            end if;
            if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
               declare
                  Insts : constant Str_Vecs.Vector :=
                    Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, SK)).Inst_Units;
               begin
                  for II in 1 .. Natural (Str_Vecs.Length (Insts)) loop
                     Generic_Chain_Newer (To_String (Str_Vecs.Element (Insts, II)), Ref_Seq, Seen_Gen, Found);
                     if Found then
                        Result := True;
                        return;
                     end if;
                  end loop;
               end;
            end if;
            if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
               declare
                  Insts : constant Str_Vecs.Vector :=
                    Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, BK)).Inst_Units;
               begin
                  for II in 1 .. Natural (Str_Vecs.Length (Insts)) loop
                     Generic_Chain_Newer (To_String (Str_Vecs.Element (Insts, II)), Ref_Seq, Seen_Gen, Found);
                     if Found then
                        Result := True;
                        return;
                     end if;
                  end loop;
               end;
            end if;
         end Generic_Chain_Newer;

         Chosen_Main : Unbounded_String := To_Unbounded_String (To_Lower (Main_Unit));
         Main_Idx    : Natural := 0;

         package Nat_Vecs is new A95_Containers.Vectors (Positive, Positive);
         Needed_Keys : Str_Sets.Set;
         Worklist    : Nat_Vecs.Vector;

         procedure Fail (Msg : String) is
         begin
            Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, "ada95_bind: " & Msg);
            Success := False;
         end Fail;

         procedure Enqueue_Idx (Idx : Positive) is
            R : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
            K : constant Unbounded_String := Rec_Key (R);
         begin
            if not Str_Sets.Contains (Needed_Keys, K) then
               Str_Sets.Include (Needed_Keys, K);
               Nat_Vecs.Append (Worklist, Idx);
            end if;
         end Enqueue_Idx;

      begin
         Success := False;
         Load_Index (Lib_Dir, Recs);

         if Idx_Vecs.Is_Empty (Recs) then
            Fail ("no compiled units found in " & Idx_File_Path (Lib_Dir));
            return;
         end if;

         for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
            declare
               R : constant Idx_Record := Idx_Vecs.Element (Recs, I);
            begin
               Key_Idx_Maps.Include (Key_To_Idx, Rec_Key (R), I);
            end;
         end loop;

         -- Build Spec_Time map (RM 10.1.4(5)): track Recomp_Seq so only genuinely
         -- recompiled supporters (not first-time compilations in any order) mark
         -- earlier-compiled dependents obsolete.
         for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
            declare
               R : constant Idx_Record := Idx_Vecs.Element (Recs, I);
            begin
               if not R.Is_Body then
                  Seq_Maps.Include (Spec_Time, R.Full_Name, R.Recomp_Seq);
               elsif Is_Subp_Body_Kind (To_String (R.Kind_Str))
                 and then not Key_Idx_Maps.Contains (Key_To_Idx, Node_Key (To_String (R.Full_Name), False))
               then
                  Seq_Maps.Include (Spec_Time, R.Full_Name, R.Recomp_Seq);
               end if;
            end;
         end loop;

         -- Drop obsolete OPTIONAL package bodies (RM 10.1.4(5), ACVC ca3006c/d/e)
         -- so stale optional bodies do not cause false errors or stale elaboration.
         declare
            Dropped : array (1 .. Natural (Idx_Vecs.Length (Recs))) of Boolean := (others => False);
         begin
            for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
               declare
                  R : constant Idx_Record := Idx_Vecs.Element (Recs, I);
                  K : constant String := To_String (R.Kind_Str);
               begin
                  if R.Is_Body
                    and then R.Gen_Seq > 0
                    and then (K = "a_package_body" or else K = "a_generic_package_body")
                  then
                     declare
                        SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
                     begin
                        if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                           declare
                              SP  : constant Idx_Record := Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, SK));
                              Obs : Boolean := False;
                           begin
                              if not SP.Is_Body_Req and then not SP.Has_Elab_Body then
                                 if SP.Gen_Seq > R.Gen_Seq then
                                    Obs := True;
                                 end if;
                                 if not Obs then
                                    for SI in 1 .. Natural (Str_Vecs.Length (R.Supporters)) loop
                                       declare
                                          Sup_U : constant Unbounded_String := Str_Vecs.Element (R.Supporters, SI);
                                       begin
                                          if not Is_Predefined_Unit (To_String (Sup_U))
                                            and then Seq_Maps.Contains (Spec_Time, Sup_U)
                                            and then Seq_Maps.Element (Spec_Time, Sup_U) > R.Gen_Seq
                                          then
                                             Obs := True;
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                                 if Obs then
                                    Dropped (I) := True;
                                    Key_Idx_Maps.Exclude (Key_To_Idx, Node_Key (To_String (R.Full_Name), True));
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
               for I in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
                  if not Dropped (I) and then Is_Main_Candidate (Idx_Vecs.Element (Recs, I)) then
                     Main_Idx    := I;
                     Chosen_Main := Idx_Vecs.Element (Recs, I).Full_Name;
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
                  if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                     Main_Idx := Key_Idx_Maps.Element (Key_To_Idx, BK);
                  elsif Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                     Main_Idx := Key_Idx_Maps.Element (Key_To_Idx, SK);
                  else
                     Fail ("main unit '" & To_String (Chosen_Main) & "' not found in library");
                     return;
                  end if;
                  if not Is_Main_Candidate (Idx_Vecs.Element (Recs, Main_Idx)) then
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
            while WPos <= Natural (Nat_Vecs.Length (Worklist)) loop
               declare
                  Idx      : constant Positive := Nat_Vecs.Element (Worklist, WPos);
                  R        : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
                  R_Is_Sub : constant Boolean := Is_Subunit_Kind (To_String (R.Kind_Str));
               begin
                  -- Link spec <-> body for library units (never across library unit / subunit boundary)
                  if R_Is_Sub then
                     null;
                  elsif R.Is_Body then
                     declare
                        SK : constant Unbounded_String := Node_Key (To_String (R.Full_Name), False);
                     begin
                        if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                           declare
                              SIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, SK);
                           begin
                              if R.Gen_Seq > 0 and then Idx_Vecs.Element (Recs, SIdx).Gen_Seq > R.Gen_Seq then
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
                        if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                           declare
                              BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
                           begin
                              if Idx_Vecs.Element (Recs, BIdx).Gen_Seq > 0
                                and then R.Gen_Seq > Idx_Vecs.Element (Recs, BIdx).Gen_Seq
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
                  for SI in 1 .. Natural (Str_Vecs.Length (R.Req_Subunits)) loop
                     declare
                        Sub_U    : constant Unbounded_String := Str_Vecs.Element (R.Req_Subunits, SI);
                        Sub_Name : constant String := To_String (Sub_U);
                        Sub_UK   : constant Unbounded_String := Subunit_Key (Sub_Name);
                     begin
                        if not Key_Idx_Maps.Contains (Key_To_Idx, Sub_UK) then
                           Fail ("missing subunit '" & Sub_Name
                                 & "' required by '" & To_String (R.Full_Name) & "'");
                           return;
                        else
                           declare
                              Sub_Idx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, Sub_UK);
                              Sub_R   : constant Idx_Record := Idx_Vecs.Element (Recs, Sub_Idx);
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
                  for SI in 1 .. Natural (Str_Vecs.Length (R.Supporters)) loop
                     declare
                        Sup_U : constant Unbounded_String := Str_Vecs.Element (R.Supporters, SI);
                        Sup   : constant String := To_String (Sup_U);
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
                                 if Key_Idx_Maps.Contains (Key_To_Idx, UK) then
                                    Enqueue_Idx (Key_Idx_Maps.Element (Key_To_Idx, UK));
                                 elsif Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                                    Enqueue_Idx (Key_Idx_Maps.Element (Key_To_Idx, BK));
                                 elsif Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                                    Enqueue_Idx (Key_Idx_Maps.Element (Key_To_Idx, SK));
                                 else
                                    Fail ("missing supporter unit '" & Sup & "' required by '" &
                                          To_String (R.Full_Name) & "'");
                                    return;
                                 end if;
                              elsif Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                                 Enqueue_Idx (Key_Idx_Maps.Element (Key_To_Idx, SK));
                                 if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                                    Enqueue_Idx (Key_Idx_Maps.Element (Key_To_Idx, BK));
                                 end if;
                              elsif Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                                 Enqueue_Idx (Key_Idx_Maps.Element (Key_To_Idx, BK));
                              else
                                 Fail ("missing supporter unit '" & Sup & "' required by '" &
                                       To_String (R.Full_Name) & "'");
                                 return;
                              end if;

                              if R.Gen_Seq > 0 then
                                 if Seq_Maps.Contains (Spec_Time, Sup_U)
                                   and then Seq_Maps.Element (Spec_Time, Sup_U) > R.Gen_Seq
                                 then
                                    Fail ("obsolete unit '" & To_String (R.Full_Name)
                                          & "' (supporter '" & Sup & "' was recompiled)");
                                    return;
                                 end if;
                                 if Is_Sub_Anc then
                                    if Key_Idx_Maps.Contains (Key_To_Idx, UK)
                                      and then Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, UK)).Gen_Seq > R.Gen_Seq
                                    then
                                       Fail ("obsolete subunit '" & To_String (R.Full_Name)
                                             & "' (parent '" & Sup & "' was recompiled)");
                                       return;
                                    elsif Key_Idx_Maps.Contains (Key_To_Idx, BK)
                                      and then Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, BK)).Gen_Seq > R.Gen_Seq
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
                        for J in 1 .. Natural (Idx_Vecs.Length (Recs)) loop
                           declare
                              RJ : constant Idx_Record := Idx_Vecs.Element (Recs, J);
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
         for WI in 1 .. Natural (Nat_Vecs.Length (Worklist)) loop
            declare
               Idx : constant Positive := Nat_Vecs.Element (Worklist, WI);
               R   : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
            begin
               if Is_Subunit_Kind (To_String (R.Kind_Str)) then
                  declare
                     SN : constant String := To_String (R.Full_Name);
                  begin
                     if Str_Sets.Contains (Needed_Keys, Node_Key (SN, False))
                       or else Str_Sets.Contains (Needed_Keys, Node_Key (SN, True))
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
               if not Str_Sets.Contains (Stale_Files, Src) then
                  Str_Sets.Include (Stale_Files, Src);
                  Seq_Maps.Include (File_Min_Seq, Src, Seq);
               elsif Seq < Seq_Maps.Element (File_Min_Seq, Src) then
                  Seq_Maps.Replace (File_Min_Seq, Src, Seq);
               end if;
            end Mark_File;
         begin
            for WI in 1 .. Natural (Nat_Vecs.Length (Worklist)) loop
               declare
                  Idx : constant Positive := Nat_Vecs.Element (Worklist, WI);
                  R   : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
               begin
                  if R.Gen_Seq > 0 then
                     for II in 1 .. Natural (Str_Vecs.Length (R.Inst_Units)) loop
                        declare
                           Inst_U : constant Unbounded_String := Str_Vecs.Element (R.Inst_Units, II);
                           Seen_G : Str_Sets.Set;
                           Newer  : Boolean := False;
                        begin
                           Generic_Chain_Newer (To_String (Inst_U), R.Gen_Seq, Seen_G, Newer);
                           if Newer then
                              Mark_File (R.Source_File, R.Gen_Seq);
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end loop;

            if not Str_Sets.Is_Empty (Stale_Files) then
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
                        for WI in 1 .. Natural (Nat_Vecs.Length (Worklist)) loop
                           declare
                              Idx : constant Positive := Nat_Vecs.Element (Worklist, WI);
                              R   : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
                           begin
                              if Str_Sets.Contains (Stale_Files, R.Source_File) then
                                 if not R.Is_Body
                                   or else (Is_Subp_Body_Kind (To_String (R.Kind_Str))
                                            and then not Key_Idx_Maps.Contains (Key_To_Idx, Node_Key (To_String (R.Full_Name), False)))
                                 then
                                    Str_Sets.Include (Recomp_Specs, R.Full_Name);
                                 end if;
                                 -- Recompiling a parent body/subprogram requires recompiling
                                 -- its subunits afterward so they do not become obsolete.
                                 for SI in 1 .. Natural (Str_Vecs.Length (R.Req_Subunits)) loop
                                    declare
                                       Sub_U : constant Unbounded_String := Str_Vecs.Element (R.Req_Subunits, SI);
                                       SUK   : constant Unbounded_String :=
                                         Subunit_Key (To_String (Sub_U));
                                    begin
                                       if Key_Idx_Maps.Contains (Key_To_Idx, SUK) then
                                          declare
                                             Sub_R : constant Idx_Record :=
                                               Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, SUK));
                                          begin
                                             if Length (Sub_R.Source_File) > 0
                                               and then not Str_Sets.Contains (Stale_Files, Sub_R.Source_File)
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

                        for WI in 1 .. Natural (Nat_Vecs.Length (Worklist)) loop
                           declare
                              Idx : constant Positive := Nat_Vecs.Element (Worklist, WI);
                              R   : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
                           begin
                              if Length (R.Source_File) > 0
                                and then not Str_Sets.Contains (Stale_Files, R.Source_File)
                              then
                                 for SI in 1 .. Natural (Str_Vecs.Length (R.Supporters)) loop
                                    if Str_Sets.Contains (Recomp_Specs, Str_Vecs.Element (R.Supporters, SI)) then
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
                  C       : Str_Sets.Cursor := Str_Sets.First (Stale_Files);
               begin
                  if Driver'Length = 0 then
                     Fail ("cannot locate ada95-pir driver to recompile stale generic instantiation");
                     return;
                  end if;

                  while Str_Sets.Has_Element (C) loop
                     declare
                        SF : constant Unbounded_String := Str_Sets.Element (C);
                     begin
                        if A95_OS.Exists (To_String (SF)) then
                           Str_Vecs.Append (Ordered, SF);
                        end if;
                     end;
                     Str_Sets.Next (C);
                  end loop;

                  -- Insertion-sort stale files by earliest Gen_Seq so dependency order is preserved
                  for I in 2 .. Natural (Str_Vecs.Length (Ordered)) loop
                     declare
                        Key_F : constant Unbounded_String := Str_Vecs.Element (Ordered, I);
                        Key_S : constant Natural := Seq_Maps.Element (File_Min_Seq, Key_F);
                        J     : Natural := I - 1;
                     begin
                        while J >= 1 and then Seq_Maps.Element (File_Min_Seq, Str_Vecs.Element (Ordered, J)) > Key_S loop
                           Str_Vecs.Replace_Element (Ordered, J + 1, Str_Vecs.Element (Ordered, J));
                           J := J - 1;
                        end loop;
                        Str_Vecs.Replace_Element (Ordered, J + 1, Key_F);
                     end;
                  end loop;

                  for OI in 1 .. Natural (Str_Vecs.Length (Ordered)) loop
                     declare
                        SF : constant Unbounded_String := Str_Vecs.Element (Ordered, OI);
                        RC : constant Integer :=
                          A95_OS.Spawn_5 (Driver, "-L", Lib_Dir, "--target=" & Target_Triple, "-c", To_String (SF));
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
      for WI in 1 .. Natural (Nat_Vecs.Length (Worklist)) loop
         declare
            Idx : constant Positive := Nat_Vecs.Element (Worklist, WI);
            R   : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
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
                           if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                              declare
                                 Cand : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
                              begin
                                 if not Is_Subunit_Kind (To_String (Idx_Vecs.Element (Recs, Cand).Kind_Str)) then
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
                        PR : Idx_Record := Idx_Vecs.Element (Recs, Par_Idx);

                        function Vec_Contains (V : Str_Vecs.Vector; Item : Unbounded_String) return Boolean is
                        begin
                           for VI in 1 .. Natural (Str_Vecs.Length (V)) loop
                              if Str_Vecs.Element (V, VI) = Item then
                                 return True;
                              end if;
                           end loop;
                           return False;
                        end Vec_Contains;
                     begin
                        for EI in 1 .. Natural (Str_Vecs.Length (R.Elab_Units)) loop
                           declare
                              EU : constant Unbounded_String := Str_Vecs.Element (R.Elab_Units, EI);
                           begin
                              if not Vec_Contains (PR.Elab_Units, EU) then
                                 Str_Vecs.Append (PR.Elab_Units, EU);
                              end if;
                           end;
                        end loop;
                        for EI in 1 .. Natural (Str_Vecs.Length (R.Elab_All_Units)) loop
                           declare
                              EU : constant Unbounded_String := Str_Vecs.Element (R.Elab_All_Units, EI);
                           begin
                              if not Vec_Contains (PR.Elab_All_Units, EU) then
                                 Str_Vecs.Append (PR.Elab_All_Units, EU);
                              end if;
                           end;
                        end loop;
                        for SI in 1 .. Natural (Str_Vecs.Length (R.Supporters)) loop
                           declare
                              Sup_U : constant Unbounded_String := Str_Vecs.Element (R.Supporters, SI);
                              Sup   : constant String := To_String (Sup_U);
                           begin
                              if Sup /= Sub_Name
                                and then not Has_Prefix (Sub_Name, Sup & ".")
                                and then not Vec_Contains (PR.Supporters, Sup_U)
                              then
                                 Str_Vecs.Append (PR.Supporters, Sup_U);
                              end if;
                           end;
                        end loop;
                        Idx_Vecs.Replace_Element (Recs, Par_Idx, PR);
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      -- Topological elaboration order with 3-color DFS cycle detection
      declare
         type Color_Kind is (White, Gray, Black);
         Colors : array (1 .. Natural (Idx_Vecs.Length (Recs))) of Color_Kind := (others => White);
         Order  : Nat_Vecs.Vector;
         Cycle  : Boolean := False;

         procedure Visit (Idx : Positive) is
            R : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);

            procedure Visit_Elab_All (Target_Name : String; Seen : in out Str_Sets.Set) is
               Low_T : constant String := To_Lower (Target_Name);
               U_Key : constant Unbounded_String := To_Unbounded_String (Low_T);
               SK    : constant Unbounded_String := Node_Key (Low_T, False);
               BK    : constant Unbounded_String := Node_Key (Low_T, True);
            begin
               if Cycle or else Is_Predefined_Unit (Low_T) or else Str_Sets.Contains (Seen, U_Key) then
                  return;
               end if;
               Str_Sets.Include (Seen, U_Key);

               -- RM 10.2.1(26-27): Recursively visit all supporters (spec + body) of
               -- BOTH SIdx and BIdx before calling Visit (SIdx) / Visit (BIdx), so a
               -- target with pragma Elaborate_Body does not elaborate its body before
               -- its body's supporters' bodies have elaborated.
               if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                  declare
                     SIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, SK);
                     Sups : constant Str_Vecs.Vector := Idx_Vecs.Element (Recs, SIdx).Supporters;
                  begin
                     for SI in 1 .. Natural (Str_Vecs.Length (Sups)) loop
                        Visit_Elab_All (To_String (Str_Vecs.Element (Sups, SI)), Seen);
                        if Cycle then
                           return;
                        end if;
                     end loop;
                  end;
               end if;

               if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                  declare
                     BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
                     Sups : constant Str_Vecs.Vector := Idx_Vecs.Element (Recs, BIdx).Supporters;
                  begin
                     for SI in 1 .. Natural (Str_Vecs.Length (Sups)) loop
                        Visit_Elab_All (To_String (Str_Vecs.Element (Sups, SI)), Seen);
                        if Cycle then
                           return;
                        end if;
                     end loop;
                  end;
               end if;

               if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                  Visit (Key_Idx_Maps.Element (Key_To_Idx, SK));
                  if Cycle then
                     return;
                  end if;
               end if;

               if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                  Visit (Key_Idx_Maps.Element (Key_To_Idx, BK));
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
               NR : constant Idx_Record := Idx_Vecs.Element (Recs, Node_Idx);
            begin
               -- Supporters must elaborate before dependents
               for SI in 1 .. Natural (Str_Vecs.Length (NR.Supporters)) loop
                  declare
                     Sup_U : constant Unbounded_String := Str_Vecs.Element (NR.Supporters, SI);
                     Sup   : constant String := To_String (Sup_U);
                  begin
                     if not Is_Predefined_Unit (Sup) then
                        declare
                           SK : constant Unbounded_String := Node_Key (Sup, False);
                           BK : constant Unbounded_String := Node_Key (Sup, True);
                        begin
                           if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                              declare
                                 SIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, SK);
                              begin
                                 if SIdx /= Exclude_A and then SIdx /= Exclude_B then
                                    Visit (SIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                                 -- If supporter has Elaborate_Body, elaborate its body before dependent too
                                 if Idx_Vecs.Element (Recs, SIdx).Has_Elab_Body
                                   and then Key_Idx_Maps.Contains (Key_To_Idx, BK)
                                 then
                                    declare
                                       BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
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
                           elsif Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                              declare
                                 BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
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
               for EI in 1 .. Natural (Str_Vecs.Length (NR.Elab_Units)) loop
                  declare
                     EU     : constant Unbounded_String := Str_Vecs.Element (NR.Elab_Units, EI);
                     Target : constant String := To_Lower (To_String (EU));
                  begin
                     if not Is_Predefined_Unit (Target) then
                        declare
                           SK : constant Unbounded_String := Node_Key (Target, False);
                           BK : constant Unbounded_String := Node_Key (Target, True);
                        begin
                           if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                              declare
                                 SIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, SK);
                              begin
                                 if SIdx /= Exclude_A and then SIdx /= Exclude_B then
                                    Visit (SIdx);
                                    if Cycle then
                                       return;
                                    end if;
                                 end if;
                              end;
                           end if;
                           if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                              declare
                                 BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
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
               for EI in 1 .. Natural (Str_Vecs.Length (NR.Elab_All_Units)) loop
                  declare
                     EU   : constant Unbounded_String := Str_Vecs.Element (NR.Elab_All_Units, EI);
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
               for II in 1 .. Natural (Str_Vecs.Length (NR.Inst_Units)) loop
                  declare
                     IU     : constant Unbounded_String := Str_Vecs.Element (NR.Inst_Units, II);
                     Target : constant String := To_Lower (To_String (IU));
                  begin
                     if Target'Length > 0
                       and then Target (Target'First) /= '#'
                       and then not Is_Predefined_Unit (Target)
                     then
                        declare
                           BK : constant Unbounded_String := Node_Key (Target, True);
                        begin
                           if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                              declare
                                 type Bool_Arr is array (Positive range <>) of Boolean;
                                 BIdx   : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
                                 Seen_G : Bool_Arr (1 .. Natural (Idx_Vecs.Length (Recs))) := (others => False);
                                 function Reaches_Gray (Start : Positive) return Boolean is
                                    BR : constant Idx_Record := Idx_Vecs.Element (Recs, Start);
                                 begin
                                    if Colors (Start) = Gray then
                                       return True;
                                    end if;
                                    if Colors (Start) = Black or else Seen_G (Start) then
                                       return False;
                                    end if;
                                    Seen_G (Start) := True;
                                    if BR.Is_Body and then not Is_Subunit_Kind (To_String (BR.Kind_Str)) then
                                       declare
                                          SK : constant Unbounded_String := Node_Key (To_String (BR.Full_Name), False);
                                       begin
                                          if Key_Idx_Maps.Contains (Key_To_Idx, SK)
                                            and then Reaches_Gray (Key_Idx_Maps.Element (Key_To_Idx, SK))
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end if;
                                    for SI in 1 .. Natural (Str_Vecs.Length (BR.Supporters)) loop
                                       declare
                                          Sup   : constant Unbounded_String := Str_Vecs.Element (BR.Supporters, SI);
                                          S_Low : constant String := To_Lower (To_String (Sup));
                                          SK    : constant Unbounded_String := Node_Key (S_Low, False);
                                          BK2   : constant Unbounded_String := Node_Key (S_Low, True);
                                       begin
                                          if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                                             if Reaches_Gray (Key_Idx_Maps.Element (Key_To_Idx, SK)) then
                                                return True;
                                             end if;
                                             if Idx_Vecs.Element (Recs, Key_Idx_Maps.Element (Key_To_Idx, SK)).Has_Elab_Body
                                               and then Key_Idx_Maps.Contains (Key_To_Idx, BK2)
                                               and then Reaches_Gray (Key_Idx_Maps.Element (Key_To_Idx, BK2))
                                             then
                                                return True;
                                             end if;
                                          elsif Key_Idx_Maps.Contains (Key_To_Idx, BK2)
                                            and then Reaches_Gray (Key_Idx_Maps.Element (Key_To_Idx, BK2))
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end loop;
                                    for EI2 in 1 .. Natural (Str_Vecs.Length (BR.Elab_Units)) loop
                                       declare
                                          EU2 : constant Unbounded_String := Str_Vecs.Element (BR.Elab_Units, EI2);
                                          BK2 : constant Unbounded_String := Node_Key (To_Lower (To_String (EU2)), True);
                                       begin
                                          if Key_Idx_Maps.Contains (Key_To_Idx, BK2)
                                            and then Reaches_Gray (Key_Idx_Maps.Element (Key_To_Idx, BK2))
                                          then
                                             return True;
                                          end if;
                                       end;
                                    end loop;
                                    return False;
                                 end Reaches_Gray;
                              begin
                                 if BIdx /= Node_Idx
                                   and then BIdx /= Exclude_A
                                   and then BIdx /= Exclude_B
                                   and then Colors (BIdx) = White
                                   and then not Reaches_Gray (BIdx)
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
                  if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                     declare
                        SIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, SK);
                     begin
                        if Idx_Vecs.Element (Recs, SIdx).Has_Elab_Body then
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
                  if Key_Idx_Maps.Contains (Key_To_Idx, BK) then
                     declare
                        BIdx : constant Positive := Key_Idx_Maps.Element (Key_To_Idx, BK);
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
                           Nat_Vecs.Append (Order, Idx);
                           Colors (BIdx) := Black;
                           Nat_Vecs.Append (Order, BIdx);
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
                  if Key_Idx_Maps.Contains (Key_To_Idx, SK) then
                     Visit (Key_Idx_Maps.Element (Key_To_Idx, SK));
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
                        if Key_Idx_Maps.Contains (Key_To_Idx, PUK) and then Key_Idx_Maps.Element (Key_To_Idx, PUK) /= Idx then
                           Visit (Key_Idx_Maps.Element (Key_To_Idx, PUK));
                           if Cycle then
                              return;
                           end if;
                        elsif Key_Idx_Maps.Contains (Key_To_Idx, PBK) and then Key_Idx_Maps.Element (Key_To_Idx, PBK) /= Idx then
                           Visit (Key_Idx_Maps.Element (Key_To_Idx, PBK));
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
            Nat_Vecs.Append (Order, Idx);
         end Visit;
      begin
         for WI in 1 .. Natural (Nat_Vecs.Length (Worklist)) loop
            Visit (Nat_Vecs.Element (Worklist, WI));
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
               for OI in 1 .. Natural (Nat_Vecs.Length (Order)) loop
                  declare
                     Idx : constant Positive := Nat_Vecs.Element (Order, OI);
                     Obj : constant Unbounded_String := Idx_Vecs.Element (Recs, Idx).Obj_Path;
                  begin
                     if Length (Obj) > 0 and then not Str_Sets.Contains (Seen_Obj, Obj) then
                        Str_Sets.Include (Seen_Obj, Obj);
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

               for OI in 1 .. Natural (Nat_Vecs.Length (Order)) loop
                  declare
                     Idx : constant Positive := Nat_Vecs.Element (Order, OI);
                     R   : constant Idx_Record := Idx_Vecs.Element (Recs, Idx);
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
                                   and then Key_Idx_Maps.Contains (Key_To_Idx, Node_Key (To_String (R.Full_Name), False)))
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
                       and then Key_Idx_Maps.Contains (Key_To_Idx, Node_Key (To_String (R.Full_Name), False))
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
