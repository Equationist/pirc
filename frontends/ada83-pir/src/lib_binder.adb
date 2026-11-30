-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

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
with Ada_Sym_Util;
with Interfaces; use Interfaces;
with DIANA; use DIANA;
with DIANAMAN; use DIANAMAN;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit;

package body Lib_Binder is

   function To_Upper (S : String) return String is
     (Ada.Strings.Fixed.Translate (S, Ada.Strings.Maps.Constants.Upper_Case_Map));

   function Lib_Pkg_Task_Group_Id (Name : String) return Long_Long_Integer is
      H : constant Unsigned_32 := Ada_Sym_Util.FNV1a_32 (To_Upper (Name));
   begin
      return Long_Long_Integer ((H and 16#3FFF_FFFF#) or 16#4000_0000#);
   end Lib_Pkg_Task_Group_Id;

   package Str_Vecs is new Ada.Containers.Vectors (Natural, Unbounded_String);
   package Str_Vecs_Sorting is new Str_Vecs.Generic_Sorting;

   package USet is new Ada.Containers.Hashed_Sets
     (Element_Type        => Unbounded_String,
      Hash                => Ada.Strings.Unbounded.Hash,
      Equivalent_Elements => "=");

   function U64_Hash (K : Unsigned_64) return Ada.Containers.Hash_Type is
     (Ada.Containers.Hash_Type'Mod (K xor Shift_Right (K, 32)));

   package Edge_Sets is new Ada.Containers.Hashed_Sets
     (Element_Type        => Unsigned_64,
      Hash                => U64_Hash,
      Equivalent_Elements => "=");

   -- =========================================================================
   -- Unit Kind Classification & Shared Formatting Helpers
   -- =========================================================================

   type Unit_Kind is
     (UK_Unknown,
      UK_Pkg_Spec,  UK_Proc_Spec, UK_Func_Spec,
      UK_Pkg_Inst,  UK_Proc_Inst, UK_Func_Inst,
      UK_Pkg_Ren,   UK_Proc_Ren,  UK_Func_Ren,
      UK_Pkg_Body,  UK_Proc_Body, UK_Func_Body,
      UK_Subunit);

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

   function Is_Spec_Kind (K : Unit_Kind) return Boolean is (K in UK_Pkg_Spec .. UK_Func_Ren);
   function Is_Inst_Kind (K : Unit_Kind) return Boolean is (K in UK_Pkg_Inst .. UK_Func_Inst);
   function Is_Body_Kind (K : Unit_Kind) return Boolean is (K in UK_Pkg_Body .. UK_Func_Body);

   function Spec_Body_Match (SK, BK : Unit_Kind) return Boolean is
     ((SK = UK_Pkg_Spec and then BK = UK_Pkg_Body)
      or else (SK = UK_Proc_Spec and then BK = UK_Proc_Body)
      or else (SK = UK_Func_Spec and then BK = UK_Func_Body));

   function Root_Of_Parent (Parent : String) return String is
      Dot : constant Natural := Ada.Strings.Fixed.Index (Parent, ".");
   begin
      return (if Dot > 0 then Parent (Parent'First .. Dot - 1) else Parent);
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
     ("@ada__" & Ada_Sym_Util.Sanitize_Ada_Ident (Name)
      & (if Is_Body then "__elab_body" else "__elab_spec"));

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
     (Name_Low = "report" or else Name_Low = "spprt13"
      or else Name_Low = "fcndecl" or else Name_Low = "length_check"
      or else Name_Low = "enum_check" or else Name_Low = "check_file");

   function Is_Std_Unit
     (Name_Low          : String;
      User_Has_Standard : Boolean := False;
      User_Has_Unit     : Boolean := False) return Boolean is
     (Is_Predefined_Unit (Name_Low, User_Has_Standard)
      or else (not User_Has_Unit and then Is_Acvc_Support_Name (Name_Low)));

   function Is_Support_Pkg (Name_Low : String) return Boolean is
     (Name_Low = "report" or else Name_Low = "fcndecl" or else Name_Low = "spprt13");

   function Support_Pkg_Has_Body (Name_Low : String) return Boolean is (Name_Low = "report");

   -- =========================================================================
   -- AST Inspection Helpers for Record_Compilation_Units
   -- =========================================================================

   function Parent_Chain_Str (N : TREE) return String is
   begin
      if Is_Void_Tree (N) then
         return "";
      end if;
      if KIND (N) = DN_SELECTED then
         return Parent_Chain_Str (D (AS_NAME, N)) & "." & Lower_Name (Sym_Name (D (AS_DESIGNATOR, N)));
      else
         return Lower_Name (Sym_Name (N));
      end if;
   end Parent_Chain_Str;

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
                  TS2 : constant TREE := (if not Is_Void_Tree (ID2) and then KIND (ID2) in CLASS_TYPE_NAME then D (SM_TYPE_SPEC, ID2) else CONST_VOID);
               begin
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
                     TS  : constant TREE :=
                       (if not Is_Void_Tree (TID) and then KIND (TID) in CLASS_TYPE_NAME
                        then D (SM_TYPE_SPEC, TID) else CONST_VOID);
                  begin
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
     (not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC
      and then (Decl_List_Requires_Body (D (AS_DECL_S1, Hdr), False)
                or else Decl_List_Requires_Body (D (AS_DECL_S2, Hdr), True)));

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
                  Hdr : constant TREE :=
                    (if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION
                     then D (SM_SPEC, Canonical_Def (D (AS_SOURCE_NAME, It)))
                     else D (AS_HEADER, It));
               begin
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
     (not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC
      and then (Decl_List_Has_Tasks_AST (D (AS_DECL_S1, Hdr))
                or else Decl_List_Has_Tasks_AST (D (AS_DECL_S2, Hdr))));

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
         if KIND (It) in DN_SUBPROGRAM_BODY | DN_PACKAGE_BODY | DN_TASK_BODY then
            declare
               B   : constant TREE := D (AS_BODY, It);
               SN  : constant String := Lower_Name (Sym_Name (D (AS_SOURCE_NAME, It)));
               Rel : constant String := (if Prefix'Length > 0 then Prefix & "." & SN else SN);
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
               Elabs_CSV := Null_Unbounded_String;
               declare
                  NL : SEQ_TYPE := LIST (D (AS_NAME_S, CE));
                  NM : TREE;
               begin
                  while not IS_EMPTY (NL) loop
                     POP (NL, NM);
                     Append_CSV (Withs_CSV, Lower_Name (Sym_Name (NM)));
                  end loop;
               end;
               Scan_Ctx (D (AS_USE_PRAGMA_S, CE));
            elsif KIND (CE) = DN_USE then
               Elabs_CSV := Null_Unbounded_String;
            elsif KIND (CE) = DN_PRAGMA then
               declare
                  PID_N  : constant TREE := D (AS_USED_NAME_ID, CE);
                  PN_Str : constant String :=
                    (if not Is_Void_Tree (PID_N) then To_Upper (Sym_Name (PID_N)) else "");
               begin
                  -- Respect semphase validation: ignored pragmas have SM_DEFN = CONST_VOID
                  if PN_Str = "ELABORATE"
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
                              Exp : constant TREE := (if KIND (AI) = DN_ASSOC then D (AS_EXP, AI) else AI);
                           begin
                              Append_CSV (Elabs_CSV, Lower_Name (Sym_Name (Exp)));
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end if;
         end loop;
      end Scan_Ctx;
   begin
      Withs_CSV := Null_Unbounded_String;
      Elabs_CSV := Null_Unbounded_String;
      -- Only scan AS_CONTEXT_ELEM_S (LRM 10.5(8): PRAGMA ELABORATE must be in context clause)
      Scan_Ctx (D (AS_CONTEXT_ELEM_S, CU));
   end Collect_Context_From_CU;

   function Read_Max_Seq (Idx_Path : String) return Natural is
      F    : Ada.Text_IO.File_Type;
      MaxS : Natural := 0;
   begin
      if not Ada.Directories.Exists (Idx_Path) then
         return 0;
      end if;
      Ada.Text_IO.Open (F, Ada.Text_IO.In_File, Idx_Path);
      while not Ada.Text_IO.End_Of_File (F) loop
         declare
            Line : constant String := Ada.Text_IO.Get_Line (F);
         begin
            if Line'Length >= 3 and then Line (Line'First .. Line'First + 1) = "U|" then
               declare
                  P2 : constant Natural :=
                    Ada.Strings.Fixed.Index (Line, "|", From => Line'First + 2);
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
      Ada.Text_IO.Close (F);
      return MaxS;
   exception
      when others =>
         if Ada.Text_IO.Is_Open (F) then
            Ada.Text_IO.Close (F);
         end if;
         raise;
   end Read_Max_Seq;

   procedure Record_Compilation_Units
     (Comp_Node  : TREE;
      Obj_Path   : String;
      Lib_Dir    : String := "ADA__LIB";
      Per_CU_Obj : Boolean := False)
   is
      Idx_Path     : constant String := Lib_Dir & "/UNITS.IDX";
      Seq          : Natural := Read_Max_Seq (Idx_Path) + 1;
      Seen_Batch_K : USet.Set;
      Seen_Bodies  : USet.Set;
      F            : Ada.Text_IO.File_Type;
      CL           : SEQ_TYPE := LIST (D (AS_COMPLTN_UNIT_S, Comp_Node));
      CU           : TREE;
      CU_Idx       : Natural := 0;
      Obj_Base     : constant String :=
        (if Obj_Path'Length > 2 and then Obj_Path (Obj_Path'Last - 1 .. Obj_Path'Last) = ".o"
         then Obj_Path (Obj_Path'First .. Obj_Path'Last - 2) else Obj_Path);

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
      if not Ada.Directories.Exists (Lib_Dir) then
         Ada.Directories.Create_Path (Lib_Dir);
      end if;
      if Ada.Directories.Exists (Idx_Path) then
         Ada.Text_IO.Open (F, Ada.Text_IO.Append_File, Idx_Path);
      else
         Ada.Text_IO.Create (F, Ada.Text_IO.Out_File, Idx_Path);
      end if;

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
              (if Per_CU_Obj then Obj_Base & "__cu" & Pir_Emit.Img (CU_Idx) & ".o" else Obj_Path);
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
                           Parent_Str := To_Unbounded_String (Parent_Chain_Str (D (AS_NAME, Raw_AD)));
                           UName      := To_Unbounded_String (Lower_Name (Sym_Name (D (AS_SOURCE_NAME, SB))));
                           if KIND (SB) in DN_SUBPROGRAM_BODY | DN_PACKAGE_BODY | DN_TASK_BODY then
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
                        SID_Sp  : constant TREE :=
                          (if not Is_Void_Tree (Can_SID) and then KIND (Can_SID) in CLASS_SUBPROG_NAME
                           then D (SM_SPEC, Can_SID) else CONST_VOID);
                        UK_N    : constant TREE := D (AS_UNIT_KIND, Raw_AD);
                        Hdr     : constant TREE := D (AS_HEADER, Raw_AD);
                        Is_Fn   : constant Boolean :=
                          (not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_FUNCTION_SPEC)
                          or else (not Is_Void_Tree (Can_SID) and then KIND (Can_SID) in DN_FUNCTION_ID | DN_OPERATOR_ID)
                          or else (not Is_Void_Tree (SID_Sp) and then KIND (SID_Sp) = DN_FUNCTION_SPEC);
                     begin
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
                           UK := (if Is_Fn then UK_Func_Ren else UK_Proc_Ren);
                        else
                           UK := (if Is_Fn then UK_Func_Spec else UK_Proc_Spec);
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
                        UK     := (if Is_Fn then UK_Func_Body else UK_Proc_Body);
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
                     Self_Root : constant String :=
                       (if UK = UK_Subunit then Root_Of_Parent (To_String (Parent_Str))
                        else To_String (UName));
                  begin
                     Collect_Insts (Raw_AD, Insts_CSV, Self_Root);
                  end;
                  for Ch of Unit_Obj loop
                     if Ch = '|' or else Ch = ASCII.LF or else Ch = ASCII.CR then
                        raise Constraint_Error with "invalid character in object path: " & Unit_Obj;
                     end if;
                  end loop;
                  -- H25: CUs compiled together in one batch share the same Seq unless a unit is
                  -- redefined/recompiled later in the same file (prevents false generic-body obsolescence!).
                  declare
                     BK   : constant Unbounded_String := To_Unbounded_String (Kind_Image (UK) & ":" & To_String (UName));
                     Is_S : constant Boolean := UK in UK_Pkg_Spec .. UK_Func_Inst;
                  begin
                     if Seen_Batch_K.Contains (BK) or else (Is_S and then Seen_Bodies.Contains (UName)) then
                        Seq := Seq + 1;
                        Seen_Batch_K.Clear;
                        Seen_Bodies.Clear;
                     end if;
                     Seen_Batch_K.Include (BK);
                     if Is_Body_Kind (UK) then
                        Seen_Bodies.Include (UName);
                     end if;
                  end;
                  Ada.Text_IO.Put_Line (F,
                    "U|" & Pir_Emit.Img (Seq) &
                    "|" & Kind_Image (UK) &
                    "|" & To_String (UName) &
                    "|" & To_String (Parent_Str) &
                    "|" & (if Is_Gen then "1" else "0") &
                    "|" & (if Req_Body then "1" else "0") &
                    "|" & (if Is_Main_Cand then "1" else "0") &
                    "|" & (if Has_Tasks then "1" else "0") &
                    "|" & Unit_Obj &
                    "|" & To_String (Withs_CSV) &
                    "|" & To_String (Elabs_CSV) &
                    "|" & To_String (Stubs_CSV) &
                    "|" & To_String (Insts_CSV));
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
   end Record_Compilation_Units;

   -- =========================================================================
   -- Library Binder Types & State (LRM 10.3 & 10.5)
   -- =========================================================================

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

   package Unit_Vecs is new Ada.Containers.Vectors (Natural, Unit_Rec);
   package Unit_Maps is new Ada.Containers.Hashed_Maps
     (Key_Type        => Unbounded_String,
      Element_Type    => Unit_Rec,
      Hash            => Ada.Strings.Unbounded.Hash,
      Equivalent_Keys => "=");
   package Seq_Maps is new Ada.Containers.Hashed_Maps
     (Key_Type        => Unbounded_String,
      Element_Type    => Natural,
      Hash            => Ada.Strings.Unbounded.Hash,
      Equivalent_Keys => "=");

   type ENode is record
      Is_Body   : Boolean := False;
      Emit_Call : Boolean := False;
      Is_Gen    : Boolean := False;
      Name      : Unbounded_String;
   end record;

   package ENode_Vecs is new Ada.Containers.Vectors (Natural, ENode);
   package Nat_Vecs is new Ada.Containers.Vectors (Natural, Natural);
   package Adj_Vecs is new Ada.Containers.Vectors (Natural, Nat_Vecs.Vector, "=" => Nat_Vecs."=");
   package Bool_Vecs is new Ada.Containers.Vectors (Natural, Boolean);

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

   procedure Split_CSV (S : String; V : in out Str_Vecs.Vector) is
      Pos : Positive := S'First;
   begin
      V.Clear;
      if S'Length = 0 then
         return;
      end if;
      while Pos <= S'Last loop
         declare
            C : constant Natural := Ada.Strings.Fixed.Index (S, ",", From => Pos);
            E : constant Natural := (if C > 0 then C - 1 else S'Last);
            T : constant String := Ada.Strings.Fixed.Trim (S (Pos .. E), Ada.Strings.Both);
         begin
            if T'Length > 0 then
               V.Append (To_Unbounded_String (T));
            end if;
            exit when C = 0;
            Pos := C + 1;
         end;
      end loop;
   end Split_CSV;

   procedure Fail_Msg (Msg : String) is
   begin
      Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, Msg);
   end Fail_Msg;

   function Is_Reachable (S : Binder_State; UN : Unbounded_String) return Boolean is
     ((not S.Use_Reachable) or else S.Reachable.Contains (UN));

   function Is_Active_Unit (S : Binder_State; U : Unit_Rec) return Boolean is
   begin
      if U.Kind = UK_Subunit then
         declare
            SK : constant Unbounded_String :=
              To_Unbounded_String (To_String (U.Parent) & "." & To_String (U.Name));
         begin
            return S.Subunits.Contains (SK) and then S.Subunits.Element (SK).Seq = U.Seq;
         end;
      elsif Is_Spec_Kind (U.Kind) then
         return S.Specs.Contains (U.Name) and then S.Specs.Element (U.Name).Seq = U.Seq;
      elsif Is_Body_Kind (U.Kind) then
         return S.Bodies.Contains (U.Name) and then S.Bodies.Element (U.Name).Seq = U.Seq;
      end if;
      return False;
   end Is_Active_Unit;

   function Is_Std (S : Binder_State; Name_Low : String) return Boolean is
      UN : constant Unbounded_String := To_Unbounded_String (Name_Low);
   begin
      return Is_Std_Unit (Name_Low, S.User_Has_Std,
        User_Has_Unit => S.Specs.Contains (UN) or else S.Bodies.Contains (UN));
   end Is_Std;

   function Spec_Body_Compatible (SP, BD : Unit_Rec) return Boolean is
     (SP.Is_Gen = BD.Is_Gen
      and then not (SP.Kind in UK_Proc_Spec | UK_Func_Spec and then not SP.Req_Body)
      and then Spec_Body_Match (SP.Kind, BD.Kind));

   procedure Clear_Unit_Gen_Times (S : in out Binder_State; Name : Unbounded_String) is
   begin
      S.Gen_Body_Time.Exclude (Name);
      S.Gen_Sub_Time.Exclude (Name);
   end Clear_Unit_Gen_Times;

   function EKey (Is_B : Boolean; N : String) return Unbounded_String is
     (To_Unbounded_String ((if Is_B then "B:" else "S:") & N));

   -- =========================================================================
   -- Phase 1: Load UNITS.IDX, Deduplicate Superseding Units, Prune Orphans
   -- =========================================================================

   procedure Load_And_Deduplicate_Units
     (S        : in out Binder_State;
      Idx_Path : String;
      OK       : out Boolean)
   is
      F : Ada.Text_IO.File_Type;
   begin
      OK := False;
      if not Ada.Directories.Exists (Idx_Path) then
         Fail_Msg ("binder error: library index not found: " & Idx_Path);
         return;
      end if;

      begin
         Ada.Text_IO.Open (F, Ada.Text_IO.In_File, Idx_Path);
         while not Ada.Text_IO.End_Of_File (F) loop
            declare
               Line : constant String := Ada.Text_IO.Get_Line (F);
               Last : constant Natural := Line'Last;
            begin
               if Line'Length = 0 then
                  null;
               elsif Line'Length < 3 or else Line (Line'First .. Line'First + 1) /= "U|" then
                  Ada.Text_IO.Close (F);
                  Fail_Msg ("binder error: malformed library index line in " & Idx_Path);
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
                           Sep   : constant Natural :=
                             (if FIdx < 14 then Ada.Strings.Fixed.Index (Line, "|", From => Pos) else 0);
                           End_P : constant Natural := (if Sep > 0 then Sep - 1 else Last);
                        begin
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
                        Ada.Text_IO.Close (F);
                        Fail_Msg ("binder error: malformed or truncated library index record in " & Idx_Path);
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
                     S.All_Units.Append (U);

                     if U.Kind = UK_Subunit then
                        S.Subunits.Include (To_Unbounded_String (To_String (U.Parent) & "." & To_String (U.Name)), U);
                        S.Gen_Sub_Time.Include (To_Unbounded_String (Root_Of_Parent (To_String (U.Parent))), U.Seq);
                     elsif Is_Spec_Kind (U.Kind) then
                        if S.Bodies.Contains (U.Name)
                          and then not Spec_Body_Compatible (U, S.Bodies.Element (U.Name))
                        then
                           S.Bodies.Delete (U.Name);
                           Clear_Unit_Gen_Times (S, U.Name);
                        end if;
                        S.Specs.Include (U.Name, U);
                     elsif Is_Body_Kind (U.Kind) then
                        if U.Kind in UK_Proc_Body | UK_Func_Body
                          and then S.Specs.Contains (U.Name)
                          and then not Spec_Body_Compatible (S.Specs.Element (U.Name), U)
                        then
                           S.Specs.Delete (U.Name);
                           Clear_Unit_Gen_Times (S, U.Name);
                        end if;
                        if U.Is_Gen or else U.Kind = UK_Pkg_Body then
                           -- A generic or package body (which may contain nested generics) is tracked for Insts checks
                           S.Gen_Body_Time.Include (U.Name, U.Seq);
                        end if;
                        S.Bodies.Include (U.Name, U);
                     end if;
                  end;
               end if;
            end;
         end loop;
         Ada.Text_IO.Close (F);
      exception
         when others =>
            if Ada.Text_IO.Is_Open (F) then
               Ada.Text_IO.Close (F);
            end if;
            Fail_Msg ("binder error: failed to parse library index: " & Idx_Path);
            return;
      end;

      S.User_Has_Std := S.Specs.Contains (To_Unbounded_String ("standard"))
        or else S.Bodies.Contains (To_Unbounded_String ("standard"));

      -- Build Spec_Time map (LRM 10.3(5)) before pruning obsolete optional bodies
      for C in S.Specs.Iterate loop
         S.Spec_Time.Include (Unit_Maps.Key (C), Unit_Maps.Element (C).Seq);
      end loop;
      for C in S.Bodies.Iterate loop
         declare
            UN : constant Unbounded_String := Unit_Maps.Key (C);
            BD : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if not S.Specs.Contains (UN) and then BD.Kind in UK_Proc_Body | UK_Func_Body then
               S.Spec_Time.Include (UN, BD.Seq);
            end if;
         end;
      end loop;

      -- Prune obsolete OPTIONAL package bodies (LRM 10.3(5) / ca3006d) so their stale Withs/Stubs/Elabs
      -- do not pollute Reachable, validation, cycle detection, or live_objs.txt!
      declare
         To_Drop : Str_Vecs.Vector;
      begin
         for C in S.Bodies.Iterate loop
            declare
               UN : constant Unbounded_String := Unit_Maps.Key (C);
               BD : constant Unit_Rec := Unit_Maps.Element (C);
            begin
               if BD.Kind = UK_Pkg_Body
                 and then S.Specs.Contains (UN)
                 and then not S.Specs.Element (UN).Req_Body
               then
                  declare
                     Obs : Boolean := (S.Specs.Element (UN).Seq > BD.Seq);
                  begin
                     if not Obs then
                        for W of BD.Withs loop
                           if S.Spec_Time.Contains (W) and then S.Spec_Time.Element (W) > BD.Seq then
                              Obs := True;
                              exit;
                           end if;
                        end loop;
                     end if;
                     if Obs then
                        To_Drop.Append (UN);
                     end if;
                  end;
               end if;
            end;
         end loop;
         for UN of To_Drop loop
            S.Bodies.Delete (UN);
         end loop;
      end;

      -- Prune truly orphaned subunits via fixed-point BFS from live root bodies
      declare
         Live_Stub_Keys : USet.Set;
         Live_Subs      : USet.Set;
         Sub_Drop       : Str_Vecs.Vector;
         Changed        : Boolean := True;
      begin
         for C in S.Bodies.Iterate loop
            declare
               PN : constant String := To_String (Unit_Maps.Key (C));
               BD : constant Unit_Rec := Unit_Maps.Element (C);
            begin
               for ST of BD.Stubs loop
                  Live_Stub_Keys.Include (To_Unbounded_String (PN & "." & To_String (ST)));
               end loop;
            end;
         end loop;
         while Changed loop
            Changed := False;
            for C in S.Subunits.Iterate loop
               declare
                  SK : constant Unbounded_String := Unit_Maps.Key (C);
                  SU : constant Unit_Rec := Unit_Maps.Element (C);
               begin
                  if Live_Stub_Keys.Contains (SK) and then not Live_Subs.Contains (SK) then
                     Live_Subs.Include (SK);
                     Changed := True;
                     declare
                        PN : constant String := To_String (SU.Parent) & "." & To_String (SU.Name);
                     begin
                        for ST of SU.Stubs loop
                           Live_Stub_Keys.Include (To_Unbounded_String (PN & "." & To_String (ST)));
                        end loop;
                     end;
                  end if;
               end;
            end loop;
         end loop;
         for C in S.Subunits.Iterate loop
            if not Live_Subs.Contains (Unit_Maps.Key (C)) then
               Sub_Drop.Append (Unit_Maps.Key (C));
            end if;
         end loop;
         for SK of Sub_Drop loop
            S.Subunits.Delete (SK);
         end loop;
         -- Rebuild Gen_Sub_Time from live subunits only so orphaned subunits never cause false obsolescence
         S.Gen_Sub_Time.Clear;
         for C in S.Subunits.Iterate loop
            declare
               SU : constant Unit_Rec := Unit_Maps.Element (C);
               PR : constant Unbounded_String := To_Unbounded_String (Root_Of_Parent (To_String (SU.Parent)));
            begin
               if not S.Gen_Sub_Time.Contains (PR) or else SU.Seq > S.Gen_Sub_Time.Element (PR) then
                  S.Gen_Sub_Time.Include (PR, SU.Seq);
               end if;
            end;
         end loop;
      end;

      OK := True;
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
         for U of S.All_Units loop
            if U.Is_Main_Cand and then Is_Active_Unit (S, U) and then To_String (U.Obj_Path) = Main_Obj then
               S.Chosen_Main := U.Name;
            end if;
         end loop;
      end if;
      if Length (S.Chosen_Main) = 0 then
         for U of S.All_Units loop
            if U.Is_Main_Cand and then Is_Active_Unit (S, U) then
               S.Chosen_Main := U.Name;
            end if;
         end loop;
      end if;

      -- LRM 10.1(8): validate explicitly requested main unit
      if Main_Unit'Length > 0 then
         if Check_Only then
            if not S.Specs.Contains (S.Chosen_Main) and then not S.Bodies.Contains (S.Chosen_Main) then
               Fail_Msg ("binder error: unit '" & To_String (S.Chosen_Main) & "' not found in library");
               return;
            end if;
         else
            declare
               Main_Ok : constant Boolean :=
                 (S.Bodies.Contains (S.Chosen_Main) and then S.Bodies.Element (S.Chosen_Main).Is_Main_Cand)
                 or else (S.Specs.Contains (S.Chosen_Main) and then S.Specs.Element (S.Chosen_Main).Is_Main_Cand);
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
               if Length (UN) > 0 and then not S.Reachable.Contains (UN) then
                  S.Reachable.Include (UN);
                  Queue.Append (UN);
               end if;
            end Enqueue;
            procedure Enqueue_Deps (U : Unit_Rec) is
            begin
               for W of U.Withs loop Enqueue (W); end loop;
               for E of U.Elabs loop Enqueue (E); end loop;
            end Enqueue_Deps;
         begin
            S.Use_Reachable := True;
            Enqueue (S.Chosen_Main);
            while QIdx < Natural (Queue.Length) loop
               declare
                  Cur   : constant Unbounded_String := Queue.Element (QIdx);
                  Cur_S : constant String := To_String (Cur);
               begin
                  QIdx := QIdx + 1;
                  if S.Specs.Contains (Cur) then
                     Enqueue_Deps (S.Specs.Element (Cur));
                  end if;
                  if S.Bodies.Contains (Cur) then
                     Enqueue_Deps (S.Bodies.Element (Cur));
                  end if;
                  for SC in S.Subunits.Iterate loop
                     declare
                        SU : constant Unit_Rec := Unit_Maps.Element (SC);
                     begin
                        if Root_Of_Parent (To_String (SU.Parent)) = Cur_S then
                           Enqueue_Deps (SU);
                        end if;
                     end;
                  end loop;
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
         for W of U.Withs loop
            if S.Spec_Time.Contains (W) and then S.Spec_Time.Element (W) > U.Seq then
               Fail_Msg ("binder error: " & Label & " is obsolete (withed unit '" & To_String (W) & "' was recompiled)");
               return False;
            end if;
            if S.Specs.Contains (W) and then S.Specs.Element (W).Is_Gen
              and then S.Gen_Body_Time.Contains (W) and then S.Gen_Body_Time.Element (W) > U.Seq
              and then Is_Inst_Unit
            then
               Fail_Msg ("binder error: " & Label & " is obsolete (generic body '" & To_String (W) & "' was recompiled)");
               return False;
            end if;
         end loop;
         for G of U.Insts loop
            if To_String (G) /= Self_Unit then
               if S.Gen_Body_Time.Contains (G) and then S.Gen_Body_Time.Element (G) > U.Seq then
                  Fail_Msg ("binder error: " & Label & " is obsolete (instantiated generic body '" & To_String (G) & "' was compiled/recompiled)");
                  return False;
               end if;
               if S.Gen_Sub_Time.Contains (G) and then S.Gen_Sub_Time.Element (G) > U.Seq then
                  Fail_Msg ("binder error: " & Label & " is obsolete (subunit of instantiated generic '" & To_String (G) & "' was compiled/recompiled)");
                  return False;
               end if;
            end if;
         end loop;
         return True;
      end Check_Unit_Obsolescence;

      function Check_Stubs (Info : Unit_Rec; Parent_Name : String) return Boolean is
      begin
         for ST of Info.Stubs loop
            declare
               ST_Str   : constant String := To_String (ST);
               Full_Key : constant Unbounded_String := To_Unbounded_String (Parent_Name & "." & ST_Str);
            begin
               if not S.Subunits.Contains (Full_Key) then
                  Fail_Msg ("binder error: missing separate subunit '" & ST_Str & "' of '" & Parent_Name & "'");
                  return False;
               elsif S.Subunits.Element (Full_Key).Seq < Info.Seq then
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
      for C in S.Specs.Iterate loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            SP  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) and then not Is_Std (S, UN) and then SP.Req_Body then
               if not S.Bodies.Contains (Key) then
                  Fail_Msg ("binder error: missing body for library unit '" & UN & "'");
                  return;
               elsif S.Bodies.Element (Key).Seq < SP.Seq then
                  Fail_Msg ("binder error: obsolete body for recompiled unit '" & UN & "'");
                  return;
               end if;
            end if;
         end;
      end loop;

      -- 3b. LRM 10.3(5): obsolete specs, required/subp bodies, and subunits
      for C in S.Specs.Iterate loop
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
      end loop;

      for C in S.Bodies.Iterate loop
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
      end loop;

      for C in S.Subunits.Iterate loop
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
      end loop;

      -- 3c. Missing / obsolete separate subunits
      for C in S.Bodies.Iterate loop
         if Is_Reachable (S, Unit_Maps.Key (C)) then
            if not Check_Stubs (Unit_Maps.Element (C), To_String (Unit_Maps.Key (C))) then
               return;
            end if;
         end if;
      end loop;

      for C in S.Subunits.Iterate loop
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
      end loop;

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
         if S.EN_Idx.Contains (U_Key) and then S.EN_Idx.Contains (V_Key) then
            declare
               UI : constant Natural := S.EN_Idx.Element (U_Key);
               VI : constant Natural := S.EN_Idx.Element (V_Key);
            begin
               if UI = VI then
                  -- P3-5.15: Record self-edges so self-ELABORATE cycles are caught!
                  S.Has_Self_Cycle  := True;
                  S.Self_Cycle_Node := UI;
               else
                  declare
                     EK : constant Unsigned_64 := Shift_Left (Unsigned_64 (VI), 32) or Unsigned_64 (UI);
                  begin
                     if not S.Edge_Set.Contains (EK) then
                        S.Edge_Set.Include (EK);
                        S.Succ.Reference (VI).Append (UI);
                        S.In_Deg.Replace_Element (UI, S.In_Deg.Element (UI) + 1);
                     end if;
                  end;
               end if;
            end;
         end if;
      end Add_Prereq;

      procedure Add_Hard_Unit_Deps (U_Key : Unbounded_String; U : Unit_Rec) is
      begin
         for W of U.Withs loop
            Add_Prereq (U_Key, EKey (False, To_String (W)));
         end loop;
         for E of U.Elabs loop
            Add_Prereq (U_Key, EKey (False, To_String (E)));
            Add_Prereq (U_Key, EKey (True, To_String (E)));
         end loop;
      end Add_Hard_Unit_Deps;

      function Can_Reach (Src_I, Dst_I : Natural; N : Natural) return Boolean is
         Visited : array (0 .. Natural'Max (0, N)) of Boolean := (others => False);
         Queue   : Nat_Vecs.Vector;
         Head    : Natural := 0;
      begin
         if Src_I = Dst_I then
            return True;
         end if;
         Visited (Src_I) := True;
         Queue.Append (Src_I);
         while Head < Natural (Queue.Length) loop
            declare
               Cur : constant Natural := Queue.Element (Head);
            begin
               Head := Head + 1;
               for Nbr of S.Succ.Element (Cur) loop
                  if Nbr = Dst_I then
                     return True;
                  elsif not Visited (Nbr) then
                     Visited (Nbr) := True;
                     Queue.Append (Nbr);
                  end if;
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
         for G of Insts loop
            if To_String (G) /= Owner_Name then
               declare
                  V_Key : constant Unbounded_String := EKey (True, To_String (G));
               begin
                  if S.EN_Idx.Contains (U_Key) and then S.EN_Idx.Contains (V_Key) then
                     declare
                        UI : constant Natural := S.EN_Idx.Element (U_Key);
                        VI : constant Natural := S.EN_Idx.Element (V_Key);
                     begin
                        if UI /= VI and then not Can_Reach (UI, VI, N) then
                           Add_Prereq (U_Key, V_Key);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end loop;
      end Add_Soft_Inst_Deps;

      function Prio_Less (A, B : Natural) return Boolean is
         NA : constant ENode := S.ENodes.Element (A);
         NB : constant ENode := S.ENodes.Element (B);
         SA : constant String := To_String (NA.Name);
         SB : constant String := To_String (NB.Name);
         RA : constant Natural :=
           (if SA = "report" then 0 elsif Is_Support_Pkg (SA) then 1 elsif NA.Is_Gen then 2 else 3);
         RB : constant Natural :=
           (if SB = "report" then 0 elsif Is_Support_Pkg (SB) then 1 elsif NB.Is_Gen then 2 else 3);
      begin
         if RA /= RB then return RA < RB; end if;
         if NA.Is_Body /= NB.Is_Body then return not NA.Is_Body; end if;
         return SA < SB;
      end Prio_Less;
   begin
      OK := False;

      for C in S.Specs.Iterate loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            SP  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) then
               if not Is_Predefined_Unit (UN, S.User_Has_Std) then
                  S.Graph_Units.Include (Key);
                  if SP.Is_Gen and then UN /= "length_check" and then UN /= "enum_check" then
                     S.Gen_Units.Include (Key);
                     S.Pkg_Specs.Include (Key);
                  elsif (SP.Kind = UK_Pkg_Spec or else Is_Inst_Kind (SP.Kind)) and then not SP.Is_Gen then
                     S.Pkg_Specs.Include (Key);
                  end if;
               end if;
               for W of SP.Withs loop
                  All_Withs.Include (W);
               end loop;
            end if;
         end;
      end loop;

      for C in S.Bodies.Iterate loop
         declare
            Key : constant Unbounded_String := Unit_Maps.Key (C);
            UN  : constant String := To_String (Key);
            BD  : constant Unit_Rec := Unit_Maps.Element (C);
         begin
            if Is_Reachable (S, Key) then
               if not Is_Predefined_Unit (UN, S.User_Has_Std) then
                  S.Graph_Units.Include (Key);
                  S.Graph_Bodies.Include (Key);
                  if BD.Is_Gen and then UN /= "length_check" and then UN /= "enum_check" then
                     S.Gen_Units.Include (Key);
                     if S.Specs.Contains (Key) and then BD.Seq >= S.Specs.Element (Key).Seq then
                        S.Pkg_Bodies.Include (Key);
                     end if;
                  elsif BD.Kind = UK_Pkg_Body
                    and then S.Pkg_Specs.Contains (Key)
                    and then S.Specs.Contains (Key)
                    and then BD.Seq >= S.Specs.Element (Key).Seq
                  then
                     S.Pkg_Bodies.Include (Key);
                  elsif BD.Kind in UK_Proc_Body | UK_Func_Body
                    and then not BD.Is_Gen
                    and then S.Specs.Contains (Key)
                    and then S.Specs.Element (Key).Kind in UK_Proc_Spec | UK_Func_Spec
                  then
                     S.Subp_Elab_Units.Include (Key);
                  end if;
               end if;
               for W of BD.Withs loop
                  All_Withs.Include (W);
               end loop;
            end if;
         end;
      end loop;

      for C in S.Subunits.Iterate loop
         declare
            SU    : constant Unit_Rec := Unit_Maps.Element (C);
            PRoot : constant Unbounded_String := To_Unbounded_String (Root_Of_Parent (To_String (SU.Parent)));
         begin
            if Is_Reachable (S, PRoot) then
               for W of SU.Withs loop
                  All_Withs.Include (W);
               end loop;
            end if;
         end;
      end loop;

      -- Include external ACVC support packages (REPORT, FCNDECL, SPPRT13) if withed and not user-defined
      for Sup of Sup_Arr loop
         if All_Withs.Contains (Sup) and then not S.Specs.Contains (Sup) and then not S.Bodies.Contains (Sup) then
            S.Graph_Units.Include (Sup);
            S.Pkg_Specs.Include (Sup);
            if Support_Pkg_Has_Body (To_String (Sup)) then
               S.Graph_Bodies.Include (Sup);
               S.Pkg_Bodies.Include (Sup);
            end if;
         end if;
      end loop;

      for P of S.Graph_Units loop
         Sorted_Pkgs.Append (P);
      end loop;
      Str_Vecs_Sorting.Sort (Sorted_Pkgs);

      for P of Sorted_Pkgs loop
         S.EN_Idx.Insert (EKey (False, To_String (P)), Natural (S.ENodes.Length));
         S.ENodes.Append ((Is_Body   => False,
                           Emit_Call => S.Pkg_Specs.Contains (P),
                           Is_Gen    => S.Gen_Units.Contains (P),
                           Name      => P));
         if S.Graph_Bodies.Contains (P) then
            S.EN_Idx.Insert (EKey (True, To_String (P)), Natural (S.ENodes.Length));
            S.ENodes.Append ((Is_Body   => True,
                              Emit_Call => S.Pkg_Bodies.Contains (P),
                              Is_Gen    => S.Gen_Units.Contains (P),
                              Name      => P));
         end if;
      end loop;

      for I in 0 .. Natural (S.ENodes.Length) - 1 loop
         declare
            Empty_V : Nat_Vecs.Vector;
         begin
            S.Succ.Append (Empty_V);
            S.In_Deg.Append (0);
         end;
      end loop;

      for P of S.Graph_Bodies loop
         if S.Specs.Contains (P) or else (Is_Support_Pkg (To_String (P)) and then not S.Bodies.Contains (P)) then
            Add_Prereq (EKey (True, To_String (P)), EKey (False, To_String (P)));
         else
            -- Standalone subprogram body IS its own library declaration (LRM 10.5(2))
            Add_Prereq (EKey (False, To_String (P)), EKey (True, To_String (P)));
         end if;
      end loop;

      for C in S.Specs.Iterate loop
         if Is_Reachable (S, Unit_Maps.Key (C)) then
            Add_Hard_Unit_Deps (EKey (False, To_String (Unit_Maps.Key (C))), Unit_Maps.Element (C));
         end if;
      end loop;

      for C in S.Bodies.Iterate loop
         if Is_Reachable (S, Unit_Maps.Key (C)) then
            Add_Hard_Unit_Deps (EKey (True, To_String (Unit_Maps.Key (C))), Unit_Maps.Element (C));
         end if;
      end loop;

      for C in S.Subunits.Iterate loop
         declare
            SU    : constant Unit_Rec := Unit_Maps.Element (C);
            PRoot : constant String := Root_Of_Parent (To_String (SU.Parent));
         begin
            if Is_Reachable (S, To_Unbounded_String (PRoot)) then
               -- M12: A subunit of a standalone library subprogram `with`ing its own ancestor
               -- is redundant (LRM 10.1.1(4)/AI83-00232), not a circular dependency.
               for W of SU.Withs loop
                  if To_String (W) /= PRoot or else S.Specs.Contains (W) then
                     Add_Prereq (EKey (True, PRoot), EKey (False, To_String (W)));
                  end if;
               end loop;
               for E of SU.Elabs loop
                  Add_Prereq (EKey (True, PRoot), EKey (False, To_String (E)));
                  Add_Prereq (EKey (True, PRoot), EKey (True, To_String (E)));
               end loop;
            end if;
         end;
      end loop;

      -- Self-ELABORATE cycle guard (P3-5.15)
      if not Skip_Checks and then S.Has_Self_Cycle then
         Fail_Msg ("binder error: circular elaboration dependency involving '" &
                   To_String (S.ENodes.Element (S.Self_Cycle_Node).Name) & "'");
         return;
      end if;

      declare
         N    : constant Natural := Natural (S.ENodes.Length);
         Done : Bool_Vecs.Vector;
      begin
         if Add_Soft_Edges then
            -- W8.3: Soft elaboration edges for generic instantiations (elaborate generic body before instantiating unit if acyclic)
            for C in S.Specs.Iterate loop
               if Is_Reachable (S, Unit_Maps.Key (C)) then
                  declare
                     UN : constant String := To_String (Unit_Maps.Key (C));
                  begin
                     Add_Soft_Inst_Deps (EKey (False, UN), UN, Unit_Maps.Element (C).Insts, N);
                  end;
               end if;
            end loop;

            for C in S.Bodies.Iterate loop
               if Is_Reachable (S, Unit_Maps.Key (C)) then
                  declare
                     UN : constant String := To_String (Unit_Maps.Key (C));
                  begin
                     Add_Soft_Inst_Deps (EKey (True, UN), UN, Unit_Maps.Element (C).Insts, N);
                  end;
               end if;
            end loop;

            for C in S.Subunits.Iterate loop
               declare
                  SU    : constant Unit_Rec := Unit_Maps.Element (C);
                  PRoot : constant String := Root_Of_Parent (To_String (SU.Parent));
               begin
                  if Is_Reachable (S, To_Unbounded_String (PRoot)) then
                     Add_Soft_Inst_Deps (EKey (True, PRoot), PRoot, SU.Insts, N);
                  end if;
               end;
            end loop;
         end if;

         for I in 0 .. N - 1 loop
            Done.Append (False);
         end loop;

         -- Deterministic Kahn's topological sort + LRM 10.5 cycle detection (support packages elaborate first)
         while Natural (S.Order.Length) < N loop
            declare
               Pick : Integer := -1;
            begin
               for I in 0 .. N - 1 loop
                  if not Done.Element (I) and then S.In_Deg.Element (I) = 0 then
                     if Pick < 0 or else Prio_Less (I, Natural (Pick)) then
                        Pick := I;
                     end if;
                  end if;
               end loop;
               if Pick < 0 then
                  for I in 0 .. N - 1 loop
                     if not Done.Element (I) then
                        Pick := I;
                        exit;
                     end if;
                  end loop;
                  if not Skip_Checks and then Pick >= 0 then
                     Fail_Msg ("binder error: circular elaboration dependency involving '" &
                               To_String (S.ENodes.Element (Natural (Pick)).Name) & "'");
                     return;
                  end if;
               end if;
               exit when Pick < 0;
               Done.Replace_Element (Natural (Pick), True);
               S.Order.Append (Natural (Pick));
               for W of S.Succ.Element (Natural (Pick)) loop
                  if S.In_Deg.Element (W) > 0 then
                     S.In_Deg.Replace_Element (W, S.In_Deg.Element (W) - 1);
                  end if;
               end loop;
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
      F_Out     : Ada.Text_IO.File_Type;
   begin
      OK := False;
      for U of S.All_Units loop
         if Length (U.Obj_Path) > 0 then
            if not Obj_Seen.Contains (U.Obj_Path) then
               Obj_Seen.Include (U.Obj_Path);
               Obj_Order.Append (U.Obj_Path);
            end if;
            if not Live_Objs.Contains (U.Obj_Path)
              and then Is_Active_Unit (S, U)
              and then not U.Is_Gen
            then
               declare
                  Reach_Key : constant Unbounded_String :=
                    (if U.Kind = UK_Subunit
                     then To_Unbounded_String (Root_Of_Parent (To_String (U.Parent)))
                     else U.Name);
               begin
                  if Is_Reachable (S, Reach_Key) then
                     Live_Objs.Include (U.Obj_Path);
                  end if;
               end;
            end if;
         end if;
      end loop;

      Ada.Text_IO.Create (F_Out, Ada.Text_IO.Out_File, Objs_Out_Path);
      for ObjP of Obj_Order loop
         if Live_Objs.Contains (ObjP) then
            Ada.Text_IO.Put_Line (F_Out, To_String (ObjP));
         end if;
      end loop;
      Ada.Text_IO.Close (F_Out);
      OK := True;
   exception
      when others =>
         if Ada.Text_IO.Is_Open (F_Out) then
            Ada.Text_IO.Close (F_Out);
         end if;
         Fail_Msg ("binder error: failed to write object list: " & Objs_Out_Path);
   end Write_Live_Objects;

   -- =========================================================================
   -- Phase 6: Emit binder_main.pir via Pir_Emit
   -- =========================================================================

   procedure Emit_Binder_Main_Pir
     (S             : Binder_State;
      Target_Triple : String;
      Pir_Out_Path  : String;
      OK            : out Boolean)
   is
      E       : Pir_Emit.Emitter;
      Saved   : Pir_Emit.Func_Buffer;
      Step_No : Natural := 0;

      procedure Emit_Elab_Globals (Set : USet.Set; Sym_Pfx : String) is
      begin
         for U of Set loop
            declare
               Sym : constant String := Sym_Pfx & Ada_Sym_Util.Sanitize_Ada_Ident (To_String (U));
            begin
               Pir_Emit.Add_Global_Decl (E, Sym, "export " & Sym & " = global i8 = 0, align 1");
            end;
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
      OK := False;
      if Length (S.Chosen_Main) = 0 then
         Fail_Msg ("binder error: no parameterless main procedure found in library");
         return;
      end if;

      declare
         Main_Sym : constant String := Ada_Sym_Util.Main_Entry_Sym (To_String (S.Chosen_Main));
      begin
         Pir_Emit.Init (E, Target_Triple);
         Pir_Emit.Add_Extern_Func (E, "@__ada_global_master",
           "extern func @__ada_global_master() -> ptr cc ""c"" nounwind");
         Pir_Emit.Add_Extern_Func (E, "@__ada_master_activate",
           "extern func @__ada_master_activate(%m: ptr) -> void cc ""c""");
         Pir_Emit.Add_Extern_Func (E, "@__ada_master_activate_group",
           "extern func @__ada_master_activate_group(%m: ptr, %gid: i64) -> void cc ""c""");
         Pir_Emit.Add_Extern_Func (E, "@__ada_master_leave",
           "extern func @__ada_master_leave(%m: ptr) -> void cc ""c""");
         Pir_Emit.Add_Extern_Func (E, "@__ada_unhandled_exception",
           "extern func @__ada_unhandled_exception(%e: ptr) -> void cc ""c"" noreturn");
         Pir_Emit.Add_Extern_Func (E, Main_Sym,
           "extern func " & Main_Sym & "() -> void cc ""internal""");

         Emit_Elab_Globals (S.Gen_Units, "@ada_gelab__");
         Emit_Elab_Globals (S.Subp_Elab_Units, "@ada_selab__");

         Pir_Emit.Begin_Func (E, Saved, "export func @main() -> i32 cc ""c""");
         Pir_Emit.Emit_Inst (E, "%__gm = call @__ada_global_master()");

         for Idx of S.Order loop
            declare
               EN : constant ENode := S.ENodes.Element (Idx);
            begin
               if EN.Emit_Call and then EN.Is_Gen then
                  if EN.Is_Body then
                     Emit_Mark_Elab ("ge", "@ada_gelab__", To_String (EN.Name));
                  end if;
               elsif EN.Is_Body and then S.Subp_Elab_Units.Contains (EN.Name) then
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
                     if not EN.Is_Body and then not S.Pkg_Bodies.Contains (EN.Name)
                       and then S.Specs.Contains (EN.Name) and then S.Specs.Element (EN.Name).Has_Tasks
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

         Pir_Emit.Emit_Term (E, "invoke @__ada_master_activate(%__gm) then .run_main unwind .unhandled(exn)");
         Pir_Emit.Emit_Label (E, ".run_main");
         Pir_Emit.Emit_Term (E, "invoke " & Main_Sym & "() then .done unwind .unhandled(exn)");
         Pir_Emit.Emit_Label (E, ".done");
         Pir_Emit.Emit_Inst (E, "call @__ada_master_leave(%__gm)");
         Pir_Emit.Emit_Term (E, "ret 0");
         Pir_Emit.Emit_Label (E, ".unhandled", "%exn: ptr");
         Pir_Emit.Emit_Inst (E, "call @__ada_unhandled_exception(%exn)");
         Pir_Emit.Emit_Term (E, "unreachable");
         Pir_Emit.End_Func (E, Saved);

         Pir_Emit.Write_Module (E, Pir_Out_Path);
      end;

      OK := True;
   exception
      when others =>
         Fail_Msg ("binder error: failed to write binder PIR: " & Pir_Out_Path);
   end Emit_Binder_Main_Pir;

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
