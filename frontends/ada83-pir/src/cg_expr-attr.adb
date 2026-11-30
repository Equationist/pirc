-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Strings.Fixed;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;

package body Cg_Expr.Attr is

   function Emit_Attribute (Ctx : in out Context; Node : TREE; Target_Type : TREE) return Expr_Val is
      Attr_Id : constant TREE := D (AS_USED_NAME_ID, Node);
      AName   : constant String := Sym_Name (Attr_Id);
      Pfx     : constant TREE := D (AS_NAME, Node);
      Arg     : constant TREE := D (AS_EXP, Node);
      ET      : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
      Res     : Expr_Val;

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

      function Emit_Fixed_Bound_I64
        (Expr_Node     : TREE;
         Base_T        : TREE;
         Round_Outward : Boolean := False) return String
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
               Eval_Fixed_Ticks_Exact_Checked (SV, Base_T, Sc, Ovf, Force_64 => True, Round_Outward => Round_Outward);
               pragma Unreferenced (Ovf);
               Emit_Inst (Ctx.E, R & " = const.i64 " & Img (Long_Long_Integer (Sc)));
               return R;
            end;
         end if;
         declare
            EV : constant Expr_Val := Emit_Expr (Ctx, Expr_Node, Base_T);
            PT : constant String := To_String (EV.Pir_Type);
         begin
            if PT = "f32" or else PT = "f64" then
               return Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV.Reg), PT, Base_T, "i64");
            else
               return Emit_Int_Convert (Ctx, To_String (EV.Reg), PT, "i64");
            end if;
         end;
      end Emit_Fixed_Bound_I64;

      procedure Emit_Fixed_Range_Bounds_I64
        (Use_T         : TREE;
         BT            : TREE;
         Lo64          : out Unbounded_String;
         Hi64          : out Unbounded_String;
         Has_Bounds    : out Boolean;
         Round_Outward : Boolean := False)
      is
         Rng : constant TREE := (if not Is_Void_Tree (Use_T) then D (SM_RANGE, Use_T) else CONST_VOID);
         SR_PT, L0, H0 : Unbounded_String;
      begin
         Lo64 := Null_Unbounded_String;
         Hi64 := Null_Unbounded_String;
         Has_Bounds := False;
         if not Round_Outward and then Try_Load_Saved_Range (Ctx, Use_T, SR_PT, L0, H0) then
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
               Lo64 := To_Unbounded_String (Emit_Fixed_Bound_I64 (D (AS_EXP1, Rng), BT, Round_Outward => Round_Outward));
               Hi64 := To_Unbounded_String (Emit_Fixed_Bound_I64 (D (AS_EXP2, Rng), BT, Round_Outward => Round_Outward));
            end if;
            Has_Bounds := True;
         elsif Round_Outward and then Try_Load_Saved_Range (Ctx, Use_T, SR_PT, L0, H0) then
            Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L0), To_String (SR_PT), "i64"));
            Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (H0), To_String (SR_PT), "i64"));
            Has_Bounds := True;
         end if;
      end Emit_Fixed_Range_Bounds_I64;

      function Resolve_Prefix_Type (P : TREE) return TREE is
      begin
         if Is_Void_Tree (P) then
            return CONST_VOID;
         elsif KIND (P) = DN_ATTRIBUTE then
            if Sym_Name (D (AS_USED_NAME_ID, P)) = "BASE" then
               return Subst_Base_Type (Ctx, Resolve_Prefix_Type (D (AS_NAME, P)));
            end if;
            return Subst_Tree (Ctx, D (SM_EXP_TYPE, P));
         elsif KIND (P) = DN_SELECTED then
            declare
               Df : constant TREE := D (SM_DEFN, D (AS_DESIGNATOR, P));
            begin
               if not Is_Void_Tree (Df) and then KIND (Df) in CLASS_TYPE_NAME then
                  return Subst_Tree (Ctx, D (SM_TYPE_SPEC, Df));
               elsif not Is_Void_Tree (Df) and then KIND (Df) in CLASS_OBJECT_NAME then
                  return Subst_Tree (Ctx, D (SM_OBJ_TYPE, Df));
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
            declare
               Df : constant TREE := Get_Name_Defn (P);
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
      end Resolve_Prefix_Type;
   begin
      if Is_Void_Tree (ET) or else KIND (ET) = DN_UNIVERSAL_INTEGER or else KIND (ET) = DN_UNIVERSAL_REAL
        or else KIND (ET) = DN_ANY_INTEGER or else KIND (ET) = DN_ANY_REAL
      then
         if not Is_Void_Tree (Target_Type) and then Is_Scalar_Type (Target_Type) then
            ET := Target_Type;
         end if;
      end if;
      declare
         TI : constant Type_Info := Get_Type_Info (Ctx, ET);
         PT_Str : constant String := (if To_String (TI.Pir_Type) = "void" then "i32" else To_String (TI.Pir_Type));
         Pfx_TS_Check : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
         Skip_Static_Fold : constant Boolean :=
           ((AName = "LARGE" or else AName = "SAFE_LARGE" or else AName = "SMALL"
             or else AName = "SAFE_SMALL" or else AName = "EPSILON")
            and then not Is_Void_Tree (Pfx_TS_Check) and then KIND (Pfx_TS_Check) = DN_FLOAT)
           or else ((Is_Fixed_Type (ET) or else Is_Discrete_Type (ET))
                    and then (AName = "LARGE" or else AName = "SAFE_LARGE")
                    and then Is_Fixed_Type (Pfx_TS_Check))
           or else AName = "MACHINE_OVERFLOWS"
           or else AName = "FORE"
           or else (not Is_Type_Prefix (Pfx)
                    and then (AName = "FIRST" or else AName = "LAST" or else AName = "LENGTH"
                              or else AName = "SIZE" or else AName = "ADDRESS"));

          -- Emit an integer attribute constant with PIR width bounds checking (prevents invalid const.i8/i16/i32)
          function Emit_Checked_Int_Attr_Const
            (Val   : Integer_64;
             Ovf   : Boolean;
             Reg_P : String) return String
          is
             MinB, MaxB : Long_Long_Integer;
             R          : constant String := Next_Reg (Ctx.E, Reg_P);
          begin
             Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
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
                Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & Format_Int_Imm_For_Pir (Val, PT_Str));
             end if;
             return R;
          end Emit_Checked_Int_Attr_Const;

          -- Narrow a signed i64 runtime attribute value to PT_Str with base-type overflow checks
          function Emit_Checked_I64_Attr_Narrow (V64_Reg : String) return String is
          begin
             if Ctx.Enable_Checks and then Int_Bits_Of_Pir (PT_Str) < 64 then
                Emit_Range_Check (Ctx, V64_Reg, "i64", Subst_Base_Type (Ctx, ET));
                declare
                   MinB, MaxB : Long_Long_Integer;
                   Lt  : constant String := Next_Reg (Ctx.E, "alt");
                   Gt  : constant String := Next_Reg (Ctx.E, "agt");
                   Bad : constant String := Next_Reg (Ctx.E, "abd");
                begin
                   Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
                   Emit_Inst (Ctx.E, Lt & " = cmp_lt_s.i64 " & V64_Reg & ", " & Img (MinB));
                   Emit_Inst (Ctx.E, Gt & " = cmp_gt_s.i64 " & V64_Reg & ", " & Img (MaxB));
                   Emit_Inst (Ctx.E, Bad & " = or.i8 " & Lt & ", " & Gt);
                   Emit_Check_Fail_If (Ctx, Bad);
                end;
             end if;
             return Emit_Int_Convert (Ctx, V64_Reg, "i64", PT_Str);
          end Emit_Checked_I64_Attr_Narrow;
      begin
         -- Static value already folded by semphase!
         -- Skip direct f64 decimal decoding for float binary attrs (LARGE/SMALL/SAFE_*/EPSILON)
         -- and fixed-point LARGE/SAFE_LARGE so exact binary/64-bit math is used below.
         if Has_Static_Val (Safe_SM_Value (Node)) and then not Skip_Static_Fold then
            declare
               SV : constant TREE := Safe_SM_Value (Node);
            begin
               if Is_Float_Type (ET) or else Is_Fixed_Type (ET) then
                  return Emit_Static_Scalar_Value (Ctx, SV, ET, ET, "ac");
               else
                  declare
                     V_I : Integer_64;
                     Ovf : Boolean;
                  begin
                     Eval_Int64_Checked (SV, V_I, Ovf);
                     Res.Kind     := EK_Scalar;
                     Res.Ada_Type := ET;
                     Res.Pir_Type := To_Unbounded_String (PT_Str);
                     Res.Align    := TI.Align;
                     Res.Reg      := To_Unbounded_String (Emit_Checked_Int_Attr_Const (V_I, Ovf, "ac"));
                  end;
                  return Res;
               end if;
            end;
         end if;

         -- Array / Scalar attributes: FIRST, LAST, LENGTH
         if AName = "FIRST" or else AName = "LAST" or else AName = "LENGTH" then
            declare
               Dim : Natural := 1;
            begin
               if not Is_Void_Tree (Arg) and then Has_Static_Val (Safe_SM_Value (Arg)) then
                  Dim := Natural (Eval_Int64 (Safe_SM_Value (Arg)));
               end if;
               -- Check if prefix is a type mark (including T'BASE and Pkg.T!)
               if Is_Type_Prefix (Pfx) then
                  declare
                     TS : constant TREE := Resolve_Prefix_Type (Pfx);
                     St : Boolean;
                     Lo, Hi : Integer_64;
                  begin
                     if Is_Discrete_Type (TS) then
                        Get_Discrete_Bounds (TS, St, Lo, Hi);
                        if St then
                           declare
                              Val : constant Integer_64 := (if AName = "FIRST" then Lo else Hi);
                           begin
                              Res.Kind := EK_Scalar;
                              Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Val, False, "tb"));
                              Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                              return Res;
                           end;
                        else
                           -- Dynamic subtype bounds (check Saved_Type_Ranges first for c36204c, then DN_RANGE / DN_RANGE_ATTRIBUTE!)
                           declare
                              RTS : constant TREE := Subst_Resolve_Type (Ctx, TS);
                              Rng : constant TREE := D (SM_RANGE, RTS);
                           begin
                              declare
                                 SR_PT, L0, H0 : Unbounded_String;
                              begin
                                 if Try_Load_Saved_Range (Ctx, RTS, SR_PT, L0, H0) then
                                    declare
                                       RV0 : constant String := (if AName = "FIRST" then To_String (L0) else To_String (H0));
                                    begin
                                       Res.Kind := EK_Scalar;
                                       Res.Reg  := To_Unbounded_String
                                         (Emit_Scalar_Coerce (Ctx, RV0, To_String (SR_PT), PT_Str,
                                            Is_Unsigned => Is_Unsigned_Scalar (TS, To_String (SR_PT))));
                                       Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                       return Res;
                                    end;
                                 end if;
                              end;
                              if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                                 declare
                                    E_Bound : constant TREE := (if AName = "FIRST" then D (AS_EXP1, Rng) else D (AS_EXP2, Rng));
                                    BV : constant Expr_Val := Emit_Expr (Ctx, E_Bound, ET);
                                 begin
                                    Res.Kind := EK_Scalar;
                                    Res.Reg := To_Unbounded_String
                                      (Emit_Scalar_Coerce (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), PT_Str,
                                         Is_Unsigned => Is_Unsigned_Scalar (BV.Ada_Type, To_String (BV.Pir_Type))));
                                    Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                    return Res;
                                 end;
                              elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE_ATTRIBUTE then
                                 declare
                                    RT_U, Lo_U, Hi_U : Unbounded_String;
                                 begin
                                    Emit_Discrete_Range (Ctx, Rng, RT_U, Lo_U, Hi_U);
                                    declare
                                       Pick : constant String := (if AName = "FIRST" then To_String (Lo_U) else To_String (Hi_U));
                                    begin
                                       Res.Kind := EK_Scalar;
                                       Res.Reg  := To_Unbounded_String
                                         (Emit_Scalar_Coerce (Ctx, Pick, To_String (RT_U), PT_Str,
                                            Is_Unsigned => Is_Unsigned_Scalar (TS, To_String (RT_U))));
                                       Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                       return Res;
                                    end;
                                 end;
                              else
                                 declare
                                    R : constant String := Next_Reg (Ctx.E, "dbz");
                                 begin
                                    Emit_Inst (Ctx.E, R & " = const." & PT_Str & (if PT_Str = "f32" or else PT_Str = "f64" then " 0.0" else " 0"));
                                    Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                                    Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                    return Res;
                                 end;
                              end if;
                           end;
                        end if;
                     elsif Is_Float_Type (Subst_Resolve_Type (Ctx, TS)) or else Is_Fixed_Type (Subst_Resolve_Type (Ctx, TS)) then
                        declare
                           RTS : constant TREE := Subst_Resolve_Type (Ctx, TS);
                           Rng : constant TREE := D (SM_RANGE, RTS);
                           R   : constant String := Next_Reg (Ctx.E, "rfb");
                        begin
                           -- P3-2.11: load saved dynamic real subtype bounds without re-evaluating side effects!
                           declare
                              SR_PT, L0, H0 : Unbounded_String;
                           begin
                              if Try_Load_Saved_Range (Ctx, RTS, SR_PT, L0, H0) then
                                 declare
                                    SV_R : constant String := (if AName = "FIRST" then To_String (L0) else To_String (H0));
                                 begin
                                    Res.Kind := EK_Scalar;
                                    Res.Reg  := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, SV_R, To_String (SR_PT), PT_Str));
                                    Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                    return Res;
                                 end;
                              end if;
                           end;
                           if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                              declare
                                 E_B : constant TREE := (if AName = "FIRST" then D (AS_EXP1, Rng) else D (AS_EXP2, Rng));
                              begin
                                 if Is_Fixed_Type (RTS) then
                                    declare
                                       B64 : constant String := Emit_Fixed_Bound_I64 (E_B, Subst_Base_Type (Ctx, RTS));
                                    begin
                                       Res.Kind := EK_Scalar;
                                       Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (B64));
                                       Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                       return Res;
                                    end;
                                 else
                                    if Has_Static_Val (Safe_SM_Value (E_B)) then
                                       Res.Kind := EK_Scalar;
                                       Res.Reg := To_Unbounded_String
                                         (Emit_Float_Const_Safe (Ctx, Eval_Float64 (Safe_SM_Value (E_B)), PT_Str, "rfb"));
                                       Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                       return Res;
                                    end if;
                                    declare
                                       BV : constant Expr_Val := Emit_Expr (Ctx, E_B, ET);
                                    begin
                                       Res.Kind := EK_Scalar;
                                       Res.Reg := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), PT_Str));
                                       Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                       return Res;
                                    end;
                                 end if;
                              end;
                           end if;
                           -- Void SM_RANGE (e.g. Float'Base'First / Fix'Base'Last): emit base machine bounds
                           declare
                              RBT  : constant TREE := Subst_Base_Type (Ctx, RTS);
                              Is32 : constant Boolean := Scalar_Bits (RBT) <= 32;
                           begin
                              Res.Kind := EK_Scalar;
                              Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                              if Is_Float_Type (RTS) and then (PT_Str = "f32" or else PT_Str = "f64") then
                                 declare
                                    Lim : constant IEEE_Float_64 :=
                                      (if Is32 then 3.4028234663852886E+38 else 1.7976931348623157E+308);
                                    FV  : constant IEEE_Float_64 := (if AName = "FIRST" then -Lim else Lim);
                                 begin
                                    Res.Reg := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, FV, PT_Str, "rfb"));
                                    return Res;
                                 end;
                              elsif Is_Fixed_Type (RTS) then
                                 declare
                                    Val : constant Integer_64 :=
                                      (if AName = "FIRST"
                                       then (if Is32 then -2147483648 else Integer_64'First)
                                       else (if Is32 then 2147483647 else Integer_64'Last));
                                 begin
                                    Res.Reg := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Val, False, "rfb"));
                                    return Res;
                                 end;
                              end if;
                              Emit_Inst (Ctx.E, R & " = const." & PT_Str & (if PT_Str = "f32" or else PT_Str = "f64" then " 0.0" else " 0"));
                              Res.Reg := To_Unbounded_String (R);
                              return Res;
                           end;
                        end;
                     elsif Is_Constrained_Array (TS) then
                        declare
                           ATI : constant Type_Info := Get_Type_Info (Ctx, TS);
                        begin
                           if Dim <= ATI.NDims and then ATI.Dims (Dim).Is_Static then
                              declare
                                 LoV  : constant Integer_64 := ATI.Dims (Dim).First;
                                 HiV  : constant Integer_64 := ATI.Dims (Dim).Last;
                                 Val  : Integer_64 := 0;
                                 Ovf  : Boolean := False;
                              begin
                                 if AName = "FIRST" then
                                    Val := LoV;
                                 elsif AName = "LAST" then
                                    Val := HiV;
                                 elsif HiV >= LoV then
                                    declare
                                       Diff : constant Unsigned_64 := Unsigned_64'Mod (HiV) - Unsigned_64'Mod (LoV);
                                    begin
                                       if Diff >= Unsigned_64 (Integer_64'Last) then
                                          Ovf := True;
                                       else
                                          Val := Integer_64 (Diff + 1);
                                       end if;
                                    end;
                                 else
                                    Val := 0;
                                 end if;
                                 Res.Kind := EK_Scalar;
                                 Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Val, Ovf, "ab"));
                                 Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                                 return Res;
                              end;
                           elsif Dim <= ATI.NDims then
                              declare
                                 F_R, L_R : Unbounded_String;
                              begin
                                 Emit_Index_Bounds (Ctx, ATI.Dims (Dim).Idx_Type, F_R, L_R);
                                 Res.Kind := EK_Scalar; Res.Ada_Type := ET;
                                 Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Align := TI.Align;
                                 if AName = "FIRST" then
                                    Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F_R), "i64", PT_Str));
                                 elsif AName = "LAST" then
                                    Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L_R), "i64", PT_Str));
                                 else
                                    declare
                                       L64 : constant String := Emit_Dim_Len_Checked_I64 (Ctx, To_String (F_R), To_String (L_R));
                                    begin
                                       Res.Reg := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (L64));
                                    end;
                                 end if;
                                 return Res;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;

               -- Array object prefix (including access-to-array dereference!)
               declare
                  AV : Expr_Val := Emit_LValue (Ctx, Pfx);
                  F_R, L_R : Unbounded_String;
               begin
                  Emit_Deref_Access_Val (Ctx, AV, Pfx, Unpack_Uncon_Arr => True);
                  Get_Array_Dim_Bounds (Ctx, AV, Dim, F_R, L_R);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := ET;
                  Res.Pir_Type := To_Unbounded_String (PT_Str);
                  Res.Align    := TI.Align;
                  if AName = "FIRST" then
                     Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F_R), "i64", PT_Str));
                  elsif AName = "LAST" then
                     Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L_R), "i64", PT_Str));
                  else
                     declare
                        L64 : constant String := Emit_Dim_Len_Checked_I64 (Ctx, To_String (F_R), To_String (L_R));
                     begin
                        Res.Reg := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (L64));
                     end;
                  end if;
                  return Res;
               end;
            end;

         elsif AName = "POS" or else AName = "VAL" or else AName = "SUCC" or else AName = "PRED" then
            return Emit_Discrete_Attr_Op (Ctx, AName, Resolve_Prefix_Type (Pfx), ET, Arg);

         elsif AName = "SIZE" then
            declare
               TS   : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
               BT   : constant TREE := Subst_Base_Type (Ctx, TS);
               PTI  : constant Type_Info := Get_Type_Info (Ctx, TS);
               Bits : Natural := PTI.Byte_Size * 8;
               R    : constant String := Next_Reg (Ctx.E, "sz");
               Is_Type_Pfx : Boolean := False;
               Explicit_Sz : Natural := 0;
               Obj_Pfx     : Expr_Val;

               function Extract_Size_Attr (T : TREE) return Natural is
                  V : TREE;
               begin
                  if Is_Void_Tree (T) then return 0; end if;
                  if KIND (T) in CLASS_SCALAR then
                     V := D (CD_IMPL_SIZE, T);
                     if Has_Static_Val (V) then
                        declare
                           IV : constant Integer_64 := Eval_Int64 (V);
                        begin
                           if IV > 0 and then IV < 1_000_000 then
                              return Natural (IV);
                           end if;
                        end;
                     end if;
                  elsif KIND (T) = DN_TASK_SPEC
                    or else KIND (T) in CLASS_UNCONSTRAINED
                  then
                     V := D (SM_SIZE, T);
                     if Has_Static_Val (V) then
                        declare
                           IV : constant Integer_64 := Eval_Int64 (V);
                        begin
                           if IV > 0 and then IV < 1_000_000 then
                              return Natural (IV);
                           end if;
                        end;
                     end if;
                  elsif KIND (T) in DN_CONSTRAINED_ARRAY | DN_CONSTRAINED_RECORD then
                     declare
                        BT : constant TREE := D (SM_BASE_TYPE, T);
                     begin
                        if not Is_Void_Tree (BT) and then KIND (BT) in CLASS_UNCONSTRAINED then
                           V := D (SM_SIZE, BT);
                           if Has_Static_Val (V) then
                              declare
                                 IV : constant Integer_64 := Eval_Int64 (V);
                              begin
                                 if IV > 0 and then IV < 1_000_000 then
                                    return Natural (IV);
                                 end if;
                              end;
                           end if;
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
                     while B < 63 and then (Shift_Left (Unsigned_64 (1), B) - 1) < Unsigned_64 (Hi) loop
                        B := B + 1;
                     end loop;
                     return B;
                  else
                     -- Signed two's complement: -(2^(B-1)) .. 2^(B-1)-1
                     while B < 64 loop
                        declare
                           Pos_Max : constant Integer_64 := Integer_64 (Shift_Left (Unsigned_64 (1), B - 1) - 1);
                           Neg_Min : constant Integer_64 := -Pos_Max - 1;
                        begin
                           exit when Lo >= Neg_Min and then Hi <= Pos_Max;
                        end;
                        B := B + 1;
                     end loop;
                     return B;
                  end if;
               end Min_Discrete_Bits;
            begin
               declare
                  PD : constant TREE := Get_Name_Defn (Pfx);
               begin
                  if not Is_Void_Tree (PD) and then KIND (PD) in CLASS_TYPE_NAME then
                     Is_Type_Pfx := True;
                  elsif Is_Type_Prefix (Pfx) then
                     Is_Type_Pfx := True;
                  end if;
               Explicit_Sz := Extract_Size_Attr (TS);
               if Explicit_Sz = 0 then
                  Explicit_Sz := Extract_Size_Attr (BT);
               end if;

               if Is_Type_Pfx then
                  if Is_Discrete_Type (TS) then
                     declare
                        St, BSt : Boolean;
                        Lo, Hi, BLo, BHi : Integer_64;
                        TS_Sz : constant Natural := Extract_Size_Attr (TS);
                        BT_Sz : constant Natural := Extract_Size_Attr (BT);
                        Rep_Lo, Rep_Hi : Integer_64;
                     begin
                        Get_Discrete_Bounds (TS, St, Lo, Hi);
                        Get_Discrete_Bounds (BT, BSt, BLo, BHi);
                        Rep_Lo := Lo;
                        Rep_Hi := Hi;
                        -- Honor custom enumeration SM_REP codes when computing minimal bits for enum 'Size
                        if St and then KIND (TS) = DN_ENUMERATION then
                           declare
                              Cur_E : TREE := BT;
                           begin
                              for Step in 1 .. 16 loop
                                 exit when Is_Void_Tree (Cur_E) or else KIND (Cur_E) /= DN_ENUMERATION;
                                 declare
                                    LS : constant TREE := D (SM_LITERAL_S, Cur_E);
                                 begin
                                    if not Is_Void_Tree (LS) and then not IS_EMPTY (LIST (LS)) then
                                       declare
                                          LL  : SEQ_TYPE := LIST (LS);
                                          Lit : TREE;
                                          Has_Any_Rep : Boolean := False;
                                          Min_R : Integer_64 := Integer_64'Last;
                                          Max_R : Integer_64 := Integer_64'First;
                                       begin
                                          while not IS_EMPTY (LL) loop
                                             POP (LL, Lit);
                                             declare
                                                Pos : constant Integer_64 := Integer_64 (DI (SM_POS, Lit));
                                             begin
                                                if Pos >= Lo and then Pos <= Hi then
                                                   declare
                                                      RV : constant TREE := D (SM_REP, Lit);
                                                      V  : constant Integer_64 :=
                                                        (if Has_Static_Val (RV) then Eval_Int64 (RV) else Pos);
                                                   begin
                                                      if Has_Static_Val (RV) and then V /= Pos then
                                                         Has_Any_Rep := True;
                                                      end if;
                                                      if V < Min_R then Min_R := V; end if;
                                                      if V > Max_R then Max_R := V; end if;
                                                   end;
                                                end if;
                                             end;
                                          end loop;
                                          if Has_Any_Rep and then Min_R <= Max_R then
                                             Rep_Lo := Min_R;
                                             Rep_Hi := Max_R;
                                             exit;
                                          end if;
                                       end;
                                    end if;
                                 end;
                                 Cur_E := Subst_Resolve_Type (Ctx, D (SM_DERIVED, Cur_E));
                              end loop;
                           end;
                        end if;
                        declare
                           First_Named : constant TREE :=
                             (if not Is_Void_Tree (BT) and then not Is_Void_Tree (D (XD_SOURCE_NAME, BT))
                                and then KIND (D (XD_SOURCE_NAME, BT)) in CLASS_TYPE_NAME
                              then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, D (XD_SOURCE_NAME, BT)))
                              else CONST_VOID);
                           FN_St : Boolean := False;
                           FN_Lo, FN_Hi : Integer_64 := 0;
                           Is_Narrower_Sub : Boolean := False;
                        begin
                           if not Is_Void_Tree (First_Named) then
                              Get_Discrete_Bounds (First_Named, FN_St, FN_Lo, FN_Hi);
                           end if;
                           if St and then not Is_Void_Tree (PD) and then KIND (PD) = DN_SUBTYPE_ID then
                              if FN_St then
                                 Is_Narrower_Sub := (Lo > FN_Lo or else Hi < FN_Hi);
                              elsif BSt then
                                 Is_Narrower_Sub := (Lo > BLo or else Hi < BHi);
                              end if;
                           end if;
                           if Is_Narrower_Sub and then (TS_Sz = 0 or else TS_Sz = BT_Sz) then
                              Bits := Min_Discrete_Bits (Rep_Lo, Rep_Hi);
                           elsif TS_Sz > 0 then
                              Bits := TS_Sz;
                           elsif BT_Sz > 0 then
                              Bits := BT_Sz;
                           elsif St then
                              Bits := Min_Discrete_Bits (Rep_Lo, Rep_Hi);
                           end if;
                        end;
                     end;
                  elsif Explicit_Sz > 0 then
                     Bits := Explicit_Sz;
                  elsif PTI.Kind = TK_Constrained_Array and then not PTI.Is_Dynamic and then PTI.Is_Bit_Packed then
                     -- LRM 13.2 / 13.7.2: pragma Pack Boolean array Type'Size = exact element count in bits
                     declare
                        N_Tot : Integer_64 := 1;
                     begin
                        for D_I in 1 .. Natural'Min (PTI.NDims, Max_Array_Dims) loop
                           if PTI.Dims (D_I).Last >= PTI.Dims (D_I).First then
                              N_Tot := N_Tot * (PTI.Dims (D_I).Last - PTI.Dims (D_I).First + 1);
                           else
                              N_Tot := 0;
                           end if;
                        end loop;
                        Bits := Natural (Integer_64'Max (0, N_Tot));
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Integer_64 (Bits), False, "sz"));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  elsif PTI.Kind = TK_Constrained_Array and then PTI.Is_Dynamic then
                     -- Dynamic constrained array subtype T'Size: compute runtime length * elem_bits!
                     declare
                        ETI    : constant Type_Info := Get_Type_Info (Ctx, PTI.Elem_Type);
                        ESz    : constant Natural := Elem_Storage_Size (ETI);
                        ND     : constant Natural := Natural'Max (1, Natural'Min (PTI.NDims, Max_Array_Dims));
                        Fs, Ls : Str_Array_4;
                        Tot64, Byt64 : Unbounded_String;
                        Bits64 : constant String := Next_Reg (Ctx.E, "tszb");
                        OvfB   : constant String := Next_Reg (Ctx.E, "tszo");
                     begin
                        for D_I in 1 .. ND loop
                           Emit_Index_Bounds (Ctx, PTI.Dims (D_I).Idx_Type, Fs (D_I), Ls (D_I));
                        end loop;
                        Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND, ESz, Tot64, Byt64, Is_Bit_Packed => PTI.Is_Bit_Packed);
                        if PTI.Is_Bit_Packed then
                           Res.Kind := EK_Scalar;
                           Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (To_String (Tot64)));
                           Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                           return Res;
                        end if;
                        if Ctx.Enable_Checks then
                           Emit_Inst (Ctx.E, Bits64 & ", " & OvfB & " = mul_ovf_s.i64 " & To_String (Byt64) & ", 8");
                           Emit_Check_Fail_If (Ctx, OvfB);
                        else
                           Emit_Inst (Ctx.E, Bits64 & " = mul.i64 " & To_String (Byt64) & ", 8");
                        end if;
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (Bits64));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  elsif PTI.Kind = TK_Unconstrained_Array then
                     Bits := 16_777_216;
                  end if;
               else
                  -- P3-3.20: Evaluate object prefix ONCE (reuse for dynamic/unconstrained arrays!)
                  Obj_Pfx := Emit_LValue (Ctx, Pfx);
                  -- Object'SIZE must be >= Type'SIZE and >= storage byte size * 8;
                  -- for dynamic or unconstrained array objects, compute length * elem_bits at runtime!
                  if PTI.Kind = TK_Unconstrained_Array
                    or else (PTI.Kind = TK_Constrained_Array and then PTI.Is_Dynamic)
                  then
                     declare
                        AV     : constant Expr_Val := Obj_Pfx;
                        ETI    : constant Type_Info := Get_Type_Info (Ctx, PTI.Elem_Type);
                        ESz    : constant Natural := Elem_Storage_Size (ETI);
                        ND     : constant Natural := Natural'Max (1, Natural'Min (PTI.NDims, Max_Array_Dims));
                        Fs, Ls : Str_Array_4;
                        Tot64, Byt64 : Unbounded_String;
                        Bits64 : constant String := Next_Reg (Ctx.E, "dszb");
                        OvfB   : constant String := Next_Reg (Ctx.E, "dszo");
                     begin
                        for D_I in 1 .. ND loop
                           Get_Array_Dim_Bounds (Ctx, AV, D_I, Fs (D_I), Ls (D_I));
                        end loop;
                        Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND, ESz, Tot64, Byt64, Is_Bit_Packed => PTI.Is_Bit_Packed);
                        if Ctx.Enable_Checks then
                           Emit_Inst (Ctx.E, Bits64 & ", " & OvfB & " = mul_ovf_s.i64 " & To_String (Byt64) & ", 8");
                           Emit_Check_Fail_If (Ctx, OvfB);
                        else
                           Emit_Inst (Ctx.E, Bits64 & " = mul.i64 " & To_String (Byt64) & ", 8");
                        end if;
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (Bits64));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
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
                     if not Is_Void_Tree (Def_S) and then KIND (Def_S) in DN_COMPONENT_ID | DN_DISCRIMINANT_ID then
                        declare
                           PR_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, D (AS_NAME, Pfx)));
                           Rec_T : constant TREE :=
                             (if Is_Access_Type (PR_T) then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, PR_T)) else PR_T);
                           Dummy_RT : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                           pragma Unreferenced (Dummy_RT);
                           FK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Def_S);
                        begin
                           -- P3-6.5: Honor explicit component clause bit width even for wide components (>= natural size)
                           if Ctx.Fields.Contains (FK)
                             and then Ctx.Fields.Element (FK).Has_Explicit_Offset
                             and then Ctx.Fields.Element (FK).Bit_Size > 0
                           then
                              Bits := Ctx.Fields.Element (FK).Bit_Size;
                           end if;
                        end;
                     end if;
                  end;
               elsif Is_Non_Component_Object_Name (Ctx, Pfx) then
                  declare
                     Can_P : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
                  begin
                     if not Is_Void_Tree (Can_P) and then Ctx.Vars.Contains (Tree_Key (Can_P))
                       and then Ctx.Vars.Element (Tree_Key (Can_P)).Is_Bitfield
                     then
                        declare
                           FE_R : constant Field_Entry := Ctx.Vars.Element (Tree_Key (Can_P)).BF_FE;
                        begin
                           if FE_R.Has_Explicit_Offset and then FE_R.Bit_Size > 0 then
                              Bits := FE_R.Bit_Size;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               end if;
               end;
               if Bits = 0 then Bits := 8; end if;
               Res.Kind := EK_Scalar;
               Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Integer_64 (Bits), False, "sz"));
               Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
               return Res;
            end;

         elsif AName = "ADDRESS" then
            declare
               PDef : TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
            begin
               -- P3-3.16: Unwrap renamed/derived subprogram chains before taking Subprogram'Address!
               declare
                  Dummy_Attr : TREE := CONST_VOID;
               begin
                  Unwrap_Subp_Def (Ctx, PDef, Dummy_Attr);
                  pragma Unreferenced (Dummy_Attr);
               end;
               if not Is_Void_Tree (PDef) and then KIND (PDef) in CLASS_SUBPROG_NAME then
                  -- LRM 13.7.2: Subprogram'Address (including RTL generic instantiations like Unchecked_Conversion)
                  declare
                     UD_A : constant TREE := D (SM_UNIT_DESC, PDef);
                     Is_RTL_Inst : Boolean := False;
                  begin
                     if not Is_Void_Tree (UD_A) and then KIND (UD_A) = DN_INSTANTIATION then
                        declare
                           GN_A : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, UD_A)));
                           GName : constant String := (if not Is_Void_Tree (GN_A) then Sym_Name (GN_A) else "");
                        begin
                           if (GName = "UNCHECKED_CONVERSION" or else GName = "UNCHECKED_DEALLOCATION")
                             and then Is_Predefined_Top_Decl (GN_A)
                           then
                              Is_RTL_Inst := True;
                           end if;
                        end;
                     end if;
                     if Is_RTL_Inst then
                        declare
                           Sym : constant String := "@ada_rtl_subp_addr_" & Tree_Key_Str (PDef) & To_String (Ctx.Gen_Inst_Tag);
                           FA  : constant String := Next_Reg (Ctx.E, "rfa");
                           R   : constant String := Next_Reg (Ctx.E, "ad");
                        begin
                           Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 1 { 0 }");
                           Emit_Inst (Ctx.E, FA & " = addr " & Sym);
                           Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & FA);
                           Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
                           return Res;
                        end;
                     end if;
                  end;
                  declare
                     SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, PDef);
                     FA : constant String := Next_Reg (Ctx.E, "fa");
                     R  : constant String := Next_Reg (Ctx.E, "ad");
                  begin
                     Emit_Inst (Ctx.E, FA & " = addr " & To_String (SI.Pir_Name));
                     Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & FA);
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                     Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
                     return Res;
                  end;
               elsif not Is_Void_Tree (PDef) and then KIND (PDef) = DN_PACKAGE_ID then
                  -- P3-6.8 (LRM 13.7.2): Package'Address returns non-zero unique package symbol address
                  declare
                     Sym : constant String := "@ada_pkg_addr_" & Qualified_Ada_Name (PDef) & "_" & Tree_Key_Str (PDef);
                     PA  : constant String := Next_Reg (Ctx.E, "pka");
                     R   : constant String := Next_Reg (Ctx.E, "ad");
                  begin
                     Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 1 { 0 }");
                     Emit_Inst (Ctx.E, PA & " = addr " & Sym);
                     Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & PA);
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                     Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
                     return Res;
                  end;
               elsif not Is_Void_Tree (PDef) and then KIND (PDef) = DN_LABEL_ID then
                  -- P3-6.8 (LRM 13.7.2): Label'Address returns non-zero unique label symbol address
                  declare
                     Sym : constant String := "@ada_lbl_addr_" & Tree_Key_Str (PDef) & To_String (Ctx.Gen_Inst_Tag);
                     LA  : constant String := Next_Reg (Ctx.E, "lba");
                     R   : constant String := Next_Reg (Ctx.E, "ad");
                  begin
                     Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 1 { 0 }");
                     Emit_Inst (Ctx.E, LA & " = addr " & Sym);
                     Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & LA);
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                     Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
                     return Res;
                  end;
               elsif not Is_Void_Tree (PDef) and then KIND (PDef) = DN_ENTRY_ID then
                  -- P3-6.8 & P3-6.10 (LRM 13.7.2, 13.5.1): Entry'Address returns interrupt address or unique entry symbol
                  if Ctx.Entries.Contains (Tree_Key (PDef)) and then Ctx.Entries.Element (Tree_Key (PDef)).Has_Address then
                     declare
                        AEV : constant Expr_Val := Emit_Expr (Ctx, Ctx.Entries.Element (Tree_Key (PDef)).Addr_Exp);
                        A64 : constant String := Emit_Int_Convert (Ctx, To_String (AEV.Reg), To_String (AEV.Pir_Type), "i64");
                     begin
                        Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (A64);
                        Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
                        return Res;
                     end;
                  end if;
                  declare
                     Sym : constant String := "@ada_ent_addr_" & Tree_Key_Str (PDef) & To_String (Ctx.Gen_Inst_Tag);
                     EA  : constant String := Next_Reg (Ctx.E, "ena");
                     R   : constant String := Next_Reg (Ctx.E, "ad");
                  begin
                     Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 1 { 0 }");
                     Emit_Inst (Ctx.E, EA & " = addr " & Sym);
                     Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & EA);
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                     Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
                     return Res;
                  end;
               end if;
            end;
            declare
               LV : constant Expr_Val := Emit_LValue (Ctx, Pfx);
               R  : constant String := Next_Reg (Ctx.E, "ad");
            begin
               if LV.Kind = EK_Scalar or else Length (LV.Reg) = 0 then
                  -- LRM 13.7.2: scalar constants and IN parameters must have a stable address (C'Address = C'Address)
                  declare
                     PDef_A : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
                     Got_Stable : Boolean := False;
                  begin
                     if not Is_Void_Tree (PDef_A) and then Ctx.Vars.Contains (Tree_Key (PDef_A)) then
                        declare
                           VK_A : constant Unsigned_32 := Tree_Key (PDef_A);
                           V_A  : Var_Info := Ctx.Vars.Element (VK_A);
                           ATi  : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                        begin
                           if V_A.Kind = VK_Const_Int or else V_A.Kind = VK_Const_Float then
                              declare
                                 CSym : constant String := "@ada_caddr_" & Tree_Key_Str (PDef_A) & To_String (Ctx.Gen_Inst_Tag);
                                 CA   : constant String := Next_Reg (Ctx.E, "cad");
                              begin
                                 Add_Global_Decl (Ctx.E, CSym,
                                   CSym & " = global " & To_String (ATi.Pir_Type) & " = zeroinit, align " & Img (Natural'Max (1, ATi.Align)));
                                 Emit_Inst (Ctx.E, CA & " = addr " & CSym);
                                 if Length (LV.Reg) > 0 and then Length (LV.Pir_Type) > 0 then
                                    Emit_Inst (Ctx.E, "store." & To_String (LV.Pir_Type) & " " & To_String (LV.Reg) & ", " & CA & ", align " & Img (Natural'Max (1, ATi.Align)));
                                 end if;
                                 Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & CA);
                                 Got_Stable := True;
                              end;
                           elsif V_A.Kind = VK_Param_Val and then V_A.Owner_Subp = Ctx.Cur_Subp_Key then
                              declare
                                 Slot : Unbounded_String := V_A.Desc_Global;
                              begin
                                 if Length (Slot) = 0 then
                                    Slot := To_Unbounded_String (Next_Reg (Ctx.E, "pads"));
                                    Emit_Entry_Alloca (Ctx.E, To_String (Slot) & " = alloca [" & Img (Natural'Max (1, ATi.Byte_Size)) & " x i8], align " & Img (Natural'Max (1, ATi.Align)));
                                    V_A.Desc_Global := Slot;
                                    Ctx.Vars.Replace (VK_A, V_A);
                                 end if;
                                 if Length (LV.Reg) > 0 and then Length (LV.Pir_Type) > 0 then
                                    Emit_Inst (Ctx.E, "store." & To_String (LV.Pir_Type) & " " & To_String (LV.Reg) & ", " & To_String (Slot) & ", align " & Img (Natural'Max (1, ATi.Align)));
                                 end if;
                                 Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & To_String (Slot));
                                 Got_Stable := True;
                              end;
                           elsif V_A.Kind = VK_Param_Val and then V_A.Owner_Subp /= Ctx.Cur_Subp_Key and then V_A.Captured_Slot > 0 then
                              -- P3-6.8: Uplevel IN parameter has a stable captured slot in parent's static-link frame!
                              declare
                                 UP : constant String := Emit_Captured_Slot_Ptr (Ctx, V_A.Owner_Subp, V_A.Captured_Slot);
                                 LP : constant String := Next_Reg (Ctx.E, "uap");
                              begin
                                 Emit_Inst (Ctx.E, LP & " = load.ptr " & UP & ", align 8");
                                 Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & LP);
                                 Got_Stable := True;
                              end;
                           end if;
                        end;
                     end if;
                     if not Got_Stable then
                        declare
                           ATi  : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                           Slot : constant String := Next_Reg (Ctx.E, "ads");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Slot & " = alloca [" & Img (Natural'Max (1, ATi.Byte_Size)) & " x i8], align " & Img (Natural'Max (1, ATi.Align)));
                           if Length (LV.Reg) > 0 and then Length (LV.Pir_Type) > 0 then
                              Emit_Inst (Ctx.E, "store." & To_String (LV.Pir_Type) & " " & To_String (LV.Reg) & ", " & Slot & ", align " & Img (Natural'Max (1, ATi.Align)));
                           end if;
                           Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & Slot);
                        end;
                     end if;
                  end;
               else
                  Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & To_String (LV.Reg));
               end if;
               Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String ("i64"); Res.Ada_Type := ET; Res.Align := 8;
               return Res;
            end;

         elsif AName = "WIDTH" then
            declare
               TS : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
               BT : constant TREE := Subst_Base_Type (Ctx, TS);
               W  : Natural := 0;
               St : Boolean;
               Lo, Hi : Integer_64;
            begin
               Get_Discrete_Bounds (TS, St, Lo, Hi);
               if not St and then not Is_Void_Tree (TS) then
                  declare
                     Has_Dyn_W : Boolean := False;
                     Lo64, Hi64 : Unbounded_String;
                     SR_PT, LR0, HR0 : Unbounded_String;
                  begin
                     if Try_Load_Saved_Range (Ctx, TS, SR_PT, LR0, HR0) then
                        declare
                           SU : constant Boolean := Is_Unsigned_Scalar (TS, To_String (SR_PT));
                        begin
                           Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (LR0), To_String (SR_PT), "i64", Is_Unsigned => SU));
                           Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (HR0), To_String (SR_PT), "i64", Is_Unsigned => SU));
                           Has_Dyn_W := True;
                        end;
                     elsif not Is_Void_Tree (D (SM_RANGE, TS))
                       and then KIND (D (SM_RANGE, TS)) in DN_RANGE | DN_RANGE_ATTRIBUTE
                     then
                        declare
                           RT_W, RL_W, RH_W : Unbounded_String;
                           WU : Boolean;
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
                           Res.Kind := EK_Scalar;
                           Res.Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i32", PT_Str));
                           Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                           return Res;
                        end;
                     end if;
                  end;
               end if;
               if St and then Hi < Lo then
                  W := 0;
               elsif Is_Integer_Type (BT) then
                  if St then
                     declare
                        S1 : constant String := Ada.Strings.Fixed.Trim (Integer_64'Image (Lo), Ada.Strings.Both);
                        S2 : constant String := Ada.Strings.Fixed.Trim (Integer_64'Image (Hi), Ada.Strings.Both);
                        L1 : constant Natural := (if Lo >= 0 then S1'Length + 1 else S1'Length);
                        L2 : constant Natural := (if Hi >= 0 then S2'Length + 1 else S2'Length);
                     begin
                        W := Natural'Max (L1, L2);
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
                              N   : constant Natural :=
                                (if Is_Character_Type (BT) and then Raw'Length >= 2 and then Raw (Raw'First) = '_'
                                 then Raw'Length - 1
                                 else Raw'Length);
                           begin
                              if N > W then W := N; end if;
                           end;
                        end if;
                        Idx := Idx + 1;
                     end loop;
                  end;
               else
                  W := 11;
               end if;
               Res.Kind := EK_Scalar;
               Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Integer_64 (W), False, "wd"));
               Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
               return Res;
            end;

         elsif AName = "DIGITS" or else AName = "MANTISSA" or else AName = "EMAX"
           or else AName = "SAFE_EMAX" or else AName = "MACHINE_RADIX"
           or else AName = "MACHINE_MANTISSA" or else AName = "MACHINE_EMAX"
           or else AName = "MACHINE_EMIN"
         then
            declare
               TS   : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
               BT   : constant TREE := Subst_Base_Type (Ctx, TS);
            begin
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
                     Emit_Fixed_Range_Bounds_I64 (TS, BT, Lo64, Hi64, Has_B, Round_Outward => True);
                     if not Has_B then
                        declare
                           Max_B : constant Integer := (if Scalar_Bits (BT) <= 32 then 31 else 63);
                        begin
                           Res.Kind := EK_Scalar;
                           Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Integer_64 (Max_B), False, "fm"));
                           Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                           return Res;
                        end;
                     end if;
                     Emit_Inst (Ctx.E, BSR & " = const.f64 " & Format_Float64 (BSm));
                     Emit_Inst (Ctx.E, SSR & " = const.f64 " & Format_Float64 (SSm));
                     Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mantissa",
                       To_String (Lo64) & ", " & To_String (Hi64) & ", " & BSR & ", " & SSR, "i32", RV, Nounwind => True);
                     declare
                        RV64 : constant String := Emit_Int_Convert (Ctx, To_String (RV), "i32", "i64");
                     begin
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (RV64));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  end;
               end if;
                declare
                   Is32 : constant Boolean := Scalar_Bits (BT) <= 32;
                   Digs : Integer := (if Is32 then 6 else 15);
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
                   Mant := Integer (IEEE_Float_64'Ceiling (IEEE_Float_64 (Digs) * 3.32192809488736234787)) + 1;
                  if AName = "DIGITS" then
                     Val := Digs;
                  elsif AName = "MANTISSA" then
                     Val := Mant;
                  elsif AName = "EMAX" then
                     Val := 4 * Mant;
                  elsif AName = "SAFE_EMAX" then
                     Val := (if Is32 then 125 else 1021);
                  elsif AName = "MACHINE_RADIX" then
                     Val := 2;
                  elsif AName = "MACHINE_MANTISSA" then
                     Val := (if Is32 then 24 else 53);
                  elsif AName = "MACHINE_EMAX" then
                     Val := (if Is32 then 128 else 1024);
                  elsif AName = "MACHINE_EMIN" then
                     Val := (if Is32 then -125 else -1021);
                  end if;
                  Res.Kind := EK_Scalar;
                  Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Integer_64 (Val), False, "fa"));
                  Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                  return Res;
               end;
            end;

         elsif AName = "SMALL" or else AName = "LARGE" or else AName = "EPSILON"
           or else AName = "SAFE_SMALL" or else AName = "SAFE_LARGE" or else AName = "DELTA"
         then
            declare
               TS   : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
               BT   : constant TREE := Subst_Base_Type (Ctx, TS);
            begin
               -- Fixed-point real attributes: DELTA, SMALL, SAFE_SMALL, LARGE, SAFE_LARGE
               if Is_Fixed_Type (TS) then
                  if AName = "LARGE" or else AName = "SAFE_LARGE" then
                     declare
                        Use_T : constant TREE := (if AName = "SAFE_LARGE" then BT else TS);
                        BSm   : constant IEEE_Float_64 := Fixed_Small (BT);
                        SSm   : constant IEEE_Float_64 := (if AName = "SAFE_LARGE" then BSm else Fixed_Attr_Small (TS));
                        Lo64  : Unbounded_String;
                        Hi64  : Unbounded_String;
                        Has_B : Boolean;
                        BSR   : constant String := Next_Reg (Ctx.E, "flbs");
                        SSR   : constant String := Next_Reg (Ctx.E, "flss");
                        Ticks : Unbounded_String;
                     begin
                        Emit_Fixed_Range_Bounds_I64 (Use_T, BT, Lo64, Hi64, Has_B, Round_Outward => True);
                        if not Has_B then
                           declare
                              Max_T : constant Integer_64 := (if Scalar_Bits (BT) <= 32 then 2147483647 else Integer_64'Last);
                              LR    : constant String := Next_Reg (Ctx.E, "fll");
                           begin
                              Emit_Inst (Ctx.E, LR & " = const.i64 " & Img (Long_Long_Integer (Max_T)));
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
                                 Res.Kind := EK_Scalar;
                                 Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (To_String (Ticks)));
                              else
                                 declare
                                    Fl : constant String := Next_Reg (Ctx.E, "flf");
                                    Sc : constant String := Next_Reg (Ctx.E, "fls");
                                 begin
                                    Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & To_String (Ticks));
                                    Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (BSm));
                                    Res.Kind := EK_Scalar;
                                    Res.Reg  := To_Unbounded_String (Emit_F64_To_Fixed_Ticks (Ctx, Sc, "f64", ET, PT_Str));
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
                              Res.Kind := EK_Scalar;
                              Res.Reg  := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, Sc, "f64", PT_Str));
                           end;
                        else
                           declare
                              Sm_Ok : Boolean;
                              Sm_N, Sm_D : Integer_64;
                              Chk   : constant String := (if Ctx.Enable_Checks then "1" else "0");
                              MinB, MaxB : Long_Long_Integer;
                              V64   : Unbounded_String;
                           begin
                              Fixed_Small_Rational (BT, Sm_Ok, Sm_N, Sm_D);
                              Get_Pir_Int_Bounds (PT_Str, Is_Unsigned_Scalar (ET, PT_Str), MinB, MaxB);
                              if Sm_Ok and then not (Sm_N = 1 and then Sm_D = 1) then
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_i64",
                                   To_String (Ticks) & ", 1, " &
                                   Img (Long_Long_Integer (Sm_N)) & ", " & Img (Long_Long_Integer (Sm_D)) & ", " &
                                   Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                                 Res.Kind := EK_Scalar;
                                 Res.Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", PT_Str));
                              elsif Sm_Ok then
                                 Res.Kind := EK_Scalar;
                                 Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (To_String (Ticks)));
                              else
                                 declare
                                    Fl : constant String := Next_Reg (Ctx.E, "flf");
                                    Sc : constant String := Next_Reg (Ctx.E, "fls");
                                 begin
                                    Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & To_String (Ticks));
                                    Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (BSm));
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                                      Sc & ", " & Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                                    Res.Kind := EK_Scalar;
                                    Res.Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", PT_Str));
                                 end;
                              end if;
                           end;
                        end if;
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  else
                     declare
                        FV : IEEE_Float_64;
                        R  : constant String := Next_Reg (Ctx.E, "fxa");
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
                        if PT_Str = "f32" or else PT_Str = "f64" then
                           Res.Kind := EK_Scalar;
                           Res.Reg := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, FV, PT_Str, "fxa"));
                           Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                           return Res;
                        elsif Is_Fixed_Type (ET) then
                           declare
                              ET_Sm : constant IEEE_Float_64 := Fixed_Small (ET);
                              ET_B  : constant Natural := Int_Bits_Of_Pir (PT_Str);
                              Min_I : constant Integer_64 :=
                                (if ET_B >= 64 then Integer_64'First
                                 else -(Integer_64 (Shift_Left (Unsigned_64 (1), ET_B - 1))));
                              Max_I : constant Integer_64 :=
                                (if ET_B >= 64 then Integer_64'Last
                                 else Integer_64 (Shift_Left (Unsigned_64 (1), ET_B - 1) - 1));
                              FVal  : constant IEEE_Float_64 := (if ET_Sm > 0.0 then FV / ET_Sm else 0.0);
                              Sc    : Integer_64 := 0;
                              Ovf   : Boolean := False;
                           begin
                              if FV = ET_Sm then
                                 Sc := 1;
                              elsif not FVal'Valid then
                                 Ovf := True;
                              else
                                 declare
                                    Rnd : constant IEEE_Float_64 := IEEE_Float_64'Rounding (FVal);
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
                                    Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                                    Emit_Label (Ctx.E, Next_Label (Ctx.E, "fxao_u"));
                                 end if;
                                 Sc := 0;
                              end if;
                              Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & Format_Int_Imm_For_Pir (Sc, PT_Str));
                           end;
                        elsif Is_Integer_Type (ET) then
                           declare
                              FR : constant String := Emit_Float_Const_Safe (Ctx, FV, "f64", "fxai");
                              IR : constant String := Emit_Typed_Scalar_Convert (Ctx, FR, CONST_VOID, "f64", ET, PT_Str, Check_Range => True);
                           begin
                              Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (IR);
                              Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                              return Res;
                           end;
                        else
                           Emit_Inst (Ctx.E, R & " = const." & PT_Str & (if PT_Str = "f32" or else PT_Str = "f64" then " 0.0" else " 0"));
                        end if;
                        Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  end if;
               end if;

               declare
                  Is32 : constant Boolean :=
                    Scalar_Bits (BT) <= 32
                    or else (not Is_Void_Tree (BT) and then KIND (BT) = DN_FLOAT
                             and then Has_Static_Val (D (SM_ACCURACY, BT))
                             and then Eval_Int64 (D (SM_ACCURACY, BT)) <= 6);
                  Digs : Integer := (if Is32 then 6 else 15);
                  BDig : Integer := (if Is32 then 6 else 15);
                  Mant : Integer;
                  BMnt : Integer;
                  FV   : IEEE_Float_64 := 0.0;
                  R    : constant String := Next_Reg (Ctx.E, "fl");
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
                  Mant := Integer (IEEE_Float_64'Ceiling (IEEE_Float_64 (Digs) * 3.32192809488736234787)) + 1;
                  BMnt := Integer (IEEE_Float_64'Ceiling (IEEE_Float_64 (BDig) * 3.32192809488736234787)) + 1;
                  if AName = "SMALL" then
                     FV := 2.0 ** (-(4 * Mant) - 1);
                  elsif AName = "SAFE_SMALL" then
                     declare
                        SE : constant Integer := (if Is32 then 125 else 1021);
                     begin
                        FV := 2.0 ** (-SE - 1);
                     end;
                  elsif AName = "LARGE" then
                     FV := (2.0 ** (4 * Mant)) * (1.0 - 2.0 ** (-Mant));
                  elsif AName = "SAFE_LARGE" then
                     declare
                        SE : constant Integer := (if Is32 then 125 else 1021);
                     begin
                        FV := (2.0 ** SE) * (1.0 - 2.0 ** (-BMnt));
                     end;
                  elsif AName = "EPSILON" then
                     FV := 2.0 ** (1 - Mant);
                  end if;
                  if PT_Str = "f32" or else PT_Str = "f64" then
                     Res.Kind := EK_Scalar;
                     Res.Reg := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, FV, PT_Str, "fl"));
                     Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                     return Res;
                  elsif Is_Fixed_Type (ET) then
                     declare
                        FR  : constant String := Next_Reg (Ctx.E, "flf");
                     begin
                        Emit_Inst (Ctx.E, FR & " = const.f64 " & Format_Float64 (FV));
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_F64_To_Fixed_Ticks (Ctx, FR, "f64", ET, PT_Str));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  elsif Is_Integer_Type (ET) then
                     declare
                        FR : constant String := Emit_Float_Const_Safe (Ctx, FV, "f64", "flai");
                        IR : constant String := Emit_Typed_Scalar_Convert (Ctx, FR, CONST_VOID, "f64", ET, PT_Str, Check_Range => True);
                     begin
                        Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (IR);
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  else
                     Emit_Inst (Ctx.E, R & " = const." & PT_Str & " 0");
                  end if;
                  Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                  Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                  return Res;
               end;
            end;

         elsif AName = "MACHINE_ROUNDS" or else AName = "MACHINE_OVERFLOWS" then
            declare
               Pfx_TS : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
               Val : constant Integer :=
                 (if AName = "MACHINE_ROUNDS" and then not Is_Fixed_Type (Pfx_TS) then 1 else 0);
               R   : constant String := Next_Reg (Ctx.E, "mb");
            begin
               Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & Img (Val));
               Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
               return Res;
            end;

         elsif AName = "CONSTRAINED" then
            declare
               Is_Con : Boolean := True;
               PD     : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Pfx)));
               TS     : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
            begin
               if not Is_Void_Tree (PD) and then KIND (PD) in CLASS_TYPE_NAME then
                  -- Type'CONSTRAINED (LRM 3.7.4(3)): False for unconstrained private/formal type
                  -- (with discriminants or generic formal private instantiated with unconstrained array/record)
                  declare
                     Raw_T : constant TREE := Resolve_Prefix_Type (Pfx);
                     Is_Formal_Sub : constant Boolean :=
                       not Is_Void_Tree (Raw_T) and then Ctx.Generic_Subst.Contains (Tree_Key (Raw_T));
                  begin
                     if not Is_Formal_Sub and then not Is_Void_Tree (Raw_T)
                       and then KIND (Raw_T) in DN_PRIVATE | DN_L_PRIVATE
                       and then (Is_Void_Tree (D (SM_DISCRIMINANT_S, Raw_T))
                                 or else IS_EMPTY (LIST (D (SM_DISCRIMINANT_S, Raw_T))))
                     then
                        Is_Con := True;
                     elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_ARRAY then
                        Is_Con := False;
                     elsif not Is_Void_Tree (TS) and then KIND (TS) in DN_RECORD | DN_PRIVATE | DN_L_PRIVATE then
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
                     Unw_Pfx : TREE := Pfx;
                     PDef    : TREE;
                     Need_Eval : Boolean;
                  begin
                     while not Is_Void_Tree (Unw_Pfx) and then KIND (Unw_Pfx) = DN_PARENTHESIZED loop
                        Unw_Pfx := D (AS_EXP, Unw_Pfx);
                     end loop;
                     PDef := Get_Name_Defn (Unw_Pfx);
                     Need_Eval :=
                       KIND (Pfx) in DN_ALL | DN_FUNCTION_CALL | DN_NULLARY_CALL | DN_INDEXED | DN_SLICE
                                   | DN_SELECTED | DN_PARENTHESIZED | DN_CONVERSION | DN_QUALIFIED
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
                        Dyn_Con  : constant String := Emit_Actual_Constrained (Ctx, Pfx);
                        R_Con    : constant String := Emit_Int_Convert (Ctx, Dyn_Con, "i8", PT_Str);
                     begin
                        Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R_Con);
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  end;
               end if;
               declare
                  R : constant String := Next_Reg (Ctx.E, "con");
               begin
                  Emit_Inst (Ctx.E, R & " = const." & PT_Str & " " & (if Is_Con then "1" else "0"));
                  Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                  Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                  return Res;
               end;
            end;

         elsif AName = "POSITION" or else AName = "FIRST_BIT" or else AName = "LAST_BIT" then
            declare
               Dummy_Pfx : constant Expr_Val := Emit_LValue (Ctx, Pfx);
               pragma Unreferenced (Dummy_Pfx);
               Des  : constant TREE := Pfx;
               Def  : TREE := CONST_VOID;
               Val  : Integer_64 := 0;
            begin
               if KIND (Des) = DN_SELECTED then
                  declare
                     P_Node : constant TREE := D (AS_NAME, Des);
                     D_Node : constant TREE := D (AS_DESIGNATOR, Des);
                     PT     : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (P_Node));
                     P_Rec  : constant TREE :=
                       Subst_Base_Type (Ctx, (if Is_Access_Type (PT) then Subst_Tree (Ctx, D (SM_DESIG_TYPE, PT)) else PT));
                     Dummy  : Type_Info;
                     pragma Unreferenced (Dummy);
                  begin
                     if not Is_Void_Tree (P_Rec) then
                        Dummy := Get_Type_Info (Ctx, P_Rec);
                     end if;
                     Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D_Node)));
                     -- Check for explicit record representation clause (SM_COMP_REP_S / CD_COMP_UNIT_OFFSET)
                     if not Is_Void_Tree (Def) and then KIND (Def) in DN_COMPONENT_ID | DN_DISCRIMINANT_ID then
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
                                       CRL : SEQ_TYPE := (if not Is_Void_Tree (CRS) then LIST (CRS) else MAKE);
                                       CR  : TREE;
                                    begin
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
                                                      Pos_V : constant Integer_64 := (if Has_Static_Val (Safe_SM_Value (Pos_E)) then Eval_Int64 (Safe_SM_Value (Pos_E)) else 0);
                                                      FB_V  : constant Integer_64 := (if not Is_Void_Tree (Rng) and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng))) then Eval_Int64 (Safe_SM_Value (D (AS_EXP1, Rng))) else 0);
                                                      LB_V  : constant Integer_64 := (if not Is_Void_Tree (Rng) and then Has_Static_Val (Safe_SM_Value (D (AS_EXP2, Rng))) then Eval_Int64 (Safe_SM_Value (D (AS_EXP2, Rng))) else 7);
                                                      Adj   : constant Integer_64 := (if FB_V >= 0 then FB_V / 8 else 0);
                                                   begin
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
                           if not Got_Rep and then Ctx.Fields.Contains (CK) then
                              declare
                                 FE : constant Field_Entry := Ctx.Fields.Element (CK);
                              begin
                                 if AName = "POSITION" then
                                    Val := Integer_64 (FE.Byte_Offset);
                                 elsif AName = "FIRST_BIT" then
                                    Val := Integer_64 (if FE.Bit_Size > 0 then FE.Bit_Offset else 0);
                                 else
                                    Val := Integer_64 (if FE.Bit_Size > 0 then FE.Bit_Offset + FE.Bit_Size - 1
                                                       else Natural'Max (1, FE.Field_Size) * 8 - 1);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               Res.Kind := EK_Scalar;
               Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Val, False, "rcp"));
               Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
               return Res;
            end;

         elsif AName = "CALLABLE" or else AName = "TERMINATED" then
            declare
               TV   : constant Expr_Val := Emit_Expr (Ctx, Pfx);
               TReg : Unbounded_String := TV.Reg;
               Fn   : constant String := (if AName = "CALLABLE" then "@__ada_task_callable" else "@__ada_task_terminated");
               RV   : Unbounded_String;
            begin
               if Is_Access_Type (TV.Ada_Type) then
                  -- Access-to-task: null-check and load task handle from heap box (c34007j, cd2a83g)
                  declare
                     TH : constant String := Next_Reg (Ctx.E, "ath");
                  begin
                     Emit_Null_Check (Ctx, To_String (TReg));
                     Emit_Inst (Ctx.E, TH & " = load.ptr " & To_String (TReg) & ", align 8");
                     TReg := To_Unbounded_String (TH);
                  end;
               end if;
               Emit_Call_Or_Invoke (Ctx, Fn, To_String (TReg), "i8", RV, Nounwind => True);
               Res.Kind := EK_Scalar; Res.Reg := RV;
               Res.Pir_Type := To_Unbounded_String ("i8"); Res.Ada_Type := ET; Res.Align := 1;
               return Res;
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
                  if Ctx.Entries.Contains (Tree_Key (E_Def)) then
                     declare
                        EI : constant Entry_Info := Ctx.Entries.Element (Tree_Key (E_Def));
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
                  Res.Kind := EK_Scalar;
                  Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (RV64));
                  Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                  return Res;
               end;
            end;

         elsif AName = "FORE" or else AName = "AFT" then
            declare
               TS  : constant TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
               BT  : constant TREE := Subst_Base_Type (Ctx, TS);
            begin
               if AName = "AFT" then
                  declare
                     Del_T : constant TREE :=
                       (if not Is_Void_Tree (TS) and then KIND (TS) = DN_FIXED and then Has_Static_Val (D (SM_ACCURACY, TS))
                        then D (SM_ACCURACY, TS)
                        elsif not Is_Void_Tree (BT) and then KIND (BT) = DN_FIXED
                        then D (SM_ACCURACY, BT)
                        else CONST_VOID);
                     Del   : constant IEEE_Float_64 :=
                       (if not Is_Void_Tree (TS) and then KIND (TS) = DN_FIXED and then Has_Static_Val (D (SM_ACCURACY, TS))
                        then Fixed_Delta (TS) else Fixed_Delta (BT));
                     N     : Integer := 1;
                     Exact : Boolean := False;
                  begin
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
                     Res.Kind := EK_Scalar;
                     Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (Integer_64 (N), False, "fa"));
                     Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                     return Res;
                  end;
               else
                  declare
                     BSm   : constant IEEE_Float_64 := Fixed_Small (BT);
                     Sm_Ok : Boolean;
                     Sm_N, Sm_D : Integer_64;
                     Lo64, Hi64 : Unbounded_String;
                     Has_B : Boolean;
                     RV    : Unbounded_String;
                  begin
                     Fixed_Small_Rational (BT, Sm_Ok, Sm_N, Sm_D);
                     Emit_Fixed_Range_Bounds_I64 (TS, BT, Lo64, Hi64, Has_B);
                     if not Has_B then
                        declare
                           Is32  : constant Boolean := Scalar_Bits (BT) <= 32;
                           Min_T : constant Integer_64 := (if Is32 then -2147483648 else Integer_64'First);
                           Max_T : constant Integer_64 := (if Is32 then 2147483647 else Integer_64'Last);
                           LR    : constant String := Next_Reg (Ctx.E, "ffl");
                           HR    : constant String := Next_Reg (Ctx.E, "ffh");
                        begin
                           Emit_Inst (Ctx.E, LR & " = const.i64 " & Img (Long_Long_Integer (Min_T)));
                           Emit_Inst (Ctx.E, HR & " = const.i64 " & Img (Long_Long_Integer (Max_T)));
                           Lo64 := To_Unbounded_String (LR);
                           Hi64 := To_Unbounded_String (HR);
                        end;
                     end if;
                     if Sm_Ok then
                        Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_fore_rat",
                          To_String (Lo64) & ", " & To_String (Hi64) & ", " &
                          Img (Long_Long_Integer (Sm_N)) & ", " & Img (Long_Long_Integer (Sm_D)), "i32", RV, Nounwind => True);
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
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (RV64));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  end;
               end if;
            end;

         elsif AName = "STORAGE_SIZE" then
            declare
               PD_SS  : constant TREE := Get_Name_Defn (Pfx);
               Is_Obj : constant Boolean :=
                 not Is_Type_Prefix (Pfx)
                 and then not (not Is_Void_Tree (PD_SS) and then KIND (PD_SS) in CLASS_TYPE_NAME);
               Pfx_T  : TREE := Subst_Resolve_Type (Ctx, Resolve_Prefix_Type (Pfx));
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
                  PI : constant Storage_Pool_Info :=
                    Resolve_Storage_Pool_Info (Ctx, Pfx_T, Include_Task => True);
               begin
                  if PI.Found then
                     declare
                        S64 : constant String := Emit_Load_Storage_Size_I64 (Ctx, PI, ET);
                     begin
                        Res.Kind := EK_Scalar;
                        Res.Reg  := To_Unbounded_String (Emit_Checked_I64_Attr_Narrow (S64));
                        Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                        return Res;
                     end;
                  end if;
                  Res.Kind := EK_Scalar;
                  Res.Reg  := To_Unbounded_String (Emit_Checked_Int_Attr_Const (65536, False, "ssz"));
                  Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
                  return Res;
               end;
            end;

         else
            declare
               R : constant String := Next_Reg (Ctx.E, "au");
            begin
               if PT_Str = "f32" or else PT_Str = "f64" then
                  Emit_Inst (Ctx.E, R & " = const." & PT_Str & " 0.0");
               else
                  Emit_Inst (Ctx.E, R & " = const." & PT_Str & " 0");
               end if;
               Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String (PT_Str); Res.Ada_Type := ET; Res.Align := TI.Align;
               return Res;
            end;
         end if;
      end;
   end Emit_Attribute;

end Cg_Expr.Attr;
