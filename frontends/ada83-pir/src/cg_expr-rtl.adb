-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr.Composite; use Cg_Expr.Composite;

package body Cg_Expr.RTL is

   -- Handle predefined RTL calls (Text_IO, Calendar, Unchecked_Deallocation, Unchecked_Conversion)
   function Try_Emit_RTL_Call
     (Ctx        : in out Context;
      Def        : TREE;
      Param_List : SEQ_TYPE;
      Res_Type   : TREE;
      Handled    : out Boolean) return Expr_Val
   is
      Pkg_Node : constant TREE :=
        (if not Is_Void_Tree (Def) and then KIND (Canonical_Def (Def)) in CLASS_SOURCE_NAME
         then D (XD_REGION, Canonical_Def (Def)) else CONST_VOID);
      Name : constant String := Sym_Name (Def);
      Res  : Expr_Val;
      PL   : SEQ_TYPE := Param_List;
      Args : array (1 .. 8) of TREE := (others => CONST_VOID);
      NArg : Natural := 0;
   begin
      Handled := False;
      while not IS_EMPTY (PL) and then NArg < 8 loop
         NArg := NArg + 1;
         POP (PL, Args (NArg));
      end loop;

      -- Check for generic instantiation of UNCHECKED_DEALLOCATION / UNCHECKED_CONVERSION
      if KIND (Def) in CLASS_SUBPROG_NAME then
         declare
            UD : constant TREE := D (SM_UNIT_DESC, Def);
         begin
            if not Is_Void_Tree (UD) and then KIND (UD) = DN_INSTANTIATION then
               declare
                  Gen_Def : constant TREE := Get_Name_Defn (D (AS_NAME, UD));
                  Gen_N   : constant String := Sym_Name (Gen_Def);
               begin
                  if Gen_N = "UNCHECKED_DEALLOCATION" and then Is_Predefined_Top_Decl (Gen_Def) then
                     Handled := True;
                     declare
                        Tgt       : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (1));
                        Acc_T     : constant TREE := Subst_Resolve_Type (Ctx, Tgt.Inner_T);
                        Des_T     : constant TREE :=
                          (if not Is_Void_Tree (Acc_T) and then KIND (Acc_T) in DN_ACCESS | DN_CONSTRAINED_ACCESS
                           then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Acc_T)) else CONST_VOID);
                        PI        : constant Storage_Pool_Info := Resolve_Storage_Pool_Info (Ctx, Acc_T);
                        Name_FT   : TREE := CONST_VOID;
                        PV        : constant String := Emit_Load_Scalar_Target (Ctx, Tgt);
                        Zero_P    : constant String := Next_Reg (Ctx.E, "ud0");
                        Dummy     : Unbounded_String;
                     begin
                        -- Extract Name formal access subtype (2nd DN_SUBTYPE_DECL in UD's SM_DECL_S)
                        if not Is_Void_Tree (D (SM_DECL_S, UD)) then
                           declare
                              UDL : SEQ_TYPE := LIST (D (SM_DECL_S, UD));
                              DI_N : TREE;
                              Sub_Cnt : Natural := 0;
                           begin
                              while not IS_EMPTY (UDL) loop
                                 POP (UDL, DI_N);
                                 if KIND (DI_N) = DN_SUBTYPE_DECL then
                                    Sub_Cnt := Sub_Cnt + 1;
                                    if Sub_Cnt = 2 then
                                       Name_FT := Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (AS_SOURCE_NAME, DI_N)));
                                       exit;
                                    end if;
                                 end if;
                              end loop;
                           end;
                        end if;
                        if not Is_Void_Tree (Name_FT) then
                           Emit_Discriminant_Check (Ctx, PV, Name_FT, Is_Access => True);
                        end if;
                        if not Is_Void_Tree (Des_T) and then Is_Task_Type (Des_T) then
                           -- LRM 13.10.1 / cda101b: task continues executing; only null out the access variable
                           null;
                        else
                           declare
                              UP : constant String := (if PI.Found then Emit_Pool_Used_Ptr (Ctx, PI) else "");
                           begin
                              if Is_Access_To_Uncon_Array (Ctx, Acc_T) then
                                 declare
                                    L_Nn : constant String := Next_Label (Ctx.E, "unn");
                                    L_Dn : constant String := Next_Label (Ctx.E, "udn");
                                    Cnd  : constant String := Next_Reg (Ctx.E, "unc");
                                    P0   : constant String := Next_Reg (Ctx.E, "up0");
                                    DP   : constant String := Next_Reg (Ctx.E, "udp");
                                 begin
                                    Emit_Inst (Ctx.E, Cnd & " = cmp_ne.ptr " & PV & ", 0");
                                    Emit_Term (Ctx.E, "br " & Cnd & ", " & L_Nn & ", " & L_Dn);
                                    Emit_Label (Ctx.E, L_Nn);
                                    Emit_Inst (Ctx.E, P0 & " = field_ptr @__ada_arr_desc, " & PV & ", 0");
                                    Emit_Inst (Ctx.E, DP & " = load.ptr " & P0 & ", align 8");
                                    if PI.Found then
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_pool_free", UP & ", " & DP, "", Dummy, Nounwind => True);
                                    else
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_free", DP, "", Dummy, Nounwind => True);
                                    end if;
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_free", PV, "", Dummy, Nounwind => True);
                                    Emit_Term (Ctx.E, "jmp " & L_Dn);
                                    Emit_Label (Ctx.E, L_Dn);
                                 end;
                              elsif PI.Found then
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_pool_free", UP & ", " & PV, "", Dummy, Nounwind => True);
                              else
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_free", PV, "", Dummy, Nounwind => True);
                              end if;
                           end;
                        end if;
                        Emit_Inst (Ctx.E, Zero_P & " = const.ptr 0");
                        Emit_Store_Scalar_Target (Ctx, Tgt, Zero_P, "ptr", Tgt.Outer_T);
                     end;
                     return Res;
                  elsif Gen_N = "UNCHECKED_CONVERSION" and then Is_Predefined_Top_Decl (Gen_Def) then
                     Handled := True;
                     declare
                        Src_FT : TREE := CONST_VOID;
                     begin
                        if not Is_Void_Tree (D (SM_DECL_S, UD)) then
                           declare
                              UDL  : SEQ_TYPE := LIST (D (SM_DECL_S, UD));
                              DI_N : TREE;
                           begin
                              while not IS_EMPTY (UDL) loop
                                 POP (UDL, DI_N);
                                 if KIND (DI_N) = DN_SUBTYPE_DECL then
                                    Src_FT := Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (AS_SOURCE_NAME, DI_N)));
                                    exit;
                                 end if;
                              end loop;
                           end;
                        end if;
                     declare
                        Src : Expr_Val := Emit_Expr (Ctx, Args (1), Src_FT);
                        STI : constant Type_Info := Get_Type_Info (Ctx, (if not Is_Void_Tree (Src_FT) then Src_FT else Src.Ada_Type));
                        RTI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
                        R   : constant String := Next_Reg (Ctx.E, "uc");

                        function Emit_Sign_Extend_Dyn_Bits_I64
                          (Val64    : String;
                           Bits64   : String;
                           Max_Bits : Natural := 64;
                           Pfx      : String := "sx") return String
                        is
                           Gt0   : constant String := Next_Reg (Ctx.E, Pfx & "g0");
                           LtM   : constant String := Next_Reg (Ctx.E, Pfx & "lm");
                           NeedS : constant String := Next_Reg (Ctx.E, Pfx & "ns");
                           ShA   : constant String := Next_Reg (Ctx.E, Pfx & "sa");
                           SafeA : constant String := Next_Reg (Ctx.E, Pfx & "za");
                           ShL   : constant String := Next_Reg (Ctx.E, Pfx & "sl");
                           ShR   : constant String := Next_Reg (Ctx.E, Pfx & "sr");
                           Fin   : constant String := Next_Reg (Ctx.E, Pfx & "fn");
                        begin
                           Emit_Inst (Ctx.E, Gt0   & " = cmp_gt_s.i64 " & Bits64 & ", 0");
                           Emit_Inst (Ctx.E, LtM   & " = cmp_lt_s.i64 " & Bits64 & ", " & Img (Max_Bits));
                           Emit_Inst (Ctx.E, NeedS & " = and.i8 " & Gt0 & ", " & LtM);
                           Emit_Inst (Ctx.E, ShA   & " = sub.i64 64, " & Bits64);
                           Emit_Inst (Ctx.E, SafeA & " = select.i64 " & NeedS & ", " & ShA & ", 0");
                           Emit_Inst (Ctx.E, ShL   & " = shl.i64 " & Val64 & ", " & SafeA);
                           Emit_Inst (Ctx.E, ShR   & " = sar.i64 " & ShL & ", " & SafeA);
                           Emit_Inst (Ctx.E, Fin   & " = select.i64 " & NeedS & ", " & ShR & ", " & Val64);
                           return Fin;
                        end Emit_Sign_Extend_Dyn_Bits_I64;

                        procedure Emit_UC_Alloc_Dyn_Arr
                          (From_Src_Bounds : Boolean;
                           Out_EAl         : out Natural;
                           Out_ND          : out Natural;
                           Out_Fs          : out Str_Array_4;
                           Out_Ls          : out Str_Array_4;
                           Out_DSz64       : out Unbounded_String;
                           Out_Buf         : out Unbounded_String)
                        is
                           ETI_D : constant Type_Info := Get_Type_Info (Ctx, RTI.Elem_Type);
                           Tot_D : Unbounded_String;
                        begin
                           Out_EAl := Elem_Storage_Align (ETI_D);
                           Out_ND  := Natural'Max (1, Natural'Min (RTI.NDims, Max_Array_Dims));
                           for D_I in 1 .. Out_ND loop
                              if RTI.Kind = TK_Constrained_Array or else not From_Src_Bounds then
                                 Emit_Index_Bounds (Ctx, RTI.Dims (D_I).Idx_Type, Out_Fs (D_I), Out_Ls (D_I));
                              else
                                 Get_Array_Dim_Bounds (Ctx, Src, D_I, Out_Fs (D_I), Out_Ls (D_I));
                              end if;
                           end loop;
                           Emit_Array_Byte_Size_I64 (Ctx, Out_Fs, Out_Ls, Out_ND, Elem_Storage_Size (ETI_D), Tot_D, Out_DSz64, Is_Bit_Packed => RTI.Is_Bit_Packed);
                           declare
                              AlB_D : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Out_DSz64), Out_EAl, "uc");
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB_D & ", " & Img (Out_EAl), "ptr", Out_Buf);
                              Emit_Inst (Ctx.E, "memset " & To_String (Out_Buf) & ", 0, " & AlB_D & ", align 1");
                           end;
                        end Emit_UC_Alloc_Dyn_Arr;

                        function Is_Dyn_Arr_UC (TI_U : Type_Info) return Boolean is
                        begin
                           return TI_U.Kind = TK_Unconstrained_Array
                             or else (TI_U.Kind = TK_Constrained_Array and then TI_U.Is_Dynamic);
                        end Is_Dyn_Arr_UC;

                        procedure Emit_UC_Val_Bytes
                          (V_U    : Expr_Val;
                           TI_U   : Type_Info;
                           Sz_Out : out Unbounded_String)
                        is
                        begin
                           if Is_Dyn_Arr_UC (TI_U) then
                              declare
                                 ETI_U  : constant Type_Info := Get_Type_Info (Ctx, TI_U.Elem_Type);
                                 ND_U   : constant Natural := Natural'Max (1, Natural'Min (TI_U.NDims, Max_Array_Dims));
                                 Fs, Ls : Str_Array_4;
                                 Tot_U  : Unbounded_String;
                              begin
                                 for D_I in 1 .. ND_U loop
                                    Get_Array_Dim_Bounds (Ctx, V_U, D_I, Fs (D_I), Ls (D_I));
                                 end loop;
                                 Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND_U, Elem_Storage_Size (ETI_U), Tot_U, Sz_Out, Is_Bit_Packed => TI_U.Is_Bit_Packed);
                              end;
                           else
                              declare
                                 C : constant String := Next_Reg (Ctx.E, "ucsz");
                              begin
                                 Emit_Inst (Ctx.E, C & " = const.i64 " & Img (Natural'Max (1, TI_U.Byte_Size)));
                                 Sz_Out := To_Unbounded_String (C);
                              end;
                           end if;
                        end Emit_UC_Val_Bytes;

                        function Is_Bool_Bit_Array (ATi : Type_Info; Ada_T : TREE) return Boolean is
                           pragma Unreferenced (Ada_T);
                        begin
                           return ATi.Is_Bit_Packed and then ATi.NDims = 1;
                        end Is_Bool_Bit_Array;
                     begin
                        -- Enforce Source generic formal subtype check (LRM 6.4.1 / 13.9)
                        if not Is_Void_Tree (Src_FT) then
                           if STI.Kind = TK_Scalar and then Src.Kind = EK_Scalar then
                              Src.Reg := To_Unbounded_String
                                (Emit_Typed_Scalar_Convert
                                   (Ctx, To_String (Src.Reg), Src.Ada_Type, To_String (Src.Pir_Type),
                                    Src_FT, To_String (STI.Pir_Type), Check_Range => True));
                              Src.Pir_Type := STI.Pir_Type;
                              Src.Ada_Type := Src_FT;
                              Emit_Discriminant_Check (Ctx, To_String (Src.Reg), Src_FT, Is_Access => True);
                           elsif STI.Kind = TK_Record then
                              Emit_Discriminant_Check (Ctx, To_String (Src.Reg), Src_FT, Is_Access => False);
                           elsif STI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                              declare
                                 Tgt_S : Expr_Val;
                                 ND_S  : constant Natural := Natural'Max (1, Natural'Min (STI.NDims, Max_Array_Dims));
                              begin
                                 Tgt_S.Kind := EK_Slice; Tgt_S.Ada_Type := Src_FT; Tgt_S.NDims := ND_S;
                                 for D_I in 1 .. ND_S loop
                                    Emit_Index_Bounds (Ctx, STI.Dims (D_I).Idx_Type, Tgt_S.First_Regs (D_I), Tgt_S.Last_Regs (D_I));
                                 end loop;
                                 Emit_Array_Length_Check (Ctx, Tgt_S, Src, ND_S);
                              end;
                           end if;
                        end if;
                        if RTI.Kind /= TK_Scalar and then STI.Kind = TK_Scalar
                          and then Is_Bool_Bit_Array (RTI, Res_Type)
                        then
                           -- cda201a/b, cd2a31c (LENGTH_CHECK): unpack scalar bits into 1D BOOLEAN array (static or dynamic!)
                           declare
                              F_R, L_R : Unbounded_String;
                              NB64 : Unbounded_String;
                              Buf : constant String := Next_Reg (Ctx.E, "ucb");
                              IV  : Unbounded_String;
                              L_H : constant String := Next_Label (Ctx.E, "ubu_h");
                              L_B : constant String := Next_Label (Ctx.E, "ubu_b");
                              L_E : constant String := Next_Label (Ctx.E, "ubu_e");
                              IR  : constant String := Next_Reg (Ctx.E, "ubi");
                              Cnd : constant String := Next_Reg (Ctx.E, "ubc");
                              Lt64 : constant String := Next_Reg (Ctx.E, "ubl6");
                              Sh  : constant String := Next_Reg (Ctx.E, "ubs");
                              Bt  : constant String := Next_Reg (Ctx.E, "ubt");
                              Sel : constant String := Next_Reg (Ctx.E, "ubz");
                              B8  : constant String := Next_Reg (Ctx.E, "ub8");
                              EP  : constant String := Next_Reg (Ctx.E, "ubp");
                              Nx  : constant String := Next_Reg (Ctx.E, "ubn");
                           begin
                              if To_String (Src.Pir_Type) = "f32" then
                                 declare
                                    B32 : constant String := Next_Reg (Ctx.E, "ubf");
                                 begin
                                    Emit_Inst (Ctx.E, B32 & " = bitcast.i32 " & To_String (Src.Reg));
                                    IV := To_Unbounded_String (Emit_Int_Convert (Ctx, B32, "i32", "i64", Is_Unsigned => True));
                                 end;
                              elsif To_String (Src.Pir_Type) = "f64" then
                                 declare
                                    B64 : constant String := Next_Reg (Ctx.E, "ubf");
                                 begin
                                    Emit_Inst (Ctx.E, B64 & " = bitcast.i64 " & To_String (Src.Reg));
                                    IV := To_Unbounded_String (B64);
                                 end;
                              else
                                 declare
                                    Src_Rep : constant TREE := Find_Enum_Rep_Type (Ctx, Src.Ada_Type);
                                 begin
                                    if not Is_Void_Tree (Src_Rep) then
                                       IV := To_Unbounded_String (Emit_Enum_Pos_To_Rep_I64 (Ctx, Src_Rep, To_String (Src.Reg), To_String (Src.Pir_Type)));
                                    else
                                       IV := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Src.Reg), To_String (Src.Pir_Type), "i64",
                                         Is_Unsigned => Is_Unsigned_Scalar (Src.Ada_Type, To_String (Src.Pir_Type))));
                                    end if;
                                 end;
                              end if;
                              if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic and then RTI.Dims (1).Is_Static then
                                 declare
                                    Len : constant Integer_64 := (if RTI.Dims (1).Last >= RTI.Dims (1).First then RTI.Dims (1).Last - RTI.Dims (1).First + 1 else 0);
                                    NBy : constant Natural := Natural'Max (1, Natural ((Len + 7) / 8));
                                    NR  : constant String := Next_Reg (Ctx.E, "ubn0");
                                 begin
                                    Emit_Inst (Ctx.E, NR & " = const.i64 " & Img (Long_Long_Integer (Len)));
                                    NB64 := To_Unbounded_String (NR);
                                    Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (NBy) & " x i8], align 1");
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (NBy) & ", align 1");
                                 end;
                              else
                                 Emit_Index_Bounds (Ctx, RTI.Dims (1).Idx_Type, F_R, L_R);
                                 NB64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_R), To_String (L_R)));
                                 declare
                                    PBy   : constant String := Emit_Packed_Byte_Size (Ctx, To_String (NB64));
                                    AlB   : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, PBy, 1, "ub");
                                    Buf_U : Unbounded_String;
                                 begin
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Buf_U);
                                    Emit_Inst (Ctx.E, Buf & " = ptr_add.i64 " & To_String (Buf_U) & ", 0");
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & AlB & ", align 1");
                                 end;
                              end if;
                              Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
                              Emit_Label (Ctx.E, L_H, IR & ": i64");
                              Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & To_String (NB64));
                              Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
                              Emit_Label (Ctx.E, L_B);
                              Emit_Inst (Ctx.E, Lt64 & " = cmp_lt_s.i64 " & IR & ", 64");
                              declare
                                 Safe_IR : constant String := Next_Reg (Ctx.E, "ubs6");
                              begin
                                 Emit_Inst (Ctx.E, Safe_IR & " = select.i64 " & Lt64 & ", " & IR & ", 0");
                                 Emit_Inst (Ctx.E, Sh & " = shr.i64 " & To_String (IV) & ", " & Safe_IR);
                              end;
                              Emit_Inst (Ctx.E, Bt & " = and.i64 " & Sh & ", 1");
                              Emit_Inst (Ctx.E, Sel & " = select.i64 " & Lt64 & ", " & Bt & ", 0");
                              Emit_Inst (Ctx.E, B8 & " = trunc.i8 " & Sel);
                              Emit_Bit_Store (Ctx, Buf, IR, B8);
                              Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
                              Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
                              Emit_Label (Ctx.E, L_E);
                              if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic then
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := 1;
                                 Res.Is_Bit_Packed := True;
                              else
                                 Res.Kind := EK_Slice; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type; Res.Align := 1;
                                 Res.NDims := 1; Res.First_Regs (1) := F_R; Res.Last_Regs (1) := L_R;
                                 Res.Is_Bit_Packed := True;
                              end if;
                           end;
                        elsif RTI.Kind = TK_Scalar and then STI.Kind /= TK_Scalar
                          and then Is_Bool_Bit_Array (STI, Src.Ada_Type)
                        then
                           -- cda201a/b, cd2a31c: pack 1D BOOLEAN array (static or dynamic) into scalar (with sign-extension for signed ints)
                           declare
                              SF, SL : Unbounded_String;
                              NB64   : Unbounded_String;
                              Lim64  : constant String := Next_Reg (Ctx.E, "upl");
                              Lt64   : constant String := Next_Reg (Ctx.E, "uplc");
                              Acc : constant String := Next_Reg (Ctx.E, "upa");
                              L_H : constant String := Next_Label (Ctx.E, "ubp_h");
                              L_B : constant String := Next_Label (Ctx.E, "ubp_b");
                              L_E : constant String := Next_Label (Ctx.E, "ubp_e");
                              IR  : constant String := Next_Reg (Ctx.E, "upi");
                              Cnd : constant String := Next_Reg (Ctx.E, "upc");
                              EP  : constant String := Next_Reg (Ctx.E, "upp");
                              EV  : constant String := Next_Reg (Ctx.E, "upv");
                              E64 : constant String := Next_Reg (Ctx.E, "up6");
                              E1  : constant String := Next_Reg (Ctx.E, "up1");
                              Sh  : constant String := Next_Reg (Ctx.E, "ups");
                              Cur : constant String := Next_Reg (Ctx.E, "upk");
                              Nw  : constant String := Next_Reg (Ctx.E, "upw");
                              Nx  : constant String := Next_Reg (Ctx.E, "upn");
                              Fin : Unbounded_String := To_Unbounded_String (Next_Reg (Ctx.E, "upf"));
                           begin
                              Get_Array_Dim_Bounds (Ctx, Src, 1, SF, SL);
                              NB64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
                              Emit_Inst (Ctx.E, Lt64 & " = cmp_lt_s.i64 " & To_String (NB64) & ", 64");
                              Emit_Inst (Ctx.E, Lim64 & " = select.i64 " & Lt64 & ", " & To_String (NB64) & ", 64");
                              Emit_Entry_Alloca (Ctx.E, Acc & " = alloca i64, align 8");
                              Emit_Inst (Ctx.E, "store.i64 0, " & Acc & ", align 8");
                              Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
                              Emit_Label (Ctx.E, L_H, IR & ": i64");
                              Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Lim64);
                              Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
                              Emit_Label (Ctx.E, L_B);
                              declare
                                 SI : Unbounded_String := To_Unbounded_String (IR);
                                 BV : Unbounded_String;
                              begin
                                 if Length (Src.Bit_Idx_Reg) > 0 then
                                    declare
                                       S2 : constant String := Next_Reg (Ctx.E, "ups2");
                                    begin
                                       Emit_Inst (Ctx.E, S2 & " = add.i64 " & To_String (Src.Bit_Idx_Reg) & ", " & IR);
                                       SI := To_Unbounded_String (S2);
                                    end;
                                 end if;
                                 BV := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (Src.Reg), To_String (SI)));
                                 Emit_Inst (Ctx.E, E64 & " = zext.i64 " & To_String (BV));
                              end;
                              Emit_Inst (Ctx.E, E1 & " = and.i64 " & E64 & ", 1");
                              Emit_Inst (Ctx.E, Sh & " = shl.i64 " & E1 & ", " & IR);
                              Emit_Inst (Ctx.E, Cur & " = load.i64 " & Acc & ", align 8");
                              Emit_Inst (Ctx.E, Nw & " = or.i64 " & Cur & ", " & Sh);
                              Emit_Inst (Ctx.E, "store.i64 " & Nw & ", " & Acc & ", align 8");
                              Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
                              Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
                              Emit_Label (Ctx.E, L_E);
                              Emit_Inst (Ctx.E, To_String (Fin) & " = load.i64 " & Acc & ", align 8");
                              -- Sign-extend narrow bit-width into signed integer or negative-rep enum types (P3-6.2)
                              declare
                                 Res_Rep : constant TREE := Find_Enum_Rep_Type (Ctx, Res_Type);
                              begin
                              if Is_Integer_Type (Res_Type)
                                or else Is_Fixed_Type (Res_Type)
                                or else Enum_Rep_Has_Negative (Res_Rep)
                              then
                                 declare
                                    Need_Sign_Ext : Boolean := False;
                                    St_R : Boolean;
                                    RLo, RHi : Integer_64;
                                 begin
                                    if Enum_Rep_Has_Negative (Res_Rep) then
                                       Need_Sign_Ext := True;
                                    elsif Is_Fixed_Type (Res_Type) then
                                       declare
                                          RT_F : constant TREE := Subst_Resolve_Type (Ctx, Res_Type);
                                          Rng  : constant TREE := (if not Is_Void_Tree (RT_F) and then KIND (RT_F) = DN_FIXED then D (SM_RANGE, RT_F) else CONST_VOID);
                                       begin
                                          if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE
                                            and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng)))
                                          then
                                             Need_Sign_Ext := Eval_Float64 (Safe_SM_Value (D (AS_EXP1, Rng))) < 0.0;
                                          else
                                             Need_Sign_Ext := True;
                                          end if;
                                       end;
                                    else
                                       Get_Discrete_Bounds (Subst_Resolve_Type (Ctx, Res_Type), St_R, RLo, RHi);
                                       Need_Sign_Ext := (not St_R) or else RLo < 0;
                                    end if;
                                    if Need_Sign_Ext then
                                       Fin := To_Unbounded_String (Emit_Sign_Extend_Dyn_Bits_I64 (To_String (Fin), Lim64, 64, "ups"));
                                    end if;
                                 end;
                              end if;
                              -- LRM 13.4 (cd2a23a/b, cd2a24a): reverse-map custom enum SM_REP -> SM_POS via canonical helper!
                              if not Is_Void_Tree (Res_Rep) then
                                 Fin := To_Unbounded_String (Emit_Enum_Rep_I64_To_Pos (Ctx, Res_Rep, To_String (Fin)));
                              end if;
                              end;
                              if To_String (RTI.Pir_Type) = "f32" then
                                 declare
                                    T32 : constant String := Next_Reg (Ctx.E, "up3");
                                 begin
                                    Emit_Inst (Ctx.E, T32 & " = trunc.i32 " & To_String (Fin));
                                    Emit_Inst (Ctx.E, R & " = bitcast.f32 " & T32);
                                 end;
                              elsif To_String (RTI.Pir_Type) = "f64" then
                                 Emit_Inst (Ctx.E, R & " = bitcast.f64 " & To_String (Fin));
                              else
                                 declare
                                    Cv : constant String := Emit_Int_Convert (Ctx, To_String (Fin), "i64", To_String (RTI.Pir_Type));
                                 begin
                                    Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (Cv);
                                    Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := RTI.Align;
                                    return Res;
                                 end;
                              end if;
                              Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                              Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := RTI.Align;
                           end;
                        elsif Is_Bool_Bit_Array (RTI, Res_Type) and then Is_Bool_Bit_Array (STI, Src.Ada_Type) then
                           -- Packed Bool_Arr -> Packed Bool_Arr: copy min(SLen, DLen) bits into zero-init packed buffer!
                           declare
                              SF, SL, DF, DL : Unbounded_String;
                              SLen, DLen     : Unbounded_String;
                              Use_L          : constant String := Next_Reg (Ctx.E, "ubml");
                              Lt             : constant String := Next_Reg (Ctx.E, "ublt");
                              Buf            : constant String := Next_Reg (Ctx.E, "ubbf");
                           begin
                              Get_Array_Dim_Bounds (Ctx, Src, 1, SF, SL);
                              SLen := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
                              if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic and then RTI.Dims (1).Is_Static then
                                 declare
                                    Len : constant Integer_64 := (if RTI.Dims (1).Last >= RTI.Dims (1).First then RTI.Dims (1).Last - RTI.Dims (1).First + 1 else 0);
                                    NBy : constant Natural := Natural'Max (1, Natural ((Len + 7) / 8));
                                    NR  : constant String := Next_Reg (Ctx.E, "ubdn");
                                 begin
                                    Emit_Inst (Ctx.E, NR & " = const.i64 " & Img (Long_Long_Integer (Len)));
                                    DLen := To_Unbounded_String (NR);
                                    Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (NBy) & " x i8], align 1");
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (NBy) & ", align 1");
                                 end;
                              else
                                 Emit_Index_Bounds (Ctx, RTI.Dims (1).Idx_Type, DF, DL);
                                 DLen := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (DF), To_String (DL)));
                                 declare
                                    PBy   : constant String := Emit_Packed_Byte_Size (Ctx, To_String (DLen));
                                    AlB   : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, PBy, 1, "ub");
                                    Buf_U : Unbounded_String;
                                 begin
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Buf_U);
                                    Emit_Inst (Ctx.E, Buf & " = ptr_add.i64 " & To_String (Buf_U) & ", 0");
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & AlB & ", align 1");
                                 end;
                              end if;
                              Emit_Inst (Ctx.E, Lt & " = cmp_lt_s.i64 " & To_String (SLen) & ", " & To_String (DLen));
                              Emit_Inst (Ctx.E, Use_L & " = select.i64 " & Lt & ", " & To_String (SLen) & ", " & To_String (DLen));
                              Emit_Packed_Bit_Copy (Ctx, Buf, "0", To_String (Src.Reg), To_String (Src.Bit_Idx_Reg), Use_L, May_Alias => False);
                              if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic then
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := 1;
                                 Res.Is_Bit_Packed := True;
                              else
                                 Res.Kind := EK_Slice; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type;
                                 Res.Align := 1; Res.NDims := 1;
                                 Res.First_Regs (1) := DF; Res.Last_Regs (1) := DL;
                                 Res.Is_Bit_Packed := True;
                              end if;
                           end;
                        elsif Is_Bool_Bit_Array (RTI, Res_Type) and then STI.Kind /= TK_Scalar then
                           -- Composite -> Packed Bool bit-array (cd4061a): copy raw bytes directly into packed buffer + tail mask!
                           declare
                              F_R, L_R : Unbounded_String;
                              NB64     : Unbounded_String;
                              Buf      : constant String := Next_Reg (Ctx.E, "ucbf");
                              SSz64    : Unbounded_String;
                              DSz64    : Unbounded_String;
                              Lt_B     : constant String := Next_Reg (Ctx.E, "uclb");
                              Cpy_B    : constant String := Next_Reg (Ctx.E, "uccb");
                           begin
                              Emit_UC_Val_Bytes (Src, STI, SSz64);
                              if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic and then RTI.Dims (1).Is_Static then
                                 declare
                                    Len : constant Integer_64 := (if RTI.Dims (1).Last >= RTI.Dims (1).First then RTI.Dims (1).Last - RTI.Dims (1).First + 1 else 0);
                                    NBy : constant Natural := Natural'Max (1, Natural ((Len + 7) / 8));
                                    NR  : constant String := Next_Reg (Ctx.E, "ucn0");
                                    DR  : constant String := Next_Reg (Ctx.E, "ucd0");
                                 begin
                                    Emit_Inst (Ctx.E, NR & " = const.i64 " & Img (Long_Long_Integer (Len)));
                                    Emit_Inst (Ctx.E, DR & " = const.i64 " & Img (NBy));
                                    NB64  := To_Unbounded_String (NR);
                                    DSz64 := To_Unbounded_String (DR);
                                    Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (NBy) & " x i8], align 1");
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (NBy) & ", align 1");
                                 end;
                              else
                                 Emit_Index_Bounds (Ctx, RTI.Dims (1).Idx_Type, F_R, L_R);
                                 NB64  := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_R), To_String (L_R)));
                                 DSz64 := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, To_String (NB64)));
                                 declare
                                    AlB   : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (DSz64), 1, "uc");
                                    Buf_U : Unbounded_String;
                                 begin
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Buf_U);
                                    Emit_Inst (Ctx.E, Buf & " = ptr_add.i64 " & To_String (Buf_U) & ", 0");
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & AlB & ", align 1");
                                 end;
                              end if;
                              Emit_Inst (Ctx.E, Lt_B & " = cmp_lt_s.i64 " & To_String (SSz64) & ", " & To_String (DSz64));
                              Emit_Inst (Ctx.E, Cpy_B & " = select.i64 " & Lt_B & ", " & To_String (SSz64) & ", " & To_String (DSz64));
                              Emit_Inst (Ctx.E, "memcpy " & Buf & ", " & To_String (Src.Reg) & ", " & Cpy_B & ", align 1");
                              Emit_Packed_Tail_Mask (Ctx, Buf, To_String (NB64));
                              if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic then
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := 1;
                                 Res.Is_Bit_Packed := True;
                              else
                                 Res.Kind := EK_Slice; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type;
                                 Res.Align := 1; Res.NDims := 1;
                                 Res.First_Regs (1) := F_R; Res.Last_Regs (1) := L_R;
                                 Res.Is_Bit_Packed := True;
                              end if;
                           end;
                        elsif Is_Bool_Bit_Array (STI, Src.Ada_Type) and then RTI.Kind /= TK_Scalar then
                           -- Packed Bool bit-array -> Composite (cd4061a): copy packed bits into target bytes (preserving narrow sign-ext!)
                           declare
                              SF, SL : Unbounded_String;
                              NB64   : Unbounded_String;
                              Is_Dyn_Tgt : constant Boolean := Is_Dyn_Arr_UC (RTI);
                              DSz    : constant Natural := Natural'Max (1, RTI.Byte_Size);
                              DAl    : constant Natural := Natural'Max (1, RTI.Align);
                              DF, DL : Str_Array_4;
                              ND_T   : constant Natural := Natural'Max (1, Natural'Min (RTI.NDims, Max_Array_Dims));
                              MaxB_R : Unbounded_String;
                              LtM    : constant String := Next_Reg (Ctx.E, "uplm");
                              Lim    : constant String := Next_Reg (Ctx.E, "upli");
                              Buf    : constant String := Next_Reg (Ctx.E, "upbf");
                           begin
                              Get_Array_Dim_Bounds (Ctx, Src, 1, SF, SL);
                              NB64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
                              if Is_Dyn_Tgt then
                                 declare
                                    ETI_T        : constant Type_Info := Get_Type_Info (Ctx, RTI.Elem_Type);
                                    Tot64, Byt64 : Unbounded_String;
                                    Buf_U        : Unbounded_String;
                                    MB           : constant String := Next_Reg (Ctx.E, "upmb");
                                 begin
                                    for D_I in 1 .. ND_T loop
                                       Emit_Index_Bounds (Ctx, RTI.Dims (D_I).Idx_Type, DF (D_I), DL (D_I));
                                    end loop;
                                    Emit_Array_Byte_Size_I64 (Ctx, DF, DL, ND_T, Elem_Storage_Size (ETI_T), Tot64, Byt64, Is_Bit_Packed => RTI.Is_Bit_Packed);
                                    declare
                                       AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt64), 1, "up");
                                    begin
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", " & Img (DAl), "ptr", Buf_U);
                                       Emit_Inst (Ctx.E, Buf & " = ptr_add.i64 " & To_String (Buf_U) & ", 0");
                                       Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & AlB & ", align " & Img (DAl));
                                    end;
                                    Emit_Inst (Ctx.E, MB & " = mul.i64 " & To_String (Byt64) & ", 8");
                                    MaxB_R := To_Unbounded_String (MB);
                                 end;
                              else
                                 Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (DSz) & " x i8], align " & Img (DAl));
                                 Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (DSz) & ", align " & Img (DAl));
                                 MaxB_R := To_Unbounded_String (Img (DSz * 8));
                              end if;
                              Emit_Inst (Ctx.E, LtM & " = cmp_lt_s.i64 " & To_String (NB64) & ", " & To_String (MaxB_R));
                              Emit_Inst (Ctx.E, Lim & " = select.i64 " & LtM & ", " & To_String (NB64) & ", " & To_String (MaxB_R));
                              Emit_Packed_Bit_Copy (Ctx, Buf, "0", To_String (Src.Reg), To_String (Src.Bit_Idx_Reg), Lim, May_Alias => False);
                              -- Sign-extend narrow signed integer single-component record (cd4061a: 5-bit -7 -> i8 -7)
                              if RTI.Kind = TK_Record and then DSz <= 8 then
                                 declare
                                    BR : constant TREE := Subst_Base_Type (Ctx, Res_Type);
                                    CL : constant TREE := (if not Is_Void_Tree (BR) and then KIND (BR) = DN_RECORD then D (SM_COMP_LIST, BR) else CONST_VOID);
                                 begin
                                    if not Is_Void_Tree (CL) and then not Is_Void_Tree (D (AS_DECL_S, CL)) then
                                       declare
                                          DL_C : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
                                          C1 : TREE;
                                       begin
                                          if not IS_EMPTY (DL_C) then
                                             POP (DL_C, C1);
                                             if IS_EMPTY (DL_C) and then KIND (C1) = DN_VARIABLE_DECL then
                                                declare
                                                   NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, C1));
                                                   CID : TREE;
                                                begin
                                                   if not IS_EMPTY (NS) then
                                                      POP (NS, CID);
                                                      if IS_EMPTY (NS) then
                                                         declare
                                                            CT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, CID));
                                                            CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                                                            St_C : Boolean := False;
                                                            CLo, CHi : Integer_64 := 0;
                                                         begin
                                                            if Is_Integer_Type (CT) then
                                                               Get_Discrete_Bounds (CT, St_C, CLo, CHi);
                                                               if not St_C or else CLo < 0 then
                                                                  declare
                                                                     FBits : constant Natural := CTI.Byte_Size * 8;
                                                                     Lv0   : constant String := Next_Reg (Ctx.E, "rslv");
                                                                     Lv64  : Unbounded_String;
                                                                     S64   : Unbounded_String;
                                                                     OutV  : Unbounded_String;
                                                                  begin
                                                                     Emit_Inst (Ctx.E, Lv0 & " = load." & To_String (CTI.Pir_Type) & " " & Buf & ", align " & Img (DAl));
                                                                     Lv64 := To_Unbounded_String (Emit_Int_Convert (Ctx, Lv0, To_String (CTI.Pir_Type), "i64"));
                                                                     S64  := To_Unbounded_String (Emit_Sign_Extend_Dyn_Bits_I64 (To_String (Lv64), Lim, FBits, "rs"));
                                                                     OutV := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (S64), "i64", To_String (CTI.Pir_Type)));
                                                                     Emit_Inst (Ctx.E, "store." & To_String (CTI.Pir_Type) & " " & To_String (OutV) & ", " & Buf & ", align " & Img (DAl));
                                                                  end;
                                                               end if;
                                                            end if;
                                                         end;
                                                      end if;
                                                   end if;
                                                end;
                                             end if;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                              if Is_Dyn_Tgt then
                                 Res.Kind := EK_Slice; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type;
                                 Res.Align := DAl; Res.NDims := ND_T;
                                 for D_I in 1 .. ND_T loop
                                    Res.First_Regs (D_I) := DF (D_I);
                                    Res.Last_Regs (D_I)  := DL (D_I);
                                 end loop;
                              else
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := DAl;
                              end if;
                           end;
                        elsif RTI.Kind /= TK_Scalar and then STI.Kind /= TK_Scalar then
                           -- Composite -> Composite: handle static, dynamic constrained, and unconstrained arrays!
                           if Is_Dyn_Arr_UC (RTI) or else Is_Dyn_Arr_UC (STI) then
                              declare
                                 SSz64  : Unbounded_String;
                                 DSz64  : Unbounded_String;
                                 Cp_Lt  : constant String := Next_Reg (Ctx.E, "uccl");
                                 Cp_Sz  : constant String := Next_Reg (Ctx.E, "uccs");
                              begin
                                 Emit_UC_Val_Bytes (Src, STI, SSz64);
                                 if Is_Dyn_Arr_UC (RTI) then
                                    declare
                                       EAl_D  : Natural;
                                       ND_D   : Natural;
                                       Fs, Ls : Str_Array_4;
                                       Buf_U  : Unbounded_String;
                                    begin
                                       Emit_UC_Alloc_Dyn_Arr (True, EAl_D, ND_D, Fs, Ls, DSz64, Buf_U);
                                       Emit_Inst (Ctx.E, Cp_Lt & " = cmp_lt_s.i64 " & To_String (SSz64) & ", " & To_String (DSz64));
                                       Emit_Inst (Ctx.E, Cp_Sz & " = select.i64 " & Cp_Lt & ", " & To_String (SSz64) & ", " & To_String (DSz64));
                                       Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_U) & ", " & To_String (Src.Reg) & ", " & Cp_Sz & ", align 1");
                                       Res.Kind := EK_Slice; Res.Reg := Buf_U;
                                       Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type;
                                       Res.Align := EAl_D; Res.NDims := ND_D;
                                       Res.First_Regs := Fs; Res.Last_Regs := Ls;
                                    end;
                                 else
                                    declare
                                       Buf : constant String := Next_Reg (Ctx.E, "ucb");
                                       DSz : constant Natural := Natural'Max (1, RTI.Byte_Size);
                                       Al  : constant Natural := Natural'Max (1, RTI.Align);
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (DSz) & " x i8], align " & Img (Al));
                                       Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (DSz) & ", align " & Img (Al));
                                       Emit_Inst (Ctx.E, Cp_Lt & " = cmp_lt_s.i64 " & To_String (SSz64) & ", " & Img (DSz));
                                       Emit_Inst (Ctx.E, Cp_Sz & " = select.i64 " & Cp_Lt & ", " & To_String (SSz64) & ", " & Img (DSz));
                                       Emit_Inst (Ctx.E, "memcpy " & Buf & ", " & To_String (Src.Reg) & ", " & Cp_Sz & ", align 1");
                                       Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                       Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Al;
                                    end;
                                 end if;
                              end;
                           else
                              declare
                                 Buf : constant String := Next_Reg (Ctx.E, "ucb");
                                 Sz  : constant Natural := Natural'Max (1, Natural'Min (STI.Byte_Size, RTI.Byte_Size));
                                 DSz : constant Natural := Natural'Max (1, RTI.Byte_Size);
                                 Al  : constant Natural := Natural'Max (1, RTI.Align);
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (DSz) & " x i8], align " & Img (Al));
                                 Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (DSz) & ", align " & Img (Al));
                                 Emit_Inst (Ctx.E, "memcpy " & Buf & ", " & To_String (Src.Reg) & ", " & Img (Sz) & ", align 1");
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Al;
                              end;
                           end if;
                        elsif RTI.Kind /= TK_Scalar and then STI.Kind = TK_Scalar then
                           -- Scalar -> Composite: stage custom enum SM_REP in 8-byte buffer & support dynamic target arrays
                           declare
                              Src_BT   : constant TREE := Find_Enum_Rep_Type (Ctx, Src.Ada_Type);
                              Store_R  : Unbounded_String := Src.Reg;
                              Store_PT : Unbounded_String := Src.Pir_Type;
                              Src_Sz   : Natural := Natural'Max (1, STI.Byte_Size);
                              Src_Al   : Natural := Natural'Max (1, STI.Align);
                              STmp     : constant String := Next_Reg (Ctx.E, "ucs");
                           begin
                              if not Is_Void_Tree (Src_BT) then
                                 Store_R  := To_Unbounded_String (Emit_Enum_Pos_To_Rep_I64 (Ctx, Src_BT, To_String (Src.Reg), To_String (Src.Pir_Type)));
                                 Store_PT := To_Unbounded_String ("i64");
                                 Src_Sz   := 8;
                                 Src_Al   := 8;
                              end if;
                              Emit_Entry_Alloca (Ctx.E, STmp & " = alloca [" & Img (Src_Sz) & " x i8], align " & Img (Src_Al));
                              Emit_Inst (Ctx.E, "store." & To_String (Store_PT) & " " & To_String (Store_R) & ", " & STmp & ", align " & Img (Src_Al));
                              if Is_Dyn_Arr_UC (RTI) then
                                 declare
                                    EAl_D  : Natural;
                                    ND_D   : Natural;
                                    Fs, Ls : Str_Array_4;
                                    DSz64  : Unbounded_String;
                                    Cp_Lt  : constant String := Next_Reg (Ctx.E, "uccl");
                                    Cp_Sz  : constant String := Next_Reg (Ctx.E, "uccs");
                                    Buf_U  : Unbounded_String;
                                 begin
                                    Emit_UC_Alloc_Dyn_Arr (False, EAl_D, ND_D, Fs, Ls, DSz64, Buf_U);
                                    Emit_Inst (Ctx.E, Cp_Lt & " = cmp_lt_s.i64 " & To_String (DSz64) & ", " & Img (Src_Sz));
                                    Emit_Inst (Ctx.E, Cp_Sz & " = select.i64 " & Cp_Lt & ", " & To_String (DSz64) & ", " & Img (Src_Sz));
                                    Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_U) & ", " & STmp & ", " & Cp_Sz & ", align 1");
                                    Res.Kind := EK_Slice; Res.Reg := Buf_U;
                                    Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type;
                                    Res.Align := EAl_D; Res.NDims := ND_D;
                                    Res.First_Regs := Fs; Res.Last_Regs := Ls;
                                 end;
                              else
                                 declare
                                    Buf : constant String := Next_Reg (Ctx.E, "ucb");
                                    DSz : constant Natural := Natural'Max (1, RTI.Byte_Size);
                                    Cp  : constant Natural := Natural'Min (Src_Sz, DSz);
                                    Al  : constant Natural := Natural'Max (1, RTI.Align);
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (DSz) & " x i8], align " & Img (Al));
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (DSz) & ", align 1");
                                    Emit_Inst (Ctx.E, "memcpy " & Buf & ", " & STmp & ", " & Img (Cp) & ", align 1");
                                    Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (Buf);
                                    Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Al;
                                 end;
                              end if;
                           end;
                        elsif RTI.Kind = TK_Scalar and then STI.Kind /= TK_Scalar then
                           -- Composite -> Scalar: support dynamic source arrays & full 8-byte enum SM_REP staging
                           declare
                              Res_BT   : constant TREE := Find_Enum_Rep_Type (Ctx, Res_Type);
                              Has_Rep  : constant Boolean := not Is_Void_Tree (Res_BT);
                              Buf      : constant String := Next_Reg (Ctx.E, "ucb");
                              RSz      : constant Natural := (if Has_Rep then 8 else Natural'Max (1, RTI.Byte_Size));
                              Al       : constant Natural := (if Has_Rep then 8 else Natural'Max (1, RTI.Align));
                              SSz64    : Unbounded_String;
                              Cp_Lt    : constant String := Next_Reg (Ctx.E, "uccl");
                              Cp_Sz    : constant String := Next_Reg (Ctx.E, "uccs");
                              Out_R    : Unbounded_String;
                           begin
                              Emit_UC_Val_Bytes (Src, STI, SSz64);
                              Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (RSz) & " x i8], align " & Img (Al));
                              Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (RSz) & ", align " & Img (Al));
                              Emit_Inst (Ctx.E, Cp_Lt & " = cmp_lt_s.i64 " & To_String (SSz64) & ", " & Img (RSz));
                              Emit_Inst (Ctx.E, Cp_Sz & " = select.i64 " & Cp_Lt & ", " & To_String (SSz64) & ", " & Img (RSz));
                              Emit_Inst (Ctx.E, "memcpy " & Buf & ", " & To_String (Src.Reg) & ", " & Cp_Sz & ", align 1");
                              if Has_Rep then
                                 declare
                                    R64  : constant String := Next_Reg (Ctx.E, "ucr6");
                                    In64 : Unbounded_String;
                                    PosR : Unbounded_String;
                                 begin
                                    Emit_Inst (Ctx.E, R64 & " = load.i64 " & Buf & ", align 8");
                                    if Enum_Rep_Has_Negative (Res_BT) then
                                       -- Sign-extend from Cp_Sz bytes (when Cp_Sz in 1..7)
                                       declare
                                          Bts : constant String := Next_Reg (Ctx.E, "ucbt");
                                       begin
                                          Emit_Inst (Ctx.E, Bts & " = shl.i64 " & Cp_Sz & ", 3");
                                          In64 := To_Unbounded_String (Emit_Sign_Extend_Dyn_Bits_I64 (R64, Bts, 64, "uc"));
                                       end;
                                    else
                                       In64 := To_Unbounded_String (R64);
                                    end if;
                                    PosR := To_Unbounded_String (Emit_Enum_Rep_I64_To_Pos (Ctx, Res_BT, To_String (In64)));
                                    Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (PosR), "i64", To_String (RTI.Pir_Type)));
                                 end;
                              else
                                 Emit_Inst (Ctx.E, R & " = load." & To_String (RTI.Pir_Type) & " " & Buf & ", align " & Img (Al));
                                 Out_R := To_Unbounded_String (R);
                              end if;
                              Res.Kind := EK_Scalar; Res.Reg := Out_R;
                              Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Natural'Max (1, RTI.Align);
                           end;
                        elsif To_String (Src.Pir_Type) = To_String (RTI.Pir_Type)
                          or else (STI.Kind = TK_Scalar and then RTI.Kind = TK_Scalar)
                        then
                           -- LRM 13.3 + 13.9: map enumeration SM_REP codes via canonical helpers
                           declare
                              Src_BT      : constant TREE := Find_Enum_Rep_Type (Ctx, Src.Ada_Type);
                              Res_BT      : constant TREE := Find_Enum_Rep_Type (Ctx, Res_Type);
                              Eff_Src     : Expr_Val := Src;
                              Eff_STI     : Type_Info := STI;
                              Src_Has_Rep : constant Boolean := not Is_Void_Tree (Src_BT);
                              Res_Has_Rep : constant Boolean := not Is_Void_Tree (Res_BT);
                           begin
                              if Src_Has_Rep then
                                 declare
                                    RV : constant String :=
                                      Emit_Enum_Pos_To_Rep_I64 (Ctx, Src_BT, To_String (Src.Reg), To_String (Src.Pir_Type));
                                 begin
                                    Eff_Src.Reg       := To_Unbounded_String (RV);
                                    Eff_Src.Pir_Type  := To_Unbounded_String ("i64");
                                    Eff_STI.Pir_Type  := To_Unbounded_String ("i64");
                                    Eff_STI.Byte_Size := 8;
                                    Eff_STI.Align     := 8;
                                 end;
                              end if;

                              if Res_Has_Rep then
                                 declare
                                    SPT  : constant String := To_String (Eff_Src.Pir_Type);
                                    V64  : Unbounded_String;
                                    PosR : Unbounded_String;
                                    Fin  : Unbounded_String;
                                 begin
                                    if SPT = "ptr" then
                                       declare
                                          P2I : constant String := Next_Reg (Ctx.E, "ep2i");
                                       begin
                                          Emit_Inst (Ctx.E, P2I & " = ptrtoint.i64 " & To_String (Eff_Src.Reg));
                                          V64 := To_Unbounded_String (P2I);
                                       end;
                                    elsif SPT = "f32" then
                                       declare
                                          B32 : constant String := Next_Reg (Ctx.E, "ef32");
                                       begin
                                          Emit_Inst (Ctx.E, B32 & " = bitcast.i32 " & To_String (Eff_Src.Reg));
                                          V64 := To_Unbounded_String (Emit_Int_Convert (Ctx, B32, "i32", "i64", Is_Unsigned => True));
                                       end;
                                    elsif SPT = "f64" then
                                       declare
                                          B64 : constant String := Next_Reg (Ctx.E, "ef64");
                                       begin
                                          Emit_Inst (Ctx.E, B64 & " = bitcast.i64 " & To_String (Eff_Src.Reg));
                                          V64 := To_Unbounded_String (B64);
                                       end;
                                    else
                                       V64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Eff_Src.Reg), SPT, "i64",
                                         Is_Unsigned => Is_Unsigned_Scalar (Eff_Src.Ada_Type, SPT)));
                                    end if;
                                    PosR := To_Unbounded_String (Emit_Enum_Rep_I64_To_Pos (Ctx, Res_BT, To_String (V64)));
                                    Fin  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (PosR), "i64", To_String (RTI.Pir_Type)));
                                    Res.Kind := EK_Scalar; Res.Reg := Fin;
                                    Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := RTI.Align;
                                 end;
                              elsif Src_Has_Rep and then To_String (RTI.Pir_Type) /= "ptr"
                                and then To_String (RTI.Pir_Type) /= "f32" and then To_String (RTI.Pir_Type) /= "f64"
                              then
                                 declare
                                    Fin : constant String := Emit_Int_Convert (Ctx, To_String (Eff_Src.Reg), "i64", To_String (RTI.Pir_Type));
                                 begin
                                    Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (Fin);
                                    Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := RTI.Align;
                                 end;
                              elsif To_String (Eff_Src.Pir_Type) = To_String (RTI.Pir_Type) then
                                 Res := Eff_Src;
                                 Res.Ada_Type := Res_Type;
                              elsif To_String (Eff_Src.Pir_Type) = "ptr" and then To_String (RTI.Pir_Type) = "i64" then
                                 Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & To_String (Eff_Src.Reg));
                                 Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type;
                              elsif To_String (RTI.Pir_Type) = "ptr" and then To_String (Eff_Src.Pir_Type) = "i64" then
                                 Emit_Inst (Ctx.E, R & " = inttoptr.ptr " & To_String (Eff_Src.Reg));
                                 Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type;
                              elsif Eff_STI.Byte_Size /= RTI.Byte_Size
                                or else To_String (Eff_Src.Pir_Type) = "ptr"
                                or else To_String (RTI.Pir_Type) = "ptr"
                              then
                                 declare
                                    Buf : constant String := Next_Reg (Ctx.E, "ucb");
                                    Sz  : constant Natural := Natural'Max (Eff_STI.Byte_Size, RTI.Byte_Size);
                                    Al  : constant Natural := Natural'Max (Eff_STI.Align, RTI.Align);
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (Natural'Max (1, Sz)) & " x i8], align " & Img (Natural'Max (1, Al)));
                                    Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (Natural'Max (1, Sz)) & ", align 1");
                                    Emit_Inst (Ctx.E, "store." & To_String (Eff_Src.Pir_Type) & " " & To_String (Eff_Src.Reg) & ", " & Buf & ", align " & Img (Natural'Max (1, Eff_STI.Align)));
                                    Emit_Inst (Ctx.E, R & " = load." & To_String (RTI.Pir_Type) & " " & Buf & ", align " & Img (Natural'Max (1, RTI.Align)));
                                    Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                                    Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Natural'Max (1, RTI.Align);
                                 end;
                              else
                                 Emit_Inst (Ctx.E, R & " = bitcast." & To_String (RTI.Pir_Type) & " " & To_String (Eff_Src.Reg));
                                 Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                                 Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type;
                              end if;
                           end;
                        end if;
                        return Res;
                     end;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- Helper: extract (ptr, first, len) from an Ada String Expr_Val
      declare
      procedure Emit_Str_Ptr_Len
        (SV    : Expr_Val;
         Ptr_S : out Unbounded_String;
         F_S   : out Unbounded_String;
         Len_S : out Unbounded_String)
      is
         F, L : Unbounded_String;
      begin
         Get_Array_Dim_Bounds (Ctx, SV, 1, F, L);
         declare
            L64 : constant String := Emit_Dim_Len_I64 (Ctx, To_String (F), To_String (L));
            F32 : constant String := Emit_Int_Convert (Ctx, To_String (F), "i64", "i32");
            Cl  : constant String := Emit_Int_Convert (Ctx, L64, "i64", "i32");
         begin
            Ptr_S := SV.Reg;
            F_S   := To_Unbounded_String (F32);
            Len_S := To_Unbounded_String (Cl);
         end;
      end Emit_Str_Ptr_Len;

      function Is_File_Arg (Arg_Node : TREE) return Boolean is
         ATy : constant TREE := (if not Is_Void_Tree (Arg_Node) and then KIND (Arg_Node) in CLASS_EXP
                                 then Subst_Tree (Ctx, D (SM_EXP_TYPE, Arg_Node)) else CONST_VOID);
      begin
         return not Is_Void_Tree (ATy) and then Is_Record_Type (ATy);
      end Is_File_Arg;

      function Is_Str_Arg (Arg_Node : TREE) return Boolean is
         ATy : constant TREE := (if not Is_Void_Tree (Arg_Node) and then KIND (Arg_Node) in CLASS_EXP
                                 then Subst_Tree (Ctx, D (SM_EXP_TYPE, Arg_Node)) else CONST_VOID);
      begin
         if not Is_Void_Tree (Arg_Node) and then KIND (Arg_Node) = DN_STRING_LITERAL then
            return True;
         end if;
         return not Is_Void_Tree (ATy) and then Is_String_Type (ATy);
      end Is_Str_Arg;

      function Emit_File_Ptr_Or_Null (Has_File : Boolean) return String is
      begin
         if Has_File then
            declare
               FV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            begin
               return To_String (FV.Reg);
            end;
         end if;
         return "0";
      end Emit_File_Ptr_Or_Null;

      -- P3-6.11 & P6-W3.6: Shared DATA_ERROR range check delegating to canonical Emit_Range_Check
      procedure Emit_Inst_Range_Data_Check_RTL (Val_R : String; Pir_T : String; Check_T : TREE) is
         RT : constant TREE := Subst_Resolve_Type (Ctx, Check_T);
      begin
         if Is_Void_Tree (RT) or else not Ctx.Enable_Checks then
            return;
         end if;
         Add_Global_Decl (Ctx.E, "@__ada_exc_data_error",
           "extern @__ada_exc_data_error = global i8, align 1");
         -- Special case: FIXED_IO.Get validates raw parsed f64 against fixed-point subtype bounds before rounding to ticks
         if Is_Fixed_Type (RT) and then (Pir_T = "f64" or else Pir_T = "f32") then
            declare
               V64 : constant String :=
                 (if Pir_T = "f64" then Val_R else Emit_Scalar_Coerce (Ctx, Val_R, Pir_T, "f64"));
               Rng : constant TREE := D (SM_RANGE, RT);
               L_R, H_R : Unbounded_String;
               Have_B   : Boolean := False;
               SR_PT, LR0, HR0 : Unbounded_String;

               function Fixed_Bound_To_F64 (R : String; PT : String) return String is
               begin
                  if PT = "f64" then
                     return R;
                  elsif PT = "f32" then
                     return Emit_Scalar_Coerce (Ctx, R, "f32", "f64");
                  else
                     return Emit_Fixed_Ticks_To_F64 (Ctx, R, RT, "fx");
                  end if;
               end Fixed_Bound_To_F64;
            begin
               if Try_Load_Saved_Range (Ctx, RT, SR_PT, LR0, HR0) then
                  L_R := To_Unbounded_String (Fixed_Bound_To_F64 (To_String (LR0), To_String (SR_PT)));
                  H_R := To_Unbounded_String (Fixed_Bound_To_F64 (To_String (HR0), To_String (SR_PT)));
                  Have_B := True;
               elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                  declare
                     E1 : constant TREE := D (AS_EXP1, Rng);
                     E2 : constant TREE := D (AS_EXP2, Rng);
                  begin
                     if Has_Static_Val (Safe_SM_Value (E1)) and then Has_Static_Val (Safe_SM_Value (E2)) then
                        L_R := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, Eval_Float64 (Safe_SM_Value (E1)), "f64", "fxdl", Raise_On_Overflow => False));
                        H_R := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, Eval_Float64 (Safe_SM_Value (E2)), "f64", "fxdh", Raise_On_Overflow => False));
                     else
                        declare
                           EV1 : constant Expr_Val := Emit_Expr (Ctx, E1, RT);
                           EV2 : constant Expr_Val := Emit_Expr (Ctx, E2, RT);
                        begin
                           L_R := To_Unbounded_String (Fixed_Bound_To_F64 (To_String (EV1.Reg), To_String (EV1.Pir_Type)));
                           H_R := To_Unbounded_String (Fixed_Bound_To_F64 (To_String (EV2.Reg), To_String (EV2.Pir_Type)));
                        end;
                     end if;
                     Have_B := True;
                  end;
               end if;
               if Have_B then
                  Emit_Float_Bounds_Check (Ctx, V64, "f64", To_String (L_R), To_String (H_R), Tag => "@__ada_exc_data_error");
               end if;
            end;
            return;
         end if;
         Emit_Range_Check (Ctx, Val_R, Pir_T, Check_T, Tag => "@__ada_exc_data_error");
      end Emit_Inst_Range_Data_Check_RTL;

      -- Shared file lifecycle/query emitter for TEXT_IO, SEQUENTIAL_IO, and DIRECT_IO
      function Try_Emit_Common_File_Op return Boolean is
      begin
         if Name = "CLOSE" or else Name = "DELETE" or else Name = "RESET" then
            declare
               FLV   : constant Expr_Val := Emit_LValue (Ctx, Args (1));
               Dummy : Unbounded_String;
            begin
               if Name = "CLOSE" then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_close", To_String (FLV.Reg), "", Dummy);
               elsif Name = "DELETE" then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_delete", To_String (FLV.Reg), "", Dummy);
               elsif NArg = 2 then
                  declare
                     MV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
                     M32 : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32");
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_reset_mode", To_String (FLV.Reg) & ", " & M32, "", Dummy);
                  end;
               else
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_reset", To_String (FLV.Reg), "", Dummy);
               end if;
            end;
            return True;
         elsif Name = "IS_OPEN" or else Name = "MODE" then
            declare
               FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
               Fn  : constant String := (if Name = "IS_OPEN" then "@__ada_tio_is_open" else "@__ada_tio_mode");
               RV  : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "i8", RV);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Ada_Type := Res_Type; Res.Align := 1;
            end;
            return True;
         elsif Name = "NAME" or else Name = "FORM" then
            declare
               FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
               LP  : constant String := Next_Reg (Ctx.E, "nflp");
               LV  : constant String := Next_Reg (Ctx.E, "nfl");
               One : constant String := Next_Reg (Ctx.E, "nf1");
               Fn  : constant String := (if Name = "NAME" then "@__ada_tio_name" else "@__ada_tio_form");
               RV  : Unbounded_String;
            begin
               Emit_Entry_Alloca (Ctx.E, LP & " = alloca i32, align 4");
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg) & ", " & LP, "ptr", RV);
               Emit_Inst (Ctx.E, LV & " = load.i32 " & LP & ", align 4");
               Emit_Inst (Ctx.E, One & " = const.i64 1");
               Res.Kind := EK_Slice; Res.Reg := RV; Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Ada_Type := Res_Type; Res.Align := 1; Res.NDims := 1;
               Res.First_Regs (1) := To_Unbounded_String (One);
               Res.Last_Regs (1)  := To_Unbounded_String (Emit_Int_Convert (Ctx, LV, "i32", "i64"));
            end;
            return True;
         end if;
         return False;
      end Try_Emit_Common_File_Op;

      -- Check if enclosing package is an instantiation of TEXT_IO.{INTEGER,FLOAT,FIXED,ENUMERATION}_IO,
      -- SEQUENTIAL_IO, or DIRECT_IO
      begin
      declare
         Reg : constant TREE := (if KIND (Def) in CLASS_SOURCE_NAME then D (XD_REGION, Def) else CONST_VOID);
      begin
         if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID then
            declare
               PUD : constant TREE := D (SM_UNIT_DESC, Reg);
            begin
               if not Is_Void_Tree (PUD) and then KIND (PUD) = DN_INSTANTIATION then
                  declare
                     Gen_P : constant TREE := Get_Name_Defn (D (AS_NAME, PUD));
                     GP_N  : constant String := Sym_Name (Gen_P);
                  begin
                     -- Extract instantiated generic parameter type (first DN_SUBTYPE_DECL in SM_DECL_S)
                     if (GP_N = "INTEGER_IO" or else GP_N = "FLOAT_IO"
                         or else GP_N = "FIXED_IO" or else GP_N = "ENUMERATION_IO")
                       and then not Is_Void_Tree (Gen_P)
                       and then KIND (Gen_P) in CLASS_SOURCE_NAME
                       and then Is_Predefined_Top_Pkg (D (XD_REGION, Canonical_Def (Gen_P)), "TEXT_IO")
                     then
                        declare
                           Inst_T : TREE := CONST_VOID;
                           DS     : constant TREE := D (SM_DECL_S, PUD);

                           procedure Emit_Field_Check (R32 : String) is
                           begin
                              if Ctx.Enable_Checks then
                                 declare
                                    Bad : constant String := Next_Reg (Ctx.E, "iofb");
                                 begin
                                    Emit_Inst (Ctx.E, Bad & " = cmp_lt_s.i32 " & R32 & ", 0");
                                    Emit_Check_Fail_If (Ctx, Bad);
                                 end;
                              end if;
                           end Emit_Field_Check;

                           procedure Emit_Base_Check (R32 : String) is
                           begin
                              if Ctx.Enable_Checks then
                                 declare
                                    LoC : constant String := Next_Reg (Ctx.E, "iob1");
                                    HiC : constant String := Next_Reg (Ctx.E, "iob2");
                                    Bad : constant String := Next_Reg (Ctx.E, "iobb");
                                 begin
                                    Emit_Inst (Ctx.E, LoC & " = cmp_lt_s.i32 " & R32 & ", 2");
                                    Emit_Inst (Ctx.E, HiC & " = cmp_gt_s.i32 " & R32 & ", 16");
                                    Emit_Inst (Ctx.E, Bad & " = or.i8 " & LoC & ", " & HiC);
                                    Emit_Check_Fail_If (Ctx, Bad);
                                 end;
                              end if;
                           end Emit_Base_Check;
                        begin
                           if not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS)) then
                              declare
                                 D1 : constant TREE := HEAD (LIST (DS));
                              begin
                                 if KIND (D1) = DN_SUBTYPE_DECL then
                                    Inst_T := Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (AS_SOURCE_NAME, D1)));
                                 end if;
                              end;
                           end if;

                        if Name = "PUT" then
                           Handled := True;
                           if Is_Str_Arg (Args (1)) then
                              -- PUT(TO : out STRING; ITEM : ...; ...)
                              declare
                                 Dst : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 DP, DF, DL : Unbounded_String;
                                 Dummy : Unbounded_String;
                              begin
                                 Emit_Str_Ptr_Len (Dst, DP, DF, DL);
                                 pragma Unreferenced (DF);
                                 if GP_N = "INTEGER_IO" then
                                    declare
                                       IV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
                                       BV  : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                                       I64 : constant String := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i64",
                                         Is_Unsigned => Is_Unsigned_Scalar (IV.Ada_Type, To_String (IV.Pir_Type)));
                                       B32 : constant String := Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), "i32");
                                    begin
                                       Emit_Range_Check (Ctx, I64, "i64", Inst_T);
                                       Emit_Base_Check (B32);
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_i64_str",
                                         To_String (DP) & ", " & To_String (DL) & ", " & I64 & ", " & B32, "", Dummy);
                                    end;
                                 elsif GP_N = "FLOAT_IO" or else GP_N = "FIXED_IO" then
                                    declare
                                       FV  : constant Expr_Val := Emit_Expr (Ctx, Args (2), Inst_T);
                                       AfV : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                                       ExV : constant Expr_Val := Emit_Expr (Ctx, Args (4));
                                       F64 : Unbounded_String := FV.Reg;
                                       Af32 : constant String := Emit_Int_Convert (Ctx, To_String (AfV.Reg), To_String (AfV.Pir_Type), "i32");
                                       Ex32 : constant String := Emit_Int_Convert (Ctx, To_String (ExV.Reg), To_String (ExV.Pir_Type), "i32");
                                    begin
                                       Emit_Range_Check (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), Inst_T);
                                       Emit_Field_Check (Af32);
                                       Emit_Field_Check (Ex32);
                                       if GP_N = "FIXED_IO" then
                                          declare
                                             FT   : constant TREE := (if not Is_Void_Tree (Inst_T) then Inst_T else FV.Ada_Type);
                                             SmOk : Boolean;
                                             SN, SD : Integer_64;
                                          begin
                                             Fixed_Small_Rational (FT, SmOk, SN, SD);
                                             if SmOk then
                                                declare
                                                   T64 : constant String := Emit_Int_Convert (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), "i64");
                                                begin
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_fix64_str",
                                                     To_String (DP) & ", " & To_String (DL) & ", " & T64 & ", " &
                                                     Img (Long_Long_Integer (SN)) & ", " & Img (Long_Long_Integer (SD)) & ", " &
                                                     Af32 & ", " & Ex32, "", Dummy);
                                                end;
                                             else
                                                F64 := To_Unbounded_String (Emit_Fixed_Ticks_To_F64 (Ctx, To_String (FV.Reg), FT, "fx"));
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_f64_str",
                                                  To_String (DP) & ", " & To_String (DL) & ", " & To_String (F64) & ", " & Af32 & ", " & Ex32, "", Dummy);
                                             end if;
                                          end;
                                       else
                                          if To_String (FV.Pir_Type) = "f32" then
                                             F64 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (FV.Reg), "f32", "f64"));
                                          end if;
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_f64_str",
                                            To_String (DP) & ", " & To_String (DL) & ", " & To_String (F64) & ", " & Af32 & ", " & Ex32, "", Dummy);
                                       end if;
                                    end;
                                 else
                                    -- ENUMERATION_IO.PUT(TO, ITEM, SET)
                                    declare
                                       EV   : constant Expr_Val := Emit_Expr (Ctx, Args (2));
                                       SetV : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                                       BT   : constant TREE := Subst_Base_Type (Ctx, EV.Ada_Type);
                                       PS   : Unbounded_String;
                                       Cnt  : Natural;
                                       Idx64 : constant String := Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), "i64", Is_Unsigned => True);
                                       PA    : constant String := Next_Reg (Ctx.E, "epa");
                                       PE    : constant String := Next_Reg (Ctx.E, "epe");
                                       SP    : constant String := Next_Reg (Ctx.E, "esp");
                                       LC    : constant String := Next_Reg (Ctx.E, "elc");
                                       LC32  : constant String := Next_Reg (Ctx.E, "elc32");
                                    begin
                                       Emit_Range_Check (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), Inst_T);
                                       Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                                       pragma Unreferenced (Cnt);
                                       Emit_Inst (Ctx.E, PA & " = addr " & To_String (PS));
                                       Emit_Inst (Ctx.E, PE & " = elem_ptr ptr, " & PA & ", " & Idx64);
                                       Emit_Inst (Ctx.E, SP & " = load.ptr " & PE & ", align 8");
                                       Emit_Inst (Ctx.E, LC & " = cmp_eq." & To_String (SetV.Pir_Type) & " " & To_String (SetV.Reg) & ", 0");
                                       Emit_Inst (Ctx.E, LC32 & " = zext.i32 " & LC);
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_enum_str",
                                         To_String (DP) & ", " & To_String (DL) & ", " & SP & ", " & LC32, "", Dummy);
                                    end;
                                 end if;
                              end;
                              return Res;
                           else
                              -- PUT([FILE,] ITEM, ...)
                              declare
                                 Has_F : constant Boolean := Is_File_Arg (Args (1));
                                 Off   : constant Natural := (if Has_F then 1 else 0);
                                 FP    : constant String := Emit_File_Ptr_Or_Null (Has_F);
                                 Dummy : Unbounded_String;
                              begin
                                 if GP_N = "INTEGER_IO" then
                                    declare
                                       IV  : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
                                       WV  : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                                       BV  : constant Expr_Val := Emit_Expr (Ctx, Args (3 + Off));
                                       I64 : constant String := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i64",
                                         Is_Unsigned => Is_Unsigned_Scalar (IV.Ada_Type, To_String (IV.Pir_Type)));
                                       W32 : constant String := Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32");
                                       B32 : constant String := Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), "i32");
                                    begin
                                       Emit_Range_Check (Ctx, I64, "i64", Inst_T);
                                       Emit_Field_Check (W32);
                                       Emit_Base_Check (B32);
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_i64",
                                         FP & ", " & I64 & ", " & W32 & ", " & B32, "", Dummy);
                                    end;
                                 elsif GP_N = "FLOAT_IO" or else GP_N = "FIXED_IO" then
                                    declare
                                       FV  : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off), Inst_T);
                                       FrV : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                                       AfV : constant Expr_Val := Emit_Expr (Ctx, Args (3 + Off));
                                       ExV : constant Expr_Val := Emit_Expr (Ctx, Args (4 + Off));
                                       F64 : Unbounded_String := FV.Reg;
                                       Fr32 : constant String := Emit_Int_Convert (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), "i32");
                                       Af32 : constant String := Emit_Int_Convert (Ctx, To_String (AfV.Reg), To_String (AfV.Pir_Type), "i32");
                                       Ex32 : constant String := Emit_Int_Convert (Ctx, To_String (ExV.Reg), To_String (ExV.Pir_Type), "i32");
                                    begin
                                       Emit_Range_Check (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), Inst_T);
                                       Emit_Field_Check (Fr32);
                                       Emit_Field_Check (Af32);
                                       Emit_Field_Check (Ex32);
                                       if GP_N = "FIXED_IO" then
                                          declare
                                             FT   : constant TREE := (if not Is_Void_Tree (Inst_T) then Inst_T else FV.Ada_Type);
                                             SmOk : Boolean;
                                             SN, SD : Integer_64;
                                          begin
                                             Fixed_Small_Rational (FT, SmOk, SN, SD);
                                             if SmOk then
                                                declare
                                                   T64 : constant String := Emit_Int_Convert (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), "i64");
                                                begin
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_fix64",
                                                     FP & ", " & T64 & ", " &
                                                     Img (Long_Long_Integer (SN)) & ", " & Img (Long_Long_Integer (SD)) & ", " &
                                                     Fr32 & ", " & Af32 & ", " & Ex32, "", Dummy);
                                                end;
                                             else
                                                F64 := To_Unbounded_String (Emit_Fixed_Ticks_To_F64 (Ctx, To_String (FV.Reg), FT, "fx"));
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_f64",
                                                  FP & ", " & To_String (F64) & ", " & Fr32 & ", " & Af32 & ", " & Ex32, "", Dummy);
                                             end if;
                                          end;
                                       else
                                          if To_String (FV.Pir_Type) = "f32" then
                                             F64 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (FV.Reg), "f32", "f64"));
                                          end if;
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_f64",
                                            FP & ", " & To_String (F64) & ", " & Fr32 & ", " & Af32 & ", " & Ex32, "", Dummy);
                                       end if;
                                    end;
                                 else
                                    -- ENUMERATION_IO.PUT([FILE,] ITEM, WIDTH, SET)
                                    declare
                                       EV   : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
                                       WV   : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                                       SetV : constant Expr_Val := Emit_Expr (Ctx, Args (3 + Off));
                                       BT   : constant TREE := Subst_Base_Type (Ctx, EV.Ada_Type);
                                       PS   : Unbounded_String;
                                       Cnt  : Natural;
                                       Idx64 : constant String := Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), "i64", Is_Unsigned => True);
                                       W32   : constant String := Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32");
                                       PA    : constant String := Next_Reg (Ctx.E, "epa");
                                       PE    : constant String := Next_Reg (Ctx.E, "epe");
                                       SP    : constant String := Next_Reg (Ctx.E, "esp");
                                       LC    : constant String := Next_Reg (Ctx.E, "elc");
                                       LC32  : constant String := Next_Reg (Ctx.E, "elc32");
                                    begin
                                       Emit_Range_Check (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), Inst_T);
                                       Emit_Field_Check (W32);
                                       Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                                       pragma Unreferenced (Cnt);
                                       Emit_Inst (Ctx.E, PA & " = addr " & To_String (PS));
                                       Emit_Inst (Ctx.E, PE & " = elem_ptr ptr, " & PA & ", " & Idx64);
                                       Emit_Inst (Ctx.E, SP & " = load.ptr " & PE & ", align 8");
                                       Emit_Inst (Ctx.E, LC & " = cmp_eq." & To_String (SetV.Pir_Type) & " " & To_String (SetV.Reg) & ", 0");
                                       Emit_Inst (Ctx.E, LC32 & " = zext.i32 " & LC);
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_enum",
                                         FP & ", " & SP & ", " & W32 & ", " & LC32, "", Dummy);
                                    end;
                                 end if;
                              end;
                              return Res;
                           end if;
                        elsif Name = "GET" then
                           Handled := True;
                           if Is_Str_Arg (Args (1)) then
                              -- GET(FROM : in STRING; ITEM : out ...; LAST : out POSITIVE) (P3-6.13)
                              declare
                                 Src   : constant Expr_Val := Emit_Expr (Ctx, Args (1));
                                 SP, SF, SL : Unbounded_String;
                                 ItTgt : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (2));
                                 LaTgt : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (3));
                                 Inst_TI : constant Type_Info := Get_Type_Info (Ctx, Inst_T);
                                 LaTmp : constant String := Next_Reg (Ctx.E, "lat");
                                 LaVal : constant String := Next_Reg (Ctx.E, "lav");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, LaTmp & " = alloca i32, align 4");
                                 Emit_Str_Ptr_Len (Src, SP, SF, SL);
                                 if GP_N = "INTEGER_IO" then
                                    declare
                                       RV : Unbounded_String;
                                    begin
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_i64_str",
                                         To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL) & ", " & LaTmp, "i64", RV);
                                       Emit_Inst_Range_Data_Check_RTL (To_String (RV), "i64", Inst_T);
                                       Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
                                       Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                                       Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (RV), "i64", Inst_T);
                                    end;
                                 elsif GP_N = "FLOAT_IO" or else GP_N = "FIXED_IO" then
                                    declare
                                       RV   : Unbounded_String;
                                       SmOk : Boolean := False;
                                       SN, SD : Integer_64 := 1;
                                    begin
                                       if GP_N = "FIXED_IO" then
                                          Fixed_Small_Rational (Inst_T, SmOk, SN, SD);
                                       end if;
                                       if GP_N = "FIXED_IO" and then SmOk then
                                          declare
                                             MinB, MaxB : Long_Long_Integer;
                                             Cv         : Unbounded_String;
                                          begin
                                             Get_Pir_Int_Bounds (To_String (Inst_TI.Pir_Type), False, MinB, MaxB);
                                             Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_fix64_str",
                                               To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL) & ", " & LaTmp & ", " &
                                               Img (Long_Long_Integer (SN)) & ", " & Img (Long_Long_Integer (SD)) & ", " &
                                               Img (MinB) & ", " & Img (MaxB), "i64", RV);
                                             Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i64", To_String (Inst_TI.Pir_Type)));
                                             Emit_Inst_Range_Data_Check_RTL (To_String (Cv), To_String (Inst_TI.Pir_Type), Inst_T);
                                             Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
                                             Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                                             Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (Cv), To_String (Inst_TI.Pir_Type), Inst_T);
                                          end;
                                       else
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_f64_str",
                                            To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL) & ", " & LaTmp, "f64", RV);
                                          if GP_N = "FIXED_IO" then
                                             Emit_Inst_Range_Data_Check_RTL (To_String (RV), "f64", Inst_T);
                                             declare
                                                Cv : constant String :=
                                                  Emit_F64_To_Fixed_Ticks (Ctx, To_String (RV), "f64", Inst_T,
                                                    To_String (Inst_TI.Pir_Type), Tag => "@__ada_exc_data_error");
                                             begin
                                                Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
                                                Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                                                Emit_Store_Scalar_Target (Ctx, ItTgt, Cv, To_String (Inst_TI.Pir_Type), Inst_T);
                                             end;
                                          else
                                             if To_String (Inst_TI.Pir_Type) = "f32" then
                                                declare
                                                   F32_V : constant String := Emit_Scalar_Coerce (Ctx, To_String (RV), "f64", "f32");
                                                begin
                                                   Emit_Inst_Range_Data_Check_RTL (F32_V, "f32", Inst_T);
                                                   Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
                                                   Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                                                   Emit_Store_Scalar_Target (Ctx, ItTgt, F32_V, "f32", Inst_T);
                                                end;
                                             else
                                                Emit_Inst_Range_Data_Check_RTL (To_String (RV), "f64", Inst_T);
                                                Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
                                                Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                                                Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (RV), "f64", Inst_T);
                                             end if;
                                          end if;
                                       end if;
                                    end;
                                 else
                                    declare
                                       BT  : constant TREE := Subst_Base_Type (Ctx, Inst_T);
                                       PS  : Unbounded_String;
                                       Cnt : Natural;
                                       TA  : constant String := Next_Reg (Ctx.E, "eta");
                                       RV  : Unbounded_String;
                                       IsCh : constant String := (if Is_Character_Type (BT) then "1" else "0");
                                    begin
                                       Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                                       Emit_Inst (Ctx.E, TA & " = addr " & To_String (PS));
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_enum_str",
                                         To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL) & ", " & TA & ", " & Img (Cnt) & ", " & LaTmp & ", " & IsCh, "i32", RV);
                                       Emit_Inst_Range_Data_Check_RTL (To_String (RV), "i32", Inst_T);
                                       Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
                                       Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                                       Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (RV), "i32", Inst_T);
                                    end;
                                 end if;
                              end;
                              return Res;
                           else
                              -- GET([FILE,] ITEM [, WIDTH]) (P3-6.13)
                              declare
                                 Has_F : constant Boolean := Is_File_Arg (Args (1));
                                 Off   : constant Natural := (if Has_F then 1 else 0);
                                 FP    : constant String := Emit_File_Ptr_Or_Null (Has_F);
                                 ItTgt : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (1 + Off));
                                 Inst_TI : constant Type_Info := Get_Type_Info (Ctx, Inst_T);
                              begin
                                 if GP_N = "INTEGER_IO" then
                                    declare
                                       WV  : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                                       W32 : constant String := Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32");
                                       RV  : Unbounded_String;
                                    begin
                                       Emit_Field_Check (W32);
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_i64", FP & ", " & W32, "i64", RV);
                                       Emit_Inst_Range_Data_Check_RTL (To_String (RV), "i64", Inst_T);
                                       Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (RV), "i64", Inst_T);
                                    end;
                                 elsif GP_N = "FLOAT_IO" or else GP_N = "FIXED_IO" then
                                    declare
                                       WV   : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                                       W32  : constant String := Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32");
                                       RV   : Unbounded_String;
                                       SmOk : Boolean := False;
                                       SN, SD : Integer_64 := 1;
                                    begin
                                       Emit_Field_Check (W32);
                                       if GP_N = "FIXED_IO" then
                                          Fixed_Small_Rational (Inst_T, SmOk, SN, SD);
                                       end if;
                                       if GP_N = "FIXED_IO" and then SmOk then
                                          declare
                                             MinB, MaxB : Long_Long_Integer;
                                             Cv         : Unbounded_String;
                                          begin
                                             Get_Pir_Int_Bounds (To_String (Inst_TI.Pir_Type), False, MinB, MaxB);
                                             Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_fix64",
                                               FP & ", " & W32 & ", " &
                                               Img (Long_Long_Integer (SN)) & ", " & Img (Long_Long_Integer (SD)) & ", " &
                                               Img (MinB) & ", " & Img (MaxB), "i64", RV);
                                             Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i64", To_String (Inst_TI.Pir_Type)));
                                             Emit_Inst_Range_Data_Check_RTL (To_String (Cv), To_String (Inst_TI.Pir_Type), Inst_T);
                                             Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (Cv), To_String (Inst_TI.Pir_Type), Inst_T);
                                          end;
                                       else
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_f64", FP & ", " & W32, "f64", RV);
                                          if GP_N = "FIXED_IO" then
                                             Emit_Inst_Range_Data_Check_RTL (To_String (RV), "f64", Inst_T);
                                             declare
                                                Cv : constant String :=
                                                  Emit_F64_To_Fixed_Ticks (Ctx, To_String (RV), "f64", Inst_T,
                                                    To_String (Inst_TI.Pir_Type), Tag => "@__ada_exc_data_error");
                                             begin
                                                Emit_Store_Scalar_Target (Ctx, ItTgt, Cv, To_String (Inst_TI.Pir_Type), Inst_T);
                                             end;
                                          else
                                             if To_String (Inst_TI.Pir_Type) = "f32" then
                                                declare
                                                   F32_V : constant String := Emit_Scalar_Coerce (Ctx, To_String (RV), "f64", "f32");
                                                begin
                                                   Emit_Inst_Range_Data_Check_RTL (F32_V, "f32", Inst_T);
                                                   Emit_Store_Scalar_Target (Ctx, ItTgt, F32_V, "f32", Inst_T);
                                                end;
                                             else
                                                Emit_Inst_Range_Data_Check_RTL (To_String (RV), "f64", Inst_T);
                                                Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (RV), "f64", Inst_T);
                                             end if;
                                          end if;
                                       end if;
                                    end;
                                 else
                                    declare
                                       BT  : constant TREE := Subst_Base_Type (Ctx, Inst_T);
                                       PS  : Unbounded_String;
                                       Cnt : Natural;
                                       TA   : constant String := Next_Reg (Ctx.E, "eta");
                                       RV   : Unbounded_String;
                                       IsCh : constant String := (if Is_Character_Type (BT) then "1" else "0");
                                    begin
                                       Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                                       Emit_Inst (Ctx.E, TA & " = addr " & To_String (PS));
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_enum", FP & ", " & TA & ", " & Img (Cnt) & ", " & IsCh, "i32", RV);
                                       Emit_Inst_Range_Data_Check_RTL (To_String (RV), "i32", Inst_T);
                                       Emit_Store_Scalar_Target (Ctx, ItTgt, To_String (RV), "i32", Inst_T);
                                    end;
                                 end if;
                              end;
                              return Res;
                           end if;
                        end if;
                        end;

                     elsif (GP_N = "SEQUENTIAL_IO" or else GP_N = "DIRECT_IO")
                       and then not Is_Void_Tree (Gen_P) and then Is_Predefined_Top_Decl (Gen_P)
                     then
                        -- Extract ELEMENT_TYPE byte size from instantiation SM_DECL_S
                        declare
                           Is_Dir  : constant Boolean := GP_N = "DIRECT_IO";
                           Kind_I  : constant String := (if Is_Dir then "3" else "2");
                           Elem_Sz : Natural := 8;
                           Bio_Elem_T : TREE := CONST_VOID;
                           Is_Uncon_Arr : Boolean := False;
                           Arr_NDims    : Natural := 1;
                           Is_Dyn_Con_Arr : Boolean := False;
                           Arr_Comp_Sz  : Natural := 1;
                           Dir_Fixed_Flat_Sz : Integer_64 := 0;
                           Dir_Unbounded     : Boolean := False;
                           DS      : constant TREE := D (SM_DECL_S, PUD);

                           procedure Emit_Bio_Type_Extra_Dyn_Size
                             (T_In    : TREE;
                              Acc_Ptr : String;
                              Mult_R  : String;
                              Depth   : Natural := 0)
                           is
                              RT_X : constant TREE := Subst_Resolve_Type (Ctx, T_In);
                              TI_X : constant Type_Info := Get_Type_Info (Ctx, RT_X);
                           begin
                              if Is_Void_Tree (RT_X) or else Depth > 8 or else not Type_Has_Dyn_Arr (Ctx, RT_X) then
                                 return;
                              end if;
                              if TI_X.Kind = TK_Constrained_Array and then TI_X.Is_Dynamic then
                                 declare
                                    ETI_X : constant Type_Info := Get_Type_Info (Ctx, TI_X.Elem_Type);
                                    ESz_X : constant Natural := Elem_Storage_Size (ETI_X);
                                    ND_X  : constant Natural := Natural'Max (1, Natural'Min (TI_X.NDims, Max_Array_Dims));
                                    Fs, Ls : Str_Array_4;
                                    Tot_X, Byt_X : Unbounded_String;
                                    Mul_B  : constant String := Next_Reg (Ctx.E, "btmb");
                                    Cur_A  : constant String := Next_Reg (Ctx.E, "btca");
                                    New_A  : constant String := Next_Reg (Ctx.E, "btna");
                                 begin
                                    for D_I in 1 .. ND_X loop
                                       Emit_Index_Bounds (Ctx, TI_X.Dims (D_I).Idx_Type, Fs (D_I), Ls (D_I));
                                    end loop;
                                    Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND_X, ESz_X, Tot_X, Byt_X, Is_Bit_Packed => TI_X.Is_Bit_Packed);
                                    Emit_Inst (Ctx.E, Mul_B & " = mul.i64 " & To_String (Byt_X) & ", " & Mult_R);
                                    Emit_Inst (Ctx.E, Cur_A & " = load.i64 " & Acc_Ptr & ", align 8");
                                    Emit_Inst (Ctx.E, New_A & " = add.i64 " & Cur_A & ", " & Mul_B);
                                    Emit_Inst (Ctx.E, "store.i64 " & New_A & ", " & Acc_Ptr & ", align 8");
                                    if Type_Has_Dyn_Arr (Ctx, TI_X.Elem_Type) then
                                       declare
                                          Sub_M : constant String := Next_Reg (Ctx.E, "btsm");
                                       begin
                                          Emit_Inst (Ctx.E, Sub_M & " = mul.i64 " & To_String (Tot_X) & ", " & Mult_R);
                                          Emit_Bio_Type_Extra_Dyn_Size (TI_X.Elem_Type, Acc_Ptr, Sub_M, Depth + 1);
                                       end;
                                    end if;
                                 end;
                              elsif TI_X.Kind = TK_Constrained_Array then
                                 declare
                                    ND_X  : constant Natural := Natural'Max (1, Natural'Min (TI_X.NDims, Max_Array_Dims));
                                    Tot_S : Integer_64 := 1;
                                 begin
                                    for D_I in 1 .. ND_X loop
                                       if TI_X.Dims (D_I).Is_Static then
                                          if TI_X.Dims (D_I).Last < TI_X.Dims (D_I).First then
                                             Tot_S := 0;
                                          else
                                             Tot_S := Tot_S * (TI_X.Dims (D_I).Last - TI_X.Dims (D_I).First + 1);
                                          end if;
                                       end if;
                                    end loop;
                                    if Tot_S > 0 then
                                       declare
                                          Sub_M : constant String := Next_Reg (Ctx.E, "btcm");
                                       begin
                                          Emit_Inst (Ctx.E, Sub_M & " = mul.i64 " & Mult_R & ", " & Img (Long_Long_Integer (Tot_S)));
                                          Emit_Bio_Type_Extra_Dyn_Size (TI_X.Elem_Type, Acc_Ptr, Sub_M, Depth + 1);
                                       end;
                                    end if;
                                 end;
                              elsif TI_X.Kind = TK_Record then
                                 declare
                                    BT_X : constant TREE := Subst_Base_Type (Ctx, RT_X);
                                    CL_X : constant TREE :=
                                      (if not Is_Void_Tree (BT_X) and then KIND (BT_X) = DN_RECORD
                                       then D (SM_COMP_LIST, BT_X) else CONST_VOID);
                                 begin
                                    if not Is_Void_Tree (CL_X) and then not Is_Void_Tree (D (AS_DECL_S, CL_X)) then
                                       declare
                                          DL_X : SEQ_TYPE := LIST (D (AS_DECL_S, CL_X));
                                          It_X : TREE;
                                       begin
                                          while not IS_EMPTY (DL_X) loop
                                             POP (DL_X, It_X);
                                             if KIND (It_X) = DN_VARIABLE_DECL then
                                                declare
                                                   NS_X : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, It_X));
                                                   CI_X : TREE;
                                                begin
                                                   while not IS_EMPTY (NS_X) loop
                                                      POP (NS_X, CI_X);
                                                      Emit_Bio_Type_Extra_Dyn_Size (D (SM_OBJ_TYPE, CI_X), Acc_Ptr, Mult_R, Depth + 1);
                                                   end loop;
                                                end;
                                             end if;
                                          end loop;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end Emit_Bio_Type_Extra_Dyn_Size;

                           function Emit_Bio_Elem_Type_Size return String is
                           begin
                              if Dir_Fixed_Flat_Sz > 0 then
                                 return Img (Long_Long_Integer (Dir_Fixed_Flat_Sz));
                              end if;
                              if not Is_Dyn_Con_Arr then
                                 if Is_Dir and then not Is_Uncon_Arr and then Type_Has_Dyn_Arr (Ctx, Bio_Elem_T) then
                                    declare
                                       AccP : constant String := Next_Reg (Ctx.E, "btfa");
                                       One1 : constant String := Next_Reg (Ctx.E, "btf1");
                                       ResS : constant String := Next_Reg (Ctx.E, "btfr");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, AccP & " = alloca i64, align 8");
                                       Emit_Inst (Ctx.E, "store.i64 " & Img (Elem_Sz) & ", " & AccP & ", align 8");
                                       Emit_Inst (Ctx.E, One1 & " = const.i64 1");
                                       Emit_Bio_Type_Extra_Dyn_Size (Bio_Elem_T, AccP, One1);
                                       Emit_Inst (Ctx.E, ResS & " = load.i64 " & AccP & ", align 8");
                                       return ResS;
                                    end;
                                 end if;
                                 return Img (Elem_Sz);
                              end if;
                              declare
                                 ETI_B  : constant Type_Info := Get_Type_Info (Ctx, Bio_Elem_T);
                                 Fs, Ls : Str_Array_4;
                                 Tot, Byt : Unbounded_String;
                              begin
                                 for D_Idx in 1 .. Arr_NDims loop
                                    Emit_Index_Bounds (Ctx, ETI_B.Dims (D_Idx).Idx_Type, Fs (D_Idx), Ls (D_Idx));
                                 end loop;
                                 Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, Arr_NDims, Arr_Comp_Sz, Tot, Byt, Is_Bit_Packed => ETI_B.Is_Bit_Packed);
                                 return To_String (Byt);
                              end;
                           end Emit_Bio_Elem_Type_Size;

                           function Emit_Bio_Item_Size (V : Expr_Val) return String is
                           begin
                              if not Is_Uncon_Arr and then not Is_Dyn_Con_Arr then
                                 return Img (Elem_Sz);
                              end if;
                              declare
                                 Fs, Ls   : Str_Array_4;
                                 Tot, Byt : Unbounded_String;
                              begin
                                 for D_Idx in 1 .. Arr_NDims loop
                                    Get_Array_Dim_Bounds (Ctx, V, D_Idx, Fs (D_Idx), Ls (D_Idx));
                                 end loop;
                                 Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, Arr_NDims, Arr_Comp_Sz, Tot, Byt, Is_Bit_Packed => Get_Type_Info (Ctx, Bio_Elem_T).Is_Bit_Packed);
                                 return To_String (Byt);
                              end;
                           end Emit_Bio_Item_Size;
                        begin
                           if not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS)) then
                              declare
                                 D1 : constant TREE := HEAD (LIST (DS));
                              begin
                                 if KIND (D1) = DN_SUBTYPE_DECL then
                                    declare
                                       ET : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (AS_SOURCE_NAME, D1)));
                                       RT : constant TREE := Subst_Resolve_Type (Ctx, ET);
                                       ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
                                    begin
                                       Elem_Sz := Natural'Max (1, ETI.Byte_Size);
                                       if ETI.Kind = TK_Constrained_Array and then not ETI.Is_Dynamic then
                                          for D_Z in 1 .. Natural'Min (ETI.NDims, Max_Array_Dims) loop
                                             if ETI.Dims (D_Z).Is_Static and then ETI.Dims (D_Z).Last < ETI.Dims (D_Z).First then
                                                Elem_Sz := 0;
                                                exit;
                                             end if;
                                          end loop;
                                       end if;
                                       Bio_Elem_T := ET;
                                       if not Is_Void_Tree (RT) and then KIND (RT) = DN_ARRAY then
                                          Is_Uncon_Arr := True;
                                          Arr_NDims := Natural'Max (1, Natural'Min (ETI.NDims, Max_Array_Dims));
                                          declare
                                             CT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_COMP_TYPE, RT));
                                             CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                                          begin
                                             Arr_Comp_Sz := Elem_Storage_Size (CTI);
                                          end;
                                       elsif ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
                                          Is_Dyn_Con_Arr := True;
                                          Arr_NDims := Natural'Max (1, Natural'Min (ETI.NDims, Max_Array_Dims));
                                          declare
                                             CTI : constant Type_Info := Get_Type_Info (Ctx, ETI.Elem_Type);
                                          begin
                                             Arr_Comp_Sz := Elem_Storage_Size (CTI);
                                          end;
                                       end if;
                                       if Is_Dir and then not Is_Uncon_Arr and then not Is_Dyn_Con_Arr
                                         and then ETI.Kind /= TK_Scalar
                                         and then Type_Has_Dyn_Arr (Ctx, ET)
                                       then
                                          declare
                                             Max_Ext : Integer_64;
                                             St_Max  : Boolean;
                                             Unb_Max : Boolean;
                                          begin
                                             Compute_Bio_Flat_Max_Extra (Ctx, ET, Max_Ext, St_Max, Unb_Max);
                                             if Unb_Max then
                                                Dir_Unbounded := True;
                                             elsif St_Max then
                                                if Max_Ext > 16 * 1024 * 1024 - Integer_64 (Elem_Sz) then
                                                   Dir_Unbounded := True;
                                                else
                                                   Dir_Fixed_Flat_Sz := Integer_64 (Elem_Sz) + Max_Ext;
                                                end if;
                                             elsif not Is_Void_Tree (RT) and then KIND (RT) = DN_RECORD
                                               and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, RT))
                                               and then not IS_EMPTY (LIST (D (SM_DISCRIMINANT_S, RT)))
                                             then
                                                Dir_Unbounded := True;
                                             end if;
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;

                           Handled := True;
                           if Name = "CREATE" or else Name = "OPEN" then
                              if Is_Dir and then (Is_Uncon_Arr or else Dir_Unbounded) then
                                 -- LRM 14.2.4 / AI-00037: Direct_IO with unconstrained array or unbounded dynamic record is unsupported
                                 Add_Global_Decl (Ctx.E, "@__ada_exc_use_error", "extern @__ada_exc_use_error = global i8, align 1");
                                 declare
                                    UTag  : constant String := Next_Reg (Ctx.E, "diou");
                                    Dummy : Unbounded_String;
                                 begin
                                    Emit_Inst (Ctx.E, UTag & " = addr @__ada_exc_use_error");
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_raise", UTag, "", Dummy);
                                 end;
                              else
                              declare
                                 FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 MV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
                                 M32 : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32");
                                 NV  : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                                 FoV : constant Expr_Val := Emit_Expr (Ctx, Args (4));
                                 NP, NF, NL, FoP, FoF, FoL : Unbounded_String;
                                 ESz_Arg : constant String := Emit_Bio_Elem_Type_Size;
                                 Dummy : Unbounded_String;
                              begin
                                 Emit_Str_Ptr_Len (NV, NP, NF, NL);
                                 Emit_Str_Ptr_Len (FoV, FoP, FoF, FoL);
                                 pragma Unreferenced (NF, FoF);
                                 if Name = "CREATE" then
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_bio_create",
                                      To_String (FLV.Reg) & ", " & Kind_I & ", " & M32 & ", " &
                                      To_String (NP) & ", " & To_String (NL) & ", " & To_String (FoP) & ", " & To_String (FoL) & ", " & ESz_Arg, "", Dummy);
                                 else
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_bio_open",
                                      To_String (FLV.Reg) & ", " & Kind_I & ", " & M32 & ", " &
                                      To_String (NP) & ", " & To_String (NL) & ", " & To_String (FoP) & ", " & To_String (FoL) & ", " & ESz_Arg, "", Dummy);
                                 end if;
                              end;
                              end if;
                           elsif Try_Emit_Common_File_Op then
                              null;
                           elsif Name = "END_OF_FILE" then
                              declare
                                 FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 Fn  : constant String := (if Is_Dir then "@__ada_dir_eof" else "@__ada_seq_eof");
                                 RV  : Unbounded_String;
                              begin
                                 Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "i8", RV);
                                 Res.Kind := EK_Scalar; Res.Reg := RV;
                                 Res.Pir_Type := To_Unbounded_String ("i8");
                                 Res.Ada_Type := Res_Type; Res.Align := 1;
                              end;
                           elsif Name = "READ" then
                              declare
                                 FLV  : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 BTI  : constant Type_Info := Get_Type_Info (Ctx, Bio_Elem_T);
                                 Is_Scalar_Bio : constant Boolean := (not Is_Uncon_Arr) and then BTI.Kind = TK_Scalar;
                                 ItTgt : Scalar_Target;
                                 ItLV  : Expr_Val;
                                 Read_Ptr : Unbounded_String;
                                 Sz64 : Unbounded_String;
                                 Need_Comp_Tmp : Boolean := False;
                                 Has_Rep_Conv  : Boolean := False;
                                 Conv_Target_T : TREE := CONST_VOID;
                                 Dummy : Unbounded_String;
                              begin
                                 if Is_Scalar_Bio then
                                    ItTgt := Resolve_Scalar_Target (Ctx, Args (2));
                                    declare
                                       Tmp : constant String := Next_Reg (Ctx.E, "bior");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (BTI.Pir_Type) & ", align " & Img (Natural'Max (1, BTI.Align)));
                                       Read_Ptr := To_Unbounded_String (Tmp);
                                    end;
                                    Sz64 := To_Unbounded_String (Img (Elem_Sz));
                                 else
                                    declare
                                       Arg_N : TREE := Args (2);
                                    begin
                                       while not Is_Void_Tree (Arg_N) and then KIND (Arg_N) = DN_PARENTHESIZED loop
                                          Arg_N := D (AS_EXP, Arg_N);
                                       end loop;
                                       if BTI.Kind = TK_Record and then not Is_Uncon_Arr and then Elem_Sz > 0
                                         and then not Is_Void_Tree (Arg_N) and then KIND (Arg_N) = DN_CONVERSION
                                       then
                                          declare
                                             Inner_E : constant TREE := D (AS_EXP, Arg_N);
                                             Inner_T : constant TREE :=
                                               (if not Is_Void_Tree (Inner_E) and then KIND (Inner_E) in CLASS_EXP
                                                then Subst_Tree (Ctx, D (SM_EXP_TYPE, Inner_E)) else CONST_VOID);
                                          begin
                                             if Needs_Record_Rep_Conv (Ctx, Bio_Elem_T, Inner_T) then
                                                Has_Rep_Conv  := True;
                                                Conv_Target_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, Arg_N));
                                                ItLV          := Emit_LValue (Ctx, Inner_E);
                                             end if;
                                          end;
                                       end if;
                                       if not Has_Rep_Conv then
                                          ItLV := Emit_LValue (Ctx, Args (2));
                                       end if;
                                    end;
                                    if Has_Rep_Conv then
                                       Sz64 := To_Unbounded_String (Img (Elem_Sz));
                                    else
                                       Sz64 := To_Unbounded_String (Emit_Bio_Item_Size (ItLV));
                                    end if;
                                    -- P3-6.12: Read composite record into temp buffer first so failed discriminant check never corrupts Item!
                                    if BTI.Kind = TK_Record and then not Is_Uncon_Arr and then Elem_Sz > 0 then
                                       declare
                                          Tmp : constant String := Next_Reg (Ctx.E, "biorc");
                                       begin
                                          Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca [" & Img (Elem_Sz) & " x i8], align " & Img (Natural'Max (1, BTI.Align)));
                                          Read_Ptr := To_Unbounded_String (Tmp);
                                          Need_Comp_Tmp := True;
                                       end;
                                    else
                                       Read_Ptr := ItLV.Reg;
                                    end if;
                                    -- P3-6.12: Check target constrained array length matches Bio_Elem_T
                                    if BTI.Kind = TK_Constrained_Array and then not Is_Uncon_Arr and then Ctx.Enable_Checks then
                                       declare
                                          Tgt_A : Expr_Val;
                                          ND_B  : constant Natural := Natural'Max (1, Natural'Min (BTI.NDims, Max_Array_Dims));
                                       begin
                                          Tgt_A.Kind := EK_Slice; Tgt_A.Ada_Type := Bio_Elem_T; Tgt_A.NDims := ND_B;
                                          for D_I in 1 .. ND_B loop
                                             Emit_Index_Bounds (Ctx, BTI.Dims (D_I).Idx_Type, Tgt_A.First_Regs (D_I), Tgt_A.Last_Regs (D_I));
                                          end loop;
                                          Emit_Array_Length_Check (Ctx, Tgt_A, ItLV, ND_B);
                                       end;
                                    end if;
                                 end if;
                                 if Is_Dir then
                                    declare
                                       Fr64   : Unbounded_String := To_Unbounded_String ("0");
                                       HasPos : constant String := (if NArg = 3 then "1" else "0");
                                    begin
                                       if NArg = 3 then
                                          declare
                                             FrV : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                                          begin
                                             Fr64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), "i64"));
                                          end;
                                       end if;
                                       if not Is_Uncon_Arr and then not Is_Dyn_Con_Arr and then not Is_Scalar_Bio
                                         and then Type_Has_Dyn_Arr (Ctx, Bio_Elem_T)
                                       then
                                          if Dir_Fixed_Flat_Sz > 0 then
                                             declare
                                                FlatSz_S : constant String := Img (Long_Long_Integer (Dir_Fixed_Flat_Sz));
                                                FlatB    : Unbounded_String;
                                                SS_Mk    : Unbounded_String;
                                                OffP     : constant String := Next_Reg (Ctx.E, "drof");
                                                Use_Heap : constant Boolean := Dir_Fixed_Flat_Sz > 4096;
                                             begin
                                                if Use_Heap then
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mk, Nounwind => True);
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", FlatSz_S & ", 8", "ptr", FlatB);
                                                else
                                                   declare
                                                      Stk : constant String := Next_Reg (Ctx.E, "drfb");
                                                   begin
                                                      Emit_Entry_Alloca (Ctx.E, Stk & " = alloca [" & FlatSz_S & " x i8], align 8");
                                                      FlatB := To_Unbounded_String (Stk);
                                                   end;
                                                end if;
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_dir_read",
                                                  To_String (FLV.Reg) & ", " & To_String (FlatB) & ", " & FlatSz_S & ", " & To_String (Fr64) & ", " & HasPos, "", Dummy);
                                                Emit_Inst (Ctx.E, "memcpy " & To_String (Read_Ptr) & ", " & To_String (FlatB) & ", " & To_String (Sz64) & ", align 1");
                                                Emit_Entry_Alloca (Ctx.E, OffP & " = alloca i64, align 8");
                                                Emit_Inst (Ctx.E, "store.i64 " & To_String (Sz64) & ", " & OffP & ", align 8");
                                                Emit_Bio_Flat_Dyn_Transfer (Ctx, To_String (Read_Ptr), Bio_Elem_T, To_String (FlatB), OffP, Is_Pack => False);
                                                if Use_Heap then
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mk), "", Dummy, Nounwind => True);
                                                end if;
                                             end;
                                          else
                                             declare
                                                AccP   : constant String := Next_Reg (Ctx.E, "drsz");
                                                FlatSz : constant String := Next_Reg (Ctx.E, "drfs");
                                                FlatB  : Unbounded_String;
                                                SS_Mk  : Unbounded_String;
                                                OffP   : constant String := Next_Reg (Ctx.E, "drof");
                                             begin
                                                Emit_Entry_Alloca (Ctx.E, AccP & " = alloca i64, align 8");
                                                Emit_Inst (Ctx.E, "store.i64 " & To_String (Sz64) & ", " & AccP & ", align 8");
                                                Emit_Bio_Flat_Dyn_Size (Ctx, To_String (ItLV.Reg), Bio_Elem_T, AccP);
                                                Emit_Inst (Ctx.E, FlatSz & " = load.i64 " & AccP & ", align 8");
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mk, Nounwind => True);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", FlatSz & ", 8", "ptr", FlatB);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_dir_read",
                                                  To_String (FLV.Reg) & ", " & To_String (FlatB) & ", " & FlatSz & ", " & To_String (Fr64) & ", " & HasPos, "", Dummy);
                                                Emit_Inst (Ctx.E, "memcpy " & To_String (Read_Ptr) & ", " & To_String (FlatB) & ", " & To_String (Sz64) & ", align 1");
                                                Emit_Entry_Alloca (Ctx.E, OffP & " = alloca i64, align 8");
                                                Emit_Inst (Ctx.E, "store.i64 " & To_String (Sz64) & ", " & OffP & ", align 8");
                                                Emit_Bio_Flat_Dyn_Transfer (Ctx, To_String (Read_Ptr), Bio_Elem_T, To_String (FlatB), OffP, Is_Pack => False);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mk), "", Dummy, Nounwind => True);
                                             end;
                                          end if;
                                       else
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_dir_read",
                                            To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & To_String (Sz64) & ", " & To_String (Fr64) & ", " & HasPos, "", Dummy);
                                       end if;
                                    end;
                                 elsif Is_Uncon_Arr and then Arr_NDims > 1 then
                                    -- P3-6.18: Frame all NDims lengths for multi-D unconstrained arrays!
                                    declare
                                       LensP : constant String := Next_Reg (Ctx.E, "blns");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, LensP & " = alloca [" & Img (Arr_NDims) & " x i64], align 8");
                                       for D_I in 1 .. Arr_NDims loop
                                          declare
                                             F_D, L_D : Unbounded_String;
                                             DL64 : Unbounded_String;
                                             EP_L : constant String := Next_Reg (Ctx.E, "blep");
                                          begin
                                             Get_Array_Dim_Bounds (Ctx, ItLV, D_I, F_D, L_D);
                                             DL64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_D), To_String (L_D)));
                                             Emit_Inst (Ctx.E, EP_L & " = elem_ptr i64, " & LensP & ", " & Img (D_I - 1));
                                             Emit_Inst (Ctx.E, "store.i64 " & To_String (DL64) & ", " & EP_L & ", align 8");
                                          end;
                                       end loop;
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read_framed_nd",
                                         To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & Img (Arr_NDims) & ", " & LensP & ", " & To_String (Sz64), "", Dummy);
                                    end;
                                 elsif Is_Uncon_Arr then
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read_framed",
                                      To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & To_String (Sz64), "", Dummy);
                                 else
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read",
                                      To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & To_String (Sz64), "", Dummy);
                                    if not Is_Scalar_Bio and then not Is_Dyn_Con_Arr and then Type_Has_Dyn_Arr (Ctx, Bio_Elem_T) then
                                       Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, To_String (FLV.Reg), To_String (Read_Ptr), Bio_Elem_T, Is_Write => False);
                                    end if;
                                 end if;
                                 if Is_Scalar_Bio then
                                    declare
                                       RV : constant String := Next_Reg (Ctx.E, "biov");
                                    begin
                                       Emit_Inst (Ctx.E, RV & " = load." & To_String (BTI.Pir_Type) & " " & To_String (Read_Ptr) & ", align " & Img (Natural'Max (1, BTI.Align)));
                                       -- P3-6.11: ELEMENT_TYPE violation raises DATA_ERROR (LRM 14.2.2(6), 14.2.4(7))
                                       Emit_Inst_Range_Data_Check_RTL (RV, To_String (BTI.Pir_Type), Bio_Elem_T);
                                       -- P3-6.13: Item's own subtype check raises CONSTRAINT_ERROR + supports DN_CONVERSION & bitfields
                                       Emit_Store_Scalar_Target (Ctx, ItTgt, RV, To_String (BTI.Pir_Type), Bio_Elem_T);
                                    end;
                                 elsif Need_Comp_Tmp then
                                    -- P3-6.12 & P5-R9: Bio_Elem_T discriminant violation raises DATA_ERROR (LRM 14.2.2(6), 14.2.4(7));
                                    -- Item's own subtype (and any view conversion target) raises CONSTRAINT_ERROR!
                                    Add_Global_Decl (Ctx.E, "@__ada_exc_data_error",
                                      "extern @__ada_exc_data_error = global i8, align 1");
                                    Emit_Discriminant_Check (Ctx, To_String (Read_Ptr), Bio_Elem_T, Is_Access => False,
                                      Tag => "@__ada_exc_data_error");
                                    if Has_Rep_Conv then
                                       Emit_Discriminant_Check (Ctx, To_String (Read_Ptr), Conv_Target_T, Is_Access => False);
                                       declare
                                          IT_TI  : constant Type_Info := Get_Type_Info (Ctx, ItLV.Ada_Type);
                                          IT_Sz  : constant Natural := Natural'Max (1, IT_TI.Byte_Size);
                                          Conv_T : constant String := Next_Reg (Ctx.E, "biorv");
                                       begin
                                          Emit_Entry_Alloca (Ctx.E, Conv_T & " = alloca [" & Img (IT_Sz) & " x i8], align " & Img (Natural'Max (1, IT_TI.Align)));
                                          Emit_Record_Rep_Copy_Into (Ctx, Conv_T, ItLV.Ada_Type, To_String (Read_Ptr), Bio_Elem_T);
                                          Emit_Discriminant_Check (Ctx, Conv_T, ItLV.Ada_Type, Is_Access => False);
                                          Emit_Inst (Ctx.E, "memcpy " & To_String (ItLV.Reg) & ", " & Conv_T & ", " & Img (IT_Sz) & ", align 1");
                                       end;
                                    else
                                       -- Check all conversion targets and inner variable subtype on non-rep record view conversions (P6-W3.7)
                                       declare
                                          Walk_R : TREE := Args (2);
                                       begin
                                          while not Is_Void_Tree (Walk_R) and then KIND (Walk_R) in DN_CONVERSION | DN_PARENTHESIZED loop
                                             if KIND (Walk_R) = DN_CONVERSION then
                                                Emit_Discriminant_Check (Ctx, To_String (Read_Ptr), Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_R)), Is_Access => False);
                                             end if;
                                             Walk_R := D (AS_EXP, Walk_R);
                                          end loop;
                                          if not Is_Void_Tree (Walk_R) and then KIND (Walk_R) in CLASS_EXP then
                                             Emit_Discriminant_Check (Ctx, To_String (Read_Ptr), Subst_Tree (Ctx, D (SM_EXP_TYPE, Walk_R)), Is_Access => False);
                                          else
                                             Emit_Discriminant_Check (Ctx, To_String (Read_Ptr), ItLV.Ada_Type, Is_Access => False);
                                          end if;
                                       end;
                                       Emit_Inst (Ctx.E, "memcpy " & To_String (ItLV.Reg) & ", " & To_String (Read_Ptr) & ", " & Img (Elem_Sz) & ", align 1");
                                    end if;
                                 end if;
                              end;
                           elsif Name = "WRITE" then
                              declare
                                 FLV  : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 BTI  : constant Type_Info := Get_Type_Info (Ctx, Bio_Elem_T);
                                 ItV  : constant Expr_Val := Emit_Expr (Ctx, Args (2), Bio_Elem_T);
                                 Sz64 : constant String := Emit_Bio_Item_Size (ItV);
                                 ItP  : Unbounded_String := ItV.Reg;
                                 Dummy : Unbounded_String;
                              begin
                                 -- P3-6.12: Enforce Bio_Elem_T subtype/length/discriminant checks & full scalar conversion on WRITE!
                                 if ItV.Kind = EK_Scalar and then BTI.Kind = TK_Scalar then
                                    declare
                                       VR  : constant String :=
                                         Emit_Typed_Scalar_Convert (Ctx, To_String (ItV.Reg), ItV.Ada_Type, To_String (ItV.Pir_Type),
                                           Bio_Elem_T, To_String (BTI.Pir_Type), Check_Range => True);
                                       Tmp : constant String := Next_Reg (Ctx.E, "biow");
                                    begin
                                       Emit_Discriminant_Check (Ctx, VR, Bio_Elem_T, Is_Access => True);
                                       Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (BTI.Pir_Type) & ", align " & Img (Natural'Max (1, BTI.Align)));
                                       Emit_Inst (Ctx.E, "store." & To_String (BTI.Pir_Type) & " " & VR & ", " & Tmp & ", align " & Img (Natural'Max (1, BTI.Align)));
                                       ItP := To_Unbounded_String (Tmp);
                                    end;
                                 elsif BTI.Kind = TK_Record then
                                    Emit_Discriminant_Check (Ctx, To_String (ItV.Reg), Bio_Elem_T, Is_Access => False);
                                 elsif BTI.Kind = TK_Constrained_Array and then not Is_Uncon_Arr and then Ctx.Enable_Checks then
                                    declare
                                       Tgt_A : Expr_Val;
                                       ND_B  : constant Natural := Natural'Max (1, Natural'Min (BTI.NDims, Max_Array_Dims));
                                    begin
                                       Tgt_A.Kind := EK_Slice; Tgt_A.Ada_Type := Bio_Elem_T; Tgt_A.NDims := ND_B;
                                       for D_I in 1 .. ND_B loop
                                          Emit_Index_Bounds (Ctx, BTI.Dims (D_I).Idx_Type, Tgt_A.First_Regs (D_I), Tgt_A.Last_Regs (D_I));
                                       end loop;
                                       Emit_Array_Length_Check (Ctx, Tgt_A, ItV, ND_B);
                                    end;
                                 end if;
                                 if Is_Dir then
                                    declare
                                       To64   : Unbounded_String := To_Unbounded_String ("0");
                                       HasPos : constant String := (if NArg = 3 then "1" else "0");
                                    begin
                                       if NArg = 3 then
                                          declare
                                             ToV : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                                          begin
                                             To64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (ToV.Reg), To_String (ToV.Pir_Type), "i64"));
                                          end;
                                       end if;
                                       if not Is_Uncon_Arr and then not Is_Dyn_Con_Arr and then BTI.Kind /= TK_Scalar
                                         and then Type_Has_Dyn_Arr (Ctx, Bio_Elem_T)
                                       then
                                          if Dir_Fixed_Flat_Sz > 0 then
                                             declare
                                                FlatSz_S : constant String := Img (Long_Long_Integer (Dir_Fixed_Flat_Sz));
                                                FlatB    : Unbounded_String;
                                                SS_Mk    : Unbounded_String;
                                                OffP     : constant String := Next_Reg (Ctx.E, "dwof");
                                                Use_Heap : constant Boolean := Dir_Fixed_Flat_Sz > 4096;
                                             begin
                                                if Use_Heap then
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mk, Nounwind => True);
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", FlatSz_S & ", 8", "ptr", FlatB);
                                                else
                                                   declare
                                                      Stk : constant String := Next_Reg (Ctx.E, "dwfb");
                                                   begin
                                                      Emit_Entry_Alloca (Ctx.E, Stk & " = alloca [" & FlatSz_S & " x i8], align 8");
                                                      FlatB := To_Unbounded_String (Stk);
                                                   end;
                                                end if;
                                                Emit_Inst (Ctx.E, "memset " & To_String (FlatB) & ", 0, " & FlatSz_S & ", align 1");
                                                Emit_Inst (Ctx.E, "memcpy " & To_String (FlatB) & ", " & To_String (ItP) & ", " & Sz64 & ", align 1");
                                                Emit_Entry_Alloca (Ctx.E, OffP & " = alloca i64, align 8");
                                                Emit_Inst (Ctx.E, "store.i64 " & Sz64 & ", " & OffP & ", align 8");
                                                Emit_Bio_Flat_Dyn_Transfer (Ctx, To_String (ItP), Bio_Elem_T, To_String (FlatB), OffP, Is_Pack => True);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_dir_write",
                                                  To_String (FLV.Reg) & ", " & To_String (FlatB) & ", " & FlatSz_S & ", " & To_String (To64) & ", " & HasPos, "", Dummy);
                                                if Use_Heap then
                                                   Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mk), "", Dummy, Nounwind => True);
                                                end if;
                                             end;
                                          else
                                             declare
                                                AccP   : constant String := Next_Reg (Ctx.E, "dwsz");
                                                FlatSz : constant String := Next_Reg (Ctx.E, "dwfs");
                                                FlatB  : Unbounded_String;
                                                SS_Mk  : Unbounded_String;
                                                OffP   : constant String := Next_Reg (Ctx.E, "dwof");
                                             begin
                                                Emit_Entry_Alloca (Ctx.E, AccP & " = alloca i64, align 8");
                                                Emit_Inst (Ctx.E, "store.i64 " & Sz64 & ", " & AccP & ", align 8");
                                                Emit_Bio_Flat_Dyn_Size (Ctx, To_String (ItP), Bio_Elem_T, AccP);
                                                Emit_Inst (Ctx.E, FlatSz & " = load.i64 " & AccP & ", align 8");
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mk, Nounwind => True);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", FlatSz & ", 8", "ptr", FlatB);
                                                Emit_Inst (Ctx.E, "memcpy " & To_String (FlatB) & ", " & To_String (ItP) & ", " & Sz64 & ", align 1");
                                                Emit_Entry_Alloca (Ctx.E, OffP & " = alloca i64, align 8");
                                                Emit_Inst (Ctx.E, "store.i64 " & Sz64 & ", " & OffP & ", align 8");
                                                Emit_Bio_Flat_Dyn_Transfer (Ctx, To_String (ItP), Bio_Elem_T, To_String (FlatB), OffP, Is_Pack => True);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_dir_write",
                                                  To_String (FLV.Reg) & ", " & To_String (FlatB) & ", " & FlatSz & ", " & To_String (To64) & ", " & HasPos, "", Dummy);
                                                Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mk), "", Dummy, Nounwind => True);
                                             end;
                                          end if;
                                       else
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_dir_write",
                                            To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Sz64 & ", " & To_String (To64) & ", " & HasPos, "", Dummy);
                                       end if;
                                    end;
                                 elsif Is_Uncon_Arr and then Arr_NDims > 1 then
                                    declare
                                       LensP : constant String := Next_Reg (Ctx.E, "blns");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, LensP & " = alloca [" & Img (Arr_NDims) & " x i64], align 8");
                                       for D_I in 1 .. Arr_NDims loop
                                          declare
                                             F_D, L_D : Unbounded_String;
                                             DL64 : Unbounded_String;
                                             EP_L : constant String := Next_Reg (Ctx.E, "blep");
                                          begin
                                             Get_Array_Dim_Bounds (Ctx, ItV, D_I, F_D, L_D);
                                             DL64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_D), To_String (L_D)));
                                             Emit_Inst (Ctx.E, EP_L & " = elem_ptr i64, " & LensP & ", " & Img (D_I - 1));
                                             Emit_Inst (Ctx.E, "store.i64 " & To_String (DL64) & ", " & EP_L & ", align 8");
                                          end;
                                       end loop;
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write_framed_nd",
                                         To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Img (Arr_NDims) & ", " & LensP & ", " & Sz64, "", Dummy);
                                    end;
                                 elsif Is_Uncon_Arr then
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write_framed",
                                      To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Sz64, "", Dummy);
                                 else
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write",
                                      To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Sz64, "", Dummy);
                                    if BTI.Kind /= TK_Scalar and then not Is_Dyn_Con_Arr and then Type_Has_Dyn_Arr (Ctx, Bio_Elem_T) then
                                       Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, To_String (FLV.Reg), To_String (ItP), Bio_Elem_T, Is_Write => True);
                                    end if;
                                 end if;
                              end;
                           elsif Name = "SET_INDEX" then
                              declare
                                 FLV  : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 ToV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
                                 To64 : constant String := Emit_Int_Convert (Ctx, To_String (ToV.Reg), To_String (ToV.Pir_Type), "i64");
                                 Dummy : Unbounded_String;
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_dir_set_index", To_String (FLV.Reg) & ", " & To64, "", Dummy);
                              end;
                           elsif Name = "INDEX" or else Name = "SIZE" then
                              declare
                                 FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                                 Fn  : constant String := (if Name = "INDEX" then "@__ada_dir_index" else "@__ada_dir_size");
                                 RV  : Unbounded_String;
                              begin
                                 Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "i32", RV);
                                 Res.Kind := EK_Scalar; Res.Reg := RV;
                                 Res.Pir_Type := To_Unbounded_String ("i32");
                                 Res.Ada_Type := Res_Type; Res.Align := 4;
                              end;
                           else
                              Handled := False;
                           end if;
                           if Handled then
                              return Res;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;

      if Is_Predefined_Top_Pkg (Pkg_Node, "LOW_LEVEL_IO") then
         Handled := True;
         if Name = "SEND_CONTROL" or else Name = "RECEIVE_CONTROL" then
            declare
               DevV   : constant Expr_Val := Emit_Expr (Ctx, Args (1));
               Dev32  : constant String := Emit_Int_Convert (Ctx, To_String (DevV.Reg), To_String (DevV.Pir_Type), "i32");
               Fn     : constant String := (if Name = "SEND_CONTROL" then "@__ada_llio_send" else "@__ada_llio_recv");
               DT_LL  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Args (2)));
               DTI_LL : constant Type_Info := Get_Type_Info (Ctx, DT_LL);
               Dummy  : Unbounded_String;
            begin
               -- LRM 14.6 / P5-R3: DATA is `in out` for BOTH Send_Control and Receive_Control;
               -- handle scalar view conversions, bitfields, and pragma Shared via Scalar_Target!
               if DTI_LL.Kind = TK_Scalar then
                  declare
                     Tgt    : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (2));
                     Tmp    : constant String := Next_Reg (Ctx.E, "llrt");
                     Init_V : constant String := Emit_Load_Scalar_Target (Ctx, Tgt, DT_LL, To_String (DTI_LL.Pir_Type));
                     Val    : constant String := Next_Reg (Ctx.E, "llrv");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (DTI_LL.Pir_Type) & ", align " & Img (Natural'Max (1, DTI_LL.Align)));
                     Emit_Inst (Ctx.E, "store." & To_String (DTI_LL.Pir_Type) & " " & Init_V & ", " & Tmp & ", align " & Img (Natural'Max (1, DTI_LL.Align)));
                     Emit_Call_Or_Invoke (Ctx, Fn, Dev32 & ", " & Tmp, "", Dummy, Nounwind => True);
                     Emit_Inst (Ctx.E, Val & " = load." & To_String (DTI_LL.Pir_Type) & " " & Tmp & ", align " & Img (Natural'Max (1, DTI_LL.Align)));
                     Emit_Store_Scalar_Target (Ctx, Tgt, Val, To_String (DTI_LL.Pir_Type), DT_LL);
                  end;
               else
                  declare
                     DatLV : constant Expr_Val := Emit_LValue (Ctx, Args (2));
                  begin
                     Emit_Call_Or_Invoke (Ctx, Fn, Dev32 & ", " & To_String (DatLV.Reg), "", Dummy, Nounwind => True);
                  end;
               end if;
            end;
         else
            Handled := False;
         end if;
         if Handled then
            return Res;
         end if;
      end if;

      if Is_Predefined_Top_Pkg (Pkg_Node, "TEXT_IO") then
         Handled := True;
         if Name = "CREATE" or else Name = "OPEN" then
            declare
               FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
               MV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
               M32 : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32");
               NV  : constant Expr_Val := Emit_Expr (Ctx, Args (3));
               FoV : constant Expr_Val := Emit_Expr (Ctx, Args (4));
               NP, NF, NL, FoP, FoF, FoL : Unbounded_String;
               Fn  : constant String := (if Name = "CREATE" then "@__ada_tio_create" else "@__ada_tio_open");
               Dummy : Unbounded_String;
            begin
               Emit_Str_Ptr_Len (NV, NP, NF, NL);
               Emit_Str_Ptr_Len (FoV, FoP, FoF, FoL);
               pragma Unreferenced (NF, FoF);
               Emit_Call_Or_Invoke (Ctx, Fn,
                 To_String (FLV.Reg) & ", " & M32 & ", " &
                 To_String (NP) & ", " & To_String (NL) & ", " &
                 To_String (FoP) & ", " & To_String (FoL), "", Dummy);
            end;
         elsif Try_Emit_Common_File_Op then
            null;
         elsif Name = "SET_INPUT" or else Name = "SET_OUTPUT" then
            declare
               FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
               Fn  : constant String := (if Name = "SET_INPUT" then "@__ada_tio_set_input" else "@__ada_tio_set_output");
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "", Dummy);
            end;
         elsif Name = "STANDARD_OUTPUT" or else Name = "CURRENT_OUTPUT"
           or else Name = "STANDARD_INPUT" or else Name = "CURRENT_INPUT"
         then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
               Tmp : constant String := Next_Reg (Ctx.E, "ft");
               FP  : constant String := Next_Reg (Ctx.E, "ftf");
               Fn  : constant String :=
                 (if Name = "STANDARD_INPUT" then "@__ada_tio_standard_input"
                  elsif Name = "STANDARD_OUTPUT" then "@__ada_tio_standard_output"
                  elsif Name = "CURRENT_INPUT" then "@__ada_tio_current_input"
                  else "@__ada_tio_current_output");
               HV  : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, "", "i32", HV, Nounwind => True);
               Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (RTI.Pir_Type) & ", align " & Img (RTI.Align));
               Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (RTI.Pir_Type) & ", " & Tmp & ", 0");
               Emit_Inst (Ctx.E, "store.i32 " & To_String (HV) & ", " & FP & ", align 4");
               Res.Kind     := EK_Addr;
               Res.Reg      := To_Unbounded_String (Tmp);
               Res.Pir_Type := RTI.Pir_Type;
               Res.Ada_Type := Res_Type;
               Res.Align    := RTI.Align;
            end;
         elsif Name = "SET_LINE_LENGTH" or else Name = "SET_PAGE_LENGTH"
           or else Name = "SET_COL" or else Name = "SET_LINE"
           or else Name = "NEW_LINE" or else Name = "SKIP_LINE"
         then
            declare
               Has_F : constant Boolean := (NArg = 2);
               Off   : constant Natural := (if Has_F then 1 else 0);
               FP    : constant String := Emit_File_Ptr_Or_Null (Has_F);
               V     : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
               V32   : constant String := Emit_Int_Convert (Ctx, To_String (V.Reg), To_String (V.Pir_Type), "i32");
               Fn    : constant String :=
                 (if Name = "SET_LINE_LENGTH" then "@__ada_tio_set_line_length"
                  elsif Name = "SET_PAGE_LENGTH" then "@__ada_tio_set_page_length"
                  elsif Name = "SET_COL" then "@__ada_tio_set_col"
                  elsif Name = "SET_LINE" then "@__ada_tio_set_line"
                  elsif Name = "NEW_LINE" then "@__ada_tio_new_line"
                  else "@__ada_tio_skip_line");
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, FP & ", " & V32, "", Dummy);
            end;
         elsif Name = "NEW_PAGE" or else Name = "SKIP_PAGE" then
            declare
               FP : constant String := Emit_File_Ptr_Or_Null (NArg = 1);
               Fn : constant String := (if Name = "NEW_PAGE" then "@__ada_tio_new_page" else "@__ada_tio_skip_page");
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, FP, "", Dummy);
            end;
         elsif Name = "LINE_LENGTH" or else Name = "PAGE_LENGTH"
           or else Name = "COL" or else Name = "LINE" or else Name = "PAGE"
         then
            declare
               FP : constant String := Emit_File_Ptr_Or_Null (NArg = 1);
               Fn : constant String :=
                 (if Name = "LINE_LENGTH" then "@__ada_tio_line_length"
                  elsif Name = "PAGE_LENGTH" then "@__ada_tio_page_length"
                  elsif Name = "COL" then "@__ada_tio_col"
                  elsif Name = "LINE" then "@__ada_tio_line"
                  else "@__ada_tio_page");
               RV : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, FP, "i32", RV);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i32");
               Res.Ada_Type := Res_Type; Res.Align := 4;
            end;
         elsif Name = "END_OF_LINE" or else Name = "END_OF_PAGE" or else Name = "END_OF_FILE" then
            declare
               FP : constant String := Emit_File_Ptr_Or_Null (NArg = 1);
               Fn : constant String :=
                 (if Name = "END_OF_LINE" then "@__ada_tio_end_of_line"
                  elsif Name = "END_OF_PAGE" then "@__ada_tio_end_of_page"
                  else "@__ada_tio_end_of_file");
               RV : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, FP, "i8", RV);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Ada_Type := Res_Type; Res.Align := 1;
            end;
         elsif Name = "PUT" or else Name = "PUT_LINE" then
            declare
               Has_F : constant Boolean := (NArg = 2);
               Off   : constant Natural := (if Has_F then 1 else 0);
               FP    : constant String := Emit_File_Ptr_Or_Null (Has_F);
               V     : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
               Dummy : Unbounded_String;
            begin
               if Is_Character_Type (V.Ada_Type) then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_char", FP & ", " & To_String (V.Reg), "", Dummy);
               else
                  declare
                     SP, SF, SL : Unbounded_String;
                     Fn : constant String := (if Name = "PUT_LINE" then "@__ada_tio_put_line" else "@__ada_tio_put_str");
                  begin
                     Emit_Str_Ptr_Len (V, SP, SF, SL);
                     pragma Unreferenced (SF);
                     Emit_Call_Or_Invoke (Ctx, Fn, FP & ", " & To_String (SP) & ", " & To_String (SL), "", Dummy);
                  end;
               end if;
            end;
         elsif Name = "GET" then
            declare
               Has_F : constant Boolean := (NArg = 2);
               Off   : constant Natural := (if Has_F then 1 else 0);
               FP    : constant String := Emit_File_Ptr_Or_Null (Has_F);
               Arg_T : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Args (1 + Off)));
               Dummy : Unbounded_String;
            begin
               if Is_Character_Type (Arg_T) then
                  -- P3-6.13 & P3-6.14: Support DN_CONVERSION, bitfields, and subtype range check on TEXT_IO.GET(Char)!
                  declare
                     ChTgt : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (1 + Off));
                     RV    : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", FP, "i8", RV);
                     Emit_Store_Scalar_Target (Ctx, ChTgt, To_String (RV), "i8", Subst_Base_Type (Ctx, Arg_T));
                  end;
               else
                  declare
                     LV : constant Expr_Val := Emit_LValue (Ctx, Args (1 + Off));
                     SP, SF, SL : Unbounded_String;
                  begin
                     Emit_Str_Ptr_Len (LV, SP, SF, SL);
                     pragma Unreferenced (SF);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_str", FP & ", " & To_String (SP) & ", " & To_String (SL), "", Dummy);
                  end;
               end if;
            end;
         elsif Name = "GET_LINE" then
            declare
               Has_F : constant Boolean := (NArg = 3);
               Off   : constant Natural := (if Has_F then 1 else 0);
               FP    : constant String := Emit_File_Ptr_Or_Null (Has_F);
               SLV   : constant Expr_Val := Emit_LValue (Ctx, Args (1 + Off));
               -- P3-6.13 & P3-6.14: Write LAST to temp i32 then store via Emit_Store_Scalar_Target (subtype check + view conv + bitfield!)
               LaTgt : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (2 + Off));
               LaTmp : constant String := Next_Reg (Ctx.E, "gllt");
               LaVal : constant String := Next_Reg (Ctx.E, "gllv");
               SP, SF, SL : Unbounded_String;
               Dummy : Unbounded_String;
            begin
               Emit_Entry_Alloca (Ctx.E, LaTmp & " = alloca i32, align 4");
               Emit_Str_Ptr_Len (SLV, SP, SF, SL);
               Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_line",
                 FP & ", " & To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL) & ", " & LaTmp, "", Dummy);
               Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
               Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
            end;
         else
            Handled := False;
         end if;
         if Handled then
            return Res;
         end if;
      elsif Is_Predefined_Top_Pkg (Pkg_Node, "CALENDAR") then
         if Name = "CLOCK" then
            Handled := True;
            declare
               RV : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_clock_ns", "", "i64", RV);
               Res.Kind     := EK_Scalar;
               Res.Reg      := RV;
               Res.Pir_Type := To_Unbounded_String ("i64");
               Res.Ada_Type := Res_Type;
               Res.Align    := 8;
            end;
            return Res;
         elsif Name = "YEAR" or else Name = "MONTH" or else Name = "DAY" then
            Handled := True;
            declare
               TV : constant Expr_Val := Emit_Expr (Ctx, Args (1));
               Fn : constant String :=
                 (if Name = "YEAR" then "@__ada_cal_year"
                  elsif Name = "MONTH" then "@__ada_cal_month"
                  else "@__ada_cal_day");
               RV : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (TV.Reg), "i32", RV);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i32");
               Res.Ada_Type := Res_Type; Res.Align := 4;
            end;
            return Res;
         elsif Name = "SECONDS" then
            Handled := True;
            declare
               TV : constant Expr_Val := Emit_Expr (Ctx, Args (1));
               RV : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_cal_seconds", To_String (TV.Reg), "i64", RV);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i64");
               Res.Ada_Type := Res_Type; Res.Align := 8;
            end;
            return Res;
         elsif Name = "TIME_OF" then
            Handled := True;
            declare
               YV  : constant Expr_Val := Emit_Expr (Ctx, Args (1));
               MV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
               DV  : constant Expr_Val := Emit_Expr (Ctx, Args (3));
               SV  : constant Expr_Val := Emit_Expr (Ctx, Args (4));
               Y64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (YV.Reg), To_String (YV.Pir_Type), YV.Ada_Type);
               M64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), MV.Ada_Type);
               D64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (DV.Reg), To_String (DV.Pir_Type), DV.Ada_Type);
               SPT : constant String := To_String (SV.Pir_Type);
               S64 : Unbounded_String;
               Y32 : constant String := Emit_Int_Convert (Ctx, Y64, "i64", "i32");
               M32 : constant String := Emit_Int_Convert (Ctx, M64, "i64", "i32");
               D32 : constant String := Emit_Int_Convert (Ctx, D64, "i64", "i32");
               RV  : Unbounded_String;
            begin
               if SPT = "f32" or else SPT = "f64" then
                  declare
                     F64 : constant String := Emit_Scalar_Coerce (Ctx, To_String (SV.Reg), SPT, "f64");
                     Sc  : constant String := Next_Reg (Ctx.E, "cts");
                     Chk : constant String := (if Ctx.Enable_Checks then "1" else "0");
                  begin
                     Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", 1.0E+9");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                       Sc & ", 0, 86400000000000, " & Chk, "i64", S64);
                  end;
               else
                  S64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (SV.Reg), SPT, "i64"));
               end if;
               -- Subtype range checks for YEAR_NUMBER (1901..2099), MONTH_NUMBER (1..12),
               -- DAY_NUMBER (1..31), DAY_DURATION (0.0..86400.0) in canonical i64 before narrowing (LRM 9.6)
               if Ctx.Enable_Checks then
                  Emit_I64_Bounds_Check (Ctx, Y64, "1901", "2099");
                  Emit_I64_Bounds_Check (Ctx, M64, "1", "12");
                  Emit_I64_Bounds_Check (Ctx, D64, "1", "31");
                  Emit_I64_Bounds_Check (Ctx, To_String (S64), "0", "86400000000000");
               end if;
               Emit_Call_Or_Invoke (Ctx, "@__ada_cal_time_of", Y32 & ", " & M32 & ", " & D32 & ", " & To_String (S64), "i64", RV);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i64");
               Res.Ada_Type := Res_Type; Res.Align := 8;
            end;
            return Res;
         elsif Name = "SPLIT" then
            Handled := True;
            declare
               TV : constant Expr_Val := Emit_Expr (Ctx, Args (1));
               YT : constant String := Next_Reg (Ctx.E, "csy");
               MT : constant String := Next_Reg (Ctx.E, "csm");
               DT : constant String := Next_Reg (Ctx.E, "csd");
               ST : constant String := Next_Reg (Ctx.E, "css");
               YV : constant String := Next_Reg (Ctx.E, "csyv");
               MV : constant String := Next_Reg (Ctx.E, "csmv");
               DV : constant String := Next_Reg (Ctx.E, "csdv");
               SV : constant String := Next_Reg (Ctx.E, "cssv");
               Dummy : Unbounded_String;

               Tgt_Y, Tgt_M, Tgt_D, Tgt_S : Scalar_Target;
            begin
               -- P3-4.16 / P5-R3: Evaluate all out actual LValues BEFORE calling @__ada_cal_split (LRM 6.4.1(2))
               Tgt_Y := Resolve_Scalar_Target (Ctx, Args (2));
               Tgt_M := Resolve_Scalar_Target (Ctx, Args (3));
               Tgt_D := Resolve_Scalar_Target (Ctx, Args (4));
               Tgt_S := Resolve_Scalar_Target (Ctx, Args (5));
               Emit_Entry_Alloca (Ctx.E, YT & " = alloca i32, align 4");
               Emit_Entry_Alloca (Ctx.E, MT & " = alloca i32, align 4");
               Emit_Entry_Alloca (Ctx.E, DT & " = alloca i32, align 4");
               Emit_Entry_Alloca (Ctx.E, ST & " = alloca i64, align 8");
               Emit_Call_Or_Invoke (Ctx, "@__ada_cal_split",
                 To_String (TV.Reg) & ", " & YT & ", " & MT & ", " & DT & ", " & ST, "", Dummy);
               Emit_Inst (Ctx.E, YV & " = load.i32 " & YT & ", align 4");
               Emit_Inst (Ctx.E, MV & " = load.i32 " & MT & ", align 4");
               Emit_Inst (Ctx.E, DV & " = load.i32 " & DT & ", align 4");
               Emit_Inst (Ctx.E, SV & " = load.i64 " & ST & ", align 8");
               Emit_Store_Scalar_Target (Ctx, Tgt_Y, YV, "i32", Subst_Tree (Ctx, D (SM_EXP_TYPE, Args (2))));
               Emit_Store_Scalar_Target (Ctx, Tgt_M, MV, "i32", Subst_Tree (Ctx, D (SM_EXP_TYPE, Args (3))));
               Emit_Store_Scalar_Target (Ctx, Tgt_D, DV, "i32", Subst_Tree (Ctx, D (SM_EXP_TYPE, Args (4))));
               Emit_Store_Scalar_Target (Ctx, Tgt_S, SV, "i64", Subst_Tree (Ctx, D (SM_EXP_TYPE, Args (5))));
            end;
            return Res;
         elsif Name = """-""" or else Name = """+""" or else Name = """<"""
           or else Name = """<=""" or else Name = """>""" or else Name = """>="""
         then
            Handled := True;
            declare
               L  : constant Expr_Val := Emit_Expr (Ctx, Args (1));
               R_V : constant Expr_Val := Emit_Expr (Ctx, Args (2));
               Out_R : Unbounded_String;
            begin
               Res.Kind := EK_Scalar;
               Res.Ada_Type := Res_Type;
               if Name = """-""" then
                  if Is_Fixed_Type (Res_Type) then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_cal_sub_time",
                       To_String (L.Reg) & ", " & To_String (R_V.Reg), "i64", Out_R);
                  else
                     declare
                        RPT   : constant String := To_String (R_V.Pir_Type);
                        Dur_R : Unbounded_String;
                     begin
                        if RPT = "f32" or else RPT = "f64" then
                           declare
                              F64 : constant String := Emit_Scalar_Coerce (Ctx, To_String (R_V.Reg), RPT, "f64");
                              Sc  : constant String := Next_Reg (Ctx.E, "cds");
                              Chk : constant String := (if Ctx.Enable_Checks then "1" else "0");
                           begin
                              Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", 1.0E+9");
                              Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                                Sc & ", -86400000000000, 86400000000000, " & Chk, "i64", Dur_R);
                           end;
                        else
                           Dur_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R_V.Reg), RPT, "i64"));
                           if Ctx.Enable_Checks then
                              Emit_I64_Bounds_Check (Ctx, To_String (Dur_R), "-86400000000000", "86400000000000");
                           end if;
                        end if;
                        Emit_Call_Or_Invoke (Ctx, "@__ada_cal_sub_dur",
                          To_String (L.Reg) & ", " & To_String (Dur_R), "i64", Out_R);
                     end;
                  end if;
                  Res.Pir_Type := To_Unbounded_String ("i64");
               elsif Name = """+""" then
                  declare
                     LPT      : constant String := To_String (L.Pir_Type);
                     RPT      : constant String := To_String (R_V.Pir_Type);
                     L_Is_Dur : constant Boolean := Is_Fixed_Type (L.Ada_Type) or else LPT = "f32" or else LPT = "f64";
                     Time_Reg : constant String := (if L_Is_Dur then To_String (R_V.Reg) else To_String (L.Reg));
                     Dur_Raw  : constant String := (if L_Is_Dur then To_String (L.Reg) else To_String (R_V.Reg));
                     Dur_PT   : constant String := (if L_Is_Dur then LPT else RPT);
                     Dur_R    : Unbounded_String;
                  begin
                     if Dur_PT = "f32" or else Dur_PT = "f64" then
                        declare
                           F64 : constant String := Emit_Scalar_Coerce (Ctx, Dur_Raw, Dur_PT, "f64");
                           Sc  : constant String := Next_Reg (Ctx.E, "cps");
                           Chk : constant String := (if Ctx.Enable_Checks then "1" else "0");
                        begin
                           Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", 1.0E+9");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                             Sc & ", -86400000000000, 86400000000000, " & Chk, "i64", Dur_R);
                        end;
                     else
                        Dur_R := To_Unbounded_String (Emit_Int_Convert (Ctx, Dur_Raw, Dur_PT, "i64"));
                        if Ctx.Enable_Checks then
                           Emit_I64_Bounds_Check (Ctx, To_String (Dur_R), "-86400000000000", "86400000000000");
                        end if;
                     end if;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_cal_add",
                       Time_Reg & ", " & To_String (Dur_R), "i64", Out_R);
                  end;
                  Res.Pir_Type := To_Unbounded_String ("i64");
               else
                  declare
                     CR : constant String := Next_Reg (Ctx.E, "cal");
                  begin
                     if Name = """<""" then
                        Emit_Inst (Ctx.E, CR & " = cmp_lt_s.i64 " & To_String (L.Reg) & ", " & To_String (R_V.Reg));
                     elsif Name = """<=""" then
                        Emit_Inst (Ctx.E, CR & " = cmp_le_s.i64 " & To_String (L.Reg) & ", " & To_String (R_V.Reg));
                     elsif Name = """>""" then
                        Emit_Inst (Ctx.E, CR & " = cmp_gt_s.i64 " & To_String (L.Reg) & ", " & To_String (R_V.Reg));
                     else
                        Emit_Inst (Ctx.E, CR & " = cmp_ge_s.i64 " & To_String (L.Reg) & ", " & To_String (R_V.Reg));
                     end if;
                     Out_R := To_Unbounded_String (CR);
                  end;
                  Res.Pir_Type := To_Unbounded_String ("i8");
               end if;
               Res.Reg := Out_R;
               return Res;
            end;
         end if;
      end if;
      end;
      return Res;
   end Try_Emit_RTL_Call;

end Cg_Expr.RTL;
