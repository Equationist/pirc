-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Containers.Vectors;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr.Ops; use Cg_Expr.Ops;
with Cg_Expr.RTL; use Cg_Expr.RTL;

package body Cg_Expr.Call is

   function Emit_Subp_Call
     (Ctx       : in out Context;
      Call_Node : TREE;
      Is_Func   : Boolean) return Expr_Val
   is
      Name_Node : constant TREE := D (AS_NAME, Call_Node);
      Des_Node  : TREE := Name_Node;
      Def       : TREE;
      Norm_S    : TREE;
      Param_L           : SEQ_TYPE := MAKE;
      Res_Type          : TREE := CONST_VOID;
      Invert_Bool       : Boolean := False;
      Res               : Expr_Val;
   begin
      while not Is_Void_Tree (Des_Node) and then KIND (Des_Node) = DN_SELECTED loop
         Des_Node := D (AS_DESIGNATOR, Des_Node);
      end loop;
      if Is_Func then
         Res_Type := Subst_Tree (Ctx, D (SM_EXP_TYPE, Call_Node));
      end if;
      if KIND (Call_Node) /= DN_NULLARY_CALL then
         Norm_S := D (SM_NORMALIZED_PARAM_S, Call_Node);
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
      end if;
      -- Resolve prefix of an attribute (supports T'BASE, Pkg.T, objects, components, indexed)
      if KIND (Des_Node) = DN_ATTRIBUTE then
         -- Attribute function call: POS, VAL, SUCC, PRED, IMAGE, VALUE
         declare
            Attr_Id : constant TREE := D (AS_USED_NAME_ID, Des_Node);
            AName   : constant String := Sym_Name (Attr_Id);
            Pfx_N   : constant TREE := D (AS_NAME, Des_Node);
            ET      : constant TREE := Res_Type;
            Arg_N   : TREE := CONST_VOID;
            PL      : SEQ_TYPE := Param_L;

            function Attr_Pfx_Type (P : TREE) return TREE is
            begin
               if Is_Void_Tree (P) then
                  return CONST_VOID;
               elsif KIND (P) = DN_ATTRIBUTE then
                  if Sym_Name (D (AS_USED_NAME_ID, P)) = "BASE" then
                     return Subst_Base_Type (Ctx, Attr_Pfx_Type (D (AS_NAME, P)));
                  end if;
                  return Subst_Tree (Ctx, D (SM_EXP_TYPE, P));
               elsif KIND (P) = DN_SELECTED then
                  declare
                     Des : constant TREE := D (AS_DESIGNATOR, P);
                     Df  : constant TREE := D (SM_DEFN, Des);
                  begin
                     if not Is_Void_Tree (Df) and then KIND (Df) in CLASS_TYPE_NAME then
                        return Subst_Tree (Ctx, D (SM_TYPE_SPEC, Df));
                     end if;
                     return Subst_Tree (Ctx, D (SM_EXP_TYPE, P));
                  end;
               elsif KIND (P) = DN_USED_NAME_ID and then not Is_Void_Tree (D (SM_DEFN, P))
                 and then KIND (D (SM_DEFN, P)) in CLASS_TYPE_NAME
               then
                  return Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (SM_DEFN, P)));
               elsif KIND (P) in CLASS_EXP and then KIND (P) /= DN_USED_NAME_ID and then KIND (P) /= DN_USED_OP then
                  return Subst_Tree (Ctx, D (SM_EXP_TYPE, P));
               else
                  return CONST_VOID;
               end if;
            end Attr_Pfx_Type;
         begin
            if not IS_EMPTY (PL) then
               POP (PL, Arg_N);
            end if;
            return Emit_Discrete_Attr_Op (Ctx, AName, Attr_Pfx_Type (Pfx_N), ET, Arg_N);
         end;
      end if;
      Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des_Node)));

      -- 0. Unwrap derived subprograms (DN_DERIVED_SUBPROG) and renamed subprograms (DN_RENAMES_UNIT)
      declare
         Attr_RN : TREE := CONST_VOID;
      begin
         Unwrap_Subp_Def (Ctx, Def, Attr_RN);
         if not Is_Void_Tree (Attr_RN) then
            -- Renamed attribute function (e.g. function Next renames T'Succ, T'Image, T'Value)
            declare
               Attr_Id  : constant TREE := D (AS_USED_NAME_ID, Attr_RN);
               AName    : constant String := Sym_Name (Attr_Id);
               Pfx_N    : constant TREE := D (AS_NAME, Attr_RN);
               Pfx_Base : constant TREE :=
                 (if not Is_Void_Tree (Pfx_N) and then KIND (Pfx_N) = DN_ATTRIBUTE
                  then D (AS_NAME, Pfx_N) else Pfx_N);
               Pfx_Def  : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx_Base)));
               Pfx_TS   : constant TREE :=
                 (if Is_Void_Tree (Pfx_Def) then CONST_VOID
                  elsif KIND (Pfx_Def) in CLASS_TYPE_NAME
                  then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Pfx_Def))
                  else Subst_Resolve_Type (Ctx, Pfx_Def));
               Arg_N    : TREE := CONST_VOID;
               PL       : SEQ_TYPE := Param_L;
            begin
               if not IS_EMPTY (PL) then POP (PL, Arg_N); end if;
               if AName = "POS" or else AName = "VAL" or else AName = "SUCC"
                 or else AName = "PRED" or else AName = "IMAGE" or else AName = "VALUE"
               then
                  return Emit_Discrete_Attr_Op (Ctx, AName, Pfx_TS, Res_Type, Arg_N);
               end if;
            end;
         end if;
      end;

      -- 0b. Renamed enumeration/character literal called as parameterless function!
      if not Is_Void_Tree (Def) and then (KIND (Def) = DN_ENUMERATION_ID or else KIND (Def) = DN_CHARACTER_ID) then
         declare
            TI  : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
            Pos : constant Integer := DI (SM_POS, Def);
            R   : constant String := Next_Reg (Ctx.E, "ren");
         begin
            Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " " & Img (Pos));
            Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
            Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := TI.Align;
            return Res;
         end;
      end if;

      -- 1. Built-in operator
      if not Is_Void_Tree (Def) and then KIND (Def) = DN_BLTN_OPERATOR_ID then
         -- LRM 4.10 (c4a010a): fold exact static universal_real expressions/comparisons from semphase SM_VALUE
         declare
            SV : constant TREE := Safe_SM_Value (Call_Node);
         begin
            if Has_Static_Val (SV) and then not IS_EMPTY (Param_L) then
               declare
                  A1   : constant TREE := HEAD (Param_L);
                  A1_T : constant TREE :=
                    (if not Is_Void_Tree (A1) and then KIND (A1) in CLASS_EXP
                     then Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, A1))
                     else CONST_VOID);
                  A2_T : TREE := CONST_VOID;
               begin
                  if not IS_EMPTY (TAIL (Param_L)) then
                     declare
                        A2 : constant TREE := HEAD (TAIL (Param_L));
                     begin
                        if not Is_Void_Tree (A2) and then KIND (A2) in CLASS_EXP then
                           A2_T := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, A2));
                        end if;
                     end;
                  end if;
                  if (not Is_Void_Tree (A1_T) and then KIND (A1_T) in DN_UNIVERSAL_REAL | DN_UNIVERSAL_INTEGER)
                    or else (not Is_Void_Tree (A2_T) and then KIND (A2_T) = DN_UNIVERSAL_REAL)
                    or else Is_Discrete_Type (Res_Type)
                    or else Is_Fixed_Type (Res_Type)
                    or else Is_Float_Type (Res_Type)
                  then
                     if Is_Float_Type (Res_Type) or else Is_Fixed_Type (Res_Type) or else Is_Discrete_Type (Res_Type) then
                        return Emit_Static_Scalar_Value (Ctx, SV, Res_Type, Res_Type, "urf");
                     end if;
                  end if;
               end;
            end if;
         end;
         return Emit_Builtin_Op (Ctx, Def, Param_L, Res_Type);
      end if;

      -- Guard non-subprogram targets (e.g. task entries, unhandled renames)
      if Is_Void_Tree (Def) or else KIND (Def) not in CLASS_SUBPROG_NAME then
         if Is_Func and then not Is_Void_Tree (Res_Type) then
            declare
               TI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
               R  : constant String := Next_Reg (Ctx.E, "ns");
            begin
               if TI.Kind = TK_Scalar then
                  Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " 0");
                  Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                  Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := TI.Align;
               end if;
            end;
         end if;
         return Res;
      end if;

      -- 2. Implicit /= on user-defined "=" (unwrap renamings/derived/builtin "=" properly!)
      if KIND (Def) in CLASS_SUBPROG_NAME then
         declare
            UD : constant TREE := D (SM_UNIT_DESC, Def);
         begin
            if not Is_Void_Tree (UD) and then KIND (UD) = DN_IMPLICIT_NOT_EQ then
               declare
                  Eq_Def   : TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_EQUAL, UD)));
                  Eq_Attr  : TREE := CONST_VOID;
                  Eq_Call  : Expr_Val;
                  Inv      : constant String := Next_Reg (Ctx.E, "ineq");
               begin
                  Unwrap_Subp_Def (Ctx, Eq_Def, Eq_Attr);
                  pragma Unreferenced (Eq_Attr);
                  if not Is_Void_Tree (Eq_Def) and then KIND (Eq_Def) = DN_BLTN_OPERATOR_ID then
                     Eq_Call := Emit_Builtin_Op (Ctx, Eq_Def, Param_L, Res_Type);
                     Emit_Inst (Ctx.E, Inv & " = xor.i8 " & To_String (Eq_Call.Reg) & ", 1");
                     Eq_Call.Reg := To_Unbounded_String (Inv);
                     return Eq_Call;
                  elsif not Is_Void_Tree (Eq_Def) and then KIND (Eq_Def) in CLASS_SUBPROG_NAME then
                     -- P3-3.9: Reuse section 4 with Def := Eq_Def and Invert_Bool := True (preserves static link, composite & derived checks!)
                     Def := Eq_Def;
                     Invert_Bool := True;
                  end if;
               end;
            end if;
         end;
      end if;

      -- 3. Predefined RTL calls (Text_IO, Calendar, Unchecked_*)
      declare
         RTL_Handled : Boolean := False;
      begin
         Res := Try_Emit_RTL_Call (Ctx, Def, Param_L, Res_Type, RTL_Handled);
         if RTL_Handled then
            if Invert_Bool and then Res.Kind = EK_Scalar then
               declare
                  Inv : constant String := Next_Reg (Ctx.E, "rineq");
               begin
                  Emit_Inst (Ctx.E, Inv & " = xor." & To_String (Res.Pir_Type) & " " & To_String (Res.Reg) & ", 1");
                  Res.Reg := To_Unbounded_String (Inv);
               end;
            end if;
            return Res;
         end if;
      end;

      -- 4. User subprogram call (local, nested, generic instance, or external package)
      declare
         SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Def);
      begin
         declare
            Args_Buf : Unbounded_String;
            First_A  : Boolean := True;
            Ret_Buf  : Unbounded_String;

            procedure Add_Arg (S : String) is
            begin
               if not First_A then
                  Append (Args_Buf, ", ");
               end if;
               First_A := False;
               Append (Args_Buf, S);
            end Add_Arg;
            Is_C_ABI : constant Boolean := SI.Is_C_Interface or else SI.Is_C_Export;
         begin
            if SI.Needs_SL and then not Is_C_ABI then
               Add_Arg (Emit_Parent_Frame_Ptr (Ctx, SI.Parent_Subp));
            end if;
            if not Is_C_ABI then
               if SI.Ret_Uncon_Arr then
                  declare
                     RTI     : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
                     Desc_Ty : constant String := Get_Arr_Desc_Type (Ctx, RTI.NDims);
                     Tmp     : constant String := Next_Reg (Ctx.E, "retdesc");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & Desc_Ty & ", align 8");
                     Ret_Buf := To_Unbounded_String (Tmp);
                     Add_Arg (Tmp);
                  end;
               elsif SI.Ret_Composite then
                  declare
                     RTI : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
                     Tmp : constant String := Next_Reg (Ctx.E, "retbuf");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (RTI.Pir_Type) & ", align " & Img (RTI.Align));
                     Ret_Buf := To_Unbounded_String (Tmp);
                     Add_Arg (Tmp);
                  end;
               end if;
            elsif SI.Is_Function and then SI.Ret_Composite then
               declare
                  RTI : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
               begin
                  if RTI.Kind = TK_Record then
                     declare
                        Tmp : constant String := Next_Reg (Ctx.E, "cretbuf");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (RTI.Pir_Type) & ", align " & Img (RTI.Align));
                        Ret_Buf := To_Unbounded_String (Tmp);
                        Add_Arg (Tmp);
                     end;
                  end if;
               end;
            end if;

            -- Walk formal parameters in lockstep with actuals
            declare
               type Post_Acc_Check is record
                  Act_Ptr   : Unbounded_String;
                  Act_Type  : TREE;
                  Src_Type  : TREE := CONST_VOID;
                  Is_Record : Boolean := False;
               end record;
               package PAC_Vecs is new Ada.Containers.Vectors (Natural, Post_Acc_Check);
               Post_Checks : PAC_Vecs.Vector;
               type Post_Conv_Out is record
                  Tgt       : Scalar_Target;
                  Tmp_Ptr   : Unbounded_String;
                  Src_Pir   : Unbounded_String;
                  Src_Align : Natural := 4;
                  Src_Type  : TREE := CONST_VOID;
               end record;
               package PCO_Vecs is new Ada.Containers.Vectors (Natural, Post_Conv_Out);
               Conv_Outs : PCO_Vecs.Vector;
               type Post_Rec_Conv is record
                  Tmp_Ptr        : Unbounded_String;
                  Dst_Ptr        : Unbounded_String;
                  Src_T          : TREE := CONST_VOID;
                  Dst_T          : TREE := CONST_VOID;
                  Check_Dst_Disc : Boolean := False;
               end record;
               package PRC_Vecs is new Ada.Containers.Vectors (Natural, Post_Rec_Conv);
               Rec_Convs : PRC_Vecs.Vector;
               type Post_Bit_Slice_Out is record
                  Dst_Ptr     : Unbounded_String;
                  Dst_Bit_Off : Unbounded_String;
                  Tmp_Ptr     : Unbounded_String;
                  Count_I64   : Unbounded_String;
               end record;
               package PBSO_Vecs is new Ada.Containers.Vectors (Natural, Post_Bit_Slice_Out);
               Bit_Slice_Outs : PBSO_Vecs.Vector;

               procedure Emit_Rec_Disc_Check_Maybe_Rep
                 (Src_Ptr : String;
                  Src_T   : TREE;
                  Tgt_T   : TREE)
               is
               begin
                  if not Is_Void_Tree (Tgt_T)
                    and then KIND (Subst_Resolve_Type (Ctx, Tgt_T)) = DN_CONSTRAINED_RECORD
                  then
                     if Needs_Record_Rep_Conv (Ctx, Src_T, Tgt_T) then
                        declare
                           Tmp : constant String := Emit_Alloc_Record_Rep_Copy (Ctx, Tgt_T, Src_Ptr, Src_T, Discs_Only => True, Reg_Pfx => "rcdc");
                        begin
                           Emit_Discriminant_Check (Ctx, Tmp, Tgt_T, Is_Access => False);
                        end;
                     else
                        Emit_Discriminant_Check (Ctx, Src_Ptr, Tgt_T, Is_Access => False);
                     end if;
                  end if;
               end Emit_Rec_Disc_Check_Maybe_Rep;
            begin
            if not Is_Void_Tree (SI.Spec_Node) then
               declare
                  PS : constant TREE := D (AS_PARAM_S, SI.Spec_Node);
                  FL : SEQ_TYPE := (if Is_Void_Tree (PS) then MAKE else LIST (PS));
                  AL : SEQ_TYPE := Param_L;
                  FP : TREE;
               begin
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
                           else
                              Act := D (SM_INIT_EXP, FID);
                           end if;
                           declare
                              FT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, FID));
                              FTI : constant Type_Info := Get_Type_Info (Ctx, FT);
                           begin
                              if FTI.Kind = TK_Unconstrained_Array
                                or else (FTI.Kind = TK_Constrained_Array and then FTI.Is_Dynamic)
                              then
                                 declare
                                    AV : Expr_Val;
                                 begin
                                    if Mode = DN_IN then
                                       AV := Emit_Expr (Ctx, Act, FT);
                                    else
                                       AV := Emit_LValue (Ctx, Act);
                                    end if;
                                    if AV.Is_Bit_Packed and then Length (AV.Bit_Idx_Reg) > 0 then
                                       declare
                                          Orig_AV : constant Expr_Val := AV;
                                          F_S, L_S : Unbounded_String;
                                          Cnt_S    : Unbounded_String;
                                       begin
                                          Get_Array_Dim_Bounds (Ctx, Orig_AV, 1, F_S, L_S);
                                          Cnt_S := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_S), To_String (L_S)));
                                          AV := Emit_Materialize_Bit_Slice (Ctx, Orig_AV);
                                          if Mode /= DN_IN then
                                             Bit_Slice_Outs.Append
                                               ((Dst_Ptr     => Orig_AV.Reg,
                                                 Dst_Bit_Off => Orig_AV.Bit_Idx_Reg,
                                                 Tmp_Ptr     => AV.Reg,
                                                 Count_I64   => Cnt_S));
                                          end if;
                                       end;
                                    end if;
                                    if FTI.Kind = TK_Constrained_Array then
                                       -- LRM 6.4.1(5) (cc1311b, P3-3.7): constrained array formal requires exact bounds match
                                       -- (positional/others aggregate & string literal slide; named-without-others checks exact bounds!)
                                       declare
                                          Tgt : Expr_Val;
                                          ND_A : constant Natural := Natural'Max (1, Natural'Min (FTI.NDims, Max_Array_Dims));
                                          Act_U : TREE := Act;
                                       begin
                                          while not Is_Void_Tree (Act_U) and then KIND (Act_U) = DN_PARENTHESIZED loop
                                             Act_U := D (AS_EXP, Act_U);
                                          end loop;
                                          Tgt.Kind := EK_Slice; Tgt.Ada_Type := FT; Tgt.NDims := ND_A;
                                          for D_Idx in 1 .. ND_A loop
                                             Emit_Index_Bounds (Ctx, FTI.Dims (D_Idx).Idx_Type, Tgt.First_Regs (D_Idx), Tgt.Last_Regs (D_Idx));
                                          end loop;
                                          if not Is_Void_Tree (Act_U)
                                            and then (KIND (Act_U) = DN_STRING_LITERAL
                                                      or else (KIND (Act_U) = DN_AGGREGATE and then not Is_Named_No_Others_Agg (Act_U, ND_A)))
                                          then
                                             Emit_Array_Length_Check (Ctx, Tgt, AV, ND_A);
                                          elsif Ctx.Enable_Checks then
                                             declare
                                                AV_W : constant Array_View := Resolve_Array_View (Ctx, AV);
                                             begin
                                                Emit_Exact_Bounds_Check (Ctx, AV_W.Firsts, AV_W.Lasts, Tgt.First_Regs, Tgt.Last_Regs, ND_A);
                                             end;
                                          end if;
                                          Add_Arg (To_String (AV.Reg));
                                          if not Is_C_ABI then
                                             for D_Idx in 1 .. ND_A loop
                                                Add_Arg (To_String (Tgt.First_Regs (D_Idx)));
                                                Add_Arg (To_String (Tgt.Last_Regs (D_Idx)));
                                             end loop;
                                          end if;
                                       end;
                                    else
                                       Add_Arg (To_String (AV.Reg));
                                       if not Is_C_ABI then
                                          for D_Idx in 1 .. FTI.NDims loop
                                             declare
                                                F_R, L_R : Unbounded_String;
                                             begin
                                                Get_Array_Dim_Bounds (Ctx, AV, D_Idx, F_R, L_R);
                                                Add_Arg (To_String (F_R));
                                                Add_Arg (To_String (L_R));
                                             end;
                                          end loop;
                                       end if;
                                    end if;
                                 end;
                              elsif FTI.Kind = TK_Record or else FTI.Kind = TK_Constrained_Array then
                                 declare
                                    AV          : Expr_Val;
                                    Is_Rep_Conv : Boolean := False;
                                 begin
                                    if Mode = DN_IN then
                                       AV := Emit_Expr (Ctx, Act, FT);
                                       -- P5-R4: Derived subprogram call on derived record with changed representation (IN)
                                       if FTI.Kind = TK_Record and then Needs_Record_Rep_Conv (Ctx, AV.Ada_Type, FT) then
                                          declare
                                             Tmp_I : constant String := Emit_Alloc_Record_Rep_Copy (Ctx, FT, To_String (AV.Reg), AV.Ada_Type, Reg_Pfx => "rcin");
                                          begin
                                             AV.Kind := EK_Addr; AV.Reg := To_Unbounded_String (Tmp_I);
                                             AV.Pir_Type := FTI.Pir_Type; AV.Ada_Type := FT; AV.Align := Natural'Max (1, FTI.Align);
                                          end;
                                       end if;
                                    elsif FTI.Kind = TK_Record then
                                       -- P3-6.7 / P5-R4 / P6-W3.4: Handle OUT/IN OUT record view conversions (including
                                       -- intermediate rep-change chains like Base_R(Packed_R(V))) and derived calls!
                                       declare
                                          In_A : TREE := Act;
                                          In_T : TREE;
                                          Has_Interm_Rep : Boolean := False;
                                       begin
                                          while not Is_Void_Tree (In_A) and then KIND (In_A) in DN_CONVERSION | DN_PARENTHESIZED loop
                                             if KIND (In_A) = DN_CONVERSION then
                                                declare
                                                   CT_I : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, In_A));
                                                begin
                                                   if Needs_Record_Rep_Conv (Ctx, CT_I, FT) then
                                                      Has_Interm_Rep := True;
                                                   end if;
                                                end;
                                             end if;
                                             In_A := D (AS_EXP, In_A);
                                          end loop;
                                          In_T := (if not Is_Void_Tree (In_A) then Subst_Tree (Ctx, D (SM_EXP_TYPE, In_A)) else CONST_VOID);
                                          if Needs_Record_Rep_Conv (Ctx, In_T, FT) then
                                             declare
                                                In_LV : constant Expr_Val := Emit_LValue (Ctx, In_A);
                                                Tmp_R : constant String :=
                                                  Emit_Alloc_Record_Rep_Copy (Ctx, FT, To_String (In_LV.Reg), In_T,
                                                    Discs_Only => (Mode /= DN_IN_OUT), Reg_Pfx => "rcot");
                                             begin
                                                Is_Rep_Conv := True;
                                                AV.Kind := EK_Addr; AV.Reg := To_Unbounded_String (Tmp_R);
                                                AV.Pir_Type := FTI.Pir_Type; AV.Ada_Type := FT; AV.Align := Natural'Max (1, FTI.Align);
                                                declare
                                                   Walk_C : TREE := Act;
                                                begin
                                                   while not Is_Void_Tree (Walk_C) and then KIND (Walk_C) in DN_CONVERSION | DN_PARENTHESIZED loop
                                                      if KIND (Walk_C) = DN_CONVERSION then
                                                         Emit_Rec_Disc_Check_Maybe_Rep (Tmp_R, FT, Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_C)));
                                                      end if;
                                                      Walk_C := D (AS_EXP, Walk_C);
                                                   end loop;
                                                end;
                                                Rec_Convs.Append ((
                                                  Tmp_Ptr        => AV.Reg,
                                                  Dst_Ptr        => In_LV.Reg,
                                                  Src_T          => FT,
                                                  Dst_T          => In_T,
                                                  Check_Dst_Disc => (not Is_Void_Tree (In_T) and then KIND (Subst_Resolve_Type (Ctx, In_T)) = DN_CONSTRAINED_RECORD)));
                                             end;
                                          elsif Has_Interm_Rep then
                                             -- Intermediate rep-change conversion whose outer & inner reps match:
                                             -- bypass Emit_LValue's temp copy so callee writes directly to In_A!
                                             AV := Emit_LValue (Ctx, In_A);
                                             declare
                                                Walk_C : TREE := Act;
                                             begin
                                                while not Is_Void_Tree (Walk_C) and then KIND (Walk_C) in DN_CONVERSION | DN_PARENTHESIZED loop
                                                   if KIND (Walk_C) = DN_CONVERSION then
                                                      Emit_Rec_Disc_Check_Maybe_Rep (To_String (AV.Reg), In_T, Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_C)));
                                                   end if;
                                                   Walk_C := D (AS_EXP, Walk_C);
                                                end loop;
                                             end;
                                          else
                                             AV := Emit_LValue (Ctx, Act);
                                          end if;
                                       end;
                                    else
                                       AV := Emit_LValue (Ctx, Act);
                                    end if;
                                    if FTI.Kind = TK_Record then
                                       Emit_Discriminant_Check (Ctx, To_String (AV.Reg), FT, Is_Access => False);
                                       -- P3-3.4 / P5-R4: On record OUT/IN OUT view conversion, verify discriminants across ALL constrained conversions on return!
                                       if (Mode = DN_OUT or else Mode = DN_IN_OUT) and then KIND (Act) = DN_CONVERSION then
                                          declare
                                             Walk_A : TREE := Act;
                                          begin
                                             while not Is_Void_Tree (Walk_A) and then KIND (Walk_A) in DN_CONVERSION | DN_PARENTHESIZED loop
                                                if KIND (Walk_A) = DN_CONVERSION then
                                                   declare
                                                      Conv_RT : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_A));
                                                   begin
                                                      if not Is_Void_Tree (Conv_RT)
                                                        and then KIND (Subst_Resolve_Type (Ctx, Conv_RT)) = DN_CONSTRAINED_RECORD
                                                      then
                                                         Post_Checks.Append ((Act_Ptr => AV.Reg, Act_Type => Conv_RT, Src_Type => FT, Is_Record => True));
                                                      end if;
                                                   end;
                                                end if;
                                                Walk_A := D (AS_EXP, Walk_A);
                                             end loop;
                                             if not Is_Rep_Conv and then not Is_Void_Tree (Walk_A) then
                                                declare
                                                   In_T : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_A));
                                                begin
                                                   if not Is_Void_Tree (In_T)
                                                     and then KIND (Subst_Resolve_Type (Ctx, In_T)) = DN_CONSTRAINED_RECORD
                                                   then
                                                      Post_Checks.Append ((Act_Ptr => AV.Reg, Act_Type => In_T, Src_Type => FT, Is_Record => True));
                                                   end if;
                                                end;
                                             end if;
                                          end;
                                       end if;
                                    else
                                       declare
                                          Tgt : Expr_Val;
                                          ND_A : constant Natural := Natural'Max (1, Natural'Min (FTI.NDims, Max_Array_Dims));
                                          Act_U : TREE := Act;
                                       begin
                                          while not Is_Void_Tree (Act_U) and then KIND (Act_U) = DN_PARENTHESIZED loop
                                             Act_U := D (AS_EXP, Act_U);
                                          end loop;
                                          Tgt.Kind := EK_Slice; Tgt.Ada_Type := FT; Tgt.NDims := ND_A;
                                          for D_Idx in 1 .. ND_A loop
                                             Emit_Index_Bounds (Ctx, FTI.Dims (D_Idx).Idx_Type, Tgt.First_Regs (D_Idx), Tgt.Last_Regs (D_Idx));
                                          end loop;
                                          if not Is_Void_Tree (Act_U)
                                            and then (KIND (Act_U) = DN_STRING_LITERAL
                                                      or else (KIND (Act_U) = DN_AGGREGATE and then not Is_Named_No_Others_Agg (Act_U, ND_A)))
                                          then
                                             Emit_Array_Length_Check (Ctx, Tgt, AV, ND_A);
                                          elsif Ctx.Enable_Checks then
                                             declare
                                                AV_W : constant Array_View := Resolve_Array_View (Ctx, AV);
                                             begin
                                                Emit_Exact_Bounds_Check (Ctx, AV_W.Firsts, AV_W.Lasts, Tgt.First_Regs, Tgt.Last_Regs, ND_A);
                                             end;
                                          end if;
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
                                                   Bit_Slice_Outs.Append
                                                     ((Dst_Ptr     => Orig_AV.Reg,
                                                       Dst_Bit_Off => Orig_AV.Bit_Idx_Reg,
                                                       Tmp_Ptr     => AV.Reg,
                                                       Count_I64   => Cnt_S));
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    end if;
                                    Add_Arg (To_String (AV.Reg));
                                    if not Is_C_ABI and then Needs_Constrained_Param (Ctx, FT, Mode) then
                                       Add_Arg (Emit_Actual_Constrained (Ctx, Act));
                                    end if;
                                 end;
                              elsif Is_Task_Type (FT) and then (Mode = DN_OUT or else Mode = DN_IN_OUT) then
                                 -- LRM 6.2(5): task types are ALWAYS passed by reference (never copy-in/copy-out zeroed!)
                                 declare
                                    Task_A : TREE := Act;
                                 begin
                                    while not Is_Void_Tree (Task_A) and then KIND (Task_A) in DN_CONVERSION | DN_PARENTHESIZED loop
                                       Task_A := D (AS_EXP, Task_A);
                                    end loop;
                                    declare
                                       LV : constant Expr_Val := Emit_LValue (Ctx, Task_A);
                                    begin
                                       Add_Arg (To_String (LV.Reg));
                                    end;
                                 end;
                              elsif Mode = DN_OUT or else Mode = DN_IN_OUT then
                                 -- LRM 6.4.1(3-4): unified scalar/access OUT & IN OUT via Scalar_Target
                                 -- (handles DN_CONVERSION chains, bitfields, SM_REP enums, variant checks, pragma Shared!)
                                 declare
                                    Tgt      : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Act);
                                    Tmp_Slot : constant String := Next_Reg (Ctx.E, "iot");
                                    Al_F     : constant Natural := Natural'Max (1, FTI.Align);
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Tmp_Slot & " = alloca " & To_String (FTI.Pir_Type) & ", align " & Img (Al_F));
                                    if Mode = DN_IN_OUT then
                                       declare
                                          In_V : constant String := Emit_Load_Scalar_Target (Ctx, Tgt, FT, To_String (FTI.Pir_Type));
                                          Enc  : constant String := Emit_Mem_Encode_Scalar (Ctx, In_V, To_String (FTI.Pir_Type), FT);
                                       begin
                                          Emit_Inst (Ctx.E, "store." & To_String (FTI.Pir_Type) & " " & Enc & ", " & Tmp_Slot & ", align " & Img (Al_F));
                                       end;
                                    else
                                       Emit_Inst (Ctx.E, "memset " & Tmp_Slot & ", 0, " & Img (Natural'Max (1, FTI.Byte_Size)) & ", align 1");
                                    end if;
                                    Conv_Outs.Append ((
                                      Tgt       => Tgt,
                                      Tmp_Ptr   => To_Unbounded_String (Tmp_Slot),
                                      Src_Pir   => FTI.Pir_Type,
                                      Src_Align => Al_F,
                                      Src_Type  => FT));
                                    Add_Arg (Tmp_Slot);
                                 end;
                              else
                                 declare
                                    AV    : constant Expr_Val := Emit_Expr (Ctx, Act, FT);
                                    SP    : constant String := To_String (AV.Pir_Type);
                                    DP    : constant String := To_String (FTI.Pir_Type);
                                    Reg_S : constant String :=
                                      Emit_Typed_Scalar_Convert (Ctx, To_String (AV.Reg), AV.Ada_Type, SP, FT, DP, Check_Range => True);
                                 begin
                                    Emit_Discriminant_Check (Ctx, Reg_S, FT, Is_Access => True);
                                    if Is_C_ABI then
                                       Add_Arg (Emit_Mem_Encode_Scalar (Ctx, Reg_S, DP, FT));
                                    else
                                       Add_Arg (Reg_S);
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end loop;
               end;
            end if;

            declare
               RV : Unbounded_String;

               procedure Emit_Post_Checks is
               begin
                  for PC of Post_Checks loop
                     if PC.Is_Record then
                        Emit_Rec_Disc_Check_Maybe_Rep (To_String (PC.Act_Ptr), PC.Src_Type, PC.Act_Type);
                     else
                        declare
                           AP : constant String := Next_Reg (Ctx.E, "acout");
                        begin
                           Emit_Inst (Ctx.E, AP & " = load.ptr " & To_String (PC.Act_Ptr) & ", align 8");
                           Emit_Discriminant_Check (Ctx, AP, PC.Act_Type, Is_Access => True);
                        end;
                     end if;
                  end loop;
               end Emit_Post_Checks;
               procedure Emit_Subp_Call_Inst (Ret_Pir : String) is
                  Sym : constant String := To_String (SI.Pir_Name);
               begin
                  if Is_C_ABI and then Ctx.C_Extern_Sigs.Contains (Sym) then
                     declare
                        Ret_S   : constant String := (if Ret_Pir'Length = 0 then "void" else Ret_Pir);
                        Ret_Ext : constant String :=
                          (if SI.Is_Function and then not SI.Ret_Composite
                           then C_Ret_Ext_Attr (Ctx, SI.Ret_Type) else "");
                        P_Tys   : constant String :=
                          Build_Param_Sig (Ctx, SI.Spec_Node, False, SI.Ret_Composite, SI.Ret_Type, False, Is_C_Interface => True);
                        Want_S  : constant String := "(" & P_Tys & ") -> " & Ret_S & Ret_Ext;
                     begin
                        if To_String (Ctx.C_Extern_Sigs.Element (Sym)) /= Want_S then
                           Ctx.C_Sig_Counter := Ctx.C_Sig_Counter + 1;
                           declare
                              Sig_N : constant String := "@__ada_csig_" & Img (Ctx.C_Sig_Counter);
                              FP_R  : constant String := Next_Reg (Ctx.E, "cfp");
                           begin
                              Add_Type_Decl (Ctx.E, "sig " & Sig_N & " = (" & P_Tys & ") -> " & Ret_S & " cc ""c""" & Ret_Ext);
                              Emit_Inst (Ctx.E, FP_R & " = addr " & Sym);
                              if Ret_Pir'Length > 0 then
                                 declare
                                    R : constant String := Next_Reg (Ctx.E, "crv");
                                 begin
                                    Emit_Inst (Ctx.E, R & " = call_indirect " & Sig_N & ", " & FP_R & "(" & To_String (Args_Buf) & ")");
                                    RV := To_Unbounded_String (R);
                                 end;
                              else
                                 Emit_Inst (Ctx.E, "call_indirect " & Sig_N & ", " & FP_R & "(" & To_String (Args_Buf) & ")");
                              end if;
                              return;
                           end;
                        end if;
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, Sym, To_String (Args_Buf), Ret_Pir, RV);
               end Emit_Subp_Call_Inst;
            begin
               if not SI.Is_Function or else SI.Ret_Composite then
                  if Is_C_ABI and then SI.Is_Function and then SI.Ret_Composite
                    and then Get_Type_Info (Ctx, SI.Ret_Type).Kind /= TK_Record
                  then
                     Emit_Subp_Call_Inst ("ptr");
                     Ret_Buf := RV;
                  else
                     Emit_Subp_Call_Inst ("");
                  end if;
                  Emit_Post_Checks;
                  for RC of Rec_Convs loop
                     if RC.Check_Dst_Disc then
                        declare
                           DTI   : constant Type_Info := Get_Type_Info (Ctx, RC.Dst_T);
                           Sz_D  : constant Natural := Natural'Max (1, DTI.Byte_Size);
                           Al_D  : constant Natural := Natural'Max (1, DTI.Align);
                           Tmp_D : constant String := Emit_Alloc_Record_Rep_Copy (Ctx, RC.Dst_T, To_String (RC.Tmp_Ptr), RC.Src_T, Reg_Pfx => "rccd");
                        begin
                           Emit_Discriminant_Check (Ctx, Tmp_D, RC.Dst_T, Is_Access => False);
                           Emit_Inst (Ctx.E, "memcpy " & To_String (RC.Dst_Ptr) & ", " & Tmp_D & ", " & Img (Sz_D) & ", align " & Img (Al_D));
                        end;
                     else
                        Emit_Record_Rep_Copy_Into (Ctx, To_String (RC.Dst_Ptr), RC.Dst_T, To_String (RC.Tmp_Ptr), RC.Src_T);
                     end if;
                  end loop;
                  for CO of Conv_Outs loop
                     declare
                        Lv  : constant String := Next_Reg (Ctx.E, "vco");
                        Dec : Unbounded_String;
                     begin
                        Emit_Inst (Ctx.E, Lv & " = load." & To_String (CO.Src_Pir) & " " & To_String (CO.Tmp_Ptr) & ", align " & Img (CO.Src_Align));
                        Dec := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, Lv, To_String (CO.Src_Pir), CO.Src_Type));
                        Emit_Store_Scalar_Target (Ctx, CO.Tgt, To_String (Dec), To_String (CO.Src_Pir), CO.Src_Type);
                     end;
                  end loop;
                  for BS of Bit_Slice_Outs loop
                     Emit_Packed_Bit_Copy
                       (Ctx, To_String (BS.Dst_Ptr), To_String (BS.Dst_Bit_Off),
                        To_String (BS.Tmp_Ptr), "0", To_String (BS.Count_I64), May_Alias => False);
                  end loop;
                  if SI.Ret_Uncon_Arr then
                     declare
                        RTI     : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
                        ND      : constant Natural := (if RTI.NDims > 0 then RTI.NDims else 1);
                        Desc_Ty : constant String := Get_Arr_Desc_Type (Ctx, ND);
                     begin
                        Emit_Unpack_Arr_Desc (Ctx, To_String (Ret_Buf), SI.Ret_Type, Res, Desc_Ty => Desc_Ty);
                        Res.Ada_Type := (if not Is_Void_Tree (Res_Type) then Res_Type else SI.Ret_Type);
                        Res.NDims    := ND;
                     end;
                  elsif SI.Ret_Composite then
                     declare
                        RTI       : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
                        Res_T_Eff : constant TREE := (if not Is_Void_Tree (Res_Type) then Res_Type else SI.Ret_Type);
                        Res_Base  : constant TREE := Subst_Base_Type (Ctx, Res_T_Eff);
                        Res_TI    : constant Type_Info := Get_Type_Info (Ctx, Res_T_Eff);
                     begin
                        if not Is_Void_Tree (Res_Base) and then RTI.Kind = TK_Record
                          and then Needs_Record_Rep_Conv (Ctx, SI.Ret_Type, Res_Base)
                        then
                           -- LRM 3.4(6): convert derived function's parent-rep record return into Derived'Base rep!
                           declare
                              DRTI : constant Type_Info := Get_Type_Info (Ctx, Res_Base);
                              CBuf : constant String := Emit_Alloc_Record_Rep_Copy (Ctx, Res_Base, To_String (Ret_Buf), SI.Ret_Type, Reg_Pfx => "rcret");
                           begin
                              Res.Kind     := EK_Addr;
                              Res.Reg      := To_Unbounded_String (CBuf);
                              Res.Pir_Type := DRTI.Pir_Type;
                              Res.Ada_Type := (if Subst_Base_Type (Ctx, SI.Ret_Type) /= Res_Base then Res_Base else Res_T_Eff);
                              Res.Align    := Natural'Max (1, DRTI.Align);
                           end;
                        elsif RTI.Kind = TK_Constrained_Array
                          and then not Is_Void_Tree (Res_Base)
                          and then Subst_Base_Type (Ctx, SI.Ret_Type) /= Res_Base
                          and then Res_TI.Kind = TK_Constrained_Array
                        then
                           -- LRM 3.4(6),(12): derived function returning a constrained parent array subtype
                           -- preserves parent subtype's bounds, NOT derived subtype's constraint!
                           declare
                              ND_R : constant Natural := Natural'Max (1, Natural'Min (RTI.NDims, Max_Array_Dims));
                           begin
                              Res.Kind     := EK_Slice;
                              Res.Reg      := Ret_Buf;
                              Res.Pir_Type := RTI.Pir_Type;
                              Res.Ada_Type := Res_Base;
                              Res.Align    := RTI.Align;
                              Res.NDims    := ND_R;
                              for D_Idx in 1 .. ND_R loop
                                 Emit_Index_Bounds (Ctx, RTI.Dims (D_Idx).Idx_Type,
                                                    Res.First_Regs (D_Idx), Res.Last_Regs (D_Idx));
                              end loop;
                           end;
                        else
                           Res.Kind     := EK_Addr;
                           Res.Reg      := Ret_Buf;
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
                        end if;
                     end;
                  end if;
               else
                  declare
                     RTI      : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
                     Res_Base : constant TREE :=
                       (if not Invert_Bool and then not Is_Void_Tree (Res_Type)
                        then Subst_Base_Type (Ctx, Res_Type) else CONST_VOID);
                     Out_PT   : Unbounded_String := RTI.Pir_Type;
                     Out_Al   : Natural := RTI.Align;
                     Out_AT   : TREE := (if Invert_Bool then Res_Type else SI.Ret_Type);
                  begin
                     Emit_Subp_Call_Inst (To_String (RTI.Pir_Type));
                     if Is_C_ABI then
                        RV := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, To_String (RV), To_String (RTI.Pir_Type), SI.Ret_Type));
                     end if;
                     Emit_Post_Checks;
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
            end;
            end;
            return Res;
         end;
      end;
   end Emit_Subp_Call;

end Cg_Expr.Call;
