-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Checks;
with Cg_Expr_Composite;

package body Cg_Expr_Scalar is

   -- Format an Integer_64 immediate guaranteed to fit in Pir_Ty's verifier range (signed or unsigned).
   -- Preserves exact value whenever in range; otherwise wraps two's-complement to match trunc.<Pir_Ty>.
   function Format_Int_Imm_For_Pir (Val : Integer_64; Pir_Ty : String) return String is
      Bits : constant Natural := Int_Bits_Of_Pir (Pir_Ty);
   begin
      if Bits >= 64 then
         return Img (Long_Integer (Val));
      end if;
      declare
         Sign_B : constant Unsigned_32 := U32_Shl (1, Bits - 1);
         Full_R : constant Long_Integer := Long_Integer (Sign_B) * 2;
      begin
         if Val >= -Long_Integer (Sign_B) and then Val <= Full_R - 1 then
            return Img (Long_Integer (Val));
         end if;
         declare
            Mask : constant Unsigned_32 := Unsigned_32 (Full_R - 1);
            U    : constant Unsigned_32 := U32_And (U32_Mod (Val), Mask);
         begin
            if U >= Sign_B then
               return Img (Long_Integer (U) - Full_R);
            else
               return Img (Long_Integer (U));
            end if;
         end;
      end;
   end Format_Int_Imm_For_Pir;

   function Emit_Int_Const
     (Ctx    : Context;
      Val    : Integer_64;
      Pir_Ty : String;
      Prefix : String := "c") return String
   is
      R : constant String := Next_Reg (Ctx.E, Prefix);
   begin
      Emit_Inst (Ctx.E, R & " = const." & Pir_Ty & " " & Format_Int_Imm_For_Pir (Val, Pir_Ty));
      return R;
   end Emit_Int_Const;

   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural is
   begin
      if Pir_Ty = "i8" then return 8;
      elsif Pir_Ty = "i16" then return 16;
      elsif Pir_Ty = "i32" then return 32;
      else return 64;
      end if;
   end Int_Bits_Of_Pir;

   function Min_Signed_For_Pir (Pir_Ty : String) return Long_Integer is
   begin
      if Pir_Ty = "i8" then return -128;
      elsif Pir_Ty = "i16" then return -32768;
      elsif Pir_Ty = "i32" then return -2147483648;
      else return Long_Integer'First;
      end if;
   end Min_Signed_For_Pir;

   procedure Get_Pir_Int_Bounds
     (Pir_Ty      : String;
      Is_Unsigned : Boolean;
      Min_Val     : out Long_Integer;
      Max_Val     : out Long_Integer)
   is
   begin
      if Is_Unsigned then
         Min_Val := 0;
         if Pir_Ty = "i8" then
            Max_Val := 255;
         elsif Pir_Ty = "i16" then
            Max_Val := 65535;
         elsif Pir_Ty = "i32" then
            Max_Val := 4294967295;
         else
            Max_Val := Long_Integer'Last;
         end if;
      else
         Min_Val := Min_Signed_For_Pir (Pir_Ty);
         if Pir_Ty = "i8" then
            Max_Val := 127;
         elsif Pir_Ty = "i16" then
            Max_Val := 32767;
         elsif Pir_Ty = "i32" then
            Max_Val := 2147483647;
         else
            Max_Val := Long_Integer'Last;
         end if;
      end if;
   end Get_Pir_Int_Bounds;

   function Fits_In_Pir_Ty
     (Val  : Integer_64;
      PT   : String;
      Is_U : Boolean) return Boolean
   is
      MinB, MaxB : Long_Integer;
   begin
      if PT /= "i8" and then PT /= "i16" and then PT /= "i32" then
         return True;
      end if;
      Get_Pir_Int_Bounds (PT, Is_U, MinB, MaxB);
      return Long_Integer (Val) >= MinB and then Long_Integer (Val) <= MaxB;
   end Fits_In_Pir_Ty;

   function Emit_Fixed_Ticks_To_F64
     (Ctx     : Context;
      Val_Reg : String;
      Fixed_T : TREE;
      Prefix  : String := "fx") return String
   is
      RT : constant TREE := Subst_Resolve_Type (Ctx, Fixed_T);
      Fl : constant String := Next_Reg (Ctx.E, Prefix & "f");
      Sc : constant String := Next_Reg (Ctx.E, Prefix & "s");
   begin
      Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & Val_Reg);
      Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (Fixed_Small (RT)));
      return Sc;
   end Emit_Fixed_Ticks_To_F64;

   function Scalar_Needs_Bit_Sign_Ext
     (Ctx : Context;
      T   : TREE;
      TI  : Type_Info) return Boolean
   is
      pragma Unreferenced (TI);
      RT_C    : constant TREE := Subst_Resolve_Type (Ctx, T);
      BT_Comp : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, T);
   begin
      if Is_Integer_Type (RT_C) then
         declare
            St     : Boolean := False;
            Lo, Hi : Integer_64 := 0;
         begin
            Get_Discrete_Bounds (RT_C, St, Lo, Hi);
            if St then
               return Lo < 0;
            end if;
            return not Is_Unsigned_Scalar (RT_C, Pir_Scalar_Type (RT_C));
         end;
      elsif Is_Fixed_Type (RT_C) then
         -- P3-6.1: Sign-extend fixed-point bitfields ONLY when the subtype's lower bound is negative!
         declare
            Rng : TREE := CONST_VOID;
         begin
            if not Is_Void_Tree (RT_C) and then KIND (RT_C) = DN_FIXED then
               Rng := D (SM_RANGE, RT_C);
            end if;
            if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE
              and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng)))
            then
               return Eval_Float64 (Safe_SM_Value (D (AS_EXP1, Rng))) < 0.0;
            end if;
            return True;
         end;
      elsif not Is_Void_Tree (BT_Comp) then
         -- P3-6.2: Sign-extend enum bitfield if its SM_REP codes include negative values!
         return Cg_Expr_Composite.Enum_Rep_Has_Negative (BT_Comp);
      end if;
      return False;
   end Scalar_Needs_Bit_Sign_Ext;

   function Emit_Scalar_Bits_To_I64
     (Ctx : Context;
      Val : Expr_Val;
      T   : TREE;
      TI  : Type_Info) return String
   is
      pragma Unreferenced (TI);
      BT_Comp : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, T);
      PT      : constant String := To_String (Val.Pir_Type);
      VR      : constant String := To_String (Val.Reg);
   begin
      if not Is_Void_Tree (BT_Comp) then
         return Cg_Expr_Composite.Emit_Enum_Pos_To_Rep_I64 (Ctx, BT_Comp, VR, PT);
      elsif PT = "f32" then
         declare
            I32 : constant String := Next_Reg (Ctx.E, "bsi32");
            I64 : constant String := Next_Reg (Ctx.E, "bsi64");
         begin
            Emit_Inst (Ctx.E, I32 & " = bitcast.i32 " & VR);
            Emit_Inst (Ctx.E, I64 & " = zext.i64 " & I32);
            return I64;
         end;
      elsif PT = "f64" then
         declare
            I64 : constant String := Next_Reg (Ctx.E, "bsi64");
         begin
            Emit_Inst (Ctx.E, I64 & " = bitcast.i64 " & VR);
            return I64;
         end;
      elsif PT = "ptr" then
         declare
            I64 : constant String := Next_Reg (Ctx.E, "bsp64");
         begin
            Emit_Inst (Ctx.E, I64 & " = ptrtoint.i64 " & VR);
            return I64;
         end;
      else
         return Emit_Int_Convert (Ctx, VR, PT, "i64",
           Is_Unsigned => Is_Unsigned_Scalar (T, PT));
      end if;
   end Emit_Scalar_Bits_To_I64;

   function Emit_I64_To_Scalar_Bits
     (Ctx       : Context;
      Raw64     : String;
      T         : TREE;
      TI        : Type_Info;
      Bit_Width : Natural := 64) return String
   is
      BT_Comp  : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, T);
      Has_ERep : constant Boolean := not Is_Void_Tree (BT_Comp);
      Masked   : Unbounded_String := To_Unbounded_String (Raw64);
   begin
      if Bit_Width < 64 then
         if Scalar_Needs_Bit_Sign_Ext (Ctx, T, TI) then
            declare
               L_Sh  : constant String := Next_Reg (Ctx.E, "bfsl");
               R_Sh  : constant String := Next_Reg (Ctx.E, "bfsr");
               Rem_B : constant Natural := 64 - Bit_Width;
            begin
               Emit_Inst (Ctx.E, L_Sh & " = shl.i64 " & Raw64 & ", " & Img (Rem_B));
               Emit_Inst (Ctx.E, R_Sh & " = sar.i64 " & L_Sh & ", " & Img (Rem_B));
               Masked := To_Unbounded_String (R_Sh);
            end;
         else
            declare
               M_Val : constant Unsigned_64 := Shift_Left (U64_One, Bit_Width) - U64_One;
               MR    : constant String := Next_Reg (Ctx.E, "bfm");
               AR    : constant String := Next_Reg (Ctx.E, "bfa");
            begin
               Emit_Inst (Ctx.E, MR & " = const.i64 " & Img (To_I64 (M_Val)));
               Emit_Inst (Ctx.E, AR & " = and.i64 " & Raw64 & ", " & MR);
               Masked := To_Unbounded_String (AR);
            end;
         end if;
      end if;
      if Has_ERep then
         declare
            Pos64 : constant String := Cg_Expr_Composite.Emit_Enum_Rep_I64_To_Pos (Ctx, BT_Comp, To_String (Masked));
         begin
            return Emit_Int_Convert (Ctx, Pos64, "i64", To_String (TI.Pir_Type));
         end;
      elsif To_String (TI.Pir_Type) = "f32" then
         declare
            I32 : constant String := Emit_Int_Convert (Ctx, To_String (Masked), "i64", "i32");
            F32 : constant String := Next_Reg (Ctx.E, "bff32");
         begin
            Emit_Inst (Ctx.E, F32 & " = bitcast.f32 " & I32);
            return F32;
         end;
      elsif To_String (TI.Pir_Type) = "f64" then
         declare
            F64 : constant String := Next_Reg (Ctx.E, "bff64");
         begin
            Emit_Inst (Ctx.E, F64 & " = bitcast.f64 " & To_String (Masked));
            return F64;
         end;
      elsif To_String (TI.Pir_Type) = "ptr" then
         declare
            PR : constant String := Next_Reg (Ctx.E, "bfptr");
         begin
            Emit_Inst (Ctx.E, PR & " = inttoptr.ptr " & To_String (Masked));
            return PR;
         end;
      else
         return Emit_Int_Convert (Ctx, To_String (Masked), "i64", To_String (TI.Pir_Type));
      end if;
   end Emit_I64_To_Scalar_Bits;

   function Emit_Widen_To_I64
     (Ctx      : Context;
      Val_Reg  : String;
      Pir_Ty   : String;
      Ada_Type : TREE) return String
   is
      Uns : constant Boolean := Is_Unsigned_Scalar (Subst_Resolve_Type (Ctx, Ada_Type), Pir_Ty);
   begin
      return Emit_Int_Convert (Ctx, Val_Reg, Pir_Ty, "i64", Is_Unsigned => Uns);
   end Emit_Widen_To_I64;

   function Cast_Operand (Val_Reg : String; Src_Ty : String) return String is
   begin
      if Val_Reg'Length > 0 and then Val_Reg (Val_Reg'First) = '%' then
         return Val_Reg;
      end if;
      return Val_Reg & ": " & Src_Ty;
   end Cast_Operand;

   function Emit_Int_Convert
     (Ctx         : Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String
   is
   begin
      if From_Ty = To_Ty then
         return Val_Reg;
      elsif From_Ty = "ptr" then
         declare
            R : constant String := Next_Reg (Ctx.E, "p2i");
         begin
            Emit_Inst (Ctx.E, R & " = ptrtoint." & To_Ty & " " & Val_Reg);
            return R;
         end;
      elsif To_Ty = "ptr" then
         declare
            R : constant String := Next_Reg (Ctx.E, "i2p");
         begin
            Emit_Inst (Ctx.E, R & " = inttoptr.ptr " & Cast_Operand (Val_Reg, From_Ty));
            return R;
         end;
      else
         declare
            R  : constant String := Next_Reg (Ctx.E, "cv");
            Op : constant String := A83_Strings.Sel_Str (Is_Unsigned, "icvt_u.", "icvt_s.");
         begin
            Emit_Inst (Ctx.E, R & " = " & Op & To_Ty & " " & Cast_Operand (Val_Reg, From_Ty));
            return R;
         end;
      end if;
   end Emit_Int_Convert;

   function Emit_F64_To_I64_Round
     (Ctx      : Context;
      F64_Reg  : String;
      Lo_64    : String;
      Hi_64    : String;
      Do_Check : Boolean;
      Tag      : String := "") return String
   is
      R_Reg             : constant String := Next_Reg (Ctx.E, "f2ir");
      V_Reg             : constant String := Next_Reg (Ctx.E, "f2iv");
      Lo_Ok, Hi_Ok      : Boolean := False;
      Lo_V, Hi_V        : Integer_64 := 0;
      Max_Exact_F64_Int : constant Integer_64 := 9_007_199_254_740_992; -- 2**53
   begin
      -- Ada LRM 4.6(7): round to nearest integer, ties away from zero (matches PIR round.f64 / frinta)
      Emit_Inst (Ctx.E, R_Reg & " = round.f64 " & F64_Reg);
      if Do_Check then
         Cg_Expr_Checks.Parse_Static_I64 (Lo_64, Lo_Ok, Lo_V);
         Cg_Expr_Checks.Parse_Static_I64 (Hi_64, Hi_Ok, Hi_V);
         if Lo_Ok and then Hi_Ok
           and then Lo_V >= -Max_Exact_F64_Int
           and then Hi_V <= Max_Exact_F64_Int
         then
            -- Both bounds are exact in IEEE-754 f64: single ordered [Lo_V, Hi_V] check
            -- rejects NaN, +/-Inf, and out-of-range values before exact trap-free fptosi.i64.
            declare
               Lo_C : constant String := Next_Reg (Ctx.E, "f2il");
               Hi_C : constant String := Next_Reg (Ctx.E, "f2ih");
               C1   : constant String := Next_Reg (Ctx.E, "f2i1");
               C2   : constant String := Next_Reg (Ctx.E, "f2i2");
               InR  : constant String := Next_Reg (Ctx.E, "f2ii");
               Bad  : constant String := Next_Reg (Ctx.E, "f2ib");
            begin
               Emit_Inst (Ctx.E, Lo_C & " = const.f64 " & Lo_64 & ".0");
               Emit_Inst (Ctx.E, Hi_C & " = const.f64 " & Hi_64 & ".0");
               Emit_Inst (Ctx.E, C1 & " = fcmp_oge.f64 " & R_Reg & ", " & Lo_C);
               Emit_Inst (Ctx.E, C2 & " = fcmp_ole.f64 " & R_Reg & ", " & Hi_C);
               Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
               Emit_Inst (Ctx.E, Bad & " = xor.i8 " & InR & ", 1");
               Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
            end;
            Emit_Inst (Ctx.E, V_Reg & " = fptosi.i64 " & R_Reg);
            return V_Reg;
         else
            -- General i64 path: check R_Reg in [-2^63, 2^63) (also rejects NaN & +/-Inf)
            -- so fptosi.i64 is 100% exact and trap-free, then check exact i64 subtype bounds.
            declare
               Lo_C : constant String := Next_Reg (Ctx.E, "f2il");
               Hi_C : constant String := Next_Reg (Ctx.E, "f2ih");
               C1   : constant String := Next_Reg (Ctx.E, "f2i1");
               C2   : constant String := Next_Reg (Ctx.E, "f2i2");
               InR  : constant String := Next_Reg (Ctx.E, "f2ii");
               Bad  : constant String := Next_Reg (Ctx.E, "f2ib");
            begin
               Emit_Inst (Ctx.E, Lo_C & " = const.f64 -9223372036854775808.0");
               Emit_Inst (Ctx.E, Hi_C & " = const.f64 9223372036854775808.0");
               Emit_Inst (Ctx.E, C1 & " = fcmp_oge.f64 " & R_Reg & ", " & Lo_C);
               Emit_Inst (Ctx.E, C2 & " = fcmp_olt.f64 " & R_Reg & ", " & Hi_C);
               Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
               Emit_Inst (Ctx.E, Bad & " = xor.i8 " & InR & ", 1");
               Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
            end;
            Emit_Inst (Ctx.E, V_Reg & " = fptosi.i64 " & R_Reg);
            Emit_I64_Bounds_Check (Ctx, V_Reg, Lo_64, Hi_64, Tag => Tag);
            return V_Reg;
         end if;
      end if;
      Emit_Inst (Ctx.E, V_Reg & " = fptosi.i64 " & R_Reg);
      return V_Reg;
   end Emit_F64_To_I64_Round;

   function Emit_Scalar_Coerce
     (Ctx         : Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String
   is
   begin
      if From_Ty = To_Ty then
         return Val_Reg;
      elsif To_Ty = "f64" and then From_Ty = "f32" then
         declare
            R : constant String := Next_Reg (Ctx.E, "fe");
         begin
            Emit_Inst (Ctx.E, R & " = fpext.f64 " & Cast_Operand (Val_Reg, From_Ty));
            return R;
         end;
      elsif To_Ty = "f32" and then From_Ty = "f64" then
         declare
            R : constant String := Next_Reg (Ctx.E, "ft");
         begin
            Emit_Inst (Ctx.E, R & " = fptrunc.f32 " & Cast_Operand (Val_Reg, From_Ty));
            return R;
         end;
      elsif (To_Ty = "f64" or else To_Ty = "f32") and then From_Ty /= "ptr" then
         declare
            R  : constant String := Next_Reg (Ctx.E, "i2f");
            Op : constant String := A83_Strings.Sel_Str (Is_Unsigned, "uitofp.", "sitofp.");
         begin
            Emit_Inst (Ctx.E, R & " = " & Op & To_Ty & " " & Cast_Operand (Val_Reg, From_Ty));
            return R;
         end;
      elsif (From_Ty = "f64" or else From_Ty = "f32") and then To_Ty /= "ptr" then
         declare
            F64        : Unbounded_String := To_Unbounded_String (Val_Reg);
            MinB, MaxB : Long_Integer;
         begin
            Get_Pir_Int_Bounds (To_Ty, Is_Unsigned, MinB, MaxB);
            if From_Ty = "f32" then
               declare
                  Ex : constant String := Next_Reg (Ctx.E, "f2ie");
               begin
                  Emit_Inst (Ctx.E, Ex & " = fpext.f64 " & Cast_Operand (Val_Reg, "f32"));
                  F64 := To_Unbounded_String (Ex);
               end;
            end if;
            declare
               V64 : constant String :=
                 Emit_F64_To_I64_Round (Ctx, To_String (F64), Img (MinB), Img (MaxB), Ctx.Enable_Checks);
            begin
               return Emit_Int_Convert (Ctx, V64, "i64", To_Ty);
            end;
         end;
      else
         return Emit_Int_Convert (Ctx, Val_Reg, From_Ty, To_Ty, Is_Unsigned => Is_Unsigned);
      end if;
   end Emit_Scalar_Coerce;

   function Emit_F64_To_Fixed_Ticks
     (Ctx     : Context;
      F_Reg   : String;
      F_Pir   : String;
      Fixed_T : TREE;
      Dst_Pir : String;
      Tag     : String := "") return String
   is
      F64        : Unbounded_String := To_Unbounded_String (F_Reg);
      Div        : constant String := Next_Reg (Ctx.E, "f2xd");
      Sm         : constant IEEE_Float_64 := Fixed_Small (Subst_Resolve_Type (Ctx, Fixed_T));
      MinB, MaxB : Long_Integer;
   begin
      Get_Pir_Int_Bounds (Dst_Pir, Is_Unsigned => False, Min_Val => MinB, Max_Val => MaxB);
      if F_Pir = "f32" then
         declare
            Ex : constant String := Next_Reg (Ctx.E, "f2xe");
         begin
            Emit_Inst (Ctx.E, Ex & " = fpext.f64 " & Cast_Operand (F_Reg, "f32"));
            F64 := To_Unbounded_String (Ex);
         end;
      end if;
      Emit_Inst (Ctx.E, Div & " = fdiv.f64 " & To_String (F64) & ", " & Format_Float64 (Sm));
      declare
         V64 : constant String :=
           Emit_F64_To_I64_Round
             (Ctx, Div, Img (MinB), Img (MaxB),
              Do_Check => (Tag'Length > 0) or else Ctx.Enable_Checks,
              Tag      => Tag);
      begin
         return Emit_Int_Convert (Ctx, V64, "i64", Dst_Pir);
      end;
   end Emit_F64_To_Fixed_Ticks;

   -- Shared helper: emit a float constant safely without overflowing f32/f64 PIR immediates
   function Emit_Float_Const_Safe
     (Ctx               : Context;
      FV                : IEEE_Float_64;
      Pir_Ty            : String;
      Reg_Pfx           : String;
      Raise_On_Overflow : Boolean := True) return String
   is
      R       : constant String := Next_Reg (Ctx.E, Reg_Pfx);
      Ovf_F32 : constant Boolean := Pir_Ty = "f32" and then (not Is_Finite_F64 (FV) or else abs FV > F32_Max_Val);
      Ovf_F64 : constant Boolean := Pir_Ty = "f64" and then not Is_Finite_F64 (FV);
   begin
      if Ovf_F32 or else Ovf_F64 then
         if Raise_On_Overflow and then Ctx.Enable_Checks then
            Emit_Always_Raise (Ctx, Prefix => "flo_u");
            Emit_Inst (Ctx.E, R & " = const." & Pir_Ty & " 0.0");
         elsif Pir_Ty = "f32" then
            declare
               F64R : constant String := Next_Reg (Ctx.E, Reg_Pfx & "64");
            begin
               Emit_Inst (Ctx.E, F64R & " = const.f64 " & Format_Float64 (FV));
               Emit_Inst (Ctx.E, R & " = fptrunc.f32 " & F64R);
            end;
         else
            Emit_Inst (Ctx.E, R & " = const.f64 " & Format_Float64 (FV));
         end if;
      else
         Emit_Inst (Ctx.E, R & " = const." & Pir_Ty & " " & Format_Float64 (FV));
      end if;
      return R;
   end Emit_Float_Const_Safe;

   -- Shared helper: emit a static scalar value (numeric literal, named number, or static constant)
   function Emit_Fixed_Expr_To_Ticks
     (Ctx         : Context;
      Expr_Node   : TREE;
      Fixed_T     : TREE;
      Dst_Pir     : String;
      Eval_Target : TREE := CONST_VOID) return String
   is
      Tgt : TREE := Eval_Target;
      EV  : Expr_Val;
      PT  : Unbounded_String;
   begin
      if Is_Void_Tree (Tgt) then
         Tgt := Fixed_T;
      end if;
      EV := Emit_Expr (Ctx, Expr_Node, Tgt);
      PT := EV.Pir_Type;
      if To_String (PT) = "f32" or else To_String (PT) = "f64" then
         return Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV.Reg), To_String (PT), Fixed_T, Dst_Pir);
      else
         return Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (PT), Dst_Pir);
      end if;
   end Emit_Fixed_Expr_To_Ticks;

   procedure Try_Emit_Fixed_Rational_Scale_I64
     (Ctx        : Context;
      Val_I64    : String;
      F1_In      : Unsigned_64;
      F2_In      : Unsigned_64;
      G1_In      : Unsigned_64;
      G2_In      : Unsigned_64;
      Dst_Pir    : String;
      Dst_Type   : TREE;
      Check_Ovf  : Boolean;
      Result_Reg : out Unbounded_String;
      Handled    : out Boolean)
   is
      Max63  : constant Unsigned_64 := To_U64 (Integer_64'Last);
      U64_2  : constant Unsigned_64 := To_U64 (2);
      F1     : Unsigned_64 := F1_In;
      F2     : Unsigned_64 := F2_In;
      G1     : Unsigned_64 := G1_In;
      G2     : Unsigned_64 := G2_In;
      F_One, F_Two, G_One, G_Two : Boolean;
      MinB, MaxB : Long_Integer;
      Chk    : constant String := A83_Strings.Sel_Str (Check_Ovf, "1", "0");
      V64    : Unbounded_String;

      procedure Prepare_Pair (A, B : in out Unsigned_64; Fits1, Fits2 : out Boolean) is
         Ok2 : Boolean;
      begin
         -- Split even factors > 2^63 - 1 (notably 2^63 for Small = 2**(-63)) into 2 * (X / 2)
         if A > Max63 and then B = U64_One and then (A mod U64_2) = U64_Zero and then A / U64_2 <= Max63 then
            A := A / U64_2;
            B := U64_2;
         elsif B > Max63 and then A = U64_One and then (B mod U64_2) = U64_Zero and then B / U64_2 <= Max63 then
            B := B / U64_2;
            A := U64_2;
         end if;
         Ok2   := A <= Max63 and then B <= Max63;
         Fits2 := Ok2;
         Fits1 := Ok2 and then A <= Max63 / B;
      end Prepare_Pair;
   begin
      Result_Reg := Null_Unbounded_String;
      Handled    := False;
      Cancel_U64 (F1, G1); Cancel_U64 (F1, G2);
      Cancel_U64 (F2, G1); Cancel_U64 (F2, G2);
      Prepare_Pair (F1, F2, F_One, F_Two);
      Prepare_Pair (G1, G2, G_One, G_Two);
      if not (F_Two and then G_Two) then
         return;
      end if;
      Get_Pir_Int_Bounds (Dst_Pir, Is_Unsigned_Scalar (Dst_Type, Dst_Pir), MinB, MaxB);
      if F1 = U64_One and then F2 = U64_One and then G1 = U64_One and then G2 = U64_One then
         if Check_Ovf and then Dst_Pir /= "i64" then
            Cg_Expr_Checks.Emit_I64_Bounds_Check (Ctx, Val_I64, Img (MinB), Img (MaxB));
         end if;
         Result_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Val_I64, "i64", Dst_Pir));
         Handled    := True;
         return;
      end if;
      if F_One and then G_One then
         Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_i64",
           Val_I64 & ", 1, " &
           Img (To_I64 (F1 * F2)) & ", " & Img (To_I64 (G1 * G2)) & ", " &
           Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_rat_i64",
           Val_I64 & ", 1, " &
           Img (To_I64 (F1)) & ", " & Img (To_I64 (F2)) & ", " &
           Img (To_I64 (G1)) & ", " & Img (To_I64 (G2)) & ", " &
           Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
      end if;
      Result_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", Dst_Pir));
      Handled    := True;
   end Try_Emit_Fixed_Rational_Scale_I64;

   function Emit_Static_Scalar_Value
     (Ctx         : Context;
      SV          : TREE;
      Raw_ET      : TREE;
      Target_Type : TREE;
      Reg_Pfx     : String) return Expr_Val
   is
      Res : Expr_Val;
      ET  : TREE := Raw_ET;
   begin
      if Is_Void_Tree (ET) or else KIND (ET) = DN_UNIVERSAL_INTEGER or else KIND (ET) = DN_UNIVERSAL_REAL then
         if not Is_Void_Tree (Target_Type) and then Is_Scalar_Type (Target_Type) then
            ET := Subst_Tree (Ctx, Target_Type);
         end if;
      end if;
      declare
         TI     : constant Type_Info := Get_Type_Info (Ctx, ET);
         Out_PT : Unbounded_String := TI.Pir_Type;
         R      : Unbounded_String;
      begin
         if Is_Float_Type (ET) then
            R := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, Eval_Float64 (SV), To_String (TI.Pir_Type), Reg_Pfx));
         elsif Is_Fixed_Type (ET) then
            declare
               Sc  : Integer_64;
               Ovf : Boolean;
               Reg : constant String := Next_Reg (Ctx.E, Reg_Pfx);
            begin
               Eval_Fixed_Ticks_Exact_Checked (SV, ET, Sc, Ovf);
               if Ovf then
                  if Ctx.Enable_Checks then
                     Emit_Always_Raise (Ctx, Prefix => "fxo_u");
                  end if;
                  Sc := 0;
               end if;
               Emit_Inst (Ctx.E, Reg & " = const." & To_String (TI.Pir_Type) & " " & Format_Int_Imm_For_Pir (Sc, To_String (TI.Pir_Type)));
               R := To_Unbounded_String (Reg);
            end;
         else
            declare
               Val : Integer_64;
               Ovf : Boolean;
               RET : constant TREE := Subst_Resolve_Type (Ctx, ET);
               Reg : constant String := Next_Reg (Ctx.E, Reg_Pfx);
            begin
               Eval_Int64_Checked (SV, Val, Ovf);
               if Ctx.Enable_Checks and then not Is_Void_Tree (RET) then
                  if KIND (RET) = DN_UNIVERSAL_INTEGER or else KIND (RET) = DN_ANY_INTEGER then
                     if Ovf then
                        Emit_Always_Raise (Ctx, Prefix => "nlo_u");
                        Val := 0;
                     end if;
                  else
                     declare
                        BT  : constant TREE := Subst_Base_Type (Ctx, RET);
                        StB : Boolean := False;
                        BLo, BHi : Integer_64 := 0;
                     begin
                        if not Is_Void_Tree (BT) and then Is_Discrete_Type (BT) then
                           Get_Discrete_Bounds (BT, StB, BLo, BHi);
                        end if;
                        if Ovf or else (StB and then (Val < BLo or else Val > BHi)) then
                           Emit_Always_Raise (Ctx, Prefix => "nlo_u");
                           Val := 0;
                        end if;
                     end;
                  end if;
               end if;
               -- P3-1.3 / P5-R1: Never truncate a base-type integer literal into signed OR unsigned i8/i16/i32!
               declare
                  OPT  : constant String := To_String (Out_PT);
                  Is_U : constant Boolean := Is_Unsigned_Scalar (ET, OPT);
               begin
                  if not Fits_In_Pir_Ty (Val, OPT, Is_U) then
                     if Val >= -32768 and then Val <= 32767 and then OPT = "i8" then
                        Out_PT := To_Unbounded_String ("i16");
                     elsif Val >= -2147483648 and then Val <= 2147483647 and then (OPT = "i8" or else OPT = "i16") then
                        Out_PT := To_Unbounded_String ("i32");
                     else
                        Out_PT := To_Unbounded_String ("i64");
                     end if;
                  end if;
               end;
               Emit_Inst (Ctx.E, Reg & " = const." & To_String (Out_PT) & " " & Format_Int_Imm_For_Pir (Val, To_String (Out_PT)));
               R := To_Unbounded_String (Reg);
            end;
         end if;
         Res.Kind     := EK_Scalar;
         Res.Reg      := R;
         Res.Pir_Type := Out_PT;
         Res.Ada_Type := ET;
         Res.Align    := TI.Align;
         return Res;
      end;
   end Emit_Static_Scalar_Value;

   function Is_Bitfield (FE : Field_Entry) return Boolean is
   begin
      return FE.Has_Explicit_Offset
        and then FE.Bit_Size > 0
        and then (FE.Bit_Offset > 0 or else FE.Bit_Size /= FE.Field_Size * 8);
   end Is_Bitfield;

   function Uses_Bitfield_Access
     (Ctx       : Context;
      FE        : Field_Entry;
      Comp_Type : TREE) return Boolean
   is
   begin
      if Is_Bitfield (FE) then
         return True;
      end if;
      return FE.Has_Explicit_Offset
        and then FE.Bit_Size > 0
        and then not Is_Void_Tree (Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Comp_Type));
   end Uses_Bitfield_Access;

   function Lookup_Record_Field_Key
     (Ctx   : Context;
      Rec_T : TREE;
      Def   : TREE) return Unsigned_32
   is
      Use_CK : Unsigned_32 := Tree_Key (Def);
   begin
      if Field_Maps.Contains (Ctx.Fields, Use_CK) then
         return Use_CK;
      end if;
      -- LRM 3.4 (c34009d/f/j/l): derived private/record type has copied discriminant/component IDs; match by name on base record
      declare
         Base_R : constant TREE := Subst_Base_Type (Ctx, Rec_T);
         Want   : constant String := Sym_Name (Def);

         procedure Find_In_List (List_Node : TREE) is
            L  : SEQ_TYPE;
            It : TREE;
         begin
            if Is_Void_Tree (List_Node) or else Field_Maps.Contains (Ctx.Fields, Use_CK) then
               return;
            end if;
            L := LIST (List_Node);
            while not IS_EMPTY (L) and then not Field_Maps.Contains (Ctx.Fields, Use_CK) loop
               POP (L, It);
               if (KIND (It) = DN_DSCRMT_DECL or else KIND (It) = DN_VARIABLE_DECL) then
                  declare
                     NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, It));
                     ID : TREE;
                  begin
                     while not IS_EMPTY (NS) loop
                        POP (NS, ID);
                        if Sym_Name (ID) = Want and then Field_Maps.Contains (Ctx.Fields, Tree_Key (ID)) then
                           Use_CK := Tree_Key (ID);
                           return;
                        end if;
                     end loop;
                  end;
               end if;
            end loop;
         end Find_In_List;

         procedure Find_In_Comp_List (CL : TREE) is
         begin
            if Is_Void_Tree (CL) or else Field_Maps.Contains (Ctx.Fields, Use_CK) then
               return;
            end if;
            Find_In_List (D (AS_DECL_S, CL));
            if not Field_Maps.Contains (Ctx.Fields, Use_CK) then
               declare
                  VP : constant TREE := D (AS_VARIANT_PART, CL);
               begin
                  if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
                    and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
                  then
                     declare
                        VL : SEQ_TYPE := LIST (D (AS_VARIANT_S, VP));
                        VN : TREE;
                     begin
                        while not IS_EMPTY (VL) and then not Field_Maps.Contains (Ctx.Fields, Use_CK) loop
                           POP (VL, VN);
                           if KIND (VN) = DN_VARIANT then
                              Find_In_Comp_List (D (AS_COMP_LIST, VN));
                           end if;
                        end loop;
                     end;
                  end if;
               end;
            end if;
         end Find_In_Comp_List;
      begin
         if not Is_Void_Tree (Base_R) and then KIND (Base_R) = DN_RECORD then
            Find_In_List (D (SM_DISCRIMINANT_S, Base_R));
            if not Field_Maps.Contains (Ctx.Fields, Use_CK) and then not Is_Void_Tree (D (SM_COMP_LIST, Base_R)) then
               Find_In_Comp_List (D (SM_COMP_LIST, Base_R));
            end if;
         end if;
      end;
      return Use_CK;
   end Lookup_Record_Field_Key;

   function Is_Non_Component_Object_Name (Ctx : Context; Node : TREE) return Boolean is
   begin
      if Is_Void_Tree (Node) then
         return False;
      elsif KIND (Node) = DN_USED_OBJECT_ID then
         return True;
      elsif KIND (Node) = DN_SELECTED then
         declare
            Des : TREE := D (AS_DESIGNATOR, Node);
            Def : TREE;
         begin
            while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
               Des := D (AS_DESIGNATOR, Des);
            end loop;
            Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
            return not Is_Void_Tree (Def) and then (KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID);
         end;
      end if;
      return False;
   end Is_Non_Component_Object_Name;

   procedure Try_Resolve_Bitfield_Target
     (Ctx          : Context;
      Node         : TREE;
      Found        : out Boolean;
      Rec_Ptr      : out Unbounded_String;
      FE           : out Field_Entry;
      Comp_T       : out TREE;
      Base_Var_Def : out TREE;
      Rec_Type     : out TREE)
   is
      procedure Check_Selected_Bitfield
        (Sel_Node  : TREE;
         Is_BF     : out Boolean;
         Out_Def   : out TREE;
         Out_Rec_T : out TREE;
         Out_CK    : out Unsigned_32;
         Out_CT    : out TREE)
      is
         Des : TREE := D (AS_DESIGNATOR, Sel_Node);
         Def : TREE;
      begin
         Is_BF     := False;
         Out_Def   := CONST_VOID;
         Out_Rec_T := CONST_VOID;
         Out_CK    := 0;
         Out_CT    := CONST_VOID;
         while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
            Des := D (AS_DESIGNATOR, Des);
         end loop;
         Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
         Out_Def := Def;
         if not Is_Void_Tree (Def) and then (KIND (Def) = DN_COMPONENT_ID or else KIND (Def) = DN_DISCRIMINANT_ID) then
            declare
               Pfx_E  : constant TREE := D (AS_NAME, Sel_Node);
               Pfx_Ts : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
               Rec_Ts : TREE := Pfx_Ts;
               Dum_TI : Type_Info;
               CK     : Unsigned_32;
               CT     : TREE;
               CTI    : Type_Info;
            begin
               if Is_Access_Type (Pfx_Ts) then
                  Rec_Ts := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_Ts));
               end if;
               Dum_TI := Get_Type_Info (Ctx, Rec_Ts);
               CK     := Lookup_Record_Field_Key (Ctx, Rec_Ts, Def);
               CT     := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
               CTI    := Get_Type_Info (Ctx, CT);
               if Field_Maps.Contains (Ctx.Fields, CK)
                 and then Uses_Bitfield_Access (Ctx, Field_Maps.Element (Ctx.Fields, CK), CT)
                 and then CTI.Kind = TK_Scalar
               then
                  Out_Rec_T := Rec_Ts;
                  Out_CK    := CK;
                  Out_CT    := CT;
                  Is_BF     := True;
                  return;
               end if;
            end;
         end if;
      end Check_Selected_Bitfield;
   begin
      Found        := False;
      Rec_Ptr      := Null_Unbounded_String;
      Comp_T       := CONST_VOID;
      Base_Var_Def := CONST_VOID;
      Rec_Type     := CONST_VOID;
      if Is_Void_Tree (Node) then
         return;
      end if;
      if Is_Non_Component_Object_Name (Ctx, Node) then
         declare
            OD : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Node)));
         begin
            if not Is_Void_Tree (OD) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (OD))
              and then Var_Maps.Element (Ctx.Vars, Tree_Key (OD)).Is_Bitfield
            then
               declare
                  VO : constant Var_Info := Var_Maps.Element (Ctx.Vars, Tree_Key (OD));
               begin
                  Found        := True;
                  Rec_Ptr      := To_Unbounded_String (Emit_Var_Addr (Ctx, VO));
                  FE           := VO.BF_FE;
                  Comp_T       := VO.Ada_Type;
                  Base_Var_Def := OD;
                  Rec_Type     := VO.BF_Rec_Type;
                  return;
               end;
            elsif not Is_Void_Tree (OD) and then not Var_Maps.Contains (Ctx.Vars, Tree_Key (OD))
              and then (KIND (OD) = DN_VARIABLE_ID or else KIND (OD) = DN_CONSTANT_ID)
              and then DB (SM_RENAMES_OBJ, OD)
            then
               -- Cross-unit library renaming of a bitfield component (LRM 8.5, 13.4):
               -- Walk chained SM_INIT_EXP to check if the underlying target is a bitfield component;
               -- if so, load the base record pointer from @ada_rnp__<QName> and return its Field_Entry.
               declare
                  Cur_E : TREE := D (SM_INIT_EXP, OD);
               begin
                  for Hop in 1 .. 8 loop
                     exit when Is_Void_Tree (Cur_E);
                     if KIND (Cur_E) = DN_SELECTED then
                        declare
                           Is_BF_X          : Boolean;
                           DF_X, RT_X, CT_X : TREE;
                           CK_X             : Unsigned_32;
                        begin
                           Check_Selected_Bitfield (Cur_E, Is_BF_X, DF_X, RT_X, CK_X, CT_X);
                           if Is_BF_X then
                              declare
                                 GSym : constant String := "@ada_rnp__" & Qualified_Ada_Name (OD);
                                 AR   : constant String := Next_Reg (Ctx.E, "bfrpa");
                                 LP   : constant String := Next_Reg (Ctx.E, "bfrpp");
                              begin
                                 Add_Global_Decl (Ctx.E, GSym, Format_Extern_Data (GSym, "ptr", Target_Ptr_Align (Ctx)));
                                 Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                                 Emit_Inst (Ctx.E, LP & " = load.ptr " & AR & ", align " & Al_Ptr (Ctx));
                                 Found        := True;
                                 Rec_Ptr      := To_Unbounded_String (LP);
                                 FE           := Field_Maps.Element (Ctx.Fields, CK_X);
                                 Comp_T       := CT_X;
                                 Base_Var_Def := OD;
                                 Rec_Type     := RT_X;
                                 return;
                              end;
                           elsif not Is_Void_Tree (DF_X)
                             and then (KIND (DF_X) = DN_VARIABLE_ID or else KIND (DF_X) = DN_CONSTANT_ID)
                             and then DB (SM_RENAMES_OBJ, DF_X)
                           then
                              Cur_E := D (SM_INIT_EXP, DF_X);
                           else
                              exit;
                           end if;
                        end;
                     elsif (KIND (Cur_E) = DN_USED_OBJECT_ID or else KIND (Cur_E) = DN_USED_NAME_ID) then
                        declare
                           ND_X : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur_E)));
                        begin
                           if not Is_Void_Tree (ND_X)
                             and then (KIND (ND_X) = DN_VARIABLE_ID or else KIND (ND_X) = DN_CONSTANT_ID)
                             and then DB (SM_RENAMES_OBJ, ND_X)
                           then
                              Cur_E := D (SM_INIT_EXP, ND_X);
                           else
                              exit;
                           end if;
                        end;
                     else
                        exit;
                     end if;
                  end loop;
               end;
            end if;
         end;
      elsif KIND (Node) = DN_SELECTED then
         declare
            Is_BF_F           : Boolean;
            Def_F, Rec_Ts, CT : TREE;
            CK                : Unsigned_32;
         begin
            Check_Selected_Bitfield (Node, Is_BF_F, Def_F, Rec_Ts, CK, CT);
            if Is_BF_F then
               declare
                  Pfx_E : constant TREE := D (AS_NAME, Node);
                  PLV   : Expr_Val := Emit_LValue (Ctx, Pfx_E);
                  RP    : Unbounded_String;
               begin
                  Emit_Deref_Access_Val (Ctx, PLV, Pfx_E, Unpack_Uncon_Arr => False);
                  RP := PLV.Reg;
                  if Field_Maps.Element (Ctx.Fields, CK).In_Union and then Ctx.Enable_Checks then
                     Cg_Expr_Composite.Emit_Variant_Check_For_Field (Ctx, To_String (RP), Rec_Ts, Def_F, CK);
                  end if;
                  Found    := True;
                  Rec_Ptr  := RP;
                  FE       := Field_Maps.Element (Ctx.Fields, CK);
                  Comp_T   := CT;
                  Rec_Type := Rec_Ts;
                  return;
               end;
            end if;
         end;
      end if;
   end Try_Resolve_Bitfield_Target;

   function Resolve_Scalar_Target
     (Ctx   : Context;
      Act_N : TREE) return Scalar_Target
   is
      Tgt : Scalar_Target;
      Cur : TREE := Act_N;
      BF_Found : Boolean := False;
      BF_Ptr   : Unbounded_String;
      BF_FE    : Field_Entry;
      BF_CT    : TREE;
      BF_VDef  : TREE;
      BF_Rec_T : TREE;
   begin
      while not Is_Void_Tree (Cur) and then KIND (Cur) = DN_PARENTHESIZED loop
         Cur := D (AS_EXP, Cur);
      end loop;
      if not Is_Void_Tree (Cur) and then KIND (Cur) in CLASS_EXP then
         Tgt.Outer_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, Cur));
      end if;
      while not Is_Void_Tree (Cur) and then KIND (Cur) = DN_CONVERSION loop
         if Tgt.N_Convs < 8 then
            Tgt.N_Convs := Tgt.N_Convs + 1;
            Tgt.Conv_Ts (Tgt.N_Convs) := Subst_Tree (Ctx, D (SM_EXP_TYPE, Cur));
         end if;
         Cur := D (AS_EXP, Cur);
         while not Is_Void_Tree (Cur) and then KIND (Cur) = DN_PARENTHESIZED loop
            Cur := D (AS_EXP, Cur);
         end loop;
      end loop;
      Tgt.Is_Shared := Is_Shared_Object (Ctx, Cur);
      Tgt.Obj_Node  := Cur;
      Try_Resolve_Bitfield_Target (Ctx, Cur, BF_Found, BF_Ptr, BF_FE, BF_CT, BF_VDef, BF_Rec_T);
      pragma Unreferenced (BF_VDef);
      if BF_Found then
         declare
            TI : constant Type_Info := Get_Type_Info (Ctx, BF_CT);
         begin
            Tgt.Is_BF     := True;
            Tgt.Dst_Ptr   := BF_Ptr;
            Tgt.BF_FE     := BF_FE;
            Tgt.Inner_T   := BF_CT;
            Tgt.Inner_Pir := TI.Pir_Type;
            Tgt.Inner_Al  := 1;
            if Length (BF_Ptr) > 0 and then not Is_Void_Tree (BF_Rec_T)
              and then Is_Access_Type (Subst_Resolve_Type (Ctx, BF_CT))
            then
               declare
                  DT_S : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Subst_Resolve_Type (Ctx, BF_CT)));
               begin
                  if not Is_Void_Tree (DT_S) and then Expr_Has_Unbound_Discr (Ctx, DT_S) then
                     Tgt.Rec_Ptr  := BF_Ptr;
                     Tgt.Rec_Type := BF_Rec_T;
                  end if;
               end;
            end if;
            if Is_Void_Tree (Tgt.Outer_T) then
               Tgt.Outer_T := BF_CT;
            end if;
            return Tgt;
         end;
      end if;
      declare
         LV : constant Expr_Val := Emit_LValue (Ctx, Cur);
         TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
      begin
         Tgt.Dst_Ptr     := LV.Reg;
         Tgt.Is_Bit_Elem   := LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0;
         Tgt.Bit_Idx_Reg   := LV.Bit_Idx_Reg;
         Tgt.Packed_Word_B := LV.Packed_Word_B;
         Tgt.Inner_T       := LV.Ada_Type;
         Tgt.Inner_Pir     := TI.Pir_Type;
         if LV.Is_Bit_Packed and then LV.Packed_Word_B = 0 then
            Tgt.Inner_Al := 1;
         elsif LV.Align < 1 then
            Tgt.Inner_Al := 1;
         else
            Tgt.Inner_Al := LV.Align;
         end if;
         if Length (LV.Rec_Ptr) > 0 and then not Is_Void_Tree (LV.Rec_Type)
           and then Is_Access_Type (Subst_Resolve_Type (Ctx, LV.Ada_Type))
         then
            declare
               DT_S : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Subst_Resolve_Type (Ctx, LV.Ada_Type)));
            begin
               if not Is_Void_Tree (DT_S) and then Expr_Has_Unbound_Discr (Ctx, DT_S) then
                  Tgt.Rec_Ptr  := LV.Rec_Ptr;
                  Tgt.Rec_Type := LV.Rec_Type;
               end if;
            end;
         end if;
         if Is_Void_Tree (Tgt.Outer_T) then
            Tgt.Outer_T := LV.Ada_Type;
         end if;
         return Tgt;
      end;
   end Resolve_Scalar_Target;

   function Emit_Load_Scalar_Target
     (Ctx     : Context;
      Tgt     : Scalar_Target;
      Dst_T   : TREE := CONST_VOID;
      Dst_Pir : String := "";
      Src_Exp : TREE := CONST_VOID) return String
   is
      Cur_R : Unbounded_String;
      Cur_P : Unbounded_String := Tgt.Inner_Pir;
      Cur_T : TREE := Tgt.Inner_T;
   begin
      if Tgt.Is_BF then
         Cur_R := To_Unbounded_String (Emit_Bitfield_Load (Ctx, To_String (Tgt.Dst_Ptr), Tgt.BF_FE, Tgt.Inner_T));
      elsif Tgt.Is_Bit_Elem then
         Cur_R := To_Unbounded_String
           (Emit_Bit_Load_Typed (Ctx, To_String (Tgt.Dst_Ptr), To_String (Tgt.Bit_Idx_Reg),
              To_String (Tgt.Inner_Pir), Tgt.Packed_Word_B, Tgt.Inner_Al));
      else
         declare
            R  : constant String := Next_Reg (Ctx.E, "stld");
            Al : constant Natural := Max_Nat (1, Min_Nat (Tgt.Inner_Al, Target_Align_For_Type (Ctx, To_String (Tgt.Inner_Pir))));
         begin
            if Tgt.Is_Shared then
               Emit_Inst (Ctx.E, R & " = load." & To_String (Tgt.Inner_Pir) & " " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Al) & " [volatile]");
               Emit_Inst (Ctx.E, "fence [seq_cst]");
            else
               Emit_Inst (Ctx.E, R & " = load." & To_String (Tgt.Inner_Pir) & " " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Al));
            end if;
            Cur_R := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, R, To_String (Tgt.Inner_Pir), Tgt.Inner_T));
         end;
      end if;
      -- Walk conversion chain innermost -> outermost, preserving each intermediate conversion width!
      for I in reverse 1 .. Tgt.N_Convs loop
         declare
            CT     : constant TREE := Tgt.Conv_Ts (I);
            CTI    : constant Type_Info := Get_Type_Info (Ctx, CT);
            CP     : constant String := To_String (CTI.Pir_Type);
            Next_R : constant String :=
              Emit_Typed_Scalar_Convert (Ctx, To_String (Cur_R), Cur_T, To_String (Cur_P), CT, CP, Check_Range => True);
         begin
            Emit_Discriminant_Check (Ctx, Next_R, CT, Is_Access => True);
            Cur_R := To_Unbounded_String (Next_R);
            Cur_P := To_Unbounded_String (CP);
            Cur_T := CT;
         end;
      end loop;
      if not Is_Void_Tree (Dst_T) and then Dst_Pir /= "" then
         declare
            Eff_Exp : TREE := CONST_VOID;
         begin
            if Tgt.N_Convs = 0 and then not Tgt.Is_Shared then
               Eff_Exp := Src_Exp;
            end if;
            declare
               Fin_R : constant String :=
                 Emit_Typed_Scalar_Convert
                   (Ctx, To_String (Cur_R), Cur_T, To_String (Cur_P), Dst_T, Dst_Pir,
                    Check_Range => True, Src_Exp => Eff_Exp);
            begin
               Emit_Discriminant_Check (Ctx, Fin_R, Dst_T, Is_Access => True);
               return Fin_R;
            end;
         end;
      end if;
      return To_String (Cur_R);
   end Emit_Load_Scalar_Target;

   procedure Emit_Store_Scalar_Target
     (Ctx             : Context;
      Tgt             : Scalar_Target;
      Val_Reg         : String;
      Val_Pir         : String;
      Val_T           : TREE;
      Val_Exp         : TREE := CONST_VOID;
      Trust_Src_Range : Boolean := False)
   is
      Cur_R : Unbounded_String := To_Unbounded_String (Val_Reg);
      Cur_P : Unbounded_String := To_Unbounded_String (Val_Pir);
      Cur_T : TREE := Val_T;
   begin
      for I in 1 .. Tgt.N_Convs loop
         declare
            CT     : constant TREE := Tgt.Conv_Ts (I);
            CTI    : constant Type_Info := Get_Type_Info (Ctx, CT);
            CP     : constant String := To_String (CTI.Pir_Type);
            Next_R : constant String :=
              Emit_Typed_Scalar_Convert (Ctx, To_String (Cur_R), Cur_T, To_String (Cur_P), CT, CP, Check_Range => True);
         begin
            Emit_Discriminant_Check (Ctx, Next_R, CT, Is_Access => True);
            Cur_R := To_Unbounded_String (Next_R);
            Cur_P := To_Unbounded_String (CP);
            Cur_T := CT;
         end;
      end loop;
      declare
         Ov      : Var_Saved_Overlay;
         DScp    : Temp_Var_Scope;
         Fin_R   : Unbounded_String;
         Eff_Exp : TREE := CONST_VOID;
      begin
         if Tgt.N_Convs = 0 then
            Eff_Exp := Val_Exp;
         end if;
         Push_Var_Saved_Overlay (Ctx, Tgt.Obj_Node, Tgt.Inner_T, Ov);
         if Length (Tgt.Rec_Ptr) > 0 and then not Is_Void_Tree (Tgt.Rec_Type) then
            Bind_Record_Discs_For_Component (Ctx, To_String (Tgt.Rec_Ptr), Tgt.Rec_Type, DScp);
         end if;
         declare
            Do_Chk : Boolean := True;
         begin
            if Trust_Src_Range and then Tgt.N_Convs = 0 and then not Tgt.Is_Shared then
               declare
                  ST_R : constant TREE := Subst_Resolve_Type (Ctx, Cur_T);
                  DT_R : constant TREE := Subst_Resolve_Type (Ctx, Tgt.Inner_T);
               begin
                  if not Is_Void_Tree (ST_R) and then ST_R = DT_R
                    and then Is_Discrete_Type (DT_R)
                    and then not Has_Saved_Type_Range (Ctx, DT_R)
                  then
                     Do_Chk := False;
                  end if;
               end;
            end if;
            Fin_R := To_Unbounded_String
              (Emit_Typed_Scalar_Convert
                 (Ctx, To_String (Cur_R), Cur_T, To_String (Cur_P),
                  Tgt.Inner_T, To_String (Tgt.Inner_Pir),
                  Check_Range => Do_Chk,
                  Src_Exp     => Eff_Exp));
         end;
         Emit_Discriminant_Check (Ctx, To_String (Fin_R), Tgt.Inner_T, Is_Access => True);
         Restore_Temp_Vars (Ctx, DScp);
         Pop_Var_Saved_Overlay (Ctx, Ov);
         if Tgt.Is_BF then
            if Tgt.Is_Shared then
               Emit_Inst (Ctx.E, "fence [seq_cst]");
            end if;
            Emit_Bitfield_Store (Ctx, To_String (Tgt.Dst_Ptr), Tgt.BF_FE, To_String (Fin_R), To_String (Tgt.Inner_Pir), Tgt.Inner_T);
            if Tgt.Is_Shared then
               Emit_Inst (Ctx.E, "fence [seq_cst]");
            end if;
         elsif Tgt.Is_Bit_Elem then
            Emit_Bit_Store_Typed
              (Ctx, To_String (Tgt.Dst_Ptr), To_String (Tgt.Bit_Idx_Reg),
               To_String (Fin_R), To_String (Tgt.Inner_Pir), Tgt.Packed_Word_B, Tgt.Inner_Al);
         else
            declare
               Enc_R : constant String := Emit_Mem_Encode_Scalar (Ctx, To_String (Fin_R), To_String (Tgt.Inner_Pir), Tgt.Inner_T);
               Al    : constant Natural := Max_Nat (1, Min_Nat (Tgt.Inner_Al, Target_Align_For_Type (Ctx, To_String (Tgt.Inner_Pir))));
            begin
               if Tgt.Is_Shared then
                  Emit_Inst (Ctx.E, "fence [seq_cst]");
                  Emit_Inst (Ctx.E, "store." & To_String (Tgt.Inner_Pir) & " " & Enc_R & ", " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Al) & " [volatile]");
                  Emit_Inst (Ctx.E, "fence [seq_cst]");
               else
                  Emit_Inst (Ctx.E, "store." & To_String (Tgt.Inner_Pir) & " " & Enc_R & ", " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Al));
               end if;
            end;
         end if;
      end;
   end Emit_Store_Scalar_Target;

   function Emit_Mem_Encode_Scalar
     (Ctx     : Context;
      Val_Reg : String;
      Val_Pir : String;
      Ada_T   : TREE) return String
   is
      BT : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Ada_T);
   begin
      if Is_Void_Tree (BT) then
         return Val_Reg;
      end if;
      declare
         Rep64 : constant String := Cg_Expr_Composite.Emit_Enum_Pos_To_Rep_I64 (Ctx, BT, Val_Reg, Val_Pir);
      begin
         return Emit_Int_Convert (Ctx, Rep64, "i64", Val_Pir);
      end;
   end Emit_Mem_Encode_Scalar;

   procedure Emit_Store_Scalar_Encoded
     (Ctx      : Context;
      Val_Reg  : String;
      Pir_Type : String;
      Ada_Type : TREE;
      Dst_Ptr  : String;
      Align    : Natural)
   is
      Eff_Al : constant Natural := Max_Nat (1, Min_Nat (Align, Target_Align_For_Type (Ctx, Pir_Type)));
      Stored : constant String := Emit_Mem_Encode_Scalar (Ctx, Val_Reg, Pir_Type, Ada_Type);
   begin
      Emit_Inst (Ctx.E, "store." & Pir_Type & " " & Stored & ", " & Dst_Ptr & ", align " & Img (Eff_Al));
   end Emit_Store_Scalar_Encoded;

   function Emit_Mem_Decode_Scalar
     (Ctx     : Context;
      Raw_Reg : String;
      Raw_Pir : String;
      Ada_T   : TREE) return String
   is
      BT : constant TREE := Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, Ada_T);
   begin
      if Is_Void_Tree (BT) then
         return Raw_Reg;
      end if;
      declare
         R64 : constant String := Emit_Int_Convert (Ctx, Raw_Reg, Raw_Pir, "i64",
           Is_Unsigned => not Cg_Expr_Composite.Enum_Rep_Has_Negative (BT));
         P64 : constant String := Cg_Expr_Composite.Emit_Enum_Rep_I64_To_Pos (Ctx, BT, R64);
      begin
         return Emit_Int_Convert (Ctx, P64, "i64", Raw_Pir);
      end;
   end Emit_Mem_Decode_Scalar;

   function Emit_Typed_Scalar_Convert
     (Ctx         : Context;
      Val_Reg     : String;
      Src_Type    : TREE;
      Src_Pir     : String;
      Dst_Type    : TREE;
      Dst_Pir     : String;
      Check_Range : Boolean := False;
      Src_Exp     : TREE := CONST_VOID) return String
   is
      ST : constant TREE := Subst_Resolve_Type (Ctx, Src_Type);
      DT : constant TREE := Subst_Resolve_Type (Ctx, Dst_Type);
      Src_Is_FP : constant Boolean := Src_Pir = "f64" or else Src_Pir = "f32";
   begin
      if not Is_Void_Tree (DT) then
         declare
            UnsD       : constant Boolean := Is_Unsigned_Scalar (DT, Dst_Pir);
            MinB, MaxB : Long_Integer;

            function Round_F64_To_Dst (F64_Reg : String) return String is
               V64 : constant String :=
                 Emit_F64_To_I64_Round (Ctx, F64_Reg, Img (MinB), Img (MaxB), Ctx.Enable_Checks);
               R   : constant String := Emit_Int_Convert (Ctx, V64, "i64", Dst_Pir);
            begin
               if Check_Range then
                  Emit_Range_Check (Ctx, R, Dst_Pir, DT);
               end if;
               return R;
            end Round_F64_To_Dst;
         begin
            Get_Pir_Int_Bounds (Dst_Pir, UnsD, MinB, MaxB);
            if Is_Float_Type (DT) and then (Src_Is_FP or else (not Is_Void_Tree (ST) and then Is_Float_Type (ST))) then
               if Src_Pir = Dst_Pir then
                  if Check_Range then
                     Emit_Range_Check (Ctx, Val_Reg, Dst_Pir, DT);
                  end if;
                  return Val_Reg;
               elsif Src_Pir = "f64" and then Dst_Pir = "f32" then
                  Cg_Expr_Checks.Emit_Check_F64_Fits_F32 (Ctx, Val_Reg);
                  declare
                     R32 : constant String := Emit_Scalar_Coerce (Ctx, Val_Reg, "f64", "f32");
                  begin
                     if Check_Range then
                        Emit_Range_Check (Ctx, R32, "f32", DT);
                     end if;
                     return R32;
                  end;
               else
                  declare
                     R : constant String := Emit_Scalar_Coerce (Ctx, Val_Reg, Src_Pir, Dst_Pir);
                  begin
                     if Check_Range then
                        Emit_Range_Check (Ctx, R, Dst_Pir, DT);
                     end if;
                     return R;
                  end;
               end if;
            elsif Is_Float_Type (DT) and then not Src_Is_FP and then not Is_Void_Tree (ST) and then Is_Fixed_Type (ST) then
               declare
                  Sc : constant String := Emit_Fixed_Ticks_To_F64 (Ctx, Val_Reg, ST, "x2");
               begin
                  if Dst_Pir = "f32" then
                     Cg_Expr_Checks.Emit_Check_F64_Fits_F32 (Ctx, Sc);
                     declare
                        R32 : constant String := Emit_Scalar_Coerce (Ctx, Sc, "f64", "f32");
                     begin
                        if Check_Range then
                           Emit_Range_Check (Ctx, R32, "f32", DT);
                        end if;
                        return R32;
                     end;
                  else
                     if Check_Range then
                        Emit_Range_Check (Ctx, Sc, "f64", DT);
                     end if;
                     return Sc;
                  end if;
               end;
            elsif Is_Fixed_Type (DT) and then (Src_Is_FP or else (not Is_Void_Tree (ST) and then Is_Float_Type (ST))) then
               declare
                  R : constant String := Emit_F64_To_Fixed_Ticks (Ctx, Val_Reg, Src_Pir, DT, Dst_Pir);
               begin
                  if Check_Range then
                     Emit_Range_Check (Ctx, R, Dst_Pir, DT);
                  end if;
                  return R;
               end;
            elsif Is_Fixed_Type (DT) and then not Src_Is_FP and then not Is_Void_Tree (ST) and then Is_Fixed_Type (ST) then
               declare
                  OkS, OkD       : Boolean;
                  NS, DS, ND, DD : Unsigned_64;
                  Same_Small     : Boolean := False;
               begin
                  Fixed_Small_Rational_U64 (ST, OkS, NS, DS);
                  Fixed_Small_Rational_U64 (DT, OkD, ND, DD);
                  if OkS and then OkD then
                     if NS = ND and then DS = DD then
                        Same_Small := True;
                     else
                        declare
                           V64_In : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, "i64");
                           R      : Unbounded_String;
                           Done   : Boolean;
                        begin
                           Try_Emit_Fixed_Rational_Scale_I64
                             (Ctx, V64_In, NS, DD, DS, ND, Dst_Pir, DT, Ctx.Enable_Checks, R, Done);
                           if Done then
                              if Check_Range then
                                 Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
                              end if;
                              return To_String (R);
                           end if;
                        end;
                     end if;
                  end if;
                  if not Same_Small then
                     declare
                        Rat : constant IEEE_Float_64 := Fixed_Small (ST) / Fixed_Small (DT);
                     begin
                        if Rat /= 1.0 then
                           declare
                              Fl : constant String := Next_Reg (Ctx.E, "xxf");
                              Sc : constant String := Next_Reg (Ctx.E, "xxs");
                           begin
                              Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & Val_Reg);
                              Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (Rat));
                              return Round_F64_To_Dst (Sc);
                           end;
                        end if;
                     end;
                  end if;
               end;
            elsif Is_Fixed_Type (DT) and then not Src_Is_FP and then not Is_Void_Tree (ST) and then Is_Discrete_Type (ST) then
               declare
                  OkD    : Boolean;
                  ND, DD : Unsigned_64;
                  R      : Unbounded_String;
                  Done   : Boolean := False;
               begin
                  Fixed_Small_Rational_U64 (DT, OkD, ND, DD);
                  if OkD then
                     declare
                        V64_In : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, ST);
                     begin
                        Try_Emit_Fixed_Rational_Scale_I64
                          (Ctx, V64_In, DD, U64_One, ND, U64_One, Dst_Pir, DT, Ctx.Enable_Checks, R, Done);
                     end;
                  end if;
                  if Done then
                     if Check_Range then
                        Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
                     end if;
                     return To_String (R);
                  else
                     declare
                        Fl : constant String := Next_Reg (Ctx.E, "i2xf");
                        Sc : constant String := Next_Reg (Ctx.E, "i2xs");
                        Op : constant String := A83_Strings.Sel_Str (Is_Unsigned_Scalar (ST, Src_Pir), "uitofp.f64 ", "sitofp.f64 ");
                     begin
                        Emit_Inst (Ctx.E, Fl & " = " & Op & Val_Reg);
                        Emit_Inst (Ctx.E, Sc & " = fdiv.f64 " & Fl & ", " & Format_Float64 (Fixed_Small (DT)));
                        return Round_F64_To_Dst (Sc);
                     end;
                  end if;
               end;
            elsif Is_Discrete_Type (DT) and then not Src_Is_FP and then not Is_Void_Tree (ST) and then Is_Fixed_Type (ST) then
               declare
                  OkS    : Boolean;
                  NS, DS : Unsigned_64;
                  R      : Unbounded_String;
                  Done   : Boolean := False;
               begin
                  Fixed_Small_Rational_U64 (ST, OkS, NS, DS);
                  if OkS then
                     declare
                        V64_In : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, "i64");
                     begin
                        Try_Emit_Fixed_Rational_Scale_I64
                          (Ctx, V64_In, NS, U64_One, DS, U64_One, Dst_Pir, DT, Ctx.Enable_Checks, R, Done);
                     end;
                  end if;
                  if Done then
                     if Check_Range then
                        Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
                     end if;
                     return To_String (R);
                  else
                     return Round_F64_To_Dst (Emit_Fixed_Ticks_To_F64 (Ctx, Val_Reg, ST, "x2i"));
                  end if;
               end;
            elsif Is_Float_Type (DT) and then not Src_Is_FP and then not Is_Void_Tree (ST) and then Is_Discrete_Type (ST) then
               declare
                  R  : constant String := Next_Reg (Ctx.E, "i2f");
                  Op : constant String := A83_Strings.Sel_Str (Is_Unsigned_Scalar (ST, Src_Pir), "uitofp.", "sitofp.");
               begin
                  Emit_Inst (Ctx.E, R & " = " & Op & Dst_Pir & " " & Val_Reg);
                  if Check_Range then
                     Emit_Range_Check (Ctx, R, Dst_Pir, DT);
                  end if;
                  return R;
               end;
            elsif Is_Discrete_Type (DT) and then (Src_Is_FP or else (not Is_Void_Tree (ST) and then Is_Float_Type (ST))) then
               -- Ada LRM 4.6(7): round halfway away from zero via C99 round() without double-rounding or silent saturation!
               return Round_F64_To_Dst (Emit_Scalar_Coerce (Ctx, Val_Reg, Src_Pir, "f64"));
            end if;
         end;
      end if;

      -- Discrete / same-small-fixed / pointer scalar path
      declare
         SBits : constant Natural := Int_Bits_Of_Pir (Src_Pir);
         DBits : constant Natural := Int_Bits_Of_Pir (Dst_Pir);
         Src_U : constant Boolean := Is_Unsigned_Scalar (ST, Src_Pir);
         Dst_U : constant Boolean := Is_Unsigned_Scalar (DT, Dst_Pir);
         Checked_Pre : Boolean := False;
         Has_K : Boolean := False;
         K_Lo  : Integer_64 := 0;
         K_Hi  : Integer_64 := 0;
      begin
         if Ctx.Enable_Checks and then not Is_Void_Tree (Src_Exp)
           and then not Is_Void_Tree (DT) and then Is_Discrete_Type (DT)
           and then (Is_Void_Tree (ST) or else Is_Discrete_Type (ST)
                     or else KIND (ST) = DN_UNIVERSAL_INTEGER
                     or else KIND (ST) = DN_ANY_INTEGER)
         then
            Infer_Static_Int_Range (Ctx, Src_Exp, Has_K, K_Lo, K_Hi);
         end if;
         if Ctx.Enable_Checks and then not Is_Void_Tree (DT) then
            if (Src_U /= Dst_U or else (Src_U and then SBits > DBits))
              and then SBits > 0 and then SBits < 64 and then DBits > 0
              and then (Is_Discrete_Type (DT) or else Is_Fixed_Type (DT))
            then
               declare
                  W64 : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, "i64", Is_Unsigned => Src_U);
               begin
                  Emit_Range_Check (Ctx, W64, "i64", DT,
                    Has_Known => Has_K, Known_Lo => K_Lo, Known_Hi => K_Hi);
                  return Emit_Int_Convert (Ctx, W64, "i64", Dst_Pir);
               end;
            elsif Src_Pir /= "ptr" and then SBits > DBits and then DBits > 0
              and then (Is_Discrete_Type (DT) or else Is_Fixed_Type (DT))
            then
               Emit_Range_Check (Ctx, Val_Reg, Src_Pir, DT,
                 Has_Known => Has_K, Known_Lo => K_Lo, Known_Hi => K_Hi);
               Checked_Pre := True;
            end if;
         end if;
         declare
            Res_R : constant String := Emit_Scalar_Coerce (Ctx, Val_Reg, Src_Pir, Dst_Pir, Is_Unsigned => Src_U);
         begin
            if Check_Range and then not Checked_Pre and then not Is_Void_Tree (DT) then
               Emit_Range_Check (Ctx, Res_R, Dst_Pir, DT,
                 Has_Known => Has_K, Known_Lo => K_Lo, Known_Hi => K_Hi);
            end if;
            return Res_R;
         end;
      end;
   end Emit_Typed_Scalar_Convert;

end Cg_Expr_Scalar;
