-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr; use Cg_Expr;
with Cg_Expr_Checks;
with Cg_Expr_Composite;
with Cg_Expr_Scalar;
with Lib_Binder;

package body Cg_Stmt_Decls is

   -- True iff Id is declared in the package spec (visible or private part) of a library package
   -- (including inside nested package specs declared in that library package spec).
   -- Such library package specs are compiled with Ctx.Has_Stubs = False and do NOT export @ada_selab_<Pir_No>.
   function Is_In_Lib_Pkg_Spec (Id : TREE) return Boolean is
      Child : TREE := Canonical_Def (Id);
      Reg   : TREE;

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
            if (KIND (It) = DN_SUBPROG_ENTRY_DECL or else KIND (It) = DN_PACKAGE_DECL)
              and then Canonical_Def (D (AS_SOURCE_NAME, It)) = Target
            then
               return True;
            end if;
         end loop;
         return False;
      end Decl_List_Has_Id;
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

   -- Shared helper (LRM 3.6(9)): elaborate array component subtype indication against its subtype mark
   procedure Emit_Array_Comp_Elab_Check
     (Ctx    : Context;
      TD_N   : TREE;
      Arr_TS : TREE)
   is
      Comp_SI : TREE;
      BT_Arr  : constant TREE := Subst_Base_Type (Ctx, Arr_TS);
   begin
      if Is_Void_Tree (TD_N)
        or else (KIND (TD_N) /= DN_CONSTRAINED_ARRAY_DEF and then KIND (TD_N) /= DN_UNCONSTRAINED_ARRAY_DEF)
        or else Is_Void_Tree (BT_Arr) or else KIND (BT_Arr) /= DN_ARRAY
      then
         return;
      end if;
      Comp_SI := D (AS_SUBTYPE_INDICATION, TD_N);
      if not Is_Void_Tree (Comp_SI) and then KIND (Comp_SI) = DN_SUBTYPE_INDICATION
        and then not Is_Void_Tree (D (AS_CONSTRAINT, Comp_SI))
      then
         declare
            CMark_Def : TREE := CONST_VOID;
            CMark_T   : TREE := CONST_VOID;
            CReal_C   : constant Boolean :=
              (KIND (D (AS_CONSTRAINT, Comp_SI)) = DN_FLOAT_CONSTRAINT
               or else KIND (D (AS_CONSTRAINT, Comp_SI)) = DN_FIXED_CONSTRAINT);
         begin
            if not Is_Void_Tree (D (AS_NAME, Comp_SI)) then
               CMark_Def := Get_Name_Defn (D (AS_NAME, Comp_SI));
            end if;
            if not Is_Void_Tree (CMark_Def) and then KIND (CMark_Def) in CLASS_TYPE_NAME then
               CMark_T := D (SM_TYPE_SPEC, CMark_Def);
            end if;
            Emit_Type_Elab_Checks (Ctx, D (SM_COMP_TYPE, BT_Arr),
              Mark_Type => CMark_T, Has_Real_Constraint => CReal_C);
         end;
      end if;
   end Emit_Array_Comp_Elab_Check;

   procedure Eval_Dyn_Array_Bounds
     (Ctx    : Context;
      Ada_T  : TREE;
      Decl   : TREE;
      Firsts : out Str_Array_4;
      Lasts  : out Str_Array_4;
      NDims  : out Natural)
   is
      Sub_S : constant TREE := D (SM_INDEX_SUBTYPE_S, Resolve_Type_Spec (Ada_T));
      IL    : SEQ_TYPE := LIST (Sub_S);
      TD_N  : constant TREE := D (AS_TYPE_DEF, Decl);
      DR_L  : SEQ_TYPE := MAKE;
      Idx_T, DR_N : TREE;
      Dim : Natural := 0;
   begin
      if not Is_Void_Tree (TD_N)
        and then (KIND (TD_N) = DN_SUBTYPE_INDICATION or else KIND (TD_N) = DN_CONSTRAINED_ARRAY_DEF)
        and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_N))
        and then KIND (D (AS_CONSTRAINT, TD_N)) = DN_INDEX_CONSTRAINT
      then
         DR_L := LIST (D (AS_DISCRETE_RANGE_S, D (AS_CONSTRAINT, TD_N)));
      end if;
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
            Found_SR   : Boolean := False;
            Use_Attr   : Boolean := False;
         begin
            if not Is_Void_Tree (DR_N) and then KIND (DR_N) = DN_RANGE_ATTRIBUTE then
               Try_Lookup_Saved_Range (Ctx, Idx_T, Dummy_SR, Found_SR);
               Use_Attr := not Found_SR;
            end if;
            if Use_Attr then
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
     (Ctx      : Context;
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
            Emit_Constrained_Array_Slide_Copy
              (Ctx, Data_Ptr, Ada_T, TI, Init_Exp,
               Use_Base_T => True, Has_Bounds => True, Firsts => Firsts, Lasts => Lasts, ND_In => ND, No_Alias => True);
         else
            Emit_Init_Composite (Ctx, Data_Ptr, Ada_T, Init_Exp, Firsts, Lasts, No_Alias => True);
         end if;
      elsif Elem_Needs_Default_Init (Ctx, TI.Elem_Type, ETI) then
         Emit_Default_Init_Array_Loop (Ctx, Data_Ptr, Tot64, TI.Elem_Type, ETI, Activate_Tasks => False);
      end if;
   end Emit_Init_Dyn_Array_Elements;

   procedure Register_Nested_Generic_Body
     (Ctx       : Context;
      Orig_Id   : TREE;
      Subst_Id  : TREE;
      Body_Node : TREE)
   is
      GK : constant Unsigned_32 := Tree_Key (Subst_Id);
   begin
      Register_Generic_Body_Node (Ctx, Subst_Id, Body_Node);
      if not Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
         declare
            Cur_T : constant String := To_String (Ctx.Gen_Inst_Tag);

            procedure Save_Subst (EK : Unsigned_64) is
               Snap : Gen_Env_Snapshot;
            begin
               if Gen_Env_Maps.Contains (Ctx.Gen_Envs, EK) then
                  Snap := Gen_Env_Maps.Element (Ctx.Gen_Envs, EK);
               end if;
               Tree_Maps.Copy_Map (Snap.Subst, Ctx.Generic_Subst);
               Gen_Env_Maps.Include (Ctx.Gen_Envs, EK, Snap);
            end Save_Subst;
         begin
            Save_Subst (Gen_Env_Key (Cur_T, GK));
            if Subst_Id /= Orig_Id and then Cur_T'Length > 0 then
               Save_Subst (Gen_Env_Key ("", GK));
            end if;
         end;
      end if;
      if Ctx.In_Gen_Body then
         Nested_Gen_Vecs.Append (Ctx.Gen_Body_Nested_Gens, (Gen_Key => GK, Is_Spec => (Subst_Id /= Orig_Id)));
      end if;
   end Register_Nested_Generic_Body;

   procedure Emit_Mark_Generic_Body_Elab (Ctx : Context; GID : TREE) is
      GK : constant Unsigned_32 := Tree_Key (GID);
   begin
      if Gen_Elab_Maps.Contains (Ctx.Gen_Elabs, GK) then
         declare
            GE : constant Gen_Elab_Info := Gen_Elab_Maps.Element (Ctx.Gen_Elabs, GK);
         begin
            if GE.Owner_Subp /= 0 and then GE.Owner_Subp = Ctx.Cur_Subp_Key and then Length (GE.Local_Ptr) > 0 then
               Emit_Inst (Ctx.E, "store.i8 1, " & To_String (GE.Local_Ptr) & ", align 1");
            end if;
            if Length (GE.Flag_Sym) > 0 then
               declare
                  GA : constant String := Next_Reg (Ctx.E, "ge1");
               begin
                  Emit_Inst (Ctx.E, GA & " = addr " & To_String (GE.Flag_Sym));
                  Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
               end;
            end if;
         end;
      elsif Ctx.Enable_Checks and then Is_Library_Level (GID) then
         declare
            GSym : constant String := "@ada_gelab__" & Qualified_Ada_Name (GID);
            GA   : constant String := Next_Reg (Ctx.E, "ge1");
         begin
            Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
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
            Add_Global_Decl (Ctx.E, PSym, Format_Extern_Data (PSym, "i8", 1));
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
     (Ctx                 : Context;
      Ptr                 : String;
      Ada_T               : TREE;
      TI                  : Type_Info;
      Init_Exp            : TREE;
      Is_Const            : Boolean;
      Default_Task_Only   : Boolean := False;
      Zero_Init_Access    : Boolean := False;
      No_Alias            : Boolean := True;
      Allow_Stack_Dyn_Arr : Boolean := False)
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
                    Ada_T, DP, Check_Range => True, Src_Exp => Init_Exp);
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
                     or else Is_Named_No_Others_Agg (Init_Exp, Max_Int (1, Min_Int (TI.NDims, Max_Array_Dims))))
         then
            Emit_Constrained_Array_Slide_Copy (Ctx, Ptr, Ada_T, TI, Init_Exp, No_Alias => No_Alias);
         else
            Emit_Init_Composite (Ctx, Ptr, Ada_T, Init_Exp, No_Alias => No_Alias);
            if TI.Kind = TK_Record then
               Emit_Discriminant_Check (Ctx, Ptr, Ada_T, Is_Access => False);
            end if;
         end if;
      elsif Default_Task_Only then
         if Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T)) then
            Emit_Default_Init (Ctx, Ptr, Ada_T);
         end if;
      elsif Zero_Init_Access and then Is_Access_Type (Subst_Resolve_Type (Ctx, Ada_T)) then
         Emit_Inst (Ctx.E, "store.ptr 0, " & Ptr & ", align " & Al_Ptr (Ctx));
      elsif not Is_Const
        and then (TI.Kind = TK_Record or else Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T))
                  or else (TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic))
      then
         Emit_Default_Init (Ctx, Ptr, Ada_T, Allow_Stack_Dyn_Arr => Allow_Stack_Dyn_Arr);
      end if;
   end Emit_Init_Object_At_Ptr;

   -- Shared helper (LRM 3.6.1, c35003b): verify discrete subtype mark compatibility
   -- against already-saved dynamic index bounds in canonical signed i64 without re-evaluation.
   procedure Emit_Saved_Discrete_Subtype_Check
     (Ctx    : Context;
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
     (Ctx              : Context;
      IC_Host          : TREE;
      Arr_TS           : TREE;
      Eval_Plain_Range : Boolean)
   is
   begin
      if Is_Void_Tree (IC_Host)
        or else (KIND (IC_Host) /= DN_CONSTRAINED_ARRAY_DEF and then KIND (IC_Host) /= DN_SUBTYPE_INDICATION)
        or else Is_Void_Tree (D (AS_CONSTRAINT, IC_Host))
        or else KIND (D (AS_CONSTRAINT, IC_Host)) /= DN_INDEX_CONSTRAINT
        or else Is_Void_Tree (D (AS_DISCRETE_RANGE_S, D (AS_CONSTRAINT, IC_Host)))
      then
         return;
      end if;
      declare
         DSL   : SEQ_TYPE := LIST (D (AS_DISCRETE_RANGE_S, D (AS_CONSTRAINT, IC_Host)));
         Idx_L : SEQ_TYPE := MAKE;
         DSI, Idx_Sub : TREE;
         PT_U, Lo_U, Hi_U : Unbounded_String;
         pragma Warnings (Off, PT_U); pragma Warnings (Off, Lo_U); pragma Warnings (Off, Hi_U);
      begin
         if not Is_Void_Tree (Arr_TS) and then KIND (Arr_TS) = DN_CONSTRAINED_ARRAY
           and then not Is_Void_Tree (D (SM_INDEX_SUBTYPE_S, Arr_TS))
         then
            Idx_L := LIST (D (SM_INDEX_SUBTYPE_S, Arr_TS));
         end if;
         while not IS_EMPTY (DSL) loop
            POP (DSL, DSI);
            if not IS_EMPTY (Idx_L) then
               POP (Idx_L, Idx_Sub);
            else
               Idx_Sub := CONST_VOID;
            end if;
            declare
               SR     : Saved_Range_Info;
               Has_SR : Boolean;
            begin
               Try_Lookup_Saved_Range (Ctx, Idx_Sub, SR, Has_SR);
               if Has_SR then
                  if KIND (DSI) = DN_DISCRETE_SUBTYPE then
                     declare
                        Sub_I : constant TREE := D (AS_SUBTYPE_INDICATION, DSI);
                        Con_I : TREE := CONST_VOID;
                        TM_I  : TREE := CONST_VOID;
                     begin
                        if not Is_Void_Tree (Sub_I) then
                           Con_I := D (AS_CONSTRAINT, Sub_I);
                           TM_I  := Get_Name_Defn (D (AS_NAME, Sub_I));
                        end if;
                        if not Is_Void_Tree (Con_I) and then not Is_Void_Tree (TM_I) and then KIND (TM_I) in CLASS_TYPE_NAME then
                           Emit_Saved_Discrete_Subtype_Check
                             (Ctx, SR, Idx_Sub, Subst_Tree (Ctx, D (SM_TYPE_SPEC, TM_I)));
                        end if;
                     end;
                  end if;
               elsif Eval_Plain_Range or else (KIND (DSI) = DN_DISCRETE_SUBTYPE or else KIND (DSI) = DN_RANGE_ATTRIBUTE) then
                  Emit_Discrete_Range (Ctx, DSI, PT_U, Lo_U, Hi_U);
               end if;
            end;
         end loop;
      end;
   end Emit_Index_Constraint_Elab_Checks;

   -- =========================================================================
   -- Variable / Constant / Object Declarations (Decomposed by Storage Kind)
   -- =========================================================================

   procedure Elab_Object_Subtype_Constraint
     (Ctx        : Context;
      Decl       : TREE;
      Can_Id     : TREE;
      Ada_T      : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      TD_N : constant TREE := D (AS_TYPE_DEF, Decl);
      RT_O : constant TREE := Resolve_Type_Spec (Ada_T);
   begin
      if not Ctx.Enable_Checks
        or else Is_Void_Tree (TD_N)
        or else not ((KIND (TD_N) = DN_SUBTYPE_INDICATION and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_N)))
                     or else KIND (TD_N) = DN_CONSTRAINED_ARRAY_DEF)
        or else Is_Void_Tree (RT_O)
        or else (KIND (RT_O) /= DN_CONSTRAINED_ACCESS and then KIND (RT_O) /= DN_CONSTRAINED_RECORD and then KIND (RT_O) /= DN_CONSTRAINED_ARRAY and then KIND (RT_O) /= DN_INTEGER
          and then KIND (RT_O) /= DN_ENUMERATION and then KIND (RT_O) /= DN_FLOAT and then KIND (RT_O) /= DN_FIXED)
      then
         return;
      end if;

      Cg_Expr_Checks.Exclude_Type_Constraints (Ctx, RT_O, Anon_Only => True);
      if KIND (RT_O) = DN_CONSTRAINED_ARRAY
        and then KIND (TD_N) = DN_CONSTRAINED_ARRAY_DEF
        and then not Is_Void_Tree (D (AS_SUBTYPE_INDICATION, TD_N))
        and then not Is_Void_Tree (D (AS_CONSTRAINT, D (AS_SUBTYPE_INDICATION, TD_N)))
      then
         declare
            RTI_O : constant Type_Info := Get_Type_Info (Ctx, RT_O);
            ET_O  : constant TREE := Subst_Resolve_Type (Ctx, RTI_O.Elem_Type);
         begin
            if not Is_Void_Tree (ET_O) and then not Cg_Expr_Checks.Is_Named_Subtype_Node (Ctx, ET_O) then
               Cg_Expr_Checks.Exclude_Type_Constraints (Ctx, ET_O, Anon_Only => True);
            end if;
         end;
      end if;

      declare
         Mark_T : TREE := CONST_VOID;
         Has_Real_C : constant Boolean :=
           KIND (TD_N) = DN_SUBTYPE_INDICATION
           and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_N))
           and then (KIND (D (AS_CONSTRAINT, TD_N)) = DN_FLOAT_CONSTRAINT or else KIND (D (AS_CONSTRAINT, TD_N)) = DN_FIXED_CONSTRAINT);
      begin
         if KIND (TD_N) = DN_SUBTYPE_INDICATION
           and then not Is_Void_Tree (D (AS_NAME, TD_N))
           and then not Is_Void_Tree (Get_Name_Defn (D (AS_NAME, TD_N)))
           and then KIND (Get_Name_Defn (D (AS_NAME, TD_N))) in CLASS_TYPE_NAME
         then
            Mark_T := D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, TD_N)));
         end if;
         Emit_Type_Elab_Checks (Ctx, RT_O, Mark_Type => Mark_T, Has_Real_Constraint => Has_Real_C);
         Emit_Array_Comp_Elab_Check (Ctx, TD_N, RT_O);
         -- P3-3.13 + Unified per-object frozen ranges/discs (multi-id, nested capture, cross-CU export)
         Save_Obj_Per_Var_Constraints (Ctx, Can_Id, RT_O, Is_Global => Is_Global, Export_All => Export_All);
      end;
      -- LRM 3.6.1 & 4.1.4 (c35003a/b, c36104a/b, c36105b, c41401a, P3-3.13):
      -- Check discrete subtype mark compatibility without re-evaluating dynamic index bounds!
      Emit_Index_Constraint_Elab_Checks (Ctx, TD_N, RT_O, Eval_Plain_Range => False);
   end Elab_Object_Subtype_Constraint;

   procedure Emit_Address_Clause_Object
     (Ctx        : Context;
      Decl       : TREE;
      VID        : TREE;
      Can_Id     : TREE;
      Key        : Unsigned_32;
      Ada_T      : TREE;
      TI         : Type_Info;
      Addr_Exp   : TREE;
      Init_Exp   : TREE;
      Is_Const   : Boolean;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Defer_Addr : Boolean;
      PtrR       : Unbounded_String;
      VInfo      : Var_Info;
      Is_Dyn_Arr : constant Boolean :=
        TI.Kind = TK_Unconstrained_Array
        or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic);

      function Has_Unbound_Var (N : TREE; Depth : Natural := 0) return Boolean is
      begin
         if Is_Void_Tree (N) or else Depth > 24 then return False; end if;
         case KIND (N) is
            when DN_USED_OBJECT_ID =>
               declare
                  D_N : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, N)));
               begin
                  if not Is_Void_Tree (D_N) and then (KIND (D_N) = DN_VARIABLE_ID or else KIND (D_N) = DN_CONSTANT_ID)
                    and then D (XD_REGION, D_N) = D (XD_REGION, Can_Id)
                    and then not Var_Maps.Contains (Ctx.Vars, Tree_Key (D_N))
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
                  GS : TREE := PS;
               begin
                  if Is_Void_Tree (GS) then
                     GS := D (AS_GENERAL_ASSOC_S, N);
                  end if;
                  if not Is_Void_Tree (GS) then
                     declare
                        L : SEQ_TYPE := LIST (GS);
                        E : TREE;
                     begin
                        while not IS_EMPTY (L) loop
                           POP (L, E);
                           if (KIND (E) = DN_ASSOC or else KIND (E) = DN_NAMED) then E := D (AS_EXP, E); end if;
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
   begin
      Defer_Addr := Has_Unbound_Var (Addr_Exp);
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
      VInfo.Pir_Type := TI.Pir_Type;
      VInfo.Ada_Type := Ada_T;
      VInfo.Align    := TI.Align;
      if Is_Dyn_Arr then
         declare
            Firsts, Lasts : Str_Array_4;
            ND            : Natural := 1;
         begin
            if TI.Kind = TK_Constrained_Array then
               Eval_Dyn_Array_Bounds (Ctx, Ada_T, Decl, Firsts, Lasts, ND);
            else
               ND := Max_Int (1, Min_Int (TI.NDims, Max_Array_Dims));
               for D_I in 1 .. ND loop
                  Firsts (D_I) := To_Unbounded_String ("1");
                  Lasts (D_I)  := To_Unbounded_String ("0");
               end loop;
            end if;
            VInfo.Kind       := VK_Dyn_Array;
            VInfo.Pir_Name   := PtrR;
            VInfo.Pir_Type   := To_Unbounded_String ("ptr");
            VInfo.NDims      := ND;
            VInfo.First_Regs := Firsts;
            VInfo.Last_Regs  := Lasts;
            if Is_Global then
               declare
                  Sym, Link : Unbounded_String;
                  GA        : constant String := Next_Reg (Ctx.E, "adga");
               begin
                  Resolve_Global_Object_Sym (Ctx, Can_Id, Is_Global, Export_All, Sym, Link);
                  Add_Global_Decl (Ctx.E, To_String (Sym),
                    Format_Data_Zero (To_String (Link), To_String (Sym), "@__ada_arr_desc", Target_Arr_Desc_Align (Ctx)));
                  if not Defer_Addr then
                     Emit_Inst (Ctx.E, GA & " = addr " & To_String (Sym));
                     Emit_Store_Arr_Desc (Ctx, GA, To_String (PtrR), Firsts, Lasts, ND);
                  end if;
                  VInfo.Desc_Global := Sym;
                  VInfo.Has_Desc    := True;
                  VInfo.Owner_Subp  := 0;
                  Var_Maps.Include (Ctx.Vars, Key, VInfo);
               end;
            else
               VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
               VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
               if Defer_Addr then
                  declare
                     Slot : constant String := Next_Reg (Ctx.E, "aptr_" & Sanitize_Ident (Sym_Name (VID)) & "_");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Slot & " = alloca @__ada_arr_desc, align " & Al_Arr_Desc (Ctx));
                     VInfo.Desc_Global := To_Unbounded_String (Slot);
                     VInfo.Has_Desc    := True;
                     Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Slot);
                  end;
               else
                  Maybe_Spill_Arr_Desc_To_Frame (Ctx, VInfo.Captured_Slot, To_String (PtrR), Firsts, Lasts, ND, VInfo.Has_Desc);
               end if;
               Var_Maps.Include (Ctx.Vars, Key, VInfo);
            end if;
         end;
      elsif Is_Global then
         declare
            Do_Exp : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id);
            GSym   : constant String :=
              Sel_Str (Do_Exp,
                "@ada_aptr__" & Qualified_Ada_Name (Can_Id),
                "@ada_aptr__" & Qualified_Ada_Name (Can_Id) & "_" & Tree_Key_Str (Can_Id) & To_String (Ctx.Gen_Inst_Tag));
            Link   : constant String := A83_Strings.Sel_Str (Do_Exp, "export ", "");
            GA     : constant String := Next_Reg (Ctx.E, "gpa");
         begin
            Add_Global_Decl (Ctx.E, GSym, Format_Data_Zero (Link, GSym, "ptr", Target_Ptr_Align (Ctx)));
            if not Defer_Addr then
               Emit_Inst (Ctx.E, GA & " = addr " & GSym);
               Emit_Inst (Ctx.E, "store.ptr " & To_String (PtrR) & ", " & GA & ", align " & Al_Ptr (Ctx));
            end if;
            VInfo.Kind       := VK_Global_Ptr;
            VInfo.Pir_Name   := To_Unbounded_String (GSym);
            VInfo.Owner_Subp := 0;
            VInfo.Has_Desc   := Defer_Addr;
            Var_Maps.Include (Ctx.Vars, Key, VInfo);
         end;
      elsif Defer_Addr then
         declare
            Slot : constant String := Next_Reg (Ctx.E, "aptr_" & Sanitize_Ident (Sym_Name (VID)) & "_");
         begin
            Emit_Entry_Alloca (Ctx.E, Slot & " = alloca ptr, align " & Al_Ptr (Ctx));
            VInfo.Kind          := VK_Local_Ptr;
            VInfo.Pir_Name      := To_Unbounded_String (Slot);
            VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
            VInfo.Has_Desc      := True;
            VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
            Var_Maps.Include (Ctx.Vars, Key, VInfo);
            Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Slot);
         end;
      else
         VInfo.Kind          := VK_Local_Alloca;
         VInfo.Pir_Name      := PtrR;
         VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
         VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
         Var_Maps.Include (Ctx.Vars, Key, VInfo);
         Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, To_String (PtrR));
      end if;
      if not Defer_Addr then
         Emit_Init_Object_At_Ptr (Ctx, To_String (PtrR), Ada_T, TI, Init_Exp, Is_Const,
           Default_Task_Only => True, No_Alias => False);
      end if;
   end Emit_Address_Clause_Object;

   procedure Emit_Static_Scalar_Const
     (Ctx        : Context;
      Key        : Unsigned_32;
      Can_Id     : TREE;
      Ada_T      : TREE;
      TI         : Type_Info;
      Init_Exp   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Raised_CE : Boolean := False;
      VInfo     : Var_Info;
   begin
      declare
         Can_Fast : Boolean := True;
         St       : Boolean := False;
         Lo, Hi   : Integer_64 := 0;
      begin
         if Is_Discrete_Type (Ada_T) then
            Get_Discrete_Bounds_Ctx (Ctx, Ada_T, St, Lo, Hi);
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
      Var_Maps.Include (Ctx.Vars, Key, VInfo);
      -- LRM 7.4.3 / P6-W6.7: for exported library-level OR subunit-visible scalar constants
      -- (including full deferred constants & lib generic inst specs), also define & initialize the exported global!
      if Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id) then
         declare
            GSym : constant String := "@ada_g__" & Qualified_Ada_Name (Can_Id);
            PT_S : constant String := To_String (TI.Pir_Type);
         begin
            Add_Global_Decl (Ctx.E, GSym,
              Format_Data_Zero ("export", GSym, PT_S, TI.Align));
            if not Raised_CE then
               declare
                  GA  : constant String := Next_Reg (Ctx.E, "scga");
                  CV  : Unbounded_String;
                  MCV : Unbounded_String;
               begin
                  if VInfo.Kind = VK_Const_Float then
                     CV := To_Unbounded_String
                       (Emit_Float_Const_Safe (Ctx, VInfo.Const_F64, PT_S, "scv", Raise_On_Overflow => False));
                  else
                     CV := To_Unbounded_String (Emit_Int_Const (Ctx, VInfo.Const_I64, PT_S, "scv"));
                  end if;
                  MCV := To_Unbounded_String (Emit_Mem_Encode_Scalar (Ctx, To_String (CV), PT_S, Ada_T));
                  Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                  Emit_Inst (Ctx.E, "store." & PT_S & " " & To_String (MCV) & ", " & GA & ", align " & Img (TI.Align));
               end;
            end if;
         end;
      end if;
   end Emit_Static_Scalar_Const;

   procedure Emit_Global_Object
     (Ctx        : Context;
      Decl       : TREE;
      Key        : Unsigned_32;
      Can_Id     : TREE;
      Ada_T      : TREE;
      TI         : Type_Info;
      Init_Exp   : TREE;
      Is_Const   : Boolean;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      GSym_U, Link_U : Unbounded_String;
      Is_Dyn_Arr     : constant Boolean :=
        TI.Kind = TK_Unconstrained_Array
        or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic);
      VInfo          : Var_Info;
      Use_Stack_Disp : constant Boolean :=
        Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id);
      Use_Heap_Disp  : constant Boolean :=
        Ctx.In_Local_Subu_Pkg and then not Is_Library_Level (Can_Id);
   begin
      Resolve_Global_Object_Sym (Ctx, Can_Id, Is_Global, Export_All, GSym_U, Link_U);
      declare
         GSym : constant String := To_String (GSym_U);
         Link : constant String := To_String (Link_U);
      begin
         if Is_Dyn_Arr then
            declare
               GA_U     : Unbounded_String;
               ETI      : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
               EAl      : constant Natural := Elem_Storage_Align (Ctx, ETI);
               ESz      : constant Natural := Elem_Storage_Size (Ctx, ETI);
               ND       : Natural := Max_Int (1, Min_Int (TI.NDims, Max_Array_Dims));
               Data_Ptr : Unbounded_String;
            begin
               VInfo.Kind     := VK_Dyn_Array;
               VInfo.Pir_Type := To_Unbounded_String ("ptr");
               VInfo.Ada_Type := Ada_T;
               VInfo.Align    := EAl;
               VInfo.Has_Desc := True;
               if Use_Stack_Disp then
                  declare
                     Slot : constant String := Next_Reg (Ctx.E, "sda");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Slot & " = alloca @__ada_arr_desc, align " & Al_Arr_Desc (Ctx));
                     Emit_Display_Push_Slot (Ctx, GSym, Slot, "sd");
                     GA_U                := To_Unbounded_String (Slot);
                     VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
                     VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
                     Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Slot);
                  end;
               elsif Use_Heap_Disp then
                  GA_U                 := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, GSym, Target_Arr_Desc_Size (Ctx), "sd"));
                  VInfo.Pir_Name       := GSym_U;
                  VInfo.Desc_Global    := GSym_U;
                  VInfo.Is_Display_Sym := True;
                  VInfo.Owner_Subp     := 0;
               else
                  Add_Global_Decl (Ctx.E, GSym, Format_Data_Zero (Link, GSym, "@__ada_arr_desc", Target_Arr_Desc_Align (Ctx)));
                  VInfo.Pir_Name    := GSym_U;
                  VInfo.Desc_Global := GSym_U;
                  VInfo.Owner_Subp  := 0;
               end if;

               if TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic
                 and then not (Is_Const and then Is_Void_Tree (Init_Exp))
               then
                  declare
                     Tot64, Byt : Unbounded_String;
                  begin
                     Eval_Dyn_Array_Bounds (Ctx, Ada_T, Decl, VInfo.First_Regs, VInfo.Last_Regs, ND);
                     VInfo.NDims := ND;
                     Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, ND, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
                     declare
                        AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "gal");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", AlB, "ptr", Data_Ptr);
                     end;
                     if Use_Stack_Disp then
                        VInfo.Pir_Name := Data_Ptr;
                        Emit_Store_Arr_Desc (Ctx, To_String (GA_U), To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                     elsif Use_Heap_Disp then
                        Emit_Store_Arr_Desc (Ctx, To_String (GA_U), To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                     else
                        declare
                           GA : constant String := Next_Reg (Ctx.E, "ga");
                        begin
                           Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                           Emit_Store_Arr_Desc (Ctx, GA, To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                        end;
                     end if;
                     Var_Maps.Include (Ctx.Vars, Key, VInfo);
                     Emit_Init_Dyn_Array_Elements
                       (Ctx, To_String (Data_Ptr), Ada_T, TI, ETI,
                        VInfo.First_Regs, VInfo.Last_Regs, ND, To_String (Tot64), Init_Exp);
                  end;
               elsif not Is_Void_Tree (Init_Exp) then
                  declare
                     Src        : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
                     Tot64, Byt : Unbounded_String;
                  begin
                     if Src.NDims > 0 then
                        ND := Max_Int (1, Min_Int (Src.NDims, Max_Array_Dims));
                     else
                        ND := Max_Int (1, Min_Int (ND, Max_Array_Dims));
                     end if;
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
                     Emit_Copy_Composite (Ctx, To_String (Data_Ptr), Src, Ada_T, No_Alias => True);
                     if Use_Stack_Disp then
                        VInfo.Pir_Name := Data_Ptr;
                        Emit_Store_Arr_Desc (Ctx, To_String (GA_U), To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                     elsif Use_Heap_Disp then
                        Emit_Store_Arr_Desc (Ctx, To_String (GA_U), To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                     else
                        declare
                           GA : constant String := Next_Reg (Ctx.E, "ga");
                        begin
                           Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                           Emit_Store_Arr_Desc (Ctx, GA, To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND);
                        end;
                     end if;
                     Var_Maps.Include (Ctx.Vars, Key, VInfo);
                  end;
               else
                  VInfo.NDims := ND;
                  Var_Maps.Include (Ctx.Vars, Key, VInfo);
               end if;
            end;
         else
            declare
               PT_S : constant String := To_String (TI.Pir_Type);
               GA_U : Unbounded_String;
            begin
               VInfo.Pir_Type := TI.Pir_Type;
               VInfo.Ada_Type := Ada_T;
               VInfo.Align    := TI.Align;
               if Use_Stack_Disp then
                  declare
                     Loc : constant String := Next_Reg (Ctx.E, "sva");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PT_S & ", align " & Img (TI.Align));
                     Emit_Display_Push_Slot (Ctx, GSym, Loc, "sv");
                     GA_U                := To_Unbounded_String (Loc);
                     VInfo.Kind          := VK_Local_Alloca;
                     VInfo.Pir_Name      := GA_U;
                     VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
                     VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
                     Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Loc);
                  end;
               elsif Use_Heap_Disp then
                  GA_U                 := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, GSym, Max_Int (1, TI.Byte_Size), "sv"));
                  VInfo.Kind           := VK_Global;
                  VInfo.Is_Display_Sym := True;
                  VInfo.Pir_Name       := GSym_U;
                  VInfo.Owner_Subp     := 0;
               else
                  Add_Global_Decl (Ctx.E, GSym, Format_Data_Zero (Link, GSym, PT_S, TI.Align));
                  VInfo.Kind       := VK_Global;
                  VInfo.Pir_Name   := GSym_U;
                  VInfo.Owner_Subp := 0;
               end if;
               Var_Maps.Include (Ctx.Vars, Key, VInfo);

               if not Is_Void_Tree (Init_Exp)
                 or else (not Is_Const
                          and then (TI.Kind = TK_Record or else Is_Task_Type (Subst_Resolve_Type (Ctx, Ada_T))
                                    or else (TI.Kind = TK_Constrained_Array and then not TI.Is_Dynamic)))
               then
                  if Length (GA_U) > 0 then
                     Emit_Init_Object_At_Ptr (Ctx, To_String (GA_U), Ada_T, TI, Init_Exp, Is_Const);
                  else
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "ga");
                     begin
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        Emit_Init_Object_At_Ptr (Ctx, GA, Ada_T, TI, Init_Exp, Is_Const);
                     end;
                  end if;
               end if;
            end;
         end if;
      end;
   end Emit_Global_Object;

   procedure Emit_Local_Dyn_Array_Object
     (Ctx      : Context;
      Decl     : TREE;
      Key      : Unsigned_32;
      Ada_T    : TREE;
      TI       : Type_Info;
      Init_Exp : TREE;
      Has_Dyn  : in out Boolean)
   is
      ETI   : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
      EAl   : constant Natural := Elem_Storage_Align (Ctx, ETI);
      ESz   : constant Natural := Elem_Storage_Size (Ctx, ETI);
      Dim   : Natural := 0;
      Tot64 : Unbounded_String;
      Byt   : Unbounded_String;
      VInfo : Var_Info;
      Cap_S : constant Integer := Lookup_Captured_Slot (Ctx, Key);
      Use_NRVO_SS : Boolean := False;
   begin
      if Ctx.Cur_Ret_Uncon
        and then Ctx.Cur_NRVO_Var_Key /= 0
        and then Key = Ctx.Cur_NRVO_Var_Key
        and then Cap_S <= 0
        and then not Is_Void_Tree (Ctx.Cur_Ret_Type)
        and then not Is_Void_Tree (Ada_T)
        and then Subst_Base_Type (Ctx, Ada_T) = Subst_Base_Type (Ctx, Ctx.Cur_Ret_Type)
      then
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, Ctx.Cur_Ret_Type);
         begin
            if RTI.Kind = TK_Unconstrained_Array
              and then TI.Is_Bit_Packed = RTI.Is_Bit_Packed
              and then (not Ctx.Enable_Checks
                        or else Subst_Resolve_Type (Ctx, TI.Elem_Type)
                                = Subst_Resolve_Type (Ctx, RTI.Elem_Type))
            then
               Use_NRVO_SS := True;
            end if;
         end;
      end if;

      VInfo.Kind       := VK_Dyn_Array;
      VInfo.Ada_Type   := Ada_T;
      VInfo.Pir_Type   := To_Unbounded_String ("ptr");
      VInfo.Align      := EAl;
      VInfo.Owner_Subp := Ctx.Cur_Subp_Key;
      Eval_Dyn_Array_Bounds (Ctx, Ada_T, Decl, VInfo.First_Regs, VInfo.Last_Regs, Dim);
      VInfo.NDims := Dim;
      Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, Dim, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
      if Use_NRVO_SS then
         declare
            Ptr_U : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Byt) & ", " & Img (EAl), "ptr", Ptr_U);
            VInfo.Pir_Name      := Ptr_U;
            VInfo.Captured_Slot := -1;
            VInfo.Is_NRVO_SS    := True;
            Var_Maps.Include (Ctx.Vars, Key, VInfo);
            Emit_Init_Dyn_Array_Elements
              (Ctx, To_String (Ptr_U), Ada_T, TI, ETI, VInfo.First_Regs, VInfo.Last_Regs, Dim, To_String (Tot64), Init_Exp);
         end;
      else
         Has_Dyn := True;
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
            VInfo.Pir_Name      := To_Unbounded_String (Ptr);
            VInfo.Captured_Slot := Cap_S;
            Maybe_Spill_Arr_Desc_To_Frame (Ctx, VInfo.Captured_Slot, Ptr, VInfo.First_Regs, VInfo.Last_Regs, Dim, VInfo.Has_Desc);
            Var_Maps.Include (Ctx.Vars, Key, VInfo);
            Emit_Init_Dyn_Array_Elements
              (Ctx, Ptr, Ada_T, TI, ETI, VInfo.First_Regs, VInfo.Last_Regs, Dim, To_String (Tot64), Init_Exp);
         end;
      end if;
   end Emit_Local_Dyn_Array_Object;

   procedure Emit_Local_Uncon_Array_Object
     (Ctx      : Context;
      Key      : Unsigned_32;
      Ada_T    : TREE;
      TI       : Type_Info;
      Init_Exp : TREE;
      Is_Const : Boolean)
   is
      Src      : constant Expr_Val := Emit_Expr (Ctx, Init_Exp, Ada_T);
      ND       : constant Natural := Sel_Int (Src.NDims > 0, Src.NDims, Sel_Int (TI.NDims > 0, TI.NDims, 1));
      Data_Ptr : Unbounded_String := Src.Reg;
      VInfo    : Var_Info;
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
      -- Exception: a freshly Secondary-Stack-allocated return value (Src.Is_Fresh_SS) is already
      -- unaliased and owned by this scope, so reuse its SS buffer directly when layout matches.
      if not Is_Const or else KIND (Init_Exp) /= DN_STRING_LITERAL then
         declare
            ETI   : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
            EAl   : constant Natural := Elem_Storage_Align (Ctx, ETI);
            ESz   : constant Natural := Elem_Storage_Size (Ctx, ETI);
            Tot64 : Unbounded_String;
            Byt   : Unbounded_String;
            Buf_U : Unbounded_String;
         begin
            if Src.Is_Fresh_SS
              and then Src.Is_Bit_Packed = TI.Is_Bit_Packed
              and then Length (Src.Bit_Idx_Reg) = 0
              and then Src.Align >= EAl
              and then not Is_Void_Tree (Src.Ada_Type)
              and then Subst_Base_Type (Ctx, Src.Ada_Type) = Subst_Base_Type (Ctx, Ada_T)
              and then (not Ctx.Enable_Checks
                        or else Subst_Resolve_Type (Ctx, Get_Type_Info (Ctx, Src.Ada_Type).Elem_Type)
                                = Subst_Resolve_Type (Ctx, TI.Elem_Type))
            then
               Data_Ptr    := Src.Reg;
               VInfo.Align := Src.Align;
            else
               Emit_Array_Byte_Size_I64 (Ctx, VInfo.First_Regs, VInfo.Last_Regs, ND, ESz, Tot64, Byt, Is_Bit_Packed => TI.Is_Bit_Packed);
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Byt) & ", " & Img (EAl), "ptr", Buf_U);
               Emit_Copy_Composite (Ctx, To_String (Buf_U), Src, Ada_T, No_Alias => True);
               Data_Ptr    := Buf_U;
               VInfo.Align := EAl;
            end if;
         end;
      end if;

      VInfo.Pir_Name      := Data_Ptr;
      VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
      Maybe_Spill_Arr_Desc_To_Frame (Ctx, VInfo.Captured_Slot, To_String (Data_Ptr), VInfo.First_Regs, VInfo.Last_Regs, ND, VInfo.Has_Desc);
      Var_Maps.Include (Ctx.Vars, Key, VInfo);
   end Emit_Local_Uncon_Array_Object;

   procedure Try_Emit_Static_Rodata_Scalar_Array
     (Ctx        : Context;
      Key        : Unsigned_32;
      Can_Id     : TREE;
      Ada_T      : TREE;
      TI         : Type_Info;
      Init_Exp   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Handled    : out Boolean)
   is
      ETI    : Type_Info;
      PT_S   : Unbounded_String;
      Lo, Hi : Integer_64;
      N_El   : Natural;
      ELo, EHi : Integer_64 := 0;
      ESt    : Boolean := False;
      Unw    : TREE := Init_Exp;
   begin
      Handled := False;
      if Is_Void_Tree (Init_Exp)
        or else Should_Export_Global (Ctx, Is_Global, Export_All, Can_Id)
        or else Ctx.In_Local_Subu_Pkg
        or else (Ctx.Has_Stubs and then not Is_Library_Level (Can_Id))
        or else TI.Kind /= TK_Constrained_Array
        or else TI.Is_Dynamic
        or else TI.Is_Bit_Packed
        or else TI.NDims /= 1
        or else not TI.Dims (1).Is_Static
        or else TI.Byte_Size = 0
        or else TI.Byte_Size > 4096
      then
         return;
      end if;
      ETI := Get_Type_Info (Ctx, TI.Elem_Type);
      if ETI.Kind /= TK_Scalar or else not Is_Discrete_Type (TI.Elem_Type)
        or else not Is_Void_Tree (Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, TI.Elem_Type))
      then
         return;
      end if;
      PT_S := ETI.Pir_Type;
      if To_String (PT_S) /= "i8" and then To_String (PT_S) /= "i16"
        and then To_String (PT_S) /= "i32" and then To_String (PT_S) /= "i64"
      then
         return;
      end if;
      Lo := TI.Dims (1).First;
      Hi := TI.Dims (1).Last;
      if Hi < Lo or else (Hi - Lo) >= 4096 then
         return;
      end if;
      N_El := Natural (Hi - Lo + 1);
      Get_Discrete_Bounds_Ctx (Ctx, TI.Elem_Type, ESt, ELo, EHi);
      if not ESt then
         return;
      end if;
      while not Is_Void_Tree (Unw) loop
         if KIND (Unw) = DN_PARENTHESIZED then
            Unw := D (AS_EXP, Unw);
         elsif KIND (Unw) = DN_QUALIFIED then
            declare
               QT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Unw));
               QTI : constant Type_Info := Get_Type_Info (Ctx, QT);
            begin
               if QTI.Kind = TK_Constrained_Array and then not QTI.Is_Dynamic
                 and then QTI.NDims = 1 and then QTI.Dims (1).Is_Static
                 and then QTI.Dims (1).First = Lo and then QTI.Dims (1).Last = Hi
               then
                  Unw := D (AS_EXP, Unw);
               else
                  return;
               end if;
            end;
         else
            exit;
         end if;
      end loop;
      if Is_Void_Tree (Unw) or else KIND (Unw) /= DN_AGGREGATE then
         return;
      end if;
      declare
         Vals   : array (0 .. N_El - 1) of Integer_64 := (others => 0);
         Filled : array (0 .. N_El - 1) of Boolean := (others => False);
         AL     : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Unw));
         Item   : TREE;
         Pos_I  : Natural := 0;
         All_Z  : Boolean := True;
         Has_Nm : Boolean := False;
         Has_Ot : Boolean := False;

         procedure Eval_Elem_Static (EN : TREE; Out_V : out Integer_64; Out_Ok : out Boolean) is
            SOk : Boolean := False;
            SV  : Integer_64 := 0;
         begin
            Out_V  := 0;
            Out_Ok := False;
            Eval_Static_Int_Ctx (Ctx, EN, SV, SOk);
            if not SOk or else SV < ELo or else SV > EHi then
               return;
            end if;
            Out_V  := SV;
            Out_Ok := True;
         end Eval_Elem_Static;
      begin
         while not IS_EMPTY (AL) loop
            POP (AL, Item);
            if KIND (Item) = DN_ASSOC or else KIND (Item) = DN_NAMED then
               declare
                  CS    : SEQ_TYPE := LIST (D (AS_CHOICE_S, Item));
                  Ch    : TREE;
                  EV    : Integer_64;
                  EV_Ok : Boolean;
               begin
                  Eval_Elem_Static (D (AS_EXP, Item), EV, EV_Ok);
                  if not EV_Ok then
                     return;
                  end if;
                  while not IS_EMPTY (CS) loop
                     POP (CS, Ch);
                     if KIND (Ch) = DN_CHOICE_OTHERS then
                        Has_Ot := True;
                        for K in 0 .. N_El - 1 loop
                           if not Filled (K) then
                              Vals (K)   := EV;
                              Filled (K) := True;
                              if EV /= 0 then All_Z := False; end if;
                           end if;
                        end loop;
                     elsif KIND (Ch) = DN_CHOICE_EXP then
                        Has_Nm := True;
                        declare
                           CV  : Integer_64 := 0;
                           COk : Boolean := False;
                        begin
                           Eval_Static_Int_Ctx (Ctx, D (AS_EXP, Ch), CV, COk);
                           if not COk or else CV < Lo or else CV > Hi then
                              return;
                           end if;
                           declare
                              Slot : constant Natural := Natural (CV - Lo);
                           begin
                              if Filled (Slot) then return; end if;
                              Vals (Slot)   := EV;
                              Filled (Slot) := True;
                              if EV /= 0 then All_Z := False; end if;
                           end;
                        end;
                     elsif KIND (Ch) = DN_CHOICE_RANGE then
                        Has_Nm := True;
                        declare
                           DR : constant TREE := D (AS_DISCRETE_RANGE, Ch);
                           L1, H1 : Integer_64 := 0;
                           O1, O2 : Boolean := False;
                        begin
                           if Is_Void_Tree (DR) or else KIND (DR) /= DN_RANGE then
                              return;
                           end if;
                           Eval_Static_Int_Ctx (Ctx, D (AS_EXP1, DR), L1, O1);
                           Eval_Static_Int_Ctx (Ctx, D (AS_EXP2, DR), H1, O2);
                           if not O1 or else not O2 then
                              return;
                           end if;
                           if L1 <= H1 then
                              if L1 < Lo or else H1 > Hi then
                                 return;
                              end if;
                              declare
                                 S_Idx : constant Natural := Natural (L1 - Lo);
                                 E_Idx : constant Natural := Natural (H1 - Lo);
                              begin
                                 for IDX in S_Idx .. E_Idx loop
                                    if Filled (IDX) then return; end if;
                                    Vals (IDX)   := EV;
                                    Filled (IDX) := True;
                                    if EV /= 0 then All_Z := False; end if;
                                 end loop;
                              end;
                           end if;
                        end;
                     else
                        return;
                     end if;
                  end loop;
               end;
            else
               if Has_Nm or else Has_Ot or else Pos_I >= N_El then
                  return;
               end if;
               declare
                  EV    : Integer_64;
                  EV_Ok : Boolean;
               begin
                  Eval_Elem_Static (Item, EV, EV_Ok);
                  if not EV_Ok then
                     return;
                  end if;
                  Vals (Pos_I)   := EV;
                  Filled (Pos_I) := True;
                  if EV /= 0 then All_Z := False; end if;
                  Pos_I := Pos_I + 1;
               end;
            end if;
         end loop;
         for K in 0 .. N_El - 1 loop
            if not Filled (K) then
               return;
            end if;
         end loop;
         -- Emit .rodata global and bind as immutable VK_Global!
         declare
            Sym  : constant String := "@ada_roarr_" & Tree_Key_Str (Can_Id) & To_String (Ctx.Gen_Inst_Tag);
            Buf  : Unbounded_String :=
              To_Unbounded_String (".rodata " & Sym & ", align " & Img (Max_Nat (1, TI.Align)) & ASCII.LF);
            Dir  : constant String := "    ." & To_String (PT_S) & " ";
            VInfo : Var_Info;
         begin
            if All_Z then
               Append (Buf, "    .zero " & Img (TI.Byte_Size) & ASCII.LF);
            else
               for K in 0 .. N_El - 1 loop
                  Append (Buf, Dir & Img (Long_Integer (Vals (K))) & ASCII.LF);
               end loop;
            end if;
            Append (Buf, ".enddata");
            Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
            VInfo.Kind         := VK_Global;
            VInfo.Pir_Name     := To_Unbounded_String (Sym);
            VInfo.Pir_Type     := TI.Pir_Type;
            VInfo.Ada_Type     := Ada_T;
            VInfo.Align        := TI.Align;
            VInfo.Owner_Subp   := 0;
            VInfo.Is_RO_Global := True;
            Var_Maps.Include (Ctx.Vars, Key, VInfo);
            Handled := True;
         end;
      end;
   end Try_Emit_Static_Rodata_Scalar_Array;

   procedure Emit_Local_Fixed_Object
     (Ctx      : Context;
      VID      : TREE;
      Key      : Unsigned_32;
      Ada_T    : TREE;
      TI       : Type_Info;
      Init_Exp : TREE;
      Is_Const : Boolean)
   is
      Reg         : Unbounded_String;
      VInfo       : Var_Info;
      Cap_S       : constant Integer := Lookup_Captured_Slot (Ctx, Key);
      Use_NRVO_C  : constant Boolean :=
        not Is_Const
        and then Ctx.Cur_Ret_Comp and then not Ctx.Cur_Ret_Uncon
        and then Ctx.Cur_NRVO_Var_Key /= 0 and then Key = Ctx.Cur_NRVO_Var_Key
        and then Cap_S <= 0 and then Length (Ctx.Cur_Ret_Ptr) > 0;
   begin
      if Use_NRVO_C then
         Reg := Ctx.Cur_Ret_Ptr;
      else
         declare
            R_S : constant String := Next_Reg (Ctx.E, "v_" & Sanitize_Ident (Sym_Name (VID)) & "_");
         begin
            if TI.Byte_Size > 65_536 and then Length (Latest_Cleanup_Reg (Ctx, CK_SP_Mark)) > 0 then
               if TI.Byte_Size > 4_194_304 then
                  Emit_Raise_Tag (Ctx, Storage_Error_Tag (Ctx));
                  Emit_Label (Ctx.E, Next_Label (Ctx.E, "sov_u"));
                  Emit_Inst (Ctx.E, R_S & " = const.ptr 0");
               else
                  declare
                     Sz_R : constant String := Next_Reg (Ctx.E, "bsz");
                  begin
                     Emit_Inst (Ctx.E, Sz_R & " = const.i64 " & Img (TI.Byte_Size));
                     Emit_Inst (Ctx.E, R_S & " = alloca_dyn " & Sz_R & ", align " & Img (TI.Align));
                  end;
               end if;
            else
               Emit_Entry_Alloca (Ctx.E, R_S & " = alloca " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
               Emit_Dbg_Var (Ctx, VID, Ada_T, R_S, Is_Addr => True);
            end if;
            Reg := To_Unbounded_String (R_S);
         end;
      end if;
      VInfo.Kind          := VK_Local_Alloca;
      VInfo.Pir_Name      := Reg;
      VInfo.Pir_Type      := TI.Pir_Type;
      VInfo.Ada_Type      := Ada_T;
      VInfo.Align         := TI.Align;
      VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
      VInfo.Captured_Slot := Cap_S;
      VInfo.Is_NRVO_Comp  := Use_NRVO_C;
      Var_Maps.Include (Ctx.Vars, Key, VInfo);

      if not Use_NRVO_C then
         Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, To_String (Reg));
      end if;
      Emit_Init_Object_At_Ptr
        (Ctx, To_String (Reg), Ada_T, TI, Init_Exp, Is_Const,
         Zero_Init_Access    => True,
         Allow_Stack_Dyn_Arr => not Is_Const and then not Use_NRVO_C);
   end Emit_Local_Fixed_Object;

   procedure Emit_Object_Decl
     (Ctx        : Context;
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
         begin
            if Is_Void_Tree (Addr_Exp) and then Can_Id /= VID then
               Addr_Exp := D (SM_ADDRESS, Can_Id);
            end if;

            -- LRM 3.2.1 / 3.7.2: Elaborate explicit subtype constraint BEFORE evaluating Init_Exp!
            Elab_Object_Subtype_Constraint (Ctx, Decl, Can_Id, Ada_T, Is_Global, Export_All);

            if not Is_Void_Tree (Addr_Exp) then
               Emit_Address_Clause_Object (Ctx, Decl, VID, Can_Id, Key, Ada_T, TI, Addr_Exp, Init_Exp, Is_Const, Is_Global, Export_All);
            elsif Is_Const and then TI.Kind = TK_Scalar and then not Is_Void_Tree (Init_Exp)
              and then Has_Static_Val (Safe_SM_Value (Init_Exp))
              and then not Is_Access_Type (Ada_T)
            then
               Emit_Static_Scalar_Const (Ctx, Key, Can_Id, Ada_T, TI, Init_Exp, Is_Global, Export_All);
            else
               declare
                  RO_Done : Boolean := False;
               begin
                  if (Is_Const or else U32_Sets.Contains (Ctx.Readonly_Vars, Key))
                    and then not Is_Void_Tree (Init_Exp)
                  then
                     Try_Emit_Static_Rodata_Scalar_Array
                       (Ctx, Key, Can_Id, Ada_T, TI, Init_Exp, Is_Global, Export_All, RO_Done);
                  end if;
                  if not RO_Done then
                     if Is_Global then
                        Emit_Global_Object (Ctx, Decl, Key, Can_Id, Ada_T, TI, Init_Exp, Is_Const, Is_Global, Export_All);
                     elsif TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic
                       and then not (Is_Const and then Is_Void_Tree (Init_Exp))
                     then
                        Emit_Local_Dyn_Array_Object (Ctx, Decl, Key, Ada_T, TI, Init_Exp, Has_Dyn);
                     elsif TI.Kind = TK_Unconstrained_Array and then not Is_Void_Tree (Init_Exp) then
                        Emit_Local_Uncon_Array_Object (Ctx, Key, Ada_T, TI, Init_Exp, Is_Const);
                     else
                        Emit_Local_Fixed_Object (Ctx, VID, Key, Ada_T, TI, Init_Exp, Is_Const);
                     end if;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Emit_Object_Decl;

   -- =========================================================================
   -- Declarative Part Pre-Registration (Pass 1 & Nested Spec Pre-Registration)
   -- =========================================================================

   procedure Pre_Register_Subp
     (Ctx            : Context;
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
      if Subp_Maps.Contains (Ctx.Subps, Key) then
         SI := Subp_Maps.Element (Ctx.Subps, Key);
      end if;
      if Force_Remangle then
         SI.Pir_Name := To_Unbounded_String (Mangle_Subp_Name (Ctx, Can, Spec_Node, Is_Subunit => Is_Subunit));
      elsif Length (SI.Pir_Name) = 0
        or else (Length (Ctx.Gen_Inst_Tag) > 0
                 and then A83_Strings.Index (To_String (SI.Pir_Name), To_String (Ctx.Gen_Inst_Tag)) = 0
                 and then To_String (Ctx.Gen_Inst_Tag) /= "_gi" & Tree_Key_Str (Can)
                 and then not Is_Subunit and then not Is_Library_Level (Can))
      then
         -- Reset stale metadata (Needs_SL, Has_Frame, Frame_Type, Elab_Flag) when re-registering under a new generic instantiation!
         declare
            Empty_SI : Subp_Info;
         begin
            SI := Empty_SI;
         end;
         if Length (Ctx.Gen_Export_Pfx) > 0 and then Parent_Subp = 0
           and then not Is_Subunit and then not Is_Library_Level (Can)
         then
            declare
               Base_M : constant String := Mangle_Subp_Name (Ctx, Can, Spec_Node, Is_Subunit => True);
            begin
               SI.Pir_Name := To_Unbounded_String
                 (Gen_Body_Export_Sym (To_String (Ctx.Gen_Export_Pfx), Strip_At_Prefix (Base_M)));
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
      elsif Parent_Subp /= 0 and then Subp_Maps.Contains (Ctx.Subps, Parent_Subp) then
         declare
            PSI : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Parent_Subp);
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
            if not Is_Void_Tree (RDef) then
               SI.Ret_Type := Subst_Tree (Ctx, D (SM_TYPE_SPEC, RDef));
            else
               SI.Ret_Type := CONST_VOID;
            end if;
         end;
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
         begin
            SI.Ret_Composite := RTI.Kind /= TK_Scalar;
            SI.Ret_Uncon_Arr := RTI.Kind = TK_Unconstrained_Array
              or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic);
         end;
      end if;
      Subp_Maps.Include (Ctx.Subps, Key, SI);
   end Pre_Register_Subp;

   procedure Pre_Reg_Subprog_Or_Task
     (Ctx                  : Context;
      Item                 : TREE;
      Force_Subunit_Extern : Boolean;
      Parent_Subp          : Unsigned_32)
   is
   begin
      if KIND (Item) = DN_SUBPROG_ENTRY_DECL then
         declare
            SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
            PUK : constant TREE := D (AS_UNIT_KIND, Item);
            Hdr : constant TREE := D (AS_HEADER, Item);
         begin
            if Force_Subunit_Extern then
               if Is_Void_Tree (PUK) and then not Is_Void_Tree (SID) and then KIND (SID) /= DN_GENERIC_ID
                 and then not Is_Void_Tree (Hdr) and then (KIND (Hdr) = DN_PROCEDURE_SPEC or else KIND (Hdr) = DN_FUNCTION_SPEC)
               then
                  Pre_Register_Subp (Ctx, SID, Hdr, Parent_Subp, Is_Subunit => True, Force_Remangle => True);
                  declare
                     K_S : constant Unsigned_32 := Tree_Key (SID);
                     SI  : Subp_Info := Subp_Maps.Element (Ctx.Subps, K_S);
                  begin
                     SI.Needs_SL := False;
                     Subp_Maps.Replace (Ctx.Subps, K_S, SI);
                     Ensure_Extern_Subp (Ctx, SID, SI);
                  end;
               end if;
            elsif not Is_Void_Tree (PUK) and then KIND (PUK) = DN_RENAMES_UNIT then
               Tree_Maps.Include (Ctx.Subp_Renames, Tree_Key (SID), PUK);
            elsif not Is_Void_Tree (PUK) and then KIND (PUK) = DN_INSTANTIATION then
               Pre_Register_Subp (Ctx, SID, D (SM_SPEC, SID), Parent_Subp);
            elsif KIND (SID) /= DN_GENERIC_ID then
               Pre_Register_Subp (Ctx, SID, Hdr, Parent_Subp,
                 Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
            end if;
         end;
      elsif not Force_Subunit_Extern and then KIND (Item) = DN_TASK_DECL then
         declare
            TS : constant TREE :=
              Extract_Task_Spec_From_Decl (Ctx, D (AS_SOURCE_NAME, Item), Apply_Subst => False, Resolve => False);
         begin
            if not Is_Void_Tree (TS) then
               Register_Task_Spec (Ctx, TS, Parent_Subp, Force_Rebind => True);
            end if;
         end;
      end if;
   end Pre_Reg_Subprog_Or_Task;

   -- Unified recursive pre-registration for nested package specs (Pass 1, DN_STUB subunit rebinding, and H24 generic stubs)
   procedure Pre_Reg_Nested_Items
     (Ctx                  : Context;
      DS                   : TREE;
      Force_Subunit_Extern : Boolean := False;
      Use_Zero_Parent      : Boolean := False)
   is
      Parent_Subp : Unsigned_32 := Ctx.Cur_Subp_Key;
      PL          : SEQ_TYPE;
      PI          : TREE;
   begin
      if Use_Zero_Parent then
         Parent_Subp := 0;
      end if;
      if Is_Void_Tree (DS) then
         return;
      end if;
      Scan_C_Export_Pragmas (Ctx, DS);
      PL := LIST (DS);
      while not IS_EMPTY (PL) loop
         POP (PL, PI);
         if (KIND (PI) = DN_SUBPROG_ENTRY_DECL or else KIND (PI) = DN_TASK_DECL) then
            Pre_Reg_Subprog_Or_Task (Ctx, PI, Force_Subunit_Extern, Parent_Subp);
         elsif KIND (PI) = DN_PACKAGE_DECL then
            declare
               PUK : constant TREE := D (AS_UNIT_KIND, PI);
               PH  : TREE := CONST_VOID;
            begin
               if Is_Void_Tree (PUK) then
                  PH := D (AS_HEADER, PI);
               elsif KIND (PUK) = DN_INSTANTIATION then
                  PH := D (SM_SPEC, Canonical_Def (D (AS_SOURCE_NAME, PI)));
               end if;
               if not Force_Subunit_Extern and then not Is_Void_Tree (PUK) and then KIND (PUK) = DN_INSTANTIATION then
                  Pre_Reg_Nested_Items (Ctx, D (SM_DECL_S, PUK), Force_Subunit_Extern => False, Use_Zero_Parent => Use_Zero_Parent);
               end if;
               if not Is_Void_Tree (PH) and then KIND (PH) = DN_PACKAGE_SPEC then
                  Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S1, PH), Force_Subunit_Extern => Force_Subunit_Extern, Use_Zero_Parent => Use_Zero_Parent);
                  Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S2, PH), Force_Subunit_Extern => Force_Subunit_Extern, Use_Zero_Parent => Use_Zero_Parent);
               end if;
            end;
         end if;
      end loop;
   end Pre_Reg_Nested_Items;

   procedure Pre_Reg_Decl_Item
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
   begin
      case KIND (Item) is
         when DN_TYPE_DECL | DN_SUBTYPE_DECL =>
            declare
               TID   : constant TREE := D (AS_SOURCE_NAME, Item);
               TS    : constant TREE := D (SM_TYPE_SPEC, TID);
               Dummy : Type_Info;
            begin
               -- Generic body completing an incomplete type from the generic spec: ensure both
               -- the generic incomplete spec and its uncompleted instantiated clone map to TS.
               if KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (TID)
                 and then KIND (TID) = DN_TYPE_ID
                 and then not Is_Void_Tree (TS) and then KIND (TS) /= DN_INCOMPLETE
                 and then not Tree_Maps.Is_Empty (Ctx.Generic_Subst)
               then
                  declare
                     First_Id : constant TREE := D (SM_FIRST, TID);
                  begin
                     if not Is_Void_Tree (First_Id) and then First_Id /= TID then
                        declare
                           First_TS : constant TREE := D (SM_TYPE_SPEC, First_Id);
                           Inst_TS  : TREE;
                        begin
                           if not Is_Void_Tree (First_TS) and then KIND (First_TS) = DN_INCOMPLETE then
                              Inst_TS := Subst_Tree (Ctx, First_TS);
                              if not Is_Void_Tree (Inst_TS) and then KIND (Inst_TS) = DN_INCOMPLETE then
                                 Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (Inst_TS), TS);
                              end if;
                              Tree_Maps.Include (Ctx.Generic_Subst, Tree_Key (First_TS), TS);
                           end if;
                        end;
                     end if;
                  end;
               end if;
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
                           Sym : constant String := Gen_Body_Export_Sym (To_String (Ctx.Gen_Export_Pfx), QName, GBK_Exc);
                        begin
                           Add_Data_Decl (Ctx.E, Sym,
                             Format_Rodata_Bytes ("export", Sym, """" & Escape_Pir_String (Sym_Name (Can)) & "\0""", 1));
                           U32_Str_Maps.Include (Ctx.Gen_Local_Exc_Tags, Key, To_Unbounded_String (Sym));
                        end;
                     elsif In_Gen_B then
                        declare
                           Sym : constant String := "@__ada_exc_" & QName & "_" & Tree_Key_Str (Can) & To_String (Ctx.Gen_Inst_Tag);
                        begin
                           Add_Data_Decl (Ctx.E, Sym,
                             Format_Rodata_Bytes ("", Sym, """" & Escape_Pir_String (Sym_Name (Can)) & "\0""", 1));
                           U32_Str_Maps.Include (Ctx.Gen_Local_Exc_Tags, Key, To_Unbounded_String (Sym));
                        end;
                     elsif (Is_Global and then Export_All and then Is_Library_Level (Can)) or else Ctx.Has_Stubs then
                        declare
                           Sym : constant String := "@__ada_exc__" & QName;
                        begin
                           Add_Data_Decl (Ctx.E, Sym,
                             Format_Rodata_Bytes ("export", Sym, """" & Escape_Pir_String (Sym_Name (Can)) & "\0""", 1));
                           U32_Str_Maps.Include (Ctx.Exc_Tags, Key, To_Unbounded_String (Sym));
                        end;
                     else
                        -- P3-5.10: Define local exception data directly so subunit-local exceptions don't hit Get_Exc_Tag extern fallback!
                        declare
                           Sym : constant String := "@__ada_exc_" & QName & "_" & Tree_Key_Str (Can);
                        begin
                           Add_Data_Decl (Ctx.E, Sym,
                             Format_Rodata_Bytes ("", Sym, """" & Escape_Pir_String (Sym_Name (Can)) & "\0""", 1));
                           U32_Str_Maps.Include (Ctx.Exc_Tags, Key, To_Unbounded_String (Sym));
                        end;
                     end if;
                  end;
               end loop;
            end;

         when DN_LENGTH_ENUM_REP =>
            declare
               AN : constant TREE := D (AS_NAME, Item);
            begin
               if not Is_Void_Tree (AN) and then KIND (AN) = DN_ATTRIBUTE
                 and then not Is_Void_Tree (D (AS_USED_NAME_ID, AN))
                 and then Sym_Name (D (AS_USED_NAME_ID, AN)) = "SIZE"
                 and then not Is_Void_Tree (D (AS_NAME, AN))
               then
                  declare
                     PD_S : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, AN)));
                  begin
                     if not Is_Void_Tree (PD_S) and then KIND (PD_S) in CLASS_TYPE_NAME then
                        declare
                           TS_S : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, PD_S));
                           BT_S : constant TREE := Subst_Base_Type (Ctx, TS_S);
                        begin
                           if not Is_Void_Tree (TS_S) then
                              U32_Sets.Include (Ctx.Explicit_Size_Types, Tree_Key (TS_S));
                           end if;
                           if not Is_Void_Tree (BT_S) then
                              U32_Sets.Include (Ctx.Explicit_Size_Types, Tree_Key (BT_S));
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;

         when DN_GENERIC_DECL =>
            declare
               GID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
            begin
               Tree_Maps.Include (Ctx.Generic_Decls, Tree_Key (GID), Item);
            end;

         when DN_SUBPROG_ENTRY_DECL | DN_TASK_DECL =>
            Pre_Reg_Subprog_Or_Task (Ctx, Item, Force_Subunit_Extern => False, Parent_Subp => Ctx.Cur_Subp_Key);

         when DN_SUBPROGRAM_BODY =>
            declare
               Orig_S      : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
               SID         : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_S));
               Bdy         : constant TREE := D (AS_BODY, Item);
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
                        Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S1, Hdr));
                        Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S2, Hdr));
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
                           Pre_Reg_Nested_Items (Ctx, D (SM_DECL_S, UK));
                           Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S1, ISpec));
                           Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S2, ISpec));
                        end if;
                     end if;
                  end;
               end if;
            end;

         when others =>
            null;
      end case;
   end Pre_Reg_Decl_Item;

   -- =========================================================================
   -- Pass-2 Per-Declaration-Kind Handlers (Decomposed from Emit_Decl_Items)
   -- =========================================================================

   procedure Emit_Type_Or_Subtype_Decl
     (Ctx       : Context;
      Item      : TREE;
      Is_Global : Boolean)
   is
      TID : constant TREE := D (AS_SOURCE_NAME, Item);
   begin
      -- P3-3.14 / P6-W6.2: Skip incomplete type stubs (`type T;`) and private visible decls
      -- (`type T is [limited] private;`) so full types are elaborated at their full declaration!
      if KIND (Item) = DN_TYPE_DECL
        and then (Is_Void_Tree (D (AS_TYPE_DEF, Item))
                  or else (KIND (D (AS_TYPE_DEF, Item)) = DN_PRIVATE_DEF or else KIND (D (AS_TYPE_DEF, Item)) = DN_L_PRIVATE_DEF))
      then
         return;
      end if;
      if Is_Void_Tree (TID) or else KIND (TID) not in CLASS_TYPE_NAME then
         return;
      end if;

      declare
         TS          : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TID));
         SI_D        : TREE := CONST_VOID;
         Mark_T      : TREE := CONST_VOID;
         Has_Real_C  : Boolean := False;
         Inherited_C : Boolean := False;
      begin
         if KIND (Item) = DN_SUBTYPE_DECL then
            SI_D := D (AS_SUBTYPE_INDICATION, Item);
         elsif KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (D (AS_TYPE_DEF, Item))
           and then (KIND (D (AS_TYPE_DEF, Item)) = DN_DERIVED_DEF or else KIND (D (AS_TYPE_DEF, Item)) = DN_ACCESS_DEF)
         then
            SI_D := D (AS_SUBTYPE_INDICATION, D (AS_TYPE_DEF, Item));
         end if;
         if not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION
           and then not Is_Void_Tree (D (AS_NAME, SI_D))
           and then not Is_Void_Tree (Get_Name_Defn (D (AS_NAME, SI_D)))
           and then KIND (Get_Name_Defn (D (AS_NAME, SI_D))) in CLASS_TYPE_NAME
         then
            Mark_T := D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, SI_D)));
         end if;
         Has_Real_C :=
           not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION
           and then not Is_Void_Tree (D (AS_CONSTRAINT, SI_D))
           and then (KIND (D (AS_CONSTRAINT, SI_D)) = DN_FLOAT_CONSTRAINT or else KIND (D (AS_CONSTRAINT, SI_D)) = DN_FIXED_CONSTRAINT);
         if not Is_Void_Tree (TS) and then not Is_Void_Tree (Mark_T) then
            declare
               MT_R        : constant TREE := Subst_Resolve_Type (Ctx, Mark_T);
               C_Nd        : TREE := CONST_VOID;
               Has_New_Rng : Boolean;
            begin
               if not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION then
                  C_Nd := D (AS_CONSTRAINT, SI_D);
               end if;
               Has_New_Rng :=
                 not Is_Void_Tree (C_Nd)
                 and then ((KIND (C_Nd) /= DN_FLOAT_CONSTRAINT and then KIND (C_Nd) /= DN_FIXED_CONSTRAINT)
                           or else not Is_Void_Tree (D (AS_RANGE, C_Nd)));
               if not Has_New_Rng and then not Is_Void_Tree (MT_R) then
                  if TS = MT_R then
                     Inherited_C := True;
                  else
                     Cg_Expr_Checks.Propagate_Saved_Constraints (Ctx, TS, MT_R, Inherited_C);
                     if not Inherited_C and then Is_Scalar_Type (TS) and then Is_Scalar_Type (MT_R) then
                        -- Unconstrained scalar subtype/derived decl inheriting a static parent range
                        -- introduces no new range constraint to check against Mark_T.
                        Inherited_C := True;
                     end if;
                  end if;
               end if;
            end;
         end if;
         if not Inherited_C then
            Emit_Type_Elab_Checks (Ctx, TS, Mark_Type => Mark_T, Has_Real_Constraint => Has_Real_C);
            -- LRM 3.8(3)-(4): an access type def with an explicit designated constraint elaborates that constraint once
            if KIND (Item) = DN_TYPE_DECL and then not Is_Void_Tree (D (AS_TYPE_DEF, Item))
              and then KIND (D (AS_TYPE_DEF, Item)) = DN_ACCESS_DEF
              and then not Is_Void_Tree (TS) and then KIND (TS) = DN_ACCESS
              and then not Is_Void_Tree (SI_D) and then KIND (SI_D) = DN_SUBTYPE_INDICATION
              and then not Is_Void_Tree (D (AS_CONSTRAINT, SI_D))
            then
               Emit_Type_Elab_Checks (Ctx, D (SM_DESIG_TYPE, TS), Mark_Type => Mark_T, Has_Real_Constraint => Has_Real_C);
            end if;
         else
            Export_Inherited_Type_Constraints (Ctx, TID, TS);
            if Has_Real_C then
               -- Inherited frozen range from parent (e.g. `subtype Dyn2 is Dyn1 digits 3;`),
               -- still validate digits/delta compatibility against Mark_T!
               Emit_Type_Elab_Checks (Ctx, TS, Save_Allowed => False, Mark_Type => Mark_T, Has_Real_Constraint => True);
            end if;
         end if;
         -- LRM 3.6(9): Validate array component subtype indication against its subtype mark!
         if KIND (Item) = DN_TYPE_DECL then
            Emit_Array_Comp_Elab_Check (Ctx, D (AS_TYPE_DEF, Item), TS);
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
           and then (KIND (TS) = DN_ACCESS or else KIND (TS) = DN_CONSTRAINED_ACCESS)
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
                     Link_M  : constant String := A83_Strings.Sel_Str (Exp_Mst, "export ", "");
                     MSym_U  : Unbounded_String;
                     AM_Key  : constant Unsigned_32 :=
                       Inst_Tagged_Key (Tree_Key (BS), To_String (Ctx.Gen_Inst_Tag));
                  begin
                     if Exp_Mst then
                        MSym_U := To_Unbounded_String ("@ada_accmst__" & Qualified_Ada_Name (Src_A));
                     else
                        MSym_U := To_Unbounded_String ("@ada_accmst_" & Tree_Key_Str (BS) & To_String (Ctx.Gen_Inst_Tag));
                     end if;
                     declare
                        MSym : constant String := To_String (MSym_U);
                     begin
                        if (not Is_Global or else (Exp_Mst and then not Is_Library_Level (Src_A)))
                          and then Ctx.Cur_Subp_Key /= 0
                        then
                           declare
                              MA     : constant String := Next_Reg (Ctx.E, "amstl");
                              Cap_Sl : Natural := Lookup_Captured_Slot (Ctx, AM_Key);
                           begin
                              Emit_Entry_Alloca (Ctx.E, MA & " = alloca ptr, align " & Al_Ptr (Ctx));
                              Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MA & ", align " & Al_Ptr (Ctx));
                              if Cap_Sl = 0 then
                                 Cap_Sl := Lookup_Captured_Slot (Ctx, Tree_Key (BS));
                              end if;
                              Maybe_Spill_To_Frame (Ctx, Cap_Sl, MA);
                              if Exp_Mst and then not Is_Library_Level (Src_A) then
                                 Emit_Display_Push_Slot (Ctx, MSym, MA, "am");
                              else
                                 declare
                                    MG : constant String := Next_Reg (Ctx.E, "amstg");
                                 begin
                                    Add_Global_Decl (Ctx.E, MSym, Format_Data_Zero (Link_M, MSym, "ptr", Target_Ptr_Align (Ctx)));
                                    Emit_Inst (Ctx.E, MG & " = addr " & MSym);
                                    Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MG & ", align " & Al_Ptr (Ctx));
                                 end;
                              end if;
                              Access_Master_Maps.Include (Ctx.Access_Masters, AM_Key,
                                (Local_Ptr  => To_Unbounded_String (MA),
                                 Global_Sym => MSym_U,
                                 Owner_Subp => Ctx.Cur_Subp_Key,
                                 Cap_Slot   => Cap_Sl,
                                 Is_Display => Exp_Mst and then not Is_Library_Level (Src_A)));
                           end;
                        else
                           declare
                              MA : constant String := Next_Reg (Ctx.E, "amst");
                           begin
                              Add_Global_Decl (Ctx.E, MSym, Format_Data_Zero (Link_M, MSym, "ptr", Target_Ptr_Align (Ctx)));
                              Emit_Inst (Ctx.E, MA & " = addr " & MSym);
                              Emit_Inst (Ctx.E, "store.ptr " & To_String (Ctx.Cur_Master_Reg) & ", " & MA & ", align " & Al_Ptr (Ctx));
                              Access_Master_Maps.Include (Ctx.Access_Masters, AM_Key,
                                (Local_Ptr  => Null_Unbounded_String,
                                 Global_Sym => MSym_U,
                                 Owner_Subp => 0,
                                 Cap_Slot   => 0,
                                 Is_Display => False));
                           end;
                        end if;
                     end;
                  end;
               end if;
            end;
         end if;
      end;
   end Emit_Type_Or_Subtype_Decl;

   procedure Emit_Renames_Obj_Decl
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Src_N     : constant TREE := D (AS_SOURCE_NAME, Item);
      RID       : constant TREE := Canonical_Def (Src_N);
      RK        : constant Unsigned_32 := Tree_Key (RID);
      Init_N    : TREE := CONST_VOID;
      Expr_N    : TREE := CONST_VOID;
      Is_BF_Ren : Boolean := False;
      BF_FE_R   : Field_Entry;
      BF_Rec_P  : Unbounded_String;
      BF_Comp_T : TREE := CONST_VOID;
      BF_Base_D : TREE := CONST_VOID;
      BF_Rec_T  : TREE := CONST_VOID;
      pragma Warnings (Off, BF_Base_D);
      LV        : Expr_Val;
      V         : Var_Info;

      procedure Spill_Bit_Elem_Pair is
         Pair_R : constant String := Next_Reg (Ctx.E, "rnbp");
         P0     : constant String := Next_Reg (Ctx.E, "rnp0");
         P1     : constant String := Next_Reg (Ctx.E, "rnp1");
      begin
         Emit_Entry_Alloca (Ctx.E, Pair_R & " = alloca @__ada_bit_elem, align " & Al_Arr_Desc (Ctx));
         Emit_Inst (Ctx.E, P0 & " = field_ptr @__ada_bit_elem, " & Pair_R & ", 0");
         Emit_Inst (Ctx.E, "store.ptr " & To_String (LV.Reg) & ", " & P0 & ", align " & Al_Ptr (Ctx));
         Emit_Inst (Ctx.E, P1 & " = field_ptr @__ada_bit_elem, " & Pair_R & ", 1");
         Emit_Inst (Ctx.E, "store.i64 " & To_String (LV.Bit_Idx_Reg) & ", " & P1 & ", align " & Al_I64 (Ctx));
         Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, Pair_R);
         V.Has_Desc := True;
      end Spill_Bit_Elem_Pair;
   begin
      if not Is_Void_Tree (Src_N) then
         Init_N := D (SM_INIT_EXP, Src_N);
      end if;
      if not Is_Void_Tree (Init_N) then
         Expr_N := Init_N;
      else
         Expr_N := D (AS_NAME, Item);
      end if;
      V.Captured_Slot     := Lookup_Captured_Slot (Ctx, RK);
      V.Con_Captured_Slot := Lookup_Con_Captured_Slot (Ctx, RK);
      -- P3-3.16 / P6-W6.9: Preserve pragma Shared & per-object frozen range across simple or selected object renamings
      if Is_Non_Component_Object_Name (Ctx, Expr_N) then
         declare
            ED : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Expr_N)));
         begin
            if not Is_Void_Tree (ED) then
               if (Var_Maps.Contains (Ctx.Vars, Tree_Key (ED)) and then Var_Maps.Element (Ctx.Vars, Tree_Key (ED)).Is_Shared)
                 or else (KIND (ED) = DN_VARIABLE_ID and then DB (SM_IS_SHARED, ED))
               then
                  V.Is_Shared := True;
               end if;
               if Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, Tree_Key (ED)) then
                  Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, RK, Saved_Range_Maps.Element (Ctx.Saved_Var_Ranges, Tree_Key (ED)));
               end if;
            end if;
         end;
      end if;
      Try_Resolve_Bitfield_Target (Ctx, Expr_N, Is_BF_Ren, BF_Rec_P, BF_FE_R, BF_Comp_T, BF_Base_D, BF_Rec_T);
      if Is_BF_Ren then
         declare
            BTI : constant Type_Info := Get_Type_Info (Ctx, BF_Comp_T);
         begin
            LV.Kind       := EK_Addr;
            LV.Reg        := BF_Rec_P;
            LV.Ada_Type   := BF_Comp_T;
            LV.Pir_Type   := BTI.Pir_Type;
            LV.Align      := BTI.Align;
            V.Is_Bitfield := True;
            V.BF_FE       := BF_FE_R;
            V.BF_Rec_Type := BF_Rec_T;
         end;
      else
         LV := Emit_LValue (Ctx, Expr_N);
         if LV.Is_Bit_Packed then
            if LV.Kind = EK_Addr and then Get_Type_Info (Ctx, LV.Ada_Type).Kind = TK_Scalar then
               V.Is_Bit_Elem := True;
            end if;
            V.Bit_Idx_Reg := LV.Bit_Idx_Reg;
            V.Has_Bit_Off := Length (LV.Bit_Idx_Reg) > 0;
         end if;
      end if;
      V.Ada_Type   := LV.Ada_Type;
      V.Pir_Type   := LV.Pir_Type;
      V.Align      := LV.Align;
      if Is_Global then
         V.Owner_Subp := 0;
      else
         V.Owner_Subp := Ctx.Cur_Subp_Key;
      end if;
      if Is_Global then
         declare
            Is_Gb          : constant Boolean := Is_Gen_Body_Export (Ctx, Is_Global, Export_All, RID);
            Is_Exp         : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, RID) or else Is_Gb;
            Link           : constant String := A83_Strings.Sel_Str (Is_Exp, "export ", "");
            QName          : constant String := Qualified_Ada_Name (RID);
            Exp_Name       : constant String := Sel_Str (Is_Gb, To_String (Ctx.Gen_Export_Pfx) & QName, QName);
            Sfx            : constant String := Tree_Key_Str (RID) & To_String (Ctx.Gen_Inst_Tag);
            Use_Stack_Disp : constant Boolean :=
              Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (RID);
            Use_Heap_Disp  : constant Boolean :=
              Ctx.In_Local_Subu_Pkg and then not Is_Library_Level (RID);
         begin
            if LV.Kind = EK_Slice then
               declare
                  GSym : constant String := Sel_Str (Is_Exp, "@ada_rnd__" & Exp_Name, "@ada_rnd_" & Sfx);
                  GA_U : Unbounded_String;
               begin
                  if Use_Stack_Disp then
                     declare
                        Slot : constant String := Next_Reg (Ctx.E, "rndl");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Slot & " = alloca @__ada_arr_desc, align " & Al_Arr_Desc (Ctx));
                        Emit_Display_Push_Slot (Ctx, GSym, Slot, "rn");
                        GA_U := To_Unbounded_String (Slot);
                        V.Owner_Subp := Ctx.Cur_Subp_Key;
                        Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, Slot);
                     end;
                  elsif Use_Heap_Disp then
                     GA_U             := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, GSym, Target_Arr_Desc_Size (Ctx), "rn"));
                     V.Desc_Global    := To_Unbounded_String (GSym);
                     V.Is_Display_Sym := True;
                  else
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "rndg");
                     begin
                        Add_Global_Decl (Ctx.E, GSym, Format_Data_Zero (Link, GSym, "@__ada_arr_desc", Target_Arr_Desc_Align (Ctx)));
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        GA_U          := To_Unbounded_String (GA);
                        V.Desc_Global := To_Unbounded_String (GSym);
                     end;
                  end if;
                  Emit_Store_Arr_Desc (Ctx, To_String (GA_U), To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, LV.NDims,
                    Bit_Off => To_String (LV.Bit_Idx_Reg));
                  V.Kind       := VK_Dyn_Array;
                  V.Pir_Name   := LV.Reg;
                  V.NDims      := LV.NDims;
                  V.First_Regs := LV.First_Regs;
                  V.Last_Regs  := LV.Last_Regs;
                  V.Has_Desc   := True;
               end;
            elsif LV.Kind = EK_Scalar then
               declare
                  GSym : constant String := "@ada_rns_" & Sfx;
                  Al_S : constant Natural := Max_Int (1, LV.Align);
                  GA_U : Unbounded_String;
               begin
                  if Use_Stack_Disp then
                     declare
                        Loc : constant String := Next_Reg (Ctx.E, "rnsl");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & To_String (LV.Pir_Type) & ", align " & Img (Al_S));
                        GA_U         := To_Unbounded_String (Loc);
                        V.Kind       := VK_Local_Alloca;
                        V.Pir_Name   := GA_U;
                        V.Owner_Subp := Ctx.Cur_Subp_Key;
                        Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, Loc);
                     end;
                  elsif Use_Heap_Disp then
                     GA_U             := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, GSym, Max_Int (8, Al_S), "rn"));
                     V.Kind           := VK_Global;
                     V.Pir_Name       := To_Unbounded_String (GSym);
                     V.Is_Display_Sym := True;
                  else
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "rnsg");
                     begin
                        Add_Global_Decl (Ctx.E, GSym,
                          Format_Data_Zero ("", GSym, To_String (LV.Pir_Type), Al_S));
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        GA_U       := To_Unbounded_String (GA);
                        V.Kind     := VK_Global;
                        V.Pir_Name := To_Unbounded_String (GSym);
                     end;
                  end if;
                  Cg_Expr_Scalar.Emit_Store_Scalar_Encoded
                    (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), LV.Ada_Type, To_String (GA_U), Al_S);
                  if Is_Exp then
                     declare
                        PSym : constant String := "@ada_rnp__" & Exp_Name;
                        PA_U : Unbounded_String;
                     begin
                        if Use_Stack_Disp then
                           declare
                              PLoc : constant String := Next_Reg (Ctx.E, "rnpl");
                           begin
                              Emit_Entry_Alloca (Ctx.E, PLoc & " = alloca ptr, align " & Al_Ptr (Ctx));
                              Emit_Display_Push_Slot (Ctx, PSym, PLoc, "rnp");
                              PA_U := To_Unbounded_String (PLoc);
                           end;
                        elsif Use_Heap_Disp then
                           PA_U := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, PSym, 8, "rnp"));
                        else
                           declare
                              PA : constant String := Next_Reg (Ctx.E, "rnpa");
                           begin
                              Add_Global_Decl (Ctx.E, PSym, Format_Data_Zero ("export", PSym, "ptr", Target_Ptr_Align (Ctx)));
                              Emit_Inst (Ctx.E, PA & " = addr " & PSym);
                              PA_U := To_Unbounded_String (PA);
                           end;
                        end if;
                        Emit_Inst (Ctx.E, "store.ptr " & To_String (GA_U) & ", " & To_String (PA_U) & ", align " & Al_Ptr (Ctx));
                     end;
                  end if;
               end;
            else
               declare
                  GSym : constant String := Sel_Str (Is_Exp, "@ada_rnp__" & Exp_Name, "@ada_rnp_" & Sfx);
                  GA_U : Unbounded_String;
               begin
                  if Use_Stack_Disp then
                     declare
                        PLoc : constant String := Next_Reg (Ctx.E, "rnpl");
                     begin
                        Emit_Entry_Alloca (Ctx.E, PLoc & " = alloca ptr, align " & Al_Ptr (Ctx));
                        Emit_Display_Push_Slot (Ctx, GSym, PLoc, "rn");
                        GA_U         := To_Unbounded_String (PLoc);
                        V.Kind       := VK_Param_Ptr;
                        V.Pir_Name   := LV.Reg;
                        V.Owner_Subp := Ctx.Cur_Subp_Key;
                     end;
                  elsif Use_Heap_Disp then
                     GA_U             := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, GSym, 8, "rn"));
                     V.Kind           := VK_Global_Ptr;
                     V.Pir_Name       := To_Unbounded_String (GSym);
                     V.Is_Display_Sym := True;
                  else
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "rnpg");
                     begin
                        Add_Global_Decl (Ctx.E, GSym, Format_Data_Zero (Link, GSym, "ptr", Target_Ptr_Align (Ctx)));
                        Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                        GA_U       := To_Unbounded_String (GA);
                        V.Kind     := VK_Global_Ptr;
                        V.Pir_Name := To_Unbounded_String (GSym);
                     end;
                  end if;
                  Emit_Inst (Ctx.E, "store.ptr " & To_String (LV.Reg) & ", " & To_String (GA_U) & ", align " & Al_Ptr (Ctx));
                  if V.Is_Bit_Elem and then Length (LV.Bit_Idx_Reg) > 0 then
                     declare
                        BSym : constant String := Sel_Str (Is_Exp, "@ada_rnb__" & Exp_Name, "@ada_rnb_" & Sfx);
                        BA_U : Unbounded_String;
                     begin
                        if Use_Stack_Disp then
                           declare
                              BLoc : constant String := Next_Reg (Ctx.E, "rnbl");
                           begin
                              Emit_Entry_Alloca (Ctx.E, BLoc & " = alloca i64, align " & Al_I64 (Ctx));
                              Emit_Display_Push_Slot (Ctx, BSym, BLoc, "rnb");
                              BA_U          := To_Unbounded_String (BLoc);
                              V.Bit_Idx_Reg := LV.Bit_Idx_Reg;
                           end;
                        elsif Use_Heap_Disp then
                           BA_U             := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, BSym, 8, "rnb"));
                           V.Bit_Idx_Global := To_Unbounded_String (BSym);
                        else
                           declare
                              BA : constant String := Next_Reg (Ctx.E, "rnbg");
                           begin
                              Add_Global_Decl (Ctx.E, BSym, Format_Data_Item (Link, BSym, "i64", ".i64 0", Target_Scalar_Align (Ctx, 8)));
                              Emit_Inst (Ctx.E, BA & " = addr " & BSym);
                              BA_U             := To_Unbounded_String (BA);
                              V.Bit_Idx_Global := To_Unbounded_String (BSym);
                           end;
                        end if;
                        Emit_Inst (Ctx.E, "store.i64 " & To_String (LV.Bit_Idx_Reg) & ", " & To_String (BA_U) & ", align " & Al_I64 (Ctx));
                     end;
                  end if;
                  if Use_Stack_Disp then
                     if V.Is_Bit_Elem and then V.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                        Spill_Bit_Elem_Pair;
                     else
                        Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, To_String (LV.Reg));
                     end if;
                  end if;
               end;
            end if;
            -- P3-3.3: Track constrainedness for global / display record renamings!
            if Get_Type_Info (Ctx, V.Ada_Type).Kind = TK_Record then
               declare
                  Con_R : constant String := Emit_Actual_Constrained (Ctx, Expr_N);
                  CSym  : constant String := Sel_Str (Is_Exp, "@ada_rnc__" & Exp_Name, "@ada_rnc_" & Sfx);
                  CA_U  : Unbounded_String;
               begin
                  if Use_Stack_Disp then
                     declare
                        CLoc : constant String := Next_Reg (Ctx.E, "rncl");
                     begin
                        Emit_Entry_Alloca (Ctx.E, CLoc & " = alloca i8, align 1");
                        Emit_Display_Push_Slot (Ctx, CSym, CLoc, "rnc");
                        CA_U              := To_Unbounded_String (CLoc);
                        V.Constrained_Reg := To_Unbounded_String (Con_R);
                        Maybe_Spill_Con_Flag_To_Frame (Ctx, V.Con_Captured_Slot, V.Constrained_Reg, Pfx => "rncs");
                     end;
                  elsif Use_Heap_Disp then
                     CA_U         := To_Unbounded_String (Emit_Display_Alloc_Push (Ctx, CSym, 1, "rnc"));
                     V.Con_Global := To_Unbounded_String (CSym);
                  else
                     declare
                        CA : constant String := Next_Reg (Ctx.E, "rncg");
                     begin
                        Add_Global_Decl (Ctx.E, CSym, Format_Data_Item (Link, CSym, "i8", ".i8 1", 1));
                        Emit_Inst (Ctx.E, CA & " = addr " & CSym);
                        CA_U         := To_Unbounded_String (CA);
                        V.Con_Global := To_Unbounded_String (CSym);
                     end;
                  end if;
                  Emit_Inst (Ctx.E, "store.i8 " & Con_R & ", " & To_String (CA_U) & ", align 1");
               end;
            end if;
         end;
      elsif LV.Kind = EK_Slice then
         V.Kind       := VK_Dyn_Array;
         V.Pir_Name   := LV.Reg;
         V.NDims      := LV.NDims;
         V.First_Regs := LV.First_Regs;
         V.Last_Regs  := LV.Last_Regs;
         Maybe_Spill_Arr_Desc_To_Frame (Ctx, V.Captured_Slot, To_String (LV.Reg), LV.First_Regs, LV.Last_Regs, LV.NDims, V.Has_Desc,
           Bit_Off => To_String (LV.Bit_Idx_Reg), Pfx => "rnd");
      elsif LV.Kind = EK_Scalar then
         V.Kind     := VK_Param_Val;
         V.Pir_Name := LV.Reg;
         if V.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
            declare
               TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
            begin
               Maybe_Spill_Scalar_To_Frame
                 (Ctx, V.Captured_Slot, To_String (LV.Reg), To_String (LV.Pir_Type),
                  TI.Align, LV.Ada_Type, V, Pfx => "rns");
            end;
         end if;
      else
         V.Kind     := VK_Param_Ptr;
         V.Pir_Name := LV.Reg;
         if V.Is_Bit_Elem and then V.Captured_Slot > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
            Spill_Bit_Elem_Pair;
         else
            Maybe_Spill_To_Frame (Ctx, V.Captured_Slot, To_String (LV.Reg));
         end if;
         -- P3-3.3: Populate V.Constrained_Reg (and spill into frame if captured!) for local record renamings
         if Get_Type_Info (Ctx, V.Ada_Type).Kind = TK_Record then
            V.Constrained_Reg := To_Unbounded_String (Emit_Actual_Constrained (Ctx, Expr_N));
            Maybe_Spill_Con_Flag_To_Frame (Ctx, V.Con_Captured_Slot, V.Constrained_Reg, Pfx => "rncs");
         end if;
      end if;
      Var_Maps.Include (Ctx.Vars, RK, V);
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
                     Old_ST_R : Saved_Range_Maps.Map;
                     Old_ST_D : Saved_Disc_Maps.Map;
                  begin
                     Saved_Range_Maps.Copy_Map (Old_ST_R, Ctx.Saved_Type_Ranges);
                     Saved_Disc_Maps.Copy_Map (Old_ST_D, Ctx.Saved_Type_Discs);
                     Bind_Record_Discs_For_Component (Ctx, To_String (LV.Rec_Ptr), LV.Rec_Type, DScp);
                     Cg_Expr_Checks.Exclude_Type_Constraints (Ctx, DT_R, Anon_Only => False);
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
                     SK_Raw  : Unsigned_32 := 0;
                     SK_T    : Unsigned_32;
                     RK_T    : constant Unsigned_32 := Inst_Tagged_Key (RK, Tag_R);
                  begin
                     if not Is_Void_Tree (Src_Def) then
                        SK_Raw := Tree_Key (Src_Def);
                     end if;
                     SK_T := Inst_Tagged_Key (SK_Raw, Tag_R);
                     if SK_Raw /= 0 then
                        if Saved_Disc_Maps.Contains (Ctx.Saved_Var_Discs, SK_T) then
                           Saved_Disc_Maps.Include (Ctx.Saved_Var_Discs, RK_T, Saved_Disc_Maps.Element (Ctx.Saved_Var_Discs, SK_T));
                        elsif Saved_Disc_Maps.Contains (Ctx.Saved_Var_Discs, SK_Raw) then
                           Saved_Disc_Maps.Include (Ctx.Saved_Var_Discs, RK_T, Saved_Disc_Maps.Element (Ctx.Saved_Var_Discs, SK_Raw));
                        end if;
                        if Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, SK_T) then
                           Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, RK_T, Saved_Range_Maps.Element (Ctx.Saved_Var_Ranges, SK_T));
                        elsif Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, SK_Raw) then
                           Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, RK_T, Saved_Range_Maps.Element (Ctx.Saved_Var_Ranges, SK_Raw));
                        end if;
                        for D_I in 1 .. Max_Array_Dims loop
                           declare
                              V1 : constant Unsigned_32 := Inst_Tagged_Key (SK_Raw, Tag_R & "_vd" & Img (D_I));
                              V2 : constant Unsigned_32 := Inst_Tagged_Key (SK_Raw, "_vd" & Img (D_I));
                           begin
                              if Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, V1) then
                                 Saved_Range_Maps.Include (Ctx.Saved_Var_Acc_Ranges, Inst_Tagged_Key (RK, Tag_R & "_vd" & Img (D_I)),
                                    Saved_Range_Maps.Element (Ctx.Saved_Var_Acc_Ranges, V1));
                              elsif Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, V2) then
                                 Saved_Range_Maps.Include (Ctx.Saved_Var_Acc_Ranges, Inst_Tagged_Key (RK, Tag_R & "_vd" & Img (D_I)),
                                    Saved_Range_Maps.Element (Ctx.Saved_Var_Acc_Ranges, V2));
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
   end Emit_Renames_Obj_Decl;

   procedure Emit_Deferred_Address_Clause (Ctx : Context; Item : TREE) is
      Nm_N  : constant TREE := D (AS_NAME, Item);
      Exp_N : constant TREE := D (AS_EXP, Item);
      Def_N : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Nm_N)));
   begin
      if Is_Void_Tree (Def_N) or else Is_Void_Tree (Exp_N)
        or else (KIND (Def_N) /= DN_VARIABLE_ID and then KIND (Def_N) /= DN_CONSTANT_ID)
        or else not Var_Maps.Contains (Ctx.Vars, Tree_Key (Def_N))
      then
         return;
      end if;
      declare
         V : Var_Info := Var_Maps.Element (Ctx.Vars, Tree_Key (Def_N));
      begin
         if (V.Kind = VK_Local_Ptr or else V.Kind = VK_Global_Ptr
             or else (V.Kind = VK_Dyn_Array and then Length (V.Pir_Name) = 0 and then Length (V.Desc_Global) > 0))
           and then V.Has_Desc
         then
            declare
               AV     : constant Expr_Val := Emit_Expr (Ctx, Exp_N);
               A64    : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i64");
               PtrR   : constant String := Next_Reg (Ctx.E, "daptr");
               Init_E : constant TREE := D (SM_INIT_EXP, Def_N);
               TI_D   : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
            begin
               Emit_Inst (Ctx.E, PtrR & " = inttoptr.ptr " & A64);
               if V.Kind = VK_Dyn_Array then
                  if V.Owner_Subp = 0 then
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "dgda");
                     begin
                        Emit_Inst (Ctx.E, GA & " = addr " & To_String (V.Desc_Global));
                        Emit_Store_Arr_Desc (Ctx, GA, PtrR, V.First_Regs, V.Last_Regs, V.NDims);
                     end;
                  else
                     Emit_Store_Arr_Desc (Ctx, To_String (V.Desc_Global), PtrR, V.First_Regs, V.Last_Regs, V.NDims);
                  end if;
                  V.Pir_Name := To_Unbounded_String (PtrR);
               elsif V.Kind = VK_Global_Ptr then
                  declare
                     GA : constant String := Next_Reg (Ctx.E, "dgpa");
                  begin
                     Emit_Inst (Ctx.E, GA & " = addr " & To_String (V.Pir_Name));
                     Emit_Inst (Ctx.E, "store.ptr " & PtrR & ", " & GA & ", align " & Al_Ptr (Ctx));
                  end;
                  V.Has_Desc := False;
               else
                  Emit_Inst (Ctx.E, "store.ptr " & PtrR & ", " & To_String (V.Pir_Name) & ", align " & Al_Ptr (Ctx));
                  V.Has_Desc := False;
               end if;
               Var_Maps.Replace (Ctx.Vars, Tree_Key (Def_N), V);
               -- Also run deferred Init_Exp now that the address clause pointer is bound (LRM 13.5, P3-6.10, P4-5)
               -- Never clobber an overlaid non-task object when there is no explicit initializer!
               Emit_Init_Object_At_Ptr
                 (Ctx, PtrR, V.Ada_Type, TI_D, Init_E,
                  Is_Const => (KIND (Def_N) = DN_CONSTANT_ID), Default_Task_Only => True, No_Alias => False);
            end;
         end if;
      end;
   end Emit_Deferred_Address_Clause;

   procedure Emit_Length_Enum_Rep
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      -- LRM 13.2(8) (cd1c06a): evaluate 'STORAGE_SIZE expression ONCE when the length clause is elaborated!
      Attr_N : constant TREE := D (AS_NAME, Item);
      Exp_N  : constant TREE := D (AS_EXP, Item);
   begin
      if Is_Void_Tree (Attr_N) or else KIND (Attr_N) /= DN_ATTRIBUTE or else Is_Void_Tree (Exp_N) then
         return;
      end if;
      declare
         AD   : constant TREE := D (AS_USED_NAME_ID, Attr_N);
         AN_U : Unbounded_String;
      begin
         if not Is_Void_Tree (AD) then
            AN_U := To_Unbounded_String (Sym_Name (AD));
         end if;
         if To_String (AN_U) /= "STORAGE_SIZE" then
            return;
         end if;
         -- P3-6.6: Evaluate 'STORAGE_SIZE once; export for library types and capture in frame for local types!
         declare
            Pfx_P    : constant TREE := D (AS_NAME, Attr_N);
            PDef     : TREE := CONST_VOID;
            PTS      : TREE := CONST_VOID;
            Cur_N    : TREE := CONST_VOID;
            Is_Lib_T : Boolean;
         begin
            if not Is_Void_Tree (Pfx_P) then
               PDef := Get_Name_Defn (Pfx_P);
            end if;
            if not Is_Void_Tree (PDef) and then KIND (PDef) in CLASS_TYPE_NAME then
               PTS := Resolve_Type_Spec (Base_Type_Spec (Subst_Tree (Ctx, D (SM_TYPE_SPEC, PDef))));
            end if;
            if not Is_Void_Tree (PTS) then
               Cur_N := D (XD_SOURCE_NAME, PTS);
            end if;
            Is_Lib_T := not Is_Void_Tree (Cur_N) and then Is_Library_Level (Cur_N);
            if not Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, Tree_Key (Exp_N)) then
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
                              SSym   : constant String := "@ada_ssz__" & Qualified_Ada_Name (Cur_N);
                              Link_S : constant String := A83_Strings.Sel_Str (Export_All, "export ", "");
                              SA     : constant String := Next_Reg (Ctx.E, "ssza");
                           begin
                              Add_Global_Decl (Ctx.E, SSym, Format_Data_Item (Link_S, SSym, "i64", ".i64 0", Target_Scalar_Align (Ctx, 8)));
                              Emit_Inst (Ctx.E, SA & " = addr " & SSym);
                              Emit_Inst (Ctx.E, "store.i64 " & V64 & ", " & SA & ", align " & Al_I64 (Ctx));
                              SE.Ptr_Reg    := To_Unbounded_String (SSym);
                              SE.Is_Global  := True;
                              SE.Pir_Type   := To_Unbounded_String ("i64");
                              SE.Ada_Type   := SV.Ada_Type;
                              SE.Align      := Target_Scalar_Align (Ctx, 8);
                              SE.Owner_Subp := 0;
                           end;
                        else
                           Save_Scalar_Slot (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), SV.Align, SE.Ptr_Reg, SE.Is_Global);
                           SE.Pir_Type   := SV.Pir_Type;
                           SE.Ada_Type   := SV.Ada_Type;
                           SE.Align      := SV.Align;
                           SE.Owner_Subp := Ctx.Cur_Subp_Key;
                           -- Capture local 'STORAGE_SIZE slot into parent static-link frame for nested subprograms/tasks
                           if not SE.Is_Global and then Ctx.Cur_Subp_Key /= 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                              declare
                                 CS : constant Natural := Lookup_Captured_Slot (Ctx, Tree_Key (Exp_N));
                              begin
                                 if CS > 0 then
                                    Maybe_Spill_To_Frame (Ctx, CS, To_String (SE.Ptr_Reg));
                                    SE.Cap_Slot := CS;
                                 end if;
                              end;
                           end if;
                        end if;
                        Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, Tree_Key (Exp_N), SE);
                     end;
                  end if;
               end;
            end if;
            -- P3-3.15 & 13_1_5-05: Per-activation stack pool counter for local access types, global for library types!
            if not Is_Void_Tree (PTS) and then KIND (PTS) = DN_ACCESS then
               declare
                  PSym_U : Unbounded_String;
                  Link_P : constant String := Sel_Str (Is_Lib_T and then Export_All, "export ", "");
                  PA     : constant String := Next_Reg (Ctx.E, "pui");
               begin
                  if Is_Lib_T then
                     PSym_U := To_Unbounded_String ("@ada_pool_used__" & Qualified_Ada_Name (Cur_N));
                  else
                     PSym_U := To_Unbounded_String ("@ada_pool_used_" & Tree_Key_Str (PTS) & To_String (Ctx.Gen_Inst_Tag));
                  end if;
                  if not Is_Lib_T and then not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                     declare
                        PLoc   : constant String := Next_Reg (Ctx.E, "puloc");
                        MK_P   : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (PTS), To_String (Ctx.Gen_Inst_Tag) & "_pool");
                        Cap_P  : constant Natural := Lookup_Captured_Slot (Ctx, MK_P);
                        PE_Loc : Saved_Expr_Info;
                     begin
                        Emit_Entry_Alloca (Ctx.E, PLoc & " = alloca i64, align " & Al_I64 (Ctx));
                        Emit_Inst (Ctx.E, "store.i64 0, " & PLoc & ", align " & Al_I64 (Ctx));
                        Maybe_Spill_To_Frame (Ctx, Cap_P, PLoc);
                        PE_Loc.Ptr_Reg    := To_Unbounded_String (PLoc);
                        PE_Loc.Is_Global  := False;
                        PE_Loc.Owner_Subp := Ctx.Cur_Subp_Key;
                        PE_Loc.Cap_Slot   := Cap_P;
                        Saved_Expr_Maps.Include (Ctx.Pool_Used_Locals, Tree_Key (PTS), PE_Loc);
                     end;
                  else
                     Saved_Expr_Maps.Exclude (Ctx.Pool_Used_Locals, Tree_Key (PTS));
                  end if;
                  Add_Global_Decl (Ctx.E, To_String (PSym_U), Format_Data_Item (Link_P, To_String (PSym_U), "i64", ".i64 0", Target_Scalar_Align (Ctx, 8)));
                  U32_Str_Maps.Include (Ctx.Pool_Used_Syms, Tree_Key (PTS), PSym_U);
                  Emit_Inst (Ctx.E, PA & " = addr " & To_String (PSym_U));
                  Emit_Inst (Ctx.E, "store.i64 0, " & PA & ", align " & Al_I64 (Ctx));
               end;
            end if;
         end;
      end;
   end Emit_Length_Enum_Rep;

   procedure Emit_Generic_Decl_Elab
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      declare
         GID      : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
         GK       : constant Unsigned_32 := Tree_Key (GID);
         Is_Exp_G : constant Boolean := Is_Global and then Export_All and then Is_Library_Level (GID);
         Link_G   : constant String := A83_Strings.Sel_Str (Is_Exp_G, "export ", "");
         GSym     : constant String :=
           Sel_Str (Is_Exp_G,
             "@ada_gelab__" & Qualified_Ada_Name (GID),
             "@ada_gelab_" & Tree_Key_Str (GID) & To_String (Ctx.Gen_Inst_Tag));
         GA       : constant String := Next_Reg (Ctx.E, "gea");
         GE       : Gen_Elab_Info;
      begin
         if Is_Exp_G and then not Is_Predefined_Top_Decl (GID) and then not Is_RTL_Generic (GID) then
            declare
               PSym : constant String := "@ada_ginst_pre__" & Qualified_Ada_Name (GID);
            begin
               Add_Global_Decl (Ctx.E, PSym, Format_Data_Item ("export", PSym, "i8", ".i8 0", 1));
            end;
         end if;
         -- P6-W6.9: Use stack-local elab flag for local generics (with static-link capture + global mirror)
         GE.Flag_Sym := To_Unbounded_String (GSym);
         if not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
            declare
               GLoc   : constant String := Next_Reg (Ctx.E, "gel");
               Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, GK);
            begin
               Emit_Entry_Alloca (Ctx.E, GLoc & " = alloca i8, align 1");
               Emit_Inst (Ctx.E, "store.i8 0, " & GLoc & ", align 1");
               Maybe_Spill_To_Frame (Ctx, Cap_Sl, GLoc);
               GE.Local_Ptr  := To_Unbounded_String (GLoc);
               GE.Owner_Subp := Ctx.Cur_Subp_Key;
            end;
         end if;
         Add_Global_Decl (Ctx.E, GSym, Format_Data_Item (Link_G, GSym, "i8", ".i8 0", 1));
         Emit_Inst (Ctx.E, GA & " = addr " & GSym);
         Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
         Gen_Elab_Maps.Include (Ctx.Gen_Elabs, GK, GE);
      end;
   end Emit_Generic_Decl_Elab;

   procedure Emit_Subprog_Entry_Decl
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean)
   is
      SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
      UK  : constant TREE := D (AS_UNIT_KIND, Item);
   begin
      if not Is_Void_Tree (UK) and then KIND (UK) = DN_INSTANTIATION then
         Emit_Generic_Instantiation (Ctx, Item, Export_All, Has_Dyn);
      elsif not Is_Void_Tree (UK) and then KIND (UK) = DN_RENAMES_UNIT then
         -- Check if this procedure renames a task entry (LRM 8.5(9): evaluate prefix & family index ONCE!)
         declare
            Fam_Exp : TREE;
            Task_E  : TREE;
            E_Id    : TREE;
         begin
            Parse_Entry_Name (Ctx, D (AS_NAME, UK), Task_E, E_Id, Fam_Exp);
            if not Is_Void_Tree (E_Id) and then Renamed_Entry_Maps.Contains (Ctx.Renamed_Entries, Tree_Key (E_Id)) then
               declare
                  Src_RE : constant Renamed_Entry_Info := Renamed_Entry_Maps.Element (Ctx.Renamed_Entries, Tree_Key (E_Id));
                  New_RE : Renamed_Entry_Info := Src_RE;
                  SK     : constant Unsigned_32 := Tree_Key (SID);
                  Cap_Sl : Natural := 0;
               begin
                  if not Is_Global then
                     Cap_Sl := Lookup_Captured_Slot (Ctx, SK);
                  end if;
                  if Cap_Sl > 0 and then Length (Ctx.Cur_Frame_Reg) > 0 then
                     if Src_RE.Is_Local and then Src_RE.Owner_Subp = Ctx.Cur_Subp_Key then
                        Maybe_Spill_To_Frame (Ctx, Cap_Sl, To_String (Src_RE.Task_Sym));
                     else
                        declare
                           Pair_A  : constant String := Next_Reg (Ctx.E, "renp");
                           Off_I   : Unbounded_String;
                           TS_G    : constant String :=
                             Sel_Str (Length (Src_RE.Fallback_TSym) > 0, To_String (Src_RE.Fallback_TSym), To_String (Src_RE.Task_Sym));
                           IS_G    : constant String :=
                             Sel_Str (Length (Src_RE.Fallback_ISym) > 0, To_String (Src_RE.Fallback_ISym), To_String (Src_RE.Idx_Sym));
                           GTV, GIV : Unbounded_String;
                           Src_Cap  : Natural := 0;
                        begin
                           if Src_RE.Is_Local then
                              Src_Cap := Lookup_Captured_Slot (Ctx, Tree_Key (E_Id), Owner_Subp => Src_RE.Owner_Subp);
                           end if;
                           Emit_Entry_Alloca (Ctx.E, Pair_A & " = alloca array(2, i64), align " & Al_I64 (Ctx));
                           if Src_Cap > 0 then
                              declare
                                 -- P6-W6.1: Up_P is the frame slot address holding Pair_A; dereference once to get Pair_Ptr!
                                 Up_P     : constant String := Emit_Captured_Slot_Ptr (Ctx, Src_RE.Owner_Subp, Src_Cap);
                                 Pair_Ptr : constant String := Next_Reg (Ctx.E, "rpp");
                              begin
                                 Emit_Inst (Ctx.E, Pair_Ptr & " = load.ptr " & Up_P & ", align " & Al_Ptr (Ctx));
                                 Emit_Load_Entry_Pair (Ctx, Pair_Ptr, GTV, GIV);
                              end;
                           else
                              declare
                                 GTA : constant String := Next_Reg (Ctx.E, "rta");
                                 GIA : constant String := Next_Reg (Ctx.E, "ria");
                                 TV  : constant String := Next_Reg (Ctx.E, "rtv");
                                 IV  : constant String := Next_Reg (Ctx.E, "riv");
                              begin
                                 Emit_Inst (Ctx.E, GTA & " = addr " & TS_G);
                                 Emit_Inst (Ctx.E, TV & " = load.ptr " & GTA & ", align " & Al_Ptr (Ctx));
                                 Emit_Inst (Ctx.E, GIA & " = addr " & IS_G);
                                 Emit_Inst (Ctx.E, IV & " = load.i32 " & GIA & ", align " & Al_I32 (Ctx));
                                 GTV := To_Unbounded_String (TV);
                                 GIV := To_Unbounded_String (IV);
                              end;
                           end if;
                           Emit_Store_Entry_Pair (Ctx, Pair_A, To_String (GTV), To_String (GIV), Off_I);
                           pragma Unreferenced (Off_I);
                           Maybe_Spill_To_Frame (Ctx, Cap_Sl, Pair_A);
                           New_RE.Is_Local      := True;
                           New_RE.Owner_Subp    := Ctx.Cur_Subp_Key;
                           New_RE.Task_Sym      := To_Unbounded_String (Pair_A);
                           New_RE.Fallback_TSym := To_Unbounded_String (TS_G);
                           New_RE.Fallback_ISym := To_Unbounded_String (IS_G);
                        end;
                     end if;
                  end if;
                  Renamed_Entry_Maps.Include (Ctx.Renamed_Entries, SK, New_RE);
               end;
            elsif not Is_Void_Tree (E_Id) and then KIND (E_Id) = DN_ENTRY_ID then
               declare
                  Task_Ptr : Unbounded_String;
                  EIdx_Reg : Unbounded_String := To_Unbounded_String ("0");
                  Is_Exp_R : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, SID);
                  RLink    : constant String := A83_Strings.Sel_Str (Is_Exp_R, "export ", "");
                  RQName   : constant String := Qualified_Ada_Name (SID);
                  TSym     : constant String :=
                    Sel_Str (Is_Exp_R, "@ada_rent_t__" & RQName, "@ada_rent_t_" & Tree_Key_Str (SID) & To_String (Ctx.Gen_Inst_Tag));
                  ISym     : constant String :=
                    Sel_Str (Is_Exp_R, "@ada_rent_i__" & RQName, "@ada_rent_i_" & Tree_Key_Str (SID) & To_String (Ctx.Gen_Inst_Tag));
                  TA       : constant String := Next_Reg (Ctx.E, "rta");
                  IA       : constant String := Next_Reg (Ctx.E, "ria");
               begin
                  Resolve_Task_Target_Ptr (Ctx, Task_E, E_Id, Task_Ptr);
                  if Entry_Maps.Contains (Ctx.Entries, Tree_Key (E_Id)) then
                     EIdx_Reg := To_Unbounded_String
                       (Emit_Entry_Index_Reg (Ctx, Entry_Maps.Element (Ctx.Entries, Tree_Key (E_Id)), Fam_Exp));
                  end if;
                  if Is_Global then
                     Add_Global_Decl (Ctx.E, TSym, Format_Data_Zero (RLink, TSym, "ptr", Target_Ptr_Align (Ctx)));
                     Add_Global_Decl (Ctx.E, ISym, Format_Data_Item (RLink, ISym, "i32", ".i32 0", Target_Scalar_Align (Ctx, 4)));
                     Emit_Inst (Ctx.E, TA & " = addr " & TSym);
                     Emit_Inst (Ctx.E, "store.ptr " & To_String (Task_Ptr) & ", " & TA & ", align " & Al_Ptr (Ctx));
                     Emit_Inst (Ctx.E, IA & " = addr " & ISym);
                     Emit_Inst (Ctx.E, "store.i32 " & To_String (EIdx_Reg) & ", " & IA & ", align " & Al_I32 (Ctx));
                     Renamed_Entry_Maps.Include (Ctx.Renamed_Entries, Tree_Key (SID),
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
                        Off_I  : Unbounded_String;
                        SK     : constant Unsigned_32 := Tree_Key (SID);
                        Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, SK);
                     begin
                        Emit_Entry_Alloca (Ctx.E, Pair_A & " = alloca array(2, i64), align " & Al_I64 (Ctx));
                        Emit_Store_Entry_Pair (Ctx, Pair_A, To_String (Task_Ptr), To_String (EIdx_Reg), Off_I);
                        Add_Global_Decl (Ctx.E, TSym, Format_Data_Zero ("", TSym, "ptr", Target_Ptr_Align (Ctx)));
                        Add_Global_Decl (Ctx.E, ISym, Format_Data_Item ("", ISym, "i32", ".i32 0", Target_Scalar_Align (Ctx, 4)));
                        Emit_Inst (Ctx.E, TA & " = addr " & TSym);
                        Emit_Inst (Ctx.E, "store.ptr " & To_String (Task_Ptr) & ", " & TA & ", align " & Al_Ptr (Ctx));
                        Emit_Inst (Ctx.E, IA & " = addr " & ISym);
                        Emit_Inst (Ctx.E, "store.i32 " & To_String (EIdx_Reg) & ", " & IA & ", align " & Al_I32 (Ctx));
                        Maybe_Spill_To_Frame (Ctx, Cap_Sl, Pair_A);
                        Renamed_Entry_Maps.Include (Ctx.Renamed_Entries, SK,
                          (Task_Sym      => To_Unbounded_String (Pair_A),
                           Idx_Sym       => Off_I,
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
        and then KIND (SID) /= DN_GENERIC_ID and then Subp_Maps.Contains (Ctx.Subps, Tree_Key (SID))
        and then not Subp_Maps.Element (Ctx.Subps, Tree_Key (SID)).Is_C_Interface
        and then not U32_Sets.Contains (Ctx.No_Elab_Check_Subps, Tree_Key (SID))
      then
         declare
            SK       : constant Unsigned_32 := Tree_Key (SID);
            SI       : Subp_Info := Subp_Maps.Element (Ctx.Subps, SK);
            Exp_Flg  : constant Boolean :=
              (Ctx.Has_Stubs or else Ctx.In_Local_Subu_Pkg) and then Length (Ctx.Gen_Inst_Tag) = 0;
            Use_Disp : constant Boolean := Exp_Flg and then not Is_Library_Level (SID);
            GSym     : constant String :=
              Subp_Elab_Flag_Sym (Ctx, SID, Pir_Name => Sel_Str (Exp_Flg, To_String (SI.Pir_Name), ""));
            Link_F   : constant String := A83_Strings.Sel_Str (Exp_Flg, "export ", "");
         begin
            if Use_Disp and then Ctx.Cur_Subp_Key /= 0 then
               declare
                  SLoc   : constant String := Next_Reg (Ctx.E, "sel");
                  Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, SK);
               begin
                  Emit_Entry_Alloca (Ctx.E, SLoc & " = alloca i8, align 1");
                  Emit_Inst (Ctx.E, "store.i8 0, " & SLoc & ", align 1");
                  Maybe_Spill_To_Frame (Ctx, Cap_Sl, SLoc);
                  Emit_Display_Push_Slot (Ctx, GSym, SLoc, "ae");
                  SI.Elab_Is_Local   := True;
                  SI.Elab_Is_Display := True;
                  SI.Elab_Owner      := Ctx.Cur_Subp_Key;
                  SI.Elab_Cap_Slot   := Cap_Sl;
                  SI.Elab_Local_Ptr  := To_Unbounded_String (SLoc);
               end;
            elsif Use_Disp then
               declare
                  GA : constant String := Emit_Display_Alloc_Push (Ctx, GSym, 1, "ae");
               begin
                  Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                  SI.Elab_Is_Local   := False;
                  SI.Elab_Is_Display := True;
                  SI.Elab_Owner      := 0;
                  SI.Elab_Cap_Slot   := 0;
                  SI.Elab_Local_Ptr  := Null_Unbounded_String;
               end;
            else
               declare
                  GA : constant String := Next_Reg (Ctx.E, "sea");
               begin
                  if not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                     declare
                        SLoc   : constant String := Next_Reg (Ctx.E, "sel");
                        Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, SK);
                     begin
                        Emit_Entry_Alloca (Ctx.E, SLoc & " = alloca i8, align 1");
                        Emit_Inst (Ctx.E, "store.i8 0, " & SLoc & ", align 1");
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
                  SI.Elab_Is_Display := False;
                  Add_Global_Decl (Ctx.E, GSym, Format_Data_Item (Link_F, GSym, "i8", ".i8 0", 1));
                  Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                  Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
               end;
            end if;
            SI.Elab_Flag := To_Unbounded_String (GSym);
            Subp_Maps.Replace (Ctx.Subps, SK, SI);
         end;
      end if;
   end Emit_Subprog_Entry_Decl;

   procedure Emit_Package_Decl_Item
     (Ctx        : Context;
      Item       : TREE;
      Item_S     : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean)
   is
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
         return;
      end if;

      declare
         Hdr          : constant TREE := D (AS_HEADER, Item);
         Has_Stub_Bdy : Boolean := False;
         Has_Any_Bdy  : Boolean := U32_Sets.Contains (Ctx.Pkgs_With_Bodies, Tree_Key (PID));
      begin
         -- Check if this local package has a body (or SEPARATE body stub) in this declarative part
         if not Is_Void_Tree (Item_S) then
            declare
               SL   : SEQ_TYPE := LIST (Item_S);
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
               Exp_1   : constant Boolean := Sel_Bool (Is_Global, Export_All, Has_Stub_Bdy);
               Exp_2   : constant Boolean := Exp_1;
            begin
               -- LRM 9.3(2): only a package WITH a body activates its tasks at the package body's begin;
               -- a bodyless package defers task activation to the enclosing declarative part's begin!
               if Has_Any_Bdy or else Nested_Needs_Bdy then
                  if Has_Stub_Bdy or else (Nested_Needs_Bdy and then Is_Global) then
                     Gid := Integer_64 (Lib_Binder.Lib_Pkg_Task_Group_Id (A83_Strings.To_Upper (Qualified_Ada_Name (PID))));
                     I64_Maps.Include (Ctx.Pkg_Task_Groups, Tree_Key (PID), Gid);
                  else
                     Gid := Ctx.Next_Task_Group_Id;
                     Ctx.Next_Task_Group_Id := Ctx.Next_Task_Group_Id + 1;
                     I64_Maps.Include (Ctx.Pkg_Task_Groups, Tree_Key (PID), Gid);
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
   end Emit_Package_Decl_Item;

   procedure Emit_Package_Body_Item
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : in out Boolean)
   is
      Orig_PID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
      PID      : constant TREE := Canonical_Def (Subst_Tree (Ctx, Orig_PID));
      Bdy      : TREE := D (AS_BODY, Item);
   begin
      -- Inline separate nested package subunit inside a generic body (LRM 10.2/12.3)
      if KIND (PID) /= DN_GENERIC_ID and then not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_STUB then
         declare
            Sub_P : constant TREE := Find_Gen_Subunit_Body (Ctx, Item);
         begin
            if not Is_Void_Tree (Sub_P) then
               Bdy := D (AS_BODY, Sub_P);
            end if;
         end;
      end if;

      if KIND (PID) = DN_GENERIC_ID then
         Emit_Mark_Generic_Body_Elab (Ctx, PID);
      elsif not Is_Void_Tree (Bdy) and then KIND (Bdy) = DN_BLOCK_BODY then
         Scan_Readonly_Body_Vars (Ctx, Bdy);
         declare
            Sub_Dyn   : Boolean;
            Bdy_Has_T : constant Boolean := Item_List_Has_Tasks (Ctx, D (AS_ITEM_S, Bdy));
            Saved_G   : constant Integer_64 := Ctx.Cur_Task_Group_Id;
            Gid       : Integer_64 := 0;
         begin
            if I64_Maps.Contains (Ctx.Pkg_Task_Groups, Tree_Key (PID)) then
               Gid := I64_Maps.Element (Ctx.Pkg_Task_Groups, Tree_Key (PID));
               I64_Maps.Delete (Ctx.Pkg_Task_Groups, Tree_Key (PID));
            elsif Is_Global and then KIND (PID) = DN_PACKAGE_ID
              and then not Is_Void_Tree (D (SM_SPEC, PID))
              and then KIND (D (SM_SPEC, PID)) = DN_PACKAGE_SPEC
              and then (Item_List_Has_Tasks (Ctx, D (AS_DECL_S1, D (SM_SPEC, PID)))
                        or else Item_List_Has_Tasks (Ctx, D (AS_DECL_S2, D (SM_SPEC, PID)))
                        or else Bdy_Has_T)
            then
               -- P3-4.9: Nested package inside separately-compiled enclosing library package spec
               Gid := Integer_64 (Lib_Binder.Lib_Pkg_Task_Group_Id (A83_Strings.To_Upper (Qualified_Ada_Name (PID))));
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
               Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S1, PSpec), Force_Subunit_Extern => True);
               Pre_Reg_Nested_Items (Ctx, D (AS_DECL_S2, PSpec), Force_Subunit_Extern => True);
            end if;
            Add_Extern_Func (Ctx.E, Elab_S, ".proc extern " & Elab_S & " () : void, cc ""internal""");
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
                  Push_Handler (Ctx, L_Unw);
                  Emit_Call_Or_Invoke (Ctx, Elab_S, "", "", Dummy);
                  Handler_Vecs.Delete_Last (Ctx.Handlers);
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
   end Emit_Package_Body_Item;

   procedure Emit_Task_Decl_Item
     (Ctx        : Context;
      Item       : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Src      : constant TREE := D (AS_SOURCE_NAME, Item);
      TS_Check : constant TREE := Extract_Task_Spec_From_Decl (Ctx, Src, Apply_Subst => True, Resolve => True);
   begin
      -- LRM 3.9: track task body elaboration flag (c39008a/b/c, c93007a); P3-4.3: stack-local for local tasks!
      if Ctx.Enable_Checks
        and then not Is_Void_Tree (TS_Check) and then KIND (TS_Check) = DN_TASK_SPEC
        and then Task_Maps.Contains (Ctx.Tasks, Tree_Key (TS_Check))
      then
         declare
            TK       : constant Unsigned_32 := Tree_Key (TS_Check);
            TI       : Task_Info := Task_Maps.Element (Ctx.Tasks, TK);
            Is_Gb_T  : constant Boolean :=
              Length (Ctx.Gen_Export_Pfx) > 0 and then Is_Global and then not Is_Library_Level (Src);
            Is_Sep_T : constant Boolean :=
              not Is_Void_Tree (Src) and then Length (Ctx.Gen_Inst_Tag) = 0
              and then not Ctx.In_Gen_Body and then not Is_Library_Level (Src)
              and then (Ctx.Has_Stubs or else Ctx.In_Local_Subu_Pkg);
            Is_Exp_T : constant Boolean :=
              (Is_Global and then Export_All and then Is_Library_Level (Src)) or else Is_Gb_T or else Is_Sep_T;
            Link_T   : constant String := A83_Strings.Sel_Str (Is_Exp_T, "export ", "");
            GSym_U   : Unbounded_String;
         begin
            if Is_Gb_T then
               GSym_U := To_Unbounded_String (Gen_Body_Export_Sym (To_String (Ctx.Gen_Export_Pfx), Qualified_Ada_Name (Src), GBK_Task_Elab));
            elsif Is_Exp_T then
               GSym_U := To_Unbounded_String ("@ada_telab__" & Qualified_Ada_Name (Src));
            else
               GSym_U := To_Unbounded_String ("@ada_telab_" & Tree_Key_Str (TS_Check) & To_String (Ctx.Gen_Inst_Tag));
            end if;
            declare
               GSym : constant String := To_String (GSym_U);
            begin
               if Is_Sep_T and then Ctx.Cur_Subp_Key /= 0 then
                  declare
                     TLoc   : constant String := Next_Reg (Ctx.E, "tel");
                     Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, TK);
                  begin
                     Emit_Entry_Alloca (Ctx.E, TLoc & " = alloca i8, align 1");
                     Emit_Inst (Ctx.E, "store.i8 0, " & TLoc & ", align 1");
                     Maybe_Spill_To_Frame (Ctx, Cap_Sl, TLoc);
                     Emit_Display_Push_Slot (Ctx, GSym, TLoc, "te");
                     TI.Elab_Flag       := To_Unbounded_String (TLoc);
                     TI.Elab_Is_Local   := True;
                     TI.Elab_Is_Display := True;
                     TI.Elab_Owner      := Ctx.Cur_Subp_Key;
                     TI.Elab_Cap_Slot   := Cap_Sl;
                     TI.Elab_Fallback   := GSym_U;
                     Task_Maps.Replace (Ctx.Tasks, TK, TI);
                  end;
               elsif Is_Sep_T then
                  declare
                     GA : constant String := Emit_Display_Alloc_Push (Ctx, GSym, 1, "te");
                  begin
                     Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                     TI.Elab_Flag       := GSym_U;
                     TI.Elab_Is_Local   := False;
                     TI.Elab_Is_Display := True;
                     TI.Elab_Owner      := 0;
                     TI.Elab_Cap_Slot   := 0;
                     TI.Elab_Fallback   := Null_Unbounded_String;
                     Task_Maps.Replace (Ctx.Tasks, TK, TI);
                  end;
               elsif not Is_Global and then Ctx.Cur_Subp_Key /= 0 then
                  declare
                     TLoc   : constant String := Next_Reg (Ctx.E, "tel");
                     GA     : constant String := Next_Reg (Ctx.E, "tea");
                     Cap_Sl : constant Natural := Lookup_Captured_Slot (Ctx, TK);
                  begin
                     Emit_Entry_Alloca (Ctx.E, TLoc & " = alloca i8, align 1");
                     Emit_Inst (Ctx.E, "store.i8 0, " & TLoc & ", align 1");
                     Maybe_Spill_To_Frame (Ctx, Cap_Sl, TLoc);
                     Add_Global_Decl (Ctx.E, GSym, Format_Data_Item ("", GSym, "i8", ".i8 0", 1));
                     Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                     Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                     TI.Elab_Flag       := To_Unbounded_String (TLoc);
                     TI.Elab_Is_Local   := True;
                     TI.Elab_Is_Display := False;
                     TI.Elab_Owner      := Ctx.Cur_Subp_Key;
                     TI.Elab_Cap_Slot   := Cap_Sl;
                     TI.Elab_Fallback   := GSym_U;
                     Task_Maps.Replace (Ctx.Tasks, TK, TI);
                  end;
               else
                  declare
                     GA : constant String := Next_Reg (Ctx.E, "tea");
                  begin
                     Add_Global_Decl (Ctx.E, GSym, Format_Data_Item (Link_T, GSym, "i8", ".i8 0", 1));
                     Emit_Inst (Ctx.E, GA & " = addr " & GSym);
                     Emit_Inst (Ctx.E, "store.i8 0, " & GA & ", align 1");
                     TI.Elab_Flag       := GSym_U;
                     TI.Elab_Is_Local   := False;
                     TI.Elab_Is_Display := False;
                     TI.Elab_Owner      := 0;
                     TI.Elab_Cap_Slot   := 0;
                     TI.Elab_Fallback   := Null_Unbounded_String;
                     Task_Maps.Replace (Ctx.Tasks, TK, TI);
                  end;
               end if;
            end;
         end;
      end if;

      -- P3-4.10: Elaborate & save dynamic entry family bounds/base/count ONCE at DN_TASK_DECL
      if not Is_Void_Tree (TS_Check) and then KIND (TS_Check) = DN_TASK_SPEC
        and then not Is_Void_Tree (D (SM_DECL_S, TS_Check))
      then
         declare
            TK_E        : constant Unsigned_32 := Tree_Key (TS_Check);
            Has_Dyn_E   : constant Boolean :=
              Task_Maps.Contains (Ctx.Tasks, TK_E) and then Task_Maps.Element (Ctx.Tasks, TK_E).Has_Dyn_Entries;
            Is_Exp_EF   : constant Boolean := Should_Export_Global (Ctx, Is_Global, Export_All, Src);
            EF_Link     : constant String := A83_Strings.Sel_Str (Is_Exp_EF, "export ", "");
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
                     EID             : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, EN));
                     EK_E            : constant Unsigned_32 := Tree_Key (EID);
                     Hdr             : constant TREE := D (AS_HEADER, EN);
                     DR              : TREE := CONST_VOID;
                     Has_EI_E        : constant Boolean := Entry_Maps.Contains (Ctx.Entries, EK_E);
                     EI_E            : Entry_Info;
                     Lo64_E, Hi64_E  : Unbounded_String;
                     Have_Dyn_Bounds : Boolean := False;
                     Loc_EF_Reg      : Unbounded_String;
                     Cur_Base32      : Unbounded_String;
                  begin
                     if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_ENTRY then
                        DR := D (AS_DISCRETE_RANGE, Hdr);
                     end if;
                     if Has_EI_E then
                        EI_E := Entry_Maps.Element (Ctx.Entries, EK_E);
                     end if;
                     if Has_Dyn_E and then Has_EI_E then
                        Cur_Base32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Cur_Base), "i64", "i32"));
                        if Is_Local_EF then
                           declare
                              LR    : constant String := Next_Reg (Ctx.E, "efloc");
                              MK_E  : constant Unsigned_32 := Inst_Tagged_Key (EK_E, To_String (Ctx.Gen_Inst_Tag) & "_efb");
                              Cap_S : constant Natural := Lookup_Captured_Slot (Ctx, MK_E);
                              BF_P  : constant String := Next_Reg (Ctx.E, "eflbp");
                           begin
                              Add_Type_Decl (Ctx.E, Format_Agg_Type ("@__ada_ef_loc", "struct", "i64, i64, i32"));
                              Emit_Entry_Alloca (Ctx.E, LR & " = alloca @__ada_ef_loc, align " & Al_I64 (Ctx));
                              Maybe_Spill_To_Frame (Ctx, Cap_S, LR);
                              Emit_Inst (Ctx.E, BF_P & " = field_ptr @__ada_ef_loc, " & LR & ", 2");
                              Emit_Inst (Ctx.E, "store.i32 " & To_String (Cur_Base32) & ", " & BF_P & ", align " & Al_I32 (Ctx));
                              Loc_EF_Reg         := To_Unbounded_String (LR);
                              EI_E.Fam_Is_Local  := True;
                              EI_E.Fam_Owner     := Ctx.Cur_Subp_Key;
                              EI_E.Fam_Cap_Slot  := Cap_S;
                              EI_E.Fam_Local_Reg := Loc_EF_Reg;
                              Entry_Maps.Replace (Ctx.Entries, EK_E, EI_E);
                           end;
                        end if;
                        if Length (EI_E.Fam_Base_Sym) > 0 then
                           declare
                              BSym : constant String := To_String (EI_E.Fam_Base_Sym);
                              BA   : constant String := Next_Reg (Ctx.E, "efbd");
                           begin
                              Add_Global_Decl (Ctx.E, BSym, Format_Data_Item (EF_Link, BSym, "i32", ".i32 0", Target_Scalar_Align (Ctx, 4)));
                              Emit_Inst (Ctx.E, BA & " = addr " & BSym);
                              Emit_Inst (Ctx.E, "store.i32 " & To_String (Cur_Base32) & ", " & BA & ", align " & Al_I32 (Ctx));
                           end;
                        end if;
                     end if;
                     if not Is_Void_Tree (DR) and then KIND (DR) = DN_DISCRETE_SUBTYPE then
                        declare
                           SI_N : constant TREE := D (AS_SUBTYPE_INDICATION, DR);
                           C_N  : TREE := CONST_VOID;
                        begin
                           if KIND (SI_N) = DN_SUBTYPE_INDICATION then
                              C_N := D (AS_CONSTRAINT, SI_N);
                           end if;
                           if not Is_Void_Tree (C_N) and then (KIND (C_N) = DN_RANGE or else KIND (C_N) = DN_RANGE_ATTRIBUTE) then
                              declare
                                 Base_T           : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, SI_N))));
                                 PT_U, Lo_R, Hi_R : Unbounded_String;
                                 Uns_B            : Boolean;
                              begin
                                 Emit_Discrete_Range (Ctx, C_N, PT_U, Lo_R, Hi_R);
                                 Uns_B := Is_Unsigned_Scalar (Base_T, To_String (PT_U));
                                 if Ctx.Enable_Checks then
                                    declare
                                       Non_Null : constant String := Next_Reg (Ctx.E, "efnn");
                                       L_Chk    : constant String := Next_Label (Ctx.E, "efc");
                                       L_Done   : constant String := Next_Label (Ctx.E, "efd");
                                       Le_Op    : constant String := A83_Strings.Sel_Str (Uns_B, "cmp_le_u.", "cmp_le_s.");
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
                                 ST_Def           : TREE;
                                 ST_T             : TREE := CONST_VOID;
                                 PT_U, Lo_R, Hi_R : Unbounded_String;
                              begin
                                 if KIND (SI_N) = DN_SUBTYPE_INDICATION then
                                    ST_Def := Get_Name_Defn (D (AS_NAME, SI_N));
                                 else
                                    ST_Def := Get_Name_Defn (SI_N);
                                 end if;
                                 if not Is_Void_Tree (ST_Def) and then KIND (ST_Def) in CLASS_TYPE_NAME then
                                    ST_T := Subst_Tree (Ctx, D (SM_TYPE_SPEC, ST_Def));
                                 end if;
                                 Emit_Discrete_Range (Ctx, DR, PT_U, Lo_R, Hi_R);
                                 Lo64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (PT_U), ST_T));
                                 Hi64_E := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (PT_U), ST_T));
                                 Have_Dyn_Bounds := True;
                              end;
                           end if;
                        end;
                     elsif not Is_Void_Tree (DR) and then (KIND (DR) = DN_RANGE or else KIND (DR) = DN_RANGE_ATTRIBUTE) then
                        declare
                           PT_U, Lo_R, Hi_R : Unbounded_String;
                           DR_T             : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, DR));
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
                                    Emit_Inst (Ctx.E, "store.i64 " & To_String (Lo64_E) & ", " & LP_L & ", align " & Al_I64 (Ctx));
                                    Emit_Inst (Ctx.E, HP_L & " = field_ptr @__ada_ef_loc, " & To_String (Loc_EF_Reg) & ", 1");
                                    Emit_Inst (Ctx.E, "store.i64 " & To_String (Hi64_E) & ", " & HP_L & ", align " & Al_I64 (Ctx));
                                 end;
                              end if;
                              Add_Global_Decl (Ctx.E, LSym, Format_Data_Item (EF_Link, LSym, "i64", ".i64 0", Target_Scalar_Align (Ctx, 8)));
                              Add_Global_Decl (Ctx.E, HSym, Format_Data_Item (EF_Link, HSym, "i64", ".i64 -1", Target_Scalar_Align (Ctx, 8)));
                              Emit_Inst (Ctx.E, LA & " = addr " & LSym);
                              Emit_Inst (Ctx.E, "store.i64 " & To_String (Lo64_E) & ", " & LA & ", align " & Al_I64 (Ctx));
                              Emit_Inst (Ctx.E, HA & " = addr " & HSym);
                              Emit_Inst (Ctx.E, "store.i64 " & To_String (Hi64_E) & ", " & HA & ", align " & Al_I64 (Ctx));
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
                              Sz_S : Long_Integer := 0;
                              Nxt  : constant String := Next_Reg (Ctx.E, "efnx");
                           begin
                              if EI_E.Fam_Hi >= EI_E.Fam_Lo then
                                 Sz_S := Long_Integer (EI_E.Fam_Hi - EI_E.Fam_Lo + 1);
                              end if;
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
            if Has_Dyn_E and then Task_Maps.Contains (Ctx.Tasks, TK_E) then
               declare
                  TI_E  : Task_Info := Task_Maps.Element (Ctx.Tasks, TK_E);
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
                        Cap_N : constant Natural := Lookup_Captured_Slot (Ctx, MK_N);
                     begin
                        Emit_Entry_Alloca (Ctx.E, Loc_N & " = alloca i32, align " & Al_I32 (Ctx));
                        Maybe_Spill_To_Frame (Ctx, Cap_N, Loc_N);
                        Emit_Inst (Ctx.E, "store.i32 " & Tot & ", " & Loc_N & ", align " & Al_I32 (Ctx));
                        TI_E.Dyn_Is_Local  := True;
                        TI_E.Dyn_Owner     := Ctx.Cur_Subp_Key;
                        TI_E.Dyn_Cap_Slot  := Cap_N;
                        TI_E.Dyn_Local_Reg := To_Unbounded_String (Loc_N);
                        Task_Maps.Replace (Ctx.Tasks, TK_E, TI_E);
                     end;
                  end if;
                  if NSym'Length > 0 then
                     Add_Global_Decl (Ctx.E, NSym, Format_Data_Item (EF_Link, NSym, "i32", ".i32 1", Target_Scalar_Align (Ctx, 4)));
                     Emit_Inst (Ctx.E, NA & " = addr " & NSym);
                     Emit_Inst (Ctx.E, "store.i32 " & Tot & ", " & NA & ", align " & Al_I32 (Ctx));
                  end if;
               end;
            end if;
         end;
      end if;

      -- Single anonymous task object (`task T is ... end T;`): allocate and create task handle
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
                  GSym_U, Link_U : Unbounded_String;
                  Use_Stack_Disp : constant Boolean :=
                    Ctx.Has_Stubs and then Ctx.Cur_Subp_Key /= 0 and then not Is_Library_Level (Can_Id);
                  Use_Heap_Disp  : constant Boolean :=
                    Ctx.In_Local_Subu_Pkg and then not Is_Library_Level (Can_Id);
               begin
                  Resolve_Global_Object_Sym (Ctx, Can_Id, Is_Global, Export_All, GSym_U, Link_U);
                  VInfo.Pir_Type := To_Unbounded_String ("ptr");
                  VInfo.Ada_Type := TS;
                  VInfo.Align    := Target_Ptr_Align (Ctx);
                  if Use_Stack_Disp then
                     declare
                        Reg : constant String := Next_Reg (Ctx.E, "t_" & Sanitize_Ident (Sym_Name (Src)) & "_");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Reg & " = alloca ptr, align " & Al_Ptr (Ctx));
                        Emit_Display_Push_Slot (Ctx, To_String (GSym_U), Reg, "th");
                        Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & Reg & ", align " & Al_Ptr (Ctx));
                        VInfo.Kind          := VK_Local_Alloca;
                        VInfo.Pir_Name      := To_Unbounded_String (Reg);
                        VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
                        VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
                        Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Reg);
                     end;
                  elsif Use_Heap_Disp then
                     declare
                        GA : constant String := Emit_Display_Alloc_Push (Ctx, To_String (GSym_U), Target_Ptr_Bytes (Ctx), "th");
                     begin
                        Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & GA & ", align " & Al_Ptr (Ctx));
                        VInfo.Kind           := VK_Global;
                        VInfo.Is_Display_Sym := True;
                        VInfo.Pir_Name       := GSym_U;
                        VInfo.Owner_Subp     := 0;
                     end;
                  else
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "tga");
                     begin
                        Add_Global_Decl (Ctx.E, To_String (GSym_U),
                          Format_Data_Zero (To_String (Link_U), To_String (GSym_U), "ptr", Target_Ptr_Align (Ctx)));
                        Emit_Inst (Ctx.E, GA & " = addr " & To_String (GSym_U));
                        Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & GA & ", align " & Al_Ptr (Ctx));
                        VInfo.Kind       := VK_Global;
                        VInfo.Pir_Name   := GSym_U;
                        VInfo.Owner_Subp := 0;
                     end;
                  end if;
                  Var_Maps.Include (Ctx.Vars, Key, VInfo);
               end;
            else
               declare
                  Reg : constant String := Next_Reg (Ctx.E, "t_" & Sanitize_Ident (Sym_Name (Src)) & "_");
               begin
                  Emit_Entry_Alloca (Ctx.E, Reg & " = alloca ptr, align " & Al_Ptr (Ctx));
                  Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & Reg & ", align " & Al_Ptr (Ctx));
                  VInfo.Kind          := VK_Local_Alloca;
                  VInfo.Pir_Name      := To_Unbounded_String (Reg);
                  VInfo.Pir_Type      := To_Unbounded_String ("ptr");
                  VInfo.Ada_Type      := TS;
                  VInfo.Align         := Target_Ptr_Align (Ctx);
                  VInfo.Owner_Subp    := Ctx.Cur_Subp_Key;
                  VInfo.Captured_Slot := Lookup_Captured_Slot (Ctx, Key);
                  Var_Maps.Include (Ctx.Vars, Key, VInfo);
                  Maybe_Spill_To_Frame (Ctx, VInfo.Captured_Slot, Reg);
               end;
            end if;
         end;
      end if;
   end Emit_Task_Decl_Item;

   procedure Emit_Task_Body_Item (Ctx : Context; Item : TREE) is
      TB_Id   : constant TREE := D (AS_SOURCE_NAME, Item);
      TS      : TREE := CONST_VOID;
      Did_Set : Boolean := False;
   begin
      if not Is_Void_Tree (TB_Id) then
         TS := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, TB_Id));
      end if;
      if not Is_Void_Tree (TS) and then Task_Maps.Contains (Ctx.Tasks, Tree_Key (TS)) then
         declare
            TI : constant Task_Info := Task_Maps.Element (Ctx.Tasks, Tree_Key (TS));
         begin
            if Length (TI.Elab_Flag) > 0 then
               if TI.Elab_Is_Local then
                  if TI.Elab_Owner = Ctx.Cur_Subp_Key then
                     Emit_Inst (Ctx.E, "store.i8 1, " & To_String (TI.Elab_Flag) & ", align 1");
                  end if;
                  if not TI.Elab_Is_Display and then Length (TI.Elab_Fallback) > 0 then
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
                     GA : constant String := Emit_Sym_Addr (Ctx, To_String (TI.Elab_Flag), TI.Elab_Is_Display, "te1");
                  begin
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
            GSym    : constant String := "@ada_telab__" & Qualified_Ada_Name (TB_Id);
            Is_Disp : constant Boolean := not Is_Library_Level (TB_Id);
            GA      : Unbounded_String;
         begin
            Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
            GA := To_Unbounded_String (Emit_Sym_Addr (Ctx, GSym, Is_Disp, "te1"));
            Emit_Inst (Ctx.E, "store.i8 1, " & To_String (GA) & ", align 1");
         end;
      end if;
      Emit_Task_Body (Ctx, Item);
   end Emit_Task_Body_Item;

   procedure Emit_Subprogram_Body_Item
     (Ctx        : Context;
      Item       : TREE;
      Export_All : Boolean)
   is
      SID : constant TREE := Canonical_Def (Subst_Tree (Ctx, Canonical_Def (D (AS_SOURCE_NAME, Item))));
      Bdy : constant TREE := D (AS_BODY, Item);
   begin
      if KIND (SID) = DN_GENERIC_ID then
         Emit_Mark_Generic_Body_Elab (Ctx, SID);
         return;
      end if;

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
               Raw_SN         : constant TREE := D (AS_SOURCE_NAME, Item);
               Spec_In_Parent : constant Boolean :=
                 Ctx.In_Subunit and then Raw_SN /= SID
                 and then not Is_In_Lib_Pkg_Spec (SID)
                 and then (not Subp_Maps.Contains (Ctx.Subps, SK)
                           or else Length (Subp_Maps.Element (Ctx.Subps, SK).Elab_Flag) = 0);
            begin
               Pre_Register_Subp (Ctx, SID, D (AS_HEADER, Item), Ctx.Cur_Subp_Key, Is_Subunit => True);
               declare
                  SI_S    : Subp_Info := Subp_Maps.Element (Ctx.Subps, SK);
                  GSym    : constant String := Subp_Elab_Flag_Sym (Ctx, SID, Pir_Name => To_String (SI_S.Pir_Name));
                  Is_Disp : constant Boolean := not Is_Library_Level (SID);
               begin
                  if Is_Disp then
                     if Spec_In_Parent then
                        Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                        SI_S.Elab_Flag       := To_Unbounded_String (GSym);
                        SI_S.Elab_Is_Local   := False;
                        SI_S.Elab_Is_Display := True;
                     elsif not SI_S.Elab_Is_Display then
                        if Ctx.Cur_Subp_Key /= 0 then
                           declare
                              SLoc : constant String := Next_Reg (Ctx.E, "sel");
                           begin
                              Emit_Entry_Alloca (Ctx.E, SLoc & " = alloca i8, align 1");
                              Emit_Inst (Ctx.E, "store.i8 0, " & SLoc & ", align 1");
                              Emit_Display_Push_Slot (Ctx, GSym, SLoc, "se");
                              SI_S.Elab_Is_Local   := True;
                              SI_S.Elab_Owner      := Ctx.Cur_Subp_Key;
                              SI_S.Elab_Local_Ptr  := To_Unbounded_String (SLoc);
                           end;
                        else
                           declare
                              Unused_GA : constant String := Emit_Display_Alloc_Push (Ctx, GSym, 1, "se");
                              pragma Warnings (Off, Unused_GA);
                           begin
                              SI_S.Elab_Is_Local := False;
                           end;
                        end if;
                        SI_S.Elab_Flag       := To_Unbounded_String (GSym);
                        SI_S.Elab_Is_Display := True;
                     end if;
                  else
                     if Spec_In_Parent then
                        Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                     else
                        Add_Global_Decl (Ctx.E, GSym, Format_Data_Item ("export", GSym, "i8", ".i8 0", 1));
                     end if;
                     SI_S.Elab_Flag       := To_Unbounded_String (GSym);
                     SI_S.Elab_Is_Local   := False;
                     SI_S.Elab_Is_Display := False;
                  end if;
                  Subp_Maps.Replace (Ctx.Subps, SK, SI_S);
               end;
            end;
         elsif Ctx.Enable_Checks
           and then not Is_Void_Tree (Bdy) and then KIND (Bdy) /= DN_STUB
           and then not U32_Sets.Contains (Ctx.No_Elab_Check_Subps, SK)
           and then (Ctx.In_Lib_Pkg_Body
                     or else (Ctx.In_Subunit and then Ctx.Cur_Subp_Key = 0
                              and then Length (Ctx.Gen_Inst_Tag) = 0))
         then
            declare
               Raw_SN : constant TREE := D (AS_SOURCE_NAME, Item);
            begin
               -- LRM 3.9 / 8.3: A body-only subprogram (no separate spec in package spec or
               -- prior forward declaration) is invisible before its body and outside this body,
               -- so it can never be called unelaborated.
               if Raw_SN /= SID or else Is_In_Lib_Pkg_Spec (SID) then
                  Pre_Register_Subp (Ctx, SID, D (AS_HEADER, Item), Ctx.Cur_Subp_Key,
                    Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
                  declare
                     SI : Subp_Info := Subp_Maps.Element (Ctx.Subps, SK);
                  begin
                     if Length (SI.Elab_Flag) = 0 then
                        if Ctx.In_Subunit then
                           declare
                              Spec_In_Parent : constant Boolean := Raw_SN /= SID and then not Is_In_Lib_Pkg_Spec (SID);
                              GSym           : constant String := Subp_Elab_Flag_Sym (Ctx, SID, Pir_Name => To_String (SI.Pir_Name));
                              Is_Disp        : constant Boolean := not Is_Library_Level (SID);
                           begin
                              if Is_Disp then
                                 if Spec_In_Parent then
                                    Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                                 else
                                    declare
                                       Unused_GA : constant String := Emit_Display_Alloc_Push (Ctx, GSym, 1, "se");
                                       pragma Warnings (Off, Unused_GA);
                                    begin
                                       null;
                                    end;
                                 end if;
                              elsif Spec_In_Parent then
                                 Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "i8", 1));
                              else
                                 Add_Global_Decl (Ctx.E, GSym, Format_Data_Item ("", GSym, "i8", ".i8 0", 1));
                              end if;
                              SI.Elab_Flag       := To_Unbounded_String (GSym);
                              SI.Elab_Is_Local   := False;
                              SI.Elab_Is_Display := Is_Disp;
                              Subp_Maps.Replace (Ctx.Subps, SK, SI);
                           end;
                        else
                           declare
                              GSym : constant String := Subp_Elab_Flag_Sym (Ctx, SID);
                           begin
                              Add_Global_Decl (Ctx.E, GSym, Format_Data_Item ("", GSym, "i8", ".i8 0", 1));
                              SI.Elab_Flag       := To_Unbounded_String (GSym);
                              SI.Elab_Is_Display := False;
                              Subp_Maps.Replace (Ctx.Subps, SK, SI);
                           end;
                        end if;
                     end if;
                  end;
               end if;
            end;
         end if;
         if Subp_Maps.Contains (Ctx.Subps, SK) and then Length (Subp_Maps.Element (Ctx.Subps, SK).Elab_Flag) > 0 then
            declare
               SI_E : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, SK);
            begin
               if SI_E.Elab_Is_Local and then SI_E.Elab_Owner = Ctx.Cur_Subp_Key
                 and then Length (SI_E.Elab_Local_Ptr) > 0
               then
                  Emit_Inst (Ctx.E, "store.i8 1, " & To_String (SI_E.Elab_Local_Ptr) & ", align 1");
                  if not SI_E.Elab_Is_Display then
                     declare
                        GA : constant String := Next_Reg (Ctx.E, "se1");
                     begin
                        Emit_Inst (Ctx.E, GA & " = addr " & To_String (SI_E.Elab_Flag));
                        Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                     end;
                  end if;
               else
                  declare
                     GA : constant String := Emit_Sym_Addr (Ctx, To_String (SI_E.Elab_Flag), SI_E.Elab_Is_Display, "se1");
                  begin
                     Emit_Inst (Ctx.E, "store.i8 1, " & GA & ", align 1");
                  end;
               end if;
            end;
         end if;
      end;
      Emit_Subprogram_Body (Ctx, Item, Is_Exported => Export_All,
        Is_Subunit => (Ctx.In_Subunit or else Ctx.Has_Stubs));
   end Emit_Subprogram_Body_Item;

   -- =========================================================================
   -- Declarative Part Driver (2-pass: specs/generics then bodies/objects)
   -- =========================================================================

   procedure Emit_Decl_Items
     (Ctx        : Context;
      Item_S     : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean;
      Has_Dyn    : out Boolean;
      Only_Item  : TREE := CONST_VOID)
   is
      L           : SEQ_TYPE := MAKE;
      Item        : TREE;
      Done_One    : Boolean;
      Loc_Has_Dyn : Boolean := False;
   begin
      if Is_Void_Tree (Item_S) and then Is_Void_Tree (Only_Item) then
         Has_Dyn := False;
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
         Pre_Reg_Decl_Item (Ctx, Item, Is_Global, Export_All);
      end loop;

      -- Static elaboration-check elision (LRM 3.9): mark subprograms in body-local packages or
      -- forward declarations whose bodies are elaborated in this same declarative list with no
      -- intervening external user code (including inside library package bodies).
      if Is_Void_Tree (Only_Item) and then Ctx.Enable_Checks
        and then not Ctx.Has_Stubs and then not Ctx.In_Subunit and then not Ctx.In_Local_Subu_Pkg
      then
         declare
            Scan_L : SEQ_TYPE := LIST (Item_S);
            Cur_It : TREE;
         begin
            while not IS_EMPTY (Scan_L) loop
               POP (Scan_L, Cur_It);
               if KIND (Cur_It) = DN_PACKAGE_DECL
                 and then Is_Void_Tree (D (AS_UNIT_KIND, Cur_It))
                 and then not Is_Void_Tree (D (AS_HEADER, Cur_It))
                 and then KIND (D (AS_HEADER, Cur_It)) = DN_PACKAGE_SPEC
               then
                  declare
                     PID     : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Cur_It));
                     Hdr     : constant TREE := D (AS_HEADER, Cur_It);
                     Tail_L  : SEQ_TYPE := Scan_L;
                     Mid     : TREE;
                     Clean   : Boolean :=
                       not Is_Void_Tree (PID) and then not Is_In_Lib_Pkg_Spec (PID)
                       and then not Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S1, Hdr))
                       and then not Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_DECL_S2, Hdr));
                     Found_B : Boolean := False;
                  begin
                     while Clean and then not IS_EMPTY (Tail_L) loop
                        POP (Tail_L, Mid);
                        if KIND (Mid) = DN_PACKAGE_BODY
                          and then Canonical_Def (D (AS_SOURCE_NAME, Mid)) = PID
                        then
                           if not Is_Void_Tree (D (AS_BODY, Mid))
                             and then KIND (D (AS_BODY, Mid)) = DN_BLOCK_BODY
                             and then not Stmt_Tree_Can_Exec_User_Code (Ctx, D (AS_ITEM_S, D (AS_BODY, Mid)))
                           then
                              Found_B := True;
                           end if;
                           exit;
                        elsif Stmt_Tree_Can_Exec_User_Code (Ctx, Mid) then
                           Clean := False;
                        end if;
                     end loop;
                     if Clean and then Found_B then
                        Mark_Spec_Subps_No_Elab_Check (Ctx, Hdr);
                     end if;
                  end;
               elsif KIND (Cur_It) = DN_SUBPROG_ENTRY_DECL
                 and then Is_Void_Tree (D (AS_UNIT_KIND, Cur_It))
               then
                  declare
                     SID     : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Cur_It));
                     Tail_L  : SEQ_TYPE := Scan_L;
                     Mid     : TREE;
                     Clean   : Boolean :=
                       not Is_Void_Tree (SID) and then KIND (SID) /= DN_GENERIC_ID
                       and then not Is_In_Lib_Pkg_Spec (SID);
                     Found_B : Boolean := False;
                  begin
                     while Clean and then not IS_EMPTY (Tail_L) loop
                        POP (Tail_L, Mid);
                        if KIND (Mid) = DN_SUBPROGRAM_BODY
                          and then Canonical_Def (D (AS_SOURCE_NAME, Mid)) = SID
                        then
                           if not Is_Void_Tree (D (AS_BODY, Mid))
                             and then KIND (D (AS_BODY, Mid)) /= DN_STUB
                           then
                              Found_B := True;
                           end if;
                           exit;
                        elsif Stmt_Tree_Can_Exec_User_Code (Ctx, Mid) then
                           Clean := False;
                        end if;
                     end loop;
                     if Clean and then Found_B then
                        U32_Sets.Include (Ctx.No_Elab_Check_Subps, Tree_Key (SID));
                     end if;
                  end;
               end if;
            end loop;
         end;
      end if;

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
               Emit_Type_Or_Subtype_Decl (Ctx, Item, Is_Global);
            when DN_VARIABLE_DECL | DN_CONSTANT_DECL =>
               Emit_Object_Decl (Ctx, Item, Is_Global, Export_All, Loc_Has_Dyn);
            when DN_RENAMES_OBJ_DECL =>
               Emit_Renames_Obj_Decl (Ctx, Item, Is_Global, Export_All);
            when DN_ADDRESS =>
               Emit_Deferred_Address_Clause (Ctx, Item);
            when DN_LENGTH_ENUM_REP =>
               Emit_Length_Enum_Rep (Ctx, Item, Is_Global, Export_All);
            when DN_GENERIC_DECL =>
               Emit_Generic_Decl_Elab (Ctx, Item, Is_Global, Export_All);
            when DN_SUBPROG_ENTRY_DECL =>
               Emit_Subprog_Entry_Decl (Ctx, Item, Is_Global, Export_All, Loc_Has_Dyn);
            when DN_PACKAGE_DECL =>
               Emit_Package_Decl_Item (Ctx, Item, Item_S, Is_Global, Export_All, Loc_Has_Dyn);
            when DN_PACKAGE_BODY =>
               Emit_Package_Body_Item (Ctx, Item, Is_Global, Export_All, Loc_Has_Dyn);
            when DN_TASK_DECL =>
               Emit_Task_Decl_Item (Ctx, Item, Is_Global, Export_All);
            when DN_TASK_BODY =>
               Emit_Task_Body_Item (Ctx, Item);
            when DN_SUBPROGRAM_BODY =>
               Emit_Subprogram_Body_Item (Ctx, Item, Export_All);
            when others =>
               null;
         end case;
      end loop;
      Has_Dyn := Loc_Has_Dyn;
   end Emit_Decl_Items;

end Cg_Stmt_Decls;
