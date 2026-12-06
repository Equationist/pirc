-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with A83_Hash_Maps;
with A83_Hash_Sets;
with A83_Vectors;
with A83_OS;
with A83_Strings; use A83_Strings;
with Text_IO;
with Ada_Sym_Util;
with A83_Bits; use A83_Bits;
with DIANA; use DIANA;
with DIANAMAN; use DIANAMAN;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit;

package body Lib_Binder is

   -- =========================================================================
   -- Types & Generic Container Instantiations (LRM 3.9: before subprogram bodies)
   -- =========================================================================

   package Str_Vecs is new A83_Vectors (Natural, Unbounded_String);

   package USet is new A83_Hash_Sets
     (Element_Type        => Unbounded_String,
      Hash                => A83_Strings.Hash_UString,
      Equivalent_Elements => A83_Strings.Eq);

   package Edge_Sets is new A83_Hash_Sets
     (Element_Type        => Unsigned_64,
      Hash                => A83_Bits.U64_Hash,
      Equivalent_Elements => "=");

   type Unit_Kind is
     (UK_Unknown,
      UK_Pkg_Spec,  UK_Proc_Spec, UK_Func_Spec,
      UK_Pkg_Inst,  UK_Proc_Inst, UK_Func_Inst,
      UK_Pkg_Ren,   UK_Proc_Ren,  UK_Func_Ren,
      UK_Pkg_Body,  UK_Proc_Body, UK_Func_Body,
      UK_Subunit);

   type Unit_Rec is record
      Seq          : Natural := 0;
      Kind         : Unit_Kind := UK_Unknown;
      Name         : Unbounded_String;
      Parent       : Unbounded_String;
      Is_Gen       : Boolean := False;
      Req_Body     : Boolean := False;
      Is_Main_Cand : Boolean := False;
      Has_Tasks    : Boolean := False;
      Obj_Path     : Unbounded_String;
      Withs        : Str_Vecs.Vector;
      Elabs        : Str_Vecs.Vector;
      Stubs        : Str_Vecs.Vector;
      Insts        : Str_Vecs.Vector;
   end record;

   package Unit_Vecs is new A83_Vectors (Natural, Unit_Rec);
   package Unit_Maps is new A83_Hash_Maps
     (Key_Type        => Unbounded_String,
      Element_Type    => Unit_Rec,
      Hash            => A83_Strings.Hash_UString,
      Equivalent_Keys => A83_Strings.Eq);
   package Seq_Maps is new A83_Hash_Maps
     (Key_Type        => Unbounded_String,
      Element_Type    => Natural,
      Hash            => A83_Strings.Hash_UString,
      Equivalent_Keys => A83_Strings.Eq);

   type ENode is record
      Is_Body   : Boolean := False;
      Emit_Call : Boolean := False;
      Is_Gen    : Boolean := False;
      Name      : Unbounded_String;
   end record;

   package ENode_Vecs is new A83_Vectors (Natural, ENode);
   package Nat_Vecs is new A83_Vectors (Natural, Natural);
   package Adj_Vecs is new A83_Vectors (Natural, Nat_Vecs.Vector);
   package Bool_Vecs is new A83_Vectors (Natural, Boolean);

   type Binder_State is record
      All_Units       : Unit_Vecs.Vector;
      Specs           : Unit_Maps.Map;
      Bodies          : Unit_Maps.Map;
      Subunits        : Unit_Maps.Map;
      Gen_Body_Time   : Seq_Maps.Map;
      Gen_Sub_Time    : Seq_Maps.Map;
      Spec_Time       : Seq_Maps.Map;
      Chosen_Main     : Unbounded_String;
      Reachable       : USet.Set;
      Use_Reachable   : Boolean := False;
      User_Has_Std    : Boolean := False;
      Pkg_Specs       : USet.Set;
      Pkg_Bodies      : USet.Set;
      Graph_Units     : USet.Set;
      Graph_Bodies    : USet.Set;
      Gen_Units       : USet.Set;
      Subp_Elab_Units : USet.Set;
      ENodes          : ENode_Vecs.Vector;
      EN_Idx          : Seq_Maps.Map;
      Succ            : Adj_Vecs.Vector;
      In_Deg          : Nat_Vecs.Vector;
      Edge_Set        : Edge_Sets.Set;
      Has_Self_Cycle  : Boolean := False;
      Self_Cycle_Node : Natural := 0;
      Order           : Nat_Vecs.Vector;
   end record;

   function Read_Line (F : Text_IO.File_Type) return String is
      Buf  : String (1 .. 1024);
      Last : Natural;
      Res  : Unbounded_String;
   begin
      loop
         Text_IO.Get_Line (F, Buf, Last);
         if Last > 0 then
            Append (Res, Buf (1 .. Last));
         end if;
         if Last < Buf'Last then
            exit;
         end if;
         if Text_IO.End_Of_File (F) then
            exit;
         end if;
         if Text_IO.End_Of_Line (F) then
            Text_IO.Skip_Line (F);
            exit;
         end if;
      end loop;
      return To_String (Res);
   end Read_Line;

   procedure Sort_Str_Vec (V : in out Str_Vecs.Vector) is
      N : constant Natural := Str_Vecs.Length (V);
      J : Integer;
      Key : Unbounded_String;
   begin
      if N <= 1 then
         return;
      end if;
      for I in 1 .. Integer (N) - 1 loop
         Key := Str_Vecs.Element (V, Natural (I));
         J := I - 1;
         while J >= 0 and then A83_Strings.Lt (Key, Str_Vecs.Element (V, Natural (J))) loop
            Str_Vecs.Replace_Element (V, Natural (J + 1), Str_Vecs.Element (V, Natural (J)));
            J := J - 1;
         end loop;
         Str_Vecs.Replace_Element (V, Natural (J + 1), Key);
      end loop;
   end Sort_Str_Vec;

   function Strip_Obj_Ext (S : String) return String is
   begin
      if S'Length > 2 and then S (S'Last - 1 .. S'Last) = ".o" then
         return S (S'First .. S'Last - 2);
      else
         return S;
      end if;
   end Strip_Obj_Ext;

   function Lib_Pkg_Task_Group_Id (Name : String) return Long_Integer is
      H : constant Unsigned_32 := Ada_Sym_Util.FNV1a_32 (To_Upper (Name));
   begin
      return Long_Integer (U32_Or (U32_And (H, 16#3FFF_FFFF#), 16#4000_0000#));
   end Lib_Pkg_Task_Group_Id;

   -- =========================================================================
   -- Unit Kind Classification & Shared Formatting Helpers
   -- =========================================================================

   function Kind_Image (K : Unit_Kind) return String is
   begin
      case K is
         when UK_Pkg_Spec  => return "package_spec";
         when UK_Proc_Spec => return "procedure_spec";
         when UK_Func_Spec => return "function_spec";
         when UK_Pkg_Inst  => return "package_inst";
         when UK_Proc_Inst => return "procedure_inst";
         when UK_Func_Inst => return "function_inst";
         when UK_Pkg_Ren   => return "package_ren";
         when UK_Proc_Ren  => return "procedure_ren";
         when UK_Func_Ren  => return "function_ren";
         when UK_Pkg_Body  => return "package_body";
         when UK_Proc_Body => return "procedure_body";
         when UK_Func_Body => return "function_body";
         when UK_Subunit   => return "subunit";
         when UK_Unknown   => return "";
      end case;
   end Kind_Image;

   function Parse_Kind (S : String) return Unit_Kind is
   begin
      for K in Unit_Kind'Succ (UK_Unknown) .. Unit_Kind'Last loop
         if Kind_Image (K) = S then
            return K;
         end if;
      end loop;
      return UK_Unknown;
   end Parse_Kind;

   function Is_Spec_Kind (K : Unit_Kind) return Boolean is
   begin
      return K in UK_Pkg_Spec .. UK_Func_Ren;
   end Is_Spec_Kind;

   function Is_Inst_Kind (K : Unit_Kind) return Boolean is
   begin
      return K in UK_Pkg_Inst .. UK_Func_Inst;
   end Is_Inst_Kind;

   function Is_Body_Kind (K : Unit_Kind) return Boolean is
   begin
      return K in UK_Pkg_Body .. UK_Func_Body;
   end Is_Body_Kind;

   function Spec_Body_Match (SK, BK : Unit_Kind) return Boolean is
   begin
      return (SK = UK_Pkg_Spec and then BK = UK_Pkg_Body)
        or else (SK = UK_Proc_Spec and then BK = UK_Proc_Body)
        or else (SK = UK_Func_Spec and then BK = UK_Func_Body);
   end Spec_Body_Match;

   function Root_Of_Parent (Parent : String) return String is
      Dot : constant Natural := A83_Strings.Index (Parent, ".");
   begin
      if Dot > 0 then
         return Parent (Parent'First .. Dot - 1);
      else
         return Parent;
      end if;
   end Root_Of_Parent;

   procedure Append_CSV (CSV : in out Unbounded_String; Item : String) is
   begin
      if Item'Length = 0 then
         return;
      end if;
      if Length (CSV) > 0 then
         Append (CSV, ",");
      end if;
      Append (CSV, Item);
   end Append_CSV;

   function Elab_Sym (Name : String; Is_Body : Boolean) return String is
   begin
      return "@ada__" & Ada_Sym_Util.Sanitize_Ada_Ident (Name)
        & A83_Strings.Sel_Str (Is_Body, "__elab_body", "__elab_spec");
   end Elab_Sym;

   function Is_Predefined_Unit (Name_Low : String; User_Has_Standard : Boolean := False) return Boolean is
   begin
      if Name_Low = "standard" then
         return not User_Has_Standard;
      end if;
      return Name_Low = "_standrd"
        or else Name_Low = "system" or else Name_Low = "text_io"
        or else Name_Low = "io_exceptions" or else Name_Low = "calendar"
        or else Name_Low = "sequential_io" or else Name_Low = "direct_io"
        or else Name_Low = "unchecked_conversion" or else Name_Low = "unchecked_deallocation"
        or else Name_Low = "machine_code" or else Name_Low = "low_level_io";
   end Is_Predefined_Unit;

   function Is_Acvc_Support_Name (Name_Low : String) return Boolean is
   begin
      return Name_Low = "report" or else Name_Low = "spprt13"
        or else Name_Low = "fcndecl" or else Name_Low = "length_check"
        or else Name_Low = "enum_check" or else Name_Low = "check_file";
   end Is_Acvc_Support_Name;

   function Is_Std_Unit
     (Name_Low          : String;
      User_Has_Standard : Boolean := False;
      User_Has_Unit     : Boolean := False) return Boolean
   is
   begin
      return Is_Predefined_Unit (Name_Low, User_Has_Standard)
        or else (not User_Has_Unit and then Is_Acvc_Support_Name (Name_Low));
   end Is_Std_Unit;

   function Is_Support_Pkg (Name_Low : String) return Boolean is
   begin
      return Name_Low = "report" or else Name_Low = "fcndecl" or else Name_Low = "spprt13";
   end Is_Support_Pkg;

   function Support_Pkg_Has_Body (Name_Low : String) return Boolean is
   begin
      return Name_Low = "report";
   end Support_Pkg_Has_Body;

   -- =========================================================================
   -- AST Inspection Helpers for Record_Compilation_Units
   -- =========================================================================

   function Decl_List_Requires_Body (Decl_S : TREE; Is_Private_Part : Boolean := False) return Boolean is
      L  : SEQ_TYPE;
      It : TREE;
      function Has_Full_Type_In_List (List_N : TREE; TName : String) return Boolean is
         L2 : SEQ_TYPE;
         I2 : TREE;
      begin
         if Is_Void_Tree (List_N) then return False; end if;
         L2 := LIST (List_N);
         while not IS_EMPTY (L2) loop
            POP (L2, I2);
            if KIND (I2) = DN_TYPE_DECL then
               declare
                  ID2 : constant TREE := D (AS_SOURCE_NAME, I2);
                  TS2 : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (ID2) and then KIND (ID2) in CLASS_TYPE_NAME then
                     TS2 := D (SM_TYPE_SPEC, ID2);
                  end if;
                  if not Is_Void_Tree (ID2) and then Sym_Name (ID2) = TName
                    and then not Is_Void_Tree (TS2) and then KIND (TS2) /= DN_INCOMPLETE
                  then
                     return True;
                  end if;
               end;
            end if;
         end loop;
         return False;
      end Has_Full_Type_In_List;
   begin
      if Is_Void_Tree (Decl_S) then
         return False;
      end if;
      L := LIST (Decl_S);
      while not IS_EMPTY (L) loop
         POP (L, It);
         case KIND (It) is
            when DN_TYPE_DECL =>
               -- P3-5.18: Incomplete type in private part not completed in spec requires package body (LRM 3.8.1(3))
               if Is_Private_Part then
                  declare
                     TID : constant TREE := D (AS_SOURCE_NAME, It);
                     TS  : TREE := CONST_VOID;
                  begin
                     if not Is_Void_Tree (TID) and then KIND (TID) in CLASS_TYPE_NAME then
                        TS := D (SM_TYPE_SPEC, TID);
                     end if;
                     if not Is_Void_Tree (TS) and then KIND (TS) = DN_INCOMPLETE
                       and then not Has_Full_Type_In_List (Decl_S, Sym_Name (TID))
                     then
                        return True;
                     end if;
                  end;
               end if;
            when DN_SUBPROG_ENTRY_DECL =>
               declare
                  UK  : constant TREE := D (AS_UNIT_KIND, It);
                  SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
               begin
                  if Is_Void_Tree (UK) then
                     if Is_Void_Tree (SID)
                       or else not (KIND (SID) in CLASS_SUBPROG_NAME
                                    and then not Is_Void_Tree (D (SM_INTERFACE, SID)))
                     then
                        return True;
                     end if;
                  end if;
               end;
            when DN_TASK_DECL =>
               return True;
            when DN_GENERIC_DECL =>
               declare
                  GHdr : constant TREE := D (AS_HEADER, It);
               begin
                  if not Is_Void_Tree (GHdr) and then KIND (GHdr) = DN_PACKAGE_SPEC then
                     if Decl_List_Requires_Body (D (AS_DECL_S1, GHdr), False)
                       or else Decl_List_Requires_Body (D (AS_DECL_S2, GHdr), True)
                     then
                        return True;
                     end if;
                  else
                     return True;
                  end if;
               end;
            when DN_PACKAGE_DECL =>
               declare
                  UK  : constant TREE := D (AS_UNIT_KIND, It);
                  Hdr : constant TREE := D (AS_HEADER, It);
               begin
                  if Is_Void_Tree (UK) and then not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC then
                     if Decl_List_Requires_Body (D (AS_DECL_S1, Hdr), False)
                       or else Decl_List_Requires_Body (D (AS_DECL_S2, Hdr), True)
                     then
                        return True;
                     end if;
                  end if;
               end;
            when others =>
               null;
         end case;
      end loop;
      return False;
   end Decl_List_Requires_Body;

   function Pkg_Spec_Requires_Body (Hdr : TREE) return Boolean is
   begin
      return not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC
        and then (Decl_List_Requires_Body (D (AS_DECL_S1, Hdr), False)
                  or else Decl_List_Requires_Body (D (AS_DECL_S2, Hdr), True));
   end Pkg_Spec_Requires_Body;

   function Decl_List_Has_Tasks_AST (Decl_S : TREE) return Boolean is
      L  : SEQ_TYPE;
      It : TREE;
   begin
      if Is_Void_Tree (Decl_S) then
         return False;
      end if;
      L := LIST (Decl_S);
      while not IS_EMPTY (L) loop
         POP (L, It);
         case KIND (It) is
            when DN_TASK_DECL =>
               return True;
            when DN_VARIABLE_DECL =>
               declare
                  VID : constant TREE := HEAD (LIST (D (AS_SOURCE_NAME_S, It)));
               begin
                  if Type_Contains_Task_AST (D (SM_OBJ_TYPE, VID)) then
                     return True;
                  end if;
               end;
            when DN_PACKAGE_DECL =>
               declare
                  UK  : constant TREE := D (AS_UNIT_KIND, It);
                  Hdr : TREE;
               begin
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     Hdr := D (SM_SPEC, Canonical_Def (D (AS_SOURCE_NAME, It)));
                  else
                     Hdr := D (AS_HEADER, It);
                  end if;
                  if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC
                    and then (Decl_List_Has_Tasks_AST (D (AS_DECL_S1, Hdr))
                              or else Decl_List_Has_Tasks_AST (D (AS_DECL_S2, Hdr)))
                  then
                     return True;
                  end if;
               end;
            when others =>
               null;
         end case;
      end loop;
      return False;
   end Decl_List_Has_Tasks_AST;

   function Pkg_Spec_Has_Tasks (Hdr : TREE) return Boolean is
   begin
      return not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC
        and then (Decl_List_Has_Tasks_AST (D (AS_DECL_S1, Hdr))
                  or else Decl_List_Has_Tasks_AST (D (AS_DECL_S2, Hdr)));
   end Pkg_Spec_Has_Tasks;

   procedure Collect_Stubs_From_Block
     (Blk     : TREE;
      Out_CSV : in out Unbounded_String;
      Prefix  : String := "")
   is
      L  : SEQ_TYPE;
      It : TREE;
   begin
      if Is_Void_Tree (Blk) or else KIND (Blk) /= DN_BLOCK_BODY then
         return;
      end if;
      if Is_Void_Tree (D (AS_ITEM_S, Blk)) then
         return;
      end if;
      L := LIST (D (AS_ITEM_S, Blk));
      while not IS_EMPTY (L) loop
         POP (L, It);
         if (KIND (It) = DN_SUBPROGRAM_BODY or else KIND (It) = DN_PACKAGE_BODY or else KIND (It) = DN_TASK_BODY) then
            declare
               B   : constant TREE := D (AS_BODY, It);
               SN  : constant String := Lower_Name (Sym_Name (D (AS_SOURCE_NAME, It)));
               Rel : constant String := A83_Strings.Sel_Str (Prefix'Length > 0, Prefix & "." & SN, SN);
            begin
               if not Is_Void_Tree (B) and then KIND (B) = DN_STUB then
                  if SN'Length > 0 then
                     Append_CSV (Out_CSV, Rel);
                  end if;
               elsif not Is_Void_Tree (B) and then KIND (B) = DN_BLOCK_BODY and then SN'Length > 0 then
                  -- Recurse into non-separate inner bodies (LRM 10.2(2))
                  Collect_Stubs_From_Block (B, Out_CSV, Rel);
               end if;
            end;
         end if;
      end loop;
   end Collect_Stubs_From_Block;

   procedure Collect_Context_From_CU
     (CU        : TREE;
      Withs_CSV : out Unbounded_String;
      Elabs_CSV : out Unbounded_String)
   is
      W_CSV : Unbounded_String;
      E_CSV : Unbounded_String;
      procedure Scan_Ctx (Seq_N : TREE) is
         CL : SEQ_TYPE;
         CE : TREE;
      begin
         if Is_Void_Tree (Seq_N) then
            return;
         end if;
         CL := LIST (Seq_N);
         while not IS_EMPTY (CL) loop
            POP (CL, CE);
            if KIND (CE) = DN_WITH then
               -- LRM 10.5(9) & 2.8(8): any pragma Elaborate before a subsequent with/use is misplaced and ignored
               E_CSV := Null_Unbounded_String;
               declare
                  NL : SEQ_TYPE := LIST (D (AS_NAME_S, CE));
                  NM : TREE;
               begin
                  while not IS_EMPTY (NL) loop
                     POP (NL, NM);
                     Append_CSV (W_CSV, Lower_Name (Sym_Name (NM)));
                  end loop;
               end;
               Scan_Ctx (D (AS_USE_PRAGMA_S, CE));
            elsif KIND (CE) = DN_USE then
               E_CSV := Null_Unbounded_String;
            elsif KIND (CE) = DN_PRAGMA then
               declare
                  PID_N  : constant TREE := D (AS_USED_NAME_ID, CE);
                  PN_U   : Unbounded_String;
               begin
                  if not Is_Void_Tree (PID_N) then
                     PN_U := To_Unbounded_String (To_Upper (Sym_Name (PID_N)));
                  end if;
                  -- Respect semphase validation: ignored pragmas have SM_DEFN = CONST_VOID
                  if To_String (PN_U) = "ELABORATE"
                    and then not Is_Void_Tree (PID_N)
                    and then not Is_Void_Tree (D (SM_DEFN, PID_N))
                    and then not Is_Void_Tree (D (AS_GENERAL_ASSOC_S, CE))
                  then
                     declare
                        AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, CE));
                        AI : TREE;
                     begin
                        while not IS_EMPTY (AL) loop
                           POP (AL, AI);
                           declare
                              Exp : TREE;
                           begin
                              if KIND (AI) = DN_ASSOC then
                                 Exp := D (AS_EXP, AI);
                              else
                                 Exp := AI;
                              end if;
                              Append_CSV (E_CSV, Lower_Name (Sym_Name (Exp)));
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end if;
         end loop;
      end Scan_Ctx;
   begin
      -- Only scan AS_CONTEXT_ELEM_S (LRM 10.5(8): PRAGMA ELABORATE must be in context clause)
      Scan_Ctx (D (AS_CONTEXT_ELEM_S, CU));
      Withs_CSV := W_CSV;
      Elabs_CSV := E_CSV;
   end Collect_Context_From_CU;

   procedure Read_Existing_Index
     (Idx_Path : String;
      Lines    : in out Str_Vecs.Vector;
      Max_Seq  : out Natural)
   is
      F    : Text_IO.File_Type;
      MaxS : Natural := 0;
   begin
      Str_Vecs.Clear (Lines);
      Max_Seq := 0;
      if not A83_OS.Exists (Idx_Path) then
         return;
      end if;
      Text_IO.Open (F, Text_IO.In_File, Idx_Path);
      while not Text_IO.End_Of_File (F) loop
         declare
            Line : constant String := Read_Line (F);
         begin
            Str_Vecs.Append (Lines, To_Unbounded_String (Line));
            if Line'Length >= 3 and then Line (Line'First .. Line'First + 1) = "U|" then
               declare
                  P2 : constant Natural :=
                    A83_Strings.Index (Line, "|", From => Line'First + 2);
               begin
                  if P2 > Line'First + 2 then
                     declare
                        S : constant Natural := Natural'Value (Line (Line'First + 2 .. P2 - 1));
                     begin
                        if S > MaxS then
                           MaxS := S;
                        end if;
                     exception
                        when Constraint_Error => null;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
      Text_IO.Close (F);
      Max_Seq := MaxS;
   exception
      when others =>
         if Text_IO.Is_Open (F) then
            Text_IO.Close (F);
         end if;
         raise;
   end Read_Existing_Index;

   procedure Extract_Comp_Unit_Lines
     (Comp_Node  : TREE;
      Obj_Path   : String;
      Per_CU_Obj : Boolean;
      Start_Seq  : Natural;
      Lines_Out  : in out Str_Vecs.Vector)
   is
      Seq          : Natural := Start_Seq;
      Seen_Batch_K : USet.Set;
      Seen_Bodies  : USet.Set;
      CL           : SEQ_TYPE := LIST (D (AS_COMPLTN_UNIT_S, Comp_Node));
      CU           : TREE;
      CU_Idx       : Natural := 0;
      Obj_Base     : constant String := Strip_Obj_Ext (Obj_Path);

      procedure Append_CSV_Unique (CSV : in out Unbounded_String; Item : String) is
         S : constant String := To_String (CSV);
         P : Natural := S'First;
         Q : Natural;
      begin
         if Item'Length = 0 then
            return;
         end if;
         while P <= S'Last loop
            Q := P;
            while Q <= S'Last and then S (Q) /= ',' loop
               Q := Q + 1;
            end loop;
            if S (P .. Q - 1) = Item then
               return;
            end if;
            P := Q + 1;
         end loop;
         Append_CSV (CSV, Item);
      end Append_CSV_Unique;

      procedure Collect_Insts
        (Node      : TREE;
         Out_CSV   : in out Unbounded_String;
         Self_Root : String;
         Depth     : Natural := 0)
      is
         K : NODE_NAME;
      begin
         if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 or else Depth > 128 then
            return;
         end if;
         K := KIND (Node);
         if K not in CLASS_ALL_SOURCE then
            return;
         end if;
         if K = DN_INSTANTIATION then
            declare
               GN : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, Node)));
            begin
               if not Is_Void_Tree (GN) and then KIND (GN) = DN_GENERIC_ID then
                  declare
                     Cur  : TREE := GN;
                     Root : TREE := GN;
                  begin
                     for Hop in 1 .. 64 loop
                        exit when Is_Void_Tree (Cur) or else KIND (Cur) not in CLASS_SOURCE_NAME;
                        declare
                           Reg : constant TREE := D (XD_REGION, Cur);
                        begin
                           exit when Is_Void_Tree (Reg) or else KIND (Reg) not in CLASS_SOURCE_NAME;
                           declare
                              RN : constant String := Lower_Name (Sym_Name (Reg));
                           begin
                              exit when RN = "standard" or else RN = "_standrd";
                           end;
                           Root := Reg;
                           Cur  := Reg;
                        end;
                     end loop;
                     declare
                        RL : constant String := Lower_Name (Sym_Name (Root));
                     begin
                        -- Exclude self root so a package instantiating its own local generic doesn't self-obsolete!
                        if RL /= Self_Root and then not Is_Std_Unit (RL) then
                           Append_CSV_Unique (Out_CSV, RL);
                        end if;
                     end;
                  end;
               end if;
            end;
         end if;
         if ARITY (Node) = ARBITRARY then
            declare
               L  : SEQ_TYPE := LIST (Node);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  Collect_Insts (It, Out_CSV, Self_Root, Depth + 1);
               end loop;
            end;
         else
            for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
               Collect_Insts (DABS (I, Node), Out_CSV, Self_Root, Depth + 1);
            end loop;
         end if;
      end Collect_Insts;
   begin
      while not IS_EMPTY (CL) loop
         POP (CL, CU);
         CU_Idx := CU_Idx + 1;
         declare
            Raw_AD       : constant TREE := D (AS_ALL_DECL, CU);
            UK           : Unit_Kind := UK_Unknown;
            UName        : Unbounded_String;
            Parent_Str   : Unbounded_String;
            Is_Gen       : Boolean := False;
            Req_Body     : Boolean := False;
            Is_Main_Cand : Boolean := False;
            Has_Tasks    : Boolean := False;
            Withs_CSV    : Unbounded_String;
            Elabs_CSV    : Unbounded_String;
            Stubs_CSV    : Unbounded_String;
            Insts_CSV    : Unbounded_String;
            Unit_Obj     : constant String :=
              A83_Strings.Sel_Str (Per_CU_Obj, Obj_Base & "__cu" & Pir_Emit.Img (CU_Idx) & ".o", Obj_Path);
         begin
            if not Is_Void_Tree (Raw_AD) then
               Collect_Context_From_CU (CU, Withs_CSV, Elabs_CSV);
               case KIND (Raw_AD) is
                  when DN_SUBUNIT =>
                     declare
                        SB : constant TREE := D (AS_SUBUNIT_BODY, Raw_AD);
                     begin
                        if not Is_Void_Tree (SB) then
                           UK         := UK_Subunit;
                           Parent_Str := To_Unbounded_String (Selected_Name_Chain (D (AS_NAME, Raw_AD), "."));
                           UName      := To_Unbounded_String (Lower_Name (Sym_Name (D (AS_SOURCE_NAME, SB))));
                           if (KIND (SB) = DN_SUBPROGRAM_BODY or else KIND (SB) = DN_PACKAGE_BODY or else KIND (SB) = DN_TASK_BODY) then
                              Collect_Stubs_From_Block (D (AS_BODY, SB), Stubs_CSV);
                           end if;
                        end if;
                     end;

                  when DN_GENERIC_DECL =>
                     declare
                        Hdr : constant TREE := D (AS_HEADER, Raw_AD);
                        GID : constant TREE := D (AS_SOURCE_NAME, Raw_AD);
                     begin
                        UName  := To_Unbounded_String (Lower_Name (Sym_Name (GID)));
                        Is_Gen := True;
                        if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC then
                           UK       := UK_Pkg_Spec;
                           Req_Body := Pkg_Spec_Requires_Body (Hdr);
                        elsif not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_FUNCTION_SPEC then
                           UK       := UK_Func_Spec;
                           Req_Body := True;
                        else
                           UK       := UK_Proc_Spec;
                           Req_Body := True;
                        end if;
                     end;

                  when DN_PACKAGE_DECL =>
                     declare
                        PID  : constant TREE := D (AS_SOURCE_NAME, Raw_AD);
                        UK_N : constant TREE := D (AS_UNIT_KIND, Raw_AD);
                        Hdr  : constant TREE := D (AS_HEADER, Raw_AD);
                     begin
                        UName := To_Unbounded_String (Lower_Name (Sym_Name (PID)));
                        if not Is_Void_Tree (UK_N) and then KIND (UK_N) = DN_INSTANTIATION then
                           UK        := UK_Pkg_Inst;
                           Has_Tasks := Pkg_Spec_Has_Tasks (D (SM_SPEC, Canonical_Def (PID)));
                        elsif not Is_Void_Tree (UK_N) and then KIND (UK_N) = DN_RENAMES_UNIT then
                           UK := UK_Pkg_Ren;
                        else
                           UK        := UK_Pkg_Spec;
                           Req_Body  := Pkg_Spec_Requires_Body (Hdr);
                           Has_Tasks := Pkg_Spec_Has_Tasks (Hdr);
                        end if;
                     end;

                  when DN_PACKAGE_BODY =>
                     declare
                        PID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Raw_AD));
                     begin
                        UName  := To_Unbounded_String (Lower_Name (Sym_Name (PID)));
                        UK     := UK_Pkg_Body;
                        Is_Gen := (KIND (PID) = DN_GENERIC_ID);
                        Collect_Stubs_From_Block (D (AS_BODY, Raw_AD), Stubs_CSV);
                     end;

                  when DN_SUBPROG_ENTRY_DECL =>
                     declare
                        SID     : constant TREE := D (AS_SOURCE_NAME, Raw_AD);
                        Can_SID : constant TREE := Canonical_Def (SID);
                        SID_Sp  : TREE := CONST_VOID;
                        UK_N    : constant TREE := D (AS_UNIT_KIND, Raw_AD);
                        Hdr     : constant TREE := D (AS_HEADER, Raw_AD);
                        Is_Fn   : Boolean;
                     begin
                        if not Is_Void_Tree (Can_SID) and then KIND (Can_SID) in CLASS_SUBPROG_NAME then
                           SID_Sp := D (SM_SPEC, Can_SID);
                        end if;
                        Is_Fn :=
                          (not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_FUNCTION_SPEC)
                          or else (not Is_Void_Tree (Can_SID) and then (KIND (Can_SID) = DN_FUNCTION_ID or else KIND (Can_SID) = DN_OPERATOR_ID))
                          or else (not Is_Void_Tree (SID_Sp) and then KIND (SID_Sp) = DN_FUNCTION_SPEC);
                        UName := To_Unbounded_String (Lower_Name (Sym_Name (SID)));
                        if not Is_Void_Tree (UK_N) and then KIND (UK_N) = DN_INSTANTIATION then
                           if Is_Fn then
                              UK := UK_Func_Inst;
                           else
                              UK := UK_Proc_Inst;
                              if not Is_Void_Tree (SID_Sp) and then KIND (SID_Sp) = DN_PROCEDURE_SPEC
                                and then (Is_Void_Tree (D (AS_PARAM_S, SID_Sp))
                                          or else IS_EMPTY (LIST (D (AS_PARAM_S, SID_Sp))))
                              then
                                 Is_Main_Cand := True;
                              end if;
                           end if;
                        elsif not Is_Void_Tree (UK_N) and then KIND (UK_N) = DN_RENAMES_UNIT then
                           if Is_Fn then
                              UK := UK_Func_Ren;
                           else
                              UK := UK_Proc_Ren;
                           end if;
                        else
                           if Is_Fn then
                              UK := UK_Func_Spec;
                           else
                              UK := UK_Proc_Spec;
                           end if;
                           Req_Body := not (not Is_Void_Tree (Can_SID)
                                            and then KIND (Can_SID) in CLASS_SUBPROG_NAME
                                            and then not Is_Void_Tree (D (SM_INTERFACE, Can_SID)));
                        end if;
                     end;

                  when DN_SUBPROGRAM_BODY =>
                     declare
                        SID   : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Raw_AD));
                        Hdr   : constant TREE := D (AS_HEADER, Raw_AD);
                        Is_Fn : constant Boolean :=
                          not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_FUNCTION_SPEC;
                     begin
                        UName  := To_Unbounded_String (Lower_Name (Sym_Name (SID)));
                        if Is_Fn then
                           UK := UK_Func_Body;
                        else
                           UK := UK_Proc_Body;
                        end if;
                        Is_Gen := (KIND (SID) = DN_GENERIC_ID);
                        if not Is_Gen and then not Is_Fn and then not Is_Void_Tree (Hdr)
                          and then KIND (Hdr) = DN_PROCEDURE_SPEC
                          and then (Is_Void_Tree (D (AS_PARAM_S, Hdr))
                                    or else IS_EMPTY (LIST (D (AS_PARAM_S, Hdr))))
                        then
                           Is_Main_Cand := True;
                        end if;
                        Collect_Stubs_From_Block (D (AS_BODY, Raw_AD), Stubs_CSV);
                     end;

                  when others =>
                     null;
               end case;

               if UK /= UK_Unknown and then Length (UName) > 0 then
                  declare
                     Self_Root : Unbounded_String;
                  begin
                     if UK = UK_Subunit then
                        Self_Root := To_Unbounded_String (Root_Of_Parent (To_String (Parent_Str)));
                     else
                        Self_Root := UName;
                     end if;
                     Collect_Insts (Raw_AD, Insts_CSV, To_String (Self_Root));
                  end;
                  for CI in Unit_Obj'Range loop
                     if Unit_Obj (CI) = '|' or else Unit_Obj (CI) = ASCII.LF or else Unit_Obj (CI) = ASCII.CR then
                        raise Constraint_Error;
                     end if;
                  end loop;
                  -- H25 / A83-08-04: CUs compiled together share Seq unless a unit replaces an
                  -- earlier library unit in the same namespace slot (SPEC/BODY/SUB) in the same file.
                  declare
                     Is_S : constant Boolean := UK in UK_Pkg_Spec .. UK_Func_Inst;
                     BK   : Unbounded_String;
                  begin
                     if UK = UK_Subunit then
                        BK := To_Unbounded_String ("SUB:" & To_String (Parent_Str) & "." & To_String (UName));
                     elsif Is_S then
                        BK := To_Unbounded_String ("SPEC:" & To_String (UName));
                     else
                        BK := To_Unbounded_String ("BODY:" & To_String (UName));
                     end if;
                     if USet.Contains (Seen_Batch_K, BK) or else (Is_S and then USet.Contains (Seen_Bodies, UName)) then
                        Seq := Seq + 1;
                        USet.Clear (Seen_Batch_K);
                        USet.Clear (Seen_Bodies);
                     end if;
                     USet.Include (Seen_Batch_K, BK);
                     if Is_Body_Kind (UK) then
                        USet.Include (Seen_Bodies, UName);
                     end if;
                  end;
                  Str_Vecs.Append (Lines_Out, To_Unbounded_String
                    ("U|" & Pir_Emit.Img (Seq) &
                     "|" & Kind_Image (UK) &
                     "|" & To_String (UName) &
                     "|" & To_String (Parent_Str) &
                     "|" & A83_Strings.Sel_Str (Is_Gen, "1", "0") &
                     "|" & A83_Strings.Sel_Str (Req_Body, "1", "0") &
                     "|" & A83_Strings.Sel_Str (Is_Main_Cand, "1", "0") &
                     "|" & A83_Strings.Sel_Str (Has_Tasks, "1", "0") &
                     "|" & Unit_Obj &
                     "|" & To_String (Withs_CSV) &
                     "|" & To_String (Elabs_CSV) &
                     "|" & To_String (Stubs_CSV) &
                     "|" & To_String (Insts_CSV)));
               end if;
            end if;
         end;
      end loop;
   end Extract_Comp_Unit_Lines;

   procedure Record_Compilation_Units
     (Comp_Node  : TREE;
      Obj_Path   : String;
      Lib_Dir    : String := "ADA__LIB";
      Per_CU_Obj : Boolean := False)
   is
      Idx_Path : constant String := Lib_Dir & "/UNITS.IDX";
      Lines    : Str_Vecs.Vector;
      Max_Seq  : Natural := 0;
      Idx_Buf  : Unbounded_String := Null_Unbounded_String;
      NL       : constant Character := ASCII.LF;
   begin
      if not A83_OS.Exists (Lib_Dir) then
         A83_OS.Create_Path (Lib_Dir);
      end if;
      Read_Existing_Index (Idx_Path, Lines, Max_Seq);
      Extract_Comp_Unit_Lines (Comp_Node, Obj_Path, Per_CU_Obj, Max_Seq + 1, Lines);
      for LI in 0 .. Str_Vecs.Last_Index (Lines) loop
         Append (Idx_Buf, Str_Vecs.Element (Lines, Natural (LI)));
         Append (Idx_Buf, NL);
      end loop;
      A83_OS.Write_File (Idx_Path, To_String (Idx_Buf));
   end Record_Compilation_Units;

   -- =========================================================================
   -- Library Binder Helpers (LRM 10.3 & 10.5)
   -- =========================================================================

   procedure Split_CSV (S : String; V : in out Str_Vecs.Vector) is
      Pos : Positive := S'First;
   begin
      Str_Vecs.Clear (V);
      if S'Length = 0 then
         return;
      end if;
      while Pos <= S'Last loop
         declare
            C : constant Natural := A83_Strings.Index (S, ",", From => Pos);
            E : Natural;
         begin
            if C > 0 then
               E := C - 1;
            else
               E := S'Last;
            end if;
            declare
               T : constant String := A83_Strings.Trim (S (Pos .. E));
            begin
               if T'Length > 0 then
                  Str_Vecs.Append (V, To_Unbounded_String (T));
               end if;
            end;
            exit when C = 0;
            Pos := C + 1;
         end;
      end loop;
   end Split_CSV;

   procedure Fail_Msg (Msg : String) is
   begin
      A83_OS.Put_Err_Line (Msg);
   end Fail_Msg;

   function Is_Reachable (S : Binder_State; UN : Unbounded_String) return Boolean is
   begin
      return (not S.Use_Reachable) or else USet.Contains (S.Reachable, UN);
   end Is_Reachable;

   function Is_Active_Unit (S : Binder_State; U : Unit_Rec) return Boolean is
   begin
      if U.Kind = UK_Subunit then
         declare
            SK : constant Unbounded_String :=
              To_Unbounded_String (To_String (U.Parent) & "." & To_String (U.Name));
         begin
            return Unit_Maps.Contains (S.Subunits, SK) and then Unit_Maps.Element (S.Subunits, SK).Seq = U.Seq;
         end;
      elsif Is_Spec_Kind (U.Kind) then
         return Unit_Maps.Contains (S.Specs, U.Name) and then Unit_Maps.Element (S.Specs, U.Name).Seq = U.Seq;
      elsif Is_Body_Kind (U.Kind) then
         return Unit_Maps.Contains (S.Bodies, U.Name) and then Unit_Maps.Element (S.Bodies, U.Name).Seq = U.Seq;
      end if;
      return False;
   end Is_Active_Unit;

   function Is_Std (S : Binder_State; Name_Low : String) return Boolean is
      UN : constant Unbounded_String := To_Unbounded_String (Name_Low);
   begin
      return Is_Std_Unit (Name_Low, S.User_Has_Std,
        User_Has_Unit => Unit_Maps.Contains (S.Specs, UN) or else Unit_Maps.Contains (S.Bodies, UN));
   end Is_Std;

   function Spec_Body_Compatible (SP, BD : Unit_Rec) return Boolean is
   begin
      return SP.Is_Gen = BD.Is_Gen
        and then not ((SP.Kind = UK_Proc_Spec or else SP.Kind = UK_Func_Spec) and then not SP.Req_Body)
        and then Spec_Body_Match (SP.Kind, BD.Kind);
   end Spec_Body_Compatible;

   procedure Clear_Unit_Gen_Times (S : in out Binder_State; Name : Unbounded_String) is
   begin
      Seq_Maps.Exclude (S.Gen_Body_Time, Name);
      Seq_Maps.Exclude (S.Gen_Sub_Time, Name);
   end Clear_Unit_Gen_Times;

   function EKey (Is_B : Boolean; N : String) return Unbounded_String is
   begin
      return To_Unbounded_String (A83_Strings.Sel_Str (Is_B, "B:", "S:") & N);
   end EKey;

   -- =========================================================================
   -- Phase 1: Load UNITS.IDX, Deduplicate Superseding Units, Prune Orphans
   -- =========================================================================

   procedure Load_Lines_Into_State
     (S         : in out Binder_State;
      Lines     : Str_Vecs.Vector;
      Idx_Label : String;
      OK        : out Boolean)
   is
   begin
      OK := False;
      begin
         for LI in 0 .. Str_Vecs.Last_Index (Lines) loop
            declare
               Line : constant String := To_String (Str_Vecs.Element (Lines, Natural (LI)));
               Last : constant Natural := Line'Last;
            begin
               if Line'Length = 0 then
                  null;
               elsif Line'Length < 3 or else Line (Line'First .. Line'First + 1) /= "U|" then
                  Fail_Msg ("binder error: malformed library index line in " & Idx_Label);
                  return;
               else
                  declare
                     Fields   : array (1 .. 14) of Unbounded_String;
                     FIdx     : Natural := 1;
                     Pipe_Cnt : Natural := 0;
                     Pos      : Positive := Line'First;
                     U        : Unit_Rec;
                     Parsed_K : Unit_Kind;
                  begin
                     while Pos <= Last and then FIdx <= 14 loop
                        declare
                           Sep   : Natural := 0;
                           End_P : Natural;
                        begin
                           if FIdx < 14 then
                              Sep := A83_Strings.Index (Line, "|", From => Pos);
                           end if;
                           if Sep > 0 then
                              End_P := Sep - 1;
                           else
                              End_P := Last;
                           end if;
                           Fields (FIdx) := To_Unbounded_String (Line (Pos .. End_P));
                           FIdx := FIdx + 1;
                           exit when Sep = 0;
                           Pipe_Cnt := Pipe_Cnt + 1;
                           Pos := Sep + 1;
                        end;
                     end loop;

                     Parsed_K := Parse_Kind (To_String (Fields (3)));
                     if Pipe_Cnt < 13
                       or else Length (Fields (2)) = 0
                       or else Length (Fields (4)) = 0
                       or else Parsed_K = UK_Unknown
                     then
                        Fail_Msg ("binder error: malformed or truncated library index record in " & Idx_Label);
                        return;
                     end if;

                     U.Seq          := Natural'Value (To_String (Fields (2)));
                     U.Kind         := Parsed_K;
                     U.Name         := Fields (4);
                     U.Parent       := Fields (5);
                     U.Is_Gen       := (To_String (Fields (6)) = "1");
                     U.Req_Body     := (To_String (Fields (7)) = "1");
                     U.Is_Main_Cand := (To_String (Fields (8)) = "1");
                     U.Has_Tasks    := (To_String (Fields (9)) = "1");
                     U.Obj_Path     := Fields (10);
                     Split_CSV (To_String (Fields (11)), U.Withs);
                     Split_CSV (To_String (Fields (12)), U.Elabs);
                     Split_CSV (To_String (Fields (13)), U.Stubs);
                     Split_CSV (To_String (Fields (14)), U.Insts);
                     Unit_Vecs.Append (S.All_Units, U);

                     if U.Kind = UK_Subunit then
                        Unit_Maps.Include (S.Subunits, To_Unbounded_String (To_String (U.Parent) & "." & To_String (U.Name)), U);
                        Seq_Maps.Include (S.Gen_Sub_Time, To_Unbounded_String (Root_Of_Parent (To_String (U.Parent))), U.Seq);
                     elsif Is_Spec_Kind (U.Kind) then
                        if Unit_Maps.Contains (S.Bodies, U.Name)
                          and then not Spec_Body_Compatible (U, Unit_Maps.Element (S.Bodies, U.Name))
                        then
                           Unit_Maps.Delete (S.Bodies, U.Name);
                           Clear_Unit_Gen_Times (S, U.Name);
                        end if;
                        Unit_Maps.Include (S.Specs, U.Name, U);
                     elsif Is_Body_Kind (U.Kind) then
                        if (U.Kind = UK_Proc_Body or else U.Kind = UK_Func_Body)
                          and then Unit_Maps.Contains (S.Specs, U.Name)
                          and then not Spec_Body_Compatible (Unit_Maps.Element (S.Specs, U.Name), U)
                        then
                           Unit_Maps.Delete (S.Specs, U.Name);
                           Clear_Unit_Gen_Times (S, U.Name);
                        end if;
                        if U.Is_Gen or else U.Kind = UK_Pkg_Body then
                           -- A generic or package body (which may contain nested generics) is tracked for Insts checks
                           Seq_Maps.Include (S.Gen_Body_Time, U.Name, U.Seq);
                        end if;
                        Unit_Maps.Include (S.Bodies, U.Name, U);
                     end if;
                  end;
               end if;
            end;
         end loop;
      exception
         when others =>
            Fail_Msg ("binder error: failed to parse library index: " & Idx_Label);
            return;
      end;

      S.User_Has_Std := Unit_Maps.Contains (S.Specs, To_Unbounded_String ("standard"))
        or else Unit_Maps.Contains (S.Bodies, To_Unbounded_String ("standard"));

      -- Build Spec_Time map (LRM 10.3(5)) before pruning obsolete optional bodies
      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Specs);
      begin
         while Unit_Maps.Has_Element (C) loop
            Seq_Maps.Include (S.Spec_Time, Unit_Maps.Key (C), Unit_Maps.Element (C).Seq);
            Unit_Maps.Next (C);
         end loop;
      end;
      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
      begin
         while Unit_Maps.Has_Element (C) loop
            declare
               UN : constant Unbounded_String := Unit_Maps.Key (C);
               BD : constant Unit_Rec := Unit_Maps.Element (C);
            begin
               if not Unit_Maps.Contains (S.Specs, UN) and then (BD.Kind = UK_Proc_Body or else BD.Kind = UK_Func_Body) then
                  Seq_Maps.Include (S.Spec_Time, UN, BD.Seq);
               end if;
            end;
            Unit_Maps.Next (C);
         end loop;
      end;

      -- Prune obsolete OPTIONAL package bodies (LRM 10.3(5) / ca3006d) so their stale Withs/Stubs/Elabs
      -- do not pollute Reachable, validation, cycle detection, or live_objs.txt!
      declare
         To_Drop : Str_Vecs.Vector;
      begin
         declare
            C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
         begin
            while Unit_Maps.Has_Element (C) loop
               declare
                  UN : constant Unbounded_String := Unit_Maps.Key (C);
                  BD : constant Unit_Rec := Unit_Maps.Element (C);
               begin
                  if BD.Kind = UK_Pkg_Body
                    and then Unit_Maps.Contains (S.Specs, UN)
                    and then not Unit_Maps.Element (S.Specs, UN).Req_Body
                  then
                     declare
                        Obs     : Boolean := (Unit_Maps.Element (S.Specs, UN).Seq > BD.Seq);
                        Obs_Seq : Natural := Unit_Maps.Element (S.Specs, UN).Seq;
                     begin
                        for WI in 0 .. Str_Vecs.Last_Index (BD.Withs) loop
                           declare
                              W : constant Unbounded_String := Str_Vecs.Element (BD.Withs, Natural (WI));
                           begin
                              if Seq_Maps.Contains (S.Spec_Time, W) and then Seq_Maps.Element (S.Spec_Time, W) > BD.Seq then
                                 Obs := True;
                                 if Seq_Maps.Element (S.Spec_Time, W) > Obs_Seq then
                                    Obs_Seq := Seq_Maps.Element (S.Spec_Time, W);
                                 end if;
                              end if;
                           end;
                        end loop;
                        if Obs then
                           Str_Vecs.Append (To_Drop, UN);
                           -- A83-08-03 (RM83 10.3(5)): Propagate obsolescence of optional generic
                           -- package body to dependent instantiators via Gen_Body_Time!
                           if BD.Is_Gen or else Unit_Maps.Element (S.Specs, UN).Is_Gen then
                              if not Seq_Maps.Contains (S.Gen_Body_Time, UN)
                                or else Obs_Seq > Seq_Maps.Element (S.Gen_Body_Time, UN)
                              then
                                 Seq_Maps.Include (S.Gen_Body_Time, UN, Obs_Seq);
                              end if;
                           end if;
                        end if;
                     end;
                  end if;
               end;
               Unit_Maps.Next (C);
            end loop;
         end;
         for DI in 0 .. Str_Vecs.Last_Index (To_Drop) loop
            Unit_Maps.Delete (S.Bodies, Str_Vecs.Element (To_Drop, Natural (DI)));
         end loop;
      end;

      -- Prune truly orphaned subunits via fixed-point BFS from live root bodies
      declare
         Live_Stub_Keys : USet.Set;
         Live_Subs      : USet.Set;
         Sub_Drop       : Str_Vecs.Vector;
         Changed        : Boolean := True;
      begin
         declare
            C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
         begin
            while Unit_Maps.Has_Element (C) loop
            declare
               PN : constant String := To_String (Unit_Maps.Key (C));
               BD : constant Unit_Rec := Unit_Maps.Element (C);
            begin
               for SI in 0 .. Str_Vecs.Last_Index (BD.Stubs) loop
                  USet.Include (Live_Stub_Keys,
                    To_Unbounded_String (PN & "." & To_String (Str_Vecs.Element (BD.Stubs, Natural (SI)))));
               end loop;
            end;
                        Unit_Maps.Next (C);
            end loop;
         end;
         while Changed loop
            Changed := False;
            declare
               C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
            begin
               while Unit_Maps.Has_Element (C) loop
               declare
                  SK : constant Unbounded_String := Unit_Maps.Key (C);
                  SU : constant Unit_Rec := Unit_Maps.Element (C);
               begin
                  if USet.Contains (Live_Stub_Keys, SK) and then not USet.Contains (Live_Subs, SK) then
                     USet.Include (Live_Subs, SK);
                     Changed := True;
                     declare
                        PN : constant String := To_String (SU.Parent) & "." & To_String (SU.Name);
                     begin
                        for SI in 0 .. Str_Vecs.Last_Index (SU.Stubs) loop
                           USet.Include (Live_Stub_Keys,
                             To_Unbounded_String (PN & "." & To_String (Str_Vecs.Element (SU.Stubs, Natural (SI)))));
                        end loop;
                     end;
                  end if;
               end;
                              Unit_Maps.Next (C);
               end loop;
            end;
         end loop;
         declare
            C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
         begin
            while Unit_Maps.Has_Element (C) loop
            if not USet.Contains (Live_Subs, Unit_Maps.Key (C)) then
               Str_Vecs.Append (Sub_Drop, Unit_Maps.Key (C));
            end if;
                        Unit_Maps.Next (C);
            end loop;
         end;
         for DI in 0 .. Str_Vecs.Last_Index (Sub_Drop) loop
            Unit_Maps.Delete (S.Subunits, Str_Vecs.Element (Sub_Drop, Natural (DI)));
         end loop;
         -- Rebuild Gen_Sub_Time from live subunits only so orphaned subunits never cause false obsolescence
         Seq_Maps.Clear (S.Gen_Sub_Time);
         declare
            C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
         begin
            while Unit_Maps.Has_Element (C) loop
            declare
               SU : constant Unit_Rec := Unit_Maps.Element (C);
               PR : constant Unbounded_String := To_Unbounded_String (Root_Of_Parent (To_String (SU.Parent)));
            begin
               if not Seq_Maps.Contains (S.Gen_Sub_Time, PR) or else SU.Seq > Seq_Maps.Element (S.Gen_Sub_Time, PR) then
                  Seq_Maps.Include (S.Gen_Sub_Time, PR, SU.Seq);
               end if;
            end;
                        Unit_Maps.Next (C);
            end loop;
         end;
      end;

      OK := True;
   end Load_Lines_Into_State;

   procedure Load_And_Deduplicate_Units
     (S        : in out Binder_State;
      Idx_Path : String;
      OK       : out Boolean)
   is
      F     : Text_IO.File_Type;
      Lines : Str_Vecs.Vector;
   begin
      OK := False;
      if not A83_OS.Exists (Idx_Path) then
         Fail_Msg ("binder error: library index not found: " & Idx_Path);
         return;
      end if;
      begin
         Text_IO.Open (F, Text_IO.In_File, Idx_Path);
         while not Text_IO.End_Of_File (F) loop
            Str_Vecs.Append (Lines, To_Unbounded_String (Read_Line (F)));
         end loop;
         Text_IO.Close (F);
      exception
         when others =>
            if Text_IO.Is_Open (F) then
               Text_IO.Close (F);
            end if;
            Fail_Msg ("binder error: failed to read library index: " & Idx_Path);
            return;
      end;
      Load_Lines_Into_State (S, Lines, Idx_Path, OK);
   end Load_And_Deduplicate_Units;

   -- =========================================================================
   -- Phase 2: Main Unit Selection, Validation & Reachable Closure
   -- =========================================================================

   procedure Resolve_Main_And_Reachable
     (S          : in out Binder_State;
      Main_Unit  : String;
      Main_Obj   : String;
      Check_Only : Boolean;
      OK         : out Boolean)
   is
   begin
      OK := False;
      S.Chosen_Main := To_Unbounded_String (Lower_Name (Main_Unit));

      -- Auto-select main procedure if not specified: prefer active candidate from Main_Obj, else latest active candidate
      if Length (S.Chosen_Main) = 0 and then Main_Obj'Length > 0 then
         for UI in 0 .. Unit_Vecs.Last_Index (S.All_Units) loop
            declare
               U : constant Unit_Rec := Unit_Vecs.Element (S.All_Units, Natural (UI));
            begin
               if U.Is_Main_Cand and then Is_Active_Unit (S, U) and then To_String (U.Obj_Path) = Main_Obj then
                  S.Chosen_Main := U.Name;
               end if;
            end;
         end loop;
      end if;
      if Length (S.Chosen_Main) = 0 then
         for UI in 0 .. Unit_Vecs.Last_Index (S.All_Units) loop
            declare
               U : constant Unit_Rec := Unit_Vecs.Element (S.All_Units, Natural (UI));
            begin
               if U.Is_Main_Cand and then Is_Active_Unit (S, U) then
                  S.Chosen_Main := U.Name;
               end if;
            end;
         end loop;
      end if;

      -- LRM 10.1(8): validate explicitly requested main unit
      if Main_Unit'Length > 0 then
         if Check_Only then
            if not Unit_Maps.Contains (S.Specs, S.Chosen_Main) and then not Unit_Maps.Contains (S.Bodies, S.Chosen_Main) then
               Fail_Msg ("binder error: unit '" & To_String (S.Chosen_Main) & "' not found in library");
               return;
            end if;
         else
            declare
               Main_Ok : constant Boolean :=
                 (Unit_Maps.Contains (S.Bodies, S.Chosen_Main) and then Unit_Maps.Element (S.Bodies, S.Chosen_Main).Is_Main_Cand)
                 or else (Unit_Maps.Contains (S.Specs, S.Chosen_Main) and then Unit_Maps.Element (S.Specs, S.Chosen_Main).Is_Main_Cand);
            begin
               if not Main_Ok then
                  Fail_Msg ("binder error: '" & To_String (S.Chosen_Main) & "' is not a valid main library procedure");
                  return;
               end if;
            end;
         end if;
      end if;

      -- Compute transitive closure Reachable from Chosen_Main (LRM 10.1(8), 10.5(2))
      if Length (S.Chosen_Main) > 0 then
         declare
            Queue : Str_Vecs.Vector;
            QIdx  : Natural := 0;
            procedure Enqueue (UN : Unbounded_String) is
            begin
               if Length (UN) > 0 and then not USet.Contains (S.Reachable, UN) then
                  USet.Include (S.Reachable, UN);
                  Str_Vecs.Append (Queue, UN);
               end if;
            end Enqueue;
            procedure Enqueue_Deps (U : Unit_Rec) is
            begin
               for WI in 0 .. Str_Vecs.Last_Index (U.Withs) loop
                  Enqueue (Str_Vecs.Element (U.Withs, Natural (WI)));
               end loop;
               for EI in 0 .. Str_Vecs.Last_Index (U.Elabs) loop
                  Enqueue (Str_Vecs.Element (U.Elabs, Natural (EI)));
               end loop;
            end Enqueue_Deps;
         begin
            S.Use_Reachable := True;
            Enqueue (S.Chosen_Main);
            while QIdx < Natural (Str_Vecs.Length (Queue)) loop
               declare
                  Cur   : constant Unbounded_String := Str_Vecs.Element (Queue, QIdx);
                  Cur_S : constant String := To_String (Cur);
               begin
                  QIdx := QIdx + 1;
                  if Unit_Maps.Contains (S.Specs, Cur) then
                     Enqueue_Deps (Unit_Maps.Element (S.Specs, Cur));
                  end if;
                  if Unit_Maps.Contains (S.Bodies, Cur) then
                     Enqueue_Deps (Unit_Maps.Element (S.Bodies, Cur));
                  end if;
                  declare
                     SC : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
                  begin
                     while Unit_Maps.Has_Element (SC) loop
                     declare
                        SU : constant Unit_Rec := Unit_Maps.Element (SC);
                     begin
                        if Root_Of_Parent (To_String (SU.Parent)) = Cur_S then
                           Enqueue_Deps (SU);
                        end if;
                     end;
                                          Unit_Maps.Next (SC);
                     end loop;
                  end;
               end;
            end loop;
         end;
      end if;

      OK := True;
   end Resolve_Main_And_Reachable;

   -- =========================================================================
   -- Phase 3: LRM 10.3 Consistency & Staleness Validation
   -- =========================================================================

   procedure Validate_Consistency
     (S  : Binder_State;
      OK : out Boolean)
   is
      function Check_Unit_Obsolescence
        (U            : Unit_Rec;
         Label        : String;
         Self_Unit    : String;
         Is_Inst_Unit : Boolean) return Boolean
      is
      begin
         for WI in 0 .. Str_Vecs.Last_Index (U.Withs) loop
            declare
               W : constant Unbounded_String := Str_Vecs.Element (U.Withs, Natural (WI));
            begin
               if Seq_Maps.Contains (S.Spec_Time, W) and then Seq_Maps.Element (S.Spec_Time, W) > U.Seq then
                  Fail_Msg ("binder error: " & Label & " is obsolete (withed unit '" & To_String (W) & "' was recompiled)");
                  return False;
               end if;
               if Unit_Maps.Contains (S.Specs, W) and then Unit_Maps.Element (S.Specs, W).Is_Gen
                 and then Seq_Maps.Contains (S.Gen_Body_Time, W) and then Seq_Maps.Element (S.Gen_Body_Time, W) > U.Seq
                 and then Is_Inst_Unit
               then
                  Fail_Msg ("binder error: " & Label & " is obsolete (generic body '" & To_String (W) & "' was recompiled)");
                  return False;
               end if;
            end;
         end loop;
         for GI in 0 .. Str_Vecs.Last_Index (U.Insts) loop
            declare
               G : constant Unbounded_String := Str_Vecs.Element (U.Insts, Natural (GI));
            begin
               if To_String (G) /= Self_Unit then
                  if Seq_Maps.Contains (S.Gen_Body_Time, G) and then Seq_Maps.Element (S.Gen_Body_Time, G) > U.Seq then
                     Fail_Msg ("binder error: " & Label & " is obsolete (instantiated generic body '" & To_String (G) & "' was compiled/recompiled)");
                     return False;
                  end if;
                  if Seq_Maps.Contains (S.Gen_Sub_Time, G) and then Seq_Maps.Element (S.Gen_Sub_Time, G) > U.Seq then
                     Fail_Msg ("binder error: " & Label & " is obsolete (subunit of instantiated generic '" & To_String (G) & "' was compiled/recompiled)");
                     return False;
                  end if;
               end if;
            end;
         end loop;
         return True;
      end Check_Unit_Obsolescence;

      function Check_Stubs (Info : Unit_Rec; Parent_Name : String) return Boolean is
      begin
         for SI in 0 .. Str_Vecs.Last_Index (Info.Stubs) loop
            declare
               ST_Str   : constant String := To_String (Str_Vecs.Element (Info.Stubs, Natural (SI)));
               Full_Key : constant Unbounded_String := To_Unbounded_String (Parent_Name & "." & ST_Str);
            begin
               if not Unit_Maps.Contains (S.Subunits, Full_Key) then
                  Fail_Msg ("binder error: missing separate subunit '" & ST_Str & "' of '" & Parent_Name & "'");
                  return False;
               elsif Unit_Maps.Element (S.Subunits, Full_Key).Seq < Info.Seq then
                  Fail_Msg ("binder error: obsolete separate subunit '" & ST_Str & "' of '" & Parent_Name & "'");
                  return False;
               end if;
            end;
         end loop;
         return True;
      end Check_Stubs;
   begin
      OK := False;

      -- 3a. Missing / obsolete required bodies
      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Specs);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            SP  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) and then not Is_Std (S, UN) and then SP.Req_Body then
               if not Unit_Maps.Contains (S.Bodies, Key) then
                  Fail_Msg ("binder error: missing body for library unit '" & UN & "'");
                  return;
               elsif Unit_Maps.Element (S.Bodies, Key).Seq < SP.Seq then
                  Fail_Msg ("binder error: obsolete body for recompiled unit '" & UN & "'");
                  return;
               end if;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      -- 3b. LRM 10.3(5): obsolete specs, required/subp bodies, and subunits
      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Specs);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            SP  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) and then not Is_Std (S, UN) then
               if not Check_Unit_Obsolescence (SP, "unit '" & UN & "'", UN, Is_Inst_Kind (SP.Kind)) then
                  return;
               end if;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
         begin
            if Is_Reachable (S, Key) and then not Is_Std (S, UN) then
               if not Check_Unit_Obsolescence (Unit_Maps.Element (C), "unit '" & UN & "'", UN, False) then
                  return;
               end if;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            SUB   : constant Unit_Rec := Unit_Maps.Element (C);
            PRoot : constant String := Root_Of_Parent (To_String (SUB.Parent));
         begin
            if Is_Reachable (S, To_Unbounded_String (PRoot)) then
               if not Check_Unit_Obsolescence
                 (SUB, "subunit '" & To_String (SUB.Parent) & "." & To_String (SUB.Name) & "'", PRoot, False)
               then
                  return;
               end if;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      -- 3c. Missing / obsolete separate subunits
      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
      begin
         while Unit_Maps.Has_Element (C) loop
         if Is_Reachable (S, Unit_Maps.Key (C)) then
            if not Check_Stubs (Unit_Maps.Element (C), To_String (Unit_Maps.Key (C))) then
               return;
            end if;
         end if;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            SU    : constant Unit_Rec := Unit_Maps.Element (C);
            PRoot : constant Unbounded_String := To_Unbounded_String (Root_Of_Parent (To_String (SU.Parent)));
         begin
            if Is_Reachable (S, PRoot) then
               if not Check_Stubs (SU, To_String (SU.Parent) & "." & To_String (SU.Name)) then
                  return;
               end if;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      OK := True;
   end Validate_Consistency;

   -- =========================================================================
   -- Phase 4: Build LRM 10.5 Elaboration Graph, Cycle Detection & Topo Sort
   -- =========================================================================

   procedure Build_And_Order_Elab_Graph
     (S              : in out Binder_State;
      Add_Soft_Edges : Boolean;
      Skip_Checks    : Boolean;
      OK             : out Boolean)
   is
      All_Withs   : USet.Set;
      Sorted_Pkgs : Str_Vecs.Vector;
      Sup_Arr     : constant array (1 .. 3) of Unbounded_String :=
        (To_Unbounded_String ("report"),
         To_Unbounded_String ("fcndecl"),
         To_Unbounded_String ("spprt13"));

      procedure Add_Prereq (U_Key, V_Key : Unbounded_String) is
      begin
         -- V_Key must run BEFORE U_Key (edge V -> U)
         if Seq_Maps.Contains (S.EN_Idx, U_Key) and then Seq_Maps.Contains (S.EN_Idx, V_Key) then
            declare
               UI : constant Natural := Seq_Maps.Element (S.EN_Idx, U_Key);
               VI : constant Natural := Seq_Maps.Element (S.EN_Idx, V_Key);
            begin
               if UI = VI then
                  -- P3-5.15: Record self-edges so self-ELABORATE cycles are caught!
                  S.Has_Self_Cycle  := True;
                  S.Self_Cycle_Node := UI;
               else
                  declare
                     EK : constant Unsigned_64 := U64_From_Halves (Unsigned_32 (VI), Unsigned_32 (UI));
                  begin
                     if not Edge_Sets.Contains (S.Edge_Set, EK) then
                        Edge_Sets.Include (S.Edge_Set, EK);
                        declare
                           Row : Nat_Vecs.Vector := Adj_Vecs.Element (S.Succ, VI);
                        begin
                           Nat_Vecs.Append (Row, UI);
                           Adj_Vecs.Replace_Element (S.Succ, VI, Row);
                        end;
                        Nat_Vecs.Replace_Element (S.In_Deg, UI, Nat_Vecs.Element (S.In_Deg, UI) + 1);
                     end if;
                  end;
               end if;
            end;
         end if;
      end Add_Prereq;

      procedure Add_Hard_Unit_Deps (U_Key : Unbounded_String; U : Unit_Rec) is
      begin
         for WI in 0 .. Str_Vecs.Last_Index (U.Withs) loop
            Add_Prereq (U_Key, EKey (False, To_String (Str_Vecs.Element (U.Withs, Natural (WI)))));
         end loop;
         for EI in 0 .. Str_Vecs.Last_Index (U.Elabs) loop
            declare
               ES : constant String := To_String (Str_Vecs.Element (U.Elabs, Natural (EI)));
            begin
               Add_Prereq (U_Key, EKey (False, ES));
               Add_Prereq (U_Key, EKey (True, ES));
            end;
         end loop;
      end Add_Hard_Unit_Deps;

      function Can_Reach (Src_I, Dst_I : Natural; N : Natural) return Boolean is
         Visited : array (0 .. N) of Boolean := (others => False);
         Queue   : Nat_Vecs.Vector;
         Head    : Natural := 0;
      begin
         if Src_I = Dst_I then
            return True;
         end if;
         Visited (Src_I) := True;
         Nat_Vecs.Append (Queue, Src_I);
         while Head < Natural (Nat_Vecs.Length (Queue)) loop
            declare
               Cur : constant Natural := Nat_Vecs.Element (Queue, Head);
               Row : constant Nat_Vecs.Vector := Adj_Vecs.Element (S.Succ, Cur);
            begin
               Head := Head + 1;
               for NI in 0 .. Nat_Vecs.Last_Index (Row) loop
                  declare
                     Nbr : constant Natural := Nat_Vecs.Element (Row, Natural (NI));
                  begin
                     if Nbr = Dst_I then
                        return True;
                     elsif not Visited (Nbr) then
                        Visited (Nbr) := True;
                        Nat_Vecs.Append (Queue, Nbr);
                     end if;
                  end;
               end loop;
            end;
         end loop;
         return False;
      end Can_Reach;

      procedure Add_Soft_Inst_Deps
        (U_Key      : Unbounded_String;
         Owner_Name : String;
         Insts      : Str_Vecs.Vector;
         N          : Natural)
      is
      begin
         for GI in 0 .. Str_Vecs.Last_Index (Insts) loop
            declare
               G_Str : constant String := To_String (Str_Vecs.Element (Insts, Natural (GI)));
            begin
               if G_Str /= Owner_Name then
                  declare
                     V_Key : constant Unbounded_String := EKey (True, G_Str);
                  begin
                     if Seq_Maps.Contains (S.EN_Idx, U_Key) and then Seq_Maps.Contains (S.EN_Idx, V_Key) then
                        declare
                           UI : constant Natural := Seq_Maps.Element (S.EN_Idx, U_Key);
                           VI : constant Natural := Seq_Maps.Element (S.EN_Idx, V_Key);
                        begin
                           if UI /= VI and then not Can_Reach (UI, VI, N) then
                              Add_Prereq (U_Key, V_Key);
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Add_Soft_Inst_Deps;

      function Prio_Less (A, B : Natural) return Boolean is
         NA : constant ENode := ENode_Vecs.Element (S.ENodes, A);
         NB : constant ENode := ENode_Vecs.Element (S.ENodes, B);
         SA : constant String := To_String (NA.Name);
         SB : constant String := To_String (NB.Name);
         RA : Natural;
         RB : Natural;
      begin
         if not Unit_Maps.Contains (S.Specs, NA.Name) and then not Unit_Maps.Contains (S.Bodies, NA.Name)
           and then SA = "report"
         then
            RA := 0;
         elsif not Unit_Maps.Contains (S.Specs, NA.Name) and then not Unit_Maps.Contains (S.Bodies, NA.Name)
           and then Is_Support_Pkg (SA)
         then
            RA := 1;
         elsif NA.Is_Gen then
            RA := 2;
         else
            RA := 3;
         end if;
         if not Unit_Maps.Contains (S.Specs, NB.Name) and then not Unit_Maps.Contains (S.Bodies, NB.Name)
           and then SB = "report"
         then
            RB := 0;
         elsif not Unit_Maps.Contains (S.Specs, NB.Name) and then not Unit_Maps.Contains (S.Bodies, NB.Name)
           and then Is_Support_Pkg (SB)
         then
            RB := 1;
         elsif NB.Is_Gen then
            RB := 2;
         else
            RB := 3;
         end if;
         if RA /= RB then return RA < RB; end if;
         if NA.Is_Body /= NB.Is_Body then return not NA.Is_Body; end if;
         return SA < SB;
      end Prio_Less;
   begin
      OK := False;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Specs);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            SP  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) then
               if not Is_Predefined_Unit (UN, S.User_Has_Std) then
                  USet.Include (S.Graph_Units, Key);
                  if SP.Is_Gen then
                     USet.Include (S.Gen_Units, Key);
                     USet.Include (S.Pkg_Specs, Key);
                  elsif (SP.Kind = UK_Pkg_Spec or else Is_Inst_Kind (SP.Kind)) and then not SP.Is_Gen then
                     USet.Include (S.Pkg_Specs, Key);
                  end if;
               end if;
               for WI in 0 .. Str_Vecs.Last_Index (SP.Withs) loop
                  USet.Include (All_Withs, Str_Vecs.Element (SP.Withs, Natural (WI)));
               end loop;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            BD  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) then
               if not Is_Predefined_Unit (UN, S.User_Has_Std) then
                  USet.Include (S.Graph_Units, Key);
                  USet.Include (S.Graph_Bodies, Key);
                  if BD.Is_Gen then
                     USet.Include (S.Gen_Units, Key);
                     if Unit_Maps.Contains (S.Specs, Key) and then BD.Seq >= Unit_Maps.Element (S.Specs, Key).Seq then
                        USet.Include (S.Pkg_Bodies, Key);
                     end if;
                  elsif BD.Kind = UK_Pkg_Body
                    and then USet.Contains (S.Pkg_Specs, Key)
                    and then Unit_Maps.Contains (S.Specs, Key)
                    and then BD.Seq >= Unit_Maps.Element (S.Specs, Key).Seq
                  then
                     USet.Include (S.Pkg_Bodies, Key);
                  elsif (BD.Kind = UK_Proc_Body or else BD.Kind = UK_Func_Body)
                    and then not BD.Is_Gen
                    and then Unit_Maps.Contains (S.Specs, Key)
                    and then (Unit_Maps.Element (S.Specs, Key).Kind = UK_Proc_Spec or else Unit_Maps.Element (S.Specs, Key).Kind = UK_Func_Spec)
                  then
                     USet.Include (S.Subp_Elab_Units, Key);
                  end if;
               end if;
               for WI in 0 .. Str_Vecs.Last_Index (BD.Withs) loop
                  USet.Include (All_Withs, Str_Vecs.Element (BD.Withs, Natural (WI)));
               end loop;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            SU    : constant Unit_Rec := Unit_Maps.Element (C);
            PRoot : constant Unbounded_String := To_Unbounded_String (Root_Of_Parent (To_String (SU.Parent)));
         begin
            if Is_Reachable (S, PRoot) then
               for WI in 0 .. Str_Vecs.Last_Index (SU.Withs) loop
                  USet.Include (All_Withs, Str_Vecs.Element (SU.Withs, Natural (WI)));
               end loop;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      -- Include external ACVC support packages (REPORT, FCNDECL, SPPRT13) if withed and not user-defined
      for SI in Sup_Arr'Range loop
         declare
            Sup : constant Unbounded_String := Sup_Arr (SI);
         begin
            if USet.Contains (All_Withs, Sup) and then not Unit_Maps.Contains (S.Specs, Sup) and then not Unit_Maps.Contains (S.Bodies, Sup) then
               USet.Include (S.Graph_Units, Sup);
               USet.Include (S.Pkg_Specs, Sup);
               if Support_Pkg_Has_Body (To_String (Sup)) then
                  USet.Include (S.Graph_Bodies, Sup);
                  USet.Include (S.Pkg_Bodies, Sup);
               end if;
            end if;
         end;
      end loop;

      declare
         C : USet.Cursor := USet.First (S.Graph_Units);
      begin
         while USet.Has_Element (C) loop
            Str_Vecs.Append (Sorted_Pkgs, USet.Element (C));
            USet.Next (C);
         end loop;
      end;
      Sort_Str_Vec (Sorted_Pkgs);

      for PI in 0 .. Str_Vecs.Last_Index (Sorted_Pkgs) loop
         declare
            P : constant Unbounded_String := Str_Vecs.Element (Sorted_Pkgs, Natural (PI));
         begin
            Seq_Maps.Insert (S.EN_Idx, EKey (False, To_String (P)), Natural (ENode_Vecs.Length (S.ENodes)));
            ENode_Vecs.Append (S.ENodes, (Is_Body   => False,
                              Emit_Call => USet.Contains (S.Pkg_Specs, P),
                              Is_Gen    => USet.Contains (S.Gen_Units, P),
                              Name      => P));
            if USet.Contains (S.Graph_Bodies, P) then
               Seq_Maps.Insert (S.EN_Idx, EKey (True, To_String (P)), Natural (ENode_Vecs.Length (S.ENodes)));
               ENode_Vecs.Append (S.ENodes, (Is_Body   => True,
                                 Emit_Call => USet.Contains (S.Pkg_Bodies, P),
                                 Is_Gen    => USet.Contains (S.Gen_Units, P),
                                 Name      => P));
            end if;
         end;
      end loop;

      for I in 0 .. Integer (ENode_Vecs.Length (S.ENodes)) - 1 loop
         declare
            Empty_V : Nat_Vecs.Vector;
         begin
            Adj_Vecs.Append (S.Succ, Empty_V);
            Nat_Vecs.Append (S.In_Deg, 0);
         end;
      end loop;

      declare
         C : USet.Cursor := USet.First (S.Graph_Bodies);
      begin
         while USet.Has_Element (C) loop
            declare
               P : constant Unbounded_String := USet.Element (C);
            begin
               if Unit_Maps.Contains (S.Specs, P) or else (Is_Support_Pkg (To_String (P)) and then not Unit_Maps.Contains (S.Bodies, P)) then
                  Add_Prereq (EKey (True, To_String (P)), EKey (False, To_String (P)));
               else
                  -- Standalone subprogram body IS its own library declaration (LRM 10.5(2))
                  Add_Prereq (EKey (False, To_String (P)), EKey (True, To_String (P)));
               end if;
            end;
            USet.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Specs);
      begin
         while Unit_Maps.Has_Element (C) loop
         if Is_Reachable (S, Unit_Maps.Key (C)) then
            Add_Hard_Unit_Deps (EKey (False, To_String (Unit_Maps.Key (C))), Unit_Maps.Element (C));
         end if;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
      begin
         while Unit_Maps.Has_Element (C) loop
         if Is_Reachable (S, Unit_Maps.Key (C)) then
            Add_Hard_Unit_Deps (EKey (True, To_String (Unit_Maps.Key (C))), Unit_Maps.Element (C));
         end if;
                  Unit_Maps.Next (C);
         end loop;
      end;

      declare
         C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
      begin
         while Unit_Maps.Has_Element (C) loop
         declare
            SU    : constant Unit_Rec := Unit_Maps.Element (C);
            PRoot : constant String := Root_Of_Parent (To_String (SU.Parent));
         begin
            if Is_Reachable (S, To_Unbounded_String (PRoot)) then
               -- M12: A subunit of a standalone library subprogram `with`ing its own ancestor
               -- is redundant (LRM 10.1.1(4)/AI83-00232), not a circular dependency.
               for WI in 0 .. Str_Vecs.Last_Index (SU.Withs) loop
                  declare
                     W : constant Unbounded_String := Str_Vecs.Element (SU.Withs, Natural (WI));
                  begin
                     if To_String (W) /= PRoot or else Unit_Maps.Contains (S.Specs, W) then
                        Add_Prereq (EKey (True, PRoot), EKey (False, To_String (W)));
                     end if;
                  end;
               end loop;
               for EI in 0 .. Str_Vecs.Last_Index (SU.Elabs) loop
                  declare
                     ES : constant String := To_String (Str_Vecs.Element (SU.Elabs, Natural (EI)));
                  begin
                     Add_Prereq (EKey (True, PRoot), EKey (False, ES));
                     Add_Prereq (EKey (True, PRoot), EKey (True, ES));
                  end;
               end loop;
            end if;
         end;
                  Unit_Maps.Next (C);
         end loop;
      end;

      -- Self-ELABORATE cycle guard (P3-5.15)
      if not Skip_Checks and then S.Has_Self_Cycle then
         Fail_Msg ("binder error: circular elaboration dependency involving '" &
                   To_String (ENode_Vecs.Element (S.ENodes, S.Self_Cycle_Node).Name) & "'");
         return;
      end if;

      declare
         N    : constant Natural := Natural (ENode_Vecs.Length (S.ENodes));
         Done : Bool_Vecs.Vector;
      begin
         if Add_Soft_Edges then
            -- W8.3: Soft elaboration edges for generic instantiations (elaborate generic body before instantiating unit if acyclic)
            declare
               C : Unit_Maps.Cursor := Unit_Maps.First (S.Specs);
            begin
               while Unit_Maps.Has_Element (C) loop
               if Is_Reachable (S, Unit_Maps.Key (C)) then
                  declare
                     UN : constant String := To_String (Unit_Maps.Key (C));
                  begin
                     Add_Soft_Inst_Deps (EKey (False, UN), UN, Unit_Maps.Element (C).Insts, N);
                  end;
               end if;
                              Unit_Maps.Next (C);
               end loop;
            end;

            declare
               C : Unit_Maps.Cursor := Unit_Maps.First (S.Bodies);
            begin
               while Unit_Maps.Has_Element (C) loop
               if Is_Reachable (S, Unit_Maps.Key (C)) then
                  declare
                     UN : constant String := To_String (Unit_Maps.Key (C));
                  begin
                     Add_Soft_Inst_Deps (EKey (True, UN), UN, Unit_Maps.Element (C).Insts, N);
                  end;
               end if;
                              Unit_Maps.Next (C);
               end loop;
            end;

            declare
               C : Unit_Maps.Cursor := Unit_Maps.First (S.Subunits);
            begin
               while Unit_Maps.Has_Element (C) loop
               declare
                  SU    : constant Unit_Rec := Unit_Maps.Element (C);
                  PRoot : constant String := Root_Of_Parent (To_String (SU.Parent));
               begin
                  if Is_Reachable (S, To_Unbounded_String (PRoot)) then
                     Add_Soft_Inst_Deps (EKey (True, PRoot), PRoot, SU.Insts, N);
                  end if;
               end;
                              Unit_Maps.Next (C);
               end loop;
            end;
         end if;

         for I in 0 .. Integer (N) - 1 loop
            Bool_Vecs.Append (Done, False);
         end loop;

         -- Deterministic Kahn's topological sort + LRM 10.5 cycle detection (support packages elaborate first)
         while Natural (Nat_Vecs.Length (S.Order)) < N loop
            declare
               Pick : Integer := -1;
            begin
               for I in 0 .. Integer (N) - 1 loop
                  if not Bool_Vecs.Element (Done, Natural (I)) and then Nat_Vecs.Element (S.In_Deg, Natural (I)) = 0 then
                     if Pick < 0 or else Prio_Less (Natural (I), Natural (Pick)) then
                        Pick := I;
                     end if;
                  end if;
               end loop;
               if Pick < 0 then
                  for I in 0 .. Integer (N) - 1 loop
                     if not Bool_Vecs.Element (Done, Natural (I)) then
                        Pick := I;
                        exit;
                     end if;
                  end loop;
                  if not Skip_Checks and then Pick >= 0 then
                     Fail_Msg ("binder error: circular elaboration dependency involving '" &
                               To_String (ENode_Vecs.Element (S.ENodes, Natural (Pick)).Name) & "'");
                     return;
                  end if;
               end if;
               exit when Pick < 0;
               Bool_Vecs.Replace_Element (Done, Natural (Pick), True);
               Nat_Vecs.Append (S.Order, Natural (Pick));
               declare
                  Row : constant Nat_Vecs.Vector := Adj_Vecs.Element (S.Succ, Natural (Pick));
               begin
                  for WI in 0 .. Nat_Vecs.Last_Index (Row) loop
                     declare
                        W : constant Natural := Nat_Vecs.Element (Row, Natural (WI));
                     begin
                        if Nat_Vecs.Element (S.In_Deg, W) > 0 then
                           Nat_Vecs.Replace_Element (S.In_Deg, W, Nat_Vecs.Element (S.In_Deg, W) - 1);
                        end if;
                     end;
                  end loop;
               end;
            end;
         end loop;
      end;

      OK := True;
   end Build_And_Order_Elab_Graph;

   -- =========================================================================
   -- Phase 5: Single-Pass Live .o File Selection
   -- =========================================================================

   procedure Write_Live_Objects
     (S             : Binder_State;
      Objs_Out_Path : String;
      OK            : out Boolean)
   is
      Obj_Order : Str_Vecs.Vector;
      Obj_Seen  : USet.Set;
      Live_Objs : USet.Set;
   begin
      OK := False;
      for UI in 0 .. Unit_Vecs.Last_Index (S.All_Units) loop
         declare
            U : constant Unit_Rec := Unit_Vecs.Element (S.All_Units, Natural (UI));
         begin
            if Length (U.Obj_Path) > 0 then
               if not USet.Contains (Obj_Seen, U.Obj_Path) then
                  USet.Include (Obj_Seen, U.Obj_Path);
                  Str_Vecs.Append (Obj_Order, U.Obj_Path);
               end if;
               if not USet.Contains (Live_Objs, U.Obj_Path)
                 and then Is_Active_Unit (S, U)
                 and then not U.Is_Gen
               then
                  declare
                     Reach_Key : Unbounded_String;
                  begin
                     if U.Kind = UK_Subunit then
                        Reach_Key := To_Unbounded_String (Root_Of_Parent (To_String (U.Parent)));
                     else
                        Reach_Key := U.Name;
                     end if;
                     if Is_Reachable (S, Reach_Key) then
                        USet.Include (Live_Objs, U.Obj_Path);
                     end if;
                  end;
               end if;
            end if;
         end;
      end loop;

      declare
         Out_Buf : Unbounded_String := Null_Unbounded_String;
      begin
         for OI in 0 .. Str_Vecs.Last_Index (Obj_Order) loop
            declare
               ObjP : constant Unbounded_String := Str_Vecs.Element (Obj_Order, Natural (OI));
            begin
               if USet.Contains (Live_Objs, ObjP) then
                  Append (Out_Buf, ObjP);
                  Append (Out_Buf, ASCII.LF);
               end if;
            end;
         end loop;
         A83_OS.Write_File (Objs_Out_Path, To_String (Out_Buf));
      end;
      OK := True;
   exception
      when others =>
         Fail_Msg ("binder error: failed to write object list: " & Objs_Out_Path);
   end Write_Live_Objects;

   -- =========================================================================
   -- Phase 6: Emit @main Wrapper (shared by binder_main.pir and single-file --main)
   -- =========================================================================

   procedure Emit_Binder_Main_Body
     (S           : Binder_State;
      Main_Sym    : String;
      Has_Tasks   : Boolean;
      Single_File : Boolean;
      E           : in out Pir_Emit.Emitter)
   is
      Saved          : Pir_Emit.Func_Buffer;
      Step_No        : Natural := 0;
      Has_Elab_Calls : Boolean := False;
      Need_Master    : Boolean;

      procedure Emit_Elab_Globals (Set : USet.Set; Sym_Pfx : String) is
         C : USet.Cursor := USet.First (Set);
      begin
         while USet.Has_Element (C) loop
            declare
               Sym : constant String := Sym_Pfx & Ada_Sym_Util.Sanitize_Ada_Ident (To_String (USet.Element (C)));
            begin
               Pir_Emit.Add_Global_Decl (E, Sym, "export " & Sym & " = global i8 = 0, align 1");
            end;
            USet.Next (C);
         end loop;
      end Emit_Elab_Globals;

      procedure Emit_Mark_Elab (Reg_Pfx, Sym_Pfx, Unit_Name : String) is
      begin
         Step_No := Step_No + 1;
         declare
            Reg : constant String := "%" & Reg_Pfx & "_" & Pir_Emit.Img (Step_No);
            Sym : constant String := Sym_Pfx & Ada_Sym_Util.Sanitize_Ada_Ident (Unit_Name);
         begin
            Pir_Emit.Emit_Inst (E, Reg & " = addr " & Sym);
            Pir_Emit.Emit_Inst (E, "store.i8 1, " & Reg & ", align 1");
         end;
      end Emit_Mark_Elab;
   begin
      for OI in 0 .. Nat_Vecs.Last_Index (S.Order) loop
         declare
            EN : constant ENode := ENode_Vecs.Element (S.ENodes, Nat_Vecs.Element (S.Order, Natural (OI)));
         begin
            if EN.Emit_Call and then not EN.Is_Gen then
               Has_Elab_Calls := True;
               exit;
            end if;
         end;
      end loop;
      Need_Master := not Single_File or else Has_Tasks or else Has_Elab_Calls;

      if Need_Master then
         Pir_Emit.Add_Extern_Func (E, "@__ada_global_master",
           "extern func @__ada_global_master() -> ptr cc ""c"" nounwind");
         Pir_Emit.Add_Extern_Func (E, "@__ada_master_activate",
           "extern func @__ada_master_activate(%m: ptr) -> void cc ""c""");
         Pir_Emit.Add_Extern_Func (E, "@__ada_master_activate_group",
           "extern func @__ada_master_activate_group(%m: ptr, %gid: i64) -> void cc ""c""");
         Pir_Emit.Add_Extern_Func (E, "@__ada_master_leave",
           "extern func @__ada_master_leave(%m: ptr) -> void cc ""c""");
      end if;
      if not Single_File then
         Pir_Emit.Add_Extern_Func (E, "@__ada_set_cmd_args",
           "extern func @__ada_set_cmd_args(%argc: i32, %argv: ptr) -> void cc ""c""");
         Pir_Emit.Add_Extern_Func (E, "@__ada_cmd_get_exit_status",
           "extern func @__ada_cmd_get_exit_status() -> i32 cc ""c""");
      end if;
      Pir_Emit.Add_Extern_Func (E, "@__ada_unhandled_exception",
        "extern func @__ada_unhandled_exception(%e: ptr) -> void cc ""c"" noreturn");
      if not Single_File then
         Pir_Emit.Add_Extern_Func (E, Main_Sym,
           "extern func " & Main_Sym & "() -> void cc ""internal""");
      end if;

      Emit_Elab_Globals (S.Gen_Units, "@ada_gelab__");
      Emit_Elab_Globals (S.Subp_Elab_Units, "@ada_selab__");

      if Single_File then
         Pir_Emit.Begin_Func (E, Saved, "export func @main() -> i32 cc ""c""");
      else
         Pir_Emit.Begin_Func (E, Saved, "export func @main(%argc: i32, %argv: ptr) -> i32 cc ""c""");
         Pir_Emit.Emit_Inst (E, "call @__ada_set_cmd_args(%argc, %argv)");
      end if;
      if Need_Master then
         Pir_Emit.Emit_Inst (E, "%__gm = call @__ada_global_master()");
      end if;

      for OI in 0 .. Nat_Vecs.Last_Index (S.Order) loop
         declare
            Idx : constant Natural := Nat_Vecs.Element (S.Order, Natural (OI));
            EN  : constant ENode := ENode_Vecs.Element (S.ENodes, Idx);
         begin
            if EN.Emit_Call and then EN.Is_Gen then
               if EN.Is_Body then
                  Emit_Mark_Elab ("ge", "@ada_gelab__", To_String (EN.Name));
               end if;
            elsif EN.Is_Body and then USet.Contains (S.Subp_Elab_Units, EN.Name) then
               Emit_Mark_Elab ("se", "@ada_selab__", To_String (EN.Name));
            elsif EN.Emit_Call then
               Step_No := Step_No + 1;
               declare
                  Sym  : constant String := Elab_Sym (To_String (EN.Name), EN.Is_Body);
                  NxtL : constant String := ".el_" & Pir_Emit.Img (Step_No);
               begin
                  Pir_Emit.Add_Extern_Func (E, Sym, "extern func " & Sym & "() -> void cc ""internal""");
                  Pir_Emit.Emit_Term (E, "invoke " & Sym & "() then " & NxtL & " unwind .unhandled(exn)");
                  Pir_Emit.Emit_Label (E, NxtL);
                  -- LRM 9.3(2): for a bodyless library package spec declaring tasks, activate its group right after elab_spec!
                  if not EN.Is_Body and then not USet.Contains (S.Pkg_Bodies, EN.Name)
                    and then Unit_Maps.Contains (S.Specs, EN.Name) and then Unit_Maps.Element (S.Specs, EN.Name).Has_Tasks
                  then
                     Step_No := Step_No + 1;
                     declare
                        GrpL : constant String := ".el_" & Pir_Emit.Img (Step_No);
                     begin
                        Pir_Emit.Emit_Term (E,
                          "invoke @__ada_master_activate_group(%__gm, " &
                          Pir_Emit.Img (Lib_Pkg_Task_Group_Id (To_String (EN.Name))) &
                          ") then " & GrpL & " unwind .unhandled(exn)");
                        Pir_Emit.Emit_Label (E, GrpL);
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;

      if Need_Master then
         Pir_Emit.Emit_Term (E, "invoke @__ada_master_activate(%__gm) then .run_main unwind .unhandled(exn)");
         Pir_Emit.Emit_Label (E, ".run_main");
      end if;
      Pir_Emit.Emit_Term (E, "invoke " & Main_Sym & "() then .done unwind .unhandled(exn)");
      Pir_Emit.Emit_Label (E, ".done");
      if Need_Master then
         Pir_Emit.Emit_Inst (E, "call @__ada_master_leave(%__gm)");
      end if;
      if Single_File then
         Pir_Emit.Emit_Term (E, "ret 0");
      else
         Pir_Emit.Emit_Inst (E, "%__rc = call @__ada_cmd_get_exit_status()");
         Pir_Emit.Emit_Term (E, "ret %__rc");
      end if;
      Pir_Emit.Emit_Label (E, ".unhandled", "%exn: ptr");
      Pir_Emit.Emit_Inst (E, "call @__ada_unhandled_exception(%exn)");
      Pir_Emit.Emit_Term (E, "unreachable");
      Pir_Emit.End_Func (E, Saved);
   end Emit_Binder_Main_Body;

   procedure Emit_Binder_Main_Pir
     (S             : Binder_State;
      Target_Triple : String;
      Pir_Out_Path  : String;
      OK            : out Boolean)
   is
      E : Pir_Emit.Emitter;
   begin
      OK := False;
      if Length (S.Chosen_Main) = 0 then
         Fail_Msg ("binder error: no parameterless main procedure found in library");
         return;
      end if;

      Pir_Emit.Init (E, Target_Triple);
      Emit_Binder_Main_Body
        (S           => S,
         Main_Sym    => Ada_Sym_Util.Main_Entry_Sym (To_String (S.Chosen_Main)),
         Has_Tasks   => True,
         Single_File => False,
         E           => E);
      Pir_Emit.Write_Module (E, Pir_Out_Path);

      OK := True;
   exception
      when others =>
         Fail_Msg ("binder error: failed to write binder PIR: " & Pir_Out_Path);
   end Emit_Binder_Main_Pir;

   procedure Emit_Single_File_Main
     (Comp_Node     : TREE;
      Main_Unit     : String;
      Main_Pir_Name : String;
      Has_Tasks     : Boolean;
      E             : in out Pir_Emit.Emitter;
      Success       : out Boolean;
      Lib_Dir       : String := "")
   is
      S       : Binder_State;
      Lines   : Str_Vecs.Vector;
      Max_Seq : Natural := 0;
      OK      : Boolean := False;
   begin
      Success := False;
      if Lib_Dir'Length > 0 and then A83_OS.Exists (Lib_Dir & "/UNITS.IDX") then
         Read_Existing_Index (Lib_Dir & "/UNITS.IDX", Lines, Max_Seq);
      end if;
      Extract_Comp_Unit_Lines (Comp_Node, "single.o", False, Max_Seq + 1, Lines);
      Load_Lines_Into_State (S, Lines, "<single-file>", OK);
      if not OK then return; end if;

      Resolve_Main_And_Reachable (S, Main_Unit, "", Check_Only => False, OK => OK);
      if not OK then return; end if;

      Build_And_Order_Elab_Graph (S, Add_Soft_Edges => True, Skip_Checks => False, OK => OK);
      if not OK then return; end if;

      Emit_Binder_Main_Body
        (S           => S,
         Main_Sym    => Main_Pir_Name,
         Has_Tasks   => Has_Tasks,
         Single_File => True,
         E           => E);
      Success := True;
   end Emit_Single_File_Main;

   -- =========================================================================
   -- Public Entry Point: Bind_Library
   -- =========================================================================

   procedure Bind_Library
     (Lib_Dir       : String;
      Main_Unit     : String;
      Target_Triple : String;
      Pir_Out_Path  : String;
      Objs_Out_Path : String;
      Check_Only    : Boolean;
      Skip_Checks   : Boolean;
      Success       : out Boolean;
      Main_Obj      : String := "")
   is
      S        : Binder_State;
      Idx_Path : constant String := Lib_Dir & "/UNITS.IDX";
      Need_Pir : constant Boolean := not Check_Only and then Pir_Out_Path'Length > 0;
      OK       : Boolean := False;
   begin
      Success := False;

      Load_And_Deduplicate_Units (S, Idx_Path, OK);
      if not OK then return; end if;

      Resolve_Main_And_Reachable (S, Main_Unit, Main_Obj, Check_Only, OK);
      if not OK then return; end if;

      if not Skip_Checks then
         Validate_Consistency (S, OK);
         if not OK then return; end if;
      end if;

      if not Skip_Checks or else Need_Pir then
         Build_And_Order_Elab_Graph (S, Add_Soft_Edges => Need_Pir, Skip_Checks => Skip_Checks, OK => OK);
         if not OK then return; end if;
      end if;

      if Check_Only then
         Success := True;
         return;
      end if;

      if Objs_Out_Path'Length > 0 then
         Write_Live_Objects (S, Objs_Out_Path, OK);
         if not OK then return; end if;
      end if;

      if Need_Pir then
         Emit_Binder_Main_Pir (S, Target_Triple, Pir_Out_Path, OK);
         if not OK then return; end if;
      end if;

      Success := True;
   end Bind_Library;

end Lib_Binder;
