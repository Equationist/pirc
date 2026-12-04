-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Composite;
with Cg_Expr_Alloc;
with Cg_Expr_Arrays;
with Cg_Expr_Attr;
with Cg_Expr_Scalar;

package body Cg_Expr_RTL is

   type RTL_Args_Array is array (1 .. 8) of TREE;

   -- Extract (ptr, first, len) from an Ada String Expr_Val
   procedure Emit_Str_Ptr_Len
     (Ctx   : Context;
      SV    : Expr_Val;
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

   function Is_File_Arg (Ctx : Context; Arg_Node : TREE) return Boolean is
      ATy : constant TREE := Safe_Exp_Type (Ctx, Arg_Node);
   begin
      return not Is_Void_Tree (ATy) and then Is_Record_Type (ATy);
   end Is_File_Arg;

   function Is_Str_Arg (Ctx : Context; Arg_Node : TREE) return Boolean is
      ATy : constant TREE := Safe_Exp_Type (Ctx, Arg_Node);
   begin
      if not Is_Void_Tree (Arg_Node) and then KIND (Arg_Node) = DN_STRING_LITERAL then
         return True;
      end if;
      return not Is_Void_Tree (ATy) and then Is_String_Type (ATy);
   end Is_Str_Arg;

   function Emit_File_Ptr_Or_Null
     (Ctx      : Context;
      Args     : RTL_Args_Array;
      Has_File : Boolean) return String
   is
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
   procedure Emit_Inst_Range_Data_Check_RTL
     (Ctx     : Context;
      Val_R   : String;
      Pir_T   : String;
      Check_T : TREE)
   is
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
            V64_U    : Unbounded_String;
            Rng      : constant TREE := D (SM_RANGE, RT);
            L_R, H_R : Unbounded_String;
            Have_B   : Boolean := False;
            SR_PT, LR0, HR0 : Unbounded_String;
            Found_SR : Boolean;

            function Fixed_Bound_To_F64 (R : String; PT : String) return String is
            begin
               if PT = "f64" then
                  return R;
               elsif PT = "f32" then
                  return Emit_Scalar_Coerce (Ctx, R, "f32", "f64");
               else
                  return Cg_Expr_Scalar.Emit_Fixed_Ticks_To_F64 (Ctx, R, RT, "fx");
               end if;
            end Fixed_Bound_To_F64;
         begin
            if Pir_T = "f64" then
               V64_U := To_Unbounded_String (Val_R);
            else
               V64_U := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, Val_R, Pir_T, "f64"));
            end if;
            Try_Load_Saved_Range (Ctx, RT, SR_PT, LR0, HR0, Found_SR);
            if Found_SR then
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
               Emit_Float_Bounds_Check (Ctx, To_String (V64_U), "f64", To_String (L_R), To_String (H_R), Tag => "@__ada_exc_data_error");
            end if;
         end;
         return;
      end if;
      Emit_Range_Check (Ctx, Val_R, Pir_T, Check_T, Tag => "@__ada_exc_data_error");
   end Emit_Inst_Range_Data_Check_RTL;

   -- Shared file lifecycle/query emitter for TEXT_IO, SEQUENTIAL_IO, and DIRECT_IO
   procedure Try_Emit_Common_File_Op
     (Ctx      : Context;
      Name     : String;
      Args     : RTL_Args_Array;
      NArg     : Natural;
      Res_Type : TREE;
      Res      : in out Expr_Val;
      Handled  : out Boolean)
   is
   begin
      Handled := False;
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
         Handled := True;
      elsif Name = "IS_OPEN" or else Name = "MODE" then
         declare
            FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            Fn  : constant String := A83_Strings.Sel_Str (Name = "IS_OPEN", "@__ada_tio_is_open", "@__ada_tio_mode");
            RV  : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "i8", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i8");
            Res.Ada_Type := Res_Type; Res.Align := 1;
         end;
         Handled := True;
      elsif Name = "NAME" or else Name = "FORM" then
         declare
            FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            LP  : constant String := Next_Reg (Ctx.E, "nflp");
            LV  : constant String := Next_Reg (Ctx.E, "nfl");
            One : constant String := Next_Reg (Ctx.E, "nf1");
            Fn  : constant String := A83_Strings.Sel_Str (Name = "NAME", "@__ada_tio_name", "@__ada_tio_form");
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
         Handled := True;
      end if;
   end Try_Emit_Common_File_Op;

   -- Handle generic instantiation of UNCHECKED_DEALLOCATION
   function Try_Emit_Unchecked_Dealloc
     (Ctx     : Context;
      UD      : TREE;
      Gen_Def : TREE;
      Gen_N   : String;
      Args    : RTL_Args_Array) return Boolean
   is
   begin
      if Gen_N /= "UNCHECKED_DEALLOCATION" or else not Is_Predefined_Top_Decl (Gen_Def) then
         return False;
      end if;
      declare
         Tgt     : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (1));
         Acc_T   : constant TREE := Subst_Resolve_Type (Ctx, Tgt.Inner_T);
         Des_T   : TREE := CONST_VOID;
         PI      : constant Cg_Expr_Alloc.Storage_Pool_Info := Cg_Expr_Alloc.Resolve_Storage_Pool_Info (Ctx, Acc_T);
         Name_FT : TREE := CONST_VOID;
         PV      : constant String := Emit_Load_Scalar_Target (Ctx, Tgt);
         Zero_P  : constant String := Next_Reg (Ctx.E, "ud0");
         Dummy   : Unbounded_String;
      begin
         if not Is_Void_Tree (Acc_T) and then (KIND (Acc_T) = DN_ACCESS or else KIND (Acc_T) = DN_CONSTRAINED_ACCESS) then
            Des_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Acc_T));
         end if;
         -- Extract Name formal access subtype (2nd DN_SUBTYPE_DECL in UD's SM_DECL_S)
         if not Is_Void_Tree (D (SM_DECL_S, UD)) then
            declare
               UDL     : SEQ_TYPE := LIST (D (SM_DECL_S, UD));
               DI_N    : TREE;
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
               UP_U : Unbounded_String;
            begin
               if PI.Found then
                  UP_U := To_Unbounded_String (Cg_Expr_Alloc.Emit_Pool_Used_Ptr (Ctx, PI));
               end if;
               if Cg_Expr_Arrays.Is_Access_To_Uncon_Array (Ctx, Acc_T) then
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
                        Emit_Call_Or_Invoke (Ctx, "@__ada_pool_free", To_String (UP_U) & ", " & DP, "", Dummy, Nounwind => True);
                     else
                        Emit_Call_Or_Invoke (Ctx, "@__ada_free", DP, "", Dummy, Nounwind => True);
                     end if;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_free", PV, "", Dummy, Nounwind => True);
                     Emit_Term (Ctx.E, "jmp " & L_Dn);
                     Emit_Label (Ctx.E, L_Dn);
                  end;
               elsif PI.Found then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_pool_free", To_String (UP_U) & ", " & PV, "", Dummy, Nounwind => True);
               else
                  Emit_Call_Or_Invoke (Ctx, "@__ada_free", PV, "", Dummy, Nounwind => True);
               end if;
            end;
         end if;
         Emit_Inst (Ctx.E, Zero_P & " = const.ptr 0");
         Emit_Store_Scalar_Target (Ctx, Tgt, Zero_P, "ptr", Tgt.Outer_T);
      end;
      return True;
   end Try_Emit_Unchecked_Dealloc;

   -- Handle generic instantiation of UNCHECKED_CONVERSION
   procedure Try_Emit_Unchecked_Conv
     (Ctx      : Context;
      UD       : TREE;
      Gen_Def  : TREE;
      Gen_N    : String;
      Args     : RTL_Args_Array;
      Res_Type : TREE;
      Res      : in out Expr_Val;
      Handled  : out Boolean)
   is
      Src_FT : TREE := CONST_VOID;
   begin
      Handled := False;
      if Gen_N /= "UNCHECKED_CONVERSION" or else not Is_Predefined_Top_Decl (Gen_Def) then
         return;
      end if;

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
         Src       : Expr_Val := Emit_Expr (Ctx, Args (1), Src_FT);
         Src_Use_T : TREE := Src.Ada_Type;
         STI       : Type_Info;
         RTI       : constant Type_Info := Get_Type_Info (Ctx, Res_Type);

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
            ETI_D     : constant Type_Info := Get_Type_Info (Ctx, RTI.Elem_Type);
            Tot_D     : Unbounded_String;
            Loc_EAl   : constant Natural := Elem_Storage_Align (ETI_D);
            Loc_ND    : constant Natural := Max_Nat (1, Min_Nat (RTI.NDims, Max_Array_Dims));
            Loc_Fs    : Str_Array_4;
            Loc_Ls    : Str_Array_4;
            Loc_DSz64 : Unbounded_String;
            Loc_Buf   : Unbounded_String;
         begin
            for D_I in 1 .. Loc_ND loop
               if RTI.Kind = TK_Constrained_Array or else not From_Src_Bounds then
                  Emit_Index_Bounds (Ctx, RTI.Dims (D_I).Idx_Type, Loc_Fs (D_I), Loc_Ls (D_I));
               else
                  Get_Array_Dim_Bounds (Ctx, Src, D_I, Loc_Fs (D_I), Loc_Ls (D_I));
               end if;
            end loop;
            Emit_Array_Byte_Size_I64 (Ctx, Loc_Fs, Loc_Ls, Loc_ND, Elem_Storage_Size (ETI_D), Tot_D, Loc_DSz64, Is_Bit_Packed => RTI.Is_Bit_Packed);
            declare
               AlB_D : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Loc_DSz64), Loc_EAl, "uc");
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB_D & ", " & Img (Loc_EAl), "ptr", Loc_Buf);
               Emit_Inst (Ctx.E, "memset " & To_String (Loc_Buf) & ", 0, " & AlB_D & ", align 1");
            end;
            Out_EAl   := Loc_EAl;
            Out_ND    := Loc_ND;
            Out_Fs    := Loc_Fs;
            Out_Ls    := Loc_Ls;
            Out_DSz64 := Loc_DSz64;
            Out_Buf   := Loc_Buf;
         end Emit_UC_Alloc_Dyn_Arr;

         procedure Emit_UC_Alloc_Packed_Target_Buf
           (Out_Buf   : out Unbounded_String;
            Out_NB64  : out Unbounded_String;
            Out_DSz64 : out Unbounded_String;
            Out_Res   : out Expr_Val)
         is
            F_R, L_R  : Unbounded_String;
            Len       : Integer_64 := 0;
            St_Ok     : Boolean := False;
            Loc_Buf   : Unbounded_String;
            Loc_NB64  : Unbounded_String;
            Loc_DSz64 : Unbounded_String := Null_Unbounded_String;
            Loc_Res   : Expr_Val;
         begin
            if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic then
               Cg_Expr_Arrays.Static_Array_Total_Elems (RTI, Len, St_Ok);
            end if;
            if St_Ok then
               declare
                  NBy : constant Natural := Max_Nat (1, Natural ((Len + 7) / 8));
                  Buf : constant String := Next_Reg (Ctx.E, "ucbf");
                  NR  : constant String := Next_Reg (Ctx.E, "ucn0");
                  DR  : constant String := Next_Reg (Ctx.E, "ucd0");
               begin
                  Emit_Inst (Ctx.E, NR & " = const.i64 " & Img (Long_Integer (Len)));
                  Emit_Inst (Ctx.E, DR & " = const.i64 " & Img (NBy));
                  Loc_NB64  := To_Unbounded_String (NR);
                  Loc_DSz64 := To_Unbounded_String (DR);
                  Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (NBy) & " x i8], align 1");
                  Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (NBy) & ", align 1");
                  Loc_Buf := To_Unbounded_String (Buf);
               end;
            else
               Emit_Index_Bounds (Ctx, RTI.Dims (1).Idx_Type, F_R, L_R);
               Loc_NB64  := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_R), To_String (L_R)));
               Loc_DSz64 := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, To_String (Loc_NB64)));
               declare
                  AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Loc_DSz64), 1, "ub");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Loc_Buf);
                  Emit_Inst (Ctx.E, "memset " & To_String (Loc_Buf) & ", 0, " & AlB & ", align 1");
               end;
            end if;
            if RTI.Kind = TK_Constrained_Array and then not RTI.Is_Dynamic then
               Loc_Res.Kind          := EK_Addr;
               Loc_Res.Reg           := Loc_Buf;
               Loc_Res.Pir_Type      := RTI.Pir_Type;
               Loc_Res.Ada_Type      := Res_Type;
               Loc_Res.Align         := 1;
               Loc_Res.Is_Bit_Packed := True;
            else
               Loc_Res.Kind           := EK_Slice;
               Loc_Res.Reg            := Loc_Buf;
               Loc_Res.Pir_Type       := To_Unbounded_String ("ptr");
               Loc_Res.Ada_Type       := Res_Type;
               Loc_Res.Align          := 1;
               Loc_Res.NDims          := 1;
               Loc_Res.First_Regs (1) := F_R;
               Loc_Res.Last_Regs (1)  := L_R;
               Loc_Res.Is_Bit_Packed  := True;
            end if;
            Out_Buf   := Loc_Buf;
            Out_NB64  := Loc_NB64;
            Out_DSz64 := Loc_DSz64;
            Out_Res   := Loc_Res;
         end Emit_UC_Alloc_Packed_Target_Buf;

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
                  ND_U   : constant Natural := Max_Nat (1, Min_Nat (TI_U.NDims, Max_Array_Dims));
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
                  Emit_Inst (Ctx.E, C & " = const.i64 " & Img (Max_Nat (1, TI_U.Byte_Size)));
                  Sz_Out := To_Unbounded_String (C);
               end;
            end if;
         end Emit_UC_Val_Bytes;

         function Is_Bool_Bit_Array (ATi : Type_Info) return Boolean is
         begin
            return ATi.Is_Bit_Packed and then ATi.NDims = 1;
         end Is_Bool_Bit_Array;
      begin
         if not Is_Void_Tree (Src_FT) then
            Src_Use_T := Src_FT;
         end if;
         STI := Get_Type_Info (Ctx, Src_Use_T);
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
            elsif STI.Kind = TK_Constrained_Array then
               Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Src_FT, STI, Src);
            end if;
         end if;

         if RTI.Kind /= TK_Scalar and then STI.Kind = TK_Scalar
           and then Is_Bool_Bit_Array (RTI)
         then
            -- cda201a/b, cd2a31c (LENGTH_CHECK): unpack scalar bits into 1D BOOLEAN array (static or dynamic!)
            declare
               IV           : constant String := Cg_Expr_Scalar.Emit_Scalar_Bits_To_I64 (Ctx, Src, Src.Ada_Type, STI);
               Buf, NB64    : Unbounded_String;
               Dummy_DSz64  : Unbounded_String;

               procedure On_Bit (C : Context; IR : String) is
                  Lt64    : constant String := Next_Reg (C.E, "ubl6");
                  Safe_IR : constant String := Next_Reg (C.E, "ubs6");
                  Sh      : constant String := Next_Reg (C.E, "ubs");
                  Bt      : constant String := Next_Reg (C.E, "ubt");
                  Sel     : constant String := Next_Reg (C.E, "ubz");
                  B8      : constant String := Next_Reg (C.E, "ub8");
               begin
                  Emit_Inst (C.E, Lt64 & " = cmp_lt_s.i64 " & IR & ", 64");
                  Emit_Inst (C.E, Safe_IR & " = select.i64 " & Lt64 & ", " & IR & ", 0");
                  Emit_Inst (C.E, Sh & " = shr.i64 " & IV & ", " & Safe_IR);
                  Emit_Inst (C.E, Bt & " = and.i64 " & Sh & ", 1");
                  Emit_Inst (C.E, Sel & " = select.i64 " & Lt64 & ", " & Bt & ", 0");
                  Emit_Inst (C.E, B8 & " = trunc.i8 " & Sel);
                  Emit_Bit_Store (C, To_String (Buf), IR, B8);
               end On_Bit;

               procedure Unpack_Bits is new Emit_Counted_I64_Loop (On_Bit);
            begin
               Emit_UC_Alloc_Packed_Target_Buf (Buf, NB64, Dummy_DSz64, Res);
               pragma Unreferenced (Dummy_DSz64);
               Unpack_Bits (Ctx, To_String (NB64), "ubu");
            end;
         elsif RTI.Kind = TK_Scalar and then STI.Kind /= TK_Scalar
           and then Is_Bool_Bit_Array (STI)
         then
            -- cda201a/b, cd2a31c: pack 1D BOOLEAN array (static or dynamic) into scalar (with sign-extension for signed ints)
            declare
               SF, SL : Unbounded_String;
               NB64   : Unbounded_String;
               Lim64  : constant String := Next_Reg (Ctx.E, "upl");
               Lt64   : constant String := Next_Reg (Ctx.E, "uplc");
               Acc    : constant String := Next_Reg (Ctx.E, "upa");
               Fin    : Unbounded_String := To_Unbounded_String (Next_Reg (Ctx.E, "upf"));

               procedure On_Bit (C : Context; IR : String) is
                  BV  : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (C, Src, IR);
                  E64 : constant String := Next_Reg (C.E, "up6");
                  E1  : constant String := Next_Reg (C.E, "up1");
                  Sh  : constant String := Next_Reg (C.E, "ups");
                  Cur : constant String := Next_Reg (C.E, "upk");
                  Nw  : constant String := Next_Reg (C.E, "upw");
               begin
                  Emit_Inst (C.E, E64 & " = zext.i64 " & BV);
                  Emit_Inst (C.E, E1 & " = and.i64 " & E64 & ", 1");
                  Emit_Inst (C.E, Sh & " = shl.i64 " & E1 & ", " & IR);
                  Emit_Inst (C.E, Cur & " = load.i64 " & Acc & ", align 8");
                  Emit_Inst (C.E, Nw & " = or.i64 " & Cur & ", " & Sh);
                  Emit_Inst (C.E, "store.i64 " & Nw & ", " & Acc & ", align 8");
               end On_Bit;

               procedure Pack_Bits is new Emit_Counted_I64_Loop (On_Bit);
            begin
               Get_Array_Dim_Bounds (Ctx, Src, 1, SF, SL);
               NB64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
               Emit_Inst (Ctx.E, Lt64 & " = cmp_lt_s.i64 " & To_String (NB64) & ", 64");
               Emit_Inst (Ctx.E, Lim64 & " = select.i64 " & Lt64 & ", " & To_String (NB64) & ", 64");
               Emit_Entry_Alloca (Ctx.E, Acc & " = alloca i64, align 8");
               Emit_Inst (Ctx.E, "store.i64 0, " & Acc & ", align 8");
               Pack_Bits (Ctx, Lim64, "ubp");
               Emit_Inst (Ctx.E, To_String (Fin) & " = load.i64 " & Acc & ", align 8");
               -- Sign-extend narrow bit-width into signed integer, fixed, or negative-rep enum types (P3-6.2)
               if Cg_Expr_Scalar.Scalar_Needs_Bit_Sign_Ext (Ctx, Res_Type, RTI) then
                  Fin := To_Unbounded_String (Emit_Sign_Extend_Dyn_Bits_I64 (To_String (Fin), Lim64, 64, "ups"));
               end if;
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (Cg_Expr_Scalar.Emit_I64_To_Scalar_Bits (Ctx, To_String (Fin), Res_Type, RTI));
               Res.Pir_Type := RTI.Pir_Type;
               Res.Ada_Type := Res_Type;
               Res.Align    := RTI.Align;
            end;
         elsif Is_Bool_Bit_Array (RTI) and then Is_Bool_Bit_Array (STI) then
            -- Packed Bool_Arr -> Packed Bool_Arr: copy min(SLen, DLen) bits into zero-init packed buffer!
            declare
               SF, SL      : Unbounded_String;
               SLen, DLen  : Unbounded_String;
               Dummy_DSz64 : Unbounded_String;
               Buf         : Unbounded_String;
               Use_L       : constant String := Next_Reg (Ctx.E, "ubml");
               Lt          : constant String := Next_Reg (Ctx.E, "ublt");
            begin
               Get_Array_Dim_Bounds (Ctx, Src, 1, SF, SL);
               SLen := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
               Emit_UC_Alloc_Packed_Target_Buf (Buf, DLen, Dummy_DSz64, Res);
               pragma Unreferenced (Dummy_DSz64);
               Emit_Inst (Ctx.E, Lt & " = cmp_lt_s.i64 " & To_String (SLen) & ", " & To_String (DLen));
               Emit_Inst (Ctx.E, Use_L & " = select.i64 " & Lt & ", " & To_String (SLen) & ", " & To_String (DLen));
               Emit_Packed_Bit_Copy (Ctx, To_String (Buf), "0", To_String (Src.Reg), To_String (Src.Bit_Idx_Reg), Use_L, May_Alias => False);
            end;
         elsif Is_Bool_Bit_Array (RTI) and then STI.Kind /= TK_Scalar then
            -- Composite -> Packed Bool bit-array (cd4061a): copy raw bytes directly into packed buffer + tail mask!
            declare
               Buf, NB64, DSz64 : Unbounded_String;
               SSz64            : Unbounded_String;
               Lt_B             : constant String := Next_Reg (Ctx.E, "uclb");
               Cpy_B            : constant String := Next_Reg (Ctx.E, "uccb");
            begin
               Emit_UC_Val_Bytes (Src, STI, SSz64);
               Emit_UC_Alloc_Packed_Target_Buf (Buf, NB64, DSz64, Res);
               Emit_Inst (Ctx.E, Lt_B & " = cmp_lt_s.i64 " & To_String (SSz64) & ", " & To_String (DSz64));
               Emit_Inst (Ctx.E, Cpy_B & " = select.i64 " & Lt_B & ", " & To_String (SSz64) & ", " & To_String (DSz64));
               Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (Src.Reg) & ", " & Cpy_B & ", align 1");
               Emit_Packed_Tail_Mask (Ctx, To_String (Buf), To_String (NB64));
            end;
         elsif Is_Bool_Bit_Array (STI) and then RTI.Kind /= TK_Scalar then
            -- Packed Bool bit-array -> Composite (cd4061a): copy packed bits into target bytes (preserving narrow sign-ext!)
            declare
               SF, SL     : Unbounded_String;
               NB64       : Unbounded_String;
               Is_Dyn_Tgt : constant Boolean := Is_Dyn_Arr_UC (RTI);
               DSz        : constant Natural := Max_Nat (1, RTI.Byte_Size);
               DAl        : constant Natural := Max_Nat (1, RTI.Align);
               DF, DL     : Str_Array_4;
               ND_T       : constant Natural := Max_Nat (1, Min_Nat (RTI.NDims, Max_Array_Dims));
               MaxB_R     : Unbounded_String;
               LtM        : constant String := Next_Reg (Ctx.E, "uplm");
               Lim        : constant String := Next_Reg (Ctx.E, "upli");
               Buf        : Unbounded_String;
            begin
               Get_Array_Dim_Bounds (Ctx, Src, 1, SF, SL);
               NB64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
               if Is_Dyn_Tgt then
                  declare
                     ETI_T        : constant Type_Info := Get_Type_Info (Ctx, RTI.Elem_Type);
                     Tot64, Byt64 : Unbounded_String;
                     MB           : constant String := Next_Reg (Ctx.E, "upmb");
                  begin
                     for D_I in 1 .. ND_T loop
                        Emit_Index_Bounds (Ctx, RTI.Dims (D_I).Idx_Type, DF (D_I), DL (D_I));
                     end loop;
                     Emit_Array_Byte_Size_I64 (Ctx, DF, DL, ND_T, Elem_Storage_Size (ETI_T), Tot64, Byt64, Is_Bit_Packed => RTI.Is_Bit_Packed);
                     declare
                        AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt64), 1, "up");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", " & Img (DAl), "ptr", Buf);
                        Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", 0, " & AlB & ", align " & Img (DAl));
                     end;
                     Emit_Inst (Ctx.E, MB & " = mul.i64 " & To_String (Byt64) & ", 8");
                     MaxB_R := To_Unbounded_String (MB);
                  end;
               else
                  declare
                     Stk : constant String := Next_Reg (Ctx.E, "upbf");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Stk & " = alloca [" & Img (DSz) & " x i8], align " & Img (DAl));
                     Emit_Inst (Ctx.E, "memset " & Stk & ", 0, " & Img (DSz) & ", align " & Img (DAl));
                     Buf := To_Unbounded_String (Stk);
                     MaxB_R := To_Unbounded_String (Img (DSz * 8));
                  end;
               end if;
               Emit_Inst (Ctx.E, LtM & " = cmp_lt_s.i64 " & To_String (NB64) & ", " & To_String (MaxB_R));
               Emit_Inst (Ctx.E, Lim & " = select.i64 " & LtM & ", " & To_String (NB64) & ", " & To_String (MaxB_R));
               Emit_Packed_Bit_Copy (Ctx, To_String (Buf), "0", To_String (Src.Reg), To_String (Src.Bit_Idx_Reg), Lim, May_Alias => False);
               -- Sign-extend narrow signed integer single-component record (cd4061a: 5-bit -7 -> i8 -7)
               if RTI.Kind = TK_Record and then DSz <= 8 then
                  declare
                     BR         : constant TREE := Subst_Base_Type (Ctx, Res_Type);
                     CL         : TREE := CONST_VOID;
                     Comp_Count : Natural := 0;
                     Only_CID   : TREE := CONST_VOID;

                     procedure Count_Comp (Comp_Id : TREE; Var_Decl : TREE) is
                        pragma Unreferenced (Var_Decl);
                     begin
                        Comp_Count := Comp_Count + 1;
                        Only_CID   := Comp_Id;
                     end Count_Comp;

                     procedure Scan_Comps is new Diana_Util.For_Each_Comp_Decl (Count_Comp);
                  begin
                     if not Is_Void_Tree (BR) and then KIND (BR) = DN_RECORD then
                        CL := D (SM_COMP_LIST, BR);
                     end if;
                     Scan_Comps (CL);
                     if Comp_Count = 1 then
                        declare
                           CT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Only_CID));
                           CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                        begin
                           if Is_Integer_Type (CT) and then Cg_Expr_Scalar.Scalar_Needs_Bit_Sign_Ext (Ctx, CT, CTI) then
                              declare
                                 FBits : constant Natural := CTI.Byte_Size * 8;
                                 Lv0   : constant String := Next_Reg (Ctx.E, "rslv");
                                 Lv64  : Unbounded_String;
                                 S64   : Unbounded_String;
                                 OutV  : Unbounded_String;
                              begin
                                 Emit_Inst (Ctx.E, Lv0 & " = load." & To_String (CTI.Pir_Type) & " " & To_String (Buf) & ", align " & Img (DAl));
                                 Lv64 := To_Unbounded_String (Emit_Int_Convert (Ctx, Lv0, To_String (CTI.Pir_Type), "i64"));
                                 S64  := To_Unbounded_String (Emit_Sign_Extend_Dyn_Bits_I64 (To_String (Lv64), Lim, FBits, "rs"));
                                 OutV := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (S64), "i64", To_String (CTI.Pir_Type)));
                                 Emit_Inst (Ctx.E, "store." & To_String (CTI.Pir_Type) & " " & To_String (OutV) & ", " & To_String (Buf) & ", align " & Img (DAl));
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               if Is_Dyn_Tgt then
                  Res.Kind := EK_Slice; Res.Reg := Buf;
                  Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := Res_Type;
                  Res.Align := DAl; Res.NDims := ND_T;
                  for D_I in 1 .. ND_T loop
                     Res.First_Regs (D_I) := DF (D_I);
                     Res.Last_Regs (D_I)  := DL (D_I);
                  end loop;
               else
                  Res.Kind := EK_Addr; Res.Reg := Buf;
                  Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := DAl;
               end if;
            end;
         elsif RTI.Kind /= TK_Scalar and then STI.Kind /= TK_Scalar then
            -- Composite -> Composite: handle static, dynamic constrained, and unconstrained arrays!
            if Is_Dyn_Arr_UC (RTI) or else Is_Dyn_Arr_UC (STI) then
               declare
                  SSz64 : Unbounded_String;
                  DSz64 : Unbounded_String;
                  Cp_Lt : constant String := Next_Reg (Ctx.E, "uccl");
                  Cp_Sz : constant String := Next_Reg (Ctx.E, "uccs");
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
                        DSz : constant Natural := Max_Nat (1, RTI.Byte_Size);
                        Al  : constant Natural := Max_Nat (1, RTI.Align);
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
                  Sz  : constant Natural := Max_Nat (1, Min_Nat (STI.Byte_Size, RTI.Byte_Size));
                  DSz : constant Natural := Max_Nat (1, RTI.Byte_Size);
                  Al  : constant Natural := Max_Nat (1, RTI.Align);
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
               Src_BT   : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Src.Ada_Type);
               Store_R  : Unbounded_String := Src.Reg;
               Store_PT : Unbounded_String := Src.Pir_Type;
               Src_Sz   : Natural := Max_Nat (1, STI.Byte_Size);
               Src_Al   : Natural := Max_Nat (1, STI.Align);
               STmp     : constant String := Next_Reg (Ctx.E, "ucs");
            begin
               if not Is_Void_Tree (Src_BT) then
                  Store_R  := To_Unbounded_String (Cg_Expr_Composite.Emit_Enum_Pos_To_Rep_I64 (Ctx, Src_BT, To_String (Src.Reg), To_String (Src.Pir_Type)));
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
                     DSz : constant Natural := Max_Nat (1, RTI.Byte_Size);
                     Cp  : constant Natural := Min_Nat (Src_Sz, DSz);
                     Al  : constant Natural := Max_Nat (1, RTI.Align);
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
               Res_BT  : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Res_Type);
               Has_Rep : constant Boolean := not Is_Void_Tree (Res_BT);
               Buf     : constant String := Next_Reg (Ctx.E, "ucb");
               RSz     : constant Natural := Natural (Sel_Int (Has_Rep, 8, Integer (Max_Nat (1, RTI.Byte_Size))));
               Al      : constant Natural := Natural (Sel_Int (Has_Rep, 8, Integer (Max_Nat (1, RTI.Align))));
               SSz64   : Unbounded_String;
               Cp_Lt   : constant String := Next_Reg (Ctx.E, "uccl");
               Cp_Sz   : constant String := Next_Reg (Ctx.E, "uccs");
               Out_R   : Unbounded_String;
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
                     if Cg_Expr_Composite.Enum_Rep_Has_Negative (Res_BT) then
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
                     PosR  := To_Unbounded_String (Cg_Expr_Composite.Emit_Enum_Rep_I64_To_Pos (Ctx, Res_BT, To_String (In64)));
                     Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (PosR), "i64", To_String (RTI.Pir_Type)));
                  end;
               else
                  declare
                     R : constant String := Next_Reg (Ctx.E, "uc");
                  begin
                     Emit_Inst (Ctx.E, R & " = load." & To_String (RTI.Pir_Type) & " " & Buf & ", align " & Img (Al));
                     Out_R := To_Unbounded_String (R);
                  end;
               end if;
               Res.Kind := EK_Scalar; Res.Reg := Out_R;
               Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Max_Nat (1, RTI.Align);
            end;
         elsif To_String (Src.Pir_Type) = To_String (RTI.Pir_Type)
           or else (STI.Kind = TK_Scalar and then RTI.Kind = TK_Scalar)
         then
            -- LRM 13.3 + 13.9: map enumeration SM_REP codes via canonical helpers
            declare
               Src_BT      : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Src.Ada_Type);
               Res_BT      : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Res_Type);
               Src_Has_Rep : constant Boolean := not Is_Void_Tree (Src_BT);
               Res_Has_Rep : constant Boolean := not Is_Void_Tree (Res_BT);
            begin
               if Res_Has_Rep then
                  declare
                     V64 : constant String := Cg_Expr_Scalar.Emit_Scalar_Bits_To_I64 (Ctx, Src, Src.Ada_Type, STI);
                     Fin : constant String := Cg_Expr_Scalar.Emit_I64_To_Scalar_Bits (Ctx, V64, Res_Type, RTI);
                  begin
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (Fin);
                     Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := RTI.Align;
                  end;
               else
                  declare
                     Eff_Src : Expr_Val := Src;
                     Eff_STI : Type_Info := STI;
                  begin
                     if Src_Has_Rep then
                        declare
                           RV : constant String :=
                             Cg_Expr_Composite.Emit_Enum_Pos_To_Rep_I64 (Ctx, Src_BT, To_String (Src.Reg), To_String (Src.Pir_Type));
                        begin
                           Eff_Src.Reg       := To_Unbounded_String (RV);
                           Eff_Src.Pir_Type  := To_Unbounded_String ("i64");
                           Eff_STI.Pir_Type  := To_Unbounded_String ("i64");
                           Eff_STI.Byte_Size := 8;
                           Eff_STI.Align     := 8;
                        end;
                     end if;

                     if Src_Has_Rep and then To_String (RTI.Pir_Type) /= "ptr"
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
                        declare
                           R : constant String := Next_Reg (Ctx.E, "uc");
                        begin
                           Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & To_String (Eff_Src.Reg));
                           Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type;
                        end;
                     elsif To_String (RTI.Pir_Type) = "ptr" and then To_String (Eff_Src.Pir_Type) = "i64" then
                        declare
                           R : constant String := Next_Reg (Ctx.E, "uc");
                        begin
                           Emit_Inst (Ctx.E, R & " = inttoptr.ptr " & To_String (Eff_Src.Reg));
                           Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type;
                        end;
                     elsif Eff_STI.Byte_Size /= RTI.Byte_Size
                       or else To_String (Eff_Src.Pir_Type) = "ptr"
                       or else To_String (RTI.Pir_Type) = "ptr"
                     then
                        declare
                           R   : constant String := Next_Reg (Ctx.E, "uc");
                           Buf : constant String := Next_Reg (Ctx.E, "ucb");
                           Sz  : constant Natural := Max_Nat (Eff_STI.Byte_Size, RTI.Byte_Size);
                           Al  : constant Natural := Max_Nat (Eff_STI.Align, RTI.Align);
                        begin
                           Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (Max_Nat (1, Sz)) & " x i8], align " & Img (Max_Nat (1, Al)));
                           Emit_Inst (Ctx.E, "memset " & Buf & ", 0, " & Img (Max_Nat (1, Sz)) & ", align 1");
                           Emit_Inst (Ctx.E, "store." & To_String (Eff_Src.Pir_Type) & " " & To_String (Eff_Src.Reg) & ", " & Buf & ", align " & Img (Max_Nat (1,
                              Eff_STI.Align)));
                           Emit_Inst (Ctx.E, R & " = load." & To_String (RTI.Pir_Type) & " " & Buf & ", align " & Img (Max_Nat (1, RTI.Align)));
                           Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := Max_Nat (1, RTI.Align);
                        end;
                     else
                        declare
                           R : constant String := Next_Reg (Ctx.E, "uc");
                        begin
                           Emit_Inst (Ctx.E, R & " = bitcast." & To_String (RTI.Pir_Type) & " " & To_String (Eff_Src.Reg));
                           Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := RTI.Pir_Type; Res.Ada_Type := Res_Type;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
      Handled := True;
   end Try_Emit_Unchecked_Conv;

   -- Handle instantiations of TEXT_IO.{INTEGER,FLOAT,FIXED,ENUMERATION}_IO
   function Try_Emit_Text_IO_Gen
     (Ctx   : Context;
      PUD   : TREE;
      Gen_P : TREE;
      GP_N  : String;
      Name  : String;
      Args  : RTL_Args_Array) return Boolean
   is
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
      if not ((GP_N = "INTEGER_IO" or else GP_N = "FLOAT_IO"
               or else GP_N = "FIXED_IO" or else GP_N = "ENUMERATION_IO")
              and then not Is_Void_Tree (Gen_P)
              and then KIND (Gen_P) in CLASS_SOURCE_NAME
              and then Is_Predefined_Top_Pkg (D (XD_REGION, Canonical_Def (Gen_P)), "TEXT_IO"))
      then
         return False;
      end if;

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
         -- Unified PUT to String (TO, ITEM, ...) and File ([FILE,] ITEM, ...)
         declare
            Is_Str  : constant Boolean := Is_Str_Arg (Ctx, Args (1));
            Has_F   : constant Boolean := (not Is_Str) and then Is_File_Arg (Ctx, Args (1));
            Off     : constant Natural := Natural (Sel_Int (Is_Str or else Has_F, 1, 0));
            Sfx     : constant String := A83_Strings.Sel_Str (Is_Str, "_str", "");
            Tgt_Arg : Unbounded_String;
            Dummy   : Unbounded_String;
         begin
            if Is_Str then
               declare
                  Dst        : constant Expr_Val := Emit_LValue (Ctx, Args (1));
                  DP, DF, DL : Unbounded_String;
               begin
                  Emit_Str_Ptr_Len (Ctx, Dst, DP, DF, DL);
                  pragma Unreferenced (DF);
                  Tgt_Arg := To_Unbounded_String (To_String (DP) & ", " & To_String (DL));
               end;
            else
               Tgt_Arg := To_Unbounded_String (Emit_File_Ptr_Or_Null (Ctx, Args, Has_F));
            end if;

            if GP_N = "INTEGER_IO" then
               declare
                  IV  : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
                  W32 : Unbounded_String;
               begin
                  if not Is_Str then
                     declare
                        WV : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                     begin
                        W32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32"));
                     end;
                  end if;
                  declare
                     BV  : constant Expr_Val := Emit_Expr (Ctx, Args (Sel_Int (Is_Str, 2, 3) + Off));
                     I64 : constant String := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i64",
                       Is_Unsigned => Is_Unsigned_Scalar (IV.Ada_Type, To_String (IV.Pir_Type)));
                     B32 : constant String := Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), "i32");
                  begin
                     Emit_Range_Check (Ctx, I64, "i64", Inst_T);
                     if not Is_Str then
                        Emit_Field_Check (To_String (W32));
                     end if;
                     Emit_Base_Check (B32);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_i64" & Sfx,
                       To_String (Tgt_Arg) & ", " & I64 & Sel_Str (Is_Str, "", ", " & To_String (W32)) & ", " & B32,
                       "", Dummy);
                  end;
               end;
            elsif GP_N = "FLOAT_IO" or else GP_N = "FIXED_IO" then
               declare
                  FV       : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off), Inst_T);
                  Fr32     : Unbounded_String;
                  Tail_Off : constant Natural := Natural (Sel_Int (Is_Str, Integer (Off), Integer (Off + 1)));
               begin
                  if not Is_Str then
                     declare
                        FrV : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                     begin
                        Fr32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), "i32"));
                     end;
                  end if;
                  declare
                     AfV      : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Tail_Off));
                     ExV      : constant Expr_Val := Emit_Expr (Ctx, Args (3 + Tail_Off));
                     F64      : Unbounded_String := FV.Reg;
                     Af32     : constant String := Emit_Int_Convert (Ctx, To_String (AfV.Reg), To_String (AfV.Pir_Type), "i32");
                     Ex32     : constant String := Emit_Int_Convert (Ctx, To_String (ExV.Reg), To_String (ExV.Pir_Type), "i32");
                     Fmt_Args : constant String := Sel_Str (Is_Str, "", To_String (Fr32) & ", ") & Af32 & ", " & Ex32;
                  begin
                     Emit_Range_Check (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), Inst_T);
                     if not Is_Str then
                        Emit_Field_Check (To_String (Fr32));
                     end if;
                     Emit_Field_Check (Af32);
                     Emit_Field_Check (Ex32);
                     if GP_N = "FIXED_IO" then
                        declare
                           FT     : TREE := FV.Ada_Type;
                           SmOk   : Boolean;
                           SN, SD : Integer_64;
                        begin
                           if not Is_Void_Tree (Inst_T) then
                              FT := Inst_T;
                           end if;
                           Fixed_Small_Rational (FT, SmOk, SN, SD);
                           if SmOk then
                              declare
                                 T64 : constant String := Emit_Int_Convert (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), "i64");
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_fix64" & Sfx,
                                   To_String (Tgt_Arg) & ", " & T64 & ", " &
                                   Img (Long_Integer (SN)) & ", " & Img (Long_Integer (SD)) & ", " & Fmt_Args,
                                   "", Dummy);
                              end;
                           else
                              F64 := To_Unbounded_String (Cg_Expr_Scalar.Emit_Fixed_Ticks_To_F64 (Ctx, To_String (FV.Reg), FT, "fx"));
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_f64" & Sfx,
                                To_String (Tgt_Arg) & ", " & To_String (F64) & ", " & Fmt_Args, "", Dummy);
                           end if;
                        end;
                     else
                        if To_String (FV.Pir_Type) = "f32" then
                           F64 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (FV.Reg), "f32", "f64"));
                        end if;
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_f64" & Sfx,
                          To_String (Tgt_Arg) & ", " & To_String (F64) & ", " & Fmt_Args, "", Dummy);
                     end if;
                  end;
               end;
            else
               -- ENUMERATION_IO.PUT (TO, ITEM, SET) or ([FILE,] ITEM, WIDTH, SET)
               declare
                  EV  : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
                  W32 : Unbounded_String;
               begin
                  if not Is_Str then
                     declare
                        WV : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                     begin
                        W32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32"));
                     end;
                  end if;
                  declare
                     SetV  : constant Expr_Val := Emit_Expr (Ctx, Args (Sel_Int (Is_Str, 2, 3) + Off));
                     BT    : constant TREE := Subst_Base_Type (Ctx, EV.Ada_Type);
                     PS    : Unbounded_String;
                     Cnt   : Natural;
                     Idx64 : constant String := Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), "i64", Is_Unsigned => True);
                     PA    : constant String := Next_Reg (Ctx.E, "epa");
                     PE    : constant String := Next_Reg (Ctx.E, "epe");
                     SP    : constant String := Next_Reg (Ctx.E, "esp");
                     LC    : constant String := Next_Reg (Ctx.E, "elc");
                     LC32  : constant String := Next_Reg (Ctx.E, "elc32");
                  begin
                     Emit_Range_Check (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), Inst_T);
                     if not Is_Str then
                        Emit_Field_Check (To_String (W32));
                     end if;
                     Cg_Expr_Attr.Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                     pragma Unreferenced (Cnt);
                     Emit_Inst (Ctx.E, PA & " = addr " & To_String (PS));
                     Emit_Inst (Ctx.E, PE & " = elem_ptr ptr, " & PA & ", " & Idx64);
                     Emit_Inst (Ctx.E, SP & " = load.ptr " & PE & ", align 8");
                     Emit_Inst (Ctx.E, LC & " = cmp_eq." & To_String (SetV.Pir_Type) & " " & To_String (SetV.Reg) & ", 0");
                     Emit_Inst (Ctx.E, LC32 & " = zext.i32 " & LC);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_enum" & Sfx,
                       To_String (Tgt_Arg) & ", " & SP & Sel_Str (Is_Str, "", ", " & To_String (W32)) & ", " & LC32,
                       "", Dummy);
                  end;
               end;
            end if;
         end;
         return True;
      elsif Name = "GET" then
         -- Unified GET from String (FROM, ITEM, LAST) and File ([FILE,] ITEM [, WIDTH]) (P3-6.13)
         declare
            Is_Str  : constant Boolean := Is_Str_Arg (Ctx, Args (1));
            Has_F   : constant Boolean := (not Is_Str) and then Is_File_Arg (Ctx, Args (1));
            Off     : constant Natural := Natural (Sel_Int (Is_Str or else Has_F, 1, 0));
            Sfx     : constant String := A83_Strings.Sel_Str (Is_Str, "_str", "");
            Inst_TI : constant Type_Info := Get_Type_Info (Ctx, Inst_T);
            Src_Arg : Unbounded_String;
            ItTgt   : Scalar_Target;
            LaTgt   : Scalar_Target;
            LaTmp   : Unbounded_String;

            procedure Commit_Get_Result
              (Val_R      : String;
               Val_Pir    : String;
               Check_Data : Boolean := True)
            is
            begin
               if Check_Data then
                  Emit_Inst_Range_Data_Check_RTL (Ctx, Val_R, Val_Pir, Inst_T);
               end if;
               if Is_Str then
                  declare
                     LaVal : constant String := Next_Reg (Ctx.E, "lav");
                  begin
                     Emit_Inst (Ctx.E, LaVal & " = load.i32 " & To_String (LaTmp) & ", align 4");
                     Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
                  end;
               end if;
               Emit_Store_Scalar_Target (Ctx, ItTgt, Val_R, Val_Pir, Inst_T);
            end Commit_Get_Result;

            function Emit_Get_Head_Arg return String is
            begin
               if Is_Str then
                  return To_String (Src_Arg) & ", " & To_String (LaTmp);
               else
                  declare
                     WV  : constant Expr_Val := Emit_Expr (Ctx, Args (2 + Off));
                     W32 : constant String := Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32");
                  begin
                     Emit_Field_Check (W32);
                     return To_String (Src_Arg) & ", " & W32;
                  end;
               end if;
            end Emit_Get_Head_Arg;
         begin
            if Is_Str then
               declare
                  Src        : constant Expr_Val := Emit_Expr (Ctx, Args (1));
                  SP, SF, SL : Unbounded_String;
                  LT         : constant String := Next_Reg (Ctx.E, "lat");
               begin
                  ItTgt := Resolve_Scalar_Target (Ctx, Args (2));
                  LaTgt := Resolve_Scalar_Target (Ctx, Args (3));
                  Emit_Entry_Alloca (Ctx.E, LT & " = alloca i32, align 4");
                  Emit_Str_Ptr_Len (Ctx, Src, SP, SF, SL);
                  LaTmp   := To_Unbounded_String (LT);
                  Src_Arg := To_Unbounded_String (To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL));
               end;
            else
               Src_Arg := To_Unbounded_String (Emit_File_Ptr_Or_Null (Ctx, Args, Has_F));
               ItTgt   := Resolve_Scalar_Target (Ctx, Args (1 + Off));
            end if;

            if GP_N = "INTEGER_IO" then
               declare
                  Head_Arg : constant String := Emit_Get_Head_Arg;
                  RV       : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_i64" & Sfx, Head_Arg, "i64", RV);
                  Commit_Get_Result (To_String (RV), "i64");
               end;
            elsif GP_N = "FLOAT_IO" or else GP_N = "FIXED_IO" then
               declare
                  Head_Arg : constant String := Emit_Get_Head_Arg;
                  RV       : Unbounded_String;
                  SmOk     : Boolean := False;
                  SN, SD   : Integer_64 := 1;
               begin
                  if GP_N = "FIXED_IO" then
                     Fixed_Small_Rational (Inst_T, SmOk, SN, SD);
                  end if;
                  if GP_N = "FIXED_IO" and then SmOk then
                     declare
                        MinB, MaxB : Long_Integer;
                        Cv         : Unbounded_String;
                     begin
                        Cg_Expr_Scalar.Get_Pir_Int_Bounds (To_String (Inst_TI.Pir_Type), False, MinB, MaxB);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_fix64" & Sfx,
                          Head_Arg & ", " &
                          Img (Long_Integer (SN)) & ", " & Img (Long_Integer (SD)) & ", " &
                          Img (MinB) & ", " & Img (MaxB), "i64", RV);
                        Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i64", To_String (Inst_TI.Pir_Type)));
                        Commit_Get_Result (To_String (Cv), To_String (Inst_TI.Pir_Type));
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_f64" & Sfx, Head_Arg, "f64", RV);
                     if GP_N = "FIXED_IO" then
                        Emit_Inst_Range_Data_Check_RTL (Ctx, To_String (RV), "f64", Inst_T);
                        declare
                           Cv : constant String :=
                             Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, To_String (RV), "f64", Inst_T,
                               To_String (Inst_TI.Pir_Type), Tag => "@__ada_exc_data_error");
                        begin
                           Commit_Get_Result (Cv, To_String (Inst_TI.Pir_Type), Check_Data => False);
                        end;
                     elsif To_String (Inst_TI.Pir_Type) = "f32" then
                        declare
                           F32_V : constant String := Emit_Scalar_Coerce (Ctx, To_String (RV), "f64", "f32");
                        begin
                           Commit_Get_Result (F32_V, "f32");
                        end;
                     else
                        Commit_Get_Result (To_String (RV), "f64");
                     end if;
                  end if;
               end;
            else
               declare
                  BT   : constant TREE := Subst_Base_Type (Ctx, Inst_T);
                  PS   : Unbounded_String;
                  Cnt  : Natural;
                  TA   : constant String := Next_Reg (Ctx.E, "eta");
                  RV   : Unbounded_String;
                  IsCh : constant String := A83_Strings.Sel_Str (Is_Character_Type (BT), "1", "0");
               begin
                  Cg_Expr_Attr.Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                  Emit_Inst (Ctx.E, TA & " = addr " & To_String (PS));
                  if Is_Str then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_enum_str",
                       To_String (Src_Arg) & ", " & TA & ", " & Img (Cnt) & ", " & To_String (LaTmp) & ", " & IsCh, "i32", RV);
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_enum",
                       To_String (Src_Arg) & ", " & TA & ", " & Img (Cnt) & ", " & IsCh, "i32", RV);
                  end if;
                  Commit_Get_Result (To_String (RV), "i32");
               end;
            end if;
         end;
         return True;
      end if;

      return False;
   end Try_Emit_Text_IO_Gen;

   -- Handle instantiations of SEQUENTIAL_IO and DIRECT_IO
   procedure Try_Emit_Bio_IO
     (Ctx      : Context;
      PUD      : TREE;
      Gen_P    : TREE;
      GP_N     : String;
      Name     : String;
      Args     : RTL_Args_Array;
      NArg     : Natural;
      Res_Type : TREE;
      Res      : in out Expr_Val;
      Handled  : out Boolean)
   is
      Is_Dir            : constant Boolean := GP_N = "DIRECT_IO";
      Kind_I            : constant String := A83_Strings.Sel_Str (Is_Dir, "3", "2");
      Elem_Sz           : Natural := 8;
      Bio_Elem_T        : TREE := CONST_VOID;
      Is_Uncon_Arr      : Boolean := False;
      Arr_NDims         : Natural := 1;
      Is_Dyn_Con_Arr    : Boolean := False;
      Arr_Comp_Sz       : Natural := 1;
      Dir_Fixed_Flat_Sz : Integer_64 := 0;
      Dir_Unbounded     : Boolean := False;
      DS                : constant TREE := D (SM_DECL_S, PUD);
      Common_Handled    : Boolean;

      procedure Emit_Bio_Type_Extra_Dyn_Size
        (T_In    : TREE;
         Acc_Ptr : String;
         Mult_R  : String;
         Depth   : Natural := 0)
      is
         RT_X : constant TREE := Subst_Resolve_Type (Ctx, T_In);
         TI_X : constant Type_Info := Get_Type_Info (Ctx, RT_X);
      begin
         if Is_Void_Tree (RT_X) or else Depth > 8 or else not Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, RT_X) then
            return;
         end if;
         if TI_X.Kind = TK_Constrained_Array and then TI_X.Is_Dynamic then
            declare
               ETI_X        : constant Type_Info := Get_Type_Info (Ctx, TI_X.Elem_Type);
               ESz_X        : constant Natural := Elem_Storage_Size (ETI_X);
               ND_X         : constant Natural := Max_Nat (1, Min_Nat (TI_X.NDims, Max_Array_Dims));
               Fs, Ls       : Str_Array_4;
               Tot_X, Byt_X : Unbounded_String;
               Mul_B        : constant String := Next_Reg (Ctx.E, "btmb");
               Cur_A        : constant String := Next_Reg (Ctx.E, "btca");
               New_A        : constant String := Next_Reg (Ctx.E, "btna");
            begin
               for D_I in 1 .. ND_X loop
                  Emit_Index_Bounds (Ctx, TI_X.Dims (D_I).Idx_Type, Fs (D_I), Ls (D_I));
               end loop;
               Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND_X, ESz_X, Tot_X, Byt_X, Is_Bit_Packed => TI_X.Is_Bit_Packed);
               Emit_Inst (Ctx.E, Mul_B & " = mul.i64 " & To_String (Byt_X) & ", " & Mult_R);
               Emit_Inst (Ctx.E, Cur_A & " = load.i64 " & Acc_Ptr & ", align 8");
               Emit_Inst (Ctx.E, New_A & " = add.i64 " & Cur_A & ", " & Mul_B);
               Emit_Inst (Ctx.E, "store.i64 " & New_A & ", " & Acc_Ptr & ", align 8");
               if Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, TI_X.Elem_Type) then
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
               Tot_S : Integer_64;
               St_Ok : Boolean;
            begin
               Cg_Expr_Arrays.Static_Array_Total_Elems (TI_X, Tot_S, St_Ok);
               if St_Ok and then Tot_S > 0 then
                  declare
                     Sub_M : constant String := Next_Reg (Ctx.E, "btcm");
                  begin
                     Emit_Inst (Ctx.E, Sub_M & " = mul.i64 " & Mult_R & ", " & Img (Long_Integer (Tot_S)));
                     Emit_Bio_Type_Extra_Dyn_Size (TI_X.Elem_Type, Acc_Ptr, Sub_M, Depth + 1);
                  end;
               end if;
            end;
         elsif TI_X.Kind = TK_Record then
            declare
               BT_X : constant TREE := Subst_Base_Type (Ctx, RT_X);
               CL_X : TREE := CONST_VOID;

               procedure On_Comp (Comp_Id : TREE; Var_Decl : TREE) is
                  pragma Unreferenced (Var_Decl);
               begin
                  Emit_Bio_Type_Extra_Dyn_Size (D (SM_OBJ_TYPE, Comp_Id), Acc_Ptr, Mult_R, Depth + 1);
               end On_Comp;

               procedure Walk_Comps is new Diana_Util.For_Each_Comp_Decl (On_Comp);
            begin
               if not Is_Void_Tree (BT_X) and then KIND (BT_X) = DN_RECORD then
                  CL_X := D (SM_COMP_LIST, BT_X);
               end if;
               Walk_Comps (CL_X);
            end;
         end if;
      end Emit_Bio_Type_Extra_Dyn_Size;

      function Emit_Bio_Elem_Type_Size return String is
      begin
         if Dir_Fixed_Flat_Sz > 0 then
            return Img (Long_Integer (Dir_Fixed_Flat_Sz));
         end if;
         if not Is_Dyn_Con_Arr then
            if Is_Dir and then not Is_Uncon_Arr and then Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, Bio_Elem_T) then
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
            ETI_B    : constant Type_Info := Get_Type_Info (Ctx, Bio_Elem_T);
            Fs, Ls   : Str_Array_4;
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

      procedure Emit_Dir_Flat_IO
        (Is_Write     : Boolean;
         File_Ptr     : String;
         Data_Ptr     : String;
         Size_Src_Ptr : String;
         Sz64         : String;
         Pos64        : String;
         Has_Pos      : String)
      is
         Flat_Sz : Unbounded_String;
         Stat_Sz : Natural := 0;
         Flat_B  : Unbounded_String;
         SS_Mk   : Unbounded_String;
         Used_SS : Boolean := False;
         Off_P   : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_Write, "dwof", "drof"));
         Dummy_R : Unbounded_String;
      begin
         if Dir_Fixed_Flat_Sz > 0 then
            Flat_Sz := To_Unbounded_String (Img (Long_Integer (Dir_Fixed_Flat_Sz)));
            Stat_Sz := Natural (Dir_Fixed_Flat_Sz);
         else
            declare
               AccP : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_Write, "dwsz", "drsz"));
               FSz  : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_Write, "dwfs", "drfs"));
            begin
               Emit_Entry_Alloca (Ctx.E, AccP & " = alloca i64, align 8");
               Emit_Inst (Ctx.E, "store.i64 " & Sz64 & ", " & AccP & ", align 8");
               Cg_Expr_Composite.Emit_Bio_Flat_Dyn_Size (Ctx, Size_Src_Ptr, Bio_Elem_T, AccP);
               Emit_Inst (Ctx.E, FSz & " = load.i64 " & AccP & ", align 8");
               Flat_Sz := To_Unbounded_String (FSz);
            end;
         end if;
         Cg_Expr_Alloc.Emit_Temp_Buffer_Begin (Ctx, To_String (Flat_Sz), 8, Stat_Sz, Flat_B, SS_Mk, Used_SS);
         if Is_Write then
            if Dir_Fixed_Flat_Sz > 0 then
               Emit_Inst (Ctx.E, "memset " & To_String (Flat_B) & ", 0, " & To_String (Flat_Sz) & ", align 1");
            end if;
            Emit_Inst (Ctx.E, "memcpy " & To_String (Flat_B) & ", " & Data_Ptr & ", " & Sz64 & ", align 1");
            Emit_Entry_Alloca (Ctx.E, Off_P & " = alloca i64, align 8");
            Emit_Inst (Ctx.E, "store.i64 " & Sz64 & ", " & Off_P & ", align 8");
            Cg_Expr_Composite.Emit_Bio_Flat_Dyn_Transfer (Ctx, Data_Ptr, Bio_Elem_T, To_String (Flat_B), Off_P, Is_Pack => True);
            Emit_Call_Or_Invoke (Ctx, "@__ada_dir_write",
              File_Ptr & ", " & To_String (Flat_B) & ", " & To_String (Flat_Sz) & ", " & Pos64 & ", " & Has_Pos, "", Dummy_R);
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_dir_read",
              File_Ptr & ", " & To_String (Flat_B) & ", " & To_String (Flat_Sz) & ", " & Pos64 & ", " & Has_Pos, "", Dummy_R);
            Emit_Inst (Ctx.E, "memcpy " & Data_Ptr & ", " & To_String (Flat_B) & ", " & Sz64 & ", align 1");
            Emit_Entry_Alloca (Ctx.E, Off_P & " = alloca i64, align 8");
            Emit_Inst (Ctx.E, "store.i64 " & Sz64 & ", " & Off_P & ", align 8");
            Cg_Expr_Composite.Emit_Bio_Flat_Dyn_Transfer (Ctx, Data_Ptr, Bio_Elem_T, To_String (Flat_B), Off_P, Is_Pack => False);
         end if;
         Cg_Expr_Alloc.Emit_Temp_Buffer_End (Ctx, To_String (SS_Mk), Used_SS);
      end Emit_Dir_Flat_IO;

      function Emit_Bio_Pack_Dim_Lens (Arr_V : Expr_Val) return String is
         LensP : constant String := Next_Reg (Ctx.E, "blns");
      begin
         Emit_Entry_Alloca (Ctx.E, LensP & " = alloca [" & Img (Arr_NDims) & " x i64], align 8");
         for D_I in 1 .. Arr_NDims loop
            declare
               F_D, L_D : Unbounded_String;
               DL64     : Unbounded_String;
               EP_L     : constant String := Next_Reg (Ctx.E, "blep");
            begin
               Get_Array_Dim_Bounds (Ctx, Arr_V, D_I, F_D, L_D);
               DL64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F_D), To_String (L_D)));
               Emit_Inst (Ctx.E, EP_L & " = elem_ptr i64, " & LensP & ", " & Img (D_I - 1));
               Emit_Inst (Ctx.E, "store.i64 " & To_String (DL64) & ", " & EP_L & ", align 8");
            end;
         end loop;
         return LensP;
      end Emit_Bio_Pack_Dim_Lens;
   begin
      Handled := False;
      if not ((GP_N = "SEQUENTIAL_IO" or else GP_N = "DIRECT_IO")
              and then not Is_Void_Tree (Gen_P)
              and then Is_Predefined_Top_Decl (Gen_P))
      then
         return;
      end if;

      -- Extract ELEMENT_TYPE byte size from instantiation SM_DECL_S
      if not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS)) then
         declare
            D1 : constant TREE := HEAD (LIST (DS));
         begin
            if KIND (D1) = DN_SUBTYPE_DECL then
               declare
                  ET  : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (AS_SOURCE_NAME, D1)));
                  RT  : constant TREE := Subst_Resolve_Type (Ctx, ET);
                  ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               begin
                  Elem_Sz := Max_Nat (1, ETI.Byte_Size);
                  if ETI.Kind = TK_Constrained_Array and then not ETI.Is_Dynamic then
                     declare
                        Tot_E : Integer_64;
                        St_Ok : Boolean;
                     begin
                        Cg_Expr_Arrays.Static_Array_Total_Elems (ETI, Tot_E, St_Ok);
                        if St_Ok and then Tot_E = 0 then
                           Elem_Sz := 0;
                        end if;
                     end;
                  end if;
                  Bio_Elem_T := ET;
                  if not Is_Void_Tree (RT) and then KIND (RT) = DN_ARRAY then
                     Is_Uncon_Arr := True;
                     Arr_NDims := Max_Nat (1, Min_Nat (ETI.NDims, Max_Array_Dims));
                     declare
                        CT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_COMP_TYPE, RT));
                        CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                     begin
                        Arr_Comp_Sz := Elem_Storage_Size (CTI);
                     end;
                  elsif ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
                     Is_Dyn_Con_Arr := True;
                     Arr_NDims := Max_Nat (1, Min_Nat (ETI.NDims, Max_Array_Dims));
                     declare
                        CTI : constant Type_Info := Get_Type_Info (Ctx, ETI.Elem_Type);
                     begin
                        Arr_Comp_Sz := Elem_Storage_Size (CTI);
                     end;
                  end if;
                  if Is_Dir and then not Is_Uncon_Arr and then not Is_Dyn_Con_Arr
                    and then ETI.Kind /= TK_Scalar
                    and then Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, ET)
                  then
                     declare
                        Max_Ext : Integer_64;
                        St_Max  : Boolean;
                        Unb_Max : Boolean;
                     begin
                        Cg_Expr_Composite.Compute_Bio_Flat_Max_Extra (Ctx, ET, Max_Ext, St_Max, Unb_Max);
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

      if Name = "CREATE" or else Name = "OPEN" then
         if Is_Dir and then (Is_Uncon_Arr or else Dir_Unbounded) then
            -- LRM 14.2.4 / AI-00037: Direct_IO with unconstrained array or unbounded dynamic record is unsupported
            Add_Global_Decl (Ctx.E, "@__ada_exc_use_error", "extern @__ada_exc_use_error = global i8, align 1");
            Emit_Always_Raise (Ctx, "@__ada_exc_use_error");
         else
            declare
               FLV     : constant Expr_Val := Emit_LValue (Ctx, Args (1));
               MV      : constant Expr_Val := Emit_Expr (Ctx, Args (2));
               M32     : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32");
               NV      : constant Expr_Val := Emit_Expr (Ctx, Args (3));
               FoV     : constant Expr_Val := Emit_Expr (Ctx, Args (4));
               NP, NF, NL, FoP, FoF, FoL : Unbounded_String;
               ESz_Arg : constant String := Emit_Bio_Elem_Type_Size;
               Fn      : constant String := A83_Strings.Sel_Str (Name = "CREATE", "@__ada_bio_create", "@__ada_bio_open");
               Dummy   : Unbounded_String;
            begin
               Emit_Str_Ptr_Len (Ctx, NV, NP, NF, NL);
               Emit_Str_Ptr_Len (Ctx, FoV, FoP, FoF, FoL);
               pragma Unreferenced (NF, FoF);
               Emit_Call_Or_Invoke (Ctx, Fn,
                 To_String (FLV.Reg) & ", " & Kind_I & ", " & M32 & ", " &
                 To_String (NP) & ", " & To_String (NL) & ", " & To_String (FoP) & ", " & To_String (FoL) & ", " & ESz_Arg, "", Dummy);
            end;
         end if;
         Handled := True;
         return;
      end if;
      Try_Emit_Common_File_Op (Ctx, Name, Args, NArg, Res_Type, Res, Common_Handled);
      if Common_Handled then
         Handled := True;
         return;
      elsif Name = "END_OF_FILE" then
         declare
            FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            Fn  : constant String := A83_Strings.Sel_Str (Is_Dir, "@__ada_dir_eof", "@__ada_seq_eof");
            RV  : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "i8", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i8");
            Res.Ada_Type := Res_Type; Res.Align := 1;
         end;
         Handled := True;
         return;
      elsif Name = "READ" then
         declare
            FLV           : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            BTI           : constant Type_Info := Get_Type_Info (Ctx, Bio_Elem_T);
            Is_Scalar_Bio : constant Boolean := (not Is_Uncon_Arr) and then BTI.Kind = TK_Scalar;
            ItTgt         : Scalar_Target;
            ItLV          : Expr_Val;
            Read_Ptr      : Unbounded_String;
            Sz64          : Unbounded_String;
            Need_Comp_Tmp : Boolean := False;
            Has_Rep_Conv  : Boolean := False;
            Conv_Target_T : TREE := CONST_VOID;
            Dummy         : Unbounded_String;
         begin
            if Is_Scalar_Bio then
               ItTgt := Resolve_Scalar_Target (Ctx, Args (2));
               declare
                  Tmp : constant String := Next_Reg (Ctx.E, "bior");
               begin
                  Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (BTI.Pir_Type) & ", align " & Img (Max_Nat (1, BTI.Align)));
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
                        Inner_T : constant TREE := Safe_Exp_Type (Ctx, Inner_E);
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
                     Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca [" & Img (Elem_Sz) & " x i8], align " & Img (Max_Nat (1, BTI.Align)));
                     Read_Ptr := To_Unbounded_String (Tmp);
                     Need_Comp_Tmp := True;
                  end;
               else
                  Read_Ptr := ItLV.Reg;
               end if;
               -- P3-6.12: Check target constrained array length matches Bio_Elem_T
               if BTI.Kind = TK_Constrained_Array and then not Is_Uncon_Arr then
                  Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Bio_Elem_T, BTI, ItLV);
               end if;
            end if;
            if Is_Dir then
               declare
                  Fr64   : Unbounded_String := To_Unbounded_String ("0");
                  HasPos : constant String := A83_Strings.Sel_Str (NArg = 3, "1", "0");
               begin
                  if NArg = 3 then
                     declare
                        FrV : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                     begin
                        Fr64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), "i64"));
                     end;
                  end if;
                  if not Is_Uncon_Arr and then not Is_Dyn_Con_Arr and then not Is_Scalar_Bio
                    and then Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, Bio_Elem_T)
                  then
                     Emit_Dir_Flat_IO
                       (Is_Write     => False,
                        File_Ptr     => To_String (FLV.Reg),
                        Data_Ptr     => To_String (Read_Ptr),
                        Size_Src_Ptr => To_String (ItLV.Reg),
                        Sz64         => To_String (Sz64),
                        Pos64        => To_String (Fr64),
                        Has_Pos      => HasPos);
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_dir_read",
                       To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & To_String (Sz64) & ", " & To_String (Fr64) & ", " & HasPos, "", Dummy);
                  end if;
               end;
            elsif Is_Uncon_Arr and then Arr_NDims > 1 then
               -- P3-6.18: Frame all NDims lengths for multi-D unconstrained arrays!
               Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read_framed_nd",
                 To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & Img (Arr_NDims) & ", " & Emit_Bio_Pack_Dim_Lens (ItLV) & ", " & To_String (Sz64), "",
                    Dummy);
            elsif Is_Uncon_Arr then
               Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read_framed",
                 To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & To_String (Sz64), "", Dummy);
            else
               Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read",
                 To_String (FLV.Reg) & ", " & To_String (Read_Ptr) & ", " & To_String (Sz64), "", Dummy);
               if not Is_Scalar_Bio and then not Is_Dyn_Con_Arr and then Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, Bio_Elem_T) then
                  Cg_Expr_Composite.Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, To_String (FLV.Reg), To_String (Read_Ptr), Bio_Elem_T, Is_Write => False);
               end if;
            end if;
            if Is_Scalar_Bio then
               declare
                  RV : constant String := Next_Reg (Ctx.E, "biov");
               begin
                  Emit_Inst (Ctx.E, RV & " = load." & To_String (BTI.Pir_Type) & " " & To_String (Read_Ptr) & ", align " & Img (Max_Nat (1, BTI.Align)));
                  -- P3-6.11: ELEMENT_TYPE violation raises DATA_ERROR (LRM 14.2.2(6), 14.2.4(7))
                  Emit_Inst_Range_Data_Check_RTL (Ctx, RV, To_String (BTI.Pir_Type), Bio_Elem_T);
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
                     IT_Sz  : constant Natural := Max_Nat (1, IT_TI.Byte_Size);
                     Conv_T : constant String := Next_Reg (Ctx.E, "biorv");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Conv_T & " = alloca [" & Img (IT_Sz) & " x i8], align " & Img (Max_Nat (1, IT_TI.Align)));
                     Cg_Expr_Composite.Emit_Record_Rep_Copy_Into (Ctx, Conv_T, ItLV.Ada_Type, To_String (Read_Ptr), Bio_Elem_T);
                     Emit_Discriminant_Check (Ctx, Conv_T, ItLV.Ada_Type, Is_Access => False);
                     Emit_Inst (Ctx.E, "memcpy " & To_String (ItLV.Reg) & ", " & Conv_T & ", " & Img (IT_Sz) & ", align 1");
                  end;
               else
                  -- Check all conversion targets and inner variable subtype on non-rep record view conversions (P6-W3.7)
                  declare
                     Walk_R : TREE := Args (2);
                  begin
                     while not Is_Void_Tree (Walk_R) and then (KIND (Walk_R) = DN_CONVERSION or else KIND (Walk_R) = DN_PARENTHESIZED) loop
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
         Handled := True;
         return;
      elsif Name = "WRITE" then
         declare
            FLV   : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            BTI   : constant Type_Info := Get_Type_Info (Ctx, Bio_Elem_T);
            ItV   : constant Expr_Val := Emit_Expr (Ctx, Args (2), Bio_Elem_T);
            Sz64  : constant String := Emit_Bio_Item_Size (ItV);
            ItP   : Unbounded_String := ItV.Reg;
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
                  Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (BTI.Pir_Type) & ", align " & Img (Max_Nat (1, BTI.Align)));
                  Emit_Inst (Ctx.E, "store." & To_String (BTI.Pir_Type) & " " & VR & ", " & Tmp & ", align " & Img (Max_Nat (1, BTI.Align)));
                  ItP := To_Unbounded_String (Tmp);
               end;
            elsif BTI.Kind = TK_Record then
               Emit_Discriminant_Check (Ctx, To_String (ItV.Reg), Bio_Elem_T, Is_Access => False);
            elsif BTI.Kind = TK_Constrained_Array and then not Is_Uncon_Arr then
               Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Bio_Elem_T, BTI, ItV);
            end if;
            if Is_Dir then
               declare
                  To64   : Unbounded_String := To_Unbounded_String ("0");
                  HasPos : constant String := A83_Strings.Sel_Str (NArg = 3, "1", "0");
               begin
                  if NArg = 3 then
                     declare
                        ToV : constant Expr_Val := Emit_Expr (Ctx, Args (3));
                     begin
                        To64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (ToV.Reg), To_String (ToV.Pir_Type), "i64"));
                     end;
                  end if;
                  if not Is_Uncon_Arr and then not Is_Dyn_Con_Arr and then BTI.Kind /= TK_Scalar
                    and then Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, Bio_Elem_T)
                  then
                     Emit_Dir_Flat_IO
                       (Is_Write     => True,
                        File_Ptr     => To_String (FLV.Reg),
                        Data_Ptr     => To_String (ItP),
                        Size_Src_Ptr => To_String (ItP),
                        Sz64         => Sz64,
                        Pos64        => To_String (To64),
                        Has_Pos      => HasPos);
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_dir_write",
                       To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Sz64 & ", " & To_String (To64) & ", " & HasPos, "", Dummy);
                  end if;
               end;
            elsif Is_Uncon_Arr and then Arr_NDims > 1 then
               Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write_framed_nd",
                 To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Img (Arr_NDims) & ", " & Emit_Bio_Pack_Dim_Lens (ItV) & ", " & Sz64, "", Dummy);
            elsif Is_Uncon_Arr then
               Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write_framed",
                 To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Sz64, "", Dummy);
            else
               Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write",
                 To_String (FLV.Reg) & ", " & To_String (ItP) & ", " & Sz64, "", Dummy);
               if BTI.Kind /= TK_Scalar and then not Is_Dyn_Con_Arr and then Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, Bio_Elem_T) then
                  Cg_Expr_Composite.Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, To_String (FLV.Reg), To_String (ItP), Bio_Elem_T, Is_Write => True);
               end if;
            end if;
         end;
         Handled := True;
         return;
      elsif Name = "SET_INDEX" then
         declare
            FLV   : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            ToV   : constant Expr_Val := Emit_Expr (Ctx, Args (2));
            To64  : constant String := Emit_Int_Convert (Ctx, To_String (ToV.Reg), To_String (ToV.Pir_Type), "i64");
            Dummy : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, "@__ada_dir_set_index", To_String (FLV.Reg) & ", " & To64, "", Dummy);
         end;
         Handled := True;
         return;
      elsif Name = "INDEX" or else Name = "SIZE" then
         declare
            FLV : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            Fn  : constant String := A83_Strings.Sel_Str (Name = "INDEX", "@__ada_dir_index", "@__ada_dir_size");
            RV  : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "i32", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i32");
            Res.Ada_Type := Res_Type; Res.Align := 4;
         end;
         Handled := True;
         return;
      end if;
   end Try_Emit_Bio_IO;

   -- Handle predefined LOW_LEVEL_IO subprograms
   function Try_Emit_Low_Level_IO
     (Ctx      : Context;
      Pkg_Node : TREE;
      Name     : String;
      Args     : RTL_Args_Array) return Boolean
   is
   begin
      if not Is_Predefined_Top_Pkg (Pkg_Node, "LOW_LEVEL_IO") then
         return False;
      end if;
      if Name = "SEND_CONTROL" or else Name = "RECEIVE_CONTROL" then
         declare
            DevV   : constant Expr_Val := Emit_Expr (Ctx, Args (1));
            Dev32  : constant String := Emit_Int_Convert (Ctx, To_String (DevV.Reg), To_String (DevV.Pir_Type), "i32");
            Fn     : constant String := A83_Strings.Sel_Str (Name = "SEND_CONTROL", "@__ada_llio_send", "@__ada_llio_recv");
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
                  Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (DTI_LL.Pir_Type) & ", align " & Img (Max_Nat (1, DTI_LL.Align)));
                  Emit_Inst (Ctx.E, "store." & To_String (DTI_LL.Pir_Type) & " " & Init_V & ", " & Tmp & ", align " & Img (Max_Nat (1, DTI_LL.Align)));
                  Emit_Call_Or_Invoke (Ctx, Fn, Dev32 & ", " & Tmp, "", Dummy, Nounwind => True);
                  Emit_Inst (Ctx.E, Val & " = load." & To_String (DTI_LL.Pir_Type) & " " & Tmp & ", align " & Img (Max_Nat (1, DTI_LL.Align)));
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
         return True;
      end if;
      return False;
   end Try_Emit_Low_Level_IO;

   -- Handle predefined TEXT_IO core subprograms
   procedure Try_Emit_Text_IO_Core
     (Ctx      : Context;
      Pkg_Node : TREE;
      Name     : String;
      Args     : RTL_Args_Array;
      NArg     : Natural;
      Res_Type : TREE;
      Res      : in out Expr_Val;
      Handled  : out Boolean)
   is
      Common_Handled : Boolean;
   begin
      Handled := False;
      if not Is_Predefined_Top_Pkg (Pkg_Node, "TEXT_IO") then
         return;
      end if;

      if Name = "CREATE" or else Name = "OPEN" then
         declare
            FLV   : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            MV    : constant Expr_Val := Emit_Expr (Ctx, Args (2));
            M32   : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32");
            NV    : constant Expr_Val := Emit_Expr (Ctx, Args (3));
            FoV   : constant Expr_Val := Emit_Expr (Ctx, Args (4));
            NP, NF, NL, FoP, FoF, FoL : Unbounded_String;
            Fn    : constant String := A83_Strings.Sel_Str (Name = "CREATE", "@__ada_tio_create", "@__ada_tio_open");
            Dummy : Unbounded_String;
         begin
            Emit_Str_Ptr_Len (Ctx, NV, NP, NF, NL);
            Emit_Str_Ptr_Len (Ctx, FoV, FoP, FoF, FoL);
            pragma Unreferenced (NF, FoF);
            Emit_Call_Or_Invoke (Ctx, Fn,
              To_String (FLV.Reg) & ", " & M32 & ", " &
              To_String (NP) & ", " & To_String (NL) & ", " &
              To_String (FoP) & ", " & To_String (FoL), "", Dummy);
         end;
         Handled := True;
         return;
      end if;
      Try_Emit_Common_File_Op (Ctx, Name, Args, NArg, Res_Type, Res, Common_Handled);
      if Common_Handled then
         Handled := True;
         return;
      elsif Name = "SET_INPUT" or else Name = "SET_OUTPUT" then
         declare
            FLV   : constant Expr_Val := Emit_LValue (Ctx, Args (1));
            Fn    : constant String := A83_Strings.Sel_Str (Name = "SET_INPUT", "@__ada_tio_set_input", "@__ada_tio_set_output");
            Dummy : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, To_String (FLV.Reg), "", Dummy);
         end;
         Handled := True;
      elsif Name = "STANDARD_OUTPUT" or else Name = "CURRENT_OUTPUT"
        or else Name = "STANDARD_INPUT" or else Name = "CURRENT_INPUT"
      then
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
            Tmp : constant String := Next_Reg (Ctx.E, "ft");
            FP  : constant String := Next_Reg (Ctx.E, "ftf");
            Fn  : constant String :=
              Sel_Str (Name = "STANDARD_INPUT", "@__ada_tio_standard_input",
              Sel_Str (Name = "STANDARD_OUTPUT", "@__ada_tio_standard_output",
              Sel_Str (Name = "CURRENT_INPUT", "@__ada_tio_current_input",
                       "@__ada_tio_current_output")));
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
         Handled := True;
      elsif Name = "SET_LINE_LENGTH" or else Name = "SET_PAGE_LENGTH"
        or else Name = "SET_COL" or else Name = "SET_LINE"
        or else Name = "NEW_LINE" or else Name = "SKIP_LINE"
      then
         declare
            Has_F : constant Boolean := (NArg = 2);
            Off   : constant Natural := Natural (Sel_Int (Has_F, 1, 0));
            FP    : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, Has_F);
            V     : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
            V32   : constant String := Emit_Int_Convert (Ctx, To_String (V.Reg), To_String (V.Pir_Type), "i32");
            Fn    : constant String :=
              Sel_Str (Name = "SET_LINE_LENGTH", "@__ada_tio_set_line_length",
              Sel_Str (Name = "SET_PAGE_LENGTH", "@__ada_tio_set_page_length",
              Sel_Str (Name = "SET_COL", "@__ada_tio_set_col",
              Sel_Str (Name = "SET_LINE", "@__ada_tio_set_line",
              Sel_Str (Name = "NEW_LINE", "@__ada_tio_new_line",
                       "@__ada_tio_skip_line")))));
            Dummy : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, FP & ", " & V32, "", Dummy);
         end;
         Handled := True;
      elsif Name = "NEW_PAGE" or else Name = "SKIP_PAGE" then
         declare
            FP    : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, NArg = 1);
            Fn    : constant String := A83_Strings.Sel_Str (Name = "NEW_PAGE", "@__ada_tio_new_page", "@__ada_tio_skip_page");
            Dummy : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, FP, "", Dummy);
         end;
         Handled := True;
      elsif Name = "LINE_LENGTH" or else Name = "PAGE_LENGTH"
        or else Name = "COL" or else Name = "LINE" or else Name = "PAGE"
      then
         declare
            FP : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, NArg = 1);
            Fn : constant String :=
              Sel_Str (Name = "LINE_LENGTH", "@__ada_tio_line_length",
              Sel_Str (Name = "PAGE_LENGTH", "@__ada_tio_page_length",
              Sel_Str (Name = "COL", "@__ada_tio_col",
              Sel_Str (Name = "LINE", "@__ada_tio_line",
                       "@__ada_tio_page"))));
            RV : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, FP, "i32", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i32");
            Res.Ada_Type := Res_Type; Res.Align := 4;
         end;
         Handled := True;
      elsif Name = "END_OF_LINE" or else Name = "END_OF_PAGE" or else Name = "END_OF_FILE" then
         declare
            FP : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, NArg = 1);
            Fn : constant String :=
              Sel_Str (Name = "END_OF_LINE", "@__ada_tio_end_of_line",
              Sel_Str (Name = "END_OF_PAGE", "@__ada_tio_end_of_page",
                       "@__ada_tio_end_of_file"));
            RV : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, FP, "i8", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i8");
            Res.Ada_Type := Res_Type; Res.Align := 1;
         end;
         Handled := True;
      elsif Name = "PUT" or else Name = "PUT_LINE" then
         declare
            Has_F : constant Boolean := (NArg = 2);
            Off   : constant Natural := Natural (Sel_Int (Has_F, 1, 0));
            FP    : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, Has_F);
            V     : constant Expr_Val := Emit_Expr (Ctx, Args (1 + Off));
            Dummy : Unbounded_String;
         begin
            if Is_Character_Type (V.Ada_Type) then
               Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_char", FP & ", " & To_String (V.Reg), "", Dummy);
            else
               declare
                  SP, SF, SL : Unbounded_String;
                  Fn : constant String := A83_Strings.Sel_Str (Name = "PUT_LINE", "@__ada_tio_put_line", "@__ada_tio_put_str");
               begin
                  Emit_Str_Ptr_Len (Ctx, V, SP, SF, SL);
                  pragma Unreferenced (SF);
                  Emit_Call_Or_Invoke (Ctx, Fn, FP & ", " & To_String (SP) & ", " & To_String (SL), "", Dummy);
               end;
            end if;
         end;
         Handled := True;
      elsif Name = "GET" then
         declare
            Has_F : constant Boolean := (NArg = 2);
            Off   : constant Natural := Natural (Sel_Int (Has_F, 1, 0));
            FP    : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, Has_F);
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
                  LV         : constant Expr_Val := Emit_LValue (Ctx, Args (1 + Off));
                  SP, SF, SL : Unbounded_String;
               begin
                  Emit_Str_Ptr_Len (Ctx, LV, SP, SF, SL);
                  pragma Unreferenced (SF);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_str", FP & ", " & To_String (SP) & ", " & To_String (SL), "", Dummy);
               end;
            end if;
         end;
         Handled := True;
      elsif Name = "GET_LINE" then
         declare
            Has_F      : constant Boolean := (NArg = 3);
            Off        : constant Natural := Natural (Sel_Int (Has_F, 1, 0));
            FP         : constant String := Emit_File_Ptr_Or_Null (Ctx, Args, Has_F);
            SLV        : constant Expr_Val := Emit_LValue (Ctx, Args (1 + Off));
            -- P3-6.13 & P3-6.14: Write LAST to temp i32 then store via Emit_Store_Scalar_Target (subtype check + view conv + bitfield!)
            LaTgt      : constant Scalar_Target := Resolve_Scalar_Target (Ctx, Args (2 + Off));
            LaTmp      : constant String := Next_Reg (Ctx.E, "gllt");
            LaVal      : constant String := Next_Reg (Ctx.E, "gllv");
            SP, SF, SL : Unbounded_String;
            Dummy      : Unbounded_String;
         begin
            Emit_Entry_Alloca (Ctx.E, LaTmp & " = alloca i32, align 4");
            Emit_Str_Ptr_Len (Ctx, SLV, SP, SF, SL);
            Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_line",
              FP & ", " & To_String (SP) & ", " & To_String (SF) & ", " & To_String (SL) & ", " & LaTmp, "", Dummy);
            Emit_Inst (Ctx.E, LaVal & " = load.i32 " & LaTmp & ", align 4");
            Emit_Store_Scalar_Target (Ctx, LaTgt, LaVal, "i32", CONST_VOID);
         end;
         Handled := True;
      end if;
   end Try_Emit_Text_IO_Core;

   -- Handle predefined CALENDAR subprograms
   procedure Try_Emit_Calendar
     (Ctx      : Context;
      Pkg_Node : TREE;
      Name     : String;
      Args     : RTL_Args_Array;
      Res_Type : TREE;
      Res      : in out Expr_Val;
      Handled  : out Boolean)
   is
      function Emit_Cal_Dur_To_Ns
        (Dur_Reg : String;
         Dur_PT  : String;
         Lo_Ns   : String;
         Hi_Ns   : String;
         Pfx     : String) return String
      is
      begin
         if Dur_PT = "f32" or else Dur_PT = "f64" then
            declare
               F64   : constant String := Emit_Scalar_Coerce (Ctx, Dur_Reg, Dur_PT, "f64");
               Sc    : constant String := Next_Reg (Ctx.E, Pfx);
               Chk   : constant String := A83_Strings.Sel_Str (Ctx.Enable_Checks, "1", "0");
               Dur_R : Unbounded_String;
            begin
               Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", 1.0E+9");
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                 Sc & ", " & Lo_Ns & ", " & Hi_Ns & ", " & Chk, "i64", Dur_R);
               return To_String (Dur_R);
            end;
         else
            declare
               Dur_R : constant String := Emit_Int_Convert (Ctx, Dur_Reg, Dur_PT, "i64");
            begin
               if Ctx.Enable_Checks then
                  Emit_I64_Bounds_Check (Ctx, Dur_R, Lo_Ns, Hi_Ns);
               end if;
               return Dur_R;
            end;
         end if;
      end Emit_Cal_Dur_To_Ns;
   begin
      Handled := False;
      if not Is_Predefined_Top_Pkg (Pkg_Node, "CALENDAR") then
         return;
      end if;

      if Name = "CLOCK" then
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
         Handled := True;
      elsif Name = "YEAR" or else Name = "MONTH" or else Name = "DAY" then
         declare
            TV : constant Expr_Val := Emit_Expr (Ctx, Args (1));
            Fn : constant String :=
              Sel_Str (Name = "YEAR", "@__ada_cal_year",
              Sel_Str (Name = "MONTH", "@__ada_cal_month",
                       "@__ada_cal_day"));
            RV : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, Fn, To_String (TV.Reg), "i32", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i32");
            Res.Ada_Type := Res_Type; Res.Align := 4;
         end;
         Handled := True;
      elsif Name = "SECONDS" then
         declare
            TV : constant Expr_Val := Emit_Expr (Ctx, Args (1));
            RV : Unbounded_String;
         begin
            Emit_Call_Or_Invoke (Ctx, "@__ada_cal_seconds", To_String (TV.Reg), "i64", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i64");
            Res.Ada_Type := Res_Type; Res.Align := 8;
         end;
         Handled := True;
      elsif Name = "TIME_OF" then
         declare
            YV  : constant Expr_Val := Emit_Expr (Ctx, Args (1));
            MV  : constant Expr_Val := Emit_Expr (Ctx, Args (2));
            DV  : constant Expr_Val := Emit_Expr (Ctx, Args (3));
            SV  : constant Expr_Val := Emit_Expr (Ctx, Args (4));
            Y64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (YV.Reg), To_String (YV.Pir_Type), YV.Ada_Type);
            M64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), MV.Ada_Type);
            D64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (DV.Reg), To_String (DV.Pir_Type), DV.Ada_Type);
            Y32 : constant String := Emit_Int_Convert (Ctx, Y64, "i64", "i32");
            M32 : constant String := Emit_Int_Convert (Ctx, M64, "i64", "i32");
            D32 : constant String := Emit_Int_Convert (Ctx, D64, "i64", "i32");
            S64 : Unbounded_String;
            RV  : Unbounded_String;
         begin
            -- Subtype range checks for YEAR_NUMBER (1901..2099), MONTH_NUMBER (1..12),
            -- DAY_NUMBER (1..31), DAY_DURATION (0.0..86400.0) in canonical i64 before narrowing (LRM 9.6)
            if Ctx.Enable_Checks then
               Emit_I64_Bounds_Check (Ctx, Y64, "1901", "2099");
               Emit_I64_Bounds_Check (Ctx, M64, "1", "12");
               Emit_I64_Bounds_Check (Ctx, D64, "1", "31");
            end if;
            S64 := To_Unbounded_String
              (Emit_Cal_Dur_To_Ns (To_String (SV.Reg), To_String (SV.Pir_Type), "0", "86400000000000", "cts"));
            Emit_Call_Or_Invoke (Ctx, "@__ada_cal_time_of", Y32 & ", " & M32 & ", " & D32 & ", " & To_String (S64), "i64", RV);
            Res.Kind := EK_Scalar; Res.Reg := RV;
            Res.Pir_Type := To_Unbounded_String ("i64");
            Res.Ada_Type := Res_Type; Res.Align := 8;
         end;
         Handled := True;
      elsif Name = "SPLIT" then
         declare
            TV    : constant Expr_Val := Emit_Expr (Ctx, Args (1));
            YT    : constant String := Next_Reg (Ctx.E, "csy");
            MT    : constant String := Next_Reg (Ctx.E, "csm");
            DT    : constant String := Next_Reg (Ctx.E, "csd");
            ST    : constant String := Next_Reg (Ctx.E, "css");
            YV    : constant String := Next_Reg (Ctx.E, "csyv");
            MV    : constant String := Next_Reg (Ctx.E, "csmv");
            DV    : constant String := Next_Reg (Ctx.E, "csdv");
            SV    : constant String := Next_Reg (Ctx.E, "cssv");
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
         Handled := True;
      elsif Name = """-""" or else Name = """+""" or else Name = """<"""
        or else Name = """<=""" or else Name = """>""" or else Name = """>="""
      then
         declare
            L     : constant Expr_Val := Emit_Expr (Ctx, Args (1));
            R_V   : constant Expr_Val := Emit_Expr (Ctx, Args (2));
            Out_R : Unbounded_String;
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := Res_Type;
            if Name = """-""" then
               if Is_Fixed_Type (Res_Type) then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cal_sub_time",
                    To_String (L.Reg) & ", " & To_String (R_V.Reg), "i64", Out_R);
               else
                  declare
                     Dur_R : constant String :=
                       Emit_Cal_Dur_To_Ns (To_String (R_V.Reg), To_String (R_V.Pir_Type), "-86400000000000", "86400000000000", "cds");
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_cal_sub_dur",
                       To_String (L.Reg) & ", " & Dur_R, "i64", Out_R);
                  end;
               end if;
               Res.Pir_Type := To_Unbounded_String ("i64");
            elsif Name = """+""" then
               declare
                  LPT      : constant String := To_String (L.Pir_Type);
                  RPT      : constant String := To_String (R_V.Pir_Type);
                  L_Is_Dur : constant Boolean := Is_Fixed_Type (L.Ada_Type) or else LPT = "f32" or else LPT = "f64";
                  Time_Reg : constant String := Sel_Str (L_Is_Dur, To_String (R_V.Reg), To_String (L.Reg));
                  Dur_Raw  : constant String := Sel_Str (L_Is_Dur, To_String (L.Reg), To_String (R_V.Reg));
                  Dur_PT   : constant String := Sel_Str (L_Is_Dur, LPT, RPT);
                  Dur_R    : constant String :=
                    Emit_Cal_Dur_To_Ns (Dur_Raw, Dur_PT, "-86400000000000", "86400000000000", "cps");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cal_add",
                    Time_Reg & ", " & Dur_R, "i64", Out_R);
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
         end;
         Handled := True;
      end if;
   end Try_Emit_Calendar;

   -- Handle predefined RTL calls (Text_IO, Calendar, Sequential_IO, Direct_IO, Low_Level_IO,
   -- Unchecked_Deallocation, Unchecked_Conversion)
   procedure Try_Emit_RTL_Call
     (Ctx        : Context;
      Def        : TREE;
      Param_List : SEQ_TYPE;
      Res_Type   : TREE;
      Handled    : out Boolean;
      Res        : out Expr_Val)
   is
      Pkg_Node    : TREE := CONST_VOID;
      Name        : constant String := Sym_Name (Def);
      Loc_Res     : Expr_Val;
      Loc_Handled : Boolean := False;
      PL          : SEQ_TYPE := Param_List;
      Args        : RTL_Args_Array := (others => CONST_VOID);
      NArg        : Natural := 0;
   begin
      if not Is_Void_Tree (Def) and then KIND (Canonical_Def (Def)) in CLASS_SOURCE_NAME then
         Pkg_Node := D (XD_REGION, Canonical_Def (Def));
      end if;
      while not IS_EMPTY (PL) and then NArg < 8 loop
         NArg := NArg + 1;
         POP (PL, Args (NArg));
      end loop;

      -- Generic subprogram instantiations: UNCHECKED_DEALLOCATION / UNCHECKED_CONVERSION
      if KIND (Def) in CLASS_SUBPROG_NAME then
         declare
            UD : constant TREE := D (SM_UNIT_DESC, Def);
         begin
            if not Is_Void_Tree (UD) and then KIND (UD) = DN_INSTANTIATION then
               declare
                  Gen_Def : constant TREE := Get_Name_Defn (D (AS_NAME, UD));
                  Gen_N   : constant String := Sym_Name (Gen_Def);
               begin
                  if Try_Emit_Unchecked_Dealloc (Ctx, UD, Gen_Def, Gen_N, Args) then
                     Handled := True;
                     Res     := Loc_Res;
                     return;
                  end if;
                  Try_Emit_Unchecked_Conv (Ctx, UD, Gen_Def, Gen_N, Args, Res_Type, Loc_Res, Loc_Handled);
                  if Loc_Handled then
                     Handled := True;
                     Res     := Loc_Res;
                     return;
                  end if;
               end;
            end if;
         end;
      end if;

      -- Generic package instantiations: TEXT_IO.{INTEGER,FLOAT,FIXED,ENUMERATION}_IO, SEQUENTIAL_IO, DIRECT_IO
      declare
         Reg : TREE := CONST_VOID;
      begin
         if KIND (Def) in CLASS_SOURCE_NAME then
            Reg := D (XD_REGION, Def);
         end if;
         if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID then
            declare
               PUD : constant TREE := D (SM_UNIT_DESC, Reg);
            begin
               if not Is_Void_Tree (PUD) and then KIND (PUD) = DN_INSTANTIATION then
                  declare
                     Gen_P : constant TREE := Get_Name_Defn (D (AS_NAME, PUD));
                     GP_N  : constant String := Sym_Name (Gen_P);
                  begin
                     if Try_Emit_Text_IO_Gen (Ctx, PUD, Gen_P, GP_N, Name, Args) then
                        Handled := True;
                        Res     := Loc_Res;
                        return;
                     end if;
                     Try_Emit_Bio_IO (Ctx, PUD, Gen_P, GP_N, Name, Args, NArg, Res_Type, Loc_Res, Loc_Handled);
                     if Loc_Handled then
                        Handled := True;
                        Res     := Loc_Res;
                        return;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;

      -- Predefined non-generic RTL packages
      if Try_Emit_Low_Level_IO (Ctx, Pkg_Node, Name, Args) then
         Loc_Handled := True;
      else
         Try_Emit_Text_IO_Core (Ctx, Pkg_Node, Name, Args, NArg, Res_Type, Loc_Res, Loc_Handled);
         if not Loc_Handled then
            Try_Emit_Calendar (Ctx, Pkg_Node, Name, Args, Res_Type, Loc_Res, Loc_Handled);
         end if;
      end if;
      Handled := Loc_Handled;
      Res     := Loc_Res;
   end Try_Emit_RTL_Call;

end Cg_Expr_RTL;
