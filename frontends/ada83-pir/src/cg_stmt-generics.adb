-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Containers.Hashed_Maps;
with Ada.Containers.Vectors;
with Ada.Strings.Fixed;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr; use Cg_Expr;
with Lib_Binder;

package body Cg_Stmt.Generics is

   -- Helper for Bind_Ext_Body_Items (H18/H19) and Tree_Uses_SS recursion guard (no unprotected global!)
   procedure Register_Ext_Gen_Task
     (Ctx       : in out Context;
      TS        : TREE;
      Src       : TREE;
      Exp_Pfx   : String;
      Ext_Tasks : in out Task_Maps.Map)
   is
      RTS : constant TREE := Resolve_Type_Spec (Subst_Tree (Ctx, TS));
   begin
      if Is_Void_Tree (RTS) or else KIND (RTS) /= DN_TASK_SPEC then
         return;
      end if;
      declare
         Saved_Pfx : constant Unbounded_String := Ctx.Gen_Export_Pfx;
         TK        : constant Unsigned_32 := Tree_Key (RTS);
         Had_Prev  : constant Boolean := Ctx.Tasks.Contains (TK);
         Prev_TI   : Task_Info;
         New_TI    : Task_Info;
      begin
         if Had_Prev then
            Prev_TI := Ctx.Tasks.Element (TK);
            Ctx.Tasks.Delete (TK);
         end if;
         Ctx.Gen_Export_Pfx := To_Unbounded_String (Exp_Pfx);
         Register_Task_Spec (Ctx, RTS, Parent_Subp => 0, Force_Rebind => True);
         Ctx.Gen_Export_Pfx := Saved_Pfx;
         if Ctx.Tasks.Contains (TK) then
            New_TI := Ctx.Tasks.Element (TK);
            if not Is_Void_Tree (Src) then
               declare
                  Nm : constant String := Qualified_Ada_Name (Src);
               begin
                  New_TI.Body_Fn := To_Unbounded_String (Gen_Body_Export_Sym (Exp_Pfx, Nm, GBK_Task_Body));
                  if Ctx.Enable_Checks then
                     New_TI.Elab_Flag     := To_Unbounded_String (Gen_Body_Export_Sym (Exp_Pfx, Nm, GBK_Task_Elab));
                     New_TI.Elab_Is_Local := False;
                     New_TI.Elab_Is_Tls   := False;
                  end if;
               end;
            end if;
            Ext_Tasks.Include (TK, New_TI);
         end if;
         if Had_Prev then
            Ctx.Tasks.Include (TK, Prev_TI);
         else
            Ctx.Tasks.Exclude (TK);
         end if;
      end;
   end Register_Ext_Gen_Task;

   -- P3-5.3: True when Item is a DN_STUB whose body is inlined from Ctx.Gen_Subunits
   function Find_Gen_Subunit_Body (Ctx : Context; Item : TREE) return TREE is
   begin
      if Is_Void_Tree (Item) or else Is_Void_Tree (D (AS_BODY, Item)) or else KIND (D (AS_BODY, Item)) /= DN_STUB then
         return CONST_VOID;
      end if;
      if KIND (Item) = DN_TASK_BODY then
         declare
            TB_Id   : constant TREE := D (AS_SOURCE_NAME, Item);
            Orig_TS : constant TREE := (if not Is_Void_Tree (TB_Id) then Resolve_Type_Spec (D (SM_TYPE_SPEC, TB_Id)) else CONST_VOID);
            Sub_TS  : constant TREE := (if not Is_Void_Tree (TB_Id) then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TB_Id)) else CONST_VOID);
         begin
            if not Is_Void_Tree (Orig_TS) and then Ctx.Gen_Subunits.Contains (Tree_Key (Orig_TS)) then
               return Ctx.Gen_Subunits.Element (Tree_Key (Orig_TS));
            elsif not Is_Void_Tree (Sub_TS) and then Ctx.Gen_Subunits.Contains (Tree_Key (Sub_TS)) then
               return Ctx.Gen_Subunits.Element (Tree_Key (Sub_TS));
            end if;
         end;
      elsif KIND (Item) in DN_SUBPROGRAM_BODY | DN_PACKAGE_BODY then
         declare
            Orig_Id : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
            Sub_Id  : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_Id));
         begin
            if not Is_Void_Tree (Orig_Id) and then Ctx.Gen_Subunits.Contains (Tree_Key (Orig_Id)) then
               return Ctx.Gen_Subunits.Element (Tree_Key (Orig_Id));
            elsif not Is_Void_Tree (Sub_Id) and then Ctx.Gen_Subunits.Contains (Tree_Key (Sub_Id)) then
               return Ctx.Gen_Subunits.Element (Tree_Key (Sub_Id));
            end if;
         end;
      end if;
      return CONST_VOID;
   end Find_Gen_Subunit_Body;

   function Is_Gen_Subunit_Stub (Ctx : Context; Item : TREE) return Boolean is
   begin
      return not Is_Void_Tree (Find_Gen_Subunit_Body (Ctx, Item));
   end Is_Gen_Subunit_Stub;

   -- P3-5.7: Verify a generic is truly a predefined RTL generic (not a user generic shadowing the same name!)
   function Is_RTL_Generic (Gen_Id : TREE) return Boolean is
      GN  : constant String := (if not Is_Void_Tree (Gen_Id) then Sym_Name (Gen_Id) else "");
      Reg : constant TREE :=
        (if not Is_Void_Tree (Gen_Id) and then KIND (Gen_Id) in CLASS_SOURCE_NAME
         then D (XD_REGION, Canonical_Def (Gen_Id)) else CONST_VOID);
   begin
      if Is_Void_Tree (Gen_Id) then
         return False;
      end if;
      if GN = "INTEGER_IO" or else GN = "FLOAT_IO" or else GN = "FIXED_IO" or else GN = "ENUMERATION_IO" then
         return Is_Predefined_Top_Pkg (Reg, "TEXT_IO");
      elsif GN = "SEQUENTIAL_IO" or else GN = "DIRECT_IO"
        or else GN = "UNCHECKED_DEALLOCATION" or else GN = "UNCHECKED_CONVERSION"
      then
         return Is_Predefined_Top_Decl (Gen_Id);
      end if;
      return False;
   end Is_RTL_Generic;

   -- =========================================================================
   -- Static-Link Capture Pre-Scan
   -- =========================================================================
   -- Walks nested subprograms inside Owner_Key to find any references to
   -- variables owned by Owner_Key (or ancestors), populating Captured_Vars.

   procedure Scan_Tree_For_Captures
     (Ctx           : in out Context;
      Node          : TREE;
      Current_Subp  : Unsigned_32;
      Owner_Map     : Var_Maps.Map;
      Parent_Map    : in out Subp_Maps.Map;
      Captured_Vars : in out Cap_Vecs.Vector;
      Nested_Subps  : in out U32_Vecs.Vector;
      Target_Owner  : Unsigned_32)
   is
      type Cap_Inst_Entry is record
         IK  : Unsigned_32 := 0;
         GId : TREE := CONST_VOID;
      end record;
      type Cap_Inst_Stack_Arr is array (1 .. 16) of Cap_Inst_Entry;
      Cap_Inst_Stack : Cap_Inst_Stack_Arr;
      Cap_Inst_Depth : Natural := 0;

      procedure Walk
        (Cur_Node   : TREE;
         Cur_Subp   : Unsigned_32;
         Cur_TDepth : Natural;
         Cur_Inst   : Unsigned_32;
         Cur_Gen_Id : TREE)
      is
         K : NODE_NAME;

         -- P6-W7.2: Compute full active instantiation path tag (e.g. "_gi<O1>_gi<In1>") for Var_Def
         -- so nested generic package instantiations in local scopes never collide in Gen_Cap_Slots!
         function Resolve_Cap_Inst_Path (Var_Def : TREE; C_Inst : Unsigned_32; C_Gen_Id : TREE) return String is
            Var_Gen : TREE := CONST_VOID;
            Cur     : TREE := Var_Def;
            Walk_G  : TREE := C_Gen_Id;
            Walk_I  : Unsigned_32 := C_Inst;

            function Build_Stack_Tag (Up_To : Natural) return String is
               Buf : Unbounded_String := Ctx.Gen_Inst_Tag;
            begin
               for K_I in 1 .. Up_To loop
                  Append (Buf, "_gi" & Img (Long_Long_Integer (Cap_Inst_Stack (K_I).IK)));
               end loop;
               return To_String (Buf);
            end Build_Stack_Tag;
         begin
            if C_Inst = 0 or else Is_Void_Tree (Var_Def) or else Is_Void_Tree (C_Gen_Id) then
               if C_Inst = 0 then
                  return "";
               end if;
               return To_String (Ctx.Gen_Inst_Tag) & "_gi" & Img (Long_Long_Integer (C_Inst));
            end if;
            for Hop in 1 .. 16 loop
               exit when Is_Void_Tree (Cur) or else KIND (Cur) not in CLASS_SOURCE_NAME;
               declare
                  Reg : constant TREE := D (XD_REGION, Cur);
               begin
                  exit when Is_Void_Tree (Reg) or else KIND (Reg) not in CLASS_SOURCE_NAME;
                  if KIND (Reg) = DN_GENERIC_ID then
                     Var_Gen := Canonical_Def (Reg);
                     exit;
                  end if;
                  Cur := Reg;
               end;
            end loop;
            if Is_Void_Tree (Var_Gen) then
               if Cap_Inst_Depth > 0 then
                  return Build_Stack_Tag (Cap_Inst_Depth);
               end if;
               return To_String (Ctx.Gen_Inst_Tag) & "_gi" & Img (Long_Long_Integer (C_Inst));
            end if;
            -- P3-5.1 / P6-W7.2: Match against active enclosing generic instantiation stack (full path!)
            for Idx in reverse 1 .. Cap_Inst_Depth loop
               declare
                  SG     : constant TREE := Cap_Inst_Stack (Idx).GId;
                  Can_S  : constant TREE := (if not Is_Void_Tree (SG) then Canonical_Def (SG) else CONST_VOID);
                  Orig_S : TREE := Can_S;
               begin
                  if not Is_Void_Tree (Can_S) and then Ctx.Generic_Decls.Contains (Tree_Key (Can_S)) then
                     declare
                        GD : constant TREE := Ctx.Generic_Decls.Element (Tree_Key (Can_S));
                     begin
                        if not Is_Void_Tree (GD) and then KIND (GD) = DN_GENERIC_DECL then
                           Orig_S := Canonical_Def (D (AS_SOURCE_NAME, GD));
                        end if;
                     end;
                  end if;
                  if Can_S = Var_Gen or else Orig_S = Var_Gen then
                     return Build_Stack_Tag (Idx);
                  end if;
               end;
            end loop;
            for Hop in 1 .. 16 loop
               exit when Is_Void_Tree (Walk_G) or else KIND (Walk_G) not in CLASS_SOURCE_NAME;
               declare
                  Can_G  : constant TREE := Canonical_Def (Walk_G);
                  Orig_G : TREE := Can_G;
               begin
                  if Ctx.Generic_Decls.Contains (Tree_Key (Can_G)) then
                     declare
                        GD : constant TREE := Ctx.Generic_Decls.Element (Tree_Key (Can_G));
                     begin
                        if not Is_Void_Tree (GD) and then KIND (GD) = DN_GENERIC_DECL then
                           Orig_G := Canonical_Def (D (AS_SOURCE_NAME, GD));
                        end if;
                     end;
                  end if;
                  if Can_G = Var_Gen or else Orig_G = Var_Gen then
                     return To_String (Ctx.Gen_Inst_Tag) & "_gi" & Img (Long_Long_Integer (Walk_I));
                  end if;
                  declare
                     Reg : constant TREE := D (XD_REGION, Can_G);
                  begin
                     if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID then
                        declare
                           UD : constant TREE := D (SM_UNIT_DESC, Reg);
                        begin
                           if not Is_Void_Tree (UD) and then KIND (UD) = DN_INSTANTIATION then
                              Walk_I := Tree_Key (Canonical_Def (Reg));
                              Walk_G := Canonical_Def (Get_Name_Defn (D (AS_NAME, UD)));
                           else
                              exit;
                           end if;
                        end;
                     else
                        exit;
                     end if;
                  end;
               end;
            end loop;
            if Cap_Inst_Depth > 0 then
               return Build_Stack_Tag (Cap_Inst_Depth);
            end if;
            return To_String (Ctx.Gen_Inst_Tag) & "_gi" & Img (Long_Long_Integer (C_Inst));
         end Resolve_Cap_Inst_Path;

         procedure Scan_Type_Bounds (Ty : TREE) is
            RT : TREE;
         begin
            if Cur_TDepth >= 3 or else Is_Void_Tree (Ty) then
               return;
            end if;
            RT := Subst_Resolve_Type (Ctx, Ty);
            if Is_Void_Tree (RT) then
               return;
            end if;
            case KIND (RT) is
               when DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED =>
                  declare
                     Rng : constant TREE := D (SM_RANGE, RT);
                  begin
                     if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                        Walk (D (AS_EXP1, Rng), Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                        Walk (D (AS_EXP2, Rng), Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                     elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE_ATTRIBUTE then
                        -- P6-W7.9: Also scan DN_RANGE_ATTRIBUTE prefix & dim expression for captured variables!
                        Walk (D (AS_NAME, Rng), Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                        Walk (D (AS_EXP, Rng), Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                     end if;
                  end;
               when DN_ARRAY =>
                  Scan_Type_Bounds (D (SM_COMP_TYPE, RT));
                  declare
                     IS_N : constant TREE := D (SM_INDEX_S, RT);
                  begin
                     if not Is_Void_Tree (IS_N) then
                        declare
                           IL : SEQ_TYPE := LIST (IS_N);
                           IT : TREE;
                        begin
                           while not IS_EMPTY (IL) loop
                              POP (IL, IT);
                              if not Is_Void_Tree (IT) and then KIND (IT) = DN_INDEX then
                                 Scan_Type_Bounds (D (SM_TYPE_SPEC, IT));
                              else
                                 Scan_Type_Bounds (IT);
                              end if;
                           end loop;
                        end;
                     end if;
                  end;
               when DN_CONSTRAINED_ARRAY =>
                  Scan_Type_Bounds (Base_Type_Spec (RT));
                  declare
                     IS_N : constant TREE := D (SM_INDEX_SUBTYPE_S, RT);
                  begin
                     if not Is_Void_Tree (IS_N) then
                        declare
                           IL : SEQ_TYPE := LIST (IS_N);
                           IT : TREE;
                        begin
                           while not IS_EMPTY (IL) loop
                              POP (IL, IT);
                              Scan_Type_Bounds (IT);
                           end loop;
                        end;
                     end if;
                  end;
               when DN_ACCESS | DN_CONSTRAINED_ACCESS =>
                  Scan_Type_Bounds (D (SM_DESIG_TYPE, RT));
               when DN_RECORD =>
                  declare
                     DS_N : constant TREE := D (SM_DISCRIMINANT_S, RT);
                     CL_N : constant TREE := D (SM_COMP_LIST, RT);
                  begin
                     if not Is_Void_Tree (DS_N) then
                        Walk (DS_N, Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                     end if;
                     if not Is_Void_Tree (CL_N) then
                        Walk (CL_N, Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                     end if;
                  end;
               when DN_CONSTRAINED_RECORD =>
                  Walk (D (SM_NORMALIZED_DSCRMT_S, RT), Cur_Subp, Cur_TDepth + 1, Cur_Inst, Cur_Gen_Id);
                  Scan_Type_Bounds (Base_Type_Spec (RT));
               when others =>
                  null;
            end case;
         end Scan_Type_Bounds;

         procedure Bind_Enclosing_Gen_Insts (G_Id : TREE) is
            Regs  : Enclosing_Inst_Array;
            NRegs : Natural;
         begin
            Collect_Enclosing_Gen_Insts (G_Id, Regs, NRegs);
            for I in reverse 1 .. NRegs loop
               declare
                  RP    : constant TREE := Regs (I);
                  UD    : constant TREE := D (SM_UNIT_DESC, RP);
                  O_Gen : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UD)));
               begin
                  Bind_Generic_Formals_Subst (Ctx, O_Gen, UD, Types_Only => False);
                  Map_Generic_Pkg_Spec_Ids (Ctx, O_Gen, D (SM_SPEC, RP));
               end;
            end loop;
         end Bind_Enclosing_Gen_Insts;

         procedure Register_Nested_Child (CK : Unsigned_32) is
            Found_N : Boolean := False;
         begin
            for NK of Nested_Subps loop
               if NK = CK then Found_N := True; exit; end if;
            end loop;
            if not Found_N then
               Nested_Subps.Append (CK);
            end if;
            if not Parent_Map.Contains (CK) then
               declare
                  SI : Subp_Info;
               begin
                  SI.Parent_Subp := Cur_Subp;
                  Parent_Map.Insert (CK, SI);
               end;
            else
               declare
                  SI : Subp_Info := Parent_Map.Element (CK);
               begin
                  SI.Parent_Subp := Cur_Subp;
                  Parent_Map.Replace (CK, SI);
               end;
            end if;
         end Register_Nested_Child;
      begin
         if Is_Void_Tree (Cur_Node) or else Cur_Node.TPG <= 0 or else Cur_Node.TLN = 0 then
            return;
         end if;
         K := KIND (Cur_Node);
         if K not in CLASS_ALL_SOURCE then
            return;
         end if;

         if K = DN_USED_OBJECT_ID or else K = DN_USED_NAME_ID then
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Cur_Node)));
               DK  : constant Unsigned_32 := Tree_Key (Def);
            begin
               if Cur_Subp /= Target_Owner then
                  if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME then
                     Scan_Type_Bounds (D (SM_TYPE_SPEC, Def));
                  elsif not Is_Void_Tree (Def) and then KIND (Def) in CLASS_OBJECT_NAME then
                     Scan_Type_Bounds (D (SM_OBJ_TYPE, Def));
                  end if;
               end if;
               if Cur_Subp /= Target_Owner and then Owner_Map.Contains (DK) then
                  declare
                     V        : constant Var_Info := Owner_Map.Element (DK);
                     Eff_Path : constant String :=
                       (if V.Captured_Slot = 1 then Resolve_Cap_Inst_Path (Def, Cur_Inst, Cur_Gen_Id) else "");
                     Eff_PH   : constant Unsigned_64 :=
                       (if Eff_Path'Length > 0 then Gen_Env_Key (Eff_Path, 0) else 0);
                     Eff_CK   : constant Unsigned_64 :=
                       (if Eff_Path'Length > 0 then Gen_Env_Key (Eff_Path, DK) else 0);
                  begin
                     if V.Owner_Subp = Target_Owner then
                        declare
                           Found : Boolean := False;
                        begin
                           for E of Captured_Vars loop
                              if E.Var_Key = DK and then E.Path_Hash = Eff_PH and then E.Cap_Key = Eff_CK then
                                 Found := True;
                                 exit;
                              end if;
                           end loop;
                           if not Found then
                              Captured_Vars.Append ((Var_Key => DK, Path_Hash => Eff_PH, Cap_Key => Eff_CK));
                           end if;
                        end;
                        -- Mark Cur_Subp and its ancestors up to Target_Owner as needing SL
                        declare
                           Walk_K : Unsigned_32 := Cur_Subp;
                        begin
                           for Step in 1 .. 16 loop
                              exit when Walk_K = 0 or else Walk_K = Target_Owner;
                              exit when not Parent_Map.Contains (Walk_K);
                              declare
                                 SI : Subp_Info := Parent_Map.Element (Walk_K);
                              begin
                                 SI.Needs_SL := True;
                                 Parent_Map.Replace (Walk_K, SI);
                                 Walk_K := SI.Parent_Subp;
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               end if;
            end;
            return;
         end if;

         if K = DN_SUBPROG_ENTRY_DECL then
            declare
               UK : constant TREE := D (AS_UNIT_KIND, Cur_Node);
            begin
               if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                  declare
                     Inst_Id   : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Cur_Node));
                     IK        : constant Unsigned_32 := Tree_Key (Inst_Id);
                     Gen_Id    : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UK)));
                     Saved_Sub : constant Tree_Maps.Map := Ctx.Generic_Subst;
                  begin
                     if IK /= 0 and then IK /= Cur_Subp then
                        Register_Nested_Child (IK);
                        Walk (D (SM_DECL_S, UK), IK, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                        Bind_Enclosing_Gen_Insts (Gen_Id);
                        Bind_Generic_Formals_Subst (Ctx, Gen_Id, UK, Types_Only => False);
                        declare
                           GB : constant TREE := Resolve_Generic_Body (Ctx, Gen_Id);
                        begin
                           if not Is_Void_Tree (GB) and then KIND (GB) = DN_SUBPROGRAM_BODY then
                              declare
                                 Saved_D : constant Natural := Cap_Inst_Depth;
                              begin
                                 if Cap_Inst_Depth < Cap_Inst_Stack'Last then
                                    Cap_Inst_Depth := Cap_Inst_Depth + 1;
                                    Cap_Inst_Stack (Cap_Inst_Depth) := (IK => IK, GId => Gen_Id);
                                 end if;
                                 Walk (D (AS_BODY, GB), IK, Cur_TDepth, IK, Gen_Id);
                                 Cap_Inst_Depth := Saved_D;
                              end;
                           end if;
                        end;
                        Ctx.Generic_Subst := Saved_Sub;
                        return;
                     end if;
                  end;
               end if;
            end;
         end if;

         if K = DN_PACKAGE_DECL then
            declare
               UK : constant TREE := D (AS_UNIT_KIND, Cur_Node);
            begin
               if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                  declare
                     PID       : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Cur_Node));
                     PIK       : constant Unsigned_32 := Tree_Key (PID);
                     Gen_Id    : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UK)));
                     GB        : TREE := CONST_VOID;
                     Saved_Sub : constant Tree_Maps.Map := Ctx.Generic_Subst;
                  begin
                     -- Packages do not have their own static-link frame; scan their decls & generic body under Cur_Subp!
                     Walk (D (SM_DECL_S, UK), Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                     declare
                        Saved_D : constant Natural := Cap_Inst_Depth;
                     begin
                        if Cap_Inst_Depth < Cap_Inst_Stack'Last then
                           Cap_Inst_Depth := Cap_Inst_Depth + 1;
                           Cap_Inst_Stack (Cap_Inst_Depth) := (IK => PIK, GId => Gen_Id);
                        end if;
                        Walk (D (SM_SPEC, PID), Cur_Subp, Cur_TDepth, PIK, Gen_Id);
                        Bind_Enclosing_Gen_Insts (Gen_Id);
                        Bind_Generic_Formals_Subst (Ctx, Gen_Id, UK, Types_Only => False);
                        Map_Generic_Pkg_Spec_Ids (Ctx, Gen_Id, D (SM_SPEC, PID));
                        GB := Resolve_Generic_Body (Ctx, Gen_Id);
                        if not Is_Void_Tree (GB) then
                           if KIND (GB) = DN_PACKAGE_BODY then
                              Walk (D (AS_BODY, GB), Cur_Subp, Cur_TDepth, PIK, Gen_Id);
                           else
                              Walk (GB, Cur_Subp, Cur_TDepth, PIK, Gen_Id);
                           end if;
                        end if;
                        Cap_Inst_Depth := Saved_D;
                     end;
                     Ctx.Generic_Subst := Saved_Sub;
                     return;
                  end;
               end if;
            end;
         end if;

         if K = DN_INSTANTIATION then
            Walk (D (SM_DECL_S, Cur_Node), Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
         end if;

         if K = DN_TASK_BODY then
            declare
               TB_Id  : constant TREE := D (AS_SOURCE_NAME, Cur_Node);
               TS     : constant TREE := (if not Is_Void_Tree (TB_Id) then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TB_Id)) else CONST_VOID);
               TK     : constant Unsigned_32 := (if not Is_Void_Tree (TS) then Tree_Key (TS) else 0);
               Sub_B  : constant TREE := Find_Gen_Subunit_Body (Ctx, Cur_Node);
               Scan_B : constant TREE := (if not Is_Void_Tree (Sub_B) then D (AS_BODY, Sub_B) else D (AS_BODY, Cur_Node));
            begin
               if TK /= 0 and then TK /= Cur_Subp then
                  Register_Nested_Child (TK);
                  Walk (D (SM_DECL_S, TS), TK, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                  Walk (Scan_B, TK, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                  return;
               end if;
            end;
         end if;

         if K = DN_PACKAGE_BODY then
            declare
               Orig_P : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Cur_Node));
               Sub_B  : constant TREE := Find_Gen_Subunit_Body (Ctx, Cur_Node);
            begin
               -- P3-5.1: Skip uninstantiated nested generic package bodies during outer capture scan
               if not Is_Void_Tree (Orig_P) and then KIND (Orig_P) = DN_GENERIC_ID then
                  return;
               end if;
               if not Is_Void_Tree (Sub_B) then
                  Walk (D (AS_BODY, Sub_B), Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                  return;
               end if;
            end;
         end if;

         if K = DN_SUBPROGRAM_BODY then
            -- P3-5.1: Skip uninstantiated nested generic subprogram bodies during outer capture scan
            declare
               Orig_S : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Cur_Node));
               Sub_B  : constant TREE := Find_Gen_Subunit_Body (Ctx, Cur_Node);
            begin
               if not Is_Void_Tree (Orig_S) and then KIND (Orig_S) = DN_GENERIC_ID then
                  return;
               end if;
               -- LRM 10.2 (c83022g): external separate subunit stubs never receive a parent static link;
               -- P3-5.3: inlined generic subunit stubs DO participate in capture analysis!
               if not Is_Void_Tree (D (AS_BODY, Cur_Node)) and then KIND (D (AS_BODY, Cur_Node)) = DN_STUB and then Is_Void_Tree (Sub_B) then
                  return;
               end if;
               declare
                  Subp_Id : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_S));
                  SK      : constant Unsigned_32 := Tree_Key (Subp_Id);
                  Scan_B  : constant TREE := (if not Is_Void_Tree (Sub_B) then D (AS_BODY, Sub_B) else D (AS_BODY, Cur_Node));
               begin
                  if SK /= Cur_Subp then
                     Register_Nested_Child (SK);
                     Walk (D (AS_HEADER, Cur_Node), SK, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                     Walk (Scan_B, SK, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
                     return;
                  end if;
               end;
            end;
         end if;

         if KIND (Cur_Node) in DN_PROCEDURE_CALL | DN_FUNCTION_CALL | DN_ENTRY_CALL then
            Walk (D (AS_NAME, Cur_Node), Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
            declare
               NPS : constant TREE := D (SM_NORMALIZED_PARAM_S, Cur_Node);
            begin
               if not Is_Void_Tree (NPS) then
                  Walk (NPS, Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
               else
                  Walk (D (AS_GENERAL_ASSOC_S, Cur_Node), Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
               end if;
            end;
            return;
         end if;

         if ARITY (Cur_Node) = ARBITRARY then
            declare
               L    : SEQ_TYPE := LIST (Cur_Node);
               Item : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, Item);
                  Walk (Item, Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
               end loop;
            end;
         else
            for I in 1 .. ARITIES'Pos (ARITY (Cur_Node)) loop
               Walk (DABS (I, Cur_Node), Cur_Subp, Cur_TDepth, Cur_Inst, Cur_Gen_Id);
            end loop;
         end if;
      end Walk;
   begin
      Walk (Node, Current_Subp, 0, 0, CONST_VOID);
   end Scan_Tree_For_Captures;

   -- =========================================================================
   -- Secondary Stack Pre-Scan
   -- =========================================================================

   function Tree_Uses_SS_Rec (Ctx : in out Context; Node : TREE; Gen_Depth : Natural) return Boolean is
      K : NODE_NAME;
   begin
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
         return False;
      end if;
      K := KIND (Node);
      if K not in CLASS_ALL_SOURCE or else K = DN_SUBPROGRAM_BODY or else K = DN_TASK_BODY then
         return False;
      end if;

      if K = DN_FUNCTION_CALL or else K = DN_NULLARY_CALL then
         declare
            ET : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
         begin
            if not Is_Void_Tree (ET) then
               declare
                  TI : constant Type_Info := Get_Type_Info (Ctx, ET);
               begin
                  if TI.Kind = TK_Unconstrained_Array
                    or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                  then
                     return True;
                  end if;
               end;
            end if;
            declare
               NN : TREE := D (AS_NAME, Node);
            begin
               if not Is_Void_Tree (NN) then
                  if KIND (NN) = DN_SELECTED then
                     NN := D (AS_DESIGNATOR, NN);
                  end if;
                  if KIND (NN) = DN_USED_OP then
                     if not Is_Void_Tree (ET) and then Is_Array_Type (ET) then
                        -- P6-W7.5: Any array operator (builtin, renamed, or generic formal) may allocate on SS!
                        return True;
                     end if;
                     declare
                        Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, NN)));
                     begin
                        if not Is_Void_Tree (Def) and then KIND (Def) = DN_BLTN_OPERATOR_ID then
                           declare
                              Op_C : constant Integer := DI (SM_OPERATOR, Def);
                           begin
                              if Op_C = 19 then
                                 return True;
                              end if;
                           end;
                        end if;
                     end;
                  elsif not Is_Void_Tree (ET) and then Is_Array_Type (ET)
                    and then KIND (NN) in DN_USED_OBJECT_ID | DN_USED_NAME_ID
                  then
                     declare
                        Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, NN)));
                     begin
                        if not Is_Void_Tree (Def) and then KIND (Def) in DN_FUNCTION_ID | DN_OPERATOR_ID then
                           if KIND (Def) = DN_OPERATOR_ID then
                              return True;
                           elsif not Is_Void_Tree (D (SM_UNIT_DESC, Def)) then
                              if KIND (D (SM_UNIT_DESC, Def)) = DN_RENAMES_UNIT then
                                 return True;
                              elsif KIND (D (SM_UNIT_DESC, Def)) = DN_INSTANTIATION then
                                 declare
                                    GId : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, D (SM_UNIT_DESC, Def))));
                                 begin
                                    if Is_RTL_Generic (GId) and then Sym_Name (GId) = "UNCHECKED_CONVERSION" then
                                       return True;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end if;
                     end;
                  end if;
               end if;
            end;
         end;
         if K = DN_FUNCTION_CALL and then not Is_Void_Tree (D (SM_NORMALIZED_PARAM_S, Node)) then
            if Tree_Uses_SS_Rec (Ctx, D (SM_NORMALIZED_PARAM_S, Node), Gen_Depth) then
               return True;
            end if;
         end if;
      elsif K in DN_PROCEDURE_CALL | DN_ENTRY_CALL then
         if not Is_Void_Tree (D (SM_NORMALIZED_PARAM_S, Node)) then
            if Tree_Uses_SS_Rec (Ctx, D (SM_NORMALIZED_PARAM_S, Node), Gen_Depth) then
               return True;
            end if;
         end if;
      elsif K = DN_AGGREGATE or else K = DN_QUALIFIED_ALLOCATOR then
         return True;
      elsif K = DN_ATTRIBUTE then
         declare
            AD : constant TREE := D (AS_USED_NAME_ID, Node);
         begin
            if not Is_Void_Tree (AD) and then Sym_Name (AD) = "IMAGE" then
               return True;
            end if;
         end;
      elsif K = DN_INSTANTIATION then
         -- P6-W7.5: Walk normalized generic instantiation actuals/defaults (SM_DECL_S) not in DABS!
         if Tree_Uses_SS_Rec (Ctx, D (SM_DECL_S, Node), Gen_Depth) then
            return True;
         end if;
      elsif K = DN_PACKAGE_DECL then
         declare
            UK : constant TREE := D (AS_UNIT_KIND, Node);
         begin
            if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
               if Tree_Uses_SS_Rec (Ctx, D (SM_DECL_S, UK), Gen_Depth) then
                  return True;
               end if;
               declare
                  PID    : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Node));
                  ISpec  : constant TREE := (if not Is_Void_Tree (PID) then D (SM_SPEC, PID) else CONST_VOID);
                  Gen_Id : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UK)));
                  GB     : constant TREE := (if Gen_Depth < 8 then Resolve_Generic_Body (Ctx, Gen_Id) else CONST_VOID);
               begin
                  if not Is_Void_Tree (ISpec) and then KIND (ISpec) = DN_PACKAGE_SPEC then
                     if Tree_Uses_SS_Rec (Ctx, D (AS_DECL_S1, ISpec), Gen_Depth)
                       or else Tree_Uses_SS_Rec (Ctx, D (AS_DECL_S2, ISpec), Gen_Depth)
                     then
                        return True;
                     end if;
                  end if;
                  if not Is_Void_Tree (GB) then
                     declare
                        BB : constant TREE := (if KIND (GB) = DN_PACKAGE_BODY then D (AS_BODY, GB) else GB);
                     begin
                        if not Is_Void_Tree (BB) and then KIND (BB) = DN_BLOCK_BODY then
                           if Tree_Uses_SS_Rec (Ctx, BB, Gen_Depth + 1) then
                              return True;
                           end if;
                        end if;
                     end;
                  end if;
               end;
               return False;
            end if;
         end;
      elsif K = DN_PACKAGE_BODY then
         declare
            SN_P  : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Node));
            Sub_P : constant TREE := Find_Gen_Subunit_Body (Ctx, Node);
         begin
            if not Is_Void_Tree (SN_P) and then KIND (SN_P) = DN_GENERIC_ID then
               return False;
            elsif not Is_Void_Tree (Sub_P) then
               return Tree_Uses_SS_Rec (Ctx, D (AS_BODY, Sub_P), Gen_Depth);
            end if;
         end;
      elsif K = DN_VARIABLE_DECL or else K = DN_CONSTANT_DECL then
         declare
            NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, Node));
            ID : TREE;
         begin
            if not IS_EMPTY (NS) then
               POP (NS, ID);
               declare
                  TI : constant Type_Info := Get_Type_Info (Ctx, D (SM_OBJ_TYPE, ID));
               begin
                  if TI.Kind = TK_Unconstrained_Array
                    or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end if;

      if ARITY (Node) = ARBITRARY then
         declare
            L    : SEQ_TYPE := LIST (Node);
            Item : TREE;
         begin
            while not IS_EMPTY (L) loop
               POP (L, Item);
               if Tree_Uses_SS_Rec (Ctx, Item, Gen_Depth) then
                  return True;
               end if;
            end loop;
         end;
      else
         for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
            if Tree_Uses_SS_Rec (Ctx, DABS (I, Node), Gen_Depth) then
               return True;
            end if;
         end loop;
      end if;
      return False;
   end Tree_Uses_SS_Rec;

   function Tree_Uses_SS (Ctx : in out Context; Node : TREE) return Boolean is
   begin
      return Tree_Uses_SS_Rec (Ctx, Node, 0);
   end Tree_Uses_SS;

   -- =========================================================================
   -- Generic Spec Declaration ID Mapping
   -- =========================================================================

   procedure Map_Decl_List_Ids
     (Ctx     : in out Context;
      Gen_DS  : TREE;
      Inst_DS : TREE)
   is
      GL, IL : SEQ_TYPE;
      GD, ID : TREE;

      function Pop_Next_Decl (L : in out SEQ_TYPE; Item : out TREE) return Boolean is
      begin
         while not IS_EMPTY (L) loop
            POP (L, Item);
            if not Is_Void_Tree (Item) and then KIND (Item) not in DN_PRAGMA | DN_USE then
               return True;
            end if;
         end loop;
         Item := CONST_VOID;
         return False;
      end Pop_Next_Decl;
   begin
      if Is_Void_Tree (Gen_DS) or else Is_Void_Tree (Inst_DS) then
         return;
      end if;
      GL := LIST (Gen_DS);
      IL := LIST (Inst_DS);
      while Pop_Next_Decl (GL, GD) and then Pop_Next_Decl (IL, ID) loop
         case KIND (GD) is
            when DN_RENAMES_EXC_DECL | DN_RENAMES_OBJ_DECL =>
               if KIND (ID) = KIND (GD) then
                  declare
                     GN   : constant TREE := D (AS_SOURCE_NAME, GD);
                     IN_N : constant TREE := D (AS_SOURCE_NAME, ID);
                  begin
                     if not Is_Void_Tree (GN) and then not Is_Void_Tree (IN_N) then
                        Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (GN)), Canonical_Def (IN_N));
                        Ctx.Generic_Subst.Include (Tree_Key (GN), Canonical_Def (IN_N));
                     end if;
                  end;
               end if;
            when DN_VARIABLE_DECL | DN_CONSTANT_DECL | DN_EXCEPTION_DECL =>
               if KIND (ID) = KIND (GD) then
                  declare
                     GNS      : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, GD));
                     INS      : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, ID));
                     GN, IN_N : TREE;
                  begin
                     while not IS_EMPTY (GNS) and then not IS_EMPTY (INS) loop
                        POP (GNS, GN); POP (INS, IN_N);
                        Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (GN)), Canonical_Def (IN_N));
                        Ctx.Generic_Subst.Include (Tree_Key (GN), Canonical_Def (IN_N));
                     end loop;
                  end;
               end if;
            when DN_TYPE_DECL | DN_SUBTYPE_DECL =>
               if KIND (ID) = KIND (GD) then
                  declare
                     GN   : constant TREE := D (AS_SOURCE_NAME, GD);
                     IN_N : constant TREE := D (AS_SOURCE_NAME, ID);
                     GT   : constant TREE := D (SM_TYPE_SPEC, GN);
                     IT   : constant TREE := D (SM_TYPE_SPEC, IN_N);
                  begin
                     Ctx.Generic_Subst.Include (Tree_Key (GN), IN_N);
                     if not Is_Void_Tree (GT) and then not Is_Void_Tree (IT) then
                        Ctx.Generic_Subst.Include (Tree_Key (GT), IT);
                        declare
                           RGT : constant TREE := Resolve_Type_Spec (GT);
                           RIT : constant TREE := Resolve_Type_Spec (IT);
                           procedure Map_Disc_Pair (Src_T : TREE; Dst_T : TREE) is
                           begin
                              if not Is_Void_Tree (Src_T) and then not Is_Void_Tree (Dst_T)
                                and then KIND (Src_T) in DN_RECORD | DN_PRIVATE | DN_L_PRIVATE
                                and then KIND (Dst_T) in DN_RECORD | DN_PRIVATE | DN_L_PRIVATE
                                and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, Src_T))
                                and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, Dst_T))
                              then
                                 declare
                                    GL_D       : SEQ_TYPE := LIST (D (SM_DISCRIMINANT_S, Src_T));
                                    IL_D       : SEQ_TYPE := LIST (D (SM_DISCRIMINANT_S, Dst_T));
                                    GD_D, ID_D : TREE;
                                 begin
                                    while not IS_EMPTY (GL_D) and then not IS_EMPTY (IL_D) loop
                                       POP (GL_D, GD_D); POP (IL_D, ID_D);
                                       if KIND (GD_D) = DN_DSCRMT_DECL and then KIND (ID_D) = DN_DSCRMT_DECL then
                                          declare
                                             GNS      : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, GD_D));
                                             INS      : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, ID_D));
                                             GDI, IDI : TREE;
                                          begin
                                             while not IS_EMPTY (GNS) and then not IS_EMPTY (INS) loop
                                                POP (GNS, GDI); POP (INS, IDI);
                                                Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (GDI)), Canonical_Def (IDI));
                                                Ctx.Generic_Subst.Include (Tree_Key (GDI), Canonical_Def (IDI));
                                             end loop;
                                          end;
                                       end if;
                                    end loop;
                                 end;
                              end if;
                           end Map_Disc_Pair;
                           procedure Map_Comp_List_Pair (Src_CL, Dst_CL : TREE) is
                           begin
                              if Is_Void_Tree (Src_CL) or else Is_Void_Tree (Dst_CL) then return; end if;
                              Map_Decl_List_Ids (Ctx, D (AS_DECL_S, Src_CL), D (AS_DECL_S, Dst_CL));
                              declare
                                 SVP : constant TREE := D (AS_VARIANT_PART, Src_CL);
                                 DVP : constant TREE := D (AS_VARIANT_PART, Dst_CL);
                              begin
                                 if not Is_Void_Tree (SVP) and then KIND (SVP) = DN_VARIANT_PART
                                   and then not Is_Void_Tree (DVP) and then KIND (DVP) = DN_VARIANT_PART
                                   and then not Is_Void_Tree (D (AS_VARIANT_S, SVP))
                                   and then not Is_Void_Tree (D (AS_VARIANT_S, DVP))
                                 then
                                    declare
                                       SVL    : SEQ_TYPE := LIST (D (AS_VARIANT_S, SVP));
                                       DVL    : SEQ_TYPE := LIST (D (AS_VARIANT_S, DVP));
                                       SV, DV : TREE;
                                    begin
                                       while not IS_EMPTY (SVL) and then not IS_EMPTY (DVL) loop
                                          POP (SVL, SV); POP (DVL, DV);
                                          if KIND (SV) = DN_VARIANT and then KIND (DV) = DN_VARIANT then
                                             Map_Comp_List_Pair (D (AS_COMP_LIST, SV), D (AS_COMP_LIST, DV));
                                          end if;
                                       end loop;
                                    end;
                                 end if;
                              end;
                           end Map_Comp_List_Pair;
                        begin
                           Map_Disc_Pair (GT, IT);
                           Map_Disc_Pair (GT, RIT);
                           Map_Disc_Pair (RGT, RIT);
                           if not Is_Void_Tree (RGT) and then KIND (RGT) = DN_RECORD
                             and then not Is_Void_Tree (RIT) and then KIND (RIT) = DN_RECORD
                           then
                              Map_Comp_List_Pair (D (SM_COMP_LIST, RGT), D (SM_COMP_LIST, RIT));
                           end if;
                        end;
                     end if;
                  end;
               end if;
            when DN_SUBPROG_ENTRY_DECL =>
               if KIND (ID) = DN_SUBPROG_ENTRY_DECL then
                  declare
                     Raw_GN : constant TREE := D (AS_SOURCE_NAME, GD);
                     GN     : constant TREE := Canonical_Def (Raw_GN);
                     IN_N   : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, ID));
                  begin
                     if not Is_Void_Tree (GN) and then not Is_Void_Tree (IN_N) then
                        Ctx.Generic_Subst.Include (Tree_Key (GN), IN_N);
                        Ctx.Generic_Subst.Include (Tree_Key (Raw_GN), IN_N);
                     end if;
                  end;
               end if;
            when DN_PACKAGE_DECL =>
               if KIND (ID) = DN_PACKAGE_DECL then
                  declare
                     Raw_GN : constant TREE := D (AS_SOURCE_NAME, GD);
                     GN     : constant TREE := Canonical_Def (Raw_GN);
                     IN_N   : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, ID));
                     GSpec  : constant TREE := D (SM_SPEC, GN);
                     ISpec  : constant TREE := D (SM_SPEC, IN_N);
                  begin
                     Ctx.Generic_Subst.Include (Tree_Key (GN), IN_N);
                     Ctx.Generic_Subst.Include (Tree_Key (Raw_GN), IN_N);
                     if not Is_Void_Tree (GSpec) and then KIND (GSpec) = DN_PACKAGE_SPEC
                       and then not Is_Void_Tree (ISpec) and then KIND (ISpec) = DN_PACKAGE_SPEC
                     then
                        Map_Decl_List_Ids (Ctx, D (AS_DECL_S1, GSpec), D (AS_DECL_S1, ISpec));
                        Map_Decl_List_Ids (Ctx, D (AS_DECL_S2, GSpec), D (AS_DECL_S2, ISpec));
                     end if;
                  end;
               end if;
            when DN_TASK_DECL =>
               if KIND (ID) = DN_TASK_DECL then
                  declare
                     GSrc : constant TREE := D (AS_SOURCE_NAME, GD);
                     ISrc : constant TREE := D (AS_SOURCE_NAME, ID);
                     GTS  : constant TREE := Extract_Task_Spec_From_Decl (Ctx, GSrc, Apply_Subst => False, Resolve => False);
                     ITS  : constant TREE := Extract_Task_Spec_From_Decl (Ctx, ISrc, Apply_Subst => False, Resolve => False);
                  begin
                     if not Is_Void_Tree (GSrc) and then not Is_Void_Tree (ISrc) then
                        Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (GSrc)), Canonical_Def (ISrc));
                        Ctx.Generic_Subst.Include (Tree_Key (GSrc), Canonical_Def (ISrc));
                        if not Is_Void_Tree (GTS) and then not Is_Void_Tree (ITS) then
                           Ctx.Generic_Subst.Include (Tree_Key (GTS), ITS);
                           if KIND (GTS) = DN_TASK_SPEC and then KIND (ITS) = DN_TASK_SPEC then
                              Map_Decl_List_Ids (Ctx, D (SM_DECL_S, GTS), D (SM_DECL_S, ITS));
                           end if;
                        end if;
                     end if;
                  end;
               end if;
            when DN_GENERIC_DECL =>
               if KIND (ID) = DN_GENERIC_DECL then
                  declare
                     GN      : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, GD));
                     IN_N    : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, ID));
                     Orig_GD : constant TREE :=
                       (if Ctx.Generic_Decls.Contains (Tree_Key (GN))
                        then Ctx.Generic_Decls.Element (Tree_Key (GN)) else GD);
                     Orig_GN : constant TREE :=
                       (if not Is_Void_Tree (Orig_GD) and then KIND (Orig_GD) = DN_GENERIC_DECL
                        then Canonical_Def (D (AS_SOURCE_NAME, Orig_GD)) else GN);
                     GHdr    : constant TREE := D (AS_HEADER, GD);
                     IHdr    : constant TREE := D (AS_HEADER, ID);
                     GB      : TREE := Resolve_Generic_Body (Ctx, GN);
                  begin
                     Ctx.Generic_Subst.Include (Tree_Key (GN), IN_N);
                     if not Is_Void_Tree (Orig_GN) then
                        Ctx.Generic_Subst.Include (Tree_Key (Orig_GN), IN_N);
                     end if;
                     Ctx.Generic_Decls.Include (Tree_Key (IN_N), Orig_GD);
                     -- P3-5.1: Propagate nested generic body to instantiated nested generic ID
                     if Is_Void_Tree (GB) and then not Is_Void_Tree (Orig_GN) and then Orig_GN /= GN then
                        GB := Resolve_Generic_Body (Ctx, Orig_GN);
                     end if;
                     if not Is_Void_Tree (GB) then
                        Ctx.Generic_Body.Include (Tree_Key (IN_N), GB);
                     end if;
                     if not Is_Void_Tree (GHdr) and then KIND (GHdr) = DN_PACKAGE_SPEC
                       and then not Is_Void_Tree (IHdr) and then KIND (IHdr) = DN_PACKAGE_SPEC
                     then
                        Map_Decl_List_Ids (Ctx, D (AS_DECL_S1, GHdr), D (AS_DECL_S1, IHdr));
                        Map_Decl_List_Ids (Ctx, D (AS_DECL_S2, GHdr), D (AS_DECL_S2, IHdr));
                     end if;
                  end;
               end if;
            when others =>
               null;
         end case;
      end loop;
   end Map_Decl_List_Ids;

   -- =========================================================================
   -- Generic Instantiation Phases (Decomposed from Emit_Generic_Instantiation)
   -- =========================================================================

   -- Generic overlay helper for temporary Var_Maps / Subp_Maps / Task_Maps snapshots
   generic
      type Elem_T is private;
      with package M is new Ada.Containers.Hashed_Maps
        (Key_Type => Unsigned_32, Element_Type => Elem_T, others => <>);
   package U32_Map_Overlay is
      type State is record
         Saved : M.Map;
         Added : U32_Vecs.Vector;
      end record;
      procedure Apply (Target : in out M.Map; Src : M.Map; S : in out State);
      procedure Restore (Target : in out M.Map; S : State);
   end U32_Map_Overlay;

   package body U32_Map_Overlay is
      procedure Apply (Target : in out M.Map; Src : M.Map; S : in out State) is
         Cur : M.Cursor := Src.First;
      begin
         while M.Has_Element (Cur) loop
            declare
               K : constant Unsigned_32 := M.Key (Cur);
            begin
               if Target.Contains (K) then
                  S.Saved.Include (K, Target.Element (K));
               else
                  S.Added.Append (K);
               end if;
               Target.Include (K, M.Element (Cur));
            end;
            M.Next (Cur);
         end loop;
      end Apply;

      procedure Restore (Target : in out M.Map; S : State) is
      begin
         for K of S.Added loop
            if Target.Contains (K) then
               Target.Delete (K);
            end if;
         end loop;
         for C in S.Saved.Iterate loop
            Target.Include (M.Key (C), M.Element (C));
         end loop;
      end Restore;
   end U32_Map_Overlay;

   package Var_Overlay  is new U32_Map_Overlay (Var_Info, Var_Maps);
   package Subp_Overlay is new U32_Map_Overlay (Subp_Info, Subp_Maps);
   package Task_Overlay is new U32_Map_Overlay (Task_Info, Task_Maps);

   procedure Emit_Gen_Body_Elab_Check
     (Ctx       : in out Context;
      Inst_Decl : TREE;
      Gen_Id    : TREE;
      Gen_Key   : Unsigned_32;
      Gen_Name  : String;
      GBody     : TREE;
      Body_Only : Boolean)
   is
   begin
      -- LRM 3.9(8) (03_9_elab_06): record pre-body instantiation of an optional-body generic inside a library package spec
      if Ctx.Enable_Checks and then KIND (Inst_Decl) = DN_PACKAGE_DECL
        and then Is_Void_Tree (GBody) and then not Is_Void_Tree (Gen_Id)
        and then Is_Library_Level (Gen_Id)
        and then not Is_Predefined_Top_Decl (Gen_Id)
        and then not Is_RTL_Generic (Gen_Id)
        and then Length (Ctx.Gen_Inst_Tag) = 0
      then
         declare
            PSym : constant String := "@ada_ginst_pre__" & Qualified_Ada_Name (Gen_Id);
            PA   : constant String := Next_Reg (Ctx.E, "gipa");
         begin
            Add_Global_Decl (Ctx.E, PSym, "extern " & PSym & " = global i8, align 1");
            Emit_Inst (Ctx.E, PA & " = addr " & PSym);
            Emit_Inst (Ctx.E, "store.i8 1, " & PA & ", align 1");
         end;
      end if;

      -- LRM 3.9: check generic body has been elaborated before instantiation (c39007a, c39007b; P3-5.16)
      if not (Ctx.Enable_Checks and then not Body_Only
              and then (KIND (Inst_Decl) /= DN_PACKAGE_DECL or else not Is_Void_Tree (GBody)
                        or else (not Is_Void_Tree (Gen_Id) and then KIND (Gen_Id) = DN_GENERIC_ID
                                 and then not Is_Void_Tree (D (SM_SPEC, Gen_Id))
                                 and then KIND (D (SM_SPEC, Gen_Id)) = DN_PACKAGE_SPEC
                                 and then (Lib_Binder.Decl_List_Requires_Body (D (AS_DECL_S1, D (SM_SPEC, Gen_Id)))
                                           or else Lib_Binder.Decl_List_Requires_Body (D (AS_DECL_S2, D (SM_SPEC, Gen_Id)), Is_Private_Part => True)))))
      then
         return;
      end if;

      declare
         GSym_U   : Unbounded_String;
         Flag_Ptr : Unbounded_String;
      begin
         if Ctx.Gen_Elabs.Contains (Gen_Key) then
            declare
               GE : constant Gen_Elab_Info := Ctx.Gen_Elabs.Element (Gen_Key);
            begin
               GSym_U := GE.Flag_Sym;
               if GE.Owner_Subp /= 0 then
                  if GE.Owner_Subp = Ctx.Cur_Subp_Key and then Length (GE.Local_Ptr) > 0 then
                     Flag_Ptr := GE.Local_Ptr;
                  else
                     declare
                        Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, Gen_Key, Owner_Subp => GE.Owner_Subp);
                     begin
                        if Cap_Sl > 0 then
                           declare
                              FP : constant String := Emit_Captured_Slot_Ptr (Ctx, GE.Owner_Subp, Cap_Sl);
                           begin
                              if FP /= "0" then
                                 declare
                                    LP : constant String := Next_Reg (Ctx.E, "gfp");
                                 begin
                                    Emit_Inst (Ctx.E, LP & " = load.ptr " & FP & ", align 8");
                                    Flag_Ptr := To_Unbounded_String (LP);
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end if;
            end;
         end if;
         if Length (Flag_Ptr) > 0 then
            Emit_Check_Elab_Flag_Ptr (Ctx, To_String (Flag_Ptr), "gpe");
         else
            if Length (GSym_U) = 0 and then not Is_Void_Tree (Gen_Id) and then Is_Library_Level (Gen_Id)
              and then Gen_Name /= "LENGTH_CHECK" and then Gen_Name /= "ENUM_CHECK"
              and then not Is_Predefined_Top_Pkg (D (XD_REGION, Canonical_Def (Gen_Id)), "TEXT_IO")
            then
               declare
                  S : constant String := "@ada_gelab__" & Qualified_Ada_Name (Gen_Id);
               begin
                  Add_Global_Decl (Ctx.E, S, "extern " & S & " = global i8, align 1");
                  GSym_U := To_Unbounded_String (S);
               end;
            end if;
            if Length (GSym_U) > 0 then
               declare
                  FA : constant String := Next_Reg (Ctx.E, "gfa");
               begin
                  Emit_Inst (Ctx.E, FA & " = addr " & To_String (GSym_U));
                  Emit_Check_Elab_Flag_Ptr (Ctx, FA, "gpe");
               end;
            end if;
         end if;
      end;
   end Emit_Gen_Body_Elab_Check;

   procedure Emit_Unelab_Gen_Subp_Stub
     (Ctx        : in out Context;
      Inst_Id    : TREE;
      Export_All : Boolean)
   is
      -- Emit a stub function raising PROGRAM_ERROR so dead-code calls verify in pirc (c39007b; P3-5.11 clear Handlers!)
      Inst_Spec : constant TREE := D (SM_SPEC, Inst_Id);
      SI        : Subp_Info;
      Saved_Buf : Pir_Emit.Func_Buffer;
      Saved_Hdl : constant Handler_Vecs.Vector := Ctx.Handlers;
   begin
      Pre_Register_Subp (Ctx, Inst_Id, Inst_Spec, Ctx.Cur_Subp_Key);
      SI := Ctx.Subps.Element (Tree_Key (Canonical_Def (Inst_Id)));
      declare
         Link   : constant String := (if Export_All then "export " else "");
         Params : constant String :=
           Build_Param_Sig (Ctx, Inst_Spec, SI.Needs_SL, SI.Ret_Composite, SI.Ret_Type, True);
         Ret_S  : constant String :=
           (if not SI.Is_Function or else SI.Ret_Composite then "void"
            else To_String (Get_Type_Info (Ctx, SI.Ret_Type).Pir_Type));
      begin
         Ctx.Handlers.Clear;
         Begin_Func (Ctx.E, Saved_Buf,
           Link & "func " & To_String (SI.Pir_Name) & "(" & Params & ") -> " & Ret_S & " cc ""internal""");
         Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
         End_Func (Ctx.E, Saved_Buf);
         Ctx.Handlers := Saved_Hdl;
      end;
   end Emit_Unelab_Gen_Subp_Stub;

   procedure Bind_Ext_Body_Items
     (Ctx       : in out Context;
      Item_S    : TREE;
      Exp_Pfx   : String;
      Ext_Vars  : in out Var_Maps.Map;
      Ext_Subps : in out Subp_Maps.Map;
      Ext_Tasks : in out Task_Maps.Map)
   is
      IL : SEQ_TYPE;
      It : TREE;
   begin
      if Is_Void_Tree (Item_S) then return; end if;
      IL := LIST (Item_S);
      while not IS_EMPTY (IL) loop
         POP (IL, It);
         if KIND (It) in DN_VARIABLE_DECL | DN_CONSTANT_DECL then
            declare
               NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, It));
               ID : TREE;
            begin
               while not IS_EMPTY (NS) loop
                  POP (NS, ID);
                  declare
                     Can_Id : constant TREE := Canonical_Def (ID);
                     Ada_T  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_Id));
                     TI     : constant Type_Info := Get_Type_Info (Ctx, Ada_T);
                     GSym   : constant String := Gen_Body_Export_Sym (Exp_Pfx, Qualified_Ada_Name (Can_Id));
                     VInfo  : Var_Info;
                  begin
                     if TI.Kind = TK_Unconstrained_Array
                       or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                     then
                        Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global @__ada_arr_desc, align 8");
                        VInfo.Kind        := VK_Dyn_Array;
                        VInfo.Desc_Global := To_Unbounded_String (GSym);
                        VInfo.Pir_Name    := To_Unbounded_String (GSym);
                        VInfo.Pir_Type    := To_Unbounded_String ("ptr");
                        VInfo.NDims       := Natural'Max (1, Natural'Min (TI.NDims, Max_Array_Dims));
                     else
                        Add_Global_Decl (Ctx.E, GSym,
                          "extern " & GSym & " = global " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
                        VInfo.Kind     := VK_Global;
                        VInfo.Pir_Name := To_Unbounded_String (GSym);
                        VInfo.Pir_Type := TI.Pir_Type;
                     end if;
                     VInfo.Ada_Type := Ada_T;
                     VInfo.Align    := TI.Align;
                     Ext_Vars.Include (Tree_Key (Can_Id), VInfo);
                  end;
               end loop;
            end;
         elsif KIND (It) = DN_EXCEPTION_DECL then
            -- H18: Preserve outer library generic body-local exception identity!
            declare
               NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, It));
               EID : TREE;
            begin
               while not IS_EMPTY (NS) loop
                  POP (NS, EID);
                  declare
                     Can_E : constant TREE := Canonical_Def (EID);
                     Sym_E : constant String := Gen_Body_Export_Sym (Exp_Pfx, Qualified_Ada_Name (Can_E), GBK_Exc);
                  begin
                     Add_Data_Decl (Ctx.E, Sym_E, "extern " & Sym_E & " = data i8, align 1");
                     Ctx.Gen_Local_Exc_Tags.Include (Tree_Key (Can_E), To_Unbounded_String (Sym_E));
                  end;
               end loop;
            end;
         elsif KIND (It) = DN_TASK_DECL then
            -- H19: Bind outer library generic body-local single task & task type!
            declare
               Src : constant TREE := D (AS_SOURCE_NAME, It);
            begin
               if not Is_Void_Tree (Src) and then KIND (Src) = DN_VARIABLE_ID then
                  declare
                     Can_Id : constant TREE := Canonical_Def (Src);
                     TS     : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_Id));
                     GSym   : constant String := Gen_Body_Export_Sym (Exp_Pfx, Qualified_Ada_Name (Can_Id));
                     VInfo  : Var_Info;
                  begin
                     Register_Ext_Gen_Task (Ctx, TS, Src, Exp_Pfx, Ext_Tasks);
                     Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global ptr, align 8");
                     VInfo.Kind     := VK_Global;
                     VInfo.Pir_Name := To_Unbounded_String (GSym);
                     VInfo.Pir_Type := To_Unbounded_String ("ptr");
                     VInfo.Ada_Type := TS;
                     VInfo.Align    := 8;
                     Ext_Vars.Include (Tree_Key (Can_Id), VInfo);
                  end;
               elsif not Is_Void_Tree (Src) and then KIND (Src) in CLASS_TYPE_NAME then
                  Register_Ext_Gen_Task (Ctx, D (SM_TYPE_SPEC, Src), Src, Exp_Pfx, Ext_Tasks);
               end if;
            end;
         elsif KIND (It) = DN_TYPE_DECL then
            declare
               Src : constant TREE := D (AS_SOURCE_NAME, It);
               TS  : constant TREE := (if not Is_Void_Tree (Src) then D (SM_TYPE_SPEC, Src) else CONST_VOID);
            begin
               if not Is_Void_Tree (TS) and then KIND (TS) = DN_TASK_SPEC then
                  Register_Ext_Gen_Task (Ctx, TS, Src, Exp_Pfx, Ext_Tasks);
               end if;
            end;
         elsif KIND (It) in DN_SUBPROGRAM_BODY | DN_SUBPROG_ENTRY_DECL then
            declare
               Can_S : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
               Spec  : constant TREE := D (AS_HEADER, It);
            begin
               if not Is_Void_Tree (Can_S) and then KIND (Can_S) /= DN_GENERIC_ID
                 and then not Is_Void_Tree (Spec) and then KIND (Spec) in DN_PROCEDURE_SPEC | DN_FUNCTION_SPEC
               then
                  declare
                     Base_M : constant String := Mangle_Subp_Name (Ctx, Can_S, Spec, Is_Subunit => True);
                     SI_E   : Subp_Info;
                  begin
                     SI_E.Pir_Name  := To_Unbounded_String (Gen_Body_Export_Sym (Exp_Pfx, Strip_At_Prefix (Base_M)));
                     SI_E.Spec_Node := Spec;
                     if KIND (Spec) = DN_FUNCTION_SPEC then
                        SI_E.Is_Function := True;
                        SI_E.Ret_Type := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, Spec))));
                        declare
                           RTI : constant Type_Info := Get_Type_Info (Ctx, SI_E.Ret_Type);
                        begin
                           SI_E.Ret_Composite := (RTI.Kind /= TK_Scalar);
                           SI_E.Ret_Uncon_Arr := (RTI.Kind = TK_Unconstrained_Array
                             or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic));
                        end;
                     end if;
                     Ext_Subps.Include (Tree_Key (Can_S), SI_E);
                  end;
               end if;
            end;
         elsif KIND (It) = DN_PACKAGE_DECL then
            -- H19: Bind outer library generic body-local packages & generic package instantiations!
            declare
               Can_P : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
               PS    : constant TREE := (if not Is_Void_Tree (Can_P) and then KIND (Can_P) = DN_PACKAGE_ID then D (SM_SPEC, Can_P) else CONST_VOID);
            begin
               if not Is_Void_Tree (PS) and then KIND (PS) = DN_PACKAGE_SPEC then
                  Bind_Ext_Body_Items (Ctx, D (AS_DECL_S1, PS), Exp_Pfx, Ext_Vars, Ext_Subps, Ext_Tasks);
                  Bind_Ext_Body_Items (Ctx, D (AS_DECL_S2, PS), Exp_Pfx, Ext_Vars, Ext_Subps, Ext_Tasks);
               end if;
            end;
         elsif KIND (It) = DN_PACKAGE_BODY then
            declare
               Can_P : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
               PB    : constant TREE := D (AS_BODY, It);
            begin
               if not Is_Void_Tree (Can_P) and then KIND (Can_P) /= DN_GENERIC_ID
                 and then not Is_Void_Tree (PB) and then KIND (PB) = DN_BLOCK_BODY
               then
                  Bind_Ext_Body_Items (Ctx, D (AS_ITEM_S, PB), Exp_Pfx, Ext_Vars, Ext_Subps, Ext_Tasks);
               end if;
            end;
         end if;
      end loop;
   end Bind_Ext_Body_Items;

   procedure Restore_Enclosing_Gen_Env
     (Ctx         : in out Context;
      Gen_Id      : TREE;
      Gen_Key     : Unsigned_32;
      Saved_Tag   : Unbounded_String;
      Saved_Sub   : Tree_Maps.Map;
      Saved_In_GB : Boolean;
      Saved_NGens : Nested_Gen_Vecs.Vector;
      Var_Ovl     : in out Var_Overlay.State;
      Subp_Ovl    : in out Subp_Overlay.State;
      Task_Ovl    : in out Task_Overlay.State;
      Param_S     : in out TREE)
   is
      In_Cur_Enclosing_Gen : Boolean := False;
      Env_Lookup_Key       : Unsigned_64 := 0;

      function Find_Env_Key return Unsigned_64 is
         Tag_S : Unbounded_String := Saved_Tag;
      begin
         loop
            declare
               K_Try : constant Unsigned_64 := Gen_Env_Key (To_String (Tag_S), Gen_Key);
            begin
               if Ctx.Gen_Envs.Contains (K_Try) then
                  return K_Try;
               end if;
            end;
            exit when Length (Tag_S) = 0;
            declare
               S   : constant String := To_String (Tag_S);
               Pos : constant Natural := Ada.Strings.Fixed.Index (S, "_gi", Going => Ada.Strings.Backward);
            begin
               if Pos > S'First then
                  Tag_S := To_Unbounded_String (S (S'First .. Pos - 1));
               else
                  Tag_S := Null_Unbounded_String;
               end if;
            end;
         end loop;
         return 0;
      end Find_Env_Key;
   begin
      -- P6-W7.1: Restore outer generic snapshots keyed by enclosing instantiation tag path
      -- so body-nested generics in distinct outer instantiations (O1 vs O2) stay 100% isolated!
      for NGE of Saved_NGens loop
         if NGE.Gen_Key = Gen_Key then
            In_Cur_Enclosing_Gen := True;
            exit;
         end if;
      end loop;
      if not In_Cur_Enclosing_Gen then
         Env_Lookup_Key := Find_Env_Key;
      end if;
      if Env_Lookup_Key /= 0 and then Ctx.Gen_Envs.Contains (Env_Lookup_Key) then
         declare
            Snap : constant Gen_Env_Snapshot := Ctx.Gen_Envs.Element (Env_Lookup_Key);
         begin
            for Cur in Snap.Subst.Iterate loop
               Ctx.Generic_Subst.Include (Tree_Maps.Key (Cur), Tree_Maps.Element (Cur));
            end loop;
            for Cur in Snap.Exc.Iterate loop
               Ctx.Gen_Local_Exc_Tags.Include (U32_Str_Maps.Key (Cur), U32_Str_Maps.Element (Cur));
            end loop;
            if not Snap.Vars.Is_Empty then
               Var_Overlay.Apply (Ctx.Vars, Snap.Vars, Var_Ovl);
            end if;
            if not Snap.Subps.Is_Empty then
               Subp_Overlay.Apply (Ctx.Subps, Snap.Subps, Subp_Ovl);
            end if;
            if not Snap.Tasks.Is_Empty then
               Task_Overlay.Apply (Ctx.Tasks, Snap.Tasks, Task_Ovl);
            end if;
         end;
         return;
      end if;

      -- GEN-12-3-04: Bind external enclosing library generic package instantiations (e.g. Bug4_O1.Inner)
      if Env_Lookup_Key = 0 and then not Is_Void_Tree (Gen_Id) and then KIND (Gen_Id) in CLASS_SOURCE_NAME then
         declare
            Regs      : Enclosing_Inst_Array;
            NRegs     : Natural;
            Ext_Vars  : Var_Maps.Map;
            Ext_Subps : Subp_Maps.Map;
            Ext_Tasks : Task_Maps.Map;
         begin
            Collect_Enclosing_Gen_Insts (Gen_Id, Regs, NRegs);
            for I in reverse 1 .. NRegs loop
               declare
                  RP             : constant TREE := Regs (I);
                  UD             : constant TREE := D (SM_UNIT_DESC, RP);
                  O_Gen          : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UD)));
                  -- H17: Skip RP if we are currently inside RP's own generic body emission!
                  In_This_Gen    : constant Boolean :=
                    Saved_In_GB
                    and then (Ada.Strings.Fixed.Index (To_String (Saved_Tag), "_gi" & Tree_Key_Str (RP)) > 0
                              or else (not Is_Void_Tree (O_Gen)
                                       and then Saved_Sub.Contains (Tree_Key (O_Gen))
                                       and then Saved_Sub.Element (Tree_Key (O_Gen)) = RP));
                  O_GB           : constant TREE := (if In_This_Gen then CONST_VOID else Resolve_Generic_Body (Ctx, O_Gen));
               begin
                  if not In_This_Gen then
                     Bind_Generic_Formals_Subst (Ctx, O_Gen, UD, Types_Only => False);
                     Map_Generic_Pkg_Spec_Ids (Ctx, O_Gen, D (SM_SPEC, RP));
                     if not Is_Void_Tree (O_GB) and then KIND (O_GB) = DN_PACKAGE_BODY then
                        declare
                           O_Blk : constant TREE := D (AS_BODY, O_GB);
                        begin
                           if not Is_Void_Tree (O_Blk) and then KIND (O_Blk) = DN_BLOCK_BODY then
                              Bind_Ext_Body_Items (Ctx, D (AS_ITEM_S, O_Blk), Qualified_Ada_Name (RP) & "__", Ext_Vars, Ext_Subps, Ext_Tasks);
                           end if;
                        end;
                     end if;
                  end if;
               end;
            end loop;
            if not Ext_Vars.Is_Empty then
               Var_Overlay.Apply (Ctx.Vars, Ext_Vars, Var_Ovl);
            end if;
            if not Ext_Subps.Is_Empty then
               Subp_Overlay.Apply (Ctx.Subps, Ext_Subps, Subp_Ovl);
            end if;
            if not Ext_Tasks.Is_Empty then
               Task_Overlay.Apply (Ctx.Tasks, Ext_Tasks, Task_Ovl);
            end if;
            if NRegs > 0 then
               Param_S := Get_Generic_Param_List (Ctx, Gen_Id);
            end if;
         end;
      end if;
   end Restore_Enclosing_Gen_Env;

   procedure Bind_And_Elab_Generic_Actuals
     (Ctx           : in out Context;
      Unit_K        : TREE;
      Param_S       : TREE;
      Gen_Is_Global : Boolean;
      Export_All    : Boolean;
      Has_Dyn       : in out Boolean)
   is
      -- Map formal generic parameters -> actual bindings & verify LRM 12.3 subtype constraint matching.
      -- Per LRM 12.3(16) (cc3123b): evaluate explicit generic IN actuals BEFORE defaulted IN formals!
      Exp_Glob  : constant Boolean := (Export_All and then Ctx.Cur_Subp_Key = 0);
      Assoc_S   : constant TREE := D (AS_GENERAL_ASSOC_S, Unit_K);
      ADecls_N  : constant TREE := D (SM_DECL_S, Unit_K);
      FItems    : SEQ_TYPE := (if Is_Void_Tree (Param_S) then MAKE else LIST (Param_S));
      ADecls    : SEQ_TYPE := (if Is_Void_Tree (ADecls_N) then MAKE else LIST (ADecls_N));
      FItem     : TREE;
      ADecl     : TREE;
      Sub_Dyn   : Boolean;
      Pos_Cnt   : Natural := 0;
      Named_Vec : Str_Vecs.Vector;

      function Is_Formal_Explicit (F_Id : TREE; Param_Idx : Natural) return Boolean is
         FN : constant String := Sym_Name (F_Id);
      begin
         if Param_Idx <= Pos_Cnt then
            return True;
         end if;
         for NS of Named_Vec loop
            if To_String (NS) = FN then
               return True;
            end if;
         end loop;
         return False;
      end Is_Formal_Explicit;

      type Def_In_Item is record
         F_Id  : TREE;
         ADecl : TREE;
      end record;
      package Def_In_Vecs is new Ada.Containers.Vectors (Natural, Def_In_Item);
      Def_Ins : Def_In_Vecs.Vector;

      type Deferred_Match_Pair is record
         T1  : TREE;
         T2  : TREE;
         Sub : Tree_Maps.Map;
      end record;
      package Def_Match_Vecs is new Ada.Containers.Vectors (Natural, Deferred_Match_Pair);
      Def_Matches : Def_Match_Vecs.Vector;
      P_Idx       : Natural := 0;
   begin
      if not Is_Void_Tree (Assoc_S) then
         declare
            AL        : SEQ_TYPE := LIST (Assoc_S);
            AI        : TREE;
            Saw_Named : Boolean := False;
         begin
            while not IS_EMPTY (AL) loop
               POP (AL, AI);
               if KIND (AI) = DN_ASSOC then
                  Saw_Named := True;
                  declare
                     Ch : constant TREE := D (AS_USED_NAME, AI);
                  begin
                     if not Is_Void_Tree (Ch) then
                        Named_Vec.Append (To_Unbounded_String (Sym_Name (Ch)));
                     end if;
                  end;
               elsif not Saw_Named then
                  Pos_Cnt := Pos_Cnt + 1;
               end if;
            end loop;
         end;
      end if;

      while not IS_EMPTY (FItems) and then not IS_EMPTY (ADecls) loop
         POP (FItems, FItem);
         if KIND (FItem) = DN_PRAGMA then
            -- P6-W7.4: Skip pragmas in generic formal part without desynchronizing ADecls!
            null;
         elsif KIND (FItem) = DN_IN then
            declare
               FNS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, FItem));
               F_Id : TREE;
            begin
               while not IS_EMPTY (FNS) and then not IS_EMPTY (ADecls) loop
                  POP (FNS, F_Id);
                  POP (ADecls, ADecl);
                  P_Idx := P_Idx + 1;
                  if KIND (ADecl) = DN_CONSTANT_DECL then
                     declare
                        A_Id : constant TREE := HEAD (LIST (D (AS_SOURCE_NAME_S, ADecl)));
                     begin
                        if Is_Formal_Explicit (F_Id, P_Idx) then
                           Emit_Decl_Items (Ctx, CONST_VOID, Is_Global => Gen_Is_Global, Export_All => Exp_Glob, Has_Dyn => Sub_Dyn, Only_Item => ADecl);
                           if Sub_Dyn then Has_Dyn := True; end if;
                           Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (F_Id)), Canonical_Def (A_Id));
                        else
                           Def_Ins.Append ((F_Id => F_Id, ADecl => ADecl));
                        end if;
                     end;
                  end if;
               end loop;
            end;
         elsif KIND (FItem) = DN_IN_OUT then
            declare
               FNS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, FItem));
               F_Id : TREE;
            begin
               while not IS_EMPTY (FNS) and then not IS_EMPTY (ADecls) loop
                  POP (FNS, F_Id);
                  POP (ADecls, ADecl);
                  P_Idx := P_Idx + 1;
                  if KIND (ADecl) = DN_RENAMES_OBJ_DECL then
                     Emit_Decl_Items (Ctx, CONST_VOID, Is_Global => Gen_Is_Global, Export_All => Exp_Glob, Has_Dyn => Sub_Dyn, Only_Item => ADecl);
                     if Sub_Dyn then Has_Dyn := True; end if;
                     declare
                        A_Id : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, ADecl));
                     begin
                        -- Per LRM 12.3.1(3) & AI-00051: generic formal IN OUT object adopts the actual's subtype
                        Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (F_Id)), A_Id);
                     end;
                  end if;
               end loop;
            end;
         else
            POP (ADecls, ADecl);
            P_Idx := P_Idx + 1;
            Emit_Decl_Items (Ctx, CONST_VOID, Is_Global => Gen_Is_Global, Export_All => Exp_Glob, Has_Dyn => Sub_Dyn, Only_Item => ADecl);
            if Sub_Dyn then Has_Dyn := True; end if;
            if KIND (FItem) = DN_TYPE_DECL and then KIND (ADecl) = DN_SUBTYPE_DECL then
               declare
                  F_Tid : constant TREE := D (AS_SOURCE_NAME, FItem);
                  F_Ts  : constant TREE := D (SM_TYPE_SPEC, F_Tid);
                  A_Sid : constant TREE := D (AS_SOURCE_NAME, ADecl);
                  A_Ts  : constant TREE := D (SM_TYPE_SPEC, A_Sid);
               begin
                  -- Defer subtype match checks until Pass B binds any defaulted IN formals used in formal type constraints!
                  if not Is_Void_Tree (F_Ts) and then not Is_Void_Tree (A_Ts) then
                     if KIND (F_Ts) in DN_ARRAY | DN_CONSTRAINED_ARRAY | DN_ACCESS | DN_CONSTRAINED_ACCESS then
                        if not Def_Ins.Is_Empty then
                           Def_Matches.Append ((T1 => F_Ts, T2 => A_Ts, Sub => Ctx.Generic_Subst));
                        else
                           Emit_Subtypes_Match_Check (Ctx, F_Ts, A_Ts, For_Generic => True);
                        end if;
                     elsif KIND (F_Ts) in DN_PRIVATE | DN_L_PRIVATE then
                        declare
                           F_DS : constant TREE := D (SM_DISCRIMINANT_S, F_Ts);
                           A_BT : constant TREE := Subst_Base_Type (Ctx, A_Ts);
                           A_DS : constant TREE :=
                             (if not Is_Void_Tree (A_BT) and then KIND (A_BT) in DN_RECORD | DN_PRIVATE | DN_L_PRIVATE
                              then D (SM_DISCRIMINANT_S, A_BT) else CONST_VOID);
                        begin
                           if not Is_Void_Tree (F_DS) and then not IS_EMPTY (LIST (F_DS))
                             and then not Is_Void_Tree (A_DS) and then not IS_EMPTY (LIST (A_DS))
                           then
                              declare
                                 FL       : SEQ_TYPE := LIST (F_DS);
                                 AL       : SEQ_TYPE := LIST (A_DS);
                                 FD, AD   : TREE;
                                 FNS, ANS : SEQ_TYPE := MAKE;
                                 FID, AID : TREE;
                              begin
                                 loop
                                    if IS_EMPTY (FNS) then
                                       exit when IS_EMPTY (FL);
                                       POP (FL, FD);
                                       FNS := LIST (D (AS_SOURCE_NAME_S, FD));
                                    end if;
                                    if IS_EMPTY (ANS) then
                                       exit when IS_EMPTY (AL);
                                       POP (AL, AD);
                                       ANS := LIST (D (AS_SOURCE_NAME_S, AD));
                                    end if;
                                    POP (FNS, FID);
                                    POP (ANS, AID);
                                    if not Def_Ins.Is_Empty then
                                       Def_Matches.Append ((T1 => D (SM_OBJ_TYPE, FID), T2 => D (SM_OBJ_TYPE, AID), Sub => Ctx.Generic_Subst));
                                    else
                                       Emit_Subtypes_Match_Check (Ctx, D (SM_OBJ_TYPE, FID), D (SM_OBJ_TYPE, AID), For_Generic => True);
                                    end if;
                                    Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (FID)), Canonical_Def (AID));
                                    Ctx.Generic_Subst.Include (Tree_Key (FID), Canonical_Def (AID));
                                 end loop;
                              end;
                           end if;
                        end;
                     end if;
                  end if;
                  Ctx.Generic_Subst.Include (Tree_Key (F_Tid), A_Sid);
                  if not Is_Void_Tree (F_Ts) and then not Is_Void_Tree (A_Ts) then
                     Ctx.Generic_Subst.Include (Tree_Key (F_Ts), A_Ts);
                     -- P6-W7.9: Also map Base_Type_Spec(F_Ts) -> Base_Type_Spec(A_Ts) for formal constrained array/access!
                     declare
                        F_BT : constant TREE := Base_Type_Spec (F_Ts);
                        A_BT : constant TREE := Base_Type_Spec (A_Ts);
                     begin
                        if not Is_Void_Tree (F_BT) and then F_BT /= F_Ts and then not Is_Void_Tree (A_BT) then
                           Ctx.Generic_Subst.Include (Tree_Key (F_BT), A_BT);
                        end if;
                     end;
                  end if;
               end;
            elsif KIND (FItem) = DN_SUBPROG_ENTRY_DECL and then KIND (ADecl) = DN_SUBPROG_ENTRY_DECL then
               declare
                  F_Sid  : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, FItem));
                  A_Unit : constant TREE := D (AS_UNIT_KIND, ADecl);
               begin
                  if not Is_Void_Tree (A_Unit) and then KIND (A_Unit) = DN_RENAMES_UNIT then
                     declare
                        RN    : constant TREE := D (AS_NAME, A_Unit);
                        A_Sid : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, ADecl));
                        A_Sub : constant TREE :=
                          (if not Is_Void_Tree (RN) and then KIND (RN) /= DN_ATTRIBUTE
                           then Canonical_Def (Get_Name_Defn (RN)) else CONST_VOID);
                     begin
                        if (not Is_Void_Tree (RN) and then KIND (RN) = DN_ATTRIBUTE)
                          or else (not Is_Void_Tree (A_Sid) and then Ctx.Renamed_Entries.Contains (Tree_Key (A_Sid)))
                          or else (not Is_Void_Tree (A_Sub) and then KIND (A_Sub) = DN_ENTRY_ID)
                        then
                           -- Attribute default or task entry / renamed-entry actual: map to ADecl's ID
                           Ctx.Generic_Subst.Include (Tree_Key (F_Sid), A_Sid);
                        else
                           Ctx.Generic_Subst.Include (Tree_Key (F_Sid), A_Sub);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end if;
      end loop;

      -- Emit remaining trailing ADecls (if any)
      while not IS_EMPTY (ADecls) loop
         POP (ADecls, ADecl);
         Emit_Decl_Items (Ctx, CONST_VOID, Is_Global => Gen_Is_Global, Export_All => Exp_Glob, Has_Dyn => Sub_Dyn, Only_Item => ADecl);
         if Sub_Dyn then Has_Dyn := True; end if;
      end loop;

      -- Pass B: emit defaulted generic IN formal parameters in declaration order!
      for Def_Item of Def_Ins loop
         Emit_Decl_Items (Ctx, CONST_VOID, Is_Global => Gen_Is_Global, Export_All => Exp_Glob, Has_Dyn => Sub_Dyn, Only_Item => Def_Item.ADecl);
         if Sub_Dyn then Has_Dyn := True; end if;
         declare
            A_Id : constant TREE := HEAD (LIST (D (AS_SOURCE_NAME_S, Def_Item.ADecl)));
         begin
            Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (Def_Item.F_Id)), Canonical_Def (A_Id));
         end;
      end loop;

      -- Run deferred subtype match checks now that defaulted IN formals are bound (LRM 12.3(16)/12.3.4(4))
      if not Def_Matches.Is_Empty then
         declare
            Full_Sub : constant Tree_Maps.Map := Ctx.Generic_Subst;
         begin
            for DM of Def_Matches loop
               Ctx.Generic_Subst := DM.Sub;
               for Def_Item of Def_Ins loop
                  declare
                     A_Id : constant TREE := HEAD (LIST (D (AS_SOURCE_NAME_S, Def_Item.ADecl)));
                  begin
                     Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (Def_Item.F_Id)), Canonical_Def (A_Id));
                  end;
               end loop;
               Emit_Subtypes_Match_Check (Ctx, DM.T1, DM.T2, For_Generic => True);
            end loop;
            Ctx.Generic_Subst := Full_Sub;
         end;
      end if;
   end Bind_And_Elab_Generic_Actuals;

   procedure Emit_Generic_Subp_Inst_Body
     (Ctx        : in out Context;
      Inst_Id    : TREE;
      Gen_Id     : TREE;
      Gen_Key    : Unsigned_32;
      GBody_In   : TREE;
      Export_All : Boolean;
      Body_Only  : Boolean)
   is
      GBody     : TREE := GBody_In;
      Inst_Spec : constant TREE := D (SM_SPEC, Inst_Id);
      Gen_Spec  : constant TREE := D (SM_SPEC, Gen_Id);
      Body_Spec : constant TREE := D (AS_HEADER, GBody);

      procedure Map_Param_Lists (From_Spec, To_Spec : TREE) is
         FL     : SEQ_TYPE;
         TL     : SEQ_TYPE;
         FP, TP : TREE;
      begin
         if Is_Void_Tree (From_Spec) or else Is_Void_Tree (To_Spec) then
            return;
         end if;
         if Is_Void_Tree (D (AS_PARAM_S, From_Spec)) or else Is_Void_Tree (D (AS_PARAM_S, To_Spec)) then
            return;
         end if;
         FL := LIST (D (AS_PARAM_S, From_Spec));
         TL := LIST (D (AS_PARAM_S, To_Spec));
         while not IS_EMPTY (FL) and then not IS_EMPTY (TL) loop
            POP (FL, FP); POP (TL, TP);
            declare
               FNS      : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, FP));
               TNS      : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, TP));
               FID, TID : TREE;
            begin
               while not IS_EMPTY (FNS) and then not IS_EMPTY (TNS) loop
                  POP (FNS, FID); POP (TNS, TID);
                  Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (FID)), Canonical_Def (TID));
                  Ctx.Generic_Subst.Include (Tree_Key (FID), Canonical_Def (TID));
               end loop;
            end;
         end loop;
      end Map_Param_Lists;
   begin
      Map_Param_Lists (Gen_Spec, Inst_Spec);
      Map_Param_Lists (Body_Spec, Inst_Spec);
      -- LRM 12.3 (c58004g, c83030a/c): map generic subprogram ID -> Inst_Id for recursive self-calls!
      Ctx.Generic_Subst.Include (Tree_Key (Gen_Id), Inst_Id);
      Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (Gen_Id)), Inst_Id);
      if not Is_Void_Tree (D (AS_SOURCE_NAME, GBody)) then
         Ctx.Generic_Subst.Include (Tree_Key (D (AS_SOURCE_NAME, GBody)), Inst_Id);
         Ctx.Generic_Subst.Include (Tree_Key (Canonical_Def (D (AS_SOURCE_NAME, GBody))), Inst_Id);
      end if;
      -- Propagate Needs_SL / SL_Display_Global from generic template or enclosing frame to Inst_Id
      if Ctx.Cur_Subp_Key /= 0 then
         declare
            IK       : constant Unsigned_32 := Tree_Key (Inst_Id);
            Need_SL  : Boolean := False;
            Disp_Sym : Unbounded_String;
         begin
            if Ctx.Subps.Contains (Ctx.Cur_Subp_Key)
              and then Length (Ctx.Subps.Element (Ctx.Cur_Subp_Key).Frame_Display_Sym) > 0
            then
               Disp_Sym := Ctx.Subps.Element (Ctx.Cur_Subp_Key).Frame_Display_Sym;
            elsif Ctx.Subps.Contains (Gen_Key) and then Ctx.Subps.Element (Gen_Key).Needs_SL then
               Need_SL := True;
            elsif Ctx.Subps.Contains (Ctx.Cur_Subp_Key)
              and then (Ctx.Subps.Element (Ctx.Cur_Subp_Key).Has_Frame
                        or else Ctx.Subps.Element (Ctx.Cur_Subp_Key).Needs_SL)
            then
               Need_SL := True;
            end if;
            if Length (Disp_Sym) > 0 or else Need_SL then
               Pre_Register_Subp (Ctx, Inst_Id, Inst_Spec, Ctx.Cur_Subp_Key);
               declare
                  ISI : Subp_Info := Ctx.Subps.Element (IK);
               begin
                  if Length (Disp_Sym) > 0 then
                     ISI.Needs_SL          := False;
                     ISI.SL_Display_Global := Disp_Sym;
                  else
                     ISI.Needs_SL := True;
                  end if;
                  Ctx.Subps.Replace (IK, ISI);
               end;
            end if;
         end;
      end if;
      if not Is_Void_Tree (D (AS_BODY, GBody)) and then KIND (D (AS_BODY, GBody)) = DN_STUB then
         declare
            Sub_G : constant TREE := Find_Gen_Subunit_Body (Ctx, GBody);
         begin
            if not Is_Void_Tree (Sub_G) then
               GBody := Sub_G;
            else
               -- H24: Separate generic subprogram subunit compiled in a later file (-L):
               -- register extern using deterministic Is_Subunit name & call @ada__<QName>__elab_body!
               declare
                  Elab_S : constant String := "@ada__" & Qualified_Ada_Name (Inst_Id) & "__elab_body";
                  Dummy  : Unbounded_String;
               begin
                  Pre_Register_Subp (Ctx, Inst_Id, Inst_Spec, Ctx.Cur_Subp_Key, Is_Subunit => True, Force_Remangle => True);
                  Ensure_Extern_Subp (Ctx, Inst_Id, Ctx.Subps.Element (Tree_Key (Inst_Id)));
                  Add_Extern_Func (Ctx.E, Elab_S, "extern func " & Elab_S & "() -> void cc ""internal""");
                  Emit_Call_Or_Invoke (Ctx, Elab_S, "", "", Dummy);
                  GBody := CONST_VOID;
               end;
            end if;
         end;
      end if;
      if not Is_Void_Tree (GBody) then
         Emit_Subprogram_Body (Ctx, GBody,
           Override_Id   => Inst_Id,
           Override_Spec => Inst_Spec,
           Is_Exported   => Export_All or else Body_Only,
           Is_Subunit    => Body_Only);
      end if;
   end Emit_Generic_Subp_Inst_Body;

   procedure Snapshot_Nested_Gen_Envs
     (Ctx           : in out Context;
      Gen_Is_Global : Boolean;
      Pre_Var_Keys  : U32_Sets.Set;
      Pre_Sub_Keys  : U32_Sets.Set;
      Pre_Tsk_Keys  : U32_Sets.Set)
   is
      Cur_Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
      Body_Vars  : Var_Maps.Map;
      Body_Subp  : Subp_Maps.Map;
      Body_Tasks : Task_Maps.Map;
   begin
      if Ctx.Gen_Body_Nested_Gens.Is_Empty then
         return;
      end if;
      -- Snapshot outer generic body Exc_Tags, Vars, Subps, and Tasks via key-diff (Static #11: preserves VK_Const_Int/Float & Gen_Export_Pfx!)
      for C in Ctx.Vars.Iterate loop
         declare
            VK    : constant Unsigned_32 := Var_Maps.Key (C);
            VI    : constant Var_Info := Var_Maps.Element (C);
            Cap_K : constant Unsigned_64 := Gen_Env_Key (Cur_Tag, VK);
         begin
            if not Pre_Var_Keys.Contains (VK)
              or else (Cur_Tag'Length > 0 and then Ada.Strings.Fixed.Index (To_String (VI.Pir_Name), Cur_Tag) > 0)
              or else (Cur_Tag'Length > 0 and then Ada.Strings.Fixed.Index (To_String (VI.Desc_Global), Cur_Tag) > 0)
              or else (not Gen_Is_Global and then Ctx.Gen_Cap_Slots.Contains (Cap_K))
            then
               Body_Vars.Include (VK, VI);
            end if;
         end;
      end loop;
      for C in Ctx.Subps.Iterate loop
         declare
            SK   : constant Unsigned_32 := Subp_Maps.Key (C);
            SI_E : constant Subp_Info := Subp_Maps.Element (C);
         begin
            if not Pre_Sub_Keys.Contains (SK)
              or else (Cur_Tag'Length > 0
                       and then Ada.Strings.Fixed.Index (To_String (SI_E.Pir_Name), Cur_Tag) > 0)
            then
               Body_Subp.Include (SK, SI_E);
            end if;
         end;
      end loop;
      for C in Ctx.Tasks.Iterate loop
         declare
            TK_E : constant Unsigned_32 := Task_Maps.Key (C);
            TI_E : constant Task_Info := Task_Maps.Element (C);
         begin
            if not Pre_Tsk_Keys.Contains (TK_E)
              or else (Cur_Tag'Length > 0 and then
                       (To_String (TI_E.Inst_Tag) = Cur_Tag
                        or else Ada.Strings.Fixed.Index (To_String (TI_E.Body_Fn), Cur_Tag) > 0))
            then
               Body_Tasks.Include (TK_E, TI_E);
            end if;
         end;
      end loop;
      for NGE of Ctx.Gen_Body_Nested_Gens loop
         declare
            procedure Save_For_Key (EK : Unsigned_64) is
               Snap : Gen_Env_Snapshot;
            begin
               if Ctx.Gen_Local_Exc_Tags.Is_Empty
                 and then Body_Vars.Is_Empty
                 and then Body_Subp.Is_Empty
                 and then Body_Tasks.Is_Empty
               then
                  return;
               end if;
               if Ctx.Gen_Envs.Contains (EK) then
                  Snap := Ctx.Gen_Envs.Element (EK);
               end if;
               if not Ctx.Gen_Local_Exc_Tags.Is_Empty then
                  Snap.Exc := Ctx.Gen_Local_Exc_Tags;
               end if;
               if not Body_Vars.Is_Empty then
                  Snap.Vars := Body_Vars;
               end if;
               if not Body_Subp.Is_Empty then
                  Snap.Subps := Body_Subp;
               end if;
               if not Body_Tasks.Is_Empty then
                  Snap.Tasks := Body_Tasks;
               end if;
               Ctx.Gen_Envs.Include (EK, Snap);
            end Save_For_Key;
         begin
            Save_For_Key (Gen_Env_Key (Cur_Tag, NGE.Gen_Key));
            if NGE.Is_Spec and then Cur_Tag'Length > 0 then
               Save_For_Key (Gen_Env_Key ("", NGE.Gen_Key));
            end if;
         end;
      end loop;
   end Snapshot_Nested_Gen_Envs;

   procedure Emit_Generic_Pkg_Inst_Body
     (Ctx           : in out Context;
      Inst_Id       : TREE;
      Gen_Id        : TREE;
      GBody         : TREE;
      Gen_Is_Global : Boolean;
      Export_All    : Boolean;
      Body_Only     : Boolean;
      Pkg_Gid       : Integer_64;
      Saved_Pkg_G   : Integer_64;
      Has_Dyn       : in out Boolean)
   is
      Inst_Spec : constant TREE := D (SM_SPEC, Inst_Id);
      Bdy_Block : TREE := (if KIND (GBody) = DN_PACKAGE_BODY then D (AS_BODY, GBody) else GBody);

      function Spec_Has_Gen (DS : TREE) return Boolean is
         DL : SEQ_TYPE;
         It : TREE;
      begin
         if Is_Void_Tree (DS) then return False; end if;
         DL := LIST (DS);
         while not IS_EMPTY (DL) loop
            POP (DL, It);
            if KIND (It) = DN_GENERIC_DECL then
               return True;
            elsif KIND (It) = DN_PACKAGE_DECL then
               declare
                  NH : constant TREE := D (AS_HEADER, It);
               begin
                  if not Is_Void_Tree (NH) and then KIND (NH) = DN_PACKAGE_SPEC then
                     if Spec_Has_Gen (D (AS_DECL_S1, NH)) or else Spec_Has_Gen (D (AS_DECL_S2, NH)) then
                        return True;
                     end if;
                  end if;
               end;
            end if;
         end loop;
         return False;
      end Spec_Has_Gen;
   begin
      if not Is_Void_Tree (Bdy_Block) and then KIND (Bdy_Block) = DN_STUB then
         declare
            Sub_G : constant TREE := Find_Gen_Subunit_Body (Ctx, GBody);
         begin
            if not Is_Void_Tree (Sub_G) then
               Bdy_Block := D (AS_BODY, Sub_G);
            else
               -- H24: Separate generic package subunit compiled in a later file (-L):
               -- pre-register spec subprograms as extern & call @ada__<QName>__elab_body!
               declare
                  Elab_S : constant String := "@ada__" & Qualified_Ada_Name (Inst_Id) & "__elab_body";
                  Dummy  : Unbounded_String;
               begin
                  if not Is_Void_Tree (Inst_Spec) and then KIND (Inst_Spec) = DN_PACKAGE_SPEC then
                     Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S1, Inst_Spec), Force_Subunit_Extern => True, Use_Zero_Parent => True);
                     Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S2, Inst_Spec), Force_Subunit_Extern => True, Use_Zero_Parent => True);
                  end if;
                  Add_Extern_Func (Ctx.E, Elab_S, "extern func " & Elab_S & "() -> void cc ""internal""");
                  Emit_Call_Or_Invoke (Ctx, Elab_S, "", "", Dummy);
                  Bdy_Block := CONST_VOID;
               end;
            end if;
         end;
      end if;

      Ctx.Generic_Subst.Include (Tree_Key (Gen_Id), Inst_Id);
      Map_Generic_Pkg_Spec_Ids (Ctx, Gen_Id, Inst_Spec);

      -- P6-W7.2: Bind per-instantiation parent frame capture slots using full instantiation path hash!
      if not Gen_Is_Global and then Ctx.Cur_Subp_Key /= 0 then
         declare
            Cur_PH : constant Unsigned_64 := Gen_Env_Key (To_String (Ctx.Gen_Inst_Tag), 0);
         begin
            for C in Ctx.Gen_Cap_Slots.Iterate loop
               declare
                  Pair : constant Cap_Slot_Pair := U64_Cap_Maps.Element (C);
                  VK   : constant Unsigned_32 := Pair.Var_Key;
               begin
                  if Pair.Path_Hash = Cur_PH then
                     declare
                        V : Var_Info;
                     begin
                        V.Owner_Subp        := Ctx.Cur_Subp_Key;
                        V.Captured_Slot     := Pair.Cap_Slot;
                        V.Con_Captured_Slot := Pair.Con_Cap_Slot;
                        Ctx.Vars.Include (VK, V);
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;

      if not Is_Void_Tree (Bdy_Block) and then KIND (Bdy_Block) = DN_BLOCK_BODY then
         declare
            Sub_Dyn       : Boolean;
            Saved_Exp_Pfx : constant Unbounded_String := Ctx.Gen_Export_Pfx;
            Pre_Var_Keys  : U32_Sets.Set;
            Pre_Sub_Keys  : U32_Sets.Set;
            Pre_Tsk_Keys  : U32_Sets.Set;
         begin
            for C in Ctx.Vars.Iterate loop Pre_Var_Keys.Include (Var_Maps.Key (C)); end loop;
            for C in Ctx.Subps.Iterate loop Pre_Sub_Keys.Include (Subp_Maps.Key (C)); end loop;
            for C in Ctx.Tasks.Iterate loop Pre_Tsk_Keys.Include (Task_Maps.Key (C)); end loop;
            if Export_All and then Ctx.Cur_Subp_Key = 0 and then Is_Library_Level (Inst_Id)
              and then not Is_Void_Tree (Inst_Spec) and then KIND (Inst_Spec) = DN_PACKAGE_SPEC
              and then (Spec_Has_Gen (D (AS_DECL_S1, Inst_Spec)) or else Spec_Has_Gen (D (AS_DECL_S2, Inst_Spec)))
            then
               Ctx.Gen_Export_Pfx := To_Unbounded_String (Qualified_Ada_Name (Inst_Id) & "__");
            end if;
            Emit_Decl_Items (Ctx, D (AS_ITEM_S, Bdy_Block),
              Is_Global  => Gen_Is_Global or else Body_Only,
              Export_All => Export_All or else Body_Only,
              Has_Dyn    => Sub_Dyn);
            Ctx.Gen_Export_Pfx := Saved_Exp_Pfx;
            if Sub_Dyn then Has_Dyn := True; end if;
            Snapshot_Nested_Gen_Envs (Ctx, Gen_Is_Global, Pre_Var_Keys, Pre_Sub_Keys, Pre_Tsk_Keys);
            if Pkg_Gid /= 0 then
               Ctx.Cur_Task_Group_Id := Saved_Pkg_G;
            end if;
            Emit_Pkg_Body_Stms_And_Activate
              (Ctx, Bdy_Block, Pkg_Gid,
               Master_Reg => Ctx.Cur_Master_Reg,
               Label_Pfx  => "gexc",
               Save_Marks => True);
         end;
      end if;
   end Emit_Generic_Pkg_Inst_Body;

   -- =========================================================================
   -- Generic Instantiation Driver
   -- =========================================================================

   procedure Emit_Generic_Instantiation
     (Ctx        : in out Context;
      Inst_Decl  : TREE;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean;
      Body_Only  : Boolean := False)
   is
      Inst_Id  : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Inst_Decl));
      Unit_K   : constant TREE := D (AS_UNIT_KIND, Inst_Decl);
      Gen_Id   : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, Unit_K))));
      Gen_Key  : constant Unsigned_32 := Tree_Key (Gen_Id);
      Gen_Name : constant String := Sym_Name (Gen_Id);
      Param_S  : TREE := CONST_VOID;
      GBody    : TREE := CONST_VOID;
   begin
      -- Skip predefined RTL generic instantiations handled directly by runtime (P3-5.7: verify enclosing pkg!)
      if Is_RTL_Generic (Gen_Id) then
         if KIND (Inst_Decl) = DN_PACKAGE_DECL then
            declare
               ISpec    : constant TREE := D (SM_SPEC, Inst_Id);
               RTL_Glob : constant Boolean := (Ctx.Cur_Subp_Key = 0) or else Ctx.Has_Stubs;
               Sub_Dyn  : Boolean;
            begin
               if not Is_Void_Tree (ISpec) and then KIND (ISpec) = DN_PACKAGE_SPEC then
                  Emit_Decl_Items (Ctx, D (AS_DECL_S1, ISpec), Is_Global => RTL_Glob, Export_All => (Export_All and then RTL_Glob), Has_Dyn => Sub_Dyn);
                  if Sub_Dyn then Has_Dyn := True; end if;
                  Emit_Decl_Items (Ctx, D (AS_DECL_S2, ISpec), Is_Global => RTL_Glob, Export_All => False, Has_Dyn => Sub_Dyn);
                  if Sub_Dyn then Has_Dyn := True; end if;
               end if;
            end;
         end if;
         return;
      end if;

      Param_S := Get_Generic_Param_List (Ctx, Gen_Id);
      GBody   := Resolve_Generic_Body (Ctx, Gen_Id);

      -- Built-in support for ACVC Chapter 13 library generics LENGTH_CHECK & ENUM_CHECK
      -- (whose bodies live in separate .BDY files not loaded by libphase)
      if Is_Void_Tree (GBody) and then (Gen_Name = "LENGTH_CHECK" or else Gen_Name = "ENUM_CHECK") then
         declare
            Inst_Spec : constant TREE := D (SM_SPEC, Inst_Id);
            SI        : Subp_Info;
            Saved_Buf : Pir_Emit.Func_Buffer;
         begin
            Pre_Register_Subp (Ctx, Inst_Id, Inst_Spec, Ctx.Cur_Subp_Key);
            SI := Ctx.Subps.Element (Tree_Key (Canonical_Def (Inst_Id)));
            declare
               Link   : constant String := (if Export_All then "export " else "");
               Params : constant String :=
                 Build_Param_Sig (Ctx, Inst_Spec, SI.Needs_SL, False, CONST_VOID, True);
            begin
               Begin_Func (Ctx.E, Saved_Buf,
                 Link & "func " & To_String (SI.Pir_Name) & "(" & Params & ") -> void cc ""internal""");
               Emit_Term (Ctx.E, "ret");
               End_Func (Ctx.E, Saved_Buf);
            end;
         end;
         return;
      end if;

      Emit_Gen_Body_Elab_Check (Ctx, Inst_Decl, Gen_Id, Gen_Key, Gen_Name, GBody, Body_Only);

      if Is_Void_Tree (GBody) and then KIND (Inst_Decl) /= DN_PACKAGE_DECL then
         Emit_Unelab_Gen_Subp_Stub (Ctx, Inst_Id, Export_All);
         return;
      end if;

      declare
         Saved_Sub     : constant Tree_Maps.Map := Ctx.Generic_Subst;
         Saved_Tag     : constant Unbounded_String := Ctx.Gen_Inst_Tag;
         Saved_Exc     : constant U32_Str_Maps.Map := Ctx.Gen_Local_Exc_Tags;
         Post_Spec_Exc : U32_Str_Maps.Map := Ctx.Gen_Local_Exc_Tags;
         Saved_In_GB   : constant Boolean := Ctx.In_Gen_Body;
         Saved_NGens   : constant Nested_Gen_Vecs.Vector := Ctx.Gen_Body_Nested_Gens;
         Var_Ovl       : Var_Overlay.State;
         Subp_Ovl      : Subp_Overlay.State;
         Task_Ovl      : Task_Overlay.State;
         Gen_Is_Global : constant Boolean := (Ctx.Cur_Subp_Key = 0) or else Ctx.Has_Stubs;
         Saved_Pkg_G   : constant Integer_64 := Ctx.Cur_Task_Group_Id;
         Pkg_Gid       : Integer_64 := 0;
         Sub_Dyn       : Boolean;

         procedure Restore_Overlays is
         begin
            Var_Overlay.Restore (Ctx.Vars, Var_Ovl);
            Subp_Overlay.Restore (Ctx.Subps, Subp_Ovl);
            Task_Overlay.Restore (Ctx.Tasks, Task_Ovl);
            Ctx.In_Gen_Body          := Saved_In_GB;
            Ctx.Gen_Body_Nested_Gens := Saved_NGens;
            Ctx.Generic_Subst        := Saved_Sub;
            Ctx.Gen_Inst_Tag         := Saved_Tag;
            Ctx.Gen_Local_Exc_Tags   := Post_Spec_Exc;
         end Restore_Overlays;
      begin
         Ctx.Gen_Inst_Tag := Saved_Tag & "_gi" & Tree_Key_Str (Inst_Id);
         Ctx.Gen_Body_Nested_Gens.Clear;

         Restore_Enclosing_Gen_Env
           (Ctx, Gen_Id, Gen_Key, Saved_Tag, Saved_Sub, Saved_In_GB, Saved_NGens,
            Var_Ovl, Subp_Ovl, Task_Ovl, Param_S);

         Bind_And_Elab_Generic_Actuals (Ctx, Unit_K, Param_S, Gen_Is_Global, Export_All, Has_Dyn);

         -- For generic package instantiations, emit instantiated spec declarations AFTER ADecls_N
         if KIND (Inst_Decl) = DN_PACKAGE_DECL then
            declare
               ISpec : constant TREE := D (SM_SPEC, Inst_Id);
            begin
               if not Is_Void_Tree (GBody) then
                  Pkg_Gid := Ctx.Next_Task_Group_Id;
                  Ctx.Next_Task_Group_Id := Ctx.Next_Task_Group_Id + 1;
                  Ctx.Cur_Task_Group_Id := Pkg_Gid;
               end if;
               if not Body_Only and then not Is_Void_Tree (ISpec) and then KIND (ISpec) = DN_PACKAGE_SPEC then
                  Emit_Decl_Items (Ctx, D (AS_DECL_S1, ISpec), Is_Global => Gen_Is_Global, Export_All => Export_All, Has_Dyn => Sub_Dyn);
                  if Sub_Dyn then Has_Dyn := True; end if;
                  Emit_Decl_Items (Ctx, D (AS_DECL_S2, ISpec), Is_Global => Gen_Is_Global, Export_All => Export_All, Has_Dyn => Sub_Dyn);
                  if Sub_Dyn then Has_Dyn := True; end if;
                  -- P3-5.9: Preserve any spec-level exception tags declared inside ISpec for the enclosing generic body!
                  if Saved_In_GB then
                     for C in Ctx.Gen_Local_Exc_Tags.Iterate loop
                        if not Saved_Exc.Contains (U32_Str_Maps.Key (C)) then
                           Post_Spec_Exc.Include (U32_Str_Maps.Key (C), U32_Str_Maps.Element (C));
                        end if;
                     end loop;
                  end if;
               end if;
            end;
            if Is_Void_Tree (GBody) then
               Ctx.Cur_Task_Group_Id := Saved_Pkg_G;
               Restore_Overlays;
               return;
            end if;
         end if;

         -- Isolate per-instantiation Saved_* constraint maps across generic bodies (LRM 12.3(17), Static #10)
         declare
            Saved_Eval : constant Saved_Eval_Snapshot := Save_Eval_State (Ctx);
         begin
            Ctx.In_Gen_Body := True;
            if KIND (GBody) = DN_SUBPROGRAM_BODY then
               Emit_Generic_Subp_Inst_Body (Ctx, Inst_Id, Gen_Id, Gen_Key, GBody, Export_All, Body_Only);
            elsif KIND (GBody) = DN_PACKAGE_BODY or else KIND (GBody) = DN_BLOCK_BODY then
               Emit_Generic_Pkg_Inst_Body (Ctx, Inst_Id, Gen_Id, GBody, Gen_Is_Global, Export_All, Body_Only, Pkg_Gid, Saved_Pkg_G, Has_Dyn);
            end if;
            Restore_Eval_State (Ctx, Saved_Eval);
         end;

         Ctx.Cur_Task_Group_Id := Saved_Pkg_G;
         Restore_Overlays;
      end;
   end Emit_Generic_Instantiation;

end Cg_Stmt.Generics;
