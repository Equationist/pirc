-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Composite;
with Cg_Expr_Arrays;
with Cg_Expr_Attr;
with Cg_Expr_Scalar;
with Cg_Expr_Ops; use Cg_Expr_Ops;
with Cg_Expr_RTL; use Cg_Expr_RTL;

package body Cg_Expr_Call is

   procedure Add_Call_Arg (MS : in out Call_Marshal_State; S : String) is
   begin
      if not MS.First_Arg then
         Append (MS.Args_Buf, ", ");
      end if;
      MS.First_Arg := False;
      Append (MS.Args_Buf, S);
   end Add_Call_Arg;

   procedure Emit_Sink_Val
     (Ctx    : Context;
      MS     : in out Call_Marshal_State;
      Val_R  : String;
      Pir_Ty : String;
      Align  : Natural)
   is
   begin
      if Length (MS.Pkt_Reg) > 0 then
         declare
            Fld : constant String := Next_Reg (Ctx.E, "epf");
         begin
            Emit_Inst (Ctx.E, Fld & " = field_ptr " & To_String (MS.Pkt_Type) & ", " & To_String (MS.Pkt_Reg) & ", " & Img (MS.Pkt_FIdx));
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Val_R & ", " & Fld & ", align " & Img (Max_Nat (1, Align)));
            MS.Pkt_FIdx := MS.Pkt_FIdx + 1;
         end;
      else
         Add_Call_Arg (MS, Val_R);
      end if;
   end Emit_Sink_Val;

   function Actual_Needs_Exact_Bounds (Act : TREE; ND_A : Natural) return Boolean is
      Act_U : TREE := Act;
   begin
      while not Is_Void_Tree (Act_U) and then KIND (Act_U) = DN_PARENTHESIZED loop
         Act_U := D (AS_EXP, Act_U);
      end loop;
      return Is_Void_Tree (Act_U)
        or else not (KIND (Act_U) = DN_STRING_LITERAL
                     or else (KIND (Act_U) = DN_AGGREGATE and then not Is_Named_No_Others_Agg (Act_U, ND_A)));
   end Actual_Needs_Exact_Bounds;

   procedure Materialize_Bit_Slice_Actual
     (Ctx  : Context;
      AV   : in out Expr_Val;
      Mode : NODE_NAME;
      MS   : in out Call_Marshal_State)
   is
   begin
      if AV.Is_Bit_Packed and then Length (AV.Bit_Idx_Reg) > 0 then
         declare
            Orig_AV  : constant Expr_Val := AV;
            F_S, L_S : Unbounded_String;
            Cnt_S    : Unbounded_String;
         begin
            Get_Array_Dim_Bounds (Ctx, Orig_AV, 1, F_S, L_S);
            Cnt_S := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_S), To_String (L_S)));
            AV := Emit_Materialize_Bit_Slice (Ctx, Orig_AV);
            if Mode /= DN_IN then
               declare
                  CB : Copy_Back_Item;
               begin
                  CB.Kind        := CBK_Bit_Slice_Out;
                  CB.Dst_Ptr     := Orig_AV.Reg;
                  CB.Dst_Bit_Off := Orig_AV.Bit_Idx_Reg;
                  CB.Tmp_Ptr     := AV.Reg;
                  CB.Count_I64   := Cnt_S;
                  CB_Vecs.Append (MS.Copy_Backs, CB);
               end;
            end if;
         end;
      end if;
   end Materialize_Bit_Slice_Actual;

   procedure Emit_Rec_Disc_Check_Maybe_Rep
     (Ctx     : Context;
      Src_Ptr : String;
      Src_T   : TREE;
      Tgt_T   : TREE)
   is
   begin
      if not Is_Void_Tree (Tgt_T)
        and then KIND (Subst_Resolve_Type (Ctx, Tgt_T)) = DN_CONSTRAINED_RECORD
      then
         if Needs_Record_Rep_Conv (Ctx, Src_T, Tgt_T) then
            declare
               Tmp : constant String :=
                 Emit_Alloc_Record_Rep_Copy (Ctx, Tgt_T, Src_Ptr, Src_T, Discs_Only => True, Reg_Pfx => "rcdc");
            begin
               Emit_Discriminant_Check (Ctx, Tmp, Tgt_T, Is_Access => False);
            end;
         else
            Emit_Discriminant_Check (Ctx, Src_Ptr, Tgt_T, Is_Access => False);
         end if;
      end if;
   end Emit_Rec_Disc_Check_Maybe_Rep;

   procedure Emit_Conv_Chain_Disc_Checks
     (Ctx     : Context;
      Act     : TREE;
      Src_Ptr : String;
      Src_T   : TREE)
   is
      Walk_C : TREE := Act;
   begin
      while not Is_Void_Tree (Walk_C) and then (KIND (Walk_C) = DN_CONVERSION or else KIND (Walk_C) = DN_PARENTHESIZED) loop
         if KIND (Walk_C) = DN_CONVERSION then
            Emit_Rec_Disc_Check_Maybe_Rep (Ctx, Src_Ptr, Src_T, Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_C)));
         end if;
         Walk_C := D (AS_EXP, Walk_C);
      end loop;
   end Emit_Conv_Chain_Disc_Checks;

   function First_Param (Param_L : SEQ_TYPE) return TREE is
      PL    : SEQ_TYPE := Param_L;
      Arg_N : TREE := CONST_VOID;
   begin
      if not IS_EMPTY (PL) then
         POP (PL, Arg_N);
      end if;
      return Arg_N;
   end First_Param;

   procedure Try_Emit_Special_Call
     (Ctx         : Context;
      Call_Node   : TREE;
      Is_Func     : Boolean;
      Param_L     : SEQ_TYPE;
      Res_Type    : TREE;
      Target_Type : TREE;
      Def         : out TREE;
      Invert_Bool : out Boolean;
      Handled     : out Boolean;
      Res         : out Expr_Val)
   is
      L_Def    : TREE := CONST_VOID;
      L_Invert : Boolean := False;
      L_Res    : Expr_Val;
      Des_Node : TREE := D (AS_NAME, Call_Node);

      function Pos_Result_Type (AName : String) return TREE is
         Eff_R : TREE;
      begin
         if AName = "POS" and then not Is_Void_Tree (Target_Type) then
            Eff_R := Subst_Resolve_Type (Ctx, Res_Type);
            if Is_Void_Tree (Eff_R) or else KIND (Eff_R) = DN_UNIVERSAL_INTEGER
              or else KIND (Eff_R) = DN_ANY_INTEGER
            then
               declare
                  Tgt_R : constant TREE := Subst_Resolve_Type (Ctx, Target_Type);
               begin
                  if not Is_Void_Tree (Tgt_R) and then KIND (Tgt_R) = DN_INTEGER then
                     return Subst_Base_Type (Ctx, Target_Type);
                  end if;
               end;
            end if;
         end if;
         return Res_Type;
      end Pos_Result_Type;
   begin
      Def         := CONST_VOID;
      Invert_Bool := False;
      Handled     := False;
      Res         := L_Res;

      while not Is_Void_Tree (Des_Node) and then KIND (Des_Node) = DN_SELECTED loop
         Des_Node := D (AS_DESIGNATOR, Des_Node);
      end loop;

      -- Attribute function call: POS, VAL, SUCC, PRED, IMAGE, VALUE
      if not Is_Void_Tree (Des_Node) and then KIND (Des_Node) = DN_ATTRIBUTE then
         declare
            AName : constant String := Sym_Name (D (AS_USED_NAME_ID, Des_Node));
         begin
            Res := Cg_Expr_Attr.Emit_Discrete_Attr_Op
              (Ctx, AName,
               Cg_Expr_Attr.Resolve_Attr_Prefix_Type (Ctx, D (AS_NAME, Des_Node)),
               Pos_Result_Type (AName), First_Param (Param_L));
            Handled := True;
            return;
         end;
      end if;

      L_Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des_Node)));

      -- 0. Unwrap derived subprograms (DN_DERIVED_SUBPROG) and renamed subprograms (DN_RENAMES_UNIT)
      declare
         Attr_RN : TREE := CONST_VOID;
      begin
         Unwrap_Subp_Def (Ctx, L_Def, Attr_RN);
         if not Is_Void_Tree (Attr_RN) then
            -- Renamed attribute function (e.g. function Next renames T'Succ, T'Image, T'Value)
            declare
               AName : constant String := Sym_Name (D (AS_USED_NAME_ID, Attr_RN));
            begin
               if AName = "POS" or else AName = "VAL" or else AName = "SUCC"
                 or else AName = "PRED" or else AName = "IMAGE" or else AName = "VALUE"
               then
                  Def := L_Def;
                  Res := Cg_Expr_Attr.Emit_Discrete_Attr_Op
                    (Ctx, AName, Cg_Expr_Attr.Resolve_Attr_Prefix_Type (Ctx, D (AS_NAME, Attr_RN)),
                     Pos_Result_Type (AName), First_Param (Param_L));
                  Handled := True;
                  return;
               end if;
            end;
         end if;
      end;

      -- 0b. Renamed enumeration/character literal called as parameterless function
      if not Is_Void_Tree (L_Def) and then (KIND (L_Def) = DN_ENUMERATION_ID or else KIND (L_Def) = DN_CHARACTER_ID) then
         declare
            TI  : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
            Pos : constant Integer := DI (SM_POS, L_Def);
            R   : constant String := Next_Reg (Ctx.E, "ren");
         begin
            Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " " & Img (Pos));
            L_Res.Kind := EK_Scalar; L_Res.Reg := To_Unbounded_String (R);
            L_Res.Pir_Type := TI.Pir_Type; L_Res.Ada_Type := Res_Type; L_Res.Align := TI.Align;
            Def := L_Def; Res := L_Res; Handled := True;
            return;
         end;
      end if;

      -- 1. Built-in operator
      if not Is_Void_Tree (L_Def) and then KIND (L_Def) = DN_BLTN_OPERATOR_ID then
         -- LRM 4.10 (c4a010a): fold exact static universal_real expressions/comparisons from semphase SM_VALUE
         declare
            SV : constant TREE := Safe_SM_Value (Call_Node);
         begin
            if Has_Static_Val (SV) and then not IS_EMPTY (Param_L)
              and then (Is_Float_Type (Res_Type) or else Is_Fixed_Type (Res_Type) or else Is_Discrete_Type (Res_Type))
            then
               Def     := L_Def;
               Res     := Cg_Expr_Scalar.Emit_Static_Scalar_Value (Ctx, SV, Res_Type, Res_Type, "urf");
               Handled := True;
               return;
            end if;
         end;
         declare
            Eff_Op_T : TREE := Res_Type;
            Res_R    : constant TREE := Subst_Resolve_Type (Ctx, Res_Type);
         begin
            if not Is_Void_Tree (Target_Type)
              and then (Is_Void_Tree (Res_R) or else KIND (Res_R) = DN_UNIVERSAL_INTEGER
                        or else KIND (Res_R) = DN_ANY_INTEGER)
            then
               declare
                  Tgt_R : constant TREE := Subst_Resolve_Type (Ctx, Target_Type);
               begin
                  if not Is_Void_Tree (Tgt_R) and then KIND (Tgt_R) = DN_INTEGER then
                     declare
                        BT         : constant TREE := Subst_Base_Type (Ctx, Target_Type);
                        R_Ok, B_St : Boolean := False;
                        R_Lo, R_Hi : Integer_64 := 0;
                        B_Lo, B_Hi : Integer_64 := 0;
                     begin
                        Infer_Static_Int_Range (Ctx, Call_Node, R_Ok, R_Lo, R_Hi);
                        if R_Ok then
                           Get_Discrete_Bounds_Ctx (Ctx, BT, B_St, B_Lo, B_Hi);
                           if B_St and then R_Lo >= B_Lo and then R_Hi <= B_Hi then
                              Eff_Op_T := BT;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
            Def     := L_Def;
            Res     := Emit_Builtin_Op (Ctx, L_Def, Param_L, Eff_Op_T);
            Handled := True;
            return;
         end;
      end if;

      -- Guard non-subprogram targets (e.g. task entries, unhandled renames)
      if Is_Void_Tree (L_Def) or else KIND (L_Def) not in CLASS_SUBPROG_NAME then
         if Is_Func and then not Is_Void_Tree (Res_Type) then
            declare
               TI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
               R  : constant String := Next_Reg (Ctx.E, "ns");
            begin
               if TI.Kind = TK_Scalar then
                  Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " 0");
                  L_Res.Kind := EK_Scalar; L_Res.Reg := To_Unbounded_String (R);
                  L_Res.Pir_Type := TI.Pir_Type; L_Res.Ada_Type := Res_Type; L_Res.Align := TI.Align;
               end if;
            end;
         end if;
         Def := L_Def; Res := L_Res; Handled := True;
         return;
      end if;

      -- 2. Implicit /= on user-defined "=" (unwrap renamings/derived/builtin "=" properly)
      declare
         UD : constant TREE := D (SM_UNIT_DESC, L_Def);
      begin
         if not Is_Void_Tree (UD) and then KIND (UD) = DN_IMPLICIT_NOT_EQ then
            declare
               Eq_Def  : TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_EQUAL, UD)));
               Eq_Attr : TREE := CONST_VOID;
            begin
               Unwrap_Subp_Def (Ctx, Eq_Def, Eq_Attr);
               if not Is_Void_Tree (Eq_Def) and then KIND (Eq_Def) = DN_BLTN_OPERATOR_ID then
                  declare
                     Eq_Call : Expr_Val := Emit_Builtin_Op (Ctx, Eq_Def, Param_L, Res_Type);
                     Inv     : constant String := Next_Reg (Ctx.E, "ineq");
                  begin
                     Emit_Inst (Ctx.E, Inv & " = xor.i8 " & To_String (Eq_Call.Reg) & ", 1");
                     Eq_Call.Reg := To_Unbounded_String (Inv);
                     Def         := L_Def;
                     Res         := Eq_Call;
                     Handled     := True;
                     return;
                  end;
               elsif not Is_Void_Tree (Eq_Def) and then KIND (Eq_Def) in CLASS_SUBPROG_NAME then
                  -- P3-3.9: Delegate to user call path with Def := Eq_Def and Invert_Bool := True
                  L_Def    := Eq_Def;
                  L_Invert := True;
               end if;
            end;
         end if;
      end;

      -- 3. Predefined RTL calls (Text_IO, Calendar, Unchecked_*)
      declare
         RTL_Handled : Boolean := False;
      begin
         Try_Emit_RTL_Call (Ctx, L_Def, Param_L, Res_Type, RTL_Handled, L_Res);
         if RTL_Handled then
            if L_Invert and then L_Res.Kind = EK_Scalar then
               declare
                  Inv : constant String := Next_Reg (Ctx.E, "rineq");
               begin
                  Emit_Inst (Ctx.E, Inv & " = xor." & To_String (L_Res.Pir_Type) & " " & To_String (L_Res.Reg) & ", 1");
                  L_Res.Reg := To_Unbounded_String (Inv);
               end;
            end if;
            Def         := L_Def;
            Invert_Bool := L_Invert;
            Res         := L_Res;
            Handled     := True;
            return;
         end if;
      end;
      Def         := L_Def;
      Invert_Bool := L_Invert;
      Res         := L_Res;
   end Try_Emit_Special_Call;

   procedure Marshal_Record_Actual
     (Ctx      : Context;
      Act      : TREE;
      FT       : TREE;
      FTI      : Type_Info;
      Mode     : NODE_NAME;
      Is_C_ABI : Boolean;
      MS       : in out Call_Marshal_State)
   is
      AV          : Expr_Val;
      Is_Rep_Conv : Boolean := False;
   begin
      if Mode = DN_IN then
         AV := Emit_Expr (Ctx, Act, FT);
         -- P5-R4: Derived subprogram call on derived record with changed representation (IN)
         if Needs_Record_Rep_Conv (Ctx, AV.Ada_Type, FT) then
            declare
               Tmp_I : constant String :=
                 Emit_Alloc_Record_Rep_Copy (Ctx, FT, To_String (AV.Reg), AV.Ada_Type, Reg_Pfx => "rcin");
            begin
               AV.Kind     := EK_Addr;
               AV.Reg      := To_Unbounded_String (Tmp_I);
               AV.Pir_Type := FTI.Pir_Type;
               AV.Ada_Type := FT;
               AV.Align    := Max_Nat (1, FTI.Align);
            end;
         end if;
      else
         -- P3-6.7 / P5-R4 / P6-W3.4: Handle OUT/IN OUT record view conversions (including
         -- intermediate rep-change chains like Base_R(Packed_R(V))) and derived calls
         declare
            In_A           : TREE := Act;
            In_T           : TREE;
            Has_Interm_Rep : Boolean := False;
         begin
            while not Is_Void_Tree (In_A) and then (KIND (In_A) = DN_CONVERSION or else KIND (In_A) = DN_PARENTHESIZED) loop
               if KIND (In_A) = DN_CONVERSION then
                  if Needs_Record_Rep_Conv (Ctx, Subst_Tree (Ctx, D (SM_EXP_TYPE, In_A)), FT) then
                     Has_Interm_Rep := True;
                  end if;
               end if;
               In_A := D (AS_EXP, In_A);
            end loop;
            if not Is_Void_Tree (In_A) then
               In_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, In_A));
            else
               In_T := CONST_VOID;
            end if;
            if Needs_Record_Rep_Conv (Ctx, In_T, FT) then
               declare
                  In_LV : constant Expr_Val := Emit_LValue (Ctx, In_A);
                  Tmp_R : constant String :=
                    Emit_Alloc_Record_Rep_Copy (Ctx, FT, To_String (In_LV.Reg), In_T,
                      Discs_Only => (Mode /= DN_IN_OUT), Reg_Pfx => "rcot");
               begin
                  Is_Rep_Conv := True;
                  AV.Kind     := EK_Addr;
                  AV.Reg      := To_Unbounded_String (Tmp_R);
                  AV.Pir_Type := FTI.Pir_Type;
                  AV.Ada_Type := FT;
                  AV.Align    := Max_Nat (1, FTI.Align);
                  Emit_Conv_Chain_Disc_Checks (Ctx, Act, Tmp_R, FT);
                  declare
                     CB : Copy_Back_Item;
                  begin
                     CB.Kind           := CBK_Rec_Rep_Conv;
                     CB.Tmp_Ptr        := AV.Reg;
                     CB.Dst_Ptr        := In_LV.Reg;
                     CB.Src_T          := FT;
                     CB.Dst_T          := In_T;
                     CB.Check_Dst_Disc :=
                       not Is_Void_Tree (In_T)
                       and then KIND (Subst_Resolve_Type (Ctx, In_T)) = DN_CONSTRAINED_RECORD;
                     CB_Vecs.Append (MS.Copy_Backs, CB);
                  end;
               end;
            elsif Has_Interm_Rep then
               -- Intermediate rep-change conversion whose outer & inner reps match:
               -- bypass Emit_LValue's temp copy so callee writes directly to In_A
               AV := Emit_LValue (Ctx, In_A);
               Emit_Conv_Chain_Disc_Checks (Ctx, Act, To_String (AV.Reg), In_T);
            else
               AV := Emit_LValue (Ctx, Act);
            end if;
         end;
      end if;

      Emit_Discriminant_Check (Ctx, To_String (AV.Reg), FT, Is_Access => False);
      -- P3-3.4 / P5-R4: On record OUT/IN OUT view conversion, verify discriminants across ALL constrained conversions on return
      if (Mode = DN_OUT or else Mode = DN_IN_OUT) and then KIND (Act) = DN_CONVERSION then
         declare
            Walk_A : TREE := Act;

            procedure Append_If_Constrained_Rec (T : TREE) is
            begin
               if not Is_Void_Tree (T) and then KIND (Subst_Resolve_Type (Ctx, T)) = DN_CONSTRAINED_RECORD then
                  declare
                     CB : Copy_Back_Item;
                  begin
                     CB.Kind    := CBK_Post_Disc_Check;
                     CB.Tmp_Ptr := AV.Reg;
                     CB.Dst_T   := T;
                     CB.Src_T   := FT;
                     CB_Vecs.Append (MS.Copy_Backs, CB);
                  end;
               end if;
            end Append_If_Constrained_Rec;
         begin
            while not Is_Void_Tree (Walk_A) and then (KIND (Walk_A) = DN_CONVERSION or else KIND (Walk_A) = DN_PARENTHESIZED) loop
               if KIND (Walk_A) = DN_CONVERSION then
                  Append_If_Constrained_Rec (Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_A)));
               end if;
               Walk_A := D (AS_EXP, Walk_A);
            end loop;
            if not Is_Rep_Conv and then not Is_Void_Tree (Walk_A) then
               Append_If_Constrained_Rec (Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_A)));
            end if;
         end;
      end if;

      Emit_Sink_Val (Ctx, MS, To_String (AV.Reg), "ptr", 8);
      if not Is_C_ABI and then Needs_Constrained_Param (Ctx, FT, Mode) then
         Emit_Sink_Val (Ctx, MS, Emit_Actual_Constrained (Ctx, Act), "i8", 1);
      end if;
   end Marshal_Record_Actual;

   procedure Marshal_Array_Actual
     (Ctx      : Context;
      Act      : TREE;
      FT       : TREE;
      FTI      : Type_Info;
      Mode     : NODE_NAME;
      Is_C_ABI : Boolean;
      MS       : in out Call_Marshal_State)
   is
      AV       : Expr_Val;
      Is_Uncon : constant Boolean :=
        FTI.Kind = TK_Unconstrained_Array
        or else (FTI.Kind = TK_Constrained_Array and then FTI.Is_Dynamic);
      ND_A     : constant Natural := Max_Nat (1, Min_Nat (FTI.NDims, Max_Array_Dims));
   begin
      if Mode = DN_IN then
         AV := Emit_Expr (Ctx, Act, FT);
         if AV.Is_Bit_Packed /= FTI.Is_Bit_Packed then
            AV := Emit_Composite_Conversion (Ctx, AV, FT);
         end if;
         Materialize_Bit_Slice_Actual (Ctx, AV, Mode, MS);
      else
         declare
            In_A            : TREE := Act;
            In_T            : TREE := CONST_VOID;
            Act_T           : TREE := FT;
            Has_Interm_Pack : Boolean := False;
         begin
            if not Is_Void_Tree (Act) and then KIND (Act) in CLASS_EXP then
               Act_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, Act));
            end if;
            while not Is_Void_Tree (In_A) and then (KIND (In_A) = DN_CONVERSION or else KIND (In_A) = DN_PARENTHESIZED) loop
               if KIND (In_A) = DN_CONVERSION then
                  if Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_EXP_TYPE, In_A))).Is_Bit_Packed /= FTI.Is_Bit_Packed then
                     Has_Interm_Pack := True;
                  end if;
               end if;
               In_A := D (AS_EXP, In_A);
            end loop;
            if not Is_Void_Tree (In_A) and then KIND (In_A) in CLASS_EXP then
               In_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, In_A));
            end if;
            if not Is_Void_Tree (In_T) and then Get_Type_Info (Ctx, In_T).Is_Bit_Packed /= FTI.Is_Bit_Packed then
               -- Packed <-> unpacked Boolean array view conversion or derived subprogram call (LRM 4.6, 6.4.1, 13.6)
               declare
                  In_LV  : constant Expr_Val := Emit_LValue (Ctx, In_A);
                  Conv_T : TREE := Act_T;
                  Base_D : constant TREE := Subst_Base_Type (Ctx, In_LV.Ada_Type);
                  CB     : Copy_Back_Item;
               begin
                  if Get_Type_Info (Ctx, Conv_T).Is_Bit_Packed /= FTI.Is_Bit_Packed then
                     Conv_T := FT;
                  end if;
                  AV := Emit_Composite_Conversion (Ctx, In_LV, Conv_T);
                  CB.Kind        := CBK_Packed_Arr_Conv;
                  CB.Dst_Ptr     := In_LV.Reg;
                  CB.Dst_Bit_Off := In_LV.Bit_Idx_Reg;
                  CB.Src_T       := FT;
                  if not Is_Void_Tree (Base_D) then
                     CB.Dst_T := Base_D;
                  else
                     CB.Dst_T := In_LV.Ada_Type;
                  end if;
                  CB.Tmp_Val := AV;
                  CB_Vecs.Append (MS.Copy_Backs, CB);
               end;
            elsif Has_Interm_Pack then
               AV := Emit_LValue (Ctx, In_A);
               declare
                  Walk_A : TREE := Act;
               begin
                  while not Is_Void_Tree (Walk_A) and then (KIND (Walk_A) = DN_CONVERSION or else KIND (Walk_A) = DN_PARENTHESIZED) loop
                     if KIND (Walk_A) = DN_CONVERSION then
                        declare
                           CT_W  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_A));
                           CTI_W : constant Type_Info := Get_Type_Info (Ctx, CT_W);
                        begin
                           if CTI_W.Kind = TK_Constrained_Array then
                              Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, CT_W, CTI_W, AV, Exact_Bounds => False);
                           end if;
                        end;
                     end if;
                     Walk_A := D (AS_EXP, Walk_A);
                  end loop;
               end;
               Materialize_Bit_Slice_Actual (Ctx, AV, Mode, MS);
            else
               AV := Emit_LValue (Ctx, Act);
               Materialize_Bit_Slice_Actual (Ctx, AV, Mode, MS);
            end if;
         end;
      end if;

      if FTI.Kind = TK_Constrained_Array and then FTI.Is_Dynamic then
         -- LRM 6.4.1(5): constrained array formal requires exact bounds match
         declare
            F_Rs, L_Rs : Str_Array_4;
         begin
            for D_Idx in 1 .. ND_A loop
               Emit_Index_Bounds (Ctx, FTI.Dims (D_Idx).Idx_Type, F_Rs (D_Idx), L_Rs (D_Idx));
            end loop;
            Cg_Expr_Arrays.Emit_Constrained_Array_Check
              (Ctx, FT, FTI, AV,
               Exact_Bounds => Actual_Needs_Exact_Bounds (Act, ND_A),
               Dst_Firsts   => F_Rs,
               Dst_Lasts    => L_Rs);
            Emit_Sink_Val (Ctx, MS, To_String (AV.Reg), "ptr", 8);
            if not Is_C_ABI then
               for D_Idx in 1 .. ND_A loop
                  Emit_Sink_Val (Ctx, MS, To_String (F_Rs (D_Idx)), "i64", 8);
                  Emit_Sink_Val (Ctx, MS, To_String (L_Rs (D_Idx)), "i64", 8);
               end loop;
            end if;
         end;
      elsif Is_Uncon then
         Emit_Sink_Val (Ctx, MS, To_String (AV.Reg), "ptr", 8);
         if not Is_C_ABI then
            for D_Idx in 1 .. ND_A loop
               declare
                  F_R, L_R : Unbounded_String;
               begin
                  Get_Array_Dim_Bounds (Ctx, AV, D_Idx, F_R, L_R);
                  Emit_Sink_Val (Ctx, MS, To_String (F_R), "i64", 8);
                  Emit_Sink_Val (Ctx, MS, To_String (L_R), "i64", 8);
               end;
            end loop;
         end if;
      else
         Cg_Expr_Arrays.Emit_Constrained_Array_Check
           (Ctx, FT, FTI, AV,
            Exact_Bounds => Actual_Needs_Exact_Bounds (Act, ND_A));
         Emit_Sink_Val (Ctx, MS, To_String (AV.Reg), "ptr", 8);
      end if;
   end Marshal_Array_Actual;

   procedure Marshal_Param_List
     (Ctx      : Context;
      Spec_N   : TREE;
      Is_C_ABI : Boolean;
      Param_L  : SEQ_TYPE;
      MS       : in out Call_Marshal_State)
   is
      Is_Entry : constant Boolean := Length (MS.Pkt_Reg) > 0;
   begin
      if Is_Void_Tree (Spec_N) then
         return;
      end if;

      -- Walk formal parameters in lockstep with actuals (shared by subprogram & task entry calls)
      declare
         PS : constant TREE := D (AS_PARAM_S, Spec_N);
         FL : SEQ_TYPE := MAKE;
         AL : SEQ_TYPE := Param_L;
         FP : TREE;
      begin
         if not Is_Void_Tree (PS) then
            FL := LIST (PS);
         end if;
         while not IS_EMPTY (FL) loop
            POP (FL, FP);
            declare
               Mode : constant NODE_NAME := KIND (FP);
               FNS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, FP));
               FID  : TREE;
               Act  : TREE;
            begin
               while not IS_EMPTY (FNS) loop
                  POP (FNS, FID);
                  if not IS_EMPTY (AL) then
                     POP (AL, Act);
                     if KIND (Act) = DN_ASSOC or else KIND (Act) = DN_NAMED then
                        Act := D (AS_EXP, Act);
                     end if;
                  else
                     Act := D (SM_INIT_EXP, FID);
                  end if;
                  declare
                     FT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, FID));
                     FTI : constant Type_Info := Get_Type_Info (Ctx, FT);
                  begin
                     if FTI.Kind = TK_Unconstrained_Array or else FTI.Kind = TK_Constrained_Array then
                        Marshal_Array_Actual (Ctx, Act, FT, FTI, Mode, Is_C_ABI, MS);
                     elsif FTI.Kind = TK_Record then
                        Marshal_Record_Actual (Ctx, Act, FT, FTI, Mode, Is_C_ABI, MS);
                     elsif not Is_Entry and then Is_Task_Type (FT) and then (Mode = DN_OUT or else Mode = DN_IN_OUT) then
                        -- LRM 6.2(5): task types are ALWAYS passed by reference (never copy-in/copy-out zeroed)
                        declare
                           Task_A : TREE := Act;
                        begin
                           while not Is_Void_Tree (Task_A) and then (KIND (Task_A) = DN_CONVERSION or else KIND (Task_A) = DN_PARENTHESIZED) loop
                              Task_A := D (AS_EXP, Task_A);
                           end loop;
                           declare
                              LV : constant Expr_Val := Emit_LValue (Ctx, Task_A);
                           begin
                              Add_Call_Arg (MS, To_String (LV.Reg));
                           end;
                        end;
                     elsif Mode = DN_OUT or else Mode = DN_IN_OUT then
                        -- LRM 6.4.1(3-4): unified scalar/access OUT & IN OUT via Scalar_Target
                        -- (handles DN_CONVERSION chains, bitfields, SM_REP enums, variant checks, pragma Shared)
                        declare
                           Tgt      : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Act);
                           Al_F     : constant Natural := Max_Nat (1, FTI.Align);
                           Tmp_Slot : Unbounded_String;
                           CB       : Copy_Back_Item;
                        begin
                           if Is_Entry then
                              declare
                                 Fld : constant String := Next_Reg (Ctx.E, "epf");
                              begin
                                 Emit_Inst (Ctx.E, Fld & " = field_ptr " & To_String (MS.Pkt_Type) & ", " & To_String (MS.Pkt_Reg) & ", " & Img (MS.Pkt_FIdx));
                                 MS.Pkt_FIdx := MS.Pkt_FIdx + 1;
                                 Tmp_Slot := To_Unbounded_String (Fld);
                              end;
                           else
                              declare
                                 Slot : constant String := Next_Reg (Ctx.E, "iot");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Slot & " = alloca " & To_String (FTI.Pir_Type) & ", align " & Img (Al_F));
                                 Tmp_Slot := To_Unbounded_String (Slot);
                              end;
                           end if;
                           if Mode = DN_IN_OUT then
                              declare
                                 In_V : constant String :=
                                   Emit_Load_Scalar_Target (Ctx, Tgt, FT, To_String (FTI.Pir_Type), Src_Exp => Act);
                              begin
                                 Cg_Expr_Scalar.Emit_Store_Scalar_Encoded (Ctx, In_V, To_String (FTI.Pir_Type), FT, To_String (Tmp_Slot), Al_F);
                              end;
                           elsif not Is_Entry then
                              declare
                                 PT : constant String := To_String (FTI.Pir_Type);
                              begin
                                 if PT = "i8" or else PT = "i16" or else PT = "i32" or else PT = "i64" or else PT = "ptr" then
                                    Emit_Inst (Ctx.E, "store." & PT & " 0, " & To_String (Tmp_Slot) & ", align " & Img (Al_F));
                                 elsif PT = "f32" or else PT = "f64" then
                                    Emit_Inst (Ctx.E, "store." & PT & " 0.0, " & To_String (Tmp_Slot) & ", align " & Img (Al_F));
                                 else
                                    Emit_Inst (Ctx.E, "memset " & To_String (Tmp_Slot) & ", 0, " & Img (Max_Nat (1, FTI.Byte_Size)) & ", align " & Img (Al_F));
                                 end if;
                              end;
                           end if;
                           CB.Kind       := CBK_Scalar_Out;
                           CB.Tgt        := Tgt;
                           CB.Tmp_Ptr    := Tmp_Slot;
                           CB.Src_Pir    := FTI.Pir_Type;
                           CB.Src_Align  := Al_F;
                           CB.Src_T      := FT;
                           CB.Was_In_Out := (Mode = DN_IN_OUT);
                           CB_Vecs.Append (MS.Copy_Backs, CB);
                           if not Is_Entry then
                              Add_Call_Arg (MS, To_String (Tmp_Slot));
                           end if;
                        end;
                     else
                        declare
                           AV    : constant Expr_Val := Emit_Expr (Ctx, Act, FT);
                           SP    : constant String := To_String (AV.Pir_Type);
                           DP    : constant String := To_String (FTI.Pir_Type);
                           Reg_S : constant String :=
                             Emit_Typed_Scalar_Convert
                               (Ctx, To_String (AV.Reg), AV.Ada_Type, SP, FT, DP,
                                Check_Range => True, Src_Exp => Act);
                        begin
                           Emit_Discriminant_Check (Ctx, Reg_S, FT, Is_Access => True);
                           if Is_Entry then
                              Emit_Sink_Val (Ctx, MS, Reg_S, DP, FTI.Align);
                           elsif Is_C_ABI then
                              Add_Call_Arg (MS, Emit_Mem_Encode_Scalar (Ctx, Reg_S, DP, FT));
                           else
                              Add_Call_Arg (MS, Reg_S);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;
         end loop;
      end;
   end Marshal_Param_List;

   procedure Marshal_Entry_Params
     (Ctx          : Context;
      Entry_Header : TREE;
      Param_L      : SEQ_TYPE;
      Pkt_Reg      : String;
      Pkt_Type     : String;
      MS           : in out Call_Marshal_State)
   is
   begin
      MS.Pkt_Reg  := To_Unbounded_String (Pkt_Reg);
      MS.Pkt_Type := To_Unbounded_String (Pkt_Type);
      MS.Pkt_FIdx := 0;
      CB_Vecs.Clear (MS.Copy_Backs);
      Marshal_Param_List (Ctx, Entry_Header, Is_C_ABI => False, Param_L => Param_L, MS => MS);
   end Marshal_Entry_Params;

   procedure Emit_Call_Copy_Backs
     (Ctx : Context;
      MS  : Call_Marshal_State)
   is
   begin
      -- Pass 1: run all post-call view-conversion discriminant checks BEFORE writing back
      for I in 0 .. CB_Vecs.Last_Index (MS.Copy_Backs) loop
         declare
            CB : constant Copy_Back_Item := CB_Vecs.Element (MS.Copy_Backs, I);
         begin
            if CB.Kind = CBK_Post_Disc_Check then
               Emit_Rec_Disc_Check_Maybe_Rep (Ctx, To_String (CB.Tmp_Ptr), CB.Src_T, CB.Dst_T);
            end if;
         end;
      end loop;
      -- Pass 2: execute all copy-backs (records, scalars, bit-packed slices, packed<->unpacked arrays)
      for I in 0 .. CB_Vecs.Last_Index (MS.Copy_Backs) loop
         declare
            CB : constant Copy_Back_Item := CB_Vecs.Element (MS.Copy_Backs, I);
         begin
            case CB.Kind is
               when CBK_Post_Disc_Check =>
                  null;
               when CBK_Rec_Rep_Conv =>
                  if CB.Check_Dst_Disc then
                     declare
                        DTI   : constant Type_Info := Get_Type_Info (Ctx, CB.Dst_T);
                        Sz_D  : constant Natural := Max_Nat (1, DTI.Byte_Size);
                        Al_D  : constant Natural := Max_Nat (1, DTI.Align);
                        Tmp_D : constant String :=
                          Emit_Alloc_Record_Rep_Copy (Ctx, CB.Dst_T, To_String (CB.Tmp_Ptr), CB.Src_T, Reg_Pfx => "rccd");
                     begin
                        Emit_Discriminant_Check (Ctx, Tmp_D, CB.Dst_T, Is_Access => False);
                        Emit_Inst (Ctx.E, "memcpy " & To_String (CB.Dst_Ptr) & ", " & Tmp_D & ", " & Img (Sz_D) & ", align " & Img (Al_D));
                     end;
                  else
                     Cg_Expr_Composite.Emit_Record_Rep_Copy_Into (Ctx, To_String (CB.Dst_Ptr), CB.Dst_T, To_String (CB.Tmp_Ptr), CB.Src_T);
                  end if;
               when CBK_Scalar_Out =>
                  declare
                     Lv       : constant String := Next_Reg (Ctx.E, "vco");
                     Dec      : Unbounded_String;
                     RT_CB    : constant TREE := Subst_Resolve_Type (Ctx, CB.Src_T);
                     BT_CB    : constant TREE := Base_Of_Type (Ctx, CB.Src_T);
                     Trust_CB : constant Boolean :=
                       CB.Was_In_Out
                       or else (not Is_Void_Tree (RT_CB) and then not Is_Void_Tree (BT_CB)
                                and then RT_CB = BT_CB
                                and then (KIND (RT_CB) = DN_ENUMERATION or else KIND (RT_CB) = DN_INTEGER));
                  begin
                     Emit_Inst (Ctx.E, Lv & " = load." & To_String (CB.Src_Pir) & " " & To_String (CB.Tmp_Ptr) & ", align " & Img (CB.Src_Align));
                     Dec := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, Lv, To_String (CB.Src_Pir), CB.Src_T));
                     Emit_Store_Scalar_Target (Ctx, CB.Tgt, To_String (Dec), To_String (CB.Src_Pir), CB.Src_T,
                       Trust_Src_Range => Trust_CB);
                  end;
               when CBK_Bit_Slice_Out =>
                  Emit_Packed_Bit_Copy
                    (Ctx, To_String (CB.Dst_Ptr), To_String (CB.Dst_Bit_Off),
                     To_String (CB.Tmp_Ptr), "0", To_String (CB.Count_I64), May_Alias => False);
               when CBK_Packed_Arr_Conv =>
                  declare
                     Back_V : constant Expr_Val := Emit_Composite_Conversion (Ctx, CB.Tmp_Val, CB.Dst_T);
                  begin
                     Emit_Copy_Composite (Ctx, To_String (CB.Dst_Ptr), Back_V, CB.Dst_T,
                       Dst_Bit_Off => To_String (CB.Dst_Bit_Off));
                  end;
            end case;
         end;
      end loop;
   end Emit_Call_Copy_Backs;

   procedure Marshal_Call_Params
     (Ctx          : Context;
      SI           : Subp_Info;
      Is_C_ABI     : Boolean;
      Param_L      : SEQ_TYPE;
      MS           : in out Call_Marshal_State;
      Dest_Ret_Buf : String := "")
   is
   begin
      if SI.Needs_SL and then not Is_C_ABI then
         Add_Call_Arg (MS, Emit_Parent_Frame_Ptr (Ctx, SI.Parent_Subp));
      end if;
      if (not Is_C_ABI and then (SI.Ret_Uncon_Arr or else SI.Ret_Composite))
        or else (Is_C_ABI and then SI.Is_Function and then SI.Ret_Composite)
      then
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
         begin
            if SI.Ret_Uncon_Arr then
               declare
                  Tmp : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_C_ABI, "cretdesc", "retdesc"));
               begin
                  Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & Get_Arr_Desc_Type (Ctx, RTI.NDims) & ", align " & Al_Arr_Desc (Ctx));
                  MS.Ret_Buf := To_Unbounded_String (Tmp);
                  Add_Call_Arg (MS, Tmp);
               end;
            elsif not Is_C_ABI or else RTI.Kind = TK_Record or else RTI.Kind = TK_Constrained_Array then
               if Dest_Ret_Buf'Length > 0 then
                  MS.Ret_Buf := To_Unbounded_String (Dest_Ret_Buf);
                  Add_Call_Arg (MS, Dest_Ret_Buf);
               else
                  declare
                     Tmp : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_C_ABI, "cretbuf", "retbuf"));
                  begin
                     Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (RTI.Pir_Type) & ", align " & Img (RTI.Align));
                     MS.Ret_Buf := To_Unbounded_String (Tmp);
                     Add_Call_Arg (MS, Tmp);
                  end;
               end if;
            end if;
         end;
      end if;

      Marshal_Param_List (Ctx, SI.Spec_Node, Is_C_ABI, Param_L, MS);
   end Marshal_Call_Params;

   procedure Emit_Call_And_Unpack_Result
     (Ctx         : Context;
      SI          : Subp_Info;
      Is_C_ABI    : Boolean;
      Res_Type    : TREE;
      Invert_Bool : Boolean;
      MS          : in out Call_Marshal_State;
      Out_Res     : out Expr_Val)
   is
      RV  : Unbounded_String;
      Res : Expr_Val;

      procedure Emit_Subp_Call_Inst (Ret_Pir : String) is
         Sym : constant String := To_String (SI.Pir_Name);
      begin
         if Is_C_ABI and then Str_Str_Maps.Contains (Ctx.C_Extern_Sigs, SI.Pir_Name) then
            declare
               Ret_S   : constant String := A83_Strings.Sel_Str (Ret_Pir'Length = 0, "void", Ret_Pir);
               Ret_Ext : Unbounded_String := Null_Unbounded_String;
               P_Tys   : constant String :=
                 Build_Param_Sig (Ctx, SI.Spec_Node, False, SI.Ret_Composite, SI.Ret_Type, False, Is_C_Interface => True);
               Want_S  : Unbounded_String;
            begin
               if SI.Is_Function and then not SI.Ret_Composite then
                  Ret_Ext := To_Unbounded_String (C_Ret_Ext_Attr (Ctx, SI.Ret_Type));
               end if;
               Want_S := To_Unbounded_String ("(" & P_Tys & ") : " & Ret_S & To_String (Ret_Ext));
               if To_String (Str_Str_Maps.Element (Ctx.C_Extern_Sigs, SI.Pir_Name)) /= To_String (Want_S) then
                  Ctx.C_Sig_Counter := Ctx.C_Sig_Counter + 1;
                  declare
                     Sig_N : constant String := "@__ada_csig_" & Img (Ctx.C_Sig_Counter);
                  begin
                     Add_Type_Decl (Ctx.E, ".sig " & Sig_N & " (" & P_Tys & ") : " & Ret_S & ", cc ""c""" & To_String (Ret_Ext));
                     Emit_Call_Or_Invoke (Ctx, Sym & " : " & Sig_N, To_String (MS.Args_Buf), Ret_Pir, RV);
                     return;
                  end;
               end if;
            end;
         end if;
         Emit_Call_Or_Invoke (Ctx, Sym, To_String (MS.Args_Buf), Ret_Pir, RV);
      end Emit_Subp_Call_Inst;
   begin
      if not SI.Is_Function or else SI.Ret_Composite then
         Emit_Subp_Call_Inst ("");

         -- Unified post-call checks & copy-backs
         Emit_Call_Copy_Backs (Ctx, MS);

         if SI.Ret_Uncon_Arr then
            declare
               RTI     : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
               ND      : constant Natural := Max_Nat (RTI.NDims, 1);
               Desc_Ty : constant String := Get_Arr_Desc_Type (Ctx, ND);
            begin
               Emit_Unpack_Arr_Desc (Ctx, To_String (MS.Ret_Buf), SI.Ret_Type, Res, Desc_Ty => Desc_Ty);
               if not Is_Void_Tree (Res_Type) then
                  declare
                     Res_TI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
                  begin
                     if Res_TI.Is_Bit_Packed /= RTI.Is_Bit_Packed then
                        Res := Emit_Composite_Conversion (Ctx, Res, Res_Type);
                     else
                        Res.Ada_Type    := Res_Type;
                        Res.Is_Fresh_SS := True;
                     end if;
                  end;
               else
                  Res.Ada_Type    := SI.Ret_Type;
                  Res.Is_Fresh_SS := True;
               end if;
               Res.NDims        := ND;
               Res.Is_Fresh_Tmp := True;
            end;
         elsif SI.Ret_Composite then
            declare
               RTI       : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
               Res_T_Eff : TREE := SI.Ret_Type;
               Res_Base  : TREE;
               Res_TI    : Type_Info;
            begin
               if not Is_Void_Tree (Res_Type) then
                  Res_T_Eff := Res_Type;
               end if;
               Res_Base := Subst_Base_Type (Ctx, Res_T_Eff);
               Res_TI   := Get_Type_Info (Ctx, Res_T_Eff);
               if not Is_Void_Tree (Res_Base) and then RTI.Kind = TK_Record
                 and then Needs_Record_Rep_Conv (Ctx, SI.Ret_Type, Res_Base)
               then
                  -- LRM 3.4(6): convert derived function's parent-rep record return into Derived'Base rep
                  declare
                     DRTI : constant Type_Info := Get_Type_Info (Ctx, Res_Base);
                     CBuf : constant String :=
                       Emit_Alloc_Record_Rep_Copy (Ctx, Res_Base, To_String (MS.Ret_Buf), SI.Ret_Type, Reg_Pfx => "rcret");
                  begin
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (CBuf);
                     Res.Pir_Type := DRTI.Pir_Type;
                     if Subst_Base_Type (Ctx, SI.Ret_Type) /= Res_Base then
                        Res.Ada_Type := Res_Base;
                     else
                        Res.Ada_Type := Res_T_Eff;
                     end if;
                     Res.Align        := Max_Nat (1, DRTI.Align);
                     Res.Is_Fresh_Tmp := True;
                  end;
               elsif RTI.Kind = TK_Constrained_Array
                 and then not Is_Void_Tree (Res_Base)
                 and then Subst_Base_Type (Ctx, SI.Ret_Type) /= Res_Base
                 and then Res_TI.Kind = TK_Constrained_Array
               then
                  -- LRM 3.4(6),(12): derived function returning a constrained parent array subtype
                  -- preserves parent subtype's bounds, and converts packed<->unpacked rep if changed
                  declare
                     ND_R : constant Natural := Max_Nat (1, Min_Nat (RTI.NDims, Max_Array_Dims));
                  begin
                     Res.Kind          := EK_Slice;
                     Res.Reg           := MS.Ret_Buf;
                     Res.Pir_Type      := RTI.Pir_Type;
                     Res.Ada_Type      := SI.Ret_Type;
                     Res.Align         := RTI.Align;
                     Res.NDims         := ND_R;
                     Res.Is_Bit_Packed := RTI.Is_Bit_Packed;
                     for D_Idx in 1 .. ND_R loop
                        Emit_Index_Bounds (Ctx, RTI.Dims (D_Idx).Idx_Type,
                                           Res.First_Regs (D_Idx), Res.Last_Regs (D_Idx));
                     end loop;
                     if Res_TI.Is_Bit_Packed /= RTI.Is_Bit_Packed then
                        Res := Emit_Composite_Conversion (Ctx, Res, Res_Base);
                     else
                        Res.Ada_Type := Res_Base;
                     end if;
                     Res.Is_Fresh_Tmp := True;
                  end;
               else
                  Res.Kind     := EK_Addr;
                  Res.Reg      := MS.Ret_Buf;
                  Res.Pir_Type := RTI.Pir_Type;
                  if RTI.Kind = TK_Record
                    and then not Is_Void_Tree (Res_Base)
                    and then Subst_Base_Type (Ctx, SI.Ret_Type) /= Res_Base
                  then
                     Res.Ada_Type := Res_Base;
                  else
                     Res.Ada_Type := Res_T_Eff;
                  end if;
                  Res.Align         := RTI.Align;
                  Res.Is_Bit_Packed := RTI.Is_Bit_Packed;
                  if (RTI.Kind = TK_Constrained_Array or else RTI.Kind = TK_Unconstrained_Array)
                    and then Res_TI.Is_Bit_Packed /= RTI.Is_Bit_Packed
                  then
                     Res.Ada_Type := SI.Ret_Type;
                     Res := Emit_Composite_Conversion (Ctx, Res, Res_T_Eff);
                  end if;
                  Res.Is_Fresh_Tmp := True;
               end if;
            end;
         end if;
      else
         declare
            RTI      : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
            Res_Base : TREE := CONST_VOID;
            Out_PT   : Unbounded_String := RTI.Pir_Type;
            Out_Al   : Natural := RTI.Align;
            Out_AT   : TREE := SI.Ret_Type;
         begin
            if not Invert_Bool and then not Is_Void_Tree (Res_Type) then
               Res_Base := Subst_Base_Type (Ctx, Res_Type);
            end if;
            if Invert_Bool then
               Out_AT := Res_Type;
            end if;
            Emit_Subp_Call_Inst (To_String (RTI.Pir_Type));
            if Is_C_ABI then
               RV := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, To_String (RV), To_String (RTI.Pir_Type), SI.Ret_Type));
            end if;
            if Invert_Bool then
               declare
                  Inv : constant String := Next_Reg (Ctx.E, "ineq");
               begin
                  Emit_Inst (Ctx.E, Inv & " = xor.i8 " & To_String (RV) & ", 1");
                  RV := To_Unbounded_String (Inv);
               end;
            elsif not Is_Void_Tree (Res_Base) then
               -- LRM 3.4(6): convert derived scalar function return to Derived'Base
               -- (handles rescaled fixed-point 'Small and rep-changed scalar widths)
               declare
                  DB_TI  : constant Type_Info := Get_Type_Info (Ctx, Res_Base);
                  SR_Res : constant TREE := Subst_Resolve_Type (Ctx, SI.Ret_Type);
               begin
                  if DB_TI.Kind = TK_Scalar
                    and then ((Is_Fixed_Type (SR_Res) and then Is_Fixed_Type (Res_Base)
                               and then Fixed_Small (SR_Res) /= Fixed_Small (Res_Base))
                              or else To_String (DB_TI.Pir_Type) /= To_String (RTI.Pir_Type))
                  then
                     RV := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert
                          (Ctx, To_String (RV), SI.Ret_Type, To_String (RTI.Pir_Type),
                           Res_Base, To_String (DB_TI.Pir_Type), Check_Range => True));
                     Out_PT := DB_TI.Pir_Type;
                     Out_Al := DB_TI.Align;
                     Out_AT := Res_Base;
                  end if;
               end;
            end if;
            Res.Kind     := EK_Scalar;
            Res.Reg      := RV;
            Res.Pir_Type := Out_PT;
            Res.Ada_Type := Out_AT;
            Res.Align    := Out_Al;
         end;
      end if;
      Out_Res := Res;
   end Emit_Call_And_Unpack_Result;

   function Emit_Subp_Call
     (Ctx          : Context;
      Call_Node    : TREE;
      Is_Func      : Boolean;
      Target_Type  : TREE := (0, 0, 0);
      Dest_Ret_Buf : String := "";
      Dest_Align   : Natural := 0) return Expr_Val
   is
      Param_L     : SEQ_TYPE := MAKE;
      Res_Type    : TREE := CONST_VOID;
      Def         : TREE;
      Invert_Bool : Boolean;
      Handled     : Boolean;
      Res         : Expr_Val;

      function Can_Use_Dest_Ret_Buf
        (SI       : Subp_Info;
         Is_C_ABI : Boolean) return Boolean
      is
      begin
         if Dest_Ret_Buf'Length = 0 or else not SI.Is_Function
           or else not SI.Ret_Composite or else SI.Ret_Uncon_Arr
           or else Is_Void_Tree (Target_Type) or else Is_Void_Tree (SI.Ret_Type)
         then
            return False;
         end if;
         declare
            RTI      : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
            DTI      : constant Type_Info := Get_Type_Info (Ctx, Target_Type);
            Eff_Al   : constant Natural := Sel_Int (Dest_Align > 0, Dest_Align, DTI.Align);
            Ret_Base : constant TREE := Subst_Base_Type (Ctx, SI.Ret_Type);
            Tgt_Base : constant TREE := Subst_Base_Type (Ctx, Target_Type);
         begin
            if Is_C_ABI and then RTI.Kind /= TK_Record and then RTI.Kind /= TK_Constrained_Array then
               return False;
            end if;
            if DTI.Kind /= RTI.Kind
              or else (DTI.Kind /= TK_Constrained_Array and then DTI.Kind /= TK_Record)
              or else DTI.Is_Dynamic or else RTI.Is_Dynamic
              or else DTI.Is_Bit_Packed /= RTI.Is_Bit_Packed
              or else DTI.Byte_Size /= RTI.Byte_Size
              or else DTI.Byte_Size = 0
              or else Eff_Al < RTI.Align
              or else Is_Void_Tree (Ret_Base) or else Ret_Base /= Tgt_Base
            then
               return False;
            end if;
            if not Is_Void_Tree (Res_Type) then
               declare
                  Res_Base : constant TREE := Subst_Base_Type (Ctx, Res_Type);
                  Res_TI   : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
               begin
                  if Res_Base /= Ret_Base or else Res_TI.Is_Bit_Packed /= RTI.Is_Bit_Packed then
                     return False;
                  end if;
                  if RTI.Kind = TK_Record and then Needs_Record_Rep_Conv (Ctx, SI.Ret_Type, Res_Base) then
                     return False;
                  end if;
               end;
            end if;
            if DTI.Kind = TK_Constrained_Array then
               if DTI.NDims /= RTI.NDims or else DTI.NDims = 0 or else DTI.NDims > Max_Array_Dims then
                  return False;
               end if;
               for D_I in 1 .. DTI.NDims loop
                  if not DTI.Dims (D_I).Is_Static or else not RTI.Dims (D_I).Is_Static
                    or else DTI.Dims (D_I).First /= RTI.Dims (D_I).First
                    or else DTI.Dims (D_I).Last /= RTI.Dims (D_I).Last
                  then
                     return False;
                  end if;
               end loop;
               if Ctx.Enable_Checks
                 and then Subst_Resolve_Type (Ctx, RTI.Elem_Type) /= Subst_Resolve_Type (Ctx, DTI.Elem_Type)
               then
                  return False;
               end if;
               return True;
            else
               -- TK_Record: disallow if rep conversion or discriminant check could fail after call
               if Needs_Record_Rep_Conv (Ctx, SI.Ret_Type, Target_Type) then
                  return False;
               end if;
               if Ctx.Enable_Checks
                 and then (KIND (Tgt_Base) = DN_RECORD or else KIND (Tgt_Base) = DN_PRIVATE or else KIND (Tgt_Base) = DN_L_PRIVATE)
                 and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, Tgt_Base))
                 and then not IS_EMPTY (LIST (D (SM_DISCRIMINANT_S, Tgt_Base)))
               then
                  return False;
               end if;
               return True;
            end if;
         end;
      end Can_Use_Dest_Ret_Buf;
   begin
      if Is_Func then
         Res_Type := Subst_Tree (Ctx, D (SM_EXP_TYPE, Call_Node));
      end if;
      if KIND (Call_Node) /= DN_NULLARY_CALL then
         declare
            Norm_S : constant TREE := D (SM_NORMALIZED_PARAM_S, Call_Node);
         begin
            if not Is_Void_Tree (Norm_S) then
               Param_L := LIST (Norm_S);
            else
               declare
                  GA : constant TREE := D (AS_GENERAL_ASSOC_S, Call_Node);
               begin
                  if not Is_Void_Tree (GA) then
                     Param_L := LIST (GA);
                  end if;
               end;
            end if;
         end;
      end if;

      Try_Emit_Special_Call (Ctx, Call_Node, Is_Func, Param_L, Res_Type, Target_Type, Def, Invert_Bool, Handled, Res);
      if Handled then
         return Res;
      end if;

      -- 4. User subprogram call (local, nested, generic instance, or external package)
      declare
         SI       : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Def);
         Is_C_ABI : constant Boolean := SI.Is_C_Interface or else SI.Is_C_Export;
         Use_Dst  : constant Boolean := Can_Use_Dest_Ret_Buf (SI, Is_C_ABI);
         MS       : Call_Marshal_State;
         Call_Res : Expr_Val;
      begin
         if Use_Dst then
            Marshal_Call_Params (Ctx, SI, Is_C_ABI, Param_L, MS, Dest_Ret_Buf => Dest_Ret_Buf);
         else
            Marshal_Call_Params (Ctx, SI, Is_C_ABI, Param_L, MS);
         end if;
         Emit_Call_And_Unpack_Result (Ctx, SI, Is_C_ABI, Res_Type, Invert_Bool, MS, Call_Res);
         return Call_Res;
      end;
   end Emit_Subp_Call;

end Cg_Expr_Call;
