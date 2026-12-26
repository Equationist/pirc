-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Alloc;
with Cg_Expr_Arrays;
with Cg_Expr_Composite;
with Cg_Expr_Scalar;

package body Cg_Expr_Attr is

   function Ceil_To_Int (X : IEEE_Float_64) return Integer is
   begin
      return Integer (F64_Ceiling (X));
   end Ceil_To_Int;

   function Resolve_Attr_Prefix_Type (Ctx : Context; Pfx : TREE) return TREE is
   begin
      if Is_Void_Tree (Pfx) then
         return CONST_VOID;
      elsif KIND (Pfx) = DN_ATTRIBUTE then
         if Sym_Name (D (AS_USED_NAME_ID, Pfx)) = "BASE" then
            return Subst_Base_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, D (AS_NAME, Pfx)));
         end if;
         return Subst_Tree (Ctx, D (SM_EXP_TYPE, Pfx));
      elsif KIND (Pfx) = DN_SELECTED then
         declare
            Df : constant TREE := D (SM_DEFN, D (AS_DESIGNATOR, Pfx));
         begin
            if not Is_Void_Tree (Df) and then KIND (Df) in CLASS_TYPE_NAME then
               return Subst_Tree (Ctx, D (SM_TYPE_SPEC, Df));
            elsif not Is_Void_Tree (Df) and then KIND (Df) in CLASS_OBJECT_NAME then
               return Subst_Tree (Ctx, D (SM_OBJ_TYPE, Df));
            end if;
            return Subst_Tree (Ctx, D (SM_EXP_TYPE, Pfx));
         end;
      elsif KIND (Pfx) = DN_USED_NAME_ID and then not Is_Void_Tree (D (SM_DEFN, Pfx))
        and then KIND (D (SM_DEFN, Pfx)) in CLASS_TYPE_NAME
      then
         return Subst_Tree (Ctx, D (SM_TYPE_SPEC, D (SM_DEFN, Pfx)));
      elsif KIND (Pfx) in CLASS_EXP and then KIND (Pfx) /= DN_USED_NAME_ID and then KIND (Pfx) /= DN_USED_OP then
         return Subst_Tree (Ctx, D (SM_EXP_TYPE, Pfx));
      else
         declare
            Df : constant TREE := Get_Name_Defn (Pfx);
         begin
            if not Is_Void_Tree (Df) then
               if KIND (Df) in CLASS_TYPE_NAME then
                  return Subst_Tree (Ctx, D (SM_TYPE_SPEC, Df));
               elsif KIND (Df) in CLASS_OBJECT_NAME then
                  return Subst_Tree (Ctx, D (SM_OBJ_TYPE, Df));
               end if;
            end if;
         end;
         return CONST_VOID;
      end if;
   end Resolve_Attr_Prefix_Type;

   function Emit_Discrete_Attr_Op
     (Ctx      : Context;
      AName    : String;
      Pfx_T    : TREE;
      Res_Type : TREE;
      Arg_N    : TREE) return Expr_Val
   is
      Res : Expr_Val;
      TI  : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
   begin
      if AName = "POS" then
         declare
            V       : constant Expr_Val := Emit_Expr (Ctx, Arg_N);
            Src_PT  : constant String := To_String (V.Pir_Type);
            Out_PT  : constant String := To_String (TI.Pir_Type);
            Src_T   : constant TREE := Subst_Resolve_Type (Ctx, V.Ada_Type);
            Res_T   : constant TREE := Subst_Resolve_Type (Ctx, Res_Type);
            Src_Uns : constant Boolean := Is_Unsigned_Scalar (Src_T, Src_PT);
            Out_Uns : constant Boolean := Is_Unsigned_Scalar (Res_T, Out_PT);
            V_Min, V_Max, O_Min, O_Max : Long_Integer;
            Fits    : Boolean := False;
            Out_R   : Unbounded_String;
         begin
            Cg_Expr_Scalar.Get_Pir_Int_Bounds (Src_PT, Src_Uns, V_Min, V_Max);
            Cg_Expr_Scalar.Get_Pir_Int_Bounds (Out_PT, Out_Uns, O_Min, O_Max);
            if V_Min >= O_Min and then V_Max <= O_Max then
               if not Ctx.Enable_Checks or else Int_Bits_Of_Pir (Out_PT) >= 64
                 or else Is_Void_Tree (Res_T)
                 or else not Is_Discrete_Type (Res_T)
                 or else KIND (Res_T) = DN_UNIVERSAL_INTEGER
                 or else KIND (Res_T) = DN_ANY_INTEGER
               then
                  Fits := True;
               else
                  declare
                     Dummy_SR   : Saved_Range_Info;
                     Found_SR   : Boolean := False;
                     R_St       : Boolean;
                     R_Lo, R_Hi : Integer_64;
                  begin
                     Try_Lookup_Saved_Range (Ctx, Res_Type, Dummy_SR, Found_SR);
                     if not Found_SR then
                        Get_Discrete_Bounds_Ctx (Ctx, Res_T, R_St, R_Lo, R_Hi);
                        if R_St and then R_Lo <= Integer_64 (V_Min) and then Integer_64 (V_Max) <= R_Hi then
                           Fits := True;
                        end if;
                     end if;
                  end;
               end if;
            end if;
            if Fits then
               Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V.Reg), Src_PT, Out_PT, Is_Unsigned => Src_Uns));
            else
               declare
                  V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), Src_PT, V.Ada_Type);
               begin
                  if Ctx.Enable_Checks and then Int_Bits_Of_Pir (Out_PT) < 64 then
                     if not Is_Void_Tree (Res_T) and then Is_Discrete_Type (Res_T) then
                        Emit_Range_Check (Ctx, V64, "i64", Res_Type);
                     else
                        Emit_I64_Bounds_Check (Ctx, V64, Img (O_Min), Img (O_Max));
                     end if;
                  end if;
                  Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, V64, "i64", Out_PT));
               end;
            end if;
            Res.Kind := EK_Scalar; Res.Ada_Type := Res_Type; Res.Pir_Type := TI.Pir_Type; Res.Align := TI.Align;
            Res.Reg  := Out_R;
            return Res;
         end;

      elsif AName = "VAL" then
         declare
            Base_T : TREE;
            BTI    : Type_Info;
            V      : constant Expr_Val := Emit_Expr (Ctx, Arg_N);
            I64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
            Cv     : Unbounded_String;
         begin
            if not Is_Void_Tree (Pfx_T) then
               Base_T := Subst_Base_Type (Ctx, Pfx_T);
            else
               Base_T := Subst_Base_Type (Ctx, Res_Type);
            end if;
            BTI := Get_Type_Info (Ctx, Base_T);
            -- LRM 3.5.5(6) & 8.5(7): check in i64 against T'Base BEFORE narrowing; result subtype is T'Base!
            Emit_Range_Check (Ctx, I64, "i64", Base_T);
            Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, I64, "i64", To_String (BTI.Pir_Type)));
            Res.Kind := EK_Scalar; Res.Ada_Type := Base_T; Res.Pir_Type := BTI.Pir_Type; Res.Align := BTI.Align;
            Res.Reg  := Cv;
            return Res;
         end;

      elsif AName = "SUCC" or else AName = "PRED" then
         declare
            Base_T : TREE;
            BTI    : Type_Info;
            V      : Expr_Val;
            Op     : constant String := A83_Strings.Sel_Str (AName = "SUCC", "add", "sub");
            OutR   : Unbounded_String;
            St_B   : Boolean := False;
            BLo, BHi : Integer_64 := 0;
         begin
            if not Is_Void_Tree (Pfx_T) then
               Base_T := Subst_Base_Type (Ctx, Pfx_T);
            else
               Base_T := Subst_Base_Type (Ctx, Res_Type);
            end if;
            BTI := Get_Type_Info (Ctx, Base_T);
            V   := Emit_Expr (Ctx, Arg_N, Base_T);
            Get_Discrete_Bounds (Base_T, St_B, BLo, BHi);
            declare
               BT_PT : constant String := To_String (BTI.Pir_Type);
               V_PT  : constant String := To_String (V.Pir_Type);
               V_Uns : constant Boolean := Is_Unsigned_Scalar (V.Ada_Type, V_PT);
               Nat_I32 : constant Boolean :=
                 St_B and then BT_PT = "i32" and then not Is_Unsigned_Scalar (Base_T, "i32")
                 and then BLo = -2147483648 and then BHi = 2147483647
                 and then (V_PT = "i8" or else V_PT = "i16" or else (V_PT = "i32" and then not V_Uns));
               Nat_I16 : constant Boolean :=
                 Target_Ptr_Bytes (Ctx) <= 2 and then St_B and then BT_PT = "i16"
                 and then not Is_Unsigned_Scalar (Base_T, "i16")
                 and then BLo = -32768 and then BHi = 32767
                 and then (V_PT = "i8" or else (V_PT = "i16" and then not V_Uns));
            begin
               if Nat_I32 or else Nat_I16 then
                  declare
                     NPT : constant String := A83_Strings.Sel_Str (Nat_I16, "i16", "i32");
                     VN  : constant String := Emit_Int_Convert (Ctx, To_String (V.Reg), V_PT, NPT, Is_Unsigned => V_Uns);
                     RN  : constant String := Next_Reg (Ctx.E, "spn");
                  begin
                     if Ctx.Enable_Checks then
                        declare
                           Ovf : constant String := Next_Reg (Ctx.E, "ov");
                        begin
                           Emit_Inst (Ctx.E, RN & ", " & Ovf & " = " & Op & "_ovf_s." & NPT & " " & VN & ", 1");
                           Emit_Check_Fail_If (Ctx, Ovf);
                        end;
                     else
                        Emit_Inst (Ctx.E, RN & " = " & Op & "." & NPT & " " & VN & ", 1 [unsafe_s]");
                     end if;
                     OutR := To_Unbounded_String (RN);
                  end;
               else
                  declare
                     R64 : constant String := Next_Reg (Ctx.E, "sp64");
                     V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), V_PT, V.Ada_Type);
                  begin
                     -- Perform +/- 1 in canonical signed i64 so unsigned i8/i16/i32, mismatched widths, and i64 overflow are all exact
                     if Ctx.Enable_Checks then
                        declare
                           Ovf : constant String := Next_Reg (Ctx.E, "ov");
                        begin
                           Emit_Inst (Ctx.E, R64 & ", " & Ovf & " = " & Op & "_ovf_s.i64 " & V64 & ", 1");
                           Emit_Check_Fail_If (Ctx, Ovf);
                        end;
                        Emit_Range_Check (Ctx, R64, "i64", Base_T);
                     else
                        Emit_Inst (Ctx.E, R64 & " = " & Op & ".i64 " & V64 & ", 1");
                     end if;
                     OutR := To_Unbounded_String (Emit_Int_Convert (Ctx, R64, "i64", BT_PT));
                  end;
               end if;
            end;
            Res.Kind := EK_Scalar; Res.Reg := OutR;
            Res.Pir_Type := BTI.Pir_Type; Res.Ada_Type := Base_T; Res.Align := BTI.Align;
            return Res;
         end;

      elsif AName = "IMAGE" then
         declare
            BT  : constant TREE := Subst_Base_Type (Ctx, Pfx_T);
            V   : constant Expr_Val := Emit_Expr (Ctx, Arg_N, Pfx_T);
            One : constant String := Next_Reg (Ctx.E, "imf");
         begin
            Emit_Inst (Ctx.E, One & " = const.i64 1");
            if Is_Integer_Type (BT) then
               declare
                  V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
                  Buf, Len : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "32, 8", "ptr", Buf);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_img_i64", V64 & ", " & To_String (Buf), "i32", Len, Nounwind => True);
                  Res.Kind := EK_Slice; Res.Reg := Buf; Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Ada_Type := Res_Type; Res.Align := 1; Res.NDims := 1;
                  Res.First_Regs (1) := To_Unbounded_String (One);
                  Res.Last_Regs (1)  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Len), "i32", "i64"));
                  return Res;
               end;
            elsif Is_Character_Type (BT) then
               declare
                  C8  : constant String := Emit_Int_Convert (Ctx, To_String (V.Reg), To_String (V.Pir_Type), "i8");
                  Buf, Len : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "8, 8", "ptr", Buf);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_img_char", C8 & ", " & To_String (Buf), "i32", Len, Nounwind => True);
                  Res.Kind := EK_Slice; Res.Reg := Buf; Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Ada_Type := Res_Type; Res.Align := 1; Res.NDims := 1;
                  Res.First_Regs (1) := To_Unbounded_String (One);
                  Res.Last_Regs (1)  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Len), "i32", "i64"));
                  return Res;
               end;
            elsif not Is_Void_Tree (BT) and then KIND (BT) = DN_ENUMERATION then
               declare
                  PS    : Unbounded_String;
                  Cnt   : Natural;
                  Idx64 : constant String := Emit_Int_Convert (Ctx, To_String (V.Reg), To_String (V.Pir_Type), "i64", Is_Unsigned => True);
                  PA    : constant String := Next_Reg (Ctx.E, "epa");
                  PE    : constant String := Next_Reg (Ctx.E, "epe");
                  SP    : constant String := Next_Reg (Ctx.E, "esp");
                  SL    : Unbounded_String;
               begin
                  Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                  pragma Unreferenced (Cnt);
                  Emit_Inst (Ctx.E, PA & " = addr " & To_String (PS));
                  Emit_Inst (Ctx.E, PE & " = elem_ptr ptr, " & PA & ", " & Idx64);
                  Emit_Inst (Ctx.E, SP & " = load.ptr " & PE & ", align " & Al_Ptr (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", SP, "i32", SL, Nounwind => True);
                  Res.Kind := EK_Slice; Res.Reg := To_Unbounded_String (SP);
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Ada_Type := Res_Type; Res.Align := 1; Res.NDims := 1;
                  Res.First_Regs (1) := To_Unbounded_String (One);
                  Res.Last_Regs (1)  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (SL), "i32", "i64"));
                  return Res;
               end;
            else
               declare
                  Empty : constant String := Next_Reg (Ctx.E, "ime");
                  Zero  : constant String := Next_Reg (Ctx.E, "imz");
               begin
                  Emit_Inst (Ctx.E, Empty & " = const.ptr 0");
                  Emit_Inst (Ctx.E, Zero & " = const.i64 0");
                  Res.Kind := EK_Slice; Res.Reg := To_Unbounded_String (Empty);
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Ada_Type := Res_Type; Res.Align := 1; Res.NDims := 1;
                  Res.First_Regs (1) := To_Unbounded_String (One);
                  Res.Last_Regs (1)  := To_Unbounded_String (Zero);
                  return Res;
               end;
            end if;
         end;

      elsif AName = "VALUE" then
         declare
            BT  : constant TREE := Subst_Base_Type (Ctx, Pfx_T);
            S   : constant Expr_Val := Emit_Expr (Ctx, Arg_N);
            SF, SL : Unbounded_String;
            L64 : Unbounded_String;
            Cl  : Unbounded_String;
         begin
            Get_Array_Dim_Bounds (Ctx, S, 1, SF, SL);
            L64 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
            Cl  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L64), "i64", "i32"));
            if Is_Integer_Type (BT) then
               declare
                  BTI : constant Type_Info := Get_Type_Info (Ctx, BT);
                  RV  : Unbounded_String;
                  Cv  : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_val_i64", To_String (S.Reg) & ", " & To_String (Cl), "i64", RV);
                  Emit_Range_Check (Ctx, To_String (RV), "i64", BT);
                  Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i64", To_String (BTI.Pir_Type)));
                  Res.Kind := EK_Scalar; Res.Reg := Cv;
                  Res.Pir_Type := BTI.Pir_Type; Res.Ada_Type := BT; Res.Align := BTI.Align;
                  return Res;
               end;
            elsif Is_Character_Type (BT) then
               declare
                  RV : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_val_char", To_String (S.Reg) & ", " & To_String (Cl), "i8", RV);
                  Res.Kind := EK_Scalar; Res.Reg := RV;
                  Res.Pir_Type := To_Unbounded_String ("i8"); Res.Ada_Type := BT; Res.Align := 1;
                  return Res;
               end;
            elsif not Is_Void_Tree (BT) and then KIND (BT) = DN_ENUMERATION then
               declare
                  BTI : constant Type_Info := Get_Type_Info (Ctx, BT);
                  PS  : Unbounded_String;
                  Cnt : Natural;
                  TA  : constant String := Next_Reg (Ctx.E, "eta");
                  RV  : Unbounded_String;
                  Cv  : Unbounded_String;
               begin
                  Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                  Emit_Inst (Ctx.E, TA & " = addr " & To_String (PS));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_val_enum",
                    To_String (S.Reg) & ", " & To_String (Cl) & ", " & TA & ", " & Img (Cnt), "i32", RV);
                  Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i32", To_String (BTI.Pir_Type)));
                  Res.Kind := EK_Scalar; Res.Reg := Cv;
                  Res.Pir_Type := BTI.Pir_Type; Res.Ada_Type := BT; Res.Align := BTI.Align;
                  return Res;
               end;
            else
               declare
                  R : constant String := Next_Reg (Ctx.E, "vz");
               begin
                  Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " 0");
                  Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                  Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := Res_Type; Res.Align := TI.Align;
                  return Res;
               end;
            end if;
         end;
      end if;

      declare
         R  : constant String := Next_Reg (Ctx.E, "af");
         PT : constant String := A83_Strings.Sel_Str (To_String (TI.Pir_Type) = "void", "i32", To_String (TI.Pir_Type));
      begin
         Emit_Inst (Ctx.E, R & " = const." & PT & " 0");
         Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
         Res.Pir_Type := To_Unbounded_String (PT); Res.Ada_Type := Res_Type; Res.Align := TI.Align;
         return Res;
      end;
   end Emit_Discrete_Attr_Op;

   procedure Ensure_Enum_Tables_Pkg
     (Ctx       : Context;
      Base_Enum : TREE;
      Ptrs_Sym  : out Unbounded_String;
      Count     : out Natural)
   is
      BE : constant TREE := Subst_Base_Type (Ctx, Base_Enum);
   begin
      if Is_Void_Tree (BE) or else KIND (BE) /= DN_ENUMERATION then
         declare
            PS : constant String := "@__ada_enum_p_empty";
         begin
            if not Has_Symbol (Ctx.E, PS) then
               Add_Data_Decl (Ctx.E, PS,
                 ".rodata " & PS & ", align " & Al_Ptr (Ctx) & ASCII.LF &
                 "    .zero " & Img (Target_Ptr_Bytes (Ctx)) & ASCII.LF &
                 ".enddata");
            end if;
            Ptrs_Sym := To_Unbounded_String (PS);
            Count := 0;
            return;
         end;
      end if;
      declare
         Key  : constant String := Tree_Key_Str (BE);
         PS   : constant String := "@__ada_enum_p_" & Key;
         Lits : SEQ_TYPE := LIST (D (SM_LITERAL_S, BE));
         Lit  : TREE;
         Idx  : Natural := 0;
         PBuf : Unbounded_String := To_Unbounded_String (".rodata " & PS & ", align " & Al_Ptr (Ctx) & ASCII.LF);
      begin
         Ptrs_Sym := To_Unbounded_String (PS);
         Count := 0;
         while not IS_EMPTY (Lits) loop
            POP (Lits, Lit);
            declare
               Raw_Txt : constant String := Sym_Name (Lit);
               Txt_U   : Unbounded_String := To_Unbounded_String (Raw_Txt);
               SS      : constant String := "@__ada_es_" & Key & "_" & Img (Idx);
            begin
               if Is_Character_Type (BE) and then Raw_Txt'Length >= 2 and then Raw_Txt (Raw_Txt'First) = '_' then
                  Txt_U := To_Unbounded_String (Raw_Txt (Raw_Txt'First + 1 .. Raw_Txt'Last));
               end if;
               if not Has_Symbol (Ctx.E, PS) then
                  Add_Data_Decl (Ctx.E, SS,
                    Format_Rodata_Bytes ("", SS, """" & Escape_Pir_String (To_String (Txt_U)) & "\0""", 1));
                  Append (PBuf, "    .ptr " & SS & ASCII.LF);
               end if;
               Idx := Idx + 1;
            end;
         end loop;
         Count := Idx;
         if not Has_Symbol (Ctx.E, PS) then
            if Idx = 0 then
               Append (PBuf, "    .zero 8" & ASCII.LF);
            end if;
            Append (PBuf, ".enddata");
            Add_Data_Decl (Ctx.E, PS, To_String (PBuf));
         end if;
      end;
   end Ensure_Enum_Tables_Pkg;


   function Make_Attr_Scalar
     (Reg    : String;
      PT_Str : String;
      ET     : TREE;
      Align  : Natural) return Expr_Val
   is
      Res : Expr_Val;
   begin
      Res.Kind     := EK_Scalar;
      Res.Reg      := To_Unbounded_String (Reg);
      Res.Pir_Type := To_Unbounded_String (PT_Str);
      Res.Ada_Type := ET;
      Res.Align    := Align;
      return Res;
   end Make_Attr_Scalar;

   function Emit_Zero_Attr_Scalar
     (Ctx     : Context;
      PT_Str  : String;
      ET      : TREE;
      Align   : Natural;
      Reg_Pfx : String) return Expr_Val
   is
      R : constant String := Next_Reg (Ctx.E, Reg_Pfx);
   begin
      Emit_Inst (Ctx.E, R & " = const." & PT_Str
        & A83_Strings.Sel_Str (PT_Str = "f32" or else PT_Str = "f64", " 0.0", " 0"));
      return Make_Attr_Scalar (R, PT_Str, ET, Align);
   end Emit_Zero_Attr_Scalar;

   function Is_Type_Prefix (P : TREE) return Boolean is
   begin
      if Is_Void_Tree (P) then
         return False;
      elsif KIND (P) = DN_ATTRIBUTE and then Sym_Name (D (AS_USED_NAME_ID, P)) = "BASE" then
         return True;
      elsif KIND (P) = DN_USED_NAME_ID and then not Is_Void_Tree (D (SM_DEFN, P))
        and then KIND (D (SM_DEFN, P)) in CLASS_TYPE_NAME
      then
         return True;
      elsif KIND (P) = DN_SELECTED then
         declare
            Df : constant TREE := D (SM_DEFN, D (AS_DESIGNATOR, P));
         begin
            return not Is_Void_Tree (Df) and then KIND (Df) in CLASS_TYPE_NAME;
         end;
      end if;
      return False;
   end Is_Type_Prefix;

   -- Emit an integer attribute constant with PIR width bounds checking (prevents invalid const.i8/i16/i32)
   function Emit_Checked_Int_Attr_Const
     (Ctx    : Context;
      Val    : Integer_64;
      Ovf    : Boolean;
      Reg_P  : String;
      ET     : TREE;
      PT_Str : String) return String
   is
      MinB, MaxB : Long_Integer;
      R          : constant String := Next_Reg (Ctx.E, Reg_P);
   begin
      Cg_Expr_Scalar.Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
      if Ovf or else Val < Integer_64 (MinB) or else Val > Integer_64 (MaxB) then
         if Ctx.Enable_Checks then
            declare
               Bd : constant String := Next_Reg (Ctx.E, "aov");
            begin
               Emit_Inst (Ctx.E, Bd & " = const.i8 1");
               Emit_Check_Fail_If (Ctx, Bd);
            end;
         end if;
         Emit_Inst (Ctx.E, R & " = const." & PT_Str & " 0");
      else
         Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & Cg_Expr_Scalar.Format_Int_Imm_For_Pir (Val, PT_Str));
      end if;
      return R;
   end Emit_Checked_Int_Attr_Const;

   -- Narrow a signed i64 runtime attribute value to PT_Str with base-type overflow checks
   function Emit_Checked_I64_Attr_Narrow
     (Ctx     : Context;
      V64_Reg : String;
      ET      : TREE;
      PT_Str  : String) return String
   is
   begin
      if Ctx.Enable_Checks and then Int_Bits_Of_Pir (PT_Str) < 64 then
         declare
            Base_ET    : constant TREE := Subst_Base_Type (Ctx, ET);
            MinB, MaxB : Long_Integer;
            St         : Boolean := False;
            Lo, Hi     : Integer_64 := 0;
         begin
            Emit_Range_Check (Ctx, V64_Reg, "i64", Base_ET);
            Cg_Expr_Scalar.Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
            if not Is_Void_Tree (Base_ET) and then Is_Discrete_Type (Base_ET) then
               Get_Discrete_Bounds_Ctx (Ctx, Base_ET, St, Lo, Hi);
            end if;
            if not (St and then Lo >= Integer_64 (MinB) and then Hi <= Integer_64 (MaxB)) then
               Emit_I64_Bounds_Check (Ctx, V64_Reg, Img (MinB), Img (MaxB));
            end if;
         end;
      end if;
      return Emit_Int_Convert (Ctx, V64_Reg, "i64", PT_Str);
   end Emit_Checked_I64_Attr_Narrow;

   function Emit_Fixed_Bound_I64
     (Ctx                     : Context;
      Expr_Node               : TREE;
      Base_T                  : TREE;
      Round_Outward           : Boolean := False;
      Allow_Upper_Bound_Clamp : Boolean := False) return String
   is
      SV : constant TREE := Safe_SM_Value (Expr_Node);
      Sm : constant IEEE_Float_64 := Fixed_Small (Base_T);
   begin
      if Has_Static_Val (SV) and then Sm > 0.0 then
         declare
            Sc  : Integer_64;
            Ovf : Boolean;
            R   : constant String := Next_Reg (Ctx.E, "fxb");
         begin
            Eval_Fixed_Ticks_Exact_Checked
              (SV, Base_T, Sc, Ovf, Force_64 => True, Round_Outward => Round_Outward,
               Allow_Upper_Bound_Clamp => Allow_Upper_Bound_Clamp);
            pragma Unreferenced (Ovf);
            Emit_Inst (Ctx.E, R & " = const.i64 " & Img (Long_Integer (Sc)));
            return R;
         end;
      end if;
      return Cg_Expr_Scalar.Emit_Fixed_Expr_To_Ticks (Ctx, Expr_Node, Base_T, "i64");
   end Emit_Fixed_Bound_I64;

   procedure Emit_Fixed_Range_Bounds_I64
     (Ctx           : Context;
      Use_T         : TREE;
      BT            : TREE;
      Lo64          : out Unbounded_String;
      Hi64          : out Unbounded_String;
      Has_Bounds    : out Boolean;
      Round_Outward : Boolean := False)
   is
      Rng           : TREE := CONST_VOID;
      SR_PT, L0, H0 : Unbounded_String;
      SR_Found      : Boolean := False;
   begin
      Lo64 := Null_Unbounded_String;
      Hi64 := Null_Unbounded_String;
      Has_Bounds := False;
      if not Is_Void_Tree (Use_T) then
         Rng := D (SM_RANGE, Use_T);
      end if;
      if not Round_Outward then
         Try_Load_Saved_Range (Ctx, Use_T, SR_PT, L0, H0, SR_Found);
      end if;
      if SR_Found then
         Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L0), To_String (SR_PT), "i64"));
         Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (H0), To_String (SR_PT), "i64"));
         Has_Bounds := True;
      elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
         if Round_Outward
           and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng)))
           and then Has_Static_Val (Safe_SM_Value (D (AS_EXP2, Rng)))
           and then Eval_Float64 (Safe_SM_Value (D (AS_EXP1, Rng))) > Eval_Float64 (Safe_SM_Value (D (AS_EXP2, Rng)))
         then
            declare
               R1 : constant String := Next_Reg (Ctx.E, "fxnl");
               R2 : constant String := Next_Reg (Ctx.E, "fxnh");
            begin
               Emit_Inst (Ctx.E, R1 & " = const.i64 1");
               Emit_Inst (Ctx.E, R2 & " = const.i64 0");
               Lo64 := To_Unbounded_String (R1);
               Hi64 := To_Unbounded_String (R2);
            end;
         else
            Lo64 := To_Unbounded_String (Emit_Fixed_Bound_I64 (Ctx, D (AS_EXP1, Rng), BT, Round_Outward => Round_Outward));
            Hi64 := To_Unbounded_String (Emit_Fixed_Bound_I64 (Ctx, D (AS_EXP2, Rng), BT, Round_Outward => Round_Outward, Allow_Upper_Bound_Clamp => True));
         end if;
         Has_Bounds := True;
      elsif Round_Outward then
         Try_Load_Saved_Range (Ctx, Use_T, SR_PT, L0, H0, SR_Found);
         if SR_Found then
            Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L0), To_String (SR_PT), "i64"));
            Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (H0), To_String (SR_PT), "i64"));
            Has_Bounds := True;
         end if;
      end if;
   end Emit_Fixed_Range_Bounds_I64;

   function Emit_Unique_Sym_Addr
     (Ctx          : Context;
      Prefix       : String;
      Key          : Unsigned_32;
      Include_Inst : Boolean := True) return String
   is
      K_Img : constant String := A83_Strings.Trim (Unsigned_32'Image (Key));
      Sym   : constant String :=
        "@" & Prefix & K_Img & A83_Strings.Sel_Str (Include_Inst, To_String (Ctx.Gen_Inst_Tag), "");
      PA    : constant String := Next_Reg (Ctx.E, "usa");
      R     : constant String := Next_Reg (Ctx.E, "ad");
   begin
      Add_Data_Decl (Ctx.E, Sym, Format_Rodata_Bytes ("", Sym, "0", 1));
      Emit_Inst (Ctx.E, PA & " = addr " & Sym);
      Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & PA);
      return R;
   end Emit_Unique_Sym_Addr;

   -- Compute runtime bit size for a dynamic constrained array type or dynamic/unconstrained array object
   function Emit_Dynamic_Array_Size_Attr
     (Ctx         : Context;
      PTI         : Type_Info;
      Is_Type_Pfx : Boolean;
      Obj_Pfx     : Expr_Val;
      ET          : TREE;
      PT_Str      : String;
      Align       : Natural) return Expr_Val
   is
      ETI          : constant Type_Info := Get_Type_Info (Ctx, PTI.Elem_Type);
      ESz          : constant Natural := Elem_Storage_Size (Ctx, ETI);
      ND           : constant Natural := Max_Nat (1, Min_Nat (PTI.NDims, Max_Array_Dims));
      Fs, Ls       : Str_Array_4;
      Tot64, Byt64 : Unbounded_String;
      Bits64       : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_Type_Pfx, "tszb", "dszb"));
   begin
      for D_I in 1 .. ND loop
         if Is_Type_Pfx then
            Emit_Index_Bounds (Ctx, PTI.Dims (D_I).Idx_Type, Fs (D_I), Ls (D_I));
         else
            Get_Array_Dim_Bounds (Ctx, Obj_Pfx, D_I, Fs (D_I), Ls (D_I));
         end if;
      end loop;
      Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND, ESz, Tot64, Byt64, Is_Bit_Packed => PTI.Is_Bit_Packed);
      if Is_Type_Pfx and then PTI.Is_Bit_Packed then
         return Make_Attr_Scalar
           (Emit_Checked_I64_Attr_Narrow (Ctx, To_String (Tot64), ET, PT_Str), PT_Str, ET, Align);
      end if;
      if Ctx.Enable_Checks then
         declare
            OvfB : constant String := Next_Reg (Ctx.E, A83_Strings.Sel_Str (Is_Type_Pfx, "tszo", "dszo"));
         begin
            Emit_Inst (Ctx.E, Bits64 & ", " & OvfB & " = mul_ovf_s.i64 " & To_String (Byt64) & ", 8");
            Emit_Check_Fail_If (Ctx, OvfB);
         end;
      else
         Emit_Inst (Ctx.E, Bits64 & " = mul.i64 " & To_String (Byt64) & ", 8");
      end if;
      return Make_Attr_Scalar
        (Emit_Checked_I64_Attr_Narrow (Ctx, Bits64, ET, PT_Str), PT_Str, ET, Align);
   end Emit_Dynamic_Array_Size_Attr;

   -- Convert a compile-time IEEE_Float_64 real attribute value into target scalar (float, fixed, or integer)
   function Emit_Static_F64_Attr
     (Ctx     : Context;
      FV      : IEEE_Float_64;
      ET      : TREE;
      PT_Str  : String;
      Align   : Natural;
      Reg_Pfx : String) return Expr_Val
   is
   begin
      if PT_Str = "f32" or else PT_Str = "f64" then
         return Make_Attr_Scalar
           (Emit_Float_Const_Safe (Ctx, FV, PT_Str, Reg_Pfx), PT_Str, ET, Align);
      elsif Is_Fixed_Type (ET) then
         declare
            ET_Sm        : constant IEEE_Float_64 := Fixed_Small (Subst_Resolve_Type (Ctx, ET));
            ET_B         : constant Natural := Int_Bits_Of_Pir (PT_Str);
            MinB, MaxB   : Long_Integer;
            Min_I, Max_I : Integer_64;
            FVal         : IEEE_Float_64 := 0.0;
            Sc           : Integer_64 := 0;
            Ovf          : Boolean := False;
            R            : constant String := Next_Reg (Ctx.E, Reg_Pfx);
         begin
            if ET_Sm > 0.0 then
               FVal := FV / ET_Sm;
            end if;
            Cg_Expr_Scalar.Get_Pir_Int_Bounds (PT_Str, Is_Unsigned => False, Min_Val => MinB, Max_Val => MaxB);
            Min_I := Integer_64 (MinB);
            Max_I := Integer_64 (MaxB);
            if ET_Sm > 0.0 and then FV = ET_Sm then
               Sc := 1;
            elsif not Is_Finite_F64 (FVal) then
               Ovf := True;
            else
               declare
                  Rnd : constant IEEE_Float_64 := F64_Rounding (FVal);
               begin
                  if Rnd < IEEE_Float_64 (Min_I)
                    or else (ET_B >= 64 and then Rnd >= 9223372036854775808.0)
                    or else (ET_B < 64 and then Rnd > IEEE_Float_64 (Max_I))
                  then
                     Ovf := True;
                  else
                     Sc := Integer_64 (Rnd);
                     if Sc < Min_I or else Sc > Max_I then
                        Ovf := True;
                     end if;
                  end if;
               end;
            end if;
            if Ovf then
               if Ctx.Enable_Checks then
                  Emit_Always_Raise (Ctx, Prefix => "fxao_u");
               end if;
               Sc := 0;
            end if;
            Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & Cg_Expr_Scalar.Format_Int_Imm_For_Pir (Sc, PT_Str));
            return Make_Attr_Scalar (R, PT_Str, ET, Align);
         end;
      elsif Is_Integer_Type (ET) then
         declare
            FR : constant String := Emit_Float_Const_Safe (Ctx, FV, "f64", Reg_Pfx & "i");
            IR : constant String := Emit_Typed_Scalar_Convert (Ctx, FR, CONST_VOID, "f64", ET, PT_Str, Check_Range => True);
         begin
            return Make_Attr_Scalar (IR, PT_Str, ET, Align);
         end;
      else
         return Emit_Zero_Attr_Scalar (Ctx, PT_Str, ET, Align, Reg_Pfx);
      end if;
   end Emit_Static_F64_Attr;

   -- FIRST, LAST, LENGTH attributes for discrete types, real types, constrained array types, and array objects
   function Emit_Array_Bounds_Attr
     (Ctx    : Context;
      AName  : String;
      Pfx    : TREE;
      Arg    : TREE;
      ET     : TREE;
      PT_Str : String;
      Align  : Natural) return Expr_Val
   is
      Dim : Natural := 1;

      function Pick_Bound_Or_Len (F_R, L_R : Unbounded_String; Idx_T : TREE := CONST_VOID) return Expr_Val is
         No_Ovf_I32 : Boolean := False;
         Idx_BT     : TREE := CONST_VOID;
      begin
         if AName = "FIRST" then
            return Make_Attr_Scalar (Emit_Int_Convert (Ctx, To_String (F_R), "i64", PT_Str), PT_Str, ET, Align);
         elsif AName = "LAST" then
            return Make_Attr_Scalar (Emit_Int_Convert (Ctx, To_String (L_R), "i64", PT_Str), PT_Str, ET, Align);
         else
            if not Is_Void_Tree (Idx_T) then
               Idx_BT := Subst_Base_Type (Ctx, Idx_T);
               if not Is_Void_Tree (Idx_BT) and then Is_Discrete_Type (Idx_BT) and then Scalar_Bits (Idx_BT) <= 32 then
                  No_Ovf_I32 := True;
               end if;
            end if;
            declare
               L64       : constant String := Emit_Dim_Len_Checked_I64 (Ctx, To_String (F_R), To_String (L_R), No_Ovf => No_Ovf_I32);
               Skip_Nar  : Boolean := False;
            begin
               if No_Ovf_I32 and then Int_Bits_Of_Pir (PT_Str) < 64 then
                  declare
                     ISt            : Boolean := False;
                     ILo, IHi       : Integer_64 := 0;
                     BSt            : Boolean := False;
                     BLo, BHi       : Integer_64 := 0;
                     Base_ET        : constant TREE := Subst_Base_Type (Ctx, ET);
                     MinB, MaxB     : Long_Integer;
                     Max_Len        : Integer_64;
                  begin
                     Get_Discrete_Bounds_Ctx (Ctx, Subst_Resolve_Type (Ctx, Idx_T), ISt, ILo, IHi);
                     if ISt and then IHi >= ILo then
                        Max_Len := (IHi - ILo) + 1;
                        Cg_Expr_Scalar.Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
                        if Integer_64 (MinB) <= 0 and then Max_Len <= Integer_64 (MaxB) then
                           if Is_Void_Tree (Base_ET) or else not Is_Discrete_Type (Base_ET) then
                              Skip_Nar := True;
                           else
                              Get_Discrete_Bounds_Ctx (Ctx, Base_ET, BSt, BLo, BHi);
                              if BSt and then BLo <= 0 and then Max_Len <= BHi then
                                 Skip_Nar := True;
                              end if;
                           end if;
                        end if;
                     end if;
                  end;
               end if;
               if Skip_Nar then
                  return Make_Attr_Scalar (Emit_Int_Convert (Ctx, L64, "i64", PT_Str), PT_Str, ET, Align);
               else
                  return Make_Attr_Scalar (Emit_Checked_I64_Attr_Narrow (Ctx, L64, ET, PT_Str), PT_Str, ET, Align);
               end if;
            end;
         end if;
      end Pick_Bound_Or_Len;
   begin
      if not Is_Void_Tree (Arg) and then Has_Static_Val (Safe_SM_Value (Arg)) then
         Dim := Natural (Eval_Int64 (Safe_SM_Value (Arg)));
      end if;
      -- Check if prefix is a type mark (including T'BASE and Pkg.T!)
      if Is_Type_Prefix (Pfx) then
         declare
            TS     : constant TREE := Resolve_Attr_Prefix_Type (Ctx, Pfx);
            St     : Boolean;
            Lo, Hi : Integer_64;
         begin
            if Is_Discrete_Type (TS) then
               Get_Discrete_Bounds (TS, St, Lo, Hi);
               if St then
                  declare
                     Val : constant Integer_64 := A83_Strings.Sel_I64 (AName = "FIRST", Lo, Hi);
                  begin
                     return Make_Attr_Scalar
                       (Emit_Checked_Int_Attr_Const (Ctx, Val, False, "tb", ET, PT_Str), PT_Str, ET, Align);
                  end;
               else
                  -- Dynamic subtype bounds (check Saved_Type_Ranges first for c36204c, then DN_RANGE / DN_RANGE_ATTRIBUTE!)
                  declare
                     RTS           : constant TREE := Subst_Resolve_Type (Ctx, TS);
                     Rng           : constant TREE := D (SM_RANGE, RTS);
                     SR_PT, L0, H0 : Unbounded_String;
                     SR_Found      : Boolean;
                  begin
                     Try_Load_Saved_Range (Ctx, RTS, SR_PT, L0, H0, SR_Found);
                     if SR_Found then
                        declare
                           RV0 : constant String := A83_Strings.Sel_Str (AName = "FIRST", To_String (L0), To_String (H0));
                        begin
                           return Make_Attr_Scalar
                             (Emit_Scalar_Coerce (Ctx, RV0, To_String (SR_PT), PT_Str,
                                Is_Unsigned => Is_Unsigned_Scalar (TS, To_String (SR_PT))),
                              PT_Str, ET, Align);
                        end;
                     elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                        declare
                           E_Bound : TREE;
                           BV      : Expr_Val;
                        begin
                           if AName = "FIRST" then
                              E_Bound := D (AS_EXP1, Rng);
                           else
                              E_Bound := D (AS_EXP2, Rng);
                           end if;
                           BV := Emit_Expr (Ctx, E_Bound, ET);
                           return Make_Attr_Scalar
                             (Emit_Scalar_Coerce (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), PT_Str,
                                Is_Unsigned => Is_Unsigned_Scalar (BV.Ada_Type, To_String (BV.Pir_Type))),
                              PT_Str, ET, Align);
                        end;
                     elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE_ATTRIBUTE then
                        declare
                           RT_U, Lo_U, Hi_U : Unbounded_String;
                        begin
                           Emit_Discrete_Range (Ctx, Rng, RT_U, Lo_U, Hi_U);
                           declare
                              Pick : constant String := A83_Strings.Sel_Str (AName = "FIRST", To_String (Lo_U), To_String (Hi_U));
                           begin
                              return Make_Attr_Scalar
                                (Emit_Scalar_Coerce (Ctx, Pick, To_String (RT_U), PT_Str,
                                   Is_Unsigned => Is_Unsigned_Scalar (TS, To_String (RT_U))),
                                 PT_Str, ET, Align);
                           end;
                        end;
                     else
                        return Emit_Zero_Attr_Scalar (Ctx, PT_Str, ET, Align, "dbz");
                     end if;
                  end;
               end if;
            elsif Is_Float_Type (Subst_Resolve_Type (Ctx, TS)) or else Is_Fixed_Type (Subst_Resolve_Type (Ctx, TS)) then
               declare
                  RTS           : constant TREE := Subst_Resolve_Type (Ctx, TS);
                  Rng           : constant TREE := D (SM_RANGE, RTS);
                  SR_PT, L0, H0 : Unbounded_String;
                  SR_Found      : Boolean;
               begin
                  -- P3-2.11: load saved dynamic real subtype bounds without re-evaluating side effects!
                  Try_Load_Saved_Range (Ctx, RTS, SR_PT, L0, H0, SR_Found);
                  if SR_Found then
                     declare
                        SV_R : constant String := A83_Strings.Sel_Str (AName = "FIRST", To_String (L0), To_String (H0));
                     begin
                        return Make_Attr_Scalar
                          (Emit_Scalar_Coerce (Ctx, SV_R, To_String (SR_PT), PT_Str), PT_Str, ET, Align);
                     end;
                  end if;
                  if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                     declare
                        E_B : TREE;
                     begin
                        if AName = "FIRST" then
                           E_B := D (AS_EXP1, Rng);
                        else
                           E_B := D (AS_EXP2, Rng);
                        end if;
                        if Is_Fixed_Type (RTS) then
                           declare
                              B64 : constant String := Emit_Fixed_Bound_I64 (Ctx, E_B, Subst_Base_Type (Ctx, RTS),
                                Allow_Upper_Bound_Clamp => AName /= "FIRST");
                           begin
                              return Make_Attr_Scalar
                                (Emit_Checked_I64_Attr_Narrow (Ctx, B64, ET, PT_Str), PT_Str, ET, Align);
                           end;
                        elsif Has_Static_Val (Safe_SM_Value (E_B)) then
                           return Make_Attr_Scalar
                             (Emit_Float_Const_Safe (Ctx, Eval_Float64 (Safe_SM_Value (E_B)), PT_Str, "rfb"),
                              PT_Str, ET, Align);
                        else
                           declare
                              BV : constant Expr_Val := Emit_Expr (Ctx, E_B, ET);
                           begin
                              return Make_Attr_Scalar
                                (Emit_Scalar_Coerce (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), PT_Str),
                                 PT_Str, ET, Align);
                           end;
                        end if;
                     end;
                  end if;
                  -- Void SM_RANGE (e.g. Float'Base'First / Fix'Base'Last): emit base machine bounds
                  declare
                     RBT  : constant TREE := Subst_Base_Type (Ctx, RTS);
                     Is32 : constant Boolean := Scalar_Bits (RBT) <= 32;
                  begin
                     if Is_Float_Type (RTS) and then (PT_Str = "f32" or else PT_Str = "f64") then
                        declare
                           Lim : IEEE_Float_64;
                           FV  : IEEE_Float_64;
                        begin
                           if Is32 then
                              Lim := F32_Max_Val;
                           else
                              Lim := F64_Max_Val;
                           end if;
                           if AName = "FIRST" then
                              FV := -Lim;
                           else
                              FV := Lim;
                           end if;
                           return Make_Attr_Scalar
                             (Emit_Float_Const_Safe (Ctx, FV, PT_Str, "rfb"), PT_Str, ET, Align);
                        end;
                     elsif Is_Fixed_Type (RTS) then
                        declare
                           Val : Integer_64;
                        begin
                           if AName = "FIRST" then
                              Val := A83_Strings.Sel_I64 (Is32, -2147483648, Integer_64'First);
                           else
                              Val := A83_Strings.Sel_I64 (Is32, 2147483647, Integer_64'Last);
                           end if;
                           return Make_Attr_Scalar
                             (Emit_Checked_Int_Attr_Const (Ctx, Val, False, "rfb", ET, PT_Str), PT_Str, ET, Align);
                        end;
                     end if;
                     return Emit_Zero_Attr_Scalar (Ctx, PT_Str, ET, Align, "rfb");
                  end;
               end;
            elsif Is_Constrained_Array (TS) then
               declare
                  ATI : constant Type_Info := Get_Type_Info (Ctx, TS);
               begin
                  if Dim <= ATI.NDims and then ATI.Dims (Dim).Is_Static then
                     declare
                        LoV : constant Integer_64 := ATI.Dims (Dim).First;
                        HiV : constant Integer_64 := ATI.Dims (Dim).Last;
                        Val : Integer_64 := 0;
                        Ovf : Boolean := False;
                     begin
                        if AName = "FIRST" then
                           Val := LoV;
                        elsif AName = "LAST" then
                           Val := HiV;
                        elsif HiV >= LoV then
                           declare
                              Diff : constant Unsigned_64 := U64_Mod (HiV) - U64_Mod (LoV);
                           begin
                              if Diff >= To_U64 (Integer_64'Last) then
                                 Ovf := True;
                              else
                                 Val := To_I64 (Diff + U64_One);
                              end if;
                           end;
                        else
                           Val := 0;
                        end if;
                        return Make_Attr_Scalar
                          (Emit_Checked_Int_Attr_Const (Ctx, Val, Ovf, "ab", ET, PT_Str), PT_Str, ET, Align);
                     end;
                  elsif Dim <= ATI.NDims then
                     declare
                        F_R, L_R : Unbounded_String;
                     begin
                        Emit_Index_Bounds (Ctx, ATI.Dims (Dim).Idx_Type, F_R, L_R);
                        return Pick_Bound_Or_Len (F_R, L_R, ATI.Dims (Dim).Idx_Type);
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- Array object prefix (including access-to-array dereference!)
      declare
         AV       : Expr_Val := Emit_LValue (Ctx, Pfx);
         F_R, L_R : Unbounded_String;
         Idx_T    : TREE := CONST_VOID;
      begin
         Emit_Deref_Access_Val (Ctx, AV, Pfx, Unpack_Uncon_Arr => True);
         Get_Array_Dim_Bounds (Ctx, AV, Dim, F_R, L_R);
         if not Is_Void_Tree (AV.Ada_Type) then
            declare
               ATI : constant Type_Info := Get_Type_Info (Ctx, Subst_Resolve_Type (Ctx, AV.Ada_Type));
            begin
               if (ATI.Kind = TK_Constrained_Array or else ATI.Kind = TK_Unconstrained_Array)
                 and then Dim <= ATI.NDims
               then
                  Idx_T := ATI.Dims (Dim).Idx_Type;
               end if;
            end;
         end if;
         return Pick_Bound_Or_Len (F_R, L_R, Idx_T);
      end;
   end Emit_Array_Bounds_Attr;

   -- SIZE attribute for types, subtypes, objects, dynamic/packed arrays, and bitfield components
   function Emit_Size_Attr
     (Ctx    : Context;
      Pfx    : TREE;
      ET     : TREE;
      PT_Str : String;
      Align  : Natural) return Expr_Val
   is
      TS          : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, Pfx));
      BT          : constant TREE := Subst_Base_Type (Ctx, TS);
      PTI         : constant Type_Info := Get_Type_Info (Ctx, TS);
      PD          : constant TREE := Get_Name_Defn (Pfx);
      Is_Type_Pfx : constant Boolean :=
        (not Is_Void_Tree (PD) and then KIND (PD) in CLASS_TYPE_NAME) or else Is_Type_Prefix (Pfx);
      Bits        : Natural := PTI.Byte_Size * 8;
      Explicit_Sz : Natural := 0;
      Obj_Pfx     : Expr_Val;

      function Extract_Size_Attr (T : TREE) return Natural is
         V : TREE := CONST_VOID;
      begin
         if Is_Void_Tree (T) then
            return 0;
         elsif KIND (T) in CLASS_SCALAR then
            V := D (CD_IMPL_SIZE, T);
         elsif KIND (T) = DN_TASK_SPEC or else KIND (T) in CLASS_UNCONSTRAINED then
            V := D (SM_SIZE, T);
         elsif (KIND (T) = DN_CONSTRAINED_ARRAY or else KIND (T) = DN_CONSTRAINED_RECORD) then
            declare
               Base_T : constant TREE := D (SM_BASE_TYPE, T);
            begin
               if not Is_Void_Tree (Base_T) and then KIND (Base_T) in CLASS_UNCONSTRAINED then
                  V := D (SM_SIZE, Base_T);
               end if;
            end;
         end if;
         if Has_Static_Val (V) then
            declare
               IV : constant Integer_64 := Eval_Int64 (V);
            begin
               if IV > 0 and then IV < 1_000_000 then
                  return Natural (IV);
               end if;
            end;
         end if;
         return 0;
      end Extract_Size_Attr;

      function Min_Discrete_Bits (Lo, Hi : Integer_64) return Natural is
         B : Natural := 1;
      begin
         if Hi < Lo then
            return 1;
         elsif Lo >= 0 then
            while B < 63 and then (Shift_Left (U64_One, B) - U64_One) < To_U64 (Hi) loop
               B := B + 1;
            end loop;
            return B;
         else
            -- Signed two's complement: -(2^(B-1)) .. 2^(B-1)-1
            while B < 64 loop
               declare
                  Pos_Max : constant Integer_64 := To_I64 (Shift_Left (U64_One, B - 1) - U64_One);
                  Neg_Min : constant Integer_64 := -Pos_Max - 1;
               begin
                  exit when Lo >= Neg_Min and then Hi <= Pos_Max;
               end;
               B := B + 1;
            end loop;
            return B;
         end if;
      end Min_Discrete_Bits;
      function Check_Decl_List_Size (DS, Target_SN, Target_TS, Target_BT : TREE) return Boolean is
         L  : SEQ_TYPE;
         It : TREE;
      begin
         if Is_Void_Tree (DS) then return False; end if;
         L := LIST (DS);
         while not IS_EMPTY (L) loop
            POP (L, It);
            if KIND (It) = DN_LENGTH_ENUM_REP then
               declare
                  AN : constant TREE := D (AS_NAME, It);
               begin
                  if not Is_Void_Tree (AN) and then KIND (AN) = DN_ATTRIBUTE
                    and then not Is_Void_Tree (D (AS_USED_NAME_ID, AN))
                    and then Sym_Name (D (AS_USED_NAME_ID, AN)) = "SIZE"
                    and then not Is_Void_Tree (D (AS_NAME, AN))
                  then
                     declare
                        PD_L : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, AN)));
                        TS_L : TREE := CONST_VOID;
                        BT_L : TREE := CONST_VOID;
                     begin
                        if not Is_Void_Tree (PD_L) and then KIND (PD_L) in CLASS_TYPE_NAME then
                           TS_L := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, PD_L));
                           BT_L := Subst_Base_Type (Ctx, TS_L);
                           if PD_L = Target_SN or else TS_L = Target_TS
                             or else (not Is_Void_Tree (Target_BT) and then BT_L = Target_BT)
                           then
                              return True;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end loop;
         return False;
      end Check_Decl_List_Size;

      function Has_Explicit_Size_Clause (T_Start : TREE) return Boolean is
         Cur : TREE := T_Start;
      begin
         for Step in 1 .. 16 loop
            exit when Is_Void_Tree (Cur);
            declare
               Cur_B : constant TREE := Subst_Base_Type (Ctx, Cur);
               SN    : TREE := D (XD_SOURCE_NAME, Cur);
            begin
               if U32_Sets.Contains (Ctx.Explicit_Size_Types, Tree_Key (Cur))
                 or else (not Is_Void_Tree (Cur_B) and then U32_Sets.Contains (Ctx.Explicit_Size_Types, Tree_Key (Cur_B)))
               then
                  return True;
               end if;
               if Is_Void_Tree (SN) and then not Is_Void_Tree (Cur_B) then
                  SN := D (XD_SOURCE_NAME, Cur_B);
               end if;
               if not Is_Void_Tree (SN) and then KIND (SN) in CLASS_TYPE_NAME then
                  declare
                     Reg : constant TREE := D (XD_REGION, SN);
                  begin
                     if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID
                       and then not Is_Void_Tree (D (SM_SPEC, Reg))
                       and then KIND (D (SM_SPEC, Reg)) = DN_PACKAGE_SPEC
                     then
                        declare
                           PS : constant TREE := D (SM_SPEC, Reg);
                        begin
                           if Check_Decl_List_Size (D (AS_DECL_S1, PS), Canonical_Def (SN), Cur, Cur_B)
                             or else Check_Decl_List_Size (D (AS_DECL_S2, PS), Canonical_Def (SN), Cur, Cur_B)
                           then
                              U32_Sets.Include (Ctx.Explicit_Size_Types, Tree_Key (Cur));
                              return True;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               exit when Is_Void_Tree (Cur_B) or else KIND (Cur_B) not in CLASS_SCALAR;
               declare
                  Der : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DERIVED, Cur_B));
               begin
                  exit when Is_Void_Tree (Der) or else Der = Cur or else Der = Cur_B;
                  Cur := Der;
               end;
            end;
         end loop;
         return False;
      end Has_Explicit_Size_Clause;
   begin
      Explicit_Sz := Extract_Size_Attr (TS);
      if Explicit_Sz = 0 then
         Explicit_Sz := Extract_Size_Attr (BT);
      end if;

      if Is_Type_Pfx then
         if Is_Discrete_Type (TS) then
            declare
               St, BSt          : Boolean;
               Lo, Hi, BLo, BHi : Integer_64;
               TS_Sz            : constant Natural := Extract_Size_Attr (TS);
               BT_Sz            : constant Natural := Extract_Size_Attr (BT);
               Rep_Lo, Rep_Hi   : Integer_64;
            begin
               Get_Discrete_Bounds (TS, St, Lo, Hi);
               Get_Discrete_Bounds (BT, BSt, BLo, BHi);
               Rep_Lo := Lo;
               Rep_Hi := Hi;
               -- Honor custom enumeration SM_REP codes when computing minimal bits for enum 'Size
               if St and then KIND (TS) = DN_ENUMERATION then
                  declare
                     ERI : constant Enum_Rep_Info := Query_Enum_Rep (TS, Lo_Pos => Lo, Hi_Pos => Hi);
                  begin
                     if ERI.Has_Any and then ERI.Has_Range then
                        Rep_Lo := ERI.Min_Rep;
                        Rep_Hi := ERI.Max_Rep;
                     end if;
                  end;
               end if;
               declare
                  First_Named     : TREE := CONST_VOID;
                  FN_St           : Boolean := False;
                  FN_Lo, FN_Hi    : Integer_64 := 0;
                  Is_Narrower_Sub : Boolean := False;
               begin
                  if not Is_Void_Tree (BT) and then not Is_Void_Tree (D (XD_SOURCE_NAME, BT))
                    and then KIND (D (XD_SOURCE_NAME, BT)) in CLASS_TYPE_NAME
                  then
                     First_Named := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, D (XD_SOURCE_NAME, BT)));
                  end if;
                  if not Is_Void_Tree (First_Named) then
                     Get_Discrete_Bounds (First_Named, FN_St, FN_Lo, FN_Hi);
                  end if;
                  if St then
                     if FN_St then
                        Is_Narrower_Sub := (Lo > FN_Lo or else Hi < FN_Hi);
                     elsif BSt then
                        Is_Narrower_Sub := (Lo > BLo or else Hi < BHi);
                     end if;
                  end if;
                  -- RM83 13.7.2(4): discrete Type'Size is minimal bit width unless an explicit
                  -- `for T'Size use N;` length clause applies (and not a narrower subtype).
                  if not Is_Narrower_Sub and then Has_Explicit_Size_Clause (TS) then
                     if TS_Sz > 0 then
                        Bits := TS_Sz;
                     elsif BT_Sz > 0 then
                        Bits := BT_Sz;
                     elsif St then
                        Bits := Min_Discrete_Bits (Rep_Lo, Rep_Hi);
                     end if;
                  elsif St then
                     Bits := Min_Discrete_Bits (Rep_Lo, Rep_Hi);
                  elsif TS_Sz > 0 then
                     Bits := TS_Sz;
                  elsif BT_Sz > 0 then
                     Bits := BT_Sz;
                  end if;
               end;
            end;
         elsif Explicit_Sz > 0 then
            Bits := Explicit_Sz;
         elsif PTI.Kind = TK_Constrained_Array and then not PTI.Is_Dynamic then
            -- Static constrained array Type'Size: exact element count * element storage bits
            -- (yields 0 for empty arrays, matching packed arrays and dynamic formal views, RM83 13.7.2(4))
            declare
               N_Tot    : Integer_64;
               Valid    : Boolean;
               Use_Bits : Integer_64 := 0;
               Ovf_B    : Boolean := False;
            begin
               Cg_Expr_Arrays.Static_Array_Total_Elems (PTI, N_Tot, Valid);
               if not Valid then
                  Ovf_B := True;
               elsif N_Tot > 0 then
                  if PTI.Is_Bit_Packed then
                     Use_Bits := N_Tot;
                  else
                     declare
                        ETI   : constant Type_Info := Get_Type_Info (Ctx, PTI.Elem_Type);
                        EBits : constant Integer_64 := Integer_64 (Elem_Storage_Size (Ctx, ETI)) * 8;
                     begin
                        if EBits > 0 and then N_Tot > Integer_64'Last / EBits then
                           Ovf_B := True;
                        else
                           Use_Bits := N_Tot * EBits;
                        end if;
                     end;
                  end if;
               end if;
               return Make_Attr_Scalar
                 (Emit_Checked_Int_Attr_Const (Ctx, Use_Bits, Ovf_B, "sz", ET, PT_Str),
                  PT_Str, ET, Align);
            end;
         elsif PTI.Kind = TK_Constrained_Array and then PTI.Is_Dynamic then
            -- Dynamic constrained array subtype T'Size: compute runtime length * elem_bits!
            return Emit_Dynamic_Array_Size_Attr (Ctx, PTI, True, Obj_Pfx, ET, PT_Str, Align);
         elsif PTI.Kind = TK_Unconstrained_Array then
            Bits := 16_777_216;
         end if;
      else
         -- P3-3.20: Evaluate object prefix ONCE (reuse for dynamic/unconstrained arrays!)
         Obj_Pfx := Emit_LValue (Ctx, Pfx);
         -- Object'SIZE must be >= Type'SIZE and >= storage byte size * 8;
         -- for dynamic or unconstrained array objects, compute length * elem_bits at runtime!
         if Obj_Pfx.Is_Bit_Packed and then PTI.Kind = TK_Scalar then
            return Make_Attr_Scalar
              (Emit_Checked_Int_Attr_Const (Ctx, 1, False, "sz", ET, PT_Str), PT_Str, ET, Align);
         end if;
         if PTI.Kind = TK_Unconstrained_Array
           or else (PTI.Kind = TK_Constrained_Array and then PTI.Is_Dynamic)
         then
            return Emit_Dynamic_Array_Size_Attr (Ctx, PTI, False, Obj_Pfx, ET, PT_Str, Align);
         end if;
         if Explicit_Sz > Bits then
            Bits := Explicit_Sz;
         end if;
         -- LRM 13.7.2: Obj.Bitfield'Size (and renamings of bitfields) yields the component's bitfield width
         if KIND (Pfx) = DN_SELECTED then
            declare
               Des_S : constant TREE := D (AS_DESIGNATOR, Pfx);
               Def_S : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des_S)));
            begin
               if not Is_Void_Tree (Def_S) and then (KIND (Def_S) = DN_COMPONENT_ID or else KIND (Def_S) = DN_DISCRIMINANT_ID) then
                  declare
                     PR_T     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, D (AS_NAME, Pfx)));
                     Rec_T    : TREE := PR_T;
                     Dummy_RT : Type_Info;
                     FK       : Unsigned_32;
                  begin
                     if Is_Access_Type (PR_T) then
                        Rec_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, PR_T));
                     end if;
                     Dummy_RT := Get_Type_Info (Ctx, Rec_T);
                     FK       := Lookup_Record_Field_Key (Ctx, Rec_T, Def_S);
                     -- P3-6.5: Honor explicit component clause bit width even for wide components (>= natural size)
                     if Field_Maps.Contains (Ctx.Fields, FK)
                       and then Field_Maps.Element (Ctx.Fields, FK).Has_Explicit_Offset
                       and then Field_Maps.Element (Ctx.Fields, FK).Bit_Size > 0
                     then
                        Bits := Field_Maps.Element (Ctx.Fields, FK).Bit_Size;
                     end if;
                  end;
               end if;
            end;
         elsif Is_Non_Component_Object_Name (Ctx, Pfx) then
            declare
               Can_P : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
            begin
               if not Is_Void_Tree (Can_P) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (Can_P))
                 and then Var_Maps.Element (Ctx.Vars, Tree_Key (Can_P)).Is_Bitfield
               then
                  declare
                     FE_R : constant Field_Entry := Var_Maps.Element (Ctx.Vars, Tree_Key (Can_P)).BF_FE;
                  begin
                     if FE_R.Has_Explicit_Offset and then FE_R.Bit_Size > 0 then
                        Bits := FE_R.Bit_Size;
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;

      if not Is_Type_Pfx and then Bits = 0 then Bits := 8; end if;
      return Make_Attr_Scalar
        (Emit_Checked_Int_Attr_Const (Ctx, Integer_64 (Bits), False, "sz", ET, PT_Str), PT_Str, ET, Align);
   end Emit_Size_Attr;

   -- ADDRESS attribute for subprograms, packages, labels, entries, constants, parameters, and objects
   function Emit_Address_Attr
     (Ctx : Context;
      Pfx : TREE;
      ET  : TREE) return Expr_Val
   is
      PDef       : TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
      Dummy_Attr : TREE := CONST_VOID;
   begin
      -- P3-3.16: Unwrap renamed/derived subprogram chains before taking Subprogram'Address!
      Unwrap_Subp_Def (Ctx, PDef, Dummy_Attr);
      pragma Unreferenced (Dummy_Attr);

      if not Is_Void_Tree (PDef) and then KIND (PDef) in CLASS_SUBPROG_NAME then
         -- LRM 13.7.2: Subprogram'Address (including RTL generic instantiations like Unchecked_Conversion)
         declare
            UD_A        : constant TREE := D (SM_UNIT_DESC, PDef);
            Is_RTL_Inst : Boolean := False;
         begin
            if not Is_Void_Tree (UD_A) and then KIND (UD_A) = DN_INSTANTIATION then
               declare
                  GN_A    : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UD_A)));
                  GName_U : Unbounded_String := Null_Unbounded_String;
               begin
                  if not Is_Void_Tree (GN_A) then
                     GName_U := To_Unbounded_String (Sym_Name (GN_A));
                  end if;
                  if (To_String (GName_U) = "UNCHECKED_CONVERSION" or else To_String (GName_U) = "UNCHECKED_DEALLOCATION")
                    and then Is_Predefined_Top_Decl (GN_A)
                  then
                     Is_RTL_Inst := True;
                  end if;
               end;
            end if;
            if Is_RTL_Inst then
               return Make_Attr_Scalar
                 (Emit_Unique_Sym_Addr (Ctx, "ada_rtl_subp_addr_", Tree_Key (PDef)), "i64", ET, 8);
            end if;
         end;
         declare
            SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, PDef);
            FA : constant String := Next_Reg (Ctx.E, "fa");
            R  : constant String := Next_Reg (Ctx.E, "ad");
         begin
            Emit_Inst (Ctx.E, FA & " = addr " & To_String (SI.Pir_Name));
            Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & FA);
            return Make_Attr_Scalar (R, "i64", ET, 8);
         end;
      elsif not Is_Void_Tree (PDef) and then KIND (PDef) = DN_PACKAGE_ID then
         -- P3-6.8 (LRM 13.7.2): Package'Address returns non-zero unique package symbol address
         return Make_Attr_Scalar
           (Emit_Unique_Sym_Addr (Ctx, "ada_pkg_addr_" & Qualified_Ada_Name (PDef) & "_", Tree_Key (PDef),
              Include_Inst => False),
            "i64", ET, 8);
      elsif not Is_Void_Tree (PDef) and then KIND (PDef) = DN_LABEL_ID then
         -- P3-6.8 (LRM 13.7.2): Label'Address returns non-zero unique label symbol address
         return Make_Attr_Scalar
           (Emit_Unique_Sym_Addr (Ctx, "ada_lbl_addr_", Tree_Key (PDef)), "i64", ET, 8);
      elsif not Is_Void_Tree (PDef) and then KIND (PDef) = DN_ENTRY_ID then
         -- P3-6.8 & P3-6.10 (LRM 13.7.2, 13.5.1): Entry'Address returns interrupt address or unique entry symbol
         if Entry_Maps.Contains (Ctx.Entries, Tree_Key (PDef)) and then Entry_Maps.Element (Ctx.Entries, Tree_Key (PDef)).Has_Address then
            declare
               AEV : constant Expr_Val := Emit_Expr (Ctx, Entry_Maps.Element (Ctx.Entries, Tree_Key (PDef)).Addr_Exp);
               A64 : constant String := Emit_Int_Convert (Ctx, To_String (AEV.Reg), To_String (AEV.Pir_Type), "i64");
            begin
               return Make_Attr_Scalar (A64, "i64", ET, 8);
            end;
         end if;
         return Make_Attr_Scalar
           (Emit_Unique_Sym_Addr (Ctx, "ada_ent_addr_", Tree_Key (PDef)), "i64", ET, 8);
      end if;

      declare
         PDef_U : TREE := CONST_VOID;
         LV     : Expr_Val;
         R      : constant String := Next_Reg (Ctx.E, "ad");

         function Unwrap_Obj_Renaming_Def (Node : TREE) return TREE is
            Cur : TREE := Node;
            Def : TREE := CONST_VOID;
         begin
            for Hop in 1 .. 16 loop
               while not Is_Void_Tree (Cur) and then KIND (Cur) = DN_PARENTHESIZED loop
                  Cur := D (AS_EXP, Cur);
               end loop;
               exit when Is_Void_Tree (Cur) or else not Is_Non_Component_Object_Name (Ctx, Cur);
               Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur)));
               if not Is_Void_Tree (Def)
                 and then (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
                 and then DB (SM_RENAMES_OBJ, Def)
               then
                  Cur := D (SM_INIT_EXP, Def);
               else
                  exit;
               end if;
            end loop;
            return Def;
         end Unwrap_Obj_Renaming_Def;
      begin
         PDef_U := Unwrap_Obj_Renaming_Def (Pfx);
      -- LRM 8.5(5), 13.7.2(2): scalar constants and IN parameters (and renamings thereof)
      -- share a single stable, SM_REP-encoded backing slot.
      if not Is_Void_Tree (PDef_U) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (PDef_U)) then
         declare
            VK_A : constant Unsigned_32 := Tree_Key (PDef_U);
            V_A  : Var_Info := Var_Maps.Element (Ctx.Vars, VK_A);
         begin
            if V_A.Kind = VK_Const_Int or else V_A.Kind = VK_Const_Float then
               declare
                  SV   : constant Expr_Val := Emit_Var_Ref (Ctx, V_A, PDef_U, Load_Scalar => True);
                  ATi  : constant Type_Info := Get_Type_Info (Ctx, SV.Ada_Type);
                  CSym : constant String := "@ada_caddr_" & Tree_Key_Str (PDef_U) & To_String (Ctx.Gen_Inst_Tag);
                  CA   : constant String := Next_Reg (Ctx.E, "cad");
               begin
                  Add_Global_Decl (Ctx.E, CSym,
                    Format_Data_Zero ("", CSym, To_String (ATi.Pir_Type), Max_Nat (1, ATi.Align)));
                  Emit_Inst (Ctx.E, CA & " = addr " & CSym);
                  if Length (SV.Reg) > 0 and then Length (SV.Pir_Type) > 0 then
                     Cg_Expr_Scalar.Emit_Store_Scalar_Encoded
                       (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), SV.Ada_Type, CA, ATi.Align);
                  end if;
                  Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & CA);
                  return Make_Attr_Scalar (R, "i64", ET, 8);
               end;
            elsif V_A.Kind = VK_Param_Val and then V_A.Owner_Subp = Ctx.Cur_Subp_Key then
               declare
                  SV   : constant Expr_Val := Emit_Var_Ref (Ctx, V_A, PDef_U, Load_Scalar => True);
                  ATi  : constant Type_Info := Get_Type_Info (Ctx, SV.Ada_Type);
                  Slot : Unbounded_String := V_A.Desc_Global;
               begin
                  if Length (Slot) = 0 then
                     Slot := To_Unbounded_String (Next_Reg (Ctx.E, "pads"));
                     Emit_Entry_Alloca (Ctx.E, To_String (Slot) & " = alloca array(" & Img (Max_Nat (1, ATi.Byte_Size)) & ", i8), align " & Img (Max_Nat (1,
                        ATi.Align)));
                     V_A.Desc_Global := Slot;
                     Var_Maps.Replace (Ctx.Vars, VK_A, V_A);
                  end if;
                  if Length (SV.Reg) > 0 and then Length (SV.Pir_Type) > 0 then
                     Cg_Expr_Scalar.Emit_Store_Scalar_Encoded
                       (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), SV.Ada_Type, To_String (Slot), ATi.Align);
                  end if;
                  Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & To_String (Slot));
                  return Make_Attr_Scalar (R, "i64", ET, 8);
               end;
            elsif V_A.Kind = VK_Param_Val and then V_A.Owner_Subp /= Ctx.Cur_Subp_Key and then V_A.Captured_Slot > 0 then
               -- P3-6.8: Uplevel IN parameter has a stable captured slot in parent's static-link frame!
               declare
                  UP : constant String := Emit_Captured_Slot_Ptr (Ctx, V_A.Owner_Subp, V_A.Captured_Slot);
                  LP : constant String := Next_Reg (Ctx.E, "uap");
               begin
                  Emit_Inst (Ctx.E, LP & " = load.ptr " & UP & ", align " & Al_Ptr (Ctx));
                  Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & LP);
                  return Make_Attr_Scalar (R, "i64", ET, 8);
               end;
            end if;
         end;
      end if;

      LV := Emit_LValue (Ctx, Pfx);
      if LV.Kind = EK_Scalar or else Length (LV.Reg) = 0 then
         declare
            ATi  : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
            Slot : constant String := Next_Reg (Ctx.E, "ads");
         begin
            Emit_Entry_Alloca (Ctx.E, Slot & " = alloca array(" & Img (Max_Nat (1, ATi.Byte_Size)) & ", i8), align " & Img (Max_Nat (1, ATi.Align)));
            if Length (LV.Reg) > 0 and then Length (LV.Pir_Type) > 0 then
               Cg_Expr_Scalar.Emit_Store_Scalar_Encoded
                 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), LV.Ada_Type, Slot, ATi.Align);
            end if;
            Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & Slot);
         end;
      elsif LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0 then
         declare
            Byte_Off : constant String := Next_Reg (Ctx.E, "pabo");
            BP       : constant String := Next_Reg (Ctx.E, "pabp");
         begin
            Emit_Inst (Ctx.E, Byte_Off & " = shr.i64 " & To_String (LV.Bit_Idx_Reg) & ", 3");
            Emit_Inst (Ctx.E, BP & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & Byte_Off);
            Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & BP);
         end;
      else
         Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & To_String (LV.Reg));
      end if;
      return Make_Attr_Scalar (R, "i64", ET, 8);
   end;
   end Emit_Address_Attr;

   -- WIDTH attribute for static and dynamic discrete subtypes
   function Emit_Width_Attr
     (Ctx    : Context;
      Pfx    : TREE;
      ET     : TREE;
      PT_Str : String;
      Align  : Natural) return Expr_Val
   is
      TS     : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, Pfx));
      BT     : constant TREE := Subst_Base_Type (Ctx, TS);
      W      : Natural := 0;
      St     : Boolean;
      Lo, Hi : Integer_64;
   begin
      Get_Discrete_Bounds (TS, St, Lo, Hi);
      if not St and then not Is_Void_Tree (TS) then
         declare
            Has_Dyn_W       : Boolean := False;
            Lo64, Hi64      : Unbounded_String;
            SR_PT, LR0, HR0 : Unbounded_String;
            SR_Found        : Boolean;
         begin
            Try_Load_Saved_Range (Ctx, TS, SR_PT, LR0, HR0, SR_Found);
            if SR_Found then
               declare
                  SU : constant Boolean := Is_Unsigned_Scalar (TS, To_String (SR_PT));
               begin
                  Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (LR0), To_String (SR_PT), "i64", Is_Unsigned => SU));
                  Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (HR0), To_String (SR_PT), "i64", Is_Unsigned => SU));
                  Has_Dyn_W := True;
               end;
            elsif not Is_Void_Tree (D (SM_RANGE, TS))
              and then (KIND (D (SM_RANGE, TS)) = DN_RANGE or else KIND (D (SM_RANGE, TS)) = DN_RANGE_ATTRIBUTE)
            then
               declare
                  RT_W, RL_W, RH_W : Unbounded_String;
                  WU               : Boolean;
               begin
                  Emit_Discrete_Range (Ctx, D (SM_RANGE, TS), RT_W, RL_W, RH_W);
                  WU := Is_Unsigned_Scalar (TS, To_String (RT_W));
                  Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RL_W), To_String (RT_W), "i64", Is_Unsigned => WU));
                  Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RH_W), To_String (RT_W), "i64", Is_Unsigned => WU));
                  Has_Dyn_W := True;
               end;
            end if;
            if Has_Dyn_W then
               declare
                  RV : Unbounded_String;
               begin
                  if not Is_Void_Tree (BT) and then KIND (BT) = DN_ENUMERATION then
                     declare
                        PS  : Unbounded_String;
                        Cnt : Natural;
                        PA  : constant String := Next_Reg (Ctx.E, "ewa");
                     begin
                        Ensure_Enum_Tables_Pkg (Ctx, BT, PS, Cnt);
                        Emit_Inst (Ctx.E, PA & " = addr " & To_String (PS));
                        Emit_Call_Or_Invoke (Ctx, "@__ada_enum_width",
                          PA & ", " & Img (Cnt) & ", " & To_String (Lo64) & ", " & To_String (Hi64), "i32", RV, Nounwind => True);
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_int_width", To_String (Lo64) & ", " & To_String (Hi64), "i32", RV, Nounwind => True);
                  end if;
                  return Make_Attr_Scalar
                    (Emit_Int_Convert (Ctx, To_String (RV), "i32", PT_Str), PT_Str, ET, Align);
               end;
            end if;
         end;
      end if;
      if St and then Hi < Lo then
         W := 0;
      elsif Is_Integer_Type (BT) then
         if St then
            declare
               S1 : constant String := A83_Strings.Trim (Integer_64'Image (Lo));
               S2 : constant String := A83_Strings.Trim (Integer_64'Image (Hi));
               L1 : constant Natural := A83_Strings.Sel_Int (Lo >= 0, S1'Length + 1, S1'Length);
               L2 : constant Natural := A83_Strings.Sel_Int (Hi >= 0, S2'Length + 1, S2'Length);
            begin
               W := Max_Nat (L1, L2);
            end;
         else
            W := 11;
         end if;
      elsif not Is_Void_Tree (BT) and then KIND (BT) = DN_ENUMERATION then
         declare
            Lits : SEQ_TYPE := LIST (D (SM_LITERAL_S, BT));
            Lit  : TREE;
            Idx  : Integer_64 := 0;
         begin
            while not IS_EMPTY (Lits) loop
               POP (Lits, Lit);
               if not St or else (Idx >= Lo and then Idx <= Hi) then
                  declare
                     Raw : constant String := Sym_Name (Lit);
                     N   : Natural := Raw'Length;
                  begin
                     if Is_Character_Type (BT) and then Raw'Length >= 2 and then Raw (Raw'First) = '_' then
                        N := Raw'Length - 1;
                     end if;
                     if N > W then W := N; end if;
                  end;
               end if;
               Idx := Idx + 1;
            end loop;
         end;
      else
         W := 11;
      end if;
      return Make_Attr_Scalar
        (Emit_Checked_Int_Attr_Const (Ctx, Integer_64 (W), False, "wd", ET, PT_Str), PT_Str, ET, Align);
   end Emit_Width_Attr;

   -- Real (float & fixed-point) representation attributes:
   -- DIGITS, MANTISSA, EMAX, SAFE_EMAX, MACHINE_*, SMALL, LARGE, EPSILON, SAFE_SMALL, SAFE_LARGE, DELTA, FORE, AFT
   function Emit_Real_Attr
     (Ctx    : Context;
      AName  : String;
      Pfx    : TREE;
      ET     : TREE;
      PT_Str : String;
      Align  : Natural) return Expr_Val
   is
      TS : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, Pfx));
      BT : constant TREE := Subst_Base_Type (Ctx, TS);
   begin
      if AName = "DIGITS" or else AName = "MANTISSA" or else AName = "EMAX"
        or else AName = "SAFE_EMAX" or else AName = "MACHINE_RADIX"
        or else AName = "MACHINE_MANTISSA" or else AName = "MACHINE_EMAX"
        or else AName = "MACHINE_EMIN"
      then
         -- Fixed-point 'MANTISSA (supports static, dynamic, and generic formal fixed types)
         if AName = "MANTISSA" and then Is_Fixed_Type (TS) then
            declare
               BSm   : constant IEEE_Float_64 := Fixed_Small (BT);
               SSm   : constant IEEE_Float_64 := Fixed_Attr_Small (TS);
               Lo64  : Unbounded_String;
               Hi64  : Unbounded_String;
               Has_B : Boolean;
               BSR   : constant String := Next_Reg (Ctx.E, "fbs");
               SSR   : constant String := Next_Reg (Ctx.E, "fss");
               RV    : Unbounded_String;
            begin
               Emit_Fixed_Range_Bounds_I64 (Ctx, TS, BT, Lo64, Hi64, Has_B, Round_Outward => True);
               if not Has_B then
                  declare
                     Max_B : constant Integer := A83_Strings.Sel_Int (Scalar_Bits (BT) <= 32, 31, 63);
                  begin
                     return Make_Attr_Scalar
                       (Emit_Checked_Int_Attr_Const (Ctx, Integer_64 (Max_B), False, "fm", ET, PT_Str),
                        PT_Str, ET, Align);
                  end;
               end if;
               Emit_Inst (Ctx.E, BSR & " = const.f64 " & Format_Float64 (BSm));
               Emit_Inst (Ctx.E, SSR & " = const.f64 " & Format_Float64 (SSm));
               Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mantissa",
                 To_String (Lo64) & ", " & To_String (Hi64) & ", " & BSR & ", " & SSR, "i32", RV, Nounwind => True);
               declare
                  RV64 : constant String := Emit_Int_Convert (Ctx, To_String (RV), "i32", "i64");
               begin
                  return Make_Attr_Scalar
                    (Emit_Checked_I64_Attr_Narrow (Ctx, RV64, ET, PT_Str), PT_Str, ET, Align);
               end;
            end;
         end if;
         declare
            Is32 : constant Boolean := Scalar_Bits (BT) <= 32;
            Digs : Integer := A83_Strings.Sel_Int (Is32, 6, 15);
            Mant : Integer;
            Val  : Integer := 0;
         begin
            if not Is_Void_Tree (TS) and then KIND (TS) = DN_FLOAT
              and then Has_Static_Val (D (SM_ACCURACY, TS))
            then
               Digs := Integer (Eval_Int64 (D (SM_ACCURACY, TS)));
            elsif not Is_Void_Tree (BT) and then KIND (BT) = DN_FLOAT
              and then Has_Static_Val (D (SM_ACCURACY, BT))
            then
               Digs := Integer (Eval_Int64 (D (SM_ACCURACY, BT)));
            end if;
            Mant := Ceil_To_Int (IEEE_Float_64 (Digs) * 3.32192809488736234787) + 1;
            if AName = "DIGITS" then
               Val := Digs;
            elsif AName = "MANTISSA" then
               Val := Mant;
            elsif AName = "EMAX" then
               Val := 4 * Mant;
            elsif AName = "SAFE_EMAX" then
               if Is32 then
                  Val := 125;
               else
                  Val := 1021;
               end if;
            elsif AName = "MACHINE_RADIX" then
               Val := 2;
            elsif AName = "MACHINE_MANTISSA" then
               if Is32 then
                  Val := 24;
               else
                  Val := 53;
               end if;
            elsif AName = "MACHINE_EMAX" then
               if Is32 then
                  Val := 128;
               else
                  Val := 1024;
               end if;
            elsif AName = "MACHINE_EMIN" then
               if Is32 then
                  Val := -125;
               else
                  Val := -1021;
               end if;
            end if;
            return Make_Attr_Scalar
              (Emit_Checked_Int_Attr_Const (Ctx, Integer_64 (Val), False, "fa", ET, PT_Str),
               PT_Str, ET, Align);
         end;

      elsif AName = "SMALL" or else AName = "LARGE" or else AName = "EPSILON"
        or else AName = "SAFE_SMALL" or else AName = "SAFE_LARGE" or else AName = "DELTA"
      then
         -- Fixed-point real attributes: DELTA, SMALL, SAFE_SMALL, LARGE, SAFE_LARGE
         if Is_Fixed_Type (TS) then
            if AName = "LARGE" or else AName = "SAFE_LARGE" then
               declare
                  Use_T : TREE := TS;
                  BSm   : constant IEEE_Float_64 := Fixed_Small (BT);
                  SSm   : IEEE_Float_64;
                  Lo64  : Unbounded_String;
                  Hi64  : Unbounded_String;
                  Has_B : Boolean;
                  BSR   : constant String := Next_Reg (Ctx.E, "flbs");
                  SSR   : constant String := Next_Reg (Ctx.E, "flss");
                  Ticks : Unbounded_String;
               begin
                  if AName = "SAFE_LARGE" then
                     Use_T := BT;
                     SSm   := BSm;
                  else
                     SSm   := Fixed_Attr_Small (TS);
                  end if;
                  Emit_Fixed_Range_Bounds_I64 (Ctx, Use_T, BT, Lo64, Hi64, Has_B, Round_Outward => True);
                  if not Has_B then
                     declare
                        Max_T : constant Integer_64 := A83_Strings.Sel_I64 (Scalar_Bits (BT) <= 32, 2147483647, Integer_64'Last);
                        LR    : constant String := Next_Reg (Ctx.E, "fll");
                     begin
                        Emit_Inst (Ctx.E, LR & " = const.i64 " & Img (Long_Integer (Max_T)));
                        Lo64 := To_Unbounded_String (LR);
                        Hi64 := To_Unbounded_String (LR);
                     end;
                  end if;
                  Emit_Inst (Ctx.E, BSR & " = const.f64 " & Format_Float64 (BSm));
                  Emit_Inst (Ctx.E, SSR & " = const.f64 " & Format_Float64 (SSm));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_large_ticks",
                    To_String (Lo64) & ", " & To_String (Hi64) & ", " & BSR & ", " & SSR, "i64", Ticks, Nounwind => True);
                  if Is_Fixed_Type (ET) then
                     declare
                        ET_Sm : constant IEEE_Float_64 := Fixed_Small (ET);
                     begin
                        if ET_Sm = BSm then
                           return Make_Attr_Scalar
                             (Emit_Checked_I64_Attr_Narrow (Ctx, To_String (Ticks), ET, PT_Str), PT_Str, ET, Align);
                        else
                           declare
                              Fl : constant String := Next_Reg (Ctx.E, "flf");
                              Sc : constant String := Next_Reg (Ctx.E, "fls");
                           begin
                              Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & To_String (Ticks));
                              Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (BSm));
                              return Make_Attr_Scalar
                                (Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, Sc, "f64", ET, PT_Str), PT_Str, ET, Align);
                           end;
                        end if;
                     end;
                  elsif PT_Str = "f32" or else PT_Str = "f64" then
                     declare
                        Fl : constant String := Next_Reg (Ctx.E, "flf");
                        Sc : constant String := Next_Reg (Ctx.E, "fls");
                     begin
                        Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & To_String (Ticks));
                        Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (BSm));
                        return Make_Attr_Scalar
                          (Emit_Scalar_Coerce (Ctx, Sc, "f64", PT_Str), PT_Str, ET, Align);
                     end;
                  else
                     declare
                        Sm_Ok      : Boolean;
                        Sm_N, Sm_D : Unsigned_64;
                        R_Out      : Unbounded_String;
                        Done       : Boolean := False;
                     begin
                        Fixed_Small_Rational_U64 (BT, Sm_Ok, Sm_N, Sm_D);
                        if Sm_Ok then
                           Cg_Expr_Scalar.Try_Emit_Fixed_Rational_Scale_I64
                             (Ctx, To_String (Ticks), Sm_N, U64_One, Sm_D, U64_One, PT_Str, ET, Ctx.Enable_Checks, R_Out, Done);
                        end if;
                        if Done then
                           return Make_Attr_Scalar (To_String (R_Out), PT_Str, ET, Align);
                        else
                           declare
                              MinB, MaxB : Long_Integer;
                              Sc         : constant String := Cg_Expr_Scalar.Emit_Fixed_Ticks_To_F64 (Ctx, To_String (Ticks), BT, "fl");
                           begin
                              Cg_Expr_Scalar.Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
                              declare
                                 V64 : constant String :=
                                   Cg_Expr_Scalar.Emit_F64_To_I64_Round (Ctx, Sc, Img (MinB), Img (MaxB), Ctx.Enable_Checks);
                              begin
                                 return Make_Attr_Scalar
                                   (Emit_Int_Convert (Ctx, V64, "i64", PT_Str), PT_Str, ET, Align);
                              end;
                           end;
                        end if;
                     end;
                  end if;
               end;
            else
               declare
                  FV : IEEE_Float_64;
               begin
                  if AName = "DELTA" then
                     if not Is_Void_Tree (TS) and then KIND (TS) = DN_FIXED and then Has_Static_Val (D (SM_ACCURACY, TS)) then
                        FV := Fixed_Delta (TS);
                     else
                        FV := Fixed_Delta (BT);
                     end if;
                  elsif AName = "SAFE_SMALL" then
                     FV := Fixed_Small (BT);
                  else -- SMALL
                     if not Is_Void_Tree (TS) and then KIND (TS) = DN_FIXED
                       and then (Has_Static_Val (D (CD_IMPL_SMALL, TS)) or else Has_Static_Val (D (SM_ACCURACY, TS)))
                     then
                        FV := Fixed_Attr_Small (TS);
                     else
                        FV := Fixed_Small (BT);
                     end if;
                  end if;
                  return Emit_Static_F64_Attr (Ctx, FV, ET, PT_Str, Align, "fxa");
               end;
            end if;
         end if;

         declare
            Is32 : constant Boolean :=
              Scalar_Bits (BT) <= 32
              or else (not Is_Void_Tree (BT) and then KIND (BT) = DN_FLOAT
                       and then Has_Static_Val (D (SM_ACCURACY, BT))
                       and then Eval_Int64 (D (SM_ACCURACY, BT)) <= 6);
            Digs : Integer := A83_Strings.Sel_Int (Is32, 6, 15);
            BDig : Integer := A83_Strings.Sel_Int (Is32, 6, 15);
            Mant : Integer;
            BMnt : Integer;
            FV   : IEEE_Float_64 := 0.0;
         begin
            if not Is_Void_Tree (TS) and then KIND (TS) = DN_FLOAT
              and then Has_Static_Val (D (SM_ACCURACY, TS))
            then
               Digs := Integer (Eval_Int64 (D (SM_ACCURACY, TS)));
            end if;
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_FLOAT
              and then Has_Static_Val (D (SM_ACCURACY, BT))
            then
               BDig := Integer (Eval_Int64 (D (SM_ACCURACY, BT)));
            end if;
            Mant := Ceil_To_Int (IEEE_Float_64 (Digs) * 3.32192809488736234787) + 1;
            BMnt := Ceil_To_Int (IEEE_Float_64 (BDig) * 3.32192809488736234787) + 1;
            if AName = "SMALL" then
               FV := 2.0 ** (-(4 * Mant) - 1);
            elsif AName = "SAFE_SMALL" then
               declare
                  SE : constant Integer := A83_Strings.Sel_Int (Is32, 125, 1021);
               begin
                  FV := 2.0 ** (-SE - 1);
               end;
            elsif AName = "LARGE" then
               FV := (2.0 ** (4 * Mant)) * (1.0 - 2.0 ** (-Mant));
            elsif AName = "SAFE_LARGE" then
               declare
                  SE : constant Integer := A83_Strings.Sel_Int (Is32, 125, 1021);
               begin
                  FV := (2.0 ** SE) * (1.0 - 2.0 ** (-BMnt));
               end;
            elsif AName = "EPSILON" then
               FV := 2.0 ** (1 - Mant);
            end if;
            return Emit_Static_F64_Attr (Ctx, FV, ET, PT_Str, Align, "fl");
         end;

      elsif AName = "MACHINE_ROUNDS" or else AName = "MACHINE_OVERFLOWS" then
         declare
            Val : constant Integer :=
              A83_Strings.Sel_Int (AName = "MACHINE_ROUNDS" and then not Is_Fixed_Type (TS), 1, 0);
            R   : constant String := Next_Reg (Ctx.E, "mb");
         begin
            Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & Img (Val));
            return Make_Attr_Scalar (R, PT_Str, ET, Align);
         end;

      elsif AName = "AFT" then
         declare
            Del_T : TREE := CONST_VOID;
            Del   : IEEE_Float_64;
            N     : Integer := 1;
            Exact : Boolean := False;
         begin
            if not Is_Void_Tree (TS) and then KIND (TS) = DN_FIXED and then Has_Static_Val (D (SM_ACCURACY, TS)) then
               Del_T := D (SM_ACCURACY, TS);
               Del   := Fixed_Delta (TS);
            else
               if not Is_Void_Tree (BT) and then KIND (BT) = DN_FIXED then
                  Del_T := D (SM_ACCURACY, BT);
               end if;
               Del := Fixed_Delta (BT);
            end if;
            declare
               Exact_N : constant Integer := Fixed_Delta_Aft_Exact (Del_T);
            begin
               if Exact_N > 0 then
                  N := Exact_N;
                  Exact := True;
               end if;
            end;
            if not Exact then
               declare
                  P10 : IEEE_Float_64 := 10.0;
               begin
                  while N < 38 and then (P10 * Del) < (1.0 - 1.0E-14) loop
                     N := N + 1;
                     P10 := P10 * 10.0;
                  end loop;
               end;
            end if;
            return Make_Attr_Scalar
              (Emit_Checked_Int_Attr_Const (Ctx, Integer_64 (N), False, "fa", ET, PT_Str), PT_Str, ET, Align);
         end;

      else -- FORE
         declare
            BSm        : constant IEEE_Float_64 := Fixed_Small (BT);
            Sm_Ok      : Boolean;
            Sm_N, Sm_D : Integer_64;
            Lo64, Hi64 : Unbounded_String;
            Has_B      : Boolean;
            RV         : Unbounded_String;
         begin
            Fixed_Small_Rational (BT, Sm_Ok, Sm_N, Sm_D);
            Emit_Fixed_Range_Bounds_I64 (Ctx, TS, BT, Lo64, Hi64, Has_B);
            if not Has_B then
               declare
                  Is32  : constant Boolean := Scalar_Bits (BT) <= 32;
                  Min_T : constant Integer_64 := A83_Strings.Sel_I64 (Is32, -2147483648, Integer_64'First);
                  Max_T : constant Integer_64 := A83_Strings.Sel_I64 (Is32, 2147483647, Integer_64'Last);
                  LR    : constant String := Next_Reg (Ctx.E, "ffl");
                  HR    : constant String := Next_Reg (Ctx.E, "ffh");
               begin
                  Emit_Inst (Ctx.E, LR & " = const.i64 " & Img (Long_Integer (Min_T)));
                  Emit_Inst (Ctx.E, HR & " = const.i64 " & Img (Long_Integer (Max_T)));
                  Lo64 := To_Unbounded_String (LR);
                  Hi64 := To_Unbounded_String (HR);
               end;
            end if;
            if Sm_Ok then
               Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_fore_rat",
                 To_String (Lo64) & ", " & To_String (Hi64) & ", " &
                 Img (Long_Integer (Sm_N)) & ", " & Img (Long_Integer (Sm_D)), "i32", RV, Nounwind => True);
            else
               declare
                  BSR : constant String := Next_Reg (Ctx.E, "ffbs");
               begin
                  Emit_Inst (Ctx.E, BSR & " = const.f64 " & Format_Float64 (BSm));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_fore",
                    To_String (Lo64) & ", " & To_String (Hi64) & ", " & BSR, "i32", RV, Nounwind => True);
               end;
            end if;
            declare
               RV64 : constant String := Emit_Int_Convert (Ctx, To_String (RV), "i32", "i64");
            begin
               return Make_Attr_Scalar
                 (Emit_Checked_I64_Attr_Narrow (Ctx, RV64, ET, PT_Str), PT_Str, ET, Align);
            end;
         end;
      end if;
   end Emit_Real_Attr;

   -- Miscellaneous attributes: CONSTRAINED, POSITION, FIRST_BIT, LAST_BIT, CALLABLE, TERMINATED, COUNT, STORAGE_SIZE
   function Emit_Misc_Attr
     (Ctx    : Context;
      AName  : String;
      Pfx    : TREE;
      ET     : TREE;
      PT_Str : String;
      Align  : Natural) return Expr_Val
   is
   begin
      if AName = "CONSTRAINED" then
         declare
            Is_Con : Boolean := True;
            PD     : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
            TS     : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, Pfx));
         begin
            if not Is_Void_Tree (PD) and then KIND (PD) in CLASS_TYPE_NAME then
               -- Type'CONSTRAINED (LRM 3.7.4(3)): False for unconstrained private/formal type
               -- (with discriminants or generic formal private instantiated with unconstrained array/record)
               declare
                  Raw_T         : constant TREE := Resolve_Attr_Prefix_Type (Ctx, Pfx);
                  Is_Formal_Sub : constant Boolean :=
                    not Is_Void_Tree (Raw_T) and then Tree_Maps.Contains (Ctx.Generic_Subst, Tree_Key (Raw_T));
               begin
                  if not Is_Formal_Sub and then not Is_Void_Tree (Raw_T)
                    and then (KIND (Raw_T) = DN_PRIVATE or else KIND (Raw_T) = DN_L_PRIVATE)
                    and then (Is_Void_Tree (D (SM_DISCRIMINANT_S, Raw_T))
                              or else IS_EMPTY (LIST (D (SM_DISCRIMINANT_S, Raw_T))))
                  then
                     Is_Con := True;
                  elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_ARRAY then
                     Is_Con := False;
                  elsif not Is_Void_Tree (TS) and then (KIND (TS) = DN_RECORD or else KIND (TS) = DN_PRIVATE or else KIND (TS) = DN_L_PRIVATE) then
                     declare
                        DS : constant TREE := D (SM_DISCRIMINANT_S, TS);
                     begin
                        if not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS)) then
                           Is_Con := False;
                        end if;
                     end;
                  end if;
               end;
            else
               -- P3-3.3: Object'CONSTRAINED evaluates prefix when it may have side effects/null checks (e.g. P.all, F),
               -- but NOT for simple constant names (e.g. deferred constant in package spec before private part: c74208b)!
               declare
                  Unw_Pfx   : TREE := Pfx;
                  PDef      : TREE;
                  Need_Eval : Boolean;
               begin
                  while not Is_Void_Tree (Unw_Pfx) and then KIND (Unw_Pfx) = DN_PARENTHESIZED loop
                     Unw_Pfx := D (AS_EXP, Unw_Pfx);
                  end loop;
                  PDef := Get_Name_Defn (Unw_Pfx);
                  Need_Eval :=
                    (KIND (Pfx) = DN_ALL or else KIND (Pfx) = DN_FUNCTION_CALL or else KIND (Pfx) = DN_NULLARY_CALL or else KIND (Pfx) = DN_INDEXED or else KIND (Pfx) = DN_SLICE
                      or else KIND (Pfx) = DN_SELECTED
                      or else KIND (Pfx) = DN_PARENTHESIZED or else KIND (Pfx) = DN_CONVERSION or else KIND (Pfx) = DN_QUALIFIED)
                    and then (Is_Void_Tree (PDef) or else KIND (PDef) /= DN_CONSTANT_ID);
                  if Need_Eval then
                     declare
                        Dummy_CP : constant Expr_Val := Emit_LValue (Ctx, Pfx);
                        pragma Unreferenced (Dummy_CP);
                     begin
                        null;
                     end;
                  end if;
                  declare
                     Dyn_Con : constant String := Emit_Actual_Constrained (Ctx, Pfx);
                     R_Con   : constant String := Emit_Int_Convert (Ctx, Dyn_Con, "i8", PT_Str);
                  begin
                     return Make_Attr_Scalar (R_Con, PT_Str, ET, Align);
                  end;
               end;
            end if;
            declare
               R : constant String := Next_Reg (Ctx.E, "con");
            begin
               Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & A83_Strings.Sel_Str (Is_Con, "1", "0"));
               return Make_Attr_Scalar (R, PT_Str, ET, Align);
            end;
         end;

      elsif AName = "POSITION" or else AName = "FIRST_BIT" or else AName = "LAST_BIT" then
         declare
            Dummy_Pfx : constant Expr_Val := Emit_LValue (Ctx, Pfx);
            pragma Unreferenced (Dummy_Pfx);
            Des : constant TREE := Pfx;
            Def : TREE := CONST_VOID;
            Val : Integer_64 := 0;
         begin
            if KIND (Des) = DN_SELECTED then
               declare
                  P_Node : constant TREE := D (AS_NAME, Des);
                  D_Node : constant TREE := D (AS_DESIGNATOR, Des);
                  PT     : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, P_Node));
                  P_Rec  : TREE;
                  Dummy  : Type_Info;
               begin
                  if Is_Access_Type (PT) then
                     P_Rec := Subst_Base_Type (Ctx, Subst_Tree (Ctx, D (SM_DESIG_TYPE, PT)));
                  else
                     P_Rec := Subst_Base_Type (Ctx, PT);
                  end if;
                  if not Is_Void_Tree (P_Rec) then
                     Dummy := Get_Type_Info (Ctx, P_Rec);
                  end if;
                  Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D_Node)));
                  -- Check for explicit record representation clause (SM_COMP_REP_S / CD_COMP_UNIT_OFFSET)
                  if not Is_Void_Tree (Def) and then (KIND (Def) = DN_COMPONENT_ID or else KIND (Def) = DN_DISCRIMINANT_ID) then
                     declare
                        CK      : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, P_Rec, Def);
                        Got_Rep : Boolean := False;
                     begin
                        if not Is_Void_Tree (P_Rec) and then KIND (P_Rec) = DN_RECORD then
                           declare
                              RR : constant TREE := D (SM_REPRESENTATION, P_Rec);
                           begin
                              if not Is_Void_Tree (RR) and then KIND (RR) = DN_RECORD_REP then
                                 declare
                                    CRS : constant TREE := D (AS_COMP_REP_S, RR);
                                    CRL : SEQ_TYPE := MAKE;
                                    CR  : TREE;
                                 begin
                                    if not Is_Void_Tree (CRS) then
                                       CRL := LIST (CRS);
                                    end if;
                                    while not IS_EMPTY (CRL) loop
                                       POP (CRL, CR);
                                       if KIND (CR) = DN_COMP_REP then
                                          declare
                                             CN : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, CR))));
                                          begin
                                             if CN = Def or else Sym_Name (CN) = Sym_Name (Def) then
                                                declare
                                                   Pos_E : constant TREE := D (AS_EXP, CR);
                                                   Rng   : constant TREE := D (AS_RANGE, CR);
                                                   Pos_V : Integer_64 := 0;
                                                   FB_V  : Integer_64 := 0;
                                                   LB_V  : Integer_64 := 7;
                                                   Adj   : Integer_64 := 0;
                                                begin
                                                   if Has_Static_Val (Safe_SM_Value (Pos_E)) then
                                                      Pos_V := Eval_Int64 (Safe_SM_Value (Pos_E));
                                                   end if;
                                                   if not Is_Void_Tree (Rng) and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng))) then
                                                      FB_V := Eval_Int64 (Safe_SM_Value (D (AS_EXP1, Rng)));
                                                   end if;
                                                   if not Is_Void_Tree (Rng) and then Has_Static_Val (Safe_SM_Value (D (AS_EXP2, Rng))) then
                                                      LB_V := Eval_Int64 (Safe_SM_Value (D (AS_EXP2, Rng)));
                                                   end if;
                                                   if FB_V >= 0 then
                                                      Adj := FB_V / 8;
                                                   end if;
                                                   if AName = "POSITION" then Val := Pos_V + Adj;
                                                   elsif AName = "FIRST_BIT" then Val := FB_V - Adj * 8;
                                                   else Val := LB_V - Adj * 8;
                                                   end if;
                                                   Got_Rep := True;
                                                end;
                                                exit;
                                             end if;
                                          end;
                                       end if;
                                    end loop;
                                 end;
                              end if;
                           end;
                        end if;
                        if not Got_Rep and then Field_Maps.Contains (Ctx.Fields, CK) then
                           declare
                              FE : constant Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
                           begin
                              if AName = "POSITION" then
                                 Val := Integer_64 (FE.Byte_Offset);
                              elsif AName = "FIRST_BIT" then
                                 if FE.Bit_Size > 0 then
                                    Val := Integer_64 (FE.Bit_Offset);
                                 else
                                    Val := 0;
                                 end if;
                              else
                                 if FE.Bit_Size > 0 then
                                    Val := Integer_64 (FE.Bit_Offset + FE.Bit_Size - 1);
                                 else
                                    declare
                                       Comp_T  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                                       Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
                                    begin
                                       if Comp_TI.Kind = TK_Unconstrained_Array
                                         or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
                                       then
                                          -- RM83 13.7.2(7): dynamic array component 'Last_Bit = First_Bit + Dynamic_Size - 1
                                          declare
                                             Obj_C : constant Expr_Val := Emit_LValue (Ctx, Pfx);
                                             Sz_V  : constant Expr_Val :=
                                               Emit_Dynamic_Array_Size_Attr (Ctx, Comp_TI, False, Obj_C, ET, "i64", 8);
                                             LB64  : constant String := Next_Reg (Ctx.E, "dlb");
                                          begin
                                             Emit_Inst (Ctx.E, LB64 & " = sub.i64 " & To_String (Sz_V.Reg) & ", 1");
                                             return Make_Attr_Scalar
                                               (Emit_Checked_I64_Attr_Narrow (Ctx, LB64, ET, PT_Str), PT_Str, ET, Align);
                                          end;
                                       end if;
                                    end;
                                    Val := Integer_64 (Max_Nat (1, FE.Field_Size) * 8 - 1);
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
            return Make_Attr_Scalar
              (Emit_Checked_Int_Attr_Const (Ctx, Val, False, "rcp", ET, PT_Str), PT_Str, ET, Align);
         end;

      elsif AName = "CALLABLE" or else AName = "TERMINATED" then
         declare
            TV   : constant Expr_Val := Emit_Expr (Ctx, Pfx);
            TReg : Unbounded_String := TV.Reg;
            Fn   : constant String := A83_Strings.Sel_Str (AName = "CALLABLE", "@__ada_task_callable", "@__ada_task_terminated");
            RV   : Unbounded_String;
         begin
            if Is_Access_Type (TV.Ada_Type) then
               -- Access-to-task: null-check and load task handle from heap box (c34007j, cd2a83g)
               declare
                  TH : constant String := Next_Reg (Ctx.E, "ath");
               begin
                  Emit_Null_Check (Ctx, To_String (TReg));
                  Emit_Inst (Ctx.E, TH & " = load.ptr " & To_String (TReg) & ", align " & Al_Ptr (Ctx));
                  TReg := To_Unbounded_String (TH);
               end;
            end if;
            Emit_Call_Or_Invoke (Ctx, Fn, To_String (TReg), "i8", RV, Nounwind => True);
            return Make_Attr_Scalar (To_String (RV), "i8", ET, 1);
         end;

      elsif AName = "COUNT" then
         declare
            E_Node : TREE := Pfx;
            Fam_E  : TREE := CONST_VOID;
            E_Def  : TREE;
            E_Idx  : Unbounded_String := To_Unbounded_String ("0");
            Self_R : Unbounded_String := Ctx.Cur_Task_Reg;
            RV     : Unbounded_String;
         begin
            if KIND (E_Node) = DN_INDEXED then
               declare
                  EL : SEQ_TYPE := LIST (D (AS_EXP_S, E_Node));
               begin
                  if not IS_EMPTY (EL) then POP (EL, Fam_E); end if;
               end;
               E_Node := D (AS_NAME, E_Node);
            elsif KIND (E_Node) = DN_FUNCTION_CALL then
               declare
                  EL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, E_Node));
               begin
                  if not IS_EMPTY (EL) then
                     POP (EL, Fam_E);
                     if KIND (Fam_E) = DN_ASSOC or else KIND (Fam_E) = DN_NAMED then
                        Fam_E := D (AS_EXP, Fam_E);
                     end if;
                  end if;
               end;
               E_Node := D (AS_NAME, E_Node);
            end if;
            E_Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (E_Node)));
            declare
               Target_TK : Unsigned_32 := 0;
            begin
               if Entry_Maps.Contains (Ctx.Entries, Tree_Key (E_Def)) then
                  declare
                     EI : constant Entry_Info := Entry_Maps.Element (Ctx.Entries, Tree_Key (E_Def));
                  begin
                     Target_TK := EI.Task_Key;
                     E_Idx := To_Unbounded_String (Emit_Entry_Index_Reg (Ctx, EI, Fam_E));
                  end;
               end if;
               Self_R := To_Unbounded_String (Emit_Enclosing_Task_Self_By_Key (Ctx, Target_TK));
               Emit_Call_Or_Invoke (Ctx, "@__ada_entry_count", To_String (Self_R) & ", " & To_String (E_Idx), "i32", RV, Nounwind => True);
            end;
            declare
               RV64 : constant String := Emit_Int_Convert (Ctx, To_String (RV), "i32", "i64");
            begin
               return Make_Attr_Scalar
                 (Emit_Checked_I64_Attr_Narrow (Ctx, RV64, ET, PT_Str), PT_Str, ET, Align);
            end;
         end;

      elsif AName = "STORAGE_SIZE" then
         declare
            PD_SS  : constant TREE := Get_Name_Defn (Pfx);
            Is_Obj : constant Boolean :=
              not Is_Type_Prefix (Pfx)
              and then not (not Is_Void_Tree (PD_SS) and then KIND (PD_SS) in CLASS_TYPE_NAME);
            Pfx_T  : TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, Pfx));
         begin
            if Is_Obj then
               if Is_Access_Type (Pfx_T)
                 and then Is_Task_Type (Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T)))
               then
                  -- LRM 9.9 / 4.1: P'Storage_Size for access-to-task object implicitly dereferences P
                  declare
                     EV_SS : constant Expr_Val := Emit_Expr (Ctx, Pfx);
                  begin
                     Emit_Null_Check (Ctx, To_String (EV_SS.Reg));
                     Pfx_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T));
                  end;
               else
                  declare
                     Dummy_SS : constant Expr_Val := Emit_LValue (Ctx, Pfx);
                     pragma Unreferenced (Dummy_SS);
                  begin
                     null;
                  end;
               end if;
            end if;
            declare
               PI : constant Cg_Expr_Alloc.Storage_Pool_Info :=
                 Cg_Expr_Alloc.Resolve_Storage_Pool_Info (Ctx, Pfx_T, Include_Task => True);
            begin
               if PI.Found then
                  declare
                     S64 : constant String := Cg_Expr_Alloc.Emit_Load_Storage_Size_I64 (Ctx, PI, ET);
                  begin
                     return Make_Attr_Scalar
                       (Emit_Checked_I64_Attr_Narrow (Ctx, S64, ET, PT_Str), PT_Str, ET, Align);
                  end;
               end if;
               return Make_Attr_Scalar
                 (Emit_Checked_Int_Attr_Const (Ctx, 65536, False, "ssz", ET, PT_Str), PT_Str, ET, Align);
            end;
         end;

      else
         return Emit_Zero_Attr_Scalar (Ctx, PT_Str, ET, Align, "au");
      end if;
   end Emit_Misc_Attr;

   function Emit_Attribute (Ctx : Context; Node : TREE; Target_Type : TREE) return Expr_Val is
      Attr_Id : constant TREE := D (AS_USED_NAME_ID, Node);
      AName   : constant String := Sym_Name (Attr_Id);
      Pfx     : constant TREE := D (AS_NAME, Node);
      Arg     : constant TREE := D (AS_EXP, Node);
      ET      : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
   begin
      if Is_Void_Tree (ET) or else KIND (ET) = DN_UNIVERSAL_INTEGER or else KIND (ET) = DN_UNIVERSAL_REAL
        or else KIND (ET) = DN_ANY_INTEGER or else KIND (ET) = DN_ANY_REAL
      then
         if not Is_Void_Tree (Target_Type) and then Is_Scalar_Type (Target_Type) then
            ET := Target_Type;
         end if;
      end if;
      declare
         TI           : constant Type_Info := Get_Type_Info (Ctx, ET);
         PT_Str       : constant String := A83_Strings.Sel_Str (To_String (TI.Pir_Type) = "void", "i32", To_String (TI.Pir_Type));
         Pfx_TS_Check : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Attr_Prefix_Type (Ctx, Pfx));
         Skip_Static_Fold : constant Boolean :=
           ((AName = "LARGE" or else AName = "SAFE_LARGE" or else AName = "SMALL"
             or else AName = "SAFE_SMALL" or else AName = "EPSILON")
            and then not Is_Void_Tree (Pfx_TS_Check) and then KIND (Pfx_TS_Check) = DN_FLOAT)
           or else ((Is_Fixed_Type (ET) or else Is_Discrete_Type (ET))
                    and then (AName = "LARGE" or else AName = "SAFE_LARGE")
                    and then Is_Fixed_Type (Pfx_TS_Check))
           or else AName = "MACHINE_OVERFLOWS"
           or else AName = "FORE"
           or else AName = "SIZE"
           or else (not Is_Type_Prefix (Pfx)
                    and then (AName = "FIRST" or else AName = "LAST" or else AName = "LENGTH"
                              or else AName = "ADDRESS"));
      begin
         -- Static value already folded by semphase!
         -- Skip direct f64 decimal decoding for float binary attrs (LARGE/SMALL/SAFE_*/EPSILON)
         -- and fixed-point LARGE/SAFE_LARGE so exact binary/64-bit math is used below.
         if Has_Static_Val (Safe_SM_Value (Node)) and then not Skip_Static_Fold then
            declare
               SV : constant TREE := Safe_SM_Value (Node);
            begin
               if Is_Float_Type (ET) or else Is_Fixed_Type (ET) then
                  return Cg_Expr_Scalar.Emit_Static_Scalar_Value (Ctx, SV, ET, ET, "ac");
               else
                  declare
                     V_I : Integer_64;
                     Ovf : Boolean;
                  begin
                     Eval_Int64_Checked (SV, V_I, Ovf);
                     return Make_Attr_Scalar
                       (Emit_Checked_Int_Attr_Const (Ctx, V_I, Ovf, "ac", ET, PT_Str),
                        PT_Str, ET, TI.Align);
                  end;
               end if;
            end;
         end if;

         if AName = "FIRST" or else AName = "LAST" or else AName = "LENGTH" then
            return Emit_Array_Bounds_Attr (Ctx, AName, Pfx, Arg, ET, PT_Str, TI.Align);
         elsif AName = "POS" or else AName = "VAL" or else AName = "SUCC" or else AName = "PRED" then
            return Emit_Discrete_Attr_Op (Ctx, AName, Resolve_Attr_Prefix_Type (Ctx, Pfx), ET, Arg);
         elsif AName = "SIZE" then
            return Emit_Size_Attr (Ctx, Pfx, ET, PT_Str, TI.Align);
         elsif AName = "ADDRESS" then
            return Emit_Address_Attr (Ctx, Pfx, ET);
         elsif AName = "WIDTH" then
            return Emit_Width_Attr (Ctx, Pfx, ET, PT_Str, TI.Align);
         elsif AName = "DIGITS" or else AName = "MANTISSA" or else AName = "EMAX"
           or else AName = "SAFE_EMAX" or else AName = "MACHINE_RADIX"
           or else AName = "MACHINE_MANTISSA" or else AName = "MACHINE_EMAX"
           or else AName = "MACHINE_EMIN" or else AName = "SMALL" or else AName = "LARGE"
           or else AName = "EPSILON" or else AName = "SAFE_SMALL" or else AName = "SAFE_LARGE"
           or else AName = "DELTA" or else AName = "MACHINE_ROUNDS"
           or else AName = "MACHINE_OVERFLOWS" or else AName = "FORE" or else AName = "AFT"
         then
            return Emit_Real_Attr (Ctx, AName, Pfx, ET, PT_Str, TI.Align);
         else
            return Emit_Misc_Attr (Ctx, AName, Pfx, ET, PT_Str, TI.Align);
         end if;
      end;
   end Emit_Attribute;

end Cg_Expr_Attr;
