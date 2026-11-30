-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Strings.Fixed;
with Ada.Strings.Maps.Constants;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr; use Cg_Expr;
with Lib_Binder;

package body Cg_Stmt.Decls is

   -- True iff Id is declared in the package spec (visible or private part) of a library package
   -- (including inside nested package specs declared in that library package spec).
   -- Such library package specs are compiled with Ctx.Has_Stubs = False and do NOT export @ada_selab_<Pir_No>.
   function Is_In_Lib_Pkg_Spec (Id : TREE) return Boolean is
      function Decl_List_Has_Id (DS : TREE; Target : TREE) return Boolean is
         L  : SEQ_TYPE;
         It : TREE;
      begin
         if Is_Void_Tree (DS) then
            return False;
         end if;
         L := LIST (DS);
         while not IS_EMPTY (L) loop
            POP (L, It);
            if KIND (It) in DN_SUBPROG_ENTRY_DECL | DN_PACKAGE_DECL
              and then Canonical_Def (D (AS_SOURCE_NAME, It)) = Target
            then
               return True;
            end if;
         end loop;
         return False;
      end Decl_List_Has_Id;

      Child : TREE := Canonical_Def (Id);
      Reg   : TREE;
   begin
      if Is_Void_Tree (Child) or else KIND (Child) not in CLASS_SOURCE_NAME then
         return False;
      end if;
      Reg := D (XD_REGION, Child);
      if Is_Void_Tree (Reg) or else KIND (Reg) /= DN_PACKAGE_ID then
         return False;
      end if;
      for Depth in 1 .. 16 loop
         exit when Is_Void_Tree (Reg);
         if KIND (Reg) /= DN_PACKAGE_ID then
            return False;
         end if;
         if Is_Predefined_Standard_Pkg (Reg) then
            return True;
         end if;
         declare
            PS : constant TREE := D (SM_SPEC, Reg);
         begin
            if Is_Void_Tree (PS) or else KIND (PS) /= DN_PACKAGE_SPEC then
               return False;
            end if;
            if not (Decl_List_Has_Id (D (AS_DECL_S1, PS), Child)
                    or else Decl_List_Has_Id (D (AS_DECL_S2, PS), Child))
            then
               return False;
            end if;
         end;
         Child := Reg;
         Reg   := D (XD_REGION, Reg);
      end loop;
      return True;
   end Is_In_Lib_Pkg_Spec;

   -- P6-W6.7: Unified export predicate for globals & subunit-visible local package declarations.
   function Should_Export_Global
     (Ctx        : Context;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Def        : TREE) return Boolean
   is
      Is_Gen_B : constant Boolean :=
        Length (Ctx.Gen_Inst_Tag) > 0 and then not Is_Library_Level (Def);
   begin
      return Is_Global and then Export_All and then not Is_Gen_B;
   end Should_Export_Global;

   function Is_Gen_Body_Export
     (Ctx        : Context;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Def        : TREE) return Boolean
   is
   begin
      return Is_Global and then Export_All
        and then Length (Ctx.Gen_Export_Pfx) > 0
        and then not Is_Library_Level (Def);
   end Is_Gen_Body_Export;

   -- True iff TS is a named subtype/type declaration (as opposed to an anonymous index range subtype).
   function Is_Named_Subtype_Spec (Ctx : Context; TS : TREE) return Boolean is
      SN : constant TREE := (if not Is_Void_Tree (TS) then D (XD_SOURCE_NAME, TS) else CONST_VOID);
   begin
      return not Is_Void_Tree (SN) and then KIND (SN) in CLASS_TYPE_NAME
        and then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, SN)) = TS;
   end Is_Named_Subtype_Spec;

   procedure Exclude_Anon_Array_Index_Ranges (Ctx : in out Context; Arr_T : TREE) is
      ATI : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
   begin
      for D_I in 1 .. ATI.NDims loop
         if not Is_Void_Tree (ATI.Dims (D_I).Idx_Type) then
            declare
               IT_O : constant TREE := Subst_Resolve_Type (Ctx, ATI.Dims (D_I).Idx_Type);
            begin
               if not Is_Void_Tree (IT_O) and then not Is_Named_Subtype_Spec (Ctx, IT_O) then
                  Ctx.Saved_Type_Ranges.Exclude (Tree_Key (IT_O));
               end if;
            end;
         end if;
      end loop;
   end Exclude_Anon_Array_Index_Ranges;

   procedure Eval_Dyn_Array_Bounds
     (Ctx    : in out Context;
      Ada_T  : TREE;
      Decl   : TREE;
      Firsts : out Str_Array_4;
      Lasts  : out Str_Array_4;
      NDims  : out Natural)
   is
      Sub_S : constant TREE := D (SM_INDEX_SUBTYPE_S, Resolve_Type_Spec (Ada_T));
      IL    : SEQ_TYPE := LIST (Sub_S);
      TD_N  : constant TREE := D (AS_TYPE_DEF, Decl);
      DR_L  : SEQ_TYPE :=
        (if not Is_Void_Tree (TD_N)
           and then KIND (TD_N) in DN_SUBTYPE_INDICATION | DN_CONSTRAINED_ARRAY_DEF
           and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_N))
           and then KIND (D (AS_CONSTRAINT, TD_N)) = DN_INDEX_CONSTRAINT
         then LIST (D (AS_DISCRETE_RANGE_S, D (AS_CONSTRAINT, TD_N)))
         else MAKE);
      Idx_T, DR_N : TREE;
      Dim : Natural := 0;
   begin
      while not IS_EMPTY (IL) and then Dim < Max_Array_Dims loop
         POP (IL, Idx_T);
         if not IS_EMPTY (DR_L) then
            POP (DR_L, DR_N);
         else
            DR_N := CONST_VOID;
         end if;
         Dim := Dim + 1;
         declare
            RT, RL, RH : Unbounded_String;
            F64, L64   : Unbounded_String;
            Uns_I      : Boolean;
            Dummy_SR   : Saved_Range_Info;
         begin
            if not Is_Void_Tree (DR_N) and then KIND (DR_N) = DN_RANGE_ATTRIBUTE
              and then not Try_Lookup_Saved_Range (Ctx, Idx_T, Dummy_SR)
            then
               Emit_Discrete_Range (Ctx, DR_N, RT, RL, RH);
               Uns_I := Is_Unsigned_Scalar (Idx_T, To_String (RT));
               F64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RL), To_String (RT), "i64", Is_Unsigned => Uns_I));
               L64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RH), To_String (RT), "i64", Is_Unsigned => Uns_I));
            else
               Emit_Index_Bounds (Ctx, Idx_T, F64, L64);
            end if;
            Firsts (Dim) := F64;
            Lasts (Dim)  := L64;
         end;
      end loop;
      NDims := Dim;
   end Eval_Dyn_Array_Bounds;

   procedure Emit_Init_Dyn_Array_Elements
     (Ctx      : in out Context;
      Data_Ptr : String;
      Ada_T    : TREE;
      TI       : Type_Info;
      ETI      : Type_Info;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      ND       : Natural;
      Tot64    : String;
      Init_Exp : TREE)
   is
   begin
      if not Is_Void_Tree (Init_Exp) then
         -- P3-3.7: Named array aggregate without `others` slides in object declaration!
         if KIND (Init_Exp) = DN_AGGREGATE and then Is_Named_No_Others_Agg (Init_Exp, ND) then
            declare
               SV  : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Subst_Base_Type (Ctx, Ada_T));
               Tgt : Expr_Val;
            begin
               Tgt.Kind := EK_Slice; Tgt.Reg := To_Unbounded_String (Data_Ptr); Tgt.Ada_Type := Ada_T;
               Tgt.NDims := ND; Tgt.First_Regs := Firsts; Tgt.Last_Regs := Lasts;
               Emit_Array_Length_Check (Ctx, Tgt, SV, ND);
               Emit_Copy_Composite (Ctx, Data_Ptr, SV, Ada_T);
            end;
         else
            Emit_Init_Composite (Ctx, Data_Ptr, Ada_T, Init_Exp, Firsts, Lasts);
         end if;
      elsif Elem_Needs_Default_Init (Ctx, TI.Elem_Type, ETI) then
         Emit_Default_Init_Array_Loop (Ctx, Data_Ptr, Tot64, TI.Elem_Type, ETI, Activate_Tasks => False);
      end if;
   end Emit_Init_Dyn_Array_Elements;

   procedure Register_Nested_Generic_Body
     (Ctx       : in out Context;
      Orig_Id   : TREE;
      Subst_Id  : TREE;
      Body_Node : TREE)
   is
      GK : constant Unsigned_32 := Tree_Key (Subst_Id);
   begin
      Register_Generic_Body_Node (Ctx, Subst_Id, Body_Node);
      if not Ctx.Generic_Subst.Is_Empty then
         declare
            Cur_T : constant String := To_String (Ctx.Gen_Inst_Tag);
         begin
            Ctx.Generic_Env.Include (Gen_Env_Key (Cur_T, GK), Ctx.Generic_Subst);
            if Subst_Id /= Orig_Id and then Cur_T'Length > 0 then
               Ctx.Generic_Env.Include (Gen_Env_Key ("", GK), Ctx.Generic_Subst);
            end if;
         end;
      end if;
      if Ctx.In_Gen_Body then
         Ctx.Gen_Body_Nested_Gens.Append ((Gen_Key => GK, Is_Spec => (Subst_Id /= Orig_Id)));
      end if;
   end Register_Nested_Generic_Body;

   procedure Emit_Mark_Generic_Body_Elab (Ctx : in out Context; GID : TREE) is
      GK : constant Unsigned_32 := Tree_Key (GID);
   begin
      if Ctx.Gen_Elab_Owners.Contains (GK)
        and then Ctx.Gen_Elab_Owners.Element (GK) = Ctx.Cur_Subp_Key
        and then Ctx.Gen_Elab_Locals.Contains (GK)
      then
         Emit_Inst (Ctx.E, "store.i8 1, " & To_String (Ctx.Gen_Elab_Locals.Element (GK)) & ", align 1");
      end if;
      if Ctx.Gen_Elab_Flags.Contains (GK) then
         declare
            GSym : constant String := To_String (Ctx.Gen_Elab_Flags.Element (GK));
            GA   : constant String := Next_Reg (Ctx.E, "ge1");
         begin
            Emit_Inst (Ctx.E, GA & " = addr " & GSym);
            Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
         end;
      elsif Ctx.Enable_Checks and then Is_Library_Level (GID) then
         declare
            GSym : constant String := "@ada_gelab__" & Qualified_Ada_Name (GID);
            GA   : constant String := Next_Reg (Ctx.E, "ge1");
         begin
            Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global i8, align 1");
            Emit_Inst (Ctx.E, GA & " = addr " & GSym);
            Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
         end;
      end if;
      -- LRM 3.9(8) (03_9_elab_06): if an optional-body generic inside a library package spec was
      -- instantiated before its body elaborated, raise Program_Error now!
      if Ctx.Enable_Checks and then Is_Library_Level (GID)
        and then not Is_Predefined_Top_Decl (GID)
        and then not Is_RTL_Generic (GID)
      then
         declare
            PSym : constant String := "@ada_ginst_pre__" & Qualified_Ada_Name (GID);
            PA   : constant String := Next_Reg (Ctx.E, "gpa");
            PV   : constant String := Next_Reg (Ctx.E, "gpv");
            L_Pe : constant String := Next_Label (Ctx.E, "gpre_pe");
            L_Ok : constant String := Next_Label (Ctx.E, "gpre_ok");
         begin
            Add_Global_Decl (Ctx.E, PSym, "extern " & PSym & " = global i8, align 1");
            Emit_Inst (Ctx.E, PA & " = addr " & PSym);
            Emit_Inst (Ctx.E, PV & " = load.i8 " & PA & ", align 1");
            Emit_Term (Ctx.E, "br " & PV & ", " & L_Pe & ", " & L_Ok);
            Emit_Label (Ctx.E, L_Pe);
            Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
            Emit_Label (Ctx.E, L_Ok);
         end;
      end if;
   end Emit_Mark_Generic_Body_Elab;

   -- P6-W6 dedupe: Shared object initialization at Ptr (handles scalar, constrained array, record, access, task).
   procedure Emit_Init_Object_At_Ptr
     (Ctx               : in out Context;
      Ptr               : String;
      Ada_T             : TREE;
      TI                : Type_Info;
      Init_Exp          : TREE;
      Is_Const          : Boolean;
      Default_Task_Only : Boolean := False;
      Zero_Init_Access  : Boolean := False)
   is
   begin
      if not Is_Void_Tree (Init_Exp) then
         if TI.Kind = TK_Scalar then
            declare
               V  : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
               DP : constant String := To_String (TI.Pir_Type);
               VR : constant String :=
                 Emit_Typed_Scalar_Convert
                   (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                    Ada_T, DP, Check_Range => True);
            begin
               Emit_Discriminant_Check (Ctx, VR, Ada_T, Is_Access => True);
               declare
                  MV : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, Ada_T);
               begin
                  Emit_Inst (Ctx.E,
                    "store." & DP & " " & MV & ", " & Ptr & ", align " & Img (TI.Align));
               end;
            end;
         elsif TI.Kind = TK_Constrained_Array
           and then (KIND (Init_Exp) /= DN_AGGREGATE
                     or else Is_Named_No_Others_Agg (Init_Exp, Natural'Max (1, Natural'Min (TI.NDims, Max_Array_Dims))))
         then
            declare
               ND_A   : constant Natural := Natural'Max (1, Natural'Min (TI.NDims, Max_Array_Dims));
               SV     : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
               Tgt    : Expr_Val;
            begin
               Tgt.Kind := EK_Slice; Tgt.Reg := To_Unbounded_String (Ptr); Tgt.Ada_Type := Ada_T; Tgt.NDims := ND_A;
               for D_I in 1 .. ND_A loop
                  Emit_Index_Bounds (Ctx, TI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
               end loop;
               Emit_Array_Length_Check (Ctx, Tgt, SV, ND_A);
               Emit_Copy_Composite (Ctx, Ptr, SV, Ada_T);
            end;
         else
            Emit_Init_Composite (Ctx, Ptr, Ada_T, Init_Exp);
            if TI.Kind = TK_Record then
               Emit_Discriminant_Check (Ctx, Ptr, Ada_T, Is_Access => False);
            end if;
         end if;
      elsif Default_Task_Only then
         if Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T)) then
            Emit_Default_Init (Ctx, Ptr, Ada_T);
         end if;
      elsif Zero_Init_Access and then Is_Access_Type (Subst_Resolve_Type (Ctx, Ada_T)) then
         Emit_Inst (Ctx.E, "store.ptr 0, " & Ptr & ", align 8");
      elsif not Is_Const
        and then (TI.Kind = TK_Record or else Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T))
                  or else (TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic))
      then
         Emit_Default_Init (Ctx, Ptr, Ada_T);
      end if;
   end Emit_Init_Object_At_Ptr;

   -- Shared helper (LRM 3.6.1, c35003b): verify discrete subtype mark compatibility
   -- against already-saved dynamic index bounds in canonical signed i64 without re-evaluation.
   procedure Emit_Saved_Discrete_Subtype_Check
     (Ctx    : in out Context;
      SR     : Saved_Range_Info;
      Idx_T  : TREE;
      Mark_T : TREE)
   is
      L0  : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), To_String (SR.Pir_Type), SR.Align, SR.Is_Global);
      H0  : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), To_String (SR.Pir_Type), SR.Align, SR.Is_Global);
      L64 : constant String := Emit_Widen_To_I64 (Ctx, L0, To_String (SR.Pir_Type), Idx_T);
      H64 : constant String := Emit_Widen_To_I64 (Ctx, H0, To_String (SR.Pir_Type), Idx_T);
      NE  : constant String := Next_Reg (Ctx.E, "dsne");
      L_C : constant String := Next_Label (Ctx.E, "dsc");
      L_O : constant String := Next_Label (Ctx.E, "dso");
   begin
      Emit_Inst (Ctx.E, NE & " = cmp_le_s.i64 " & L64 & ", " & H64);
      Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
      Emit_Label (Ctx.E, L_C);
      Emit_Range_Check (Ctx, L64, "i64", Mark_T);
      Emit_Range_Check (Ctx, H64, "i64", Mark_T);
      Emit_Term (Ctx.E, "jmp " & L_O);
      Emit_Label (Ctx.E, L_O);
   end Emit_Saved_Discrete_Subtype_Check;

   -- Shared helper (LRM 3.6.1 & 4.1.4, c35003a/b, c36104a/b, c36105b, c41401a, P3-3.13):
   -- Elaborate and verify index-constraint discrete ranges on object or type declarations
   -- without re-evaluating dynamic bounds already saved in Saved_Type_Ranges.
   procedure Emit_Index_Constraint_Elab_Checks
     (Ctx              : in out Context;
      IC_Host          : TREE;
      Arr_TS           : TREE;
      Eval_Plain_Range : Boolean)
   is
   begin
      if Is_Void_Tree (IC_Host)
        or else KIND (IC_Host) not in DN_CONSTRAINED_ARRAY_DEF | DN_SUBTYPE_INDICATION
        or else Is_Void_Tree (D (AS_CONSTRAINT, IC_Host))
        or else KIND (D (AS_CONSTRAINT, IC_Host)) /= DN_INDEX_CONSTRAINT
        or else Is_Void_Tree (D (AS_DISCRETE_RANGE_S, D (AS_CONSTRAINT, IC_Host)))
      then
         return;
      end if;
      declare
         DSL   : SEQ_TYPE := LIST (D (AS_DISCRETE_RANGE_S, D (AS_CONSTRAINT, IC_Host)));
         Idx_L : SEQ_TYPE :=
           (if not Is_Void_Tree (Arr_TS) and then KIND (Arr_TS) = DN_CONSTRAINED_ARRAY
              and then not Is_Void_Tree (D (SM_INDEX_SUBTYPE_S, Arr_TS))
            then LIST (D (SM_INDEX_SUBTYPE_S, Arr_TS)) else MAKE);
         DSI, Idx_Sub : TREE;
         PT_U, Lo_U, Hi_U : Unbounded_String;
         pragma Warnings (Off, PT_U); pragma Warnings (Off, Lo_U); pragma Warnings (Off, Hi_U);
      begin
         while not IS_EMPTY (DSL) loop
            POP (DSL, DSI);
            if not IS_EMPTY (Idx_L) then
               POP (Idx_L, Idx_Sub);
            else
               Idx_Sub := CONST_VOID;
            end if;
            declare
               SR : Saved_Range_Info;
               Has_SR : constant Boolean := Try_Lookup_Saved_Range (Ctx, Idx_Sub, SR);
            begin
               if Has_SR then
                  if KIND (DSI) = DN_DISCRETE_SUBTYPE then
                     declare
                        Sub_I : constant TREE := D (AS_SUBTYPE_INDICATION, DSI);
                        Con_I : constant TREE := (if not Is_Void_Tree (Sub_I) then D (AS_CONSTRAINT, Sub_I) else CONST_VOID);
                        TM_I  : constant TREE := (if not Is_Void_Tree (Sub_I) then Get_Name_Defn (D (AS_NAME, Sub_I)) else CONST_VOID);
                     begin
                        if not Is_Void_Tree (Con_I) and then not Is_Void_Tree (TM_I) and then KIND (TM_I) in CLASS_TYPE_NAME then
                           Emit_Saved_Discrete_Subtype_Check
                             (Ctx, SR, Idx_Sub, Subst_Tree (Ctx, D (SM_TYPE_SPEC, TM_I)));
                        end if;
                     end;
                  end if;
               elsif Eval_Plain_Range or else KIND (DSI) in DN_DISCRETE_SUBTYPE | DN_RANGE_ATTRIBUTE then
                  Emit_Discrete_Range (Ctx, DSI, PT_U, Lo_U, Hi_U);
               end if;
            end;
         end loop;
      end;
   end Emit_Index_Constraint_Elab_Checks;

   -- =========================================================================
   -- Variable / Constant / Object Declarations
   -- =========================================================================

   procedure Emit_Object_Decl
     (Ctx        : in out Context;
      Decl       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean)
   is
      Is_Const : constant Boolean := KIND (Decl) = DN_CONSTANT_DECL;
      Names    : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, Decl));
      Init_Exp : constant TREE := D (AS_EXP, Decl);
      VID      : TREE;
   begin
      while not IS_EMPTY (Names) loop
         POP (Names, VID);
         declare
            Can_Id   : constant TREE := Canonical_Def (VID);
            Key      : constant Unsigned_32 := Tree_Key (Can_Id);
            Ada_T    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, VID));
            TI       : constant Type_Info := Get_Type_Info (Ctx, Ada_T);
            Addr_Exp : TREE := D (SM_ADDRESS, VID);
            VInfo    : Var_Info;
         begin
            if Is_Void_Tree (Addr_Exp) and then Can_Id /= VID then
               Addr_Exp := D (SM_ADDRESS, Can_Id);
            end if;

            -- LRM 3.2.1 / 3.7.2 (c32001a/c/d/e, c32107a, c37210a, c37211e):
            -- Elaborate explicit subtype constraint BEFORE evaluating Init_Exp!
            if Ctx.Enable_Checks then
               declare
                  TD_N : constant TREE := D (AS_TYPE_DEF, Decl);
                  RT_O : constant TREE := Resolve_Type_Spec (Ada_T);
               begin
                  if not Is_Void_Tree (TD_N)
                    and then ((KIND (TD_N) = DN_SUBTYPE_INDICATION and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_N)))
                              or else KIND (TD_N) = DN_CONSTRAINED_ARRAY_DEF)
                    and then not Is_Void_Tree (RT_O)
                    and then KIND (RT_O) in DN_CONSTRAINED_ACCESS | DN_CONSTRAINED_RECORD | DN_CONSTRAINED_ARRAY
                                          | DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED
                  then
                     Ctx.Saved_Type_Ranges.Exclude (Tree_Key (RT_O));
                     Ctx.Saved_Type_Discs.Exclude (Tree_Key (RT_O));
                     if KIND (RT_O) = DN_CONSTRAINED_ARRAY then
                        declare
                           RTI_O : constant Type_Info := Get_Type_Info (Ctx, RT_O);
                           ET_O  : constant TREE := Subst_Resolve_Type (Ctx, RTI_O.Elem_Type);
                        begin
                           Exclude_Anon_Array_Index_Ranges (Ctx, RT_O);
                           if not Is_Void_Tree (ET_O)
                             and then not Is_Named_Subtype_Spec (Ctx, ET_O)
                             and then KIND (TD_N) = DN_CONSTRAINED_ARRAY_DEF
                             and then not Is_Void_Tree (D (AS_SUBTYPE_INDICATION, TD_N))
                             and then not Is_Void_Tree (D (AS_CONSTRAINT, D (AS_SUBTYPE_INDICATION, TD_N)))
                           then
                              Ctx.Saved_Type_Ranges.Exclude (Tree_Key (ET_O));
                              Ctx.Saved_Type_Discs.Exclude (Tree_Key (ET_O));
                              if KIND (ET_O) = DN_CONSTRAINED_ARRAY then
                                 Exclude_Anon_Array_Index_Ranges (Ctx, ET_O);
                              end if;
                           end if;
                        end;
                     elsif KIND (RT_O) = DN_CONSTRAINED_ACCESS then
                        declare
                           DT_O : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_O));
                        begin
                           if not Is_Void_Tree (DT_O) then
                              Ctx.Saved_Type_Ranges.Exclude (Tree_Key (DT_O));
                              Ctx.Saved_Type_Discs.Exclude (Tree_Key (DT_O));
                              if KIND (DT_O) = DN_CONSTRAINED_ARRAY then
                                 Exclude_Anon_Array_Index_Ranges (Ctx, DT_O);
                              end if;
                           end if;
                        end;
                     end if;
                     declare
                        Mark_T : constant TREE :=
                          (if KIND (TD_N) = DN_SUBTYPE_INDICATION
                             and then not Is_Void_Tree (D (AS_NAME, TD_N))
                             and then not Is_Void_Tree (Get_Name_Defn (D (AS_NAME, TD_N)))
                             and then KIND (Get_Name_Defn (D (AS_NAME, TD_N))) in CLASS_TYPE_NAME
                           then D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, TD_N)))
                           else CONST_VOID);
                        Has_Real_C : constant Boolean :=
                          KIND (TD_N) = DN_SUBTYPE_INDICATION
                          and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_N))
                          and then KIND (D (AS_CONSTRAINT, TD_N)) in DN_FLOAT_CONSTRAINT | DN_FIXED_CONSTRAINT;
                     begin
                        Emit_Type_Elab_Checks (Ctx, RT_O, Mark_Type => Mark_T, Has_Real_Constraint => Has_Real_C);
                        -- P3-3.13 + Unified per-object frozen ranges/discs (multi-id, nested capture, cross-CU export)
                        Save_Obj_Per_Var_Constraints (Ctx, Can_Id, RT_O, Is_Global => Is_Global, Export_All => Export_All);
                     end;
                     -- LRM 3.6.1 & 4.1.4 (c35003a/b, c36104a/b, c36105b, c41401a, P3-3.13):
                     -- Check discrete subtype mark compatibility without re-evaluating dynamic index bounds!
                     Emit_Index_Constraint_Elab_Checks (Ctx, TD_N, RT_O, Eval_Plain_Range => False);
                  end if;
               end;
            end if;

            -- Explicit Ada 83 address clause: `for X use at Addr;`
            if not Is_Void_Tree (Addr_Exp) then
               declare
                  function Has_Unbound_Var (N : TREE; Depth : Natural := 0) return Boolean is
                  begin
                     if Is_Void_Tree (N) or else Depth > 24 then return False; end if;
                     case KIND (N) is
                        when DN_USED_OBJECT_ID =>
                           declare
                              D_N : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, N)));
                           begin
                              if not Is_Void_Tree (D_N) and then KIND (D_N) in DN_VARIABLE_ID | DN_CONSTANT_ID
                                and then D (XD_REGION, D_N) = D (XD_REGION, Can_Id)
                                and then not Ctx.Vars.Contains (Tree_Key (D_N))
                              then
                                 return True;
                              end if;
                           end;
                           return False;
                        when DN_SELECTED =>
                           return Has_Unbound_Var (D (AS_NAME, N), Depth + 1)
                             or else Has_Unbound_Var (D (AS_DESIGNATOR, N), Depth + 1);
                        when DN_ATTRIBUTE =>
                           return Has_Unbound_Var (D (AS_NAME, N), Depth + 1);
                        when DN_PARENTHESIZED | DN_CONVERSION | DN_QUALIFIED | DN_ALL =>
                           return Has_Unbound_Var (D (AS_EXP, N), Depth + 1);
                        when DN_INDEXED =>
                           if Has_Unbound_Var (D (AS_NAME, N), Depth + 1) then return True; end if;
                           if not Is_Void_Tree (D (AS_EXP_S, N)) then
                              declare
                                 IL : SEQ_TYPE := LIST (D (AS_EXP_S, N));
                                 IE : TREE;
                              begin
                                 while not IS_EMPTY (IL) loop
                                    POP (IL, IE);
                                    if Has_Unbound_Var (IE, Depth + 1) then return True; end if;
                                 end loop;
                              end;
                           end if;
                           return False;
                        when DN_SLICE =>
                           return Has_Unbound_Var (D (AS_NAME, N), Depth + 1);
                        when DN_FUNCTION_CALL =>
                           declare
                              PS : constant TREE := D (SM_NORMALIZED_PARAM_S, N);
                              GS : constant TREE := (if not Is_Void_Tree (PS) then PS else D (AS_GENERAL_ASSOC_S, N));
                           begin
                              if not Is_Void_Tree (GS) then
                                 declare
                                    L : SEQ_TYPE := LIST (GS);
                                    E : TREE;
                                 begin
                                    while not IS_EMPTY (L) loop
                                       POP (L, E);
                                       if KIND (E) in DN_ASSOC | DN_NAMED then E := D (AS_EXP, E); end if;
                                       if Has_Unbound_Var (E, Depth + 1) then return True; end if;
                                    end loop;
                                 end;
                              end if;
                           end;
                           return False;
                        when others =>
                           return False;
                     end case;
                  end Has_Unbound_Var;

                  Defer_Addr : constant Boolean := Has_Unbound_Var (Addr_Exp);
                  PtrR : Unbounded_String;
               begin
                  if not Defer_Addr then
                     declare
                        AV  : constant Expr_Val := Emit_Expr (Ctx, Addr_Exp);
                        A64 : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i64");
                        PR  : constant String := Next_Reg (Ctx.E, "acptr");
                     begin
                        Emit_Inst (Ctx.E, PR & " = inttoptr.ptr " & A64);
                        PtrR := To_Unbounded_String (PR);
                     end;
                  end if;
                  if Is_Global then
                     declare
                        Do_Exp   : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id);
                        GSym     : constant String :=
                          (if Do_Exp then "@ada_aptr__" & Qualified_Ada_Name (Can_Id)
                           else "@ada_aptr__" & Qualified_Ada_Name (Can_Id) & "_" & Tree_Key_Str (Can_Id) & To_String (Ctx.Gen_Inst_Tag));
                        Link     : constant String := (if Do_Exp then "export " else "");
                        GA       : constant String := Next_Reg (Ctx.E, "gpa");
                     begin
                        Add_Global_Decl (Ctx.E, GSym,
                          Link & GSym & " = global ptr = zeroinit, align 8");
                        if not Defer_Addr then
                           Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                           Emit_Inst (Ctx.E, "store.ptr " & To_String (PtrR) & ", " & GA & ", align 8");
                        end if;
                        VInfo.Kind       := VK_Global_Ptr;
                        VInfo.Pir_Name   := To_Unbounded_String (GSym);
                        VInfo.Pir_Type   := TI.Pir_Type;
                        VInfo.Ada_Type   := Ada_T;
                        VInfo.Align      := TI.Align;
                        VInfo.Owner_Subp := 0;
                        VInfo.Has_Desc   := Defer_Addr;
                        Ctx.Vars.Include (Key, VInfo);
                     end;
                  elsif Defer_Addr then
                     declare
                        Slot : constant String := Next_Reg (Ctx.E, "aptr_" & Sanitize_Ident (Sym_Name (VID)) & "_");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Slot & " = alloca ptr, align 8");
                        VInfo.Kind       := VK_Local_Ptr;
                        VInfo.Pir_Name   := To_Unbounded_String (Slot);
                        VInfo.Pir_Type   := TI.Pir_Type;
                        VInfo.Ada_Type   := Ada_T;
                        VInfo.Align      := TI.Align;
                        VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                        VInfo.Has_Desc   := True;
                        if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                           VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                        end if;
                        Ctx.Vars.Include (Key, VInfo);
                        Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Slot);
                     end;
                  else
                     VInfo.Kind       := VK_Local_Alloca;
                     VInfo.Pir_Name   := PtrR;
                     VInfo.Pir_Type   := TI.Pir_Type;
                     VInfo.Ada_Type   := Ada_T;
                     VInfo.Align      := TI.Align;
                     VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                     if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                        VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                     end if;
                     Ctx.Vars.Include (Key, VInfo);
                     Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, To_String (PtrR));
                  end if;
                  if not Defer_Addr then
                     Emit_Init_Object_At_Ptr (Ctx, To_String (PtrR), Ada_T, TI, Init_Exp, Is_Const, Default_Task_Only => True);
                  end if;
               end;

            -- Fast path for compile-time static scalar constants (check subtype range first! c32111b)
            elsif Is_Const and then TI.Kind = TK_Scalar and then not Is_Void_Tree (Init_Exp)
              and then Has_Static_Val (Safe_SM_Value (Init_Exp))
              and then not Is_Access_Type (Ada_T)
            then
               declare
                  Raised_CE : Boolean := False;
               begin
                  declare
                     Can_Fast : Boolean := True;
                     St       : Boolean := False;
                     Lo, Hi   : Integer_64 := 0;
                  begin
                     if Is_Discrete_Type (Ada_T) then
                        Get_Discrete_Bounds (Ada_T, St, Lo, Hi);
                        if not St then
                           Can_Fast := False;
                        else
                           declare
                              Val_C : Integer_64;
                              Ovf_C : Boolean;
                           begin
                              Eval_Int64_Checked (Safe_SM_Value (Init_Exp), Val_C, Ovf_C);
                              if Ovf_C or else Val_C < Lo or else Val_C > Hi then
                                 if Ctx.Enable_Checks then
                                    Emit_Always_Raise (Ctx, Prefix => "sc_u");
                                    Raised_CE := True;
                                 end if;
                              end if;
                           end;
                        end if;
                     else
                        Can_Fast := False;
                     end if;
                     if not Can_Fast and then Ctx.Enable_Checks then
                        declare
                           V  : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
                           VR : constant String :=
                             Emit_Typed_Scalar_Convert (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                               Ada_T, To_String (TI.Pir_Type), Check_Range => True);
                           pragma Unreferenced (VR);
                        begin
                           null;
                        end;
                     end if;
                  end;
                  VInfo.Ada_Type   := Ada_T;
                  VInfo.Pir_Type   := TI.Pir_Type;
                  VInfo.Align      := TI.Align;
                  VInfo.Owner_Subp := 0;
                  if Is_Float_Type (Ada_T) then
                     VInfo.Kind      := VK_Const_Float;
                     VInfo.Const_F64 := Eval_Float64 (Safe_SM_Value (Init_Exp));
                  elsif Is_Fixed_Type (Ada_T) then
                     VInfo.Kind := VK_Const_Int;
                     declare
                        Tick_V : Integer_64;
                        Tick_O : Boolean;
                     begin
                        Eval_Fixed_Ticks_Exact_Checked (Safe_SM_Value (Init_Exp), Ada_T, Tick_V, Tick_O);
                        if Tick_O and then Ctx.Enable_Checks then
                           Emit_Always_Raise (Ctx, Prefix => "scx_u");
                           Raised_CE := True;
                        end if;
                        VInfo.Const_I64 := Tick_V;
                     end;
                  else
                     VInfo.Kind      := VK_Const_Int;
                     VInfo.Const_I64 := Eval_Int64 (Safe_SM_Value (Init_Exp));
                  end if;
                  Ctx.Vars.Include (Key, VInfo);
                  -- LRM 7.4.3 / P6-W6.7: for exported library-level OR subunit-visible scalar constants
                  -- (including full deferred constants & lib generic inst specs), also define & initialize the exported global!
                  if Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id) then
                     declare
                        GSym : constant String := "@ada_g__" & Qualified_Ada_Name (Can_Id);
                        PT_S : constant String := To_String (TI.Pir_Type);
                     begin
                        Add_Global_Decl (Ctx.E, GSym,
                          "export " & GSym & " = global " & PT_S & " = zeroinit, align " & Img (TI.Align));
                        if not Raised_CE then
                           declare
                              GA : constant String := Next_Reg (Ctx.E, "scga");
                              CV : constant String :=
                                (if VInfo.Kind = VK_Const_Float then
                                    Emit_Float_Const_Safe (Ctx, VInfo.Const_F64, PT_S, "scv", Raise_On_Overflow => False)
                                 else
                                    Emit_Int_Const (Ctx, VInfo.Const_I64, PT_S, "scv"));
                           begin
                              Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                              declare
                                 MCV : constant String := Emit_Mem_Encode_Scalar (Ctx, CV, PT_S, Ada_T);
                              begin
                                 Emit_Inst (Ctx.E, "store." & PT_S & " " & MCV & ", " & GA & ", align " & Img (TI.Align));
                              end;
                           end;
                        end if;
                     end;
                  end if;
               end;

            elsif Is_Global and then (TI.Kind = TK_Unconstrained_Array or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)) then
               declare
                  Do_Exp   : constant Boolean :=
                    Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id)
                    or else Is_Gen_Body_Export (Ctx, Is_Global, Export_All, Can_Id);
                  GSym     : constant String :=
                    (if Is_Gen_Body_Export (Ctx, Is_Global, Export_All, Can_Id) then
                        "@ada_gb__" & To_String (Ctx.Gen_Export_Pfx) & Qualified_Ada_Name (Can_Id)
                     elsif Do_Exp then "@ada_g__" & Qualified_Ada_Name (Can_Id)
                     else "@ada_g__" & Qualified_Ada_Name (Can_Id) & "_" & Tree_Key_Str (Can_Id) & To_String (Ctx.Gen_Inst_Tag));
                  Link     : constant String := (if Do_Exp then "export " else "");
                  Stor_K   : constant String :=
                    (if not Is_Library_Level (Can_Id)
                       and then (Ctx.Cur_Subp_Key /= 0 or else Ctx.In_Subunit or else Is_Task_Body_Local (Can_Id))
                     then "tls " else "global ");
                  GA   : constant String := Next_Reg (Ctx.E, "ga");
                  ETI  : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                  EAl  : constant Natural := Elem_Storage_Align (ETI);
                  ESz  : constant Natural := Elem_Storage_Size (ETI);
                  ND   : Natural := Natural'Max (1, Natural'Min (TI.NDims, Max_Array_Dims));
                  Data_Ptr : Unbounded_String;
               begin
                  Add_Global_Decl (Ctx.E, GSym,
                    Link & GSym & " = " & Stor_K & "@__ada_arr_desc = zeroinit, align 8");
                  if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id) then
                     declare
                        Sav_R : constant String := Next_Reg (Ctx.E, "sdsv");
                        Flg_R : constant String := Next_Reg (Ctx.E, "sdfl");
                        Cur_P : constant String := Next_Reg (Ctx.E, "sdcp");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Sav_R & " = alloca @__ada_arr_desc, align 8");
                        Emit_Entry_Alloca (Ctx.E, Flg_R & " = alloca i8, align 1");
                        Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_R & ", align 1");
                        Emit_Inst (Ctx.E, Cur_P & " = addr " & GSym);
                        Emit_Inst (Ctx.E, "memcpy " & Sav_R & ", " & Cur_P & ", " & Img (Arr_Desc_Size) & ", align 8");
                        Emit_Inst (Ctx.E, "store.i8 1, " & Flg_R & ", align 1");
                        Ctx.Stub_Restores.Append
                          ((Ptr_Reg   => To_Unbounded_String (GSym),
                            Loc_Reg   => To_Unbounded_String (Sav_R),
                            Pir_Type  => To_Unbounded_String ("@__ada_arr_desc"),
                            Align     => 8,
                            Ada_Type  => CONST_VOID,
                            Byte_Size => Arr_Desc_Size,
                            Flag_Reg  => To_Unbounded_String (Flg_R)));
                     end;
                  elsif Ctx.Record_Subu_Body_Vars then
                     Ctx.Subu_Body_Vars.Append
                       ((Ptr_Reg   => To_Unbounded_String (GSym),
                         Loc_Reg   => Null_Unbounded_String,
                         Pir_Type  => To_Unbounded_String ("@__ada_arr_desc"),
                         Align     => 8,
                         Ada_Type  => CONST_VOID,
                         Byte_Size => Arr_Desc_Size,
                         Flag_Reg  => Null_Unbounded_String));
                  end if;
                  VInfo.Kind        := VK_Dyn_Array;
                  VInfo.Pir_Name    := To_Unbounded_String (GSym);
                  VInfo.Pir_Type    := To_Unbounded_String ("ptr");
                  VInfo.Ada_Type    := Ada_T;
                  VInfo.Align       := EAl;
                  if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id) then
                     VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                     if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                        VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                     end if;
                     if VInfo.Captured_Slot > 0 then
                        declare
                           SpA : constant String := Next_Reg (Ctx.E, "dgsp");
                        begin
                           Emit_Inst (Ctx.E, SpA & " = addr " & GSym);
                           Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, SpA);
                        end;
                     end if;
                  else
                     VInfo.Owner_Subp := 0;
                  end if;
                  VInfo.Has_Desc    := True;
                  VInfo.Desc_Global := To_Unbounded_String (GSym);

                  if TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic
                    and then not (Is_Const and then Is_Void_Tree (Init_Exp))
                  then
                     declare
                        Tot64 : Unbounded_String;
                        Byt   : Unbounded_String;
                     begin
                        Eval_Dyn_Array_Bounds (Ctx, Ada_T, Decl, VInfo.First_Regs, VInfo.Last_Regs, ND);
                        VInfo.NDims := ND;
                        Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, ND, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
                        declare
                           AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "gal");
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", AlB, "ptr", Data_Ptr);
                        end;
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        Emit_Store_Arr_Desc (Ctx, GA, To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                        Ctx.Vars.Include (Key, VInfo);
                        Emit_Init_Dyn_Array_Elements
                          (Ctx, To_String (Data_Ptr), Ada_T, TI, ETI,
                           VInfo.First_Regs, VInfo.Last_Regs, ND, To_String (Tot64), Init_Exp);
                     end;
                  elsif not Is_Void_Tree (Init_Exp) then
                     declare
                        Src   : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
                        Tot64 : Unbounded_String;
                        Byt   : Unbounded_String;
                     begin
                        ND := Natural'Max (1, Natural'Min ((if Src.NDims > 0 then Src.NDims else ND), Max_Array_Dims));
                        VInfo.NDims := ND;
                        for D_Idx in 1 .. ND loop
                           Get_Array_Dim_Bounds (Ctx, Src, D_Idx, VInfo.First_Regs (D_Idx), VInfo.Last_Regs (D_Idx));
                        end loop;
                        Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, ND, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
                        declare
                           AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "gal");
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", AlB, "ptr", Data_Ptr);
                        end;
                        Emit_Copy_Composite (Ctx, To_String (Data_Ptr), Src, Ada_T);
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        Emit_Store_Arr_Desc (Ctx, GA, To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                        Ctx.Vars.Include (Key, VInfo);
                     end;
                  else
                     VInfo.NDims := ND;
                     Ctx.Vars.Include (Key, VInfo);
                  end if;
               end;

            elsif Is_Global then
               declare
                  Do_Exp   : constant Boolean :=
                    Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id)
                    or else Is_Gen_Body_Export (Ctx, Is_Global, Export_All, Can_Id);
                  GSym     : constant String :=
                    (if Is_Gen_Body_Export (Ctx, Is_Global, Export_All, Can_Id) then
                        "@ada_gb__" & To_String (Ctx.Gen_Export_Pfx) & Qualified_Ada_Name (Can_Id)
                     elsif Do_Exp then "@ada_g__" & Qualified_Ada_Name (Can_Id)
                     else "@ada_g__" & Qualified_Ada_Name (Can_Id) & "_" & Tree_Key_Str (Can_Id) & To_String (Ctx.Gen_Inst_Tag));
                  Link     : constant String := (if Do_Exp then "export " else "");
                  Stor_K   : constant String :=
                    (if not Is_Library_Level (Can_Id)
                       and then (Ctx.Cur_Subp_Key /= 0 or else Ctx.In_Subunit or else Is_Task_Body_Local (Can_Id))
                     then "tls " else "global ");
                  PT_S     : constant String := To_String (TI.Pir_Type);
                  Is_Sc    : constant Boolean := TI.Kind = TK_Scalar;
                  Save_Sz  : constant Natural := (if Is_Sc then 0 else Natural'Max (1, TI.Byte_Size));
               begin
                  Add_Global_Decl (Ctx.E, GSym,
                    Link & GSym & " = " & Stor_K & PT_S & " = zeroinit, align " & Img (TI.Align));
                  if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id)
                    and then (Is_Sc or else TI.Byte_Size <= 65_536)
                  then
                     declare
                        Sav_R : constant String := Next_Reg (Ctx.E, "svsv");
                        Flg_R : constant String := Next_Reg (Ctx.E, "svfl");
                        Cur_P : constant String := Next_Reg (Ctx.E, "svcp");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Sav_R & " = alloca " & PT_S & ", align " & Img (TI.Align));
                        Emit_Entry_Alloca (Ctx.E, Flg_R & " = alloca i8, align 1");
                        Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_R & ", align 1");
                        Emit_Inst (Ctx.E, Cur_P & " = addr " & GSym);
                        if Is_Sc then
                           declare
                              Old_V : constant String := Next_Reg (Ctx.E, "svov");
                           begin
                              Emit_Inst (Ctx.E, Old_V & " = load." & PT_S & " " & Cur_P & ", align " & Img (TI.Align));
                              Emit_Inst (Ctx.E, "store." & PT_S & " " & Old_V & ", " & Sav_R & ", align " & Img (TI.Align));
                           end;
                        else
                           Emit_Inst (Ctx.E, "memcpy " & Sav_R & ", " & Cur_P & ", " & Img (Save_Sz) & ", align " & Img (Natural'Max (1, TI.Align)));
                        end if;
                        Emit_Inst (Ctx.E, "store.i8 1, " & Flg_R & ", align 1");
                        Ctx.Stub_Restores.Append
                          ((Ptr_Reg   => To_Unbounded_String (GSym),
                            Loc_Reg   => To_Unbounded_String (Sav_R),
                            Pir_Type  => TI.Pir_Type,
                            Align     => TI.Align,
                            Ada_Type  => CONST_VOID,
                            Byte_Size => Save_Sz,
                            Flag_Reg  => To_Unbounded_String (Flg_R)));
                     end;
                  elsif Ctx.Record_Subu_Body_Vars and then not Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T)) then
                     Ctx.Subu_Body_Vars.Append
                       ((Ptr_Reg   => To_Unbounded_String (GSym),
                         Loc_Reg   => Null_Unbounded_String,
                         Pir_Type  => TI.Pir_Type,
                         Align     => TI.Align,
                         Ada_Type  => CONST_VOID,
                         Byte_Size => Natural'Max (1, TI.Byte_Size),
                         Flag_Reg  => Null_Unbounded_String));
                  end if;
                  VInfo.Kind       := VK_Global;
                  VInfo.Pir_Name   := To_Unbounded_String (GSym);
                  VInfo.Pir_Type   := TI.Pir_Type;
                  VInfo.Ada_Type   := Ada_T;
                  VInfo.Align      := TI.Align;
                  if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id) then
                     VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                     if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                        VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                     end if;
                     if VInfo.Captured_Slot > 0 then
                        declare
                           SpA : constant String := Next_Reg (Ctx.E, "tgsp");
                        begin
                           Emit_Inst (Ctx.E, SpA & " = addr " & GSym);
                           Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, SpA);
                        end;
                     end if;
                  else
                     VInfo.Owner_Subp := 0;
                  end if;
                  Ctx.Vars.Include (Key, VInfo);

                  if not Is_Void_Tree (Init_Exp)
                    or else (not Is_Const
                             and then (TI.Kind = TK_Record or else Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T))
                                       or else (TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic)))
                  then
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "ga");
                     begin
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        Emit_Init_Object_At_Ptr (Ctx, GA, Ada_T, TI, Init_Exp, Is_Const);
                     end;
                  end if;
               end;

            elsif TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic
              and then not (Is_Const and then Is_Void_Tree (Init_Exp))
            then
               -- Dynamic-bound local array -> PIR alloca_dyn!
               Has_Dyn := True;
               declare
                  ETI   : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                  EAl   : constant Natural := Elem_Storage_Align (ETI);
                  ESz   : constant Natural := Elem_Storage_Size (ETI);
                  Dim   : Natural := 0;
                  Tot64 : Unbounded_String;
                  Byt   : Unbounded_String;
               begin
                  VInfo.Kind       := VK_Dyn_Array;
                  VInfo.Ada_Type   := Ada_T;
                  VInfo.Pir_Type   := To_Unbounded_String ("ptr");
                  VInfo.Align      := EAl;
                  VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                  Eval_Dyn_Array_Bounds (Ctx, Ada_T, Decl, VInfo.First_Regs, VInfo.Last_Regs, Dim);
                  VInfo.NDims := Dim;
                  Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, Dim, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
                  declare
                     Too : constant String := Next_Reg (Ctx.E, "dbyt");
                     AlB : Unbounded_String;
                     Ptr : constant String := Next_Reg (Ctx.E, "darr");
                  begin
                     if Ctx.Enable_Checks then
                        -- Raise STORAGE_ERROR on huge dynamic stack array (c52103x)
                        declare
                           L_F : constant String := Next_Label (Ctx.E, "dbf");
                           L_K : constant String := Next_Label (Ctx.E, "dbk");
                        begin
                           Emit_Inst (Ctx.E, Too & " = cmp_gt_s.i64 " & To_String (Byt) & ", 4194304");
                           Emit_Term (Ctx.E, "br " & Too & ", " & L_F & ", " & L_K);
                           Emit_Label (Ctx.E, L_F);
                           Emit_Raise_Tag (Ctx, Storage_Error_Tag (Ctx));
                           Emit_Label (Ctx.E, L_K);
                        end;
                     end if;
                     AlB := To_Unbounded_String (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "dal"));
                     Emit_Inst (Ctx.E, Ptr & " = alloca_dyn " & To_String (AlB) & ", align " & Img (EAl));
                     VInfo.Pir_Name := To_Unbounded_String (Ptr);
                     if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                        VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                     end if;
                     if VInfo.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                        declare
                           DR : constant String := Next_Reg (Ctx.E, "cdesc");
                        begin
                           Emit_Entry_Alloca (Ctx.E, DR & " = alloca @__ada_arr_desc, align 8");
                           Emit_Store_Arr_Desc (Ctx, DR, Ptr, VInfo.First_Regs, VInfo.Last_Regs, Dim);
                           Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, DR);
                           VInfo.Has_Desc := True;
                        end;
                     end if;
                     Ctx.Vars.Include (Key, VInfo);
                     Emit_Init_Dyn_Array_Elements
                       (Ctx, Ptr, Ada_T, TI, ETI, VInfo.First_Regs, VInfo.Last_Regs, Dim, To_String (Tot64), Init_Exp);
                  end;
               end;

            elsif TI.Kind = TK_Unconstrained_Array and then not Is_Void_Tree (Init_Exp) then
               -- Unconstrained constant/variable initialized from an expression (e.g. S : String := Make(N);)
               declare
                  Src : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
                  ND  : constant Natural := (if Src.NDims > 0 then Src.NDims else (if TI.NDims > 0 then TI.NDims else 1));
                  Data_Ptr : Unbounded_String := Src.Reg;
               begin
                  VInfo.Kind       := VK_Dyn_Array;
                  VInfo.Pir_Type   := To_Unbounded_String ("ptr");
                  VInfo.Ada_Type   := Ada_T;
                  VInfo.Align      := Src.Align;
                  VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                  VInfo.NDims      := ND;
                  for D_Idx in 1 .. ND loop
                     Get_Array_Dim_Bounds (Ctx, Src, D_Idx, VInfo.First_Regs (D_Idx), VInfo.Last_Regs (D_Idx));
                  end loop;

                  -- Always copy non-literal unconstrained initializers (even for `constant String := S;`)
                  -- so mutating S later never mutates the constant C! (LRM 3.2.1)
                  if not Is_Const or else KIND (Init_Exp) /= DN_STRING_LITERAL then
                     declare
                        ETI   : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                        EAl   : constant Natural := Elem_Storage_Align (ETI);
                        ESz   : constant Natural := Elem_Storage_Size (ETI);
                        Tot64 : Unbounded_String;
                        Byt   : Unbounded_String;
                        Buf_U : Unbounded_String;
                     begin
                        Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, ND, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Byt) & ", " & Img (EAl), "ptr", Buf_U);
                        Emit_Copy_Composite (Ctx, To_String (Buf_U), Src, Ada_T);
                        Data_Ptr := Buf_U;
                        VInfo.Align := EAl;
                     end;
                  end if;

                  VInfo.Pir_Name := Data_Ptr;
                  if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                     VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                  end if;
                  if VInfo.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                     declare
                        DR : constant String := Next_Reg (Ctx.E, "cdesc");
                     begin
                        Emit_Entry_Alloca (Ctx.E, DR & " = alloca @__ada_arr_desc, align 8");
                        Emit_Store_Arr_Desc (Ctx, DR, To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                        Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, DR);
                        VInfo.Has_Desc := True;
                     end;
                  end if;
                  Ctx.Vars.Include (Key, VInfo);
               end;

            else
               -- Standard local fixed alloca (hoisted to .entry for mem2reg; large objects in inner
               -- declare blocks use alloca_dyn so untaken branches don't overflow stack and handlers catch Storage_Error!)
               declare
                  Reg : constant String := Next_Reg (Ctx.E, "v_" & Sanitize_Ident (Sym_Name (VID)) & "_");
               begin
                  if TI.Byte_Size > 65_536 and then Length (Latest_Cleanup_Reg (Ctx, CK_SP_Mark)) > 0 then
                     if TI.Byte_Size > 4_194_304 then
                        Emit_Raise_Tag (Ctx, Storage_Error_Tag (Ctx));
                        Emit_Label (Ctx.E, Next_Label (Ctx.E, "sov_u"));
                        Emit_Inst (Ctx.E, Reg & " = const.ptr 0");
                     else
                        declare
                           Sz_R : constant String := Next_Reg (Ctx.E, "bsz");
                        begin
                           Emit_Inst (Ctx.E, Sz_R & " = const.i64 " & Img (TI.Byte_Size));
                           Emit_Inst (Ctx.E, Reg & " = alloca_dyn " & Sz_R & ", align " & Img (TI.Align));
                        end;
                     end if;
                  else
                     Emit_Entry_Alloca (Ctx.E, Reg & " = alloca " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
                  end if;
                  VInfo.Kind       := VK_Local_Alloca;
                  VInfo.Pir_Name   := To_Unbounded_String (Reg);
                  VInfo.Pir_Type   := TI.Pir_Type;
                  VInfo.Ada_Type   := Ada_T;
                  VInfo.Align      := TI.Align;
                  VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                  if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                     VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                  end if;
                  Ctx.Vars.Include (Key, VInfo);

                  Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Reg);
                  Emit_Init_Object_At_Ptr (Ctx, Reg, Ada_T, TI, Init_Exp, Is_Const, Zero_Init_Access => True);
               end;
            end if;
         end;
      end loop;
   end Emit_Object_Decl;

   -- =========================================================================
   -- Declarative Part Processing (2-pass: specs/generics then bodies/objects)
   -- =========================================================================

   procedure Pre_Register_Subp
     (Ctx            : in out Context;
      Subp_Id        : TREE;
      Spec_Node      : TREE;
      Parent_Subp    : Unsigned_32;
      Is_Subunit     : Boolean := False;
      Force_Remangle : Boolean := False)
   is
      Can : constant TREE := Canonical_Def (Subp_Id);
      Key : constant Unsigned_32 := Tree_Key (Can);
      SI  : Subp_Info;
   begin
      if Ctx.Subps.Contains (Key) then
         SI := Ctx.Subps.Element (Key);
      end if;
      if Force_Remangle then
         SI.Pir_Name := To_Unbounded_String (Mangle_Subp_Name (Ctx, Can, Spec_Node, Is_Subunit => Is_Subunit));
      elsif Length (SI.Pir_Name) = 0
        or else (Length (Ctx.Gen_Inst_Tag) > 0
                 and then Ada.Strings.Fixed.Index (To_String (SI.Pir_Name), To_String (Ctx.Gen_Inst_Tag)) = 0
                 and then To_String (Ctx.Gen_Inst_Tag) /= "_gi" & Tree_Key_Str (Can)
                 and then not Is_Subunit and then not Is_Library_Level (Can))
      then
         -- Reset stale metadata (Needs_SL, Has_Frame, Frame_Type, Elab_Flag) when re-registering under a new generic instantiation!
         SI := (others => <>);
         if Length (Ctx.Gen_Export_Pfx) > 0 and then Parent_Subp = 0
           and then not Is_Subunit and then not Is_Library_Level (Can)
         then
            declare
               Base_M : constant String := Mangle_Subp_Name (Ctx, Can, Spec_Node, Is_Subunit => True);
               Tail   : constant String :=
                 (if Base_M'Length > 1 and then Base_M (Base_M'First) = '@'
                  then Base_M (Base_M'First + 1 .. Base_M'Last) else Base_M);
            begin
               SI.Pir_Name := To_Unbounded_String ("@ada_gb__" & To_String (Ctx.Gen_Export_Pfx) & Tail);
            end;
         else
            SI.Pir_Name := To_Unbounded_String (Mangle_Subp_Name (Ctx, Can, Spec_Node, Is_Subunit => Is_Subunit));
         end if;
      end if;
      SI.Spec_Node      := Spec_Node;
      SI.Parent_Subp    := Parent_Subp;
      SI.Is_C_Interface := Is_C_Interfaced (Can);
      SI.Is_C_Export    := Get_C_Export_Name (Ctx, Can)'Length > 0;
      if SI.Is_C_Interface or else SI.Is_C_Export then
         SI.Needs_SL := False;
      elsif Parent_Subp /= 0 and then Ctx.Subps.Contains (Parent_Subp) then
         declare
            PSI : constant Subp_Info := Ctx.Subps.Element (Parent_Subp);
         begin
            if Length (PSI.Frame_Display_Sym) > 0 then
               SI.Needs_SL          := False;
               SI.SL_Display_Global := PSI.Frame_Display_Sym;
            elsif PSI.Has_Frame or else PSI.Needs_SL then
               SI.Needs_SL := True;
            end if;
         end;
      end if;
      SI.Is_Function := KIND (Spec_Node) = DN_FUNCTION_SPEC;
      if SI.Is_Function then
         declare
            RDef : constant TREE := Get_Name_Defn (D (AS_NAME, Spec_Node));
         begin
            SI.Ret_Type := (if not Is_Void_Tree (RDef) then Subst_Tree (Ctx, D (SM_TYPE_SPEC, RDef)) else CONST_VOID);
         end;
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
         begin
            SI.Ret_Composite := RTI.Kind /= TK_Scalar;
            SI.Ret_Uncon_Arr := RTI.Kind = TK_Unconstrained_Array
              or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic);
         end;
      end if;
      Ctx.Subps.Include (Key, SI);
   end Pre_Register_Subp;

   procedure Emit_Decl_Items
     (Ctx        : in out Context;
      Item_S     : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : out Boolean;
      Only_Item  : TREE := CONST_VOID)
   is
      L        : SEQ_TYPE := MAKE;
      Item     : TREE;
      Done_One : Boolean;

      -- Unified recursive pre-registration for nested package specs (both Pass 1 and DN_STUB subunit rebinding)
      procedure Pre_Reg_Nested_Items (DS : TREE; Force_Subunit_Extern : Boolean := False) is
         PL : SEQ_TYPE;
         PI : TREE;
      begin
         if Is_Void_Tree (DS) then
            return;
         end if;
         Scan_C_Export_Pragmas (Ctx, DS);
         PL := LIST (DS);
         while not IS_EMPTY (PL) loop
            POP (PL, PI);
            if KIND (PI) = DN_SUBPROG_ENTRY_DECL then
               declare
                  SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, PI));
                  PUK : constant TREE := D (AS_UNIT_KIND, PI);
               begin
                  if Force_Subunit_Extern then
                     if Is_Void_Tree (PUK) and then KIND (SID) /= DN_GENERIC_ID then
                        Pre_Register_Subp (Ctx, SID, D (AS_HEADER, PI), Ctx.Cur_Subp_Key,
                          Is_Subunit => True, Force_Remangle => True);
                        declare
                           K_S : constant Unsigned_32 := Tree_Key (SID);
                           SI  : Subp_Info := Ctx.Subps.Element (K_S);
                        begin
                           SI.Is_External := True;
                           SI.Needs_SL    := False;
                           Ctx.Subps.Replace (K_S, SI);
                           Ensure_Extern_Subp (Ctx, SID, SI);
                        end;
                     end if;
                  elsif not Is_Void_Tree (PUK) and then KIND (PUK) = DN_RENAMES_UNIT then
                     Ctx.Subp_Renames.Include (Tree_Key (SID), PUK);
                  elsif not Is_Void_Tree (PUK) and then KIND (PUK) = DN_INSTANTIATION then
                     Pre_Register_Subp (Ctx, SID, D (SM_SPEC, SID), Ctx.Cur_Subp_Key);
                  elsif KIND (SID) /= DN_GENERIC_ID then
                     Pre_Register_Subp (Ctx, SID, D (AS_HEADER, PI), Ctx.Cur_Subp_Key,
                       Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
                  end if;
               end;
            elsif not Force_Subunit_Extern and then KIND (PI) = DN_TASK_DECL then
               declare
                  Src : constant TREE := D (AS_SOURCE_NAME, PI);
                  TS  : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (Src) then
                     if KIND (Src) in CLASS_TYPE_NAME then
                        TS := D (SM_TYPE_SPEC, Src);
                     elsif KIND (Src) = DN_VARIABLE_ID then
                        TS := D (SM_OBJ_TYPE, Src);
                     end if;
                     if not Is_Void_Tree (TS) then
                        Register_Task_Spec (Ctx, TS, Ctx.Cur_Subp_Key, Force_Rebind => True);
                     end if;
                  end if;
               end;
            elsif KIND (PI) = DN_PACKAGE_DECL then
               declare
                  PUK : constant TREE := D (AS_UNIT_KIND, PI);
                  PH  : constant TREE :=
                    (if Is_Void_Tree (PUK) then D (AS_HEADER, PI)
                     elsif KIND (PUK) = DN_INSTANTIATION then D (SM_SPEC, Canonical_Def (D (AS_SOURCE_NAME, PI)))
                     else CONST_VOID);
               begin
                  if not Force_Subunit_Extern and then not Is_Void_Tree (PUK) and then KIND (PUK) = DN_INSTANTIATION then
                     Pre_Reg_Nested_Items (D (SM_DECL_S, PUK), Force_Subunit_Extern => False);
                  end if;
                  if not Is_Void_Tree (PH) and then KIND (PH) = DN_PACKAGE_SPEC then
                     Pre_Reg_Nested_Items (D (AS_DECL_S1, PH), Force_Subunit_Extern => Force_Subunit_Extern);
                     Pre_Reg_Nested_Items (D (AS_DECL_S2, PH), Force_Subunit_Extern => Force_Subunit_Extern);
                  end if;
               end;
            end if;
         end loop;
      end Pre_Reg_Nested_Items;
   begin
      Has_Dyn := False;
      if Is_Void_Tree (Item_S) and then Is_Void_Tree (Only_Item) then
         return;
      end if;

      -- Pass 1: register types, exceptions, generic specs/bodies, subprogram specs
      if Is_Void_Tree (Only_Item) then
         Scan_C_Export_Pragmas (Ctx, Item_S);
         L := LIST (Item_S);
      end if;
      Done_One := False;
      while not Done_One and then (not Is_Void_Tree (Only_Item) or else not IS_EMPTY (L)) loop
         if not Is_Void_Tree (Only_Item) then
            Item := Only_Item;
            Done_One := True;
         else
            POP (L, Item);
         end if;
         case KIND (Item) is
            when DN_TYPE_DECL | DN_SUBTYPE_DECL =>
               declare
                  TID   : constant TREE := D (AS_SOURCE_NAME, Item);
                  TS    : constant TREE := D (SM_TYPE_SPEC, TID);
                  Dummy : Type_Info;
               begin
                  if not Is_Void_Tree (TS) then
                     Dummy := Get_Type_Info (Ctx, TS);
                     pragma Unreferenced (Dummy);
                  end if;
               end;

            when DN_EXCEPTION_DECL =>
               declare
                  NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, Item));
                  EID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, EID);
                     declare
                        Can      : constant TREE := Canonical_Def (EID);
                        Key      : constant Unsigned_32 := Tree_Key (Can);
                        QName    : constant String := Qualified_Ada_Name (Can);
                        In_Gen_B : constant Boolean :=
                          Length (Ctx.Gen_Inst_Tag) > 0 and then Ctx.In_Gen_Body and then not Is_Library_Level (Can);
                     begin
                        if Length (Ctx.Gen_Export_Pfx) > 0 and then Is_Global and then not Is_Library_Level (Can) then
                           -- H18: Export outer library generic body-local exception tag for external nested generics
                           declare
                              Sym : constant String := "@__ada_exc_gb__" & To_String (Ctx.Gen_Export_Pfx) & QName;
                           begin
                              Add_Data_Decl (Ctx.E, Sym,
                                "export " & Sym & " = data align 1 { """ & Escape_Pir_String (Sym_Name (Can)) & "\0"" }");
                              Ctx.Gen_Local_Exc_Tags.Include (Key, To_Unbounded_String (Sym));
                           end;
                        elsif In_Gen_B then
                           declare
                              Sym : constant String := "@__ada_exc_" & QName & "_" & Tree_Key_Str (Can) & To_String (Ctx.Gen_Inst_Tag);
                           begin
                              Add_Data_Decl (Ctx.E, Sym,
                                Sym & " = data align 1 { """ & Escape_Pir_String (Sym_Name (Can)) & "\0"" }");
                              Ctx.Gen_Local_Exc_Tags.Include (Key, To_Unbounded_String (Sym));
                           end;
                        elsif (Is_Global and then Export_All and then Is_Library_Level (Can)) or else Ctx.Has_Stubs then
                           declare
                              Sym : constant String := "@__ada_exc__" & QName;
                           begin
                              Add_Data_Decl (Ctx.E, Sym,
                                "export " & Sym & " = data align 1 { """ & Escape_Pir_String (Sym_Name (Can)) & "\0"" }");
                              Ctx.Exc_Tags.Include (Key, To_Unbounded_String (Sym));
                           end;
                        else
                           -- P3-5.10: Define local exception data directly so subunit-local exceptions don't hit Get_Exc_Tag extern fallback!
                           declare
                              Sym : constant String := "@__ada_exc_" & QName & "_" & Tree_Key_Str (Can);
                           begin
                              Add_Data_Decl (Ctx.E, Sym,
                                Sym & " = data align 1 { """ & Escape_Pir_String (Sym_Name (Can)) & "\0"" }");
                              Ctx.Exc_Tags.Include (Key, To_Unbounded_String (Sym));
                           end;
                        end if;
                     end;
                  end loop;
               end;

            when DN_GENERIC_DECL =>
               declare
                  GID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
               begin
                  Ctx.Generic_Decls.Include (Tree_Key (GID), Item);
               end;

            when DN_SUBPROG_ENTRY_DECL =>
               declare
                  SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  UK  : constant TREE := D (AS_UNIT_KIND, Item);
               begin
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_RENAMES_UNIT then
                     Ctx.Subp_Renames.Include (Tree_Key (SID), UK);
                  elsif not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     Pre_Register_Subp (Ctx, SID, D (SM_SPEC, SID), Ctx.Cur_Subp_Key);
                  else
                     Pre_Register_Subp (Ctx, SID, D (AS_HEADER, Item), Ctx.Cur_Subp_Key,
                       Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
                  end if;
               end;

            when DN_TASK_DECL =>
               declare
                  Src : constant TREE := D (AS_SOURCE_NAME, Item);
                  TS  : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (Src) then
                     if KIND (Src) in CLASS_TYPE_NAME then
                        TS := D (SM_TYPE_SPEC, Src);
                     elsif KIND (Src) = DN_VARIABLE_ID then
                        TS := D (SM_OBJ_TYPE, Src);
                     end if;
                     if not Is_Void_Tree (TS) then
                        Register_Task_Spec (Ctx, TS, Ctx.Cur_Subp_Key, Force_Rebind => True);
                     end if;
                  end if;
               end;

            when DN_SUBPROGRAM_BODY =>
               declare
                  Orig_S : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  SID    : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_S));
                  Bdy    : constant TREE := D (AS_BODY, Item);
                  Is_Ext_Stub : constant Boolean :=
                    not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB and then not Is_Gen_Subunit_Stub (Ctx, Item);
               begin
                  if KIND (SID) = DN_GENERIC_ID then
                     Register_Nested_Generic_Body (Ctx, Orig_S, SID, Item);
                  else
                     Pre_Register_Subp (Ctx, SID, D (AS_HEADER, Item), Ctx.Cur_Subp_Key,
                       Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs or else Is_Ext_Stub));
                  end if;
               end;

            when DN_PACKAGE_BODY =>
               declare
                  Orig_P : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  PID    : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_P));
               begin
                  if KIND (PID) = DN_GENERIC_ID then
                     Register_Nested_Generic_Body (Ctx, Orig_P, PID, Item);
                  end if;
               end;

            when DN_PACKAGE_DECL =>
               declare
                  PID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  UK  : constant TREE := D (AS_UNIT_KIND, Item);
               begin
                  if Is_Void_Tree (UK) then
                     declare
                        Hdr : constant TREE := D (AS_HEADER, Item);
                     begin
                        if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC then
                           Pre_Reg_Nested_Items (D (AS_DECL_S1, Hdr));
                           Pre_Reg_Nested_Items (D (AS_DECL_S2, Hdr));
                        end if;
                     end;
                  elsif KIND (UK) = DN_INSTANTIATION then
                     declare
                        ISpec  : constant TREE := D (SM_SPEC, PID);
                        Gen_Id : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UK)));
                     begin
                        if not Is_Void_Tree (ISpec) and then KIND (ISpec) = DN_PACKAGE_SPEC then
                           if Is_RTL_Generic (Gen_Id) then
                              -- P3-5.7: Emit global RTL I/O spec vars in Pass 1; local TEXT_IO.*_IO emitted in Pass 2 as stack locals!
                              if Is_Global then
                                 declare
                                    Sub_Dyn : Boolean;
                                 begin
                                    Emit_Decl_Items (Ctx, D (AS_DECL_S1, ISpec), Is_Global => True, Export_All => Export_All, Has_Dyn => Sub_Dyn);
                                    Emit_Decl_Items (Ctx, D (AS_DECL_S2, ISpec), Is_Global => True, Export_All => False, Has_Dyn => Sub_Dyn);
                                 end;
                              end if;
                           else
                              Pre_Reg_Nested_Items (D (SM_DECL_S, UK));
                              Pre_Reg_Nested_Items (D (AS_DECL_S1, ISpec));
                              Pre_Reg_Nested_Items (D (AS_DECL_S2, ISpec));
                           end if;
                        end if;
                     end;
                  end if;
               end;

            when others =>
               null;
         end case;
      end loop;

      -- Pass 2: emit variables, constants, renamings, nested package specs/bodies, subprogram bodies, generic instances
      if Is_Void_Tree (Only_Item) then
         L := LIST (Item_S);
      end if;
      Done_One := False;
      while not Done_One and then (not Is_Void_Tree (Only_Item) or else not IS_EMPTY (L)) loop
         if not Is_Void_Tree (Only_Item) then
            Item := Only_Item;
            Done_One := True;
         else
            POP (L, Item);
         end if;
         case KIND (Item) is
            when DN_TYPE_DECL | DN_SUBTYPE_DECL =>
               -- P3-3.14 / P6-W6.2: Skip incomplete type stubs (`type T;`) and private visible decls
               -- (`type T is [limited] private;`) so full types are elaborated at their full declaration!
               if KIND (Item) = DN_TYPE_DECL
                 and then (Is_Void_Tree (D (AS_TYPE_DEF, Item))
                           or else KIND (D (AS_TYPE_DEF, Item)) in DN_PRIVATE_DEF | DN_L_PRIVATE_DEF)
               then
                  null;
               else
               declare
                  TID : constant TREE := D (AS_SOURCE_NAME, Item);
               begin
                  if not Is_Void_Tree (TID) and then KIND (TID) in CLASS_TYPE_NAME then
                     declare
                        TS : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TID));
                        SI_D : constant TREE :=
                          (if KIND (Item) = DN_SUBTYPE_DECL then D (AS_SUBTYPE_INDICATION, Item)
                           elsif KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (D (AS_TYPE_DEF, Item))
                             and then KIND (D (AS_TYPE_DEF, Item)) in DN_DERIVED_DEF | DN_ACCESS_DEF
                           then D (AS_SUBTYPE_INDICATION, D (AS_TYPE_DEF, Item))
                           else CONST_VOID);
                        Mark_T : constant TREE :=
                          (if not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION
                             and then not Is_Void_Tree (D (AS_NAME, SI_D))
                             and then not Is_Void_Tree (Get_Name_Defn (D (AS_NAME, SI_D)))
                             and then KIND (Get_Name_Defn (D (AS_NAME, SI_D))) in CLASS_TYPE_NAME
                           then D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, SI_D)))
                           else CONST_VOID);
                        Has_Real_C : constant Boolean :=
                          not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION
                          and then not Is_Void_Tree (D (AS_CONSTRAINT, SI_D))
                          and then KIND (D (AS_CONSTRAINT, SI_D)) in DN_FLOAT_CONSTRAINT | DN_FIXED_CONSTRAINT;
                        Inherited_C : Boolean := False;

                        -- P6-W6.8: Propagate parent frozen constraints BEFORE Emit_Type_Elab_Checks so
                        -- `subtype S2 is S1;` / `type D is new S1;` never re-evaluate S1's dynamic constraints!
                        procedure Propagate_Saved_Constraints (Dst_T : TREE; Src_T : TREE; Did_Copy : in out Boolean) is
                        begin
                           if Is_Void_Tree (Dst_T) or else Is_Void_Tree (Src_T) or else Dst_T = Src_T then
                              return;
                           end if;
                           if not Ctx.Saved_Type_Ranges.Contains (Tree_Key (Dst_T))
                             and then Ctx.Saved_Type_Ranges.Contains (Tree_Key (Src_T))
                           then
                              Ctx.Saved_Type_Ranges.Include (Tree_Key (Dst_T), Ctx.Saved_Type_Ranges.Element (Tree_Key (Src_T)));
                              Did_Copy := True;
                           end if;
                           if not Ctx.Saved_Type_Discs.Contains (Tree_Key (Dst_T))
                             and then Ctx.Saved_Type_Discs.Contains (Tree_Key (Src_T))
                           then
                              Ctx.Saved_Type_Discs.Include (Tree_Key (Dst_T), Ctx.Saved_Type_Discs.Element (Tree_Key (Src_T)));
                              Did_Copy := True;
                           end if;
                           if KIND (Dst_T) = DN_CONSTRAINED_ARRAY and then KIND (Src_T) = DN_CONSTRAINED_ARRAY then
                              declare
                                 DTI_C : constant Type_Info := Get_Type_Info (Ctx, Dst_T);
                                 STI_C : constant Type_Info := Get_Type_Info (Ctx, Src_T);
                                 ND_C  : constant Natural := Natural'Min (DTI_C.NDims, STI_C.NDims);
                              begin
                                 for D_I in 1 .. ND_C loop
                                    if not Is_Void_Tree (DTI_C.Dims (D_I).Idx_Type)
                                      and then not Is_Void_Tree (STI_C.Dims (D_I).Idx_Type)
                                    then
                                       declare
                                          DI_T : constant TREE := Subst_Resolve_Type (Ctx, DTI_C.Dims (D_I).Idx_Type);
                                          SI_T : constant TREE := Subst_Resolve_Type (Ctx, STI_C.Dims (D_I).Idx_Type);
                                       begin
                                          if not Is_Void_Tree (DI_T) and then not Is_Void_Tree (SI_T)
                                            and then not Ctx.Saved_Type_Ranges.Contains (Tree_Key (DI_T))
                                            and then Ctx.Saved_Type_Ranges.Contains (Tree_Key (SI_T))
                                          then
                                             Ctx.Saved_Type_Ranges.Include (Tree_Key (DI_T), Ctx.Saved_Type_Ranges.Element (Tree_Key (SI_T)));
                                             Did_Copy := True;
                                          end if;
                                       end;
                                    end if;
                                 end loop;
                              end;
                           elsif KIND (Dst_T) = DN_CONSTRAINED_ACCESS and then KIND (Src_T) = DN_CONSTRAINED_ACCESS then
                              Propagate_Saved_Constraints
                                (Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Dst_T)),
                                 Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Src_T)),
                                 Did_Copy);
                           end if;
                        end Propagate_Saved_Constraints;
                     begin
                        if not Is_Void_Tree (TS) and then not Is_Void_Tree (Mark_T) then
                           declare
                              MT_R : constant TREE := Subst_Resolve_Type (Ctx, Mark_T);
                              C_Nd : constant TREE :=
                                (if not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION
                                 then D (AS_CONSTRAINT, SI_D) else CONST_VOID);
                              Has_New_Rng : constant Boolean :=
                                not Is_Void_Tree (C_Nd)
                                and then (KIND (C_Nd) not in DN_FLOAT_CONSTRAINT | DN_FIXED_CONSTRAINT
                                          or else not Is_Void_Tree (D (AS_RANGE, C_Nd)));
                           begin
                              if not Has_New_Rng and then not Is_Void_Tree (MT_R) then
                                 Propagate_Saved_Constraints (TS, MT_R, Inherited_C);
                              end if;
                           end;
                        end if;
                        if not Inherited_C then
                           Emit_Type_Elab_Checks (Ctx, TS, Mark_Type => Mark_T, Has_Real_Constraint => Has_Real_C);
                        else
                           Export_Inherited_Type_Constraints (Ctx, TID, TS);
                           if Has_Real_C then
                              -- Inherited frozen range from parent (e.g. `subtype Dyn2 is Dyn1 digits 3;`),
                              -- still validate digits/delta compatibility against Mark_T!
                              Emit_Type_Elab_Checks (Ctx, TS, Save_Allowed => False, Mark_Type => Mark_T, Has_Real_Constraint => True);
                           end if;
                        end if;
                        -- LRM 3.6(9): Validate array component subtype indication against its subtype mark!
                        if KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (D (AS_TYPE_DEF, Item))
                          and then KIND (D (AS_TYPE_DEF, Item)) in DN_CONSTRAINED_ARRAY_DEF | DN_UNCONSTRAINED_ARRAY_DEF
                        then
                           declare
                              Comp_SI : constant TREE := D (AS_SUBTYPE_INDICATION, D (AS_TYPE_DEF, Item));
                              BT_Arr  : constant TREE := Subst_Base_Type (Ctx, TS);
                           begin
                              if not Is_Void_Tree (Comp_SI) and then KIND (Comp_SI) = DN_SUBTYPE_INDICATION
                                and then not Is_Void_Tree (D (AS_CONSTRAINT, Comp_SI))
                                and then not Is_Void_Tree (BT_Arr) and then KIND (BT_Arr) = DN_ARRAY
                              then
                                 declare
                                    CMark_Def : constant TREE :=
                                      (if not Is_Void_Tree (D (AS_NAME, Comp_SI))
                                       then Get_Name_Defn (D (AS_NAME, Comp_SI)) else CONST_VOID);
                                    CMark_T   : constant TREE :=
                                      (if not Is_Void_Tree (CMark_Def) and then KIND (CMark_Def) in CLASS_TYPE_NAME
                                       then D (SM_TYPE_SPEC, CMark_Def) else CONST_VOID);
                                    CReal_C   : constant Boolean :=
                                      KIND (D (AS_CONSTRAINT, Comp_SI)) in DN_FLOAT_CONSTRAINT | DN_FIXED_CONSTRAINT;
                                 begin
                                    Emit_Type_Elab_Checks (Ctx, D (SM_COMP_TYPE, BT_Arr),
                                      Mark_Type => CMark_T, Has_Real_Constraint => CReal_C);
                                 end;
                              end if;
                           end;
                        end if;
                        -- LRM 3.6.1 (c35003a/b, c36104a/b, c36105b): check explicit discrete subtype ranges on constrained array / derived / subtype defs
                        if Ctx.Enable_Checks then
                           declare
                              IC_Host : TREE := CONST_VOID;
                           begin
                              if KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (D (AS_TYPE_DEF, Item))
                                and then KIND (D (AS_TYPE_DEF, Item)) = DN_CONSTRAINED_ARRAY_DEF
                              then
                                 IC_Host := D (AS_TYPE_DEF, Item);
                              elsif not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION then
                                 IC_Host := SI_D;
                              end if;
                              if not Is_Void_Tree (IC_Host) then
                                 Emit_Index_Constraint_Elab_Checks
                                   (Ctx, IC_Host, TS, Eval_Plain_Range => (KIND (IC_Host) = DN_CONSTRAINED_ARRAY_DEF));
                              end if;
                           end;
                        end if;
                        -- Record declaring master for access-to-task-containing types (LRM 9.4)
                        if KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (TS)
                          and then KIND (TS) in DN_ACCESS | DN_CONSTRAINED_ACCESS
                          and then Length (Ctx.Cur_Master_Reg) > 0
                          and then (Type_Contains_Task (Ctx, D (SM_DESIG_TYPE, TS))
                                    or else (Ctx.Has_Stubs
                                             and then not Is_Void_Tree (D (SM_DESIG_TYPE, TS))
                                             and then KIND (D (SM_DESIG_TYPE, TS)) = DN_INCOMPLETE))
                        then
                           declare
                              BS : constant TREE := Base_Type_Spec (TS);
                           begin
                              -- Do not overwrite root access type's master when declaring a derived access type
                              if KIND (BS) = DN_ACCESS and then Is_Void_Tree (D (SM_DERIVED, BS)) then
                                 declare
                                    Src_A   : constant TREE := D (XD_SOURCE_NAME, BS);
                                    Exp_Mst : constant Boolean := Ctx.Has_Stubs and then not Is_Void_Tree (Src_A) and then Length (Ctx.Gen_Inst_Tag) = 0;
                                    Link_M  : constant String := (if Exp_Mst then "export " else "");
                                    MSym    : constant String :=
                                      (if Exp_Mst then "@ada_accmst__" & Qualified_Ada_Name (Src_A)
                                       else "@ada_accmst_" & Tree_Key_Str (BS) & To_String (Ctx.Gen_Inst_Tag));
                                    AM_Key  : constant Unsigned_32 :=
                                      Inst_Tagged_Key (Tree_Key (BS), To_String (Ctx.Gen_Inst_Tag));
                                 begin
                                    if not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                                       -- Task/subprogram-local access type: stack-local alloca so concurrent task instances
                                       -- don't clobber each other (c9a005a/7a), plus global mirror for nested subprograms,
                                       -- separate subunits, and generic instantiations (c94011a).
                                       declare
                                          MA     : constant String := Next_Reg (Ctx.E, "amstl");
                                          MG     : constant String := Next_Reg (Ctx.E, "amstg");
                                          Cap_Sl : Natural := 0;
                                       begin
                                          Emit_Entry_Alloca (Ctx.E, MA & " = alloca ptr, align 8");
                                          Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MA & ", align 8");
                                          if Ctx.Vars.Contains (AM_Key)
                                            and then Ctx.Vars.Element (AM_Key).Owner_Subp = Ctx.Cur_Subp_Key
                                          then
                                             Cap_Sl := Ctx.Vars.Element (AM_Key).Captured_Slot;
                                          elsif Ctx.Vars.Contains (Tree_Key (BS))
                                            and then Ctx.Vars.Element (Tree_Key (BS)).Owner_Subp = Ctx.Cur_Subp_Key
                                          then
                                             Cap_Sl := Ctx.Vars.Element (Tree_Key (BS)).Captured_Slot;
                                          end if;
                                          Maybe_Spill_To_Frame (Ctx, Cap_Sl, MA);
                                          Add_Global_Decl (Ctx.E, MSym, Link_M & MSym & " = global ptr = zeroinit, align 8");
                                          Emit_Inst (Ctx.E, MG & " = addr " & MSym);
                                          if Exp_Mst then
                                             declare
                                                OldM : constant String := Next_Reg (Ctx.E, "amold");
                                                SavM : constant String := Next_Reg (Ctx.E, "amsav");
                                             begin
                                                Emit_Entry_Alloca (Ctx.E, SavM & " = alloca ptr, align 8");
                                                Emit_Inst (Ctx.E, OldM & " = load.ptr " & MG & ", align 8");
                                                Emit_Inst (Ctx.E, "store.ptr " & OldM & ", " & SavM & ", align 8");
                                                Ctx.Stub_Restores.Append
                                                  ((Ptr_Reg  => To_Unbounded_String (MSym),
                                                    Loc_Reg  => To_Unbounded_String (SavM),
                                                    Pir_Type => To_Unbounded_String ("ptr"),
                                                    Align    => 8,
                                                    others   => <>));
                                             end;
                                          end if;
                                          Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MG & ", align 8");
                                          Ctx.Access_Masters.Include (AM_Key,
                                            (Local_Ptr  => To_Unbounded_String (MA),
                                             Global_Sym => To_Unbounded_String (MSym),
                                             Owner_Subp => Ctx.Cur_Subp_Key,
                                             Cap_Slot   => Cap_Sl));
                                       end;
                                    else
                                       declare
                                          MA : constant String := Next_Reg (Ctx.E, "amst");
                                       begin
                                          Add_Global_Decl (Ctx.E, MSym, Link_M & MSym & " = global ptr = zeroinit, align 8");
                                          Emit_Inst (Ctx.E, MA & " = addr " & MSym);
                                          Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MA & ", align 8");
                                          Ctx.Access_Masters.Include (AM_Key,
                                            (Local_Ptr  => Null_Unbounded_String,
                                             Global_Sym => To_Unbounded_String (MSym),
                                             Owner_Subp => 0,
                                             Cap_Slot   => 0));
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
               end if;

            when DN_VARIABLE_DECL | DN_CONSTANT_DECL =>
               Emit_Object_Decl (Ctx, Item, Is_Global, Export_All, Has_Dyn);

            when DN_RENAMES_OBJ_DECL =>
               declare
                  Src_N  : constant TREE := D (AS_SOURCE_NAME, Item);
                  RID    : constant TREE := Canonical_Def (Src_N);
                  RK     : constant Unsigned_32 := Tree_Key (RID);
                  Init_N : constant TREE := (if not Is_Void_Tree (Src_N) then D (SM_INIT_EXP, Src_N) else CONST_VOID);
                  Expr_N : constant TREE := (if not Is_Void_Tree (Init_N) then Init_N else D (AS_NAME, Item));
                  Is_BF_Ren  : Boolean := False;
                  BF_FE_R    : Field_Entry;
                  BF_Rec_P   : Unbounded_String;
                  BF_Comp_T  : TREE := CONST_VOID;
                  BF_Base_D  : TREE := CONST_VOID;
                  pragma Warnings (Off, BF_Base_D);
                  LV     : Expr_Val;
                  V      : Var_Info;
               begin
                  if Ctx.Vars.Contains (RK) and then Ctx.Vars.Element (RK).Owner_Subp = Ctx.Cur_Subp_Key then
                     V.Captured_Slot     := Ctx.Vars.Element (RK).Captured_Slot;
                     V.Con_Captured_Slot := Ctx.Vars.Element (RK).Con_Captured_Slot;
                  end if;
                  -- P3-3.16 / P6-W6.9: Preserve pragma Shared & per-object frozen range across simple or selected object renamings
                  if Is_Non_Component_Object_Name (Ctx, Expr_N) then
                     declare
                        ED : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Expr_N)));
                     begin
                        if not Is_Void_Tree (ED) then
                           if (Ctx.Vars.Contains (Tree_Key (ED)) and then Ctx.Vars.Element (Tree_Key (ED)).Is_Shared)
                             or else (KIND (ED) = DN_VARIABLE_ID and then DB (SM_IS_SHARED, ED))
                           then
                              V.Is_Shared := True;
                           end if;
                           if Ctx.Saved_Var_Ranges.Contains (Tree_Key (ED)) then
                              Ctx.Saved_Var_Ranges.Include (RK, Ctx.Saved_Var_Ranges.Element (Tree_Key (ED)));
                           end if;
                        end if;
                     end;
                  end if;
                  Try_Resolve_Bitfield_Target (Ctx, Expr_N, Is_BF_Ren, BF_Rec_P, BF_FE_R, BF_Comp_T, BF_Base_D);
                  if Is_BF_Ren then
                     declare
                        BTI : constant Type_Info := Get_Type_Info (Ctx, BF_Comp_T);
                     begin
                        LV.Kind     := EK_Addr;
                        LV.Reg      := BF_Rec_P;
                        LV.Ada_Type := BF_Comp_T;
                        LV.Pir_Type := BTI.Pir_Type;
                        LV.Align    := BTI.Align;
                        V.Is_Bitfield := True;
                        V.BF_FE       := BF_FE_R;
                     end;
                  else
                     LV := Emit_LValue (Ctx, Expr_N);
                     if LV.Is_Bit_Packed then
                        if LV.Kind = EK_Addr and then Get_Type_Info (Ctx, LV.Ada_Type).Kind = TK_Scalar then
                           V.Is_Bit_Elem := True;
                        end if;
                        V.Bit_Idx_Reg := LV.Bit_Idx_Reg;
                     end if;
                  end if;
                  V.Ada_Type   := LV.Ada_Type;
                  V.Pir_Type   := LV.Pir_Type;
                  V.Align      := LV.Align;
                  V.Owner_Subp := (if Is_Global then 0 else Ctx.Cur_Subp_Key);
                  if Is_Global then
                     declare
                        Is_Exp    : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, RID);
                        Link      : constant String := (if Is_Exp then "export " else "");
                        QName     : constant String := Qualified_Ada_Name (RID);
                        Sfx       : constant String := Tree_Key_Str (RID) & To_String (Ctx.Gen_Inst_Tag);
                        Stor_K    : constant String :=
                          (if not Is_Library_Level (RID)
                             and then (Ctx.Cur_Subp_Key /= 0 or else Ctx.In_Subunit or else Is_Task_Body_Local (RID))
                           then "tls " else "global ");
                        Need_Save : constant Boolean :=
                          Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (RID);

                        procedure Save_Ren_Global (Sym, Addr_R, PType : String; Al, BSize : Natural) is
                           Sav_R : constant String := Next_Reg (Ctx.E, "rnsv");
                           Flg_R : constant String := Next_Reg (Ctx.E, "rnfl");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Sav_R & " = alloca " & PType & ", align " & Img (Natural'Max (1, Al)));
                           Emit_Entry_Alloca (Ctx.E, Flg_R & " = alloca i8, align 1");
                           Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_R & ", align 1");
                           if BSize > 0 then
                              Emit_Inst (Ctx.E, "memcpy " & Sav_R & ", " & Addr_R & ", " & Img (BSize) & ", align " & Img (Natural'Max (1, Al)));
                           else
                              declare
                                 Old_V : constant String := Next_Reg (Ctx.E, "rnov");
                              begin
                                 Emit_Inst (Ctx.E, Old_V & " = load." & PType & " " & Addr_R & ", align " & Img (Natural'Max (1, Al)));
                                 Emit_Inst (Ctx.E, "store." & PType & " " & Old_V & ", " & Sav_R & ", align " & Img (Natural'Max (1, Al)));
                              end;
                           end if;
                           Emit_Inst (Ctx.E, "store.i8 1, " & Flg_R & ", align 1");
                           Ctx.Stub_Restores.Append
                             ((Ptr_Reg   => To_Unbounded_String (Sym),
                               Loc_Reg   => To_Unbounded_String (Sav_R),
                               Pir_Type  => To_Unbounded_String (PType),
                               Align     => Natural'Max (1, Al),
                               Ada_Type  => CONST_VOID,
                               Byte_Size => BSize,
                               Flag_Reg  => To_Unbounded_String (Flg_R)));
                        end Save_Ren_Global;
                     begin
                        if LV.Kind = EK_Slice then
                           declare
                              GSym : constant String := (if Is_Exp then "@ada_rnd__" & QName else "@ada_rnd_" & Sfx);
                              GA   : constant String := Next_Reg (Ctx.E, "rndg");
                           begin
                              Add_Global_Decl (Ctx.E, GSym, Link & GSym & " = " & Stor_K & "@__ada_arr_desc = zeroinit, align 8");
                              Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                              if Need_Save then
                                 Save_Ren_Global (GSym, GA, "@__ada_arr_desc", 8, Arr_Desc_Size);
                              end if;
                              Emit_Store_Arr_Desc (Ctx, GA, To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, LV.NDims);
                              V.Kind        := VK_Dyn_Array;
                              V.Pir_Name    := LV.Reg;
                              V.NDims       := LV.NDims;
                              V.First_Regs  := LV.First_Regs;
                              V.Last_Regs   := LV.Last_Regs;
                              V.Has_Desc    := True;
                              V.Desc_Global := To_Unbounded_String (GSym);
                              if Need_Save then
                                 V.Owner_Subp := Ctx.Cur_Subp_Key;
                                 Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, GA);
                              end if;
                           end;
                        elsif LV.Kind = EK_Scalar then
                           declare
                              GSym : constant String := "@ada_rns_" & Sfx;
                              GA   : constant String := Next_Reg (Ctx.E, "rnsg");
                              Al_S : constant Natural := Natural'Max (1, LV.Align);
                           begin
                              Add_Global_Decl (Ctx.E, GSym,
                                GSym & " = " & Stor_K & To_String (LV.Pir_Type) & " = zeroinit, align " & Img (Al_S));
                              Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                              if Need_Save then
                                 Save_Ren_Global (GSym, GA, To_String (LV.Pir_Type), Al_S, 0);
                              end if;
                              Emit_Inst (Ctx.E, "store." & To_String (LV.Pir_Type) & " " & To_String (LV.Reg) & ", " & GA & ", align " & Img (Al_S));
                              if Is_Exp then
                                 declare
                                    PSym : constant String := "@ada_rnp__" & QName;
                                    PA   : constant String := Next_Reg (Ctx.E, "rnpa");
                                 begin
                                    Add_Global_Decl (Ctx.E, PSym, "export " & PSym & " = " & Stor_K & "ptr = zeroinit, align 8");
                                    Emit_Inst (Ctx.E, PA & " = addr " & PSym);
                                    if Need_Save then
                                       Save_Ren_Global (PSym, PA, "ptr", 8, 0);
                                    end if;
                                    Emit_Inst (Ctx.E, "store.ptr " & GA & ", " & PA & ", align 8");
                                 end;
                              end if;
                              V.Kind     := VK_Global;
                              V.Pir_Name := To_Unbounded_String (GSym);
                              if Need_Save then
                                 V.Owner_Subp := Ctx.Cur_Subp_Key;
                                 Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, GA);
                              end if;
                           end;
                        else
                           declare
                              GSym : constant String := (if Is_Exp then "@ada_rnp__" & QName else "@ada_rnp_" & Sfx);
                              GA   : constant String := Next_Reg (Ctx.E, "rnpg");
                           begin
                              Add_Global_Decl (Ctx.E, GSym, Link & GSym & " = " & Stor_K & "ptr = zeroinit, align 8");
                              Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                              if Need_Save then
                                 Save_Ren_Global (GSym, GA, "ptr", 8, 0);
                              end if;
                              Emit_Inst (Ctx.E, "store.ptr " & To_String (LV.Reg) & ", " & GA & ", align 8");
                              V.Kind     := VK_Global_Ptr;
                              V.Pir_Name := To_Unbounded_String (GSym);
                              if Need_Save then
                                 V.Owner_Subp := Ctx.Cur_Subp_Key;
                                 Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, To_String (LV.Reg));
                              end if;
                           end;
                        end if;
                        -- P3-3.3: Track constrainedness for global record renamings!
                        if Get_Type_Info (Ctx, V.Ada_Type).Kind = TK_Record then
                           declare
                              Con_R : constant String := Emit_Actual_Constrained (Ctx, Expr_N);
                              CSym  : constant String := (if Is_Exp then "@ada_rnc__" & QName else "@ada_rnc_" & Sfx);
                              CA    : constant String := Next_Reg (Ctx.E, "rncg");
                           begin
                              Add_Global_Decl (Ctx.E, CSym, Link & CSym & " = " & Stor_K & "i8 = 1, align 1");
                              Emit_Inst (Ctx.E, CA & " = addr " & CSym);
                              if Need_Save then
                                 Save_Ren_Global (CSym, CA, "i8", 1, 0);
                              end if;
                              Emit_Inst (Ctx.E, "store.i8 " & Con_R & ", " & CA & ", align 1");
                              V.Con_Global := To_Unbounded_String (CSym);
                           end;
                        end if;
                     end;
                  elsif LV.Kind = EK_Slice then
                     V.Kind       := VK_Dyn_Array;
                     V.Pir_Name   := LV.Reg;
                     V.NDims      := LV.NDims;
                     V.First_Regs := LV.First_Regs;
                     V.Last_Regs  := LV.Last_Regs;
                     if V.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                        declare
                           Desc_R : constant String := Next_Reg (Ctx.E, "rnd");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Desc_R & " = alloca @__ada_arr_desc, align 8");
                           Emit_Store_Arr_Desc (Ctx, Desc_R, To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, LV.NDims);
                           Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, Desc_R);
                           V.Has_Desc := True;
                        end;
                     end if;
                  elsif LV.Kind = EK_Scalar then
                     if V.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                        declare
                           Sp : constant String := Next_Reg (Ctx.E, "rns");
                           TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                        begin
                           Emit_Entry_Alloca (Ctx.E, Sp & " = alloca " & To_String (LV.Pir_Type) & ", align " & Img (Natural'Max (1, TI.Align)));
                           Emit_Inst (Ctx.E, "store." & To_String (LV.Pir_Type) & " " & To_String (LV.Reg) & ", " & Sp & ", align " & Img (Natural'Max (1, TI.Align)));
                           Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, Sp);
                           V.Kind     := VK_Local_Alloca;
                           V.Pir_Name := To_Unbounded_String (Sp);
                        end;
                     else
                        V.Kind     := VK_Param_Val;
                        V.Pir_Name := LV.Reg;
                     end if;
                  else
                     V.Kind     := VK_Param_Ptr;
                     V.Pir_Name := LV.Reg;
                     Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, To_String (LV.Reg));
                     -- P3-3.3: Populate V.Constrained_Reg (and spill into frame if captured!) for local record renamings
                     if Get_Type_Info (Ctx, V.Ada_Type).Kind = TK_Record then
                        declare
                           Con_R : constant String := Emit_Actual_Constrained (Ctx, Expr_N);
                        begin
                           V.Constrained_Reg := To_Unbounded_String (Con_R);
                           if V.Con_Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                              declare
                                 CSp : constant String := Next_Reg (Ctx.E, "rncs");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, CSp & " = alloca i8, align 1");
                                 Emit_Inst (Ctx.E, "store.i8 " & Con_R & ", " & CSp & ", align 1");
                                 Maybe_Spill_To_Frame (Ctx, V.Con_Captured_Slot, CSp);
                              end;
                           end if;
                        end;
                     end if;
                  end if;
                  Ctx.Vars.Include (RK, V);
                  -- H5: Snapshot discriminant-dependent constrained access bounds for renamed & generic in-out components
                  declare
                     Ren_AT : constant TREE := Subst_Resolve_Type (Ctx, LV.Ada_Type);
                     Tag_R  : constant String := To_String (Ctx.Gen_Inst_Tag);
                  begin
                     if not Is_Void_Tree (Ren_AT) and then KIND (Ren_AT) = DN_CONSTRAINED_ACCESS then
                        declare
                           DT_R : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Ren_AT));
                        begin
                           if Length (LV.Rec_Ptr) > 0 and then not Is_Void_Tree (LV.Rec_Type)
                             and then not Is_Void_Tree (DT_R) and then Expr_Has_Unbound_Discr (Ctx, DT_R)
                           then
                              declare
                                 DScp     : Temp_Var_Scope;
                                 Old_ST_R : Saved_Range_Maps.Map := Ctx.Saved_Type_Ranges;
                                 Old_ST_D : Saved_Disc_Maps.Map := Ctx.Saved_Type_Discs;
                              begin
                                 Bind_Record_Discs_For_Component (Ctx, To_String (LV.Rec_Ptr), LV.Rec_Type, DScp);
                                 Ctx.Saved_Type_Ranges.Exclude (Inst_Tagged_Key (Tree_Key (DT_R), Tag_R));
                                 Ctx.Saved_Type_Discs.Exclude (Inst_Tagged_Key (Tree_Key (DT_R), Tag_R));
                                 if KIND (DT_R) = DN_CONSTRAINED_ARRAY then
                                    declare
                                       DTI_R : constant Type_Info := Get_Type_Info (Ctx, DT_R);
                                    begin
                                       for D_I in 1 .. Natural'Min (DTI_R.NDims, Max_Array_Dims) loop
                                          if not Is_Void_Tree (DTI_R.Dims (D_I).Idx_Type) then
                                             Ctx.Saved_Type_Ranges.Exclude
                                               (Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, DTI_R.Dims (D_I).Idx_Type)), Tag_R));
                                          end if;
                                       end loop;
                                    end;
                                 end if;
                                 Emit_Type_Elab_Checks (Ctx, Ren_AT);
                                 Save_Obj_Per_Var_Constraints (Ctx, RID, Ren_AT, Is_Global, Export_All);
                                 Ctx.Saved_Type_Ranges := Old_ST_R;
                                 Ctx.Saved_Type_Discs  := Old_ST_D;
                                 Restore_Temp_Vars (Ctx, DScp);
                              end;
                           elsif not Is_Void_Tree (Expr_N) and then KIND (Expr_N) = DN_USED_OBJECT_ID then
                              -- Propagate per-variable saved access constraints through chained renamings / generic in-out!
                              declare
                                 Src_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Expr_N)));
                                 SK_Raw  : constant Unsigned_32 := (if not Is_Void_Tree (Src_Def) then Tree_Key (Src_Def) else 0);
                                 SK_T    : constant Unsigned_32 := Inst_Tagged_Key (SK_Raw, Tag_R);
                                 RK_T    : constant Unsigned_32 := Inst_Tagged_Key (RK, Tag_R);
                              begin
                                 if SK_Raw /= 0 then
                                    if Ctx.Saved_Var_Discs.Contains (SK_T) then
                                       Ctx.Saved_Var_Discs.Include (RK_T, Ctx.Saved_Var_Discs.Element (SK_T));
                                    elsif Ctx.Saved_Var_Discs.Contains (SK_Raw) then
                                       Ctx.Saved_Var_Discs.Include (RK_T, Ctx.Saved_Var_Discs.Element (SK_Raw));
                                    end if;
                                    if Ctx.Saved_Var_Ranges.Contains (SK_T) then
                                       Ctx.Saved_Var_Ranges.Include (RK_T, Ctx.Saved_Var_Ranges.Element (SK_T));
                                    elsif Ctx.Saved_Var_Ranges.Contains (SK_Raw) then
                                       Ctx.Saved_Var_Ranges.Include (RK_T, Ctx.Saved_Var_Ranges.Element (SK_Raw));
                                    end if;
                                    for D_I in 1 .. Max_Array_Dims loop
                                       declare
                                          V1 : constant Unsigned_32 := Inst_Tagged_Key (SK_Raw, Tag_R & "_vd" & Img (D_I));
                                          V2 : constant Unsigned_32 := Inst_Tagged_Key (SK_Raw, "_vd" & Img (D_I));
                                       begin
                                          if Ctx.Saved_Var_Acc_Ranges.Contains (V1) then
                                             Ctx.Saved_Var_Acc_Ranges.Include
                                               (Inst_Tagged_Key (RK, Tag_R & "_vd" & Img (D_I)),
                                                Ctx.Saved_Var_Acc_Ranges.Element (V1));
                                          elsif Ctx.Saved_Var_Acc_Ranges.Contains (V2) then
                                             Ctx.Saved_Var_Acc_Ranges.Include
                                               (Inst_Tagged_Key (RK, Tag_R & "_vd" & Img (D_I)),
                                                Ctx.Saved_Var_Acc_Ranges.Element (V2));
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end;

            when DN_ADDRESS =>
               -- Deferred object address clause elaboration (`for X use at Y'Address;` where Y is declared after X)
               declare
                  Nm_N  : constant TREE := D (AS_NAME, Item);
                  Exp_N : constant TREE := D (AS_EXP, Item);
                  Def_N : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Nm_N)));
               begin
                  if not Is_Void_Tree (Def_N) and then not Is_Void_Tree (Exp_N)
                    and then KIND (Def_N) in DN_VARIABLE_ID | DN_CONSTANT_ID
                    and then Ctx.Vars.Contains (Tree_Key (Def_N))
                  then
                     declare
                        V : Var_Info := Ctx.Vars.Element (Tree_Key (Def_N));
                     begin
                        if (V.Kind = VK_Local_Ptr or else V.Kind = VK_Global_Ptr) and then V.Has_Desc then
                           declare
                              AV   : constant Expr_Val := Emit_Expr (Ctx, Exp_N);
                              A64  : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i64");
                              PtrR : constant String := Next_Reg (Ctx.E, "daptr");
                              Init_E : constant TREE := D (SM_INIT_EXP, Def_N);
                              TI_D   : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
                           begin
                              Emit_Inst (Ctx.E, PtrR & " = inttoptr.ptr " & A64);
                              if V.Kind = VK_Global_Ptr then
                                 declare
                                    GA : constant String := Next_Reg (Ctx.E, "dgpa");
                                 begin
                                    Emit_Inst (Ctx.E, GA & " = addr " & To_String (V.Pir_Name));
                                    Emit_Inst (Ctx.E, "store.ptr " & PtrR & ", " & GA & ", align 8");
                                 end;
                              else
                                 Emit_Inst (Ctx.E, "store.ptr " & PtrR & ", " & To_String (V.Pir_Name) & ", align 8");
                              end if;
                              V.Has_Desc := False;
                              Ctx.Vars.Replace (Tree_Key (Def_N), V);
                              -- Also run deferred Init_Exp now that the address clause pointer is bound (LRM 13.5, P3-6.10, P4-5)
                              -- Never clobber an overlaid non-task object when there is no explicit initializer!
                              Emit_Init_Object_At_Ptr
                                (Ctx, PtrR, V.Ada_Type, TI_D, Init_E,
                                 Is_Const => (KIND (Def_N) = DN_CONSTANT_ID), Default_Task_Only => True);
                           end;
                        end if;
                     end;
                  end if;
               end;

            when DN_LENGTH_ENUM_REP =>
               -- LRM 13.2(8) (cd1c06a): evaluate 'STORAGE_SIZE expression ONCE when the length clause is elaborated!
               declare
                  Attr_N : constant TREE := D (AS_NAME, Item);
                  Exp_N  : constant TREE := D (AS_EXP, Item);
               begin
                  if not Is_Void_Tree (Attr_N) and then KIND (Attr_N) = DN_ATTRIBUTE
                    and then not Is_Void_Tree (Exp_N)
                  then
                     declare
                        AD : constant TREE := D (AS_USED_NAME_ID, Attr_N);
                        AN : constant String := (if not Is_Void_Tree (AD) then Sym_Name (AD) else "");
                     begin
                        if AN = "STORAGE_SIZE" then
                           -- P3-6.6: Evaluate 'STORAGE_SIZE once; export for library types and capture in frame for local types!
                           declare
                              Pfx_P : constant TREE := D (AS_NAME, Attr_N);
                              PDef  : constant TREE := (if not Is_Void_Tree (Pfx_P) then Get_Name_Defn (Pfx_P) else CONST_VOID);
                              PTS   : constant TREE :=
                                (if not Is_Void_Tree (PDef) and then KIND (PDef) in CLASS_TYPE_NAME
                                 then Resolve_Type_Spec (Base_Type_Spec (Subst_Tree (Ctx, D (SM_TYPE_SPEC, PDef))))
                                 else CONST_VOID);
                              Cur_N : constant TREE := (if not Is_Void_Tree (PTS) then D (XD_SOURCE_NAME, PTS) else CONST_VOID);
                              Is_Lib_T : constant Boolean := not Is_Void_Tree (Cur_N) and then Is_Library_Level (Cur_N);
                           begin
                           if not Ctx.Saved_Expr_Vals.Contains (Tree_Key (Exp_N)) then
                              declare
                                 SV : constant Expr_Val := Emit_Expr (Ctx, Exp_N);
                                 SE : Saved_Expr_Info;
                              begin
                                 if SV.Kind = EK_Scalar then
                                    declare
                                       V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), SV.Ada_Type);
                                    begin
                                       -- 13_1_5-08: Negative runtime 'Storage_Size raises Storage_Error on elaboration
                                       if Ctx.Enable_Checks then
                                          declare
                                             Neg : constant String := Next_Reg (Ctx.E, "sszn");
                                          begin
                                             Emit_Inst (Ctx.E, Neg & " = cmp_lt_s.i64 " & V64 & ", 0");
                                             Emit_Check_Fail_If (Ctx, Neg, Storage_Error_Tag (Ctx));
                                          end;
                                       end if;
                                       if Is_Lib_T then
                                          declare
                                             SSym : constant String := "@ada_ssz__" & Qualified_Ada_Name (Cur_N);
                                             Link_S : constant String := (if Export_All then "export " else "");
                                             SA   : constant String := Next_Reg (Ctx.E, "ssza");
                                          begin
                                             Add_Global_Decl (Ctx.E, SSym, Link_S & SSym & " = global i64 = 0, align 8");
                                             Emit_Inst (Ctx.E, SA & " = addr " & SSym);
                                             Emit_Inst (Ctx.E, "store.i64 " & V64 & ", " & SA & ", align 8");
                                             SE.Ptr_Reg    := To_Unbounded_String (SSym);
                                             SE.Is_Global  := True;
                                             SE.Pir_Type   := To_Unbounded_String ("i64");
                                             SE.Ada_Type   := SV.Ada_Type;
                                             SE.Align      := 8;
                                             SE.Owner_Subp := 0;
                                          end;
                                       else
                                          Save_Scalar_Slot (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), SV.Align, SE.Ptr_Reg, SE.Is_Global);
                                          SE.Pir_Type   := SV.Pir_Type;
                                          SE.Ada_Type   := SV.Ada_Type;
                                          SE.Align      := SV.Align;
                                          SE.Owner_Subp := Ctx.Cur_Subp_Key;
                                          -- Capture local 'STORAGE_SIZE slot into parent static-link frame for nested subprograms/tasks
                                          if not SE.Is_Global and then Ctx.Cur_Subp_Key /= 0 and then Length (Ctx.Cur_Frame_Reg) > 0
                                            and then Ctx.Vars.Contains (Tree_Key (Exp_N))
                                            and then Ctx.Vars.Element (Tree_Key (Exp_N)).Owner_Subp = Ctx.Cur_Subp_Key
                                            and then Ctx.Vars.Element (Tree_Key (Exp_N)).Captured_Slot > 0
                                          then
                                             declare
                                                CS : constant Natural := Ctx.Vars.Element (Tree_Key (Exp_N)).Captured_Slot;
                                             begin
                                                Maybe_Spill_To_Frame (Ctx, CS, To_String (SE.Ptr_Reg));
                                                SE.Cap_Slot := CS;
                                             end;
                                          end if;
                                       end if;
                                       Ctx.Saved_Expr_Vals.Include (Tree_Key (Exp_N), SE);
                                    end;
                                 end if;
                              end;
                           end if;
                           -- P3-3.15 & 13_1_5-05: Per-activation stack pool counter for local access types, global for library types!
                           if not Is_Void_Tree (PTS) and then KIND (PTS) = DN_ACCESS then
                              declare
                                 PSym   : constant String :=
                                   (if Is_Lib_T then "@ada_pool_used__" & Qualified_Ada_Name (Cur_N)
                                    else "@ada_pool_used_" & Tree_Key_Str (PTS) & To_String (Ctx.Gen_Inst_Tag));
                                 Link_P : constant String := (if Is_Lib_T and then Export_All then "export " else "");
                                 PA     : constant String := Next_Reg (Ctx.E, "pui");
                              begin
                                 if not Is_Lib_T and then not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                                    declare
                                       PLoc   : constant String := Next_Reg (Ctx.E, "puloc");
                                       MK_P   : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (PTS), To_String (Ctx.Gen_Inst_Tag) & "_pool");
                                       Cap_P  : Natural := 0;
                                       PE_Loc : Saved_Expr_Info;
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, PLoc & " = alloca i64, align 8");
                                       Emit_Inst (Ctx.E, "store.i64 0, " & PLoc & ", align 8");
                                       if Ctx.Vars.Contains (MK_P) and then Ctx.Vars.Element (MK_P).Owner_Subp = Ctx.Cur_Subp_Key then
                                          Cap_P := Ctx.Vars.Element (MK_P).Captured_Slot;
                                       end if;
                                       Maybe_Spill_To_Frame (Ctx, Cap_P, PLoc);
                                       PE_Loc.Ptr_Reg    := To_Unbounded_String (PLoc);
                                       PE_Loc.Is_Global  := False;
                                       PE_Loc.Owner_Subp := Ctx.Cur_Subp_Key;
                                       PE_Loc.Cap_Slot   := Cap_P;
                                       Ctx.Pool_Used_Locals.Include (Tree_Key (PTS), PE_Loc);
                                    end;
                                 else
                                    Ctx.Pool_Used_Locals.Exclude (Tree_Key (PTS));
                                 end if;
                                 Add_Global_Decl (Ctx.E, PSym, Link_P & PSym & " = global i64 = 0, align 8");
                                 Ctx.Pool_Used_Syms.Include (Tree_Key (PTS), To_Unbounded_String (PSym));
                                 Emit_Inst (Ctx.E, PA & " = addr " & PSym);
                                 Emit_Inst (Ctx.E, "store.i64 0, " & PA & ", align 8");
                              end;
                           end if;
                           end;
                        end if;
                     end;
                  end if;
               end;

            when DN_GENERIC_DECL =>
               if Ctx.Enable_Checks then
                  declare
                     GID      : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                     GK       : constant Unsigned_32 := Tree_Key (GID);
                     Is_Exp_G : constant Boolean :=
                       Is_Global and then Export_All and then Is_Library_Level (GID);
                     Link_G   : constant String := (if Is_Exp_G then "export " else "");
                     GSym     : constant String :=
                       (if Is_Exp_G then "@ada_gelab__" & Qualified_Ada_Name (GID)
                        else "@ada_gelab_" & Tree_Key_Str (GID) & To_String (Ctx.Gen_Inst_Tag));
                     GA       : constant String := Next_Reg (Ctx.E, "gea");
                  begin
                     if Is_Exp_G and then not Is_Predefined_Top_Decl (GID)
                       and then not Is_RTL_Generic (GID)
                     then
                        declare
                           PSym : constant String := "@ada_ginst_pre__" & Qualified_Ada_Name (GID);
                        begin
                           Add_Global_Decl (Ctx.E, PSym, "export " & PSym & " = global i8 = 0, align 1");
                        end;
                     end if;
                     -- P6-W6.9: Use stack-local elab flag for local generics (with static-link capture + global mirror)
                     if not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                        declare
                           GLoc   : constant String := Next_Reg (Ctx.E, "gel");
                           Cap_Sl : Natural := 0;
                        begin
                           Emit_Entry_Alloca (Ctx.E, GLoc & " = alloca i8, align 1");
                           Emit_Inst (Ctx.E, "store.i8 0, " & GLoc & ", align 1");
                           if Ctx.Vars.Contains (GK) and then Ctx.Vars.Element (GK).Owner_Subp = Ctx.Cur_Subp_Key then
                              Cap_Sl := Ctx.Vars.Element (GK).Captured_Slot;
                           end if;
                           Maybe_Spill_To_Frame (Ctx, Cap_Sl, GLoc);
                           Ctx.Gen_Elab_Locals.Include (GK, To_Unbounded_String (GLoc));
                           Ctx.Gen_Elab_Owners.Include (GK, Ctx.Cur_Subp_Key);
                        end;
                     else
                        Ctx.Gen_Elab_Locals.Exclude (GK);
                        Ctx.Gen_Elab_Owners.Exclude (GK);
                     end if;
                     Add_Global_Decl (Ctx.E, GSym, Link_G & GSym & " = global i8 = 0, align 1");
                     Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                     Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                     Ctx.Gen_Elab_Flags.Include (GK, To_Unbounded_String (GSym));
                  end;
               end if;

            when DN_SUBPROG_ENTRY_DECL =>
               declare
                  SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  UK  : constant TREE := D (AS_UNIT_KIND, Item);
               begin
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     Emit_Generic_Instantiation (Ctx, Item, Export_All, Has_Dyn);
                  elsif not Is_Void_Tree (UK) and then KIND (UK) = DN_RENAMES_UNIT then
                     -- Check if this procedure renames a task entry (LRM 8.5(9): evaluate prefix & family index ONCE!)
                     declare
                        RN      : TREE := D (AS_NAME, UK);
                        Fam_Exp : TREE := CONST_VOID;
                        Task_E  : TREE := CONST_VOID;
                        E_Id    : TREE := CONST_VOID;
                     begin
                        if not Is_Void_Tree (RN) and then KIND (RN) = DN_INDEXED then
                           declare
                              EL : SEQ_TYPE := LIST (D (AS_EXP_S, RN));
                           begin
                              if not IS_EMPTY (EL) then POP (EL, Fam_Exp); end if;
                           end;
                           RN := D (AS_NAME, RN);
                        end if;
                        if not Is_Void_Tree (RN) and then KIND (RN) = DN_SELECTED then
                           Task_E := D (AS_NAME, RN);
                           E_Id   := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, RN))));
                        elsif not Is_Void_Tree (RN) then
                           E_Id   := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (RN)));
                        end if;
                        if not Is_Void_Tree (E_Id) and then Ctx.Renamed_Entries.Contains (Tree_Key (E_Id)) then
                           declare
                              Src_RE : constant Renamed_Entry_Info := Ctx.Renamed_Entries.Element (Tree_Key (E_Id));
                              New_RE : Renamed_Entry_Info := Src_RE;
                              SK     : constant Unsigned_32 := Tree_Key (SID);
                              Cap_Sl : Natural := 0;
                           begin
                              if not Is_Global and then Ctx.Vars.Contains (SK)
                                and then Ctx.Vars.Element (SK).Owner_Subp = Ctx.Cur_Subp_Key
                              then
                                 Cap_Sl := Ctx.Vars.Element (SK).Captured_Slot;
                              end if;
                              if Cap_Sl > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                                 if Src_RE.Is_Local and then Src_RE.Owner_Subp = Ctx.Cur_Subp_Key then
                                    Maybe_Spill_To_Frame (Ctx, Cap_Sl, To_String (Src_RE.Task_Sym));
                                 else
                                    declare
                                       Pair_A : constant String := Next_Reg (Ctx.E, "renp");
                                       Off8   : constant String := Next_Reg (Ctx.E, "ren8");
                                       Off_I  : constant String := Next_Reg (Ctx.E, "reni");
                                       TS_G   : constant String :=
                                         (if Length (Src_RE.Fallback_TSym) > 0 then To_String (Src_RE.Fallback_TSym)
                                          else To_String (Src_RE.Task_Sym));
                                       IS_G   : constant String :=
                                         (if Length (Src_RE.Fallback_ISym) > 0 then To_String (Src_RE.Fallback_ISym)
                                          else To_String (Src_RE.Idx_Sym));
                                       GTV    : constant String := Next_Reg (Ctx.E, "rtv");
                                       GIV    : constant String := Next_Reg (Ctx.E, "riv");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, Pair_A & " = alloca [2 x i64], align 8");
                                       if Src_RE.Is_Local and then Ctx.Vars.Contains (Tree_Key (E_Id))
                                         and then Ctx.Vars.Element (Tree_Key (E_Id)).Captured_Slot > 0
                                         and then Ctx.Vars.Element (Tree_Key (E_Id)).Owner_Subp = Src_RE.Owner_Subp
                                       then
                                          declare
                                             -- P6-W6.1: Up_P is the frame slot address holding Pair_A; dereference once to get Pair_Ptr!
                                             Up_P     : constant String := Emit_Captured_Slot_Ptr (Ctx, Src_RE.Owner_Subp, Ctx.Vars.Element (Tree_Key (E_Id)).Captured_Slot);
                                             Pair_Ptr : constant String := Next_Reg (Ctx.E, "rpp");
                                             UOff8    : constant String := Next_Reg (Ctx.E, "ru8");
                                             UOffI    : constant String := Next_Reg (Ctx.E, "rui");
                                          begin
                                             Emit_Inst (Ctx.E, Pair_Ptr & " = load.ptr " & Up_P & ", align 8");
                                             Emit_Inst (Ctx.E, GTV & " = load.ptr " & Pair_Ptr & ", align 8");
                                             Emit_Inst (Ctx.E, UOff8 & " = const.i64 8");
                                             Emit_Inst (Ctx.E, UOffI & " = ptr_add.i64 " & Pair_Ptr & ", " & UOff8);
                                             Emit_Inst (Ctx.E, GIV & " = load.i32 " & UOffI & ", align 4");
                                          end;
                                       else
                                          declare
                                             GTA : constant String := Next_Reg (Ctx.E, "rta");
                                             GIA : constant String := Next_Reg (Ctx.E, "ria");
                                          begin
                                             Emit_Inst (Ctx.E, GTA & " = addr " & TS_G);
                                             Emit_Inst (Ctx.E, GTV & " = load.ptr " & GTA & ", align 8");
                                             Emit_Inst (Ctx.E, GIA & " = addr " & IS_G);
                                             Emit_Inst (Ctx.E, GIV & " = load.i32 " & GIA & ", align 4");
                                          end;
                                       end if;
                                       Emit_Inst (Ctx.E, "store.ptr " & GTV & ", " & Pair_A & ", align 8");
                                       Emit_Inst (Ctx.E, Off8 & " = const.i64 8");
                                       Emit_Inst (Ctx.E, Off_I & " = ptr_add.i64 " & Pair_A & ", " & Off8);
                                       Emit_Inst (Ctx.E, "store.i32 " & GIV & ", " & Off_I & ", align 4");
                                       Maybe_Spill_To_Frame (Ctx, Cap_Sl, Pair_A);
                                       New_RE.Is_Local      := True;
                                       New_RE.Owner_Subp    := Ctx.Cur_Subp_Key;
                                       New_RE.Task_Sym      := To_Unbounded_String (Pair_A);
                                       New_RE.Fallback_TSym := To_Unbounded_String (TS_G);
                                       New_RE.Fallback_ISym := To_Unbounded_String (IS_G);
                                    end;
                                 end if;
                              end if;
                              Ctx.Renamed_Entries.Include (SK, New_RE);
                           end;
                        elsif not Is_Void_Tree (E_Id) and then KIND (E_Id) = DN_ENTRY_ID then
                           declare
                              Task_Ptr : Unbounded_String;
                              EIdx_Reg : Unbounded_String := To_Unbounded_String ("0");
                              Is_Exp_R : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, SID);
                              RLink    : constant String := (if Is_Exp_R then "export " else "");
                              RQName   : constant String := Qualified_Ada_Name (SID);
                              TSym     : constant String :=
                                (if Is_Exp_R then "@ada_rent_t__" & RQName
                                 else "@ada_rent_t_" & Tree_Key_Str (SID) & To_String (Ctx.Gen_Inst_Tag));
                              ISym     : constant String :=
                                (if Is_Exp_R then "@ada_rent_i__" & RQName
                                 else "@ada_rent_i_" & Tree_Key_Str (SID) & To_String (Ctx.Gen_Inst_Tag));
                              TA       : constant String := Next_Reg (Ctx.E, "rta");
                              IA       : constant String := Next_Reg (Ctx.E, "ria");
                           begin
                              if not Is_Void_Tree (Task_E) then
                                 declare
                                    TV : constant Expr_Val := Emit_Expr (Ctx, Task_E);
                                    TT : constant TREE := Subst_Resolve_Type (Ctx, TV.Ada_Type);
                                 begin
                                    if Is_Access_Type (TT) then
                                       Emit_Null_Check (Ctx, To_String (TV.Reg));
                                       declare
                                          LP : constant String := Next_Reg (Ctx.E, "ratp");
                                       begin
                                          Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (TV.Reg) & ", align 8");
                                          Task_Ptr := To_Unbounded_String (LP);
                                       end;
                                       Register_Task_Spec (Ctx, D (SM_DESIG_TYPE, TT), Ctx.Cur_Subp_Key);
                                    else
                                       Task_Ptr := TV.Reg;
                                       Register_Task_Spec (Ctx, TT, Ctx.Cur_Subp_Key);
                                    end if;
                                 end;
                              else
                                 declare
                                    TK_T : Unsigned_32 := 0;
                                 begin
                                    if Ctx.Entries.Contains (Tree_Key (E_Id)) then
                                       TK_T := Ctx.Entries.Element (Tree_Key (E_Id)).Task_Key;
                                    end if;
                                    Task_Ptr := To_Unbounded_String (Emit_Enclosing_Task_Self_By_Key (Ctx, TK_T));
                                 end;
                              end if;
                              if Ctx.Entries.Contains (Tree_Key (E_Id)) then
                                 declare
                                    EI : constant Entry_Info := Ctx.Entries.Element (Tree_Key (E_Id));
                                 begin
                                    EIdx_Reg := To_Unbounded_String (Emit_Entry_Index_Reg (Ctx, EI, Fam_Exp));
                                 end;
                              end if;
                              if Is_Global then
                                 Add_Global_Decl (Ctx.E, TSym, RLink & TSym & " = global ptr = zeroinit, align 8");
                                 Add_Global_Decl (Ctx.E, ISym, RLink & ISym & " = global i32 = 0, align 4");
                                 Emit_Inst (Ctx.E, TA & " = addr " & TSym);
                                 Emit_Inst (Ctx.E, "store.ptr " & To_String (Task_Ptr) & ", " & TA & ", align 8");
                                 Emit_Inst (Ctx.E, IA & " = addr " & ISym);
                                 Emit_Inst (Ctx.E, "store.i32 " & To_String (EIdx_Reg) & ", " & IA & ", align 4");
                                 Ctx.Renamed_Entries.Include (Tree_Key (SID),
                                   (Task_Sym      => To_Unbounded_String (TSym),
                                    Idx_Sym       => To_Unbounded_String (ISym),
                                    Entry_Id      => E_Id,
                                    Is_Local      => False,
                                    Owner_Subp    => 0,
                                    Fallback_TSym => Null_Unbounded_String,
                                    Fallback_ISym => Null_Unbounded_String));
                              else
                                 -- Local task-entry renaming: allocate on stack (with static-link capture if needed)
                                 -- so recursive and concurrent calls never clobber each other!
                                 -- Also mirror into private globals for non-captured cross-subp / generic formal defaults (cc3602a).
                                 declare
                                    Pair_A : constant String := Next_Reg (Ctx.E, "renp");
                                    Off8   : constant String := Next_Reg (Ctx.E, "ren8");
                                    Off_I  : constant String := Next_Reg (Ctx.E, "reni");
                                    SK     : constant Unsigned_32 := Tree_Key (SID);
                                    Cap_Sl : Natural := 0;
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Pair_A & " = alloca [2 x i64], align 8");
                                    Emit_Inst (Ctx.E, "store.ptr " & To_String (Task_Ptr) & ", " & Pair_A & ", align 8");
                                    Emit_Inst (Ctx.E, Off8 & " = const.i64 8");
                                    Emit_Inst (Ctx.E, Off_I & " = ptr_add.i64 " & Pair_A & ", " & Off8);
                                    Emit_Inst (Ctx.E, "store.i32 " & To_String (EIdx_Reg) & ", " & Off_I & ", align 4");
                                    Add_Global_Decl (Ctx.E, TSym, TSym & " = global ptr = zeroinit, align 8");
                                    Add_Global_Decl (Ctx.E, ISym, ISym & " = global i32 = 0, align 4");
                                    Emit_Inst (Ctx.E, TA & " = addr " & TSym);
                                    Emit_Inst (Ctx.E, "store.ptr " & To_String (Task_Ptr) & ", " & TA & ", align 8");
                                    Emit_Inst (Ctx.E, IA & " = addr " & ISym);
                                    Emit_Inst (Ctx.E, "store.i32 " & To_String (EIdx_Reg) & ", " & IA & ", align 4");
                                    if Ctx.Vars.Contains (SK) and then Ctx.Vars.Element (SK).Owner_Subp = Ctx.Cur_Subp_Key then
                                       Cap_Sl := Ctx.Vars.Element (SK).Captured_Slot;
                                    end if;
                                    Maybe_Spill_To_Frame (Ctx, Cap_Sl, Pair_A);
                                    Ctx.Renamed_Entries.Include (SK,
                                      (Task_Sym      => To_Unbounded_String (Pair_A),
                                       Idx_Sym       => To_Unbounded_String (Off_I),
                                       Entry_Id      => E_Id,
                                       Is_Local      => True,
                                       Owner_Subp    => Ctx.Cur_Subp_Key,
                                       Fallback_TSym => To_Unbounded_String (TSym),
                                       Fallback_ISym => To_Unbounded_String (ISym)));
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  elsif Is_Void_Tree (UK) and then Ctx.Enable_Checks
                    and then KIND (SID) /= DN_GENERIC_ID and then Ctx.Subps.Contains (Tree_Key (SID))
                    and then not Ctx.Subps.Element (Tree_Key (SID)).Is_C_Interface
                  then
                     declare
                        SK      : constant Unsigned_32 := Tree_Key (SID);
                        SI      : Subp_Info := Ctx.Subps.Element (SK);
                        Exp_Flg : constant Boolean := Ctx.Has_Stubs and then Length (Ctx.Gen_Inst_Tag) = 0;
                        Pir_S   : constant String := To_String (SI.Pir_Name);
                        Pir_No  : constant String :=
                          (if Pir_S'Length > 1 and then Pir_S (Pir_S'First) = '@'
                           then Pir_S (Pir_S'First + 1 .. Pir_S'Last) else Pir_S);
                        GSym    : constant String :=
                          (if Exp_Flg then "@ada_selab_" & Pir_No
                           else "@ada_selab_" & Tree_Key_Str (SID) & To_String (Ctx.Gen_Inst_Tag));
                        Link_F  : constant String := (if Exp_Flg then "export " else "");
                        GA      : constant String := Next_Reg (Ctx.E, "sea");
                     begin
                        if not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                           declare
                              SLoc   : constant String := Next_Reg (Ctx.E, "sel");
                              Cap_Sl : Natural := 0;
                           begin
                              Emit_Entry_Alloca (Ctx.E, SLoc & " = alloca i8, align 1");
                              Emit_Inst (Ctx.E, "store.i8 0, " & SLoc & ", align 1");
                              if Ctx.Vars.Contains (SK) and then Ctx.Vars.Element (SK).Owner_Subp = Ctx.Cur_Subp_Key then
                                 Cap_Sl := Ctx.Vars.Element (SK).Captured_Slot;
                              end if;
                              Maybe_Spill_To_Frame (Ctx, Cap_Sl, SLoc);
                              SI.Elab_Is_Local  := True;
                              SI.Elab_Owner     := Ctx.Cur_Subp_Key;
                              SI.Elab_Cap_Slot  := Cap_Sl;
                              SI.Elab_Local_Ptr := To_Unbounded_String (SLoc);
                           end;
                        else
                           SI.Elab_Is_Local  := False;
                           SI.Elab_Owner     := 0;
                           SI.Elab_Cap_Slot  := 0;
                           SI.Elab_Local_Ptr := Null_Unbounded_String;
                        end if;
                        declare
                           Elab_SK : constant String :=
                             (if Exp_Flg and then not Is_Library_Level (SID) then "tls " else "global ");
                        begin
                           Add_Global_Decl (Ctx.E, GSym, Link_F & GSym & " = " & Elab_SK & "i8 = 0, align 1");
                        end;
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not SI.Elab_Is_Local then
                           declare
                              Sav_E : constant String := Next_Reg (Ctx.E, "aesv");
                              Flg_E : constant String := Next_Reg (Ctx.E, "aefl");
                              Old_E : constant String := Next_Reg (Ctx.E, "aeov");
                           begin
                              Emit_Entry_Alloca (Ctx.E, Sav_E & " = alloca i8, align 1");
                              Emit_Entry_Alloca (Ctx.E, Flg_E & " = alloca i8, align 1");
                              Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_E & ", align 1");
                              Emit_Inst (Ctx.E, Old_E & " = load.i8 " & GA & ", align 1");
                              Emit_Inst (Ctx.E, "store.i8 " & Old_E & ", " & Sav_E & ", align 1");
                              Emit_Inst (Ctx.E, "store.i8 1, " & Flg_E & ", align 1");
                              Ctx.Stub_Restores.Append
                                ((Ptr_Reg   => To_Unbounded_String (GSym),
                                  Loc_Reg   => To_Unbounded_String (Sav_E),
                                  Pir_Type  => To_Unbounded_String ("i8"),
                                  Align     => 1,
                                  Ada_Type  => CONST_VOID,
                                  Byte_Size => 0,
                                  Flag_Reg  => To_Unbounded_String (Flg_E)));
                           end;
                        end if;
                        Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                        SI.Elab_Flag := To_Unbounded_String (GSym);
                        Ctx.Subps.Replace (SK, SI);
                     end;
                  end if;
               end;

            when DN_PACKAGE_DECL =>
               declare
                  PID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  UK  : constant TREE := D (AS_UNIT_KIND, Item);
               begin
                  if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
                     declare
                        Gen_Id : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UK)));
                     begin
                        if not Is_RTL_Generic (Gen_Id) or else not Is_Global then
                           Emit_Generic_Instantiation (Ctx, Item, Export_All, Has_Dyn);
                        end if;
                     end;
                  else
                  declare
                     Hdr : constant TREE := D (AS_HEADER, Item);
                     Has_Stub_Bdy : Boolean := False;
                     Has_Any_Bdy  : Boolean := Ctx.Pkgs_With_Bodies.Contains (Tree_Key (PID));
                  begin
                     -- Check if this local package has a body (or SEPARATE body stub) in this declarative part
                     if not Is_Void_Tree (Item_S) then
                     declare
                        SL : SEQ_TYPE := LIST (Item_S);
                        SI_N : TREE;
                     begin
                        while not IS_EMPTY (SL) loop
                           POP (SL, SI_N);
                           if KIND (SI_N) = DN_PACKAGE_BODY
                             and then Canonical_Def (D (AS_SOURCE_NAME, SI_N)) = PID
                           then
                              Has_Any_Bdy := True;
                              if not Is_Void_Tree (D (AS_BODY, SI_N))
                                and then KIND (D (AS_BODY, SI_N)) = DN_STUB
                              then
                                 Has_Stub_Bdy := True;
                              end if;
                              exit;
                           end if;
                        end loop;
                     end;
                     end if;
                     if Is_Void_Tree (UK) and then not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_PACKAGE_SPEC then
                        declare
                           -- P3-4.9: A nested package declared inside an enclosing package spec that requires a body
                           -- (e.g. declares a task/subprogram/generic) must get its own Pkg_Gid so its tasks activate
                           -- before its own body statements (LRM 9.3(2)), not when the outer package begins!
                           Nested_Needs_Bdy : constant Boolean :=
                             not Has_Any_Bdy
                             and then (Lib_Binder.Decl_List_Requires_Body (D (AS_DECL_S1, Hdr))
                                       or else Lib_Binder.Decl_List_Requires_Body (D (AS_DECL_S2, Hdr), Is_Private_Part => True));
                           Sub_Dyn1, Sub_Dyn2 : Boolean;
                           Saved_G : constant Integer_64 := Ctx.Cur_Task_Group_Id;
                           Gid     : Integer_64 := 0;
                           Pkg_G   : constant Boolean := Is_Global or else Has_Stub_Bdy;
                           Exp_1   : constant Boolean := (if Is_Global then Export_All else Has_Stub_Bdy);
                           Exp_2   : constant Boolean := Exp_1;
                        begin
                           -- LRM 9.3(2): only a package WITH a body activates its tasks at the package body's begin;
                           -- a bodyless package defers task activation to the enclosing declarative part's begin!
                           if Has_Any_Bdy or else Nested_Needs_Bdy then
                              if Has_Stub_Bdy or else (Nested_Needs_Bdy and then Is_Global) then
                                 Gid := Integer_64 (Lib_Binder.Lib_Pkg_Task_Group_Id
                                   (Ada.Strings.Fixed.Translate (Qualified_Ada_Name (PID), Ada.Strings.Maps.Constants.Upper_Case_Map)));
                                 Ctx.Pkg_Task_Groups.Include (Tree_Key (PID), Gid);
                              else
                                 Gid := Ctx.Next_Task_Group_Id;
                                 Ctx.Next_Task_Group_Id := Ctx.Next_Task_Group_Id + 1;
                                 Ctx.Pkg_Task_Groups.Include (Tree_Key (PID), Gid);
                              end if;
                              Ctx.Cur_Task_Group_Id := Gid;
                           end if;
                           -- P6-W6.9: Track Sub_Dyn1 and Sub_Dyn2 separately so empty private part never clobbers Has_Dyn!
                           Emit_Decl_Items (Ctx, D (AS_DECL_S1, Hdr), Is_Global => Pkg_G, Export_All => Exp_1, Has_Dyn => Sub_Dyn1);
                           Emit_Decl_Items (Ctx, D (AS_DECL_S2, Hdr), Is_Global => Pkg_G, Export_All => Exp_2, Has_Dyn => Sub_Dyn2);
                           if Gid /= 0 then
                              Ctx.Cur_Task_Group_Id := Saved_G;
                           end if;
                           if Sub_Dyn1 or else Sub_Dyn2 then Has_Dyn := True; end if;
                        end;
                     end if;
                  end;
                  end if;
               end;

            when DN_PACKAGE_BODY =>
               declare
                  Orig_PID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
                  PID : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_PID));
                  Bdy : TREE := D (AS_BODY, Item);
               begin
                  -- Inline separate nested package subunit inside a generic body (LRM 10.2/12.3)
                  if KIND (PID) /= DN_GENERIC_ID and then not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB then
                     if Ctx.Gen_Subunits.Contains (Tree_Key (Orig_PID)) then
                        Bdy := D (AS_BODY, Ctx.Gen_Subunits.Element (Tree_Key (Orig_PID)));
                     elsif Ctx.Gen_Subunits.Contains (Tree_Key (PID)) then
                        Bdy := D (AS_BODY, Ctx.Gen_Subunits.Element (Tree_Key (PID)));
                     end if;
                  end if;
                  if KIND (PID) = DN_GENERIC_ID then
                     Emit_Mark_Generic_Body_Elab (Ctx, PID);
                  elsif not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_BLOCK_BODY then
                     declare
                        Sub_Dyn   : Boolean;
                        Bdy_Has_T : constant Boolean := Item_List_Has_Tasks (Ctx, D (AS_ITEM_S, Bdy));
                        Saved_G   : constant Integer_64 := Ctx.Cur_Task_Group_Id;
                        Gid       : Integer_64 := 0;
                     begin
                        if Ctx.Pkg_Task_Groups.Contains (Tree_Key (PID)) then
                           Gid := Ctx.Pkg_Task_Groups.Element (Tree_Key (PID));
                           Ctx.Pkg_Task_Groups.Delete (Tree_Key (PID));
                        elsif Is_Global and then KIND (PID) = DN_PACKAGE_ID
                          and then not Is_Void_Tree (D (SM_SPEC, PID))
                          and then KIND (D (SM_SPEC, PID)) = DN_PACKAGE_SPEC
                          and then (Item_List_Has_Tasks (Ctx, D (AS_DECL_S1, D (SM_SPEC, PID)))
                                    or else Item_List_Has_Tasks (Ctx, D (AS_DECL_S2, D (SM_SPEC, PID)))
                                    or else Bdy_Has_T)
                        then
                           -- P3-4.9: Nested package inside separately-compiled enclosing library package spec
                           Gid := Integer_64 (Lib_Binder.Lib_Pkg_Task_Group_Id
                             (Ada.Strings.Fixed.Translate (Qualified_Ada_Name (PID), Ada.Strings.Maps.Constants.Upper_Case_Map)));
                        elsif Bdy_Has_T then
                           Gid := Ctx.Next_Task_Group_Id;
                           Ctx.Next_Task_Group_Id := Ctx.Next_Task_Group_Id + 1;
                        end if;
                        if Gid /= 0 then
                           Ctx.Cur_Task_Group_Id := Gid;
                        end if;
                        Emit_Decl_Items (Ctx, D (AS_ITEM_S, Bdy), Is_Global => Is_Global, Export_All => Export_All, Has_Dyn => Sub_Dyn);
                        if Gid /= 0 then
                           Ctx.Cur_Task_Group_Id := Saved_G;
                        end if;
                        Emit_Pkg_Body_Stms_And_Activate
                          (Ctx, Bdy, Gid,
                           Master_Reg => Ctx.Cur_Master_Reg,
                           Label_Pfx  => "pexc",
                           Save_Marks => True);
                        if Sub_Dyn then Has_Dyn := True; end if;
                     end;
                  elsif KIND (PID) /= DN_GENERIC_ID and then not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB then
                     -- Local or library package body stub (PACKAGE BODY P IS SEPARATE;):
                     -- Re-register spec subprograms with Is_Subunit => True + extern, and call @ada__<pname>__elab_body!
                     declare
                        PSpec  : constant TREE := D (SM_SPEC, PID);
                        PName  : constant String := Qualified_Ada_Name (PID);
                        Elab_S : constant String := "@ada__" & PName & "__elab_body";
                        Dummy  : Unbounded_String;
                     begin
                        if not Is_Void_Tree (PSpec) and then KIND (PSpec) = DN_PACKAGE_SPEC then
                           Pre_Reg_Nested_Items (D (AS_DECL_S1, PSpec), Force_Subunit_Extern => True);
                           Pre_Reg_Nested_Items (D (AS_DECL_S2, PSpec), Force_Subunit_Extern => True);
                        end if;
                        Add_Extern_Func (Ctx.E, Elab_S, "extern func " & Elab_S & "() -> void cc ""internal""");
                        if not Is_Library_Level (PID) and then Ctx.Cur_Subp_Key /= 0 then
                           declare
                              Rest_S : constant String := "@ada__" & PName & "__restore_body";
                              Flg_P  : constant String := Next_Reg (Ctx.E, "pbfl");
                           begin
                              Add_Extern_Func (Ctx.E, Rest_S, "extern func " & Rest_S & "() -> void cc ""internal""");
                              Emit_Entry_Alloca (Ctx.E, Flg_P & " = alloca i8, align 1");
                              Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_P & ", align 1");
                              Emit_Inst (Ctx.E, "store.i8 1, " & Flg_P & ", align 1");
                              Ctx.Stub_Restores.Append
                                ((Ptr_Reg   => To_Unbounded_String (Rest_S),
                                  Loc_Reg   => Null_Unbounded_String,
                                  Pir_Type  => To_Unbounded_String ("__CALL__"),
                                  Align     => 1,
                                  Ada_Type  => CONST_VOID,
                                  Byte_Size => 0,
                                  Flag_Reg  => To_Unbounded_String (Flg_P)));
                           end;
                        end if;
                        -- P3-4.9: Propagate enclosing local master to separate package body subunit via TLS active master
                        if Length (Ctx.Cur_Master_Reg) > 0 then
                           declare
                              Prev_AM : Unbounded_String;
                              L_Unw   : constant String := Next_Label (Ctx.E, "spbu");
                              L_Ok    : constant String := Next_Label (Ctx.E, "spbo");
                              Ex_R    : constant String := Next_Reg (Ctx.E, "spbe");
                              Dummy2  : Unbounded_String;
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_set_active_master", To_String (Ctx.Cur_Master_Reg), "ptr", Prev_AM, Nounwind => True);
                              Ctx.Handlers.Append ((Handler_Label => To_Unbounded_String (L_Unw),
                                                    Current_Exn   => Null_Unbounded_String,
                                                    In_Handler    => False,
                                                    SS_Mark       => Null_Unbounded_String,
                                                    SP_Mark       => Null_Unbounded_String));
                              Emit_Call_Or_Invoke (Ctx, Elab_S, "", "", Dummy);
                              Ctx.Handlers.Delete_Last;
                              Emit_Call_Or_Invoke (Ctx, "@__ada_set_active_master", To_String (Prev_AM), "ptr", Dummy2, Nounwind => True);
                              Emit_Term (Ctx.E, "jmp " & L_Ok);
                              Emit_Label (Ctx.E, L_Unw, Ex_R & ": ptr");
                              Emit_Call_Or_Invoke (Ctx, "@__ada_set_active_master", To_String (Prev_AM), "ptr", Dummy2, Nounwind => True);
                              Emit_Raise_Reg (Ctx, Ex_R);
                              Emit_Label (Ctx.E, L_Ok);
                           end;
                        else
                           Emit_Call_Or_Invoke (Ctx, Elab_S, "", "", Dummy);
                        end if;
                     end;
                  end if;
               end;

            when DN_TASK_DECL =>
               -- Check entry family discrete ranges during task declaration elaboration (LRM 9.5/9.3)
               declare
                  Src : constant TREE := D (AS_SOURCE_NAME, Item);
                  TS_Check : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (Src) then
                     if KIND (Src) in CLASS_TYPE_NAME then TS_Check := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Src));
                     elsif KIND (Src) = DN_VARIABLE_ID then TS_Check := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Src));
                     end if;
                  end if;
                  -- LRM 3.9: track task body elaboration flag (c39008a/b/c, c93007a); P3-4.3: stack-local for local tasks!
                  if Ctx.Enable_Checks
                    and then not Is_Void_Tree (TS_Check) and then KIND (TS_Check) = DN_TASK_SPEC
                    and then Ctx.Tasks.Contains (Tree_Key (TS_Check))
                  then
                     declare
                        TK       : constant Unsigned_32 := Tree_Key (TS_Check);
                        TI       : Task_Info := Ctx.Tasks.Element (TK);
                        Is_Gb_T  : constant Boolean :=
                          Length (Ctx.Gen_Export_Pfx) > 0 and then Is_Global and then not Is_Library_Level (Src);
                        Is_Sep_T : constant Boolean :=
                          not Is_Void_Tree (Src) and then Length (Ctx.Gen_Inst_Tag) = 0
                          and then not Ctx.In_Gen_Body and then not Is_Library_Level (Src)
                          and then (Ctx.Has_Stubs or else Ctx.In_Subunit);
                        Is_Exp_T : constant Boolean :=
                          (Is_Global and then Export_All and then Is_Library_Level (Src)) or else Is_Gb_T or else Is_Sep_T;
                        Link_T   : constant String := (if Is_Exp_T then "export " else "");
                        Stor_T   : constant String := (if Is_Sep_T then "tls " else "global ");
                        GSym     : constant String :=
                          (if Is_Gb_T then "@ada_telab_gb__" & To_String (Ctx.Gen_Export_Pfx) & Qualified_Ada_Name (Src)
                           elsif Is_Exp_T then "@ada_telab__" & Qualified_Ada_Name (Src)
                           else "@ada_telab_" & Tree_Key_Str (TS_Check) & To_String (Ctx.Gen_Inst_Tag));
                        GA       : constant String := Next_Reg (Ctx.E, "tea");
                     begin
                        if not Is_Global and then not Is_Sep_T and then Ctx.Cur_Subp_Key /= 0 then
                           declare
                              TLoc   : constant String := Next_Reg (Ctx.E, "tel");
                              Cap_Sl : Natural := 0;
                           begin
                              Emit_Entry_Alloca (Ctx.E, TLoc & " = alloca i8, align 1");
                              Emit_Inst (Ctx.E, "store.i8 0, " & TLoc & ", align 1");
                              if Ctx.Vars.Contains (TK) and then Ctx.Vars.Element (TK).Owner_Subp = Ctx.Cur_Subp_Key then
                                 Cap_Sl := Ctx.Vars.Element (TK).Captured_Slot;
                              end if;
                              Maybe_Spill_To_Frame (Ctx, Cap_Sl, TLoc);
                              Add_Global_Decl (Ctx.E, GSym, GSym & " = global i8 = 0, align 1");
                              Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                              Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                              TI.Elab_Flag     := To_Unbounded_String (TLoc);
                              TI.Elab_Is_Local := True;
                              TI.Elab_Is_Tls   := False;
                              TI.Elab_Owner    := Ctx.Cur_Subp_Key;
                              TI.Elab_Cap_Slot := Cap_Sl;
                              TI.Elab_Fallback := To_Unbounded_String (GSym);
                              Ctx.Tasks.Replace (TK, TI);
                           end;
                        else
                           Add_Global_Decl (Ctx.E, GSym, Link_T & GSym & " = " & Stor_T & "i8 = 0, align 1");
                           Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                           -- M10: Save & restore non-library task elaboration flag across recursive subunit parents!
                           if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Src) then
                              declare
                                 Sav_T : constant String := Next_Reg (Ctx.E, "tesv");
                                 Flg_T : constant String := Next_Reg (Ctx.E, "tefl");
                                 Old_T : constant String := Next_Reg (Ctx.E, "teov");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Sav_T & " = alloca i8, align 1");
                                 Emit_Entry_Alloca (Ctx.E, Flg_T & " = alloca i8, align 1");
                                 Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_T & ", align 1");
                                 Emit_Inst (Ctx.E, Old_T & " = load.i8 " & GA & ", align 1");
                                 Emit_Inst (Ctx.E, "store.i8 " & Old_T & ", " & Sav_T & ", align 1");
                                 Emit_Inst (Ctx.E, "store.i8 1, " & Flg_T & ", align 1");
                                 Ctx.Stub_Restores.Append
                                   ((Ptr_Reg   => To_Unbounded_String (GSym),
                                     Loc_Reg   => To_Unbounded_String (Sav_T),
                                     Pir_Type  => To_Unbounded_String ("i8"),
                                     Align     => 1,
                                     Ada_Type  => CONST_VOID,
                                     Byte_Size => 0,
                                     Flag_Reg  => To_Unbounded_String (Flg_T)));
                              end;
                           end if;
                           Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                           TI.Elab_Flag     := To_Unbounded_String (GSym);
                           TI.Elab_Is_Local := False;
                           TI.Elab_Is_Tls   := Is_Sep_T;
                           TI.Elab_Owner    := 0;
                           TI.Elab_Cap_Slot := 0;
                           TI.Elab_Fallback := Null_Unbounded_String;
                           Ctx.Tasks.Replace (TK, TI);
                        end if;
                     end;
                  end if;
                  -- P3-4.10: Elaborate & save dynamic entry family bounds/base/count ONCE at DN_TASK_DECL
                  if not Is_Void_Tree (TS_Check) and then KIND (TS_Check) = DN_TASK_SPEC
                    and then not Is_Void_Tree (D (SM_DECL_S, TS_Check))
                  then
                     declare
                        TK_E       : constant Unsigned_32 := Tree_Key (TS_Check);
                        Has_Dyn_E  : constant Boolean :=
                          Ctx.Tasks.Contains (TK_E) and then Ctx.Tasks.Element (TK_E).Has_Dyn_Entries;
                        Is_Exp_EF   : constant Boolean :=
                          Should_Export_Global (Ctx, Is_Global, Export_All, Src);
                        EF_Link     : constant String := (if Is_Exp_EF then "export " else "");
                        Is_Local_EF : constant Boolean := not Is_Global and then Ctx.Cur_Subp_Key /= 0;
                        Cur_Base    : Unbounded_String := To_Unbounded_String ("0");
                        EL          : SEQ_TYPE := LIST (D (SM_DECL_S, TS_Check));
                        EN          : TREE;
                     begin
                        if Has_Dyn_E then
                           declare
                              Z0 : constant String := Next_Reg (Ctx.E, "efb0");
                           begin
                              Emit_Inst (Ctx.E, Z0 & " = const.i64 0");
                              Cur_Base := To_Unbounded_String (Z0);
                           end;
                        end if;
                        while not IS_EMPTY (EL) loop
                           POP (EL, EN);
                           if KIND (EN) = DN_SUBPROG_ENTRY_DECL then
                              declare
                                 EID  : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, EN));
                                 EK_E : constant Unsigned_32 := Tree_Key (EID);
                                 Hdr  : constant TREE := D (AS_HEADER, EN);
                                 DR   : constant TREE := (if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_ENTRY then D (AS_DISCRETE_RANGE, Hdr) else CONST_VOID);
                                 Has_EI_E : constant Boolean := Ctx.Entries.Contains (EK_E);
                                 EI_E     : Entry_Info;
                                 Lo64_E, Hi64_E : Unbounded_String;
                                 Have_Dyn_Bounds : Boolean := False;
                                 Loc_EF_Reg      : Unbounded_String;
                                 Cur_Base32      : Unbounded_String;
                              begin
                                 if Has_EI_E then
                                    EI_E := Ctx.Entries.Element (EK_E);
                                 end if;
                                 if Has_Dyn_E and then Has_EI_E then
                                    Cur_Base32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Cur_Base), "i64", "i32"));
                                    if Is_Local_EF then
                                       declare
                                          LR    : constant String := Next_Reg (Ctx.E, "efloc");
                                          MK_E  : constant Unsigned_32 := Inst_Tagged_Key (EK_E, To_String (Ctx.Gen_Inst_Tag) & "_efb");
                                          Cap_S : Natural := 0;
                                          BF_P  : constant String := Next_Reg (Ctx.E, "eflbp");
                                       begin
                                          Add_Type_Decl (Ctx.E, "type @__ada_ef_loc = { i64, i64, i32 }");
                                          Emit_Entry_Alloca (Ctx.E, LR & " = alloca @__ada_ef_loc, align 8");
                                          if Ctx.Vars.Contains (MK_E) and then Ctx.Vars.Element (MK_E).Owner_Subp = Ctx.Cur_Subp_Key then
                                             Cap_S := Ctx.Vars.Element (MK_E).Captured_Slot;
                                          end if;
                                          Maybe_Spill_To_Frame (Ctx, Cap_S, LR);
                                          Emit_Inst (Ctx.E, BF_P & " = field_ptr @__ada_ef_loc, " & LR & ", 2");
                                          Emit_Inst (Ctx.E, "store.i32 " & To_String (Cur_Base32) & ", " & BF_P & ", align 4");
                                          Loc_EF_Reg := To_Unbounded_String (LR);
                                          EI_E.Fam_Is_Local  := True;
                                          EI_E.Fam_Owner     := Ctx.Cur_Subp_Key;
                                          EI_E.Fam_Cap_Slot  := Cap_S;
                                          EI_E.Fam_Local_Reg := Loc_EF_Reg;
                                          Ctx.Entries.Replace (EK_E, EI_E);
                                       end;
                                    end if;
                                    if Length (EI_E.Fam_Base_Sym) > 0 then
                                       declare
                                          BSym : constant String := To_String (EI_E.Fam_Base_Sym);
                                          BA   : constant String := Next_Reg (Ctx.E, "efbd");
                                       begin
                                          Add_Global_Decl (Ctx.E, BSym, EF_Link & BSym & " = global i32 = 0, align 4");
                                          Emit_Inst (Ctx.E, BA & " = addr " & BSym);
                                          Emit_Inst (Ctx.E, "store.i32 " & To_String (Cur_Base32) & ", " & BA & ", align 4");
                                       end;
                                    end if;
                                 end if;
                                 if not Is_Void_Tree (DR) and then KIND (DR) = DN_DISCRETE_SUBTYPE then
                                    declare
                                       SI_N : constant TREE := D (AS_SUBTYPE_INDICATION, DR);
                                       C_N  : constant TREE := (if KIND (SI_N) = DN_SUBTYPE_INDICATION then D (AS_CONSTRAINT, SI_N) else CONST_VOID);
                                    begin
                                       if not Is_Void_Tree (C_N) and then KIND (C_N) in DN_RANGE | DN_RANGE_ATTRIBUTE then
                                          declare
                                             Base_T : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, SI_N))));
                                             PT_U, Lo_R, Hi_R : Unbounded_String;
                                             Uns_B    : Boolean;
                                          begin
                                             Emit_Discrete_Range (Ctx, C_N, PT_U, Lo_R, Hi_R);
                                             Uns_B := Is_Unsigned_Scalar (Base_T, To_String (PT_U));
                                             if Ctx.Enable_Checks then
                                                declare
                                                   Non_Null : constant String := Next_Reg (Ctx.E, "efnn");
                                                   L_Chk    : constant String := Next_Label (Ctx.E, "efc");
                                                   L_Done   : constant String := Next_Label (Ctx.E, "efd");
                                                   Le_Op    : constant String := (if Uns_B then "cmp_le_u." else "cmp_le_s.");
                                                begin
                                                   Emit_Inst (Ctx.E, Non_Null & " = " & Le_Op & To_String (PT_U) & " " & To_String (Lo_R) & ", " & To_String (Hi_R));
                                                   Emit_Term (Ctx.E, "br " & Non_Null & ", " & L_Chk & ", " & L_Done);
                                                   Emit_Label (Ctx.E, L_Chk);
                                                   Emit_Range_Check (Ctx, To_String (Lo_R), To_String (PT_U), Base_T);
                                                   Emit_Range_Check (Ctx, To_String (Hi_R), To_String (PT_U), Base_T);
                                                   Emit_Term (Ctx.E, "jmp " & L_Done);
                                                   Emit_Label (Ctx.E, L_Done);
                                                end;
                                             end if;
                                             Lo64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (PT_U), Base_T));
                                             Hi64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (PT_U), Base_T));
                                             Have_Dyn_Bounds := True;
                                          end;
                                       elsif Has_Dyn_E and then Has_EI_E and then not EI_E.Fam_Is_Static then
                                          declare
                                             ST_Def : constant TREE :=
                                               (if KIND (SI_N) = DN_SUBTYPE_INDICATION then Get_Name_Defn (D (AS_NAME, SI_N))
                                                else Get_Name_Defn (SI_N));
                                             ST_T   : constant TREE :=
                                               (if not Is_Void_Tree (ST_Def) and then KIND (ST_Def) in CLASS_TYPE_NAME
                                                then Subst_Tree (Ctx, D (SM_TYPE_SPEC, ST_Def)) else CONST_VOID);
                                             PT_U, Lo_R, Hi_R : Unbounded_String;
                                          begin
                                             Emit_Discrete_Range (Ctx, DR, PT_U, Lo_R, Hi_R);
                                             Lo64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (PT_U), ST_T));
                                             Hi64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (PT_U), ST_T));
                                             Have_Dyn_Bounds := True;
                                          end;
                                       end if;
                                    end;
                                 elsif not Is_Void_Tree (DR) and then KIND (DR) in DN_RANGE | DN_RANGE_ATTRIBUTE then
                                    declare
                                       PT_U, Lo_R, Hi_R : Unbounded_String;
                                       DR_T : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, DR));
                                    begin
                                       if Ctx.Enable_Checks or else (Has_Dyn_E and then Has_EI_E and then not EI_E.Fam_Is_Static) then
                                          Emit_Discrete_Range (Ctx, DR, PT_U, Lo_R, Hi_R);
                                          Lo64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (PT_U), DR_T));
                                          Hi64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (PT_U), DR_T));
                                          Have_Dyn_Bounds := True;
                                       end if;
                                    end;
                                 end if;
                                 if Has_Dyn_E and then Has_EI_E then
                                    if EI_E.Is_Family and then not EI_E.Fam_Is_Static and then Have_Dyn_Bounds then
                                       declare
                                          LSym : constant String := To_String (EI_E.Fam_Lo_Sym);
                                          HSym : constant String := To_String (EI_E.Fam_Hi_Sym);
                                          LA   : constant String := Next_Reg (Ctx.E, "efld");
                                          HA   : constant String := Next_Reg (Ctx.E, "efhd");
                                          Ge   : constant String := Next_Reg (Ctx.E, "efge");
                                          Df   : constant String := Next_Reg (Ctx.E, "efdf");
                                          BigD : constant String := Next_Reg (Ctx.E, "efbd");
                                          OvfF : constant String := Next_Reg (Ctx.E, "efov");
                                          P1   : constant String := Next_Reg (Ctx.E, "efp1");
                                          Cnt  : constant String := Next_Reg (Ctx.E, "efct");
                                          Nxt  : constant String := Next_Reg (Ctx.E, "efnx");
                                          BigT : constant String := Next_Reg (Ctx.E, "efbt");
                                       begin
                                          if Length (Loc_EF_Reg) > 0 then
                                             declare
                                                LP_L : constant String := Next_Reg (Ctx.E, "efllp");
                                                HP_L : constant String := Next_Reg (Ctx.E, "eflhp");
                                             begin
                                                Emit_Inst (Ctx.E, LP_L & " = field_ptr @__ada_ef_loc, " & To_String (Loc_EF_Reg) & ", 0");
                                                Emit_Inst (Ctx.E, "store.i64 " & To_String (Lo64_E) & ", " & LP_L & ", align 8");
                                                Emit_Inst (Ctx.E, HP_L & " = field_ptr @__ada_ef_loc, " & To_String (Loc_EF_Reg) & ", 1");
                                                Emit_Inst (Ctx.E, "store.i64 " & To_String (Hi64_E) & ", " & HP_L & ", align 8");
                                             end;
                                          end if;
                                          Add_Global_Decl (Ctx.E, LSym, EF_Link & LSym & " = global i64 = 0, align 8");
                                          Add_Global_Decl (Ctx.E, HSym, EF_Link & HSym & " = global i64 = -1, align 8");
                                          Emit_Inst (Ctx.E, LA & " = addr " & LSym);
                                          Emit_Inst (Ctx.E, "store.i64 " & To_String (Lo64_E) & ", " & LA & ", align 8");
                                          Emit_Inst (Ctx.E, HA & " = addr " & HSym);
                                          Emit_Inst (Ctx.E, "store.i64 " & To_String (Hi64_E) & ", " & HA & ", align 8");
                                          Emit_Inst (Ctx.E, Ge & " = cmp_ge_s.i64 " & To_String (Hi64_E) & ", " & To_String (Lo64_E));
                                          Emit_Inst (Ctx.E, Df & " = sub.i64 " & To_String (Hi64_E) & ", " & To_String (Lo64_E));
                                          Emit_Inst (Ctx.E, BigD & " = cmp_ge_u.i64 " & Df & ", 1048576");
                                          Emit_Inst (Ctx.E, OvfF & " = and.i8 " & Ge & ", " & BigD);
                                          Emit_Check_Fail_If (Ctx, OvfF, Storage_Error_Tag (Ctx));
                                          Emit_Inst (Ctx.E, P1 & " = add.i64 " & Df & ", 1");
                                          Emit_Inst (Ctx.E, Cnt & " = select.i64 " & Ge & ", " & P1 & ", 0");
                                          Emit_Inst (Ctx.E, Nxt & " = add.i64 " & To_String (Cur_Base) & ", " & Cnt);
                                          Emit_Inst (Ctx.E, BigT & " = cmp_gt_u.i64 " & Nxt & ", 1048576");
                                          Emit_Check_Fail_If (Ctx, BigT, Storage_Error_Tag (Ctx));
                                          Cur_Base := To_Unbounded_String (Nxt);
                                       end;
                                    elsif EI_E.Is_Family and then EI_E.Fam_Is_Static then
                                       declare
                                          Sz_S : constant Long_Long_Integer :=
                                            (if EI_E.Fam_Hi >= EI_E.Fam_Lo then Long_Long_Integer (EI_E.Fam_Hi - EI_E.Fam_Lo + 1) else 0);
                                          Nxt  : constant String := Next_Reg (Ctx.E, "efnx");
                                       begin
                                          if Sz_S > 0 then
                                             Emit_Inst (Ctx.E, Nxt & " = add.i64 " & To_String (Cur_Base) & ", " & Img (Sz_S));
                                             Cur_Base := To_Unbounded_String (Nxt);
                                          end if;
                                       end;
                                    else
                                       declare
                                          Nxt : constant String := Next_Reg (Ctx.E, "efnx");
                                       begin
                                          Emit_Inst (Ctx.E, Nxt & " = add.i64 " & To_String (Cur_Base) & ", 1");
                                          Cur_Base := To_Unbounded_String (Nxt);
                                       end;
                                    end if;
                                 end if;
                              end;
                           end if;
                        end loop;
                        if Has_Dyn_E and then Ctx.Tasks.Contains (TK_E) then
                           declare
                              TI_E  : Task_Info := Ctx.Tasks.Element (TK_E);
                              NSym  : constant String := To_String (TI_E.Dyn_Entries_Sym);
                              Tot32 : constant String := Emit_Int_Convert (Ctx, To_String (Cur_Base), "i64", "i32");
                              Gt0   : constant String := Next_Reg (Ctx.E, "efg0");
                              Tot   : constant String := Next_Reg (Ctx.E, "eftt");
                              NA    : constant String := Next_Reg (Ctx.E, "efna");
                           begin
                              Emit_Inst (Ctx.E, Gt0 & " = cmp_gt_s.i32 " & Tot32 & ", 0");
                              Emit_Inst (Ctx.E, Tot & " = select.i32 " & Gt0 & ", " & Tot32 & ", 1");
                              if Is_Local_EF then
                                 declare
                                    Loc_N : constant String := Next_Reg (Ctx.E, "efnloc");
                                    MK_N  : constant Unsigned_32 := Inst_Tagged_Key (TK_E, To_String (Ctx.Gen_Inst_Tag) & "_efn");
                                    Cap_N : Natural := 0;
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Loc_N & " = alloca i32, align 4");
                                    if Ctx.Vars.Contains (MK_N) and then Ctx.Vars.Element (MK_N).Owner_Subp = Ctx.Cur_Subp_Key then
                                       Cap_N := Ctx.Vars.Element (MK_N).Captured_Slot;
                                    end if;
                                    Maybe_Spill_To_Frame (Ctx, Cap_N, Loc_N);
                                    Emit_Inst (Ctx.E, "store.i32 " & Tot & ", " & Loc_N & ", align 4");
                                    TI_E.Dyn_Is_Local  := True;
                                    TI_E.Dyn_Owner     := Ctx.Cur_Subp_Key;
                                    TI_E.Dyn_Cap_Slot  := Cap_N;
                                    TI_E.Dyn_Local_Reg := To_Unbounded_String (Loc_N);
                                    Ctx.Tasks.Replace (TK_E, TI_E);
                                 end;
                              end if;
                              if NSym'Length > 0 then
                                 Add_Global_Decl (Ctx.E, NSym, EF_Link & NSym & " = global i32 = 1, align 4");
                                 Emit_Inst (Ctx.E, NA & " = addr " & NSym);
                                 Emit_Inst (Ctx.E, "store.i32 " & Tot & ", " & NA & ", align 4");
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
               -- Single anonymous task object (`task T is ... end T;`): allocate and create task handle
               declare
                  Src : constant TREE := D (AS_SOURCE_NAME, Item);
               begin
                  if not Is_Void_Tree (Src) and then KIND (Src) = DN_VARIABLE_ID then
                     declare
                        Can_Id : constant TREE := Canonical_Def (Src);
                        Key    : constant Unsigned_32 := Tree_Key (Can_Id);
                        TS     : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Src));
                        VInfo  : Var_Info;
                        TH     : constant String := Emit_Create_Task_Handle (Ctx, TS, Activate_Now => False);
                     begin
                        if Is_Global then
                           declare
                              Is_Gb_TH : constant Boolean :=
                                Length (Ctx.Gen_Export_Pfx) > 0 and then not Is_Library_Level (Can_Id);
                              Do_Exp_T : constant Boolean :=
                                Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id) or else Is_Gb_TH;
                              GSym     : constant String :=
                                (if Is_Gb_TH then "@ada_gb__" & To_String (Ctx.Gen_Export_Pfx) & Qualified_Ada_Name (Can_Id)
                                 elsif Do_Exp_T then "@ada_g__" & Qualified_Ada_Name (Can_Id)
                                 else "@ada_g__" & Qualified_Ada_Name (Can_Id) & "_" & Tree_Key_Str (Can_Id) & To_String (Ctx.Gen_Inst_Tag));
                              Link     : constant String := (if Do_Exp_T then "export " else "");
                              Stor_TH  : constant String :=
                                (if not Is_Library_Level (Can_Id)
                                   and then (Ctx.Cur_Subp_Key /= 0 or else Ctx.In_Subunit or else Is_Task_Body_Local (Can_Id))
                                 then "tls " else "global ");
                              GA       : constant String := Next_Reg (Ctx.E, "tga");
                           begin
                              Add_Global_Decl (Ctx.E, GSym, Link & GSym & " = " & Stor_TH & "ptr = zeroinit, align 8");
                              Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                              -- H21: Save & restore local single-task handle across recursive subunit parents!
                              if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id) then
                                 declare
                                    Sav_H : constant String := Next_Reg (Ctx.E, "thsv");
                                    Flg_H : constant String := Next_Reg (Ctx.E, "thfl");
                                    Old_H : constant String := Next_Reg (Ctx.E, "thov");
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Sav_H & " = alloca ptr, align 8");
                                    Emit_Entry_Alloca (Ctx.E, Flg_H & " = alloca i8, align 1");
                                    Emit_Entry_Alloca (Ctx.E, "store.i8 0, " & Flg_H & ", align 1");
                                    Emit_Inst (Ctx.E, Old_H & " = load.ptr " & GA & ", align 8");
                                    Emit_Inst (Ctx.E, "store.ptr " & Old_H & ", " & Sav_H & ", align 8");
                                    Emit_Inst (Ctx.E, "store.i8 1, " & Flg_H & ", align 1");
                                    Ctx.Stub_Restores.Append
                                      ((Ptr_Reg   => To_Unbounded_String (GSym),
                                        Loc_Reg   => To_Unbounded_String (Sav_H),
                                        Pir_Type  => To_Unbounded_String ("ptr"),
                                        Align     => 8,
                                        Ada_Type  => CONST_VOID,
                                        Byte_Size => 0,
                                        Flag_Reg  => To_Unbounded_String (Flg_H)));
                                 end;
                              end if;
                              Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & GA & ", align 8");
                              VInfo.Kind       := VK_Global;
                              VInfo.Pir_Name   := To_Unbounded_String (GSym);
                              VInfo.Pir_Type   := To_Unbounded_String ("ptr");
                              VInfo.Ada_Type   := TS;
                              VInfo.Align      := 8;
                              if Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id) then
                                 VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                                 if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                                    VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                                 end if;
                                 Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, GA);
                              else
                                 VInfo.Owner_Subp := 0;
                              end if;
                              Ctx.Vars.Include (Key, VInfo);
                           end;
                        else
                           declare
                              Reg : constant String := Next_Reg (Ctx.E, "t_" & Sanitize_Ident (Sym_Name (Src)) & "_");
                           begin
                              Emit_Entry_Alloca (Ctx.E, Reg & " = alloca ptr, align 8");
                              Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & Reg & ", align 8");
                              VInfo.Kind       := VK_Local_Alloca;
                              VInfo.Pir_Name   := To_Unbounded_String (Reg);
                              VInfo.Pir_Type   := To_Unbounded_String ("ptr");
                              VInfo.Ada_Type   := TS;
                              VInfo.Align      := 8;
                              VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                              if Ctx.Vars.Contains (Key) and then Ctx.Vars.Element (Key).Owner_Subp = Ctx.Cur_Subp_Key then
                                 VInfo.Captured_Slot := Ctx.Vars.Element (Key).Captured_Slot;
                              end if;
                              Ctx.Vars.Include (Key, VInfo);
                              Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Reg);
                           end;
                        end if;
                     end;
                  end if;
               end;

            when DN_TASK_BODY =>
               declare
                  TB_Id : constant TREE := D (AS_SOURCE_NAME, Item);
                  TS    : constant TREE := (if not Is_Void_Tree (TB_Id) then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TB_Id)) else CONST_VOID);
                  Did_Set : Boolean := False;
               begin
                  if not Is_Void_Tree (TS) and then Ctx.Tasks.Contains (Tree_Key (TS)) then
                     declare
                        TI : constant Task_Info := Ctx.Tasks.Element (Tree_Key (TS));
                     begin
                        if Length (TI.Elab_Flag) > 0 then
                           if TI.Elab_Is_Local then
                              if TI.Elab_Owner = Ctx.Cur_Subp_Key then
                                 Emit_Inst (Ctx.E, "store.i8 1, " & To_String (TI.Elab_Flag) & ", align 1");
                              end if;
                              if Length (TI.Elab_Fallback) > 0 then
                                 declare
                                    GA : constant String := Next_Reg (Ctx.E, "te1");
                                 begin
                                    Emit_Inst (Ctx.E, GA & " = addr " & To_String (TI.Elab_Fallback));
                                    Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                                 end;
                              end if;
                              Did_Set := True;
                           else
                              declare
                                 GA : constant String := Next_Reg (Ctx.E, "te1");
                              begin
                                 Emit_Inst (Ctx.E, GA & " = addr " & To_String (TI.Elab_Flag));
                                 Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                                 Did_Set := True;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
                  if not Did_Set and then Ctx.Enable_Checks
                    and then not Is_Void_Tree (TB_Id)
                    and then (Is_Library_Level (TB_Id) or else Ctx.In_Subunit)
                  then
                     declare
                        GSym : constant String := "@ada_telab__" & Qualified_Ada_Name (TB_Id);
                        GA   : constant String := Next_Reg (Ctx.E, "te1");
                        SK   : constant String := (if Is_Library_Level (TB_Id) then "global " else "tls ");
                     begin
                        Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = " & SK & "i8, align 1");
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                     end;
                  end if;
               end;
               Emit_Task_Body (Ctx, Item);

            when DN_SUBPROGRAM_BODY =>
               declare
                  SID : constant TREE := Canonical_Def (Subst_Tree (Ctx, Canonical_Def (D (AS_SOURCE_NAME, Item))));
                  Bdy : constant TREE := D (AS_BODY, Item);
               begin
                  if KIND (SID) = DN_GENERIC_ID then
                     Emit_Mark_Generic_Body_Elab (Ctx, SID);
                  else
                     declare
                        SK : constant Unsigned_32 := Tree_Key (SID);
                     begin
                        if not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB
                          and then not Is_Gen_Subunit_Stub (Ctx, Item)
                          and then Length (Ctx.Gen_Inst_Tag) = 0
                        then
                           -- Export & mark separate subunit subprogram elaboration flag (03_9_elab_04, PKG-004, 10_3_5_02).
                           -- If the spec was already elaborated in an enclosing parent CU (ca1105b, ca2004a),
                           -- that parent CU already exported the flag, so declare it extern here.
                           declare
                              Raw_SN : constant TREE := D (AS_SOURCE_NAME, Item);
                              Spec_In_Parent : constant Boolean :=
                                Ctx.In_Subunit and then Raw_SN /= SID
                                and then not Is_In_Lib_Pkg_Spec (SID)
                                and then (not Ctx.Subps.Contains (SK)
                                          or else Length (Ctx.Subps.Element (SK).Elab_Flag) = 0);
                           begin
                              Pre_Register_Subp (Ctx, SID, D (AS_HEADER, Item), Ctx.Cur_Subp_Key, Is_Subunit => True);
                              declare
                                 SI_S   : Subp_Info := Ctx.Subps.Element (SK);
                                 Pir_S  : constant String := To_String (SI_S.Pir_Name);
                                 Pir_No : constant String :=
                                   (if Pir_S'Length > 1 and then Pir_S (Pir_S'First) = '@'
                                    then Pir_S (Pir_S'First + 1 .. Pir_S'Last) else Pir_S);
                                 GSym   : constant String := "@ada_selab_" & Pir_No;
                                 SK_S   : constant String := (if Is_Library_Level (SID) then "global " else "tls ");
                              begin
                                 if Spec_In_Parent then
                                    Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = " & SK_S & "i8, align 1");
                                 else
                                    Add_Global_Decl (Ctx.E, GSym, "export " & GSym & " = " & SK_S & "i8 = 0, align 1");
                                 end if;
                                 SI_S.Elab_Flag     := To_Unbounded_String (GSym);
                                 SI_S.Elab_Is_Local := False;
                                 Ctx.Subps.Replace (SK, SI_S);
                              end;
                           end;
                        elsif Ctx.Enable_Checks
                          and then not Is_Void_Tree (Bdy) and then KIND (Bdy) /= DN_STUB
                          and then (Ctx.In_Lib_Pkg_Body
                                    or else (Ctx.In_Subunit and then Ctx.Cur_Subp_Key = 0
                                             and then Length (Ctx.Gen_Inst_Tag) = 0))
                        then
                           Pre_Register_Subp (Ctx, SID, D (AS_HEADER, Item), Ctx.Cur_Subp_Key,
                             Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
                           declare
                              SI : Subp_Info := Ctx.Subps.Element (SK);
                           begin
                              if Length (SI.Elab_Flag) = 0 then
                                 if Ctx.In_Subunit then
                                    declare
                                       Raw_SN : constant TREE := D (AS_SOURCE_NAME, Item);
                                       Spec_In_Parent : constant Boolean :=
                                         Raw_SN /= SID and then not Is_In_Lib_Pkg_Spec (SID);
                                       Pir_S  : constant String := To_String (SI.Pir_Name);
                                       Pir_No : constant String :=
                                         (if Pir_S'Length > 1 and then Pir_S (Pir_S'First) = '@'
                                          then Pir_S (Pir_S'First + 1 .. Pir_S'Last) else Pir_S);
                                       GSym   : constant String := "@ada_selab_" & Pir_No;
                                       SK_S   : constant String := (if Is_Library_Level (SID) then "global " else "tls ");
                                    begin
                                       if Spec_In_Parent then
                                          Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = " & SK_S & "i8, align 1");
                                       else
                                          Add_Global_Decl (Ctx.E, GSym, GSym & " = " & SK_S & "i8 = 0, align 1");
                                       end if;
                                       SI.Elab_Flag     := To_Unbounded_String (GSym);
                                       SI.Elab_Is_Local := False;
                                       Ctx.Subps.Replace (SK, SI);
                                    end;
                                 else
                                    declare
                                       GSym : constant String := "@ada_selab_" & Tree_Key_Str (SID) & To_String (Ctx.Gen_Inst_Tag);
                                    begin
                                       Add_Global_Decl (Ctx.E, GSym, GSym & " = global i8 = 0, align 1");
                                       SI.Elab_Flag := To_Unbounded_String (GSym);
                                       Ctx.Subps.Replace (SK, SI);
                                    end;
                                 end if;
                              end if;
                           end;
                        end if;
                        if Ctx.Subps.Contains (SK) and then Length (Ctx.Subps.Element (SK).Elab_Flag) > 0 then
                           declare
                              SI_E : constant Subp_Info := Ctx.Subps.Element (SK);
                              GA   : constant String := Next_Reg (Ctx.E, "se1");
                           begin
                              if SI_E.Elab_Is_Local and then SI_E.Elab_Owner = Ctx.Cur_Subp_Key
                                and then Length (SI_E.Elab_Local_Ptr) > 0
                              then
                                 Emit_Inst (Ctx.E, "store.i8 1, " & To_String (SI_E.Elab_Local_Ptr) & ", align 1");
                              end if;
                              Emit_Inst (Ctx.E, GA & " = addr " & To_String (SI_E.Elab_Flag));
                              Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                           end;
                        end if;
                     end;
                     Emit_Subprogram_Body (Ctx, Item, Is_Exported => Export_All,
                       Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
                  end if;
               end;

            when others =>
               null;
         end case;
      end loop;
   end Emit_Decl_Items;

end Cg_Stmt.Decls;
